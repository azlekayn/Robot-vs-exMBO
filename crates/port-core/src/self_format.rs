//! Reader for the plaintext PS4 SELF / ELF the runtime images are shipped as.
//!
//! Fields come from user dumps, so every offset and size is checked before use: no unchecked
//! arithmetic, no out-of-bounds slicing, no panics. The behaviour mirrors `prepare.parse_self` so
//! phase-3 outputs (and errors) match the Python implementation.

use std::collections::HashMap;
use std::fmt;
use std::fs::{self, File};
use std::io::Read;
use std::path::Path;

use indexmap::IndexMap;

use crate::error::{Error, Result};

pub const MAX_PROBE_IMAGE: u64 = 512 * 1024 * 1024;
pub const HEADER_LEN: u64 = 64;
pub const PHENT: u64 = 56;
pub const ELF_MAGIC: [u8; 4] = [0x7f, b'E', b'L', b'F'];
pub const SELF_MAGIC: [u8; 4] = [b'O', 0x15, b'=', 0x1d];

#[derive(Debug, Clone)]
pub struct ElfHeader {
    pub ident: [u8; 16],
    pub type_: u16,
    pub machine: u16,
    pub version: u32,
    pub entry: u64,
    pub phoff: u64,
    pub shoff: u64,
    pub flags: u32,
    pub ehsize: u16,
    pub phentsize: u16,
    pub phnum: u16,
    pub shentsize: u16,
    pub shnum: u16,
    pub shstrndx: u16,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct ProgramHeader {
    pub type_: u32,
    pub flags: u32,
    pub offset: u64,
    pub vaddr: u64,
    pub paddr: u64,
    pub filesz: u64,
    pub memsz: u64,
    pub align: u64,
}

#[derive(Debug, Clone)]
pub struct SelfSegment {
    pub flags: u64,
    pub offset: u64,
    pub size: u64,
}

#[derive(Debug, Clone)]
pub struct ParsedSelf {
    pub elf: Vec<u8>,
    pub header: ElfHeader,
    pub ph: Vec<ProgramHeader>,
    /// SELF segment table entries (`[]` for a plain ELF).
    pub segments: Vec<SelfSegment>,
    /// Program headers whose file bytes the SELF does not carry.
    pub missing: Vec<usize>,
}

impl fmt::Display for ProgramHeader {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(
            f,
            "type={} flags={} offset={:#x} filesz={:#x} memsz={:#x}",
            self.type_, self.flags, self.offset, self.filesz, self.memsz
        )
    }
}

impl ProgramHeader {
    /// The loadable segment types the PS4 eboot and PRX modules use.
    pub fn is_load(&self) -> bool {
        matches!(self.type_, 1 | 0x6100_0010)
    }
}

/// `prepare.span`: a checked slice of `data`.
pub fn span(data: &[u8], offset: u64, size: u64) -> Result<&[u8]> {
    let start = usize::try_from(offset).map_err(|_| {
        Error::message(format!(
            "out of bounds: {offset:#x}+{size:#x} / {:#x}",
            data.len()
        ))
    })?;
    let length = usize::try_from(size).map_err(|_| {
        Error::message(format!(
            "out of bounds: {offset:#x}+{size:#x} / {:#x}",
            data.len()
        ))
    })?;
    let end = start.checked_add(length).ok_or_else(|| {
        Error::message(format!(
            "out of bounds: {offset:#x}+{size:#x} / {:#x}",
            data.len()
        ))
    })?;
    data.get(start..end).ok_or_else(|| {
        Error::message(format!(
            "out of bounds: {offset:#x}+{size:#x} / {:#x}",
            data.len()
        ))
    })
}

pub fn u16_at(data: &[u8], offset: u64) -> Result<u16> {
    let bytes = span(data, offset, 2)?;
    Ok(u16::from_le_bytes([bytes[0], bytes[1]]))
}

pub fn u32_at(data: &[u8], offset: u64) -> Result<u32> {
    let bytes = span(data, offset, 4)?;
    Ok(u32::from_le_bytes([bytes[0], bytes[1], bytes[2], bytes[3]]))
}

pub fn u64_at(data: &[u8], offset: u64) -> Result<u64> {
    let bytes = span(data, offset, 8)?;
    let mut value = [0u8; 8];
    value.copy_from_slice(bytes);
    Ok(u64::from_le_bytes(value))
}

fn checked_add(left: u64, right: u64) -> Result<u64> {
    left.checked_add(right)
        .ok_or_else(|| Error::message("offset overflow"))
}

fn checked_mul(left: u64, right: u64) -> Result<u64> {
    left.checked_mul(right)
        .ok_or_else(|| Error::message("offset overflow"))
}

/// A zero-filled buffer of `length` bytes, reporting an out-of-memory instead of aborting:
/// a crafted SELF can declare a large image from a tiny file.
pub fn zeroed(length: usize) -> Result<Vec<u8>> {
    let mut buffer = Vec::new();
    buffer
        .try_reserve_exact(length)
        .map_err(|_| Error::message("not enough memory for the probe image"))?;
    buffer.resize(length, 0);
    Ok(buffer)
}

fn file_name(path: &Path) -> String {
    path.file_name()
        .map(|name| name.to_string_lossy().into_owned())
        .unwrap_or_else(|| path.display().to_string())
}

/// `prepare.read_self`: a non-empty file's bytes, naming an empty file the way Python does.
///
/// The file is checked against the 512 MiB probe-image cap before it is read, and the read itself
/// is capped, so a huge (or growing) `eboot.bin` cannot exhaust memory.
pub fn read_self(path: &Path) -> Result<Vec<u8>> {
    let metadata = fs::metadata(path)?;
    if metadata.len() > MAX_PROBE_IMAGE {
        return Err(Error::message(format!(
            "{} is larger than the 512 MiB probe image limit",
            file_name(path)
        )));
    }
    let mut data = Vec::new();
    File::open(path)?
        .take(MAX_PROBE_IMAGE + 1)
        .read_to_end(&mut data)?;
    if data.len() as u64 > MAX_PROBE_IMAGE {
        return Err(Error::message(format!(
            "{} is larger than the 512 MiB probe image limit",
            file_name(path)
        )));
    }
    if data.is_empty() {
        return Err(Error::message(format!(
            "{} is empty (0 bytes): the game files are incomplete",
            file_name(path)
        )));
    }
    Ok(data)
}

fn read_header(data: &[u8], base: u64) -> Result<ElfHeader> {
    let ident = span(data, base, 16)?;
    let mut ident16 = [0u8; 16];
    ident16.copy_from_slice(ident);
    Ok(ElfHeader {
        ident: ident16,
        type_: u16_at(data, checked_add(base, 16)?)?,
        machine: u16_at(data, checked_add(base, 18)?)?,
        version: u32_at(data, checked_add(base, 20)?)?,
        entry: u64_at(data, checked_add(base, 24)?)?,
        phoff: u64_at(data, checked_add(base, 32)?)?,
        shoff: u64_at(data, checked_add(base, 40)?)?,
        flags: u32_at(data, checked_add(base, 48)?)?,
        ehsize: u16_at(data, checked_add(base, 52)?)?,
        phentsize: u16_at(data, checked_add(base, 54)?)?,
        phnum: u16_at(data, checked_add(base, 56)?)?,
        shentsize: u16_at(data, checked_add(base, 58)?)?,
        shnum: u16_at(data, checked_add(base, 60)?)?,
        shstrndx: u16_at(data, checked_add(base, 62)?)?,
    })
}

fn read_program_headers(data: &[u8], base: u64, header: &ElfHeader) -> Result<Vec<ProgramHeader>> {
    let mut ph = Vec::with_capacity(header.phnum as usize);
    for index in 0..u64::from(header.phnum) {
        let offset = checked_add(checked_add(base, header.phoff)?, checked_mul(index, PHENT)?)?;
        ph.push(ProgramHeader {
            type_: u32_at(data, offset)?,
            flags: u32_at(data, checked_add(offset, 4)?)?,
            offset: u64_at(data, checked_add(offset, 8)?)?,
            vaddr: u64_at(data, checked_add(offset, 16)?)?,
            paddr: u64_at(data, checked_add(offset, 24)?)?,
            filesz: u64_at(data, checked_add(offset, 32)?)?,
            memsz: u64_at(data, checked_add(offset, 40)?)?,
            align: u64_at(data, checked_add(offset, 48)?)?,
        });
    }
    Ok(ph)
}

/// `prepare.parse_self`: the ELF image, its header, program headers, SELF segments and the
/// metadata headers the SELF does not carry.
pub fn parse_self(data: &[u8]) -> Result<ParsedSelf> {
    if data.is_empty() {
        return Err(Error::message("empty SELF (0 bytes)"));
    }
    let magic = span(data, 0, 4)?;
    let plain_elf = magic == ELF_MAGIC;
    let (count, base) = if plain_elf {
        (0u64, 0u64)
    } else if magic == SELF_MAGIC {
        let count = u64::from(u16_at(data, 24)?);
        (count, checked_add(32, checked_mul(count, 32)?)?)
    } else {
        return Err(Error::message("expected PS4 SELF or ELF"));
    };
    let header = read_header(data, base)?;
    if header.ident[..7] != [0x7f, b'E', b'L', b'F', 2, 1, 1] || header.machine != 62 {
        return Err(Error::message("expected little-endian x86-64 ELF"));
    }
    if header.phentsize != PHENT as u16 || header.phnum == 0 || header.phnum >= 256 {
        return Err(Error::message("unsupported program headers"));
    }
    let ph = read_program_headers(data, base, &header)?;
    let header_end = checked_add(header.phoff, checked_mul(u64::from(header.phnum), PHENT)?)?;
    let mut end = header_end;
    for program in &ph {
        end = end.max(checked_add(program.offset, program.filesz)?);
    }
    if end > MAX_PROBE_IMAGE {
        return Err(Error::message("probe image exceeds 512 MiB limit"));
    }
    if plain_elf {
        return Ok(ParsedSelf {
            elf: span(data, 0, end)?.to_vec(),
            header,
            ph,
            segments: Vec::new(),
            missing: Vec::new(),
        });
    }
    let end_len =
        usize::try_from(end).map_err(|_| Error::message("probe image exceeds 512 MiB limit"))?;
    let mut elf = zeroed(end_len)?;
    let header_bytes = span(data, base, header_end)?;
    let header_len = usize::try_from(header_end).map_err(|_| Error::message("offset overflow"))?;
    elf[..header_len].copy_from_slice(header_bytes);
    let mut covered = vec![(0u64, header_end)];
    let mut segments = Vec::new();
    for index in 0..count {
        let offset = checked_add(32, checked_mul(index, 32)?)?;
        let flags = u64_at(data, offset)?;
        let segment_offset = u64_at(data, checked_add(offset, 8)?)?;
        let size = u64_at(data, checked_add(offset, 16)?)?;
        let memory = u64_at(data, checked_add(offset, 24)?)?;
        segments.push(SelfSegment {
            flags,
            offset: segment_offset,
            size,
        });
        if flags & 0x800 == 0 {
            continue;
        }
        if flags & 10 != 0 {
            return Err(Error::message(
                "encrypted/compressed SELF segment is unsupported",
            ));
        }
        let segment_index = ((flags >> 20) & 4095) as usize;
        let program = ph
            .get(segment_index)
            .ok_or_else(|| Error::message("invalid segment index"))?;
        if size != program.filesz || size != memory {
            return Err(Error::message("unsupported blocked segment layout"));
        }
        let bytes = span(data, segment_offset, size)?;
        let start = usize::try_from(program.offset)
            .map_err(|_| Error::message("unsupported blocked segment layout"))?;
        let length = usize::try_from(size)
            .map_err(|_| Error::message("unsupported blocked segment layout"))?;
        let destination = elf
            .get_mut(
                start
                    ..start
                        .checked_add(length)
                        .ok_or_else(|| Error::message("offset overflow"))?,
            )
            .ok_or_else(|| Error::message("unsupported blocked segment layout"))?;
        destination.copy_from_slice(bytes);
        covered.push((program.offset, checked_add(program.offset, size)?));
    }
    let mut missing = Vec::new();
    for (index, program) in ph.iter().enumerate() {
        if program.filesz == 0 {
            continue;
        }
        let end = checked_add(program.offset, program.filesz)?;
        let present = covered
            .iter()
            .any(|(start, finish)| *start <= program.offset && end <= *finish);
        if !present {
            missing.push(index);
            if matches!(program.type_, 1 | 2 | 0x6100_0000 | 0x6100_0010) {
                return Err(Error::message(format!(
                    "required segment {index} is unavailable"
                )));
            }
        }
    }
    Ok(ParsedSelf {
        elf,
        header,
        ph,
        segments,
        missing,
    })
}

// ---- Module view used by the link steps ------------------------------------------------
//
// `link_libc.py` / `link_modules.py` read the same SELF as `prepare.py` and then the module's
// dynamic tags, id tables, symbols and relocations. Keeping that decoding here means the two
// steps and `prepare` share one bounded SELF reader; the link steps only add identity resolution
// and the SHA-256 of the source file.

/// No real module has more dynamic entries than this; bounds the tag scan.
pub const MAX_DYNAMIC: usize = 1 << 20;
/// Bounds symbol/relocation tables read from a module.
pub const MAX_SYMBOLS: usize = 1 << 20;
pub const MAX_RELOCATIONS: usize = 1 << 20;
/// Bounds the blob/string table slice.
pub const MAX_BLOB: usize = 256 * 1024 * 1024;

pub const TAG_STRTAB: u64 = 0x6100_0035;
pub const TAG_STRTAB_END: u64 = 0x6100_0037;
pub const TAG_SYMTAB: u64 = 0x6100_0039;
pub const TAG_SYMTAB_END: u64 = 0x6100_003f;
pub const TAG_JMPREL: u64 = 0x6100_0029;
pub const TAG_JMPREL_END: u64 = 0x6100_002d;
pub const TAG_RELA: u64 = 0x6100_002f;
pub const TAG_RELA_END: u64 = 0x6100_0031;

/// One symbol of a module's dynamic symbol table, before identity resolution.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ModuleSymbol {
    pub name: String,
    /// `st_info & 15` (1 = object, 2 = function, 3 = section, 6 = TLS).
    pub kind: u8,
    /// `st_info >> 4` (1 = global, 2 = weak).
    pub binding: u8,
    pub section: u16,
    pub value: u64,
    pub size: u64,
}

/// One relocation: `target`, its type, the symbol index and the addend.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct ModuleRelocation {
    pub target: u64,
    pub kind: u32,
    pub symbol: u32,
    pub addend: i64,
}

/// The full module view: the unwrapped ELF plus the tables the link steps bind from.
#[derive(Debug, Clone)]
pub struct ParsedModule {
    pub elf: Vec<u8>,
    pub header: ElfHeader,
    pub ph: Vec<ProgramHeader>,
    pub segments: Vec<SelfSegment>,
    pub missing: Vec<usize>,
    pub tags: HashMap<u64, u64>,
    pub symbols: Vec<ModuleSymbol>,
    pub relocations: Vec<ModuleRelocation>,
    /// `key -> (name, version)` from the module's library ids.
    pub libraries: IndexMap<String, (String, u16)>,
    /// `key -> (name, version)` from the module's module ids.
    pub modules: IndexMap<String, (String, u16)>,
}

/// `link_libc.encode_id`: the base64-like encoding of a library/module id.
pub fn encode_id(mut value: u64) -> String {
    const ALPHABET: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";
    let mut result = vec![ALPHABET[(value & 63) as usize]];
    value >>= 6;
    while value != 0 {
        result.push(ALPHABET[(value & 63) as usize]);
        value >>= 6;
    }
    result.reverse();
    String::from_utf8(result).unwrap_or_default()
}

fn string_at(strings: &[u8], offset: u64) -> Result<String> {
    let start = usize::try_from(offset).map_err(|_| Error::message("string offset too large"))?;
    let tail = strings
        .get(start..)
        .ok_or_else(|| Error::message("string outside the string table"))?;
    let end = tail
        .iter()
        .position(|&byte| byte == 0)
        .ok_or_else(|| Error::message("unterminated string"))?;
    let text = tail
        .get(..end)
        .ok_or_else(|| Error::message("truncated string"))?;
    if !text.is_ascii() {
        return Err(Error::message("module string is not ASCII"));
    }
    Ok(String::from_utf8_lossy(text).into_owned())
}

fn tag(tags: &HashMap<u64, u64>, tag: u64, what: &str) -> Result<u64> {
    tags.get(&tag)
        .copied()
        .ok_or_else(|| Error::message(format!("module has no {what} tag")))
}

fn table<'a>(
    blob: &'a [u8],
    tags: &HashMap<u64, u64>,
    offset_tag: u64,
    size_tag: u64,
    what: &str,
) -> Result<&'a [u8]> {
    let offset = tag(tags, offset_tag, what)?;
    let size = tag(tags, size_tag, what)?;
    let slice = span(blob, offset, size)?;
    if slice.len() > MAX_BLOB {
        return Err(Error::message(format!("{what} table is too large")));
    }
    Ok(slice)
}

/// Decode the dynamic table, id tables, symbols and relocations of a module SELF/ELF.
pub fn parse_module(data: &[u8]) -> Result<ParsedModule> {
    let parsed = parse_self(data)?;
    let dynamic_header = parsed
        .ph
        .iter()
        .find(|program| program.type_ == 2)
        .ok_or_else(|| Error::message("module has no dynamic segment"))?;
    let dynamic_bytes = span(&parsed.elf, dynamic_header.offset, dynamic_header.filesz)?;
    let mut dynamic = Vec::new();
    let mut at = 0usize;
    while at < dynamic_bytes.len() {
        if dynamic.len() >= MAX_DYNAMIC {
            return Err(Error::message("too many dynamic entries"));
        }
        let entry = dynamic_bytes
            .get(at..at + 16)
            .ok_or_else(|| Error::message("truncated dynamic table"))?;
        let tag = u64_at(entry, 0)?;
        let value = u64_at(entry, 8)?;
        if tag == 0 {
            break;
        }
        dynamic.push((tag, value));
        at += 16;
    }
    let mut tags = HashMap::new();
    for (tag, value) in &dynamic {
        tags.insert(*tag, *value);
    }

    let blob_header = parsed
        .ph
        .iter()
        .find(|program| program.type_ == 0x6100_0000)
        .ok_or_else(|| Error::message("module has no string/blob segment"))?;
    let blob = span(&parsed.elf, blob_header.offset, blob_header.filesz)?;
    if blob.len() > MAX_BLOB {
        return Err(Error::message("module blob is too large"));
    }
    let strings = table(blob, &tags, TAG_STRTAB, TAG_STRTAB_END, "string")?;

    let mut libraries = IndexMap::new();
    let mut modules = IndexMap::new();
    for (tag, value) in &dynamic {
        if !matches!(*tag, 0x6100_0013 | 0x6100_0015 | 0x6100_000d | 0x6100_000f) {
            continue;
        }
        let target = if matches!(*tag, 0x6100_0013 | 0x6100_0015) {
            &mut libraries
        } else {
            &mut modules
        };
        let key = encode_id(value >> 48);
        let identity = (
            string_at(strings, value & 0xffff_ffff)?,
            ((value >> 32) & 0xffff) as u16,
        );
        if let Some(known) = target.get(&key) {
            if known != &identity {
                return Err(Error::message("conflicting module/library IDs"));
            }
        }
        target.insert(key, identity);
    }

    let symbols_bytes = table(blob, &tags, TAG_SYMTAB, TAG_SYMTAB_END, "symbol")?;
    if symbols_bytes.len() / 24 > MAX_SYMBOLS {
        return Err(Error::message("too many symbols"));
    }
    let mut symbols = Vec::with_capacity(symbols_bytes.len() / 24);
    let mut at = 0usize;
    while at + 24 <= symbols_bytes.len() {
        let entry = &symbols_bytes[at..at + 24];
        let info = *entry
            .get(4)
            .ok_or_else(|| Error::message("truncated symbol"))?;
        symbols.push(ModuleSymbol {
            name: string_at(strings, u64::from(u32_at(entry, 0)?))?,
            kind: info & 15,
            binding: info >> 4,
            section: u16_at(entry, 6)?,
            value: u64_at(entry, 8)?,
            size: u64_at(entry, 16)?,
        });
        at += 24;
    }

    let mut relocations = Vec::new();
    for (start, end) in [(TAG_JMPREL, TAG_JMPREL_END), (TAG_RELA, TAG_RELA_END)] {
        let bytes = table(blob, &tags, start, end, "relocation")?;
        if bytes.len() / 24 + relocations.len() > MAX_RELOCATIONS {
            return Err(Error::message("too many relocations"));
        }
        let mut at = 0usize;
        while at + 24 <= bytes.len() {
            let entry = &bytes[at..at + 24];
            let info = u64_at(entry, 8)?;
            let addend = i64::from_le_bytes(
                entry
                    .get(16..24)
                    .ok_or_else(|| Error::message("truncated relocation"))?
                    .try_into()
                    .map_err(|_| Error::message("truncated relocation"))?,
            );
            relocations.push(ModuleRelocation {
                target: u64_at(entry, 0)?,
                kind: (info & 0xffff_ffff) as u32,
                symbol: (info >> 32) as u32,
                addend,
            });
            at += 24;
        }
    }

    Ok(ParsedModule {
        elf: parsed.elf,
        header: parsed.header,
        ph: parsed.ph,
        segments: parsed.segments,
        missing: parsed.missing,
        tags,
        symbols,
        relocations,
        libraries,
        modules,
    })
}

#[cfg(test)]
#[allow(clippy::unwrap_used, clippy::expect_used)]
mod tests {
    use super::*;

    #[test]
    fn rejects_empty_and_foreign_magics() {
        assert!(parse_self(b"").is_err());
        assert!(parse_self(b"nope").is_err());
    }

    #[test]
    fn a_huge_image_is_an_error_not_an_abort() {
        assert!(zeroed(usize::MAX).is_err());
        assert_eq!(zeroed(3).unwrap(), vec![0, 0, 0]);
    }

    #[test]
    fn read_self_refuses_a_file_over_the_cap_before_reading_it() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("eboot.bin");
        File::create(&path)
            .unwrap()
            .set_len(MAX_PROBE_IMAGE + 1)
            .unwrap();
        let error = read_self(&path).unwrap_err();
        assert!(error.to_string().contains("512 MiB"), "{error}");
    }

    #[test]
    fn span_is_bounded() {
        assert!(span(b"abc", 0, 3).is_ok());
        assert!(span(b"abc", 1, 3).is_err());
        assert!(span(b"abc", u64::MAX, 1).is_err());
    }

    fn minimal_elf() -> Vec<u8> {
        let mut elf = vec![0u8; 0x101];
        elf[..7].copy_from_slice(b"\x7fELF\x02\x01\x01");
        elf[16..18].copy_from_slice(&2u16.to_le_bytes());
        elf[18..20].copy_from_slice(&62u16.to_le_bytes());
        elf[20..24].copy_from_slice(&1u32.to_le_bytes());
        elf[32..40].copy_from_slice(&64u64.to_le_bytes());
        elf[52..54].copy_from_slice(&64u16.to_le_bytes());
        elf[54..56].copy_from_slice(&56u16.to_le_bytes());
        elf[56..58].copy_from_slice(&1u16.to_le_bytes());
        elf[64..68].copy_from_slice(&1u32.to_le_bytes());
        elf[68..72].copy_from_slice(&5u32.to_le_bytes());
        elf[72..80].copy_from_slice(&0x100u64.to_le_bytes());
        elf[96..104].copy_from_slice(&1u64.to_le_bytes());
        elf[104..112].copy_from_slice(&1u64.to_le_bytes());
        elf
    }

    #[test]
    fn every_truncation_is_rejected_without_panicking() {
        let elf = minimal_elf();
        for length in 0..=elf.len() {
            let _ = parse_self(&elf[..length]);
        }
        assert!(parse_self(&elf).is_ok());
    }

    #[test]
    fn absurd_header_fields_are_bounded() {
        let mut elf = minimal_elf();
        elf[32..40].copy_from_slice(&u64::MAX.to_le_bytes()); // e_phoff
        assert!(parse_self(&elf).is_err());
        let mut elf = minimal_elf();
        elf[96..104].copy_from_slice(&u64::MAX.to_le_bytes()); // p_filesz
        assert!(parse_self(&elf).is_err());
        let mut elf = minimal_elf();
        elf[56..58].copy_from_slice(&255u16.to_le_bytes()); // e_phnum
        assert!(parse_self(&elf).is_err());
    }
}
