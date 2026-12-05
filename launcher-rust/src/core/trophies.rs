//! Trophies: the icons and ESFM texts in the game's trophy package, the unlocked flags and the
//! tier of an icon. The texts are decrypted from the user's own package at runtime.

use std::collections::{BTreeMap, BTreeSet};
use std::fs;
use std::io::{self, Read};
use std::path::{Path, PathBuf};

use aes::cipher::{generic_array::GenericArray, BlockDecrypt, BlockEncrypt, KeyInit};
use aes::Aes128;

use super::fs::atomic_write;
use super::i18n::tr;
use super::paths::Paths;

const MAGIC: [u8; 4] = [0xdc, 0xa2, 0x4d, 0x00];
const HEADER_SIZE: usize = 0x60;
const ENTRY_SIZE: usize = 0x30;
const MAX_ENTRIES: u32 = 4096;
const MAX_TRP_BYTES: u64 = 64 * 1024 * 1024;
const MAX_ICON_BYTES: u64 = 8 * 1024 * 1024;
/// Every icon is copied into memory; a crafted package may reuse the same bytes under many ids.
const MAX_ICON_TOTAL: u64 = 64 * 1024 * 1024;
const MAX_ICON_DIMENSION: u32 = 4096;
const MAX_ESFM_BYTES: u64 = 8 * 1024 * 1024;
const MAX_ESFM_TOTAL: u64 = 32 * 1024 * 1024;
const MAX_NPBIND_BYTES: u64 = 1024 * 1024;
const MAX_KEY_FILE_BYTES: u64 = 64 * 1024;
/// A trophy set larger than this is refused rather than partly parsed.
const MAX_TROPHIES: usize = 4096;
const MAX_GROUPS: usize = 256;
/// Cap the XML parser's node allocation: the decrypted text is user data.
const MAX_XML_NODES: u32 = 100_000;
/// roxmltree recurses per open element; the decrypted text is capped before it is parsed.
const MAX_XML_DEPTH: usize = 64;
const KEY_FORMAT: &str = "The trophy key must be 32 hex characters (16 bytes).";
/// Bump when the extraction format changes, so an older (or neutral) cache is replaced.
const CACHE_VERSION: u32 = 3;

/// A parsed 16-byte trophy key. It is never logged, cached or shown; only its fingerprint reaches
/// the cache.
#[derive(Clone, Copy, PartialEq, Eq)]
pub struct TrophyKey([u8; 16]);

impl std::fmt::Debug for TrophyKey {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str("TrophyKey(..)")
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct KeyError;

impl std::fmt::Display for KeyError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str(KEY_FORMAT)
    }
}

impl std::error::Error for KeyError {}

impl TrophyKey {
    /// The key from 32 hexadecimal digits; surrounding whitespace is ignored.
    pub fn parse(text: &str) -> Result<Self, KeyError> {
        let text = text.trim();
        if text.len() != 32 || !text.bytes().all(|byte| byte.is_ascii_hexdigit()) {
            return Err(KeyError);
        }
        let mut bytes = [0u8; 16];
        for (index, pair) in text.as_bytes().chunks_exact(2).enumerate() {
            let pair = std::str::from_utf8(pair).map_err(|_| KeyError)?;
            bytes[index] = u8::from_str_radix(pair, 16).map_err(|_| KeyError)?;
        }
        Ok(Self(bytes))
    }

    fn bytes(&self) -> &[u8; 16] {
        &self.0
    }

    /// SHA-256 of the key, hex: it changes when the key does without revealing it.
    fn fingerprint(&self) -> String {
        use sha2::{Digest, Sha256};
        let digest = Sha256::digest(self.0);
        let mut out = String::with_capacity(64);
        for byte in digest {
            use std::fmt::Write as _;
            let _ = write!(out, "{byte:02x}");
        }
        out
    }
}

/// The key configured for this run: the Advanced field, then an existing shadPS4 config, then the
/// developer's `EXMBO_TROPHY_KEY`.
#[derive(Clone, Copy, PartialEq, Eq)]
pub(crate) enum KeyChoice {
    Missing,
    /// A non-empty value that is not 32 hexadecimal digits.
    Invalid,
    Key(TrophyKey),
}

impl std::fmt::Debug for KeyChoice {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str(match self {
            Self::Missing => "Missing",
            Self::Invalid => "Invalid",
            Self::Key(_) => "Key(..)",
        })
    }
}

/// The hint under the Advanced field: the format error for a bad key, else nothing.
pub fn trophy_key_problem(text: &str) -> Option<&'static str> {
    let text = text.trim();
    (!text.is_empty() && TrophyKey::parse(text).is_err()).then_some(KEY_FORMAT)
}

/// The key the launcher will use, in order: the Advanced field (a malformed non-empty value is
/// reported as `Invalid`), an existing shadPS4 `keys.json`/`config.toml`, then the developer's
/// `EXMBO_TROPHY_KEY`.
pub(crate) fn configured_key(settings_text: &str) -> KeyChoice {
    let text = settings_text.trim();
    if !text.is_empty() {
        return match TrophyKey::parse(text) {
            Ok(key) => KeyChoice::Key(key),
            Err(_) => KeyChoice::Invalid,
        };
    }
    if let Some(key) = shadps4_key() {
        return KeyChoice::Key(key);
    }
    match std::env::var("EXMBO_TROPHY_KEY") {
        Ok(text) if !text.trim().is_empty() => match TrophyKey::parse(&text) {
            Ok(key) => KeyChoice::Key(key),
            Err(_) => KeyChoice::Invalid,
        },
        _ => KeyChoice::Missing,
    }
}

/// The trophy key an installed shadPS4 keeps, if any. Current shadPS4 writes `keys.json`
/// (`TrophyKeySet.ReleaseTrophyKey`); older versions wrote `[Keys] TrophyKey` in `config.toml`.
/// Only the key is read. Both files are bounded and opened without following a link.
fn shadps4_key() -> Option<TrophyKey> {
    for dir in shadps4_dirs() {
        for name in ["keys.json", "config.toml"] {
            let Some(data) = read_key_file(&dir.join(name)) else {
                continue;
            };
            let key = if name == "keys.json" {
                key_from_shadps4_json(&data)
            } else {
                key_from_shadps4_toml(&data)
            };
            if key.is_some() {
                return key;
            }
        }
    }
    None
}

fn shadps4_dirs() -> Vec<PathBuf> {
    let mut dirs = Vec::new();
    #[cfg(windows)]
    if let Some(appdata) = std::env::var_os("APPDATA") {
        if !appdata.is_empty() {
            dirs.push(PathBuf::from(appdata).join("shadPS4"));
        }
    }
    #[cfg(not(windows))]
    {
        if let Some(xdg) = std::env::var_os("XDG_DATA_HOME") {
            if !xdg.is_empty() {
                dirs.push(PathBuf::from(xdg).join("shadPS4"));
            }
        }
        if let Some(home) = std::env::var_os("HOME") {
            if !home.is_empty() {
                dirs.push(PathBuf::from(home).join(".local/share/shadPS4"));
            }
        }
    }
    dirs
}

fn read_key_file(path: &Path) -> Option<Vec<u8>> {
    let file = super::secure_file::open_read_checked(path).ok()?;
    let mut data = Vec::new();
    file.take(MAX_KEY_FILE_BYTES + 1)
        .read_to_end(&mut data)
        .ok()?;
    (data.len() as u64 <= MAX_KEY_FILE_BYTES).then_some(data)
}

fn key_from_shadps4_json(data: &[u8]) -> Option<TrophyKey> {
    let value: serde_json::Value = serde_json::from_slice(data).ok()?;
    let text = value
        .get("TrophyKeySet")?
        .get("ReleaseTrophyKey")?
        .as_str()?;
    TrophyKey::parse(text).ok()
}

fn key_from_shadps4_toml(data: &[u8]) -> Option<TrophyKey> {
    let text = std::str::from_utf8(data).ok()?;
    let mut in_keys = false;
    for line in text.lines() {
        let line = line.split('#').next().unwrap_or_default().trim();
        if line.starts_with('[') {
            in_keys = line.eq_ignore_ascii_case("[Keys]");
            continue;
        }
        if !in_keys {
            continue;
        }
        let Some((name, value)) = line.split_once('=') else {
            continue;
        };
        if !name.trim().eq_ignore_ascii_case("TrophyKey") {
            continue;
        }
        let value = value.trim();
        let value = value
            .strip_prefix('"')
            .and_then(|value| value.strip_suffix('"'))
            .unwrap_or(value);
        return TrophyKey::parse(value).ok();
    }
    None
}

fn be_u32(data: &[u8], at: usize) -> Option<u32> {
    let bytes = data.get(at..at.checked_add(4)?)?;
    Some(u32::from_be_bytes(bytes.try_into().ok()?))
}

fn be_u64(data: &[u8], at: usize) -> Option<u64> {
    let bytes = data.get(at..at.checked_add(8)?)?;
    Some(u64::from_be_bytes(bytes.try_into().ok()?))
}

/// The id of an entry named `TROP<3 digits>.PNG`.
fn icon_id(name: &[u8]) -> Option<u32> {
    let digits = name.strip_prefix(b"TROP")?.strip_suffix(b".PNG")?;
    if digits.len() != 3 || !digits.iter().all(u8::is_ascii_digit) {
        return None;
    }
    Some(digits.iter().fold(0, |n, d| n * 10 + u32::from(d - b'0')))
}

/// The icons of a package without an entry index: a plain name table at 0x60 (`element` bytes per
/// name, 32 or 64), then the payloads back to back with no offsets. The PNGs are found at their
/// signature, in the order of the table's `TROPnnn.PNG` names, each running to the next one.
fn carved_icons(data: &[u8], count: u32, element: usize) -> BTreeMap<u32, Vec<u8>> {
    const PNG: [u8; 8] = [0x89, b'P', b'N', b'G', 0x0d, 0x0a, 0x1a, 0x0a];
    let mut ids = Vec::new();
    for index in 0..count as usize {
        let start = HEADER_SIZE + index * element;
        let Some(entry) = data.get(start..start + element) else {
            break;
        };
        let name = entry.split(|&b| b == 0).next().unwrap_or_default();
        if let Some(id) = icon_id(name) {
            ids.push(id);
        }
    }
    let mut starts = Vec::new();
    let mut at = 0;
    while starts.len() < ids.len() {
        let Some(found) = data
            .get(at..)
            .and_then(|rest| rest.windows(PNG.len()).position(|w| w == PNG))
        else {
            break;
        };
        starts.push(at + found);
        at += found + PNG.len();
    }
    let mut icons = BTreeMap::new();
    let mut total = 0u64;
    for (index, id) in ids.iter().enumerate() {
        let Some(&start) = starts.get(index) else {
            break;
        };
        let end = starts.get(index + 1).copied().unwrap_or(data.len());
        let size = (end - start) as u64;
        if start < end
            && size <= MAX_ICON_BYTES
            && png_within_limits(&data[start..end])
            && !icons.contains_key(id)
            && total.saturating_add(size) <= MAX_ICON_TOTAL
        {
            icons.insert(*id, data[start..end].to_vec());
            total += size;
        }
    }
    icons
}

/// A PNG header with dimensions beyond the icon cap is refused before the decoder sees it.
/// Non-PNG or truncated data is left to the decoder (the UI already handles a failed decode).
fn png_within_limits(png: &[u8]) -> bool {
    const PNG: [u8; 8] = [0x89, b'P', b'N', b'G', 0x0d, 0x0a, 0x1a, 0x0a];
    if !png.starts_with(&PNG) || png.len() < 24 || &png[12..16] != b"IHDR" {
        return true;
    }
    let width = u32::from_be_bytes(png[16..20].try_into().unwrap_or_default());
    let height = u32::from_be_bytes(png[20..24].try_into().unwrap_or_default());
    width > 0 && height > 0 && width <= MAX_ICON_DIMENSION && height <= MAX_ICON_DIMENSION
}

/// The readable contents of one trophy package: icons by id, and the encrypted ESFM texts by
/// entry name (`TROPCONF.ESFM`, `TROP.ESFM`, `TROP_xx.ESFM`).
#[derive(Default)]
struct TrophyPack {
    icons: BTreeMap<u32, Vec<u8>>,
    texts: BTreeMap<String, Vec<u8>>,
}

fn read_pack(path: &Path) -> TrophyPack {
    let mut pack = TrophyPack::default();
    let Ok(file) = fs::File::open(path) else {
        return pack;
    };
    // Cap the read before allocating: a malformed or hostile package must not decide the
    // launcher's memory use. The real MBON package is ~4.2 MiB.
    let mut data = Vec::new();
    if file.take(MAX_TRP_BYTES + 1).read_to_end(&mut data).is_err()
        || data.len() as u64 > MAX_TRP_BYTES
    {
        return pack;
    }
    if data.len() < HEADER_SIZE || data[..4] != MAGIC {
        return pack;
    }
    let (Some(count), Some(element)) = (be_u32(&data, 0x10), be_u32(&data, 0x14)) else {
        return pack;
    };
    if !(1..=MAX_ENTRIES).contains(&count) || !(0x30..=0x100).contains(&element) {
        return pack;
    }
    let element = element as usize;
    let mut icon_bytes = 0u64;
    let mut text_bytes = 0u64;
    for index in 0..count as usize {
        let start = HEADER_SIZE + index * element;
        let Some(entry) = data.get(start..start + ENTRY_SIZE) else {
            break;
        };
        let name = entry[..0x20].split(|&b| b == 0).next().unwrap_or_default();
        let (Some(offset), Some(size)) = (be_u64(entry, 0x20), be_u64(entry, 0x28)) else {
            continue;
        };
        if size == 0 {
            continue;
        }
        let Some(end) = offset.checked_add(size) else {
            continue;
        };
        let Some(payload) = data.get(offset as usize..end as usize) else {
            continue;
        };
        if let Some(id) = icon_id(name) {
            if size <= MAX_ICON_BYTES
                && png_within_limits(payload)
                && !pack.icons.contains_key(&id)
                && icon_bytes.saturating_add(size) <= MAX_ICON_TOTAL
            {
                pack.icons.insert(id, payload.to_vec());
                icon_bytes += size;
            }
        } else if name.ends_with(b".ESFM")
            && size <= MAX_ESFM_BYTES
            && text_bytes.saturating_add(size) <= MAX_ESFM_TOTAL
        {
            let name = String::from_utf8_lossy(name).into_owned();
            text_bytes = text_bytes.saturating_add(size);
            pack.texts.insert(name, payload.to_vec());
        }
    }
    if pack.icons.is_empty() {
        // MBON's pack has no index: the offsets above read as nonsense and nothing is inserted.
        pack.icons = carved_icons(&data, count, element);
    }
    pack
}

/// {trophy id: PNG bytes} from the game's `sce_sys/trophy/trophy00.trp` (empty when missing or odd).
///
/// The header is big endian: magic DC A2 4D 00, file count at 0x10, entry size at 0x14; the
/// entries start at 0x60 (32-byte name, offset, size). The icons are TROP000.PNG, TROP001.PNG...
/// The texts (TROP*.ESFM) are encrypted; [`read_pack`] keeps them for the runtime key.
pub fn read_trp_icons(path: &Path) -> BTreeMap<u32, Vec<u8>> {
    read_pack(path).icons
}

/// A usable NP communication ID: `NPWR` + five digits + `_` + two digits (`NPWR17572_00`).
fn valid_np_comm_id(id: &str) -> bool {
    let bytes = id.as_bytes();
    bytes.len() == 12
        && &bytes[..4] == b"NPWR"
        && bytes[4..9].iter().all(u8::is_ascii_digit)
        && bytes[9] == b'_'
        && bytes[10..12].iter().all(u8::is_ascii_digit)
}

/// The NP communication ID beside a trophy package, from `<game>/sce_sys/npbind.dat` (a 0x80-byte
/// header followed by big-endian tagged records; tag 0x10 holds it).
fn np_comm_id(package: &Path) -> Option<String> {
    let path = package.parent()?.parent()?.join("npbind.dat");
    let file = fs::File::open(path).ok()?;
    let mut data = Vec::new();
    file.take(MAX_NPBIND_BYTES + 1)
        .read_to_end(&mut data)
        .ok()?;
    if data.len() as u64 > MAX_NPBIND_BYTES {
        return None;
    }
    let mut at = 0x80usize;
    while at.checked_add(4)? <= data.len() {
        let tag = u16::from_be_bytes([data[at], data[at + 1]]);
        let size = usize::from(u16::from_be_bytes([data[at + 2], data[at + 3]]));
        at += 4;
        let end = at.checked_add(size)?;
        if end > data.len() {
            break;
        }
        if tag == 0x10 {
            let text = std::str::from_utf8(&data[at..end]).ok()?;
            let text = text.trim_end_matches('\0');
            if valid_np_comm_id(text) {
                return Some(text.to_string());
            }
        }
        at = end;
    }
    None
}

/// The ESFM key: AES-CBC-encrypt the zero-padded NP communication ID with the user's trophy key
/// and a zero IV.
fn esfm_key(np_comm_id: &str, key: &TrophyKey) -> Option<[u8; 16]> {
    if np_comm_id.len() > 16 {
        return None;
    }
    let mut block = [0u8; 16];
    block[..np_comm_id.len()].copy_from_slice(np_comm_id.as_bytes());
    let cipher = Aes128::new(GenericArray::from_slice(key.bytes()));
    cipher.encrypt_block(GenericArray::from_mut_slice(&mut block));
    Some(block)
}

/// Decrypt one ESFM entry: the first 16 bytes are the IV, the rest AES-128-CBC ciphertext.
fn esfm_decrypt(data: &[u8], np_comm_id: &str, key: &TrophyKey) -> Option<Vec<u8>> {
    if data.len() < 32 || !data.len().is_multiple_of(16) {
        return None;
    }
    let key = esfm_key(np_comm_id, key)?;
    let cipher = Aes128::new(GenericArray::from_slice(&key));
    let mut previous = [0u8; 16];
    previous.copy_from_slice(&data[..16]);
    let mut out = Vec::with_capacity(data.len() - 16);
    for chunk in data[16..].chunks_exact(16) {
        let mut block = [0u8; 16];
        block.copy_from_slice(chunk);
        let encrypted = block;
        cipher.decrypt_block(GenericArray::from_mut_slice(&mut block));
        for (byte, previous) in block.iter_mut().zip(previous.iter()) {
            *byte ^= previous;
        }
        out.extend_from_slice(&block);
        previous = encrypted;
    }
    Some(out)
}

/// The ESFM entry to use for `lang`, falling back to the package's default English text.
fn text_for_lang<'a>(pack: &'a TrophyPack, lang: &str) -> Option<&'a [u8]> {
    let names: &[&str] = match lang {
        "ja" => &["TROP_00.ESFM", "TROP.ESFM"],
        "ko" => &["TROP_09.ESFM", "TROP.ESFM"],
        "zh" => &["TROP_10.ESFM", "TROP_11.ESFM", "TROP.ESFM"],
        _ => &["TROP.ESFM", "TROP_01.ESFM"],
    };
    names
        .iter()
        .find_map(|name| pack.texts.get(*name).map(Vec::as_slice))
}

fn child_text(node: roxmltree::Node<'_, '_>, tag: &str) -> Option<String> {
    node.children()
        .find(|child| child.has_tag_name(tag))
        .and_then(|child| child.text())
        .map(str::trim)
        .filter(|text| !text.is_empty())
        .map(str::to_string)
}

/// The end of the tag starting at `from`, skipping `>` inside quoted attribute values.
fn tag_end(data: &[u8], from: usize) -> Option<usize> {
    let mut quote = None;
    for (offset, &byte) in data.get(from..)?.iter().enumerate() {
        match quote {
            Some(open) => {
                if byte == open {
                    quote = None;
                }
            }
            None => match byte {
                b'"' | b'\'' => quote = Some(byte),
                b'>' => return Some(from + offset),
                _ => {}
            },
        }
    }
    None
}

fn find_bytes(data: &[u8], from: usize, needle: &[u8]) -> Option<usize> {
    data.get(from..)?
        .windows(needle.len())
        .position(|window| window == needle)
        .map(|at| from + at)
}

/// Rejects XML whose element nesting is above `limit` before roxmltree recurses over it.
/// Comments, CDATA and processing instructions are skipped; a DOCTYPE is refused outright.
fn xml_within_depth(xml: &[u8], limit: usize) -> bool {
    let mut at = 0usize;
    let mut depth = 0usize;
    while at < xml.len() {
        if xml[at] != b'<' {
            at += 1;
            continue;
        }
        let rest = &xml[at..];
        if rest.starts_with(b"<!--") {
            let Some(end) = find_bytes(xml, at + 4, b"-->") else {
                return false;
            };
            at = end + 3;
            continue;
        }
        if rest.starts_with(b"<![CDATA[") {
            let Some(end) = find_bytes(xml, at + 9, b"]]>") else {
                return false;
            };
            at = end + 3;
            continue;
        }
        if rest.starts_with(b"<?") {
            let Some(end) = find_bytes(xml, at + 2, b"?>") else {
                return false;
            };
            at = end + 2;
            continue;
        }
        if rest.starts_with(b"<!") {
            if rest.starts_with(b"<!DOCTYPE") {
                return false;
            }
            let Some(end) = tag_end(xml, at + 2) else {
                return false;
            };
            at = end + 1;
            continue;
        }
        let closing = xml.get(at + 1) == Some(&b'/');
        let name_at = at + if closing { 2 } else { 1 };
        let Some(end) = tag_end(xml, name_at) else {
            return false;
        };
        if closing {
            if depth == 0 {
                return false;
            }
            depth -= 1;
        } else {
            depth += 1;
            if depth > limit {
                return false;
            }
            let self_closing = xml[..end]
                .iter()
                .rev()
                .find(|byte| !byte.is_ascii_whitespace())
                == Some(&b'/');
            if self_closing {
                depth -= 1;
            }
        }
        at = end + 1;
    }
    depth == 0
}

/// The trophy set in a decrypted `TROP.ESFM`/`TROP_xx.ESFM` XML (`<trophy id ttype><name>`).
///
/// The text is user data: DTDs and external entities are refused, the node count is capped, and a
/// set with too many groups or trophies is rejected rather than partly trusted.
fn parse_esfm(xml: &[u8], lang: &str) -> Option<TrophyList> {
    if !xml_within_depth(xml, MAX_XML_DEPTH) {
        return None;
    }
    let text = std::str::from_utf8(xml).ok()?;
    let options = roxmltree::ParsingOptions {
        allow_dtd: false,
        nodes_limit: MAX_XML_NODES,
        entity_resolver: None,
    };
    let document = roxmltree::Document::parse_with_options(text, options).ok()?;
    let root = document.root_element();
    if !root.has_tag_name("trophyconf") {
        return None;
    }
    let mut groups = Vec::new();
    for group in root.children().filter(|node| node.has_tag_name("group")) {
        if groups.len() == MAX_GROUPS {
            return None;
        }
        let id = group
            .attribute("id")
            .and_then(|id| id.parse::<u32>().ok())
            .unwrap_or(0);
        if let Some(name) = child_text(group, "name") {
            groups.push(TrophyGroup { id, name });
        }
    }
    if groups.is_empty() {
        if let Some(name) = child_text(root, "title-name") {
            groups.push(TrophyGroup { id: 0, name });
        }
    }
    let mut trophies = Vec::new();
    for node in root.children().filter(|node| node.has_tag_name("trophy")) {
        if trophies.len() == MAX_TROPHIES {
            return None;
        }
        let Some(id) = node.attribute("id").and_then(|id| id.parse::<u32>().ok()) else {
            continue;
        };
        let tier = match node.attribute("ttype") {
            Some("P") => "platinum",
            Some("G") => "gold",
            Some("S") => "silver",
            Some("B") => "bronze",
            _ => "",
        }
        .to_string();
        let group = node
            .attribute("group")
            .and_then(|group| group.parse::<u32>().ok())
            .unwrap_or(0);
        trophies.push(TrophyInfo {
            id,
            tier,
            group,
            name: child_text(node, "name").unwrap_or_else(|| format!("Trophy {id}")),
            description: child_text(node, "detail").unwrap_or_default(),
        });
    }
    if trophies.is_empty() {
        return None;
    }
    Some(TrophyList {
        version: 0,
        lang: lang.to_string(),
        groups,
        trophies,
        ..TrophyList::default()
    })
}

/// The file the port records unlocks in, inside the saves folder (`src/runtime_services.c`).
pub const UNLOCKS_FILE: &str = "trophies.txt";

/// The trophy ids the port recorded: `user/trophies.txt` holds one unlock per line, in unlock
/// order: the id, then (since 0.2.1) the unlock time in Unix seconds.
pub fn read_unlocked_trophies(path: &Path) -> BTreeSet<u32> {
    let Ok(data) = fs::read_to_string(path) else {
        return BTreeSet::new();
    };
    data.lines()
        .filter_map(|line| line.split_whitespace().next()?.parse::<u32>().ok())
        .filter(|&id| id < 128)
        .collect()
}

/// A trophy of the extracted list: its name and description as the game's trophy package provides
/// them, or the neutral "Trophy <id>" fallback when the package's texts are encrypted.
#[derive(Debug, Clone, serde::Deserialize, serde::Serialize)]
pub struct TrophyInfo {
    pub id: u32,
    pub tier: String,
    pub group: u32,
    pub name: String,
    pub description: String,
}

/// A trophy group (the base game, an add-on): its name and the ids it holds.
#[derive(Debug, Clone, serde::Deserialize, serde::Serialize)]
pub struct TrophyGroup {
    pub id: u32,
    pub name: String,
}

/// How the configured key worked for the list this session.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub enum TrophyKeyState {
    /// No key is configured; names are the neutral fallback.
    #[default]
    NotSet,
    /// A key is configured but it did not decrypt this game's texts.
    Wrong,
    /// The key produced the names.
    Ok,
}

#[derive(Debug, Default, serde::Deserialize, serde::Serialize)]
pub(crate) struct TrophyList {
    /// Extraction format; an older cache (or one without the field) is re-read.
    #[serde(default)]
    version: u32,
    /// The language the names were extracted in.
    #[serde(default)]
    lang: String,
    /// SHA-256 of the key that produced the names; empty for the neutral fallback. A different
    /// key re-extracts, and the key itself is never written.
    #[serde(default)]
    key: String,
    /// Whether `name` and `description` came from the package's ESFM texts.
    #[serde(default)]
    named: bool,
    #[serde(default)]
    groups: Vec<TrophyGroup>,
    #[serde(default)]
    trophies: Vec<TrophyInfo>,
    /// Not in the cache: how the key worked for this run.
    #[serde(skip)]
    state: TrophyKeyState,
}

/// The list loaded for this launcher session (a launcher shows one title).
static TROPHY_LIST: std::sync::OnceLock<TrophyList> = std::sync::OnceLock::new();

/// The title-id shape the game uses: four uppercase letters and five digits (`CUSA18683`).
fn valid_title_id(title: &str) -> bool {
    let bytes = title.as_bytes();
    bytes.len() == 9
        && bytes[..4].iter().all(u8::is_ascii_uppercase)
        && bytes[4..].iter().all(u8::is_ascii_digit)
}

/// Where the first-run extraction is cached, in the user data dir: `trophies/<title>.json`.
/// `None` for a title that is not a canonical id, so dump metadata can never choose a path.
pub fn cache_path(paths: &Paths, title: &str) -> Option<PathBuf> {
    valid_title_id(title).then(|| {
        paths
            .data_dir
            .join("trophies")
            .join(format!("{title}.json"))
    })
}

/// The trophy list of `title`: the cached first-run extraction, or a fresh one from the user's
/// trophy packages. The cache is only written when the extraction found trophies, so a missing or
/// not-yet-chosen game folder is retried later.
pub(crate) fn list_for(
    paths: &Paths,
    packages: &[PathBuf],
    title: &str,
    lang: &str,
    settings_key: &str,
) -> TrophyList {
    list_for_with(paths, packages, title, lang, configured_key(settings_key))
}

/// `list_for` with a key already chosen; tests use this to keep the shadPS4/env sources out.
fn list_for_with(
    paths: &Paths,
    packages: &[PathBuf],
    title: &str,
    lang: &str,
    choice: KeyChoice,
) -> TrophyList {
    // Refuse a non-canonical title before any cache file I/O: an absolute path or `..` in the
    // dump's TITLE_ID must never choose where the launcher reads or writes.
    let Some(cache) = cache_path(paths, title) else {
        return TrophyList::default();
    };
    let lang = if lang.is_empty() { "en" } else { lang };
    let fingerprint = match choice {
        KeyChoice::Key(key) => key.fingerprint(),
        _ => String::new(),
    };
    // A malformed settings value never reads or writes a cache: changing it must try again.
    if !matches!(choice, KeyChoice::Invalid) {
        if let Ok(text) = fs::read_to_string(&cache) {
            if let Ok(mut list) = serde_json::from_str::<TrophyList>(&text) {
                if list.version >= CACHE_VERSION && list.lang == lang && list.key == fingerprint {
                    list.state = match choice {
                        KeyChoice::Missing if list.named => TrophyKeyState::Ok,
                        KeyChoice::Missing => TrophyKeyState::NotSet,
                        KeyChoice::Key(_) if list.named => TrophyKeyState::Ok,
                        _ => TrophyKeyState::Wrong,
                    };
                    return list;
                }
            }
        }
    }
    let mut list = list_from_packages(packages, lang, choice);
    list.version = CACHE_VERSION;
    list.lang = lang.to_string();
    list.key = fingerprint;
    if !list.trophies.is_empty() && !matches!(choice, KeyChoice::Invalid) {
        if let Some(parent) = cache.parent() {
            let _ = fs::create_dir_all(parent);
        }
        if let Ok(text) = serde_json::to_string_pretty(&list) {
            let _ = atomic_write(&cache, text.as_bytes());
        }
    }
    list
}

/// Trophy ids, tiers, names and descriptions from the user's own trophy package.
///
/// The package's `TROP*.ESFM` texts are decrypted with the user's trophy key and the NP
/// communication ID from `sce_sys/npbind.dat`; without a key, or when the key does not decrypt
/// them, the names are the neutral `Trophy <id>` fallback and the icons still come from
/// `TROPHY.TRP`.
pub(crate) fn list_from_packages(
    packages: &[PathBuf],
    lang: &str,
    choice: KeyChoice,
) -> TrophyList {
    let fingerprint = match choice {
        KeyChoice::Key(key) => key.fingerprint(),
        _ => String::new(),
    };
    for path in packages {
        let pack = read_pack(path);
        if pack.icons.is_empty() {
            continue;
        }
        let named = match choice {
            KeyChoice::Key(key) => np_comm_id(path)
                .and_then(|np_comm_id| {
                    text_for_lang(&pack, lang).and_then(|xml| esfm_decrypt(xml, &np_comm_id, &key))
                })
                .and_then(|xml| parse_esfm(&xml, lang)),
            KeyChoice::Missing | KeyChoice::Invalid => None,
        };
        if let Some(mut list) = named {
            let present: BTreeSet<u32> = list.trophies.iter().map(|trophy| trophy.id).collect();
            for (id, png) in &pack.icons {
                if present.contains(id) {
                    continue;
                }
                list.trophies.push(TrophyInfo {
                    id: *id,
                    tier: trophy_tier(png)
                        .map(tier_name)
                        .unwrap_or_default()
                        .to_string(),
                    group: 0,
                    name: format!("Trophy {id}"),
                    description: String::new(),
                });
            }
            list.trophies.sort_by_key(|trophy| trophy.id);
            for trophy in &mut list.trophies {
                if trophy.tier.is_empty() {
                    if let Some(png) = pack.icons.get(&trophy.id) {
                        trophy.tier = trophy_tier(png)
                            .map(tier_name)
                            .unwrap_or_default()
                            .to_string();
                    }
                }
            }
            list.key = fingerprint;
            list.named = true;
            list.state = TrophyKeyState::Ok;
            return list;
        }
        let mut trophies: Vec<TrophyInfo> = pack
            .icons
            .into_iter()
            .map(|(id, png)| TrophyInfo {
                id,
                tier: if png_within_limits(&png) {
                    trophy_tier(&png)
                } else {
                    None
                }
                .map(tier_name)
                .unwrap_or_default()
                .to_string(),
                group: 0,
                name: format!("Trophy {id}"),
                description: String::new(),
            })
            .collect();
        trophies.sort_by_key(|trophy| trophy.id);
        return TrophyList {
            version: 0,
            lang: lang.to_string(),
            key: fingerprint,
            named: false,
            groups: Vec::new(),
            trophies,
            state: match choice {
                KeyChoice::Missing => TrophyKeyState::NotSet,
                _ => TrophyKeyState::Wrong,
            },
        };
    }
    TrophyList::default()
}

/// Fills `<data-dir>/trophies/<title>.json` for the configured game before the runtime asks for
/// it, so the in-game notices have names even when the Trophies page has not been opened.
pub fn warm(
    paths: &Paths,
    installation: &super::installation::Installation,
    lang: &str,
    settings_key: &str,
) {
    if let Some(title) = installation.title_id() {
        let _ = list_for(
            paths,
            &installation.trophy_packages(),
            title,
            lang,
            settings_key,
        );
    }
}

/// Uses `list` for the rest of this launcher session (the first title wins).
pub(crate) fn set_list(list: TrophyList) {
    let _ = TROPHY_LIST.set(list);
}

fn trophy_list() -> &'static TrophyList {
    TROPHY_LIST.get_or_init(TrophyList::default)
}

/// How the configured key worked for the list this session.
pub fn trophy_key_state() -> TrophyKeyState {
    trophy_list().state
}

fn tier_name(tier: Tier) -> &'static str {
    match tier {
        Tier::Platinum => "platinum",
        Tier::Gold => "gold",
        Tier::Silver => "silver",
        Tier::Bronze => "bronze",
    }
}

/// The name, description, tier and group of trophy `id`, when the extracted list has it.
pub fn trophy_info(id: u32) -> Option<TrophyInfo> {
    trophy_list()
        .trophies
        .iter()
        .find(|trophy| trophy.id == id)
        .cloned()
}

/// The group a trophy belongs to (its name, for the list's headings).
pub fn trophy_group(id: u32) -> Option<TrophyGroup> {
    trophy_list()
        .groups
        .iter()
        .find(|group| group.id == id)
        .cloned()
}

/// The tier the extracted list gives trophy `id`.
pub fn listed_tier(id: u32) -> Option<Tier> {
    match trophy_info(id)?.tier.as_str() {
        "platinum" => Some(Tier::Platinum),
        "gold" => Some(Tier::Gold),
        "silver" => Some(Tier::Silver),
        "bronze" => Some(Tier::Bronze),
        _ => None,
    }
}

/// The grade of a trophy, told by the colour of its icon.
#[derive(Debug, Clone, Copy, PartialEq, Eq, PartialOrd, Ord)]
pub enum Tier {
    Platinum,
    Gold,
    Silver,
    Bronze,
}

/// The tier by the colour of the icon; `None` when the image cannot be decoded or is all dark.
///
/// The icon is cut down to 24 x 24 with a Catmull-Rom filter, the same cubic family as the
/// bicubic filter of the Python launcher, so the average colour can differ by a rounding step.
pub fn trophy_tier(png: &[u8]) -> Option<Tier> {
    let rgb = image::load_from_memory(png).ok()?.to_rgb8();
    let small = image::imageops::resize(&rgb, 24, 24, image::imageops::FilterType::CatmullRom);
    let (mut r, mut g, mut b, mut n) = (0.0f64, 0.0f64, 0.0f64, 0u32);
    for pixel in small.pixels().filter(|p| p.0.iter().any(|&c| c > 60)) {
        r += f64::from(pixel.0[0]);
        g += f64::from(pixel.0[1]);
        b += f64::from(pixel.0[2]);
        n += 1;
    }
    if n == 0 {
        return None;
    }
    let n = f64::from(n);
    let (r, g, b) = (r / n, g / n, b / n);
    let top = r.max(g).max(b);
    let spread = (top - r.min(g).min(b)) / top;
    Some(if b >= r {
        Tier::Platinum
    } else if spread < 0.4 {
        Tier::Silver
    } else if spread < 0.72 {
        Tier::Bronze
    } else {
        Tier::Gold
    })
}

/// Locks every trophy again: the file is moved to `<name>.bak`; `fs::rename` replaces an older copy
/// in one step on every platform.
/// Returns how many trophies were unlocked (0: nothing is changed). The game must be closed:
/// it keeps the trophies in memory while it runs.
pub fn reset_trophies(path: &Path) -> io::Result<usize> {
    let unlocked = read_unlocked_trophies(path).len();
    if unlocked > 0 {
        let mut name = path.file_name().unwrap_or_default().to_os_string();
        name.push(".bak");
        let backup = path.with_file_name(name);
        fs::rename(path, &backup)?;
    }
    Ok(unlocked)
}

/// The name of a tier in `lang`.
pub fn tier_label(tier: Tier, lang: &str) -> String {
    let en = match tier {
        Tier::Platinum => "Platinum",
        Tier::Gold => "Gold",
        Tier::Silver => "Silver",
        Tier::Bronze => "Bronze",
    };
    tr(lang, en)
}

/// The colour a tier is drawn in.
pub fn tier_color(tier: Tier) -> &'static str {
    match tier {
        Tier::Platinum => "#8fd3e8",
        Tier::Gold => "#e0b43a",
        Tier::Silver => "#c4c4c8",
        Tier::Bronze => "#cd7f32",
    }
}

#[cfg(test)]
#[allow(clippy::unwrap_used, clippy::expect_used)]
mod tests {
    use super::*;
    use std::io::Cursor;
    use std::path::PathBuf;

    fn trp_with(entries: &[(&str, &[u8])], magic: [u8; 4], element: usize) -> Vec<u8> {
        let header_size = 0x60;
        let offset = header_size + element * entries.len();
        let mut table = Vec::new();
        let mut body = Vec::new();
        for (name, data) in entries {
            let mut entry = vec![0u8; element.max(0x30)];
            entry[..name.len()].copy_from_slice(name.as_bytes());
            entry[0x20..0x28].copy_from_slice(&((offset + body.len()) as u64).to_be_bytes());
            entry[0x28..0x30].copy_from_slice(&(data.len() as u64).to_be_bytes());
            entry.truncate(element);
            table.extend(entry);
            body.extend_from_slice(data);
        }
        let mut out = magic.to_vec();
        out.extend(3u32.to_be_bytes());
        out.extend(((header_size + table.len() + body.len()) as u64).to_be_bytes());
        out.extend((entries.len() as u32).to_be_bytes());
        out.extend((element as u32).to_be_bytes());
        out.resize(header_size, 0);
        out.extend(table);
        out.extend(body);
        out
    }

    fn trp(entries: &[(&str, &[u8])]) -> Vec<u8> {
        trp_with(entries, [0xdc, 0xa2, 0x4d, 0x00], 0x40)
    }

    fn write(dir: &tempfile::TempDir, name: &str, data: &[u8]) -> PathBuf {
        let path = dir.path().join(name);
        fs::write(&path, data).unwrap();
        path
    }

    fn solid_png(rgb: [u8; 3]) -> Vec<u8> {
        let img = image::RgbImage::from_pixel(32, 32, image::Rgb(rgb));
        let mut out = Cursor::new(Vec::new());
        img.write_to(&mut out, image::ImageFormat::Png).unwrap();
        out.into_inner()
    }

    fn npbind(id: &str) -> Vec<u8> {
        let mut data = vec![0u8; 0x80];
        data.extend_from_slice(&0x0010u16.to_be_bytes());
        data.extend_from_slice(&(id.len() as u16).to_be_bytes());
        data.extend_from_slice(id.as_bytes());
        data
    }

    // Synthetic keys for the tests. They are not the real trophy key and decrypt nothing real.
    const TEST_KEY_HEX: &str = "00112233445566778899aabbccddeeff";
    const OTHER_KEY_HEX: &str = "ffeeddccbbaa99887766554433221100";

    fn test_key() -> TrophyKey {
        TrophyKey::parse(TEST_KEY_HEX).unwrap()
    }

    fn other_key() -> TrophyKey {
        TrophyKey::parse(OTHER_KEY_HEX).unwrap()
    }

    /// Encrypt a synthetic ESFM: the derived key, a fixed IV, and CBC ciphertext.
    fn esfm(xml: &str, np: &str, key: &TrophyKey) -> Vec<u8> {
        let mut id = [0u8; 16];
        id[..np.len()].copy_from_slice(np.as_bytes());
        let key_cipher = Aes128::new(GenericArray::from_slice(key.bytes()));
        key_cipher.encrypt_block(GenericArray::from_mut_slice(&mut id));
        let cipher = Aes128::new(GenericArray::from_slice(&id));
        let iv = [0x42u8; 16];
        let mut plain = xml.as_bytes().to_vec();
        while !plain.len().is_multiple_of(16) {
            plain.push(b'\n');
        }
        let mut previous = iv;
        let mut out = iv.to_vec();
        for chunk in plain.chunks_exact(16) {
            let mut block = [0u8; 16];
            block.copy_from_slice(chunk);
            for (byte, previous) in block.iter_mut().zip(previous.iter()) {
                *byte ^= previous;
            }
            cipher.encrypt_block(GenericArray::from_mut_slice(&mut block));
            out.extend_from_slice(&block);
            previous = block;
        }
        out
    }

    /// A package under `game/sce_sys/trophy` with `npbind.dat` and the given encrypted texts.
    fn package(
        dir: &tempfile::TempDir,
        np: &str,
        texts: &[(&str, Vec<u8>)],
        icons: &[(u32, Vec<u8>)],
    ) -> PathBuf {
        let game = dir.path().join("game");
        fs::create_dir_all(game.join("sce_sys/trophy")).unwrap();
        fs::write(game.join("sce_sys/npbind.dat"), npbind(np)).unwrap();
        let mut entries: Vec<(String, Vec<u8>)> = texts
            .iter()
            .map(|(name, data)| ((*name).to_string(), data.clone()))
            .collect();
        for (id, png) in icons {
            entries.push((format!("TROP{id:03}.PNG"), png.clone()));
        }
        let borrowed: Vec<(&str, &[u8])> = entries
            .iter()
            .map(|(name, data)| (name.as_str(), data.as_slice()))
            .collect();
        let path = game.join("sce_sys/trophy/trophy00.trp");
        fs::write(&path, trp(&borrowed)).unwrap();
        path
    }

    const SYNTHETIC_EN: &str = r#"<trophyconf version="1.1" platform="ps4" policy="large">
 <npcommid>NPWR12345_00</npcommid>
 <title-name>Synthetic Set</title-name>
 <trophy id="000" ttype="P" pid="-1">
  <name>Alpha</name>
  <detail>First invented trophy.</detail>
 </trophy>
 <trophy id="001" ttype="B" pid="000">
  <name>Beta</name>
  <detail>Second invented trophy.</detail>
 </trophy>
</trophyconf>
"#;
    const SYNTHETIC_JA: &str = r#"<trophyconf version="1.1" platform="ps4" policy="large">
 <title-name>Synthetic Set JA</title-name>
 <trophy id="000" ttype="P" pid="-1"><name>Alpha JA</name><detail>Japanese synthetic.</detail></trophy>
</trophyconf>
"#;

    #[test]
    fn np_comm_ids_are_validated_and_read_from_npbind() {
        assert!(valid_np_comm_id("NPWR12345_00"));
        assert!(!valid_np_comm_id("NPWR1234_00"));
        assert!(!valid_np_comm_id("CUSA12345_00"));
        assert!(!valid_np_comm_id("../NPWR123_0"));
        let dir = tempfile::tempdir().unwrap();
        let path = package(
            &dir,
            "NPWR12345_00",
            &[("TROP.ESFM", esfm(SYNTHETIC_EN, "NPWR12345_00", &test_key()))],
            &[(0, solid_png([139, 167, 167]))],
        );
        assert_eq!(np_comm_id(&path).as_deref(), Some("NPWR12345_00"));
    }

    #[test]
    fn esfm_texts_are_decrypted_into_names_and_descriptions() {
        let dir = tempfile::tempdir().unwrap();
        let np = "NPWR12345_00";
        let path = package(
            &dir,
            np,
            &[("TROP.ESFM", esfm(SYNTHETIC_EN, np, &test_key()))],
            &[
                (0, solid_png([139, 167, 167])),
                (1, solid_png([137, 89, 52])),
            ],
        );
        let list = list_from_packages(&[path], "en", KeyChoice::Key(test_key()));
        assert_eq!(list.trophies.len(), 2);
        assert_eq!(list.trophies[0].name, "Alpha");
        assert_eq!(list.trophies[0].description, "First invented trophy.");
        assert_eq!(list.trophies[0].tier, "platinum");
        assert_eq!(list.trophies[1].name, "Beta");
        assert_eq!(list.trophies[1].description, "Second invented trophy.");
        assert_eq!(list.trophies[1].tier, "bronze");
        assert_eq!(list.groups.len(), 1);
        assert_eq!(list.groups[0].name, "Synthetic Set");
    }

    #[test]
    fn the_language_picks_its_esfm_entry() {
        let dir = tempfile::tempdir().unwrap();
        let np = "NPWR12345_00";
        let path = package(
            &dir,
            np,
            &[
                ("TROP.ESFM", esfm(SYNTHETIC_EN, np, &test_key())),
                ("TROP_00.ESFM", esfm(SYNTHETIC_JA, np, &test_key())),
            ],
            &[(0, solid_png([139, 167, 167]))],
        );
        assert_eq!(
            list_from_packages(
                std::slice::from_ref(&path),
                "ja",
                KeyChoice::Key(test_key())
            )
            .trophies[0]
                .name,
            "Alpha JA"
        );
        assert_eq!(
            list_from_packages(&[path], "en", KeyChoice::Key(test_key())).trophies[0].name,
            "Alpha"
        );
    }

    #[test]
    fn without_a_key_the_names_are_neutral() {
        let dir = tempfile::tempdir().unwrap();
        let np = "NPWR12345_00";
        let path = package(
            &dir,
            np,
            &[("TROP.ESFM", esfm(SYNTHETIC_EN, np, &test_key()))],
            &[(0, solid_png([139, 167, 167]))],
        );
        let list = list_from_packages(&[path], "en", KeyChoice::Missing);
        assert_eq!(list.trophies[0].name, "Trophy 0");
        assert!(list.trophies[0].description.is_empty());
        assert_eq!(list.state, TrophyKeyState::NotSet);
        assert!(!list.named);
        assert!(list.key.is_empty());
    }

    #[test]
    fn a_wrong_key_falls_back_and_reports_it_without_caching_garbage() {
        let dir = tempfile::tempdir().unwrap();
        let np = "NPWR12345_00";
        let path = package(
            &dir,
            np,
            &[("TROP.ESFM", esfm(SYNTHETIC_EN, np, &test_key()))],
            &[(0, solid_png([139, 167, 167]))],
        );
        let list = list_from_packages(
            std::slice::from_ref(&path),
            "en",
            KeyChoice::Key(other_key()),
        );
        assert_eq!(list.trophies[0].name, "Trophy 0");
        assert_eq!(list.state, TrophyKeyState::Wrong);
        assert!(!list.named);
        assert_eq!(list.key, other_key().fingerprint());

        let data = dir.path().join("data").display().to_string();
        let paths = Paths::from_env(dir.path(), &|key| {
            (key == "EXMBO_DATA_DIR").then(|| data.clone())
        });
        let cached = list_for_with(
            &paths,
            std::slice::from_ref(&path),
            "CUSA18683",
            "en",
            KeyChoice::Key(other_key()),
        );
        assert_eq!(cached.state, TrophyKeyState::Wrong);
        let stored = fs::read_to_string(cache_path(&paths, "CUSA18683").unwrap()).unwrap();
        assert!(stored.contains("Trophy 0"), "{stored}");
        assert!(!stored.contains("Alpha"), "{stored}");
        assert!(!stored.contains(TEST_KEY_HEX), "{stored}");
        assert!(!stored.contains(OTHER_KEY_HEX), "{stored}");
        // A different key re-extracts; the right one replaces the neutral cache.
        let fixed = list_for_with(
            &paths,
            &[path],
            "CUSA18683",
            "en",
            KeyChoice::Key(test_key()),
        );
        assert_eq!(fixed.trophies[0].name, "Alpha");
        assert_eq!(fixed.state, TrophyKeyState::Ok);
    }

    #[test]
    fn the_key_format_is_32_hex_characters() {
        assert!(TrophyKey::parse(TEST_KEY_HEX).is_ok());
        assert!(TrophyKey::parse(&format!("  {TEST_KEY_HEX}  ")).is_ok());
        assert!(TrophyKey::parse("").is_err());
        assert!(TrophyKey::parse("0").is_err());
        assert!(TrophyKey::parse(&TEST_KEY_HEX[1..]).is_err());
        assert!(TrophyKey::parse(&format!("{TEST_KEY_HEX}0")).is_err());
        assert!(TrophyKey::parse(&"g".repeat(32)).is_err());
        assert_eq!(trophy_key_problem(""), None);
        assert_eq!(trophy_key_problem(TEST_KEY_HEX), None);
        assert_eq!(trophy_key_problem("abc"), Some(KEY_FORMAT));
        assert_eq!(configured_key(TEST_KEY_HEX), KeyChoice::Key(test_key()));
        assert_eq!(configured_key("not a key"), KeyChoice::Invalid);
    }

    #[test]
    fn a_shadps4_key_is_read_from_either_format() {
        let json = format!(r#"{{"TrophyKeySet":{{"ReleaseTrophyKey":"{TEST_KEY_HEX}"}}}}"#);
        assert_eq!(key_from_shadps4_json(json.as_bytes()), Some(test_key()));
        let toml = format!("[General]\nother = 1\n[Keys]\nTrophyKey = \"{TEST_KEY_HEX}\" # mine\n");
        assert_eq!(key_from_shadps4_toml(toml.as_bytes()), Some(test_key()));
        assert!(
            key_from_shadps4_json(br#"{"TrophyKeySet":{"ReleaseTrophyKey":"nope"}}"#).is_none()
        );
        assert!(key_from_shadps4_toml(
            b"[General]\nTrophyKey = \"00112233445566778899aabbccddeeff\"\n"
        )
        .is_none());
    }

    #[test]
    fn a_decrypted_document_must_have_the_trophy_root_and_no_dtd() {
        assert!(parse_esfm(b"<other><trophy id=\"0\"/></other>", "en").is_none());
        assert!(parse_esfm(
            b"<!DOCTYPE trophyconf [<!ENTITY x \"y\">]><trophyconf><trophy id=\"0\"><name>&x;</name></trophy></trophyconf>",
            "en"
        )
        .is_none());
        assert!(parse_esfm(b"<trophyconf><trophy id=\"0\"/></trophyconf>", "en").is_some());
    }

    #[test]
    fn an_older_neutral_cache_is_replaced_with_the_decrypted_names() {
        let dir = tempfile::tempdir().unwrap();
        let np = "NPWR12345_00";
        let path = package(
            &dir,
            np,
            &[("TROP.ESFM", esfm(SYNTHETIC_EN, np, &test_key()))],
            &[(0, solid_png([139, 167, 167]))],
        );
        let data = dir.path().join("data").display().to_string();
        let paths = Paths::from_env(dir.path(), &|key| {
            (key == "EXMBO_DATA_DIR").then(|| data.clone())
        });
        let cache = cache_path(&paths, "CUSA18683").unwrap();
        fs::create_dir_all(cache.parent().unwrap()).unwrap();
        fs::write(
            &cache,
            r#"{"groups":[],"trophies":[{"id":0,"tier":"platinum","group":0,"name":"Trophy 0","description":""}]}"#,
        )
        .unwrap();
        let list = list_for_with(
            &paths,
            std::slice::from_ref(&path),
            "CUSA18683",
            "en",
            KeyChoice::Key(test_key()),
        );
        assert_eq!(list.trophies[0].name, "Alpha");
        let stored = fs::read_to_string(&cache).unwrap();
        assert!(stored.contains("\"version\": 3"), "{stored}");
        assert!(stored.contains("Alpha"), "{stored}");
        let cached = list_for_with(&paths, &[], "CUSA18683", "en", KeyChoice::Key(test_key()));
        assert_eq!(cached.trophies[0].name, "Alpha");
        // A different key does not reuse the old names; the right key again replaces the cache.
        let changed = list_for_with(
            &paths,
            &[path],
            "CUSA18683",
            "en",
            KeyChoice::Key(other_key()),
        );
        assert_eq!(changed.trophies[0].name, "Trophy 0");
        assert_eq!(changed.state, TrophyKeyState::Wrong);
    }

    /// A valid trophy XML with `wrappers` nested `<x>` elements inside the trophy.
    fn nested_trophy(wrappers: usize) -> Vec<u8> {
        let mut xml = String::from("<trophyconf><trophy id=\"0\" ttype=\"P\"><name>Alpha</name>");
        xml.push_str(&"<x>".repeat(wrappers));
        xml.push_str(&"</x>".repeat(wrappers));
        xml.push_str("</trophy></trophyconf>");
        xml.into_bytes()
    }

    #[test]
    fn xml_at_the_depth_cap_is_accepted() {
        // root + trophy + 62 wrappers = 64 open elements.
        assert!(xml_within_depth(&nested_trophy(62), MAX_XML_DEPTH));
        let list = parse_esfm(&nested_trophy(62), "en").unwrap();
        assert_eq!(list.trophies[0].name, "Alpha");
        // One more open element is over the cap.
        assert!(!xml_within_depth(&nested_trophy(63), MAX_XML_DEPTH));
    }

    #[test]
    fn deeply_nested_xml_is_refused_before_parsing() {
        let xml = nested_trophy(200);
        assert!(xml.len() < 2 * 1024);
        assert!(!xml_within_depth(&xml, MAX_XML_DEPTH));
        assert!(parse_esfm(&xml, "en").is_none());
    }

    #[test]
    fn the_total_icon_budget_caps_overlapping_payloads() {
        const PNG: [u8; 8] = [0x89, b'P', b'N', b'G', 0x0d, 0x0a, 0x1a, 0x0a];
        let entries = 9u32;
        let table = HEADER_SIZE + entries as usize * 0x40;
        let mut data = vec![0u8; table];
        data[..4].copy_from_slice(&MAGIC);
        data[0x10..0x14].copy_from_slice(&entries.to_be_bytes());
        data[0x14..0x18].copy_from_slice(&0x40u32.to_be_bytes());
        for id in 0..entries {
            let entry = HEADER_SIZE + id as usize * 0x40;
            let name = format!("TROP{id:03}.PNG");
            data[entry..entry + name.len()].copy_from_slice(name.as_bytes());
            data[entry + 0x20..entry + 0x28].copy_from_slice(&(table as u64).to_be_bytes());
            data[entry + 0x28..entry + 0x30].copy_from_slice(&MAX_ICON_BYTES.to_be_bytes());
        }
        let mut png = vec![0u8; MAX_ICON_BYTES as usize];
        png[..PNG.len()].copy_from_slice(&PNG);
        data.extend_from_slice(&png);
        let dir = tempfile::tempdir().unwrap();
        let path = write(&dir, "overlap.trp", &data);
        let icons = read_trp_icons(&path);
        assert_eq!(icons.len(), (MAX_ICON_TOTAL / MAX_ICON_BYTES) as usize);
        let total: u64 = icons.values().map(|png| png.len() as u64).sum();
        assert!(total <= MAX_ICON_TOTAL, "{total}");
    }

    #[test]
    fn icons_are_read_by_id() {
        let dir = tempfile::tempdir().unwrap();
        let path = write(
            &dir,
            "trophy00.trp",
            &trp(&[
                ("TROPCONF.ESFM", b"encrypted"),
                ("TROP000.PNG", b"\x89PNG-fake0"),
                ("TROP034.PNG", b"\x89PNG-fake34"),
                ("TROP_00.ESFM", b"x"),
                ("ICON0.PNG", b"icon"),
                ("TROP0001.PNG", b"y"),
                ("TROP00A.PNG", b"z"),
            ]),
        );
        let icons = read_trp_icons(&path);
        assert_eq!(icons.len(), 2);
        assert_eq!(icons[&0], b"\x89PNG-fake0");
        assert_eq!(icons[&34], b"\x89PNG-fake34");
    }

    #[test]
    fn bad_packages_give_nothing() {
        let dir = tempfile::tempdir().unwrap();
        let good = trp(&[("TROP001.PNG", b"abc")]);
        let none = BTreeMap::new();
        assert_eq!(read_trp_icons(&dir.path().join("missing.trp")), none);
        assert_eq!(read_trp_icons(&write(&dir, "a.trp", b"")), none);
        let mut wrong = good.clone();
        wrong[..4].copy_from_slice(&[0, 0, 0, 0]);
        assert_eq!(read_trp_icons(&write(&dir, "b.trp", &wrong)), none);
        let small = trp_with(&[("TROP001.PNG", b"abc")], [0xdc, 0xa2, 0x4d, 0x00], 8);
        assert_eq!(read_trp_icons(&write(&dir, "c.trp", &small)), none);
        let big = trp_with(&[("TROP001.PNG", b"abc")], [0xdc, 0xa2, 0x4d, 0x00], 0x101);
        assert_eq!(read_trp_icons(&write(&dir, "e.trp", &big)), none);
        assert_eq!(
            read_trp_icons(&write(&dir, "d.trp", &good[..good.len() - 2])),
            none
        );
    }

    #[test]
    fn a_huge_entry_count_is_refused() {
        let dir = tempfile::tempdir().unwrap();
        let mut data = trp(&[("TROP001.PNG", b"abc"), ("TROP002.PNG", b"def")]);
        data[0x10..0x14].copy_from_slice(&100_000u32.to_be_bytes());
        data.resize(1024, 0);
        assert!(read_trp_icons(&write(&dir, "huge.trp", &data)).is_empty());

        // An entry whose offset + size overflows u64 is dropped, the valid one stays.
        let mut data = trp(&[("TROP001.PNG", b"abc"), ("TROP002.PNG", b"def")]);
        let second = 0x60 + 0x40;
        data[second + 0x20..second + 0x28].copy_from_slice(&u64::MAX.to_be_bytes());
        data[second + 0x28..second + 0x30].copy_from_slice(&16u64.to_be_bytes());
        let icons = read_trp_icons(&write(&dir, "overflow.trp", &data));
        assert_eq!(icons.keys().copied().collect::<Vec<_>>(), vec![1]);
    }

    #[test]
    fn an_oversized_trp_is_refused() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("huge.trp");
        let file = fs::File::create(&path).unwrap();
        file.set_len(MAX_TRP_BYTES + 1).unwrap();
        assert!(read_trp_icons(&path).is_empty());
    }

    #[test]
    fn an_oversized_icon_is_skipped() {
        let dir = tempfile::tempdir().unwrap();
        let mut data = trp(&[("TROP001.PNG", b"abc")]);
        let entry = 0x60;
        data[entry + 0x20..entry + 0x28].copy_from_slice(&(0x60u64).to_be_bytes());
        data[entry + 0x28..entry + 0x30].copy_from_slice(&(MAX_ICON_BYTES + 1).to_be_bytes());
        assert!(read_trp_icons(&write(&dir, "bigicon.trp", &data)).is_empty());
    }

    #[test]
    fn an_icon_with_an_oversized_header_is_refused() {
        let mut png = solid_png([1, 2, 3]);
        assert!(png_within_limits(&png));
        png[16..20].copy_from_slice(&(MAX_ICON_DIMENSION + 1).to_be_bytes());
        assert!(!png_within_limits(&png));
        assert!(png_within_limits(b"\x89PNG-fake0"));
    }

    #[test]
    fn the_cache_path_accepts_only_canonical_title_ids() {
        let dir = tempfile::tempdir().unwrap();
        let data = dir.path().join("data").display().to_string();
        let paths = Paths::from_env(dir.path(), &|key| {
            (key == "EXMBO_DATA_DIR").then(|| data.clone())
        });
        assert!(cache_path(&paths, "CUSA18683").is_some());
        for bad in [
            "../x",
            "/tmp/x",
            "CUSA/18683",
            "CUSA1868\0",
            "CUSA1868",
            "cusa18683",
            "",
        ] {
            assert!(cache_path(&paths, bad).is_none(), "{bad:?}");
        }
        assert!(list_for_with(&paths, &[], "../x", "en", KeyChoice::Missing)
            .trophies
            .is_empty());
        assert!(
            !paths.data_dir.join("trophies").exists(),
            "no file I/O for a bad title"
        );
    }

    #[test]
    fn unlocked_ids_one_per_line() {
        let dir = tempfile::tempdir().unwrap();
        let path = write(&dir, UNLOCKS_FILE, b"5\n0\n31\n32\n5\n127\n128\nx\n");
        assert_eq!(
            read_unlocked_trophies(&path),
            BTreeSet::from([0, 5, 31, 32, 127])
        );
        assert!(read_unlocked_trophies(&dir.path().join("none.txt")).is_empty());
        // Since 0.2.1 each line has the unlock time after the id.
        let path = write(&dir, "timed.txt", b"5 1790000000\n40 1790000123\n7\n");
        assert_eq!(read_unlocked_trophies(&path), BTreeSet::from([5, 7, 40]));
    }

    #[test]
    fn extracted_trophies_are_cached_and_named_neutrally() {
        let dir = tempfile::tempdir().unwrap();
        let trp_path = write(
            &dir,
            "trophy00.trp",
            &trp(&[
                ("TROP000.PNG", &solid_png([139, 167, 167])),
                ("TROP012.PNG", &solid_png([137, 89, 52])),
            ]),
        );
        let data = dir.path().join("data").display().to_string();
        let paths = Paths::from_env(dir.path(), &|key| {
            (key == "EXMBO_DATA_DIR").then(|| data.clone())
        });
        let list = list_for_with(&paths, &[trp_path], "CUSA18683", "en", KeyChoice::Missing);
        assert_eq!(list.trophies.len(), 2);
        assert!(cache_path(&paths, "CUSA18683").is_some_and(|path| path.is_file()));
        // The second run reads the cache rather than the package.
        assert_eq!(
            list_for_with(&paths, &[], "CUSA18683", "en", KeyChoice::Missing)
                .trophies
                .len(),
            2
        );
        set_list(list);
        assert_eq!(trophy_info(12).unwrap().name, "Trophy 12");
        assert!(listed_tier(12).is_some());
        assert!(trophy_group(0).is_none());
    }

    /// The local dump: IDs, icons and tiers are extracted; with the user's own key in
    /// `EXMBO_TROPHY_KEY` the ESFM texts decrypt and every neutral fallback is replaced. The key
    /// never appears in this source. Run with `--ignored`, the dump present and the variable set.
    #[test]
    #[ignore = "needs the local CUSA18758 1.15 dump and EXMBO_TROPHY_KEY"]
    fn the_real_dump_yields_names_with_the_users_key() {
        let Ok(text) = std::env::var("EXMBO_TROPHY_KEY") else {
            return;
        };
        let key = TrophyKey::parse(&text).expect("EXMBO_TROPHY_KEY must be 32 hex characters");
        let path = Path::new(env!("CARGO_MANIFEST_DIR"))
            .join("../../extracted/CUSA18758-UPDATE/sce_sys/trophy/trophy00.trp");
        assert!(path.is_file(), "dump not found at {}", path.display());
        let list = list_from_packages(&[path], "en", KeyChoice::Key(key));
        assert_eq!(list.trophies.len(), 36);
        assert_eq!(list.trophies.iter().map(|t| t.id).min(), Some(0));
        assert_eq!(list.trophies.iter().map(|t| t.id).max(), Some(35));
        // The dump's own ESFM texts decrypt: real names replace every neutral fallback. The
        // test never embeds or prints them.
        assert!(list
            .trophies
            .iter()
            .all(|t| !t.name.is_empty() && t.name != format!("Trophy {}", t.id)));
        assert!(list.trophies.iter().any(|t| !t.description.is_empty()));
        assert!(list.trophies.iter().any(|t| !t.tier.is_empty()));
    }

    #[test]
    fn tier_follows_the_colour_of_the_icon() {
        let cases = [
            (Tier::Platinum, [139, 167, 167]),
            (Tier::Bronze, [137, 89, 52]),
            (Tier::Silver, [136, 119, 104]),
            (Tier::Gold, [141, 104, 27]),
        ];
        for (tier, rgb) in cases {
            assert_eq!(trophy_tier(&solid_png(rgb)), Some(tier));
        }
        assert_eq!(trophy_tier(b"not a png"), None);
        assert_eq!(trophy_tier(&solid_png([0, 0, 0])), None);
    }

    #[test]
    fn reset_moves_the_file_and_counts() {
        let dir = tempfile::tempdir().unwrap();
        let path = write(&dir, UNLOCKS_FILE, b"0\n2\n");
        write(&dir, "trophies.txt.bak", b"old");
        assert_eq!(reset_trophies(&path).unwrap(), 2);
        assert!(!path.exists());
        let bak = dir.path().join("trophies.txt.bak");
        assert_eq!(fs::read(&bak).unwrap(), b"0\n2\n".to_vec());

        let empty = write(&dir, "empty.txt", b"");
        assert_eq!(reset_trophies(&empty).unwrap(), 0);
        assert!(empty.exists());
    }

    #[test]
    fn tier_labels_and_colors_exist() {
        assert_eq!(tier_label(Tier::Gold, "en"), "Gold");
        assert_eq!(tier_color(Tier::Platinum), "#8fd3e8");
    }
}
