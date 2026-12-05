#![allow(clippy::unwrap_used, clippy::expect_used)]
//! Real-dump equivalence, skipped when the user's dump is absent. The dump is only read: every
//! output goes to a tempdir under `.agent-work/tmp`.

mod common;

use std::fs;
use std::path::Path;

use port_core::harness::{assert_equivalent, Case, Compare, Golden};

use common::{empty_template, port, python_driver, python_script, repo, updating_golden};

fn s(path: &Path) -> String {
    path.display().to_string()
}

fn golden_path(step: &str) -> std::path::PathBuf {
    repo()
        .join("crates/port-run/tests/equivalence/golden")
        .join(format!("{step}.json"))
}

#[test]
fn real_dump_content_profile_matches_python_and_golden() {
    let Some(dump) = common::dump() else {
        eprintln!("real dump absent: skipping content-profile equivalence");
        return;
    };
    let dir = tempfile::tempdir().unwrap();
    let out = dir.path().join("out");
    let template = empty_template(dir.path(), "out-template");
    let mut case = Case::new("content_profile/real", repo())
        .root(&out)
        .restore(&out, &template);
    case.python = python_script(
        "content_profile.py",
        &[
            s(&dump.game),
            "--out".into(),
            s(&out),
            "--sku".into(),
            "full".into(),
        ],
    );
    case.rust = port(
        "content-profile",
        &[
            s(&dump.game),
            "--out".into(),
            s(&out),
            "--sku".into(),
            "full".into(),
        ],
    );
    let (mut python, mut rust) = assert_equivalent(&case);
    normalize_text_outputs(&mut python, &out);
    normalize_text_outputs(&mut rust, &out);

    let path = golden_path("content-profile");
    if updating_golden() || !path.is_file() {
        let golden = Golden::from_outcome("content-profile", "cusa18758", &python);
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

/// The content-profile golden is the Linux (LF) text. Windows Python writes the same JSON with
/// CRLF; compare the golden against the newline-normalised text, without touching the outputs.
#[cfg(windows)]
fn normalize_text_outputs(outcome: &mut port_core::harness::Outcome, root: &Path) {
    for file in &mut outcome.files {
        let Some(relative) = file.path.strip_prefix("0/") else {
            continue;
        };
        if !relative.ends_with(".json") {
            continue;
        }
        let data = fs::read(root.join(relative)).unwrap();
        let text = String::from_utf8(data).unwrap().replace("\r\n", "\n");
        file.size = text.len() as u64;
        file.sha256 = Some(port_core::link_module::hex_digest(text.as_bytes()));
    }
}

#[cfg(not(windows))]
fn normalize_text_outputs(_outcome: &mut port_core::harness::Outcome, _root: &Path) {}

#[test]
fn real_dump_game_profiles_match_python() {
    let Some(dump) = common::dump() else {
        return;
    };
    for (name, command) in [
        ("profile", vec!["profile".to_string(), s(&dump.game)]),
        ("title-id", vec!["title-id".to_string(), s(&dump.game)]),
        (
            "module-path",
            vec![
                "module-path".to_string(),
                s(&dump.game),
                "libc.prx".to_string(),
            ],
        ),
    ] {
        let mut case = Case::new(format!("game_profiles/real-{name}"), repo());
        case.python = python_driver("game_profiles", name, &command[1..]);
        case.rust = port("game-profiles", &command);
        assert_equivalent(&case);
    }
}

#[test]
fn real_dump_graphics_ini_copy_is_handled_identically() {
    let source = repo().join("sanctuary.ini");
    if !source.is_file() {
        return;
    }
    let dir = tempfile::tempdir().unwrap();
    let config = dir.path().join("sanctuary.ini");
    let state = dir.path().join("graphics_state.json");
    let config_template = dir.path().join("config-template");
    let state_template = dir.path().join("state-template");
    // The user's ini is read only; the test works on a copy under .agent-work.
    fs::copy(&source, &config_template).unwrap();
    fs::copy(&config_template, &config).unwrap();
    common::write(&state_template, "{}");
    fs::copy(&state_template, &state).unwrap();
    let mut case = Case::new("graphics_options/real-ini", repo())
        .root(&config)
        .root(&state)
        .restore(&config, &config_template)
        .restore(&state, &state_template)
        .env("EXMBO_CONFIG", s(&config));
    let args = [s(&config), s(&state)];
    let mut rust_args = vec!["prepare".to_string()];
    rust_args.extend(args.iter().cloned());
    case.python = python_driver("graphics_options", "prepare", &args);
    case.rust = port("graphics-options", &rust_args);
    assert_equivalent(&case);
}

#[test]
fn real_dump_game_update_layered_matches_python() {
    let Some(dump) = common::dump() else {
        return;
    };
    let Some(update) = dump.update.clone() else {
        eprintln!("real dump has no update folder: skipping game-update equivalence");
        return;
    };
    let dir = tempfile::tempdir().unwrap();
    let out = dir.path().join("out");
    let template = empty_template(dir.path(), "out-template");
    let mut case = Case::new("game_update/real-layered", repo())
        .root(&out)
        .restore(&out, &template);
    case.python = python_driver(
        "game_update",
        "layered",
        &[s(&dump.game), s(&update), s(&out)],
    );
    case.rust = port(
        "game-update",
        &["layered".into(), s(&dump.game), s(&update), s(&out)],
    );
    assert_equivalent(&case);

    let mut case = Case::new("game_update/real-check-pair", repo());
    case.stderr = Compare::FailureClass;
    case.python = python_driver("game_update", "check-pair", &[s(&dump.game), s(&update)]);
    case.rust = port(
        "game-update",
        &["check-pair".into(), s(&dump.game), s(&update)],
    );
    assert_equivalent(&case);
}
