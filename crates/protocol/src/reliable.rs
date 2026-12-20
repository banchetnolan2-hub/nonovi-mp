//! Canal fiable minimal au-dessus d'UDP.
//!
//! L'expéditeur garde chaque message fiable jusqu'à son accusé de réception et
//! le renvoie toutes les [`RESEND_AFTER_US`]. Le destinataire accuse réception
//! de tout ce qu'il reçoit (même en double) et ne livre chaque identifiant
//! qu'une fois, dans l'ordre d'arrivée. L'ordre de livraison n'est pas garanti :
//! les messages fiables du protocole sont conçus pour ne pas en dépendre
//! (chaque `VehicleInfo` porte une version, une suppression est définitive).

use std::collections::{BTreeMap, VecDeque};

use crate::Message;

/// Délai avant renvoi d'un message fiable sans accusé (200 ms).
pub const RESEND_AFTER_US: u64 = 200_000;
/// Nombre d'identifiants retenus pour détecter les doublons.
const DEDUP_WINDOW: usize = 4096;

#[derive(Debug, Default)]
pub struct ReliableSender {
    next_id: u32,
    /// id -> (message, dernier envoi en µs, nombre d'envois)
    pending: BTreeMap<u32, (Message, Option<u64>, u32)>,
}

impl ReliableSender {
    pub fn push(&mut self, msg: Message) {
        let id = self.next_id;
        self.next_id = self.next_id.wrapping_add(1);
        self.pending.insert(id, (msg, None, 0));
    }

    /// Messages à mettre dans le prochain paquet : nouveaux ou en retard d'accusé.
    pub fn due(&mut self, now_us: u64, max: usize) -> Vec<(u32, Message)> {
        let mut out = Vec::new();
        for (id, (msg, last, count)) in self.pending.iter_mut() {
            if out.len() >= max {
                break;
            }
            if last.is_none_or(|t| now_us.saturating_sub(t) >= RESEND_AFTER_US) {
                *last = Some(now_us);
                *count += 1;
                out.push((*id, msg.clone()));
            }
        }
        out
    }

    pub fn ack(&mut self, ids: &[u32]) {
        for id in ids {
            self.pending.remove(id);
        }
    }

    pub fn pending_len(&self) -> usize {
        self.pending.len()
    }

    /// Plus grand nombre d'envois d'un message encore en attente (diagnostic).
    pub fn worst_attempts(&self) -> u32 {
        self.pending.values().map(|(_, _, c)| *c).max().unwrap_or(0)
    }
}

#[derive(Debug, Default)]
pub struct ReliableReceiver {
    seen: VecDeque<u32>,
    to_ack: Vec<u32>,
}

impl ReliableReceiver {
    /// Enregistre un message reçu. Renvoie `Some` s'il est nouveau.
    pub fn receive(&mut self, id: u32, msg: Message) -> Option<Message> {
        self.to_ack.push(id);
        if self.seen.contains(&id) {
            return None;
        }
        self.seen.push_back(id);
        if self.seen.len() > DEDUP_WINDOW {
            self.seen.pop_front();
        }
        Some(msg)
    }

    pub fn take_acks(&mut self) -> Vec<u32> {
        std::mem::take(&mut self.to_ack)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn resend_until_acked() {
        let mut s = ReliableSender::default();
        s.push(Message::Bye);
        assert_eq!(s.due(0, 10).len(), 1);
        assert!(s.due(100_000, 10).is_empty(), "pas de renvoi avant 200 ms");
        assert_eq!(s.due(200_000, 10).len(), 1);
        s.ack(&[0]);
        assert!(s.due(1_000_000, 10).is_empty());
        assert_eq!(s.pending_len(), 0);
    }

    #[test]
    fn duplicates_are_acked_but_delivered_once() {
        let mut r = ReliableReceiver::default();
        assert!(r.receive(5, Message::Bye).is_some());
        assert!(r.receive(5, Message::Bye).is_none());
        assert_eq!(r.take_acks(), vec![5, 5]);
    }
}
