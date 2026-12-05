//! Installing a PS4 game or add-on from a fake PKG (the format a jailbroken console installs):
//! the plain metadata entries go to `sce_sys/`, the AES-XTS encrypted outer PFS is decrypted on
//! the fly, and the PFSC-compressed inner PFS is inflated sector by sector into the game folder.
//!
//! This replaces LibOrbisPkg's PkgTool, which on .NET 6+ leaves the end of most compressed
//! sectors zero (one partial `DeflateStream.Read` per sector) and corrupts the game data.
//! Every sector here is inflated completely, or the install fails.
//!
//! Key derivation as LibOrbisPkg (`Crypto.ComputeKeys`, `PfsGenEncKey`): fake PKGs use the
//! all-zero passcode.

use std::fs::{self, File, OpenOptions};
use std::io::{Read, Seek, SeekFrom, Write};
use std::path::{Component, Path, PathBuf};

use super::update::safe_entry_path;

use aes::cipher::{generic_array::GenericArray, BlockDecrypt, BlockEncrypt, KeyInit};
use aes::Aes128;
use hmac::{Hmac, Mac};
use sha2::{Digest, Sha256};

const PKG_MAGIC: u32 = 0x7F43_4E54; // "\x7FCNT"
const PFS_MAGIC: i64 = 20_130_315;
const PFSC_MAGIC: i32 = 0x4353_4650; // "PFSC"
const XTS_SECTOR: u64 = 0x1000;
const FAKE_PASSCODE: &[u8; 32] = b"00000000000000000000000000000000";
/// Header tables are user data: cap them before allocating.
const MAX_ENTRY_COUNT: usize = 65_536;
const MAX_ENTRY_NAMES_BYTES: u64 = 16 * 1024 * 1024;
const MAX_ENTRY_NAME_BYTES: usize = 4096;
const MAX_SFO_BYTES: u64 = 16 * 1024 * 1024;
/// PFS geometry: a block is usually 0x10000, never gigabytes, and a file has a bounded number
/// of blocks.
const MAX_PFS_BLOCK: u64 = 16 * 1024 * 1024;
const MAX_PFS_BLOCKS: usize = 1 << 24;
const MAX_PFS_INODES: usize = 1 << 20;
const MAX_PFS_INODE_BLOCKS: u64 = 1 << 20;
const MAX_PFS_FILE_BLOCKS: usize = 1 << 24;
const MAX_PFS_ENTRIES: usize = 100_000;
const MAX_PFS_DEPTH: usize = 64;
const MAX_PFS_NAME_BYTES: usize = 4096;
const MAX_PFS_PATH_BYTES: usize = 4096;
const MAX_SCE_SYS_BYTES: u64 = 64 * 1024 * 1024;

#[derive(Debug, thiserror::Error)]
pub enum InstallError {
    #[error("{0}")]
    Io(#[from] std::io::Error),
    #[error("not a PS4 PKG")]
    NotPkg,
    #[error("unsupported PKG: {0}")]
    Unsupported(String),
    #[error("corrupt PKG: {0}")]
    Corrupt(String),
    #[error("cancelled")]
    Cancelled,
}

type Result<T> = std::result::Result<T, InstallError>;

fn be32(b: &[u8], at: usize) -> u32 {
    u32::from_be_bytes([b[at], b[at + 1], b[at + 2], b[at + 3]])
}
fn be64(b: &[u8], at: usize) -> u64 {
    let mut a = [0u8; 8];
    a.copy_from_slice(&b[at..at + 8]);
    u64::from_be_bytes(a)
}
fn le32(b: &[u8], at: usize) -> u32 {
    u32::from_le_bytes([b[at], b[at + 1], b[at + 2], b[at + 3]])
}
fn lei32(b: &[u8], at: usize) -> i32 {
    le32(b, at) as i32
}
fn le64(b: &[u8], at: usize) -> u64 {
    let mut a = [0u8; 8];
    a.copy_from_slice(&b[at..at + 8]);
    u64::from_le_bytes(a)
}

/// What the PKG header says about its content.
#[derive(Debug, Clone)]
pub struct PkgInfo {
    pub content_id: String,
    /// The title id inside the content id (`CUSA00242`).
    pub title_id: String,
    /// The last 16 characters: the entitlement label of an add-on.
    pub label: String,
    /// 0x1A: game (GD), 0x1B: add-on with data (AC), 0x1C: patch, 0x1F/0x1E...: add-on keys.
    pub content_type: u32,
    pub pfs_offset: u64,
    pub pfs_size: u64,
    pub pfs_flags: u64,
    /// param.sfo CATEGORY ("gd" game, "gp" patch, "ac" add-on); empty when it has none.
    pub category: String,
    entries: Vec<Entry>,
}

impl PkgInfo {
    /// A game (base or patch) rather than an add-on.
    pub fn is_game(&self) -> bool {
        matches!(self.content_type, 0x1A | 0x1C)
    }

    /// An update (patch): installed beside the game, never over it. Fake patch PKGs often keep
    /// the game's content type (0x1A), so param.sfo's CATEGORY ("gp") decides too.
    pub fn is_patch(&self) -> bool {
        self.content_type == 0x1C || self.category.starts_with("gp")
    }
}

/// CATEGORY of a param.sfo, or "".
fn sfo_category(sfo: &[u8]) -> String {
    if sfo.len() < 20 || &sfo[..4] != b"\0PSF" {
        return String::new();
    }
    let (keys, data, count) = (
        le32(sfo, 8) as usize,
        le32(sfo, 12) as usize,
        le32(sfo, 16) as usize,
    );
    for i in 0..count {
        let Some(e) = i.checked_mul(16).and_then(|at| at.checked_add(20)) else {
            break;
        };
        if e.saturating_add(16) > sfo.len() {
            break;
        }
        let key_at = keys.saturating_add(u16::from_le_bytes([sfo[e], sfo[e + 1]]) as usize);
        let (len, at) = (
            le32(sfo, e + 4) as usize,
            data.saturating_add(le32(sfo, e + 12) as usize),
        );
        let key_end = sfo[key_at.min(sfo.len())..]
            .iter()
            .position(|&c| c == 0)
            .map_or(sfo.len(), |n| key_at.saturating_add(n));
        if sfo.get(key_at..key_end) == Some(b"CATEGORY".as_slice()) {
            return sfo
                .get(at..at.saturating_add(len))
                .map(|v| {
                    String::from_utf8_lossy(v)
                        .trim_end_matches('\0')
                        .to_string()
                })
                .unwrap_or_default();
        }
    }
    String::new()
}

#[derive(Debug, Clone)]
struct Entry {
    id: u32,
    name: Option<String>,
    flags1: u32,
    offset: u32,
    size: u32,
}

/// Reads the header and the entry table.
pub fn read_info(pkg: &Path) -> Result<PkgInfo> {
    let mut f = File::open(pkg)?;
    let mut head = vec![0u8; 0x1000];
    f.read_exact(&mut head)?;
    if be32(&head, 0) != PKG_MAGIC {
        return Err(InstallError::NotPkg);
    }
    let entry_count = be32(&head, 0x10) as usize;
    if entry_count > MAX_ENTRY_COUNT {
        return Err(InstallError::Corrupt("too many PKG entries".into()));
    }
    let table = be32(&head, 0x18) as u64;
    // PS4 content IDs are 36 ASCII bytes; validate before any string slicing, then take the
    // title id and label with checked ranges. A multibyte character can never split a slice.
    let id_bytes = head
        .get(0x40..0x64)
        .ok_or_else(|| InstallError::Corrupt("content id".into()))?;
    if id_bytes.len() != 36 || !id_bytes.is_ascii() {
        return Err(InstallError::Corrupt(
            "content id is not 36 ASCII bytes".into(),
        ));
    }
    let content_id = std::str::from_utf8(id_bytes)
        .map_err(|_| InstallError::Corrupt("content id is not ASCII".into()))?
        .to_string();
    let (title_id, label) = content_id_parts(&content_id)?;
    let content_type = be32(&head, 0x74);
    let (pfs_flags, pfs_offset, pfs_size) =
        (be64(&head, 0x408), be64(&head, 0x410), be64(&head, 0x418));
    let table_bytes = entry_count
        .checked_mul(32)
        .ok_or_else(|| InstallError::Corrupt("PKG entry table size".into()))?;
    let mut raw = vec![0u8; table_bytes];
    f.seek(SeekFrom::Start(table))?;
    f.read_exact(&mut raw)?;
    let mut entries: Vec<Entry> = raw
        .chunks_exact(32)
        .map(|e| Entry {
            id: be32(e, 0),
            name: None,
            flags1: be32(e, 8),
            offset: be32(e, 16),
            size: be32(e, 20),
        })
        .collect();
    // ENTRY_NAMES (0x0200): NUL-separated names, entries point into it with their second word.
    if let Some(names) = entries.iter().find(|e| e.id == 0x0200).cloned() {
        if u64::from(names.size) > MAX_ENTRY_NAMES_BYTES {
            return Err(InstallError::Corrupt(
                "PKG entry names are too large".into(),
            ));
        }
        let mut blob = vec![0u8; names.size as usize];
        f.seek(SeekFrom::Start(u64::from(names.offset)))?;
        f.read_exact(&mut blob)?;
        for (e, raw) in entries.iter_mut().zip(raw.chunks_exact(32)) {
            let at = be32(raw, 4) as usize;
            if e.id >= 0x1000 && at > 0 && at < blob.len() {
                let end = blob[at..]
                    .iter()
                    .position(|&c| c == 0)
                    .map_or(blob.len(), |n| at + n);
                e.name = Some(String::from_utf8_lossy(&blob[at..end]).into_owned());
            }
        }
    }
    // Every entry name is a path under sce_sys. Reuse the update extractor's rule: no absolute
    // path, `..`, drive/colon, NUL, Windows device name or trailing dot/space.
    for entry in &entries {
        if let Some(name) = &entry.name {
            if name.len() > MAX_ENTRY_NAME_BYTES {
                return Err(InstallError::Corrupt("PKG entry name is too long".into()));
            }
            safe_entry_path(name).map_err(InstallError::Corrupt)?;
        }
    }
    let mut category = String::new();
    if let Some(sfo) = entries
        .iter()
        .find(|e| e.name.as_deref() == Some("param.sfo"))
    {
        if u64::from(sfo.size) > MAX_SFO_BYTES {
            return Err(InstallError::Corrupt("param.sfo is too large".into()));
        }
        let mut blob = vec![0u8; sfo.size as usize];
        f.seek(SeekFrom::Start(u64::from(sfo.offset)))?;
        if f.read_exact(&mut blob).is_ok() {
            category = sfo_category(&blob);
        }
    }
    Ok(PkgInfo {
        category,
        title_id: title_id.to_string(),
        label: label.to_string(),
        content_id,
        content_type,
        pfs_offset,
        pfs_size,
        pfs_flags,
        entries,
    })
}

/// The strict title-id shape (`CUSA00243`).
fn valid_title_id(text: &str) -> bool {
    let bytes = text.as_bytes();
    bytes.len() == 9
        && bytes[..4].iter().all(u8::is_ascii_uppercase)
        && bytes[4..].iter().all(u8::is_ascii_digit)
}

/// An add-on label is 16 uppercase letters/digits/underscores (`EXTREMEVSMBON000`).
fn valid_label(text: &str) -> bool {
    let bytes = text.as_bytes();
    bytes.len() == 16
        && bytes
            .iter()
            .all(|byte| byte.is_ascii_uppercase() || byte.is_ascii_digit() || *byte == b'_')
}

/// The title id and label of a 36-byte content id, checked before they become paths.
fn content_id_parts(content_id: &str) -> Result<(&str, &str)> {
    if content_id.len() != 36 || !content_id.is_ascii() {
        return Err(InstallError::Corrupt(format!("content id {content_id:?}")));
    }
    let title_id = content_id
        .get(7..16)
        .ok_or_else(|| InstallError::Corrupt(format!("content id {content_id:?}")))?;
    let label = content_id
        .get(20..36)
        .ok_or_else(|| InstallError::Corrupt(format!("content id {content_id:?}")))?;
    if !valid_title_id(title_id) {
        return Err(InstallError::Corrupt(format!(
            "content id has no valid title id: {content_id:?}"
        )));
    }
    if !valid_label(label) {
        return Err(InstallError::Corrupt(format!(
            "content id has no valid label: {content_id:?}"
        )));
    }
    Ok((title_id, label))
}

// --- Keys and AES-XTS ---

fn sha256(parts: &[&[u8]]) -> [u8; 32] {
    let mut h = Sha256::new();
    for p in parts {
        h.update(p);
    }
    h.finalize().into()
}

fn hmac(key: &[u8], parts: &[&[u8]]) -> [u8; 32] {
    // HMAC takes a key of any length, so this never fails.
    let Ok(mut m) = <Hmac<Sha256> as Mac>::new_from_slice(key) else {
        return [0; 32];
    };
    for p in parts {
        m.update(p);
    }
    m.finalize().into_bytes().into()
}

/// EKPFS of a fake PKG: SHA256(BE index 1 || SHA256(content id padded to 48) || passcode).
fn ekpfs(content_id: &str) -> [u8; 32] {
    let mut padded = [0u8; 48];
    padded[..content_id.len()].copy_from_slice(content_id.as_bytes());
    sha256(&[
        &sha256(&[&1u32.to_be_bytes()]),
        &sha256(&[&padded]),
        FAKE_PASSCODE,
    ])
}

/// The (tweak, data) AES keys of the outer PFS image.
fn xts_keys(ekpfs: &[u8; 32], seed: &[u8; 16], new_crypt: bool) -> ([u8; 16], [u8; 16]) {
    let base = if new_crypt {
        hmac(ekpfs, &[seed])
    } else {
        *ekpfs
    };
    let key = hmac(&base, &[&1u32.to_le_bytes(), seed]);
    let mut tweak = [0u8; 16];
    let mut data = [0u8; 16];
    tweak.copy_from_slice(&key[..16]);
    data.copy_from_slice(&key[16..]);
    (tweak, data)
}

struct Xts {
    tweak: Aes128,
    data: Aes128,
}

impl Xts {
    fn decrypt_sector(&self, sector: u64, buf: &mut [u8]) {
        let mut t = [0u8; 16];
        t[..8].copy_from_slice(&sector.to_le_bytes());
        let mut t = GenericArray::from(t);
        self.tweak.encrypt_block(&mut t);
        for block in buf.chunks_exact_mut(16) {
            for (b, k) in block.iter_mut().zip(t.iter()) {
                *b ^= k;
            }
            self.data.decrypt_block(GenericArray::from_mut_slice(block));
            for (b, k) in block.iter_mut().zip(t.iter()) {
                *b ^= k;
            }
            // Multiply the tweak by x in GF(2^128), little-endian.
            let mut carry = 0u8;
            for byte in t.iter_mut() {
                let next = *byte >> 7;
                *byte = (*byte << 1) | carry;
                carry = next;
            }
            if carry != 0 {
                t[0] ^= 0x87;
            }
        }
    }
}

// --- Readers ---

/// Random access to some bytes, by offset.
trait ReadAt {
    fn read_at(&mut self, offset: u64, buf: &mut [u8]) -> Result<()>;
}

/// The outer PFS image inside the PKG, decrypted from XTS sector `start` on.
struct OuterImage {
    file: File,
    base: u64,
    xts: Option<Xts>,
    start: u64,
    cache_at: u64,
    cache: Vec<u8>,
}

impl OuterImage {
    const CHUNK: u64 = 0x10000;

    fn load(&mut self, chunk: u64) -> Result<()> {
        if self.cache_at == chunk && !self.cache.is_empty() {
            return Ok(());
        }
        self.cache.resize(Self::CHUNK as usize, 0);
        let at = self
            .base
            .checked_add(chunk)
            .ok_or_else(|| InstallError::Corrupt("PKG image offset".into()))?;
        self.file.seek(SeekFrom::Start(at))?;
        let mut done = 0;
        while done < self.cache.len() {
            match self.file.read(&mut self.cache[done..])? {
                0 => break,
                n => done += n,
            }
        }
        self.cache[done..].fill(0);
        if let Some(xts) = &self.xts {
            for (i, sector) in self.cache.chunks_exact_mut(XTS_SECTOR as usize).enumerate() {
                let index = (chunk / XTS_SECTOR)
                    .checked_add(i as u64)
                    .ok_or_else(|| InstallError::Corrupt("PKG sector index".into()))?;
                if index >= self.start {
                    xts.decrypt_sector(index, sector);
                }
            }
        }
        self.cache_at = chunk;
        Ok(())
    }
}

impl ReadAt for OuterImage {
    fn read_at(&mut self, mut offset: u64, buf: &mut [u8]) -> Result<()> {
        let mut done = 0;
        while done < buf.len() {
            let chunk = offset / Self::CHUNK * Self::CHUNK;
            self.load(chunk)?;
            let inside = (offset - chunk) as usize;
            let n = (buf.len() - done).min(self.cache.len() - inside);
            buf[done..done + n].copy_from_slice(&self.cache[inside..inside + n]);
            done += n;
            offset += n as u64;
        }
        Ok(())
    }
}

/// A file made of PFS blocks of another image.
struct Blocks<'a, R: ReadAt> {
    base: &'a mut R,
    block: u64,
    list: Vec<u64>,
}

impl<R: ReadAt> ReadAt for Blocks<'_, R> {
    fn read_at(&mut self, mut offset: u64, buf: &mut [u8]) -> Result<()> {
        let mut done = 0;
        while done < buf.len() {
            let index = (offset / self.block) as usize;
            let inside = offset % self.block;
            let block = *self
                .list
                .get(index)
                .ok_or_else(|| InstallError::Corrupt("read past a file's blocks".into()))?;
            let n = (buf.len() - done).min((self.block - inside) as usize);
            let at = block
                .checked_mul(self.block)
                .and_then(|at| at.checked_add(inside))
                .ok_or_else(|| InstallError::Corrupt("PFS block offset".into()))?;
            self.base.read_at(at, &mut buf[done..done + n])?;
            done += n;
            offset += n as u64;
        }
        Ok(())
    }
}

/// The uncompressed view of a PFSC file.
struct Pfsc<R: ReadAt> {
    base: R,
    block: u64,
    map: Vec<u64>,
    cache_index: usize,
    cache: Vec<u8>,
    raw: Vec<u8>,
}

impl<R: ReadAt> Pfsc<R> {
    fn new(mut base: R) -> Result<Self> {
        let mut h = [0u8; 0x30];
        base.read_at(0, &mut h)?;
        let (magic, block, block2, offsets, length) = (
            lei32(&h, 0),
            lei32(&h, 12),
            le64(&h, 16),
            le64(&h, 24),
            le64(&h, 40),
        );
        if magic != PFSC_MAGIC || block <= 0 || block as u64 != block2 || block2 > MAX_PFS_BLOCK {
            return Err(InstallError::Corrupt("inner image is not PFSC".into()));
        }
        let count = usize::try_from(length / block2)
            .map_err(|_| InstallError::Corrupt("PFSC block count".into()))?;
        if count > MAX_PFS_BLOCKS {
            return Err(InstallError::Corrupt("PFSC has too many blocks".into()));
        }
        let map_bytes = count
            .checked_add(1)
            .and_then(|count| count.checked_mul(8))
            .ok_or_else(|| InstallError::Corrupt("PFSC map size".into()))?;
        let mut raw = vec![0u8; map_bytes];
        base.read_at(offsets, &mut raw)?;
        let map: Vec<u64> = raw.chunks_exact(8).map(|c| le64(c, 0)).collect();
        if map.len() < 2 {
            return Err(InstallError::Corrupt("PFSC block map".into()));
        }
        Ok(Pfsc {
            base,
            block: block2,
            map,
            cache_index: usize::MAX,
            cache: Vec::new(),
            raw: Vec::new(),
        })
    }

    fn sector(&mut self, index: usize) -> Result<()> {
        if index == self.cache_index {
            return Ok(());
        }
        let start = *self
            .map
            .get(index)
            .ok_or_else(|| InstallError::Corrupt("PFSC sector map".into()))?;
        let next = index
            .checked_add(1)
            .ok_or_else(|| InstallError::Corrupt("PFSC sector map".into()))?;
        let end = *self
            .map
            .get(next)
            .ok_or_else(|| InstallError::Corrupt("PFSC sector map".into()))?;
        let size = end
            .checked_sub(start)
            .ok_or_else(|| InstallError::Corrupt("PFSC sector map".into()))?;
        let block = self.block as usize;
        self.cache.resize(block, 0);
        if size == self.block {
            self.base.read_at(start, &mut self.cache)?;
        } else if size > self.block {
            return Err(InstallError::Corrupt("PFSC sector is too large".into()));
        } else {
            // A zlib stream: 2-byte header, then raw deflate. Inflated to the full sector.
            if size < 2 {
                return Err(InstallError::Corrupt("PFSC sector is too small".into()));
            }
            self.raw.resize(size as usize, 0);
            self.base.read_at(start, &mut self.raw)?;
            let mut inflater = flate2::read::DeflateDecoder::new(&self.raw[2..]);
            inflater.read_exact(&mut self.cache).map_err(|e| {
                InstallError::Corrupt(format!("PFSC sector {index} does not inflate: {e}"))
            })?;
        }
        self.cache_index = index;
        Ok(())
    }
}

impl<R: ReadAt> ReadAt for Pfsc<R> {
    fn read_at(&mut self, mut offset: u64, buf: &mut [u8]) -> Result<()> {
        let mut done = 0;
        while done < buf.len() {
            let index = (offset / self.block) as usize;
            let inside = (offset % self.block) as usize;
            self.sector(index)?;
            let n = (buf.len() - done).min(self.block as usize - inside);
            buf[done..done + n].copy_from_slice(&self.cache[inside..inside + n]);
            done += n;
            offset += n as u64;
        }
        Ok(())
    }
}

// --- PFS ---

#[derive(Debug, Clone)]
struct Inode {
    size: u64,
    blocks: u32,
    direct: [i32; 12],
    indirect: [i32; 5],
}

struct Pfs {
    block: u64,
    signed: bool,
    inodes: Vec<Inode>,
}

impl Pfs {
    fn read(img: &mut dyn ReadAt) -> Result<Pfs> {
        let mut h = [0u8; 0x400];
        img.read_at(0, &mut h)?;
        if le64(&h, 0) != 1 || le64(&h, 8) as i64 != PFS_MAGIC {
            return Err(InstallError::Corrupt("PFS superblock".into()));
        }
        let mode = u16::from_le_bytes([h[0x1c], h[0x1d]]);
        let block = u64::from(le32(&h, 0x20));
        if !(36..=MAX_PFS_BLOCK).contains(&block) {
            return Err(InstallError::Corrupt("PFS block size".into()));
        }
        let count = usize::try_from(le64(&h, 0x30))
            .map_err(|_| InstallError::Corrupt("PFS inode count".into()))?;
        if count == 0 || count > MAX_PFS_INODES {
            return Err(InstallError::Corrupt("PFS inode count".into()));
        }
        let inode_blocks = le64(&h, 0x40);
        if inode_blocks > MAX_PFS_INODE_BLOCKS {
            return Err(InstallError::Corrupt("PFS inode table is too large".into()));
        }
        let signed = mode & 1 != 0;
        let size = if signed { 0x2C8 } else { 0xA8 };
        let mut inodes = Vec::with_capacity(count);
        let mut data = vec![0u8; block as usize];
        for i in 0..inode_blocks {
            let at = block
                .checked_mul(1 + i)
                .ok_or_else(|| InstallError::Corrupt("PFS inode offset".into()))?;
            img.read_at(at, &mut data)?;
            let take = count.saturating_sub(inodes.len());
            if take == 0 {
                break;
            }
            for raw in data.chunks_exact(size).take(take) {
                let mut direct = [0i32; 12];
                let mut indirect = [0i32; 5];
                for (k, d) in direct.iter_mut().enumerate() {
                    *d = lei32(
                        raw,
                        if signed {
                            0x64 + 36 * k + 32
                        } else {
                            0x64 + 4 * k
                        },
                    );
                }
                for (k, d) in indirect.iter_mut().enumerate() {
                    *d = lei32(
                        raw,
                        if signed {
                            0x214 + 36 * k + 32
                        } else {
                            0x94 + 4 * k
                        },
                    );
                }
                inodes.push(Inode {
                    size: le64(raw, 8),
                    blocks: le32(raw, 0x60),
                    direct,
                    indirect,
                });
            }
        }
        if inodes.len() < count {
            return Err(InstallError::Corrupt("PFS inode table is short".into()));
        }
        // A wrong key decrypts the inode table to noise: check the root directory looks real.
        let sane = inodes.first().is_some_and(|root| {
            root.blocks >= 1 && root.blocks < 1 << 20 && root.direct[0] > 0 && root.size < 1 << 40
        });
        if !sane {
            return Err(InstallError::Corrupt(
                "unreadable PFS inode table (wrong key?)".into(),
            ));
        }
        Ok(Pfs {
            block,
            signed,
            inodes,
        })
    }

    /// The data blocks of a file (LibOrbisPkg `PfsReader.LoadFile`).
    fn block_list(&self, img: &mut dyn ReadAt, ino: &Inode) -> Result<Vec<u64>> {
        let n = ino.blocks as usize;
        if n > MAX_PFS_FILE_BLOCKS {
            return Err(InstallError::Corrupt("PFS file has too many blocks".into()));
        }
        let block = |value: i32| -> Result<u64> {
            u64::try_from(value).map_err(|_| InstallError::Corrupt("PFS negative block".into()))
        };
        if n == 0 {
            return Ok(Vec::new());
        }
        if n <= 1 || ino.direct[1] == -1 {
            let first = block(ino.direct[0])?;
            return Ok((0..n as u64).map(|i| first.saturating_add(i)).collect());
        }
        if !self.signed {
            return Err(InstallError::Unsupported(
                "unsigned PFS with scattered blocks".into(),
            ));
        }
        let mut list: Vec<u64> = ino
            .direct
            .iter()
            .take(n.min(12))
            .map(|&value| block(value))
            .collect::<Result<_>>()?;
        let per = (self.block / 36) as usize;
        let entry = |img: &mut dyn ReadAt, block: i32, i: usize| -> Result<u64> {
            let at = u64::try_from(block)
                .map_err(|_| InstallError::Corrupt("PFS negative block".into()))?
                .checked_mul(self.block)
                .and_then(|at| at.checked_add(i as u64 * 36 + 32))
                .ok_or_else(|| InstallError::Corrupt("PFS block offset".into()))?;
            let mut b = [0u8; 4];
            img.read_at(at, &mut b)?;
            Ok(u64::from(u32::from_le_bytes(b)))
        };
        let mut remaining = n.saturating_sub(12);
        for i in 0..remaining.min(per) {
            list.push(entry(img, ino.indirect[0], i)?);
        }
        remaining = remaining.saturating_sub(per);
        let mut j = 0;
        while j * per < remaining {
            let table = entry(img, ino.indirect[1], j)? as i32;
            for i in 0..per.min(remaining - j * per) {
                list.push(entry(img, table, i)?);
            }
            j += 1;
        }
        Ok(list)
    }

    /// Every file below inode `ino` as (path, inode).
    fn walk(
        &self,
        img: &mut dyn ReadAt,
        ino: usize,
        path: &str,
        out: &mut Vec<(String, Inode)>,
    ) -> Result<()> {
        self.walk_at(img, ino, path, out, 0)
    }

    fn walk_at(
        &self,
        img: &mut dyn ReadAt,
        ino: usize,
        path: &str,
        out: &mut Vec<(String, Inode)>,
        depth: usize,
    ) -> Result<()> {
        if depth > MAX_PFS_DEPTH {
            return Err(InstallError::Corrupt(
                "PFS folders are nested too deeply".into(),
            ));
        }
        let node = self
            .inodes
            .get(ino)
            .ok_or_else(|| InstallError::Corrupt("inode".into()))?
            .clone();
        let mut dirs = Vec::new();
        let mut data = vec![0u8; self.block as usize];
        let start = u64::try_from(node.direct[0])
            .map_err(|_| InstallError::Corrupt("PFS negative folder block".into()))?;
        let end = start
            .checked_add(u64::from(node.blocks))
            .ok_or_else(|| InstallError::Corrupt("PFS folder blocks".into()))?;
        for b in start..end {
            let at = self
                .block
                .checked_mul(b)
                .ok_or_else(|| InstallError::Corrupt("PFS folder offset".into()))?;
            img.read_at(at, &mut data)?;
            let mut o = 0usize;
            while o.checked_add(16).is_some_and(|end| end <= data.len()) {
                let (number, kind, len, ent) = (
                    le32(&data, o),
                    lei32(&data, o + 4),
                    le32(&data, o + 8) as usize,
                    le32(&data, o + 12) as usize,
                );
                let Some(name_start) = o.checked_add(16) else {
                    break;
                };
                let Some(name_end) = name_start.checked_add(len) else {
                    break;
                };
                if ent < 16 || name_end > data.len() {
                    break;
                }
                if len > MAX_PFS_NAME_BYTES
                    || path.len().saturating_add(len).saturating_add(1) > MAX_PFS_PATH_BYTES
                {
                    return Err(InstallError::Corrupt("PFS name or path is too long".into()));
                }
                let name = String::from_utf8_lossy(&data[name_start..name_end]).into_owned();
                let full = format!("{path}/{name}");
                match kind {
                    2 => {
                        if out.len() >= MAX_PFS_ENTRIES {
                            return Err(InstallError::Corrupt("too many PFS entries".into()));
                        }
                        let number = usize::try_from(number)
                            .map_err(|_| InstallError::Corrupt("PFS file inode".into()))?;
                        let inode = self
                            .inodes
                            .get(number)
                            .ok_or_else(|| InstallError::Corrupt("PFS file inode".into()))?;
                        out.push((full, inode.clone()));
                    }
                    3 => {
                        if dirs.len() + out.len() >= MAX_PFS_ENTRIES {
                            return Err(InstallError::Corrupt("too many PFS folders".into()));
                        }
                        dirs.push((number, full));
                    }
                    // Symlinks and unknown entry kinds are never extracted.
                    _ => {}
                }
                let Some(next) = o.checked_add(ent) else {
                    break;
                };
                o = next;
            }
        }
        for (number, sub) in dirs {
            let ino = usize::try_from(number)
                .map_err(|_| InstallError::Corrupt("PFS folder inode".into()))?;
            self.walk_at(img, ino, &sub, out, depth + 1)?;
        }
        Ok(())
    }
}

// --- Install ---

/// Progress of an install: bytes written of the total, and the file being written.
pub trait Progress {
    /// Returns false to cancel.
    fn report(&mut self, done: u64, total: u64, file: &str) -> bool;
}

impl<F: FnMut(u64, u64, &str) -> bool> Progress for F {
    fn report(&mut self, done: u64, total: u64, file: &str) -> bool {
        self(done, total, file)
    }
}

/// Where a PKG installs: a game into `games_dir/<TITLE_ID>`, an add-on into
/// `games_dir/addcont/<TITLE_ID>/<label>`. The title id and label are checked again here, so a
/// hand-built `PkgInfo` cannot choose a path outside `games_dir`.
pub fn target_dir(info: &PkgInfo, games_dir: &Path) -> Result<PathBuf> {
    if !valid_title_id(&info.title_id) {
        return Err(InstallError::Corrupt(format!(
            "invalid title id {:?}",
            info.title_id
        )));
    }
    if !valid_label(&info.label) {
        return Err(InstallError::Corrupt(format!(
            "invalid add-on label {:?}",
            info.label
        )));
    }
    Ok(if info.is_patch() {
        games_dir.join(format!("{}-UPDATE", info.title_id))
    } else if info.is_game() {
        games_dir.join(&info.title_id)
    } else {
        games_dir
            .join("addcont")
            .join(&info.title_id)
            .join(&info.label)
    })
}

fn is_link(metadata: &fs::Metadata) -> bool {
    #[cfg(windows)]
    {
        use std::os::windows::fs::MetadataExt;
        if metadata.file_attributes() & 0x400 != 0 {
            return true;
        }
    }
    metadata.file_type().is_symlink()
}

/// Creates `target` below the canonical `root` one component at a time, refusing a symlink or
/// reparse point before the next component is created. Nothing is created outside `root`.
fn create_dir_beneath(root: &Path, target: &Path) -> Result<()> {
    let relative = target.strip_prefix(root).map_err(|_| {
        InstallError::Unsupported(format!("{} leaves the install folder", target.display()))
    })?;
    let mut current = root.to_path_buf();
    for component in relative.components() {
        let Component::Normal(part) = component else {
            return Err(InstallError::Corrupt(format!(
                "{} is not a plain folder path",
                target.display()
            )));
        };
        current.push(part);
        let metadata = match fs::symlink_metadata(&current) {
            Ok(metadata) => metadata,
            Err(error) if error.kind() == std::io::ErrorKind::NotFound => {
                match fs::create_dir(&current) {
                    Ok(()) => {}
                    Err(create) if create.kind() == std::io::ErrorKind::AlreadyExists => {}
                    Err(create) => return Err(create.into()),
                }
                fs::symlink_metadata(&current)?
            }
            Err(error) => return Err(error.into()),
        };
        if is_link(&metadata) || !metadata.is_dir() {
            return Err(InstallError::Corrupt(format!(
                "{} is a linked or non-directory path",
                current.display()
            )));
        }
    }
    Ok(())
}

/// `target_dir` plus creating it and resolving it, refusing a target that leaves the canonical
/// install root (a symlink/junction in the way). `games_dir` must already exist and be canonical.
pub fn prepare_target(info: &PkgInfo, games_dir: &Path) -> Result<PathBuf> {
    let target = target_dir(info, games_dir)?;
    create_dir_beneath(games_dir, &target)?;
    let resolved = fs::canonicalize(&target)?;
    if !resolved.starts_with(games_dir) {
        return Err(InstallError::Unsupported(
            "install target leaves the install folder".into(),
        ));
    }
    Ok(resolved)
}

/// Creates the parent of `out` one component at a time and refuses a link before descending.
/// The final file itself is opened with `create_new`, so a symlink planted at its name is not
/// followed.
///
/// A same-user process that can swap a parent after this check can still race the final write;
/// that is deliberately out of scope: such a process can already write anywhere the user can.
/// Handle-based extraction (`openat`/`RESOLVE_BENEATH` or Windows handle-relative creation) would
/// be required to close it.
fn ensure_parent(root: &Path, out: &Path) -> Result<()> {
    let parent = out
        .parent()
        .ok_or_else(|| InstallError::Corrupt("entry has no parent folder".into()))?;
    create_dir_beneath(root, parent)?;
    let resolved = fs::canonicalize(parent)?;
    if !resolved.starts_with(root) {
        return Err(InstallError::Corrupt(format!(
            "{} leaves the install folder",
            out.display()
        )));
    }
    Ok(())
}

/// Writes a whole file, replacing an existing one but never following a symlink at its name.
fn write_file_new(path: &Path, data: &[u8]) -> Result<()> {
    let mut options = OpenOptions::new();
    options.write(true).create_new(true);
    match options.open(path) {
        Ok(mut file) => {
            file.write_all(data)?;
            Ok(())
        }
        Err(error) if error.kind() == std::io::ErrorKind::AlreadyExists => {
            // remove_file removes a link itself, never its target; create_new then refuses a
            // link swapped back in between these two calls.
            fs::remove_file(path)?;
            let mut file = OpenOptions::new().write(true).create_new(true).open(path)?;
            file.write_all(data)?;
            Ok(())
        }
        Err(error) => Err(error.into()),
    }
}

/// Installs `pkg` into `target`: the PFS files (`uroot/` at the top) and the plain `sce_sys`
/// entries. Returns the number of bytes written.
pub fn install(pkg: &Path, target: &Path, progress: &mut dyn Progress) -> Result<u64> {
    let info = read_info(pkg)?;
    match install_pfs(pkg, &info, target, progress) {
        Err(InstallError::Corrupt(why)) if !info.is_game() => {
            // Add-ons whose PFS key is not the fake passcode's: an entitlement-only pack needs just
            // its folder (named after the label) and the plain sce_sys entries.
            if std::env::var_os("SP_PKG_DEBUG").is_some() {
                eprintln!("add-on PFS not readable ({why}): installing the entitlement only");
            }
            fs::create_dir_all(target)?;
            // An entitlement-only add-on still writes its plain sce_sys files: report those bytes
            // so the CLI does not say "done: 0 bytes" after a successful install.
            Ok(write_sce_sys(pkg, &info, target)?)
        }
        other => other,
    }
}

fn install_pfs(
    pkg: &Path,
    info: &PkgInfo,
    target: &Path,
    progress: &mut dyn Progress,
) -> Result<u64> {
    let file = File::open(pkg)?;
    // The outer PFS: its superblock (seed at 0x370) is never encrypted.
    let mut outer = OuterImage {
        file,
        base: info.pfs_offset,
        xts: None,
        start: 0,
        cache_at: u64::MAX,
        cache: Vec::new(),
    };
    let mut seed = [0u8; 16];
    outer.read_at(0x370, &mut seed)?;
    let mut sb = [0u8; 0x40];
    outer.read_at(0, &mut sb)?;
    let block = u64::from(le32(&sb, 0x20));
    let encrypted = u16::from_le_bytes([sb[0x1c], sb[0x1d]]) & 4 != 0;
    if encrypted {
        let (tweak, data) = xts_keys(
            &ekpfs(&info.content_id),
            &seed,
            info.pfs_flags & (1 << 61) != 0,
        );
        outer.xts = Some(Xts {
            tweak: Aes128::new(GenericArray::from_slice(&tweak)),
            data: Aes128::new(GenericArray::from_slice(&data)),
        });
        outer.start = block / XTS_SECTOR;
        outer.cache.clear();
        outer.cache_at = u64::MAX;
    }
    let debug = std::env::var_os("SP_PKG_DEBUG").is_some();
    let outer_pfs = Pfs::read(&mut outer)?;
    if debug {
        eprintln!(
            "outer: block {:#x} signed {} inodes {} root {:?}",
            outer_pfs.block,
            outer_pfs.signed,
            outer_pfs.inodes.len(),
            outer_pfs.inodes.first()
        );
    }
    let mut files = Vec::new();
    outer_pfs.walk(&mut outer, 0, "", &mut files)?;
    if debug {
        for (p, i) in &files {
            eprintln!(
                "outer file {p} size {} blocks {} db {:?}",
                i.size,
                i.blocks,
                &i.direct[..3]
            );
        }
    }
    let image = files
        .iter()
        .find(|(p, _)| p == "/uroot/pfs_image.dat")
        .map(|(_, i)| i.clone())
        .ok_or_else(|| InstallError::Corrupt("no pfs_image.dat (wrong passcode?)".into()))?;
    let list = outer_pfs.block_list(&mut outer, &image)?;
    let blocks = Blocks {
        base: &mut outer,
        block: outer_pfs.block,
        list,
    };
    let mut inner_img = Pfsc::new(blocks)?;
    let inner = Pfs::read(&mut inner_img)?;
    let mut entries = Vec::new();
    inner.walk(&mut inner_img, 0, "", &mut entries)?;
    // Development: SP_PKG_ONLY=<text> extracts only the files whose path contains it (the
    // language packs of another region's dump, say).
    let only = std::env::var("SP_PKG_ONLY").ok().filter(|s| !s.is_empty());
    let entries: Vec<_> = entries
        .into_iter()
        .filter(|(p, _)| {
            p.starts_with("/uroot/") && only.as_ref().is_none_or(|o| p.contains(o.as_str()))
        })
        .collect();
    let total = entries
        .iter()
        .fold(0u64, |sum, (_, inode)| sum.saturating_add(inode.size));
    let mut done = 0u64;
    let mut buf = vec![0u8; 0x10000];
    for (path, node) in &entries {
        let relative = path
            .strip_prefix("/uroot/")
            .ok_or_else(|| InstallError::Corrupt(format!("unexpected PFS path {path:?}")))?;
        let relative = safe_entry_path(relative).map_err(InstallError::Corrupt)?;
        let relative_text = relative.to_string_lossy().into_owned();
        let out = target.join(&relative);
        ensure_parent(target, &out)?;
        let list = inner.block_list(&mut inner_img, node)?;
        let mut reader = Blocks {
            base: &mut inner_img,
            block: inner.block,
            list,
        };
        let part = out.with_extension("part~");
        ensure_parent(target, &part)?;
        let _ = fs::remove_file(&part);
        let mut w = std::io::BufWriter::new(
            OpenOptions::new()
                .write(true)
                .create_new(true)
                .open(&part)?,
        );
        let mut written = 0u64;
        while written < node.size {
            let n = (node.size - written).min(buf.len() as u64) as usize;
            if let Err(error) = reader.read_at(written, &mut buf[..n]) {
                if only.is_none() {
                    return Err(error);
                }
                // Development filter: a file that cannot be read (a truncated PKG) is skipped.
                eprintln!("skipped {relative_text}: {error}");
                done += node.size - written;
                written = u64::MAX;
                break;
            }
            w.write_all(&buf[..n])?;
            written += n as u64;
            done += n as u64;
            if !progress.report(done, total, &relative_text) {
                drop(w);
                let _ = fs::remove_file(&part);
                return Err(InstallError::Cancelled);
            }
        }
        w.flush()?;
        drop(w);
        if written == u64::MAX {
            let _ = fs::remove_file(&part);
            continue;
        }
        ensure_parent(target, &out)?;
        fs::rename(&part, &out)?;
    }
    let sce_sys = write_sce_sys(pkg, info, target)?;
    Ok(done + sce_sys)
}

/// The plain (unencrypted) named entries: param.sfo, icons, trophies, changeinfo...
/// Returns the bytes written.
fn write_sce_sys(pkg: &Path, info: &PkgInfo, target: &Path) -> Result<u64> {
    let mut f = File::open(pkg)?;
    let sys = target.join("sce_sys");
    let mut written = 0u64;
    for e in &info.entries {
        let Some(name) = &e.name else { continue };
        if e.flags1 & 0x8000_0000 != 0 {
            continue; // encrypted (licenses)
        }
        let relative = safe_entry_path(name).map_err(InstallError::Corrupt)?;
        let out = sys.join(&relative);
        ensure_parent(target, &out)?;
        if u64::from(e.size) > MAX_SCE_SYS_BYTES {
            return Err(InstallError::Corrupt(format!(
                "{} is too large for sce_sys",
                name
            )));
        }
        let mut data = vec![0u8; e.size as usize];
        f.seek(SeekFrom::Start(u64::from(e.offset)))?;
        f.read_exact(&mut data)?;
        write_file_new(&out, &data)?;
        written += data.len() as u64;
    }
    Ok(written)
}

#[cfg(test)]
mod tests {
    use super::*;

    /// A param.sfo with one UTF-8 key/value: CATEGORY = value.
    fn sfo(value: &str) -> Vec<u8> {
        let key = b"CATEGORY\0";
        let data = format!("{value}\0").into_bytes();
        let (keys, values) = (20 + 16, 20 + 16 + key.len());
        let mut out = b"\0PSF".to_vec();
        out.extend(1u32.to_le_bytes().map(|_| 0)); // version (unused)
        out.extend((keys as u32).to_le_bytes());
        out.extend((values as u32).to_le_bytes());
        out.extend(1u32.to_le_bytes());
        out.extend(0u16.to_le_bytes()); // key offset
        out.extend(0x0204u16.to_le_bytes()); // utf-8
        out.extend((data.len() as u32).to_le_bytes());
        out.extend((data.len() as u32).to_le_bytes());
        out.extend(0u32.to_le_bytes()); // data offset
        out.extend(key);
        out.extend(data);
        out
    }

    /// A minimal PKG header with `content_id` and no entries.
    fn header(content_id: &[u8]) -> Vec<u8> {
        let mut head = vec![0u8; 0x1000];
        head[..4].copy_from_slice(&PKG_MAGIC.to_be_bytes());
        head[0x18..0x1c].copy_from_slice(&0x1000u32.to_be_bytes());
        let id = &mut head[0x40..0x64];
        let n = content_id.len().min(id.len());
        id[..n].copy_from_slice(&content_id[..n]);
        head[0x74..0x78].copy_from_slice(&0x1Au32.to_be_bytes());
        head
    }

    fn pkg(dir: &tempfile::TempDir, name: &str, data: &[u8]) -> PathBuf {
        let path = dir.path().join(name);
        fs::write(&path, data).unwrap();
        path
    }

    fn info(title_id: &str, label: &str) -> PkgInfo {
        PkgInfo {
            content_id: format!("UP0002-{title_id}_00-{label}"),
            title_id: title_id.into(),
            label: label.into(),
            content_type: 0x1B,
            pfs_offset: 0,
            pfs_size: 0,
            pfs_flags: 0,
            category: "ac".into(),
            entries: Vec::new(),
        }
    }

    #[test]
    fn a_bad_content_id_is_an_error_not_a_panic() {
        let dir = tempfile::tempdir().unwrap();
        // Nine bytes of traversal in the title-id position.
        let traversal = b"UP0002-../../../_00-D3ULTIMATEEVIL00";
        assert_eq!(traversal.len(), 36);
        let path = pkg(&dir, "traversal.pkg", &header(traversal));
        assert!(matches!(read_info(&path), Err(InstallError::Corrupt(_))));

        // A multibyte character across byte 7: the old lossy string + [7..16] panicked.
        let mut id = *b"UP0002-CUSA00243_00-D3ULTIMATEEVIL00";
        id[7..10].copy_from_slice("€".as_bytes());
        let path = pkg(&dir, "multibyte.pkg", &header(&id));
        assert!(matches!(read_info(&path), Err(InstallError::Corrupt(_))));

        // A label with a path separator is rejected too.
        let path = pkg(
            &dir,
            "label.pkg",
            &header(b"UP0002-CUSA00243_00-../../../../../../"),
        );
        assert!(matches!(read_info(&path), Err(InstallError::Corrupt(_))));
    }

    #[test]
    fn traversal_entry_names_are_rejected() {
        let dir = tempfile::tempdir().unwrap();
        let mut data = header(b"UP0002-CUSA00243_00-D3ULTIMATEEVIL00");
        data[0x10..0x14].copy_from_slice(&2u32.to_be_bytes());
        let table = 0x1000usize;
        let names = table + 64;
        let blob = b"\0../evil\0";
        data.resize(names + blob.len(), 0);
        // ENTRY_NAMES points at the blob.
        data[table..table + 4].copy_from_slice(&0x0200u32.to_be_bytes());
        data[table + 16..table + 20].copy_from_slice(&(names as u32).to_be_bytes());
        data[table + 20..table + 24].copy_from_slice(&(blob.len() as u32).to_be_bytes());
        // One file entry, name offset 1 (the `../evil` after the leading NUL).
        let file = table + 32;
        data[file..file + 4].copy_from_slice(&0x1000u32.to_be_bytes());
        data[file + 4..file + 8].copy_from_slice(&1u32.to_be_bytes());
        data[names..names + blob.len()].copy_from_slice(blob);
        let path = pkg(&dir, "name.pkg", &data);
        assert!(matches!(read_info(&path), Err(InstallError::Corrupt(_))));
    }

    #[test]
    fn target_folder_names_are_validated() {
        let games = Path::new("/games");
        assert!(target_dir(&info("CUSA18683", "EXTREMEVSMBON000"), games).is_ok());
        assert!(target_dir(&info("../../x..", "EXTREMEVSMBON000"), games).is_err());
        assert!(target_dir(&info("CUSA18683", "../OUTSIDE"), games).is_err());
        assert!(target_dir(&info("CUSA18683", "short"), games).is_err());
    }

    #[test]
    fn archive_names_are_confined_and_windows_names_refused() {
        for bad in [
            "../x", "/abs", "a\\b", "C:\\x", "C:x", "CON", "aux.txt", "x.", "x ", "a\0b",
        ] {
            assert!(safe_entry_path(bad).is_err(), "{bad:?}");
        }
        assert_eq!(
            safe_entry_path("sce_sys/param.sfo").unwrap(),
            Path::new("sce_sys/param.sfo")
        );
    }

    #[cfg(unix)]
    #[test]
    fn a_symlinked_parent_or_destination_is_refused() {
        use std::os::unix::fs::symlink;
        let dir = tempfile::tempdir().unwrap();
        let outside_dir = tempfile::tempdir().unwrap();
        let root = fs::canonicalize(dir.path()).unwrap();
        let outside = outside_dir.path();
        symlink(outside, root.join("sub")).unwrap();
        assert!(ensure_parent(&root, &root.join("sub/new/file")).is_err());
        assert!(!outside.join("new").exists());
        assert!(!outside.join("file").exists());

        let target = root.join("file");
        let original = outside.join("original");
        fs::write(&original, b"original").unwrap();
        symlink(&original, &target).unwrap();
        write_file_new(&target, b"new").unwrap();
        assert_eq!(fs::read(&original).unwrap(), b"original");
        assert_eq!(fs::read(&target).unwrap(), b"new");
        assert!(!fs::symlink_metadata(&target)
            .unwrap()
            .file_type()
            .is_symlink());
    }

    #[cfg(unix)]
    #[test]
    fn a_symlinked_target_folder_is_refused() {
        use std::os::unix::fs::symlink;
        let dir = tempfile::tempdir().unwrap();
        let games = dir.path().join("games");
        let outside = dir.path().join("outside");
        fs::create_dir_all(&games).unwrap();
        fs::create_dir_all(&outside).unwrap();
        symlink(&outside, games.join("addcont")).unwrap();
        let games = fs::canonicalize(&games).unwrap();
        assert!(prepare_target(&info("CUSA18683", "EXTREMEVSMBON000"), &games).is_err());
        assert!(!outside.join("CUSA18683").exists());
    }

    struct Bytes(Vec<u8>);

    impl ReadAt for Bytes {
        fn read_at(&mut self, offset: u64, buf: &mut [u8]) -> Result<()> {
            let start =
                usize::try_from(offset).map_err(|_| InstallError::Corrupt("offset".into()))?;
            let end = start
                .checked_add(buf.len())
                .ok_or_else(|| InstallError::Corrupt("offset".into()))?;
            let data = self
                .0
                .get(start..end)
                .ok_or_else(|| InstallError::Corrupt("short image".into()))?;
            buf.copy_from_slice(data);
            Ok(())
        }
    }

    #[test]
    fn random_pkg_headers_and_pfs_structures_do_not_panic() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("fuzz.pkg");
        let mut seed = 0x1234_5678_9abc_def0u64;
        let mut next = || {
            seed ^= seed << 13;
            seed ^= seed >> 7;
            seed ^= seed << 17;
            seed
        };
        for round in 0..300 {
            let mut head = vec![0u8; 0x1000];
            for byte in &mut head {
                *byte = next() as u8;
            }
            if round % 3 == 0 {
                head[..4].copy_from_slice(&PKG_MAGIC.to_be_bytes());
                head[0x10..0x14].copy_from_slice(&(next() as u32 % 64).to_be_bytes());
                head[0x18..0x1c].copy_from_slice(&0x1000u32.to_be_bytes());
            }
            fs::write(&path, &head).unwrap();
            let _ = read_info(&path);

            // A PFS-like superblock with random counts and block sizes.
            let mut image = vec![0u8; 0x2000];
            for byte in &mut image {
                *byte = next() as u8;
            }
            image[..8].copy_from_slice(&1u64.to_le_bytes());
            image[8..16].copy_from_slice(&(PFS_MAGIC as u64).to_le_bytes());
            let block = if round % 2 == 0 {
                0x1000u32
            } else {
                (next() as u32).min(MAX_PFS_BLOCK as u32 + 1)
            };
            image[0x20..0x24].copy_from_slice(&block.to_le_bytes());
            image[0x30..0x38].copy_from_slice(&(next() % 64).to_le_bytes());
            image[0x40..0x48].copy_from_slice(&(next() % 4).to_le_bytes());
            let _ = Pfs::read(&mut Bytes(image.clone()));

            // A PFSC header with a valid block size and random map geometry.
            image[..4].copy_from_slice(&PFSC_MAGIC.to_le_bytes());
            image[12..16].copy_from_slice(&0x10000i32.to_le_bytes());
            image[16..24].copy_from_slice(&0x10000u64.to_le_bytes());
            image[24..32].copy_from_slice(&(next() % 0x2000).to_le_bytes());
            image[40..48].copy_from_slice(&(next() % 0x200000).to_le_bytes());
            let _ = Pfsc::new(Bytes(image));
        }
    }

    #[test]
    fn pfs_symlink_entries_are_not_extracted() {
        let block = 0x1000u64;
        let mut image = vec![0u8; (block * 2) as usize];
        let dir_at = block as usize;
        let mut put = |o: usize, number: u32, kind: i32, name: &[u8]| {
            let ent = 0x20usize;
            image[dir_at + o..dir_at + o + 4].copy_from_slice(&number.to_le_bytes());
            image[dir_at + o + 4..dir_at + o + 8].copy_from_slice(&kind.to_le_bytes());
            image[dir_at + o + 8..dir_at + o + 12]
                .copy_from_slice(&(name.len() as u32).to_le_bytes());
            image[dir_at + o + 12..dir_at + o + 16].copy_from_slice(&(ent as u32).to_le_bytes());
            image[dir_at + o + 16..dir_at + o + 16 + name.len()].copy_from_slice(name);
        };
        put(0, 1, 1, b"link");
        put(0x20, 2, 2, b"file");
        let inode = |blocks: u32, first: i32| Inode {
            size: 0,
            blocks,
            direct: [first, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1],
            indirect: [-1; 5],
        };
        let pfs = Pfs {
            block,
            signed: false,
            inodes: vec![inode(1, 1), inode(0, 0), inode(0, 2)],
        };
        let mut out = Vec::new();
        pfs.walk(&mut Bytes(image), 0, "", &mut out).unwrap();
        assert_eq!(out.len(), 1);
        assert_eq!(out[0].0, "/file");
    }

    #[test]
    fn param_sfo_category_tells_patches_apart() {
        assert_eq!(sfo_category(&sfo("gp")), "gp");
        assert_eq!(sfo_category(&sfo("gd")), "gd");
        assert_eq!(sfo_category(b"not a sfo at all"), "");
        let mut info = PkgInfo {
            content_id: "UP0002-CUSA00243_00-D3ULTIMATEEVIL00".into(),
            title_id: "CUSA00243".into(),
            label: "D3ULTIMATEEVIL00".into(),
            content_type: 0x1A,
            pfs_offset: 0,
            pfs_size: 0,
            pfs_flags: 0,
            category: "gp".into(),
            entries: Vec::new(),
        };
        let games = Path::new("/games");
        assert!(info.is_patch() && info.is_game());
        assert_eq!(
            target_dir(&info, games).unwrap(),
            games.join("CUSA00243-UPDATE")
        );
        info.category = "gd".into();
        assert!(!info.is_patch());
        assert_eq!(target_dir(&info, games).unwrap(), games.join("CUSA00243"));
    }

    #[test]
    fn xts_tweak_doubling_carries() {
        // A sector of zeros decrypts deterministically with any key; just exercise the path.
        let xts = Xts {
            tweak: Aes128::new(GenericArray::from_slice(&[1u8; 16])),
            data: Aes128::new(GenericArray::from_slice(&[2u8; 16])),
        };
        let mut a = vec![0u8; 0x1000];
        let mut b = vec![0u8; 0x1000];
        xts.decrypt_sector(16, &mut a);
        xts.decrypt_sector(17, &mut b);
        assert_ne!(a, b);
    }

    #[test]
    fn ekpfs_depends_on_content_id() {
        assert_ne!(
            ekpfs("UP0002-CUSA00242_00-DIABLO3PS4000001"),
            ekpfs("UP0002-CUSA00242_00-DIABLO3PS4000002")
        );
    }
}
