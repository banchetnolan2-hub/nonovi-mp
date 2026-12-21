// Vêtements des personnages.
//
// Vu en jeu (20/12, Nolan) : les copies des joueurs apparaissaient avec la
// tenue par défaut de leur modèle, pas celle que le joueur porte. Le modèle
// seul ne dit rien des vêtements.
//
// Chez le propriétaire : toutes les kReadPeriod secondes, la tenue de mon
// personnage est copiée dans une collection du jeu, dont VISE lit les
// éléments (VISE::_GET_OUTFIT_COLLECTION_ITEM) ; la liste part avec l'état
// discret du personnage, seulement si elle a changé.
//
// Chez les autres : la copie reçoit la liste ; une collection est remplie
// avec (MISC::_INSERT_OUTFIT_COLLECTION_ITEM), VISE la fait charger
// (VISE::_LOAD_OUTFIT_COLLECTION), puis, une fois chargée
// (MISC::_HAS_OUTFIT_REQUEST_LOADED), le jeu la met sur la copie
// (INVENTORY::_APPLY_INVENTORY_ITEM_TO_PED). Recette et natives : doc VISE
// luau-cookbook, « Dressing a Ped From an Outfit Collection », essayée en jeu.
//
// Limite connue (même doc) : une collection ne prend que les vêtements que le
// jeu a chargés. Si un seul manque, la tenue n'est pas mise (voir plus bas) et
// le journal dit combien manquaient.
#include "sync.hpp"

#include <nonovi_client.h>

namespace nonovi {

namespace {

constexpr double kReadPeriod = 3.0;   // s : relecture de ma tenue
constexpr size_t kMaxItems = 64;      // MAX_OUTFIT_ITEMS du protocole
constexpr double kLoadTimeout = 5.0;  // s : chargement abandonné au-delà
constexpr double kRetryDelay = 10.0;  // s : avant un nouvel essai
constexpr int kMaxTries = 3;          // essais pour une même tenue

} // namespace

void Sync::update_my_outfit()
{
    if (my_ped_ref_ == 0 || !my_ped_.valid())
        return;
    if (outfit_ref_ != my_ped_ref_) { // personnage (re)partagé : sa tenue repart
        outfit_ref_ = my_ped_ref_;
        my_outfit_.clear();
        outfit_read_s_ = -100.0;
    }
    if (now_s_ - outfit_read_s_ < kReadPeriod)
        return;
    outfit_read_s_ = now_s_;
    if (!game_.can_share_outfits()) {
        if (!outfit_unavailable_logged_) {
            outfit_unavailable_logged_ = true;
            log("vêtements non partagés : ce VISE n'offre pas les natives de tenue");
        }
        return;
    }
    auto items = game_.read_outfit(my_ped_, kMaxItems);
    if (items.empty() || items == my_outfit_)
        return;
    const bool first = my_outfit_.empty();
    my_outfit_ = std::move(items);
    nv_set_outfit(client_, my_ped_ref_, my_outfit_.data(), static_cast<uint32_t>(my_outfit_.size()));
    log(std::string(first ? "ma tenue est partagée" : "ma tenue a changé : partagée à nouveau") + " (" +
        std::to_string(my_outfit_.size()) + " éléments)");
}

void Sync::outfit_changed()
{
    // Relue une demi-seconde plus tard : le temps que le jeu ait habillé le
    // personnage. La comparaison avec my_outfit_ évite un envoi inutile.
    outfit_read_s_ = now_s_ - kReadPeriod + 0.5;
}

std::vector<uint64_t> Sync::player_outfit(int32_t player_id) const
{
    for (const auto& [net_id, c] : copies_)
        if (c.kind == NV_KIND_PLAYER && c.owner == player_id && !c.outfit_applied.empty())
            return c.outfit_applied;
    return {};
}

void Sync::drop_outfit(Copy& c) const
{
    game_.release_outfit(c.outfit_coll);
    c.outfit_coll = -1;
    c.outfit_req_ready = false;
}

void Sync::update_copy_outfit(uint32_t net_id, Copy& c, const nv_remote_info& r)
{
    const std::string who = "joueur n°" + std::to_string(r.owner);
    // Passants de l'hôte : des dizaines, on ne note rien pour eux dans le journal.
    const auto log = [this, &c](const std::string& line) {
        if (c.kind == NV_KIND_PLAYER)
            this->log(line);
    };

    // Chargement en cours : on attend qu'il soit prêt, puis on habille.
    if (c.outfit_coll != -1) {
        if (!c.outfit_req_ready) {
            const auto req = game_.outfit_request(c.outfit_coll);
            if (req) {
                c.outfit_req = *req;
                c.outfit_req_ready = true;
            }
        }
        if (c.outfit_req_ready && game_.outfit_loaded(c.outfit_req)) {
            game_.apply_outfit(c.handle, c.outfit_req);
            drop_outfit(c); // libérée seulement après l'habillage (doc VISE)
            c.outfit_applied = c.outfit_loading;
            c.outfit_tries = 0;
            log("tenue du " + who + " mise sur sa copie");
            return;
        }
        if (now_s_ - c.outfit_since_s > kLoadTimeout) {
            drop_outfit(c);
            ++c.outfit_tries;
            c.outfit_next_s = now_s_ + kRetryDelay;
            log("tenue du " + who + " pas chargée à temps (essai " + std::to_string(c.outfit_tries) + ")");
        }
        return;
    }

    if (r.outfit_count == 0 || now_s_ < c.outfit_next_s || !game_.can_share_outfits())
        return;
    std::vector<uint64_t> wanted(std::min<size_t>(r.outfit_count, kMaxItems));
    wanted.resize(nv_remote_outfit(client_, net_id, wanted.data(), static_cast<uint32_t>(wanted.size())));
    if (wanted.size() > kMaxItems)
        wanted.resize(kMaxItems);
    if (wanted.empty() || wanted == c.outfit_applied)
        return;
    if (wanted != c.outfit_loading) {
        c.outfit_loading = wanted; // nouvelle tenue : les essais repartent de zéro
        c.outfit_tries = 0;
    }
    if (c.outfit_tries >= kMaxTries)
        return; // abandon pour cette tenue ; une nouvelle tenue relance

    int accepted = 0;
    const int32_t coll = game_.make_outfit(wanted, &accepted);
    // Tout ou rien : la doc VISE a vu une tenue incomplète (sans les éléments
    // du corps) remplacer toute la tenue par « un t-shirt et un short sans
    // corps ». Mieux vaut garder la tenue par défaut qu'un personnage sans corps.
    if (coll == -1 || accepted < static_cast<int>(wanted.size())) {
        game_.release_outfit(coll);
        ++c.outfit_tries;
        c.outfit_next_s = now_s_ + kRetryDelay;
        log("tenue du " + who + " : " + std::to_string(accepted) + " vêtements sur " +
            std::to_string(wanted.size()) + " chargés dans mon jeu, tenue non mise (essai " +
            std::to_string(c.outfit_tries) + ")");
        return;
    }
    if (!game_.load_outfit(coll)) {
        game_.release_outfit(coll);
        ++c.outfit_tries;
        c.outfit_next_s = now_s_ + kRetryDelay;
        log("tenue du " + who + " : le jeu refuse de la charger (essai " + std::to_string(c.outfit_tries) + ")");
        return;
    }
    c.outfit_coll = coll;
    c.outfit_req_ready = false;
    c.outfit_since_s = now_s_;
}

} // namespace nonovi
