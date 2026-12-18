#![allow(clippy::unwrap_used, clippy::expect_used)]
//! Phase 4 equivalence: `link_libc` and `link_modules` against the Python scripts plus a
//! synthetic module case. `prepare.py` is still Python (phase 3 is P1's), so this test uses its
//! `boot.bin` as the shared input, exactly as the plan allows until `prepare` is ported. All
//! outputs go to a tempdir under `.agent-work/tmp`; the dump is read-only.

use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;

use port_core::harness::{assert_equivalent, Case, CommandSpec, Dump};

const BOOT_SHA256: &str = "9fde724decc6362a05ce68344d3a9cf039be927da3d0e93ab5d311ff053fb38b";

fn repo() -> PathBuf {
    Path::new(env!("CARGO_MANIFEST_DIR"))
        .parent()
        .and_then(Path::parent)
        .expect("crates/port-run is two levels below the repository root")
        .to_path_buf()
}

fn python() -> PathBuf {
    std::env::var_os("PORT_PYTHON")
        .map(PathBuf::from)
        .unwrap_or_else(|| PathBuf::from("python3"))
}

fn port(step: &str, args: &[String]) -> CommandSpec {
    let program = option_env!("CARGO_BIN_EXE_exmbo-run").unwrap_or("exmbo-run");
    let mut all = vec![step.to_string()];
    all.extend(args.iter().cloned());
    CommandSpec::new(program).args(all)
}

fn python_script(name: &str, args: &[String]) -> CommandSpec {
    let mut all = vec![repo().join("scripts").join(name).display().to_string()];
    all.extend(args.iter().cloned());
    CommandSpec::new(python()).args(all)
}

fn dump() -> Option<Dump> {
    port_core::harness::real_dump(&repo())
}

fn s(path: &Path) -> String {
    path.display().to_string()
}

/// Run the Python `prepare.py` for the link steps' shared `boot.bin`. With the dump present a
/// failure is a test failure, not a skip; the input hash is part of the contract.
fn prepared_boot(game: &Path) -> (tempfile::TempDir, PathBuf) {
    let dir = tempfile::tempdir().unwrap();
    let prepared = dir.path().join("prepared");
    let output = Command::new(python())
        .arg(repo().join("scripts/prepare.py"))
        .arg(game)
        .arg("--out")
        .arg(&prepared)
        .env("PYTHONDONTWRITEBYTECODE", "1")
        .output()
        .expect("python prepare.py could not start");
    assert!(
        output.status.success(),
        "python prepare.py failed: {}",
        String::from_utf8_lossy(&output.stderr)
    );
    let boot = prepared.join("boot.bin");
    assert!(boot.is_file(), "prepare.py wrote no boot.bin");
    let data = fs::read(&boot).unwrap();
    assert_eq!(
        port_core::link_module::hex_digest(&data),
        BOOT_SHA256,
        "prepare.py produced a different boot.bin"
    );
    (dir, boot)
}

fn file_hash(outcome: &port_core::harness::Outcome, root: usize) -> Option<String> {
    outcome
        .files
        .iter()
        .find(|file| file.path == root.to_string())
        .and_then(|file| file.sha256.clone())
}

fn link_game(dump: &Dump) -> &Path {
    dump.update.as_deref().unwrap_or(&dump.game)
}

#[test]
fn real_dump_link_libc_matches_python_and_the_golden() {
    let Some(dump) = dump() else {
        eprintln!("real dump absent: skipping link_libc equivalence");
        return;
    };
    let game = link_game(&dump);
    let (_prepared, boot) = prepared_boot(game);
    let dir = tempfile::tempdir().unwrap();
    let out = dir.path().join("out");
    let template = dir.path().join("template");
    fs::create_dir_all(&template).unwrap();
    fs::copy(&boot, template.join("boot.bin")).unwrap();
    let args = [s(game), "--out".into(), s(&out)];
    let mut case = Case::new("link_libc/real", repo())
        .root(out.join("boot-libc.bin"))
        .root(out.join("libc-link.json"))
        .root(&out)
        .restore(&out, &template);
    case.python = python_script("link_libc.py", &args);
    case.rust = port("link-libc", &args);
    let (python, rust) = assert_equivalent(&case);
    assert_eq!(
        file_hash(&python, 0).as_deref(),
        Some("a54958f20b92519808bda9b9ccdcff69d322a5846503251a2cce609600674334")
    );
    // The text goldens are LF on the Linux reference; Windows writes the same JSON with CRLF.
    #[cfg(not(windows))]
    assert_eq!(
        file_hash(&python, 1).as_deref(),
        Some("8461079b20e21b4a2a483e71941a434cf4f5230cdd0bfc00eb0c268d5f4a7710")
    );
    assert_eq!(file_hash(&rust, 0), file_hash(&python, 0));
    assert_eq!(file_hash(&rust, 1), file_hash(&python, 1));
}

#[test]
fn real_dump_link_modules_matches_python_and_the_golden() {
    let Some(dump) = dump() else {
        eprintln!("real dump absent: skipping link_modules equivalence");
        return;
    };
    let game = link_game(&dump);
    // The dump's profile says which bundled modules the eboot needs; use exactly that set.
    let modules: Vec<String> = port_core::steps::game_profiles::profile(game)
        .modules
        .iter()
        .map(|name| (*name).to_string())
        .collect();
    assert_eq!(
        modules,
        vec![
            "libc.prx".to_string(),
            "libSceFios2.prx".to_string(),
            "libSceNpToolkit2.prx".to_string()
        ],
        "the user's dump loads these bundled modules"
    );
    let (_prepared, boot) = prepared_boot(game);
    let dir = tempfile::tempdir().unwrap();
    let out = dir.path().join("out");
    let template = dir.path().join("template");
    let mut module_args = vec!["--modules".to_string()];
    module_args.extend(modules.iter().cloned());
    let mut rust_args = vec![s(game), "--out".into(), s(&out)];
    rust_args.extend(module_args.iter().cloned());
    let mut python_args = vec![s(game), "--out".into(), s(&out)];
    python_args.extend(module_args.iter().cloned());

    let mut case = Case::new("link_modules/real", repo())
        .root(out.join("boot-linked.bin"))
        .root(out.join("link.json"))
        .root(&out)
        .restore(&out, &template);
    fs::create_dir_all(&template).unwrap();
    fs::copy(&boot, template.join("boot.bin")).unwrap();
    case.python = python_script("link_modules.py", &python_args);
    case.rust = port("link-modules", &rust_args);
    let (python, rust) = assert_equivalent(&case);
    assert_eq!(
        file_hash(&python, 0).as_deref(),
        Some("b1aa77094b572004ef2b7e9ac285fa5debe4964dcd032852cf99370dd686c426")
    );
    #[cfg(not(windows))]
    assert_eq!(
        file_hash(&python, 1).as_deref(),
        Some("acaff6cd3cd116bbea43dc63be986b1e2d1261bd0a760a5d6e15b8d448c486c4")
    );
    assert_eq!(file_hash(&rust, 0), file_hash(&python, 0));
    assert_eq!(file_hash(&rust, 1), file_hash(&python, 1));
}

#[test]
fn explicit_empty_modules_links_zero_modules() {
    let Some(dump) = dump() else {
        eprintln!("real dump absent: skipping empty --modules equivalence");
        return;
    };
    let game = link_game(&dump);
    let (_prepared, boot) = prepared_boot(game);
    let dir = tempfile::tempdir().unwrap();
    let out = dir.path().join("out");
    let template = dir.path().join("template");
    let args = [s(game), "--out".into(), s(&out), "--modules".into()];
    let mut case = Case::new("link_modules/empty", repo())
        .root(out.join("boot-linked.bin"))
        .root(out.join("link.json"))
        .root(&out)
        .restore(&out, &template);
    fs::create_dir_all(&template).unwrap();
    fs::copy(&boot, template.join("boot.bin")).unwrap();
    case.python = python_script("link_modules.py", &args);
    case.rust = port("link-modules", &args);
    assert_equivalent(&case);
    let report = fs::read_to_string(out.join("link.json")).unwrap();
    assert!(
        report.contains("\"modules\": []"),
        "explicit --modules must link no modules: {report}"
    );
}

fn put_u16(data: &mut [u8], at: usize, value: u16) {
    data[at..at + 2].copy_from_slice(&value.to_le_bytes());
}

fn put_u32(data: &mut [u8], at: usize, value: u32) {
    data[at..at + 4].copy_from_slice(&value.to_le_bytes());
}

fn put_u64(data: &mut [u8], at: usize, value: u64) {
    data[at..at + 8].copy_from_slice(&value.to_le_bytes());
}

#[allow(clippy::too_many_arguments)]
fn program_header(
    data: &mut [u8],
    index: usize,
    kind: u32,
    flags: u32,
    offset: u64,
    vaddr: u64,
    filesz: u64,
    memsz: u64,
    align: u64,
) {
    let at = 160 + index * 56;
    put_u32(data, at, kind);
    put_u32(data, at + 4, flags);
    put_u64(data, at + 8, offset);
    put_u64(data, at + 16, vaddr);
    put_u64(data, at + 32, filesz);
    put_u64(data, at + 40, memsz);
    put_u64(data, at + 48, align);
}

/// A SELF module shaped like the Python `self_fixture`: one load segment, a blob with strings,
/// symbols and (for libc) one `SHN_ABS` relocation whose value is `0x1234`.
fn module_fixture(main: bool) -> Vec<u8> {
    let mut data = vec![0u8; 0x3a0];
    data[..4].copy_from_slice(b"O\x15=\x1d");
    put_u16(&mut data, 24, 2);
    for (index, values) in [[0x800u64, 0x200, 16, 16], [0x100800, 0x220, 0x160, 0x160]]
        .iter()
        .enumerate()
    {
        let at = 32 + index * 32;
        for (field, value) in values.iter().enumerate() {
            put_u64(&mut data, at + field * 8, *value);
        }
    }
    data[96..103].copy_from_slice(b"\x7fELF\x02\x01\x01");
    put_u16(&mut data, 96 + 16, 0xfe18);
    put_u16(&mut data, 96 + 18, 62);
    put_u32(&mut data, 96 + 20, 1);
    put_u64(&mut data, 96 + 32, 64);
    put_u16(&mut data, 96 + 52, 64);
    put_u16(&mut data, 96 + 54, 56);
    put_u16(&mut data, 96 + 56, 4);
    program_header(&mut data, 0, 1, 5, 0x1000, 0, 16, 16, 0x1000);
    program_header(&mut data, 1, 0x6100_0000, 4, 0x2000, 0, 0x160, 0, 16);
    program_header(&mut data, 2, 2, 4, 0x20b0, 0, 176, 176, 8);
    if main {
        program_header(&mut data, 3, 0x6100_0001, 4, 0, 0x30, 0, 0, 1);
    } else {
        // TLS descriptor offset lies inside the load segment; zero template.
        program_header(&mut data, 3, 7, 4, 0, 8, 0, 0, 1);
    }
    data[0x220..0x230].copy_from_slice(b"bzQExy189ZI#C#A\0");
    data[0x230..0x235].copy_from_slice(b"libc\0");
    // Symbol 0: function, section 1. Symbol 1 (libc only): absolute object, value 0x1234.
    data[0x264] = 0x12;
    put_u16(&mut data, 0x266, 1);
    put_u64(&mut data, 0x270, 1);
    if !main {
        put_u32(&mut data, 0x278, 15); // the empty string at the end of "bzQExy189ZI#C#A"
        data[0x278 + 4] = 0x11;
        put_u16(&mut data, 0x278 + 6, 0xfff1);
        put_u64(&mut data, 0x278 + 8, 0x1234);
        put_u64(&mut data, 0x278 + 16, 1);
        // One RELA relocation: target 0, kind 1, symbol 1, addend 0.
        put_u64(&mut data, 0x290, 0);
        put_u64(&mut data, 0x298, 1 | (1u64 << 32));
        put_u64(&mut data, 0x2a0, 0);
    }
    let libc = (1u64 << 32) | 16;
    let tags = vec![
        (0x6100_0035u64, 0u64),
        (0x6100_0037, 32),
        (0x6100_0039, 64),
        (0x6100_003f, if main { 24 } else { 48 }),
        (0x6100_0029, 0),
        (0x6100_002d, 0),
        (0x6100_002f, if main { 0 } else { 112 }),
        (0x6100_0031, if main { 0 } else { 24 }),
        (0x6100_0013, (2u64 << 48) | libc),
        (0x6100_000d, libc),
        (12, 0),
    ];
    for (index, (tag, value)) in tags.iter().enumerate() {
        put_u64(&mut data, 0x2d0 + index * 16, *tag);
        put_u64(&mut data, 0x2d0 + index * 16 + 8, *value);
    }
    data
}

/// A G3PROBE2 package with one segment and no imports/relocations, so 0xf000 bytes puts the
/// libc base at exactly 0x10000.
fn boot_fixture() -> Vec<u8> {
    let image = vec![0u8; 0xf000];
    let mut out = Vec::new();
    out.extend_from_slice(b"G3PROBE2");
    for value in [image.len() as u64, 0, 1, 0, 0, 1] {
        out.extend_from_slice(&value.to_le_bytes());
    }
    out.extend_from_slice(&0u64.to_le_bytes());
    out.extend_from_slice(&(image.len() as u64).to_le_bytes());
    out.extend_from_slice(&5u64.to_le_bytes());
    out.extend_from_slice(&image);
    out
}

#[test]
fn absolute_relocation_is_not_biased_by_the_module_base() {
    let dir = tempfile::tempdir().unwrap();
    let game = dir.path().join("game");
    fs::create_dir_all(game.join("sce_module")).unwrap();
    fs::write(game.join("eboot.bin"), module_fixture(true)).unwrap();
    fs::write(game.join("sce_module/libc.prx"), module_fixture(false)).unwrap();
    let template = dir.path().join("template");
    fs::create_dir_all(&template).unwrap();
    fs::write(template.join("boot.bin"), boot_fixture()).unwrap();
    let out = dir.path().join("out");
    let args = [s(&game), "--out".into(), s(&out)];
    let mut case = Case::new("link_libc/absolute", repo())
        .root(out.join("boot-libc.bin"))
        .root(out.join("libc-link.json"))
        .root(&out)
        .restore(&out, &template);
    case.python = python_script("link_libc.py", &args);
    case.rust = port("link-libc", &args);
    assert_equivalent(&case);

    let binary = fs::read(out.join("boot-libc.bin")).unwrap();
    let base = u64::from_le_bytes(binary[56..64].try_into().unwrap());
    assert_eq!(base, 0x10000);
    let size = u64::from_le_bytes(binary[8..16].try_into().unwrap());
    let image = &binary[binary.len() - size as usize..];
    assert_eq!(
        u64::from_le_bytes(image[0x10000..0x10008].try_into().unwrap()),
        0x1234
    );
}

/// The last PS4 page: a module whose memory size ends 32 bytes into its final 16 KiB page still
/// gets that page (the guest writes in the padding), so the linker rounds the segment row and
/// pads the image to the same page. Python and Rust must write the same bytes: run both real
/// implementations on the same synthetic inputs and also check the shape they agree on.
#[test]
fn page_rounding_matches_python_on_a_partial_final_page() {
    let dir = tempfile::tempdir().unwrap();
    let game = dir.path().join("game");
    fs::create_dir_all(game.join("sce_module")).unwrap();
    fs::write(game.join("eboot.bin"), module_fixture(true)).unwrap();
    let mut module = module_fixture(false);
    // The fixture's one load segment, but its memory size ends 32 bytes into the next page.
    program_header(&mut module, 0, 1, 5, 0x1000, 0, 16, 0x4020, 0x1000);
    fs::write(game.join("sce_module/libc.prx"), module).unwrap();
    let template = dir.path().join("template");
    fs::create_dir_all(&template).unwrap();
    fs::write(template.join("boot.bin"), boot_fixture()).unwrap();
    let out = dir.path().join("out");
    let args = [
        s(&game),
        "--out".into(),
        s(&out),
        "--modules".into(),
        "libc.prx".into(),
    ];
    let mut case = Case::new("link_modules/page-rounding", repo())
        .root(out.join("boot-linked.bin"))
        .root(out.join("link.json"))
        .root(&out)
        .restore(&out, &template);
    case.python = python_script("link_modules.py", &args);
    case.rust = port("link-modules", &args);
    assert_equivalent(&case);

    let binary = fs::read(out.join("boot-linked.bin")).unwrap();
    let linked = port_core::boot_linked::read(&binary, "boot-linked.bin").unwrap();
    assert_eq!(
        linked.segments,
        vec![[0, 0x10000, 5], [0x10000, 0x8000, 5]],
        "each row covers whole 16 KiB pages (0xf000 -> 0x10000, 0x4020 -> 0x8000)"
    );
    assert_eq!(
        linked.layout.size, 0x18000,
        "the image carries the module row's final page (0x14020 -> 0x18000)"
    );
}
