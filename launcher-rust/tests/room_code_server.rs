//! Real-server integration: the launcher's 0600 codes file registers an internet room code.
//!
//! Ignored by default because it needs a gvnet-server built with the S3 room-code gate and a C
//! compiler for `tools/shadnet-ping.c`. Run with:
//!
//! ```sh
//! EXMBO_TEST_GVNET_SERVER=/path/to/gvnet-server \
//!   cargo test --offline --test room_code_server -- --ignored --nocapture
//! ```
//!
//! The server is started on loopback with `--all-peers-internet`, so the test exercises the
//! INTERNET gate without exposing a public listener. Ports start at 32333.

#![allow(clippy::unwrap_used, clippy::expect_used)]

mod common;

use std::fs;
use std::net::{TcpListener, TcpStream, UdpSocket};
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::time::{Duration, Instant};

use common::sfo;
use exmbo_launcher::core::paths::Paths;
use exmbo_launcher::core::room_code;
use exmbo_launcher::core::server::Discovery;
use exmbo_launcher::ui::app::{self, Message, State};
use exmbo_launcher::ui::play;

/// The ignored real-server tests share the loopback port range; run them one at a time.
static SERVER_LOCK: std::sync::Mutex<()> = std::sync::Mutex::new(());

fn server_guard() -> std::sync::MutexGuard<'static, ()> {
    SERVER_LOCK
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner)
}

fn server_binary() -> Option<PathBuf> {
    let repo = Path::new(env!("CARGO_MANIFEST_DIR"))
        .parent()?
        .to_path_buf();
    let mut candidates = Vec::new();
    if let Some(path) = std::env::var_os("EXMBO_TEST_GVNET_SERVER") {
        candidates.push(PathBuf::from(path));
    }
    candidates.extend([
        repo.join("out-test/gpu/gvnet-server"),
        repo.join("out/gpu/gvnet-server"),
        repo.join(".agent-work/online/linux-server-n1/dropin/gvnet-server"),
        repo.join("bin/gvnet-server"),
    ]);
    candidates.into_iter().find(|path| {
        if !path.is_file() {
            return false;
        }
        Command::new(path)
            .arg("--help")
            .output()
            .ok()
            .filter(|output| output.status.success())
            .is_some_and(|output| {
                let text = String::from_utf8_lossy(&output.stdout).to_string()
                    + &String::from_utf8_lossy(&output.stderr);
                text.contains("--all-peers-internet") && text.contains("--room-codes-file")
            })
    })
}

fn free_port() -> u16 {
    for port in 32333..=32400u16 {
        if TcpListener::bind(("127.0.0.1", port)).is_ok()
            && UdpSocket::bind(("127.0.0.1", port + 1)).is_ok()
        {
            return port;
        }
    }
    // The high range was busy; an ephemeral TCP port is still >=1024. Keep UDP at +1.
    for port in 33000..=34000u16 {
        if TcpListener::bind(("127.0.0.1", port)).is_ok()
            && UdpSocket::bind(("127.0.0.1", port + 1)).is_ok()
        {
            return port;
        }
    }
    panic!("no free TCP/UDP port pair for the test server");
}

fn build_ping(dir: &Path) -> PathBuf {
    let source = Path::new(env!("CARGO_MANIFEST_DIR"))
        .parent()
        .unwrap()
        .join("tools/shadnet-ping.c");
    assert!(source.is_file(), "missing {}", source.display());
    let binary = dir.join("shadnet-ping");
    let status = Command::new("cc")
        .args(["-O2", "-o"])
        .arg(&binary)
        .arg(&source)
        .status()
        .expect("cc is required for the shadnet-ping integration test");
    assert!(status.success(), "could not build shadnet-ping");
    binary
}

fn wait_ready(port: u16) {
    let start = Instant::now();
    while start.elapsed() < Duration::from_secs(10) {
        if TcpStream::connect(("127.0.0.1", port)).is_ok() {
            return;
        }
        std::thread::sleep(Duration::from_millis(50));
    }
    panic!("gvnet-server did not listen on 127.0.0.1:{port}");
}

fn login(ping: &Path, port: u16, token: &str) -> (bool, String) {
    run_ping(ping, port, Some(token), &[])
}

fn run_ping(ping: &Path, port: u16, token: Option<&str>, extra: &[&str]) -> (bool, String) {
    let port = port.to_string();
    let mut args = vec!["127.0.0.1", port.as_str(), "Ada", "local"];
    if let Some(token) = token {
        args.extend(["--token", token]);
    }
    args.extend_from_slice(extra);
    let output = Command::new(ping)
        .args(args)
        .output()
        .expect("run shadnet-ping");
    let text = String::from_utf8_lossy(&output.stdout).to_string()
        + &String::from_utf8_lossy(&output.stderr);
    (output.status.success(), text)
}

#[test]
#[ignore = "needs a built gvnet-server and cc; starts a loopback server on ports >=32333"]
fn the_launcher_codes_file_registers_an_internet_room_code() {
    let _guard = server_guard();
    let server = server_binary().expect(
        "no gvnet-server with --all-peers-internet/--room-codes-file \
         (build out-test or set EXMBO_TEST_GVNET_SERVER)",
    );
    let dir = tempfile::tempdir().unwrap();
    let data_dir = dir.path().to_string_lossy().into_owned();
    let env = move |key: &str| {
        matches!(key, "EXMBO_DATA_DIR" | "EXMBO_SECRET_DIR").then(|| data_dir.clone())
    };
    let paths = Paths::from_env(dir.path(), &env);
    let code = room_code::ensure_host_code(&paths).expect("host code");
    let codes_file = room_code::host_codes_path(&paths);
    assert_eq!(
        fs::read_to_string(&codes_file).unwrap().trim(),
        code.canonical()
    );

    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        let mode = fs::metadata(&codes_file).unwrap().permissions().mode();
        assert_eq!(mode & 0o777, 0o600, "codes file must be 0600");
    }

    let ping = build_ping(dir.path());
    let port = free_port();
    let log_path = dir.path().join("gvnet-server.log");
    let log = fs::File::create(&log_path).unwrap();
    let mut child = Command::new(&server)
        .args([
            "--all-peers-internet",
            "--bind",
            "127.0.0.1",
            "--port",
            &port.to_string(),
            "--status-port",
            "0",
            "--discovery-port",
            "0",
            "--room-codes-file",
        ])
        .arg(&codes_file)
        .stdout(Stdio::from(log.try_clone().unwrap()))
        .stderr(Stdio::from(log))
        .spawn()
        .expect("start gvnet-server");
    wait_ready(port);

    let (good, good_text) = login(&ping, port, code.canonical());
    assert!(good, "registered code was refused:\n{good_text}");
    assert!(
        good_text.contains("login: NoError (0)"),
        "unexpected login reply:\n{good_text}"
    );

    let bad_code = if code.canonical() == "BBBBBBBBBBBBBBBB" {
        "CCCCCCCCCCCCCCCC"
    } else {
        "BBBBBBBBBBBBBBBB"
    };
    let (bad, bad_text) = login(&ping, port, bad_code);
    assert!(!bad, "unregistered code was accepted:\n{bad_text}");
    assert!(
        bad_text.contains("login: InvalidInput (3)"),
        "unexpected bad-code reply:\n{bad_text}"
    );

    // No token at all is the public lobby and is refused on an internet-only server.
    let (none, none_text) = run_ping(&ping, port, None, &[]);
    assert!(!none, "no-token internet guest was accepted:\n{none_text}");
    assert!(
        none_text.contains("login: InvalidInput (3)"),
        "unexpected no-token reply:\n{none_text}"
    );

    let _ = child.kill();
    let _ = child.wait();
    let log = fs::read_to_string(&log_path).unwrap_or_default();
    assert!(
        !log.contains(code.canonical()) && !log.contains(&code.display()),
        "the server log contains the room code:\n{log}"
    );
}

/// The no-typing LAN path: a real server discovery reply carries the host's code, and a guest
/// using it sees the host's room, while a no-token guest does not.
#[test]
#[ignore = "needs a built gvnet-server and cc; starts a loopback server on ports >=32333"]
fn a_lan_guest_uses_the_discovered_code_to_see_the_room() {
    let _guard = server_guard();
    let server =
        server_binary().expect("no gvnet-server (build out-test or set EXMBO_TEST_GVNET_SERVER)");
    let dir = tempfile::tempdir().unwrap();
    let data_dir = dir.path().to_string_lossy().into_owned();
    let env = move |key: &str| {
        matches!(key, "EXMBO_DATA_DIR" | "EXMBO_SECRET_DIR").then(|| data_dir.clone())
    };
    let paths = Paths::from_env(dir.path(), &env);
    let code = room_code::ensure_host_code(&paths).expect("host code");
    let codes_file = room_code::host_codes_path(&paths);
    let ping = build_ping(dir.path());
    let port = free_port();
    let discovery_socket = UdpSocket::bind("127.0.0.1:0").unwrap();
    let discovery_port = discovery_socket.local_addr().unwrap().port();
    drop(discovery_socket);

    let log_path = dir.path().join("gvnet-server.log");
    let log = fs::File::create(&log_path).unwrap();
    let mut child = Command::new(&server)
        .args([
            "--bind",
            "127.0.0.1",
            "--port",
            &port.to_string(),
            "--status-port",
            "0",
            "--discovery-port",
            &discovery_port.to_string(),
            "--announce",
            "--room-codes-file",
        ])
        .arg(&codes_file)
        .env("GVNET_TEST_ASSUME_HOST", "1")
        .stdout(Stdio::from(log.try_clone().unwrap()))
        .stderr(Stdio::from(log))
        .spawn()
        .expect("start gvnet-server");
    wait_ready(port);

    let discovery = Discovery::start(discovery_port);
    discovery.query_now();
    let start = Instant::now();
    while start.elapsed() < Duration::from_secs(2) && discovery.hosts().is_empty() {
        std::thread::sleep(Duration::from_millis(20));
    }
    let hosts = discovery.hosts();
    assert!(!hosts.is_empty(), "{hosts:?}");
    let host = hosts
        .iter()
        .find(|host| host.addr == "127.0.0.1" && host.tcp == port)
        .unwrap_or(&hosts[0]);
    let advertised = host.room_code.as_deref().expect("discovery code");
    assert_eq!(advertised, code.canonical());

    let mut host = Command::new(&ping)
        .args([
            "127.0.0.1",
            &port.to_string(),
            "Host",
            "local",
            "--token",
            code.canonical(),
            "--create",
            "--hold",
            "6",
        ])
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .spawn()
        .expect("create host room");
    std::thread::sleep(Duration::from_millis(600));

    let (ok, with_code) = run_ping(&ping, port, Some(advertised), &["--search"]);
    assert!(ok, "guest with code failed:\n{with_code}");
    assert!(
        with_code.contains("1 room(s)"),
        "guest did not see the room:\n{with_code}"
    );

    let (ok, without) = run_ping(&ping, port, None, &["--search"]);
    assert!(ok, "no-token guest login failed:\n{without}");
    assert!(
        without.contains("0 room(s)"),
        "no-token guest saw another lobby:\n{without}"
    );

    let _ = host.kill();
    let _ = host.wait();
    let _ = child.kill();
    let _ = child.wait();
    let log = fs::read_to_string(&log_path).unwrap_or_default();
    assert!(
        !log.contains(code.canonical()) && !log.contains(&code.display()),
        "the server log contains the room code:\n{log}"
    );
}

/// The Deck/desktop regression: an active discovery session re-queries often enough that a live
/// host never ages out of the list. Runs for 30 s against the shipped drop-in on ports >=32333.
#[test]
#[ignore = "needs a built gvnet-server; runs a 30 s discovery session on ports >=32333"]
fn periodic_discovery_keeps_a_live_host_for_thirty_seconds() {
    let _guard = server_guard();
    let server =
        server_binary().expect("no gvnet-server (build out-test or set EXMBO_TEST_GVNET_SERVER)");
    let dir = tempfile::tempdir().unwrap();
    let port = free_port();
    let discovery_socket = UdpSocket::bind("127.0.0.1:0").unwrap();
    let discovery_port = discovery_socket.local_addr().unwrap().port();
    drop(discovery_socket);

    let log_path = dir.path().join("gvnet-server.log");
    let log = fs::File::create(&log_path).unwrap();
    let mut child = Command::new(&server)
        .args([
            "--bind",
            "127.0.0.1",
            "--port",
            &port.to_string(),
            "--status-port",
            "0",
            "--discovery-port",
            &discovery_port.to_string(),
            "--announce",
        ])
        .stdout(Stdio::from(log.try_clone().unwrap()))
        .stderr(Stdio::from(log))
        .spawn()
        .expect("start gvnet-server");
    wait_ready(port);

    let discovery = Discovery::start(discovery_port);
    discovery.set_auto(true);
    discovery.query_now();
    let start = Instant::now();
    while start.elapsed() < Duration::from_secs(2) && discovery.hosts().is_empty() {
        std::thread::sleep(Duration::from_millis(20));
    }
    let first = discovery.hosts();
    assert!(!first.is_empty(), "no discovery reply");
    assert!(
        first.iter().any(|host| host.tcp == port),
        "the server is not in the list: {first:?}"
    );

    while start.elapsed() < Duration::from_secs(30) {
        assert!(
            !discovery.hosts().is_empty(),
            "the host disappeared after {:?}",
            start.elapsed()
        );
        std::thread::sleep(Duration::from_millis(500));
    }

    let _ = child.kill();
    let _ = child.wait();
}

/// A launcher over `dir` with a complete dump and the fake game, so PLAY reaches the start.
fn launcher_ready(dir: &Path) -> State {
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
    state
        .store
        .set("game_dir", serde_json::json!(dump.display().to_string()));
    state.launch_command = Some(vec![
        env!("CARGO_BIN_EXE_fake-game").to_string(),
        "--exit".to_string(),
        "0".to_string(),
    ]);
    state
}

/// Join mode, one discovered host, PLAY: the launcher uses the advertised code and a guest
/// carrying that token sees the host room.
#[test]
#[ignore = "needs a built gvnet-server; starts a loopback server on ports >=32333"]
fn join_mode_play_uses_the_discovered_code_for_a_real_server() {
    let _guard = server_guard();
    let server =
        server_binary().expect("no gvnet-server (build out-test or set EXMBO_TEST_GVNET_SERVER)");
    let dir = tempfile::tempdir().unwrap();
    let data_dir = dir.path().to_string_lossy().into_owned();
    let env = move |key: &str| {
        matches!(key, "EXMBO_DATA_DIR" | "EXMBO_SECRET_DIR").then(|| data_dir.clone())
    };
    let paths = Paths::from_env(dir.path(), &env);
    let code = room_code::ensure_host_code(&paths).expect("host code");
    let codes_file = room_code::host_codes_path(&paths);
    let ping = build_ping(dir.path());
    let port = free_port();
    let discovery_socket = UdpSocket::bind("127.0.0.1:0").unwrap();
    let discovery_port = discovery_socket.local_addr().unwrap().port();
    drop(discovery_socket);
    let log = fs::File::create(dir.path().join("gvnet-server.log")).unwrap();
    let mut child = Command::new(&server)
        .args([
            "--bind",
            "127.0.0.1",
            "--port",
            &port.to_string(),
            "--status-port",
            "0",
            "--discovery-port",
            &discovery_port.to_string(),
            "--announce",
            "--room-codes-file",
        ])
        .arg(&codes_file)
        .stdout(Stdio::from(log.try_clone().unwrap()))
        .stderr(Stdio::from(log))
        .spawn()
        .expect("start gvnet-server");
    wait_ready(port);

    let mut host = Command::new(&ping)
        .args([
            "127.0.0.1",
            &port.to_string(),
            "Host",
            "local",
            "--token",
            code.canonical(),
            "--create",
            "--hold",
            "8",
        ])
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .spawn()
        .expect("create host room");
    std::thread::sleep(Duration::from_millis(600));

    let state_dir = tempfile::tempdir().unwrap();
    let mut launcher = launcher_ready(state_dir.path());
    launcher.store.set("online_mode", serde_json::json!("join"));
    launcher.store.set("online_server", serde_json::json!(""));
    launcher.store.set("room_code", serde_json::json!(""));
    launcher
        .store
        .set("server_auto_discovery", serde_json::json!(false));
    launcher
        .store
        .set("server_discovery_port", serde_json::json!(discovery_port));
    launcher.server.sync(&launcher.store);
    launcher.server.discovery.query_now();
    let start = Instant::now();
    while start.elapsed() < Duration::from_secs(2) && launcher.server.discovery.hosts().is_empty() {
        std::thread::sleep(Duration::from_millis(20));
    }
    let hosts = launcher.server.discovery.hosts();
    assert_eq!(
        hosts.len(),
        1,
        "expected only the loopback reply: {hosts:?}"
    );
    assert_eq!(hosts[0].room_code.as_deref(), Some(code.canonical()));

    let _ = app::update(&mut launcher, Message::Play);
    assert!(launcher.modal.is_none(), "{:?}", launcher.modal);
    let env = play::launch_environment(&launcher);
    assert_eq!(env["EXMBO_SHADNET_SERVER"], format!("127.0.0.1:{port}"));
    assert_eq!(env["EXMBO_SHADNET_TOKEN"], code.canonical());
    let token = env["EXMBO_SHADNET_TOKEN"].clone();
    let (ok, text) = run_ping(&ping, port, Some(&token), &["--search"]);
    assert!(ok, "guest login failed:\n{text}");
    assert!(
        text.contains("1 room(s)"),
        "guest did not see the room:\n{text}"
    );
    assert!(
        !launcher.store.text("room_code").contains(code.canonical()),
        "the discovered code was persisted"
    );

    let _ = host.kill();
    let _ = host.wait();
    let _ = child.kill();
    let _ = child.wait();
}
