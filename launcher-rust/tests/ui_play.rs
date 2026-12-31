#![allow(clippy::unwrap_used, clippy::expect_used)]
//! PLAY and STOP (Task 33): the checks before the start, the live log, the exit and
//! `close_on_play`. Ports of `tests/test_launcher_close_on_play.py` and
//! `tests/test_launcher_run_log.py` (the halves that are not Tk). The game is always the
//! `fake-game` test binary, never `run.py`.

mod common;

use std::fs;
use std::path::{Path, PathBuf};
use std::time::{Duration, Instant};

use std::sync::Arc;

use common::releases::{next_call, Call, FakeReleases};
use common::sfo;
use exmbo_launcher::core::launch::Exit;
use exmbo_launcher::core::log::{ExitHint, RealExitCode};
use exmbo_launcher::core::paths::Paths;
use exmbo_launcher::core::release::{Channel, Release, ReleaseId};
use exmbo_launcher::core::update::ReleaseHost;
use exmbo_launcher::ui::app::{self, Message, State};
use exmbo_launcher::ui::fire;
use exmbo_launcher::ui::home;
use exmbo_launcher::ui::pages::Page;
use exmbo_launcher::ui::play::{self, GameMessage, GameState, LiveAction};
use exmbo_launcher::ui::update::{Listing, UpdateMessage};
use exmbo_launcher::ui::widgets::modal::{ModalKind, ModalMessage};
use iced_test::simulator::simulator;
use serde_json::json;

/// The longest any test waits for the fake game.
const BOUND: Duration = Duration::from_secs(10);

const PREPARING: &str = "Preparing the game; it opens in its own window…";
/// The line under the settings line while no game is busy.
const HINT: &str = "In the game: F1 or Select+Start opens the port's menu.";

/// A launcher over `dir` only (its port and data folder), with the splash already gone.
fn state_in(dir: &Path) -> State {
    state_over(dir, FakeReleases::new().0.host())
}

/// `state_in` over a release host of the test's.
fn state_over(dir: &Path, host: Arc<dyn ReleaseHost>) -> State {
    let root = dir.display().to_string();
    let env = move |key: &str| match key {
        "APPDATA" | "USERPROFILE" | "HOME" | "XDG_CONFIG_HOME" => Some(root.clone()),
        _ => None,
    };
    let mut state = State::with_host(Paths::from_env(dir, &env), host);
    state.splash.done = true;
    state
}

fn send(state: &mut State, message: Message) {
    let _ = app::update(state, message);
}

fn set(state: &mut State, key: &str, value: serde_json::Value) {
    send(state, Message::Set(key.to_string(), value));
}

/// PLAY starts the fake game with `args` instead of `run.py`.
fn fake_game(state: &mut State, args: &[&str]) {
    let mut command = vec![env!("CARGO_BIN_EXE_fake-game").to_string()];
    command.extend(args.iter().map(|arg| arg.to_string()));
    state.launch_command = Some(command);
}

fn game_sfo() -> Vec<u8> {
    sfo(&[
        ("TITLE_ID", "CUSA18758"),
        ("TITLE", "Mobile Suit Gundam Extreme VS. Maxi Boost ON"),
        ("APP_VER", "01.15"),
    ])
}

/// `eboot.bin` and a tiny `param.sfo`: what `GameFolder::info` needs, without the modules.
fn eboot_and_sfo(folder: &Path) {
    fs::create_dir_all(folder.join("sce_sys")).unwrap();
    fs::write(folder.join("eboot.bin"), b"elf").unwrap();
    fs::write(folder.join("sce_sys").join("param.sfo"), game_sfo()).unwrap();
}

/// A dump with every file PLAY checks.
fn full_dump(folder: &Path) {
    eboot_and_sfo(folder);
    fs::create_dir_all(folder.join("sce_module")).unwrap();
    fs::write(folder.join("sce_module").join("libc.prx"), b"prx").unwrap();
    fs::write(folder.join("sce_module").join("libSceFios2.prx"), b"prx").unwrap();
    fs::write(folder.join("sce_module").join("libSceNpToolkit2.prx"), b"prx").unwrap();
}

fn text_of(path: &Path) -> String {
    path.display().to_string()
}

/// A launcher over `dir` whose game folder is a full dump and whose PLAY starts the fake game.
fn ready(dir: &Path, args: &[&str]) -> State {
    ready_over(state_in(dir), dir, args)
}

/// `ready` over a state of the test's.
fn ready_over(mut state: State, dir: &Path, args: &[&str]) -> State {
    let dump = dir.join("dump");
    full_dump(&dump);
    set(&mut state, "game_dir", json!(text_of(&dump)));
    fake_game(&mut state, args);
    state
}

fn idle(state: &State) -> bool {
    matches!(state.game, GameState::Idle)
}

fn pid(state: &State) -> u32 {
    match &state.game {
        GameState::Preparing { handle, .. } | GameState::Running { handle, .. } => handle.pid,
        other => panic!("no game runs: {other:?}"),
    }
}

fn hidden(state: &State) -> bool {
    match &state.game {
        GameState::Preparing { hidden, .. } | GameState::Running { hidden, .. } => *hidden,
        _ => false,
    }
}

/// Applies the game's events as the clock does until `done` holds (at most `bound`); returns the
/// status after each event.
fn pump(state: &mut State, bound: Duration, done: impl Fn(&State) -> bool) -> Vec<String> {
    let started = Instant::now();
    let mut statuses = Vec::new();
    while !done(state) {
        assert!(
            started.elapsed() < bound,
            "not there after {bound:?}: {:?}",
            state.game
        );
        for message in play::drain_events(state) {
            send(state, Message::Game(message));
            statuses.push(state.status.clone());
        }
        std::thread::sleep(Duration::from_millis(10));
    }
    statuses
}

fn error_text(state: &State) -> String {
    let shown = state.modal.clone().expect("an error dialog");
    assert!(matches!(shown.kind, ModalKind::Error), "{shown:?}");
    shown.text
}

/// The messages a click on `label` sends; empty for a disabled button.
fn click(state: &State, label: &str) -> Vec<Message> {
    let mut ui = simulator(app::view(state));
    ui.click(label)
        .unwrap_or_else(|error| panic!("click {label:?}: {error:?}"));
    ui.into_messages().collect()
}

fn shows(state: &State, label: &str) -> bool {
    simulator(app::view(state)).find(label).is_ok()
}

#[test]
fn play_refuses_without_eboot_and_opens_game_page() {
    let dir = tempfile::tempdir().unwrap();
    let empty = dir.path().join("empty");
    fs::create_dir_all(&empty).unwrap();
    let mut state = state_in(dir.path());
    set(&mut state, "game_dir", json!(text_of(&empty)));
    fake_game(&mut state, &["--lines", "1", "--exit", "0"]);
    send(&mut state, Message::Play);
    assert_eq!(error_text(&state), "Choose the game folder with eboot.bin.");
    assert_eq!(state.page, Page::Game);
    assert!(idle(&state));
    // PLAY saved the settings first.
    let saved = fs::read_to_string(state.paths.config_file()).unwrap();
    assert!(saved.contains("empty"), "{saved}");
}

#[test]
fn play_names_missing_files() {
    let dir = tempfile::tempdir().unwrap();
    let dump = dir.path().join("dump");
    eboot_and_sfo(&dump);
    let mut state = state_in(dir.path());
    set(&mut state, "game_dir", json!(text_of(&dump)));
    fake_game(&mut state, &["--lines", "1", "--exit", "0"]);
    send(&mut state, Message::Play);
    assert_eq!(
        error_text(&state),
        "The game dump is incomplete. Missing or empty files:\n\nsce_module/libc.prx\n\
         sce_module/libSceFios2.prx\nsce_module/libSceNpToolkit2.prx\n\nDump the game again, or copy these files from a complete dump."
    );
    assert_eq!(state.page, Page::Game);
    assert!(idle(&state));

    // An empty eboot.bin still counts as a game folder, and is named as empty.
    full_dump(&dump);
    fs::write(dump.join("eboot.bin"), b"").unwrap();
    send(&mut state, Message::Modal(ModalMessage::Dismiss));
    send(&mut state, Message::ShowPage(Page::Home));
    send(&mut state, Message::Play);
    assert!(
        error_text(&state).contains("files:\n\neboot.bin (empty)\n\n"),
        "{}",
        error_text(&state)
    );
    assert_eq!(state.page, Page::Game);
    fs::write(dump.join("eboot.bin"), b"elf").unwrap();

    // The update folder: the game folder itself is refused, then an incomplete one is named.
    set(&mut state, "update_dir", json!(text_of(&dump)));
    send(&mut state, Message::Play);
    assert_eq!(
        error_text(&state),
        "Choose two separate folders for the game and its update, or leave the update folder empty."
    );
    let update = dir.path().join("update");
    fs::create_dir_all(update.join("sce_sys").join("param.sfo")).unwrap();
    fs::write(update.join("eboot.bin"), b"elf").unwrap();
    set(&mut state, "update_dir", json!(text_of(&update)));
    send(&mut state, Message::ShowPage(Page::Home));
    send(&mut state, Message::Play);
    assert_eq!(
        error_text(&state),
        format!(
            "The update folder {} is incomplete. Missing or empty files:\n\n\
             sce_sys/param.sfo (a folder, not a file)\n\nChoose the folder of the update \
             (eboot.bin, sce_sys), or leave it empty.",
            text_of(&update)
        )
    );
    assert_eq!(state.page, Page::Game);
    assert!(idle(&state));
}

#[test]
fn describe_missing_labels_every_state() {
    use exmbo_launcher::core::game::FileState;
    let missing = [
        ("a".to_string(), FileState::Missing),
        ("b".to_string(), FileState::Empty),
        ("c".to_string(), FileState::Unreadable),
        ("d".to_string(), FileState::Invalid),
        ("e".to_string(), FileState::Folder),
    ];
    assert_eq!(
        play::describe_missing("en", &missing),
        [
            "a",
            "b (empty)",
            "c (unreadable)",
            "d (not a param.sfo)",
            "e (a folder, not a file)"
        ]
    );
}

#[test]
fn play_creates_the_missing_mbon_save_seed_and_keeps_an_existing_one() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = ready(dir.path(), &["--lines", "1", "--exit", "0"]);
    let seed = state
        .paths
        .user_dir(&state.store.text("user_dir"))
        .join("savedata/1/CUSA18758/sce_sdmemory/memory.dat");
    assert!(!seed.exists());

    send(&mut state, Message::Play);
    assert!(matches!(state.game, GameState::Preparing { .. }));
    let bytes = fs::read(&seed).unwrap();
    assert_eq!(bytes.len(), 2 * 1024 * 1024);
    assert!(bytes.iter().all(|byte| *byte == 0));
    pump(&mut state, BOUND, idle);

    fs::write(&seed, b"player save").unwrap();
    send(&mut state, Message::Play);
    pump(&mut state, BOUND, idle);
    assert_eq!(fs::read(&seed).unwrap(), b"player save");
}

#[test]
fn play_runs_the_fake_game_and_shows_its_lines_then_the_exit() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = ready(
        dir.path(),
        &[
            "--say",
            "mmap failed of guest memory (error 1455)",
            "--lines",
            "5",
            "--exit",
            "3",
        ],
    );
    state.log.push_text("an older run\n");
    assert!(click(&state, "PLAY")
        .iter()
        .any(|message| matches!(message, Message::Play)));

    send(&mut state, Message::Play);
    assert!(
        matches!(state.game, GameState::Preparing { hidden: false, .. }),
        "{:?}",
        state.game
    );
    assert_eq!(state.status, PREPARING);
    // The status takes the hint's place under the settings line (mockup `#status`).
    assert_eq!(home::status_line(&state), PREPARING);
    assert!(shows(&state, PREPARING));
    assert!(!shows(&state, HINT));
    assert!(state.log.is_empty(), "the log starts empty");
    assert!(state.modal.is_none());
    // PLAY turns into a disabled RUNNING next to STOP.
    assert!(click(&state, "RUNNING").is_empty());
    assert!(click(&state, "STOP")
        .iter()
        .any(|message| matches!(message, Message::Stop)));
    // A second PLAY while it runs does nothing.
    let first = pid(&state);
    send(&mut state, Message::Play);
    assert_eq!(pid(&state), first);

    // What run.py prints moves the status on; a line naming a known failure keeps its advice.
    let line = |text: &str| Message::Game(GameMessage::Output(vec![text.to_string()]));
    send(&mut state, line("Entering original x86-64 code\n"));
    assert!(matches!(state.game, GameState::Running { .. }));
    assert_eq!(state.status, "The game is running.");
    send(&mut state, line("restarting through run.py\n"));
    assert_eq!(state.status, "Restarting with the new settings…");
    send(
        &mut state,
        line("mmap failed of guest memory (error 1455)\n"),
    );
    // A generic guest memory line takes the advice of the system the launcher runs on.
    let advice = if cfg!(windows) {
        ExitHint::GuestMemory
    } else {
        ExitHint::LinuxMemory
    };
    assert!(matches!(state.game, GameState::Running { .. }));

    let statuses = pump(&mut state, BOUND, idle);
    assert!(statuses.contains(&"Restarting with the new settings…".to_string()));
    assert_eq!(statuses.last().map(String::as_str), Some(""));
    let log: Vec<&str> = state.log.lines().collect();
    for k in 1..=5 {
        assert!(log.contains(&format!("line {k}").as_str()), "{log:?}");
    }
    let text = state.log.text();
    assert!(
        text.ends_with(&format!(
            "line 5\n\nThe game exited (code 3).\n{}",
            advice.text_en()
        )),
        "{text}"
    );
    // The advice opened the Log page (2.7.0); Esc brings the Home back, where PLAY is back with
    // the hint under the settings line.
    assert_eq!(state.page, Page::Log);
    send(&mut state, Message::CloseDrawer);
    assert!(idle(&state));
    assert!(state.status.is_empty());
    assert_eq!(home::status_line(&state), HINT);
    assert!(shows(&state, HINT));
    assert!(!shows(&state, "RUNNING"));
    assert!(!shows(&state, "STOP"));
    // The exit is explained by its advice, so it asks no crash question (rc11 did not either;
    // 76d4db2 classified hinted exits as Crashed and opened the modal over PLAY).
    assert!(state.modal.is_none(), "{:?}", state.modal);
    assert!(click(&state, "PLAY")
        .iter()
        .any(|message| matches!(message, Message::Play)));
}

#[test]
fn the_clock_drains_the_game_output() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = ready(dir.path(), &["--lines", "2", "--exit", "0"]);
    send(&mut state, Message::Play);
    let started = Instant::now();
    while !idle(&state) {
        assert!(started.elapsed() < BOUND, "{:?}", state.game);
        send(&mut state, Message::Tick(iced::time::Instant::now()));
        std::thread::sleep(Duration::from_millis(10));
    }
    assert!(state
        .log
        .text()
        .contains("line 2\n\nThe game exited (code 0)."));
}

#[test]
fn stop_terminates_and_reports() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = ready(
        dir.path(),
        &["--lines", "1000", "--delay-ms", "50", "--exit", "0"],
    );
    send(&mut state, Message::Play);
    pump(&mut state, BOUND, |state| !state.log.is_empty());
    assert!(!idle(&state));
    send(&mut state, Message::Stop);
    pump(&mut state, Duration::from_secs(5), idle);
    let text = state.log.text();
    assert!(text.contains("line 1"), "{text}");
    assert!(!text.contains("line 1000"), "{text}");
    assert!(text.contains("\n\nThe game exited (code "), "{text}");
    assert!(!text.contains("(code 0)"), "{text}");
}

#[test]
fn close_on_play_hides_only_while_running() {
    assert_eq!(play::HIDE_DELAY, Duration::from_secs(5));
    let dir = tempfile::tempdir().unwrap();
    let mut state = ready(
        dir.path(),
        &["--lines", "1000", "--delay-ms", "50", "--exit", "0"],
    );
    set(&mut state, "close_on_play", json!(true));

    // test_active_game_hides_window_without_destroying_the_reader_owner
    send(&mut state, Message::Play);
    let running = pid(&state);
    send(&mut state, Message::Game(GameMessage::HideForGame(running)));
    assert!(hidden(&state));
    assert!(!state.visible);
    assert!(play::exit_after_game(&state));
    // The game and its output reader stay.
    pump(&mut state, BOUND, |state| !state.log.is_empty());
    assert!(!idle(&state));
    send(&mut state, Message::Stop);
    pump(&mut state, BOUND, idle);

    // test_early_failure_and_stale_timer_do_not_hide_the_launcher: a game that already exited.
    let mut state = ready(dir.path(), &["--lines", "1", "--exit", "3"]);
    set(&mut state, "close_on_play", json!(true));
    send(&mut state, Message::Play);
    let gone = pid(&state);
    pump(&mut state, BOUND, idle);
    send(&mut state, Message::Game(GameMessage::HideForGame(gone)));
    assert!(state.visible);
    assert!(idle(&state));
    assert!(state.log.text().contains("The game exited (code 3)."));

    // A timer of an earlier start while another game runs.
    fake_game(
        &mut state,
        &["--lines", "1000", "--delay-ms", "50", "--exit", "0"],
    );
    send(&mut state, Message::Play);
    assert_ne!(pid(&state), gone);
    send(&mut state, Message::Game(GameMessage::HideForGame(gone)));
    assert!(state.visible);
    assert!(!hidden(&state));
    send(&mut state, Message::Stop);
    pump(&mut state, BOUND, idle);
    assert!(state.visible);
}

#[test]
fn a_hidden_launcher_exits_after_the_game() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = ready(
        dir.path(),
        &["--lines", "3", "--delay-ms", "50", "--exit", "0"],
    );

    // test_visible_launcher_stays_open_after_game_exits
    send(&mut state, Message::Play);
    assert!(!play::exit_after_game(&state));
    pump(&mut state, BOUND, idle);
    assert!(state.visible);
    assert!(!play::exit_after_game(&state));

    // test_hidden_launcher_exits_after_game_output_is_finished
    send(&mut state, Message::Play);
    let running = pid(&state);
    send(&mut state, Message::Game(GameMessage::HideForGame(running)));
    assert!(play::exit_after_game(&state));
    pump(&mut state, BOUND, idle);
    // Every line arrived before the exit.
    let text = state.log.text();
    assert!(
        text.contains("line 3\n\nThe game exited (code 0)."),
        "{text}"
    );
    assert!(!play::exit_after_game(&state));
}

#[test]
fn an_exit_hint_opens_the_log_and_unhides_the_launcher() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = ready(
        dir.path(),
        &["--lines", "1", "--delay-ms", "50", "--exit", "0"],
    );
    let line = "Runtime: cannot create 8128 MiB of guest memory (error 1450); is the page file large enough?\n";

    // test_exit_hint_switches_to_advanced_page_and_scrolls_log: the Log page here.
    send(&mut state, Message::Play);
    assert_eq!(state.page, Page::Home);
    send(
        &mut state,
        Message::Game(GameMessage::Output(vec![line.to_string()])),
    );
    send(
        &mut state,
        Message::Game(GameMessage::Exited(Exit {
            code: 21,
            hint: Some(ExitHint::GuestMemory),
            status: None,
            shutdown_complete: false,
        })),
    );
    assert_eq!(state.page, Page::Log);
    let text = state.log.text();
    assert!(
        text.contains(
            "The game exited (code 21 (runtime import/TLS error)).\nWindows could not reserve"
        ),
        "{text}"
    );
    assert!(state.visible);

    // test_exit_hint_unhides_launcher_when_hidden_for_game
    send(&mut state, Message::Play);
    let running = pid(&state);
    send(&mut state, Message::Game(GameMessage::HideForGame(running)));
    assert!(!state.visible);
    send(
        &mut state,
        Message::Game(GameMessage::Output(vec![line.to_string()])),
    );
    send(
        &mut state,
        Message::Game(GameMessage::Exited(Exit {
            code: 21,
            hint: Some(ExitHint::GuestMemory),
            status: None,
            shutdown_complete: false,
        })),
    );
    assert!(state.visible);
    assert!(!play::exit_after_game(&state));
    assert_eq!(state.page, Page::Log);

    // test_clean_exit_destroys_root_when_hidden_for_game: nothing shows the window again.
    send(&mut state, Message::Play);
    let running = pid(&state);
    send(&mut state, Message::Game(GameMessage::HideForGame(running)));
    send(
        &mut state,
        Message::Game(GameMessage::Exited(Exit {
            code: 0,
            hint: None,
            status: None,
            shutdown_complete: false,
        })),
    );
    assert!(!state.visible);
}

/// The probe as PLAY looks for it, with the system's separator.
fn probe_file() -> String {
    let file = if cfg!(windows) { "exmbo.exe" } else { "exmbo" };
    Path::new("bin").join(file).display().to_string()
}

#[test]
fn play_refuses_an_incomplete_port() {
    // The exe outside its package, or a package half extracted: PLAY names what the port folder
    // lacks instead of letting the runner fail.
    let dir = tempfile::tempdir().unwrap();
    let dump = dir.path().join("dump");
    full_dump(&dump);
    let mut state = state_in(dir.path());
    set(&mut state, "game_dir", json!(text_of(&dump)));
    // SanctuaryPort: run.sh first, then the probe it starts.
    let missing = vec!["run.sh".to_string(), probe_file()];
    assert_eq!(play::missing_port_files(&state.paths), missing);
    send(&mut state, Message::Play);
    assert!(idle(&state));
    let shown = state.modal.take().unwrap();
    assert_eq!(
        shown.text,
        format!(
            "The port folder is incomplete. Missing from {}:\n\n{}\n\nDownload the \
             package again from the releases page and extract all of it; the launcher must stay \
             inside that folder.",
            dir.path().display(),
            missing.join("\n")
        )
    );
    // A source checkout is told about its build script.
    std::fs::write(dir.path().join("build.sh"), b"").unwrap();
    send(&mut state, Message::Play);
    let shown = state.modal.take().unwrap();
    assert!(
        shown
            .text
            .ends_with("\n\nFrom a source checkout, build.sh builds them."),
        "{}",
        shown.text
    );
    // In Portuguese too (a Rust-only text).
    state.lang = "pt".into();
    send(&mut state, Message::Play);
    let shown = state.modal.take().unwrap();
    assert!(
        shown.text.starts_with("A pasta do port está incompleta."),
        "{}",
        shown.text
    );
    // With the files there is nothing missing; the other tests start the fake game instead,
    // which needs none of them.
    let probe = dir.path().join(probe_file());
    std::fs::create_dir_all(probe.parent().unwrap()).unwrap();
    std::fs::write(&probe, b"").unwrap();
    std::fs::write(dir.path().join("run.sh"), b"").unwrap();
    assert!(play::missing_port_files(&state.paths).is_empty());
}

#[test]
fn run_log_is_written() {
    // test_log_path_follows_the_saves_folder_setting
    let dir = tempfile::tempdir().unwrap();
    let mut state = ready(dir.path(), &["--lines", "5", "--exit", "3"]);
    assert_eq!(
        state.paths.run_log_path(""),
        state.paths.data_dir.join("user").join("last_run.log")
    );
    let saves = dir.path().join("saves");
    assert_eq!(
        state.paths.run_log_path(&text_of(&saves)),
        saves.join("last_run.log")
    );

    // test_play_passes_the_run_log_to_the_output_reader and
    // test_play_log_is_kept_when_the_launcher_hides_on_play
    set(&mut state, "user_dir", json!(text_of(&saves)));
    let log: PathBuf = saves.join("last_run.log");
    for close_on_play in [false, true] {
        set(&mut state, "close_on_play", json!(close_on_play));
        send(&mut state, Message::Play);
        if close_on_play {
            let running = pid(&state);
            send(&mut state, Message::Game(GameMessage::HideForGame(running)));
        }
        pump(&mut state, BOUND, idle);
        let written = fs::read_to_string(&log).unwrap().replace("\r\n", "\n");
        assert_eq!(
            written,
            format!(
                "Robot vs exMBO {}\nline 1\nline 2\nline 3\nline 4\nline 5\n",
                env!("CARGO_PKG_VERSION")
            )
        );
    }
    assert!(!dir.path().join("user").join("last_run.log").exists());
}

#[test]
fn play_offers_the_system_files_of_a_pkg_extraction() {
    let dir = tempfile::tempdir().unwrap();
    let image = dir.path().join("pkg").join("Image0");
    let sc0 = dir.path().join("pkg").join("Sc0");
    full_dump(&image);
    fs::remove_dir_all(image.join("sce_sys")).unwrap();
    fs::create_dir_all(&sc0).unwrap();
    fs::write(sc0.join("param.sfo"), game_sfo()).unwrap();
    fs::write(sc0.join("icon0.png"), b"png").unwrap();
    let mut state = state_in(dir.path());
    set(&mut state, "game_dir", json!(text_of(&image)));
    fake_game(&mut state, &["--lines", "1", "--exit", "0"]);

    send(&mut state, Message::Play);
    let asked = state.modal.clone().expect("the copy offer");
    let folder = text_of(&image);
    let ModalKind::YesNo { yes, no } = &asked.kind else {
        panic!("{asked:?}")
    };
    let Message::Game(GameMessage::AdoptAnswer(true, source, target)) = yes else {
        panic!("{yes:?}")
    };
    assert!(source.ends_with("Sc0"), "{source:?}");
    assert_eq!(target, &folder);
    assert!(
        matches!(no, Message::Game(GameMessage::AdoptAnswer(false, declined, from))
            if declined == source && from == &folder),
        "{no:?}"
    );
    assert_eq!(
        asked.text,
        format!(
            "The files in {folder} look like a PKG extraction: the system files (param.sfo, \
             icon0.png, pic1.png and the rest) are in\n\n{}\n\nCopy all of them into its sce_sys \
             folder now? Files already there are kept.",
            source.display()
        )
    );
    assert!(idle(&state));

    // No: PLAY goes on with its checks, as in Python, and the dump lacks its param.sfo.
    send(&mut state, no.clone());
    assert_eq!(
        error_text(&state),
        "The game dump is incomplete. Missing or empty files:\n\nsce_sys/param.sfo\n\nDump the \
         game again, or copy these files from a complete dump."
    );
    assert_eq!(state.page, Page::Game);
    assert!(idle(&state));
    // Nothing was copied.
    assert!(!image.join("sce_sys").exists());

    // PLAY again offers the copy again.
    send(&mut state, Message::Modal(ModalMessage::Dismiss));
    send(&mut state, Message::ShowPage(Page::Home));
    send(&mut state, Message::Play);
    assert_eq!(
        state.modal.clone().expect("the offer again").text,
        asked.text
    );

    // Yes: the copy runs in the background; PLAY waits for it.
    send(&mut state, yes.clone());
    assert!(state.modal.is_none());
    assert!(matches!(state.game, GameState::Copying));
    assert_eq!(home::status_line(&state), "Copying the system files…");
    assert!(click(&state, "PLAY").is_empty());
    send(&mut state, Message::Play);
    assert!(matches!(state.game, GameState::Copying));

    // A failed copy says why and opens the Game page.
    send(
        &mut state,
        Message::Game(GameMessage::AdoptDone(Err("disk full".to_string()))),
    );
    assert_eq!(error_text(&state), "Could not copy the files: disk full");
    assert_eq!(state.page, Page::Game);
    assert!(idle(&state));
    assert!(state.status.is_empty());

    // The copy started by Yes runs on its own thread; `param.sfo` lands last.
    let copied = image.join("sce_sys").join("param.sfo");
    let started = Instant::now();
    while fs::read(&copied).ok() != Some(game_sfo()) {
        assert!(
            started.elapsed() < BOUND,
            "the system files were not copied"
        );
        std::thread::sleep(Duration::from_millis(10));
    }
    assert_eq!(
        fs::read(image.join("sce_sys").join("icon0.png")).unwrap(),
        b"png"
    );

    // A finished copy presses PLAY again, which now starts the game.
    send(&mut state, Message::Modal(ModalMessage::Dismiss));
    send(&mut state, Message::Game(GameMessage::AdoptDone(Ok(()))));
    assert!(state.modal.is_none(), "{:?}", state.modal);
    assert!(
        matches!(state.game, GameState::Preparing { .. }),
        "{:?}",
        state.game
    );
    pump(&mut state, BOUND, idle);
    assert!(state.log.text().contains("line 1"));
}

#[test]
fn every_live_action_is_refused_while_the_game_runs() {
    let table = [
        (
            LiveAction::RestoreSaves,
            "Close the game before restoring saves.",
        ),
        (
            LiveAction::ResetTrophies,
            "Close the game before resetting the trophies.",
        ),
        (
            LiveAction::ClearShaderCache,
            "Close the game before deleting the shader cache.",
        ),
        (LiveAction::Update, "Close the game before updating."),
        (
            LiveAction::SetUpController,
            "Stop the game before setting up a controller.",
        ),
    ];
    let dir = tempfile::tempdir().unwrap();
    let mut state = ready(
        dir.path(),
        &["--lines", "1000", "--delay-ms", "50", "--exit", "0"],
    );
    assert!(state.game.is_idle() && !state.game.is_live());
    for (action, _) in table {
        assert!(!play::refuse_while_live(&mut state, action));
        assert!(state.modal.is_none(), "{:?}", state.modal);
    }
    send(&mut state, Message::Play);
    for running in [false, true] {
        if running {
            send(
                &mut state,
                Message::Game(GameMessage::Output(vec![
                    "Entering original x86-64 code\n".to_string()
                ])),
            );
        }
        assert!(state.game.is_live());
        for (action, text) in table {
            assert!(play::refuse_while_live(&mut state, action));
            let shown = state.modal.take().unwrap();
            assert_eq!(shown.text, text);
            assert!(matches!(shown.kind, ModalKind::Info), "{:?}", shown.kind);
        }
    }
    send(&mut state, Message::Stop);
    pump(&mut state, BOUND, idle);
    assert!(!state.game.is_live());
    for (action, _) in table {
        assert!(!play::refuse_while_live(&mut state, action));
        assert!(state.modal.is_none(), "{:?}", state.modal);
    }
}

#[test]
fn the_game_gets_the_launchers_whole_environment() {
    let dir = tempfile::tempdir().unwrap();
    let state = state_in(dir.path());
    let env = play::launch_environment(&state);
    for (key, _) in std::env::vars_os() {
        let key = key.to_string_lossy();
        assert!(env.contains_key(key.as_ref()), "{key} is missing");
    }
    // Plus what the settings ask for.
    assert!(env.contains_key("EXMBO_GAME_DIR"));
}

#[test]
fn a_confirmed_update_waits_for_the_game() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = ready(
        dir.path(),
        &["--lines", "1000", "--delay-ms", "50", "--exit", "0"],
    );
    let release = Release {
        id: ReleaseId {
            channel: Channel::Release,
            version: "9.9.9".into(),
            build: None,
        },
        published: "2026-10-22T00:00:00Z".into(),
        url: "https://example.invalid/Robot-vs-exMBO.zip".into(),
        page: "https://example.invalid/releases".into(),
    };
    send(
        &mut state,
        Message::Update(UpdateMessage::Checked {
            manual: false,
            result: Ok(vec![release.clone()]),
        }),
    );
    // The install question was open when the game started: its Yes must not install over it.
    send(&mut state, Message::Play);
    assert!(state.game.is_live());
    let task = app::update(
        &mut state,
        Message::Update(UpdateMessage::Confirmed(release.clone())),
    );
    assert_eq!(task.units(), 0);
    assert_eq!(state.updater.releases(), [release].as_slice());
    assert!(state.updater.downloading().is_none());
    let shown = state.modal.take().expect("a dialog");
    assert_eq!(shown.text, "Close the game before updating.");
    send(&mut state, Message::Stop);
    pump(&mut state, BOUND, idle);
}

#[test]
fn declining_the_game_offer_offers_the_update_files_next() {
    // Python `offer_system_files` goes on to the update folder after a No.
    let dir = tempfile::tempdir().unwrap();
    let image = dir.path().join("pkg").join("Image0");
    full_dump(&image);
    fs::remove_dir_all(image.join("sce_sys")).unwrap();
    fs::create_dir_all(dir.path().join("pkg").join("Sc0")).unwrap();
    fs::write(
        dir.path().join("pkg").join("Sc0").join("param.sfo"),
        game_sfo(),
    )
    .unwrap();
    let update = dir.path().join("upd").join("Image0");
    fs::create_dir_all(&update).unwrap();
    fs::write(update.join("eboot.bin"), b"elf").unwrap();
    let update_sc0 = dir.path().join("upd").join("Sc0");
    fs::create_dir_all(&update_sc0).unwrap();
    fs::write(update_sc0.join("param.sfo"), game_sfo()).unwrap();
    let mut state = state_in(dir.path());
    set(&mut state, "game_dir", json!(text_of(&image)));
    set(&mut state, "update_dir", json!(text_of(&update)));
    fake_game(&mut state, &["--lines", "1", "--exit", "0"]);

    send(&mut state, Message::Play);
    let game_offer = state.modal.clone().expect("the game folder's offer");
    let ModalKind::YesNo { no, .. } = &game_offer.kind else {
        panic!("{game_offer:?}")
    };
    assert!(game_offer
        .text
        .starts_with(&format!("The files in {} ", text_of(&image))));
    send(&mut state, no.clone());

    let update_offer = state.modal.clone().expect("the update folder's offer");
    let ModalKind::YesNo { yes, no } = &update_offer.kind else {
        panic!("{update_offer:?}")
    };
    assert!(
        update_offer
            .text
            .starts_with(&format!("The files in {} ", text_of(&update))),
        "{}",
        update_offer.text
    );
    let Message::Game(GameMessage::AdoptAnswer(true, source, target)) = yes else {
        panic!("{yes:?}")
    };
    assert_eq!(source, &update_sc0);
    assert_eq!(target, &text_of(&update));
    assert!(idle(&state));

    // No again: the checks name what the game folder lacks.
    send(&mut state, no.clone());
    assert!(
        error_text(&state).starts_with(
            "The game dump is incomplete. Missing or empty files:\n\nsce_sys/param.sfo\n\n"
        ),
        "{}",
        error_text(&state)
    );
    assert_eq!(state.page, Page::Game);
    assert!(idle(&state));
}

#[test]
fn a_restart_keeps_the_running_game() {
    // run.py's in-game restart: the probe says it restarts, then the new one enters the game again.
    let dir = tempfile::tempdir().unwrap();
    let mut state = ready(
        dir.path(),
        &["--lines", "1000", "--delay-ms", "50", "--exit", "0"],
    );
    send(&mut state, Message::Play);
    let running = pid(&state);
    send(&mut state, Message::Game(GameMessage::HideForGame(running)));
    let line = |text: &str| Message::Game(GameMessage::Output(vec![text.to_string()]));
    send(&mut state, line("Entering original x86-64 code\n"));
    send(&mut state, line("Runtime: restarting through run.py\n"));
    assert_eq!(state.status, "Restarting with the new settings…");
    send(&mut state, line("Entering original x86-64 code\n"));
    assert!(
        matches!(state.game, GameState::Running { hidden: true, .. }),
        "{:?}",
        state.game
    );
    assert_eq!(pid(&state), running);
    assert_eq!(state.status, "The game is running.");
    assert!(state.game.is_live());
    assert!(play::exit_after_game(&state));
    // PLAY stays RUNNING, STOP stays.
    assert!(click(&state, "RUNNING").is_empty());
    assert!(click(&state, "STOP")
        .iter()
        .any(|message| matches!(message, Message::Stop)));
    // Both lines in one batch too.
    send(
        &mut state,
        Message::Game(GameMessage::Output(vec![
            "Runtime: restarting through run.py\n".to_string(),
            "Entering original x86-64 code\n".to_string(),
        ])),
    );
    assert_eq!(pid(&state), running);

    // The game's own output and its exit still arrive.
    send(&mut state, Message::Stop);
    pump(&mut state, BOUND, idle);
    let text = state.log.text();
    assert!(text.contains("line 1"), "{text}");
    assert!(text.contains("\n\nThe game exited (code "), "{text}");
}

#[test]
fn a_tick_drains_at_most_500_events() {
    // Python's drain_output takes at most 500 items per pass; the rest waits for the next one.
    let dir = tempfile::tempdir().unwrap();
    let mut state = ready(dir.path(), &["--lines", "1200", "--exit", "0"]);
    send(&mut state, Message::Play);
    let log = state.paths.run_log_path("");
    let started = Instant::now();
    while !fs::read_to_string(&log)
        .unwrap_or_default()
        .contains("line 1200")
    {
        assert!(
            started.elapsed() < BOUND,
            "the fake game did not print in time"
        );
        std::thread::sleep(Duration::from_millis(10));
    }
    let first = play::drain_events(&state);
    assert_eq!(first.len(), 1, "one Output, and no Exited yet");
    let GameMessage::Output(lines) = &first[0] else {
        panic!("not an Output")
    };
    assert_eq!(lines.len(), 500);
    assert_eq!(lines[0].trim_end(), "line 1");
    for message in first {
        send(&mut state, Message::Game(message));
    }
    assert!(!idle(&state));
    pump(&mut state, BOUND, idle);
    let shown: Vec<&str> = state.log.lines().collect();
    assert!(shown.contains(&"line 1200"));
    assert_eq!(
        shown.iter().filter(|l| l.starts_with("line ")).count(),
        1200
    );
}

#[test]
fn install_while_the_game_runs_says_close_it() {
    let dir = tempfile::tempdir().unwrap();
    let (fake, calls) = FakeReleases::new();
    let mut state = ready_over(
        state_over(dir.path(), fake.host()),
        dir.path(),
        &["--lines", "1000", "--delay-ms", "50", "--exit", "0"],
    );
    send(&mut state, Message::Play);
    assert!(state.game.is_live());
    let newer = Release {
        id: ReleaseId {
            channel: Channel::Release,
            version: "9.9.9".into(),
            build: None,
        },
        published: "2026-10-22T00:00:00Z".into(),
        url: "https://example.invalid/Robot-vs-exMBO.zip".into(),
        page: "https://example.invalid/releases".into(),
    };
    let task = app::update(&mut state, Message::Update(UpdateMessage::Install(newer)));
    assert_eq!(task.units(), 0);
    let shown = state.modal.take().expect("a dialog");
    assert!(matches!(shown.kind, ModalKind::Info), "{shown:?}");
    assert_eq!(shown.text, "Close the game before updating.");
    // Nothing reached the host.
    assert!(calls.try_recv().is_err());
    send(&mut state, Message::Stop);
    pump(&mut state, BOUND, idle);
}

#[test]
fn a_failed_listing_shows_the_error_and_play_still_works() {
    let dir = tempfile::tempdir().unwrap();
    let (fake, calls) = FakeReleases::new();
    let host = fake.list(Err("offline".into())).host();
    let mut state = ready_over(
        state_over(dir.path(), host),
        dir.path(),
        &["--lines", "1", "--exit", "0"],
    );
    let task = app::update(
        &mut state,
        Message::Update(UpdateMessage::Check { manual: false }),
    );
    assert_eq!(next_call(&calls), Call::List);
    for message in common::run_task(task) {
        send(&mut state, message);
    }
    assert_eq!(state.updater.listing(), Listing::Failed);
    assert_eq!(state.updater.error(), Some("offline"));
    assert!(state.modal.is_none());
    state.version_menu.open = true;
    assert!(shows(&state, "Could not fetch the versions"));

    // The failure does not touch PLAY.
    send(&mut state, Message::Play);
    assert!(state.game.is_live());
    pump(&mut state, BOUND, idle);
}

/// A launcher with the effects on and the window visible, the fake game started (live, still Preparing).
fn running_with_effects(dir: &Path, args: &[&str]) -> State {
    let mut state = ready(dir, args);
    set(&mut state, "launcher_effects", json!(true));
    state.visible = true;
    send(&mut state, Message::Play);
    assert!(state.game.is_live());
    state
}

#[test]
fn the_fire_clock_slows_while_the_game_runs() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = ready(dir.path(), &[]);
    set(&mut state, "launcher_effects", json!(true));
    state.visible = true;
    assert_eq!(app::clock(&state), app::Clock::Fast);
    let mut state = running_with_effects(
        dir.path(),
        &["--lines", "1000", "--delay-ms", "50", "--exit", "0"],
    );
    assert!(state.game.is_live());
    assert_eq!(app::clock(&state), app::Clock::Idle);
    send(&mut state, Message::Stop);
    pump(&mut state, Duration::from_secs(5), idle);
}

#[test]
fn the_fire_does_not_advance_while_the_game_runs() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = running_with_effects(
        dir.path(),
        &["--lines", "1000", "--delay-ms", "50", "--exit", "0"],
    );
    let intensity = state.fire.intensity();
    let particles = state.fire.particle_count();
    let mut at = Instant::now();
    for _ in 0..10 {
        at += Duration::from_millis(33);
        send(&mut state, Message::Tick(at));
    }
    assert_eq!(state.fire.intensity(), intensity);
    assert_eq!(state.fire.particle_count(), particles);
    send(&mut state, Message::Stop);
    pump(&mut state, Duration::from_secs(5), idle);
}

#[test]
fn the_fire_layer_leaves_the_view_while_the_game_runs() {
    // The slow clock still redraws the window while the game is live: without the layer, no fire
    // is drawn on the game's GPU.
    let dir = tempfile::tempdir().unwrap();
    let mut state = running_with_effects(
        dir.path(),
        &["--lines", "1000", "--delay-ms", "50", "--exit", "0"],
    );
    let id = fire::layer_id();
    assert_eq!(common::count_ids(app::view(&state), &id), 0);
    send(&mut state, Message::Stop);
    pump(&mut state, Duration::from_secs(5), idle);
    assert_eq!(common::count_ids(app::view(&state), &id), 1);
}

#[test]
fn the_fire_clock_comes_back_after_the_game_exits() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = running_with_effects(
        dir.path(),
        &["--lines", "1000", "--delay-ms", "50", "--exit", "0"],
    );
    send(&mut state, Message::Stop);
    pump(&mut state, Duration::from_secs(5), idle);
    assert_eq!(app::clock(&state), app::Clock::Fast);
    // The fire runs again: ticks spawn particles.
    let mut at = Instant::now();
    for _ in 0..10 {
        at += Duration::from_millis(33);
        send(&mut state, Message::Tick(at));
    }
    assert!(state.fire.particle_count() > 0);
}

#[test]
fn play_runs_the_ports_run_sh() {
    // SanctuaryPort: PLAY starts the port's run.sh (game profiles, runtime switches); a port
    // folder without it falls back to the built-in runner.
    let dir = tempfile::tempdir().unwrap();
    let run_sh = dir.path().join("run.sh");
    std::fs::write(&run_sh, b"#!/usr/bin/env bash\n").unwrap();
    let state = state_in(dir.path());
    assert_eq!(
        state.launch_command,
        Some(vec![
            "bash".to_string(),
            run_sh.to_string_lossy().into_owned()
        ])
    );
    let bare = tempfile::tempdir().unwrap();
    assert_eq!(state_in(bare.path()).launch_command, None);
}

#[test]
fn a_start_that_ends_in_an_error_keeps_its_log_and_offers_a_report() {
    let dir = tempfile::tempdir().unwrap();
    // An error exit: last_crash.log beside last_run.log, and the report question.
    let mut state = ready(dir.path(), &["--lines", "3", "--exit", "5"]);
    send(&mut state, Message::Play);
    pump(&mut state, BOUND, idle);
    let user = state.paths.user_dir(&state.store.text("user_dir"));
    let kept = user.join("last_crash.log");
    assert!(kept.is_file(), "{kept:?}");
    assert_eq!(
        std::fs::read_to_string(&kept).unwrap(),
        std::fs::read_to_string(user.join("last_run.log")).unwrap()
    );
    assert_eq!(state.crash_code, Some(5));
    let modal = state.modal.take().expect("the report question");
    assert!(modal.text.contains("code 5"), "{}", modal.text);
    if exmbo_launcher::core::update::RELEASES_PAGE.is_empty() {
        assert!(
            modal.text.contains("Copy it into a bug report"),
            "{}",
            modal.text
        );
    }
    assert!(matches!(
        modal.kind,
        ModalKind::YesNo {
            yes: Message::ReportCrash,
            ..
        }
    ));

    // STOP is not a crash: no question, the kept log stays the earlier one.
    std::fs::remove_file(&kept).unwrap();
    fake_game(
        &mut state,
        &["--lines", "1000", "--delay-ms", "50", "--exit", "0"],
    );
    send(&mut state, Message::Play);
    pump(&mut state, BOUND, |state| !state.log.is_empty());
    send(&mut state, Message::Stop);
    pump(&mut state, BOUND, idle);
    assert!(state.modal.is_none());
    assert!(!kept.exists());

    // A clean exit: nothing either.
    fake_game(&mut state, &["--lines", "1", "--exit", "0"]);
    send(&mut state, Message::Play);
    pump(&mut state, BOUND, idle);
    assert!(state.modal.is_none());
    assert!(!kept.exists());
}

#[test]
fn a_windows_crash_code_is_shown_in_hex() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = ready(
        dir.path(),
        &["--lines", "1", "--delay-ms", "50", "--exit", "1"],
    );
    send(&mut state, Message::Play);
    send(
        &mut state,
        Message::Game(GameMessage::Output(vec![
            "exit code 0xC0000005 (access violation)\n".to_string(),
        ])),
    );
    send(
        &mut state,
        Message::Game(GameMessage::Exited(Exit {
            code: 1,
            hint: None,
            status: Some(RealExitCode {
                code: 0xC0000005,
                name: Some("access violation".to_string()),
            }),
            shutdown_complete: false,
        })),
    );
    pump(&mut state, BOUND, idle);
    // The real code is in the log and in the crash question, not just "code 1".
    let text = state.log.text();
    assert!(
        text.contains("The game exited (code 0xC0000005 (access violation))."),
        "{text}"
    );
    let modal = state.modal.take().expect("the report question");
    assert!(modal.text.contains("0xC0000005 (access violation)"), "{}", modal.text);
}

#[test]
fn a_lost_device_is_explained_and_still_keeps_the_log() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = ready(
        dir.path(),
        &["--lines", "1", "--delay-ms", "50", "--exit", "0"],
    );
    // What vk_device_lost.cpp prints, and the exit code it stops with.
    let line = "GPU: device lost in vkQueueSubmit: the driver returned VK_ERROR_DEVICE_LOST\n";
    send(&mut state, Message::Play);
    // The game's output is written on the reader thread; wait until its line is in the run log,
    // because the exit below copies that file (without this, the copy raced the writer on a busy
    // box: last_crash.log held only the header).
    let run_log = state
        .paths
        .user_dir(&state.store.text("user_dir"))
        .join("last_run.log");
    let deadline = Instant::now() + BOUND;
    while Instant::now() < deadline {
        if fs::read_to_string(&run_log).is_ok_and(|text| text.contains("line 1")) {
            break;
        }
        std::thread::sleep(Duration::from_millis(10));
    }
    assert!(
        fs::read_to_string(&run_log)
            .is_ok_and(|text| text.contains("line 1")),
        "the fake game's line never reached the run log; the log copy below would race it"
    );
    send(
        &mut state,
        Message::Game(GameMessage::Output(vec![line.to_string()])),
    );
    send(
        &mut state,
        Message::Game(GameMessage::Exited(Exit {
            code: 24,
            hint: Some(ExitHint::GpuDeviceLost),
            status: None,
            shutdown_complete: false,
        })),
    );
    // Explained, so no crash question, and the log page carries the advice…
    assert!(state.modal.is_none());
    assert_eq!(state.page, Page::Log);
    assert!(state
        .log
        .text()
        .contains("The graphics driver reset the graphics card"));
    // …and the log is still kept for the bug bundle (the report names the pass).
    let user = state.paths.user_dir(&state.store.text("user_dir"));
    let kept = user.join("last_crash.log");
    assert!(kept.is_file(), "{kept:?}");
    assert_eq!(
        fs::read_to_string(&kept).unwrap(),
        fs::read_to_string(user.join("last_run.log")).unwrap()
    );
}

#[cfg(unix)]
#[test]
fn a_shutdown_signal_forced_after_the_grace_period_stops_the_server() {
    use exmbo_launcher::core::shutdown;
    use std::os::unix::fs::PermissionsExt;
    let dir = tempfile::tempdir().unwrap();
    let mut state = ready(dir.path(), &["--lines", "0", "--exit", "0"]);
    state.window = Some(iced::window::Id::unique());
    state.setup = None; // not mid-setup: the close path only has the settings save to weigh
    // A server this run starts, as Host does; its pid file is the proof it stopped.
    let binary = dir.path().join("out/gpu/gvnet-server");
    fs::create_dir_all(binary.parent().unwrap()).unwrap();
    fs::write(&binary, "#!/bin/sh\nexec sleep 30\n").unwrap();
    fs::set_permissions(&binary, fs::Permissions::from_mode(0o700)).unwrap();
    state.server.process.start(&state.store, &state.paths).unwrap();
    assert!(state.server.process.is_running());
    let pid_file = dir.path().join("out/gvnet-server.pid");
    assert!(pid_file.is_file(), "the started server wrote no pid file");
    // The close path refuses when the settings cannot be written; then a signal must still end it.
    // A changed setting makes the save run for real.
    send(&mut state, Message::Set("player_name".to_string(), json!("Tester")));
    let ini = state.paths.ini_path();
    let _ = fs::remove_file(&ini);
    fs::create_dir(&ini).unwrap(); // writing exmbo.ini now fails (is a directory)
    shutdown::clear();
    shutdown::set_request_age(1);
    send(&mut state, Message::ShutdownRequested);
    assert!(
        state.server.process.is_running(),
        "the first request must go through the close path, which refused to save"
    );
    shutdown::set_request_age(3);
    send(&mut state, Message::ShutdownRequested);
    assert!(
        !state.server.process.is_running(),
        "the forced exit left this run's server running"
    );
    assert!(!pid_file.exists(), "the forced exit left the pid file");
    shutdown::clear();
    fs::remove_dir(&ini).unwrap();
}

#[test]
fn preparation_progress_events_drive_the_status_and_the_bar() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = ready(dir.path(), &["--lines", "0", "--exit", "0"]);
    send(&mut state, Message::Play);
    assert!(matches!(state.game, GameState::Preparing { .. }));
    let line = |text: &str| Message::Game(GameMessage::Output(vec![text.to_string()]));
    send(
        &mut state,
        line("{\"type\":\"progress\",\"step\":3,\"steps\":6,\"name\":\"Linking game modules\",\"pct\":50}\n"),
    );
    let progress = state.preparing.clone().unwrap();
    assert_eq!((progress.step, progress.steps, progress.pct), (3, 6, 50));
    assert!(progress.overall > 0 && progress.overall < 100);
    assert_eq!(state.status, format!("Preparing… {}%", progress.overall));
    assert_eq!(home::status_line(&state), state.status);
    assert!(home::preparing_progress(&state).is_some());
    // The progress JSON is not copied into the Log page.
    assert!(!state.log.lines().any(|line| line.contains("\"progress\"")));

    // A malformed event is ignored, keeping the last good progress.
    send(
        &mut state,
        line("{\"type\":\"progress\",\"step\":99,\"pct\":999}\n"),
    );
    assert_eq!(
        state.preparing.as_ref().map(|p| p.step),
        Some(3),
        "a malformed event changes nothing"
    );

    // Running clears the bar and returns to the ordinary running status.
    send(&mut state, line("Entering original x86-64 code\n"));
    assert!(state.preparing.is_none());
    assert_eq!(state.status, "The game is running.");
}
