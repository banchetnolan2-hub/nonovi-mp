use crate::Packet;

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
    fn garbage_is_rejected() {
        assert!(decode(&[0xff; 16]).is_err());
        assert!(matches!(decode(&vec![0u8; MAX_DATAGRAM + 1]), Err(CodecError::TooLarge(_))));
    }
}
