// Accès au jeu pour le client NonoVI : uniquement des natives documentées par
// le SDK VISE 0.9.0 (en-têtes vise_game.hpp / vise_natives.hpp et
// docs/natives-verified-1.0.2.1.md du dépôt VISE). Rien d'autre ne touche au
// jeu. À n'appeler que depuis le tick de script (règle VISE).
#pragma once

#include <vise_game.hpp>

#include <cmath>
#include <cstdint>
#include <algorithm>
#include <cstring>
#include <optional>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace nonovi {

using vise::NativeHandle;
using vise::Vec3;

inline constexpr float kRadToDeg = 57.29577951308232f;
inline constexpr float kDegToRad = 0.017453292519943295f;

inline Vec3 scale(Vec3 v, float k) { return {v.x * k, v.y * k, v.z * k}; }
inline float dist(Vec3 a, Vec3 b)
{
    const float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}
inline bool finite(Vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

// Santé d'un véhicule, échelle 0 à 1 de la version 1.0.2.1.
struct VehicleDamage {
    float body = 1.0f, engine = 1.0f;
    bool wrecked = false;
};

// Résultat d'une demande de création (VISE::_CREATE_VEHICLE / _CREATE_PED).
enum class CreateResult { Accepted, Busy, Refused, Unavailable };

class Game {
public:
    explicit Game(vise::Host host) : inv_(host)
    {
        // Natives propres à VISE : leur hachage se résout par leur nom.
        uint64_t h = 0;
        if (host.resolve_native_name("VISE::_CREATE_VEHICLE", &h) == VISE_OK)
            create_vehicle_ = h;
        if (host.resolve_native_name("VISE::_CREATE_PED", &h) == VISE_OK)
            create_ped_ = h;
        if (host.resolve_native_name("VISE::_GIVE_ITEM_TO_PED", &h) == VISE_OK)
            give_item_ = h;
        if (host.resolve_native_name("VISE::_LOAD_OUTFIT_COLLECTION", &h) == VISE_OK)
            load_outfit_ = h;
        if (host.resolve_native_name("VISE::_GET_OUTFIT_COLLECTION_ITEM", &h) == VISE_OK)
            outfit_item_ = h;
    }

    [[nodiscard]] bool ready() const { return inv_.ready(); }
    [[nodiscard]] bool can_create_vehicles() const { return create_vehicle_.has_value(); }
    [[nodiscard]] bool can_create_peds() const { return create_ped_.has_value(); }

    // ---- joueur local ------------------------------------------------------
    [[nodiscard]] NativeHandle my_ped() const { return vise::game::Player::local(inv_).ped_handle(); }

    // Véhicule dans lequel est le ped (handle invalide s'il est à pied).
    [[nodiscard]] NativeHandle vehicle_of(NativeHandle ped) const
    {
        if (!ped.valid())
            return {};
        return inv_.call<NativeHandle>(vise::natives::PED::GET_VEHICLE_PED_IS_USING, ped, false);
    }

    // Occupant actuel d'une place (-1 = conducteur). Le SDK propose
    // Vehicle::ped_in_seat, mais il appelle GET_LAST_PED_IN_VEHICLE_SEAT
    // (dernier occupant) : on veut l'occupant présent.
    [[nodiscard]] NativeHandle ped_in_seat(NativeHandle veh, int32_t seat = -1) const
    {
        if (!veh.valid())
            return {};
        return inv_.call<NativeHandle>(vise::natives::VEHICLE::GET_PED_IN_VEHICLE_SEAT, veh, seat);
    }

    // ---- état d'une entité ---------------------------------------------------
    [[nodiscard]] vise::game::Entity entity(NativeHandle h) const { return {inv_, h}; }
    [[nodiscard]] bool exists(NativeHandle h) const { return entity(h).exists(); }

    struct Kinematics {
        Vec3 pos, rot_deg, vel;
    };
    [[nodiscard]] Kinematics read(NativeHandle h) const
    {
        const auto e = entity(h);
        return {e.coords(), scale(e.rotation_rad(2), kRadToDeg), e.get_velocity(-1)};
    }

    // ---- modèles ---------------------------------------------------------------
    [[nodiscard]] bool model_valid(uint64_t model) const
    {
        return vise::game::Streaming(inv_).is_model_valid(model);
    }
    void request_model(uint64_t model) const { (void)vise::game::Streaming(inv_).request_model(model); }
    [[nodiscard]] bool model_loaded(uint64_t model) const
    {
        return vise::game::Streaming(inv_).has_model_loaded(model);
    }
    void release_model(uint64_t model) const { (void)vise::game::Streaming(inv_).release_model(model); }

    // ---- création asynchrone ----------------------------------------------------
    // Ni l'une ni l'autre ne renvoie l'entité : on la retrouve ensuite près du
    // point demandé (find_new_vehicle / find_new_ped).
    [[nodiscard]] CreateResult create_vehicle(uint64_t model, Vec3 pos, float heading_rad) const
    {
        if (!create_vehicle_)
            return CreateResult::Unavailable;
        const auto r = inv_.try_call<int32_t>(*create_vehicle_, model, pos, heading_rad);
        if (!r)
            return CreateResult::Unavailable; // native coupée par VISE après une faute
        return *r == 1 ? CreateResult::Accepted : *r == 0 ? CreateResult::Busy : CreateResult::Refused;
    }

    [[nodiscard]] CreateResult create_ped(uint64_t model, Vec3 pos, float heading_rad) const
    {
        if (!create_ped_)
            return CreateResult::Unavailable;
        const auto r = inv_.try_call<int32_t>(*create_ped_, model, pos, heading_rad);
        if (!r)
            return CreateResult::Unavailable;
        return *r == 1 ? CreateResult::Accepted : CreateResult::Busy;
    }

    // VEHICLE::GET_CLOSEST_VEHICLE ("v3,f32,u64,i32->h", vérifiée par désassemblage
    // dans la doc VISE). Le sens exact de `flags` en 1.0.2.1 n'est pas documenté.
    [[nodiscard]] NativeHandle closest_vehicle(Vec3 pos, float radius, uint64_t model, int32_t flags) const
    {
        return inv_.call<NativeHandle>(vise::natives::VEHICLE::GET_CLOSEST_VEHICLE, pos, radius, model, flags);
    }

    // PED::GET_CLOSEST_PED ("v3,f32,b,b,buf,b,b,b,b->b"), appelée comme le fait
    // la bibliothèque npc_director de VISE.
    [[nodiscard]] NativeHandle closest_ped(Vec3 pos, float radius) const
    {
        alignas(16) NativeHandle out{};
        const bool found = inv_.call<bool>(vise::natives::PED::GET_CLOSEST_PED, pos, radius, true, true, &out, false,
                                           false, false, false);
        return found ? out : NativeHandle{};
    }

    // ---- copies distantes ----------------------------------------------------
    // Une copie appartient à notre script : le jeu ne doit ni la recycler ni
    // lui donner un comportement propre.
    void adopt(NativeHandle h) const
    {
        (void)inv_.invoke_void(vise::natives::ENTITY::SET_ENTITY_AS_MISSION_ENTITY, h, true, true);
    }

    // Un ped copie ne réagit à rien (pas de fuite, pas de combat). Il n'est plus
    // invincible : les coups qu'il reçoit sont transmis à son propriétaire
    // (play.cpp), qui seul décide de sa mort.
    // Un personnage créé par le plugin arrive CACHÉ dans le jeu (IS_ENTITY_VISIBLE
    // faux, transparence 0) : doc VISE entity-lifecycle §2.6, étape 5. Il faut
    // les deux appels. Vu en partie à deux : les points bougeaient sur la carte
    // mais les joueurs ne se voyaient pas.
    void show(NativeHandle h) const
    {
        const auto e = entity(h);
        (void)e.set_visible(true);
        (void)e.set_alpha(255, false);
    }

    void make_puppet_ped(NativeHandle h) const
    {
        show(h);
        (void)inv_.invoke_void(vise::natives::PED::SET_BLOCKING_OF_NON_TEMPORARY_EVENTS, h, true);
        const vise::game::Ped ped(inv_, h);
        (void)ped.set_can_ragdoll(false);
        // Idée reprise du mod 4PlayersCoop (lock_clone_ai), réécrite ici : la
        // copie garde la consigne qu'on lui donne et ne joue pas d'animation
        // d'ambiance (fumer, téléphoner...) par-dessus. Les deux natives sont
        // « h,b-> » dans la doc VISE (re-deep/outfits-and-peds-tasks : SET_PED_KEEP_TASK
        // « work as expected » ; re-shards/sweep-ped-entity-player).
        (void)inv_.invoke_void(vise::natives::PED::SET_PED_KEEP_TASK, h, true);
        (void)inv_.invoke_void(vise::natives::PED::SET_PED_CAN_PLAY_AMBIENT_ANIMS, h, false);
    }

    void remove(NativeHandle& h) const
    {
        if (h.valid())
            (void)entity(h).delete_entity_safe(h, true);
        h = {};
    }

    // Point sur la carte et la mini-carte. D'après les essais en jeu documentés
    // par VISE (docs/re-deep/blips-and-cash-1.0.2.1.md) : un point à des
    // coordonnées (MAP::BLIP_ADD_FOR_COORDS) avec le style « objective » est
    // dessiné, et MAP::SET_BLIP_COORDS le fait suivre une cible mobile.
    // BLIP_ADD_FOR_ENTITY n'a jamais été vérifié et ne crée rien chez nous.
    // Renvoie 0 si le jeu n'a pas créé de point.
    [[nodiscard]] int32_t add_marker(Vec3 pos) const
    {
        constexpr uint32_t kStyleObjective = 0x1857A152u; // joaat32("blip_style_objective")
        return vise::game::Map(inv_).add_blip_for_coords(kStyleObjective, pos);
    }
    void move_marker(int32_t blip, Vec3 pos) const
    {
        if (blip != 0)
            (void)inv_.call<bool>(vise::natives::MAP::SET_BLIP_COORDS, blip, pos);
    }
    void remove_marker(int32_t& blip) const
    {
        if (blip != 0)
            (void)vise::game::Map(inv_).remove_blip(blip);
        blip = 0;
    }

    void warp_into(NativeHandle ped, NativeHandle veh, int32_t seat = -1) const
    {
        (void)vise::game::Task(inv_).warp_ped_into_vehicle(ped, veh, seat);
    }

    void pull_out(NativeHandle ped) const { (void)vise::game::Task(inv_).clear_ped_tasks_immediately(ped); }

    // ---- application des commandes ---------------------------------------------
    void steer(NativeHandle h, Vec3 rot_deg, Vec3 vel) const
    {
        const auto e = entity(h);
        (void)e.set_rotation_rad(scale(rot_deg, kDegToRad), 2, false);
        (void)e.set_velocity(vel);
    }

    void place(NativeHandle h, Vec3 pos, Vec3 rot_deg, Vec3 vel) const
    {
        const auto e = entity(h);
        (void)e.set_coords(pos);
        (void)e.set_rotation_rad(scale(rot_deg, kDegToRad), 2, false);
        (void)e.set_velocity(vel);
    }

    // Un ped à pied est placé directement (les natives de vitesse ne pilotent
    // pas sa locomotion) ; seul le cap compte.
    void place_ped(NativeHandle h, Vec3 pos, float yaw_deg) const
    {
        const auto e = entity(h);
        (void)e.set_coords(pos);
        (void)e.set_heading_rad(yaw_deg * kDegToRad);
    }

    // Après un recalage : IA et animation mises à jour dans la même image, la
    // copie n'est pas dessinée une image dans son ancienne pose (VI-MP #315).
    // PED::FORCE_PED_AI_AND_ANIMATION_UPDATE « h,b,b-> » (doc VISE re-shards
    // sweep-ped-entity-player, « corroborated »).
    void refresh_ped(NativeHandle ped) const
    {
        (void)inv_.invoke_void(vise::natives::PED::FORCE_PED_AI_AND_ANIMATION_UPDATE, ped, false, false);
    }

    void freeze(NativeHandle h, bool frozen) const { (void)entity(h).freeze_entity_position(frozen); }

    // ---- marche des personnages copiés ------------------------------------------------
    // TASK::TASK_GO_STRAIGHT_TO_COORD : le ped marche ou court vers le point avec
    // les animations du jeu. En 1.0.2.1 les paramètres forment un bloc de 0x50
    // octets passé en 10 cellules (doc VISE ped-flags-anims-tasks §5.3 et
    // outfits-and-peds-tasks, essayé en jeu : ~1,4 m/s en marche, ~5 m/s en course) :
    // +0x00 position, +0x10 f32 allure (1 marche, 2 course, 3 sprint),
    // +0x14 i32 délai en ms (-1 ou > 0), +0x20 f32 cap (40000 : indifférent).
    void go_to(NativeHandle ped, Vec3 target, float blend, int32_t timeout_ms) const
    {
        uint8_t block[0x50]{};
        const float xyz[3] = {target.x, target.y, target.z};
        const float heading = 40000.0f;
        std::memcpy(block + 0x00, xyz, sizeof xyz);
        std::memcpy(block + 0x10, &blend, sizeof blend);
        std::memcpy(block + 0x14, &timeout_ms, sizeof timeout_ms);
        std::memcpy(block + 0x20, &heading, sizeof heading);
        uint64_t c[10];
        std::memcpy(c, block, sizeof c);
        (void)inv_.invoke_void(vise::natives::TASK::TASK_GO_STRAIGHT_TO_COORD, ped, c[0], c[1], c[2], c[3], c[4],
                               c[5], c[6], c[7], c[8], c[9]);
    }
    void stop_tasks(NativeHandle ped) const { (void)vise::game::Task(inv_).clear_ped_tasks(ped); }

    // Allure et cap voulus, réglés à chaque image pendant une consigne de marche :
    // la copie change de vitesse et tourne en douceur sans relancer la consigne
    // (méthode du mod 4PlayersCoop, natives présentes dans le SDK VISE) :
    // TASK::SET_PED_DESIRED_MOVE_BLEND_RATIO « (entity, float) » (NativeDB de la
    // même version du jeu, « corroborated ») et PED::SET_PED_DESIRED_HEADING
    // « h,f32-> », cap en radians comme les autres natives de cap en 1.0.2.1.
    void set_move_pace(NativeHandle ped, float blend) const
    {
        (void)inv_.invoke_void(vise::natives::TASK::SET_PED_DESIRED_MOVE_BLEND_RATIO, ped, blend);
    }
    // Vitesse de l'animation de marche (PED::SET_PED_MOVE_RATE_OVERRIDE « h,f32-> »,
    // doc VISE natives-verified). Le jeu ignore toute valeur au-delà de 1,15
    // (relevé par VI-MP, client/follow.h) : on reste entre 1,0 et 1,15.
    void set_move_rate(NativeHandle ped, float rate) const
    {
        (void)inv_.invoke_void(vise::natives::PED::SET_PED_MOVE_RATE_OVERRIDE, ped, std::clamp(rate, 0.8f, 1.15f));
    }
    void set_desired_heading(NativeHandle ped, float heading_rad) const
    {
        (void)inv_.invoke_void(vise::natives::PED::SET_PED_DESIRED_HEADING, ped, heading_rad);
    }

    // ---- conducteurs des copies de voitures ---------------------------------------------
    // Doc VISE (re-deep/vehicles-driving-traffic §6) : « un conducteur assis SANS
    // consigne freine de plus en plus fort » ; il faut toujours lui en laisser
    // une. TASK::TASK_VEHICLE_TEMP_ACTION « h,h,i32,i32-> » (ped, voiture, action,
    // durée ms). Action 27 : freine jusqu'à l'arrêt (vérifié par VISE). Action 40 :
    // garde le volant sans toucher aux pédales (relevé par le mod 4PlayersCoop
    // sur la même version du jeu). La vitesse de la copie reste réglée par nous.
    void keep_driving(NativeHandle ped, NativeHandle veh, int32_t action, int32_t ms) const
    {
        (void)inv_.invoke_void(vise::natives::TASK::TASK_VEHICLE_TEMP_ACTION, ped, veh, action, ms);
    }
    // Angle des roues avant en radians (VEHICLE::SET_VEHICLE_STEER_BIAS « h,f32-> »,
    // écrit directement dans la direction du véhicule ; négatif = à droite).
    void set_steer(NativeHandle veh, float rad) const
    {
        (void)inv_.invoke_void(vise::natives::VEHICLE::SET_VEHICLE_STEER_BIAS, veh, rad);
    }

    // ---- vêtements ---------------------------------------------------------------------
    // Recette de la doc VISE (luau-cookbook « Dressing a Ped From an Outfit
    // Collection » et « Dressing a Ped in a Model's Outfit », essayée en jeu
    // 1.0.2.1) : la tenue d'un ped se copie dans une collection, dont VISE lit
    // les éléments un par un ; de l'autre côté, on remplit une collection avec
    // ces éléments, VISE la fait charger, puis le jeu l'applique au ped.
    [[nodiscard]] bool can_share_outfits() const { return load_outfit_.has_value() && outfit_item_.has_value(); }

    // Éléments de la tenue portée par le ped (vide si illisible).
    [[nodiscard]] std::vector<uint64_t> read_outfit(NativeHandle ped, size_t max_items) const
    {
        std::vector<uint64_t> items;
        if (!outfit_item_ || !ped.valid())
            return items;
        const auto coll = inv_.try_call<int32_t>(vise::natives::MISC::_REQUEST_OUTFIT_COLLECTION);
        if (!coll || *coll == -1)
            return items;
        const auto copied = inv_.try_call<bool>(vise::natives::MISC::_COPY_PED_OUTFIT_TO_COLLECTION, ped, *coll);
        if (copied && *copied) {
            for (int32_t i = 0; i < static_cast<int32_t>(max_items); ++i) {
                const auto item = inv_.try_call<uint64_t>(*outfit_item_, *coll, i);
                if (!item || *item == 0)
                    break; // 0 : après le dernier élément
                items.push_back(*item);
            }
        }
        (void)inv_.invoke_void(vise::natives::MISC::_RELEASE_OUTFIT_COLLECTION, *coll);
        return items;
    }

    // Nouvelle collection remplie avec les éléments ; *accepted = éléments pris
    // (le jeu refuse ceux dont il n'a pas chargé le vêtement). -1 si échec.
    [[nodiscard]] int32_t make_outfit(const std::vector<uint64_t>& items, int* accepted) const
    {
        *accepted = 0;
        const auto coll = inv_.try_call<int32_t>(vise::natives::MISC::_REQUEST_OUTFIT_COLLECTION);
        if (!coll || *coll == -1)
            return -1;
        for (const uint64_t item : items) {
            const auto ok = inv_.try_call<bool>(vise::natives::MISC::_INSERT_OUTFIT_COLLECTION_ITEM, *coll, item);
            if (ok && *ok)
                ++*accepted;
        }
        return *coll;
    }
    // Demande au jeu de charger la collection (native de VISE).
    [[nodiscard]] bool load_outfit(int32_t coll) const
    {
        if (!load_outfit_)
            return false;
        const auto ok = inv_.try_call<bool>(*load_outfit_, coll);
        return ok && *ok;
    }
    // Demande d'apparence de la collection chargée (lue une seule fois, comme
    // dans l'exemple de la doc : 12 octets portés dans une valeur de 16).
    [[nodiscard]] std::optional<NativeHandle> outfit_request(int32_t coll) const
    {
        return inv_.try_call<NativeHandle>(vise::natives::MISC::_GET_APPEARANCE_OF_OUTFIT_COLLECTION, coll);
    }
    [[nodiscard]] bool outfit_loaded(NativeHandle req) const
    {
        const auto ok = inv_.try_call<bool>(vise::natives::MISC::_HAS_OUTFIT_REQUEST_LOADED, req);
        return ok && *ok;
    }
    void apply_outfit(NativeHandle ped, NativeHandle req) const
    {
        (void)inv_.try_call<bool>(vise::natives::INVENTORY::_APPLY_INVENTORY_ITEM_TO_PED, ped, req, false);
    }
    void release_outfit(int32_t coll) const
    {
        if (coll != -1)
            (void)inv_.invoke_void(vise::natives::MISC::_RELEASE_OUTFIT_COLLECTION, coll);
    }
    // ---- aspect d'un véhicule -----------------------------------------------------------
    // Doc VISE re-deep/vehicles-driving-traffic §8 (appelées en jeu 1.0.2.1) :
    // l'aspect d'une voiture (peinture, jantes, pièces…) est la liste des
    // « mod items » posés dessus. _GET_MOD_ITEMS_ON_VEHICLE(veh, &out) écrit
    // dans out[0] un tableau de script de même forme que les listes de
    // voisins : nombre en +0x08, taille d'un élément en +0x10, éléments dès
    // +0x28, le hachage dans les 4 octets bas. _ADD_MOD_ITEM_TO_VEHICLE(veh,
    // item, false) remplace ce qui occupe la même place ; on retire avec
    // _REMOVE_MOD_ITEM_FROM_VEHICLE(veh, item). Enveloppes du SDK (Vehicle).
    [[nodiscard]] std::vector<uint32_t> vehicle_look(NativeHandle veh) const
    {
        alignas(16) uint64_t buf[8]{};
        if (!veh.valid() || !inv_.invoke_void(vise::natives::VEHICLE::_GET_MOD_ITEMS_ON_VEHICLE, veh, &buf[0]))
            return {};
        return read_u32_array(buf[0]);
    }
    void add_look_item(NativeHandle veh, uint32_t item) const
    {
        (void)vise::game::Vehicle(inv_, veh).add_mod_item(item, false);
    }
    void remove_look_item(NativeHandle veh, uint32_t item) const
    {
        (void)vise::game::Vehicle(inv_, veh).remove_mod_item(item);
    }

    // Personnage propre : boue, eau, sang et sueur effacés. Natives « h-> »
    // marquées LIVE dans la doc VISE (re-deep/wardrobe-ped-models §3.2 ;
    // natives-verified pour CLEAR_PED_BLOOD_DAMAGE). Effet seulement dans mon
    // jeu : la saleté ne fait pas partie de la tenue partagée.
    void clean_ped(NativeHandle ped) const
    {
        if (!ped.valid())
            return;
        (void)inv_.invoke_void(vise::natives::PED::CLEAR_PED_ENV_DIRT, ped);
        (void)inv_.invoke_void(vise::natives::PED::CLEAR_PED_WETNESS, ped);
        (void)inv_.invoke_void(vise::natives::PED::CLEAR_PED_BLOOD_DAMAGE, ped);
        (void)inv_.invoke_void(vise::natives::PED::_CLEAR_PED_SWEAT, ped);
    }

    // ---- arme en main -----------------------------------------------------------------
    // Lecture : WEAPON::GET_CURRENT_PED_WEAPON (essayée en jeu, doc VISE
    // outfits-and-peds-tasks §5). Don à un ped créé : VISE::_GIVE_ITEM_TO_PED
    // (luau-cookbook « Giving a Ped an Item » ; l'arme arrive quelques images
    // plus tard). En main : WEAPON::SET_CURRENT_PED_WEAPON (natives-verified).
    static constexpr uint32_t kUnarmed = 0xA2719263u; // WEAPON_UNARMED (re-deep explosions-radio-weapons)
    [[nodiscard]] bool can_give_weapons() const { return give_item_.has_value(); }
    // Arme en main, 0 pour les mains nues ou si illisible.
    [[nodiscard]] uint32_t weapon_in_hand(NativeHandle ped) const
    {
        const auto w = vise::game::Weapon(inv_).current_weapon(ped);
        return (!w || *w == kUnarmed) ? 0u : *w;
    }
    [[nodiscard]] bool has_weapon(NativeHandle ped, uint32_t weapon) const
    {
        return vise::game::Weapon(inv_).ped_has(ped, weapon);
    }
    bool give_weapon(NativeHandle ped, uint32_t weapon) const
    {
        if (!give_item_ || !ped.valid() || weapon == 0)
            return false;
        const auto r = inv_.try_call<int32_t>(*give_item_, ped, weapon, int32_t{1});
        return r && *r == 1;
    }
    void hold_weapon(NativeHandle ped, uint32_t weapon) const
    {
        (void)vise::game::Weapon(inv_).equip(ped, weapon == 0 ? kUnarmed : weapon);
    }

    // ENTITY::HAS_ENTITY_BEEN_DAMAGED_BY_ANY_PED « h->b » et
    // CLEAR_ENTITY_LAST_DAMAGE_ENTITY « h-> » (re-shards/sweep-ped-entity-player,
    // corroborées) : un coup vient-il d'un personnage (tir, coup) et non d'un choc ?
    [[nodiscard]] bool damaged_by_ped(NativeHandle h) const
    {
        return inv_.try_call<bool>(vise::natives::ENTITY::HAS_ENTITY_BEEN_DAMAGED_BY_ANY_PED, h).value_or(false);
    }
    void clear_last_damage(NativeHandle h) const
    {
        (void)inv_.invoke_void(vise::natives::ENTITY::CLEAR_ENTITY_LAST_DAMAGE_ENTITY, h);
    }

    // Mes étoiles de recherche (PLAYER::GET_PLAYER_WANTED_LEVEL, 0 à 6).
    [[nodiscard]] int32_t my_wanted_level() const
    {
        const int32_t w = vise::game::Player::local(inv_).get_wanted_level();
        return std::clamp(w, 0, 6);
    }

    // ---- dégâts des véhicules (vehicle_damage.cpp) --------------------------------------
    [[nodiscard]] VehicleDamage vehicle_damage(NativeHandle veh) const
    {
        VehicleDamage d;
        const vise::game::Vehicle v(inv_, veh);
        d.body = v.body_health();
        d.engine = v.engine_health();
        d.wrecked = is_dead(veh);
        return d;
    }
    void set_vehicle_damage(NativeHandle veh, float body, float engine) const
    {
        const vise::game::Vehicle v(inv_, veh);
        (void)v.set_body_health(body);
        (void)v.set_engine_health(engine);
    }
    // VEHICLE::EXPLODE_VEHICLE « h,b,b,h » : +0x10 ignoré, +0x18 « dernier
    // responsable », +0x20 responsable (ici aucun : référence nulle).
    void explode_vehicle(NativeHandle veh) const
    {
        (void)inv_.invoke_void(vise::natives::VEHICLE::EXPLODE_VEHICLE, veh, true, false, NativeHandle{});
    }

    // ---- gestes des personnages (actions.cpp) ------------------------------------------
    // Lecture : natives PED::IS_PED_* du profil officiel VISE (natives.1.0.2.1.json,
    // signature « h->b ») ; IS_PED_RAGDOLL et IS_PED_SHOOTING sont en plus
    // vérifiées par désassemblage (natives-verified-1.0.2.1.md) et appelées en
    // jeu (re-deep/outfits-and-peds-tasks §4, §5). try_call : une native que
    // VISE coupe après une faute compte comme « non ».
    struct PedActs {
        bool jumping = false, climbing = false, ragdoll = false, melee = false, shooting = false;
    };
    [[nodiscard]] PedActs read_acts(NativeHandle ped) const
    {
        PedActs a;
        if (!ped.valid())
            return a;
        auto yes = [&](uint64_t native) { return inv_.try_call<bool>(native, ped).value_or(false); };
        a.jumping = yes(vise::natives::PED::IS_PED_JUMPING);
        a.climbing = yes(vise::natives::PED::IS_PED_CLIMBING) || yes(vise::natives::PED::IS_PED_VAULTING);
        a.ragdoll = yes(vise::natives::PED::IS_PED_RAGDOLL);
        a.melee = yes(vise::natives::PED::IS_PED_PERFORMING_MELEE_ACTION);
        a.shooting = yes(vise::natives::PED::IS_PED_SHOOTING);
        return a;
    }

    [[nodiscard]] bool is_ragdoll(NativeHandle ped) const
    {
        return ped.valid() && inv_.try_call<bool>(vise::natives::PED::IS_PED_RAGDOLL, ped).value_or(false);
    }

    // Direction de la caméra de jeu en degrés : x = inclinaison, z = cap
    // (CAMERA::GET_GAMEPLAY_CAM_ROT, ordre 2, renvoie des radians en 1.0.2.1 :
    // natives-verified-1.0.2.1.md et vise_game.hpp).
    [[nodiscard]] Vec3 camera_rot_deg() const
    {
        const auto r = inv_.try_call<Vec3>(vise::natives::CAMERA::GET_GAMEPLAY_CAM_ROT, int32_t{2});
        return r && finite(*r) ? scale(*r, kRadToDeg) : Vec3{};
    }

    // Saut et escalade : TASK::TASK_JUMP / TASK_CLIMB, « (Ped, BOOL) », le
    // BOOL n'étant jamais lu en 1.0.2.1 (ragetools-diff-report.md).
    void jump(NativeHandle ped) const { (void)inv_.invoke_void(vise::natives::TASK::TASK_JUMP, ped, false); }
    void climb(NativeHandle ped) const { (void)inv_.invoke_void(vise::natives::TASK::TASK_CLIMB, ped, false); }

    // Chute : PED::_REQUEST_RAGDOLL_FOR_PED avec la structure RagdollParams du
    // SDK (vise_game.hpp, classe Ragdoll) ; le type « relax » est celui essayé
    // en jeu (re-deep/outfits-and-peds-tasks §4).
    bool ragdoll(NativeHandle ped, int32_t min_ms, int32_t max_ms) const
    {
        vise::game::RagdollParams p{};
        p.type_hash = vise::game::Ragdoll::kTypeRelax;
        p.min_time_ms = min_ms;
        p.max_time_ms = max_ms;
        return vise::game::Ragdoll(inv_).request(ped, p);
    }

    // Tir montré : MISC::SHOOT_SINGLE_BULLET_BETWEEN_COORDS, signature
    // « v3,v3,i32,b,u32,h,b,f32,b » (re-shards/ped-camera-world, corroborée).
    // Essai en jeu documenté (re-deep/outfits-and-peds-tasks §5) : une balle
    // sans propriétaire (référence nulle) part ; avec 0 dégât, tirée ~0,8 m
    // hors du corps, elle montre le tir sans blesser. Arguments : départ,
    // arrivée, dégâts 0, précision, arme, propriétaire nul, audible, vitesse
    // (-1 : celle de l'arme, comme dans les versions précédentes), invisible non.
    bool shoot_visual(Vec3 from, Vec3 to, uint32_t weapon) const
    {
        return inv_.invoke_void(vise::natives::MISC::SHOOT_SINGLE_BULLET_BETWEEN_COORDS, from, to, int32_t{0}, true,
                                weapon, NativeHandle{}, true, -1.0f, false);
    }

    // ---- voyage vers un autre joueur (menu F2) ----------------------------------------
    // Chargement du décor autour du point d'arrivée avant d'y placer le joueur :
    // LOAD_SCENE_START_SPHERE puis IS_LOAD_SCENE_LOADED, arrêt par LOAD_SCENE_STOP
    // (vise_game.hpp, classe Streaming : LOAD_SCENE classique absent en 1.0.2.1).
    [[nodiscard]] bool switch_in_progress() const
    {
        return vise::game::Streaming(inv_).is_player_switch_in_progress();
    }
    bool start_load_scene(Vec3 pos, float radius) const
    {
        return vise::game::Streaming(inv_).load_scene_start_sphere(pos, radius);
    }
    [[nodiscard]] bool load_scene_loaded() const { return vise::game::Streaming(inv_).is_load_scene_loaded(); }
    void stop_load_scene() const { (void)vise::game::Streaming(inv_).load_scene_stop(); }
    void request_collision(Vec3 pos) const { (void)vise::game::Streaming(inv_).request_collision_at_coord(pos); }
    // Hauteur du sol sous un point (rien si le décor n'est pas chargé).
    [[nodiscard]] std::optional<float> ground_z(Vec3 probe) const { return vise::game::World(inv_).get_ground_z(probe); }
    // Place l'entité (mon personnage, ou la voiture que je conduis) au point, cap en degrés.
    bool teleport(NativeHandle h, Vec3 pos, float yaw_deg) const { return entity(h).teleport(pos, yaw_deg * kDegToRad); }

    // ---- santé ----------------------------------------------------------------------------
    [[nodiscard]] int32_t health(NativeHandle h) const { return entity(h).health(); }
    [[nodiscard]] int32_t max_health(NativeHandle h) const { return entity(h).max_health(); }
    [[nodiscard]] bool is_dead(NativeHandle h) const { return entity(h).is_entity_dead(); }
    void set_health(NativeHandle h, int32_t value) const { (void)entity(h).set_health(std::max(value, 0)); }
    // La copie d'un joueur encaisse les coups sans mourir chez nous : réserve de
    // santé élevée, relevée à chaque coup (le coup est transmis à son propriétaire).
    void set_health_pool(NativeHandle h, int32_t value) const
    {
        const auto e = entity(h);
        (void)e.set_max_health(value);
        (void)e.set_health(value);
    }

    // ---- point GPS (carte) ---------------------------------------------------------------
    // MAP::IS_WAYPOINT_ACTIVE + MAP::_GET_WAYPOINT_COORDS, HUD::_SET_NEW_WAYPOINT_AT_COORD
    // (3 flottants SÉPARÉS, piège noté dans la doc : la classe Map du SDK s'en
    // charge) et MAP::SET_WAYPOINT_OFF : tous « live, DEEP RE » dans l'index VISE.
    [[nodiscard]] std::optional<Vec3> my_waypoint() const
    {
        const auto w = vise::game::Map(inv_).get_waypoint_coords();
        if (!w || !finite(*w) || (w->x == 0.0f && w->y == 0.0f))
            return std::nullopt; // {0,0,0} : pas de point
        return *w;
    }
    bool set_waypoint(Vec3 p) const { return vise::game::Map(inv_).set_new_waypoint_at_coord(p); }
    bool clear_waypoint() const { return vise::game::Map(inv_).set_waypoint_off(); }

    // ---- pseudo au-dessus de la tête --------------------------------------------------------
    // HUD::GET_HUD_SCREEN_POSITION_FROM_WORLD_POSITION (doc VISE cam-hud-streaming :
    // x, y de 0 à 1 ; un point hors de l'écran est ramené entre 0,1 et 0,9, donc
    // on refuse les bords et ce qui est derrière la caméra).
    [[nodiscard]] std::optional<std::pair<float, float>> screen_pos(Vec3 world) const
    {
        const auto cam = inv_.try_call<Vec3>(vise::natives::CAMERA::GET_FINAL_RENDERED_CAM_COORD);
        const auto rot = inv_.try_call<Vec3>(vise::natives::CAMERA::GET_FINAL_RENDERED_CAM_ROT, int32_t{2});
        if (cam && rot && finite(*cam) && finite(*rot)) {
            // Devant ou derrière : direction de la caméra (radians, ordre 2).
            const float fx = -std::sin(rot->z) * std::cos(rot->x);
            const float fy = std::cos(rot->z) * std::cos(rot->x);
            const float fz = std::sin(rot->x);
            const float d = (world.x - cam->x) * fx + (world.y - cam->y) * fy + (world.z - cam->z) * fz;
            if (d < 0.5f)
                return std::nullopt;
        }
        const auto p = vise::game::Hud(inv_).screen_position_from_world(world);
        if (!p || p->status != 0 || !std::isfinite(p->x) || !std::isfinite(p->y))
            return std::nullopt;
        if (p->x <= 0.1005f || p->x >= 0.8995f || p->y <= 0.1005f || p->y >= 0.8995f)
            return std::nullopt; // ramené au bord : en dehors de l'écran
        return std::make_pair(p->x, p->y);
    }

    // ---- coups de poing rejoués ------------------------------------------------------------
    // TASK::TASK_COMBAT_PED, disposition « live, DEEP RE » (index VISE, ped-flags-anims) :
    // Ped, cible, i32 combatFlags, i32 threatResponseFlags, i32 durée en ms, i32 p5.
    // La copie, mains nues, attaque la cible pendant `ms` : le jeu joue lui-même le coup.
    bool punch(NativeHandle ped, NativeHandle target, int32_t ms) const
    {
        return inv_.invoke_void(vise::natives::TASK::TASK_COMBAT_PED, ped, target, int32_t{0}, int32_t{16}, ms,
                                int32_t{0});
    }
    // PED::SET_AI_MELEE_WEAPON_DAMAGE_MODIFIER (« appliqué seulement quand l'attaquant
    // est une IA et que le dégât est un coup ») et son RESET (remet 1.0). Pendant un
    // coup rejoué, les coups des IA ne font pas de dégâts : le vrai coup est déjà
    // compté chez celui qui frappe (message Damage), il ne faut pas le compter deux fois.
    void ai_melee_damage(bool on) const
    {
        if (on)
            (void)inv_.invoke_void(vise::natives::PED::RESET_AI_MELEE_WEAPON_DAMAGE_MODIFIER);
        else
            (void)inv_.invoke_void(vise::natives::PED::SET_AI_MELEE_WEAPON_DAMAGE_MODIFIER, 0.0f);
    }

    // ---- heure et météo (monde de l'hôte) ------------------------------------------------
    struct WorldNow {
        int32_t hour = 0, minute = 0;
        uint32_t prev = 0, next = 0;
        float blend = 0.0f;
        bool weather_ok = false;
    };
    [[nodiscard]] WorldNow world_now() const
    {
        const vise::game::World w(inv_);
        WorldNow n;
        n.hour = w.clock_hours();
        n.minute = w.clock_minutes();
        if (auto ws = w.weather_state()) {
            n.prev = ws->prev_hash;
            n.next = ws->next_hash;
            n.blend = ws->blend;
            n.weather_ok = true;
        }
        return n;
    }
    void set_time(int32_t hour, int32_t minute) const { (void)vise::game::World(inv_).set_clock_time(hour, minute, 0); }
    void set_weather(uint32_t prev, uint32_t next, float blend) const
    {
        (void)vise::game::World(inv_).set_curr_weather_state(prev, next, blend, true);
    }
    void release_weather() const { (void)vise::game::World(inv_).set_weather_frozen(false); }

    // ---- trafic ambiant (monde de l'hôte) -----------------------------------------
    // Chez un invité : aucun véhicule du trafic ne doit apparaître. Les
    // multiplicateurs de densité sont « pour cette image » : à rappeler à
    // chaque tick (helpers Population du SDK VISE).
    void suppress_traffic_this_frame() const
    {
        const vise::game::Population p(inv_);
        (void)p.set_vehicle_density_this_frame(0.0f);
        (void)p.set_random_vehicle_density_this_frame(0.0f);
        (void)p.set_parked_vehicle_density_this_frame(0.0f);
        (void)p.set_vehicle_density_on_roads_this_frame(0.0f);
    }
    // Piétons : plus de nouveaux passants (densité 0 à chaque image). Les peds
    // de « scénario » (vendeurs, employés) ne sont pas coupés : la doc VISE
    // indique que des magasins en ont besoin.
    void suppress_peds_this_frame() const
    {
        const vise::game::Population p(inv_);
        (void)p.set_ped_density_this_frame(0.0f);
        (void)p.set_wandering_ped_density_this_frame(0.0f);
    }
    // Retire d'un coup le trafic déjà présent (VEHICLE::_CLEAR_AMBIENT_VEHICLE_POPULATION).
    void clear_traffic() const { (void)vise::game::Population(inv_).clear_ambient_vehicle_population(); }

    // Écran visible (fin du chargement ou d'un fondu). CAMERA::IS_SCREEN_FADED_IN,
    // vérifiée dans docs/natives-verified-1.0.2.1.md de VISE.
    [[nodiscard]] bool screen_visible() const { return inv_.call<bool>(vise::natives::CAMERA::IS_SCREEN_FADED_IN); }

    // Nettoyage d'une grande zone par le jeu lui-même : MISC::CLEAR_AREA (4 cellules,
    // masque 64 bits) avec le masque « tout » du menu VISE, puis
    // MISC::CLEAR_AREA_OF_PEDS(pos, r, true, false, 0), appelés comme le fait la
    // fonction « Clear Area » du menu VISE (trainer.cpp, rayon jusqu'à 500 m).
    void clear_area(Vec3 center, float radius) const
    {
        constexpr uint64_t kClearAreaAllFlagsMask = 0x00000007FF7FDD37ULL; // vise-menu trainer.cpp
        (void)vise::game::Population(inv_).clear_area(center, radius, kClearAreaAllFlagsMask);
        (void)inv_.invoke_void(vise::natives::MISC::CLEAR_AREA_OF_PEDS, center, radius, true, false, int32_t{0});
    }

    // Voitures garées : test du 20/12, elles continuaient d'apparaître malgré la
    // densité 0 par image (206 retirées de près en 2 min 30). Le plafond
    // persistant (VEHICLE::_SET_VEHICLE_DENSITY_MULTIPLIER_CAP, qui règle les
    // plafonds « trafic » et « garées », doc VISE ped-spawning-population)
    // est mis à 0 tant qu'on est invité, puis remis à 1.
    void set_traffic_cap(float cap) const { (void)vise::game::Population(inv_).set_vehicle_density_cap(cap); }

    // Voitures garées = « générateurs de véhicules » du décor, pas la population
    // ambiante (test du 20/12 : ni la densité, ni le plafond, ni CLEAR_AREA ne les
    // arrêtaient). VEHICLE::SET_ALL_VEHICLE_GENERATORS_ACTIVE_IN_AREA
    // (signature « v3,v3,b » du profil VISE 1.0.2.1) éteint ceux d'une boîte ;
    // VEHICLE::SET_ALL_VEHICLE_GENERATORS_ACTIVE (sans argument) les rallume tous.
    void set_parked_generators(Vec3 lo, Vec3 hi, bool active) const
    {
        (void)inv_.invoke_void(vise::natives::VEHICLE::SET_ALL_VEHICLE_GENERATORS_ACTIVE_IN_AREA, lo, hi, active);
    }
    void enable_all_parked_generators() const
    {
        (void)inv_.invoke_void(vise::natives::VEHICLE::SET_ALL_VEHICLE_GENERATORS_ACTIVE);
    }

    // POPULATION::_CLEAR_ALL_AMBIENT_POPULATION_OF_TYPE (i32 type 0..3, doc VISE
    // ped-spawning-population) : retrait global de chaque type de population
    // ambiante. Le sens exact des 4 types n'est pas documenté : on demande les 4.
    void clear_all_ambient_types() const
    {
        for (int32_t type = 0; type <= 3; ++type)
            (void)inv_.invoke_void(vise::natives::POPULATION::_CLEAR_ALL_AMBIENT_POPULATION_OF_TYPE, type);
    }

    // ---- entités du jeu autour du joueur -------------------------------------------
    // PED::GET_PED_NEARBY_VEHICLES (ped, &out) et PED::GET_PED_NEARBY_PEDS
    // (ped, &out, -1) : vérifiées en jeu par VISE (docs/re-deep/
    // entity-lifecycle-1.0.2.1.md §5, portée 50-66 m, 32 au plus). Elles écrivent
    // dans out[0] un pointeur vers un tableau de script, à lire dans le même
    // tick : nombre u32 à +0x08, taille d'élément u32 (0x10) à +0x10, références
    // de 16 octets à partir de +0x28. Remplace GET_CLOSEST_VEHICLE sans modèle,
    // qui faisait planter le jeu (test en jeu du 20/12).
    [[nodiscard]] std::vector<NativeHandle> nearby_vehicles(NativeHandle ped) const
    {
        alignas(16) uint64_t buf[8]{};
        if (!inv_.invoke_void(vise::natives::PED::GET_PED_NEARBY_VEHICLES, ped, &buf[0]))
            return {};
        return read_entity_array(buf[0]);
    }
    [[nodiscard]] std::vector<NativeHandle> nearby_peds(NativeHandle ped) const
    {
        alignas(16) uint64_t buf[8]{};
        if (!inv_.invoke_void(vise::natives::PED::GET_PED_NEARBY_PEDS, ped, &buf[0], int32_t{-1}))
            return {};
        return read_entity_array(buf[0]);
    }

    // ---- nettoyage du monde de l'invité -------------------------------------------
    // Ces tests suivent la liste de contrôle de la doc VISE
    // (docs/re-deep/entity-lifecycle-1.0.2.1.md, section 3) avant de retirer une
    // entité que notre script n'a pas créée.
    [[nodiscard]] bool is_mission_entity(NativeHandle h) const
    {
        return inv_.call<bool>(vise::natives::ENTITY::IS_ENTITY_A_MISSION_ENTITY, h);
    }
    [[nodiscard]] bool is_player_ped(NativeHandle ped) const
    {
        return inv_.call<bool>(vise::natives::PED::IS_PED_A_PLAYER, ped);
    }
    [[nodiscard]] bool uses_scenario(NativeHandle ped) const
    {
        return inv_.call<bool>(vise::natives::PED::IS_PED_USING_ANY_SCENARIO, ped);
    }
    [[nodiscard]] int32_t passenger_seats(NativeHandle veh) const
    {
        return inv_.call<int32_t>(vise::natives::VEHICLE::GET_VEHICLE_MAX_NUMBER_OF_PASSENGERS, veh);
    }

    // ---- divers ------------------------------------------------------------------
    [[nodiscard]] uint64_t model_of(NativeHandle h) const { return entity(h).model_hash(); }

private:
    // Lecture prudente du tableau : la mémoire est vérifiée avant d'être lue, et
    // un en-tête inattendu donne une liste vide plutôt qu'une lecture au hasard.
    static std::vector<NativeHandle> read_entity_array(uint64_t addr)
    {
        constexpr uint32_t kMaxCount = 64;
        std::vector<NativeHandle> out;
        if (addr < 0x10000 || !readable(addr, 0x28))
            return out;
        const auto* base = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(addr));
        uint32_t count = 0, elem = 0;
        std::memcpy(&count, base + 0x08, sizeof count);
        std::memcpy(&elem, base + 0x10, sizeof elem);
        if (elem != 0x10 || count > kMaxCount || !readable(addr + 0x28, size_t{count} * 16))
            return out;
        for (uint32_t i = 0; i < count; ++i) {
            NativeHandle h{};
            std::memcpy(&h, base + 0x28 + size_t{i} * 16, sizeof h);
            if (h.valid())
                out.push_back(h);
        }
        return out;
    }
    // Tableau de script d'éléments dont le hachage est dans les 4 octets bas
    // (même en-tête que read_entity_array, taille d'élément lue).
    static std::vector<uint32_t> read_u32_array(uint64_t addr)
    {
        constexpr uint32_t kMaxCount = 256;
        std::vector<uint32_t> out;
        if (addr < 0x10000 || !readable(addr, 0x28))
            return out;
        const auto* base = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(addr));
        uint32_t count = 0, elem = 0;
        std::memcpy(&count, base + 0x08, sizeof count);
        std::memcpy(&elem, base + 0x10, sizeof elem);
        if (elem < 4 || elem > 64 || count > kMaxCount || !readable(addr + 0x28, size_t{count} * elem))
            return out;
        out.reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t v = 0;
            std::memcpy(&v, base + 0x28 + size_t{i} * elem, sizeof v);
            if (v != 0 && v != 0xFFFFFFFFu)
                out.push_back(v);
        }
        return out;
    }
    static bool readable(uint64_t addr, size_t len)
    {
#ifdef _WIN32
        MEMORY_BASIC_INFORMATION mbi{};
        const auto* p = reinterpret_cast<const void*>(static_cast<uintptr_t>(addr));
        if (VirtualQuery(p, &mbi, sizeof mbi) != sizeof mbi || mbi.State != MEM_COMMIT)
            return false;
        if ((mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                            PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) == 0 ||
            (mbi.Protect & PAGE_GUARD) != 0)
            return false;
        const auto end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        return static_cast<uintptr_t>(addr) + len <= end;
#else
        (void)addr;
        (void)len;
        return false;
#endif
    }

    vise::game::NativeInvoker inv_;
    std::optional<uint64_t> create_vehicle_;
    std::optional<uint64_t> create_ped_;
    std::optional<uint64_t> give_item_;    // VISE::_GIVE_ITEM_TO_PED
    std::optional<uint64_t> load_outfit_;  // VISE::_LOAD_OUTFIT_COLLECTION
    std::optional<uint64_t> outfit_item_;  // VISE::_GET_OUTFIT_COLLECTION_ITEM
};

} // namespace nonovi
