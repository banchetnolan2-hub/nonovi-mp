# NonoVI sur Tequila

[Tequila](https://github.com/recompdev/tequila) (GPL-3) est un dérivé de VODKA.
Le client NonoVI y est le même fichier `nonovi-client.asi` que sur VODKA, et le
serveur ne dépend pas du portage.

| Fichier | Où le mettre |
|---|---|
| VISE 0.9.0 (paquet Windows officiel) | à côté de `tequila.exe` |
| `nonovi-client.asi`, `nonovi.ini` | `tequila-win64\plugins\` |
| `nonovi-pnj.luau` (test) | `tequila-win64\scripts\` |
| `nonovi-tequila.dll` | `tequila-win64\mods\` |

`nonovi-tequila.dll` ne contient aucun code utile : sa présence fait couper à
Tequila ses accroches CPU, incompatibles avec la plupart des mods ASI (voir
l'en-tête de `nonovi-tequila.c`).

Construction (MinGW-w64) :

```sh
x86_64-w64-mingw32-gcc -Wall -Wextra -Werror -Os -s -shared -nostdlib \
    -Wl,-e,DllMain -o nonovi-tequila.dll nonovi-tequila.c
```

Ne télécharger Tequila que depuis les versions du dépôt ci-dessus, et comparer
l'empreinte avec son `SHA256SUMS.txt` : de faux dépôts existent.

Pour revenir en arrière : lancer `vodka-launcher.exe`, l'installation VODKA
n'est pas modifiée.
