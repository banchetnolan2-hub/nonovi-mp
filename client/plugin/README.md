# nonovi-client — le client multijoueur dans le jeu

Plugin VISE (`nonovi-client.asi`) qui relie le jeu au serveur `nonovi-server`.
Il partage **votre personnage** et **le véhicule que vous conduisez**, et
affiche **une copie** des personnages et véhicules des autres joueurs.

## Qui fait quoi

| Partie | Rôle | Où |
| --- | --- | --- |
| Client réseau (Rust) | Protocole, horloge, interpolation, corrections ; testé sans le jeu | `crates/client`, `crates/client-ffi` |
| Synchronisation | Lit mes entités dans le jeu ; crée et pilote les copies | `src/sync.cpp` |
| Accès au jeu | Uniquement des natives documentées du SDK VISE 0.9.0 | `src/game.hpp` |
| Chargement, config, journal, diagnostic | `nonovi.ini`, `nonovi-client.log`, touche F7 | `src/plugin.cpp` |

Rien d'autre du jeu n'est lu ou modifié. VODKA ne fournit aucune API
multijoueur : le plugin passe par VISE, et le réseau est le nôtre (le test de
l'étape 1 a montré qu'un plugin peut parler UDP vers une autre machine).

## Ce que fait chaque tick

1. **Réseau** : réception, envoi, événements du serveur.
2. **Mes entités** : position, rotation et vitesse de mon personnage, puis du
   véhicule que je conduis (place conducteur). Je fais autorité sur leur
   physique. Un véhicule que je quitte reste partagé tant que je suis à moins
   de 150 m ou que je l'ai quitté depuis moins de 2 min.
3. **Copies des autres** :
   - création en plusieurs ticks : chargement du modèle, puis
     `VISE::_CREATE_VEHICLE` / `VISE::_CREATE_PED`, puis recherche de l'entité
     créée près du point demandé (ces natives ne rendent pas l'entité) ;
   - une seule création à la fois, pour ne pas confondre deux entités voisines ;
   - un véhicule copie est **piloté par la vitesse** vers la pose interpolée,
     recalé au-delà de 8 m, figé quand son propriétaire ne donne plus de
     nouvelles ;
   - un personnage copie est placé à chaque tick ; s'il conduit un véhicule
     distant, il est assis au volant de la copie de ce véhicule ;
   - chaque copie a un point rose sur la carte et la mini-carte ;
   - les personnages copies ne réagissent à rien, sont invincibles et ne
     tombent pas (seul leur propriétaire décide de leur état).
4. **Prendre le volant d'une copie** : le plugin demande la propriété au
   serveur. Il l'accorde si personne ne conduit ce véhicule ; la copie devient
   alors votre véhicule et c'est vous qui l'envoyez aux autres.

## Monde de l'hôte (trafic partagé)

Le premier joueur connecté est **l'hôte** ; s'il part, le plus ancien des
joueurs restants le remplace. Le cadre de diagnostic affiche le rôle.

- **Hôte** : son trafic est celui de tous. Le plugin liste les voitures autour
  de lui (`GET_PED_NEARBY_VEHICLES`, portée 50-66 m, deux fois par seconde ;
  plus les créations signalées par l'événement `vise:vehicle_spawn`, s'il y en
  a), une fois le jeu chargé depuis 5 s, et les partage (au plus 40). Au-delà de 150 m, ou
  si le jeu les retire, elles ne sont plus partagées. L'IA de son jeu les
  conduit ; il fait autorité sur leur physique.
- **Invité** : son jeu ne crée plus de trafic ni de passants (densité 0 à
  chaque image, plafond persistant du trafic et des voitures garées à 0 tant
  qu'il est invité). Ce qui existait déjà est retiré : le trafic toutes les 2 s, une
  zone de 400 m vidée par le jeu toutes les 5 s (`CLEAR_AREA` et
  `_CLEAR_ALL_AMBIENT_POPULATION_OF_TYPE`, coupé s'il
  retire une copie), et
  la liste des voitures et piétons autour de lui (`GET_PED_NEARBY_VEHICLES` /
  `GET_PED_NEARBY_PEDS`) sert à retirer ceux du jeu. Ne jamais appeler
  `GET_CLOSEST_VEHICLE` avec le modèle 0 : le jeu plante (test du 20/12). Jamais retirés : les joueurs, les copies, les entités de mission, les
  peds de scénario (vendeurs) et toute voiture où se trouve un joueur. Il voit à la place les voitures de
  l'hôte, et peut en prendre le volant (le serveur lui en donne la propriété).
- **Départ de l'hôte** : le nouvel hôte reçoit la propriété de ce trafic, que
  son jeu simule désormais (sans conducteur IA), et son propre trafic revient.

Limites : les voitures du trafic n'ont pas de conducteur chez l'invité ; les
invités ne voient de trafic que près de l'hôte (ce que son jeu a chargé) ; les
copies se créent une par une (environ 0,5 s chacune) ; l'heure et la météo ne
sont pas encore celles de l'hôte ; les piétons de l'hôte ne sont pas encore
partagés (l'invité n'en a donc plus, sauf vendeurs et employés).

### Tester le monde de l'hôte seul

- **Vous êtes l'invité** : lancez le serveur, puis
  `nonovi-bot.exe --follow --count 1 --traffic 4 --seconds 0` **avant** de
  charger votre partie. Le bot devient l'hôte. En jeu, votre trafic
  disparaît et 4 berlines « du trafic » tournent autour de vous.
- **Vous êtes l'hôte** : chargez votre partie d'abord, puis lancez
  `nonovi-bot.exe --follow --count 1 --seconds 0`. Le cadre doit afficher
  « je suis l'hôte, N voitures du trafic partagées », et
  `http://127.0.0.1:7879/` la liste des entités « Ambient ».

## Tester seul sur un PC

Il faut le kit de test (`nonovi-client.asi`, `nonovi.ini`,
`nonovi-server.exe`, `nonovi-bot.exe`).

1. Lancez `nonovi-server.exe`. Si le pare-feu Windows pose la question,
   autorisez les réseaux privés.
2. Copiez `nonovi-client.asi` et `nonovi.ini` dans `vodka-win64\plugins\`
   (ou `bin\plugins\`, voir « Avec LarpMoreBetter »).
   Retirez `nonovi-probe.asi` s'il y est encore.
3. Lancez le jeu, chargez votre partie et allez dans un endroit **dégagé et
   plat** (un parking, par exemple). Le cadre de diagnostic en haut à gauche
   doit afficher « NonoVI : joueur n°1 » en vert.
4. Lancez `nonovi-bot.exe --follow --count 2`. Deux bots attendent de vous
   voir, puis tournent autour de vous en voiture, à 20 et 28 m, à 36 km/h.
   Avec `--walk`, leurs personnages marchent à côté de vous à la place.
5. Ce qu'on doit voir : deux berlines qui tournent, conduites par un
   personnage qui a votre apparence.
   Pour tester la prise de volant, relancez les bots avec
   `--follow --walk --speed 0 --radius 6` : leurs voitures restent garées à 6 m de vous,
   sans conducteur. Montez dans l'une : le journal doit afficher « je deviens
   propriétaire du véhicule … ».
6. Ouvrez `http://127.0.0.1:7879/` pour le diagnostic du serveur.
7. Envoyez-moi `vodka-win64\plugins\nonovi-client.log` et une capture du cadre
   de diagnostic.

## Avec LarpMoreBetter

[LarpMoreBetter](https://github.com/larp-more-better/larp-more-better) lance le
jeu depuis `bin\larp.exe` : VISE et ses dossiers sont donc dans `bin\`.

- Plugin et réglages : `bin\plugins\nonovi-client.asi` et `nonovi.ini`.
- Script de test : `bin\scripts\nonovi-pnj.luau`.
- Journaux : `bin\plugins\nonovi-client.log` et `bin\vise.log`.
- Le plugin est le même fichier que pour VODKA. Il est compilé avec le SDK de
  VISE 0.9.0 ; celui de VISE 0.9.5 n'en diffère que par un commentaire.
- Touches prises par LarpMoreBetter : F5, F6, F8, F9, F10 et Ctrl+F12. NonoVI
  utilise F2 et F7, et le script de test F11.

Le serveur ne dépend pas du portage : un joueur sous LarpMoreBetter et un autre
sous VODKA utilisent le même protocole (à confirmer en jeu).

## Lire le cadre de diagnostic (F7)

| Ligne | Sens |
| --- | --- |
| `joueur n°… ping … délai … gigue …` | Connecté. Délai = retard volontaire d'affichage des autres (absorbe la gigue) |
| `entités : X à moi, Y des autres (… en jeu, … en création, … échouées)` | Échouées en orange : une copie n'a pas pu être créée (raison dans le journal) |
| `extrapolées / figées / écart max / recalages` | Extrapolées : données en retard ; figées : plus de données ; recalages : copie trop loin, replacée d'un coup |
| dernières lignes | Les derniers messages du journal |

## Limites connues (à vérifier en jeu)

- **Animations** : un personnage à pied est déplacé sans animation de marche
  (il glisse). Les natives de tâche de déplacement viendront après.
- **Recherche de l'entité créée** : le paramètre `flags` de
  `GET_CLOSEST_VEHICLE` n'est pas documenté pour ce jeu ; le plugin essaie 0
  puis 70 et écrit dans le journal laquelle a fonctionné. Si un véhicule
  identique est garé tout près du point de création, il peut être pris pour la
  copie.
- **Personnages copies** : `GET_CLOSEST_PED` ne renvoie que le plus proche ;
  si un passant est plus près, la création échoue et sera retentée (3 essais).
- **Collisions** : les copies ont des collisions. Un choc entre ma voiture et
  une copie est vu différemment des deux côtés tant que le propriétaire de la
  copie ne l'a pas renvoyé (un aller-retour réseau).
- À la fermeture du jeu, aucune native n'est permise : les copies ne sont pas
  supprimées une à une, le jeu les libère en quittant.

## Compiler

Avec Visual Studio 2022 (charge « Développement Desktop en C++ ») et Rust
([rustup.rs](https://rustup.rs)) :

```powershell
cd client\plugin
cmake --preset vs2022
cmake --build --preset release
# -> build\Release\nonovi-client.asi
```

CMake lance `cargo` pour la bibliothèque Rust, puis lie tout dans un seul
`.asi` sans DLL à côté (runtime C statique, réglé dans `.cargo/config.toml`).
Compilez en Release : la configuration Debug utilise un runtime C différent
de celui de la bibliothèque Rust.

Depuis Linux, la même chose avec MinGW :

```sh
cmake -S client/plugin -B build-mingw -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_SYSTEM_NAME=Windows -DCMAKE_CXX_COMPILER=x86_64-w64-mingw32-g++-posix
cmake --build build-mingw
```

Les en-têtes du SDK VISE sont figés sur la version 0.9.0 installée chez les
joueurs : un SDK plus récent annoncerait une ABI que VISE 0.9.0 refuserait.

## Partie à deux (protocole 3)

Ce qui est partagé en plus de la position (fichier `src/play.cpp`) :

- **Chocs avec le trafic** : une voiture du trafic passe au joueur qui en est à
  moins de 20 m et plus près que son propriétaire d'au moins 5 m ; l'hôte la
  reprend quand ce joueur s'en éloigne de plus de 60 m.
- **Conducteurs** : l'hôte annonce le modèle du conducteur IA de chaque voiture
  du trafic ; chez l'invité, un conducteur de ce modèle (sans IA) est assis
  dans la copie.
- **Heure et météo** : envoyées par l'hôte toutes les 5 s, appliquées par
  l'invité (météo figée tant qu'il est invité).
- **Santé** : chacun annonce la santé de son personnage. La copie d'un joueur a
  une grosse réserve de santé ; chaque coup qu'elle reçoit est envoyé à ce
  joueur, qui le subit chez lui. Quand il meurt chez lui, sa copie meurt chez
  les autres, puis réapparaît quand il revient en jeu.
- **Marche** : la copie d'un joueur à pied marche ou court vers sa position
  (`TASK_GO_STRAIGHT_TO_COORD`, animations du jeu). Si la consigne ne la fait
  pas avancer, le plugin revient au placement direct et le note dans le journal.

Paquets prêts à l'emploi (hôte et ami) : voir `LISEZMOI.txt` dans chaque dossier
du paquet.
