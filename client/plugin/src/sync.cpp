#include "sync.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <set>

namespace nonovi {

namespace {

// Délais de création d'une copie (secondes).
constexpr double kModelTimeout = 15.0;  // chargement du modèle
constexpr float kCopyRange = 350.0f;     // trafic d'un autre joueur recopié jusqu'à cette distance
constexpr float kCopyDropRange = 450.0f; // et retiré au-delà (écart : pas de va-et-vient)
constexpr double kCreateTimeout = 5.0;  // file de création du jeu occupée
constexpr double kFindTimeout = 5.0;    // entité créée mais pas encore retrouvée
constexpr double kRetryDelay = 10.0;    // pause avant un nouvel essai
constexpr int kMaxAttempts = 3;         // au-delà, la copie reste absente (visible dans le HUD)

constexpr float kFindRadiusVehicle = 6.0f;
constexpr float kFindRadiusPed = 3.0f;
constexpr float kVehicleSpawnLift = 0.3f; // la doc VISE conseille de créer un peu au-dessus du sol

// Valeurs essayées pour le paramètre `flags` de GET_CLOSEST_VEHICLE, dont le sens
// en 1.0.2.1 n'est pas documenté. 0 = aucun filtre ; 70 = valeur usuelle dans
// les scripts de GTA V. Le journal indique laquelle a fonctionné.
constexpr std::array<int32_t, 2> kFindFlags{0, 70};

// Un véhicule que je ne conduis plus reste partagé tant que je suis près de lui.
constexpr double kUnusedShareTime = 120.0;
constexpr float kUnusedShareDistance = 150.0f;

constexpr double kOwnershipRetry = 1.0;
constexpr float kMarkerStep = 0.5f; // le point sur la carte suit la copie par pas de 0,5 m
constexpr double kModelStableTime = 2.0; // modèle de mon personnage inchangé depuis (s)
constexpr size_t kRecentLines = 6;

Vec3 v(const nv_vec3& p) { return {p.x, p.y, p.z}; }
nv_vec3 nv(const Vec3& p) { return {p.x, p.y, p.z}; }

std::string hex(uint64_t x)
{
    char buf[24];
    std::snprintf(buf, sizeof buf, "0x%016llX", static_cast<unsigned long long>(x));
    return buf;
}

const char* kind_name(int32_t kind)
{
    switch (kind) {
    case NV_KIND_VEHICLE: return "véhicule";
    case NV_KIND_AMBIENT: return "trafic";
    case NV_KIND_AMBIENT_PED: return "passant";
    default: return "joueur";
    }
}

} // namespace

Sync::Sync(Game& game, nv_client* client, Logger log) : game_(game), client_(client), logger_(std::move(log)) {}

void Sync::log(const std::string& line)
{
    recent_.push_back(line);
    if (recent_.size() > kRecentLines)
        recent_.erase(recent_.begin());
    if (logger_)
        logger_(line);
}

void Sync::tick(double dt_s)
{
    now_s_ += dt_s;
    look_budget_ = 2; // doc VISE : au plus 2 voitures retouchées par tick
    // Diagnostic : un trou entre deux ticks (horloge réelle, le dt de VISE peut
    // être borné) veut dire que rien n'a été envoyé au serveur pendant ce temps.
    const auto wall = std::chrono::steady_clock::now();
    if (last_wall_.time_since_epoch().count() != 0) {
        const double gap = std::chrono::duration<double>(wall - last_wall_).count();
        if (gap > 2.0) {
            char line[96];
            std::snprintf(line, sizeof line, "le jeu était en pause ou figé pendant %.0f s", gap);
            log(line);
        }
    }
    last_wall_ = wall;
    nv_pump(client_);
    handle_events();
    log_status();
    if (!game_.ready())
        return;
    update_audit();
    // Durée de chaque étape : si mon traitement fige le jeu, le journal le dira.
    using clock = std::chrono::steady_clock;
    const auto t0 = clock::now();
    update_mine(dt_s);
    update_role();
    update_zone();
    const auto t1 = clock::now();
    if (role_ != Role::Unknown) {
        if (populating_)
            update_traffic_host();
        else
            update_traffic_guest();
    }
    const auto t2 = clock::now();
    update_copies(dt_s);
    const auto t3 = clock::now();
    update_play();
    update_social();
    update_travel();
    const auto t4 = clock::now();
    const auto ms = [](auto a, auto b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
    if (ms(t0, t4) > 250.0) {
        char line[160];
        std::snprintf(line, sizeof line,
                      "mon traitement a pris %.0f ms (moi %.0f, trafic %.0f, copies %.0f, jeu à deux %.0f)", ms(t0, t4),
                      ms(t0, t1), ms(t1, t2), ms(t2, t3), ms(t3, t4));
        log(line);
    }
}

// Toutes les 30 s, une ligne d'état dans le journal : de quoi comprendre après
// coup ce qui s'est passé pendant une partie, sans déranger personne.
void Sync::log_status()
{
    if (now_s_ - status_logged_s_ < 30.0)
        return;
    status_logged_s_ = now_s_;
    nv_status st{};
    nv_get_status(client_, &st);
    char line[640];
    std::snprintf(line, sizeof line,
                  "état : %s, ping %.0f ms, délai %.0f ms, %u à moi, %u des autres (%zu copies en jeu), figées %u, "
                  "recalages %u, personnages téléportés %d, gestes rejoués %d, tirs montrés %d, voitures échangées %d, dégâts recopiés %d, aspects recopiés %d, explosions %d, coups en voiture %d, erreurs réseau %llu, "
                  "internes %llu",
                  st.connected ? "connecté" : "non connecté", st.rtt_ms, st.delay_ms, st.owned, st.remotes,
                  copies_.size(), st.stale, st.snaps, ped_snaps_, acts_replayed_, shots_replayed_, traffic_swaps_, vehicle_damage_applied_, looks_applied_, vehicles_exploded_, seated_hits_, static_cast<unsigned long long>(st.io_errors),
                  static_cast<unsigned long long>(st.internal_errors));
    log(line);
    ped_snaps_ = 0;
    acts_total_ += acts_replayed_;
    shots_total_ += shots_replayed_;
    acts_replayed_ = 0;
    shots_replayed_ = 0;
    traffic_swaps_ = 0;
    vehicle_damage_applied_ = 0;
    looks_applied_ = 0;
    vehicles_exploded_ = 0;
    seated_hits_ = 0;
}

// ---- événements du serveur ---------------------------------------------------

void Sync::handle_events()
{
    nv_event e{};
    while (nv_poll_event(client_, &e) == 1) {
        const std::string text(e.text);
        switch (e.type) {
        case NV_EV_CONNECTED:
            my_id_ = e.client_id;
            log("connecté au serveur, joueur n°" + std::to_string(e.client_id));
            if (link_lost_)
                toast("Reconnecté à la partie");
            link_lost_ = false;
            break;
        case NV_EV_REFUSED:
            log("connexion refusée par le serveur : " + text);
            break;
        case NV_EV_DISCONNECTED:
            // Vu en jeu (20/12) : le serveur avait expulsé l'hôte, dont le jeu
            // continuait seul sans le savoir. La bibliothèque se reconnecte
            // seule ; ici on oublie tout ce qui était partagé ou copié, et
            // update_mine / le monde de l'hôte repartagent dès la reconnexion.
            log("plus de réponse du serveur : reconnexion (tout sera repartagé)");
            if (!link_lost_)
                toast("Connexion perdue : reconnexion...");
            link_lost_ = true;
            for (auto& [ref, o] : owned_)
                game_.remove(o.puppet_driver); // mes voitures restent dans le jeu
            owned_.clear();
            for (auto& [id, c] : copies_)
                drop(c);
            copies_.clear();
            candidates_.clear();
            player_pos_.clear();
            player_target_.clear();
            player_yaw_.clear();
            names_.clear(); // le serveur renvoie la liste des joueurs à la reconnexion
            host_id_ = -1;
            if (travel_ != Travel::None) {
                game_.stop_load_scene();
                travel_ = Travel::None;
            }
            my_id_ = -1;
            my_ped_ref_ = 0;
            my_ped_model_ = 0;
            driving_ = false;
            world_applied_logged_ = false;
            my_outfit_.clear(); // renvoyée dès que mon personnage est repartagé
            seat_net_sent_ = 0;
            seat_sent_ = -1;
            break;
        case NV_EV_PLAYER_JOINED:
            names_[e.client_id] = text;
            log(text + " a rejoint la partie (n°" + std::to_string(e.client_id) + ")");
            if (known_players_.insert(e.client_id).second && e.client_id != my_id_ && my_id_ >= 0)
                toast(text + " a rejoint la partie");
            break;
        case NV_EV_PLAYER_LEFT:
            log(player_name(e.client_id) + " (n°" + std::to_string(e.client_id) + ") est parti");
            if (known_players_.erase(e.client_id) > 0)
                toast(player_name(e.client_id) + " a quitté la partie");
            names_.erase(e.client_id);
            player_target_.erase(e.client_id);
            player_yaw_.erase(e.client_id);
            break;
        case NV_EV_SPAWNED:
            if (e.local_ref != 0)
                log("entité locale " + std::to_string(e.local_ref) + " partagée, id réseau " +
                    std::to_string(e.net_id));
            break;
        case NV_EV_DESPAWNED:
            if (auto it = copies_.find(e.net_id); it != copies_.end()) {
                drop(it->second);
                copies_.erase(it);
                log("copie " + std::to_string(e.net_id) + " supprimée (retirée par son propriétaire)");
            }
            break;
        case NV_EV_OWNERSHIP_GAINED:
            if (auto it = copies_.find(e.net_id); it != copies_.end() && it->second.handle.valid()) {
                Copy& c = it->second;
                game_.remove_marker(c.marker);
                if (c.frozen)
                    game_.freeze(c.handle, false);
                Owned o{c.kind, c.handle, -2, 0};
                o.puppet_driver = c.driver; // le conducteur reste assis, sans IA
                owned_[e.local_ref] = o;
                copies_.erase(it);
                if (!is_ambient_kind(o.kind))
                    log("je deviens propriétaire du véhicule " + std::to_string(e.net_id));
            } else {
                // Aucune copie locale à reprendre : on rend l'entité plutôt que de la laisser figée.
                nv_despawn(client_, e.local_ref);
                log("propriété du " + std::to_string(e.net_id) + " reçue sans copie locale : rendue");
            }
            break;
        case NV_EV_OWNERSHIP_LOST:
            if (auto it = owned_.find(e.local_ref); it != owned_.end()) {
                Copy c;
                c.kind = it->second.kind;
                c.handle = it->second.handle;
                c.model = game_.model_of(c.handle);
                c.marker_pos = game_.entity(c.handle).coords(); // véhicule : pas de point sur la carte
                c.phase = Phase::Live;
                c.since_s = now_s_;
                c.driver = it->second.puppet_driver;
                c.dphase = c.driver.valid() ? Copy::Driver::Live : Copy::Driver::None;
                copies_[e.net_id] = c;
                owned_.erase(it);
                if (!is_ambient_kind(c.kind)) // le trafic change souvent de main : pas de message
                    log("le véhicule " + std::to_string(e.net_id) + " est maintenant piloté par un autre joueur");
            }
            break;
        case NV_EV_HOST_CHANGED:
            if (host_id_ >= 0 && e.client_id >= 0 && e.client_id != host_id_)
                toast(e.client_id == my_id_ ? std::string("Tu es maintenant l'hôte : la partie continue chez toi")
                                            : player_name(e.client_id) + " est maintenant l'hôte");
            host_id_ = e.client_id;
            if (e.client_id >= 0)
                log("hôte de la partie : joueur n°" + std::to_string(e.client_id));
            break;
        case NV_EV_REJECTED:
            log("refusé par le serveur : " + text);
            break;
        case NV_EV_DAMAGED:
            on_damaged(e.values[0], e.client_id);
            break;
        case NV_EV_WORLD:
            on_world(e);
            break;
        case NV_EV_ACTION:
            on_action(e);
            break;
        default:
            break;
        }
    }
}

// ---- mes entités ---------------------------------------------------------------

void Sync::update_mine(double dt_s)
{
    my_ped_ = game_.my_ped();
    if (!my_ped_.valid() || my_id_ < 0)
        return;

    // Mon personnage. Au chargement d'une partie, le jeu change de modèle juste
    // après l'apparition : on attend un modèle stable avant de le partager.
    // Un vrai changement de personnage le recrée chez les autres, mais
    // seulement une fois que le serveur a confirmé le premier ; sinon la
    // nouvelle demande arriverait avant le retrait et serait refusée (« un seul
    // personnage par joueur »).
    const uint64_t model = game_.model_of(my_ped_);
    if (model != seen_model_) {
        seen_model_ = model;
        seen_model_since_s_ = now_s_;
    }
    const bool stable = model != 0 && now_s_ - seen_model_since_s_ >= kModelStableTime;
    if (my_ped_ref_ != 0 && stable && model != my_ped_model_ && nv_net_id(client_, my_ped_ref_) != 0) {
        nv_despawn(client_, my_ped_ref_);
        my_ped_ref_ = 0;
        log("changement de personnage : l'ancien est retiré");
    }
    if (my_ped_ref_ == 0 && stable) {
        my_ped_ref_ = nv_spawn(client_, NV_KIND_PLAYER, model);
        my_ped_model_ = model;
        log("mon personnage est partagé (modèle " + hex(model) + ")");
    }
    const auto me = game_.read(my_ped_);
    if (my_ped_ref_ != 0)
        nv_set_owned(client_, my_ped_ref_, nv(me.pos), nv(me.rot_deg), nv(me.vel));

    // Le véhicule que je conduis.
    const NativeHandle veh = game_.vehicle_of(my_ped_);
    driving_ = veh.valid() && game_.ped_in_seat(veh, -1) == my_ped_;
    if (driving_) {
        const bool mine = std::any_of(owned_.begin(), owned_.end(), [&](auto& o) { return o.second.handle == veh; });
        auto copy = std::find_if(copies_.begin(), copies_.end(), [&](auto& c) { return c.second.handle == veh; });
        if (copy != copies_.end()) {
            // Je prends le volant de la copie d'un véhicule d'un autre joueur : j'en demande la propriété.
            Copy& c = copy->second;
            if (c.ownership_asked_s < 0 || now_s_ - c.ownership_asked_s > kOwnershipRetry) {
                if (c.ownership_asked_s < 0)
                    log("je prends le volant du véhicule " + std::to_string(copy->first) + ", demande de propriété");
                nv_take_ownership(client_, copy->first);
                c.ownership_asked_s = now_s_;
            }
        } else if (!mine) {
            const uint64_t vmodel = game_.model_of(veh);
            if (vmodel != 0) {
                const uint32_t ref = nv_spawn(client_, NV_KIND_VEHICLE, vmodel);
                owned_[ref] = Owned{NV_KIND_VEHICLE, veh, -2, 0};
                log("mon véhicule est partagé (modèle " + hex(vmodel) + ")");
            }
        }
    }

    update_my_seat(veh);

    for (auto it = owned_.begin(); it != owned_.end();) {
        const uint32_t ref = it->first;
        Owned& o = it->second;
        if (!game_.exists(o.handle)) {
            game_.remove(o.puppet_driver);
            nv_despawn(client_, ref);
            if (!is_ambient_kind(o.kind)) // le trafic disparaît souvent : pas de message
                log("mon véhicule " + std::to_string(ref) + " n'existe plus dans le jeu : retiré");
            it = owned_.erase(it);
            continue;
        }
        const bool driving_this = driving_ && o.handle == veh;
        const auto k = game_.read(o.handle);
        o.unused_s = driving_this ? 0 : o.unused_s + dt_s;
        // Le trafic de l'hôte a sa propre règle de portée (host_world.cpp).
        if (!is_ambient_kind(o.kind) && o.unused_s > kUnusedShareTime && dist(k.pos, me.pos) > kUnusedShareDistance) {
            game_.remove(o.puppet_driver);
            nv_despawn(client_, ref);
            log("mon véhicule " + std::to_string(ref) + " est loin et inutilisé : plus partagé");
            it = owned_.erase(it);
            continue;
        }
        const int32_t driver = driving_this ? my_id_ : -1;
        if (driver != o.driver_sent && nv_net_id(client_, ref) != 0) {
            nv_set_driver(client_, ref, driver);
            o.driver_sent = driver;
        }
        nv_set_owned(client_, ref, nv(k.pos), nv(k.rot_deg), nv(k.vel));
        ++it;
    }
}

// Passager : j'annonce le véhicule (son id réseau) et ma place, pour que les
// autres assoient ma copie dans leur copie de ce véhicule. Le conducteur est
// déjà connu par le véhicule lui-même (nv_set_driver).
void Sync::update_my_seat(NativeHandle veh)
{
    if (my_ped_ref_ == 0)
        return;
    uint32_t net = 0;
    int32_t seat = -1;
    if (veh.valid() && !driving_) {
        for (const auto& [id, c] : copies_)
            if (c.handle == veh)
                net = id;
        for (const auto& [ref, o] : owned_)
            if (net == 0 && o.handle == veh)
                net = nv_net_id(client_, ref);
        if (net != 0) {
            const int32_t n = std::min(game_.passenger_seats(veh), 8);
            for (int32_t s = 0; s < n && seat < 0; ++s)
                if (game_.ped_in_seat(veh, s) == my_ped_)
                    seat = s;
        }
        if (seat < 0)
            net = 0; // véhicule non partagé, ou place introuvable
    }
    if (net == seat_net_sent_ && seat == seat_sent_)
        return;
    nv_set_passenger(client_, my_ped_ref_, net, seat);
    if (net != 0)
        log("je suis passager du véhicule " + std::to_string(net) + " (place " + std::to_string(seat) + ")");
    else if (seat_net_sent_ != 0)
        log("je ne suis plus passager");
    seat_net_sent_ = net;
    seat_sent_ = seat;
}

// Mon véhicule ou ma copie pour cet id réseau (handle invalide si aucun).
NativeHandle Sync::vehicle_handle(uint32_t net_id) const
{
    if (auto it = copies_.find(net_id); it != copies_.end() && it->second.phase == Phase::Live)
        return it->second.handle;
    for (const auto& [ref, o] : owned_)
        if (nv_net_id(client_, ref) == net_id)
            return o.handle;
    return {};
}

// ---- copies des entités des autres ----------------------------------------------

void Sync::set_phase(Copy& c, Phase p) const
{
    if (p == Phase::Failed && c.phase != Phase::Failed)
        note_copy_failed(c.model); // audit : copie qui ne verra pas le jour
    c.phase = p;
    c.since_s = now_s_;
    c.fresh = true;
}

void Sync::drop(Copy& c) const
{
    drop_driver(c);
    drop_outfit(c);
    game_.remove_marker(c.marker);
    game_.remove(c.handle);
}

bool Sync::spawn_in_progress() const
{
    return std::any_of(copies_.begin(), copies_.end(), [](auto& c) {
        return c.second.phase == Phase::Create || c.second.phase == Phase::Find ||
               c.second.dphase == Copy::Driver::Create || c.second.dphase == Copy::Driver::Find;
    });
}

bool Sync::handle_in_use(NativeHandle h) const
{
    if (h == my_ped_)
        return true;
    for (const auto& [_, o] : owned_)
        if (o.handle == h || o.puppet_driver == h)
            return true;
    for (const auto& [_, c] : copies_)
        if (c.handle == h || c.driver == h)
            return true;
    return false;
}

void Sync::update_copies(double)
{
    dormant_copies_ = 0;
    if (my_ped_.valid())
        me_pos_ = game_.entity(my_ped_).coords();
    // Liste des entités distantes, véhicules d'abord : un ped au volant a besoin de sa voiture.
    std::vector<nv_remote_info> remotes(nv_remote_count(client_));
    for (uint32_t i = 0; i < remotes.size(); ++i)
        if (nv_remote_at(client_, i, &remotes[i]) != 1)
            remotes[i].net_id = 0;
    std::stable_sort(remotes.begin(), remotes.end(),
                     [](const nv_remote_info& a, const nv_remote_info& b) { return a.kind > b.kind; });

    std::set<uint32_t> alive;
    std::map<int32_t, uint32_t> vehicle_driven_by; // id joueur -> véhicule qu'il conduit
    for (const auto& r : remotes) {
        if (r.net_id == 0)
            continue;
        alive.insert(r.net_id);
        if (is_vehicle_kind(r.kind) && r.driver >= 0)
            vehicle_driven_by[r.driver] = r.net_id;
    }

    // Copies dont l'entité a disparu sans événement (sécurité).
    for (auto it = copies_.begin(); it != copies_.end();) {
        if (!alive.count(it->first)) {
            drop(it->second);
            it = copies_.erase(it);
        } else {
            ++it;
        }
    }

    for (const auto& r : remotes) {
        if (r.net_id == 0)
            continue;
        auto [it, created] = copies_.try_emplace(r.net_id);
        Copy& c = it->second;
        if (created) {
            c.kind = r.kind;
            c.model = r.model;
            c.since_s = now_s_;
        }
        if (c.model == 0)
            c.model = r.model;
        c.owner = r.owner;
        c.driver_model = r.driver_model;

        if (c.phase == Phase::Live && !game_.exists(c.handle)) {
            log("la copie " + std::to_string(r.net_id) + " a été retirée par le jeu : recréation");
            drop_driver(c);
            if (!wide_clear_off_ && wide_clears_ > 0 && now_s_ - wide_clear_s_ < 1.5) {
                wide_clear_off_ = true; // le nettoyage de zone touche aussi mes copies
                log("le nettoyage de grande zone retire aussi mes copies : il est coupé");
            }
            game_.remove_marker(c.marker);
            c.handle = {};
            c.seated = false;
            c.frozen = false;
            c.attempts = 0;
            set_phase(c, Phase::LoadModel);
        }

        nv_command cmd{};
        Vec3 here{};
        const bool live = c.phase == Phase::Live;
        if (live)
            here = game_.entity(c.handle).coords();
        const nv_vec3 here_nv = nv(here);
        if (live && c.marker != 0 && dist(here, c.marker_pos) >= kMarkerStep) {
            game_.move_marker(c.marker, here);
            c.marker_pos = here;
        }
        if (nv_remote_command(client_, r.net_id, live ? &here_nv : nullptr, &cmd) != 1 || cmd.cmd == NV_CMD_NONE)
            continue; // aucun état reçu : on ne sait pas encore où la créer
        if (c.kind == NV_KIND_PLAYER && r.owner >= 0) { // pour le menu F2 et l'arrivée chez l'hôte
            player_target_[r.owner] = v(cmd.pos);
            player_yaw_[r.owner] = cmd.rot_deg.z;
        }

        // Monde par zones : le trafic et les passants d'un joueur loin de moi
        // ne sont pas recopiés dans mon jeu (des dizaines de voitures à
        // l'autre bout de la carte pour rien) ; la copie se crée en approchant.
        if (is_ambient_kind(c.kind) && my_ped_.valid()) {
            const float d = dist(v(cmd.pos), me_pos_);
            if (!live && c.phase == Phase::LoadModel && d > kCopyRange) {
                ++dormant_copies_;
                continue;
            }
            if (live && d > kCopyDropRange) {
                drop(c);
                Copy fresh;
                fresh.kind = c.kind;
                fresh.model = c.model;
                fresh.owner = c.owner;
                fresh.driver_model = c.driver_model;
                fresh.since_s = now_s_;
                c = std::move(fresh);
                continue;
            }
        }

        if (!live) {
            advance_spawn(r.net_id, c, v(cmd.pos), cmd.rot_deg.z);
            continue;
        }

        if (c.kind == NV_KIND_AMBIENT_PED) {
            update_ped_copy(r.net_id, c, r, cmd);
            continue;
        }
        if (c.kind == NV_KIND_PLAYER) {
            update_copy_wanted(c, r);
            // Au volant d'un véhicule distant : on l'assoit dans la copie de ce véhicule.
            NativeHandle seat_in{};
            if (auto d = vehicle_driven_by.find(r.owner); d != vehicle_driven_by.end())
                if (auto vc = copies_.find(d->second); vc != copies_.end() && vc->second.phase == Phase::Live)
                    seat_in = vc->second.handle;
            int32_t seat = -1;
            if (!seat_in.valid() && r.passenger_of != 0) {
                // Passager (vu en jeu le 20/12 : le pote assis dans la voiture de
                // Nolan restait dehors chez Nolan et se téléportait derrière elle).
                seat_in = vehicle_handle(r.passenger_of);
                seat = r.passenger_seat;
            }
            if (seat_in.valid()) {
                if ((!c.seated || game_.vehicle_of(c.handle) != seat_in) && now_s_ - c.seat_try_s >= 1.0) {
                    c.seat_try_s = now_s_; // au plus un essai par seconde (place prise...)
                    if (c.walk_blend != 0.0f) {
                        game_.stop_tasks(c.handle);
                        c.walk_blend = 0.0f;
                    }
                    game_.warp_into(c.handle, seat_in, seat);
                    c.seated = true;
                }
                if (now_s_ - c.shown_s >= 2.0) {
                    game_.show(c.handle);
                    c.shown_s = now_s_;
                }
                seated_hits(r.net_id, c); // tiré dessus à travers la vitre
                continue; // sa position est celle du véhicule
            }
            if (c.seated) {
                game_.pull_out(c.handle);
                c.seated = false;
                c.walk_blend = 0.0f;
            }
            update_player_copy(r.net_id, c, r, cmd);
            continue;
        }

        // Véhicule.
        update_copy_vehicle_damage(c, r);
        update_copy_vehicle_look(r.net_id, c, r);
        if (cmd.cmd == NV_CMD_FREEZE) {
            if (!c.frozen) {
                game_.place(c.handle, v(cmd.pos), v(cmd.rot_deg), Vec3{});
                game_.freeze(c.handle, true);
                c.frozen = true;
            }
            continue;
        }
        if (c.frozen) {
            game_.freeze(c.handle, false);
            c.frozen = false;
        }
        if (cmd.cmd == NV_CMD_SNAP)
            game_.place(c.handle, v(cmd.pos), v(cmd.rot_deg), v(cmd.vel));
        else
            game_.steer(c.handle, v(cmd.rot_deg), v(cmd.vel));
        drive_copy(c, cmd); // volant et consigne du conducteur (play.cpp)
    }
}

// Création d'une copie, un pas par tick.
//
// Les natives de création de VISE ne rendent pas l'entité : on la cherche
// ensuite près du point demandé. Pour ne pas confondre deux créations
// voisines, une seule est en cours à la fois (les autres attendent au
// chargement du modèle).
void Sync::advance_spawn(uint32_t net_id, Copy& c, Vec3 target, float yaw_deg)
{
    const bool vehicle = is_vehicle_kind(c.kind);
    const double in_phase = now_s_ - c.since_s;
    const std::string who = std::string(kind_name(c.kind)) + " " + std::to_string(net_id);

    switch (c.phase) {
    case Phase::LoadModel:
        if (vehicle ? !game_.can_create_vehicles() : !game_.can_create_peds()) {
            log("copie " + who + " impossible : VISE n'offre pas la native de création");
            set_phase(c, Phase::Failed);
            c.attempts = kMaxAttempts;
            return;
        }
        if (c.fresh) {
            c.fresh = false;
            // Chaque passage par cette phase est un essai, quel que soit l'échec qui suit.
            ++c.attempts;
            if (!game_.model_valid(c.model)) {
                log("copie " + who + " impossible : le modèle " + hex(c.model) + " n'existe pas dans le jeu");
                set_phase(c, Phase::Failed);
                c.attempts = kMaxAttempts;
                return;
            }
        }
        game_.request_model(c.model);
        if (game_.model_loaded(c.model)) {
            if (!spawn_in_progress())
                set_phase(c, Phase::Create);
        } else if (in_phase > kModelTimeout) {
            log("copie " + who + " : le modèle " + hex(c.model) + " ne se charge pas");
            set_phase(c, Phase::Failed);
        }
        return;

    case Phase::Create: {
        const Vec3 pos{target.x, target.y, target.z + (vehicle ? kVehicleSpawnLift : 0.0f)};
        const float heading = yaw_deg * kDegToRad;
        const auto r = vehicle ? game_.create_vehicle(c.model, pos, heading) : create_ped_gated(c.model, pos, heading);
        if (r == CreateResult::Accepted) {
            c.spawn_pos = pos;
            set_phase(c, Phase::Find);
        } else if (r == CreateResult::Busy && in_phase < kCreateTimeout) {
            // file du jeu occupée : on redemande au prochain tick
        } else {
            log("copie " + who + " : création refusée par le jeu (modèle " + hex(c.model) + ")");
            set_phase(c, Phase::Failed);
        }
        return;
    }

    case Phase::Find: {
        NativeHandle found{};
        int32_t flags = 0;
        if (vehicle) {
            flags = kFindFlags[static_cast<size_t>(find_flags_index_) % kFindFlags.size()];
            found = game_.closest_vehicle(c.spawn_pos, kFindRadiusVehicle, c.model, flags);
            ++find_flags_index_;
        } else {
            found = game_.closest_ped(c.spawn_pos, kFindRadiusPed);
            if (found.valid() && game_.model_of(found) != c.model)
                found = {};
        }
        if (found.valid() && !handle_in_use(found)) {
            c.handle = found;
            game_.adopt(found);
            if (!vehicle)
                game_.make_puppet_ped(found);
            game_.release_model(c.model);
            c.marker_pos = game_.entity(found).coords();
            // Point sur la carte pour les joueurs seulement. Vu en jeu (20/12) :
            // un point par voiture du trafic couvrait la carte de l'invité de
            // dizaines de points roses qui cachaient celui du joueur.
            if (c.kind == NV_KIND_PLAYER)
                c.marker = game_.add_marker(c.marker_pos);
            set_phase(c, Phase::Live);
            if (vehicle)
                log("copie " + who + " créée (modèle " + hex(c.model) + ", recherche flags=" + std::to_string(flags) + ")");
            else if (c.kind == NV_KIND_AMBIENT_PED)
                ; // des dizaines de passants : pas de message pour chacun
            else
                log("copie " + who + " créée" +
                    (c.marker != 0 ? ", point sur la carte" : ", sans point sur la carte (refusé par le jeu)"));
        } else if (in_phase > kFindTimeout) {
            log("copie " + who + " : créée mais introuvable près du point demandé");
            set_phase(c, Phase::Failed);
        }
        return;
    }

    case Phase::Failed:
        if (c.attempts < kMaxAttempts && in_phase > kRetryDelay)
            set_phase(c, Phase::LoadModel);
        return;

    case Phase::Live:
        return;
    }
}

void Sync::toast(const std::string& text)
{
    constexpr double kToastTime = 6.0;
    toasts_.erase(std::remove_if(toasts_.begin(), toasts_.end(), [&](auto& t) { return now_s_ >= t.second; }),
                  toasts_.end());
    if (toasts_.size() >= 4)
        toasts_.erase(toasts_.begin());
    toasts_.emplace_back(text, now_s_ + kToastTime);
    log("annonce à l'écran : " + text);
}

HudSnapshot Sync::snapshot() const
{
    HudSnapshot s;
    nv_get_status(client_, &s.status);
    s.has_audit = nv_last_audit(client_, &s.audit) != 0;
    for (const auto& [_, c] : copies_) {
        if (c.phase == Phase::Live)
            ++s.copies_live;
        else if (c.phase == Phase::Failed)
            ++s.copies_failed;
        else
            ++s.copies_pending;
    }
    s.driving = driving_;
    s.role = role_ == Role::Host ? 1 : role_ == Role::Guest ? 2 : 0;
    s.traffic = traffic_count();
    s.spawn_events = spawn_events_;
    s.removed = guest_removed_;
    s.recent = recent_;
    s.players = players_;
    s.travel = travel_text_;
    s.land_on_host = land_on_host_;
    s.tags = tags_;
    s.acts_replayed = acts_total_ + acts_replayed_;
    s.punches_replayed = punches_replayed_;
    s.shots_replayed = shots_total_ + shots_replayed_;
    s.waypoint_shared = waypoint_sent_.has_value();
    for (const auto& [t, until] : toasts_)
        if (now_s_ < until)
            s.toasts.push_back(t);
    return s;
}

} // namespace nonovi
