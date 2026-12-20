//! [`Client`] branché sur un vrai socket UDP non bloquant.

use std::io;
use std::net::{SocketAddr, ToSocketAddrs, UdpSocket};
use std::time::Instant;

use nonovi_protocol::MAX_DATAGRAM;

use crate::Client;

pub struct UdpClient {
    socket: UdpSocket,
    server: SocketAddr,
    start: Instant,
    pub client: Client,
    /// Erreurs d'envoi ou de réception depuis le démarrage (diagnostic).
    pub io_errors: u64,
}

impl UdpClient {
    /// `server` : « adresse:port » ou « nom:port ».
    pub fn connect(server: &str, name: &str, password: &str) -> io::Result<Self> {
        let server = server
            .to_socket_addrs()?
            .find(SocketAddr::is_ipv4)
            .ok_or_else(|| io::Error::new(io::ErrorKind::NotFound, "adresse du serveur introuvable"))?;
        let socket = UdpSocket::bind(("0.0.0.0", 0))?;
        socket.set_nonblocking(true)?;
        Ok(Self { socket, server, start: Instant::now(), client: Client::new(name, password), io_errors: 0 })
    }

    /// Microsecondes depuis la création : l'horloge locale du client.
    pub fn now_us(&self) -> u64 {
        self.start.elapsed().as_micros() as u64
    }

    /// Lit tous les datagrammes en attente, puis envoie ce que le client a à
    /// envoyer. À appeler une fois par image, sans jamais bloquer.
    pub fn pump(&mut self) -> u64 {
        let mut buf = [0u8; MAX_DATAGRAM + 1];
        loop {
            match self.socket.recv_from(&mut buf) {
                Ok((len, from)) if from == self.server => {
                    let now = self.now_us();
                    self.client.handle(&buf[..len], now);
                }
                Ok(_) => {} // datagramme d'un inconnu : ignoré
                Err(e) if e.kind() == io::ErrorKind::WouldBlock => break,
                // Windows : ICMP « port injoignable » (serveur arrêté). Le délai d'expiration s'en chargera.
                Err(e) if e.kind() == io::ErrorKind::ConnectionReset => continue,
                Err(_) => {
                    self.io_errors += 1;
                    break;
                }
            }
        }
        let now = self.now_us();
        for bytes in self.client.tick(now) {
            if self.socket.send_to(&bytes, self.server).is_err() {
                self.io_errors += 1;
            }
        }
        now
    }

    /// Annonce le départ au serveur (sans garantie : le délai d'expiration prend le relais).
    pub fn disconnect(&mut self) {
        let bye = self.client.disconnect();
        for _ in 0..3 {
            let _ = self.socket.send_to(&bye, self.server);
        }
    }
}
