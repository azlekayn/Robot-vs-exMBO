//! Link-step module view built on the shared `prepare` parser.
//!
//! `prepare` and the two link steps read the same SELF. `self_format` owns the bounded SELF unwrap
//! and the dynamic/id/symbol/relocation decoding (added there for this phase); this module adds
//! the `NID#library#module` identity resolution and the source-file SHA-256 the link reports use.
//!
//! All counts, offsets and table extents from a module are untrusted: `self_format` checks every
//! read and addition, and an unsupported/truncated layout is an error instead of a panic.
use std::collections::HashMap;
use std::fmt;
use std::io::Read;
use std::path::Path;

use indexmap::IndexMap;
use sha2::{Digest, Sha256};

use crate::self_format::{self, ParsedModule};

pub use crate::self_format::{
    encode_id, ModuleRelocation as Relocation, ProgramHeader, MAX_PROBE_IMAGE as MAX_IMAGE,
};

/// A SELF/PRX larger than this is not a game module.
pub const MAX_SELF_FILE: u64 = MAX_IMAGE;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct LinkError {
    message: String,
}

impl LinkError {
    pub fn new(message: impl Into<String>) -> Self {
        Self {
            message: message.into(),
        }
    }

    pub fn message(&self) -> &str {
        &self.message
    }
}

impl fmt::Display for LinkError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(&self.message)
    }
}

impl std::error::Error for LinkError {}

impl From<std::io::Error> for LinkError {
    fn from(error: std::io::Error) -> Self {
        Self::new(error.to_string())
    }
}

impl From<crate::error::Error> for LinkError {
    fn from(error: crate::error::Error) -> Self {
        Self::new(error.to_string())
    }
}

pub type Result<T> = std::result::Result<T, LinkError>;

pub(crate) fn err(message: impl Into<String>) -> LinkError {
    LinkError::new(message)
}

/// One symbol of a module's dynamic symbol table, with its resolved identity.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Symbol {
    pub name: String,
    /// `st_info & 15` (1 = object, 2 = function, 3 = section, 6 = TLS).
    pub kind: u8,
    /// `st_info >> 4` (1 = global, 2 = weak).
    pub binding: u8,
    pub section: u16,
    pub value: u64,
    pub size: u64,
    pub identity: Option<Identity>,
}

/// `(NID, (library name, version), (module name, version))`.
pub type Identity = (String, (String, u16), (String, u16));

/// Everything the link steps need from one module file.
#[derive(Debug, Clone)]
pub struct Module {
    pub elf: Vec<u8>,
    pub ph: Vec<ProgramHeader>,
    pub tags: HashMap<u64, u64>,
    pub symbols: Vec<Symbol>,
    pub relocs: Vec<Relocation>,
    pub libraries: IndexMap<String, (String, u16)>,
    pub modules: IndexMap<String, (String, u16)>,
    pub sha256: String,
    pub missing: Vec<usize>,
}

/// Read a file with a hard size ceiling, so a hostile module cannot make us allocate first.
pub fn read_module_file(path: &Path) -> Result<Vec<u8>> {
    let metadata = std::fs::symlink_metadata(path)
        .map_err(|error| err(format!("{}: {error}", path.display())))?;
    if !metadata.file_type().is_file() {
        return Err(err(format!("{}: not a regular file", path.display())));
    }
    let mut data = Vec::new();
    std::fs::File::open(path)?
        .take(MAX_SELF_FILE + 1)
        .read_to_end(&mut data)?;
    if data.len() as u64 > MAX_SELF_FILE {
        return Err(err(format!(
            "{}: module is larger than the {} byte limit",
            path.display(),
            MAX_SELF_FILE
        )));
    }
    if data.is_empty() {
        return Err(err(format!("{}: empty SELF (0 bytes)", path.display())));
    }
    Ok(data)
}

fn resolve_identity(
    name: &str,
    libraries: &IndexMap<String, (String, u16)>,
    modules: &IndexMap<String, (String, u16)>,
) -> Result<Option<Identity>> {
    let parts: Vec<&str> = name.split('#').collect();
    if parts.len() != 3 {
        return Ok(None);
    }
    let library = libraries
        .get(parts[1])
        .cloned()
        .ok_or_else(|| err(format!("unknown library id {:?}", parts[1])))?;
    let module = modules
        .get(parts[2])
        .cloned()
        .ok_or_else(|| err(format!("unknown module id {:?}", parts[2])))?;
    Ok(Some((parts[0].to_string(), library, module)))
}

impl Module {
    /// Resolve `NID#library#module` against this module's own id tables.
    pub fn identity(&self, name: &str) -> Result<Option<Identity>> {
        resolve_identity(name, &self.libraries, &self.modules)
    }
}

/// `link_libc.module` / `link_modules.module`: read one SELF/ELF module.
pub fn module(path: &Path) -> Result<Module> {
    let source = read_module_file(path)?;
    module_from_bytes(&source)
}

/// The module view of already-read bytes (the hash is of these bytes, as Python hashes the file).
pub fn module_from_bytes(source: &[u8]) -> Result<Module> {
    let parsed: ParsedModule = self_format::parse_module(source)?;
    let mut symbols = Vec::with_capacity(parsed.symbols.len());
    for symbol in &parsed.symbols {
        let identity = if symbol.name.is_empty() {
            None
        } else {
            resolve_identity(&symbol.name, &parsed.libraries, &parsed.modules)?
        };
        symbols.push(Symbol {
            name: symbol.name.clone(),
            kind: symbol.kind,
            binding: symbol.binding,
            section: symbol.section,
            value: symbol.value,
            size: symbol.size,
            identity,
        });
    }
    Ok(Module {
        elf: parsed.elf,
        ph: parsed.ph,
        tags: parsed.tags,
        symbols,
        relocs: parsed.relocations,
        libraries: parsed.libraries,
        modules: parsed.modules,
        sha256: hex_digest(source),
        missing: parsed.missing,
    })
}

pub fn hex_digest(data: &[u8]) -> String {
    Sha256::digest(data)
        .iter()
        .map(|byte| format!("{byte:02x}"))
        .collect()
}

#[cfg(test)]
#[allow(clippy::unwrap_used, clippy::expect_used)]
mod tests {
    use super::*;

    /// The synthetic SELF from `tests/test_link_libc.py::self_fixture`.
    pub(crate) fn self_fixture() -> Vec<u8> {
        let mut data = vec![0u8; 0x3a0];
        data[..4].copy_from_slice(b"O\x15=\x1d");
        data[24..26].copy_from_slice(&2u16.to_le_bytes());
        let entries = [
            [0x800u64, 0x200u64, 16u64, 16u64],
            [0x100800, 0x220, 0x160, 0x160],
        ];
        for (index, values) in entries.iter().enumerate() {
            let at = 32 + index * 32;
            for (field, value) in values.iter().enumerate() {
                data[at + field * 8..at + field * 8 + 8].copy_from_slice(&value.to_le_bytes());
            }
        }
        // ELF header at 96.
        data[96..103].copy_from_slice(b"\x7fELF\x02\x01\x01");
        data[96 + 16..96 + 18].copy_from_slice(&0xfe18u16.to_le_bytes());
        data[96 + 18..96 + 20].copy_from_slice(&62u16.to_le_bytes());
        data[96 + 20..96 + 24].copy_from_slice(&1u32.to_le_bytes());
        data[96 + 32..96 + 40].copy_from_slice(&64u64.to_le_bytes());
        data[96 + 52..96 + 54].copy_from_slice(&64u16.to_le_bytes());
        data[96 + 54..96 + 56].copy_from_slice(&56u16.to_le_bytes());
        data[96 + 56..96 + 58].copy_from_slice(&3u16.to_le_bytes());
        // Program headers at 160.
        let ph = [
            (1u32, 5u32, 0x1000u64, 0u64, 0u64, 16u64, 16u64, 0x1000u64),
            (0x61000000, 4, 0x2000, 0, 0, 0x160, 0, 16),
            (2, 4, 0x20b0, 0, 0, 176, 176, 8),
        ];
        for (index, values) in ph.iter().enumerate() {
            let at = 160 + index * 56;
            data[at..at + 4].copy_from_slice(&values.0.to_le_bytes());
            data[at + 4..at + 8].copy_from_slice(&values.1.to_le_bytes());
            data[at + 8..at + 16].copy_from_slice(&values.2.to_le_bytes());
            data[at + 16..at + 24].copy_from_slice(&values.3.to_le_bytes());
            data[at + 24..at + 32].copy_from_slice(&values.4.to_le_bytes());
            data[at + 32..at + 40].copy_from_slice(&values.5.to_le_bytes());
            data[at + 40..at + 48].copy_from_slice(&values.6.to_le_bytes());
            data[at + 48..at + 56].copy_from_slice(&values.7.to_le_bytes());
        }
        data[0x200] = 0xc3;
        data[0x220..0x230].copy_from_slice(b"bzQExy189ZI#C#A\0");
        data[0x230..0x235].copy_from_slice(b"libc\0");
        // Symbol at 0x260: name 0, info 0x12, section 1, value 0, size 1.
        data[0x260] = 0;
        data[0x264] = 0x12;
        data[0x266..0x268].copy_from_slice(&1u16.to_le_bytes());
        data[0x270..0x278].copy_from_slice(&1u64.to_le_bytes());
        let libc = (1u64 << 32) | 16;
        let tags = [
            (0x61000035u64, 0u64),
            (0x61000037, 32),
            (0x61000039, 64),
            (0x6100003f, 24),
            (0x61000029, 0),
            (0x6100002d, 0),
            (0x6100002f, 0),
            (0x61000031, 0),
            (0x61000013, (2u64 << 48) | libc),
            (0x6100000d, libc),
            (0, 0),
        ];
        for (index, (tag, value)) in tags.iter().enumerate() {
            let at = 0x2d0 + index * 16;
            data[at..at + 8].copy_from_slice(&tag.to_le_bytes());
            data[at + 8..at + 16].copy_from_slice(&value.to_le_bytes());
        }
        data
    }

    #[test]
    fn module_reads_the_synthetic_self_and_its_identity() {
        let data = self_fixture();
        let info = module_from_bytes(&data).unwrap();
        assert_eq!(info.sha256, hex_digest(&data));
        assert_eq!(info.missing, Vec::<usize>::new());
        assert_eq!(
            info.symbols[0].identity,
            Some((
                "bzQExy189ZI".to_string(),
                ("libc".to_string(), 1),
                ("libc".to_string(), 1)
            ))
        );
        assert!(info.relocs.is_empty());
    }

    #[test]
    fn module_accepts_an_unpacked_elf_with_the_same_exports() {
        let source = self_fixture();
        let expected = module_from_bytes(&source).unwrap();
        let elf = crate::self_format::parse_self(&source).unwrap().elf;
        let actual = module_from_bytes(&elf).unwrap();
        assert_eq!(actual.symbols, expected.symbols);
        assert_eq!(actual.ph, expected.ph);
        assert_eq!(actual.relocs, expected.relocs);
        assert_eq!(actual.sha256, hex_digest(&elf));
    }

    #[test]
    fn truncated_and_hostile_inputs_are_errors() {
        assert!(module_from_bytes(&[]).is_err());
        assert!(module_from_bytes(b"nope").is_err());
        let mut data = self_fixture();
        data.truncate(0x280);
        assert!(module_from_bytes(&data).is_err());
        let mut data = self_fixture();
        data[24..26].copy_from_slice(&4095u16.to_le_bytes());
        assert!(module_from_bytes(&data).is_err());
    }

    #[cfg(unix)]
    #[test]
    fn module_reads_refuse_symlinks() {
        let dir = tempfile::tempdir().unwrap();
        let real = dir.path().join("real.prx");
        std::fs::write(&real, self_fixture()).unwrap();
        let link = dir.path().join("link.prx");
        std::os::unix::fs::symlink(&real, &link).unwrap();
        let error = module(&link).unwrap_err();
        assert!(error.message().contains("not a regular file"));
    }

    #[test]
    fn encode_id_matches_python() {
        assert_eq!(encode_id(0), "A");
        assert_eq!(encode_id(63), "-");
        assert_eq!(encode_id(64), "BA");
    }
}
