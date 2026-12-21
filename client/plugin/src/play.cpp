// Partie jouable à deux : ce qui manquait pour jouer avec un ami.
//
//  1. Chocs avec le trafic : une voiture du trafic passe au joueur qui en est
//     tout près (son jeu simule alors ses chocs), et l'hôte la reprend quand ce
//     joueur s'éloigne (son IA la conduit de nouveau).
//  2. Conducteurs : chez l'invité, chaque copie d'une voiture du trafic reçoit un
//     conducteur du même modèle que chez l'hôte (une marionnette, sans IA).
//  3. Heure et météo : l'hôte envoie les siennes toutes les 5 s ; les invités les
//     appliquent (météo figée tant qu'ils sont invités).
//  4. Santé : chacun annonce la santé de son personnage ; un coup porté à la
//     copie d'un joueur est transmis à ce joueur, qui seul décide de sa mort ;
//     sa copie meurt chez les autres quand il meurt chez lui.
//  5. Marche : la copie d'un joueur à pied marche ou court vers sa position
//     (TASK_GO_STRAIGHT_TO_COORD, animations du jeu) au lieu d'y glisser. Si la
//     consigne ne la fait pas avancer, on revient au placement direct.
//
// Toutes les natives utilisées sont dans game.hpp, avec leur source dans la doc VISE.
#include "sync.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace nonovi {

namespace {

// Propriété du trafic selon la proximité (m). Prise : je suis à moins de
// kTakeRange et plus près que son propriétaire d'au moins kTakeMargin.
// Reprise par l'hôte : son propriétaire en est à plus de kReturnRange.
constexpr float kTakeRange = 20.0f;
constexpr float kTakeMargin = 5.0f;
constexpr float kReturnRange = 60.0f;
// Monde permanent : une voiture du trafic restée sans propriétaire (son
// joueur est parti) est reprise par le joueur le plus proche, à moins de
// kOrphanTakeRange. Plus loin, elle reste figée dans le monde partagé.
constexpr float kOrphanTakeRange = 150.0f;
constexpr double kOwnershipAskPeriod = 1.0;

constexpr double kWorldPeriod = 5.0;    // envoi de l'heure et de la météo (hôte)
constexpr int kClockTolerance = 2;      // minutes de jeu d'écart tolérées chez l'invité

constexpr int32_t kCopyHealthPool = 5000; // réserve de santé d'une copie de joueur
constexpr int32_t kMinHit = 3;            // en dessous : bruit de la physique, ignoré
constexpr int32_t kMaxHit = 400;          // au-dessus : pas un vrai coup (réglage de santé), ignoré

// Conducteurs des copies du trafic.
constexpr double kDriverModelTimeout = 10.0;
constexpr double kDriverFindTimeout = 5.0;
constexpr double kDriverRetry = 10.0;
constexpr int kDriverMaxTries = 3;
constexpr float kDriverFindRadius = 3.0f;

// Marche des copies de joueurs.
// Marche des copies. Vu en jeu (20/12, Nolan) : mouvements saccadés. Avant,
// la consigne de marche était relancée toutes les 0,5 s (chaque relance
// redémarre l'animation), la copie à la traîne était téléportée dès 4 m et une
// copie arrêtée à plus de 0,8 m de sa place l'était aussi. Maintenant : on ne
// relance que si le but a vraiment bougé, la copie en retard accélère
// (course, sprint) pour rattraper, et on ne téléporte qu'au-delà de 7 m.
constexpr float kWalkSnap = 7.0f;       // au-delà : recalage direct
constexpr float kIdleSpeed = 0.4f;      // m/s : en dessous, le joueur est arrêté
constexpr float kIdleClose = 0.6f;      // arrêté : la copie à moins de 0,6 m ne bouge plus
constexpr float kLead = 1.0f;           // s : on vise là où sera le joueur dans 1 s
constexpr float kCatchUp = 1.5f;        // m/s de plus par mètre de retard (au-delà de 1 m)
constexpr float kReaim = 1.0f;          // m : le but a bougé assez pour une nouvelle consigne
constexpr double kWalkResend = 1.2;     // nouvelle consigne au moins toutes les 1,2 s (VI-MP : 1200 ms)
constexpr double kWalkCheck = 1.5;      // contrôle : la consigne fait-elle avancer ?
constexpr int kWalkMaxFailures = 3;
// Allure continue et cap (idées du mod 4PlayersCoop, valeurs à nous).
constexpr float kWalkMps = 1.4f;        // allure 1 (essai en jeu, PR 15)
constexpr float kRunMps = 5.0f;         // allure 2
constexpr float kSprintMps = 7.0f;      // allure 3
constexpr float kPaceUpRate = 12.0f;    // lissage de l'allure (par seconde)
constexpr float kPaceDownRate = 16.0f;
constexpr float kPaceGain = 1.0f;       // allure ajoutée par seconde et par part de vitesse manquante
constexpr float kPaceGainUp = 1.0f;     // au plus +1 (marche rapide vers petit trot) ; VI-MP : 1,0
constexpr float kPaceGainDown = 0.4f;   // au plus -0,4 ; VI-MP : 0,4
constexpr float kWalkAhead = 4.5f;      // m : le but est toujours au moins là devant
constexpr float kTurnResend = 0.22f;    // rad : virage net, nouvelle consigne tout de suite
constexpr float kTurnResendSmall = 0.10f;
constexpr double kTurnResendMin = 0.35; // s : petit virage, nouvelle consigne après ce délai
// Retard qui dure : recalage même sous kWalkSnap (VI-MP, essais à plusieurs joueurs :
// 5 m pendant 1,5 s). Une copie coincée derrière un obstacle ne reste pas en arrière.
constexpr float kLagSnap = 4.0f;
constexpr double kLagSnapDelay = 1.5;

// Conduite des copies de voitures.
constexpr float kPi = 3.14159265358979f;
constexpr float kWheelBase = 2.7f;      // m, empattement d'une voiture moyenne
constexpr float kMaxSteer = 0.6f;       // rad, braquage maximum
constexpr float kSteerRate = 2.5f;      // rad/s, vitesse de rotation du volant
constexpr float kDriveStopSpeed = 0.5f; // m/s : en dessous, consigne « freiner »
constexpr int32_t kActionBrake = 27;    // TASK_VEHICLE_TEMP_ACTION : freine jusqu'à l'arrêt (VISE)
constexpr int32_t kActionHoldWheel = 40;// garde le volant sans pédales (4PlayersCoop)
constexpr int32_t kDriveTaskMs = 1500;
constexpr double kDriveRefresh = 1.0;   // s : relancée avant la fin des 1,5 s

float angle_between(float a, float b)
{
    float d = std::fmod(std::fabs(a - b), 2.0f * kPi);
    return d > kPi ? 2.0f * kPi - d : d;
}

float flat_speed(const nv_vec3& v) { return std::sqrt(v.x * v.x + v.y * v.y); }
Vec3 vec(const nv_vec3& p) { return {p.x, p.y, p.z}; }

} // namespace

void Sync::update_play()
{
    if (my_id_ < 0)
        return;
    update_world_sync();
    update_my_health();
    update_my_outfit();
    update_my_weapon();
    update_my_actions();
    update_my_vehicle_damage();
    update_my_vehicle_looks();
    update_my_wanted();
    update_proximity_ownership();
    update_drivers();
}

// ---- 3. heure et météo ------------------------------------------------------------

void Sync::update_world_sync()
{
    if (role_ != Role::Host || now_s_ - world_sent_s_ < kWorldPeriod)
        return;
    world_sent_s_ = now_s_;
    const auto w = game_.world_now();
    if (w.weather_ok)
        nv_set_world(client_, w.hour, w.minute, w.prev, w.next, w.blend);
}

void Sync::on_world(const nv_event& e)
{
    if (role_ == Role::Host)
        return;
    const int hour = static_cast<int>(e.values[0]);
    const int minute = static_cast<int>(e.values[1]);
    const auto now = game_.world_now();
    const int diff = std::abs((now.hour * 60 + now.minute) - (hour * 60 + minute));
    if (std::min(diff, 24 * 60 - diff) > kClockTolerance)
        game_.set_time(hour, minute);
    if (!now.weather_ok || now.prev != e.net_id || now.next != e.local_ref ||
        std::fabs(now.blend - e.values[2]) > 0.1f) {
        game_.set_weather(e.net_id, e.local_ref, e.values[2]);
        weather_frozen_ = true;
    }
    if (!world_applied_logged_) {
        world_applied_logged_ = true;
        char line[96];
        std::snprintf(line, sizeof line, "heure et météo de l'hôte appliquées (%02d:%02d)", hour, minute);
        log(line);
    }
}

// ---- 4. santé ------------------------------------------------------------------------

void Sync::update_my_health()
{
    if (my_ped_ref_ == 0 || !my_ped_.valid())
        return;
    const int32_t hp = game_.health(my_ped_);
    const int32_t max = std::max(game_.max_health(my_ped_), 1);
    const bool dead = game_.is_dead(my_ped_);
    // Arrondi à 5 % : n'envoie que les vrais changements.
    const float frac = std::round(std::clamp(static_cast<float>(hp) / static_cast<float>(max), 0.0f, 1.0f) * 20.0f) / 20.0f;
    nv_set_health(client_, my_ped_ref_, dead ? 0.0f : frac, dead ? 1 : 0);
}

void Sync::on_damaged(float amount, int32_t from)
{
    if (!my_ped_.valid() || !(amount > 0.0f))
        return;
    const int32_t hp = game_.health(my_ped_);
    const int32_t hit = static_cast<int32_t>(std::lround(std::min(amount, 10000.0f)));
    game_.set_health(my_ped_, hp - hit);
    log("touché par le joueur n°" + std::to_string(from) + " (-" + std::to_string(hit) + " points de vie)");
}

// ---- 5. copie d'un joueur à pied : santé et marche ---------------------------------

void Sync::update_player_copy(uint32_t net_id, Copy& c, const nv_remote_info& r, const nv_command& cmd)
{
    const Vec3 target = vec(cmd.pos);
    const Vec3 here = game_.entity(c.handle).coords();

    // Santé : réserve élevée à la première image, puis chaque coup reçu chez
    // nous est transmis au propriétaire et la réserve est remise à niveau.
    if (!c.health_ready) {
        game_.set_health_pool(c.handle, kCopyHealthPool);
        c.health_ready = true;
        c.last_hp = -1; // la santé de référence est mesurée à l'image suivante
    }
    if (r.dead) {
        if (!c.dead) {
            game_.set_health(c.handle, 0);
            c.dead = true;
            log("le joueur n°" + std::to_string(r.owner) + " est mort");
        }
        return; // un mort ne bouge plus
    }
    if (c.dead) {
        // Il est revenu à la vie chez lui : on recrée sa copie, debout.
        log("le joueur n°" + std::to_string(r.owner) + " revient en jeu");
        drop(c);
        c = Copy{};
        c.kind = r.kind;
        c.model = r.model;
        c.owner = r.owner;
        c.since_s = now_s_;
        (void)net_id;
        return;
    }
    // Coups reçus par la copie. On compare à la santé MESURÉE à l'image
    // précédente, jamais à la réserve demandée : en jeu, la réserve de 5000 n'est
    // pas toujours appliquée (la copie reste à ~200) et l'ancien calcul envoyait
    // alors « -4800 » à chaque image, ce qui tuait l'autre joueur en boucle.
    if (game_.is_dead(c.handle)) {
        // Morte chez nous alors que le joueur est vivant chez lui : on la recrée.
        drop(c);
        c = Copy{};
        c.kind = r.kind;
        c.model = r.model;
        c.owner = r.owner;
        c.since_s = now_s_;
        return;
    }
    const int32_t hp = game_.health(c.handle);
    if (c.last_hp >= 0 && hp < c.last_hp) {
        const int32_t hit = c.last_hp - hp;
        if (hit >= kMinHit && hit <= kMaxHit)
            nv_damage(client_, net_id, static_cast<float>(hit));
        game_.set_health(c.handle, c.last_hp); // remise à niveau (si le jeu l'accepte)
        c.last_hp = -1;                        // re-mesure à l'image suivante
    } else {
        c.last_hp = hp;
    }

    update_copy_outfit(net_id, c, r);
    update_copy_weapon(c, r);
    replay_actions(c);

    // Visible : rappelé toutes les 2 s (le jeu peut le recacher, et c'est peu coûteux).
    if (now_s_ - c.shown_s >= 2.0) {
        game_.show(c.handle);
        c.shown_s = now_s_;
    }
    walk_copy(c, cmd, here, target);
}

// Joueur assis dans une voiture : avant, ses coups n'étaient jamais suivis
// (on ne passait pas par update_player_copy), donc lui tirer dessus en
// voiture ne lui faisait rien. Seuls les coups portés par un personnage
// (HAS_ENTITY_BEEN_DAMAGED_BY_ANY_PED) sont transmis : les chocs de la voiture,
// lui les subit déjà chez lui, les compter deux fois le tuerait trop vite.
void Sync::seated_hits(uint32_t net_id, Copy& c)
{
    if (game_.is_dead(c.handle))
        return;
    if (!c.health_ready) {
        game_.set_health_pool(c.handle, kCopyHealthPool);
        c.health_ready = true;
        c.last_hp = -1;
        return;
    }
    const int32_t hp = game_.health(c.handle);
    if (c.last_hp >= 0 && hp < c.last_hp) {
        const int32_t hit = c.last_hp - hp;
        if (hit >= kMinHit && hit <= kMaxHit && game_.damaged_by_ped(c.handle)) {
            nv_damage(client_, net_id, static_cast<float>(hit));
            ++seated_hits_;
        }
        game_.set_health(c.handle, c.last_hp);
        game_.clear_last_damage(c.handle);
        c.last_hp = -1;
    } else {
        c.last_hp = hp;
    }
}

// Copie d'un passant de l'hôte : sa tenue, visible, mort s'il est mort chez
// l'hôte, sinon il marche comme les copies de joueurs.
void Sync::update_ped_copy(uint32_t net_id, Copy& c, const nv_remote_info& r, const nv_command& cmd)
{
    if (r.dead) {
        if (!c.dead) {
            game_.set_health(c.handle, 0);
            c.dead = true;
        }
        return;
    }
    if (c.dead || game_.is_dead(c.handle)) {
        // Revenu à la vie chez l'hôte, ou tué chez moi seulement : recréé debout.
        drop(c);
        const Copy fresh{};
        const int32_t kind = c.kind;
        const uint64_t model = c.model;
        const int32_t owner = c.owner;
        c = fresh;
        c.kind = kind;
        c.model = model;
        c.owner = owner;
        c.since_s = now_s_;
        return;
    }
    update_copy_outfit(net_id, c, r);
    if (now_s_ - c.shown_s >= 2.0) {
        game_.show(c.handle);
        c.shown_s = now_s_;
    }
    replay_actions(c); // renversé chez l'hôte : tombe aussi ici
    walk_copy(c, cmd, game_.entity(c.handle).coords(), vec(cmd.pos));
}

// Marche d'une copie de personnage vers la position reçue.
//
// Méthode inspirée du mod 4PlayersCoop (réécrite ici, pas copiée) : la consigne
// vise un point à quelques mètres DEVANT la copie, dans la direction à suivre,
// pour qu'elle ne l'atteigne jamais et ne ralentisse pas avant chaque nouvelle
// consigne. Allure et cap sont réglés à chaque image, en douceur ; la consigne
// n'est relancée que si la direction tourne vraiment ou au bout de 1 s.
// Avant : allure en 3 paliers (marche, course, sprint), chaque changement de
// palier relançait la consigne, et la copie visait un point qu'elle atteignait
// souvent avant la relance (arrêt, puis redémarrage) : mouvements saccadés.
void Sync::walk_copy(Copy& c, const nv_command& cmd, Vec3 here, Vec3 target)
{
    const float d = dist(here, target);
    const float speed = flat_speed(cmd.vel);
    const double dt = c.walk_tick_s < 0.0 ? 0.0 : std::min(0.25, now_s_ - c.walk_tick_s);
    c.walk_tick_s = now_s_;
    const auto halt = [&] {
        if (c.walk_blend != 0.0f) {
            game_.set_move_pace(c.handle, 0.0f);
            game_.stop_tasks(c.handle);
            c.walk_blend = 0.0f;
        }
        if (c.walk_rate != 1.0f) {
            game_.set_move_rate(c.handle, 1.0f);
            c.walk_rate = 1.0f;
        }
        c.walk_far_s = -1.0;
        c.walk_gain = 0.0f;
        c.walk_pace = 0.0f;
        c.walk_heading = -10.0f;
        c.walk_check_s = -1.0;
    };
    // Un geste rejoué (saut, escalade, chute) est en cours : une consigne de
    // marche l'interromprait. On ne recale que si la copie est trop loin.
    if (now_s_ < c.act_until_s && d <= kWalkSnap)
        return;
    // Retard qui dure (kLagSnap pendant kLagSnapDelay) : recalé aussi.
    if (d > kLagSnap) {
        if (c.walk_far_s < 0.0)
            c.walk_far_s = now_s_;
    } else {
        c.walk_far_s = -1.0;
    }
    const bool lag_snap = c.walk_far_s >= 0.0 && now_s_ - c.walk_far_s >= kLagSnapDelay;
    if (walk_disabled_ || d > kWalkSnap || lag_snap) {
        if (!walk_disabled_)
            ++ped_snaps_;
        game_.place_ped(c.handle, target, cmd.rot_deg.z);
        game_.refresh_ped(c.handle); // dessinée tout de suite dans sa nouvelle pose
        halt();
        return;
    }
    const bool stopped = speed < kIdleSpeed;
    if (stopped && d <= kIdleClose) {
        halt();
        game_.entity(c.handle).set_heading_rad(cmd.rot_deg.z * kDegToRad);
        return;
    }
    // En retard : on demande une allure plus rapide que celle du joueur.
    const float want = speed + std::max(0.0f, d - 1.0f) * kCatchUp;
    // Allure continue (1 marche ~1,4 m/s, 2 course ~5 m/s, 3 sprint ~7 m/s).
    const float base = want <= kWalkMps ? 1.0f
                     : want <= kRunMps  ? 1.0f + (want - kWalkMps) / (kRunMps - kWalkMps)
                                        : std::min(3.0f, 2.0f + (want - kRunMps) / (kSprintMps - kRunMps));
    // Correction mesurée (idée de VI-MP, « blend_gain » : en jeu, les jambes
    // d'une copie couvraient 56 à 73 % du chemin de son joueur) : on compare la
    // vitesse réelle de la copie à celle du joueur, et l'allure monte tant que
    // la copie est plus lente, baisse si elle est plus rapide.
    if (dt > 0.0 && c.walk_blend != 0.0f && speed > kIdleSpeed) {
        const float own = dist(here, c.walk_prev_pos) / static_cast<float>(dt);
        if (own < 12.0f) { // au-delà : un recalage, pas une vitesse
            c.walk_gain += kPaceGain * (speed - own) / speed * static_cast<float>(dt);
            c.walk_gain = std::clamp(c.walk_gain, -kPaceGainDown, kPaceGainUp);
        }
    } else if (speed <= kIdleSpeed) {
        c.walk_gain = 0.0f;
    }
    c.walk_prev_pos = here;
    const float pace = std::clamp(base + c.walk_gain, 0.5f, 3.0f);
    // Lissage : plus vif pour ralentir que pour accélérer (comme 4PlayersCoop).
    if (c.walk_blend == 0.0f || dt <= 0.0) {
        c.walk_pace = pace;
    } else {
        const float rate = pace > c.walk_pace ? kPaceUpRate : kPaceDownRate;
        c.walk_pace += (pace - c.walk_pace) * (1.0f - std::exp(-rate * static_cast<float>(dt)));
    }
    // Joueur en mouvement : on vise devant lui ; arrêté : on rejoint sa place.
    const Vec3 aim = stopped ? target
                             : Vec3{target.x + cmd.vel.x * kLead, target.y + cmd.vel.y * kLead, target.z};
    float dx = aim.x - here.x, dy = aim.y - here.y;
    const float len = std::hypot(dx, dy);
    if (len < 0.05f) {
        halt();
        return;
    }
    dx /= len;
    dy /= len;
    const float heading = std::atan2(-dx, dy); // cap 0 = vers +y (doc VISE)
    // Joueur arrêté : on vise sa place exacte (pas au-delà) ; sinon un point
    // à au moins kWalkAhead mètres, dans la bonne direction.
    const float reach = stopped ? len : std::max(len, kWalkAhead);
    const Vec3 dest{here.x + dx * reach, here.y + dy * reach, aim.z};

    const double since = now_s_ - c.walk_sent_s;
    const float turn = c.walk_heading < -6.0f ? 10.0f : angle_between(heading, c.walk_heading);
    const bool resend = c.walk_blend == 0.0f || turn > kTurnResend ||
                        (since >= kTurnResendMin && turn > kTurnResendSmall) ||
                        (stopped && dist(aim, c.walk_aim) > kReaim) || since >= kWalkResend;
    if (resend) {
        game_.go_to(c.handle, dest, c.walk_pace, 2000);
        c.walk_blend = std::max(c.walk_pace, 0.1f);
        c.walk_sent_s = now_s_;
        c.walk_aim = aim;
        c.walk_heading = heading;
    }
    // À chaque image : allure et cap voulus, sans relancer la consigne.
    game_.set_desired_heading(c.handle, heading);
    game_.set_move_pace(c.handle, c.walk_pace);
    // En retard de plus d'1 m : les jambes vont un peu plus vite (au plus 1,15).
    const float rate = std::clamp(1.0f + 0.08f * (d - 1.0f), 1.0f, 1.15f);
    if (std::fabs(rate - c.walk_rate) > 0.02f) {
        game_.set_move_rate(c.handle, rate);
        c.walk_rate = rate;
    }

    // Contrôle : si la consigne ne fait pas avancer la copie, la marche par
    // consigne est coupée pour la partie (retour au placement direct).
    if (c.walk_check_s < 0.0) {
        c.walk_check_s = now_s_;
        c.walk_check_pos = here;
        c.walk_check_target = target;
    } else if (now_s_ - c.walk_check_s >= kWalkCheck) {
        const bool target_moved = dist(target, c.walk_check_target) > 2.0f;
        const bool copy_moved = dist(here, c.walk_check_pos) > 0.3f;
        if (target_moved && !copy_moved && ++walk_failures_ >= kWalkMaxFailures) {
            walk_disabled_ = true;
            log("la marche animée ne fonctionne pas dans ce jeu : retour au placement direct");
        }
        c.walk_check_s = -1.0;
    }
}

// Conduite d'une copie de voiture. Sa position et sa vitesse restent réglées
// par sync.cpp à chaque image ; ici, deux détails de conduite :
//  - le conducteur (marionnette du trafic ou copie d'un joueur, jamais un
//    conducteur IA du jeu) garde une consigne : la doc VISE note qu'un
//    conducteur sans consigne freine de plus en plus fort, ce qui freinait la
//    copie entre deux réglages de vitesse (hypothèse pour une part des sauts) ;
//  - les roues avant tournent comme chez le propriétaire, déduites de la
//    vitesse de rotation de la voiture (angle = atan(empattement × rotation / vitesse)).
void Sync::drive_copy(Copy& c, const nv_command& cmd)
{
    if (!puppet_driving_)
        return;
    const float yaw = cmd.rot_deg.z * kDegToRad;
    const float speed = flat_speed(cmd.vel);
    const double dt = c.steer_prev_s < 0.0 ? 0.0 : now_s_ - c.steer_prev_s;
    float target = 0.0f;
    if (dt > 0.0 && dt < 0.5 && speed > 1.0f) {
        float dyaw = yaw - c.steer_prev_yaw;
        while (dyaw > kPi) dyaw -= 2.0f * kPi;
        while (dyaw < -kPi) dyaw += 2.0f * kPi;
        const float rate = dyaw / static_cast<float>(dt);
        // Marche arrière : la voiture tourne dans l'autre sens pour le même volant.
        const float fwd_x = -std::sin(yaw), fwd_y = std::cos(yaw);
        const float sign = (cmd.vel.x * fwd_x + cmd.vel.y * fwd_y) < 0.0f ? -1.0f : 1.0f;
        target = std::clamp(std::atan(kWheelBase * rate / speed) * sign, -kMaxSteer, kMaxSteer);
    }
    c.steer_prev_yaw = yaw;
    c.steer_prev_s = now_s_;
    // Volant limité en vitesse de rotation (pas d'à-coups d'une image à l'autre).
    const float step = kSteerRate * static_cast<float>(std::min(dt, 0.1));
    c.steer += std::clamp(target - c.steer, -step, step);

    // Conducteur : seulement une copie à nous (marionnette ou joueur copié).
    const NativeHandle driver = game_.ped_in_seat(c.handle, -1);
    if (!driver.valid() || (driver != c.driver && !is_copy_ped(driver)))
        return;
    const int32_t action = speed < kDriveStopSpeed ? kActionBrake : kActionHoldWheel;
    if (action != c.drive_action || now_s_ - c.drive_sent_s >= kDriveRefresh) {
        game_.keep_driving(driver, c.handle, action, kDriveTaskMs);
        c.drive_action = action;
        c.drive_sent_s = now_s_;
    }
    game_.set_steer(c.handle, c.steer); // après la consigne (elle recentre le volant)
}

bool Sync::is_copy_ped(NativeHandle h) const
{
    for (const auto& [_, pc] : copies_)
        if (!is_vehicle_kind(pc.kind) && pc.handle == h)
            return true;
    return false;
}

// ---- 1. chocs : propriété du trafic selon la proximité -----------------------------------

void Sync::update_proximity_ownership()
{
    if (!my_ped_.valid())
        return;
    const Vec3 me = game_.entity(my_ped_).coords();
    // Où est chaque joueur : moi, et la copie de chacun des autres.
    player_pos_.clear();
    player_pos_[my_id_] = me;
    for (const auto& [_, pc] : copies_)
        if (pc.kind == NV_KIND_PLAYER && pc.phase == Phase::Live && pc.owner >= 0)
            player_pos_[pc.owner] = game_.entity(pc.handle).coords();
    const float kFar = std::numeric_limits<float>::max();

    for (auto& [net_id, c] : copies_) {
        if (c.kind != NV_KIND_AMBIENT || c.phase != Phase::Live || c.owner == my_id_)
            continue;
        if (c.ownership_asked_s >= 0 && now_s_ - c.ownership_asked_s < kOwnershipAskPeriod)
            continue;
        const Vec3 car = game_.entity(c.handle).coords();
        const float d_me = dist(car, me);
        if (c.owner < 0) {
            // Sans propriétaire : le plus proche des joueurs la reprend.
            bool closest = d_me < kOrphanTakeRange;
            for (const auto& [id, pos] : player_pos_)
                if (id != my_id_ && dist(car, pos) < d_me)
                    closest = false;
            if (closest) {
                nv_take_ownership(client_, net_id);
                c.ownership_asked_s = now_s_;
            }
            continue;
        }
        auto op = player_pos_.find(c.owner);
        const float d_owner = op != player_pos_.end() ? dist(car, op->second) : kFar;
        const bool closer = d_me < kTakeRange && d_me + kTakeMargin < d_owner;
        // Le joueur qui fait vivre cette zone reprend une voiture dont le
        // propriétaire s'est éloigné.
        const bool host_takes_back = populating_ && d_owner > kReturnRange && d_me < d_owner;
        if (closer || host_takes_back) {
            nv_take_ownership(client_, net_id);
            c.ownership_asked_s = now_s_;
        }
    }

    // Modèle du conducteur IA de chaque voiture du trafic à moi, annoncé une fois.
    for (auto& [ref, o] : owned_) {
        if (o.kind != NV_KIND_AMBIENT || o.driver_model_sent || nv_net_id(client_, ref) == 0)
            continue;
        const NativeHandle d = game_.ped_in_seat(o.handle, -1);
        if (d.valid() && !game_.is_player_ped(d)) {
            const uint64_t model = game_.model_of(d);
            if (model != 0)
                nv_set_driver_model(client_, ref, model);
        }
        o.driver_model_sent = true; // sans conducteur au premier regard : la voiture reste vide
    }
}

// ---- 2. conducteurs des copies du trafic ------------------------------------------------

void Sync::drop_driver(Copy& c) const
{
    if (c.driver.valid())
        game_.remove(c.driver);
    c.driver = {};
    c.dphase = Copy::Driver::None;
}

void Sync::update_drivers()
{
    for (auto& [net_id, c] : copies_) {
        if (c.kind != NV_KIND_AMBIENT || c.phase != Phase::Live)
            continue;
        const double in_phase = now_s_ - c.driver_since_s;
        switch (c.dphase) {
        case Copy::Driver::None:
            if (c.driver_model == 0 || c.driver_tries >= kDriverMaxTries ||
                (c.driver_tries > 0 && in_phase < kDriverRetry))
                break;
            if (game_.ped_in_seat(c.handle, -1).valid())
                break; // quelqu'un est déjà au volant (chez l'hôte : son conducteur IA)
            if (!game_.model_valid(c.driver_model)) {
                c.driver_tries = kDriverMaxTries;
                break;
            }
            ++c.driver_tries;
            c.dphase = Copy::Driver::Load;
            c.driver_since_s = now_s_;
            break;
        case Copy::Driver::Load:
            game_.request_model(c.driver_model);
            if (game_.model_loaded(c.driver_model)) {
                if (!spawn_in_progress()) {
                    c.dphase = Copy::Driver::Create;
                    c.driver_since_s = now_s_;
                }
            } else if (in_phase > kDriverModelTimeout) {
                c.dphase = Copy::Driver::None;
                c.driver_since_s = now_s_;
            }
            break;
        case Copy::Driver::Create: {
            const Vec3 car = game_.entity(c.handle).coords();
            c.driver_spawn = {car.x, car.y, car.z + 2.0f};
            const auto r = game_.create_ped(c.driver_model, c.driver_spawn, 0.0f);
            if (r == CreateResult::Accepted) {
                c.dphase = Copy::Driver::Find;
                c.driver_since_s = now_s_;
            } else if (r != CreateResult::Busy || in_phase > kDriverFindTimeout) {
                c.dphase = Copy::Driver::None;
                c.driver_since_s = now_s_;
            }
            break;
        }
        case Copy::Driver::Find: {
            NativeHandle found = game_.closest_ped(c.driver_spawn, kDriverFindRadius);
            if (found.valid() && (game_.model_of(found) != c.driver_model || handle_in_use(found)))
                found = {};
            if (found.valid()) {
                game_.adopt(found);
                game_.make_puppet_ped(found);
                game_.warp_into(found, c.handle, -1);
                game_.release_model(c.driver_model);
                c.driver = found;
                c.dphase = Copy::Driver::Live;
            } else if (in_phase > kDriverFindTimeout) {
                c.dphase = Copy::Driver::None;
                c.driver_since_s = now_s_;
            }
            break;
        }
        case Copy::Driver::Live:
            if (!game_.exists(c.driver)) {
                c.driver = {};
                c.dphase = Copy::Driver::None;
                c.driver_since_s = now_s_;
            }
            break;
        }
    }
}

} // namespace nonovi
