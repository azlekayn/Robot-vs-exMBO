#![allow(clippy::unwrap_used, clippy::expect_used)]
//! The launcher -> runner contract: what `environment` writes for each catalog row, and what the
//! runner assumes when a direct `--run` leaves a variable out.

use exmbo_launcher::core::catalog::{self, File, Kind, Setting, SETTINGS};
use exmbo_launcher::core::env::{environment, game_environment};
use exmbo_launcher::core::paths::Paths;
use exmbo_launcher::core::settings::{app_defaults, Settings};
use indexmap::IndexMap;
use serde_json::{json, Value};

/// Variables built from more than one setting, from a setting's content, or from the environment
/// alone, so no catalog row carries a 1:1 `env` (and `smart_delay` no longer has a row at all).
const DERIVED: &[(&str, &str)] = &[
    ("EXMBO_PATCHES", "game_patches"),
    ("EXMBO_KEY_MAP", "controls"),
    ("EXMBO_PAD_MAP", "controls"),
    ("EXMBO_PAD_PROFILES", "pad_profiles"),
    ("EXMBO_ONLINE", "online_mode"),
    ("EXMBO_ONLINE_MODE", "online_mode"),
    ("EXMBO_SHADNET_SERVER", "online_server"),
    ("EXMBO_SHADNET_NPID", "online_mode"),
    ("EXMBO_SHADNET_PASSWORD", "online_mode"),
    ("EXMBO_UPNP", "online_mode"),
    ("EXMBO_GAME_UPNP", "online_mode"),
    ("EXMBO_SMART_DELAY", "smart_delay"),
    ("SHADPS4_P2P_PORT", "online_mode"),
];

/// Switches the launcher parks: whatever the setting says, the game gets this value. None now: the
/// upscaler switch is shown again and reaches the game like any other flag.
const PARKED: &[(&str, &str)] = &[];

fn world() -> (Paths, tempfile::TempDir) {
    let dir = tempfile::tempdir().unwrap();
    let data = dir.path().to_string_lossy().into_owned();
    let env =
        move |key: &str| matches!(key, "EXMBO_DATA_DIR" | "EXMBO_SECRET_DIR").then(|| data.clone());
    (Paths::from_env(dir.path(), &env), dir)
}

fn settings_with(key: &str, value: Value) -> Settings {
    let mut settings = Settings(app_defaults(&|_| None));
    settings.set(key, value);
    settings
}

fn env_of(settings: &Settings, paths: &Paths) -> IndexMap<String, String> {
    environment(settings, paths, "en", &IndexMap::new(), false)
}

fn env_rows() -> impl Iterator<Item = (&'static Setting, &'static str)> {
    SETTINGS
        .iter()
        .filter(|row| row.file == File::App)
        .filter_map(|row| row.env.map(|env| (row, env.name)))
}

#[test]
fn every_env_setting_round_trips() {
    let (paths, _dir) = world();
    let mut checked = 0;
    for (row, name) in env_rows() {
        if let Some((_, fixed)) = PARKED.iter().find(|(key, _)| *key == row.key) {
            for on in [true, false] {
                let env = env_of(&settings_with(row.key, json!(on)), &paths);
                assert_eq!(env[name], *fixed, "{}", row.key);
            }
            continue;
        }
        match row.kind {
            Kind::Flag => {
                let on = env_of(&settings_with(row.key, json!(true)), &paths);
                assert_eq!(on.get(name).map(String::as_str), Some("1"), "{}", row.key);
                let off = env_of(&settings_with(row.key, json!(false)), &paths);
                assert_ne!(off.get(name).map(String::as_str), Some("1"), "{}", row.key);
                checked += 1;
            }
            Kind::Choice(choices) => {
                for choice in choices {
                    let env = env_of(&settings_with(row.key, json!(choice.value)), &paths);
                    match env.get(name) {
                        // "System" menu language: the game gets the language the launcher resolved.
                        Some(value) if row.key == "ui_language" && choice.value.is_empty() => {
                            assert_eq!(value, "en");
                        }
                        Some(value) => assert_eq!(value, choice.value, "{}", row.key),
                        // Left out: the runner's own default says the same thing.
                        None => assert!(
                            choice.value.is_empty() || choice.value == row.env.unwrap().absent,
                            "{} = {:?} is not written",
                            row.key,
                            choice.value
                        ),
                    }
                    checked += 1;
                }
            }
            _ => {}
        }
    }
    assert!(checked > 30);
}

#[test]
fn hdr_is_always_one_or_zero() {
    // Python `'1' if s['hdr'] else '0'`: written either way, over an inherited value too.
    let (paths, _dir) = world();
    let inherited: IndexMap<String, String> = [("EXMBO_HDR".to_string(), "1".to_string())]
        .into_iter()
        .collect();
    for (value, sent) in [
        (json!(true), "1"),
        (json!(false), "0"),
        (json!("0"), "1"),
        (json!(""), "0"),
        (json!(null), "0"),
    ] {
        let settings = settings_with("hdr", value.clone());
        for base in [IndexMap::new(), inherited.clone()] {
            let env = environment(&settings, &paths, "en", &base, true);
            assert_eq!(
                env.get("EXMBO_HDR").map(String::as_str),
                Some(sent),
                "{value}"
            );
        }
    }
}

#[test]
fn the_game_module_upnp_is_off_in_every_mode_even_with_the_server_switch_on() {
    // The game process never maps. EXMBO_UPNP is the host gvnet-server's switch and must not
    // leak into the game module (EXMBO_GAME_UPNP); Off and LAN Battle are included because their
    // launch path has no online block to rewrite it.
    let (paths, _dir) = world();
    for mode in ["host", "join", "off", "local"] {
        for lan in ["1", "0"] {
            let inherited: IndexMap<String, String> = [
                ("EXMBO_UPNP".to_string(), "1".to_string()),
                ("SANCTUARY_UPNP".to_string(), "1".to_string()),
                ("EXMBO_GAME_UPNP".to_string(), "1".to_string()),
                ("EXMBO_LAN".to_string(), lan.to_string()),
            ]
            .into_iter()
            .collect();
            let settings = settings_with("online_mode", json!(mode));
            let env = environment(&settings, &paths, "en", &inherited, true);
            assert_eq!(
                env.get("EXMBO_GAME_UPNP").map(String::as_str),
                Some("0"),
                "mode={mode} lan={lan}"
            );
            assert!(!env.contains_key("EXMBO_UPNP"), "mode={mode} lan={lan}");
            assert!(!env.contains_key("SANCTUARY_UPNP"), "mode={mode} lan={lan}");
        }
    }
}

#[test]
fn derived_variables_have_no_catalog_row() {
    let (paths, _dir) = world();
    let mut settings = Settings(app_defaults(&|_| None));
    settings.set(
        "controls",
        json!({"key": {"cross": "Space"}, "pad": {"cross": "b"}}),
    );
    let env = env_of(&settings, &paths);
    for (name, source) in DERIVED {
        assert!(catalog::run_default(name).is_none(), "{name}");
        assert!(
            catalog::setting(source).is_none_or(|row| row.env.is_none()),
            "{source}"
        );
    }
    assert!(env.contains_key("EXMBO_KEY_MAP"));
    assert!(env.contains_key("EXMBO_PAD_MAP"));
}

#[test]
fn network_diagnostics_are_on_by_default_and_env_zero_wins() {
    let (paths, _dir) = world();
    // A fresh settings file has the toggle on.
    let fresh = Settings(app_defaults(&|_| None));
    let env = environment(&fresh, &paths, "en", &IndexMap::new(), true);
    assert_eq!(env.get("EXMBO_NET_DIAGNOSTICS").map(String::as_str), Some("1"));

    // Turning the toggle off writes "0", so run.py does not re-enable it.
    let mut off = fresh.clone();
    off.set("net_diagnostics", json!(false));
    let env = environment(&off, &paths, "en", &IndexMap::new(), true);
    assert_eq!(env.get("EXMBO_NET_DIAGNOSTICS").map(String::as_str), Some("0"));

    // An explicit environment value wins in both directions.
    for (inherited, expected) in [("0", "0"), ("1", "1")] {
        let base: IndexMap<String, String> =
            [("EXMBO_NET_DIAGNOSTICS".to_string(), inherited.to_string())]
                .into_iter()
                .collect();
        let env = environment(&fresh, &paths, "en", &base, true);
        assert_eq!(env.get("EXMBO_NET_DIAGNOSTICS").map(String::as_str), Some(expected));
    }
}

#[test]
fn smart_delay_is_always_auto_and_only_the_environment_overrides_it() {
    let (paths, _dir) = world();
    // The Network-page switch row is gone; smart_delay is a legacy settings.json key only.
    assert!(!app_defaults(&|_| None).contains_key("smart_delay"));
    assert!(catalog::setting("smart_delay").is_none());

    // A fresh settings file gets `auto` (the runtime's default).
    let fresh = Settings(app_defaults(&|_| None));
    let env = environment(&fresh, &paths, "en", &IndexMap::new(), true);
    assert_eq!(env.get("EXMBO_SMART_DELAY").map(String::as_str), Some("auto"));

    // An old file that still says false is tolerated and ignored: the game still gets `auto`.
    let mut stale = fresh.clone();
    stale.set("smart_delay", json!(false));
    let env = environment(&stale, &paths, "en", &IndexMap::new(), true);
    assert_eq!(env.get("EXMBO_SMART_DELAY").map(String::as_str), Some("auto"));

    // The environment is the only override; `off`/`forced` stay available for diagnostics.
    for inherited in ["off", "0", "auto", "forced"] {
        let base: IndexMap<String, String> =
            [("EXMBO_SMART_DELAY".to_string(), inherited.to_string())]
                .into_iter()
                .collect();
        for settings in [&fresh, &stale] {
            let env = environment(settings, &paths, "en", &base, true);
            assert_eq!(
                env.get("EXMBO_SMART_DELAY").map(String::as_str),
                Some(inherited)
            );
        }
    }
}

#[test]
fn runner_defaults_are_run_pys() {
    // Each literal is the default run.py passes to env.get(...) (or the launcher's own fallback).
    let expected = [
        ("EXMBO_MODS_ENABLED", "1"), // run.py: env.get('EXMBO_MODS_ENABLED', '1')
        ("EXMBO_STREAM_MEMORY", "cached"), // run.py: env.get('EXMBO_STREAM_MEMORY', 'cached')
        ("EXMBO_LANGUAGE", "1"),     // the English text and voice, as the game assumes
        ("EXMBO_NET_DIAGNOSTICS", "1"), // run.py: env.setdefault(..., '1')
    ];
    for (name, literal) in expected {
        assert_eq!(catalog::run_default(name), Some(literal), "{name}");
    }
    // Every other variable is read as plain "absent" by run.py.
    for (_, name) in env_rows() {
        if !expected.iter().any(|(n, _)| *n == name) {
            assert_eq!(catalog::run_default(name), Some(""), "{name}");
        }
    }
}

#[test]
fn environment_writes_no_file() {
    let (paths, dir) = world();
    let settings = Settings(app_defaults(&|_| None));
    let pure = environment(&settings, &paths, "en", &IndexMap::new(), true);
    let full = game_environment(&settings, &paths, "en", &IndexMap::new(), true);
    assert!(std::fs::read_dir(dir.path()).unwrap().next().is_none());
    assert_eq!(pure, full);
}
