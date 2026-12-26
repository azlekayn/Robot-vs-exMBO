//! The environment the game is started with (`EXMBO_*`) and the trophy texts it reads.

use std::ffi::OsStr;

use indexmap::IndexMap;
use serde_json::Value;

use crate::core::catalog::{run_default, setting, Kind};
use crate::core::controls::{control_map, keyboard_map, Kind as ControlKind};
use crate::core::installation::Installation;
use crate::core::options::Choice;
use crate::core::pad_model::MAX_DEADZONE;
use crate::core::paths::Paths;
use crate::core::server::room_code_blocks_auto;
use crate::core::settings::Settings;

/// Reads one environment variable; tests pass a closure over a map instead of the process.
pub type Lookup<'a> = &'a dyn Fn(&str) -> Option<String>;

/// AMD hybrid laptops: this Vulkan layer hides the NVIDIA GPU and the game stays black (#263).
const VULKAN_LAYERS_DISABLE: (&str, &str) = (
    "VK_LOADER_LAYERS_DISABLE",
    "VK_LAYER_AMD_switchable_graphics",
);

/// What the launcher changes in its own environment before anything reads it: on Windows, the AMD
/// switchable-graphics layer is disabled unless the player set the variable. The game and the
/// probes inherit it.
pub fn start_up_environment(env: &mut IndexMap<String, String>, windows: bool) {
    if windows {
        let (key, value) = VULKAN_LAYERS_DISABLE;
        env.entry(key.to_string())
            .or_insert_with(|| value.to_string());
    }
}

fn one_or_zero(on: bool) -> String {
    if on { "1" } else { "0" }.to_string()
}

/// An environment as text, in its order (lossily where it is not Unicode): what the game starts
/// from is the launcher's whole environment, `environment_of(std::env::vars_os())`, as the
/// Python passes `dict(os.environ)`.
pub fn environment_of<K: AsRef<OsStr>, V: AsRef<OsStr>>(
    vars: impl IntoIterator<Item = (K, V)>,
) -> IndexMap<String, String> {
    vars.into_iter()
        .map(|(key, value)| {
            (
                key.as_ref().to_string_lossy().into_owned(),
                value.as_ref().to_string_lossy().into_owned(),
            )
        })
        .collect()
}

/// The `EXMBO_*` name of a catalog row; empty when the row has none (a slip the contract test in
/// `tests/env_contract.rs` catches).
fn var(key: &str) -> &'static str {
    setting(key).and_then(|row| row.env).map_or("", |e| e.name)
}

/// The choices of a Choice row.
fn choices(key: &str) -> &'static [Choice] {
    match setting(key).map(|row| row.kind) {
        Some(Kind::Choice(list)) => list,
        _ => &[],
    }
}

/// `1` or `0` for the flag `key`, always written.
fn put_switch(env: &mut IndexMap<String, String>, settings: &Settings, key: &str) {
    env.insert(var(key).into(), one_or_zero(settings.flag(key)));
}

/// The name LAN play uses when no player name is saved: "Player".
///
/// It used to be the machine's hostname, which every stranger in an online lobby then saw (rc11
/// follow-up, privacy). The player still sets a name in the launcher (Game > Player name).
fn lan_player_name() -> String {
    "Player".to_string()
}

/// This PC's LAN IPv4 address, as the other PCs' games reach it; none when unknown.
fn lan_ip() -> Option<String> {
    let socket = std::net::UdpSocket::bind("0.0.0.0:0").ok()?;
    // A UDP connect sends nothing; it only makes the kernel choose the outgoing interface.
    let _ = socket.connect("1.1.1.1:80");
    match socket.local_addr() {
        Ok(addr) if addr.is_ipv4() && !addr.ip().is_loopback() => Some(addr.ip().to_string()),
        _ => None,
    }
}

/// The LAN IPv4 other PCs can reach this one at, when there is one.
pub fn lan_ipv4() -> Option<String> {
    lan_ip()
}

/// `1` for the flag `key` when it is on, nothing otherwise.
fn put_if_on(env: &mut IndexMap<String, String>, settings: &Settings, key: &str) {
    if settings.flag(key) {
        env.insert(var(key).into(), "1".into());
    }
}

/// `base` (the launcher's own environment) plus everything the game reads from it, and the trophy
/// texts file the game reads with it.
pub fn game_environment(
    settings: &Settings,
    paths: &Paths,
    lang: &str,
    base: &IndexMap<String, String>,
    windows: bool,
) -> IndexMap<String, String> {
    environment(settings, paths, lang, base, windows)
}

/// `game_environment` for a PLAY that uses a discovered LAN server instead of the configured
/// local one. `auto_join` is the `host:port` of that server; it only applies in local mode, and
/// the launch keeps join semantics without the local server's password or status token.
pub fn game_environment_with_auto_join(
    settings: &Settings,
    paths: &Paths,
    lang: &str,
    base: &IndexMap<String, String>,
    windows: bool,
    auto_join: Option<&str>,
) -> IndexMap<String, String> {
    environment_with_auto_join(settings, paths, lang, base, windows, auto_join, None)
}

/// `game_environment_with_auto_join` plus the lobby code the discovered host advertised. The
/// code comes from the reply, not the settings, and is only used when that host is selected.
pub fn game_environment_with_auto_join_code(
    settings: &Settings,
    paths: &Paths,
    lang: &str,
    base: &IndexMap<String, String>,
    windows: bool,
    auto_join: Option<&str>,
    auto_join_code: Option<&str>,
) -> IndexMap<String, String> {
    environment_with_auto_join(
        settings,
        paths,
        lang,
        base,
        windows,
        auto_join,
        auto_join_code,
    )
}

/// The game's environment: pure, it writes no file. The order of the keys is the Python's.
pub fn environment(
    settings: &Settings,
    paths: &Paths,
    lang: &str,
    base: &IndexMap<String, String>,
    windows: bool,
) -> IndexMap<String, String> {
    environment_with_auto_join(settings, paths, lang, base, windows, None, None)
}

fn environment_with_auto_join(
    settings: &Settings,
    paths: &Paths,
    lang: &str,
    base: &IndexMap<String, String>,
    windows: bool,
    auto_join: Option<&str>,
    auto_join_code: Option<&str>,
) -> IndexMap<String, String> {
    let mut env = base.clone();
    // The trophy key is only for the launcher's ESFM extraction; the runtime reads the cache.
    env.shift_remove("EXMBO_TROPHY_KEY");
    env.shift_remove("SANCTUARY_TROPHY_KEY");
    // Two different UPnP switches: EXMBO_UPNP belongs to the host-side gvnet-server mapper, and
    // EXMBO_GAME_UPNP is the game module's own client. The game never maps: write 0 in every
    // mode, even when the player exported EXMBO_UPNP=1 for the server.
    env.shift_remove("EXMBO_UPNP");
    env.shift_remove("SANCTUARY_UPNP");
    env.insert("EXMBO_GAME_UPNP".into(), "0".into());
    env.insert(var("game_dir").into(), settings.get_str("game_dir"));
    env.shift_remove(var("update_dir"));
    let update_dir = settings.get_str("update_dir");
    if !update_dir.is_empty() {
        env.insert(var("update_dir").into(), update_dir.clone());
    }
    // Add-ons installed by the launcher live in `<install_dir>/addcont`; run.py's own roots only
    // cover the default games folder. Pass the real root when it exists. A caller's value (either
    // spelling) wins, like EXMBO_DMEM_MB in run.py; an empty value is unset, as everywhere else.
    let caller_addcont = ["EXMBO_ADDCONT_DIR", "SANCTUARY_ADDCONT_DIR"]
        .iter()
        .any(|key| env.get(*key).is_some_and(|value| !value.is_empty()));
    if !caller_addcont {
        let mut install_dir = crate::core::install_dir::resolve(
            &settings.get_str("install_dir"),
            paths.install_dir_default(),
        );
        if !install_dir.is_absolute()
            && !crate::core::install_dir::is_drive_relative_or_root_relative(&install_dir)
        {
            install_dir = std::env::current_dir().unwrap_or_default().join(install_dir);
        }
        let addcont = install_dir.join("addcont");
        if addcont.is_dir() {
            env.insert(
                "EXMBO_ADDCONT_DIR".into(),
                addcont.to_string_lossy().into_owned(),
            );
        }
    }
    if !windows {
        let backend = settings.text("video_backend");
        if backend == "wayland" || backend == "x11" {
            env.insert("SDL_VIDEO_DRIVER".into(), backend.clone());
            env.insert("SDL_VIDEODRIVER".into(), backend);
        }
        put_switch(&mut env, settings, "gamemode");
        put_switch(&mut env, settings, "mangohud");
    }
    // The launcher's patch selection is the whole list (derived: no 1:1 catalog row).
    let game_dir = settings.get_str("game_dir");
    let installation = Installation::read(&game_dir, &update_dir);
    let (title_id, profile) = (installation.title_id(), installation.profile());
    let chosen = title_id.and_then(|id| settings.get("game_patches")?.get(id)?.as_array());
    if let (Some(_), Some(chosen)) = (profile, chosen) {
        let names: Vec<&str> = chosen.iter().filter_map(Value::as_str).collect();
        env.insert("EXMBO_PATCHES".into(), names.join(";"));
        env.insert("EXMBO_PATCHES_ONLY".into(), "1".into());
    }
    // Resolve an explicit setting and a value inherited from the caller. An inherited
    // EXMBO_USER_DIR from the pre-rename package can point into the old data folder, and the
    // game, net-diag and run.py would keep writing there; `Paths::user_dir` re-homes it under
    // EXMBO_DATA_DIR. When neither exists, leave the key out (run.py then uses data/user).
    let user_dir = settings.get_str("user_dir");
    if !user_dir.is_empty() || env.contains_key(var("user_dir")) {
        let user_dir = paths.user_dir(&user_dir);
        env.insert(
            var("user_dir").into(),
            user_dir.to_string_lossy().into_owned(),
        );
    }
    if !windows {
        env.insert(
            "EXMBO_FSR4_DIR".into(),
            paths.fsr4_folder().to_string_lossy().into_owned(),
        );
    }
    let path_text = |p: std::path::PathBuf| p.to_string_lossy().into_owned();
    env.insert(
        var("mods_dir").into(),
        path_text(paths.mods_dir(&settings.get_str("mods_dir"))),
    );
    env.insert("EXMBO_MODS_CONFIG".into(), path_text(paths.mods_json()));
    env.insert(
        var("music_dir").into(),
        path_text(paths.music_dir(&settings.get_str("music_dir"))),
    );
    put_switch(&mut env, settings, "mods_enabled");
    env.insert(
        var("patches_dir").into(),
        path_text(paths.patches_dir(&settings.get_str("patches_dir"))),
    );
    env.insert(
        "EXMBO_PATCHES_CONFIG".into(),
        path_text(paths.patches_json()),
    );
    env.insert(var("language").into(), settings.get_str("language"));
    // Menu language is independent from the game's text and voice language.
    let ui_language = settings.get_str("ui_language");
    env.insert(
        var("ui_language").into(),
        if ui_language.is_empty() {
            lang.to_string()
        } else {
            ui_language
        },
    );
    // The old Player name (GitHub #23): the runtime names profile 1 with it when it makes the
    // profile list itself; empty keeps "Player".
    let player_name = settings.text("player_name");
    let has_player_name = !player_name.trim().is_empty();
    if has_player_name {
        env.insert(var("player_name").into(), player_name);
    }
    // Game > Players (GitHub #93): always written, so the runtime seats players by controller.
    let pads = crate::core::profiles::pad_records(
        settings
            .get(crate::core::profiles::PADS_KEY)
            .unwrap_or(&serde_json::Value::Null),
    );
    env.insert(
        "EXMBO_PAD_PROFILES".into(),
        crate::core::profiles::pads_env(&pads),
    );
    // On by default (R91), also in a file without the key.
    put_switch(&mut env, settings, "discord_rpc");
    // Connection diagnostics are on by default. An explicit EXMBO_NET_DIAGNOSTICS in the
    // launcher's environment wins, including "0": that is the documented override for a run
    // that must not write a net-diag file. Without one, the Network-page toggle decides.
    let diagnostics = match env.get("EXMBO_NET_DIAGNOSTICS").map(|value| value.trim()) {
        Some("0") => false,
        Some(value) if !value.is_empty() => true,
        _ => settings.flag("net_diagnostics"),
    };
    env.insert("EXMBO_NET_DIAGNOSTICS".into(), one_or_zero(diagnostics));
    // Connection-aware input delay: the launcher always passes `auto` in rc13 (the runtime stores
    // nothing without a transport-supplied class, so LAN play is unchanged). An explicit
    // EXMBO_SMART_DELAY in the launcher's environment wins as written: it is the only override and
    // the documented diagnostic path (`off`/`forced`). A stale `smart_delay` key in an old
    // settings.json is ignored on purpose; the runtime treats any unknown value as off.
    let smart_delay = match env.get("EXMBO_SMART_DELAY").map(|value| value.trim()) {
        Some(value) if !value.is_empty() => value.to_string(),
        _ => "auto".to_string(),
    };
    env.insert("EXMBO_SMART_DELAY".into(), smart_delay);
    // Online play (Game > Online play): a shadNet server and the module's real NP/HTTP answers.
    // Off removes a launcher-owned inherited switch; the other SHADNET_* names are harmless then.
    let online_mode = settings.text("online_mode");
    let configured_mode = ["local", "host", "join", "code", "shadnet"]
        .into_iter()
        .find(|mode| *mode == online_mode)
        .unwrap_or("off");
    // A discovered LAN server fills Join when the player left its address empty. An explicit
    // Join target is never redirected, and a room code disables the automatic choice.
    let requested_auto_join = auto_join
        .map(str::trim)
        .filter(|endpoint| !endpoint.is_empty());
    let join_endpoint = settings.text("online_server");
    let join_endpoint = join_endpoint.trim();
    let auto_join = requested_auto_join.filter(|endpoint| {
        // Automatic discovery fills an empty Join. A host the player explicitly picked on
        // Home is the same endpoint, so its advertised code may still be used; a different
        // typed address is never replaced.
        let selected = join_endpoint.is_empty() || *endpoint == join_endpoint;
        configured_mode == "join" && selected && !room_code_blocks_auto(&settings.text("room_code"))
    });
    let online_mode = if auto_join.is_some() {
        "join"
    } else {
        configured_mode
    };
    if auto_join.is_some() {
        // The local server's secrets do not belong to the selected LAN server.
        env.shift_remove("GVNET_PASSWORD");
        env.shift_remove("GVNET_STATUS_TOKEN");
    }
    // The discovered host's advertised lobby code, never the launcher's local/host code and
    // never a code the player typed for another server. Empty/weak replies fall back to the
    // legacy no-token LAN lobby.
    let auto_join_code = auto_join
        .and(auto_join_code)
        .and_then(crate::core::room_code::normalize)
        .filter(|code| crate::core::room_code::is_strong(code));
    // LAN play is always on. The game's own LAN Battle, the local PSN identity and the local title
    // service are on for every launch; `EXMBO_LAN=0` in the player's environment is the
    // troubleshooting override and leaves the LAN defaults out. Inherited values win.
    let lan_disabled = env
        .get("EXMBO_LAN")
        .is_some_and(|value| value.trim() == "0");
    if lan_disabled {
        env.insert("EXMBO_LAN".into(), "0".into());
        // No inherited local-service switches survive the off switch. The title-service file and
        // slot stay when online play needs them.
        for key in ["EXMBO_NP", "EXMBO_HTTP", "EXMBO_HTTP_ENV"] {
            env.shift_remove(key);
        }
        if online_mode == "off" {
            env.shift_remove("EXMBO_GAME_ENV");
            env.shift_remove("EXMBO_GAME_ENV_TSS_SLOT");
        }
    } else {
        env.insert("EXMBO_LAN".into(), "1".into());
        for (key, value) in [
            ("EXMBO_NP", "lan"),
            ("EXMBO_HTTP", "local"),
            ("EXMBO_HTTP_ENV", "file"),
        ] {
            env.entry(key.to_string())
                .or_insert_with(|| value.to_string());
        }
        // Saved setting > exported value > the neutral "Player" default.
        if !has_player_name
            && env
                .get("EXMBO_PLAYER_NAME")
                .map_or(true, |value| value.trim().is_empty())
        {
            env.insert("EXMBO_PLAYER_NAME".into(), lan_player_name());
        }
        env.entry("EXMBO_GAME_ENV".to_string()).or_insert_with(|| {
            paths
                .port_dir
                .join("data/maxiboost_env.json")
                .to_string_lossy()
                .into_owned()
        });
        // MBON reads the title-service configuration from PSN title storage slot 1. The runtime's
        // own default is now -1 (disabled); this port ships the configuration, so enable it.
        env.entry("EXMBO_GAME_ENV_TSS_SLOT".to_string())
            .or_insert_with(|| "1".to_string());
    }
    if online_mode == "off" {
        env.shift_remove("EXMBO_ONLINE");
        env.shift_remove("EXMBO_ONLINE_MODE");
    } else {
        let player = env
            .get("EXMBO_PLAYER_NAME")
            .map(|value| value.trim().to_string())
            .filter(|value| !value.is_empty())
            .unwrap_or_else(lan_player_name);
        let port = settings
            .text("server_port")
            .trim()
            .parse::<u16>()
            .ok()
            .filter(|port| *port != 0)
            .unwrap_or(31333);
        let server = match online_mode {
            "local" => format!("127.0.0.1:{port}"),
            "host" => match lan_ip() {
                Some(ip) => format!("{ip}:{port}"),
                None => String::new(),
            },
            "code" => settings.text("web_server").trim().to_string(),
            "shadnet" => {
                let address = settings.text("shadnet_server").trim().to_string();
                if address.is_empty() {
                    "127.0.0.1:31313".to_string()
                } else {
                    address
                }
            }
            _ => {
                if let Some(endpoint) = auto_join {
                    endpoint.to_string()
                } else {
                    let address = settings.text("online_server").trim().to_string();
                    let has_port = address.rsplit_once(':').is_some_and(|(_, port)| {
                        !port.is_empty() && port.chars().all(|c| c.is_ascii_digit())
                    });
                    if address.is_empty() {
                        "127.0.0.1:31333".to_string()
                    } else if has_port {
                        address
                    } else if address.contains(':') && !address.starts_with('[') {
                        // An IPv6 literal without a port: bracket it.
                        format!("[{address}]:31333")
                    } else {
                        format!("{address}:31333")
                    }
                }
            }
        };
        // The launcher starts the gvnet-server for local and host mode; the runner must not
        // start a second one. `join` also keeps run.sh/AppRun out of the server branch.
        let managed = matches!(online_mode, "local" | "host");
        env.insert("EXMBO_ONLINE".into(), "1".into());
        env.insert(
            "EXMBO_ONLINE_MODE".into(),
            if managed || online_mode == "code" || online_mode == "shadnet" {
                "join".into()
            } else {
                online_mode.into()
            },
        );
        if managed {
            env.insert("EXMBO_SERVER_MANAGED".into(), "1".into());
        } else {
            env.shift_remove("EXMBO_SERVER_MANAGED");
        }
        env.entry("EXMBO_GAME_ENV_TSS_SLOT".to_string())
            .or_insert_with(|| "1".to_string());
        let npid = if online_mode == "shadnet" {
            let n = settings.text("shadnet_npid");
            if n.trim().is_empty() {
                player
            } else {
                n
            }
        } else {
            player
        };
        // The UI account wins over an inherited value; the local/host identity still follows the
        // player-name precedence above.
        env.insert("EXMBO_SHADNET_NPID".to_string(), npid);
        let password = if auto_join.is_some() {
            // The default shadNet sign-in value, never the local server's configured secret.
            "local".to_string()
        } else if online_mode == "shadnet" {
            settings.text("shadnet_password")
        } else {
            let p = settings.text("server_password");
            if p.is_empty() {
                "local".to_string()
            } else {
                p
            }
        };
        if password.is_empty() {
            env.shift_remove("EXMBO_SHADNET_PASSWORD");
        } else {
            env.insert("EXMBO_SHADNET_PASSWORD".into(), password);
        }
        // Room code = lobby = the game's login token; empty means the public lobby. A real
        // shadNet sign-in token is arbitrary: pass it verbatim (trimmed), never as a room code.
        // Host mode uses the launcher's own 12-character short code from its 0600 codes file, so the
        // LOCAL sign-in is in the same lobby the server registered at startup.
        let code = if online_mode == "shadnet" {
            crate::core::store::clean_secret(&settings.text("shadnet_token"))
        } else if online_mode == "host" {
            crate::core::room_code::ensure_host_code(paths)
                .ok()
                .map(|code| code.canonical().to_string())
        } else if auto_join.is_some() {
            auto_join_code
        } else {
            crate::core::room_code::normalize(&settings.text("room_code"))
                .filter(|code| !code.is_empty())
        };
        if let Some(code) = code {
            env.insert("EXMBO_SHADNET_TOKEN".into(), code);
        } else {
            env.shift_remove("EXMBO_SHADNET_TOKEN");
        }
        // The UI's selected server wins over an inherited EXMBO_SHADNET_SERVER/NPID, so a
        // local/host launch cannot be redirected to a stale remote host.
        if server.is_empty() {
            env.shift_remove("EXMBO_SHADNET_SERVER");
        } else {
            env.insert("EXMBO_SHADNET_SERVER".to_string(), server);
        }
        if online_mode == "host" || online_mode == "join" {
            env.insert("SHADPS4_P2P_PORT".to_string(), "3658".to_string());
        } else {
            env.shift_remove("SHADPS4_P2P_PORT");
        }
    }
    // Always written (#980): the runner copies it into the ini once, as `0` too.
    put_switch(&mut env, settings, "hdr");
    // An empty choice is the game's own default ("Automatic", "Relaxed"): drop the variable,
    // including one inherited from the launcher's environment. A stale EXMBO_NO_MSAA=1 (the
    // issue-65 workaround, exported once in a shell or a desktop file) otherwise kept MSAA off
    // while the launcher showed "Automatic" (#2).
    for key in ["draw_pipe", "readbacks", "no_msaa"] {
        if settings.flag(key) {
            env.insert(var(key).into(), settings.get_str(key));
        } else {
            env.shift_remove(var(key));
        }
    }
    // The saved UI choice wins over inherited diagnostic overrides, including when reverting.
    let stream_memory = settings.text("stream_memory");
    let stream_memory = if choices("stream_memory")
        .iter()
        .any(|choice| choice.value == stream_memory)
    {
        stream_memory
    } else {
        run_default(var("stream_memory")).unwrap_or_default().into()
    };
    env.insert(var("stream_memory").into(), stream_memory);
    // Only ASCII digits: the game cannot read the other Unicode digits.
    let digits = |text: &str| !text.is_empty() && text.chars().all(|c| c.is_ascii_digit());
    let gpu_id = settings.get_str("gpu_id");
    env.shift_remove(var("gpu_id"));
    if digits(&gpu_id) {
        env.insert(var("gpu_id").into(), gpu_id);
    }
    // The monitor index the probe enumerated; an empty choice is the primary display.
    let monitor = settings.get_str("monitor");
    env.shift_remove(var("monitor"));
    if digits(&monitor) {
        env.insert(var("monitor").into(), monitor);
    }
    for key in [
        "background_warmup",
        "parallel_warmup",
        "pipeline_binary_cache",
        "perf_diag",
        "partial_height_views",
        "disk_shaders",
        "shader_prefetch",
        "shader_notes",
    ] {
        put_switch(&mut env, settings, key);
    }
    for key in [
        "frame_stats",
        "gpu_profile",
        "vk_validation",
        "frame_capture_key",
    ] {
        put_if_on(&mut env, settings, key);
    }
    // The key and pad maps are derived from the saved bindings (no 1:1 catalog row).
    let no_controls = Value::Object(serde_json::Map::new());
    let controls = settings.get("controls").unwrap_or(&no_controls);
    let value = keyboard_map(controls);
    if !value.is_empty() {
        env.insert("EXMBO_KEY_MAP".into(), value);
    }
    let value = control_map(controls, ControlKind::Pad);
    if !value.is_empty() {
        env.insert("EXMBO_PAD_MAP".into(), value);
    }
    // 0 is the game's own stick, so only a real dead zone is sent.
    for (key, name) in [
        ("deadzone_left", "EXMBO_DEADZONE_LEFT"),
        ("deadzone_right", "EXMBO_DEADZONE_RIGHT"),
    ] {
        env.shift_remove(name);
        let percent = settings.get(key).and_then(Value::as_u64).unwrap_or(0);
        if percent > 0 && percent <= u64::from(MAX_DEADZONE) {
            env.insert(name.into(), percent.to_string());
        }
    }
    // A saved value that is not a choice, or is the runner's own default, is left out.
    let put_choice = |env: &mut IndexMap<String, String>, key: &str| {
        let name = var(key);
        let value = settings.get_str(key);
        env.shift_remove(name);
        let listed = choices(key).iter().any(|choice| choice.value == value);
        if listed && run_default(name) != Some(value.as_str()) {
            env.insert(name.into(), value);
        }
    };
    // SanctuaryPort: the button icon style lives in exmbo.ini (glyph_style, Controls page),
    // which run.py reads; the old launcher setting would override a newer choice.
    // Menu confirmation (Controls, "Menu confirmation") is exmbo.ini's `menu_confirm_swap` the
    // same way: run.py derives EXMBO_MENU_CONFIRM_SWAP from that row, so the launcher must send
    // nothing. A settings.json copy (legacy or migrated; Controls writes only the ini) would
    // arrive as the caller's own value and shadow the choice the player just made (#2: the UI
    // showed Circle while the game still answered Cross). Inherited values are dropped too, so a
    // stale export cannot outlive the saved choice; a value the player exports for run.py itself
    // still wins there.
    let _ = &put_choice;
    env.shift_remove("EXMBO_GLYPH_STYLE");
    env.shift_remove("EXMBO_MENU_CONFIRM_SWAP");
    env.shift_remove("EXMBO_MENU_CONFIRM");
    env.insert("PYTHONUNBUFFERED".into(), "1".into());
    env.insert("PYTHONIOENCODING".into(), "utf-8".into());
    env
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::core::settings::app_defaults;
    use serde_json::json;

    fn variables(pairs: &[(&str, &str)]) -> IndexMap<String, String> {
        pairs
            .iter()
            .map(|(key, value)| (key.to_string(), value.to_string()))
            .collect()
    }

    #[test]
    fn a_dead_zone_is_sent_only_when_it_is_set_and_sane() {
        let dir = tempfile::tempdir().unwrap();
        let mut settings = Settings(app_defaults(&|_| None));
        let paths = Paths::from_env(dir.path(), &|_| None);
        let run =
            |settings: &Settings| game_environment(settings, &paths, "en", &IndexMap::new(), true);
        let env = run(&settings);
        assert!(!env.contains_key("EXMBO_DEADZONE_LEFT"));
        assert!(!env.contains_key("EXMBO_DEADZONE_RIGHT"));
        settings.set("deadzone_left", json!(12));
        settings.set("deadzone_right", json!(99));
        let env = run(&settings);
        assert_eq!(env["EXMBO_DEADZONE_LEFT"], "12");
        assert!(!env.contains_key("EXMBO_DEADZONE_RIGHT"));
    }

    #[test]
    fn windows_hides_the_amd_switchable_layer() {
        let mut env = variables(&[]);
        start_up_environment(&mut env, true);
        assert_eq!(
            env.get("VK_LOADER_LAYERS_DISABLE").map(String::as_str),
            Some("VK_LAYER_AMD_switchable_graphics")
        );
        let mut env = IndexMap::new();
        start_up_environment(&mut env, false);
        assert!(!env.contains_key("VK_LOADER_LAYERS_DISABLE"));
    }

    #[test]
    fn a_value_set_by_the_player_is_kept() {
        let mut env = variables(&[("VK_LOADER_LAYERS_DISABLE", "VK_LAYER_custom")]);
        start_up_environment(&mut env, true);
        assert_eq!(env["VK_LOADER_LAYERS_DISABLE"], "VK_LAYER_custom");
    }

    #[test]
    fn the_game_starts_from_the_whole_environment() {
        // Python `dict(os.environ)`: the variables a bundle sets for itself are passed too (a
        // newer Mesa through LD_LIBRARY_PATH reaches the game).
        let pairs = [
            ("LD_LIBRARY_PATH", "/opt/mesa"),
            ("PYTHONPATH", "/py"),
            ("TCL_LIBRARY", "/tcl"),
            ("PATH", "/bin"),
        ];
        let env = environment_of(pairs);
        assert_eq!(env, variables(&pairs));
    }

    #[test]
    fn trophy_keys_are_not_inherited_by_the_game() {
        let (settings, paths, _dir) = setup(json!({}));
        let inherited = base(&[
            ("EXMBO_TROPHY_KEY", "00112233445566778899aabbccddeeff"),
            ("SANCTUARY_TROPHY_KEY", "ffeeddccbbaa99887766554433221100"),
        ]);
        let env = game_environment(&settings, &paths, "en", &inherited, true);
        assert!(!env.contains_key("EXMBO_TROPHY_KEY"));
        assert!(!env.contains_key("SANCTUARY_TROPHY_KEY"));
    }

    #[test]
    fn the_game_gets_the_vulkan_layer_setting() {
        let (settings, paths, _dir) = setup(json!({}));
        let mut base = IndexMap::new();
        start_up_environment(&mut base, true);
        let env = game_environment(&settings, &paths, "en", &base, true);
        assert_eq!(
            env.get("VK_LOADER_LAYERS_DISABLE").map(String::as_str),
            Some("VK_LAYER_AMD_switchable_graphics")
        );
    }

    fn setup(edits: Value) -> (Settings, Paths, tempfile::TempDir) {
        let dir = tempfile::tempdir().unwrap();
        let data = dir.path().to_string_lossy().into_owned();
        let env = move |key: &str| (key == "EXMBO_DATA_DIR").then(|| data.clone());
        let paths = Paths::from_env(dir.path(), &env);
        let mut settings = Settings(app_defaults(&|_| None));
        if let Value::Object(map) = edits {
            for (key, value) in map {
                settings.set(&key, value);
            }
        }
        (settings, paths, dir)
    }

    fn base(pairs: &[(&str, &str)]) -> IndexMap<String, String> {
        pairs
            .iter()
            .map(|(k, v)| (k.to_string(), v.to_string()))
            .collect()
    }

    #[test]
    fn automatic_choices_drop_an_inherited_switch() {
        // #2: a stale EXMBO_NO_MSAA=1 (the issue-65 workaround, exported once) kept the game's
        // MSAA off while the launcher showed "Automatic".
        let (settings, paths, _dir) = setup(json!({"no_msaa": "", "readbacks": "", "draw_pipe": ""}));
        let inherited = base(&[
            ("EXMBO_NO_MSAA", "1"),
            ("EXMBO_READBACKS", "0"),
            ("EXMBO_DRAW_PIPE", "0"),
        ]);
        let env = game_environment(&settings, &paths, "en", &inherited, true);
        assert!(!env.contains_key("EXMBO_NO_MSAA"));
        assert!(!env.contains_key("EXMBO_READBACKS"));
        assert!(!env.contains_key("EXMBO_DRAW_PIPE"));

        let (settings, paths, _dir) =
            setup(json!({"no_msaa": "0", "readbacks": "2", "draw_pipe": "1"}));
        let env = game_environment(&settings, &paths, "en", &inherited, true);
        assert_eq!(env["EXMBO_NO_MSAA"], "0");
        assert_eq!(env["EXMBO_READBACKS"], "2");
        assert_eq!(env["EXMBO_DRAW_PIPE"], "1");
    }

    #[test]
    fn inherited_gpu_id_and_monitor_are_dropped_when_not_digits() {
        let (settings, paths, _dir) = setup(json!({"gpu_id": "abc", "monitor": "-1"}));
        let inherited = base(&[("EXMBO_GPU_ID", "7"), ("EXMBO_MONITOR", "3")]);
        let env = game_environment(&settings, &paths, "en", &inherited, true);
        assert!(!env.contains_key("EXMBO_GPU_ID"));
        assert!(!env.contains_key("EXMBO_MONITOR"));

        let (settings, paths, _dir) = setup(json!({"gpu_id": "2", "monitor": "1"}));
        let env = game_environment(&settings, &paths, "en", &inherited, true);
        assert_eq!(env["EXMBO_GPU_ID"], "2");
        assert_eq!(env["EXMBO_MONITOR"], "1");
    }

    #[test]
    fn discord_rich_presence_is_on_by_default() {
        // R91: the default turns it on, and a file without the key (an older launcher's) too.
        let (settings, paths, _dir) = setup(json!({}));
        let env = game_environment(&settings, &paths, "en", &IndexMap::new(), true);
        assert_eq!(env["EXMBO_DISCORD"], "1");
        let mut without = settings.clone();
        without.0.shift_remove("discord_rpc");
        let env = game_environment(&without, &paths, "en", &IndexMap::new(), true);
        assert_eq!(env["EXMBO_DISCORD"], "1");
        let (off, paths, _dir) = setup(json!({"discord_rpc": false}));
        let env = game_environment(&off, &paths, "en", &IndexMap::new(), true);
        assert_eq!(env["EXMBO_DISCORD"], "0");
    }

    #[test]
    fn every_controller_gets_its_profile() {
        // #93: written even with none, so every controller asks; one with a profile plays it.
        let (settings, paths, _dir) = setup(json!({}));
        let env = game_environment(&settings, &paths, "en", &IndexMap::new(), true);
        assert_eq!(env["EXMBO_PAD_PROFILES"], "");
        let (chosen, paths, _dir) = setup(json!({"pad_profiles": {
            "serial:S1": {"name": "DualSense", "guid": "g1", "serial": "S1", "path": "/dev/a", "profile": "3"},
            "path:/dev/b": {"name": "Xbox", "guid": "g2", "path": "/dev/b", "profile": "ask"},
            "keyboard": {"name": "Keyboard and mouse", "guid": "keyboard", "profile": "1"}
        }}));
        let env = game_environment(&chosen, &paths, "en", &IndexMap::new(), true);
        assert_eq!(
            env["EXMBO_PAD_PROFILES"],
            "3\tg1\tS1\t/dev/a\n1\tkeyboard\t\t"
        );
    }

    #[test]
    fn the_player_name_reaches_the_game() {
        let (settings, paths, _dir) = setup(json!({"player_name": "Stavros"}));
        let env = game_environment(&settings, &paths, "en", &IndexMap::new(), true);
        assert_eq!(env["EXMBO_PLAYER_NAME"], "Stavros");
        // A blank name with LAN play on falls back to "Player", never the machine's hostname
        // (a stranger in the lobby could read it) and never empty.
        let (empty, paths, _dir) = setup(json!({"player_name": "  "}));
        let env = game_environment(&empty, &paths, "en", &IndexMap::new(), true);
        assert_eq!(env["EXMBO_PLAYER_NAME"], "Player");
    }

    #[test]
    fn lan_is_always_on_unless_env_disables_it() {
        // On for every launch, also in a file without the key.
        let (settings, paths, _dir) = setup(json!({}));
        let env = game_environment(&settings, &paths, "en", &IndexMap::new(), true);
        assert_eq!(env["EXMBO_LAN"], "1");
        // On also brings the local sign-in, the local title service and its data file.
        assert_eq!(env["EXMBO_NP"], "lan");
        assert_eq!(env["EXMBO_HTTP"], "local");
        assert_eq!(env["EXMBO_HTTP_ENV"], "file");
        assert_eq!(env["EXMBO_PLAYER_NAME"], "Player");
        assert!(env["EXMBO_GAME_ENV"].ends_with("data/maxiboost_env.json"));
        assert_eq!(env["EXMBO_GAME_ENV_TSS_SLOT"], "1");
        // An inherited EXMBO_LAN=0 (troubleshooting) wins and adds none of the LAN keys.
        let inherited = base(&[("EXMBO_LAN", "0")]);
        let env = game_environment(&settings, &paths, "en", &inherited, true);
        assert_eq!(env["EXMBO_LAN"], "0");
        for key in ["EXMBO_NP", "EXMBO_HTTP", "EXMBO_HTTP_ENV"] {
            assert!(!env.contains_key(key), "{key}");
        }
        // Inherited LAN keys do not survive the off switch either.
        let inherited = base(&[
            ("EXMBO_LAN", "0"),
            ("EXMBO_NP", "lan"),
            ("EXMBO_HTTP", "local"),
            ("EXMBO_HTTP_ENV", "file"),
            ("EXMBO_GAME_ENV", "/tmp/env.json"),
            ("EXMBO_GAME_ENV_TSS_SLOT", "1"),
        ]);
        let env = game_environment(&settings, &paths, "en", &inherited, true);
        for key in [
            "EXMBO_NP",
            "EXMBO_HTTP",
            "EXMBO_HTTP_ENV",
            "EXMBO_GAME_ENV",
            "EXMBO_GAME_ENV_TSS_SLOT",
        ] {
            assert!(!env.contains_key(key), "{key}");
        }
        // A file's old lan_play=false no longer turns LAN off.
        let (old, paths, _dir) = setup(json!({"lan_play": false}));
        let env = game_environment(&old, &paths, "en", &IndexMap::new(), true);
        assert_eq!(env["EXMBO_LAN"], "1");
    }

    #[test]
    fn lan_play_keeps_an_exported_identity_and_config() {
        // The three variables the Deck wrapper set by hand: the player's own value wins.
        let base = variables(&[
            ("EXMBO_NP", "custom"),
            ("EXMBO_HTTP", "remote"),
            ("EXMBO_HTTP_ENV", "11"),
            ("EXMBO_GAME_ENV", "/tmp/env.json"),
        ]);
        let (settings, paths, _dir) = setup(json!({"player_name": "Stavros"}));
        let env = game_environment(&settings, &paths, "en", &base, true);
        assert_eq!(env["EXMBO_NP"], "custom");
        assert_eq!(env["EXMBO_HTTP"], "remote");
        assert_eq!(env["EXMBO_HTTP_ENV"], "11");
        assert_eq!(env["EXMBO_GAME_ENV"], "/tmp/env.json");
        // The saved name wins over the neutral default.
        assert_eq!(env["EXMBO_PLAYER_NAME"], "Stavros");
    }

    #[test]
    fn an_exported_player_name_wins_over_the_default() {
        let inherited = base(&[("EXMBO_PLAYER_NAME", "Custom")]);
        let (settings, paths, _dir) = setup(json!({"player_name": "  "}));
        let env = game_environment(&settings, &paths, "en", &inherited, true);
        assert_eq!(env["EXMBO_PLAYER_NAME"], "Custom");
        // The saved name still wins over the exported one.
        let (saved, paths, _dir) = setup(json!({"player_name": "Stavros"}));
        let env = game_environment(&saved, &paths, "en", &inherited, true);
        assert_eq!(env["EXMBO_PLAYER_NAME"], "Stavros");
    }

    #[test]
    fn online_modes_write_the_shadnet_environment() {
        let (local, paths, _dir) = setup(json!({"online_mode": "local"}));
        let env = game_environment(&local, &paths, "en", &IndexMap::new(), true);
        assert_eq!(env["EXMBO_ONLINE"], "1");
        // The launcher supervises local and host play, so the runner sees join and no second
        // server is started.
        assert_eq!(env["EXMBO_ONLINE_MODE"], "join");
        assert_eq!(env["EXMBO_SERVER_MANAGED"], "1");
        assert_eq!(env["EXMBO_SHADNET_SERVER"], "127.0.0.1:31333");
        assert_eq!(env["EXMBO_SHADNET_PASSWORD"], "local");
        assert_eq!(env["EXMBO_GAME_UPNP"], "0");
        assert!(!env.contains_key("EXMBO_UPNP"));
        assert!(!env["EXMBO_SHADNET_NPID"].trim().is_empty());
        assert!(!env.contains_key("SHADPS4_P2P_PORT"));
        // Join appends the default port and pins the P2P port.
        let (join, paths, _dir) = setup(json!({
            "online_mode": "join", "online_server": "192.168.1.20"
        }));
        let env = game_environment(&join, &paths, "en", &IndexMap::new(), true);
        assert_eq!(env["EXMBO_SHADNET_SERVER"], "192.168.1.20:31333");
        assert_eq!(env["SHADPS4_P2P_PORT"], "3658");
        let (join, paths, _dir) = setup(json!({
            "online_mode": "join", "online_server": "host:40000"
        }));
        let env = game_environment(&join, &paths, "en", &IndexMap::new(), true);
        assert_eq!(env["EXMBO_SHADNET_SERVER"], "host:40000");
        // Host advertises this PC's LAN address; the exact address depends on the machine.
        let (host, paths, _dir) = setup(json!({"online_mode": "host"}));
        let env = game_environment(&host, &paths, "en", &IndexMap::new(), true);
        assert!(env["EXMBO_SHADNET_SERVER"].ends_with(":31333"));
        assert_eq!(env["EXMBO_ONLINE_MODE"], "join");
        assert_eq!(env["EXMBO_SERVER_MANAGED"], "1");
        assert_eq!(env["SHADPS4_P2P_PORT"], "3658");
        let host_code = match crate::core::room_code::read_host_code(&paths) {
            Ok(Some(code)) => code,
            _ => panic!("host code file"),
        };
        assert_eq!(env["EXMBO_SHADNET_TOKEN"], host_code.canonical());
        assert_eq!(
            host_code.canonical().len(),
            crate::core::room_code::SHORT_CODE_CHARS
        );
        let hits: Vec<_> = env
            .iter()
            .filter(|(_, value)| value.contains(host_code.canonical()))
            .map(|(key, _)| key.as_str())
            .collect();
        assert_eq!(hits, ["EXMBO_SHADNET_TOKEN"]);
        // A stale code from another mode never replaces the host's own code.
        let (stale, paths, _dir) = setup(json!({
            "online_mode": "host", "room_code": "abcd-efgh"
        }));
        let env = game_environment(&stale, &paths, "en", &IndexMap::new(), true);
        let host_code = match crate::core::room_code::read_host_code(&paths) {
            Ok(Some(code)) => code,
            _ => panic!("host code file"),
        };
        assert_eq!(env["EXMBO_SHADNET_TOKEN"], host_code.canonical());
        assert_ne!(env["EXMBO_SHADNET_TOKEN"], "ABCDEFGH");
        // A grouped internet code is normalized for the join token.
        let (grouped, paths, _dir) = setup(json!({
            "online_mode": "code", "web_server": "match.example:31333",
            "room_code": " abcd-efgh ijkl-mnop "
        }));
        let env = game_environment(&grouped, &paths, "en", &IndexMap::new(), true);
        assert_eq!(env["EXMBO_SHADNET_TOKEN"], "ABCDEFGHIJKLMNOP");
        let (code, paths, _dir) = setup(json!({
            "online_mode": "code", "web_server": "match.example:31333", "room_code": "abcd-efgh"
        }));
        let env = game_environment(&code, &paths, "en", &IndexMap::new(), true);
        assert_eq!(env["EXMBO_ONLINE_MODE"], "join");
        assert!(!env.contains_key("EXMBO_SERVER_MANAGED"));
        assert_eq!(env["EXMBO_SHADNET_SERVER"], "match.example:31333");
        assert_eq!(env["EXMBO_SHADNET_TOKEN"], "ABCDEFGH");
        assert!(!env.contains_key("SHADPS4_P2P_PORT"));
        // shadNet: the real matching server and account; no managed server, no pinned P2P port.
        let (shad, paths, _dir) = setup(json!({
            "online_mode": "shadnet",
            "shadnet_server": "shad.example:31313",
            "shadnet_npid": "pilot",
            "shadnet_password": "secret",
            "shadnet_token": "oil"
        }));
        let env = game_environment(&shad, &paths, "en", &IndexMap::new(), true);
        assert_eq!(env["EXMBO_ONLINE_MODE"], "join");
        assert!(!env.contains_key("EXMBO_SERVER_MANAGED"));
        assert_eq!(env["EXMBO_SHADNET_SERVER"], "shad.example:31313");
        assert_eq!(env["EXMBO_SHADNET_NPID"], "pilot");
        assert_eq!(env["EXMBO_SHADNET_PASSWORD"], "secret");
        assert_eq!(env["EXMBO_SHADNET_TOKEN"], "oil");
        assert!(!env.contains_key("SHADPS4_P2P_PORT"));
        // Off leaves the launcher's online switch out.
        let (off, paths, _dir) = setup(json!({"online_mode": "off"}));
        let base = variables(&[("EXMBO_ONLINE", "1")]);
        let env = game_environment(&off, &paths, "en", &base, true);
        assert!(!env.contains_key("EXMBO_ONLINE"));
        assert!(!env.contains_key("EXMBO_ONLINE_MODE"));
    }

    #[test]
    fn an_automatic_lan_join_uses_join_semantics_and_keeps_local_secrets_out() {
        let (settings, paths, _dir) = setup(json!({
            "online_mode": "join",
            "online_server": "",
            "server_password": "local-secret",
            "server_status_token": "status-secret",
            "room_code": "",
            "server_port": 31333
        }));
        let base = base(&[
            ("GVNET_PASSWORD", "host-secret"),
            ("GVNET_STATUS_TOKEN", "host-token"),
            ("EXMBO_SHADNET_PASSWORD", "inherited-secret"),
        ]);
        let env = game_environment_with_auto_join(
            &settings,
            &paths,
            "en",
            &base,
            true,
            Some("192.168.1.10:31333"),
        );
        assert_eq!(env["EXMBO_ONLINE"], "1");
        assert_eq!(env["EXMBO_ONLINE_MODE"], "join");
        assert_eq!(env["EXMBO_SHADNET_SERVER"], "192.168.1.10:31333");
        assert!(!env.contains_key("EXMBO_SERVER_MANAGED"));
        assert_eq!(env["EXMBO_SHADNET_PASSWORD"], "local");
        assert!(!env.contains_key("GVNET_PASSWORD"));
        assert!(!env.contains_key("GVNET_STATUS_TOKEN"));
        // A host that advertised no code keeps the legacy no-token LAN lobby.
        assert!(!env.contains_key("EXMBO_SHADNET_TOKEN"));
        for value in env.values() {
            assert!(!value.contains("local-secret"), "{value}");
            assert!(!value.contains("status-secret"), "{value}");
            assert!(!value.contains("host-secret"), "{value}");
            assert!(!value.contains("host-token"), "{value}");
        }
        // The discovered host's code becomes the lobby token; it is not persisted or put in any
        // other environment value.
        let env = game_environment_with_auto_join_code(
            &settings,
            &paths,
            "en",
            &IndexMap::new(),
            true,
            Some("192.168.1.10:31333"),
            Some("abcd-efgh-jklm-npqr"),
        );
        assert_eq!(env["EXMBO_SHADNET_SERVER"], "192.168.1.10:31333");
        assert_eq!(env["EXMBO_SHADNET_TOKEN"], "ABCDEFGHJKLMNPQR");
        let hits: Vec<_> = env
            .iter()
            .filter(|(_, value)| value.contains("ABCDEFGHJKLMNPQR"))
            .map(|(key, _)| key.as_str())
            .collect();
        assert_eq!(hits, ["EXMBO_SHADNET_TOKEN"]);
        assert!(settings.text("room_code").is_empty());
        // An explicit Join is never redirected by a discovered host.
        let (join, paths, _dir) = setup(json!({
            "online_mode": "join",
            "online_server": "explicit.example:40000"
        }));
        let env = game_environment_with_auto_join(
            &join,
            &paths,
            "en",
            &IndexMap::new(),
            true,
            Some("192.168.1.10:31333"),
        );
        assert_eq!(env["EXMBO_SHADNET_SERVER"], "explicit.example:40000");
        // An empty Join address is where discovery may fill in the host and its code.
        let (selected, paths, _dir) = setup(json!({
            "online_mode": "join",
            "online_server": ""
        }));
        let env = game_environment_with_auto_join_code(
            &selected,
            &paths,
            "en",
            &IndexMap::new(),
            true,
            Some("192.168.1.10:31333"),
            Some("abcd-efgh-jklm-npqr"),
        );
        assert_eq!(env["EXMBO_SHADNET_SERVER"], "192.168.1.10:31333");
        assert_eq!(env["EXMBO_SHADNET_TOKEN"], "ABCDEFGHJKLMNPQR");
        // A room code also refuses the discovered endpoint by itself, even if a caller passes one.
        let (coded, paths, _dir) = setup(json!({
            "online_mode": "local",
            "online_server": "stale.example:31333",
            "room_code": "abcd-efgh",
            "server_port": 31333
        }));
        let env = game_environment_with_auto_join(
            &coded,
            &paths,
            "en",
            &IndexMap::new(),
            true,
            Some("192.168.1.10:31333"),
        );
        assert_eq!(env["EXMBO_SHADNET_SERVER"], "127.0.0.1:31333");
        assert_eq!(env["EXMBO_SERVER_MANAGED"], "1");
        assert_eq!(env["EXMBO_SHADNET_TOKEN"], "ABCDEFGH");
        assert!(!env.values().any(|value| value.contains("192.168.1.10")));
    }

    #[test]
    fn the_ui_server_and_account_win_over_inherited_values() {
        let base = variables(&[
            ("EXMBO_SHADNET_SERVER", "stale.example:31313"),
            ("EXMBO_SHADNET_NPID", "stale-pilot"),
            ("SHADPS4_P2P_PORT", "9999"),
        ]);
        let (local, paths, _dir) = setup(json!({
            "online_mode": "local",
            "server_port": 40000,
            "player_name": "Stavros"
        }));
        let env = game_environment(&local, &paths, "en", &base, true);
        assert_eq!(env["EXMBO_SHADNET_SERVER"], "127.0.0.1:40000");
        assert_eq!(env["EXMBO_SHADNET_NPID"], "Stavros");
        assert!(!env.contains_key("SHADPS4_P2P_PORT"));

        let (join, paths, _dir) = setup(json!({
            "online_mode": "join",
            "online_server": "192.168.1.20:40000",
            "player_name": "Stavros"
        }));
        let env = game_environment(&join, &paths, "en", &base, true);
        assert_eq!(env["EXMBO_SHADNET_SERVER"], "192.168.1.20:40000");
        assert_eq!(env["EXMBO_SHADNET_NPID"], "Stavros");
        assert_eq!(env["SHADPS4_P2P_PORT"], "3658");
    }

    #[test]
    fn shader_notes_are_off_without_a_saved_choice() {
        let (settings, paths, _dir) = setup(json!({}));
        assert_eq!(settings.get("shader_notes"), Some(&json!(false)));
        let mut without = settings.clone();
        without.0.shift_remove("shader_notes");
        let env = game_environment(&without, &paths, "en", &IndexMap::new(), true);
        assert_eq!(env["EXMBO_SHADER_NOTES"], "0");
    }

    #[test]
    fn saved_shader_notes_choice_is_preserved() {
        for enabled in [true, false] {
            let dir = tempfile::tempdir().unwrap();
            let data = dir.path().to_string_lossy().into_owned();
            let env = move |key: &str| (key == "EXMBO_DATA_DIR").then(|| data.clone());
            let paths = Paths::from_env(dir.path(), &env);
            std::fs::write(
                dir.path().join("settings.json"),
                format!(r#"{{"shader_notes": {enabled}}}"#),
            )
            .unwrap();
            let settings = crate::core::settings::load_app_settings(&paths);
            assert_eq!(settings.get("shader_notes"), Some(&json!(enabled)));
            let env = game_environment(&settings, &paths, "en", &IndexMap::new(), true);
            assert_eq!(env["EXMBO_SHADER_NOTES"], if enabled { "1" } else { "0" });
        }
    }

    #[test]
    fn shader_cache_switches_reach_the_game() {
        let (settings, paths, _dir) = setup(json!({}));
        let env = game_environment(&settings, &paths, "en", &IndexMap::new(), true);
        assert_eq!(
            (
                env["EXMBO_DISK_SHADERS"].as_str(),
                env["EXMBO_SHADER_PREFETCH"].as_str(),
                env["EXMBO_SHADER_NOTES"].as_str()
            ),
            ("1", "1", "0")
        );
        // In the Python's order: right after the screen effects switch.
        let keys: Vec<&str> = env.keys().map(String::as_str).collect();
        let at = keys
            .iter()
            .position(|key| *key == "EXMBO_PARTIAL_HEIGHT_VIEWS")
            .unwrap();
        assert_eq!(
            &keys[at + 1..at + 4],
            [
                "EXMBO_DISK_SHADERS",
                "EXMBO_SHADER_PREFETCH",
                "EXMBO_SHADER_NOTES"
            ]
        );
        let (off, paths, _dir) = setup(json!({
            "disk_shaders": false, "shader_prefetch": false, "shader_notes": false
        }));
        let env = game_environment(&off, &paths, "en", &IndexMap::new(), true);
        assert_eq!(
            (
                env["EXMBO_DISK_SHADERS"].as_str(),
                env["EXMBO_SHADER_PREFETCH"].as_str(),
                env["EXMBO_SHADER_NOTES"].as_str()
            ),
            ("0", "0", "0")
        );
    }

    #[test]
    fn stream_memory_falls_back_to_cached() {
        let (settings, paths, _dir) = setup(json!({"stream_memory": "weird"}));
        let inherited = base(&[("EXMBO_STREAM_MEMORY", "device")]);
        let env = game_environment(&settings, &paths, "en", &inherited, true);
        assert_eq!(env["EXMBO_STREAM_MEMORY"], "cached");
        let (settings, paths, _dir) = setup(json!({"stream_memory": "host"}));
        let env = game_environment(&settings, &paths, "en", &inherited, true);
        assert_eq!(env["EXMBO_STREAM_MEMORY"], "host");
    }

    #[test]
    fn alternative_keys_reach_the_key_map() {
        let (settings, paths, _dir) = setup(json!({"controls": {
            "key": {"circle": "Left Ctrl"},
            "key_alt": {"cross": "K", "circle": "L", "square": "J", "triangle": "I"}
        }}));
        let env = game_environment(&settings, &paths, "en", &IndexMap::new(), true);
        assert!(
            env["EXMBO_KEY_MAP"].contains("cross=J|K,circle=Left Ctrl|L,square=I|J,triangle=O|I")
        );
        // Without alternatives the map has no `|`, and the gamepad map never has one.
        let (plain, paths, _dir) = setup(json!({}));
        let env = game_environment(&plain, &paths, "en", &IndexMap::new(), true);
        assert!(!env.contains_key("EXMBO_KEY_MAP"));
        assert!(!env.contains_key("EXMBO_PAD_MAP"));
    }

    #[test]
    fn both_alternatives_reach_the_key_map() {
        let (settings, paths, _dir) = setup(json!({"controls": {
            "key": {"circle": "Left Ctrl"},
            "key_alt": {"cross": "9", "circle": "0", "square": "7", "triangle": "8"},
            "key_alt2": {"cross": "Keypad 2", "circle": "Keypad 6", "square": "Keypad 4", "triangle": "Keypad 8"}
        }}));
        let env = game_environment(&settings, &paths, "en", &IndexMap::new(), true);
        assert!(env["EXMBO_KEY_MAP"].contains(
            "cross=J|9|Keypad 2,circle=Left Ctrl|0|Keypad 6,square=I|7|Keypad 4,triangle=O|8|Keypad 8"
        ));
    }

    #[test]
    fn every_button_with_two_alternatives_reaches_the_key_map() {
        let rows = crate::core::controls::table_rows(crate::core::controls::Kind::Key);
        let alternatives: serde_json::Map<String, Value> = rows
            .iter()
            .map(|row| (row.button.to_string(), json!("Keypad Enter")))
            .collect();
        let second: serde_json::Map<String, Value> = rows
            .into_iter()
            .map(|row| (row.button.to_string(), json!("Keypad Period")))
            .collect();
        let keys: serde_json::Map<String, Value> =
            crate::core::controls::table_rows(crate::core::controls::Kind::Key)
                .into_iter()
                .map(|row| (row.button.to_string(), json!("Mouse Forward")))
                .collect();
        let (settings, paths, _dir) = setup(json!({
            "controls": {"key": keys, "key_alt": alternatives, "key_alt2": second}
        }));
        let env = game_environment(&settings, &paths, "en", &IndexMap::new(), true);
        let bound: Vec<&str> = env["EXMBO_KEY_MAP"]
            .split(',')
            .filter(|entry| entry.contains("Mouse Forward"))
            .collect();
        assert!(!bound.is_empty());
        assert!(
            bound
                .iter()
                .all(|entry| entry.ends_with("|Keypad Enter|Keypad Period")),
            "{bound:?}"
        );
    }

    #[test]
    fn game_environment_honors_inherited_spartan_user_dir() {
        let dir = tempfile::tempdir().unwrap();
        let user_folder = dir.path().join("inherited_user");
        let user_str = user_folder.to_string_lossy().into_owned();
        let user_clone = user_str.clone();
        let env_fn = move |key: &str| (key == "EXMBO_USER_DIR").then(|| user_clone.clone());
        let paths = Paths::from_env(dir.path(), &env_fn);
        let settings = Settings(app_defaults(&|_| None));
        let inherited = base(&[("EXMBO_USER_DIR", &user_str)]);

        let env = game_environment(&settings, &paths, "en", &inherited, true);
        assert_eq!(
            env.get("EXMBO_USER_DIR").map(String::as_str),
            Some(user_str.as_str())
        );
    }

    #[test]
    fn a_legacy_inherited_user_dir_is_replaced_with_the_data_folder() {
        let dir = tempfile::tempdir().unwrap();
        let data_folder = dir.path().join("exmbo-data");
        let old_folder = dir.path().join("Robot-vs-exMBO-data").join("user");
        let data_str = data_folder.to_string_lossy().into_owned();
        let old_str = old_folder.to_string_lossy().into_owned();
        let env_data = data_str.clone();
        let env_old = old_str.clone();
        let env_fn = move |key: &str| match key {
            "EXMBO_DATA_DIR" => Some(env_data.clone()),
            "EXMBO_USER_DIR" => Some(env_old.clone()),
            _ => None,
        };
        let paths = Paths::from_env(dir.path(), &env_fn);
        let settings = Settings(app_defaults(&|_| None));
        // Simulate the stale pair both inherited and in the launcher's environment read.
        let inherited = base(&[("EXMBO_DATA_DIR", &data_str), ("EXMBO_USER_DIR", &old_str)]);

        let env = game_environment(&settings, &paths, "en", &inherited, true);
        let expected = data_folder.join("user").to_string_lossy().into_owned();
        assert_eq!(
            env.get("EXMBO_USER_DIR").map(String::as_str),
            Some(expected.as_str())
        );
        assert_ne!(
            env.get("EXMBO_USER_DIR").map(String::as_str),
            Some(old_str.as_str())
        );
    }

    #[test]
    fn game_environment_honors_explicit_user_dir_over_inherited_env() {
        let dir = tempfile::tempdir().unwrap();
        let inherited_folder = dir.path().join("inherited_user");
        let custom_folder = dir.path().join("custom_user");
        let inherited_str = inherited_folder.to_string_lossy().into_owned();
        let custom_str = custom_folder.to_string_lossy().into_owned();
        let inh_clone = inherited_str.clone();
        let env_fn = move |key: &str| (key == "EXMBO_USER_DIR").then(|| inh_clone.clone());
        let paths = Paths::from_env(dir.path(), &env_fn);

        let (mut settings, _, _temp) = setup(json!({}));
        settings.set("user_dir", json!(custom_str));
        let inherited = base(&[("EXMBO_USER_DIR", &inherited_str)]);

        let env = game_environment(&settings, &paths, "en", &inherited, true);
        assert_eq!(
            env.get("EXMBO_USER_DIR").map(String::as_str),
            Some(custom_str.as_str())
        );
    }

    #[test]
    fn a_custom_install_folder_passes_its_addcont_root() {
        let dir = tempfile::tempdir().unwrap();
        let games = dir.path().join("custom-games");
        std::fs::create_dir_all(games.join("addcont")).unwrap();
        let games_str = games.to_string_lossy().into_owned();
        let (mut settings, paths, _data) = setup(json!({}));
        settings.set("install_dir", json!(games_str));

        let env = game_environment(&settings, &paths, "en", &IndexMap::new(), true);
        let expected = games.join("addcont").to_string_lossy().into_owned();
        assert_eq!(
            env.get("EXMBO_ADDCONT_DIR").map(String::as_str),
            Some(expected.as_str())
        );
    }

    #[test]
    fn a_missing_addcont_root_is_not_passed() {
        let dir = tempfile::tempdir().unwrap();
        let games = dir.path().join("custom-games");
        std::fs::create_dir_all(&games).unwrap();
        let (mut settings, paths, _data) = setup(json!({}));
        settings.set("install_dir", json!(games.to_string_lossy().into_owned()));

        let env = game_environment(&settings, &paths, "en", &IndexMap::new(), true);
        assert!(!env.contains_key("EXMBO_ADDCONT_DIR"));
    }

    #[test]
    fn a_caller_addcont_value_wins_over_the_install_folder() {
        let dir = tempfile::tempdir().unwrap();
        let games = dir.path().join("custom-games");
        std::fs::create_dir_all(games.join("addcont")).unwrap();
        let (mut settings, paths, _data) = setup(json!({}));
        settings.set("install_dir", json!(games.to_string_lossy().into_owned()));

        let inherited = base(&[("EXMBO_ADDCONT_DIR", "player-value")]);
        let env = game_environment(&settings, &paths, "en", &inherited, true);
        assert_eq!(env["EXMBO_ADDCONT_DIR"], "player-value");

        // An empty value is unset (the EXMBO_* rule), so the install folder is passed instead.
        let inherited = base(&[("EXMBO_ADDCONT_DIR", "")]);
        let env = game_environment(&settings, &paths, "en", &inherited, true);
        let expected = games.join("addcont").to_string_lossy().into_owned();
        assert_eq!(
            env.get("EXMBO_ADDCONT_DIR").map(String::as_str),
            Some(expected.as_str())
        );

        // A legacy name also counts as the caller's choice; run.py normalizes it at start-up.
        let inherited = base(&[("SANCTUARY_ADDCONT_DIR", "legacy-value")]);
        let env = game_environment(&settings, &paths, "en", &inherited, true);
        assert!(!env.contains_key("EXMBO_ADDCONT_DIR"));
        assert_eq!(env["SANCTUARY_ADDCONT_DIR"], "legacy-value");
    }

    #[test]
    fn inherited_menu_confirm_env_is_not_leaked() {
        let (settings, paths, _dir) = setup(json!({}));
        let inherited = base(&[
            ("EXMBO_MENU_CONFIRM_SWAP", "1"),
            ("EXMBO_MENU_CONFIRM", "circle"),
        ]);
        let env = game_environment(&settings, &paths, "en", &inherited, true);
        assert!(!env.contains_key("EXMBO_MENU_CONFIRM_SWAP"));
        assert!(!env.contains_key("EXMBO_MENU_CONFIRM"));
    }

    #[test]
    fn menu_confirm_swap_is_left_to_exmbo_ini() {
        // #2 class (rc14 review F1): the launcher used to export settings.json's
        // menu_confirm_swap, run.py treated that as the caller's own value, and the ini row the
        // Controls page writes was then ignored. The choice is the ini's alone, so no
        // settings.json value is sent, however it is spelled.
        for value in [json!("1"), json!(true), json!(1), json!("circle"), json!("0")] {
            let (settings, paths, _dir) = setup(json!({"menu_confirm_swap": value}));
            let env = game_environment(&settings, &paths, "en", &IndexMap::new(), true);
            assert!(!env.contains_key("EXMBO_MENU_CONFIRM_SWAP"));
            assert!(!env.contains_key("EXMBO_MENU_CONFIRM"));
        }
    }
}
