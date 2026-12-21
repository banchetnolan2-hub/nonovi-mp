//! Scénarios de bout en bout sur un réseau simulé (latence, gigue, perte),
//! sans socket ni jeu. Toutes les durées sont simulées : un test de 20 s
//! s'exécute en moins d'une seconde et donne toujours le même résultat.

use std::cmp::Reverse;
use std::collections::BinaryHeap;
use std::net::SocketAddr;

use nonovi_bot::trajectory::Circle;
use nonovi_bot::{Client, Event};
use nonovi_protocol::*;
use nonovi_server::{Config, Server};
use nonovi_sync::dist;
use rand::{rngs::StdRng, Rng, SeedableRng};

const SERVER: &str = "10.0.0.1:7878";
const STEP_US: u64 = 1_000; // pas de simulation : 1 ms
const FRAME_US: u64 = 16_667; // le jeu tourne à 60 images/s

/// Datagramme en vol : (heure d'arrivée, ordre d'envoi, source, destination, octets).
type InFlight = (u64, u64, SocketAddr, SocketAddr, Vec<u8>);

#[derive(Clone, Copy)]
struct Link {
    latency_us: u64,
    jitter_us: u64,
    loss: f64,
}

struct Sim {
    now: u64,
    server: Server,
    clients: Vec<(SocketAddr, Client)>,
    link: Link,
    rng: StdRng,
    queue: BinaryHeap<Reverse<InFlight>>,
    order: u64,
    next_server_tick: u64,
    /// Période du tick serveur (30 Hz par défaut).
    server_tick_us: u64,
    /// Client dont les envois n'arrivent plus au serveur (jeu figé, réseau coupé).
    mute: Option<usize>,
    reconnects: u32,
}

impl Sim {
    fn new(link: Link, seed: u64) -> Self {
        Self {
            now: 0,
            server: Server::new(Config::default()),
            clients: Vec::new(),
            link,
            rng: StdRng::seed_from_u64(seed),
            queue: BinaryHeap::new(),
            order: 0,
            next_server_tick: 0,
            server_tick_us: 1_000_000 / 30,
            mute: None,
            reconnects: 0,
        }
    }

    fn add(&mut self, name: &str, password: &str) -> usize {
        let addr: SocketAddr = format!("10.0.1.{}:50000", self.clients.len() + 1).parse().unwrap();
        self.clients.push((addr, Client::new(name, password)));
        self.clients.len() - 1
    }

    fn send(&mut self, from: SocketAddr, to: SocketAddr, bytes: Vec<u8>) {
        if self.rng.gen_bool(self.link.loss) {
            return;
        }
        let j = if self.link.jitter_us > 0 { self.rng.gen_range(0..=self.link.jitter_us) } else { 0 };
        self.order += 1;
        self.queue.push(Reverse((self.now + self.link.latency_us + j, self.order, from, to, bytes)));
    }

    /// Avance la simulation de `us` µs. `drive` est appelé à chaque image de
    /// chaque client pour mettre à jour ses entités possédées.
    fn run(&mut self, us: u64, drive: &mut dyn FnMut(usize, &mut Client, f64)) {
        let server: SocketAddr = SERVER.parse().unwrap();
        let end = self.now + us;
        while self.now < end {
            // Livraison des datagrammes arrivés.
            while self.queue.peek().is_some_and(|Reverse((t, ..))| *t <= self.now) {
                let Reverse((_, _, from, to, bytes)) = self.queue.pop().unwrap();
                if to == server {
                    let replies = self.server.handle(from, &bytes, self.now);
                    for (dst, b) in replies {
                        self.send(server, dst, b);
                    }
                } else if let Some((_, c)) = self.clients.iter_mut().find(|(a, _)| *a == to) {
                    c.handle(&bytes, self.now);
                }
            }
            // Tick serveur à 30 Hz.
            if self.now >= self.next_server_tick {
                self.next_server_tick += self.server_tick_us;
                for (dst, b) in self.server.tick(self.now) {
                    self.send(server, dst, b);
                }
            }
            // Image du jeu chez chaque client.
            if self.now % FRAME_US < STEP_US {
                let t = self.now as f64 / 1e6;
                let mut out = Vec::new();
                for (i, (addr, c)) in self.clients.iter_mut().enumerate() {
                    if c.link_lost(self.now) {
                        // Comme UdpClient : nouveau port, nouvelle session.
                        self.reconnects += 1;
                        *addr = format!("10.0.{}.{}:50000", 2 + self.reconnects, i + 1).parse().unwrap();
                        *c = c.fresh_session();
                    }
                    drive(i, c, t);
                    c.step_puppets(self.now, FRAME_US as f32 / 1e6);
                    for b in c.tick(self.now) {
                        out.push((*addr, b));
                    }
                }
                let muted = self.mute.map(|i| self.clients[i].0);
                for (from, b) in out {
                    if Some(from) != muted {
                        self.send(from, server, b);
                    }
                }
            }
            self.now += STEP_US;
        }
    }
}

fn circle(i: usize) -> Circle {
    Circle { center: [100.0 * i as f32, 0.0, 30.0], radius: 40.0, speed: 25.0 } // 90 km/h
}

/// Joueur A conduit en rond ; on mesure chez B l'écart entre la copie
/// interpolée et la vraie position de A **au même instant serveur**, puis
/// l'écart entre la copie pilotée (puppet) et la cible.
fn measure(link: Link, seed: u64) -> (f32, f32, u16) {
    let mut sim = Sim::new(link, seed);
    let a = sim.add("alice", "");
    let b = sim.add("bob", "");
    let mut veh = [None, None];
    sim.run(3_000_000, &mut |i, c, _| {
        if veh[i].is_none() && c.is_connected() {
            veh[i] = Some(c.spawn(EntityKind::Vehicle, 0xdead_beef));
        }
    });
    let refs = veh;
    assert!(refs.iter().all(Option::is_some), "les deux joueurs sont connectés");
    let mut drive = |i: usize, c: &mut Client, t: f64| {
        if let Some(r) = refs[i] {
            // Vraie position à l'instant réel `t`. Le client l'horodate avec son
            // estimation de l'heure serveur : l'erreur d'horloge entre dans la mesure.
            let (p, rot, v) = circle(i).at(t);
            c.set_owned_state(r, p, rot, v);
        }
    };
    sim.run(3_000_000, &mut drive); // préchauffage : horloge et gigue stabilisées
    let net_a = sim.clients[a].1.net_id(refs[0].unwrap()).expect("véhicule de A créé");
    let mut errors = Vec::new();
    let mut snaps = 0u16;
    for _ in 0..200 {
        sim.run(50_000, &mut drive);
        let (_, cb) = &sim.clients[b];
        let t = cb.render_time(sim.now);
        let remote = cb.remotes.get(&net_a).expect("B connaît le véhicule de A");
        if let Some(s) = remote.buffer.sample(t) {
            if std::env::var("SIM_DEBUG").is_ok() {
                let real = sim.now as i64 - cb.clock.server_now(sim.now) as i64;
                let ca = &sim.clients[a].1;
                let real_a = sim.now as i64 - ca.clock.server_now(sim.now) as i64;
                eprintln!(
                    "délai {} transit {} mode {:?} horloge B {} µs, horloge A {} µs, rtt min A {:?}",
                    cb.jitter.delay_us(),
                    cb.jitter.transit_us(),
                    s.mode,
                    real,
                    real_a,
                    ca.clock.min_rtt_us()
                );
            }
            errors.push(dist(s.pos, circle(0).at(t as f64 / 1e6).0));
        }
        snaps += cb.counters.snaps;
    }
    errors.sort_by(|x, y| x.partial_cmp(y).unwrap());
    let p95 = errors[errors.len() * 95 / 100];
    let max = *errors.last().unwrap();
    (p95, max, snaps)
}

/// Écart (p95) entre la copie pilotée du véhicule de A chez B et la position
/// réelle de A **maintenant** (ce que voit A sur son écran au même instant).
fn shown_vs_now(lead: bool) -> f32 {
    let link = Link { latency_us: 50_000, jitter_us: 15_000, loss: 0.02 };
    let mut sim = Sim::new(link, 21);
    sim.add("alice", "");
    sim.add("bob", "");
    sim.clients[1].1.vehicle_lead = lead;
    let mut car = None;
    sim.run(1_000_000, &mut |i, c, _| {
        if i == 0 && car.is_none() && c.is_connected() {
            car = Some(c.spawn(EntityKind::Vehicle, 1));
        }
    });
    let car = car.expect("véhicule créé");
    let mut drive = |i: usize, c: &mut Client, t: f64| {
        if i == 0 {
            let (p, rot, v) = circle(0).at(t);
            c.set_owned_state(car, p, rot, v);
        }
    };
    sim.run(3_000_000, &mut drive);
    let net = sim.clients[0].1.net_id(car).unwrap();
    let mut errors = Vec::new();
    for _ in 0..100 {
        sim.run(50_000, &mut drive);
        let now = circle(0).at(sim.now as f64 / 1e6).0;
        if let Some(p) = sim.clients[1].1.remotes[&net].puppet {
            errors.push(dist(p.pos, now));
        }
    }
    errors.sort_by(|x, y| x.partial_cmp(y).unwrap());
    errors[errors.len() * 95 / 100]
}

/// Vu en jeu (20/12) : « les voitures lag, on ne les voit pas en même temps ».
/// Sans avance, la copie montre la voiture où elle était il y a ~150 ms
/// (≈ 4 m à 90 km/h) ; avec, là où elle est.
#[test]
fn vehicle_copy_is_shown_where_the_car_is_now() {
    let late = shown_vs_now(false);
    let now = shown_vs_now(true);
    eprintln!("écart à l'instant présent : sans avance {late:.2} m, avec {now:.2} m");
    assert!(late > 2.5, "sans avance la copie est en retard ({late:.2} m)");
    assert!(now < 1.5 && now < late / 2.0, "avec avance la copie est au présent ({now:.2} m)");
    // Avance le long du virage (pas en ligne droite) : 1,14 m avant, 0,06 m après.
    assert!(now < 0.4, "en virage, la copie suit la courbe ({now:.2} m)");
}

#[test]
fn lan_vehicle_stays_within_20_cm() {
    let (p95, max, _) = measure(Link { latency_us: 5_000, jitter_us: 2_000, loss: 0.0 }, 1);
    println!("LAN : p95 {p95:.3} m, max {max:.3} m");
    assert!(p95 < 0.1, "p95 {p95}");
}

#[test]
fn internet_with_loss_stays_within_1_m() {
    // 60 ms, gigue 20 ms, 5 % de perte : une connexion Internet moyenne.
    let (p95, max, snaps) = measure(Link { latency_us: 60_000, jitter_us: 20_000, loss: 0.05 }, 2);
    println!("Internet : p95 {p95:.3} m, max {max:.3} m, recalages {snaps}");
    assert!(p95 < 0.3, "p95 {p95}");
}

#[test]
fn bad_link_degrades_without_teleporting() {
    // 150 ms, gigue 50 ms, 15 % de perte.
    let (p95, max, _) = measure(Link { latency_us: 150_000, jitter_us: 50_000, loss: 0.15 }, 3);
    println!("Mauvaise liaison : p95 {p95:.3} m, max {max:.3} m");
    assert!(p95 < 0.5, "p95 {p95}");
    assert!(max < 8.0, "un écart au-delà du seuil de recalage provoquerait une téléportation : {max}");
}

#[test]
fn owner_leaves_vehicle_is_orphaned_then_taken_over() {
    let mut sim = Sim::new(Link { latency_us: 20_000, jitter_us: 5_000, loss: 0.02 }, 4);
    sim.add("alice", "");
    sim.add("bob", "");
    let mut r = None;
    sim.run(1_000_000, &mut |i, c, t| {
        if i == 0 && c.is_connected() {
            let r = *r.get_or_insert_with(|| c.spawn(EntityKind::Vehicle, 1));
            let (p, rot, v) = circle(0).at(t);
            c.set_owned_state(r, p, rot, v);
        }
    });
    let net = sim.clients[0].1.net_id(r.unwrap()).unwrap();
    // Alice part (le Bye peut se perdre : le délai d'expiration prend le relais).
    let (addr_a, _) = sim.clients[0];
    let bye = sim.clients[0].1.disconnect();
    sim.send(addr_a, SERVER.parse().unwrap(), bye);
    sim.clients.remove(0);
    sim.run(12_000_000, &mut |_, _, _| {});
    assert_eq!(sim.server.owner_of(net), Some(None), "véhicule orphelin");
    let bob = &mut sim.clients[0].1;
    assert!(bob.events.contains(&Event::OwnerChanged { net_id: net, owner: None }));
    bob.take_ownership(net);
    sim.run(1_000_000, &mut |_, _, _| {});
    let bob_id = sim.clients[0].1.id;
    assert_eq!(sim.server.owner_of(net), Some(bob_id), "Bob a repris le véhicule");
    assert!(sim.clients[0].1.owned.values().any(|n| *n == Some(net)));
}

#[test]
fn cannot_steal_a_driven_vehicle_or_send_its_state() {
    let mut sim = Sim::new(Link { latency_us: 10_000, jitter_us: 0, loss: 0.0 }, 5);
    sim.add("alice", "");
    sim.add("bob", "");
    let mut r = None;
    sim.run(500_000, &mut |i, c, _| {
        if i == 0 && c.is_connected() && r.is_none() {
            r = Some(c.spawn(EntityKind::Vehicle, 1));
        }
    });
    sim.run(300_000, &mut |_, _, _| {});
    let alice_id = sim.clients[0].1.id;
    let net = sim.clients[0].1.net_id(r.unwrap()).unwrap();
    sim.clients[0].1.update_vehicle(net, VehicleInfo { seats: vec![alice_id], ..Default::default() });
    sim.run(300_000, &mut |_, _, _| {});
    let bob = &mut sim.clients[1].1;
    bob.take_ownership(net);
    bob.force_state(EntityState { net_id: net, time_us: 1, pos: [0.0; 3], rot: [0.0; 3], vel: [0.0; 3] });
    sim.run(500_000, &mut |_, _, _| {});
    assert_eq!(sim.server.owner_of(net), Some(alice_id), "Alice conduit : propriété conservée");
    let d = sim.server.diagnostics(sim.now);
    let bob_diag = d.clients.iter().find(|c| c.name == "bob").unwrap();
    assert_eq!(bob_diag.ownership_violations, 1);
    assert!(sim.clients[1].1.events.iter().any(|e| matches!(e, Event::Rejected(_))));
}

#[test]
fn wrong_password_and_duplicate_name_are_refused() {
    let mut sim = Sim::new(Link { latency_us: 10_000, jitter_us: 0, loss: 0.0 }, 6);
    sim.server = Server::new(Config { password: "secret".into(), ..Config::default() });
    sim.add("alice", "secret");
    sim.add("eve", "nope");
    sim.add("ALICE", "secret");
    sim.run(1_000_000, &mut |_, _, _| {});
    assert!(sim.clients[0].1.is_connected());
    assert_eq!(sim.clients[1].1.refused, Some(RefuseReason::WrongPassword));
    assert_eq!(sim.clients[2].1.refused, Some(RefuseReason::NameTaken));
    assert_eq!(sim.server.player_count(), 1);
}

#[test]
fn late_joiner_receives_existing_entities() {
    let mut sim = Sim::new(Link { latency_us: 30_000, jitter_us: 10_000, loss: 0.1 }, 7);
    sim.add("alice", "");
    sim.run(500_000, &mut |_, c, _| {
        if c.is_connected() && c.owned.is_empty() {
            c.spawn(EntityKind::Player, 7);
            c.spawn(EntityKind::Vehicle, 8);
        }
    });
    sim.add("bob", "");
    sim.run(2_000_000, &mut |_, _, _| {});
    assert_eq!(sim.clients[1].1.remotes.len(), 2, "malgré 10 % de perte, le canal fiable livre tout");
}

/// Aspect des voitures : la liste complète (192 éléments, valeurs les plus
/// longues à encoder) d'une voiture qui a déjà conducteur, santé et sièges
/// tient dans un paquet, arrive chez l'autre joueur et chez celui qui
/// rejoint après coup ; une liste trop longue est coupée par le serveur.
#[test]
fn vehicle_look_reaches_others() {
    let mut sim = Sim::new(Link { latency_us: 40_000, jitter_us: 10_000, loss: 0.1 }, 23);
    sim.add("alice", "");
    sim.add("bob", "");
    sim.run(500_000, &mut |_, _, _| {});
    let car = sim.clients[0].1.spawn(EntityKind::Ambient, 77);
    let look: Vec<u32> = (0..MAX_LOOK_ITEMS as u32).map(|i| u32::MAX - i).collect();
    sim.clients[0].1.set_info(car, |i| {
        i.look = look.clone();
        i.driver_model = u64::MAX;
        i.seats = vec![None; 8];
        i.body_health = 0.35;
        i.engine_health = 0.65;
    });
    sim.run(1_500_000, &mut |i, c, t| {
        if i == 0 {
            let (pos, rot, vel) = circle(0).at(t);
            c.set_owned_state(car, pos, rot, vel);
        }
    });
    let net = sim.clients[0].1.net_id(car).unwrap();
    assert_eq!(sim.clients[1].1.remotes[&net].info.look, look, "Bob voit l'aspect de la voiture d'Alice");
    assert_eq!(sim.clients[0].1.packets_too_big, 0, "l'aspect tient dans un paquet");

    sim.add("carol", "");
    sim.run(2_000_000, &mut |_, _, _| {});
    assert_eq!(sim.clients[2].1.remotes[&net].info.look, look, "Carol, arrivée après, le voit aussi");

    let long: Vec<u32> = (0..300).collect();
    sim.clients[0].1.set_info(car, |i| i.look = long.clone());
    sim.run(1_000_000, &mut |_, _, _| {});
    assert_eq!(sim.clients[1].1.remotes[&net].info.look, long[..MAX_LOOK_ITEMS].to_vec());
}

/// Vêtements : la tenue complète d'un personnage (64 éléments, la plus grosse
/// permise) arrive chez l'autre joueur et chez celui qui rejoint après coup,
/// malgré les pertes ; une liste trop longue est coupée par le serveur.
#[test]
fn outfit_and_passenger_seat_reach_others() {
    let mut sim = Sim::new(Link { latency_us: 40_000, jitter_us: 10_000, loss: 0.1 }, 11);
    sim.add("alice", "");
    sim.add("bob", "");
    sim.run(500_000, &mut |_, _, _| {});
    let ped = sim.clients[0].1.spawn(EntityKind::Player, 5);
    // Des valeurs proches de u64::MAX : le pire cas en taille encodée.
    let outfit: Vec<u64> = (0..MAX_OUTFIT_ITEMS as u64).map(|i| u64::MAX - i).collect();
    sim.clients[0].1.set_info(ped, |i| i.outfit = outfit.clone());
    sim.run(1_500_000, &mut |i, c, t| {
        if i == 0 {
            let (pos, rot, vel) = circle(0).at(t);
            c.set_owned_state(ped, pos, rot, vel);
        }
    });
    let ped_net = sim.clients[0].1.net_id(ped).unwrap();
    assert_eq!(sim.clients[1].1.remotes[&ped_net].info.outfit, outfit, "Bob voit la tenue d'Alice");
    assert_eq!(sim.clients[0].1.packets_too_big, 0, "la tenue tient dans un paquet");

    sim.add("carol", "");
    sim.run(2_000_000, &mut |_, _, _| {});
    assert_eq!(sim.clients[2].1.remotes[&ped_net].info.outfit, outfit, "Carol, arrivée après, la voit aussi");

    // Trop long : le serveur garde les MAX_OUTFIT_ITEMS premiers.
    let long: Vec<u64> = (0..100).collect();
    sim.clients[0].1.set_info(ped, |i| i.outfit = long.clone());
    sim.run(1_000_000, &mut |_, _, _| {});
    assert_eq!(sim.clients[1].1.remotes[&ped_net].info.outfit, long[..MAX_OUTFIT_ITEMS].to_vec());

    // Passager : Alice monte à l'arrière de la voiture de Bob ; Bob le sait.
    let car = sim.clients[1].1.spawn(EntityKind::Vehicle, 9);
    // 10 % de pertes : la réponse peut demander quelques renvois (l'ordre des
    // tables de hachage change d'un lancement à l'autre, et avec lui le tirage).
    sim.run(1_500_000, &mut |_, _, _| {});
    let car_net = sim.clients[1].1.net_id(car).unwrap();
    sim.clients[0].1.set_info(ped, |i| i.passenger_of = Some((car_net, 0)));
    sim.run(1_000_000, &mut |_, _, _| {});
    assert_eq!(sim.clients[1].1.remotes[&ped_net].info.passenger_of, Some((car_net, 0)));
    sim.clients[0].1.set_info(ped, |i| i.passenger_of = None);
    sim.run(1_000_000, &mut |_, _, _| {});
    assert_eq!(sim.clients[1].1.remotes[&ped_net].info.passenger_of, None, "descendu");
}

/// Passants de l'hôte et armes : seul l'hôte partage ses passants (24 au
/// plus), ils passent au nouvel hôte s'il part ; l'arme en main du joueur
/// arrive chez l'autre.
#[test]
fn host_pedestrians_and_weapon_in_hand() {
    let mut sim = Sim::new(Link { latency_us: 30_000, jitter_us: 8_000, loss: 0.05 }, 31);
    sim.add("alice", "");
    sim.run(300_000, &mut |_, _, _| {});
    sim.add("bob", "");
    sim.run(1_000_000, &mut |_, _, _| {});
    let bob_id = sim.clients[1].1.id;

    // Alice partage 30 passants : le serveur en garde 24 (sa part).
    let peds: Vec<u32> = (0..30).map(|i| sim.clients[0].1.spawn(EntityKind::AmbientPed, 100 + i)).collect();
    // Bob, dans sa propre zone, partage aussi un passant (monde par zones).
    let bob_ped = sim.clients[1].1.spawn(EntityKind::AmbientPed, 7);
    let me = sim.clients[0].1.spawn(EntityKind::Player, 1);
    sim.clients[0].1.set_info(me, |i| i.weapon = 0x1B06D571);
    sim.run(1_500_000, &mut |i, c, t| {
        if i == 0 {
            let (pos, rot, vel) = circle(0).at(t);
            for &p in &peds {
                c.set_owned_state(p, pos, rot, vel);
            }
            c.set_owned_state(me, pos, rot, vel);
        }
    });
    let bob = &sim.clients[1].1;
    let seen = bob.remotes.values().filter(|r| r.kind == EntityKind::AmbientPed).count();
    assert_eq!(seen, 24, "Bob voit les passants d'Alice, 24 au plus");
    assert!(sim.clients[0].1.events.iter().any(|e| matches!(e, Event::Rejected(w) if w.contains("à toi"))));
    assert!(bob.net_id(bob_ped).is_some(), "le passant de Bob est accepté");
    let me_net = sim.clients[0].1.net_id(me).unwrap();
    assert_eq!(bob.remotes[&me_net].info.weapon, 0x1B06D571, "Bob voit l'arme d'Alice");

    // Alice part : Bob devient hôte et reprend les passants.
    let (alice_addr, mut alice) = sim.clients.remove(0);
    let bye = alice.disconnect();
    sim.send(alice_addr, SERVER.parse().unwrap(), bye);
    sim.run(25_000_000, &mut |_, _, _| {});
    let bob = &sim.clients[0].1;
    assert_eq!(bob.host, bob_id);
    let mine = bob.owned.values().filter_map(|n| *n).filter(|n| !bob.remotes.contains_key(n)).count();
    assert!(mine >= 24, "Bob possède les passants repris ({mine})");
}

/// Monde partagé : l'hôte et l'invité partagent chacun le trafic de leur zone ;
/// si l'hôte part, le plus ancien des joueurs restants devient hôte et reprend
/// ses véhicules du trafic (positions inconnues ici : règle de l'hôte).
#[test]
fn host_shares_traffic_and_hands_it_over_when_leaving() {
    let mut sim = Sim::new(Link { latency_us: 20_000, jitter_us: 5_000, loss: 0.05 }, 8);
    sim.add("alice", "");
    sim.run(300_000, &mut |_, _, _| {});
    sim.add("bob", "");
    sim.run(300_000, &mut |_, _, _| {});
    sim.add("carol", "");
    sim.run(1_000_000, &mut |_, _, _| {});
    assert!(sim.clients[0].1.is_host(), "le premier arrivé est l'hôte");
    assert!(!sim.clients[1].1.is_host());
    assert_eq!(sim.clients[2].1.host, sim.clients[0].1.id, "tous connaissent l'hôte");

    // Monde par zones : un invité partage aussi le trafic de sa zone.
    let bob_car = sim.clients[1].1.spawn(EntityKind::Ambient, 5);
    // L'hôte partage deux voitures du trafic.
    let refs = [sim.clients[0].1.spawn(EntityKind::Ambient, 5), sim.clients[0].1.spawn(EntityKind::Ambient, 6)];
    sim.run(2_000_000, &mut |i, c, t| {
        if i == 0 {
            for (k, r) in refs.iter().enumerate() {
                let (pos, rot, vel) = circle(k).at(t);
                c.set_owned_state(*r, pos, rot, vel);
            }
        }
    });
    assert_eq!(sim.server.entity_count(), 3, "le trafic de l'invité est accepté aussi");
    assert!(sim.clients[1].1.net_id(bob_car).is_some());
    let ambient = |c: &Client| c.remotes.values().filter(|r| r.kind == EntityKind::Ambient).count();
    assert_eq!(ambient(&sim.clients[1].1), 2, "Bob voit les deux voitures d'Alice");
    assert_eq!(ambient(&sim.clients[2].1), 3, "Carol voit celles d'Alice et de Bob");

    // L'hôte part : Bob, arrivé avant Carol, devient hôte et reprend le trafic.
    let (alice_addr, mut alice) = sim.clients.remove(0);
    let bye = alice.disconnect();
    sim.send(alice_addr, SERVER.parse().unwrap(), bye);
    sim.run(1_500_000, &mut |_, _, _| {});
    let bob_id = sim.clients[0].1.id;
    assert_eq!(sim.server.host(), bob_id);
    assert!(sim.clients[0].1.is_host());
    assert_eq!(sim.clients[1].1.host, bob_id);
    let net_ids: Vec<_> = sim.clients[0].1.owned.values().flatten().copied().collect();
    assert_eq!(net_ids.len(), 3, "Bob possède les deux voitures d'Alice et la sienne");
    for n in net_ids {
        assert_eq!(sim.server.owner_of(n), Some(bob_id));
    }
    let gained = sim.clients[0].1.events.iter().filter(|e| matches!(e, Event::OwnershipGained { .. })).count();
    assert_eq!(gained, 2, "le plugin de Bob est prévenu pour chacune");
    assert_eq!(sim.clients[1].1.remotes.len(), 3, "Carol les voit toujours");
}

/// Monde permanent (serveur sur un NAS) : quand tout le monde part, les
/// voitures du trafic restent dans le monde partagé, sans propriétaire ;
/// celui qui revient les reçoit et peut les reprendre. Les passants, eux, partent.
#[test]
fn traffic_stays_in_the_world_when_everyone_leaves() {
    let mut sim = Sim::new(Link { latency_us: 20_000, jitter_us: 5_000, loss: 0.05 }, 31);
    sim.add("alice", "");
    sim.run(500_000, &mut |_, _, _| {});
    let car = sim.clients[0].1.spawn(EntityKind::Ambient, 5);
    let ped = sim.clients[0].1.spawn(EntityKind::AmbientPed, 6);
    sim.run(1_000_000, &mut |_, c, _| {
        c.set_owned_state(car, [10.0, 0.0, 0.0], [0.0; 3], [0.0; 3]);
        c.set_owned_state(ped, [12.0, 0.0, 0.0], [0.0; 3], [0.0; 3]);
    });
    let car_net = sim.clients[0].1.net_id(car).unwrap();
    let (addr, mut alice) = sim.clients.remove(0);
    let bye = alice.disconnect();
    sim.send(addr, SERVER.parse().unwrap(), bye);
    sim.run(1_000_000, &mut |_, _, _| {});
    assert_eq!(sim.server.entity_count(), 1, "la voiture reste, le passant part");
    assert_eq!(sim.server.owner_of(car_net), Some(None), "sans propriétaire");

    // Bob arrive plus tard : il devient hôte, reçoit la voiture et la reprend.
    sim.add("bob", "");
    sim.run(1_000_000, &mut |_, _, _| {});
    let bob_id = sim.clients[0].1.id;
    assert!(sim.clients[0].1.remotes.contains_key(&car_net), "Bob reçoit la voiture restée dans le monde");
    sim.clients[0].1.take_ownership(car_net);
    sim.run(1_000_000, &mut |_, _, _| {});
    assert_eq!(sim.server.owner_of(car_net), Some(bob_id));
}

/// Quand son propriétaire part, une voiture du trafic va à l'hôte s'il est
/// près d'elle ; loin (autre bout de la carte), elle attend sans propriétaire.
/// Plein de voitures : celle sans propriétaire la plus loin laisse sa place.
#[test]
fn far_traffic_waits_for_a_nearby_player_and_makes_room() {
    let mut sim = Sim::new(Link { latency_us: 20_000, jitter_us: 5_000, loss: 0.0 }, 32);
    sim.add("alice", "");
    sim.run(300_000, &mut |_, _, _| {});
    sim.add("bob", "");
    sim.run(500_000, &mut |_, _, _| {});
    let a_ped = sim.clients[0].1.spawn(EntityKind::Player, 1);
    let b_ped = sim.clients[1].1.spawn(EntityKind::Player, 1);
    // Alice (hôte) : une voiture près d'elle et de Bob, une autre à 2 km.
    let near = sim.clients[0].1.spawn(EntityKind::Ambient, 5);
    let far = sim.clients[0].1.spawn(EntityKind::Ambient, 5);
    let drive = |i: usize, c: &mut Client, _t: f64| {
        if i == 0 {
            c.set_owned_state(a_ped, [0.0, 0.0, 0.0], [0.0; 3], [0.0; 3]);
            c.set_owned_state(near, [20.0, 0.0, 0.0], [0.0; 3], [0.0; 3]);
            c.set_owned_state(far, [2000.0, 0.0, 0.0], [0.0; 3], [0.0; 3]);
        } else {
            c.set_owned_state(b_ped, [40.0, 0.0, 0.0], [0.0; 3], [0.0; 3]);
        }
    };
    sim.run(1_000_000, &mut |i, c, t| drive(i, c, t));
    let near_net = sim.clients[0].1.net_id(near).unwrap();
    let far_net = sim.clients[0].1.net_id(far).unwrap();

    let (addr, mut alice) = sim.clients.remove(0);
    let bye = alice.disconnect();
    sim.send(addr, SERVER.parse().unwrap(), bye);
    sim.run(1_000_000, &mut |_, c, _| c.set_owned_state(b_ped, [40.0, 0.0, 0.0], [0.0; 3], [0.0; 3]));
    let bob_id = sim.clients[0].1.id;
    assert_eq!(sim.server.owner_of(near_net), Some(bob_id), "la voiture proche passe à Bob");
    assert_eq!(sim.server.owner_of(far_net), Some(None), "la lointaine attend sans propriétaire");

    // Le monde est plein (cap baissé à 2 pour le test) : Bob partage une voiture
    // de plus, la lointaine sans propriétaire laisse sa place.
    sim.server.set_max_ambient(2);
    let new_car = sim.clients[0].1.spawn(EntityKind::Ambient, 9);
    sim.run(1_000_000, &mut |_, c, _| {
        c.set_owned_state(b_ped, [40.0, 0.0, 0.0], [0.0; 3], [0.0; 3]);
        c.set_owned_state(new_car, [50.0, 0.0, 0.0], [0.0; 3], [0.0; 3]);
    });
    assert!(sim.clients[0].1.net_id(new_car).is_some(), "la nouvelle voiture est acceptée");
    assert_eq!(sim.server.owner_of(far_net), None, "la lointaine sans propriétaire est retirée");
    assert_eq!(sim.server.owner_of(near_net), Some(bob_id), "celle de Bob reste");
}

/// Monde par zones (comme GTA Online) : deux joueurs loin l'un de l'autre
/// partagent chacun le trafic autour d'eux. Quand Alice part, sa voiture va
/// au joueur le plus proche d'elle (Carol), pas à l'hôte resté loin.
#[test]
fn each_player_shares_its_zone_and_the_nearest_inherits() {
    let mut sim = Sim::new(Link { latency_us: 20_000, jitter_us: 5_000, loss: 0.0 }, 33);
    sim.add("bob", ""); // hôte, à l'autre bout de la carte
    sim.run(300_000, &mut |_, _, _| {});
    sim.add("alice", "");
    sim.run(300_000, &mut |_, _, _| {});
    sim.add("carol", "");
    sim.run(500_000, &mut |_, _, _| {});
    let peds: Vec<u32> = (0..3).map(|i| sim.clients[i].1.spawn(EntityKind::Player, 1)).collect();
    let bob_car = sim.clients[0].1.spawn(EntityKind::Ambient, 5);
    let alice_car = sim.clients[1].1.spawn(EntityKind::Ambient, 6);
    let at = [[3000.0, 0.0, 0.0], [0.0, 0.0, 0.0], [60.0, 0.0, 0.0]];
    let drive = move |i: usize, c: &mut Client| {
        c.set_owned_state(peds[i], at[i], [0.0; 3], [0.0; 3]);
        if i == 0 {
            c.set_owned_state(bob_car, [3010.0, 0.0, 0.0], [0.0; 3], [0.0; 3]);
        } else if i == 1 {
            c.set_owned_state(alice_car, [20.0, 0.0, 0.0], [0.0; 3], [0.0; 3]);
        }
    };
    sim.run(1_000_000, &mut |i, c, _| drive(i, c));
    let bob_net = sim.clients[0].1.net_id(bob_car).expect("voiture de l'hôte acceptée");
    let alice_net = sim.clients[1].1.net_id(alice_car).expect("voiture de l'invitée acceptée");
    assert!(sim.clients[2].1.remotes.contains_key(&bob_net) && sim.clients[2].1.remotes.contains_key(&alice_net));

    let carol_id = sim.clients[2].1.id;
    let (addr, mut alice) = sim.clients.remove(1);
    let bye = alice.disconnect();
    sim.send(addr, SERVER.parse().unwrap(), bye);
    sim.run(1_000_000, &mut |i, c, _| drive(if i == 0 { 0 } else { 2 }, c));
    assert_eq!(sim.server.owner_of(alice_net), Some(carol_id), "Carol, à 40 m, reprend la voiture d'Alice");
    assert_eq!(sim.server.owner_of(bob_net), Some(sim.clients[0].1.id), "celle de Bob ne bouge pas");
}

#[test]
fn health_damage_world_and_traffic_handover() {
    let mut sim = Sim::new(Link { latency_us: 20_000, jitter_us: 5_000, loss: 0.05 }, 9);
    sim.add("alice", "");
    sim.run(300_000, &mut |_, _, _| {});
    sim.add("bob", "");
    sim.run(1_000_000, &mut |_, _, _| {});
    let alice_id = sim.clients[0].1.id;
    let bob_id = sim.clients[1].1.id;

    // Alice (hôte) : son personnage, une voiture du trafic avec conducteur, son heure et sa météo.
    let ped = sim.clients[0].1.spawn(EntityKind::Player, 1);
    let car = sim.clients[0].1.spawn(EntityKind::Ambient, 2);
    sim.clients[0].1.set_info(car, |i| i.driver_model = 77);
    sim.clients[0].1.set_info(ped, |i| i.health = 0.5);
    let world = WorldInfo { hour: 21, minute: 30, weather_prev: 1, weather_next: 2, weather_blend: 0.25 };
    sim.clients[0].1.send_world(world);
    // Bob envoie aussi une météo : refusée, il n'est pas l'hôte.
    sim.clients[1].1.send_world(WorldInfo::default());
    sim.run(1_500_000, &mut |i, c, t| {
        if i == 0 {
            let (pos, rot, vel) = circle(0).at(t);
            c.set_owned_state(ped, pos, rot, vel);
            c.set_owned_state(car, pos, rot, vel);
        }
    });
    let bob = &sim.clients[1].1;
    assert!(bob.events.iter().any(|e| matches!(e, Event::World(w) if *w == world)), "Bob reçoit l'heure de l'hôte");
    assert!(!sim.clients[0].1.events.iter().any(|e| matches!(e, Event::World(_))), "la météo de Bob n'est pas relayée");
    assert!(bob.events.iter().any(|e| matches!(e, Event::Rejected(w) if w.contains("météo"))));
    let car_net = sim.clients[0].1.net_id(car).unwrap();
    let ped_net = sim.clients[0].1.net_id(ped).unwrap();
    assert_eq!(bob.remotes[&car_net].info.driver_model, 77, "Bob connaît le modèle du conducteur");
    assert!((bob.remotes[&ped_net].info.health - 0.5).abs() < 1e-6, "Bob connaît la santé d'Alice");

    // Un « coup » énorme (bug vu en jeu : -4800 à chaque image) n'est jamais
    // transmis ; un vrai coup l'est.
    sim.clients[1].1.send_damage(ped_net, 4800.0);
    sim.run(200_000, &mut |_, _, _| {});
    assert!(
        !sim.clients[0].1.events.iter().any(|e| matches!(e, Event::Damaged { .. })),
        "un coup de 4800 points est ignoré par le serveur"
    );
    // Bob frappe la copie du personnage d'Alice : Alice reçoit le coup.
    sim.clients[1].1.send_damage(ped_net, 30.0);
    // Bob s'approche de la voiture du trafic et en prend la propriété (personne au volant).
    sim.clients[1].1.take_ownership(car_net);
    sim.run(1_000_000, &mut |_, _, _| {});
    assert!(sim.clients[0].1.events.iter().any(
        |e| matches!(e, Event::Damaged { local_ref, amount, from } if *local_ref == ped && *amount == 30.0 && *from == bob_id)
    ));
    assert_eq!(sim.server.owner_of(car_net), Some(bob_id), "le trafic passe à l'invité qui s'en approche");
    assert!(sim.clients[0]
        .1
        .events
        .iter()
        .any(|e| matches!(e, Event::OwnershipLost { net_id, .. } if *net_id == car_net)));
    // L'hôte la reprend quand l'invité s'éloigne, conducteur compris.
    sim.clients[0].1.take_ownership(car_net);
    sim.run(1_000_000, &mut |_, _, _| {});
    assert_eq!(sim.server.owner_of(car_net), Some(alice_id));
    assert!(sim.clients[1].1.remotes.contains_key(&car_net), "chez Bob, elle redevient une copie");
}

/// Partie réelle vue en jeu : l'hôte partage ~48 voitures du trafic (avec
/// conducteur) et en change souvent ; l'invité arrive ensuite. Il doit tout
/// recevoir et voir l'hôte bouger.
#[test]
fn guest_joins_busy_host_and_sees_everything() {
    let mut sim = Sim::new(Link { latency_us: 25_000, jitter_us: 5_000, loss: 0.01 }, 21);
    sim.add("alice", "");
    sim.run(300_000, &mut |_, _, _| {});
    let ped = sim.clients[0].1.spawn(EntityKind::Player, 1);
    let mut cars: Vec<u32> = (0..48).map(|k| sim.clients[0].1.spawn(EntityKind::Ambient, 100 + k)).collect();
    sim.run(1_000_000, &mut |_, _, _| {});
    for &r in &cars {
        sim.clients[0].1.set_info(r, |i| i.driver_model = 0xABCDEF);
    }
    let drive = |cars: &Vec<u32>| {
        let cars = cars.clone();
        move |i: usize, c: &mut Client, t: f64| {
            if i == 0 {
                let (pos, rot, vel) = circle(0).at(t);
                c.set_owned_state(ped, pos, rot, vel);
                for (k, r) in cars.iter().enumerate() {
                    let (pos, rot, vel) = circle(k + 1).at(t);
                    c.set_owned_state(*r, pos, rot, vel);
                }
            }
        }
    };
    sim.run(1_000_000, &mut drive(&cars));
    sim.add("bob", "");
    // L'hôte renouvelle son trafic pendant que Bob arrive.
    for round in 0..10 {
        let old = cars.remove(0);
        sim.clients[0].1.despawn(old);
        let r = sim.clients[0].1.spawn(EntityKind::Ambient, 500 + round);
        sim.clients[0].1.set_info(r, |i| i.driver_model = 0x123456);
        cars.push(r);
        sim.run(200_000, &mut drive(&cars));
    }
    sim.run(3_000_000, &mut drive(&cars));
    let d = sim.server.diagnostics(sim.now);
    assert_eq!(d.encode_errors, 0, "aucun paquet trop gros");
    let bob = &sim.clients[1].1;
    assert_eq!(bob.remotes.len(), 49, "Bob voit l'hôte et ses 48 voitures");
    let alice_net = sim.clients[0].1.net_id(ped).unwrap();
    let with_states = bob.remotes.values().filter(|r| !r.buffer.is_empty()).count();
    assert_eq!(with_states, 49, "Bob reçoit les états de toutes les entités de l'hôte");
    assert_eq!(sim.clients[0].1.packets_too_big, 0, "l'hôte n'a perdu aucun datagramme");
    let seen = bob.remotes[&alice_net].buffer.latest().map(|s| s.pos).unwrap();
    let (real, _, _) = circle(0).at(sim.now as f64 / 1e6);
    assert!(dist(seen, real) < 5.0, "Bob voit l'hôte où il est : écart {}", dist(seen, real));
}

/// Endurance : une partie à deux d'une minute sur une connexion Internet
/// moyenne (40 ms, gigue 30 ms, 3 % de perte). L'hôte conduit avec 40 voitures
/// du trafic qu'il renouvelle deux fois par seconde (comme en jeu en roulant en
/// ville) ; l'invité conduit à côté. À la fin, chacun voit exactement les
/// entités de l'autre, au bon endroit, sans paquet perdu pour cause de taille.
#[test]
fn two_player_minute_with_churning_traffic() {
    for seed in [99, 7, 2024] {
        soak(Link { latency_us: 40_000, jitter_us: 30_000, loss: 0.03 }, seed, 1.5);
    }
}

/// Même partie sur une très mauvaise connexion (120 ms, gigue 80 ms, 10 % de
/// perte) : tout finit par arriver, sans fantôme, avec une erreur plus grande.
#[test]
fn two_player_minute_on_a_bad_connection() {
    soak(Link { latency_us: 120_000, jitter_us: 80_000, loss: 0.10 }, 5, 6.0);
}

fn soak(link: Link, seed: u64, tolerance_m: f32) {
    let mut sim = Sim::new(link, seed);
    sim.add("alice", "");
    sim.run(300_000, &mut |_, _, _| {});
    sim.add("bob", "");
    sim.run(500_000, &mut |_, _, _| {});
    let ring =
        |k: u64| Circle { center: [10.0 * (k % 12) as f32, 15.0 * (k % 5) as f32, 30.0], radius: 20.0, speed: 15.0 };
    let a_ped = sim.clients[0].1.spawn(EntityKind::Player, 1);
    let a_car = sim.clients[0].1.spawn(EntityKind::Vehicle, 2);
    let b_ped = sim.clients[1].1.spawn(EntityKind::Player, 1);
    let b_car = sim.clients[1].1.spawn(EntityKind::Vehicle, 2);
    let mut next_k = 0u64;
    let mut cars: Vec<(u32, u64)> = Vec::new();
    for _ in 0..40 {
        cars.push((sim.clients[0].1.spawn(EntityKind::Ambient, 100 + next_k), next_k));
        next_k += 1;
    }
    let me = Circle { center: [0.0, 0.0, 30.0], radius: 30.0, speed: 20.0 };
    let you = Circle { center: [5.0, 5.0, 30.0], radius: 25.0, speed: 18.0 };
    for _step in 0..120 {
        // Renouvellement : la plus vieille voiture sort, une nouvelle entre (avec conducteur).
        let (old, _) = cars.remove(0);
        sim.clients[0].1.despawn(old);
        let r = sim.clients[0].1.spawn(EntityKind::Ambient, 100 + next_k);
        sim.clients[0].1.set_info(r, |i| i.driver_model = 0xD00D);
        cars.push((r, next_k));
        next_k += 1;
        let snapshot = cars.clone();
        sim.run(500_000, &mut |i, c, t| {
            if i == 0 {
                let (p, r, v) = me.at(t);
                c.set_owned_state(a_ped, p, r, v);
                c.set_owned_state(a_car, p, r, v);
                for (car, k) in &snapshot {
                    let (p, r, v) = ring(*k).at(t);
                    c.set_owned_state(*car, p, r, v);
                }
            } else {
                let (p, r, v) = you.at(t);
                c.set_owned_state(b_ped, p, r, v);
                c.set_owned_state(b_car, p, r, v);
            }
        });
    }
    // Laisse le canal fiable finir les derniers retraits.
    let snapshot = cars.clone();
    sim.run(2_000_000, &mut |i, c, t| {
        if i == 0 {
            for (car, k) in &snapshot {
                let (p, r, v) = ring(*k).at(t);
                c.set_owned_state(*car, p, r, v);
            }
            let (p, r, v) = me.at(t);
            c.set_owned_state(a_ped, p, r, v);
            c.set_owned_state(a_car, p, r, v);
        } else {
            let (p, r, v) = you.at(t);
            c.set_owned_state(b_ped, p, r, v);
            c.set_owned_state(b_car, p, r, v);
        }
    });

    let (alice, bob) = (&sim.clients[0].1, &sim.clients[1].1);
    assert!(alice.is_connected() && bob.is_connected(), "personne n'a été déconnecté");
    assert_eq!(alice.packets_too_big + bob.packets_too_big, 0);
    assert_eq!(sim.server.diagnostics(sim.now).encode_errors, 0);
    // Exactement les mêmes entités des deux côtés : ni fantôme, ni manquante.
    let alice_ids: std::collections::BTreeSet<_> = alice.owned.values().flatten().copied().collect();
    let bob_ids: std::collections::BTreeSet<_> = bob.owned.values().flatten().copied().collect();
    assert_eq!(alice_ids.len(), 42);
    assert_eq!(
        bob.remotes.keys().copied().collect::<std::collections::BTreeSet<_>>(),
        alice_ids,
        "Bob voit tout le monde d'Alice"
    );
    assert_eq!(alice.remotes.keys().copied().collect::<std::collections::BTreeSet<_>>(), bob_ids, "Alice voit Bob");
    assert_eq!(sim.server.entity_count(), 44, "aucune entité oubliée sur le serveur");
    // Positions : copies interpolées comparées à la vérité au même instant serveur.
    let t = bob.render_time(sim.now);
    let ts = t as f64 / 1e6;
    let mut worst = 0.0f32;
    for (car, k) in &cars {
        let net = alice.net_id(*car).unwrap();
        let s = bob.remotes[&net].buffer.sample(t).expect("états reçus");
        worst = worst.max(dist(s.pos, ring(*k).at(ts).0));
    }
    let s = bob.remotes[&alice.net_id(a_ped).unwrap()].buffer.sample(t).unwrap();
    worst = worst.max(dist(s.pos, me.at(ts).0));
    let ta = alice.render_time(sim.now);
    let s = alice.remotes[&bob.net_id(b_ped).unwrap()].buffer.sample(ta).unwrap();
    let back = dist(s.pos, you.at(ta as f64 / 1e6).0);
    assert!(worst < tolerance_m, "graine {seed} : Bob voit les entités d'Alice à {worst:.2} m (max {tolerance_m})");
    assert!(back < tolerance_m, "graine {seed} : Alice voit Bob à {back:.2} m (max {tolerance_m})");
    // Le conducteur des nouvelles voitures est connu de Bob.
    let last = alice.net_id(cars.last().unwrap().0).unwrap();
    assert_eq!(bob.remotes[&last].info.driver_model, 0xD00D);
}

/// Passage de voitures du trafic de l'hôte à l'invité et retour, sur une
/// connexion avec perte : à chaque instant une voiture a un seul pilote, et à
/// la fin tout le monde est d'accord sur qui possède quoi.
#[test]
fn traffic_goes_to_guest_and_back_on_lossy_link() {
    let mut sim = Sim::new(Link { latency_us: 50_000, jitter_us: 40_000, loss: 0.05 }, 3);
    sim.add("alice", "");
    sim.run(300_000, &mut |_, _, _| {});
    sim.add("bob", "");
    sim.run(500_000, &mut |_, _, _| {});
    let ring = |k: usize| Circle { center: [8.0 * k as f32, 0.0, 30.0], radius: 15.0, speed: 12.0 };
    let refs: Vec<u32> = (0..20).map(|k| sim.clients[0].1.spawn(EntityKind::Ambient, 300 + k as u64)).collect();
    sim.run(1_000_000, &mut |_, _, _| {});
    let nets: Vec<NetId> = refs.iter().map(|r| sim.clients[0].1.net_id(*r).unwrap()).collect();
    let k_of: std::collections::HashMap<NetId, usize> = nets.iter().enumerate().map(|(k, n)| (*n, k)).collect();
    // Chaque joueur pilote ce qu'il possède, où qu'il l'ait obtenu.
    let mut drive = |_: usize, c: &mut Client, t: f64| {
        let owned: Vec<(u32, NetId)> = c.owned.iter().filter_map(|(r, n)| n.map(|n| (*r, n))).collect();
        for (r, n) in owned {
            if let Some(k) = k_of.get(&n) {
                let (p, rot, v) = ring(*k).at(t);
                c.set_owned_state(r, p, rot, v);
            }
        }
    };
    sim.run(1_000_000, &mut drive);
    for n in &nets[5..10] {
        sim.clients[1].1.take_ownership(*n);
    }
    sim.run(3_000_000, &mut drive);
    for n in &nets[5..10] {
        assert_eq!(sim.server.owner_of(*n), Some(sim.clients[1].1.id), "Bob pilote la voiture {n}");
        assert!(!sim.clients[0].1.owned.values().any(|o| *o == Some(*n)), "Alice ne la pilote plus");
        assert!(sim.clients[0].1.remotes.contains_key(n), "Alice en a une copie");
    }
    for n in &nets[5..10] {
        sim.clients[0].1.take_ownership(*n);
    }
    sim.run(3_000_000, &mut drive);
    let alice_id = sim.clients[0].1.id;
    for n in &nets {
        assert_eq!(sim.server.owner_of(*n), Some(alice_id), "tout revient à l'hôte");
        assert!(sim.clients[0].1.owned.values().any(|o| *o == Some(*n)), "Alice pilote {n}");
        assert!(sim.clients[1].1.remotes.contains_key(n), "Bob en a une copie");
        assert!(!sim.clients[1].1.owned.values().any(|o| *o == Some(*n)), "Bob ne pilote plus {n}");
    }
    // Et Bob la voit au bon endroit.
    let bob = &sim.clients[1].1;
    let t = bob.render_time(sim.now);
    for (k, n) in nets.iter().enumerate() {
        let s = bob.remotes[n].buffer.sample(t).expect("états reçus après le retour");
        let e = dist(s.pos, ring(k).at(t as f64 / 1e6).0);
        assert!(e < 3.0, "voiture {n} : écart {e:.2} m après le retour");
    }
}

/// Vu en jeu (20/12) : l'hôte n'a plus rien envoyé pendant plus de 10 s (délai de l'époque), le
/// serveur l'a expulsé et donné l'hôte à l'invité, mais le jeu de l'hôte
/// continuait seul sans le savoir : plus rien n'était synchronisé. Désormais
/// son client s'aperçoit du silence, se reconnecte, et tout repart.
#[test]
fn expelled_host_reconnects_and_everything_resyncs() {
    let mut sim = Sim::new(Link { latency_us: 30_000, jitter_us: 10_000, loss: 0.02 }, 11);
    sim.add("alice", "");
    sim.run(300_000, &mut |_, _, _| {});
    sim.add("bob", "");
    sim.run(500_000, &mut |_, _, _| {});
    let me = Circle { center: [0.0, 0.0, 30.0], radius: 30.0, speed: 15.0 };
    let you = Circle { center: [5.0, 5.0, 30.0], radius: 25.0, speed: 12.0 };
    // Chaque joueur (re)partage son personnage quand il n'en a pas : c'est ce que
    // fait le plugin après l'événement Disconnected.
    let mut drive = |i: usize, c: &mut Client, t: f64| {
        if !c.is_connected() {
            return;
        }
        if c.owned.is_empty() {
            c.spawn(EntityKind::Player, 1);
        }
        let (p, r, v) = if i == 0 { me.at(t) } else { you.at(t) };
        let refs: Vec<u32> = c.owned.keys().copied().collect();
        for local in refs {
            c.set_owned_state(local, p, r, v);
        }
    };
    sim.run(2_000_000, &mut drive);
    assert!(sim.clients[0].1.is_host());
    // Le jeu d'Alice n'envoie plus rien pendant 22 s : le serveur l'expulse (20 s).
    sim.mute = Some(0);
    sim.run(22_000_000, &mut drive);
    sim.mute = None;
    sim.run(8_000_000, &mut drive);
    assert!(sim.reconnects >= 1, "Alice s'est reconnectée");
    assert!(sim.clients[0].1.events.iter().any(|e| matches!(e, Event::Disconnected)), "le jeu est prévenu");
    let (alice, bob) = (&sim.clients[0].1, &sim.clients[1].1);
    assert!(alice.is_connected() && bob.is_connected());
    assert_eq!(sim.server.player_count(), 2, "pas de session fantôme");
    // Chacun voit exactement l'autre, au bon endroit.
    let a_net = alice.owned.values().flatten().copied().next().expect("Alice repartagée");
    let b_net = bob.owned.values().flatten().copied().next().unwrap();
    assert_eq!(bob.remotes.keys().copied().collect::<Vec<_>>(), vec![a_net], "Bob ne voit que le nouvel Alice");
    assert_eq!(alice.remotes.keys().copied().collect::<Vec<_>>(), vec![b_net]);
    let t = bob.render_time(sim.now);
    let e = dist(bob.remotes[&a_net].buffer.sample(t).unwrap().pos, me.at(t as f64 / 1e6).0);
    assert!(e < 1.5, "Bob voit Alice à {e:.2} m");
    assert_eq!(alice.host, bob.host, "les deux sont d'accord sur l'hôte");
}

/// Gestes : le saut et les tirs d'Alice arrivent chez Bob, dans l'ordre et
/// malgré les pertes ; Bob ne peut pas annoncer de gestes pour le personnage
/// d'Alice.
#[test]
fn jumps_and_shots_reach_the_other_player() {
    let mut sim = Sim::new(Link { latency_us: 40_000, jitter_us: 10_000, loss: 0.10 }, 47);
    sim.add("alice", "");
    sim.run(300_000, &mut |_, _, _| {});
    sim.add("bob", "");
    sim.run(1_000_000, &mut |_, _, _| {});
    let me = sim.clients[0].1.spawn(EntityKind::Player, 1);
    sim.run(1_000_000, &mut |i, c, t| {
        if i == 0 {
            let (pos, rot, vel) = circle(0).at(t);
            c.set_owned_state(me, pos, rot, vel);
        }
    });
    let me_net = sim.clients[0].1.net_id(me).unwrap();
    let jump = PedAction { flags: PedAction::JUMP, shots: 0, aim_pitch: 0.0, aim_yaw: 90.0 };
    let fire = PedAction { flags: 0, shots: 9, aim_pitch: -5.0, aim_yaw: 45.0 };
    sim.clients[0].1.send_action(me, jump);
    sim.clients[0].1.send_action(me, fire);
    // Bob essaie d'annoncer un geste du personnage d'Alice.
    sim.clients[1].1.send_raw(Message::Action { net_id: me_net, action: jump });
    sim.run(2_000_000, &mut |_, _, _| {});

    let got: Vec<PedAction> = sim.clients[1]
        .1
        .events
        .iter()
        .filter_map(|e| match e {
            Event::Action { net_id, action } if *net_id == me_net => Some(*action),
            _ => None,
        })
        .collect();
    assert_eq!(got.len(), 2, "Bob reçoit les deux gestes d'Alice, une seule fois chacun");
    assert_eq!(got[0], jump);
    assert_eq!(got[1].shots, MAX_SHOTS_PER_ACTION, "les tirs sont plafonnés par le serveur");
    assert_eq!(got[1].aim_yaw, 45.0);
    assert!(sim.clients[1].1.events.iter().any(|e| matches!(e, Event::Rejected(w) if w.contains("gestes"))));
    assert!(
        !sim.clients[0].1.events.iter().any(|e| matches!(e, Event::Action { .. })),
        "Alice ne reçoit pas ses propres gestes, ni ceux annoncés à sa place"
    );
}

/// Voitures garées de l'hôte : envoyées 5 fois par seconde au lieu de 30
/// tant qu'elles ne bougent pas, sans jamais passer en « figée » chez l'autre
/// joueur ; celle qu'on pousse repart tout de suite à 30 états par seconde.
#[test]
fn parked_cars_cost_little_and_still_follow_when_pushed() {
    let mut sim = Sim::new(Link { latency_us: 40_000, jitter_us: 10_000, loss: 0.05 }, 53);
    sim.add("alice", "");
    sim.run(300_000, &mut |_, _, _| {});
    sim.add("bob", "");
    sim.run(1_000_000, &mut |_, _, _| {});
    let parked: Vec<u32> = (0..30).map(|i| sim.clients[0].1.spawn(EntityKind::Ambient, 200 + i)).collect();
    let spot = |i: usize| [10.0 * i as f32, 50.0, 30.0];
    let pushed_at = 4.0;
    let pushed = |t: f64| -> ([f32; 3], [f32; 3]) {
        // Voiture 0 : poussée à 3 m/s vers l'est à partir de pushed_at.
        let dt = (t - pushed_at).max(0.0) as f32;
        let v = if t >= pushed_at { 3.0 } else { 0.0 };
        ([dt * 3.0, 50.0, 30.0], [v, 0.0, 0.0])
    };
    let mut drive = |i: usize, c: &mut Client, t: f64| {
        if i == 0 {
            for (k, r) in parked.iter().enumerate() {
                let (pos, vel) = if k == 0 { pushed(t) } else { (spot(k), [0.0; 3]) };
                c.set_owned_state(*r, pos, [0.0, 0.0, 90.0], vel);
            }
        }
    };
    sim.run(1_000_000, &mut drive);
    let nets: Vec<NetId> = parked.iter().map(|r| sim.clients[0].1.net_id(*r).unwrap()).collect();
    let skipped_before = sim.clients[0].1.idle_skipped;
    let sent_before = sim.clients[0].1.states_sent;
    let mut stale = 0;
    while sim.now < (pushed_at * 1e6) as u64 {
        sim.run(20_000, &mut drive);
        let now = sim.now;
        let bob = &mut sim.clients[1].1;
        for n in &nets {
            if let Some((_, s)) = bob.remote_command(*n, None, now) {
                stale += usize::from(matches!(s.mode, nonovi_sync::Mode::Stale { .. }));
            }
        }
    }
    let skipped = sim.clients[0].1.idle_skipped - skipped_before;
    let sent = sim.clients[0].1.states_sent - sent_before;
    eprintln!("voitures garées : {sent} états envoyés, {skipped} évités");
    assert!(skipped > 3 * sent, "au moins 75 % des états évités : {sent} envoyés, {skipped} évités");
    assert_eq!(stale, 0, "aucune voiture garée ne passe en « figée » chez Bob");

    // Poussée : 1 s après, la copie suit à moins de 1,5 m.
    sim.run(1_000_000, &mut drive);
    let truth = pushed(sim.now as f64 / 1e6).0;
    let shown = sim.clients[1].1.remotes[&nets[0]].puppet.expect("copie").pos;
    let err = dist(shown, truth);
    assert!(err < 1.5, "la voiture poussée est suivie ({err:.2} m)");
}

/// Dégâts des véhicules : une voiture neuve est annoncée « neuve » (pas de
/// moteur à 0 au premier envoi), puis ses dégâts et son état d'épave arrivent
/// chez l'autre joueur, y compris après un changement de conducteur.
#[test]
fn vehicle_damage_reaches_the_other_player() {
    let mut sim = Sim::new(Link { latency_us: 30_000, jitter_us: 8_000, loss: 0.05 }, 61);
    sim.add("alice", "");
    sim.run(300_000, &mut |_, _, _| {});
    sim.add("bob", "");
    sim.run(1_000_000, &mut |_, _, _| {});
    let car = sim.clients[0].1.spawn(EntityKind::Vehicle, 9);
    let drive = |i: usize, c: &mut Client, t: f64| {
        if i == 0 {
            let (pos, rot, vel) = circle(0).at(t);
            c.set_owned_state(car, pos, rot, vel);
        }
    };
    sim.run(1_000_000, &mut { drive });
    // Un autre réglage (conducteur) part avant toute lecture des dégâts.
    let alice = sim.clients[0].1.id;
    sim.clients[0].1.set_info(car, |i| i.seats = vec![alice]);
    sim.run(1_000_000, &mut { drive });
    let net = sim.clients[0].1.net_id(car).unwrap();
    let info = &sim.clients[1].1.remotes[&net].info;
    assert_eq!((info.body_health, info.engine_health), (1.0, 1.0), "voiture neuve chez Bob");

    sim.clients[0].1.set_info(car, |i| {
        i.body_health = 0.45;
        i.engine_health = 0.2;
    });
    sim.run(1_000_000, &mut { drive });
    let info = &sim.clients[1].1.remotes[&net].info;
    assert_eq!((info.body_health, info.engine_health, info.dead), (0.45, 0.2, false));

    sim.clients[0].1.set_info(car, |i| i.dead = true);
    sim.run(1_000_000, &mut { drive });
    assert!(sim.clients[1].1.remotes[&net].info.dead, "l'épave arrive chez Bob");
}

/// Étoiles de recherche : celles d'Alice arrivent chez Bob, et leur retour à 0 aussi.
#[test]
fn wanted_stars_reach_the_other_player() {
    let mut sim = Sim::new(Link { latency_us: 30_000, jitter_us: 8_000, loss: 0.05 }, 67);
    sim.add("alice", "");
    sim.run(300_000, &mut |_, _, _| {});
    sim.add("bob", "");
    sim.run(1_000_000, &mut |_, _, _| {});
    let me = sim.clients[0].1.spawn(EntityKind::Player, 1);
    let drive = |i: usize, c: &mut Client, t: f64| {
        if i == 0 {
            let (pos, rot, vel) = circle(0).at(t);
            c.set_owned_state(me, pos, rot, vel);
        }
    };
    sim.run(1_000_000, &mut { drive });
    let net = sim.clients[0].1.net_id(me).unwrap();
    sim.clients[0].1.set_info(me, |i| i.wanted = 3);
    sim.run(1_000_000, &mut { drive });
    assert_eq!(sim.clients[1].1.remotes[&net].info.wanted, 3);
    sim.clients[0].1.set_info(me, |i| i.wanted = 0);
    sim.run(1_000_000, &mut { drive });
    assert_eq!(sim.clients[1].1.remotes[&net].info.wanted, 0);
}

/// Conducteur et passager dans la même voiture, puis le conducteur (l'hôte)
/// quitte la partie : la voiture reste, figée, le passager devient hôte et
/// peut prendre le volant ; la partie continue sans lui.
#[test]
fn passenger_takes_the_wheel_when_the_host_driver_leaves() {
    let mut sim = Sim::new(Link { latency_us: 35_000, jitter_us: 10_000, loss: 0.05 }, 71);
    sim.add("alice", "");
    sim.run(300_000, &mut |_, _, _| {});
    sim.add("bob", "");
    sim.run(1_000_000, &mut |_, _, _| {});
    let alice_id = sim.clients[0].1.id;
    let bob_id = sim.clients[1].1.id;
    let car = sim.clients[0].1.spawn(EntityKind::Vehicle, 5);
    let alice_ped = sim.clients[0].1.spawn(EntityKind::Player, 1);
    let bob_ped = sim.clients[1].1.spawn(EntityKind::Player, 2);
    let mut drive = |i: usize, c: &mut Client, t: f64| {
        let (pos, rot, vel) = circle(0).at(t);
        if i == 0 {
            c.set_owned_state(car, pos, rot, vel);
            c.set_owned_state(alice_ped, pos, rot, vel);
        } else {
            c.set_owned_state(bob_ped, pos, rot, vel);
        }
    };
    sim.run(1_000_000, &mut drive);
    let car_net = sim.clients[0].1.net_id(car).unwrap();
    sim.clients[0].1.set_info(car, |i| i.seats = vec![alice_id]);
    sim.clients[1].1.set_info(bob_ped, |i| i.passenger_of = Some((car_net, 0)));
    sim.run(1_000_000, &mut drive);

    // Chacun voit l'autre à sa place dans la voiture.
    let bob = &sim.clients[1].1;
    assert_eq!(bob.remotes[&car_net].info.seats.first().copied().flatten(), alice_id, "Bob voit Alice au volant");
    let bob_ped_net = sim.clients[1].1.net_id(bob_ped).unwrap();
    assert_eq!(sim.clients[0].1.remotes[&bob_ped_net].info.passenger_of, Some((car_net, 0)), "Alice voit Bob passager");
    // Tant qu'Alice conduit, Bob ne peut pas prendre le volant.
    sim.clients[1].1.take_ownership(car_net);
    sim.run(1_000_000, &mut drive);
    assert_eq!(sim.clients[1].1.remotes[&car_net].owner, alice_id, "refusé tant qu'Alice conduit");

    // Alice part.
    let (alice_addr, mut alice) = sim.clients.remove(0);
    let bye = alice.disconnect();
    sim.send(alice_addr, SERVER.parse().unwrap(), bye);
    let mut drive_bob = |_: usize, c: &mut Client, t: f64| {
        let (pos, rot, vel) = circle(0).at(t);
        c.set_owned_state(bob_ped, pos, rot, vel);
    };
    sim.run(2_000_000, &mut drive_bob);
    let bob = &sim.clients[0].1;
    assert_eq!(bob.host, bob_id, "Bob devient l'hôte");
    assert!(bob.remotes.contains_key(&car_net), "la voiture reste dans le monde");
    assert_eq!(bob.remotes[&car_net].owner, None, "figée, sans propriétaire");
    assert!(bob.remotes[&car_net].info.seats.iter().all(|s| s.is_none()), "le volant est libre");

    // Bob prend le volant.
    sim.clients[0].1.take_ownership(car_net);
    sim.run(1_000_000, &mut drive_bob);
    let bob = &sim.clients[0].1;
    assert!(bob.owned.values().any(|n| *n == Some(car_net)), "Bob possède la voiture");
}

/// Le serveur ne tourne pas au rythme du joueur (ici 25 Hz contre 30 envois/s,
/// en vrai : images du jeu irrégulières, horloges différentes). Avant, seul le
/// dernier état de chaque tick était relayé et un état sur six était perdu en
/// route, même sur un réseau parfait (constat de VI-MP, docs/SYNC-V2.md).
#[test]
fn every_state_reaches_the_other_player_whatever_the_server_rhythm() {
    let link = Link { latency_us: 20_000, jitter_us: 0, loss: 0.0 };
    let mut sim = Sim::new(link, 7);
    sim.server_tick_us = 40_000;
    let a = sim.add("alice", "");
    let b = sim.add("bob", "");
    let mut veh = None;
    sim.run(3_000_000, &mut |i, c, _| {
        if i == a && veh.is_none() && c.is_connected() {
            veh = Some(c.spawn(EntityKind::Vehicle, 0xdead_beef));
        }
    });
    let r = veh.expect("alice connectée");
    let mut drive = |i: usize, c: &mut Client, t: f64| {
        if i == a {
            let (p, rot, v) = circle(0).at(t);
            c.set_owned_state(r, p, rot, v);
        }
    };
    sim.run(3_000_000, &mut drive);
    let net = sim.clients[a].1.net_id(r).expect("véhicule créé");
    let mut lens = Vec::new();
    for _ in 0..40 {
        sim.run(250_000, &mut drive);
        lens.push(sim.clients[b].1.remotes.get(&net).expect("bob voit le véhicule").buffer.len());
    }
    // Fenêtre de 1 s gardée par le tampon : ~31 états si rien ne se perd.
    let min = *lens.iter().min().unwrap();
    assert!(min >= 29, "états reçus par seconde : {lens:?}");
}

/// Point GPS : celui d'Alice arrive chez Bob, puis son retrait aussi ; et la
/// perte mesurée côté client suit à peu près celle du lien.
#[test]
fn waypoint_reaches_the_other_player_and_loss_is_measured() {
    let mut sim = Sim::new(Link { latency_us: 30_000, jitter_us: 8_000, loss: 0.10 }, 73);
    sim.add("alice", "");
    sim.run(300_000, &mut |_, _, _| {});
    sim.add("bob", "");
    sim.run(1_000_000, &mut |_, _, _| {});
    let me = sim.clients[0].1.spawn(EntityKind::Player, 1);
    let drive = |i: usize, c: &mut Client, t: f64| {
        if i == 0 {
            let (pos, rot, vel) = circle(0).at(t);
            c.set_owned_state(me, pos, rot, vel);
        }
    };
    sim.run(1_000_000, &mut { drive });
    let net = sim.clients[0].1.net_id(me).unwrap();
    sim.clients[0].1.set_info(me, |i| i.waypoint = Some([120.0, -45.5, 30.0]));
    sim.run(1_000_000, &mut { drive });
    assert_eq!(sim.clients[1].1.remotes[&net].info.waypoint, Some([120.0, -45.5, 30.0]));
    sim.clients[0].1.set_info(me, |i| i.waypoint = None);
    sim.run(1_000_000, &mut { drive });
    assert_eq!(sim.clients[1].1.remotes[&net].info.waypoint, None);

    let now = sim.now;
    let bob = &sim.clients[1].1;
    let (loss, hz) = (bob.download_loss_pct(now), bob.recv_rate_hz(now));
    assert!((3.0..=20.0).contains(&loss), "perte mesurée {loss:.1} % pour 10 % sur le lien");
    assert!(hz > 15.0, "cadence de réception {hz:.1} paquets/s");
}

/// Audit de désynchronisation (étape 0) : le jeu de B mesure son monde et
/// l'envoie toutes les 2 s ; le client y ajoute l'écart de ses copies. Le
/// serveur le garde pour la page de diagnostic, et le datagramme de séquence
/// 0 ne fausse pas la mesure de la perte.
#[test]
fn sync_audit_reaches_the_diagnostics_page() {
    let mut sim = Sim::new(Link { latency_us: 20_000, jitter_us: 5_000, loss: 0.0 }, 21);
    sim.add("alice", "");
    let b = sim.add("bob", "");
    let mut veh = None;
    let mut next_audit = 0.0;
    sim.run(9_000_000, &mut |i, c, t| {
        if i == 0 {
            if veh.is_none() && c.is_connected() {
                veh = Some(c.spawn(EntityKind::Vehicle, 0xdead_beef));
            }
            if let Some(r) = veh {
                let (p, rot, v) = circle(0).at(t);
                c.set_owned_state(r, p, rot, v);
            }
        } else if c.is_connected() && t >= next_audit {
            next_audit = t + 2.0;
            c.send_audit(SyncAudit {
                game_vehicles: 12,
                private_vehicles: 3,
                game_peds: 20,
                private_peds: 9,
                failed_models: vec![0xbad],
                create_failed: 1,
                spawn: SpawnProbe { mode: SpawnProbe::MODE_BLOCK_PEDS, ped_blocked: 4, ..Default::default() },
                ..Default::default()
            });
        }
    });
    let d = sim.server.diagnostics(sim.now);
    let bob = d.clients.iter().find(|c| c.name == "bob").expect("bob connecté");
    let a = bob.audit.as_ref().expect("audit reçu par le serveur");
    assert_eq!((a.game_vehicles, a.private_vehicles, a.private_peds), (12, 3, 9));
    assert_eq!(a.failed_models, vec![0xbad]);
    assert_eq!(bob.audit_failed_models, vec!["0xbad".to_string()]);
    assert_eq!(a.spawn.mode, SpawnProbe::MODE_BLOCK_PEDS);
    assert!(a.vehicle_error_p95_m > 0.0 && a.vehicle_error_p95_m < 2.0, "écart p95 {}", a.vehicle_error_p95_m);
    assert_eq!(a.ped_error_p95_m, 0.0, "aucun personnage copié");
    assert!(bob.loss_pct == 0.0, "la séquence 0 n'est pas comptée comme perte ({} %)", bob.loss_pct);
    assert!(bob.audit_age_ms.unwrap() < 2_500);
    assert!(sim.clients[b].1.last_audit().is_some());
}

/// Bug du 21/12 : un joueur qui revient trouve des dizaines de voitures,
/// chacune avec son aspect complet. Le serveur mettait 16 messages fiables
/// (~700 octets chacun) dans un seul datagramme, trop gros, refusé à chaque
/// tick : le joueur ne recevait plus rien. Ils doivent maintenant tous
/// arriver.
#[test]
fn joiner_receives_many_cars_with_full_look() {
    let mut sim = Sim::new(Link { latency_us: 20_000, jitter_us: 5_000, loss: 0.02 }, 24);
    sim.add("alice", "");
    sim.run(500_000, &mut |_, _, _| {});
    let look: Vec<u32> = (0..MAX_LOOK_ITEMS as u32).map(|i| u32::MAX - i).collect();
    let cars: Vec<u32> = (0..40).map(|_| sim.clients[0].1.spawn(EntityKind::Ambient, 77)).collect();
    for &car in &cars {
        sim.clients[0].1.set_info(car, |i| i.look = look.clone());
    }
    sim.run(3_000_000, &mut |i, c, _| {
        if i == 0 {
            for (k, &car) in cars.iter().enumerate() {
                c.set_owned_state(car, [k as f32 * 5.0, 0.0, 30.0], [0.0; 3], [0.0; 3]);
            }
        }
    });
    sim.add("bob", "");
    sim.run(4_000_000, &mut |_, _, _| {});
    let bob = &sim.clients[1].1;
    assert!(bob.is_connected(), "Bob est connecté");
    let with_look = bob.remotes.values().filter(|r| r.info.look == look).count();
    assert_eq!(with_look, 40, "Bob reçoit les 40 voitures avec leur aspect");
    assert_eq!(sim.server.diagnostics(sim.now).encode_errors, 0, "aucun datagramme trop gros");
}
