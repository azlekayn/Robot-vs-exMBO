//! Internet room codes: generation, normalization and the launcher's host codes file.
//!
//! The server accepts the new 12-character Crockford code (57 bits, grouped `XXXX-XXXX-XXXX`) and
//! the old 16-character RFC 4648 base32 code (80 bits, `A-Z2-7`, grouped `XXXX-XXXX-XXXX-XXXX`).
//! Room codes are not passwords: anyone who reaches the server with the code shares the lobby, so
//! the launcher treats the file as a secret and never passes a code in argv or writes it to a log.
//!
//! The host codes file is the launcher's private contract with the server:
//!
//! - POSIX: opened with `O_NOFOLLOW|O_NONBLOCK`, then `fstat`ed; it must be a regular file,
//!   owned by the effective uid, with no group/other permission bits. The launcher writes
//!   exactly `0600` and reads only exactly `0600`; the server refuses any group/other bits.
//! - Windows: created with the token user's protected owner-only DACL from
//!   `gpu/bbnet/server/platform.cpp` (`O:<token user>D:PAI(A;;FA;;;<token user>)`) at
//!   `CREATE_NEW` time. Reads reject reparse points and non-disk files, and verify the owner and
//!   protected one-entry DACL. The check accepts the token user or the token's default owner, so
//!   an elevated administrator token and Wine agree with the creator.
//! - The file lives under `Paths::secret_dir`, not the port folder: on Windows that is
//!   `%LOCALAPPDATA%\Robot-vs-exMBO`, so a portable install on FAT32/exFAT cannot silently lose
//!   the ACL. The first read migrates a code from the old `<data dir>/gvnet/room-codes` path.
//!
//! The launcher keeps generating codes itself and passes `--room-codes-file`; it never uses
//! `--room-code` (visible in `ps`) or `--generate-room-code`/`--room-code-out`.

use std::fs;
use std::io::{self, Read, Write};
use std::path::{Path, PathBuf};

use ring::rand::{SecureRandom, SystemRandom};

use crate::core::paths::Paths;

/// The server's old base32 alphabet (`gvnet_server.cpp`, `kBase32Alphabet`): 16-character codes.
pub const ALPHABET: &[u8; 32] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";
/// Crockford base32 for the 12-character short code and the invite payload: no I, L, O or U.
pub const SHORT_ALPHABET: &[u8; 32] = b"0123456789ABCDEFGHJKMNPQRSTVWXYZ";
/// The old internet code: 80 bits = 10 bytes = 16 base32 characters. Still accepted forever.
pub const CODE_CHARS: usize = 16;
/// The short internet code: 57 bits in 12 base32 characters, with the top 3 of its 60 bits zero.
pub const SHORT_CODE_CHARS: usize = 12;
/// The entropy carried by a short room code (and by an invite's room field).
pub const SHORT_CODE_BITS: usize = 57;
/// The display group size.
pub const GROUP_CHARS: usize = 4;
/// The server's maximum lobby-code length.
const MAX_CODE_CHARS: usize = 64;
/// The codes file is one small line; anything larger is not ours.
const MAX_FILE_BYTES: u64 = 4096;

/// A normalized room code (upper-case `[A-Z0-9]`, no dashes or spaces).
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct RoomCode(String);

impl RoomCode {
    /// Generate 57 bits from the OS CSPRNG as a new 12-character room code. The top 3 bits of
    /// the 60-bit representation stay zero, so `short_bits` is exactly the 57-bit secret.
    pub fn generate() -> Result<RoomCode, String> {
        let mut bytes = [0u8; 8];
        SystemRandom::new()
            .fill(&mut bytes)
            .map_err(|_| "the OS CSPRNG could not generate a room code".to_string())?;
        let bits = u64::from_le_bytes(bytes) & ((1u64 << SHORT_CODE_BITS) - 1);
        Ok(RoomCode(encode_short(bits)))
    }

    /// Parse user input for an internet room code: case-insensitive, dashes and spaces ignored,
    /// either the new 12-character Crockford short code (O→0, I/L→1, U→V) or the old
    /// 16-character base32 code (`A-Z2-7`).
    pub fn parse(input: &str) -> Result<RoomCode, String> {
        let code = normalize(input).ok_or_else(|| {
            "a room code may contain only letters, digits, dashes and spaces".to_string()
        })?;
        let parsed = match code.len() {
            SHORT_CODE_CHARS => map_short(&code),
            16 => code,
            _ => return Err("an internet room code is 12 or 16 characters (A-Z, 0-9)".to_string()),
        };
        if !is_strong(&parsed) {
            return Err("an internet room code is 12 or 16 characters (A-Z, 0-9)".to_string());
        }
        Ok(RoomCode(parsed))
    }

    pub fn canonical(&self) -> &str {
        &self.0
    }

    /// Whether this is the new 12-character short format (the only one an invite can carry).
    pub fn is_short(&self) -> bool {
        self.0.len() == SHORT_CODE_CHARS
    }

    /// The 57-bit secret when this is a canonical short code (top 3 of 60 bits zero).
    pub fn short_bits(&self) -> Option<u64> {
        if !self.is_short() {
            return None;
        }
        let mut bits = 0u64;
        for byte in self.0.bytes() {
            bits = (bits << 5) | u64::from(short_value(byte)?);
        }
        (bits >> SHORT_CODE_BITS == 0).then_some(bits)
    }

    /// Rebuild a canonical 12-character code from its 57-bit secret.
    pub fn from_short_bits(bits: u64) -> Option<RoomCode> {
        (bits >> SHORT_CODE_BITS == 0).then(|| RoomCode(encode_short(bits)))
    }

    /// The grouped form shown to the host and typed by guests.
    pub fn display(&self) -> String {
        format_code(&self.0)
    }

    /// The code as the server's `NormalizeCode` returns it (also for legacy short LAN labels).
    pub fn normalized(input: &str) -> Option<String> {
        normalize(input)
    }
}

impl std::fmt::Display for RoomCode {
    fn fmt(&self, formatter: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        formatter.write_str(&self.0)
    }
}

/// The server's normalization: remove `-`, spaces, tabs, CR and LF; accept only ASCII
/// alphanumerics; upper-case; at most 64 characters. `Some("")` is the public lobby. `None` means
/// an invalid character (the server rejects the sign-in with `InvalidInput`).
pub fn normalize(input: &str) -> Option<String> {
    let mut out = String::with_capacity(input.len());
    for ch in input.chars() {
        if matches!(ch, '-' | ' ' | '\t' | '\r' | '\n') {
            continue;
        }
        if !ch.is_ascii_alphanumeric() {
            return None;
        }
        out.push(ch.to_ascii_uppercase());
        if out.len() > MAX_CODE_CHARS {
            return None;
        }
    }
    Some(out)
}

/// Whether a normalized code is one of the server's strong internet formats: the new 12-char
/// 57-bit Crockford code or the old 16-char 80-bit `A-Z2-7` code. The server also refuses a code
/// made of one repeated character (its generator never makes one), so typing `000000000000` does
/// not look complete only to be rejected at login.
pub fn is_strong(code: &str) -> bool {
    let well_formed = match code.len() {
        SHORT_CODE_CHARS => code.bytes().all(|byte| short_value(byte).is_some()),
        CODE_CHARS => code
            .bytes()
            .all(|byte| matches!(byte, b'A'..=b'Z' | b'2'..=b'7')),
        _ => false,
    };
    well_formed && !is_all_same(code)
}

/// A non-empty code whose every character is identical (trivially guessable).
fn is_all_same(code: &str) -> bool {
    let mut bytes = code.bytes();
    let Some(first) = bytes.next() else {
        return true;
    };
    bytes.all(|byte| byte == first)
}

/// The Crockford value of one canonical byte.
fn short_value(byte: u8) -> Option<u8> {
    SHORT_ALPHABET
        .iter()
        .position(|x| *x == byte)
        .map(|x| x as u8)
}

/// Map the visually ambiguous letters a player may type for a short code: O→0, I/L→1, U→V.
pub fn map_short_lookalikes(code: &str) -> String {
    map_short(code)
}

fn map_short(code: &str) -> String {
    code.chars()
        .map(|ch| match ch {
            'O' => '0',
            'I' | 'L' => '1',
            'U' => 'V',
            other => other,
        })
        .collect()
}

/// Group a normalized code `XXXX-XXXX-XXXX-XXXX` for display.
pub fn format_code(code: &str) -> String {
    let mut out = String::with_capacity(code.len() + code.len() / GROUP_CHARS);
    for (index, ch) in code.chars().enumerate() {
        if index > 0 && index % GROUP_CHARS == 0 {
            out.push('-');
        }
        out.push(ch);
    }
    out
}

/// Encode exactly 10 bytes as the server's old 16-character base32 string (tests only; the
/// launcher now generates the 12-character short code).
#[cfg(test)]
fn encode(bytes: &[u8; 10]) -> String {
    let mut out = String::with_capacity(CODE_CHARS);
    let mut buffer = 0u32;
    let mut bits = 0u32;
    for byte in bytes {
        buffer = (buffer << 8) | u32::from(*byte);
        bits += 8;
        while bits >= 5 {
            bits -= 5;
            out.push(ALPHABET[((buffer >> bits) & 0x1f) as usize] as char);
        }
    }
    debug_assert_eq!(out.len(), CODE_CHARS);
    out
}

/// Encode a 57-bit secret as 12 Crockford characters, the top 3 of the 60 bits zero.
fn encode_short(bits: u64) -> String {
    let mut out = String::with_capacity(SHORT_CODE_CHARS);
    for index in 0..SHORT_CODE_CHARS {
        let shift = 60 - 5 * (index + 1);
        out.push(SHORT_ALPHABET[((bits >> shift) & 0x1f) as usize] as char);
    }
    out
}

/// The launcher's host codes file, under the per-user secret folder. One code per line, 0600.
pub fn host_codes_path(paths: &Paths) -> PathBuf {
    paths.secret_dir().join("gvnet").join("room-codes")
}

/// Read one owner-only codes file. A symlink, a non-regular file, another owner, a mode other
/// than exactly 0600, or a malformed/weak first code is an error (never silently replaced).
/// `legacy` is the one-time old-path read: on Wine or a volume without persistent ACLs the
/// regular-file/reparse checks are the trust boundary, because the move must not strand a code.
fn read_code_file(path: &Path, legacy: bool) -> Result<Option<RoomCode>, String> {
    let file = match open_secret(path) {
        Ok(file) => file,
        Err(error) if error.kind() == io::ErrorKind::NotFound => return Ok(None),
        Err(error) => return Err(format!("{}: {error}", path.display())),
    };
    let metadata = file
        .metadata()
        .map_err(|error| format!("{}: {error}", path.display()))?;
    if !metadata.is_file() {
        return Err(format!("{}: not a regular file", path.display()));
    }
    let trust = check_owner_and_mode(&file, &metadata, path, legacy)?;
    if trust == crate::core::secure_file::Trust::Tightened {
        eprintln!(
            "warning: {} was group-readable; it was tightened to 0600. Rotate your room code if it was shared.",
            path.display()
        );
    }
    let mut text = String::new();
    file.take(MAX_FILE_BYTES + 1)
        .read_to_string(&mut text)
        .map_err(|error| format!("{}: {error}", path.display()))?;
    if text.len() as u64 > MAX_FILE_BYTES {
        return Err(format!("{}: too large", path.display()));
    }
    for line in text.lines() {
        let line = line.trim_matches([' ', '\t', '\r']);
        if line.is_empty() || line.starts_with('#') {
            continue;
        }
        let code =
            normalize(line).ok_or_else(|| format!("{}: invalid room code", path.display()))?;
        if !is_strong(&code) {
            return Err(format!(
                "{}: not a strong internet room code (12 or 16 characters)",
                path.display()
            ));
        }
        return Ok(Some(RoomCode(code)));
    }
    Err(format!("{}: no room code", path.display()))
}

/// Move a code written by an older launcher from `<data dir>/gvnet/room-codes` to the per-user
/// secret folder. The old file is checked (strictly on a native persistent-ACL volume, relaxed
/// only for a FAT32/exFAT stick or Wine's synthetic DACL) before its code is trusted; the new
/// file is written first, so a failure leaves the old code in place. A failure to delete the old
/// file is not fatal: the next read uses the new file. If both files exist the new one wins and
/// the old one is left alone.
pub fn migrate_legacy_host_code(paths: &Paths) -> Result<(), String> {
    paths.validate_secret_dir()?;
    let new = host_codes_path(paths);
    let legacy = paths.legacy_room_codes_path();
    if new == legacy || new.exists() {
        return Ok(());
    }
    let Some(code) = read_code_file(&legacy, true).map_err(|error| {
        format!(
            "{error}; legacy room-code recovery: move {} to the per-user secret folder, or delete it and let the launcher generate a new code",
            legacy.display()
        )
    })? else {
        return Ok(());
    };
    write_host_code(paths, &code)?;
    if let Err(error) = fs::remove_file(&legacy) {
        eprintln!(
            "warning: migrated the legacy room code but could not remove {}: {error}",
            legacy.display()
        );
    }
    Ok(())
}

/// Read the host code if the file exists, migrating an old-path code once.
pub fn read_host_code(paths: &Paths) -> Result<Option<RoomCode>, String> {
    paths.validate_secret_dir()?;
    migrate_legacy_host_code(paths)?;
    let path = host_codes_path(paths);
    if let Some(parent) = path.parent().filter(|parent| parent.is_dir()) {
        // Patch 11 left 0750 folders; tighten before trusting/reading the code.
        ensure_private_directory(parent)?;
    }
    read_code_file(&path, false)
}

/// The host's code, generated and written on first use and kept across launcher runs. A lock
/// serializes first runs so two launchers cannot each generate and return a different code.
pub fn ensure_host_code(paths: &Paths) -> Result<RoomCode, String> {
    paths.validate_secret_dir()?;
    let _lock = host_code_lock(paths)?;
    if let Some(code) = read_host_code(paths)? {
        return Ok(code);
    }
    let code = RoomCode::generate()?;
    write_host_code(paths, &code)?;
    read_host_code(paths)?.ok_or_else(|| {
        format!(
            "{}: the room code was written but cannot be read back",
            host_codes_path(paths).display()
        )
    })
}

/// Rotate the host code. The old code stops being valid at the next server start; the caller
/// must restart the server (the Network page's Restart) for the in-memory registry to change.
pub fn regenerate_host_code(paths: &Paths) -> Result<RoomCode, String> {
    paths.validate_secret_dir()?;
    let _lock = host_code_lock(paths)?;
    let code = RoomCode::generate()?;
    write_host_code(paths, &code)?;
    read_host_code(paths)?.ok_or_else(|| {
        format!(
            "{}: the rotated room code was written but cannot be read back",
            host_codes_path(paths).display()
        )
    })
}

/// Serialize first-run creation and rotation. The lock is on a sibling file; the OS releases it
/// when the process exits, so a crash cannot leave a stale lock.
fn host_code_lock(paths: &Paths) -> Result<fs::File, String> {
    use std::time::{Duration, Instant};

    use fs2::FileExt;

    let path = host_codes_path(paths);
    let parent = path
        .parent()
        .ok_or_else(|| "the room-code file has no folder".to_string())?;
    fs::create_dir_all(parent).map_err(|error| format!("{}: {error}", parent.display()))?;
    ensure_private_directory(parent)?;
    let lock_path = parent.join("room-codes.lock");
    #[cfg(unix)]
    let lock = {
        use std::os::unix::fs::OpenOptionsExt;
        let mut create = fs::OpenOptions::new();
        create
            .create_new(true)
            .read(true)
            .write(true)
            .mode(0o600)
            .custom_flags(nix::libc::O_NOFOLLOW | nix::libc::O_CLOEXEC);
        match create.open(&lock_path) {
            Ok(file) => file,
            Err(error) if error.kind() == io::ErrorKind::AlreadyExists => {
                let mut open = fs::OpenOptions::new();
                open.read(true)
                    .write(true)
                    .custom_flags(nix::libc::O_NOFOLLOW | nix::libc::O_CLOEXEC);
                open.open(&lock_path)
                    .map_err(|error| format!("{}: {error}", lock_path.display()))?
            }
            Err(error) => {
                return Err(format!("{}: {error}", lock_path.display()));
            }
        }
    };
    #[cfg(windows)]
    let lock = crate::core::secure_file::open_or_create_lock(&lock_path)
        .map_err(|error| format!("{}: {error}", lock_path.display()))?;
    let deadline = Instant::now() + Duration::from_secs(10);
    loop {
        match lock.try_lock_exclusive() {
            Ok(()) => return Ok(lock),
            Err(error) if error.kind() == io::ErrorKind::WouldBlock => {
                if Instant::now() >= deadline {
                    return Err(format!(
                        "{}: another launcher is creating the room code; try again",
                        lock_path.display()
                    ));
                }
                std::thread::sleep(Duration::from_millis(100));
            }
            Err(error) => return Err(format!("{}: {error}", lock_path.display())),
        }
    }
}

/// Write the code atomically with mode 0600: a random exclusive temp in the same folder, sync,
/// then rename. The code never appears in a command line or the log.
pub fn write_host_code(paths: &Paths, code: &RoomCode) -> Result<(), String> {
    paths.validate_secret_dir()?;
    let path = host_codes_path(paths);
    let parent = path
        .parent()
        .ok_or_else(|| "the room-code file has no folder".to_string())?;
    fs::create_dir_all(parent).map_err(|error| format!("{}: {error}", parent.display()))?;
    paths.validate_secret_dir()?;
    ensure_private_directory(parent)?;
    let mut body = Vec::with_capacity(code.canonical().len() + 1);
    body.extend_from_slice(code.canonical().as_bytes());
    body.push(b'\n');
    write_secret_file(parent, &path, &body)
}

fn ensure_private_directory(parent: &Path) -> Result<(), String> {
    // chmod/set_permissions follow a symlinked path. Refuse the link itself, not its target, so a
    // swapped-in link cannot redirect the 0700 write elsewhere.
    let metadata = fs::symlink_metadata(parent)
        .map_err(|error| format!("{}: cannot inspect: {error}", parent.display()))?;
    #[cfg(unix)]
    if metadata.file_type().is_symlink() {
        return Err(format!(
            "{}: refusing a symlinked secret folder",
            parent.display()
        ));
    }
    #[cfg(windows)]
    {
        use std::os::windows::fs::MetadataExt;
        // 0x400 = FILE_ATTRIBUTE_REPARSE_POINT.
        if metadata.file_attributes() & 0x400 != 0 {
            return Err(format!(
                "{}: refusing a reparse-point secret folder",
                parent.display()
            ));
        }
    }
    if !metadata.is_dir() {
        return Err(format!(
            "{}: the secret folder is not a real directory",
            parent.display()
        ));
    }
    #[cfg(unix)]
    {
        use std::os::unix::fs::{OpenOptionsExt, PermissionsExt};
        // Open the directory itself with O_NOFOLLOW and fchmod that descriptor: a swapped-in
        // symlink cannot redirect the mode change to another directory.
        let directory = fs::OpenOptions::new()
            .read(true)
            .custom_flags(nix::libc::O_DIRECTORY | nix::libc::O_NOFOLLOW | nix::libc::O_CLOEXEC)
            .open(parent)
            .map_err(|error| format!("{}: cannot open: {error}", parent.display()))?;
        directory
            .set_permissions(fs::Permissions::from_mode(0o700))
            .map_err(|error| format!("{}: cannot set mode 0700: {error}", parent.display()))?;
        if directory
            .metadata()
            .map_err(|error| format!("{}: cannot stat: {error}", parent.display()))?
            .permissions()
            .mode()
            & 0o777
            != 0o700
        {
            return Err(format!(
                "{}: the filesystem did not keep mode 0700",
                parent.display()
            ));
        }
    }
    #[cfg(windows)]
    {
        crate::core::secure_file::set_secret_dir_mode(parent)
            .map_err(|error| format!("{}: cannot set mode 0700: {error}", parent.display()))?;
    }
    Ok(())
}

#[cfg(unix)]
fn write_secret_file(parent: &Path, path: &Path, body: &[u8]) -> Result<(), String> {
    let mut temp = tempfile::Builder::new()
        .prefix(".room-codes-")
        .tempfile_in(parent)
        .map_err(|error| format!("{}: {error}", parent.display()))?;
    use std::os::unix::fs::PermissionsExt;
    temp.as_file()
        .set_permissions(fs::Permissions::from_mode(0o600))
        .map_err(|error| format!("{}: {error}", path.display()))?;
    if temp
        .as_file()
        .metadata()
        .map_err(|error| format!("{}: {error}", path.display()))?
        .permissions()
        .mode()
        & 0o777
        != 0o600
    {
        return Err(format!(
            "{}: the filesystem did not keep mode 0600",
            path.display()
        ));
    }
    temp.write_all(body)
        .and_then(|_| temp.as_file().sync_all())
        .map_err(|error| format!("{}: {error}", path.display()))?;
    temp.persist(path)
        .map_err(|error| format!("{}: {}", path.display(), error.error))?;
    Ok(())
}

#[cfg(windows)]
fn write_secret_file(parent: &Path, path: &Path, body: &[u8]) -> Result<(), String> {
    // The server refuses anything but a regular owner-only file. Create the temp with the
    // protected owner-only DACL at CREATE_NEW time (the platform.cpp reference), then replace
    // atomically; there is no inherited-permission window.
    let temp = parent.join(format!(
        ".room-codes-{}.tmp",
        crate::core::secure_file::random_suffix()
    ));
    let mut file = crate::core::secure_file::create_owner_only(&temp)
        .map_err(|error| format!("{}: {error}", path.display()))?;
    let written = file.write_all(body).and_then(|_| file.sync_all());
    drop(file);
    if let Err(error) = written {
        let _ = fs::remove_file(&temp);
        return Err(format!("{}: {error}", path.display()));
    }
    if let Err(error) = crate::core::secure_file::replace_file(&temp, path) {
        let _ = fs::remove_file(&temp);
        return Err(format!("{}: {error}", path.display()));
    }
    Ok(())
}

#[cfg(unix)]
fn open_secret(path: &Path) -> io::Result<fs::File> {
    use std::os::unix::fs::OpenOptionsExt;
    // O_NONBLOCK keeps a swapped-in FIFO from hanging startup; the regular-file check rejects
    // it. The server uses the same O_NOFOLLOW|O_NONBLOCK|fstat sequence.
    fs::OpenOptions::new()
        .read(true)
        .custom_flags(nix::libc::O_NOFOLLOW | nix::libc::O_NONBLOCK | nix::libc::O_CLOEXEC)
        .open(path)
}

#[cfg(windows)]
fn open_secret(path: &Path) -> io::Result<fs::File> {
    use std::os::windows::ffi::OsStrExt;
    use std::os::windows::io::FromRawHandle;

    use windows_sys::Win32::Foundation::{CloseHandle, GENERIC_READ, INVALID_HANDLE_VALUE};
    use windows_sys::Win32::Storage::FileSystem::{
        CreateFileW, GetFileInformationByHandle, GetFileType, BY_HANDLE_FILE_INFORMATION,
        FILE_ATTRIBUTE_NORMAL, FILE_ATTRIBUTE_REPARSE_POINT, FILE_FLAG_OPEN_REPARSE_POINT,
        FILE_SHARE_READ, FILE_TYPE_DISK, OPEN_EXISTING,
    };

    let wide: Vec<u16> = path.as_os_str().encode_wide().chain([0]).collect();
    // SAFETY: `wide` is NUL-terminated and outlives the call; the handle is checked and owned
    // below.
    let handle = unsafe {
        CreateFileW(
            wide.as_ptr(),
            GENERIC_READ,
            FILE_SHARE_READ,
            std::ptr::null(),
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
            std::ptr::null_mut(),
        )
    };
    if handle == INVALID_HANDLE_VALUE {
        return Err(io::Error::last_os_error());
    }
    let mut info = BY_HANDLE_FILE_INFORMATION::default();
    let ok = unsafe { GetFileInformationByHandle(handle, &mut info) };
    if ok == 0 {
        let error = io::Error::last_os_error();
        unsafe { CloseHandle(handle) };
        return Err(error);
    }
    if info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT != 0
        || unsafe { GetFileType(handle) } != FILE_TYPE_DISK
    {
        unsafe { CloseHandle(handle) };
        return Err(io::Error::new(
            io::ErrorKind::InvalidData,
            "a reparse point or non-disk file is not a room-codes file",
        ));
    }
    // SAFETY: the handle is valid and ownership transfers to `File`.
    let file = unsafe { fs::File::from_raw_handle(handle) };
    crate::core::secure_file::wine_verify_handle_path(&file, path, false)?;
    Ok(file)
}

#[cfg(unix)]
fn check_owner_and_mode(
    _file: &fs::File,
    metadata: &fs::Metadata,
    path: &Path,
    _legacy: bool,
) -> Result<crate::core::secure_file::Trust, String> {
    use std::os::unix::fs::MetadataExt;
    if metadata.uid() != nix::unistd::geteuid().as_raw() {
        return Err(format!(
            "{}: not owned by this user (run: chown {} \"{}\")",
            path.display(),
            nix::unistd::geteuid().as_raw(),
            path.display()
        ));
    }
    if metadata.mode() & 0o777 != 0o600 {
        return Err(format!(
            "{}: must be mode 0600 (run: chmod 600 \"{}\")",
            path.display(),
            path.display()
        ));
    }
    Ok(crate::core::secure_file::Trust::Private)
}

#[cfg(windows)]
fn check_owner_and_mode(
    file: &fs::File,
    _metadata: &fs::Metadata,
    path: &Path,
    legacy: bool,
) -> Result<crate::core::secure_file::Trust, String> {
    if legacy {
        crate::core::secure_file::check_owner_only_legacy_trusted(file, path)
    } else {
        crate::core::secure_file::check_owner_only_trusted(file, path)
    }
    .map_err(|error| error.to_string())
}

#[cfg(not(any(unix, windows)))]
fn check_owner_and_mode(
    _file: &fs::File,
    _metadata: &fs::Metadata,
    _path: &Path,
    _legacy: bool,
) -> Result<crate::core::secure_file::Trust, String> {
    Ok(crate::core::secure_file::Trust::Private)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn paths(dir: &Path) -> Paths {
        let data = dir.to_string_lossy().into_owned();
        let env = move |key: &str| {
            matches!(key, "EXMBO_DATA_DIR" | "EXMBO_SECRET_DIR").then(|| data.clone())
        };
        Paths::from_env(dir, &env)
    }

    #[test]
    fn the_server_base32_vectors_are_shared() {
        assert_eq!(encode(&[0u8; 10]), "AAAAAAAAAAAAAAAA");
        assert_eq!(encode(&[0, 1, 2, 3, 4, 5, 6, 7, 8, 9]), "AAAQEAYEAUDAOCAJ");
        assert_eq!(encode(&[0xff; 10]), "7777777777777777");
        assert_eq!(format_code("AAAQEAYEAUDAOCAJ"), "AAAQ-EAYE-AUDA-OCAJ");
    }

    #[test]
    fn generation_is_strong_and_grouped() {
        for _ in 0..64 {
            let code = RoomCode::generate().unwrap();
            assert_eq!(code.canonical().len(), SHORT_CODE_CHARS);
            assert!(code.is_short());
            assert!(is_strong(code.canonical()));
            let bits = code.short_bits().unwrap();
            assert!(bits >> SHORT_CODE_BITS == 0);
            let shown = code.display();
            assert_eq!(shown.len(), 14);
            assert_eq!(shown.as_bytes()[4], b'-');
            assert_eq!(shown.as_bytes()[9], b'-');
            assert_eq!(
                normalize(&shown).as_deref(),
                Some(code.canonical()),
                "{shown}"
            );
        }
    }

    #[test]
    fn input_normalizes_case_dashes_and_spaces() {
        assert_eq!(
            RoomCode::parse(" abcd-efgh ijkl-mnop ")
                .unwrap()
                .canonical(),
            "ABCDEFGHIJKLMNOP"
        );
        assert_eq!(
            RoomCode::parse("ABCD-EFGH\tIJKL\r\nMNOP")
                .unwrap()
                .canonical(),
            "ABCDEFGHIJKLMNOP"
        );
        assert_eq!(normalize("oil"), Some("OIL".into()));
        assert_eq!(normalize(""), Some(String::new()));
        assert_eq!(normalize("ABCD!"), None);
        assert_eq!(normalize("ABCD\u{00e9}"), None);
        assert_eq!(normalize(&"A".repeat(65)), None);
    }

    #[test]
    fn strong_codes_are_the_two_internet_formats() {
        assert!(is_strong("ABCDEFGHJKLMNPQR"));
        assert!(is_strong("0BCDEFGHJKMN")); // new 12, Crockford
        assert!(is_strong("012345678901")); // Crockford digits
        assert!(!is_strong("ABCDEFGHIJKL")); // I
        assert!(!is_strong("ABCDEFGHJKLO")); // O
        assert!(!is_strong("ABCDEFGHJKLU")); // U
        assert!(!is_strong("ABCDEFGHJKL")); // 11
        assert!(!is_strong("ABCDEFGHJKLMN")); // 13
        assert!(!is_strong("ABCDEFGHJKLMNPQ")); // 15
        assert!(!is_strong("ABCDEFGHJKLMNPQ0")); // 0 in the old format
        assert!(!is_strong("ABCDEFGHJKLMNPQ1")); // 1 in the old format
        assert!(!is_strong("ABCDEFGHJKLMNPQ8")); // 8 in the old format
        assert!(!is_strong("ABCDEFGHJKLMNPQ9")); // 9 in the old format
        assert!(!is_strong("000000000000")); // all one character
        assert!(!is_strong("AAAAAAAAAAAA"));
        assert!(!is_strong("AAAAAAAAAAAAAAAA"));
        assert!(is_strong("000000000001"));
        assert!(RoomCode::parse("000000000001").is_ok());
        assert!(RoomCode::parse("000000000000").is_err());
        assert!(RoomCode::parse("AAAAAAAAAAAA").is_err());
        assert!(RoomCode::parse("ABCD-EFGH-JKLM-NPQR").is_ok());
        assert!(RoomCode::parse("0BCD-EFGH-JKMN").is_ok());
        assert_eq!(
            RoomCode::parse("oilu-abcd-efgh").unwrap().canonical(),
            "011VABCDEFGH"
        );
        assert!(RoomCode::parse("ABCD-EFGH").is_err());
        assert_eq!(
            RoomCode::from_short_bits(0x0123_4567_89ab_cdef & ((1u64 << SHORT_CODE_BITS) - 1))
                .unwrap()
                .canonical()
                .len(),
            SHORT_CODE_CHARS
        );
        assert!(RoomCode::parse("ABCD-EFGH-JKLM-NPQ0").is_err());
        assert!(RoomCode::parse("ABCDEFGHJKLMNPQRS").is_err()); // 17
    }

    #[test]
    fn a_missing_file_is_generated_and_kept() {
        let dir = tempfile::tempdir().unwrap();
        let paths = paths(dir.path());
        let first = ensure_host_code(&paths).unwrap();
        let second = ensure_host_code(&paths).unwrap();
        assert_eq!(first, second);
        assert_eq!(read_host_code(&paths).unwrap(), Some(first));
        assert!(host_codes_path(&paths).is_file());
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            let mode = fs::metadata(host_codes_path(&paths))
                .unwrap()
                .permissions()
                .mode();
            assert_eq!(mode & 0o777, 0o600);
        }
    }

    #[test]
    fn an_old_path_code_is_migrated_to_the_secret_folder() {
        let dir = tempfile::tempdir().unwrap();
        // The old layout: secret_dir == data_dir, so write_host_code makes the legacy file.
        let legacy_paths = paths(dir.path());
        let code = write_host_code(&legacy_paths, &RoomCode::generate().unwrap())
            .map(|_| read_host_code(&legacy_paths).unwrap().unwrap())
            .unwrap();
        assert!(legacy_paths.legacy_room_codes_path().is_file());

        let secret = dir.path().join("profile");
        let data = dir.path().to_string_lossy().into_owned();
        let secret_text = secret.to_string_lossy().into_owned();
        let new_paths = Paths::from_env(dir.path(), &move |key: &str| match key {
            "EXMBO_DATA_DIR" => Some(data.clone()),
            "EXMBO_SECRET_DIR" => Some(secret_text.clone()),
            _ => None,
        });
        assert_eq!(
            host_codes_path(&new_paths),
            secret.join("gvnet").join("room-codes")
        );
        assert_eq!(read_host_code(&new_paths).unwrap(), Some(code.clone()));
        assert_eq!(read_host_code(&new_paths).unwrap(), Some(code));
        assert!(host_codes_path(&new_paths).is_file());
        assert!(!new_paths.legacy_room_codes_path().exists());
    }

    #[test]
    fn a_new_path_code_wins_over_an_old_one() {
        let dir = tempfile::tempdir().unwrap();
        let secret = dir.path().join("profile");
        let data = dir.path().to_string_lossy().into_owned();
        let secret_text = secret.to_string_lossy().into_owned();
        let new_paths = Paths::from_env(dir.path(), &move |key: &str| match key {
            "EXMBO_DATA_DIR" => Some(data.clone()),
            "EXMBO_SECRET_DIR" => Some(secret_text.clone()),
            _ => None,
        });
        let new_code = write_host_code(&new_paths, &RoomCode::generate().unwrap())
            .map(|_| read_host_code(&new_paths).unwrap().unwrap())
            .unwrap();
        let legacy_paths = paths(dir.path());
        write_host_code(&legacy_paths, &RoomCode::generate().unwrap()).unwrap();
        assert_eq!(read_host_code(&new_paths).unwrap(), Some(new_code));
        assert!(new_paths.legacy_room_codes_path().is_file());
    }

    #[test]
    fn concurrent_first_runs_return_the_same_code() {
        let dir = tempfile::tempdir().unwrap();
        let one = paths(dir.path());
        let two = one.clone();
        let (first, second) = std::thread::scope(|scope| {
            let a = scope.spawn(|| ensure_host_code(&one));
            let b = scope.spawn(|| ensure_host_code(&two));
            (a.join().unwrap(), b.join().unwrap())
        });
        let first = first.unwrap();
        assert_eq!(first, second.unwrap());
        assert_eq!(read_host_code(&paths(dir.path())).unwrap(), Some(first));
    }

    #[cfg(unix)]
    #[test]
    fn the_host_code_folder_is_0700() {
        use std::os::unix::fs::PermissionsExt;
        let dir = tempfile::tempdir().unwrap();
        let paths = paths(dir.path());
        ensure_host_code(&paths).unwrap();
        let host_codes = host_codes_path(&paths);
        let parent = host_codes.parent().unwrap();
        assert_eq!(
            fs::metadata(parent).unwrap().permissions().mode() & 0o777,
            0o700
        );
    }

    #[cfg(unix)]
    #[test]
    fn a_loose_legacy_code_names_the_recovery() {
        use std::os::unix::fs::PermissionsExt;
        let dir = tempfile::tempdir().unwrap();
        let secret = dir.path().join("profile");
        let data = dir.path().to_string_lossy().into_owned();
        let secret_text = secret.to_string_lossy().into_owned();
        let paths = Paths::from_env(dir.path(), &move |key: &str| match key {
            "EXMBO_DATA_DIR" => Some(data.clone()),
            "EXMBO_SECRET_DIR" => Some(secret_text.clone()),
            _ => None,
        });
        let legacy = paths.legacy_room_codes_path();
        fs::create_dir_all(legacy.parent().unwrap()).unwrap();
        fs::write(&legacy, b"ABCDEFGHIJKLMNOP\n").unwrap();
        fs::set_permissions(&legacy, fs::Permissions::from_mode(0o644)).unwrap();
        let error = read_host_code(&paths).unwrap_err();
        assert!(error.contains("legacy room-code recovery"), "{error}");
        assert!(error.contains("chmod 600"), "{error}");
    }

    #[test]
    fn regenerating_rotates_the_file() {
        let dir = tempfile::tempdir().unwrap();
        let paths = paths(dir.path());
        let old = ensure_host_code(&paths).unwrap();
        let new = regenerate_host_code(&paths).unwrap();
        assert_ne!(old, new);
        assert_eq!(read_host_code(&paths).unwrap(), Some(new));
    }

    #[test]
    fn a_loose_mode_is_never_read_or_silently_replaced() {
        let dir = tempfile::tempdir().unwrap();
        let paths = paths(dir.path());
        write_host_code(&paths, &RoomCode::generate().unwrap()).unwrap();
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            fs::set_permissions(host_codes_path(&paths), fs::Permissions::from_mode(0o644))
                .unwrap();
            assert!(read_host_code(&paths).is_err());
            assert!(ensure_host_code(&paths).is_err());
        }
    }

    #[cfg(unix)]
    #[test]
    fn a_symlink_codes_file_is_refused_and_not_followed() {
        use std::os::unix::fs::symlink;
        let dir = tempfile::tempdir().unwrap();
        let paths = paths(dir.path());
        let outside = dir.path().join("outside");
        fs::write(&outside, b"ABCDEFGHIJKLMNOP\n").unwrap();
        fs::create_dir_all(host_codes_path(&paths).parent().unwrap()).unwrap();
        symlink(&outside, host_codes_path(&paths)).unwrap();
        assert!(read_host_code(&paths).is_err());
        assert!(ensure_host_code(&paths).is_err());
        assert_eq!(fs::read(&outside).unwrap(), b"ABCDEFGHIJKLMNOP\n");
    }

    #[cfg(unix)]
    #[test]
    fn a_fifo_codes_file_is_refused_without_blocking() {
        use nix::sys::stat::Mode;
        let dir = tempfile::tempdir().unwrap();
        let paths = paths(dir.path());
        let path = host_codes_path(&paths);
        fs::create_dir_all(path.parent().unwrap()).unwrap();
        nix::unistd::mkfifo(&path, Mode::S_IRUSR | Mode::S_IWUSR).unwrap();
        let started = std::time::Instant::now();
        assert!(read_host_code(&paths).is_err());
        assert!(
            started.elapsed() < std::time::Duration::from_secs(2),
            "a FIFO must not block the open"
        );
    }

    #[cfg(windows)]
    #[test]
    fn the_windows_codes_file_has_a_protected_owner_only_dacl() {
        let dir = tempfile::tempdir().unwrap();
        let paths = paths(dir.path());
        let code = ensure_host_code(&paths).unwrap();
        // The reader checks the owner and protected one-entry DACL, so this round trip proves
        // the file was created with the same owner-only security the server expects.
        assert_eq!(read_host_code(&paths).unwrap(), Some(code));
    }

    #[test]
    fn a_weak_or_empty_file_is_an_error() {
        let dir = tempfile::tempdir().unwrap();
        let paths = paths(dir.path());
        let path = host_codes_path(&paths);
        fs::create_dir_all(path.parent().unwrap()).unwrap();
        fs::write(&path, b"# comment\nABCD-EFGH\n").unwrap();
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            fs::set_permissions(&path, fs::Permissions::from_mode(0o600)).unwrap();
        }
        assert!(read_host_code(&paths).is_err());
        fs::write(&path, b"# comment\n").unwrap();
        assert!(read_host_code(&paths).is_err());
    }

    #[test]
    fn the_settings_file_with_the_code_is_private() {
        use crate::core::settings::save_settings;
        use crate::core::store::Store;
        use serde_json::json;

        let dir = tempfile::tempdir().unwrap();
        let paths = paths(dir.path());
        let (mut store, unreadable) = Store::load(&paths);
        assert!(unreadable.is_empty());
        assert!(store.set("room_code", json!("ABCDEFGHIJKLMNOP")));
        save_settings(&paths.config_file(), store.app()).unwrap();
        let saved = fs::read_to_string(paths.config_file()).unwrap();
        assert!(saved.contains("ABCDEFGHIJKLMNOP"));
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            let mode = fs::metadata(paths.config_file())
                .unwrap()
                .permissions()
                .mode();
            assert_eq!(mode & 0o777, 0o600);
        }
    }
}
