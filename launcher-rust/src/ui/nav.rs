//! Gamepad and keyboard navigation: a focus ring over the interactive widgets of whatever the
//! launcher shows (the Home block, a drawer page, the first-run setup, a menu or a dialog).
//!
//! The ring is an app-level list of [`Target`]s, built from the same translated row labels the
//! views draw. `widgets::row` tags every setting row with an id, so the ring can find its bounds
//! with an iced widget operation and draw the highlight over it; the page scrolls the focused row
//! into view. iced 0.14 only implements the widget focus operations for text inputs, so buttons,
//! check boxes, drop-downs and sliders cannot use `focus_next`; this list is the replacement.

use std::collections::HashMap;
use std::sync::atomic::{AtomicBool, Ordering};

use iced::advanced::widget::operation::{self, Operation, Outcome};
use iced::widget::{container, operation as widget_operation, pin, space, Id};
use iced::{Border, Color, Element, Length, Point, Rectangle, Task, Vector};
use serde_json::Value;

use crate::core::i18n::tr;
use crate::core::options::{
    ANISOTROPY, DISPLAY_MODES, GAME_GLYPH_STYLES, GTAO_MODES, MENU_CONFIRM_STYLES, ONLINE_MODES,
};
use crate::ui::app::{Message, State};
use crate::ui::lang_menu::LangMessage;
use crate::ui::pages::advanced::{self, CheckRow};
use crate::ui::pages::controls::{ControlsMessage, PadChoice};
use crate::ui::pages::game::{self, BackupMessage};
use crate::ui::pages::graphics::{self, RESTART_MARK};
use crate::ui::pages::mapper::MapperMessage;
use crate::ui::pages::performance::{self, SelectRow};
use crate::ui::pages::server::ServerMessage;
use crate::ui::pages::trophies::{Filter, TrophiesMessage};
use crate::ui::pages::Page;
use crate::ui::setup::{SetupMessage, Step};
use crate::ui::version_menu::VersionMessage;
use crate::ui::widgets::choice_pairs;
use crate::ui::widgets::modal::{ModalKind, ModalMessage};

/// The id of the drawer page's scrollable, so the focus ring can bring a row into view.
pub const SCROLL_ID: &str = "nav-scroll";
/// The id of the drawn ring, for the tests.
pub const RING_ID: &str = "nav-ring";

/// Whether gilrs opened the pads at least once this run. The old SDL tab pad then stops handling
/// A/B/LB/RB (it still lists the controllers for Game > Players); if gilrs is missing, SDL keeps
/// the old fallback working.
static GILRS_AVAILABLE: AtomicBool = AtomicBool::new(false);

/// Whether gilrs is reading the pads.
pub fn pad_available() -> bool {
    GILRS_AVAILABLE.load(Ordering::Relaxed)
}

/// One focus stop: what A runs, and what left/right change without leaving it.
#[derive(Debug, Clone)]
pub struct Target {
    pub id: String,
    pub activate: Option<Message>,
    pub left: Option<Message>,
    pub right: Option<Message>,
}

impl Target {
    fn new(id: String, activate: Message) -> Target {
        Target {
            id,
            activate: Some(activate),
            left: None,
            right: None,
        }
    }

    fn plain(id: String) -> Target {
        Target {
            id,
            activate: None,
            left: None,
            right: None,
        }
    }
}

/// What a pad or key asks the ring to do.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum NavAction {
    FocusNext,
    FocusPrevious,
    AdjustLeft,
    AdjustRight,
    Activate,
    Back,
    PageNext,
    PagePrevious,
    Play,
}

/// The buttons the launcher reads, named after their Xbox labels (the Steam Deck's Steam Input
/// usually presents an Xbox pad) with the PlayStation name in parentheses where it differs.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum PadButton {
    A,
    B,
    LeftBumper,
    RightBumper,
    Start,
    DPadUp,
    DPadDown,
    DPadLeft,
    DPadRight,
    LeftStickUp,
    LeftStickDown,
    LeftStickLeft,
    LeftStickRight,
}

/// The action of one button, or `None` for a button the launcher does not use.
///
/// The ring moves on the D-pad and the left stick; A activates, B goes back, LB/RB change tab,
/// Start plays from Home. Left/right on a drop-down or slider adjusts it first, then moves on.
pub fn button_action(button: PadButton) -> Option<NavAction> {
    match button {
        PadButton::A => Some(NavAction::Activate),
        PadButton::B => Some(NavAction::Back),
        PadButton::LeftBumper => Some(NavAction::PagePrevious),
        PadButton::RightBumper => Some(NavAction::PageNext),
        PadButton::Start => Some(NavAction::Play),
        PadButton::DPadUp | PadButton::LeftStickUp => Some(NavAction::FocusPrevious),
        PadButton::DPadDown | PadButton::LeftStickDown => Some(NavAction::FocusNext),
        PadButton::DPadLeft | PadButton::LeftStickLeft => Some(NavAction::AdjustLeft),
        PadButton::DPadRight | PadButton::LeftStickRight => Some(NavAction::AdjustRight),
    }
}

/// The ring's state: the focused target's id, the last measured bounds, and whether a text
/// input currently owns the keyboard.
#[derive(Debug, Default)]
pub struct NavState {
    pub focus: Option<String>,
    pub bounds: HashMap<String, Rectangle>,
    pub scroll: Option<ScrollInfo>,
    pub text_focused: bool,
}

/// The drawer page's scrolling window: the focus ring translates a row's content bounds with
/// this to draw the highlight in window coordinates, and scrolls when a row is out of view.
#[derive(Debug, Clone, Copy)]
pub struct ScrollInfo {
    pub viewport: Rectangle,
    pub content: Rectangle,
    pub translation: Vector,
}

/// What the bounds operation answers.
#[derive(Debug, Clone, Default)]
pub struct NavLayout {
    pub bounds: HashMap<String, Rectangle>,
    pub scroll: Option<ScrollInfo>,
}

/// The widget id of a focus target. The `nav:` prefix keeps it out of the other operations.
pub fn widget_id(id: &str) -> Id {
    Id::from(format!("nav:{id}"))
}

/// The id of the setting row whose translated label is `label` (the id `widgets::row` writes).
pub fn row_id(label: &str) -> String {
    format!("row:{label}")
}

/// The id of a standalone button (`action:name`).
pub fn action_id(name: &str) -> String {
    format!("action:{name}")
}

/// Wraps `element` so the bounds operation can find it; the container itself adds no space.
pub fn tag<'a>(id: &str, element: Element<'a, Message>) -> Element<'a, Message> {
    container(element).id(widget_id(id)).into()
}

/// As [`tag`], for a row that should keep filling the drawer's width.
pub fn tag_line<'a>(id: &str, element: Element<'a, Message>) -> Element<'a, Message> {
    container(element)
        .id(widget_id(id))
        .width(Length::Fill)
        .into()
}

/// Wraps a row's line so it becomes one focus stop (`widgets::row::lay_out`).
pub fn tag_row<'a>(label: &str, element: Element<'a, Message>) -> Element<'a, Message> {
    tag_line(&row_id(label), element)
}

/// The bounds operation: records every wanted focus container and the drawer scrollable.
/// `Id` has no string accessor, so the operation carries the ids it is looking for.
#[derive(Default)]
struct BoundsOperation {
    wanted: HashMap<Id, String>,
    bounds: HashMap<String, Rectangle>,
    scroll: Option<ScrollInfo>,
}

impl Operation<NavLayout> for BoundsOperation {
    fn traverse(&mut self, operate: &mut dyn FnMut(&mut dyn Operation<NavLayout>)) {
        operate(self);
    }

    fn container(&mut self, id: Option<&Id>, bounds: Rectangle) {
        if let Some(id) = id {
            if let Some(name) = self.wanted.get(id) {
                self.bounds.insert(name.clone(), bounds);
            }
        }
    }

    fn scrollable(
        &mut self,
        id: Option<&Id>,
        bounds: Rectangle,
        content_bounds: Rectangle,
        translation: Vector,
        _state: &mut dyn operation::Scrollable,
    ) {
        if id.is_some_and(|id| *id == Id::new(SCROLL_ID)) {
            self.scroll = Some(ScrollInfo {
                viewport: bounds,
                content: content_bounds,
                translation,
            });
        }
    }

    fn finish(&self) -> Outcome<NavLayout> {
        Outcome::Some(NavLayout {
            bounds: self.bounds.clone(),
            scroll: self.scroll,
        })
    }
}

/// Reports whether a text input currently has the keyboard focus. Unlike `find_focused`, this
/// always answers, so the flag goes back to false when the field loses focus.
#[derive(Default)]
struct TextFocusOperation {
    focused: bool,
}

impl Operation<bool> for TextFocusOperation {
    fn traverse(&mut self, operate: &mut dyn FnMut(&mut dyn Operation<bool>)) {
        operate(self);
    }

    fn focusable(
        &mut self,
        id: Option<&Id>,
        _bounds: Rectangle,
        state: &mut dyn operation::Focusable,
    ) {
        if id.is_some() && state.is_focused() {
            self.focused = true;
        }
    }

    fn finish(&self) -> Outcome<bool> {
        Outcome::Some(self.focused)
    }
}

/// The text-focus poll task.
pub fn text_focus() -> Task<Message> {
    iced::advanced::widget::operate(TextFocusOperation::default()).map(Message::NavTextFocus)
}

/// Measures the tagged widgets of the current view and the drawer scrollable. A ring left on a
/// target that the new view no longer draws (a menu that closed, a row that folded) is dropped.
pub fn sync_bounds(state: &mut State) -> Task<Message> {
    let targets = targets(state);
    if state
        .nav
        .focus
        .as_ref()
        .is_some_and(|focus| !targets.iter().any(|target| &target.id == focus))
    {
        state.nav.focus = None;
    }
    let wanted: HashMap<Id, String> = targets
        .into_iter()
        .map(|target| (widget_id(&target.id), target.id))
        .collect();
    iced::advanced::widget::operate(BoundsOperation {
        wanted,
        ..BoundsOperation::default()
    })
    .map(Message::NavBounds)
}

fn translated(rect: Rectangle, translation: Vector) -> Rectangle {
    Rectangle::new(
        Point::new(rect.x - translation.x, rect.y - translation.y),
        rect.size(),
    )
}

/// Stores what the bounds operation measured and, when the focused row left the drawer's
/// window, answers the scroll task that brings it back into view.
pub fn apply_layout(state: &mut State, layout: NavLayout) -> Option<Task<Message>> {
    state.nav.bounds = layout.bounds;
    state.nav.scroll = layout.scroll;
    let focus = state.nav.focus.clone()?;
    let rect = *state.nav.bounds.get(&focus)?;
    let scroll = state.nav.scroll?;
    if !scroll.content.contains(Point::new(rect.x, rect.y)) {
        return None;
    }
    let visible = translated(rect, scroll.translation);
    let margin = 24.0;
    let top = scroll.viewport.y + margin;
    let bottom = scroll.viewport.y + scroll.viewport.height - margin;
    let delta = if visible.y < top {
        visible.y - top
    } else if visible.y + visible.height > bottom {
        visible.y + visible.height - bottom
    } else {
        0.0
    };
    (delta.abs() > 0.5).then(|| {
        widget_operation::scroll_by(
            Id::new(SCROLL_ID),
            operation::scrollable::AbsoluteOffset { x: 0.0, y: delta },
        )
        .map(|()| Message::Noop)
    })
}

/// The ring's rectangle in window coordinates for the current view.
fn visible_rect(state: &State) -> Option<Rectangle> {
    let focus = state.nav.focus.as_ref()?;
    let rect = *state.nav.bounds.get(focus)?;
    match state.nav.scroll {
        Some(scroll) if scroll.content.contains(Point::new(rect.x, rect.y)) => {
            Some(translated(rect, scroll.translation))
        }
        _ => Some(rect),
    }
}

/// Draws a clear red ring over the focused row. It sits above every other layer (the dialogs
/// included) so the player always sees where the pad will act.
pub fn ring(state: &State) -> Option<Element<'_, Message>> {
    let rect = visible_rect(state)?;
    if rect.width <= 0.0 || rect.height <= 0.0 {
        return None;
    }
    let glow = Color {
        a: 0.16,
        ..crate::ui::theme::palette::ACCENT_HI
    };
    let line = container(space())
        .id(RING_ID)
        .width(Length::Fixed(rect.width))
        .height(Length::Fixed(rect.height))
        .style(move |_| container::Style {
            background: Some(iced::Background::Color(glow)),
            border: Border {
                color: crate::ui::theme::palette::ACCENT_HI,
                width: 2.0,
                radius: 4.0.into(),
            },
            ..container::Style::default()
        });
    Some(pin(line).x(rect.x).y(rect.y).into())
}

// --- The target lists ---------------------------------------------------------------------

fn t(lang: &str, english: &str) -> String {
    tr(lang, english)
}

fn row(lang: &str, english: &str) -> String {
    row_id(&t(lang, english))
}

fn restart(lang: &str, english: &str) -> String {
    row_id(&format!("{}  {RESTART_MARK}", t(lang, english)))
}

fn action(name: &str) -> String {
    action_id(name)
}

fn checkbox(lang: &str, english: &str, key: &str, checked: bool) -> Target {
    checkbox_id(row(lang, english), key, checked)
}

fn checkbox_id(id: String, key: &str, checked: bool) -> Target {
    Target::new(id, Message::Set(key.to_string(), Value::Bool(!checked)))
}

fn cycle(pairs: &[(String, String)], current: &str, forward: bool) -> Option<String> {
    let index = pairs.iter().position(|(value, _)| value == current)?;
    if pairs.is_empty() {
        return None;
    }
    let next = if forward {
        (index + 1) % pairs.len()
    } else {
        (index + pairs.len() - 1) % pairs.len()
    };
    Some(pairs[next].0.clone())
}

fn select(key: &str, pairs: &[(String, String)], current: &str) -> Target {
    let left = cycle(pairs, current, false)
        .map(|value| Message::Set(key.to_string(), Value::String(value)));
    let right = cycle(pairs, current, true)
        .map(|value| Message::Set(key.to_string(), Value::String(value)));
    let mut target = Target::new(format!("select:{key}"), Message::Noop);
    // The row widget is the focus stop; keep its id.
    target.id = String::new();
    target.left = left;
    target.right = right.clone();
    target.activate = right;
    target
}

/// A row whose drop-down changes the setting `key`, from a `SelectRow`.
fn select_row_target(lang: &str, label: &str, row: &SelectRow) -> Target {
    let mut target = select(row.key, &row.pairs, &row.current);
    target.id = row_id(&t(lang, label));
    target
}

fn select_pairs_target(
    lang: &str,
    label: &str,
    key: &str,
    pairs: &[(String, String)],
    current: &str,
) -> Target {
    let mut target = select(key, pairs, current);
    target.id = row_id(&t(lang, label));
    target
}

fn slider_target(lang: &str, label: &str, key: &str, low: f32, high: f32, value: f32) -> Target {
    let step = |delta: f32| -> Message {
        let next = (value + delta).clamp(low, high);
        Message::Set(key.to_string(), Value::from(next as i64))
    };
    let mut target = Target::new(row(lang, label), step(1.0));
    target.left = Some(step(-1.0));
    target.right = Some(step(1.0));
    target
}

fn performance_row<'a>(rows: &'a [SelectRow], key: &str) -> Option<&'a SelectRow> {
    rows.iter().find(|row| row.key == key)
}

fn aspect_target(lang: &str, state: &State) -> Target {
    let options = performance::aspect_options(state);
    let pairs: Vec<(String, String)> = options
        .iter()
        .map(|value| (value.clone(), value.clone()))
        .collect();
    let left = cycle(&pairs, &state.aspect, false).map(Message::Aspect);
    let right = cycle(&pairs, &state.aspect, true).map(Message::Aspect);
    let mut target = Target::new(row(lang, "Aspect ratio"), Message::Noop);
    target.left = left;
    target.right = right;
    target.activate = target.right.clone();
    target
}

fn upscaling_target(lang: &str, state: &State) -> Target {
    let pairs: Vec<(String, String)> = graphics::UPSCALING
        .iter()
        .map(|(id, en, _)| (id.to_string(), t(lang, en)))
        .collect();
    let current = graphics::upscaling_now(state);
    let left = cycle(&pairs, current, false).map(Message::Upscaling);
    let right = cycle(&pairs, current, true).map(Message::Upscaling);
    let mut target = Target::new(row(lang, "Upscaling"), Message::Noop);
    target.left = left;
    target.right = right;
    target.activate = target.right.clone();
    target
}

/// A row from `widgets::row` whose A runs a message.
fn action_row(lang: &str, english: &str, message: Message) -> Target {
    Target::new(row(lang, english), message)
}

/// The targets of the Home screen and its connection card.
fn home_targets(state: &State) -> Vec<Target> {
    let lang = state.lang.as_str();
    let mut targets = Vec::new();
    if state.game.is_live() {
        targets.push(Target::new(action("stop"), Message::Stop));
    } else if state.game.is_copying() {
        // No action this frame.
    } else {
        targets.push(Target::new(action("play"), Message::Play));
    }
    targets.push(Target::new(
        action("language"),
        Message::Lang(LangMessage::Toggle),
    ));
    // The connection card's rows (the right-to-left mirror does not change them).
    targets.extend(connection_targets(state, lang, true));
    add_links(&mut targets);
    targets
}

/// The rows of the Home connection card and the Network page that share the same controls.
fn connection_targets(state: &State, lang: &str, compact: bool) -> Vec<Target> {
    let mode = state.store.text("online_mode");
    let mut targets = vec![checkbox(
        lang,
        "Find LAN servers at launch",
        "server_auto_discovery",
        state.store.flag("server_auto_discovery"),
    )];
    targets.push(action_row(
        lang,
        if compact {
            "home-server-discover"
        } else {
            "server-discover"
        },
        Message::Server(ServerMessage::Discover),
    ));
    targets.push(select_pairs_target(
        lang,
        "Mode",
        "online_mode",
        &choice_pairs(ONLINE_MODES, lang),
        &mode,
    ));
    if matches!(mode.as_str(), "local" | "host") {
        let started = state.server.process.started_by_us;
        targets.push(action_row(
            lang,
            if compact {
                "home-server-actions"
            } else {
                "server-actions"
            },
            Message::Server(if started {
                ServerMessage::Stop
            } else {
                ServerMessage::Start
            }),
        ));
        if !compact {
            if mode == "host" {
                targets.push(checkbox(
                    lang,
                    "Open ports automatically (UPnP)",
                    "upnp",
                    state.store.flag("upnp"),
                ));
            }
            targets.push(checkbox(
                lang,
                "Start the server when PLAY needs it",
                "server_auto_start",
                state.store.flag("server_auto_start"),
            ));
            targets.push(checkbox(
                lang,
                "Stop server when the game exits",
                "server_stop_on_exit",
                state.store.flag("server_stop_on_exit"),
            ));
            targets.push(checkbox(
                lang,
                "Keep running after the game",
                "server_keep_running",
                state.store.flag("server_keep_running"),
            ));
        }
    }
    if mode == "join" && !compact {
        targets.push(action_row(
            lang,
            "server-join-host",
            Message::Server(ServerMessage::JoinHost),
        ));
    }
    targets
}

fn graphics_targets(state: &State) -> Vec<Target> {
    let lang = state.lang.as_str();
    let rows = performance::rows(state, lang);
    let ini = |key: &str| state.store.text(key);
    let mut targets = Vec::new();
    targets.push(select_pairs_target(
        lang,
        "Display mode",
        "display_mode",
        &choice_pairs(DISPLAY_MODES, lang),
        &ini("display_mode"),
    ));
    if let Some(row) = performance_row(&rows, "fps_limit") {
        targets.push(select_row_target(lang, "Frame rate limit", row));
    }
    targets.push(checkbox_id(
        restart(lang, "V-Sync"),
        "vertical_sync",
        state.store.flag("vertical_sync"),
    ));
    if state.gpus.len() > 1 || !ini("gpu_id").is_empty() {
        if let Some(row) = performance_row(&rows, "gpu_id") {
            targets.push(select_row_target(
                lang,
                &format!("{}  {RESTART_MARK}", t(lang, "Graphics card")),
                row,
            ));
        }
    }
    targets.push(checkbox(
        lang,
        "Show performance overlay",
        "show_fps",
        state.store.flag("show_fps"),
    ));
    targets.push(aspect_target(lang, state));
    if let Some(row) = performance_row(&rows, "render_resolution") {
        targets.push(select_row_target(
            lang,
            &format!("{}  {RESTART_MARK}", t(lang, "Render resolution")),
            row,
        ));
    }
    targets.push(upscaling_target(lang, state));
    targets.push(checkbox(
        lang,
        "Sharpening (RCAS)",
        "rcas",
        state.store.flag("rcas"),
    ));
    if state.store.flag("rcas") {
        targets.push(slider_target(
            lang,
            "Sharpening strength",
            "rcas_strength",
            0.0,
            100.0,
            crate::ui::pages::controls::ini_number(state, "rcas_strength"),
        ));
    }
    targets.push(select_pairs_target(
        lang,
        "GTAO (experimental)",
        "gtao",
        &choice_pairs(GTAO_MODES, lang),
        &ini("gtao"),
    ));
    targets.push(Target::new(
        format!("section:{}", graphics::MORE_OPTIONS),
        Message::ToggleSection(graphics::MORE_OPTIONS),
    ));
    if state.open_sections.contains(&graphics::MORE_OPTIONS) {
        if let Some(row) = performance_row(&rows, "no_msaa") {
            targets.push(select_row_target(
                lang,
                &format!("{}  {RESTART_MARK}", t(lang, "MSAA")),
                row,
            ));
        }
        // FXAA is a check box, or a disabled row while FSR 3 smooths edges itself.
        if graphics::upscaling_now(state) == "fsr3" {
            targets.push(Target::plain(row(lang, "FXAA")));
        } else {
            targets.push(checkbox(lang, "FXAA", "fxaa", state.store.flag("fxaa")));
        }
        targets.push(select_pairs_target(
            lang,
            &format!("{}  {RESTART_MARK}", t(lang, "Anisotropic filtering")),
            "anisotropy",
            &choice_pairs(ANISOTROPY, lang),
            &ini("anisotropy"),
        ));
    }
    targets
}

fn folder_targets(state: &State, key: &str) -> Vec<Target> {
    let browse = Target::new(
        action(&format!("folder-browse:{key}")),
        Message::Browse(key.to_string()),
    );
    let mut targets = vec![browse];
    if !state.store.text(key).trim().is_empty()
        || ["user_dir", "music_dir", "install_dir"].contains(&key)
    {
        let path = if key == "user_dir" {
            Some(state.paths.user_dir(&state.store.text(key)))
        } else if key == "music_dir" {
            Some(state.paths.music_dir(&state.store.text(key)))
        } else if key == "install_dir" {
            Some(game::install_dir(state))
        } else {
            Some(std::path::PathBuf::from(state.store.text(key)))
        };
        if let Some(path) = path {
            targets.push(Target::new(
                action(&format!("folder-open:{key}")),
                Message::OpenFolder(path),
            ));
        }
    }
    targets
}

fn game_targets(state: &State) -> Vec<Target> {
    let lang = state.lang.as_str();
    let mut targets = Vec::new();
    targets.extend(folder_targets(state, "install_dir"));
    targets.push(action_row(lang, "Game and add-ons", Message::InstallPkg));
    for key in ["game_dir", "update_dir", "user_dir", "music_dir"] {
        targets.extend(folder_targets(state, key));
    }
    // Save backups: the drop-down chooses, Restore asks before restoring.
    let backups = state.backups.clone();
    if !backups.is_empty() {
        let previous = cycle(
            &backups
                .iter()
                .map(|name| (name.clone(), name.clone()))
                .collect::<Vec<_>>(),
            &state.backup_choice,
            false,
        );
        let next = cycle(
            &backups
                .iter()
                .map(|name| (name.clone(), name.clone()))
                .collect::<Vec<_>>(),
            &state.backup_choice,
            true,
        );
        let mut target = Target::new(
            row(lang, "Save backups"),
            Message::Backup(BackupMessage::Restore),
        );
        target.left = previous.map(|name| Message::Backup(BackupMessage::Choose(name)));
        target.right = next.map(|name| Message::Backup(BackupMessage::Choose(name)));
        targets.push(target);
    }
    let language = state.store.text("language");
    let (pairs, shown) = game::game_languages(state, &language, lang);
    targets.push(select_pairs_target(
        lang,
        "Game language",
        "language",
        &pairs,
        &shown,
    ));
    // The cheats section, when it has patches.
    let cheats: Vec<&crate::core::patches::PatchMeta> = state
        .patches
        .selectable
        .iter()
        .filter(|meta| meta.name.starts_with(crate::core::patches::CHEAT_PREFIX))
        .collect();
    if !cheats.is_empty() {
        targets.push(Target::new(
            format!("section:{}", game::CHEATS),
            Message::ToggleSection(game::CHEATS),
        ));
        if state.open_sections.contains(&game::CHEATS) {
            for meta in cheats {
                let name = meta.name.clone();
                let label = t(
                    lang,
                    name.strip_prefix(crate::core::patches::CHEAT_PREFIX)
                        .unwrap_or(&name),
                );
                let checked = state.patches.chosen.contains(&name);
                let id = row_id(&label);
                let message = Message::PatchToggled(name, !checked);
                targets.push(Target::new(id, message));
            }
        }
    }
    targets
}

fn network_targets(state: &State) -> Vec<Target> {
    let lang = state.lang.as_str();
    let mut targets = connection_targets(state, lang, false);
    let mode = state.store.text("online_mode");
    if mode == "code" {
        targets.push(action_row(
            lang,
            "server-code-actions",
            Message::Server(ServerMessage::GenerateCode),
        ));
        targets.push(action_row(
            lang,
            "server-join",
            Message::Server(ServerMessage::Join),
        ));
    }
    if mode == "join" {
        targets.push(action_row(
            lang,
            "server-join-host",
            Message::Server(ServerMessage::JoinHost),
        ));
    }
    // The folding advanced-server block is drawn only while a server mode is chosen.
    if matches!(mode.as_str(), "local" | "host") {
        targets.push(Target::new(
            "section:server-advanced".to_string(),
            Message::ToggleSection("server-advanced"),
        ));
        if state.open_sections.contains(&"server-advanced") {
            targets.push(action_row(
                lang,
                "server-log-refresh",
                Message::Server(ServerMessage::RefreshLog),
            ));
        }
    }
    targets.push(checkbox(
        lang,
        "Record connection stats",
        "net_diagnostics",
        state.store.flag("net_diagnostics"),
    ));
    targets
}

fn trophies_targets(state: &State) -> Vec<Target> {
    let mut filter = Target::new(
        action("trophies-filter"),
        Message::Trophies(TrophiesMessage::Filter(next_filter(
            state.trophies.filter,
            true,
        ))),
    );
    filter.left = Some(Message::Trophies(TrophiesMessage::Filter(next_filter(
        state.trophies.filter,
        false,
    ))));
    filter.right = Some(Message::Trophies(TrophiesMessage::Filter(next_filter(
        state.trophies.filter,
        true,
    ))));
    vec![
        filter,
        Target::new(
            action("trophies-reset"),
            Message::Trophies(TrophiesMessage::Reset),
        ),
        Target::new(
            action("trophies-refresh"),
            Message::Trophies(TrophiesMessage::Refresh),
        ),
    ]
}

fn next_filter(filter: Filter, forward: bool) -> Filter {
    let all = Filter::ALL;
    let index = all.iter().position(|f| *f == filter).unwrap_or_default();
    let next = if forward {
        (index + 1) % all.len()
    } else {
        (index + all.len() - 1) % all.len()
    };
    all[next]
}

fn controls_targets(state: &State) -> Vec<Target> {
    let lang = state.lang.as_str();
    let mut targets = Vec::new();
    // Device radios.
    targets.push(Target::new(
        action("controls-device-keyboard"),
        Message::Controls(ControlsMessage::Device(
            crate::ui::pages::controls::Device::Keyboard,
        )),
    ));
    targets.push(Target::new(
        action("controls-device-gamepad"),
        Message::Controls(ControlsMessage::Device(
            crate::ui::pages::controls::Device::Gamepad,
        )),
    ));
    if state.controls.device == crate::ui::pages::controls::Device::Keyboard {
        if let Some(row) = controls_select_row(state, lang, "glyph_style") {
            targets.push(row);
        }
        targets.push(checkbox(
            lang,
            "Keep the mouse in the game window",
            "mouse_lock",
            state.store.flag("mouse_lock"),
        ));
        targets.push(Target::new(
            action("reset-keyboard"),
            Message::Controls(ControlsMessage::ResetTable(
                crate::core::controls::Kind::Key,
            )),
        ));
    } else {
        if let Some(row) = controls_select_row(state, lang, "pad_style") {
            targets.push(row);
        }
        targets.push(Target::new(
            action("setup-controller"),
            Message::Mapper(MapperMessage::Open),
        ));
        targets.push(slider_target(
            lang,
            "Vibration",
            "vibration",
            0.0,
            100.0,
            crate::ui::pages::controls::ini_number(state, "vibration"),
        ));
        if let Some(row) = controls_select_row(state, lang, "menu_confirm_swap") {
            targets.push(row);
        }
        if let Some(row) = controls_select_row(state, lang, "glyph_style") {
            targets.push(row);
        }
        // The gamepad mapping rows: A picks the next input.
        for row in crate::ui::pages::controls::pad_rows(state, lang) {
            let PadChoice { pairs, current } = row.choice;
            if pairs.is_empty() {
                continue;
            }
            let left = cycle(&pairs, &current, false).map(|value| {
                Message::Controls(ControlsMessage::PadPick(row.button.to_string(), value))
            });
            let right = cycle(&pairs, &current, true).map(|value| {
                Message::Controls(ControlsMessage::PadPick(row.button.to_string(), value))
            });
            let mut target = Target::new(
                format!("controls-pad:{}", row.button),
                right.clone().unwrap_or(Message::Noop),
            );
            target.left = left;
            target.right = right;
            targets.push(target);
        }
        targets.push(Target::new(
            action("reset-gamepad"),
            Message::Controls(ControlsMessage::ResetTable(
                crate::core::controls::Kind::Pad,
            )),
        ));
    }
    targets
}

fn controls_select_row(state: &State, lang: &str, key: &str) -> Option<Target> {
    match key {
        "pad_style" => {
            let automatic = t(lang, "Automatic");
            let mut options: Vec<(String, Message)> = vec![(
                automatic.clone(),
                Message::Controls(ControlsMessage::PadStyleAuto),
            )];
            for model in crate::core::pad_model::PadModel::ALL {
                options.push((
                    model.name().to_string(),
                    Message::Controls(ControlsMessage::PadModel(model)),
                ));
            }
            let current = if state.store.flag("pad_style_auto") {
                automatic
            } else {
                state.controls.pad_model.name().to_string()
            };
            let index = options
                .iter()
                .position(|(label, _)| *label == current)
                .unwrap_or_default();
            let left = options[(index + options.len() - 1) % options.len()]
                .1
                .clone();
            let right = options[(index + 1) % options.len()].1.clone();
            let mut target = Target::new(row(lang, "Controller type"), right.clone());
            target.left = Some(left);
            target.right = Some(right);
            Some(target)
        }
        "menu_confirm_swap" | "glyph_style" => {
            let label = if key == "menu_confirm_swap" {
                "Menu confirmation"
            } else {
                "In-game button icons"
            };
            let choices = if key == "menu_confirm_swap" {
                MENU_CONFIRM_STYLES
            } else {
                GAME_GLYPH_STYLES
            };
            let current = if key == "glyph_style" {
                let style = state.store.text("glyph_style");
                if GAME_GLYPH_STYLES.iter().any(|choice| choice.value == style) {
                    style
                } else {
                    "auto".to_string()
                }
            } else {
                state.store.text(key)
            };
            Some(select_pairs_target(
                lang,
                label,
                key,
                &choice_pairs(choices, lang),
                &current,
            ))
        }
        _ => None,
    }
}

fn push_check(targets: &mut Vec<Target>, check: &CheckRow) {
    if check.enabled {
        targets.push(Target::new(
            row_id(&check.label),
            Message::Set(check.key.to_string(), Value::Bool(!check.checked)),
        ));
    }
}

fn advanced_targets(state: &State) -> Vec<Target> {
    let lang = state.lang.as_str();
    let rows = advanced::rows(state, lang);
    let mut targets = Vec::new();
    if let Some(row) = performance_row(&rows, "ui_scale") {
        targets.push(select_row_target(lang, "Launcher size", row));
    }
    for check in advanced::launcher_checks(state, lang) {
        push_check(&mut targets, &check);
    }
    targets.push(Target::new(
        action("Desktop shortcut"),
        Message::DesktopShortcut,
    ));
    targets.push(Target::new(action("Add to Steam"), Message::AddToSteam));
    if !cfg!(windows) {
        let linux = advanced::linux_checks(state, lang);
        if let Some(first) = linux.first() {
            push_check(&mut targets, first);
        }
        if let Some(row) = performance_row(&rows, "video_backend") {
            targets.push(select_row_target(
                lang,
                &format!("{}  {RESTART_MARK}", t(lang, "Window system")),
                row,
            ));
        }
        for check in linux.iter().skip(1) {
            push_check(&mut targets, check);
        }
    }
    targets.push(Target::new(
        row(lang, "Shader cache"),
        Message::ClearShaderCache,
    ));
    targets.push(checkbox(
        lang,
        advanced::WARMUP_LABEL,
        "background_warmup",
        state.store.flag("background_warmup"),
    ));
    targets.push(action_row(lang, "Logs for a report", Message::CollectLogs));
    targets.push(action_row(
        lang,
        "Last start log",
        Message::ShowPage(Page::Log),
    ));
    targets.push(Target::new(
        action("Port folder"),
        Message::OpenFolder(state.paths.data_dir.clone()),
    ));
    targets.push(Target::new(action("exmbo.ini"), Message::OpenIni));
    targets.push(Target::new(
        action("Screenshots"),
        Message::OpenFolder(
            state
                .paths
                .user_dir(&state.store.text("user_dir"))
                .join("screenshots"),
        ),
    ));
    targets
}

fn log_targets(state: &State) -> Vec<Target> {
    let has_text = !state.log.is_empty();
    let mut targets = Vec::new();
    if has_text {
        targets.push(Target::new(
            action("log-copy"),
            Message::Log(crate::ui::pages::log::LogMessage::Copy),
        ));
        targets.push(Target::new(
            action("log-clear"),
            Message::Log(crate::ui::pages::log::LogMessage::Clear),
        ));
    }
    targets.push(Target::new(
        action("log-open"),
        Message::Log(crate::ui::pages::log::LogMessage::OpenLastRun),
    ));
    targets
}

fn mapper_targets(state: &State) -> Vec<Target> {
    let lang = state.lang.as_str();
    let Some(mapper) = &state.mapper else {
        return Vec::new();
    };
    let mut device = Target::plain(action("mapper-device"));
    if !mapper.devices.is_empty() {
        let count = mapper.devices.len();
        let current = mapper.choice.unwrap_or(0).min(count - 1);
        device.activate = Some(Message::Mapper(MapperMessage::Choose(
            (current + 1) % count,
        )));
        device.left = Some(Message::Mapper(MapperMessage::Choose(
            (current + count - 1) % count,
        )));
        device.right = device.activate.clone();
    }
    let mut targets = vec![
        device,
        Target::new(
            action("mapper-refresh"),
            Message::Mapper(MapperMessage::Refresh),
        ),
    ];
    if mapper.capture.is_some() {
        targets.push(Target::new(
            action("mapper-cancel"),
            Message::Mapper(MapperMessage::CancelCapture),
        ));
    }
    for row in crate::ui::pages::mapper::rows(mapper, lang) {
        if row.configure_enabled {
            targets.push(Target::new(
                format!("mapper:{}", row.key),
                Message::Mapper(MapperMessage::Configure(row.key.to_string())),
            ));
        }
    }
    targets.push(Target::new(
        action("mapper-close"),
        Message::Mapper(MapperMessage::Close),
    ));
    targets
}

fn setup_targets(state: &State) -> Vec<Target> {
    let lang = state.lang.as_str();
    let step = state
        .setup
        .as_ref()
        .map_or(Step::Folders, |setup| setup.step);
    let mut targets = Vec::new();
    match step {
        Step::Folders => {
            targets.extend(folder_targets(state, "game_dir"));
            targets.extend(folder_targets(state, "update_dir"));
            targets.extend(folder_targets(state, "install_dir"));
            targets.push(action_row(
                lang,
                "Have PKG files instead? Install them here.",
                Message::InstallPkg,
            ));
        }
        Step::Gpu => {
            if let Some(row) = performance_row(&performance::rows(state, lang), "gpu_id") {
                targets.push(select_row_target(lang, "Graphics card", row));
            }
        }
        Step::Video => {
            targets.push(select_pairs_target(
                lang,
                "Display mode",
                "display_mode",
                &choice_pairs(DISPLAY_MODES, lang),
                &state.store.text("display_mode"),
            ));
            targets.push(aspect_target(lang, state));
            if let Some(row) = performance_row(&performance::rows(state, lang), "render_resolution")
            {
                // The setup writes the label as "Render resolution · restart".
                let label = format!(
                    "{}  ·  {}",
                    t(lang, "Render resolution"),
                    t(lang, "restart")
                );
                targets.push(select_row_target(lang, &label, row));
            }
            if let Some(row) = performance_row(&performance::rows(state, lang), "fps_limit") {
                targets.push(select_row_target(lang, "Frame rate limit", row));
            }
        }
    }
    targets.push(Target::new(
        action("setup-skip"),
        Message::Setup(SetupMessage::Skip),
    ));
    if step.previous().is_some() {
        targets.push(Target::new(
            action("setup-back"),
            Message::Setup(SetupMessage::Back),
        ));
    }
    if step.next().is_some() {
        if crate::ui::setup::can_advance(state) {
            targets.push(Target::new(
                action("setup-next"),
                Message::Setup(SetupMessage::Next),
            ));
        }
    } else {
        targets.push(Target::new(
            action("setup-finish"),
            Message::Setup(SetupMessage::Finish),
        ));
    }
    targets
}

fn modal_targets(state: &State) -> Vec<Target> {
    let Some(modal) = &state.modal else {
        return Vec::new();
    };
    match &modal.kind {
        ModalKind::Info | ModalKind::Error => vec![Target::new(
            action("modal-ok"),
            Message::Modal(ModalMessage::Dismiss),
        )],
        ModalKind::YesNo { yes, no } => vec![
            Target::new(action("modal-yes"), yes.clone()),
            Target::new(action("modal-no"), no.clone()),
        ],
        ModalKind::Prompt { .. } => vec![
            Target::new(
                action("modal-custom-port"),
                Message::Modal(ModalMessage::PromptTogglePort),
            ),
            Target::new(
                action("modal-ok"),
                Message::Modal(ModalMessage::PromptSubmit),
            ),
            Target::new(
                action("modal-cancel"),
                Message::Modal(ModalMessage::PromptCancel),
            ),
        ],
        ModalKind::Choose { choices, cancel } => {
            let mut targets: Vec<Target> = choices
                .iter()
                .enumerate()
                .map(|(index, (_label, message))| {
                    Target::new(format!("modal-choice:{index}"), message.clone())
                })
                .collect();
            targets.push(Target::new(action("modal-cancel"), cancel.clone()));
            targets
        }
    }
}

fn lang_targets(state: &State) -> Vec<Target> {
    use crate::core::i18n::{region_of, Region, LANGS};
    let _ = state;
    let mut targets = Vec::new();
    for region in [Region::Americas, Region::Europe, Region::Asia] {
        for code in LANGS.into_iter().filter(|code| region_of(code) == region) {
            targets.push(Target::new(
                format!("lang:{code}"),
                Message::Lang(LangMessage::Pick(code.to_string())),
            ));
        }
    }
    targets
}

fn version_targets(state: &State) -> Vec<Target> {
    state
        .updater
        .releases()
        .iter()
        .map(|release| {
            Target::new(
                format!("version:{}", release.id.short()),
                Message::VersionMenu(VersionMessage::Pick(release.clone())),
            )
        })
        .collect()
}

/// The focus stops of whatever is on screen now, in reading order.
pub fn targets(state: &State) -> Vec<Target> {
    if state.modal.is_some() {
        return modal_targets(state);
    }
    if state.setup.is_some() {
        return setup_targets(state);
    }
    if state.lang_menu.open {
        return lang_targets(state);
    }
    if state.version_menu.open {
        return version_targets(state);
    }
    if state.mapper.is_some() {
        let mut targets = mapper_targets(state);
        add_save(state, &mut targets);
        return targets;
    }
    let mut targets = match state.page {
        Page::Home => home_targets(state),
        Page::Graphics => graphics_targets(state),
        Page::Game => game_targets(state),
        Page::Network => network_targets(state),
        Page::Trophies => trophies_targets(state),
        Page::Controls => controls_targets(state),
        Page::Advanced => advanced_targets(state),
        Page::Log => log_targets(state),
        Page::Mapper => mapper_targets(state),
    };
    add_save(state, &mut targets);
    targets
}

/// The two fixed community links in the bar. They are pad/keyboard targets on Home only: Home's
/// card is not scrolled, so the bar sits below its rows. On a scrolled page the fixed bar is not
/// in the content's reading order (its y would sort between content rows), so it would break the
/// page traversal; the existing bar tabs/version are likewise not ring targets. Mouse/touch use
/// the bar everywhere; a keyboard/pad player reaches the links from Home.
fn add_links(targets: &mut Vec<Target>) {
    targets.push(Target::new(
        action_id("discord"),
        Message::OpenLink(crate::ui::app::DISCORD_URL),
    ));
    targets.push(Target::new(
        action_id("releases"),
        Message::OpenLink(crate::ui::app::RELEASES_URL),
    ));
}

/// The drawer's Save button comes first when there is something to save.
fn add_save(state: &State, targets: &mut Vec<Target>) {
    if state.page != Page::Home && crate::ui::persist::dirty(state) {
        targets.insert(0, Target::new(action("save"), Message::Save));
    }
}

// --- Applying actions ---------------------------------------------------------------------

fn current_index(targets: &[Target], focus: &Option<String>) -> Option<usize> {
    focus
        .as_ref()
        .and_then(|id| targets.iter().position(|target| &target.id == id))
}

/// Moves the ring by `delta`, wrapping at both ends. With no focus it starts at the first (or
/// last, going backwards) target.
fn move_focus(state: &mut State, delta: isize) {
    let targets = targets(state);
    if targets.is_empty() {
        state.nav.focus = None;
        return;
    }
    let index = current_index(&targets, &state.nav.focus);
    let next = match index {
        Some(index) => (index as isize + delta).rem_euclid(targets.len() as isize) as usize,
        None if delta < 0 => targets.len() - 1,
        None => 0,
    };
    state.nav.focus = Some(targets[next].id.clone());
}

fn activate(state: &mut State) -> Task<Message> {
    let targets = targets(state);
    let target = match current_index(&targets, &state.nav.focus) {
        Some(index) => targets[index].clone(),
        // With no ring yet, A still dismisses an OK-only notice and submits a text prompt (the
        // field has the focus, so A is the natural confirm). A question or a list of choices
        // waits for the ring: A must not install or launch by accident.
        None if state.modal.is_some() => {
            let safe = matches!(
                state.modal.as_ref().map(|modal| &modal.kind),
                Some(ModalKind::Info | ModalKind::Error | ModalKind::Prompt { .. })
            );
            if !safe {
                return Task::none();
            }
            match targets
                .iter()
                .find(|target| target.id == action("modal-ok"))
            {
                Some(target) => target.clone(),
                None => return Task::none(),
            }
        }
        None if state.page == Page::Home
            && state.setup.is_none()
            && !state.game.is_live()
            && !state.game.is_copying() =>
        {
            return Task::done(Message::Play);
        }
        None => return Task::none(),
    };
    match target.activate {
        Some(message) => Task::done(message),
        None => Task::none(),
    }
}

fn adjust(state: &mut State, right: bool) -> Task<Message> {
    let targets = targets(state);
    let Some(index) = current_index(&targets, &state.nav.focus) else {
        // Left/right with no ring moves the ring, so the D-pad always does something visible.
        move_focus(state, if right { 1 } else { -1 });
        return Task::none();
    };
    let target = &targets[index];
    let message = if right {
        target.right.clone()
    } else {
        target.left.clone()
    };
    match message {
        Some(message) => Task::done(message),
        None => {
            move_focus(state, if right { 1 } else { -1 });
            Task::none()
        }
    }
}

fn back(state: &mut State) -> Task<Message> {
    if let Some(open) = &state.modal {
        // B answers a question with its own No / Cancel; an OK-only notice just closes.
        return match &open.kind {
            ModalKind::YesNo { no, .. } => Task::done(no.clone()),
            ModalKind::Choose { cancel, .. } => Task::done(cancel.clone()),
            ModalKind::Prompt { .. } => Task::done(Message::Modal(ModalMessage::PromptCancel)),
            ModalKind::Info | ModalKind::Error => {
                state.modal = None;
                Task::none()
            }
        };
    }
    if state.lang_menu.open {
        state.lang_menu.open = false;
        state.lang_menu.hover_since = None;
        state.lang_menu.leave_since = None;
        state.nav.focus = None;
        return Task::none();
    }
    if state.version_menu.open {
        state.version_menu.open = false;
        state.version_menu.hover_since = None;
        state.version_menu.leave_since = None;
        state.nav.focus = None;
        return Task::none();
    }
    if state.mapper.is_some() {
        return crate::ui::pages::mapper::update(state, MapperMessage::Close);
    }
    if state.setup.is_some() {
        // The setup has no drawer to close; B clears the ring.
        state.nav.focus = None;
        return Task::none();
    }
    if state.page != Page::Home {
        state.nav.focus = None;
        return crate::ui::app::show_page(state, Page::Home);
    }
    state.nav.focus = None;
    Task::none()
}

/// Applies one ring action.
pub fn apply(state: &mut State, action: NavAction) -> Task<Message> {
    // A key box or a mapper capture owns the next press. B cancels it; nothing else moves.
    if state.controls.capturing.is_some() || state.controls.pad_capturing.is_some() {
        if action == NavAction::Back {
            state.controls.capturing = None;
            state.controls.capture_started = None;
            crate::ui::pages::control_center::stop_capture(state);
        }
        return Task::none();
    }
    if state
        .mapper
        .as_ref()
        .is_some_and(|mapper| mapper.capture.is_some())
    {
        if action == NavAction::Back {
            // Synchronous: the test and the window both expect the capture to be gone before
            // the next frame.
            return crate::ui::pages::mapper::update(state, MapperMessage::CancelCapture);
        }
        return Task::none();
    }
    // A dialog, a menu, the setup and the mapper own the screen: the shoulders and Start must
    // not change what is behind them.
    let owns_screen = state.modal.is_some()
        || state.lang_menu.open
        || state.version_menu.open
        || state.setup.is_some()
        || state.mapper.is_some();
    if owns_screen
        && matches!(
            action,
            NavAction::PageNext | NavAction::PagePrevious | NavAction::Play
        )
    {
        return Task::none();
    }
    match action {
        NavAction::FocusNext => {
            move_focus(state, 1);
            Task::none()
        }
        NavAction::FocusPrevious => {
            move_focus(state, -1);
            Task::none()
        }
        NavAction::AdjustLeft => adjust(state, false),
        NavAction::AdjustRight => adjust(state, true),
        // A pad A always works; the keyboard only sends Activate once the ring is visible.
        NavAction::Activate => activate(state),
        NavAction::Back => back(state),
        // Page changes act now, as the keyboard's arrows always did; the returned task only
        // carries the page's own refresh (the Trophies list, the Controls probe).
        NavAction::PageNext => crate::ui::app::show_page(state, state.page.next()),
        NavAction::PagePrevious => crate::ui::app::show_page(state, state.page.previous()),
        NavAction::Play => {
            if state.page == Page::Home
                && state.drawer == crate::ui::drawer::DrawerState::Closed
                && state.setup.is_none()
                && state.modal.is_none()
                && !state.game.is_live()
                && !state.game.is_copying()
            {
                Task::done(Message::Play)
            } else {
                Task::none()
            }
        }
    }
}

/// The ring actions the keyboard shares with the pad. `None` leaves the key to the widget (a
/// text input keeps its arrows and typing) or to the app's older key handling.
pub fn key_action(
    state: &State,
    key: &iced::keyboard::Key,
    modifiers: iced::keyboard::Modifiers,
) -> Option<NavAction> {
    use iced::keyboard::key::Named;
    use iced::keyboard::Key;
    if state.nav.text_focused {
        // Esc still backs out of a menu or page; nothing else is taken from the field.
        if key == &Key::Named(Named::Escape) {
            return Some(NavAction::Back);
        }
        return None;
    }
    match key {
        Key::Named(Named::ArrowUp) => Some(NavAction::FocusPrevious),
        Key::Named(Named::ArrowDown) => Some(NavAction::FocusNext),
        Key::Named(Named::ArrowLeft) => {
            if state.nav.focus.is_some() {
                Some(NavAction::AdjustLeft)
            } else {
                Some(NavAction::PagePrevious)
            }
        }
        Key::Named(Named::ArrowRight) => {
            if state.nav.focus.is_some() {
                Some(NavAction::AdjustRight)
            } else {
                Some(NavAction::PageNext)
            }
        }
        Key::Named(Named::Enter) if state.nav.focus.is_some() => Some(NavAction::Activate),
        Key::Named(Named::Escape) => Some(NavAction::Back),
        Key::Named(Named::Tab) if modifiers.shift() => Some(NavAction::FocusPrevious),
        Key::Named(Named::Tab) => Some(NavAction::FocusNext),
        _ => None,
    }
}

/// Whether the keyboard under a dialog may use the ring. Enter stays inert until an arrow key
/// has made the ring visible, as it always has under a dialog.
pub fn modal_key(
    state: &State,
    key: &iced::keyboard::Key,
    modifiers: iced::keyboard::Modifiers,
) -> Option<NavAction> {
    use iced::keyboard::key::Named;
    use iced::keyboard::Key;
    if state.nav.text_focused {
        return (key == &Key::Named(Named::Escape)).then_some(NavAction::Back);
    }
    match key {
        Key::Named(Named::ArrowUp) => Some(NavAction::FocusPrevious),
        Key::Named(Named::ArrowDown) => Some(NavAction::FocusNext),
        Key::Named(Named::ArrowLeft | Named::ArrowRight) if state.nav.focus.is_some() => {
            Some(NavAction::FocusNext)
        }
        Key::Named(Named::Enter) if state.nav.focus.is_some() => Some(NavAction::Activate),
        Key::Named(Named::Escape) => Some(NavAction::Back),
        Key::Named(Named::Tab) if modifiers.shift() => Some(NavAction::FocusPrevious),
        Key::Named(Named::Tab) => Some(NavAction::FocusNext),
        _ => None,
    }
}

// --- The gamepad subscription -------------------------------------------------------------

/// The pad stream, only while the launcher window is focused and no game runs. Dropping the
/// subscription (the game starting, the window hidden) closes the channel; the reader thread
/// notices on its next poll and releases the pad.
pub fn subscription(state: &State) -> iced::Subscription<Message> {
    if !state.focused || !state.visible || state.game.is_live() {
        return iced::Subscription::none();
    }
    iced::Subscription::run(pad_stream)
}

/// Maps a gilrs event to a ring action.
fn gilrs_action(event: &gilrs::EventType) -> Option<NavAction> {
    use gilrs::{Axis, Button, EventType};
    match event {
        EventType::ButtonPressed(button, _) => {
            let pad = match button {
                Button::South => PadButton::A,
                Button::East => PadButton::B,
                Button::LeftTrigger => PadButton::LeftBumper,
                Button::RightTrigger => PadButton::RightBumper,
                Button::Start => PadButton::Start,
                Button::DPadUp => PadButton::DPadUp,
                Button::DPadDown => PadButton::DPadDown,
                Button::DPadLeft => PadButton::DPadLeft,
                Button::DPadRight => PadButton::DPadRight,
                _ => return None,
            };
            button_action(pad)
        }
        // The left stick, with a dead zone and one message per push (the `stick` state keeps a
        // held stick from repeating every 4 ms; a new push after the dead zone sends again).
        // gilrs reports up as positive on every platform.
        EventType::AxisChanged(Axis::LeftStickY, value, _) => {
            stick_axis(*value, PadButton::LeftStickDown, PadButton::LeftStickUp)
        }
        EventType::AxisChanged(Axis::LeftStickX, value, _) => {
            stick_axis(*value, PadButton::LeftStickLeft, PadButton::LeftStickRight)
        }
        _ => None,
    }
}

/// `value` beyond the dead zone maps to one direction; inside it, nothing.
fn stick_axis(value: f32, negative: PadButton, positive: PadButton) -> Option<NavAction> {
    const DEAD_ZONE: f32 = 0.55;
    if value <= -DEAD_ZONE {
        button_action(negative)
    } else if value >= DEAD_ZONE {
        button_action(positive)
    } else {
        None
    }
}

/// Sends the ring actions of the pad events `next` returns, until the subscription is dropped.
/// `next` waits up to the given time for one event. Every event it returns is handled here: a
/// button press is returned exactly once, so a wait whose result is ignored loses the press.
fn pump_pad(
    sender: &iced::futures::channel::mpsc::UnboundedSender<Message>,
    mut next: impl FnMut(std::time::Duration) -> Option<gilrs::EventType>,
) {
    use gilrs::{Axis, EventType};
    // Beyond the dead zone: -1, 0 or 1. A held stick must not repeat; only a crossing sends.
    let side = |value: f32| i8::from(value >= 0.55) - i8::from(value <= -0.55);
    let (mut x, mut y) = (0i8, 0i8);
    while !sender.is_closed() {
        let Some(event) = next(std::time::Duration::from_millis(50)) else {
            continue;
        };
        let send = match event {
            EventType::AxisChanged(Axis::LeftStickX, value, _) => {
                std::mem::replace(&mut x, side(value)) != side(value)
            }
            EventType::AxisChanged(Axis::LeftStickY, value, _) => {
                std::mem::replace(&mut y, side(value)) != side(value)
            }
            _ => true,
        };
        if !send {
            continue;
        }
        if let Some(action) = gilrs_action(&event) {
            if sender.unbounded_send(Message::Nav(action)).is_err() {
                return;
            }
        }
    }
}

/// The gilrs reader. A std thread owns `Gilrs` (and the device handles) and sends actions through
/// a futures channel; the stream ends when iced drops the subscription.
fn pad_stream() -> impl iced::futures::Stream<Item = Message> + Send {
    use iced::futures::channel::mpsc;
    use iced::futures::StreamExt;
    let (sender, receiver) = mpsc::unbounded::<Message>();
    std::thread::Builder::new()
        .name("launcher-gamepad".to_string())
        .spawn(move || {
            let mut gilrs = match gilrs::Gilrs::new() {
                Ok(gilrs) => {
                    GILRS_AVAILABLE.store(true, Ordering::Relaxed);
                    gilrs
                }
                Err(_) => return,
            };
            pump_pad(&sender, |wait| {
                gilrs
                    .next_event_blocking(Some(wait))
                    .map(|event| event.event)
            });
        })
        .ok();
    receiver.map(|message| message)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn the_pad_buttons_map_to_their_actions() {
        assert_eq!(button_action(PadButton::A), Some(NavAction::Activate));
        assert_eq!(button_action(PadButton::B), Some(NavAction::Back));
        assert_eq!(
            button_action(PadButton::LeftBumper),
            Some(NavAction::PagePrevious)
        );
        assert_eq!(
            button_action(PadButton::RightBumper),
            Some(NavAction::PageNext)
        );
        assert_eq!(button_action(PadButton::Start), Some(NavAction::Play));
        assert_eq!(
            button_action(PadButton::DPadUp),
            Some(NavAction::FocusPrevious)
        );
        assert_eq!(
            button_action(PadButton::DPadDown),
            Some(NavAction::FocusNext)
        );
        assert_eq!(
            button_action(PadButton::LeftStickLeft),
            Some(NavAction::AdjustLeft)
        );
        assert_eq!(
            button_action(PadButton::LeftStickRight),
            Some(NavAction::AdjustRight)
        );
    }

    #[test]
    fn the_stick_dead_zone_ignores_small_drift_and_holds_one_direction() {
        assert_eq!(
            stick_axis(0.2, PadButton::LeftStickDown, PadButton::LeftStickUp),
            None
        );
        assert_eq!(
            stick_axis(-0.9, PadButton::LeftStickDown, PadButton::LeftStickUp),
            Some(NavAction::FocusNext)
        );
        assert_eq!(
            stick_axis(0.9, PadButton::LeftStickDown, PadButton::LeftStickUp),
            Some(NavAction::FocusPrevious)
        );
    }

    /// Each event is handed out once, by the wait. The reader used to throw those away, so almost
    /// every button press was lost while an occasional stick movement got through.
    #[test]
    fn every_press_that_arrives_while_waiting_moves_the_ring() {
        use gilrs::{Axis, Button, EventType};
        // Any code will do: only the names matter.
        let code = Button::South.to_nec().unwrap();
        let button = |button| EventType::ButtonPressed(button, code);
        let stick = |value| EventType::AxisChanged(Axis::LeftStickY, value, code);
        let mut events = vec![
            Some(button(Button::DPadDown)),
            None,
            Some(button(Button::South)),
            Some(stick(-0.9)),
            Some(stick(-1.0)),
            Some(stick(0.0)),
            Some(stick(0.9)),
            Some(button(Button::East)),
        ]
        .into_iter();
        let (sender, mut receiver) = iced::futures::channel::mpsc::unbounded::<Message>();
        let closer = sender.clone();
        pump_pad(&sender, |_| {
            events.next().unwrap_or_else(|| {
                closer.close_channel();
                None
            })
        });
        let mut actions = Vec::new();
        while let Ok(message) = receiver.try_recv() {
            match message {
                Message::Nav(action) => actions.push(action),
                _ => panic!("only ring actions"),
            }
        }
        assert_eq!(
            actions,
            [
                NavAction::FocusNext,
                NavAction::Activate,
                NavAction::FocusNext,
                NavAction::FocusPrevious,
                NavAction::Back,
            ]
        );
    }

    #[test]
    fn focus_wraps_over_the_graphics_targets() {
        let dir = tempfile::tempdir().unwrap();
        let mut state = State::new(crate::core::paths::Paths::from_env(dir.path(), &|_| None));
        state.page = Page::Graphics;
        let targets = targets(&state);
        assert!(targets.len() > 3);
        move_focus(&mut state, 1);
        assert_eq!(state.nav.focus, Some(targets[0].id.clone()));
        move_focus(&mut state, -1);
        assert_eq!(state.nav.focus, Some(targets.last().unwrap().id.clone()));
        move_focus(&mut state, 1);
        assert_eq!(state.nav.focus, Some(targets[0].id.clone()));
    }

    #[test]
    fn left_and_right_change_a_drop_down_without_moving_the_ring() {
        let dir = tempfile::tempdir().unwrap();
        let mut state = State::new(crate::core::paths::Paths::from_env(dir.path(), &|_| None));
        state.page = Page::Graphics;
        let targets = targets(&state);
        let display = targets
            .iter()
            .find(|target| target.id == row_id(&tr("en", "Display mode")))
            .unwrap();
        assert!(display.left.is_some() && display.right.is_some());
        let before = state.store.text("display_mode");
        state.nav.focus = Some(display.id.clone());
        let message = display.right.clone().unwrap();
        let _ = crate::ui::app::update(&mut state, message);
        assert_eq!(state.nav.focus, Some(display.id.clone()));
        assert_ne!(state.store.text("display_mode"), before);
    }

    #[test]
    fn the_back_action_closes_a_drawer_before_clearing_the_ring() {
        let dir = tempfile::tempdir().unwrap();
        let mut state = State::new(crate::core::paths::Paths::from_env(dir.path(), &|_| None));
        state.splash.done = true;
        state.page = Page::Advanced;
        state.nav.focus = Some("row:something".to_string());
        let _ = crate::ui::app::update(&mut state, Message::Nav(NavAction::Back));
        assert_eq!(state.page, Page::Home);
        assert_eq!(state.nav.focus, None);
    }
}
