//! Owner-only files on Windows.
//!
//! Rooms codes and `settings.json` can contain a lobby secret. On Windows the default inherited
//! ACL is broader than the POSIX 0600 the rest of the launcher assumes, so a secret is created
//! with the same protected owner-only DACL as `gpu/bbnet/server/platform.cpp`:
//! `O:<token user>D:PAI(A;;FA;;;<token user>)`. The explicit owner keeps the file's owner and its
//! single allow ACE on the token's *user* SID, not the token's default-owner SID; the check before
//! reading accepts either SID so an elevated administrator token (whose default owner is often
//! `BUILTIN\Administrators`) and Wine (whose default owner differs from its user) agree.
//!
//! Wine (including the pinned T1 image) does not persist Windows DACLs: `CreateFileW` returns a
//! synthetic DACL with SYSTEM plus the token user. That exact shape is accepted only when the
//! process is Wine; native Windows keeps the protected, exactly-one-ACE rule. T1 is functional
//! evidence, never security sign-off.
//!
//! A volume without persistent ACLs (FAT32/exFAT) cannot hold this rule. Creating or verifying an
//! owner-only file there fails closed with a clear message; the launcher keeps the host room-code
//! file under `%LOCALAPPDATA%\Robot-vs-exMBO`, which is normally NTFS.

#[cfg(windows)]
use std::ffi::c_void;
use std::fs;
use std::io;
use std::path::Path;

#[cfg(windows)]
use ring::rand::SecureRandom;

#[cfg(windows)]
pub(crate) fn random_suffix() -> String {
    let mut bytes = [0u8; 8];
    // A failure here only affects a temp name; the exclusive create still protects the file.
    let _ = ring::rand::SystemRandom::new().fill(&mut bytes);
    let mut out = String::with_capacity(16);
    for byte in bytes {
        out.push(char::from_digit(u32::from(byte >> 4), 16).unwrap_or('0'));
        out.push(char::from_digit(u32::from(byte & 0x0f), 16).unwrap_or('0'));
    }
    out
}

/// Open a settings/secret file without following a symlink/reparse point, reject a FIFO or other
/// non-regular object, and return the same handle used for the owner/mode check and the read.
#[cfg(unix)]
pub(crate) fn open_read_checked(path: &Path) -> io::Result<fs::File> {
    use std::os::unix::fs::OpenOptionsExt;

    let file = fs::OpenOptions::new()
        .read(true)
        .custom_flags(nix::libc::O_NOFOLLOW | nix::libc::O_NONBLOCK | nix::libc::O_CLOEXEC)
        .open(path)?;
    if !file.metadata()?.is_file() {
        return Err(io::Error::new(
            io::ErrorKind::InvalidData,
            "not a regular file",
        ));
    }
    Ok(file)
}

#[cfg(windows)]
pub(crate) fn open_read_checked(path: &Path) -> io::Result<fs::File> {
    use std::os::windows::ffi::OsStrExt;
    use std::os::windows::io::FromRawHandle;

    use windows_sys::Win32::Foundation::{GENERIC_READ, INVALID_HANDLE_VALUE};
    use windows_sys::Win32::Storage::FileSystem::{
        CreateFileW, GetFileInformationByHandle, GetFileType, BY_HANDLE_FILE_INFORMATION,
        FILE_ATTRIBUTE_NORMAL, FILE_ATTRIBUTE_REPARSE_POINT, FILE_FLAG_OPEN_REPARSE_POINT,
        FILE_READ_ATTRIBUTES, FILE_SHARE_DELETE, FILE_SHARE_READ, FILE_SHARE_WRITE, FILE_TYPE_DISK,
        OPEN_EXISTING, READ_CONTROL,
    };

    let wide: Vec<u16> = path.as_os_str().encode_wide().chain([0]).collect();
    let handle = unsafe {
        CreateFileW(
            wide.as_ptr(),
            GENERIC_READ | READ_CONTROL | FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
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
    if unsafe { GetFileInformationByHandle(handle, &mut info) } == 0 {
        let error = io::Error::last_os_error();
        unsafe { windows_sys::Win32::Foundation::CloseHandle(handle) };
        return Err(error);
    }
    if info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT != 0
        || unsafe { GetFileType(handle) } != FILE_TYPE_DISK
    {
        unsafe { windows_sys::Win32::Foundation::CloseHandle(handle) };
        return Err(io::Error::new(
            io::ErrorKind::InvalidData,
            "a reparse point or non-disk file is not a settings file",
        ));
    }
    let file = unsafe { fs::File::from_raw_handle(handle) };
    wine_verify_handle_path(&file, path, false)?;
    Ok(file)
}

#[cfg(not(any(unix, windows)))]
pub(crate) fn open_read_checked(path: &Path) -> io::Result<fs::File> {
    let file = fs::File::open(path)?;
    if !file.metadata()?.is_file() {
        return Err(io::Error::new(
            io::ErrorKind::InvalidData,
            "not a regular file",
        ));
    }
    Ok(file)
}

#[cfg(windows)]
pub(crate) fn replace_file(temp: &Path, path: &Path) -> io::Result<()> {
    use std::os::windows::ffi::OsStrExt;

    use windows_sys::Win32::Storage::FileSystem::{
        MoveFileExW, MOVEFILE_REPLACE_EXISTING, MOVEFILE_WRITE_THROUGH,
    };

    let temp: Vec<u16> = temp.as_os_str().encode_wide().chain([0]).collect();
    let target: Vec<u16> = path.as_os_str().encode_wide().chain([0]).collect();
    let ok = unsafe {
        MoveFileExW(
            temp.as_ptr(),
            target.as_ptr(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH,
        )
    };
    if ok == 0 {
        return Err(io::Error::last_os_error());
    }
    let target = match open_read_checked(path) {
        Ok(file) => file,
        Err(error) => {
            let _ = fs::remove_file(path);
            return Err(error);
        }
    };
    if let Err(error) = check_owner_only(&target, path) {
        drop(target);
        let _ = fs::remove_file(path);
        return Err(error);
    }
    Ok(())
}

#[cfg(windows)]
struct TokenSid {
    /// Keeps the `TOKEN_USER`/`TOKEN_OWNER` buffer that `sid` points into alive.
    _storage: Vec<u8>,
    sid: windows_sys::Win32::Security::PSID,
}

#[cfg(windows)]
fn token_sid(
    class: windows_sys::Win32::Security::TOKEN_INFORMATION_CLASS,
    label: &str,
) -> io::Result<TokenSid> {
    use windows_sys::Win32::Foundation::{CloseHandle, HANDLE};
    use windows_sys::Win32::Security::{
        GetTokenInformation, TokenOwner, TOKEN_OWNER, TOKEN_QUERY, TOKEN_USER,
    };
    use windows_sys::Win32::System::Threading::{GetCurrentProcess, OpenProcessToken};

    let mut token: HANDLE = std::ptr::null_mut();
    if unsafe { OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &mut token) } == 0 {
        return Err(io::Error::last_os_error());
    }
    let mut needed = 0u32;
    unsafe { GetTokenInformation(token, class, std::ptr::null_mut(), 0, &mut needed) };
    if needed == 0 {
        let error = io::Error::last_os_error();
        unsafe { CloseHandle(token) };
        return Err(error);
    }
    let mut storage = vec![0u8; needed as usize];
    let ok = unsafe {
        GetTokenInformation(
            token,
            class,
            storage.as_mut_ptr().cast(),
            needed,
            &mut needed,
        )
    };
    unsafe { CloseHandle(token) };
    if ok == 0 {
        return Err(io::Error::last_os_error());
    }
    let sid = if class == TokenOwner {
        // SAFETY: `storage` holds a TOKEN_OWNER; read_unaligned tolerates byte-vector alignment.
        unsafe { std::ptr::read_unaligned(storage.as_ptr().cast::<TOKEN_OWNER>()) }.Owner
    } else {
        // SAFETY: `storage` holds a TOKEN_USER; read_unaligned tolerates byte-vector alignment.
        unsafe { std::ptr::read_unaligned(storage.as_ptr().cast::<TOKEN_USER>()) }
            .User
            .Sid
    };
    if sid.is_null() {
        return Err(io::Error::new(
            io::ErrorKind::InvalidData,
            format!("the process {label} is empty"),
        ));
    }
    Ok(TokenSid {
        _storage: storage,
        sid,
    })
}

#[cfg(windows)]
fn current_user_sid() -> io::Result<TokenSid> {
    token_sid(windows_sys::Win32::Security::TokenUser, "user SID")
}

#[cfg(windows)]
fn current_owner_sid() -> io::Result<TokenSid> {
    token_sid(
        windows_sys::Win32::Security::TokenOwner,
        "default owner SID",
    )
}

/// The only default owner accepted besides the token user is `BUILTIN\Administrators`; a
/// service/impersonation token with some other broad default owner is not "this user".
#[cfg(windows)]
fn is_administrators_sid(sid: windows_sys::Win32::Security::PSID) -> bool {
    use windows_sys::Win32::Foundation::LocalFree;
    use windows_sys::Win32::Security::Authorization::ConvertStringSidToSidW;
    use windows_sys::Win32::Security::EqualSid;

    let text: Vec<u16> = "S-1-5-32-544\0".encode_utf16().collect();
    let mut admin = std::ptr::null_mut();
    if unsafe { ConvertStringSidToSidW(text.as_ptr(), &mut admin) } == 0 {
        return false;
    }
    let equal = unsafe { EqualSid(sid, admin) } != 0;
    unsafe { LocalFree(admin) };
    equal
}

/// "This user" is the token's user SID, or `BUILTIN\Administrators` when that is the token's
/// default owner. An elevated Windows administrator token often has that default owner.
#[cfg(windows)]
fn is_this_user(
    candidate: windows_sys::Win32::Security::PSID,
    user: &TokenSid,
    default_owner: &TokenSid,
) -> bool {
    use windows_sys::Win32::Security::EqualSid;
    !candidate.is_null()
        && (unsafe { EqualSid(candidate, user.sid) } != 0
            || (is_administrators_sid(default_owner.sid)
                && unsafe { EqualSid(candidate, default_owner.sid) } != 0))
}

#[cfg(windows)]
fn is_system_sid(sid: windows_sys::Win32::Security::PSID) -> bool {
    use windows_sys::Win32::Foundation::LocalFree;
    use windows_sys::Win32::Security::Authorization::ConvertStringSidToSidW;
    use windows_sys::Win32::Security::EqualSid;

    let text: Vec<u16> = "S-1-5-18\0".encode_utf16().collect();
    let mut system = std::ptr::null_mut();
    if unsafe { ConvertStringSidToSidW(text.as_ptr(), &mut system) } == 0 {
        return false;
    }
    let equal = unsafe { EqualSid(sid, system) } != 0;
    unsafe { LocalFree(system) };
    equal
}

/// Bounds-check a SID inside the ACE bytes before any `EqualSid`/`IsValidSid` call.
#[cfg(windows)]
fn safe_sid(
    ace: *const u8,
    ace_len: usize,
    sid_ptr: windows_sys::Win32::Security::PSID,
) -> Option<windows_sys::Win32::Security::PSID> {
    use windows_sys::Win32::Security::{GetLengthSid, IsValidSid, SID};

    if ace.is_null() || sid_ptr.is_null() || ace_len < 8 {
        return None;
    }
    let racer = ace as usize;
    let p = sid_ptr as *const u8;
    let Some(offset) = (p as usize).checked_sub(racer) else {
        return None;
    };
    if offset >= ace_len {
        return None;
    }
    let available = ace_len - offset;
    if available < 8 {
        return None;
    }
    // SAFETY: at least the SID header (8 bytes) is inside the ACE.
    let count = unsafe { (*p.cast::<SID>()).SubAuthorityCount } as usize;
    let length = 8usize.saturating_add(4usize.saturating_mul(count));
    if length > available {
        return None;
    }
    if unsafe { IsValidSid(sid_ptr) } == 0 || unsafe { GetLengthSid(sid_ptr) } != length as u32 {
        return None;
    }
    Some(sid_ptr)
}

/// Wine's CRT `_wchmod` only toggles the DOS read-only bit, so it cannot give the Unix inode
/// `0600`. Ask Wine for the Unix file descriptor behind this exact handle, then use the host
/// `fchmod`/`statx` syscalls. This is synchronous and verified on the same inode: native Windows
/// never reaches it, and a Wine host that is not Linux fails closed instead of claiming a mode.
#[cfg(windows)]
fn wine_host_is_linux() -> bool {
    use windows_sys::Win32::System::LibraryLoader::{GetModuleHandleW, GetProcAddress};

    static LINUX: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *LINUX.get_or_init(|| {
        type HostVersion =
            unsafe extern "C" fn(*mut *mut std::ffi::c_char, *mut *mut std::ffi::c_char);
        let module: Vec<u16> = "ntdll.dll\0".encode_utf16().collect();
        let module = unsafe { GetModuleHandleW(module.as_ptr()) };
        if module.is_null() {
            return false;
        }
        let Some(procedure) =
            (unsafe { GetProcAddress(module, b"wine_get_host_version\0".as_ptr()) })
        else {
            return false;
        };
        let get_host: HostVersion = unsafe { std::mem::transmute(procedure) };
        let mut sysname: *mut std::ffi::c_char = std::ptr::null_mut();
        let mut release: *mut std::ffi::c_char = std::ptr::null_mut();
        unsafe { get_host(&mut sysname, &mut release) };
        if sysname.is_null() {
            return false;
        }
        unsafe { std::ffi::CStr::from_ptr(sysname) }.to_bytes() == b"Linux"
    })
}

#[cfg(windows)]
fn wine_x86_64() -> bool {
    cfg!(target_arch = "x86_64")
}

#[cfg(all(windows, target_arch = "x86_64"))]
unsafe fn unix_syscall2(number: i64, a: i64, b: i64) -> i64 {
    let result: i64;
    std::arch::asm!(
        "syscall",
        inlateout("rax") number => result,
        in("rdi") a,
        in("rsi") b,
        lateout("rcx") _,
        lateout("r11") _,
        options(nostack)
    );
    result
}

#[cfg(all(windows, target_arch = "x86_64"))]
unsafe fn unix_syscall3(number: i64, a: i64, b: i64, c: i64) -> i64 {
    let result: i64;
    std::arch::asm!(
        "syscall",
        inlateout("rax") number => result,
        in("rdi") a,
        in("rsi") b,
        in("rdx") c,
        lateout("rcx") _,
        lateout("r11") _,
        options(nostack)
    );
    result
}

#[cfg(all(windows, target_arch = "x86_64"))]
unsafe fn unix_syscall4(number: i64, a: i64, b: i64, c: i64, d: i64) -> i64 {
    let result: i64;
    std::arch::asm!(
        "syscall",
        inlateout("rax") number => result,
        in("rdi") a,
        in("rsi") b,
        in("rdx") c,
        in("r10") d,
        lateout("rcx") _,
        lateout("r11") _,
        options(nostack)
    );
    result
}

#[cfg(all(windows, target_arch = "x86_64"))]
unsafe fn unix_syscall5(number: i64, a: i64, b: i64, c: i64, d: i64, e: i64) -> i64 {
    let result: i64;
    std::arch::asm!(
        "syscall",
        inlateout("rax") number => result,
        in("rdi") a,
        in("rsi") b,
        in("rdx") c,
        in("r10") d,
        in("r8") e,
        lateout("rcx") _,
        lateout("r11") _,
        options(nostack)
    );
    result
}

#[cfg(all(windows, not(target_arch = "x86_64")))]
unsafe fn unix_syscall2(_number: i64, _a: i64, _b: i64) -> i64 {
    -38 // -ENOSYS
}

#[cfg(all(windows, not(target_arch = "x86_64")))]
unsafe fn unix_syscall3(_number: i64, _a: i64, _b: i64, _c: i64) -> i64 {
    -38 // -ENOSYS
}

#[cfg(all(windows, not(target_arch = "x86_64")))]
unsafe fn unix_syscall4(_number: i64, _a: i64, _b: i64, _c: i64, _d: i64) -> i64 {
    -38 // -ENOSYS
}

#[cfg(all(windows, not(target_arch = "x86_64")))]
unsafe fn unix_syscall5(_number: i64, _a: i64, _b: i64, _c: i64, _d: i64, _e: i64) -> i64 {
    -38 // -ENOSYS
}

#[cfg(windows)]
fn unix_error(rc: i64) -> io::Error {
    // `rc` is a negative Linux errno, not a Win32 error code. Map the values the secret path
    // distinguishes; never pass the number to `from_raw_os_error` (17 would become the Windows
    // "not same device" error, not EEXIST).
    let errno = -rc;
    let (kind, text) = match errno {
        1 => (io::ErrorKind::PermissionDenied, "operation not permitted"),
        2 => (io::ErrorKind::NotFound, "no such file or directory"),
        13 => (io::ErrorKind::PermissionDenied, "permission denied"),
        17 => (io::ErrorKind::AlreadyExists, "file exists"),
        20 => (io::ErrorKind::InvalidInput, "not a directory"),
        21 => (io::ErrorKind::InvalidInput, "is a directory"),
        22 => (io::ErrorKind::InvalidInput, "invalid argument"),
        24 => (io::ErrorKind::Other, "too many open files"),
        28 => (io::ErrorKind::StorageFull, "no space left on device"),
        38 => (io::ErrorKind::Unsupported, "function not implemented"),
        40 => (io::ErrorKind::PermissionDenied, "too many symbolic links"),
        _ => (io::ErrorKind::Other, "host syscall failed"),
    };
    io::Error::new(kind, format!("{text} (Linux errno {errno})"))
}

/// `statx` is Linux 4.11+; say so instead of a bare ENOSYS. Other errno values stay as-is.
#[cfg(windows)]
fn statx_error(rc: i64) -> io::Error {
    if -rc == 38 {
        io::Error::new(
            io::ErrorKind::Unsupported,
            "Wine host mode checks require Linux 4.11+ (statx); this kernel does not provide it",
        )
    } else {
        unix_error(rc)
    }
}

/// Convert a Windows path to its Unix form with `wine_get_unix_file_name`. The returned string is
/// allocated on Wine's process heap and freed here; it is NUL-terminated for the raw syscalls.
#[cfg(windows)]
fn wine_unix_path(path: &Path) -> io::Result<Vec<u8>> {
    use std::os::windows::ffi::OsStrExt;

    use windows_sys::Win32::System::LibraryLoader::{GetModuleHandleW, GetProcAddress};
    use windows_sys::Win32::System::Memory::{GetProcessHeap, HeapFree};

    type UnixName = unsafe extern "C" fn(*const u16) -> *mut u8;
    let module: Vec<u16> = "kernel32.dll\0".encode_utf16().collect();
    let module = unsafe { GetModuleHandleW(module.as_ptr()) };
    if module.is_null() {
        return Err(io::Error::other("kernel32.dll is not loaded"));
    }
    let Some(procedure) =
        (unsafe { GetProcAddress(module, b"wine_get_unix_file_name\0".as_ptr()) })
    else {
        return Err(io::Error::other("Wine is missing wine_get_unix_file_name"));
    };
    let get_name: UnixName = unsafe { std::mem::transmute(procedure) };
    let mut wide: Vec<u16> = path.as_os_str().encode_wide().collect();
    // Wine's mapper takes a DOS path. `\\?\UNC\server\share` becomes the normal UNC form
    // `\\server\share`; a plain `\\?\C:\...` loses the four-unit verbatim prefix.
    let verbatim_unc: Vec<u16> = "\\\\?\\UNC\\".encode_utf16().collect();
    let verbatim: Vec<u16> = "\\\\?\\".encode_utf16().collect();
    if wide.starts_with(&verbatim_unc) {
        wide.drain(0..verbatim_unc.len());
        wide.insert(0, u16::from(b'\\'));
        wide.insert(0, u16::from(b'\\'));
    } else if wide.starts_with(&verbatim) {
        wide.drain(0..verbatim.len());
    }
    wide.push(0);
    let raw = unsafe { get_name(wide.as_ptr()) };
    if raw.is_null() {
        return Err(io::Error::other(format!(
            "Wine cannot map {} to a Unix path",
            path.display()
        )));
    }
    let mut bytes = unsafe { std::ffi::CStr::from_ptr(raw.cast()) }
        .to_bytes()
        .to_vec();
    unsafe { HeapFree(GetProcessHeap(), 0, raw.cast()) };
    if bytes.is_empty() {
        return Err(io::Error::other("Wine returned an empty Unix path"));
    }
    bytes.push(0);
    Ok(bytes)
}

#[cfg(windows)]
fn wine_handle_to_fd(file: &fs::File) -> io::Result<i32> {
    use std::os::windows::io::AsRawHandle;

    use windows_sys::Win32::System::LibraryLoader::{GetModuleHandleW, GetProcAddress};

    // wine_server_handle_to_fd is an i386 cdecl / x86-64 Microsoft x64 export. The raw syscalls
    // below are only implemented for x86-64 Linux, so refuse before asking for an fd elsewhere:
    // that way no fd is ever leaked through an -ENOSYS stub.
    if !wine_x86_64() {
        return Err(io::Error::new(
            io::ErrorKind::Unsupported,
            "Wine host mode checks require an x86-64 build",
        ));
    }
    type HandleToFd = unsafe extern "C" fn(
        windows_sys::Win32::Foundation::HANDLE,
        u32,
        *mut i32,
        *mut u32,
    ) -> i32;

    let module: Vec<u16> = "ntdll.dll\0".encode_utf16().collect();
    let module = unsafe { GetModuleHandleW(module.as_ptr()) };
    if module.is_null() {
        return Err(io::Error::other("ntdll.dll is not loaded"));
    }
    let symbol = b"wine_server_handle_to_fd\0";
    let Some(procedure) = (unsafe { GetProcAddress(module, symbol.as_ptr()) }) else {
        return Err(io::Error::other("Wine is missing wine_server_handle_to_fd"));
    };
    let handle_to_fd: HandleToFd = unsafe { std::mem::transmute(procedure) };
    let mut fd = -1;
    let mut options = 0u32;
    let status = unsafe { handle_to_fd(file.as_raw_handle().cast(), 0, &mut fd, &mut options) };
    if status != 0 || fd < 0 {
        return Err(io::Error::other(format!(
            "Wine handle-to-fd failed (NTSTATUS 0x{status:08x})"
        )));
    }
    Ok(fd)
}

#[cfg(windows)]
const S_IFMT: u16 = 0o170000;
#[cfg(windows)]
const S_IFLNK: u16 = 0o120000;
#[cfg(windows)]
const S_IFREG: u16 = 0o100000;
#[cfg(windows)]
const S_IFDIR: u16 = 0o040000;

#[derive(Clone, Copy)]
#[cfg(windows)]
struct WineIdentity {
    inode: u64,
    dev_major: u32,
    dev_minor: u32,
    mode: u16,
}

#[cfg(windows)]
fn wine_identity(buffer: &[u8; 256]) -> WineIdentity {
    WineIdentity {
        mode: u16::from_ne_bytes([buffer[28], buffer[29]]),
        inode: u64::from_ne_bytes(buffer[32..40].try_into().unwrap_or([0; 8])),
        dev_major: u32::from_ne_bytes(buffer[136..140].try_into().unwrap_or([0; 4])),
        dev_minor: u32::from_ne_bytes(buffer[140..144].try_into().unwrap_or([0; 4])),
    }
}

#[cfg(windows)]
fn wine_statx_fd(fd: i32) -> io::Result<WineIdentity> {
    const SYS_STATX: i64 = 332;
    const AT_EMPTY_PATH: i64 = 0x1000;
    const STATX_BASIC: i64 = 0x103; // TYPE | MODE | INO
    let mut buffer = [0u8; 256];
    let empty = b"\0";
    let rc = unsafe {
        unix_syscall5(
            SYS_STATX,
            i64::from(fd),
            empty.as_ptr() as i64,
            AT_EMPTY_PATH,
            STATX_BASIC,
            buffer.as_mut_ptr() as i64,
        )
    };
    if rc < 0 {
        return Err(statx_error(rc));
    }
    Ok(wine_identity(&buffer))
}

/// `statx` with `AT_SYMLINK_NOFOLLOW`: the final component is the link itself, not its target.
#[cfg(windows)]
fn wine_statx_path(unix: &[u8]) -> io::Result<WineIdentity> {
    const SYS_STATX: i64 = 332;
    const AT_FDCWD: i64 = -100;
    const AT_SYMLINK_NOFOLLOW: i64 = 0x100;
    const STATX_BASIC: i64 = 0x103;
    let mut buffer = [0u8; 256];
    let rc = unsafe {
        unix_syscall5(
            SYS_STATX,
            AT_FDCWD,
            unix.as_ptr() as i64,
            AT_SYMLINK_NOFOLLOW,
            STATX_BASIC,
            buffer.as_mut_ptr() as i64,
        )
    };
    if rc < 0 {
        return Err(statx_error(rc));
    }
    Ok(wine_identity(&buffer))
}

/// Reject a raw Unix symlink and any path swap between the open and the check. `FILE_FLAG_OPEN_
/// REPARSE_POINT` only covers Windows reparse points; Wine follows an ordinary `ln -s`. The lstat
/// side (`AT_SYMLINK_NOFOLLOW`) sees the link, and st_dev/st_ino must match the opened handle.
#[cfg(windows)]
pub(crate) fn wine_verify_handle_path(
    file: &fs::File,
    path: &Path,
    directory: bool,
) -> io::Result<()> {
    if !running_under_wine() {
        return Ok(());
    }
    if !wine_host_is_linux() {
        return Err(io::Error::new(
            io::ErrorKind::Unsupported,
            "Wine host mode checks require a Linux/Proton host",
        ));
    }
    let unix = wine_unix_path(path)?;
    let path_identity = wine_statx_path(&unix)?;
    if path_identity.mode & S_IFMT == S_IFLNK {
        return Err(io::Error::new(
            io::ErrorKind::PermissionDenied,
            format!("{}: refusing a Unix symlink", path.display()),
        ));
    }
    let fd = wine_handle_to_fd(file)?;
    let fd_identity = wine_statx_fd(fd);
    wine_fd_close(fd);
    let fd_identity = fd_identity?;
    if fd_identity.inode != path_identity.inode
        || fd_identity.dev_major != path_identity.dev_major
        || fd_identity.dev_minor != path_identity.dev_minor
    {
        return Err(io::Error::new(
            io::ErrorKind::PermissionDenied,
            format!("{}: changed while it was being opened", path.display()),
        ));
    }
    let wanted = if directory { S_IFDIR } else { S_IFREG };
    if fd_identity.mode & S_IFMT != wanted {
        return Err(io::Error::new(
            io::ErrorKind::InvalidData,
            format!(
                "{}: not a {}",
                path.display(),
                if directory { "folder" } else { "regular file" }
            ),
        ));
    }
    Ok(())
}

/// Create (or open) every component of an explicit secret directory with `openat(O_NOFOLLOW |
/// O_DIRECTORY)`, using `mkdirat` for a missing part. This removes the walk-then-`create_dir_all`
/// TOCTOU at a missing component: a component swapped for a Unix symlink is opened with
/// `O_NOFOLLOW` and refused, and every directory the call creates is ours. The final descriptor
/// is set to `0700` before it is closed.
#[cfg(windows)]
pub(crate) fn wine_create_dir_no_follow(path: &Path) -> io::Result<()> {
    if !running_under_wine() {
        return fs::create_dir_all(path);
    }
    if !wine_host_is_linux() {
        return Err(io::Error::new(
            io::ErrorKind::Unsupported,
            "Wine host mode checks require a Linux/Proton host",
        ));
    }
    if !wine_x86_64() {
        return Err(io::Error::new(
            io::ErrorKind::Unsupported,
            "Wine host mode checks require an x86-64 build",
        ));
    }
    const SYS_OPENAT: i64 = 257;
    const SYS_MKDIRAT: i64 = 258;
    const SYS_CLOSE: i64 = 3;
    const SYS_FCHMOD: i64 = 91;
    const AT_FDCWD: i64 = -100;
    const O_RDONLY: i64 = 0;
    const O_DIRECTORY: i64 = 0o200000;
    const O_NOFOLLOW: i64 = 0o400000;
    const O_CLOEXEC: i64 = 0o2000000;
    const EEXIST: i64 = 17;
    const ENOTDIR: i64 = 20;
    const ELOOP: i64 = 40;

    let unix = wine_unix_path(path)?;
    let bytes = &unix[..unix.len().saturating_sub(1)];
    if bytes.first() != Some(&b'/') {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            format!("{}: not an absolute Unix path", path.display()),
        ));
    }
    // A Wine drive letter maps to a `dosdevices/<drive>:` symlink (e.g. C: ->
    // /opt/wineprefix/dosdevices/c:/). That one link is part of Wine's fixed drive mapping, not a
    // user-supplied path component, so open the drive root (following it) and walk only the path
    // below it with O_NOFOLLOW. Drive Z: maps straight to `/`, so it starts at the root.
    let mut start = 0usize;
    let drive = bytes.windows(12).position(|part| part == b"/dosdevices/");
    if let Some(pos) = drive {
        let after = pos + b"/dosdevices/".len();
        if let Some(colon) = bytes[after..].windows(2).position(|part| part == b":/") {
            start = after + colon + 2; // keep the trailing slash
        }
    }
    let start_path = if start == 0 {
        b"/".to_vec()
    } else {
        bytes[..start].to_vec()
    };
    let mut start_z = start_path;
    start_z.push(0);
    let mut dir = unsafe {
        unix_syscall4(
            SYS_OPENAT,
            AT_FDCWD,
            start_z.as_ptr() as i64,
            O_RDONLY | O_DIRECTORY | O_CLOEXEC,
            0,
        )
    };
    if dir < 0 {
        return Err(unix_error(dir));
    }
    let mut result = Ok(());
    let mut made_component = false;
    for component in bytes[start..]
        .split(|byte| *byte == b'/')
        .filter(|part| !part.is_empty())
    {
        made_component = true;
        let mut name = component.to_vec();
        name.push(0);
        let created = unsafe { unix_syscall3(SYS_MKDIRAT, dir, name.as_ptr() as i64, 0o700) };
        if created < 0 && -created != EEXIST {
            result = Err(unix_error(created));
            break;
        }
        let next = unsafe {
            unix_syscall4(
                SYS_OPENAT,
                dir,
                name.as_ptr() as i64,
                O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC,
                0,
            )
        };
        unsafe { unix_syscall2(SYS_CLOSE, dir, 0) };
        dir = -1;
        if next < 0 {
            let errno = -next;
            result = Err(if errno == ELOOP || errno == ENOTDIR {
                io::Error::new(
                    io::ErrorKind::PermissionDenied,
                    format!(
                        "{}: refusing a symlink or non-directory component",
                        path.display()
                    ),
                )
            } else {
                unix_error(next)
            });
            break;
        }
        dir = next;
    }
    if result.is_ok() && made_component {
        let rc = unsafe { unix_syscall2(SYS_FCHMOD, dir, 0o700) };
        if rc < 0 {
            result = Err(unix_error(rc));
        }
    }
    if dir >= 0 {
        unsafe { unix_syscall2(SYS_CLOSE, dir, 0) };
    }
    result
}

#[cfg(windows)]
fn wine_fd_chmod(fd: i32, mode: u32) -> io::Result<()> {
    const SYS_FCHMOD: i64 = 91;
    let rc = unsafe { unix_syscall2(SYS_FCHMOD, i64::from(fd), i64::from(mode)) };
    if rc < 0 {
        Err(unix_error(rc))
    } else {
        Ok(())
    }
}

#[cfg(windows)]
fn wine_fd_close(fd: i32) {
    const SYS_CLOSE: i64 = 3;
    let _ = unsafe { unix_syscall2(SYS_CLOSE, i64::from(fd), 0) };
}

#[cfg(windows)]
fn wine_set_handle_mode(file: &fs::File, mode: u32) -> io::Result<()> {
    if !running_under_wine() {
        return Ok(());
    }
    if !wine_host_is_linux() {
        return Err(io::Error::new(
            io::ErrorKind::Unsupported,
            "Wine host mode checks require a Linux/Proton host",
        ));
    }
    let fd = wine_handle_to_fd(file)?;
    let result = (|| -> io::Result<()> {
        wine_fd_chmod(fd, mode)?;
        let after = u32::from(wine_statx_fd(fd)?.mode) & 0o777;
        if after == mode {
            Ok(())
        } else {
            Err(io::Error::new(
                io::ErrorKind::PermissionDenied,
                format!("Unix mode is {after:o}, expected {mode:o}"),
            ))
        }
    })();
    wine_fd_close(fd);
    result
}

/// Whether a read may use this Unix mode, and whether it is the patch-11 group-readable shape
/// that has to be tightened first. Only group-read (0640 file / 0750 folder) is migratable;
/// group or world write is always refused, because the content may already have been changed by
/// another account. World-read/execute is refused too.
#[cfg(windows)]
fn classify_mode(mode: u32, desired: u32) -> io::Result<Trust> {
    if mode == desired {
        return Ok(Trust::Private);
    }
    if mode & 0o022 != 0 {
        return Err(io::Error::new(
            io::ErrorKind::PermissionDenied,
            format!("Unix mode is {mode:o}; group or world write is not allowed, want {desired:o}"),
        ));
    }
    if mode & 0o007 != 0 {
        return Err(io::Error::new(
            io::ErrorKind::PermissionDenied,
            format!("Unix mode is {mode:o}; world access is not allowed, want {desired:o}"),
        ));
    }
    let group_read = desired | 0o040;
    let group_read_exec = desired | 0o050;
    // Patch 11 wrote 0750 for both files and folders; a file's owner-execute bit is not a
    // security boundary, so that shape is migratable too (group read/execute, no write).
    if mode == group_read || mode == group_read_exec || (desired == 0o600 && mode == 0o750) {
        Ok(Trust::Tightened)
    } else {
        Err(io::Error::new(
            io::ErrorKind::PermissionDenied,
            format!("Unix mode is {mode:o}; expected {desired:o}"),
        ))
    }
}

#[cfg(windows)]
fn wine_mode_state(file: &fs::File, desired: u32) -> io::Result<Trust> {
    if !running_under_wine() {
        return Ok(Trust::Private);
    }
    if !wine_host_is_linux() {
        return Err(io::Error::new(
            io::ErrorKind::Unsupported,
            "Wine host mode checks require a Linux/Proton host",
        ));
    }
    let fd = wine_handle_to_fd(file)?;
    let result = wine_statx_fd(fd)
        .and_then(|identity| classify_mode(u32::from(identity.mode) & 0o777, desired));
    wine_fd_close(fd);
    result
}

#[cfg(windows)]
fn wine_tighten_mode(file: &fs::File, desired: u32) -> io::Result<()> {
    let fd = wine_handle_to_fd(file)?;
    let result = (|| -> io::Result<()> {
        wine_fd_chmod(fd, desired)?;
        let after = u32::from(wine_statx_fd(fd)?.mode) & 0o777;
        if after == desired {
            Ok(())
        } else {
            Err(io::Error::new(
                io::ErrorKind::PermissionDenied,
                format!("Unix mode is {after:o}, expected {desired:o}"),
            ))
        }
    })();
    wine_fd_close(fd);
    result
}

/// The result of the owner/mode check: `Tightened` means the file was patch-11 group-readable
/// (0640) and was changed to 0600 before it was trusted.
#[derive(Clone, Copy, PartialEq, Eq)]
pub(crate) enum Trust {
    Private,
    Tightened,
}

/// Change a file created by us to `0600` on the same handle, before any secret is written.
#[cfg(windows)]
pub(crate) fn set_secret_file_mode(file: &fs::File) -> io::Result<()> {
    wine_set_handle_mode(file, 0o600)
}

/// Wine/Proton: the directory that holds a secret is `0700`. Open the directory itself without
/// following a reparse point, then set and verify the mode on that handle.
#[cfg(windows)]
pub(crate) fn set_secret_dir_mode(path: &Path) -> io::Result<()> {
    use std::os::windows::ffi::OsStrExt;
    use std::os::windows::io::FromRawHandle;

    use windows_sys::Win32::Foundation::INVALID_HANDLE_VALUE;
    use windows_sys::Win32::Storage::FileSystem::{
        CreateFileW, GetFileInformationByHandle, BY_HANDLE_FILE_INFORMATION,
        FILE_ATTRIBUTE_REPARSE_POINT, FILE_FLAG_BACKUP_SEMANTICS, FILE_FLAG_OPEN_REPARSE_POINT,
        FILE_READ_ATTRIBUTES, FILE_SHARE_DELETE, FILE_SHARE_READ, FILE_SHARE_WRITE, OPEN_EXISTING,
        READ_CONTROL,
    };

    if !running_under_wine() {
        return Ok(());
    }
    let wide: Vec<u16> = path.as_os_str().encode_wide().chain([0]).collect();
    let handle = unsafe {
        CreateFileW(
            wide.as_ptr(),
            FILE_READ_ATTRIBUTES | READ_CONTROL,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            std::ptr::null(),
            OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
            std::ptr::null_mut(),
        )
    };
    if handle == INVALID_HANDLE_VALUE {
        return Err(io::Error::last_os_error());
    }
    let file = unsafe { fs::File::from_raw_handle(handle) };
    let mut info = BY_HANDLE_FILE_INFORMATION::default();
    if unsafe { GetFileInformationByHandle(handle, &mut info) } == 0 {
        return Err(io::Error::last_os_error());
    }
    if info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT != 0 {
        return Err(io::Error::new(
            io::ErrorKind::InvalidData,
            "refusing a reparse-point secret folder",
        ));
    }
    wine_verify_handle_path(&file, path, true)?;
    // A folder that already gives group/other write is refused: another account could have
    // planted an entry. patch-11's 0750 and Wine's fresh 0755 are tightened to 0700.
    let fd = wine_handle_to_fd(&file)?;
    let current = wine_statx_fd(fd).map(|identity| u32::from(identity.mode) & 0o777);
    wine_fd_close(fd);
    let current = current?;
    if current & 0o022 != 0 {
        return Err(io::Error::new(
            io::ErrorKind::PermissionDenied,
            format!(
                "{}: Unix mode is {current:o}; group or world write is not allowed on the secret folder",
                path.display()
            ),
        ));
    }
    if current != 0o700 {
        wine_tighten_mode(&file, 0o700)?;
    }
    Ok(())
}

/// Wine (and only Wine) does not persist DACLs. Detect the ntdll export rather than guessing from
/// a version string: native Windows does not export `wine_get_version`.
#[cfg(windows)]
fn running_under_wine() -> bool {
    use windows_sys::Win32::System::LibraryLoader::{GetModuleHandleW, GetProcAddress};

    let module: Vec<u16> = "ntdll.dll\0".encode_utf16().collect();
    let module = unsafe { GetModuleHandleW(module.as_ptr()) };
    if module.is_null() {
        return false;
    }
    let symbol = b"wine_get_version\0";
    unsafe { GetProcAddress(module, symbol.as_ptr()) }.is_some()
}

#[cfg(windows)]
fn volume_has_persistent_acls(file: &fs::File) -> io::Result<bool> {
    use std::os::windows::io::AsRawHandle;

    use windows_sys::Win32::Storage::FileSystem::GetVolumeInformationByHandleW;
    use windows_sys::Win32::System::SystemServices::FILE_PERSISTENT_ACLS;

    let mut flags = 0u32;
    let mut filesystem = [0u16; 64];
    let ok = unsafe {
        GetVolumeInformationByHandleW(
            file.as_raw_handle(),
            std::ptr::null_mut(),
            0,
            std::ptr::null_mut(),
            std::ptr::null_mut(),
            &mut flags,
            filesystem.as_mut_ptr(),
            filesystem.len() as u32,
        )
    };
    if ok == 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(flags & FILE_PERSISTENT_ACLS != 0)
}

#[cfg(windows)]
fn non_persistent_volume(path: &Path) -> io::Error {
    io::Error::new(
        io::ErrorKind::PermissionDenied,
        format!(
            "{}: the volume does not support persistent ACLs; keep room codes and settings on an NTFS volume or under %LOCALAPPDATA%",
            path.display()
        ),
    )
}

/// Host-side exclusive create with `O_NOFOLLOW`, before Wine's `CreateFileW` sees the name. A
/// dangling Unix symlink makes this fail (EEXIST/ELOOP) instead of creating the link target; the
/// file is created empty at `0600`, and the owner-only DACL is applied to the returned handle.
#[cfg(windows)]
fn wine_reserve_new_file(path: &Path) -> io::Result<()> {
    if !running_under_wine() {
        return Ok(());
    }
    if !wine_host_is_linux() {
        return Err(io::Error::new(
            io::ErrorKind::Unsupported,
            "Wine host mode checks require a Linux/Proton host",
        ));
    }
    if !wine_x86_64() {
        return Err(io::Error::new(
            io::ErrorKind::Unsupported,
            "Wine host mode checks require an x86-64 build",
        ));
    }
    const SYS_OPENAT: i64 = 257;
    const SYS_CLOSE: i64 = 3;
    const AT_FDCWD: i64 = -100;
    const O_WRONLY: i64 = 1;
    const O_CREAT: i64 = 0o100;
    const O_EXCL: i64 = 0o200;
    const O_NOFOLLOW: i64 = 0o400000;
    const O_CLOEXEC: i64 = 0o2000000;
    let unix = wine_unix_path(path)?;
    let fd = unsafe {
        unix_syscall4(
            SYS_OPENAT,
            AT_FDCWD,
            unix.as_ptr() as i64,
            O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
            0o600,
        )
    };
    if fd < 0 {
        return Err(unix_error(fd));
    }
    unsafe { unix_syscall2(SYS_CLOSE, fd, 0) };
    Ok(())
}

/// Open the first-run lock, creating it without following a Unix symlink. On Wine the new path is
/// reserved with `O_CREAT|O_EXCL|O_NOFOLLOW`; if it already exists the existing lock is opened and
/// the handle is checked no-follow. Native Windows uses `create_new` with the same fallback.
#[cfg(windows)]
pub(crate) fn open_or_create_lock(path: &Path) -> io::Result<fs::File> {
    let wine = running_under_wine();
    let file = if wine {
        match wine_reserve_new_file(path) {
            Ok(()) => fs::OpenOptions::new().read(true).write(true).open(path)?,
            Err(error) if error.kind() == io::ErrorKind::AlreadyExists => {
                fs::OpenOptions::new().read(true).write(true).open(path)?
            }
            Err(error) => return Err(error),
        }
    } else {
        match fs::OpenOptions::new()
            .create_new(true)
            .read(true)
            .write(true)
            .open(path)
        {
            Ok(file) => file,
            Err(error) if error.kind() == io::ErrorKind::AlreadyExists => {
                fs::OpenOptions::new().read(true).write(true).open(path)?
            }
            Err(error) => return Err(error),
        }
    };
    if wine {
        wine_verify_handle_path(&file, path, false)?;
    }
    set_secret_file_mode(&file)?;
    Ok(file)
}

/// A new file with the token user's protected owner-only DACL applied at `CREATE_NEW` time.
#[cfg(windows)]
pub(crate) fn create_owner_only(path: &Path) -> io::Result<fs::File> {
    use std::os::windows::ffi::OsStrExt;
    use std::os::windows::io::FromRawHandle;

    use windows_sys::Win32::Foundation::{LocalFree, GENERIC_WRITE, INVALID_HANDLE_VALUE};
    use windows_sys::Win32::Security::Authorization::{
        ConvertSidToStringSidW, ConvertStringSecurityDescriptorToSecurityDescriptorW,
        SetSecurityInfo, SDDL_REVISION_1, SE_FILE_OBJECT,
    };
    use windows_sys::Win32::Security::{
        GetSecurityDescriptorDacl, GetSecurityDescriptorOwner, ACL, DACL_SECURITY_INFORMATION,
        OWNER_SECURITY_INFORMATION, PROTECTED_DACL_SECURITY_INFORMATION, PSID, SECURITY_ATTRIBUTES,
    };
    use windows_sys::Win32::Storage::FileSystem::{
        CreateFileW, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, FILE_FLAG_OPEN_REPARSE_POINT,
        FILE_READ_ATTRIBUTES, OPEN_EXISTING, READ_CONTROL,
    };

    let user = current_user_sid()?;
    let mut sid_text: *mut u16 = std::ptr::null_mut();
    if unsafe { ConvertSidToStringSidW(user.sid, &mut sid_text) } == 0 {
        return Err(io::Error::last_os_error());
    }
    let mut sid = String::new();
    let mut index = 0usize;
    loop {
        // SAFETY: ConvertSidToStringSidW returns a NUL-terminated wide string.
        let ch = unsafe { *sid_text.add(index) };
        if ch == 0 {
            break;
        }
        sid.push(char::from_u32(u32::from(ch)).unwrap_or('\u{fffd}'));
        index += 1;
    }
    unsafe { LocalFree(sid_text.cast()) };

    // The explicit owner is the token user, so the file's owner and its single allow ACE agree
    // even when the token's default owner is a group (elevated administrator) or Wine's default.
    let sddl: Vec<u16> = format!("O:{sid}D:PAI(A;;FA;;;{sid})")
        .encode_utf16()
        .chain([0])
        .collect();
    let mut descriptor = std::ptr::null_mut();
    if unsafe {
        ConvertStringSecurityDescriptorToSecurityDescriptorW(
            sddl.as_ptr(),
            SDDL_REVISION_1,
            &mut descriptor,
            std::ptr::null_mut(),
        )
    } == 0
    {
        return Err(io::Error::last_os_error());
    }
    let wine = running_under_wine();
    if wine {
        // On Wine, reserve the name with a host O_CREAT|O_EXCL|O_NOFOLLOW first. A dangling
        // symlink cannot create its target; then open that exact empty file and apply the DACL.
        if let Err(error) = wine_reserve_new_file(path) {
            unsafe { LocalFree(descriptor) };
            return Err(error);
        }
    }
    let attributes = SECURITY_ATTRIBUTES {
        nLength: std::mem::size_of::<SECURITY_ATTRIBUTES>() as u32,
        lpSecurityDescriptor: descriptor,
        bInheritHandle: 0,
    };
    let wide: Vec<u16> = path.as_os_str().encode_wide().chain([0]).collect();
    // SAFETY: `wide` and `attributes` outlive the call; the descriptor is freed afterwards.
    let handle = unsafe {
        CreateFileW(
            wide.as_ptr(),
            GENERIC_WRITE
                | READ_CONTROL
                | FILE_READ_ATTRIBUTES
                | 0x0004_0000 // WRITE_DAC
                | 0x0008_0000, // WRITE_OWNER
            0,
            if wine { std::ptr::null() } else { &attributes },
            if wine { OPEN_EXISTING } else { CREATE_NEW },
            if wine {
                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT
            } else {
                FILE_ATTRIBUTE_NORMAL
            },
            std::ptr::null_mut(),
        )
    };
    if handle == INVALID_HANDLE_VALUE {
        let error = io::Error::last_os_error();
        unsafe { LocalFree(descriptor) };
        if wine {
            let _ = fs::remove_file(path);
        }
        return Err(error);
    }
    // SAFETY: the handle is valid and ownership transfers to `File`.
    let file = unsafe { fs::File::from_raw_handle(handle) };
    // Verify the opened inode is the path BEFORE applying the DACL or fchmod, so a same-uid swap
    // for a raw Unix symlink cannot retarget the owner/DACL/mode to the link target. The secret
    // bytes are not written until every check below passes.
    if let Err(error) = wine_verify_handle_path(&file, path, false) {
        drop(file);
        unsafe { LocalFree(descriptor) };
        let _ = fs::remove_file(path);
        return Err(error);
    }
    if wine {
        // Apply the explicit owner and protected one-ACE DACL to the empty reserved file.
        let mut owner: PSID = std::ptr::null_mut();
        let mut dacl: *mut ACL = std::ptr::null_mut();
        let mut present: i32 = 0;
        let mut defaulted: i32 = 0;
        let owner_ok =
            unsafe { GetSecurityDescriptorOwner(descriptor, &mut owner, &mut defaulted) } != 0;
        let dacl_ok = unsafe {
            GetSecurityDescriptorDacl(descriptor, &mut present, &mut dacl, &mut defaulted)
        } != 0
            && present != 0
            && !dacl.is_null();
        let status = if owner_ok && dacl_ok {
            unsafe {
                SetSecurityInfo(
                    handle,
                    SE_FILE_OBJECT,
                    OWNER_SECURITY_INFORMATION
                        | DACL_SECURITY_INFORMATION
                        | PROTECTED_DACL_SECURITY_INFORMATION,
                    owner,
                    std::ptr::null_mut(),
                    dacl,
                    std::ptr::null_mut(),
                )
            }
        } else {
            windows_sys::Win32::Foundation::ERROR_INVALID_SECURITY_DESCR
        };
        if status != 0 {
            drop(file);
            unsafe { LocalFree(descriptor) };
            let _ = fs::remove_file(path);
            return Err(io::Error::from_raw_os_error(status as i32));
        }
    }
    unsafe { LocalFree(descriptor) };
    // Set and verify the Unix mode on this exact handle before writing anything.
    if let Err(error) = set_secret_file_mode(&file) {
        drop(file);
        let _ = fs::remove_file(path);
        return Err(error);
    }
    // Verify the exact handle before any secret is written. Wine's synthetic DACL is accepted
    // only by `check_owner_only`'s explicit Wine branch; native Windows must see the real DACL.
    if let Err(error) = check_owner_only(&file, path) {
        drop(file);
        let _ = fs::remove_file(path);
        return Err(error);
    }
    Ok(file)
}

/// Verify the open file is owned by this user and has the owner-only DACL: on native Windows a
/// protected DACL with exactly one full-control allow ACE; on Wine, Wine's synthetic
/// SYSTEM-plus-user two-ACE DACL is also accepted (see the module comment). The DACL ACE must be
/// for the token user or the token's default owner, the same rule as the owner.
#[cfg(windows)]
pub(crate) fn check_owner_only_status(file: &fs::File, path: &Path) -> io::Result<Trust> {
    use std::os::windows::io::AsRawHandle;

    use windows_sys::Win32::Foundation::{LocalFree, ERROR_SUCCESS};
    use windows_sys::Win32::Security::Authorization::{GetSecurityInfo, SE_FILE_OBJECT};
    use windows_sys::Win32::Security::{
        AclSizeInformation, GetAce, GetAclInformation, GetSecurityDescriptorControl,
        GetSecurityDescriptorDacl, GetSecurityDescriptorLength, IsValidAcl, ACCESS_ALLOWED_ACE,
        ACE_HEADER, ACL, ACL_SIZE_INFORMATION, DACL_SECURITY_INFORMATION, INHERITED_ACE,
        OWNER_SECURITY_INFORMATION, PSECURITY_DESCRIPTOR, PSID, SE_DACL_PROTECTED,
        SE_SELF_RELATIVE,
    };
    use windows_sys::Win32::Storage::FileSystem::{GetFileType, FILE_ALL_ACCESS, FILE_TYPE_DISK};
    use windows_sys::Win32::System::SystemServices::ACCESS_ALLOWED_ACE_TYPE;

    fn rejected(message: &str) -> io::Error {
        io::Error::new(io::ErrorKind::PermissionDenied, message)
    }

    let user = current_user_sid()?;
    let default_owner = current_owner_sid()?;
    let wine = running_under_wine();
    if unsafe { GetFileType(file.as_raw_handle()) } != FILE_TYPE_DISK {
        return Err(rejected("not a disk file"));
    }
    match volume_has_persistent_acls(file) {
        Ok(true) => {}
        Ok(false) => return Err(non_persistent_volume(path)),
        Err(error) => {
            return Err(io::Error::new(
                error.kind(),
                format!(
                    "{}: cannot inspect the volume ACL support: {error}",
                    path.display()
                ),
            ))
        }
    }

    // The synthetic Wine DACL exposes world bits but not group bits, so it cannot decide the
    // question on its own. Read the real Unix mode first and refuse group/world write and world
    // access before anything is modified; only the patch-11 0640 shape may be tightened, and only
    // after the owner/DACL below have passed.
    let mut trust = Trust::Private;
    if wine {
        trust = wine_mode_state(file, 0o600)?;
    }

    let mut file_owner: PSID = std::ptr::null_mut();
    let mut dacl: *mut ACL = std::ptr::null_mut();
    let mut descriptor: PSECURITY_DESCRIPTOR = std::ptr::null_mut();
    let rc = unsafe {
        GetSecurityInfo(
            file.as_raw_handle(),
            SE_FILE_OBJECT,
            OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
            &mut file_owner,
            std::ptr::null_mut(),
            &mut dacl,
            std::ptr::null_mut(),
            &mut descriptor,
        )
    };
    if rc != ERROR_SUCCESS || descriptor.is_null() {
        if !descriptor.is_null() {
            unsafe { LocalFree(descriptor) };
        }
        return Err(io::Error::from_raw_os_error(rc as i32));
    }
    let result = (|| -> io::Result<()> {
        let length = unsafe { GetSecurityDescriptorLength(descriptor) } as usize;
        if length < std::mem::size_of::<windows_sys::Win32::Security::SECURITY_DESCRIPTOR>() {
            return Err(rejected("security descriptor is too small"));
        }
        let base = descriptor.cast::<u8>();

        let mut control: u16 = 0;
        let mut revision: u32 = 0;
        if unsafe { GetSecurityDescriptorControl(descriptor, &mut control, &mut revision) } == 0 {
            return Err(rejected("cannot read the security descriptor control"));
        }
        if control & SE_SELF_RELATIVE == 0 {
            return Err(rejected("security descriptor is not self-relative"));
        }
        let Some(file_owner) = safe_sid(base, length, file_owner) else {
            return Err(rejected("owner SID is outside the security descriptor"));
        };
        if !is_this_user(file_owner, &user, &default_owner) {
            return Err(rejected("not owned by this user"));
        }
        if control & SE_DACL_PROTECTED == 0 && !wine {
            return Err(rejected("DACL is not protected"));
        }
        let mut present: i32 = 0;
        let mut descriptor_dacl: *mut ACL = std::ptr::null_mut();
        let mut defaulted: i32 = 0;
        if unsafe {
            GetSecurityDescriptorDacl(
                descriptor,
                &mut present,
                &mut descriptor_dacl,
                &mut defaulted,
            )
        } == 0
            || present == 0
            || descriptor_dacl.is_null()
        {
            return Err(rejected("no DACL"));
        }
        let dacl_bytes = descriptor_dacl.cast::<u8>();
        let Some(dacl_offset) = (dacl_bytes as usize).checked_sub(base as usize) else {
            return Err(rejected("DACL is outside the security descriptor"));
        };
        if dacl_offset >= length {
            return Err(rejected("DACL is outside the security descriptor"));
        }
        let dacl_available = length - dacl_offset;
        if dacl_available < std::mem::size_of::<ACL>() {
            return Err(rejected("DACL header is truncated"));
        }
        // GetAclInformation/GetAce trust AclSize and the ACE chain; bound both before calling
        // them, exactly like the C++ verifier.
        let acl_size = unsafe { (*descriptor_dacl).AclSize } as usize;
        if acl_size < std::mem::size_of::<ACL>() || acl_size > dacl_available {
            return Err(rejected("DACL size is outside the security descriptor"));
        }
        if unsafe { IsValidAcl(descriptor_dacl) } == 0 {
            return Err(rejected("invalid DACL"));
        }
        let mut info = ACL_SIZE_INFORMATION::default();
        if unsafe {
            GetAclInformation(
                descriptor_dacl,
                (&mut info as *mut ACL_SIZE_INFORMATION).cast(),
                std::mem::size_of::<ACL_SIZE_INFORMATION>() as u32,
                AclSizeInformation,
            )
        } == 0
        {
            return Err(rejected("cannot read the DACL"));
        }
        let bytes_in_use = info.AclBytesInUse as usize;
        if bytes_in_use < std::mem::size_of::<ACL>() || bytes_in_use > acl_size {
            return Err(rejected("DACL bytes-in-use is outside its size"));
        }
        let protected = control & SE_DACL_PROTECTED != 0;
        if protected {
            if info.AceCount != 1 {
                return Err(rejected("DACL must have exactly one entry"));
            }
        } else if info.AceCount != 2 {
            // Wine's synthetic DACL is SYSTEM plus the user, nothing else.
            return Err(rejected(
                "Wine DACL must have a SYSTEM entry and one user entry",
            ));
        }
        let dacl_end = unsafe { dacl_bytes.add(bytes_in_use) };
        let acl_header_end = unsafe { dacl_bytes.add(std::mem::size_of::<ACL>()) };
        let mut user_aces = 0u32;
        let mut system_aces = 0u32;
        for index in 0..info.AceCount {
            let mut ace: *mut c_void = std::ptr::null_mut();
            if unsafe { GetAce(descriptor_dacl, index, &mut ace) } == 0 || ace.is_null() {
                return Err(rejected("cannot read the DACL entry"));
            }
            let ace_bytes = ace.cast::<u8>();
            if ace_bytes < acl_header_end || ace_bytes >= dacl_end {
                return Err(rejected("DACL entry is outside the ACL"));
            }
            let remaining = (dacl_end as usize) - (ace_bytes as usize);
            if remaining < std::mem::size_of::<ACE_HEADER>() {
                return Err(rejected("DACL entry header is truncated"));
            }
            // SAFETY: the ACE header starts inside the bounded ACL.
            let header = unsafe { &*ace_bytes.cast::<ACE_HEADER>() };
            let ace_size = header.AceSize as usize;
            if ace_size < std::mem::size_of::<ACE_HEADER>() || ace_size > remaining {
                return Err(rejected("DACL entry is too large"));
            }
            if u32::from(header.AceType) != ACCESS_ALLOWED_ACE_TYPE
                || u32::from(header.AceFlags) & INHERITED_ACE != 0
            {
                return Err(rejected("DACL entry is not a direct allow"));
            }
            let sid_offset = std::mem::offset_of!(ACCESS_ALLOWED_ACE, SidStart);
            if ace_size < sid_offset + 8 {
                return Err(rejected("DACL entry is too small"));
            }
            let ace_sid = unsafe { ace_bytes.add(sid_offset).cast::<c_void>() };
            let Some(_) = safe_sid(ace_bytes, ace_size, ace_sid.cast()) else {
                return Err(rejected("DACL entry has an invalid SID"));
            };
            if is_this_user(ace_sid.cast(), &user, &default_owner) {
                user_aces += 1;
            } else if wine && is_system_sid(ace_sid.cast()) {
                system_aces += 1;
            } else {
                return Err(rejected("DACL entry is not for this user"));
            }
            // SAFETY: the ACE is a bounded ACCESS_ALLOWED_ACE (type checked) with enough bytes.
            let allowed = unsafe { &*ace_bytes.cast::<ACCESS_ALLOWED_ACE>() };
            if allowed.Mask & FILE_ALL_ACCESS != FILE_ALL_ACCESS {
                return Err(rejected("DACL entry is not full control"));
            }
        }
        if user_aces != 1 {
            return Err(rejected("DACL entry is not for this user"));
        }
        if (protected && system_aces != 0) || (!protected && system_aces != 1) {
            return Err(rejected("DACL has an unexpected SYSTEM entry"));
        }
        Ok(())
    })();
    unsafe { LocalFree(descriptor) };
    result.map_err(|error| io::Error::new(error.kind(), format!("{}: {error}", path.display())))?;
    Ok(trust)
}

/// Trust the file and tighten a patch-11 0640 file in place. Room codes and other single-secret
/// files use this; `settings.json` uses `check_owner_only_status` and rewrites the whole file so
/// the untrusted command bytes are gone before the next run.
#[cfg(windows)]
pub(crate) fn check_owner_only_trusted(file: &fs::File, path: &Path) -> io::Result<Trust> {
    let trust = check_owner_only_status(file, path)?;
    if trust == Trust::Tightened {
        wine_tighten_mode(file, 0o600)?;
    }
    Ok(trust)
}

#[cfg(windows)]
pub(crate) fn check_owner_only(file: &fs::File, path: &Path) -> io::Result<()> {
    check_owner_only_trusted(file, path).map(|_| ())
}

/// A legacy `<data>/gvnet/room-codes` may be on a FAT32/exFAT stick, which cannot hold an
/// owner/DACL at all. Migration still has to read it. On a persistent-ACL volume (including Wine
/// on ext4/NTFS) keep the strict owner/Unix-mode rule; only the non-persistent volume gets the
/// one-time relaxed read, and the regular-file/reparse check is its trust boundary.
#[cfg(windows)]
pub(crate) fn check_owner_only_legacy_status(file: &fs::File, path: &Path) -> io::Result<Trust> {
    // Only a volume that cannot persist an owner/DACL at all (FAT32/exFAT) gets the one-time
    // relaxed read; Wine on ext4/NTFS uses the normal owner+Unix-mode rule.
    match volume_has_persistent_acls(file) {
        Ok(true) => check_owner_only_status(file, path),
        Ok(false) => Ok(Trust::Private),
        Err(error) => Err(io::Error::new(
            error.kind(),
            format!(
                "{}: cannot inspect the legacy file's volume ACL support: {error}",
                path.display()
            ),
        )),
    }
}

#[cfg(windows)]
pub(crate) fn check_owner_only_legacy_trusted(file: &fs::File, path: &Path) -> io::Result<Trust> {
    let trust = check_owner_only_legacy_status(file, path)?;
    if trust == Trust::Tightened {
        wine_tighten_mode(file, 0o600)?;
    }
    Ok(trust)
}
