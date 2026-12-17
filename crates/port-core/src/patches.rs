//! Compile selected shadPS4/GoldHEN XML patches into `out/patches.bin` for the loader.
//!
//! Patch addresses are PS4 virtual addresses (eboot base 0x400000); the loader's image places
//! eboot vaddr 0 at image offset 0. Only literal writes are supported (bytes, bytes16/32/64,
//! float32/64, utf8, utf16); pattern ("mask") patches are rejected by the built-in profile.
//! The built-in file anchors each site by Address/At plus OrigLen and OrigHash (SHA-256 of the
//! original bytes), so it carries no copied game code. A hash mismatch skips that patch whole.
//! Third-party files may still use Pattern/At instead.
//!
//! This is the Rust counterpart of `scripts/patches.py`. It keeps the same address/anchor rules,
//! output format (`G3PATCH2`) and `patch_status.json` shape. Every size and offset read from a
//! user-supplied XML or eboot is bounded before it is used.
use std::collections::{HashMap, HashSet};
use std::fmt;
use std::io;
use std::path::{Path, PathBuf};

use sha2::{Digest, Sha256};

use crate::py;

pub const EBOOT_BASE: u64 = 0x400000;

/// The same probe-image ceiling as `prepare.py`; an eboot image larger than this is refused.
pub const MAX_IMAGE: u64 = 512 * 1024 * 1024;
/// A patch XML is a few KiB; anything beyond this under that name is not one.
pub const MAX_XML_BYTES: u64 = 16 * 1024 * 1024;
/// One encoded Line/Value; bounds the allocation made from a user-supplied string.
pub const MAX_VALUE_BYTES: usize = 1 << 20;
/// An import/Name field in the XML; bounds a name used in a map key.
pub const MAX_NAME_BYTES: usize = 1 << 20;
/// `roxmltree` recurses once per level; deeper files are refused before parsing.
pub const MAX_DEPTH: usize = 32;
/// A base-chain longer than this is a cycle or an attack, not a patch file.
const MAX_BASE_DEPTH: usize = 32;

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum PatchError {
    /// A site was not found (PatchMismatch and signature failures); a patch is skipped for these.
    Lookup(String),
    /// Malformed input: address, digest, value, type, XML. Never skipped by `compile_patches`.
    Value(String),
    /// A file could not be read or written.
    Io(String),
    /// The XML document itself is invalid.
    Xml(String),
}

impl PatchError {
    pub fn message(&self) -> &str {
        match self {
            Self::Lookup(message)
            | Self::Value(message)
            | Self::Io(message)
            | Self::Xml(message) => message,
        }
    }
}

impl fmt::Display for PatchError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(self.message())
    }
}

impl std::error::Error for PatchError {}

impl From<io::Error> for PatchError {
    fn from(error: io::Error) -> Self {
        Self::Io(error.to_string())
    }
}

fn value_error(message: impl Into<String>) -> PatchError {
    PatchError::Value(message.into())
}

fn lookup_error(message: impl Into<String>) -> PatchError {
    PatchError::Lookup(message.into())
}

// ---------------------------------------------------------------------------------------------
// Small Python-compatible formatting helpers (error texts and patch_status.json are compared).
// ---------------------------------------------------------------------------------------------

/// Python's `str(x)` for a value that may be `None`.
fn py_opt(value: Option<&str>) -> String {
    value.map_or_else(|| "None".to_string(), str::to_string)
}

/// Python's `repr` of a list of strings (`['a', 'b']`).
fn py_list(values: &[String]) -> String {
    let items: Vec<String> = values.iter().map(|value| py::repr_str(value)).collect();
    format!("[{}]", items.join(", "))
}

/// Python's `{:#x}` for an `int`, including a minus for negatives (Rust's LowerHex is unsigned).
fn py_hex(value: i64) -> String {
    if value < 0 {
        format!("-{:#x}", -(value as i128))
    } else {
        format!("{value:#x}")
    }
}

/// A JSON string as `json.dumps(..., ensure_ascii=True)` writes it.
fn json_string(value: &str) -> String {
    let mut out = String::with_capacity(value.len() + 2);
    out.push('"');
    for c in value.chars() {
        match c {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\u{08}' => out.push_str("\\b"),
            '\u{0c}' => out.push_str("\\f"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c if (c as u32) < 0x20 => out.push_str(&format!("\\u{:04x}", c as u32)),
            c if (c as u32) < 0x7f => out.push(c),
            c => {
                let mut units = [0u16; 2];
                for unit in c.encode_utf16(&mut units) {
                    out.push_str(&format!("\\u{unit:04x}"));
                }
            }
        }
    }
    out.push('"');
    out
}

// ---------------------------------------------------------------------------------------------
// XML parsing, bounded before roxmltree sees it.
// ---------------------------------------------------------------------------------------------

/// An upper bound of the element nesting roxmltree reaches on `text`. Without entity
/// declarations, the depth of the tags outside comments, CDATA sections, processing
/// instructions and quoted attribute values; an entity may expand to markup, so with one every
/// `<` counts. Kept identical to the launcher's `core/patches.rs` guard.
fn nesting_bound(text: &str) -> usize {
    let bytes = text.as_bytes();
    if text.contains("<!ENTITY") {
        return bytes.iter().filter(|&&b| b == b'<').count();
    }
    let past = |from: usize, end: &[u8]| {
        bytes
            .get(from..)
            .and_then(|rest| rest.windows(end.len()).position(|w| w == end))
            .map_or(bytes.len(), |at| from + at + end.len())
    };
    let (mut depth, mut deepest, mut at) = (0usize, 0usize, 0usize);
    while let Some(start) = bytes
        .get(at..)
        .and_then(|rest| rest.iter().position(|&b| b == b'<'))
        .map(|i| at + i)
    {
        let tag = bytes.get(start..).unwrap_or_default();
        at = if tag.starts_with(b"<!--") {
            past(start + 4, b"-->")
        } else if tag.starts_with(b"<![CDATA[") {
            past(start + 9, b"]]>")
        } else if tag.starts_with(b"<?") {
            past(start + 2, b"?>")
        } else if tag.starts_with(b"<!") {
            start + 2
        } else if tag.starts_with(b"</") {
            depth = depth.saturating_sub(1);
            start + 2
        } else {
            let mut quote = None;
            let mut end = None;
            for (i, &b) in tag.iter().enumerate().skip(1) {
                match quote {
                    Some(q) if b == q => quote = None,
                    Some(_) => {}
                    None if b == b'"' || b == b'\'' => quote = Some(b),
                    None if b == b'>' => {
                        end = Some(i);
                        break;
                    }
                    None => {}
                }
            }
            let empty = end.is_some_and(|i| tag.get(i - 1) == Some(&b'/'));
            if !empty {
                depth += 1;
                deepest = deepest.max(depth);
            }
            end.map_or(bytes.len(), |i| start + i + 1)
        };
    }
    deepest
}

fn parse_document(text: &str) -> Result<roxmltree::Document<'_>, PatchError> {
    let depth = nesting_bound(text);
    if depth > MAX_DEPTH {
        return Err(PatchError::Xml(format!(
            "elements may nest {depth} deep (at most {MAX_DEPTH})"
        )));
    }
    let options = roxmltree::ParsingOptions {
        allow_dtd: true,
        ..Default::default()
    };
    roxmltree::Document::parse_with_options(text, options)
        .map_err(|error| PatchError::Xml(error.to_string()))
}

/// Read a patch XML with a hard size ceiling before decoding it.
pub fn read_xml(path: &Path) -> Result<String, PatchError> {
    let metadata = std::fs::metadata(path)
        .map_err(|error| PatchError::Io(format!("{}: {error}", path.display())))?;
    if metadata.len() > MAX_XML_BYTES {
        return Err(PatchError::Io(format!(
            "{}: patch XML is larger than the {MAX_XML_BYTES}-byte limit",
            path.display()
        )));
    }
    std::fs::read(path)
        .map_err(|error| PatchError::Io(format!("{}: {error}", path.display())))
        .and_then(|bytes| {
            String::from_utf8(bytes)
                .map_err(|error| PatchError::Xml(format!("{}: {error}", path.display())))
        })
}

// ---------------------------------------------------------------------------------------------
// Attribute records. Cloning them keeps line/target handling free of document lifetimes, and
// lets the external-patch reader share the same encoder after its document is dropped.
// ---------------------------------------------------------------------------------------------

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct Attrs {
    values: Vec<(String, String)>,
}

impl Attrs {
    fn from_node(node: &roxmltree::Node<'_, '_>) -> Self {
        Self {
            values: node
                .attributes()
                .map(|attribute| (attribute.name().to_string(), attribute.value().to_string()))
                .collect(),
        }
    }

    /// The attribute's value, exactly as `element.get(name)` returns it (`""` stays `""`).
    pub fn get(&self, name: &str) -> Option<&str> {
        self.values
            .iter()
            .find(|(key, _)| key == name)
            .map(|(_, value)| value.as_str())
    }

    /// A non-empty attribute, the truthiness test Python's `if element.get(...)` uses.
    fn truthy(&self, name: &str) -> Option<&str> {
        self.get(name).filter(|value| !value.is_empty())
    }
}

// ---------------------------------------------------------------------------------------------
// Python-compatible int()/bytes.fromhex()/float() parsing, with size bounds.
// ---------------------------------------------------------------------------------------------

fn int_error(text: &str, base: u32) -> PatchError {
    value_error(format!(
        "invalid literal for int() with base {base}: {}",
        py::repr_str(text)
    ))
}

/// `int(text, base)` for base 0 and 16, including underscores, a sign and the 0x/0o/0b prefixes.
pub fn parse_int(text: &str, base: u32) -> Result<i64, PatchError> {
    let trimmed = text.trim();
    if trimmed.is_empty() {
        return Err(int_error(text, base));
    }
    let (negative, rest) = match trimmed.as_bytes()[0] {
        b'+' => (false, &trimmed[1..]),
        b'-' => (true, &trimmed[1..]),
        _ => (false, trimmed),
    };
    if rest.is_empty() {
        return Err(int_error(text, base));
    }
    let (base, digits) = if base == 0 {
        let lower = rest.to_ascii_lowercase();
        if lower.strip_prefix("0x").is_some() {
            (16, &rest[2..])
        } else if lower.strip_prefix("0o").is_some() {
            (8, &rest[2..])
        } else if lower.strip_prefix("0b").is_some() {
            (2, &rest[2..])
        } else {
            // Python 3's int(s, 0) refuses leading zeros before a non-zero digit.
            let unsigned = rest.trim_start_matches('0');
            if rest.len() > 1 && !unsigned.is_empty() && unsigned.len() != rest.len() {
                return Err(int_error(text, base));
            }
            (10, rest)
        }
    } else {
        let lower = rest.to_ascii_lowercase();
        let prefix = match base {
            16 => "0x",
            8 => "0o",
            2 => "0b",
            _ => "",
        };
        if !prefix.is_empty() {
            lower
                .strip_prefix(prefix)
                .map_or((base, rest), |_| (base, &rest[2..]))
        } else {
            (base, rest)
        }
    };
    if digits.is_empty() {
        return Err(int_error(text, base));
    }
    let mut value: i128 = 0;
    let mut previous_underscore = true;
    for c in digits.chars() {
        if c == '_' {
            if previous_underscore {
                return Err(int_error(text, base));
            }
            previous_underscore = true;
            continue;
        }
        let digit = c.to_digit(base).ok_or_else(|| int_error(text, base))?;
        value = value
            .checked_mul(i128::from(base))
            .and_then(|value| value.checked_add(i128::from(digit)))
            .ok_or_else(|| int_error(text, base))?;
        previous_underscore = false;
    }
    if previous_underscore {
        return Err(int_error(text, base));
    }
    if negative {
        value = -value;
    }
    i64::try_from(value).map_err(|_| int_error(text, base))
}

/// `bytes.fromhex(text)`: ASCII whitespace between bytes is skipped; odd digits are refused.
pub fn from_hex(text: &str) -> Result<Vec<u8>, PatchError> {
    let mut digits = Vec::with_capacity(text.len());
    for (position, c) in text.char_indices() {
        if c.is_ascii_whitespace() {
            continue;
        }
        if !c.is_ascii_hexdigit() {
            return Err(value_error(format!(
                "non-hexadecimal number found in fromhex() arg at position {position}"
            )));
        }
        digits.push(c);
    }
    if digits.len() % 2 != 0 {
        return Err(value_error(format!(
            "non-hexadecimal number found in fromhex() arg at position {}",
            text.len().saturating_sub(1)
        )));
    }
    if digits.len() / 2 > MAX_VALUE_BYTES {
        return Err(value_error(format!(
            "patch value is larger than the {MAX_VALUE_BYTES}-byte limit"
        )));
    }
    let mut out = Vec::with_capacity(digits.len() / 2);
    for pair in digits.chunks(2) {
        let high = pair[0].to_digit(16).unwrap_or(0);
        let low = pair[1].to_digit(16).unwrap_or(0);
        out.push(((high << 4) | low) as u8);
    }
    Ok(out)
}

fn parse_float(text: &str) -> Result<f64, PatchError> {
    let cleaned = text.trim().replace('_', "");
    let lower = cleaned.to_ascii_lowercase();
    match lower.as_str() {
        "inf" | "+inf" | "infinity" | "+infinity" => Ok(f64::INFINITY),
        "-inf" | "-infinity" => Ok(f64::NEG_INFINITY),
        "nan" | "+nan" | "-nan" => Ok(f64::NAN),
        _ => cleaned.parse::<f64>().map_err(|_| {
            value_error(format!(
                "could not convert string to float: {}",
                py::repr_str(text)
            ))
        }),
    }
}

// ---------------------------------------------------------------------------------------------
// Literal writes.
// ---------------------------------------------------------------------------------------------

fn bytes_le(value: i64, width: usize, text: &str) -> Result<Vec<u8>, PatchError> {
    if value < 0 {
        return Err(value_error(format!(
            "can't convert negative int to unsigned ({text})"
        )));
    }
    let limit = 1i128 << (width * 8);
    if i128::from(value) >= limit {
        return Err(value_error(format!(
            "int too big to convert ({text} needs {width} bytes)"
        )));
    }
    Ok((value as u64).to_le_bytes()[..width].to_vec())
}

fn encode_line(attrs: &Attrs) -> Result<Vec<u8>, PatchError> {
    let kind = attrs.get("Type");
    let value = attrs.get("Value");
    let Some(kind) = kind else {
        return Err(value_error(format!(
            "unsupported patch type {}",
            py_opt(None)
        )));
    };
    let value = value.unwrap_or("");
    let data = match kind {
        "bytes" => from_hex(&value.replace(' ', ""))?,
        "bytes16" | "bytes32" | "bytes64" => {
            let width = kind[5..].parse::<usize>().map_err(|_| {
                value_error(format!("unsupported patch type {}", py::repr_str(kind)))
            })? / 8;
            bytes_le(parse_int(value, 0)?, width, value)?
        }
        "float32" => {
            let number = parse_float(value)?;
            if number.is_finite() && number.abs() > f32::MAX as f64 {
                return Err(value_error("float too large to pack with f format"));
            }
            (number as f32).to_le_bytes().to_vec()
        }
        "float64" => parse_float(value)?.to_le_bytes().to_vec(),
        "utf8" => {
            let mut out = value.as_bytes().to_vec();
            out.push(0);
            out
        }
        "utf16" => {
            let mut out = Vec::with_capacity(value.len() * 2 + 2);
            for unit in value.encode_utf16() {
                out.extend_from_slice(&unit.to_le_bytes());
            }
            out.extend_from_slice(&[0, 0]);
            out
        }
        other => {
            return Err(value_error(format!(
                "unsupported patch type {}",
                py::repr_str(other)
            )))
        }
    };
    if data.len() > MAX_VALUE_BYTES {
        return Err(value_error(format!(
            "patch value is larger than the {MAX_VALUE_BYTES}-byte limit"
        )));
    }
    Ok(data)
}

/// Value bytes with each `{rel:NAME:TAIL}` replaced by the rel32 to target NAME, measured from
/// the end of the instruction (TAIL bytes after the operand).
fn fill_value(value: &str, at: i64, targets: &HashMap<String, i64>) -> Result<Vec<u8>, PatchError> {
    let text = value.replace(' ', "");
    let mut out = Vec::new();
    let mut index = 0usize;
    while index < text.len() {
        if text.as_bytes()[index] == b'{' {
            if let Some(close) = text[index + 1..].find('}') {
                let inner = &text[index + 1..index + 1 + close];
                let parts: Vec<&str> = inner.split(':').collect();
                if parts.len() != 3 {
                    return Err(value_error(format!(
                        "not enough values to unpack (expected 3, got {})",
                        parts.len()
                    )));
                }
                let name = parts[1];
                let tail = parse_int(parts[2], 0)?;
                let target = targets.get(name).copied().ok_or_else(|| {
                    value_error(format!("target {} is not defined", py::repr_str(name)))
                })?;
                let relative = target
                    .checked_sub(
                        at.checked_add(out.len() as i64)
                            .and_then(|n| n.checked_add(4))
                            .and_then(|n| n.checked_add(tail))
                            .ok_or_else(|| value_error("rel32 offset overflow"))?,
                    )
                    .ok_or_else(|| value_error("rel32 offset overflow"))?;
                let relative = i32::try_from(relative)
                    .map_err(|_| value_error("rel32 target is out of range"))?;
                out.extend_from_slice(&relative.to_le_bytes());
                index += close + 2;
                continue;
            }
        }
        let end = text[index..]
            .find('{')
            .map_or(text.len(), |offset| index + offset);
        out.extend_from_slice(&from_hex(&text[index..end])?);
        index = end;
    }
    if out.len() > MAX_VALUE_BYTES {
        return Err(value_error(format!(
            "patch value is larger than the {MAX_VALUE_BYTES}-byte limit"
        )));
    }
    Ok(out)
}

// ---------------------------------------------------------------------------------------------
// Signatures (third-party files) and SHA-256 anchors (built-in file).
// ---------------------------------------------------------------------------------------------

/// `"11 22 ?? 44"` -> `[Some(0x11), Some(0x22), None, Some(0x44)]`.
pub fn parse_pattern(text: &str) -> Result<Vec<Option<u8>>, PatchError> {
    let mut pattern = Vec::new();
    for token in text.split_whitespace() {
        if token == "??" {
            pattern.push(None);
            continue;
        }
        let value = parse_int(token, 16)?;
        if !(0..=255).contains(&value) {
            return Err(value_error(format!(
                "byte must be in range(0, 256): {token}"
            )));
        }
        pattern.push(Some(value as u8));
    }
    Ok(pattern)
}

fn find_from(haystack: &[u8], needle: &[u8], from: usize) -> Option<usize> {
    if from > haystack.len() {
        return None;
    }
    if needle.is_empty() {
        return Some(from);
    }
    if needle.len() == 1 {
        return haystack[from..]
            .iter()
            .position(|&byte| byte == needle[0])
            .map(|at| from + at);
    }
    haystack[from..]
        .windows(needle.len())
        .position(|window| window == needle)
        .map(|at| from + at)
}

/// Image offsets where `pattern` matches, at most `limit` of them.
pub fn find_pattern(
    image: &[u8],
    pattern: &[Option<u8>],
    limit: usize,
) -> Result<Vec<usize>, PatchError> {
    let mut runs = Vec::new();
    let mut start: Option<usize> = None;
    for (index, byte) in pattern.iter().chain(std::iter::once(&None)).enumerate() {
        match (byte, start) {
            (Some(_), None) => start = Some(index),
            (None, Some(first)) => {
                runs.push((first, index));
                start = None;
            }
            _ => {}
        }
    }
    let Some((a, b)) = runs
        .iter()
        .copied()
        .max_by_key(|(first, last)| last - first)
    else {
        return Err(value_error("pattern without fixed bytes"));
    };
    let anchor: Vec<u8> = pattern[a..b].iter().filter_map(|byte| *byte).collect();
    if anchor.is_empty() {
        return Err(value_error("pattern without fixed bytes"));
    }
    let mut found = Vec::new();
    let mut at = find_from(image, &anchor, 0);
    while let Some(position) = at {
        if let Some(offset) = position.checked_sub(a) {
            if offset + pattern.len() <= image.len()
                && pattern
                    .iter()
                    .enumerate()
                    .all(|(i, byte)| byte.is_none_or(|expected| image[offset + i] == expected))
            {
                found.push(offset);
                if found.len() >= limit {
                    break;
                }
            }
        }
        at = find_from(image, &anchor, position + 1);
    }
    Ok(found)
}

fn verify_anchor(
    image: &[u8],
    start: i64,
    length: i64,
    digest: &str,
    address: &str,
) -> Result<(), PatchError> {
    let (algorithm, _separator, expected) = match digest.split_once(':') {
        Some((algorithm, expected)) => (algorithm, ":", expected),
        None => (digest, "", ""),
    };
    let expected = expected.trim().to_ascii_lowercase();
    if algorithm != "sha256"
        || expected.len() != 64
        || !expected
            .bytes()
            .all(|byte| byte.is_ascii_hexdigit() && !byte.is_ascii_uppercase())
    {
        return Err(value_error(format!(
            "{address}: OrigHash must be \"sha256:<64 hex digits>\""
        )));
    }
    if length <= 0 {
        return Err(value_error(format!("{address}: OrigLen must be positive")));
    }
    let end = start
        .checked_add(length)
        .ok_or_else(|| value_error(format!("{address}: the anchor window is outside the eboot")))?;
    if start < 0 || end > image.len() as i64 {
        return Err(value_error(format!(
            "{address}: the anchor window is outside the eboot"
        )));
    }
    let actual = hex_digest(&image[start as usize..end as usize]);
    if actual != expected {
        return Err(lookup_error(format!(
            "original bytes at {address} do not match the recorded SHA-256 \
             (unsupported eboot or version)"
        )));
    }
    Ok(())
}

fn hex_digest(data: &[u8]) -> String {
    let digest = Sha256::digest(data);
    digest.iter().map(|byte| format!("{byte:02x}")).collect()
}

/// Image offset of a Line's or Target's site.
///
/// Built-in lines: Address minus At, verified against OrigLen/OrigHash (SHA-256); no original
/// bytes are stored. Third-party files: a unique Pattern plus At, else Address alone.
fn locate(image: &[u8], attrs: &Attrs, prefix: &str) -> Result<i64, PatchError> {
    let address = attrs.truthy("Address");
    let digest_key = format!("{prefix}OrigHash");
    let digest = attrs.truthy(&digest_key);
    if let Some(digest) = digest {
        let Some(address) = address else {
            return Err(value_error(format!("{prefix}OrigHash needs an Address")));
        };
        let offset = parse_int(address, 0)?
            .checked_sub(EBOOT_BASE as i64)
            .ok_or_else(|| value_error(format!("{address}: address overflow")))?;
        let at = parse_int(attrs.get(&format!("{prefix}At")).unwrap_or("0"), 0)?;
        let length = parse_int(attrs.get(&format!("{prefix}OrigLen")).unwrap_or("0"), 0)?;
        let start = offset
            .checked_sub(at)
            .ok_or_else(|| value_error(format!("{address}: anchor offset overflow")))?;
        verify_anchor(image, start, length, digest, address)?;
        return Ok(offset);
    }
    let pattern_key = format!("{prefix}Pattern");
    let Some(pattern) = attrs.truthy(&pattern_key) else {
        let Some(address) = address else {
            return Err(value_error(
                "a Line needs Address, or OrigHash with Address",
            ));
        };
        return parse_int(address, 0)?
            .checked_sub(EBOOT_BASE as i64)
            .ok_or_else(|| value_error(format!("{address}: address overflow")));
    };
    let found = find_pattern(image, &parse_pattern(pattern)?, 2)?;
    if found.len() != 1 {
        return Err(lookup_error(if found.is_empty() {
            "signature not found"
        } else {
            "signature found more than once"
        }));
    }
    let at = parse_int(attrs.get(&format!("{prefix}At")).unwrap_or("0"), 0)?;
    (found[0] as i64)
        .checked_add(at)
        .ok_or_else(|| value_error("signature offset overflow"))
}

fn resolve_targets(
    image: &[u8],
    targets: &[Attrs],
    sites: &[i64],
) -> Result<HashMap<String, i64>, PatchError> {
    let mut resolved = HashMap::new();
    for target in targets {
        let Some(name) = target.get("Name") else {
            return Err(value_error("a Target needs a Name"));
        };
        if let Some(line) = target.truthy("Line") {
            let index = parse_int(line, 0)?;
            let index = if index < 0 {
                sites
                    .len()
                    .checked_sub(index.unsigned_abs() as usize)
                    .ok_or_else(|| value_error(format!("Line index {index} is out of range")))?
            } else {
                index as usize
            };
            let site = sites
                .get(index)
                .copied()
                .ok_or_else(|| value_error(format!("Line index {index} is out of range")))?;
            resolved.insert(name.to_string(), site);
            continue;
        }
        let mut at = locate(image, target, "")?;
        if target.truthy("Ref").is_some() {
            if at < 0 || at.checked_add(4).is_none_or(|end| end > image.len() as i64) {
                return Err(value_error(format!("{name}: Ref is outside the eboot")));
            }
            let mut raw = [0u8; 4];
            raw.copy_from_slice(&image[at as usize..at as usize + 4]);
            let displacement = i32::from_le_bytes(raw) as i64;
            let tail = parse_int(target.get("Tail").unwrap_or("0"), 0)?;
            at = at
                .checked_add(4)
                .and_then(|n| n.checked_add(tail))
                .and_then(|n| n.checked_add(displacement))
                .ok_or_else(|| value_error(format!("{name}: target offset overflow")))?;
        }
        resolved.insert(name.to_string(), at);
    }
    Ok(resolved)
}

/// A Metadata with its Base's Lines and Targets in front (one set of hooks plus values).
#[derive(Debug, Clone)]
struct FlatMeta {
    name: Option<String>,
    lines: Vec<Attrs>,
    targets: Vec<Attrs>,
}

fn flatten_meta(
    node: roxmltree::Node<'_, '_>,
    every: &[roxmltree::Node<'_, '_>],
    depth: usize,
) -> Result<FlatMeta, PatchError> {
    if depth > MAX_BASE_DEPTH {
        return Err(value_error(format!(
            "{}: base patches nest more than {MAX_BASE_DEPTH} deep",
            py_opt(node.attribute("Name"))
        )));
    }
    let mut flat = FlatMeta {
        name: node.attribute("Name").map(str::to_string),
        lines: Vec::new(),
        targets: Vec::new(),
    };
    if let Some(base) = node.attribute("Base").filter(|value| !value.is_empty()) {
        let parent = every.iter().find(|candidate| {
            candidate.attribute("Name") == Some(base)
                && candidate.attribute("AppVer") == node.attribute("AppVer")
        });
        let Some(parent) = parent else {
            return Err(value_error(format!(
                "{}: its base patch {} is missing",
                py_opt(node.attribute("Name")),
                py::repr_str(base)
            )));
        };
        let parent = flatten_meta(*parent, every, depth + 1)?;
        flat.lines.extend(parent.lines);
        flat.targets.extend(parent.targets);
    }
    for descendant in node.descendants().filter(|n| n.has_tag_name("Line")) {
        flat.lines.push(Attrs::from_node(&descendant));
    }
    for descendant in node.descendants().filter(|n| n.has_tag_name("Target")) {
        flat.targets.push(Attrs::from_node(&descendant));
    }
    Ok(flat)
}

fn in_segments(segments: &[(u64, u64)], offset: i64, length: usize) -> bool {
    let start = i128::from(offset);
    let end = start + length as i128;
    segments.iter().any(|(segment_start, segment_end)| {
        i128::from(*segment_start) <= start && end <= i128::from(*segment_end)
    })
}

/// Writes of the named patches. With the game's image, each site is found by its signature (any
/// build); without it, at the reference build's Address. A Line with a Target writes at that
/// Target instead. A patch whose sites are not all found is left out whole, with the reason in
/// `skipped[name]`. A patch may have several Metadata of the same Name, one per build of the
/// game (base and update): the first whose sites are all found is used.
/// `app_version` None: any version.
pub fn compile_patches_text(
    xml: &str,
    names: &[String],
    app_version: Option<&str>,
    segments: &[(u64, u64)],
    image: Option<&[u8]>,
    mut skipped: Option<&mut Vec<(String, String)>>,
) -> Result<Vec<(usize, Vec<u8>)>, PatchError> {
    let document = parse_document(xml)?;
    let every: Vec<roxmltree::Node<'_, '_>> = document
        .descendants()
        .filter(|node| node.has_tag_name("Metadata"))
        .filter(|node| {
            app_version.is_none_or(|version| node.attribute("AppVer") == Some(version))
                && node.attribute("AppElf").unwrap_or("eboot.bin") == "eboot.bin"
        })
        .collect();
    let mut found: Vec<(String, Vec<FlatMeta>)> = Vec::new();
    for meta in &every {
        let Some(name) = meta.attribute("Name") else {
            continue;
        };
        if !names.iter().any(|wanted| wanted == name) {
            continue;
        }
        let flat = flatten_meta(*meta, &every, 0)?;
        match found.iter_mut().find(|(known, _)| known == name) {
            Some((_, metas)) => metas.push(flat),
            None => found.push((name.to_string(), vec![flat])),
        }
    }
    let missing: Vec<String> = names
        .iter()
        .filter(|name| !found.iter().any(|(known, _)| known == *name))
        .cloned()
        .collect();
    if !missing.is_empty() {
        return Err(value_error(format!(
            "patches not found for app version {}: {}",
            py_opt(app_version),
            py_list(&missing)
        )));
    }

    let mut writes = Vec::new();
    for name in names {
        let metas = found
            .iter()
            .find(|(known, _)| known == name)
            .map(|(_, metas)| metas)
            .ok_or_else(|| {
                value_error(format!(
                    "patches not found for app version {}",
                    py_opt(app_version)
                ))
            })?;
        let mut chosen: Option<(&FlatMeta, Vec<i64>, HashMap<String, i64>)> = None;
        let mut last_error: Option<String> = None;
        for meta in metas {
            let result = (|| -> Result<(Vec<i64>, HashMap<String, i64>), PatchError> {
                let mut sites = Vec::with_capacity(meta.lines.len());
                for line in &meta.lines {
                    match image {
                        Some(image) => sites.push(locate(image, line, "")?),
                        None => {
                            let address = line.truthy("Address").ok_or_else(|| {
                                value_error(format!(
                                    "{}: a Line needs an Address",
                                    py_opt(meta.name.as_deref())
                                ))
                            })?;
                            sites.push(
                                parse_int(address, 0)?
                                    .checked_sub(EBOOT_BASE as i64)
                                    .ok_or_else(|| value_error("address overflow"))?,
                            );
                        }
                    }
                }
                let targets = match image {
                    Some(image) => resolve_targets(image, &meta.targets, &sites)?,
                    None => {
                        let mut targets = HashMap::new();
                        for target in &meta.targets {
                            let Some(target_name) = target.get("Name") else {
                                continue;
                            };
                            let address = target.truthy("Address").ok_or_else(|| {
                                value_error(format!("target {target_name} needs an Address"))
                            })?;
                            targets.insert(
                                target_name.to_string(),
                                parse_int(address, 0)?
                                    .checked_sub(EBOOT_BASE as i64)
                                    .ok_or_else(|| value_error("address overflow"))?,
                            );
                        }
                        targets
                    }
                };
                let sites = meta
                    .lines
                    .iter()
                    .zip(sites)
                    .map(|(line, site)| {
                        line.truthy("Target").map_or(Ok(site), |target| {
                            targets.get(target).copied().ok_or_else(|| {
                                value_error(format!(
                                    "target {} is not defined",
                                    py::repr_str(target)
                                ))
                            })
                        })
                    })
                    .collect::<Result<Vec<_>, PatchError>>()?;
                Ok((sites, targets))
            })();
            match result {
                Ok((sites, targets)) => {
                    chosen = Some((meta, sites, targets));
                    break;
                }
                Err(PatchError::Lookup(message)) => {
                    last_error = Some(message);
                }
                Err(error) => return Err(error),
            }
            if image.is_none() {
                break;
            }
        }
        let Some((meta, sites, targets)) = chosen else {
            let reason = last_error.unwrap_or_else(|| "signature not found".to_string());
            match skipped.as_deref_mut() {
                Some(list) => set_skip(list, name, &reason),
                None => return Err(value_error(format!("{name}: {reason}"))),
            }
            continue;
        };
        for (line, offset) in meta.lines.iter().zip(sites) {
            let value = line.get("Value").unwrap_or("");
            let data = if value.contains('{') {
                fill_value(value, offset, &targets)?
            } else {
                encode_line(line)?
            };
            if !in_segments(segments, offset, data.len()) {
                return Err(value_error(format!(
                    "{name}: address {} is outside the eboot",
                    py_hex(offset + EBOOT_BASE as i64)
                )));
            }
            let offset = usize::try_from(offset)
                .map_err(|_| value_error(format!("{name}: negative patch offset")))?;
            writes.push((offset, data));
        }
    }
    Ok(writes)
}

fn set_skip(list: &mut Vec<(String, String)>, name: &str, reason: &str) {
    if let Some(entry) = list.iter_mut().find(|(known, _)| known == name) {
        entry.1 = reason.to_string();
    } else {
        list.push((name.to_string(), reason.to_string()));
    }
}

/// [`compile_patches_text`] for a patch file.
pub fn compile_patches(
    xml: &Path,
    names: &[String],
    app_version: Option<&str>,
    segments: &[(u64, u64)],
    image: Option<&[u8]>,
    skipped: Option<&mut Vec<(String, String)>>,
) -> Result<Vec<(usize, Vec<u8>)>, PatchError> {
    let text = read_xml(xml)?;
    compile_patches_text(&text, names, app_version, segments, image, skipped)
}

// ---------------------------------------------------------------------------------------------
// The metadata view the launcher and run.py share.
// ---------------------------------------------------------------------------------------------

/// One `Metadata` element of a patch file.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct PatchMeta {
    pub name: String,
    pub author: Option<String>,
    pub note: Option<String>,
    pub enabled_by_default: bool,
}

fn non_empty(value: Option<&str>) -> Option<String> {
    value.filter(|value| !value.is_empty()).map(str::to_string)
}

fn meta_of(node: roxmltree::Node<'_, '_>) -> PatchMeta {
    PatchMeta {
        name: node.attribute("Name").unwrap_or_default().to_string(),
        author: non_empty(node.attribute("Author")),
        note: non_empty(node.attribute("Note")),
        enabled_by_default: node
            .attribute("isEnabled")
            .is_some_and(|value| value.eq_ignore_ascii_case("true")),
    }
}

/// The patches the XML has for this app version, in file order. The built-in file must not
/// carry original game bytes: every Line is anchored by Address/At and a SHA-256
/// (`OrigHash`/`OrigLen`). A `Pattern` means the file is still the old, game-byte form and is
/// refused instead of silently shipping it.
pub fn game_patch_metas_text(text: &str, app_version: &str) -> Result<Vec<PatchMeta>, PatchError> {
    let document = parse_document(text)?;
    if document
        .descendants()
        .any(|node| node.attribute("Pattern").is_some())
    {
        return Err(PatchError::Xml(
            "the built-in patch file carries original game bytes (Pattern); use OrigHash/OrigLen"
                .into(),
        ));
    }
    if let Some(line) = document.descendants().find(|node| {
        node.has_tag_name("Line")
            && (node.attribute("OrigHash").is_none() || node.attribute("OrigLen").is_none())
    }) {
        return Err(PatchError::Xml(format!(
            "line at {} is not anchored by OrigHash/OrigLen",
            line.attribute("Address").unwrap_or("?")
        )));
    }
    Ok(document
        .descendants()
        .filter(|node| node.has_tag_name("Metadata"))
        .filter(|node| node.attribute("AppVer") == Some(app_version))
        .map(meta_of)
        .collect())
}

pub fn game_patch_metas(xml: &Path, app_version: &str) -> Result<Vec<PatchMeta>, PatchError> {
    game_patch_metas_text(&read_xml(xml)?, app_version)
}

/// The patches the launcher offers: without the resolution/frame-rate ones (they follow the
/// Graphics page) and the always-on fixes.
pub fn selectable(metas: &[PatchMeta]) -> Vec<PatchMeta> {
    metas
        .iter()
        .filter(|meta| {
            !(meta.name.starts_with("Resolution Patch")
                || meta.name.starts_with("Frame Rate Patch")
                || ALWAYS_ON.contains(&meta.name.as_str()))
        })
        .cloned()
        .collect()
}

pub const EXCLUSIVE_PREFIX: &str = "Resolution Patch";
pub const REPLACED_BY_EXCLUSIVE: &[&str] = &["Bug Fix - Texture Corruption Fix"];
pub const ALWAYS_ON: &[&str] = &["Bug Fix - Startup Black Screen"];

struct FileMetadata {
    name: Option<String>,
    app_version: Option<String>,
    enabled: bool,
}

fn file_metadata(document: &roxmltree::Document<'_>) -> Vec<FileMetadata> {
    document
        .descendants()
        .filter(|node| node.has_tag_name("Metadata"))
        .map(|node| FileMetadata {
            name: node.attribute("Name").map(str::to_string),
            app_version: node.attribute("AppVer").map(str::to_string),
            enabled: node
                .attribute("isEnabled")
                .is_some_and(|value| value.eq_ignore_ascii_case("true")),
        })
        .collect()
}

/// The file's isEnabled patches for this version, then the names in `extra` (";"-separated).
/// `only`: `extra` is the whole selection (the launcher's), without the file's defaults but with
/// the ALWAYS_ON ones.
pub fn selected_patches_text(
    text: &str,
    app_version: &str,
    extra: &str,
    only: bool,
) -> Result<Vec<String>, PatchError> {
    let document = parse_document(text)?;
    let metas = file_metadata(&document);
    let mut names: Vec<String> = if only {
        Vec::new()
    } else {
        metas
            .iter()
            .filter(|meta| meta.app_version.as_deref() == Some(app_version) && meta.enabled)
            .filter_map(|meta| meta.name.clone())
            .collect()
    };
    for name in extra
        .split(';')
        .map(str::trim)
        .filter(|name| !name.is_empty())
    {
        if !names.iter().any(|known| known == name) {
            names.push(name.to_string());
        }
    }
    for meta in &metas {
        if meta.app_version.as_deref() != Some(app_version) {
            continue;
        }
        let Some(name) = meta.name.as_deref() else {
            continue;
        };
        if ALWAYS_ON.contains(&name) && !names.iter().any(|known| known == name) {
            names.push(name.to_string());
        }
    }
    let exclusive: Vec<String> = names
        .iter()
        .filter(|name| name.starts_with(EXCLUSIVE_PREFIX))
        .cloned()
        .collect();
    if exclusive.len() > 1 {
        return Err(value_error(format!(
            "choose one resolution patch, not {}",
            py_list(&exclusive)
        )));
    }
    if exclusive.is_empty() {
        Ok(names)
    } else {
        Ok(names
            .into_iter()
            .filter(|name| !REPLACED_BY_EXCLUSIVE.contains(&name.as_str()))
            .collect())
    }
}

pub fn selected_patches(
    xml: &Path,
    app_version: &str,
    extra: &str,
    only: bool,
) -> Result<Vec<String>, PatchError> {
    selected_patches_text(&read_xml(xml)?, app_version, extra, only)
}

/// Names of the patches the XML has for this app version.
pub fn available_patches_text(
    text: &str,
    app_version: &str,
) -> Result<HashSet<String>, PatchError> {
    Ok(file_metadata(&parse_document(text)?)
        .into_iter()
        .filter(|meta| meta.app_version.as_deref() == Some(app_version))
        .filter_map(|meta| meta.name)
        .collect())
}

pub fn available_patches(xml: &Path, app_version: &str) -> Result<HashSet<String>, PatchError> {
    available_patches_text(&read_xml(xml)?, app_version)
}

fn pixels(size: &str) -> (u128, String) {
    match size.split_once('x') {
        Some((width, height))
            if width.bytes().all(|b| b.is_ascii_digit())
                && height.bytes().all(|b| b.is_ascii_digit()) =>
        {
            match (width.parse::<u128>(), height.parse::<u128>()) {
                (Ok(width), Ok(height)) => (width * height, size.to_string()),
                _ => (1 << 60, size.to_string()),
            }
        }
        _ => (1 << 60, size.to_string()),
    }
}

/// Sizes ("3440x1440") of the "Resolution Patch - <size>" entries, smallest first.
pub fn resolution_names(paths: &[PathBuf]) -> Vec<String> {
    let mut found: Vec<String> = Vec::new();
    for path in paths {
        let Ok(text) = read_xml(path) else {
            continue;
        };
        let Ok(document) = parse_document(&text) else {
            continue;
        };
        for meta in document
            .descendants()
            .filter(|node| node.has_tag_name("Metadata"))
        {
            let name = meta.attribute("Name").unwrap_or("");
            let Some(rest) = name.strip_prefix(EXCLUSIVE_PREFIX) else {
                continue;
            };
            let Some(size) = rest.strip_prefix(" - ") else {
                continue;
            };
            let size = size.trim();
            if !size.is_empty() && !found.iter().any(|known| known == size) {
                found.push(size.to_string());
            }
        }
    }
    found.sort_by_key(|size| pixels(size));
    found
}

/// Names of the patches of these files that are on by default (isEnabled), for this app version.
pub fn default_enabled(paths: &[PathBuf], app_version: &str) -> Vec<String> {
    let mut names = Vec::new();
    for path in paths {
        let Ok(text) = read_xml(path) else {
            continue;
        };
        let Ok(document) = parse_document(&text) else {
            continue;
        };
        names.extend(
            file_metadata(&document)
                .into_iter()
                .filter(|meta| meta.app_version.as_deref() == Some(app_version) && meta.enabled)
                .filter_map(|meta| meta.name),
        );
    }
    names
}

fn number_after(text: &str, marker: &str, suffix: &str) -> Option<u32> {
    let mut from = 0;
    while let Some(at) = text[from..].find(marker) {
        let start = from + at + marker.len();
        let digits: String = text[start..]
            .chars()
            .take_while(char::is_ascii_digit)
            .collect();
        if !digits.is_empty() && text[start + digits.len()..].starts_with(suffix) {
            return digits.parse().ok();
        }
        from = start;
    }
    None
}

/// (direct memory MiB, VBlank Hz) the selected patches' notes ask for, None when not needed.
pub fn patch_requirements_text(
    text: &str,
    names: &[String],
    app_version: &str,
) -> Result<(Option<u32>, Option<u32>), PatchError> {
    let document = parse_document(text)?;
    let mut dmem: Option<u32> = None;
    let mut vblank: Option<u32> = None;
    for meta in document
        .descendants()
        .filter(|node| node.has_tag_name("Metadata"))
    {
        let Some(name) = meta.attribute("Name") else {
            continue;
        };
        if !names.iter().any(|wanted| wanted == name)
            || meta.attribute("AppVer") != Some(app_version)
        {
            continue;
        }
        let note = meta.attribute("Note").unwrap_or("");
        if let Some(mib) = number_after(note, "DMEM to ", " MB") {
            dmem = Some(dmem.unwrap_or(0).max(5056 + mib));
        }
        if let Some(fps) = number_after(note, "VBlank to ", " FPS") {
            vblank = Some(vblank.unwrap_or(0).max(fps));
        }
    }
    Ok((dmem, vblank))
}

pub fn patch_requirements(
    xml: &Path,
    names: &[String],
    app_version: &str,
) -> Result<(Option<u32>, Option<u32>), PatchError> {
    patch_requirements_text(&read_xml(xml)?, names, app_version)
}

/// Why a dump of `actual` cannot use patches written for `expected`, or None when it can.
/// A missing APP_VER is not a refusal: the SHA-256 anchors still decide each patch.
pub fn version_error(actual: Option<&str>, expected: &str) -> Option<String> {
    match actual {
        Some(actual) if actual != expected => Some(format!(
            "game version {actual}, built-in patches are for {expected}"
        )),
        _ => None,
    }
}

pub const DMEM_RETAIL_MB: u32 = 5056;

// ---------------------------------------------------------------------------------------------
// eboot.elf -> image + segments (the same PT_LOAD view `patches.py` uses).
// ---------------------------------------------------------------------------------------------

fn u16_at(data: &[u8], offset: usize) -> Result<u16, PatchError> {
    let bytes = data
        .get(offset..offset + 2)
        .ok_or_else(|| value_error("eboot is truncated"))?;
    Ok(u16::from_le_bytes([bytes[0], bytes[1]]))
}

fn u64_at(data: &[u8], offset: usize) -> Result<u64, PatchError> {
    let bytes = data
        .get(offset..offset + 8)
        .ok_or_else(|| value_error("eboot is truncated"))?;
    let mut raw = [0u8; 8];
    raw.copy_from_slice(bytes);
    Ok(u64::from_le_bytes(raw))
}

fn u32_at(data: &[u8], offset: usize) -> Result<u32, PatchError> {
    let bytes = data
        .get(offset..offset + 4)
        .ok_or_else(|| value_error("eboot is truncated"))?;
    Ok(u32::from_le_bytes([bytes[0], bytes[1], bytes[2], bytes[3]]))
}

/// The `PT_LOAD` virtual-address ranges of an `eboot.elf`.
pub fn eboot_segments(elf: &[u8]) -> Result<Vec<(u64, u64)>, PatchError> {
    let phoff = usize::try_from(u64_at(elf, 0x20)?)
        .map_err(|_| value_error("eboot program-header offset is too large"))?;
    let phentsize = usize::from(u16_at(elf, 0x36)?);
    let phnum = usize::from(u16_at(elf, 0x38)?);
    if phentsize < 56 {
        return Err(value_error("unsupported program-header size"));
    }
    let mut segments = Vec::new();
    for index in 0..phnum {
        let at = index
            .checked_mul(phentsize)
            .and_then(|offset| offset.checked_add(phoff))
            .ok_or_else(|| value_error("eboot program-header table overflows"))?;
        if u32_at(elf, at)? == 1 {
            let vaddr = u64_at(elf, at + 16)?;
            let memsz = u64_at(elf, at + 40)?;
            let end = vaddr
                .checked_add(memsz)
                .ok_or_else(|| value_error("eboot segment overflows"))?;
            segments.push((vaddr, end));
        }
    }
    Ok(segments)
}

/// The `PT_LOAD` file bytes of `eboot.elf` at their virtual addresses (image offsets).
pub fn eboot_image(elf: &[u8]) -> Result<Vec<u8>, PatchError> {
    let phoff = usize::try_from(u64_at(elf, 0x20)?)
        .map_err(|_| value_error("eboot program-header offset is too large"))?;
    let phentsize = usize::from(u16_at(elf, 0x36)?);
    let phnum = usize::from(u16_at(elf, 0x38)?);
    if phentsize < 56 {
        return Err(value_error("unsupported program-header size"));
    }
    let mut loads = Vec::new();
    for index in 0..phnum {
        let at = index
            .checked_mul(phentsize)
            .and_then(|offset| offset.checked_add(phoff))
            .ok_or_else(|| value_error("eboot program-header table overflows"))?;
        if u32_at(elf, at)? != 1 {
            continue;
        }
        let offset = usize::try_from(u64_at(elf, at + 8)?)
            .map_err(|_| value_error("eboot segment offset is too large"))?;
        let vaddr = u64_at(elf, at + 16)?;
        let filesz = u64_at(elf, at + 32)?;
        // A program header may declare any file size. Refuse one larger than the bytes actually
        // present before the size below can turn it (or a huge vaddr) into an allocation: a
        // 512-byte ELF could otherwise ask for the whole 512 MiB cap.
        let file_end = usize::try_from(filesz)
            .ok()
            .and_then(|filesz| offset.checked_add(filesz))
            .ok_or_else(|| value_error("eboot segment overflows"))?;
        if file_end > elf.len() {
            return Err(value_error("eboot segment is outside the file"));
        }
        loads.push((vaddr, offset, filesz));
    }
    let size = loads
        .iter()
        .map(|(vaddr, _, filesz)| vaddr.saturating_add(*filesz))
        .max()
        .unwrap_or(0);
    if size > MAX_IMAGE {
        return Err(value_error(format!(
            "eboot image is larger than the {MAX_IMAGE}-byte limit"
        )));
    }
    let size = usize::try_from(size).map_err(|_| value_error("eboot image is too large"))?;
    let mut image = Vec::new();
    image
        .try_reserve_exact(size)
        .map_err(|_| value_error("eboot image is too large to allocate"))?;
    image.resize(size, 0);
    for (vaddr, offset, filesz) in loads {
        let end = offset
            .checked_add(filesz as usize)
            .ok_or_else(|| value_error("eboot segment overflows"))?;
        let source = elf
            .get(offset..end)
            .ok_or_else(|| value_error("eboot segment is outside the file"))?;
        let target = image
            .get_mut(vaddr as usize..vaddr as usize + filesz as usize)
            .ok_or_else(|| value_error("eboot segment is outside the image"))?;
        target.copy_from_slice(source);
    }
    Ok(image)
}

/// Both views from one read of the file (what the runtime needs).
pub struct EbootImage {
    pub image: Vec<u8>,
    pub segments: Vec<(u64, u64)>,
}

pub fn parse_eboot_elf(elf: &[u8]) -> Result<EbootImage, PatchError> {
    Ok(EbootImage {
        image: eboot_image(elf)?,
        segments: eboot_segments(elf)?,
    })
}

// ---------------------------------------------------------------------------------------------
// G3PATCH2 writer and patch_status.json.
// ---------------------------------------------------------------------------------------------

/// The G3PATCH2 bytes for these writes (the file [`write_patches`] writes).
pub fn patches_blob(writes: &[(usize, Vec<u8>)]) -> Vec<u8> {
    let mut blob = Vec::new();
    blob.extend_from_slice(b"G3PATCH2");
    blob.extend_from_slice(&EBOOT_BASE.to_le_bytes());
    blob.extend_from_slice(&(writes.len() as u64).to_le_bytes());
    for (offset, data) in writes {
        blob.extend_from_slice(&(*offset as u64).to_le_bytes());
        blob.extend_from_slice(&(data.len() as u64).to_le_bytes());
        blob.extend_from_slice(data);
    }
    blob
}

/// Write `out/patches.bin`; the only path this module ever creates inside `out_dir`.
pub fn write_patches(out_dir: &Path, writes: &[(usize, Vec<u8>)]) -> Result<(), PatchError> {
    std::fs::create_dir_all(out_dir)
        .map_err(|error| PatchError::Io(format!("{}: {error}", out_dir.display())))?;
    let path = out_dir.join("patches.bin");
    std::fs::write(&path, patches_blob(writes))
        .map_err(|error| PatchError::Io(format!("{}: {error}", path.display())))
}

/// The report `patches.py` writes after a start, byte for byte (Python's `json.dumps` spacing).
pub fn patch_status_json(
    sha256: Option<&str>,
    applied: &[String],
    skipped: &[(String, String)],
) -> String {
    let sha = sha256.map_or_else(|| "null".to_string(), json_string);
    let applied: Vec<String> = applied.iter().map(|name| json_string(name)).collect();
    let skipped: Vec<String> = skipped
        .iter()
        .map(|(name, reason)| format!("{}: {}", json_string(name), json_string(reason)))
        .collect();
    format!(
        "{{\"sha256\": {sha}, \"applied\": [{}], \"skipped\": {{{}}}}}",
        applied.join(", "),
        skipped.join(", ")
    )
}

pub fn write_patch_status(
    out_dir: &Path,
    sha256: Option<&str>,
    applied: &[String],
    skipped: &[(String, String)],
) -> Result<(), PatchError> {
    std::fs::create_dir_all(out_dir)
        .map_err(|error| PatchError::Io(format!("{}: {error}", out_dir.display())))?;
    let path = out_dir.join("patch_status.json");
    crate::io::write_text(&path, &patch_status_json(sha256, applied, skipped))
        .map_err(|error| PatchError::Io(format!("{}: {error}", path.display())))
}

// ---------------------------------------------------------------------------------------------
// param.sfo -> title id / APP_VER (prepare.read_sfo is phase 3; this is the small read
// patches.py needs, with the same 1 MiB limit as Python's load_sfo).
// ---------------------------------------------------------------------------------------------

/// The values of the game folder's `sce_sys/param.sfo` (`{}` when it cannot be read).
pub fn game_sfo(game: &Path) -> crate::sfo::Sfo {
    crate::sfo::game_sfo(game)
}

pub fn game_title_id(game: &Path) -> Option<String> {
    game_sfo(game).text("TITLE_ID").map(str::to_string)
}

pub fn game_app_version(game: &Path) -> Option<String> {
    game_sfo(game).text("APP_VER").map(str::to_string)
}

/// The built-in patch file of a known game.
#[derive(Debug, Clone, Copy)]
pub struct Game {
    pub ids: &'static [&'static str],
    pub xml: &'static str,
    pub app_version: &'static str,
    pub title: &'static str,
}

pub const GAMES: &[Game] = &[Game {
    ids: &["CUSA18683", "CUSA18758", "CUSA15006"],
    xml: "MBON.xml",
    app_version: "01.15",
    title: "Mobile Suit Gundam Extreme VS. Maxi Boost ON",
}];

/// (title IDs, built-in XML name, metadata AppVer, title) for a known game, else None.
pub fn game_profile(title_id: Option<&str>, title: Option<&str>) -> Option<&'static Game> {
    let cleaned = title.map(|title| title.replace(['®', '™'], ""));
    GAMES.iter().find(|game| {
        title_id.is_some_and(|id| game.ids.contains(&id))
            || cleaned
                .as_deref()
                .is_some_and(|title| !title.is_empty() && title.contains(game.title))
    })
}

/// The profile of a game folder, by title ID or by the title in its param.sfo.
pub fn game_profile_for(game: &Path) -> Option<&'static Game> {
    let values = game_sfo(game);
    game_profile(values.text("TITLE_ID"), values.text("TITLE"))
}

pub fn builtin_xml(port_dir: &Path, game: &Game) -> PathBuf {
    port_dir.join("patches").join(game.xml)
}

/// The builds the built-in Address values and third-party patch files are written for.
pub const REFERENCE_SHA256S: &[&str] = &[
    "d85c8135d330c3b601bf5dc3f1dd86bd6119fb8a9fce372bed2c9785f9a79299",
    "7c9574f72fbefa2012e13817afab94e4a785a709c2c1344195428276c398c157",
    "b4b05b4b5cbdc2d603621e8d3f075e3fce19f9b2ff907c9496d4887195cc8f14",
];

/// SHA-256 of the game's `eboot.bin`, or None when it cannot be read.
pub fn eboot_sha256(game: &Path) -> Option<String> {
    use std::io::Read;
    let mut file = std::fs::File::open(crate::game_files::file(game, "eboot.bin")).ok()?;
    let mut hasher = Sha256::new();
    let mut buffer = [0u8; 64 * 1024];
    loop {
        let read = file.read(&mut buffer).ok()?;
        if read == 0 {
            break;
        }
        hasher.update(buffer.get(..read)?);
    }
    Some(
        hasher
            .finalize()
            .iter()
            .map(|byte| format!("{byte:02x}"))
            .collect(),
    )
}

// ---------------------------------------------------------------------------------------------
// Third-party (shadPS4/GoldHEN) patch files.
// ---------------------------------------------------------------------------------------------

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ExternalMeta {
    /// `<file name>/<patch name>`: the launcher's selection key (patches.json).
    pub key: String,
    pub file: PathBuf,
    pub name: String,
    pub enabled_by_default: bool,
    pub lines: Vec<Attrs>,
}

fn element_ids(root: &roxmltree::Node<'_, '_>) -> HashSet<String> {
    root.descendants()
        .filter(|node| node.has_tag_name("ID"))
        .filter_map(|node| node.text())
        .map(str::trim)
        .filter(|text| !text.is_empty())
        .map(str::to_string)
        .collect()
}

/// `[(key, file, metadata)]` of eboot patches for this version in `directory/*.xml`.
pub fn external_patches(
    directory: &Path,
    app_versions: &[String],
    exclude: &Path,
    ids: &HashSet<String>,
    builtin: &Path,
    log: &mut Vec<String>,
) -> Vec<ExternalMeta> {
    if !directory.is_dir() {
        return Vec::new();
    }
    let exclude = std::fs::canonicalize(exclude).unwrap_or_else(|_| exclude.to_path_buf());
    let builtin = std::fs::canonicalize(builtin).unwrap_or_else(|_| builtin.to_path_buf());
    let mut files: Vec<PathBuf> = std::fs::read_dir(directory)
        .map(|entries| {
            entries
                .filter_map(Result::ok)
                .map(|entry| entry.path())
                .filter(|path| path.extension().is_some_and(|ext| ext == "xml"))
                .collect()
        })
        .unwrap_or_default();
    files.sort_by(|left, right| left.to_string_lossy().cmp(&right.to_string_lossy()));

    let mut found = Vec::new();
    for path in files {
        let canonical = std::fs::canonicalize(&path).unwrap_or_else(|_| path.clone());
        if canonical == exclude || canonical == builtin {
            continue;
        }
        let file_name = path
            .file_name()
            .map(|name| name.to_string_lossy().into_owned())
            .unwrap_or_default();
        let text = match read_xml(&path) {
            Ok(text) => text,
            Err(error) => {
                log.push(format!("Patches: {file_name}: {error}"));
                continue;
            }
        };
        let document = match parse_document(&text) {
            Ok(document) => document,
            Err(error) => {
                log.push(format!("Patches: {file_name}: {error}"));
                continue;
            }
        };
        let root = document.root_element();
        let file_ids = element_ids(&root);
        if !file_ids.is_empty() && file_ids.is_disjoint(ids) {
            continue;
        }
        for meta in document
            .descendants()
            .filter(|node| node.has_tag_name("Metadata"))
        {
            let version = meta.attribute("AppVer");
            if !version.is_some_and(|version| app_versions.iter().any(|known| known == version))
                || meta.attribute("AppElf").unwrap_or("eboot.bin") != "eboot.bin"
            {
                continue;
            }
            let name = meta.attribute("Name").unwrap_or("").to_string();
            let lines: Vec<Attrs> = meta
                .descendants()
                .filter(|node| node.has_tag_name("Line"))
                .map(|node| Attrs::from_node(&node))
                .collect();
            found.push(ExternalMeta {
                key: format!("{file_name}/{name}"),
                file: path.clone(),
                name,
                enabled_by_default: meta
                    .attribute("isEnabled")
                    .is_some_and(|value| value.eq_ignore_ascii_case("true")),
                lines,
            });
        }
    }
    found
}

/// Selected external patches: patches.json `{"enabled": [...], "disabled": [...]}` overrides each
/// file's isEnabled.
pub fn external_selection(
    found: &[ExternalMeta],
    config: Option<&Path>,
) -> Result<Vec<ExternalMeta>, PatchError> {
    let (enabled, disabled) = match config.filter(|path| path.is_file()) {
        Some(path) => {
            let bytes = std::fs::read(path)
                .map_err(|error| PatchError::Io(format!("{}: {error}", path.display())))?;
            let value: serde_json::Value = serde_json::from_slice(&bytes)
                .map_err(|error| PatchError::Value(format!("{}: {error}", path.display())))?;
            let read = |key: &str| -> HashSet<String> {
                value
                    .get(key)
                    .and_then(serde_json::Value::as_array)
                    .map(|items| {
                        items
                            .iter()
                            .filter_map(serde_json::Value::as_str)
                            .map(str::to_string)
                            .collect()
                    })
                    .unwrap_or_default()
            };
            (read("enabled"), read("disabled"))
        }
        None => (HashSet::new(), HashSet::new()),
    };
    Ok(found
        .iter()
        .filter(|meta| {
            enabled.contains(&meta.key)
                || (!disabled.contains(&meta.key) && meta.enabled_by_default)
        })
        .cloned()
        .collect())
}

/// Writes of the selected external patches; a patch with unsupported lines is skipped whole.
pub fn compile_external(
    selected: &[ExternalMeta],
    segments: &[(u64, u64)],
    log: &mut Vec<String>,
) -> Vec<(usize, Vec<u8>)> {
    let mut writes = Vec::new();
    for meta in selected {
        let mut ours = Vec::new();
        let mut failed = None;
        for line in &meta.lines {
            let result = (|| -> Result<(usize, Vec<u8>), PatchError> {
                let address = line.get("Address").unwrap_or("");
                let offset = parse_int(address, 0)?
                    .checked_sub(EBOOT_BASE as i64)
                    .ok_or_else(|| value_error("address overflow"))?;
                let data = encode_line(line)?;
                if !in_segments(segments, offset, data.len()) {
                    return Err(value_error(format!(
                        "address {address} is outside the eboot"
                    )));
                }
                let offset = usize::try_from(offset)
                    .map_err(|_| value_error(format!("address {address} is outside the eboot")))?;
                Ok((offset, data))
            })();
            match result {
                Ok(write) => ours.push(write),
                Err(error) => {
                    failed = Some(error.message().to_string());
                    break;
                }
            }
        }
        if let Some(reason) = failed {
            log.push(format!("Patches: skipped {}: {reason}", meta.key));
            continue;
        }
        let count = ours.len();
        writes.extend(ours);
        log.push(format!("Patches: external {} ({count} writes)", meta.key));
    }
    writes
}

// ---------------------------------------------------------------------------------------------
// merge_patch_files: the built-in XML plus the enabled mods' Metadata, with ElementTree's
// `ET.indent(tree)` + `tree.write(encoding='utf-8', xml_declaration=True)` byte layout.
// ---------------------------------------------------------------------------------------------

#[derive(Debug, Clone, Default)]
struct Elem {
    tag: String,
    attrs: Vec<(String, String)>,
    text: String,
    children: Vec<Elem>,
    tail: String,
}

fn element_of(node: &roxmltree::Node<'_, '_>) -> Elem {
    let mut elem = Elem {
        tag: node.tag_name().name().to_string(),
        attrs: node
            .attributes()
            .map(|attribute| (attribute.name().to_string(), attribute.value().to_string()))
            .collect(),
        ..Elem::default()
    };
    for child in node.children() {
        match child.node_type() {
            roxmltree::NodeType::Element => elem.children.push(element_of(&child)),
            roxmltree::NodeType::Text => {
                let text = child.text().unwrap_or("");
                match elem.children.last_mut() {
                    Some(last) => last.tail.push_str(text),
                    None => elem.text.push_str(text),
                }
            }
            _ => {}
        }
    }
    elem
}

fn elem_name(elem: &Elem) -> Option<&str> {
    elem.attrs
        .iter()
        .find(|(key, _)| key == "Name")
        .map(|(_, value)| value.as_str())
}

fn collect_metadata(elem: &Elem, out: &mut Vec<Elem>) {
    for child in &elem.children {
        if child.tag == "Metadata" {
            out.push(child.clone());
        }
        collect_metadata(child, out);
    }
}

fn collect_ids(elem: &Elem, out: &mut HashSet<String>) {
    for child in &elem.children {
        if child.tag == "ID" {
            let text = child.text.trim();
            if !text.is_empty() {
                out.insert(text.to_string());
            }
        }
        collect_ids(child, out);
    }
}

fn indent(elem: &mut Elem, space: &str, level: usize) {
    if elem.children.is_empty() {
        return;
    }
    if elem.text.trim().is_empty() {
        elem.text = format!("\n{}", space.repeat(level + 1));
    }
    let count = elem.children.len();
    for (index, child) in elem.children.iter_mut().enumerate() {
        indent(child, space, level + 1);
        if child.tail.trim().is_empty() {
            child.tail = if index + 1 == count {
                format!("\n{}", space.repeat(level))
            } else {
                format!("\n{}", space.repeat(level + 1))
            };
        }
    }
}

fn escape_text(text: &str) -> String {
    text.replace('&', "&amp;")
        .replace('<', "&lt;")
        .replace('>', "&gt;")
}

fn escape_attr(text: &str) -> String {
    text.replace('&', "&amp;")
        .replace('<', "&lt;")
        .replace('>', "&gt;")
        .replace('"', "&quot;")
        .replace('\r', "&#13;")
        .replace('\n', "&#10;")
        .replace('\t', "&#09;")
}

fn serialize(elem: &Elem, out: &mut String) {
    out.push('<');
    out.push_str(&elem.tag);
    for (key, value) in &elem.attrs {
        out.push(' ');
        out.push_str(key);
        out.push_str("=\"");
        out.push_str(&escape_attr(value));
        out.push('"');
    }
    if elem.children.is_empty() && elem.text.is_empty() {
        out.push_str(" />");
        return;
    }
    out.push('>');
    if elem.children.is_empty() {
        out.push_str(&escape_text(&elem.text));
    } else {
        out.push_str(&escape_text(&elem.text));
        for child in &elem.children {
            serialize(child, out);
            out.push_str(&escape_text(&child.tail));
        }
    }
    out.push_str("</");
    out.push_str(&elem.tag);
    out.push('>');
}

/// Writes `out`: the patches of `base` plus those of the mods' patch files (`extras`, in load
/// order). A patch with a name that is already there is replaced; a file for other titles or one
/// that does not parse is left out with a note. Returns `out`.
pub fn merge_patch_files(
    base: &Path,
    extras: &[PathBuf],
    out: &Path,
    log: &mut Vec<String>,
) -> Result<PathBuf, PatchError> {
    let base_text = read_xml(base)?;
    let base_document = parse_document(&base_text)?;
    let mut root = element_of(&base_document.root_element());
    let mut ids = HashSet::new();
    collect_ids(&root, &mut ids);

    for path in extras {
        let file_name = path
            .file_name()
            .map(|name| name.to_string_lossy().into_owned())
            .unwrap_or_default();
        let text = match read_xml(path) {
            Ok(text) => text,
            Err(error) => {
                log.push(format!("Patches: {file_name}: {error}"));
                continue;
            }
        };
        let document = match parse_document(&text) {
            Ok(document) => document,
            Err(error) => {
                log.push(format!("Patches: {file_name}: {error}"));
                continue;
            }
        };
        let extra_root = document.root_element();
        let mut extra_ids = HashSet::new();
        extra_ids.extend(element_ids(&extra_root));
        if !extra_ids.is_empty() && extra_ids.is_disjoint(&ids) {
            continue;
        }
        let mut metadata = Vec::new();
        collect_metadata(&element_of(&extra_root), &mut metadata);
        for meta in metadata {
            let name = meta
                .attrs
                .iter()
                .find(|(key, _)| key == "Name")
                .map(|(_, value)| value.clone());
            root.children
                .retain(|child| child.tag != "Metadata" || elem_name(child) != name.as_deref());
            log.push(format!(
                "Patches: {} from the mod file {}/{file_name}",
                name.clone().unwrap_or_default(),
                path.parent()
                    .and_then(Path::parent)
                    .and_then(Path::file_name)
                    .map(|name| name.to_string_lossy().into_owned())
                    .unwrap_or_default()
            ));
            root.children.push(meta);
        }
    }

    indent(&mut root, "  ", 0);
    let mut output = String::from("<?xml version='1.0' encoding='utf-8'?>\n");
    serialize(&root, &mut output);
    if let Some(parent) = out.parent() {
        std::fs::create_dir_all(parent)
            .map_err(|error| PatchError::Io(format!("{}: {error}", parent.display())))?;
    }
    crate::io::write_text(out, &output)
        .map_err(|error| PatchError::Io(format!("{}: {error}", out.display())))?;
    Ok(out.to_path_buf())
}

// ---------------------------------------------------------------------------------------------
// The patches.py entry point (run.py calls it before every start).
// ---------------------------------------------------------------------------------------------

pub struct RunRequest<'a> {
    pub out_dir: &'a Path,
    pub game_dir: &'a Path,
    pub port_dir: &'a Path,
    pub patches_dir: Option<&'a Path>,
    pub patches_config: Option<&'a Path>,
    pub mod_patches: &'a [PathBuf],
    pub extra: &'a str,
    pub patches_only: bool,
}

#[derive(Debug, Default)]
pub struct RunReport {
    pub log: Vec<String>,
    pub writes: usize,
    pub applied: Vec<String>,
    pub skipped: Vec<(String, String)>,
    pub sha256: Option<String>,
}

/// Compile the selected patches for this game folder into `out_dir/patches.bin` and
/// `out_dir/patch_status.json`. Log lines match `scripts/patches.py`'s stdout for the caller.
pub fn run(request: &RunRequest<'_>) -> Result<RunReport, PatchError> {
    let mut report = RunReport::default();
    let title = game_title_id(request.game_dir);
    let Some(profile) = game_profile_for(request.game_dir) else {
        write_patches(request.out_dir, &[])?;
        report.log.push(format!(
            "Patches: no patch profile for {}: none applied",
            py_opt(title.as_deref())
        ));
        return Ok(report);
    };
    let builtin = builtin_xml(request.port_dir, profile);
    let xml = if request.mod_patches.is_empty() {
        builtin.clone()
    } else {
        merge_patch_files(
            &builtin,
            request.mod_patches,
            &request.out_dir.join("patches-merged.xml"),
            &mut report.log,
        )?
    };
    let sha = eboot_sha256(request.game_dir);
    report.sha256 = sha.clone();
    let actual_version = game_app_version(request.game_dir);
    report.log.push(format!(
        "Patches: {} {}, eboot.bin sha256 {}",
        py_opt(title.as_deref()),
        py_opt(actual_version.as_deref()),
        py_opt(sha.as_deref())
    ));
    let names = selected_patches(
        &xml,
        profile.app_version,
        request.extra,
        request.patches_only,
    )?;
    if let Some(reason) = version_error(actual_version.as_deref(), profile.app_version) {
        write_patches(request.out_dir, &[])?;
        let skipped: Vec<(String, String)> = names
            .iter()
            .map(|name| (name.clone(), reason.clone()))
            .collect();
        write_patch_status(request.out_dir, sha.as_deref(), &[], &skipped)?;
        report.log.push(format!(
            "Patches: {} {actual}: {reason}; none applied",
            py_opt(title.as_deref()),
            actual = py_opt(actual_version.as_deref())
        ));
        return Ok(report);
    }
    let elf_path = request.out_dir.join("eboot.elf");
    let elf = std::fs::read(&elf_path)
        .map_err(|error| PatchError::Io(format!("{}: {error}", elf_path.display())))?;
    let parsed = parse_eboot_elf(&elf)?;
    let mut skipped = Vec::new();
    let mut writes = compile_patches(
        &xml,
        &names,
        None,
        &parsed.segments,
        Some(&parsed.image),
        Some(&mut skipped),
    )?;
    for (name, reason) in &skipped {
        report.log.push(format!(
            "Patches: {name} skipped ({reason} in this eboot.bin)"
        ));
    }
    if let Some(directory) = request.patches_dir {
        if sha
            .as_deref()
            .is_some_and(|sha| REFERENCE_SHA256S.contains(&sha))
        {
            let ids = {
                let text = read_xml(&builtin)?;
                let document = parse_document(&text)?;
                element_ids(&document.root_element())
            };
            let mut versions = vec![profile.app_version.to_string()];
            if let Some(version) = actual_version.as_deref() {
                if !versions.iter().any(|known| known == version) {
                    versions.push(version.to_string());
                }
            }
            let found =
                external_patches(directory, &versions, &xml, &ids, &builtin, &mut report.log);
            let selected = external_selection(&found, request.patches_config)?;
            writes.extend(compile_external(
                &selected,
                &parsed.segments,
                &mut report.log,
            ));
        }
    }
    write_patches(request.out_dir, &writes)?;
    let applied: Vec<String> = names
        .iter()
        .filter(|name| {
            !skipped
                .iter()
                .any(|(skipped_name, _)| skipped_name == *name)
        })
        .cloned()
        .collect();
    write_patch_status(request.out_dir, sha.as_deref(), &applied, &skipped)?;
    report.writes = writes.len();
    report.applied = applied.clone();
    report.skipped = skipped;
    let applied_text = if applied.is_empty() {
        "none".to_string()
    } else {
        py_list(&applied)
    };
    report.log.push(format!(
        "Patches: {}; {} writes from {applied_text}",
        py_opt(title.as_deref()),
        writes.len()
    ));
    Ok(report)
}

#[cfg(test)]
#[allow(clippy::unwrap_used, clippy::expect_used)]
mod tests {
    use super::*;

    const SEGMENTS: [(u64, u64); 1] = [(0, 0x6000000)];

    const SIGNATURES: &str = r#"<?xml version="1.0"?>
<Patch>
  <Metadata Name="Found" AppVer="01.47">
    <PatchList><Line Type="bytes" Address="0x401004" Value="9090" Pattern="11 22 ?? 44 55 66" At="1"/></PatchList>
  </Metadata>
  <Metadata Name="Call" AppVer="01.47">
    <PatchList><Line Type="bytes" Address="0x401010" Value="e8{rel:there:0}" Pattern="aa bb cc dd ee" At="0"/></PatchList>
    <Target Name="there" Address="0x401100" Pattern="e9 ?? ?? ?? ?? 77 88" At="1" Ref="1"/>
  </Metadata>
  <Metadata Name="Missing" AppVer="01.47">
    <PatchList>
      <Line Type="bytes" Address="0x401004" Value="9090" Pattern="11 22 ?? 44 55 66" At="1"/>
      <Line Type="bytes" Address="0x401020" Value="90" Pattern="de ad be ef" At="0"/>
    </PatchList>
  </Metadata>
  <Metadata Name="Base" AppVer="01.47">
    <PatchList><Line Type="bytes" Address="0x401000" Value="9090" Pattern="de ad be ef" At="1"/></PatchList>
    <Target Name="spot" Address="0x401020" Pattern="de ad be ef" At="2"/>
  </Metadata>
  <Metadata Name="Season" AppVer="01.47" Base="Base">
    <PatchList><Line Type="bytes" Address="0x401020" Value="31" Target="spot"/></PatchList>
  </Metadata>
  <Metadata Name="Orphan" AppVer="01.47" Base="Nothing">
    <PatchList><Line Type="bytes" Address="0x401020" Value="31"/></PatchList>
  </Metadata>
  <Metadata Name="Data" AppVer="01.47">
    <PatchList><Line Type="bytes32" Address="0x402000" Target="variable" Value="0x2"/></PatchList>
    <Target Name="variable" Address="0x402000" Pattern="44 89 35 ?? ?? ?? ?? c6" At="3" Ref="1"/>
  </Metadata>
</Patch>"#;

    fn signature_image() -> Vec<u8> {
        let mut image = vec![0u8; 0x400];
        image[0x40..0x46].copy_from_slice(&hex_to_bytes("112233445566"));
        image[0x80..0x85].copy_from_slice(&hex_to_bytes("aabbccddee"));
        let displacement = (0x300i32 - 0x205).to_le_bytes();
        image[0x200..0x207].copy_from_slice(
            &[
                &hex_to_bytes("e9")[..],
                &displacement,
                &hex_to_bytes("7788"),
            ]
            .concat(),
        );
        let displacement = (0x3f0i32 - 0x287).to_le_bytes();
        image[0x280..0x288]
            .copy_from_slice(&[&hex_to_bytes("448935")[..], &displacement, &[0xc6]].concat());
        image
    }

    fn hex_to_bytes(text: &str) -> Vec<u8> {
        from_hex(text).unwrap()
    }

    fn names(values: &[&str]) -> Vec<String> {
        values.iter().map(|value| value.to_string()).collect()
    }

    #[test]
    fn sites_found_anywhere_and_rel32_recomputed() {
        let mut skipped = Vec::new();
        let writes = compile_patches_text(
            SIGNATURES,
            &names(&["Found", "Call", "Missing"]),
            None,
            &SEGMENTS,
            Some(&signature_image()),
            Some(&mut skipped),
        )
        .unwrap();
        let call = (0x300i32 - (0x80 + 5)).to_le_bytes();
        assert_eq!(
            writes,
            vec![
                (0x41, vec![0x90, 0x90]),
                (0x80, [&[0xe8][..], &call].concat()),
            ]
        );
        assert_eq!(
            skipped,
            vec![("Missing".to_string(), "signature not found".to_string())]
        );
    }

    #[test]
    fn a_patch_with_a_base_is_the_base_plus_its_own_lines() {
        let mut image = signature_image();
        image[0x300..0x304].copy_from_slice(&hex_to_bytes("deadbeef"));
        let writes = compile_patches_text(
            SIGNATURES,
            &names(&["Season"]),
            None,
            &SEGMENTS,
            Some(&image),
            None,
        )
        .unwrap();
        assert_eq!(writes, vec![(0x301, vec![0x90, 0x90]), (0x302, vec![b'1'])]);
        assert!(compile_patches_text(
            SIGNATURES,
            &names(&["Orphan"]),
            None,
            &SEGMENTS,
            Some(&image),
            None,
        )
        .is_err());
    }

    #[test]
    fn ambiguous_signature_is_skipped() {
        let mut image = signature_image();
        let copy = image[0x40..0x46].to_vec();
        image[0x100..0x106].copy_from_slice(&copy);
        let mut skipped = Vec::new();
        assert!(compile_patches_text(
            SIGNATURES,
            &names(&["Found"]),
            None,
            &SEGMENTS,
            Some(&image),
            Some(&mut skipped),
        )
        .unwrap()
        .is_empty());
        assert_eq!(
            skipped,
            vec![(
                "Found".to_string(),
                "signature found more than once".to_string()
            )]
        );
    }

    #[test]
    fn without_the_image_the_reference_addresses_are_used() {
        let writes = compile_patches_text(
            SIGNATURES,
            &names(&["Found", "Call"]),
            Some("01.47"),
            &[(0, 0x10000)],
            None,
            None,
        )
        .unwrap();
        assert_eq!(writes[0], (0x1004, vec![0x90, 0x90]));
        assert_eq!(writes[1].0, 0x1010);
    }

    #[test]
    fn data_line_writes_at_its_target() {
        assert_eq!(
            compile_patches_text(
                SIGNATURES,
                &names(&["Data"]),
                None,
                &SEGMENTS,
                Some(&signature_image()),
                Some(&mut Vec::new()),
            )
            .unwrap(),
            vec![(0x3f0, 2u32.to_le_bytes().to_vec())]
        );
        assert_eq!(
            compile_patches_text(
                SIGNATURES,
                &names(&["Data"]),
                Some("01.47"),
                &[(0, 0x10000)],
                None,
                None,
            )
            .unwrap(),
            vec![(0x2000, 2u32.to_le_bytes().to_vec())]
        );
        let mut image = signature_image();
        image[0x280..0x288].fill(0);
        let mut skipped = Vec::new();
        assert!(compile_patches_text(
            SIGNATURES,
            &names(&["Data"]),
            None,
            &SEGMENTS,
            Some(&image),
            Some(&mut skipped),
        )
        .unwrap()
        .is_empty());
        assert_eq!(
            skipped,
            vec![("Data".to_string(), "signature not found".to_string())]
        );
    }

    fn anchored_xml(image: &[u8]) -> String {
        let digest = hex_digest(&image[0x1000..0x1008]);
        format!(
            "<?xml version=\"1.0\"?><Patch><Metadata Name=\"Anchored\" AppVer=\"01.15\">\
             <PatchList><Line Type=\"bytes\" Address=\"0x401004\" Value=\"9090\" At=\"4\" \
             OrigLen=\"8\" OrigHash=\"sha256:{digest}\"/></PatchList></Metadata></Patch>"
        )
    }

    #[test]
    fn an_anchor_hash_finds_the_site() {
        let image: Vec<u8> = (0..0x2000u32)
            .map(|index| ((index * 37 + 11) & 0xff) as u8)
            .collect();
        let writes = compile_patches_text(
            &anchored_xml(&image),
            &names(&["Anchored"]),
            None,
            &[(0, 0x2000)],
            Some(&image),
            None,
        )
        .unwrap();
        assert_eq!(writes, vec![(0x1004, vec![0x90, 0x90])]);
    }

    #[test]
    fn a_hash_mismatch_refuses_the_patch() {
        let image: Vec<u8> = (0..0x2000u32)
            .map(|index| ((index * 37 + 11) & 0xff) as u8)
            .collect();
        let mut changed = image.clone();
        changed[0x1005] ^= 0xff;
        let mut skipped = Vec::new();
        assert!(compile_patches_text(
            &anchored_xml(&image),
            &names(&["Anchored"]),
            None,
            &[(0, 0x2000)],
            Some(&changed),
            Some(&mut skipped),
        )
        .unwrap()
        .is_empty());
        let reason = &skipped[0].1;
        assert!(reason.contains("do not match"), "{reason}");
        assert!(reason.contains("unsupported eboot or version"), "{reason}");
    }

    #[test]
    fn a_wrong_game_version_is_refused_cleanly() {
        let error = compile_patches_text(
            &anchored_xml(&[0; 0x2000]),
            &names(&["Anchored"]),
            Some("01.00"),
            &[(0, 0x2000)],
            None,
            None,
        )
        .unwrap_err();
        assert!(
            error.message().contains("not found for app version 01.00"),
            "{}",
            error.message()
        );
    }

    #[test]
    fn pattern_files_are_refused_by_the_built_in_validator() {
        let text = r#"<Patch><Metadata Name="Old" AppVer="01.15"><PatchList>
<Line Type="bytes" Address="0x401000" Value="90" Pattern="11 22"/></PatchList></Metadata></Patch>"#;
        assert!(matches!(
            game_patch_metas_text(text, "01.15"),
            Err(PatchError::Xml(_))
        ));
        let text = r#"<Patch><Metadata Name="Old" AppVer="01.15"><PatchList>
<Line Type="bytes" Address="0x401000" Value="90"/></PatchList></Metadata></Patch>"#;
        assert!(matches!(
            game_patch_metas_text(text, "01.15"),
            Err(PatchError::Xml(_))
        ));
    }

    #[test]
    fn g3patch2_status_json_is_pythons() {
        assert_eq!(
            patch_status_json(
                Some("abc"),
                &names(&["A", "B"]),
                &[("X".to_string(), "not found".to_string())],
            ),
            "{\"sha256\": \"abc\", \"applied\": [\"A\", \"B\"], \"skipped\": {\"X\": \"not found\"}}"
        );
        assert_eq!(
            patch_status_json(None, &[], &[]),
            "{\"sha256\": null, \"applied\": [], \"skipped\": {}}"
        );
    }

    #[test]
    fn ints_and_floats_match_pythons() {
        assert_eq!(parse_int("0x00401000", 0).unwrap(), 0x401000);
        assert_eq!(parse_int("-1", 0).unwrap(), -1);
        assert_eq!(parse_int("1_000", 0).unwrap(), 1000);
        assert_eq!(parse_int("0b101", 0).unwrap(), 5);
        assert!(parse_int("010", 0).is_err());
        assert_eq!(from_hex("90 90").unwrap(), vec![0x90, 0x90]);
        assert!(from_hex("9").is_err());
        assert_eq!(
            encode_line(&attrs(&[("Type", "utf16"), ("Value", "A")])).unwrap(),
            vec![0x41, 0, 0, 0]
        );
    }

    fn attrs(values: &[(&str, &str)]) -> Attrs {
        Attrs {
            values: values
                .iter()
                .map(|(key, value)| (key.to_string(), value.to_string()))
                .collect(),
        }
    }

    fn repo_root() -> PathBuf {
        if let Some(path) = std::env::var_os("EXMBO_REPO_ROOT") {
            return PathBuf::from(path);
        }
        Path::new(env!("CARGO_MANIFEST_DIR"))
            .ancestors()
            .find(|path| path.join("patches/MBON.xml").is_file())
            .unwrap_or_else(|| Path::new("."))
            .to_path_buf()
    }

    fn tiny_elf_load(vaddr: u64, filesz: u64) -> Vec<u8> {
        let mut elf = vec![0u8; 512];
        elf[..4].copy_from_slice(b"\x7fELF");
        elf[0x20..0x28].copy_from_slice(&0x40u64.to_le_bytes());
        elf[0x36..0x38].copy_from_slice(&56u16.to_le_bytes());
        elf[0x38..0x3a].copy_from_slice(&1u16.to_le_bytes());
        elf[0x40..0x44].copy_from_slice(&1u32.to_le_bytes());
        elf[0x48..0x50].copy_from_slice(&0u64.to_le_bytes());
        elf[0x50..0x58].copy_from_slice(&vaddr.to_le_bytes());
        elf[0x60..0x68].copy_from_slice(&filesz.to_le_bytes());
        elf
    }

    #[test]
    fn a_tiny_elf_cannot_declare_bytes_outside_the_file() {
        // A 512-byte ELF that declares a huge PT_LOAD file size used to reach the 512 MiB cap
        // and abort. The declared file range is now checked before the image is allocated.
        let error = eboot_image(&tiny_elf_load(0, 0x1f00_0000)).unwrap_err();
        assert!(matches!(error, PatchError::Value(_)), "{error}");
        assert!(error.message().contains("outside the file"), "{error}");
        // A segment that fits the file still builds the PT_LOAD image.
        let mut elf = tiny_elf_load(0x100, 0x10);
        elf[..0x10].fill(0x5a);
        let image = eboot_image(&elf).unwrap();
        assert_eq!(image.len(), 0x110);
        assert_eq!(&image[0x100..], &[0x5a; 0x10]);
    }

    /// The user's dump, as `tests/test_patches.py::RealDumpTests` finds it. `EXMBO_EBOOT_ELF`
    /// takes a prepared `eboot.elf`; `EXMBO_DUMP` a directory with `eboot.bin`; otherwise the
    /// project's usual `../extracted/CUSA18758-UPDATE`.
    fn real_eboot_source() -> Option<PathBuf> {
        if let Some(path) = std::env::var_os("EXMBO_EBOOT_ELF") {
            let path = PathBuf::from(path);
            return path.is_file().then_some(path);
        }
        if let Some(path) = std::env::var_os("EXMBO_DUMP") {
            let path = PathBuf::from(path).join("eboot.bin");
            return path.is_file().then_some(path);
        }
        let path = repo_root()
            .parent()?
            .join("extracted/CUSA18758-UPDATE/eboot.bin");
        path.is_file().then_some(path)
    }

    fn u16_at(data: &[u8], at: usize) -> Option<u16> {
        let bytes = data.get(at..at + 2)?;
        Some(u16::from_le_bytes([bytes[0], bytes[1]]))
    }

    fn u64_at(data: &[u8], at: usize) -> Option<u64> {
        let bytes = data.get(at..at + 8)?;
        let mut raw = [0u8; 8];
        raw.copy_from_slice(bytes);
        Some(u64::from_le_bytes(raw))
    }

    /// Test-only SELF unwrap, mirroring `prepare.parse_self` for the plaintext segments.
    /// The real port of `prepare` is phase 3; this keeps the golden test on the actual dump.
    fn parse_self(data: &[u8]) -> Option<Vec<u8>> {
        if data.starts_with(b"\x7fELF") {
            return Some(data.to_vec());
        }
        if data.len() < 32 || !data.starts_with(b"O\x15=\x1d") {
            return None;
        }
        let count = usize::from(u16_at(data, 24)?);
        let base = 32 + count * 32;
        let phoff = usize::try_from(u64_at(data, base + 32)?).ok()?;
        let phnum = usize::from(u16_at(data, base + 56)?);
        let header_end = phoff.checked_add(phnum.checked_mul(56)?)?;
        let mut end = header_end;
        let mut headers = Vec::with_capacity(phnum);
        for index in 0..phnum {
            let at = base + phoff + index * 56;
            let kind = u32::from_le_bytes(data.get(at..at + 4)?.try_into().ok()?);
            let offset = usize::try_from(u64_at(data, at + 8)?).ok()?;
            let vaddr = u64_at(data, at + 16)?;
            let filesz = usize::try_from(u64_at(data, at + 32)?).ok()?;
            let memsz = u64_at(data, at + 40)?;
            end = end.max(offset.checked_add(filesz)?);
            headers.push((kind, offset, vaddr, filesz, memsz));
        }
        if end as u64 > MAX_IMAGE {
            return None;
        }
        let mut elf = vec![0u8; end];
        elf.get_mut(..header_end)?
            .copy_from_slice(data.get(base..base + header_end)?);
        for index in 0..count {
            let at = 32 + index * 32;
            let flags = u64_at(data, at)?;
            let offset = usize::try_from(u64_at(data, at + 8)?).ok()?;
            let size = usize::try_from(u64_at(data, at + 16)?).ok()?;
            let memory = u64_at(data, at + 24)?;
            if flags & 0x800 == 0 {
                continue;
            }
            if flags & 10 != 0 {
                return None;
            }
            let segment = usize::try_from((flags >> 20) & 4095).ok()?;
            let (_, header_offset, _, filesz, _) = *headers.get(segment)?;
            if size != filesz || memory != size as u64 {
                return None;
            }
            let source = data.get(offset..offset + size)?;
            elf.get_mut(header_offset..header_offset + size)?
                .copy_from_slice(source);
        }
        Some(elf)
    }

    #[test]
    fn the_real_dump_reproduces_the_recorded_patch_hashes() {
        let Some(source) = real_eboot_source() else {
            eprintln!("skipping: no CUSA18758 eboot (set EXMBO_EBOOT_ELF or EXMBO_DUMP)");
            return;
        };
        let data = std::fs::read(&source).unwrap();
        let elf = parse_self(&data).expect("the dump's eboot is a plaintext SELF");
        assert_eq!(
            hex_digest(&elf),
            "8ef63e3b5f533bc274b9b174052f1191a1cddfc5122b2c1eb2ff457adb344227"
        );
        let image = eboot_image(&elf).unwrap();
        let segments = eboot_segments(&elf).unwrap();
        let builtin = repo_root().join("patches/MBON.xml");
        let all_names: Vec<String> = game_patch_metas(&builtin, "01.15")
            .unwrap()
            .into_iter()
            .map(|meta| meta.name)
            .collect();
        assert_eq!(all_names.len(), 5);

        // All five patches: 216 writes.
        let mut skipped = Vec::new();
        let writes = compile_patches(
            &builtin,
            &all_names,
            None,
            &segments,
            Some(&image),
            Some(&mut skipped),
        )
        .unwrap();
        assert_eq!(skipped, Vec::new());
        assert_eq!(writes.len(), 216);
        let mut patched = image.clone();
        for (offset, bytes) in &writes {
            patched[*offset..*offset + bytes.len()].copy_from_slice(bytes);
        }
        assert_eq!(
            hex_digest(&patched),
            "e5001cd7cbc8fd2f1253a8526942b956fc007bf72c382a4ea034ade4fe350286"
        );
        assert_eq!(
            hex_digest(&patches_blob(&writes)),
            "7ae2d93a1f819fdde729c640870b333cef223afa0db80ad022ba284b3acba5e8"
        );

        // The default selection is the LAN Battle patch alone: 6 writes.
        let default_names = selected_patches(&builtin, "01.15", "", false).unwrap();
        assert_eq!(
            default_names,
            vec!["LAN Battle in ONLINE BATTLE".to_string()]
        );
        let default_writes = compile_patches(
            &builtin,
            &default_names,
            None,
            &segments,
            Some(&image),
            None,
        )
        .unwrap();
        assert_eq!(default_writes.len(), 6);
        assert_eq!(
            hex_digest(&patches_blob(&default_writes)),
            "b06dcebe9888e312d5442fa55fa1c3ec8d27e85de380bc85bde70cd7cc88d038"
        );
        let mut default_patched = image.clone();
        for (offset, bytes) in &default_writes {
            default_patched[*offset..*offset + bytes.len()].copy_from_slice(bytes);
        }
        assert_eq!(
            hex_digest(&default_patched),
            "3dfcd2344d0d7736c9ce5ed592d4b6ba3f35a96bf9365452f560d82f68739af3"
        );

        // One changed byte inside the first anchor: that patch is skipped whole, the rest apply.
        let mut changed = image.clone();
        changed[0xd60aa] ^= 0xff;
        let mut mismatch_skipped = Vec::new();
        let mismatch_writes = compile_patches(
            &builtin,
            &all_names,
            None,
            &segments,
            Some(&changed),
            Some(&mut mismatch_skipped),
        )
        .unwrap();
        assert_eq!(mismatch_writes.len(), 210);
        assert_eq!(
            mismatch_skipped,
            vec![(
                "LAN Battle in ONLINE BATTLE".to_string(),
                "original bytes at 0x004d60ab do not match the recorded SHA-256 \
                 (unsupported eboot or version)"
                    .to_string()
            )]
        );
        assert_eq!(
            hex_digest(&patches_blob(&mismatch_writes)),
            "b3416090082424560e418df6d1b38355adc048087c7476bb1957190b4fdb7af5"
        );
    }

    // -- external files, merge, param.sfo and the entry point ----------------------------------

    const EXTERNAL: &str = r#"<?xml version="1.0"?>
<Patch>
  <TitleID><ID>CUSA18683</ID></TitleID>
  <Metadata Title="Mobile Suit Gundam Extreme VS. Maxi Boost ON" Name="On" Author="x" PatchVer="1.0" AppVer="01.47" AppElf="eboot.bin" isEnabled="true">
    <PatchList><Line Type="bytes" Address="0x00401000" Value="9090"/></PatchList>
  </Metadata>
  <Metadata Title="Mobile Suit Gundam Extreme VS. Maxi Boost ON" Name="Off" Author="x" PatchVer="1.0" AppVer="01.47" AppElf="eboot.bin">
    <PatchList><Line Type="bytes32" Address="0x00402000" Value="0x12345678"/></PatchList>
  </Metadata>
  <Metadata Title="Mobile Suit Gundam Extreme VS. Maxi Boost ON" Name="Mask" Author="x" PatchVer="1.0" AppVer="01.47" AppElf="eboot.bin" isEnabled="true">
    <PatchList><Line Type="mask" Value="90 ?? 90" Offset="0"/></PatchList>
  </Metadata>
  <Metadata Title="Mobile Suit Gundam Extreme VS. Maxi Boost ON" Name="Old" Author="x" PatchVer="1.0" AppVer="01.00" AppElf="eboot.bin" isEnabled="true">
    <PatchList><Line Type="bytes" Address="0x00403000" Value="90"/></PatchList>
  </Metadata>
</Patch>"#;

    #[test]
    fn external_selection_and_unsupported_lines() {
        let directory = tempfile::tempdir().unwrap();
        let folder = directory.path();
        let builtin = folder.join("builtin.xml");
        std::fs::write(&builtin, "<Patch/>").unwrap();
        std::fs::write(folder.join("extra.xml"), EXTERNAL).unwrap();
        std::fs::write(
            folder.join("other.xml"),
            EXTERNAL.replace("CUSA18683", "CUSA99999"),
        )
        .unwrap();
        std::fs::write(folder.join("broken.xml"), "<Patch>").unwrap();
        let ids: HashSet<String> = ["CUSA18683".to_string()].into_iter().collect();
        let mut log = Vec::new();
        let found = external_patches(
            folder,
            &names(&["01.47"]),
            &builtin,
            &ids,
            &builtin,
            &mut log,
        );
        assert_eq!(
            found
                .iter()
                .map(|meta| meta.key.as_str())
                .collect::<Vec<_>>(),
            vec!["extra.xml/On", "extra.xml/Off", "extra.xml/Mask"]
        );
        assert!(log.iter().any(|line| line.contains("broken.xml")));

        let mut log = Vec::new();
        let selected = external_selection(&found, None).unwrap();
        let writes = compile_external(&selected, &SEGMENTS, &mut log);
        assert_eq!(writes, vec![(0x1000, vec![0x90, 0x90])]);
        assert!(log
            .iter()
            .any(|line| line.contains("skipped extra.xml/Mask")));

        let config = folder.join("patches.json");
        std::fs::write(
            &config,
            "{\"enabled\": [\"extra.xml/Off\"], \"disabled\": [\"extra.xml/On\"]}",
        )
        .unwrap();
        let selected = external_selection(&found, Some(&config)).unwrap();
        let mut log = Vec::new();
        let writes = compile_external(&selected, &SEGMENTS, &mut log);
        assert_eq!(writes, vec![(0x2000, 0x12345678u32.to_le_bytes().to_vec())]);
    }

    #[test]
    fn the_built_in_file_is_not_external() {
        let builtin = repo_root().join("patches/MBON.xml");
        let ids: HashSet<String> = ["CUSA18683", "CUSA18758", "CUSA15006"]
            .map(str::to_string)
            .into_iter()
            .collect();
        let mut log = Vec::new();
        assert!(external_patches(
            builtin.parent().unwrap(),
            &names(&["01.47"]),
            &builtin,
            &ids,
            &builtin,
            &mut log,
        )
        .is_empty());
    }

    const MOD_PATCHES: &str = r#"<?xml version="1.0"?>
<Patch>
  <TitleID><ID>CUSA18683</ID></TitleID>
  <Metadata Name="Resolution Patch - 3440x1440" Note="Requires setting DMEM to 4608 MB or more." AppVer="01.47" AppElf="eboot.bin" isEnabled="false">
    <PatchList><Line Type="bytes" Address="0x00401000" Value="9090"/></PatchList>
  </Metadata>
  <Metadata Name="Resolution Patch - 2560x1080" AppVer="01.47" AppElf="eboot.bin" isEnabled="false">
    <PatchList><Line Type="bytes" Address="0x00401000" Value="9090"/></PatchList>
  </Metadata>
  <Metadata Name="Skip Any Video With X Button" Note="replaced by the mod" AppVer="01.47" AppElf="eboot.bin" isEnabled="true">
    <PatchList><Line Type="bytes" Address="0x00401002" Value="90"/></PatchList>
  </Metadata>
</Patch>"#;

    #[test]
    fn resolution_names_and_default_enabled_of_a_mod() {
        let directory = tempfile::tempdir().unwrap();
        let path = directory.path().join("mod.xml");
        std::fs::write(&path, MOD_PATCHES).unwrap();
        assert_eq!(
            resolution_names(std::slice::from_ref(&path)),
            vec!["2560x1080".to_string(), "3440x1440".to_string()]
        );
        assert!(resolution_names(&[directory.path().join("missing.xml")]).is_empty());
        assert_eq!(
            default_enabled(std::slice::from_ref(&path), "01.47"),
            vec!["Skip Any Video With X Button".to_string()]
        );
        assert!(default_enabled(&[path], "01.00").is_empty());
    }

    #[test]
    fn game_profile_and_requirements() {
        for id in ["CUSA18683", "CUSA18758", "CUSA15006"] {
            let profile = game_profile(Some(id), None).unwrap();
            assert_eq!(profile.xml, "MBON.xml", "{id}");
            assert_eq!(profile.app_version, "01.15", "{id}");
        }
        assert!(game_profile(Some("CUSA99999"), None).is_none());
        let text = std::fs::read_to_string(repo_root().join("patches/MBON.xml")).unwrap();
        assert_eq!(
            patch_requirements_text(&text, &names(&["Resolution Patch - 1440p"]), "01.15").unwrap(),
            (Some(5056 + 4096), None)
        );
        assert_eq!(
            version_error(Some("01.00"), "01.15").unwrap(),
            "game version 01.00, built-in patches are for 01.15"
        );
        assert!(version_error(None, "01.15").is_none());
        assert!(version_error(Some("01.15"), "01.15").is_none());
    }

    #[test]
    fn merged_xml_is_elementtrees_bytes() {
        let directory = tempfile::tempdir().unwrap();
        let folder = directory.path();
        let base = folder.join("base.xml");
        let module = folder.join("mod.xml");
        let out = folder.join("merged.xml");
        std::fs::write(
            &base,
            "<?xml version=\"1.0\"?>\n<!-- base comment -->\n<Patch>\n  <TitleID><ID>CUSA18683</ID></TitleID>\n  <Metadata Name=\"A\" AppVer=\"01.15\" isEnabled=\"true\">\n    <PatchList><Line Type=\"bytes\" Address=\"0x401000\" Value=\"90\"/></PatchList>\n  </Metadata>\n  <Metadata Name=\"B\" AppVer=\"01.15\">\n    <PatchList><Line Type=\"bytes\" Address=\"0x401001\" Value=\"91\"/></PatchList>\n  </Metadata>\n</Patch>\n",
        )
        .unwrap();
        std::fs::write(
            &module,
            "<?xml version=\"1.0\"?>\n<Patch>\n  <TitleID><ID>CUSA18683</ID></TitleID>\n  <Metadata Name=\"B\" AppVer=\"01.15\" isEnabled=\"true\">\n    <PatchList><Line Type=\"bytes\" Address=\"0x401002\" Value=\"92\"/></PatchList>\n  </Metadata>\n  <Metadata Name=\"C\" AppVer=\"01.15\">\n    <PatchList><Line Type=\"bytes\" Address=\"0x401003\" Value=\"93\"/></PatchList>\n  </Metadata>\n</Patch>\n",
        )
        .unwrap();
        let mut log = Vec::new();
        merge_patch_files(&base, std::slice::from_ref(&module), &out, &mut log).unwrap();
        let expected = "<?xml version='1.0' encoding='utf-8'?>\n<Patch>\n  <TitleID>\n    <ID>CUSA18683</ID>\n  </TitleID>\n  <Metadata Name=\"A\" AppVer=\"01.15\" isEnabled=\"true\">\n    <PatchList>\n      <Line Type=\"bytes\" Address=\"0x401000\" Value=\"90\" />\n    </PatchList>\n  </Metadata>\n  <Metadata Name=\"B\" AppVer=\"01.15\" isEnabled=\"true\">\n    <PatchList>\n      <Line Type=\"bytes\" Address=\"0x401002\" Value=\"92\" />\n    </PatchList>\n  </Metadata>\n  <Metadata Name=\"C\" AppVer=\"01.15\">\n    <PatchList>\n      <Line Type=\"bytes\" Address=\"0x401003\" Value=\"93\" />\n    </PatchList>\n  </Metadata>\n</Patch>";
        assert_eq!(
            std::fs::read_to_string(&out).unwrap().replace("\r\n", "\n"),
            expected
        );
    }

    fn elf_with_image(image: &[u8]) -> Vec<u8> {
        const PHOFF: usize = 64;
        const PHENTSIZE: usize = 56;
        let offset = PHOFF + PHENTSIZE;
        let mut elf = vec![0u8; offset];
        elf[..4].copy_from_slice(b"\x7fELF");
        elf[4] = 2;
        elf[5] = 1;
        elf[6] = 1;
        elf[16..18].copy_from_slice(&2u16.to_le_bytes());
        elf[18..20].copy_from_slice(&62u16.to_le_bytes());
        elf[20..24].copy_from_slice(&1u32.to_le_bytes());
        elf[32..40].copy_from_slice(&(PHOFF as u64).to_le_bytes());
        elf[52..54].copy_from_slice(&64u16.to_le_bytes());
        elf[54..56].copy_from_slice(&(PHENTSIZE as u16).to_le_bytes());
        elf[56..58].copy_from_slice(&1u16.to_le_bytes());
        let ph = PHOFF;
        elf[ph..ph + 4].copy_from_slice(&1u32.to_le_bytes());
        elf[ph + 4..ph + 8].copy_from_slice(&5u32.to_le_bytes());
        elf[ph + 8..ph + 16].copy_from_slice(&(offset as u64).to_le_bytes());
        elf[ph + 32..ph + 40].copy_from_slice(&(image.len() as u64).to_le_bytes());
        elf[ph + 40..ph + 48].copy_from_slice(&(image.len() as u64).to_le_bytes());
        elf.extend_from_slice(image);
        elf
    }

    fn sfo_bytes(entries: &[(&str, &str)]) -> Vec<u8> {
        let mut keys = Vec::new();
        let mut values = Vec::new();
        let mut table = Vec::new();
        for (key, value) in entries {
            let key_offset = keys.len();
            keys.extend_from_slice(key.as_bytes());
            keys.push(0);
            let value_offset = values.len();
            values.extend_from_slice(value.as_bytes());
            values.push(0);
            table.extend_from_slice(&(key_offset as u16).to_le_bytes());
            table.extend_from_slice(&0x204u16.to_le_bytes());
            table.extend_from_slice(&((value.len() + 1) as u32).to_le_bytes());
            table.extend_from_slice(&((value.len() + 1) as u32).to_le_bytes());
            table.extend_from_slice(&(value_offset as u32).to_le_bytes());
        }
        let keys_start = 20 + table.len();
        let values_start = keys_start + keys.len();
        let mut out = Vec::new();
        out.extend_from_slice(b"\0PSF");
        out.extend_from_slice(&0x101u32.to_le_bytes());
        out.extend_from_slice(&(keys_start as u32).to_le_bytes());
        out.extend_from_slice(&(values_start as u32).to_le_bytes());
        out.extend_from_slice(&(entries.len() as u32).to_le_bytes());
        out.extend_from_slice(&table);
        out.extend_from_slice(&keys);
        out.extend_from_slice(&values);
        out
    }

    fn anchored_builtin(image: &[u8]) -> String {
        let digest = hex_digest(&image[0x1000..0x1008]);
        format!(
            "<?xml version=\"1.0\"?>\n<Patch>\n  <Metadata Name=\"Anchored\" AppVer=\"01.15\" isEnabled=\"true\">\n    <PatchList>\n      <Line Type=\"bytes\" Address=\"0x401004\" Value=\"9090\" At=\"4\" OrigLen=\"8\" OrigHash=\"sha256:{digest}\" />\n    </PatchList>\n  </Metadata>\n</Patch>\n"
        )
    }

    #[test]
    fn the_entry_point_writes_patches_and_status() {
        let directory = tempfile::tempdir().unwrap();
        let root = directory.path();
        let game = root.join("game");
        std::fs::create_dir_all(game.join("sce_sys")).unwrap();
        std::fs::write(
            game.join("sce_sys/param.sfo"),
            sfo_bytes(&[("TITLE_ID", "CUSA18758"), ("APP_VER", "01.15")]),
        )
        .unwrap();
        std::fs::write(game.join("eboot.bin"), b"dummy eboot").unwrap();
        let image: Vec<u8> = (0..0x2000u32)
            .map(|index| ((index * 37 + 11) & 0xff) as u8)
            .collect();
        let port = root.join("port");
        std::fs::create_dir_all(port.join("patches")).unwrap();
        std::fs::write(port.join("patches/MBON.xml"), anchored_builtin(&image)).unwrap();
        let out = root.join("out");
        std::fs::create_dir_all(&out).unwrap();
        std::fs::write(out.join("eboot.elf"), elf_with_image(&image)).unwrap();

        let report = run(&RunRequest {
            out_dir: &out,
            game_dir: &game,
            port_dir: &port,
            patches_dir: None,
            patches_config: None,
            mod_patches: &[],
            extra: "",
            patches_only: false,
        })
        .unwrap();
        let sha = hex_digest(b"dummy eboot");
        assert_eq!(report.writes, 1);
        assert_eq!(report.applied, vec!["Anchored".to_string()]);
        assert_eq!(
            report.log,
            vec![
                format!("Patches: CUSA18758 01.15, eboot.bin sha256 {sha}"),
                "Patches: CUSA18758; 1 writes from ['Anchored']".to_string(),
            ]
        );
        assert_eq!(
            hex_digest(&std::fs::read(out.join("patches.bin")).unwrap()),
            hex_digest(&patches_blob(&[(0x1004, vec![0x90, 0x90])]))
        );
        assert_eq!(
            std::fs::read_to_string(out.join("patch_status.json")).unwrap(),
            format!("{{\"sha256\": \"{sha}\", \"applied\": [\"Anchored\"], \"skipped\": {{}}}}")
        );
    }

    #[test]
    fn the_real_dump_entry_point_reproduces_the_default_and_all_line_goldens() {
        let Some(source) = real_eboot_source() else {
            eprintln!("skipping: no CUSA18758 eboot (set EXMBO_EBOOT_ELF or EXMBO_DUMP)");
            return;
        };
        let data = std::fs::read(&source).unwrap();
        let Some(elf) = parse_self(&data) else {
            eprintln!("skipping: EXMBO_EBOOT_ELF given without a game folder");
            return;
        };
        // The full run needs the game folder's param.sfo and eboot.bin. The default repository
        // location has them; a caller-supplied eboot.elf has no folder beside it.
        let Some(game) = source
            .parent()
            .filter(|dir| dir.join("sce_sys/param.sfo").is_file())
        else {
            eprintln!("skipping: no game folder beside the eboot (use EXMBO_DUMP)");
            return;
        };
        let directory = tempfile::tempdir().unwrap();
        let out = directory.path().join("out");
        std::fs::create_dir_all(&out).unwrap();
        std::fs::write(out.join("eboot.elf"), &elf).unwrap();
        let port = repo_root();
        let report = run(&RunRequest {
            out_dir: &out,
            game_dir: game,
            port_dir: &port,
            patches_dir: None,
            patches_config: None,
            mod_patches: &[],
            extra: "",
            patches_only: false,
        })
        .unwrap();
        assert_eq!(report.writes, 6);
        assert_eq!(
            report.applied,
            vec!["LAN Battle in ONLINE BATTLE".to_string()]
        );
        assert_eq!(
            hex_digest(&std::fs::read(out.join("patches.bin")).unwrap()),
            "b06dcebe9888e312d5442fa55fa1c3ec8d27e85de380bc85bde70cd7cc88d038"
        );

        // The all-five-selection is not a legal launcher selection (one resolution patch at
        // most); the all-lines golden is covered by compiling the five names directly above.
    }
}
