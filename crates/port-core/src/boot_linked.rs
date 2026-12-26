//! One reader/writer layout for `out/boot-linked.bin` (the probe's linked image).
//!
//! `prepare.py` writes G3PROBE2, `link_libc.py` G3PROBE4 and `link_modules.py` the linked image.
//! The linked image has three versions: G3PROBE5 (before the native unwind tables), G3PROBE6
//! (with the executable's and each module's `.eh_frame`/`.eh_frame_hdr` values) and G3PROBE7 (with
//! each region's `DT_FINI`, which proves to the RCP/RSQRT scanner where the code in an executable
//! segment ends). Keep the writer and every reader here, so a version bump cannot leave a reader
//! behind.
//!
//! This is the Rust counterpart of `scripts/boot_linked.py`; field order, bounds checks and the
//! error texts are deliberately the same. The parser validates lengths and the image extent before
//! returning anything; an unknown magic names the supported versions instead of failing later with
//! a confusing struct error.
use std::fmt;
use std::io::{self, Write};
use std::path::Path;

pub const MAGIC5: [u8; 8] = *b"G3PROBE5";
pub const MAGIC6: [u8; 8] = *b"G3PROBE6";
pub const MAGIC7: [u8; 8] = *b"G3PROBE7";
pub const CURRENT_MAGIC: [u8; 8] = MAGIC7;
pub const KNOWN_MAGICS: [[u8; 8]; 3] = [MAGIC5, MAGIC6, MAGIC7];

pub const HEADER_SIZE: usize = 8 + 6 * 8;
pub const PROCPARAM_SIZE: usize = 8;
pub const TLS_SIZE: usize = 4 * 8;
pub const MODULE_COUNT_SIZE: usize = 8;
pub const UNWIND_SIZE: usize = 3 * 8;
pub const DT_FINI_SIZE: usize = 8;
pub const MODULE5_SIZE: usize = 7 * 8;
pub const MODULE6_SIZE: usize = 10 * 8;
pub const MODULE7_SIZE: usize = 11 * 8;
pub const BINDING_COUNT_SIZE: usize = 8;
pub const BINDING_SIZE: usize = 3 * 8;
pub const SEGMENT_SIZE: usize = 3 * 8;
pub const NAME_SIZE: usize = 128;
pub const RELOCATION_SIZE: usize = 2 * 8 + 2 * 8;

/// The number of `u64` fields of a G3PROBE5/G3PROBE6/G3PROBE7 module record.
pub const MODULE5_FIELDS: usize = 7;
pub const MODULE6_FIELDS: usize = 10;
pub const MODULE7_FIELDS: usize = 11;

pub const MAX_MODULES: u64 = 64;
pub const MAX_SEGMENTS: u64 = 64;
pub const MAX_IMPORTS: u64 = 100_000;
pub const MAX_RELOCATIONS: u64 = 1_000_000;
pub const MAX_IMAGE: u64 = 512 * 1024 * 1024;
/// A generous ceiling for the on-disk file (image plus every bounded table). The Python reader has
/// no explicit file bound; this one exists so a hostile file cannot make the reader allocate first.
pub const MAX_FILE: u64 = MAX_IMAGE + 256 * 1024 * 1024;

/// The file is not a linked image this build understands.
#[derive(Debug)]
pub struct BootLinkedError {
    message: String,
}

impl BootLinkedError {
    fn new(message: impl Into<String>) -> Self {
        Self {
            message: message.into(),
        }
    }

    /// The message without the source prefix, as `str(error)` gives it in Python.
    pub fn message(&self) -> &str {
        &self.message
    }
}

impl fmt::Display for BootLinkedError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(&self.message)
    }
}

impl std::error::Error for BootLinkedError {}

impl From<io::Error> for BootLinkedError {
    fn from(error: io::Error) -> Self {
        Self::new(error.to_string())
    }
}

/// The header and table offsets of a linked image, without copying the image.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Layout {
    pub magic: [u8; 8],
    pub size: u64,
    pub entry: u64,
    pub nsegments: u64,
    pub nrelocs: u64,
    pub nimports: u64,
    pub flags: u64,
    pub procparam: u64,
    pub tls: [u64; 4],
    /// G3PROBE6 and G3PROBE7 only.
    pub unwind: Option<[u64; 3]>,
    /// G3PROBE7 only: the executable's DT_FINI address (0 when its dynamic table has none).
    pub dt_fini: Option<u64>,
    /// Seven `u64` fields (G3PROBE5), ten (G3PROBE6) or eleven (G3PROBE7) per row.
    pub modules: Vec<Vec<u64>>,
    pub bindings_start: usize,
    pub nbindings: u64,
    pub segments_start: usize,
    pub names_start: usize,
    pub relocations_start: usize,
    pub image_start: usize,
}

impl Layout {
    pub fn version(&self) -> u8 {
        if self.magic == MAGIC5 {
            5
        } else if self.magic == MAGIC6 {
            6
        } else {
            7
        }
    }

    /// The byte length of the header through the module table (what [`write_header`] writes).
    pub fn header_end(&self) -> usize {
        HEADER_SIZE
            + PROCPARAM_SIZE
            + TLS_SIZE
            + MODULE_COUNT_SIZE
            + if self.magic != MAGIC5 { UNWIND_SIZE } else { 0 }
            + if self.magic == MAGIC7 { DT_FINI_SIZE } else { 0 }
            + self.modules.len() * module_size(self.magic)
    }
}

/// A parsed linked image with its image bytes copied.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct BootLinked {
    pub layout: Layout,
    pub bindings: Vec<[u64; 3]>,
    pub segments: Vec<[u64; 3]>,
    pub names: Vec<String>,
    pub image: Vec<u8>,
}

impl BootLinked {
    pub fn magic(&self) -> [u8; 8] {
        self.layout.magic
    }

    pub fn size(&self) -> u64 {
        self.layout.size
    }

    pub fn entry(&self) -> u64 {
        self.layout.entry
    }

    /// Module records in the writer's order.
    pub fn modules(&self) -> &[Vec<u64>] {
        &self.layout.modules
    }
}

fn module_size(magic: [u8; 8]) -> usize {
    if magic == MAGIC7 {
        MODULE7_SIZE
    } else if magic == MAGIC6 {
        MODULE6_SIZE
    } else {
        MODULE5_SIZE
    }
}

fn read_u64(data: &[u8], pos: usize) -> u64 {
    let mut bytes = [0u8; 8];
    bytes.copy_from_slice(&data[pos..pos + 8]);
    u64::from_le_bytes(bytes)
}

fn read_u16(data: &[u8], pos: usize) -> u16 {
    let mut bytes = [0u8; 2];
    bytes.copy_from_slice(&data[pos..pos + 2]);
    u16::from_le_bytes(bytes)
}

fn need(
    data: &[u8],
    pos: u128,
    size: u128,
    source: &str,
    what: &str,
) -> Result<(), BootLinkedError> {
    let end = pos + size;
    if end > data.len() as u128 {
        return Err(BootLinkedError::new(format!(
            "{source}: truncated while reading {what} (need {end} bytes, have {})",
            data.len()
        )));
    }
    Ok(())
}

/// Python's `repr` of a `str` (enough for the magic and error texts here).
fn python_str_repr(text: &str) -> String {
    let quote = if text.contains('\'') && !text.contains('"') {
        '"'
    } else {
        '\''
    };
    let mut out = String::with_capacity(text.len() + 2);
    out.push(quote);
    for c in text.chars() {
        match c {
            '\\' => out.push_str("\\\\"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c if c == quote => {
                out.push('\\');
                out.push(c);
            }
            c if (c as u32) < 0x20 || c as u32 == 0x7f => {
                out.push_str(&format!("\\x{:02x}", c as u32));
            }
            c => out.push(c),
        }
    }
    out.push(quote);
    out
}

/// Python's `ascii` decoding with `backslashreplace`, then `.rstrip('\0')`.
fn magic_text(magic: &[u8; 8]) -> String {
    let mut text = String::new();
    for &byte in magic {
        if byte < 0x80 {
            text.push(byte as char);
        } else {
            text.push_str(&format!("\\x{byte:02x}"));
        }
    }
    text.trim_end_matches('\0').to_string()
}

/// Python's `repr` of a `bytes` (`b'G3PROBE7'`).
fn python_bytes_repr(bytes: &[u8]) -> String {
    let mut text = String::from("b");
    text.push_str(&python_str_repr(&String::from_utf8_lossy(bytes)));
    text
}

/// The header and table offsets of a linked image, without copying the image.
pub fn read_layout(data: &[u8], source: &str) -> Result<Layout, BootLinkedError> {
    if data.len() < HEADER_SIZE {
        return Err(BootLinkedError::new(format!(
            "{source}: too short for a linked image ({} bytes, need at least {HEADER_SIZE})",
            data.len()
        )));
    }
    let magic: [u8; 8] = data[0..8]
        .try_into()
        .map_err(|_| BootLinkedError::new(format!("{source}: bad magic")))?;
    let size = read_u64(data, 8);
    let entry = read_u64(data, 16);
    let nsegments = read_u64(data, 24);
    let nrelocs = read_u64(data, 32);
    let nimports = read_u64(data, 40);
    let flags = read_u64(data, 48);
    if !KNOWN_MAGICS.contains(&magic) {
        let shown = magic_text(&magic);
        return Err(BootLinkedError::new(format!(
            "{source}: unknown linked-image version {}; expected G3PROBE5, G3PROBE6 or \
             G3PROBE7 (run link_modules.py first)",
            python_str_repr(&shown)
        )));
    }
    if size == 0 || size > MAX_IMAGE {
        return Err(BootLinkedError::new(format!(
            "{source}: invalid image size {size}"
        )));
    }
    if entry >= size {
        return Err(BootLinkedError::new(format!(
            "{source}: entry {entry:#x} is outside the image"
        )));
    }
    if !(nsegments > 0 && nsegments <= MAX_SEGMENTS) {
        return Err(BootLinkedError::new(format!(
            "{source}: invalid segment count {nsegments}"
        )));
    }
    if nrelocs > MAX_RELOCATIONS {
        return Err(BootLinkedError::new(format!(
            "{source}: invalid relocation count {nrelocs}"
        )));
    }
    if nimports > MAX_IMPORTS {
        return Err(BootLinkedError::new(format!(
            "{source}: invalid import count {nimports}"
        )));
    }

    let mut pos = HEADER_SIZE;
    need(
        data,
        pos as u128,
        (PROCPARAM_SIZE + TLS_SIZE + MODULE_COUNT_SIZE) as u128,
        source,
        "the TLS/module header",
    )?;
    let procparam = read_u64(data, pos);
    pos += PROCPARAM_SIZE;
    let mut tls = [0u64; 4];
    for slot in &mut tls {
        *slot = read_u64(data, pos);
        pos += 8;
    }
    let nmodules = read_u64(data, pos);
    pos += MODULE_COUNT_SIZE;
    if nmodules > MAX_MODULES {
        return Err(BootLinkedError::new(format!(
            "{source}: invalid module count {nmodules}"
        )));
    }

    let mut unwind = None;
    if magic == MAGIC6 || magic == MAGIC7 {
        need(
            data,
            pos as u128,
            UNWIND_SIZE as u128,
            source,
            "the executable unwind table",
        )?;
        unwind = Some([
            read_u64(data, pos),
            read_u64(data, pos + 8),
            read_u64(data, pos + 16),
        ]);
        pos += UNWIND_SIZE;
    }
    let mut dt_fini = None;
    if magic == MAGIC7 {
        need(
            data,
            pos as u128,
            DT_FINI_SIZE as u128,
            source,
            "the executable DT_FINI",
        )?;
        dt_fini = Some(read_u64(data, pos));
        pos += DT_FINI_SIZE;
    }
    let module_size = module_size(magic);
    let fields = if magic == MAGIC7 {
        MODULE7_FIELDS
    } else if magic == MAGIC6 {
        MODULE6_FIELDS
    } else {
        MODULE5_FIELDS
    };
    let module_bytes = (nmodules as usize) * module_size;
    need(
        data,
        pos as u128,
        module_bytes as u128,
        source,
        "the module table",
    )?;
    let mut modules = Vec::with_capacity(nmodules as usize);
    for i in 0..nmodules as usize {
        let base = pos + i * module_size;
        let mut row = Vec::with_capacity(fields);
        for field in 0..fields {
            row.push(read_u64(data, base + field * 8));
        }
        modules.push(row);
    }
    pos += module_bytes;

    need(
        data,
        pos as u128,
        BINDING_COUNT_SIZE as u128,
        source,
        "the binding count",
    )?;
    let nbindings = read_u64(data, pos);
    pos += BINDING_COUNT_SIZE;
    if nbindings > nimports {
        return Err(BootLinkedError::new(format!(
            "{source}: {nbindings} bindings for {nimports} imports"
        )));
    }
    need(
        data,
        pos as u128,
        (nbindings as usize * BINDING_SIZE) as u128,
        source,
        "the bindings",
    )?;
    let bindings_start = pos;
    pos += nbindings as usize * BINDING_SIZE;

    need(
        data,
        pos as u128,
        (nsegments as usize * SEGMENT_SIZE) as u128,
        source,
        "the segment table",
    )?;
    let segments_start = pos;
    pos += nsegments as usize * SEGMENT_SIZE;

    need(
        data,
        pos as u128,
        (nimports as usize * NAME_SIZE) as u128,
        source,
        "the import names",
    )?;
    let names_start = pos;
    pos += nimports as usize * NAME_SIZE;

    let relocation_bytes = (nrelocs as usize) * RELOCATION_SIZE;
    need(
        data,
        pos as u128,
        relocation_bytes as u128,
        source,
        "the relocations",
    )?;
    let relocations_start = pos;
    pos += relocation_bytes;

    need(data, pos as u128, size as u128, source, "the image")?;
    Ok(Layout {
        magic,
        size,
        entry,
        nsegments,
        nrelocs,
        nimports,
        flags,
        procparam,
        tls,
        unwind,
        dt_fini,
        modules,
        bindings_start,
        nbindings,
        segments_start,
        names_start,
        relocations_start,
        image_start: pos,
    })
}

/// Parse a linked image and copy its image bytes.
pub fn read(data: &[u8], source: &str) -> Result<BootLinked, BootLinkedError> {
    let layout = read_layout(data, source)?;
    let mut names = Vec::with_capacity(layout.nimports as usize);
    for i in 0..layout.nimports as usize {
        let start = layout.names_start + i * NAME_SIZE;
        let raw = &data[start..start + NAME_SIZE];
        let end = raw.iter().position(|&b| b == 0).unwrap_or(raw.len());
        names.push(String::from_utf8_lossy(&raw[..end]).into_owned());
    }
    let mut bindings = Vec::with_capacity(layout.nbindings as usize);
    for i in 0..layout.nbindings as usize {
        let at = layout.bindings_start + i * BINDING_SIZE;
        bindings.push([
            read_u64(data, at),
            read_u64(data, at + 8),
            read_u64(data, at + 16),
        ]);
    }
    let mut segments = Vec::with_capacity(layout.nsegments as usize);
    for i in 0..layout.nsegments as usize {
        let at = layout.segments_start + i * SEGMENT_SIZE;
        segments.push([
            read_u64(data, at),
            read_u64(data, at + 8),
            read_u64(data, at + 16),
        ]);
    }
    let image = data[layout.image_start..layout.image_start + layout.size as usize].to_vec();
    Ok(BootLinked {
        layout,
        bindings,
        segments,
        names,
        image,
    })
}

/// Read a linked image from disk. The source path prefixes every error, as in Python.
pub fn read_file(path: &Path) -> Result<BootLinked, BootLinkedError> {
    let data = read_bounded(path)
        .map_err(|error| BootLinkedError::new(format!("{}: {error}", path.display())))?;
    read(&data, &path.display().to_string())
}

fn read_bounded(path: &Path) -> io::Result<Vec<u8>> {
    use std::io::Read;
    let metadata = std::fs::metadata(path)?;
    if metadata.len() > MAX_FILE {
        return Err(io::Error::new(
            io::ErrorKind::InvalidData,
            format!("file is larger than the {MAX_FILE}-byte linked-image limit"),
        ));
    }
    let file = std::fs::File::open(path)?;
    let mut data = Vec::new();
    file.take(MAX_FILE + 1).read_to_end(&mut data)?;
    if data.len() as u64 > MAX_FILE {
        return Err(io::Error::new(
            io::ErrorKind::InvalidData,
            format!("file is larger than the {MAX_FILE}-byte linked-image limit"),
        ));
    }
    Ok(data)
}

/// Module base addresses in the writer's order (`link_modules.py`'s table).
pub fn module_bases(data: &[u8], source: &str) -> Result<Vec<u64>, BootLinkedError> {
    Ok(read_layout(data, source)?
        .modules
        .iter()
        .map(|row| row.first().copied().unwrap_or(0))
        .collect())
}

/// The segment table and image bytes, as `link_modules.py` readers need them.
pub fn segments_and_image(
    data: &[u8],
    source: &str,
) -> Result<(Vec<[u64; 3]>, Vec<u8>), BootLinkedError> {
    let linked = read(data, source)?;
    Ok((linked.segments, linked.image))
}

/// The values [`write_header`] writes.
#[derive(Debug, Clone, Copy)]
pub struct Header<'a> {
    pub magic: [u8; 8],
    pub size: u64,
    pub entry: u64,
    pub nsegments: u64,
    pub nrelocs: u64,
    pub nimports: u64,
    pub flags: u64,
    pub procparam: u64,
    pub tls: [u64; 4],
    pub modules: &'a [Vec<u64>],
    pub unwind: Option<[u64; 3]>,
    /// G3PROBE7: the executable's DT_FINI (0 when its dynamic table has none).
    pub dt_fini: Option<u64>,
}

impl Default for Header<'_> {
    fn default() -> Self {
        Self {
            magic: CURRENT_MAGIC,
            size: 0,
            entry: 0,
            nsegments: 0,
            nrelocs: 0,
            nimports: 0,
            flags: 0,
            procparam: 0,
            tls: [0; 4],
            modules: &[],
            unwind: None,
            dt_fini: None,
        }
    }
}

/// Write the header through the module table; `link_modules.py` and the tests share it.
pub fn write_header<W: Write>(stream: &mut W, header: &Header) -> Result<(), BootLinkedError> {
    if !KNOWN_MAGICS.contains(&header.magic) {
        return Err(BootLinkedError::new(format!(
            "unknown linked-image version {}",
            python_bytes_repr(&header.magic)
        )));
    }
    if header.magic != MAGIC5 && header.unwind.is_none() {
        return Err(BootLinkedError::new(format!(
            "{} needs the executable unwind values",
            magic_text(&header.magic)
        )));
    }
    if header.magic == MAGIC7 && header.dt_fini.is_none() {
        return Err(BootLinkedError::new(
            "G3PROBE7 needs the executable DT_FINI (0 when it has none)",
        ));
    }
    let fields = if header.magic == MAGIC7 {
        MODULE7_FIELDS
    } else if header.magic == MAGIC6 {
        MODULE6_FIELDS
    } else {
        MODULE5_FIELDS
    };
    if header.modules.iter().any(|row| row.len() != fields) {
        return Err(BootLinkedError::new(format!(
            "{} modules need {fields} fields each",
            String::from_utf8_lossy(&header.magic).trim_end_matches('\0')
        )));
    }
    if header.modules.len() as u64 > MAX_MODULES {
        return Err(BootLinkedError::new(format!(
            "invalid module count {}",
            header.modules.len()
        )));
    }

    let mut out = Vec::with_capacity(header.header_len());
    out.extend_from_slice(&header.magic);
    for value in [
        header.size,
        header.entry,
        header.nsegments,
        header.nrelocs,
        header.nimports,
        header.flags,
    ] {
        out.extend_from_slice(&value.to_le_bytes());
    }
    out.extend_from_slice(&header.procparam.to_le_bytes());
    for value in header.tls {
        out.extend_from_slice(&value.to_le_bytes());
    }
    out.extend_from_slice(&(header.modules.len() as u64).to_le_bytes());
    if header.magic != MAGIC5 {
        let unwind = header.unwind.ok_or_else(|| {
            BootLinkedError::new(format!(
                "{} needs the executable unwind values",
                magic_text(&header.magic)
            ))
        })?;
        for value in unwind {
            out.extend_from_slice(&value.to_le_bytes());
        }
    }
    if header.magic == MAGIC7 {
        let dt_fini = header.dt_fini.ok_or_else(|| {
            BootLinkedError::new("G3PROBE7 needs the executable DT_FINI (0 when it has none)")
        })?;
        out.extend_from_slice(&dt_fini.to_le_bytes());
    }
    for row in header.modules {
        for value in row {
            out.extend_from_slice(&value.to_le_bytes());
        }
    }
    stream.write_all(&out)?;
    Ok(())
}

impl Header<'_> {
    /// The number of bytes [`write_header`] produces.
    pub fn header_len(&self) -> usize {
        HEADER_SIZE
            + PROCPARAM_SIZE
            + TLS_SIZE
            + MODULE_COUNT_SIZE
            + if self.magic != MAGIC5 { UNWIND_SIZE } else { 0 }
            + if self.magic == MAGIC7 { DT_FINI_SIZE } else { 0 }
            + self.modules.len() * module_size(self.magic)
    }
}

/// The little-endian u16 used by the eboot program-header helpers below.
#[allow(dead_code)]
fn read_u16_checked(data: &[u8], pos: usize) -> Option<u16> {
    if pos.checked_add(2)? > data.len() {
        return None;
    }
    Some(read_u16(data, pos))
}

#[cfg(test)]
#[allow(clippy::unwrap_used, clippy::expect_used)]
mod tests {
    use super::*;
    use sha2::{Digest, Sha256};

    fn hex(bytes: &[u8]) -> String {
        bytes.iter().map(|b| format!("{b:02x}")).collect()
    }

    fn linked_file(
        magic: [u8; 8],
        modules: &[Vec<u64>],
        segments: &[[u64; 3]],
        bindings: &[[u64; 3]],
        names: &[&str],
        image: &[u8],
        unwind: Option<[u64; 3]>,
    ) -> Vec<u8> {
        let mut out = Vec::new();
        let header = Header {
            magic,
            size: image.len() as u64,
            entry: 0,
            nsegments: segments.len() as u64,
            nrelocs: 0,
            nimports: names.len() as u64,
            flags: 1,
            procparam: 0x1234,
            tls: [0x2000, 0x10, 0x20, 8],
            modules,
            unwind,
            dt_fini: (magic == MAGIC7).then_some(0x100),
        };
        write_header(&mut out, &header).unwrap();
        out.extend_from_slice(&(bindings.len() as u64).to_le_bytes());
        for row in bindings {
            for value in row {
                out.extend_from_slice(&value.to_le_bytes());
            }
        }
        for row in segments {
            for value in row {
                out.extend_from_slice(&value.to_le_bytes());
            }
        }
        for name in names {
            let mut record = [0u8; NAME_SIZE];
            record[..name.len()].copy_from_slice(name.as_bytes());
            out.extend_from_slice(&record);
        }
        out.extend_from_slice(image);
        out
    }

    #[test]
    fn g3probe7_round_trips_through_the_shared_writer() {
        let modules = vec![vec![
            0x10000, 0x2000, 0x10010, 0x3000, 0x40, 0x20, 1, 0x110, 0x120, 0x30, 0x1f400,
        ]];
        let image = [&[0xc3][..], &vec![0xff; 0xfff][..]].concat();
        let data = linked_file(
            CURRENT_MAGIC,
            &modules,
            &[[0, 0x1000, 5]],
            &[[0, 0x1000, 1]],
            &["libc#1#1"],
            &image,
            Some([0x111, 0x222, 0x333]),
        );
        assert_eq!(&data[..8], b"G3PROBE7");
        let linked = read(&data, "boot-linked.bin").unwrap();
        assert_eq!(linked.layout.version(), 7);
        assert_eq!(linked.layout.dt_fini, Some(0x100));
        assert_eq!(linked.modules(), modules);
        assert_eq!(linked.layout.unwind, Some([0x111, 0x222, 0x333]));
        assert_eq!(
            module_bases(&data, "boot-linked.bin").unwrap(),
            vec![0x10000]
        );
        assert_eq!(linked.segments, vec![[0, 0x1000, 5]]);
        assert_eq!(linked.bindings, vec![[0, 0x1000, 1]]);
        assert_eq!(linked.names, vec!["libc#1#1"]);
        assert_eq!(linked.image, image);
    }

    #[test]
    fn g3probe5_still_parses() {
        let modules = vec![vec![0x10000, 0x2000, 0x10010, 0x3000, 0x40, 0x20, 1]];
        let data = linked_file(
            MAGIC5,
            &modules,
            &[[0, 0x1000, 5]],
            &[[0, 0x1000, 1]],
            &["libc#1#1"],
            &[0xc3],
            None,
        );
        let linked = read(&data, "boot-linked.bin").unwrap();
        assert_eq!(linked.magic(), MAGIC5);
        assert_eq!(linked.layout.unwind, None);
        assert_eq!(
            module_bases(&data, "boot-linked.bin").unwrap(),
            vec![0x10000]
        );
    }

    #[test]
    fn unknown_version_names_the_supported_ones() {
        let data = linked_file(
            CURRENT_MAGIC,
            &[],
            &[[0, 0x1000, 5]],
            &[[0, 0x1000, 1]],
            &["libc#1#1"],
            &[0xc3],
            Some([0x111, 0x222, 0x333]),
        );
        let mut broken = data;
        broken[..8].copy_from_slice(b"G3PROBE8");
        let error = read(&broken, "boot-linked.bin").unwrap_err();
        assert_eq!(
            error.message(),
            "boot-linked.bin: unknown linked-image version 'G3PROBE8'; expected G3PROBE5, \
             G3PROBE6 or G3PROBE7 (run link_modules.py first)"
        );
    }

    #[test]
    fn truncated_image_is_refused_before_it_is_used() {
        let data = linked_file(
            CURRENT_MAGIC,
            &[],
            &[[0, 0x1000, 5]],
            &[[0, 0x1000, 1]],
            &["libc#1#1"],
            &[0xc3],
            Some([0x111, 0x222, 0x333]),
        );
        let error = read(&data[..data.len() - 1], "boot-linked.bin").unwrap_err();
        assert!(
            error
                .message()
                .contains("truncated while reading the image"),
            "{}",
            error.message()
        );
    }

    #[test]
    fn module_table_must_fit() {
        let data = linked_file(
            CURRENT_MAGIC,
            &[],
            &[[0, 0x1000, 5]],
            &[[0, 0x1000, 1]],
            &["libc#1#1"],
            &[0xc3],
            Some([0x111, 0x222, 0x333]),
        );
        let mut broken = data;
        broken[96..104].copy_from_slice(&1u64.to_le_bytes());
        assert!(read(&broken, "boot-linked.bin").is_err());
    }

    #[test]
    fn header_writer_refuses_a_g3probe7_without_dt_fini() {
        let header = Header {
            magic: MAGIC7,
            nsegments: 1,
            unwind: Some([1, 2, 3]),
            ..Header::default()
        };
        let mut out = Vec::new();
        assert_eq!(
            write_header(&mut out, &header).unwrap_err().message(),
            "G3PROBE7 needs the executable DT_FINI (0 when it has none)"
        );
    }

    #[test]
    fn g3probe7_round_trips_its_dt_fini() {
        let modules = vec![vec![0x10000, 0x2000, 0x10010, 0x3000, 0x40, 0x20, 1, 0x110, 0x120, 0x30, 0x1f400]];
        let data = linked_file(
            MAGIC7,
            &modules,
            &[[0, 0x1000, 5]],
            &[[0, 0x1000, 1]],
            &["libc#1#1"],
            &[0xc3],
            Some([0x111, 0x222, 0x333]),
        );
        let layout = read_layout(&data, "boot-linked.bin").unwrap();
        assert_eq!(layout.version(), 7);
        assert_eq!(layout.dt_fini, Some(0x100));
        assert_eq!(layout.modules, modules);
        let mut rebuilt = Vec::new();
        write_header(
            &mut rebuilt,
            &Header {
                magic: layout.magic,
                size: layout.size,
                entry: layout.entry,
                nsegments: layout.nsegments,
                nrelocs: layout.nrelocs,
                nimports: layout.nimports,
                flags: layout.flags,
                procparam: layout.procparam,
                tls: layout.tls,
                modules: &layout.modules,
                unwind: layout.unwind,
                dt_fini: layout.dt_fini,
            },
        )
        .unwrap();
        assert_eq!(&data[..layout.header_end()], &rebuilt[..]);
    }

    #[test]
    fn header_writer_refuses_a_g3probe6_without_unwind() {
        let header = Header {
            magic: MAGIC6,
            nsegments: 1,
            ..Header::default()
        };
        let mut out = Vec::new();
        assert_eq!(
            write_header(&mut out, &header).unwrap_err().message(),
            "G3PROBE6 needs the executable unwind values"
        );
    }

    fn repo_root() -> std::path::PathBuf {
        if let Some(path) = std::env::var_os("EXMBO_REPO_ROOT") {
            return std::path::PathBuf::from(path);
        }
        Path::new(env!("CARGO_MANIFEST_DIR"))
            .ancestors()
            .find(|path| path.join("patches/MBON.xml").is_file())
            .unwrap_or_else(|| Path::new("."))
            .to_path_buf()
    }

    /// The user's real linked image: `EXMBO_BOOT_LINKED`, else `out/boot-linked.bin` in the repo.
    fn real_boot_linked() -> Option<std::path::PathBuf> {
        if let Some(path) = std::env::var_os("EXMBO_BOOT_LINKED") {
            let path = std::path::PathBuf::from(path);
            return path.is_file().then_some(path);
        }
        let path = repo_root().join("out/boot-linked.bin");
        path.is_file().then_some(path)
    }

    /// Golden `b1aa7709…` from the real dump: read it, rebuild the header through the shared
    /// writer, and keep the rest byte for byte. Skipped when the local output is absent.
    #[test]
    fn the_real_linked_image_round_trips_through_the_header_writer() {
        let Some(path) = real_boot_linked() else {
            eprintln!("skipping: no out/boot-linked.bin (set EXMBO_BOOT_LINKED)");
            return;
        };
        let data = std::fs::read(&path).unwrap();
        assert_eq!(
            hex(&Sha256::digest(&data)),
            "b1aa77094b572004ef2b7e9ac285fa5debe4964dcd032852cf99370dd686c426"
        );
        let layout = read_layout(&data, "boot-linked.bin").unwrap();
        assert_eq!(layout.magic, MAGIC6);
        assert_eq!(layout.version(), 6);
        assert_eq!(layout.size, 44_728_320);
        assert_eq!(layout.entry, 128);
        assert_eq!(layout.nsegments, 12);
        assert_eq!(layout.nrelocs, 334_854);
        assert_eq!(layout.nimports, 1_215);
        assert_eq!(layout.flags, 1);
        assert_eq!(layout.procparam, 23_068_672);
        assert_eq!(layout.tls, [23_068_768, 0, 96, 16]);
        assert_eq!(layout.unwind, Some([16_194_188, 17_576_140, 1_381_952]));
        assert_eq!(layout.nbindings, 421);
        assert_eq!(layout.bindings_start, 376);
        assert_eq!(layout.segments_start, 10_480);
        assert_eq!(layout.names_start, 10_768);
        assert_eq!(layout.relocations_start, 166_288);
        assert_eq!(layout.image_start, 10_881_616);
        assert_eq!(module_bases(&data, "boot-linked.bin").unwrap().len(), 3);

        let mut rebuilt = Vec::with_capacity(data.len());
        write_header(
            &mut rebuilt,
            &Header {
                magic: layout.magic,
                size: layout.size,
                entry: layout.entry,
                nsegments: layout.nsegments,
                nrelocs: layout.nrelocs,
                nimports: layout.nimports,
                flags: layout.flags,
                procparam: layout.procparam,
                tls: layout.tls,
                modules: &layout.modules,
                unwind: layout.unwind,
                dt_fini: layout.dt_fini,
            },
        )
        .unwrap();
        let header_end = layout.header_end();
        assert_eq!(header_end, rebuilt.len());
        assert_eq!(&data[..header_end], &rebuilt[..]);
        rebuilt.extend_from_slice(&data[header_end..]);
        assert_eq!(&rebuilt, &data);
        // The rewrite must be byte-identical (asserted just above), so this is the same digest
        // as the as-read one: it guards against a writer that changes the image behind it.
        assert_eq!(
            hex(&Sha256::digest(&rebuilt)),
            "b1aa77094b572004ef2b7e9ac285fa5debe4964dcd032852cf99370dd686c426"
        );
    }
}
