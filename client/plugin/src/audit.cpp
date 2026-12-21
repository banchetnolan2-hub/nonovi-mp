// Audit de désynchronisation (étape 0) et test du filtre de création de VISE
// (étape 1).
//
// Étape 0 : toutes les 2 s, on compare ce que le jeu montre autour du joueur
// avec ce que NonoVI connaît. Une entité « privée » est une voiture ou un
// personnage que le jeu a créé tout seul et que personne d'autre ne voit :
// c'est la source première des mondes différents. On compte aussi les copies
// qui manquent et les créations refusées par le jeu (avec leurs modèles). Le
// client Rust ajoute les écarts de position et les recalages, puis envoie le
// tout au serveur (page de diagnostic et console).
//
// Étape 1 : le script Luau nonovi-pnj.luau (dossier scripts de VISE) pose le
// filtre de création documenté de VISE (docs/spawn-intercept.md) : il observe,
// ou bloque les passants (et, en test, les véhicules) que le jeu crée. Il
// envoie ses compteurs par l'événement « nonovi:pnj_stats ». Une règle de
// blocage bloquerait aussi nos propres copies (même native VISE::_CREATE_PED) :
// le plugin « ouvre la porte » le temps de créer une copie (événement
// « nonovi:pnj_gate »), livré tout de suite au script quand il part du fil du
// script (vise.h : emit_event « delivers synchronously »).
//
// Rien ici ne change la synchronisation : ce sont des mesures.

#include "sync.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <utility>

namespace nonovi {
namespace {

constexpr double kAuditPeriod = 2.0;   // s, comme AUDIT_INTERVAL_US du client Rust
constexpr double kAuditLogPeriod = 10.0;
constexpr double kProbeFresh = 5.0;    // au-delà, le script est considéré absent
constexpr float kNearSpawn = 150.0f;   // m : créations « proches » du joueur

// Nombre après "clé": dans un objet JSON plat (espaces tolérés).
bool json_value(std::string_view j, std::string_view key, double& out)
{
    const std::string pat = "\"" + std::string(key) + "\"";
    auto at = j.find(pat);
    if (at == std::string_view::npos)
        return false;
    at += pat.size();
    while (at < j.size() && (j[at] == ' ' || j[at] == ':'))
        ++at;
    if (at >= j.size())
        return false;
    if (j[at] == 't' || j[at] == 'f') { // booléen
        out = j[at] == 't' ? 1.0 : 0.0;
        return true;
    }
    const std::string rest(j.substr(at, 32));
    char* end = nullptr;
    out = std::strtod(rest.c_str(), &end);
    return end != rest.c_str() && std::isfinite(out);
}

std::string_view json_text(std::string_view j, std::string_view key)
{
    const std::string pat = "\"" + std::string(key) + "\"";
    auto at = j.find(pat);
    if (at == std::string_view::npos)
        return {};
    at = j.find('"', at + pat.size() + 1);
    if (at == std::string_view::npos)
        return {};
    const auto end = j.find('"', at + 1);
    return end == std::string_view::npos ? std::string_view{} : j.substr(at + 1, end - at - 1);
}

uint32_t as_u32(double v)
{
    return v <= 0 ? 0u : v >= 4294967295.0 ? 0xFFFFFFFFu : static_cast<uint32_t>(v);
}

const char* mode_name(uint32_t m)
{
    switch (m) {
    case 1: return "observe";
    case 2: return "bloque passants";
    case 3: return "bloque tout";
    default: return "absent";
    }
}

} // namespace

bool Sync::probe_active() const
{
    return now_s_ - probe_seen_s_ < kProbeFresh;
}

bool Sync::probe_blocks_peds() const
{
    return probe_active() && probe_.spawn_mode >= 2;
}

void Sync::on_spawn_probe(std::string_view j)
{
    double v = 0;
    const auto get = [&](std::string_view k) { return json_value(j, k, v) ? as_u32(v) : 0u; };
    const uint32_t mode = get("mode");
    if (mode != probe_.spawn_mode || !probe_active()) {
        log(std::string("filtre de création VISE : mode « ") + mode_name(mode) + " »");
        toast(std::string("Test passants : ") + mode_name(mode));
    }
    probe_.spawn_mode = mode;
    probe_.spawn_hooks = (get("ped_hook") ? 1u : 0u) | (get("vehicle_hook") ? 2u : 0u);
    probe_.ped_seen = get("ped_seen");
    probe_.ped_blocked = get("ped_blocked");
    probe_.vehicle_seen = get("vehicle_seen");
    probe_.vehicle_blocked = get("vehicle_blocked");
    probe_.script_thread_peds = get("script_thread_peds");
    probe_.script_thread_vehicles = get("script_thread_vehicles");
    probe_seen_s_ = now_s_;
}

void Sync::on_spawn_event_audit(std::string_view j, bool vehicle)
{
    if (json_text(j, "source") != "game_hook")
        return; // nos copies (« vise_native ») ne comptent pas
    double x = 0, y = 0;
    if (!json_value(j, "x", x) || !json_value(j, "y", y))
        return;
    const double dx = x - me_pos_.x, dy = y - me_pos_.y;
    if (dx * dx + dy * dy > static_cast<double>(kNearSpawn) * kNearSpawn)
        return;
    if (vehicle) {
        ++near_vehicles_;
    } else {
        ++near_peds_;
        if (json_text(j, "action") == "block")
            ++near_peds_blocked_;
    }
}

CreateResult Sync::create_ped_gated(uint64_t model, Vec3 pos, float heading_rad)
{
    const bool gate = probe_blocks_peds() && emit_;
    if (gate)
        emit_("nonovi:pnj_gate", "{\"open\":true}");
    const auto r = game_.create_ped(model, pos, heading_rad);
    if (gate) {
        emit_("nonovi:pnj_gate", "{\"open\":false}");
        if (r == CreateResult::Refused) {
            ++copies_blocked_;
            log("copie de personnage refusée pendant le blocage des passants (modèle " + std::to_string(model) + ")");
        }
    }
    return r;
}

void Sync::note_copy_failed(uint64_t model) const
{
    ++audit_failed_;
    if (model != 0 && audit_failed_models_.size() < 8 &&
        std::find(audit_failed_models_.begin(), audit_failed_models_.end(), model) == audit_failed_models_.end())
        audit_failed_models_.push_back(model);
}

void Sync::update_audit()
{
    if (now_s_ - audit_s_ < kAuditPeriod || !my_ped_.valid())
        return;
    audit_s_ = now_s_;

    // Tout ce que NonoVI connaît dans le jeu.
    using Key = std::pair<uint64_t, uint64_t>;
    const auto key = [](NativeHandle h) { return Key{h.lo, h.hi}; };
    std::set<Key> known_vehicles, known_peds;
    const auto add = [&](std::set<Key>& s, NativeHandle h) {
        if (h.valid())
            s.insert(key(h));
    };
    add(known_peds, my_ped_);
    for (const auto& [_, o] : owned_) {
        add(is_vehicle_kind(o.kind) ? known_vehicles : known_peds, o.handle);
        add(known_peds, o.puppet_driver);
    }
    int expected = 0, missing = 0;
    for (const auto& [_, c] : copies_) {
        add(is_vehicle_kind(c.kind) ? known_vehicles : known_peds, c.handle);
        add(known_peds, c.driver);
        ++expected;
        if (c.phase != Phase::Live)
            ++missing;
    }
    // Copies lointaines volontairement non créées : ni attendues ni manquantes.
    expected = std::max(0, expected - dormant_copies_);
    missing = std::max(0, missing - dormant_copies_);

    nv_audit a = probe_;
    if (!probe_active())
        a.spawn_mode = 0;
    const auto vehicles = game_.nearby_vehicles(my_ped_);
    const auto peds = game_.nearby_peds(my_ped_);
    a.game_vehicles = static_cast<uint32_t>(vehicles.size());
    a.game_peds = static_cast<uint32_t>(peds.size());
    for (const auto& v : vehicles)
        if (!known_vehicles.count(key(v)))
            ++a.private_vehicles;
    for (const auto& p : peds) {
        if (known_peds.count(key(p)))
            continue;
        // Conducteur IA d'une voiture partagée : il voyage avec elle.
        const auto in = game_.vehicle_of(p);
        if (in.valid() && known_vehicles.count(key(in)))
            continue;
        ++a.private_peds;
    }
    a.copies_expected = static_cast<uint32_t>(expected);
    a.copies_missing = static_cast<uint32_t>(missing);
    a.create_failed = audit_failed_;
    a.failed_count = static_cast<uint32_t>(audit_failed_models_.size());
    for (size_t i = 0; i < audit_failed_models_.size() && i < 8; ++i)
        a.failed_models[i] = audit_failed_models_[i];
    a.game_peds_near = near_peds_;
    a.game_peds_near_blocked = near_peds_blocked_;
    a.game_vehicles_near = near_vehicles_;
    a.copies_blocked = copies_blocked_;
    nv_send_audit(client_, &a);
    audit_failed_ = 0;
    audit_failed_models_.clear();

    if (now_s_ - audit_logged_s_ >= kAuditLogPeriod) {
        audit_logged_s_ = now_s_;
        nv_audit full{};
        if (nv_last_audit(client_, &full) == 0)
            full = a;
        char line[512];
        std::snprintf(line, sizeof line,
                      "audit : jeu %uv/%up dont privés %uv/%up ; copies manquantes %u/%u ; refusées %u ; "
                      "écart véh %.1f/%.1f m pers %.1f/%.1f m ; recalages %u ; filtre %s crochets %s%s "
                      "vus %up/%uv bloqués %up/%uv fil script %up/%uv proches %up (%u bloqués) %uv ; copies bloquées %u",
                      a.game_vehicles, a.game_peds, a.private_vehicles, a.private_peds, a.copies_missing,
                      a.copies_expected, a.create_failed, full.vehicle_error_mean_m, full.vehicle_error_p95_m,
                      full.ped_error_mean_m, full.ped_error_p95_m, full.snaps, mode_name(a.spawn_mode),
                      (a.spawn_hooks & 1) ? "P" : "-", (a.spawn_hooks & 2) ? "V" : "-", a.ped_seen, a.vehicle_seen,
                      a.ped_blocked, a.vehicle_blocked, a.script_thread_peds, a.script_thread_vehicles,
                      a.game_peds_near, a.game_peds_near_blocked, a.game_vehicles_near, a.copies_blocked);
        log(line);
    }
}

} // namespace nonovi
