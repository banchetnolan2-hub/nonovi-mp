//! `nonovi-bot` : lance des joueurs simulés contre un vrai serveur.
//!
//! Chaque bot possède un personnage immobile au centre de son cercle et un
//! véhicule qui tourne autour à vitesse constante. Une perte et une latence
//! artificielles peuvent être ajoutées à l'envoi et à la réception, pour
//! reproduire une mauvaise connexion sur une seule machine.
//!
//! Avec `--follow`, les bots attendent qu'un joueur humain (nom ne commençant
//! pas par « bot ») soit dans la partie, puis tournent autour de l'endroit où
//! il se trouve, avec de vrais modèles du jeu : on peut ainsi tester le plugin
//! seul, en regardant les copies des bots dans son propre jeu.

use std::collections::{HashMap, VecDeque};
use std::net::{SocketAddr, UdpSocket};
use std::time::{Duration, Instant};

use clap::Parser;
use nonovi_bot::trajectory::Circle;
use nonovi_bot::{Client, Event};
use nonovi_protocol::{ClientId, EntityKind, VehicleInfo, DEFAULT_PORT, MAX_DATAGRAM};
use rand::Rng;

#[derive(Parser, Debug)]
#[command(about = "Joueurs simulés NonoVI")]
struct Args {
    #[arg(long, default_value_t = SocketAddr::from(([127, 0, 0, 1], DEFAULT_PORT)))]
    server: SocketAddr,
    #[arg(long, default_value_t = 2)]
    count: usize,
    /// Mot de passe du serveur. Sans cette option : celui de `nonovi.ini`
    /// à côté du bot, sinon aucun.
    #[arg(long)]
    password: Option<String>,
    /// Durée de la session en secondes (0 = sans fin).
    #[arg(long, default_value_t = 30)]
    seconds: u64,
    /// Perte artificielle, de 0 à 1, appliquée dans chaque sens.
    #[arg(long, default_value_t = 0.0)]
    loss: f64,
    /// Latence artificielle ajoutée dans chaque sens (ms).
    #[arg(long, default_value_t = 0)]
    latency_ms: u64,
    /// Tourner autour du premier joueur humain au lieu de l'origine du monde.
    #[arg(long)]
    follow: bool,
    /// Vitesse des véhicules (m/s). Par défaut 15, 20, 25… ; 10 avec --follow.
    #[arg(long)]
    speed: Option<f32>,
    /// Modèle des véhicules (hachage 64 bits du jeu). Par défaut : la berline
    /// de l'exemple de la documentation VISE.
    #[arg(long, value_parser = parse_hash, default_value = "0xBF0A70C52349C98F")]
    vehicle_model: u64,
    /// Modèle des personnages. Par défaut : celui du joueur suivi.
    #[arg(long, value_parser = parse_hash)]
    ped_model: Option<u64>,
    /// Avec --follow : distance (m) entre le joueur suivi et le premier véhicule ;
    /// les suivants sont 8 m plus loin chacun.
    #[arg(long, default_value_t = 20.0)]
    radius: f32,
    /// Avec --follow : si un bot est l'hôte (lancé avant le jeu), il partage aussi
    /// ce nombre de voitures du « trafic », qui tournent plus loin. Sert à tester
    /// le monde de l'hôte côté invité.
    #[arg(long, default_value_t = 0)]
    traffic: usize,
    /// Les personnages marchent à côté au lieu de conduire.
    #[arg(long)]
    walk: bool,
    /// Avec --follow : tourner en rond près du joueur (ancien comportement)
    /// au lieu de rouler derrière lui sur sa vraie trajectoire.
    #[arg(long)]
    circle: bool,
}

/// Lancé d'un double-clic (aucune option) : mode « test seul », le même que
/// `Tester-avec-bot.bat`. Sans ça, le mode par défaut (2 bots, 30 s, modèles
/// factices 1 et 2) n'est utile qu'aux tests et rien n'apparaît en jeu.
fn args_or_solo_test() -> Args {
    if std::env::args_os().len() > 1 {
        return Args::parse();
    }
    println!("Bot NonoVI (test seul) : 1 bot roule derriere toi en jeu. Ferme cette fenetre pour l'arreter.");
    solo_test_args()
}

fn solo_test_args() -> Args {
    Args::parse_from(["nonovi-bot", "--follow", "--count", "1", "--seconds", "0"])
}

/// Mot de passe lu dans `nonovi.ini` à côté du programme (ligne `password=`).
/// Le kit de l'hôte y range le même mot de passe que celui du jeu : serveur
/// et bot le trouvent seuls, même lancés d'un double-clic sans option.
fn password_from_ini() -> Option<String> {
    let path = std::env::current_exe().ok()?.parent()?.join("nonovi.ini");
    let text = std::fs::read_to_string(path).ok()?;
    text.lines().find_map(|l| l.trim().strip_prefix("password=").map(|p| p.trim().to_string()))
}

fn parse_hash(s: &str) -> Result<u64, String> {
    let t = s.trim();
    let r = match t.strip_prefix("0x").or_else(|| t.strip_prefix("0X")) {
        Some(hex) => u64::from_str_radix(hex, 16),
        None => t.parse(),
    };
    r.map_err(|e| format!("hachage invalide « {s} » : {e}"))
}

/// Distance au-delà de laquelle les bots rejoignent le joueur suivi.
const REANCHOR_M: f32 = 150.0;

struct Bot {
    socket: UdpSocket,
    client: Client,
    circle: Circle,
    vehicle: Option<u32>,
    player: Option<u32>,
    driver_sent: bool,
    /// Voitures du trafic partagées par ce bot s'il est l'hôte.
    traffic: Vec<(u32, Circle)>,
    /// Datagrammes retenus pour simuler la latence : (heure de livraison, entrant ?, octets).
    delayed: VecDeque<(Instant, bool, Vec<u8>)>,
}

fn main() -> std::io::Result<()> {
    tracing_subscriber::fmt().with_env_filter("info").init();
    let args = args_or_solo_test();
    let password = args.password.clone().or_else(password_from_ini).unwrap_or_default();
    let start = Instant::now();
    let mut bots = Vec::new();
    for i in 0..args.count {
        let socket = UdpSocket::bind("0.0.0.0:0")?;
        socket.set_nonblocking(true)?;
        bots.push(Bot {
            socket,
            client: Client::new(&format!("bot{}", i + 1), &password),
            circle: Circle {
                center: [60.0 * i as f32, 0.0, 30.0],
                radius: 25.0 + 5.0 * i as f32,
                speed: args.speed.unwrap_or(if args.follow { 10.0 } else { 15.0 + 5.0 * i as f32 }),
            },
            vehicle: None,
            player: None,
            driver_sent: false,
            traffic: Vec::new(),
            delayed: VecDeque::new(),
        });
    }
    let mut rng = rand::thread_rng();
    let latency = Duration::from_millis(args.latency_ms);
    let frame = Duration::from_micros(16_667);
    let mut last_print = Instant::now();
    let mut buf = [0u8; MAX_DATAGRAM + 1];
    let mut names: HashMap<ClientId, String> = HashMap::new();
    let mut anchor: Option<[f32; 3]> = None;
    let mut history: VecDeque<Pose> = VecDeque::new();
    let mut human_model = None;
    loop {
        let now = Instant::now();
        if args.seconds > 0 && now - start > Duration::from_secs(args.seconds) {
            break;
        }
        let local_us = (now - start).as_micros() as u64;
        let t = local_us as f64 / 1e6;
        if args.follow {
            if let Some((pos, model)) = find_human(&bots[0].client, &names) {
                human_model = Some(model);
                let far = anchor.is_none_or(|a| nonovi_sync::dist(a, pos) > REANCHOR_M);
                if far {
                    tracing::info!(
                        "joueur suivi en ({:.0}, {:.0}, {:.0}) : les bots tournent autour",
                        pos[0],
                        pos[1],
                        pos[2]
                    );
                    anchor = Some(pos);
                    for (i, b) in bots.iter_mut().enumerate() {
                        b.circle.center = [pos[0], pos[1], pos[2]];
                        b.circle.radius = args.radius + 8.0 * i as f32;
                    }
                }
            }
        }
        if args.follow {
            record_human(&bots[0].client, &names, local_us, &mut history);
        }
        let ready = !args.follow || anchor.is_some();
        for (i, b) in bots.iter_mut().enumerate() {
            while let Ok((len, _)) = b.socket.recv_from(&mut buf) {
                if !rng.gen_bool(args.loss) {
                    b.delayed.push_back((now + latency, true, buf[..len].to_vec()));
                }
            }
            if b.client.is_connected() && b.vehicle.is_none() && ready {
                let (ped, veh) = if args.follow {
                    (args.ped_model.or(human_model).unwrap_or(1), args.vehicle_model)
                } else {
                    (1, 2)
                };
                b.player = Some(b.client.spawn(EntityKind::Player, ped));
                b.vehicle = Some(b.client.spawn(EntityKind::Vehicle, veh));
                if args.follow && b.client.is_host() {
                    let c = b.circle.center;
                    for k in 0..args.traffic {
                        let circle = Circle { center: c, radius: 45.0 + 12.0 * k as f32, speed: 12.0 };
                        b.traffic.push((b.client.spawn(EntityKind::Ambient, veh), circle));
                    }
                    if args.traffic > 0 {
                        tracing::info!("{} est l'hôte : {} voitures du trafic partagées", b.client.name, args.traffic);
                    }
                }
            }
            for (r, circle) in &b.traffic {
                let (pos, rot, vel) = circle.at(t);
                b.client.set_owned_state(*r, pos, rot, vel);
            }
            if let (Some(v), Some(p)) = (b.vehicle, b.player) {
                let trail = if args.follow && !args.walk && !args.circle { human_trail(&history, i) } else { None };
                let (pos, rot, vel) = trail.unwrap_or_else(|| b.circle.at(t));
                b.client.set_owned_state(v, pos, rot, vel);
                if args.follow && !args.walk {
                    // Au volant : le personnage suit le véhicule, et le serveur sait qui conduit.
                    b.client.set_owned_state(p, pos, rot, vel);
                    if let (false, Some(net_id), Some(id)) = (b.driver_sent, b.client.net_id(v), b.client.id) {
                        b.client
                            .update_vehicle(net_id, VehicleInfo { seats: vec![Some(id)], ..VehicleInfo::default() });
                        b.driver_sent = true;
                    }
                } else if args.follow {
                    // À pied : petit cercle au pas, à quelques mètres du joueur suivi.
                    let c = b.circle.center;
                    let walk = Circle { center: [c[0] - 5.0 - 3.0 * i as f32, c[1], c[2]], radius: 3.0, speed: 1.4 };
                    let (wp, wr, wv) = walk.at(t);
                    b.client.set_owned_state(p, wp, wr, wv);
                } else {
                    b.client.set_owned_state(p, b.circle.center, [0.0; 3], [0.0; 3]);
                }
            }
            b.client.step_puppets(local_us, frame.as_secs_f32());
            if b.client.link_lost(local_us) {
                // Session perdue : nouveau port, nouvelle session, tout est repartagé.
                if let Ok(sock) = UdpSocket::bind(("0.0.0.0", 0)).and_then(|s| s.set_nonblocking(true).map(|_| s)) {
                    tracing::warn!("{} : plus de réponse du serveur, reconnexion", b.client.name);
                    b.socket = sock;
                    b.client = b.client.fresh_session();
                    b.vehicle = None;
                    b.player = None;
                    b.driver_sent = false;
                    b.traffic.clear();
                    b.delayed.clear();
                }
            }
            for bytes in b.client.tick(local_us) {
                if !rng.gen_bool(args.loss) {
                    b.delayed.push_back((now + latency, false, bytes));
                }
            }
            while b.delayed.front().is_some_and(|(at, ..)| *at <= now) {
                let (_, incoming, bytes) = b.delayed.pop_front().unwrap();
                if incoming {
                    b.client.handle(&bytes, local_us);
                } else {
                    let _ = b.socket.send_to(&bytes, args.server);
                }
            }
            for e in b.client.events.drain(..) {
                match e {
                    Event::Refused(r) => tracing::error!(
                        "{} refusé : {r:?}{}",
                        b.client.name,
                        match r {
                            nonovi_protocol::RefuseReason::WrongPassword =>
                                " (mot de passe différent de celui du serveur : lancez le serveur avec Lancer-serveur.bat)",
                            nonovi_protocol::RefuseReason::WrongProtocol =>
                                " (serveur d'une autre version : fermez les anciens serveurs)",
                            _ => "",
                        }
                    ),
                    Event::Rejected(w) => tracing::warn!("{} rejeté : {w}", b.client.name),
                    Event::Connected(id) => tracing::info!("{} connecté (#{id})", b.client.name),
                    Event::PlayerJoined(id, name) => {
                        names.insert(id, name);
                    }
                    _ => {}
                }
            }
        }
        if last_print.elapsed() >= Duration::from_secs(5) {
            last_print = Instant::now();
            for b in &bots {
                tracing::info!(
                    "{} : ping {:.0} ms, délai {:.0} ms, {} copies",
                    b.client.name,
                    b.client.clock.last_rtt_us().unwrap_or(0) as f64 / 1000.0,
                    b.client.jitter.delay_us() as f64 / 1000.0,
                    b.client.remotes.len()
                );
            }
        }
        std::thread::sleep(frame.saturating_sub(now.elapsed()));
    }
    for b in &mut bots {
        let bye = b.client.disconnect();
        let _ = b.socket.send_to(&bye, args.server);
    }
    Ok(())
}

/// Position et modèle du personnage du premier joueur humain vu par `c`.
/// Pose du joueur humain : (heure, position, rotation, vitesse).
type Pose = (u64, [f32; 3], [f32; 3], [f32; 3]);

/// Avec --follow : le bot roule derrière le joueur humain, sur la trajectoire
/// qu'il a suivie 1,5 s plus tôt (1 s de plus par bot), et s'arrête à quelques
/// mètres derrière lui quand il s'arrête. C'est ce que ferait un ami qui suit :
/// on voit ainsi la vraie fluidité d'une copie, pas un cercle qui saute.
fn human_trail(history: &VecDeque<Pose>, i: usize) -> Option<([f32; 3], [f32; 3], [f32; 3])> {
    let &(now, here, here_rot, _) = history.back()?;
    let behind = 1_500_000 + 1_000_000 * i as u64;
    let target = now.saturating_sub(behind);
    let past = history.iter().find(|p| p.0 >= target).unwrap_or(history.front()?);
    let gap = 6.0 + 4.0 * i as f32;
    let d = nonovi_sync::dist(past.1, here);
    if d >= gap {
        return Some((past.1, past.2, past.3));
    }
    // Trop près (joueur lent ou arrêté) : on reste à `gap` mètres derrière lui.
    let dir = if d > 0.1 {
        std::array::from_fn(|k| (past.1[k] - here[k]) / d)
    } else {
        let yaw = here_rot[2].to_radians();
        [yaw.sin(), -yaw.cos(), 0.0]
    };
    Some((std::array::from_fn(|k| here[k] + dir[k] * gap), here_rot, [0.0; 3]))
}

/// Ajoute la pose actuelle du joueur humain (vue par le premier bot) à l'historique.
fn record_human(c: &Client, names: &HashMap<ClientId, String>, local_us: u64, history: &mut VecDeque<Pose>) {
    let Some(r) = c.remotes.values().find(|r| {
        r.kind == EntityKind::Player && r.owner.and_then(|o| names.get(&o)).is_some_and(|n| !n.starts_with("bot"))
    }) else {
        return;
    };
    let t = c.render_time(local_us);
    if let Some(s) = r.buffer.sample(t) {
        if history.back().is_none_or(|p| t > p.0) {
            history.push_back((t, s.pos, s.rot, s.vel));
        }
    }
    while history.front().is_some_and(|p| t.saturating_sub(p.0) > 10_000_000) {
        history.pop_front();
    }
}

fn find_human(c: &Client, names: &HashMap<ClientId, String>) -> Option<([f32; 3], u64)> {
    c.remotes.values().find_map(|r| {
        let owner = r.owner?;
        let human = names.get(&owner).is_some_and(|n| !n.starts_with("bot"));
        (human && r.kind == EntityKind::Player).then_some(())?;
        Some((r.puppet?.pos, r.model))
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn double_click_runs_the_solo_test() {
        let a = solo_test_args();
        assert!(a.follow);
        assert_eq!(a.count, 1);
        assert_eq!(a.seconds, 0);
        assert!(!a.walk && !a.circle);
    }

    fn line(speed: f32, secs: u64) -> VecDeque<Pose> {
        (0..=secs * 30)
            .map(|k| {
                let t = k as f32 / 30.0;
                ((t * 1e6) as u64, [speed * t, 0.0, 0.0], [0.0, 0.0, -90.0], [speed, 0.0, 0.0])
            })
            .collect()
    }

    #[test]
    fn trail_follows_the_path_1_5_s_behind() {
        let h = line(10.0, 5);
        let (pos, _, vel) = human_trail(&h, 0).unwrap();
        assert!((pos[0] - 35.0).abs() < 0.5, "15 m derrière à 10 m/s : {pos:?}");
        assert_eq!(vel, [10.0, 0.0, 0.0]);
    }

    #[test]
    fn trail_stops_behind_a_stopped_player() {
        let mut h = line(10.0, 2);
        let last = *h.back().unwrap();
        for k in 1..=90 {
            h.push_back((last.0 + k * 33_333, last.1, last.2, [0.0; 3]));
        }
        let (pos, _, vel) = human_trail(&h, 0).unwrap();
        let d = nonovi_sync::dist(pos, last.1);
        assert!((d - 6.0).abs() < 0.01, "6 m derrière : {d}");
        assert!(pos[0] < last.1[0], "derrière, pas devant");
        assert_eq!(vel, [0.0; 3]);
    }
}
