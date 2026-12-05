//! Where "Install from PKG…" extracts: the historical `~/Games/PS4`, or the folder the player
//! picks in Initial setup / Game > Folders. Validation happens before a PKG is read.

use std::fs;
use std::path::{Path, PathBuf};

use crate::core::i18n::tr_fmt;

/// The historical default: `~/Games/PS4` (`%USERPROFILE%\Games\PS4` on Windows and under
/// Proton/Wine, so the folder is inside the prefix rather than on the host's `Z:` drive).
pub fn default_dir() -> PathBuf {
    default_from(&|key| std::env::var(key).ok())
}

/// [`default_dir`] over an injected environment, so a call with a state's `Paths` is testable.
pub fn default_from(env: &dyn Fn(&str) -> Option<String>) -> PathBuf {
    // On Windows the user profile is the stable, writable home inside the Wine/Proton prefix.
    // `HOME` is often the host's Linux home there and resolves through `Z:`, which is not where
    // a player expects a game library. On POSIX keep HOME first.
    let home = if cfg!(windows) {
        env("USERPROFILE")
            .filter(|home| !home.is_empty())
            .or_else(|| env("HOME").filter(|home| !home.is_empty()))
    } else {
        env("HOME")
            .filter(|home| !home.is_empty())
            .or_else(|| env("USERPROFILE").filter(|home| !home.is_empty()))
    };
    home.map(PathBuf::from)
        .unwrap_or_default()
        .join("Games")
        .join("PS4")
}

/// A path typed or returned by the Browse dialog. Under Wine a Linux path starts with `/`;
/// `Path` on Windows treats that as relative, so map it to the `Z:` drive Wine exposes. A
/// `Z:\...` path, a Windows drive path and a POSIX path are all returned unchanged off Windows.
pub fn accept_path(path: &Path) -> PathBuf {
    let text = path.to_string_lossy();
    let text = text.trim().trim_matches('"');
    #[cfg(windows)]
    {
        if text.starts_with('/') && !text.starts_with("//") {
            return PathBuf::from(format!("Z:{}", text.replace('/', "\\")));
        }
    }
    PathBuf::from(text)
}

/// The setting's folder; an empty setting is the historical default, so existing installs keep
/// extracting where they did before.
pub fn from_setting(value: &str) -> PathBuf {
    resolve(value, &default_dir())
}

/// Resolve a typed value against the shown default: whitespace/quotes, `Z:\` Linux paths and an
/// empty value all mean what the Install folder row shows.
pub fn resolve(value: &str, default: &Path) -> PathBuf {
    let value = value.trim().trim_matches('"');
    if value.is_empty() {
        default.to_path_buf()
    } else {
        accept_path(Path::new(value))
    }
}

/// On Windows `C:foo` and `\foo` are not absolute, but resolving them against the current
/// directory is ambiguous (drive-relative / current-drive-relative). Refuse them instead.
pub fn is_drive_relative_or_root_relative(path: &Path) -> bool {
    #[cfg(windows)]
    {
        use std::path::Component;
        !path.is_absolute()
            && matches!(
                path.components().next(),
                Some(Component::Prefix(_)) | Some(Component::RootDir)
            )
    }
    #[cfg(not(windows))]
    {
        let _ = path;
        false
    }
}

/// Why a folder cannot receive a PKG install.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum InstallDirError {
    Create {
        path: PathBuf,
        error: String,
    },
    ReadOnly {
        path: PathBuf,
    },
    InsideLauncher {
        path: PathBuf,
    },
    System {
        path: PathBuf,
    },
    NotAbsolute {
        path: PathBuf,
    },
    FreeSpace {
        path: PathBuf,
        needed: u64,
        available: u64,
    },
    FreeSpaceUnknown {
        path: PathBuf,
        error: String,
    },
}

impl InstallDirError {
    /// A sentence for the launcher, translated where a translation exists.
    pub fn message(&self, lang: &str) -> String {
        match self {
            Self::Create { path, error } => tr_fmt(
                lang,
                "The install folder {} could not be created: {}",
                &[&path.display().to_string(), error],
            ),
            Self::ReadOnly { path } => tr_fmt(
                lang,
                "The install folder {} is not writable.",
                &[&path.display().to_string()],
            ),
            Self::InsideLauncher { path } => tr_fmt(
                lang,
                "The install folder {} is inside the launcher's own folder. Choose another folder.",
                &[&path.display().to_string()],
            ),
            Self::System { path } => tr_fmt(
                lang,
                "The install folder {} is a system folder. Choose another folder.",
                &[&path.display().to_string()],
            ),
            Self::NotAbsolute { path } => tr_fmt(
                lang,
                "The install folder {} must be an absolute path.",
                &[&path.display().to_string()],
            ),
            Self::FreeSpace {
                path,
                needed,
                available,
            } => tr_fmt(
                lang,
                "Not enough free space in {}: the PKG files need {}, but only {} is available.",
                &[
                    &path.display().to_string(),
                    &human_size(*needed),
                    &human_size(*available),
                ],
            ),
            Self::FreeSpaceUnknown { path, error } => tr_fmt(
                lang,
                "Could not check free space in {}: {}",
                &[&path.display().to_string(), error],
            ),
        }
    }
}

/// A human-readable byte count for the error text.
pub fn human_size(bytes: u64) -> String {
    const K: u64 = 1024;
    const M: u64 = K * 1024;
    const G: u64 = M * 1024;
    if bytes >= G {
        format!("{:.1} GiB", bytes as f64 / G as f64)
    } else if bytes >= M {
        format!("{:.1} MiB", bytes as f64 / M as f64)
    } else if bytes >= K {
        format!("{:.1} KiB", bytes as f64 / K as f64)
    } else {
        format!("{bytes} B")
    }
}

/// Checks the folder before the PKGs are opened: it can be made, it is writable, it is not the
/// launcher's own folder or a system folder, and `needed` bytes fit. Returns the canonical root
/// the worker must use as-is, so a later re-resolution cannot move the install.
pub fn validate(dir: &Path, needed: u64, port_dir: &Path) -> Result<PathBuf, InstallDirError> {
    let accepted = accept_path(dir);
    if is_drive_relative_or_root_relative(&accepted) {
        return Err(InstallDirError::NotAbsolute { path: accepted });
    }
    let candidate = normalize(&accepted);
    check_location(&candidate, port_dir, &system_dirs(), cfg!(windows))?;
    // PH-2 class: the folder is created before its final canonical check, as the PKG extractor
    // does; a same-user swap in this window is outside the normal threat model.
    fs::create_dir_all(&candidate).map_err(|error| InstallDirError::Create {
        path: candidate.clone(),
        error: error.to_string(),
    })?;
    let candidate = fs::canonicalize(&candidate).map_err(|error| InstallDirError::Create {
        path: candidate.clone(),
        error: error.to_string(),
    })?;
    check_location(&candidate, port_dir, &system_dirs(), cfg!(windows))?;
    check_writable(&candidate)?;
    let available =
        fs2::available_space(&candidate).map_err(|error| InstallDirError::FreeSpaceUnknown {
            path: candidate.clone(),
            error: error.to_string(),
        })?;
    check_space(needed, available, &candidate)?;
    Ok(candidate)
}

/// The free-space rule, separate so a test can exercise it without filling a disk.
pub fn check_space(needed: u64, available: u64, dir: &Path) -> Result<(), InstallDirError> {
    if needed > available {
        Err(InstallDirError::FreeSpace {
            path: dir.to_path_buf(),
            needed,
            available,
        })
    } else {
        Ok(())
    }
}

/// Refuses the launcher's own folder and a system folder (Program Files / C:\Windows on Windows,
/// `/usr` elsewhere). `system` and the case rule are parameters so tests can be deterministic.
pub fn check_location(
    candidate: &Path,
    port_dir: &Path,
    system: &[PathBuf],
    case_insensitive: bool,
) -> Result<(), InstallDirError> {
    if is_within(candidate, port_dir, case_insensitive) {
        return Err(InstallDirError::InsideLauncher {
            path: candidate.to_path_buf(),
        });
    }
    // Any filesystem root (`/`, `C:\`, `D:\`, a verbatim drive root) is refused as itself.
    // Its children are ordinary folders.
    if is_filesystem_root(candidate, case_insensitive) {
        return Err(InstallDirError::System {
            path: candidate.to_path_buf(),
        });
    }
    for root in system {
        // A filesystem root (`/`, `C:\`) is refused itself, not every path below it.
        let blocked = if is_filesystem_root(root, case_insensitive) {
            root_key(candidate, case_insensitive) == root_key(root, case_insensitive)
        } else {
            is_within(candidate, root, case_insensitive)
        };
        if blocked {
            return Err(InstallDirError::System {
                path: candidate.to_path_buf(),
            });
        }
    }
    Ok(())
}

fn is_filesystem_root(root: &Path, case_insensitive: bool) -> bool {
    let key = root_key(root, case_insensitive);
    key.is_empty()
        || (key.len() == 2 && key.as_bytes()[0].is_ascii_alphabetic() && key.as_bytes()[1] == b':')
}

/// A path key for the root test that never touches the filesystem. `C:` is a drive-relative
/// path to `Path`, but in a denylist it means the root of drive C; comparing it through
/// `normalize` would resolve it against the current directory and make every child look like a
/// system folder.
fn root_key(path: &Path, case_insensitive: bool) -> String {
    let text = path.to_string_lossy().replace('\\', "/");
    let text = text.strip_prefix("//?/").unwrap_or(&text);
    let text = text.trim_end_matches('/');
    if case_insensitive {
        text.to_lowercase()
    } else {
        text.to_string()
    }
}

fn is_within(candidate: &Path, root: &Path, case_insensitive: bool) -> bool {
    let candidate = path_key(candidate, case_insensitive);
    let root = path_key(root, case_insensitive);
    candidate == root || candidate.starts_with(&(root + "/"))
}

fn path_key(path: &Path, case_insensitive: bool) -> String {
    let text = normalize(path).to_string_lossy().replace('\\', "/");
    let text = text.trim_end_matches('/').to_string();
    if case_insensitive {
        text.to_lowercase()
    } else {
        text
    }
}

/// An absolute path, with the existing part canonicalised (so `..` and symlinks cannot sneak a
/// folder past the checks). A missing tail is kept as written.
fn normalize(path: &Path) -> PathBuf {
    if let Ok(canonical) = fs::canonicalize(path) {
        return canonical;
    }
    let absolute = if path.is_absolute() {
        path.to_path_buf()
    } else {
        std::env::current_dir().unwrap_or_default().join(path)
    };
    match (absolute.parent(), absolute.file_name()) {
        (Some(parent), Some(name)) if parent != absolute => normalize(parent).join(name),
        _ => absolute,
    }
}

fn check_writable(dir: &Path) -> Result<(), InstallDirError> {
    tempfile::Builder::new()
        .prefix(".robot-vs-exmbo-install-check")
        .tempfile_in(dir)
        .map(|_| ())
        .map_err(|_| InstallDirError::ReadOnly {
            path: dir.to_path_buf(),
        })
}

#[cfg(windows)]
fn system_dirs() -> Vec<PathBuf> {
    [
        "ProgramFiles",
        "ProgramFiles(x86)",
        "ProgramW6432",
        "SystemRoot",
        "windir",
        "ProgramData",
        "SystemDrive",
    ]
    .iter()
    .filter_map(|key| std::env::var_os(key))
    .filter(|value| !value.is_empty())
    .map(|value| drive_root(&value))
    .collect()
}

/// `%SystemDrive%` is normally `C:`. A denylist entry for a drive must be the root `C:\`, not
/// the drive-relative `C:` that `Path` would resolve against the current directory.
#[cfg(any(windows, test))]
fn drive_root(value: &std::ffi::OsStr) -> PathBuf {
    let text = value.to_string_lossy();
    let text = text.trim().trim_end_matches(|ch| ch == '\\' || ch == '/');
    let bytes = text.as_bytes();
    if bytes.len() == 2 && bytes[0].is_ascii_alphabetic() && bytes[1] == b':' {
        PathBuf::from(format!("{text}\\"))
    } else {
        PathBuf::from(value)
    }
}

#[cfg(not(windows))]
fn system_dirs() -> Vec<PathBuf> {
    vec![
        PathBuf::from("/"),
        PathBuf::from("/etc"),
        PathBuf::from("/var"),
        PathBuf::from("/usr"),
    ]
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::path::Path;

    #[test]
    fn an_empty_setting_is_the_old_default() {
        assert_eq!(from_setting(""), default_dir());
        assert_eq!(from_setting("   "), default_dir());
        assert_eq!(from_setting("/games/PS4"), PathBuf::from("/games/PS4"));
    }

    #[test]
    fn a_quoted_or_empty_value_resolves_to_the_shown_default() {
        let default = PathBuf::from("/games/PS4");
        assert_eq!(resolve("", &default), default);
        assert_eq!(resolve("   ", &default), default);
        assert_eq!(
            resolve("\"/games/Custom\"", &default),
            PathBuf::from("/games/Custom")
        );
        assert_eq!(
            resolve(" /games/Custom ", &default),
            PathBuf::from("/games/Custom")
        );
    }

    #[cfg(windows)]
    #[test]
    fn a_linux_path_typed_under_wine_becomes_the_z_drive() {
        assert_eq!(
            accept_path(Path::new("/opt/deck/Games/PS4")),
            PathBuf::from(r"Z:\opt\deck\Games\PS4")
        );
        assert_eq!(
            accept_path(Path::new(r"Z:\opt\deck\Games")),
            PathBuf::from(r"Z:\opt\deck\Games")
        );
    }

    #[cfg(windows)]
    #[test]
    fn the_windows_default_is_the_user_profile_inside_the_prefix() {
        assert_eq!(
            default_from(&|key| match key {
                "USERPROFILE" => Some(r"C:\users\deck".to_string()),
                "HOME" => Some("/opt/deck".to_string()),
                _ => None,
            }),
            PathBuf::from(r"C:\users\deck\Games\PS4")
        );
    }

    #[test]
    fn a_missing_folder_is_created_and_a_custom_one_is_used() {
        let dir = tempfile::tempdir().unwrap();
        let custom = dir.path().join("Jogos Ação").join("SD Card");
        let port = dir.path().join("port");
        fs::create_dir(&port).unwrap();
        validate(&custom, 0, &port).unwrap();
        assert!(custom.is_dir());
    }

    #[test]
    fn spaces_and_non_ascii_are_accepted() {
        let dir = tempfile::tempdir().unwrap();
        let port = dir.path().join("port");
        fs::create_dir(&port).unwrap();
        let custom = dir.path().join("Cartão SD").join("Robot vs exMBO games");
        validate(&custom, 1024, &port).unwrap();
        assert!(custom.is_dir());
    }

    #[test]
    fn the_launcher_folder_and_system_folders_are_refused() {
        let dir = tempfile::tempdir().unwrap();
        let port = dir.path().join("port");
        let system = dir.path().join("usr");
        fs::create_dir_all(&port).unwrap();
        fs::create_dir_all(&system).unwrap();
        let inside_port = port.join("games");
        let inside_system = system.join("games");
        assert!(matches!(
            check_location(&inside_port, &port, &[system.clone()], false),
            Err(InstallDirError::InsideLauncher { .. })
        ));
        assert!(matches!(
            check_location(&inside_system, &port, &[system.clone()], false),
            Err(InstallDirError::System { .. })
        ));
        assert!(check_location(dir.path(), &port, &[system], false).is_ok());
        // The launcher folder itself is refused too.
        assert!(matches!(
            check_location(&port, &port, &[], false),
            Err(InstallDirError::InsideLauncher { .. })
        ));
    }

    #[cfg(unix)]
    #[test]
    fn the_filesystem_root_is_refused_but_its_children_are_not() {
        let port = PathBuf::from("/nonexistent/port");
        assert!(matches!(
            check_location(Path::new("/"), &port, &[PathBuf::from("/")], false),
            Err(InstallDirError::System { .. })
        ));
        assert!(check_location(
            Path::new("/opt/player/Games/PS4"),
            &port,
            &[PathBuf::from("/")],
            false
        )
        .is_ok());
        assert!(matches!(
            check_location(
                Path::new("/etc/games"),
                &port,
                &[PathBuf::from("/etc")],
                false
            ),
            Err(InstallDirError::System { .. })
        ));
    }

    #[test]
    fn windows_drive_roots_are_refused_but_children_are_not() {
        let port = PathBuf::from(r"C:\Port");
        let system = [PathBuf::from(r"C:\")];
        assert!(matches!(
            check_location(Path::new(r"C:\"), &port, &system, true),
            Err(InstallDirError::System { .. })
        ));
        // Any drive root, even one not on the denylist.
        assert!(matches!(
            check_location(Path::new(r"D:\"), &port, &[], true),
            Err(InstallDirError::System { .. })
        ));
        assert!(check_location(Path::new(r"C:\Games"), &port, &system, true).is_ok());
        assert!(is_filesystem_root(Path::new(r"C:\"), true));
        assert!(is_filesystem_root(Path::new("C:"), true));
        assert!(!is_filesystem_root(Path::new(r"C:\Games"), true));
    }

    #[test]
    fn the_system_drive_is_a_drive_root_not_a_relative_path() {
        assert_eq!(
            drive_root(std::ffi::OsStr::new("C:")),
            PathBuf::from(r"C:\")
        );
        assert_eq!(
            drive_root(std::ffi::OsStr::new(r"C:\")),
            PathBuf::from(r"C:\")
        );
        assert_eq!(
            drive_root(std::ffi::OsStr::new(r"C:\Windows")),
            PathBuf::from(r"C:\Windows")
        );
        // The root key never resolves `C:` against the current directory.
        assert_eq!(root_key(Path::new(r"C:\"), true), "c:");
        assert_eq!(root_key(Path::new(r"C:\Games"), true), "c:/games");
        let child = std::env::current_dir().unwrap().join("games");
        assert_ne!(root_key(&child, true), root_key(Path::new("C:"), true));
    }

    #[cfg(windows)]
    #[test]
    fn ambiguous_windows_paths_are_refused() {
        let dir = tempfile::tempdir().unwrap();
        let port = dir.path().join("port");
        fs::create_dir(&port).unwrap();
        for bad in [r"C:games", r"\games"] {
            let result = validate(Path::new(bad), 0, &port);
            assert!(
                matches!(result, Err(InstallDirError::NotAbsolute { .. })),
                "{bad}: {result:?}"
            );
        }
        assert!(!is_drive_relative_or_root_relative(Path::new(r"C:\games")));
    }

    #[test]
    fn windows_paths_compare_without_case() {
        let port = PathBuf::from(r"C:\Port");
        assert!(matches!(
            check_location(Path::new(r"c:\port\games"), &port, &[], true),
            Err(InstallDirError::InsideLauncher { .. })
        ));
    }

    #[test]
    fn the_free_space_rule_reports_both_sizes() {
        let dir = Path::new("/games");
        assert!(check_space(100, 99, dir).is_err());
        assert!(check_space(100, 100, dir).is_ok());
        let error = check_space(2 * 1024 * 1024 * 1024, 1, dir)
            .unwrap_err()
            .message("en");
        assert!(error.contains("2.0 GiB"), "{error}");
    }

    #[cfg(unix)]
    #[test]
    fn a_read_only_folder_is_refused() {
        use std::os::unix::fs::PermissionsExt;
        let dir = tempfile::tempdir().unwrap();
        let port = dir.path().join("port");
        fs::create_dir(&port).unwrap();
        let read_only = dir.path().join("read-only");
        fs::create_dir(&read_only).unwrap();
        fs::set_permissions(&read_only, fs::Permissions::from_mode(0o555)).unwrap();
        let result = validate(&read_only, 0, &port);
        fs::set_permissions(&read_only, fs::Permissions::from_mode(0o755)).unwrap();
        assert!(
            matches!(result, Err(InstallDirError::ReadOnly { .. })),
            "{result:?}"
        );
    }
}
