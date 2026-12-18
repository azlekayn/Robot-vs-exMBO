#![allow(clippy::unwrap_used, clippy::expect_used)]
//! Parity tests, with user-approved defaults. rc11 control expectations preserve saved layouts
//! explicitly against the new runtime defaults; the remaining fixtures retain Python parity.

use std::fs;
use std::path::PathBuf;

use exmbo_launcher::core::controls::migrate_controls;
use exmbo_launcher::core::env::{environment_of, game_environment};
use exmbo_launcher::core::ini::{load_ini, save_ini};
use exmbo_launcher::core::paths::Paths;
use exmbo_launcher::core::settings::{app_defaults, save_settings, Settings};
use indexmap::IndexMap;

fn fixture_dir(case: &str) -> PathBuf {
    PathBuf::from(concat!(env!("CARGO_MANIFEST_DIR"), "/fixtures")).join(case)
}

fn load_input(case: &str) -> serde_json::Value {
    let text = fs::read_to_string(fixture_dir(case).join("input.json")).unwrap();
    serde_json::from_str(&text).unwrap()
}

/// A default the user changed on purpose after the Python 2.6.0 fixtures were generated.
struct DecidedDefault {
    /// The `settings.json` key.
    key: &'static str,
    /// Its default as the Python writes it (JSON text) and as the Rust launcher does.
    python: &'static str,
    rust: &'static str,
    /// The variable it gives the game, with the Python's value and the Rust one.
    env: Option<(&'static str, &'static str, &'static str)>,
}

/// The only differences from the Python's defaults the fixtures allow, each a user's ruling. They
/// apply to a case whose input neither stores nor edits the key, so the file holds the default.
const DECIDED_DEFAULTS: &[DecidedDefault] = &[
    // R91: Discord Rich Presence is on by default, so the game gets EXMBO_DISCORD=1.
    DecidedDefault {
        key: "discord_rpc",
        python: "false",
        rust: "true",
        env: Some(("EXMBO_DISCORD", "0", "1")),
    },
    // The port's LAN play is always on, so the game gets EXMBO_LAN=1. The local identity and
    // title service it also brings are not part of the Python's environment; their own tests in
    // `core::env` cover them.
];

/// The decided defaults the case `input` leaves at their default.
fn decided_defaults(
    input: &serde_json::Value,
) -> impl Iterator<Item = &'static DecidedDefault> + '_ {
    DECIDED_DEFAULTS.iter().filter(|decided| {
        input["settings"].get(decided.key).is_none()
            && input["edits"]["app"].get(decided.key).is_none()
    })
}

/// The Python's `settings.json` of `case` with the decided defaults in place of its own.
fn expected_settings(case: &str, input: &serde_json::Value) -> String {
    let path = fixture_dir(case).join("settings.json");
    let mut text = String::from_utf8(fs::read(path).unwrap()).unwrap();
    for decided in decided_defaults(input) {
        let python = format!(r#""{}": {}"#, decided.key, decided.python);
        assert_eq!(text.matches(&python).count(), 1, "{case}: {python}");
        text = text.replacen(
            &python,
            &format!(r#""{}": {}"#, decided.key, decided.rust),
            1,
        );
    }
    // The launcher-only diagnostics toggle has no Python 2.6.0 counterpart. It sits in the
    // launcher's fixed order after `online_server`; add it so the parity fixture still compares
    // the whole file instead of dropping the key. `smart_delay` used to follow it; that switch is
    // gone in rc13, so the launcher no longer writes the key (an old file keeps it as unknown).
    if !text.contains("\"net_diagnostics\"") {
        let anchor = "  \"online_server\":";
        let at = text.find(anchor).expect("online_server in the fixture");
        let line_end = text[at..].find('\n').expect("newline after online_server") + at + 1;
        text.insert_str(line_end, "  \"net_diagnostics\": true,\n");
    }
    // serde_json's settings writer does not append a terminal newline.
    text.trim_end_matches('\n').to_string()
}

#[test]
fn ini_matches_python_for_case_edited() {
    let input = load_input("edited");
    let mut text = String::new();
    for line in input["ini_lines"].as_array().unwrap() {
        text.push_str(line.as_str().unwrap());
        text.push('\n');
    }
    let edits: IndexMap<String, String> =
        serde_json::from_value(input["edits"]["ini"].clone()).unwrap();

    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("exmbo.ini");
    fs::write(&path, text).unwrap();
    let ini = load_ini(&path);
    save_ini(&path, &edits, &ini.lines).unwrap();

    let expected = fs::read(fixture_dir("edited").join("exmbo.ini")).unwrap();
    assert_eq!(fs::read(&path).unwrap(), expected);
}

fn settings_bytes_for_case(case: &str) -> Vec<u8> {
    let input = load_input(case);
    let env = |key: &str| input["env"][key].as_str().map(str::to_string);
    let mut merged = app_defaults(&env);
    let saved = input["settings"].as_object().unwrap().clone();
    for (key, value) in migrate_controls(saved) {
        merged.insert(key, value);
    }
    let mut settings = Settings(merged);
    for (key, value) in input["edits"]["app"].as_object().unwrap() {
        settings.set(key, value.clone());
    }
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("settings.json");
    save_settings(&path, &settings).unwrap();
    fs::read(&path).unwrap()
}

/// `settings.json` of `case` as the Rust launcher writes it, against the Python's.
fn assert_settings_match(case: &str) {
    let got = String::from_utf8(settings_bytes_for_case(case)).unwrap();
    assert_eq!(got, expected_settings(case, &load_input(case)));
}

#[test]
fn settings_match_python_for_case_defaults() {
    assert_settings_match("defaults");
}

#[test]
fn settings_match_python_for_case_edited() {
    assert_settings_match("edited");
}

#[test]
fn legacy_controls_settings_match_python() {
    assert_settings_match("legacy_controls");
}

/// The Save flow against `fixtures/collected/`: what the Python launcher's own `collect()` wrote for
/// the `edited` input (`tools/launcher_fixtures.py`), not the `edited` case, which saves the ini edits
/// and the app dict without the window. The launcher opens over the input's `settings.json` and
/// `exmbo.ini`, lists no monitors (the generator's probe lists none), takes the edits through
/// `Set` and collects.
#[test]
fn collect_matches_python_for_edited_case() {
    use exmbo_launcher::ui::app::{self, Message, State};
    use exmbo_launcher::ui::persist::collect;

    let input = load_input("collected");
    let dir = tempfile::tempdir().unwrap();
    let data = dir.path().to_string_lossy().into_owned();
    fs::write(
        dir.path().join("settings.json"),
        serde_json::to_string_pretty(&input["settings"]).unwrap(),
    )
    .unwrap();
    let mut ini = String::new();
    for line in input["ini_lines"].as_array().unwrap() {
        ini.push_str(line.as_str().unwrap());
        ini.push('\n');
    }
    fs::write(dir.path().join("exmbo.ini"), ini).unwrap();
    // The input's settings name the game folder, so the EXMBO_GAME_DIR default never shows.
    let env = move |key: &str| match key {
        "EXMBO_DATA_DIR" | "EXMBO_SECRET_DIR" | "APPDATA" | "USERPROFILE" | "HOME"
        | "XDG_CONFIG_HOME" => Some(data.clone()),
        _ => None,
    };
    let mut state = State::new(Paths::from_env(dir.path(), &env));
    let _ = app::update(&mut state, Message::MonitorsListed(Vec::new()));
    for (key, value) in input["edits"]["app"].as_object().unwrap() {
        let _ = app::update(&mut state, Message::Set(key.clone(), value.clone()));
    }
    for (key, value) in input["edits"]["ini"].as_object().unwrap() {
        let _ = app::update(&mut state, Message::Set(key.clone(), value.clone()));
    }
    collect(&mut state).unwrap();

    let expected = fixture_dir("collected");
    for name in ["settings.json", "exmbo.ini"] {
        // Byte for byte; as text so a failure shows the differing lines.
        let got = String::from_utf8(fs::read(dir.path().join(name)).unwrap()).unwrap();
        let want = if name == "settings.json" {
            expected_settings("collected", &input)
        } else {
            String::from_utf8(fs::read(expected.join(name)).unwrap()).unwrap()
        };
        assert_eq!(got, want, "{name}");
    }
    for name in ["mods.json", "patches.json"] {
        assert_eq!(
            dir.path().join(name).is_file(),
            expected.join(name).is_file(),
            "{name}"
        );
    }
}

fn environment_for_case(case: &str) -> (IndexMap<String, String>, String) {
    let input = load_input(case);
    let dir = tempfile::tempdir().unwrap();
    let data = dir.path().to_string_lossy().into_owned();
    let data_for_paths = data.clone();
    let path_env = move |key: &str| (key == "EXMBO_DATA_DIR").then(|| data_for_paths.clone());
    let paths = Paths::from_env(dir.path(), &path_env);
    let env = |key: &str| input["env"][key].as_str().map(str::to_string);
    let mut merged = app_defaults(&env);
    let saved = input["settings"].as_object().unwrap().clone();
    for (key, value) in migrate_controls(saved) {
        merged.insert(key, value);
    }
    let mut settings = Settings(merged);
    for (key, value) in input["edits"]["app"].as_object().unwrap() {
        settings.set(key, value.clone());
    }
    // The base production gives the game: the whole environment, here the Python's.
    let base = environment_of(
        input["env"]
            .as_object()
            .unwrap()
            .iter()
            .map(|(key, value)| (key.as_str(), value.as_str().unwrap())),
    );
    let lang = settings.get_str("ui_language");
    let lang = if lang.is_empty() {
        "en".to_string()
    } else {
        lang
    };
    let result = game_environment(&settings, &paths, &lang, &base, true);
    let kept = result
        .into_iter()
        .filter(|(k, _)| {
            ["EXMBO_", "SDL_", "PYTHON"]
                .iter()
                .any(|p| k.starts_with(p))
        })
        .collect();
    (kept, data)
}

fn assert_environment_matches(case: &str) {
    let (mut actual, data) = environment_for_case(case);
    // LAN play is always on in this port: the Python fixtures have it off, and the identity and
    // title service it adds are covered by `core::env`'s own tests.
    for key in [
        "EXMBO_NP",
        "EXMBO_HTTP",
        "EXMBO_HTTP_ENV",
        "EXMBO_PLAYER_NAME",
        "EXMBO_GAME_ENV",
        "EXMBO_GAME_ENV_TSS_SLOT",
        "EXMBO_ONLINE",
        "EXMBO_ONLINE_MODE",
        "EXMBO_SHADNET_SERVER",
        "EXMBO_SHADNET_NPID",
        "EXMBO_SHADNET_PASSWORD",
        "EXMBO_SHADNET_UPNP",
        "EXMBO_GAME_UPNP",
        "SHADPS4_P2P_PORT",
    ] {
        actual.shift_remove(key);
    }
    let mut expected: IndexMap<String, String> = serde_json::from_str(
        &fs::read_to_string(fixture_dir(case).join("environment.json")).unwrap(),
    )
    .unwrap();
    expected.insert("EXMBO_LAN".to_string(), "1".to_string());
    // Launcher-only, on by default; run.py has the same fallback.
    expected.insert("EXMBO_NET_DIAGNOSTICS".to_string(), "1".to_string());
    // Launcher-only too: rc13 always writes `auto` (the switch is gone). There is no Python
    // counterpart; the runtime's own default is `auto` as well (src/runtime_smart_delay.c).
    expected.insert("EXMBO_SMART_DELAY".to_string(), "auto".to_string());
    for decided in decided_defaults(&load_input(case)) {
        if let Some((name, python, rust)) = decided.env {
            assert_eq!(
                expected.get(name).map(String::as_str),
                Some(python),
                "{case}"
            );
            expected.insert(name.to_string(), rust.to_string());
        }
    }
    let norm = |s: &str| s.replace(['\\', '/'], std::path::MAIN_SEPARATOR_STR);
    for (key, want) in &expected {
        let got = actual.get(key);
        let matches = if want.contains("<DATA_DIR>") {
            let want = want.replace("<DATA_DIR>", &data);
            got.is_some_and(|g| norm(g) == norm(&want))
        } else {
            got == Some(want)
        };
        assert!(matches, "{case}: {key}: expected {want:?}, got {got:?}");
    }
    for key in actual.keys() {
        assert!(expected.contains_key(key), "{case}: unexpected key {key}");
    }
}

#[test]
fn environment_matches_python_for_case_defaults() {
    assert_environment_matches("defaults");
}

#[test]
fn environment_matches_python_for_case_edited() {
    assert_environment_matches("edited");
}

#[test]
fn environment_matches_python_for_case_legacy_controls() {
    assert_environment_matches("legacy_controls");
}
