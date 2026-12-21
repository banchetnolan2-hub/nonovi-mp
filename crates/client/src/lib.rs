//! Client NonoVI : toute la logique réseau, sans dépendance au jeu.
//!
//! [`Client`] gère la connexion, le canal fiable, la synchronisation
//! d'horloge, l'envoi des états des entités possédées, le tampon et
//! l'interpolation des entités distantes, et calcule pour chaque copie la
//! commande à appliquer ([`Client::remote_command`]).
//!
//! Il est utilisé tel quel par le plugin en jeu (via `nonovi-client-ffi`) et
//! par les bots, où le jeu est remplacé par [`Puppet`], une copie
//! cinématique qui applique les mêmes commandes.

pub mod udp;

use std::collections::{BTreeMap, HashMap, HashSet, VecDeque};

/// Sans rien recevoir du serveur pendant ce temps (jeu non en pause), la
/// session est considérée perdue et le client se reconnecte.
pub const LINK_LOST_US: u64 = 5_000_000;
/// Fenêtre de mesure de la perte et de la cadence de réception.
pub const RECV_WINDOW_US: u64 = 2_000_000;
/// Un écart plus grand entre deux appels à `tick` veut dire que le jeu était
/// en pause (chargement, fenêtre en arrière-plan) : ce n'est pas la faute du réseau.
const PAUSE_US: u64 = 1_000_000;
/// Voiture garée ou passant arrêté (trafic de l'hôte) : un état toutes les
/// 0,2 s au lieu de 30 par seconde. Reste sous `MAX_EXTRAPOLATION_US`
/// (0,25 s) : la copie ne passe jamais en « figée ». Le premier mouvement
/// part tout de suite.
pub const IDLE_STATE_INTERVAL_US: u64 = 200_000;
/// Avance maximale des copies de véhicules (voir `Client::vehicle_lead_us`).
pub const VEHICLE_LEAD_MAX_US: u64 = 250_000;

/// Identifiants retirés dont on se souvient (≈ 2 h de trafic renouvelé en ville).
const MAX_TOMBSTONES: usize = 16_384;

use nonovi_protocol::*;
use nonovi_sync::*;

/// Position, rotation et vitesse d'une entité possédée.
type Pose = ([f32; 3], [f32; 3], [f32; 3]);

/// Une copie distante simulée, déplacée par les commandes de correction.
#[derive(Debug, Clone, Copy)]
pub struct Puppet {
    pub pos: [f32; 3],
    pub vel: [f32; 3],
    pub frozen: bool,
}

#[derive(Debug)]
pub struct Remote {
    pub kind: EntityKind,
    pub model: u64,
    pub owner: Option<ClientId>,
    pub buffer: SnapshotBuffer,
    pub puppet: Option<Puppet>,
    pub info: VehicleInfo,
}

#[derive(Debug, Clone, PartialEq)]
pub enum Event {
    Connected(ClientId),
    /// Plus rien reçu du serveur depuis [`LINK_LOST_US`] : la session est
    /// perdue, une nouvelle connexion commence. Tout ce qui était partagé ou
    /// copié doit être oublié et partagé de nouveau.
    Disconnected,
    Refused(RefuseReason),
    PlayerJoined(ClientId, String),
    PlayerLeft(ClientId),
    /// Nouvel hôte de la session (`None` : personne).
    HostChanged(Option<ClientId>),
    Spawned {
        net_id: NetId,
        local_ref: Option<u32>,
    },
    Despawned(NetId),
    OwnerChanged {
        net_id: NetId,
        owner: Option<ClientId>,
    },
    /// Une entité distante devient la nôtre (on a pris le volant) : la copie
    /// locale du jeu doit passer de « pilotée » à « lue et envoyée ».
    OwnershipGained {
        net_id: NetId,
        local_ref: u32,
    },
    /// Une entité possédée passe à un autre joueur : elle devient une copie.
    OwnershipLost {
        net_id: NetId,
        local_ref: u32,
    },
    Rejected(String),
    /// Un autre joueur a frappé la copie de notre personnage `local_ref` :
    /// `amount` points de vie à retirer chez nous.
    Damaged {
        local_ref: u32,
        amount: f32,
        from: Option<ClientId>,
    },
    /// Heure et météo de l'hôte, à appliquer chez nous.
    World(WorldInfo),
    /// Gestes du personnage distant `net_id`, à rejouer sur sa copie.
    Action {
        net_id: NetId,
        action: PedAction,
    },
}

/// Immobile : vitesse quasi nulle, et ni déplacée (2 cm) ni tournée (0,5°)
/// depuis le dernier état envoyé.
fn is_idle(prev: &Pose, now: &Pose) -> bool {
    let speed2: f32 = now.2.iter().map(|v| v * v).sum();
    let moved = dist(prev.0, now.0);
    let turned = (0..3).map(|i| angle_diff_deg(prev.1[i], now.1[i]).abs()).fold(0.0f32, f32::max);
    speed2 < 0.05 * 0.05 && moved < 0.02 && turned < 0.5
}

fn angle_diff_deg(a: f32, b: f32) -> f32 {
    let d = (b - a) % 360.0;
    if d > 180.0 {
        d - 360.0
    } else if d < -180.0 {
        d + 360.0
    } else {
        d
    }
}

#[derive(Debug, Default, Clone, Copy)]
pub struct Counters {
    pub snaps: u16,
    pub max_error_m: f32,
}

pub struct Client {
    pub name: String,
    password: String,
    pub id: Option<ClientId>,
    pub refused: Option<RefuseReason>,
    /// Hôte de la session : son trafic est celui de tous.
    pub host: Option<ClientId>,
    /// Type de chaque entité possédée (référence locale -> type).
    owned_kinds: HashMap<u32, EntityKind>,
    tx: ReliableSender,
    rx: ReliableReceiver,
    seq: u32,
    pub clock: ClockSync,
    pub jitter: JitterDelay,
    send_rate_hz: u16,
    last_state_sent_us: u64,
    last_ping_us: u64,
    last_report_us: u64,
    /// Audit de désynchronisation (voir [`SyncAudit`]) : partie mesurée par
    /// le jeu (plugin), écarts mesurés ici, et heure du dernier envoi.
    audit: AuditWindow,
    next_local_ref: u32,
    /// local_ref -> net_id une fois confirmé par le serveur.
    pub owned: BTreeMap<u32, Option<NetId>>,
    owned_states: HashMap<u32, Pose>,
    /// Dernier état envoyé de chaque entité possédée : pose et heure locale.
    last_sent: HashMap<u32, (Pose, u64)>,
    /// États non envoyés car l'entité ne bougeait pas (diagnostic).
    pub idle_skipped: u64,
    /// États envoyés (diagnostic).
    pub states_sent: u64,
    pub remotes: BTreeMap<NetId, Remote>,
    pub events: Vec<Event>,
    pub counters: Counters,
    late_states: u16,
    /// Datagrammes impossibles à encoder (trop gros) : doit rester à 0.
    pub packets_too_big: u32,
    /// Véhicules montés « au présent » (voir `vehicle_lead_us`). Vrai par défaut.
    pub vehicle_lead: bool,
    unreliable_out: Vec<Message>,
    /// Entités retirées avant que le serveur ait donné leur identifiant :
    /// on les retire dès que l'identifiant arrive.
    despawn_pending: HashSet<u32>,
    /// Entités déjà retirées. Les messages fiables peuvent arriver dans le
    /// désordre : un `Spawned` retransmis qui arrive après son `Despawned`
    /// recréait une copie fantôme pour toujours. Le serveur ne réutilise
    /// jamais un identifiant, on peut donc les ignorer sans risque.
    tombstones: HashSet<NetId>,
    tombstone_order: VecDeque<NetId>,
    /// Changement de propriétaire reçu avant la création de l'entité.
    early_owner: HashMap<NetId, Option<ClientId>>,
    /// Dernier datagramme reçu du serveur, dernier appel à `tick`.
    last_recv_us: u64,
    /// Datagrammes reçus récemment (heure locale, séquence du serveur) :
    /// perte et cadence de réception pour le diagnostic.
    recv_log: VecDeque<(u64, u32)>,
    last_tick_us: u64,
    /// État discret de chaque entité possédée (conducteur, santé…).
    owned_info: HashMap<u32, VehicleInfo>,
    /// État discret modifié avant que le serveur ait donné l'identifiant.
    info_pending: HashSet<u32>,
    /// État discret reçu avant la création de l'entité (les messages fiables
    /// peuvent arriver dans le désordre) : appliqué à sa création.
    early_info: HashMap<NetId, VehicleInfo>,
}

impl Client {
    pub fn new(name: &str, password: &str) -> Self {
        let mut c = Self {
            name: name.into(),
            password: password.into(),
            id: None,
            refused: None,
            host: None,
            owned_kinds: HashMap::new(),
            tx: ReliableSender::default(),
            rx: ReliableReceiver::default(),
            seq: 0,
            clock: ClockSync::default(),
            jitter: JitterDelay::new(30),
            send_rate_hz: 30,
            last_state_sent_us: 0,
            last_ping_us: 0,
            last_report_us: 0,
            audit: AuditWindow::default(),
            next_local_ref: 1,
            owned: BTreeMap::new(),
            owned_states: HashMap::new(),
            last_sent: HashMap::new(),
            idle_skipped: 0,
            states_sent: 0,
            remotes: BTreeMap::new(),
            events: Vec::new(),
            counters: Counters::default(),
            late_states: 0,
            packets_too_big: 0,
            vehicle_lead: true,
            unreliable_out: Vec::new(),
            despawn_pending: HashSet::new(),
            tombstones: HashSet::new(),
            tombstone_order: VecDeque::new(),
            early_owner: HashMap::new(),
            last_recv_us: 0,
            recv_log: VecDeque::new(),
            last_tick_us: 0,
            owned_info: HashMap::new(),
            info_pending: HashSet::new(),
            early_info: HashMap::new(),
        };
        c.tx.push(Message::Hello { protocol: PROTOCOL_VERSION, name: c.name.clone(), password: c.password.clone() });
        c
    }

    /// Vrai si la session est perdue : connecté, mais plus rien reçu du
    /// serveur depuis [`LINK_LOST_US`]. Il faut alors repartir de
    /// [`Client::fresh_session`] (sur un nouveau socket).
    pub fn link_lost(&self, local_us: u64) -> bool {
        self.is_connected() && local_us.saturating_sub(self.last_recv_us) > LINK_LOST_US
    }

    /// Nouveau client pour se reconnecter : même nom et mot de passe, les
    /// références locales continuent (jamais réutilisées), et l'événement
    /// [`Event::Disconnected`] prévient le jeu.
    pub fn fresh_session(&self) -> Client {
        let mut c = Client::new(&self.name, &self.password);
        c.next_local_ref = self.next_local_ref;
        c.counters = self.counters;
        c.packets_too_big = self.packets_too_big;
        c.events.push(Event::Disconnected);
        c
    }

    pub fn is_connected(&self) -> bool {
        self.id.is_some()
    }

    /// Vrai si ce client est l'hôte de la session.
    pub fn is_host(&self) -> bool {
        self.id.is_some() && self.host == self.id
    }

    /// Demande la création d'une entité possédée. Renvoie sa référence locale.
    pub fn spawn(&mut self, kind: EntityKind, model: u64) -> u32 {
        let local_ref = self.next_local_ref;
        self.next_local_ref += 1;
        self.owned.insert(local_ref, None);
        self.owned_kinds.insert(local_ref, kind);
        self.tx.push(Message::SpawnRequest { local_ref, kind, model });
        local_ref
    }

    pub fn net_id(&self, local_ref: u32) -> Option<NetId> {
        self.owned.get(&local_ref).copied().flatten()
    }

    /// Pose actuelle d'une entité possédée, lue dans le jeu à chaque tick.
    pub fn set_owned_state(&mut self, local_ref: u32, pos: [f32; 3], rot: [f32; 3], vel: [f32; 3]) {
        self.owned_states.insert(local_ref, (pos, rot, vel));
    }

    pub fn take_ownership(&mut self, net_id: NetId) {
        self.tx.push(Message::TakeOwnership { net_id });
    }

    pub fn update_vehicle(&mut self, net_id: NetId, info: VehicleInfo) {
        self.tx.push(Message::UpdateVehicle { net_id, info });
    }

    /// Modifie l'état discret d'une entité possédée et l'envoie s'il a changé
    /// (dès que le serveur a donné l'identifiant).
    pub fn set_info(&mut self, local_ref: u32, f: impl FnOnce(&mut VehicleInfo)) {
        if !self.owned.contains_key(&local_ref) {
            return;
        }
        // Une entité neuve est en pleine santé tant que le jeu n'a rien dit
        // d'autre (sinon le premier envoi annoncerait un moteur à 0).
        let info = self.owned_info.entry(local_ref).or_insert_with(|| VehicleInfo {
            body_health: 1.0,
            engine_health: 1.0,
            health: 1.0,
            ..VehicleInfo::default()
        });
        let before = info.clone();
        f(info);
        if *info == before {
            return;
        }
        let info = info.clone();
        match self.net_id(local_ref) {
            Some(net_id) => self.tx.push(Message::UpdateVehicle { net_id, info }),
            None => {
                self.info_pending.insert(local_ref);
            }
        }
    }

    /// Signale un coup porté à la copie du personnage distant `net_id`.
    pub fn send_damage(&mut self, net_id: NetId, amount: f32) {
        if amount.is_finite() && amount > 0.0 {
            self.tx.push(Message::Damage { net_id, amount, from: None });
        }
    }

    /// Gestes de notre personnage `local_ref` (saut, escalade, chute, tirs),
    /// rejoués sur sa copie chez les autres.
    pub fn send_action(&mut self, local_ref: u32, action: PedAction) {
        if let Some(net_id) = self.net_id(local_ref) {
            self.tx.push(Message::Action { net_id, action });
        }
    }

    /// Envoie un message tel quel (fiable), sans contrôle : réservé aux tests
    /// et aux outils, pour vérifier ce que le serveur refuse.
    pub fn send_raw(&mut self, msg: Message) {
        self.tx.push(msg);
    }

    /// Hôte : son heure et sa météo, relayées aux autres joueurs.
    pub fn send_world(&mut self, w: WorldInfo) {
        self.tx.push(Message::World(w));
    }

    pub fn despawn(&mut self, local_ref: u32) {
        match self.owned.remove(&local_ref) {
            Some(Some(net_id)) => self.tx.push(Message::Despawn { net_id }),
            // Le serveur n'a pas encore répondu : sans ce suivi, l'entité y resterait
            // pour toujours (et un second personnage serait refusé).
            Some(None) => {
                self.despawn_pending.insert(local_ref);
            }
            None => {}
        }
        self.owned_states.remove(&local_ref);
        self.last_sent.remove(&local_ref);
        self.owned_kinds.remove(&local_ref);
        self.owned_info.remove(&local_ref);
        self.info_pending.remove(&local_ref);
    }

    /// Envoie un état pour n'importe quelle entité, possédée ou non (tests de rejet).
    pub fn force_state(&mut self, s: EntityState) {
        self.unreliable_out.push(Message::State(s));
    }

    pub fn disconnect(&mut self) -> Vec<u8> {
        self.seq += 1;
        encode(&Packet {
            protocol: PROTOCOL_VERSION,
            seq: self.seq,
            reliable: vec![],
            acks: vec![],
            unreliable: vec![Message::Bye],
        })
        .expect("petit")
    }

    /// Heure serveur à laquelle on affiche les copies distantes.
    /// Avance donnée aux copies de véhicules : on les montre là où leur
    /// propriétaire les a **maintenant**, et non là où ils étaient il y a un
    /// délai d'interpolation (100 à 200 ms sur Internet, vu en jeu le 20/12 :
    /// « les voitures lag, on ne les voit pas en même temps »). Les copies de
    /// personnages restent interpolées (pas d'extrapolation pour un piéton qui
    /// change de direction à tout instant).
    pub fn vehicle_lead_us(&self) -> u64 {
        if self.vehicle_lead {
            self.jitter.delay_us().min(VEHICLE_LEAD_MAX_US)
        } else {
            0
        }
    }

    /// Perte des datagrammes venus du serveur sur les 2 dernières secondes
    /// (trous dans leurs numéros de séquence), en %.
    pub fn download_loss_pct(&self, local_us: u64) -> f32 {
        let recent = self.recv_log.iter().filter(|(t, _)| local_us.saturating_sub(*t) <= RECV_WINDOW_US);
        let (mut n, mut lo, mut hi) = (0u64, u32::MAX, 0u32);
        for &(_, s) in recent {
            n += 1;
            lo = lo.min(s);
            hi = hi.max(s);
        }
        if n < 2 {
            return 0.0;
        }
        let expected = u64::from(hi - lo) + 1;
        (100.0 * (1.0 - n.min(expected) as f64 / expected as f64)) as f32
    }

    /// Datagrammes reçus du serveur par seconde (2 dernières secondes).
    pub fn recv_rate_hz(&self, local_us: u64) -> f32 {
        let n = self.recv_log.iter().filter(|(t, _)| local_us.saturating_sub(*t) <= RECV_WINDOW_US).count();
        n as f32 / (RECV_WINDOW_US as f32 / 1e6)
    }

    pub fn render_time(&self, local_us: u64) -> u64 {
        self.clock.server_now(local_us).saturating_sub(self.jitter.delay_us())
    }

    pub fn handle(&mut self, bytes: &[u8], local_us: u64) {
        let Ok(p) = decode(bytes) else { return };
        self.last_recv_us = local_us;
        self.recv_log.push_back((local_us, p.seq));
        while self.recv_log.front().is_some_and(|(t, _)| local_us.saturating_sub(*t) > RECV_WINDOW_US) {
            self.recv_log.pop_front();
        }
        self.tx.ack(&p.acks);
        let mut msgs = Vec::new();
        for (id, m) in p.reliable {
            if let Some(m) = self.rx.receive(id, m) {
                msgs.push(m);
            }
        }
        msgs.extend(p.unreliable);
        for m in msgs {
            self.on_message(m, local_us);
        }
    }

    fn on_message(&mut self, m: Message, local_us: u64) {
        match m {
            Message::Welcome { client_id, server_time_us, send_rate_hz } => {
                self.id = Some(client_id);
                self.send_rate_hz = send_rate_hz;
                self.jitter = JitterDelay::new(send_rate_hz);
                // Première estimation grossière, remplacée dès le premier pong.
                self.clock.seed(server_time_us, local_us);
                self.events.push(Event::Connected(client_id));
            }
            Message::Refused { reason } => {
                self.refused = Some(reason);
                self.events.push(Event::Refused(reason));
            }
            Message::Pong { client_time_us, server_recv_us, server_send_us } => {
                self.clock.on_pong(client_time_us, server_recv_us, server_send_us, local_us)
            }
            Message::PlayerJoined { client_id, name } => self.events.push(Event::PlayerJoined(client_id, name)),
            Message::PlayerLeft { client_id } => self.events.push(Event::PlayerLeft(client_id)),
            Message::HostChanged { host } => {
                self.host = host;
                self.events.push(Event::HostChanged(host));
            }
            Message::Spawned { net_id, kind, model, owner, local_ref } => {
                if let Some(r) = local_ref {
                    if self.despawn_pending.remove(&r) {
                        self.tx.push(Message::Despawn { net_id });
                    } else {
                        self.owned.insert(r, Some(net_id));
                        if self.info_pending.remove(&r) {
                            if let Some(info) = self.owned_info.get(&r) {
                                self.tx.push(Message::UpdateVehicle { net_id, info: info.clone() });
                            }
                        }
                    }
                } else if owner != self.id && !self.tombstones.contains(&net_id) {
                    let owner = self.early_owner.remove(&net_id).unwrap_or(owner);
                    self.remotes.entry(net_id).or_insert(Remote {
                        kind,
                        model,
                        owner,
                        buffer: SnapshotBuffer::default(),
                        puppet: None,
                        info: self.early_info.remove(&net_id).unwrap_or_default(),
                    });
                }
                self.events.push(Event::Spawned { net_id, local_ref });
            }
            Message::Despawned { net_id } => {
                self.remotes.remove(&net_id);
                self.early_info.remove(&net_id);
                self.early_owner.remove(&net_id);
                if self.tombstones.insert(net_id) {
                    self.tombstone_order.push_back(net_id);
                    if self.tombstone_order.len() > MAX_TOMBSTONES {
                        if let Some(old) = self.tombstone_order.pop_front() {
                            self.tombstones.remove(&old);
                        }
                    }
                }
                self.owned.retain(|_, n| *n != Some(net_id));
                self.events.push(Event::Despawned(net_id));
            }
            Message::OwnerChanged { net_id, owner } => {
                if owner == self.id && owner.is_some() {
                    // L'entité devient la nôtre : on reprend la dernière pose connue.
                    if let Some(r) = self.remotes.remove(&net_id) {
                        let local_ref = self.next_local_ref;
                        self.next_local_ref += 1;
                        self.owned.insert(local_ref, Some(net_id));
                        self.owned_kinds.insert(local_ref, r.kind);
                        self.owned_info.insert(local_ref, r.info.clone());
                        if let Some(p) = r.puppet {
                            self.owned_states.insert(local_ref, (p.pos, [0.0; 3], p.vel));
                        }
                        self.events.push(Event::OwnershipGained { net_id, local_ref });
                    }
                } else if let Some(r) = self.remotes.get_mut(&net_id) {
                    r.owner = owner;
                    // Nouveau propriétaire, nouvelle horloge d'états : on repart d'un tampon vide.
                    r.buffer = SnapshotBuffer::default();
                } else if let Some(local_ref) = self.owned.iter().find(|(_, n)| **n == Some(net_id)).map(|(r, _)| *r) {
                    // On l'a perdue au profit d'un autre joueur.
                    self.owned.remove(&local_ref);
                    self.owned_states.remove(&local_ref);
                    self.last_sent.remove(&local_ref);
                    let info = self.owned_info.remove(&local_ref).unwrap_or_default();
                    self.info_pending.remove(&local_ref);
                    let kind = self.owned_kinds.remove(&local_ref).unwrap_or(EntityKind::Vehicle);
                    self.events.push(Event::OwnershipLost { net_id, local_ref });
                    self.remotes.insert(
                        net_id,
                        Remote { kind, model: 0, owner, buffer: SnapshotBuffer::default(), puppet: None, info },
                    );
                } else if !self.tombstones.contains(&net_id) && owner != self.id {
                    // Arrivé avant la création de l'entité : appliqué à sa création.
                    self.early_owner.insert(net_id, owner);
                }
                self.events.push(Event::OwnerChanged { net_id, owner });
            }
            Message::VehicleChanged { net_id, info } => {
                if let Some(r) = self.remotes.get_mut(&net_id) {
                    if info.version > r.info.version {
                        r.info = info;
                    }
                } else if !self.tombstones.contains(&net_id) && !self.owned.values().any(|n| *n == Some(net_id)) {
                    let e = self.early_info.entry(net_id).or_default();
                    if info.version > e.version {
                        *e = info;
                    }
                }
            }
            Message::States(states) => {
                let arrived = self.clock.server_now(local_us);
                for s in states {
                    if let Some(r) = self.remotes.get_mut(&s.net_id) {
                        self.jitter.on_state(s.time_us, arrived);
                        let before = r.buffer.dropped;
                        r.buffer.push(s);
                        if r.buffer.dropped > before {
                            self.late_states = self.late_states.saturating_add(1);
                        }
                    }
                }
            }
            Message::Rejected { what } => self.events.push(Event::Rejected(what)),
            Message::Damage { net_id, amount, from } => {
                if let Some(local_ref) = self.owned.iter().find(|(_, n)| **n == Some(net_id)).map(|(r, _)| *r) {
                    self.events.push(Event::Damaged { local_ref, amount, from });
                }
            }
            Message::World(w) => self.events.push(Event::World(w)),
            Message::Action { net_id, action } if self.remotes.contains_key(&net_id) => {
                self.events.push(Event::Action { net_id, action });
            }
            _ => {}
        }
    }

    /// Commande à appliquer à la copie locale de l'entité distante `net_id`,
    /// dont la position actuelle dans le jeu est `local_pos` (`None` si la
    /// copie n'existe pas encore). Met à jour les compteurs du diagnostic.
    pub fn remote_command(
        &mut self,
        net_id: NetId,
        local_pos: Option<[f32; 3]>,
        local_us: u64,
    ) -> Option<(Command, Sample)> {
        let t = self.render_time(local_us);
        let r = self.remotes.get(&net_id)?;
        let mut target = r.buffer.sample(t)?;
        let cfg = if r.kind.is_vehicle() { CorrectionConfig::VEHICLE } else { CorrectionConfig::PLAYER };
        if r.kind.is_vehicle() && !matches!(target.mode, Mode::Stale { .. }) {
            // Avance le long du virage en cours, pas en ligne droite (idée de
            // VI-MP : « predicted along its bend ») : en courbe, la ligne droite
            // mettait la copie à l'extérieur du virage.
            let lead_s = self.vehicle_lead_us() as f32 / 1e6;
            let w = r.buffer.turn_rate();
            let (vx, vy) = (target.vel[0], target.vel[1]);
            let a = w * lead_s;
            if a.abs() > 1e-3 {
                let (s, c) = a.sin_cos();
                target.pos[0] += (s * vx - (1.0 - c) * vy) / w;
                target.pos[1] += ((1.0 - c) * vx + s * vy) / w;
                target.vel[0] = c * vx - s * vy;
                target.vel[1] = s * vx + c * vy;
                target.rot[2] += a.to_degrees();
            } else {
                target.pos[0] += vx * lead_s;
                target.pos[1] += vy * lead_s;
            }
            target.pos[2] += target.vel[2] * lead_s;
        }
        if let Some(l) = local_pos {
            let err = dist(l, target.pos);
            self.counters.max_error_m = self.counters.max_error_m.max(err);
            self.audit.error_sample(r.kind.is_vehicle(), err);
        }
        let cmd = correct(local_pos, &target, &cfg);
        if matches!(cmd, Command::Snap { .. }) && local_pos.is_some() {
            self.counters.snaps = self.counters.snaps.saturating_add(1);
            self.audit.snaps = self.audit.snaps.saturating_add(1);
        }
        Some((cmd, target))
    }

    /// Fait avancer les copies simulées de `dt` secondes, comme le ferait la physique du jeu.
    pub fn step_puppets(&mut self, local_us: u64, dt: f32) {
        let ids: Vec<NetId> = self.remotes.keys().copied().collect();
        for net_id in ids {
            let local = self.remotes[&net_id].puppet.map(|p| p.pos);
            let Some((cmd, target)) = self.remote_command(net_id, local, local_us) else { continue };
            let r = self.remotes.get_mut(&net_id).expect("présent");
            let p = r.puppet.get_or_insert(Puppet { pos: target.pos, vel: [0.0; 3], frozen: false });
            match cmd {
                Command::Steer { vel, .. } => {
                    p.vel = vel;
                    p.frozen = false;
                }
                Command::Snap { pos, vel, .. } => {
                    p.pos = pos;
                    p.vel = vel;
                    p.frozen = false;
                }
                Command::Freeze { pos, .. } => {
                    p.pos = pos;
                    p.vel = [0.0; 3];
                    p.frozen = true;
                }
            }
            for i in 0..3 {
                p.pos[i] += p.vel[i] * dt;
            }
        }
    }

    fn report(&mut self, local_us: u64) -> ClientReport {
        let t = self.render_time(local_us);
        let (mut extrapolating, mut stale) = (0u16, 0u16);
        for r in self.remotes.values() {
            match r.buffer.sample(t).map(|s| s.mode) {
                Some(Mode::Extrapolated { .. }) => extrapolating += 1,
                Some(Mode::Stale { .. }) => stale += 1,
                _ => {}
            }
        }
        let rep = ClientReport {
            rtt_us: self.clock.last_rtt_us().unwrap_or(0) as u32,
            jitter_us: self.jitter.jitter_us() as u32,
            interp_delay_us: self.jitter.delay_us() as u32,
            remote_entities: self.remotes.len() as u16,
            extrapolating,
            stale,
            snaps: self.counters.snaps,
            max_error_m: self.counters.max_error_m,
            late_states: self.late_states,
        };
        self.counters = Counters::default();
        self.late_states = 0;
        rep
    }

    /// À appeler à chaque image du jeu. Renvoie les datagrammes à envoyer au serveur.
    pub fn tick(&mut self, local_us: u64) -> Vec<Vec<u8>> {
        if self.last_tick_us != 0 && local_us.saturating_sub(self.last_tick_us) > PAUSE_US {
            // Le jeu était en pause : on laisse au serveur le temps de répondre.
            self.last_recv_us = local_us;
        }
        self.last_tick_us = local_us;
        let mut unreliable = std::mem::take(&mut self.unreliable_out);
        let mut states = Vec::new();
        if self.is_connected() {
            if local_us.saturating_sub(self.last_ping_us) >= 250_000 {
                self.last_ping_us = local_us;
                unreliable.push(Message::Ping { client_time_us: local_us });
            }
            let interval = 1_000_000 / u64::from(self.send_rate_hz.max(1));
            if local_us.saturating_sub(self.last_state_sent_us) >= interval {
                // Envois à rythme fixe en moyenne : l'heure prévue avance d'un
                // intervalle (pas « maintenant »), sinon, avec des images de
                // 27 à 30 ms (jeu à 33-37 images/s), un état partait une image
                // sur deux, soit ~18 par seconde au lieu de 30 (constat de
                // VI-MP, docs/SYNC-V2.md : « poses every 62 ms instead of 50 »).
                // Après une pause, on repart de maintenant (pas de rafale).
                self.last_state_sent_us = if local_us - self.last_state_sent_us < 2 * interval {
                    self.last_state_sent_us + interval
                } else {
                    local_us
                };
                let now = self.clock.server_now(local_us);
                for (r, pose) in &self.owned_states {
                    let Some(Some(net_id)) = self.owned.get(r) else { continue };
                    let ambient = self.owned_kinds.get(r).is_some_and(|k| k.is_ambient());
                    if ambient {
                        if let Some((prev, at)) = self.last_sent.get(r) {
                            if is_idle(prev, pose) && local_us.saturating_sub(*at) < IDLE_STATE_INTERVAL_US {
                                self.idle_skipped += 1;
                                continue;
                            }
                        }
                    }
                    self.last_sent.insert(*r, (*pose, local_us));
                    self.states_sent += 1;
                    let (pos, rot, vel) = *pose;
                    states.push(EntityState { net_id: *net_id, time_us: now, pos, rot, vel });
                }
            }
            if local_us.saturating_sub(self.last_report_us) >= 1_000_000 {
                self.last_report_us = local_us;
                let r = self.report(local_us);
                unreliable.push(Message::ClientReport(r));
            }
        }
        let reliable = self.tx.due(local_us, 16);
        let acks = self.rx.take_acks();
        // Un hôte peut posséder ~50 entités : leurs états ne tiennent pas dans
        // un seul datagramme, on les répartit.
        let seq = &mut self.seq;
        let (out, failed) = encode_split(
            Outbox { reliable, acks, unreliable, states },
            |s| s.into_iter().map(Message::State).collect(),
            || {
                *seq += 1;
                *seq
            },
        );
        self.packets_too_big = self.packets_too_big.saturating_add(failed);
        let mut out = out;
        if let Some(bytes) = self.audit.packet.take() {
            if self.is_connected() {
                out.push(bytes);
            }
        }
        out
    }

    /// Ferme la fenêtre d'audit (le plugin l'appelle toutes les
    /// [`AUDIT_INTERVAL_US`]) avec les mesures du jeu ; le client y ajoute
    /// les écarts et recalages de la fenêtre, et l'envoie au prochain tick.
    pub fn send_audit(&mut self, game_part: SyncAudit) {
        self.audit.close(game_part);
    }

    /// Dernier audit envoyé (affichage local, menu Diagnostic).
    pub fn last_audit(&self) -> Option<&SyncAudit> {
        self.audit.last.as_ref()
    }
}

/// Intervalle entre deux audits de désynchronisation.
pub const AUDIT_INTERVAL_US: u64 = 2_000_000;
/// Échantillons d'écart gardés par fenêtre et par type (au-delà : ignorés).
const AUDIT_MAX_SAMPLES: usize = 8192;

/// Fenêtre de mesure de l'audit de désynchronisation.
#[derive(Default)]
struct AuditWindow {
    vehicle_errors: Vec<f32>,
    ped_errors: Vec<f32>,
    snaps: u16,
    /// Datagramme prêt, envoyé au prochain tick.
    packet: Option<Vec<u8>>,
    last: Option<SyncAudit>,
}

impl AuditWindow {
    fn error_sample(&mut self, vehicle: bool, err: f32) {
        let v = if vehicle { &mut self.vehicle_errors } else { &mut self.ped_errors };
        if v.len() < AUDIT_MAX_SAMPLES && err.is_finite() {
            v.push(err);
        }
    }

    /// Moyenne et 95e centile (0 sans échantillon).
    fn mean_p95(v: &mut [f32]) -> (f32, f32) {
        if v.is_empty() {
            return (0.0, 0.0);
        }
        v.sort_by(f32::total_cmp);
        let mean = v.iter().sum::<f32>() / v.len() as f32;
        let i = ((v.len() as f32 * 0.95).ceil() as usize).clamp(1, v.len()) - 1;
        (mean, v[i])
    }

    /// Ferme la fenêtre et encode l'audit seul dans un datagramme de
    /// séquence 0 (voir [`Message::SyncAudit`]).
    fn close(&mut self, mut a: SyncAudit) {
        (a.vehicle_error_mean_m, a.vehicle_error_p95_m) = Self::mean_p95(&mut self.vehicle_errors);
        (a.ped_error_mean_m, a.ped_error_p95_m) = Self::mean_p95(&mut self.ped_errors);
        a.snaps = self.snaps;
        a.failed_models.truncate(MAX_AUDIT_MODELS);
        self.vehicle_errors.clear();
        self.ped_errors.clear();
        self.snaps = 0;
        self.packet = encode(&Packet {
            protocol: PROTOCOL_VERSION,
            seq: 0,
            reliable: vec![],
            acks: vec![],
            unreliable: vec![Message::SyncAudit(a.clone())],
        })
        .ok();
        self.last = Some(a);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn welcome(c: &mut Client) {
        c.on_message(Message::Welcome { client_id: 1, server_time_us: 0, send_rate_hz: 30 }, 0);
    }

    /// Bug vu en jeu : une entité retirée avant la réponse du serveur restait chez lui.
    #[test]
    fn despawn_before_spawned_reply_is_sent_once_the_id_arrives() {
        let mut c = Client::new("Nolan", "");
        welcome(&mut c);
        let r = c.spawn(EntityKind::Player, 7);
        c.despawn(r);
        c.tx.due(0, 16); // la demande de création part
        let model = 7;
        c.on_message(
            Message::Spawned { net_id: 42, kind: EntityKind::Player, model, owner: Some(1), local_ref: Some(r) },
            0,
        );
        assert_eq!(c.net_id(r), None, "l'entité retirée ne redevient pas la nôtre");
        let sent = c.tx.due(1_000_000, 16);
        assert!(
            sent.iter().any(|(_, m)| matches!(m, Message::Despawn { net_id: 42 })),
            "le retrait doit partir dès que l'identifiant est connu : {sent:?}"
        );
    }
}
