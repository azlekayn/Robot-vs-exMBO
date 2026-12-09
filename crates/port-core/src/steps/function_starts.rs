//! `scripts/function_starts.py`: the start addresses of the game's functions, for red-zone
//! protection on Windows.
//!
//! The search tables of the `.eh_frame_hdr` sections (one in the eboot, one per linked module)
//! list every function; only starts inside an executable `PT_LOAD` segment are kept, translated
//! to image offsets with the module's linked base. Everything is user input, so the DWARF
//! encodings and every read are bounds-checked; no value is trusted.
//!
//! Writes `<out>/functions.bin`: `BBFUNC01`, `u64` count, then that many `u64` offsets.

use std::ffi::OsString;
use std::fs;
use std::path::{Path, PathBuf};

use crate::error::{Error, Result};
use crate::self_format::{parse_self, ProgramHeader};
use crate::steps::game_profiles::module_path;

pub const STEP: &str = "function-starts";

const PT_LOAD: u32 = 1;
const PT_GNU_EH_FRAME: u32 = 0x6474_e550;
/// `link_modules.DEFAULT_MODULES`, the Python default for `--modules`.
pub const DEFAULT_MODULES: [&str; 2] = ["libc.prx", "libSceFios2.prx"];

/// A DWARF EH pointer of the encodings found in `.eh_frame_hdr`: `(value, next position)`.
///
/// The arithmetic is done in `i128`, like Python's unbounded integers; the caller rejects values
/// that do not fit the `u64` the table stores.
fn read_encoded(
    data: &[u8],
    mut position: usize,
    encoding: u8,
    header_address: u64,
) -> Result<(i128, usize)> {
    let form = encoding & 0x0f;
    let (value, width) = match form {
        0x03 | 0x0b => {
            let bytes = data.get(position..position + 4).ok_or_else(|| {
                Error::message("unexpected end of the .eh_frame_hdr search table")
            })?;
            let mut raw = [0u8; 4];
            raw.copy_from_slice(bytes);
            let value = if form == 0x0b {
                i128::from(i32::from_le_bytes(raw))
            } else {
                i128::from(u32::from_le_bytes(raw))
            };
            (value, 4usize)
        }
        0x04 | 0x0c => {
            let bytes = data.get(position..position + 8).ok_or_else(|| {
                Error::message("unexpected end of the .eh_frame_hdr search table")
            })?;
            let mut raw = [0u8; 8];
            raw.copy_from_slice(bytes);
            let value = if form == 0x0c {
                i128::from(i64::from_le_bytes(raw))
            } else {
                i128::from(u64::from_le_bytes(raw))
            };
            (value, 8usize)
        }
        _ => {
            return Err(Error::message(format!(
                "unsupported .eh_frame_hdr encoding {encoding:#x}"
            )))
        }
    };
    position += width;
    let application = encoding & 0x70;
    let value = match application {
        0x10 => value + i128::from(header_address) + position as i128 - width as i128,
        0x30 => value + i128::from(header_address),
        0 => value,
        _ => {
            return Err(Error::message(format!(
                "unsupported .eh_frame_hdr application {encoding:#x}"
            )))
        }
    };
    Ok((value, position))
}

/// Image offsets of the functions in one module's `.eh_frame_hdr` table.
fn function_starts(elf: &[u8], ph: &[ProgramHeader], base: u64) -> Result<Vec<i128>> {
    let Some(header) = ph.iter().find(|p| p.type_ == PT_GNU_EH_FRAME) else {
        return Ok(Vec::new());
    };
    let start = usize::try_from(header.offset)
        .unwrap_or(usize::MAX)
        .min(elf.len());
    let end = usize::try_from(header.offset.saturating_add(header.filesz))
        .unwrap_or(usize::MAX)
        .min(elf.len());
    let data = if start <= end { &elf[start..end] } else { &[] };
    let Some(&[version, frame_encoding, count_encoding, table_encoding]) = data.get(..4) else {
        return Err(Error::message(
            "the .eh_frame_hdr section is shorter than its header",
        ));
    };
    if version != 1 || table_encoding == 0xff {
        return Err(Error::message("no .eh_frame_hdr search table"));
    }
    let address = header.vaddr;
    let mut position = 4usize;
    let (_, next) = read_encoded(data, position, frame_encoding, address)?;
    position = next;
    let (count, next) = read_encoded(data, position, count_encoding, address)?;
    position = next;
    // Every table row is two encoded values, so eight bytes is the smallest possible row.
    let count = if count < 0 {
        0
    } else {
        u64::try_from(count).unwrap_or(u64::MAX)
    };
    let available = (data.len().saturating_sub(position)) as u128;
    if u128::from(count) * 8 > available {
        return Err(Error::message(
            "unexpected end of the .eh_frame_hdr search table",
        ));
    }
    let executable: Vec<(i128, i128)> = ph
        .iter()
        .filter(|p| p.type_ == PT_LOAD && p.flags & 1 != 0)
        .map(|p| {
            (
                i128::from(p.vaddr),
                i128::from(p.vaddr) + i128::from(p.memsz),
            )
        })
        .collect();
    let mut starts = Vec::new();
    for _ in 0..count {
        let (function, next) = read_encoded(data, position, table_encoding, address)?;
        let (_, next) = read_encoded(data, next, table_encoding, address)?;
        position = next;
        if executable
            .iter()
            .any(|(low, high)| *low <= function && function < *high)
        {
            starts.push(i128::from(base) + function);
        }
    }
    Ok(starts)
}

/// Resolve one `--modules` name under the game folder. A name with a separator, `..`, or an
/// absolute/drive prefix could make the step parse any file as SELF/ELF; refuse it before the
/// file is touched, then require the resolved path to stay under the game folder.
fn module_file(game: &Path, name: &str) -> Result<PathBuf> {
    let path = Path::new(name);
    let plain = !name.is_empty()
        && name != "."
        && name != ".."
        && !path.is_absolute()
        && !name.contains('/')
        && !name.contains('\\')
        && !name.contains('\0')
        && !name.contains(':')
        && !crate::io::is_reserved_name(name);
    if !plain {
        return Err(Error::message(format!(
            "module name {name:?} is not a plain file name"
        )));
    }
    let candidate = module_path(game, name)
        .unwrap_or_else(|| crate::game_files::file(game, Path::new("sce_module").join(name)));
    let resolved = fs::canonicalize(&candidate)?;
    let mut inside = false;
    for layer in crate::game_files::layers(game) {
        if let Ok(root) = fs::canonicalize(layer) {
            if resolved.starts_with(&root) {
                inside = true;
                break;
            }
        }
    }
    if !inside {
        return Err(Error::message(format!(
            "module {name:?} is outside the game folder"
        )));
    }
    if !resolved.is_file() {
        return Err(Error::message(format!(
            "{} is not a file",
            resolved.display()
        )));
    }
    Ok(resolved)
}

/// `function_starts.main`: read the eboot and the linked modules, write `functions.bin`.
pub fn build(game: &Path, out: &Path, modules: &[String]) -> Result<u64> {
    let module_paths = modules
        .iter()
        .map(|name| module_file(game, name))
        .collect::<Result<Vec<_>>>()?;
    crate::io::ensure_dir(out)?;
    let eboot = crate::game_files::file(game, "eboot.bin");
    // The shared probe reader checks the 512 MiB cap before the read; `.eh_frame_hdr` parsing is
    // separately bounded.
    let parsed = parse_self(&crate::self_format::read_self(&eboot)?)?;
    let mut starts = function_starts(&parsed.elf, &parsed.ph, 0)?;
    let linked_path = out.join("boot-linked.bin");
    let linked = crate::boot_linked::read_file(&linked_path)
        .map_err(|error| Error::message(error.to_string()))?;
    let bases: Vec<u64> = linked.modules().iter().map(|row| row[0]).collect();
    if bases.len() != module_paths.len() {
        return Err(Error::message(format!(
            "{} linked modules, expected {}",
            bases.len(),
            module_paths.len()
        )));
    }
    for (path, base) in module_paths.iter().zip(bases) {
        let parsed = parse_self(&crate::self_format::read_self(path)?)?;
        starts.extend(function_starts(&parsed.elf, &parsed.ph, base)?);
    }
    let mut offsets = Vec::with_capacity(starts.len());
    for value in starts {
        offsets.push(u64::try_from(value).map_err(|_| {
            Error::message(format!(
                "function start {value} does not fit an image offset"
            ))
        })?);
    }
    offsets.sort_unstable();
    offsets.dedup();

    let mut image = Vec::with_capacity(8 + 8 + offsets.len() * 8);
    image.extend_from_slice(b"BBFUNC01");
    image.extend_from_slice(&(offsets.len() as u64).to_le_bytes());
    for offset in &offsets {
        image.extend_from_slice(&offset.to_le_bytes());
    }
    crate::link_boot::write_output(&out.join("functions.bin"), &image)
        .map_err(|error| Error::message(error.to_string()))?;
    Ok(offsets.len() as u64)
}

struct Args {
    game: PathBuf,
    out: PathBuf,
    modules: Vec<String>,
}

fn parse_args(args: &[OsString]) -> Result<Args> {
    let mut game = None;
    let mut out = None;
    let mut modules: Vec<String> = DEFAULT_MODULES
        .iter()
        .map(|name| name.to_string())
        .collect();
    let mut index = 0;
    while index < args.len() {
        let text = args[index].to_string_lossy();
        match text.as_ref() {
            "--out" => {
                index += 1;
                let Some(value) = args.get(index) else {
                    return Err(Error::usage("--out needs a directory"));
                };
                out = Some(PathBuf::from(value));
            }
            "--modules" => {
                index += 1;
                let mut list = Vec::new();
                while let Some(value) = args.get(index) {
                    let value = value.to_string_lossy();
                    if value.starts_with('-') && value != "-" {
                        break;
                    }
                    list.push(value.into_owned());
                    index += 1;
                }
                modules = list;
                continue;
            }
            other if other.starts_with('-') && other != "-" => {
                return Err(Error::usage(format!("unrecognized argument {other}")));
            }
            _ => {
                if game.is_some() {
                    return Err(Error::usage("only one game folder is read"));
                }
                game = Some(PathBuf::from(&args[index]));
            }
        }
        index += 1;
    }
    let Some(game) = game else {
        return Err(Error::usage("the game folder is required"));
    };
    let Some(out) = out else {
        return Err(Error::usage("--out is required"));
    };
    Ok(Args { game, out, modules })
}

pub fn run(args: &[OsString]) -> Result<()> {
    let args = parse_args(args)?;
    let count = build(&args.game, &args.out, &args.modules)?;
    println!("Functions: {count} starts for red-zone protection");
    Ok(())
}

pub fn usage() -> &'static str {
    "function-starts <game> --out <dir with boot-linked.bin> [--modules ...]"
}

#[cfg(test)]
#[allow(clippy::unwrap_used, clippy::expect_used)]
mod tests {
    use super::*;

    fn header(type_: u32, flags: u32, offset: u64, vaddr: u64, filesz: u64) -> ProgramHeader {
        ProgramHeader {
            type_,
            flags,
            offset,
            vaddr,
            paddr: 0,
            filesz,
            memsz: 0x1000,
            align: 0,
        }
    }

    #[test]
    fn read_encoded_applies_the_relative_bases() {
        // udata4 at offset 4: pcrel adds the header address and the position after the value.
        let data = [0u8; 64];
        let (value, next) = read_encoded(&data, 4, 0x13, 0x1000).unwrap();
        assert_eq!(value, 0x1004);
        assert_eq!(next, 8);
        // Absolute and datarel leave the value alone or add only the header address.
        let (value, next) = read_encoded(&data, 0, 0x03, 0x1000).unwrap();
        assert_eq!(value, 0);
        assert_eq!(next, 4);
        let (value, _) = read_encoded(&data, 0, 0x33, 0x1000).unwrap();
        assert_eq!(value, 0x1000);
    }

    #[test]
    fn rejects_unknown_encodings_and_truncated_tables() {
        let data = [0u8; 4];
        assert!(read_encoded(&data, 0, 0x22, 0).is_err());
        assert!(read_encoded(&data, 2, 0x03, 0).is_err());
        assert!(
            function_starts(&data, &[header(PT_GNU_EH_FRAME, 0, 0, 0, 4)], 0).is_err(),
            "four bytes cannot hold the table header"
        );
    }

    #[test]
    fn keeps_only_function_starts_in_executable_segments() {
        // version 1, no encodings on the frame/count values, udata4 table.
        let mut data = vec![1u8, 0x03, 0x03, 0x03];
        data.extend_from_slice(&0u32.to_le_bytes()); // frame pointer (unused)
        data.extend_from_slice(&3u32.to_le_bytes()); // three rows
        for start in [0x10u32, 0x1500, 0xff0] {
            data.extend_from_slice(&start.to_le_bytes());
            data.extend_from_slice(&0u32.to_le_bytes());
        }
        let length = data.len() as u64;
        let ph = [
            header(PT_LOAD, 1, 0, 0, 0x100),
            header(PT_GNU_EH_FRAME, 0, 0, 0, length),
        ];
        let starts = function_starts(&data, &ph, 0x4000_0000).unwrap();
        assert_eq!(starts, vec![0x4000_0010, 0x4000_0ff0]);
    }

    /// A minimal x86-64 ELF with one non-executable `PT_LOAD` and no `.eh_frame_hdr`.
    fn minimal_elf() -> Vec<u8> {
        let mut out = vec![0u8; 64 + 56];
        out[..4].copy_from_slice(&[0x7f, b'E', b'L', b'F']);
        out[4] = 2;
        out[5] = 1;
        out[6] = 1;
        out[16..18].copy_from_slice(&2u16.to_le_bytes());
        out[18..20].copy_from_slice(&62u16.to_le_bytes());
        out[20..24].copy_from_slice(&1u32.to_le_bytes());
        out[24..32].copy_from_slice(&0x1000u64.to_le_bytes());
        out[32..40].copy_from_slice(&64u64.to_le_bytes());
        out[52..54].copy_from_slice(&64u16.to_le_bytes());
        out[54..56].copy_from_slice(&56u16.to_le_bytes());
        out[56..58].copy_from_slice(&1u16.to_le_bytes());
        out[64..68].copy_from_slice(&1u32.to_le_bytes()); // PT_LOAD
        out[68..72].copy_from_slice(&4u32.to_le_bytes()); // read-only
        out[72..80].copy_from_slice(&64u64.to_le_bytes());
        out[96..104].copy_from_slice(&0u64.to_le_bytes()); // filesz
        out[104..112].copy_from_slice(&0x1000u64.to_le_bytes()); // memsz
        out
    }

    /// A minimal G3PROBE5 with no segments and no modules.
    fn empty_linked() -> Vec<u8> {
        let mut out = Vec::new();
        out.extend_from_slice(b"G3PROBE5");
        for value in [0x1000u64, 0, 1, 0, 0, 0] {
            out.extend_from_slice(&value.to_le_bytes());
        }
        out.extend_from_slice(&0u64.to_le_bytes()); // procparam
        out.extend_from_slice(&[0u8; 32]); // tls
        out.extend_from_slice(&0u64.to_le_bytes()); // modules
        out.extend_from_slice(&0u64.to_le_bytes()); // bindings
        for value in [0u64, 0x1000, 1] {
            out.extend_from_slice(&value.to_le_bytes()); // segment
        }
        out.extend_from_slice(&[0u8; 0x1000]); // image
        out
    }

    fn fixture() -> (tempfile::TempDir, PathBuf, PathBuf) {
        let dir = tempfile::tempdir().unwrap();
        let game = dir.path().join("game");
        fs::create_dir_all(game.join("sce_module")).unwrap();
        fs::write(game.join("eboot.bin"), minimal_elf()).unwrap();
        let out = dir.path().join("out");
        fs::create_dir(&out).unwrap();
        fs::write(out.join("boot-linked.bin"), empty_linked()).unwrap();
        (dir, game, out)
    }

    #[test]
    fn modules_with_a_separator_or_a_parent_component_are_refused_before_reading() {
        let (_dir, game, out) = fixture();
        for name in [
            "../outside.prx",
            "/etc/passwd",
            "sce_module/libc.prx",
            "libc\\prx",
            "..",
            ".",
            "",
            "CON",
        ] {
            let error = build(&game, &out, &[name.to_string()]).unwrap_err();
            assert!(
                error.to_string().contains("plain file name"),
                "{name:?}: {error}"
            );
        }
    }

    #[cfg(unix)]
    #[test]
    fn build_does_not_follow_a_link_at_the_output_name() {
        use std::os::unix::fs::symlink;

        let (dir, game, out) = fixture();
        let outside = dir.path().join("outside");
        fs::write(&outside, b"keep").unwrap();
        symlink(&outside, out.join("functions.bin")).unwrap();
        build(&game, &out, &[]).unwrap();
        assert_eq!(fs::read(&outside).unwrap(), b"keep");
        assert!(!fs::symlink_metadata(out.join("functions.bin"))
            .unwrap()
            .file_type()
            .is_symlink());
    }
}
