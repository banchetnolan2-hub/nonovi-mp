// Synchronisation des entités entre le jeu et le client réseau (nonovi_client.h).
//
// À chaque tick de script :
//   1. pump() : réseau (réception, envoi) et événements du serveur ;
//   2. mes entités : mon personnage et le véhicule que je conduis sont lus dans
//      le jeu et envoyés (je fais autorité sur leur physique) ;
//   3. copies : chaque entité d'un autre joueur a une copie locale, créée de
//      façon asynchrone puis pilotée par les commandes du client (vitesse,
//      recalage, gel).
#pragma once

#include <chrono>

#include "game.hpp"

#include <nonovi_client.h>

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string_view>
#include <string>
#include <vector>

namespace nonovi {

inline bool is_vehicle_kind(int32_t k) { return k == NV_KIND_VEHICLE || k == NV_KIND_AMBIENT; }
inline bool is_ambient_kind(int32_t k) { return k == NV_KIND_AMBIENT || k == NV_KIND_AMBIENT_PED; }

// Un joueur de la partie, pour le menu F2.
struct PlayerEntry {
    int32_t id = -1;
    std::string name;
    bool me = false;
    bool host = false;
    bool located = false; // position connue (on peut aller vers lui)
    float dist_m = 0;     // distance depuis moi
};

// Pseudo d'un autre joueur à dessiner au-dessus de sa tête (x, y : 0 à 1).
struct NameTag {
    std::string name;
    float x = 0, y = 0;
    float dist_m = 0;
    bool host = false;
};

// Ce que l'affichage de diagnostic montre, copié à chaque tick.
struct HudSnapshot {
    nv_status status{};
    int copies_live = 0;
    int copies_pending = 0;
    int copies_failed = 0;
    bool driving = false;
    int role = 0;        // 0 : inconnu, 1 : hôte, 2 : invité
    int traffic = 0;     // véhicules du trafic partagés (hôte) ou reçus (invité)
    int spawn_events = 0; // créations de véhicules signalées par VISE (hôte)
    int removed = 0;      // voitures et piétons du jeu retirés (invité)
    std::vector<std::string> recent; // derniers messages du journal
    // Menu F2.
    std::vector<PlayerEntry> players;
    std::string travel;         // voyage en cours ou dernier résultat
    bool land_on_host = true;   // invité : atterrir chez l'hôte en arrivant
    // Annonces à l'écran (arrivée, départ, reconnexion), affichées même
    // quand le diagnostic est masqué.
    std::vector<std::string> toasts;
    // Pseudos au-dessus des têtes, et compteurs de la page diagnostic (F2).
    std::vector<NameTag> tags;
    int acts_replayed = 0;
    int punches_replayed = 0;
    int shots_replayed = 0;
    int ped_snaps = 0;
    bool waypoint_shared = false; // j'ai un point GPS, annoncé aux autres
    bool has_audit = false;       // audit de désynchronisation (audit.cpp)
    nv_audit audit{};
};

class Sync {
public:
    using Logger = std::function<void(const std::string&)>;

    // N'appelle aucune native à la construction ni à la destruction : les
    // natives ne sont permises que dans le tick.
    Sync(Game& game, nv_client* client, Logger log);
    Sync(const Sync&) = delete;
    Sync& operator=(const Sync&) = delete;

    void tick(double dt_s);
    // Quitter la partie (menu F2), depuis le tick : retire toutes les copies,
    // rend au jeu son trafic, sa météo et ses voitures garées. Mes propres
    // véhicules et passants restent dans mon jeu.
    void leave();
    // Événement « vise:vehicle_spawn » de VISE (thread du tick) : un véhicule
    // vient d'être créé par le jeu. Chez l'hôte, c'est ainsi qu'on découvre le trafic.
    void on_vehicle_spawn_event(std::string_view payload_json);
    // Audit et test du filtre de création VISE (audit.cpp).
    using Emitter = std::function<void(std::string_view name, std::string_view json)>;
    void set_emitter(Emitter e) { emit_ = std::move(e); }
    void on_spawn_probe(std::string_view payload_json);   // « nonovi:pnj_stats »
    void on_spawn_event_audit(std::string_view payload_json, bool vehicle); // « vise:*_spawn »
    [[nodiscard]] HudSnapshot snapshot() const;

    // Menu F2 (appelés depuis le tick) : aller à côté d'un joueur, et choix
    // d'atterrir automatiquement chez l'hôte en rejoignant la partie.
    void go_to_player(int32_t player_id);
    void set_land_on_host(bool on) { land_on_host_ = on; }
    void set_replay_shots(bool on) { replay_shots_ = on; }
    void set_puppet_driving(bool on) { puppet_driving_ = on; }
    void set_return_after_death(bool on) { return_after_death_ = on; }
    void set_share_waypoint(bool on) { share_waypoint_ = on; }
    void set_nametags(bool on) { nametags_ = on; }
    // Onglet Perso (wardrobe.cpp, depuis le tick) : ma tenue vient de changer,
    // on la relit et la renvoie tout de suite au lieu d'attendre la relecture
    // régulière. player_outfit : tenue d'un autre joueur telle qu'elle est
    // déjà mise sur sa copie dans mon jeu (vide si pas encore).
    void outfit_changed();
    [[nodiscard]] std::vector<uint64_t> player_outfit(int32_t player_id) const;

private:
    // Étapes de création d'une copie (aucune n'attend : chaque tick avance d'un pas).
    enum class Phase { LoadModel, Create, Find, Live, Failed };

    struct Copy {
        int32_t kind = NV_KIND_PLAYER;
        uint64_t model = 0;
        Phase phase = Phase::LoadModel;
        double since_s = 0; // heure d'entrée dans la phase
        int attempts = 0;   // essais de création (au plus kMaxAttempts)
        bool fresh = true;  // vient d'entrer dans sa phase
        NativeHandle handle{};
        int32_t marker = 0; // point sur la carte (0 : aucun)
        Vec3 marker_pos{};  // position actuelle du point
        Vec3 spawn_pos{};
        bool frozen = false;
        bool seated = false; // ped copie assis dans une copie de véhicule
        double ownership_asked_s = -1; // dernière demande de propriété (véhicule)
        int32_t owner = -1;            // joueur propriétaire
        // Conducteur de la copie d'une voiture du trafic (play.cpp).
        enum class Driver { None, Load, Create, Find, Live } dphase = Driver::None;
        NativeHandle driver{};
        uint64_t driver_model = 0;
        double driver_since_s = 0;
        int driver_tries = 0;
        Vec3 driver_spawn{};
        // Personnage copié : santé et marche (play.cpp).
        bool health_ready = false;
        int32_t last_hp = -1;
        double shown_s = -100.0; // dernier « rendre visible » (personnage) // santé mesurée à l'image précédente (-1 : à mesurer)
        bool dead = false;
        float walk_blend = 0.0f;      // allure demandée (0 : arrêté)
        double walk_sent_s = -1.0;    // dernière consigne de marche
        Vec3 walk_check_pos{};        // contrôle : la consigne fait-elle avancer ?
        double walk_check_s = -1.0;
        Vec3 walk_check_target{};
        // Vêtements de la copie d'un personnage (outfit.cpp).
        std::vector<uint64_t> outfit_applied; // tenue déjà mise sur la copie
        std::vector<uint64_t> outfit_loading; // tenue en cours de chargement
        int32_t outfit_coll = -1;             // collection en cours (-1 : aucune)
        NativeHandle outfit_req{};
        bool outfit_req_ready = false;
        double outfit_since_s = 0;
        double outfit_next_s = 0;  // prochain essai permis
        int outfit_tries = 0;      // échecs pour la tenue voulue
        // Marche : dernière consigne envoyée (play.cpp).
        Vec3 walk_aim{};
        float walk_pace = 0.0f;       // allure lissée, réglée à chaque image
        float walk_heading = -10.0f;  // cap de la dernière consigne (rad ; < -6 : aucune)
        double walk_tick_s = -1.0;    // dernière image de marche (lissage)
        double walk_far_s = -1.0;     // depuis quand la copie est loin derrière (-1 : non)
        float walk_rate = 1.0f;       // vitesse de l'animation demandée
        float walk_gain = 0.0f;       // correction d'allure mesurée (copie trop lente : > 0)
        Vec3 walk_prev_pos{};         // position à l'image précédente (vitesse réelle)
        // Conduite d'une copie de voiture (play.cpp, drive_copy).
        float steer = 0.0f;           // angle des roues appliqué (rad)
        float steer_prev_yaw = 0.0f;  // cap à l'image précédente (rad)
        double steer_prev_s = -1.0;
        int32_t drive_action = 0;     // dernière consigne du conducteur (0 : aucune)
        double drive_sent_s = -100.0;
        double seat_try_s = -100.0; // dernier essai pour l'asseoir dans un véhicule
        // Arme en main (weapons.cpp).
        uint32_t weapon_held = 0;
        uint32_t weapon_wanted = 0;
        int weapon_gives = 0;
        double weapon_give_s = -100.0;
        // Gestes reçus, à rejouer (actions.cpp).
        uint32_t act_flags = 0;      // gestes en cours chez le propriétaire
        uint32_t act_new = 0;        // gestes commencés, pas encore rejoués
        int shots_pending = 0;       // tirs à montrer
        float aim_pitch = 0, aim_yaw = 0;
        double act_until_s = -100.0; // jusque-là, la marche laisse le geste se jouer
        double ragdoll_s = -100.0;   // dernière chute demandée
        // Dégâts d'une copie de véhicule (vehicle_damage.cpp).
        double damage_check_s = -100.0;
        bool exploded = false;
        // Aspect de la copie d'un véhicule (vehicle_look.cpp).
        std::vector<uint32_t> look_target; // aspect voulu par le propriétaire
        int look_rounds = 0;               // passes faites pour cet aspect
        double look_next_s = 0;            // prochaine vérification
        bool look_done = false;            // copie conforme (ou abandon)
        int32_t wanted_seen = 0; // étoiles déjà annoncées (police.cpp)
    };

    struct Owned {
        int32_t kind = NV_KIND_VEHICLE;
        NativeHandle handle{};
        int32_t driver_sent = -2; // dernier conducteur annoncé (-2 : jamais)
        double unused_s = 0;      // temps depuis que je ne le conduis plus
        bool driver_model_sent = false; // trafic (hôte) : modèle du conducteur annoncé
        NativeHandle puppet_driver{};    // conducteur gardé d'une copie devenue mienne
        uint32_t act_sent = 0;           // passant (hôte) : gestes déjà annoncés
        double look_read_s = -100.0;     // dernière lecture de son aspect
        std::vector<uint32_t> look_sent{}; // aspect annoncé (vehicle_look.cpp)
    };

    // Monde de l'hôte (host_world.cpp).
    enum class Role { Unknown, Host, Guest };
    struct Candidate {
        uint64_t model = 0;
        Vec3 pos{};
        double seen_s = 0;
    };
    void update_role();
    void update_zone();
    [[nodiscard]] bool outranks(int32_t player) const;
    void update_traffic_host();
    void update_traffic_guest();
    bool world_ready();
    bool remove_world_vehicle(NativeHandle veh);
    bool remove_world_ped(NativeHandle ped);
    void share_ambient(NativeHandle veh, uint64_t model);
    void share_peds(Vec3 me);
    void swap_for_closer(const std::vector<NativeHandle>& found);
    [[nodiscard]] float nearest_player_dist(Vec3 p) const;
    [[nodiscard]] int traffic_count() const;

    // Partie jouable à deux (play.cpp).
    void update_play();
    void drive_copy(Copy& c, const nv_command& cmd);
    [[nodiscard]] bool is_copy_ped(NativeHandle h) const;
    void update_world_sync();
    void update_my_health();
    void update_proximity_ownership();
    void update_drivers();
    void update_player_copy(uint32_t net_id, Copy& c, const nv_remote_info& r, const nv_command& cmd);
    void update_ped_copy(uint32_t net_id, Copy& c, const nv_remote_info& r, const nv_command& cmd);
    void walk_copy(Copy& c, const nv_command& cmd, Vec3 here, Vec3 target);
    void seated_hits(uint32_t net_id, Copy& c);
    void on_damaged(float amount, int32_t from);
    void on_world(const nv_event& e);
    void drop_driver(Copy& c) const;

    // Vêtements (outfit.cpp).
    void update_my_outfit();
    void update_copy_outfit(uint32_t net_id, Copy& c, const nv_remote_info& r);
    // Arme en main (weapons.cpp).
    void update_my_weapon();
    void update_copy_weapon(Copy& c, const nv_remote_info& r);
    void drop_outfit(Copy& c) const;
    // Gestes : saut, escalade, chute, tirs (actions.cpp).
    void update_my_actions();
    // Police (police.cpp).
    void update_my_wanted();
    void update_copy_wanted(Copy& c, const nv_remote_info& r);
    // Dégâts des véhicules (vehicle_damage.cpp).
    void update_my_vehicle_damage();
    void update_copy_vehicle_damage(Copy& c, const nv_remote_info& r);
    // Aspect des véhicules (vehicle_look.cpp).
    void update_my_vehicle_looks();
    void update_copy_vehicle_look(uint32_t net_id, Copy& c, const nv_remote_info& r);
    void on_action(const nv_event& e);
    void replay_actions(Copy& c);
    void replay_punch(Copy& c, const std::string& who);

    // Point GPS, pseudos, garde des coups rejoués (social.cpp).
    void update_social();
    void update_waypoint();
    void update_nametags();

    // Voyage vers un autre joueur (travel.cpp).
    void update_travel();
    void start_travel(int32_t player_id, bool automatic);
    void update_return_after_death(bool have_me, Vec3 me);
    [[nodiscard]] std::string player_name(int32_t id) const;

    // Passager (sync.cpp) : ma place, et le véhicule d'un id réseau chez moi.
    void update_my_seat(NativeHandle veh);
    [[nodiscard]] NativeHandle vehicle_handle(uint32_t net_id) const;

    void handle_events();
    void update_audit();
    [[nodiscard]] bool probe_active() const;
    [[nodiscard]] bool probe_blocks_peds() const;
    CreateResult create_ped_gated(uint64_t model, Vec3 pos, float heading_rad);
    void note_copy_failed(uint64_t model) const;
    void log_status();
    void update_mine(double dt_s);
    void update_copies(double dt_s);
    void advance_spawn(uint32_t net_id, Copy& c, Vec3 target, float yaw_deg);
    void set_phase(Copy& c, Phase p) const;
    void drop(Copy& c) const; // retire la copie du jeu (point sur la carte compris)
    [[nodiscard]] bool spawn_in_progress() const;
    [[nodiscard]] bool handle_in_use(NativeHandle h) const;
    void log(const std::string& line);
    void toast(const std::string& text); // annonce à l'écran pendant kToastTime

    Game& game_;
    nv_client* client_;
    Logger logger_;
    // audit.cpp
    Emitter emit_;
    double audit_s_ = 0;
    double audit_logged_s_ = 0;
    mutable uint32_t audit_failed_ = 0;
    mutable std::vector<uint64_t> audit_failed_models_;
    nv_audit probe_{};          // compteurs du script nonovi-pnj.luau
    double probe_seen_s_ = -100.0;
    uint32_t near_peds_ = 0, near_peds_blocked_ = 0, near_vehicles_ = 0, copies_blocked_ = 0;
    double now_s_ = 0;
    double status_logged_s_ = 0;
    std::chrono::steady_clock::time_point last_wall_{};

    int32_t my_id_ = -1;
    uint32_t my_ped_ref_ = 0;
    uint64_t my_ped_model_ = 0;
    uint64_t seen_model_ = 0;       // dernier modèle lu pour mon personnage
    double seen_model_since_s_ = 0; // depuis quand
    NativeHandle my_ped_{};
    std::map<uint32_t, Owned> owned_;  // local_ref -> véhicule possédé
    std::map<uint32_t, Copy> copies_;  // net_id -> copie d'une entité distante
    int find_flags_index_ = 0;
    bool driving_ = false;
    std::vector<std::string> recent_;

    Role role_ = Role::Unknown;
    // Monde par zones, comme GTA Online (host_world.cpp) : je fais vivre le
    // trafic et les passants autour de moi, sauf si un joueur prioritaire
    // (l'hôte, puis le plus ancien) est près de moi : c'est alors son monde.
    bool populating_ = false;
    bool zone_known_ = false;     // populating_ déjà décidé une fois
    Vec3 me_pos_{};               // ma position ce tick (copies lointaines)
    int dormant_copies_ = 0;      // copies du trafic lointaines non créées (journal)
    std::vector<Candidate> candidates_; // véhicules signalés, à retrouver dans le jeu
    int spawn_events_ = 0;
    bool probe_logged_ = false;
    double ready_since_s_ = -1.0; // jeu chargé et personnage partagé depuis (s)
    bool ready_logged_ = false;
    double nearby_scan_s_ = -1.0;
    double guest_clear_s_ = 0.0;
    double generators_off_s_ = -100.0;
    bool generators_logged_ = false;
    double wide_clear_s_ = -100.0;   // dernier nettoyage de grande zone (invité)
    bool wide_clear_off_ = false;    // coupé s'il a retiré une de mes copies
    int wide_clears_ = 0;  // dernier retrait global du trafic (invité)
    int guest_removed_ = 0;       // entités du jeu retirées chez l'invité
    int guest_removed_logged_ = 0;

    // Partie jouable à deux (play.cpp).
    double world_sent_s_ = -100.0;
    bool world_applied_logged_ = false;
    bool weather_frozen_ = false;
    bool walk_disabled_ = false;  // la marche par consigne ne marche pas : retour au placement
    int walk_failures_ = 0;
    std::map<int32_t, Vec3> player_pos_; // id joueur -> position de sa copie (ou la mienne)

    // Menu F2 et voyage (travel.cpp).
    std::map<int32_t, std::string> names_;     // id joueur -> pseudo
    std::map<int32_t, Vec3> player_target_;    // id joueur -> dernière position reçue du réseau
    std::map<int32_t, float> player_yaw_;      // id joueur -> cap reçu (degrés)
    int32_t host_id_ = -1;
    bool land_on_host_ = true;
    bool puppet_driving_ = true;   // nonovi.ini « puppet_driving = 0 » : pas de volant ni de consigne
    bool replay_shots_ = true;     // nonovi.ini « replay_shots = 0 » : tirs non montrés
    // Mes gestes (actions.cpp).
    uint32_t act_sent_ = 0;        // derniers gestes envoyés
    int shots_unsent_ = 0;         // tirs pas encore envoyés
    double act_sent_s_ = -100.0;
    bool shooting_before_ = false; // IS_PED_SHOOTING à l'image précédente
    double last_shot_s_ = -100.0;
    bool melee_logged_ = false;
    bool ragdoll_logged_ = false;
    int acts_replayed_ = 0;        // gestes rejoués depuis le dernier état (journal)
    int shots_replayed_ = 0;
    bool landed_ = false;          // déjà atterri chez l'hôte depuis le lancement du jeu
    enum class Travel { None, Loading, Settling } travel_ = Travel::None;
    int32_t travel_to_ = -1;
    double travel_since_s_ = 0;
    Vec3 travel_dest_{};
    std::string travel_text_;
    std::vector<PlayerEntry> players_; // liste du menu, refaite à chaque tick

    // Vêtements (outfit.cpp).
    double outfit_read_s_ = -100.0;
    std::vector<uint64_t> my_outfit_;
    uint32_t outfit_ref_ = 0;
    double weapon_read_s_ = -100.0;
    bool peds_logged_ = false;
    int traffic_swaps_ = 0;
    // Annonces à l'écran : texte et heure de fin. known_players_ survit aux
    // reconnexions (le serveur renvoie alors toute la liste des joueurs : ce
    // ne sont pas des arrivées).
    std::vector<std::pair<std::string, double>> toasts_;
    std::set<int32_t> known_players_;
    bool link_lost_ = false;
    double vehicle_damage_read_s_ = -100.0;
    int vehicle_damage_applied_ = 0; // copies remises aux dégâts du propriétaire (journal)
    int vehicles_exploded_ = 0;
    int look_budget_ = 0;     // copies retouchées encore permises ce tick
    int looks_applied_ = 0;   // copies mises à l'aspect du propriétaire (journal)
    int seated_hits_ = 0;
    double wanted_read_s_ = -100.0;
    int32_t my_wanted_ = 0; // mes étoiles (0 : pas recherché)
    bool return_after_death_ = true;
    bool died_ = false;           // mort, pas encore revenu près des autres
    double alive_since_s_ = -1.0; // vivant et écran visible depuis // coups transmis à des joueurs assis en voiture (journal) // voitures échangées pour une plus proche d'un joueur (journal)
    uint32_t seat_net_sent_ = 0;  // véhicule où je suis passager, déjà annoncé
    int32_t seat_sent_ = -1; // personnage dont my_outfit_ est la tenue
    bool outfit_unavailable_logged_ = false;
    int ped_snaps_ = 0; // recalages des personnages copiés depuis le dernier état (play.cpp)
    // Point GPS, pseudos, coups (social.cpp, actions.cpp).
    double waypoint_read_s_ = -100.0;
    std::optional<Vec3> waypoint_sent_;                    // mon point annoncé
    std::map<int32_t, std::optional<Vec3>> waypoint_seen_; // id joueur -> son point
    std::vector<NameTag> tags_;
    bool share_waypoint_ = true; // nonovi.ini « share_waypoint = 0 » : point GPS non partagé
    bool nametags_ = true;       // pseudos calculés (réglage du menu F2)
    bool melee_guard_ = false;        // coups des IA sans dégâts pendant un coup rejoué
    double melee_guard_until_s_ = 0;
    int punches_replayed_ = 0;        // depuis le lancement (journal, diagnostic)
    int acts_total_ = 0, shots_total_ = 0;
};

} // namespace nonovi
