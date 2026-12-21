// Aspect des véhicules (peinture, jantes, pièces…).
//
// Vu en jeu (21/12, Nolan invité, son pote hôte) : « on voit le même type de
// véhicule mais pas le même modèle ». Le modèle envoyé est bien le même ; ce
// qui diffère, c'est l'aspect. Doc VISE (re-deep/vehicles-driving-traffic §8) :
// l'aspect d'une voiture est la liste des « mod items » posés dessus (~140),
// et deux voitures neuves du même modèle diffèrent sur ~55 d'entre eux.
//
// Chez le propriétaire : l'aspect de chaque véhicule possédé est lu à son
// partage puis toutes les kRereadPeriod secondes (une voiture peut passer au
// garage), au plus kReadsPerTick par tick, et envoyé seulement s'il change.
//
// Chez les autres : la recette de la doc. On lit l'aspect de la copie, on
// retire ce que le propriétaire n'a pas, on ajoute ce qui manque ; puis on
// relit kCheckDelay plus tard et on recommence pour ce qui manque encore
// (3 passes suffisaient dans la doc). Au plus 2 voitures par tick (look_budget_).
#include "sync.hpp"

#include <nonovi_client.h>

#include <algorithm>
#include <unordered_set>

namespace nonovi {

namespace {

constexpr double kRereadPeriod = 20.0; // s : relecture d'un véhicule à moi
constexpr int kReadsPerTick = 2;
constexpr size_t kMaxItems = 192;      // MAX_LOOK_ITEMS du protocole
constexpr double kCheckDelay = 1.5;    // s : avant de relire la copie (doc VISE)
constexpr int kMaxRounds = 4;          // passes avant abandon

} // namespace

void Sync::update_my_vehicle_looks()
{
    int reads = 0;
    for (auto& [ref, o] : owned_) {
        if (reads >= kReadsPerTick)
            break;
        if (!is_vehicle_kind(o.kind) || now_s_ - o.look_read_s < kRereadPeriod || !game_.exists(o.handle))
            continue;
        o.look_read_s = now_s_;
        ++reads;
        auto look = game_.vehicle_look(o.handle);
        if (look.size() > kMaxItems)
            look.resize(kMaxItems);
        if (look.empty() || look == o.look_sent)
            continue;
        o.look_sent = std::move(look);
        nv_set_look(client_, ref, o.look_sent.data(), static_cast<uint32_t>(o.look_sent.size()));
    }
}

void Sync::update_copy_vehicle_look(uint32_t net_id, Copy& c, const nv_remote_info& r)
{
    if (r.look_count == 0 || c.exploded)
        return;
    if (c.look_done && r.look_count == c.look_target.size() && now_s_ < c.look_next_s)
        return; // conforme : on ne relit la liste distante que de temps en temps
    if (look_budget_ <= 0 || now_s_ < c.look_next_s)
        return;

    std::vector<uint32_t> wanted(std::min<size_t>(r.look_count, kMaxItems));
    wanted.resize(nv_remote_look(client_, net_id, wanted.data(), static_cast<uint32_t>(wanted.size())));
    if (wanted.size() > kMaxItems)
        wanted.resize(kMaxItems);
    if (wanted != c.look_target) { // nouvel aspect : les passes repartent de zéro
        c.look_target = wanted;
        c.look_rounds = 0;
        c.look_done = false;
    }
    if (c.look_done) {
        c.look_next_s = now_s_ + kRereadPeriod;
        return;
    }
    --look_budget_;

    const auto current = game_.vehicle_look(c.handle);
    const std::unordered_set<uint32_t> want_set(wanted.begin(), wanted.end());
    const std::unordered_set<uint32_t> have_set(current.begin(), current.end());
    // Liste coupée au maximum : on ne sait pas ce qui manque, on ne retire rien.
    const bool complete = r.look_count < kMaxItems;
    int removed = 0, added = 0;
    if (complete)
        for (const uint32_t item : current)
            if (!want_set.count(item)) {
                game_.remove_look_item(c.handle, item);
                ++removed;
            }
    for (const uint32_t item : wanted)
        if (!have_set.count(item)) {
            game_.add_look_item(c.handle, item);
            ++added;
        }

    if (removed == 0 && added == 0) {
        c.look_done = true;
        c.look_next_s = now_s_ + kRereadPeriod;
        if (c.look_rounds > 0)
            ++looks_applied_;
        return;
    }
    if (++c.look_rounds >= kMaxRounds) {
        // Ces éléments ne prennent pas sur cette voiture : on garde le plus proche possible.
        c.look_done = true;
        c.look_next_s = now_s_ + kRereadPeriod;
        ++looks_applied_;
        if (!is_ambient_kind(c.kind))
            log("aspect du véhicule " + std::to_string(net_id) + " : " + std::to_string(added) +
                " éléments refusés par le jeu après " + std::to_string(kMaxRounds) + " passes");
        return;
    }
    c.look_next_s = now_s_ + kCheckDelay;
}

} // namespace nonovi
