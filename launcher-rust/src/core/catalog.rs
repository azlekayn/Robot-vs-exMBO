//! What every setting is, described once: its file, type, default, choices and `EXMBO_*` name.
//! Only the table; reading and writing live in `settings` and `store`.

use crate::core::controls::CONTROLS_LAYOUT;
use crate::core::options::{
    Choice, AIM_STYLES, ANISOTROPY, DISPLAY_MODES, DRAW_PIPE, ENGINE_FPS_CHOICES, FPS_LIMITS,
    FRAMES_QUEUED, FRAME_GENERATION, GLYPH_STYLES, GTAO_MODES, LANGUAGES, LIVE_RESOLUTION,
    MENU_CONFIRM_STYLES, NO_MSAA, ONLINE_MODES, OUTPUTS, PRESETS, READBACKS, STREAM_MEMORY,
    TEMPORAL_AA, UI_LANGUAGES, UI_SCALES, UPSCALERS, VIDEO_BACKENDS,
};

/// The file a setting lives in.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum File {
    /// `settings.json`.
    App,
    /// The game's `exmbo.ini`.
    Ini,
}

#[derive(Debug, Clone, Copy)]
pub enum Kind {
    Flag,
    Text,
    Choice(&'static [Choice]),
    Int,
    Json,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Default {
    Bool(bool),
    Text(&'static str),
    Int(i64),
    /// An empty JSON object.
    Object,
}

impl Default {
    /// The default as the text an ini file or a text field holds; empty for an object.
    pub fn as_text(&self) -> String {
        match self {
            Default::Bool(on) => if *on { "1" } else { "0" }.to_string(),
            Default::Text(text) => (*text).to_string(),
            Default::Int(n) => n.to_string(),
            Default::Object => String::new(),
        }
    }

    /// The default read as a flag: what an absent key means.
    pub fn is_on(&self) -> bool {
        match self {
            Default::Bool(on) => *on,
            Default::Text(text) => !text.is_empty(),
            Default::Int(n) => *n != 0,
            Default::Object => false,
        }
    }
}

/// The environment variable the game reads, and its value when the variable is absent.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Env {
    pub name: &'static str,
    /// What the runner (`run.py`) assumes when the variable is not set.
    pub absent: &'static str,
}

#[derive(Debug, Clone, Copy)]
pub struct Setting {
    pub key: &'static str,
    pub file: File,
    pub kind: Kind,
    pub default: Default,
    /// App: goes into a new settings.json. Ini: a control of the window writes it.
    pub written: bool,
    /// Ini: where the key sits in `INI_DEFAULTS` (a fresh file's key order). Unused for App.
    pub ini_order: u8,
    pub env: Option<Env>,
    /// Ini: the App key whose `settings.json` value the row starts from when the file lacks the key.
    pub seed: Option<&'static str>,
}

const fn env(name: &'static str, absent: &'static str) -> Option<Env> {
    Some(Env { name, absent })
}

const fn app(key: &'static str, kind: Kind, default: Default, env: Option<Env>) -> Setting {
    Setting {
        key,
        file: File::App,
        kind,
        default,
        written: true,
        ini_order: 0,
        env,
        seed: None,
    }
}

/// An App setting a new settings.json does not get.
const fn app_unwritten(key: &'static str, kind: Kind, default: Default) -> Setting {
    Setting {
        written: false,
        ..app(key, kind, default, None)
    }
}

const fn ini(
    key: &'static str,
    kind: Kind,
    default: Default,
    written: bool,
    ini_order: u8,
) -> Setting {
    Setting {
        key,
        file: File::Ini,
        kind,
        default,
        written,
        ini_order,
        env: None,
        seed: None,
    }
}

/// An Ini row the window writes that starts from the App row of the same key while the file lacks
/// it (Python `load_ini`, #980): the App row stays, the ini's own value wins.
const fn seeded(key: &'static str, kind: Kind, default: Default, ini_order: u8) -> Setting {
    Setting {
        seed: Some(key),
        ..ini(key, kind, default, true, ini_order)
    }
}

use self::Default::{Bool, Int, Object, Text};
use Kind::{Choice as Pick, Flag, Json};

/// App rows in the order of `app_defaults`, then the two that are never written; Ini rows in the
/// order the window's controls are collected, then the parked upscaling keys.
pub static SETTINGS: &[Setting] = &[
    app(
        "ui_language",
        Pick(UI_LANGUAGES),
        // SanctuaryPort: empty = the system language (pt-BR desktops start in Portuguese).
        Text(""),
        env("EXMBO_UI_LANGUAGE", ""),
    ),
    app("ui_scale", Pick(UI_SCALES), Text("auto"), None),
    // Where Install from PKG extracts. Empty keeps the historical ~/Games/PS4.
    app("install_dir", Kind::Text, Text(""), None),
    app("game_dir", Kind::Text, Text(""), env("EXMBO_GAME_DIR", "")),
    app(
        "update_dir",
        Kind::Text,
        Text(""),
        env("EXMBO_PATCH_DIR", ""),
    ),
    app("video_backend", Pick(VIDEO_BACKENDS), Text("auto"), None),
    app("gamemode", Flag, Bool(false), env("EXMBO_GAMEMODE", "")),
    app("mangohud", Flag, Bool(false), env("EXMBO_MANGOHUD", "")),
    app("desktop_integration", Flag, Bool(true), None),
    app("user_dir", Kind::Text, Text(""), env("EXMBO_USER_DIR", "")),
    app("mods_dir", Kind::Text, Text(""), env("EXMBO_MODS_DIR", "")),
    app("music_dir", Kind::Text, Text(""), env("EXMBO_MUSIC_DIR", "")),
    app(
        "mods_enabled",
        Flag,
        Bool(true),
        env("EXMBO_MODS_ENABLED", "1"),
    ),
    app(
        "patches_dir",
        Kind::Text,
        Text(""),
        env("EXMBO_PATCHES_DIR", ""),
    ),
    app(
        "language",
        Pick(LANGUAGES),
        Text("1"),
        env("EXMBO_LANGUAGE", "1"),
    ),
    app("hdr", Flag, Bool(false), env("EXMBO_HDR", "")),
    app(
        "draw_pipe",
        Pick(DRAW_PIPE),
        Text(""),
        env("EXMBO_DRAW_PIPE", ""),
    ),
    app(
        "readbacks",
        Pick(READBACKS),
        Text(""),
        env("EXMBO_READBACKS", ""),
    ),
    app("no_msaa", Pick(NO_MSAA), Text(""), env("EXMBO_NO_MSAA", "")),
    app(
        "stream_memory",
        Pick(STREAM_MEMORY),
        Text("cached"),
        env("EXMBO_STREAM_MEMORY", "cached"),
    ),
    app("gpu_id", Kind::Text, Text(""), env("EXMBO_GPU_ID", "")),
    app("monitor", Kind::Text, Text(""), env("EXMBO_MONITOR", "")),
    app(
        "partial_height_views",
        Flag,
        Bool(true),
        env("EXMBO_PARTIAL_HEIGHT_VIEWS", ""),
    ),
    app(
        "disk_shaders",
        Flag,
        Bool(true),
        env("EXMBO_DISK_SHADERS", ""),
    ),
    app(
        "shader_prefetch",
        Flag,
        Bool(true),
        env("EXMBO_SHADER_PREFETCH", ""),
    ),
    app(
        "shader_notes",
        Flag,
        Bool(false),
        env("EXMBO_SHADER_NOTES", ""),
    ),
    app(
        "background_warmup",
        Flag,
        Bool(true),
        env("EXMBO_BACKGROUND_WARMUP", ""),
    ),
    app(
        "parallel_warmup",
        Flag,
        Bool(true),
        env("EXMBO_PARALLEL_WARMUP", ""),
    ),
    app(
        "pipeline_binary_cache",
        Flag,
        Bool(true),
        env("EXMBO_PIPELINE_BINARIES", ""),
    ),
    app("perf_diag", Flag, Bool(false), env("EXMBO_PERF_DIAG", "")),
    app(
        "frame_capture_key",
        Flag,
        Bool(false),
        env("EXMBO_FRAME_CAPTURE_KEY", ""),
    ),
    app(
        "frame_stats",
        Flag,
        Bool(false),
        env("EXMBO_FRAME_STATS", ""),
    ),
    app(
        "gpu_profile",
        Flag,
        Bool(false),
        env("EXMBO_GPU_PROFILE", ""),
    ),
    app(
        "vk_validation",
        Flag,
        Bool(false),
        env("EXMBO_VK_VALIDATION", ""),
    ),
    app("close_on_play", Flag, Bool(false), None),
    // The runner reads EXMBO_DISCORD only to switch it off ("0"), so absent has no default.
    app("discord_rpc", Flag, Bool(true), env("EXMBO_DISCORD", "")),
    // SanctuaryPort: the name player 1 had before profiles (GitHub #23); it names profile 1 when
    // the profile list is first made (`core::profiles`).
    app(
        "player_name",
        Kind::Text,
        Text(""),
        env("EXMBO_PLAYER_NAME", ""),
    ),
    // SanctuaryPort: online play through a shadNet matching server. Local plays two games on this
    // PC, Host runs the server for the LAN, Join uses `online_server`. `env.rs` derives the
    // actual EXMBO_* variables (the server address depends on the mode).
    app("online_mode", Pick(ONLINE_MODES), Text("off"), None),
    app("online_server", Kind::Text, Text(""), None),
    // Network page: connection diagnostics. On by default for every build, because the useful
    // signal is exactly the run the player did not plan to report. The launcher passes
    // EXMBO_NET_DIAGNOSTICS; an explicit 0 in the environment still wins (core::env).
    app(
        "net_diagnostics",
        Flag,
        Bool(true),
        env("EXMBO_NET_DIAGNOSTICS", "1"),
    ),
    // `smart_delay` was the rc13 Network-page switch; rc13 now always runs `auto`. The row is
    // gone on purpose: an old settings.json key stays as an unknown key (preserved when present,
    // never added to a fresh file) and core::env ignores it. Only an explicit
    // EXMBO_SMART_DELAY in the environment can select `off` (diagnostic) or `forced`.

    // Network page: the standalone gvnet-server the launcher supervises. Change the command for
    // systemd/podman; empty starts the bundled binary with the mode's arguments.
    app("server_start_command", Kind::Text, Text(""), None),
    app("server_stop_command", Kind::Text, Text(""), None),
    app("server_workdir", Kind::Text, Text(""), None),
    app("server_port", Kind::Int, Int(31333), None),
    app("server_status_port", Kind::Int, Int(31336), None),
    app("server_discovery_port", Kind::Int, Int(31337), None),
    app("server_status_token", Kind::Text, Text(""), None),
    app("server_name", Kind::Text, Text(""), None),
    app("server_password", Kind::Text, Text(""), None),
    app("server_auto_start", Flag, Bool(true), None),
    // Launcher-only: sweep the LAN for GVNET matching servers at launch (independent of the
    // game's EXMBO_LAN switch). PLAY in local mode may use a discovered server.
    app("server_auto_discovery", Flag, Bool(true), None),
    // Host mode: gvnet-server opens the matching ports on the router (UPnP) while hosting.
    // EXMBO_UPNP=0 / SANCTUARY_UPNP=0 still wins; the game module has its own forced-off switch.
    app("upnp", Flag, Bool(true), None),
    app("server_stop_on_exit", Flag, Bool(true), None),
    app("server_keep_running", Flag, Bool(false), None),
    // Network page: internet play through a public server or a room-code web host.
    app("web_server", Kind::Text, Text(""), None),
    app("web_join_url", Kind::Text, Text(""), None),
    app("room_code", Kind::Text, Text(""), None),
    // Network page: real shadNet, when the player has an account there.
    app("shadnet_server", Kind::Text, Text("127.0.0.1:31313"), None),
    app("shadnet_npid", Kind::Text, Text(""), None),
    app("shadnet_password", Kind::Text, Text(""), None),
    app("shadnet_token", Kind::Text, Text(""), None),
    // SanctuaryPort: Game > Players (GitHub #93): the controllers the launcher has seen and the
    // profile each plays (`core::profiles`). Derived: `env.rs` builds EXMBO_PAD_PROFILES.
    app("pad_profiles", Json, Object, None),
    // Derived, not 1:1: `env.rs` builds EXMBO_PATCHES and EXMBO_KEY_MAP / EXMBO_PAD_MAP
    // from the content of these two, so they carry no `env`.
    app("game_patches", Json, Object, None),
    app("controls", Json, Object, None),
    app("pad_style", Kind::Text, Text("playstation"), None),
    app("controls_layout", Kind::Int, Int(CONTROLS_LAYOUT as i64), None),
    // SanctuaryPort: a legacy value only; the choice is exmbo.ini's (run.py reads it).
    app("glyph_style", Pick(GLYPH_STYLES), Text("auto"), None),
    app_unwritten("launcher_effects", Flag, Bool(true)),
    app_unwritten("controls_device", Kind::Text, Text("")),
    // The page follows the connected controller's family until the player picks one.
    app_unwritten("pad_style_auto", Flag, Bool(true)),
    app_unwritten("pad_art", Kind::Text, Text("")),
    // Advanced > Trophies: the user's own key, written only when entered. It is a secret (the
    // settings file gets the owner-only writer), and a new settings.json starts without it.
    app_unwritten("trophy_key", Kind::Text, Text("")),
    app_unwritten("deadzone_left", Kind::Int, Int(0)),
    app_unwritten("deadzone_right", Kind::Int, Int(0)),
    ini(
        "display_mode",
        Pick(DISPLAY_MODES),
        Text("windowed"),
        true,
        6,
    ),
    ini("fps_limit", Pick(FPS_LIMITS), Text("0"), true, 8),
    // SanctuaryPort: Graphics > V-Sync. A key of its own: `vsync` was saved as 1 by every build while
    // older profiles kept it off, so reading it would turn V-Sync on for almost everyone.
    ini("vertical_sync", Flag, Bool(false), true, 55),
    ini(
        "engine_fps",
        Pick(ENGINE_FPS_CHOICES),
        Text("120"),
        true,
        13,
    ),
    ini("render_resolution", Kind::Text, Text("native"), true, 12),
    seeded("monitor", Kind::Text, Text(""), 15),
    ini("vsync", Flag, Bool(true), true, 7),
    seeded("hdr", Flag, Bool(false), 16),
    ini("anisotropy", Pick(ANISOTROPY), Text("0"), true, 20),
    ini("show_fps", Flag, Bool(true), true, 3),
    ini("frames_queued", Pick(FRAMES_QUEUED), Text("1"), true, 14),
    ini("async_shaders", Flag, Bool(true), true, 9),
    ini("stale_readback", Flag, Bool(true), true, 11),
    ini("deferred_readback", Flag, Bool(true), true, 10),
    seeded("glyph_style", Pick(GLYPH_STYLES), Text("auto"), 17),
    ini("mouse_prompt_distance", Kind::Int, Int(48), true, 22),
    ini("mouse_aim_style", Pick(AIM_STYLES), Text("0"), true, 24),
    ini("mouse_aim_sensitivity", Kind::Int, Int(100), true, 25),
    ini("mouse_lock", Kind::Int, Int(1), true, 23),
    ini("mouse_click", Kind::Int, Int(1), true, 27),
    ini("vibration", Kind::Int, Int(100), true, 21),
    ini(
        "menu_confirm_swap",
        Pick(MENU_CONFIRM_STYLES),
        Text("0"),
        true,
        26,
    ),
    ini("upscaler", Pick(UPSCALERS), Text("off"), true, 0),
    ini("preset", Pick(PRESETS), Text("1"), true, 1),
    ini(
        "frame_generation",
        Pick(FRAME_GENERATION),
        Text("off"),
        true,
        31,
    ),
    ini("frame_generation_frames", Kind::Int, Text("1"), false, 32),
    // FXAA of the finished frame while FSR 3 is off, read by the game from exmbo.ini.
    ini("fxaa", Flag, Bool(false), true, 34),
    // Opt-in replacement of the game's SSAO upscale pass (off, low, high).
    ini("gtao", Pick(GTAO_MODES), Text("off"), true, 57),
    // SanctuaryPort: FSR 1 upscaling and RCAS sharpening of the game's picture (sanctuary_settings.cpp;
    // also in the in-game menu's Image tab).
    ini("fsr1", Flag, Bool(false), true, 48),
    ini("rcas", Flag, Bool(true), true, 49),
    ini("rcas_strength", Kind::Int, Int(75), true, 50),
    // SanctuaryPort: FSR 3 temporal anti-aliasing at the render size (experimental).
    ini("temporal_aa", Pick(TEMPORAL_AA), Text("off"), true, 51),
    // Game MSAA: seeded from the App row, so the launcher's choice also reaches a direct run.sh
    // start (run.py exports it as EXMBO_NO_MSAA; empty is the driver's default, vk_instance.cpp).
    seeded("no_msaa", Pick(NO_MSAA), Text(""), 58),
    ini("object_motion", Flag, Bool(true), false, 2),
    ini("output_res", Pick(OUTPUTS), Text("1920x1080"), false, 4),
    ini(
        "live_resolution",
        Pick(LIVE_RESOLUTION),
        Text("auto"),
        false,
        5,
    ),
];

/// The Ini rows in the order of `INI_DEFAULTS`.
pub fn ini_rows() -> Vec<&'static Setting> {
    let mut rows: Vec<_> = SETTINGS.iter().filter(|s| s.file == File::Ini).collect();
    rows.sort_by_key(|s| s.ini_order);
    rows
}

/// The row of `key`, if the launcher knows it: the App row of a key both files hold (App rows come
/// first), whose `env` the game's environment reads.
pub fn setting(key: &str) -> Option<&'static Setting> {
    SETTINGS.iter().find(|s| s.key == key)
}

/// The Ini row of `key`, if the ini holds it: where the window reads and writes the key.
pub fn ini_setting(key: &str) -> Option<&'static Setting> {
    SETTINGS
        .iter()
        .find(|s| s.key == key && s.file == File::Ini)
}

/// What the runner assumes for the variable `name` when a direct `--run` does not set it.
pub fn run_default(name: &str) -> Option<&'static str> {
    SETTINGS
        .iter()
        .filter_map(|s| s.env)
        .find(|e| e.name == name)
        .map(|e| e.absent)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::core::ini::{INI_DEFAULTS, INI_FLAGS};
    use crate::core::settings::{app_defaults, Settings};
    use crate::ui::persist::SHOWN_INI_KEYS;
    use serde_json::json;

    #[test]
    fn every_key_is_described_once() {
        let mut seen = std::collections::HashSet::new();
        assert!(SETTINGS.iter().all(|s| seen.insert((s.key, s.file))));
        // A key in both files is an Ini row seeded from its App row.
        for row in SETTINGS.iter().filter(|s| s.file == File::Ini) {
            let in_app = SETTINGS
                .iter()
                .any(|s| s.file == File::App && s.key == row.key);
            assert_eq!(in_app, row.seed.is_some(), "{}", row.key);
        }
        let app: Vec<_> = SETTINGS
            .iter()
            .filter(|s| matches!(s.file, File::App) && s.written)
            .map(|s| s.key)
            .collect();
        let defaults = app_defaults(&|_| None);
        assert_eq!(app, defaults.keys().map(String::as_str).collect::<Vec<_>>());
    }

    #[test]
    fn the_table_holds_the_values_of_the_old_defaults() {
        let defaults = app_defaults(&|_| None);
        for (key, value) in &defaults {
            let row = setting(key).unwrap();
            let same = match (row.default, value) {
                (Default::Bool(a), serde_json::Value::Bool(b)) => a == *b,
                (Default::Text(a), serde_json::Value::String(b)) => a == b,
                (Default::Int(a), serde_json::Value::Number(b)) => b.as_i64() == Some(a),
                (Default::Object, serde_json::Value::Object(b)) => b.is_empty(),
                _ => false,
            };
            assert!(same, "{key}");
        }
    }

    #[test]
    fn seeded_ini_rows_name_their_app_key() {
        let seeded: Vec<_> = SETTINGS
            .iter()
            .filter_map(|s| s.seed.map(|seed| (s.key, seed)))
            .collect();
        assert_eq!(
            seeded,
            [
                ("monitor", "monitor"),
                ("hdr", "hdr"),
                ("glyph_style", "glyph_style"),
                ("no_msaa", "no_msaa")
            ]
        );
        for row in SETTINGS.iter().filter(|s| s.seed.is_some()) {
            assert_eq!(row.file, File::Ini, "{}", row.key);
            assert!(row.written, "{}", row.key);
            // The App row stays, as in the Python's APP_DEFAULTS, with the same default.
            let app = setting(row.key).unwrap();
            assert_eq!(app.file, File::App, "{}", row.key);
            assert!(app.written, "{}", row.key);
            assert_eq!(app.default.as_text(), row.default.as_text(), "{}", row.key);
            assert_eq!(ini_setting(row.key).unwrap().seed, row.seed);
        }
        assert!(SETTINGS
            .iter()
            .filter(|s| s.file == File::App)
            .all(|s| s.seed.is_none()));
        assert!(ini_setting("game_dir").is_none());
    }

    #[test]
    fn ini_lists_follow_the_table() {
        let rows: Vec<_> = SETTINGS.iter().filter(|s| s.file == File::Ini).collect();
        assert_eq!(rows.len(), INI_DEFAULTS.len());
        for (key, value) in INI_DEFAULTS.iter() {
            let row = ini_setting(key).unwrap();
            assert_eq!(row.default.as_text(), *value, "{key}");
            assert_eq!(
                matches!(row.kind, Kind::Flag),
                INI_FLAGS.contains(key),
                "{key}"
            );
        }
        let flags = rows.iter().filter(|s| matches!(s.kind, Kind::Flag)).count();
        assert_eq!(flags, INI_FLAGS.len());
        // The Python's INI_DEFAULTS order: the seeded keys follow frames_queued.
        let keys: Vec<_> = INI_DEFAULTS.iter().map(|(key, _)| *key).collect();
        assert_eq!(
            keys[14..19],
            [
                "frames_queued",
                "monitor",
                "hdr",
                "glyph_style",
                "anisotropy"
            ]
        );
        assert_eq!(keys.last(), Some(&"no_msaa"));
        let shown: Vec<_> = rows.iter().filter(|s| s.written).map(|s| s.key).collect();
        assert_eq!(shown, SHOWN_INI_KEYS.iter().copied().collect::<Vec<_>>());
    }

    #[test]
    fn shown_ini_keys_are_the_controls_of_the_window() {
        assert_eq!(SHOWN_INI_KEYS.len(), 32); // Includes GTAO, FSR, MSAA and the effect switches.
        for seeded in ["monitor", "hdr", "glyph_style", "no_msaa"] {
            assert!(SHOWN_INI_KEYS.contains(&seeded), "{seeded}");
        }
        assert!(INI_FLAGS.contains(&"hdr"));
        for shown in ["upscaler", "preset", "frame_generation"] {
            assert!(SHOWN_INI_KEYS.contains(&shown), "{shown}");
        }
        for parked in [
            "object_motion",
            "output_res",
            "live_resolution",
            "frame_generation_frames",
        ] {
            assert!(!SHOWN_INI_KEYS.contains(&parked), "{parked}");
        }
    }

    #[test]
    fn the_unwritten_rows_stay_out_of_a_new_settings_file() {
        for key in ["launcher_effects", "controls_device"] {
            let row = setting(key).unwrap();
            assert!(!row.written, "{key}");
            assert!(!app_defaults(&|_| None).contains_key(key), "{key}");
        }
    }

    #[test]
    fn the_runner_defaults_come_from_the_table() {
        assert_eq!(run_default("EXMBO_MODS_ENABLED"), Some("1"));
        assert_eq!(run_default("EXMBO_STREAM_MEMORY"), Some("cached"));
        // SanctuaryPort: the icon style is exmbo.ini's (run.py), not a variable.
        assert_eq!(run_default("EXMBO_GLYPH_STYLE"), None);
        assert_eq!(run_default("EXMBO_NOT_A_SETTING"), None);
    }

    #[test]
    fn flag_follows_python_truth_and_defaults() {
        let mut s = Settings(serde_json::Map::new());
        assert!(s.flag("mods_enabled")); // default true
        assert!(!s.flag("hdr")); // default false
        for (v, on) in [
            (json!("0"), true),
            (json!("no"), true),
            (json!(2), true),
            (json!("true"), true),
            (json!(""), false),
            (json!(0), false),
            (json!(0.0), false),
            (json!(null), false),
            (json!([]), false),
            (json!({}), false),
            (json!(true), true),
            (json!(false), false),
        ] {
            s.set("hdr", v.clone());
            assert_eq!(s.flag("hdr"), on, "{v}");
        }
    }

    #[test]
    fn text_reads_the_default_of_an_absent_key() {
        let mut s = Settings(serde_json::Map::new());
        assert_eq!(s.text("stream_memory"), "cached");
        assert_eq!(s.text("controls_layout"), CONTROLS_LAYOUT.to_string());
        s.set("stream_memory", json!("host"));
        assert_eq!(s.text("stream_memory"), "host");
    }
}
