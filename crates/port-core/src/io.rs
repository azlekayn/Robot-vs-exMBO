//! File helpers whose behaviour matches the Python calls the steps replace.

use std::fs::{self, File};
use std::io::{self, Read};
use std::path::Path;

/// Windows' `canonicalize` returns a verbatim `\\?\` path; Python's `Path.resolve()` does not.
/// Strip the prefix so printed paths and compared roots match the Python steps.
pub fn plain_path(path: std::path::PathBuf) -> std::path::PathBuf {
    #[cfg(windows)]
    {
        let text = path.as_os_str().to_string_lossy();
        if let Some(rest) = text.strip_prefix(r"\\?\UNC\") {
            return std::path::PathBuf::from(format!("\\\\{rest}"));
        }
        if let Some(rest) = text.strip_prefix(r"\\?\") {
            return std::path::PathBuf::from(rest);
        }
    }
    path
}

/// The largest text file a step reads into memory (configs, manifests, readmes). Python reads
/// these without a bound; the port fails closed on a hostile multi-gigabyte file.
pub const MAX_TEXT: u64 = 16 * 1024 * 1024;

/// `Path.read_bytes`-style read of a text file: UTF-8 strictly, as `read_text(encoding='utf-8')`.
pub fn read_text(path: &Path) -> io::Result<String> {
    let bytes = fs::read(path)?;
    String::from_utf8(bytes).map_err(|error| io::Error::new(io::ErrorKind::InvalidData, error))
}

/// [`read_text`] with a size check before the read and a capped read, so a huge or growing file
/// cannot exhaust memory.
pub fn read_text_capped(path: &Path, limit: u64) -> io::Result<String> {
    let bytes = read_bytes_capped(path, limit)?;
    String::from_utf8(bytes).map_err(|error| io::Error::new(io::ErrorKind::InvalidData, error))
}

/// [`read_text`]'s bytes with a size check before the read and a capped read.
pub fn read_bytes_capped(path: &Path, limit: u64) -> io::Result<Vec<u8>> {
    let metadata = fs::metadata(path)?;
    if metadata.len() > limit {
        return Err(too_large(path, limit));
    }
    let mut bytes = Vec::new();
    File::open(path)?.take(limit + 1).read_to_end(&mut bytes)?;
    if bytes.len() as u64 > limit {
        return Err(too_large(path, limit));
    }
    Ok(bytes)
}

fn too_large(path: &Path, limit: u64) -> io::Error {
    io::Error::new(
        io::ErrorKind::InvalidData,
        format!(
            "{} is larger than the {limit}-byte text limit",
            path.display()
        ),
    )
}

/// Create `path` as a directory and refuse a symbolic link or reparse point at the final name.
/// `create_dir_all` alone would follow a linked `--out` and write the outputs elsewhere.
pub fn ensure_dir(path: &Path) -> io::Result<()> {
    fs::create_dir_all(path)?;
    let metadata = fs::symlink_metadata(path)?;
    if metadata.file_type().is_symlink() || is_reparse_point(&metadata) {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            format!("{} is a link, not a directory", path.display()),
        ));
    }
    if !metadata.is_dir() {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            format!("{} is not a directory", path.display()),
        ));
    }
    Ok(())
}

/// Windows reserved device names (`CON`, `NUL`, `COM1`–`COM9`, `LPT1`–`LPT9`, …), with or without
/// an extension. Windows resolves these in every directory, so an archive member or a mod file
/// with such a name must be refused on every platform.
pub fn is_reserved_name(name: &str) -> bool {
    let stem = name.split('.').next().unwrap_or(name);
    let stem = stem.trim_end_matches([' ', '.']);
    let upper = stem.to_ascii_uppercase();
    matches!(
        upper.as_str(),
        "CON" | "PRN" | "AUX" | "NUL" | "CLOCK$" | "CONIN$" | "CONOUT$"
    ) || (upper.len() == 4
        && (upper.starts_with("COM") || upper.starts_with("LPT"))
        && upper.as_bytes()[3].is_ascii_digit()
        && upper.as_bytes()[3] != b'0')
}

#[cfg(windows)]
fn is_reparse_point(metadata: &fs::Metadata) -> bool {
    use std::os::windows::fs::MetadataExt;
    metadata.file_attributes() & 0x400 != 0
}

#[cfg(not(windows))]
fn is_reparse_point(_metadata: &fs::Metadata) -> bool {
    false
}

/// `Path.write_text(text, encoding='utf-8')`: on Windows Python's default newline handling turns
/// every `\n` into `\r\n`; on Linux it writes the bytes as given.
pub fn write_text(path: &Path, text: &str) -> io::Result<()> {
    #[cfg(windows)]
    let text = text.replace('\n', "\r\n");
    fs::write(path, text.as_bytes())
}

/// `shutil.rmtree(path, ignore_errors=True)`: removes a folder tree without following links, and
/// reports no error (a missing path included).
pub fn remove_tree(path: &Path) {
    let Ok(metadata) = fs::symlink_metadata(path) else {
        return;
    };
    if metadata.file_type().is_symlink() || is_junction_link(path, &metadata) {
        let _ = remove_link_path(path);
        return;
    }
    if metadata.is_dir() {
        if let Ok(entries) = fs::read_dir(path) {
            for entry in entries.flatten() {
                remove_tree(&entry.path());
            }
        }
        let _ = fs::remove_dir(path);
    } else {
        let _ = fs::remove_file(path);
    }
}

/// A link or any plain file: removed without following it.
pub fn remove_file_or_link(path: &Path) -> io::Result<()> {
    let metadata = fs::symlink_metadata(path)?;
    if metadata.file_type().is_symlink() || is_junction_link(path, &metadata) {
        return remove_link_path(path);
    }
    if metadata.is_dir() {
        fs::remove_dir(path)
    } else {
        fs::remove_file(path)
    }
}

/// A Windows junction is a directory reparse point, not a `std` symlink: `remove_tree` must not
/// descend into it, or it would delete the target's files.
fn is_junction_link(path: &Path, metadata: &fs::Metadata) -> bool {
    #[cfg(windows)]
    {
        use std::os::windows::fs::MetadataExt;
        const FILE_ATTRIBUTE_REPARSE_POINT: u32 = 0x400;
        metadata.file_attributes() & FILE_ATTRIBUTE_REPARSE_POINT != 0 && crate::link::is_link(path)
    }
    #[cfg(not(windows))]
    {
        let _ = (path, metadata);
        false
    }
}

#[cfg(windows)]
fn remove_link_path(path: &Path) -> io::Result<()> {
    if fs::symlink_metadata(path)?.is_dir() {
        fs::remove_dir(path)
    } else {
        fs::remove_file(path)
    }
}

#[cfg(not(windows))]
fn remove_link_path(path: &Path) -> io::Result<()> {
    fs::remove_file(path)
}

/// `shutil.copytree(source, dest)`: a new folder holding a recursive copy, following links, with
/// the source's permission bits. Fails when `dest` already exists, as copytree does.
pub fn copy_tree(source: &Path, dest: &Path) -> io::Result<()> {
    fs::create_dir(dest)?;
    copy_contents(source, dest)?;
    copy_mode(source, dest)
}

fn copy_contents(source: &Path, dest: &Path) -> io::Result<()> {
    for entry in fs::read_dir(source)? {
        let entry = entry?;
        let path = entry.path();
        let metadata = fs::metadata(&path)?; // follows links, like shutil.copytree
        let target = dest.join(entry.file_name());
        if metadata.is_dir() {
            fs::create_dir(&target)?;
            copy_contents(&path, &target)?;
            copy_mode(&path, &target)?;
        } else if metadata.is_file() {
            fs::copy(&path, &target)?;
            copy_mode(&path, &target)?;
        }
    }
    Ok(())
}

#[cfg(unix)]
fn copy_mode(source: &Path, dest: &Path) -> io::Result<()> {
    use std::os::unix::fs::PermissionsExt;
    let mode = fs::metadata(source)?.permissions().mode();
    fs::set_permissions(dest, fs::Permissions::from_mode(mode))
}

#[cfg(not(unix))]
fn copy_mode(_source: &Path, _dest: &Path) -> io::Result<()> {
    Ok(())
}

/// Whether a folder holds at least one file at any depth (`any(p.is_file() for p in rglob('*'))`).
/// Links are followed, as `Path.is_file` does.
pub fn has_file_recursive(folder: &Path) -> bool {
    let Ok(entries) = fs::read_dir(folder) else {
        return false;
    };
    for entry in entries.flatten() {
        let path = entry.path();
        if path.is_file() {
            return true;
        }
        if path.is_dir() && has_file_recursive(&path) {
            return true;
        }
    }
    false
}

/// The path as text for a printed message (a lossy conversion, as Python's `str(Path)` never
/// fails on Unix; non-UTF-8 paths are rare and reported honestly).
pub fn show(path: &Path) -> String {
    path.to_string_lossy().into_owned()
}

#[cfg(test)]
#[allow(clippy::unwrap_used)]
mod tests {
    use super::*;

    #[test]
    fn copy_tree_keeps_mode_and_contents() {
        let dir = tempfile::tempdir().unwrap();
        let source = dir.path().join("source");
        fs::create_dir_all(source.join("inner")).unwrap();
        fs::write(source.join("a.txt"), b"a").unwrap();
        fs::write(source.join("inner/b.txt"), b"b").unwrap();
        let dest = dir.path().join("dest");
        copy_tree(&source, &dest).unwrap();
        assert_eq!(fs::read(dest.join("a.txt")).unwrap(), b"a");
        assert_eq!(fs::read(dest.join("inner/b.txt")).unwrap(), b"b");
        assert!(
            copy_tree(&source, &dest).is_err(),
            "copytree refuses an existing target"
        );
    }

    #[test]
    fn remove_tree_ignores_missing_paths() {
        let dir = tempfile::tempdir().unwrap();
        remove_tree(&dir.path().join("missing"));
        let tree = dir.path().join("tree");
        fs::create_dir_all(tree.join("inner")).unwrap();
        fs::write(tree.join("inner/a"), b"a").unwrap();
        remove_tree(&tree);
        assert!(!tree.exists());
    }

    #[test]
    fn has_file_recursive_walks() {
        let dir = tempfile::tempdir().unwrap();
        let root = dir.path().join("savedata");
        fs::create_dir_all(root.join("a/b")).unwrap();
        assert!(!has_file_recursive(&root));
        fs::write(root.join("a/b/c"), b"c").unwrap();
        assert!(has_file_recursive(&root));
    }

    #[test]
    fn reserved_windows_names_are_detected_with_or_without_an_extension() {
        for name in [
            "CON", "con", "Con.txt", "nul.dat", "NUL", "PRN", "AUX", "COM1", "com9.txt", "LPT1",
            "lpt9.log", "CON.", "CON ", "CLOCK$", "CONIN$", "CONOUT$",
        ] {
            assert!(is_reserved_name(name), "{name} should be reserved");
        }
        for name in [
            "console.txt",
            "con_1",
            "com0",
            "com10",
            "lpt0",
            "lpt10",
            "Data",
            "eboot.bin",
        ] {
            assert!(!is_reserved_name(name), "{name} should not be reserved");
        }
    }

    #[test]
    fn read_text_capped_refuses_a_file_over_the_limit() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("text");
        fs::write(&path, b"12345").unwrap();
        assert_eq!(read_text_capped(&path, 5).unwrap(), "12345");
        let error = read_text_capped(&path, 4).unwrap_err();
        assert!(error.to_string().contains("text limit"), "{error}");
    }

    #[cfg(unix)]
    #[test]
    fn ensure_dir_refuses_a_linked_output_directory() {
        use std::os::unix::fs::symlink;

        let dir = tempfile::tempdir().unwrap();
        let real = dir.path().join("real");
        fs::create_dir(&real).unwrap();
        let link = dir.path().join("linked");
        symlink(&real, &link).unwrap();
        let error = ensure_dir(&link).unwrap_err();
        assert!(error.to_string().contains("link"), "{error}");
    }
}
