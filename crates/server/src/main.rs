//! `nonovi-server` : branche le cœur du serveur sur un socket UDP et sert le
//! tableau de diagnostic en HTTP.

use std::net::{SocketAddr, UdpSocket};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

use clap::Parser;
use nonovi_protocol::{DEFAULT_PORT, MAX_DATAGRAM};
use nonovi_server::{Config, Server};
use nonovi_update::{is_update_datagram, Catalog};

#[derive(Parser, Debug)]
#[command(about = "Serveur de session NonoVI")]
struct Args {
    /// Adresse UDP d'écoute des joueurs.
    #[arg(long, default_value_t = SocketAddr::from(([0, 0, 0, 0], DEFAULT_PORT)))]
    bind: SocketAddr,
    /// Adresse HTTP du tableau de diagnostic. Par défaut, seulement cette machine :
    /// le tableau affiche les adresses IP des joueurs.
    #[arg(long, default_value = "127.0.0.1:7879")]
    diag: SocketAddr,
    /// Mot de passe des joueurs. Sans cette option : celui de `nonovi.ini`
    /// à côté du serveur, sinon aucun.
    #[arg(long)]
    password: Option<String>,
    #[arg(long, default_value_t = 16)]
    max_players: usize,
    /// Fréquence de diffusion des états (Hz).
    #[arg(long, default_value_t = 30)]
    rate: u16,
    /// Dossier des mises à jour servies aux lanceurs « Jouer-NonoVI » des invités
    /// (nonovi-client.asi, Jouer-NonoVI.exe). Par défaut : `maj` à côté du serveur.
    #[arg(long)]
    updates: Option<std::path::PathBuf>,
}

/// Mot de passe lu dans `nonovi.ini` à côté du programme (ligne `password=`).
/// Le kit de l'hôte y range le même mot de passe que celui du jeu : serveur
/// et bot le trouvent seuls, même lancés d'un double-clic sans option.
fn password_from_ini() -> Option<String> {
    let path = std::env::current_exe().ok()?.parent()?.join("nonovi.ini");
    let text = std::fs::read_to_string(path).ok()?;
    text.lines().find_map(|l| l.trim().strip_prefix("password=").map(|p| p.trim().to_string()))
}

const DASHBOARD: &str = include_str!("../static/dashboard.html");

fn main() -> std::io::Result<()> {
    tracing_subscriber::fmt()
        .with_env_filter(tracing_subscriber::EnvFilter::try_from_default_env().unwrap_or_else(|_| "info".into()))
        .init();
    let args = Args::parse();
    let password = args.password.or_else(password_from_ini).unwrap_or_default();
    if password.is_empty() {
        tracing::info!("aucun mot de passe : tout le monde peut rejoindre");
    } else {
        tracing::info!("mot de passe activé ({} caractères)", password.chars().count());
    }
    let cfg = Config {
        password: password.clone(),
        max_players: args.max_players,
        send_rate_hz: args.rate.clamp(1, 60),
        ..Config::default()
    };
    let tick = Duration::from_micros(1_000_000 / u64::from(cfg.send_rate_hz));
    let mut server = Server::new(cfg);

    let updates_dir = args
        .updates
        .or_else(|| Some(std::env::current_exe().ok()?.parent()?.join("maj")))
        .unwrap_or_else(|| "maj".into());
    let mut updates = Catalog::new(updates_dir, &password);
    let served = updates.refresh_all();
    if served.is_empty() {
        tracing::info!("mises à jour : rien à servir dans {}", updates.dir().display());
    }
    for line in served {
        tracing::info!("{line}");
    }

    let socket = UdpSocket::bind(args.bind)?;
    tracing::info!("joueurs : udp {}", socket.local_addr()?);
    let diag_json = Arc::new(Mutex::new(String::from("{}")));
    spawn_http(args.diag, Arc::clone(&diag_json));

    let start = Instant::now();
    let now_us = || start.elapsed().as_micros() as u64;
    let mut next_tick = Instant::now() + tick;
    let mut next_diag = Instant::now();
    let mut buf = [0u8; MAX_DATAGRAM + 1];
    loop {
        let wait = next_tick.saturating_duration_since(Instant::now()).max(Duration::from_micros(100));
        socket.set_read_timeout(Some(wait))?;
        match socket.recv_from(&mut buf) {
            Ok((len, from)) if is_update_datagram(&buf[..len]) => {
                // Lanceur d'un invité : hors session de jeu, format figé (voir nonovi-update).
                let (reply, log) = updates.handle(&buf[..len]);
                if let Some(line) = log {
                    tracing::info!("{line}");
                }
                if let Some(bytes) = reply {
                    send(&socket, from, &bytes);
                }
            }
            Ok((len, from)) => {
                for (to, bytes) in server.handle(from, &buf[..len], now_us()) {
                    send(&socket, to, &bytes);
                }
            }
            Err(e) if matches!(e.kind(), std::io::ErrorKind::WouldBlock | std::io::ErrorKind::TimedOut) => {}
            // Windows signale par ConnectionReset un ICMP « port injoignable » d'un client parti.
            Err(e) if e.kind() == std::io::ErrorKind::ConnectionReset => {}
            Err(e) => tracing::warn!("réception : {e}"),
        }
        if Instant::now() >= next_tick {
            for (to, bytes) in server.tick(now_us()) {
                send(&socket, to, &bytes);
            }
            next_tick += tick;
            if Instant::now() > next_tick + tick * 5 {
                tracing::warn!("le serveur prend du retard sur ses ticks");
                next_tick = Instant::now() + tick;
            }
        }
        if Instant::now() >= next_diag {
            if let Ok(json) = serde_json::to_string(&server.diagnostics(now_us())) {
                *diag_json.lock().unwrap() = json;
            }
            next_diag = Instant::now() + Duration::from_millis(250);
        }
    }
}

fn send(socket: &UdpSocket, to: SocketAddr, bytes: &[u8]) {
    if let Err(e) = socket.send_to(bytes, to) {
        tracing::debug!(%to, "envoi : {e}");
    }
}

fn spawn_http(addr: SocketAddr, json: Arc<Mutex<String>>) {
    let server = match tiny_http::Server::http(addr) {
        Ok(s) => s,
        Err(e) => {
            tracing::error!("tableau de diagnostic indisponible sur {addr} : {e}");
            return;
        }
    };
    tracing::info!("diagnostic : http://{addr}/");
    std::thread::spawn(move || {
        for req in server.incoming_requests() {
            let (body, ctype) = match req.url() {
                "/api/diagnostics" => (json.lock().unwrap().clone(), "application/json"),
                "/" => (DASHBOARD.to_string(), "text/html; charset=utf-8"),
                _ => {
                    let _ = req.respond(tiny_http::Response::empty(404));
                    continue;
                }
            };
            let header = tiny_http::Header::from_bytes("Content-Type", ctype).unwrap();
            let _ = req.respond(tiny_http::Response::from_string(body).with_header(header));
        }
    });
}
