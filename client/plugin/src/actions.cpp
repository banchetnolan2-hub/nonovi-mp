// Gestes des personnages : saut, escalade, chute, tirs.
//
// Demande de Nolan (20/12) : « mon ami voit pas mes animations ». Le jeu
// n'offre aucun moyen documenté de lire l'animation exacte d'un personnage,
// et copier sa pose os par os passerait par un crochet dans le moteur du jeu
// (interdit par les règles du projet). Ce qu'on peut faire avec des natives
// documentées : DEVINER le geste en cours chez le propriétaire, puis demander
// au jeu de l'autre joueur de JOUER LE MÊME GESTE sur la copie, avec ses
// propres animations.
//
//   Chez moi (à pied) : IS_PED_JUMPING, IS_PED_CLIMBING / IS_PED_VAULTING,
//   IS_PED_RAGDOLL, IS_PED_PERFORMING_MELEE_ACTION et IS_PED_SHOOTING, lus à
//   chaque image ; envoyés (message Action, fiable) quand ils changent, et
//   les tirs au plus toutes les 0,1 s avec la direction de la caméra.
//
//   Chez les autres, sur la copie :
//     saut      -> TASK_JUMP
//     escalade  -> TASK_CLIMB
//     chute     -> _REQUEST_RAGDOLL_FOR_PED (type « relax »), redemandée tant
//                  qu'il est à terre chez lui
//     tir       -> une balle sans dégâts et sans tireur, partie juste devant
//                  la copie dans la direction visée (le bruit et la trace) ;
//                  les vrais dégâts restent ceux transmis par le message Damage
//     coup      -> si la copie est à mains nues et que MON personnage est à
//                  moins de 2,5 m : TASK_COMBAT_PED contre moi pendant 0,9 s
//                  (le jeu joue lui-même un coup de poing), avec les coups des
//                  IA sans dégâts pendant ce temps (social.cpp). Le coup exact
//                  (crochet, direct...) n'est pas copiable : aucune native
//                  documentée ne le lit ni ne le joue (TASK_PUT_PED_DIRECTLY_INTO_MELEE
//                  ignore son argument en 1.0.2.1 d'après la doc VISE).
//
//   Passants de l'hôte : seule la chute est annoncée (lue deux fois par
//   seconde dans host_world.cpp), et rejouée de la même façon.
//
// Pendant un geste rejoué, la marche de la copie (play.cpp) ne relance pas sa
// consigne, sinon elle couperait le saut ou l'escalade.
#include "sync.hpp"

#include <nonovi_client.h>

#include <algorithm>
#include <cmath>

namespace nonovi {

namespace {

constexpr double kShotGap = 0.08;      // s : au plus un tir compté par 0,08 s (12/s)
constexpr double kShotSend = 0.1;      // s : envoi groupé des tirs
constexpr double kJumpTime = 1.2;      // s : durée laissée au saut rejoué
constexpr double kClimbTime = 2.5;     // s : durée laissée à l'escalade rejouée
constexpr double kPunchTime = 0.9;     // s : la copie frappe pendant ce temps
constexpr float kPunchReach = 2.5f;    // m : au-delà, ce n'est pas moi qu'il frappe
constexpr double kRagdollRepeat = 3.0; // s : chute redemandée tant qu'il est à terre
constexpr int32_t kRagdollMinMs = 1000;
constexpr int32_t kRagdollMaxMs = 4000;
constexpr float kMuzzle = 1.0f;        // m devant la copie : la balle ne la touche pas
constexpr float kShotRange = 80.0f;    // m
constexpr int kMaxShotsPerTick = 2;

// Direction (cap et inclinaison du jeu, en degrés) -> vecteur unitaire. Cap 0 :
// vers le nord (+y), sens inverse des aiguilles d'une montre (convention
// GET_ENTITY_HEADING / GET_GAMEPLAY_CAM_ROT).
Vec3 direction(float pitch_deg, float yaw_deg)
{
    const float p = pitch_deg * kDegToRad, y = yaw_deg * kDegToRad;
    return {-std::sin(y) * std::cos(p), std::cos(y) * std::cos(p), std::sin(p)};
}

} // namespace

void Sync::update_my_actions()
{
    if (my_ped_ref_ == 0 || !my_ped_.valid() || nv_net_id(client_, my_ped_ref_) == 0)
        return;
    uint32_t flags = 0;
    bool shooting = false;
    if (!game_.vehicle_of(my_ped_).valid()) { // à pied seulement
        const Game::PedActs a = game_.read_acts(my_ped_);
        const auto bit = [](bool on, uint32_t b) { return on ? b : 0u; };
        flags = bit(a.jumping, NV_ACT_JUMP) | bit(a.climbing, NV_ACT_CLIMB) | bit(a.ragdoll, NV_ACT_RAGDOLL) |
                bit(a.melee, NV_ACT_MELEE);
        shooting = a.shooting;
    }
    // Un tir compté à chaque image où le jeu le signale, sans dépasser 12 par seconde.
    if (shooting && (!shooting_before_ || now_s_ - last_shot_s_ >= kShotGap)) {
        ++shots_unsent_;
        last_shot_s_ = now_s_;
    }
    shooting_before_ = shooting;

    const bool changed = flags != act_sent_;
    const bool shots_due = shots_unsent_ > 0 && now_s_ - act_sent_s_ >= kShotSend;
    if (!changed && !shots_due)
        return;
    const Vec3 cam = game_.camera_rot_deg();
    nv_send_action(client_, my_ped_ref_, flags, static_cast<uint32_t>(shots_unsent_), cam.x, cam.z);
    act_sent_ = flags;
    act_sent_s_ = now_s_;
    shots_unsent_ = 0;
}

void Sync::on_action(const nv_event& e)
{
    auto it = copies_.find(e.net_id);
    if (it == copies_.end())
        return;
    Copy& c = it->second;
    const uint32_t flags = e.local_ref & 0xFFu;
    const int shots = static_cast<int>((e.local_ref >> 8) & 0xFFu);
    c.act_new |= flags & ~c.act_flags; // gestes qui commencent
    c.act_flags = flags;
    if (shots > 0) {
        c.shots_pending = std::min(c.shots_pending + shots, 8);
        c.aim_pitch = e.values[0];
        c.aim_yaw = e.values[1];
    }
}

// Coup de poing du propriétaire : sa copie frappe à mains nues, seulement si
// je suis assez près pour être celui qu'il vise (sinon on ne sait pas qui).
void Sync::replay_punch(Copy& c, const std::string& who)
{
    if (c.kind != NV_KIND_PLAYER || c.weapon_held != 0 || !my_ped_.valid() || game_.is_dead(my_ped_))
        return;
    const Vec3 a = game_.entity(c.handle).coords();
    const Vec3 b = game_.entity(my_ped_).coords();
    const float d = std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z));
    if (!(d <= kPunchReach)) {
        if (!melee_logged_) {
            log(who + " donne un coup loin de moi : rien à rejouer (noté une seule fois)");
            melee_logged_ = true;
        }
        return;
    }
    game_.ai_melee_damage(false); // le vrai coup est déjà compté chez lui
    melee_guard_ = true;
    melee_guard_until_s_ = now_s_ + kPunchTime + 0.3;
    if (game_.punch(c.handle, my_ped_, static_cast<int32_t>(kPunchTime * 1000.0))) {
        c.act_until_s = std::max(c.act_until_s, now_s_ + kPunchTime);
        ++punches_replayed_;
        ++acts_replayed_;
        if (punches_replayed_ == 1)
            log("premier coup de poing de " + who + " rejoué sur sa copie");
    } else if (!melee_logged_) {
        log("coup de " + who + " : le jeu refuse TASK_COMBAT_PED (noté une seule fois)");
        melee_logged_ = true;
    }
}

void Sync::replay_actions(Copy& c)
{
    if (c.phase != Phase::Live || !c.handle.valid())
        return;
    if (game_.vehicle_of(c.handle).valid()) { // assise : rien à rejouer
        c.act_new = 0;
        c.shots_pending = 0;
        return;
    }
    const std::string who = c.kind == NV_KIND_PLAYER ? "joueur n°" + std::to_string(c.owner) : "passant";
    if (c.act_new & NV_ACT_JUMP) {
        game_.jump(c.handle);
        c.act_until_s = std::max(c.act_until_s, now_s_ + kJumpTime);
        ++acts_replayed_;
    }
    if (c.act_new & NV_ACT_CLIMB) {
        game_.climb(c.handle);
        c.act_until_s = std::max(c.act_until_s, now_s_ + kClimbTime);
        ++acts_replayed_;
    }
    if (c.act_new & NV_ACT_MELEE)
        replay_punch(c, who);
    if ((c.act_flags & NV_ACT_RAGDOLL) && now_s_ - c.ragdoll_s >= kRagdollRepeat) {
        const bool ok = game_.ragdoll(c.handle, kRagdollMinMs, kRagdollMaxMs);
        c.ragdoll_s = now_s_;
        ++acts_replayed_;
        if (!ok && !ragdoll_logged_) {
            log("chute de la copie du " + who + " refusée par le jeu (noté une seule fois)");
            ragdoll_logged_ = true;
        }
    }
    if (c.act_flags & NV_ACT_RAGDOLL)
        c.act_until_s = std::max(c.act_until_s, now_s_ + 0.5); // à terre : pas de marche
    c.act_new = 0;

    // Tirs : la balle part 1 m devant la copie, vers où vise le joueur.
    if (c.shots_pending > 0) {
        const bool armed = c.weapon_held != 0;
        if (replay_shots_ && armed) {
            const Vec3 dir = direction(c.aim_pitch, c.aim_yaw);
            const Vec3 body = game_.entity(c.handle).coords();
            const Vec3 from{body.x + dir.x * kMuzzle, body.y + dir.y * kMuzzle, body.z + 0.5f + dir.z * kMuzzle};
            const Vec3 to{from.x + dir.x * kShotRange, from.y + dir.y * kShotRange, from.z + dir.z * kShotRange};
            game_.entity(c.handle).set_heading_rad(c.aim_yaw * kDegToRad); // tourné vers sa cible
            const int n = std::min(c.shots_pending, kMaxShotsPerTick);
            for (int i = 0; i < n; ++i)
                if (game_.shoot_visual(from, to, c.weapon_held))
                    ++shots_replayed_;
            c.shots_pending -= n;
        } else {
            c.shots_pending = 0;
        }
    }
}

} // namespace nonovi
