//! `scripts/game_profiles.py`: per-title settings from `sce_sys/param.sfo`, the bundled modules
//! that actually exist in the dump, and the profile's default environment.

use std::ffi::OsString;
use std::path::{Path, PathBuf};

use serde_json::{Map, Value};

use crate::env;
use crate::error::{Error, Result};
use crate::game_files;
use crate::sfo;

pub const STEP: &str = "game-profiles";

const MBON_NAME: &str = "Mobile Suit Gundam Extreme VS. Maxi Boost ON";
const MBON_MODULES: &[&str] = &["libc.prx", "libSceFios2.prx", "libSceNpToolkit2.prx"];
/// The engine drains the GPU at the end of every frame; mailbox presents and no end-of-frame
/// drain let the next submit wait instead. The resolutions are the ones `patches/MBON.xml` sizes.
const MBON_ENV: &[(&str, &str)] = &[
    (env::VSYNC, "0"),
    (env::SUBMITDONE_IDLE, "0"),
    (env::MOUSE_FREE, "1"),
    (env::ALLOWED_RESOLUTIONS, "native;720p;900p;1440p;1800p"),
];

const DEFAULT_MODULES: &[&str] = &["libc.prx", "libSceFios2.prx"];

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Profile {
    pub name: Option<&'static str>,
    pub modules: Vec<&'static str>,
    pub env: Vec<(&'static str, &'static str)>,
}

/// `game_profiles.title_id(game)`: `TITLE_ID`, or `None` when the SFO cannot be read.
pub fn title_id(game: &Path) -> Option<String> {
    sfo::game_sfo(game).text("TITLE_ID").map(str::to_string)
}

/// `game_profiles.module_path(game, name)`: `sce_module/<name>`, else the folder's root.
pub fn module_path(game: &Path, name: &str) -> Option<PathBuf> {
    module_path_in(&game_files::layers(game), name)
}

/// [`module_path`] with the base passed explicitly.
pub fn module_path_with(game: &Path, name: &str, lower: Option<&Path>) -> Option<PathBuf> {
    module_path_in(&game_files::layers_with(game, lower), name)
}

/// Both spellings of a bundled module, searched in every layer (update first, then the base).
fn module_path_in(layers: &[PathBuf], name: &str) -> Option<PathBuf> {
    for relative in [Path::new("sce_module").join(name), PathBuf::from(name)] {
        for layer in layers {
            let candidate = layer.join(&relative);
            if candidate.is_file() {
                return Some(candidate);
            }
        }
    }
    None
}

/// `game_profiles.profile(game)`: the title's profile with only the modules the dump ships.
pub fn profile(game: &Path) -> Profile {
    let values = sfo::game_sfo(game);
    let (name, modules, profile_env) = match values.text("TITLE_ID").unwrap_or("") {
        "CUSA18683" | "CUSA18758" | "CUSA15006" => {
            (Some(MBON_NAME), MBON_MODULES, MBON_ENV.to_vec())
        }
        _ => (None, DEFAULT_MODULES, Vec::new()),
    };
    Profile {
        name,
        modules: modules
            .iter()
            .copied()
            .filter(|module| module_path(game, module).is_some())
            .collect(),
        env: profile_env,
    }
}

impl Profile {
    /// The dict `run.py` receives (key order as the Python literal).
    pub fn to_json(&self) -> Value {
        let mut object = Map::new();
        object.insert(
            "name".to_string(),
            self.name
                .map_or(Value::Null, |name| Value::String(name.to_string())),
        );
        object.insert(
            "modules".to_string(),
            Value::Array(
                self.modules
                    .iter()
                    .map(|module| Value::String((*module).to_string()))
                    .collect(),
            ),
        );
        if !self.env.is_empty() {
            let mut env_object = Map::new();
            for (key, value) in &self.env {
                env_object.insert((*key).to_string(), Value::String((*value).to_string()));
            }
            object.insert("env".to_string(), Value::Object(env_object));
        }
        Value::Object(object)
    }
}

pub fn run(args: &[OsString]) -> Result<()> {
    let mut parts = args.iter();
    let Some(command) = parts.next().map(|arg| arg.to_string_lossy()) else {
        return Err(Error::usage("game-profiles needs a command"));
    };
    let rest: Vec<PathBuf> = parts.map(PathBuf::from).collect();
    match command.as_ref() {
        "profile" => {
            let [game] = rest.as_slice() else {
                return Err(Error::usage("game-profiles profile <game>"));
            };
            println!("{}", crate::py::json_indent2(&profile(game).to_json()));
        }
        "title-id" => {
            let [game] = rest.as_slice() else {
                return Err(Error::usage("game-profiles title-id <game>"));
            };
            println!(
                "{}",
                crate::py::json_indent2(&title_id(game).map_or(Value::Null, Value::String))
            );
        }
        "module-path" => {
            let [game, name] = rest.as_slice() else {
                return Err(Error::usage("game-profiles module-path <game> <name>"));
            };
            let name = name.to_string_lossy();
            println!(
                "{}",
                crate::py::json_indent2(
                    &module_path(game, &name)
                        .map(|path| Value::String(crate::io::show(&path)))
                        .unwrap_or(Value::Null)
                )
            );
        }
        other => return Err(Error::usage(format!("unknown command {other:?}"))),
    }
    Ok(())
}

pub fn usage() -> &'static str {
    "game-profiles {profile|title-id|module-path} <game> [name]"
}

#[cfg(test)]
#[allow(clippy::unwrap_used)]
mod tests {
    use super::*;

    fn game(title: &str) -> tempfile::TempDir {
        let dir = tempfile::tempdir().unwrap();
        std::fs::create_dir_all(dir.path().join("sce_sys")).unwrap();
        std::fs::create_dir_all(dir.path().join("sce_module")).unwrap();
        let mut sfo = crate::sfo::sample_sfo();
        if title != "CUSA18758" {
            let text = title.as_bytes();
            let original = b"CUSA18758";
            let at = sfo
                .windows(original.len())
                .position(|window| window == original)
                .unwrap();
            sfo[at..at + text.len()].copy_from_slice(text);
        }
        std::fs::write(dir.path().join("sce_sys/param.sfo"), sfo).unwrap();
        dir
    }

    #[test]
    fn known_title_keeps_only_shipped_modules() {
        for title in ["CUSA18758", "CUSA18683", "CUSA15006"] {
            let dir = game(title);
            std::fs::write(dir.path().join("sce_module/libc.prx"), b"").unwrap();
            std::fs::write(dir.path().join("libSceFios2.prx"), b"").unwrap();
            let profile = profile(dir.path());
            assert_eq!(profile.name, Some(MBON_NAME), "{title}");
            assert_eq!(
                profile.modules,
                vec!["libc.prx", "libSceFios2.prx"],
                "{title}"
            );
            assert_eq!(profile.env.len(), 4, "{title}");
        }
    }

    #[test]
    fn a_base_module_is_found_when_the_update_has_no_sce_module() {
        let update = game("CUSA18683");
        let base = game("CUSA18683");
        std::fs::create_dir_all(base.path().join("sce_module")).unwrap();
        std::fs::write(base.path().join("sce_module/libc.prx"), b"").unwrap();
        assert_eq!(
            module_path_with(update.path(), "libc.prx", Some(base.path())),
            Some(base.path().join("sce_module/libc.prx"))
        );
    }

    #[test]
    fn unknown_title_uses_the_default() {
        let dir = game("CUSA00000");
        std::fs::write(dir.path().join("sce_module/libc.prx"), b"").unwrap();
        let profile = profile(dir.path());
        assert_eq!(profile.name, None);
        assert_eq!(profile.modules, vec!["libc.prx"]);
        assert!(profile.env.is_empty());
    }
}
