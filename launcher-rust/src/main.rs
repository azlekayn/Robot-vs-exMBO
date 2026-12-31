// A windowed program on Windows: no console opens with the launcher. From a terminal it attaches
// to the terminal's console (`platform::attach_parent_console`).
#![windows_subsystem = "windows"]

use std::ffi::OsString;
use std::path::{Path, PathBuf};

use exmbo_launcher::core::build_info::BuildInfo;
use exmbo_launcher::core::env::{environment_of, game_environment};
use exmbo_launcher::core::i18n::{launcher_language, system_language};
use exmbo_launcher::core::installation::Installation;
use exmbo_launcher::core::invite::parse_invite;
use exmbo_launcher::core::launch::port_command;
use exmbo_launcher::core::paths::Paths;
use exmbo_launcher::core::platform;
use exmbo_launcher::core::save_seed;
use exmbo_launcher::core::settings::load_app_settings;
use exmbo_launcher::core::single_instance;
use exmbo_launcher::startup::{self, Route};
use exmbo_launcher::{ui, APP_NAME};

fn main() {
    exmbo_launcher::core::env_compat::apply();
    // First, so `--version`, the update installer and start-up errors print in a terminal (and
    // `--play`'s output: the Python's `attach_stdio`).
    platform::attach_parent_console();
    let args: Vec<OsString> = std::env::args_os().skip(1).collect();
    // SanctuaryPort: `--install-pkg <file.pkg> <games folder>` installs a game or add-on PKG.
    if args.first().is_some_and(|a| a == "--install-pkg") && args.len() == 3 {
        std::process::exit(install_pkg_cli(Path::new(&args[1]), Path::new(&args[2])));
    }
    if args.iter().any(|a| a == "--help" || a == "-h") {
        println!("{}", startup::USAGE);
        return;
    }
    // SanctuaryPort: `--data-dir DIR` before the folders are derived from the environment.
    if let Some(dir) = startup::cli_data_dir(&args) {
        let _ = std::fs::create_dir_all(&dir);
        std::env::set_var("EXMBO_DATA_DIR", &dir);
    }
    let ini_edits = match startup::cli_ini_edits(&args) {
        Ok(edits) => edits,
        Err(error) => {
            eprintln!("{error}\n\n{}", startup::USAGE);
            std::process::exit(2);
        }
    };
    let exe_dir = std::env::current_exe()
        .ok()
        .and_then(|exe| exe.parent().map(Path::to_path_buf))
        .unwrap_or_else(|| PathBuf::from("."));
    // The environment and the folders derived once, for every route; a packaged port, or the
    // checkout a cargo build sits in (`launcher-rust/target/...`).
    let (route, context) = match startup::start(&args, &exe_dir, std::env::vars_os(), cfg!(windows))
    {
        Ok(started) => started,
        Err(error) => {
            eprintln!("error: {error}");
            std::process::exit(2);
        }
    };
    if let Err(error) = startup::apply_ini_edits(&context.paths.ini_path(), &ini_edits) {
        eprintln!("{}: {error}", context.paths.ini_path().display());
    }
    match route {
        // The release the bar and the log name (the tag or the packaged version.txt), not the
        // crate's own version.
        Route::Version => println!(
            "{APP_NAME} {}",
            BuildInfo::current(Some(&context.paths.port_dir)).release
        ),
        Route::Play => {
            // As the Python `main`: the start-up steps and the settings first.
            startup::apply_to_process(&context);
            let paths = &context.paths;
            startup::prepare(paths);
            let mut settings = load_app_settings(paths);
            startup::apply_game_options(&mut settings, &args);
            // Without a usable game folder there is nothing to play yet: the window opens instead.
            if Installation::read(
                &settings.get_str("game_dir"),
                &settings.get_str("update_dir"),
            )
            .verdict()
            .passes()
            {
                // SanctuaryPort: the port's runner (game profiles) when it is there (run.sh, or
                // run.py on Windows, as PLAY), with the environment PLAY gives it (update folder,
                // language, icons, key maps...).
                if let Some(command) = port_command(&paths.port_dir, cfg!(windows)) {
                    if let Err(error) = save_seed::ensure_for_launch(&settings, paths) {
                        eprintln!("error: could not prepare the save data: {error}");
                        std::process::exit(1);
                    }
                    let lang = launcher_language(&settings.get_str("ui_language"), system_language);
                    let env = game_environment(
                        &settings,
                        paths,
                        &lang,
                        &environment_of(std::env::vars_os()),
                        cfg!(windows),
                    );
                    let mut game = std::process::Command::new(&command[0]);
                    game.args(&command[1..])
                        .current_dir(&paths.port_dir)
                        .env_clear()
                        .envs(&env);
                    // Started by exMBO-Launcher.exe --play, Steam or a shortcut there is no
                    // console: the runner (python.exe) would open a console window of its own
                    // (GitHub #35). From a terminal it keeps printing there.
                    platform::hide_console_window(&mut game);
                    let status = game.status();
                    std::process::exit(status.ok().and_then(|s| s.code()).unwrap_or(1));
                }
                eprintln!("No runner next to the launcher (run.sh, or run.py on Windows).");
                std::process::exit(1);
            }
            open_window(context.paths, None);
        }
        Route::InstallUpdate { target, pid } => {
            let lang = launcher_language(
                &load_app_settings(&context.paths).get_str("ui_language"),
                system_language,
            );
            std::process::exit(startup::install_update(&exe_dir, &target, pid, &lang))
        }
        Route::Launcher => {
            // From here a SIGTERM/SIGINT/SIGHUP closes the window through its own path (settings
            // saved, this run's server stopped) instead of ending the process without a destructor
            // and leaving gvnet-server, its ports and its UPnP mapping behind.
            if let Err(error) = exmbo_launcher::core::shutdown::install() {
                eprintln!("{APP_NAME}: {error}");
            }
            // Before the folders below are read from the environment.
            startup::apply_to_process(&context);
            startup::prepare(&context.paths);
            // `exmbo://join/...` from a desktop link: a launcher that is already open takes it;
            // otherwise this window opens on the Network page with the room filled in. Nothing
            // starts without the player answering the confirmation.
            let invite = startup::invite_from_args(&args);
            if let Some(raw) = invite.as_deref() {
                if parse_invite(raw).is_ok()
                    && single_instance::forward(&context.paths.data_dir, raw)
                {
                    return;
                }
            }
            open_window(context.paths, invite);
        }
    }
}

/// The launcher window; exit code 1 when it cannot open. `invite` is the raw link to open.
fn open_window(paths: Paths, invite: Option<String>) {
    let data_dir = paths.data_dir.clone();
    let hook = std::panic::take_hook();
    let panic_dir = data_dir.clone();
    std::panic::set_hook(Box::new(move |info| {
        startup::log_failure(&panic_dir, &info.to_string());
        hook(info);
    }));
    // Still a single thread: nothing has started the window's yet.
    let chosen = ["ICED_BACKEND", "WGPU_BACKEND"]
        .iter()
        .any(|key| std::env::var_os(key).is_some());
    if let Some((key, value)) = startup::prepare_window(&data_dir, chosen, cfg!(windows)) {
        std::env::set_var(key, value);
    }
    if let Err(error) = ui::app::run_with_invite(paths, invite) {
        eprintln!("{APP_NAME}: {error}");
        startup::log_failure(&data_dir, &error.to_string());
        rfd::MessageDialog::new()
            .set_level(rfd::MessageLevel::Error)
            .set_title(APP_NAME)
            .set_description(error.to_string())
            .show();
        std::process::exit(1);
    }
}

/// The command-line installer: progress on stderr, the folder on stdout.
fn install_pkg_cli(pkg: &Path, games: &Path) -> i32 {
    use exmbo_launcher::core::pkg_install;
    let info = match pkg_install::read_info(pkg) {
        Ok(info) => info,
        Err(e) => {
            eprintln!("{}: {e}", pkg.display());
            return 1;
        }
    };
    let games = match std::fs::create_dir_all(games).and_then(|()| std::fs::canonicalize(games)) {
        Ok(games) => games,
        Err(error) => {
            eprintln!("{}: {error}", games.display());
            return 1;
        }
    };
    let target = match pkg_install::prepare_target(&info, &games) {
        Ok(target) => target,
        Err(error) => {
            eprintln!("{}: {error}", info.content_id);
            return 1;
        }
    };
    eprintln!(
        "{} ({:#x}) -> {}",
        info.content_id,
        info.content_type,
        target.display()
    );
    let mut last = 0u64;
    let mut progress = |done: u64, total: u64, file: &str| {
        let percent = (done * 100).checked_div(total).unwrap_or(100);
        if percent != last {
            last = percent;
            eprintln!("{percent:3}% {file}");
        }
        true
    };
    match pkg_install::install(pkg, &target, &mut progress) {
        Ok(bytes) => {
            println!("{}", target.display());
            eprintln!("done: {bytes} bytes");
            if !info.is_game() && !info.is_patch() {
                // Add-ons are read from addcont/<TITLE_ID> beside the game folder; installing them
                // into another games folder leaves the game without them.
                eprintln!(
                    "note: add-ons are read from {}/<TITLE_ID> next to the game; use the same \
                     games folder for the base game, its update and its add-ons",
                    games.join("addcont").display()
                );
            }
            0
        }
        Err(e) => {
            eprintln!("install failed: {e}");
            1
        }
    }
}
