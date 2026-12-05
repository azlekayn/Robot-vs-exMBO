#![allow(clippy::unwrap_used, clippy::expect_used)]
//! Synthetic equivalence: the Python implementation and the Rust step on the same fixture. Runs
//! on every `cargo test`, no game dump needed.

mod common;

use std::fs;
use std::path::Path;

use port_core::harness::{assert_equivalent, capture, snapshot_roots, Case, Compare};

use common::{empty_template, make_game, port, python_driver, python_script, repo, write};

fn s(path: &Path) -> String {
    path.display().to_string()
}

#[test]
fn content_profile_is_byte_identical() {
    let dir = tempfile::tempdir().unwrap();
    let game = make_game(dir.path(), "CUSA18758");
    let out = dir.path().join("out");
    let template = empty_template(dir.path(), "out-template");
    let mut case = Case::new("content_profile", repo())
        .root(&out)
        .restore(&out, &template);
    case.python = python_script(
        "content_profile.py",
        &[
            s(&game),
            "--out".into(),
            s(&out),
            "--sku".into(),
            "full".into(),
        ],
    );
    case.rust = port(
        "content-profile",
        &[
            s(&game),
            "--out".into(),
            s(&out),
            "--sku".into(),
            "full".into(),
        ],
    );
    assert_equivalent(&case);
}

#[test]
fn game_profiles_reads_the_title_and_modules() {
    let dir = tempfile::tempdir().unwrap();
    let game = make_game(dir.path(), "CUSA18758");
    for (name, command) in [
        ("profile", vec!["profile".to_string(), s(&game)]),
        ("title-id", vec!["title-id".to_string(), s(&game)]),
        (
            "module-path",
            vec!["module-path".to_string(), s(&game), "libc.prx".to_string()],
        ),
    ] {
        let mut case = Case::new(format!("game_profiles/{name}"), repo());
        case.python = python_driver("game_profiles", name, &command[1..]);
        case.rust = port("game-profiles", &command);
        assert_equivalent(&case);
    }
}

#[test]
fn gamepad_parses_the_probe_line() {
    let line = "Gamepad: type=xbox south=a east=b west=x north=y name=8BitDo controller";
    let mut case = Case::new("gamepad/resolve-auto", repo());
    case.python = python_driver(
        "gamepad",
        "resolve",
        &["auto".into(), "--probe-output".into(), line.into()],
    );
    case.rust = port(
        "gamepad",
        &[
            "resolve".into(),
            "auto".into(),
            "--probe-output".into(),
            line.into(),
        ],
    );
    assert_equivalent(&case);

    let mut case = Case::new("gamepad/parse", repo());
    case.python = python_driver("gamepad", "parse", &["--probe-output".into(), line.into()]);
    case.rust = port(
        "gamepad",
        &["parse".into(), "--probe-output".into(), line.into()],
    );
    assert_equivalent(&case);

    let mut case = Case::new("gamepad/resolve-xbox", repo());
    case.python = python_driver("gamepad", "resolve", &["xbox".into()]);
    case.rust = port("gamepad", &["resolve".into(), "xbox".into()]);
    assert_equivalent(&case);
}

#[test]
fn guest_memory_matches_the_warning_rules() {
    for (name, args) in [
        (
            "pool-mb",
            vec!["--dmem-mb".to_string(), "12000".to_string()],
        ),
        (
            "warning",
            vec![
                "--dmem-mb".to_string(),
                "12000".to_string(),
                "--physical-mb".to_string(),
                "16384".to_string(),
                "--stream-memory".to_string(),
                "cached".to_string(),
            ],
        ),
        ("physical-memory-mb", vec![]),
    ] {
        let mut case = Case::new(format!("guest_memory/{name}"), repo());
        case.python = python_driver("guest_memory", name, &args);
        case.rust = port(
            "guest-memory",
            &[name.to_string()]
                .into_iter()
                .chain(args)
                .collect::<Vec<_>>(),
        );
        assert_equivalent(&case);
    }
}

fn save_user(root: &Path) -> std::path::PathBuf {
    let user = root.join("user-template");
    write(&user.join("savedata/a.bin"), "a");
    write(&user.join("savedata/sub/b.bin"), "b");
    user
}

#[test]
fn save_backup_makes_and_lists_the_same_folders() {
    let dir = tempfile::tempdir().unwrap();
    let template = save_user(dir.path());
    let user = dir.path().join("user");
    let mut case = Case::new("save_backup/backup", repo())
        .root(&user)
        .restore(&user, &template);
    let args = [
        s(&user),
        "--now".into(),
        "20260102-030405".into(),
        "--keep".into(),
        "10".into(),
    ];
    case.python = python_driver("save_backup", "backup", &args);
    case.rust = port(
        "save-backup",
        &[
            "backup".into(),
            s(&user),
            "--now".into(),
            "20260102-030405".into(),
            "--keep".into(),
            "10".into(),
            "--json".into(),
        ],
    );
    assert_equivalent(&case);

    let mut case = Case::new("save_backup/list", repo())
        .root(&user)
        .restore(&user, &template);
    case.python = python_driver("save_backup", "list", &[s(&user)]);
    case.rust = port("save-backup", &["list".into(), s(&user), "--json".into()]);
    assert_equivalent(&case);
}

#[test]
fn save_backup_restores_a_snapshot() {
    let dir = tempfile::tempdir().unwrap();
    let template = save_user(dir.path());
    write(
        &template.join("savedata_backups/20200101-000000/old.bin"),
        "old",
    );
    let user = dir.path().join("user");
    let mut case = Case::new("save_backup/restore", repo())
        .root(&user)
        .restore(&user, &template);
    let args = [
        s(&user),
        "20200101-000000".into(),
        "--now".into(),
        "20260102-030405".into(),
    ];
    case.python = python_driver("save_backup", "restore", &args);
    case.rust = port(
        "save-backup",
        &[
            "restore".into(),
            s(&user),
            "20200101-000000".into(),
            "--now".into(),
            "20260102-030405".into(),
            "--json".into(),
        ],
    );
    assert_equivalent(&case);
}

#[test]
fn save_backup_unknown_name_fails_the_same_way() {
    let dir = tempfile::tempdir().unwrap();
    let template = save_user(dir.path());
    let user = dir.path().join("user");
    let mut case = Case::new("save_backup/restore-unknown", repo())
        .root(&user)
        .restore(&user, &template);
    case.stderr = Compare::FailureClass;
    case.python = python_driver("save_backup", "restore", &[s(&user), "missing".into()]);
    case.rust = port(
        "save-backup",
        &[
            "restore".into(),
            s(&user),
            "missing".into(),
            "--json".into(),
        ],
    );
    assert_equivalent(&case);
}

#[test]
fn graphics_options_reads_and_writes_the_ini() {
    let dir = tempfile::tempdir().unwrap();
    let ini = dir.path().join("sanctuary.ini");
    write(&ini, "# a=b\nrender_resolution = 1440p\nengine_fps=240\n");
    let mut case = Case::new("graphics_options/read-ini", repo()).root(&ini);
    case.python = python_driver("graphics_options", "read-ini", &[s(&ini)]);
    case.rust = port("graphics-options", &["read-ini".into(), s(&ini)]);
    assert_equivalent(&case);
}

#[test]
fn graphics_options_prepare_reverts_an_unconfirmed_restart() {
    let dir = tempfile::tempdir().unwrap();
    let config = dir.path().join("sanctuary.ini");
    let state = dir.path().join("graphics_state.json");
    let config_template = dir.path().join("config-template");
    let state_template = dir.path().join("state-template");
    write(
        &config_template,
        "render_resolution=4K\nengine_fps=240\nrestart_unconfirmed=1\n",
    );
    write(
        &state_template,
        "{\n  \"last_good\": {\n    \"render_resolution\": \"native\",\n    \"engine_fps\": \"120\",\n    \"deferred_readback\": \"1\",\n    \"stale_readback\": \"1\",\n    \"async_shaders\": \"1\"\n  },\n  \"attempt\": true\n}",
    );
    fs::copy(&config_template, &config).unwrap();
    fs::copy(&state_template, &state).unwrap();
    let mut case = Case::new("graphics_options/prepare", repo())
        .root(&config)
        .root(&state)
        .restore(&config, &config_template)
        .restore(&state, &state_template);
    let args = [s(&config), s(&state), "--extra".into(), "3440x1440".into()];
    let mut rust_args = vec!["prepare".to_string()];
    rust_args.extend(args.iter().cloned());
    case.python = python_driver("graphics_options", "prepare", &args);
    case.rust = port("graphics-options", &rust_args);
    assert_equivalent(&case);
}

#[test]
fn graphics_options_patch_and_environment_helpers() {
    let names = r#"["Resolution Patch - 720p","Frame Rate Patch - 60 FPS","Bug Fix - Texture Corruption Fix"]"#;
    let options = r#"{"render_resolution":"1440p","engine_fps":"240","deferred_readback":"1","stale_readback":"1","async_shaders":"1"}"#;
    let mut case = Case::new("graphics_options/patch-names", repo());
    case.python = python_driver(
        "graphics_options",
        "patch-names",
        &[
            "--names-json".into(),
            names.into(),
            "--options-json".into(),
            options.into(),
        ],
    );
    case.rust = port(
        "graphics-options",
        &[
            "patch-names".into(),
            "--names-json".into(),
            names.into(),
            "--options-json".into(),
            options.into(),
        ],
    );
    assert_equivalent(&case);

    let mut case = Case::new("graphics_options/environment", repo());
    case.python = python_driver(
        "graphics_options",
        "environment",
        &["--options-json".into(), options.into()],
    );
    case.rust = port(
        "graphics-options",
        &[
            "environment".into(),
            "--options-json".into(),
            options.into(),
        ],
    );
    assert_equivalent(&case);

    let mut case = Case::new("graphics_options/applied-fps", repo());
    case.python = python_driver(
        "graphics_options",
        "applied-engine-fps",
        &[
            "--names-json".into(),
            r#"["Frame Rate Patch - 120 FPS"]"#.into(),
        ],
    );
    case.rust = port(
        "graphics-options",
        &[
            "applied-engine-fps".into(),
            "--names-json".into(),
            r#"["Frame Rate Patch - 120 FPS"]"#.into(),
        ],
    );
    assert_equivalent(&case);
}

#[test]
fn graphics_options_restrict_prints_and_returns_the_same_list() {
    let dir = tempfile::tempdir().unwrap();
    let out = dir.path().join("out");
    let template = empty_template(dir.path(), "out-template");
    let names = r#"["Resolution Patch - 4K","Frame Rate Patch - 240 FPS"]"#;
    let available = r#"["Resolution Patch - 1440p","Frame Rate Patch - 120 FPS"]"#;
    let result = out.join("result.json");
    let mut case = Case::new("graphics_options/restrict", repo())
        .root(&out)
        .restore(&out, &template);
    case.python = python_driver(
        "graphics_options",
        "restrict",
        &[
            "--names-json".into(),
            names.into(),
            "--available-json".into(),
            available.into(),
            "--result-json".into(),
            s(&result),
        ],
    );
    case.rust = port(
        "graphics-options",
        &[
            "restrict".into(),
            "--names-json".into(),
            names.into(),
            "--available-json".into(),
            available.into(),
            "--result-json".into(),
            s(&result),
        ],
    );
    assert_equivalent(&case);
}

#[test]
fn game_update_layered_and_check_pair() {
    let dir = tempfile::tempdir().unwrap();
    let base = make_game(&dir.path().join("base"), "CUSA18758");
    let update = make_game(&dir.path().join("update"), "CUSA18758");
    let out = dir.path().join("out");
    let template = empty_template(dir.path(), "out-template");

    let mut case = Case::new("game_update/check-pair", repo());
    case.python = python_driver("game_update", "check-pair", &[s(&base), s(&update)]);
    case.rust = port("game-update", &["check-pair".into(), s(&base), s(&update)]);
    assert_equivalent(&case);

    let mut case = Case::new("game_update/layered", repo())
        .root(&out)
        .restore(&out, &template);
    case.python = python_driver("game_update", "layered", &[s(&base), s(&update), s(&out)]);
    case.rust = port(
        "game-update",
        &["layered".into(), s(&base), s(&update), s(&out)],
    );
    assert_equivalent(&case);

    let mut case = Case::new("game_update/game-file", repo());
    case.python = python_driver(
        "game_update",
        "game-file",
        &[
            "eboot.bin".into(),
            s(&dir.path().join("missing")),
            s(&update),
        ],
    );
    case.rust = port(
        "game-update",
        &[
            "game-file".into(),
            "eboot.bin".into(),
            s(&dir.path().join("missing")),
            s(&update),
        ],
    );
    assert_equivalent(&case);
}

#[test]
fn game_update_create_view_has_the_same_tree() {
    let dir = tempfile::tempdir().unwrap();
    let base = make_game(&dir.path().join("base"), "CUSA18758");
    fs::create_dir_all(base.join("data/sub")).unwrap();
    write(&base.join("data/sub/base.txt"), "base");
    let update = make_game(&dir.path().join("update"), "CUSA18758");
    fs::create_dir_all(update.join("data")).unwrap();
    write(&update.join("data/new.txt"), "new");
    let py_out = empty_template(dir.path(), "py-out");
    let rs_out = empty_template(dir.path(), "rs-out");

    let python = python_driver(
        "game_update",
        "create-view",
        &[s(&base), s(&update), s(&py_out)],
    );
    let rust = port(
        "game-update",
        &["create-view".into(), s(&base), s(&update), s(&rs_out)],
    );
    let py_run = capture(&python, &repo(), &[], &[], &[], true).unwrap();
    let rs_run = capture(&rust, &repo(), &[], &[], &[], true).unwrap();
    assert_eq!(py_run.status, Some(0), "python stderr: {}", py_run.stderr);
    assert_eq!(rs_run.status, Some(0), "rust stderr: {}", rs_run.stderr);
    let py_view: String = serde_json::from_str(&py_run.stdout).unwrap();
    let rs_view: String = serde_json::from_str(&rs_run.stdout).unwrap();
    // The mkdtemp suffix differs; compare the trees below each view.
    let py_files = snapshot_roots(&[std::path::PathBuf::from(py_view)], true).unwrap();
    let rs_files = snapshot_roots(&[std::path::PathBuf::from(rs_view)], true).unwrap();
    assert_eq!(py_files, rs_files);
}

#[test]
fn game_update_fails_like_python_for_foreign_title() {
    let dir = tempfile::tempdir().unwrap();
    let base = make_game(&dir.path().join("base"), "CUSA18758");
    let update = make_game(&dir.path().join("update"), "CUSA18683");
    let mut case = Case::new("game_update/check-pair-foreign", repo());
    case.stderr = Compare::FailureClass;
    case.python = python_driver("game_update", "check-pair", &[s(&base), s(&update)]);
    case.rust = port("game-update", &["check-pair".into(), s(&base), s(&update)]);
    assert_equivalent(&case);
}

#[test]
fn game_update_removes_leftover_views_with_the_same_message() {
    let dir = tempfile::tempdir().unwrap();
    let out = dir.path().join("out");
    let prepared = dir.path().join("prepared");
    fs::create_dir_all(prepared.join("game-update-old")).unwrap();
    write(&prepared.join("game-update-old/junk"), "x");
    let mut case = Case::new("game_update/remove-leftovers", repo())
        .root(&out)
        .restore(&out, &prepared);
    case.python = python_driver("game_update", "remove-leftovers", &[s(&out)]);
    case.rust = port("game-update", &["remove-leftovers".into(), s(&out)]);
    assert_equivalent(&case);
}
