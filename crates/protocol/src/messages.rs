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
    /// Passant (PNJ à pied) du monde de l'hôte : comme `Ambient`, seul l'hôte
    /// en crée ; son IA le fait marcher, les autres affichent une copie.
    AmbientPed,
}

impl EntityKind {
    /// Véhicule de joueur ou du trafic.
    pub fn is_vehicle(self) -> bool {
        matches!(self, EntityKind::Vehicle | EntityKind::Ambient)
    }
    /// Monde de l'hôte (trafic ou passant) : créé par l'hôte seul, repris par
    /// le nouvel hôte s'il part.
    pub fn is_ambient(self) -> bool {
        matches!(self, EntityKind::Ambient | EntityKind::AmbientPed)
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

/// État discret d'une entité (véhicule ou personnage) : change rarement,
/// envoyé en fiable par son propriétaire.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize, Default)]
pub struct VehicleInfo {
    /// Version, incrémentée par le serveur à chaque changement.
    pub version: u32,
    /// Véhicule : carrosserie et moteur, de 0 (détruit) à 1 (neuf), comme les
    /// natives GET_VEHICLE_*_HEALTH de la version 1.0.2.1. Le serveur met 1000
    /// à la création : à lire comme « neuf ».
    pub body_health: f32,
    pub engine_health: f32,
    /// Occupants par siège : index 0 = conducteur.
    pub seats: Vec<Option<ClientId>>,
    /// Trafic : modèle du conducteur IA chez le propriétaire (0 : aucun). Les
    /// autres joueurs mettent un conducteur de ce modèle dans leur copie.
    pub driver_model: u64,
    /// Personnage : santé, de 0 (mort) à 1 (pleine).
    pub health: f32,
    /// Personnage : mort chez son propriétaire. Véhicule : épave (détruit).
    pub dead: bool,
    /// Personnage : vêtements portés, éléments d'une collection de tenue du
    /// jeu (u64 : kit dans les 32 bits bas, variante dans les 32 bits hauts),
    /// au plus `MAX_OUTFIT_ITEMS`. Vide : inconnus.
    pub outfit: Vec<u64>,
    /// Personnage : véhicule où il est assis comme passager (son identifiant
    /// réseau) et la place (0 = premier passager). Le conducteur, lui, est
    /// déjà dans `seats` du véhicule.
    pub passenger_of: Option<(NetId, u8)>,
    /// Personnage : arme en main (hachage JOAAT 32 bits du jeu, 0 : mains nues).
    pub weapon: u32,
    /// Joueur : étoiles de recherche par la police chez lui (0 à 6).
    pub wanted: u8,
    /// Joueur : point GPS posé sur sa carte (x, y, z), `None` : aucun. Les
    /// autres joueurs posent le même point sur leur carte.
    pub waypoint: Option<[f32; 3]>,
    /// Véhicule : son aspect (peinture, jantes, pièces…), c'est-à-dire la
    /// liste des « mod items » posés dessus (hachages 32 bits du jeu, lus par
    /// VEHICLE::_GET_MOD_ITEMS_ON_VEHICLE), au plus `MAX_LOOK_ITEMS`. Deux
    /// voitures du même modèle diffèrent sur ~55 éléments sur ~140 (doc VISE
    /// re-deep/vehicles-driving-traffic §8). Vide : inconnu.
    pub look: Vec<u32>,
}

/// Nombre maximal d'éléments de tenue transmis (une tenue complète en compte ~40).
pub const MAX_OUTFIT_ITEMS: usize = 64;

/// Nombre maximal d'éléments d'aspect d'un véhicule transmis (~140 en jeu).
pub const MAX_LOOK_ITEMS: usize = 192;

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
    /// Joueur dont le monde fait référence (trafic, heure et météo).
    /// Envoyé à la connexion et à chaque changement (fiable).
    HostChanged {
        host: Option<ClientId>,
    },

    // ---- ajouts du protocole 3 ---------------------------------------------
    /// Dans les deux sens. Client -> serveur : un coup porté à la copie du
    /// personnage `net_id` (points de vie perdus chez l'expéditeur). Serveur ->
    /// propriétaire : à appliquer à son personnage (fiable).
    Damage {
        net_id: NetId,
        amount: f32,
        from: Option<ClientId>,
    },
    /// Dans les deux sens. Hôte -> serveur : son heure et sa météo ; serveur ->
    /// les autres : à appliquer chez eux (fiable).
    World(WorldInfo),

    // ---- ajouts du protocole 7 ---------------------------------------------
    /// Dans les deux sens. Propriétaire -> serveur : ce que fait son
    /// personnage `net_id` (saut, escalade, chute, tirs) ; serveur -> les
    /// autres : à rejouer sur leur copie (fiable).
    Action {
        net_id: NetId,
        action: PedAction,
    },
}

/// Gestes d'un personnage, lus chez son propriétaire avec les natives du jeu
/// (`IS_PED_JUMPING`, `IS_PED_CLIMBING`...). Envoyés quand ils changent ou à
/// chaque série de tirs.
#[derive(Debug, Clone, Copy, PartialEq, Serialize, Deserialize, Default)]
pub struct PedAction {
    /// Combinaison de `PedAction::JUMP`, `CLIMB`, `RAGDOLL`, `MELEE`.
    pub flags: u8,
    /// Tirs depuis le dernier envoi (au plus `MAX_SHOTS_PER_ACTION`).
    pub shots: u8,
    /// Direction visée (degrés) : inclinaison et cap de la caméra du tireur.
    pub aim_pitch: f32,
    pub aim_yaw: f32,
}

impl PedAction {
    pub const JUMP: u8 = 1;
    pub const CLIMB: u8 = 2;
    pub const RAGDOLL: u8 = 4;
    pub const MELEE: u8 = 8;
    pub const ALL: u8 = 15;
}

/// Tirs rejoués au plus par message `Action`.
pub const MAX_SHOTS_PER_ACTION: u8 = 4;

/// Heure et météo du monde de l'hôte.
#[derive(Debug, Clone, Copy, PartialEq, Serialize, Deserialize, Default)]
pub struct WorldInfo {
    pub hour: u8,
    pub minute: u8,
    /// Météo du jeu (hachages JOAAT 32 bits), transition `prev` -> `next`.
    pub weather_prev: u32,
    pub weather_next: u32,
    pub weather_blend: f32,
}
