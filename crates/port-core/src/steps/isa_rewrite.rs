//! `scripts/isa_rewrite.py`: Haswell-only instruction sites in the linked image, as `G3ISA1`.
//!
//! The decoder is the same engine and pinned version as the Python binding (`iced-x86 1.21.0`,
//! MIT). The table is only a description of where to patch; the loader/stubs do the execution.

use std::collections::HashSet;
use std::ffi::OsString;
use std::path::{Path, PathBuf};

use iced_x86::{Code, Decoder, FlowControl, Mnemonic, OpKind, Register};
use sha2::{Digest, Sha256};

use crate::error::{Error, Result};
use crate::self_format::span;

pub const STEP: &str = "isa-rewrite";

const KIND_MOVBE_LOAD: u8 = 1;
const KIND_MOVBE_STORE: u8 = 2;
const KIND_LZCNT: u8 = 3;
const KIND_TZCNT: u8 = 4;
const KIND_ANDN: u8 = 5;
const KIND_BEXTR: u8 = 6;
const KIND_BLSI: u8 = 7;
const KIND_BLSMSK: u8 = 8;
const KIND_BLSR: u8 = 9;
const KIND_VCVTPH2PS: u8 = 10;
const KIND_VCVTPS2PH: u8 = 11;
const MODE_JMP: u8 = 0;
const MODE_JMP_RELOCATE: u8 = 1;
const MODE_INT3: u8 = 2;
const MODE_UNSUPPORTED: u8 = 3;
const NO_REG: u8 = 0xff;

#[derive(Clone)]
struct Site {
    offset: u64,
    length: u8,
    kind: u8,
    width: u8,
    mode: u8,
    dst: u8,
    src1: u8,
    src2: u8,
    mem_slot: u8,
    base: u8,
    index: u8,
    scale: u8,
    mem_flags: u8,
    disp: i64,
    original: [u8; 15],
    relocated: [u8; 15],
    relocated_len: u8,
}

fn kind_of(instruction: &iced_x86::Instruction) -> Option<u8> {
    Some(match instruction.mnemonic() {
        Mnemonic::Movbe => {
            if instruction.op0_kind() == OpKind::Register {
                KIND_MOVBE_LOAD
            } else {
                KIND_MOVBE_STORE
            }
        }
        Mnemonic::Lzcnt => KIND_LZCNT,
        Mnemonic::Tzcnt => KIND_TZCNT,
        Mnemonic::Andn => KIND_ANDN,
        Mnemonic::Bextr => KIND_BEXTR,
        Mnemonic::Blsi => KIND_BLSI,
        Mnemonic::Blsmsk => KIND_BLSMSK,
        Mnemonic::Blsr => KIND_BLSR,
        Mnemonic::Vcvtph2ps => KIND_VCVTPH2PS,
        Mnemonic::Vcvtps2ph => KIND_VCVTPS2PH,
        _ => return None,
    })
}

fn set_of(kind: u8) -> &'static str {
    match kind {
        KIND_MOVBE_LOAD | KIND_MOVBE_STORE => "MOVBE",
        KIND_LZCNT => "LZCNT",
        KIND_TZCNT | KIND_ANDN | KIND_BEXTR | KIND_BLSI | KIND_BLSMSK | KIND_BLSR => "BMI1",
        KIND_VCVTPH2PS | KIND_VCVTPS2PH => "F16C",
        _ => "",
    }
}

fn register_number(register: Register) -> u8 {
    if register == Register::None {
        NO_REG
    } else {
        register.number() as u8
    }
}

fn padded(bytes: &[u8]) -> [u8; 15] {
    let mut out = [0u8; 15];
    let length = bytes.len().min(15);
    out[..length].copy_from_slice(&bytes[..length]);
    out
}

fn site_of(instruction: &iced_x86::Instruction, kind: u8, original: &[u8]) -> Site {
    let mut registers = [NO_REG; 3];
    let mut memory_slot = 0u8;
    let mut width = 0u8;
    for index in 0..instruction.op_count() {
        match instruction.op_kind(index) {
            OpKind::Register => {
                let register = instruction.op_register(index);
                if (index as usize) < registers.len() {
                    registers[index as usize] = register_number(register);
                }
                if width == 0 {
                    width = (register.size() * 8) as u8;
                }
            }
            OpKind::Memory => memory_slot = if index == 0 { 1 } else { 2 },
            _ => {}
        }
    }
    if set_of(kind) == "F16C" {
        width = 0;
    }
    let mut base = NO_REG;
    let mut index = NO_REG;
    let mut scale = 0u8;
    let mut memory_flags = 0u8;
    let mut disp = 0i64;
    let mut unsupported = set_of(kind) == "F16C"
        || instruction.segment_prefix() != Register::None
        || instruction.has_lock_prefix();
    if memory_slot != 0 {
        unsupported |= [instruction.memory_base(), instruction.memory_index()]
            .into_iter()
            .any(|register| register != Register::None && register.size() != 8);
        scale = instruction.memory_index_scale() as u8;
        if instruction.is_ip_rel_memory_operand() {
            memory_flags = 1;
            disp = instruction.ip_rel_memory_address() as i64;
        } else {
            base = register_number(instruction.memory_base());
            index = register_number(instruction.memory_index());
            let displacement = instruction.memory_displacement64();
            disp = if displacement >= (1u64 << 63) {
                (displacement as i128 - (1i128 << 64)) as i64
            } else {
                displacement as i64
            };
        }
    }
    let mode = if unsupported {
        MODE_UNSUPPORTED
    } else if instruction.len() >= 5 {
        MODE_JMP
    } else {
        MODE_INT3
    };
    Site {
        offset: instruction.ip(),
        length: instruction.len() as u8,
        kind,
        width,
        mode,
        dst: registers[0],
        src1: registers[1],
        src2: registers[2],
        mem_slot: memory_slot,
        base,
        index,
        scale,
        mem_flags: memory_flags,
        disp,
        original: padded(original),
        relocated: [0u8; 15],
        relocated_len: 0,
    }
}

fn is_plain(instruction: &iced_x86::Instruction, end: u64) -> bool {
    instruction.code() != Code::INVALID
        && instruction.flow_control() == FlowControl::Next
        && !instruction.is_ip_rel_memory_operand()
        && !instruction.has_rep_prefix()
        && !instruction.has_repne_prefix()
        && kind_of(instruction).is_none()
        && instruction.next_ip() <= end
}

fn scan_segment(code: &[u8], address: u64) -> Result<Vec<Site>> {
    let end = address
        .checked_add(code.len() as u64)
        .ok_or_else(|| Error::message("segment address overflow"))?;
    let mut sites = Vec::new();
    let mut targets = HashSet::new();
    let mut candidates: Vec<(usize, u64, Vec<u8>)> = Vec::new();
    let mut pending: Option<usize> = None;
    let mut decoder = Decoder::with_ip(64, code, address, 0);
    while decoder.can_decode() {
        let instruction = decoder.decode();
        let flow = instruction.flow_control();
        if matches!(
            flow,
            FlowControl::UnconditionalBranch | FlowControl::ConditionalBranch | FlowControl::Call
        ) && instruction.op0_kind() == OpKind::NearBranch64
        {
            targets.insert(instruction.near_branch_target());
        }
        if let Some(index) = pending {
            if is_plain(&instruction, end) {
                let start = (instruction.ip() - address) as usize;
                let finish = (instruction.next_ip() - address) as usize;
                if finish <= code.len() && start <= finish {
                    candidates.push((index, instruction.ip(), code[start..finish].to_vec()));
                }
            }
        }
        pending = None;
        let Some(kind) = kind_of(&instruction) else {
            continue;
        };
        let start = (instruction.ip() - address) as usize;
        let finish = (instruction.next_ip() - address) as usize;
        let original = code.get(start..finish).unwrap_or_default();
        let site = site_of(&instruction, kind, original);
        sites.push(site);
        let site_index = sites.len() - 1;
        if sites[site_index].mode == MODE_INT3 && instruction.len() == 4 {
            pending = Some(site_index);
        }
    }
    for (index, ip, relocated) in candidates {
        if !targets.contains(&ip) {
            sites[index].mode = MODE_JMP_RELOCATE;
            sites[index].relocated = padded(&relocated);
            sites[index].relocated_len = relocated.len() as u8;
        }
    }
    Ok(sites)
}

fn push_u64(buffer: &mut Vec<u8>, value: u64) {
    buffer.extend_from_slice(&value.to_le_bytes());
}

fn encode_table(image: &[u8], sites: &[Site]) -> Vec<u8> {
    let mut table = Vec::new();
    table.extend_from_slice(b"G3ISA1\0\0");
    push_u64(&mut table, image.len() as u64);
    let mut hasher = Sha256::new();
    hasher.update(image);
    table.extend_from_slice(&hasher.finalize());
    table.extend_from_slice(&(sites.len() as u32).to_le_bytes());
    let unsupported = sites
        .iter()
        .filter(|site| site.mode == MODE_UNSUPPORTED)
        .count() as u32;
    table.extend_from_slice(&unsupported.to_le_bytes());
    table.extend_from_slice(&[0u8; 8]);
    let mut sorted: Vec<&Site> = sites.iter().collect();
    sorted.sort_by_key(|site| site.offset);
    for site in sorted {
        push_u64(&mut table, site.offset);
        for value in [
            site.length,
            site.kind,
            site.width,
            site.mode,
            site.dst,
            site.src1,
            site.src2,
            site.mem_slot,
            site.base,
            site.index,
            site.scale,
            site.mem_flags,
        ] {
            table.push(value);
        }
        table.extend_from_slice(&[0u8; 4]);
        table.extend_from_slice(&site.disp.to_le_bytes());
        table.extend_from_slice(&site.original);
        table.push(site.relocated_len);
        table.extend_from_slice(&site.relocated);
        table.push(0);
    }
    table
}

fn summary(sites: &[Site]) -> String {
    let sets: Vec<&str> = sites.iter().map(|site| set_of(site.kind)).collect();
    let modes: Vec<u8> = sites.iter().map(|site| site.mode).collect();
    let per_set = ["MOVBE", "BMI1", "LZCNT", "F16C"]
        .into_iter()
        .map(|name| format!("{name} {}", sets.iter().filter(|set| **set == name).count()))
        .collect::<Vec<_>>()
        .join(", ");
    let relocated = modes
        .iter()
        .filter(|mode| **mode == MODE_JMP_RELOCATE)
        .count();
    let int3 = modes.iter().filter(|mode| **mode == MODE_INT3).count();
    let unsupported = modes
        .iter()
        .filter(|mode| **mode == MODE_UNSUPPORTED)
        .count();
    format!(
        "ISA: {} sites ({per_set}); {relocated} relocated, {int3} int3, {unsupported} unsupported",
        sites.len()
    )
}

/// `isa_rewrite.main`: scan the executable segments and write `isa-rewrite.bin`.
pub fn rewrite(boot: &Path, out: &Path) -> Result<String> {
    // The shared linked-image reader checks the 768 MiB file cap before reading; a huge or
    // growing image cannot make the step allocate first and reject later.
    let linked =
        crate::boot_linked::read_file(boot).map_err(|error| Error::message(error.to_string()))?;
    let mut sites = Vec::new();
    for [address, size, flags] in linked.segments {
        if flags & 1 == 0 {
            continue;
        }
        let code = span(&linked.image, address, size)?;
        sites.extend(scan_segment(code, address)?);
    }
    let table = encode_table(&linked.image, &sites);
    crate::io::ensure_dir(out)?;
    crate::link_boot::write_output(&out.join("isa-rewrite.bin"), &table)
        .map_err(|error| Error::message(error.to_string()))?;
    Ok(summary(&sites))
}

struct Args {
    boot: PathBuf,
    out: PathBuf,
}

fn parse_args(args: &[OsString]) -> Result<Args> {
    let mut boot = None;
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
                if boot.is_some() {
                    return Err(Error::usage("only one boot-linked image is read"));
                }
                boot = Some(PathBuf::from(arg));
            }
        }
    }
    let Some(boot) = boot else {
        return Err(Error::usage("the boot-linked image is required"));
    };
    let Some(out) = out else {
        return Err(Error::usage("--out is required"));
    };
    Ok(Args { boot, out })
}

pub fn run(args: &[OsString]) -> Result<()> {
    let args = parse_args(args)?;
    match rewrite(&args.boot, &args.out) {
        Ok(summary) => {
            println!("{summary}");
            Ok(())
        }
        Err(error) => {
            println!("ISA: rewrite table unavailable ({error})");
            Err(Error::Printed)
        }
    }
}

pub fn usage() -> &'static str {
    "isa-rewrite <boot-linked.bin> --out <dir>"
}

#[cfg(test)]
#[allow(clippy::unwrap_used, clippy::expect_used)]
mod tests {
    use super::*;
    use std::fs::File;

    #[test]
    fn summary_names_the_sets_in_the_python_order() {
        let site = |kind| Site {
            offset: 0,
            length: 4,
            kind,
            width: 0,
            mode: MODE_JMP,
            dst: 0,
            src1: 0,
            src2: 0,
            mem_slot: 0,
            base: 0,
            index: 0,
            scale: 0,
            mem_flags: 0,
            disp: 0,
            original: [0; 15],
            relocated: [0; 15],
            relocated_len: 0,
        };
        let text = summary(&[site(KIND_LZCNT), site(KIND_ANDN), site(KIND_BLSR)]);
        assert!(text.starts_with("ISA: 3 sites (MOVBE 0, BMI1 2, LZCNT 1, F16C 0);"));
    }

    /// A minimal G3PROBE5 with one executable zero segment.
    #[cfg(unix)]
    fn empty_image() -> Vec<u8> {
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

    #[test]
    fn rewrite_refuses_an_image_over_the_shared_file_cap_before_reading_it() {
        let dir = tempfile::tempdir().unwrap();
        let boot = dir.path().join("boot-linked.bin");
        let file = File::create(&boot).unwrap();
        file.set_len(crate::boot_linked::MAX_FILE + 1).unwrap();
        drop(file);
        let error = rewrite(&boot, &dir.path().join("out")).unwrap_err();
        assert!(error.to_string().contains("linked-image limit"), "{error}");
    }

    #[cfg(unix)]
    #[test]
    fn rewrite_does_not_follow_a_link_at_the_output_name() {
        use std::os::unix::fs::symlink;

        let dir = tempfile::tempdir().unwrap();
        let boot = dir.path().join("boot-linked.bin");
        std::fs::write(&boot, empty_image()).unwrap();
        let out = dir.path().join("out");
        std::fs::create_dir(&out).unwrap();
        let outside = dir.path().join("outside");
        std::fs::write(&outside, b"keep").unwrap();
        symlink(&outside, out.join("isa-rewrite.bin")).unwrap();
        rewrite(&boot, &out).unwrap();
        assert_eq!(std::fs::read(&outside).unwrap(), b"keep");
        assert!(!std::fs::symlink_metadata(out.join("isa-rewrite.bin"))
            .unwrap()
            .file_type()
            .is_symlink());
    }
}
