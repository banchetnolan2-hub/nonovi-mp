// nonovi-probe : vérifie qu'un plugin chargé dans le jeu peut échanger des
// paquets UDP avec une autre machine malgré la couche réseau de VODKA.
//
// Contexte : VODKA (crates/larp-hle/src/modules/net.rs) limite les sockets
// *du jeu* à 127.0.0.1. Ce filtre porte sur les imports Winsock du jeu ; un
// plugin a ses propres imports et devrait donc y échapper. Ce plugin le vérifie
// au lieu de le supposer.
//
// Fonctionnement :
//   1. lit les cibles dans nonovi-probe.ini (à côté du plugin) ;
//   2. dans un thread à part (jamais sur le thread du jeu), envoie 10 sondes
//      « NONOVI-PROBE v1 <n> <jeton> » à chaque cible, à 500 ms d'intervalle,
//      et attend l'écho (outil nonovi-echo) pendant 1 s au plus ;
//   3. écrit le détail et un verdict par cible dans nonovi-probe.log, et
//      recopie les lignes dans vise.log au tick suivant.
//
// Le plugin n'appelle aucune native du jeu et ne modifie rien.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <vise.hpp>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr int kRounds = 10;
constexpr int kIntervalMs = 500;
constexpr DWORD kReplyTimeoutMs = 1000;
constexpr const char* kDefaultTarget = "127.0.0.1:7880";

struct Target {
    std::string text; // tel qu'écrit dans le fichier
    sockaddr_in addr{};
};

struct State {
    vise::Host host{nullptr};
    vise_handle_t tick_handle{};
    std::thread worker;
    std::atomic<bool> stop{false};
    std::mutex lines_mutex;
    std::deque<std::string> pending_lines; // à recopier dans vise.log depuis le tick
    std::filesystem::path dir;             // dossier du plugin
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
    const std::string full = "[" + timestamp() + "] " + line;
    {
        std::ofstream f(g.dir / "nonovi-probe.log", std::ios::app);
        f << full << '\n';
    }
    std::lock_guard lock(g.lines_mutex);
    g.pending_lines.push_back("nonovi-probe: " + line);
}

std::string wsa_error_text(int code)
{
    switch (code) {
    case WSAENETUNREACH: return "WSAENETUNREACH (réseau injoignable)";
    case WSAEHOSTUNREACH: return "WSAEHOSTUNREACH (machine injoignable)";
    case WSAECONNRESET: return "WSAECONNRESET (port fermé en face : aucun nonovi-echo ?)";
    case WSAETIMEDOUT: return "WSAETIMEDOUT (pas de réponse)";
    case WSAEACCES: return "WSAEACCES (refusé, pare-feu ?)";
    case WSAEADDRNOTAVAIL: return "WSAEADDRNOTAVAIL (adresse invalide)";
    case WSAHOST_NOT_FOUND: return "WSAHOST_NOT_FOUND (nom inconnu)";
    default: return "erreur Winsock " + std::to_string(code);
    }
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

std::optional<sockaddr_in> parse_target(const std::string& text)
{
    const auto colon = text.rfind(':');
    if (colon == std::string::npos)
        return std::nullopt;
    const std::string host = text.substr(0, colon);
    const int port = std::atoi(text.c_str() + colon + 1);
    if (port <= 0 || port > 65535)
        return std::nullopt;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<u_short>(port));
    if (inet_pton(AF_INET, host.c_str(), &a.sin_addr) == 1)
        return a;
    // Nom de machine : résolution par le Winsock du plugin.
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* res = nullptr;
    const int rc = getaddrinfo(host.c_str(), nullptr, &hints, &res);
    if (rc != 0 || !res) {
        log_line("cible « " + text + " » : résolution du nom impossible, " + wsa_error_text(rc));
        return std::nullopt;
    }
    a.sin_addr = reinterpret_cast<sockaddr_in*>(res->ai_addr)->sin_addr;
    freeaddrinfo(res);
    return a;
}

std::vector<Target> read_targets()
{
    const auto ini = g.dir / "nonovi-probe.ini";
    std::vector<std::string> lines;
    if (std::ifstream f(ini); f) {
        for (std::string line; std::getline(f, line);) {
            const auto start = line.find_first_not_of(" \t");
            if (start == std::string::npos || line[start] == '#' || line[start] == ';')
                continue;
            if (line.rfind("target=", start) == start)
                lines.push_back(line.substr(start + 7));
        }
    } else {
        // Premier lancement : on crée un fichier d'exemple.
        std::ofstream out(ini);
        out << "# Une ligne target=ADRESSE:PORT par cible. Lancez nonovi-echo sur la machine visée.\n"
               "# Pour tester le filtre de VODKA sur un seul PC, utilisez l'adresse IP locale du PC\n"
               "# (affichée par nonovi-echo), pas 127.0.0.1 : 127.0.0.1 est toujours autorisé.\n"
            << "target=" << kDefaultTarget << "\n";
        log_line("nonovi-probe.ini créé avec la cible " + std::string(kDefaultTarget) + " ; modifiez-le et relancez le jeu");
        lines.push_back(kDefaultTarget);
    }
    std::vector<Target> targets;
    for (auto& t : lines) {
        while (!t.empty() && (t.back() == '\r' || t.back() == ' '))
            t.pop_back();
        if (auto a = parse_target(t))
            targets.push_back({t, *a});
        else
            log_line("cible ignorée, format attendu ADRESSE:PORT : « " + t + " »");
    }
    return targets;
}

// ---- sonde -----------------------------------------------------------------

void probe(const Target& t, std::uint32_t token)
{
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) {
        log_line(t.text + " : création du socket impossible, " + wsa_error_text(WSAGetLastError()));
        return;
    }
    DWORD timeout = kReplyTimeoutMs;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), static_cast<int>(sizeof timeout));

    int sent = 0, replies = 0, last_error = 0;
    double rtt_sum = 0, rtt_min = 1e9, rtt_max = 0;
    for (int n = 1; n <= kRounds && !g.stop; ++n) {
        char msg[64];
        const int len = std::snprintf(msg, sizeof msg, "NONOVI-PROBE v1 %d %08x", n, token);
        const auto t0 = std::chrono::steady_clock::now();
        if (sendto(s, msg, len, 0, reinterpret_cast<const sockaddr*>(&t.addr), static_cast<int>(sizeof t.addr)) == SOCKET_ERROR) {
            last_error = WSAGetLastError();
            log_line(t.text + " : sonde " + std::to_string(n) + " non envoyée, " + wsa_error_text(last_error));
        } else {
            ++sent;
            char buf[128];
            sockaddr_in from{};
            int from_len = static_cast<int>(sizeof from);
            const int got = recvfrom(s, buf, static_cast<int>(sizeof buf - 1), 0, reinterpret_cast<sockaddr*>(&from), &from_len);
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            if (got == len && std::memcmp(buf, msg, static_cast<size_t>(len)) == 0) {
                ++replies;
                rtt_sum += ms;
                rtt_min = std::min(rtt_min, ms);
                rtt_max = std::max(rtt_max, ms);
            } else if (got == SOCKET_ERROR) {
                last_error = WSAGetLastError();
                log_line(t.text + " : sonde " + std::to_string(n) + " sans écho, " + wsa_error_text(last_error));
            } else {
                log_line(t.text + " : sonde " + std::to_string(n) + " : réponse inattendue de " + std::to_string(got) + " octets");
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(kIntervalMs));
    }
    closesocket(s);

    char summary[256];
    if (replies > 0) {
        std::snprintf(summary, sizeof summary, "VERDICT %s : OK, %d/%d échos, aller-retour moyen %.1f ms (min %.1f, max %.1f)",
                      t.text.c_str(), replies, kRounds, rtt_sum / replies, rtt_min, rtt_max);
    } else if (sent == 0 && last_error == WSAENETUNREACH) {
        std::snprintf(summary, sizeof summary,
                      "VERDICT %s : BLOQUÉ à l'envoi (%s). Le filtre réseau de VODKA s'applique aussi aux plugins : "
                      "il faudra un relais local sur 127.0.0.1.",
                      t.text.c_str(), wsa_error_text(last_error).c_str());
    } else if (sent == 0) {
        std::snprintf(summary, sizeof summary, "VERDICT %s : ÉCHEC à l'envoi (%s)", t.text.c_str(),
                      wsa_error_text(last_error).c_str());
    } else {
        std::snprintf(summary, sizeof summary,
                      "VERDICT %s : envoi possible mais aucun écho (%s). Vérifiez que nonovi-echo tourne, "
                      "l'adresse et le pare-feu Windows.",
                      t.text.c_str(), last_error ? wsa_error_text(last_error).c_str() : "délai dépassé");
    }
    log_line(summary);
}

void run()
{
    WSADATA wsa{};
    if (const int rc = WSAStartup(MAKEWORD(2, 2), &wsa); rc != 0) {
        log_line("WSAStartup a échoué : " + wsa_error_text(rc));
        return;
    }
    // Laisse le jeu finir de démarrer avant de sonder.
    for (int i = 0; i < 50 && !g.stop; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    log_line("début des sondes");
    std::mt19937 rng(static_cast<unsigned>(GetTickCount64()));
    for (const auto& t : read_targets()) {
        if (g.stop)
            break;
        probe(t, rng());
    }
    log_line("fin des sondes : résultats dans nonovi-probe.log");
    WSACleanup();
}

// Recopie les lignes du thread de sonde dans vise.log, depuis le thread du jeu.
void VISE_CALL on_tick(void*, double)
{
    std::deque<std::string> lines;
    {
        std::lock_guard lock(g.lines_mutex);
        lines.swap(g.pending_lines);
    }
    for (const auto& l : lines)
        g.host.log(l.rfind("nonovi-probe: VERDICT", 0) == 0 ? VISE_LOG_WARN : VISE_LOG_INFO, l);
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
        if (const auto status = vise::fill_info(info, "nonovi-probe", "0.1.0", "NonoVI"); status != VISE_OK)
            return status;
        g.host = api;
        g.dir = module_dir();
        if (const auto status = api.register_tick(&on_tick, nullptr, &g.tick_handle); status != VISE_OK) {
            g.host = vise::Host{nullptr};
            return status;
        }
        g.stop = false;
        g.worker = std::thread(run);
        api.log(VISE_LOG_INFO, "nonovi-probe: chargé, sondes UDP dans 5 s");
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
        g.stop = true;
        if (g.worker.joinable())
            g.worker.join();
        if (vise_handle_valid(g.tick_handle))
            (void)g.host.unregister_tick(g.tick_handle);
        on_tick(nullptr, 0.0);
        g.host = vise::Host{nullptr};
    } catch (...) {
    }
}
