#![allow(clippy::unwrap_used, clippy::expect_used)]
//! Headless screenshots of the Network page with a real gvnet-server started from the page.
//!
//! Ignored by default: it needs `out/gpu/gvnet-server` (or `bin/gvnet-server`) from the port
//! checkout, and writes to `${TMPDIR:-.agent-work/tmp}/network-ui`. Run with:
//! `cargo test --release --test network_shots -- --ignored`.

use std::borrow::Cow;
use std::path::{Path, PathBuf};
use std::time::{Duration, Instant};

use exmbo_launcher::core::paths::Paths;
use exmbo_launcher::ui::app::{self, Message, State};
use exmbo_launcher::ui::pages::server;
use exmbo_launcher::ui::pages::server::ServerMessage;
use exmbo_launcher::ui::pages::Page;
use exmbo_launcher::ui::theme;
use iced::Size;
use iced_test::core::Settings;
use iced_test::simulator::Simulator;
use image::codecs::png::{CompressionType, FilterType, PngEncoder};
use image::{ExtendedColorType, ImageEncoder, RgbaImage};

fn scratch_dir(name: &str) -> PathBuf {
    let root = PathBuf::from(env!("CARGO_MANIFEST_DIR"))
        .parent()
        .unwrap()
        .to_path_buf();
    let base = std::env::var_os("TMPDIR")
        .map(PathBuf::from)
        .unwrap_or_else(|| root.join(".agent-work/tmp"));
    std::fs::create_dir_all(&base).unwrap();
    base.join(name)
}

fn render(state: &mut State, width: u32, height: u32) -> RgbaImage {
    std::env::set_var("ICED_TEST_BACKEND", "tiny-skia");
    state.window_size = Size::new(width as f32, height as f32);
    let settings = Settings {
        fonts: theme::font_bytes().map(Cow::Borrowed).to_vec(),
        default_font: theme::UI_FONT,
        ..Settings::default()
    };
    let size = Size::new(width as f32, height as f32);
    let mut ui = Simulator::with_size(settings, size, app::view(state));
    let snapshot = ui.snapshot(&theme::theme()).unwrap();
    let scratch = tempfile::tempdir().unwrap();
    assert!(snapshot
        .matches_image(scratch.path().join("render.png"))
        .unwrap());
    let written = std::fs::read_dir(scratch.path())
        .unwrap()
        .next()
        .unwrap()
        .unwrap()
        .path();
    downsample(&image::open(written).unwrap().to_rgba8())
}

fn downsample(full: &RgbaImage) -> RgbaImage {
    let row = full.width() as usize * 4;
    let mut out = Vec::with_capacity(full.as_raw().len() / 4);
    for rows in full.as_raw().chunks_exact(2 * row) {
        let (upper, lower) = rows.split_at(row);
        for (top, bottom) in upper.chunks_exact(8).zip(lower.chunks_exact(8)) {
            for channel in 0..4 {
                let sum = u32::from(top[channel])
                    + u32::from(top[channel + 4])
                    + u32::from(bottom[channel])
                    + u32::from(bottom[channel + 4]);
                out.push(((sum + 2) / 4) as u8);
            }
        }
    }
    RgbaImage::from_raw(full.width() / 2, full.height() / 2, out).unwrap()
}

/// One-shot LAN replies for the Join Home picker screenshots. The source address matches the
/// advertised address, as `accept_host` now requires.
fn seed_discovered_hosts(state: &mut State, count: usize) {
    use std::net::UdpSocket;

    if count == 0 {
        return;
    }
    let responder = UdpSocket::bind("127.0.0.1:0").unwrap();
    let port = responder.local_addr().unwrap().port();
    let lines: Vec<String> = (0..count)
        .map(|index| {
            format!(
                r#"GVNET1 {{"name":"Host {index}","addr":"127.0.0.1","tcp":{},"udp":{},"players":1,"rooms":1,"protocol":1,"password":false}}"#,
                31333 + index,
                31334 + index
            )
        })
        .collect();
    let handle = std::thread::spawn(move || {
        let mut buf = [0u8; 64];
        if let Ok((_, from)) = responder.recv_from(&mut buf) {
            for line in lines {
                let _ = responder.send_to(line.as_bytes(), from);
            }
        }
    });
    state
        .store
        .set("server_discovery_port", u64::from(port).into());
    state.server.sync(&state.store);
    state.server.discovery.query_now();
    let start = std::time::Instant::now();
    while start.elapsed() < Duration::from_secs(2) && state.server.discovery.hosts().len() < count {
        std::thread::sleep(Duration::from_millis(20));
    }
    assert_eq!(state.server.discovery.hosts().len(), count);
    let _ = handle.join();
}

/// A TCP port that is free right now: the usual number, else a readable alternate, else any free
/// port. Another worker may be running a probe server on the defaults.
fn free_port(preferred: u16, fallback: u16) -> u16 {
    for port in [preferred, fallback] {
        if std::net::TcpListener::bind(("127.0.0.1", port)).is_ok() {
            return port;
        }
    }
    std::net::TcpListener::bind("127.0.0.1:0")
        .unwrap()
        .local_addr()
        .unwrap()
        .port()
}

fn save(image: &RgbaImage, path: &Path) {
    std::fs::create_dir_all(path.parent().unwrap()).unwrap();
    let rgb: Vec<u8> = image
        .pixels()
        .flat_map(|pixel| [pixel[0], pixel[1], pixel[2]])
        .collect();
    let file = std::io::BufWriter::new(std::fs::File::create(path).unwrap());
    PngEncoder::new_with_quality(file, CompressionType::Best, FilterType::Adaptive)
        .write_image(&rgb, image.width(), image.height(), ExtendedColorType::Rgb8)
        .unwrap();
}

#[test]
#[ignore = "starts the real gvnet-server and writes ${TMPDIR:-.agent-work/tmp}/network-ui"]
fn network_page_local_mode_with_the_real_server() {
    let port = PathBuf::from(env!("CARGO_MANIFEST_DIR"))
        .parent()
        .unwrap()
        .to_path_buf();
    assert!(
        port.join("out/gpu/gvnet-server").is_file() || port.join("bin/gvnet-server").is_file(),
        "build the server first"
    );
    let data = tempfile::tempdir().unwrap();
    let data_dir = data.path().to_string_lossy().into_owned();
    let env = move |key: &str| match key {
        "EXMBO_DATA_DIR" | "EXMBO_SECRET_DIR" => Some(data_dir.clone()),
        _ => None,
    };
    let mut state = State::new(Paths::from_env(&port, &env));
    state.splash.done = true;
    state.joystick_opener = |_| Err(exmbo_launcher::core::joysticks::JoyError::Missing);
    state.store.set("online_mode", "local".into());
    state.store.set("server_name", "Gundam host".into());
    // Another worker may be probing on the default ports; use a free one so this server is ours.
    let server_port = free_port(31333, 32333);
    let mut status_port = free_port(31336, 32336);
    if status_port == server_port {
        status_port = free_port(31337, 32337);
    }
    state
        .store
        .set("server_port", u64::from(server_port).into());
    state
        .store
        .set("server_status_port", u64::from(status_port).into());
    let _ = app::update(&mut state, Message::ShowPage(Page::Network));

    // Start from the page, as the player does.
    let _ = app::update(&mut state, Message::Server(server::ServerMessage::Start));
    state.server.sync(&state.store);
    let start = Instant::now();
    while start.elapsed() < Duration::from_secs(8) {
        let probe = state.server.probe.probe_now();
        if probe.ready && probe.status.is_some() {
            break;
        }
        std::thread::sleep(Duration::from_millis(200));
    }
    let probe = state.server.probe.probe_now();
    assert!(probe.ready, "server did not answer: {:?}", probe.checks);
    state.server.log_tail =
        exmbo_launcher::core::server::read_log_tail(&state.server.process.log_path, 200);
    let _ = app::update(
        &mut state,
        Message::Tick(Instant::now() + Duration::from_millis(500)),
    );

    let out = scratch_dir("network-ui");
    save(
        &render(&mut state, 1280, 2200),
        &out.join("network-local.png"),
    );

    // The invite dialog: the page fills in a room code and asks before anything starts.
    state.store.set("web_server", "match.example:31333".into());
    let _ = app::update(
        &mut state,
        Message::Server(server::ServerMessage::JoinEntered("MASK-CODE".into())),
    );
    let _ = app::update(&mut state, Message::Server(server::ServerMessage::Join));
    save(
        &render(&mut state, 1280, 2200),
        &out.join("network-local-join.png"),
    );

    // A bare code with no public server is a configuration error, not a join question.
    let _ = app::update(
        &mut state,
        Message::Modal(exmbo_launcher::ui::widgets::modal::ModalMessage::Dismiss),
    );
    state.store.set("web_server", "".into());
    let _ = app::update(
        &mut state,
        Message::Server(server::ServerMessage::JoinEntered("MASK-CODE".into())),
    );
    let _ = app::update(&mut state, Message::Server(server::ServerMessage::Join));
    save(
        &render(&mut state, 1280, 2200),
        &out.join("network-local-no-web.png"),
    );

    let _ = state.server.process.stop_now(&state.store, &state.paths);
}

#[test]
#[ignore = "writes the Host/Join room-code card screenshots; no game is launched"]
fn room_code_cards_are_masked_at_1280x800_and_1920x1080() {
    let port_dir = PathBuf::from(env!("CARGO_MANIFEST_DIR"))
        .parent()
        .unwrap()
        .to_path_buf();
    let data = tempfile::tempdir().unwrap();
    let data_dir = data.path().to_string_lossy().into_owned();
    let env = move |key: &str| match key {
        "EXMBO_DATA_DIR" | "EXMBO_SECRET_DIR" => Some(data_dir.clone()),
        _ => None,
    };
    let mut state = State::new(Paths::from_env(&port_dir, &env));
    state.splash.done = true;
    state.joystick_opener = |_| Err(exmbo_launcher::core::joysticks::JoyError::Missing);
    state.store.set("player_name", "WingDeck".into());
    state.store.set("server_name", "Gundam host".into());
    state.store.set("server_auto_discovery", true.into());
    let _ = app::update(
        &mut state,
        Message::Set("online_mode".into(), "host".into()),
    );
    state.server.sync_at(&state.store, state.now);
    let out = port_dir.join(".agent-work/evidence/room-codes-ui");

    let _ = app::update(&mut state, Message::ShowPage(Page::Home));
    for (width, height) in [(1280u32, 800u32), (1920, 1080)] {
        save(
            &render(&mut state, width, height),
            &out.join(format!("host-home-{width}x{height}.png")),
        );
    }
    let _ = app::update(&mut state, Message::ShowPage(Page::Network));
    let _ = app::update(
        &mut state,
        Message::Tick(Instant::now() + Duration::from_millis(500)),
    );
    for (width, height) in [(1280u32, 800u32), (1920, 1080)] {
        save(
            &render(&mut state, width, height),
            &out.join(format!("host-network-{width}x{height}.png")),
        );
    }

    // The Join card: a typed internet code stays masked while the player confirms the host.
    let _ = app::update(
        &mut state,
        Message::Set("online_mode".into(), "join".into()),
    );
    let _ = app::update(
        &mut state,
        Message::Set("online_server".into(), "match.example:31333".into()),
    );
    let _ = app::update(
        &mut state,
        Message::Set("room_code".into(), "ABCDEFGHJKLMNPQR".into()),
    );
    state.server.room_code_focused = false;
    let _ = app::update(&mut state, Message::ShowPage(Page::Network));
    let _ = app::update(
        &mut state,
        Message::Tick(Instant::now() + Duration::from_millis(500)),
    );
    for (width, height) in [(1280u32, 800u32), (1920, 1080)] {
        save(
            &render(&mut state, width, height),
            &out.join(format!("join-network-{width}x{height}.png")),
        );
    }
    // The screenshots are written for visual inspection; the UI tests assert the mask itself.
    for name in [
        "host-home-1280x800.png",
        "host-home-1920x1080.png",
        "host-network-1280x800.png",
        "host-network-1920x1080.png",
        "join-network-1280x800.png",
        "join-network-1920x1080.png",
    ] {
        assert!(out.join(name).is_file(), "missing {name}");
    }
}

#[test]
#[ignore = "writes the Home/Network UI screenshots; no game is launched"]
fn home_and_network_mode_screenshots() {
    let port = PathBuf::from(env!("CARGO_MANIFEST_DIR"))
        .parent()
        .unwrap()
        .to_path_buf();
    let data = tempfile::tempdir().unwrap();
    let data_dir = data.path().to_string_lossy().into_owned();
    let env = move |key: &str| match key {
        "EXMBO_DATA_DIR" | "EXMBO_SECRET_DIR" => Some(data_dir.clone()),
        _ => None,
    };
    let mut state = State::new(Paths::from_env(&port, &env));
    state.splash.done = true;
    state.joystick_opener = |_| Err(exmbo_launcher::core::joysticks::JoyError::Missing);
    state.store.set("player_name", "WingDeck".into());
    state.store.set("server_name", "Gundam host".into());
    state.store.set("server_auto_discovery", true.into());
    let out = std::env::var_os("EXMBO_LAYOUT_SHOTS")
        .map(PathBuf::from)
        .unwrap_or_else(|| scratch_dir("launcher-layout"));
    let settle = |state: &mut State| {
        state.server.sync_at(&state.store, state.now);
        let _ = state.server.probe.probe_now();
    };

    for mode in ["off", "local", "host", "join", "code", "shadnet"] {
        state.store.set("online_mode", mode.into());
        match mode {
            "join" => {
                state.store.set("online_server", "192.0.2.10:31333".into());
            }
            "code" => {
                state.store.set("web_server", "match.example:31333".into());
                state
                    .store
                    .set("web_join_url", "https://match.example/join".into());
            }
            "shadnet" => {
                state
                    .store
                    .set("shadnet_server", "shadnet.example:31333".into());
                state.store.set("shadnet_npid", "WingDeck".into());
            }
            _ => {}
        }
        settle(&mut state);

        let _ = app::update(&mut state, Message::ShowPage(Page::Home));
        let _ = app::update(
            &mut state,
            Message::Tick(Instant::now() + Duration::from_millis(500)),
        );
        for (width, height) in [(1280u32, 800u32), (1920, 1080)] {
            save(
                &render(&mut state, width, height),
                &out.join(format!("home-{mode}-{width}x{height}.png")),
            );
        }

        let _ = app::update(&mut state, Message::ShowPage(Page::Network));
        let _ = app::update(
            &mut state,
            Message::Tick(Instant::now() + Duration::from_millis(500)),
        );
        for (width, height) in [(1280u32, 800u32), (1920, 1080)] {
            save(
                &render(&mut state, width, height),
                &out.join(format!("network-{mode}-{width}x{height}.png")),
            );
        }
    }
}

#[test]
#[ignore = "writes the Join-mode Home picker screenshots; no game is launched"]
fn join_picker_screenshots_with_zero_to_four_hosts() {
    let port_dir = PathBuf::from(env!("CARGO_MANIFEST_DIR"))
        .parent()
        .unwrap()
        .to_path_buf();
    let out = port_dir.join(".agent-work/evidence/join-picker");
    for count in [0usize, 1, 2, 4] {
        let data = tempfile::tempdir().unwrap();
        let data_dir = data.path().to_string_lossy().into_owned();
        let env = move |key: &str| match key {
            "EXMBO_DATA_DIR" | "EXMBO_SECRET_DIR" => Some(data_dir.clone()),
            _ => None,
        };
        let mut state = State::new(Paths::from_env(&port_dir, &env));
        state.splash.done = true;
        state.joystick_opener = |_| Err(exmbo_launcher::core::joysticks::JoyError::Missing);
        state.store.set("player_name", "WingDeck".into());
        state.store.set("online_mode", "join".into());
        state.store.set("online_server", "192.0.2.10:31333".into());
        let _ = app::update(&mut state, Message::ShowPage(Page::Home));
        for (width, height) in [(1280u32, 800u32), (1920, 1080)] {
            // A software render can outlast the discovery window; the view is built from the
            // list at the moment it is captured, so refresh right before each size.
            seed_discovered_hosts(&mut state, count);
            save(
                &render(&mut state, width, height),
                &out.join(format!("join-home-{count}-{width}x{height}.png")),
            );
        }
        if count == 4 {
            // The selection is resolved against the live list, which may have aged out during
            // the renders above.
            seed_discovered_hosts(&mut state, count);
            let _ = app::update(
                &mut state,
                Message::Server(ServerMessage::SelectJoinHost("127.0.0.1:31333".into())),
            );
            for (width, height) in [(1280u32, 800u32), (1920, 1080)] {
                seed_discovered_hosts(&mut state, count);
                save(
                    &render(&mut state, width, height),
                    &out.join(format!("join-home-4-selected-{width}x{height}.png")),
                );
            }
        }
    }
    for count in [0usize, 1, 2, 4] {
        for (width, height) in [(1280u32, 800u32), (1920, 1080)] {
            assert!(out
                .join(format!("join-home-{count}-{width}x{height}.png"))
                .is_file());
        }
    }
}
