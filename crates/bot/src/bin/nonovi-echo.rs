//! `nonovi-echo` : renvoie tel quel chaque datagramme UDP reçu.
//!
//! Sert de cible au plugin `nonovi-probe` : si le plugin, chargé dans le jeu,
//! reçoit l'écho, alors un mod peut communiquer avec une autre machine malgré
//! la couche réseau de VODKA.

use std::net::{IpAddr, Ipv4Addr, SocketAddr, UdpSocket};

use clap::Parser;

#[derive(Parser, Debug)]
#[command(about = "Écho UDP pour tester le réseau depuis le jeu")]
struct Args {
    #[arg(long, default_value_t = SocketAddr::from(([0, 0, 0, 0], 7880)))]
    bind: SocketAddr,
}

/// Adresse IP locale utilisée pour sortir vers Internet. Aucun paquet n'est
/// envoyé : `connect` sur un socket UDP ne fait que choisir la route.
fn local_ip() -> Option<IpAddr> {
    let s = UdpSocket::bind((Ipv4Addr::UNSPECIFIED, 0)).ok()?;
    s.connect((Ipv4Addr::new(192, 0, 2, 1), 9)).ok()?;
    s.local_addr().ok().map(|a| a.ip())
}

fn main() -> std::io::Result<()> {
    let args = Args::parse();
    let socket = UdpSocket::bind(args.bind)?;
    let port = socket.local_addr()?.port();
    println!("nonovi-echo écoute sur udp {}", socket.local_addr()?);
    match local_ip() {
        Some(ip) => println!("Dans nonovi-probe.ini, utilisez : target={ip}:{port}"),
        None => println!("Adresse IP locale introuvable : utilisez celle affichée par « ipconfig »."),
    }
    println!("En attente des sondes (Ctrl+C pour quitter)...");
    let mut buf = [0u8; 1500];
    let mut count = 0u64;
    loop {
        match socket.recv_from(&mut buf) {
            Ok((len, from)) => {
                count += 1;
                let text = String::from_utf8_lossy(&buf[..len]);
                println!("#{count} de {from} : {text}");
                if let Err(e) = socket.send_to(&buf[..len], from) {
                    println!("  réponse impossible : {e}");
                }
            }
            // Windows signale ainsi un ICMP « port injoignable » reçu après un envoi.
            Err(e) if e.kind() == std::io::ErrorKind::ConnectionReset => {}
            Err(e) => println!("réception : {e}"),
        }
    }
}
