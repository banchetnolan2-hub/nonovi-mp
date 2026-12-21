//! Test de l'interface C de bout en bout, sur de vrais sockets UDP locaux :
//! deux clients (comme deux jeux) passent uniquement par les fonctions `nv_*`
//! que le plugin appelle, face au vrai serveur lancé dans un thread.

use std::ffi::CString;
use std::net::UdpSocket;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::time::{Duration, Instant};

use nonovi_client_ffi::*;
use nonovi_protocol::MAX_DATAGRAM;
use nonovi_server::{Config, Server};

/// Lance le serveur sur un port libre de 127.0.0.1 ; renvoie "ip:port".
fn start_server(stop: Arc<AtomicBool>) -> String {
    let socket = UdpSocket::bind("127.0.0.1:0").unwrap();
    let addr = socket.local_addr().unwrap().to_string();
    std::thread::spawn(move || {
        let mut server = Server::new(Config::default());
        let start = Instant::now();
        let tick = Duration::from_micros(1_000_000 / u64::from(server.config().send_rate_hz));
        let mut next_tick = Instant::now();
        let mut buf = [0u8; MAX_DATAGRAM + 1];
        socket.set_read_timeout(Some(Duration::from_millis(2))).unwrap();
        while !stop.load(Ordering::Relaxed) {
            if let Ok((len, from)) = socket.recv_from(&mut buf) {
                for (to, bytes) in server.handle(from, &buf[..len], start.elapsed().as_micros() as u64) {
                    let _ = socket.send_to(&bytes, to);
                }
            }
            if Instant::now() >= next_tick {
                for (to, bytes) in server.tick(start.elapsed().as_micros() as u64) {
                    let _ = socket.send_to(&bytes, to);
                }
                next_tick += tick;
            }
        }
    });
    addr
}

fn connect(addr: &str, name: &str) -> *mut NvClient {
    let (a, n, p) = (CString::new(addr).unwrap(), CString::new(name).unwrap(), CString::new("").unwrap());
    let c = unsafe { nv_connect(a.as_ptr(), n.as_ptr(), p.as_ptr()) };
    assert!(!c.is_null());
    c
}

fn events(c: *mut NvClient) -> Vec<NvEvent> {
    let mut out = Vec::new();
    let mut e = NvEvent { kind: 0, net_id: 0, local_ref: 0, client_id: 0, text: [0; 128], values: [0.0; 4] };
    while unsafe { nv_poll_event(c, &mut e) } == 1 {
        out.push(e);
    }
    out
}

fn status(c: *mut NvClient) -> NvStatus {
    let mut s = NvStatus {
        connected: 0,
        client_id: 0,
        host_id: 0,
        rtt_ms: 0.0,
        delay_ms: 0.0,
        jitter_ms: 0.0,
        remotes: 0,
        owned: 0,
        extrapolating: 0,
        stale: 0,
        max_error_m: 0.0,
        snaps: 0,
        io_errors: 0,
        internal_errors: 0,
        refused: [0; 64],
        loss_pct: 0.0,
        recv_hz: 0.0,
    };
    unsafe { nv_get_status(c, &mut s) };
    s
}

/// Fait tourner les deux « jeux » à ~60 images/s pendant `d`, en appelant `frame` à chaque image.
fn run(a: *mut NvClient, b: *mut NvClient, d: Duration, mut frame: impl FnMut(f32)) -> (Vec<NvEvent>, Vec<NvEvent>) {
    let (mut ea, mut eb) = (Vec::new(), Vec::new());
    let start = Instant::now();
    while start.elapsed() < d {
        unsafe {
            nv_pump(a);
            nv_pump(b);
        }
        ea.extend(events(a));
        eb.extend(events(b));
        frame(start.elapsed().as_secs_f32());
        std::thread::sleep(Duration::from_millis(16));
    }
    (ea, eb)
}

#[test]
fn two_games_see_each_other_through_the_c_api() {
    let stop = Arc::new(AtomicBool::new(false));
    let addr = start_server(Arc::clone(&stop));
    let a = connect(&addr, "Nolan");
    let b = connect(&addr, "Pote");

    let (ea, _) = run(a, b, Duration::from_millis(500), |_| {});
    assert!(ea.iter().any(|e| e.kind == 1), "A doit recevoir CONNECTED");
    assert_eq!(status(a).connected, 1);
    assert_eq!(status(b).connected, 1);

    // A apparaît puis se déplace en ligne droite à 5 m/s ; B ne fait que regarder.
    let local_ref = unsafe { nv_spawn(a, NV_KIND_PLAYER, 0xABCD) };
    assert_ne!(local_ref, 0);
    let pos_at = |t: f32| NvVec3 { x: 5.0 * t, y: 10.0, z: 30.0 };
    let vel = NvVec3 { x: 5.0, y: 0.0, z: 0.0 };
    let t0 = Instant::now();
    let (ea, eb) = run(a, b, Duration::from_secs(2), |_| unsafe {
        nv_set_owned(a, local_ref, pos_at(t0.elapsed().as_secs_f32()), NvVec3::default(), vel);
    });
    let net_id = unsafe { nv_net_id(a, local_ref) };
    assert_ne!(net_id, 0, "le serveur doit attribuer un identifiant");
    assert!(ea.iter().any(|e| e.kind == 5 && e.local_ref == local_ref && e.net_id == net_id));
    assert!(eb.iter().any(|e| e.kind == 5 && e.net_id == net_id && e.local_ref == 0));

    // B connaît la copie et reçoit une commande proche de la vraie position, compte tenu du délai.
    assert_eq!(unsafe { nv_remote_count(b) }, 1);
    let mut info = NvRemoteInfo::default();
    assert_eq!(unsafe { nv_remote_at(b, 0, &mut info) }, 1);
    assert_eq!((info.net_id, info.kind, info.model), (net_id, NV_KIND_PLAYER, 0xABCD));
    let mut cmd = NvCommand::default();
    assert_eq!(unsafe { nv_remote_command(b, net_id, std::ptr::null(), &mut cmd) }, 1);
    assert_eq!(cmd.cmd, NV_CMD_SNAP, "sans copie locale, la première commande la place");
    let now = pos_at(t0.elapsed().as_secs_f32());
    let behind = now.x - cmd.pos.x;
    let delay_m = 5.0 * status(b).delay_ms / 1000.0;
    assert!((behind - delay_m).abs() < 1.0, "retard {behind:.2} m, attendu ~{delay_m:.2} m");
    assert!((cmd.pos.y - 10.0).abs() < 0.01);
    // La copie déjà à la bonne place est guidée par sa vitesse, sans recalage.
    assert_eq!(unsafe { nv_remote_command(b, net_id, &cmd.pos, &mut cmd) }, 1);
    assert_eq!(cmd.cmd, NV_CMD_STEER);

    // A part : B doit recevoir PLAYER_LEFT et la copie disparaître.
    unsafe { nv_destroy(a) };
    let mut eb = Vec::new();
    let start = Instant::now();
    while start.elapsed() < Duration::from_secs(2) && unsafe { nv_remote_count(b) } != 0 {
        unsafe { nv_pump(b) };
        eb.extend(events(b));
        std::thread::sleep(Duration::from_millis(16));
    }
    assert!(eb.iter().any(|e| e.kind == 4), "B doit recevoir PLAYER_LEFT");
    assert_eq!(unsafe { nv_remote_count(b) }, 0);
    assert_eq!(status(b).internal_errors, 0);
    unsafe { nv_destroy(b) };
    stop.store(true, Ordering::Relaxed);
}

#[test]
fn null_and_bad_input_never_crash() {
    unsafe {
        assert!(nv_connect(std::ptr::null(), std::ptr::null(), std::ptr::null()).is_null());
        let bad = CString::new("pas une adresse").unwrap();
        let n = CString::new("x").unwrap();
        assert!(nv_connect(bad.as_ptr(), n.as_ptr(), std::ptr::null()).is_null());
        assert_eq!(nv_pump(std::ptr::null_mut()), 0);
        assert_eq!(nv_spawn(std::ptr::null_mut(), 0, 0), 0);
        assert_eq!(nv_remote_count(std::ptr::null_mut()), 0);
        nv_set_owned(std::ptr::null_mut(), 1, NvVec3::default(), NvVec3::default(), NvVec3::default());
        nv_destroy(std::ptr::null_mut());
    }
}
