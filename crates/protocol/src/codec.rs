use crate::{EntityState, Message, Packet};

/// Taille maximale d'un datagramme, sous la MTU courante d'Internet (1 500 octets)
/// moins les en-têtes IP/UDP et une marge pour les VPN (Radmin, Hamachi, WireGuard).
pub const MAX_DATAGRAM: usize = 1200;

#[derive(Debug, thiserror::Error)]
pub enum CodecError {
    #[error("paquet illisible : {0}")]
    Decode(postcard::Error),
    #[error("paquet trop gros : {0} octets (max {MAX_DATAGRAM})")]
    TooLarge(usize),
}

/// Encode un paquet. Échoue s'il dépasse [`MAX_DATAGRAM`] : l'appelant doit
/// alors répartir ses messages sur plusieurs paquets.
pub fn encode(packet: &Packet) -> Result<Vec<u8>, CodecError> {
    let bytes = postcard::to_allocvec(packet).map_err(CodecError::Decode)?;
    if bytes.len() > MAX_DATAGRAM {
        return Err(CodecError::TooLarge(bytes.len()));
    }
    Ok(bytes)
}

/// Ce qu'un expéditeur envoie à un tick, avant découpe en datagrammes.
pub struct Outbox {
    pub reliable: Vec<(u32, Message)>,
    pub acks: Vec<u32>,
    /// Messages non fiables autres que les états (ping, pong, rapport...).
    pub unreliable: Vec<Message>,
    /// États des entités : répartis sur autant de datagrammes que nécessaire.
    pub states: Vec<EntityState>,
}

/// Au plus autant d'états par datagramme (≈ 50 octets chacun).
pub const STATES_PER_DATAGRAM: usize = 16;

/// Découpe un envoi en datagrammes de [`MAX_DATAGRAM`] octets au plus.
///
/// Le premier datagramme porte les messages fiables, les acquittements et les
/// autres messages non fiables ; les états sont répartis ensuite. Si un
/// datagramme reste trop gros, on y met moitié moins d'états. `wrap` met des
/// états sous forme de messages (un `State` chacun côté client, un `States`
/// groupé côté serveur) ; `next_seq` donne le numéro de chaque datagramme.
///
/// Renvoie les datagrammes et le nombre de datagrammes impossibles à encoder
/// (leur contenu fiable repartira plus tard ; c'est un bug s'il y en a).
///
/// Avant ce découpage, un hôte qui partageait plus de ~25 voitures produisait
/// un datagramme trop gros qui n'était jamais envoyé : plus aucun état, ping
/// ni acquittement ne partait.
pub fn encode_split(
    mut outbox: Outbox,
    wrap: impl Fn(Vec<EntityState>) -> Vec<Message>,
    mut next_seq: impl FnMut() -> u32,
) -> (Vec<Vec<u8>>, u32) {
    let (mut out, mut failed) = (Vec::new(), 0u32);
    let mut first = true;
    loop {
        if !first && outbox.states.is_empty() {
            break;
        }
        let head = first && !(outbox.reliable.is_empty() && outbox.acks.is_empty() && outbox.unreliable.is_empty());
        if !head && outbox.states.is_empty() {
            break;
        }
        let mut n = outbox.states.len().min(STATES_PER_DATAGRAM);
        let encoded = loop {
            let mut unreliable = if head { outbox.unreliable.clone() } else { Vec::new() };
            if n > 0 {
                unreliable.extend(wrap(outbox.states[..n].to_vec()));
            }
            let p = Packet {
                protocol: crate::PROTOCOL_VERSION,
                seq: 0,
                reliable: if head { outbox.reliable.clone() } else { Vec::new() },
                acks: if head { outbox.acks.clone() } else { Vec::new() },
                unreliable,
            };
            match encode(&p) {
                Ok(_) => break Some(p),
                Err(_) if n > 1 => n /= 2,
                Err(_) if n == 1 && head => n = 0,
                Err(_) => break None,
            }
        };
        match encoded {
            Some(mut p) => {
                p.seq = next_seq();
                // Déjà vérifié ci-dessus : ne peut plus échouer.
                if let Ok(b) = encode(&p) {
                    out.push(b);
                }
            }
            None => {
                failed += 1;
                n = n.max(1).min(outbox.states.len());
            }
        }
        if head {
            outbox.reliable.clear();
            outbox.acks.clear();
            outbox.unreliable.clear();
        }
        outbox.states.drain(..n);
        first = false;
    }
    (out, failed)
}

pub fn decode(bytes: &[u8]) -> Result<Packet, CodecError> {
    if bytes.len() > MAX_DATAGRAM {
        return Err(CodecError::TooLarge(bytes.len()));
    }
    postcard::from_bytes(bytes).map_err(CodecError::Decode)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::*;

    #[test]
    fn round_trip() {
        let p = Packet {
            protocol: PROTOCOL_VERSION,
            seq: 42,
            reliable: vec![(7, Message::Hello { protocol: 1, name: "nolan".into(), password: String::new() })],
            acks: vec![1, 2, 3],
            unreliable: vec![Message::State(EntityState {
                net_id: 9,
                time_us: 123_456,
                pos: [1.0, 2.0, 3.0],
                rot: [0.0, 0.0, 90.0],
                vel: [10.0, 0.0, 0.0],
            })],
        };
        let bytes = encode(&p).unwrap();
        assert_eq!(decode(&bytes).unwrap(), p);
    }

    #[test]
    fn state_is_compact() {
        // Un état d'entité doit rester petit : ~25 états tiennent dans un datagramme.
        let s = Message::State(EntityState {
            net_id: 1000,
            time_us: 3_600_000_000,
            pos: [0.0; 3],
            rot: [0.0; 3],
            vel: [0.0; 3],
        });
        let len = postcard::to_allocvec(&s).unwrap().len();
        assert!(len <= 48, "état trop gros : {len} octets");
    }

    #[test]
    fn full_sync_audit_fits_alone() {
        let a = SyncAudit {
            game_vehicles: u16::MAX,
            failed_models: vec![u64::MAX; MAX_AUDIT_MODELS],
            spawn: SpawnProbe { ped_seen: u32::MAX, ..Default::default() },
            ..Default::default()
        };
        let p = Packet {
            protocol: PROTOCOL_VERSION,
            seq: 0,
            reliable: vec![],
            acks: vec![],
            unreliable: vec![Message::SyncAudit(a)],
        };
        let bytes = encode(&p).unwrap();
        assert!(bytes.len() < 200, "{} octets", bytes.len());
        assert_eq!(decode(&bytes).unwrap(), p);
    }

    #[test]
    fn garbage_is_rejected() {
        assert!(decode(&[0xff; 16]).is_err());
        assert!(matches!(decode(&vec![0u8; MAX_DATAGRAM + 1]), Err(CodecError::TooLarge(_))));
    }
}
