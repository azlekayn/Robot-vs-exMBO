//! `scripts/graphics_options.py`: `sanctuary.ini`'s startup graphics options for `run.py`.
//!
//! The in-game menu and the launcher write the ini; `run.py` turns it into patches and environment
//! variables at every start. After a restart the game confirms the options; a launch that never
//! showed frames goes back to the last confirmed values on the next start.

use std::collections::HashSet;
use std::ffi::OsString;
use std::path::{Path, PathBuf};

use indexmap::IndexMap;
use serde_json::{Map, Value};

use crate::env;
use crate::error::{Error, Result};
use crate::py;

pub const STEP: &str = "graphics-options";

pub const RESOLUTIONS: &[&str] = &[
    "native",
    "480p",
    "720p",
    "900p",
    "1440p",
    "1800p",
    "4K",
    "2560x1080",
    "3440x1440",
    "3840x1600",
    "5120x1440",
    "1920x1200",
    "2560x1600",
    "1280x800",
    "1440x900",
    "1360x768",
    "1280x960",
    "1440x1080",
    "1920x1440",
    "2048x1536",
    "2560x1920",
    "5120x2160",
];
/// Built-in ultrawide/16:10/4:3 sizes tested in game (the rest of the mod sizes are beta).
pub const TESTED_RESOLUTIONS: &[&str] = &["1280x800", "1440x900", "1360x768", "1280x960"];
pub const SIZES: &[(&str, (i64, i64))] = &[
    ("native", (1920, 1080)),
    ("480p", (854, 480)),
    ("720p", (1280, 720)),
    ("900p", (1600, 900)),
    ("1440p", (2560, 1440)),
    ("1800p", (3200, 1800)),
    ("4K", (3840, 2160)),
];
pub const ASPECTS: &[(&str, f64)] = &[
    ("16:9", 1.777_777_777_777_777_7),
    ("16:10", 1.6),
    ("21:9", 2.37),
    ("32:9", 3.555_555_555_555_555_4),
    ("4:3", 1.333_333_333_333_333_3),
];
pub const ENGINE_FPS: &[u32] = &[60, 100, 120, 240];
pub const DEFAULTS: &[(&str, &str)] = &[
    ("render_resolution", "native"),
    ("engine_fps", "120"),
    ("deferred_readback", "1"),
    ("stale_readback", "1"),
    ("async_shaders", "1"),
];
pub const RESOLUTION_PREFIX: &str = "Resolution Patch";
pub const FPS_PREFIX: &str = "Frame Rate Patch";
pub const TEXTURE_FIX: &str = "Bug Fix - Texture Corruption Fix";
const HEADER: &str = "# sanctuary settings (in-game menu: Insert / R3+L2)";

pub fn beta_resolutions() -> Vec<&'static str> {
    RESOLUTIONS
        .iter()
        .skip(7)
        .copied()
        .filter(|name| !TESTED_RESOLUTIONS.contains(name))
        .collect()
}

/// `graphics_options.read_ini(path)`.
pub fn read_ini(path: &Path) -> IndexMap<String, String> {
    let mut values = IndexMap::new();
    let Ok(text) = crate::io::read_text(path) else {
        return values;
    };
    for line in py::splitlines(&text) {
        if line.contains('=') && !line.trim_start().starts_with('#') {
            let (key, value) = line.split_once('=').unwrap_or((line, ""));
            values.insert(key.trim().to_string(), value.trim().to_string());
        }
    }
    values
}

/// `graphics_options.write_keys(path, updates)`: rewrite matching keys in place and append the
/// missing ones, keeping every other line.
pub fn write_keys(path: &Path, updates: &IndexMap<String, String>) -> std::io::Result<()> {
    let lines = match crate::io::read_text(path) {
        Ok(text) => py::splitlines(&text)
            .iter()
            .map(|line| (*line).to_string())
            .collect(),
        Err(_) => vec![HEADER.to_string()],
    };
    let mut done = HashSet::new();
    let mut out = Vec::with_capacity(lines.len() + updates.len());
    for line in lines {
        let key = if line.contains('=') && !line.trim_start().starts_with('#') {
            Some(
                line.split_once('=')
                    .unwrap_or((line.as_str(), ""))
                    .0
                    .trim()
                    .to_string(),
            )
        } else {
            None
        };
        match key {
            Some(key) if updates.contains_key(&key) => {
                out.push(format!("{key}={}", updates[&key]));
                done.insert(key);
            }
            _ => out.push(line),
        }
    }
    for (key, value) in updates {
        if !done.contains(key) {
            out.push(format!("{key}={value}"));
        }
    }
    crate::io::write_text(path, &(out.join("\n") + "\n"))
}

/// `graphics_options.resolutions(extra)`.
pub fn resolutions(extra: &[String]) -> Vec<String> {
    let mut out: Vec<String> = RESOLUTIONS.iter().map(|name| (*name).to_string()).collect();
    for name in extra {
        if !out.contains(name) {
            out.push(name.clone());
        }
    }
    out
}

fn gcd(mut left: i64, mut right: i64) -> i64 {
    left = left.abs();
    right = right.abs();
    while right != 0 {
        (left, right) = (right, left % right);
    }
    left
}

/// `graphics_options.aspect_name(width, height)`.
pub fn aspect_name(width: i64, height: i64) -> String {
    let ratio = width as f64 / height as f64;
    for (name, value) in ASPECTS {
        if (ratio - value).abs() < 0.05 {
            return (*name).to_string();
        }
    }
    let divisor = gcd(width, height).max(1);
    format!("{}:{}", width / divisor, height / divisor)
}

/// `graphics_options.resolution_size(name)`.
pub fn resolution_size(name: &str) -> Option<(i64, i64)> {
    if let Some(size) = SIZES.iter().find(|(known, _)| *known == name) {
        return Some(size.1);
    }
    let (width, height) = name.split_once('x')?;
    Some((py::int(width)?, py::int(height)?))
}

/// `graphics_options.aspect_of(name)`.
pub fn aspect_of(name: &str) -> Option<String> {
    resolution_size(name).map(|(width, height)| aspect_name(width, height))
}

/// `graphics_options.aspects(names)`.
pub fn aspects(names: &[String]) -> Vec<String> {
    let present: HashSet<String> = names.iter().filter_map(|name| aspect_of(name)).collect();
    let order: Vec<String> = ASPECTS
        .iter()
        .map(|(name, _)| (*name).to_string())
        .collect();
    let mut out: Vec<String> = order
        .iter()
        .filter(|name| present.contains(*name))
        .cloned()
        .collect();
    let mut rest: Vec<String> = present
        .iter()
        .filter(|name| !order.contains(name))
        .cloned()
        .collect();
    rest.sort();
    out.extend(rest);
    out
}

/// `graphics_options.resolutions_for(aspect, names)`.
pub fn resolutions_for(aspect: &str, names: &[String]) -> Vec<String> {
    let mut chosen: Vec<String> = names
        .iter()
        .filter(|name| aspect_of(name).as_deref() == Some(aspect))
        .cloned()
        .collect();
    chosen.sort_by_key(|name| {
        let (width, height) = resolution_size(name).unwrap_or((0, 0));
        (name != "native", width * height)
    });
    chosen
}

/// `graphics_options.closest_resolution(aspect, current, names)`.
pub fn closest_resolution(aspect: &str, current: &str, names: &[String]) -> Option<String> {
    let chosen = resolutions_for(aspect, names);
    if chosen.iter().any(|name| name == current) {
        return Some(current.to_string());
    }
    if chosen.is_empty() {
        return None;
    }
    let size = resolution_size(current).unwrap_or_else(|| {
        SIZES
            .iter()
            .find(|(name, _)| *name == "native")
            .map(|(_, size)| *size)
            .unwrap_or((1920, 1080))
    });
    let wanted = size.0 * size.1;
    chosen.into_iter().min_by_key(|name| {
        let (width, height) = resolution_size(name).unwrap_or((0, 0));
        (width * height - wanted).abs()
    })
}

/// `graphics_options.resolution_label(name, aspect)`.
pub fn resolution_label(name: &str, aspect: bool) -> String {
    let Some((width, height)) = resolution_size(name) else {
        return name.to_string();
    };
    let title = if name == "native" {
        Some("Native".to_string())
    } else if SIZES.iter().any(|(known, _)| *known == name) {
        Some(name.to_string())
    } else {
        None
    };
    let size = format!("{width} × {height}");
    let ratio = if aspect {
        Some(aspect_name(width, height))
    } else {
        None
    };
    let parts: Vec<String> = [title, Some(size), ratio].into_iter().flatten().collect();
    let mut label = parts.join(" · ");
    if beta_resolutions().contains(&name) {
        label.push_str(" (beta)");
    }
    label
}

/// `graphics_options.startup_options(ini, extra)`, normalised with the defaults.
pub fn startup_options(
    ini: &IndexMap<String, String>,
    extra: &[String],
) -> IndexMap<String, String> {
    let mut options = IndexMap::new();
    for (key, default) in DEFAULTS {
        options.insert(
            (*key).to_string(),
            ini.get(*key)
                .cloned()
                .unwrap_or_else(|| (*default).to_string()),
        );
    }
    let known = resolutions(extra);
    if !known
        .iter()
        .any(|name| Some(name) == options.get("render_resolution"))
    {
        options.insert("render_resolution".to_string(), "native".to_string());
    }
    let rates: Vec<String> = ENGINE_FPS.iter().map(ToString::to_string).collect();
    if !rates
        .iter()
        .any(|rate| Some(rate) == options.get("engine_fps"))
    {
        options.insert("engine_fps".to_string(), "120".to_string());
    }
    for key in ["deferred_readback", "stale_readback", "async_shaders"] {
        let value = options.get(key).cloned().unwrap_or_default();
        options.insert(
            key.to_string(),
            if value == "0" { "0" } else { "1" }.to_string(),
        );
    }
    options
}

fn value_truthy(value: Option<&Value>) -> bool {
    match value {
        None | Some(Value::Null) => false,
        Some(Value::Bool(flag)) => *flag,
        Some(Value::Number(number)) => number.as_f64().is_some_and(|value| value != 0.0),
        Some(Value::String(text)) => !text.is_empty(),
        Some(Value::Array(items)) => !items.is_empty(),
        Some(Value::Object(map)) => !map.is_empty(),
    }
}

fn options_to_value(options: &IndexMap<String, String>) -> Value {
    let mut map = Map::new();
    for (key, value) in options {
        map.insert(key.clone(), Value::String(value.clone()));
    }
    Value::Object(map)
}

fn value_to_options(value: &Value) -> Option<IndexMap<String, String>> {
    let map = value.as_object()?;
    let mut options = IndexMap::new();
    for (key, value) in map {
        options.insert(key.clone(), value.as_str()?.to_string());
    }
    Some(options)
}

/// `graphics_options.prepare(config, state_path, extra)`.
pub fn prepare(
    config: &Path,
    state_path: &Path,
    extra: &[String],
) -> Result<(IndexMap<String, String>, bool)> {
    let ini = read_ini(config);
    let state = crate::io::read_text(state_path)
        .ok()
        .and_then(|text| serde_json::from_str::<Value>(&text).ok());
    let mut state: Map<String, Value> = match state {
        Some(Value::Object(map)) => map,
        _ => Map::new(),
    };
    let mut options = startup_options(&ini, extra);
    let mut reverted = false;
    if ini.get("restart_unconfirmed").map(String::as_str) == Some("1") {
        let last_good = state.get("last_good").and_then(value_to_options);
        if value_truthy(state.get("attempt")) {
            if let Some(last_good) = last_good {
                options = startup_options(&last_good, extra);
                let mut updates = options.clone();
                updates.insert("restart_unconfirmed".to_string(), "0".to_string());
                write_keys(config, &updates)?;
                state.insert("attempt".to_string(), Value::Bool(false));
                reverted = true;
            } else {
                state.insert("attempt".to_string(), Value::Bool(true));
            }
        } else {
            state.insert("attempt".to_string(), Value::Bool(true));
        }
    } else {
        state = Map::new();
        state.insert("last_good".to_string(), options_to_value(&options));
        state.insert("attempt".to_string(), Value::Bool(false));
    }
    crate::io::write_text(state_path, &py::json_indent2(&Value::Object(state)))?;
    Ok((options, reverted))
}

/// `graphics_options.patch_names(names, options)`.
pub fn patch_names(names: &[String], options: &IndexMap<String, String>) -> Vec<String> {
    let mut names: Vec<String> = names
        .iter()
        .filter(|name| !name.starts_with(RESOLUTION_PREFIX) && !name.starts_with(FPS_PREFIX))
        .cloned()
        .collect();
    let resolution = options
        .get("render_resolution")
        .map(String::as_str)
        .unwrap_or("native");
    if resolution != "native" {
        names.retain(|name| name != TEXTURE_FIX);
        names.push(format!("{RESOLUTION_PREFIX} - {resolution}"));
    }
    let engine_fps = options
        .get("engine_fps")
        .map(String::as_str)
        .unwrap_or("120");
    if engine_fps != "60" {
        names.push(format!("{FPS_PREFIX} - {engine_fps} FPS"));
    }
    names
}

fn fps_rate(name: &str) -> Option<i64> {
    let rest = name.strip_prefix(FPS_PREFIX)?.strip_prefix(" - ")?;
    rest.split_whitespace().next()?.parse().ok()
}

/// `graphics_options.restrict_to_available(names, available)`; prints the skipped patches.
pub fn restrict_to_available(names: &[String], available: &[String]) -> Vec<String> {
    let mut kept: Vec<String> = names
        .iter()
        .filter(|name| available.contains(name))
        .cloned()
        .collect();
    let has_rates = available.iter().any(|name| fps_rate(name).is_some());
    for name in names {
        if available.contains(name) {
            continue;
        }
        if fps_rate(name).is_some() && !has_rates {
            continue; // a game without frame rate patches: nothing to report
        }
        println!("Patches: {name} is not available for this game build: skipped");
        if let Some(wanted) = fps_rate(name) {
            let lower: Vec<i64> = available
                .iter()
                .filter_map(|name| fps_rate(name))
                .filter(|rate| *rate <= wanted)
                .collect();
            if let Some(max) = lower.iter().max() {
                let replacement = format!("{FPS_PREFIX} - {max} FPS");
                println!("Patches: using {replacement} instead");
                kept.push(replacement);
            }
        }
    }
    kept
}

/// `graphics_options.applied_engine_fps(names)`.
pub fn applied_engine_fps(names: &[String]) -> i64 {
    names
        .iter()
        .filter_map(|name| fps_rate(name))
        .max()
        .unwrap_or(60)
}

/// `graphics_options.environment(options)`.
pub fn environment(options: &IndexMap<String, String>) -> IndexMap<String, String> {
    let mut out = IndexMap::new();
    for (env_name, key) in [
        (env::DEFERRED_READBACK, "deferred_readback"),
        (env::STALE_READBACK, "stale_readback"),
        (env::ASYNC_SHADERS, "async_shaders"),
    ] {
        out.insert(
            env_name.to_string(),
            options.get(key).cloned().unwrap_or_default(),
        );
    }
    out
}

fn parse_json_map(text: &str, flag: &str) -> Result<IndexMap<String, String>> {
    let value: Value =
        serde_json::from_str(text).map_err(|_| Error::usage(format!("{flag} needs JSON")))?;
    value_to_options(&value)
        .ok_or_else(|| Error::usage(format!("{flag} must be an object of strings")))
}

fn parse_json_list(text: &str, flag: &str) -> Result<Vec<String>> {
    let value: Value =
        serde_json::from_str(text).map_err(|_| Error::usage(format!("{flag} needs JSON")))?;
    let Some(items) = value.as_array() else {
        return Err(Error::usage(format!("{flag} must be a JSON array")));
    };
    items
        .iter()
        .map(|item| {
            item.as_str()
                .map(str::to_string)
                .ok_or_else(|| Error::usage(format!("{flag} must hold strings")))
        })
        .collect()
}

pub fn run(args: &[OsString]) -> Result<()> {
    let mut parts = args.iter();
    let Some(command) = parts.next().map(|arg| arg.to_string_lossy().into_owned()) else {
        return Err(Error::usage("graphics-options needs a command"));
    };
    let mut positional = Vec::new();
    let mut names_json = None;
    let mut options_json = None;
    let mut available_json = None;
    let mut result_json = None;
    let mut extra = Vec::new();
    while let Some(arg) = parts.next() {
        let text = arg.to_string_lossy().into_owned();
        match text.as_str() {
            "--names-json" => {
                names_json = Some(
                    parts
                        .next()
                        .ok_or_else(|| Error::usage("--names-json needs JSON"))?
                        .to_string_lossy()
                        .into_owned(),
                );
            }
            "--options-json" => {
                options_json = Some(
                    parts
                        .next()
                        .ok_or_else(|| Error::usage("--options-json needs JSON"))?
                        .to_string_lossy()
                        .into_owned(),
                );
            }
            "--available-json" => {
                available_json = Some(
                    parts
                        .next()
                        .ok_or_else(|| Error::usage("--available-json needs JSON"))?
                        .to_string_lossy()
                        .into_owned(),
                );
            }
            "--result-json" => {
                result_json = Some(PathBuf::from(
                    parts
                        .next()
                        .ok_or_else(|| Error::usage("--result-json needs a path"))?,
                ));
            }
            "--extra" => {
                extra.push(
                    parts
                        .next()
                        .ok_or_else(|| Error::usage("--extra needs a name"))?
                        .to_string_lossy()
                        .into_owned(),
                );
            }
            other if other.starts_with("--") => {
                return Err(Error::usage(format!("unrecognized argument {other}")));
            }
            other => positional.push(PathBuf::from(other)),
        }
    }
    match command.as_str() {
        "read-ini" => {
            let [path] = positional.as_slice() else {
                return Err(Error::usage("graphics-options read-ini <path>"));
            };
            let mut map = Map::new();
            for (key, value) in read_ini(path) {
                map.insert(key, Value::String(value));
            }
            println!("{}", py::json_indent2(&Value::Object(map)));
        }
        "prepare" => {
            let [config, state] = positional.as_slice() else {
                return Err(Error::usage(
                    "graphics-options prepare <config> <state-path> [--extra NAME]",
                ));
            };
            let (options, reverted) = prepare(config, state, &extra)?;
            let value = Value::Object(Map::from_iter([
                ("options".to_string(), options_to_value(&options)),
                ("reverted".to_string(), Value::Bool(reverted)),
            ]));
            println!("{}", py::json_indent2(&value));
        }
        "patch-names" => {
            let names = parse_json_list(
                names_json
                    .as_deref()
                    .ok_or_else(|| Error::usage("--names-json is required"))?,
                "--names-json",
            )?;
            let options = parse_json_map(
                options_json
                    .as_deref()
                    .ok_or_else(|| Error::usage("--options-json is required"))?,
                "--options-json",
            )?;
            let names: Vec<Value> = patch_names(&names, &options)
                .into_iter()
                .map(Value::String)
                .collect();
            println!("{}", py::json_indent2(&Value::Array(names)));
        }
        "restrict" => {
            let names = parse_json_list(
                names_json
                    .as_deref()
                    .ok_or_else(|| Error::usage("--names-json is required"))?,
                "--names-json",
            )?;
            let available = parse_json_list(
                available_json
                    .as_deref()
                    .ok_or_else(|| Error::usage("--available-json is required"))?,
                "--available-json",
            )?;
            let kept = restrict_to_available(&names, &available);
            let value = Value::Array(kept.into_iter().map(Value::String).collect());
            match result_json {
                Some(path) => crate::io::write_text(&path, &py::json_indent2(&value))?,
                None => println!("{}", py::json_indent2(&value)),
            }
        }
        "applied-engine-fps" => {
            let names = parse_json_list(
                names_json
                    .as_deref()
                    .ok_or_else(|| Error::usage("--names-json is required"))?,
                "--names-json",
            )?;
            println!("{}", applied_engine_fps(&names));
        }
        "environment" => {
            let options = parse_json_map(
                options_json
                    .as_deref()
                    .ok_or_else(|| Error::usage("--options-json is required"))?,
                "--options-json",
            )?;
            let mut map = Map::new();
            for (key, value) in environment(&options) {
                map.insert(key, Value::String(value));
            }
            println!("{}", py::json_indent2(&Value::Object(map)));
        }
        other => return Err(Error::usage(format!("unknown command {other:?}"))),
    }
    Ok(())
}

pub fn usage() -> &'static str {
    "graphics-options {read-ini|prepare|patch-names|restrict|applied-engine-fps|environment} ..."
}

#[cfg(test)]
#[allow(clippy::unwrap_used)]
mod tests {
    use super::*;
    use std::fs;

    fn map(pairs: &[(&str, &str)]) -> IndexMap<String, String> {
        pairs
            .iter()
            .map(|(key, value)| ((*key).to_string(), (*value).to_string()))
            .collect()
    }

    #[test]
    fn read_ini_skips_comments_and_keeps_last_value() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("sanctuary.ini");
        fs::write(
            &path,
            "# a=b\nrender_resolution = 1440p\nengine_fps=60\nengine_fps=240\n",
        )
        .unwrap();
        let values = read_ini(&path);
        assert_eq!(values["render_resolution"], "1440p");
        assert_eq!(values["engine_fps"], "240");
    }

    #[test]
    fn write_keys_keeps_other_lines_and_appends() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("sanctuary.ini");
        fs::write(&path, "# comment\nshow_fps=1\nengine_fps=60\n").unwrap();
        write_keys(&path, &map(&[("engine_fps", "240"), ("vsync", "0")])).unwrap();
        assert_eq!(
            fs::read_to_string(&path).unwrap().replace("\r\n", "\n"),
            "# comment\nshow_fps=1\nengine_fps=240\nvsync=0\n"
        );
        let missing = dir.path().join("missing.ini");
        write_keys(&missing, &map(&[("a", "1")])).unwrap();
        assert_eq!(
            fs::read_to_string(missing).unwrap().replace("\r\n", "\n"),
            "# sanctuary settings (in-game menu: Insert / R3+L2)\na=1\n"
        );
    }

    #[test]
    fn options_normalise_and_restore_confirmed_values() {
        let dir = tempfile::tempdir().unwrap();
        let config = dir.path().join("sanctuary.ini");
        let state = dir.path().join("graphics_state.json");
        fs::write(
            &config,
            "render_resolution=bogus\nengine_fps=75\nasync_shaders=2\n",
        )
        .unwrap();
        let (options, reverted) = prepare(&config, &state, &[]).unwrap();
        assert!(!reverted);
        assert_eq!(options["render_resolution"], "native");
        assert_eq!(options["engine_fps"], "120");
        assert_eq!(options["async_shaders"], "1");
        // A restart never confirmed: the first start records the attempt, the next one restores
        // the previous values and marks the ini confirmed.
        fs::write(
            &config,
            "render_resolution=4K\nengine_fps=240\nrestart_unconfirmed=1\n",
        )
        .unwrap();
        let (options, reverted) = prepare(&config, &state, &[]).unwrap();
        assert!(!reverted, "the first unconfirmed start records the attempt");
        assert_eq!(options["render_resolution"], "4K");
        let (options, reverted) = prepare(&config, &state, &[]).unwrap();
        assert!(reverted);
        assert_eq!(options["render_resolution"], "native");
        assert_eq!(options["engine_fps"], "120");
        assert!(!fs::read_to_string(&config)
            .unwrap()
            .contains("restart_unconfirmed=1"));
        let state_json: Value = serde_json::from_str(&fs::read_to_string(&state).unwrap()).unwrap();
        assert_eq!(state_json["attempt"], Value::Bool(false));
    }

    #[test]
    fn patch_names_and_restriction_match_the_python_rules() {
        let options = map(&[("render_resolution", "1440p"), ("engine_fps", "240")]);
        let names = patch_names(
            &[
                "Resolution Patch - 720p".to_string(),
                "Frame Rate Patch - 60 FPS".to_string(),
                TEXTURE_FIX.to_string(),
            ],
            &options,
        );
        assert_eq!(
            names,
            vec!["Resolution Patch - 1440p", "Frame Rate Patch - 240 FPS"]
        );
        let available = vec![
            "Resolution Patch - 1440p".to_string(),
            "Frame Rate Patch - 120 FPS".to_string(),
        ];
        let kept = restrict_to_available(
            &[
                "Resolution Patch - 4K".to_string(),
                "Frame Rate Patch - 240 FPS".to_string(),
            ],
            &available,
        );
        assert_eq!(kept, vec!["Frame Rate Patch - 120 FPS"]);
        assert_eq!(applied_engine_fps(&kept), 120);
    }

    #[test]
    fn labels_cover_the_ultrawide_sizes() {
        assert_eq!(
            resolution_label("native", true),
            "Native · 1920 × 1080 · 16:9"
        );
        assert_eq!(
            resolution_label("3440x1440", true),
            "3440 × 1440 · 21:9 (beta)"
        );
        assert_eq!(resolution_label("480p", false), "480p · 854 × 480");
    }
}
