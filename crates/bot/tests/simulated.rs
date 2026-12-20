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
                self.next_server_tick += 1_000_000 / 30;
                for (dst, b) in self.server.tick(self.now) {
                    self.send(server, dst, b);
                }
            }
            // Image du jeu chez chaque client.
            if self.now % FRAME_US < STEP_US {
                let t = self.now as f64 / 1e6;
                let mut out = Vec::new();
                for (i, (addr, c)) in self.clients.iter_mut().enumerate() {
                    drive(i, c, t);
                    c.step_puppets(self.now, FRAME_US as f32 / 1e6);
                    for b in c.tick(self.now) {
                        out.push((*addr, b));
                    }
                }
                for (from, b) in out {
                    self.send(from, server, b);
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

/// Monde de l'hôte : seul l'hôte partage son trafic, et s'il part, le plus
/// ancien des joueurs restants devient hôte et reprend ses véhicules du trafic.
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

    // Un invité ne peut pas partager de trafic.
    sim.clients[1].1.spawn(EntityKind::Ambient, 5);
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
    assert_eq!(sim.server.entity_count(), 2, "le trafic de l'invité est refusé");
    assert!(sim.clients[1].1.events.iter().any(|e| matches!(e, Event::Rejected(w) if w.contains("hôte"))));
    for (_, c) in &sim.clients[1..] {
        assert_eq!(c.remotes.values().filter(|r| r.kind == EntityKind::Ambient).count(), 2);
    }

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
    assert_eq!(net_ids.len(), 2, "Bob possède les deux voitures du trafic");
    for n in net_ids {
        assert_eq!(sim.server.owner_of(n), Some(bob_id));
    }
    let gained = sim.clients[0].1.events.iter().filter(|e| matches!(e, Event::OwnershipGained { .. })).count();
    assert_eq!(gained, 2, "le plugin de Bob est prévenu pour chacune");
    assert_eq!(sim.clients[1].1.remotes.len(), 2, "Carol les voit toujours");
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
