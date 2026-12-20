//! Logique de synchronisation côté client, sans dépendance au jeu.
//!
//! Ce crate est la référence : le plugin C++ en jeu en reprend les mêmes
//! algorithmes et les mêmes constantes, et les tests ci-dessous servent de
//! spécification.
//!
//! * [`ClockSync`] estime l'horloge du serveur à partir des `Ping`/`Pong`.
//! * [`JitterDelay`] choisit le délai d'interpolation selon la régularité des
//!   arrivées.
//! * [`SnapshotBuffer`] garde les états reçus d'une entité et donne sa pose
//!   à n'importe quel instant (interpolation, puis extrapolation bornée).
//! * [`correct`] transforme l'écart entre la copie locale et la cible en
//!   commande pour le jeu : vitesse corrigée, ou repositionnement si l'écart
//!   est trop grand.

mod buffer;
mod clock;
mod correction;
mod math;

pub use buffer::{Mode, Sample, SnapshotBuffer, MAX_EXTRAPOLATION_US};
pub use clock::{ClockSync, JitterDelay};
pub use correction::{correct, Command, CorrectionConfig};
pub use math::{dist, lerp_angle_deg};
