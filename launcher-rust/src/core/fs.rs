//! Crash-safe file writes and tolerant JSON reads.

use std::io::{self, Write};
use std::path::Path;

use serde::de::DeserializeOwned;

/// Writes `bytes` to a temp file in the target's folder, syncs it and renames it over `path`,
/// so a crash leaves either the old file or the new one. Creates the folder when missing.
///
/// This is the plain writer: it works on any volume, including FAT32/exFAT. Use
/// [`atomic_write_secret`] for a file that may contain a room code, password or token.
pub fn atomic_write(path: &Path, bytes: &[u8]) -> io::Result<()> {
    let parent = match path.parent() {
        Some(p) if !p.as_os_str().is_empty() => p,
        _ => Path::new("."),
    };
    std::fs::create_dir_all(parent)?;
    let mut temp = tempfile::NamedTempFile::new_in(parent)?;
    temp.write_all(bytes)?;
    temp.as_file().sync_all()?;
    temp.persist(path).map_err(|e| e.error)?;
    Ok(())
}

/// Like [`atomic_write`], but an owner-only file: POSIX temp 0600; Windows a protected DACL with
/// the token user as owner and ACE. On Windows a volume without persistent ACLs (FAT32/exFAT) is
/// refused rather than silently dropping the DACL. Use this only for secret-bearing files.
pub fn atomic_write_secret(path: &Path, bytes: &[u8]) -> io::Result<()> {
    let parent = match path.parent() {
        Some(p) if !p.as_os_str().is_empty() => p,
        _ => Path::new("."),
    };
    std::fs::create_dir_all(parent)?;
    #[cfg(not(windows))]
    {
        use std::os::unix::fs::PermissionsExt;
        let mut temp = tempfile::NamedTempFile::new_in(parent)?;
        temp.as_file()
            .set_permissions(std::fs::Permissions::from_mode(0o600))?;
        if temp.as_file().metadata()?.permissions().mode() & 0o777 != 0o600 {
            return Err(io::Error::new(
                io::ErrorKind::PermissionDenied,
                "the filesystem did not keep mode 0600",
            ));
        }
        temp.write_all(bytes)?;
        temp.as_file().sync_all()?;
        temp.persist(path).map_err(|e| e.error)?;
        Ok(())
    }
    #[cfg(windows)]
    {
        let temp = parent.join(format!(
            ".sanctuary-write-{}.tmp",
            crate::core::secure_file::random_suffix()
        ));
        let mut file = crate::core::secure_file::create_owner_only(&temp)?;
        let written = file.write_all(bytes).and_then(|_| file.sync_all());
        drop(file);
        if let Err(error) = written {
            let _ = std::fs::remove_file(&temp);
            return Err(error);
        }
        if let Err(error) = crate::core::secure_file::replace_file(&temp, path) {
            let _ = std::fs::remove_file(&temp);
            return Err(error);
        }
        Ok(())
    }
}

/// The JSON in `path`, or `default` when the file is missing, unreadable or not valid for `T`.
pub fn load_json<T: DeserializeOwned>(path: &Path, default: T) -> T {
    std::fs::read(path)
        .ok()
        .and_then(|bytes| serde_json::from_slice(&bytes).ok())
        .unwrap_or(default)
}

/// The JSON in `path`: `None` when the file is missing, an error when it cannot be read or is not
/// valid for `T`. For the files whose loss the player must hear about (spec §6).
pub fn read_json<T: DeserializeOwned>(path: &Path) -> io::Result<Option<T>> {
    let bytes = match std::fs::read(path) {
        Ok(bytes) => bytes,
        Err(error) if error.kind() == io::ErrorKind::NotFound => return Ok(None),
        Err(error) => return Err(error),
    };
    serde_json::from_slice(&bytes)
        .map(Some)
        .map_err(io::Error::other)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn atomic_write_replaces_whole_file_and_leaves_no_temp() {
        let dir = tempfile::tempdir().unwrap();
        let target = dir.path().join("sub").join("settings.json");
        atomic_write(&target, b"first version, long").unwrap();
        atomic_write(&target, b"second").unwrap();
        assert_eq!(std::fs::read(&target).unwrap(), b"second");
        let names: Vec<_> = std::fs::read_dir(target.parent().unwrap())
            .unwrap()
            .map(|e| e.unwrap().file_name())
            .collect();
        assert_eq!(names, vec![std::ffi::OsString::from("settings.json")]);
    }

    #[cfg(unix)]
    #[test]
    fn atomic_write_keeps_the_old_file_when_the_folder_is_read_only() {
        use std::os::unix::fs::PermissionsExt;
        let dir = tempfile::tempdir().unwrap();
        let target = dir.path().join("settings.json");
        atomic_write(&target, b"old").unwrap();
        std::fs::set_permissions(dir.path(), std::fs::Permissions::from_mode(0o500)).unwrap();
        let result = atomic_write(&target, b"new");
        std::fs::set_permissions(dir.path(), std::fs::Permissions::from_mode(0o700)).unwrap();
        // Root ignores the mode bits, so only assert the contract when the write failed.
        if result.is_err() {
            assert_eq!(std::fs::read(&target).unwrap(), b"old");
            assert_eq!(std::fs::read_dir(dir.path()).unwrap().count(), 1);
        }
    }

    #[cfg(windows)]
    #[test]
    fn atomic_write_creates_an_owner_only_file() {
        use std::fs::File;

        let dir = tempfile::tempdir().unwrap();
        let target = dir.path().join("settings.json");
        atomic_write_secret(&target, b"{\"room_code\":\"ABCDEFGHIJKLMNOP\"}").unwrap();
        let file = File::open(&target).unwrap();
        crate::core::secure_file::check_owner_only(&file, &target).unwrap();
    }

    #[test]
    fn read_json_tells_a_missing_file_from_a_broken_one() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("a.json");
        assert!(matches!(read_json::<Vec<u8>>(&path), Ok(None)));
        std::fs::write(&path, b"{not json").unwrap();
        assert!(read_json::<Vec<u8>>(&path).is_err());
        std::fs::write(&path, b"[4, 5]").unwrap();
        assert_eq!(read_json::<Vec<u8>>(&path).unwrap(), Some(vec![4, 5]));
        assert!(read_json::<Vec<u8>>(dir.path()).is_err());
    }

    #[test]
    fn load_json_returns_default_on_missing_or_invalid() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("a.json");
        assert_eq!(load_json(&path, vec![1]), vec![1]);
        std::fs::write(&path, b"{not json").unwrap();
        assert_eq!(load_json(&path, vec![1]), vec![1]);
        std::fs::write(&path, b"{\"a\": 1}").unwrap();
        assert_eq!(load_json(&path, vec![1]), vec![1]);
        std::fs::write(&path, b"[4, 5]").unwrap();
        assert_eq!(load_json(&path, vec![1]), vec![4, 5]);
    }
}
