//! Mesures exposées par le serveur, en JSON sur `/api/diagnostics`.

use nonovi_protocol::SyncAudit;
use serde::Serialize;

use crate::session::Server;

#[derive(Debug, Default, Clone, Copy)]
pub(crate) struct ServerCounters {
    pub bytes_in: u64,
    pub bytes_out: u64,
    pub packets_in: u64,
    pub decode_errors: u64,
    pub encode_errors: u64,
}

/// Compteurs par joueur, tenus par le serveur.
#[derive(Debug, Default)]
pub(crate) struct ClientStats {
    pub packets_in: u64,
    pub bytes_in: u64,
    pub bytes_out: u64,
    highest_seq: Option<u32>,
    pub lost: u64,
    pub reordered: u64,
    pub states_in: u64,
    pub stale_states: u64,
    pub ownership_violations: u64,
    pub rejected: u64,
    pub decode_errors: u64,
    pub last_reject_sent_us: u64,
}

impl ClientStats {
    /// Compte la perte à partir des trous dans les numéros de séquence.
    pub fn on_packet(&mut self, seq: u32, len: usize) {
        self.packets_in += 1;
        self.bytes_in += len as u64;
        match self.highest_seq {
            None => self.highest_seq = Some(seq),
            Some(h) if seq > h => {
                self.lost += u64::from(seq - h - 1);
                self.highest_seq = Some(seq);
            }
            Some(_) => {
                // Arrivé en retard : il avait été compté perdu.
                self.reordered += 1;
                self.lost = self.lost.saturating_sub(1);
            }
        }
    }

    pub fn loss_pct(&self) -> f64 {
        let total = self.packets_in + self.lost;
        if total == 0 {
            0.0
        } else {
            100.0 * self.lost as f64 / total as f64
        }
    }
}

#[derive(Debug, Serialize)]
pub struct Diagnostics {
    pub server_time_ms: u64,
    pub players: usize,
    pub max_players: usize,
    pub entities: usize,
    pub send_rate_hz: u16,
    /// Joueur dont le monde (trafic) fait référence.
    pub host: Option<u16>,
    pub bytes_in: u64,
    pub bytes_out: u64,
    pub packets_in: u64,
    pub decode_errors: u64,
    pub encode_errors: u64,
    pub clients: Vec<ClientDiag>,
    pub entity_list: Vec<EntityDiag>,
    /// Derniers événements, du plus récent au plus ancien.
    pub events: Vec<EventDiag>,
}

#[derive(Debug, Serialize)]
pub struct ClientDiag {
    pub id: u16,
    pub name: String,
    pub addr: String,
    pub connected_s: f64,
    pub last_heard_ms: u64,
    pub packets_in: u64,
    pub loss_pct: f64,
    pub reordered: u64,
    pub bytes_in: u64,
    pub bytes_out: u64,
    pub states_in: u64,
    pub stale_states: u64,
    pub ownership_violations: u64,
    pub rejected: u64,
    pub decode_errors: u64,
    pub reliable_pending: usize,
    pub reliable_worst_attempts: u32,
    /// Mesures envoyées par le client lui-même (`None` s'il n'en a pas encore envoyé).
    pub rtt_ms: Option<f64>,
    pub jitter_ms: Option<f64>,
    pub interp_delay_ms: Option<f64>,
    pub remote_entities: Option<u16>,
    pub extrapolating: Option<u16>,
    pub stale: Option<u16>,
    pub snaps: Option<u16>,
    pub max_error_m: Option<f32>,
    pub late_states: Option<u16>,
    /// Dernier audit de désynchronisation du joueur (plugin récent seulement).
    pub audit: Option<SyncAudit>,
    pub audit_age_ms: Option<u64>,
    /// Modèles refusés de l'audit en hexadécimal (JSON perd la précision des u64).
    pub audit_failed_models: Vec<String>,
}

#[derive(Debug, Serialize)]
pub struct EntityDiag {
    pub net_id: u32,
    pub kind: String,
    pub model: String,
    pub owner: Option<u16>,
    pub age_s: f64,
    /// Ancienneté du dernier état reçu du propriétaire.
    pub last_state_age_ms: Option<u64>,
    pub states_received: u64,
    pub pos: Option<[f32; 3]>,
    pub speed_ms: Option<f32>,
    pub driver: Option<u16>,
}

#[derive(Debug, Serialize)]
pub struct EventDiag {
    pub ago_ms: u64,
    pub text: String,
}

pub(crate) fn collect(s: &Server, now_us: u64) -> Diagnostics {
    let ms = |us: u64| us / 1000;
    let mut clients: Vec<ClientDiag> = s
        .clients
        .values()
        .map(|c| {
            let r = c.report;
            ClientDiag {
                id: c.id,
                name: c.name.clone(),
                addr: c.addr.to_string(),
                connected_s: now_us.saturating_sub(c.joined_us) as f64 / 1e6,
                last_heard_ms: ms(now_us.saturating_sub(c.last_heard_us)),
                packets_in: c.stats.packets_in,
                loss_pct: c.stats.loss_pct(),
                reordered: c.stats.reordered,
                bytes_in: c.stats.bytes_in,
                bytes_out: c.stats.bytes_out,
                states_in: c.stats.states_in,
                stale_states: c.stats.stale_states,
                ownership_violations: c.stats.ownership_violations,
                rejected: c.stats.rejected,
                decode_errors: c.stats.decode_errors,
                reliable_pending: c.tx.pending_len(),
                reliable_worst_attempts: c.tx.worst_attempts(),
                rtt_ms: r.map(|r| f64::from(r.rtt_us) / 1000.0),
                jitter_ms: r.map(|r| f64::from(r.jitter_us) / 1000.0),
                interp_delay_ms: r.map(|r| f64::from(r.interp_delay_us) / 1000.0),
                remote_entities: r.map(|r| r.remote_entities),
                extrapolating: r.map(|r| r.extrapolating),
                stale: r.map(|r| r.stale),
                snaps: r.map(|r| r.snaps),
                max_error_m: r.map(|r| r.max_error_m),
                late_states: r.map(|r| r.late_states),
                audit: c.audit.as_ref().map(|(a, _)| a.clone()),
                audit_age_ms: c.audit.as_ref().map(|(_, t)| ms(now_us.saturating_sub(*t))),
                audit_failed_models: c
                    .audit
                    .as_ref()
                    .map(|(a, _)| a.failed_models.iter().map(|m| format!("{m:#x}")).collect())
                    .unwrap_or_default(),
            }
        })
        .collect();
    clients.sort_by_key(|c| c.id);
    let entity_list = s
        .entities
        .iter()
        .map(|(&net_id, e)| EntityDiag {
            net_id,
            kind: format!("{:?}", e.kind),
            model: format!("{:#x}", e.model),
            owner: e.owner,
            age_s: now_us.saturating_sub(e.created_us) as f64 / 1e6,
            last_state_age_ms: e.last_state.map(|_| ms(now_us.saturating_sub(e.last_state_recv_us))),
            states_received: e.states_received,
            pos: e.last_state.map(|st| st.pos),
            speed_ms: e.last_state.map(|st| st.vel.iter().map(|v| v * v).sum::<f32>().sqrt()),
            driver: e.info.seats.first().copied().flatten(),
        })
        .collect();
    Diagnostics {
        server_time_ms: ms(now_us),
        players: s.clients.len(),
        max_players: s.cfg.max_players,
        entities: s.entities.len(),
        send_rate_hz: s.cfg.send_rate_hz,
        host: s.host,
        bytes_in: s.counters.bytes_in,
        bytes_out: s.counters.bytes_out,
        packets_in: s.counters.packets_in,
        decode_errors: s.counters.decode_errors,
        encode_errors: s.counters.encode_errors,
        clients,
        entity_list,
        events: s
            .events
            .iter()
            .rev()
            .map(|(t, text)| EventDiag { ago_ms: ms(now_us.saturating_sub(*t)), text: text.clone() })
            .collect(),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn loss_counts_gaps_and_late_arrivals() {
        let mut s = ClientStats::default();
        for seq in [1, 2, 5, 3, 6] {
            s.on_packet(seq, 10);
        }
        assert_eq!(s.lost, 1, "4 manque ; 3 est arrivé en retard");
        assert_eq!(s.reordered, 1);
    }
}
