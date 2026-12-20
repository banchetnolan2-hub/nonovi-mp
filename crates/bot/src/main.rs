//! `nonovi-bot` : lance des joueurs simulés contre un vrai serveur.
//!
//! Chaque bot possède un personnage immobile au centre de son cercle et un
//! véhicule qui tourne autour à vitesse constante. Une perte et une latence
//! artificielles peuvent être ajoutées à l'envoi et à la réception, pour
//! reproduire une mauvaise connexion sur une seule machine.

use std::collections::VecDeque;
use std::net::{SocketAddr, UdpSocket};
use std::time::{Duration, Instant};

use clap::Parser;
use nonovi_bot::trajectory::Circle;
use nonovi_bot::{Client, Event};
use nonovi_protocol::{EntityKind, DEFAULT_PORT, MAX_DATAGRAM};
use rand::Rng;

#[derive(Parser, Debug)]
#[command(about = "Joueurs simulés NonoVI")]
struct Args {
    #[arg(long, default_value_t = SocketAddr::from(([127, 0, 0, 1], DEFAULT_PORT)))]
    server: SocketAddr,
    #[arg(long, default_value_t = 2)]
    count: usize,
    #[arg(long, default_value = "")]
    password: String,
    /// Durée de la session en secondes (0 = sans fin).
    #[arg(long, default_value_t = 30)]
    seconds: u64,
    /// Perte artificielle, de 0 à 1, appliquée dans chaque sens.
    #[arg(long, default_value_t = 0.0)]
    loss: f64,
    /// Latence artificielle ajoutée dans chaque sens (ms).
    #[arg(long, default_value_t = 0)]
    latency_ms: u64,
}

struct Bot {
    socket: UdpSocket,
    client: Client,
    circle: Circle,
    vehicle: Option<u32>,
    player: Option<u32>,
    /// Datagrammes retenus pour simuler la latence : (heure de livraison, entrant ?, octets).
    delayed: VecDeque<(Instant, bool, Vec<u8>)>,
}

fn main() -> std::io::Result<()> {
    tracing_subscriber::fmt().with_env_filter("info").init();
    let args = Args::parse();
    let start = Instant::now();
    let mut bots = Vec::new();
    for i in 0..args.count {
        let socket = UdpSocket::bind("0.0.0.0:0")?;
        socket.set_nonblocking(true)?;
        bots.push(Bot {
            socket,
            client: Client::new(&format!("bot{}", i + 1), &args.password),
            circle: Circle {
                center: [60.0 * i as f32, 0.0, 30.0],
                radius: 25.0 + 5.0 * i as f32,
                speed: 15.0 + 5.0 * i as f32,
            },
            vehicle: None,
            player: None,
            delayed: VecDeque::new(),
        });
    }
    let mut rng = rand::thread_rng();
    let latency = Duration::from_millis(args.latency_ms);
    let frame = Duration::from_micros(16_667);
    let mut last_print = Instant::now();
    let mut buf = [0u8; MAX_DATAGRAM + 1];
    loop {
        let now = Instant::now();
        if args.seconds > 0 && now - start > Duration::from_secs(args.seconds) {
            break;
        }
        let local_us = (now - start).as_micros() as u64;
        let t = local_us as f64 / 1e6;
        for b in &mut bots {
            while let Ok((len, _)) = b.socket.recv_from(&mut buf) {
                if !rng.gen_bool(args.loss) {
                    b.delayed.push_back((now + latency, true, buf[..len].to_vec()));
                }
            }
            if b.client.is_connected() && b.vehicle.is_none() {
                b.player = Some(b.client.spawn(EntityKind::Player, 1));
                b.vehicle = Some(b.client.spawn(EntityKind::Vehicle, 2));
            }
            if let (Some(v), Some(p)) = (b.vehicle, b.player) {
                let (pos, rot, vel) = b.circle.at(t);
                b.client.set_owned_state(v, pos, rot, vel);
                b.client.set_owned_state(p, b.circle.center, [0.0; 3], [0.0; 3]);
            }
            b.client.step_puppets(local_us, frame.as_secs_f32());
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
                    Event::Refused(r) => tracing::error!("{} refusé : {r:?}", b.client.name),
                    Event::Rejected(w) => tracing::warn!("{} rejeté : {w}", b.client.name),
                    Event::Connected(id) => tracing::info!("{} connecté (#{id})", b.client.name),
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
