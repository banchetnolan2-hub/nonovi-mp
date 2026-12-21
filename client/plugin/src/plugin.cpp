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

#include <vise.hpp>

#include <nonovi_client.h>

#include <algorithm>
#include <atomic>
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
    bool land_on_host = true;   // invité : placé à côté de l'hôte en arrivant
    bool puppet_driving = true; // volant tourné et consigne pour les conducteurs des copies
    bool replay_shots = true;   // tirs des autres montrés sur leur copie
    bool return_after_death = true; // après la mort : ramené près des autres
    bool ask_on_start = true;   // au lancement : demander avant de rejoindre la partie
    uint32_t menu_key = VK_F2;  // « menu_key = F2 » (F1 à F12)
};

// Une ligne du menu F2.
struct MenuRow {
    enum class Kind { GoTo, LandToggle, HudToggle, Connect, Leave, Close } kind;
    std::string label;
    int32_t player = -1;
    bool enabled = true;
};

struct State {
    vise::Host host{nullptr};
    vise_handle_t tick_handle{};
    vise_handle_t hud_handle{};
    vise_handle_t key_handle{};
    vise_handle_t spawn_event_handle{};
    std::filesystem::path dir;
    Config cfg;
    nv_client* client = nullptr;
    std::unique_ptr<nonovi::Game> game;
    std::unique_ptr<nonovi::Sync> sync;
    bool started = false;

    std::atomic<bool> hud_visible{true};
    // Menu F2 : touches lues sur le thread de la fenêtre, actions faites dans le tick.
    std::atomic<bool> menu_open{false};
    std::atomic<int> menu_sel{0};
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
        else if (key == "land_on_host")
            cfg.land_on_host = value != "0";
        else if (key == "ask_on_start")
            cfg.ask_on_start = value != "0";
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
}

void start()
{
    g.started = true;
    g.game = std::make_unique<nonovi::Game>(g.host);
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
        if (g.sync)
            g.sync->on_vehicle_spawn_event(vise::view(payload));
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
        if (!g.sync)
            return;
        if (const int land = g.pending_land.exchange(-1); land >= 0) {
            g.sync->set_land_on_host(land == 1);
            log_line(land == 1 ? "menu : atterrir chez l'hôte en arrivant activé"
                               : "menu : atterrir chez l'hôte en arrivant désactivé");
        }
        if (const int32_t to = g.pending_go_to.exchange(-1); to >= 0)
            g.sync->go_to_player(to);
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

// ---- affichage de diagnostic -------------------------------------------------

void text(const vise_draw_api_v1* d, float x, float y, const std::string& s, float r, float gr, float b)
{
    d->draw_text(d->ctx, x, y, vise::view(s), 1.0f, r, gr, b, 1.0f, VISE_TEXT_ALIGN_LEFT);
}

// ---- menu F2 ---------------------------------------------------------------------

std::vector<MenuRow> menu_rows(const nonovi::HudSnapshot& s)
{
    std::vector<MenuRow> rows;
    char buf[160];
    if (g.solo.load()) { // a choisi de jouer seul au lancement
        rows.push_back({MenuRow::Kind::Connect, "Rejoindre la partie (" + g.cfg.server + ")"});
        rows.push_back({MenuRow::Kind::HudToggle,
                        std::string("Diagnostic (F7) : ") + (g.hud_visible.load() ? "affiché" : "masqué")});
        rows.push_back({MenuRow::Kind::Close, "Fermer le menu"});
        return rows;
    }
    for (const auto& p : s.players) {
        if (p.me)
            continue;
        const char* host = p.host ? " (hôte)" : "";
        if (p.located)
            std::snprintf(buf, sizeof buf, "Aller vers %s%s   à %.0f m", p.name.c_str(), host, p.dist_m);
        else
            std::snprintf(buf, sizeof buf, "Aller vers %s%s   (position pas encore reçue)", p.name.c_str(), host);
        rows.push_back({MenuRow::Kind::GoTo, buf, p.id, p.located});
    }
    if (rows.empty())
        rows.push_back({MenuRow::Kind::GoTo, "Personne d'autre dans la partie pour l'instant", -1, false});
    rows.push_back({MenuRow::Kind::LandToggle,
                    std::string("Atterrir chez l'hôte en arrivant : ") + (s.land_on_host ? "OUI" : "NON")});
    rows.push_back({MenuRow::Kind::HudToggle,
                    std::string("Diagnostic (F7) : ") + (g.hud_visible.load() ? "affiché" : "masqué")});
    rows.push_back({MenuRow::Kind::Leave, "Quitter la partie (jouer seul)"});
    rows.push_back({MenuRow::Kind::Close, "Fermer le menu"});
    return rows;
}

void draw_menu(const vise_draw_api_v1* d, const nonovi::HudSnapshot& s)
{
    const auto rows = menu_rows(s);
    const int sel = std::clamp(g.menu_sel.load(), 0, static_cast<int>(rows.size()) - 1);
    std::vector<std::pair<std::string, int>> head; // texte, couleur
    head.emplace_back("NonoVI : menu", 1);
    const auto& st = s.status;
    char buf[160];
    if (!st.connected)
        head.emplace_back("pas connecté au serveur", 2);
    else {
        std::snprintf(buf, sizeof buf, "%s   ping %.0f ms   %zu joueur(s)",
                      s.role == 1 ? "je suis l'hôte" : s.role == 2 ? "je suis dans le monde de l'hôte" : "connecté",
                      st.rtt_ms, s.players.size());
        head.emplace_back(buf, 0);
    }
    if (!s.travel.empty())
        head.emplace_back(s.travel, 2);

    const float scale = 1.25f;
    float w = 0, h = 0;
    d->measure_text(d->ctx, vise::view("Ag"), scale, &w, &h);
    const float line_h = (h > 0 ? h : 20.0f) + 6.0f;
    const float box_w = 640.0f;
    const float total = line_h * static_cast<float>(head.size() + rows.size() + 2);
    const float x = std::max(20.0f, d->viewport_width * 0.5f - box_w * 0.5f);
    float y = std::max(20.0f, d->viewport_height * 0.30f);
    d->draw_rect(d->ctx, x - 14, y - 10, box_w + 28, total + 20, 0.02f, 0.02f, 0.06f, 0.85f, 8);
    for (const auto& [t, c] : head) {
        const float r = c == 1 ? 0.55f : c == 2 ? 1.0f : 0.85f;
        const float gr = c == 1 ? 0.95f : c == 2 ? 0.8f : 0.85f;
        const float b = c == 1 ? 0.55f : c == 2 ? 0.35f : 0.85f;
        d->draw_text(d->ctx, x, y, vise::view(t), scale, r, gr, b, 1.0f, VISE_TEXT_ALIGN_LEFT);
        y += line_h;
    }
    y += line_h * 0.5f;
    for (size_t i = 0; i < rows.size(); ++i) {
        const bool on = static_cast<int>(i) == sel;
        if (on)
            d->draw_rect(d->ctx, x - 6, y - 3, box_w + 12, line_h, 0.95f, 0.35f, 0.65f, 0.85f, 4);
        const float a = rows[i].enabled ? 1.0f : 0.5f;
        d->draw_text(d->ctx, x, y, vise::view(rows[i].label), scale, 1, 1, 1, a, VISE_TEXT_ALIGN_LEFT);
        y += line_h;
    }
    y += line_h * 0.5f;
    d->draw_text(d->ctx, x, y, vise::view("Flèches haut/bas : choisir   Entrée : valider   F2 : fermer"), 1.0f, 0.7f,
                 0.7f, 0.7f, 1.0f, VISE_TEXT_ALIGN_LEFT);
}

// Thread de la fenêtre : pas de native, seulement des drapeaux lus par le tick.
void menu_key(uint32_t vk)
{
    std::vector<MenuRow> rows;
    {
        std::lock_guard lock(g.hud_mutex);
        rows = menu_rows(g.hud);
    }
    const int n = static_cast<int>(rows.size());
    int sel = std::clamp(g.menu_sel.load(), 0, n - 1);
    switch (vk) {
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
        case MenuRow::Kind::Connect:
            g.choice = 1; // connexion faite au prochain tick
            g.menu_open = false;
            break;
        case MenuRow::Kind::Leave:
            g.pending_leave = true; // fait au prochain tick (natives)
            g.menu_open = false;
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

// Question du lancement, au centre de l'écran.
void draw_question(const vise_draw_api_v1* d)
{
    const std::string lines[] = {
        "NonoVI : rejoindre la partie multijoueur ?",
        "Serveur : " + g.cfg.server + "   pseudo : " + g.cfg.name,
        "Entrée : OUI, rejoindre      Retour arrière : NON, jouer seul",
        "(plus tard, F2 permet de rejoindre)",
    };
    const float scale = 1.4f;
    float w = 0, h = 0;
    d->measure_text(d->ctx, vise::view("Ag"), scale, &w, &h);
    const float line_h = (h > 0 ? h : 24.0f) + 10.0f;
    const float box_w = 760.0f;
    const float x = d->viewport_width * 0.5f;
    float y = d->viewport_height * 0.40f;
    d->draw_rect(d->ctx, x - box_w * 0.5f, y - 14, box_w, line_h * 4 + 24, 0.02f, 0.02f, 0.06f, 0.9f, 10);
    for (size_t i = 0; i < 4; ++i) {
        const bool title = i == 0;
        d->draw_text(d->ctx, x, y, vise::view(lines[i]), i == 3 ? 1.0f : scale, title ? 0.55f : 0.9f,
                     title ? 0.95f : 0.9f, title ? 0.55f : 0.9f, 1.0f, VISE_TEXT_ALIGN_CENTER);
        y += line_h;
    }
}

// Annonces (arrivée, départ, reconnexion) : en haut au centre, sur fond sombre.
void draw_toasts(const vise_draw_api_v1* d, const std::vector<std::string>& toasts)
{
    if (toasts.empty())
        return;
    const float scale = 1.3f;
    float w = 0, h = 0;
    d->measure_text(d->ctx, vise::view("Ag"), scale, &w, &h);
    const float line_h = (h > 0 ? h : 22.0f) + 10.0f;
    float y = std::max(20.0f, d->viewport_height * 0.08f);
    for (const auto& t : toasts) {
        float tw = 0, th = 0;
        d->measure_text(d->ctx, vise::view(t), scale, &tw, &th);
        if (tw <= 0)
            tw = 12.0f * static_cast<float>(t.size());
        const float x = d->viewport_width * 0.5f;
        d->draw_rect(d->ctx, x - tw * 0.5f - 16, y - 6, tw + 32, line_h, 0.02f, 0.02f, 0.06f, 0.8f, 8);
        d->draw_text(d->ctx, x, y, vise::view(t), scale, 1.0f, 0.9f, 0.5f, 1.0f, VISE_TEXT_ALIGN_CENTER);
        y += line_h + 6.0f;
    }
}

void VISE_CALL on_hud(void*, const vise_draw_api_v1* d)
{
    if (!d)
        return;
    const bool menu = g.menu_open.load();
    nonovi::HudSnapshot s;
    {
        std::lock_guard lock(g.hud_mutex);
        s = g.hud;
    }
    draw_toasts(d, s.toasts); // même diagnostic masqué
    if (g.asking.load() && g.screen_ready.load())
        draw_question(d);
    if (!menu && !g.hud_visible.load())
        return;
    if (menu)
        draw_menu(d, s);
    if (!g.hud_visible.load())
        return;
    const auto& st = s.status;
    char buf[160];
    std::vector<std::pair<std::string, int>> lines; // texte, couleur (0 normal, 1 bon, 2 alerte)
    if (st.refused[0] != 0)
        lines.emplace_back(std::string("NonoVI : refusé (") + st.refused + ")", 2);
    else if (g.solo.load())
        lines.emplace_back("NonoVI : tu joues seul (F2 pour rejoindre la partie)", 0);
    else if (g.asking.load())
        lines.emplace_back("NonoVI : en attente de ton choix (rejoindre ou jouer seul)", 0);
    else if (!st.connected)
        lines.emplace_back("NonoVI : connexion à " + g.cfg.server + "...", 2);
    else {
        std::snprintf(buf, sizeof buf, "NonoVI : joueur n°%d   ping %.0f ms   délai %.0f ms   gigue %.0f ms",
                      st.client_id, st.rtt_ms, st.delay_ms, st.jitter_ms);
        lines.emplace_back(buf, 1);
    }
    if (s.role == 1) {
        std::snprintf(buf, sizeof buf, "monde : je suis l'hôte, %d voitures du trafic partagées (%d créations vues)",
                      s.traffic, s.spawn_events);
        lines.emplace_back(buf, 0);
    } else if (s.role == 2) {
        std::snprintf(buf, sizeof buf, "monde : celui de l'hôte (n°%d), %d voitures de son trafic, %d de mon jeu retirées",
                      st.host_id, s.traffic, s.removed);
        lines.emplace_back(buf, 0);
    }
    std::snprintf(buf, sizeof buf, "entités : %u à moi%s, %u des autres (%d en jeu, %d en création, %d échouées)",
                  st.owned, s.driving ? " (au volant)" : "", st.remotes, s.copies_live, s.copies_pending,
                  s.copies_failed);
    lines.emplace_back(buf, s.copies_failed > 0 ? 2 : 0);
    std::snprintf(buf, sizeof buf, "extrapolées %u   figées %u   écart max %.2f m   recalages %u", st.extrapolating,
                  st.stale, st.max_error_m, st.snaps);
    lines.emplace_back(buf, (st.stale > 0 || st.snaps > 0) ? 2 : 0);
    if (st.io_errors > 0 || st.internal_errors > 0) {
        std::snprintf(buf, sizeof buf, "erreurs réseau %llu   erreurs internes %llu",
                      static_cast<unsigned long long>(st.io_errors), static_cast<unsigned long long>(st.internal_errors));
        lines.emplace_back(buf, 2);
    }
    for (const auto& r : s.recent)
        lines.emplace_back(r, 0);

    float w = 0, h = 0;
    d->measure_text(d->ctx, vise::view("Ag"), 1.0f, &w, &h);
    const float line_h = (h > 0 ? h : 16.0f) + 3.0f;
    const float x = 16, y = 16;
    d->draw_rect(d->ctx, x - 8, y - 6, 620, line_h * static_cast<float>(lines.size()) + 12, 0, 0, 0, 0.55f, 6);
    for (size_t i = 0; i < lines.size(); ++i) {
        const float ly = y + line_h * static_cast<float>(i);
        switch (lines[i].second) {
        case 1: text(d, x, ly, lines[i].first, 0.55f, 0.95f, 0.55f); break;
        case 2: text(d, x, ly, lines[i].first, 1.0f, 0.75f, 0.3f); break;
        default: text(d, x, ly, lines[i].first, 0.9f, 0.9f, 0.9f); break;
        }
    }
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
