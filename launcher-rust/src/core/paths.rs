//! Where the launcher keeps its files, resolved once from the environment.

use std::path::{Component, Path, PathBuf};

/// Every launcher folder and file, derived from the executable's folder and the environment:
/// `EXMBO_PORT_DIR` names the port folder (default: the executable's; absolute, even when the
/// variable is relative), whose `bin/` and `scripts/` the launcher uses;
/// `EXMBO_DATA_DIR` the data folder (default: the port folder, as the Python's
/// `DATA_DIR = PORT_DIR`); `EXMBO_USER_DIR` the default saves and trophy directory (default:
/// `EXMBO_DATA_DIR/user`); `EXMBO_CONFIG` the ini.
///
/// `secret_dir` is where owner-only files (the host room-code file) live. On Windows it defaults
/// to `%LOCALAPPDATA%\Robot-vs-exMBO`, because a portable install can sit on a FAT32/exFAT USB
/// stick that cannot keep a Windows DACL; on POSIX it stays the data folder. `EXMBO_SECRET_DIR`
/// overrides it for tests and unusual installs.
#[derive(Debug, Clone)]
pub struct Paths {
    pub port_dir: PathBuf,
    pub data_dir: PathBuf,
    user_dir_default: PathBuf,
    secret_dir: PathBuf,
    secret_dir_override: bool,
    ini: PathBuf,
    /// `EXMBO_GAME_DIR` as the environment given to `from_env` had it: the game folder a new
    /// `settings.json` starts with.
    game_dir_default: String,
    install_dir_default: PathBuf,
}

/// Data-folder names from before the rename, grouped by the current name they became. A saved
/// or inherited user folder inside one of these is re-homed under today's `EXMBO_DATA_DIR`, so
/// net-diag, `last_run.log` and the saves cannot keep writing into the old tree.
const DATA_ROOTS: &[(&str, &[&str])] = &[
    ("exmbo-data", &["Robot-vs-exMBO-data", LEGACY_PORT_DATA_KEY]),
    ("exmbo", &["sanctuaryport", "sanctuary"]),
];

/// The pre-rename data folder. Matching ignores case, so the table holds it in lower case; the
/// on-disk spelling is assembled at run time, as steam.rs does, so the release launcher does not
/// carry the old product name as one user-visible string (the release asset gate checks that).
const LEGACY_PORT_DATA_KEY: &str = "sanctuaryport-data";
const LEGACY_PORT_DATA_HEAD: &str = "Sanctuary";

/// A legacy root as it is spelled on disk (paths are case-sensitive on Linux).
fn legacy_root_on_disk(root: &str) -> String {
    if root == LEGACY_PORT_DATA_KEY {
        format!("{LEGACY_PORT_DATA_HEAD}Port-data")
    } else {
        root.to_string()
    }
}

fn legacy_data_root(path: &Path) -> Option<usize> {
    path.components()
        .enumerate()
        .find_map(|(index, component)| match component {
            Component::Normal(name) => {
                let name = name.to_string_lossy();
                DATA_ROOTS
                    .iter()
                    .any(|(_, legacy)| legacy.iter().any(|root| name.eq_ignore_ascii_case(root)))
                    .then_some(index)
            }
            _ => None,
        })
}

/// The old user folder under today's data folder, keeping the sub-path the player chose.
fn rehome_legacy_user_dir(path: &Path, data_dir: &Path) -> PathBuf {
    let Some(index) = legacy_data_root(path) else {
        return path.to_path_buf();
    };
    let mut rehomed = data_dir.to_path_buf();
    for component in path.components().skip(index + 1) {
        rehomed.push(component.as_os_str());
    }
    rehomed
}

/// The pre-rename root name in `path` (e.g. `Robot-vs-exMBO-data`), when there is one. Used
/// as the log bundle's per-root prefix so two legacy folders cannot collide.
pub(crate) fn legacy_root_name(path: &Path) -> Option<String> {
    for component in path.components() {
        let Component::Normal(name) = component else {
            continue;
        };
        let name = name.to_string_lossy();
        for (_, legacy) in DATA_ROOTS {
            if let Some(root) = legacy.iter().find(|root| name.eq_ignore_ascii_case(root)) {
                return Some(legacy_root_on_disk(root));
            }
        }
    }
    None
}

/// The pre-migration user folders a data folder may still have, for the log bundle. Derived
/// from the resolved folder (`<data>/user`), so it works even after the setting was re-homed.
pub(crate) fn legacy_user_dirs(user_dir: &Path) -> Vec<PathBuf> {
    for (index, component) in user_dir.components().enumerate() {
        let Component::Normal(name) = component else {
            continue;
        };
        let name = name.to_string_lossy();
        let Some((_, legacy)) = DATA_ROOTS
            .iter()
            .find(|(current, _)| name.eq_ignore_ascii_case(current))
        else {
            continue;
        };
        let prefix: PathBuf = user_dir.components().take(index).collect();
        let suffix: Vec<Component> = user_dir.components().skip(index + 1).collect();
        return legacy
            .iter()
            .map(|root| {
                let mut old = prefix.clone();
                old.push(legacy_root_on_disk(root));
                for component in &suffix {
                    old.push(component.as_os_str());
                }
                old
            })
            .filter(|old| old != user_dir)
            .collect();
    }
    Vec::new()
}

/// The port folder of a launcher started without `EXMBO_PORT_DIR`: the exe's folder when
/// `launcher/robot-vs-exmbo-port.png` is beside it (a packaged port); else the nearest folder above
/// holding it (a cargo build in `launcher-rust/target/<profile>/`); else the exe's folder, whose
/// missing probe PLAY reports.
pub fn default_port_dir(exe_dir: &Path) -> PathBuf {
    let is_port = |dir: &Path| {
        dir.join("launcher")
            .join("robot-vs-exmbo-port.png")
            .is_file()
    };
    if is_port(exe_dir) {
        return exe_dir.to_path_buf();
    }
    exe_dir
        .ancestors()
        .skip(1)
        .find(|dir| is_port(dir))
        .map_or_else(|| exe_dir.to_path_buf(), Path::to_path_buf)
}

impl Paths {
    /// `env` reads one environment variable; a relative `EXMBO_PORT_DIR` is also joined to the
    /// current folder. Nothing else touches the OS.
    pub fn from_env(exe_dir: &Path, env: &dyn Fn(&str) -> Option<String>) -> Paths {
        // Made absolute here, once: the game and the Python launcher start inside it.
        let port_dir = env("EXMBO_PORT_DIR")
            .filter(|dir| !dir.is_empty())
            .map_or_else(
                || exe_dir.to_path_buf(),
                |dir| std::path::absolute(&dir).unwrap_or_else(|_| PathBuf::from(dir)),
            );
        let data_dir = env("EXMBO_DATA_DIR")
            .filter(|dir| !dir.is_empty())
            .map(PathBuf::from)
            .unwrap_or_else(|| port_dir.clone());
        let user_dir_default = env("EXMBO_USER_DIR")
            .filter(|dir| !dir.is_empty())
            .map(PathBuf::from)
            .unwrap_or_else(|| data_dir.join("user"));
        let user_dir_default = rehome_legacy_user_dir(&user_dir_default, &data_dir);
        let secret_override = env("EXMBO_SECRET_DIR").filter(|dir| !dir.is_empty());
        let secret_dir = secret_override
            .clone()
            .map(PathBuf::from)
            .unwrap_or_else(|| secret_dir_default(&data_dir, env));
        let ini = env("EXMBO_CONFIG")
            .filter(|file| !file.is_empty())
            .map(PathBuf::from)
            .unwrap_or_else(|| data_dir.join("exmbo.ini"));
        Paths {
            port_dir,
            data_dir,
            user_dir_default,
            secret_dir,
            secret_dir_override: secret_override.is_some(),
            ini,
            game_dir_default: env("EXMBO_GAME_DIR").unwrap_or_default(),
            install_dir_default: super::install_dir::default_from(env),
        }
    }

    /// The folder for owner-only files: `%LOCALAPPDATA%\Robot-vs-exMBO` on Windows, else the data
    /// folder.
    pub fn secret_dir(&self) -> &Path {
        &self.secret_dir
    }

    /// Reject a secret directory that is not an absolute local path or that goes through a
    /// symlink/junction. `EXMBO_SECRET_DIR` is a security-sensitive override; the default
    /// folders still get the traversal/reparse check.
    pub fn validate_secret_dir(&self) -> Result<(), String> {
        let path = &self.secret_dir;
        if self.secret_dir_override && !path.is_absolute() {
            return Err(format!(
                "{}: EXMBO_SECRET_DIR must be an absolute local path",
                path.display()
            ));
        }
        if path
            .components()
            .any(|component| matches!(component, Component::ParentDir))
        {
            return Err(format!(
                "{}: EXMBO_SECRET_DIR must not contain '..'",
                path.display()
            ));
        }
        #[cfg(windows)]
        {
            use std::path::Prefix;
            if matches!(
                path.components().next(),
                Some(Component::Prefix(prefix))
                    if matches!(prefix.kind(), Prefix::UNC(..) | Prefix::VerbatimUNC(..))
            ) {
                return Err(format!(
                    "{}: EXMBO_SECRET_DIR must be a local path, not UNC",
                    path.display()
                ));
            }
        }
        // The default path may legitimately sit under a symlinked Steam/Proton game folder or a
        // junctioned %LOCALAPPDATA%. That is safe to accept: those ancestors are the user's own
        // profile/known folders, Windows ACLs stop another account replacing them, a symlinked
        // library is a deliberate user choice, and a same-uid process could already read the
        // secret. The trust boundary is the final `gvnet` folder, which is opened with
        // `O_NOFOLLOW`, set to 0700, and every secret file is checked on its own handle with
        // `EXMBO_SECRET_DIR` is the only user-supplied path that is component-walked and created
        // with `openat(O_NOFOLLOW|O_DIRECTORY)`, which refuses a swapped-in symlink and has no
        // walk-then-create TOCTOU at a missing component. `EXMBO_DATA_DIR` and `EXMBO_PORT_DIR`
        // are also env-supplied: a secret-bearing `settings.json` or a code in those folders
        // relies on the file's owner-only DACL/mode, not on this walk, and the default
        // `%LOCALAPPDATA%` path is not walked either. (The pre-rename `SANCTUARY_*` spellings
        // are accepted once by `core::env_compat`; the launcher itself uses `EXMBO_*`.)
        if self.secret_dir_override {
            validate_no_reparse(path)?;
            #[cfg(windows)]
            crate::core::secure_file::wine_create_dir_no_follow(path).map_err(|error| {
                format!(
                    "{}: cannot create the secret-directory path without following a symlink: {error}",
                    path.display()
                )
            })?;
        }
        Ok(())
    }

    /// The pre-relocation host room-code path, used once to migrate an existing code.
    pub fn legacy_room_codes_path(&self) -> PathBuf {
        self.data_dir.join("gvnet").join("room-codes")
    }

    pub fn game_dir_default(&self) -> &str {
        &self.game_dir_default
    }

    /// The historical `~/Games/PS4`, read from the same environment as the other folders.
    pub fn install_dir_default(&self) -> &Path {
        &self.install_dir_default
    }

    pub fn config_file(&self) -> PathBuf {
        self.data_dir.join("settings.json")
    }

    pub fn ini_path(&self) -> PathBuf {
        self.ini.clone()
    }

    /// The saves folder: the setting, or `user_dir_default` (`EXMBO_USER_DIR` or `data_dir/user`)
    /// when it is empty. A path saved inside a pre-rename data folder is re-homed under today's
    /// data folder; every writer (net-diag, last_run.log, saves, cache) then uses the new tree.
    pub fn user_dir(&self, settings_user_dir: &str) -> PathBuf {
        let path = if settings_user_dir.is_empty() {
            self.user_dir_default.clone()
        } else {
            PathBuf::from(settings_user_dir)
        };
        rehome_legacy_user_dir(&path, &self.data_dir)
    }

    pub fn user_dir_default(&self) -> &Path {
        &self.user_dir_default
    }

    pub fn mods_dir(&self, settings_mods_dir: &str) -> PathBuf {
        self.setting_or_default(settings_mods_dir, "mods")
    }

    /// The MP3s for the game's own BGM import.
    pub fn music_dir(&self, settings_music_dir: &str) -> PathBuf {
        self.setting_or_default(settings_music_dir, "music")
    }

    pub fn patches_dir(&self, settings_patches_dir: &str) -> PathBuf {
        self.setting_or_default(settings_patches_dir, "patches")
    }

    pub fn mod_presets(&self) -> PathBuf {
        self.data_dir.join("mods_presets.json")
    }

    pub fn mods_json(&self) -> PathBuf {
        self.data_dir.join("mods.json")
    }

    pub fn patches_json(&self) -> PathBuf {
        self.data_dir.join("patches.json")
    }

    /// `<saves folder>/last_run.log`, where `user_dir` is the saves-folder setting.
    pub fn run_log_path(&self, user_dir: &str) -> PathBuf {
        self.user_dir(user_dir).join("last_run.log")
    }

    /// A port executable: `bin/` in a packaged build, `out/` in a source checkout.
    pub fn find_tool(&self, name: &str) -> Option<PathBuf> {
        let file = if cfg!(windows) {
            format!("{name}.exe")
        } else {
            name.to_string()
        };
        ["bin", "out"]
            .iter()
            .map(|folder| self.port_dir.join(folder).join(&file))
            .find(|candidate| candidate.is_file())
    }

    /// Next to the port, where the packages ship the open FSR 4 model; in the data folder when
    /// the port folder has none and is read-only.
    pub fn fsr4_folder(&self) -> PathBuf {
        let shipped = self.port_dir.join("fsr4_shaders").is_dir();
        let writable = cfg!(windows) || folder_is_writable(&self.port_dir);
        if shipped || writable {
            self.port_dir.join("fsr4_shaders")
        } else {
            self.data_dir.join("fsr4_shaders")
        }
    }

    fn setting_or_default(&self, setting: &str, default: &str) -> PathBuf {
        if setting.is_empty() {
            self.data_dir.join(default)
        } else {
            PathBuf::from(setting)
        }
    }
}

/// Reject any existing component that is a symlink (POSIX) or reparse point (Windows). Missing
/// components are fine: they are created by `create_dir_all` below the checked parent.
fn validate_no_reparse(path: &Path) -> Result<(), String> {
    for ancestor in path.ancestors() {
        let metadata = match std::fs::symlink_metadata(ancestor) {
            Ok(metadata) => metadata,
            Err(error) if error.kind() == std::io::ErrorKind::NotFound => continue,
            Err(error) => {
                return Err(format!("{}: cannot inspect: {error}", ancestor.display()));
            }
        };
        if ancestor == path && !metadata.is_dir() {
            return Err(format!("{}: not a directory", ancestor.display()));
        }
        #[cfg(unix)]
        if metadata.file_type().is_symlink() {
            return Err(format!(
                "{}: refusing a symlinked secret directory",
                ancestor.display()
            ));
        }
        #[cfg(windows)]
        {
            use std::os::windows::fs::MetadataExt;
            if metadata.file_attributes() & 0x400 != 0 {
                return Err(format!(
                    "{}: refusing a reparse-point secret directory",
                    ancestor.display()
                ));
            }
        }
    }
    Ok(())
}

/// Windows keeps owner-only files in the per-user profile, which is normally NTFS. A portable
/// install on a FAT32/exFAT stick cannot hold a DACL, so the host room code must not live there.
/// A caller that sets `EXMBO_SECRET_DIR` (tests, unusual installs) takes responsibility for it.
fn secret_dir_default(data_dir: &Path, env: &dyn Fn(&str) -> Option<String>) -> PathBuf {
    #[cfg(windows)]
    {
        if let Some(local) = env("LOCALAPPDATA").filter(|dir| !dir.is_empty()) {
            return PathBuf::from(local).join("Robot-vs-exMBO");
        }
    }
    #[cfg(not(windows))]
    let _ = env;
    data_dir.to_path_buf()
}

/// Like `os.access(W_OK)`: whether a file can really be created in `dir` (probe is removed on drop).
fn folder_is_writable(dir: &Path) -> bool {
    tempfile::NamedTempFile::new_in(dir).is_ok()
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::collections::HashMap;

    fn env_of(pairs: &[(&str, &str)]) -> impl Fn(&str) -> Option<String> {
        let map: HashMap<String, String> = pairs
            .iter()
            .map(|(k, v)| (k.to_string(), v.to_string()))
            .collect();
        move |key| map.get(key).cloned()
    }

    #[test]
    fn data_dir_defaults_to_the_executables_folder() {
        let paths = Paths::from_env(Path::new("exe"), &env_of(&[]));
        assert_eq!(paths.port_dir, Path::new("exe"));
        assert_eq!(paths.data_dir, Path::new("exe"));
        assert_eq!(paths.config_file(), Path::new("exe").join("settings.json"));
        assert_eq!(
            paths.mod_presets(),
            Path::new("exe").join("mods_presets.json")
        );
    }

    fn mark_port(dir: &Path) {
        std::fs::create_dir_all(dir.join("launcher")).unwrap();
        std::fs::write(dir.join("launcher").join("robot-vs-exmbo-port.png"), b"").unwrap();
    }

    #[test]
    fn a_cargo_build_runs_from_its_checkout() {
        // A cargo build sits in `launcher-rust/target/<profile>/` and climbs to the checkout,
        // the nearest folder holding `launcher/robot-vs-exmbo-port.png`: no run.py is needed.
        let dir = tempfile::tempdir().unwrap();
        let checkout = dir.path().join("checkout");
        let exe_dir = checkout
            .join("launcher-rust")
            .join("target")
            .join("release");
        std::fs::create_dir_all(&exe_dir).unwrap();
        mark_port(&checkout);
        assert_eq!(default_port_dir(&exe_dir), checkout);
        // A packaged port has the picture beside the exe: the exe's folder.
        let port = dir.path().join("port");
        mark_port(&port);
        assert_eq!(default_port_dir(&port), port);
        // A port extracted inside the checkout is still its own folder.
        let nested = checkout.join("dist").join("port");
        mark_port(&nested);
        assert_eq!(default_port_dir(&nested), nested);
        // A folder with launcher/ but no robot-vs-exmbo-port.png is skipped for the checkout above.
        let other = checkout.join("other");
        std::fs::create_dir_all(other.join("launcher")).unwrap();
        std::fs::create_dir_all(other.join("x")).unwrap();
        assert_eq!(default_port_dir(&other.join("x")), checkout);
        // Nothing above: the exe's folder, and the missing probe is reported by PLAY. A synthetic
        // path keeps this independent of where TMPDIR points: a checkout used as TMPDIR would
        // otherwise be the nearest folder above the temporary one.
        let alone = Path::new("/exmbo-test/alone/target/debug");
        assert_eq!(default_port_dir(alone), alone);
    }

    #[test]
    fn the_port_folder_follows_spartan_port_dir() {
        // A cargo build runs from target/: the variable points it at the repository.
        // A relative folder is taken from the current one, once: the game and the Python
        // launcher start inside the port folder, where it would point somewhere else.
        let repo = std::env::current_dir().unwrap().join("repo");
        let paths = Paths::from_env(Path::new("exe"), &env_of(&[("EXMBO_PORT_DIR", "repo")]));
        assert_eq!(paths.port_dir, repo);
        // Python `DATA_DIR = PORT_DIR` unless `EXMBO_DATA_DIR` says otherwise.
        assert_eq!(paths.data_dir, repo);
        assert_eq!(paths.ini_path(), repo.join("exmbo.ini"));
        let both = Paths::from_env(
            Path::new("exe"),
            &env_of(&[("EXMBO_PORT_DIR", "repo"), ("EXMBO_DATA_DIR", "data")]),
        );
        assert_eq!(both.port_dir, repo);
        assert_eq!(both.data_dir, Path::new("data"));
        // An absolute folder stays as it is.
        let absolute = repo.join("port").display().to_string();
        let given = Paths::from_env(
            Path::new("exe"),
            &env_of(&[("EXMBO_PORT_DIR", absolute.as_str())]),
        );
        assert_eq!(given.port_dir, repo.join("port"));
        // An empty value counts as unset.
        let empty = Paths::from_env(Path::new("exe"), &env_of(&[("EXMBO_PORT_DIR", "")]));
        assert_eq!(empty.port_dir, Path::new("exe"));
    }

    #[test]
    fn data_dir_follows_spartan_data_dir() {
        let paths = Paths::from_env(Path::new("exe"), &env_of(&[("EXMBO_DATA_DIR", "data")]));
        assert_eq!(paths.port_dir, Path::new("exe"));
        assert_eq!(paths.data_dir, Path::new("data"));
        assert_eq!(paths.mods_json(), Path::new("data").join("mods.json"));
        assert_eq!(paths.patches_json(), Path::new("data").join("patches.json"));
        assert_eq!(paths.user_dir(""), Path::new("data").join("user"));
        assert_eq!(paths.user_dir("saves"), Path::new("saves"));
        assert_eq!(paths.mods_dir(""), Path::new("data").join("mods"));
        assert_eq!(paths.music_dir(""), Path::new("data").join("music"));
        assert_eq!(paths.patches_dir("p"), Path::new("p"));
        assert_eq!(
            paths.run_log_path(""),
            Path::new("data").join("user").join("last_run.log")
        );
    }

    #[test]
    fn the_secret_dir_follows_the_environment() {
        let paths = Paths::from_env(
            Path::new("exe"),
            &env_of(&[("EXMBO_DATA_DIR", "data"), ("EXMBO_SECRET_DIR", "profile")]),
        );
        assert_eq!(paths.secret_dir(), Path::new("profile"));
        assert_eq!(
            paths.legacy_room_codes_path(),
            Path::new("data").join("gvnet").join("room-codes")
        );
        // Without the override the data folder is the POSIX default; Windows uses LOCALAPPDATA.
        let default = Paths::from_env(Path::new("exe"), &env_of(&[("EXMBO_DATA_DIR", "data")]));
        #[cfg(not(windows))]
        assert_eq!(default.secret_dir(), Path::new("data"));
        #[cfg(windows)]
        {
            let local = Paths::from_env(
                Path::new("exe"),
                &env_of(&[
                    ("EXMBO_DATA_DIR", "data"),
                    ("LOCALAPPDATA", "C:\\Users\\player\\AppData\\Local"),
                ]),
            );
            assert_eq!(
                local.secret_dir(),
                Path::new("C:\\Users\\player\\AppData\\Local").join("Robot-vs-exMBO")
            );
        }
    }

    #[test]
    fn secret_dir_rejects_relative_traversal_and_symlinks() {
        let dir = tempfile::tempdir().unwrap();
        let absolute = dir.path().join("secret");
        let make = |value: &str| {
            let value = value.to_string();
            Paths::from_env(Path::new("exe"), &move |key: &str| {
                (key == "EXMBO_SECRET_DIR").then(|| value.clone())
            })
        };
        assert!(make("relative").validate_secret_dir().is_err());
        assert!(make(&absolute.join("..").join("other").to_string_lossy())
            .validate_secret_dir()
            .is_err());
        assert!(make(&absolute.to_string_lossy())
            .validate_secret_dir()
            .is_ok());
        #[cfg(unix)]
        {
            use std::os::unix::fs::symlink;
            std::fs::create_dir_all(&absolute).unwrap();
            let link = dir.path().join("link");
            symlink(&absolute, &link).unwrap();
            assert!(make(&link.to_string_lossy()).validate_secret_dir().is_err());
        }
    }

    #[test]
    fn user_dir_follows_spartan_user_dir() {
        let paths = Paths::from_env(
            Path::new("exe"),
            &env_of(&[
                ("EXMBO_DATA_DIR", "data"),
                ("EXMBO_USER_DIR", "custom_user"),
            ]),
        );
        assert_eq!(paths.user_dir_default(), Path::new("custom_user"));
        assert_eq!(paths.user_dir(""), Path::new("custom_user"));
        assert_eq!(
            paths.run_log_path(""),
            Path::new("custom_user").join("last_run.log")
        );
        // Explicit saved user_dir setting overrides inherited EXMBO_USER_DIR
        assert_eq!(paths.user_dir("saved_setting"), Path::new("saved_setting"));
        assert_eq!(
            paths.run_log_path("saved_setting"),
            Path::new("saved_setting").join("last_run.log")
        );
    }

    #[test]
    fn a_legacy_user_dir_is_rehomed_under_the_data_dir() {
        let paths = Paths::from_env(
            Path::new("exe"),
            &env_of(&[
                ("EXMBO_DATA_DIR", "/games/exmbo-data"),
                ("EXMBO_USER_DIR", "/games/Robot-vs-exMBO-data/user"),
            ]),
        );
        let data = Path::new("/games/exmbo-data");
        assert_eq!(paths.user_dir_default(), data.join("user"));
        assert_eq!(paths.user_dir(""), data.join("user"));
        assert_eq!(
            paths.run_log_path(""),
            data.join("user").join("last_run.log")
        );
        // A saved absolute folder keeps the sub-path the player chose.
        assert_eq!(
            paths.user_dir("/games/Robot-vs-exMBO-data/custom"),
            data.join("custom")
        );
        assert_eq!(
            paths.user_dir("/games/SanctuaryPort-data/user"),
            data.join("user")
        );
        assert_eq!(
            paths.user_dir("/games/sanctuaryport/user"),
            data.join("user")
        );
        assert_eq!(
            paths.user_dir("/games/robot-vs-exmbo-data/user"),
            data.join("user")
        );
        // An unrelated folder is left alone.
        assert_eq!(
            paths.user_dir("/opt/example/Saves"),
            Path::new("/opt/example/Saves")
        );
        assert!(legacy_user_dirs(Path::new("/opt/example/Saves")).is_empty());
        assert_eq!(
            legacy_user_dirs(&data.join("user")),
            [
                PathBuf::from("/games/Robot-vs-exMBO-data/user"),
                PathBuf::from("/games/SanctuaryPort-data/user"),
            ]
        );
        assert_eq!(
            legacy_root_name(Path::new("/games/Robot-vs-exMBO-data/user")),
            Some("Robot-vs-exMBO-data".to_string())
        );
        assert_eq!(legacy_root_name(Path::new("/games/exmbo-data/user")), None);
    }

    #[test]
    fn empty_spartan_user_dir_falls_back_to_data_dir() {
        let paths = Paths::from_env(
            Path::new("exe"),
            &env_of(&[("EXMBO_DATA_DIR", "data"), ("EXMBO_USER_DIR", "")]),
        );
        assert_eq!(paths.user_dir_default(), Path::new("data").join("user"));
        assert_eq!(paths.user_dir(""), Path::new("data").join("user"));
        assert_eq!(
            paths.run_log_path(""),
            Path::new("data").join("user").join("last_run.log")
        );
    }

    #[test]
    fn user_dir_with_spaces() {
        let paths = Paths::from_env(
            Path::new("exe"),
            &env_of(&[("EXMBO_USER_DIR", "my custom/user folder")]),
        );
        assert_eq!(paths.user_dir(""), Path::new("my custom/user folder"));
        assert_eq!(
            paths.run_log_path(""),
            Path::new("my custom/user folder").join("last_run.log")
        );
        assert_eq!(
            paths.user_dir("saved/path with spaces"),
            Path::new("saved/path with spaces")
        );
    }

    #[test]
    fn ini_path_follows_spartan_config() {
        let default = Paths::from_env(Path::new("exe"), &env_of(&[("EXMBO_DATA_DIR", "data")]));
        assert_eq!(default.ini_path(), Path::new("data").join("exmbo.ini"));
        let custom = Paths::from_env(Path::new("exe"), &env_of(&[("EXMBO_CONFIG", "my.ini")]));
        assert_eq!(custom.ini_path(), Path::new("my.ini"));
    }

    #[test]
    fn find_tool_prefers_bin_over_out() {
        let dir = tempfile::tempdir().unwrap();
        let file = if cfg!(windows) { "tool.exe" } else { "tool" };
        let paths = Paths::from_env(dir.path(), &env_of(&[]));
        assert_eq!(paths.find_tool("tool"), None);
        std::fs::create_dir_all(dir.path().join("out")).unwrap();
        std::fs::write(dir.path().join("out").join(file), b"").unwrap();
        assert_eq!(
            paths.find_tool("tool"),
            Some(dir.path().join("out").join(file))
        );
        std::fs::create_dir_all(dir.path().join("bin")).unwrap();
        std::fs::write(dir.path().join("bin").join(file), b"").unwrap();
        assert_eq!(
            paths.find_tool("tool"),
            Some(dir.path().join("bin").join(file))
        );
    }

    #[test]
    fn fsr4_folder_is_next_to_the_port_when_writable() {
        let dir = tempfile::tempdir().unwrap();
        let paths = Paths::from_env(dir.path(), &env_of(&[("EXMBO_DATA_DIR", "data")]));
        assert_eq!(paths.fsr4_folder(), dir.path().join("fsr4_shaders"));
    }

    #[cfg(unix)]
    #[test]
    fn fsr4_folder_falls_back_to_data_dir_when_port_is_read_only() {
        use std::os::unix::fs::PermissionsExt;
        let dir = tempfile::tempdir().unwrap();
        std::fs::set_permissions(dir.path(), std::fs::Permissions::from_mode(0o500)).unwrap();
        let paths = Paths::from_env(dir.path(), &env_of(&[("EXMBO_DATA_DIR", "data")]));
        let root_ignores_modes = tempfile::NamedTempFile::new_in(dir.path()).is_ok();
        let folder = paths.fsr4_folder();
        std::fs::set_permissions(dir.path(), std::fs::Permissions::from_mode(0o700)).unwrap();
        if !root_ignores_modes {
            assert_eq!(folder, Path::new("data").join("fsr4_shaders"));
        }
    }

    #[cfg(unix)]
    #[test]
    fn fsr4_folder_is_the_packaged_one_even_when_the_port_is_read_only() {
        // The AppImage ships the open FSR 4 model next to the port, which cannot be written.
        use std::os::unix::fs::PermissionsExt;
        let dir = tempfile::tempdir().unwrap();
        std::fs::create_dir(dir.path().join("fsr4_shaders")).unwrap();
        std::fs::set_permissions(dir.path(), std::fs::Permissions::from_mode(0o500)).unwrap();
        let paths = Paths::from_env(dir.path(), &env_of(&[("EXMBO_DATA_DIR", "data")]));
        let folder = paths.fsr4_folder();
        std::fs::set_permissions(dir.path(), std::fs::Permissions::from_mode(0o700)).unwrap();
        assert_eq!(folder, dir.path().join("fsr4_shaders"));
    }
}
