// Onglet « Perso » du menu F2 : voir wardrobe.hpp pour ce qui est possible et
// ce qui ne l'est pas.
#include "wardrobe.hpp"

#include "sync.hpp"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <utility>

namespace nonovi {

namespace {

constexpr size_t kMaxItems = 64;       // MAX_OUTFIT_ITEMS du protocole
constexpr double kLoadTimeout = 6.0;   // s : chargement abandonné au-delà
constexpr size_t kUndoDepth = 5;       // tenues d'avant gardées
constexpr size_t kTriedPasserby = 12;  // passants déjà essayés, évités au suivant
constexpr float kPasserbyRange = 40.0f; // m

std::string to_line(const std::vector<uint64_t>& items)
{
    std::string s;
    char b[24];
    for (size_t i = 0; i < items.size(); ++i) {
        std::snprintf(b, sizeof b, "%s%llx", i ? "," : "", static_cast<unsigned long long>(items[i]));
        s += b;
    }
    return s;
}

std::vector<uint64_t> from_line(const std::string& s)
{
    std::vector<uint64_t> items;
    std::stringstream in(s);
    std::string part;
    while (std::getline(in, part, ',') && items.size() < kMaxItems) {
        try {
            const uint64_t v = std::stoull(part, nullptr, 16);
            if (v != 0)
                items.push_back(v);
        } catch (...) {
            return {}; // ligne abîmée : favori ignoré plutôt qu'une tenue incomplète
        }
    }
    return items;
}

} // namespace

Wardrobe::Wardrobe(Game& game, std::filesystem::path dir, Logger log)
    : game_(game), file_(std::move(dir) / "nonovi-perso.ini"), log_(std::move(log))
{
    std::ifstream f(file_);
    std::string line;
    while (std::getline(f, line)) {
        // « favori1=a1b2,c3d4,… »
        if (line.size() > 8 && line.compare(0, 6, "favori") == 0 && line[7] == '=') {
            const int n = line[6] - '1';
            if (n >= 0 && n < kFavorites)
                favorites_[n] = from_line(line.substr(8));
        }
    }
}

void Wardrobe::save_favorites() const
{
    std::ofstream f(file_, std::ios::trunc);
    f << "; Tenues favorites de l'onglet Perso (menu F2). Écrit par NonoVI.\n";
    for (int i = 0; i < kFavorites; ++i)
        f << "favori" << (i + 1) << '=' << to_line(favorites_[i]) << '\n';
}

void Wardrobe::set_status(const std::string& s)
{
    status_ = s;
    log_("perso : " + s);
}

PersoView Wardrobe::view() const
{
    PersoView v;
    v.status = status_;
    v.busy = coll_ != -1;
    v.undo = static_cast<int>(undo_.size());
    for (int i = 0; i < kFavorites; ++i)
        v.favorite[i] = !favorites_[i].empty();
    return v;
}

NativeHandle Wardrobe::pick_passerby(NativeHandle me)
{
    const Vec3 my_pos = game_.read(me).pos;
    std::vector<std::pair<float, NativeHandle>> found;
    for (const NativeHandle p : game_.nearby_peds(me)) {
        if (!p.valid() || p == me || !game_.exists(p) || game_.is_player_ped(p))
            continue;
        const float d = dist(my_pos, game_.read(p).pos);
        if (d <= kPasserbyRange)
            found.emplace_back(d, p);
    }
    std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (int pass = 0; pass < 2; ++pass) {
        for (const auto& [d, p] : found)
            if (std::find(tried_.begin(), tried_.end(), p) == tried_.end()) {
                tried_.push_back(p);
                if (tried_.size() > kTriedPasserby)
                    tried_.pop_front();
                return p;
            }
        tried_.clear(); // tous essayés : on repart du plus proche
    }
    return {};
}

void Wardrobe::request(const PersoRequest& r, Sync* sync)
{
    using K = PersoRequest::Kind;
    const NativeHandle me = game_.my_ped();
    if (r.kind == K::None || !me.valid())
        return;
    if (coll_ != -1 && r.kind != K::Clean) {
        status_ = "une tenue est déjà en train de se charger, patiente une seconde";
        return;
    }
    if (r.kind != K::Clean && !game_.can_share_outfits()) {
        set_status("ce VISE n'offre pas les natives de tenue");
        return;
    }
    switch (r.kind) {
    case K::Passerby: {
        const NativeHandle p = pick_passerby(me);
        if (!p.valid()) {
            set_status("aucun passant à moins de 40 m");
            return;
        }
        wear(game_.read_outfit(p, kMaxItems), "tenue d'un passant", true);
        return;
    }
    case K::Player: {
        if (!sync) {
            set_status("rejoins la partie pour copier la tenue d'un joueur");
            return;
        }
        auto items = sync->player_outfit(r.arg);
        if (items.empty()) {
            set_status("sa tenue n'est pas encore arrivée dans ton jeu");
            return;
        }
        wear(std::move(items), "même tenue que ton pote", true);
        return;
    }
    case K::Undo:
        if (undo_.empty()) {
            set_status("pas de tenue d'avant");
            return;
        }
        {
            auto items = std::move(undo_.back());
            undo_.pop_back();
            wear(std::move(items), "tenue d'avant", false);
        }
        return;
    case K::WearFavorite:
        if (r.arg < 0 || r.arg >= kFavorites || favorites_[r.arg].empty()) {
            set_status("ce favori est vide");
            return;
        }
        wear(favorites_[r.arg], "favori " + std::to_string(r.arg + 1), true);
        return;
    case K::SaveFavorite: {
        if (r.arg < 0 || r.arg >= kFavorites)
            return;
        auto items = game_.read_outfit(me, kMaxItems);
        if (items.empty()) {
            set_status("ta tenue n'a pas pu être lue");
            return;
        }
        favorites_[r.arg] = std::move(items);
        save_favorites();
        set_status("tenue enregistrée dans le favori " + std::to_string(r.arg + 1));
        return;
    }
    case K::Clean:
        game_.clean_ped(me);
        set_status("tout propre (boue, eau, sang et sueur effacés)");
        return;
    case K::None:
        return;
    }
}

void Wardrobe::wear(std::vector<uint64_t> items, const std::string& what, bool remember)
{
    const NativeHandle me = game_.my_ped();
    if (items.empty()) {
        set_status(what + " : tenue illisible");
        return;
    }
    if (items.size() > kMaxItems)
        items.resize(kMaxItems);
    auto before = game_.read_outfit(me, kMaxItems);
    if (!before.empty() && before == items) {
        set_status("tu portes déjà cette tenue");
        return;
    }
    int accepted = 0;
    const int32_t coll = game_.make_outfit(items, &accepted);
    // Tout ou rien, comme pour les copies (outfit.cpp) : une tenue incomplète
    // peut retirer le corps du personnage (doc VISE).
    if (coll == -1 || accepted < static_cast<int>(items.size())) {
        game_.release_outfit(coll);
        set_status(what + " : " + std::to_string(items.size() - static_cast<size_t>(std::max(accepted, 0))) +
                   " vêtements pas chargés dans ton jeu, rien n'a changé (réessaie près de quelqu'un qui les porte)");
        return;
    }
    if (!game_.load_outfit(coll)) {
        game_.release_outfit(coll);
        set_status(what + " : le jeu refuse de la charger, rien n'a changé");
        return;
    }
    coll_ = coll;
    req_ready_ = false;
    since_s_ = now_s_;
    what_ = what;
    before_ = std::move(before);
    remember_ = remember;
    status_ = what + " : chargement…";
}

void Wardrobe::finish(bool ok, const std::string& status)
{
    game_.release_outfit(coll_); // libérée seulement après l'habillage (doc VISE)
    coll_ = -1;
    req_ready_ = false;
    if (ok) {
        if (remember_ && !before_.empty()) {
            undo_.push_back(std::move(before_));
            if (undo_.size() > kUndoDepth)
                undo_.pop_front();
        }
        changed_ = true;
    }
    before_.clear();
    set_status(status);
}

void Wardrobe::tick(double now_s, Sync* sync)
{
    now_s_ = now_s;
    if (changed_ && sync) {
        sync->outfit_changed();
        changed_ = false;
    } else if (!sync) {
        changed_ = false; // en solo, rien à renvoyer ; Sync relira à la connexion
    }
    if (coll_ == -1)
        return;
    const NativeHandle me = game_.my_ped();
    if (!me.valid()) {
        finish(false, what_ + " : personnage introuvable, rien n'a changé");
        return;
    }
    if (!req_ready_) {
        if (const auto req = game_.outfit_request(coll_)) {
            req_ = *req;
            req_ready_ = true;
        }
    }
    if (req_ready_ && game_.outfit_loaded(req_)) {
        game_.apply_outfit(me, req_);
        finish(true, what_ + " : mise ! " + (sync ? "Ton pote la voit dans quelques secondes." : ""));
        return;
    }
    if (now_s_ - since_s_ > kLoadTimeout)
        finish(false, what_ + " : pas chargée à temps, rien n'a changé");
}

} // namespace nonovi
