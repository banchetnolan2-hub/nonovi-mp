//! Protocole réseau NonoVI.
//!
//! Tout passe par UDP. Un datagramme contient un [`Packet`] encodé avec
//! `postcard` (entiers à longueur variable, pas de padding) :
//!
//! * un en-tête avec la version du protocole et un numéro de séquence, qui
//!   permet au destinataire de mesurer la perte et le désordre ;
//! * des messages **fiables** numérotés, renvoyés jusqu'à leur accusé de
//!   réception (connexion, création, suppression, propriété) ;
//! * des accusés de réception pour les messages fiables reçus ;
//! * des messages **non fiables** (états d'entités, ping), jamais renvoyés :
//!   un état perdu est remplacé par le suivant.
//!
//! Le temps est toujours exprimé en microsecondes sur l'horloge du serveur
//! ([`ServerTimeUs`]). Les clients estiment leur décalage avec `Ping`/`Pong`.

mod codec;
mod messages;
mod reliable;

pub use codec::{decode, encode, encode_split, CodecError, Outbox, MAX_DATAGRAM, STATES_PER_DATAGRAM};
pub use messages::*;
pub use reliable::{ReliableReceiver, ReliableSender, RESEND_AFTER_US};

/// Version du protocole. Un client d'une autre version est refusé.
pub const PROTOCOL_VERSION: u16 = 10;

/// Port UDP par défaut du serveur.
pub const DEFAULT_PORT: u16 = 7878;
