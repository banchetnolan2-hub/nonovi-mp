//! Trajectoires connues à l'avance, pour comparer les copies à la vérité.

/// Un véhicule qui tourne en rond autour de `center`, à vitesse constante.
#[derive(Debug, Clone, Copy)]
pub struct Circle {
    pub center: [f32; 3],
    pub radius: f32,
    pub speed: f32,
}

impl Circle {
    /// `(position, rotation [pitch, roll, yaw] en degrés, vitesse)` à l'instant `t` (s).
    pub fn at(&self, t: f64) -> ([f32; 3], [f32; 3], [f32; 3]) {
        let w = f64::from(self.speed / self.radius);
        let a = w * t;
        let (s, c) = (a.sin() as f32, a.cos() as f32);
        let pos = [self.center[0] + self.radius * c, self.center[1] + self.radius * s, self.center[2]];
        let vel = [-self.speed * s, self.speed * c, 0.0];
        let yaw = (a.to_degrees() as f32 + 90.0 + 180.0).rem_euclid(360.0) - 180.0;
        (pos, [0.0, 0.0, yaw], vel)
    }
}
