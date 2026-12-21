/* Interface C du client NonoVI (crate nonovi-client-ffi).
 *
 * Toute la logique réseau (protocole, canal fiable, horloge, interpolation,
 * correction) est en Rust et testée sans le jeu. Le plugin C++ ne fait que
 * lire et piloter les entités du jeu avec ces fonctions.
 *
 * Règles :
 *  - un seul thread appelle ces fonctions (le thread de script du jeu) ;
 *  - aucune fonction ne bloque ; nv_pump est à appeler une fois par image ;
 *  - aucune ne laisse passer de panique Rust : en cas d'erreur interne, elle
 *    renvoie une valeur neutre (0, NULL) et incrémente nv_status.internal_errors.
 *  - les angles sont en degrés [pitch, roll, yaw] ; les vitesses en m/s. */
#ifndef NONOVI_CLIENT_H
#define NONOVI_CLIENT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct nv_client nv_client;

typedef struct nv_vec3 { float x, y, z; } nv_vec3;

/* NV_KIND_AMBIENT : véhicule du trafic de l'hôte, NV_KIND_AMBIENT_PED : passant
 * de l'hôte (seul l'hôte en crée). */
enum { NV_KIND_PLAYER = 0, NV_KIND_VEHICLE = 1, NV_KIND_AMBIENT = 2, NV_KIND_AMBIENT_PED = 3 };

/* Commande à appliquer à une copie distante (voir nv_remote_command). */
enum {
    NV_CMD_NONE = 0,   /* pas encore d'état reçu : ne rien faire */
    NV_CMD_STEER = 1,  /* SET_ENTITY_VELOCITY(vel) + SET_ENTITY_ROTATION(rot) */
    NV_CMD_SNAP = 2,   /* SET_ENTITY_COORDS_NO_OFFSET(pos) + rotation + vitesse */
    NV_CMD_FREEZE = 3  /* plus de données : FREEZE_ENTITY_POSITION à pos */
};

enum {
    NV_EV_CONNECTED = 1,         /* client_id */
    NV_EV_REFUSED = 2,           /* text = raison */
    NV_EV_PLAYER_JOINED = 3,     /* client_id, text = nom */
    NV_EV_PLAYER_LEFT = 4,       /* client_id */
    NV_EV_SPAWNED = 5,           /* net_id, local_ref (0 si entité d'un autre joueur) */
    NV_EV_DESPAWNED = 6,         /* net_id : supprimer la copie locale */
    NV_EV_OWNER_CHANGED = 7,     /* net_id, client_id (-1 : orpheline) */
    NV_EV_OWNERSHIP_GAINED = 8,  /* net_id, local_ref : la copie devient la nôtre */
    NV_EV_OWNERSHIP_LOST = 9,    /* net_id, local_ref : la nôtre devient une copie */
    NV_EV_REJECTED = 10,         /* text = ce que le serveur a refusé */
    NV_EV_HOST_CHANGED = 11,     /* client_id = nouvel hôte, -1 si personne */
    NV_EV_DAMAGED = 12,          /* local_ref = mon personnage frappé, client_id = auteur,
                                    values[0] = points de vie à retirer */
    NV_EV_WORLD = 13,            /* heure et météo de l'hôte : values[0] = heure, values[1] =
                                    minute, net_id = météo précédente, local_ref = suivante,
                                    values[2] = transition (0 à 1) */
    NV_EV_DISCONNECTED = 14,     /* session perdue, reconnexion en cours : oublier tout ce qui
                                    était partagé ou copié, puis tout repartager */
    NV_EV_ACTION = 15            /* gestes du personnage distant net_id : local_ref = gestes
                                    (NV_ACT_*) | tirs << 8, values[0] = inclinaison visée,
                                    values[1] = cap visé (degrés) */
};

typedef struct nv_event {
    int32_t type;
    uint32_t net_id;
    uint32_t local_ref;
    int32_t client_id;
    char text[128]; /* UTF-8, terminé par 0 */
    float values[4]; /* selon le type d'événement */
} nv_event;

typedef struct nv_remote_info {
    uint32_t net_id;
    int32_t kind;   /* NV_KIND_* */
    uint64_t model; /* hachage 64 bits du modèle */
    int32_t owner;  /* id du joueur propriétaire, -1 si aucun */
    int32_t driver; /* véhicule : id du joueur au volant, -1 si personne */
    uint64_t driver_model; /* trafic : modèle du conducteur IA chez le propriétaire, 0 sinon */
    float health;   /* personnage : santé de 0 à 1 */
    int32_t dead;   /* personnage : 1 s'il est mort chez son propriétaire */
    uint32_t outfit_count; /* personnage : éléments de sa tenue (0 : inconnue), voir nv_remote_outfit */
    uint32_t passenger_of; /* personnage passager : id réseau du véhicule, 0 sinon */
    int32_t passenger_seat; /* et sa place (0 = premier passager) */
    uint32_t weapon;        /* personnage : arme en main (hachage du jeu, 0 : mains nues) */
    float body_health;      /* véhicule : carrosserie, 0 à 1 (1 : neuf) ; dead = épave */
    float engine_health;    /* véhicule : moteur, 0 à 1 */
    int32_t wanted;         /* joueur : étoiles de recherche (0 à 6) */
    int32_t has_waypoint;   /* joueur : 1 s'il a un point GPS sur sa carte */
    nv_vec3 waypoint;       /* et sa position */
    uint32_t look_count;    /* véhicule : éléments de son aspect (0 : inconnu), voir nv_remote_look */
} nv_remote_info;

typedef struct nv_command {
    int32_t cmd; /* NV_CMD_* */
    nv_vec3 pos;
    nv_vec3 rot_deg;
    nv_vec3 vel;
} nv_command;

typedef struct nv_status {
    int32_t connected;
    int32_t client_id; /* -1 avant la connexion */
    int32_t host_id;   /* hôte de la session, -1 si inconnu */
    float rtt_ms;
    float delay_ms;   /* délai d'interpolation */
    float jitter_ms;
    uint32_t remotes; /* copies connues */
    uint32_t owned;   /* entités possédées */
    uint32_t extrapolating;
    uint32_t stale;
    float max_error_m; /* depuis le dernier rapport (1 s) */
    uint32_t snaps;    /* recalages depuis le dernier rapport */
    uint64_t io_errors;
    uint64_t internal_errors;
    char refused[64]; /* raison du refus, vide sinon */
    float loss_pct;   /* perte des paquets venus du serveur (2 dernières s), % */
    float recv_hz;    /* paquets reçus du serveur par seconde */
} nv_status;

/* Crée le client et envoie la demande de connexion. server = "ip:port".
 * Renvoie NULL si l'adresse est invalide ou si le socket ne peut être créé. */
nv_client *nv_connect(const char *server, const char *name, const char *password);
/* Annonce le départ et libère le client. Accepte NULL. */
void nv_destroy(nv_client *c);
/* Réception + envoi. Renvoie l'heure locale du client en µs. */
uint64_t nv_pump(nv_client *c);
/* Renvoie 1 et remplit *out s'il reste un événement, 0 sinon. */
int32_t nv_poll_event(nv_client *c, nv_event *out);

/* Entités possédées. local_ref = référence locale, jamais 0. */
uint32_t nv_spawn(nv_client *c, int32_t kind, uint64_t model);
uint32_t nv_net_id(nv_client *c, uint32_t local_ref); /* 0 tant que le serveur n'a pas répondu */
void nv_set_owned(nv_client *c, uint32_t local_ref, nv_vec3 pos, nv_vec3 rot_deg, nv_vec3 vel);
void nv_despawn(nv_client *c, uint32_t local_ref);
/* Conducteur d'un véhicule possédé (driver = id joueur, -1 = personne). */
void nv_set_driver(nv_client *c, uint32_t local_ref, int32_t driver);
/* Demande à devenir propriétaire d'un véhicule distant (en prenant le volant). */
void nv_take_ownership(nv_client *c, uint32_t net_id);
/* Trafic possédé : modèle du conducteur IA (0 : aucun). */
void nv_set_driver_model(nv_client *c, uint32_t local_ref, uint64_t model);
/* Personnage possédé : santé (0 à 1) et mort (0 ou 1). Envoyé seulement s'il change. */
void nv_set_health(nv_client *c, uint32_t local_ref, float health, int32_t dead);
/* Personnage possédé : vêtements portés (éléments de collection de tenue :
 * kit dans les 32 bits bas, variante dans les hauts ; 64 au plus). Envoyé
 * seulement s'ils changent. */
void nv_set_outfit(nv_client *c, uint32_t local_ref, const uint64_t *items, uint32_t n);
/* Véhicule possédé : son aspect (« mod items » posés dessus, hachages 32 bits ;
 * 192 au plus). Envoyé seulement s'il change. */
void nv_set_look(nv_client *c, uint32_t local_ref, const uint32_t *items, uint32_t n);
/* Personnage possédé : passager du véhicule d'id réseau vehicle (0 : aucun), place seat (0 = premier passager). */
void nv_set_passenger(nv_client *c, uint32_t local_ref, uint32_t vehicle, int32_t seat);
/* Personnage possédé : arme en main (hachage du jeu, 0 : mains nues). Envoyé s'il change. */
void nv_set_weapon(nv_client *c, uint32_t local_ref, uint32_t weapon);
/* Mon personnage : étoiles de recherche (0 à 6), envoyées si elles changent. */
void nv_set_wanted(nv_client *c, uint32_t local_ref, int32_t stars);
/* Mon personnage : point GPS de ma carte (has = 0 : aucun). Envoyé seulement s'il change. */
void nv_set_waypoint(nv_client *c, uint32_t local_ref, int32_t has, nv_vec3 pos);
/* Véhicule possédé : carrosserie et moteur (0 à 1), wrecked = 1 s'il est détruit. */
void nv_set_vehicle_health(nv_client *c, uint32_t local_ref, float body, float engine, int32_t wrecked);
/* Gestes de mon personnage local_ref : combinaison de NV_ACT_*, tirs depuis
 * le dernier envoi (au plus 4) et direction visée en degrés. À appeler quand
 * les gestes changent ou après des tirs. */
enum { NV_ACT_JUMP = 1, NV_ACT_CLIMB = 2, NV_ACT_RAGDOLL = 4, NV_ACT_MELEE = 8 };
void nv_send_action(nv_client *c, uint32_t local_ref, uint32_t flags, uint32_t shots, float aim_pitch_deg,
                    float aim_yaw_deg);
/* Tenue du personnage distant : copie au plus cap éléments dans out, renvoie leur nombre. */
uint32_t nv_remote_outfit(nv_client *c, uint32_t net_id, uint64_t *out, uint32_t cap);
/* Aspect du véhicule distant : copie au plus cap éléments dans out, renvoie leur nombre. */
uint32_t nv_remote_look(nv_client *c, uint32_t net_id, uint32_t *out, uint32_t cap);
/* Coup porté à la copie du personnage distant net_id (points de vie perdus chez nous). */
void nv_damage(nv_client *c, uint32_t net_id, float amount);
/* Hôte : heure (0-23, 0-59) et météo (hachages, transition 0 à 1) de son monde. */
void nv_set_world(nv_client *c, int32_t hour, int32_t minute, uint32_t weather_prev, uint32_t weather_next,
                  float weather_blend);

/* Entités distantes. */
uint32_t nv_remote_count(nv_client *c);
int32_t nv_remote_at(nv_client *c, uint32_t index, nv_remote_info *out);
/* local_pos = position actuelle de la copie dans le jeu, ou NULL si elle
 * n'existe pas encore. Renvoie 1 et remplit *out, 0 si l'entité est inconnue. */
int32_t nv_remote_command(nv_client *c, uint32_t net_id, const nv_vec3 *local_pos, nv_command *out);

void nv_get_status(nv_client *c, nv_status *out);

/* Audit de désynchronisation (diagnostic, toutes les 2 s). Les champs
 * « _error_ » et « snaps » sont remplis par le client, pas par le jeu. */
typedef struct nv_audit {
    uint32_t game_vehicles;    /* véhicules montrés par le jeu autour du joueur (~60 m) */
    uint32_t game_peds;        /* personnages, le mien exclu */
    uint32_t private_vehicles; /* dont : ni partagés par moi, ni copies (invisibles pour les autres) */
    uint32_t private_peds;
    uint32_t copies_expected;  /* entités d'autres joueurs à portée de copie */
    uint32_t copies_missing;   /* dont : sans copie vivante dans le jeu */
    uint32_t create_failed;    /* créations de copies refusées pendant la fenêtre */
    uint32_t failed_count;     /* modèles valides dans failed_models */
    uint64_t failed_models[8];
    float vehicle_error_mean_m, vehicle_error_p95_m;
    float ped_error_mean_m, ped_error_p95_m;
    uint32_t snaps;
    /* Filtre de création VISE (script nonovi-pnj.luau), compteurs cumulés. */
    uint32_t spawn_mode;  /* 0 absent, 1 observe, 2 bloque passants, 3 bloque tout */
    uint32_t spawn_hooks; /* 1 : crochet passants actif, 2 : crochet véhicules actif */
    uint32_t ped_seen, ped_blocked, vehicle_seen, vehicle_blocked;
    uint32_t script_thread_peds, script_thread_vehicles;
    uint32_t game_peds_near, game_peds_near_blocked, game_vehicles_near;
    uint32_t copies_blocked;
} nv_audit;

void nv_send_audit(nv_client *c, const nv_audit *audit);
int32_t nv_last_audit(nv_client *c, nv_audit *out);

#ifdef __cplusplus
}
#endif

#endif /* NONOVI_CLIENT_H */
