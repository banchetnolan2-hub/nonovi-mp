// nonovi-client : plugin VISE qui relie le jeu au serveur de session NonoVI.
//
// Rôle de chaque partie :
//   - client réseau (Rust, nonovi_client.h) : protocole, horloge,
//     interpolation, correction ; testé hors du jeu ;
//   - Sync (sync.cpp) : lit mes entités dans le jeu, crée et pilote les copies
//     des entités des autres ;
//   - ce fichier : chargement par VISE, configuration (nonovi.ini), journal
//     (nonovi-client.log + vise.log), affichage de diagnostic (touche F7) et
//     menu (touche F2 : aller vers un joueur, atterrir chez l'hôte).
//
// Les natives ne sont appelées que depuis le tick de script ; l'affichage,
// dessiné par un autre thread, lit une copie protégée par un verrou.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "game.hpp"
#include "sync.hpp"
#include "wardrobe.hpp"

#include <vise.hpp>

#include <nonovi_client.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace {

constexpr uint32_t kHudKey = VK_F7;

struct Config {
    std::string server = "127.0.0.1:7878";
    std::string name = "Joueur";
    std::string password;
    bool hud = true;
    bool nametags = true;       // pseudos au-dessus des têtes des autres joueurs
    bool share_waypoint = true; // point GPS partagé avec les autres joueurs
    bool land_on_host = true;   // invité : placé à côté de l'hôte en arrivant
    bool puppet_driving = true; // volant tourné et consigne pour les conducteurs des copies
    bool replay_shots = true;   // tirs des autres montrés sur leur copie
    bool return_after_death = true; // après la mort : ramené près des autres
    bool ask_on_start = true;   // au lancement : demander avant de rejoindre la partie
    // Créations de véhicules signalées par VISE utilisées pour partager le
    // trafic. Ces événements n'arrivaient jamais avant le script
    // nonovi-pnj.luau (VISE n'installe ses crochets qu'avec un filtre) :
    // désactivé par défaut pour que la mesure ne change pas le partage.
    bool share_spawn_events = false;
    uint32_t menu_key = VK_F2;  // « menu_key = F2 » (F1 à F12)
};

// Une ligne du menu F2.
struct MenuRow {
    enum class Kind { GoTo, LandToggle, HudToggle, TagsToggle, Connect, Leave, Perso, Info, Close } kind;
    std::string label;
    int32_t player = -1;
    bool enabled = true;
    std::string detail; // à droite (distance)
    std::string badge;  // pastille (« HÔTE »)
    int toggle = -1;    // interrupteur : -1 aucun, 0 non, 1 oui
    nonovi::PersoRequest::Kind perso = nonovi::PersoRequest::Kind::None; // onglet Perso (arg : player)

    MenuRow(Kind k, std::string text, int32_t p = -1, bool on = true)
        : kind(k), label(std::move(text)), player(p), enabled(on)
    {
    }
};

struct State {
    vise::Host host{nullptr};
    vise_handle_t tick_handle{};
    vise_handle_t hud_handle{};
    vise_handle_t key_handle{};
    vise_handle_t spawn_event_handle{};
    vise_handle_t ped_event_handle{};   // « vise:ped_spawn » (audit)
    vise_handle_t probe_event_handle{}; // « nonovi:pnj_stats » (script nonovi-pnj.luau)
    std::filesystem::path dir;
    Config cfg;
    nv_client* client = nullptr;
    std::unique_ptr<nonovi::Game> game;
    std::unique_ptr<nonovi::Sync> sync;
    std::unique_ptr<nonovi::Wardrobe> wardrobe; // onglet Perso (marche aussi en solo)
    double clock_s = 0;                         // temps du tick, pour l'onglet Perso
    bool started = false;

    std::atomic<bool> hud_visible{true};
    // Menu F2 : touches lues sur le thread de la fenêtre, actions faites dans le tick.
    std::atomic<bool> menu_open{false};
    std::atomic<int> menu_sel{0};
    std::atomic<int> menu_tab{0};          // onglet : joueurs, diagnostic, réglages
    std::atomic<bool> tags_visible{true};  // pseudos au-dessus des têtes
    std::atomic<int32_t> pending_go_to{-1};
    std::atomic<int> pending_land{-1}; // -1 : rien, 0 ou 1 : nouveau choix
    // Question au lancement « rejoindre la partie ? » (ask_on_start) :
    // asking = affichée ; choice = -1 en attente, 0 jouer seul, 1 rejoindre.
    std::atomic<bool> asking{false};
    std::atomic<int> choice{-1};
    std::atomic<bool> pending_leave{false}; // « Quitter la partie » demandé (menu F2)
    std::atomic<bool> solo{false};       // a choisi de jouer seul (le menu F2 propose de rejoindre)
    std::atomic<bool> screen_ready{false}; // écran du jeu visible (lu par le tick)
    std::mutex hud_mutex;
    nonovi::HudSnapshot hud;
    nonovi::PersoView perso;        // onglet Perso, sous hud_mutex
    nonovi::PersoRequest perso_req; // demande du menu, faite au prochain tick (sous hud_mutex)
};

State g;

// ---- journal ---------------------------------------------------------------

std::string timestamp()
{
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char buf[32];
    std::snprintf(buf, sizeof buf, "%02u:%02u:%02u.%03u", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    return buf;
}

void log_line(const std::string& line)
{
    {
        std::ofstream f(g.dir / "nonovi-client.log", std::ios::app);
        f << '[' << timestamp() << "] " << line << '\n';
    }
    if (g.host)
        g.host.log(VISE_LOG_INFO, "nonovi: " + line);
}

// ---- configuration -----------------------------------------------------------

std::filesystem::path module_dir()
{
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&module_dir), &self);
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(self, path, MAX_PATH);
    return std::filesystem::path(path).parent_path();
}

std::string trim(const std::string& s)
{
    const auto b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos)
        return {};
    const auto e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

// Fichier « clé = valeur », lignes commençant par # ou ; ignorées.
Config read_config()
{
    Config cfg;
    std::ifstream f(g.dir / "nonovi.ini");
    if (!f) {
        log_line("nonovi.ini absent : serveur " + cfg.server + " par défaut");
        return cfg;
    }
    std::string line;
    while (std::getline(f, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#' || line[0] == ';' || line[0] == '[')
            continue;
        const auto eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        const std::string key = trim(line.substr(0, eq));
        const std::string value = trim(line.substr(eq + 1));
        if (key == "server")
            cfg.server = value;
        else if (key == "name")
            cfg.name = value;
        else if (key == "password")
            cfg.password = value;
        else if (key == "hud")
            cfg.hud = value != "0";
        else if (key == "nametags")
            cfg.nametags = value != "0";
        else if (key == "share_waypoint")
            cfg.share_waypoint = value != "0";
        else if (key == "land_on_host")
            cfg.land_on_host = value != "0";
        else if (key == "ask_on_start")
            cfg.ask_on_start = value != "0";
        else if (key == "share_spawn_events")
            cfg.share_spawn_events = value == "1";
        else if (key == "replay_shots")
            cfg.replay_shots = value != "0";
        else if (key == "puppet_driving")
            cfg.puppet_driving = value != "0";
        else if (key == "return_after_death")
            cfg.return_after_death = value != "0";
        else if (key == "menu_key") {
            // F1 à F12 ; toute autre valeur garde F2.
            if ((value.size() == 2 || value.size() == 3) && (value[0] == 'F' || value[0] == 'f')) {
                const int n = std::atoi(value.c_str() + 1);
                if (n >= 1 && n <= 12)
                    cfg.menu_key = VK_F1 + static_cast<uint32_t>(n - 1);
            }
        }
    }
    return cfg;
}

// ---- tick de script ----------------------------------------------------------

void connect()
{
    g.solo = false;
    g.client = nv_connect(g.cfg.server.c_str(), g.cfg.name.c_str(), g.cfg.password.c_str());
    if (!g.client) {
        log_line("adresse de serveur invalide dans nonovi.ini : « " + g.cfg.server + " »");
        return;
    }
    log_line("connexion à " + g.cfg.server + " sous le nom « " + g.cfg.name + " »");
    g.sync = std::make_unique<nonovi::Sync>(*g.game, g.client, log_line);
    g.sync->set_land_on_host(g.cfg.land_on_host);
    g.sync->set_replay_shots(g.cfg.replay_shots);
    g.sync->set_puppet_driving(g.cfg.puppet_driving);
    g.sync->set_return_after_death(g.cfg.return_after_death);
    g.sync->set_share_waypoint(g.cfg.share_waypoint);
    g.sync->set_emitter([](std::string_view name, std::string_view json) {
        const auto* api = g.host.get();
        if (api && api->emit_event)
            (void)api->emit_event(api->ctx, vise::view(name), vise::view(json), 0u);
    });
}

void start()
{
    g.started = true;
    g.game = std::make_unique<nonovi::Game>(g.host);
    g.wardrobe = std::make_unique<nonovi::Wardrobe>(*g.game, g.dir, log_line);
    if (!g.game->can_create_vehicles() || !g.game->can_create_peds())
        log_line("attention : VISE::_CREATE_VEHICLE ou _CREATE_PED indisponible, les copies ne pourront pas être créées");
    if (g.cfg.ask_on_start) {
        g.choice = -1;
        g.asking = true; // affichée dès que l'écran du jeu est visible
        log_line("question au lancement : rejoindre la partie ? (Entrée : oui, Retour arrière : jouer seul)");
    } else {
        connect();
    }
}

// Réponse à la question du lancement, ou « Rejoindre la partie » du menu F2.
void handle_choice()
{
    const int c = g.choice.exchange(-1);
    if (c < 0 || g.client)
        return;
    g.asking = false;
    if (c == 1) {
        log_line("choix du joueur : rejoindre la partie");
        connect();
    } else {
        g.solo = true;
        log_line("choix du joueur : jouer seul (F2 pour rejoindre la partie plus tard)");
    }
}

// Création d'un véhicule par le jeu, signalée par VISE (thread du tick).
void VISE_CALL on_vehicle_spawn(void*, vise_str_view_t, vise_str_view_t payload)
{
    try {
        if (g.sync) {
            g.sync->on_spawn_event_audit(vise::view(payload), true);
            if (g.cfg.share_spawn_events)
                g.sync->on_vehicle_spawn_event(vise::view(payload));
        }
    } catch (...) {
    }
}

// Création d'un personnage par le jeu, signalée par VISE (audit).
void VISE_CALL on_ped_spawn(void*, vise_str_view_t, vise_str_view_t payload)
{
    try {
        if (g.sync)
            g.sync->on_spawn_event_audit(vise::view(payload), false);
    } catch (...) {
    }
}

// Compteurs du filtre de création, envoyés par le script nonovi-pnj.luau.
void VISE_CALL on_spawn_probe(void*, vise_str_view_t, vise_str_view_t payload)
{
    try {
        if (g.sync)
            g.sync->on_spawn_probe(vise::view(payload));
    } catch (...) {
    }
}

void VISE_CALL on_tick(void*, double dt)
{
    try {
        if (!g.started) {
            if (!g.host.has_natives())
                return; // le jeu n'est pas encore prêt
            start();
        }
        if (g.asking.load() && g.game)
            g.screen_ready = g.game->screen_visible();
        handle_choice();
        if (g.pending_leave.exchange(false) && g.sync) {
            g.sync->leave();
            g.sync.reset();
            nv_destroy(g.client); // annonce le départ au serveur
            g.client = nullptr;
            g.solo = true;
            {
                std::lock_guard lock(g.hud_mutex);
                g.hud = nonovi::HudSnapshot{};
            }
            log_line("partie quittée : F2 pour la rejoindre de nouveau");
        }
        g.clock_s += dt;
        if (g.wardrobe) { // onglet Perso : en partie comme en solo
            nonovi::PersoRequest req;
            {
                std::lock_guard lock(g.hud_mutex);
                req = std::exchange(g.perso_req, nonovi::PersoRequest{});
            }
            g.wardrobe->request(req, g.sync.get());
            g.wardrobe->tick(g.clock_s, g.sync.get());
            auto view = g.wardrobe->view();
            std::lock_guard lock(g.hud_mutex);
            g.perso = std::move(view);
        }
        if (!g.sync)
            return;
        if (const int land = g.pending_land.exchange(-1); land >= 0) {
            g.sync->set_land_on_host(land == 1);
            log_line(land == 1 ? "menu : atterrir chez l'hôte en arrivant activé"
                               : "menu : atterrir chez l'hôte en arrivant désactivé");
        }
        if (const int32_t to = g.pending_go_to.exchange(-1); to >= 0)
            g.sync->go_to_player(to);
        g.sync->set_nametags(g.tags_visible.load());
        g.sync->tick(dt);
        auto snap = g.sync->snapshot();
        std::lock_guard lock(g.hud_mutex);
        g.hud = std::move(snap);
    } catch (const std::exception& e) {
        log_line(std::string("erreur interne : ") + e.what());
    } catch (...) {
        log_line("erreur interne inconnue");
    }
}

// ---- affichage : thème commun ----------------------------------------------------------
//
// Tout ce qui est dessiné (cadre F7, menu F2, question du lancement, annonces,
// pseudos) passe par Ui : mêmes couleurs, mêmes coins arrondis, mêmes tailles
// de texte. Texte en pixels et en gras quand VISE le permet (ABI 1.8), dégradés
// quand il les a (ABI 1.10) ; sinon on retombe sur le texte et les rectangles
// simples, sans rien perdre.

struct Color {
    float r, g, b, a;
    [[nodiscard]] Color alpha(float k) const { return {r, g, b, a * k}; }
};

namespace theme {
constexpr Color kPanel{0.055f, 0.06f, 0.09f, 0.93f};
constexpr Color kPanelSoft{0.10f, 0.11f, 0.16f, 0.95f};
constexpr Color kLine{1.0f, 1.0f, 1.0f, 0.08f};
constexpr Color kText{0.95f, 0.95f, 0.97f, 1.0f};
constexpr Color kMuted{0.62f, 0.64f, 0.72f, 1.0f};
constexpr Color kPink{1.0f, 0.31f, 0.60f, 1.0f};   // accent (coucher de soleil)
constexpr Color kOrange{1.0f, 0.58f, 0.26f, 1.0f};
constexpr Color kViolet{0.47f, 0.36f, 1.0f, 1.0f};
constexpr Color kGood{0.33f, 0.88f, 0.56f, 1.0f};
constexpr Color kWarn{1.0f, 0.75f, 0.28f, 1.0f};
constexpr Color kBad{1.0f, 0.38f, 0.38f, 1.0f};
constexpr float kRound = 10.0f;
} // namespace theme

class Ui {
public:
    explicit Ui(const vise_draw_api_v1* d) : d_(d)
    {
        px_ = d->size >= offsetof(vise_draw_api_v1, measure_text_px) + sizeof(void*) && d->draw_text_px &&
              d->measure_text_px;
        gradient_ = d->size >= offsetof(vise_draw_api_v1, draw_rect_gradient) + sizeof(void*) &&
                    d->draw_rect_gradient;
    }
    [[nodiscard]] float w() const { return d_->viewport_width; }
    [[nodiscard]] float h() const { return d_->viewport_height; }

    void rect(float x, float y, float rw, float rh, Color c, float round = theme::kRound) const
    {
        d_->draw_rect(d_->ctx, x, y, rw, rh, c.r, c.g, c.b, c.a, round);
    }
    void outline(float x, float y, float rw, float rh, Color c, float round = theme::kRound, float t = 1.5f) const
    {
        d_->draw_rect_outline(d_->ctx, x, y, rw, rh, c.r, c.g, c.b, c.a, round, t);
    }
    // Dégradé gauche -> droite (sans coins arrondis : le dégradé n'en a pas).
    void hgrad(float x, float y, float rw, float rh, Color a, Color b) const
    {
        if (gradient_)
            d_->draw_rect_gradient(d_->ctx, x, y, rw, rh, a.r, a.g, a.b, a.a, b.r, b.g, b.b, b.a,
                                   VISE_GRADIENT_HORIZONTAL);
        else
            rect(x, y, rw, rh, a, 0);
    }
    void line(float x1, float y1, float x2, float y2, Color c, float t = 1.0f) const
    {
        d_->draw_line(d_->ctx, x1, y1, x2, y2, c.r, c.g, c.b, c.a, t);
    }
    // size en pixels ; weight 0 normal, 1 demi-gras, 2 gras.
    void text(float x, float y, const std::string& s, float size, Color c, int32_t align = VISE_TEXT_ALIGN_LEFT,
              int32_t weight = VISE_TEXT_WEIGHT_REGULAR) const
    {
        if (px_)
            d_->draw_text_px(d_->ctx, x, y, vise::view(s), size, weight, c.r, c.g, c.b, c.a, align);
        else
            d_->draw_text(d_->ctx, x, y, vise::view(s), size / 16.0f, c.r, c.g, c.b, c.a, align);
    }
    // Texte avec une ombre douce : lisible sur n'importe quel décor.
    void text_shadow(float x, float y, const std::string& s, float size, Color c,
                     int32_t align = VISE_TEXT_ALIGN_LEFT, int32_t weight = VISE_TEXT_WEIGHT_REGULAR) const
    {
        text(x + 1.5f, y + 1.5f, s, size, Color{0, 0, 0, 0.75f * c.a}, align, weight);
        text(x, y, s, size, c, align, weight);
    }
    [[nodiscard]] float measure(const std::string& s, float size, int32_t weight = VISE_TEXT_WEIGHT_REGULAR) const
    {
        float tw = 0, th = 0;
        if (px_)
            d_->measure_text_px(d_->ctx, vise::view(s), size, weight, &tw, &th);
        else
            d_->measure_text(d_->ctx, vise::view(s), size / 16.0f, &tw, &th);
        return tw > 0 ? tw : 0.55f * size * static_cast<float>(s.size());
    }
    // Pastille : texte sur fond arrondi.
    float pill(float x, float y, const std::string& s, float size, Color bg, Color fg) const
    {
        const float pw = measure(s, size, VISE_TEXT_WEIGHT_SEMIBOLD) + size;
        rect(x, y, pw, size * 1.45f, bg, size * 0.72f);
        text(x + size * 0.5f, y + size * 0.18f, s, size, fg, VISE_TEXT_ALIGN_LEFT, VISE_TEXT_WEIGHT_SEMIBOLD);
        return pw;
    }
    // Barre « en-tête » du thème : dégradé rose -> violet, filet orange dessous.
    void header(float x, float y, float rw, float rh) const
    {
        rect(x, y, rw, rh, theme::kPink.alpha(0.95f), theme::kRound);
        hgrad(x + theme::kRound, y, rw - 2 * theme::kRound, rh, theme::kPink, theme::kViolet);
        rect(x + rw - theme::kRound * 2, y, theme::kRound * 2, rh, theme::kViolet, theme::kRound);
        rect(x, y + rh - 3, rw, 3, theme::kOrange, 0);
    }

private:
    const vise_draw_api_v1* d_;
    bool px_ = false;
    bool gradient_ = false;
};

Color quality(float v, float good, float ok) { return v <= good ? theme::kGood : v <= ok ? theme::kWarn : theme::kBad; }

std::string fmt(const char* f, double v)
{
    char b[64];
    std::snprintf(b, sizeof b, f, v);
    return b;
}

// ---- menu F2 ---------------------------------------------------------------------

enum Tab : int { kTabPlayers = 0, kTabPerso = 1, kTabDiag = 2, kTabSettings = 3, kTabCount = 4 };
const char* const kTabNames[kTabCount] = {"Joueurs", "Perso", "Diagnostic", "Réglages"};

// Onglet Perso : changer de tenue ; l'autre joueur voit le résultat.
void perso_rows(std::vector<MenuRow>& rows, const nonovi::HudSnapshot& s, const nonovi::PersoView& p, bool solo)
{
    using K = nonovi::PersoRequest::Kind;
    const auto add = [&rows](K k, std::string label, int32_t arg = -1, bool on = true) -> MenuRow& {
        MenuRow r{MenuRow::Kind::Perso, std::move(label), arg, on};
        r.perso = k;
        rows.push_back(std::move(r));
        return rows.back();
    };
    // Toujours une ligne d'état en tête, pour que les lignes ne bougent pas.
    rows.push_back({MenuRow::Kind::Info,
                    p.status.empty() ? std::string("Change de tenue : ") + (solo ? "rejoins la partie pour la montrer"
                                                                                  : "les autres la voient aussi")
                                     : p.status,
                    -1, false});
    add(K::Passerby, "Essayer la tenue d'un passant").detail = "le plus proche, puis le suivant";
    if (!solo)
        for (const auto& pl : s.players)
            if (!pl.me)
                add(K::Player, "Mettre la même tenue que " + pl.name, pl.id);
    auto& undo = add(K::Undo, "Revenir à la tenue d'avant", -1, p.undo > 0);
    undo.detail = p.undo > 0 ? fmt("%.0f en mémoire", static_cast<double>(p.undo)) : "aucune";
    for (int i = 0; i < nonovi::Wardrobe::kFavorites; ++i) {
        char b[64];
        std::snprintf(b, sizeof b, "Mettre mon favori %d", i + 1);
        add(K::WearFavorite, b, i, p.favorite[i]).detail = p.favorite[i] ? "" : "vide";
        std::snprintf(b, sizeof b, "Enregistrer ma tenue dans le favori %d", i + 1);
        add(K::SaveFavorite, b, i);
    }
    add(K::Clean, "Me nettoyer (boue, eau, sang)");
}

std::vector<MenuRow> menu_rows(const nonovi::HudSnapshot& s, const nonovi::PersoView& perso, int tab)
{
    std::vector<MenuRow> rows;
    char buf[160];
    const bool solo = g.solo.load() || !g.client;
    if (tab == kTabPlayers) {
        if (solo) {
            rows.push_back({MenuRow::Kind::Connect, "Rejoindre la partie"});
        } else {
            for (const auto& p : s.players) {
                if (p.me)
                    continue;
                if (p.located)
                    std::snprintf(buf, sizeof buf, "Aller vers %s", p.name.c_str());
                else
                    std::snprintf(buf, sizeof buf, "Aller vers %s (position pas encore reçue)", p.name.c_str());
                MenuRow r{MenuRow::Kind::GoTo, buf, p.id, p.located};
                r.detail = p.located ? fmt("%.0f m", p.dist_m) : "";
                r.badge = p.host ? "HÔTE" : "";
                rows.push_back(std::move(r));
            }
            if (rows.empty())
                rows.push_back({MenuRow::Kind::GoTo, "Personne d'autre dans la partie pour l'instant", -1, false});
            rows.push_back({MenuRow::Kind::Leave, "Quitter la partie (jouer seul)"});
        }
    } else if (tab == kTabPerso) {
        perso_rows(rows, s, perso, solo);
    } else if (tab == kTabSettings) {
        MenuRow land{MenuRow::Kind::LandToggle, "Atterrir à côté de l'hôte en arrivant"};
        land.toggle = s.land_on_host ? 1 : 0;
        rows.push_back(land);
        MenuRow tags{MenuRow::Kind::TagsToggle, "Pseudos au-dessus des têtes"};
        tags.toggle = g.tags_visible.load() ? 1 : 0;
        rows.push_back(tags);
        MenuRow hud{MenuRow::Kind::HudToggle, "Cadre NonoVI en haut à droite (F7)"};
        hud.toggle = g.hud_visible.load() ? 1 : 0;
        rows.push_back(hud);
    }
    rows.push_back({MenuRow::Kind::Close, "Fermer le menu"});
    return rows;
}

// Carte de mesure de la page diagnostic : titre, grande valeur colorée, détail.
void metric(const Ui& ui, float x, float y, float cw, const std::string& title, const std::string& value,
            const std::string& sub, Color c)
{
    ui.rect(x, y, cw, 92, theme::kPanelSoft, 10);
    ui.rect(x, y + 12, 4, 68, c, 2);
    ui.text(x + 16, y + 10, title, 15, theme::kMuted, VISE_TEXT_ALIGN_LEFT, VISE_TEXT_WEIGHT_SEMIBOLD);
    ui.text(x + 16, y + 32, value, 30, c, VISE_TEXT_ALIGN_LEFT, VISE_TEXT_WEIGHT_BOLD);
    ui.text(x + 16, y + 68, sub, 13, theme::kMuted);
}

float draw_diag_page(const Ui& ui, const nonovi::HudSnapshot& s, float x, float y, float pw)
{
    const auto& st = s.status;
    if (!st.connected) {
        ui.text(x, y, g.solo.load() ? "Tu joues seul : rejoins la partie (onglet Joueurs) pour voir les mesures."
                                    : "Pas encore connecté au serveur " + g.cfg.server + ".",
                17, theme::kWarn);
        return y + 34;
    }
    const float gap = 12;
    const float cw = (pw - 3 * gap) / 4;
    metric(ui, x, y, cw, "PING", fmt("%.0f ms", st.rtt_ms), "aller-retour au serveur", quality(st.rtt_ms, 80, 150));
    metric(ui, x + (cw + gap), y, cw, "RETARD", fmt("%.0f ms", st.delay_ms), fmt("gigue %.0f ms", st.jitter_ms),
           quality(st.delay_ms, 150, 260));
    metric(ui, x + 2 * (cw + gap), y, cw, "PERTES", fmt("%.1f %%", st.loss_pct), "paquets perdus (2 s)",
           quality(st.loss_pct, 2, 8));
    metric(ui, x + 3 * (cw + gap), y, cw, "RÉCEPTION", fmt("%.0f /s", st.recv_hz), "paquets reçus",
           st.recv_hz >= 20 ? theme::kGood : st.recv_hz >= 10 ? theme::kWarn : theme::kBad);
    y += 92 + 16;

    // Détails sur deux colonnes.
    const auto row = [&](float cx, float cy, const std::string& k, const std::string& v, Color c) {
        ui.text(cx, cy, k, 15, theme::kMuted);
        ui.text(cx + pw * 0.5f - 24, cy, v, 15, c, VISE_TEXT_ALIGN_RIGHT, VISE_TEXT_WEIGHT_SEMIBOLD);
    };
    const float c1 = x, c2 = x + pw * 0.5f + 12;
    char b[96];
    const char* role = s.role == 1 ? "hôte (mon monde)" : s.role == 2 ? "invité (monde de l'hôte)" : "inconnu";
    row(c1, y, "Rôle", role, theme::kText);
    std::snprintf(b, sizeof b, "%u à moi, %u des autres", st.owned, st.remotes);
    row(c2, y, "Entités", b, theme::kText);
    y += 24;
    std::snprintf(b, sizeof b, "%d en jeu, %d en création", s.copies_live, s.copies_pending);
    row(c1, y, "Copies", b, s.copies_failed > 0 ? theme::kWarn : theme::kText);
    row(c2, y, "Trafic partagé", std::to_string(s.traffic) + " voitures", theme::kText);
    y += 24;
    row(c1, y, "Écart max", fmt("%.2f m", st.max_error_m), quality(st.max_error_m, 1.0f, 4.0f));
    std::snprintf(b, sizeof b, "%u recalages, %u figées", st.snaps, st.stale);
    row(c2, y, "Corrections", b, (st.snaps > 0 || st.stale > 0) ? theme::kWarn : theme::kGood);
    y += 24;
    std::snprintf(b, sizeof b, "%d gestes, %d coups, %d tirs", s.acts_replayed, s.punches_replayed, s.shots_replayed);
    row(c1, y, "Rejoués", b, theme::kText);
    row(c2, y, "Erreurs", fmt("%.0f", static_cast<double>(st.io_errors + st.internal_errors)),
        (st.io_errors + st.internal_errors) > 0 ? theme::kBad : theme::kGood);
    y += 24;
    // Audit (audit.cpp) : ce que le jeu montre et que les autres ne voient pas.
    if (s.has_audit) {
        const auto& a = s.audit;
        std::snprintf(b, sizeof b, "%u voitures, %u passants", a.private_vehicles, a.private_peds);
        row(c1, y, "Seulement chez moi", b, (a.private_vehicles + a.private_peds) > 0 ? theme::kWarn : theme::kGood);
        std::snprintf(b, sizeof b, "%u sur %u, %u refusées", a.copies_missing, a.copies_expected, a.create_failed);
        row(c2, y, "Copies manquantes", b, (a.copies_missing + a.create_failed) > 0 ? theme::kWarn : theme::kGood);
        y += 24;
        static const char* const kModes[] = {"absent", "observe", "bloque passants", "bloque tout"};
        std::snprintf(b, sizeof b, "%s, %u passants bloqués", kModes[a.spawn_mode < 4 ? a.spawn_mode : 0], a.ped_blocked);
        row(c1, y, "Filtre VISE", b, a.spawn_mode == 0 ? theme::kMuted : theme::kText);
        std::snprintf(b, sizeof b, "%.1f m voitures, %.1f m persos", a.vehicle_error_p95_m, a.ped_error_p95_m);
        row(c2, y, "Écart (95 %)", b, quality(std::max(a.vehicle_error_p95_m, a.ped_error_p95_m), 1.0f, 4.0f));
    } else {
        row(c1, y, "Audit", "en attente (2 s)", theme::kMuted);
        y += 24;
    }
    y += 30;
    ui.line(x, y, x + pw, y, theme::kLine);
    y += 10;
    ui.text(x, y, "Derniers événements", 14, theme::kMuted, VISE_TEXT_ALIGN_LEFT, VISE_TEXT_WEIGHT_SEMIBOLD);
    y += 22;
    const size_t from = s.recent.size() > 4 ? s.recent.size() - 4 : 0;
    for (size_t i = from; i < s.recent.size(); ++i) {
        std::string t = s.recent[i];
        if (t.size() > 96)
            t = t.substr(0, 93) + "...";
        ui.text(x, y, t, 14, theme::kText.alpha(0.85f));
        y += 20;
    }
    return y + 6;
}

void draw_menu(const Ui& ui, const nonovi::HudSnapshot& s, const nonovi::PersoView& perso)
{
    const int tab = std::clamp(g.menu_tab.load(), 0, kTabCount - 1);
    const auto rows = menu_rows(s, perso, tab);
    const int sel = std::clamp(g.menu_sel.load(), 0, static_cast<int>(rows.size()) - 1);
    const float pw = std::min(760.0f, ui.w() - 40);
    const float x = (ui.w() - pw) * 0.5f;
    const float top = std::max(20.0f, ui.h() * 0.14f);
    const float pad = 24;

    // Hauteur du contenu, pour dessiner le fond d'abord.
    const float row_h = 44;
    float content = tab == kTabDiag ? 378.0f : 0.0f;
    content += row_h * static_cast<float>(rows.size()) + 8;
    const float head_h = 74, tabs_h = 48, foot_h = 40;
    const float ph = head_h + tabs_h + content + foot_h + 12;
    ui.rect(x + 6, top + 8, pw, ph, Color{0, 0, 0, 0.35f}, theme::kRound + 4); // ombre
    ui.rect(x, top, pw, ph, theme::kPanel, theme::kRound + 4);
    ui.header(x, top, pw, head_h);
    ui.text_shadow(x + pad, top + 12, "NonoVI", 30, theme::kText, VISE_TEXT_ALIGN_LEFT, VISE_TEXT_WEIGHT_BOLD);

    // Sous-titre : état de la connexion.
    const auto& st = s.status;
    std::string sub;
    Color dot = theme::kMuted;
    if (g.solo.load() || !g.client) {
        sub = "Tu joues seul";
    } else if (!st.connected) {
        sub = "Connexion à " + g.cfg.server + "...";
        dot = theme::kWarn;
    } else {
        sub = (s.role == 1 ? "Tu es l'hôte" : s.role == 2 ? "Dans le monde de l'hôte" : "Connecté") +
              std::string("  ·  ") + std::to_string(s.players.size()) + " joueur(s)  ·  ping " +
              fmt("%.0f", st.rtt_ms) + " ms";
        dot = quality(st.rtt_ms, 80, 150);
    }
    ui.rect(x + pad, top + 52, 10, 10, dot, 5);
    ui.text(x + pad + 18, top + 47, sub, 15, theme::kText.alpha(0.92f), VISE_TEXT_ALIGN_LEFT,
            VISE_TEXT_WEIGHT_SEMIBOLD);
    if (!s.travel.empty())
        ui.text(x + pw - pad, top + 47, s.travel, 14, theme::kText, VISE_TEXT_ALIGN_RIGHT);

    // Onglets.
    float y = top + head_h + 10;
    float tx = x + pad;
    for (int t = 0; t < kTabCount; ++t) {
        const bool on = t == tab;
        const float tw = ui.measure(kTabNames[t], 16, VISE_TEXT_WEIGHT_SEMIBOLD) + 32;
        ui.rect(tx, y, tw, 32, on ? theme::kPink.alpha(0.22f) : theme::kPanelSoft, 16);
        if (on)
            ui.outline(tx, y, tw, 32, theme::kPink, 16, 1.5f);
        ui.text(tx + tw * 0.5f, y + 7, kTabNames[t], 16, on ? theme::kText : theme::kMuted, VISE_TEXT_ALIGN_CENTER,
                VISE_TEXT_WEIGHT_SEMIBOLD);
        tx += tw + 10;
    }
    y += tabs_h;

    if (tab == kTabDiag)
        y = std::max(y + 378.0f, draw_diag_page(ui, s, x + pad, y, pw - 2 * pad));

    // Lignes du menu.
    for (size_t i = 0; i < rows.size(); ++i) {
        const auto& r = rows[i];
        const bool on = static_cast<int>(i) == sel;
        const float rx = x + pad - 8, rw = pw - 2 * pad + 16;
        if (on) {
            ui.rect(rx, y, rw, row_h - 6, theme::kPink.alpha(0.18f), 8);
            ui.rect(rx, y + 6, 4, row_h - 18, theme::kPink, 2);
        }
        const Color fg = r.enabled ? theme::kText : theme::kMuted;
        ui.text(rx + 18, y + 9, r.label, 17, fg, VISE_TEXT_ALIGN_LEFT,
                on ? VISE_TEXT_WEIGHT_SEMIBOLD : VISE_TEXT_WEIGHT_REGULAR);
        float right = rx + rw - 14;
        if (r.toggle >= 0) { // interrupteur
            const float sw = 46, sh = 24;
            const Color bg = r.toggle ? theme::kGood : Color{0.3f, 0.32f, 0.38f, 1.0f};
            ui.rect(right - sw, y + 7, sw, sh, bg, sh * 0.5f);
            ui.rect(r.toggle ? right - sh + 2 : right - sw + 2, y + 9, sh - 4, sh - 4, theme::kText, (sh - 4) * 0.5f);
            right -= sw + 12;
        }
        if (!r.detail.empty()) {
            ui.text(right, y + 10, r.detail, 15, theme::kMuted, VISE_TEXT_ALIGN_RIGHT);
            right -= ui.measure(r.detail, 15) + 12;
        }
        if (!r.badge.empty()) {
            const float bw = ui.measure(r.badge, 12, VISE_TEXT_WEIGHT_SEMIBOLD) + 12;
            ui.pill(right - bw, y + 9, r.badge, 12, theme::kOrange.alpha(0.25f), theme::kOrange);
        }
        y += row_h;
    }

    // Pied : touches.
    const float fy = top + ph - foot_h;
    ui.line(x + pad, fy, x + pw - pad, fy, theme::kLine);
    ui.text(x + pw * 0.5f, fy + 11, "Gauche/Droite : onglets     Haut/Bas : choisir     Entrée : valider     F2 : fermer", 14,
            theme::kMuted, VISE_TEXT_ALIGN_CENTER);
}

// Thread de la fenêtre : pas de native, seulement des drapeaux lus par le tick.
void menu_key(uint32_t vk)
{
    const int tab = std::clamp(g.menu_tab.load(), 0, kTabCount - 1);
    std::vector<MenuRow> rows;
    {
        std::lock_guard lock(g.hud_mutex);
        rows = menu_rows(g.hud, g.perso, tab);
    }
    const int n = static_cast<int>(rows.size());
    int sel = std::clamp(g.menu_sel.load(), 0, n - 1);
    switch (vk) {
    case VK_LEFT:
    case VK_NUMPAD4:
        g.menu_tab = (tab + kTabCount - 1) % kTabCount;
        g.menu_sel = 0;
        break;
    case VK_RIGHT:
    case VK_NUMPAD6:
    case VK_TAB:
        g.menu_tab = (tab + 1) % kTabCount;
        g.menu_sel = 0;
        break;
    case VK_UP:
    case VK_NUMPAD8:
        g.menu_sel = (sel + n - 1) % n;
        break;
    case VK_DOWN:
    case VK_NUMPAD2:
        g.menu_sel = (sel + 1) % n;
        break;
    case VK_BACK:
        g.menu_open = false;
        break;
    case VK_RETURN:
    case VK_NUMPAD5: {
        const MenuRow& r = rows[static_cast<size_t>(sel)];
        switch (r.kind) {
        case MenuRow::Kind::GoTo:
            if (r.enabled && r.player >= 0) {
                g.pending_go_to = r.player;
                g.menu_open = false; // on ferme pour voir l'arrivée
            }
            break;
        case MenuRow::Kind::LandToggle: {
            bool now_on = true;
            {
                std::lock_guard lock(g.hud_mutex);
                now_on = !g.hud.land_on_host;
                g.hud.land_on_host = now_on; // affiché tout de suite, appliqué au tick
            }
            g.pending_land = now_on ? 1 : 0;
            break;
        }
        case MenuRow::Kind::HudToggle:
            g.hud_visible = !g.hud_visible.load();
            break;
        case MenuRow::Kind::TagsToggle:
            g.tags_visible = !g.tags_visible.load();
            break;
        case MenuRow::Kind::Connect:
            g.choice = 1; // connexion faite au prochain tick
            g.menu_open = false;
            break;
        case MenuRow::Kind::Leave:
            g.pending_leave = true; // fait au prochain tick (natives)
            g.menu_open = false;
            break;
        case MenuRow::Kind::Perso:
            if (r.enabled) {
                std::lock_guard lock(g.hud_mutex);
                g.perso_req = nonovi::PersoRequest{r.perso, r.player};
                g.perso.status = "un instant…"; // affiché tout de suite, fait au tick
            }
            break;
        case MenuRow::Kind::Info:
            break;
        case MenuRow::Kind::Close:
            g.menu_open = false;
            break;
        }
        break;
    }
    default:
        break;
    }
}

// Question du lancement : fenêtre au centre, deux « boutons ».
void draw_question(const Ui& ui)
{
    const float pw = std::min(640.0f, ui.w() - 40), ph = 250;
    const float x = (ui.w() - pw) * 0.5f, y = ui.h() * 0.30f;
    ui.rect(x + 6, y + 8, pw, ph, Color{0, 0, 0, 0.35f}, theme::kRound + 4);
    ui.rect(x, y, pw, ph, theme::kPanel, theme::kRound + 4);
    ui.header(x, y, pw, 64);
    ui.text_shadow(x + pw * 0.5f, y + 16, "Rejoindre la partie ?", 28, theme::kText, VISE_TEXT_ALIGN_CENTER,
                   VISE_TEXT_WEIGHT_BOLD);
    ui.text(x + pw * 0.5f, y + 86, "Serveur " + g.cfg.server + "   ·   pseudo " + g.cfg.name, 16, theme::kMuted,
            VISE_TEXT_ALIGN_CENTER);
    const float bw = (pw - 72) * 0.5f, by = y + 126, bh = 58;
    ui.rect(x + 24, by, bw, bh, theme::kPink.alpha(0.9f), 12);
    ui.text(x + 24 + bw * 0.5f, by + 8, "Entrée", 20, theme::kText, VISE_TEXT_ALIGN_CENTER, VISE_TEXT_WEIGHT_BOLD);
    ui.text(x + 24 + bw * 0.5f, by + 33, "rejoindre", 15, theme::kText.alpha(0.9f), VISE_TEXT_ALIGN_CENTER);
    ui.rect(x + 48 + bw, by, bw, bh, theme::kPanelSoft, 12);
    ui.outline(x + 48 + bw, by, bw, bh, theme::kLine.alpha(3.0f), 12);
    ui.text(x + 48 + bw * 1.5f, by + 8, "Retour arrière", 20, theme::kText, VISE_TEXT_ALIGN_CENTER,
            VISE_TEXT_WEIGHT_BOLD);
    ui.text(x + 48 + bw * 1.5f, by + 33, "jouer seul", 15, theme::kMuted, VISE_TEXT_ALIGN_CENTER);
    ui.text(x + pw * 0.5f, y + ph - 34, "Plus tard, F2 permet de rejoindre ou de quitter.", 14, theme::kMuted,
            VISE_TEXT_ALIGN_CENTER);
}

// Annonces (arrivée, départ, reconnexion, point GPS) : cartes en haut au centre.
void draw_toasts(const Ui& ui, const std::vector<std::string>& toasts)
{
    float y = std::max(20.0f, ui.h() * 0.07f);
    for (const auto& t : toasts) {
        const float tw = ui.measure(t, 18, VISE_TEXT_WEIGHT_SEMIBOLD) + 56;
        const float x = (ui.w() - tw) * 0.5f;
        ui.rect(x + 3, y + 4, tw, 44, Color{0, 0, 0, 0.3f}, 12);
        ui.rect(x, y, tw, 44, theme::kPanel, 12);
        ui.rect(x, y, 6, 44, theme::kPink, 3);
        ui.rect(x + 20, y + 17, 10, 10, theme::kOrange, 5);
        ui.text(x + 40, y + 11, t, 18, theme::kText, VISE_TEXT_ALIGN_LEFT, VISE_TEXT_WEIGHT_SEMIBOLD);
        y += 54;
    }
}

// Pseudos au-dessus des têtes : plus petits et plus pâles avec la distance.
void draw_tags(const Ui& ui, const std::vector<nonovi::NameTag>& tags)
{
    for (const auto& t : tags) {
        const float k = std::clamp(1.0f - t.dist_m / 160.0f, 0.45f, 1.0f);
        const float size = 15.0f + 7.0f * k;
        const float x = t.x * ui.w(), y = t.y * ui.h();
        const std::string label = t.host ? t.name + " (hôte)" : t.name;
        const float tw = ui.measure(label, size, VISE_TEXT_WEIGHT_BOLD) + size * 1.2f;
        const float th = size * 1.55f;
        ui.rect(x - tw * 0.5f, y - th - 4, tw, th, theme::kPanel.alpha(0.75f * k + 0.1f), th * 0.5f);
        ui.rect(x - tw * 0.5f + th * 0.25f, y - 6, tw - th * 0.5f, 2, theme::kPink.alpha(k), 1);
        ui.text_shadow(x, y - th - 4 + size * 0.22f, label, size, theme::kText.alpha(0.6f + 0.4f * k),
                       VISE_TEXT_ALIGN_CENTER, VISE_TEXT_WEIGHT_BOLD);
        if (t.dist_m >= 15.0f)
            ui.text_shadow(x, y + 2, fmt("%.0f m", t.dist_m), 13, theme::kMuted.alpha(0.6f + 0.4f * k),
                           VISE_TEXT_ALIGN_CENTER, VISE_TEXT_WEIGHT_SEMIBOLD);
    }
}

// Cadre compact en haut à droite (F7) : l'essentiel d'un coup d'œil.
void draw_badge(const Ui& ui, const nonovi::HudSnapshot& s)
{
    const auto& st = s.status;
    std::string line;
    Color dot = theme::kMuted;
    if (st.refused[0] != 0) {
        line = std::string("refusé : ") + st.refused;
        dot = theme::kBad;
    } else if (g.solo.load()) {
        line = "tu joues seul  ·  F2 pour rejoindre";
    } else if (g.asking.load()) {
        line = "en attente de ton choix";
    } else if (!st.connected) {
        line = "connexion...";
        dot = theme::kWarn;
    } else {
        line = fmt("%.0f ms", st.rtt_ms) + "  ·  " + std::to_string(s.players.size()) + " joueur(s)  ·  " +
               (s.role == 1 ? "hôte" : s.role == 2 ? "monde de l'hôte" : "connecté");
        if (st.loss_pct >= 2.0f)
            line += "  ·  pertes " + fmt("%.0f %%", st.loss_pct);
        dot = quality(std::max(st.rtt_ms, st.loss_pct * 20.0f), 80, 150);
    }
    const float tw = ui.measure(line, 15, VISE_TEXT_WEIGHT_SEMIBOLD);
    // En haut à droite (demande de Nolan, 21/12).
    const float bw = 96 + tw + 26;
    const float x = ui.w() - bw - 14;
    ui.rect(x, 14, bw, 36, theme::kPanel.alpha(0.85f), 18);
    ui.rect(x, 14, 84, 36, theme::kPink.alpha(0.9f), 18);
    ui.text(x + 42, 22, "NonoVI", 15, theme::kText, VISE_TEXT_ALIGN_CENTER, VISE_TEXT_WEIGHT_BOLD);
    ui.rect(x + 96, 27, 10, 10, dot, 5);
    ui.text(x + 114, 23, line, 15, theme::kText, VISE_TEXT_ALIGN_LEFT, VISE_TEXT_WEIGHT_SEMIBOLD);
}

void VISE_CALL on_hud(void*, const vise_draw_api_v1* d)
{
    if (!d)
        return;
    const Ui ui(d);
    const bool menu = g.menu_open.load();
    nonovi::HudSnapshot s;
    nonovi::PersoView perso;
    {
        std::lock_guard lock(g.hud_mutex);
        s = g.hud;
        perso = g.perso;
    }
    if (g.tags_visible.load() && !menu)
        draw_tags(ui, s.tags);
    if (g.hud_visible.load())
        draw_badge(ui, s);
    draw_toasts(ui, s.toasts); // même cadre masqué
    if (g.asking.load() && g.screen_ready.load())
        draw_question(ui);
    if (menu)
        draw_menu(ui, s, perso);
}

void VISE_CALL on_key(void*, uint32_t vk, int32_t down, uint32_t mods)
{
    // Pas de native ici (thread de la fenêtre) : on bascule seulement des drapeaux.
    if (!down)
        return;
    const bool repeat = (mods & VISE_KEY_MOD_REPEAT) != 0;
    if (g.asking.load() && g.screen_ready.load() && !repeat) {
        if (vk == VK_RETURN || vk == VK_NUMPAD5) {
            g.choice = 1;
            return;
        }
        if (vk == VK_BACK) {
            g.choice = 0;
            return;
        }
    }
    if (vk == kHudKey && !repeat)
        g.hud_visible = !g.hud_visible.load();
    else if (vk == g.cfg.menu_key && !repeat) {
        g.menu_open = !g.menu_open.load();
        g.menu_sel = 0;
        g.menu_tab = 0;
    } else if (g.menu_open.load())
        menu_key(vk); // la répétition est permise pour défiler
}

} // namespace

VISE_PLUGIN_ENTRY(const vise_host_api_v1* host, vise_plugin_info_v1* info)
{
    try {
        const vise::Host api(host);
        if (const auto status = api.check(); status != VISE_OK)
            return status;
        if (g.host)
            return VISE_ERR_ALREADY_REGISTERED;
        if (const auto status = vise::fill_info(info, "nonovi-client", "0.1.0", "NonoVI"); status != VISE_OK)
            return status;
        g.host = api;
        g.dir = module_dir();
        g.cfg = read_config();
        g.hud_visible = g.cfg.hud;
        g.tags_visible = g.cfg.nametags;
        if (const auto status = api.register_tick(&on_tick, nullptr, &g.tick_handle); status != VISE_OK) {
            g.host = vise::Host{nullptr};
            return status;
        }
        if (api.has_overlay_draw())
            (void)api.register_hud(&on_hud, nullptr, &g.hud_handle);
        else
            log_line("pas d'affichage de diagnostic : VISE n'offre pas « overlay_draw »");
        if (api.has_keyboard())
            (void)api.register_key(&on_key, nullptr, &g.key_handle);
        if (!api.has_events() ||
            api.subscribe_event("vise:vehicle_spawn", &on_vehicle_spawn, nullptr, &g.spawn_event_handle) != VISE_OK)
            log_line("événements de VISE indisponibles : en hôte, seul le trafic trouvé par recherche sera partagé");
        if (api.has_events()) {
            (void)api.subscribe_event("vise:ped_spawn", &on_ped_spawn, nullptr, &g.ped_event_handle);
            (void)api.subscribe_event("nonovi:pnj_stats", &on_spawn_probe, nullptr, &g.probe_event_handle);
        }
        if (api.has_keyboard())
            log_line("chargé (F2 : menu, F7 : afficher ou masquer le diagnostic)");
        else
            log_line("chargé, mais VISE n'offre pas le clavier : ni menu F2 ni touche F7");
        return VISE_OK;
    } catch (...) {
        return VISE_ERR_INTERNAL;
    }
}

VISE_PLUGIN_SHUTDOWN(const vise_host_api_v1* host)
{
    try {
        if (!g.host || g.host.get() != host)
            return;
        if (vise_handle_valid(g.key_handle))
            (void)g.host.unregister_key(g.key_handle);
        if (vise_handle_valid(g.spawn_event_handle))
            (void)g.host.unsubscribe_event(g.spawn_event_handle);
        if (vise_handle_valid(g.ped_event_handle))
            (void)g.host.unsubscribe_event(g.ped_event_handle);
        if (vise_handle_valid(g.probe_event_handle))
            (void)g.host.unsubscribe_event(g.probe_event_handle);
        if (vise_handle_valid(g.hud_handle))
            (void)g.host.unregister_hud(g.hud_handle);
        if (vise_handle_valid(g.tick_handle))
            (void)g.host.unregister_tick(g.tick_handle);
        // Pas de native ici : on annonce seulement le départ au serveur.
        g.sync.reset();
        nv_destroy(g.client);
        g.client = nullptr;
        log_line("déchargé");
        g.host = vise::Host{nullptr};
    } catch (...) {
    }
}
