//! Cœur du serveur NonoVI.
//!
//! [`Server`] ne fait aucune entrée/sortie : on lui donne les datagrammes
//! reçus ([`Server::handle`]) et on lui demande, à chaque tick, les
//! datagrammes à envoyer ([`Server::tick`]). Le binaire `nonovi-server`
//! branche ce cœur sur un vrai socket UDP ; les tests le branchent sur un
//! réseau simulé avec perte et latence.
//!
//! Modèle d'autorité :
//! * le serveur fait autorité sur la session, les identifiants réseau, la
//!   propriété des entités et l'état discret des véhicules ;
//! * le propriétaire d'une entité fait autorité sur sa physique : seuls ses
//!   états sont relayés, ceux des autres sont rejetés et comptés comme erreurs.

pub mod diagnostics;
mod session;

pub use session::{Config, Outgoing, Server};
