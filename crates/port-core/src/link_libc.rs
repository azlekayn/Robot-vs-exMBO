//! Link the user's plaintext libc into a separate, reproducible probe image
//! (`scripts/link_libc.py`).
//!
//! The original `boot.bin` remains usable. Symbols are matched by library/module identity,
//! versions and NID, not by the dump-local suffix or NID alone. Output: `boot-libc.bin`
//! (G3PROBE4) and `libc-link.json`.
use std::collections::HashMap;
use std::path::Path;

use indexmap::IndexMap;
use serde_json::{Map, Value};

use crate::link_boot::{self, BootImage, BootRelocation};
use crate::link_module::{self, Identity, LinkError, Module, ProgramHeader, Symbol};

pub const DEFAULT_LIBC: &str = "libc.prx";
pub const MAX_IMAGE: u64 = 512 * 1024 * 1024;

pub type Result<T> = std::result::Result<T, LinkError>;

fn err(message: impl Into<String>) -> LinkError {
    LinkError::new(message)
}

/// The bytes and report of one link, before they are written.
#[derive(Debug, Clone)]
pub struct LinkLibcOutput {
    pub binary: Vec<u8>,
    pub report: Value,
    pub report_json: String,
    pub summary: String,
}

fn push_u64(out: &mut Vec<u8>, value: u64) {
    out.extend_from_slice(&value.to_le_bytes());
}

fn push_i64(out: &mut Vec<u8>, value: i64) {
    out.extend_from_slice(&value.to_le_bytes());
}

fn patch_u64(image: &mut [u8], target: usize, value: u64) -> Result<()> {
    let bytes = image
        .get_mut(target..target + 8)
        .ok_or_else(|| err("relocation target is outside the image"))?;
    bytes.copy_from_slice(&value.to_le_bytes());
    Ok(())
}

fn add_signed(base: u64, value: u64, addend: i64) -> Result<i64> {
    let total = i128::from(base) + i128::from(value) + i128::from(addend);
    i64::try_from(total).map_err(|_| err("relocation addend overflows"))
}

fn add_unsigned(base: u64, value: u64, addend: i64) -> Result<u64> {
    let total = i128::from(base) + i128::from(value) + i128::from(addend);
    u64::try_from(total).map_err(|_| err("relocation addend overflows"))
}

fn main_tls(ph: &[ProgramHeader]) -> Option<&ProgramHeader> {
    ph.iter().find(|program| program.type_ == 7)
}

fn procparam(ph: &[ProgramHeader]) -> Result<&ProgramHeader> {
    ph.iter()
        .find(|program| program.type_ == 0x61000001)
        .ok_or_else(|| err("main module has no procparam segment"))
}

/// `link_libc.link`, up to the file writes: build the G3PROBE4 bytes and the report.
pub fn build(main: &Module, libc: &Module, boot: &BootImage) -> Result<LinkLibcOutput> {
    let size = boot.size;
    let entry = boot.entry;
    let flags = boot.flags;
    let mut segments = boot.segments.clone();
    let mut names = boot.names.clone();
    let mut relocs: Vec<BootRelocation> = boot.relocs.clone();
    let mut image = boot.image.clone();

    let loads: Vec<&ProgramHeader> = libc.ph.iter().filter(|program| program.is_load()).collect();
    let Some(libsize) = loads
        .iter()
        .map(|program| program.vaddr.checked_add(program.memsz))
        .collect::<Option<Vec<_>>>()
        .and_then(|ends| ends.into_iter().max())
    else {
        return Err(err("libc has no load segment"));
    };
    let base = link_boot::align_64k(size)?;
    let limit = base
        .checked_add(libsize)
        .ok_or_else(|| err("linked image address overflows"))?;
    if limit > MAX_IMAGE {
        return Err(err("linked image exceeds probe limit"));
    }
    if image.len() as u64 > limit {
        return Err(err("boot image is larger than the libc placement"));
    }
    image.resize(limit as usize, 0);
    for program in &loads {
        if program.filesz > program.memsz {
            return Err(err("invalid libc segment size"));
        }
        link_boot::copy_segment(
            &mut image,
            &libc.elf,
            program.offset,
            program.vaddr,
            program.filesz,
            base,
        )?;
        link_boot::push_segment(
            &mut segments,
            [
                base.checked_add(program.vaddr)
                    .ok_or_else(|| err("libc segment address overflows"))?,
                program.memsz,
                u64::from(program.flags),
            ],
        )?;
    }

    // Preserve the main-program spelling for the existing host resolver. New kernel NIDs get the
    // main module's spelling only if identity AND version match.
    let mut identities: IndexMap<Option<Identity>, usize> = IndexMap::new();
    for (index, name) in names.iter().enumerate() {
        identities.insert(main.identity(name)?, index);
    }
    let mut main_libraries: HashMap<(String, u16), String> = HashMap::new();
    for (key, identity) in &main.libraries {
        main_libraries.insert(identity.clone(), key.clone());
    }
    let mut main_modules: HashMap<(String, u16), String> = HashMap::new();
    for (key, identity) in &main.modules {
        main_modules.insert(identity.clone(), key.clone());
    }

    let mut imported = |symbol: &Symbol| -> Result<usize> {
        let key = symbol
            .identity
            .clone()
            .ok_or_else(|| err("import without identity"))?;
        if let Some(index) = identities.get(&Some(key.clone())) {
            return Ok(*index);
        }
        let name = match (main_libraries.get(&key.1), main_modules.get(&key.2)) {
            (Some(library), Some(module)) => {
                format!("{}#{}#{}", key.0, library, module)
            }
            _ => format!("libc:{}", symbol.name),
        };
        let index = names.len();
        identities.insert(Some(key), index);
        link_boot::push_name(&mut names, name)?;
        Ok(index)
    };

    let mut tls_count = 0u64;
    for relocation in &libc.relocs {
        if !link_boot::mapped(&loads, relocation.target, 8) {
            return Err(err(format!(
                "libc relocation outside image {:#x}",
                relocation.target
            )));
        }
        let target = base
            .checked_add(relocation.target)
            .ok_or_else(|| err("relocation target overflows"))?;
        let target = usize::try_from(target).map_err(|_| err("relocation target too large"))?;
        match relocation.kind {
            8 => link_boot::push_relocation(
                &mut relocs,
                (target as u64, 0, add_signed(base, 0, relocation.addend)?, 0),
            )?,
            16 => {
                let symbol = libc
                    .symbols
                    .get(relocation.symbol as usize)
                    .ok_or_else(|| err("TLS relocation symbol index is out of range"))?;
                let own = (symbol.name.is_empty() && symbol.kind == 3)
                    || (symbol.section != 0 && symbol.kind == 6);
                if !own || relocation.addend != 0 {
                    return Err(err("unsupported external TLS relocation"));
                }
                patch_u64(&mut image, target, 2)?;
                tls_count += 1;
            }
            1 | 6 | 7 => {
                let symbol = libc
                    .symbols
                    .get(relocation.symbol as usize)
                    .ok_or_else(|| err("relocation symbol index is out of range"))?;
                if symbol.section != 0 {
                    if symbol.section == 0xfff1 {
                        patch_u64(
                            &mut image,
                            target,
                            add_unsigned(0, symbol.value, relocation.addend)?,
                        )?;
                    } else {
                        link_boot::push_relocation(
                            &mut relocs,
                            (
                                target as u64,
                                0,
                                add_signed(base, symbol.value, relocation.addend)?,
                                0,
                            ),
                        )?;
                    }
                } else if symbol.identity.is_none() {
                    if symbol.binding != 2 {
                        return Err(err(format!("unsupported libc import {:?}", symbol.name)));
                    }
                    patch_u64(&mut image, target, 0)?;
                } else {
                    let kind = if symbol.kind == 1 { 2 } else { 1 };
                    if (kind == 1 && relocation.addend != 0)
                        || !(0..4096).contains(&relocation.addend)
                    {
                        return Err(err("unsupported libc import addend"));
                    }
                    let index = imported(symbol)?;
                    link_boot::push_relocation(
                        &mut relocs,
                        (target as u64, kind, index as i64, relocation.addend),
                    )?;
                }
            }
            other => {
                return Err(err(format!("unsupported libc relocation type {other}")));
            }
        }
    }

    let mut exports: HashMap<Identity, &Symbol> = HashMap::new();
    for symbol in &libc.symbols {
        let Some(identity) = &symbol.identity else {
            continue;
        };
        if symbol.section != 0 && matches!(symbol.binding, 1 | 2) && matches!(symbol.kind, 1 | 2) {
            if !link_boot::mapped(&loads, symbol.value, symbol.size.max(1)) {
                return Err(err("export outside libc load segments"));
            }
            if exports.insert(identity.clone(), symbol).is_some() {
                return Err(err("ambiguous libc export"));
            }
        }
    }
    let mut bindings = Vec::new();
    for (identity, index) in &identities {
        let Some(identity) = identity else {
            continue;
        };
        let Some(symbol) = exports.get(identity) else {
            continue;
        };
        let address = base
            .checked_add(symbol.value)
            .ok_or_else(|| err("export address overflows"))?;
        let kind = if symbol.kind == 1 { 2 } else { 1 };
        bindings.push((*index as u64, address, kind));
    }

    let fs_patched = link_boot::patch_fs_loads(&mut image, &main.ph, 0);

    let main_tls_values = match main_tls(&main.ph) {
        Some(tls) => {
            if tls.filesz > tls.memsz
                || tls.memsz > 1024 * 1024
                || tls
                    .vaddr
                    .checked_add(tls.filesz)
                    .is_none_or(|end| end > size)
            {
                return Err(err("unsupported eboot TLS layout"));
            }
            [tls.vaddr, tls.filesz, tls.memsz, tls.align]
        }
        None => [0, 0, 0, 0],
    };
    let tls = main_tls(&libc.ph).ok_or_else(|| err("libc has no TLS segment"))?;
    if tls.filesz > tls.memsz || !link_boot::mapped(&loads, tls.vaddr, tls.memsz) {
        return Err(err("unsupported TLS layout"));
    }
    let procparam = procparam(&main.ph)?;
    let init = libc
        .tags
        .get(&12)
        .copied()
        .ok_or_else(|| err("libc has no init tag"))?;
    let metadata = (
        base,
        libsize,
        base.checked_add(init)
            .ok_or_else(|| err("libc init address overflows"))?,
        base.checked_add(tls.vaddr)
            .ok_or_else(|| err("libc TLS address overflows"))?,
        tls.memsz,
        tls.filesz,
        bindings.len() as u64,
        procparam.vaddr,
    );

    let mut binary = Vec::with_capacity(image.len() + 1024);
    binary.extend_from_slice(b"G3PROBE4");
    for value in [
        image.len() as u64,
        entry,
        segments.len() as u64,
        relocs.len() as u64,
        names.len() as u64,
        flags,
    ] {
        push_u64(&mut binary, value);
    }
    for value in [
        metadata.0, metadata.1, metadata.2, metadata.3, metadata.4, metadata.5, metadata.6,
        metadata.7,
    ] {
        push_u64(&mut binary, value);
    }
    for value in main_tls_values {
        push_u64(&mut binary, value);
    }
    for (index, address, kind) in &bindings {
        push_u64(&mut binary, *index);
        push_u64(&mut binary, *address);
        push_u64(&mut binary, *kind);
    }
    for segment in &segments {
        for value in segment {
            push_u64(&mut binary, *value);
        }
    }
    for name in &names {
        let bytes = name.as_bytes();
        if bytes.len() >= 128 {
            return Err(err("name too long"));
        }
        binary.extend_from_slice(bytes);
        binary.resize(binary.len() + 128 - bytes.len(), 0);
    }
    for (target, kind, addend, spare) in &relocs {
        push_u64(&mut binary, *target);
        push_u64(&mut binary, *kind);
        push_i64(&mut binary, *addend);
        push_i64(&mut binary, *spare);
    }
    binary.extend_from_slice(&image);

    let mut report = Map::new();
    report.insert("base".into(), Value::String(format!("{base:#x}")));
    report.insert("size".into(), Value::from(libsize));
    report.insert("sha256".into(), Value::String(libc.sha256.clone()));
    report.insert("init".into(), Value::String(format!("{:#x}", metadata.2)));
    report.insert("bindings".into(), Value::from(bindings.len()));
    report.insert("tls_module_id".into(), Value::from(2));
    report.insert("fs_loads_patched".into(), Value::from(fs_patched));
    let mut main_tls_object = Map::new();
    for (key, value) in ["vaddr", "filesz", "memsz", "align"]
        .iter()
        .zip(main_tls_values)
    {
        main_tls_object.insert((*key).into(), Value::from(value));
    }
    report.insert("main_tls".into(), Value::Object(main_tls_object));
    report.insert("tls_relocations".into(), Value::from(tls_count));
    report.insert("tls_template_bytes".into(), Value::from(tls.filesz));
    report.insert("tls_memory_bytes".into(), Value::from(tls.memsz));
    report.insert(
        "imports".into(),
        Value::Array(names.iter().cloned().map(Value::String).collect()),
    );
    let mut counts: IndexMap<u32, u64> = IndexMap::new();
    for relocation in &libc.relocs {
        *counts.entry(relocation.kind).or_insert(0) += 1;
    }
    let mut count_object = Map::new();
    for (kind, count) in counts {
        count_object.insert(kind.to_string(), Value::from(count));
    }
    report.insert("relocation_counts".into(), Value::Object(count_object));
    let mut symbol_bindings = Vec::with_capacity(bindings.len());
    for (index, address, kind) in &bindings {
        let mut entry = Map::new();
        entry.insert(
            "import_name".into(),
            Value::String(names[*index as usize].clone()),
        );
        entry.insert("address".into(), Value::String(format!("{address:#x}")));
        entry.insert("kind".into(), Value::from(*kind));
        symbol_bindings.push(Value::Object(entry));
    }
    report.insert("symbol_bindings".into(), Value::Array(symbol_bindings));
    let report = Value::Object(report);
    let report_json = serde_json::to_string_pretty(&report)
        .map_err(|error| err(format!("cannot serialize libc-link.json: {error}")))?;
    let summary = format!(
        "Linked native libc: base={base:#x}, {} fallback exports, TLS={} bytes; \
         eboot TLS={} bytes, fs->gs patched={fs_patched}",
        bindings.len(),
        tls.memsz,
        main_tls_values[2]
    );
    Ok(LinkLibcOutput {
        binary,
        report,
        report_json,
        summary,
    })
}

/// `link_libc.link(game, out)` for one game folder; returns the line the Python script prints.
pub fn link(game: &Path, out: &Path) -> Result<String> {
    let main = link_module::module(&crate::game_files::file(game, "eboot.bin"))?;
    let libc = link_module::module(&crate::game_files::file(
        game,
        Path::new("sce_module").join(DEFAULT_LIBC),
    ))?;
    let boot_path = out.join("boot.bin");
    let boot_bytes = link_boot::read_boot(&boot_path)?;
    let boot = link_boot::parse(&boot_bytes)?;
    let output = build(&main, &libc, &boot)?;
    std::fs::create_dir_all(out)?;
    link_boot::write_output(&out.join("boot-libc.bin"), &output.binary)?;
    link_boot::write_output_text(
        &out.join("libc-link.json"),
        &format!("{}\n", output.report_json),
    )?;
    Ok(output.summary)
}

#[cfg(test)]
#[allow(clippy::unwrap_used, clippy::expect_used)]
mod tests {
    use super::*;
    use crate::link_module::{ProgramHeader, Relocation, Symbol};

    fn header(kind: u32, vaddr: u64, memsz: u64, filesz: u64, flags: u32) -> ProgramHeader {
        ProgramHeader {
            type_: kind,
            flags,
            offset: vaddr,
            vaddr,
            paddr: 0,
            filesz,
            memsz,
            align: 0,
        }
    }

    fn fixture(version: u16, relocs: Vec<Relocation>) -> (Module, Module) {
        let mut main_libraries = IndexMap::new();
        main_libraries.insert("q".to_string(), ("libc".to_string(), 1));
        let mut main_modules = IndexMap::new();
        main_modules.insert("q".to_string(), ("libc".to_string(), 1));
        let main = Module {
            elf: vec![0x31, 0xc0, 0xc3],
            ph: vec![header(0x61000001, 256, 0, 0, 0)],
            tags: HashMap::new(),
            symbols: Vec::new(),
            relocs: Vec::new(),
            libraries: main_libraries,
            modules: main_modules,
            sha256: "main".into(),
            missing: Vec::new(),
        };
        let lib_identity = (
            "fixture".to_string(),
            ("libc".to_string(), version),
            ("libc".to_string(), 1),
        );
        let elf = {
            let mut elf = vec![0x31, 0xc0, 0xc3];
            elf.resize(128, 0);
            elf
        };
        let libc = Module {
            elf,
            ph: vec![header(1, 0, 4096, 128, 5), header(7, 128, 32, 4, 0)],
            tags: [(12u64, 0u64)].into_iter().collect(),
            symbols: vec![
                Symbol {
                    name: String::new(),
                    kind: 3,
                    binding: 0,
                    section: 1,
                    value: 0,
                    size: 0,
                    identity: None,
                },
                Symbol {
                    name: "fixture#C#A".into(),
                    kind: 2,
                    binding: 1,
                    section: 1,
                    value: 16,
                    size: 1,
                    identity: Some(lib_identity),
                },
            ],
            relocs,
            libraries: IndexMap::new(),
            modules: IndexMap::new(),
            sha256: "fixture".into(),
            missing: Vec::new(),
        };
        (main, libc)
    }

    fn boot(code: &[u8], names: &[&str]) -> BootImage {
        crate::link_boot::parse(&{
            let image = {
                let mut image = code.to_vec();
                image.resize(4096, 0);
                image
            };
            let mut out = Vec::new();
            out.extend_from_slice(b"G3PROBE2");
            for value in [image.len() as u64, 0, 1, 0, names.len() as u64, 1] {
                out.extend_from_slice(&value.to_le_bytes());
            }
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
        })
        .unwrap()
    }

    fn run(main: &Module, libc: &Module, code: &[u8]) -> LinkLibcOutput {
        build(main, libc, &boot(code, &["fixture#q#q"])).unwrap()
    }

    #[test]
    fn different_local_ids_bind_same_identity() {
        let (main, libc) = fixture(1, Vec::new());
        let output = run(&main, &libc, b"\xc3");
        assert_eq!(&output.binary[..8], b"G3PROBE4");
        assert_eq!(
            output.report["symbol_bindings"],
            serde_json::json!([{"import_name": "fixture#q#q", "address": "0x10010", "kind": 1}])
        );
    }

    #[test]
    fn same_nid_wrong_library_version_does_not_bind() {
        let (main, libc) = fixture(2, Vec::new());
        let output = run(&main, &libc, b"\xc3");
        assert_eq!(output.report["bindings"], 0);
    }

    #[test]
    fn tls_module_id_is_literal_not_image_pointer() {
        let (main, libc) = fixture(
            1,
            vec![Relocation {
                target: 64,
                kind: 16,
                symbol: 0,
                addend: 0,
            }],
        );
        let output = run(&main, &libc, b"\xc3");
        let size = u64::from_le_bytes(output.binary[8..16].try_into().unwrap());
        let image = &output.binary[output.binary.len() - size as usize..];
        assert_eq!(
            u64::from_le_bytes(image[65536 + 64..65536 + 72].try_into().unwrap()),
            2
        );
        assert_eq!(output.report["tls_relocations"], 1);
    }

    #[test]
    fn unsupported_tls_symbol_is_rejected() {
        let (main, libc) = fixture(
            1,
            vec![Relocation {
                target: 64,
                kind: 16,
                symbol: 1,
                addend: 0,
            }],
        );
        let error = build(&main, &libc, &boot(b"\xc3", &["fixture#q#q"])).unwrap_err();
        assert!(error.message().contains("unsupported external TLS"));
    }

    #[test]
    fn weak_plain_name_import_is_zero() {
        let (main, mut libc) = fixture(
            1,
            vec![Relocation {
                target: 64,
                kind: 7,
                symbol: 2,
                addend: 0,
            }],
        );
        libc.symbols.push(Symbol {
            name: "compilerrt_abort_impl".into(),
            kind: 0,
            binding: 2,
            section: 0,
            value: 0,
            size: 0,
            identity: None,
        });
        let output = run(&main, &libc, b"\xc3");
        let size = u64::from_le_bytes(output.binary[8..16].try_into().unwrap());
        let image = &output.binary[output.binary.len() - size as usize..];
        assert_eq!(
            u64::from_le_bytes(image[65536 + 64..65536 + 72].try_into().unwrap()),
            0
        );
        libc.symbols[2].binding = 1;
        let error = build(&main, &libc, &boot(b"\xc3", &["fixture#q#q"])).unwrap_err();
        assert!(error.message().contains("compilerrt_abort_impl"));
    }

    #[test]
    fn absolute_symbols_are_written_without_the_libc_base() {
        let (main, mut libc) = fixture(
            1,
            vec![Relocation {
                target: 64,
                kind: 1,
                symbol: 2,
                addend: 0,
            }],
        );
        libc.symbols.push(Symbol {
            name: String::new(),
            kind: 1,
            binding: 1,
            section: 0xfff1,
            value: 0x1234,
            size: 1,
            identity: None,
        });
        let output = run(&main, &libc, b"\xc3");
        let size = u64::from_le_bytes(output.binary[8..16].try_into().unwrap());
        let image = &output.binary[output.binary.len() - size as usize..];
        assert_eq!(
            u64::from_le_bytes(image[0x10040..0x10048].try_into().unwrap()),
            0x1234
        );
    }

    #[test]
    fn relocation_outside_segments_is_rejected() {
        let (main, libc) = fixture(
            1,
            vec![Relocation {
                target: 4092,
                kind: 8,
                symbol: 0,
                addend: 0,
            }],
        );
        let error = build(&main, &libc, &boot(b"\xc3", &["fixture#q#q"])).unwrap_err();
        assert!(error.message().contains("relocation outside image"));
    }

    #[test]
    fn fs_thread_pointer_loads_are_rewritten_to_gs() {
        let (mut main, libc) = fixture(1, Vec::new());
        let load = [0x64, 0x48, 0x8b, 0x04, 0x25, 0, 0, 0, 0];
        main.ph.push(header(1, 0, 64, 64, 5));
        main.ph.push(header(7, 2048, 48, 0, 0));
        let code = [load.as_slice(), &[0x90], load.as_slice(), &[0xc3]].concat();
        let output = run(&main, &libc, &code);
        let size = u64::from_le_bytes(output.binary[8..16].try_into().unwrap());
        let image = &output.binary[output.binary.len() - size as usize..];
        assert_eq!(image[0], 0x65);
        assert_eq!(image[10], 0x65);
        assert_eq!(output.report["fs_loads_patched"], 2);
        assert_eq!(
            output.report["main_tls"],
            serde_json::json!({"vaddr": 2048, "filesz": 0, "memsz": 48, "align": 0})
        );
        let tls = &output.binary[56 + 64..56 + 64 + 32];
        assert_eq!(
            tls.chunks(8)
                .map(|chunk| u64::from_le_bytes(chunk.try_into().unwrap()))
                .collect::<Vec<_>>(),
            vec![2048, 0, 48, 0]
        );
    }

    #[test]
    fn fs_loads_outside_executable_segments_are_kept() {
        let (mut main, libc) = fixture(1, Vec::new());
        let load = [0x64, 0x48, 0x8b, 0x04, 0x25, 0, 0, 0, 0];
        main.ph.push(header(1, 0, 64, 64, 6));
        let output = run(&main, &libc, &load);
        let size = u64::from_le_bytes(output.binary[8..16].try_into().unwrap());
        let image = &output.binary[output.binary.len() - size as usize..];
        assert_eq!(image[0], 0x64);
        assert_eq!(output.report["fs_loads_patched"], 0);
    }
}
