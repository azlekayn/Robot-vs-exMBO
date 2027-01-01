//! The save folder MBON mounts at startup: `<user>/savedata/<profile>/<title>/sce_sdmemory/`.
//!
//! The game mounts `sce_sdmemory` without creating it and expects `memory.dat` inside; on a fresh
//! saves folder the mount fails and the game stops at a black screen after the save dialog. The
//! launcher creates the empty 2 MiB file before starting, so only a missing one is made and an
//! existing save is never touched.

use std::fs::{self, OpenOptions};
use std::io::{self, Write};
use std::path::{Path, PathBuf};

use super::installation::Installation;
use super::paths::Paths;
use super::profiles;
use super::settings::Settings;

/// The save directory the game mounts before the title screen.
pub const SAVE_DIR: &str = "sce_sdmemory";
/// The file inside it that the mount expects.
pub const SEED_FILE: &str = "memory.dat";
/// The size the game reserves for it.
pub const SEED_BYTES: u64 = 2 * 1024 * 1024;
const CHUNK_BYTES: usize = 16 * 1024;

/// The title-id shape the game uses: four uppercase letters and five digits (`CUSA15006`).
fn valid_title_id(text: &str) -> bool {
    let bytes = text.as_bytes();
    bytes.len() == 9
        && bytes[..4].iter().all(u8::is_ascii_uppercase)
        && bytes[4..].iter().all(u8::is_ascii_digit)
}

fn valid_profile_id(text: &str) -> bool {
    !text.is_empty() && text.len() < 16 && text.bytes().all(|byte| byte.is_ascii_digit())
}

/// The seed file of profile `profile_id` and title `title_id`; `None` when either is not a plain
/// id, so neither can leave the saves folder.
pub fn seed_path(user_dir: &Path, profile_id: &str, title_id: &str) -> Option<PathBuf> {
    (valid_profile_id(profile_id) && valid_title_id(title_id)).then(|| {
        user_dir
            .join("savedata")
            .join(profile_id)
            .join(title_id)
            .join(SAVE_DIR)
            .join(SEED_FILE)
    })
}

/// Creates `path` filled with zeros unless a file is already there; returns whether it created
/// it. An existing file is left as it is.
fn create_zero_file(path: &Path) -> io::Result<bool> {
    match fs::metadata(path) {
        Ok(meta) if meta.is_file() => return Ok(false),
        Ok(_) => {
            return Err(io::Error::new(
                io::ErrorKind::InvalidInput,
                format!("{} is not a file", path.display()),
            ))
        }
        Err(error) if error.kind() == io::ErrorKind::NotFound => {}
        Err(error) => return Err(error),
    }
    let Some(parent) = path.parent() else {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            "the save seed has no parent folder",
        ));
    };
    fs::create_dir_all(parent)?;
    let mut file = match OpenOptions::new().write(true).create_new(true).open(path) {
        Ok(file) => file,
        Err(error) if error.kind() == io::ErrorKind::AlreadyExists => return Ok(false),
        Err(error) => return Err(error),
    };
    let zeros = [0u8; CHUNK_BYTES];
    let mut left = SEED_BYTES;
    let filled = (|| -> io::Result<()> {
        while left > 0 {
            let take = left.min(CHUNK_BYTES as u64) as usize;
            file.write_all(&zeros[..take])?;
            left -= take as u64;
        }
        file.flush()
    })();
    if let Err(error) = filled {
        drop(file);
        let _ = fs::remove_file(path);
        return Err(error);
    }
    Ok(true)
}

/// Creates the missing seed of every profile of `profile_ids` for `title_id`; returns the paths
/// it made.
pub fn ensure_seed(
    user_dir: &Path,
    title_id: &str,
    profile_ids: &[String],
) -> io::Result<Vec<PathBuf>> {
    if !valid_title_id(title_id) {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            format!("{title_id:?} is not a title id"),
        ));
    }
    let mut created = Vec::new();
    for profile in profile_ids {
        let Some(path) = seed_path(user_dir, profile, title_id) else {
            continue;
        };
        if create_zero_file(&path)? {
            created.push(path);
        }
    }
    Ok(created)
}

/// Creates the seed for the launch's title when it is the game the launcher's profile knows
/// (MBON). Other titles are left alone.
pub fn ensure_for_launch(settings: &Settings, paths: &Paths) -> io::Result<Vec<PathBuf>> {
    let installation = Installation::read(
        &settings.get_str("game_dir"),
        &settings.get_str("update_dir"),
    );
    if installation.profile().is_none() {
        return Ok(Vec::new());
    }
    let Some(title_id) = installation.title_id() else {
        return Ok(Vec::new());
    };
    if !valid_title_id(title_id) {
        return Ok(Vec::new());
    }
    let user_dir = paths.user_dir(&settings.get_str("user_dir"));
    let list = profiles::read(&user_dir, &settings.get_str("player_name"))?;
    let profile_ids: Vec<String> = list.into_iter().map(|profile| profile.id).collect();
    ensure_seed(&user_dir, title_id, &profile_ids)
}
