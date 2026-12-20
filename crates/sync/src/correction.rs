use crate::buffer::{Mode, Sample};
use crate::math::dist;

/// Réglages de la correction d'une copie distante.
#[derive(Debug, Clone, Copy)]
pub struct CorrectionConfig {
    /// Au-delà de cet écart, on repositionne directement (m).
    pub snap_distance: f32,
    /// Fraction de l'écart rattrapée par seconde (1/s).
    pub gain: f32,
    /// Vitesse de rattrapage maximale ajoutée à la vitesse cible (m/s).
    pub max_correction_speed: f32,
}

impl CorrectionConfig {
    pub const VEHICLE: Self = Self { snap_distance: 8.0, gain: 4.0, max_correction_speed: 15.0 };
    pub const PLAYER: Self = Self { snap_distance: 3.0, gain: 6.0, max_correction_speed: 5.0 };
}

/// Ce que le plugin doit appliquer à la copie pendant ce tick.
#[derive(Debug, Clone, Copy, PartialEq)]
pub enum Command {
    /// `SET_ENTITY_VELOCITY` (+ rotation) : la physique locale déplace la copie.
    Steer { vel: [f32; 3], rot: [f32; 3] },
    /// `SET_ENTITY_COORDS_NO_OFFSET` + rotation + vitesse : écart trop grand.
    Snap { pos: [f32; 3], rot: [f32; 3], vel: [f32; 3] },
    /// `FREEZE_ENTITY_POSITION` : plus de données, on n'invente rien.
    Freeze { pos: [f32; 3], rot: [f32; 3] },
}

/// Calcule la commande pour amener la copie (à `local_pos`) vers la cible.
///
/// On pilote par la vitesse plutôt que par la position : la copie garde une
/// physique cohérente (roues, suspensions, collisions) et ne saute pas.
/// Le terme de rattrapage est proportionnel à l'écart, borné pour éviter
/// qu'une grosse erreur se transforme en propulsion.
pub fn correct(local_pos: Option<[f32; 3]>, target: &Sample, cfg: &CorrectionConfig) -> Command {
    if let Mode::Stale { .. } = target.mode {
        return Command::Freeze { pos: target.pos, rot: target.rot };
    }
    let Some(local) = local_pos else {
        return Command::Snap { pos: target.pos, rot: target.rot, vel: target.vel };
    };
    let err = dist(local, target.pos);
    if err > cfg.snap_distance {
        return Command::Snap { pos: target.pos, rot: target.rot, vel: target.vel };
    }
    let mut fix: [f32; 3] = std::array::from_fn(|i| (target.pos[i] - local[i]) * cfg.gain);
    let n = dist(fix, [0.0; 3]);
    if n > cfg.max_correction_speed {
        let k = cfg.max_correction_speed / n;
        fix.iter_mut().for_each(|c| *c *= k);
    }
    Command::Steer { vel: std::array::from_fn(|i| target.vel[i] + fix[i]), rot: target.rot }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn sample(x: f32, vx: f32, mode: Mode) -> Sample {
        Sample { pos: [x, 0.0, 0.0], rot: [0.0; 3], vel: [vx, 0.0, 0.0], mode }
    }

    #[test]
    fn small_error_steers() {
        let c = correct(Some([9.0, 0.0, 0.0]), &sample(10.0, 20.0, Mode::Interpolated), &CorrectionConfig::VEHICLE);
        let Command::Steer { vel, .. } = c else { panic!("{c:?}") };
        assert!((vel[0] - 24.0).abs() < 1e-4, "20 m/s + 1 m × 4/s");
    }

    #[test]
    fn correction_is_capped() {
        let c = correct(Some([5.0, 0.0, 0.0]), &sample(10.0, 0.0, Mode::Interpolated), &CorrectionConfig::VEHICLE);
        let Command::Steer { vel, .. } = c else { panic!("{c:?}") };
        assert!((vel[0] - 15.0).abs() < 1e-4);
    }

    #[test]
    fn large_error_snaps_and_stale_freezes() {
        let cfg = CorrectionConfig::VEHICLE;
        assert!(matches!(correct(Some([0.0; 3]), &sample(50.0, 0.0, Mode::Interpolated), &cfg), Command::Snap { .. }));
        assert!(matches!(correct(None, &sample(1.0, 0.0, Mode::Interpolated), &cfg), Command::Snap { .. }));
        assert!(matches!(
            correct(Some([0.0; 3]), &sample(1.0, 0.0, Mode::Stale { since_us: 1 }), &cfg),
            Command::Freeze { .. }
        ));
    }
}
