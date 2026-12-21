// À deux dans le même monde : point GPS partagé, pseudo au-dessus de la tête,
// et garde des coups de poing rejoués.
//
// Demande de Nolan (21/12) : « le pseudo au-dessus de la tête », « un point
// GPS partagé », « rends possible qu'on puisse se taper ».
//
// Point GPS. Chaque joueur annonce le point de SA carte (VehicleInfo.waypoint,
// protocole 9). Quand le point d'un autre change : s'il en pose un, je le pose
// sur ma carte (sauf si j'en ai déjà un à moins de 5 m) ; s'il retire le sien
// et que le mien est celui-là, je le retire aussi. Mon point devient alors le
// même que le sien, il le reçoit, voit qu'il l'a déjà : rien ne tourne en rond.
//
// Pseudo. Position à l'écran de la tête de chaque copie de joueur, calculée ici
// (natives : seulement dans le tick) et dessinée par l'affichage (plugin.cpp).
//
// Coups. Le coup porté sur la copie de l'autre est déjà transmis à son
// propriétaire (play.cpp : santé de la copie mesurée, message Damage). Pour que
// celui qui est frappé VOIE le coup, la copie de celui qui frappe attaque à
// mains nues pendant un court instant (actions.cpp, TASK_COMBAT_PED). Pendant ce
// temps, les coups des IA ne blessent pas (SET_AI_MELEE_WEAPON_DAMAGE_MODIFIER
// à 0) : le vrai coup est déjà compté une fois.
#include "sync.hpp"

#include <nonovi_client.h>

#include <algorithm>
#include <cmath>

namespace nonovi {

namespace {

constexpr double kWaypointPeriod = 0.5; // s entre deux lectures de ma carte
constexpr float kSameWaypoint = 5.0f;   // m : deux points plus proches sont « le même »
constexpr float kTagRange = 150.0f;     // m : au-delà, pas de pseudo
constexpr float kHeadAbove = 1.05f;     // m au-dessus du centre du personnage

float dist2d(Vec3 a, Vec3 b) { return std::hypot(a.x - b.x, a.y - b.y); }

} // namespace

void Sync::update_social()
{
    update_waypoint();
    update_nametags();
    // Fin d'un coup rejoué : les coups des IA blessent de nouveau.
    if (melee_guard_ && now_s_ >= melee_guard_until_s_) {
        game_.ai_melee_damage(true);
        melee_guard_ = false;
    }
}

void Sync::update_waypoint()
{
    if (!share_waypoint_ || my_ped_ref_ == 0 || now_s_ - waypoint_read_s_ < kWaypointPeriod)
        return;
    waypoint_read_s_ = now_s_;
    std::optional<Vec3> mine = game_.my_waypoint();

    // Points des autres joueurs.
    const uint32_t n = nv_remote_count(client_);
    for (uint32_t i = 0; i < n; ++i) {
        nv_remote_info r{};
        if (!nv_remote_at(client_, i, &r) || r.kind != NV_KIND_PLAYER || r.owner < 0 || r.owner == my_id_)
            continue;
        std::optional<Vec3> theirs;
        if (r.has_waypoint)
            theirs = Vec3{r.waypoint.x, r.waypoint.y, r.waypoint.z};
        auto [it, fresh] = waypoint_seen_.try_emplace(r.owner, theirs);
        const std::optional<Vec3> before = fresh ? std::nullopt : it->second;
        it->second = theirs;
        const bool same = before.has_value() == theirs.has_value() &&
                          (!theirs || dist2d(*before, *theirs) < 0.5f);
        if (same && !fresh)
            continue;
        const std::string who = player_name(r.owner);
        if (theirs) {
            if (mine && dist2d(*mine, *theirs) < kSameWaypoint)
                continue;
            if (game_.set_waypoint(*theirs)) {
                mine = theirs;
                toast(who + " a posé un point GPS : il est sur ta carte");
                log("point GPS de " + who + " posé sur ma carte");
            } else {
                log("point GPS de " + who + " : le jeu refuse de le poser");
            }
        } else if (before && mine && dist2d(*mine, *before) < kSameWaypoint) {
            if (game_.clear_waypoint()) {
                mine.reset();
                log(who + " a retiré son point GPS : retiré de ma carte");
            }
        }
    }

    // Mon point, envoyé s'il a changé.
    const bool changed = mine.has_value() != waypoint_sent_.has_value() ||
                         (mine && dist2d(*mine, *waypoint_sent_) > 1.0f);
    if (changed) {
        const nv_vec3 p = mine ? nv_vec3{mine->x, mine->y, mine->z} : nv_vec3{};
        nv_set_waypoint(client_, my_ped_ref_, mine ? 1 : 0, p);
        waypoint_sent_ = mine;
    }
}

void Sync::update_nametags()
{
    tags_.clear();
    if (!nametags_ || !my_ped_.valid())
        return;
    const Vec3 me = game_.entity(my_ped_).coords();
    for (const auto& [net_id, c] : copies_) {
        if (c.kind != NV_KIND_PLAYER || c.phase != Phase::Live || !c.handle.valid() || c.dead)
            continue;
        const Vec3 at = game_.entity(c.handle).coords();
        const float d = std::sqrt((at.x - me.x) * (at.x - me.x) + (at.y - me.y) * (at.y - me.y) +
                                  (at.z - me.z) * (at.z - me.z));
        if (!std::isfinite(d) || d > kTagRange)
            continue;
        const auto s = game_.screen_pos({at.x, at.y, at.z + kHeadAbove});
        if (!s)
            continue;
        NameTag t;
        t.name = player_name(c.owner);
        t.x = s->first;
        t.y = s->second;
        t.dist_m = d;
        t.host = c.owner == host_id_;
        tags_.push_back(std::move(t));
    }
}

} // namespace nonovi
