#![allow(clippy::unwrap_used, clippy::expect_used)]
//! Phase 5 equivalence: `isa_rewrite.py` against the Rust step.
//!
//! The Python reference needs the `iced_x86 1.21.0` wheel; when it is not importable the test
//! still checks the Rust output against the recorded golden (and that Python reports why it
//! cannot run). Point `PORT_ICED_X86` at a folder with the extracted wheel (the port's
//! `.agent-work/tmp/icedpy` is used by default) to run both sides.

mod common;

use std::fs;
use std::path::{Path, PathBuf};

use port_core::harness::{compare, run_case, Case, Golden, Outcome};

use common::{empty_template, port, python_script, repo, updating_golden};

fn s(path: &Path) -> String {
    path.display().to_string()
}

fn iced_path() -> PathBuf {
    std::env::var_os("PORT_ICED_X86")
        .map(PathBuf::from)
        .unwrap_or_else(|| repo().join(".agent-work/tmp/icedpy"))
}

/// `isa_rewrite.fixture_code()`: the instructions the C loader test uses.
fn fixture_code() -> Vec<u8> {
    [
        "c4e270f3c9", // blsr ecx, ecx                 JMP
        "0f38f108",
        "90",                 // movbe [rax], ecx; nop         JMP_RELOCATE
        "c4e270f7050c000000", // bextr eax, [rip+0xc], ecx     JMP
        "66f30fbdc1",         // lzcnt ax, cx                  JMP
        "f3480fbcc1",         // tzcnt rax, rcx                JMP
        "0f38f108",
        "ebfe", // movbe [rax], ecx; jmp $       INT3
        "c3",   // ret
    ]
    .iter()
    .flat_map(|hex| {
        (0..hex.len())
            .step_by(2)
            .map(move |at| u8::from_str_radix(&hex[at..at + 2], 16).unwrap())
    })
    .collect()
}

/// A G3PROBE5 image whose only executable segment is the fixture code at 0x1000.
fn fixture_boot_linked() -> Vec<u8> {
    let code = fixture_code();
    let image_start = 0x1000usize;
    let size = (image_start + code.len()) as u64;
    let mut out = Vec::new();
    out.extend_from_slice(b"G3PROBE5");
    for value in [size, 0, 1, 0, 0, 0] {
        out.extend_from_slice(&value.to_le_bytes());
    }
    out.extend_from_slice(&0u64.to_le_bytes()); // procparam
    out.extend_from_slice(&[0u8; 32]); // tls
    out.extend_from_slice(&0u64.to_le_bytes()); // no modules
    out.extend_from_slice(&0u64.to_le_bytes()); // no bindings
    out.extend_from_slice(&(image_start as u64).to_le_bytes());
    out.extend_from_slice(&(code.len() as u64).to_le_bytes());
    out.extend_from_slice(&1u64.to_le_bytes()); // executable
    out.resize(out.len() + image_start, 0);
    out.extend_from_slice(&code);
    out
}

fn assert_case(case: &Case, have_python: bool, golden_path: &Path) -> (Outcome, Outcome) {
    let (python, rust) = run_case(case)
        .unwrap_or_else(|error| panic!("equivalence case {} could not run: {error}", case.name));
    if have_python {
        let differences = compare(case, &python, &rust);
        assert!(differences.is_empty(), "{differences:?}");
    } else {
        assert!(
            python.stdout.contains("iced_x86 is not installed"),
            "Python is expected to report the missing decoder: {}",
            python.stdout
        );
    }
    let path = golden_path;
    if updating_golden() || !path.is_file() {
        let mut golden = Golden::from_outcome("isa-rewrite", &case.name, &rust);
        golden.note = "G3ISA1 table (site offsets, kinds, modes, relocated bytes)".to_string();
        golden.save(path).unwrap();
    }
    let golden = Golden::load(path).unwrap();
    let differences = golden.compare(&rust);
    assert!(
        differences.is_empty(),
        "the Rust run does not match the recorded golden: {differences:?}"
    );
    (python, rust)
}

#[test]
fn isa_rewrite_is_byte_identical_on_the_python_fixture_code() {
    let dir = tempfile::tempdir().unwrap();
    let boot = dir.path().join("boot-linked.bin");
    fs::write(&boot, fixture_boot_linked()).unwrap();
    let out = dir.path().join("out");
    let template = empty_template(dir.path(), "out-template");
    let iced = iced_path();
    let have_python = iced.is_dir();
    let mut case = Case::new("isa-rewrite/fixture", repo())
        .root(&out)
        .restore(&out, &template);
    if have_python {
        case = case.env("PYTHONPATH", iced);
    }
    case.python = python_script("isa_rewrite.py", &[s(&boot), "--out".into(), s(&out)]);
    case.rust = port("isa-rewrite", &[s(&boot), "--out".into(), s(&out)]);
    assert_case(
        &case,
        have_python,
        &repo().join("crates/port-run/tests/equivalence/golden/isa-rewrite.json"),
    );
}

#[test]
fn real_dump_isa_rewrite_matches_python_and_the_golden() {
    let boot = repo().join("out/boot-linked.bin");
    if !boot.is_file() {
        eprintln!("no out/boot-linked.bin: skipping isa-rewrite real-dump equivalence");
        return;
    }
    let dir = tempfile::tempdir().unwrap();
    let out = dir.path().join("out");
    let template = empty_template(dir.path(), "out-template");
    let iced = iced_path();
    let have_python = iced.is_dir();
    let mut case = Case::new("isa-rewrite/real", repo())
        .root(&out)
        .restore(&out, &template);
    if have_python {
        case = case.env("PYTHONPATH", iced);
    }
    case.python = python_script("isa_rewrite.py", &[s(&boot), "--out".into(), s(&out)]);
    case.rust = port("isa-rewrite", &[s(&boot), "--out".into(), s(&out)]);
    let (_, rust) = assert_case(
        &case,
        have_python,
        &repo().join("crates/port-run/tests/equivalence/golden/isa-rewrite-real.json"),
    );
    assert!(rust
        .stdout
        .starts_with("ISA: 2834 sites (MOVBE 812, BMI1 1940"));
}
