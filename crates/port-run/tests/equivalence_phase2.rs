#![allow(clippy::unwrap_used, clippy::expect_used)]
//! Phase 2 equivalence: `boot_linked` and `patches` against the Python implementations.
//!
//! The synthetic compile case runs on every `cargo test`; the real-dump cases are skipped when
//! the user's dump is absent. All outputs go to a tempdir under `.agent-work/tmp`.

use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;

use port_core::harness::{assert_equivalent, Case, CommandSpec, Dump};
use port_core::patches::game_patch_metas;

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
    let mut all = vec![step.to_string()];
    all.extend(args.iter().cloned());
    let program = option_env!("CARGO_BIN_EXE_exmbo-run").unwrap_or("exmbo-run");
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

fn empty_template(root: &Path, name: &str) -> PathBuf {
    let path = root.join(name);
    fs::create_dir_all(&path).unwrap();
    path
}

fn write(path: &Path, text: &str) {
    if let Some(parent) = path.parent() {
        fs::create_dir_all(parent).unwrap();
    }
    fs::write(path, text).unwrap();
}

fn s(path: &Path) -> String {
    path.display().to_string()
}

/// `python3 tests/python/phase2.py <repo> <module> <command> ...`.
fn phase2_python(module: &str, command: &str, args: &[String]) -> CommandSpec {
    let mut all = vec![
        repo()
            .join("crates/port-run/tests/python/phase2.py")
            .display()
            .to_string(),
        repo().display().to_string(),
        module.to_string(),
        command.to_string(),
    ];
    all.extend(args.iter().cloned());
    CommandSpec::new(python()).args(all)
}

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
  <Metadata Name="Data" AppVer="01.47">
    <PatchList><Line Type="bytes32" Address="0x402000" Target="variable" Value="0x2"/></PatchList>
    <Target Name="variable" Address="0x402000" Pattern="44 89 35 ?? ?? ?? ?? c6" At="3" Ref="1"/>
  </Metadata>
</Patch>"#;

fn signature_image() -> Vec<u8> {
    let mut image = vec![0u8; 0x400];
    image[0x40..0x46].copy_from_slice(&from_hex("112233445566"));
    image[0x80..0x85].copy_from_slice(&from_hex("aabbccddee"));
    let displacement = (0x300i32 - 0x205).to_le_bytes();
    image[0x200..0x207]
        .copy_from_slice(&[&from_hex("e9")[..], &displacement, &from_hex("7788")].concat());
    let displacement = (0x3f0i32 - 0x287).to_le_bytes();
    image[0x280..0x288]
        .copy_from_slice(&[&from_hex("448935")[..], &displacement, &[0xc6]].concat());
    image
}

fn from_hex(text: &str) -> Vec<u8> {
    (0..text.len())
        .step_by(2)
        .map(|index| u8::from_str_radix(&text[index..index + 2], 16).unwrap())
        .collect()
}

fn elf_with_load(vaddr: u64, image: &[u8]) -> Vec<u8> {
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
    elf[PHOFF..PHOFF + 4].copy_from_slice(&1u32.to_le_bytes());
    elf[PHOFF + 4..PHOFF + 8].copy_from_slice(&5u32.to_le_bytes());
    elf[PHOFF + 8..PHOFF + 16].copy_from_slice(&(offset as u64).to_le_bytes());
    elf[PHOFF + 16..PHOFF + 24].copy_from_slice(&vaddr.to_le_bytes());
    elf[PHOFF + 32..PHOFF + 40].copy_from_slice(&(image.len() as u64).to_le_bytes());
    elf[PHOFF + 40..PHOFF + 48].copy_from_slice(&(image.len() as u64).to_le_bytes());
    elf.extend_from_slice(image);
    elf
}

fn elf_with_image(image: &[u8]) -> Vec<u8> {
    elf_with_load(0, image)
}

#[test]
fn patches_compile_is_byte_identical_on_synthetic_signatures() {
    let dir = tempfile::tempdir().unwrap();
    let root = dir.path();
    let xml = root.join("patches.xml");
    let elf = root.join("eboot.elf");
    let out = root.join("out");
    write(&xml, SIGNATURES);
    fs::write(&elf, elf_with_image(&signature_image())).unwrap();
    let names = "Found;Call;Missing;Season;Data".to_string();
    let mut case = Case::new("patches/compile-synthetic", repo()).root(&out);
    case.python = phase2_python(
        "patches",
        "compile",
        &[
            "--xml".into(),
            s(&xml),
            "--elf".into(),
            s(&elf),
            "--out".into(),
            s(&out),
            "--names".into(),
            names.clone(),
        ],
    );
    case.rust = port(
        "patches",
        &[
            "compile".into(),
            "--xml".into(),
            s(&xml),
            "--elf".into(),
            s(&elf),
            "--out".into(),
            s(&out),
            "--names".into(),
            names,
        ],
    );
    assert_equivalent(&case);
}

#[test]
fn high_vaddr_patches_compile_is_byte_identical_to_python() {
    // A valid sparse PT_LOAD (p_vaddr 0x100000, 0x100 file bytes) makes a 1 MiB image that is
    // larger than the 512-byte ELF. Python accepts it; the Rust image must too.
    let dir = tempfile::tempdir().unwrap();
    let root = dir.path();
    let xml = root.join("patches.xml");
    let elf = root.join("eboot.elf");
    let out = root.join("out");
    write(
        &xml,
        r#"<Patch><Metadata Name="High" AppVer="01.47"><PatchList>
<Line Type="bytes" Address="0x500000" Value="90"/></PatchList></Metadata></Patch>"#,
    );
    let mut image = vec![0u8; 0x100];
    image[0] = 0x11;
    fs::write(&elf, elf_with_load(0x100000, &image)).unwrap();
    let args = [
        "--xml".to_string(),
        s(&xml),
        "--elf".to_string(),
        s(&elf),
        "--out".to_string(),
        s(&out),
        "--names".to_string(),
        "High".to_string(),
    ];
    let mut rust_args = vec!["compile".to_string()];
    rust_args.extend(args.iter().cloned());
    let mut case = Case::new("patches/high-vaddr", repo()).root(&out);
    case.python = phase2_python("patches", "compile", &args);
    case.rust = port("patches", &rust_args);
    assert_equivalent(&case);
}

#[test]
fn boot_linked_summary_matches_python() {
    let file = repo().join("out/boot-linked.bin");
    if !file.is_file() {
        eprintln!("no out/boot-linked.bin: skipping boot-linked equivalence");
        return;
    }
    let mut case = Case::new("boot_linked/summary", repo());
    case.python = phase2_python("boot_linked", "summary", &[s(&file)]);
    case.rust = port("boot-linked", &[s(&file)]);
    assert_equivalent(&case);
}

/// Run the Rust `prepare` (phase 3) to get the `eboot.elf` both implementations compile against.
/// Returns the tempdir that owns it and the file. A prepare failure fails the test instead of
/// silently skipping it (the real-dump check above already skipped an absent dump).
fn prepared_eboot(game: &Path) -> (tempfile::TempDir, PathBuf) {
    let dir = tempfile::tempdir().unwrap();
    let out = dir.path().join("prepared");
    let spec = port("prepare", &[s(game), "--out".into(), s(&out)]);
    let output = Command::new(&spec.program)
        .args(&spec.args)
        .output()
        .expect("run exmbo-run prepare");
    assert!(
        output.status.success(),
        "Rust prepare failed: {}",
        String::from_utf8_lossy(&output.stderr).trim()
    );
    let elf = out.join("eboot.elf");
    assert!(elf.is_file(), "Rust prepare did not produce eboot.elf");
    (dir, elf)
}

#[test]
fn real_dump_patches_runtime_matches_python_and_the_default_golden() {
    let Some(dump) = dump() else {
        eprintln!("real dump absent: skipping patches runtime equivalence");
        return;
    };
    let game = dump.update.as_deref().unwrap_or(&dump.game);
    let (_prepared, elf) = prepared_eboot(game);
    let dir = tempfile::tempdir().unwrap();
    let template = dir.path().join("template");
    fs::create_dir_all(&template).unwrap();
    fs::copy(&elf, template.join("eboot.elf")).unwrap();
    let out = dir.path().join("out");
    let mut case = Case::new("patches/real-default", repo())
        .root(out.join("patches.bin"))
        .root(out.join("patch_status.json"))
        .restore(&out, &template);
    case.python = python_script(
        "patches.py",
        &["--out".into(), s(&out), "--game-dir".into(), s(game)],
    );
    case.rust = port(
        "patches",
        &[
            "--out".into(),
            s(&out),
            "--game-dir".into(),
            s(game),
            "--port-dir".into(),
            s(&repo()),
        ],
    );
    let (python, rust) = assert_equivalent(&case);
    // Root 0 is `patches.bin`; the harness indexes compared roots, not their file names.
    let hash = |outcome: &port_core::harness::Outcome, index: usize| {
        outcome
            .files
            .iter()
            .find(|file| file.path == index.to_string())
            .and_then(|file| file.sha256.clone())
    };
    assert_eq!(
        hash(&python, 0).as_deref(),
        Some("b06dcebe9888e312d5442fa55fa1c3ec8d27e85de380bc85bde70cd7cc88d038")
    );
    assert_eq!(hash(&rust, 0), hash(&python, 0));
}

#[test]
fn real_dump_all_patches_compile_reproduces_the_all_line_goldens() {
    let Some(dump) = dump() else {
        eprintln!("real dump absent: skipping patches all-lines equivalence");
        return;
    };
    let game = dump.update.as_deref().unwrap_or(&dump.game);
    let (_prepared, elf) = prepared_eboot(game);
    let xml = repo().join("patches/MBON.xml");
    let names: Vec<String> = game_patch_metas(&xml, "01.15")
        .expect("MBON.xml")
        .into_iter()
        .map(|meta| meta.name)
        .collect();
    let names = names.join(";");
    let dir = tempfile::tempdir().unwrap();
    let out = dir.path().join("out");
    let mut case = Case::new("patches/real-all-lines", repo())
        .root(out.join("patches.bin"))
        .root(out.join("patched.bin"))
        .root(out.join("skipped.json"));
    case.python = phase2_python(
        "patches",
        "compile",
        &[
            "--xml".into(),
            s(&xml),
            "--elf".into(),
            s(&elf),
            "--out".into(),
            s(&out),
            "--names".into(),
            names.clone(),
        ],
    );
    case.rust = port(
        "patches",
        &[
            "compile".into(),
            "--xml".into(),
            s(&xml),
            "--elf".into(),
            s(&elf),
            "--out".into(),
            s(&out),
            "--names".into(),
            names,
        ],
    );
    let (python, rust) = assert_equivalent(&case);
    // Root 0 = patches.bin, root 1 = patched.bin, root 2 = skipped.json.
    let hash = |outcome: &port_core::harness::Outcome, index: usize| {
        outcome
            .files
            .iter()
            .find(|file| file.path == index.to_string())
            .and_then(|file| file.sha256.clone())
    };
    assert_eq!(
        hash(&python, 0).as_deref(),
        Some("7ae2d93a1f819fdde729c640870b333cef223afa0db80ad022ba284b3acba5e8")
    );
    assert_eq!(
        hash(&python, 1).as_deref(),
        Some("e5001cd7cbc8fd2f1253a8526942b956fc007bf72c382a4ea034ade4fe350286")
    );
    assert_eq!(hash(&rust, 0), hash(&python, 0));
    assert_eq!(hash(&rust, 1), hash(&python, 1));
}

#[test]
fn patches_runtime_refuses_a_01_00_dump_like_python() {
    let Some(dump) = dump() else {
        return;
    };
    // The base dump is 01.00 and has no update applied; patches.py refuses it before reading
    // eboot.elf, so the fixture only needs an output folder.
    let dir = tempfile::tempdir().unwrap();
    let out = dir.path().join("out");
    let template = empty_template(dir.path(), "template");
    let mut case = Case::new("patches/real-version-refusal", repo())
        .root(out.join("patches.bin"))
        .root(out.join("patch_status.json"))
        .restore(&out, &template);
    case.python = python_script(
        "patches.py",
        &["--out".into(), s(&out), "--game-dir".into(), s(&dump.game)],
    );
    case.rust = port(
        "patches",
        &[
            "--out".into(),
            s(&out),
            "--game-dir".into(),
            s(&dump.game),
            "--port-dir".into(),
            s(&repo()),
        ],
    );
    assert_equivalent(&case);
}
