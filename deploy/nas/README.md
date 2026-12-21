# Serveur NonoVI sur un NAS

Le serveur NonoVI est un petit programme sans le jeu : il garde l'état de la
partie et le relaie entre les joueurs. Il peut donc tourner 24 h/24 sur un
NAS, sans PC allumé. Ce sont toujours les jeux des joueurs qui font bouger le
monde.

## Construire le programme Linux

```sh
rustup target add x86_64-unknown-linux-musl
cargo build --release --target x86_64-unknown-linux-musl -p nonovi-server
```

Le programme `target/x86_64-unknown-linux-musl/release/nonovi-server` est
statique : il tourne sur n'importe quel Linux x86_64, ici dans l'image
`alpine:3.20` (voir `docker-compose.yml`).

## Dossier du projet sur le NAS

```
nonovi/
  docker-compose.yml
  nonovi-server        programme Linux
  nonovi.ini           password=<mot de passe des joueurs>
  maj/                 nonovi-client.asi, Jouer-NonoVI.exe (mises à jour servies)
```

Ports : 7878/udp pour les joueurs (redirigé dans la box vers le NAS),
7879/tcp pour le tableau de diagnostic (réseau local seulement).

Testé : le programme statique démarre, sert les joueurs et les mises à jour
(mêmes tests que la version Windows). Pas encore essayé sur le NAS de Nolan.
