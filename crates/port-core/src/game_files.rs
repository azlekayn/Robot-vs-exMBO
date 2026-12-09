//! Update-first file resolution: the base game under its update (`EXMBO_APP0_LOWER`).
//!
//! A PS4 update is a partial replacement set. The runtime reads `/app0` as the update's files
//! over the base game's, and every tool that reads the game before the runtime starts (prepare,
//! the linkers, patches) applies the same rule here: an update file wins, a path the update does
//! not have comes from the base. Nothing in this module writes either folder.

use std::collections::HashSet;
use std::fs;
use std::path::{Path, PathBuf};

use crate::env;

/// The resolved layers for `game`: itself (the update), then the base when the environment names
/// a different one.
pub fn layers(game: &Path) -> Vec<PathBuf> {
    let lower = env::get(env::APP0_LOWER).map(PathBuf::from);
    layers_with(game, lower.as_deref())
}

/// [`layers`] with the base passed explicitly (tests and callers that already resolved it).
pub fn layers_with(game: &Path, lower: Option<&Path>) -> Vec<PathBuf> {
    let game = game.to_path_buf();
    match lower {
        Some(lower) if lower != game.as_path() => vec![game, lower.to_path_buf()],
        _ => vec![game],
    }
}

/// The update's existing file at `relative`, else the base's, else `None`.
pub fn find_with(
    game: &Path,
    lower: Option<&Path>,
    relative: impl AsRef<Path>,
) -> Option<PathBuf> {
    layers_with(game, lower)
        .into_iter()
        .map(|layer| layer.join(relative.as_ref()))
        .find(|path| path.is_file())
}

/// [`find_with`] with the base from the environment.
pub fn find(game: &Path, relative: impl AsRef<Path>) -> Option<PathBuf> {
    let lower = env::get(env::APP0_LOWER).map(PathBuf::from);
    find_with(game, lower.as_deref(), relative)
}

/// The first existing `relative`; when neither layer has it, the game's path (for the error).
pub fn file_with(
    game: &Path,
    lower: Option<&Path>,
    relative: impl AsRef<Path>,
) -> PathBuf {
    let layers = layers_with(game, lower);
    for layer in &layers {
        let candidate = layer.join(relative.as_ref());
        if candidate.is_file() {
            return candidate;
        }
    }
    layers[0].join(relative)
}

/// [`file_with`] with the base from the environment.
pub fn file(game: &Path, relative: impl AsRef<Path>) -> PathBuf {
    let lower = env::get(env::APP0_LOWER).map(PathBuf::from);
    file_with(game, lower.as_deref(), relative)
}

/// The merged names of a folder: the update's spelling first, base-only names after.
pub fn read_dir_with(game: &Path, lower: Option<&Path>, relative: impl AsRef<Path>) -> Vec<PathBuf> {
    let mut found = Vec::new();
    let mut seen = HashSet::new();
    for layer in layers_with(game, lower) {
        let Ok(entries) = fs::read_dir(layer.join(relative.as_ref())) else {
            continue;
        };
        let mut paths: Vec<PathBuf> = entries.flatten().map(|entry| entry.path()).collect();
        paths.sort_by_key(|path| {
            let name = path
                .file_name()
                .map(|name| name.to_string_lossy().into_owned())
                .unwrap_or_default();
            (name.to_lowercase(), name)
        });
        for path in paths {
            let key = path
                .file_name()
                .map(|name| name.to_string_lossy().to_lowercase())
                .unwrap_or_default();
            if seen.insert(key) {
                found.push(path);
            }
        }
    }
    found
}

/// [`read_dir_with`] with the base from the environment.
pub fn read_dir(game: &Path, relative: impl AsRef<Path>) -> Vec<PathBuf> {
    let lower = env::get(env::APP0_LOWER).map(PathBuf::from);
    read_dir_with(game, lower.as_deref(), relative)
}

/// `(path below relative, path)` for the merged tree, update entries first.
///
/// A folder name both layers have is listed once; files under it still come from both, so a
/// partial update directory merges with the base's files. Names compare casefolded, as on the
/// PS4's case-insensitive filesystem.
pub fn walk_with(
    game: &Path,
    lower: Option<&Path>,
    relative: impl AsRef<Path>,
) -> Vec<(PathBuf, PathBuf)> {
    let mut found = Vec::new();
    let mut seen = HashSet::new();
    for layer in layers_with(game, lower) {
        let root = layer.join(relative.as_ref());
        if !root.is_dir() {
            continue;
        }
        let mut entries = Vec::new();
        collect_tree(&root, &root, &mut entries);
        // Python's `sorted(root.rglob('*'), key=relative.as_posix().casefold())` order.
        entries.sort_by_key(|(below, _)| below.to_string_lossy().to_lowercase());
        for (below, path) in entries {
            let key = below.to_string_lossy().to_lowercase();
            if seen.insert(key) {
                found.push((below, path));
            }
        }
    }
    found
}

fn collect_tree(directory: &Path, root: &Path, out: &mut Vec<(PathBuf, PathBuf)>) {
    let Ok(entries) = fs::read_dir(directory) else {
        return;
    };
    for entry in entries.flatten() {
        let path = entry.path();
        let Ok(metadata) = fs::metadata(&path) else {
            continue;
        };
        let below = path.strip_prefix(root).unwrap_or(&path).to_path_buf();
        out.push((below, path.clone()));
        if metadata.is_dir() {
            collect_tree(&path, root, out);
        }
    }
}

/// [`walk_with`] with the base from the environment.
pub fn walk(game: &Path, relative: impl AsRef<Path>) -> Vec<(PathBuf, PathBuf)> {
    let lower = env::get(env::APP0_LOWER).map(PathBuf::from);
    walk_with(game, lower.as_deref(), relative)
}

#[cfg(test)]
#[allow(clippy::unwrap_used, clippy::expect_used)]
mod tests {
    use super::*;

    fn write(path: &Path, bytes: &[u8]) {
        fs::create_dir_all(path.parent().unwrap()).unwrap();
        fs::write(path, bytes).unwrap();
    }

    #[test]
    fn the_update_wins_and_the_base_fills_the_gaps() {
        let root = tempfile::tempdir().unwrap();
        let update = root.path().join("update");
        let base = root.path().join("base");
        write(&update.join("eboot.bin"), b"update eboot");
        write(&base.join("eboot.bin"), b"base eboot");
        write(&base.join("sce_module/libc.prx"), b"base libc");
        write(&update.join("sce_sys/param.sfo"), b"update sfo");

        assert_eq!(
            file_with(&update, Some(&base), "eboot.bin"),
            update.join("eboot.bin")
        );
        assert_eq!(
            file_with(&update, Some(&base), "sce_module/libc.prx"),
            base.join("sce_module/libc.prx")
        );
        assert_eq!(
            file_with(&update, Some(&base), "sce_sys/param.sfo"),
            update.join("sce_sys/param.sfo")
        );
        assert!(find_with(&update, Some(&base), "missing.bin").is_none());
    }

    #[test]
    fn module_listing_merges_and_the_update_spelling_wins() {
        let root = tempfile::tempdir().unwrap();
        let update = root.path().join("update");
        let base = root.path().join("base");
        write(&update.join("sce_module/libSceFios2.prx"), b"");
        write(&base.join("sce_module/libc.prx"), b"");
        write(&base.join("sce_module/libSceFios2.prx"), b"");

        let names: Vec<String> = read_dir_with(&update, Some(&base), "sce_module")
            .iter()
            .map(|path| path.file_name().unwrap().to_string_lossy().into_owned())
            .collect();
        assert_eq!(names, vec!["libSceFios2.prx", "libc.prx"]);
    }

    #[test]
    fn a_partial_resource_folder_merges_with_the_base() {
        let root = tempfile::tempdir().unwrap();
        let update = root.path().join("update");
        let base = root.path().join("base");
        write(&update.join("dvdroot_ps4/new/file.bin"), b"new");
        write(&base.join("dvdroot_ps4/old/file.bin"), b"old");
        write(&base.join("dvdroot_ps4/new/file.bin"), b"base copy");

        let found = walk_with(&update, Some(&base), "dvdroot_ps4");
        let files: Vec<String> = found
            .iter()
            .filter(|(_, path)| path.is_file())
            .map(|(below, _)| below.to_string_lossy().into_owned())
            .collect();
        assert_eq!(files.len(), 2);
        assert!(files.iter().any(|path| path.ends_with("new/file.bin")));
        assert!(files.iter().any(|path| path.ends_with("old/file.bin")));
    }
}
