# NonoVI — multijoueur

Serveur de session, protocole, client en jeu (plugin VISE) et outils de test
pour synchroniser plusieurs instances du jeu lancées avec VODKA. Tout ce qui
peut se tester **sans le jeu** est en Rust et couvert par des tests ; le
plugin C++ ne fait que lire et piloter les entités du jeu.

> **Projet de fans, non officiel.** NonoVI n'est ni lié à Rockstar Games ou
> Take-Two Interactive, ni approuvé par eux. Ce dépôt ne contient aucun fichier
> du jeu : il faut posséder le jeu et le lancer soi-même. Les marques citées
> appartiennent à leurs propriétaires.

L'audit qui justifie ces choix : [Audit multijoueur NonoVI](https://claude.ai/artifact/SufuRLsDfccYrVKbaTDMEZ).

## Contenu

| Dossier | Rôle |
| --- | --- |
| `crates/protocol` | Messages, encodage binaire (`postcard`), canal fiable au-dessus d'UDP |
| `crates/sync` | Horloge (NTP simplifié), délai d'interpolation adaptatif, tampon de snapshots, interpolation de Hermite, correction des copies |
| `crates/server` | Serveur : sessions, entités, propriété, relais des états, tableau de diagnostic HTTP |
| `crates/client` | Client réseau : connexion, horloge, copies distantes, commandes de correction ; transport UDP |
| `crates/client-ffi` | Le même client exposé en C (`include/nonovi_client.h`), lié dans le plugin |
| `crates/bot` | Bots (dont `--follow` pour tester seul en jeu), tests de bout en bout sur réseau simulé, `nonovi-echo` |
| `client/plugin` | Plugin VISE `nonovi-client.asi` : voir [son README](client/plugin/README.md) |
| `client/probe` | Plugin de test réseau de l'étape 1 (résultat : un plugin peut parler UDP hors de la machine) |

## Modèle d'autorité

- Le **serveur** fait autorité sur la session, les identifiants réseau, la
  propriété des entités et l'état discret des véhicules (santé, sièges).
- Le **propriétaire** d'une entité fait autorité sur sa physique. Seuls ses
  états sont relayés. Un état envoyé par un autre joueur est rejeté et compté
  dans le diagnostic (« violations propriété »).
- Personne ne peut exécuter le moteur physique du jeu hors du jeu : chaque
  instance simule ses copies et les **pilote par la vitesse** vers la pose
  interpolée, avec un recalage brutal seulement au-delà de 8 m (3 m à pied).

## Lancer

Il faut Rust 1.89 ou plus récent ([rustup.rs](https://rustup.rs)).

```powershell
cargo build --release
# Serveur : joueurs en UDP 7878, diagnostic sur http://127.0.0.1:7879/
.\target\release\nonovi-server.exe --password monmotdepasse
# Trois bots qui tournent en rond, avec 5 % de perte et 40 ms de latence ajoutées
.\target\release\nonovi-bot.exe --count 3 --password monmotdepasse --loss 0.05 --latency-ms 40
```

Ouvrez ensuite `http://127.0.0.1:7879/` : ping, gigue, perte, délai
d'interpolation, copies extrapolées ou figées, écart maximal, recalages,
violations de propriété, entités et événements récents. Les valeurs passent
à l'orange puis au rouge au-delà des seuils définis en haut du script de la
page. Le tableau n'écoute que sur la machine locale par défaut, car il affiche
les adresses IP des joueurs (`--diag 0.0.0.0:7879` pour l'ouvrir).

## Tester

```powershell
cargo test --workspace
# Détail du scénario « mauvaise liaison », état par état
$env:SIM_DEBUG=1; cargo test -p nonovi-bot --test simulated bad_link -- --nocapture
```

Les tests de `crates/bot/tests/simulated.rs` font tourner le vrai serveur et
deux clients sur un réseau simulé, en temps simulé (déterministe, moins d'une
seconde). L'écart est mesuré entre la copie affichée et la vraie position du
véhicule **au même instant serveur** ; il inclut l'erreur d'horloge.

| Scénario | Latence aller | Gigue | Perte | Écart p95 mesuré | Seuil du test |
| --- | --- | --- | --- | --- | --- |
| LAN | 5 ms | 2 ms | 0 % | 0,00 m | 0,1 m |
| Internet | 60 ms | 20 ms | 5 % | 0,09 m | 0,3 m |
| Mauvaise liaison | 150 ms | 50 ms | 15 % | 0,13 m | 0,5 m |

Ces chiffres valent pour un véhicule à 90 km/h sur un cercle de 40 m, avec des
états parfaits. Dans le jeu, la physique locale de la copie ajoutera son
propre écart : il sera mesuré par le plugin et remonté au tableau.

Le prix de cette précision est le retard d'affichage : une copie est montrée
avec un délai égal au transit complet (propriétaire → serveur → vous) plus un
intervalle d'envoi et trois fois la gigue, entre 50 et 500 ms. Le tableau
l'affiche dans la colonne « Délai interp. ».

## Protocole en bref

Un datagramme UDP (1 200 octets maximum) contient un numéro de séquence, des
messages fiables numérotés (renvoyés toutes les 200 ms jusqu'à accusé de
réception), des accusés et des messages non fiables (états, ping). Un état
d'entité pèse environ 40 octets. Voir `crates/protocol/src/messages.rs`.

## Licence et crédits

Code sous licence MIT : voir [LICENSE](LICENSE).

- Projet de banchetnolan2-hub.
- Code écrit avec **Claude** (Anthropic), assistant de programmation : ses
  commits portent la ligne `Co-Authored-By: Claude`.
- Le plugin utilise les en-têtes du SDK [VISE](https://github.com/letilav0/VISE)
  (MIT), téléchargés à la construction et non copiés ici.
- Idées de synchronisation étudiées dans les mods 4PlayersCoop et VI-MP
  (GPL-3.0) : reprises comme idées et réécrites, la source est citée dans les
  commentaires, aucun code n'en est copié.
