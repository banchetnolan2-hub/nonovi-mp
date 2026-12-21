// Police : étoiles partagées, et la police de l'invité n'est plus retirée.
//
// Avant : l'invité retire de son jeu tout ce qui n'est pas une copie (trafic,
// voitures garées, piétons) pour ne garder que le monde de l'hôte. Les
// voitures et agents de police envoyés par SON jeu quand il est recherché
// étaient donc retirés aussitôt : personne ne le poursuivait. Et personne ne
// savait que l'autre joueur était recherché.
//
//  - Chez chacun : mes étoiles (PLAYER::GET_PLAYER_WANTED_LEVEL, vérifiée par
//    désassemblage, 0 à 6) sont lues chaque seconde et partagées
//    (VehicleInfo.wanted, protocole 8).
//  - Invité recherché : le retrait de ses voitures et piétons est suspendu
//    tant qu'il a des étoiles (host_world.cpp), pour que sa police le
//    poursuive. Les voitures de police de l'hôte, elles, arrivent déjà chez
//    l'invité avec le trafic partagé.
//  - Annonce à l'écran quand un autre joueur devient recherché ou ne l'est plus.
#include "sync.hpp"

#include <nonovi_client.h>

namespace nonovi {

void Sync::update_my_wanted()
{
    if (my_ped_ref_ == 0 || now_s_ - wanted_read_s_ < 1.0)
        return;
    wanted_read_s_ = now_s_;
    const int32_t stars = game_.my_wanted_level();
    if (stars != my_wanted_) {
        if (stars > 0 && my_wanted_ <= 0)
            log("je suis recherché par la police (" + std::to_string(stars) + " étoiles)" +
                (role_ == Role::Guest ? " : la police de mon jeu n'est plus retirée" : ""));
        else if (stars == 0)
            log("je ne suis plus recherché");
        my_wanted_ = stars;
    }
    nv_set_wanted(client_, my_ped_ref_, stars); // envoyé s'il change
}

void Sync::update_copy_wanted(Copy& c, const nv_remote_info& r)
{
    if (r.wanted == c.wanted_seen)
        return;
    const std::string who = player_name(r.owner);
    if (r.wanted > 0 && c.wanted_seen <= 0)
        toast(who + " est recherché par la police (" + std::to_string(r.wanted) + " étoiles)");
    else if (r.wanted == 0 && c.wanted_seen > 0)
        toast(who + " n'est plus recherché");
    c.wanted_seen = r.wanted;
}

} // namespace nonovi
