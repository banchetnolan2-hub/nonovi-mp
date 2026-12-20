// Arme en main des personnages.
//
// Demande de Nolan (20/12) : que son pote voie ses gestes. Le jeu n'offre pas
// de moyen documenté de lire l'animation en cours d'un personnage ; ce qu'on
// peut lire et refaire avec des natives essayées en jeu, c'est l'arme qu'il
// tient. Chez moi : l'arme en main est lue deux fois par seconde et envoyée
// si elle change. Chez les autres : la copie la reçoit (VISE::_GIVE_ITEM_TO_PED)
// puis la prend en main (SET_CURRENT_PED_WEAPON). Les tirs ne sont pas
// rejoués : la seule native pour tirer une balle sans tireur
// (SHOOT_SINGLE_BULLET_BETWEEN_COORDS) n'a pas de format d'arguments documenté
// en 1.0.2.1, et un mauvais format peut faire planter le jeu.
#include "sync.hpp"

#include <nonovi_client.h>

#include <cstdio>

namespace nonovi {

namespace {

constexpr double kReadPeriod = 0.5;  // s : lecture de mon arme
constexpr double kGiveRetry = 3.0;   // s : nouveau don si l'arme n'est pas arrivée
constexpr int kMaxGives = 3;         // dons par arme avant abandon

std::string hash_text(uint32_t h)
{
    char buf[16];
    std::snprintf(buf, sizeof buf, "0x%08X", h);
    return buf;
}

} // namespace

void Sync::update_my_weapon()
{
    if (my_ped_ref_ == 0 || !my_ped_.valid() || now_s_ - weapon_read_s_ < kReadPeriod)
        return;
    weapon_read_s_ = now_s_;
    const uint32_t w = game_.weapon_in_hand(my_ped_);
    nv_set_weapon(client_, my_ped_ref_, w); // envoyé seulement s'il change
}

void Sync::update_copy_weapon(Copy& c, const nv_remote_info& r)
{
    if (r.weapon == c.weapon_held)
        return;
    if (r.weapon != c.weapon_wanted) { // nouvelle arme : les essais repartent
        c.weapon_wanted = r.weapon;
        c.weapon_gives = 0;
        c.weapon_give_s = -100.0;
    }
    if (r.weapon == 0) {
        game_.hold_weapon(c.handle, 0);
        c.weapon_held = 0;
        return;
    }
    if (game_.has_weapon(c.handle, r.weapon)) {
        game_.hold_weapon(c.handle, r.weapon);
        c.weapon_held = r.weapon;
        log("le joueur n°" + std::to_string(r.owner) + " a l'arme " + hash_text(r.weapon) + " en main");
        return;
    }
    if (!game_.can_give_weapons() || c.weapon_gives >= kMaxGives || now_s_ - c.weapon_give_s < kGiveRetry)
        return;
    c.weapon_give_s = now_s_;
    if (++c.weapon_gives == kMaxGives)
        log("arme " + hash_text(r.weapon) + " du joueur n°" + std::to_string(r.owner) +
            " : le jeu ne la donne pas à sa copie (dernier essai)");
    (void)game_.give_weapon(c.handle, r.weapon);
}

} // namespace nonovi
