//! T1 W8: the launcher's real Host -> Start server path, without the window.
//!
//! It reads the same settings the Network page writes, calls `ServerProcess::start` (which calls
//! `start_spec`, creates the host room-code file, and spawns the bundled server), waits for the
//! server to listen, then stops it. Used by tests/win-net-wine.sh under Wine; a failure here is a
//! launcher-level host failure, not a hand-written imitation of one.

use std::net::TcpStream;
use std::path::{Path, PathBuf};
use std::time::{Duration, Instant};

use exmbo_launcher::core::paths::Paths;
use exmbo_launcher::core::room_code;
use exmbo_launcher::core::server::ServerProcess;
use exmbo_launcher::core::store::Store;
use serde_json::json;

fn value(args: &[String], flag: &str) -> Option<String> {
    args.iter()
        .position(|arg| arg == flag)
        .and_then(|at| args.get(at + 1))
        .cloned()
}

fn fail(message: &str) -> ! {
    eprintln!("W8: FAIL {message}");
    std::process::exit(1);
}

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let port_dir = value(&args, "--port-dir").unwrap_or_else(|| fail("missing --port-dir"));
    let data_dir = value(&args, "--data-dir").unwrap_or_else(|| fail("missing --data-dir"));
    let secret_dir = value(&args, "--secret-dir");
    let port: u16 = value(&args, "--port")
        .unwrap_or_else(|| fail("missing --port"))
        .parse()
        .unwrap_or_else(|_| fail("bad --port"));
    let expected_file = value(&args, "--expect-code-file");
    let seed_legacy = value(&args, "--seed-legacy");
    let seed_only = args.iter().any(|arg| arg == "--seed-only");

    let port_dir = PathBuf::from(port_dir);
    let data_dir = PathBuf::from(data_dir);

    // The same Paths the launcher derives from its environment.
    let env_port = port_dir.to_string_lossy().into_owned();
    let env_data = data_dir.to_string_lossy().into_owned();
    let env_secret = secret_dir.clone();
    let paths = Paths::from_env(&port_dir, &move |key: &str| match key {
        "EXMBO_PORT_DIR" => Some(env_port.clone()),
        "EXMBO_DATA_DIR" => Some(env_data.clone()),
        "EXMBO_SECRET_DIR" => env_secret.clone(),
        _ => std::env::var(key).ok(),
    });

    // A one-time migration is exercised by writing a code at the old path first. The old layout
    // is the data folder, so a Paths with secret_dir == data_dir writes exactly that file.
    if let Some(code_text) = seed_legacy.as_deref() {
        let code =
            room_code::RoomCode::parse(code_text).unwrap_or_else(|_| fail("bad legacy code"));
        // The old layout kept the file under the data folder. Point both dirs there so
        // write_host_code writes exactly `<data dir>/gvnet/room-codes`.
        let old_data = data_dir.to_string_lossy().into_owned();
        let old_port = port_dir.to_string_lossy().into_owned();
        let old_paths = Paths::from_env(&port_dir, &move |key: &str| match key {
            "EXMBO_PORT_DIR" => Some(old_port.clone()),
            "EXMBO_DATA_DIR" | "EXMBO_SECRET_DIR" => Some(old_data.clone()),
            _ => std::env::var(key).ok(),
        });
        let legacy_file = room_code::host_codes_path(&old_paths);
        let legacy_parent = legacy_file
            .parent()
            .unwrap_or_else(|| fail("legacy code path has no folder"));
        std::fs::create_dir_all(legacy_parent)
            .unwrap_or_else(|error| fail(&format!("create legacy folder: {error}")));
        room_code::write_host_code(&old_paths, &code)
            .unwrap_or_else(|error| fail(&format!("write legacy code: {error}")));
        if seed_only {
            return;
        }
    }

    let (mut store, unreadable) = Store::load(&paths);
    if !unreadable.is_empty() {
        fail("the launcher reported unreadable settings");
    }
    if args.iter().any(|arg| arg == "--print-state") {
        // Booleans and a length only: the room code itself never reaches the log.
        println!(
            "W8: state tightened={} insecure={} commands_present={} room_code_len={}",
            store.app_tightened(),
            store.app_insecure(),
            !store.text("server_start_command").is_empty()
                || !store.text("server_stop_command").is_empty(),
            store.text("room_code").len()
        );
    }
    store.set("online_mode", json!("host"));
    store.set("server_port", json!(port));
    store.set("server_status_port", json!(0));
    store.set("server_discovery_port", json!(0));
    store.set("server_keep_running", json!(false));

    let log_parent = data_dir.join("out");
    std::fs::create_dir_all(&log_parent)
        .unwrap_or_else(|error| fail(&format!("create log folder: {error}")));
    let mut process = ServerProcess::new(log_parent.join("gvnet-server.log"));
    process
        .start(&store, &paths)
        .unwrap_or_else(|error| fail(&format!("launcher start: {error}")));

    let code_file = room_code::host_codes_path(&paths);
    let deadline = Instant::now() + Duration::from_secs(25);
    let mut code = None;
    let mut listening = false;
    while Instant::now() < deadline {
        if code.is_none() {
            match room_code::read_host_code(&paths) {
                Ok(Some(found)) => code = Some(found),
                Ok(None) => {}
                Err(error) => fail(&format!("launcher room-code check: {error}")),
            }
        }
        if !listening {
            listening = TcpStream::connect(("127.0.0.1", port)).is_ok();
        }
        if code.is_some() && listening {
            break;
        }
        std::thread::sleep(Duration::from_millis(100));
    }
    let code = match code {
        Some(code) => code,
        None => fail(&format!("no host code at {}", code_file.display())),
    };
    if !listening {
        fail(&format!("server did not listen on 127.0.0.1:{port}"));
    }
    if let Some(expected) = expected_file {
        if Path::new(&expected) != code_file {
            fail(&format!(
                "room-code path is {}, expected {expected}",
                code_file.display()
            ));
        }
    }
    if seed_legacy.is_some() && paths.legacy_room_codes_path().exists() {
        fail(&format!(
            "legacy code was not removed: {}",
            paths.legacy_room_codes_path().display()
        ));
    }

    println!(
        "W8: PASS code_file={} code_len={} server=127.0.0.1:{}",
        code_file.display(),
        code.canonical().len(),
        port
    );
    let _ = process.stop_now(&store, &paths);
}
