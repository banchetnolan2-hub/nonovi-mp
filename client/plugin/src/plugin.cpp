// nonovi-client : plugin VISE qui relie le jeu au serveur de session NonoVI.
//
// Rôle de chaque partie :
//   - client réseau (Rust, nonovi_client.h) : protocole, horloge,
//     interpolation, correction ; testé hors du jeu ;
//   - Sync (sync.cpp) : lit mes entités dans le jeu, crée et pilote les copies
//     des entités des autres ;
//   - ce fichier : chargement par VISE, configuration (nonovi.ini), journal
//     (nonovi-client.log + vise.log) et affichage de diagnostic (touche F7).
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

#include <atomic>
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
    }
    return cfg;
}

// ---- tick de script ----------------------------------------------------------

void start()
{
    g.started = true;
    g.game = std::make_unique<nonovi::Game>(g.host);
    if (!g.game->can_create_vehicles() || !g.game->can_create_peds())
        log_line("attention : VISE::_CREATE_VEHICLE ou _CREATE_PED indisponible, les copies ne pourront pas être créées");
    g.client = nv_connect(g.cfg.server.c_str(), g.cfg.name.c_str(), g.cfg.password.c_str());
    if (!g.client) {
        log_line("adresse de serveur invalide dans nonovi.ini : « " + g.cfg.server + " »");
        return;
    }
    log_line("connexion à " + g.cfg.server + " sous le nom « " + g.cfg.name + " »");
    g.sync = std::make_unique<nonovi::Sync>(*g.game, g.client, log_line);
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
        if (!g.sync)
            return;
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

void VISE_CALL on_hud(void*, const vise_draw_api_v1* d)
{
    if (!d || !g.hud_visible.load())
        return;
    nonovi::HudSnapshot s;
    {
        std::lock_guard lock(g.hud_mutex);
        s = g.hud;
    }
    const auto& st = s.status;
    char buf[160];
    std::vector<std::pair<std::string, int>> lines; // texte, couleur (0 normal, 1 bon, 2 alerte)
    if (st.refused[0] != 0)
        lines.emplace_back(std::string("NonoVI : refusé (") + st.refused + ")", 2);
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
    // Pas de native ici (thread de la fenêtre) : on bascule seulement un drapeau.
    if (vk == kHudKey && down && !(mods & VISE_KEY_MOD_REPEAT))
        g.hud_visible = !g.hud_visible.load();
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
        log_line("chargé (F7 : afficher ou masquer le diagnostic)");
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
