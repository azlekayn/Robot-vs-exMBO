#![allow(clippy::unwrap_used, clippy::expect_used)]
//! Phase 5 equivalence: `function_starts.py` against the Rust step, on a synthetic ELF and on the
//! user's dump. The Windows-only caller does not change the file format.

mod common;
mod prepare_fixture;

use std::fs;
use std::path::{Path, PathBuf};

use port_core::harness::{assert_equivalent, Case, Golden};

use common::{port, python_script, repo, updating_golden};

fn s(path: &Path) -> String {
    path.display().to_string()
}

/// A minimal G3PROBE5 with one linked module at `base` and a 0x1000-byte zero image.
fn boot_linked(base: u64) -> Vec<u8> {
    let mut out = Vec::new();
    out.extend_from_slice(b"G3PROBE5");
    for value in [0x1000u64, 0, 1, 0, 0, 0] {
        out.extend_from_slice(&value.to_le_bytes());
    }
    out.extend_from_slice(&0u64.to_le_bytes()); // procparam
    out.extend_from_slice(&[0u8; 32]); // tls
    out.extend_from_slice(&1u64.to_le_bytes()); // one module
    out.extend_from_slice(&base.to_le_bytes());
    out.extend_from_slice(&[0u8; 6 * 8]); // the rest of the seven-field module row
    out.extend_from_slice(&0u64.to_le_bytes()); // bindings
    out.extend_from_slice(&0u64.to_le_bytes());
    out.extend_from_slice(&0x1000u64.to_le_bytes());
    out.extend_from_slice(&1u64.to_le_bytes());
    out.extend_from_slice(&[0u8; 0x1000]);
    out
}

fn synthetic_game(root: &Path) -> (PathBuf, PathBuf) {
    let game = root.join("CUSA18758");
    fs::create_dir_all(game.join("sce_module")).unwrap();
    fs::write(
        game.join("eboot.bin"),
        prepare_fixture::eh_frame_elf(&[0x10, 0x1500, 0xff0]),
    )
    .unwrap();
    fs::write(
        game.join("sce_module/libc.prx"),
        prepare_fixture::eh_frame_elf(&[0x100, 0x800]),
    )
    .unwrap();
    let out = root.join("out");
    fs::create_dir_all(&out).unwrap();
    fs::write(out.join("boot-linked.bin"), boot_linked(0x4000_0000)).unwrap();
    (game, out)
}

fn golden(name: &str, python: &port_core::harness::Outcome, rust: &port_core::harness::Outcome) {
    let path = repo()
        .join("crates/port-run/tests/equivalence/golden")
        .join(name);
    if updating_golden() || !path.is_file() {
        let mut manifest = Golden::from_outcome("function-starts", name, python);
        manifest.note = "BBFUNC01 + sorted unique image offsets".to_string();
        manifest.save(&path).unwrap();
    }
    let manifest = Golden::load(&path).unwrap();
    assert!(
        manifest.compare(python).is_empty(),
        "the Python run no longer matches {name}: {:?}",
        manifest.compare(python)
    );
    assert!(
        manifest.compare(rust).is_empty(),
        "the Rust run does not match {name}: {:?}",
        manifest.compare(rust)
    );
}

#[test]
fn function_starts_matches_python_on_a_synthetic_elf() {
    let dir = tempfile::tempdir().unwrap();
    let (game, out) = synthetic_game(dir.path());
    let mut case = Case::new("function-starts/synthetic", repo()).root(out.join("functions.bin"));
    case.python = python_script(
        "function_starts.py",
        &[
            s(&game),
            "--out".into(),
            s(&out),
            "--modules".into(),
            "libc.prx".into(),
        ],
    );
    case.rust = port(
        "function-starts",
        &[
            s(&game),
            "--out".into(),
            s(&out),
            "--modules".into(),
            "libc.prx".into(),
        ],
    );
    let (python, rust) = assert_equivalent(&case);
    let bytes = fs::read(out.join("functions.bin")).unwrap();
    assert_eq!(&bytes[..8], b"BBFUNC01");
    golden("function-starts.json", &python, &rust);
}

#[test]
fn real_dump_function_starts_matches_the_base_dump() {
    let Some(dump) = common::dump() else {
        eprintln!("real dump absent: skipping base-dump function-starts equivalence");
        return;
    };
    let boot = repo().join("out/boot-linked.bin");
    if !boot.is_file() {
        eprintln!("no out/boot-linked.bin: skipping base-dump function-starts equivalence");
        return;
    }
    let dir = tempfile::tempdir().unwrap();
    let out = dir.path().join("out");
    fs::create_dir_all(&out).unwrap();
    fs::copy(&boot, out.join("boot-linked.bin")).unwrap();
    let mut case = Case::new("function-starts/base", repo()).root(out.join("functions.bin"));
    let modules = ["libc.prx", "libSceFios2.prx", "libSceNpToolkit2.prx"];
    let mut args = vec![s(&dump.game), "--out".into(), s(&out), "--modules".into()];
    args.extend(modules.iter().map(|module| module.to_string()));
    case.python = python_script("function_starts.py", &args);
    case.rust = port("function-starts", &args);
    let (python, rust) = assert_equivalent(&case);
    assert!(rust.stdout.starts_with("Functions: 50153 starts"));
    golden("function-starts-base.json", &python, &rust);
}

#[test]
fn real_dump_function_starts_matches_python_and_the_golden() {
    let Some(dump) = common::dump() else {
        eprintln!("real dump absent: skipping function-starts equivalence");
        return;
    };
    let boot = repo().join("out/boot-linked.bin");
    if !boot.is_file() {
        eprintln!("no out/boot-linked.bin: skipping function-starts real-dump equivalence");
        return;
    }
    let game = dump.update.as_deref().unwrap_or(&dump.game);
    let dir = tempfile::tempdir().unwrap();
    let out = dir.path().join("out");
    fs::create_dir_all(&out).unwrap();
    fs::copy(&boot, out.join("boot-linked.bin")).unwrap();
    let mut case = Case::new("function-starts/real", repo()).root(out.join("functions.bin"));
    let modules = ["libc.prx", "libSceFios2.prx", "libSceNpToolkit2.prx"];
    let mut args = vec![s(game), "--out".into(), s(&out), "--modules".into()];
    args.extend(modules.iter().map(|module| module.to_string()));
    case.python = python_script("function_starts.py", &args);
    case.rust = port("function-starts", &args);
    let (python, rust) = assert_equivalent(&case);
    assert!(rust.stdout.starts_with("Functions: 53267 starts"));
    golden("function-starts-real.json", &python, &rust);
}
