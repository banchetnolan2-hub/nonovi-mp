use std::collections::{BTreeMap, HashMap, VecDeque};
use std::net::SocketAddr;

use nonovi_protocol::*;

use crate::diagnostics::{self, Diagnostics};

/// Réglages du serveur.
#[derive(Debug, Clone)]
pub struct Config {
    pub password: String,
    pub max_players: usize,
    /// Fréquence de diffusion des états aux joueurs proches.
    pub send_rate_hz: u16,
    /// Au-delà de cette distance, les états sont envoyés 6 fois moins souvent.
    pub near_distance_m: f32,
    /// Délai sans paquet avant de considérer un joueur comme parti.
    pub timeout_us: u64,
    /// Nombre maximal d'entités par joueur.
    pub max_entities_per_client: usize,
    /// Un véhicule sans propriétaire depuis ce délai est supprimé.
    pub orphan_timeout_us: u64,
    /// Nombre maximal de véhicules du trafic partagés (tous joueurs confondus).
    pub max_ambient: usize,
    /// Passants partagés au plus (tous joueurs confondus).
    pub max_ambient_peds: usize,
    /// Part d'un seul joueur (sa zone) dans ces deux totaux.
    pub max_ambient_per_client: usize,
    pub max_ambient_peds_per_client: usize,
    /// Monde permanent : une voiture du trafic sans propriétaire (tous les
    /// joueurs proches partis) reste dans le monde partagé ce temps-là, pour
    /// les joueurs qui reviennent.
    pub ambient_keep_us: u64,
    /// Quand son propriétaire part, une voiture du trafic va au nouvel hôte
    /// seulement s'il est à moins de cette distance ; sinon elle attend, sans
    /// propriétaire, qu'un joueur s'en approche (son jeu ne pourrait pas
    /// simuler une voiture à l'autre bout de la carte).
    pub handover_distance_m: f32,
}

impl Default for Config {
    fn default() -> Self {
        Self {
            password: String::new(),
            max_players: 16,
            send_rate_hz: 30,
            near_distance_m: 300.0,
            timeout_us: 20_000_000,
            max_entities_per_client: 32,
            orphan_timeout_us: 300_000_000,
            max_ambient: 120,
            max_ambient_peds: 48,
            max_ambient_per_client: 56,
            max_ambient_peds_per_client: 24,
            ambient_keep_us: 30 * 60 * 1_000_000,
            handover_distance_m: 300.0,
        }
    }
}

/// Un datagramme à envoyer.
pub type Outgoing = (SocketAddr, Vec<u8>);

const FAR_DIVIDER: u64 = 6;
/// Un audit de désynchronisation par joueur au plus est écrit dans la
/// console à cet intervalle (le reste est sur la page de diagnostic).
const AUDIT_LOG_EVERY_US: u64 = 10_000_000;

/// Résumé d'un audit sur une ligne, pour la console du serveur.
pub(crate) fn audit_line(a: &SyncAudit) -> String {
    let p = &a.spawn;
    let mode = match p.mode {
        SpawnProbe::MODE_OBSERVE => "observe",
        SpawnProbe::MODE_BLOCK_PEDS => "bloque passants",
        SpawnProbe::MODE_BLOCK_ALL => "bloque tout",
        _ => "absent",
    };
    format!(
        "jeu {}v/{}p dont privés {}v/{}p ; copies {}/{} manquantes ; créations refusées {} ; \
         écart véh {:.1}/{:.1} m, pers {:.1}/{:.1} m (moy/p95) ; recalages {} ; \
         filtre {mode} crochets {}{} vus {}p/{}v bloqués {}p/{}v fil script {}p/{}v proches {}p ({} bloqués) copies bloquées {}",
        a.game_vehicles,
        a.game_peds,
        a.private_vehicles,
        a.private_peds,
        a.copies_missing,
        a.copies_expected,
        a.create_failed,
        a.vehicle_error_mean_m,
        a.vehicle_error_p95_m,
        a.ped_error_mean_m,
        a.ped_error_p95_m,
        a.snaps,
        if p.hooks & SpawnProbe::HOOK_PED != 0 { "P" } else { "-" },
        if p.hooks & SpawnProbe::HOOK_VEHICLE != 0 { "V" } else { "-" },
        p.ped_seen,
        p.vehicle_seen,
        p.ped_blocked,
        p.vehicle_blocked,
        p.script_thread_peds,
        p.script_thread_vehicles,
        p.game_peds_near,
        p.game_peds_near_blocked,
        p.copies_blocked,
    )
}
/// États d'une entité relayés au plus par tick (les plus récents).
const MAX_FRESH_STATES: usize = 4;
const RELIABLE_PER_PACKET: usize = 16;
const EVENT_LOG: usize = 200;
/// Une session muette depuis plus longtemps est remplacée par une nouvelle
/// connexion du même joueur (le client se déclare perdu au bout de 5 s).
const REPLACE_SILENT_US: u64 = 3_000_000;
/// Plus gros coup transmis (points de vie). Au-delà, c'est un bug de client, pas un tir.
const MAX_HIT: f32 = 400.0;

pub(crate) struct Client {
    pub id: ClientId,
    pub name: String,
    pub addr: SocketAddr,
    pub joined_us: u64,
    pub last_heard_us: u64,
    pub tx: ReliableSender,
    pub rx: ReliableReceiver,
    pub seq_out: u32,
    pub unreliable_out: Vec<Message>,
    /// Pings reçus : (heure client, heure serveur de réception).
    pub pending_pongs: Vec<(u64, u64)>,
    /// États à envoyer à ce joueur au prochain tick (plusieurs par entité possibles).
    pub states_out: Vec<EntityState>,
    pub stats: diagnostics::ClientStats,
    pub report: Option<ClientReport>,
    /// Dernier audit de désynchronisation reçu et son heure d'arrivée.
    pub audit: Option<(SyncAudit, u64)>,
    /// Dernier audit écrit dans le journal de la console.
    pub audit_logged_us: u64,
}

pub(crate) struct Entity {
    pub kind: EntityKind,
    pub model: u64,
    pub owner: Option<ClientId>,
    pub created_us: u64,
    pub last_state: Option<EntityState>,
    pub last_state_recv_us: u64,
    pub states_received: u64,
    pub info: VehicleInfo,
    /// États reçus depuis la dernière diffusion, du plus ancien au plus récent
    /// (au plus [`MAX_FRESH_STATES`]). Avant, seul le dernier était relayé : le
    /// joueur envoie au rythme de ses images, décalé du tick du serveur, et deux
    /// états arrivés dans le même tick en perdaient un (trous dans la
    /// trajectoire chez les autres, donc des à-coups). Constat de VI-MP
    /// (docs/SYNC-V2.md, « one pose in five was lost on a perfect network »).
    pub fresh: Vec<EntityState>,
    /// Depuis quand l'entité n'a plus de propriétaire.
    pub orphaned_since_us: Option<u64>,
}

pub struct Server {
    pub(crate) cfg: Config,
    pub(crate) clients: HashMap<SocketAddr, Client>,
    pub(crate) entities: BTreeMap<NetId, Entity>,
    next_client_id: ClientId,
    next_net_id: NetId,
    /// Le joueur dont le monde fait référence : le premier arrivé, puis le plus
    /// ancien des joueurs restants s'il part.
    pub(crate) host: Option<ClientId>,
    /// Dernière heure et météo envoyées par l'hôte, pour les nouveaux venus.
    world: Option<WorldInfo>,
    tick_count: u64,
    pub(crate) events: VecDeque<(u64, String)>,
    pub(crate) counters: diagnostics::ServerCounters,
}

impl Server {
    pub fn new(cfg: Config) -> Self {
        Self {
            cfg,
            clients: HashMap::new(),
            entities: BTreeMap::new(),
            next_client_id: 1,
            next_net_id: 1,
            host: None,
            world: None,
            tick_count: 0,
            events: VecDeque::new(),
            counters: Default::default(),
        }
    }

    pub fn config(&self) -> &Config {
        &self.cfg
    }

    pub(crate) fn log(&mut self, now_us: u64, msg: String) {
        tracing::info!("{msg}");
        self.events.push_back((now_us, msg));
        if self.events.len() > EVENT_LOG {
            self.events.pop_front();
        }
    }

    fn client_id_of(&self, addr: SocketAddr) -> Option<ClientId> {
        self.clients.get(&addr).map(|c| c.id)
    }

    fn broadcast_reliable(&mut self, msg: Message, except: Option<ClientId>) {
        for c in self.clients.values_mut() {
            if Some(c.id) != except {
                c.tx.push(msg.clone());
            }
        }
    }

    /// Traite un datagramme reçu. Les réponses partent au prochain [`Server::tick`],
    /// sauf un refus de connexion, renvoyé immédiatement (l'expéditeur n'a pas de session).
    pub fn handle(&mut self, from: SocketAddr, bytes: &[u8], now_us: u64) -> Vec<Outgoing> {
        self.counters.bytes_in += bytes.len() as u64;
        self.counters.packets_in += 1;
        let packet = match decode(bytes) {
            Ok(p) => p,
            Err(e) => {
                self.counters.decode_errors += 1;
                if let Some(c) = self.clients.get_mut(&from) {
                    c.stats.decode_errors += 1;
                }
                tracing::debug!(%from, "paquet rejeté : {e}");
                return Vec::new();
            }
        };
        if packet.protocol != PROTOCOL_VERSION {
            return self.refuse(from, RefuseReason::WrongProtocol, now_us);
        }

        if !self.clients.contains_key(&from) {
            // Seul un Hello peut ouvrir une session.
            let hello = packet.reliable.iter().find_map(|(_, m)| match m {
                Message::Hello { protocol, name, password } => Some((*protocol, name.clone(), password.clone())),
                _ => None,
            });
            let Some((protocol, name, password)) = hello else { return Vec::new() };
            // Reconnexion : le même joueur revient depuis un autre port alors que
            // son ancienne session est muette. On remplace l'ancienne au lieu de
            // refuser le nom (sinon il attendrait l'expiration complète).
            if protocol == PROTOCOL_VERSION && password == self.cfg.password {
                let stale = self
                    .clients
                    .values()
                    .find(|c| {
                        c.name.eq_ignore_ascii_case(name.trim())
                            && now_us.saturating_sub(c.last_heard_us) > REPLACE_SILENT_US
                    })
                    .map(|c| c.addr);
                if let Some(old) = stale {
                    self.drop_client(old, "reconnecté depuis une autre adresse", now_us);
                }
            }
            if let Some(reason) = self.check_hello(protocol, &name, &password) {
                return self.refuse(from, reason, now_us);
            }
            self.accept(from, name, now_us);
        }

        let client = self.clients.get_mut(&from).expect("session ouverte ci-dessus");
        client.last_heard_us = now_us;
        if packet.seq != 0 {
            // La séquence 0 porte un audit seul (hors comptage de la perte).
            client.stats.on_packet(packet.seq, bytes.len());
        }
        client.tx.ack(&packet.acks);
        let mut messages = Vec::new();
        for (id, msg) in packet.reliable {
            if let Some(m) = client.rx.receive(id, msg) {
                messages.push(m);
            }
        }
        messages.extend(packet.unreliable);
        for m in messages {
            self.on_message(from, m, now_us);
        }
        Vec::new()
    }

    fn check_hello(&self, protocol: u16, name: &str, password: &str) -> Option<RefuseReason> {
        if protocol != PROTOCOL_VERSION {
            return Some(RefuseReason::WrongProtocol);
        }
        if password != self.cfg.password {
            return Some(RefuseReason::WrongPassword);
        }
        let n = name.trim();
        if n.is_empty() || n.chars().count() > 24 || n.chars().any(char::is_control) {
            return Some(RefuseReason::InvalidName);
        }
        if self.clients.values().any(|c| c.name.eq_ignore_ascii_case(n)) {
            return Some(RefuseReason::NameTaken);
        }
        if self.clients.len() >= self.cfg.max_players {
            return Some(RefuseReason::ServerFull);
        }
        None
    }

    fn refuse(&mut self, to: SocketAddr, reason: RefuseReason, now_us: u64) -> Vec<Outgoing> {
        self.log(now_us, format!("connexion refusée pour {to} : {reason:?}"));
        let p = Packet {
            protocol: PROTOCOL_VERSION,
            seq: 0,
            reliable: vec![],
            acks: vec![],
            unreliable: vec![Message::Refused { reason }],
        };
        let bytes = encode(&p).expect("refus toujours petit");
        self.counters.bytes_out += bytes.len() as u64;
        vec![(to, bytes)]
    }

    fn accept(&mut self, addr: SocketAddr, name: String, now_us: u64) {
        let id = self.next_client_id;
        self.next_client_id = self.next_client_id.wrapping_add(1).max(1);
        let name = name.trim().to_string();
        let mut c = Client {
            id,
            name: name.clone(),
            addr,
            joined_us: now_us,
            last_heard_us: now_us,
            tx: ReliableSender::default(),
            rx: ReliableReceiver::default(),
            seq_out: 0,
            unreliable_out: Vec::new(),
            pending_pongs: Vec::new(),
            states_out: Vec::new(),
            stats: Default::default(),
            report: None,
            audit: None,
            audit_logged_us: 0,
        };
        c.tx.push(Message::Welcome { client_id: id, server_time_us: now_us, send_rate_hz: self.cfg.send_rate_hz });
        // État du monde pour le nouveau venu.
        for other in self.clients.values() {
            c.tx.push(Message::PlayerJoined { client_id: other.id, name: other.name.clone() });
        }
        for (&net_id, e) in &self.entities {
            c.tx.push(Message::Spawned { net_id, kind: e.kind, model: e.model, owner: e.owner, local_ref: None });
            if e.info.version > 0 {
                c.tx.push(Message::VehicleChanged { net_id, info: e.info.clone() });
            }
        }
        self.broadcast_reliable(Message::PlayerJoined { client_id: id, name: name.clone() }, None);
        if self.host.is_none() {
            self.host = Some(id);
            self.broadcast_reliable(Message::HostChanged { host: self.host }, None);
        }
        c.tx.push(Message::HostChanged { host: self.host });
        if let Some(w) = self.world {
            c.tx.push(Message::World(w));
        }
        self.clients.insert(addr, c);
        let role = if self.host == Some(id) { ", hôte" } else { "" };
        self.log(now_us, format!("{name} (#{id}) connecté depuis {addr}{role}"));
    }

    fn reject(&mut self, from: SocketAddr, what: String, now_us: u64) {
        let Some(c) = self.clients.get_mut(&from) else { return };
        c.stats.rejected += 1;
        // Au plus un message de rejet par seconde et par joueur, pour ne pas inonder le lien.
        if now_us.saturating_sub(c.stats.last_reject_sent_us) >= 1_000_000 {
            c.stats.last_reject_sent_us = now_us;
            c.tx.push(Message::Rejected { what: what.clone() });
            let name = c.name.clone();
            self.log(now_us, format!("rejet pour {name} : {what}"));
        }
    }

    fn on_message(&mut self, from: SocketAddr, msg: Message, now_us: u64) {
        let Some(me) = self.client_id_of(from) else { return };
        match msg {
            Message::Hello { .. } => {} // doublon du Hello d'ouverture
            Message::Ping { client_time_us } => {
                if let Some(c) = self.clients.get_mut(&from) {
                    c.pending_pongs.push((client_time_us, now_us));
                }
            }
            Message::ClientReport(r) => {
                if let Some(c) = self.clients.get_mut(&from) {
                    c.report = Some(r);
                }
            }
            Message::SyncAudit(a) => {
                if let Some(c) = self.clients.get_mut(&from) {
                    if now_us.saturating_sub(c.audit_logged_us) >= AUDIT_LOG_EVERY_US {
                        c.audit_logged_us = now_us;
                        tracing::info!("audit #{} {} : {}", c.id, c.name, audit_line(&a));
                    }
                    c.audit = Some((a, now_us));
                }
            }
            Message::SpawnRequest { local_ref, kind, model } => {
                if kind.is_ambient() {
                    // Monde par zones (comme GTA Online) : chaque joueur partage le
                    // trafic et les passants autour de lui ; le plugin décide qui
                    // fait vivre quelle zone. Le serveur borne le total et la part
                    // de chacun.
                    let mine = self.entities.values().filter(|e| e.kind == kind && e.owner == Some(me)).count();
                    let per_client = if kind == EntityKind::Ambient {
                        self.cfg.max_ambient_per_client
                    } else {
                        self.cfg.max_ambient_peds_per_client
                    };
                    if mine >= per_client {
                        return self.reject(from, format!("trop d'entités du monde à toi ({mine})"), now_us);
                    }
                    let (max, what) = if kind == EntityKind::Ambient {
                        (self.cfg.max_ambient, "véhicules du trafic")
                    } else {
                        (self.cfg.max_ambient_peds, "passants")
                    };
                    let n = self.entities.values().filter(|e| e.kind == kind).count();
                    // Plein : la voiture sans propriétaire la plus loin de tous
                    // les joueurs laisse sa place (monde permanent).
                    if n >= max && !self.evict_farthest_orphan(kind, now_us) {
                        return self.reject(from, format!("trop de {what} ({n})"), now_us);
                    }
                } else {
                    let owned = self.entities.values().filter(|e| e.owner == Some(me) && !e.kind.is_ambient()).count();
                    if owned >= self.cfg.max_entities_per_client {
                        return self.reject(from, format!("trop d'entités ({owned})"), now_us);
                    }
                }
                if kind == EntityKind::Player
                    && self.entities.values().any(|e| e.kind == EntityKind::Player && e.owner == Some(me))
                {
                    return self.reject(from, "un seul personnage par joueur".into(), now_us);
                }
                let net_id = self.next_net_id;
                self.next_net_id += 1;
                let info = VehicleInfo {
                    version: 0,
                    body_health: 1000.0,
                    engine_health: 1000.0,
                    seats: vec![],
                    health: 1.0,
                    ..VehicleInfo::default()
                };
                self.entities.insert(
                    net_id,
                    Entity {
                        kind,
                        model,
                        owner: Some(me),
                        created_us: now_us,
                        last_state: None,
                        last_state_recv_us: 0,
                        states_received: 0,
                        info,
                        fresh: Vec::new(),
                        orphaned_since_us: None,
                    },
                );
                for c in self.clients.values_mut() {
                    let local_ref = (c.id == me).then_some(local_ref);
                    c.tx.push(Message::Spawned { net_id, kind, model, owner: Some(me), local_ref });
                }
                self.log(now_us, format!("#{me} crée l'entité {net_id} ({kind:?}, modèle {model:#x})"));
            }
            Message::State(s) => {
                let Some(e) = self.entities.get_mut(&s.net_id) else {
                    return self.reject(from, format!("état pour une entité inconnue {}", s.net_id), now_us);
                };
                if e.owner != Some(me) {
                    if let Some(c) = self.clients.get_mut(&from) {
                        c.stats.ownership_violations += 1;
                    }
                    return self.reject(
                        from,
                        format!("état pour l'entité {} sans en être propriétaire", s.net_id),
                        now_us,
                    );
                }
                if !s.pos.iter().chain(&s.rot).chain(&s.vel).all(|v| v.is_finite()) {
                    return self.reject(from, format!("état invalide (NaN) pour l'entité {}", s.net_id), now_us);
                }
                // Un état plus vieux que le dernier reçu est simplement ignoré.
                if e.last_state.is_some_and(|l| l.time_us >= s.time_us) {
                    if let Some(c) = self.clients.get_mut(&from) {
                        c.stats.stale_states += 1;
                    }
                    return;
                }
                e.last_state = Some(s);
                e.last_state_recv_us = now_us;
                e.states_received += 1;
                if e.fresh.len() >= MAX_FRESH_STATES {
                    e.fresh.remove(0);
                }
                e.fresh.push(s);
                if let Some(c) = self.clients.get_mut(&from) {
                    c.stats.states_in += 1;
                }
            }
            Message::TakeOwnership { net_id } => {
                let Some(e) = self.entities.get_mut(&net_id) else {
                    return self.reject(from, format!("propriété demandée sur une entité inconnue {net_id}"), now_us);
                };
                if !e.kind.is_vehicle() {
                    return self.reject(from, format!("l'entité {net_id} n'est pas un véhicule"), now_us);
                }
                if e.owner == Some(me) {
                    return;
                }
                // Refusé si le propriétaire actuel est au volant.
                let driver = e.info.seats.first().copied().flatten();
                if let Some(owner) = e.owner.filter(|o| driver == Some(*o)) {
                    return self.reject(from, format!("le véhicule {net_id} est conduit par #{owner}"), now_us);
                }
                let previous = e.owner;
                e.owner = Some(me);
                e.orphaned_since_us = None;
                // Le nouvel historique part de zéro : l'ancien propriétaire avait sa propre horloge.
                e.last_state = None;
                e.fresh.clear();
                self.broadcast_reliable(Message::OwnerChanged { net_id, owner: Some(me) }, None);
                self.log(now_us, format!("véhicule {net_id} : propriétaire {previous:?} -> #{me}"));
            }
            Message::UpdateVehicle { net_id, mut info } => {
                let Some(e) = self.entities.get_mut(&net_id) else { return };
                if e.owner != Some(me) {
                    if let Some(c) = self.clients.get_mut(&from) {
                        c.stats.ownership_violations += 1;
                    }
                    return self.reject(
                        from,
                        format!("état discret du véhicule {net_id} sans en être propriétaire"),
                        now_us,
                    );
                }
                info.outfit.truncate(MAX_OUTFIT_ITEMS); // un paquet doit rester sous MAX_DATAGRAM
                info.look.truncate(MAX_LOOK_ITEMS);
                info.version = e.info.version + 1;
                e.info = info.clone();
                self.broadcast_reliable(Message::VehicleChanged { net_id, info }, Some(me));
            }
            Message::Despawn { net_id } => {
                let Some(e) = self.entities.get(&net_id) else { return };
                if e.owner != Some(me) {
                    return self.reject(
                        from,
                        format!("suppression de l'entité {net_id} sans en être propriétaire"),
                        now_us,
                    );
                }
                self.entities.remove(&net_id);
                self.broadcast_reliable(Message::Despawned { net_id }, None);
                self.log(now_us, format!("#{me} supprime l'entité {net_id}"));
            }
            Message::Damage { net_id, amount, .. } => {
                // Un coup porté à la copie d'un personnage : transmis à son propriétaire.
                let Some(e) = self.entities.get(&net_id) else { return };
                if e.kind != EntityKind::Player || !(amount.is_finite() && amount > 0.0) {
                    return self.reject(from, format!("coup invalide sur l'entité {net_id}"), now_us);
                }
                // Un vrai coup ne dépasse jamais MAX_HIT, et un mort ne reçoit plus
                // de coups : sinon un client bogué peut tuer un joueur en boucle.
                if amount > MAX_HIT || e.info.dead {
                    return;
                }
                let Some(owner) = e.owner.filter(|o| *o != me) else { return };
                if let Some(c) = self.clients.values_mut().find(|c| c.id == owner) {
                    c.tx.push(Message::Damage { net_id, amount, from: Some(me) });
                }
            }
            Message::World(w) => {
                if self.host != Some(me) {
                    return self.reject(
                        from,
                        "heure et météo envoyées par un joueur qui n'est pas l'hôte".into(),
                        now_us,
                    );
                }
                self.world = Some(w);
                self.broadcast_reliable(Message::World(w), Some(me));
            }
            Message::Action { net_id, action } => {
                // Gestes d'un personnage : seul son propriétaire les annonce.
                let Some(e) = self.entities.get(&net_id) else { return };
                if e.owner != Some(me) || !matches!(e.kind, EntityKind::Player | EntityKind::AmbientPed) {
                    return self.reject(from, format!("gestes de l'entité {net_id} sans en être propriétaire"), now_us);
                }
                let action = PedAction {
                    flags: action.flags & PedAction::ALL,
                    shots: action.shots.min(MAX_SHOTS_PER_ACTION),
                    ..action
                };
                self.broadcast_reliable(Message::Action { net_id, action }, Some(me));
            }
            Message::Bye => self.drop_client(from, "départ", now_us),
            // Messages serveur -> client reçus d'un client : ignorés.
            _ => self.reject(from, "message réservé au serveur".into(), now_us),
        }
    }

    fn drop_client(&mut self, addr: SocketAddr, why: &str, now_us: u64) {
        let Some(c) = self.clients.remove(&addr) else { return };
        let id = c.id;
        // Départ de l'hôte : le plus ancien des joueurs restants le remplace et
        // reprend le trafic partagé (il le simule désormais chez lui).
        let new_host = if self.host == Some(id) {
            self.host = self.clients.values().min_by_key(|c| (c.joined_us, c.id)).map(|c| c.id);
            Some(self.host)
        } else {
            None
        };
        let mut despawned = Vec::new();
        let mut orphaned = Vec::new();
        let mut migrated = Vec::new();
        let mut seats_changed = Vec::new();
        let reach2 = self.cfg.handover_distance_m * self.cfg.handover_distance_m;
        let positions: Vec<(ClientId, [f32; 3])> =
            self.clients.values().filter_map(|c| self.player_pos(c.id).map(|p| (c.id, p))).collect();
        let host = self.host;
        for (&net_id, e) in self.entities.iter_mut() {
            if e.owner == Some(id) {
                // Héritier : le joueur le plus proche, à moins de handover_distance_m.
                // Positions inconnues : l'hôte, comme avant.
                let heir = match e.last_state {
                    Some(s) if !positions.is_empty() => positions
                        .iter()
                        .map(|(c, p)| (*c, dist2(*p, s.pos)))
                        .filter(|(_, d)| *d <= reach2)
                        .min_by(|a, b| a.1.total_cmp(&b.1))
                        .map(|(c, _)| c),
                    _ => host,
                };
                if e.kind == EntityKind::Player {
                    despawned.push(net_id);
                } else if e.kind.is_ambient() {
                    match heir {
                        Some(h) => {
                            e.owner = Some(h);
                            e.last_state = None;
                            e.fresh.clear();
                            migrated.push((net_id, h));
                        }
                        // Monde permanent : la voiture reste, figée, pour qui reviendra.
                        None if e.kind == EntityKind::Ambient => {
                            e.owner = None;
                            e.orphaned_since_us = Some(now_us);
                            orphaned.push(net_id);
                        }
                        None => despawned.push(net_id), // un passant figé n'a pas de sens
                    }
                } else {
                    // Le véhicule reste dans le monde, figé, jusqu'à ce qu'un autre joueur le prenne.
                    e.owner = None;
                    e.orphaned_since_us = Some(now_us);
                    orphaned.push(net_id);
                }
            }
            if e.info.seats.contains(&Some(id)) {
                e.info.seats.iter_mut().filter(|s| **s == Some(id)).for_each(|s| *s = None);
                e.info.version += 1;
                seats_changed.push((net_id, e.info.clone()));
            }
        }
        for net_id in &despawned {
            self.entities.remove(net_id);
            self.broadcast_reliable(Message::Despawned { net_id: *net_id }, None);
        }
        for net_id in &orphaned {
            self.broadcast_reliable(Message::OwnerChanged { net_id: *net_id, owner: None }, None);
        }
        for (net_id, h) in &migrated {
            self.broadcast_reliable(Message::OwnerChanged { net_id: *net_id, owner: Some(*h) }, None);
        }
        if let Some(h) = new_host {
            self.broadcast_reliable(Message::HostChanged { host: h }, None);
            self.log(now_us, format!("nouvel hôte : {h:?}, {} véhicule(s) du trafic repris", migrated.len()));
        }
        for (net_id, info) in seats_changed {
            self.broadcast_reliable(Message::VehicleChanged { net_id, info }, None);
        }
        self.broadcast_reliable(Message::PlayerLeft { client_id: id }, None);
        self.log(now_us, format!("{} (#{id}) parti ({why}), {} véhicule(s) sans propriétaire", c.name, orphaned.len()));
    }

    /// Fait de la place pour une nouvelle entité du monde de l'hôte : retire
    /// celle sans propriétaire la plus loin de tous les joueurs. Faux s'il n'y
    /// en a aucune.
    fn evict_farthest_orphan(&mut self, kind: EntityKind, now_us: u64) -> bool {
        let players: Vec<[f32; 3]> = self.clients.values().filter_map(|c| self.player_pos(c.id)).collect();
        let nearest = |p: [f32; 3]| players.iter().map(|q| dist2(p, *q)).fold(f32::INFINITY, f32::min);
        let victim = self
            .entities
            .iter()
            .filter(|(_, e)| e.kind == kind && e.owner.is_none())
            .max_by(|(_, a), (_, b)| {
                let da = a.last_state.map_or(f32::INFINITY, |s| nearest(s.pos));
                let db = b.last_state.map_or(f32::INFINITY, |s| nearest(s.pos));
                da.total_cmp(&db)
            })
            .map(|(&id, _)| id);
        let Some(net_id) = victim else { return false };
        self.entities.remove(&net_id);
        self.broadcast_reliable(Message::Despawned { net_id }, None);
        self.log(now_us, format!("véhicule {net_id} sans propriétaire retiré pour faire de la place"));
        true
    }

    /// Position du personnage d'un joueur, pour le tri par distance.
    fn player_pos(&self, id: ClientId) -> Option<[f32; 3]> {
        self.entities
            .values()
            .find(|e| e.kind == EntityKind::Player && e.owner == Some(id))
            .and_then(|e| e.last_state.map(|s| s.pos))
    }

    /// À appeler `send_rate_hz` fois par seconde. Renvoie les datagrammes à envoyer.
    pub fn tick(&mut self, now_us: u64) -> Vec<Outgoing> {
        self.tick_count += 1;

        // 1. Départs par délai dépassé.
        let timed_out: Vec<_> = self
            .clients
            .values()
            .filter(|c| now_us.saturating_sub(c.last_heard_us) > self.cfg.timeout_us)
            .map(|c| c.addr)
            .collect();
        for addr in timed_out {
            self.drop_client(addr, "délai dépassé", now_us);
        }

        // 2. Véhicules abandonnés trop longtemps.
        let expired: Vec<NetId> = self
            .entities
            .iter()
            .filter(|(_, e)| {
                let keep =
                    if e.kind == EntityKind::Ambient { self.cfg.ambient_keep_us } else { self.cfg.orphan_timeout_us };
                e.orphaned_since_us.is_some_and(|t| now_us.saturating_sub(t) > keep)
            })
            .map(|(&id, _)| id)
            .collect();
        for net_id in expired {
            self.entities.remove(&net_id);
            self.broadcast_reliable(Message::Despawned { net_id }, None);
            self.log(now_us, format!("véhicule {net_id} supprimé : sans propriétaire depuis trop longtemps"));
        }

        // 3. Diffusion des états : proches à chaque tick, lointains 6 fois moins souvent.
        let far_tick = self.tick_count.is_multiple_of(FAR_DIVIDER);
        let near2 = self.cfg.near_distance_m * self.cfg.near_distance_m;
        let positions: HashMap<ClientId, [f32; 3]> =
            self.clients.values().filter_map(|c| self.player_pos(c.id).map(|p| (c.id, p))).collect();
        for c in self.clients.values_mut() {
            let me = positions.get(&c.id);
            for e in self.entities.values() {
                let Some(s) = e.last_state else { continue };
                if e.owner == Some(c.id) {
                    continue;
                }
                let near = me.is_none_or(|p| (0..3).map(|i| (p[i] - s.pos[i]).powi(2)).sum::<f32>() <= near2);
                // Proche : tous les états nouveaux ; lointain : le dernier, de temps en temps.
                if near && !e.fresh.is_empty() {
                    c.states_out.extend_from_slice(&e.fresh);
                } else if far_tick {
                    c.states_out.push(s);
                }
            }
        }
        for e in self.entities.values_mut() {
            e.fresh.clear();
        }

        // 4. Assemblage des datagrammes.
        let mut out = Vec::new();
        for c in self.clients.values_mut() {
            let reliable = c.tx.due(now_us, RELIABLE_PER_PACKET);
            let acks = c.rx.take_acks();
            let mut unreliable = std::mem::take(&mut c.unreliable_out);
            unreliable.extend(c.pending_pongs.drain(..).map(|(client_time_us, server_recv_us)| Message::Pong {
                client_time_us,
                server_recv_us,
                server_send_us: now_us,
            }));
            let states: Vec<EntityState> = std::mem::take(&mut c.states_out);
            let seq = &mut c.seq_out;
            let (datagrams, failed) = encode_split(
                Outbox { reliable, acks, unreliable, states },
                |s| vec![Message::States(s)],
                || {
                    *seq = seq.wrapping_add(1);
                    *seq
                },
            );
            if failed > 0 {
                // Ne devrait pas arriver : le découpage s'adapte à la taille.
                self.counters.encode_errors += u64::from(failed);
                tracing::warn!("{failed} paquet(s) pour #{} non envoyé(s) : trop gros", c.id);
            }
            for bytes in datagrams {
                c.stats.bytes_out += bytes.len() as u64;
                self.counters.bytes_out += bytes.len() as u64;
                out.push((c.addr, bytes));
            }
        }
        out
    }

    /// Instantané pour le tableau de diagnostic.
    pub fn diagnostics(&self, now_us: u64) -> Diagnostics {
        diagnostics::collect(self, now_us)
    }

    pub fn player_count(&self) -> usize {
        self.clients.len()
    }

    pub fn entity_count(&self) -> usize {
        self.entities.len()
    }

    /// Change le nombre maximal de voitures du trafic (tests).
    pub fn set_max_ambient(&mut self, n: usize) {
        self.cfg.max_ambient = n;
    }

    /// Hôte actuel de la session.
    pub fn host(&self) -> Option<ClientId> {
        self.host
    }

    /// Propriétaire actuel d'une entité (tests et diagnostic).
    pub fn owner_of(&self, net_id: NetId) -> Option<Option<ClientId>> {
        self.entities.get(&net_id).map(|e| e.owner)
    }
}

fn dist2(a: [f32; 3], b: [f32; 3]) -> f32 {
    (0..3).map(|i| (a[i] - b[i]).powi(2)).sum()
}
