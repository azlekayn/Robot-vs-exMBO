#![allow(clippy::unwrap_used, clippy::expect_used)]
//! Phase 3 equivalence: `prepare.py` against the Rust step on a synthetic ELF fixture and on
//! the user's real dump. The synthetic case runs on every `cargo test`.

mod common;
mod prepare_fixture;

use std::fs;
use std::path::Path;

use port_core::harness::{assert_equivalent, Case, Compare, Golden};

use common::{empty_template, port, python_script, repo, updating_golden};

fn s(path: &Path) -> String {
    path.display().to_string()
}

fn golden_path() -> std::path::PathBuf {
    repo().join("crates/port-run/tests/equivalence/golden/prepare.json")
}

#[test]
fn prepare_is_byte_identical_on_a_synthetic_elf() {
    let dir = tempfile::tempdir().unwrap();
    let game = prepare_fixture::make_game(dir.path());
    let out = dir.path().join("out");
    let template = empty_template(dir.path(), "out-template");
    let mut case = Case::new("prepare/synthetic", repo())
        .root(&out)
        .restore(&out, &template);
    case.python = python_script("prepare.py", &[s(&game), "--out".into(), s(&out)]);
    case.rust = port("prepare", &[s(&game), "--out".into(), s(&out)]);
    assert_equivalent(&case);
}

/// A dead symlink under `dvdroot_ps4` is skipped like Python's `Path.is_file()`; it must not fail
/// the step or leave partial outputs.
#[cfg(unix)]
#[test]
fn prepare_skips_a_broken_resource_link_like_python() {
    let dir = tempfile::tempdir().unwrap();
    let game = prepare_fixture::make_game(dir.path());
    std::os::unix::fs::symlink(
        "/nonexistent-dvdroot-target",
        game.join("dvdroot_ps4/broken"),
    )
    .unwrap();
    let out = dir.path().join("out");
    let template = empty_template(dir.path(), "out-template");
    let mut case = Case::new("prepare/broken-link", repo())
        .root(&out)
        .restore(&out, &template);
    case.python = python_script("prepare.py", &[s(&game), "--out".into(), s(&out)]);
    case.rust = port("prepare", &[s(&game), "--out".into(), s(&out)]);
    assert_equivalent(&case);
}

#[test]
fn prepare_fails_like_python_on_a_foreign_eboot() {
    let dir = tempfile::tempdir().unwrap();
    let game = prepare_fixture::make_game(dir.path());
    fs::write(game.join("eboot.bin"), b"not an ELF").unwrap();
    let out = dir.path().join("out");
    let template = empty_template(dir.path(), "out-template");
    let mut case = Case::new("prepare/foreign-eboot", repo())
        .root(&out)
        .restore(&out, &template);
    case.stderr = Compare::FailureClass;
    case.python = python_script("prepare.py", &[s(&game), "--out".into(), s(&out)]);
    case.rust = port("prepare", &[s(&game), "--out".into(), s(&out)]);
    assert_equivalent(&case);
}

#[test]
fn real_dump_prepare_matches_python_and_golden() {
    let Some(dump) = common::dump() else {
        eprintln!("real dump absent: skipping prepare equivalence");
        return;
    };
    let game = dump.update.as_deref().unwrap_or(&dump.game);
    let dir = tempfile::tempdir().unwrap();
    let out = dir.path().join("out");
    let template = empty_template(dir.path(), "out-template");
    let mut case = Case::new("prepare/real", repo())
        .root(&out)
        .restore(&out, &template);
    case.python = python_script("prepare.py", &[s(game), "--out".into(), s(&out)]);
    case.rust = port("prepare", &[s(game), "--out".into(), s(&out)]);
    let (python, rust) = assert_equivalent(&case);

    let path = golden_path();
    if updating_golden() || !path.is_file() {
        let mut golden = Golden::from_outcome("prepare", "cusa18758", &python);
        golden.note = "boot.bin = G3PROBE2 + imports + relocations + image".to_string();
        golden.save(&path).unwrap();
    }
    let golden = Golden::load(&path).unwrap();
    let python_differences = golden.compare(&python);
    assert!(
        python_differences.is_empty(),
        "the Python run no longer matches the recorded golden manifest: {python_differences:?}"
    );
    let rust_differences = golden.compare(&rust);
    assert!(
        rust_differences.is_empty(),
        "the Rust run does not match the recorded golden manifest: {rust_differences:?}"
    );
}
