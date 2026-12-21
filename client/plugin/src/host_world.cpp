// Monde partagé par zones, comme GTA Online.
//
// Avant (jusqu'au 21/12) : seul l'hôte faisait vivre le trafic ; un invité
// loin de lui roulait dans des rues vides. Maintenant chaque joueur fait vivre
// le trafic et les passants AUTOUR DE LUI et les partage, sauf si un joueur
// prioritaire est à moins de kZoneEnter (l'hôte d'abord, puis le plus ancien,
// c'est-à-dire le plus petit numéro) : on est alors dans SA zone, et on se
// comporte en invité (ci-dessous). Écart kZoneEnter / kZoneLeave : pas de
// va-et-vient à la limite. L'heure et la météo restent celles de l'hôte.
//
// Le texte qui suit décrit les deux comportements ; « hôte » y veut dire
// « joueur qui fait vivre sa zone ».
//
// Problème réglé : chaque jeu avait son propre trafic. Un invité qui conduisait
// renversait chez l'hôte des voitures qu'il ne voyait pas, et inversement.
//
//  - Hôte : le plugin repère les véhicules que son jeu crée autour de lui et les
//    partage (type « trafic »). Il fait autorité sur leur physique, comme pour
//    son propre véhicule ; l'IA de son jeu les conduit.
//  - Invité : son jeu ne crée plus de trafic ni de passants (densité 0 à chaque
//    image). Ce qui existait déjà (voitures garées, passants, trafic restant) est
//    retiré : un retrait global toutes les 2 s, le nettoyage par le jeu d'une
//    zone de 400 m toutes les 5 s, plus la liste des voitures et
//    piétons autour de lui (deux fois par seconde, 6 retraits au plus à chaque fois). Il affiche à la place des copies des
//    véhicules de l'hôte, pilotées comme les autres copies.
//  - Si l'hôte part, le serveur désigne le plus ancien des joueurs restants, qui
//    reçoit la propriété de ce trafic (événement « propriété gagnée » déjà géré).
//
// Repérage du trafic chez l'hôte : VISE signale chaque création de véhicule par
// le jeu (événement « vise:vehicle_spawn », avec modèle et position, sans
// l'entité). On retrouve l'entité comme pour les copies : GET_CLOSEST_VEHICLE
// avec ce modèle, près de cette position (méthode vérifiée en jeu). En pratique
// le jeu n'en signale aucune pour son trafic (0 au test du 20/12) : l'essentiel
// vient de la liste des véhicules autour de l'hôte (GET_PED_NEARBY_VEHICLES).
#include "sync.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>

namespace nonovi {

namespace {

constexpr float kTrafficRange = 150.0f;      // au-delà, un véhicule du trafic n'est plus partagé
constexpr float kAdoptRange = 120.0f;        // et n'est pas adopté au-delà de cette distance
constexpr int kMaxTraffic = 48;              // le serveur en accepte 56
constexpr float kSwapMargin = 30.0f;         // échange : la nouvelle est 30 m plus près d'un joueur
constexpr int kMaxSwapsPerScan = 2;
constexpr double kCandidateMinAge = 0.1;     // le véhicule apparaît un tick ou deux après l'événement
constexpr double kCandidateMaxAge = 3.0;
constexpr float kCandidateRadius = 6.0f;
constexpr int32_t kFindFlags = 70;           // valeur qui a fonctionné en jeu pour les copies
constexpr double kReadyDelay = 5.0;          // attente après la fin du chargement (s)
constexpr int kMaxLookupsPerTick = 4;        // recherches de véhicules signalés par tick
constexpr double kGuestClearPeriod = 2.0;    // retrait global du trafic chez l'invité (s)
constexpr float kSweepRange = 90.0f;         // l'invité nettoie jusqu'à cette distance
constexpr float kWideClearRadius = 400.0f;   // grande zone vidée par le jeu (invité)
constexpr double kWideClearPeriod = 5.0;
constexpr double kNearbyScanPeriod = 0.5;    // liste des entités autour de moi (s)
constexpr double kGeneratorsPeriod = 2.0;    // générateurs de voitures garées (invité)
constexpr float kGeneratorsHalf = 1000.0f;
constexpr int kMaxRemovalsPerScan = 6;       // retraits par liste (invité)
constexpr float kPedAdoptRange = 50.0f;      // passants partagés jusqu'à cette distance de l'hôte
constexpr float kPedRange = 70.0f;           // au-delà, un passant n'est plus partagé
constexpr int kMaxPeds = 20;                 // le serveur en accepte 24
constexpr int kNewPedsPerScan = 2;           // lecture de la tenue : ~50 natives par passant
constexpr float kZoneEnter = 200.0f;         // un joueur prioritaire plus près : sa zone
constexpr float kZoneLeave = 300.0f;         // et j'en ressors au-delà

// Points de recherche autour de l'hôte (un par tick, à tour de rôle).
// Lecture minimale du JSON produit par VISE (core/src/spawn_intercept.cpp) :
// {"kind":"vehicle","source":"game_hook","action":"allow","model":"0x…",…,"x":1.0,"y":2.0,"z":3.0,…}
std::string_view json_string(std::string_view j, std::string_view key)
{
    const std::string pat = "\"" + std::string(key) + "\":\"";
    const auto at = j.find(pat);
    if (at == std::string_view::npos)
        return {};
    const auto start = at + pat.size();
    const auto end = j.find('"', start);
    return end == std::string_view::npos ? std::string_view{} : j.substr(start, end - start);
}

bool json_number(std::string_view j, std::string_view key, float& out)
{
    const std::string pat = "\"" + std::string(key) + "\":";
    const auto at = j.find(pat);
    if (at == std::string_view::npos)
        return false;
    const std::string rest(j.substr(at + pat.size(), 32));
    char* end = nullptr;
    out = std::strtof(rest.c_str(), &end);
    return end != rest.c_str() && std::isfinite(out);
}

} // namespace

void Sync::on_vehicle_spawn_event(std::string_view j)
{
    ++spawn_events_;
    if (!populating_)
        return;
    // Nos propres copies passent aussi par là (source « vise_native ») : à ignorer.
    if (json_string(j, "source") == "vise_native" || json_string(j, "action") == "block")
        return;
    const std::string model_text(json_string(j, "model"));
    Candidate c;
    c.model = std::strtoull(model_text.c_str(), nullptr, 16);
    if (c.model == 0 || !json_number(j, "x", c.pos.x) || !json_number(j, "y", c.pos.y) ||
        !json_number(j, "z", c.pos.z))
        return;
    c.seen_s = now_s_;
    if (candidates_.size() < 64)
        candidates_.push_back(c);
}

void Sync::leave()
{
    if (melee_guard_) { // coups des IA de nouveau normaux
        game_.ai_melee_damage(true);
        melee_guard_ = false;
    }
    for (auto& [id, c] : copies_)
        drop(c);
    copies_.clear();
    for (auto& [ref, o] : owned_)
        game_.remove(o.puppet_driver);
    owned_.clear();
    if (travel_ != Travel::None) {
        game_.stop_load_scene();
        travel_ = Travel::None;
    }
    if (role_ != Role::Unknown && !populating_) {
        game_.set_traffic_cap(1.0f);
        game_.enable_all_parked_generators();
    }
    populating_ = false;
    zone_known_ = false;
    if (weather_frozen_) {
        game_.release_weather();
        weather_frozen_ = false;
    }
    role_ = Role::Unknown;
    log("je quitte la partie : copies retirées, mon jeu reprend son propre monde");
}

void Sync::update_role()
{
    nv_status st{};
    nv_get_status(client_, &st);
    host_id_ = st.connected ? st.host_id : -1;
    Role r = Role::Unknown;
    if (st.connected && st.host_id >= 0)
        r = st.host_id == st.client_id ? Role::Host : Role::Guest;
    if (r == role_)
        return;
    if (role_ == Role::Guest && weather_frozen_) { // l'heure et la météo restent celles de l'hôte
        game_.release_weather();
        weather_frozen_ = false;
    }
    role_ = r;
    if (r == Role::Host)
        log("je suis l'hôte : l'heure et la météo de mon jeu sont celles de tous");
    else if (r == Role::Guest)
        log("je rejoins la partie : heure et météo de l'hôte");
    if (r == Role::Unknown && zone_known_ && !populating_) {
        game_.set_traffic_cap(1.0f);
        game_.enable_all_parked_generators();
    }
    if (r == Role::Unknown)
        zone_known_ = false;
}

// Le joueur `player` a-t-il priorité sur moi pour faire vivre une zone ?
// L'hôte d'abord, puis le plus petit numéro (le plus ancien).
bool Sync::outranks(int32_t player) const
{
    if (player == host_id_)
        return true;
    if (my_id_ == host_id_)
        return false;
    return player < my_id_;
}

void Sync::update_zone()
{
    if (role_ == Role::Unknown || !my_ped_.valid())
        return;
    const Vec3 me = game_.entity(my_ped_).coords();
    bool populate = true;
    int32_t owner_of_zone = -1;
    for (const auto& [id, pos] : player_pos_) {
        if (id == my_id_ || !outranks(id))
            continue;
        const float d = dist(me, pos);
        if (d < (populating_ || !zone_known_ ? kZoneEnter : kZoneLeave)) {
            populate = false;
            owner_of_zone = id;
        }
    }
    if (zone_known_ && populate == populating_)
        return;
    const bool first = !zone_known_;
    zone_known_ = true;
    populating_ = populate;
    if (populate) {
        if (!first) {
            game_.set_traffic_cap(1.0f); // le jeu reprend son trafic normal autour de moi
            game_.enable_all_parked_generators();
        }
        log("ma zone : je fais vivre le trafic et les passants autour de moi et je les partage");
    } else {
        // Mes copies sont des entités de mission : le retrait du trafic ne les touche pas.
        game_.clear_traffic();
        log("zone de " + player_name(owner_of_zone) + " : son trafic remplace le mien");
    }
}

int Sync::traffic_count() const
{
    if (populating_)
        return static_cast<int>(
            std::count_if(owned_.begin(), owned_.end(), [](auto& o) { return o.second.kind == NV_KIND_AMBIENT; }));
    return static_cast<int>(std::count_if(copies_.begin(), copies_.end(), [](auto& c) {
        return c.second.kind == NV_KIND_AMBIENT && c.second.handle.valid();
    }));
}

// Distance au joueur le plus proche (moi ou la copie d'un autre joueur).
float Sync::nearest_player_dist(Vec3 p) const
{
    float best = std::numeric_limits<float>::max();
    for (const auto& [_, at] : player_pos_)
        best = std::min(best, dist(p, at));
    return best;
}

// Plafond atteint (en ville, voitures garées et trafic dépassent vite 48) :
// les voitures partagées doivent être celles que les joueurs VOIENT. Avant,
// les premières trouvées restaient partagées, même loin, et une voiture garée
// juste à côté de l'invité pouvait ne jamais l'être (Nolan, 20/12 : « on ne
// voit pas les mêmes voitures garées »). Maintenant une voiture non partagée
// nettement plus proche d'un joueur prend la place de la plus éloignée.
void Sync::swap_for_closer(const std::vector<NativeHandle>& found)
{
    if (traffic_count() < kMaxTraffic || player_pos_.empty())
        return;
    for (int swaps = 0; swaps < kMaxSwapsPerScan; ++swaps) {
        // La plus proche des voitures non partagées...
        NativeHandle best{};
        float best_d = std::numeric_limits<float>::max();
        for (const NativeHandle v : found) {
            if (handle_in_use(v) || !game_.exists(v))
                continue;
            const float d = nearest_player_dist(game_.entity(v).coords());
            if (d < best_d) {
                best_d = d;
                best = v;
            }
        }
        // ... contre la plus éloignée des partagées.
        auto farthest = owned_.end();
        float farthest_d = -1.0f;
        for (auto it = owned_.begin(); it != owned_.end(); ++it) {
            if (it->second.kind != NV_KIND_AMBIENT || !game_.exists(it->second.handle))
                continue;
            const float d = nearest_player_dist(game_.entity(it->second.handle).coords());
            if (d > farthest_d) {
                farthest_d = d;
                farthest = it;
            }
        }
        if (!best.valid() || farthest == owned_.end() || best_d + kSwapMargin >= farthest_d)
            return;
        game_.remove(farthest->second.puppet_driver);
        nv_despawn(client_, farthest->first);
        owned_.erase(farthest);
        share_ambient(best, game_.model_of(best));
        ++traffic_swaps_;
    }
}

void Sync::share_ambient(NativeHandle veh, uint64_t model)
{
    if (!veh.valid() || handle_in_use(veh) || traffic_count() >= kMaxTraffic)
        return;
    const uint32_t ref = nv_spawn(client_, NV_KIND_AMBIENT, model);
    if (ref != 0)
        owned_[ref] = Owned{NV_KIND_AMBIENT, veh, -1, 0}; // -1 : personne au volant, rien à annoncer
}

// Passants de l'hôte (demande de Nolan, 20/12 : « on ne voit pas les mêmes
// PNJ »). Avant, l'invité retirait ses passants et n'en recevait aucun : il
// voyait des rues vides. L'hôte partage maintenant les piétons à pied autour
// de lui (liste GET_PED_NEARBY_PEDS, vérifiée en jeu, portée ~60 m) avec leur
// tenue, et annonce leur mort ; son IA les fait marcher, l'invité affiche des
// copies qui marchent comme celles des joueurs.
void Sync::share_peds(Vec3 me)
{
    int peds = static_cast<int>(
        std::count_if(owned_.begin(), owned_.end(), [](auto& o) { return o.second.kind == NV_KIND_AMBIENT_PED; }));
    // Mort chez moi : annoncé, la copie tombe aussi. À terre (renversé,
    // bousculé) : annoncé aussi, la copie tombe chez les autres (actions.cpp).
    for (auto& [ref, o] : owned_)
        if (o.kind == NV_KIND_AMBIENT_PED) {
            const bool dead = game_.is_dead(o.handle);
            nv_set_health(client_, ref, dead ? 0.0f : 1.0f, dead ? 1 : 0); // envoyé s'il change
            const uint32_t acts = !dead && game_.is_ragdoll(o.handle) ? uint32_t{NV_ACT_RAGDOLL} : 0u;
            if (acts != o.act_sent) {
                nv_send_action(client_, ref, acts, 0, 0.0f, 0.0f);
                o.act_sent = acts;
            }
        }
    int fresh = 0;
    for (const NativeHandle p : game_.nearby_peds(my_ped_)) {
        if (peds >= kMaxPeds || fresh >= kNewPedsPerScan)
            break;
        if (handle_in_use(p) || !game_.exists(p) || game_.is_player_ped(p) || game_.is_dead(p) ||
            game_.vehicle_of(p).valid() || dist(game_.entity(p).coords(), me) > kPedAdoptRange)
            continue;
        const uint64_t model = game_.model_of(p);
        if (model == 0)
            continue;
        const uint32_t ref = nv_spawn(client_, NV_KIND_AMBIENT_PED, model);
        if (ref == 0)
            continue;
        owned_[ref] = Owned{NV_KIND_AMBIENT_PED, p, -1, 0}; // -1 : pas de conducteur à annoncer
        if (game_.can_share_outfits()) {
            const auto items = game_.read_outfit(p, 64);
            if (!items.empty())
                nv_set_outfit(client_, ref, items.data(), static_cast<uint32_t>(items.size()));
        }
        ++peds;
        ++fresh;
    }
    if (peds > 0 && !peds_logged_) {
        peds_logged_ = true;
        log("je partage les passants autour de moi (" + std::to_string(peds) + " pour commencer)");
    }
}

// Test en jeu (hôte) : écran noir au chargement, le plugin bloquait le jeu dès
// qu'il devenait hôte, avant même la fin du chargement. Le travail sur le
// trafic attend donc que le jeu soit chargé (écran visible, personnage partagé)
// depuis 5 s. Pendant le chargement, rien n'est cherché ni retiré.
bool Sync::world_ready()
{
    const bool ok = my_ped_.valid() && my_ped_ref_ != 0 && game_.screen_visible();
    if (!ok) {
        ready_since_s_ = -1.0;
        return false;
    }
    if (ready_since_s_ < 0.0)
        ready_since_s_ = now_s_;
    if (now_s_ - ready_since_s_ < kReadyDelay)
        return false;
    if (!ready_logged_) {
        ready_logged_ = true;
        log("jeu chargé : le travail sur le trafic commence");
    }
    return true;
}

void Sync::update_traffic_host()
{
    if (!world_ready()) {
        candidates_.clear();
        return;
    }
    const Vec3 me = game_.entity(my_ped_).coords();

    // 1. Véhicules signalés par VISE, retrouvés par modèle et position
    //    (au plus 4 recherches par tick).
    int lookups = 0;
    for (auto it = candidates_.begin(); it != candidates_.end() && lookups < kMaxLookupsPerTick;) {
        const double age = now_s_ - it->seen_s;
        if (age < kCandidateMinAge) {
            ++it;
            continue;
        }
        NativeHandle v{};
        if (dist(it->pos, me) <= kAdoptRange) {
            ++lookups;
            v = game_.closest_vehicle(it->pos, kCandidateRadius, it->model, kFindFlags);
        }
        if (v.valid() || age > kCandidateMaxAge) {
            share_ambient(v, it->model);
            it = candidates_.erase(it);
        } else {
            ++it;
        }
    }

    // 2. Véhicules du jeu autour de l'hôte (GET_PED_NEARBY_VEHICLES), deux fois
    //    par seconde. GET_CLOSEST_VEHICLE sans modèle n'est plus utilisée : elle
    //    faisait planter le jeu (fautes répétées dans le code du jeu, test du 20/12).
    if (now_s_ - nearby_scan_s_ >= kNearbyScanPeriod) {
        nearby_scan_s_ = now_s_;
        const auto found = game_.nearby_vehicles(my_ped_);
        if (!probe_logged_) {
            probe_logged_ = true;
            log("recherche des voitures autour de moi : " + std::to_string(found.size()) + " trouvées");
        }
        for (const NativeHandle v : found)
            if (!handle_in_use(v) && dist(game_.entity(v).coords(), me) <= kAdoptRange)
                share_ambient(v, game_.model_of(v));
        swap_for_closer(found);
        share_peds(me);
    }

    // 3. Portée : le trafic trop loin de moi ou disparu n'est plus partagé.
    for (auto it = owned_.begin(); it != owned_.end();) {
        const float range = it->second.kind == NV_KIND_AMBIENT_PED ? kPedRange : kTrafficRange;
        if (is_ambient_kind(it->second.kind) &&
            (!game_.exists(it->second.handle) || dist(game_.entity(it->second.handle).coords(), me) > range)) {
            game_.remove(it->second.puppet_driver);
            nv_despawn(client_, it->first);
            it = owned_.erase(it);
        } else {
            ++it;
        }
    }
}

void Sync::update_traffic_guest()
{
    candidates_.clear();
    // Trafic que je partageais (ou que j'ai repris) : loin de moi, il n'est
    // plus partagé ; celui de la zone où j'entre vient de son joueur.
    if (my_ped_.valid()) {
        const Vec3 me = game_.entity(my_ped_).coords();
        for (auto it = owned_.begin(); it != owned_.end();) {
            const float range = it->second.kind == NV_KIND_AMBIENT_PED ? kPedRange : kTrafficRange;
            if (is_ambient_kind(it->second.kind) &&
                (!game_.exists(it->second.handle) || dist(game_.entity(it->second.handle).coords(), me) > range)) {
                game_.remove(it->second.puppet_driver);
                nv_despawn(client_, it->first);
                it = owned_.erase(it);
            } else {
                ++it;
            }
        }
    }
    game_.set_traffic_cap(0.0f);
    game_.suppress_traffic_this_frame();

    // Voitures garées : générateurs éteints dans une boîte de 2 km autour de moi,
    // dès le chargement et toutes les 2 s (la boîte suit mes déplacements).
    if (my_ped_.valid() && now_s_ - generators_off_s_ >= kGeneratorsPeriod) {
        generators_off_s_ = now_s_;
        const Vec3 at = game_.entity(my_ped_).coords();
        if (finite(at)) {
            game_.set_parked_generators({at.x - kGeneratorsHalf, at.y - kGeneratorsHalf, at.z - 500.0f},
                                        {at.x + kGeneratorsHalf, at.y + kGeneratorsHalf, at.z + 1000.0f}, false);
            if (!generators_logged_) {
                generators_logged_ = true;
                log("monde de l'hôte : voitures garées coupées dans 1 km autour de moi");
            }
        }
    }
    game_.suppress_peds_this_frame();

    // Recherché par la police : rien n'est retiré, sinon la police que mon jeu
    // envoie disparaîtrait aussitôt (police.cpp). Le trafic coupé reste coupé.
    if (my_wanted_ > 0)
        return;

    // Le jeu remet parfois du trafic malgré la densité 0 : retrait global régulier.
    // Mes copies sont des entités de mission : il ne les touche pas.
    if (now_s_ - guest_clear_s_ >= kGuestClearPeriod) {
        guest_clear_s_ = now_s_;
        game_.clear_traffic();
    }

    // Balayage autour de moi : voitures garées et piétons déjà présents,
    // seulement une fois le jeu chargé.
    if (!world_ready())
        return;
    const Vec3 me = game_.entity(my_ped_).coords();

    // Test du 20/12 : la liste des entités proches ne porte qu'à 50-66 m, on
    // voyait donc les voitures et piétons disparaître en s'approchant. Le jeu
    // vide lui-même une zone de 400 m toutes les 5 s. Mes copies sont des
    // entités de mission ; si l'une disparaît juste après (update_copies le
    // signale), ce nettoyage est coupé pour la partie.
    if (!wide_clear_off_ && now_s_ - wide_clear_s_ >= kWideClearPeriod) {
        wide_clear_s_ = now_s_;
        game_.clear_area(me, kWideClearRadius);
        game_.clear_all_ambient_types();
        if (wide_clears_++ == 0)
            log("monde de l'hôte : nettoyage de la zone autour de moi (400 m) toutes les 5 s");
    }

    if (now_s_ - nearby_scan_s_ >= kNearbyScanPeriod) {
        nearby_scan_s_ = now_s_;
        if (!probe_logged_) {
            probe_logged_ = true;
            log("nettoyage autour de moi : " + std::to_string(game_.nearby_vehicles(my_ped_).size()) +
                " voitures et " + std::to_string(game_.nearby_peds(my_ped_).size()) + " piétons vus");
        }
        int budget = kMaxRemovalsPerScan;
        for (const NativeHandle v : game_.nearby_vehicles(my_ped_))
            if (budget > 0 && dist(game_.entity(v).coords(), me) <= kSweepRange && remove_world_vehicle(v)) {
                ++guest_removed_;
                --budget;
            }
        for (const NativeHandle ped : game_.nearby_peds(my_ped_))
            if (budget > 0 && dist(game_.entity(ped).coords(), me) <= kSweepRange && remove_world_ped(ped)) {
                ++guest_removed_;
                --budget;
            }
    }

    // Journal : la première fois, puis toutes les 50 entités.
    if (guest_removed_ > 0 && (guest_removed_logged_ == 0 || guest_removed_ - guest_removed_logged_ >= 50)) {
        guest_removed_logged_ = guest_removed_;
        char line[128];
        std::snprintf(line, sizeof line, "monde de l'hôte : %d voitures et piétons de mon jeu retirés", guest_removed_);
        log(line);
    }
}

// Retire un piéton créé par le jeu. Jamais : un joueur, une de mes copies, une
// entité de mission (d'une mission du jeu ou d'un autre script), un ped de
// scénario (vendeurs : les magasins en ont besoin).
bool Sync::remove_world_ped(NativeHandle ped)
{
    if (!game_.exists(ped) || handle_in_use(ped) || game_.is_player_ped(ped) || game_.is_mission_entity(ped) || game_.uses_scenario(ped))
        return false;
    if (game_.vehicle_of(ped).valid())
        return false; // dans une voiture : retiré avec elle
    game_.remove(ped);
    return true;
}

// Retire une voiture créée par le jeu, garée ou roulante. La doc VISE indique
// qu'il faut d'abord retirer ses occupants (sinon le jeu plante) ; si l'un
// d'eux est un joueur ou ne peut pas être retiré, on laisse la voiture.
bool Sync::remove_world_vehicle(NativeHandle veh)
{
    if (!game_.exists(veh) || handle_in_use(veh) || game_.is_mission_entity(veh))
        return false;
    const int32_t seats = std::clamp(game_.passenger_seats(veh), 0, 15);
    std::array<NativeHandle, 17> riders{};
    size_t n = 0;
    for (int32_t seat = -1; seat < seats; ++seat) {
        const NativeHandle o = game_.ped_in_seat(veh, seat);
        if (!o.valid())
            continue;
        if (handle_in_use(o) || game_.is_player_ped(o) || game_.is_mission_entity(o))
            return false;
        riders[n++] = o;
    }
    for (size_t i = 0; i < n; ++i)
        game_.remove(riders[i]);
    NativeHandle v = veh;
    game_.remove(v);
    return true;
}

} // namespace nonovi
