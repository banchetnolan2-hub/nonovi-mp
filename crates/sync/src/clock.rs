use std::collections::VecDeque;

/// Estimation de l'horloge du serveur (NTP simplifié).
///
/// Chaque échange `Ping`/`Pong` donne quatre instants : envoi client `t1`,
/// réception serveur `t2`, envoi serveur `t3`, réception client `t4`.
/// Aller-retour réseau `rtt = (t4 - t1) - (t3 - t2)` (sans l'attente côté
/// serveur) et décalage `offset = ((t2 - t1) + (t3 - t4)) / 2`. On retient le décalage de
/// l'échantillon au plus petit `rtt` parmi les derniers reçus : c'est celui
/// que la file d'attente réseau a le moins perturbé.
#[derive(Debug, Default)]
pub struct ClockSync {
    samples: VecDeque<(u64, i64)>, // (rtt_us, offset_us)
}

const CLOCK_WINDOW: usize = 16;

impl ClockSync {
    pub fn on_pong(&mut self, t1: u64, t2: u64, t3: u64, t4: u64) {
        let (t1, t2, t3, t4) = (t1 as i64, t2 as i64, t3 as i64, t4 as i64);
        let rtt = ((t4 - t1) - (t3 - t2)).max(0) as u64;
        let offset = ((t2 - t1) + (t3 - t4)) / 2;
        self.samples.retain(|(r, _)| *r != u64::MAX);
        self.samples.push_back((rtt, offset));
        if self.samples.len() > CLOCK_WINDOW {
            self.samples.pop_front();
        }
    }

    /// Première estimation, à la réception du `Welcome` : l'aller-retour est
    /// inconnu, donc l'échantillon a la pire priorité et sera remplacé par le
    /// premier vrai `Pong`.
    pub fn seed(&mut self, server_time_us: u64, local_us: u64) {
        if self.samples.is_empty() {
            self.samples.push_back((u64::MAX, server_time_us as i64 - local_us as i64));
        }
    }

    pub fn is_synced(&self) -> bool {
        !self.samples.is_empty()
    }

    fn best(&self) -> Option<(u64, i64)> {
        self.samples.iter().copied().min_by_key(|(rtt, _)| *rtt)
    }

    /// Heure du serveur estimée à l'instant local `local_us`.
    pub fn server_now(&self, local_us: u64) -> u64 {
        let offset = self.best().map_or(0, |(_, o)| o);
        (local_us as i64 + offset).max(0) as u64
    }

    /// Dernier aller-retour mesuré, en µs.
    pub fn last_rtt_us(&self) -> Option<u64> {
        self.samples.back().map(|(r, _)| *r).filter(|r| *r != u64::MAX)
    }

    pub fn min_rtt_us(&self) -> Option<u64> {
        self.best().map(|(r, _)| r).filter(|r| *r != u64::MAX)
    }
}

/// Délai d'interpolation adaptatif.
///
/// On affiche les copies à `maintenant - délai`. Un état est horodaté chez
/// son propriétaire, puis passe par le serveur (et attend son tick) avant
/// d'arriver ici : le délai doit couvrir ce transit complet, plus
/// l'intervalle entre deux états, plus la gigue. Sinon le tampon se vide et
/// la copie passe en extrapolation.
/// Délai = transit moyen + 1 intervalle d'envoi + 3 × gigue, borné à [50, 500] ms.
#[derive(Debug)]
pub struct JitterDelay {
    send_interval_us: u64,
    jitter_us: f64,
    transit_us: Option<f64>,
    last_transit_us: Option<i64>,
}

pub const MIN_DELAY_US: u64 = 50_000;
pub const MAX_DELAY_US: u64 = 500_000;

impl JitterDelay {
    pub fn new(send_rate_hz: u16) -> Self {
        Self {
            send_interval_us: 1_000_000 / u64::from(send_rate_hz.max(1)),
            jitter_us: 0.0,
            transit_us: None,
            last_transit_us: None,
        }
    }

    /// `sent_us` : horodatage de l'état ; `arrived_us` : heure serveur estimée à l'arrivée.
    pub fn on_state(&mut self, sent_us: u64, arrived_us: u64) {
        let transit = arrived_us as i64 - sent_us as i64;
        let t = transit.max(0) as f64;
        self.transit_us = Some(match self.transit_us {
            None => t,
            Some(avg) => avg + (t - avg) / 16.0,
        });
        if let Some(prev) = self.last_transit_us {
            let d = (transit - prev).unsigned_abs() as f64;
            // Moyenne glissante de la RFC 3550 (RTP), gain 1/16.
            self.jitter_us += (d - self.jitter_us) / 16.0;
        }
        self.last_transit_us = Some(transit);
    }

    pub fn jitter_us(&self) -> u64 {
        self.jitter_us as u64
    }

    /// Temps moyen entre la mesure chez le propriétaire et l'arrivée ici.
    pub fn transit_us(&self) -> u64 {
        self.transit_us.unwrap_or(0.0) as u64
    }

    pub fn delay_us(&self) -> u64 {
        (self.transit_us() + self.send_interval_us + 3 * self.jitter_us as u64).clamp(MIN_DELAY_US, MAX_DELAY_US)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn offset_uses_lowest_rtt_sample() {
        let mut c = ClockSync::default();
        // Le serveur a 1 s d'avance. Premier échange : 100 ms d'aller-retour, asymétrique.
        c.on_pong(0, 1_090_000, 1_090_000, 100_000);
        // Second : 20 ms d'aller-retour symétrique, et 30 ms d'attente du tick côté serveur.
        c.on_pong(200_000, 1_210_000, 1_240_000, 250_000);
        assert_eq!(c.min_rtt_us(), Some(20_000));
        assert_eq!(c.server_now(500_000), 1_500_000);
    }

    #[test]
    fn welcome_seed_is_replaced_by_first_pong() {
        // Régression : l'estimation du Welcome (aller-retour inconnu) restait
        // prioritaire et décalait l'horloge de toute la latence aller.
        let mut c = ClockSync::default();
        c.seed(1_000_000, 200_000); // Welcome envoyé à 1,0 s serveur, reçu 200 ms plus tard
        assert_eq!(c.min_rtt_us(), None);
        c.on_pong(300_000, 1_350_000, 1_350_000, 400_000);
        assert_eq!(c.server_now(400_000), 1_400_000);
    }

    #[test]
    fn delay_grows_with_jitter() {
        let mut d = JitterDelay::new(20);
        for i in 0..50u64 {
            d.on_state(i * 50_000, i * 50_000 + 30_000);
        }
        assert_eq!(d.delay_us(), 80_000, "réseau régulier : 30 ms de transit + 1 intervalle de 50 ms");
        for i in 50..100u64 {
            let wobble = if i % 2 == 0 { 0 } else { 40_000 };
            d.on_state(i * 50_000, i * 50_000 + 30_000 + wobble);
        }
        assert!(d.delay_us() > 140_000, "gigue de 40 ms : délai plus long, obtenu {}", d.delay_us());
        assert!(d.delay_us() <= MAX_DELAY_US);
    }
}
