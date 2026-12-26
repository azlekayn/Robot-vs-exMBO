//! The launcher's own settings (`settings.json`): defaults, load and save.

use std::fs;
use std::io::{self, Read};
use std::path::Path;

use serde_json::{json, Map, Value};

use crate::core::catalog::{setting, Default, File, SETTINGS};
use crate::core::controls::migrate_controls;
use crate::core::fs::{atomic_write, atomic_write_secret};
use crate::core::paths::Paths;

/// The saved settings, in file order; keys this version does not know are kept.
#[derive(Clone, PartialEq)]
pub struct Settings(pub Map<String, Value>);

impl std::fmt::Debug for Settings {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        let mut map = self.0.clone();
        for key in SECRET_KEYS {
            if map.contains_key(*key) {
                map.insert((*key).to_string(), Value::String("<redacted>".into()));
            }
        }
        f.debug_tuple("Settings").field(&map).finish()
    }
}

impl Settings {
    pub fn get(&self, key: &str) -> Option<&Value> {
        self.0.get(key)
    }

    /// Strings as-is, numbers as their text, anything else empty.
    pub fn get_str(&self, key: &str) -> String {
        match self.0.get(key) {
            Some(Value::String(s)) => s.clone(),
            Some(Value::Number(n)) => n.to_string(),
            _ => String::new(),
        }
    }

    /// A flag with the Python `bool()` rule: null, false, 0, "", [] and {} are off, everything else
    /// (so "0" too) is on. An absent key reads the catalog default.
    pub fn flag(&self, key: &str) -> bool {
        match self.0.get(key) {
            None => setting(key).is_some_and(|row| row.default.is_on()),
            Some(Value::Null) => false,
            Some(Value::Bool(b)) => *b,
            Some(Value::Number(n)) => n.as_f64().is_some_and(|f| f != 0.0),
            Some(Value::String(s)) => !s.is_empty(),
            Some(Value::Array(a)) => !a.is_empty(),
            Some(Value::Object(o)) => !o.is_empty(),
        }
    }

    /// Like `get_str`, but an absent key reads the catalog default.
    pub fn text(&self, key: &str) -> String {
        match self.0.get(key) {
            None => setting(key).map_or_else(String::new, |row| row.default.as_text()),
            Some(_) => self.get_str(key),
        }
    }

    /// Replacing a key keeps its position; a new key goes last.
    pub fn set(&mut self, key: &str, value: Value) {
        self.0.insert(key.to_string(), value);
    }
}

/// The settings that are secret enough to require the owner-only reader/writer.
pub const SECRET_KEYS: &[&str] = &[
    "room_code",
    "trophy_key",
    "server_status_token",
    "server_password",
    "shadnet_password",
    "shadnet_token",
    "server_start_command",
    "server_stop_command",
];

/// The two commands are not secrets, but they must not run from a file that failed the trust
/// check. They stay in `SECRET_KEYS` for the owner-only writer and the insecure drop.
pub const COMMAND_KEYS: &[&str] = &["server_start_command", "server_stop_command"];

pub fn is_secret_key(key: &str) -> bool {
    SECRET_KEYS.contains(&key)
}

fn value_is_present(value: &Value) -> bool {
    match value {
        Value::Null => false,
        Value::String(text) => !text.trim().is_empty(),
        Value::Bool(on) => *on,
        Value::Number(_) => true,
        Value::Array(items) => !items.is_empty(),
        Value::Object(fields) => !fields.is_empty(),
    }
}

fn map_has_secret(map: &Map<String, Value>) -> bool {
    SECRET_KEYS
        .iter()
        .any(|key| map.get(*key).is_some_and(value_is_present))
}

/// Whether this file may hold the secrets above. A failure means "read the ordinary settings,
/// but do not trust a room code/password/token"; it is not a reason to refuse to start.
fn settings_file_trusted(
    file: &fs::File,
    _path: &Path,
) -> Result<crate::core::secure_file::Trust, ()> {
    #[cfg(windows)]
    {
        crate::core::secure_file::check_owner_only_status(file, _path).map_err(|_| ())
    }
    #[cfg(unix)]
    {
        use std::os::unix::fs::MetadataExt;
        let Ok(metadata) = file.metadata() else {
            return Err(());
        };
        if metadata.is_file()
            && metadata.uid() == nix::unistd::geteuid().as_raw()
            && metadata.mode() & 0o077 == 0
        {
            Ok(crate::core::secure_file::Trust::Private)
        } else {
            Err(())
        }
    }
    #[cfg(not(any(unix, windows)))]
    {
        let _ = (file, _path);
        Ok(crate::core::secure_file::Trust::Private)
    }
}

/// Every setting with its default, in the order the Python launcher writes them. The game folder
/// starts empty on every system unless `EXMBO_GAME_DIR` names one (ruling R83: the Python
/// guesses `<port parent>/CUSA18683` on Windows).
pub fn app_defaults(env: &dyn Fn(&str) -> Option<String>) -> Map<String, Value> {
    SETTINGS
        .iter()
        .filter(|row| row.file == File::App && row.written)
        .map(|row| {
            let value = match row.default {
                Default::Bool(on) => Value::Bool(on),
                Default::Int(n) => json!(n),
                Default::Object => Value::Object(Map::new()),
                Default::Text(_) if row.key == "game_dir" => {
                    Value::String(env("EXMBO_GAME_DIR").unwrap_or_default())
                }
                Default::Text(text) => Value::String(text.to_string()),
            };
            (row.key.to_string(), value)
        })
        .collect()
}

/// Built-in patches that became on by default after players had saved their list. A saved list
/// is exact, so each is ticked in it once; `patches_offered` remembers that, and unticking it
/// later sticks. ponytail: a fixed list, read the XML defaults if more such patches come.
const NEW_DEFAULT_PATCHES: &[(&str, &str)] = &[];

fn offered(saved: &Map<String, Value>) -> Vec<Value> {
    match saved.get("patches_offered") {
        Some(Value::Array(names)) => names.clone(),
        _ => Vec::new(),
    }
}

/// Ticks each new default patch once in a saved list; with no saved list the XML defaults apply
/// and nothing changes.
fn offer_new_default_patches(saved: &mut Map<String, Value>) {
    let mut done = offered(saved);
    let before = done.len();
    for (title_id, name) in NEW_DEFAULT_PATCHES {
        if done.iter().any(|offered| offered == name) {
            continue;
        }
        let list = saved
            .get_mut("game_patches")
            .and_then(|all| all.get_mut(*title_id))
            .and_then(Value::as_array_mut);
        if let Some(list) = list {
            if !list.iter().any(|chosen| chosen == name) {
                list.push(json!(name));
            }
            done.push(json!(name));
        }
    }
    if done.len() > before {
        saved.insert("patches_offered".to_string(), Value::Array(done));
    }
}

/// The patches page wrote a list from what it showed, new defaults included: they count as
/// offered, so a later untick sticks.
pub fn mark_default_patches_offered(saved: &mut Map<String, Value>, title_id: &str) {
    let mut done = offered(saved);
    let before = done.len();
    for (_, name) in NEW_DEFAULT_PATCHES.iter().filter(|(id, _)| *id == title_id) {
        if !done.iter().any(|offered| offered == name) {
            done.push(json!(name));
        }
    }
    if done.len() > before {
        saved.insert("patches_offered".to_string(), Value::Array(done));
    }
}

/// The Network list is Off / Host / Join. `local` (this PC) is Off now; a saved `code` becomes
/// Join to the public host it used. A saved `shadnet` stays as the hidden legacy value.
fn migrate_online_mode(settings: &mut Map<String, Value>) {
    let mode = settings
        .get("online_mode")
        .and_then(Value::as_str)
        .unwrap_or("")
        .to_string();
    match mode.as_str() {
        "local" => {
            settings.insert("online_mode".to_string(), json!("off"));
        }
        "code" => {
            let web = settings
                .get("web_server")
                .and_then(Value::as_str)
                .unwrap_or("")
                .trim()
                .to_string();
            settings.insert("online_mode".to_string(), json!("join"));
            if web.is_empty() {
                // The old Room-code mode had no host to reproduce: Join starts empty and lets
                // discovery supply one. A code for that missing host must not survive either.
                settings.insert("online_server".to_string(), json!(""));
                settings.insert("room_code".to_string(), json!(""));
            } else {
                settings.insert("online_server".to_string(), json!(web));
            }
        }
        _ => {}
    }
}

/// Defaults overlaid with the saved file; see `read_app_settings`.
pub fn load_app_settings(paths: &Paths) -> Settings {
    read_app_settings(paths).0
}

/// What `read_app_settings` found at `paths.config_file()`.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum SettingsFile {
    Missing,
    Read,
    Unreadable,
    /// The file was readable, but not owner-only while it held a secret. Its secret fields were
    /// dropped; the rest of the settings are still used.
    Insecure,
    /// The file was patch-11 group-readable (0640) and has been tightened to 0600. Its room code,
    /// passwords, tokens and trophy key were kept, but the server start/stop commands were dropped
    /// until the user saves the settings again.
    Tightened,
}

/// Defaults overlaid with the saved file, and what the file was: `Unreadable` is there but an I/O
/// error, invalid JSON or not a JSON object (spec §6 warns once). Such a file gives the defaults
/// and is left untouched until the next save; a `Missing` one is no problem.
pub fn read_app_settings(paths: &Paths) -> (Settings, SettingsFile) {
    let config = paths.config_file();
    let (mut saved, mut file, trusted) = match crate::core::secure_file::open_read_checked(&config)
    {
        Err(error) if error.kind() == io::ErrorKind::NotFound => (
            Map::new(),
            SettingsFile::Missing,
            Ok(crate::core::secure_file::Trust::Private),
        ),
        Err(_) => (
            Map::new(),
            SettingsFile::Unreadable,
            Ok(crate::core::secure_file::Trust::Private),
        ),
        Ok(mut handle) => {
            // Check owner/DACL/Unix mode on this handle first, then read from the same handle.
            let trusted = settings_file_trusted(&handle, &config);
            let mut bytes = Vec::new();
            if handle.read_to_end(&mut bytes).is_err() {
                (
                    Map::new(),
                    SettingsFile::Unreadable,
                    Ok(crate::core::secure_file::Trust::Private),
                )
            } else {
                match serde_json::from_slice::<Value>(&bytes) {
                    Ok(Value::Object(map)) => (map, SettingsFile::Read, trusted),
                    Ok(_) | Err(_) => (Map::new(), SettingsFile::Unreadable, trusted),
                }
            }
        }
    };
    if file == SettingsFile::Read && map_has_secret(&saved) {
        match trusted {
            Ok(crate::core::secure_file::Trust::Private) => {}
            Ok(crate::core::secure_file::Trust::Tightened) => {
                // 0640 is the patch-11 migration shape. Keep the room code/passwords/tokens/trophy
                // key, but do not run a command from a file that another account could have
                // written; the user re-saves the settings and re-enters the commands.
                for key in COMMAND_KEYS {
                    saved.remove(*key);
                }
                file = SettingsFile::Tightened;
            }
            Err(()) => {
                // Group/other write, world access, a symlink or a foreign owner. Drop all seven
                // secret fields; the command must not run.
                for key in SECRET_KEYS {
                    saved.remove(*key);
                }
                file = SettingsFile::Insecure;
            }
        }
    }
    let mut merged =
        app_defaults(&|k| (k == "EXMBO_GAME_DIR").then(|| paths.game_dir_default().to_string()));
    for (key, value) in migrate_controls(saved) {
        merged.insert(key, value);
    }
    migrate_online_mode(&mut merged);
    offer_new_default_patches(&mut merged);
    if file == SettingsFile::Tightened {
        // Rewrite the tightened file without its command fields, so a later run cannot execute a
        // command that another account could have written while the file was 0640. The secrets
        // are kept; only the two commands are lost until the user saves them again.
        eprintln!(
            "warning: {} was group-readable; it was tightened to 0600. Rotate your room code and trophy key if they were shared.",
            config.display()
        );
        if let Err(error) = save_settings(&config, &Settings(merged.clone())) {
            eprintln!(
                "warning: tightened {} but could not rewrite it without its commands: {error}",
                config.display()
            );
        }
    }
    (Settings(merged), file)
}

/// Writes the settings as 2-space JSON without a trailing newline. A file with a non-empty secret
/// gets the owner-only writer; a file with only ordinary settings stays writable on FAT32/exFAT.
pub fn save_settings(path: &Path, settings: &Settings) -> io::Result<()> {
    let text = serde_json::to_string_pretty(&settings.0).map_err(io::Error::other)?;
    if map_has_secret(&settings.0) {
        atomic_write_secret(path, text.as_bytes())
    } else {
        atomic_write(path, text.as_bytes())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::core::paths::Paths;
    use serde_json::json;
    use std::fs;

    fn no_env(_: &str) -> Option<String> {
        None
    }

    #[test]
    fn defaults_are_in_python_order() {
        let defaults = app_defaults(&no_env);
        // 67: rc14 adds `music_dir`; the launcher-only `smart_delay` switch is gone in rc13 (it always passes `auto`),
        // so a fresh file no longer carries that key.
        assert_eq!(defaults.len(), 67);
        assert_eq!(defaults.keys().next().unwrap(), "ui_language");
        assert_eq!(defaults.keys().next_back().unwrap(), "glyph_style");
        // The 2.7.0 shader cache switches sit between the screen effects and the warm-up.
        let keys: Vec<&str> = defaults.keys().map(String::as_str).collect();
        let at = keys
            .iter()
            .position(|key| *key == "partial_height_views")
            .unwrap();
        assert_eq!(
            &keys[at..at + 5],
            [
                "partial_height_views",
                "disk_shaders",
                "shader_prefetch",
                "shader_notes",
                "background_warmup"
            ]
        );
        assert_eq!(defaults["disk_shaders"], json!(true));
        assert_eq!(defaults["shader_prefetch"], json!(true));
        assert_eq!(defaults["shader_notes"], json!(false));
        // Ruling R83: no folder is guessed, on any system.
        assert_eq!(defaults["game_dir"], json!(""));
        // GUI Scale starts at Auto, the desktop's scale fitted to the screen (as the Python's).
        assert_eq!(defaults["ui_scale"], json!("auto"));
        // Ruling R91: Discord Rich Presence starts on.
        assert_eq!(defaults["discord_rpc"], json!(true));
        let env = |k: &str| (k == "EXMBO_GAME_DIR").then(|| "/games".to_string());
        assert_eq!(app_defaults(&env)["game_dir"], json!("/games"));
    }

    #[test]
    fn unknown_keys_survive_a_round_trip() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("settings.json");
        let saved = json!({"zzz_future": {"a": [1, 2]}, "ui_language": "pt"});
        fs::write(&path, saved.to_string()).unwrap();
        let paths = Paths::from_env(dir.path(), &|k| {
            (k == "EXMBO_DATA_DIR").then(|| dir.path().to_string_lossy().into_owned())
        });
        let mut settings = load_app_settings(&paths);
        assert_eq!(settings.get_str("ui_language"), "pt");
        settings.set("hdr", json!(true));
        save_settings(&path, &settings).unwrap();
        let back: Value = serde_json::from_slice(&fs::read(&path).unwrap()).unwrap();
        assert_eq!(back["zzz_future"], json!({"a": [1, 2]}));
        assert_eq!(back["hdr"], json!(true));
        assert_eq!(
            back.as_object().unwrap().keys().next_back().unwrap(),
            "zzz_future"
        );
    }

    #[test]
    fn loading_a_json_array_or_string_falls_back_to_defaults() {
        for text in ["[]", "\"x\""] {
            let dir = tempfile::tempdir().unwrap();
            let path = dir.path().join("settings.json");
            fs::write(&path, text).unwrap();
            let data = dir.path().to_string_lossy().into_owned();
            let paths = Paths::from_env(dir.path(), &|k| match k {
                "EXMBO_DATA_DIR" => Some(data.clone()),
                "APPDATA" | "XDG_CONFIG_HOME" => Some(format!("{data}/nowhere")),
                _ => None,
            });
            let settings = load_app_settings(&paths);
            let defaults = app_defaults(&|_| None);
            assert_eq!(settings.0, defaults);
            assert_eq!(fs::read(&path).unwrap(), text.as_bytes());
        }
    }

    #[test]
    fn an_unreadable_settings_file_is_reported_and_left_as_it_is() {
        let dir = tempfile::tempdir().unwrap();
        let data = dir.path().to_string_lossy().into_owned();
        let paths = Paths::from_env(dir.path(), &|k| {
            (k == "EXMBO_DATA_DIR").then(|| data.clone())
        });
        // Missing: the defaults, nothing to report.
        let (settings, file) = read_app_settings(&paths);
        assert_eq!(file, SettingsFile::Missing);
        assert_eq!(settings.get_str("ui_language"), ""); // follows the system language
        for broken in ["{not json", "[1, 2]", ""] {
            fs::write(paths.config_file(), broken).unwrap();
            let (settings, file) = read_app_settings(&paths);
            assert_eq!(file, SettingsFile::Unreadable, "{broken:?}");
            assert_eq!(settings.get_str("ui_language"), "", "{broken:?}");
            assert_eq!(fs::read_to_string(paths.config_file()).unwrap(), broken);
        }
        fs::write(paths.config_file(), r#"{"ui_language": "pt"}"#).unwrap();
        let (settings, file) = read_app_settings(&paths);
        assert_eq!(file, SettingsFile::Read);
        assert_eq!(settings.get_str("ui_language"), "pt");
    }

    #[test]
    fn a_missing_file_is_told_apart_from_an_unreadable_one() {
        let dir = tempfile::tempdir().unwrap();
        let data = dir.path().to_string_lossy().into_owned();
        let paths = Paths::from_env(dir.path(), &|k| match k {
            "EXMBO_DATA_DIR" => Some(data.clone()),
            "APPDATA" | "XDG_CONFIG_HOME" => Some(format!("{data}/nowhere")),
            _ => None,
        });
        assert_eq!(read_app_settings(&paths).1, SettingsFile::Missing);
        for broken in ["{not json", "[1, 2]", ""] {
            fs::write(paths.config_file(), broken).unwrap();
            assert_eq!(
                read_app_settings(&paths).1,
                SettingsFile::Unreadable,
                "{broken:?}"
            );
        }
        fs::write(paths.config_file(), r#"{"ui_language": "pt"}"#).unwrap();
        let (settings, file) = read_app_settings(&paths);
        assert_eq!(file, SettingsFile::Read);
        assert_eq!(settings.get_str("ui_language"), "pt");
    }

    #[test]
    fn a_loose_settings_file_loses_its_secret_fields() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("settings.json");
        fs::write(
            &path,
            r#"{"ui_language":"pt","room_code":"ABCDEFGHIJKLMNOP","server_password":"pw","server_start_command":"systemctl --user start x --password secret"}"#,
        )
        .unwrap();
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            fs::set_permissions(&path, fs::Permissions::from_mode(0o644)).unwrap();
        }
        let data = dir.path().to_string_lossy().into_owned();
        let paths = Paths::from_env(dir.path(), &move |key: &str| {
            (key == "EXMBO_DATA_DIR").then(|| data.clone())
        });
        let (settings, file) = read_app_settings(&paths);
        assert_eq!(file, SettingsFile::Insecure);
        assert_eq!(settings.get_str("ui_language"), "pt");
        assert!(settings.get_str("room_code").is_empty());
        assert!(settings.get_str("server_password").is_empty());
        assert!(settings.get_str("server_start_command").is_empty());
    }

    #[test]
    fn old_online_modes_migrate_to_the_three_choice_list() {
        let mut map = Map::new();
        map.insert("online_mode".into(), json!("local"));
        migrate_online_mode(&mut map);
        assert_eq!(map["online_mode"], json!("off"));

        let mut map = Map::new();
        map.insert("online_mode".into(), json!("code"));
        map.insert("web_server".into(), json!("match.example:31333"));
        migrate_online_mode(&mut map);
        assert_eq!(map["online_mode"], json!("join"));
        assert_eq!(map["online_server"], json!("match.example:31333"));

        // A Room-code file with no public host has no target to reproduce: Join starts empty
        // (discovery) and its stale code goes with the missing host.
        let mut map = Map::new();
        map.insert("online_mode".into(), json!("code"));
        map.insert("online_server".into(), json!("stale.example:31333"));
        map.insert("room_code".into(), json!("ABCDEFGH"));
        migrate_online_mode(&mut map);
        assert_eq!(map["online_mode"], json!("join"));
        assert_eq!(map["online_server"], json!(""));
        assert_eq!(map["room_code"], json!(""));

        // shadNet is hidden, not migrated: an account that still works keeps working.
        let mut map = Map::new();
        map.insert("online_mode".into(), json!("shadnet"));
        migrate_online_mode(&mut map);
        assert_eq!(map["online_mode"], json!("shadnet"));
    }

    #[test]
    fn a_settings_file_at_the_old_location_is_ignored() {
        let dir = tempfile::tempdir().unwrap();
        let data = dir.path().join("data");
        let legacy = dir.path().join("legacy").join("sanctuary-launcher");
        fs::create_dir_all(&legacy).unwrap();
        fs::write(legacy.join("settings.json"), r#"{"ui_language": "de"}"#).unwrap();
        let config_home = dir.path().join("legacy").to_string_lossy().into_owned();
        let paths = Paths::from_env(dir.path(), &|k| match k {
            "EXMBO_DATA_DIR" => Some(data.to_string_lossy().into_owned()),
            "APPDATA" | "XDG_CONFIG_HOME" => Some(config_home.clone()),
            _ => None,
        });
        let (settings, file) = read_app_settings(&paths);
        assert_eq!(file, SettingsFile::Missing);
        assert_ne!(settings.get_str("ui_language"), "de");
        assert!(!paths.config_file().exists());
    }

    fn patches(settings: &Map<String, Value>) -> Vec<&str> {
        settings["game_patches"]["CUSA18683"]
            .as_array()
            .unwrap()
            .iter()
            .filter_map(Value::as_str)
            .collect()
    }

    #[test]
    fn debug_redacts_secret_settings() {
        let mut map = Map::new();
        map.insert(
            "trophy_key".into(),
            json!("00112233445566778899aabbccddeeff"),
        );
        map.insert("room_code".into(), json!("ABCDEFGHJKLMNPQR"));
        map.insert("ui_language".into(), json!("en"));
        let text = format!("{:?}", Settings(map));
        assert!(text.contains("<redacted>"), "{text}");
        assert!(!text.contains("00112233445566778899aabbccddeeff"), "{text}");
        assert!(!text.contains("ABCDEFGHJKLMNPQR"), "{text}");
        assert!(text.contains("en"), "{text}");
    }

    #[test]
    fn without_a_saved_list_the_defaults_apply_and_nothing_changes() {
        let mut saved = Map::new();
        offer_new_default_patches(&mut saved);
        assert!(saved.is_empty());
        // The page then writes the list it showed, with the default unticked: it stays off.
        saved.insert("game_patches".into(), json!({"CUSA18683": ["Skip Intro"]}));
        mark_default_patches_offered(&mut saved, "CUSA18683");
        offer_new_default_patches(&mut saved);
        assert_eq!(patches(&saved), ["Skip Intro"]);
    }
}
