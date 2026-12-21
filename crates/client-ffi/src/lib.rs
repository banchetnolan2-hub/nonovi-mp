//! Interface C du client NonoVI. Voir `include/nonovi_client.h` : chaque
//! fonction y est documentée, et les deux fichiers doivent rester alignés.
//!
//! Aucune panique ne doit traverser la frontière C : elle ferait tomber le
//! jeu. Chaque fonction passe donc par [`guard`], qui renvoie une valeur
//! neutre et compte l'erreur.

#![allow(clippy::missing_safety_doc)]

use std::collections::VecDeque;
use std::ffi::{c_char, CStr};
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::sync::atomic::{AtomicU64, Ordering};

use nonovi_client::udp::UdpClient;
use nonovi_client::Event;
use nonovi_protocol::{
    EntityKind, PedAction, SpawnProbe, SyncAudit, WorldInfo, MAX_AUDIT_MODELS, MAX_LOOK_ITEMS, MAX_OUTFIT_ITEMS,
    MAX_SHOTS_PER_ACTION,
};
use nonovi_sync::{Command, Mode};

static INTERNAL_ERRORS: AtomicU64 = AtomicU64::new(0);

pub struct NvClient {
    udp: UdpClient,
    events: VecDeque<NvEvent>,
    refused: Option<String>,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default, PartialEq)]
pub struct NvVec3 {
    pub x: f32,
    pub y: f32,
    pub z: f32,
}

impl NvVec3 {
    fn arr(self) -> [f32; 3] {
        [self.x, self.y, self.z]
    }
    fn from(a: [f32; 3]) -> Self {
        Self { x: a[0], y: a[1], z: a[2] }
    }
}

pub const NV_KIND_PLAYER: i32 = 0;
pub const NV_KIND_VEHICLE: i32 = 1;
pub const NV_KIND_AMBIENT: i32 = 2;
pub const NV_KIND_AMBIENT_PED: i32 = 3;
pub const NV_CMD_NONE: i32 = 0;
pub const NV_CMD_STEER: i32 = 1;
pub const NV_CMD_SNAP: i32 = 2;
pub const NV_CMD_FREEZE: i32 = 3;

#[repr(C)]
#[derive(Clone, Copy)]
pub struct NvEvent {
    pub kind: i32,
    pub net_id: u32,
    pub local_ref: u32,
    pub client_id: i32,
    pub text: [u8; 128],
    /// Valeurs numériques propres à certains événements (voir l'en-tête C).
    pub values: [f32; 4],
}

impl NvEvent {
    fn new(kind: i32, net_id: u32, local_ref: u32, client_id: i32, text: &str) -> Self {
        let mut e = Self { kind, net_id, local_ref, client_id, text: [0; 128], values: [0.0; 4] };
        copy_str(&mut e.text, text);
        e
    }
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct NvRemoteInfo {
    pub net_id: u32,
    pub kind: i32,
    pub model: u64,
    pub owner: i32,
    pub driver: i32,
    /// Trafic : modèle du conducteur IA chez le propriétaire (0 : aucun).
    pub driver_model: u64,
    /// Personnage : santé de 0 à 1, et 1 s'il est mort chez son propriétaire.
    pub health: f32,
    pub dead: i32,
    /// Personnage : nombre d'éléments de sa tenue (0 : inconnue), à lire
    /// avec `nv_remote_outfit`.
    pub outfit_count: u32,
    /// Personnage passager : véhicule (identifiant réseau, 0 : aucun) et place (0 = premier passager).
    pub passenger_of: u32,
    pub passenger_seat: i32,
    /// Personnage : arme en main (hachage du jeu, 0 : mains nues).
    pub weapon: u32,
    /// Véhicule : carrosserie et moteur, de 0 à 1 (1 : neuf).
    pub body_health: f32,
    pub engine_health: f32,
    /// Joueur : étoiles de recherche (0 à 6).
    pub wanted: i32,
    /// Joueur : 1 s'il a un point GPS sur sa carte, à `waypoint`.
    pub has_waypoint: i32,
    pub waypoint: NvVec3,
    /// Véhicule : nombre d'éléments de son aspect (0 : inconnu), à lire avec
    /// `nv_remote_look`.
    pub look_count: u32,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct NvCommand {
    pub cmd: i32,
    pub pos: NvVec3,
    pub rot_deg: NvVec3,
    pub vel: NvVec3,
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct NvStatus {
    pub connected: i32,
    pub client_id: i32,
    pub host_id: i32,
    pub rtt_ms: f32,
    pub delay_ms: f32,
    pub jitter_ms: f32,
    pub remotes: u32,
    pub owned: u32,
    pub extrapolating: u32,
    pub stale: u32,
    pub max_error_m: f32,
    pub snaps: u32,
    pub io_errors: u64,
    pub internal_errors: u64,
    pub refused: [u8; 64],
    /// Perte des paquets venus du serveur (2 dernières secondes), en %.
    pub loss_pct: f32,
    /// Paquets reçus du serveur par seconde.
    pub recv_hz: f32,
}

/// Copie `s` dans `dst` en UTF-8 tronqué proprement, terminé par 0.
fn copy_str(dst: &mut [u8], s: &str) {
    let mut n = s.len().min(dst.len() - 1);
    while !s.is_char_boundary(n) {
        n -= 1;
    }
    dst[..n].copy_from_slice(&s.as_bytes()[..n]);
    dst[n] = 0;
}

fn guard<T>(fallback: T, f: impl FnOnce() -> T) -> T {
    match catch_unwind(AssertUnwindSafe(f)) {
        Ok(v) => v,
        Err(_) => {
            INTERNAL_ERRORS.fetch_add(1, Ordering::Relaxed);
            fallback
        }
    }
}

unsafe fn cstr<'a>(p: *const c_char) -> Option<&'a str> {
    if p.is_null() {
        return None;
    }
    unsafe { CStr::from_ptr(p) }.to_str().ok()
}

unsafe fn client<'a>(c: *mut NvClient) -> Option<&'a mut NvClient> {
    unsafe { c.as_mut() }
}

fn kind_to_c(k: EntityKind) -> i32 {
    match k {
        EntityKind::Player => NV_KIND_PLAYER,
        EntityKind::Vehicle => NV_KIND_VEHICLE,
        EntityKind::Ambient => NV_KIND_AMBIENT,
        EntityKind::AmbientPed => NV_KIND_AMBIENT_PED,
    }
}

fn opt_id(id: Option<u16>) -> i32 {
    id.map_or(-1, i32::from)
}

impl NvClient {
    /// Transforme les événements du client en événements C.
    fn drain_events(&mut self) {
        for e in self.udp.client.events.drain(..) {
            let ev = match e {
                Event::Connected(id) => NvEvent::new(1, 0, 0, id.into(), ""),
                Event::Disconnected => NvEvent::new(14, 0, 0, -1, "plus de réponse du serveur : reconnexion"),
                Event::Refused(r) => {
                    let text = format!("{r:?}");
                    self.refused = Some(text.clone());
                    NvEvent::new(2, 0, 0, -1, &text)
                }
                Event::PlayerJoined(id, name) => NvEvent::new(3, 0, 0, id.into(), &name),
                Event::PlayerLeft(id) => NvEvent::new(4, 0, 0, id.into(), ""),
                Event::Spawned { net_id, local_ref } => NvEvent::new(5, net_id, local_ref.unwrap_or(0), -1, ""),
                Event::Despawned(net_id) => NvEvent::new(6, net_id, 0, -1, ""),
                Event::OwnerChanged { net_id, owner } => NvEvent::new(7, net_id, 0, opt_id(owner), ""),
                Event::OwnershipGained { net_id, local_ref } => NvEvent::new(8, net_id, local_ref, -1, ""),
                Event::OwnershipLost { net_id, local_ref } => NvEvent::new(9, net_id, local_ref, -1, ""),
                Event::Rejected(what) => NvEvent::new(10, 0, 0, -1, &what),
                Event::HostChanged(host) => NvEvent::new(11, 0, 0, opt_id(host), ""),
                Event::Damaged { local_ref, amount, from } => {
                    let mut ev = NvEvent::new(12, 0, local_ref, opt_id(from), "");
                    ev.values[0] = amount;
                    ev
                }
                Event::Action { net_id, action } => {
                    let packed = u32::from(action.flags) | (u32::from(action.shots) << 8);
                    let mut ev = NvEvent::new(15, net_id, packed, -1, "");
                    ev.values = [action.aim_pitch, action.aim_yaw, 0.0, 0.0];
                    ev
                }
                Event::World(w) => {
                    let mut ev = NvEvent::new(13, w.weather_prev, w.weather_next, -1, "");
                    ev.values = [f32::from(w.hour), f32::from(w.minute), w.weather_blend, 0.0];
                    ev
                }
            };
            self.events.push_back(ev);
        }
    }
}

#[no_mangle]
pub unsafe extern "C" fn nv_connect(
    server: *const c_char,
    name: *const c_char,
    password: *const c_char,
) -> *mut NvClient {
    guard(std::ptr::null_mut(), || {
        let (Some(server), Some(name)) = (unsafe { cstr(server) }, unsafe { cstr(name) }) else {
            return std::ptr::null_mut();
        };
        let password = unsafe { cstr(password) }.unwrap_or("");
        match UdpClient::connect(server, name, password) {
            Ok(udp) => Box::into_raw(Box::new(NvClient { udp, events: VecDeque::new(), refused: None })),
            Err(_) => std::ptr::null_mut(),
        }
    })
}

#[no_mangle]
pub unsafe extern "C" fn nv_destroy(c: *mut NvClient) {
    guard((), || {
        if !c.is_null() {
            let mut b = unsafe { Box::from_raw(c) };
            b.udp.disconnect();
        }
    })
}

#[no_mangle]
pub unsafe extern "C" fn nv_pump(c: *mut NvClient) -> u64 {
    guard(0, || {
        let Some(c) = (unsafe { client(c) }) else { return 0 };
        let now = c.udp.pump();
        c.drain_events();
        now
    })
}

#[no_mangle]
pub unsafe extern "C" fn nv_poll_event(c: *mut NvClient, out: *mut NvEvent) -> i32 {
    guard(0, || {
        let (Some(c), Some(out)) = (unsafe { client(c) }, unsafe { out.as_mut() }) else { return 0 };
        match c.events.pop_front() {
            Some(e) => {
                *out = e;
                1
            }
            None => 0,
        }
    })
}

#[no_mangle]
pub unsafe extern "C" fn nv_spawn(c: *mut NvClient, kind: i32, model: u64) -> u32 {
    guard(0, || {
        let Some(c) = (unsafe { client(c) }) else { return 0 };
        let kind = match kind {
            NV_KIND_VEHICLE => EntityKind::Vehicle,
            NV_KIND_AMBIENT => EntityKind::Ambient,
            NV_KIND_AMBIENT_PED => EntityKind::AmbientPed,
            _ => EntityKind::Player,
        };
        c.udp.client.spawn(kind, model)
    })
}

#[no_mangle]
pub unsafe extern "C" fn nv_net_id(c: *mut NvClient, local_ref: u32) -> u32 {
    guard(0, || unsafe { client(c) }.and_then(|c| c.udp.client.net_id(local_ref)).unwrap_or(0))
}

#[no_mangle]
pub unsafe extern "C" fn nv_set_owned(c: *mut NvClient, local_ref: u32, pos: NvVec3, rot_deg: NvVec3, vel: NvVec3) {
    guard((), || {
        let Some(c) = (unsafe { client(c) }) else { return };
        // Un NaN (entité en cours de chargement) serait rejeté par le serveur : on ne l'envoie pas.
        let all = [pos.arr(), rot_deg.arr(), vel.arr()];
        if all.iter().flatten().all(|v| v.is_finite()) {
            c.udp.client.set_owned_state(local_ref, pos.arr(), rot_deg.arr(), vel.arr());
        }
    })
}

#[no_mangle]
pub unsafe extern "C" fn nv_despawn(c: *mut NvClient, local_ref: u32) {
    guard((), || {
        if let Some(c) = unsafe { client(c) } {
            c.udp.client.despawn(local_ref);
        }
    })
}

#[no_mangle]
pub unsafe extern "C" fn nv_set_driver(c: *mut NvClient, local_ref: u32, driver: i32) {
    guard((), || {
        let Some(c) = (unsafe { client(c) }) else { return };
        let driver = u16::try_from(driver).ok();
        c.udp.client.set_info(local_ref, |i| i.seats = vec![driver]);
    })
}

/// Trafic : modèle du conducteur IA d'un véhicule possédé (0 : aucun).
#[no_mangle]
pub unsafe extern "C" fn nv_set_driver_model(c: *mut NvClient, local_ref: u32, model: u64) {
    guard((), || {
        if let Some(c) = unsafe { client(c) } {
            c.udp.client.set_info(local_ref, |i| i.driver_model = model);
        }
    })
}

/// Personnage possédé : santé (0 à 1) et mort.
#[no_mangle]
pub unsafe extern "C" fn nv_set_health(c: *mut NvClient, local_ref: u32, health: f32, dead: i32) {
    guard((), || {
        if let Some(c) = unsafe { client(c) } {
            let health = if health.is_finite() { health.clamp(0.0, 1.0) } else { 0.0 };
            c.udp.client.set_info(local_ref, |i| {
                i.health = health;
                i.dead = dead != 0;
            });
        }
    })
}

/// Véhicule possédé : carrosserie et moteur (0 à 1) et épave. Envoyé
/// seulement s'ils changent : arrondir avant d'appeler.
#[no_mangle]
pub unsafe extern "C" fn nv_set_vehicle_health(c: *mut NvClient, local_ref: u32, body: f32, engine: f32, wrecked: i32) {
    guard((), || {
        if let Some(c) = unsafe { client(c) } {
            let norm = |v: f32| if v.is_finite() { v.clamp(0.0, 1.0) } else { 1.0 };
            c.udp.client.set_info(local_ref, |i| {
                i.body_health = norm(body);
                i.engine_health = norm(engine);
                i.dead = wrecked != 0;
            });
        }
    })
}

/// Audit de désynchronisation (voir `SyncAudit` du protocole), en C.
/// `failed_models` : `failed_count` premiers éléments valides (8 au plus).
#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct NvAudit {
    pub game_vehicles: u32,
    pub game_peds: u32,
    pub private_vehicles: u32,
    pub private_peds: u32,
    pub copies_expected: u32,
    pub copies_missing: u32,
    pub create_failed: u32,
    pub failed_count: u32,
    pub failed_models: [u64; 8],
    pub vehicle_error_mean_m: f32,
    pub vehicle_error_p95_m: f32,
    pub ped_error_mean_m: f32,
    pub ped_error_p95_m: f32,
    pub snaps: u32,
    pub spawn_mode: u32,
    pub spawn_hooks: u32,
    pub ped_seen: u32,
    pub ped_blocked: u32,
    pub vehicle_seen: u32,
    pub vehicle_blocked: u32,
    pub script_thread_peds: u32,
    pub script_thread_vehicles: u32,
    pub game_peds_near: u32,
    pub game_peds_near_blocked: u32,
    pub game_vehicles_near: u32,
    pub copies_blocked: u32,
}

fn sat16(v: u32) -> u16 {
    v.min(u32::from(u16::MAX)) as u16
}

impl NvAudit {
    fn to_protocol(&self) -> SyncAudit {
        let n = (self.failed_count as usize).min(self.failed_models.len()).min(MAX_AUDIT_MODELS);
        SyncAudit {
            game_vehicles: sat16(self.game_vehicles),
            game_peds: sat16(self.game_peds),
            private_vehicles: sat16(self.private_vehicles),
            private_peds: sat16(self.private_peds),
            copies_expected: sat16(self.copies_expected),
            copies_missing: sat16(self.copies_missing),
            create_failed: sat16(self.create_failed),
            failed_models: self.failed_models[..n].to_vec(),
            spawn: SpawnProbe {
                mode: self.spawn_mode.min(255) as u8,
                hooks: (self.spawn_hooks & 3) as u8,
                ped_seen: self.ped_seen,
                ped_blocked: self.ped_blocked,
                vehicle_seen: self.vehicle_seen,
                vehicle_blocked: self.vehicle_blocked,
                script_thread_peds: self.script_thread_peds,
                script_thread_vehicles: self.script_thread_vehicles,
                game_peds_near: self.game_peds_near,
                game_peds_near_blocked: self.game_peds_near_blocked,
                game_vehicles_near: self.game_vehicles_near,
                copies_blocked: self.copies_blocked,
            },
            // Mesurés par le client Rust.
            ..Default::default()
        }
    }

    fn from_protocol(a: &SyncAudit) -> Self {
        let mut out = NvAudit {
            game_vehicles: a.game_vehicles.into(),
            game_peds: a.game_peds.into(),
            private_vehicles: a.private_vehicles.into(),
            private_peds: a.private_peds.into(),
            copies_expected: a.copies_expected.into(),
            copies_missing: a.copies_missing.into(),
            create_failed: a.create_failed.into(),
            vehicle_error_mean_m: a.vehicle_error_mean_m,
            vehicle_error_p95_m: a.vehicle_error_p95_m,
            ped_error_mean_m: a.ped_error_mean_m,
            ped_error_p95_m: a.ped_error_p95_m,
            snaps: a.snaps.into(),
            spawn_mode: a.spawn.mode.into(),
            spawn_hooks: a.spawn.hooks.into(),
            ped_seen: a.spawn.ped_seen,
            ped_blocked: a.spawn.ped_blocked,
            vehicle_seen: a.spawn.vehicle_seen,
            vehicle_blocked: a.spawn.vehicle_blocked,
            script_thread_peds: a.spawn.script_thread_peds,
            script_thread_vehicles: a.spawn.script_thread_vehicles,
            game_peds_near: a.spawn.game_peds_near,
            game_peds_near_blocked: a.spawn.game_peds_near_blocked,
            game_vehicles_near: a.spawn.game_vehicles_near,
            copies_blocked: a.spawn.copies_blocked,
            ..Default::default()
        };
        for (i, m) in a.failed_models.iter().take(8).enumerate() {
            out.failed_models[i] = *m;
            out.failed_count = i as u32 + 1;
        }
        out
    }
}

/// Ferme la fenêtre d'audit avec les mesures du jeu (toutes les 2 s) ; le
/// client ajoute écarts et recalages et l'envoie au serveur.
#[no_mangle]
pub unsafe extern "C" fn nv_send_audit(c: *mut NvClient, audit: *const NvAudit) {
    guard((), || {
        if let (Some(c), Some(a)) = (unsafe { client(c) }, unsafe { audit.as_ref() }) {
            c.udp.client.send_audit(a.to_protocol());
        }
    })
}

/// Dernier audit envoyé, complet (écarts compris). Renvoie 1 et remplit
/// *out, 0 si aucun audit n'a encore été envoyé.
#[no_mangle]
pub unsafe extern "C" fn nv_last_audit(c: *mut NvClient, out: *mut NvAudit) -> i32 {
    guard(0, || {
        let (Some(c), Some(out)) = (unsafe { client(c) }, unsafe { out.as_mut() }) else { return 0 };
        match c.udp.client.last_audit() {
            Some(a) => {
                *out = NvAudit::from_protocol(a);
                1
            }
            None => 0,
        }
    })
}

/// Mon personnage : étoiles de recherche (0 à 6).
#[no_mangle]
pub unsafe extern "C" fn nv_set_wanted(c: *mut NvClient, local_ref: u32, stars: i32) {
    guard((), || {
        if let Some(c) = unsafe { client(c) } {
            c.udp.client.set_info(local_ref, |i| i.wanted = stars.clamp(0, 6) as u8);
        }
    })
}

/// Mon personnage : point GPS de ma carte (`has` = 0 : aucun). Envoyé
/// seulement s'il change.
#[no_mangle]
pub unsafe extern "C" fn nv_set_waypoint(c: *mut NvClient, local_ref: u32, has: i32, pos: NvVec3) {
    guard((), || {
        if let Some(c) = unsafe { client(c) } {
            let wp = (has != 0 && pos.x.is_finite() && pos.y.is_finite() && pos.z.is_finite())
                .then_some([pos.x, pos.y, pos.z]);
            c.udp.client.set_info(local_ref, |i| i.waypoint = wp);
        }
    })
}

/// Personnage possédé : vêtements portés (`n` éléments de collection de
/// tenue, au plus `MAX_OUTFIT_ITEMS` gardés). Envoyé seulement s'ils changent.
#[no_mangle]
pub unsafe extern "C" fn nv_set_outfit(c: *mut NvClient, local_ref: u32, items: *const u64, n: u32) {
    guard((), || {
        let Some(c) = (unsafe { client(c) }) else { return };
        let n = (n as usize).min(MAX_OUTFIT_ITEMS);
        let list: Vec<u64> = if items.is_null() || n == 0 {
            Vec::new()
        } else {
            unsafe { std::slice::from_raw_parts(items, n) }.to_vec()
        };
        c.udp.client.set_info(local_ref, |i| i.outfit = list);
    })
}

/// Véhicule possédé : son aspect (`n` « mod items », au plus
/// `MAX_LOOK_ITEMS` gardés). Envoyé seulement s'il change.
#[no_mangle]
pub unsafe extern "C" fn nv_set_look(c: *mut NvClient, local_ref: u32, items: *const u32, n: u32) {
    guard((), || {
        let Some(c) = (unsafe { client(c) }) else { return };
        let n = (n as usize).min(MAX_LOOK_ITEMS);
        let list: Vec<u32> = if items.is_null() || n == 0 {
            Vec::new()
        } else {
            unsafe { std::slice::from_raw_parts(items, n) }.to_vec()
        };
        c.udp.client.set_info(local_ref, |i| i.look = list);
    })
}

/// Personnage possédé : assis comme passager dans le véhicule `vehicle`
/// (identifiant réseau, 0 : nulle part) à la place `seat` (0 = premier passager).
#[no_mangle]
pub unsafe extern "C" fn nv_set_passenger(c: *mut NvClient, local_ref: u32, vehicle: u32, seat: i32) {
    guard((), || {
        if let Some(c) = unsafe { client(c) } {
            let v = if vehicle != 0 && (0..=255).contains(&seat) { Some((vehicle, seat as u8)) } else { None };
            c.udp.client.set_info(local_ref, |i| i.passenger_of = v);
        }
    })
}

/// Personnage possédé : arme en main (hachage du jeu, 0 : mains nues).
#[no_mangle]
pub unsafe extern "C" fn nv_set_weapon(c: *mut NvClient, local_ref: u32, weapon: u32) {
    guard((), || {
        if let Some(c) = unsafe { client(c) } {
            c.udp.client.set_info(local_ref, |i| i.weapon = weapon);
        }
    })
}

/// Gestes du personnage possédé `local_ref` (voir `NV_ACT_*` dans l'en-tête).
#[no_mangle]
pub unsafe extern "C" fn nv_send_action(
    c: *mut NvClient,
    local_ref: u32,
    flags: u32,
    shots: u32,
    aim_pitch_deg: f32,
    aim_yaw_deg: f32,
) {
    guard((), || {
        if let Some(c) = unsafe { client(c) } {
            let finite = |v: f32| if v.is_finite() { v } else { 0.0 };
            let action = PedAction {
                flags: (flags & u32::from(PedAction::ALL)) as u8,
                shots: shots.min(u32::from(MAX_SHOTS_PER_ACTION)) as u8,
                aim_pitch: finite(aim_pitch_deg),
                aim_yaw: finite(aim_yaw_deg),
            };
            c.udp.client.send_action(local_ref, action);
        }
    })
}

/// Tenue du personnage distant `net_id` : copie au plus `cap` éléments dans
/// `out` et renvoie leur nombre total (0 si inconnue).
#[no_mangle]
pub unsafe extern "C" fn nv_remote_outfit(c: *mut NvClient, net_id: u32, out: *mut u64, cap: u32) -> u32 {
    guard(0, || {
        let Some(c) = (unsafe { client(c) }) else { return 0 };
        let Some(r) = c.udp.client.remotes.get(&net_id) else { return 0 };
        let list = &r.info.outfit;
        if !out.is_null() {
            let k = list.len().min(cap as usize);
            unsafe { std::ptr::copy_nonoverlapping(list.as_ptr(), out, k) };
        }
        list.len() as u32
    })
}

/// Aspect du véhicule distant `net_id` : copie au plus `cap` éléments dans
/// `out` et renvoie leur nombre total (0 si inconnu).
#[no_mangle]
pub unsafe extern "C" fn nv_remote_look(c: *mut NvClient, net_id: u32, out: *mut u32, cap: u32) -> u32 {
    guard(0, || {
        let Some(c) = (unsafe { client(c) }) else { return 0 };
        let Some(r) = c.udp.client.remotes.get(&net_id) else { return 0 };
        let list = &r.info.look;
        if !out.is_null() {
            let k = list.len().min(cap as usize);
            unsafe { std::ptr::copy_nonoverlapping(list.as_ptr(), out, k) };
        }
        list.len() as u32
    })
}

/// Coup porté à la copie du personnage distant `net_id` (points de vie perdus).
#[no_mangle]
pub unsafe extern "C" fn nv_damage(c: *mut NvClient, net_id: u32, amount: f32) {
    guard((), || {
        if let Some(c) = unsafe { client(c) } {
            c.udp.client.send_damage(net_id, amount);
        }
    })
}

/// Hôte : heure et météo de son monde.
#[no_mangle]
pub unsafe extern "C" fn nv_set_world(
    c: *mut NvClient,
    hour: i32,
    minute: i32,
    weather_prev: u32,
    weather_next: u32,
    weather_blend: f32,
) {
    guard((), || {
        if let Some(c) = unsafe { client(c) } {
            c.udp.client.send_world(WorldInfo {
                hour: hour.clamp(0, 23) as u8,
                minute: minute.clamp(0, 59) as u8,
                weather_prev,
                weather_next,
                weather_blend: if weather_blend.is_finite() { weather_blend.clamp(0.0, 1.0) } else { 0.0 },
            });
        }
    })
}

#[no_mangle]
pub unsafe extern "C" fn nv_take_ownership(c: *mut NvClient, net_id: u32) {
    guard((), || {
        if let Some(c) = unsafe { client(c) } {
            c.udp.client.take_ownership(net_id);
        }
    })
}

#[no_mangle]
pub unsafe extern "C" fn nv_remote_count(c: *mut NvClient) -> u32 {
    guard(0, || unsafe { client(c) }.map_or(0, |c| c.udp.client.remotes.len() as u32))
}

#[no_mangle]
pub unsafe extern "C" fn nv_remote_at(c: *mut NvClient, index: u32, out: *mut NvRemoteInfo) -> i32 {
    guard(0, || {
        let (Some(c), Some(out)) = (unsafe { client(c) }, unsafe { out.as_mut() }) else { return 0 };
        let Some((&net_id, r)) = c.udp.client.remotes.iter().nth(index as usize) else { return 0 };
        *out = NvRemoteInfo {
            net_id,
            kind: kind_to_c(r.kind),
            model: r.model,
            owner: opt_id(r.owner),
            driver: opt_id(r.info.seats.first().copied().flatten()),
            driver_model: r.info.driver_model,
            health: if r.info.version == 0 { 1.0 } else { r.info.health },
            dead: i32::from(r.info.dead),
            outfit_count: r.info.outfit.len() as u32,
            passenger_of: r.info.passenger_of.map_or(0, |(v, _)| v),
            passenger_seat: r.info.passenger_of.map_or(-1, |(_, s)| i32::from(s)),
            weapon: r.info.weapon,
            body_health: if r.info.version == 0 { 1.0 } else { r.info.body_health.clamp(0.0, 1.0) },
            engine_health: if r.info.version == 0 { 1.0 } else { r.info.engine_health.clamp(0.0, 1.0) },
            wanted: i32::from(r.info.wanted),
            has_waypoint: i32::from(r.info.waypoint.is_some()),
            waypoint: r.info.waypoint.map_or(NvVec3::default(), |[x, y, z]| NvVec3 { x, y, z }),
            look_count: r.info.look.len() as u32,
        };
        1
    })
}

#[no_mangle]
pub unsafe extern "C" fn nv_remote_command(
    c: *mut NvClient,
    net_id: u32,
    local_pos: *const NvVec3,
    out: *mut NvCommand,
) -> i32 {
    guard(0, || {
        let (Some(c), Some(out)) = (unsafe { client(c) }, unsafe { out.as_mut() }) else { return 0 };
        if !c.udp.client.remotes.contains_key(&net_id) {
            return 0;
        }
        let local = unsafe { local_pos.as_ref() }.map(|p| p.arr()).filter(|p| p.iter().all(|v| v.is_finite()));
        let now = c.udp.now_us();
        *out = match c.udp.client.remote_command(net_id, local, now) {
            None => NvCommand::default(),
            Some((cmd, target)) => match cmd {
                Command::Steer { vel, rot } => NvCommand {
                    cmd: NV_CMD_STEER,
                    pos: NvVec3::from(target.pos),
                    rot_deg: NvVec3::from(rot),
                    vel: NvVec3::from(vel),
                },
                Command::Snap { pos, rot, vel } => NvCommand {
                    cmd: NV_CMD_SNAP,
                    pos: NvVec3::from(pos),
                    rot_deg: NvVec3::from(rot),
                    vel: NvVec3::from(vel),
                },
                Command::Freeze { pos, rot } => NvCommand {
                    cmd: NV_CMD_FREEZE,
                    pos: NvVec3::from(pos),
                    rot_deg: NvVec3::from(rot),
                    vel: NvVec3::default(),
                },
            },
        };
        1
    })
}

#[no_mangle]
pub unsafe extern "C" fn nv_get_status(c: *mut NvClient, out: *mut NvStatus) {
    guard((), || {
        let (Some(c), Some(out)) = (unsafe { client(c) }, unsafe { out.as_mut() }) else { return };
        let cl = &c.udp.client;
        let t = cl.render_time(c.udp.now_us());
        let (mut extrapolating, mut stale) = (0, 0);
        for r in cl.remotes.values() {
            match r.buffer.sample(t).map(|s| s.mode) {
                Some(Mode::Extrapolated { .. }) => extrapolating += 1,
                Some(Mode::Stale { .. }) => stale += 1,
                _ => {}
            }
        }
        let mut refused = [0u8; 64];
        copy_str(&mut refused, c.refused.as_deref().unwrap_or(""));
        *out = NvStatus {
            connected: i32::from(cl.is_connected()),
            client_id: opt_id(cl.id),
            host_id: opt_id(cl.host),
            rtt_ms: cl.clock.last_rtt_us().unwrap_or(0) as f32 / 1000.0,
            delay_ms: cl.jitter.delay_us() as f32 / 1000.0,
            jitter_ms: cl.jitter.jitter_us() as f32 / 1000.0,
            remotes: cl.remotes.len() as u32,
            owned: cl.owned.len() as u32,
            extrapolating,
            stale,
            max_error_m: cl.counters.max_error_m,
            snaps: u32::from(cl.counters.snaps),
            io_errors: c.udp.io_errors,
            internal_errors: INTERNAL_ERRORS.load(Ordering::Relaxed),
            refused,
            loss_pct: cl.download_loss_pct(c.udp.now_us()),
            recv_hz: cl.recv_rate_hz(c.udp.now_us()),
        };
    })
}
