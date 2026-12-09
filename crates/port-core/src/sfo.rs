//! Reader for the PS4 `param.sfo` metadata file (the subset the ported steps need; the same
//! parser serves `game_profiles`, `content_profile` and `game_update`).

use std::fs::File;
use std::io::{self, Read};
use std::path::Path;

use indexmap::IndexMap;
use thiserror::Error;

/// A `param.sfo` is a few KiB; whatever lies beyond this under that name is not one.
pub const SFO_LIMIT: usize = 1 << 20;

const HEADER_LEN: usize = 20;
const ENTRY_LEN: usize = 16;
const FMT_INT: u16 = 0x404;

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum SfoValue {
    Int(u32),
    Text(String),
}

#[derive(Debug, Error)]
pub enum SfoError {
    #[error("param.sfo is empty (0 bytes): the game files are incomplete")]
    Empty,
    #[error("bad SFO signature")]
    BadSignature,
    #[error("bad SFO: truncated")]
    Truncated,
    /// A field outside the file, with the offsets `prepare.span` reports (Python's message).
    #[error("out of bounds: {offset:#x}+{size:#x} / {length:#x}")]
    OutOfBounds {
        offset: usize,
        size: usize,
        length: usize,
    },
    #[error("bad SFO: {0}")]
    Bad(String),
}

impl SfoError {
    /// The message `prepare.sfo` raises for this data (the harness compares failure classes).
    pub fn python_message(&self) -> String {
        self.to_string()
    }
}

#[derive(Debug, Clone, Default)]
pub struct Sfo {
    values: IndexMap<String, SfoValue>,
}

impl Sfo {
    pub fn get(&self, key: &str) -> Option<&SfoValue> {
        self.values.get(key)
    }

    pub fn text(&self, key: &str) -> Option<&str> {
        match self.values.get(key) {
            Some(SfoValue::Text(text)) => Some(text),
            _ => None,
        }
    }

    pub fn int(&self, key: &str) -> Option<u32> {
        match self.values.get(key) {
            Some(SfoValue::Int(value)) => Some(*value),
            _ => None,
        }
    }

    pub fn iter(&self) -> impl Iterator<Item = (&String, &SfoValue)> {
        self.values.iter()
    }
}

fn span(data: &[u8], offset: usize, size: usize) -> Result<&[u8], SfoError> {
    let end = offset.checked_add(size).ok_or(SfoError::Truncated)?;
    data.get(offset..end).ok_or(SfoError::Truncated)
}

fn u16_at(data: &[u8], offset: usize) -> Result<u16, SfoError> {
    let bytes: [u8; 2] = span(data, offset, 2)?
        .try_into()
        .map_err(|_| SfoError::Truncated)?;
    Ok(u16::from_le_bytes(bytes))
}

fn u32_at(data: &[u8], offset: usize) -> Result<u32, SfoError> {
    let bytes: [u8; 4] = span(data, offset, 4)?
        .try_into()
        .map_err(|_| SfoError::Truncated)?;
    Ok(u32::from_le_bytes(bytes))
}

/// `prepare.sfo(data)`: the file's values in file order.
pub fn parse(data: &[u8]) -> Result<Sfo, SfoError> {
    if data.is_empty() {
        return Err(SfoError::Empty);
    }
    if span(data, 0, HEADER_LEN)?.get(..4) != Some(b"\0PSF") {
        return Err(SfoError::BadSignature);
    }
    let keys = u32_at(data, 8)? as usize;
    let values_offset = u32_at(data, 12)? as usize;
    let count = u32_at(data, 16)? as usize;
    // The entry table is 16 bytes per entry after the 20-byte header. Validate the count against
    // the bytes that are actually there before reserving room for it: a 20-byte file with
    // `count = 0xffffffff` must fail like Python, not try a 77 GB allocation.
    let entries = data.len().saturating_sub(HEADER_LEN) / ENTRY_LEN;
    if count > entries {
        return Err(SfoError::OutOfBounds {
            offset: HEADER_LEN + entries * ENTRY_LEN,
            size: ENTRY_LEN,
            length: data.len(),
        });
    }
    let mut values = IndexMap::with_capacity(count);
    for index in 0..count {
        let entry = HEADER_LEN + index * ENTRY_LEN;
        let key_offset = u16_at(data, entry)? as usize;
        let format = u16_at(data, entry + 2)?;
        let size = u32_at(data, entry + 4)? as usize;
        let _capacity = u32_at(data, entry + 8)?;
        let value_offset = u32_at(data, entry + 12)? as usize;
        let key_start = keys.checked_add(key_offset).ok_or(SfoError::Truncated)?;
        let tail = data.get(key_start..).ok_or(SfoError::Truncated)?;
        let end = tail
            .iter()
            .position(|byte| *byte == 0)
            .ok_or(SfoError::Truncated)?;
        let key = std::str::from_utf8(&tail[..end])
            .map_err(|error| SfoError::Bad(format!("bad key: {error}")))?
            .to_string();
        let value = span(data, values_offset + value_offset, size)?;
        let value = if format == FMT_INT {
            SfoValue::Int(u32_at(value, 0)?)
        } else {
            let without_nuls = value
                .iter()
                .rposition(|byte| *byte != 0)
                .map_or(&[][..], |last| &value[..=last]);
            SfoValue::Text(String::from_utf8_lossy(without_nuls).into_owned())
        };
        values.insert(key, value);
    }
    Ok(Sfo { values })
}

/// `prepare.load_sfo(path)`: at most [`SFO_LIMIT`] bytes.
pub fn load(path: &Path) -> io::Result<Result<Sfo, SfoError>> {
    let mut data = Vec::new();
    File::open(path)?
        .take(SFO_LIMIT as u64)
        .read_to_end(&mut data)?;
    Ok(parse(&data))
}

/// The values of a game folder's `sce_sys/param.sfo`, or `{}` when it cannot be read
/// (`patches.game_sfo`/`game_profiles.sfo_values`).
pub fn game_sfo(game: &Path) -> Sfo {
    match load(&crate::game_files::file(game, "sce_sys/param.sfo")) {
        Ok(Ok(sfo)) => sfo,
        _ => Sfo::default(),
    }
}

/// A minimal SFO with `TITLE_ID=CUSA18758` and `USER_DEFINED_PARAM_1=7`, shared with the step
/// tests.
#[cfg(test)]
pub(crate) fn sample_sfo() -> Vec<u8> {
    let keys = b"TITLE_ID\0USER_DEFINED_PARAM_1\0";
    let text = b"CUSA18758\0";
    let number = 7u32.to_le_bytes();
    let key_start = 20 + 2 * 16;
    let value_start = key_start + keys.len();
    let mut out = Vec::new();
    out.extend_from_slice(b"\0PSF");
    out.extend_from_slice(&0x101u32.to_le_bytes());
    out.extend_from_slice(&(key_start as u32).to_le_bytes());
    out.extend_from_slice(&(value_start as u32).to_le_bytes());
    out.extend_from_slice(&2u32.to_le_bytes());
    let mut entry = |key: u16, format: u16, size: u32, offset: u32| {
        out.extend_from_slice(&key.to_le_bytes());
        out.extend_from_slice(&format.to_le_bytes());
        out.extend_from_slice(&size.to_le_bytes());
        out.extend_from_slice(&size.to_le_bytes());
        out.extend_from_slice(&offset.to_le_bytes());
    };
    entry(0, 0x204, text.len() as u32, 0);
    entry(9, FMT_INT, 4, text.len() as u32);
    out.extend_from_slice(keys);
    out.extend_from_slice(text);
    out.extend_from_slice(&number);
    out
}

#[cfg(test)]
#[allow(clippy::unwrap_used)]
mod tests {
    use super::*;

    #[test]
    fn parses_text_and_int() {
        let sfo = parse(&sample_sfo()).unwrap();
        assert_eq!(sfo.text("TITLE_ID"), Some("CUSA18758"));
        assert_eq!(sfo.int("USER_DEFINED_PARAM_1"), Some(7));
        assert_eq!(sfo.int("TITLE_ID"), None);
    }

    #[test]
    fn a_huge_count_is_rejected_before_allocating() {
        // 20 bytes: the header claims 4294967295 entries, none of which exist.
        let mut data = Vec::new();
        data.extend_from_slice(b"\0PSF");
        data.extend_from_slice(&0x101u32.to_le_bytes());
        data.extend_from_slice(&(HEADER_LEN as u32).to_le_bytes());
        data.extend_from_slice(&(HEADER_LEN as u32).to_le_bytes());
        data.extend_from_slice(&u32::MAX.to_le_bytes());
        assert_eq!(data.len(), HEADER_LEN);
        let error = parse(&data).unwrap_err();
        assert_eq!(
            error.python_message(),
            "out of bounds: 0x14+0x10 / 0x14",
            "the Python span message, not an allocation"
        );
    }

    #[test]
    fn rejects_a_non_sfo() {
        assert!(matches!(parse(b""), Err(SfoError::Empty)));
        assert!(matches!(parse(b"nope"), Err(SfoError::Truncated)));
        let mut bad = sample_sfo();
        bad[1] = b'X';
        assert!(matches!(parse(&bad), Err(SfoError::BadSignature)));
    }
}
