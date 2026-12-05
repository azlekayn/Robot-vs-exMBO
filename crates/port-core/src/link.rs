//! Links used by the layered-update view: `mods.make_link`/`is_link`/`remove_link`, reduced to
//! what `game_update` needs. A link is never followed when a view is removed.

use std::fs;
use std::io;
use std::path::Path;

/// What a view had to copy instead of link (the drive supports neither symlinks nor hard links).
#[derive(Debug, Default, Clone, Copy)]
pub struct Linker {
    pub copied_files: u64,
    pub copied_bytes: u64,
}

impl Linker {
    /// `mods.make_link(link, target)`: a symlink; on Windows a hard link or a mirror when symlinks
    /// are not permitted, recording what had to be copied.
    #[cfg(windows)]
    pub fn make_link(&mut self, link: &Path, target: &Path) -> io::Result<()> {
        match self.symlink(link, target) {
            Ok(()) => Ok(()),
            Err(_) => self.fallback(link, target),
        }
    }

    #[cfg(not(windows))]
    pub fn make_link(&mut self, link: &Path, target: &Path) -> io::Result<()> {
        self.symlink(link, target)
    }

    #[cfg(unix)]
    fn symlink(&mut self, link: &Path, target: &Path) -> io::Result<()> {
        std::os::unix::fs::symlink(target, link)
    }

    #[cfg(windows)]
    fn symlink(&mut self, link: &Path, target: &Path) -> io::Result<()> {
        use std::os::windows::fs::{symlink_dir, symlink_file};
        let created = if target.is_dir() {
            symlink_dir(target, link)
        } else {
            symlink_file(target, link)
        };
        // Some filesystems/Wine report success but create no directory entry. Verify it exists,
        // otherwise the caller mirrors/hard-links instead of silently losing the view.
        created.and_then(|()| fs::symlink_metadata(link).map(|_| ()))
    }

    /// Windows without the symlink privilege: a directory becomes a junction (as Python's
    /// `_winapi.CreateJunction` does); if the filesystem refuses it, mirror the folder with real
    /// directories and hard links. A file is hard-linked, or copied across volumes.
    #[cfg(windows)]
    fn fallback(&mut self, link: &Path, target: &Path) -> io::Result<()> {
        if target.is_dir() {
            if junction::create(link, target).is_ok() {
                return Ok(());
            }
            fs::create_dir_all(link)?;
            for entry in fs::read_dir(target)? {
                let entry = entry?;
                self.make_link(&link.join(entry.file_name()), &entry.path())?;
            }
            return Ok(());
        }
        match fs::hard_link(target, link) {
            Ok(()) => Ok(()),
            Err(_) => {
                fs::copy(target, link)?;
                self.copied_files += 1;
                self.copied_bytes += fs::metadata(target).map(|m| m.len()).unwrap_or(0);
                Ok(())
            }
        }
    }
}

/// `mods.is_link(path)`: a symbolic link or a Windows junction (the mirror fallback is a real
/// folder, not a link).
pub fn is_link(path: &Path) -> bool {
    let Ok(metadata) = fs::symlink_metadata(path) else {
        return false;
    };
    #[cfg(windows)]
    {
        use std::os::windows::fs::MetadataExt;
        if !metadata.file_type().is_symlink()
            && metadata.file_attributes() & FILE_ATTRIBUTE_REPARSE_POINT != 0
        {
            return junction::is_junction(path);
        }
    }
    metadata.file_type().is_symlink()
}

/// `mods.remove_link(path)`: removes the link itself, never its target.
#[cfg(unix)]
pub fn remove_link(path: &Path) -> io::Result<()> {
    fs::remove_file(path)
}

#[cfg(windows)]
pub fn remove_link(path: &Path) -> io::Result<()> {
    if junction::is_junction(path) || fs::metadata(path)?.is_dir() {
        fs::remove_dir(path)
    } else {
        fs::remove_file(path)
    }
}

#[cfg(windows)]
const FILE_ATTRIBUTE_REPARSE_POINT: u32 = 0x400;

/// Directory junction support for Windows without the symlink privilege, matching
/// `_winapi.CreateJunction`: the destination directory is created, then
/// `FSCTL_SET_REPARSE_POINT` installs an `IO_REPARSE_TAG_MOUNT_POINT` reparse point that points
/// at `target`. Every failure is returned so `Linker::fallback` can mirror the folder instead.
#[cfg(windows)]
mod junction {
    use std::ffi::c_void;
    use std::fs;
    use std::io;
    use std::os::windows::ffi::OsStrExt;
    use std::path::{Component, Path, PathBuf};
    use std::ptr;

    use windows_sys::Win32::Foundation::{
        CloseHandle, GetLastError, GENERIC_READ, GENERIC_WRITE, INVALID_HANDLE_VALUE,
    };
    use windows_sys::Win32::Storage::FileSystem::{
        CreateDirectoryW, CreateFileW, FILE_FLAG_BACKUP_SEMANTICS, FILE_FLAG_OPEN_REPARSE_POINT,
        FILE_SHARE_DELETE, FILE_SHARE_READ, FILE_SHARE_WRITE, MAXIMUM_REPARSE_DATA_BUFFER_SIZE,
        OPEN_EXISTING,
    };
    use windows_sys::Win32::System::Ioctl::{FSCTL_GET_REPARSE_POINT, FSCTL_SET_REPARSE_POINT};
    use windows_sys::Win32::System::SystemServices::IO_REPARSE_TAG_MOUNT_POINT;
    use windows_sys::Win32::System::IO::DeviceIoControl;

    /// `_winapi.CreateJunction(src, dst)`: create `link` and point it at `target`.
    pub fn create(link: &Path, target: &Path) -> io::Result<()> {
        let absolute = absolute_path(target)?;
        let buffer = reparse_buffer(&absolute)?;
        let link_wide = wide(link);
        // `_winapi.CreateJunction` calls CreateDirectoryW and fails on any error, including an
        // already existing directory; the Python caller's mirror fallback handles that case.
        let created = unsafe { CreateDirectoryW(link_wide.as_ptr(), ptr::null()) };
        if created == 0 {
            let error = unsafe { GetLastError() };
            return Err(io::Error::from_raw_os_error(error as i32));
        }
        let handle = unsafe {
            CreateFileW(
                link_wide.as_ptr(),
                GENERIC_READ | GENERIC_WRITE,
                0,
                ptr::null(),
                OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                ptr::null_mut(),
            )
        };
        if handle == INVALID_HANDLE_VALUE {
            let error = unsafe { GetLastError() };
            let _ = fs::remove_dir(link);
            return Err(io::Error::from_raw_os_error(error as i32));
        }
        let mut returned = 0u32;
        let ok = unsafe {
            DeviceIoControl(
                handle,
                FSCTL_SET_REPARSE_POINT,
                buffer.as_ptr().cast::<c_void>(),
                buffer.len() as u32,
                ptr::null_mut(),
                0,
                &mut returned,
                ptr::null_mut(),
            )
        };
        if ok == 0 {
            // CloseHandle may overwrite the last-error value.
            let error = unsafe { GetLastError() };
            unsafe { CloseHandle(handle) };
            let _ = fs::remove_dir(link);
            return Err(io::Error::from_raw_os_error(error as i32));
        }
        unsafe { CloseHandle(handle) };
        Ok(())
    }

    /// Whether `path` itself is an `IO_REPARSE_TAG_MOUNT_POINT` junction (never its target).
    pub fn is_junction(path: &Path) -> bool {
        let path_wide = wide(path);
        let handle = unsafe {
            CreateFileW(
                path_wide.as_ptr(),
                GENERIC_READ,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                ptr::null(),
                OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                ptr::null_mut(),
            )
        };
        if handle == INVALID_HANDLE_VALUE {
            return false;
        }
        let mut buffer = vec![0u8; MAXIMUM_REPARSE_DATA_BUFFER_SIZE as usize];
        let mut returned = 0u32;
        let ok = unsafe {
            DeviceIoControl(
                handle,
                FSCTL_GET_REPARSE_POINT,
                ptr::null(),
                0,
                buffer.as_mut_ptr().cast::<c_void>(),
                buffer.len() as u32,
                &mut returned,
                ptr::null_mut(),
            )
        };
        unsafe { CloseHandle(handle) };
        ok != 0
            && returned >= 4
            && u32::from_le_bytes([buffer[0], buffer[1], buffer[2], buffer[3]])
                == IO_REPARSE_TAG_MOUNT_POINT
    }

    /// The `REPARSE_DATA_BUFFER` for a mount point: tag, mount-point header, then
    /// `\??\<target>\0<target>\0` in UTF-16. Shared with the unit test so the layout is checked
    /// without a filesystem that supports reparse points.
    pub fn reparse_buffer(target: &Path) -> io::Result<Vec<u8>> {
        let target = target.to_string_lossy().replace('/', "\\");
        let substitute: Vec<u16> = format!("\\??\\{target}").encode_utf16().collect();
        let print: Vec<u16> = target.encode_utf16().collect();
        let path_len = substitute.len() + 1 + print.len() + 1;
        // CPython's `MountPointReparseBuffer` (Modules/winreparse.h) has no Flags field:
        // the eight header bytes are four USHORTs and PathBuffer starts at absolute offset 16.
        let data_len = 8 + path_len * 2;
        let total = 16 + path_len * 2;
        if total > MAXIMUM_REPARSE_DATA_BUFFER_SIZE as usize {
            return Err(io::Error::new(
                io::ErrorKind::InvalidInput,
                "junction target is too long",
            ));
        }
        let mut buffer = vec![0u8; total];
        buffer[0..4].copy_from_slice(&IO_REPARSE_TAG_MOUNT_POINT.to_le_bytes());
        buffer[4..6].copy_from_slice(&(data_len as u16).to_le_bytes());
        // Reserved (6..8) stays zero. MountPointReparseBuffer:
        buffer[8..10].copy_from_slice(&0u16.to_le_bytes());
        buffer[10..12].copy_from_slice(&((substitute.len() * 2) as u16).to_le_bytes());
        buffer[12..14].copy_from_slice(&(((substitute.len() + 1) * 2) as u16).to_le_bytes());
        buffer[14..16].copy_from_slice(&((print.len() * 2) as u16).to_le_bytes());
        let mut at = 16;
        for unit in substitute
            .iter()
            .copied()
            .chain([0])
            .chain(print.iter().copied())
            .chain([0])
        {
            buffer[at..at + 2].copy_from_slice(&unit.to_le_bytes());
            at += 2;
        }
        Ok(buffer)
    }

    fn absolute_path(path: &Path) -> io::Result<PathBuf> {
        let absolute = if path.is_absolute() {
            path.to_path_buf()
        } else {
            std::env::current_dir()?.join(path)
        };
        let mut out = PathBuf::new();
        for component in absolute.components() {
            match component {
                Component::CurDir => {}
                Component::ParentDir => {
                    out.pop();
                }
                other => out.push(other),
            }
        }
        Ok(out)
    }

    fn wide(path: &Path) -> Vec<u16> {
        path.as_os_str().encode_wide().chain([0]).collect()
    }

    #[cfg(test)]
    #[allow(clippy::unwrap_used, clippy::expect_used)]
    mod tests {
        use super::*;

        #[test]
        fn reparse_buffer_has_the_mount_point_layout() {
            let buffer = reparse_buffer(Path::new(r"C:\game\data")).unwrap();
            let substitute = r"\??\C:\game\data";
            let print = r"C:\game\data";
            let path_len = substitute.len() + 1 + print.len() + 1;
            // `_winapi.CreateJunction` for this target, built with CPython's
            // `MountPointReparseBuffer` from `Modules/winreparse.h`: 8-byte header, four USHORTs,
            // then PathBuffer at offset 16. No Flags field.
            let expected: Vec<u8> = (0..152)
                .step_by(2)
                .map(|at| u8::from_str_radix(&EXPECTED_BUFFER_HEX[at..at + 2], 16).unwrap())
                .collect();
            assert_eq!(buffer, expected);
            assert_eq!(
                u32::from_le_bytes(buffer[0..4].try_into().unwrap()),
                IO_REPARSE_TAG_MOUNT_POINT
            );
            assert_eq!(
                u16::from_le_bytes(buffer[4..6].try_into().unwrap()) as usize,
                8 + path_len * 2
            );
            assert_eq!(buffer.len(), 16 + path_len * 2);
            assert_eq!(u16::from_le_bytes(buffer[8..10].try_into().unwrap()), 0);
            assert_eq!(
                u16::from_le_bytes(buffer[10..12].try_into().unwrap()) as usize,
                substitute.len() * 2
            );
            assert_eq!(
                u16::from_le_bytes(buffer[12..14].try_into().unwrap()) as usize,
                (substitute.len() + 1) * 2
            );
            assert_eq!(
                u16::from_le_bytes(buffer[14..16].try_into().unwrap()) as usize,
                print.len() * 2
            );
            let units: Vec<u16> = buffer[16..]
                .chunks_exact(2)
                .map(|pair| u16::from_le_bytes([pair[0], pair[1]]))
                .collect();
            let expected_units: Vec<u16> = substitute
                .encode_utf16()
                .chain([0])
                .chain(print.encode_utf16())
                .chain([0])
                .collect();
            assert_eq!(units, expected_units);
        }

        const EXPECTED_BUFFER_HEX: &str = "030000a04400000000002000220018005c003f003f005c0043003a005c00670061006d0065005c006400610074006100000043003a005c00670061006d0065005c0064006100740061000000";
    }
}
