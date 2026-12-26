#![allow(clippy::unwrap_used, clippy::expect_used)]
//! Automatic LAN discovery feeding PLAY: the effective endpoint and game environment, the
//! chooser when several hosts answer, and the bounded fallback when none does.

mod common;

use std::io::{Read, Write};
use std::net::TcpListener;
use std::path::Path;
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::sync::Arc;
use std::time::{Duration, Instant};

use common::sfo;
use exmbo_launcher::core::i18n::tr;
use exmbo_launcher::core::invite::parse_invite;
use exmbo_launcher::core::server::{DiscoveredHost, StartupDiscovery};
use exmbo_launcher::ui::app::{self, Message, State};
use exmbo_launcher::ui::home;
use exmbo_launcher::ui::pages::server::ServerMessage;
use exmbo_launcher::ui::play::{self, GameState};
use exmbo_launcher::ui::widgets::modal::{Modal, ModalKind};
use serde_json::json;

/// These tests share loopback ports and OS probe timings; running them in parallel makes query
/// counts and wait windows depend on the other tests. Serialise the whole binary.
static NETWORK_TEST_LOCK: std::sync::Mutex<()> = std::sync::Mutex::new(());

fn serial() -> std::sync::MutexGuard<'static, ()> {
    NETWORK_TEST_LOCK
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner)
}

/// Mock discovery replies must name the address they came from, so the responder answers from
/// this loopback address. Distinct hosts then differ by TCP port.
const HOST_ADDR: &str = "127.0.0.2";
const HOST_ENDPOINT: &str = "127.0.0.2:31333";
const SECOND_ENDPOINT: &str = "127.0.0.2:31334";

/// A loopback UDP responder that counts queries and answers with `replies`.
struct Responder {
    port: u16,
    queries: Arc<AtomicUsize>,
    stop: Arc<AtomicBool>,
    handle: Option<std::thread::JoinHandle<()>>,
}

impl Responder {
    fn start(replies: Vec<DiscoveredHost>) -> Responder {
        Self::start_on(replies, 1)
    }

    /// Replies to query number `reply_on` and every later one; earlier queries stay unanswered.
    fn start_on(replies: Vec<DiscoveredHost>, reply_on: usize) -> Responder {
        let socket = std::net::UdpSocket::bind("127.0.0.1:0").unwrap();
        socket
            .set_read_timeout(Some(Duration::from_millis(100)))
            .unwrap();
        // A separate reply socket: its source address is what a real host advertises, and the
        // launcher now rejects a payload address that differs from the datagram source.
        let reply = std::net::UdpSocket::bind((HOST_ADDR, 0)).unwrap();
        let port = socket.local_addr().unwrap().port();
        let queries = Arc::new(AtomicUsize::new(0));
        let stop = Arc::new(AtomicBool::new(false));
        let q = Arc::clone(&queries);
        let s = Arc::clone(&stop);
        let handle = std::thread::spawn(move || {
            let mut buf = [0u8; 64];
            let mut seen = 0usize;
            while !s.load(Ordering::Relaxed) {
                if let Ok((n, from)) = socket.recv_from(&mut buf) {
                    if &buf[..n] != b"GVNET1 ?" {
                        continue;
                    }
                    seen += 1;
                    q.fetch_add(1, Ordering::Relaxed);
                    if seen < reply_on {
                        continue;
                    }
                    for host in &replies {
                        let line = format!("GVNET1 {}", serde_json::to_string(host).unwrap());
                        let _ = reply.send_to(line.as_bytes(), from);
                    }
                }
            }
        });
        Responder {
            port,
            queries,
            stop,
            handle: Some(handle),
        }
    }

    fn count(&self) -> usize {
        self.queries.load(Ordering::Relaxed)
    }
}

impl Drop for Responder {
    fn drop(&mut self) {
        self.stop.store(true, Ordering::Relaxed);
        if let Some(handle) = self.handle.take() {
            let _ = handle.join();
        }
    }
}

/// A loopback TCP server for the Local main probe. `http` answers `GET /status` with `{}`, which
/// is enough for the status check; the plain form accepts and closes, as the TCP check needs.
struct Loopback {
    port: u16,
    stop: Arc<AtomicBool>,
    handle: Option<std::thread::JoinHandle<()>>,
}

impl Loopback {
    fn start(port: u16, http: bool) -> Loopback {
        let listener = TcpListener::bind(("127.0.0.1", port)).unwrap();
        let port = listener.local_addr().unwrap().port();
        listener.set_nonblocking(true).unwrap();
        let stop = Arc::new(AtomicBool::new(false));
        let s = Arc::clone(&stop);
        let handle = std::thread::spawn(move || {
            while !s.load(Ordering::Relaxed) {
                match listener.accept() {
                    Ok((mut stream, _)) => {
                        if http {
                            let _ = stream.set_read_timeout(Some(Duration::from_millis(200)));
                            let mut buf = [0u8; 1024];
                            let _ = stream.read(&mut buf);
                            let body = "{}";
                            let response = format!(
                                "HTTP/1.1 200 OK\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                                body.len(),
                                body
                            );
                            let _ = stream.write_all(response.as_bytes());
                        }
                    }
                    Err(ref error) if error.kind() == std::io::ErrorKind::WouldBlock => {
                        std::thread::sleep(Duration::from_millis(10));
                    }
                    Err(_) => break,
                }
            }
        });
        Loopback {
            port,
            stop,
            handle: Some(handle),
        }
    }
}

impl Drop for Loopback {
    fn drop(&mut self) {
        self.stop.store(true, Ordering::Relaxed);
        if let Some(handle) = self.handle.take() {
            let _ = handle.join();
        }
    }
}

/// The same listener on `[::1]`, for the typed-IPv6 endpoint test. `None` on hosts without IPv6.
struct Ipv6Loopback {
    port: u16,
    stop: Arc<AtomicBool>,
    handle: Option<std::thread::JoinHandle<()>>,
}

impl Ipv6Loopback {
    fn start() -> Option<Ipv6Loopback> {
        let listener = TcpListener::bind("[::1]:0").ok()?;
        let port = listener.local_addr().ok()?.port();
        listener.set_nonblocking(true).ok()?;
        let stop = Arc::new(AtomicBool::new(false));
        let s = Arc::clone(&stop);
        let handle = std::thread::spawn(move || {
            while !s.load(Ordering::Relaxed) {
                match listener.accept() {
                    Ok(_) => {}
                    Err(ref error) if error.kind() == std::io::ErrorKind::WouldBlock => {
                        std::thread::sleep(Duration::from_millis(10));
                    }
                    Err(_) => break,
                }
            }
        });
        Some(Ipv6Loopback {
            port,
            stop,
            handle: Some(handle),
        })
    }
}

impl Drop for Ipv6Loopback {
    fn drop(&mut self) {
        self.stop.store(true, Ordering::Relaxed);
        if let Some(handle) = self.handle.take() {
            let _ = handle.join();
        }
    }
}

fn free_tcp_port() -> u16 {
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    listener.local_addr().unwrap().port()
}

/// A game that stays live long enough for a resumed PLAY's tick to observe it. The default fake
/// game exits immediately and the tick's drain can apply that exit before the assertion.
fn keep_game_open(state: &mut State) {
    state.launch_command = Some(vec![
        env!("CARGO_BIN_EXE_fake-game").to_string(),
        "--lines".to_string(),
        "1".to_string(),
        "--delay-ms".to_string(),
        "30000".to_string(),
        "--exit".to_string(),
        "0".to_string(),
    ]);
}

fn host(name: &str, addr: &str, tcp: u16, password: bool) -> DiscoveredHost {
    DiscoveredHost {
        name: name.into(),
        addr: addr.into(),
        tcp,
        udp: tcp.saturating_add(1),
        protocol: 1,
        password,
        ..DiscoveredHost::default()
    }
}

/// A launcher with a full dump and the fake game, so PLAY reaches the start.
fn ready(dir: &Path) -> State {
    let mut state = common::state(dir);
    let dump = dir.join("dump");
    std::fs::create_dir_all(dump.join("sce_sys")).unwrap();
    std::fs::write(dump.join("eboot.bin"), b"elf").unwrap();
    std::fs::create_dir_all(dump.join("sce_module")).unwrap();
    std::fs::write(dump.join("sce_module").join("libc.prx"), b"prx").unwrap();
    std::fs::write(dump.join("sce_module").join("libSceFios2.prx"), b"prx").unwrap();
    std::fs::write(dump.join("sce_module").join("libSceNpToolkit2.prx"), b"prx").unwrap();
    std::fs::write(
        dump.join("sce_sys").join("param.sfo"),
        sfo(&[
            ("TITLE_ID", "CUSA18758"),
            ("TITLE", "Mobile Suit Gundam Extreme VS. Maxi Boost ON"),
            ("APP_VER", "01.15"),
        ]),
    )
    .unwrap();
    let _ = app::update(
        &mut state,
        Message::Set("game_dir".into(), json!(dump.display().to_string())),
    );
    state.launch_command = Some(vec![
        env!("CARGO_BIN_EXE_fake-game").to_string(),
        "--exit".to_string(),
        "0".to_string(),
    ]);
    state
}

fn configure(state: &mut State, discovery: u16, auto_start: bool) {
    configure_with(state, discovery, auto_start, true, 0);
}

fn configure_with(
    state: &mut State,
    discovery: u16,
    auto_start: bool,
    auto_discovery: bool,
    server_port: u16,
) {
    for (key, value) in [
        ("online_mode", json!("join")),
        ("online_server", json!("")),
        ("server_port", json!(server_port)),
        ("server_status_port", json!(0)),
        ("server_discovery_port", json!(discovery)),
        ("server_auto_discovery", json!(auto_discovery)),
        ("server_auto_start", json!(auto_start)),
        ("room_code", json!("")),
        ("server_password", json!("local-secret")),
        ("server_status_token", json!("status-secret")),
    ] {
        let _ = app::update(state, Message::Set(key.into(), value));
    }
    let now = state.now;
    state.server.sync_at(&state.store, now);
    state.server.local_probe.probe_now();
    state.server.probe.probe_now();
    state.server.sync_at(&state.store, now);
}

fn wait_for_queries(responder: &Responder, count: usize) {
    let start = Instant::now();
    while start.elapsed() < Duration::from_secs(2) {
        if responder.count() >= count {
            return;
        }
        std::thread::sleep(Duration::from_millis(10));
    }
    panic!("queries: {} (want {})", responder.count(), count);
}

fn wait_for_hosts(state: &State, count: usize) {
    let start = Instant::now();
    while start.elapsed() < Duration::from_secs(2) {
        if state.server.discovery.hosts().len() == count {
            return;
        }
        std::thread::sleep(Duration::from_millis(20));
    }
    panic!("discovery hosts: {:?}", state.server.discovery.hosts());
}

fn finish_search(state: &mut State) {
    let now = state.now;
    state
        .server
        .sync_at(&state.store, now + Duration::from_secs(3));
    assert_eq!(state.server.startup, StartupDiscovery::Done);
}

fn stop(state: &mut State) {
    let _ = app::update(state, Message::Stop);
}

#[test]
fn play_uses_one_discovered_lan_server_with_join_semantics() {
    let _serial = serial();
    let dir = tempfile::tempdir().unwrap();
    let responder = Responder::start(vec![host("Cabinet", HOST_ADDR, 31333, false)]);
    let mut state = ready(dir.path());
    configure(&mut state, responder.port, true);
    assert!(matches!(
        state.server.startup,
        StartupDiscovery::Searching { .. }
    ));
    wait_for_hosts(&state, 1);
    finish_search(&mut state);

    let _ = app::update(&mut state, Message::Play);
    let joined = state
        .server
        .auto_join
        .clone()
        .expect("a LAN server was chosen");
    assert_eq!(joined.server(), HOST_ENDPOINT);
    assert!(
        !state.server.process.started_by_us,
        "no local server was started"
    );
    assert!(
        !matches!(state.game, GameState::Idle),
        "the game was started"
    );
    // Join with an empty address stays Join and empty; discovery supplied this run's target.
    assert_eq!(state.store.text("online_mode"), "join");
    assert_eq!(state.store.text("online_server"), "");
    assert!(state.store.flag("server_auto_discovery"));

    let env = play::launch_environment(&state);
    assert_eq!(env["EXMBO_ONLINE"], "1");
    assert_eq!(env["EXMBO_ONLINE_MODE"], "join");
    assert_eq!(env["EXMBO_SHADNET_SERVER"], HOST_ENDPOINT);
    assert!(!env.contains_key("EXMBO_SERVER_MANAGED"));
    assert_eq!(env["EXMBO_SHADNET_PASSWORD"], "local");
    for value in env.values() {
        assert!(!value.contains("local-secret"), "{value}");
        assert!(!value.contains("status-secret"), "{value}");
    }
    // The announcement reached the listener but only one query was sent.
    assert_eq!(responder.count(), 1);
    stop(&mut state);
}

#[test]
fn a_discovered_code_reaches_the_play_environment() {
    let _serial = serial();
    let dir = tempfile::tempdir().unwrap();
    let mut discovered = host("Cabinet", HOST_ADDR, 31333, false);
    discovered.room_code = Some("ABCDEFGHJKLMNPQR".into());
    let responder = Responder::start(vec![discovered]);
    let mut state = ready(dir.path());
    configure(&mut state, responder.port, true);
    wait_for_hosts(&state, 1);
    finish_search(&mut state);

    let _ = app::update(&mut state, Message::Play);
    let joined = state
        .server
        .auto_join
        .clone()
        .expect("a LAN server was chosen");
    assert_eq!(joined.server(), HOST_ENDPOINT);
    assert_eq!(joined.room_code.as_deref(), Some("ABCDEFGHJKLMNPQR"));

    let env = play::launch_environment(&state);
    assert_eq!(env["EXMBO_SHADNET_SERVER"], HOST_ENDPOINT);
    assert_eq!(env["EXMBO_SHADNET_TOKEN"], "ABCDEFGHJKLMNPQR");
    assert!(state.store.text("room_code").is_empty(), "not persisted");
    stop(&mut state);
}

#[test]
fn join_mode_play_uses_the_only_discovered_host_and_its_code() {
    let _serial = serial();
    let dir = tempfile::tempdir().unwrap();
    let mut discovered = host("Cabinet", HOST_ADDR, 31333, false);
    discovered.room_code = Some("ABCDEFGHJKLMNPQR".into());
    let responder = Responder::start(vec![discovered]);
    let mut state = ready(dir.path());
    configure(&mut state, responder.port, true);
    wait_for_hosts(&state, 1);
    finish_search(&mut state);
    let _ = app::update(
        &mut state,
        Message::Set("online_mode".into(), "join".into()),
    );
    let _ = app::update(&mut state, Message::Set("online_server".into(), "".into()));

    let _ = app::update(&mut state, Message::Play);
    let joined = state
        .server
        .auto_join
        .clone()
        .expect("Join used the discovered host");
    assert_eq!(joined.server(), HOST_ENDPOINT);
    assert!(state.modal.is_none(), "{:?}", state.modal);
    let env = play::launch_environment(&state);
    assert_eq!(env["EXMBO_SHADNET_SERVER"], HOST_ENDPOINT);
    assert_eq!(env["EXMBO_SHADNET_TOKEN"], "ABCDEFGHJKLMNPQR");
    assert_eq!(state.store.text("online_server"), "");
    assert!(
        state.store.text("room_code").is_empty(),
        "the code is not saved"
    );
    stop(&mut state);
}

#[test]
fn a_typed_lan_address_that_answers_wins_over_the_only_discovered_host() {
    let _serial = serial();
    let dir = tempfile::tempdir().unwrap();
    let mut discovered = host("Cabinet", HOST_ADDR, 31333, false);
    discovered.room_code = Some("ABCDEFGHJKLMNPQR".into());
    let responder = Responder::start(vec![discovered]);
    let live = Loopback::start(0, false);
    let typed = format!("127.0.0.1:{}", live.port);
    let mut state = ready(dir.path());
    configure(&mut state, responder.port, true);
    wait_for_hosts(&state, 1);
    finish_search(&mut state);
    let _ = app::update(
        &mut state,
        Message::Set("online_mode".into(), "join".into()),
    );
    let _ = app::update(
        &mut state,
        Message::Set("online_server".into(), typed.clone().into()),
    );
    state.server.sync_at(&state.store, state.now);
    state.server.probe.probe_now();
    assert!(state.server.probe.snapshot().ready);

    let _ = app::update(&mut state, Message::Play);
    assert!(state.server.auto_join.is_none(), "the typed live host won");
    let env = play::launch_environment(&state);
    assert_eq!(env["EXMBO_SHADNET_SERVER"], typed);
    assert!(!env.contains_key("EXMBO_SHADNET_TOKEN"));
    stop(&mut state);
    drop(live);
}

#[test]
fn a_pending_typed_lan_address_is_not_overridden_by_the_only_host() {
    let _serial = serial();
    let dir = tempfile::tempdir().unwrap();
    let mut discovered = host("Cabinet", HOST_ADDR, 31333, false);
    discovered.room_code = Some("ABCDEFGHJKLMNPQR".into());
    let responder = Responder::start(vec![discovered]);
    let live = Loopback::start(0, false);
    let typed = format!("127.0.0.1:{}", live.port);
    let mut state = ready(dir.path());
    keep_game_open(&mut state);
    configure(&mut state, responder.port, true);
    wait_for_hosts(&state, 1);
    finish_search(&mut state);

    // Hold the worker: the typed endpoint is answering, but PLAY must not read the empty
    // snapshot as "stale" and hand the launch to the only discovered host.
    state.server.probe.set_paused(true);
    configure_join(&mut state, &typed);
    assert!(state.server.probe.snapshot().checks.is_empty());
    let _ = app::update(&mut state, Message::Play);
    assert!(state.modal.is_none(), "no premature question");
    assert!(
        state.server.probe_wait.is_some(),
        "PLAY waits for the typed endpoint's first probe"
    );
    assert!(state.server.auto_join.is_none());
    assert!(matches!(state.game, GameState::Idle));
    assert_eq!(state.store.text("online_server"), typed);

    state.server.probe.set_paused(false);
    wait_for_probe(&state, true);
    let at = state.now + Duration::from_millis(100);
    let _ = app::update(&mut state, Message::Tick(at));

    assert!(
        state.server.auto_join.is_none(),
        "the answering typed host wins"
    );
    assert!(state.modal.is_none());
    assert!(!matches!(state.game, GameState::Idle), "the game started");
    assert_eq!(state.store.text("online_server"), typed);
    let env = play::launch_environment(&state);
    assert_eq!(env["EXMBO_SHADNET_SERVER"], typed);
    assert!(!env.contains_key("EXMBO_SHADNET_TOKEN"));
    stop(&mut state);
    drop(live);
}

#[test]
fn a_home_selection_that_moved_is_probed_and_asks_before_launching() {
    let _serial = serial();
    let dir = tempfile::tempdir().unwrap();
    let responder = Responder::start(vec![host("Cabinet", HOST_ADDR, 31333, false)]);
    let mut state = ready(dir.path());
    keep_game_open(&mut state);
    configure(&mut state, responder.port, true);
    wait_for_hosts(&state, 1);
    finish_search(&mut state);

    // The player picked a host, and it then re-announced elsewhere: the remembered endpoint is
    // no longer in the fresh list. The default server port may be live (the game, or a server
    // another test started), so use a port that is closed now.
    let closed = free_tcp_port();
    let moved = DiscoveredHost {
        name: "Moved".into(),
        addr: "127.0.0.9".into(),
        tcp: closed,
        udp: closed.saturating_add(1),
        protocol: 1,
        ..DiscoveredHost::default()
    };
    state.server.probe.set_paused(true);
    configure_join(&mut state, &moved.server());
    state.server.join_choice = Some(moved.clone());
    let now = state.now;
    state.server.sync_at(&state.store, now);

    let _ = app::update(&mut state, Message::Play);
    assert!(
        state.modal.is_none(),
        "no silent launch and no stale dialog yet"
    );
    assert!(
        state.server.probe_wait.is_some(),
        "the moved selection is probed before use"
    );
    assert!(matches!(state.game, GameState::Idle));

    state.server.probe.set_paused(false);
    wait_for_probe(&state, false);
    let at = state.now + Duration::from_millis(100);
    let _ = app::update(&mut state, Message::Tick(at));
    assert!(matches!(
        state.modal.as_ref().map(|modal| &modal.kind),
        Some(ModalKind::YesNo { .. })
    ));
    assert!(matches!(state.game, GameState::Idle));
    stop(&mut state);
}

#[test]
fn a_typed_ipv6_lan_address_that_answers_wins_over_the_only_discovered_host() {
    let _serial = serial();
    let Some(live) = Ipv6Loopback::start() else {
        return; // IPv6 is unavailable on this host; the endpoint-key unit test still covers it.
    };
    let dir = tempfile::tempdir().unwrap();
    let mut discovered = host("Cabinet", HOST_ADDR, 31333, false);
    discovered.room_code = Some("ABCDEFGHJKLMNPQR".into());
    let responder = Responder::start(vec![discovered]);
    let typed = format!("[::1]:{}", live.port);
    let mut state = ready(dir.path());
    keep_game_open(&mut state);
    configure(&mut state, responder.port, true);
    wait_for_hosts(&state, 1);
    finish_search(&mut state);

    configure_join(&mut state, &typed);
    state.server.probe.probe_now();
    assert!(
        state.server.probe.snapshot().ready,
        "the IPv6 listener answers"
    );
    let _ = app::update(&mut state, Message::Play);

    assert!(
        state.server.auto_join.is_none(),
        "the answering typed IPv6 host wins"
    );
    assert!(state.modal.is_none());
    assert_eq!(state.store.text("online_server"), typed);
    let env = play::launch_environment(&state);
    assert_eq!(env["EXMBO_SHADNET_SERVER"], typed);
    assert!(!env.contains_key("EXMBO_SHADNET_TOKEN"));
    stop(&mut state);
    drop(live);
}

#[test]
fn a_typed_internet_join_wins_over_the_only_discovered_host() {
    let _serial = serial();
    let dir = tempfile::tempdir().unwrap();
    let mut discovered = host("Cabinet", HOST_ADDR, 31333, false);
    discovered.room_code = Some("ABCDEFGHJKLMNPQR".into());
    let responder = Responder::start(vec![discovered]);
    let mut state = ready(dir.path());
    configure(&mut state, responder.port, true);
    wait_for_hosts(&state, 1);
    finish_search(&mut state);
    let _ = app::update(
        &mut state,
        Message::Set("online_mode".into(), "join".into()),
    );
    let _ = app::update(
        &mut state,
        Message::Set("online_server".into(), "203.0.113.5:31333".into()),
    );
    let _ = app::update(
        &mut state,
        Message::Set("room_code".into(), "ABCDEFGH".into()),
    );

    let _ = app::update(&mut state, Message::PlayAnyway);
    assert!(state.server.auto_join.is_none());
    let env = play::launch_environment(&state);
    assert_eq!(env["EXMBO_SHADNET_SERVER"], "203.0.113.5:31333");
    assert_eq!(env["EXMBO_SHADNET_TOKEN"], "ABCDEFGH");
    stop(&mut state);
}

#[test]
fn a_host_arriving_during_the_join_play_wait_is_used() {
    let _serial = serial();
    let dir = tempfile::tempdir().unwrap();
    let mut discovered = host("Late", HOST_ADDR, 31333, false);
    discovered.room_code = Some("ABCDEFGHJKLMNPQR".into());
    let responder = Responder::start_on(vec![discovered], 2);
    let mut state = ready(dir.path());
    configure(&mut state, responder.port, true);
    finish_search(&mut state);
    let _ = app::update(
        &mut state,
        Message::Set("online_mode".into(), "join".into()),
    );
    let _ = app::update(&mut state, Message::Set("online_server".into(), "".into()));
    assert!(state.server.discovery.hosts().is_empty());

    let _ = app::update(&mut state, Message::Play);
    assert!(
        state.server.discovery_wait.is_some(),
        "PLAY started the bounded discovery wait"
    );
    wait_for_queries(&responder, 2);
    wait_for_hosts(&state, 1);
    let at = state.now + Duration::from_secs(2);
    let _ = app::update(&mut state, Message::Tick(at));

    let joined = state
        .server
        .auto_join
        .clone()
        .expect("the host that answered during the wait was used");
    assert_eq!(joined.server(), HOST_ENDPOINT);
    let env = play::launch_environment(&state);
    assert_eq!(env["EXMBO_SHADNET_SERVER"], HOST_ENDPOINT);
    assert_eq!(env["EXMBO_SHADNET_TOKEN"], "ABCDEFGHJKLMNPQR");
    stop(&mut state);
}

#[test]
fn two_join_hosts_ask_before_playing() {
    let _serial = serial();
    let dir = tempfile::tempdir().unwrap();
    let mut alpha = host("Alpha", HOST_ADDR, 31333, false);
    alpha.room_code = Some("ABCDEFGHJKLMNPQR".into());
    let mut bravo = host("Bravo", HOST_ADDR, 31334, false);
    bravo.room_code = Some("BCDEFGHJKLMNPQRS".into());
    let responder = Responder::start(vec![alpha, bravo]);
    let mut state = ready(dir.path());
    configure(&mut state, responder.port, true);
    wait_for_hosts(&state, 2);
    finish_search(&mut state);
    let _ = app::update(
        &mut state,
        Message::Set("online_mode".into(), "join".into()),
    );
    let _ = app::update(&mut state, Message::Set("online_server".into(), "".into()));

    let _ = app::update(&mut state, Message::Play);
    assert!(matches!(
        state.modal.as_ref().map(|modal| &modal.kind),
        Some(ModalKind::Choose { .. })
    ));
    assert!(state.server.auto_join.is_none());
    assert!(matches!(state.game, GameState::Idle));
    stop(&mut state);
}

#[test]
fn play_with_a_public_join_and_no_code_tries_the_open_server() {
    let _serial = serial();
    let dir = tempfile::tempdir().unwrap();
    let mut discovered = host("Cabinet", HOST_ADDR, 31333, false);
    discovered.room_code = Some("ABCDEFGHJKLMNPQR".into());
    let responder = Responder::start(vec![discovered]);
    let mut state = ready(dir.path());
    configure(&mut state, responder.port, true);
    wait_for_hosts(&state, 1);
    finish_search(&mut state);
    let _ = app::update(
        &mut state,
        Message::Set("online_mode".into(), "join".into()),
    );
    let _ = app::update(
        &mut state,
        Message::Set("online_server".into(), "203.0.113.5:31333".into()),
    );

    let _ = app::update(&mut state, Message::Play);
    assert!(
        !matches!(
            state.modal.as_ref().map(|modal| &modal.kind),
            Some(ModalKind::Prompt { .. })
        ),
        "PLAY no longer forces the code pop-up"
    );
    assert!(
        !state
            .modal
            .as_ref()
            .is_some_and(|modal| modal.text.contains("needs an invite code")),
        "PLAY does not claim the server needs a code before any login"
    );
    assert!(
        state.server.probe_wait.is_some() || state.modal.is_some(),
        "PLAY probes the public host instead of refusing"
    );
    assert!(state.server.auto_join.is_none());
    assert!(
        matches!(state.game, GameState::Idle),
        "the first press waits for the probe"
    );

    // The launcher cannot see the server's login reply. PlayAnyway still starts the open-server
    // attempt, with no room-code token.
    state.server.probe_wait = None;
    state.modal = Some(Modal::confirm("Start anyway?".into(), Message::PlayAnyway));
    let _ = app::update(&mut state, Message::PlayAnyway);
    assert!(state.modal.is_none(), "Yes closes the question");
    let env = play::launch_environment(&state);
    assert_eq!(env["EXMBO_SHADNET_SERVER"], "203.0.113.5:31333");
    assert!(!env.contains_key("EXMBO_SHADNET_TOKEN"), "{env:?}");
    assert_eq!(state.store.text("room_code"), "");
    stop(&mut state);
}

#[test]
fn several_hosts_ask_before_play_and_a_password_host_stays_explicit() {
    let _serial = serial();
    let dir = tempfile::tempdir().unwrap();
    let responder = Responder::start(vec![
        host("Alpha", HOST_ADDR, 31333, false),
        host("Bravo", HOST_ADDR, 31334, true),
    ]);
    let mut state = ready(dir.path());
    configure(&mut state, responder.port, true);
    wait_for_hosts(&state, 2);
    finish_search(&mut state);

    let _ = app::update(&mut state, Message::Play);
    let ModalKind::Choose { choices, .. } = state.modal.as_ref().unwrap().kind.clone() else {
        panic!("expected the LAN chooser, got {:?}", state.modal);
    };
    assert_eq!(choices.len(), 2);
    assert!(
        matches!(state.game, GameState::Idle),
        "PLAY waits for the choice"
    );
    assert!(state.server.auto_join.is_none());

    // The password host is listed but selecting it explains it instead of forwarding a secret.
    let _ = app::update(
        &mut state,
        Message::Server(ServerMessage::PlayWithDiscovered(SECOND_ENDPOINT.into())),
    );
    assert!(matches!(
        state.modal.as_ref().map(|modal| &modal.kind),
        Some(ModalKind::Info)
    ));
    assert!(state.server.auto_join.is_none());
    assert!(matches!(state.game, GameState::Idle));

    // The open host is used after the explicit choice, and remembered for the next PLAY.
    let _ = app::update(
        &mut state,
        Message::Server(ServerMessage::PlayWithDiscovered(HOST_ENDPOINT.into())),
    );
    assert_eq!(
        state.server.auto_join.as_ref().map(DiscoveredHost::server),
        Some(HOST_ENDPOINT.to_string())
    );
    assert_eq!(state.server.auto_choice.as_deref(), Some(HOST_ENDPOINT));
    let env = play::launch_environment(&state);
    assert_eq!(env["EXMBO_SHADNET_SERVER"], HOST_ENDPOINT);
    assert!(!env.contains_key("EXMBO_SERVER_MANAGED"));
    // The explicit choice is the Join target; the code and server command stay untouched.
    assert_eq!(state.store.text("online_mode"), "join");
    assert_eq!(state.store.text("online_server"), HOST_ENDPOINT);
    assert_eq!(state.store.text("room_code"), "");
    assert_eq!(state.store.text("server_start_command"), "");
    stop(&mut state);
}

#[test]
fn play_rescans_once_after_the_startup_reply_expired() {
    let _serial = serial();
    let dir = tempfile::tempdir().unwrap();
    // No reply to the startup query; the explicit PLAY's fresh query is the first one answered.
    let responder = Responder::start_on(vec![host("Late", HOST_ADDR, 31333, false)], 2);
    let mut state = ready(dir.path());
    keep_game_open(&mut state);
    configure(&mut state, responder.port, true);
    finish_search(&mut state);
    wait_for_queries(&responder, 1);
    assert!(state.server.discovery.hosts().is_empty());
    assert_eq!(responder.count(), 1);

    let _ = app::update(&mut state, Message::Play);
    assert!(
        state.server.discovery_wait.is_some(),
        "PLAY sends one fresh bounded query"
    );
    wait_for_queries(&responder, 2);
    assert!(matches!(state.game, GameState::Idle));
    assert!(state.server.auto_join.is_none());
    wait_for_hosts(&state, 1);

    let at = state.now + Duration::from_secs(2);
    let _ = app::update(&mut state, Message::Tick(at));
    assert_eq!(
        state.server.auto_join.as_ref().map(DiscoveredHost::server),
        Some(HOST_ENDPOINT.to_string())
    );
    assert!(
        !state.server.process.started_by_us,
        "no local server was started"
    );
    assert!(!matches!(state.game, GameState::Idle));
    assert!(
        responder.count() >= 2,
        "the startup and PLAY queries were sent"
    );
    stop(&mut state);
}

#[test]
fn absent_play_rescan_falls_back_once_without_a_query_storm() {
    let _serial = serial();
    let dir = tempfile::tempdir().unwrap();
    let responder = Responder::start(Vec::new());
    let mut state = ready(dir.path());
    configure_with(&mut state, responder.port, false, true, 0);
    finish_search(&mut state);
    wait_for_queries(&responder, 1);
    assert_eq!(responder.count(), 1);

    let _ = app::update(&mut state, Message::Play);
    assert!(state.server.discovery_wait.is_some());
    wait_for_queries(&responder, 2);
    assert_eq!(responder.count(), 2, "the explicit PLAY queried once");

    let at = state.now + Duration::from_secs(2);
    let _ = app::update(&mut state, Message::Tick(at));
    assert!(state.server.discovery_wait.is_none());
    assert!(state.server.auto_join.is_none());
    assert!(matches!(state.game, GameState::Idle));
    assert!(state.modal.is_some(), "the existing local path decides");
    let before = responder.count();
    for tick in 1..=5 {
        let _ = app::update(&mut state, Message::Tick(at + Duration::from_secs(tick)));
    }
    assert_eq!(responder.count(), before);
    assert!(before >= 2, "the startup and PLAY queries were sent");
}

#[test]
fn discovery_off_sends_no_automatic_play_query() {
    let _serial = serial();
    let dir = tempfile::tempdir().unwrap();
    let responder = Responder::start(vec![host("Alpha", HOST_ADDR, 31333, false)]);
    let mut state = ready(dir.path());
    configure_with(&mut state, responder.port, false, false, 0);
    assert_eq!(state.server.startup, StartupDiscovery::Disabled);

    let _ = app::update(&mut state, Message::Play);
    assert!(state.server.auto_join.is_none());
    assert!(matches!(state.game, GameState::Idle));
    assert_eq!(responder.count(), 0, "the launcher setting is off");
}

#[test]
fn a_pending_invite_is_not_mutated_by_auto_play() {
    let _serial = serial();
    let dir = tempfile::tempdir().unwrap();
    let responder = Responder::start(vec![host("Alpha", HOST_ADDR, 31333, false)]);
    let mut state = ready(dir.path());
    configure_with(&mut state, responder.port, false, true, 0);
    wait_for_hosts(&state, 1);
    finish_search(&mut state);

    let invite = parse_invite("exmbo://join/ABCD-EFGH?server=192.168.1.99:31333").unwrap();
    state.pending_invite = Some(invite.clone());
    let _ = app::update(&mut state, Message::Play);

    assert_eq!(state.pending_invite, Some(invite));
    assert!(state.server.auto_join.is_none());
    assert!(matches!(state.game, GameState::Idle));
}

fn configure_join(state: &mut State, server: &str) {
    for (key, value) in [
        ("online_mode", json!("join")),
        ("online_server", json!(server)),
        ("server_auto_discovery", json!(false)),
        ("server_auto_start", json!(false)),
        ("server_status_port", json!(0)),
    ] {
        let _ = app::update(state, Message::Set(key.into(), value));
    }
    let now = state.now;
    state.server.sync_at(&state.store, now);
}

fn wait_for_probe(state: &State, ready: bool) {
    let start = Instant::now();
    while start.elapsed() < Duration::from_secs(3) {
        let snapshot = state.server.probe.snapshot();
        if (ready && snapshot.ready) || (!ready && !snapshot.checks.is_empty()) {
            return;
        }
        std::thread::sleep(Duration::from_millis(10));
    }
    panic!(
        "probe did not finish: ready={} checks={}",
        state.server.probe.snapshot().ready,
        state.server.probe.snapshot().checks.len()
    );
}

#[test]
fn first_play_after_an_endpoint_change_waits_for_the_new_probe() {
    let _serial = serial();
    let dir = tempfile::tempdir().unwrap();
    let mut state = ready(dir.path());
    keep_game_open(&mut state);
    let old_port = free_tcp_port();
    configure_join(&mut state, &format!("127.0.0.1:{old_port}"));
    state.server.probe.probe_now();
    assert!(!state.server.probe.snapshot().ready);
    assert!(!state.server.probe.snapshot().checks.is_empty());

    let live = Loopback::start(0, false);
    let endpoint = format!("127.0.0.1:{}", live.port);
    // Hold the worker between the endpoint change and the click: the test exercises PLAY's
    // unprobed-endpoint wait, not a race with a fast background probe.
    state.server.probe.set_paused(true);
    configure_join(&mut state, &endpoint);

    // The first click must not read the old failed snapshot and ask about an unprobed endpoint.
    let _ = app::update(&mut state, Message::Play);
    assert!(state.modal.is_none(), "no premature unreachable question");
    assert!(
        state.server.probe_wait.is_some(),
        "PLAY waits for the new probe"
    );
    assert!(matches!(state.game, GameState::Idle));

    state.server.probe.set_paused(false);
    wait_for_probe(&state, true);
    let at = state.now + Duration::from_millis(100);
    let _ = app::update(&mut state, Message::Tick(at));

    assert!(
        state.modal.is_none(),
        "the reachable server starts without a second click"
    );
    assert!(state.server.probe_wait.is_none());
    assert!(!matches!(state.game, GameState::Idle), "the game started");
    assert_eq!(state.store.text("online_mode"), "join");
    assert_eq!(state.store.text("online_server"), endpoint);
    let env = play::launch_environment(&state);
    assert_eq!(env["EXMBO_SHADNET_SERVER"], endpoint);
    stop(&mut state);
}

#[test]
fn changing_the_endpoint_never_reuses_the_old_ready_snapshot() {
    let _serial = serial();
    let dir = tempfile::tempdir().unwrap();
    let mut state = ready(dir.path());
    let old = Loopback::start(0, false);
    configure_join(&mut state, &format!("127.0.0.1:{}", old.port));
    state.server.probe.probe_now();
    assert!(state.server.probe.snapshot().ready);

    let closed_port = free_tcp_port();
    state.server.probe.set_paused(true);
    configure_join(&mut state, &format!("127.0.0.1:{closed_port}"));
    let _ = app::update(&mut state, Message::Play);
    assert!(state.modal.is_none(), "the old ready answer is not reused");
    assert!(state.server.probe_wait.is_some());
    assert!(matches!(state.game, GameState::Idle));

    state.server.probe.set_paused(false);
    wait_for_probe(&state, false);
    let at = state.now + Duration::from_millis(100);
    let _ = app::update(&mut state, Message::Tick(at));

    assert!(matches!(
        state.modal.as_ref().map(|modal| &modal.kind),
        Some(ModalKind::YesNo { .. })
    ));
    assert!(state.server.probe_wait.is_none());
    assert!(matches!(state.game, GameState::Idle));
    stop(&mut state);
}

#[test]
fn a_second_play_during_the_empty_sweep_sends_no_second_query() {
    let _serial = serial();
    let dir = tempfile::tempdir().unwrap();
    let responder = Responder::start(Vec::new());
    let mut state = ready(dir.path());
    configure(&mut state, responder.port, false);
    finish_search(&mut state);
    wait_for_queries(&responder, 1);

    let _ = app::update(&mut state, Message::Play);
    assert!(state.server.discovery_wait.is_some());
    wait_for_queries(&responder, 2);
    let before = responder.count();

    let _ = app::update(&mut state, Message::Play);
    assert!(
        state.server.discovery_wait.is_some(),
        "the first wait continues"
    );
    assert!(state.server.auto_join.is_none());
    assert!(matches!(state.game, GameState::Idle));
    assert_eq!(responder.count(), before, "no second query");
    let pending = home::status_line(&state);
    assert!(
        pending.starts_with(&tr(&state.lang, "Looking for LAN servers…")),
        "the discovery wait stays visible: {pending:?}"
    );
}

#[test]
fn changing_the_endpoint_cancels_a_pending_probe_and_never_launches() {
    let _serial = serial();
    let dir = tempfile::tempdir().unwrap();
    let mut state = ready(dir.path());
    let closed = free_tcp_port();
    state.server.probe.set_paused(true);
    configure_join(&mut state, &format!("127.0.0.1:{closed}"));

    let _ = app::update(&mut state, Message::Play);
    assert!(
        state.server.probe_wait.is_some(),
        "PLAY waits for the probe"
    );
    let checking = home::status_line(&state);
    assert!(
        checking.starts_with(&tr(&state.lang, "Checking the server…")),
        "the probe wait stays visible: {checking:?}"
    );

    // A second press, then a real endpoint change: the old decision is gone, not latent.
    let _ = app::update(&mut state, Message::Play);
    assert!(state.server.probe_wait.is_some());
    let _ = app::update(
        &mut state,
        Message::Set("online_server".into(), json!("192.168.1.77:31333")),
    );
    assert!(
        state.server.probe_wait.is_none(),
        "the old probe wait ended"
    );
    assert!(state.server.auto_join.is_none());
    assert!(state.status.is_empty());
    assert!(state.modal.is_none(), "no old warning is left to accept");
    assert!(matches!(state.game, GameState::Idle));

    // A later tick cannot resume the old endpoint.
    let at = state.now + Duration::from_secs(5);
    let _ = app::update(&mut state, Message::Tick(at));
    assert!(matches!(state.game, GameState::Idle), "nothing launched");
    assert!(state.modal.is_none());
    assert!(state.server.probe_wait.is_none());
}

#[test]
fn changing_the_mode_dismisses_a_pending_lan_chooser() {
    let _serial = serial();
    let dir = tempfile::tempdir().unwrap();
    let responder = Responder::start(vec![
        host("Alpha", HOST_ADDR, 31333, false),
        host("Bravo", HOST_ADDR, 31334, false),
    ]);
    let mut state = ready(dir.path());
    configure(&mut state, responder.port, true);
    wait_for_hosts(&state, 2);
    finish_search(&mut state);

    let _ = app::update(&mut state, Message::Play);
    assert!(matches!(
        state.modal.as_ref().map(|modal| &modal.kind),
        Some(ModalKind::Choose { .. })
    ));
    assert!(matches!(state.game, GameState::Idle));

    let _ = app::update(&mut state, Message::Set("online_mode".into(), json!("off")));
    assert!(state.modal.is_none(), "the stale chooser is dismissed");
    assert!(state.server.auto_join.is_none());
    assert!(matches!(state.game, GameState::Idle), "no latent launch");
    let at = state.now + Duration::from_secs(5);
    let _ = app::update(&mut state, Message::Tick(at));
    assert!(matches!(state.game, GameState::Idle));
    assert!(state.modal.is_none());
}
