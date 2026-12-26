//! Link the eboot with the game's bundled system modules into one probe image
//! (`scripts/link_modules.py`).
//!
//! Successor of `link_libc` for several modules (default: libc.prx, then libSceFios2.prx). Every
//! module is placed after the previous one; imports of all modules share one import table, so the
//! C runtime can override any function and otherwise binds the native export. Exports are matched
//! by (NID, library identity, module identity); libSceLibcInternal imports are served by libc's
//! same-NID exports. Output: `boot-linked.bin` (G3PROBE7) and `link.json`.
use std::collections::HashMap;
use std::path::Path;

use indexmap::IndexMap;
use serde_json::{Map, Value};

use crate::link_boot::{self, BootImage, BootRelocation};
use crate::link_module::{self, Identity, LinkError, Module, ProgramHeader, Symbol};

pub const DEFAULT_MODULES: &[&str] = &["libc.prx", "libSceFios2.prx"];

/// The Python CLI's default module list as owned strings.
pub fn default_modules() -> Vec<String> {
    DEFAULT_MODULES
        .iter()
        .map(|name| (*name).to_string())
        .collect()
}
pub const MAX_IMAGE: u64 = 512 * 1024 * 1024;
const PS4_PAGE: u64 = 0x4000;

pub type Result<T> = std::result::Result<T, LinkError>;

fn err(message: impl Into<String>) -> LinkError {
    LinkError::new(message)
}

/// Keep every PS4 16 KiB page the segment touches, including its last-page padding.
///
/// The runtime protects segments with host 4 KiB pages; a global placed between `memsz` and the
/// end of its last PS4 page must inherit the segment's rights, not the read-only image tail.
/// Round the absolute end, since segment starts are only guaranteed to be 4 KiB aligned.
fn page_segment(address: u64, size: u64, flags: u64) -> Result<[u64; 3]> {
    let end = address
        .checked_add(size)
        .and_then(|end| end.checked_add(PS4_PAGE - 1))
        .ok_or_else(|| err("segment end overflows"))?;
    let end = end & !(PS4_PAGE - 1);
    Ok([address, end - address, flags])
}

/// `(address, kind, module file)` of one native export.
type Export = (u64, u64, String);
type ByNid = HashMap<(String, String), Vec<Export>>;

#[derive(Debug, Clone)]
pub struct ModuleRow {
    pub file: String,
    pub base: u64,
    pub size: u64,
    pub init: u64,
    pub eh_frame: u64,
    pub eh_frame_hdr: u64,
    pub eh_frame_size: u64,
    pub tls_address: u64,
    pub tls_memsz: u64,
    pub tls_filesz: u64,
    pub tls_module: u64,
    pub tls_relocations: u64,
    pub exports: u64,
    pub sha256: String,
    /// G3PROBE7: DT_FINI, the last code in the module's text (0 when it has none).
    pub dt_fini: u64,
}

impl ModuleRow {
    fn fields(&self) -> Vec<u64> {
        vec![
            self.base,
            self.size,
            self.init,
            self.tls_address,
            self.tls_memsz,
            self.tls_filesz,
            self.tls_module,
            self.eh_frame,
            self.eh_frame_hdr,
            self.eh_frame_size,
            self.dt_fini,
        ]
    }
}

/// The bytes and report of one link, before they are written.
#[derive(Debug, Clone)]
pub struct LinkModulesOutput {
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

fn canonical(identity: &Option<Identity>) -> Option<String> {
    identity
        .as_ref()
        .map(|identity| format!("{}#{}", identity.0, identity.1 .0))
}

/// `link_modules.link`, up to the file writes: build the G3PROBE7 bytes and the report.
pub fn build(
    game: &Path,
    main: &Module,
    boot: &BootImage,
    module_names: &[String],
) -> Result<LinkModulesOutput> {
    if module_names.len() as u64 > crate::boot_linked::MAX_MODULES {
        return Err(err(format!(
            "too many modules: {} (limit {})",
            module_names.len(),
            crate::boot_linked::MAX_MODULES
        )));
    }
    let mut parsed = Vec::with_capacity(module_names.len());
    for filename in module_names {
        let path = crate::steps::game_profiles::module_path(game, filename)
            .unwrap_or_else(|| crate::game_files::file(game, Path::new("sce_module").join(filename)));
        parsed.push((filename.clone(), link_module::module(&path)?));
    }
    build_from_modules(main, boot, &parsed)
}

/// The same link with already-parsed modules (tests, and a future prepare cache).
pub fn build_from_modules(
    main: &Module,
    boot: &BootImage,
    modules: &[(String, Module)],
) -> Result<LinkModulesOutput> {
    if modules.len() as u64 > crate::boot_linked::MAX_MODULES {
        return Err(err(format!(
            "too many modules: {} (limit {})",
            modules.len(),
            crate::boot_linked::MAX_MODULES
        )));
    }
    let mut names = boot.names.clone();
    let mut identities: IndexMap<Option<Identity>, usize> = IndexMap::new();
    for (index, name) in names.iter().enumerate() {
        identities.insert(main.identity(name)?, index);
    }
    // Host tables key imports as NID#library; the eboot's own letters differ per game.
    for name in &mut names {
        *name = canonical(&main.identity(name)?).unwrap_or_else(|| name.clone());
    }

    let mut imported = |symbol: &Symbol| -> Result<usize> {
        let key = symbol
            .identity
            .clone()
            .ok_or_else(|| err("import without identity"))?;
        if let Some(index) = identities.get(&Some(key.clone())) {
            return Ok(*index);
        }
        let index = names.len();
        identities.insert(Some(key.clone()), index);
        link_boot::push_name(&mut names, canonical(&Some(key)).unwrap_or_default())?;
        Ok(index)
    };

    let mut exports: HashMap<Identity, Export> = HashMap::new();
    let mut by_nid: ByNid = HashMap::new();
    let mut table = Vec::new();
    let mut segments = Vec::with_capacity(boot.segments.len());
    for segment in &boot.segments {
        segments.push(page_segment(segment[0], segment[1], segment[2])?);
    }
    let mut relocs: Vec<BootRelocation> = boot.relocs.clone();
    let mut image = boot.image.clone();
    let mut base = link_boot::align_64k(boot.size)?;
    let mut fs_patched = link_boot::patch_fs_loads(&mut image, &main.ph, 0);
    let mut tls_module = 2u64;

    for (filename, module) in modules {
        let loads: Vec<&ProgramHeader> = module.ph.iter().filter(|ph| ph.is_load()).collect();
        let Some(modsize) = loads
            .iter()
            .map(|program| program.vaddr.checked_add(program.memsz))
            .collect::<Option<Vec<_>>>()
            .and_then(|ends| ends.into_iter().max())
        else {
            return Err(err(format!("{filename}: no load segment")));
        };
        let limit = base
            .checked_add(modsize)
            .ok_or_else(|| err("linked image address overflows"))?;
        if limit > MAX_IMAGE {
            return Err(err("linked image exceeds probe limit"));
        }
        if image.len() as u64 > limit {
            return Err(err(format!("{filename}: image placement overlaps")));
        }
        image.resize(limit as usize, 0);
        for program in &loads {
            if program.filesz > program.memsz {
                return Err(err(format!("{filename}: invalid segment size")));
            }
            link_boot::copy_segment(
                &mut image,
                &module.elf,
                program.offset,
                program.vaddr,
                program.filesz,
                base,
            )?;
            let address = base
                .checked_add(program.vaddr)
                .ok_or_else(|| err("module segment address overflows"))?;
            link_boot::push_segment(
                &mut segments,
                page_segment(address, program.memsz, u64::from(program.flags))?,
            )?;
        }

        let tls = module.ph.iter().find(|program| program.type_ == 7);
        let mut module_id = 0u64;
        if let Some(tls) = tls {
            if tls.filesz > tls.memsz || !link_boot::mapped(&loads, tls.vaddr, tls.memsz) {
                return Err(err(format!("{filename}: unsupported TLS layout")));
            }
            module_id = tls_module;
            tls_module += 1;
        }
        let mut tls_relocations = 0u64;
        for relocation in &module.relocs {
            if !link_boot::mapped(&loads, relocation.target, 8) {
                return Err(err(format!(
                    "{filename}: relocation outside image {:#x}",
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
                    let symbol = module
                        .symbols
                        .get(relocation.symbol as usize)
                        .ok_or_else(|| err("TLS relocation symbol index is out of range"))?;
                    let own = (symbol.name.is_empty() && symbol.kind == 3)
                        || (symbol.section != 0 && symbol.kind == 6);
                    if !own || relocation.addend != 0 || module_id == 0 {
                        return Err(err(format!(
                            "{filename}: unsupported external TLS relocation"
                        )));
                    }
                    patch_u64(&mut image, target, module_id)?;
                    tls_relocations += 1;
                }
                1 | 6 | 7 => {
                    let symbol = module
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
                    } else if symbol.identity.is_none() && symbol.binding == 2 {
                        patch_u64(&mut image, target, 0)?;
                    } else {
                        let kind = if symbol.kind == 1 { 2 } else { 1 };
                        if (kind == 1 && relocation.addend != 0)
                            || !(0..4096).contains(&relocation.addend)
                        {
                            return Err(err(format!("{filename}: unsupported import addend")));
                        }
                        let index = imported(symbol)?;
                        link_boot::push_relocation(
                            &mut relocs,
                            (target as u64, kind, index as i64, relocation.addend),
                        )?;
                    }
                }
                other => {
                    return Err(err(format!(
                        "{filename}: unsupported relocation type {other}"
                    )));
                }
            }
        }

        let mut count = 0u64;
        for symbol in &module.symbols {
            let Some(identity) = &symbol.identity else {
                continue;
            };
            if symbol.section != 0
                && matches!(symbol.binding, 1 | 2)
                && matches!(symbol.kind, 1 | 2)
            {
                if !link_boot::mapped(&loads, symbol.value, symbol.size.max(1)) {
                    return Err(err(format!("{filename}: export outside load segments")));
                }
                if exports.contains_key(identity) {
                    return Err(err(format!("{filename}: ambiguous export")));
                }
                let address = base
                    .checked_add(symbol.value)
                    .ok_or_else(|| err("export address overflows"))?;
                let kind = if symbol.kind == 1 { 2 } else { 1 };
                let entry = (address, kind, filename.clone());
                exports.insert(identity.clone(), entry.clone());
                by_nid
                    .entry((identity.0.clone(), identity.1 .0.clone()))
                    .or_default()
                    .push(entry);
                count += 1;
            }
        }

        fs_patched += link_boot::patch_fs_loads(&mut image, &module.ph, base);
        let (eh_frame, eh_frame_hdr, eh_frame_size) =
            link_boot::unwind_sections(&image, base, &module.ph);
        let init = base
            .checked_add(module.tags.get(&12).copied().unwrap_or(0))
            .ok_or_else(|| err("module init address overflows"))?;
        // G3PROBE7: DT_FINI proves where this module's code ends (the scanner decodes .fini and
        // walks its PLT, then everything after is data). 0 when the module has no dynamic entry.
        let dt_fini = match module.tags.get(&13) {
            Some(value) => base
                .checked_add(*value)
                .ok_or_else(|| err("module DT_FINI address overflows"))?,
            // No DT_FINI: 0 means "no proof for this region", never "the base address".
            None => 0,
        };
        table.push(ModuleRow {
            file: filename.clone(),
            base,
            size: modsize,
            init,
            eh_frame,
            eh_frame_hdr,
            eh_frame_size,
            tls_address: tls
                .map(|tls| {
                    base.checked_add(tls.vaddr)
                        .ok_or_else(|| err("TLS address overflows"))
                })
                .transpose()?
                .unwrap_or(0),
            tls_memsz: tls.map_or(0, |tls| tls.memsz),
            tls_filesz: tls.map_or(0, |tls| tls.filesz),
            tls_module: module_id,
            tls_relocations,
            exports: count,
            sha256: module.sha256.clone(),
            dt_fini,
        });
        base = link_boot::align_64k(
            base.checked_add(modsize)
                .ok_or_else(|| err("module placement overflows"))?,
        )?;
    }

    let mut bindings = Vec::new();
    let mut unresolved = Vec::new();
    for (identity, index) in &identities {
        let mut found = identity.as_ref().and_then(|identity| exports.get(identity));
        if found.is_none()
            && identity
                .as_ref()
                .is_some_and(|identity| identity.1 .0 == "libSceLibcInternal")
        {
            let identity = identity.as_ref().ok_or_else(|| err("missing identity"))?;
            if let Some(candidates) = by_nid.get(&(identity.0.clone(), "libc".to_string())) {
                if candidates.len() == 1 {
                    found = candidates.first();
                }
            }
        }
        match found {
            Some((address, kind, _)) => bindings.push((*index as u64, *address, *kind)),
            None => unresolved.push(names[*index].clone()),
        }
    }

    let main_tls_values = match main.ph.iter().find(|program| program.type_ == 7) {
        Some(tls) => {
            if tls.filesz > tls.memsz
                || tls.memsz > 1024 * 1024
                || tls
                    .vaddr
                    .checked_add(tls.filesz)
                    .is_none_or(|end| end > boot.size)
            {
                return Err(err("unsupported eboot TLS layout"));
            }
            [tls.vaddr, tls.filesz, tls.memsz, tls.align]
        }
        None => [0, 0, 0, 0],
    };
    let procparam = main
        .ph
        .iter()
        .find(|program| program.type_ == 0x61000001)
        .ok_or_else(|| err("main module has no procparam segment"))?;
    let executable_unwind = link_boot::unwind_sections(&image, 0, &main.ph);
    let remainder = image.len() % PS4_PAGE as usize;
    if remainder != 0 {
        image.resize(image.len() + (PS4_PAGE as usize - remainder), 0);
    }
    let module_rows: Vec<Vec<u64>> = table.iter().map(ModuleRow::fields).collect();

    let mut binary = Vec::with_capacity(image.len() + 4096);
    let header = crate::boot_linked::Header {
        magic: crate::boot_linked::CURRENT_MAGIC,
        size: image.len() as u64,
        entry: boot.entry,
        nsegments: segments.len() as u64,
        nrelocs: relocs.len() as u64,
        nimports: names.len() as u64,
        flags: boot.flags,
        procparam: procparam.vaddr,
        tls: main_tls_values,
        modules: &module_rows,
        unwind: Some([
            executable_unwind.0,
            executable_unwind.1,
            executable_unwind.2,
        ]),
        dt_fini: Some(main.tags.get(&13).copied().unwrap_or(0)),
    };
    crate::boot_linked::write_header(&mut binary, &header)
        .map_err(|error| err(error.to_string()))?;
    push_u64(&mut binary, bindings.len() as u64);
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
        if bytes.len() >= crate::boot_linked::NAME_SIZE {
            return Err(err("name too long"));
        }
        binary.extend_from_slice(bytes);
        binary.resize(
            binary.len() + crate::boot_linked::NAME_SIZE - bytes.len(),
            0,
        );
    }
    for (target, kind, addend, spare) in &relocs {
        push_u64(&mut binary, *target);
        push_u64(&mut binary, *kind);
        push_i64(&mut binary, *addend);
        push_i64(&mut binary, *spare);
    }
    binary.extend_from_slice(&image);

    let mut report = Map::new();
    let mut modules_json = Vec::with_capacity(table.len());
    for row in &table {
        let mut object = Map::new();
        object.insert("file".into(), Value::String(row.file.clone()));
        object.insert("base".into(), Value::String(format!("{:#x}", row.base)));
        object.insert("size".into(), Value::from(row.size));
        object.insert("init".into(), Value::String(format!("{:#x}", row.init)));
        object.insert("eh_frame".into(), Value::from(row.eh_frame));
        object.insert("eh_frame_hdr".into(), Value::from(row.eh_frame_hdr));
        object.insert("eh_frame_size".into(), Value::from(row.eh_frame_size));
        object.insert(
            "tls_address".into(),
            Value::String(format!("{:#x}", row.tls_address)),
        );
        object.insert("tls_memsz".into(), Value::from(row.tls_memsz));
        object.insert("tls_filesz".into(), Value::from(row.tls_filesz));
        object.insert("tls_module".into(), Value::from(row.tls_module));
        object.insert("tls_relocations".into(), Value::from(row.tls_relocations));
        object.insert("exports".into(), Value::from(row.exports));
        object.insert("sha256".into(), Value::String(row.sha256.clone()));
        modules_json.push(Value::Object(object));
    }
    report.insert("modules".into(), Value::Array(modules_json));
    report.insert("bindings".into(), Value::from(bindings.len()));
    report.insert("imports".into(), Value::from(names.len()));
    report.insert("fs_loads_patched".into(), Value::from(fs_patched));
    let mut main_tls_object = Map::new();
    for (key, value) in ["vaddr", "filesz", "memsz", "align"]
        .iter()
        .zip(main_tls_values)
    {
        main_tls_object.insert((*key).into(), Value::from(value));
    }
    report.insert("main_tls".into(), Value::Object(main_tls_object));
    report.insert(
        "unresolved_imports".into(),
        Value::Array(unresolved.iter().cloned().map(Value::String).collect()),
    );
    let report = Value::Object(report);
    let report_json = serde_json::to_string_pretty(&report)
        .map_err(|error| err(format!("cannot serialize link.json: {error}")))?;
    let summary_modules = table
        .iter()
        .map(|row| format!("{}@{:#x}", row.file, row.base))
        .collect::<Vec<_>>()
        .join(", ");
    let summary = format!(
        "Linked modules: {summary_modules}; {} native bindings, {} imports left to the host \
         runtime, fs->gs patched={fs_patched}",
        bindings.len(),
        unresolved.len()
    );
    Ok(LinkModulesOutput {
        binary,
        report,
        report_json,
        summary,
    })
}

/// `link_modules.link(game, out, modules)` for one game folder; returns the line Python prints.
pub fn link(game: &Path, out: &Path, module_names: &[String]) -> Result<String> {
    let main = link_module::module(&crate::game_files::file(game, "eboot.bin"))?;
    let boot_path = out.join("boot.bin");
    let boot_bytes = link_boot::read_boot(&boot_path)?;
    let boot = link_boot::parse(&boot_bytes)?;
    let output = build(game, &main, &boot, module_names)?;
    std::fs::create_dir_all(out)?;
    link_boot::write_output(&out.join("boot-linked.bin"), &output.binary)?;
    link_boot::write_output_text(&out.join("link.json"), &format!("{}\n", output.report_json))?;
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

    fn main_module(library: &str) -> Module {
        let mut libraries = IndexMap::new();
        libraries.insert("q".to_string(), (library.to_string(), 1));
        let mut modules = IndexMap::new();
        modules.insert("q".to_string(), ("libc".to_string(), 1));
        Module {
            elf: vec![0xc3],
            ph: vec![header(0x61000001, 256, 0, 0, 0), header(7, 2048, 48, 0, 0)],
            tags: HashMap::new(),
            symbols: Vec::new(),
            relocs: Vec::new(),
            libraries,
            modules,
            sha256: "main".into(),
            missing: Vec::new(),
        }
    }

    fn libc_module(identity: Identity, relocs: Vec<Relocation>) -> Module {
        Module {
            elf: vec![0xc3; 128],
            ph: vec![header(1, 0, 4096, 128, 5)],
            tags: [(12u64, 0u64)].into_iter().collect(),
            symbols: vec![Symbol {
                name: "fixture#C#A".into(),
                kind: 2,
                binding: 1,
                section: 1,
                value: 16,
                size: 1,
                identity: Some(identity),
            }],
            relocs,
            libraries: IndexMap::new(),
            modules: IndexMap::new(),
            sha256: "fixture".into(),
            missing: Vec::new(),
        }
    }

    fn boot(names: &[&str]) -> BootImage {
        let image = vec![0xc3; 4096];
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
        crate::link_boot::parse(&out).unwrap()
    }

    #[test]
    fn one_module_is_written_as_g3probe7_and_binds_its_export() {
        let identity = (
            "fixture".to_string(),
            ("libc".to_string(), 1),
            ("libc".to_string(), 1),
        );
        let main = main_module("libc");
        let boot = boot(&["fixture#q#q"]);
        let output = build_from_modules(
            &main,
            &boot,
            &[("libc.prx".to_string(), libc_module(identity, Vec::new()))],
        )
        .unwrap();
        assert_eq!(&output.binary[..8], b"G3PROBE7");
        let linked = crate::boot_linked::read(&output.binary, "boot-linked.bin").unwrap();
        assert_eq!(linked.names, vec!["fixture#libc"]);
        assert_eq!(linked.bindings.len(), 1);
        assert_eq!(linked.modules().len(), 1);
        assert_eq!(linked.segments, vec![[0, 0x4000, 5], [0x10000, 0x4000, 5]]);
        assert_eq!(linked.size(), 0x14000);
        assert_eq!(linked.image.len() as u64, 0x14000);
        assert_eq!(
            linked.modules()[0],
            vec![65536, 4096, 65536, 0, 0, 0, 0, 0, 0, 0, 0]
        );
        assert_eq!(output.report["modules"][0]["file"], "libc.prx");
        assert_eq!(output.report["bindings"], 1);
        assert_eq!(output.report["imports"], 1);
        assert_eq!(output.report["unresolved_imports"], serde_json::json!([]));
        assert_eq!(
            output.report["main_tls"],
            serde_json::json!({"vaddr": 2048, "filesz": 0, "memsz": 48, "align": 0})
        );
    }

    #[test]
    fn page_rounding_uses_the_absolute_segment_end() {
        let identity = (
            "fixture".to_string(),
            ("libc".to_string(), 1),
            ("libc".to_string(), 1),
        );
        let mut module = libc_module(identity, Vec::new());
        module.ph[0] = ProgramHeader {
            type_: 1,
            flags: 5,
            offset: 0,
            vaddr: 0x2000,
            paddr: 0,
            filesz: 0x80,
            memsz: 0x1000,
            align: 0,
        };
        module.symbols[0].value = 0x2010;
        let mut boot = boot(&["fixture#q#q"]);
        boot.segments[0] = [0x2000, 0x1000, 5];
        let output = build_from_modules(
            &main_module("libc"),
            &boot,
            &[("libc.prx".to_string(), module)],
        )
        .unwrap();
        let linked = crate::boot_linked::read(&output.binary, "boot-linked.bin").unwrap();
        assert_eq!(
            linked.segments,
            vec![[0x2000, 0x2000, 5], [0x12000, 0x2000, 5]]
        );
        assert_eq!(linked.size(), 0x14000);
    }

    #[test]
    fn an_unexported_import_stays_unresolved() {
        let identity = (
            "fixture".to_string(),
            ("libc".to_string(), 1),
            ("libc".to_string(), 1),
        );
        let mut module = libc_module(identity, Vec::new());
        module.symbols.clear();
        let main = main_module("libc");
        let output = build_from_modules(
            &main,
            &boot(&["fixture#q#q"]),
            &[("libc.prx".to_string(), module)],
        )
        .unwrap();
        assert_eq!(output.report["bindings"], 0);
        assert_eq!(
            output.report["unresolved_imports"],
            serde_json::json!(["fixture#libc"])
        );
    }

    #[test]
    fn lib_sce_libc_internal_uses_libcs_same_nid_export() {
        let export = (
            "fixture".to_string(),
            ("libc".to_string(), 1),
            ("libc".to_string(), 1),
        );
        let main = main_module("libSceLibcInternal");
        let output = build_from_modules(
            &main,
            &boot(&["fixture#q#q"]),
            &[("libc.prx".to_string(), libc_module(export, Vec::new()))],
        )
        .unwrap();
        assert_eq!(output.report["bindings"], 1);
        assert_eq!(output.report["unresolved_imports"], serde_json::json!([]));
    }

    #[test]
    fn an_unsupported_relocation_type_is_rejected() {
        let identity = (
            "fixture".to_string(),
            ("libc".to_string(), 1),
            ("libc".to_string(), 1),
        );
        let module = libc_module(
            identity,
            vec![Relocation {
                target: 0,
                kind: 99,
                symbol: 0,
                addend: 0,
            }],
        );
        let error = build_from_modules(
            &main_module("libc"),
            &boot(&["fixture#q#q"]),
            &[("libc.prx".to_string(), module)],
        )
        .unwrap_err();
        assert!(error.message().contains("unsupported relocation type 99"));
    }

    #[test]
    fn absolute_symbols_are_written_without_the_module_base() {
        let identity = (
            "fixture".to_string(),
            ("libc".to_string(), 1),
            ("libc".to_string(), 1),
        );
        let mut module = libc_module(
            identity,
            vec![Relocation {
                target: 0,
                kind: 1,
                symbol: 1,
                addend: 0,
            }],
        );
        module.symbols.push(Symbol {
            name: String::new(),
            kind: 1,
            binding: 1,
            section: 0xfff1,
            value: 0x1234,
            size: 1,
            identity: None,
        });
        let output = build_from_modules(
            &main_module("libc"),
            &boot(&["fixture#q#q"]),
            &[("libc.prx".to_string(), module)],
        )
        .unwrap();
        let size = u64::from_le_bytes(output.binary[8..16].try_into().unwrap());
        let image = &output.binary[output.binary.len() - size as usize..];
        assert_eq!(
            u64::from_le_bytes(image[0x10000..0x10008].try_into().unwrap()),
            0x1234
        );
    }

    #[test]
    fn module_count_is_capped_before_any_file_is_read() {
        let names: Vec<String> = (0..65).map(|index| format!("m{index}.prx")).collect();
        let error = build(
            std::path::Path::new("."),
            &main_module("libc"),
            &boot(&[]),
            &names,
        )
        .unwrap_err();
        assert!(error.message().contains("too many modules"));
    }

    #[test]
    fn no_modules_keeps_the_eboot_only() {
        let output =
            build_from_modules(&main_module("libc"), &boot(&["fixture#q#q"]), &[]).unwrap();
        let linked = crate::boot_linked::read(&output.binary, "boot-linked.bin").unwrap();
        assert_eq!(linked.modules().len(), 0);
        assert_eq!(linked.names, vec!["fixture#libc"]);
    }
}
