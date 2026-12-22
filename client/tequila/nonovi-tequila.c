// nonovi-tequila.dll : fichier témoin pour le portage Tequila. Il ne fait rien.
//
// Depuis la 0.4.0, Tequila accroche le système de tâches du jeu pour gagner un
// peu de CPU, et ces accroches entrent en conflit avec la plupart des mods ASI
// (CHANGELOG de Tequila, 0.4.3). Tequila les coupe tout seul, mais seulement
// s'il a chargé au moins un mod depuis son dossier `mods\` (load_mods, dans
// apps/larp/src/mods.rs). VISE et NonoVI sont chargés autrement (xinput1_4.dll
// puis `plugins\`) : Tequila ne les voit pas et garderait ses accroches.
//
// Ce fichier, posé dans `tequila-win64\mods\`, lui signale qu'il y a des mods.
// C'est un .dll et non un .asi : l'installateur de VISE peut déplacer les
// `mods\*.asi` vers `plugins\`.
#include <windows.h>

// Nom lisible dans la table d'exports. Le pointeur donne aussi à la DLL une
// table de relocations : Windows peut la charger à n'importe quelle adresse.
static const char kDescription[] = "NonoVI : fichier temoin pour Tequila, sans effet";
__declspec(dllexport) const char *const nonovi_tequila_description = kDescription;

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID reserved) {
    (void)module;
    (void)reason;
    (void)reserved;
    return TRUE;
}
