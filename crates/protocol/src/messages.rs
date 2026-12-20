use serde::{Deserialize, Serialize};

/// Identifiant d'un joueur, attribué par le serveur à la connexion.
pub type ClientId = u16;
/// Identifiant réseau d'une entité, unique dans la session et jamais réutilisé.
pub type NetId = u32;
/// Microsecondes écoulées depuis le démarrage du serveur.
pub type ServerTimeUs = u64;

/// Un datagramme complet.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct Packet {
    pub protocol: u16,
    /// Séquence propre à l'expéditeur, +1 à chaque datagramme envoyé.
    pub seq: u32,
    /// Messages fiables : `(identifiant, message)`. Peuvent arriver en double.
    pub reliable: Vec<(u32, Message)>,
    /// Identifiants des messages fiables reçus depuis le dernier envoi.
    pub acks: Vec<u32>,
    pub unreliable: Vec<Message>,
}

/// Type d'entité synchronisée.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub enum EntityKind {
    /// Le personnage d'un joueur.
    Player,
    Vehicle,
    /// Véhicule du trafic ambiant de l'hôte : seul l'hôte en crée, les
    /// invités coupent leur propre trafic et affichent celui-ci.
    Ambient,
}

impl EntityKind {
    /// Véhicule de joueur ou du trafic.
    pub fn is_vehicle(self) -> bool {
        matches!(self, EntityKind::Vehicle | EntityKind::Ambient)
    }
}

/// Raison d'un refus de connexion.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
pub enum RefuseReason {
    WrongProtocol,
    WrongPassword,
    NameTaken,
    ServerFull,
    InvalidName,
}

/// État physique d'une entité à un instant donné, mesuré chez son propriétaire.
///
/// Les angles suivent les natives du jeu (`GET_ENTITY_ROTATION`, ordre 2) :
/// degrés, `[pitch, roll, yaw]`. Les vitesses sont en m/s.
#[derive(Debug, Clone, Copy, PartialEq, Serialize, Deserialize)]
pub struct EntityState {
    pub net_id: NetId,
    /// Instant de la mesure, sur l'horloge du serveur estimée par le propriétaire.
    pub time_us: ServerTimeUs,
    pub pos: [f32; 3],
    pub rot: [f32; 3],
    pub vel: [f32; 3],
}

/// État discret d'un véhicule : change rarement, envoyé en fiable.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize, Default)]
pub struct VehicleInfo {
    /// Version, incrémentée par le serveur à chaque changement.
    pub version: u32,
    pub body_health: f32,
    pub engine_health: f32,
    /// Occupants par siège : index 0 = conducteur.
    pub seats: Vec<Option<ClientId>>,
}

/// Mesures envoyées par un client pour le diagnostic.
#[derive(Debug, Clone, Copy, PartialEq, Serialize, Deserialize, Default)]
pub struct ClientReport {
    pub rtt_us: u32,
    pub jitter_us: u32,
    pub interp_delay_us: u32,
    /// Copies distantes connues.
    pub remote_entities: u16,
    /// Copies en extrapolation ou figées à cet instant.
    pub extrapolating: u16,
    pub stale: u16,
    /// Repositionnements brutaux depuis le dernier rapport.
    pub snaps: u16,
    /// Plus grand écart copie/cible mesuré depuis le dernier rapport (m).
    pub max_error_m: f32,
    /// États arrivés en retard ou en double depuis le dernier rapport.
    pub late_states: u16,
}

#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub enum Message {
    // ---- client -> serveur -------------------------------------------------
    /// Premier message d'un client (fiable).
    Hello {
        protocol: u16,
        name: String,
        password: String,
    },
    /// Mesure de latence (non fiable). `client_time_us` est renvoyé tel quel.
    Ping {
        client_time_us: u64,
    },
    /// Demande de création d'une entité possédée par l'expéditeur (fiable).
    /// `local_ref` permet au client de relier la réponse à son entité locale.
    SpawnRequest {
        local_ref: u32,
        kind: EntityKind,
        model: u64,
    },
    /// État d'une entité possédée par l'expéditeur (non fiable).
    State(EntityState),
    /// Demande de propriété, par exemple en montant au volant (fiable).
    TakeOwnership {
        net_id: NetId,
    },
    /// Mise à jour de l'état discret d'un véhicule possédé (fiable).
    UpdateVehicle {
        net_id: NetId,
        info: VehicleInfo,
    },
    /// Suppression d'une entité possédée (fiable).
    Despawn {
        net_id: NetId,
    },
    /// Départ volontaire (non fiable, envoyé plusieurs fois).
    Bye,
    /// Mesures du client, affichées dans le tableau de diagnostic (non fiable, 1 Hz).
    ClientReport(ClientReport),

    // ---- serveur -> client -------------------------------------------------
    Welcome {
        client_id: ClientId,
        server_time_us: ServerTimeUs,
        send_rate_hz: u16,
    },
    Refused {
        reason: RefuseReason,
    },
    /// Réponse au ping, façon NTP : heure de réception du ping et heure d'envoi
    /// de la réponse, pour ne pas compter l'attente du tick dans le décalage.
    Pong {
        client_time_us: u64,
        server_recv_us: ServerTimeUs,
        server_send_us: ServerTimeUs,
    },
    PlayerJoined {
        client_id: ClientId,
        name: String,
    },
    PlayerLeft {
        client_id: ClientId,
    },
    /// Une entité existe. Envoyé à tous, et au demandeur avec son `local_ref`.
    Spawned {
        net_id: NetId,
        kind: EntityKind,
        model: u64,
        owner: Option<ClientId>,
        local_ref: Option<u32>,
    },
    Despawned {
        net_id: NetId,
    },
    /// Nouveau propriétaire (`None` : entité orpheline, figée chez tous).
    OwnerChanged {
        net_id: NetId,
        owner: Option<ClientId>,
    },
    VehicleChanged {
        net_id: NetId,
        info: VehicleInfo,
    },
    /// États relayés (non fiable).
    States(Vec<EntityState>),
    /// Erreur signalée au client (fiable), pour le diagnostic.
    Rejected {
        what: String,
    },
    /// Joueur dont le monde fait référence (trafic, plus tard heure et météo).
    /// Envoyé à la connexion et à chaque changement (fiable).
    HostChanged {
        host: Option<ClientId>,
    },
}
