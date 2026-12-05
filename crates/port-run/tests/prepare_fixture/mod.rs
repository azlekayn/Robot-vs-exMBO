//! A hand-built SELF/ELF dump for the prepare equivalence test. Test-only.
#![allow(dead_code)]

use std::fs;
use std::path::{Path, PathBuf};

const PHOFF: u64 = 64;
const PHENT: u64 = 56;

#[derive(Clone, Copy)]
struct Program {
    type_: u32,
    flags: u32,
    offset: u64,
    vaddr: u64,
    filesz: u64,
    memsz: u64,
    align: u64,
}

fn put_u16(buffer: &mut [u8], offset: u64, value: u16) {
    buffer[offset as usize..offset as usize + 2].copy_from_slice(&value.to_le_bytes());
}

fn put_u32(buffer: &mut [u8], offset: u64, value: u32) {
    buffer[offset as usize..offset as usize + 4].copy_from_slice(&value.to_le_bytes());
}

fn put_u64(buffer: &mut [u8], offset: u64, value: u64) {
    buffer[offset as usize..offset as usize + 8].copy_from_slice(&value.to_le_bytes());
}

fn elf(entry: u64, programs: &[Program], sections: &[(u64, &[u8])]) -> Vec<u8> {
    let mut end = PHOFF + programs.len() as u64 * PHENT;
    for program in programs {
        end = end.max(program.offset + program.filesz);
    }
    for (offset, bytes) in sections {
        end = end.max(offset + bytes.len() as u64);
    }
    let mut elf = vec![0u8; end as usize];
    elf[..7].copy_from_slice(b"\x7fELF\x02\x01\x01");
    put_u16(&mut elf, 16, 2); // ET_EXEC
    put_u16(&mut elf, 18, 62); // x86-64
    put_u32(&mut elf, 20, 1);
    put_u64(&mut elf, 24, entry);
    put_u64(&mut elf, 32, PHOFF);
    put_u16(&mut elf, 52, 64);
    put_u16(&mut elf, 54, PHENT as u16);
    put_u16(&mut elf, 56, programs.len() as u16);
    for (index, program) in programs.iter().enumerate() {
        let at = PHOFF + index as u64 * PHENT;
        put_u32(&mut elf, at, program.type_);
        put_u32(&mut elf, at + 4, program.flags);
        put_u64(&mut elf, at + 8, program.offset);
        put_u64(&mut elf, at + 16, program.vaddr);
        put_u64(&mut elf, at + 24, 0);
        put_u64(&mut elf, at + 32, program.filesz);
        put_u64(&mut elf, at + 40, program.memsz);
        put_u64(&mut elf, at + 48, program.align);
    }
    for (offset, bytes) in sections {
        elf[*offset as usize..*offset as usize + bytes.len()].copy_from_slice(bytes);
    }
    elf
}

fn symbol(buffer: &mut Vec<u8>, name: u32, info: u8, section: u16, value: u64, size: u64) {
    buffer.extend_from_slice(&name.to_le_bytes());
    buffer.push(info);
    buffer.push(0);
    buffer.extend_from_slice(&section.to_le_bytes());
    buffer.extend_from_slice(&value.to_le_bytes());
    buffer.extend_from_slice(&size.to_le_bytes());
}

fn relocation(buffer: &mut Vec<u8>, target: u64, info: u64, addend: i64) {
    buffer.extend_from_slice(&target.to_le_bytes());
    buffer.extend_from_slice(&info.to_le_bytes());
    buffer.extend_from_slice(&addend.to_le_bytes());
}

fn dynamic(entries: &[(u64, u64)]) -> Vec<u8> {
    let mut out = Vec::new();
    for (tag, value) in entries {
        out.extend_from_slice(&tag.to_le_bytes());
        out.extend_from_slice(&value.to_le_bytes());
    }
    out.extend_from_slice(&0u64.to_le_bytes());
    out.extend_from_slice(&0u64.to_le_bytes());
    out
}

/// The update dump's `eboot.bin`: a plain ELF with a load segment, a dynamic table and the
/// SCE library blob (strings, symbols, two relocation tables).
pub fn eboot() -> Vec<u8> {
    let mut image = vec![0u8; 0x100];
    image[0x10] = 0xc3;
    let strings = b"libc.prx\0foo#w#v\0bar#w#v\0";
    let mut symbols = Vec::new();
    symbol(&mut symbols, 9, 0x12, 0, 0, 0); // foo: function import
    symbol(&mut symbols, 17, 0x11, 0, 0, 0); // bar: object import
    let mut relocs1 = Vec::new();
    relocation(&mut relocs1, 0x20, 1, 0); // kind 1, symbol 0
    relocation(&mut relocs1, 0x28, (1 << 32) | 7, 0); // kind 7, symbol 1
    relocation(&mut relocs1, 0x30, 8, 5); // base-relative
    let mut relocs2 = Vec::new();
    relocation(&mut relocs2, 0x38, 8, -2); // base-relative, second table
    let strings_off = 0u64;
    let symbols_off = strings.len() as u64;
    let relocs1_off = symbols_off + symbols.len() as u64;
    let relocs2_off = relocs1_off + relocs1.len() as u64;
    let mut blob = Vec::new();
    blob.extend_from_slice(strings);
    blob.extend_from_slice(&symbols);
    blob.extend_from_slice(&relocs1);
    blob.extend_from_slice(&relocs2);
    let dyn_entries = [
        (1, 0), // NEEDED "libc.prx"
        (0x6100_0035, strings_off),
        (0x6100_0037, strings.len() as u64),
        (0x6100_0039, symbols_off),
        (0x6100_003f, symbols.len() as u64),
        (0x6100_0029, relocs1_off),
        (0x6100_002d, relocs1.len() as u64),
        (0x6100_002f, relocs2_off),
        (0x6100_0031, relocs2.len() as u64),
    ];
    let dynamic = dynamic(&dyn_entries);
    let programs = [
        Program {
            type_: 1,
            flags: 5,
            offset: 0x1000,
            vaddr: 0,
            filesz: image.len() as u64,
            memsz: image.len() as u64,
            align: 0x1000,
        },
        Program {
            type_: 2,
            flags: 4,
            offset: 0x2000,
            vaddr: 0,
            filesz: dynamic.len() as u64,
            memsz: dynamic.len() as u64,
            align: 8,
        },
        Program {
            type_: 0x6100_0000,
            flags: 4,
            offset: 0x3000,
            vaddr: 0,
            filesz: blob.len() as u64,
            memsz: blob.len() as u64,
            align: 8,
        },
    ];
    elf(
        0x10,
        &programs,
        &[(0x1000, &image), (0x2000, &dynamic), (0x3000, &blob)],
    )
}

/// `sce_module/libc.prx`: enough for `prepare.inspect_libc` to find both NID symbols.
pub fn libc() -> Vec<u8> {
    let strings = b"bzQExy189ZI\0sqWytnhYdEg\0";
    let mut symbols = Vec::new();
    symbol(&mut symbols, 0, 0x12, 1, 0x10, 1);
    symbol(&mut symbols, 12, 0x12, 1, 0x20, 1);
    let strings_off = 0u64;
    let symbols_off = strings.len() as u64;
    let mut blob = Vec::new();
    blob.extend_from_slice(strings);
    blob.extend_from_slice(&symbols);
    let dyn_entries = [
        (0x6100_0035, strings_off),
        (0x6100_0037, strings.len() as u64),
        (0x6100_0039, symbols_off),
        (0x6100_003f, symbols.len() as u64),
    ];
    let dynamic = dynamic(&dyn_entries);
    let mut code = vec![0u8; 0x100];
    code[0x10] = 0xc3;
    code[0x20] = 0x90;
    let programs = [
        Program {
            type_: 1,
            flags: 5,
            offset: 0x1000,
            vaddr: 0,
            filesz: code.len() as u64,
            memsz: code.len() as u64,
            align: 0x1000,
        },
        Program {
            type_: 2,
            flags: 4,
            offset: 0x2000,
            vaddr: 0,
            filesz: dynamic.len() as u64,
            memsz: dynamic.len() as u64,
            align: 8,
        },
        Program {
            type_: 0x6100_0000,
            flags: 4,
            offset: 0x3000,
            vaddr: 0,
            filesz: blob.len() as u64,
            memsz: blob.len() as u64,
            align: 8,
        },
    ];
    elf(
        0x10,
        &programs,
        &[(0x1000, &code), (0x2000, &dynamic), (0x3000, &blob)],
    )
}

/// A game folder with `eboot.bin`, `sce_module/libc.prx`, `param.sfo` and a small `dvdroot_ps4`.
pub fn make_game(root: &Path) -> PathBuf {
    let game = root.join("CUSA18758-UPDATE");
    fs::create_dir_all(game.join("sce_sys")).unwrap();
    fs::create_dir_all(game.join("sce_module")).unwrap();
    fs::create_dir_all(game.join("dvdroot_ps4/data/sub")).unwrap();
    fs::create_dir_all(game.join("dvdroot_ps4/other")).unwrap();
    fs::write(game.join("eboot.bin"), eboot()).unwrap();
    fs::write(game.join("sce_module/libc.prx"), libc()).unwrap();
    fs::write(
        game.join("sce_sys/param.sfo"),
        super::common::sample_sfo("CUSA18758", 7),
    )
    .unwrap();
    fs::write(game.join("dvdroot_ps4/data/a.bin"), b"a").unwrap();
    fs::write(game.join("dvdroot_ps4/data/sub/b.bin"), b"bb").unwrap();
    fs::write(game.join("dvdroot_ps4/other/c.bin"), b"ccc").unwrap();
    game
}

/// A plain ELF for the function-starts case: one executable `PT_LOAD` at 0 and a
/// `PT_GNU_EH_FRAME` search table listing `starts` as absolute `udata4` values.
pub fn eh_frame_elf(starts: &[u32]) -> Vec<u8> {
    const PT_LOAD: u32 = 1;
    const PT_GNU_EH_FRAME: u32 = 0x6474_e550;
    let mut table = vec![1u8, 0x03, 0x03, 0x03];
    table.extend_from_slice(&0u32.to_le_bytes()); // frame pointer (unused)
    table.extend_from_slice(&(starts.len() as u32).to_le_bytes());
    for start in starts {
        table.extend_from_slice(&start.to_le_bytes());
        table.extend_from_slice(&0u32.to_le_bytes());
    }
    let eh_offset = 0x1000u64;
    let programs = [
        Program {
            type_: PT_LOAD,
            flags: 5,
            offset: 0,
            vaddr: 0,
            filesz: eh_offset,
            memsz: eh_offset,
            align: 0x1000,
        },
        Program {
            type_: PT_GNU_EH_FRAME,
            flags: 4,
            offset: eh_offset,
            vaddr: eh_offset,
            filesz: table.len() as u64,
            memsz: table.len() as u64,
            align: 4,
        },
    ];
    elf(0, &programs, &[(eh_offset, &table)])
}
