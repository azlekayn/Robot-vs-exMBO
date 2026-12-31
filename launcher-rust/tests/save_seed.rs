#![allow(clippy::unwrap_used, clippy::expect_used)]
//! The empty save folder MBON needs before its first start, made by the launcher when missing.

mod common;

use std::fs;
use std::path::{Path, PathBuf};

use common::sfo;
use exmbo_launcher::core::paths::Paths;
use exmbo_launcher::core::save_seed::{self, SEED_BYTES};
use exmbo_launcher::core::settings::{app_defaults, Settings};
use serde_json::json;

fn game_with(root: &Path, title_id: &str, title: &str) -> PathBuf {
    let game = root.join("game");
    fs::create_dir_all(game.join("sce_sys")).unwrap();
    fs::write(game.join("eboot.bin"), b"elf").unwrap();
    fs::write(
        game.join("sce_sys").join("param.sfo"),
        sfo(&[("TITLE_ID", title_id), ("TITLE", title), ("APP_VER", "01.15")]),
    )
    .unwrap();
    game
}

fn paths_at(root: &Path) -> Paths {
    Paths::from_env(root, &|_| None)
}

fn settings_for(game: &Path, player_name: &str) -> Settings {
    let mut settings = Settings(app_defaults(&|_| None));
    settings.set("game_dir", json!(game.display().to_string()));
    settings.set("player_name", json!(player_name));
    settings
}

#[test]
fn a_fresh_account_gets_the_zero_filled_seed_for_profile_one() {
    let dir = tempfile::tempdir().unwrap();
    let game = game_with(
        dir.path(),
        "CUSA15006",
        "Mobile Suit Gundam Extreme VS. Maxi Boost ON",
    );
    let paths = paths_at(dir.path());
    let settings = settings_for(&game, "Saber");
    let user = paths.user_dir("");

    let created = save_seed::ensure_for_launch(&settings, &paths).unwrap();
    let seed = user.join("savedata/1/CUSA15006/sce_sdmemory/memory.dat");
    assert_eq!(created, vec![seed.clone()]);
    let bytes = fs::read(&seed).unwrap();
    assert_eq!(bytes.len() as u64, SEED_BYTES);
    assert!(bytes.iter().all(|byte| *byte == 0));
    assert_eq!(
        fs::read_to_string(user.join("profiles.txt")).unwrap(),
        "1\tSaber\n"
    );
    assert!(save_seed::ensure_for_launch(&settings, &paths)
        .unwrap()
        .is_empty());
}

#[test]
fn every_listed_profile_is_seeded_and_an_existing_file_is_kept() {
    let dir = tempfile::tempdir().unwrap();
    let game = game_with(
        dir.path(),
        "CUSA15006",
        "Mobile Suit Gundam Extreme VS. Maxi Boost ON",
    );
    let paths = paths_at(dir.path());
    let mut settings = settings_for(&game, "Saber");
    let user = dir.path().join("custom-saves");
    settings.set("user_dir", json!(user.display().to_string()));
    fs::create_dir_all(&user).unwrap();
    fs::write(user.join("profiles.txt"), "1\tSaber\n2\tLeah\n").unwrap();
    let kept = user.join("savedata/2/CUSA15006/sce_sdmemory/memory.dat");
    fs::create_dir_all(kept.parent().unwrap()).unwrap();
    fs::write(&kept, b"keep me").unwrap();

    let created = save_seed::ensure_for_launch(&settings, &paths).unwrap();
    let first = user.join("savedata/1/CUSA15006/sce_sdmemory/memory.dat");
    assert_eq!(created, vec![first.clone()]);
    assert_eq!(fs::metadata(&first).unwrap().len(), SEED_BYTES);
    assert_eq!(fs::read(&kept).unwrap(), b"keep me");
    assert!(!user.join("savedata/3").exists());
    assert!(!paths.user_dir("").join("savedata").exists());
}

#[test]
fn an_unlisted_mbon_region_is_seeded_under_its_own_title_id() {
    let dir = tempfile::tempdir().unwrap();
    let game = game_with(
        dir.path(),
        "CUSA99999",
        "Mobile Suit Gundam Extreme VS. Maxi Boost ON",
    );
    let paths = paths_at(dir.path());
    let settings = settings_for(&game, "Saber");

    let created = save_seed::ensure_for_launch(&settings, &paths).unwrap();
    assert_eq!(
        created,
        vec![paths
            .user_dir("")
            .join("savedata/1/CUSA99999/sce_sdmemory/memory.dat")]
    );
}

#[test]
fn another_game_is_not_given_mbon_saves() {
    let dir = tempfile::tempdir().unwrap();
    let game = game_with(dir.path(), "CUSA00001", "Another Game");
    let paths = paths_at(dir.path());
    let settings = settings_for(&game, "Saber");

    assert!(save_seed::ensure_for_launch(&settings, &paths)
        .unwrap()
        .is_empty());
    assert!(!paths.user_dir("").join("savedata").exists());
}

#[test]
fn seed_paths_accept_only_plain_ids() {
    let user = Path::new("saves");
    assert!(save_seed::seed_path(user, "1", "CUSA15006").is_some());
    assert!(save_seed::seed_path(user, "../1", "CUSA15006").is_none());
    assert!(save_seed::seed_path(user, "1", "../CUSA15006").is_none());
    assert!(save_seed::seed_path(user, "1", "CUSA1500").is_none());
}
