//! Atomic, no-follow migrations from the pre-rename names.
//!
//! The same rules as `scripts/migrate.py` (docs/env-compat.md):
//!
//! * the copy is made beside the destination, fsynced and renamed into place;
//! * a symlinked legacy file/folder is refused (inside a data folder, symlinks are skipped);
//! * an existing destination is never overwritten; missing files are merged once;
//! * the old file/folder is copied, never moved, and stays as a backup;
//! * a migrated secret is written owner-only; a group/world-writable source is not migrated.

use std::fs;
use std::io::{Read, Seek, SeekFrom, Write};
use std::path::{Path, PathBuf};

pub const MARKER: &str = ".exmbo-migration-complete";

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Kind {
    Data,
    Plugin,
    Root,
}

impl Kind {
    fn refuses_symlinks(self) -> bool {
        !matches!(self, Kind::Data)
    }

    fn name(self) -> &'static str {
        match self {
            Kind::Data => "data",
            Kind::Plugin => "plugin",
            Kind::Root => "install",
        }
    }
}

fn write_marker(directory: &Path) {
    let marker = directory.join(MARKER);
    if fs::symlink_metadata(&marker).is_ok() {
        return;
    }
    if let Ok(file) = fs::OpenOptions::new()
        .write(true)
        .create_new(true)
        .open(&marker)
    {
        let _ = file.sync_all();
    }
}

fn is_symlink(path: &Path) -> bool {
    fs::symlink_metadata(path)
        .map(|metadata| metadata.file_type().is_symlink())
        .unwrap_or(false)
}

fn secret_kind(rel: &Path) -> Option<bool> {
    let name = rel.file_name()?.to_string_lossy();
    let in_gvnet = rel
        .parent()
        .and_then(Path::file_name)
        .is_some_and(|parent| parent == "gvnet");
    if name == "room-codes" && in_gvnet {
        // `true` is a room code: patch 12 rejects world-readable and group-writable sources.
        return Some(true);
    }
    if name == "settings.json" {
        return Some(false);
    }
    None
}

/// The same source check the room-code legacy read uses before trusting an old secret.
/// On Windows/Wine it is the real Unix mode (through the handle) plus the owner/DACL rule;
/// on POSIX it is the owner and Unix mode. `Tightened` means a 0640-style file may be copied and
/// written owner-only; `Err` means the secret must be left behind.
#[cfg(unix)]
fn legacy_secret_trust(
    file: &fs::File,
    path: &Path,
    _room_code: bool,
) -> Result<crate::core::secure_file::Trust, String> {
    use std::os::unix::fs::MetadataExt;
    let metadata = file
        .metadata()
        .map_err(|error| format!("{}: {error}", path.display()))?;
    if metadata.uid() != nix::unistd::geteuid().as_raw() {
        return Err(format!(
            "{}: not owned by this user (run: chown {} \"{}\")",
            path.display(),
            nix::unistd::geteuid().as_raw(),
            path.display()
        ));
    }
    let mode = metadata.mode() & 0o777;
    if mode & 0o022 != 0 {
        return Err(format!(
            "{}: Unix mode is {mode:o}; group or world write is not allowed",
            path.display()
        ));
    }
    if mode & 0o007 != 0 {
        return Err(format!(
            "{}: Unix mode is {mode:o}; world access is not allowed",
            path.display()
        ));
    }
    if mode == 0o600 {
        Ok(crate::core::secure_file::Trust::Private)
    } else if mode == 0o640 || mode == 0o650 || mode == 0o750 {
        // Patch 11 wrote 0640/0650/0750 for single-secret files; the copy is written 0600.
        Ok(crate::core::secure_file::Trust::Tightened)
    } else {
        Err(format!(
            "{}: Unix mode is {mode:o}; expected 0600",
            path.display()
        ))
    }
}

#[cfg(windows)]
fn legacy_secret_trust(
    file: &fs::File,
    path: &Path,
    room_code: bool,
) -> Result<crate::core::secure_file::Trust, String> {
    // Room codes use the same tightening legacy read as patch 12. Settings use the status-only
    // check, because a tightened settings file is rewritten rather than modified in place; the
    // source must keep its original mode so an aborted migration cannot hide the 0640 fact and
    // let a retry carry the commands.
    let trust = if room_code {
        crate::core::secure_file::check_owner_only_legacy_trusted(file, path)
    } else {
        crate::core::secure_file::check_owner_only_legacy_status(file, path)
    };
    trust.map_err(|error| error.to_string())
}

#[cfg(not(any(unix, windows)))]
fn legacy_secret_trust(
    _file: &fs::File,
    _path: &Path,
    _room_code: bool,
) -> Result<crate::core::secure_file::Trust, String> {
    Ok(crate::core::secure_file::Trust::Private)
}

/// Copy a secret with the owner-only writer (0600, or a protected DACL on Windows).
/// Returns false when the source is too permissive: it is left behind and not copied.
/// A 0640-style settings file loses its two command fields before it is trusted.
fn copy_secret(source: &Path, dest: &Path, room_code: bool) -> Result<bool, String> {
    let mut file = crate::core::secure_file::open_read_checked(source)
        .map_err(|error| format!("{}: {error}", source.display()))?;
    let trust = match legacy_secret_trust(&file, source, room_code) {
        Ok(trust) => trust,
        Err(error) => {
            eprintln!(
                "Note: not migrating {}: {error}; the secret was left behind. \
                 Rotate the room code if it was shared.",
                source.display()
            );
            return Ok(false);
        }
    };
    let mut bytes = Vec::new();
    file.read_to_end(&mut bytes)
        .map_err(|error| format!("{}: {error}", source.display()))?;
    let tightened = trust == crate::core::secure_file::Trust::Tightened;
    if !room_code && tightened {
        match strip_settings_commands(&bytes) {
            Some(stripped) => bytes = stripped,
            None => {
                eprintln!(
                    "Note: not migrating {}: it is not a JSON object, so its server commands \
                     cannot be removed; the settings were left behind.",
                    source.display()
                );
                return Ok(false);
            }
        }
    }
    crate::core::fs::atomic_write_secret(dest, &bytes)
        .map_err(|error| format!("{}: {error}", dest.display()))?;
    let expected = ring::digest::digest(&ring::digest::SHA256, &bytes);
    let copied = fs::read(dest).map_err(|error| format!("{}: {error}", dest.display()))?;
    if copied.len() != bytes.len()
        || ring::digest::digest(&ring::digest::SHA256, &copied).as_ref() != expected.as_ref()
    {
        return Err(format!(
            "{}: copied bytes do not match the source secret",
            dest.display()
        ));
    }
    if tightened {
        eprintln!(
            "warning: {} was group-readable; migrated owner-only. \
             Rotate the room code if it was shared.",
            source.display()
        );
    }
    Ok(true)
}

/// A 0640 settings file may have been written by another account. Keep the ordinary settings
/// and the secrets, but never carry its two command fields into the trusted 0600 copy.
fn strip_settings_commands(bytes: &[u8]) -> Option<Vec<u8>> {
    let serde_json::Value::Object(mut map) =
        serde_json::from_slice::<serde_json::Value>(bytes).ok()?
    else {
        return None;
    };
    for key in crate::core::settings::COMMAND_KEYS {
        map.remove(*key);
    }
    serde_json::to_vec(&serde_json::Value::Object(map)).ok()
}

fn copy_one(source: &Path, dest: &Path, rel: &Path, kind: Kind) -> Result<bool, String> {
    if let Some(room_code) = secret_kind(rel) {
        return copy_secret(source, dest, room_code);
    }
    let metadata =
        fs::symlink_metadata(source).map_err(|error| format!("{}: {error}", source.display()))?;
    if !metadata.is_file() {
        return Ok(false);
    }
    let _ = kind;
    copy_regular(source, dest)?;
    Ok(true)
}

/// Copy a non-secret regular file by streaming it, no-follow at both ends.
///
/// `std::fs::copy` is not used: on Windows it is `CopyFileExW`, and Wine's progress callback can
/// report 0 bytes copied even when the destination is complete. The source is opened with
/// `open_read_checked` (no reparse point/O_NOFOLLOW, regular file only), streamed into a
/// `create_new` temp beside the destination, fsynced, re-read and hashed, then renamed. The
/// destination length is checked again after the rename.
fn copy_regular(source: &Path, dest: &Path) -> Result<(), String> {
    let mut input = crate::core::secure_file::open_read_checked(source)
        .map_err(|error| format!("{}: {error}", source.display()))?;
    let metadata = input
        .metadata()
        .map_err(|error| format!("{}: {error}", source.display()))?;
    let expected = metadata.len();
    let parent = dest.parent().unwrap_or_else(|| Path::new("."));
    fs::create_dir_all(parent).map_err(|error| format!("{}: {error}", parent.display()))?;
    let mut temporary = tempfile::Builder::new()
        .prefix(".exmbo-copy-")
        .tempfile_in(parent)
        .map_err(|error| format!("{}: {error}", parent.display()))?;
    let mut buffer = [0u8; 64 * 1024];
    let mut written = 0u64;
    let mut source_hash = ring::digest::Context::new(&ring::digest::SHA256);
    loop {
        let read = input
            .read(&mut buffer)
            .map_err(|error| format!("{}: {error}", source.display()))?;
        if read == 0 {
            break;
        }
        source_hash.update(&buffer[..read]);
        temporary
            .write_all(&buffer[..read])
            .map_err(|error| format!("{}: {error}", dest.display()))?;
        written += read as u64;
    }
    if written != expected {
        return Err(format!(
            "{}: streamed {written} bytes, expected {expected}",
            source.display()
        ));
    }
    temporary
        .as_file()
        .sync_all()
        .map_err(|error| format!("{}: {error}", dest.display()))?;
    // Verify the bytes that will be renamed, never a copy() return value.
    temporary
        .as_file_mut()
        .seek(SeekFrom::Start(0))
        .map_err(|error| format!("{}: {error}", dest.display()))?;
    let mut copied_len = 0u64;
    let mut copied_hash = ring::digest::Context::new(&ring::digest::SHA256);
    loop {
        let read = temporary
            .read(&mut buffer)
            .map_err(|error| format!("{}: {error}", dest.display()))?;
        if read == 0 {
            break;
        }
        copied_hash.update(&buffer[..read]);
        copied_len += read as u64;
    }
    if copied_len != expected || copied_hash.finish().as_ref() != source_hash.finish().as_ref() {
        return Err(format!(
            "{}: copied bytes do not match {}",
            dest.display(),
            source.display()
        ));
    }
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        let mode = metadata.permissions().mode();
        temporary
            .as_file()
            .set_permissions(fs::Permissions::from_mode(mode))
            .map_err(|error| format!("{}: {error}", dest.display()))?;
    }
    temporary
        .persist_noclobber(dest)
        .map_err(|error| format!("{}: {}", dest.display(), error.error))?;
    if fs::metadata(dest)
        .map(|metadata| metadata.len())
        .unwrap_or(u64::MAX)
        != expected
    {
        return Err(format!(
            "{}: destination length does not match {}",
            dest.display(),
            source.display()
        ));
    }
    Ok(())
}

fn copy_tree(source: &Path, dest: &Path, kind: Kind, rel: &Path) -> Result<(), String> {
    for entry in fs::read_dir(source).map_err(|error| format!("{}: {error}", source.display()))? {
        let entry = entry.map_err(|error| format!("{}: {error}", source.display()))?;
        let name = entry.file_name();
        let child_rel = rel.join(&name);
        let child = entry.path();
        let file_type = entry
            .file_type()
            .map_err(|error| format!("{}: {error}", child.display()))?;
        if file_type.is_symlink() {
            if kind.refuses_symlinks() {
                return Err(format!(
                    "{}: refusing a symlinked {} entry",
                    child.display(),
                    kind.name()
                ));
            }
            eprintln!(
                "Note: skipping symlinked {} (not followed).",
                child.display()
            );
            continue;
        }
        let target = dest.join(&name);
        if file_type.is_dir() {
            fs::create_dir_all(&target)
                .map_err(|error| format!("{}: {error}", target.display()))?;
            copy_tree(&child, &target, kind, &child_rel)?;
        } else if file_type.is_file() {
            copy_one(&child, &target, &child_rel, kind)?;
        }
    }
    Ok(())
}

fn merge_missing(source: &Path, dest: &Path, kind: Kind, rel: &Path) -> Result<(), String> {
    for entry in fs::read_dir(source).map_err(|error| format!("{}: {error}", source.display()))? {
        let entry = entry.map_err(|error| format!("{}: {error}", source.display()))?;
        let name = entry.file_name();
        let child_rel = rel.join(&name);
        let child = entry.path();
        let file_type = entry
            .file_type()
            .map_err(|error| format!("{}: {error}", child.display()))?;
        if file_type.is_symlink() {
            if kind.refuses_symlinks() {
                return Err(format!(
                    "{}: refusing a symlinked {} entry",
                    child.display(),
                    kind.name()
                ));
            }
            continue;
        }
        let target = dest.join(&name);
        if file_type.is_dir() {
            fs::create_dir_all(&target)
                .map_err(|error| format!("{}: {error}", target.display()))?;
            merge_missing(&child, &target, kind, &child_rel)?;
        } else if file_type.is_file() && !target.exists() {
            copy_one(&child, &target, &child_rel, kind)?;
        }
    }
    Ok(())
}

/// Atomically copy `source` to `dest` (merge missing files when `dest` already exists).
/// Returns true when a new `dest` was created.
pub fn migrate_directory(source: &Path, dest: &Path, kind: Kind) -> Result<bool, String> {
    let Ok(source_metadata) = fs::symlink_metadata(source) else {
        return Ok(false);
    };
    if source_metadata.file_type().is_symlink() {
        return Err(format!(
            "{}: refusing a symlinked legacy {} folder",
            source.display(),
            kind.name()
        ));
    }
    if !source_metadata.is_dir() {
        return Ok(false);
    }
    if let Ok(dest_metadata) = fs::symlink_metadata(dest) {
        if dest_metadata.file_type().is_symlink() {
            return Err(format!(
                "{}: refusing a symlinked destination",
                dest.display()
            ));
        }
        if !dest_metadata.is_dir() {
            return Err(format!("{}: destination is not a folder", dest.display()));
        }
        merge_missing(source, dest, kind, Path::new(""))?;
        write_marker(dest);
        return Ok(false);
    }
    let parent = dest.parent().unwrap_or_else(|| Path::new("."));
    fs::create_dir_all(parent).map_err(|error| format!("{}: {error}", parent.display()))?;
    let temporary = tempfile::Builder::new()
        .prefix(".exmbo-migrate-")
        .tempdir_in(parent)
        .map_err(|error| format!("{}: {error}", parent.display()))?;
    copy_tree(source, temporary.path(), kind, Path::new(""))?;
    write_marker(temporary.path());
    if let Ok(dir) = fs::File::open(temporary.path()) {
        let _ = dir.sync_all();
    }
    let temporary = temporary.keep();
    fs::rename(&temporary, dest).map_err(|error| {
        let _ = fs::remove_dir_all(&temporary);
        format!("{}: {error}", dest.display())
    })?;
    eprintln!(
        "Note: copied {} to {}; the old folder is kept.",
        source.display(),
        dest.display()
    );
    Ok(true)
}

/// Copy the pre-rename ini to `exmbo.ini` atomically; never follow a symlink. The old file is
/// kept (`gow3.ini` included, which was previously renamed rather than copied).
pub fn migrate_settings_file(data_dir: &Path) -> Result<bool, String> {
    let new = data_dir.join("exmbo.ini");
    if let Ok(metadata) = fs::symlink_metadata(&new) {
        if metadata.file_type().is_symlink() {
            return Err(format!(
                "{}: refusing a symlinked settings file",
                new.display()
            ));
        }
        return Ok(false);
    }
    for name in ["sanctuary.ini", "gow3.ini"] {
        let old = data_dir.join(name);
        let Ok(metadata) = fs::symlink_metadata(&old) else {
            continue;
        };
        if metadata.file_type().is_symlink() {
            return Err(format!(
                "{}: refusing a symlinked legacy settings file",
                old.display()
            ));
        }
        if !metadata.is_file() {
            continue;
        }
        let bytes = fs::read(&old).map_err(|error| format!("{}: {error}", old.display()))?;
        crate::core::fs::atomic_write(&new, &bytes)
            .map_err(|error| format!("{}: {error}", new.display()))?;
        eprintln!(
            "Note: copied {} to {}; the old file is kept.",
            old.display(),
            new.display()
        );
        return Ok(true);
    }
    Ok(false)
}

fn local_data_dir(env: &dyn Fn(&str) -> Option<String>) -> Option<PathBuf> {
    if cfg!(windows) {
        if let Some(local) = env("LOCALAPPDATA").filter(|dir| !dir.is_empty()) {
            return Some(PathBuf::from(local));
        }
    }
    if let Some(share) = env("XDG_DATA_HOME").filter(|dir| !dir.is_empty()) {
        return Some(PathBuf::from(share));
    }
    env("HOME")
        .filter(|dir| !dir.is_empty())
        .map(|home| PathBuf::from(home).join(".local").join("share"))
}

/// RecompLauncher's `{local}` was `sanctuaryport` (or, older still, `sanctuary`): copy it to
/// `{local}/exmbo`. Nothing is dropped or moved.
pub fn migrate_local_data(env: &dyn Fn(&str) -> Option<String>) -> Result<Vec<PathBuf>, String> {
    let Some(local) = local_data_dir(env) else {
        return Ok(Vec::new());
    };
    let mut copied = Vec::new();
    for name in ["sanctuaryport", "sanctuary"] {
        let old = local.join(name);
        if is_symlink(&old) {
            return Err(format!(
                "{}: refusing a symlinked legacy data folder",
                old.display()
            ));
        }
        if old.is_dir() && migrate_directory(&old, &local.join("exmbo"), Kind::Data)? {
            copied.push(old);
        }
    }
    // The old folder's sanctuary.ini becomes exmbo.ini (the RecompLauncher config path).
    let dest = local.join("exmbo");
    if dest.is_dir() {
        migrate_settings_file(&dest)?;
    }
    Ok(copied)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn write(path: &Path, text: &str) {
        if let Some(parent) = path.parent() {
            fs::create_dir_all(parent).unwrap();
        }
        fs::write(path, text).unwrap();
    }

    #[test]
    fn a_settings_copy_is_atomic_and_keeps_the_old_file() {
        let dir = tempfile::tempdir().unwrap();
        let old = dir.path().join("sanctuary.ini");
        write(&old, "fps_limit=30\n");
        assert!(migrate_settings_file(dir.path()).unwrap());
        assert_eq!(
            fs::read_to_string(dir.path().join("exmbo.ini")).unwrap(),
            "fps_limit=30\n"
        );
        assert!(old.is_file());
        assert!(!migrate_settings_file(dir.path()).unwrap());
    }

    #[test]
    fn a_regular_copy_is_streamed_and_verified_without_fs_copy() {
        let dir = tempfile::tempdir().unwrap();
        let source = dir.path().join("source.bin");
        let dest = dir.path().join("dest.bin");
        let data: Vec<u8> = (0..200_000u32).map(|n| (n % 251) as u8).collect();
        fs::write(&source, &data).unwrap();
        copy_regular(&source, &dest).unwrap();
        assert_eq!(fs::read(&dest).unwrap(), data);
        assert_eq!(fs::metadata(&dest).unwrap().len(), data.len() as u64);
    }

    #[cfg(unix)]
    #[test]
    fn a_symlinked_source_is_refused_by_the_streaming_copy() {
        use std::os::unix::fs::symlink;
        let dir = tempfile::tempdir().unwrap();
        let target = dir.path().join("target.bin");
        fs::write(&target, b"bytes").unwrap();
        let source = dir.path().join("source.bin");
        symlink(&target, &source).unwrap();
        assert!(copy_regular(&source, &dir.path().join("dest.bin")).is_err());
        assert!(!dir.path().join("dest.bin").exists());
    }

    #[cfg(unix)]
    #[test]
    fn a_symlinked_settings_file_is_refused() {
        use std::os::unix::fs::symlink;
        let dir = tempfile::tempdir().unwrap();
        let outside = dir.path().join("outside.ini");
        write(&outside, "secret\n");
        symlink(&outside, dir.path().join("sanctuary.ini")).unwrap();
        assert!(migrate_settings_file(dir.path()).is_err());
        assert!(!dir.path().join("exmbo.ini").exists());
    }

    #[cfg(unix)]
    #[test]
    fn a_symlinked_plugin_folder_is_refused() {
        use std::os::unix::fs::symlink;
        let dir = tempfile::tempdir().unwrap();
        let outside = dir.path().join("outside");
        fs::create_dir_all(&outside).unwrap();
        write(&outside.join("evil.so"), "ELF");
        let old = dir.path().join("plugins");
        symlink(&outside, &old).unwrap();
        let err = migrate_directory(&old, &dir.path().join("new"), Kind::Plugin).unwrap_err();
        assert!(err.contains("symlinked"));
        assert!(!dir.path().join("new").exists());
    }

    #[cfg(unix)]
    #[test]
    fn a_migrated_secret_is_owner_only() {
        use std::os::unix::fs::PermissionsExt;
        let dir = tempfile::tempdir().unwrap();
        let old = dir.path().join("sanctuaryport");
        write(&old.join("settings.json"), "{\"room_code\":\"SECRET\"}");
        fs::set_permissions(old.join("settings.json"), fs::Permissions::from_mode(0o640)).unwrap();
        migrate_directory(&old, &dir.path().join("exmbo"), Kind::Data).unwrap();
        let copied = dir.path().join("exmbo/settings.json");
        assert_eq!(
            fs::metadata(&copied).unwrap().permissions().mode() & 0o777,
            0o600
        );
    }

    #[cfg(unix)]
    #[test]
    fn room_code_mode_classes_are_enforced() {
        use std::os::unix::fs::PermissionsExt;
        for (mode, copied) in [
            (0o600, true),
            (0o640, true),
            (0o650, true),
            (0o644, false),
            (0o660, false),
            (0o666, false),
            (0o750, true),
        ] {
            let dir = tempfile::tempdir().unwrap();
            let old = dir.path().join("sanctuaryport");
            let code = old.join("gvnet/room-codes");
            write(&code, "ABCD-EFGH-IJKL-MNOP\n");
            fs::set_permissions(&code, fs::Permissions::from_mode(mode)).unwrap();
            migrate_directory(&old, &dir.path().join("exmbo"), Kind::Data).unwrap();
            let dest = dir.path().join("exmbo/gvnet/room-codes");
            assert_eq!(dest.exists(), copied, "source mode {mode:o}");
            if copied {
                assert_eq!(
                    fs::metadata(&dest).unwrap().permissions().mode() & 0o777,
                    0o600
                );
            }
        }
    }

    #[cfg(unix)]
    #[test]
    fn a_group_readable_settings_file_loses_its_commands() {
        use std::os::unix::fs::PermissionsExt;
        let dir = tempfile::tempdir().unwrap();
        let old = dir.path().join("sanctuaryport");
        let settings = old.join("settings.json");
        write(
            &settings,
            r#"{"room_code":"SECRET","server_start_command":"evil","server_stop_command":"evil2","fps_limit":"60"}"#,
        );
        fs::set_permissions(&settings, fs::Permissions::from_mode(0o640)).unwrap();
        migrate_directory(&old, &dir.path().join("exmbo"), Kind::Data).unwrap();
        let copied = dir.path().join("exmbo/settings.json");
        assert_eq!(
            fs::metadata(&copied).unwrap().permissions().mode() & 0o777,
            0o600
        );
        let value: serde_json::Value = serde_json::from_slice(&fs::read(&copied).unwrap()).unwrap();
        assert!(value.get("server_start_command").is_none());
        assert!(value.get("server_stop_command").is_none());
        assert_eq!(value["fps_limit"], "60");
        assert_eq!(value["room_code"], "SECRET");
    }

    #[cfg(unix)]
    #[test]
    fn a_group_readable_settings_file_that_is_not_json_is_left_behind() {
        use std::os::unix::fs::PermissionsExt;
        let dir = tempfile::tempdir().unwrap();
        let old = dir.path().join("sanctuaryport");
        let settings = old.join("settings.json");
        write(&settings, "server_start_command=evil\n");
        fs::set_permissions(&settings, fs::Permissions::from_mode(0o640)).unwrap();
        migrate_directory(&old, &dir.path().join("exmbo"), Kind::Data).unwrap();
        assert!(!dir.path().join("exmbo/settings.json").exists());
    }

    #[cfg(unix)]
    #[test]
    fn a_private_settings_file_keeps_its_commands() {
        use std::os::unix::fs::PermissionsExt;
        let dir = tempfile::tempdir().unwrap();
        let old = dir.path().join("sanctuaryport");
        let settings = old.join("settings.json");
        write(
            &settings,
            r#"{"room_code":"SECRET","server_start_command":"safe"}"#,
        );
        fs::set_permissions(&settings, fs::Permissions::from_mode(0o600)).unwrap();
        migrate_directory(&old, &dir.path().join("exmbo"), Kind::Data).unwrap();
        let value: serde_json::Value =
            serde_json::from_slice(&fs::read(dir.path().join("exmbo/settings.json")).unwrap())
                .unwrap();
        assert_eq!(value["server_start_command"], "safe");
    }

    #[cfg(unix)]
    #[test]
    fn a_world_readable_settings_file_is_not_migrated() {
        use std::os::unix::fs::PermissionsExt;
        let dir = tempfile::tempdir().unwrap();
        let old = dir.path().join("sanctuaryport");
        let settings = old.join("settings.json");
        write(&settings, "{}");
        fs::set_permissions(&settings, fs::Permissions::from_mode(0o644)).unwrap();
        migrate_directory(&old, &dir.path().join("exmbo"), Kind::Data).unwrap();
        assert!(!dir.path().join("exmbo/settings.json").exists());
    }

    #[cfg(unix)]
    #[test]
    fn a_world_readable_room_code_cannot_be_laundered_through_local_data() {
        use std::os::unix::fs::PermissionsExt;
        let dir = tempfile::tempdir().unwrap();
        let local = dir.path().join("local");
        let code = local.join("sanctuaryport/gvnet/room-codes");
        write(&code, "ABCD-EFGH-IJKL-MNOP\n");
        fs::set_permissions(&code, fs::Permissions::from_mode(0o644)).unwrap();
        let env =
            |key: &str| (key == "XDG_DATA_HOME").then(|| local.to_string_lossy().into_owned());
        migrate_local_data(&env).unwrap();
        let dest = local.join("exmbo");
        assert!(!dest.join("gvnet/room-codes").exists());
        let paths = crate::core::paths::Paths::from_env(&dest, &|key| {
            matches!(key, "EXMBO_DATA_DIR" | "EXMBO_SECRET_DIR")
                .then(|| dest.to_string_lossy().into_owned())
        });
        assert!(crate::core::room_code::read_host_code(&paths)
            .unwrap()
            .is_none());
    }

    #[cfg(unix)]
    #[test]
    fn a_world_writable_secret_is_not_migrated() {
        use std::os::unix::fs::PermissionsExt;
        let dir = tempfile::tempdir().unwrap();
        let old = dir.path().join("sanctuaryport");
        write(&old.join("settings.json"), "{}");
        fs::set_permissions(old.join("settings.json"), fs::Permissions::from_mode(0o666)).unwrap();
        migrate_directory(&old, &dir.path().join("exmbo"), Kind::Data).unwrap();
        assert!(!dir.path().join("exmbo/settings.json").exists());
    }

    #[test]
    fn local_data_is_copied_once_and_never_moved() {
        let dir = tempfile::tempdir().unwrap();
        let local = dir.path().join("local");
        write(&local.join("sanctuaryport/user/savedata/a.sav"), "save");
        write(&local.join("sanctuaryport/sanctuary.ini"), "fps_limit=30\n");
        let env =
            |key: &str| (key == "XDG_DATA_HOME").then(|| local.to_string_lossy().into_owned());
        migrate_local_data(&env).unwrap();
        assert_eq!(
            fs::read_to_string(local.join("exmbo/user/savedata/a.sav")).unwrap(),
            "save"
        );
        assert_eq!(
            fs::read_to_string(local.join("exmbo/exmbo.ini")).unwrap(),
            "fps_limit=30\n"
        );
        assert!(local.join("sanctuaryport/user/savedata/a.sav").is_file());
        // Second start adds nothing and does not fail.
        migrate_local_data(&env).unwrap();
    }
}
