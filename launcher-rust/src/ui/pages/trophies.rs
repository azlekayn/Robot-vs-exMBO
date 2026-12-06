//! The Trophies page: the game's trophies, which ones this port recorded, and a reset.
//!
//! The package is read and its icons decoded on a thread (`load`); `view` only draws what the
//! `Loaded` message stored.

use std::collections::{BTreeMap, BTreeSet};
use std::path::PathBuf;

use iced::widget::image::Handle;
use iced::widget::{button, column, container, image, pick_list, row, space, text};
use iced::{Center, Color, Element, Fill, Task};

use crate::core::i18n::{tr, tr_fmt};
use crate::core::installation::Installation;
use crate::core::paths::Paths;
use crate::core::settings::Settings;
use crate::core::store::Store;
use crate::core::trophies::{
    list_for, listed_tier, read_trp_icons, read_unlocked_trophies, reset_trophies, set_list,
    tier_color, tier_label, trophy_group, trophy_info, trophy_key_state, trophy_tier, Tier,
    TrophyKeyState, UNLOCKS_FILE,
};
use crate::ui::app::{Message, State};
use crate::ui::follow::{self, View};
use crate::ui::play::{refuse_while_live, LiveAction};
use crate::ui::tasks::blocking;
use crate::ui::theme::{self, palette};
use crate::ui::widgets::{Modal, SELECT_TEXT};

/// Side of a trophy icon, in logical pixels.
const ICON_SIZE: f32 = 56.0;

/// Which trophies the list shows.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub enum Filter {
    #[default]
    All,
    Unlocked,
    Locked,
}

impl Filter {
    pub const ALL: [Filter; 3] = [Filter::All, Filter::Unlocked, Filter::Locked];

    pub fn english(self) -> &'static str {
        match self {
            Filter::All => "All trophies",
            Filter::Unlocked => "Unlocked",
            Filter::Locked => "Locked",
        }
    }
}

/// Trophy icons, tiers, unlocked set and filter.
#[derive(Debug, Clone, Default)]
pub struct TrophiesView {
    /// The icon of each trophy.
    pub icons: BTreeMap<u32, Handle>,
    /// The same icon in grey at half brightness, for a trophy not yet unlocked.
    pub locked_icons: BTreeMap<u32, Handle>,
    pub tiers: BTreeMap<u32, Option<Tier>>,
    pub unlocked: BTreeSet<u32>,
    pub filter: Filter,
    /// Whether a load is under way.
    pub loading: bool,
    /// The settings the read was made for (`follow::inputs`).
    pub inputs: Vec<String>,
}

/// Trophies page events.
#[derive(Debug, Clone)]
pub enum TrophiesMessage {
    Refresh,
    Filter(Filter),
    Reset,
    ResetConfirmed,
    /// A load finished.
    Loaded(Box<TrophiesView>),
    /// The reset finished: how many trophies were locked, or why it failed.
    ResetDone(Result<usize, String>),
}

/// The icon as decoded pixels (the encoded PNG left to the renderer did not show in every
/// renderer); `None` when the PNG cannot be decoded.
fn unlocked_icon(png: &[u8]) -> Option<Handle> {
    let rgba = ::image::load_from_memory(png).ok()?.to_rgba8();
    let (width, height) = rgba.dimensions();
    Some(Handle::from_rgba(width, height, rgba.into_raw()))
}

/// The icon in grey at half brightness; `None` when the PNG cannot be decoded.
fn locked_icon(png: &[u8]) -> Option<Handle> {
    let mut rgba = ::image::load_from_memory(png).ok()?.to_rgba8();
    for pixel in rgba.pixels_mut() {
        let [r, g, b, a] = pixel.0;
        let luma = 0.299 * f32::from(r) + 0.587 * f32::from(g) + 0.114 * f32::from(b);
        let grey = (luma * 0.5).round().clamp(0.0, 255.0) as u8;
        pixel.0 = [grey, grey, grey, a];
    }
    let (width, height) = rgba.dimensions();
    Some(Handle::from_rgba(width, height, rgba.into_raw()))
}

/// Reads the package of the game in `installation`, the tiers and the unlocked flags, for the
/// settings in `store`.
pub fn load(paths: &Paths, store: &Store, installation: &Installation, lang: &str) -> TrophiesView {
    TrophiesView {
        inputs: follow::inputs(View::Trophies, store),
        ..read(paths, store.app(), installation, lang)
    }
}

/// `load` without the inputs; runs on a thread.
fn read(
    paths: &Paths,
    settings: &Settings,
    installation: &Installation,
    lang: &str,
) -> TrophiesView {
    let mut view = TrophiesView::default();
    let packages = installation.trophy_packages();
    if let Some(title) = installation.title_id() {
        // First run: extract from the user's own TROPHY.TRP (decrypting its ESFM texts with the
        // key from Advanced, shadPS4 or EXMBO_TROPHY_KEY) and cache the result in the data dir.
        set_list(list_for(
            paths,
            &packages,
            title,
            lang,
            &settings.get_str("trophy_key"),
        ));
    }
    let pngs = packages
        .iter()
        .map(|path| read_trp_icons(path))
        .find(|icons| !icons.is_empty())
        .unwrap_or_default();
    for (id, png) in pngs {
        // The built-in list knows the tier; the icon's colour is the guess for a trophy it lacks.
        view.tiers
            .insert(id, listed_tier(id).or_else(|| trophy_tier(&png)));
        if let Some(locked) = locked_icon(&png) {
            view.locked_icons.insert(id, locked);
        }
        view.icons.insert(
            id,
            unlocked_icon(&png).unwrap_or_else(|| Handle::from_bytes(png)),
        );
    }
    let user = paths.user_dir(&settings.get_str("user_dir"));
    view.unlocked = read_unlocked_trophies(&user.join(UNLOCKS_FILE));
    view
}

/// Marks the list as loading and reads it in the background.
pub(crate) fn refresh(state: &mut State) -> Task<Message> {
    state.trophies.loading = true;
    let paths = state.paths.clone();
    let settings = state.store.app().clone();
    let installation = state.installation.clone();
    let lang = state.lang.clone();
    let inputs = follow::inputs(View::Trophies, &state.store);
    blocking(move || TrophiesView {
        inputs,
        ..read(&paths, &settings, &installation, &lang)
    })
    .map(|view| Message::Trophies(TrophiesMessage::Loaded(Box::new(view))))
}

fn unlocks_file(state: &State) -> PathBuf {
    state
        .paths
        .user_dir(&state.store.text("user_dir"))
        .join(UNLOCKS_FILE)
}

/// Applies a Trophies page event.
pub fn update(state: &mut State, message: TrophiesMessage) -> Task<Message> {
    let lang = state.lang.clone();
    match message {
        TrophiesMessage::Refresh => return refresh(state),
        TrophiesMessage::Filter(filter) => state.trophies.filter = filter,
        // A read for folders typed over since is dropped: each keystroke starts one, and they
        // finish in any order (the read of the current folders is on its way or already in).
        TrophiesMessage::Loaded(view)
            if view.inputs != follow::inputs(View::Trophies, &state.store) => {}
        TrophiesMessage::Loaded(view) => {
            let filter = state.trophies.filter;
            state.trophies = *view;
            state.trophies.filter = filter;
        }
        TrophiesMessage::Reset => {
            if refuse_while_live(state, LiveAction::ResetTrophies) {
                return Task::none();
            }
            if state.trophies.unlocked.is_empty() {
                state.modal = Some(Modal::info(tr(&lang, "No trophy is unlocked.")));
            } else {
                let count = state.trophies.unlocked.len().to_string();
                let body = tr_fmt(
                    &lang,
                    "Lock all {} unlocked trophies again? A copy is kept as trophies.txt.bak.",
                    &[&count],
                );
                let yes = Message::Trophies(TrophiesMessage::ResetConfirmed);
                state.modal = Some(Modal::confirm(body, yes));
            }
        }
        TrophiesMessage::ResetConfirmed => {
            state.modal = None;
            let path = unlocks_file(state);
            return blocking(move || reset_trophies(&path).map_err(|error| error.to_string()))
                .map(|result| Message::Trophies(TrophiesMessage::ResetDone(result)));
        }
        TrophiesMessage::ResetDone(result) => {
            if let Err(error) = result {
                let body = tr_fmt(&lang, "Could not reset the trophies: {}", &[&error]);
                state.modal = Some(Modal::error(body));
            }
            return refresh(state);
        }
    }
    Task::none()
}

/// `#rrggbb` as a colour; the muted grey when the text is odd.
fn parse_color(hex: &str) -> Color {
    let channel = |at: usize| {
        hex.get(at..at + 2)
            .and_then(|digits| u8::from_str_radix(digits, 16).ok())
    };
    match (channel(1), channel(3), channel(5)) {
        (Some(r), Some(g), Some(b)) => Color::from_rgb8(r, g, b),
        _ => palette::MUTED,
    }
}

fn filter_box<'a>(state: &State) -> Element<'a, Message> {
    let lang = state.lang.clone();
    let label = |filter: Filter| tr(&lang, filter.english());
    let labels: Vec<String> = Filter::ALL.into_iter().map(label).collect();
    let selected = label(state.trophies.filter);
    let lang = state.lang.clone();
    crate::ui::nav::tag(
        &crate::ui::nav::action_id("trophies-filter"),
        pick_list(labels, Some(selected), move |chosen: String| {
            Filter::ALL
                .into_iter()
                .find(|filter| tr(&lang, filter.english()) == chosen)
                .map_or(Message::Noop, |filter| {
                    Message::Trophies(TrophiesMessage::Filter(filter))
                })
        })
        .text_size(SELECT_TEXT)
        .style(theme::pick_list_dark)
        .into(),
    )
}

fn header<'a>(state: &State) -> Element<'a, Message> {
    let lang = &state.lang;
    let view = &state.trophies;
    let summary = if view.icons.is_empty() {
        String::new()
    } else {
        let got = view
            .icons
            .keys()
            .filter(|id| view.unlocked.contains(id))
            .count()
            .to_string();
        let total = view.icons.len().to_string();
        tr_fmt(lang, "{} of {} unlocked", &[&got, &total])
    };
    let flat = |id: &str, label: String, message: TrophiesMessage| {
        crate::ui::nav::tag(
            &crate::ui::nav::action_id(id),
            button(text(label))
                .style(theme::button_flat)
                .on_press(Message::Trophies(message))
                .into(),
        )
    };
    row![
        text(summary).size(18).font(theme::HEADING_SMALL),
        space::horizontal(),
        filter_box(state),
        flat(
            "trophies-reset",
            tr(lang, "Reset trophies"),
            TrophiesMessage::Reset
        ),
        flat(
            "trophies-refresh",
            tr(lang, "Refresh"),
            TrophiesMessage::Refresh
        ),
    ]
    .spacing(8)
    .align_y(Center)
    .into()
}

fn card<'a>(state: &State, id: u32) -> Option<Element<'a, Message>> {
    let view = &state.trophies;
    let lang = &state.lang;
    let got = view.unlocked.contains(&id);
    let handle = if got {
        view.icons.get(&id)
    } else {
        view.locked_icons.get(&id).or_else(|| view.icons.get(&id))
    }?;
    // The package's own texts (TROP*.ESFM) are encrypted: the extracted list names the trophy, and
    // the number stands in for one it does not know.
    let info = trophy_info(id);
    let name = info.as_ref().map_or_else(
        || tr_fmt(lang, "Trophy {}", &[&id.to_string()]),
        |info| info.name.clone(),
    );
    let ink = if got { palette::TEXT } else { palette::MUTED };
    let tier = view.tiers.get(&id).copied().flatten();
    let id_line = match tier {
        Some(tier) => format!("ID {id}  ·  {}", tier_label(tier, lang)),
        None => format!("ID {id}"),
    };
    let id_ink = match tier {
        Some(tier) if got => parse_color(tier_color(tier)),
        _ => palette::MUTED,
    };
    let mut details = column![text(name).size(16).color(ink)].spacing(2);
    if let Some(info) = info {
        details = details.push(
            text(info.description.clone())
                .size(13)
                .color(palette::MUTED),
        );
    }
    let details = details.push(text(id_line).size(12).color(id_ink));
    let (badge, badge_ink) = if got {
        (tr(lang, "UNLOCKED"), palette::ACCENT_HI)
    } else {
        (tr(lang, "LOCKED"), palette::MUTED)
    };
    let side = column![text(badge).size(12).color(badge_ink)].align_x(iced::Right);
    let edge = if got { palette::ACCENT } else { palette::LINE };
    let body = row![
        image(handle.clone()).width(ICON_SIZE).height(ICON_SIZE),
        container(details).width(Fill),
        side,
    ]
    .spacing(12)
    .align_y(Center);
    Some(
        container(body)
            .padding([8, 12])
            .width(Fill)
            .style(move |theme| {
                let mut style = theme::container_card(theme);
                style.border.color = edge;
                style
            })
            .into(),
    )
}

pub fn view(state: &State) -> Element<'_, Message> {
    let lang = &state.lang;
    let view = &state.trophies;
    let mut page = column![header(state)].spacing(8);
    if !view.icons.is_empty() {
        let hint = match trophy_key_state() {
            TrophyKeyState::NotSet => {
                Some(tr(lang, "Add your trophy key in Advanced to show names."))
            }
            TrophyKeyState::Wrong => Some(tr(lang, "Trophy key didn't work for this game.")),
            TrophyKeyState::Ok => None,
        };
        if let Some(hint) = hint {
            page = page.push(text(hint).size(14).style(theme::text_muted));
        }
    }
    if view.icons.is_empty() {
        if !view.loading {
            page = page.push(
                text(tr(
                    lang,
                    "No trophy list: choose the game folder on the Game page (its sce_sys/trophy/trophy00.trp is read).",
                ))
                .size(14)
                .style(theme::text_muted),
            );
        }
    } else {
        let mut heading = None;
        for id in view.icons.keys().copied() {
            let got = view.unlocked.contains(&id);
            let shown = match view.filter {
                Filter::All => true,
                Filter::Unlocked => got,
                Filter::Locked => !got,
            };
            let Some(card) = shown.then(|| card(state, id)).flatten() else {
                continue;
            };
            // A heading where the group (base game, add-on) changes.
            let group = trophy_info(id).and_then(|info| trophy_group(info.group));
            if let Some(group) = group.filter(|group| heading != Some(group.id)) {
                heading = Some(group.id);
                page = page.push(text(group.name.clone()).size(15).font(theme::HEADING_SMALL));
            }
            page = page.push(card);
        }
    }
    page.push(
        text(tr(
            lang,
            "Only trophies unlocked with this port are listed; the ones earned on a PlayStation are not known to it.",
        ))
        .size(13)
        .style(theme::text_muted),
    )
    .into()
}
