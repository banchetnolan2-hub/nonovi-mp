# nonovi-probe — test réseau depuis le jeu

Ce plugin VISE répond à une seule question : **un mod chargé dans le jeu
peut-il échanger des paquets UDP avec une autre machine, malgré la couche
réseau de VODKA ?**

VODKA limite les sockets du jeu à `127.0.0.1` (`crates/larp-hle/src/modules/net.rs`).
Ce filtre porte sur les imports Winsock du jeu, donc un plugin devrait y
échapper. Tant que ce n'est pas mesuré, cela reste une hypothèse. Toute
l'architecture du client en dépend.

## Ce que fait le plugin

1. Il attend 5 s après le chargement, puis lit les cibles dans `nonovi-probe.ini`, à côté du plugin.
2. Il envoie 10 sondes à chaque cible, une toutes les 500 ms, depuis un thread
   séparé, et attend l'écho pendant 1 s au plus.
3. Il écrit le détail et un **VERDICT** par cible dans `nonovi-probe.log`, et les recopie dans `vise.log`.

Il n'appelle aucune native du jeu et ne modifie rien.

| Verdict | Signification | Suite |
| --- | --- | --- |
| `OK, 10/10 échos` | Le plugin sort du filtre | Le client parlera directement au serveur |
| `BLOQUÉ à l'envoi (WSAENETUNREACH)` | Le filtre de VODKA s'applique aussi aux plugins | Relais local : le plugin parle à `127.0.0.1`, un petit programme à côté du jeu relaie vers le serveur |
| `envoi possible mais aucun écho` | Le paquet part, mais rien ne revient | Vérifier `nonovi-echo`, l'adresse et le pare-feu Windows |

## Test sur un seul PC

Utilisez l'adresse IP locale du PC (par exemple `192.168.1.20`) et **pas**
`127.0.0.1`. `127.0.0.1` est toujours autorisée par VODKA et ne prouverait rien.

1. Lancez `nonovi-echo.exe`. Il affiche la ligne à copier, par exemple `target=192.168.1.20:7880`.
   Si le pare-feu Windows pose la question, autorisez les réseaux privés.
2. Copiez `nonovi-probe.asi` dans `vodka-win64\plugins\`.
3. Créez `vodka-win64\plugins\nonovi-probe.ini` contenant cette ligne `target=...`.
   Ajoutez `target=127.0.0.1:7880` sur une seconde ligne, comme témoin.
4. Lancez le jeu et attendez 15 s. Les sondes s'affichent dans la fenêtre de `nonovi-echo`.
5. Lisez `vodka-win64\plugins\nonovi-probe.log`, puis retirez le plugin.

## Compiler

Avec Visual Studio 2022 (charge « Développement Desktop en C++ ») :

```powershell
cd client\probe
cmake --preset vs2022
cmake --build --preset release
# -> build\Release\nonovi-probe.asi
```

CMake télécharge les en-têtes du SDK VISE, figés sur la version 0.9.0
installée chez les joueurs. Un SDK plus récent annoncerait une ABI que VISE
0.9.0 refuserait.
