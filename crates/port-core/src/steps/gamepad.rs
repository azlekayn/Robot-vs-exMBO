//! `scripts/gamepad.py`: the connected pad's glyph style, from the `sanctuary-probe --gamepad`
//! line. Pure text parsing; no SDL.

use std::ffi::OsString;
use std::path::PathBuf;

use indexmap::IndexMap;
use serde_json::{Map, Value};

use crate::error::{Error, Result};
use crate::py;

pub const STEP: &str = "gamepad";

/// SDL names are positions; a pad's face buttons are reported south/east/west/north.
pub const POSITIONS: &[(&str, &str)] =
    &[("a", "south"), ("b", "east"), ("x", "west"), ("y", "north")];
pub const STYLES: &[&str] = &["xbox", "nintendo", "keyboard"];

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Gamepad {
    pub style: String,
    /// The face buttons in `POSITIONS` order; a missing value stays `None`, as `dict.get` does.
    pub faces: IndexMap<String, Option<String>>,
    pub name: String,
}

/// `gamepad.parse_gamepad(output)`.
pub fn parse_gamepad(output: &str) -> Option<Gamepad> {
    for line in py::splitlines(output) {
        let Some(rest) = line.strip_prefix("Gamepad: type=") else {
            continue;
        };
        let rest = format!("type={rest}");
        let (fields, name) = match rest.split_once(" name=") {
            Some((fields, name)) => (fields, name),
            None => (rest.as_str(), ""),
        };
        let mut values = IndexMap::new();
        for field in fields.split_whitespace() {
            if let Some((key, value)) = field.split_once('=') {
                values.insert(key.to_string(), value.to_string());
            }
        }
        let kind = values.get("type").map_or("", String::as_str);
        let style = if kind.starts_with("ps") {
            "playstation"
        } else if kind.starts_with("switch")
            || kind.starts_with("joycon")
            || kind.starts_with("gamecube")
        {
            "nintendo"
        } else {
            "xbox"
        };
        let faces = POSITIONS
            .iter()
            .map(|(_, position)| ((*position).to_string(), values.get(*position).cloned()))
            .collect();
        return Some(Gamepad {
            style: style.to_string(),
            faces,
            name: name.trim().to_string(),
        });
    }
    None
}

/// `gamepad.resolve(choice, probe_output)`: `(style, faces, name)`.
pub fn resolve(
    choice: &str,
    probe_output: &str,
) -> (String, Option<IndexMap<String, Option<String>>>, String) {
    if STYLES.contains(&choice) {
        return (choice.to_string(), None, String::new());
    }
    if choice != "auto" {
        return ("playstation".to_string(), None, String::new());
    }
    match parse_gamepad(probe_output) {
        Some(pad) => (pad.style, Some(pad.faces), pad.name),
        None => ("keyboard".to_string(), None, String::new()),
    }
}

fn resolve_json(choice: &str, probe_output: &str) -> Value {
    let (style, faces, name) = resolve(choice, probe_output);
    let faces = match faces {
        None => Value::Null,
        Some(faces) => {
            let mut object = Map::new();
            for (position, value) in faces {
                object.insert(position, value.map_or(Value::Null, Value::String));
            }
            Value::Object(object)
        }
    };
    Value::Array(vec![Value::String(style), faces, Value::String(name)])
}

pub fn run(args: &[OsString]) -> Result<()> {
    let mut parts = args.iter();
    let Some(command) = parts.next().map(|arg| arg.to_string_lossy()) else {
        return Err(Error::usage("gamepad needs a command"));
    };
    match command.as_ref() {
        "resolve" => {
            let Some(choice) = parts.next() else {
                return Err(Error::usage(
                    "gamepad resolve <choice> [--probe-output <text>]",
                ));
            };
            let mut output = String::new();
            while let Some(arg) = parts.next() {
                match arg.to_string_lossy().as_ref() {
                    "--probe-output" => {
                        let Some(value) = parts.next() else {
                            return Err(Error::usage("--probe-output needs text"));
                        };
                        output = value.to_string_lossy().into_owned();
                    }
                    "--probe-output-file" => {
                        let Some(value) = parts.next() else {
                            return Err(Error::usage("--probe-output-file needs a path"));
                        };
                        output = crate::io::read_text(&PathBuf::from(value))?;
                    }
                    other => return Err(Error::usage(format!("unrecognized argument {other}"))),
                }
            }
            println!(
                "{}",
                py::json_indent2(&resolve_json(&choice.to_string_lossy(), &output))
            );
        }
        "parse" => {
            let mut output = String::new();
            while let Some(arg) = parts.next() {
                match arg.to_string_lossy().as_ref() {
                    "--probe-output" => {
                        let Some(value) = parts.next() else {
                            return Err(Error::usage("--probe-output needs text"));
                        };
                        output = value.to_string_lossy().into_owned();
                    }
                    "--probe-output-file" => {
                        let Some(value) = parts.next() else {
                            return Err(Error::usage("--probe-output-file needs a path"));
                        };
                        output = crate::io::read_text(&PathBuf::from(value))?;
                    }
                    other => return Err(Error::usage(format!("unrecognized argument {other}"))),
                }
            }
            let value = match parse_gamepad(&output) {
                Some(pad) => {
                    let mut object = Map::new();
                    object.insert("style".to_string(), Value::String(pad.style));
                    let mut faces = Map::new();
                    for (position, value) in pad.faces {
                        faces.insert(position, value.map_or(Value::Null, Value::String));
                    }
                    object.insert("faces".to_string(), Value::Object(faces));
                    object.insert("name".to_string(), Value::String(pad.name));
                    Value::Object(object)
                }
                None => Value::Null,
            };
            println!("{}", py::json_indent2(&value));
        }
        other => return Err(Error::usage(format!("unknown command {other:?}"))),
    }
    Ok(())
}

pub fn usage() -> &'static str {
    "gamepad {resolve|parse} ..."
}

#[cfg(test)]
#[allow(clippy::unwrap_used)]
mod tests {
    use super::*;

    #[test]
    fn parses_an_xbox_line() {
        let pad = parse_gamepad(
            "GPU: ok\nGamepad: type=xbox south=a east=b west=x north=y name=8BitDo controller\n",
        )
        .unwrap();
        assert_eq!(pad.style, "xbox");
        assert_eq!(pad.name, "8BitDo controller");
        assert_eq!(pad.faces["south"].as_deref(), Some("a"));
    }

    #[test]
    fn resolve_auto_without_a_pad_is_keyboard() {
        assert_eq!(
            resolve("auto", ""),
            ("keyboard".to_string(), None, String::new())
        );
        assert_eq!(
            resolve("xbox", "anything"),
            ("xbox".to_string(), None, String::new())
        );
        assert_eq!(
            resolve("weird", ""),
            ("playstation".to_string(), None, String::new())
        );
    }

    #[test]
    fn switch_is_nintendo_and_ps_is_playstation() {
        let pad = parse_gamepad("Gamepad: type=switch name=\n").unwrap();
        assert_eq!(pad.style, "nintendo");
        let pad = parse_gamepad("Gamepad: type=ps5 name=PS5 pad\n").unwrap();
        assert_eq!(pad.style, "playstation");
    }
}
