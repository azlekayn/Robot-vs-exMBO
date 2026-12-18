#![allow(clippy::unwrap_used, clippy::expect_used)]
//! The focus ring's targets exist in the view, follow the reading order, and the keyboard gives
//! a text input its own keys.

mod common;

use exmbo_launcher::ui::app::{self, Message, State};
use exmbo_launcher::ui::nav::{self, NavAction};
use exmbo_launcher::ui::pages::mapper::MapperMessage;
use exmbo_launcher::ui::pages::Page;
use exmbo_launcher::ui::setup::{SetupState, Step};
use exmbo_launcher::ui::widgets::modal::{Modal, ModalKind};
use iced::keyboard::key::Named;
use iced::keyboard::{Key, Modifiers};
use iced_test::selector;
use iced_test::simulator::simulator;

/// Every target of the current view has a tagged widget in the widget tree.
fn assert_targets_are_rendered(state: &State, label: &str) {
    let targets = nav::targets(state);
    assert!(!targets.is_empty(), "{label}: no focus targets");
    let mut seen = std::collections::HashSet::new();
    for target in &targets {
        assert!(
            seen.insert(target.id.clone()),
            "{label}: duplicate focus target {:?}",
            target.id
        );
    }
    let mut ui = simulator(app::view(state));
    for target in targets {
        assert!(
            ui.find(selector::id(nav::widget_id(&target.id))).is_ok(),
            "{label}: focus target {:?} is not drawn",
            target.id
        );
    }
}

fn state_in(dir: &std::path::Path) -> State {
    common::state(dir)
}

#[test]
fn every_page_has_focus_targets_that_are_drawn() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state_in(dir.path());
    for page in Page::ALL {
        common::open(&mut state, page);
        assert_targets_are_rendered(&state, page.label_en());
    }
    // The controller mapper is opened from Controls; with no device it still shows its
    // picker, Refresh and Close.
    common::open(&mut state, Page::Controls);
    let _ = app::update(&mut state, Message::Mapper(MapperMessage::Open));
    assert_targets_are_rendered(&state, "Mapper");
    let _ = app::update(&mut state, Message::ShowPage(Page::Controls));
}

#[test]
fn the_setup_steps_have_focus_targets_that_are_drawn() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state_in(dir.path());
    state.setup = Some(SetupState::new(&state));
    for step in Step::ALL {
        state.setup.as_mut().unwrap().step = step;
        assert_targets_are_rendered(&state, step.title_en());
    }
    state.setup = None;
}

#[test]
fn dialogs_and_menus_have_focus_targets_that_are_drawn() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state_in(dir.path());
    let kinds = [
        ModalKind::Info,
        ModalKind::Error,
        ModalKind::YesNo {
            yes: Message::Noop,
            no: Message::Noop,
        },
        ModalKind::Prompt {
            value: String::new(),
            placeholder: "XXXX-XXXX".into(),
            ok: Message::Noop,
            choice: exmbo_launcher::ui::widgets::modal::PromptChoice::Ok,
            custom_port: false,
            port: String::new(),
        },
        ModalKind::Choose {
            choices: vec![
                ("LAN".into(), Message::Noop),
                ("Local".into(), Message::Noop),
            ],
            cancel: Message::Noop,
        },
    ];
    for kind in kinds {
        state.modal = Some(Modal {
            kind,
            title: "Robot vs exMBO".into(),
            text: "Question?".into(),
        });
        assert_targets_are_rendered(&state, "dialog");
    }
    state.modal = None;
    state.lang_menu.open = true;
    assert_targets_are_rendered(&state, "language menu");
    state.lang_menu.open = false;
    state.version_menu.open = true;
    // The release list is empty until the updater has fetched one; the menu then only shows its
    // status lines, which are not focus stops. SanctuaryPort hides the version button anyway.
    if !nav::targets(&state).is_empty() {
        assert_targets_are_rendered(&state, "version menu");
    }
    state.version_menu.open = false;
}

#[test]
fn community_links_are_home_pad_targets_only() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state_in(dir.path());
    common::open(&mut state, Page::Home);
    let ids = |state: &State| -> Vec<String> {
        nav::targets(state)
            .into_iter()
            .map(|target| target.id)
            .collect()
    };
    let home = ids(&state);
    assert!(home.iter().any(|id| id == "action:discord"), "{home:?}");
    assert!(home.iter().any(|id| id == "action:releases"), "{home:?}");
    assert_targets_are_rendered(&state, "Home with community links");

    // The bar is fixed chrome; on a scrolled page its y is not in the content's reading order,
    // so it is not appended to that page's traversal. This is the documented Home-only policy.
    common::open(&mut state, Page::Graphics);
    let graphics = ids(&state);
    assert!(
        !graphics
            .iter()
            .any(|id| id == "action:discord" || id == "action:releases"),
        "{graphics:?}"
    );
}

#[test]
fn the_graphics_focus_order_follows_the_rows_down_the_page() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state_in(dir.path());
    common::open(&mut state, Page::Graphics);
    let targets = nav::targets(&state);
    let mut ui = simulator(app::view(&state));
    let mut previous = -1.0;
    for target in &targets {
        let y = ui
            .find(selector::id(nav::widget_id(&target.id)))
            .unwrap()
            .bounds()
            .y;
        assert!(
            y >= previous,
            "{:?} is above the row before it ({y} < {previous})",
            target.id
        );
        previous = y;
    }
}

#[test]
fn a_text_input_keeps_the_arrow_keys() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state_in(dir.path());
    state.nav.text_focused = true;
    for key in [
        Named::ArrowLeft,
        Named::ArrowRight,
        Named::ArrowUp,
        Named::Enter,
    ] {
        assert_eq!(
            nav::key_action(&state, &Key::Named(key), Modifiers::empty()),
            None,
            "{key:?} should stay with the field"
        );
    }
    assert_eq!(
        nav::key_action(&state, &Key::Named(Named::Escape), Modifiers::empty()),
        Some(NavAction::Back)
    );
}

#[test]
fn the_keyboard_shares_the_pad_navigation() {
    let dir = tempfile::tempdir().unwrap();
    let state = state_in(dir.path());
    assert_eq!(
        nav::key_action(&state, &Key::Named(Named::ArrowDown), Modifiers::empty()),
        Some(NavAction::FocusNext)
    );
    assert_eq!(
        nav::key_action(&state, &Key::Named(Named::ArrowUp), Modifiers::empty()),
        Some(NavAction::FocusPrevious)
    );
    assert_eq!(
        nav::key_action(&state, &Key::Named(Named::Tab), Modifiers::empty()),
        Some(NavAction::FocusNext)
    );
    assert_eq!(
        nav::key_action(&state, &Key::Named(Named::Tab), Modifiers::SHIFT),
        Some(NavAction::FocusPrevious)
    );
    // With no ring, left/right keep cycling the tabs as before.
    assert_eq!(
        nav::key_action(&state, &Key::Named(Named::ArrowRight), Modifiers::empty()),
        Some(NavAction::PageNext)
    );
    assert_eq!(
        nav::key_action(&state, &Key::Named(Named::ArrowLeft), Modifiers::empty()),
        Some(NavAction::PagePrevious)
    );
}

#[test]
fn the_focus_ring_is_drawn_from_the_measured_bounds() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state_in(dir.path());
    state.nav.focus = Some("row:PLAY".into());
    state.nav.bounds.insert(
        "row:PLAY".into(),
        iced::Rectangle::new(iced::Point::new(40.0, 300.0), iced::Size::new(200.0, 60.0)),
    );
    assert!(nav::ring(&state).is_some());
    let mut ui = simulator(app::view(&state));
    let ring = ui.find(selector::id(nav::RING_ID)).unwrap().bounds();
    assert_eq!(
        ring,
        iced::Rectangle::new(iced::Point::new(40.0, 300.0), iced::Size::new(200.0, 60.0))
    );
    drop(ui);
    state.nav.focus = Some("row:missing".into());
    assert!(nav::ring(&state).is_none());
}
