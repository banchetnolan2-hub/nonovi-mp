use std::collections::VecDeque;

use nonovi_protocol::EntityState;

use crate::math::lerp_angle_deg;

/// Au-delà de 250 ms sans nouvel état, on cesse d'extrapoler et on tient la
/// dernière pose : extrapoler plus longtemps fait traverser les murs.
pub const MAX_EXTRAPOLATION_US: u64 = 250_000;
/// Durée d'historique conservée.
const KEEP_US: u64 = 1_000_000;
/// Virage le plus serré pris en compte (rad/s) : au-delà, c'est du bruit (choc, tête-à-queue).
const MAX_TURN_RATE: f32 = 2.0;

#[derive(Debug, Clone, Copy, PartialEq)]
pub enum Mode {
    /// Entre deux états reçus : le cas normal.
    Interpolated,
    /// Après le dernier état reçu, de `ahead_us` µs.
    Extrapolated { ahead_us: u64 },
    /// Trop longtemps sans état : pose figée.
    Stale { since_us: u64 },
    /// Avant le premier état conservé (le délai est trop court).
    TooEarly,
}

#[derive(Debug, Clone, Copy, PartialEq)]
pub struct Sample {
    pub pos: [f32; 3],
    pub rot: [f32; 3],
    pub vel: [f32; 3],
    pub mode: Mode,
}

/// États reçus d'une entité, triés par horodatage.
#[derive(Debug, Default)]
pub struct SnapshotBuffer {
    states: VecDeque<EntityState>,
    /// États arrivés trop tard ou en double (diagnostic).
    pub dropped: u64,
}

impl SnapshotBuffer {
    /// Ajoute un état. Les doublons et les états plus vieux que tout
    /// l'historique sont ignorés ; un état en retard mais récent est inséré
    /// à sa place.
    pub fn push(&mut self, s: EntityState) {
        if let Some(first) = self.states.front() {
            if s.time_us < first.time_us {
                self.dropped += 1;
                return;
            }
        }
        let idx = self.states.partition_point(|x| x.time_us < s.time_us);
        if self.states.get(idx).is_some_and(|x| x.time_us == s.time_us) {
            self.dropped += 1;
            return;
        }
        self.states.insert(idx, s);
        let newest = self.states.back().map_or(0, |x| x.time_us);
        while self.states.len() > 2 && self.states.front().is_some_and(|x| newest - x.time_us > KEEP_US) {
            self.states.pop_front();
        }
    }

    /// Vitesse de virage (rad/s, sens trigonométrique autour de z) tirée du
    /// changement de direction de la vitesse entre les deux derniers états.
    /// 0 à l'arrêt ou sans assez d'états.
    pub fn turn_rate(&self) -> f32 {
        let n = self.states.len();
        if n < 2 {
            return 0.0;
        }
        let (a, b) = (&self.states[n - 2], &self.states[n - 1]);
        let dt = (b.time_us - a.time_us) as f32 / 1e6;
        let (sa, sb) = (a.vel[0].hypot(a.vel[1]), b.vel[0].hypot(b.vel[1]));
        if dt <= 0.0 || dt > 0.5 || sa < 2.0 || sb < 2.0 {
            return 0.0;
        }
        let mut d = b.vel[1].atan2(b.vel[0]) - a.vel[1].atan2(a.vel[0]);
        while d > std::f32::consts::PI {
            d -= 2.0 * std::f32::consts::PI;
        }
        while d < -std::f32::consts::PI {
            d += 2.0 * std::f32::consts::PI;
        }
        (d / dt).clamp(-MAX_TURN_RATE, MAX_TURN_RATE)
    }

    pub fn latest(&self) -> Option<&EntityState> {
        self.states.back()
    }

    pub fn len(&self) -> usize {
        self.states.len()
    }

    pub fn is_empty(&self) -> bool {
        self.states.is_empty()
    }

    /// Pose de l'entité à l'instant serveur `t_us`.
    pub fn sample(&self, t_us: u64) -> Option<Sample> {
        let first = self.states.front()?;
        let last = self.states.back()?;
        if t_us < first.time_us {
            return Some(Sample { pos: first.pos, rot: first.rot, vel: first.vel, mode: Mode::TooEarly });
        }
        if t_us >= last.time_us {
            let ahead = t_us - last.time_us;
            let (dt, mode) = if ahead <= MAX_EXTRAPOLATION_US {
                (ahead, Mode::Extrapolated { ahead_us: ahead })
            } else {
                (MAX_EXTRAPOLATION_US, Mode::Stale { since_us: ahead })
            };
            let secs = dt as f32 / 1e6;
            let pos = std::array::from_fn(|i| last.pos[i] + last.vel[i] * secs);
            let vel = if matches!(mode, Mode::Stale { .. }) { [0.0; 3] } else { last.vel };
            return Some(Sample { pos, rot: last.rot, vel, mode });
        }
        let idx = self.states.partition_point(|x| x.time_us <= t_us);
        let a = &self.states[idx - 1];
        let b = &self.states[idx];
        Some(hermite(a, b, t_us))
    }
}

/// Interpolation de Hermite cubique : passe par les deux positions en
/// respectant les deux vitesses. Pour un véhicule qui tourne, c'est nettement
/// plus juste qu'une ligne droite entre deux points.
fn hermite(a: &EntityState, b: &EntityState, t_us: u64) -> Sample {
    let span = (b.time_us - a.time_us) as f32 / 1e6;
    let t = (t_us - a.time_us) as f32 / 1e6 / span;
    let (t2, t3) = (t * t, t * t * t);
    let h00 = 2.0 * t3 - 3.0 * t2 + 1.0;
    let h10 = t3 - 2.0 * t2 + t;
    let h01 = -2.0 * t3 + 3.0 * t2;
    let h11 = t3 - t2;
    let pos = std::array::from_fn(|i| h00 * a.pos[i] + h10 * span * a.vel[i] + h01 * b.pos[i] + h11 * span * b.vel[i]);
    let vel = std::array::from_fn(|i| a.vel[i] + (b.vel[i] - a.vel[i]) * t);
    let rot = std::array::from_fn(|i| lerp_angle_deg(a.rot[i], b.rot[i], t));
    Sample { pos, rot, vel, mode: Mode::Interpolated }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn st(t_ms: u64, x: f32, vx: f32) -> EntityState {
        EntityState { net_id: 1, time_us: t_ms * 1000, pos: [x, 0.0, 0.0], rot: [0.0; 3], vel: [vx, 0.0, 0.0] }
    }

    #[test]
    fn turn_rate_follows_the_bend() {
        let mut b = SnapshotBuffer::default();
        // 10 m/s, la direction tourne de 0,05 rad en 50 ms : 1 rad/s.
        let v = |a: f32| [10.0 * a.cos(), 10.0 * a.sin(), 0.0];
        b.push(EntityState { net_id: 1, time_us: 0, pos: [0.0; 3], rot: [0.0; 3], vel: v(0.0) });
        b.push(EntityState { net_id: 1, time_us: 50_000, pos: [0.5, 0.0, 0.0], rot: [0.0; 3], vel: v(0.05) });
        assert!((b.turn_rate() - 1.0).abs() < 1e-3);
        // À l'arrêt : pas de virage.
        b.push(EntityState { net_id: 1, time_us: 100_000, pos: [0.5, 0.0, 0.0], rot: [0.0; 3], vel: [0.0; 3] });
        assert_eq!(b.turn_rate(), 0.0);
    }

    #[test]
    fn interpolates_between_states() {
        let mut b = SnapshotBuffer::default();
        b.push(st(0, 0.0, 10.0));
        b.push(st(100, 1.0, 10.0));
        let s = b.sample(50_000).unwrap();
        assert_eq!(s.mode, Mode::Interpolated);
        assert!((s.pos[0] - 0.5).abs() < 1e-4);
    }

    #[test]
    fn reorders_late_packets_and_drops_duplicates() {
        let mut b = SnapshotBuffer::default();
        b.push(st(0, 0.0, 0.0));
        b.push(st(100, 1.0, 0.0));
        b.push(st(50, 0.5, 0.0));
        b.push(st(50, 0.5, 0.0));
        assert_eq!(b.len(), 3);
        assert_eq!(b.dropped, 1);
    }

    #[test]
    fn extrapolation_is_bounded() {
        let mut b = SnapshotBuffer::default();
        b.push(st(0, 0.0, 10.0));
        let s = b.sample(100_000).unwrap();
        assert_eq!(s.mode, Mode::Extrapolated { ahead_us: 100_000 });
        assert!((s.pos[0] - 1.0).abs() < 1e-4);
        let s = b.sample(2_000_000).unwrap();
        assert!(matches!(s.mode, Mode::Stale { .. }));
        assert!((s.pos[0] - 2.5).abs() < 1e-4, "figé à 250 ms d'extrapolation");
        assert_eq!(s.vel, [0.0; 3]);
    }

    #[test]
    fn hermite_follows_a_curve() {
        // Cercle de rayon 20 m à 10 m/s : la courbe de Hermite reste près du cercle,
        // là où une ligne droite couperait le virage.
        let r = 20.0f32;
        let w = 10.0 / r;
        let mk = |t: f32| EntityState {
            net_id: 1,
            time_us: (t * 1e6) as u64,
            pos: [r * (w * t).cos(), r * (w * t).sin(), 0.0],
            rot: [0.0; 3],
            vel: [-r * w * (w * t).sin(), r * w * (w * t).cos(), 0.0],
        };
        let mut b = SnapshotBuffer::default();
        b.push(mk(0.0));
        b.push(mk(0.2));
        let s = b.sample(100_000).unwrap();
        let truth = mk(0.1).pos;
        assert!(crate::dist(s.pos, truth) < 0.01, "écart {}", crate::dist(s.pos, truth));
    }
}
