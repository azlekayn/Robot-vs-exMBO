//! The menu entry that gives the launcher and the game window their icon on Linux, the shortcut
//! buttons, and the few calls that hand a folder or a link to the desktop.

use std::ffi::OsStr;
use std::fs;
use std::io::{self, Read};
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};

use indexmap::IndexMap;

use super::platform::{self, which, Exec};
use crate::core::env::Lookup;
use crate::core::fs::atomic_write;

pub const DESKTOP_MARKER: &str = "X-SPARTAN-Integration=true";
/// The menu entry's file name; it is also the window's application id.
const ENTRY_FILE: &str = "robot-vs-exmbo.desktop";
/// The names earlier versions wrote; removed once so the menu does not show the launcher twice.
const OLD_ENTRY_FILES: [&str; 2] = ["exmbo.desktop", "SanctuaryPort.desktop"];
/// A `.lnk` is a few KiB; a larger file on the Desktop is not a shortcut we wrote.
const MAX_SHORTCUT_BYTES: u64 = 256 * 1024;

/// Removes the old entry names, but only files this launcher wrote: their body carries the
/// integration marker. A hand-written or another tool's file with the same name stays.
fn remove_old_entries(folder: &Path) {
    for name in OLD_ENTRY_FILES {
        if name == ENTRY_FILE {
            continue;
        }
        let path = folder.join(name);
        if mentions_marker(&path) {
            let _ = fs::remove_file(&path);
        }
    }
}
/// The variables of the bundle's own runtime, which programs outside it must not inherit.
const BUNDLE_VARIABLES: [&str; 5] = [
    "LD_LIBRARY_PATH",
    "PYTHONHOME",
    "PYTHONPATH",
    "TCL_LIBRARY",
    "TK_LIBRARY",
];

type Env<'a> = Lookup<'a>;

/// The menu entry; its `StartupWMClass` is the application id of the launcher and of the game
/// window.
pub fn desktop_entry(command: &str, icon: &str, marker: bool) -> String {
    let mut text = format!(
        "[Desktop Entry]\nType=Application\nName={}\nExec={command} %u\nIcon={icon}\n\
         Terminal=false\nCategories=Game;\nMimeType=x-scheme-handler/exmbo;\n\
         StartupWMClass=robot-vs-exmbo\n",
        crate::APP_NAME
    );
    if marker {
        text.push_str(DESKTOP_MARKER);
        text.push('\n');
    }
    text
}

/// `shlex.split` in POSIX mode: `None` for an unbalanced quote or a trailing backslash.
fn shlex_split(text: &str) -> Option<Vec<String>> {
    let mut words = Vec::new();
    let mut word = String::new();
    let mut started = false;
    let mut chars = text.chars();
    while let Some(c) = chars.next() {
        match c {
            ' ' | '\t' | '\r' | '\n' => {
                if started {
                    words.push(std::mem::take(&mut word));
                    started = false;
                }
            }
            '\\' => {
                word.push(chars.next()?);
                started = true;
            }
            '\'' => {
                loop {
                    match chars.next()? {
                        '\'' => break,
                        other => word.push(other),
                    }
                }
                started = true;
            }
            '"' => {
                loop {
                    match chars.next()? {
                        '"' => break,
                        '\\' => {
                            let next = chars.next()?;
                            if next != '"' && next != '\\' {
                                word.push('\\');
                            }
                            word.push(next);
                        }
                        other => word.push(other),
                    }
                }
                started = true;
            }
            other => {
                word.push(other);
                started = true;
            }
        }
    }
    if started {
        words.push(word);
    }
    Some(words)
}

/// `NAME=value`, the prefix of an `Exec` line that sets a variable.
fn is_assignment(word: &str) -> bool {
    let Some((name, _)) = word.split_once('=') else {
        return false;
    };
    let mut chars = name.chars();
    matches!(chars.next(), Some(c) if c.is_ascii_alphabetic() || c == '_')
        && chars.all(|c| c.is_ascii_alphanumeric() || c == '_')
}

/// The path with symlinks resolved; a path that does not exist stays as written, made absolute.
fn real_path(path: &str) -> PathBuf {
    fs::canonicalize(path)
        .or_else(|_| std::path::absolute(path))
        .unwrap_or_else(|_| PathBuf::from(path))
}

/// Whether one `Exec`/`TryExec` value starts the AppImage at `here`.
fn starts(value: &str, here: &Path) -> bool {
    let Some(mut words) = shlex_split(value) else {
        return false;
    };
    let skip = words
        .iter()
        .take_while(|w| *w == "env" || is_assignment(w))
        .count();
    words.drain(..skip);
    // A file another program left broken (a NUL byte in a path) is ignored, not fatal.
    words
        .first()
        .is_some_and(|program| !program.contains('\0') && real_path(program) == here)
}

/// Menu entries, other than ours, that start this very AppImage: another tool (Gear Lever,
/// AppImageLauncher, appimaged) has integrated it. The program is the first word of `Exec` or
/// `TryExec`, after any `env NAME=value` prefix and the quotes.
pub fn other_desktop_entries(applications: &Path, appimage: &str) -> Vec<PathBuf> {
    let here = real_path(appimage);
    let Ok(listing) = fs::read_dir(applications) else {
        return Vec::new();
    };
    let mut entries: Vec<PathBuf> = listing
        .flatten()
        .map(|e| e.path())
        .filter(|p| {
            p.extension().is_some_and(|e| e == "desktop")
                && p.file_name().is_some_and(|n| n != ENTRY_FILE)
        })
        .collect();
    entries.sort();
    entries
        .into_iter()
        .filter(|entry| {
            let Ok(bytes) = fs::read(entry) else {
                return false;
            };
            String::from_utf8_lossy(&bytes).lines().any(|line| {
                let (key, value) = line.split_once('=').unwrap_or((line, ""));
                matches!(key, "Exec" | "TryExec") && starts(value, &here)
            })
        })
        .collect()
}

/// True when another tool (Gear Lever sets `DESKTOPINTEGRATION`, AppImageLauncher and appimaged
/// leave an entry) already put this AppImage in the menu: an entry of ours would be a duplicate.
pub fn integrated_by_other_tool(applications: &Path, appimage: &str, env: Env) -> bool {
    env("DESKTOPINTEGRATION").is_some_and(|v| !v.is_empty())
        || (!appimage.is_empty() && !other_desktop_entries(applications, appimage).is_empty())
}

fn home_of(home: Option<&Path>, env: Env) -> Option<PathBuf> {
    home.map(Path::to_path_buf).or_else(|| platform::home(env))
}

fn mentions_marker(path: &Path) -> bool {
    fs::read(path).is_ok_and(|bytes| String::from_utf8_lossy(&bytes).contains(DESKTOP_MARKER))
}

fn integrate(
    enabled: bool,
    appimage: Option<&str>,
    icon_source: &Path,
    data_dir: &Path,
    home: &Path,
    env: Env,
) -> io::Result<Option<PathBuf>> {
    let applications = home.join(".local").join("share").join("applications");
    let entry = applications.join(ENTRY_FILE);
    let ours = entry.is_file() && mentions_marker(&entry);
    if !enabled {
        if ours {
            fs::remove_file(&entry)?;
        }
        return Ok(None);
    }
    remove_old_entries(&applications);
    let appimage = match appimage {
        Some(a) if !a.is_empty() && (!entry.is_file() || ours) => a,
        _ => return Ok(None),
    };
    if integrated_by_other_tool(&applications, appimage, env) {
        if ours {
            fs::remove_file(&entry)?;
        }
        return Ok(None);
    }
    let icon = data_dir.join("robot-vs-exmbo.png");
    fs::create_dir_all(data_dir)?;
    if !icon.is_file() || fs::read(&icon)? != fs::read(icon_source)? {
        fs::copy(icon_source, &icon)?;
    }
    let text = desktop_entry(&format!("\"{appimage}\""), &icon.to_string_lossy(), true);
    fs::create_dir_all(&applications)?;
    if !entry.is_file() || fs::read_to_string(&entry)? != text {
        fs::write(&entry, text)?;
    }
    register_scheme(&applications);
    Ok(Some(entry))
}

/// AppImage on Linux: the menu entry the desktop matches the windows (application id
/// `spartanport`) to, which is what shows their icon in the dock. The entry is ours while it
/// carries the marker; one without it was written by hand (the Desktop shortcut button) and is
/// left alone. When another tool already integrated this AppImage (an entry that starts it, or
/// `DESKTOPINTEGRATION` in the environment, which Gear Lever sets), ours would be a duplicate:
/// it is not made, and removed.
pub fn integrate_desktop(
    enabled: bool,
    appimage: Option<&str>,
    icon_source: &Path,
    data_dir: &Path,
    home: Option<&Path>,
    env: Env,
) -> Option<PathBuf> {
    // Runs before the window opens: it must never stop the launcher.
    let home = home_of(home, env)?;
    integrate(enabled, appimage, icon_source, data_dir, &home, env)
        .ok()
        .flatten()
}

/// The shortcut button: the desktop entry on the desktop folder (when it exists) and in the
/// applications menu, except in the menu when another tool already integrated this AppImage (a
/// second entry would show the game twice). Returns the files written.
pub fn write_linux_shortcut(
    command: &str,
    appimage: &str,
    icon_source: &Path,
    desktop: &Path,
    home: Option<&Path>,
    env: Env,
) -> io::Result<Vec<String>> {
    let home = home_of(home, env)
        .ok_or_else(|| io::Error::new(io::ErrorKind::NotFound, "the home folder is unknown"))?;
    let icon_dir = home.join(".local").join("share").join("icons");
    let icon_file = icon_dir.join("robot-vs-exmbo.png");
    let icon = match fs::create_dir_all(&icon_dir).and_then(|()| fs::copy(icon_source, &icon_file))
    {
        Ok(_) => icon_file.to_string_lossy().into_owned(),
        Err(_) => "robot-vs-exmbo".to_string(),
    };
    let entry = desktop_entry(command, &icon, false);
    let applications = home.join(".local").join("share").join("applications");
    let mut folders = Vec::new();
    if !integrated_by_other_tool(&applications, appimage, env) {
        folders.push(applications.clone());
    }
    folders.push(desktop.to_path_buf());
    let first = folders[0].clone();
    let mut created = Vec::new();
    for folder in &folders {
        // The first one is the point of the click.
        if !folder.is_dir() && *folder != first {
            continue;
        }
        fs::create_dir_all(folder)?;
        remove_old_entries(folder);
        let target = folder.join(ENTRY_FILE);
        fs::write(&target, &entry)?;
        platform::make_executable(&target, Exec::Exactly)?;
        created.push(target.to_string_lossy().into_owned());
    }
    // Make `exmbo://` links open this entry, but never take the scheme from another handler.
    register_scheme(&applications);
    Ok(created)
}

/// Whether the current `exmbo` default is unset or already this entry.
fn scheme_default_is_ours(current: &str) -> bool {
    let current = current.trim();
    current.is_empty() || current == ENTRY_FILE
}

/// Sets the `exmbo` default only when it is free or already ours and the applications entry was
/// installed (a no-op when `xdg-mime` is absent).
fn register_scheme(applications: &Path) {
    // The unit tests use a temporary home; never touch the real desktop's MIME defaults.
    #[cfg(test)]
    {
        let _ = applications;
        return;
    }
    #[cfg(not(test))]
    {
        if !applications.join(ENTRY_FILE).is_file() {
            return;
        }
        let current = Command::new("xdg-mime")
            .args(["query", "default", "x-scheme-handler/exmbo"])
            .stdout(Stdio::piped())
            .stderr(Stdio::null())
            .output();
        let current = match current {
            Ok(output) => String::from_utf8_lossy(&output.stdout).into_owned(),
            Err(_) => return,
        };
        if !scheme_default_is_ours(&current) {
            return;
        }
        let _ = Command::new("xdg-mime")
            .args(["default", ENTRY_FILE, "x-scheme-handler/exmbo"])
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .status();
    }
}

/// The shortcut's icon (R92): the port's `launcher/robot-vs-exmbo.ico` when it is there, as the
/// Python run from source sets it, else `exe` (its first icon).
fn shortcut_icon(port_dir: &Path, exe: &Path) -> String {
    let ico = port_dir.join("launcher").join("robot-vs-exmbo.ico");
    if ico.is_file() {
        ico.display().to_string()
    } else {
        exe.display().to_string()
    }
}

/// Writes the shell link `lnk` to `exe`, starting in `port_dir`, with the port's icon. The file is
/// written directly (MS-SHLLINK): no PowerShell or script host is started, which antivirus
/// programs flag as a dropper.
pub fn write_shortcut(lnk: &Path, port_dir: &Path, exe: &Path) -> Result<(), String> {
    write_shortcut_with_args(lnk, port_dir, exe, None)
}

/// [`write_shortcut`] with command-line arguments (`--play` for a direct-start link).
///
/// A read-only shortcut is refused rather than replaced by the rename: the user (or another
/// program) marked it as not to be changed.
fn write_shortcut_with_args(
    lnk: &Path,
    port_dir: &Path,
    exe: &Path,
    arguments: Option<&str>,
) -> Result<(), String> {
    if fs::symlink_metadata(lnk)
        .map(|metadata| metadata.permissions().readonly())
        .unwrap_or(false)
    {
        return Err(format!("{} is read-only", lnk.display()));
    }
    let data = shell_link(
        &exe.display().to_string(),
        &port_dir.display().to_string(),
        &shortcut_icon(port_dir, exe),
        arguments,
    );
    atomic_write(lnk, &data).map_err(|e| e.to_string())
}

/// A shell link (MS-SHLLINK) to the local file `target`: the header, a LinkInfo with the local
/// path (ANSI and Unicode), and the working folder, command-line arguments and icon as Unicode
/// strings.
fn shell_link(target: &str, working_dir: &str, icon: &str, arguments: Option<&str>) -> Vec<u8> {
    const HAS_LINK_INFO: u32 = 0x02;
    const HAS_WORKING_DIR: u32 = 0x10;
    const HAS_ARGUMENTS: u32 = 0x20;
    const HAS_ICON_LOCATION: u32 = 0x40;
    const IS_UNICODE: u32 = 0x80;
    const FILE_ATTRIBUTE_ARCHIVE: u32 = 0x20;
    const SW_SHOWNORMAL: u32 = 1;
    let u32le = |out: &mut Vec<u8>, v: u32| out.extend_from_slice(&v.to_le_bytes());
    let utf16 =
        |text: &str| -> Vec<u8> { text.encode_utf16().flat_map(u16::to_le_bytes).collect() };

    let mut out = Vec::new();
    // ShellLinkHeader (0x4C bytes) with the shell link CLSID 00021401-0000-0000-C000-000000000046.
    u32le(&mut out, 0x4c);
    out.extend_from_slice(&[
        0x01, 0x14, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x46,
    ]);
    let mut flags = HAS_LINK_INFO | HAS_WORKING_DIR | HAS_ICON_LOCATION | IS_UNICODE;
    if arguments.is_some() {
        flags |= HAS_ARGUMENTS;
    }
    u32le(&mut out, flags);
    u32le(&mut out, FILE_ATTRIBUTE_ARCHIVE);
    out.extend_from_slice(&[0; 24]); // creation, access and write times
    u32le(&mut out, 0); // file size
    u32le(&mut out, 0); // icon index
    u32le(&mut out, SW_SHOWNORMAL);
    out.extend_from_slice(&[0; 2 + 2 + 4 + 4]); // hot key and reserved fields

    // LinkInfo: header (0x24, with the Unicode offsets), VolumeID, the paths.
    let ansi: Vec<u8> = target
        .chars()
        .map(|c| if c.is_ascii() { c as u8 } else { b'?' })
        .chain([0])
        .collect();
    let volume: Vec<u8> = {
        let mut v = Vec::new();
        u32le(&mut v, 0x11); // VolumeIDSize
        u32le(&mut v, 3); // DRIVE_FIXED
        u32le(&mut v, 0); // serial number
        u32le(&mut v, 0x10); // label offset
        v.push(0); // empty label
        v
    };
    let unicode: Vec<u8> = utf16(target).into_iter().chain([0, 0]).collect();
    let header_size = 0x24u32;
    let volume_at = header_size;
    let base_at = volume_at + volume.len() as u32;
    let suffix_at = base_at + ansi.len() as u32;
    // The UTF-16 strings start at an even offset (one padding byte when needed).
    let pad = (suffix_at + 1) % 2;
    let base_unicode_at = suffix_at + 1 + pad;
    let suffix_unicode_at = base_unicode_at + unicode.len() as u32;
    let size = suffix_unicode_at + 2;
    u32le(&mut out, size);
    u32le(&mut out, header_size);
    u32le(&mut out, 1); // VolumeIDAndLocalBasePath
    u32le(&mut out, volume_at);
    u32le(&mut out, base_at);
    u32le(&mut out, 0); // no network path
    u32le(&mut out, suffix_at);
    u32le(&mut out, base_unicode_at);
    u32le(&mut out, suffix_unicode_at);
    out.extend_from_slice(&volume);
    out.extend_from_slice(&ansi);
    out.push(0); // empty common path suffix
    out.extend(std::iter::repeat_n(0, pad as usize));
    out.extend_from_slice(&unicode);
    out.extend_from_slice(&[0, 0]); // empty Unicode suffix

    // StringData: counted UTF-16 strings, in the order of their flags.
    let mut strings = vec![working_dir];
    if let Some(arguments) = arguments {
        strings.push(arguments);
    }
    strings.push(icon);
    for text in strings {
        out.extend_from_slice(&(text.encode_utf16().count() as u16).to_le_bytes());
        out.extend_from_slice(&utf16(text));
    }
    u32le(&mut out, 0); // TerminalBlock
    out
}

/// `Robot vs exMBO.lnk` on the desktop, pointing to `exe` and starting in `port_dir`.
pub fn windows_shortcut(port_dir: &Path, exe: &Path) -> Result<(), String> {
    if !cfg!(windows) {
        return Err("desktop shortcuts of this kind exist only on Windows".to_string());
    }
    let desktop = platform::desktop_folder().ok_or("the Desktop folder is unknown")?;
    write_shortcut(
        &desktop.join(format!("{}.lnk", crate::APP_NAME)),
        port_dir,
        exe,
    )
}

/// Rewrites shortcuts on the desktop and in the Start menu that still start an old launcher
/// (`Robot-vs-exMBO.exe` or `Play Robot vs exMBO.exe`). The file keeps its name and folder; a
/// Play shortcut keeps direct start with `--play`. The old executables themselves are never
/// deleted. Returns how many links changed.
pub fn migrate_windows_shortcuts(port_dir: &Path) -> Result<usize, String> {
    if !cfg!(windows) {
        return Ok(0);
    }
    let exe = std::env::current_exe().map_err(|error| error.to_string())?;
    let mut folders = Vec::new();
    if let Some(desktop) = platform::desktop_folder() {
        folders.push(desktop);
    }
    if let Some(appdata) = std::env::var_os("APPDATA") {
        folders.push(
            PathBuf::from(appdata)
                .join("Microsoft")
                .join("Windows")
                .join("Start Menu")
                .join("Programs"),
        );
    }
    if let Some(programdata) = std::env::var_os("PROGRAMDATA") {
        folders.push(
            PathBuf::from(programdata)
                .join("Microsoft")
                .join("Windows")
                .join("Start Menu")
                .join("Programs"),
        );
    }
    let mut changed = 0;
    for folder in folders {
        changed += migrate_shortcuts_in(&folder, port_dir, &exe, 0)?;
    }
    Ok(changed)
}

fn migrate_shortcuts_in(
    folder: &Path,
    port_dir: &Path,
    exe: &Path,
    depth: usize,
) -> Result<usize, String> {
    if depth > 6 {
        return Ok(0);
    }
    let Ok(entries) = fs::read_dir(folder) else {
        return Ok(0);
    };
    let mut changed = 0;
    for entry in entries.flatten() {
        let path = entry.path();
        let Ok(kind) = entry.file_type() else {
            continue;
        };
        if kind.is_symlink() {
            continue;
        }
        if kind.is_dir() {
            changed += migrate_shortcuts_in(&path, port_dir, exe, depth + 1)?;
            continue;
        }
        if !path
            .extension()
            .is_some_and(|extension| extension.eq_ignore_ascii_case("lnk"))
        {
            continue;
        }
        let Some(bytes) = read_shortcut(&path) else {
            continue;
        };
        let Some(arguments) = old_shortcut_arguments(&bytes, port_dir) else {
            continue;
        };
        match write_shortcut_with_args(&path, port_dir, exe, arguments) {
            Ok(()) => changed += 1,
            // One unwritable link must not stop the rest of the scan.
            Err(error) => eprintln!("Shortcut: could not update {}: {error}", path.display()),
        }
    }
    Ok(changed)
}

/// Reads a shortcut, refusing an oversized or unreadable file. Only a regular file is opened;
/// Unix also opens it with `O_NOFOLLOW|O_NONBLOCK`, so a FIFO cannot block startup and a link
/// swapped in after the metadata check is not followed.
fn read_shortcut(path: &Path) -> Option<Vec<u8>> {
    if !fs::symlink_metadata(path).ok()?.file_type().is_file() {
        return None;
    }
    #[cfg(unix)]
    let file = {
        use std::os::unix::fs::OpenOptionsExt;
        fs::OpenOptions::new()
            .read(true)
            .custom_flags(nix::libc::O_NOFOLLOW | nix::libc::O_NONBLOCK)
            .open(path)
            .ok()?
    };
    #[cfg(not(unix))]
    let file = fs::File::open(path).ok()?;
    if !file.metadata().ok()?.is_file() {
        return None;
    }
    let mut bytes = Vec::new();
    file.take(MAX_SHORTCUT_BYTES + 1)
        .read_to_end(&mut bytes)
        .ok()?;
    (bytes.len() as u64 <= MAX_SHORTCUT_BYTES).then_some(bytes)
}

/// The arguments a rewritten shortcut needs: `Some(Some("--play"))` for a Play shortcut,
/// `Some(None)` for the old launcher, `None` when the link is not one of ours.
fn old_shortcut_arguments(bytes: &[u8], port_dir: &Path) -> Option<Option<&'static str>> {
    let target = link_target(bytes)?;
    let target = Path::new(&target);
    let name = target.file_name()?.to_string_lossy();
    let folder = target.parent()?.to_string_lossy();
    if !same_folder(&folder, &port_dir.to_string_lossy()) {
        return None;
    }
    if name.eq_ignore_ascii_case("Play Robot vs exMBO.exe") {
        Some(Some("--play"))
    } else if name.eq_ignore_ascii_case("Robot-vs-exMBO.exe") {
        Some(None)
    } else {
        None
    }
}

fn same_folder(left: &str, right: &str) -> bool {
    left.replace('/', "\\")
        .eq_ignore_ascii_case(&right.replace('/', "\\"))
}

/// The target path of a shell link (`LinkInfo`'s local path, Unicode or ANSI).
fn link_target(bytes: &[u8]) -> Option<String> {
    if bytes.len() < 0x4C + 0x24 {
        return None;
    }
    let flags = u32::from_le_bytes(bytes.get(0x14..0x18)?.try_into().ok()?);
    if flags & 0x02 == 0 {
        return None;
    }
    let info = 0x4Cusize;
    let info_size = u32::from_le_bytes(bytes.get(info..info + 4)?.try_into().ok()?) as usize;
    let header_size = u32::from_le_bytes(bytes.get(info + 4..info + 8)?.try_into().ok()?) as usize;
    if info_size < 0x1C || info + info_size > bytes.len() {
        return None;
    }
    let base_ansi =
        u32::from_le_bytes(bytes.get(info + 0x10..info + 0x14)?.try_into().ok()?) as usize;
    let base_wide = if header_size >= 0x24 {
        u32::from_le_bytes(bytes.get(info + 0x1C..info + 0x20)?.try_into().ok()?) as usize
    } else {
        0
    };
    if base_wide != 0 {
        let start = info + base_wide;
        if start >= bytes.len() {
            return None;
        }
        let mut units = Vec::new();
        let mut i = start;
        while i + 1 < bytes.len() {
            let unit = u16::from_le_bytes([bytes[i], bytes[i + 1]]);
            if unit == 0 {
                break;
            }
            units.push(unit);
            i += 2;
        }
        Some(String::from_utf16_lossy(&units))
    } else if base_ansi != 0 {
        let start = info + base_ansi;
        let end = start + bytes.get(start..)?.iter().position(|&b| b == 0)?;
        Some(String::from_utf8_lossy(&bytes[start..end]).into_owned())
    } else {
        None
    }
}

/// Which of the optional Linux integrations this system has.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub struct LinuxTools {
    pub wayland: bool,
    pub gamemode: bool,
    pub mangohud: bool,
}

/// A Vulkan layer manifest of MangoHud (`*angoHud*.json`) in one of `dirs`.
fn has_mangohud_layer(dirs: &[PathBuf]) -> bool {
    dirs.iter().any(|dir| {
        fs::read_dir(dir).is_ok_and(|listing| {
            listing.flatten().any(|e| {
                let name = e.file_name().to_string_lossy().into_owned();
                name.contains("angoHud") && name.ends_with(".json")
            })
        })
    })
}

pub fn linux_tools(env: Lookup) -> LinuxTools {
    let path = env("PATH").unwrap_or_default();
    let mut layers = vec![
        PathBuf::from("/usr/share/vulkan/implicit_layer.d"),
        PathBuf::from("/etc/vulkan/implicit_layer.d"),
    ];
    if let Some(home) = platform::home(env) {
        layers.push(home.join(".local/share/vulkan/implicit_layer.d"));
    }
    LinuxTools {
        wayland: env("WAYLAND_DISPLAY").is_some_and(|v| !v.is_empty()),
        gamemode: which("gamemoderun", path.as_ref()).is_some(),
        mangohud: which("mangohud", path.as_ref()).is_some() || has_mangohud_layer(&layers),
    }
}

fn without_bundle_variables(mut env: IndexMap<String, String>) -> IndexMap<String, String> {
    for name in BUNDLE_VARIABLES {
        env.shift_remove(name);
    }
    env
}

/// The environment of the user's session for programs outside the bundle (`xdg-open`).
pub fn host_environment() -> IndexMap<String, String> {
    without_bundle_variables(
        std::env::vars_os()
            .map(|(k, v)| {
                (
                    k.to_string_lossy().into_owned(),
                    v.to_string_lossy().into_owned(),
                )
            })
            .collect(),
    )
}

/// Hands `target` to the desktop's opener, which keeps running on its own.
fn open_with_desktop(target: &OsStr, is_url: bool) -> io::Result<()> {
    if cfg!(windows) {
        // `os.startfile`: the shell opens a folder, file or link itself (no helper program).
        let _ = is_url;
        return platform::shell_open(target);
    }
    let mut command = Command::new("xdg-open");
    command.arg(target).env_clear().envs(host_environment());
    command
        .stdin(Stdio::null())
        .stdout(Stdio::null())
        .stderr(Stdio::null())
        .spawn()
        .map(drop)
}

/// Opens a folder or file with the desktop's default program.
pub fn open_path(path: &Path) -> io::Result<()> {
    open_with_desktop(path.as_os_str(), false)
}

/// Opens a link in the default browser.
pub fn open_url(url: &str) -> io::Result<()> {
    open_with_desktop(OsStr::new(url), true)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::fs;

    const APPIMAGE: &str = "/games/spartanport.AppImage";

    struct Fixture {
        _temp: tempfile::TempDir,
        home: PathBuf,
        icon: PathBuf,
        data: PathBuf,
        entry: PathBuf,
    }

    fn fixture() -> Fixture {
        let temp = tempfile::tempdir().unwrap();
        let home = temp.path().to_path_buf();
        let icon = home.join("source.png");
        fs::write(&icon, b"png one").unwrap();
        let entry = home
            .join(".local")
            .join("share")
            .join("applications")
            .join("robot-vs-exmbo.desktop");
        Fixture {
            data: home.join("data"),
            _temp: temp,
            home,
            icon,
            entry,
        }
    }

    fn no_env(_: &str) -> Option<String> {
        None
    }

    fn env_with(name: &'static str, value: &'static str) -> impl Fn(&str) -> Option<String> {
        move |key| (key == name).then(|| value.to_string())
    }

    impl Fixture {
        fn applications(&self) -> PathBuf {
            self.entry.parent().unwrap().to_path_buf()
        }

        // The environment is ours, not the shell's: DESKTOPINTEGRATION in the real one must not
        // decide a test.
        fn integrate_with(
            &self,
            enabled: bool,
            appimage: Option<&str>,
            env: &dyn Fn(&str) -> Option<String>,
        ) -> Option<PathBuf> {
            integrate_desktop(
                enabled,
                appimage,
                &self.icon,
                &self.data,
                Some(&self.home),
                env,
            )
        }

        fn integrate(&self) -> Option<PathBuf> {
            self.integrate_with(true, Some(APPIMAGE), &no_env)
        }

        fn other_entry(&self, text: &str, name: &str) -> PathBuf {
            let path = self.applications().join(name);
            fs::create_dir_all(path.parent().unwrap()).unwrap();
            fs::write(
                &path,
                format!("[Desktop Entry]\nName=SanctuaryPort\n{text}"),
            )
            .unwrap();
            path
        }

        fn other_bytes(&self, content: &[u8], name: &str) -> PathBuf {
            let path = self.applications().join(name);
            fs::create_dir_all(path.parent().unwrap()).unwrap();
            fs::write(&path, content).unwrap();
            path
        }

        fn others(&self) -> Vec<PathBuf> {
            other_desktop_entries(&self.applications(), APPIMAGE)
        }
    }

    #[test]
    fn entry_names_the_appimage_the_icon_and_the_window_class() {
        let f = fixture();
        assert_eq!(f.integrate(), Some(f.entry.clone()));
        let text = fs::read_to_string(&f.entry).unwrap();
        assert!(text.contains(&format!("Exec=\"{APPIMAGE}\"")));
        assert!(text.contains(&format!(
            "Icon={}",
            f.data.join("robot-vs-exmbo.png").display()
        )));
        assert!(text.contains("StartupWMClass=robot-vs-exmbo"));
        assert_eq!(
            fs::read(f.data.join("robot-vs-exmbo.png")).unwrap(),
            b"png one"
        );
    }

    #[test]
    fn the_scheme_default_is_not_stolen_from_another_handler() {
        assert!(scheme_default_is_ours(""));
        assert!(scheme_default_is_ours(ENTRY_FILE));
        assert!(!scheme_default_is_ours("other.desktop"));
    }

    #[test]
    fn the_entry_text_is_exactly_the_menu_entry() {
        assert_eq!(
            desktop_entry("\"/a b\"", "icon.png", true),
            "[Desktop Entry]\nType=Application\nName=Robot vs exMBO\nExec=\"/a b\" %u\nIcon=icon.png\n\
             Terminal=false\nCategories=Game;\nMimeType=x-scheme-handler/exmbo;\n\
             StartupWMClass=robot-vs-exmbo\nX-SPARTAN-Integration=true\n"
        );
        assert!(!desktop_entry("x", "y", false).contains(DESKTOP_MARKER));
    }

    #[test]
    fn a_moved_appimage_or_a_new_icon_updates_the_entry() {
        let f = fixture();
        f.integrate();
        fs::write(&f.icon, b"png two").unwrap();
        f.integrate_with(true, Some("/elsewhere/spartanport.AppImage"), &no_env);
        assert!(fs::read_to_string(&f.entry)
            .unwrap()
            .contains("Exec=\"/elsewhere/spartanport.AppImage\""));
        assert_eq!(
            fs::read(f.data.join("robot-vs-exmbo.png")).unwrap(),
            b"png two"
        );
    }

    #[test]
    fn turning_it_off_removes_only_our_entry() {
        let f = fixture();
        f.integrate();
        f.integrate_with(false, Some(APPIMAGE), &no_env);
        assert!(!f.entry.exists());
        fs::write(&f.entry, "[Desktop Entry]\nName=made by hand\n").unwrap();
        f.integrate_with(false, Some(APPIMAGE), &no_env);
        assert!(f.entry.exists());
    }

    #[test]
    fn an_entry_made_by_hand_is_left_alone() {
        let f = fixture();
        fs::create_dir_all(f.applications()).unwrap();
        fs::write(&f.entry, "[Desktop Entry]\nName=made by hand\n").unwrap();
        assert_eq!(f.integrate(), None);
        assert_eq!(
            fs::read_to_string(&f.entry).unwrap(),
            "[Desktop Entry]\nName=made by hand\n"
        );
    }

    #[test]
    fn an_entry_of_another_tool_for_the_same_file_means_none_of_ours() {
        let f = fixture();
        for line in [
            format!("Exec=env DESKTOPINTEGRATION=1 {APPIMAGE}"),
            format!("Exec=\"{APPIMAGE}\" %U"),
            format!("TryExec={APPIMAGE}"),
        ] {
            let other = f.other_entry(&line, "gearlever.desktop");
            assert_eq!(f.integrate(), None, "{line}");
            assert!(!f.entry.exists());
            fs::remove_file(other).unwrap();
        }
    }

    #[test]
    fn our_entry_is_removed_once_another_tool_integrates_the_file() {
        let f = fixture();
        f.integrate();
        assert!(f.entry.exists());
        f.other_entry(
            &format!("Exec=env DESKTOPINTEGRATION=1 {APPIMAGE}"),
            "gearlever.desktop",
        );
        assert_eq!(f.integrate(), None);
        assert!(!f.entry.exists());
    }

    #[test]
    fn an_entry_for_another_file_does_not_count() {
        let f = fixture();
        f.other_entry("Exec=/games/elsewhere.AppImage", "gearlever.desktop");
        assert_eq!(f.integrate(), Some(f.entry.clone()));
    }

    #[test]
    fn a_foreign_file_with_an_old_entry_name_survives() {
        let f = fixture();
        let legacy = f.other_bytes(
            b"[Desktop Entry]\nType=Application\nName=made by hand\nExec=/games/other %u\n",
            "exmbo.desktop",
        );
        let legacy_upper = f.other_bytes(
            b"[Desktop Entry]\nType=Application\nName=also made by hand\n",
            "SanctuaryPort.desktop",
        );
        assert_eq!(f.integrate(), Some(f.entry.clone()));
        assert!(legacy.exists());
        assert!(legacy_upper.exists());
        // Turning the integration off keeps them too.
        f.integrate_with(false, Some(APPIMAGE), &no_env);
        assert!(legacy.exists());
        assert!(legacy_upper.exists());
    }

    #[test]
    fn turning_it_off_leaves_old_entries_alone() {
        let f = fixture();
        let legacy = f.other_bytes(
            format!("[Desktop Entry]\nName=SanctuaryPort\n{DESKTOP_MARKER}\n").as_bytes(),
            "SanctuaryPort.desktop",
        );
        f.integrate_with(false, Some(APPIMAGE), &no_env);
        assert!(legacy.exists());
    }

    #[test]
    fn an_old_entry_this_launcher_wrote_is_removed() {
        let f = fixture();
        let legacy = f.other_bytes(
            format!("[Desktop Entry]\nName=SanctuaryPort\n{DESKTOP_MARKER}\n").as_bytes(),
            "exmbo.desktop",
        );
        assert_eq!(f.integrate(), Some(f.entry.clone()));
        assert!(!legacy.exists());
    }

    #[test]
    fn the_variable_gear_lever_sets_skips_it_too() {
        let f = fixture();
        let env = env_with("DESKTOPINTEGRATION", "1");
        assert_eq!(f.integrate_with(true, Some(APPIMAGE), &env), None);
        assert!(!f.entry.exists());
    }

    #[test]
    fn an_empty_variable_does_not_count() {
        let f = fixture();
        let env = env_with("DESKTOPINTEGRATION", "");
        assert_eq!(
            f.integrate_with(true, Some(APPIMAGE), &env),
            Some(f.entry.clone())
        );
    }

    #[test]
    fn a_nul_byte_in_another_entry_is_ignored() {
        let f = fixture();
        for key in ["Exec", "TryExec"] {
            let broken = f.other_bytes(
                format!("[Desktop Entry]\n{key}=/games/\0spartanport.AppImage\n").as_bytes(),
                "broken.desktop",
            );
            assert_eq!(f.integrate(), Some(f.entry.clone()));
            assert!(f.others().is_empty());
            fs::remove_file(&f.entry).unwrap();
            fs::remove_file(broken).unwrap();
        }
    }

    #[test]
    fn a_broken_entry_does_not_hide_a_good_one() {
        let f = fixture();
        f.other_bytes(b"[Desktop Entry]\nExec=/a/\0b\n", "a-broken.desktop");
        let good = f.other_entry(
            &format!("Exec=env DESKTOPINTEGRATION=1 {APPIMAGE}"),
            "z-good.desktop",
        );
        assert_eq!(f.others(), vec![good]);
        assert_eq!(f.integrate(), None);
    }

    #[test]
    fn entries_that_are_not_text_or_not_files_are_ignored() {
        let f = fixture();
        f.other_bytes(b"\xff\xfe\x00\x80Exec=\xff", "binary.desktop");
        f.other_bytes(b"", "empty.desktop");
        fs::create_dir(f.applications().join("folder.desktop")).unwrap();
        assert_eq!(f.integrate(), Some(f.entry.clone()));
    }

    #[cfg(unix)]
    #[test]
    fn a_dangling_symlink_entry_is_ignored() {
        let f = fixture();
        fs::create_dir_all(f.applications()).unwrap();
        std::os::unix::fs::symlink(
            f.home.join("nowhere"),
            f.applications().join("dangling.desktop"),
        )
        .unwrap();
        assert_eq!(f.integrate(), Some(f.entry.clone()));
    }

    #[test]
    fn lines_that_do_not_parse_are_ignored() {
        let f = fixture();
        for line in [
            "Exec=\"/games/spartanport.AppImage",
            "Exec=",
            "Exec=env",
            "Exec=env A=1 B=2",
            "Exec",
            "TryExec=   ",
            "Exec='unbalanced",
            "Exec=%U",
        ] {
            f.other_entry(line, "odd.desktop");
            assert!(f.others().is_empty(), "{line}");
        }
        assert_eq!(f.integrate(), Some(f.entry.clone()));
    }

    #[test]
    fn a_path_with_spaces_counts() {
        let f = fixture();
        let real = f.home.join("My Games/spartanport.AppImage");
        fs::create_dir_all(real.parent().unwrap()).unwrap();
        fs::write(&real, b"x").unwrap();
        f.other_entry(
            &format!("Exec=env DESKTOPINTEGRATION=1 \"{}\" %U", real.display()),
            "spaces.desktop",
        );
        let appimage = real.to_string_lossy().into_owned();
        assert_eq!(f.integrate_with(true, Some(&appimage), &no_env), None);
    }

    #[cfg(unix)]
    #[test]
    fn a_symlink_to_the_file_counts() {
        let f = fixture();
        let real = f.home.join("My Games/spartanport.AppImage");
        fs::create_dir_all(real.parent().unwrap()).unwrap();
        fs::write(&real, b"x").unwrap();
        let link = f.home.join("link.AppImage");
        std::os::unix::fs::symlink(&real, &link).unwrap();
        f.other_entry(
            &format!("Exec=env DESKTOPINTEGRATION=1 \"{}\" %U", real.display()),
            "spaces.desktop",
        );
        let real = real.to_string_lossy().into_owned();
        let link = link.to_string_lossy().into_owned();
        assert_eq!(f.integrate_with(true, Some(&real), &no_env), None);
        assert_eq!(f.integrate_with(true, Some(&link), &no_env), None);
    }

    #[test]
    fn our_own_entry_never_counts_as_another_tool() {
        let f = fixture();
        f.integrate();
        assert!(f.others().is_empty());
        assert_eq!(f.integrate(), Some(f.entry.clone()));
    }

    #[test]
    fn a_missing_applications_folder_means_no_other_tool() {
        let f = fixture();
        assert!(other_desktop_entries(&f.home.join("nowhere"), APPIMAGE).is_empty());
        assert!(!integrated_by_other_tool(
            &f.home.join("nowhere"),
            APPIMAGE,
            &no_env
        ));
    }

    #[test]
    fn our_entry_survives_a_broken_neighbour_across_starts() {
        let f = fixture();
        f.other_bytes(b"[Desktop Entry]\nExec=/a/\0b\n", "broken.desktop");
        for _ in 0..3 {
            assert_eq!(f.integrate(), Some(f.entry.clone()));
        }
        assert!(fs::read_to_string(&f.entry)
            .unwrap()
            .contains(DESKTOP_MARKER));
    }

    #[test]
    fn without_an_appimage_nothing_is_written() {
        let f = fixture();
        assert_eq!(f.integrate_with(true, None, &no_env), None);
        assert!(!f.entry.exists());
    }

    // ---- The shortcut button ----------------------------------------------------------------

    struct Click {
        f: Fixture,
        desktop: PathBuf,
    }

    fn click_fixture() -> Click {
        let f = fixture();
        let desktop = f.home.join("Desktop");
        Click { f, desktop }
    }

    impl Click {
        fn click_with(&self, env: &dyn Fn(&str) -> Option<String>) -> Vec<String> {
            write_linux_shortcut(
                &format!("\"{APPIMAGE}\""),
                APPIMAGE,
                &self.f.icon,
                &self.desktop,
                Some(&self.f.home),
                env,
            )
            .unwrap()
        }
        fn click(&self) -> Vec<String> {
            self.click_with(&no_env)
        }
        fn menu(&self) -> PathBuf {
            self.f.entry.clone()
        }
        fn on_desktop(&self) -> PathBuf {
            self.desktop.join("robot-vs-exmbo.desktop")
        }
    }

    fn shown(path: &Path) -> String {
        path.to_string_lossy().into_owned()
    }

    #[test]
    fn it_makes_the_menu_entry_and_the_desktop_one_again_after_they_are_deleted() {
        let c = click_fixture();
        fs::create_dir(&c.desktop).unwrap();
        for _ in 0..2 {
            assert_eq!(c.click(), vec![shown(&c.menu()), shown(&c.on_desktop())]);
            fs::remove_dir_all(c.f.applications()).unwrap();
            fs::remove_file(c.on_desktop()).unwrap();
        }
        assert!(c
            .f
            .home
            .join(".local")
            .join("share")
            .join("icons")
            .join("robot-vs-exmbo.png")
            .is_file());
    }

    #[test]
    fn the_desktop_folder_is_not_made_when_it_does_not_exist() {
        let c = click_fixture();
        assert_eq!(c.click(), vec![shown(&c.menu())]);
        assert!(!c.desktop.exists());
    }

    #[test]
    fn another_tools_entry_keeps_the_menu_free_of_a_duplicate() {
        let c = click_fixture();
        c.f.other_entry(
            &format!("Exec=env DESKTOPINTEGRATION=1 {APPIMAGE}"),
            "tool.desktop",
        );
        fs::create_dir(&c.desktop).unwrap();
        assert_eq!(c.click(), vec![shown(&c.on_desktop())]);
        assert!(!c.menu().exists());
    }

    #[test]
    fn a_broken_entry_of_another_program_does_not_stop_the_button() {
        let c = click_fixture();
        c.f.other_bytes(b"[Desktop Entry]\nExec=/a/\0b\n", "broken.desktop");
        fs::create_dir(&c.desktop).unwrap();
        assert_eq!(c.click(), vec![shown(&c.menu()), shown(&c.on_desktop())]);
    }

    #[test]
    fn the_files_run_the_appimage_with_its_icon() {
        let c = click_fixture();
        fs::create_dir(&c.desktop).unwrap();
        let icon =
            c.f.home
                .join(".local")
                .join("share")
                .join("icons")
                .join("robot-vs-exmbo.png");
        for path in c.click() {
            let text = fs::read_to_string(path).unwrap();
            assert!(text.contains(&format!("Exec=\"{APPIMAGE}\"")));
            assert!(text.contains(&format!("Icon={}", icon.display())));
            assert!(text.contains("StartupWMClass=robot-vs-exmbo"));
            assert!(!text.contains(DESKTOP_MARKER));
        }
    }

    #[cfg(unix)]
    #[test]
    fn the_files_are_executable() {
        use std::os::unix::fs::PermissionsExt;
        let c = click_fixture();
        fs::create_dir(&c.desktop).unwrap();
        for path in c.click() {
            let mode = fs::metadata(path).unwrap().permissions().mode();
            assert_eq!(mode & 0o777, 0o755);
        }
    }

    #[test]
    fn a_missing_icon_falls_back_to_the_theme_name() {
        let c = click_fixture();
        fs::remove_file(&c.f.icon).unwrap();
        let created = c.click();
        assert!(fs::read_to_string(&created[0])
            .unwrap()
            .contains("Icon=robot-vs-exmbo\n"));
    }

    #[test]
    fn clicking_again_rewrites_the_same_files() {
        let c = click_fixture();
        fs::create_dir(&c.desktop).unwrap();
        let first = c.click();
        assert_eq!(c.click(), first);
    }

    #[test]
    fn the_environment_variable_of_gear_lever_does_the_same() {
        let c = click_fixture();
        let env = env_with("DESKTOPINTEGRATION", "1");
        fs::create_dir(&c.desktop).unwrap();
        assert_eq!(c.click_with(&env), vec![shown(&c.on_desktop())]);
        assert!(!c.menu().exists());
    }

    // ---- Tools, the host environment and the Windows shortcut --------------------------------

    #[test]
    fn the_host_environment_drops_the_bundles_variables() {
        let env: IndexMap<String, String> = [
            ("LD_LIBRARY_PATH", "/tmp/.mount_x/usr/lib"),
            ("PYTHONHOME", "/p"),
            ("PYTHONPATH", "/p"),
            ("TCL_LIBRARY", "/t"),
            ("TK_LIBRARY", "/t"),
            ("HOME", "/h"),
        ]
        .into_iter()
        .map(|(k, v)| (k.to_string(), v.to_string()))
        .collect();
        let kept = without_bundle_variables(env);
        assert_eq!(kept.keys().collect::<Vec<_>>(), ["HOME"]);
    }

    #[test]
    fn mangohud_is_found_by_its_vulkan_layer_file() {
        let f = fixture();
        let layers = f.home.join("implicit_layer.d");
        fs::create_dir(&layers).unwrap();
        assert!(!has_mangohud_layer(std::slice::from_ref(&layers)));
        fs::write(layers.join("VkLayer_MESA_overlay.json"), b"{}").unwrap();
        assert!(!has_mangohud_layer(std::slice::from_ref(&layers)));
        fs::write(layers.join("MangoHud.json"), b"{}").unwrap();
        assert!(has_mangohud_layer(&[f.home.join("nowhere"), layers]));
    }

    #[test]
    fn the_shortcut_takes_the_ports_icon_file_when_there_is_one() {
        // The user's screenshot: the shortcut of a launcher without an embedded icon showed the
        // generic window. The Python (from source) points it at `launcher/robot-vs-exmbo.ico` (R92).
        let dir = tempfile::tempdir().unwrap();
        let exe = dir.path().join("exMBO-Launcher.exe");
        let ico = dir.path().join("launcher").join("robot-vs-exmbo.ico");
        assert_eq!(shortcut_icon(dir.path(), &exe), exe.display().to_string());
        fs::create_dir_all(ico.parent().unwrap()).unwrap();
        fs::write(&ico, b"ico").unwrap();
        assert_eq!(shortcut_icon(dir.path(), &exe), ico.display().to_string());
    }

    #[test]
    fn the_shortcut_is_a_shell_link_written_without_a_script() {
        // VirusTotal flagged the zip (Trojan-Dropper.JS / Script.Trojan) for the PowerShell
        // WScript.Shell one-liner that made this shortcut; the link file is now written directly.
        let dir = tempfile::tempdir().unwrap();
        let exe = dir.path().join("exMBO-Launcher.exe");
        fs::write(&exe, b"MZ").unwrap();
        let lnk = dir.path().join("Robot vs exMBO.lnk");
        write_shortcut(&lnk, dir.path(), &exe).unwrap();
        let bytes = fs::read(&lnk).unwrap();
        // ShellLinkHeader: size 0x4C and the shell link CLSID.
        assert_eq!(&bytes[..4], &[0x4c, 0, 0, 0]);
        assert_eq!(&bytes[4..8], &[0x01, 0x14, 0x02, 0x00]);
        // The target and the working folder, as the UTF-16 strings the link holds.
        assert_eq!(link_target(&bytes), Some(exe.display().to_string()));
        let folder: Vec<u8> = dir
            .path()
            .display()
            .to_string()
            .encode_utf16()
            .flat_map(u16::to_le_bytes)
            .collect();
        assert!(bytes.windows(folder.len()).any(|w| w == folder.as_slice()));
    }

    #[test]
    fn an_old_desktop_shortcut_is_updated_in_place() {
        let dir = tempfile::tempdir().unwrap();
        let port = dir.path().join("Robot-vs-exMBO");
        fs::create_dir_all(&port).unwrap();
        let old = port.join("Robot-vs-exMBO.exe");
        fs::write(&old, b"MZ").unwrap();
        let new = port.join("exMBO-Launcher.exe");
        fs::write(&new, b"MZ").unwrap();
        let desktop = dir.path().join("Desktop");
        fs::create_dir(&desktop).unwrap();
        let lnk = desktop.join("Robot vs exMBO.lnk");
        write_shortcut(&lnk, &port, &old).unwrap();
        assert_eq!(migrate_shortcuts_in(&desktop, &port, &new, 0).unwrap(), 1);
        assert_eq!(
            link_target(&fs::read(&lnk).unwrap()),
            Some(new.display().to_string())
        );
        // The old executable is kept: only the link changes.
        assert!(old.exists());
    }

    #[test]
    fn an_old_play_shortcut_keeps_direct_start() {
        let dir = tempfile::tempdir().unwrap();
        let port = dir.path().join("Robot-vs-exMBO");
        fs::create_dir_all(&port).unwrap();
        let play = port.join("Play Robot vs exMBO.exe");
        fs::write(&play, b"MZ").unwrap();
        let new = port.join("exMBO-Launcher.exe");
        fs::write(&new, b"MZ").unwrap();
        let desktop = dir.path().join("Desktop");
        fs::create_dir(&desktop).unwrap();
        let lnk = desktop.join("Play Robot vs exMBO.lnk");
        write_shortcut(&lnk, &port, &play).unwrap();
        assert_eq!(migrate_shortcuts_in(&desktop, &port, &new, 0).unwrap(), 1);
        let bytes = fs::read(&lnk).unwrap();
        assert_eq!(link_target(&bytes), Some(new.display().to_string()));
        let arguments: Vec<u8> = "--play".encode_utf16().flat_map(u16::to_le_bytes).collect();
        assert!(bytes
            .windows(arguments.len())
            .any(|window| window == arguments.as_slice()));
    }

    #[cfg(unix)]
    #[test]
    fn writing_a_shortcut_does_not_follow_a_symlink_at_its_name() {
        use std::os::unix::fs::symlink;
        let dir = tempfile::tempdir().unwrap();
        let exe = dir.path().join("exMBO-Launcher.exe");
        fs::write(&exe, b"MZ").unwrap();
        let victim = dir.path().join("victim.txt");
        fs::write(&victim, b"keep").unwrap();
        let lnk = dir.path().join("Shortcut.lnk");
        symlink(&victim, &lnk).unwrap();
        write_shortcut(&lnk, dir.path(), &exe).unwrap();
        assert_eq!(fs::read(&victim).unwrap(), b"keep");
        assert!(!fs::symlink_metadata(&lnk).unwrap().file_type().is_symlink());
        assert_eq!(
            link_target(&fs::read(&lnk).unwrap()),
            Some(exe.display().to_string())
        );
    }

    #[cfg(unix)]
    #[test]
    fn a_fifo_shortcut_is_not_opened() {
        use std::ffi::CString;
        use std::os::unix::ffi::OsStrExt;
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("pipe.lnk");
        let name = CString::new(path.as_os_str().as_bytes()).unwrap();
        assert_eq!(unsafe { nix::libc::mkfifo(name.as_ptr(), 0o600) }, 0);
        assert!(read_shortcut(&path).is_none());
    }

    #[test]
    fn an_oversized_shortcut_is_skipped_and_the_scan_continues() {
        let dir = tempfile::tempdir().unwrap();
        let port = dir.path().join("Robot-vs-exMBO");
        fs::create_dir_all(&port).unwrap();
        let old = port.join("Robot-vs-exMBO.exe");
        fs::write(&old, b"MZ").unwrap();
        let new = port.join("exMBO-Launcher.exe");
        fs::write(&new, b"MZ").unwrap();
        let desktop = dir.path().join("Desktop");
        fs::create_dir(&desktop).unwrap();
        let big = desktop.join("Big.lnk");
        write_shortcut(&big, &port, &old).unwrap();
        let mut bytes = fs::read(&big).unwrap();
        bytes.resize(MAX_SHORTCUT_BYTES as usize + 1, 0);
        fs::write(&big, bytes).unwrap();
        let good = desktop.join("Good.lnk");
        write_shortcut(&good, &port, &old).unwrap();
        assert_eq!(migrate_shortcuts_in(&desktop, &port, &new, 0).unwrap(), 1);
        assert_eq!(
            link_target(&fs::read(&good).unwrap()),
            Some(new.display().to_string())
        );
        assert_eq!(
            link_target(&fs::read(&big).unwrap()),
            Some(old.display().to_string())
        );
    }

    #[cfg(unix)]
    #[test]
    fn an_unwritable_shortcut_does_not_stop_the_scan() {
        use std::os::unix::fs::PermissionsExt;
        // root can write a 0444 file; the scan's error path needs an unprivileged user.
        if nix::unistd::geteuid().is_root() {
            return;
        }
        let dir = tempfile::tempdir().unwrap();
        let port = dir.path().join("Robot-vs-exMBO");
        fs::create_dir_all(&port).unwrap();
        let old = port.join("Robot-vs-exMBO.exe");
        fs::write(&old, b"MZ").unwrap();
        let new = port.join("exMBO-Launcher.exe");
        fs::write(&new, b"MZ").unwrap();
        let desktop = dir.path().join("Desktop");
        fs::create_dir(&desktop).unwrap();
        let locked = desktop.join("Locked.lnk");
        write_shortcut(&locked, &port, &old).unwrap();
        fs::set_permissions(&locked, fs::Permissions::from_mode(0o444)).unwrap();
        let good = desktop.join("Good.lnk");
        write_shortcut(&good, &port, &old).unwrap();
        assert_eq!(migrate_shortcuts_in(&desktop, &port, &new, 0).unwrap(), 1);
        assert_eq!(
            link_target(&fs::read(&good).unwrap()),
            Some(new.display().to_string())
        );
        assert_eq!(
            link_target(&fs::read(&locked).unwrap()),
            Some(old.display().to_string())
        );
    }

    #[test]
    fn a_shortcut_to_another_folder_is_left_alone() {
        let dir = tempfile::tempdir().unwrap();
        let port = dir.path().join("Robot-vs-exMBO");
        let other = dir.path().join("Other");
        fs::create_dir_all(&port).unwrap();
        fs::create_dir_all(&other).unwrap();
        let new = port.join("exMBO-Launcher.exe");
        fs::write(&new, b"MZ").unwrap();
        let elsewhere = other.join("Robot-vs-exMBO.exe");
        fs::write(&elsewhere, b"MZ").unwrap();
        let desktop = dir.path().join("Desktop");
        fs::create_dir(&desktop).unwrap();
        let lnk = desktop.join("Another game.lnk");
        write_shortcut(&lnk, &other, &elsewhere).unwrap();
        assert_eq!(migrate_shortcuts_in(&desktop, &port, &new, 0).unwrap(), 0);
        assert_eq!(
            link_target(&fs::read(&lnk).unwrap()),
            Some(elsewhere.display().to_string())
        );
    }
}
