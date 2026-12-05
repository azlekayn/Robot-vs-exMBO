#![allow(clippy::unwrap_used, clippy::expect_used)]
//! Fixtures and command builders shared by the equivalence tests. Test-only, never shipped.
#![allow(dead_code)]

use std::fs;
use std::path::{Path, PathBuf};

use port_core::harness::{CommandSpec, Dump};

pub fn repo() -> PathBuf {
    Path::new(env!("CARGO_MANIFEST_DIR"))
        .parent()
        .and_then(Path::parent)
        .expect("crates/port-run is two levels below the repository root")
        .to_path_buf()
}

pub fn python() -> PathBuf {
    std::env::var_os("PORT_PYTHON")
        .map(PathBuf::from)
        .unwrap_or_else(|| PathBuf::from("python3"))
}

pub fn rust() -> PathBuf {
    PathBuf::from(env!("CARGO_BIN_EXE_exmbo-run"))
}

/// Prefix the script with `PORT_PYTHON_WRAPPER` when a run needs one (the Wine test run uses a
/// wrapper that makes symlink creation fail, exercising the junction/mirror fallback).
fn with_wrapper(mut argv: Vec<String>) -> Vec<String> {
    if let Some(wrapper) = std::env::var_os("PORT_PYTHON_WRAPPER") {
        argv.insert(0, PathBuf::from(wrapper).display().to_string());
    }
    argv
}

/// `python3 <repo>/scripts/<name>.py <args...>`.
pub fn python_script(name: &str, args: &[String]) -> CommandSpec {
    let mut all = vec![repo().join("scripts").join(name).display().to_string()];
    all.extend(args.iter().cloned());
    CommandSpec::new(python()).args(with_wrapper(all))
}

/// `python3 tests/python/driver.py <repo> <module> <command> ...`.
pub fn python_driver(module: &str, command: &str, args: &[String]) -> CommandSpec {
    let mut all = vec![
        repo()
            .join("crates/port-run/tests/python/driver.py")
            .display()
            .to_string(),
        repo().display().to_string(),
        module.to_string(),
        command.to_string(),
    ];
    all.extend(args.iter().cloned());
    CommandSpec::new(python()).args(with_wrapper(all))
}

/// `exmbo-run <step> ...`.
pub fn port(step: &str, args: &[String]) -> CommandSpec {
    let mut all = vec![step.to_string()];
    all.extend(args.iter().cloned());
    CommandSpec::new(rust()).args(all)
}

/// A game folder with a valid `param.sfo`, an eboot and the two default modules.
pub fn make_game(root: &Path, title: &str) -> PathBuf {
    let game = root.join(title);
    fs::create_dir_all(game.join("sce_sys")).unwrap();
    fs::create_dir_all(game.join("sce_module")).unwrap();
    fs::write(game.join("sce_sys/param.sfo"), sample_sfo(title, 7)).unwrap();
    fs::write(game.join("eboot.bin"), b"eboot").unwrap();
    fs::write(game.join("sce_module/libc.prx"), b"libc").unwrap();
    fs::write(game.join("sce_module/libSceFios2.prx"), b"fios").unwrap();
    game
}

/// A `param.sfo` with `TITLE_ID` and `USER_DEFINED_PARAM_1` (the shape `prepare.sfo` reads).
pub fn sample_sfo(title: &str, param: u32) -> Vec<u8> {
    let keys = b"TITLE_ID\0USER_DEFINED_PARAM_1\0";
    let mut text = title.as_bytes().to_vec();
    text.push(0);
    let number = param.to_le_bytes();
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
    entry(9, 0x404, 4, text.len() as u32);
    out.extend_from_slice(keys);
    out.extend_from_slice(&text);
    out.extend_from_slice(&number);
    out
}

/// An empty folder used as the restore template for output directories.
pub fn empty_template(root: &Path, name: &str) -> PathBuf {
    let path = root.join(name);
    fs::create_dir_all(&path).unwrap();
    path
}

pub fn write(path: &Path, text: &str) {
    if let Some(parent) = path.parent() {
        fs::create_dir_all(parent).unwrap();
    }
    fs::write(path, text).unwrap();
}

/// The user's real dump, or `None` (skip the real-dump suite).
pub fn dump() -> Option<Dump> {
    port_core::harness::real_dump(&repo())
}

/// `true` when `PORT_UPDATE_GOLDEN=1`: record the Python outcome instead of only comparing.
pub fn updating_golden() -> bool {
    std::env::var("PORT_UPDATE_GOLDEN").is_ok_and(|value| value == "1")
}

pub fn args<const N: usize>(items: [&PathBuf; N]) -> Vec<String> {
    items
        .iter()
        .map(|path| path.display().to_string())
        .collect()
}
