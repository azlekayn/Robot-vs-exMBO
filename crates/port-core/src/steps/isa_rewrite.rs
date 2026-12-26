//! `scripts/isa_rewrite.py`: the guest instructions whose result depends on the host CPU, as `G3ISA4`.
//!
//! Two families: MOVBE/LZCNT/BMI1/F16C (Haswell-only on Intel; the host without them jumps into a
//! stub that runs `isa_emulate`), and RCPPS/RSQRTPS/RCPSS/RSQRTSS (the console's AMD approximations,
//! which Intel computes with different low mantissa bits, so two online players drift apart, #9;
//! their stubs compute the exact 1/x and 1/sqrt(x) from correctly rounded DIV and SQRT).
//!
//! An RCP/RSQRT encoding is code only where the image's .eh_frame proves it (inside a function and
//! on that function's own decode); inside a function whose decode never lands on it is `data`, and
//! outside every FDE it is `unproven` — counted in the header, never written as a record, and a
//! table with one never lets the loader advertise exact FP. The .eh_frame walk must reach its
//! section's terminator, or the table is unavailable.
//!
//! The decoder is the same engine and pinned version as the Python binding (`iced-x86 1.21.0`,
//! MIT). The table is only a description of where to patch; the loader/stubs do the execution.

use std::collections::{HashMap, HashSet};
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
const KIND_RCPPS: u8 = 12;
const KIND_RSQRTPS: u8 = 13;
const KIND_RCPSS: u8 = 14;
const KIND_RSQRTSS: u8 = 15;
const MODE_JMP: u8 = 0;
const MODE_JMP_RELOCATE: u8 = 1;
const MODE_INT3: u8 = 2;
const MODE_UNSUPPORTED: u8 = 3;
const MODE_JMP_CHAIN: u8 = 4;
const MODE_STUB_ONLY: u8 = 5;
const RELOC_VERBATIM: u8 = 0;
const RELOC_IPREL: u8 = 1;
const RELOC_JCC8: u8 = 2;
const RELOC_JMP8: u8 = 3;
const RELOC_REL32: u8 = 4;
const NO_REG: u8 = 0xff;
const JMP_BYTES: u8 = 5;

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
    reloc_kind: u8,
    reloc_disp_at: u8,
    data: bool,
    unproven: bool,
}

fn is_fp(kind: u8) -> bool {
    matches!(kind, KIND_RCPPS | KIND_RSQRTPS | KIND_RCPSS | KIND_RSQRTSS)
}

fn is_scalar(kind: u8) -> bool {
    matches!(kind, KIND_RCPSS | KIND_RSQRTSS)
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
        Mnemonic::Rcpps | Mnemonic::Vrcpps => KIND_RCPPS,
        Mnemonic::Rsqrtps | Mnemonic::Vrsqrtps => KIND_RSQRTPS,
        Mnemonic::Rcpss | Mnemonic::Vrcpss => KIND_RCPSS,
        Mnemonic::Rsqrtss | Mnemonic::Vrsqrtss => KIND_RSQRTSS,
        _ => return None,
    })
}

fn is_vex(instruction: &iced_x86::Instruction) -> bool {
    matches!(
        instruction.mnemonic(),
        Mnemonic::Vrcpps | Mnemonic::Vrsqrtps | Mnemonic::Vrcpss | Mnemonic::Vrsqrtss
    )
}

fn set_of(kind: u8) -> &'static str {
    match kind {
        KIND_MOVBE_LOAD | KIND_MOVBE_STORE => "MOVBE",
        KIND_LZCNT => "LZCNT",
        KIND_TZCNT | KIND_ANDN | KIND_BEXTR | KIND_BLSI | KIND_BLSMSK | KIND_BLSR => "BMI1",
        KIND_VCVTPH2PS | KIND_VCVTPS2PH => "F16C",
        KIND_RCPPS | KIND_RSQRTPS | KIND_RCPSS | KIND_RSQRTSS => "FPEXACT",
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

fn new_site(instruction: &iced_x86::Instruction, kind: u8, width: u8, original: &[u8]) -> Site {
    Site {
        offset: instruction.ip(),
        length: instruction.len() as u8,
        kind,
        width,
        mode: MODE_JMP,
        dst: NO_REG,
        src1: NO_REG,
        src2: NO_REG,
        mem_slot: 0,
        base: NO_REG,
        index: NO_REG,
        scale: 0,
        mem_flags: 0,
        disp: 0,
        original: padded(original),
        relocated: [0u8; 15],
        relocated_len: 0,
        reloc_kind: RELOC_VERBATIM,
        reloc_disp_at: 0,
        data: false,
        unproven: false,
    }
}

/// Fills the memory-operand fields from the instruction's memory operand; true when unsupported.
fn memory_fields(instruction: &iced_x86::Instruction, site: &mut Site) -> bool {
    let mut unsupported =
        instruction.segment_prefix() != Register::None || instruction.has_lock_prefix();
    unsupported |= [instruction.memory_base(), instruction.memory_index()]
        .into_iter()
        .any(|register| register != Register::None && register.size() != 8);
    if instruction.is_ip_rel_memory_operand() {
        site.mem_flags = 1;
        site.disp = instruction.ip_rel_memory_address() as i64;
    } else {
        site.base = register_number(instruction.memory_base());
        site.index = register_number(instruction.memory_index());
        site.scale = instruction.memory_index_scale() as u8;
        let displacement = instruction.memory_displacement64();
        site.disp = if displacement >= (1u64 << 63) {
            (displacement as i128 - (1i128 << 64)) as i64
        } else {
            displacement as i64
        };
    }
    unsupported
}

/// An RCP/RSQRT site: the destination, the source value, and the upper-bits register.
fn fp_site_of(instruction: &iced_x86::Instruction, kind: u8, original: &[u8]) -> Site {
    let lanes = if is_scalar(kind) {
        1
    } else {
        (instruction.op0_register().size() / 4) as u8
    };
    let mut site = new_site(instruction, kind, lanes, original);
    site.dst = register_number(instruction.op0_register());
    let last = instruction.op_count() - 1;
    let unsupported = if instruction.op_kind(last) == OpKind::Memory {
        site.mem_slot = 2;
        memory_fields(instruction, &mut site)
    } else {
        site.src1 = register_number(instruction.op_register(last));
        instruction.segment_prefix() != Register::None || instruction.has_lock_prefix()
    };
    if is_scalar(kind) {
        // vrcpss/vrsqrtss: bits 127:32 come from operand 1 (vvvv); legacy rcpss/rsqrtss keep the
        // destination's. src2 = dst lets the stub use one merge form for both.
        site.src2 = if is_vex(instruction) {
            register_number(instruction.op_register(1))
        } else {
            site.dst
        };
    }
    site.mode = if unsupported {
        MODE_UNSUPPORTED
    } else if instruction.len() >= JMP_BYTES as usize {
        MODE_JMP
    } else {
        MODE_INT3
    };
    site
}

fn site_of(instruction: &iced_x86::Instruction, kind: u8, original: &[u8]) -> Site {
    if is_fp(kind) {
        return fp_site_of(instruction, kind, original);
    }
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
    let mut site = new_site(instruction, kind, width, original);
    site.dst = registers[0];
    site.src1 = registers[1];
    site.src2 = registers[2];
    site.mem_slot = memory_slot;
    let mut unsupported = set_of(kind) == "F16C";
    if memory_slot != 0 {
        unsupported |= memory_fields(instruction, &mut site);
    }
    site.mode = if unsupported {
        MODE_UNSUPPORTED
    } else if instruction.len() >= JMP_BYTES as usize {
        MODE_JMP
    } else {
        MODE_INT3
    };
    site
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

/// How an instruction can run inside a stub: (RELOC_*, displacement offset), or None.
fn copy_kind(instruction: &iced_x86::Instruction) -> Option<(u8, u8)> {
    if instruction.code() == Code::INVALID
        || instruction.has_rep_prefix()
        || instruction.has_repne_prefix()
    {
        return None;
    }
    if instruction.is_ip_rel_memory_operand() {
        let has_immediate = (0..instruction.op_count()).any(|index| {
            matches!(
                instruction.op_kind(index),
                OpKind::Immediate8
                    | OpKind::Immediate16
                    | OpKind::Immediate32
                    | OpKind::Immediate64
                    | OpKind::Immediate8_2nd
            )
        });
        if has_immediate {
            return None; // the displacement would not be the last field
        }
        if instruction.len() < 4 {
            return None; // no room for a disp32 (never seen; the field offset would underflow)
        }
        return Some((RELOC_IPREL, (instruction.len() - 4) as u8));
    }
    let flow = instruction.flow_control();
    if matches!(
        flow,
        FlowControl::ConditionalBranch | FlowControl::UnconditionalBranch | FlowControl::Call
    ) && instruction.op0_kind() == OpKind::NearBranch64
    {
        if instruction.len() == 2 {
            let kind = if flow == FlowControl::ConditionalBranch {
                RELOC_JCC8
            } else {
                RELOC_JMP8
            };
            return Some((kind, 1));
        }
        if instruction.len() < 4 {
            return None; // a 3-byte near branch does not exist; refuse instead of underflowing
        }
        return Some((RELOC_REL32, (instruction.len() - 4) as u8));
    }
    if matches!(
        flow,
        FlowControl::Next
            | FlowControl::Return
            | FlowControl::IndirectBranch
            | FlowControl::Interrupt
    ) {
        return Some((RELOC_VERBATIM, 0));
    }
    None
}

fn scan_segment(
    code: &[u8],
    address: u64,
    ranges: &[(u64, u64)],
    bounds: &[(u64, u64, u64)],
) -> Result<Vec<Site>> {
    let end = address
        .checked_add(code.len() as u64)
        .ok_or_else(|| Error::message("segment address overflow"))?;
    let mut sites: Vec<Site> = Vec::new();
    let mut targets = HashSet::new();
    // (site index, successor ip, bytes, reloc kind, displacement offset)
    let mut short: Vec<(usize, u64, Vec<u8>, u8, u8)> = Vec::new();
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
            let site_is_fp = is_fp(sites[index].kind);
            let copy = if site_is_fp {
                copy_kind(&instruction)
            } else if is_plain(&instruction, end) {
                Some((RELOC_VERBATIM, 0))
            } else {
                None
            };
            if let Some((reloc_kind, disp_at)) = copy {
                let start = (instruction.ip() - address) as usize;
                let finish = (instruction.next_ip() - address) as usize;
                if finish <= code.len() && start <= finish {
                    short.push((
                        index,
                        instruction.ip(),
                        code[start..finish].to_vec(),
                        reloc_kind,
                        disp_at,
                    ));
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
        sites.push(site_of(&instruction, kind, original));
        let site_index = sites.len() - 1;
        if sites[site_index].mode == MODE_INT3 {
            pending = Some(site_index);
        }
    }
    let mut by_offset: HashMap<u64, usize> = sites
        .iter()
        .enumerate()
        .map(|(index, site)| (site.offset, index))
        .collect();
    for (index, ip, relocated, reloc_kind, disp_at) in short {
        if targets.contains(&ip) || by_offset.contains_key(&ip) {
            continue; // int3 fallback, or handled by the chain pass below
        }
        let length = sites[index].length;
        if length + relocated.len() as u8 >= JMP_BYTES {
            sites[index].mode = MODE_JMP_RELOCATE;
            sites[index].relocated = padded(&relocated);
            sites[index].relocated_len = relocated.len() as u8;
            sites[index].reloc_kind = reloc_kind;
            sites[index].reloc_disp_at = disp_at;
        }
    }
    for index in 0..sites.len() {
        // The jump's fifth byte lands on the next site's first byte. When that site is another
        // RCP/RSQRT site nothing branches to, the pair still patches: this site's stub chains into
        // the next site's stub, whose bytes are then never executed.
        if !is_fp(sites[index].kind) || sites[index].mode != MODE_INT3 {
            continue;
        }
        let Some(partner) = by_offset.get(&(sites[index].offset + sites[index].length as u64))
        else {
            continue;
        };
        let partner = *partner;
        if is_fp(sites[partner].kind)
            && !targets.contains(&sites[partner].offset)
            && matches!(sites[partner].mode, MODE_JMP | MODE_JMP_RELOCATE)
            && (JMP_BYTES - sites[index].length) <= sites[partner].length
        {
            // A STUB_ONLY site is only ever entered through the chain, so it carries no relocated
            // instruction of its own: the loader refuses a STUB_ONLY record with a relocation (and
            // used to refuse the whole pair, which is why this shape loads now).
            sites[index].mode = MODE_JMP_CHAIN;
            sites[partner].mode = MODE_STUB_ONLY;
            sites[partner].relocated = [0u8; 15];
            sites[partner].relocated_len = 0;
            sites[partner].reloc_kind = RELOC_VERBATIM;
            sites[partner].reloc_disp_at = 0;
        }
    }
    if !ranges.is_empty() {
        // The sweep can walk into data and miss the code after it, so every function is decoded
        // from its own start as well; a site only it finds has no relocated successor (mode JMP,
        // or UNSUPPORTED when it is short), which is safe: it is never dropped.
        for &(start, stop) in ranges {
            let lo = start.max(address);
            let hi = stop.min(end);
            if hi <= lo {
                continue;
            }
            let body = &code[(lo - address) as usize..(hi - address) as usize];
            let mut decoder = Decoder::with_ip(64, body, lo, 0);
            while decoder.can_decode() {
                let instruction = decoder.decode();
                if instruction.ip() >= hi {
                    break;
                }
                let Some(kind) = kind_of(&instruction) else {
                    continue;
                };
                if by_offset.contains_key(&instruction.ip()) {
                    continue;
                }
                let span = (instruction.ip() - address) as usize
                    ..(instruction.next_ip() - address) as usize;
                let mut site = site_of(&instruction, kind, code.get(span).unwrap_or_default());
                if site.mode == MODE_INT3 {
                    site.mode = MODE_UNSUPPORTED;
                }
                by_offset.insert(site.offset, sites.len());
                sites.push(site);
            }
        }
        sites.sort_by_key(|site| site.offset);
    }
    for site in &mut sites {
        if !is_fp(site.kind) {
            continue;
        }
        // See scan_segment's Python counterpart: outside the .eh_frame nothing can be proven, so
        // such an encoding is `unproven` (never data, never patched) and a table with one never
        // claims exact FP. An encoding inside a function whose decode never lands on it is data.
        if ranges.is_empty() {
            site.unproven = true;
            site.mode = MODE_UNSUPPORTED;
        } else if !at_instruction_boundary(code, address, site.offset, ranges) {
            let inside = ranges
                .iter()
                .any(|(start, stop)| *start <= site.offset && site.offset < *stop);
            let proven_data = bounds.iter().any(|(start, end, code_end)| {
                *start <= site.offset && site.offset < *end && site.offset >= *code_end
            });
            if inside || proven_data {
                site.data = true;
            } else {
                site.unproven = true;
            }
            site.mode = MODE_UNSUPPORTED;
        }
        if !site.data && !site.unproven && site.mode == MODE_INT3 {
            // A trapped RCP/RSQRT site cannot be emulated exactly (the trap path carries no XMM
            // state), so it must never be patched that way: fail loudly at load instead.
            site.mode = MODE_UNSUPPORTED;
        }
    }
    Ok(sites)
}

/// True when a decode from the enclosing function's start lands exactly on `offset`.
fn at_instruction_boundary(code: &[u8], address: u64, offset: u64, ranges: &[(u64, u64)]) -> bool {
    let Some(&(start, stop)) = ranges
        .iter()
        .find(|(start, stop)| *start <= offset && offset < *stop)
    else {
        return false;
    };
    let lo = start.max(address);
    let hi = stop.min(address + code.len() as u64);
    let mut pos = lo;
    while pos <= offset && pos < hi {
        if pos == offset {
            return true;
        }
        let mut decoder = Decoder::with_ip(64, &code[(pos - address) as usize..], pos, 0);
        let instruction = decoder.decode();
        if instruction.code() == Code::INVALID || instruction.len() == 0 {
            return false;
        }
        pos += instruction.len() as u64;
    }
    false
}

fn push_u64(buffer: &mut Vec<u8>, value: u64) {
    buffer.extend_from_slice(&value.to_le_bytes());
}

// ---- the function table: .eh_frame records (CIE/FDE), executable and every module ----------

fn read_u32(image: &[u8], pos: usize) -> u32 {
    u32::from_le_bytes(image[pos..pos + 4].try_into().unwrap_or([0; 4]))
}

fn uleb(image: &[u8], pos: usize) -> Option<(u64, usize)> {
    let (mut value, mut shift, mut pos) = (0u64, 0u32, pos);
    loop {
        let byte = *image.get(pos)?;
        pos += 1;
        value |= u64::from(byte & 0x7f) << shift;
        shift += 7;
        if byte & 0x80 == 0 {
            return Some((value, pos));
        }
    }
}

fn sleb(image: &[u8], pos: usize) -> Option<(i64, usize)> {
    let (mut value, mut shift, mut pos) = (0i64, 0u32, pos);
    loop {
        let byte = *image.get(pos)?;
        pos += 1;
        value |= i64::from(byte & 0x7f) << shift;
        shift += 7;
        if byte & 0x80 == 0 {
            if byte & 0x40 != 0 {
                value -= 1i64 << shift;
            }
            return Some((value, pos));
        }
    }
}

/// A DWARF EH pointer/value of `encoding` at `pos`; `where_` is its own address (for pcrel).
fn encoded(image: &[u8], pos: usize, encoding: u8, where_: u64) -> Option<(u64, usize)> {
    let (form, application) = (encoding & 0x0f, encoding & 0x70);
    let (value, size) = match form {
        0x00 => (u64::from_le_bytes(image.get(pos..pos + 8)?.try_into().ok()?), 8u64),
        0x03 => (u64::from(read_u32(image, pos)), 4),
        0x0b => (i64::from(read_u32(image, pos) as i32) as u64, 4),
        0x04 => (u64::from_le_bytes(image.get(pos..pos + 8)?.try_into().ok()?), 8),
        0x0c => (u64::from_le_bytes(image.get(pos..pos + 8)?.try_into().ok()?), 8),
        0x02 | 0x0a => (
            u64::from(u16::from_le_bytes(image.get(pos..pos + 2)?.try_into().ok()?)),
            2,
        ),
        0x01 => (u64::from(*image.get(pos)?), 1),
        0x09 => (i64::from(*image.get(pos)? as i8) as u64, 1),
        _ => return None,
    };
    let value = match application {
        0x10 => value.wrapping_add(where_),                     // pcrel: this field's own address
        0x30 => value.wrapping_add(where_),                       // datarel
        0x00 => value,
        _ => return None,
    };
    Some((value, pos + size as usize))
}

/// `[start, end)` image offsets of the functions in the .eh_frame at `at` (module at `base`).
///
/// The walk must consume the whole section (a zero terminator, then padding at most): a record
/// that runs past the end, an unknown CIE or a missing terminator is an error, because the walk
/// would otherwise stop early and every later function would silently lose its extent.
fn eh_frame_ranges(image: &[u8], at: u64, size: u64, base: u64) -> Result<Vec<(u64, u64)>> {
    let mut out = Vec::new();
    let mut pos = at as usize;
    let end = (at as usize).saturating_add(size as usize).min(image.len());
    let mut cies: HashMap<usize, u8> = HashMap::new();
    let mut terminated = false;
    while pos + 4 <= end {
        let length = read_u32(image, pos) as usize;
        if length == 0 {
            terminated = true;
            break; // the section's zero terminator
        }
        if length == 0xffff_ffff {
            return Err(Error::message(format!(
                ".eh_frame at {at:#x}: 64-bit record lengths are not supported ({pos:#x})"
            )));
        }
        let record = pos + 4; // the CIE pointer field of an FDE, the version byte of a CIE
        let stop = record + length;
        if stop > end {
            return Err(Error::message(format!(
                ".eh_frame at {at:#x}: the record at {pos:#x} runs past the section ({stop:#x} > {end:#x})"
            )));
        }
        let cie_id = read_u32(image, record) as usize;
        if cie_id == 0 {
            // CIE: remember the FDE pointer encoding its augmentation string declares.
            match cie_encoding(image, record, stop, base) {
                Some((encoding, next)) if next <= stop => {
                    cies.insert(pos, encoding);
                }
                _ => {
                    return Err(Error::message(format!(
                        ".eh_frame at {at:#x}: malformed CIE at {pos:#x}"
                    )))
                }
            }
        } else {
            // FDE: the function it covers.
            let Some(&encoding) = cies.get(&(record - cie_id)) else {
                return Err(Error::message(format!(
                    ".eh_frame at {at:#x}: FDE at {record:#x} names an unknown CIE"
                )));
            };
            let parsed = encoded(image, record + 4, encoding, record as u64 + 4 - base)
                .and_then(|(start, next)| {
                    encoded(image, next, encoding & 0x0f, 0).map(|(range, _)| (start, range))
                });
            let Some((start, range)) = parsed else {
                return Err(Error::message(format!(
                    ".eh_frame at {at:#x}: malformed FDE at {record:#x}"
                )));
            };
            let start = base.wrapping_add(start);
            out.push((start, start.wrapping_add(range)));
        }
        pos = stop;
    }
    if !terminated {
        return Err(Error::message(format!(
            ".eh_frame at {at:#x}: no terminator in {size} bytes"
        )));
    }
    if image[(pos + 4).min(end)..end].iter().any(|byte| *byte != 0) {
        return Err(Error::message(format!(
            ".eh_frame at {at:#x}: the walk stopped at {pos:#x} of {end:#x} and the rest is not padding"
        )));
    }
    out.retain(|(start, end)| end > start);
    Ok(out)
}

/// One CIE's FDE pointer encoding, from its record at `record` (bounded by `stop`).
fn cie_encoding(image: &[u8], record: usize, stop: usize, base: u64) -> Option<(u8, usize)> {
    let mut at = record + 4;
    let version = *image.get(at)?;
    at += 1;
    let aug_len = image[at..stop].iter().position(|byte| *byte == 0)?;
    let aug = String::from_utf8_lossy(&image[at..at + aug_len]).into_owned();
    at += aug_len + 1;
    at = uleb(image, at)?.1; // code alignment
    at = sleb(image, at)?.1; // data alignment
    if version >= 4 {
        at = uleb(image, at)?.1; // return register
    } else {
        at += 1;
    }
    let mut encoding = 0x1b;
    if aug.starts_with('z') {
        at += 1; // augmentation data length
        for letter in aug[1..].chars() {
            match letter {
                'R' => {
                    encoding = *image.get(at)?;
                    at += 1;
                }
                'L' => at += 1,
                'P' => {
                    let pointer_encoding = *image.get(at)?;
                    at += 1;
                    at = encoded(image, at, pointer_encoding, at as u64 - base)?.1;
                }
                'S' => {}
                _ => break,
            }
        }
    }
    Some((encoding, at))
}

/// `[start, end)` image offsets of every function in a G3PROBE6 image (empty without unwind).
fn function_ranges(linked: &crate::boot_linked::BootLinked) -> Result<Vec<(u64, u64)>> {
    let layout = &linked.layout;
    let Some(unwind) = layout.unwind else {
        return Ok(Vec::new());                    // G3PROBE5: no function table, so no proof
    };
    let mut sets = vec![(0u64, unwind[0], unwind[2])];
    for row in &layout.modules {
        if row.len() >= 10 {
            sets.push((row[0], row[7], row[9]));
        }
    }
    let mut ranges = Vec::new();
    for (base, eh_frame, eh_frame_size) in sets {
        if eh_frame != 0 && eh_frame_size != 0 {
            ranges.extend(eh_frame_ranges(&linked.image, eh_frame, eh_frame_size, base)?);
        }
    }
    ranges.sort_unstable();
    Ok(ranges)
}

/// End of the code that starts at `dt_fini` (a region's DT_FINI), or 0 when unprovable.
///
/// DT_FINI is the module's `.fini`, the last function in its text; the 16-byte `jmp [rip+disp32]`
/// cells that follow (cc-padded) are its PLT. Decoding from DT_FINI to the first `ret` and walking
/// those cells ends the code, so everything from there on is data by the layout - not by
/// disassembly, which cannot prove a constant table is not code. Python's `code_bound` computes
/// the same numbers and the equivalence test holds them together.
fn code_bound(image: &[u8], dt_fini: u64, limit: u64) -> u64 {
    const PLT_CELL: u64 = 16;
    let limit = limit.min(image.len() as u64);
    if dt_fini == 0 || dt_fini >= limit {
        return 0;
    }
    let mut decoder = Decoder::with_ip(64, &image[dt_fini as usize..limit as usize], dt_fini, 0);
    let mut end = 0u64;
    while decoder.can_decode() {
        let instruction = decoder.decode();
        if instruction.flow_control() == FlowControl::Return {
            end = instruction.next_ip();
            break;
        }
    }
    if end == 0 {
        return 0;
    }
    let mut pos = (end + PLT_CELL - 1) & !(PLT_CELL - 1);
    while pos + PLT_CELL <= limit {
        let at = pos as usize;
        if image[at] != 0xff || image[at + 1] != 0x25 {
            break;
        }
        let disp = i32::from_le_bytes([image[at + 2], image[at + 3], image[at + 4], image[at + 5]]);
        let target = pos as i64 + 6 + i64::from(disp);
        if !(0..image.len() as i64).contains(&target) {
            break;
        }
        if image[at + 6..at + 16]
            .iter()
            .any(|byte| *byte != 0xcc && *byte != 0x90)
        {
            break;
        }
        pos += PLT_CELL;
    }
    pos
}

/// [(region_start, region_end, code_end)] for every G3PROBE7 region whose DT_FINI proves where its
/// code ends; empty without the field (G3PROBE5/6) or when it proves nothing.
fn code_bounds(linked: &crate::boot_linked::BootLinked) -> Vec<(u64, u64, u64)> {
    let layout = &linked.layout;
    let Some(dt_fini) = layout.dt_fini else {
        return Vec::new();
    };
    let image = &linked.image;
    let first = layout
        .modules
        .first()
        .map(|row| row[0])
        .unwrap_or(image.len() as u64);
    let mut bounds = Vec::new();
    if dt_fini != 0 {
        let end = code_bound(image, dt_fini, first);
        if end != 0 {
            bounds.push((0, first, end));
        }
    }
    for row in &layout.modules {
        if row.len() < 11 {
            continue;
        }
        let (start, size, module_fini) = (row[0], row[1], row[10]);
        let stop = start.saturating_add(size).min(image.len() as u64);
        if start <= module_fini && module_fini < stop {
            let end = code_bound(image, module_fini, stop);
            if end != 0 {
                bounds.push((start, stop, end));
            }
        }
    }
    bounds
}

/// (executable bytes, bytes inside an FDE) over the executable segments.
fn fde_coverage(ranges: &[(u64, u64)], segments: &[[u64; 3]]) -> (u64, u64) {
    let mut executable = 0u64;
    let mut covered = 0u64;
    let mut sorted = ranges.to_vec();
    sorted.sort_unstable();
    for [address, size, flags] in segments {
        if flags & 1 == 0 {
            continue;
        }
        let stop = address + size;
        executable += size;
        let mut pos = *address;
        for &(start, end) in &sorted {
            if end <= pos || start >= stop {
                continue;
            }
            let lo = start.max(*address).max(pos);
            let hi = end.min(stop);
            if hi > lo {
                covered += hi - lo;
                pos = hi;
            }
        }
    }
    (executable, covered)
}

fn encode_table(image: &[u8], sites: &[Site]) -> Vec<u8> {
    let live: Vec<&Site> = sites
        .iter()
        .filter(|site| !site.data && !site.unproven)
        .collect();
    let mut table = Vec::new();
    table.extend_from_slice(b"G3ISA4\0\0");
    push_u64(&mut table, image.len() as u64);
    let mut hasher = Sha256::new();
    hasher.update(image);
    table.extend_from_slice(&hasher.finalize());
    table.extend_from_slice(&(live.len() as u32).to_le_bytes());
    let unsupported = live
        .iter()
        .filter(|site| site.mode == MODE_UNSUPPORTED)
        .count() as u32;
    table.extend_from_slice(&unsupported.to_le_bytes());
    // The census (#9): every RCP/RSQRT encoding the sweep saw, and how many of them the function
    // table proves are data or cannot prove either way (unproven). The loader refuses a table
    // where live + unsupported + data + unproven does not add up to `seen`, and withholds exact FP
    // while `unproven` is not zero, so no live site can silently vanish from the table.
    let seen = sites.iter().filter(|site| is_fp(site.kind)).count() as u32;
    let data = sites.iter().filter(|site| site.data).count() as u32;
    let unproven = sites.iter().filter(|site| site.unproven).count() as u32;
    table.extend_from_slice(&seen.to_le_bytes());
    table.extend_from_slice(&data.to_le_bytes());
    table.extend_from_slice(&unproven.to_le_bytes());
    table.extend_from_slice(&[0u8; 4]);
    let mut sorted: Vec<&Site> = live;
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
            site.reloc_kind,
            site.reloc_disp_at,
        ] {
            table.push(value);
        }
        table.extend_from_slice(&[0u8; 2]);
        table.extend_from_slice(&site.disp.to_le_bytes());
        table.extend_from_slice(&site.original);
        table.push(site.relocated_len);
        table.extend_from_slice(&site.relocated);
        table.push(0);
    }
    table
}

fn summary(sites: &[Site]) -> String {
    let live: Vec<&Site> = sites
        .iter()
        .filter(|site| !site.data && !site.unproven)
        .collect();
    let sets: Vec<&str> = live.iter().map(|site| set_of(site.kind)).collect();
    let modes: Vec<u8> = live.iter().map(|site| site.mode).collect();
    let per_set = ["MOVBE", "BMI1", "LZCNT", "F16C", "FPEXACT"]
        .into_iter()
        .map(|name| format!("{name} {}", sets.iter().filter(|set| **set == name).count()))
        .collect::<Vec<_>>()
        .join(", ");
    let count = |mode: u8| modes.iter().filter(|candidate| **candidate == mode).count();
    let data = sites.iter().filter(|site| site.data).count();
    format!(
        "ISA: {} sites ({per_set}); {} relocated, {} int3, {} unsupported, {} chained, {data} data",
        live.len(),
        count(MODE_JMP_RELOCATE),
        count(MODE_INT3),
        count(MODE_UNSUPPORTED),
        count(MODE_JMP_CHAIN),
    )
}

/// The FDE proof census: how every RCP/RSQRT encoding the sweep saw was classified, and how much
/// of the executable segments the .eh_frame covers. Printed after `summary`.
fn proof_line(
    sites: &[Site],
    ranges: &[(u64, u64)],
    segments: &[[u64; 3]],
    bounds: &[(u64, u64, u64)],
) -> String {
    let fp = sites.iter().filter(|site| is_fp(site.kind)).count();
    let data = sites.iter().filter(|site| site.data).count();
    let unproven = sites.iter().filter(|site| site.unproven).count();
    let (executable, covered) = fde_coverage(ranges, segments);
    let ends = if bounds.is_empty() {
        "none".to_string()
    } else {
        bounds
            .iter()
            .map(|(_, _, end)| format!("{end:#x}"))
            .collect::<Vec<_>>()
            .join(", ")
    };
    format!(
        "ISA: proof: {fp} RCP/RSQRT encodings = {} code + {data} data + {unproven} unproven; \
         {} FDEs cover {covered} of {executable} executable bytes; {} DT_FINI/PLT bounds end at {ends}",
        fp - data - unproven,
        ranges.len(),
        bounds.len(),
    )
}

/// `isa_rewrite.main`: scan the executable segments and write `isa-rewrite.bin`.
pub fn rewrite(boot: &Path, out: &Path) -> Result<String> {
    // The shared linked-image reader checks the 768 MiB file cap before reading; a huge or
    // growing image cannot make the step allocate first and reject later.
    let linked =
        crate::boot_linked::read_file(boot).map_err(|error| Error::message(error.to_string()))?;
    let ranges = function_ranges(&linked)?;
    let bounds = code_bounds(&linked);
    let mut sites = Vec::new();
    for &[address, size, flags] in &linked.segments {
        if flags & 1 == 0 {
            continue;
        }
        let code = span(&linked.image, address, size)?;
        sites.extend(scan_segment(code, address, &ranges, &bounds)?);
    }
    let table = encode_table(&linked.image, &sites);
    crate::io::ensure_dir(out)?;
    crate::link_boot::write_output(&out.join("isa-rewrite.bin"), &table)
        .map_err(|error| Error::message(error.to_string()))?;
    Ok(format!(
        "{}\n{}",
        summary(&sites),
        proof_line(&sites, &ranges, &linked.segments, &bounds)
    ))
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
            reloc_kind: RELOC_VERBATIM,
            reloc_disp_at: 0,
            data: false,
            unproven: false,
        };
        let text = summary(&[site(KIND_LZCNT), site(KIND_ANDN), site(KIND_BLSR)]);
        assert!(text.starts_with(
            "ISA: 3 sites (MOVBE 0, BMI1 2, LZCNT 1, F16C 0, FPEXACT 0); 0 relocated, 0 int3, 0 unsupported, 0 chained, 0 data"
        ), "{text}");
    }

    #[test]
    fn fp_sites_carry_lanes_and_the_upper_bits_source() {
        // vrsqrtss xmm0, xmm1, xmm2 ; xor eax, eax
        let code = [0xc5, 0xf2, 0x52, 0xc2, 0x31, 0xc0];
        let sites = scan_segment(&code, 0, &[(0, code.len() as u64)], &[]).unwrap();
        assert_eq!(sites.len(), 1);
        let site = &sites[0];
        assert_eq!(
            (site.kind, site.width, site.dst, site.src1, site.src2),
            (KIND_RSQRTSS, 1, 0, 2, 1)
        );
        assert_eq!(site.mode, MODE_JMP_RELOCATE);
        assert_eq!(site.relocated_len, 2);
    }

    /// A `.eh_frame` with one CIE (zR, pcrel sdata4) and one FDE per (start, size) pair.
    fn eh_frame(ranges: &[(i32, i32)], address: u64) -> Vec<u8> {
        let mut out = Vec::new();
        let body = b"\x01zR\0\x01\x78\x10\x01\x1b\x0c\x07\x08";
        out.extend_from_slice(&((body.len() + 4) as u32).to_le_bytes());
        out.extend_from_slice(&0u32.to_le_bytes());
        out.extend_from_slice(body);
        for (start, size) in ranges {
            let record = address as usize + out.len();
            let mut body = Vec::new();
            body.extend_from_slice(&(*start - (record as i32) - 8).to_le_bytes());
            body.extend_from_slice(&size.to_le_bytes());
            out.extend_from_slice(&((body.len() + 4) as u32).to_le_bytes());
            out.extend_from_slice(&((record as u32 + 4) - address as u32).to_le_bytes());
            out.extend_from_slice(&body);
        }
        out.extend_from_slice(&[0u8; 4]); // the section's zero terminator
        out
    }

    #[test]
    fn an_encoding_off_its_function_boundary_is_data() {
        // Only the function table decides (R3 pass-3 replaced the 256-byte heuristic): the sweep
        // reaches 0x12 as `rsqrtps`, but the function at 0x11 decodes `c0 0f 52` there, so the
        // encoding is an operand of that instruction and not code.
        let mut code = vec![0u8; 0x30];
        code[0x10] = 0x31;
        code[0x11..0x15].copy_from_slice(&[0xc0, 0x0f, 0x52, 0x3b]);
        let frame = eh_frame(&[(0x11, 0x10)], code.len() as u64);
        let address = code.len() as u64;
        let mut image = code.clone();
        image.extend_from_slice(&frame);
        let ranges = eh_frame_ranges(&image, address, frame.len() as u64, 0).unwrap();
        assert_eq!(ranges, vec![(0x11, 0x21)]);
        let sites = scan_segment(&code, 0, &ranges, &[]).unwrap();
        let marks: Vec<(u64, bool, bool, u8)> = sites
            .iter()
            .map(|s| (s.offset, s.data, s.unproven, s.mode))
            .collect();
        assert_eq!(marks, vec![(0x12, true, false, MODE_UNSUPPORTED)]);
    }

    #[test]
    fn an_encoding_outside_every_function_table_is_unproven_not_data() {
        // Finding 4: outside every FDE nothing is proven, so the encoding is listed as unproven
        // (never called data: data is trusted, and live code without an FDE would vanish).
        let mut code = vec![0u8; 0x10];
        code.extend_from_slice(&[0x0f, 0x52, 0x3b, 0x31, 0xc0, 0xc3]);   // rsqrtps; xor; ret
        code.resize(0x40, 0);
        code.extend_from_slice(&[0x0f, 0x52, 0x3b, 0x31, 0xc0]);
        code.resize(0x85, 0);
        let frame = eh_frame(&[(0x10, 6)], code.len() as u64);
        let address = code.len() as u64;
        let mut image = code.clone();
        image.extend_from_slice(&frame);
        let ranges = eh_frame_ranges(&image, address, frame.len() as u64, 0).unwrap();
        assert_eq!(ranges, vec![(0x10, 0x16)]);
        let sites = scan_segment(&code, 0, &ranges, &[]).unwrap();
        let marks: Vec<(u64, bool, bool, u8)> = sites
            .iter()
            .map(|s| (s.offset, s.data, s.unproven, s.mode))
            .collect();
        assert_eq!(
            marks,
            vec![(0x10, false, false, MODE_JMP_RELOCATE), (0x40, false, true, MODE_UNSUPPORTED)]
        );
        assert_eq!(
            proof_line(&sites, &ranges, &[[0, image.len() as u64, 5]], &[]),
            "ISA: proof: 2 RCP/RSQRT encodings = 1 code + 0 data + 1 unproven; 1 FDEs cover 6 of \
             173 executable bytes; 0 DT_FINI/PLT bounds end at none"
        );
        // Without a function table (G3PROBE5) nothing at all can be proven: every encoding is
        // unproven, so such a table never claims exact FP (the loader refuses the bit).
        assert!(scan_segment(&code, 0, &[], &[]).unwrap().iter().all(|s| s.unproven));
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
