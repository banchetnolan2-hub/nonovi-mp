pub fn dist(a: [f32; 3], b: [f32; 3]) -> f32 {
    ((a[0] - b[0]).powi(2) + (a[1] - b[1]).powi(2) + (a[2] - b[2]).powi(2)).sqrt()
}

/// Interpolation d'un angle en degrés par le plus court chemin (350° -> 10° passe par 0°).
pub fn lerp_angle_deg(a: f32, b: f32, t: f32) -> f32 {
    let mut d = (b - a) % 360.0;
    if d > 180.0 {
        d -= 360.0;
    } else if d < -180.0 {
        d += 360.0;
    }
    let r = a + d * t;
    // Ramène dans ]-180, 180], comme les natives du jeu.
    let r = (r + 180.0).rem_euclid(360.0) - 180.0;
    if r == -180.0 {
        180.0
    } else {
        r
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn angle_takes_short_path() {
        assert!((lerp_angle_deg(170.0, -170.0, 0.5).abs() - 180.0).abs() < 1e-3);
        assert!((lerp_angle_deg(-10.0, 10.0, 0.5)).abs() < 1e-3);
        assert!((lerp_angle_deg(0.0, 90.0, 0.5) - 45.0).abs() < 1e-3);
    }
}
