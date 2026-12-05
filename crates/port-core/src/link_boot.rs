//! Reader for the G3PROBE2 image `prepare.py` writes, shared by the two link steps.
//!
//! The file is user-derived (the game's eboot): every count, table extent and image slice is
//! bounded before it is used, and the trailer must be exact.
use std::io::{Read, Write};
use std::path::Path;

use crate::link_module::{LinkError, Result};

fn err(message: impl Into<String>) -> LinkError {
    LinkError::new(message)
}

pub const MAGIC: &[u8; 8] = b"G3PROBE2";
pub const HEADER_SIZE: usize = 8 + 6 * 8;
pub const MAX_IMAGE: u64 = 512 * 1024 * 1024;
pub const MAX_SEGMENTS: u64 = 64;
pub const MAX_IMPORTS: u64 = 100_000;
pub const MAX_RELOCATIONS: u64 = 1_000_000;
/// Header + every bounded table + the image.
pub const MAX_BOOT_FILE: u64 =
    MAX_IMAGE + 64 * 24 + MAX_IMPORTS * 128 + MAX_RELOCATIONS * 32 + HEADER_SIZE as u64;
/// Aggregate limits after the bundled modules are added to the eboot's tables.
pub const MAX_LINKED_RELOCATIONS: usize = 2_000_000;
pub const MAX_LINKED_SEGMENTS: usize = 512;
pub const MAX_LINKED_IMPORTS: usize = 200_000;

fn push_relocation_bounded(
    relocs: &mut Vec<BootRelocation>,
    relocation: BootRelocation,
    limit: usize,
) -> Result<()> {
    if relocs.len() >= limit {
        return Err(err("linked relocation table is too large"));
    }
    relocs.push(relocation);
    Ok(())
}

/// Append one relocation, keeping the combined table bounded.
pub fn push_relocation(relocs: &mut Vec<BootRelocation>, relocation: BootRelocation) -> Result<()> {
    push_relocation_bounded(relocs, relocation, MAX_LINKED_RELOCATIONS)
}

/// Append one segment, keeping the combined table bounded.
pub fn push_segment(segments: &mut Vec<[u64; 3]>, segment: [u64; 3]) -> Result<()> {
    if segments.len() >= MAX_LINKED_SEGMENTS {
        return Err(err("linked segment table is too large"));
    }
    segments.push(segment);
    Ok(())
}

/// Append one import name, keeping the combined table bounded.
pub fn push_name(names: &mut Vec<String>, name: String) -> Result<()> {
    if names.len() >= MAX_LINKED_IMPORTS {
        return Err(err("linked import table is too large"));
    }
    names.push(name);
    Ok(())
}

/// Read `out/boot.bin` without trusting its size or type: stat first (no follow, regular file),
/// then read at most `MAX_BOOT_FILE + 1` bytes so a huge or swapped file cannot allocate first.
pub fn read_boot(path: &Path) -> Result<Vec<u8>> {
    let metadata = std::fs::symlink_metadata(path)
        .map_err(|error| err(format!("{}: {error}", path.display())))?;
    if !metadata.file_type().is_file() {
        return Err(err(format!("{}: not a regular file", path.display())));
    }
    if metadata.len() > MAX_BOOT_FILE {
        return Err(err(format!(
            "{}: larger than the {} byte probe limit",
            path.display(),
            MAX_BOOT_FILE
        )));
    }
    let mut data = Vec::new();
    std::fs::File::open(path)
        .and_then(|file| file.take(MAX_BOOT_FILE + 1).read_to_end(&mut data))
        .map_err(|error| err(format!("{}: {error}", path.display())))?;
    if data.len() as u64 > MAX_BOOT_FILE {
        return Err(err("boot.bin is larger than the probe limit"));
    }
    Ok(data)
}

/// Write a text output with Python `Path.write_text`'s Windows newline translation, then the
/// same symlink-safe temp-file + rename.
pub fn write_output_text(path: &Path, text: &str) -> Result<()> {
    #[cfg(windows)]
    let text = text.replace('\n', "\r\n");
    write_output(path, text.as_bytes())
}

/// Write one output file without following a symlink at the destination: write a fresh file in
/// the same directory, then rename it over the name. On Windows the existing name is removed
/// first (rename does not replace); a symlink is removed, never written through.
pub fn write_output(path: &Path, bytes: &[u8]) -> Result<()> {
    let parent = path.parent().unwrap_or_else(|| Path::new("."));
    std::fs::create_dir_all(parent)?;
    let name = path
        .file_name()
        .map(|name| name.to_string_lossy().into_owned())
        .unwrap_or_else(|| "out".to_string());
    let mut attempt = 0u32;
    loop {
        let temp = parent.join(format!(".{name}.{}.{attempt}.tmp", std::process::id()));
        match std::fs::OpenOptions::new()
            .write(true)
            .create_new(true)
            .open(&temp)
        {
            Ok(mut file) => {
                let written = file.write_all(bytes).and_then(|()| file.sync_all());
                drop(file);
                if let Err(error) = written {
                    let _ = std::fs::remove_file(&temp);
                    return Err(error.into());
                }
                #[cfg(windows)]
                {
                    if std::fs::symlink_metadata(path).is_ok() {
                        let _ = std::fs::remove_file(path);
                    }
                }
                return std::fs::rename(&temp, path).map_err(|error| {
                    let _ = std::fs::remove_file(&temp);
                    LinkError::from(error)
                });
            }
            Err(error) if error.kind() == std::io::ErrorKind::AlreadyExists => {
                attempt = attempt.wrapping_add(1);
                if attempt > 10_000 {
                    return Err(err("cannot create a temporary output file"));
                }
            }
            Err(error) => return Err(error.into()),
        }
    }
}

/// A G3PROBE2 relocation row: target, kind, addend, spare (`<QQqq>`).
pub type BootRelocation = (u64, u64, i64, i64);

#[derive(Debug, Clone)]
pub struct BootImage {
    pub size: u64,
    pub entry: u64,
    pub flags: u64,
    /// `(start, size, flags)` rows.
    pub segments: Vec<[u64; 3]>,
    pub names: Vec<String>,
    pub relocs: Vec<BootRelocation>,
    pub image: Vec<u8>,
}

fn need(data: &[u8], pos: usize, size: u64, what: &str) -> Result<()> {
    let end = u64::try_from(pos)
        .ok()
        .and_then(|pos| pos.checked_add(size))
        .ok_or_else(|| err(format!("{what} overflows")))?;
    if end > data.len() as u64 {
        return Err(err(format!("{what} is outside boot.bin")));
    }
    Ok(())
}

fn u64_at(data: &[u8], pos: usize) -> Result<u64> {
    let bytes = data
        .get(pos..pos + 8)
        .ok_or_else(|| err("truncated boot.bin"))?;
    let mut raw = [0u8; 8];
    raw.copy_from_slice(bytes);
    Ok(u64::from_le_bytes(raw))
}

fn i64_at(data: &[u8], pos: usize) -> Result<i64> {
    let bytes = data
        .get(pos..pos + 8)
        .ok_or_else(|| err("truncated boot.bin"))?;
    let mut raw = [0u8; 8];
    raw.copy_from_slice(bytes);
    Ok(i64::from_le_bytes(raw))
}

/// Parse a freshly prepared G3PROBE2 image.
pub fn parse(raw: &[u8]) -> Result<BootImage> {
    if raw.len() as u64 > MAX_BOOT_FILE {
        return Err(err("boot.bin is larger than the probe limit"));
    }
    need(raw, 0, HEADER_SIZE as u64, "boot header")?;
    if raw.get(..8) != Some(MAGIC.as_slice()) {
        return Err(err("linker expects freshly prepared G3PROBE2"));
    }
    let size = u64_at(raw, 8)?;
    let entry = u64_at(raw, 16)?;
    let nsegments = u64_at(raw, 24)?;
    let nrelocs = u64_at(raw, 32)?;
    let nimports = u64_at(raw, 40)?;
    let flags = u64_at(raw, 48)?;
    if size == 0 || size > MAX_IMAGE {
        return Err(err(format!("invalid boot image size {size}")));
    }
    if nsegments == 0 || nsegments > MAX_SEGMENTS {
        return Err(err(format!("invalid segment count {nsegments}")));
    }
    if nimports > MAX_IMPORTS {
        return Err(err(format!("invalid import count {nimports}")));
    }
    if nrelocs > MAX_RELOCATIONS {
        return Err(err(format!("invalid relocation count {nrelocs}")));
    }
    let mut pos = HEADER_SIZE;
    let segment_bytes = nsegments
        .checked_mul(24)
        .ok_or_else(|| err("segment table overflows"))?;
    need(raw, pos, segment_bytes, "segment table")?;
    let mut segments = Vec::with_capacity(nsegments as usize);
    for index in 0..nsegments as usize {
        let at = pos + index * 24;
        segments.push([
            u64_at(raw, at)?,
            u64_at(raw, at + 8)?,
            u64_at(raw, at + 16)?,
        ]);
    }
    pos += segment_bytes as usize;

    let name_bytes = nimports
        .checked_mul(128)
        .ok_or_else(|| err("import table overflows"))?;
    need(raw, pos, name_bytes, "import names")?;
    let mut names = Vec::with_capacity(nimports as usize);
    for index in 0..nimports as usize {
        let at = pos + index * 128;
        let field = raw
            .get(at..at + 128)
            .ok_or_else(|| err("truncated import name"))?;
        let end = field.iter().position(|&byte| byte == 0).unwrap_or(128);
        let name = field
            .get(..end)
            .ok_or_else(|| err("truncated import name"))?;
        names.push(
            std::str::from_utf8(name)
                .map_err(|_| err("import name is not UTF-8"))?
                .to_string(),
        );
    }
    pos += name_bytes as usize;

    let reloc_bytes = nrelocs
        .checked_mul(32)
        .ok_or_else(|| err("relocation table overflows"))?;
    need(raw, pos, reloc_bytes, "relocations")?;
    let mut relocs = Vec::with_capacity(nrelocs as usize);
    for index in 0..nrelocs as usize {
        let at = pos + index * 32;
        relocs.push((
            u64_at(raw, at)?,
            u64_at(raw, at + 8)?,
            i64_at(raw, at + 16)?,
            i64_at(raw, at + 24)?,
        ));
    }
    pos += reloc_bytes as usize;

    need(raw, pos, size, "boot image")?;
    let end = pos
        .checked_add(usize::try_from(size).map_err(|_| err("boot image too large"))?)
        .ok_or_else(|| err("boot image overflows"))?;
    if end != raw.len() {
        return Err(err("unexpected boot trailer"));
    }
    Ok(BootImage {
        size,
        entry,
        flags,
        segments,
        names,
        relocs,
        image: raw[pos..end].to_vec(),
    })
}

/// Round an address up to the 64 KiB placement granularity the loader expects.
pub fn align_64k(value: u64) -> Result<u64> {
    value
        .checked_add(65535)
        .map(|value| value & !65535)
        .ok_or_else(|| err("linked image address overflows"))
}

/// Copy `filesz` bytes from a module segment into the probe image at `base + vaddr`.
pub fn copy_segment(
    image: &mut [u8],
    module: &[u8],
    offset: u64,
    vaddr: u64,
    filesz: u64,
    base: u64,
) -> Result<()> {
    let source =
        crate::self_format::span(module, offset, filesz).map_err(|error| err(error.to_string()))?;
    let start = base
        .checked_add(vaddr)
        .ok_or_else(|| err("module segment address overflows"))?;
    let start = usize::try_from(start).map_err(|_| err("module segment address too large"))?;
    let end = start
        .checked_add(source.len())
        .ok_or_else(|| err("module segment overflows"))?;
    image
        .get_mut(start..end)
        .ok_or_else(|| err("module segment is outside the probe image"))?
        .copy_from_slice(source);
    Ok(())
}

/// `mapped(address, size)` over a module's load segments.
pub fn mapped(loads: &[&crate::link_module::ProgramHeader], address: u64, size: u64) -> bool {
    loads.iter().any(|program| {
        program.vaddr <= address
            && address.checked_add(size).is_some_and(|end| {
                program
                    .vaddr
                    .checked_add(program.memsz)
                    .is_some_and(|limit| end <= limit)
            })
    })
}

/// Rewrite initial-exec `mov rax, fs:[0]` to GS (glibc owns FS on Linux), in executable
/// `PT_LOAD` segments only. Returns how many were patched.
pub fn patch_fs_loads(
    image: &mut [u8],
    ph: &[crate::link_module::ProgramHeader],
    base: u64,
) -> u64 {
    const FS_LOAD: [u8; 9] = [0x64, 0x48, 0x8b, 0x04, 0x25, 0, 0, 0, 0];
    let mut patched = 0u64;
    for program in ph {
        if program.type_ != 1 || program.flags & 1 == 0 {
            continue;
        }
        let Some(start) = base.checked_add(program.vaddr) else {
            continue;
        };
        let Some(end) = start.checked_add(program.filesz) else {
            continue;
        };
        let (Ok(start), Ok(end)) = (usize::try_from(start), usize::try_from(end)) else {
            continue;
        };
        if start >= end || end > image.len() {
            continue;
        }
        let mut at = start;
        while at + FS_LOAD.len() <= end {
            if image.get(at..at + FS_LOAD.len()) == Some(FS_LOAD.as_slice()) {
                if let Some(byte) = image.get_mut(at) {
                    *byte = 0x65;
                    patched += 1;
                }
                at += FS_LOAD.len();
            } else {
                at += 1;
            }
        }
    }
    patched
}

/// `(.eh_frame, .eh_frame_hdr, .eh_frame size)` for the image at `base`, or zeros when the
/// module has none. Malformed headers/records return zeros instead of walking out of the image.
pub fn unwind_sections(
    image: &[u8],
    base: u64,
    ph: &[crate::link_module::ProgramHeader],
) -> (u64, u64, u64) {
    let Some(header) = ph.iter().find(|program| program.type_ == 0x6474e550) else {
        return (0, 0, 0);
    };
    let Some(header_start) = base.checked_add(header.vaddr) else {
        return (0, 0, 0);
    };
    if header.filesz < 16 {
        return (0, 0, 0);
    }
    let Some(header_end) = header_start.checked_add(16) else {
        return (0, 0, 0);
    };
    let Ok(header_start) = usize::try_from(header_start) else {
        return (0, 0, 0);
    };
    if header_end > image.len() as u64 {
        return (0, 0, 0);
    }
    let Some(encoding) = image.get(header_start + 1).copied() else {
        return (0, 0, 0);
    };
    let eh_frame = match encoding {
        0x1b => {
            let Some(raw) = image.get(header_start + 4..header_start + 8) else {
                return (0, 0, 0);
            };
            let offset = i32::from_le_bytes([raw[0], raw[1], raw[2], raw[3]]) as i64;
            let at = (header_start as i64 + 4).checked_add(offset);
            match at.and_then(|at| u64::try_from(at).ok()) {
                Some(at) => at,
                None => return (0, 0, 0),
            }
        }
        0x03 => {
            let Some(raw) = image.get(header_start + 4..header_start + 8) else {
                return (0, 0, 0);
            };
            let offset = u32::from_le_bytes([raw[0], raw[1], raw[2], raw[3]]) as u64;
            match base.checked_add(offset) {
                Some(at) => at,
                None => return (0, 0, 0),
            }
        }
        _ => return (0, 0, 0),
    };
    let Ok(mut at) = usize::try_from(eh_frame) else {
        return (0, 0, 0);
    };
    while at.checked_add(4).is_some_and(|end| end <= image.len()) {
        let Some(end) = at.checked_add(4) else {
            return (0, 0, 0);
        };
        let Some(raw) = image.get(at..end) else {
            return (0, 0, 0);
        };
        let length = u32::from_le_bytes([raw[0], raw[1], raw[2], raw[3]]) as u64;
        if length == 0 {
            at += 4;
            break;
        }
        let advance = if length == 0xffff_ffff {
            let (Some(start), Some(end)) = (at.checked_add(4), at.checked_add(12)) else {
                return (0, 0, 0);
            };
            let Some(raw) = image.get(start..end) else {
                return (0, 0, 0);
            };
            let mut bytes = [0u8; 8];
            bytes.copy_from_slice(raw);
            match u64::from_le_bytes(bytes).checked_add(8) {
                Some(length) => length,
                None => return (0, 0, 0),
            }
        } else {
            length
        };
        let Some(next) = at
            .checked_add(4)
            .and_then(|at| at.checked_add(usize::try_from(advance).ok()?))
        else {
            return (0, 0, 0);
        };
        at = next;
    }
    let size = at.saturating_sub(eh_frame as usize) as u64;
    (eh_frame, header_start as u64, size)
}

#[cfg(test)]
#[allow(clippy::unwrap_used, clippy::expect_used)]
mod tests {
    use super::*;

    fn package(code: &[u8], names: &[&str], capabilities: u64) -> Vec<u8> {
        let image = {
            let mut image = code.to_vec();
            image.resize(4096, 0);
            image
        };
        let mut out = Vec::new();
        out.extend_from_slice(MAGIC);
        out.extend_from_slice(&(image.len() as u64).to_le_bytes());
        out.extend_from_slice(&0u64.to_le_bytes());
        out.extend_from_slice(&1u64.to_le_bytes());
        out.extend_from_slice(&0u64.to_le_bytes());
        out.extend_from_slice(&(names.len() as u64).to_le_bytes());
        out.extend_from_slice(&capabilities.to_le_bytes());
        out.extend_from_slice(&0u64.to_le_bytes());
        out.extend_from_slice(&(image.len() as u64).to_le_bytes());
        out.extend_from_slice(&5u64.to_le_bytes());
        for name in names {
            let mut field = [0u8; 128];
            field[..name.len()].copy_from_slice(name.as_bytes());
            out.extend_from_slice(&field);
        }
        out.extend_from_slice(&image);
        out
    }

    #[test]
    fn parses_the_g3probe2_package() {
        let boot = parse(&package(b"\xc3", &["fixture#q#q"], 1)).unwrap();
        assert_eq!(boot.size, 4096);
        assert_eq!(boot.names, vec!["fixture#q#q"]);
        assert_eq!(boot.segments, vec![[0, 4096, 5]]);
        assert_eq!(boot.image[0], 0xc3);
    }

    #[test]
    fn rejects_a_bad_magic_or_trailer() {
        let mut data = package(b"\xc3", &[], 1);
        data[0] = b'X';
        assert!(parse(&data).is_err());
        let mut data = package(b"\xc3", &[], 1);
        data.push(0);
        assert!(parse(&data).is_err());
    }

    #[test]
    fn the_relocation_cap_is_checked_on_every_append() {
        let mut relocs = Vec::new();
        push_relocation_bounded(&mut relocs, (1, 0, 0, 0), 1).unwrap();
        let error = push_relocation_bounded(&mut relocs, (2, 0, 0, 0), 1).unwrap_err();
        assert!(error.message().contains("too large"));
    }

    #[test]
    fn boot_reads_reject_oversize_and_non_regular_files() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("boot.bin");
        let file = std::fs::File::create(&path).unwrap();
        file.set_len(MAX_BOOT_FILE + 1).unwrap();
        let error = read_boot(&path).unwrap_err();
        assert!(error.message().contains("probe limit"));
        assert!(read_boot(&dir.path().join("missing")).is_err());
        #[cfg(unix)]
        {
            let real = dir.path().join("real.bin");
            std::fs::write(&real, b"x").unwrap();
            let link = dir.path().join("link.bin");
            std::os::unix::fs::symlink(&real, &link).unwrap();
            let error = read_boot(&link).unwrap_err();
            assert!(error.message().contains("not a regular file"));
        }
    }

    #[cfg(unix)]
    #[test]
    fn output_writes_replace_a_symlink_instead_of_following_it() {
        let dir = tempfile::tempdir().unwrap();
        let outside = dir.path().join("outside");
        std::fs::write(&outside, b"keep").unwrap();
        let target = dir.path().join("output.bin");
        std::os::unix::fs::symlink(&outside, &target).unwrap();
        write_output(&target, b"new").unwrap();
        assert_eq!(std::fs::read(&outside).unwrap(), b"keep");
        assert!(!std::fs::symlink_metadata(&target)
            .unwrap()
            .file_type()
            .is_symlink());
        assert_eq!(std::fs::read(&target).unwrap(), b"new");
    }

    #[test]
    fn fs_loads_are_patched_only_in_executable_segments() {
        let load = [0x64, 0x48, 0x8b, 0x04, 0x25, 0, 0, 0, 0];
        let mut image = Vec::from(load);
        image.push(0x90);
        image.extend_from_slice(&load);
        image.resize(64, 0);
        let executable = crate::link_module::ProgramHeader {
            type_: 1,
            flags: 5,
            offset: 0,
            vaddr: 0,
            paddr: 0,
            filesz: 64,
            memsz: 64,
            align: 0,
        };
        let data = crate::link_module::ProgramHeader {
            flags: 6,
            ..executable
        };
        assert_eq!(patch_fs_loads(&mut image, &[executable], 0), 2);
        assert_eq!(image[0], 0x65);
        assert_eq!(image[10], 0x65);
        let mut image = load.to_vec();
        image.resize(64, 0);
        assert_eq!(patch_fs_loads(&mut image, &[data], 0), 0);
        assert_eq!(image[0], 0x64);
    }
}
