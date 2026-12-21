// Voyage vers un autre joueur (menu F2) et arrivée chez l'hôte.
//
// Demande de Nolan (20/12) : que son pote « atterrisse dans son monde » et
// voie ce qu'il voit. Le monde de l'hôte (heure, météo, trafic autour de lui)
// est déjà recopié chez l'invité (host_world.cpp, play.cpp), mais l'invité
// apparaissait là où sa propre sauvegarde l'avait laissé, loin de l'hôte : il
// ne voyait donc ni l'hôte ni son trafic. Ici :
//   - en rejoignant la partie, l'invité est placé une fois à côté de l'hôte
//     (désactivable dans le menu ou par « land_on_host = 0 » dans nonovi.ini) ;
//   - le menu F2 permet à chacun d'aller à côté de n'importe quel joueur.
//
// Déroulement, sans jamais attendre dans le tick :
//   1. Loading  : le jeu charge le décor autour du point d'arrivée
//                 (LOAD_SCENE_START_SPHERE), au plus kLoadTimeout secondes ;
//   2. on place mon personnage, ou la voiture que je conduis, à côté du joueur,
//      posé sur le sol s'il est connu (GET_GROUND_Z_AND_NORMAL_FOR_3D_COORD) ;
//   3. Settling : on demande les collisions du point pendant kSettleTime
//                 secondes, puis LOAD_SCENE_STOP.
// Ma position est ensuite envoyée normalement : chez les autres, ma copie est
// recalée d'un coup (écart > 3 m), comme après n'importe quel déplacement brusque.
#include "sync.hpp"

#include <cmath>
#include <cstdio>

namespace nonovi {

namespace {

constexpr double kLoadTimeout = 8.0;  // s : au-delà on y va même si le décor n'est pas prêt
constexpr double kSettleTime = 2.0;   // s : demandes de collision après l'arrivée
constexpr float kLoadRadius = 120.0f; // m : décor chargé autour du point d'arrivée
constexpr float kBeside = 3.0f;       // m : à côté du joueur, pas sur lui
constexpr float kBesideVehicle = 6.0f; // m : quand je suis en voiture
constexpr float kMaxGroundGap = 15.0f; // m : sol trouvé trop loin de sa position = on garde la sienne

} // namespace

std::string Sync::player_name(int32_t id) const
{
    if (auto it = names_.find(id); it != names_.end() && !it->second.empty())
        return it->second;
    return "joueur n°" + std::to_string(id);
}

void Sync::go_to_player(int32_t player_id)
{
    start_travel(player_id, false);
}

void Sync::start_travel(int32_t player_id, bool automatic)
{
    if (travel_ != Travel::None) {
        travel_text_ = "déjà en route, patiente un instant";
        return;
    }
    if (player_id == my_id_ || player_id < 0)
        return;
    const auto it = player_target_.find(player_id);
    if (it == player_target_.end()) {
        travel_text_ = "position de " + player_name(player_id) + " pas encore reçue";
        return;
    }
    if (!my_ped_.valid() || game_.switch_in_progress()) {
        travel_text_ = "impossible pour l'instant (changement de personnage en cours)";
        return;
    }
    travel_to_ = player_id;
    travel_dest_ = it->second;
    travel_since_s_ = now_s_;
    travel_ = Travel::Loading;
    game_.start_load_scene(travel_dest_, kLoadRadius);
    game_.request_collision(travel_dest_);
    travel_text_ = "en route vers " + player_name(player_id) + "...";
    log(std::string(automatic ? "automatique : " : "menu : ") + "je vais à côté de " +
        player_name(player_id));
}

// Après la mort : le jeu fait réapparaître le joueur (hôpital...), souvent
// loin de l'autre joueur. Une fois l'écran revenu et le personnage vivant
// depuis 3 s, il est ramené à côté du joueur le plus proche s'il en est à
// plus de 150 m (nonovi.ini « return_after_death = 0 » pour ne pas le faire).
void Sync::update_return_after_death(bool have_me, Vec3 me)
{
    constexpr double kAliveDelay = 3.0;
    constexpr float kFar = 150.0f;
    if (!my_ped_.valid())
        return;
    if (game_.is_dead(my_ped_)) {
        if (!died_) {
            died_ = true;
            log("je suis mort : retour près des autres après la réapparition" +
                std::string(return_after_death_ ? "" : " (désactivé dans nonovi.ini)"));
        }
        alive_since_s_ = -1.0;
        return;
    }
    if (!died_)
        return;
    if (!game_.screen_visible() || game_.switch_in_progress()) {
        alive_since_s_ = -1.0;
        return;
    }
    if (alive_since_s_ < 0.0)
        alive_since_s_ = now_s_;
    if (now_s_ - alive_since_s_ < kAliveDelay)
        return;
    died_ = false;
    if (!return_after_death_ || !have_me)
        return;
    int32_t best = -1;
    float best_d = 0.0f;
    for (const auto& [id, at] : player_target_) {
        if (id == my_id_)
            continue;
        const float d = dist(me, at);
        if (best < 0 || d < best_d) {
            best = id;
            best_d = d;
        }
    }
    if (best < 0)
        return;
    if (best_d <= kFar) {
        log("réapparu près de " + player_name(best) + " : pas de déplacement");
        return;
    }
    toast("Retour à côté de " + player_name(best));
    start_travel(best, true);
}

void Sync::update_travel()
{
    // Liste des joueurs pour le menu (moi compris), avec leur distance.
    Vec3 me{};
    const bool have_me = my_ped_.valid();
    if (have_me)
        me = game_.entity(my_ped_).coords();
    players_.clear();
    if (my_id_ >= 0) {
        PlayerEntry self;
        self.id = my_id_;
        self.name = "moi";
        self.me = true;
        self.host = my_id_ == host_id_;
        players_.push_back(self);
    }
    for (const auto& [id, name] : names_) {
        if (id == my_id_)
            continue;
        PlayerEntry p;
        p.id = id;
        p.name = player_name(id);
        p.host = id == host_id_;
        if (auto t = player_target_.find(id); t != player_target_.end()) {
            p.located = true;
            p.dist_m = have_me ? dist(me, t->second) : 0.0f;
        }
        players_.push_back(p);
    }

    switch (travel_) {
    case Travel::None:
        // Invité qui arrive : une seule fois par lancement du jeu (pas après
        // une simple reconnexion, qui ne doit pas déplacer le joueur).
        if (land_on_host_ && !landed_ && role_ == Role::Guest && host_id_ >= 0 &&
            player_target_.count(host_id_) && world_ready()) {
            landed_ = true;
            const float d = have_me ? dist(me, player_target_[host_id_]) : 1e9f;
            if (d > 50.0f)
                start_travel(host_id_, true);
            else
                log("je suis déjà près de l'hôte : pas de déplacement");
        }
        update_return_after_death(have_me, me);
        return;

    case Travel::Loading: {
        // Le joueur visé bouge pendant le chargement : on suit sa dernière position.
        if (auto t = player_target_.find(travel_to_); t != player_target_.end())
            travel_dest_ = t->second;
        const bool loaded = game_.load_scene_loaded();
        if (!loaded && now_s_ - travel_since_s_ < kLoadTimeout)
            return;
        if (!my_ped_.valid()) {
            game_.stop_load_scene();
            travel_ = Travel::None;
            travel_text_ = "voyage annulé (personnage introuvable)";
            return;
        }
        // À côté du joueur, derrière lui selon son cap (on ne tombe pas dessus).
        const NativeHandle veh = game_.vehicle_of(my_ped_);
        const bool in_car = veh.valid() && game_.ped_in_seat(veh, -1) == my_ped_;
        const float yaw = player_yaw_.count(travel_to_) ? player_yaw_[travel_to_] : 0.0f;
        const float back = (in_car ? kBesideVehicle : kBeside);
        // Cap du jeu : 0° = nord (+y), sens trigonométrique ; « derrière » = opposé.
        const float a = yaw * kDegToRad;
        Vec3 dest{travel_dest_.x + std::sin(a) * back, travel_dest_.y - std::cos(a) * back, travel_dest_.z};
        if (const auto gz = game_.ground_z({dest.x, dest.y, dest.z + 5.0f});
            gz && std::isfinite(*gz) && std::fabs(*gz - dest.z) < kMaxGroundGap)
            dest.z = *gz;
        dest.z += in_car ? 1.0f : 0.5f;
        game_.teleport(in_car ? veh : my_ped_, dest, yaw);
        travel_dest_ = dest;
        travel_since_s_ = now_s_;
        travel_ = Travel::Settling;
        char line[160];
        std::snprintf(line, sizeof line, "arrivé à côté de %s (décor %s)", player_name(travel_to_).c_str(),
                      loaded ? "chargé" : "pas encore chargé, chargement après coup");
        log(line);
        travel_text_ = "arrivé à côté de " + player_name(travel_to_);
        return;
    }

    case Travel::Settling:
        game_.request_collision(travel_dest_);
        if (now_s_ - travel_since_s_ >= kSettleTime) {
            game_.stop_load_scene();
            travel_ = Travel::None;
        }
        return;
    }
}

} // namespace nonovi
