//! Mises à jour automatiques par le serveur de l'hôte.
//!
//! Le serveur NonoVI sert, sur son port UDP habituel, les fichiers posés dans
//! son dossier `maj` (la dernière version du plugin et du lanceur). Le lanceur
//! `Jouer-NonoVI.exe` de l'invité les compare aux siens, télécharge ce qui a
//! changé, vérifie, remplace, puis ouvre le jeu. Ni site web, ni port en plus.
//!
//! Le format est volontairement **indépendant du protocole de jeu** et figé :
//! un lanceur ancien doit toujours savoir récupérer une version récente, même
//! après un changement de `PROTOCOL_VERSION`. Chaque datagramme commence par
//! [`MAGIC`] ; le serveur les reconnaît avant de décoder un paquet de jeu.
//!
//! Sécurité :
//! - liste fermée de noms ([`SERVED_FILES`]) : aucun chemin n'est accepté ;
//! - empreinte SHA-256 de tout le fichier, vérifiée après téléchargement ;
//! - signature HMAC-SHA256 de (nom, taille, empreinte) avec le mot de passe de
//!   la partie : sans le mot de passe, personne ne peut faire passer un autre
//!   fichier pour celui de l'hôte ;
//! - chaque requête est bourrée à [`REQUEST_LEN`] octets, plus que la plus
//!   grosse réponse : le serveur ne peut pas servir d'amplificateur d'attaque.

use std::collections::HashMap;
use std::path::{Path, PathBuf};
use std::time::{Duration, Instant, SystemTime};

use sha2::{Digest, Sha256};

/// Début de chaque datagramme de mise à jour (version 1 du format).
pub const MAGIC: &[u8; 6] = b"NVMAJ\x01";
/// Octets de fichier par morceau.
pub const CHUNK: usize = 1024;
/// Taille de chaque requête (bourrage compris) : plus que toute réponse.
pub const REQUEST_LEN: usize = 1100;
/// Les seuls fichiers que le serveur accepte de servir.
pub const SERVED_FILES: [&str; 2] = ["nonovi-client.asi", "Jouer-NonoVI.exe"];
/// Taille maximale d'un fichier servi (le plugin fait ~2,4 Mo).
pub const MAX_FILE: usize = 64 * 1024 * 1024;

const OP_INFO: u8 = 0x01;
const OP_CHUNK: u8 = 0x02;
const OP_INFO_REPLY: u8 = 0x81;
const OP_CHUNK_REPLY: u8 = 0x82;

pub type Sha = [u8; 32];

pub fn sha256(data: &[u8]) -> Sha {
    Sha256::digest(data).into()
}

/// HMAC-SHA256 (RFC 2104).
pub fn hmac(key: &[u8], msg: &[u8]) -> Sha {
    let mut k = [0u8; 64];
    if key.len() > 64 {
        k[..32].copy_from_slice(&sha256(key));
    } else {
        k[..key.len()].copy_from_slice(key);
    }
    let mut inner = Sha256::new();
    inner.update(k.map(|b| b ^ 0x36));
    inner.update(msg);
    let mut outer = Sha256::new();
    outer.update(k.map(|b| b ^ 0x5c));
    outer.update(inner.finalize());
    outer.finalize().into()
}

/// Signature d'une version : (nom, taille, empreinte) avec le mot de passe.
pub fn sign(password: &str, name: &str, size: u32, sha: &Sha) -> Sha {
    let mut msg = Vec::with_capacity(name.len() + 37);
    msg.extend_from_slice(name.as_bytes());
    msg.push(0);
    msg.extend_from_slice(&size.to_le_bytes());
    msg.extend_from_slice(sha);
    hmac(password.as_bytes(), &msg)
}

pub fn is_update_datagram(bytes: &[u8]) -> bool {
    bytes.starts_with(MAGIC)
}

fn header(op: u8, name: &str) -> Vec<u8> {
    let mut v = Vec::with_capacity(REQUEST_LEN);
    v.extend_from_slice(MAGIC);
    v.push(op);
    v.push(name.len() as u8);
    v.extend_from_slice(name.as_bytes());
    v
}

fn pad(mut v: Vec<u8>) -> Vec<u8> {
    v.resize(REQUEST_LEN, 0);
    v
}

pub fn info_request(name: &str) -> Vec<u8> {
    pad(header(OP_INFO, name))
}

pub fn chunk_request(name: &str, offset: u32) -> Vec<u8> {
    let mut v = header(OP_CHUNK, name);
    v.extend_from_slice(&offset.to_le_bytes());
    pad(v)
}

/// Lecteur d'octets qui ne panique jamais.
struct Reader<'a>(&'a [u8]);

impl<'a> Reader<'a> {
    fn take(&mut self, n: usize) -> Option<&'a [u8]> {
        (self.0.len() >= n).then(|| {
            let (a, b) = self.0.split_at(n);
            self.0 = b;
            a
        })
    }
    fn u8(&mut self) -> Option<u8> {
        self.take(1).map(|b| b[0])
    }
    fn u32(&mut self) -> Option<u32> {
        self.take(4).map(|b| u32::from_le_bytes(b.try_into().unwrap()))
    }
    fn sha(&mut self) -> Option<Sha> {
        self.take(32).map(|b| b.try_into().unwrap())
    }
    fn name(&mut self) -> Option<&'a str> {
        let n = self.u8()? as usize;
        std::str::from_utf8(self.take(n)?).ok()
    }
}

/// Ce que le serveur annonce pour un fichier.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct FileInfo {
    pub size: u32,
    pub sha: Sha,
    pub mac: Sha,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum Reply<'a> {
    /// `None` : le serveur n'a pas ce fichier.
    Info {
        name: &'a str,
        info: Option<FileInfo>,
    },
    Chunk {
        name: &'a str,
        sha_prefix: [u8; 8],
        offset: u32,
        data: &'a [u8],
    },
}

pub fn parse_reply(bytes: &[u8]) -> Option<Reply<'_>> {
    let mut r = Reader(bytes.strip_prefix(MAGIC.as_slice())?);
    match r.u8()? {
        OP_INFO_REPLY => {
            let name = r.name()?;
            let info = match r.u8()? {
                1 => Some(FileInfo { size: r.u32()?, sha: r.sha()?, mac: r.sha()? }),
                _ => None,
            };
            Some(Reply::Info { name, info })
        }
        OP_CHUNK_REPLY => {
            let name = r.name()?;
            let sha_prefix = r.take(8)?.try_into().unwrap();
            let offset = r.u32()?;
            let data = r.0;
            (data.len() <= CHUNK).then_some(Reply::Chunk { name, sha_prefix, offset, data })
        }
        _ => None,
    }
}

// --------------------------------------------------------------------------
// Côté serveur
// --------------------------------------------------------------------------

struct Served {
    data: Vec<u8>,
    sha: Sha,
    mac: Sha,
    stamp: (u64, Option<SystemTime>),
}

/// Les fichiers du dossier `maj`, relus quand ils changent sur le disque :
/// je peux poser une nouvelle version sans redémarrer le serveur.
pub struct Catalog {
    dir: PathBuf,
    password: String,
    files: HashMap<&'static str, Served>,
}

impl Catalog {
    pub fn new(dir: impl Into<PathBuf>, password: &str) -> Self {
        Catalog { dir: dir.into(), password: password.to_string(), files: HashMap::new() }
    }

    pub fn dir(&self) -> &Path {
        &self.dir
    }

    /// Relit `name` s'il a changé. Renvoie une ligne de journal si quelque chose a changé.
    pub fn refresh(&mut self, name: &'static str) -> Option<String> {
        let path = self.dir.join(name);
        let Ok(meta) = std::fs::metadata(&path) else {
            return self.files.remove(name).map(|_| format!("mise à jour : {name} n'est plus servi"));
        };
        let stamp = (meta.len(), meta.modified().ok());
        if self.files.get(name).is_some_and(|f| f.stamp == stamp) {
            return None;
        }
        if meta.len() as usize > MAX_FILE {
            self.files.remove(name);
            return Some(format!("mise à jour : {name} trop gros ({} octets), ignoré", meta.len()));
        }
        let data = match std::fs::read(&path) {
            Ok(d) => d,
            Err(e) => return Some(format!("mise à jour : {name} illisible ({e})")),
        };
        let sha = sha256(&data);
        let mac = sign(&self.password, name, data.len() as u32, &sha);
        let line = format!("mise à jour : je sers {name} ({} octets, {})", data.len(), hex8(&sha));
        self.files.insert(name, Served { data, sha, mac, stamp });
        Some(line)
    }

    /// Relit tous les fichiers servis. Renvoie les lignes de journal.
    pub fn refresh_all(&mut self) -> Vec<String> {
        SERVED_FILES.iter().filter_map(|n| self.refresh(n)).collect()
    }

    /// Répond à une requête (ou rien si elle est invalide).
    pub fn handle(&mut self, request: &[u8]) -> (Option<Vec<u8>>, Option<String>) {
        if request.len() < REQUEST_LEN {
            return (None, None);
        }
        let Some(mut r) = request.strip_prefix(MAGIC.as_slice()).map(Reader) else {
            return (None, None);
        };
        let (Some(op), Some(asked)) = (r.u8(), r.name()) else {
            return (None, None);
        };
        let Some(&name) = SERVED_FILES.iter().find(|n| **n == asked) else {
            return (None, None);
        };
        match op {
            OP_INFO => {
                let log = self.refresh(name);
                let mut v = header(OP_INFO_REPLY, name);
                match self.files.get(name) {
                    Some(f) => {
                        v.push(1);
                        v.extend_from_slice(&(f.data.len() as u32).to_le_bytes());
                        v.extend_from_slice(&f.sha);
                        v.extend_from_slice(&f.mac);
                    }
                    None => v.push(0),
                }
                (Some(v), log)
            }
            OP_CHUNK => {
                let (Some(offset), Some(f)) = (r.u32(), self.files.get(name)) else {
                    return (None, None);
                };
                let start = offset as usize;
                if !start.is_multiple_of(CHUNK) || start >= f.data.len() {
                    return (None, None);
                }
                let end = (start + CHUNK).min(f.data.len());
                let mut v = header(OP_CHUNK_REPLY, name);
                v.extend_from_slice(&f.sha[..8]);
                v.extend_from_slice(&offset.to_le_bytes());
                v.extend_from_slice(&f.data[start..end]);
                (Some(v), None)
            }
            _ => (None, None),
        }
    }
}

pub fn hex8(sha: &Sha) -> String {
    sha[..4].iter().map(|b| format!("{b:02x}")).collect()
}

// --------------------------------------------------------------------------
// Côté lanceur
// --------------------------------------------------------------------------

/// Un aller-retour réseau, remplaçable dans les tests.
pub trait Link {
    fn send(&mut self, bytes: &[u8]);
    /// Attend un datagramme au plus `timeout`.
    fn recv(&mut self, timeout: Duration) -> Option<Vec<u8>>;
}

impl Link for (std::net::UdpSocket, std::net::SocketAddr) {
    fn send(&mut self, bytes: &[u8]) {
        let _ = self.0.send_to(bytes, self.1);
    }
    fn recv(&mut self, timeout: Duration) -> Option<Vec<u8>> {
        let _ = self.0.set_read_timeout(Some(timeout.max(Duration::from_millis(1))));
        let mut buf = [0u8; 2048];
        loop {
            match self.0.recv_from(&mut buf) {
                Ok((n, from)) if from == self.1 => return Some(buf[..n].to_vec()),
                Ok(_) => continue,
                // Windows : ICMP « port injoignable » remonté comme une erreur, on continue d'attendre.
                Err(e) if e.kind() == std::io::ErrorKind::ConnectionReset => continue,
                Err(_) => return None,
            }
        }
    }
}

#[derive(Debug, PartialEq, Eq)]
pub enum Fetch {
    /// Le fichier local est déjà celui du serveur.
    UpToDate,
    /// Le serveur ne sert pas ce fichier.
    NotServed,
    /// Nouvelle version, vérifiée (empreinte et signature).
    New(Vec<u8>),
}

#[derive(Debug, PartialEq, Eq)]
pub enum FetchError {
    /// Aucune réponse : serveur éteint, mauvaise adresse ou port fermé.
    NoAnswer,
    /// Signature fausse : mauvais mot de passe, ou fichier qui ne vient pas de l'hôte.
    BadSignature,
    /// Téléchargement interrompu ou fichier changé pendant le téléchargement.
    Incomplete,
}

/// Requêtes en vol à la fois.
const WINDOW: usize = 48;
const RESEND: Duration = Duration::from_millis(400);

/// Demande `name` au serveur ; télécharge si son empreinte diffère de `local`.
/// `progress(reçus, total)` est appelé de temps en temps.
pub fn fetch(
    link: &mut impl Link,
    name: &str,
    password: &str,
    local: Option<Sha>,
    mut progress: impl FnMut(usize, usize),
) -> Result<Fetch, FetchError> {
    // 1. Ce que sert le serveur.
    let mut info = None;
    'ask: for _ in 0..4 {
        link.send(&info_request(name));
        let until = Instant::now() + Duration::from_millis(900);
        while let Some(bytes) = link.recv(until.saturating_duration_since(Instant::now())) {
            if let Some(Reply::Info { name: n, info: i }) = parse_reply(&bytes) {
                if n == name {
                    info = Some(i);
                    break 'ask;
                }
            }
            if Instant::now() >= until {
                break;
            }
        }
    }
    let info = match info {
        None => return Err(FetchError::NoAnswer),
        Some(None) => return Ok(Fetch::NotServed),
        Some(Some(i)) => i,
    };
    if sign(password, name, info.size, &info.sha) != info.mac {
        return Err(FetchError::BadSignature);
    }
    if local == Some(info.sha) {
        return Ok(Fetch::UpToDate);
    }
    // 2. Les morceaux, avec une fenêtre de requêtes en vol et des renvois.
    let size = info.size as usize;
    let count = size.div_ceil(CHUNK);
    let mut data = vec![0u8; size];
    let mut got = vec![false; count];
    let mut asked: Vec<Option<Instant>> = vec![None; count];
    let (mut received, mut next) = (0usize, 0usize);
    let mut last_progress = Instant::now();
    let mut last_reply = Instant::now();
    while received < count {
        if last_reply.elapsed() > Duration::from_secs(8) {
            return Err(FetchError::Incomplete);
        }
        let now = Instant::now();
        let in_flight = asked.iter().zip(&got).filter(|(a, g)| !**g && a.is_some_and(|t| now - t < RESEND)).count();
        let mut budget = WINDOW.saturating_sub(in_flight);
        // Les plus anciens d'abord : morceaux jamais demandés ou dont la demande a expiré.
        for k in (next..count).chain(0..next) {
            if budget == 0 {
                break;
            }
            if got[k] || asked[k].is_some_and(|t| now - t < RESEND) {
                continue;
            }
            link.send(&chunk_request(name, (k * CHUNK) as u32));
            asked[k] = Some(now);
            budget -= 1;
            next = (k + 1) % count;
        }
        while let Some(bytes) = link.recv(Duration::from_millis(30)) {
            let Some(Reply::Chunk { name: n, sha_prefix, offset, data: d }) = parse_reply(&bytes) else {
                continue;
            };
            if n != name || sha_prefix != info.sha[..8] {
                continue; // autre fichier, ou nouvelle version posée pendant le téléchargement
            }
            let start = offset as usize;
            let k = start / CHUNK;
            let expected = (start + CHUNK).min(size).saturating_sub(start);
            if !start.is_multiple_of(CHUNK) || k >= count || d.len() != expected || got[k] {
                continue;
            }
            data[start..start + d.len()].copy_from_slice(d);
            got[k] = true;
            received += 1;
            last_reply = Instant::now();
        }
        if last_progress.elapsed() > Duration::from_millis(500) {
            progress(received, count);
            last_progress = Instant::now();
        }
    }
    progress(count, count);
    if sha256(&data) != info.sha {
        return Err(FetchError::Incomplete);
    }
    Ok(Fetch::New(data))
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::collections::VecDeque;

    /// Lien en mémoire vers un catalogue, avec pertes.
    struct Lossy<'a> {
        catalog: &'a mut Catalog,
        inbox: VecDeque<Vec<u8>>,
        n: u64,
        drop_every: u64,
    }

    impl Link for Lossy<'_> {
        fn send(&mut self, bytes: &[u8]) {
            self.n += 1;
            if self.drop_every > 0 && self.n.is_multiple_of(self.drop_every) {
                return;
            }
            if let (Some(r), _) = self.catalog.handle(bytes) {
                self.n += 1;
                if self.drop_every > 0 && self.n.is_multiple_of(self.drop_every) {
                    return;
                }
                self.inbox.push_back(r);
            }
        }
        fn recv(&mut self, _: Duration) -> Option<Vec<u8>> {
            self.inbox.pop_front()
        }
    }

    fn dir_with(name: &str, data: &[u8]) -> PathBuf {
        let dir = std::env::temp_dir().join(format!("nonovi-maj-{}-{}", std::process::id(), rand_suffix()));
        std::fs::create_dir_all(&dir).unwrap();
        std::fs::write(dir.join(name), data).unwrap();
        dir
    }

    fn rand_suffix() -> u128 {
        SystemTime::now().duration_since(SystemTime::UNIX_EPOCH).unwrap().as_nanos()
    }

    fn file(len: usize) -> Vec<u8> {
        (0..len).map(|i| (i * 31 % 251) as u8).collect()
    }

    #[test]
    fn hmac_matches_rfc4231_case_2() {
        let mac = hmac(b"Jefe", b"what do ya want for nothing?");
        let hex: String = mac.iter().map(|b| format!("{b:02x}")).collect();
        assert_eq!(hex, "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
    }

    #[test]
    fn downloads_a_new_plugin_despite_losses() {
        let data = file(2_370_048);
        let dir = dir_with("nonovi-client.asi", &data);
        let mut catalog = Catalog::new(&dir, "secret");
        assert_eq!(catalog.refresh_all().len(), 1);
        let mut link = Lossy { catalog: &mut catalog, inbox: VecDeque::new(), n: 0, drop_every: 7 };
        let got = fetch(&mut link, "nonovi-client.asi", "secret", Some([0; 32]), |_, _| {}).unwrap();
        assert_eq!(got, Fetch::New(data.clone()));
        // Déjà à jour : rien n'est téléchargé.
        let got = fetch(&mut link, "nonovi-client.asi", "secret", Some(sha256(&data)), |_, _| {}).unwrap();
        assert_eq!(got, Fetch::UpToDate);
        std::fs::remove_dir_all(dir).ok();
    }

    #[test]
    fn wrong_password_is_refused() {
        let dir = dir_with("nonovi-client.asi", &file(5000));
        let mut catalog = Catalog::new(&dir, "secret");
        let mut link = Lossy { catalog: &mut catalog, inbox: VecDeque::new(), n: 0, drop_every: 0 };
        let got = fetch(&mut link, "nonovi-client.asi", "autre", None, |_, _| {});
        assert_eq!(got, Err(FetchError::BadSignature));
        std::fs::remove_dir_all(dir).ok();
    }

    #[test]
    fn missing_file_and_unknown_names() {
        let dir = dir_with("autre.txt", b"x");
        let mut catalog = Catalog::new(&dir, "");
        let mut link = Lossy { catalog: &mut catalog, inbox: VecDeque::new(), n: 0, drop_every: 0 };
        assert_eq!(fetch(&mut link, "Jouer-NonoVI.exe", "", None, |_, _| {}), Ok(Fetch::NotServed));
        // Nom hors liste ou chemin : aucune réponse.
        assert_eq!(catalog.handle(&info_request("../nonovi.ini")).0, None);
        assert_eq!(catalog.handle(&info_request("autre.txt")).0, None);
        std::fs::remove_dir_all(dir).ok();
    }

    #[test]
    fn no_amplification_and_no_garbage_panics() {
        let dir = dir_with("nonovi-client.asi", &file(10_000));
        let mut catalog = Catalog::new(&dir, "");
        catalog.refresh_all();
        // Requête non bourrée : ignorée.
        let mut short = info_request("nonovi-client.asi");
        short.truncate(40);
        assert_eq!(catalog.handle(&short).0, None);
        // Toute réponse est plus petite que la requête.
        let r = catalog.handle(&chunk_request("nonovi-client.asi", 0)).0.unwrap();
        assert!(r.len() < REQUEST_LEN);
        // Décalage invalide : aucune réponse.
        assert_eq!(catalog.handle(&chunk_request("nonovi-client.asi", 5)).0, None);
        assert_eq!(catalog.handle(&chunk_request("nonovi-client.asi", 1 << 30)).0, None);
        for len in 0..80 {
            let mut v = MAGIC.to_vec();
            v.extend((0..len).map(|i| (i * 97) as u8));
            let _ = parse_reply(&v);
            v.resize(REQUEST_LEN, 0xff);
            let _ = catalog.handle(&v);
        }
        std::fs::remove_dir_all(dir).ok();
    }

    #[test]
    fn a_new_version_on_disk_is_picked_up() {
        let dir = dir_with("nonovi-client.asi", &file(3000));
        let mut catalog = Catalog::new(&dir, "");
        catalog.refresh_all();
        std::thread::sleep(Duration::from_millis(20));
        let v2 = file(4500);
        std::fs::write(dir.join("nonovi-client.asi"), &v2).unwrap();
        let mut link = Lossy { catalog: &mut catalog, inbox: VecDeque::new(), n: 0, drop_every: 0 };
        assert_eq!(fetch(&mut link, "nonovi-client.asi", "", None, |_, _| {}), Ok(Fetch::New(v2)));
        std::fs::remove_dir_all(dir).ok();
    }
}
