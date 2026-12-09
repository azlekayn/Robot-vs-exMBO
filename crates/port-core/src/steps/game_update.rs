//! `scripts/game_update.py`: a read-only view of a dumped base game with its separate update
//! laid over it. `layered` is the default (the runtime reads the update in place; nothing is
//! copied); `create_view` makes a linked folder for tools that need one.

use std::collections::HashMap;
use std::ffi::OsString;
use std::fs;
use std::io;
use std::path::{Component, Path, PathBuf};
use std::time::{SystemTime, UNIX_EPOCH};

use serde_json::Value;

use crate::error::{Error, Result};
use crate::io as files;
use crate::link::{self, Linker};
use crate::py;
use crate::sfo;

pub const STEP: &str = "game-update";
pub const VIEW_PREFIXES: &[&str] = &["game-update-", "mod-game-"];

/// `Path.resolve()` without requiring the path to exist: canonical when possible, otherwise an
/// absolute, lexically normalised path.
pub fn resolve_path(path: &Path) -> PathBuf {
    if let Ok(canonical) = fs::canonicalize(path) {
        return files::plain_path(canonical);
    }
    let absolute = if path.is_absolute() {
        path.to_path_buf()
    } else {
        std::env::current_dir()
            .unwrap_or_else(|_| PathBuf::from("."))
            .join(path)
    };
    let mut out = PathBuf::new();
    for component in absolute.components() {
        match component {
            Component::CurDir => {}
            Component::ParentDir => {
                out.pop();
            }
            other => out.push(other),
        }
    }
    out
}

fn game_title_id(game: &Path) -> Option<String> {
    sfo::game_sfo(game)
        .text("TITLE_ID")
        .filter(|id| !id.is_empty())
        .map(str::to_string)
}

/// `game_update.check_pair(base, update)`.
pub fn check_pair(base: &Path, update: &Path) -> Result<(PathBuf, PathBuf)> {
    let base = resolve_path(base);
    let update = resolve_path(update);
    let base_id = game_title_id(&base);
    let update_id = game_title_id(&update);
    if base_id.is_none() || base_id != update_id {
        let show = |id: &Option<String>| id.clone().unwrap_or_else(|| "None".to_string());
        return Err(Error::message(format!(
            "Game and update are not the same title: {} / {}",
            show(&base_id),
            show(&update_id)
        )));
    }
    if base == update || update.starts_with(&base) || base.starts_with(&update) {
        return Err(Error::message(
            "Choose two separate folders for the game and its update",
        ));
    }
    if !crate::game_files::file_with(&update, Some(&base), "eboot.bin").is_file() {
        return Err(Error::message(
            "The update folder and the game folder have no eboot.bin",
        ));
    }
    Ok((base, update))
}

/// `game_update.layered(base, update, out)`: validate, clean older views, return the update folder.
pub fn layered(base: &Path, update: &Path, out: &Path) -> Result<PathBuf> {
    let (_base, update) = check_pair(base, update)?;
    fs::create_dir_all(out)?;
    remove_leftovers(out);
    Ok(update)
}

/// `game_update.game_file(layers, relative)`: the first layer that has the file.
pub fn game_file(layers: &[PathBuf], relative: &Path) -> PathBuf {
    for layer in layers {
        let candidate = layer.join(relative);
        if candidate.exists() {
            return candidate;
        }
    }
    layers
        .first()
        .map(|layer| layer.join(relative))
        .unwrap_or_else(|| relative.to_path_buf())
}

/// `game_update.create_view(base, update, out)`: link the base, then overlay the update.
pub fn create_view(base: &Path, update: &Path, out: &Path) -> Result<PathBuf> {
    let (base, update) = check_pair(base, update)?;
    fs::create_dir_all(out)?;
    remove_leftovers(out);
    let target = make_temp_dir(out)?;
    let mut linker = Linker::default();
    let result = (|| -> Result<()> {
        for entry in fs::read_dir(&base)? {
            let entry = entry?;
            linker.make_link(&target.join(entry.file_name()), &entry.path())?;
        }
        overlay(&update, &target, &mut linker)?;
        Ok(())
    })();
    if let Err(error) = result {
        files::remove_tree(&target);
        return Err(error);
    }
    if linker.copied_files > 0 {
        println!(
            "Game and update: {} files ({:.1} GB) had to be copied: the drive of {} supports no \
             links (exFAT or FAT32?). Put the port and the game on an NTFS drive, or install the \
             update into the game folder, to start without copying.",
            linker.copied_files,
            linker.copied_bytes as f64 / 2f64.powi(30),
            files::show(out)
        );
    }
    Ok(target)
}

fn make_temp_dir(out: &Path) -> io::Result<PathBuf> {
    let nanos = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|duration| duration.subsec_nanos())
        .unwrap_or(0);
    for attempt in 0..1000u32 {
        let name = format!(
            "game-update-{:08x}",
            (nanos ^ std::process::id().wrapping_mul(2654435761) ^ attempt.wrapping_mul(40503))
        );
        let path = out.join(name);
        // tempfile.mkdtemp creates the folder 0700; keep the view private like the Python step.
        #[cfg(unix)]
        let created = {
            use std::os::unix::fs::DirBuilderExt;
            std::fs::DirBuilder::new().mode(0o700).create(&path)
        };
        #[cfg(not(unix))]
        let created = fs::create_dir(&path);
        match created {
            Ok(()) => return Ok(path),
            Err(error) if error.kind() == io::ErrorKind::AlreadyExists => continue,
            Err(error) => return Err(error),
        }
    }
    Err(io::Error::new(
        io::ErrorKind::AlreadyExists,
        "could not make a unique game-update folder",
    ))
}

/// `game_update.overlay(source, dest)`: source's files replace dest's, folders merge, names match
/// without regard to case; a linked base folder is expanded before it is merged.
fn overlay(source: &Path, dest: &Path, linker: &mut Linker) -> Result<()> {
    let mut entries: HashMap<String, PathBuf> = HashMap::new();
    for entry in fs::read_dir(dest)? {
        let entry = entry?;
        entries.insert(
            py::casefold(&entry.file_name().to_string_lossy()),
            entry.path(),
        );
    }
    for entry in fs::read_dir(source)? {
        let entry = entry?;
        let item = entry.path();
        let name = entry.file_name();
        let casefold = py::casefold(&name.to_string_lossy());
        let matched = entries
            .get(&casefold)
            .cloned()
            .unwrap_or_else(|| dest.join(&name));
        if item.is_dir() && matched.exists() && matched.is_dir() {
            if link::is_link(&matched) {
                // a linked folder of the base: replace the link by a merged copy
                let inner = fs::canonicalize(&matched)?;
                link::remove_link(&matched)?;
                fs::create_dir(&matched)?;
                for child in fs::read_dir(&inner)? {
                    let child = child?;
                    linker.make_link(&matched.join(child.file_name()), &child.path())?;
                }
            }
            overlay(&item, &matched, linker)?;
        } else {
            if matched.exists() || link::is_link(&matched) {
                files::remove_tree(&matched);
            }
            linker.make_link(&matched, &item)?;
        }
    }
    Ok(())
}

/// `game_update.remove(path)`: a file, link or folder removed without following links.
pub fn remove(path: &Path) {
    files::remove_tree(path);
}

/// `game_update.remove_leftovers(out)`: views of earlier starts that were not cleaned up.
pub fn remove_leftovers(out: &Path) {
    for prefix in VIEW_PREFIXES {
        let Ok(entries) = fs::read_dir(out) else {
            continue;
        };
        let mut names: Vec<String> = entries
            .flatten()
            .map(|entry| entry.file_name().to_string_lossy().into_owned())
            .collect();
        names.sort();
        for name in names {
            if !name.starts_with(prefix) {
                continue;
            }
            let stale = out.join(&name);
            if !stale.is_dir() || link::is_link(&stale) {
                continue;
            }
            if let Err(error) = remove_view(&stale) {
                println!("Could not remove {}: {error}", files::show(&stale));
            } else {
                println!("Removed a combined game folder left by an earlier start: {name}");
            }
        }
    }
}

/// `game_update.remove_view(path)`.
pub fn remove_view(path: &Path) -> io::Result<()> {
    if !path.exists() {
        return Ok(());
    }
    let metadata = fs::symlink_metadata(path)?;
    if metadata.file_type().is_symlink() {
        return link::remove_link(path);
    }
    if metadata.is_dir() {
        for entry in fs::read_dir(path)? {
            let entry = entry?;
            let child = entry.path();
            let child_metadata = fs::symlink_metadata(&child)?;
            if child_metadata.file_type().is_symlink() {
                link::remove_link(&child)?;
            } else if child_metadata.is_dir() {
                remove_view(&child)?;
            } else {
                fs::remove_file(&child)?;
            }
        }
        return fs::remove_dir(path);
    }
    fs::remove_file(path)
}

fn print_path(path: &Path, result_json: Option<&Path>) -> Result<()> {
    let value = Value::String(files::show(path));
    match result_json {
        Some(target) => crate::io::write_text(target, &py::json_indent2(&value))?,
        None => println!("{}", py::json_indent2(&value)),
    }
    Ok(())
}

pub fn run(args: &[OsString]) -> Result<()> {
    let mut parts = args.iter();
    let Some(command) = parts.next().map(|arg| arg.to_string_lossy().into_owned()) else {
        return Err(Error::usage("game-update needs a command"));
    };
    let mut positional = Vec::new();
    let mut result_json = None;
    while let Some(arg) = parts.next() {
        let text = arg.to_string_lossy().into_owned();
        match text.as_str() {
            "--result-json" => {
                result_json = Some(PathBuf::from(
                    parts
                        .next()
                        .ok_or_else(|| Error::usage("--result-json needs a path"))?,
                ));
            }
            other if other.starts_with("--") => {
                return Err(Error::usage(format!("unrecognized argument {other}")));
            }
            other => positional.push(PathBuf::from(other)),
        }
    }
    match command.as_str() {
        "check-pair" => {
            let [base, update] = positional.as_slice() else {
                return Err(Error::usage("game-update check-pair <base> <update>"));
            };
            let (base, update) = check_pair(base, update)?;
            let value = Value::Array(vec![
                Value::String(files::show(&base)),
                Value::String(files::show(&update)),
            ]);
            println!("{}", py::json_indent2(&value));
        }
        "layered" => {
            let [base, update, out] = positional.as_slice() else {
                return Err(Error::usage("game-update layered <base> <update> <out>"));
            };
            let update = layered(base, update, out)?;
            print_path(&update, result_json.as_deref())?;
        }
        "create-view" => {
            let [base, update, out] = positional.as_slice() else {
                return Err(Error::usage(
                    "game-update create-view <base> <update> <out>",
                ));
            };
            let view = create_view(base, update, out)?;
            print_path(&view, result_json.as_deref())?;
        }
        "game-file" => {
            let Some((relative, layers)) = positional.split_first() else {
                return Err(Error::usage("game-update game-file <relative> <layer>..."));
            };
            let path = game_file(layers, relative);
            println!("{}", py::json_indent2(&Value::String(files::show(&path))));
        }
        "remove-view" => {
            let [path] = positional.as_slice() else {
                return Err(Error::usage("game-update remove-view <path>"));
            };
            remove_view(path)?;
        }
        "remove-leftovers" => {
            let [out] = positional.as_slice() else {
                return Err(Error::usage("game-update remove-leftovers <out>"));
            };
            remove_leftovers(out);
        }
        other => return Err(Error::usage(format!("unknown command {other:?}"))),
    }
    Ok(())
}

pub fn usage() -> &'static str {
    "game-update {check-pair|layered|create-view|game-file|remove-view|remove-leftovers} ..."
}

#[cfg(test)]
#[allow(clippy::unwrap_used)]
mod tests {
    use super::*;

    fn game(title: &str) -> tempfile::TempDir {
        let dir = tempfile::tempdir().unwrap();
        fs::create_dir_all(dir.path().join("sce_sys")).unwrap();
        let mut sfo = crate::sfo::sample_sfo();
        let bytes = title.as_bytes();
        let original = b"CUSA18758";
        let at = sfo
            .windows(original.len())
            .position(|window| window == original)
            .unwrap();
        sfo[at..at + bytes.len()].copy_from_slice(bytes);
        fs::write(dir.path().join("sce_sys/param.sfo"), sfo).unwrap();
        fs::write(dir.path().join("eboot.bin"), b"base").unwrap();
        dir
    }

    #[test]
    fn check_pair_requires_the_same_title_and_separate_folders() {
        let base = game("CUSA18758");
        let update = game("CUSA18758");
        assert!(check_pair(base.path(), update.path()).is_ok());
        let other = game("CUSA18683");
        let error = check_pair(base.path(), other.path()).unwrap_err();
        assert!(error
            .to_string()
            .contains("not the same title: CUSA18758 / CUSA18683"));
        let error = check_pair(base.path(), base.path()).unwrap_err();
        assert!(error.to_string().contains("separate folders"));
        let empty = tempfile::tempdir().unwrap();
        let error = check_pair(base.path(), empty.path()).unwrap_err();
        assert!(error.to_string().contains("not the same title"));
    }

    #[test]
    fn check_pair_accepts_an_update_without_eboot_when_the_base_has_it() {
        let base = game("CUSA18758");
        let update = game("CUSA18758");
        fs::remove_file(update.path().join("eboot.bin")).unwrap();
        assert!(check_pair(base.path(), update.path()).is_ok());
    }

    #[test]
    fn layered_cleans_old_views_and_returns_the_update() {
        let base = game("CUSA18758");
        let update = game("CUSA18758");
        let out = tempfile::tempdir().unwrap();
        fs::create_dir_all(out.path().join("game-update-old")).unwrap();
        fs::write(out.path().join("game-update-old/junk"), b"x").unwrap();
        let result = layered(base.path(), update.path(), out.path()).unwrap();
        assert_eq!(result, resolve_path(update.path()));
        assert!(!out.path().join("game-update-old").exists());
    }

    #[test]
    fn create_view_links_the_base_and_overlays_the_update() {
        let base = game("CUSA18758");
        fs::create_dir_all(base.path().join("data/sub")).unwrap();
        fs::write(base.path().join("data/sub/base.txt"), b"base").unwrap();
        let update = game("CUSA18758");
        fs::create_dir_all(update.path().join("data/sub")).unwrap();
        fs::write(update.path().join("data/sub/new.txt"), b"new").unwrap();
        let out = tempfile::tempdir().unwrap();
        let view = create_view(base.path(), update.path(), out.path()).unwrap();
        assert_eq!(fs::read(view.join("data/sub/base.txt")).unwrap(), b"base");
        assert_eq!(fs::read(view.join("data/sub/new.txt")).unwrap(), b"new");
        remove_view(&view).unwrap();
        assert!(!view.exists());
        assert!(base.path().exists(), "the dumps are untouched");
    }

    #[test]
    fn game_file_takes_the_first_layer() {
        let first = PathBuf::from("/missing");
        let second = PathBuf::from("/etc");
        assert_eq!(
            game_file(&[first, second], Path::new("hosts")),
            PathBuf::from("/etc/hosts")
        );
    }
}
