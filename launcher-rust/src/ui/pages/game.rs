//! The Game page: folders, save backups, the game language, audio, cheats and the game patches.
//!
//! Every read of the disk happens in `refresh_backups` and `refresh_game_patches`, which
//! `follow` calls; `view` only draws what they stored in the state.

use std::collections::BTreeSet;
use std::path::{Path, PathBuf};
use std::sync::{Arc, Mutex, MutexGuard};

use iced::widget::{button, column, pick_list, row as layout, text, text_input};
use iced::{Center, Element, Left, Right, Task};
use serde_json::{Map, Value};

use crate::core::game::game_profile;
use crate::core::i18n::{tr, tr_fmt};
use crate::core::options::LANGUAGES;
use crate::core::patches::{builtin_xml, game_patch_metas, selectable, PatchMeta, CHEAT_PREFIX};
use crate::core::profiles::{self, PadRecord, Profile, ASK, KEYBOARD, PADS_KEY};
use crate::core::save_backup::{list_backups, restore, KEEP};
use crate::core::save_restore;
use crate::core::settings::mark_default_patches_offered;
use crate::ui::app::{Message, State};
use crate::ui::follow::{follow, Cause};
use crate::ui::play::{refuse_while_live, LiveAction};
use crate::ui::theme;
use crate::ui::widgets::{
    choice_pairs, folder, min_width, row, section, section_fold, select_pairs, toggle_row, Modal,
    SELECT_MIN, SELECT_TEXT,
};

/// The note under the Game language row; the translation tables key on this text.
pub const LANGUAGE_NOTE: &str =
    "The language of the game's text and speech, applied on every start.";

/// The note under the controllers; the translation tables key on this text.
pub const PADS_NOTE: &str = "Players join in the order they press a button; the first is player 1. Each controller plays its own profile. Ask: that player chooses a profile, or makes a new one, in the game. A controller shows here once the launcher has seen it.";
/// The note under the profiles; the translation tables key on this text.
pub const PROFILES_NOTE: &str = "Each profile has its own saves and the name the game shows for its player (up to 16 characters). Profiles made in the game show here once it closes.";

/// The note under Game > Online play; the translation tables key on this text.
pub const ONLINE_NOTE: &str = "Online play through a matching server (Player Match rooms). Local: two games on this PC. Host: this PC runs the server for the LAN (port 31333 TCP/31334 UDP). Join: enter the host's address.";
/// The note under the Join server address; the translation tables key on this text.
pub const ONLINE_SERVER_NOTE: &str =
    "The host PC's address (port 31333 when none is given); used by Join.";

/// Game patches of the current dump.
#[derive(Debug, Clone, Default)]
pub struct PatchesView {
    /// The title ID of the game the patches belong to; `None` without a known game.
    pub title_id: Option<String>,
    /// The patches the page offers, in file order.
    pub selectable: Vec<PatchMeta>,
    /// The names that are ticked.
    pub chosen: BTreeSet<String>,
    /// The game version the patches are for.
    pub version: String,
    /// The patch file the list came from.
    pub xml_name: String,
}

/// What the save backups row can do.
#[derive(Debug, Clone)]
pub enum BackupMessage {
    Refresh,
    Choose(String),
    Restore,
    RestoreConfirmed,
    /// The restore finished: the backup it made of the replaced saves, or why it failed.
    Restored(Result<Option<String>, String>),
}

/// The dialog title of a folder key's `Browse…`.
pub fn browse_prompt(key: &str) -> &'static str {
    match key {
        "update_dir" => "Choose the folder of the update (eboot.bin, sce_sys)",
        "install_dir" => "Choose the install folder",
        "user_dir" => "Choose the saves folder",
        "mods_dir" => "Choose the mods folder",
        "music_dir" => "Choose the music folder",
        "patches_dir" => "Choose the patches folder",
        _ => "Choose the folder with eboot.bin",
    }
}

fn user_dir(state: &State) -> PathBuf {
    state.paths.user_dir(&state.store.text("user_dir"))
}

// --- Players: profiles and the controllers that play them (GitHub #93, #86) ---

#[derive(Debug, Clone)]
pub enum ProfileMessage {
    /// A profile's name field: its id and the text typed.
    Rename(String, String),
    Add,
    /// Delete…: the profile's id (asks first).
    Delete(String),
    DeleteConfirmed(String),
    /// A controller's profile: its record key and a profile id or `ask`.
    Assign(String, String),
    /// Forget a controller that is not connected: its record key.
    Forget(String),
}

fn pad_records(state: &State) -> Vec<(String, PadRecord)> {
    profiles::pad_records(state.store.json(PADS_KEY).unwrap_or(&Value::Null))
}

fn set_pad_records(state: &mut State, records: &[(String, PadRecord)]) {
    state.store.set(PADS_KEY, profiles::pad_value(records));
}

/// The controllers SDL lists now (the tab pad's, while the Game page shows): each is remembered,
/// a new one asking, and marked as connected.
pub fn pads_seen(state: &mut State, devices: &[crate::core::joysticks::Device]) {
    let mut records = pad_records(state);
    let mut changed = false;
    let mut taken = Vec::new();
    for device in devices.iter().filter(|device| device.mapped) {
        let (new, i) = profiles::remember(
            &mut records,
            &device.name,
            &device.guid,
            &device.serial,
            &device.path,
            &taken,
        );
        changed |= new;
        taken.push(i);
    }
    if changed {
        set_pad_records(state, &records);
    }
    state.connected_pads = taken.iter().map(|&i| records[i].0.clone()).collect();
}

/// Reads the profile list of the saves folder (making it from the saves there are, the first
/// time).
pub(crate) fn refresh_profiles(state: &mut State) {
    let player_name = state.store.text("player_name");
    state.profiles = match profiles::read(&user_dir(state), &player_name) {
        Ok(list) => list,
        Err(e) => {
            state.log.push_text(&format!("Profiles: {e}\n"));
            Vec::new()
        }
    };
}

/// The profile list changed on disk: tell when writing it failed.
fn profiles_written(state: &mut State, result: std::io::Result<()>) {
    if let Err(e) = result {
        state.modal = Some(Modal::error(format!(
            "{}\n\n{e}",
            tr(&state.lang, "The profile list could not be saved.")
        )));
    }
}

pub fn profile_update(state: &mut State, message: ProfileMessage) -> Task<Message> {
    // The game adds to the list while it runs: the launcher leaves it alone until it closes.
    if state.game.is_live() {
        return Task::none();
    }
    let user = user_dir(state);
    match message {
        ProfileMessage::Rename(id, name) => {
            let result = profiles::rename(&user, &mut state.profiles, &id, &name);
            profiles_written(state, result);
        }
        ProfileMessage::Add => {
            let result = profiles::add(&user, &mut state.profiles, "").map(|_| ());
            profiles_written(state, result);
        }
        ProfileMessage::Delete(id) => {
            let Some(profile) = state.profiles.iter().find(|p| p.id == id) else {
                return Task::none();
            };
            state.modal = Some(Modal::confirm(
                tr_fmt(
                    &state.lang,
                    "Delete the profile {} and its saves? This cannot be undone; the save backups are kept.",
                    &[&profile.shown_name()],
                ),
                Message::Profile(ProfileMessage::DeleteConfirmed(id)),
            ));
        }
        ProfileMessage::DeleteConfirmed(id) => {
            state.modal = None;
            let result = profiles::delete(&user, &mut state.profiles, &id);
            profiles_written(state, result);
            // A controller that played it asks now.
            let mut records = pad_records(state);
            if records.iter().any(|(_, r)| r.profile == id) {
                for (_, record) in records.iter_mut().filter(|(_, r)| r.profile == id) {
                    record.profile = ASK.to_string();
                }
                set_pad_records(state, &records);
            }
        }
        ProfileMessage::Assign(key, profile) => {
            let mut records = pad_records(state);
            if let Some((_, record)) = records.iter_mut().find(|(k, _)| *k == key) {
                record.profile = profile;
                set_pad_records(state, &records);
            }
        }
        ProfileMessage::Forget(key) => {
            let mut records = pad_records(state);
            records.retain(|(k, _)| *k != key || k == KEYBOARD);
            set_pad_records(state, &records);
        }
    }
    Task::none()
}

/// A profile's label in the slot lists: its name, with its id when another has the same name.
fn profile_label(profile: &Profile, list: &[Profile]) -> String {
    let name = profile.shown_name();
    if list.iter().filter(|p| p.shown_name() == name).count() > 1 {
        format!("{name} ({})", profile.id)
    } else {
        name
    }
}

fn players_section<'a>(state: &State, lang: &str) -> Element<'a, Message> {
    let live = state.game.is_live();
    let mut body = column![section(state.rtl, &tr(lang, "Players"))].spacing(2);
    let pairs: Vec<(String, String)> = state
        .profiles
        .iter()
        .map(|p| (p.id.clone(), profile_label(p, &state.profiles)))
        .collect();
    let mut choices = vec![(ASK.to_string(), tr(lang, "Ask"))];
    choices.extend(pairs.iter().cloned());
    let records = pad_records(state);
    let last = records.len().saturating_sub(1);
    for (i, (key, record)) in records.iter().enumerate() {
        let connected = key == KEYBOARD || state.connected_pads.contains(key);
        let label = if key == KEYBOARD {
            tr(lang, "Keyboard and mouse")
        } else if connected {
            record.name.clone()
        } else {
            tr_fmt(lang, "{} (not connected)", &[&record.name])
        };
        let labels: Vec<String> = choices.iter().map(|(_, l)| l.clone()).collect();
        let selected = choices
            .iter()
            .find(|(value, _)| *value == record.profile)
            .map(|(_, l)| l.clone());
        let (pick_key, pick_choices) = (key.clone(), choices.clone());
        let pick = min_width(
            SELECT_MIN,
            pick_list(labels, selected, move |chosen: String| {
                pick_choices
                    .iter()
                    .find(|(_, l)| *l == chosen)
                    .map(|(value, _)| {
                        Message::Profile(ProfileMessage::Assign(pick_key.clone(), value.clone()))
                    })
                    .unwrap_or(Message::Noop)
            })
            .text_size(SELECT_TEXT)
            .style(theme::pick_list_dark),
        );
        let mut control = layout![pick].spacing(6).align_y(Center);
        if !connected {
            control = control.push(
                button(text(tr(lang, "Forget")))
                    .style(theme::button_flat)
                    .on_press(Message::Profile(ProfileMessage::Forget(key.clone()))),
            );
        }
        let mut notes = Vec::new();
        if key != KEYBOARD && profiles::may_mix_up(&records, i) {
            notes.push(tr(lang, "Another controller of this model has no serial number either: the two may be taken for each other."));
        }
        if record.profile != ASK
            && records[..i]
                .iter()
                .any(|(_, r)| r.profile == record.profile)
        {
            notes.push(tr(
                lang,
                "Another controller has this profile: the later one to join asks.",
            ));
        }
        if i == last {
            notes.push(tr(lang, PADS_NOTE));
        }
        let note = (!notes.is_empty()).then(|| notes.join(" "));
        body = body.push(row(state.rtl, &label, control.into(), note.as_deref()));
    }
    body = body.push(section(state.rtl, &tr(lang, "Profiles")));
    let last = state.profiles.len().saturating_sub(1);
    for (i, profile) in state.profiles.iter().enumerate() {
        let id = profile.id.clone();
        let mut field = text_input(&format!("Player {}", profile.id), &profile.name)
            .id(iced::widget::Id::from(format!(
                "text:profile:{}",
                profile.id
            )))
            .padding([6, 10])
            .width(SELECT_MIN)
            .style(theme::text_input_dark);
        let mut delete = button(text(tr(lang, "Delete"))).style(theme::button_flat);
        if !live {
            let rename_id = id.clone();
            field = field.on_input(move |name| {
                Message::Profile(ProfileMessage::Rename(rename_id.clone(), name))
            });
            // The last profile stays: slot 1 needs one.
            if state.profiles.len() > 1 {
                delete = delete.on_press(Message::Profile(ProfileMessage::Delete(id.clone())));
            }
        }
        let note = (i == last).then(|| tr(lang, PROFILES_NOTE));
        body = body.push(row(
            state.rtl,
            &tr_fmt(lang, "Profile {}", &[&profile.id]),
            layout![field, delete].spacing(6).align_y(Center).into(),
            note.as_deref(),
        ));
    }
    let mut add = button(text(tr(lang, "Add profile"))).style(theme::button_flat);
    if !live && state.profiles.len() < 64 {
        add = add.on_press(Message::Profile(ProfileMessage::Add));
    }
    body = body.push(row(
        state.rtl,
        "",
        add.into(),
        live.then(|| tr(lang, "Close the game to change the profiles."))
            .as_deref(),
    ));
    body.into()
}

// --- Save backups ---

/// Lists the backups of the saves folder and chooses the newest.
pub(crate) fn refresh_backups(state: &mut State) {
    if state.restoring_saves {
        return;
    }
    state.backup_details = save_restore::list(&user_dir(state), &state.paths.port_dir);
    state.backups = state.backup_details.iter().map(|s| s.key.clone()).collect();
    // Keep empty automatic directories visible as before; restoring one safely refuses it.
    for name in list_backups(&user_dir(state)) {
        if !state.backups.contains(&name) {
            state.backups.push(name);
        }
    }
    state.backup_choice = state.backups.first().cloned().unwrap_or_default();
}

/// Replaces the saves with backup `name`; returns the name of the backup of the replaced saves.
pub fn restore_saves(user_dir: &Path, name: &str) -> Result<Option<String>, String> {
    restore(user_dir, name, None)
        .map(|safety| {
            safety.and_then(|path| path.file_name().map(|n| n.to_string_lossy().into_owned()))
        })
        .map_err(|error| error.to_string())
}

/// Applies a save backups event.
pub fn backup_update(state: &mut State, message: BackupMessage) -> Task<Message> {
    let lang = state.lang.clone();
    match message {
        BackupMessage::Refresh if !state.restoring_saves => refresh_backups(state),
        BackupMessage::Choose(name) if !state.restoring_saves => state.backup_choice = name,
        BackupMessage::Refresh | BackupMessage::Choose(_) => {}
        BackupMessage::Restore => {
            if state.restoring_saves {
                return Task::none();
            }
            let name = state.backup_choice.clone();
            if name.is_empty() {
                return Task::none();
            }
            if refuse_while_live(state, LiveAction::RestoreSaves) {
                return Task::none();
            }
            let mut text = tr_fmt(
                &lang,
                "Replace the current saves with the backup {}? The current saves are backed up first.",
                &[&name],
            );
            if let Some(snapshot) = state.backup_details.iter().find(|s| s.key == name) {
                text += &format!("\n\n{}", snapshot.path.display());
                if state
                    .installation
                    .title_id()
                    .is_some_and(|id| backup_is_for_another_game(id, &snapshot.titles))
                {
                    text += &format!("\n\n{}", tr(&lang, "This backup is for a different game ID and may be incompatible. Game IDs will not be changed."));
                }
            }
            state.modal = Some(Modal::confirm(
                text,
                Message::Backup(BackupMessage::RestoreConfirmed),
            ));
        }
        BackupMessage::RestoreConfirmed => {
            if state.restoring_saves || refuse_while_live(state, LiveAction::RestoreSaves) {
                return Task::none();
            }
            state.modal = None;
            state.restoring_saves = true;
            let user = user_dir(state);
            let port = state.paths.port_dir.clone();
            let name = state.backup_choice.clone();
            return crate::ui::tasks::blocking_or(move || {
                save_restore::restore(&user, &port, &name, None)
                    .map(|path| path.map(|p| p.display().to_string()))
                    .map_err(|e| e.to_string())
            }, Err("Save restore stopped unexpectedly. Check the before-restore backup before trying again.".to_string()))
                .map(|result| Message::Backup(BackupMessage::Restored(result)));
        }
        BackupMessage::Restored(Ok(safety)) => {
            state.restoring_saves = false;
            // Every view of the saves folder follows, the trophies included; the backups are
            // listed again, which moves the choice: name the backup first.
            let name = state.backup_choice.clone();
            let saves = follow(state, Cause::Keys(&["user_dir"]));
            let mut body = tr_fmt(&lang, "Saves restored from {}.", &[&name]);
            if let Some(safety) = safety {
                body += &tr_fmt(&lang, " Previous saves: {}.", &[&safety]);
            }
            state.modal = Some(Modal::info(body));
            return saves;
        }
        BackupMessage::Restored(Err(error)) => {
            state.restoring_saves = false;
            state.modal = Some(Modal::error(tr_fmt(
                &lang,
                "Could not restore: {}",
                &[&error],
            )));
        }
    }
    Task::none()
}

// --- Game patches ---

fn saved_choice(state: &State, title_id: &str) -> Option<BTreeSet<String>> {
    let list = state
        .store
        .json("game_patches")?
        .get(title_id)?
        .as_array()?;
    Some(
        list.iter()
            .filter_map(|name| name.as_str().map(str::to_string))
            .collect(),
    )
}

/// The page's selection into the settings: the whole list for this game, in file order, without
/// the resolution and frame rate patches (the start adds those from `exmbo.ini`).
pub fn store_game_patches(state: &mut State) {
    let Some(title_id) = state.patches.title_id.clone() else {
        return;
    };
    let names: Vec<Value> = state
        .patches
        .selectable
        .iter()
        .filter(|meta| state.patches.chosen.contains(&meta.name))
        .map(|meta| Value::String(meta.name.clone()))
        .collect();
    let mut all = match state.store.json("game_patches") {
        Some(Value::Object(map)) => map.clone(),
        _ => Map::new(),
    };
    all.insert(title_id.clone(), Value::Array(names));
    state.store.set("game_patches", Value::Object(all));
    let mut offered = Map::new();
    if let Some(saved) = state.store.json("patches_offered") {
        offered.insert("patches_offered".into(), saved.clone());
    }
    mark_default_patches_offered(&mut offered, &title_id);
    if let Some(list) = offered.remove("patches_offered") {
        state.store.set("patches_offered", list);
    }
}

/// Reads the built-in patches of the game in `state.installation` into `state.patches`, keeping
/// the selection of the game that was shown until now.
pub(crate) fn refresh_game_patches(state: &mut State) {
    store_game_patches(state);
    let (title_id, profile) = (
        state.installation.title_id().map(str::to_string),
        state.installation.profile(),
    );
    let (Some(title_id), Some(profile)) = (title_id, profile) else {
        state.patches = PatchesView::default();
        return;
    };
    let xml = builtin_xml(&state.paths, profile);
    let metas = game_patch_metas(&xml, profile.app_version).unwrap_or_default();
    let chosen = saved_choice(state, &title_id).unwrap_or_else(|| {
        metas
            .iter()
            .filter(|meta| meta.enabled_by_default)
            .map(|meta| meta.name.clone())
            .collect()
    });
    state.patches = PatchesView {
        title_id: Some(title_id),
        selectable: selectable(&metas),
        chosen,
        version: profile.app_version.to_string(),
        xml_name: xml
            .file_name()
            .map(|name| name.to_string_lossy().into_owned())
            .unwrap_or_default(),
    };
}

/// Ticks or unticks a patch.
pub fn patch_toggled(state: &mut State, name: &str, on: bool) {
    if on {
        state.patches.chosen.insert(name.to_string());
    } else {
        state.patches.chosen.remove(name);
    }
    store_game_patches(state);
}

// --- View ---

/// A folder row with its note under it.
pub fn folder_row<'a>(state: &State, key: &str, label: &str, note: &str) -> Element<'a, Message> {
    let value = state.store.text(key);
    // Python `open_path`: an empty saves folder opens `DATA_DIR/user` (music: `DATA_DIR/music`); an unset game or update
    // folder has nothing to open.
    let open = match key {
        "user_dir" => Some(state.paths.user_dir(&value)),
        "music_dir" => Some(state.paths.music_dir(&value)),
        _ => (!value.is_empty()).then(|| PathBuf::from(&value)),
    };
    column![
        folder(state.rtl, key, label, &value, "", open, &state.lang),
        text(note.to_string()).size(13).style(theme::text_muted)
    ]
    .spacing(2)
    .align_x(if state.rtl { Right } else { Left })
    .into()
}

fn backups_row(state: &State) -> Element<'_, Message> {
    let lang = state.lang.as_str();
    let choose = min_width(
        SELECT_MIN,
        pick_list(
            state.backups.clone(),
            (!state.backup_choice.is_empty()).then(|| state.backup_choice.clone()),
            |name| Message::Backup(BackupMessage::Choose(name)),
        )
        .text_size(SELECT_TEXT)
        .style(theme::pick_list_dark),
    );
    let restore = button(text(tr(lang, "Restore")))
        .style(theme::button_flat)
        .on_press(Message::Backup(BackupMessage::Restore));
    let refresh = button(text(tr(lang, "Refresh")))
        .style(theme::button_flat)
        .on_press(Message::Backup(BackupMessage::Refresh));
    let controls = row(
        state.rtl,
        &tr(lang, "Save backups"),
        layout![choose, restore, refresh]
            .spacing(6)
            .align_y(Center)
            .into(),
        Some(&tr_fmt(
            lang,
            "Automatic backups keep the last {} starts. Before-restore backups are kept separately and are never automatically deleted.",
            &[&KEEP.to_string()],
        )),
    );
    let mut body = column![controls].spacing(4);
    if let Some(snapshot) = state
        .backup_details
        .iter()
        .find(|s| s.key == state.backup_choice)
    {
        let titles = snapshot
            .titles
            .iter()
            .cloned()
            .collect::<Vec<_>>()
            .join(", ");
        body = body.push(
            text(tr_fmt(
                lang,
                "{} · {} files · {} bytes · Game IDs: {}",
                &[
                    &tr(lang, snapshot.source.label()),
                    &snapshot.files.to_string(),
                    &snapshot.bytes.to_string(),
                    &titles,
                ],
            ))
            .size(12),
        );
        body = body.push(
            text(format!(
                "{}\n{}",
                snapshot.time_label(),
                snapshot.path.display()
            ))
            .size(12),
        );
        if state
            .installation
            .title_id()
            .is_some_and(|id| backup_is_for_another_game(id, &snapshot.titles))
        {
            body = body.push(text(tr(lang, "This backup is for a different game ID and may be incompatible. Game IDs will not be changed.")).size(12));
        }
    }
    body.into()
}

pub fn view(state: &State) -> Element<'_, Message> {
    let lang = state.lang.as_str();
    let hint = |english: &str| tr(lang, english);
    let language = state.store.text("language");
    let (language_pairs, shown_language) = game_languages(state, &language, lang);
    let default_saves = state.paths.user_dir("").display().to_string();
    let default_music = state.paths.music_dir("").display().to_string();
    // The Python marks a row that needs a new start of the game with a small `restart` note.

    let mut page = column![
        install_section(state),
        section(state.rtl, &tr(lang, "Folders")),
        folder_row(
            state,
            "game_dir",
            &tr(lang, "Game folder"),
            &hint(
                "Your own dump of the game (eboot.bin, sce_module, sce_sys): Robot vs exMBO, any region and version."
            ),
        ),
        folder_row(
            state,
            "update_dir",
            &tr(lang, "Update folder (optional)"),
            &hint(
                "Only if the update is dumped apart from the game: it is laid over the game folder without changing either. Leave empty when the game folder already has the update."
            ),
        ),
        folder_row(
            state,
            "user_dir",
            &tr(lang, "Saves folder"),
            &tr_fmt(
                lang,
                "Empty: {} (shader caches are kept there too).",
                &[&default_saves],
            ),
        ),
        folder_row(
            state,
            "music_dir",
            &tr(lang, "Music folder"),
            &tr_fmt(
                lang,
                "Your own MP3 files (up to 300, no subfolders). Add them with BGM Import in the game's menus. Empty: {}.",
                &[&default_music],
            ),
        ),
        section(state.rtl, &tr(lang, "Saves")),
        backups_row(state),
        players_section(state, lang),
        section(state.rtl, &tr(lang, "Language")),
        row(
            state.rtl,
            &tr(lang, "Game language"),
            select_pairs("language", &language_pairs, &shown_language),
            Some(&hint(LANGUAGE_NOTE)),
        ),
    ];
    // The cheats ("Cheat: ..." patches), closed at first, one check box each.
    let cheats: Vec<&PatchMeta> = state
        .patches
        .selectable
        .iter()
        .filter(|m| m.name.starts_with(CHEAT_PREFIX))
        .collect();
    if !cheats.is_empty() {
        let open = state.open_sections.contains(&CHEATS);
        page = page.push(section_fold(state.rtl, &tr(lang, "Cheats"), open, CHEATS));
        if open {
            page = page.push(
                text(tr(lang, CHEATS_HINT))
                    .size(12)
                    .style(theme::text_muted),
            );
            for meta in cheats {
                let name = meta.name.clone();
                let label = tr(lang, name.strip_prefix(CHEAT_PREFIX).unwrap_or(&name));
                let checked = state.patches.chosen.contains(&name);
                page = page.push(toggle_row(
                    state.rtl,
                    &label,
                    checked,
                    Some(move |on| Message::PatchToggled(name.clone(), on)),
                    None,
                ));
            }
        }
    }
    page.spacing(2).into()
}

/// The folding section of the Game page with the cheats (`State::open_sections`).
pub const CHEATS: &str = "game_cheats";

/// The line under the Cheats heading; the translation tables key on this text.
const CHEATS_HINT: &str = "Changes the game.";

/// Whether a backup holding the saves of `titles` belongs to another game than `current`. The
/// releases of one game (MAXIBOOST ON's CUSA18683/CUSA18758/CUSA15006) share their saves.
pub fn backup_is_for_another_game(current: &str, titles: &BTreeSet<String>) -> bool {
    let current_game = game_profile(Some(current), None);
    let same = |title: &str| {
        title == current
            || current_game.is_some_and(|game| game_profile(Some(title), None) == Some(game))
    };
    !titles.is_empty() && !titles.iter().any(|t| same(t))
}

/// The Game language list: every language the PS4 system offers the game.
pub fn game_languages(_state: &State, chosen: &str, lang: &str) -> (Vec<(String, String)>, String) {
    let pairs = choice_pairs(LANGUAGES, lang);
    let shown = if pairs.iter().any(|(code, _)| code == chosen) {
        chosen.to_string()
    } else {
        pairs
            .first()
            .map(|(code, _)| code.clone())
            .unwrap_or_default()
    };
    (pairs, shown)
}

// --- SanctuaryPort: install from PKG ---

/// The state of a PKG install, shared between its thread and the view.
#[derive(Debug, Default)]
pub struct PkgStatus {
    pub running: bool,
    /// What the row shows: the file and percent, or the result.
    pub text: String,
    /// The game folder an install wrote; the next tick sets it as the game folder.
    pub installed_game: Option<std::path::PathBuf>,
    /// The update folder an install wrote; the next tick sets it as the update folder.
    pub installed_update: Option<std::path::PathBuf>,
}

fn status_lock(status: &Arc<Mutex<PkgStatus>>) -> MutexGuard<'_, PkgStatus> {
    // A panic in an older parser must not poison the status and leave the button disabled.
    status
        .lock()
        .unwrap_or_else(|poisoned| poisoned.into_inner())
}

/// Clears `running` when the install thread ends, including on a panic.
struct RunningGuard {
    status: Arc<Mutex<PkgStatus>>,
    lang: String,
}

impl Drop for RunningGuard {
    fn drop(&mut self) {
        let mut status = status_lock(&self.status);
        if status.running {
            status.running = false;
            status.text = tr(&self.lang, "Install failed: internal error");
        }
    }
}

/// Where PKGs install: `~/Games/PS4` (the game in `<TITLE_ID>`, add-ons in `addcont/`).
/// Windows has no `HOME`: the user folder. (Before, the path stayed relative and the add-ons
/// landed in the launcher's own folder; run.py still looks there, GitHub #13.)
pub fn pkg_games_dir() -> std::path::PathBuf {
    crate::core::install_dir::default_dir()
}

/// The install folder shown and used: the setting, or the historical default when empty.
pub fn install_dir(state: &State) -> std::path::PathBuf {
    let path = crate::core::install_dir::resolve(
        &state.store.text("install_dir"),
        state.paths.install_dir_default(),
    );
    if path.is_absolute() || crate::core::install_dir::is_drive_relative_or_root_relative(&path) {
        path
    } else {
        std::env::current_dir().unwrap_or_default().join(path)
    }
}

/// Installs `files` one after the other in a thread: games first, then add-ons.
pub fn start_pkg_install(state: &mut State, files: Vec<std::path::PathBuf>) {
    use crate::core::pkg_install;
    if files.is_empty() {
        return;
    }
    let status = state.pkg_install.clone();
    {
        let mut s = status_lock(&status);
        if s.running {
            return;
        }
        // Busy before validation: a slow UNC path must not let a second click start another
        // install into the same folder.
        s.running = true;
        s.text = tr(&state.lang, "Reading the PKG files…");
    }
    // Before any PKG is opened: the folder can hold it, and the free space is there.
    let games = install_dir(state);
    let needed = files
        .iter()
        .filter_map(|file| std::fs::metadata(file).ok())
        .map(|meta| meta.len())
        .sum();
    let games = match crate::core::install_dir::validate(&games, needed, &state.paths.port_dir) {
        Ok(games) => games,
        Err(error) => {
            let message = error.message(&state.lang);
            {
                let mut s = status_lock(&status);
                s.running = false;
                s.text = format!("✗ {message}");
            }
            state.modal = Some(Modal::error(message));
            return;
        }
    };
    let lang = state.lang.clone();
    std::thread::spawn(move || {
        let _running = RunningGuard {
            status: status.clone(),
            lang: lang.clone(),
        };
        let mut result = Vec::new();
        // `validate` returned the canonical root; use it exactly as-is. Re-resolving here would
        // let a symlink/junction swap between validation and the worker move the install root.
        let mut jobs = Vec::new();
        for file in files {
            match pkg_install::read_info(&file) {
                Ok(info) => jobs.push((file, info)),
                Err(error) => result.push(format!("✗ {}: {error}", file.display())),
            }
        }
        // The game first, then its update, then the add-ons.
        jobs.sort_by_key(|(_, info)| (!info.is_game(), info.is_patch()));
        let count = jobs.len();
        let mut game_dir = None;
        let mut update_dir = None;
        for (n, (file, info)) in jobs.into_iter().enumerate() {
            let target = match pkg_install::prepare_target(&info, &games) {
                Ok(target) => target,
                Err(error) => {
                    result.push(format!("✗ {}: {error}", info.content_id));
                    continue;
                }
            };
            let name = info.content_id.clone();
            let shared = status.clone();
            let mut progress = |done: u64, total: u64, current: &str| {
                let mut s = status_lock(&shared);
                let percent = (done.saturating_mul(100)).checked_div(total).unwrap_or(100);
                s.text = format!("{}/{count} · {name} · {percent}% · {current}", n + 1);
                true
            };
            match pkg_install::install(&file, &target, &mut progress) {
                Ok(_) => {
                    if info.is_patch() {
                        update_dir = Some(target.clone());
                    } else if info.is_game() {
                        game_dir = Some(target.clone());
                    }
                    result.push(format!("✓ {name}"));
                }
                Err(e) => result.push(format!("✗ {name}: {e}")),
            }
        }
        let mut s = status_lock(&status);
        s.running = false;
        s.installed_game = game_dir;
        s.installed_update = update_dir;
        s.text = format!("{} {}", tr(&lang, "Install finished:"), result.join("  "));
    });
}

/// The Install folder row (Initial setup, Step 1 and Game > Folders): where Install from PKG
/// extracts. An empty setting shows the historical default, so nothing changes unless it is set.
pub fn install_folder_row(state: &State) -> Element<'_, Message> {
    let lang = state.lang.as_str();
    let value = install_dir(state).display().to_string();
    column![
        folder(
            state.rtl,
            "install_dir",
            &tr(lang, "Install folder"),
            &value,
            "",
            Some(PathBuf::from(&value)),
            lang,
        ),
        text(tr_fmt(
            lang,
            "Where “Install from PKG…” extracts the game and add-ons. Leave empty for {}.",
            &[&state.paths.install_dir_default().display().to_string()],
        ))
        .size(13)
        .style(theme::text_muted),
    ]
    .spacing(2)
    .align_x(if state.rtl { Right } else { Left })
    .into()
}

fn install_section(state: &State) -> Element<'_, Message> {
    let lang = state.lang.as_str();
    column![
        section(state.rtl, &tr(lang, "Installation")),
        install_folder_row(state),
        install_row(state, &tr(lang, "Game and add-ons")),
    ]
    .spacing(2)
    .into()
}

/// The Install from PKG row (also on the first start's Folders step), named `label`.
pub fn install_row<'a>(state: &'a State, label: &str) -> Element<'a, Message> {
    let lang = state.lang.as_str();
    let (running, text) = state
        .pkg_install
        .lock()
        .map(|s| (s.running, s.text.clone()))
        .unwrap_or_default();
    let mut button = iced::widget::button(iced::widget::text(tr(lang, "Install from PKG…")))
        .style(theme::button_flat);
    if !running {
        button = button.on_press(Message::InstallPkg);
    }
    let note = if text.is_empty() {
        tr_fmt(
            lang,
            "Your own game and add-on PKG files: they are installed into {} and the game folder is set.",
            &[&install_dir(state).display().to_string()],
        )
    } else {
        text
    };
    row(state.rtl, label, button.into(), Some(&note))
}
