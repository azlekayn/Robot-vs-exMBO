//! PLAY, STOP and the running game.
//!
//! The game's output reaches the window through the receiver of its `GameHandle`, which lives in
//! the state. The app clock (`Message::Tick`, every 33 or 100 ms, kept running while a game is
//! live) calls [`drain_events`] and applies what it returns, so the lines arrive in batches well
//! under 250 ms apart without a subscription over the receiver (which cannot be shared).

use iced::time::Instant;
use std::fmt;
use std::path::{Path, PathBuf};
use std::sync::mpsc::TryRecvError;
use std::time::Duration;

use iced::{window, Task};
use indexmap::IndexMap;

use crate::core::build_info::BuildInfo;
use crate::core::env::{environment_of, game_environment_with_auto_join_code};
use crate::core::game::{adopt_system_files, system_files_beside, FileState, GameFolder};
use crate::core::i18n::{tr, tr_fmt};
use crate::core::installation::{Installation, SEPARATE_FOLDERS};
use crate::core::invite::valid_host_port;
use crate::core::launch::{spawn_game, Exit, GameEvent, GameHandle, Group, Launch, LaunchError};
use crate::core::log::{line_status, LineStatus, RunLog};
use crate::core::paths::Paths;
use crate::core::server::DiscoveredHost;
use crate::ui::app::{refresh_installation, show_page, Message, State};
use crate::ui::follow::{follow, Cause};
use crate::ui::pages::{log, mapper, Page};
use crate::ui::persist;
use crate::ui::tasks::{blocking, blocking_or};
use crate::ui::widgets::Modal;

/// Why a copy or a download ended when its thread stopped without an answer.
pub const WORKER_LOST: &str = "the work stopped unexpectedly";
/// How long after the start `close_on_play` hides the window.
pub const HIDE_DELAY: Duration = Duration::from_secs(5);
/// The most game events one clock tick takes, as Python's `drain_output`; the rest waits.
pub const DRAIN_LIMIT: usize = 500;
/// How long an explicit PLAY waits for the configured endpoint's first probe before asking about
/// an unreachable server. The probe itself is bounded (400 ms TCP + 800 ms status + 300 ms UDP).
const PROBE_WAIT: Duration = Duration::from_millis(2500);

/// The game process as the launcher sees it.
#[derive(Default)]
pub enum GameState {
    #[default]
    Idle,
    /// The system files of a PKG extraction are being copied; PLAY waits.
    Copying,
    /// Started; `run.py` prepares the game.
    Preparing {
        handle: GameHandle,
        /// Whether `close_on_play` hid the window.
        hidden: bool,
    },
    /// The game said it entered its own code.
    Running { handle: GameHandle, hidden: bool },
}

impl fmt::Debug for GameState {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        let started = |f: &mut fmt::Formatter<'_>, name, handle: &GameHandle, hidden| {
            f.debug_struct(name)
                .field("pid", &handle.pid)
                .field("hidden", hidden)
                .finish()
        };
        match self {
            GameState::Idle => f.write_str("Idle"),
            GameState::Copying => f.write_str("Copying"),
            GameState::Preparing { handle, hidden } => started(f, "Preparing", handle, hidden),
            GameState::Running { handle, hidden } => started(f, "Running", handle, hidden),
        }
    }
}

/// Game process events.
#[derive(Debug, Clone)]
pub enum GameMessage {
    /// Output pieces, normally whole lines with their `\n`.
    Output(Vec<String>),
    /// The game ended: its code and the advice its output asked for.
    Exited(Exit),
    /// The `close_on_play` timer of the game with this pid.
    HideForGame(u32),
    /// The answer to the copy offer: yes or no, the Sc0 folder, the game (or update) folder.
    AdoptAnswer(bool, PathBuf, String),
    /// The copy of the system files finished, or why it failed.
    AdoptDone(Result<(), String>),
}

/// The handle of a started game whose exit has not been applied yet.
fn live(game: &GameState) -> Option<&GameHandle> {
    match game {
        GameState::Preparing { handle, .. } | GameState::Running { handle, .. } => Some(handle),
        GameState::Idle | GameState::Copying => None,
    }
}

impl GameState {
    /// Whether a game runs (preparing or running): the clock keeps draining its output while
    /// this holds. Copying system files does not count, as Python checks `self.process`.
    pub fn is_live(&self) -> bool {
        live(self).is_some()
    }

    /// Whether nothing is going on.
    pub fn is_idle(&self) -> bool {
        matches!(self, GameState::Idle)
    }

    /// Whether the system files of a PKG extraction are being copied.
    pub fn is_copying(&self) -> bool {
        matches!(self, GameState::Copying)
    }
}

/// What the player asked for that cannot happen while the game is live.
#[derive(Debug, Clone, Copy)]
pub enum LiveAction {
    RestoreSaves,
    ResetTrophies,
    ClearShaderCache,
    Update,
    SetUpController,
}

/// With the game live, opens the Info "Close the game before ..." (the mapper's, as the Python's,
/// says "Stop the game before ...") and returns true so the caller stops.
pub fn refuse_while_live(state: &mut State, action: LiveAction) -> bool {
    if !state.game.is_live() {
        return false;
    }
    let english = match action {
        LiveAction::RestoreSaves => "Close the game before restoring saves.",
        LiveAction::ResetTrophies => "Close the game before resetting the trophies.",
        LiveAction::ClearShaderCache => "Close the game before deleting the shader cache.",
        LiveAction::Update => "Close the game before updating.",
        LiveAction::SetUpController => "Stop the game before setting up a controller.",
    };
    state.modal = Some(Modal::info(tr(&state.lang, english)));
    true
}

/// Whether the launcher closes once the running game exits: `close_on_play` hid its window.
pub fn exit_after_game(state: &State) -> bool {
    match &state.game {
        GameState::Preparing { hidden, .. } | GameState::Running { hidden, .. } => *hidden,
        GameState::Idle | GameState::Copying => false,
    }
}

/// The entries of `missing_game_files` as shown to the player (Python `describe_missing`).
pub fn describe_missing(lang: &str, missing: &[(String, FileState)]) -> Vec<String> {
    missing
        .iter()
        .map(|(name, state)| {
            let label = match state {
                FileState::Empty => "{} (empty)",
                FileState::Unreadable => "{} (unreadable)",
                FileState::Invalid => "{} (not a param.sfo)",
                FileState::Folder => "{} (a folder, not a file)",
                FileState::Missing | FileState::Ok => return name.clone(),
            };
            tr_fmt(lang, label, &[name])
        })
        .collect()
}

/// The error dialog over the Game page, where the folders are chosen.
fn refuse(state: &mut State, text: String) -> Task<Message> {
    state.modal = Some(Modal::error(text));
    show_page(state, Page::Game)
}

/// The first folder (the game, then an update with an `eboot.bin`) whose system files sit in an
/// Sc0 folder beside it, with that folder (Python `offer_system_files`). The folders up to
/// `declined`, whose offer was just answered No, are passed over, as Python's loop goes on.
fn system_files_offer(
    installation: &Installation,
    update_dir: &str,
    declined: Option<&str>,
) -> Option<(String, PathBuf)> {
    let game = installation.game_folder();
    let mut folders = vec![(game.display().to_string(), false)];
    if !update_dir.is_empty()
        && !installation.verdict().same_folder
        && Path::new(update_dir).join("eboot.bin").is_file()
    {
        folders.push((update_dir.to_string(), true));
    }
    let after = declined
        .and_then(|declined| folders.iter().position(|(folder, _)| folder == declined))
        .map_or(0, |at| at + 1);
    folders
        .into_iter()
        .skip(after)
        .find_map(|(folder, is_update)| {
            // The update's candidate must be the base game's title.
            let reference = is_update.then(|| GameFolder::read(game));
            let base = is_update.then_some(game);
            system_files_beside(&folder, reference.as_ref(), base).map(|source| (folder, source))
        })
}

/// PLAY (Python `play`): saves the settings, reads the folders again, checks them in the 2.6.0
/// order and starts the game. Nothing happens while a game runs or system files are copied.
pub fn play(state: &mut State) -> Task<Message> {
    play_with(state, false, true)
}

/// PLAY after the player accepted the warning that a remote server did not answer.
pub fn play_anyway(state: &mut State) -> Task<Message> {
    // The question is answered; the start may open another dialog.
    state.modal = None;
    play_with(state, true, true)
}

/// `fresh` is the start of an explicit PLAY (one bounded LAN query allowed if the list is empty);
/// a resumed PLAY after that query has no second query.
fn play_with(state: &mut State, ignore_remote: bool, fresh: bool) -> Task<Message> {
    if state.restoring_saves {
        state.modal = Some(Modal::info(tr(
            &state.lang,
            "Wait for the save restore to finish before starting the game.",
        )));
        return Task::none();
    }
    if !matches!(state.game, GameState::Idle) {
        return Task::none();
    }
    // A pending PLAY owns its continuation. A second explicit press (double-click, retry while
    // the status was unclear) must not persist, rescan, select another host or start again; the
    // app clock resumes the first one. Resumed calls pass `fresh == false` and are let through.
    if fresh
        && (state.server.play_wait.is_some()
            || state.server.discovery_wait.is_some()
            || state.server.probe_wait.is_some())
    {
        return Task::none();
    }
    if !persist::collect_or_report(state) {
        return Task::none();
    }
    refresh_installation(state);
    if !state.installation.has_game() {
        let text = tr(&state.lang, "Choose the game folder with eboot.bin.");
        return refuse(state, text);
    }
    // A Join target discovered on the LAN is resolved before the reachability probe: the fresh
    // discovery reply is better evidence than a probe to an address the player did not type.
    let mut discovered_join = false;
    if state.store.text("online_mode") == "join" {
        match join_play(state, fresh) {
            JoinPlay::Continue => state.server.auto_join = None,
            JoinPlay::Wait => return Task::none(),
            JoinPlay::Use(host) => {
                state.server.discovery_wait = None;
                state.server.probe_wait = None;
                state.server.auto_join = Some(host.clone());
                state.server.auto_choice = Some(host.server());
                // An empty Join address stays empty: discovery fills it for this run through
                // `auto_join`, and PLAY never turns it into a saved explicit target.
                let typed = state.store.text("online_server");
                if !typed.trim().is_empty() && same_endpoint(&typed, &host.server()) {
                    state.store.set("online_server", host.server().into());
                }
                state.status = tr_fmt(
                    &state.lang,
                    "Using LAN server {} ({}).",
                    &[&host.name, &host.server()],
                );
                // A Home selection that has moved or stopped answering is not silently
                // trusted: warn_remote probes the typed endpoint and asks once.
                discovered_join = state
                    .server
                    .discovered_hosts()
                    .iter()
                    .any(|live| !live.stale && live.server() == host.server());
            }
            JoinPlay::Choose(hosts) => {
                state.server.discovery_wait = None;
                state.server.probe_wait = None;
                state.server.auto_join = None;
                state.modal = Some(choose_lan_server(state, &hosts));
                return Task::none();
            }
        }
    }
    if !discovered_join && !ignore_remote && warn_remote(state) {
        return Task::none();
    }
    // Discovery auto-join belongs to Join with an empty address (`join_play`). Every other mode
    // starts with no remembered LAN host.
    if state.store.text("online_mode") != "join" {
        state.server.auto_join = None;
    }
    match ensure_server(state) {
        ServerNeed::Ready => {}
        ServerNeed::Starting => {
            state.server.play_wait = Some(Instant::now());
            state.status = tr(&state.lang, "Starting the server…");
            state.server.probe.refresh();
            return Task::none();
        }
        ServerNeed::Block(text) => return refuse(state, text),
    }
    checks(state, None)
}

/// What Join mode uses from discovery: the remembered Home selection, a typed address that
/// matches a discovered host, or one/several hosts when the Join address is empty.
enum JoinPlay {
    Continue,
    Wait,
    Use(DiscoveredHost),
    Choose(Vec<DiscoveredHost>),
}

fn typed_join_endpoint(value: &str) -> Option<String> {
    let value = value.trim();
    if value.is_empty() {
        return None;
    }
    valid_host_port(value).or_else(|| valid_host_port(&format!("{value}:31333")))
}

/// Whether two endpoints name the same host and port, with IPv6 literals normalised.
fn same_endpoint(a: &str, b: &str) -> bool {
    match (
        crate::core::server::endpoint_key(a),
        crate::core::server::endpoint_key(b),
    ) {
        (Some(a), Some(b)) => a == b,
        _ => false,
    }
}

/// The discovered host PLAY/Home would use without asking. A chosen host wins, an explicit
/// address and a typed code deliberately win; otherwise the only eligible LAN host is previewed.
fn discovered_target(state: &State) -> Option<DiscoveredHost> {
    if state.pending_invite.is_some() || !state.store.text("room_code").trim().is_empty() {
        return None;
    }
    if let Some(choice) = state.server.join_choice.clone() {
        return Some(choice);
    }
    // Discovery only supplies a target when the Join address is empty. An explicit address is
    // the player's choice and is never replaced, even by a host with the same endpoint.
    if typed_join_endpoint(&state.store.text("online_server")).is_some() {
        return None;
    }
    let hosts = state.server.discovered_hosts();
    // One host is used silently, but only when it needs no password. Several hosts always ask:
    // a password host is still a server the player may pick explicitly in the chooser.
    let live: Vec<DiscoveredHost> = hosts.into_iter().filter(|host| !host.stale).collect();
    match live.as_slice() {
        [only] if !only.password => Some(only.clone()),
        _ => None,
    }
}

pub(crate) fn join_discovered_target(state: &State) -> Option<DiscoveredHost> {
    discovered_target(state)
}

fn join_play(state: &mut State, fresh: bool) -> JoinPlay {
    // Install the typed endpoint's probe before reading its state; a change clears the old
    // endpoint's snapshot and pending wait.
    state.server.sync_at(&state.store, state.now);
    if state.pending_invite.is_some() || !state.store.text("room_code").trim().is_empty() {
        return JoinPlay::Continue;
    }
    if let Some(host) = join_discovered_target(state) {
        return JoinPlay::Use(host);
    }
    let live: Vec<DiscoveredHost> = state
        .server
        .discovered_hosts()
        .into_iter()
        .filter(|host| !host.stale)
        .collect();
    if typed_join_endpoint(&state.store.text("online_server")).is_some() {
        // The typed address (and its probe/warning) decides. Discovery never redirects it.
        return JoinPlay::Continue;
    }
    if !state.store.flag("server_auto_discovery") {
        // Automatic discovery is off: PLAY does not start a session of its own. A host the
        // player found with "Find hosts" is still usable through `join_choice`.
        return JoinPlay::Continue;
    }
    if !live.is_empty() {
        return JoinPlay::Choose(live);
    }
    if fresh {
        state.server.begin_play_scan(state.now);
        state.status = tr(&state.lang, "Looking for LAN servers…");
        return JoinPlay::Wait;
    }
    JoinPlay::Continue
}

fn choose_lan_server(state: &State, hosts: &[DiscoveredHost]) -> Modal {
    let lang = state.lang.as_str();
    // A LAN with dozens of cabinets must not produce a dialog taller than the window; the
    // Network page still lists them all and keeps its own Join button.
    const SHOWN: usize = 8;
    let choices = hosts
        .iter()
        .take(SHOWN)
        .map(|host| {
            let mut label = format!("{} ({})", host.name, host.server());
            if host.password {
                label.push_str(" · ");
                label.push_str(&tr(lang, "password-protected"));
            }
            (
                label,
                Message::Server(crate::ui::pages::server::ServerMessage::PlayWithDiscovered(
                    host.server(),
                )),
            )
        })
        .collect();
    let mut question = tr(
        lang,
        "Several LAN servers answered. Which one should PLAY use?",
    );
    if hosts.len() > SHOWN {
        question.push(' ');
        question.push_str(&tr(lang, "More hosts are on the Network page."));
    }
    Modal::choose(question, choices)
}

/// The app clock continues a PLAY that is waiting for the supervised server. It returns a task
/// when the wait finished and PLAY can go on, and never sleeps or probes on this thread.
pub fn tick(state: &mut State) -> Option<Task<Message>> {
    if state.server.probe_wait.is_some() {
        let snapshot = state.server.probe.snapshot();
        let expired = state
            .server
            .probe_wait
            .is_some_and(|started| started.elapsed() >= PROBE_WAIT);
        if snapshot.ready || !snapshot.checks.is_empty() || expired {
            // Resume the same explicit PLAY; warn_remote clears the wait and either continues
            // or asks once with the current endpoint's result.
            return Some(play_with(state, false, false));
        }
        return None;
    }
    if state.server.discovery_wait.is_some() {
        if state.server.should_wait_for_discovery(state.now) {
            return None;
        }
        state.server.discovery_wait = None;
        return Some(play_with(state, false, false));
    }
    let started = state.server.play_wait?;
    let snapshot = state.server.probe.snapshot();
    if snapshot.ready {
        state.server.play_wait = None;
        // This is the same PLAY resuming after the server it started became ready, not a new
        // user PLAY: no second LAN scan, and the explicit decision is not reset.
        return Some(play_with(state, false, false));
    }
    if started.elapsed() >= Duration::from_secs(5) {
        state.server.play_wait = None;
        let log = crate::core::server::read_log_tail(&state.server.process.log_path, 12);
        let mut text = tr(&state.lang, "The server did not become ready in 5 seconds.");
        if !log.trim().is_empty() {
            text.push_str("\n\n");
            text.push_str(&log);
        }
        return Some(refuse(state, text));
    }
    None
}

/// Asks before starting when a remote server does not answer; `false` when there is nothing to
/// warn about (off, local/host, or the probe is ready).
fn warn_remote(state: &mut State) -> bool {
    let mode = state.store.text("online_mode");
    if !matches!(mode.as_str(), "join" | "code" | "shadnet") {
        return false;
    }
    // Apply the current endpoint/mode before reading the probe. A just-changed setting clears
    // the old snapshot and starts a new probe; the old localhost or previous host answer must
    // never decide this PLAY.
    state.server.sync_at(&state.store, state.now);
    let lang = state.lang.clone();
    let snapshot = state.server.probe.snapshot();
    if snapshot.ready {
        if state.server.probe_wait.take().is_some() {
            state.status.clear();
        }
        return false;
    }
    if snapshot.checks.is_empty() {
        // No result for this config yet: wait on the worker, visibly and once, instead of asking
        // about an endpoint that may simply not have been probed.
        match state.server.probe_wait {
            Some(started) if started.elapsed() < PROBE_WAIT => return true,
            Some(_) => {
                state.server.probe_wait = None;
                state.status.clear();
                // The bound expired with no answer: ask below, as for a failed probe.
            }
            None => {
                state.server.probe_wait = Some(state.now);
                state.server.probe.refresh();
                state.status = tr(&lang, "Checking the server…");
                return true;
            }
        }
    } else if state.server.probe_wait.take().is_some() {
        state.status.clear();
    }
    let where_ = match mode.as_str() {
        "join" => state.store.text("online_server"),
        "code" => state.store.text("web_server"),
        _ => state.store.text("shadnet_server"),
    };
    let where_ = if where_.trim().is_empty() {
        tr(&lang, "the server")
    } else {
        where_
    };
    state.status.clear();
    state.modal = Some(Modal::ask(
        tr_fmt(
            &lang,
            "The server {} is not reachable. Start the game anyway?",
            &[&where_],
        ),
        Message::PlayAnyway,
        Message::Modal(crate::ui::widgets::modal::ModalMessage::Dismiss),
    ));
    true
}

/// PLAY from the copy offers on: the offers, then the verdict of `state.installation` (the files
/// of the game, one folder for both, the files of the update) and the start. `declined` is the
/// folder whose offer was just answered No.
fn checks(state: &mut State, declined: Option<&str>) -> Task<Message> {
    let lang = state.lang.clone();
    let update_dir = state.store.text("update_dir");
    if let Some((folder, source)) = system_files_offer(&state.installation, &update_dir, declined) {
        let text = tr_fmt(
            &lang,
            "The files in {} look like a PKG extraction: the system files (param.sfo, icon0.png, \
             pic1.png and the rest) are in\n\n{}\n\nCopy all of them into its sce_sys folder now? \
             Files already there are kept.",
            &[&folder, &source.display().to_string()],
        );
        state.modal = Some(Modal::ask(
            text,
            Message::Game(GameMessage::AdoptAnswer(
                true,
                source.clone(),
                folder.clone(),
            )),
            Message::Game(GameMessage::AdoptAnswer(false, source, folder)),
        ));
        return Task::none();
    }
    let verdict = state.installation.verdict();
    if !verdict.game_missing.is_empty() {
        let text = tr_fmt(
            &lang,
            "The game dump is incomplete. Missing or empty files:\n\n{}\n\nDump the game again, \
             or copy these files from a complete dump.",
            &[&describe_missing(&lang, &verdict.game_missing).join("\n")],
        );
        return refuse(state, text);
    }
    if verdict.same_folder {
        let text = tr(&lang, SEPARATE_FOLDERS);
        return refuse(state, text);
    }
    if !verdict.update_missing.is_empty() {
        let text = tr_fmt(
            &lang,
            "The update folder {} is incomplete. Missing or empty files:\n\n{}\n\nChoose the \
             folder of the update (eboot.bin, sce_sys), or leave it empty.",
            &[
                &update_dir,
                &describe_missing(&lang, &verdict.update_missing).join("\n"),
            ],
        );
        return refuse(state, text);
    }
    // An explicit command (the tests' fake game) replaces the runner and needs none of its files.
    if state.launch_command.is_none() {
        let missing = missing_port_files(&state.paths);
        if !missing.is_empty() {
            let mut text = tr_fmt(
                &lang,
                "The port folder is incomplete. Missing from {}:\n\n{}\n\nDownload the package \
                 again from the releases page and extract all of it; the launcher must stay \
                 inside that folder.",
                &[
                    &state.paths.port_dir.display().to_string(),
                    &missing.join("\n"),
                ],
            );
            if state.paths.port_dir.join("build.sh").is_file() {
                text.push_str("\n\n");
                text.push_str(&tr(&lang, "From a source checkout, build.sh builds them."));
            }
            return refuse(state, text);
        }
    }
    start(state)
}

/// What PLAY needs from the supervised server.
enum ServerNeed {
    Ready,
    Starting,
    Block(String),
}

/// Local/host play needs the supervised server. Starting it and waiting happen through the app
/// clock; this function never sleeps or probes.
fn ensure_server(state: &mut State) -> ServerNeed {
    let mode = state.store.text("online_mode");
    if mode != "local" && mode != "host" {
        return ServerNeed::Ready;
    }
    // A discovered LAN server replaces the local server for this PLAY; no local autostart.
    if mode == "local" && state.server.auto_join.is_some() {
        return ServerNeed::Ready;
    }
    let lang = state.lang.clone();
    if state.server.probe.snapshot().ready {
        return ServerNeed::Ready;
    }
    if state.server.process.started_by_us {
        // A start is already in flight (or a daemonizing command returned); wait for the probe.
        return ServerNeed::Starting;
    }
    if !state.store.flag("server_auto_start") {
        return ServerNeed::Block(tr(
            &lang,
            "The server is not running. Start it on the Network page or turn on Start server with the launcher.",
        ));
    }
    match state.server.process.start(&state.store, &state.paths) {
        Ok(()) => ServerNeed::Starting,
        Err(error) => ServerNeed::Block(tr_fmt(
            &lang,
            "The server did not start: {}. Start it on the Network page.",
            &[&error],
        )),
    }
}

/// What PLAY needs from the port folder and does not find: its runner (run.sh, run.py on
/// Windows) and the probe it starts (`bin/`
/// in a package, `out/` in a checkout). An exe moved out of its package or a package half extracted
/// lack it; PLAY says so instead of failing inside the runner.
pub fn missing_port_files(paths: &Paths) -> Vec<String> {
    let mut missing = Vec::new();
    let runner = crate::core::launch::runner_file(cfg!(windows));
    if !paths.port_dir.join(runner).is_file() {
        missing.push(runner.to_string());
    }
    if paths.find_tool("exmbo").is_none() {
        let file = if cfg!(windows) { "exmbo.exe" } else { "exmbo" };
        missing.push(Path::new("bin").join(file).display().to_string());
    }
    missing
}

/// SanctuaryPort: the question after a start that ended in an error; the translation tables key
/// on this text.
pub const CRASH_QUESTION: &str = "The game closed with an error (code {}). Its log was kept as user/last_crash.log. Report it on GitHub? A pre-filled issue opens in your browser (user names in paths are removed); attach last_crash.log to it before you send it.";
/// The same question for a build with no configured issue page: copy the report, no link.
pub const CRASH_COPY_QUESTION: &str = "The game closed with an error (code {}). Its log was kept as user/last_crash.log. Copy it into a bug report (user names in paths are removed).";

/// The text of a failed start, as Python prints the `OSError`.
fn launch_error_text(error: &LaunchError) -> String {
    match error {
        LaunchError::Spawn(io) => io.to_string(),
        other => other.to_string(),
    }
}

/// The game's environment: the launcher's whole environment (Python `dict(os.environ)`, so the
/// variables of a bundle, `LD_LIBRARY_PATH` included, reach it) plus what the settings ask for.
pub fn launch_environment(state: &State) -> IndexMap<String, String> {
    let auto_join = state.server.auto_join.as_ref();
    let endpoint = auto_join.map(crate::core::server::DiscoveredHost::server);
    let code = auto_join.and_then(|host| host.room_code.clone());
    // The discovered endpoint is passed as the auto-join target, not written into
    // `online_server`: Join keeps an empty address when discovery supplied the target.
    game_environment_with_auto_join_code(
        state.store.app(),
        &state.paths,
        &state.lang,
        &environment_of(std::env::vars_os()),
        cfg!(windows),
        endpoint.as_deref(),
        code.as_deref(),
    )
}

/// Starts the game once the mapper let go of the pad: its SDL holds it and may write
/// `gamecontrollerdb.txt` (a copy of the system files that ends in PLAY can find it open). Its
/// page goes with it, back to Controls.
fn start(state: &mut State) -> Task<Message> {
    let left = if state.page == Page::Mapper {
        show_page(state, Page::Controls)
    } else {
        Task::none()
    };
    mapper::close(state);
    Task::batch([left, spawn(state)])
}

/// Starts the game with a fresh log and `last_run.log` (the saves backup is `run.py`'s).
fn spawn(state: &mut State) -> Task<Message> {
    let lang = state.lang.clone();
    state.log.clear();
    let identity = BuildInfo::current(Some(&state.paths.port_dir));
    let mut run_log = RunLog::open_with_identity(
        &state.paths.run_log_path(&state.store.text("user_dir")),
        identity.clone(),
    );
    run_log.write_header(&identity);
    let prepared = crate::core::save_seed::ensure_for_launch(state.store.app(), &state.paths);
    if let Err(error) = prepared {
        let text = tr_fmt(
            &lang,
            "Could not start: {}",
            &[&format!("could not prepare the save data: {error}")],
        );
        run_log.write(&format!("Launcher: {text}\n"));
        state.log.push_text(&(text + "\n"));
        return log::scroll_to_end();
    }
    let env = launch_environment(state);
    // The game starts from the port's runner (missing_port_files says so before).
    let command = state.launch_command.clone().ok_or_else(|| {
        let runner = crate::core::launch::runner_file(cfg!(windows));
        std::io::Error::new(
            std::io::ErrorKind::NotFound,
            format!("{runner} is missing from the port folder"),
        )
    });
    let started = command.map_err(LaunchError::from).and_then(|command| {
        spawn_game(Launch {
            command: &command,
            cwd: &state.paths.port_dir,
            env: &env,
            run_log,
            lang: &lang,
            group: Group::Own,
        })
    });
    let handle = match started {
        Ok(handle) => handle,
        Err(error) => {
            let text = tr_fmt(&lang, "Could not start: {}", &[&launch_error_text(&error)]);
            state.log.push_text(&(text + "\n"));
            return log::scroll_to_end();
        }
    };
    let pid = handle.pid;
    state.game = GameState::Preparing {
        handle,
        hidden: false,
    };
    state.preparing = None;
    state.status = tr(&lang, "Preparing the game; it opens in its own window…");
    if state.store.flag("close_on_play") {
        return blocking(|| std::thread::sleep(HIDE_DELAY))
            .map(move |()| Message::Game(GameMessage::HideForGame(pid)));
    }
    Task::none()
}

/// STOP: ends the game and everything it started; `Exited` follows from its output reader.
pub fn stop(state: &mut State) {
    // STOP also gives up a PLAY still waiting for the bounded LAN sweep.
    state.server.discovery_wait = None;
    if let GameState::Preparing { handle, .. } | GameState::Running { handle, .. } = &mut state.game
    {
        handle.stop_requested = true;
        handle.terminate();
    }
}

/// What the running game reported since the last call, at most `DRAIN_LIMIT` events and without
/// waiting: consecutive output in one `Output`, then `Exited` when the game ended. A reader that
/// vanished without reporting the exit counts as an exit with code -1, so PLAY comes back.
pub fn drain_events(state: &State) -> Vec<GameMessage> {
    let Some(handle) = live(&state.game) else {
        return Vec::new();
    };
    let mut messages = Vec::new();
    let mut lines = Vec::new();
    let mut exited = None;
    for _ in 0..DRAIN_LIMIT {
        match handle.events.try_recv() {
            Ok(GameEvent::Output(text)) => lines.push(text),
            Ok(GameEvent::Exited(exit)) => exited = Some(exit),
            Err(TryRecvError::Empty) => break,
            Err(TryRecvError::Disconnected) => {
                exited = Some(Exit {
                    code: -1,
                    hint: None,
                    status: None,
                    shutdown_complete: false,
                });
            }
        }
        if exited.is_some() {
            break;
        }
    }
    if !lines.is_empty() {
        messages.push(GameMessage::Output(lines));
    }
    if let Some(exit) = exited {
        messages.push(GameMessage::Exited(exit));
    }
    messages
}

/// Applies the pending game events, as the clock does.
pub fn drain(state: &mut State) -> Task<Message> {
    let tasks: Vec<_> = drain_events(state)
        .into_iter()
        .map(|message| update(state, message))
        .collect();
    Task::batch(tasks)
}

/// Applies a game event.
pub fn update(state: &mut State, message: GameMessage) -> Task<Message> {
    match message {
        GameMessage::Output(lines) => output(state, lines),
        GameMessage::Exited(exit) => exited(state, exit),
        GameMessage::HideForGame(pid) => hide_for_game(state, pid),
        GameMessage::AdoptAnswer(yes, source, folder) => {
            state.modal = None;
            if !matches!(state.game, GameState::Idle) {
                return Task::none();
            }
            // No: PLAY goes on with the next offer and the checks, as Python's loop does, over
            // the folders as they are now.
            if !yes {
                refresh_installation(state);
                return checks(state, Some(&folder));
            }
            state.game = GameState::Copying;
            state.status = tr(&state.lang, "Copying the system files…");
            // A copy that dies still ends `Copying`, so PLAY comes back.
            blocking_or(
                move || {
                    adopt_system_files(&source, Path::new(&folder))
                        .map(drop)
                        .map_err(|error| error.to_string())
                },
                Err(WORKER_LOST.to_string()),
            )
            .map(|result| Message::Game(GameMessage::AdoptDone(result)))
        }
        GameMessage::AdoptDone(result) => {
            if matches!(state.game, GameState::Copying) {
                state.game = GameState::Idle;
            }
            state.status.clear();
            // Whatever was copied already shows.
            let changed = follow(state, Cause::Keys(&["game_dir", "update_dir"]));
            let next = match result {
                // PLAY again: the next offer or check follows from what is on disk.
                Ok(()) => play(state),
                Err(error) => {
                    let text = tr_fmt(&state.lang, "Could not copy the files: {}", &[&error]);
                    refuse(state, text)
                }
            };
            Task::batch([changed, next])
        }
    }
}

/// New output: the log, the exit advice and the status line follow it.
fn output(state: &mut State, lines: Vec<String>) -> Task<Message> {
    for line in &lines {
        // Preparation progress is UI state, not a log line. A malformed event is dropped too;
        // the raw text is still in last_run.log from the reader.
        if crate::core::progress::looks_like_progress(line) {
            if matches!(state.game, GameState::Preparing { .. }) {
                if let Some(progress) = crate::core::progress::Progress::from_line(line) {
                    state.status = progress.status(&state.lang);
                    state.preparing = Some(progress);
                }
            }
            continue;
        }
        state.log.push_text(line);
        match line_status(line) {
            Some(LineStatus::Running) => {
                // Already Running after an in-game restart: the game stays as it is.
                state.game = match std::mem::take(&mut state.game) {
                    GameState::Preparing { handle, hidden } => {
                        GameState::Running { handle, hidden }
                    }
                    other => other,
                };
                state.preparing = None;
                state.status = tr(&state.lang, "The game is running.");
            }
            Some(LineStatus::Restarting) => {
                state.status = tr(&state.lang, "Restarting with the new settings…");
            }
            None => {}
        }
    }
    log::scroll_to_end()
}

/// The game ended: the exit line and its advice, PLAY back, and the views of the saves folder read
/// again (the Home facts, the backups, the trophies); a launcher hidden for the game closes
/// instead.
fn exited(state: &mut State, Exit { code, hint, status, shutdown_complete }: Exit) -> Task<Message> {
    state.preparing = None;
    let exit = exit_after_game(state);
    let mut handle = match std::mem::take(&mut state.game) {
        GameState::Preparing { handle, .. } | GameState::Running { handle, .. } => handle,
        other => {
            state.game = other;
            return Task::none();
        }
    };
    // A non-zero status is only a crash before the runtime's complete shutdown summary. A lost
    // device is named even when its report line was cut, and STOP is never a crash.
    let kind = crate::core::log::classify_exit(code, hint, shutdown_complete, handle.stop_requested);
    let crashed = kind == crate::core::log::ExitKind::Crashed;
    // The log is kept for the two failures worth a report; a clean-shutdown status is not one.
    let keep_log = matches!(
        kind,
        crate::core::log::ExitKind::Crashed | crate::core::log::ExitKind::GpuDeviceLost
    );
    handle.close();
    if state.server.process.started_by_us
        && state.store.flag("server_stop_on_exit")
        && !state.store.flag("server_keep_running")
    {
        let _ = state.server.process.stop(&state.store, &state.paths);
    }
    let lang = state.lang.clone();
    // Windows reports a crashed process as -1 after run.py's sys.exit; run.py logs the real code
    // and it is shown here, in the crash question and in the journal's exit record.
    let code_label = status
        .as_ref()
        .map(|status| status.label())
        .unwrap_or_else(|| crate::core::log::runtime_exit_label(code));
    if matches!(
        kind,
        crate::core::log::ExitKind::Exited | crate::core::log::ExitKind::GpuDeviceLost
    ) {
        state.log.push_text(&tr_fmt(
            &lang,
            "\nThe game exited with code {}.\n",
            &[&code_label],
        ));
    } else {
        state.log.push_text(&tr_fmt(
            &lang,
            "\nThe game exited (code {}).\n",
            &[&code_label],
        ));
    }
    if let Some(hint) = hint {
        state.log.push_text(&(tr(&lang, hint.text_en()) + "\n"));
    }
    state.status.clear();
    // SanctuaryPort: a start that ended in a real error keeps its log (the next start overwrites
    // last_run.log) and offers a pre-filled bug report. An explained failure — its advice names
    // the cause (page file, /dev/shm, an incomplete dump) — is not asked about: the advice is the
    // answer, as it was before 76d4db2. A device loss is explained the same way. Both keep their
    // log for a report the player chooses to open. Only that advised class gets the old rule back:
    // 76d4db2's Exited (non-zero after the shutdown summary) and GpuDeviceLost (code 24 with the
    // report line cut) asked before it and still do not, on purpose.
    if keep_log {
        let run_log = state.paths.run_log_path(&state.store.text("user_dir"));
        let home = std::env::var("HOME")
            .or_else(|_| std::env::var("USERPROFILE"))
            .ok();
        // The same runtime values the ZIP bundle uses (player name/NPID/host/install paths), so a
        // bare identity in a crash line is removed from the directly attachable copy too.
        let user = state.paths.user_dir(&state.store.text("user_dir"));
        let known =
            crate::core::log_bundle::KnownValues::from_runtime(&state.paths, &state.store, &user);
        let kept =
            crate::core::crash_report::keep_crash_log_with(&run_log, &known, home.as_deref()).is_ok();
        // The question is for an unexplained crash: `classify_exit` also calls a hinted failure
        // Crashed (it is not a clean teardown), but that one has its advice in the log. That is
        // the old rule for this class only; `Exited` and code 24 without a hint keep 76d4db2's
        // no-question rule.
        if kept && crashed && hint.is_none() {
            state.crash_code = Some(code);
            state.crash_status = status.clone();
            if state.modal.is_none() {
                let question = if crate::core::crash_report::new_issue_url().is_some() {
                    CRASH_QUESTION
                } else {
                    CRASH_COPY_QUESTION
                };
                state.modal = Some(Modal::confirm(
                    tr_fmt(&lang, question, &[&code_label]),
                    Message::ReportCrash,
                ));
            }
        }
    }
    if exit && hint.is_none() && !crashed {
        return iced::exit();
    }
    // The game wrote the saves, the trophies and the patch report, and the runner backed the saves
    // up before the start: every view of the saves folder follows.
    let saves = follow(state, Cause::Keys(&["user_dir"]));
    let mut tasks = vec![log::scroll_to_end(), saves];
    if hint.is_some() || crashed {
        // The advice is read on the Log page (the Python's `show_log`), and a window hidden for
        // the game comes back to show it (or the crash report question) instead of closing.
        tasks.push(show_page(state, Page::Log));
        if exit {
            state.visible = true;
            tasks
                .push(window::latest().and_then(|id| window::set_mode(id, window::Mode::Windowed)));
        }
    }
    Task::batch(tasks)
}

/// The `close_on_play` timer: hides the window when the game it was set for still runs. An early
/// failure keeps its error visible, and the timer of an earlier start does nothing.
fn hide_for_game(state: &mut State, pid: u32) -> Task<Message> {
    // What the game reported so far first, so a game that already ended is seen as ended.
    let pending = drain(state);
    match &mut state.game {
        GameState::Preparing { handle, hidden, .. } | GameState::Running { handle, hidden, .. }
            if handle.pid == pid =>
        {
            *hidden = true;
            state.visible = false;
            let hide = window::latest().and_then(|id| window::set_mode(id, window::Mode::Hidden));
            Task::batch([pending, hide])
        }
        _ => pending,
    }
}
