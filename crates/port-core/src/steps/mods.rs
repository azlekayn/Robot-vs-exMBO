//! `scripts/mods.py`: merge loose-file mods through links, preserving the game and mod files.
//!
//! Everything here reads user-supplied folders and archives, so it is treated as hostile input:
//! mod links (symlinks/junctions) are refused, zip members are validated against absolute paths,
//! `..`, drive letters, NULs and trailing dots/spaces, sizes are bounded, and every extraction
//! destination is re-checked to stay inside the mod's own folder. The overlay only ever writes
//! under `--out`; the game and the mods are only read (a mod zip is unpacked beside itself, as
//! the Python implementation does).
//!
//! Behaviour mirrors `mods.py`, including its case-insensitive name matching and its error text.

use std::collections::{BTreeSet, HashMap};
use std::ffi::{OsStr, OsString};
use std::fs::{self, File};
use std::io::{self, Read};
use std::path::{Component, Path, PathBuf};

use serde_json::{Map, Value};

use crate::error::{Error, Result};
use crate::io as fileio;
use crate::py;

pub const STEP: &str = "mods";

/// Top-level folders a mod may shadow (casefolded).
const GAME_ROOTS: [&str; 3] = ["dvdroot_ps4", "cpks", "data"];
/// Never replaced through the overlay: executable patches go through the patch compiler.
const PROTECTED: [&str; 3] = ["eboot.bin", "sce_module", "sce_sys"];
/// Files beside a mod's game folders that only describe it.
const METADATA: [&str; 7] = [".txt", ".md", ".jpg", ".jpeg", ".png", ".ini", ".json"];
const IMAGES: [&str; 3] = [".png", ".jpg", ".jpeg"];
const FIRST_IMAGES: [&str; 3] = ["preview", "cover", "screenshot"];
const ZIP_STAMP: &str = ".from-zip";
/// Bytes a mod zip may unpack to (a zip bomb is refused). The 2 GiB total is generous for a
/// single mod (a whole-CPK replacement is usually well under 1 GiB) while keeping extraction
/// bounded; a real mod that needs more is visible as a clear error, not a hang.
const ZIP_MAX_TOTAL: u64 = 2 << 30;
/// Bytes one member may unpack to.
const ZIP_MAX_MEMBER: u64 = 1 << 30;
/// Bytes the compressed archive may occupy on disk.
const ZIP_MAX_COMPRESSED: u64 = 2 << 30;
/// Members one archive may hold.
const ZIP_MAX_ENTRIES: usize = 10_000;
/// Uncompressed:compressed ratio allowed for a member (and the archive) above the floor.
const ZIP_MAX_RATIO: u64 = 200;
/// Ratios below this size are not suspicious (headers and tiny files compress oddly).
const ZIP_RATIO_FLOOR: u64 = 1 << 20;
/// `content_root`/`patch_files` recurse through one wrapper folder; a hostile tree must not
/// exhaust the stack (Python stops at its recursion limit).
const MAX_WRAPPER_DEPTH: usize = 32;

fn fold(text: &str) -> String {
    py::casefold(text)
}

fn name_of(path: &Path) -> String {
    path.file_name()
        .map(|name| name.to_string_lossy().into_owned())
        .unwrap_or_default()
}

fn suffix_of(path: &Path) -> String {
    path.extension()
        .map(|extension| format!(".{}", extension.to_string_lossy().to_lowercase()))
        .unwrap_or_default()
}

fn stem_of(path: &Path) -> String {
    path.file_stem()
        .map(|stem| stem.to_string_lossy().into_owned())
        .unwrap_or_default()
}

/// `name` inside `folder`, matching an existing entry case-insensitively.
fn child(folder: &Path, name: &str) -> PathBuf {
    if folder.is_dir() {
        if let Ok(entries) = fs::read_dir(folder) {
            for entry in entries.flatten() {
                if fold(&entry.file_name().to_string_lossy()) == fold(name) {
                    return entry.path();
                }
            }
        }
    }
    folder.join(name)
}

fn roots_set(game: Option<&Path>) -> BTreeSet<String> {
    let mut roots: BTreeSet<String> = GAME_ROOTS.iter().map(|root| fold(root)).collect();
    let Some(game) = game else {
        return roots;
    };
    if !game.is_dir() {
        return roots;
    }
    if let Ok(entries) = fs::read_dir(game) {
        for entry in entries.flatten() {
            let path = entry.path();
            if path.is_dir() {
                let name = fold(&entry.file_name().to_string_lossy());
                if !PROTECTED.contains(&name.as_str()) {
                    roots.insert(name);
                }
            }
        }
    }
    roots
}

fn has_game_root(folder: &Path, roots: &BTreeSet<String>) -> bool {
    if !folder.is_dir() {
        return false;
    }
    fs::read_dir(folder)
        .map(|entries| {
            entries.flatten().any(|entry| {
                let path = entry.path();
                path.is_dir() && roots.contains(&fold(&entry.file_name().to_string_lossy()))
            })
        })
        .unwrap_or(false)
}

/// Where a mod file lands: in a game without `dvdroot_ps4` (`flat`), a mod's `dvdroot_ps4/`
/// prefix is dropped so `dvdroot_ps4/CPKs/...` replaces `CPKs/...`; executable/system folders
/// are refused.
fn game_path(relative: &Path, flat: bool) -> Result<PathBuf> {
    let mut relative = relative.to_path_buf();
    if flat {
        let parts: Vec<&OsStr> = relative.iter().collect();
        if parts.len() > 1 && fold(&parts[0].to_string_lossy()) == "dvdroot_ps4" {
            relative = parts[1..].iter().collect();
        }
    }
    let Some(first) = relative.iter().next() else {
        return Err(Error::message("empty mod path"));
    };
    for part in &relative {
        let text = part.to_string_lossy();
        let unsafe_name = text == ".."
            || text.contains(':')
            || text.contains('\0')
            || text.trim_end_matches([' ', '.']) != text
            || crate::io::is_reserved_name(&text);
        if unsafe_name {
            return Err(Error::message(format!(
                "unsafe path in the mod: {}",
                relative.display()
            )));
        }
    }
    if PROTECTED.contains(&fold(&first.to_string_lossy()).as_str()) {
        return Err(Error::message(format!(
            "Executable/system replacement is unsupported: {}",
            relative.display()
        )));
    }
    Ok(relative)
}

/// Where a mod's files are, or `None`: the folder itself, `<mod>/app0`, or one wrapper folder
/// around either.
fn content_root(folder: &Path, roots: &BTreeSet<String>) -> Option<PathBuf> {
    content_root_depth(folder, roots, 0)
}

fn content_root_depth(folder: &Path, roots: &BTreeSet<String>, depth: usize) -> Option<PathBuf> {
    if depth > MAX_WRAPPER_DEPTH || !folder.is_dir() {
        return None;
    }
    for wrapper in ["", "app0"] {
        let base = if wrapper.is_empty() {
            folder.to_path_buf()
        } else {
            child(folder, wrapper)
        };
        if has_game_root(&base, roots) {
            return Some(base);
        }
    }
    let entries: Vec<PathBuf> = fs::read_dir(folder)
        .ok()?
        .flatten()
        .map(|entry| entry.path())
        .filter(|path| !name_of(path).starts_with('.'))
        .collect();
    let folders: Vec<&PathBuf> = entries.iter().filter(|path| path.is_dir()).collect();
    let other_file = entries
        .iter()
        .any(|path| path.is_file() && !METADATA.contains(&suffix_of(path).as_str()));
    if folders.len() == 1 && !other_file {
        return content_root_depth(folders[0], roots, depth + 1);
    }
    None
}

/// What the launcher shows for a mod, from an optional `mod.json`, a readme and pictures.
fn mod_info(folder: &Path, game: Option<&Path>) -> Result<Value> {
    let roots = roots_set(game);
    let layout = content_root(folder, &roots);
    let mut places = vec![folder.to_path_buf()];
    if let Some(base) = &layout {
        if base != folder {
            places.push(base.clone());
        }
    }
    let mut info = Map::new();
    info.insert("name".to_string(), Value::String(name_of(folder)));
    for key in ["author", "version", "description", "url"] {
        info.insert(key.to_string(), Value::String(String::new()));
    }
    let mut files: Vec<PathBuf> = Vec::new();
    for place in &places {
        let Ok(entries) = fs::read_dir(place) else {
            continue;
        };
        let mut here: Vec<PathBuf> = entries
            .flatten()
            .map(|entry| entry.path())
            .filter(|path| path.is_file() && !path.is_symlink())
            .collect();
        here.sort_by_key(|path| fold(&name_of(path)));
        files.extend(here);
    }
    let meta = files.iter().find(|path| fold(&name_of(path)) == "mod.json");
    let mut fields = Value::Object(Map::new());
    if let Some(meta) = meta {
        if let Ok(text) = fileio::read_text_capped(meta, fileio::MAX_TEXT) {
            if let Ok(parsed) = serde_json::from_str::<Value>(&text) {
                fields = parsed;
            }
        }
    }
    let object = fields.as_object();
    for key in ["name", "author", "version", "description", "url"] {
        let value = object.and_then(|object| object.get(key));
        if let Some(text) = value.and_then(Value::as_str) {
            let text = text.trim();
            if !text.is_empty() {
                info.insert(key.to_string(), Value::String(text.to_string()));
            }
        }
    }
    let url = info
        .get("url")
        .and_then(Value::as_str)
        .unwrap_or_default()
        .to_string();
    if !(fold(&url).starts_with("http://") || fold(&url).starts_with("https://")) {
        info.insert("url".to_string(), Value::String(String::new()));
    }
    let readme = files.iter().find(|path| {
        fold(&stem_of(path)) == "readme" && [".txt", ".md"].contains(&suffix_of(path).as_str())
    });
    let description = info
        .get("description")
        .and_then(Value::as_str)
        .unwrap_or_default()
        .to_string();
    if description.is_empty() {
        if let Some(readme) = readme {
            if let Ok(bytes) = fileio::read_bytes_capped(readme, fileio::MAX_TEXT) {
                let text = String::from_utf8_lossy(&bytes);
                let text = text.trim();
                let short: String = text.chars().take(400).collect();
                info.insert("description".to_string(), Value::String(short));
            }
        }
    }
    let mut images: Vec<&PathBuf> = files
        .iter()
        .filter(|path| IMAGES.contains(&suffix_of(path).as_str()))
        .collect();
    images.sort_by_key(|path| {
        let stem = fold(&stem_of(path));
        FIRST_IMAGES
            .iter()
            .position(|first| *first == stem)
            .unwrap_or(FIRST_IMAGES.len())
    });
    let image = images
        .first()
        .map(|path| Value::String(fileio::show(path)))
        .unwrap_or(Value::Null);
    info.insert("image".to_string(), image);
    Ok(Value::Object(info))
}

/// One accepted member of a mod zip.
#[derive(Debug)]
struct Member {
    name: String,
    directory: bool,
    size: u64,
    compressed: u64,
}

/// `(info, relative path)` of the files in a mod zip: unsafe paths, links, bombs, reserved names
/// and duplicates are refused.
fn zip_members<R: Read + io::Seek>(archive: &mut zip::ZipArchive<R>) -> Result<Vec<Member>> {
    if archive.len() > ZIP_MAX_ENTRIES {
        return Err(Error::message(format!(
            "the zip has more than {ZIP_MAX_ENTRIES} entries"
        )));
    }
    let mut total: u64 = 0;
    let mut seen = BTreeSet::new();
    let mut members = Vec::new();
    for index in 0..archive.len() {
        let file = archive
            .by_index(index)
            .map_err(|error| Error::message(error.to_string()))?;
        let raw = match file.name() {
            Ok(name) => name.into_owned(),
            Err(_) => String::from_utf8_lossy(file.name_raw()).into_owned(),
        };
        let replaced = raw.replace('\\', "/");
        let parts: Vec<String> = Path::new(&replaced)
            .components()
            .filter_map(|component| match component {
                Component::Normal(part) => Some(part.to_string_lossy().into_owned()),
                Component::ParentDir => Some("..".to_string()),
                Component::RootDir | Component::Prefix(_) => Some("/".to_string()),
                Component::CurDir => None,
            })
            .collect();
        let directory = file.is_dir();
        if directory && parts.is_empty() {
            continue;
        }
        let unsafe_path = parts.is_empty()
            || Path::new(&raw).is_absolute()
            || raw.starts_with('/')
            || raw.starts_with('\\')
            || parts.iter().any(|part| part == "..")
            || parts.iter().any(|part| {
                part.contains(':')
                    || part.contains('\0')
                    || part.trim_end_matches([' ', '.']) != part
                    || crate::io::is_reserved_name(part)
            });
        if unsafe_path {
            return Err(Error::message(format!("unsafe path in the zip: {raw}")));
        }
        if file
            .unix_mode()
            .is_some_and(|mode| mode & 0o170000 == 0o120000)
        {
            return Err(Error::message(format!(
                "links are not allowed in a mod zip: {raw}"
            )));
        }
        let key = if cfg!(windows) {
            fold(&replaced)
        } else {
            replaced.clone()
        };
        if !seen.insert(key) {
            return Err(Error::message(format!("duplicate path in the zip: {raw}")));
        }
        let size = file.size();
        let compressed = file.compressed_size();
        if size > ZIP_MAX_MEMBER {
            return Err(Error::message(format!(
                "{}: the zip member unpacks to more than 1 GiB",
                replaced
            )));
        }
        if size > ZIP_RATIO_FLOOR
            && (compressed == 0 || size > compressed.saturating_mul(ZIP_MAX_RATIO))
        {
            return Err(Error::message(format!(
                "{}: the zip member's compression ratio is suspicious",
                replaced
            )));
        }
        total = total
            .checked_add(size)
            .ok_or_else(|| Error::message("the zip's unpacked size overflows"))?;
        if total > ZIP_MAX_TOTAL {
            return Err(Error::message("the zip unpacks to more than 2 GiB"));
        }
        members.push(Member {
            name: replaced,
            directory,
            size,
            compressed,
        });
    }
    let compressed_total = members
        .iter()
        .fold(0u64, |sum, member| sum.saturating_add(member.compressed));
    if total > ZIP_RATIO_FLOOR
        && (compressed_total == 0 || total > compressed_total.saturating_mul(ZIP_MAX_RATIO))
    {
        return Err(Error::message("the zip's compression ratio is suspicious"));
    }
    Ok(members)
}

fn resolve_lenient(path: &Path) -> PathBuf {
    let mut missing: Vec<std::ffi::OsString> = Vec::new();
    let mut current = if path.is_absolute() {
        path.to_path_buf()
    } else {
        std::env::current_dir()
            .map(|directory| directory.join(path))
            .unwrap_or_else(|_| path.to_path_buf())
    };
    loop {
        if let Ok(mut resolved) = fs::canonicalize(&current) {
            for part in missing.iter().rev() {
                resolved.push(part);
            }
            return resolved;
        }
        let (Some(parent), Some(name)) = (current.parent(), current.file_name()) else {
            return path.to_path_buf();
        };
        missing.push(name.to_os_string());
        if parent.as_os_str().is_empty() {
            return path.to_path_buf();
        }
        current = parent.to_path_buf();
    }
}

/// `tempfile.mkdtemp(prefix=.., dir=parent)`: a private (mode 0700 on Unix) folder.
fn make_temp_dir(parent: &Path, prefix: &str) -> Result<PathBuf> {
    for _ in 0..1000 {
        let path = parent.join(format!("{prefix}{:08x}", random_u32()));
        match private_dir(&path) {
            Ok(()) => return Ok(path),
            Err(error) if error.kind() == io::ErrorKind::AlreadyExists => continue,
            Err(error) => return Err(error.into()),
        }
    }
    Err(Error::message("could not create a temporary folder"))
}

#[cfg(unix)]
fn private_dir(path: &Path) -> io::Result<()> {
    use std::os::unix::fs::DirBuilderExt;
    fs::DirBuilder::new().mode(0o700).create(path)
}

#[cfg(not(unix))]
fn private_dir(path: &Path) -> io::Result<()> {
    fs::create_dir(path)
}

fn random_u32() -> u32 {
    static COUNTER: std::sync::atomic::AtomicU32 = std::sync::atomic::AtomicU32::new(0);
    let mut bytes = [0u8; 4];
    match getrandom::fill(&mut bytes) {
        Ok(()) => u32::from_le_bytes(bytes),
        Err(_) => {
            let counter = COUNTER.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
            let nanos = std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .map(|duration| duration.subsec_nanos())
                .unwrap_or(counter);
            nanos.wrapping_add(counter.wrapping_mul(0x9e37_79b9)) ^ std::process::id()
        }
    }
}

fn mtime_stamp(path: &Path) -> Result<String> {
    let metadata = fs::metadata(path)?;
    let modified = metadata.modified()?;
    let nanos: i128 = match modified.duration_since(std::time::UNIX_EPOCH) {
        Ok(duration) => duration.as_nanos() as i128,
        Err(error) => -(error.duration().as_nanos() as i128),
    };
    Ok(format!("{} {}", metadata.len(), nanos))
}

/// Unpacks every `<root>/<name>.zip` into `<root>/<name>/` when the zip changed, with the same
/// safety checks the Python implementation applies. A zip that cannot be unpacked is reported
/// and skipped.
fn unpack_zips(root: &Path, game: Option<&Path>) -> Result<Vec<String>> {
    let mut done = Vec::new();
    if !root.is_dir() {
        return Ok(done);
    }
    let root_resolved = fs::canonicalize(root)?;
    let mut archives: Vec<PathBuf> = fs::read_dir(root)?
        .flatten()
        .map(|entry| entry.path())
        .filter(|path| name_of(path).ends_with(".zip"))
        .collect();
    archives.sort_by_key(|path| fold(&name_of(path)));
    for archive_path in archives {
        let archive_name = name_of(&archive_path);
        let target = root.join(stem_of(&archive_path));
        let resolved_target = resolve_lenient(&target);
        if resolved_target.parent() != Some(root_resolved.as_path()) {
            eprintln!("Mods: {archive_name}: unsafe extraction folder");
            continue;
        }
        let stamp = match mtime_stamp(&archive_path) {
            Ok(stamp) => stamp,
            Err(error) => {
                eprintln!("Mods: {archive_name}: {error}");
                continue;
            }
        };
        let marker = target.join(ZIP_STAMP);
        if target.exists() {
            let marker_text = if marker.is_file() {
                fileio::read_text_capped(&marker, fileio::MAX_TEXT).ok()
            } else {
                None
            };
            if marker_text.as_deref() == Some(stamp.as_str()) {
                continue;
            }
            if marker_text.is_none() {
                eprintln!(
                    "Mods: {archive_name}: a folder called {} is already there; the zip is not unpacked",
                    name_of(&target)
                );
                continue;
            }
        }
        let result = unpack_one(&archive_path, &target, &stamp);
        match result {
            Ok(()) => {
                done.push(stem_of(&archive_path));
                let roots = roots_set(game);
                let kind = if content_root(&target, &roots).is_some()
                    || !patch_files(&target).is_empty()
                {
                    "a mod"
                } else {
                    "not a mod (no CPKs, Data, dvdroot_ps4 or patches)"
                };
                eprintln!("Mods: {archive_name} unpacked: {kind}");
            }
            Err(error) => {
                fileio::remove_tree(&target);
                eprintln!("Mods: {archive_name}: {error}");
            }
        }
    }
    Ok(done)
}

fn unpack_one(archive_path: &Path, target: &Path, stamp: &str) -> Result<()> {
    let size = fs::metadata(archive_path)?.len();
    if size > ZIP_MAX_COMPRESSED {
        return Err(Error::message("the zip is larger than 2 GiB"));
    }
    let parent = target
        .parent()
        .ok_or_else(|| Error::message("the zip's extraction folder has no parent"))?;
    // An existing real extraction folder keeps its mode, as `zipfile` does; a link is replaced.
    #[cfg(unix)]
    let previous_mode = fs::symlink_metadata(target)
        .ok()
        .filter(|metadata| metadata.is_dir() && !metadata.file_type().is_symlink())
        .map(|metadata| {
            use std::os::unix::fs::PermissionsExt;
            metadata.permissions().mode() & 0o7777
        });
    // Extract into a fresh private folder this process created, then rename it into place. No
    // destination is resolved or written through a name another process could have replaced.
    let temp = make_temp_dir(parent, ".mod-unpack-")?;
    let result = (|| -> Result<()> {
        let file = File::open(archive_path)?;
        let mut archive =
            zip::ZipArchive::new(file).map_err(|error| Error::message(error.to_string()))?;
        let members = zip_members(&mut archive)?;
        let mut written: u64 = 0;
        for (index, member) in members.iter().enumerate() {
            let destination = temp.join(&member.name);
            if member.directory {
                fs::create_dir_all(&destination)?;
                continue;
            }
            if let Some(parent) = destination.parent() {
                fs::create_dir_all(parent)?;
            }
            let source = archive
                .by_index(index)
                .map_err(|error| Error::message(error.to_string()))?;
            let mut out = fs::OpenOptions::new()
                .write(true)
                .create_new(true)
                .open(&destination)?;
            let mut reader = source.take(member.size.saturating_add(1));
            let copied = io::copy(&mut reader, &mut out)?;
            if copied != member.size {
                return Err(Error::message(format!(
                    "{}: the zip unpacked to {copied} bytes, not the declared {}",
                    member.name, member.size
                )));
            }
            written = written.saturating_add(copied);
            if written > ZIP_MAX_TOTAL {
                return Err(Error::message("the zip unpacks to more than 2 GiB"));
            }
        }
        fileio::write_text(&temp.join(ZIP_STAMP), stamp)?;
        Ok(())
    })();
    if let Err(error) = result {
        fileio::remove_tree(&temp);
        return Err(error);
    }
    if fs::symlink_metadata(target).is_ok() {
        fileio::remove_tree(target);
    }
    fs::rename(&temp, target).map_err(|error| {
        fileio::remove_tree(&temp);
        Error::from(error)
    })?;
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        // The private staging folder is 0700; `zipfile` leaves a new extraction folder at the
        // process umask (0755 normally) and an existing folder's mode alone.
        let mode = previous_mode.unwrap_or(0o755);
        fs::set_permissions(target, fs::Permissions::from_mode(mode))?;
    }
    Ok(())
}

/// The game patch files (XML) of a mod: `<mod>/patches/*.xml`, with the same wrapper folder
/// `content_root` accepts.
fn patch_files(folder: &Path) -> Vec<PathBuf> {
    patch_files_depth(folder, 0)
}

fn patch_files_depth(folder: &Path, depth: usize) -> Vec<PathBuf> {
    if depth > MAX_WRAPPER_DEPTH || !folder.is_dir() {
        return Vec::new();
    }
    let found = child(folder, "patches");
    if found.is_dir() {
        if let Ok(entries) = fs::read_dir(&found) {
            let mut files: Vec<PathBuf> = entries
                .flatten()
                .map(|entry| entry.path())
                .filter(|path| path.is_file() && suffix_of(path) == ".xml")
                .collect();
            files.sort_by_key(|path| fold(&name_of(path)));
            if !files.is_empty() {
                return files;
            }
        }
    }
    let entries: Vec<PathBuf> = match fs::read_dir(folder) {
        Ok(entries) => entries
            .flatten()
            .map(|entry| entry.path())
            .filter(|path| !name_of(path).starts_with('.'))
            .collect(),
        Err(_) => return Vec::new(),
    };
    let folders: Vec<&PathBuf> = entries.iter().filter(|path| path.is_dir()).collect();
    let other_file = entries
        .iter()
        .any(|path| path.is_file() && !METADATA.contains(&suffix_of(path).as_str()));
    if folders.len() == 1 && !other_file {
        return patch_files_depth(folders[0], depth + 1);
    }
    Vec::new()
}

fn discover(root: &Path, game: Option<&Path>) -> Result<Vec<String>> {
    if !root.is_dir() {
        return Ok(Vec::new());
    }
    unpack_zips(root, game)?;
    let roots = roots_set(game);
    let mut names: Vec<String> = fs::read_dir(root)?
        .flatten()
        .map(|entry| entry.path())
        .filter(|path| {
            path.is_dir() && (content_root(path, &roots).is_some() || !patch_files(path).is_empty())
        })
        .map(|path| name_of(&path))
        .collect();
    names.sort_by(|left, right| (fold(left), left).cmp(&(fold(right), right)));
    Ok(names)
}

fn selected(root: &Path, config: Option<&Path>, game: Option<&Path>) -> Result<Vec<String>> {
    let available = discover(root, game)?;
    let Some(config) = config else {
        return Ok(available);
    };
    if !config.is_file() {
        return Ok(available);
    }
    let text = fileio::read_text_capped(config, fileio::MAX_TEXT)?;
    let settings: Value = serde_json::from_str(&text)?;
    let object = settings
        .as_object()
        .ok_or_else(|| Error::message("the mods config must be an object"))?;
    let disabled_names = object
        .get("disabled")
        .cloned()
        .unwrap_or_else(|| Value::Array(Vec::new()));
    let disabled_list = disabled_names
        .as_array()
        .filter(|items| items.iter().all(Value::is_string))
        .ok_or_else(|| Error::message("Disabled mods must be a list of folder names"))?;
    let disabled: BTreeSet<&str> = disabled_list.iter().filter_map(Value::as_str).collect();
    let order_value = object
        .get("order")
        .cloned()
        .unwrap_or_else(|| Value::Array(Vec::new()));
    let order = order_value
        .as_array()
        .filter(|items| items.iter().all(Value::is_string))
        .ok_or_else(|| Error::message("Mod order must be a list of folder names"))?;
    let mut seen = BTreeSet::new();
    let mut out = Vec::new();
    for name in order
        .iter()
        .filter_map(Value::as_str)
        .chain(available.iter().map(String::as_str))
    {
        if available.iter().any(|candidate| candidate == name)
            && !disabled.contains(name)
            && seen.insert(name)
        {
            out.push(name.to_string());
        }
    }
    Ok(out)
}

fn enabled_patch_files(
    root: &Path,
    config: Option<&Path>,
    enabled: bool,
    game: Option<&Path>,
) -> Result<Vec<PathBuf>> {
    if !enabled {
        return Ok(Vec::new());
    }
    let mut files = Vec::new();
    for name in selected(root, config, game)? {
        files.extend(patch_files(&root.join(name)));
    }
    Ok(files)
}

/// `(mod path, source)` of every file a mod replaces or adds under a game root folder.
fn mod_files(folder: &Path, game: Option<&Path>) -> Result<Vec<(PathBuf, PathBuf)>> {
    let roots = roots_set(game);
    let Some(base) = content_root(folder, &roots) else {
        if !patch_files(folder).is_empty() {
            return Ok(Vec::new());
        }
        return Err(Error::message(format!(
            "{}: expected CPKs, Data or dvdroot_ps4 inside the mod folder",
            folder.display()
        )));
    };
    let base = fs::canonicalize(&base)?;
    let mut out = Vec::new();
    walk_mod(&base, &base, &roots, 0, &mut out)?;
    Ok(out)
}

fn walk_mod(
    root: &Path,
    directory: &Path,
    roots: &BTreeSet<String>,
    depth: usize,
    out: &mut Vec<(PathBuf, PathBuf)>,
) -> Result<()> {
    if depth > MAX_WRAPPER_DEPTH {
        return Err(Error::message("the mod folder is nested too deeply"));
    }
    let entries: Vec<fs::DirEntry> = fs::read_dir(directory)?.flatten().collect();
    let mut folders = Vec::new();
    let mut files = Vec::new();
    for entry in entries {
        let path = entry.path();
        let file_type = entry.file_type()?;
        if file_type.is_symlink() || is_junction(&path) {
            return Err(Error::message(format!(
                "Mod links are unsupported: {}",
                path.display()
            )));
        }
        if file_type.is_dir() {
            folders.push(path);
        } else {
            files.push(path);
        }
    }
    files.sort_by(|left, right| left.file_name().cmp(&right.file_name()));
    for source in files {
        let relative = source
            .strip_prefix(root)
            .map_err(|_| Error::message(format!("Not a regular mod file: {}", source.display())))?;
        let Some(first) = relative.iter().next() else {
            continue;
        };
        let first = fold(&first.to_string_lossy());
        if !roots.contains(&first) {
            if PROTECTED.contains(&first.as_str()) {
                return Err(Error::message(format!(
                    "Executable/system replacement is unsupported: {}",
                    source.display()
                )));
            }
            continue;
        }
        if !source.is_file() {
            return Err(Error::message(format!(
                "Not a regular mod file: {}",
                source.display()
            )));
        }
        out.push((relative.to_path_buf(), source));
    }
    for folder in folders {
        walk_mod(root, &folder, roots, depth + 1, out)?;
    }
    Ok(())
}

#[cfg(windows)]
fn is_junction(path: &Path) -> bool {
    use std::os::windows::fs::MetadataExt;
    fs::symlink_metadata(path)
        .map(|metadata| metadata.file_attributes() & 0x400 != 0)
        .unwrap_or(false)
}

#[cfg(not(windows))]
fn is_junction(_path: &Path) -> bool {
    false
}

fn conflicts(
    root: &Path,
    names: &[String],
    game: Option<&Path>,
) -> Result<Vec<(String, Vec<String>)>> {
    let mut owners: HashMap<String, (String, Vec<String>)> = HashMap::new();
    for name in names {
        let Ok(files) = mod_files(&root.join(name), game) else {
            continue;
        };
        for (relative, _source) in files {
            let Ok(relative) = game_path(&relative, true) else {
                continue;
            };
            let key = fold(&relative.to_string_lossy());
            owners
                .entry(key)
                .or_insert_with(|| (relative.to_string_lossy().into_owned(), Vec::new()))
                .1
                .push(name.clone());
        }
    }
    let mut conflicts: Vec<(String, Vec<String>)> = owners
        .into_values()
        .filter(|(_, mods)| mods.len() > 1)
        .collect();
    conflicts.sort();
    Ok(conflicts)
}

fn apply_preset(preset: &Value, available: &[String]) -> (Vec<String>, Vec<String>) {
    let order = preset
        .get("order")
        .and_then(Value::as_array)
        .map(|items| items.iter().filter_map(Value::as_str).collect::<Vec<_>>())
        .unwrap_or_default();
    let disabled = preset
        .get("disabled")
        .and_then(Value::as_array)
        .map(|items| items.iter().filter_map(Value::as_str).collect::<Vec<_>>())
        .unwrap_or_default();
    let mut seen = BTreeSet::new();
    let mut kept = Vec::new();
    for name in order
        .iter()
        .copied()
        .chain(available.iter().map(String::as_str))
    {
        if available.iter().any(|candidate| candidate == name) && seen.insert(name) {
            kept.push(name.to_string());
        }
    }
    let disabled = disabled
        .into_iter()
        .filter(|name| available.iter().any(|candidate| candidate == name))
        .map(str::to_string)
        .collect();
    (kept, disabled)
}

/// The links the overlay created (so `expand` can materialize one) and the files copied while
/// building it.
#[derive(Default)]
struct Overlay {
    linked: HashMap<PathBuf, PathBuf>,
    /// Files the Windows fallback had to copy (count, bytes); unused on Unix.
    #[cfg_attr(unix, allow(dead_code))]
    copied: (u64, u64),
}

#[cfg(unix)]
impl Overlay {
    fn make_link(&mut self, link: &Path, target: &Path) -> Result<()> {
        std::os::unix::fs::symlink(target, link)?;
        self.linked.insert(link.to_path_buf(), target.to_path_buf());
        Ok(())
    }
}

#[cfg(windows)]
impl Overlay {
    fn make_link(&mut self, link: &Path, target: &Path) -> Result<()> {
        let result = if target.is_dir() {
            std::os::windows::fs::symlink_dir(target, link)
        } else {
            std::os::windows::fs::symlink_file(target, link)
        };
        if result.is_ok() {
            self.linked.insert(link.to_path_buf(), target.to_path_buf());
            return Ok(());
        }
        if target.is_dir() {
            // No link privilege: mirror the folder (real directories, linked files).
            fs::create_dir_all(link)?;
            for entry in fs::read_dir(target)?.flatten() {
                self.make_link(&link.join(entry.file_name()), &entry.path())?;
            }
            return Ok(());
        }
        if fs::hard_link(target, link).is_ok() {
            self.linked.insert(link.to_path_buf(), target.to_path_buf());
            return Ok(());
        }
        fs::copy(target, link)?;
        self.copied.0 += 1;
        self.copied.1 += fs::metadata(target)?.len();
        self.linked.insert(link.to_path_buf(), target.to_path_buf());
        Ok(())
    }
}

impl Overlay {
    fn is_link(&self, path: &Path) -> bool {
        fs::symlink_metadata(path)
            .map(|metadata| metadata.file_type().is_symlink())
            .unwrap_or(false)
            || self.linked.contains_key(path)
    }

    fn link_target(&self, path: &Path) -> Result<PathBuf> {
        if let Some(target) = self.linked.get(path) {
            return Ok(target.clone());
        }
        Ok(fs::canonicalize(path)?)
    }

    fn remove_link(&mut self, path: &Path) -> Result<()> {
        if fs::symlink_metadata(path)?.file_type().is_symlink() || path.is_file() {
            fs::remove_file(path)?;
        } else {
            fs::remove_dir(path)?;
        }
        self.linked.remove(path);
        Ok(())
    }

    /// Materialize one directory level; never write through a directory link.
    fn expand(&mut self, directory: &Path) -> Result<()> {
        if self.is_link(directory) {
            let target = self.link_target(directory)?;
            if !target.is_dir() {
                return Err(Error::message(format!(
                    "File/directory conflict at {}",
                    name_of(directory)
                )));
            }
            self.remove_link(directory)?;
            fs::create_dir(directory)?;
            for entry in fs::read_dir(&target)?.flatten() {
                self.make_link(&directory.join(entry.file_name()), &entry.path())?;
            }
        } else if directory.exists() && !directory.is_dir() {
            return Err(Error::message(format!(
                "File/directory conflict at {}",
                name_of(directory)
            )));
        } else {
            match fs::create_dir(directory) {
                Ok(()) => {}
                Err(error) if error.kind() == io::ErrorKind::AlreadyExists => {}
                Err(error) => return Err(error.into()),
            }
        }
        Ok(())
    }
}

fn build_overlay(game: &Path, out: &Path, mods: &[(String, PathBuf)]) -> Result<PathBuf> {
    let game = fs::canonicalize(game)?;
    let flat = !child(&game, "dvdroot_ps4").is_dir();
    let mut replacements: Vec<(PathBuf, PathBuf)> = Vec::new();
    let mut owners: HashMap<String, String> = HashMap::new();
    for (name, root) in mods {
        let mut count = 0usize;
        for (relative, source) in mod_files(root, Some(&game))? {
            let relative = game_path(&relative, flat)?;
            let key = fold(&relative.to_string_lossy());
            if let Some(previous) = owners.get(&key) {
                eprintln!("Mods: {}: {previous} -> {name}", relative.display());
            }
            owners.insert(key, name.clone());
            replacements.push((relative, source));
            count += 1;
        }
        eprintln!("Mods: {name}: {count} files");
    }
    if replacements.is_empty() {
        return Ok(game);
    }
    let out = resolve_lenient(out);
    crate::io::ensure_dir(&out)?;
    if is_junction(&out) {
        return Err(Error::message(format!(
            "the output folder is a link/reparse point: {}",
            out.display()
        )));
    }
    let out = fs::canonicalize(&out)?;
    let overlay = make_temp_dir(&out, "mod-game-")?;
    let overlay = match fs::canonicalize(&overlay) {
        Ok(overlay) => overlay,
        Err(error) => {
            fileio::remove_tree(&overlay);
            return Err(error.into());
        }
    };
    if !overlay.starts_with(&out) {
        fileio::remove_tree(&overlay);
        return Err(Error::message(
            "the overlay folder resolves outside the output folder",
        ));
    }
    let mut builder = Overlay::default();
    let result = (|| -> Result<()> {
        for entry in fs::read_dir(&game)?.flatten() {
            builder.make_link(&overlay.join(entry.file_name()), &entry.path())?;
        }
        let mut replaced = 0u64;
        let mut added = 0u64;
        for (relative, source) in &replacements {
            let parts: Vec<&OsStr> = relative.iter().collect();
            let mut parent = overlay.clone();
            for part in &parts[..parts.len().saturating_sub(1)] {
                parent = child(&parent, &part.to_string_lossy());
                builder.expand(&parent)?;
            }
            let destination = child(
                &parent,
                &parts
                    .last()
                    .map(|part| part.to_string_lossy().into_owned())
                    .unwrap_or_default(),
            );
            if builder.is_link(&destination) {
                if builder.link_target(&destination)?.starts_with(&game) {
                    replaced += 1;
                }
                builder.remove_link(&destination)?;
            } else if destination.exists() {
                return Err(Error::message(format!(
                    "File/directory conflict: {}",
                    relative.display()
                )));
            } else {
                added += 1;
            }
            builder.make_link(&destination, source)?;
        }
        eprintln!("Mods: {replaced} game files replaced, {added} added");
        Ok(())
    })();
    match result {
        Ok(()) => Ok(overlay),
        Err(error) => {
            fileio::remove_tree(&overlay);
            Err(error)
        }
    }
}

struct Args {
    game: PathBuf,
    out: PathBuf,
    mods_dir: PathBuf,
    config: Option<PathBuf>,
    enabled: bool,
}

fn parse_args(args: &[OsString]) -> Result<Args> {
    let mut game = None;
    let mut out = None;
    let mut mods_dir = None;
    let mut config = None;
    let mut enabled = true;
    let mut index = 0;
    while index < args.len() {
        let text = args[index].to_string_lossy();
        match text.as_ref() {
            "--out" | "--mods-dir" | "--config" | "--enabled" => {
                index += 1;
                let Some(value) = args.get(index) else {
                    return Err(Error::usage(format!("{text} needs a value")));
                };
                match text.as_ref() {
                    "--out" => out = Some(PathBuf::from(value)),
                    "--mods-dir" => mods_dir = Some(PathBuf::from(value)),
                    "--config" => config = Some(PathBuf::from(value)),
                    _ => match value.to_string_lossy().as_ref() {
                        "0" => enabled = false,
                        "1" => enabled = true,
                        other => {
                            return Err(Error::usage(format!(
                            "argument --enabled: invalid choice: {other:?} (choose from '0', '1')"
                        )))
                        }
                    },
                }
            }
            other if other.starts_with('-') && other != "-" => {
                return Err(Error::usage(format!("unrecognized argument {other}")));
            }
            _ => {
                if game.is_some() {
                    return Err(Error::usage("only one game folder is read"));
                }
                game = Some(PathBuf::from(&args[index]));
            }
        }
        index += 1;
    }
    let Some(game) = game else {
        return Err(Error::usage("the game folder is required"));
    };
    let Some(out) = out else {
        return Err(Error::usage("--out is required"));
    };
    let Some(mods_dir) = mods_dir else {
        return Err(Error::usage("--mods-dir is required"));
    };
    Ok(Args {
        game,
        out,
        mods_dir,
        config,
        enabled,
    })
}

/// The runtime entry point: `mods.py <game> --out ... --mods-dir ... [--config ...] [--enabled 0|1]`.
fn overlay_command(args: &[OsString]) -> Result<()> {
    let args = parse_args(args)?;
    let result = (|| -> Result<PathBuf> {
        let mut layers: Vec<(String, PathBuf)> = Vec::new();
        if args.enabled {
            let legacy = PathBuf::from(format!(
                "{}-mods",
                fileio::show(&fs::canonicalize(&args.game)?)
            ));
            if legacy.is_dir() {
                layers.push((name_of(&legacy), legacy));
            }
            if has_game_root(&args.mods_dir, &roots_set(Some(&args.game))) {
                layers.push((name_of(&args.mods_dir), args.mods_dir.clone()));
            } else {
                for name in selected(&args.mods_dir, args.config.as_deref(), Some(&args.game))? {
                    layers.push((name.clone(), args.mods_dir.join(name)));
                }
            }
        }
        build_overlay(&args.game, &args.out, &layers)
    })();
    match result {
        Ok(path) => {
            println!("{}", fileio::show(&path));
            Ok(())
        }
        Err(error) => {
            eprintln!("Mods: {error}");
            Err(Error::Printed)
        }
    }
}

/// Hidden library commands used by the equivalence tests and, from phase 6, the runner.
fn library_command(args: &[OsString]) -> Result<()> {
    let command = args[0].to_string_lossy().into_owned();
    let rest = &args[1..];
    let mut positional: Vec<PathBuf> = Vec::new();
    let mut index = 0;
    while index < rest.len() {
        if rest[index].to_string_lossy().starts_with("--") {
            index += 2;
        } else {
            positional.push(PathBuf::from(&rest[index]));
            index += 1;
        }
    }
    let option = |name: &str| -> Option<PathBuf> {
        rest.iter()
            .position(|arg| arg.to_string_lossy() == name)
            .and_then(|index| rest.get(index + 1))
            .map(PathBuf::from)
    };
    let json = |value: Value| println!("{}", py::json_indent2(&value));
    let json_text = |path: Option<PathBuf>| -> Result<Option<String>> {
        match path {
            Some(path) => Ok(Some(fileio::read_text_capped(&path, fileio::MAX_TEXT)?)),
            None => Ok(None),
        }
    };
    match command.as_str() {
        "--discover" | "--patch-files" => {
            let [folder] = positional.as_slice() else {
                return Err(Error::usage(format!("mods {command} <folder>")));
            };
            let game = option("--game");
            if command == "--discover" {
                json(Value::Array(
                    discover(folder, game.as_deref())?
                        .into_iter()
                        .map(Value::String)
                        .collect(),
                ));
            } else {
                json(Value::Array(
                    patch_files(folder)
                        .into_iter()
                        .map(|path| Value::String(fileio::show(&path)))
                        .collect(),
                ));
            }
        }
        "--selected" | "--enabled-patch-files" => {
            let [root] = positional.as_slice() else {
                return Err(Error::usage(format!("mods {command} <mods dir>")));
            };
            let game = option("--game");
            let config = option("--config");
            if command == "--selected" {
                json(Value::Array(
                    selected(root, config.as_deref(), game.as_deref())?
                        .into_iter()
                        .map(Value::String)
                        .collect(),
                ));
            } else {
                let enabled = option("--enabled")
                    .map(|value| value.to_string_lossy() != "0")
                    .unwrap_or(true);
                json(Value::Array(
                    enabled_patch_files(root, config.as_deref(), enabled, game.as_deref())?
                        .into_iter()
                        .map(|path| Value::String(fileio::show(&path)))
                        .collect(),
                ));
            }
        }
        "--mod-info" => {
            let [folder] = positional.as_slice() else {
                return Err(Error::usage("mods --mod-info <folder>"));
            };
            let game = option("--game");
            json(mod_info(folder, game.as_deref())?);
        }
        "--conflicts" => {
            let [root] = positional.as_slice() else {
                return Err(Error::usage("mods --conflicts <mods dir>"));
            };
            let game = option("--game");
            let names: Vec<String> = match json_text(option("--names-json"))? {
                Some(text) => serde_json::from_str(&text).unwrap_or_default(),
                None => Vec::new(),
            };
            json(Value::Array(
                conflicts(root, &names, game.as_deref())?
                    .into_iter()
                    .map(|(path, mods)| {
                        Value::Array(vec![
                            Value::String(path),
                            Value::Array(mods.into_iter().map(Value::String).collect()),
                        ])
                    })
                    .collect(),
            ));
        }
        "--apply-preset" => {
            let preset = match json_text(option("--preset-json"))? {
                Some(text) => serde_json::from_str::<Value>(&text).unwrap_or(Value::Null),
                None => Value::Null,
            };
            let available: Vec<String> = match json_text(option("--available-json"))? {
                Some(text) => serde_json::from_str(&text).unwrap_or_default(),
                None => Vec::new(),
            };
            let (order, disabled) = apply_preset(&preset, &available);
            json(Value::Array(vec![
                Value::Array(order.into_iter().map(Value::String).collect()),
                Value::Array(disabled.into_iter().map(Value::String).collect()),
            ]));
        }
        other => return Err(Error::usage(format!("unknown command {other:?}"))),
    }
    Ok(())
}

pub fn run(args: &[OsString]) -> Result<()> {
    match args.first().map(|arg| arg.to_string_lossy()) {
        Some(first) if first.starts_with("--") => library_command(args),
        _ => overlay_command(args),
    }
}

pub fn usage() -> &'static str {
    "mods <game> --out <dir> --mods-dir <dir> [--config <mods.json>] [--enabled 0|1]"
}

#[cfg(test)]
#[allow(clippy::unwrap_used, clippy::expect_used)]
mod tests {
    use super::*;

    fn temp() -> tempfile::TempDir {
        tempfile::tempdir().unwrap()
    }

    #[test]
    fn game_path_drops_dvdroot_only_for_flat_games() {
        assert_eq!(
            game_path(Path::new("dvdroot_ps4/CPKs/a.cpk"), true).unwrap(),
            Path::new("CPKs/a.cpk")
        );
        assert_eq!(
            game_path(Path::new("dvdroot_ps4/CPKs/a.cpk"), false).unwrap(),
            Path::new("dvdroot_ps4/CPKs/a.cpk")
        );
        assert!(game_path(Path::new("eboot.bin"), true).is_err());
        assert!(game_path(Path::new("sce_module/libc.prx"), true).is_err());
    }

    #[test]
    fn content_root_accepts_the_wrapper_layouts() {
        let dir = temp();
        let mods = dir.path().join("mod");
        fs::create_dir_all(mods.join("Data")).unwrap();
        fs::write(mods.join("Data/a.dat"), b"a").unwrap();
        assert_eq!(content_root(&mods, &roots_set(None)), Some(mods.clone()));

        let wrapped = dir.path().join("wrapped");
        fs::create_dir_all(wrapped.join("app0/Data")).unwrap();
        fs::write(wrapped.join("app0/Data/a.dat"), b"a").unwrap();
        assert_eq!(
            content_root(&wrapped, &roots_set(None)),
            Some(wrapped.join("app0"))
        );
    }

    #[cfg(unix)]
    #[test]
    fn mod_files_refuses_links_and_keeps_only_game_roots() {
        let dir = temp();
        let mods = dir.path().join("mod");
        fs::create_dir_all(mods.join("Data")).unwrap();
        fs::write(mods.join("Data/a.dat"), b"a").unwrap();
        fs::write(mods.join("readme.txt"), b"r").unwrap();
        let files = mod_files(&mods, None).unwrap();
        assert_eq!(files.len(), 1);
        assert_eq!(files[0].0, Path::new("Data/a.dat"));

        let linked = dir.path().join("linked");
        fs::create_dir_all(linked.join("Data")).unwrap();
        std::os::unix::fs::symlink(dir.path().join("outside"), linked.join("Data/link")).unwrap();
        assert!(mod_files(&linked, None).is_err());
    }

    #[test]
    fn zip_members_refuses_slip_paths_and_links() {
        let dir = temp();
        let path = dir.path().join("mod.zip");
        assert!(raw_zip(&path, "../escape.dat", b"no", 0o100644));
        let file = File::open(&path).unwrap();
        let mut archive = zip::ZipArchive::new(file).unwrap();
        assert!(zip_members(&mut archive).is_err());

        let links = dir.path().join("links.zip");
        assert!(raw_zip(&links, "Data/link", b"target", 0o120777));
        let file = File::open(&links).unwrap();
        let mut archive = zip::ZipArchive::new(file).unwrap();
        assert!(zip_members(&mut archive).is_err());

        let drive = dir.path().join("drive.zip");
        assert!(raw_zip(&drive, "C:/drive.txt", b"x", 0o100644));
        let file = File::open(&drive).unwrap();
        let mut archive = zip::ZipArchive::new(file).unwrap();
        assert!(zip_members(&mut archive).is_err());
    }

    /// A one-entry stored zip with the given external mode, so the test can describe a symlink
    /// (the writer normalises those to regular files).
    fn raw_zip(path: &Path, name: &str, data: &[u8], mode: u32) -> bool {
        let name = name.as_bytes();
        let size = data.len() as u32;
        let mut out = Vec::new();
        out.extend_from_slice(&0x0403_4b50u32.to_le_bytes());
        out.extend_from_slice(&20u16.to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        out.extend_from_slice(&0u32.to_le_bytes());
        out.extend_from_slice(&size.to_le_bytes());
        out.extend_from_slice(&size.to_le_bytes());
        out.extend_from_slice(&(name.len() as u16).to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        out.extend_from_slice(name);
        out.extend_from_slice(data);
        let central_offset = out.len() as u32;
        out.extend_from_slice(&0x0201_4b50u32.to_le_bytes());
        out.extend_from_slice(&((3u16 << 8) | 20).to_le_bytes());
        out.extend_from_slice(&20u16.to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        out.extend_from_slice(&0u32.to_le_bytes());
        out.extend_from_slice(&size.to_le_bytes());
        out.extend_from_slice(&size.to_le_bytes());
        out.extend_from_slice(&(name.len() as u16).to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        out.extend_from_slice(&(mode << 16).to_le_bytes());
        out.extend_from_slice(&0u32.to_le_bytes());
        out.extend_from_slice(name);
        let central_size = out.len() as u32 - central_offset;
        out.extend_from_slice(&0x0605_4b50u32.to_le_bytes());
        out.extend_from_slice(&[0u8; 4]);
        out.extend_from_slice(&1u16.to_le_bytes());
        out.extend_from_slice(&1u16.to_le_bytes());
        out.extend_from_slice(&central_size.to_le_bytes());
        out.extend_from_slice(&central_offset.to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        std::fs::write(path, out).is_ok()
    }

    /// A stored zip with declared sizes (no data), for the size/ratio/entry-count caps. All the
    /// declared values fit the ZIP32 fields the reader uses.
    fn raw_declared_zip(path: &Path, entries: &[(String, u64, u64)]) {
        let mut out = Vec::new();
        let mut central = Vec::new();
        for (name, size, compressed) in entries {
            let name = name.as_bytes();
            let size = u32::try_from(*size).unwrap();
            let compressed = u32::try_from(*compressed).unwrap();
            let offset = out.len() as u32;
            out.extend_from_slice(&0x0403_4b50u32.to_le_bytes());
            out.extend_from_slice(&20u16.to_le_bytes());
            out.extend_from_slice(&0u16.to_le_bytes());
            out.extend_from_slice(&0u16.to_le_bytes());
            out.extend_from_slice(&0u16.to_le_bytes());
            out.extend_from_slice(&0u16.to_le_bytes());
            out.extend_from_slice(&0u32.to_le_bytes());
            out.extend_from_slice(&compressed.to_le_bytes());
            out.extend_from_slice(&size.to_le_bytes());
            out.extend_from_slice(&(name.len() as u16).to_le_bytes());
            out.extend_from_slice(&0u16.to_le_bytes());
            out.extend_from_slice(name);

            central.extend_from_slice(&0x0201_4b50u32.to_le_bytes());
            central.extend_from_slice(&((3u16 << 8) | 20).to_le_bytes());
            central.extend_from_slice(&20u16.to_le_bytes());
            central.extend_from_slice(&[0u8; 8]);
            central.extend_from_slice(&0u32.to_le_bytes());
            central.extend_from_slice(&compressed.to_le_bytes());
            central.extend_from_slice(&size.to_le_bytes());
            central.extend_from_slice(&(name.len() as u16).to_le_bytes());
            central.extend_from_slice(&[0u8; 8]);
            central.extend_from_slice(&(0o100644u32 << 16).to_le_bytes());
            central.extend_from_slice(&offset.to_le_bytes());
            central.extend_from_slice(name);
        }
        let central_offset = out.len() as u32;
        out.extend_from_slice(&central);
        out.extend_from_slice(&0x0605_4b50u32.to_le_bytes());
        out.extend_from_slice(&[0u8; 4]);
        out.extend_from_slice(&(entries.len() as u16).to_le_bytes());
        out.extend_from_slice(&(entries.len() as u16).to_le_bytes());
        out.extend_from_slice(&(central.len() as u32).to_le_bytes());
        out.extend_from_slice(&central_offset.to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        fs::write(path, out).unwrap();
    }

    /// A valid deflate zip written by the `zip` crate (correct CRC).
    fn real_zip(path: &Path, entries: &[(&str, &[u8])]) {
        use std::io::Write;
        let mut writer = zip::ZipWriter::new(File::create(path).unwrap());
        for (name, data) in entries {
            writer
                .start_file(*name, zip::write::SimpleFileOptions::default())
                .unwrap();
            writer.write_all(data).unwrap();
        }
        writer.finish().unwrap();
    }

    fn members(path: &Path) -> Result<Vec<Member>> {
        let mut archive = zip::ZipArchive::new(File::open(path).unwrap()).unwrap();
        zip_members(&mut archive)
    }

    #[test]
    fn zip_members_refuses_reserved_device_names() {
        for name in ["CON", "nul.txt", "Data/COM1.dat", "Data/LPT9"] {
            let dir = temp();
            let path = dir.path().join("reserved.zip");
            assert!(raw_zip(&path, name, b"x", 0o100644));
            let error = members(&path).unwrap_err();
            assert!(error.to_string().contains("unsafe path"), "{name}: {error}");
        }
    }

    #[test]
    fn zip_members_refuses_oversized_members_and_totals() {
        let dir = temp();
        let member = dir.path().join("member.zip");
        raw_declared_zip(
            &member,
            &[("big".to_string(), ZIP_MAX_MEMBER + 1, ZIP_MAX_MEMBER + 1)],
        );
        let error = members(&member).unwrap_err();
        assert!(error.to_string().contains("1 GiB"), "{error}");

        let total = dir.path().join("total.zip");
        let third = (ZIP_MAX_TOTAL / 3) + 1;
        raw_declared_zip(
            &total,
            &[
                ("a".to_string(), third, third),
                ("b".to_string(), third, third),
                ("c".to_string(), third, third),
            ],
        );
        let error = members(&total).unwrap_err();
        assert!(error.to_string().contains("2 GiB"), "{error}");
    }

    #[test]
    fn zip_members_refuses_too_many_entries() {
        let dir = temp();
        let path = dir.path().join("many.zip");
        let entries: Vec<(String, u64, u64)> = (0..=ZIP_MAX_ENTRIES)
            .map(|index| (format!("f{index}"), 0, 0))
            .collect();
        raw_declared_zip(&path, &entries);
        let error = members(&path).unwrap_err();
        assert!(error.to_string().contains("entries"), "{error}");
    }

    #[test]
    fn zip_members_refuses_a_deflate_bomb() {
        let dir = temp();
        let path = dir.path().join("bomb.zip");
        let zeros = vec![0u8; 4 << 20];
        real_zip(&path, &[("bomb.bin", &zeros)]);
        let error = members(&path).unwrap_err();
        assert!(error.to_string().contains("compression ratio"), "{error}");
    }

    #[test]
    fn unpack_one_refuses_a_compressed_archive_over_two_gib_before_opening_it() {
        let dir = temp();
        let archive = dir.path().join("big.zip");
        let file = File::create(&archive).unwrap();
        file.set_len(ZIP_MAX_COMPRESSED + 1).unwrap();
        drop(file);
        let target = dir.path().join("out");
        let error = unpack_one(&archive, &target, "1 2").unwrap_err();
        assert!(error.to_string().contains("larger than 2 GiB"), "{error}");
        assert!(!target.exists());
    }

    #[cfg(unix)]
    #[test]
    fn unpack_one_does_not_follow_a_link_and_renames_its_private_folder_into_place() {
        use std::os::unix::fs::symlink;

        let dir = temp();
        let mods = dir.path().join("mods");
        fs::create_dir(&mods).unwrap();
        let outside = dir.path().join("outside");
        fs::create_dir(&outside).unwrap();
        fs::write(outside.join("keep"), b"keep").unwrap();
        let target = mods.join("Foo");
        symlink(&outside, &target).unwrap();
        let archive = mods.join("Foo.zip");
        real_zip(&archive, &[("Data/a.dat", b"a")]);
        unpack_one(&archive, &target, "1 2").unwrap();
        assert_eq!(fs::read(outside.join("keep")).unwrap(), b"keep");
        assert!(!outside.join("Data").exists());
        assert_eq!(fs::read(target.join("Data/a.dat")).unwrap(), b"a");
        assert!(!fs::symlink_metadata(&target)
            .unwrap()
            .file_type()
            .is_symlink());
        let leftovers = fs::read_dir(&mods)
            .unwrap()
            .flatten()
            .filter(|entry| {
                entry
                    .file_name()
                    .to_string_lossy()
                    .starts_with(".mod-unpack-")
            })
            .count();
        assert_eq!(leftovers, 0, "the private folder was renamed, not left");
    }

    #[test]
    fn mod_files_refuses_a_deeply_nested_tree() {
        let dir = temp();
        let mods = dir.path().join("mod");
        let mut at = mods.join("Data");
        for index in 0..=MAX_WRAPPER_DEPTH {
            at = at.join(format!("d{index}"));
        }
        fs::create_dir_all(&at).unwrap();
        fs::write(at.join("a.dat"), b"a").unwrap();
        let error = mod_files(&mods, None).unwrap_err();
        assert!(error.to_string().contains("nested too deeply"), "{error}");
    }

    #[test]
    fn build_overlay_stays_under_out_and_leaves_the_game_unchanged() {
        let dir = temp();
        let game = dir.path().join("game");
        fs::create_dir_all(game.join("Data")).unwrap();
        fs::write(game.join("Data/base.dat"), b"base").unwrap();
        fs::write(game.join("eboot.bin"), b"eboot").unwrap();
        let source = dir.path().join("mods/M");
        fs::create_dir_all(source.join("Data")).unwrap();
        fs::write(source.join("Data/base.dat"), b"mod").unwrap();
        fs::write(source.join("Data/new.dat"), b"new").unwrap();
        let out = dir.path().join("out");
        let overlay = build_overlay(&game, &out, &[("M".to_string(), source)]).unwrap();
        let out = fs::canonicalize(&out).unwrap();
        assert!(overlay.starts_with(&out));
        assert_eq!(fs::read(game.join("Data/base.dat")).unwrap(), b"base");
        assert!(!game.join("Data/new.dat").exists());
        assert_eq!(fs::read(overlay.join("Data/base.dat")).unwrap(), b"mod");
        assert_eq!(fs::read(overlay.join("Data/new.dat")).unwrap(), b"new");
    }

    #[cfg(windows)]
    #[test]
    fn windows_overlay_is_under_out() {
        let dir = temp();
        let game = dir.path().join("game");
        fs::create_dir_all(game.join("Data")).unwrap();
        fs::write(game.join("Data/base.dat"), b"base").unwrap();
        let source = dir.path().join("mods/M");
        fs::create_dir_all(source.join("Data")).unwrap();
        fs::write(source.join("Data/base.dat"), b"mod").unwrap();
        let out = dir.path().join("a").join("different").join("out");
        let overlay = build_overlay(&game, &out, &[("M".to_string(), source)]).unwrap();
        assert!(overlay.starts_with(fs::canonicalize(&out).unwrap()));
    }
}
