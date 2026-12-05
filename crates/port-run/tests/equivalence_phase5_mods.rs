#![allow(clippy::unwrap_used, clippy::expect_used)]
//! Phase 5 equivalence: `mods.py` against the Rust step.
//!
//! A mod overlay is a tree of links, not a byte stream: the comparison is the resulting tree
//! (path, kind, mode, SHA-256 and link target) plus the step's messages. `mod-game-<random>` is
//! the only nondeterministic component, so it is normalised.

mod common;

use std::fs;
use std::path::{Path, PathBuf};

use port_core::harness::{capture, compare, run_case, Case, CommandSpec, Compare, Outcome};

use common::{empty_template, port, python_driver, python_script, repo, write};

fn s(path: &Path) -> String {
    path.display().to_string()
}

/// Replace the random `mod-game-XXXXXXXX` component, in a path or in a printed line.
fn normalise(text: &str) -> String {
    text.split('/')
        .map(|part| {
            if part.starts_with("mod-game-") {
                "mod-game-RANDOM"
            } else {
                part
            }
        })
        .collect::<Vec<_>>()
        .join("/")
}

fn normalised(mut outcome: Outcome) -> Outcome {
    outcome.stdout = normalise(&outcome.stdout);
    outcome.stderr = normalise(&outcome.stderr);
    for file in &mut outcome.files {
        file.path = normalise(&file.path);
        if let Some(target) = &mut file.target {
            *target = normalise(target);
        }
    }
    outcome
}

fn compare_normalised(case: &Case, python: Outcome, rust: Outcome) {
    let differences = compare(case, &normalised(python), &normalised(rust));
    assert!(
        differences.is_empty(),
        "case {} is not equivalent: {differences:?}",
        case.name
    );
}

fn args(items: &[&str]) -> Vec<String> {
    items.iter().map(|item| item.to_string()).collect()
}

fn make_tree(root: &Path) -> (PathBuf, PathBuf) {
    let game = root.join("CUSA18758");
    fs::create_dir_all(game.join("sce_module")).unwrap();
    fs::create_dir_all(game.join("CPKs")).unwrap();
    fs::create_dir_all(game.join("Data/UI")).unwrap();
    fs::write(game.join("eboot.bin"), b"eboot").unwrap();
    fs::write(game.join("sce_module/libc.prx"), b"libc").unwrap();
    fs::write(game.join("CPKs/foo.cpk"), b"orig").unwrap();
    fs::write(game.join("Data/UI/Menu.dat"), b"menu").unwrap();

    let legacy = root.join("CUSA18758-mods");
    fs::create_dir_all(legacy.join("Data")).unwrap();
    fs::write(legacy.join("Data/legacy.dat"), b"legacy").unwrap();

    let mods = root.join("mods");
    for (name, relative, bytes) in [
        ("Alpha", "CPKs/foo.cpk", b"alpha".as_slice()),
        ("Alpha", "Data/New.dat", b"new"),
        ("Beta", "CPKs/foo.cpk", b"beta"),
        ("Wrapped", "app0/Data/w.dat", b"w"),
    ] {
        let path = mods.join(name).join(relative);
        fs::create_dir_all(path.parent().unwrap()).unwrap();
        fs::write(path, bytes).unwrap();
    }
    let patches = mods.join("Patches/patches");
    fs::create_dir_all(&patches).unwrap();
    fs::write(patches.join("mine.xml"), "<Patch/>").unwrap();
    let config = root.join("mods.json");
    write(
        &config,
        "{\"order\":[\"Beta\",\"Alpha\",\"Wrapped\",\"Patches\"]}",
    );
    (game, mods)
}

fn build_case(root: &Path) -> Case {
    let (game, mods) = make_tree(root);
    let out = root.join("out");
    let template = empty_template(root, "out-template");
    let config = root.join("mods.json");
    let list = args(&[
        "--out",
        &s(&out),
        "--mods-dir",
        &s(&mods),
        "--config",
        &s(&config),
    ]);
    let mut all = vec![s(&game)];
    all.extend(list);
    let mut case = Case::new("mods/overlay", repo())
        .root(&out)
        .restore(&out, &template);
    case.python = python_script("mods.py", &all);
    case.rust = port("mods", &all);
    case
}

#[test]
fn mods_builds_the_same_overlay_as_python() {
    let dir = tempfile::tempdir().unwrap();
    let case = build_case(dir.path());
    let (python, rust) = run_case(&case).unwrap();
    compare_normalised(&case, python, rust);
    let out = dir.path().join("out");
    let overlay = fs::read_dir(&out)
        .unwrap()
        .flatten()
        .find(|entry| entry.file_name().to_string_lossy().starts_with("mod-game-"))
        .expect("an overlay")
        .path();
    assert_eq!(fs::read(overlay.join("CPKs/foo.cpk")).unwrap(), b"alpha");
    assert_eq!(fs::read(overlay.join("Data/New.dat")).unwrap(), b"new");
    assert_eq!(fs::read(overlay.join("Data/UI/Menu.dat")).unwrap(), b"menu");
}

#[test]
fn mods_refuses_an_executable_replacement_like_python() {
    let dir = tempfile::tempdir().unwrap();
    let game = dir.path().join("CUSA18758");
    fs::create_dir_all(game.join("Data")).unwrap();
    fs::write(game.join("eboot.bin"), b"eboot").unwrap();
    fs::write(game.join("Data/a.dat"), b"a").unwrap();
    let mods = dir.path().join("mods");
    fs::create_dir_all(mods.join("Evil/Data")).unwrap();
    fs::write(mods.join("Evil/Data/a.dat"), b"a").unwrap();
    fs::write(mods.join("Evil/eboot.bin"), b"evil").unwrap();
    let out = dir.path().join("out");
    let template = empty_template(dir.path(), "out-template");
    let all = vec![
        s(&game),
        "--out".into(),
        s(&out),
        "--mods-dir".into(),
        s(&mods),
    ];
    let mut case = Case::new("mods/system-replacement", repo())
        .root(&out)
        .restore(&out, &template);
    case.python = python_script("mods.py", &all);
    case.rust = port("mods", &all);
    let (python, rust) = run_case(&case).unwrap();
    assert_eq!(python.status, rust.status);
    assert!(rust
        .stderr
        .contains("Executable/system replacement is unsupported"));
    compare_normalised(&case, python, rust);
}

// --- zips -------------------------------------------------------------------------------------

/// A stored zip. `entries` are `(name, bytes, unix mode)`.
fn stored_zip(entries: &[(&str, &[u8], u32)]) -> Vec<u8> {
    let mut out = Vec::new();
    let mut central = Vec::new();
    for (name, data, mode) in entries {
        let name = name.as_bytes();
        let offset = out.len() as u32;
        let size = data.len() as u32;
        let crc = crc32fast::hash(data);
        out.extend_from_slice(&0x0403_4b50u32.to_le_bytes());
        out.extend_from_slice(&20u16.to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        out.extend_from_slice(&crc.to_le_bytes());
        out.extend_from_slice(&size.to_le_bytes());
        out.extend_from_slice(&size.to_le_bytes());
        out.extend_from_slice(&(name.len() as u16).to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        out.extend_from_slice(name);
        out.extend_from_slice(data);

        central.extend_from_slice(&0x0201_4b50u32.to_le_bytes());
        central.extend_from_slice(&((3u16 << 8) | 20).to_le_bytes());
        central.extend_from_slice(&20u16.to_le_bytes());
        central.extend_from_slice(&0u16.to_le_bytes());
        central.extend_from_slice(&0u16.to_le_bytes());
        central.extend_from_slice(&0u16.to_le_bytes());
        central.extend_from_slice(&0u16.to_le_bytes());
        central.extend_from_slice(&crc.to_le_bytes());
        central.extend_from_slice(&size.to_le_bytes());
        central.extend_from_slice(&size.to_le_bytes());
        central.extend_from_slice(&(name.len() as u16).to_le_bytes());
        central.extend_from_slice(&0u16.to_le_bytes());
        central.extend_from_slice(&0u16.to_le_bytes());
        central.extend_from_slice(&0u16.to_le_bytes());
        central.extend_from_slice(&0u16.to_le_bytes());
        central.extend_from_slice(&(mode << 16).to_le_bytes());
        central.extend_from_slice(&offset.to_le_bytes());
        central.extend_from_slice(name);
    }
    let central_offset = out.len() as u32;
    out.extend_from_slice(&central);
    out.extend_from_slice(&0x0605_4b50u32.to_le_bytes());
    out.extend_from_slice(&[0u8; 4]);
    out.extend_from_slice(&(entries.len() as u16).to_le_bytes());
    out.extend_from_slice(&(entries.len() as u16).to_le_bytes());
    out.extend_from_slice(&(central.len() as u32).to_le_bytes());
    out.extend_from_slice(&central_offset.to_le_bytes());
    out.extend_from_slice(&0u16.to_le_bytes());
    out
}

/// A fixed modification time, so the `.from-zip` marker is stable across the two runs.
fn freeze(path: &Path) {
    let stamp = std::time::UNIX_EPOCH + std::time::Duration::from_secs(1_700_000_000);
    fs::File::options()
        .write(true)
        .open(path)
        .unwrap()
        .set_times(fs::FileTimes::new().set_modified(stamp))
        .unwrap();
}

fn zip_tree(root: &Path, archive: &[u8]) -> (PathBuf, PathBuf) {
    let game = root.join("CUSA18758");
    fs::create_dir_all(game.join("CPKs")).unwrap();
    fs::create_dir_all(game.join("Data")).unwrap();
    fs::write(game.join("eboot.bin"), b"eboot").unwrap();
    fs::write(game.join("CPKs/foo.cpk"), b"orig").unwrap();
    fs::write(game.join("Data/keep.dat"), b"keep").unwrap();
    let mods = root.join("mods");
    fs::create_dir_all(&mods).unwrap();
    let path = mods.join("Archive.zip");
    fs::write(&path, archive).unwrap();
    freeze(&path);
    (game, mods)
}

fn side(spec: &CommandSpec, cwd: &Path, roots: &[PathBuf]) -> Outcome {
    let outcome = capture(spec, cwd, &[], &[], roots, true).unwrap();
    normalised(outcome)
}

fn zip_case(name: &str, archive: Vec<u8>) -> (tempfile::TempDir, Case, PathBuf, PathBuf) {
    let dir = tempfile::tempdir().unwrap();
    let (game, mods) = zip_tree(dir.path(), &archive);
    let out = dir.path().join("out");
    let all = vec![
        s(&game),
        "--out".into(),
        s(&out),
        "--mods-dir".into(),
        s(&mods),
    ];
    let mut case = Case::new(name, repo());
    case.python = python_script("mods.py", &all);
    case.rust = port("mods", &all);
    (dir, case, out, mods)
}

#[test]
fn mods_unpacks_a_zip_like_python() {
    let archive = stored_zip(&[("dvdroot_ps4/CPKs/bar.cpk", b"zip", 0o100644)]);
    let (dir, mut case, out, mods) = zip_case("mods/zip", archive);
    let roots = [out.clone(), mods.clone()];
    let python = side(&case.python, &case.cwd, &roots);
    fs::remove_dir_all(&out).ok();
    fs::remove_dir_all(&mods).ok();
    let (game, mods) = zip_tree(
        dir.path(),
        &stored_zip(&[("dvdroot_ps4/CPKs/bar.cpk", b"zip", 0o100644)]),
    );
    let _ = game;
    case.name = "mods/zip".to_string();
    let rust = side(&case.rust, &case.cwd, &[out.clone(), mods.clone()]);
    compare_normalised(&case, python, rust);
    assert!(mods.join("Archive/.from-zip").is_file());
}

#[test]
fn mods_refuses_unsafe_zips() {
    for (name, entry) in [
        ("Slip.zip", ("../evil.txt", b"no".as_slice(), 0o100644)),
        ("Drive.zip", ("C:/drive.txt", b"no", 0o100644)),
        ("Link.zip", ("Data/link", b"target", 0o120777)),
    ] {
        let archive = stored_zip(&[entry]);
        let (dir, case, _out, mods) = zip_case(&format!("mods/unsafe/{name}"), archive);
        let roots = [mods.clone()];
        let python = side(&case.python, &case.cwd, &roots);
        fs::remove_dir_all(&mods).ok();
        zip_tree(dir.path(), &stored_zip(&[entry]));
        let rust = side(&case.rust, &case.cwd, &roots);
        compare_normalised(&case, python, rust);
        assert!(!dir.path().join("evil.txt").exists());
        assert!(!dir.path().join("drive.txt").exists());
    }
}

// --- library commands -------------------------------------------------------------------------

#[test]
fn mods_library_commands_match_the_python_module() {
    let dir = tempfile::tempdir().unwrap();
    let (game, mods) = make_tree(dir.path());
    let config = dir.path().join("mods.json");
    let names = dir.path().join("names.json");
    let preset = dir.path().join("preset.json");
    let available = dir.path().join("available.json");
    write(&names, "[\"Alpha\",\"Beta\"]");
    write(
        &preset,
        "{\"order\":[\"Beta\",\"Gone\"],\"disabled\":[\"Beta\"]}",
    );
    write(&available, "[\"Alpha\",\"Beta\",\"Wrapped\"]");

    let cases: Vec<(&str, Vec<String>, Vec<String>)> = vec![
        (
            "discover",
            vec!["--discover".into(), s(&mods), "--game".into(), s(&game)],
            vec![s(&mods), "--game".into(), s(&game)],
        ),
        (
            "selected",
            vec![
                "--selected".into(),
                s(&mods),
                "--config".into(),
                s(&config),
                "--game".into(),
                s(&game),
            ],
            vec![
                s(&mods),
                "--config".into(),
                s(&config),
                "--game".into(),
                s(&game),
            ],
        ),
        (
            "patch-files",
            vec!["--patch-files".into(), s(&mods.join("Patches"))],
            vec![s(&mods.join("Patches"))],
        ),
        (
            "enabled-patch-files",
            vec![
                "--enabled-patch-files".into(),
                s(&mods),
                "--config".into(),
                s(&config),
                "--game".into(),
                s(&game),
            ],
            vec![
                s(&mods),
                "--config".into(),
                s(&config),
                "--game".into(),
                s(&game),
            ],
        ),
        (
            "mod-info",
            vec![
                "--mod-info".into(),
                s(&mods.join("Alpha")),
                "--game".into(),
                s(&game),
            ],
            vec![s(&mods.join("Alpha")), "--game".into(), s(&game)],
        ),
        (
            "conflicts",
            vec![
                "--conflicts".into(),
                s(&mods),
                "--names-json".into(),
                s(&names),
                "--game".into(),
                s(&game),
            ],
            vec![
                s(&mods),
                "--names-json".into(),
                fs::read_to_string(&names).unwrap(),
                "--game".into(),
                s(&game),
            ],
        ),
        (
            "apply-preset",
            vec![
                "--apply-preset".into(),
                "--preset-json".into(),
                s(&preset),
                "--available-json".into(),
                s(&available),
            ],
            vec![
                "--preset-json".into(),
                fs::read_to_string(&preset).unwrap(),
                "--available-json".into(),
                fs::read_to_string(&available).unwrap(),
            ],
        ),
    ];
    for (name, rust_args, python_args) in cases {
        let mut case = Case::new(format!("mods/{name}"), repo());
        case.python = python_driver("mods", name, &python_args);
        case.rust = port("mods", &rust_args);
        case.stderr = Compare::FailureClass;
        let (python, rust) = run_case(&case).unwrap();
        compare_normalised(&case, python, rust);
    }
}
