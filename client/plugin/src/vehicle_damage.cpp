// Dégâts des véhicules.
//
// Avant : chaque jeu gardait ses propres dégâts. Une voiture accidentée,
// en feu ou détruite chez son conducteur restait neuve chez l'autre joueur.
//
// Chez le propriétaire : deux fois par seconde, carrosserie et moteur de
// chaque véhicule possédé (GET_VEHICLE_BODY_HEALTH / _ENGINE_HEALTH, échelle
// 0 à 1 en 1.0.2.1 : natives-verified et re-deep/vehicle-physics-controls),
// arrondis au vingtième, et « épave » (IS_ENTITY_DEAD). Envoyés seulement
// quand ils changent.
//
// Chez les autres : la copie reçoit les mêmes valeurs (SET_VEHICLE_*_HEALTH ;
// le moteur abîmé fume puis prend feu comme chez le propriétaire) ; une épave
// explose une fois (EXPLODE_VEHICLE, forme « h,b,b,h » vérifiée par
// désassemblage). Le propriétaire fait autorité : si la copie s'abîme ou se
// répare toute seule chez nous, on la remet à sa valeur.
//
// Limite : la tôle froissée (déformation) n'a pas de native documentée pour
// être lue puis recopiée ; seule la santé l'est.
#include "sync.hpp"

#include <nonovi_client.h>

#include <algorithm>
#include <cmath>

namespace nonovi {

namespace {

constexpr double kReadPeriod = 0.5;   // s : lecture de mes véhicules
constexpr double kApplyPeriod = 1.0;  // s : contrôle d'une copie
constexpr float kStep = 0.05f;        // arrondi envoyé
constexpr float kTolerance = 0.1f;    // écart toléré sur une copie

float round_step(float v)
{
    if (!std::isfinite(v))
        return 1.0f;
    return std::round(std::clamp(v, 0.0f, 1.0f) / kStep) * kStep;
}

} // namespace

void Sync::update_my_vehicle_damage()
{
    if (now_s_ - vehicle_damage_read_s_ < kReadPeriod)
        return;
    vehicle_damage_read_s_ = now_s_;
    for (const auto& [ref, o] : owned_) {
        if (!is_vehicle_kind(o.kind) || !game_.exists(o.handle))
            continue;
        const VehicleDamage d = game_.vehicle_damage(o.handle);
        nv_set_vehicle_health(client_, ref, round_step(d.body), round_step(d.engine), d.wrecked ? 1 : 0);
    }
}

void Sync::update_copy_vehicle_damage(Copy& c, const nv_remote_info& r)
{
    if (c.exploded)
        return;
    if (r.dead) {
        game_.explode_vehicle(c.handle);
        c.exploded = true;
        ++vehicles_exploded_;
        return;
    }
    if (now_s_ - c.damage_check_s < kApplyPeriod)
        return;
    c.damage_check_s = now_s_;
    const VehicleDamage d = game_.vehicle_damage(c.handle);
    if (std::fabs(d.body - r.body_health) > kTolerance || std::fabs(d.engine - r.engine_health) > kTolerance) {
        game_.set_vehicle_damage(c.handle, r.body_health, r.engine_health);
        ++vehicle_damage_applied_;
    }
}

} // namespace nonovi
