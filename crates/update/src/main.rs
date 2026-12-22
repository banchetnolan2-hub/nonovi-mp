//! `Jouer-NonoVI.exe` : lanceur de l'invité.
//!
//! Posé à côté de `vodka.exe` ou de `tequila.exe`. À chaque lancement :
//! 1. lit l'adresse du serveur et le mot de passe dans `plugins\nonovi.ini` ;
//! 2. se met lui-même à jour si le serveur sert une autre version de lui-même ;
//! 3. met à jour `plugins\nonovi-client.asi` si le serveur en sert une autre ;
//! 4. ouvre le lanceur du portage présent dans ce dossier ([`GAMES`]).
//!
//! Serveur injoignable : le jeu s'ouvre quand même, avec la version actuelle.

use std::net::{SocketAddr, ToSocketAddrs, UdpSocket};
use std::path::{Path, PathBuf};
use std::process::Command;
use std::time::Duration;

use nonovi_update::{fetch, hex8, sha256, Fetch, FetchError};

const SELF_NAME: &str = "Jouer-NonoVI.exe";
const PLUGIN_NAME: &str = "nonovi-client.asi";
/// Programmes qui ouvrent le jeu, par ordre de préférence.
const GAMES: [&str; 4] = ["vodka-launcher.exe", "tequila-launcher.exe", "vodka.exe", "tequila.exe"];
/// Argument passé à la nouvelle version après une mise à jour du lanceur.
const AFTER_SELF_UPDATE: &str = "--apres-maj";

fn main() {
    println!("=== Jouer NonoVI ===");
    let after_self_update = std::env::args().any(|a| a == AFTER_SELF_UPDATE);
    let ok = run(after_self_update);
    // Le jeu est déjà ouvert (sauf erreur grave) : la fenêtre se ferme seule,
    // plus tard s'il y a un message à lire.
    if !ok {
        println!();
        println!("(cette fenetre se ferme dans 20 secondes)");
    }
    std::thread::sleep(Duration::from_secs(if ok { 3 } else { 20 }));
}

/// Renvoie `false` s'il faut laisser la fenêtre ouverte (erreur à lire).
fn run(after_self_update: bool) -> bool {
    let Some(dir) = std::env::current_exe().ok().and_then(|p| p.parent().map(Path::to_path_buf)) else {
        println!("[!] Je ne trouve pas mon propre dossier.");
        return false;
    };
    let me = std::env::current_exe().unwrap_or_else(|_| dir.join(SELF_NAME));
    let _ = std::fs::remove_file(dir.join(format!("{SELF_NAME}.old")));
    let plugins = dir.join("plugins");
    let mut clean = true;

    match read_ini(&plugins.join("nonovi.ini")) {
        None => {
            println!("[!] Pas de plugins\\nonovi.ini : relance Installer.bat. Je lance le jeu sans mise a jour.");
            clean = false;
        }
        Some((server, password)) => match connect(&server) {
            None => {
                println!("[!] Adresse du serveur illisible dans nonovi.ini : {server}");
                clean = false;
            }
            Some(mut link) => {
                println!("Serveur : {server}");
                if !after_self_update {
                    match update_self(&mut link, &password, &me) {
                        Step::Restarted => return true,
                        Step::Stop => return finish(&dir, false),
                        Step::Continue(c) => clean &= c,
                    }
                }
                clean &= update_plugin(&mut link, &password, &plugins.join(PLUGIN_NAME));
            }
        },
    }
    finish(&dir, clean)
}

enum Step {
    Restarted,
    Stop,
    Continue(bool),
}

fn update_self(link: &mut (UdpSocket, SocketAddr), password: &str, me: &Path) -> Step {
    let local = std::fs::read(me).ok().map(|d| sha256(&d));
    match fetch(link, SELF_NAME, password, local, |_, _| {}) {
        Ok(Fetch::New(data)) => {
            println!("Nouvelle version du lanceur : installation...");
            let new = me.with_extension("exe.new");
            let old = me.with_extension("exe.old");
            // Windows permet de renommer un programme en cours d'exécution, pas de l'écraser.
            let swapped = std::fs::write(&new, &data)
                .and_then(|_| std::fs::set_permissions(&new, std::fs::metadata(me)?.permissions()))
                .and_then(|_| std::fs::rename(me, &old))
                .and_then(|_| std::fs::rename(&new, me).inspect_err(|_| drop(std::fs::rename(&old, me))));
            match swapped {
                Ok(()) => match Command::new(me).arg(AFTER_SELF_UPDATE).spawn() {
                    Ok(_) => Step::Restarted,
                    Err(e) => {
                        println!("[!] Nouveau lanceur installe mais impossible a ouvrir ({e}). Relance-le.");
                        Step::Stop
                    }
                },
                Err(e) => {
                    let _ = std::fs::remove_file(&new);
                    println!("[!] Mise a jour du lanceur impossible ({e}). Je continue avec celui-ci.");
                    Step::Continue(false)
                }
            }
        }
        Ok(_) => Step::Continue(true),
        Err(FetchError::NoAnswer) => {
            println!("[!] Le serveur ne repond pas (il n'est pas encore lance ?).");
            println!("    Je lance le jeu avec la version actuelle.");
            Step::Continue(false)
        }
        Err(e) => Step::Continue(report(e)),
    }
}

fn update_plugin(link: &mut (UdpSocket, SocketAddr), password: &str, asi: &Path) -> bool {
    let local = std::fs::read(asi).ok().map(|d| sha256(&d));
    let mut shown = 0;
    let got = fetch(link, PLUGIN_NAME, password, local, |done, total| {
        let pct = done * 100 / total.max(1);
        if pct >= shown + 10 || done == total {
            println!("  telechargement : {pct} %");
            shown = pct;
        }
    });
    match got {
        Ok(Fetch::UpToDate) => {
            println!("Plugin NonoVI : deja a jour.");
            true
        }
        Ok(Fetch::NotServed) => {
            println!("Plugin NonoVI : le serveur n'en propose pas, je garde le mien.");
            true
        }
        Ok(Fetch::New(data)) => {
            let tmp = asi.with_extension("asi.tmp");
            match std::fs::write(&tmp, &data).and_then(|_| std::fs::rename(&tmp, asi)) {
                Ok(()) => {
                    println!("Plugin NonoVI : mis a jour ({}).", hex8(&sha256(&data)));
                    true
                }
                Err(e) => {
                    let _ = std::fs::remove_file(&tmp);
                    println!("[!] Impossible de remplacer le plugin ({e}).");
                    println!("    Le jeu est peut-etre deja ouvert : ferme-le et relance Jouer NonoVI.");
                    false
                }
            }
        }
        Err(FetchError::NoAnswer) => false, // déjà signalé par le lanceur
        Err(e) => report(e),
    }
}

fn report(e: FetchError) -> bool {
    match e {
        FetchError::NoAnswer => println!("[!] Le serveur ne repond pas."),
        FetchError::BadSignature => {
            println!("[!] Fichier refuse : le mot de passe de nonovi.ini n'est pas celui du serveur.");
        }
        FetchError::Incomplete => println!("[!] Telechargement interrompu : je garde la version actuelle."),
    }
    false
}

fn finish(dir: &Path, clean: bool) -> bool {
    let game = GAMES.iter().map(|n| dir.join(n)).find(|p| p.exists());
    let Some(game) = game else {
        println!("[!] Ni VODKA ni Tequila ici : Jouer-NonoVI.exe doit etre a cote de vodka.exe ou tequila.exe.");
        return false;
    };
    println!("Ouverture de {}...", game.file_name().unwrap_or_default().to_string_lossy());
    match Command::new(&game).current_dir(dir).spawn() {
        Ok(_) => clean,
        Err(e) => {
            println!("[!] Impossible d'ouvrir le jeu : {e}");
            false
        }
    }
}

/// `server=` et `password=` de nonovi.ini.
fn read_ini(path: &PathBuf) -> Option<(String, String)> {
    let text = std::fs::read_to_string(path).ok()?;
    let get = |key: &str| {
        text.lines().find_map(|l| l.trim().strip_prefix(key).map(|v| v.trim().to_string())).unwrap_or_default()
    };
    let server = get("server=");
    (!server.is_empty()).then(|| (server, get("password=")))
}

fn connect(server: &str) -> Option<(UdpSocket, SocketAddr)> {
    let with_port = if server.contains(':') { server.to_string() } else { format!("{server}:7878") };
    let addr = with_port.to_socket_addrs().ok()?.find(SocketAddr::is_ipv4)?;
    let socket = UdpSocket::bind("0.0.0.0:0").ok()?;
    Some((socket, addr))
}
