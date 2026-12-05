//! `scripts/prepare.py`: SELF/ELF parsing and the three boot images (`boot.bin`, `eboot.elf`,
//! `entry.bin`) plus `analysis.json`.
//!
//! The source is a user dump. Every header field is bounded and every image write is checked;
//! the only output location is the caller's `--out` directory.

use std::collections::HashMap;
use std::ffi::OsString;
use std::fs;
use std::path::{Path, PathBuf};

use indexmap::IndexMap;
use serde_json::{Map, Value};
use sha1::{Digest as Sha1Digest, Sha1};
use sha2::Sha256;

use crate::error::{Error, Result};
use crate::io as files;
use crate::py;
use crate::self_format::{span, u16_at, u32_at, u64_at, ParsedSelf, ProgramHeader};
use crate::sfo;

pub const STEP: &str = "prepare";
const MAX_PROBE_IMAGE: u64 = 512 * 1024 * 1024;
/// Table-count ceilings for the derived vectors: the real dump has 979 symbols, 332,177
/// relocations and 35 dynamic entries. Anything near these limits is not a probe image.
const MAX_SYMBOLS: usize = 1 << 20;
const MAX_RELOCATIONS: usize = 4 << 20;
const MAX_DYNAMIC_ENTRIES: usize = 1 << 16;
const SALT: [u8; 16] = [
    0x51, 0x8d, 0x64, 0xa6, 0x35, 0xde, 0xd8, 0xc1, 0xe6, 0xb0, 0x39, 0xb1, 0xc3, 0xe5, 0x52, 0x30,
];
const BASE64: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

fn sha256_hex(bytes: &[u8]) -> String {
    let mut hasher = Sha256::new();
    hasher.update(bytes);
    format!("{:x}", hasher.finalize())
}

fn bytes_hex(bytes: &[u8]) -> String {
    let mut out = String::with_capacity(bytes.len() * 2);
    for byte in bytes {
        out.push_str(&format!("{byte:02x}"));
    }
    out
}

/// Base64 of eight bytes without padding (the 11 characters a PS4 NID embeds).
fn base64_no_pad(bytes: &[u8]) -> String {
    let mut out = String::with_capacity(bytes.len().div_ceil(3) * 4);
    for chunk in bytes.chunks(3) {
        let b0 = chunk[0] as u32;
        let b1 = chunk.get(1).copied().unwrap_or(0) as u32;
        let b2 = chunk.get(2).copied().unwrap_or(0) as u32;
        let combined = (b0 << 16) | (b1 << 8) | b2;
        out.push(BASE64[((combined >> 18) & 0x3f) as usize] as char);
        out.push(BASE64[((combined >> 12) & 0x3f) as usize] as char);
        if chunk.len() > 1 {
            out.push(BASE64[((combined >> 6) & 0x3f) as usize] as char);
        }
        if chunk.len() > 2 {
            out.push(BASE64[(combined & 0x3f) as usize] as char);
        }
    }
    out
}

/// `prepare.nid(name)`: SHA-1 of the symbol name and the PS4 salt, first eight bytes reversed,
/// base64 without padding, `/` spelled `-`.
pub fn nid(name: &str) -> String {
    let mut hasher = Sha1::new();
    hasher.update(name.as_bytes());
    hasher.update(SALT);
    let digest = hasher.finalize();
    let mut first = [0u8; 8];
    first.copy_from_slice(&digest[..8]);
    first.reverse();
    base64_no_pad(&first).replace('/', "-")
}

#[derive(Debug, Clone)]
struct Symbol {
    name: String,
    type_: u8,
    section: u16,
    value: u64,
}

/// `prepare.inspect_libc(path)`: the `_init_env` / `_ZNSt8ios_base4InitC1Ev` evidence.
pub fn inspect_libc(path: &Path) -> Result<Value> {
    let source = crate::self_format::read_self(path)?;
    let parsed = crate::self_format::parse_self(&source)?;
    inspect_libc_parsed(&source, &parsed)
}

fn inspect_libc_parsed(source: &[u8], parsed: &ParsedSelf) -> Result<Value> {
    let elf = &parsed.elf;
    let ph = &parsed.ph;
    let dynamic = ph
        .iter()
        .find(|program| program.type_ == 2)
        .ok_or_else(|| Error::message("library has no dynamic segment"))?;
    let mut tags: IndexMap<u64, u64> = IndexMap::new();
    let dynamic_end = dynamic
        .offset
        .checked_add(dynamic.filesz)
        .ok_or_else(|| Error::message("offset overflow"))?;
    let mut position = dynamic.offset;
    while position < dynamic_end {
        let tag = u64_at(elf, position)?;
        let value = u64_at(
            elf,
            position
                .checked_add(8)
                .ok_or_else(|| Error::message("offset overflow"))?,
        )?;
        tags.insert(tag, value);
        position = position
            .checked_add(16)
            .ok_or_else(|| Error::message("offset overflow"))?;
    }
    let library = ph
        .iter()
        .find(|program| program.type_ == 0x6100_0000)
        .ok_or_else(|| Error::message("library segment missing"))?;
    let blob = span(elf, library.offset, library.filesz)?;
    let strings = span(
        blob,
        *tags
            .get(&0x6100_0035)
            .ok_or_else(|| Error::message("missing string table offset"))?,
        *tags
            .get(&0x6100_0037)
            .ok_or_else(|| Error::message("missing string table size"))?,
    )?;
    let symbols = span(
        blob,
        *tags
            .get(&0x6100_0039)
            .ok_or_else(|| Error::message("missing symbol table offset"))?,
        *tags
            .get(&0x6100_003f)
            .ok_or_else(|| Error::message("missing symbol table size"))?,
    )?;
    let mut evidence = Map::new();
    evidence.insert("sha256".to_string(), Value::String(sha256_hex(source)));
    evidence.insert("init_env_is_ret".to_string(), Value::Bool(false));
    let init_env = nid("_init_env");
    let ios_base = nid("_ZNSt8ios_base4InitC1Ev");
    let mut position = 0usize;
    while position < symbols.len() {
        let name = u32_at(symbols, position as u64)?;
        let info = *symbols
            .get(position + 4)
            .ok_or_else(|| Error::message("bad symbol table size"))?;
        let section = u16_at(symbols, position as u64 + 6)?;
        let value = u64_at(symbols, position as u64 + 8)?;
        let size = u64_at(symbols, position as u64 + 16)?;
        // Python validates that the name starts inside the string table before finding its NUL.
        span(strings, u64::from(name), 1)?;
        let symbol = read_cstr(strings, u64::from(name))?;
        let key = symbol.split('#').next().unwrap_or("");
        if (key != init_env && key != ios_base) || section == 0 || info & 15 != 2 {
            position = position
                .checked_add(24)
                .ok_or_else(|| Error::message("offset overflow"))?;
            continue;
        }
        let program = ph
            .iter()
            .find(|program| {
                program.type_ == 1
                    && program.flags & 1 != 0
                    && program.vaddr <= value
                    && value < program.vaddr.saturating_add(program.filesz)
            })
            .ok_or_else(|| Error::message("symbol outside executable segment"))?;
        let code_offset = program
            .offset
            .checked_add(value - program.vaddr)
            .ok_or_else(|| Error::message("offset overflow"))?;
        let code = span(elf, code_offset, size)?;
        if key == init_env {
            evidence.insert("symbol".to_string(), Value::String(symbol));
            evidence.insert("address".to_string(), Value::String(format!("{value:#x}")));
            evidence.insert("size".to_string(), Value::from(size));
            evidence.insert("bytes".to_string(), Value::String(bytes_hex(code)));
            evidence.insert("init_env_is_ret".to_string(), Value::Bool(code == [0xc3]));
        } else {
            let mut ios = Map::new();
            ios.insert("symbol".to_string(), Value::String(symbol));
            ios.insert("address".to_string(), Value::String(format!("{value:#x}")));
            ios.insert("size".to_string(), Value::from(size));
            ios.insert("code_sha256".to_string(), Value::String(sha256_hex(code)));
            ios.insert(
                "name".to_string(),
                Value::String("_ZNSt8ios_base4InitC1Ev".to_string()),
            );
            evidence.insert("ios_base_init".to_string(), Value::Object(ios));
        }
        position = position
            .checked_add(24)
            .ok_or_else(|| Error::message("offset overflow"))?;
    }
    Ok(Value::Object(evidence))
}

fn read_cstr(data: &[u8], offset: u64) -> Result<String> {
    span(data, offset, 1)?;
    let start = usize::try_from(offset).map_err(|_| Error::message("string offset overflow"))?;
    let tail = &data[start..];
    let end = tail
        .iter()
        .position(|byte| *byte == 0)
        .ok_or_else(|| Error::message("unterminated string"))?;
    if !tail[..end].is_ascii() {
        return Err(Error::message("symbol name is not ASCII"));
    }
    std::str::from_utf8(&tail[..end])
        .map(str::to_string)
        .map_err(|error| Error::message(format!("{error}")))
}

fn mapped(loads: &[&ProgramHeader], address: u64, size: u64) -> bool {
    let Some(end) = address.checked_add(size) else {
        return false;
    };
    loads.iter().any(|program| {
        program.vaddr <= address && end <= program.vaddr.saturating_add(program.memsz)
    })
}

fn push_u64(buffer: &mut Vec<u8>, value: u64) {
    buffer.extend_from_slice(&value.to_le_bytes());
}

fn push_i64(buffer: &mut Vec<u8>, value: i64) {
    buffer.extend_from_slice(&value.to_le_bytes());
}

fn sfo_to_json(values: &sfo::Sfo) -> Value {
    let mut map = Map::new();
    for (key, value) in values.iter() {
        let value = match value {
            sfo::SfoValue::Int(number) => Value::from(*number),
            sfo::SfoValue::Text(text) => Value::String(text.clone()),
        };
        map.insert(key.clone(), value);
    }
    Value::Object(map)
}

fn program_header_json(program: &ProgramHeader) -> Value {
    let mut map = Map::new();
    map.insert("type".to_string(), Value::from(program.type_));
    map.insert("flags".to_string(), Value::from(program.flags));
    map.insert("offset".to_string(), Value::from(program.offset));
    map.insert("vaddr".to_string(), Value::from(program.vaddr));
    map.insert("paddr".to_string(), Value::from(program.paddr));
    map.insert("filesz".to_string(), Value::from(program.filesz));
    map.insert("memsz".to_string(), Value::from(program.memsz));
    map.insert("align".to_string(), Value::from(program.align));
    Value::Object(map)
}

fn format_thousands(value: u64) -> String {
    let digits = value.to_string();
    let mut out = String::with_capacity(digits.len() + digits.len() / 3);
    for (index, digit) in digits.chars().enumerate() {
        if index > 0 && (digits.len() - index).is_multiple_of(3) {
            out.push(',');
        }
        out.push(digit);
    }
    out
}

fn add_resource(
    directory: &Path,
    root: &Path,
    counts: &mut IndexMap<String, u64>,
    total: &mut u64,
) -> Result<()> {
    let entries = match fs::read_dir(directory) {
        Ok(entries) => entries,
        Err(error) if error.kind() == std::io::ErrorKind::NotFound => return Ok(()),
        Err(error) => return Err(error.into()),
    };
    for entry in entries {
        let entry = entry?;
        let path = entry.path();
        // `Path.is_file()`/`is_dir()` are False for a broken link: skip it instead of failing
        // the whole dump (a mod or a dump can carry a dead symlink).
        let metadata = match fs::metadata(&path) {
            Ok(metadata) => metadata,
            Err(_) => continue,
        };
        if metadata.is_dir() {
            add_resource(&path, root, counts, total)?;
        } else if metadata.is_file() {
            let relative = path
                .strip_prefix(root)
                .map_err(|_| Error::message("resource outside dvdroot_ps4"))?;
            let first = relative
                .components()
                .next()
                .map(|component| component.as_os_str().to_string_lossy().into_owned())
                .unwrap_or_default();
            *counts.entry(first).or_insert(0) += 1;
            *total = total
                .checked_add(metadata.len())
                .ok_or_else(|| Error::message("resource size overflow"))?;
        }
    }
    Ok(())
}

/// `prepare.prepare(game, out)`.
pub fn prepare(game: &Path, out: &Path) -> Result<()> {
    let source = crate::self_format::read_self(&game.join("eboot.bin"))?;
    let parsed = crate::self_format::parse_self(&source)?;
    let elf = &parsed.elf;
    let header = &parsed.header;
    let ph = &parsed.ph;
    let loads: Vec<&ProgramHeader> = ph
        .iter()
        .filter(|program| matches!(program.type_, 1 | 0x6100_0010))
        .collect();
    let mut size = 0u64;
    for program in &loads {
        size = size.max(
            program
                .vaddr
                .checked_add(program.memsz)
                .ok_or_else(|| Error::message("segment size overflow"))?,
        );
    }
    if size == 0 || size > MAX_PROBE_IMAGE || !mapped(&loads, header.entry, 1) {
        return Err(Error::message("invalid memory image"));
    }
    let image_len = usize::try_from(size).map_err(|_| Error::message("invalid memory image"))?;
    let mut image = crate::self_format::zeroed(image_len)?;
    for program in &loads {
        if program.filesz > program.memsz {
            return Err(Error::message("segment file size exceeds memory size"));
        }
        let bytes = span(elf, program.offset, program.filesz)?;
        let start =
            usize::try_from(program.vaddr).map_err(|_| Error::message("invalid memory image"))?;
        let length =
            usize::try_from(program.filesz).map_err(|_| Error::message("invalid memory image"))?;
        let end = start
            .checked_add(length)
            .ok_or_else(|| Error::message("invalid memory image"))?;
        let destination = image
            .get_mut(start..end)
            .ok_or_else(|| Error::message("invalid memory image"))?;
        destination.copy_from_slice(bytes);
    }
    let dynamic = ph
        .iter()
        .find(|program| program.type_ == 2)
        .ok_or_else(|| Error::message("no dynamic segment"))?;
    if dynamic.filesz / 16 > MAX_DYNAMIC_ENTRIES as u64 {
        return Err(Error::message("dynamic table is too large"));
    }
    let mut dyn_entries: Vec<(u64, u64)> = Vec::new();
    let dynamic_end = dynamic
        .offset
        .checked_add(dynamic.filesz)
        .ok_or_else(|| Error::message("offset overflow"))?;
    let mut position = dynamic.offset;
    while position < dynamic_end {
        let tag = u64_at(elf, position)?;
        let value = u64_at(
            elf,
            position
                .checked_add(8)
                .ok_or_else(|| Error::message("offset overflow"))?,
        )?;
        if tag == 0 {
            break;
        }
        dyn_entries.push((tag, value));
        position = position
            .checked_add(16)
            .ok_or_else(|| Error::message("offset overflow"))?;
    }
    let mut tags: IndexMap<u64, u64> = IndexMap::new();
    for (tag, value) in &dyn_entries {
        tags.insert(*tag, *value);
    }
    let library = ph
        .iter()
        .find(|program| program.type_ == 0x6100_0000)
        .ok_or_else(|| Error::message("library segment missing"))?;
    let blob = span(elf, library.offset, library.filesz)?;
    let strings = span(
        blob,
        *tags
            .get(&0x6100_0035)
            .ok_or_else(|| Error::message("missing string table offset"))?,
        *tags
            .get(&0x6100_0037)
            .ok_or_else(|| Error::message("missing string table size"))?,
    )?;
    let symbol_table = span(
        blob,
        *tags
            .get(&0x6100_0039)
            .ok_or_else(|| Error::message("missing symbol table offset"))?,
        *tags
            .get(&0x6100_003f)
            .ok_or_else(|| Error::message("missing symbol table size"))?,
    )?;
    if symbol_table.len() % 24 != 0 {
        return Err(Error::message("bad symbol table size"));
    }
    let symbol_count = symbol_table.len() / 24;
    if symbol_count > MAX_SYMBOLS {
        return Err(Error::message("symbol table is too large"));
    }
    let mut symbols = Vec::new();
    symbols
        .try_reserve(symbol_count)
        .map_err(|_| Error::message("not enough memory for the symbol table"))?;
    let mut symbol_position = 0usize;
    while symbol_position < symbol_table.len() {
        let name = u32_at(symbol_table, symbol_position as u64)?;
        let info = *symbol_table
            .get(symbol_position + 4)
            .ok_or_else(|| Error::message("bad symbol table size"))?;
        let section = u16_at(symbol_table, symbol_position as u64 + 6)?;
        let value = u64_at(symbol_table, symbol_position as u64 + 8)?;
        let _size = u64_at(symbol_table, symbol_position as u64 + 16)?;
        symbols.push(Symbol {
            name: read_cstr(strings, u64::from(name))?,
            type_: info & 15,
            section,
            value,
        });
        symbol_position = symbol_position
            .checked_add(24)
            .ok_or_else(|| Error::message("offset overflow"))?;
    }
    let mut relocs: Vec<(u64, u64, i64, i64)> = Vec::new();
    let mut counts: IndexMap<u64, u64> = IndexMap::new();
    let mut imports: IndexMap<u64, u64> = IndexMap::new();
    for (offset_tag, size_tag) in [(0x6100_0029u64, 0x6100_002du64), (0x6100_002f, 0x6100_0031)] {
        let table = span(
            blob,
            *tags
                .get(&offset_tag)
                .ok_or_else(|| Error::message("missing relocation table"))?,
            *tags
                .get(&size_tag)
                .ok_or_else(|| Error::message("missing relocation table size"))?,
        )?;
        if table.len() % 24 != 0 {
            return Err(Error::message("bad relocation table size"));
        }
        let table_count = table.len() / 24;
        if relocs
            .len()
            .checked_add(table_count)
            .is_none_or(|total| total > MAX_RELOCATIONS)
        {
            return Err(Error::message("relocation table is too large"));
        }
        relocs
            .try_reserve(table_count)
            .map_err(|_| Error::message("not enough memory for the relocation table"))?;
        let mut table_position = 0usize;
        while table_position < table.len() {
            let target = u64_at(table, table_position as u64)?;
            let info = u64_at(table, table_position as u64 + 8)?;
            let addend = i64_at(table, table_position as u64 + 16)?;
            let kind = info & 0xffff_ffff;
            let symbol_index = info >> 32;
            *counts.entry(kind).or_insert(0) += 1;
            if !mapped(&loads, target, 8) {
                return Err(Error::message(format!(
                    "relocation outside mapped segments: {target:#x}"
                )));
            }
            match kind {
                8 => relocs.push((target, 0, addend, 0)),
                1 | 6 | 7 => {
                    let symbol = symbols
                        .get(
                            usize::try_from(symbol_index)
                                .map_err(|_| Error::message("invalid symbol index"))?,
                        )
                        .ok_or_else(|| Error::message("invalid symbol index"))?;
                    if symbol.section != 0 {
                        let value = i128::from(symbol.value) + i128::from(addend);
                        if symbol.section == 0xfff1 {
                            if !(0..=i128::from(u64::MAX)).contains(&value) {
                                return Err(Error::message("relocation value out of range"));
                            }
                            let start = usize::try_from(target)
                                .map_err(|_| Error::message("relocation offset overflow"))?;
                            let end = start
                                .checked_add(8)
                                .ok_or_else(|| Error::message("relocation offset overflow"))?;
                            let bytes = image
                                .get_mut(start..end)
                                .ok_or_else(|| Error::message("relocation outside image"))?;
                            bytes.copy_from_slice(&(value as u64).to_le_bytes());
                        } else {
                            let value = i64::try_from(value)
                                .map_err(|_| Error::message("relocation value out of range"))?;
                            relocs.push((target, 0, value, 0));
                        }
                    } else {
                        let import_index = if let Some(index) = imports.get(&symbol_index) {
                            *index
                        } else {
                            let index = imports.len() as u64;
                            imports.insert(symbol_index, index);
                            index
                        };
                        let kind = if symbol.type_ == 1 { 2 } else { 1 };
                        if (kind == 1 && addend != 0) || !(0..4096).contains(&addend) {
                            return Err(Error::message("unsupported import addend"));
                        }
                        relocs.push((
                            target,
                            kind,
                            i64::try_from(import_index)
                                .map_err(|_| Error::message("import index overflow"))?,
                            addend,
                        ));
                    }
                }
                other => {
                    return Err(Error::message(format!("unsupported relocation {other}")));
                }
            }
            table_position = table_position
                .checked_add(24)
                .ok_or_else(|| Error::message("offset overflow"))?;
        }
    }
    let names: Vec<String> = imports
        .keys()
        .filter_map(|index| {
            usize::try_from(*index)
                .ok()
                .and_then(|index| symbols.get(index))
                .map(|symbol| symbol.name.clone())
        })
        .collect();
    let candidates = [
        "_init_env",
        "atexit",
        "exit",
        "_exit",
        "__cxa_atexit",
        "__cxa_finalize",
        "__cxa_guard_acquire",
        "__cxa_guard_release",
        "__cxa_guard_abort",
        "__stack_chk_guard",
        "__stack_chk_fail",
        "malloc",
        "free",
        "memcpy",
        "memmove",
        "memset",
        "memcmp",
        "strlen",
        "printf",
        "_ZNSt8ios_base4InitC1Ev",
        "sceKernelLoadStartModule",
        "sceVideoOutOpen",
        "sceKernelCreateSema",
        "sceKernelWaitSema",
        "sceKernelPollSema",
        "sceKernelSignalSema",
        "sceKernelCancelSema",
        "sceKernelDeleteSema",
        "sceAppContentInitialize",
        "sceAppContentAppParamGetInt",
        "sceAppContentGetAddcontInfoList",
        "pthread_cond_init",
        "sceSysmoduleLoadModule",
        "pthread_mutexattr_init",
        "gettimeofday",
        "scePthreadMutexattrInit",
        "scePthreadMutexattrSettype",
        "scePthreadMutexattrDestroy",
        "scePthreadMutexInit",
        "scePthreadMutexLock",
        "scePthreadMutexTrylock",
        "scePthreadMutexUnlock",
        "scePthreadMutexDestroy",
        "scePthreadRwlockInit",
        "scePthreadRwlockDestroy",
        "scePthreadRwlockRdlock",
        "scePthreadRwlockWrlock",
        "scePthreadRwlockTryrdlock",
        "scePthreadRwlockTrywrlock",
        "scePthreadRwlockUnlock",
        "scePthreadRwlockTimedrdlock",
        "scePthreadRwlockTimedwrlock",
        "sceKernelGetDirectMemorySize",
        "sceKernelAllocateDirectMemory",
        "sceKernelMapDirectMemory",
        "sceKernelReleaseDirectMemory",
        "sceKernelMunmap",
    ];
    let mut known: HashMap<String, String> = HashMap::new();
    for name in candidates {
        known.insert(nid(name), name.to_string());
    }
    let libc_evidence = inspect_libc(&game.join("sce_module").join("libc.prx"))?;
    fs::create_dir_all(out)?;
    let init_ret = libc_evidence
        .get("init_env_is_ret")
        .and_then(Value::as_bool)
        .unwrap_or(false);
    let capacity = 56usize
        .checked_add(loads.len().saturating_mul(24))
        .and_then(|value| value.checked_add(names.len().saturating_mul(128)))
        .and_then(|value| value.checked_add(relocs.len().saturating_mul(32)))
        .and_then(|value| value.checked_add(image.len()))
        .ok_or_else(|| Error::message("probe image is too large"))?;
    let mut boot = Vec::new();
    boot.try_reserve(capacity)
        .map_err(|_| Error::message("not enough memory for the boot image"))?;
    boot.extend_from_slice(b"G3PROBE2");
    for value in [
        size,
        header.entry,
        loads.len() as u64,
        relocs.len() as u64,
        names.len() as u64,
        u64::from(init_ret),
    ] {
        push_u64(&mut boot, value);
    }
    for program in &loads {
        push_u64(&mut boot, program.vaddr);
        push_u64(&mut boot, program.memsz);
        push_u64(&mut boot, u64::from(program.flags));
    }
    for name in &names {
        let encoded = name.as_bytes();
        if encoded.len() >= 128 {
            return Err(Error::message("import name too long"));
        }
        let start = boot.len();
        boot.resize(start + 128, 0);
        boot[start..start + encoded.len()].copy_from_slice(encoded);
    }
    for (target, kind, value, addend) in &relocs {
        push_u64(&mut boot, *target);
        push_u64(&mut boot, *kind);
        push_i64(&mut boot, *value);
        push_i64(&mut boot, *addend);
    }
    boot.extend_from_slice(&image);
    fs::write(out.join("boot.bin"), &boot)?;
    fs::write(out.join("eboot.elf"), elf)?;
    fs::write(out.join("entry.bin"), &image[..image.len().min(1024)])?;
    let mut resources: IndexMap<String, u64> = IndexMap::new();
    let mut resource_bytes = 0u64;
    let dvdroot = game.join("dvdroot_ps4");
    add_resource(&dvdroot, &dvdroot, &mut resources, &mut resource_bytes)?;
    let sfo_values = match sfo::load(&game.join("sce_sys").join("param.sfo")) {
        Ok(Ok(values)) => values,
        Ok(Err(error)) => return Err(Error::message(error.python_message())),
        Err(error) => return Err(error.into()),
    };
    let sfo_json = sfo_to_json(&sfo_values);
    let mut needed = Vec::new();
    for (tag, value) in &dyn_entries {
        if *tag == 1 {
            needed.push(Value::String(read_cstr(strings, *value)?));
        }
    }
    let needed_len = needed.len();
    let mut relocation_counts = Map::new();
    for (kind, count) in &counts {
        relocation_counts.insert(kind.to_string(), Value::from(*count));
    }
    let mut hints = Map::new();
    for name in &names {
        let key = name.split('#').next().unwrap_or("");
        if let Some(known_name) = known.get(key) {
            hints.insert(name.clone(), Value::String(known_name.clone()));
        }
    }
    let mut modules: Vec<String> = fs::read_dir(game.join("sce_module"))?
        .flatten()
        .map(|entry| entry.file_name().to_string_lossy().into_owned())
        .collect();
    modules.sort();
    let mut resource_map = Map::new();
    for (name, count) in &resources {
        resource_map.insert(name.clone(), Value::from(*count));
    }
    let mut report = Map::new();
    report.insert(
        "source_sha256".to_string(),
        Value::String(sha256_hex(&source)),
    );
    report.insert("source_bytes".to_string(), Value::from(source.len() as u64));
    report.insert("sfo".to_string(), sfo_json);
    report.insert(
        "entry".to_string(),
        Value::String(format!("{:#x}", header.entry)),
    );
    report.insert("image_bytes".to_string(), Value::from(size));
    report.insert(
        "program_headers".to_string(),
        Value::Array(ph.iter().map(program_header_json).collect()),
    );
    report.insert(
        "self_segments".to_string(),
        Value::Array(
            parsed
                .segments
                .iter()
                .map(|segment| {
                    let mut map = Map::new();
                    map.insert(
                        "flags".to_string(),
                        Value::String(format!("{:#x}", segment.flags)),
                    );
                    map.insert("offset".to_string(), Value::from(segment.offset));
                    map.insert("size".to_string(), Value::from(segment.size));
                    Value::Object(map)
                })
                .collect(),
        ),
    );
    report.insert(
        "unavailable_metadata_headers".to_string(),
        Value::Array(
            parsed
                .missing
                .iter()
                .map(|index| Value::from(*index as u64))
                .collect(),
        ),
    );
    report.insert("needed".to_string(), Value::Array(needed));
    report.insert(
        "relocation_counts".to_string(),
        Value::Object(relocation_counts),
    );
    report.insert("import_count".to_string(), Value::from(names.len() as u64));
    report.insert(
        "imports".to_string(),
        Value::Array(names.iter().cloned().map(Value::String).collect()),
    );
    report.insert("import_name_hints".to_string(), Value::Object(hints));
    report.insert("libc_evidence".to_string(), libc_evidence);
    report.insert(
        "bundled_modules".to_string(),
        Value::Array(modules.into_iter().map(Value::String).collect()),
    );
    report.insert("resources".to_string(), Value::Object(resource_map));
    report.insert("resource_bytes".to_string(), Value::from(resource_bytes));
    report.insert(
        "status".to_string(),
        Value::String("Prepared only; execution and Vulkan are tested separately.".to_string()),
    );
    let report = Value::Object(report);
    files::write_text(
        &out.join("analysis.json"),
        &(py::json_indent2(&report) + "\n"),
    )?;
    let title = sfo_values
        .get("TITLE")
        .map(|value| match value {
            sfo::SfoValue::Text(text) => text.clone(),
            sfo::SfoValue::Int(number) => number.to_string(),
        })
        .unwrap_or_else(|| "None".to_string());
    println!(
        "{title} | entry={:#x} | image={} bytes",
        header.entry,
        format_thousands(size)
    );
    println!(
        "{} imported symbols; {} relocations; {} required modules",
        names.len(),
        format_thousands(counts.values().sum()),
        needed_len
    );
    println!(
        "Unavailable non-loadable metadata headers: {:?}; not a byte-exact ELF reconstruction",
        parsed.missing
    );
    println!("Output: {}", files::show(&resolve(out)));
    println!(
        "libc _init_env verified RET: {}",
        if init_ret { "True" } else { "False" }
    );
    Ok(())
}

fn i64_at(data: &[u8], offset: u64) -> Result<i64> {
    let bytes = span(data, offset, 8)?;
    let mut value = [0u8; 8];
    value.copy_from_slice(bytes);
    Ok(i64::from_le_bytes(value))
}

fn resolve(path: &Path) -> PathBuf {
    fs::canonicalize(path)
        .map(crate::io::plain_path)
        .unwrap_or_else(|_| path.to_path_buf())
}

struct Args {
    game: PathBuf,
    out: PathBuf,
}

fn parse_args(args: &[OsString]) -> Result<Args> {
    let mut game = None;
    let mut out = None;
    let mut iter = args.iter();
    while let Some(arg) = iter.next() {
        let text = arg.to_string_lossy();
        match text.as_ref() {
            "--out" => {
                let Some(value) = iter.next() else {
                    return Err(Error::usage("--out needs a directory"));
                };
                out = Some(PathBuf::from(value));
            }
            other if other.starts_with("--") => {
                return Err(Error::usage(format!("unrecognized argument {other}")));
            }
            _ => {
                if game.is_some() {
                    return Err(Error::usage("only one game folder is read"));
                }
                game = Some(PathBuf::from(arg));
            }
        }
    }
    let Some(game) = game else {
        return Err(Error::usage("the game folder is required"));
    };
    let Some(out) = out else {
        return Err(Error::usage(
            "--out is required (the port never writes the repository's out/)",
        ));
    };
    Ok(Args { game, out })
}

pub fn run(args: &[OsString]) -> Result<()> {
    let args = parse_args(args)?;
    prepare(&args.game, &args.out)
        .map_err(|error| Error::message(format!("prepare failed: {error}")))
}

pub fn usage() -> &'static str {
    "prepare <game> --out <dir>"
}

#[cfg(test)]
#[allow(clippy::unwrap_used, clippy::expect_used)]
mod tests {
    use super::*;

    #[test]
    fn nid_matches_the_ps4_names() {
        assert_eq!(nid("_init_env"), "bzQExy189ZI");
        assert_eq!(nid("_ZNSt8ios_base4InitC1Ev"), "sqWytnhYdEg");
        assert_eq!(nid("free"), "tIhsqj0qsFE");
    }

    #[test]
    fn thousands_match_python() {
        assert_eq!(format_thousands(0), "0");
        assert_eq!(format_thousands(41010620), "41,010,620");
        assert_eq!(format_thousands(1000), "1,000");
    }
}
