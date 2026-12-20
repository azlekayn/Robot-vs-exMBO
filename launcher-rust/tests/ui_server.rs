#![allow(clippy::unwrap_used, clippy::expect_used)]
//! The Network page: mode, server supervision, room codes and invite links.

mod common;

use common::{messages, open, state};
use exmbo_launcher::core::invite::{encode_address, encode_invite_code, normalize_code};
use exmbo_launcher::core::server::{DiscoveredHost, StartupDiscovery};
use exmbo_launcher::ui::app::{self, Message};
use exmbo_launcher::ui::pages::{server, Page};
use exmbo_launcher::ui::theme;
use exmbo_launcher::ui::widgets::modal::ModalKind;
use iced::keyboard::{key::Named, Key};
use iced::{Settings, Size};
use iced_test::simulator::Simulator;

use iced::futures::executor::block_on;
use iced::futures::StreamExt;
use iced_test::runtime::task::into_stream;
use iced_test::runtime::Action;

/// Whether `label` is in the current view.
fn shows(state: &app::State, label: &str) -> bool {
    Simulator::with_size(
        Settings::default(),
        Size::new(1280.0, 4000.0),
        app::view(state),
    )
    .find(label)
    .is_ok()
}

/// A one-shot LAN responder with `count` hosts, then wait for the launcher's list. Used by the
/// Home Join picker tests; the advertised addresses match the reply source.
fn seed_discovered_hosts(state: &mut app::State, count: usize) {
    use std::net::UdpSocket;

    let dir = tempfile::tempdir().unwrap();
    let responder = UdpSocket::bind("127.0.0.1:0").unwrap();
    let port = responder.local_addr().unwrap().port();
    let lines: Vec<String> = (0..count)
        .map(|index| {
            format!(
                r#"GVNET1 {{"name":"Host {index}","addr":"127.0.0.1","tcp":{},"udp":{},"players":1,"rooms":1,"protocol":1,"password":false}}"#,
                31333 + index,
                31334 + index
            )
        })
        .collect();
    let handle = std::thread::spawn(move || {
        let mut buf = [0u8; 64];
        if let Ok((_, from)) = responder.recv_from(&mut buf) {
            for line in lines {
                let _ = responder.send_to(line.as_bytes(), from);
            }
        }
    });
    state
        .store
        .set("server_discovery_port", u64::from(port).into());
    state.server.sync(&state.store);
    if count > 0 {
        state.server.discovery.query_now();
        let start = std::time::Instant::now();
        while start.elapsed() < std::time::Duration::from_secs(2)
            && state.server.discovery.hosts().len() < count
        {
            std::thread::sleep(std::time::Duration::from_millis(20));
        }
        assert_eq!(state.server.discovery.hosts().len(), count);
    }
    let _ = handle.join();
    drop(dir);
}

/// Clicks `label` and applies what it emitted.
fn click(state: &mut app::State, label: &str) {
    let mut ui = Simulator::with_size(
        Settings::default(),
        Size::new(1280.0, 4000.0),
        app::view(state),
    );
    ui.click(label)
        .unwrap_or_else(|error| panic!("click {label:?}: {error:?}"));
    for message in ui.into_messages() {
        let _ = app::update(state, message);
    }
}

fn set_mode(state: &mut app::State, mode: &str) {
    let _ = app::update(state, Message::Set("online_mode".into(), mode.into()));
}

/// How many widget operations the real `Message::Set` handler asks the runtime for. A focus is
/// an `Action::Widget`; a setting change that reads nothing is an empty task.
fn widget_ops(state: &mut app::State, key: &str, value: &str) -> usize {
    let task = app::update(state, Message::Set(key.into(), value.into()));
    let Some(mut stream) = into_stream(task) else {
        return 0;
    };
    let mut count = 0;
    while let Some(action) = block_on(stream.next()) {
        if matches!(action, Action::Widget(_)) {
            count += 1;
        }
    }
    count
}

fn shows_at(state: &app::State, label: &str, size: Size) -> bool {
    Simulator::with_size(Settings::default(), size, app::view(state))
        .find(label)
        .is_ok()
}

/// Checks every label is laid out inside `size` and not clipped by a scroll viewport.
fn assert_visible_inside(state: &app::State, size: Size, labels: &[&str]) {
    let mut ui = Simulator::with_size(Settings::default(), size, app::view(state));
    for label in labels {
        let target = ui
            .find(*label)
            .unwrap_or_else(|error| panic!("{label:?} at {size:?}: {error:?}"));
        let bounds = target.bounds();
        assert!(
            target.visible_bounds().is_some(),
            "{label:?} is clipped at {size:?}: {bounds:?}"
        );
        assert!(
            bounds.y >= 0.0 && bounds.y + bounds.height <= size.height,
            "{label:?} leaves the {size:?} view: {bounds:?}"
        );
        assert!(
            bounds.x >= 0.0 && bounds.x + bounds.width <= size.width,
            "{label:?} leaves the {size:?} view horizontally: {bounds:?}"
        );
    }
}

/// The bounds of the one text `label` at `size`.
fn bounds_at(state: &app::State, label: &str, size: Size) -> iced::Rectangle {
    let mut ui = Simulator::with_size(Settings::default(), size, app::view(state));
    ui.find(label)
        .unwrap_or_else(|error| panic!("{label:?} at {size:?}: {error:?}"))
        .bounds()
}

/// The bounds of the widget with `id` at `size`.
fn id_bounds(state: &app::State, id: &str, size: Size) -> iced::Rectangle {
    let mut ui = Simulator::with_size(Settings::default(), size, app::view(state));
    ui.find(iced_test::selector::id(iced::widget::Id::from(
        id.to_owned(),
    )))
    .unwrap_or_else(|error| panic!("{id:?} at {size:?}: {error:?}"))
    .bounds()
}

/// Focuses the Home invite field, types `text` when given, presses Enter and returns the raw
/// event statuses plus what the widget emitted. This is the actual capture path: the app's
/// subscription (`keyboard::listen`) forwards only events whose status is `Ignored`, so a
/// `Captured` Enter can never become `Message::Key` and then `Message::Play`.
fn enter_in_home_invite_field(
    state: &app::State,
    text: Option<&str>,
) -> (Vec<iced::event::Status>, Vec<Message>) {
    let mut ui = Simulator::with_size(
        Settings::default(),
        Size::new(1280.0, 800.0),
        app::view(state),
    );
    ui.click(iced_test::selector::id(iced::widget::Id::from(
        server::HOME_INVITE_FIELD,
    )))
    .expect("the invite field");
    if let Some(text) = text {
        ui.typewrite(text);
    }
    let statuses = ui.simulate(iced_test::simulator::tap_key(
        Key::Named(Named::Enter),
        None,
    ));
    (statuses, ui.into_messages().collect())
}

/// How many scroll areas the whole Home view has. The Home connection card must add none.
fn home_scroll_areas(state: &app::State, size: Size) -> usize {
    use iced::advanced::renderer::Headless;
    use iced::advanced::widget::operation::{Operation, Scrollable};
    use iced_test::runtime::user_interface::{Cache, UserInterface};

    struct Count(usize);
    impl Operation for Count {
        fn traverse(&mut self, operate: &mut dyn FnMut(&mut dyn Operation)) {
            operate(self);
        }
        fn scrollable(
            &mut self,
            _id: Option<&iced::widget::Id>,
            _bounds: iced::Rectangle,
            _content_bounds: iced::Rectangle,
            _translation: iced::Vector,
            _state: &mut dyn Scrollable,
        ) {
            self.0 += 1;
        }
    }

    let mut renderer = iced::futures::executor::block_on(<iced::Renderer as Headless>::new(
        iced::Font::with_name("Fira Sans"),
        iced::Pixels(16.0),
        Some("tiny-skia"),
    ))
    .unwrap();
    let mut ui = UserInterface::build(app::view(state), size, Cache::default(), &mut renderer);
    let mut count = Count(0);
    ui.operate(&renderer, &mut count);
    count.0
}

#[test]
fn the_network_page_shows_only_the_selected_modes_controls() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());

    set_mode(&mut state, "off");
    open(&mut state, Page::Network);
    for label in [
        "Mode",
        "Find LAN servers at launch",
        "Find hosts",
        "Hosts on your network",
    ] {
        assert!(shows(&state, label), "off missing {label:?}");
    }
    for label in [
        "Start server",
        "Room code",
        "Generate",
        "Join address",
        "Account",
    ] {
        assert!(!shows(&state, label), "off shows {label:?}");
    }

    set_mode(&mut state, "local");
    for label in [
        "Start server",
        "Start the server when PLAY needs it",
        "Local server settings",
        "Bind",
    ] {
        assert!(shows(&state, label), "local missing {label:?}");
    }
    for label in ["Room code", "Join address", "Account"] {
        assert!(!shows(&state, label), "local shows {label:?}");
    }

    set_mode(&mut state, "host");
    for label in [
        "Start server",
        "Host settings",
        "Your invite code",
        "Start hosting to get your invite code",
        "LAN announce",
        "This PC",
        "Bind",
    ] {
        assert!(shows(&state, label), "host missing {label:?}");
    }
    for label in ["Join address", "Account"] {
        assert!(!shows(&state, label), "host shows {label:?}");
    }

    set_mode(&mut state, "join");
    for label in [
        "Join server",
        "Join address",
        "Invite code",
        "Join password",
        "Join",
    ] {
        assert!(shows(&state, label), "join missing {label:?}");
    }
    for label in ["Start server", "Account"] {
        assert!(!shows(&state, label), "join shows {label:?}");
    }
    for label in ["Enter invite code"] {
        assert!(shows(&state, label), "join missing {label:?}");
    }
    assert!(!shows(&state, "Clear"), "join shows Clear without a code");

    set_mode(&mut state, "code");
    for label in [
        "Public host",
        "Room code",
        "Generate",
        "Join",
        "Room password",
    ] {
        assert!(shows(&state, label), "code missing {label:?}");
    }
    for label in ["Start server", "Join address", "Account", "Host settings"] {
        assert!(!shows(&state, label), "code shows {label:?}");
    }

    set_mode(&mut state, "shadnet");
    for label in ["shadNet", "Account", "Password", "Token"] {
        assert!(shows(&state, label), "shadnet missing {label:?}");
    }
    for label in ["Start server", "Room code", "Hosts on your network"] {
        assert!(!shows(&state, label), "shadnet shows {label:?}");
    }
}

#[test]
fn automatic_lan_discovery_is_on_by_default_and_can_be_turned_off() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    open(&mut state, Page::Network);
    assert!(state.store.flag("server_auto_discovery"));
    assert!(shows(&state, "Find LAN servers at launch"));
    click(&mut state, "Find LAN servers at launch");
    assert!(!state.store.flag("server_auto_discovery"));
    state.server.sync(&state.store);
    assert_eq!(state.server.startup, StartupDiscovery::Disabled);
    assert!(shows(
        &state,
        "Automatic LAN discovery is off. Find hosts still works."
    ));
    // The choice is an ordinary saved setting, independent of the game's LAN switch.
    let _ = app::update(&mut state, Message::Save);
    let (reloaded, _) = exmbo_launcher::core::store::Store::load(&state.paths);
    assert!(!reloaded.flag("server_auto_discovery"));
}

#[test]
fn changing_the_join_host_clears_the_room_code_with_a_notice() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    let _ = app::update(
        &mut state,
        Message::Set("online_server".into(), "one.example:31333".into()),
    );
    let _ = app::update(
        &mut state,
        Message::Set("room_code".into(), "ABCDEFGH".into()),
    );
    let _ = app::update(
        &mut state,
        Message::Set("online_server".into(), "two.example:31333".into()),
    );
    assert!(state.store.text("room_code").is_empty());
    assert_eq!(state.status, "Invite code cleared for the new host.");
    assert_eq!(state.store.text("online_server"), "two.example:31333");
}

#[test]
fn join_mode_offers_enter_code_without_opening_the_popup() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    let _ = app::update(
        &mut state,
        Message::Set("online_server".into(), "203.0.113.5:31333".into()),
    );
    set_mode(&mut state, "join");
    assert!(
        state.modal.is_none(),
        "selecting Join must not open the code pop-up"
    );

    open(&mut state, Page::Network);
    assert!(shows(&state, "Enter invite code"));
    assert!(!shows(&state, "Change invite code"));
    assert!(!shows(&state, "Clear"));
    assert!(shows(
        &state,
        "Joining a private server? Enter its invite code."
    ));

    click(&mut state, "Enter invite code");
    let modal = state
        .modal
        .as_ref()
        .expect("Enter invite code opens the prompt");
    assert!(matches!(modal.kind, ModalKind::Prompt { .. }));
    assert_eq!(modal.text, "Enter the host's invite code");
    let _ = app::update(
        &mut state,
        Message::Modal(
            exmbo_launcher::ui::widgets::modal::ModalMessage::PromptInput(
                "ABCDEFGHJKLMNPQR".into(),
            ),
        ),
    );
    let _ = app::update(
        &mut state,
        Message::Modal(exmbo_launcher::ui::widgets::modal::ModalMessage::PromptSubmit),
    );
    assert_eq!(state.store.text("room_code"), "ABCDEFGHJKLMNPQR");

    // The page shows the mask beside Change invite code, never the code itself.
    open(&mut state, Page::Network);
    assert!(shows(&state, "••••-••••-••••-••••"));
    assert!(!shows(&state, "ABCDEFGHJKLMNPQR"));
    assert!(shows(&state, "Change invite code"));
    assert!(shows(&state, "Clear"));

    click(&mut state, "Clear");
    assert!(state.store.text("room_code").is_empty());
    open(&mut state, Page::Network);
    assert!(shows(&state, "Enter invite code"));
    assert!(!shows(&state, "Clear"));
}

#[test]
fn typing_six_digits_keeps_every_digit_in_the_popup() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    server::open_join_prompt(&mut state, false);
    for typed in ["1", "12", "123", "1234", "12345", "123456"] {
        let _ = app::update(
            &mut state,
            Message::Modal(
                exmbo_launcher::ui::widgets::modal::ModalMessage::PromptInput(typed.into()),
            ),
        );
        let value = match state.modal.as_ref().map(|modal| &modal.kind) {
            Some(ModalKind::Prompt { value, .. }) => value.clone(),
            other => panic!("expected the prompt, got {other:?}"),
        };
        let expected = match typed {
            "12345" => "1234-5",
            "123456" => "1234-56",
            other => other,
        };
        assert_eq!(value, expected, "after typing {typed}");
    }
}

#[test]
fn join_with_a_pasted_invite_uses_the_default_port() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    let _ = app::update(
        &mut state,
        Message::Set("online_server".into(), "match.example:31333".into()),
    );
    set_mode(&mut state, "join");
    open(&mut state, Page::Network);
    click(&mut state, "Enter invite code");
    assert!(matches!(
        state.modal.as_ref().map(|modal| &modal.kind),
        Some(ModalKind::Prompt { .. })
    ));
    let invite =
        exmbo_launcher::core::invite::encode_invite_code("0BCDEFGHJKMN", "93.184.216.34").unwrap();
    assert_eq!(invite.chars().filter(|c| *c != '-').count(), 20);
    let pasted = format!("  rvx {}  ", invite.replace('-', " ").to_ascii_lowercase());
    let _ = app::update(
        &mut state,
        Message::Modal(exmbo_launcher::ui::widgets::modal::ModalMessage::PromptInput(pasted)),
    );
    match state.modal.as_ref().map(|modal| &modal.kind) {
        Some(ModalKind::Prompt { custom_port, .. }) => assert!(!custom_port),
        other => panic!("expected the prompt, got {other:?}"),
    }
    let _ = app::update(
        &mut state,
        Message::Modal(exmbo_launcher::ui::widgets::modal::ModalMessage::PromptSubmit),
    );
    assert_eq!(state.store.text("room_code"), "0BCDEFGHJKMN");
    assert_eq!(state.store.text("online_server"), "93.184.216.34:31333");
    assert_eq!(state.store.text("online_mode"), "join");
    assert!(state.modal.is_none());
}

#[test]
fn a_combined_code_and_port_paste_fills_the_custom_port() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    let _ = app::update(
        &mut state,
        Message::Set("online_server".into(), "match.example:31333".into()),
    );
    set_mode(&mut state, "join");
    open(&mut state, Page::Network);
    click(&mut state, "Enter invite code");
    let invite =
        exmbo_launcher::core::invite::encode_invite_code("0BCDEFGHJKMN", "93.184.216.34").unwrap();
    let _ = app::update(
        &mut state,
        Message::Modal(
            exmbo_launcher::ui::widgets::modal::ModalMessage::PromptInput(format!(
                "{invite}:32000"
            )),
        ),
    );
    match state.modal.as_ref().map(|modal| &modal.kind) {
        Some(ModalKind::Prompt {
            custom_port, port, ..
        }) => {
            assert!(*custom_port, "a combined paste turns the toggle on");
            assert_eq!(port, "32000");
        }
        other => panic!("expected the prompt, got {other:?}"),
    }
    let _ = app::update(
        &mut state,
        Message::Modal(exmbo_launcher::ui::widgets::modal::ModalMessage::PromptSubmit),
    );
    assert_eq!(state.store.text("room_code"), "0BCDEFGHJKMN");
    assert_eq!(state.store.text("online_server"), "93.184.216.34:32000");
}

#[test]
fn custom_port_validation_runs_only_on_submit() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    let invite =
        exmbo_launcher::core::invite::encode_invite_code("0BCDEFGHJKMN", "93.184.216.34").unwrap();
    for bad in ["0", "65536", "abc"] {
        let _ = server::open_join_prompt(&mut state, false);
        let _ = app::update(
            &mut state,
            Message::Modal(
                exmbo_launcher::ui::widgets::modal::ModalMessage::PromptInput(invite.clone()),
            ),
        );
        let _ = app::update(
            &mut state,
            Message::Modal(
                exmbo_launcher::ui::widgets::modal::ModalMessage::PromptCustomPort(true),
            ),
        );
        let _ = app::update(
            &mut state,
            Message::Modal(
                exmbo_launcher::ui::widgets::modal::ModalMessage::PromptPortInput(bad.into()),
            ),
        );
        // Nothing is validated while the field is being edited.
        assert!(state
            .modal
            .as_ref()
            .is_some_and(|modal| matches!(modal.kind, ModalKind::Prompt { .. })));
        let _ = app::update(
            &mut state,
            Message::Modal(exmbo_launcher::ui::widgets::modal::ModalMessage::PromptSubmit),
        );
        let modal = state.modal.as_ref().expect("the port error");
        assert!(
            modal.text.contains("Enter a port from 1 to 65535."),
            "{bad}: {}",
            modal.text
        );
        assert!(state.store.text("room_code").is_empty());
    }
    // The top of the range is accepted.
    let _ = server::open_join_prompt(&mut state, false);
    let _ = app::update(
        &mut state,
        Message::Modal(exmbo_launcher::ui::widgets::modal::ModalMessage::PromptInput(invite)),
    );
    let _ = app::update(
        &mut state,
        Message::Modal(exmbo_launcher::ui::widgets::modal::ModalMessage::PromptCustomPort(true)),
    );
    let _ = app::update(
        &mut state,
        Message::Modal(
            exmbo_launcher::ui::widgets::modal::ModalMessage::PromptPortInput("65535".into()),
        ),
    );
    let _ = app::update(
        &mut state,
        Message::Modal(exmbo_launcher::ui::widgets::modal::ModalMessage::PromptSubmit),
    );
    assert_eq!(state.store.text("online_server"), "93.184.216.34:65535");
}

#[test]
fn typing_a_longer_entry_does_not_error_before_submit() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    let _ = server::open_join_prompt(&mut state, false);
    let mut typed = String::new();
    for character in "2V3B-KW4C-MX5A-XQ3C-24X7Z".chars() {
        typed.push(character);
        let _ = app::update(
            &mut state,
            Message::Modal(
                exmbo_launcher::ui::widgets::modal::ModalMessage::PromptInput(typed.clone()),
            ),
        );
        assert!(
            matches!(
                state.modal.as_ref().map(|modal| &modal.kind),
                Some(ModalKind::Prompt { .. })
            ),
            "typing must not replace the prompt with an error"
        );
    }
    match state.modal.as_ref().map(|modal| &modal.kind) {
        Some(ModalKind::Prompt { value, .. }) => {
            assert_eq!(value.chars().filter(|c| *c != '-').count(), 20);
        }
        other => panic!("expected the prompt, got {other:?}"),
    }
    let _ = app::update(
        &mut state,
        Message::Modal(exmbo_launcher::ui::widgets::modal::ModalMessage::PromptSubmit),
    );
    assert!(state.modal.is_none(), "the truncated 20-char code is valid");
}

#[test]
fn a_private_compact_invite_warns_before_joining() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    // The golden 20-character code for room 0BCDEFGHJKMN and 192.168.1.10 (a LAN address).
    let _ = server::open_join_prompt(&mut state, false);
    let _ = app::update(
        &mut state,
        Message::Modal(
            exmbo_launcher::ui::widgets::modal::ModalMessage::PromptInput(
                "2V3B-KW4C-MX5E-0N00-GMF4".into(),
            ),
        ),
    );
    let _ = app::update(
        &mut state,
        Message::Modal(exmbo_launcher::ui::widgets::modal::ModalMessage::PromptSubmit),
    );
    let modal = state.modal.as_ref().expect("the LAN warning");
    assert!(
        modal
            .text
            .contains("This invite points to a local network address (192.168.1.10)."),
        "{}",
        modal.text
    );
    assert!(
        modal
            .text
            .contains("It only works on the host's own network."),
        "{}",
        modal.text
    );
    assert!(
        !modal.text.contains("0BCD-EFGH-JKMN") && !modal.text.contains("0BCDEFGHJKMN"),
        "a LAN question must not show the room code: {}",
        modal.text
    );
    // Nothing is applied before Yes.
    assert!(state.store.text("room_code").is_empty());
    assert_ne!(state.store.text("online_mode"), "join");
    click(&mut state, "Yes");
    assert_eq!(state.store.text("room_code"), "0BCDEFGHJKMN");
    assert_eq!(state.store.text("online_server"), "192.168.1.10:31333");
    assert_eq!(state.store.text("online_mode"), "join");
}

#[test]
fn a_private_address_code_warns_before_joining() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    set_mode(&mut state, "code");
    open(&mut state, Page::Network);
    let code = encode_address("192.168.1.10", 31333).unwrap();
    let _ = app::update(
        &mut state,
        Message::Server(server::ServerMessage::JoinEntered(code)),
    );
    click(&mut state, "Join");
    let modal = state.modal.as_ref().expect("the LAN warning");
    assert!(
        modal
            .text
            .contains("This invite points to a local network address (192.168.1.10)."),
        "{}",
        modal.text
    );
    assert!(state.store.text("room_code").is_empty());
    assert_eq!(state.store.text("online_mode"), "code");
    click(&mut state, "Yes");
    assert_eq!(state.store.text("online_server"), "192.168.1.10:31333");
    assert_eq!(state.store.text("online_mode"), "join");
    assert!(
        state.store.text("room_code").is_empty(),
        "an address code has no token"
    );
}

#[test]
fn a_private_server_link_warns_before_joining() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    set_mode(&mut state, "code");
    open(&mut state, Page::Network);
    let _ = app::update(
        &mut state,
        Message::Server(server::ServerMessage::JoinEntered(
            "exmbo://join/ABCD-EFGH?server=192.168.1.10:31333".into(),
        )),
    );
    click(&mut state, "Join");
    let modal = state.modal.as_ref().expect("the LAN warning");
    assert!(
        modal
            .text
            .contains("This invite points to a local network address (192.168.1.10)."),
        "{}",
        modal.text
    );
    assert!(state.store.text("room_code").is_empty());
    assert_eq!(state.store.text("online_mode"), "code");
    click(&mut state, "Yes");
    assert_eq!(state.store.text("room_code"), "ABCDEFGH");
    assert_eq!(state.store.text("online_server"), "192.168.1.10:31333");
}

#[test]
fn a_bad_invite_shows_the_readability_error() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    let _ = app::update(
        &mut state,
        Message::Set("online_server".into(), "match.example:31333".into()),
    );
    set_mode(&mut state, "join");
    open(&mut state, Page::Network);
    click(&mut state, "Enter invite code");
    let _ = app::update(
        &mut state,
        Message::Modal(
            exmbo_launcher::ui::widgets::modal::ModalMessage::PromptInput(
                "2V3B-KW4C-MX5A-XQ3C-24X8".into(),
            ),
        ),
    );
    let _ = app::update(
        &mut state,
        Message::Modal(exmbo_launcher::ui::widgets::modal::ModalMessage::PromptSubmit),
    );
    let modal = state.modal.as_ref().expect("the checksum error");
    assert!(modal.text.contains("doesn't check out"), "{}", modal.text);
    assert!(modal.text.contains("5/S"), "{}", modal.text);
    assert!(state.store.text("room_code").is_empty());
}

#[test]
fn generate_makes_a_twelve_character_short_code() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    set_mode(&mut state, "code");
    open(&mut state, Page::Network);
    assert!(state.store.text("room_code").is_empty());
    click(&mut state, "Generate");
    let code = state.store.text("room_code");
    assert_eq!(
        code.chars().count(),
        exmbo_launcher::core::room_code::SHORT_CODE_CHARS,
        "{code}"
    );
    assert_eq!(normalize_code(&code).as_deref(), Some(code.as_str()));
    assert!(exmbo_launcher::core::room_code::is_strong(&code), "{code}");
}

#[test]
fn a_room_code_joins_the_public_host_after_confirmation() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    set_mode(&mut state, "code");
    open(&mut state, Page::Network);
    let _ = app::update(
        &mut state,
        Message::Set("web_server".into(), "match.example:31333".into()),
    );
    let _ = app::update(
        &mut state,
        Message::Server(server::ServerMessage::JoinEntered("abcd-efgh".into())),
    );
    click(&mut state, "Join");
    // Nothing changes before Yes.
    assert!(state.store.text("room_code").is_empty());
    assert_eq!(state.store.text("online_mode"), "code");
    match state.modal.as_ref().map(|modal| &modal.kind) {
        Some(ModalKind::YesNo { .. }) => {}
        other => panic!("expected a confirmation, got {other:?}"),
    }
    assert!(matches!(
        state.game,
        exmbo_launcher::ui::play::GameState::Idle
    ));
    // Yes applies the pending invite (PLAY may then refuse for a missing game folder).
    let _ = app::update(&mut state, Message::InviteConfirmed);
    assert!(state.pending_invite.is_none());
    assert_eq!(state.store.text("room_code"), "ABCDEFGH");
    assert_eq!(state.store.text("online_mode"), "join");
    assert_eq!(state.store.text("online_server"), "match.example:31333");
}

#[test]
fn an_address_code_fills_a_join_host() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    set_mode(&mut state, "code");
    open(&mut state, Page::Network);
    let code = encode_address("192.0.2.10", 31333).unwrap();
    let _ = app::update(
        &mut state,
        Message::Server(server::ServerMessage::JoinEntered(code)),
    );
    click(&mut state, "Join");
    assert_eq!(state.store.text("online_mode"), "code");
    assert!(matches!(
        state.modal.as_ref().map(|modal| &modal.kind),
        Some(ModalKind::YesNo { .. })
    ));
    let _ = app::update(&mut state, Message::InviteConfirmed);
    assert_eq!(state.store.text("online_mode"), "join");
    assert_eq!(state.store.text("online_server"), "192.0.2.10:31333");
    // An address code joins with no token.
    assert!(state.store.text("room_code").is_empty());
}

#[test]
fn an_invite_link_fills_both_the_room_and_the_host() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    set_mode(&mut state, "code");
    open(&mut state, Page::Network);
    let _ = app::update(
        &mut state,
        Message::Server(server::ServerMessage::JoinEntered(
            "exmbo://join/ABCD-EFGH?server=192.0.2.10:31333".into(),
        )),
    );
    click(&mut state, "Join");
    assert!(state.store.text("room_code").is_empty());
    let _ = app::update(&mut state, Message::InviteConfirmed);
    assert_eq!(state.store.text("room_code"), "ABCDEFGH");
    assert_eq!(state.store.text("online_server"), "192.0.2.10:31333");
    assert_eq!(state.store.text("online_mode"), "join");
}

#[test]
fn no_discards_a_pending_invite() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    set_mode(&mut state, "code");
    open(&mut state, Page::Network);
    let _ = app::update(
        &mut state,
        Message::Server(server::ServerMessage::JoinEntered(
            "exmbo://join/ABCD-EFGH?server=192.0.2.10:31333".into(),
        )),
    );
    click(&mut state, "Join");
    assert!(matches!(
        state.modal.as_ref().map(|modal| &modal.kind),
        Some(ModalKind::YesNo { .. })
    ));
    let _ = app::update(
        &mut state,
        Message::Modal(exmbo_launcher::ui::widgets::modal::ModalMessage::Dismiss),
    );
    assert!(state.pending_invite.is_none());
    assert_eq!(state.store.text("online_mode"), "code");
    assert_eq!(state.store.text("online_server"), "");
    assert_eq!(state.store.text("room_code"), "");
}

#[test]
fn a_discovered_host_asks_before_joining() {
    use std::net::UdpSocket;

    fn seed_discovery(state: &mut app::State, code: Option<&str>) {
        let responder = UdpSocket::bind("127.0.0.1:0").unwrap();
        let port = responder.local_addr().unwrap().port();
        let code = code
            .map(|code| format!(r#","room_code":"{code}""#))
            .unwrap_or_default();
        let line = format!(
            r#"GVNET1 {{"name":"Host","addr":"127.0.0.1","tcp":31333,"udp":31334,"players":1,"rooms":0,"protocol":1,"password":false{code}}}"#
        );
        let handle = std::thread::spawn(move || {
            let mut buf = [0u8; 64];
            if let Ok((_, from)) = responder.recv_from(&mut buf) {
                let _ = responder.send_to(line.as_bytes(), from);
            }
        });
        state
            .store
            .set("server_discovery_port", u64::from(port).into());
        state.server.sync(&state.store);
        state.server.discovery.query_now();
        let start = std::time::Instant::now();
        while start.elapsed() < std::time::Duration::from_secs(2)
            && state.server.discovery.hosts().is_empty()
        {
            std::thread::sleep(std::time::Duration::from_millis(20));
        }
        assert_eq!(state.server.discovery.hosts().len(), 1);
        let _ = handle.join();
    }

    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    open(&mut state, Page::Network);
    seed_discovery(&mut state, Some("ABCDEFGHJKLMNPQR"));
    // A stale code from another server is not used; the reply's code is.
    let _ = app::update(
        &mut state,
        Message::Set("room_code".into(), "ABCDEFGH".into()),
    );
    let _ = app::update(
        &mut state,
        Message::Server(server::ServerMessage::JoinInvite("127.0.0.1:31333".into())),
    );
    assert_eq!(state.store.text("online_mode"), "off");
    let question = state.modal.as_ref().unwrap().text.clone();
    assert!(question.contains("ABCD-EFGH-JKLM-NPQR"), "{question}");
    assert!(question.contains("127.0.0.1:31333"), "{question}");
    let _ = app::update(&mut state, Message::InviteConfirmed);
    assert_eq!(state.store.text("online_mode"), "join");
    assert_eq!(state.store.text("online_server"), "127.0.0.1:31333");
    assert_eq!(state.store.text("room_code"), "ABCDEFGHJKLMNPQR");

    // A legacy LAN host with no advertised code joins the public lobby, clearing a stale code.
    let dir = tempfile::tempdir().unwrap();
    let mut state = common::state(dir.path());
    open(&mut state, Page::Network);
    seed_discovery(&mut state, None);
    let _ = app::update(
        &mut state,
        Message::Set("room_code".into(), "ABCDEFGH".into()),
    );
    let _ = app::update(
        &mut state,
        Message::Server(server::ServerMessage::JoinInvite("127.0.0.1:31333".into())),
    );
    let question = state.modal.as_ref().unwrap().text.clone();
    assert!(!question.contains("ABCD-EFGH"), "{question}");
    let _ = app::update(&mut state, Message::InviteConfirmed);
    assert_eq!(state.store.text("online_mode"), "join");
    assert!(state.store.text("room_code").is_empty());
}

#[test]
fn the_join_host_picker_fits_with_zero_to_four_hosts() {
    for count in 0..=4 {
        let dir = tempfile::tempdir().unwrap();
        let mut state = state(dir.path());
        seed_discovered_hosts(&mut state, count);
        set_mode(&mut state, "join");
        open(&mut state, Page::Home);
        for size in [Size::new(1280.0, 800.0), Size::new(1920.0, 1080.0)] {
            state.window_size = size;
            assert_eq!(
                home_scroll_areas(&state, size),
                0,
                "Join Home needs a scroll area with {count} hosts at {size:?}"
            );
            let panel = id_bounds(&state, server::HOME_PANEL_ID, size);
            assert!(
                panel.y + panel.height <= size.height - app::BAR_HEIGHT,
                "the Join card covers the navigation bar with {count} hosts at {size:?}: {panel:?}"
            );
            if count > 0 {
                let labels: Vec<String> = (0..count)
                    .map(|index| {
                        format!(
                            "Host {index} · 127.0.0.1:{} · 1 players · 1 rooms",
                            31333 + index
                        )
                    })
                    .collect();
                let labels: Vec<&str> = labels.iter().map(String::as_str).collect();
                assert_visible_inside(&state, size, &labels);
            }
        }
    }
}

#[test]
fn the_join_picker_shows_four_hosts_and_links_the_rest() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    seed_discovered_hosts(&mut state, 6);
    set_mode(&mut state, "join");
    open(&mut state, Page::Home);
    for index in 0..4 {
        assert!(shows(
            &state,
            &format!(
                "Host {index} · 127.0.0.1:{} · 1 players · 1 rooms",
                31333 + index
            )
        ));
    }
    assert!(!shows(
        &state,
        "Host 4 · 127.0.0.1:31337 · 1 players · 1 rooms"
    ));
    click(&mut state, "+2 more on the Network page");
    assert_eq!(state.page, Page::Network);
}

#[test]
fn the_home_card_lists_discovered_join_hosts_and_selects_one() {
    use std::net::UdpSocket;

    let dir = tempfile::tempdir().unwrap();
    let responder = UdpSocket::bind("127.0.0.1:0").unwrap();
    let port = responder.local_addr().unwrap().port();
    let line = r#"GVNET1 {"name":"Cabinet","addr":"127.0.0.1","tcp":31333,"udp":31334,"players":1,"rooms":1,"protocol":1,"password":false,"room_code":"ABCDEFGHJKLMNPQR"}"#;
    let handle = std::thread::spawn(move || {
        let mut buf = [0u8; 64];
        if let Ok((_, from)) = responder.recv_from(&mut buf) {
            let _ = responder.send_to(line.as_bytes(), from);
        }
    });
    let mut state = state(dir.path());
    state
        .store
        .set("server_discovery_port", u64::from(port).into());
    state.server.sync(&state.store);
    state.server.discovery.query_now();
    let start = std::time::Instant::now();
    while start.elapsed() < std::time::Duration::from_secs(2)
        && state.server.discovery.hosts().is_empty()
    {
        std::thread::sleep(std::time::Duration::from_millis(20));
    }
    let _ = handle.join();
    set_mode(&mut state, "join");
    open(&mut state, Page::Home);
    assert!(shows(&state, "Discovered hosts"));
    assert!(
        shows(&state, "Will join Cabinet (127.0.0.1:31333)."),
        "the only host is previewed before PLAY"
    );

    click(
        &mut state,
        "Cabinet · 127.0.0.1:31333 · 1 players · 1 rooms",
    );
    let choice = state.server.join_choice.as_ref().expect("selected host");
    assert_eq!(choice.server(), "127.0.0.1:31333");
    assert_eq!(state.store.text("online_server"), "127.0.0.1:31333");
    assert!(state.store.text("room_code").is_empty());
    assert!(shows(&state, "Will join Cabinet (127.0.0.1:31333)."));
}

#[test]
fn the_home_picker_refuses_a_password_host_with_the_reason() {
    use std::net::UdpSocket;

    let dir = tempfile::tempdir().unwrap();
    let responder = UdpSocket::bind("127.0.0.1:0").unwrap();
    let port = responder.local_addr().unwrap().port();
    let line = r#"GVNET1 {"name":"Locked","addr":"127.0.0.1","tcp":31333,"udp":31334,"players":1,"rooms":1,"protocol":1,"password":true}"#;
    let handle = std::thread::spawn(move || {
        let mut buf = [0u8; 64];
        if let Ok((_, from)) = responder.recv_from(&mut buf) {
            let _ = responder.send_to(line.as_bytes(), from);
        }
    });
    let mut state = state(dir.path());
    state
        .store
        .set("server_discovery_port", u64::from(port).into());
    state.server.sync(&state.store);
    state.server.discovery.query_now();
    let start = std::time::Instant::now();
    while start.elapsed() < std::time::Duration::from_secs(2)
        && state.server.discovery.hosts().is_empty()
    {
        std::thread::sleep(std::time::Duration::from_millis(20));
    }
    let _ = handle.join();
    set_mode(&mut state, "join");
    open(&mut state, Page::Home);
    assert!(shows(
        &state,
        "Locked · 127.0.0.1:31333 · 1 players · 1 rooms · password-protected"
    ));

    click(
        &mut state,
        "Locked · 127.0.0.1:31333 · 1 players · 1 rooms · password-protected",
    );
    assert!(state.server.join_choice.is_none(), "not silently selected");
    assert!(state.store.text("online_server").is_empty());
    assert!(matches!(
        state.modal.as_ref().map(|modal| &modal.kind),
        Some(ModalKind::Info)
    ));
}

#[test]
fn a_moved_home_selection_is_previewed_as_not_answering() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    seed_discovered_hosts(&mut state, 1);
    set_mode(&mut state, "join");
    let moved = DiscoveredHost {
        name: "Moved".into(),
        addr: "127.0.0.9".into(),
        tcp: 31333,
        udp: 31334,
        protocol: 1,
        ..DiscoveredHost::default()
    };
    state.server.join_choice = Some(moved.clone());
    state.store.set("online_server", moved.server().into());
    open(&mut state, Page::Home);
    assert!(shows(
        &state,
        "Will join Moved (127.0.0.9:31333), not answering."
    ));
}

#[test]
fn a_selected_host_that_stops_answering_stays_visible_as_stale() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    set_mode(&mut state, "local");
    open(&mut state, Page::Network);
    let host = DiscoveredHost {
        name: "Cabinet".into(),
        addr: "127.0.0.2".into(),
        tcp: 31333,
        udp: 31334,
        protocol: 1,
        ..DiscoveredHost::default()
    };
    state.server.auto_join = Some(host);
    assert!(
        shows(
            &state,
            "Using LAN server Cabinet (127.0.0.2:31333), not answering."
        ),
        "the selected host vanished when its reply aged out"
    );
    state.server.auto_join = None;
    assert!(!shows(&state, "not answering"));
}

#[test]
fn the_focus_poll_belongs_to_code_mode() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    set_mode(&mut state, "code");
    let _ = app::update(
        &mut state,
        Message::Set("room_code".into(), "ABCDEFGHJKLMNPQR".into()),
    );
    assert!(server::room_code_focus_needed(&state));
    set_mode(&mut state, "join");
    assert!(
        !server::room_code_focus_needed(&state),
        "the Join page has no inline field to poll"
    );
}

#[test]
fn the_host_card_masks_shows_and_regenerates_the_invite() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    set_mode(&mut state, "host");
    let _ = app::update(
        &mut state,
        Message::Set("public_ip".into(), "93.184.216.34".into()),
    );
    state.server.host_code =
        Some(exmbo_launcher::core::room_code::RoomCode::parse("0K7Q-29XM-B4TR").unwrap());
    let code = state.server.host_code.clone().expect("host code");
    let invite =
        exmbo_launcher::core::invite::encode_invite_code(code.canonical(), "93.184.216.34")
            .unwrap();
    open(&mut state, Page::Home);
    assert!(shows(&state, "Your invite code"));
    assert!(shows(&state, "••••-••••-••••-••••-••••"));
    assert!(!shows(&state, &invite), "the invite starts hidden");
    assert!(
        !shows(&state, &code.display()),
        "the bare server code is not a main-page concept"
    );
    // The code never moves into the settings, only the launcher's 0600/DACL codes file.
    assert!(state.store.text("room_code").is_empty());

    click(&mut state, "Show");
    assert!(state.server.host_code_revealed);
    assert!(
        !shows(&state, "••••-••••-••••-••••-••••"),
        "Show replaces the mask"
    );
    assert!(shows(&state, "Hide"));
    click(&mut state, "Regenerate");
    assert!(matches!(
        state.modal.as_ref().map(|modal| &modal.kind),
        Some(ModalKind::YesNo { .. })
    ));
    let _ = app::update(
        &mut state,
        Message::Server(server::ServerMessage::RegenerateHostCodeConfirmed),
    );
    let new = state.server.host_code.clone().expect("rotated code");
    assert_ne!(new, code);
    assert_eq!(
        exmbo_launcher::core::room_code::read_host_code(&state.paths).unwrap(),
        Some(new)
    );
    assert!(state.store.text("room_code").is_empty());
    // This server is not launcher-owned: it keeps the old code until the user restarts it.
    let modal = state.modal.as_ref().expect("a restart warning");
    assert!(
        modal.text.contains("Restart the server yourself"),
        "unexpected dialog: {}",
        modal.text
    );
}

#[test]
fn an_old_sixteen_character_code_offers_one_invite_action() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    set_mode(&mut state, "host");
    state.server.host_code =
        Some(exmbo_launcher::core::room_code::RoomCode::parse("ABCD-EFGH-JKLM-NPQR").unwrap());
    open(&mut state, Page::Home);
    assert!(shows(&state, "Make an invite code"));
    assert!(
        !shows(&state, "ABCD-EFGH-JKLM-NPQR"),
        "the old format is not shown as a player concept"
    );
}

#[test]
fn advanced_host_shows_the_server_access_code() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    set_mode(&mut state, "host");
    let _ = app::update(
        &mut state,
        Message::Set("public_ip".into(), "93.184.216.34".into()),
    );
    state.server.host_code =
        Some(exmbo_launcher::core::room_code::RoomCode::parse("0K7Q-29XM-B4TR").unwrap());
    let _ = app::update(&mut state, Message::ToggleSection("server-advanced".into()));
    open(&mut state, Page::Network);
    assert!(shows(
        &state,
        "Server access code (inside your invite code)"
    ));
    assert!(shows(&state, "0K7Q-29XM-B4TR"));
    assert!(shows(&state, "Copy code"));
}

#[test]
fn the_host_invite_copies_the_custom_port_with_the_code() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    set_mode(&mut state, "host");
    state.server.host_code =
        Some(exmbo_launcher::core::room_code::RoomCode::parse("0K7Q-29XM-B4TR").unwrap());
    let _ = app::update(
        &mut state,
        Message::Set("public_ip".into(), "93.184.216.34".into()),
    );
    let _ = app::update(&mut state, Message::Set("server_port".into(), 31334.into()));
    open(&mut state, Page::Network);
    assert!(shows(&state, "31334"), "the custom port is shown");
    let sent = messages(&state, "Copy invite code");
    assert!(
        sent.iter().any(|message| matches!(
            message,
            Message::Server(server::ServerMessage::CopyInvite(text))
                if text == "4SXR-JFD2-S6P2-XQ3C-24KT:31334"
        )),
        "unexpected messages: {sent:?}"
    );
    // The copy is answered with the hosting state: no server here, so say that first.
    for message in sent {
        let _ = app::update(&mut state, message);
    }
    assert_eq!(state.status, "The server is not running. Start hosting first.");
}

#[test]
fn the_host_card_says_the_server_is_not_running() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    set_mode(&mut state, "host");
    open(&mut state, Page::Network);
    assert!(shows(&state, "The server is not running. Start hosting first."));
}

#[test]
fn an_internet_join_without_a_code_asks_before_joining() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    set_mode(&mut state, "join");
    let _ = app::update(
        &mut state,
        Message::Set("online_server".into(), "match.example:31333".into()),
    );
    open(&mut state, Page::Network);
    click(&mut state, "Join");
    // The Join button no longer pre-checks a code; it asks like any other manual join.
    assert!(matches!(
        state.modal.as_ref().map(|modal| &modal.kind),
        Some(ModalKind::YesNo { .. })
    ));
    assert!(state.store.text("room_code").is_empty());
    assert_eq!(state.store.text("online_mode"), "join");

    let _ = app::update(
        &mut state,
        Message::Set("room_code".into(), "abcdefghjklmnpqr".into()),
    );
    click(&mut state, "Join");
    assert!(matches!(
        state.modal.as_ref().map(|modal| &modal.kind),
        Some(ModalKind::YesNo { .. })
    ));
    let _ = app::update(&mut state, Message::InviteConfirmed);
    assert_eq!(state.store.text("room_code"), "ABCDEFGHJKLMNPQR");
    assert_eq!(state.store.text("online_mode"), "join");
}

#[test]
fn a_lan_join_needs_no_code() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    set_mode(&mut state, "join");
    let _ = app::update(
        &mut state,
        Message::Set("online_server".into(), "10.20.30.40:31333".into()),
    );
    open(&mut state, Page::Network);
    click(&mut state, "Join");
    assert!(matches!(
        state.modal.as_ref().map(|modal| &modal.kind),
        Some(ModalKind::YesNo { .. })
    ));
    let _ = app::update(&mut state, Message::InviteConfirmed);
    assert_eq!(state.store.text("online_mode"), "join");
    assert!(state.store.text("room_code").is_empty());
}

#[test]
fn cgnat_and_tailscale_joins_are_left_to_the_server() {
    for server in ["100.64.1.5:31333", "[fd7a:115c:a1e0::1]:31333"] {
        let dir = tempfile::tempdir().unwrap();
        let mut state = state(dir.path());
        set_mode(&mut state, "join");
        open(&mut state, Page::Network);
        let _ = app::update(
            &mut state,
            Message::Set("online_server".into(), server.into()),
        );
        click(&mut state, "Join");
        assert!(
            matches!(
                state.modal.as_ref().map(|modal| &modal.kind),
                Some(ModalKind::YesNo { .. })
            ),
            "{server} was refused"
        );
        assert!(state.store.text("room_code").is_empty());
        let _ = app::update(&mut state, Message::InviteConfirmed);
        assert_eq!(state.store.text("online_server"), server);
        assert!(state.store.text("room_code").is_empty());
    }
}

#[cfg(target_os = "linux")]
#[test]
fn closing_the_window_leaves_an_adopted_server_running() {
    use std::os::unix::fs::PermissionsExt;
    use std::os::unix::process::CommandExt;

    fn start_time(pid: u32) -> u64 {
        let stat = std::fs::read_to_string(format!("/proc/{pid}/stat")).unwrap();
        let rest = &stat[stat.rfind(')').unwrap() + 1..];
        rest.split_whitespace().nth(19).unwrap().parse().unwrap()
    }

    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    let expected = dir.path().join("gvnet-server");
    std::fs::copy("/bin/sleep", &expected).unwrap();
    std::fs::set_permissions(&expected, std::fs::Permissions::from_mode(0o700)).unwrap();
    let mut child = std::process::Command::new(&expected)
        .arg("30")
        .env("GVNET_LAUNCH_NONCE", "nonce")
        .process_group(0)
        .spawn()
        .unwrap();
    let pidfile = state
        .server
        .process
        .log_path
        .with_file_name("gvnet-server.pid");
    std::fs::create_dir_all(pidfile.parent().unwrap()).unwrap();
    std::fs::write(
        &pidfile,
        format!(
            "{}\nnonce\n{}\n{}\ntoken\n",
            child.id(),
            std::fs::canonicalize(&expected).unwrap().display(),
            start_time(child.id())
        ),
    )
    .unwrap();

    state.server.process.adopt(&expected);
    assert!(state.server.process.is_adopted());
    assert!(state.server.process.started_by_us);

    let task = app::update(
        &mut state,
        Message::CloseRequested(iced::window::Id::unique()),
    );
    assert_eq!(task.units(), 1, "the window closes");
    std::thread::sleep(std::time::Duration::from_millis(150));
    assert!(
        child.try_wait().unwrap().is_none(),
        "the adopted server must survive the window close"
    );
    assert!(
        pidfile.exists(),
        "the next run must be able to adopt it again"
    );

    let _ = child.kill();
    let _ = child.wait();
}

#[test]
fn a_code_invite_without_a_web_server_shows_info_and_changes_nothing() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    set_mode(&mut state, "code");
    open(&mut state, Page::Network);
    assert!(state.store.text("web_server").trim().is_empty());
    let _ = app::update(
        &mut state,
        Message::Server(server::ServerMessage::JoinEntered("abcd-efgh".into())),
    );
    click(&mut state, "Join");
    match state.modal.as_ref().map(|modal| &modal.kind) {
        Some(ModalKind::Info) => {}
        other => panic!("expected an info dialog, got {other:?}"),
    }
    assert!(state.pending_invite.is_none());
    assert_eq!(state.store.text("online_mode"), "code");
    assert!(state.store.text("room_code").is_empty());
    assert!(matches!(
        state.game,
        exmbo_launcher::ui::play::GameState::Idle
    ));
}

#[test]
fn a_code_mode_invite_link_uses_the_web_server() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    let _ = app::update(
        &mut state,
        Message::Set("online_mode".into(), "code".into()),
    );
    let _ = app::update(
        &mut state,
        Message::Set("online_server".into(), "stale.example:31333".into()),
    );
    let _ = app::update(
        &mut state,
        Message::Set("web_server".into(), "match.example:31333".into()),
    );
    assert_eq!(server::invite_server(&state), "match.example:31333");
    // Without a web server a code-mode invite link is unavailable, never loopback/stale.
    let _ = app::update(&mut state, Message::Set("web_server".into(), "".into()));
    assert_eq!(server::invite_server(&state), "");
}

#[test]
fn every_copied_invite_link_names_the_server() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    let _ = app::update(
        &mut state,
        Message::Set("online_mode".into(), "code".into()),
    );
    let _ = app::update(
        &mut state,
        Message::Set("web_server".into(), "match.example:31333".into()),
    );
    let _ = app::update(
        &mut state,
        Message::Set("web_join_url".into(), "https://match.example/join".into()),
    );
    let _ = app::update(
        &mut state,
        Message::Set("room_code".into(), "0BCDEFGHJKMN".into()),
    );
    open(&mut state, Page::Network);
    let copied = |state: &app::State| -> Vec<Message> {
        let mut ui = Simulator::with_size(
            Settings::default(),
            Size::new(1280.0, 4000.0),
            app::view(state),
        );
        ui.click("Copy invite link").expect("copy invite link");
        ui.into_messages().collect()
    };
    let sent = copied(&state);
    assert!(
        sent.iter().any(|message| matches!(
            message,
            Message::Server(server::ServerMessage::Copy(text))
                if text == "https://match.example/join/0BCD-EFGH-JKMN?server=match.example:31333"
        )),
        "unexpected messages: {sent:?}"
    );

    // Without the web join page the scheme link still names the server.
    let _ = app::update(&mut state, Message::Set("web_join_url".into(), "".into()));
    open(&mut state, Page::Network);
    let sent = copied(&state);
    assert!(
        sent.iter().any(|message| matches!(
            message,
            Message::Server(server::ServerMessage::Copy(text))
                if text == "exmbo://join/0BCD-EFGH-JKMN?server=match.example:31333"
        )),
        "unexpected messages: {sent:?}"
    );
}

#[test]
fn a_web_link_without_or_with_a_bad_server_is_refused() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    let _ = app::update(
        &mut state,
        Message::Set("online_mode".into(), "code".into()),
    );
    let _ = app::update(
        &mut state,
        Message::Set("web_server".into(), "fallback.example:31333".into()),
    );
    let _ = app::update(
        &mut state,
        Message::Set("online_server".into(), "old.example:31333".into()),
    );
    open(&mut state, Page::Network);
    for (input, expected) in [
        (
            "https://match.example/join/ABCD-EFGH",
            "This link doesn't say which server to join",
        ),
        (
            "https://match.example/join/ABCD-EFGH?server=bad host:31333",
            "invalid server address",
        ),
        (
            "https://match.example/join/ABCD-EFGH?server=",
            "invalid server address",
        ),
    ] {
        state.modal = None;
        let _ = app::update(
            &mut state,
            Message::Server(server::ServerMessage::JoinEntered(input.into())),
        );
        click(&mut state, "Join");
        let modal = state.modal.as_ref().expect("the link error");
        assert!(modal.text.contains(expected), "{input}: {}", modal.text);
        // No fallback to the recipient's web_server or the previous join host.
        assert_eq!(state.store.text("online_server"), "old.example:31333");
        assert_eq!(state.store.text("online_mode"), "code");
        assert!(state.store.text("room_code").is_empty());
    }
}

#[test]
fn an_invalid_invite_shows_an_error_and_changes_nothing() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    set_mode(&mut state, "code");
    open(&mut state, Page::Network);
    let before = state.store.text("online_server");
    let _ = app::update(
        &mut state,
        Message::Server(server::ServerMessage::JoinEntered(
            "javascript:alert(1)".into(),
        )),
    );
    click(&mut state, "Join");
    assert!(matches!(
        state.modal.as_ref().map(|modal| &modal.kind),
        Some(ModalKind::Error)
    ));
    assert_eq!(state.store.text("online_server"), before);
    assert_eq!(state.store.text("online_mode"), "code");
}

#[test]
fn home_connection_panel_shares_the_network_actions_and_profile() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    let _ = app::update(
        &mut state,
        Message::Set("player_name".into(), "WingDeck".into()),
    );
    set_mode(&mut state, "local");
    open(&mut state, Page::Home);
    for label in [
        "Connection",
        "Mode",
        "Find LAN servers at launch",
        "Find hosts",
        "Player name",
        "Start server",
        "Stop",
        "Restart",
    ] {
        assert!(shows(&state, label), "home missing {label:?}");
        assert!(
            shows_at(&state, label, Size::new(1280.0, 800.0)),
            "home at Deck size missing {label:?}"
        );
    }
    let env = exmbo_launcher::ui::play::launch_environment(&state);
    assert_eq!(env["EXMBO_PLAYER_NAME"], "WingDeck");

    // The same action labels come from the same shared helper on Network.
    open(&mut state, Page::Network);
    for label in ["Start server", "Stop", "Restart"] {
        assert!(shows(&state, label), "network missing {label:?}");
    }
}

#[test]
fn home_invite_code_joins_without_starting_a_server_or_the_game() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    set_mode(&mut state, "join");
    open(&mut state, Page::Home);
    let invite = encode_invite_code("0BCDEFGHJKMN", "93.184.216.34").unwrap();
    let _ = app::update(
        &mut state,
        Message::Server(server::ServerMessage::JoinEntered(invite)),
    );
    // A complete public invite is saved as soon as it is entered, so PLAY and the next start keep
    // the target without pressing "Use code" first.
    assert_eq!(state.store.text("online_mode"), "join");
    assert_eq!(state.store.text("room_code"), "0BCDEFGHJKMN");
    assert_eq!(state.store.text("online_server"), "93.184.216.34:31333");
    assert!(!state.server.process.started_by_us, "typing must not host");
    assert!(state.game.is_idle(), "typing must not start the game");

    click(&mut state, "Use code");
    assert!(state.modal.is_none(), "a public invite applies directly");
    assert_eq!(state.store.text("online_mode"), "join");
    assert_eq!(state.store.text("room_code"), "0BCDEFGHJKMN");
    assert_eq!(state.store.text("online_server"), "93.184.216.34:31333");
    assert!(!state.server.process.started_by_us, "the launcher did not host");
    assert!(state.game.is_idle(), "Use code never starts the game");
}

#[test]
fn home_invite_partial_or_lan_input_waits_for_an_explicit_action() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    set_mode(&mut state, "join");
    open(&mut state, Page::Home);

    // A partial invite is not an error while it is being typed and changes nothing.
    let _ = app::update(
        &mut state,
        Message::Server(server::ServerMessage::JoinEntered("B1CH-SR4J".into())),
    );
    assert!(state.modal.is_none());
    assert!(state.store.text("room_code").is_empty());
    assert!(state.store.text("online_server").is_empty());
    assert!(!state.server.process.started_by_us);
    assert!(state.game.is_idle());

    // A private compact invite still needs the LAN warning before anything is saved.
    let invite = "2V3B-KW4C-MX5E-0N00-GMF4"; // room 0BCDEFGHJKMN, 192.168.1.10
    let _ = app::update(
        &mut state,
        Message::Server(server::ServerMessage::JoinEntered(invite.into())),
    );
    assert!(state.modal.is_none(), "typing must not open the LAN question");
    assert!(state.store.text("room_code").is_empty());
    assert!(state.store.text("online_server").is_empty());

    click(&mut state, "Use code");
    let modal = state.modal.as_ref().expect("the LAN warning");
    assert!(modal.text.contains("192.168.1.10"), "{}", modal.text);
    assert!(state.store.text("room_code").is_empty());
    click(&mut state, "Yes");
    assert_eq!(state.store.text("room_code"), "0BCDEFGHJKMN");
    assert_eq!(state.store.text("online_server"), "192.168.1.10:31333");
    assert!(state.game.is_idle());
}

#[test]
fn typing_a_home_invite_saves_it_and_reopening_restores_the_field() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    set_mode(&mut state, "join");
    open(&mut state, Page::Home);
    let invite = encode_invite_code("0BCDEFGHJKMN", "93.184.216.34").unwrap();
    let mut ui = Simulator::with_size(
        Settings::default(),
        Size::new(1280.0, 800.0),
        app::view(&state),
    );
    ui.click(iced_test::selector::id(iced::widget::Id::from(
        server::HOME_INVITE_FIELD,
    )))
    .expect("the invite field");
    ui.typewrite(&invite);
    for message in ui.into_messages() {
        let _ = app::update(&mut state, message);
    }
    assert_eq!(state.store.text("room_code"), "0BCDEFGHJKMN");
    assert_eq!(state.store.text("online_server"), "93.184.216.34:31333");
    assert_eq!(state.store.text("online_mode"), "join");
    assert!(state.modal.is_none());
    assert!(!state.server.process.started_by_us);
    assert!(state.game.is_idle());

    // Closing the window persists the pending settings.
    let _ = app::update(
        &mut state,
        Message::CloseRequested(iced::window::Id::unique()),
    );
    assert!(state.modal.is_none());
    drop(state);

    // Reopening shows the saved invite again and PLAY points at the saved server and lobby.
    let reopened = common::state(dir.path());
    assert_eq!(reopened.store.text("online_mode"), "join");
    assert_eq!(reopened.store.text("room_code"), "0BCDEFGHJKMN");
    assert_eq!(reopened.store.text("online_server"), "93.184.216.34:31333");
    assert_eq!(reopened.server.join_input, invite);
    assert!(shows(&reopened, &invite), "the Home field shows the saved invite");
    let env = exmbo_launcher::ui::play::launch_environment(&reopened);
    assert_eq!(env["EXMBO_SHADNET_SERVER"], "93.184.216.34:31333");
    assert_eq!(env["EXMBO_SHADNET_TOKEN"], "0BCDEFGHJKMN");
}

#[test]
fn home_invite_enter_is_captured_and_applies_without_playing() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    set_mode(&mut state, "join");
    open(&mut state, Page::Home);
    // The 100 ms text-focus poll has not run: capture must not depend on that flag.
    assert!(!state.nav.text_focused);
    let invite = encode_invite_code("0BCDEFGHJKMN", "93.184.216.34").unwrap();
    let (statuses, messages) = enter_in_home_invite_field(&state, Some(&invite));
    assert_eq!(
        statuses.first(),
        Some(&iced::event::Status::Captured),
        "the focused field consumes Enter; keyboard::listen forwards only Ignored events"
    );
    assert!(
        messages
            .iter()
            .any(|message| matches!(message, Message::Server(server::ServerMessage::SubmitInvite))),
        "{messages:?}"
    );
    assert!(
        !messages.iter().any(|message| matches!(message, Message::Play)),
        "Enter in the invite field must never also press PLAY: {messages:?}"
    );
    for message in messages {
        let _ = app::update(&mut state, message);
    }
    assert_eq!(state.store.text("room_code"), "0BCDEFGHJKMN");
    assert_eq!(state.store.text("online_server"), "93.184.216.34:31333");
    assert_eq!(state.store.text("online_mode"), "join");
    assert!(!state.server.process.started_by_us);
    assert!(state.game.is_idle(), "Enter never starts the game");
}

#[test]
fn home_invite_empty_enter_is_captured_and_changes_nothing() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    set_mode(&mut state, "join");
    open(&mut state, Page::Home);
    let (statuses, messages) = enter_in_home_invite_field(&state, None);
    assert_eq!(statuses.first(), Some(&iced::event::Status::Captured));
    assert!(!messages.iter().any(|message| matches!(message, Message::Play)));
    for message in messages {
        let _ = app::update(&mut state, message);
    }
    let modal = state.modal.as_ref().expect("the missing-code error");
    assert!(matches!(&modal.kind, ModalKind::Error), "{:?}", modal.kind);
    assert_eq!(modal.text, "Enter an invite code first.");
    assert!(state.store.text("online_server").is_empty());
    assert!(state.store.text("room_code").is_empty());
    assert!(!state.server.process.started_by_us);
    assert!(state.game.is_idle());
}

#[test]
fn home_invite_field_matches_the_join_prompt_placeholder() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    set_mode(&mut state, "join");
    open(&mut state, Page::Home);
    let placeholder = exmbo_launcher::core::invite::INVITE_PLACEHOLDER;
    assert!(shows(&state, placeholder), "the Home field placeholder");
    assert!(
        shows(&state, "Invite code (20 characters)"),
        "the prompt caption"
    );
    assert!(
        shows(&state, "or an A- address code"),
        "the address-code note"
    );
    assert!(
        !shows(&state, "20-character invite code or A- address code"),
        "the cut-off long hint is gone"
    );
    // The pop-up reads the same constant, so the two boxes cannot drift. Type into the Home
    // field first so only the pop-up can match the mask.
    state.server.join_input = "ABCD".into();
    let _ = server::open_join_prompt(&mut state, false);
    assert!(shows(&state, placeholder), "the prompt placeholder");
}

#[test]
fn switching_to_join_focuses_the_home_invite_field_not_host() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    set_mode(&mut state, "off");
    assert_eq!(widget_ops(&mut state, "online_mode", "join"), 1);
    assert_eq!(state.store.text("online_mode"), "join");

    let mut host = common::state(dir.path());
    set_mode(&mut host, "off");
    assert_eq!(widget_ops(&mut host, "online_mode", "host"), 0);
    assert_eq!(host.store.text("online_mode"), "host");
}

#[test]
fn home_enter_without_a_focused_field_keeps_the_play_shortcut() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    set_mode(&mut state, "join");
    open(&mut state, Page::Home);
    let mut ui = Simulator::with_size(
        Settings::default(),
        Size::new(1280.0, 800.0),
        app::view(&state),
    );
    let statuses = ui.simulate(iced_test::simulator::tap_key(
        Key::Named(Named::Enter),
        None,
    ));
    assert_eq!(
        statuses.first(),
        Some(&iced::event::Status::Ignored),
        "with no field focused the global shortcut still sees Enter"
    );
    assert!(matches!(
        app::key_message(&state, &Key::Named(Named::Enter)),
        Some(Message::Play)
    ));
}

#[test]
fn home_invite_field_is_the_network_join_input() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    set_mode(&mut state, "join");
    open(&mut state, Page::Home);
    let invite = encode_invite_code("0BCDEFGHJKMN", "93.184.216.34").unwrap();
    let mut ui = Simulator::with_size(
        Settings::default(),
        Size::new(1280.0, 800.0),
        app::view(&state),
    );
    ui.click(iced_test::selector::id(iced::widget::Id::from(
        server::HOME_INVITE_FIELD,
    )))
    .expect("the invite field");
    ui.typewrite(&invite);
    for message in ui.into_messages() {
        let _ = app::update(&mut state, message);
    }
    assert_eq!(state.server.join_input, invite, "typed into the Home field");
    // The legacy Network "Join with code" field reads the same value; there is one input state.
    set_mode(&mut state, "code");
    open(&mut state, Page::Network);
    assert!(
        shows(&state, &invite),
        "the Network Join with code field shows the Home value"
    );
}

#[test]
fn home_invite_replaces_a_previously_picked_discovered_host() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    seed_discovered_hosts(&mut state, 1);
    set_mode(&mut state, "join");
    open(&mut state, Page::Home);
    // The precondition comes from the existing picker callback, not a direct state write.
    let _ = app::update(
        &mut state,
        Message::Server(server::ServerMessage::SelectJoinHost(
            "127.0.0.1:31333".into(),
        )),
    );
    assert!(
        state.server.join_choice.is_some(),
        "the picker set the discovered host"
    );
    let invite = encode_invite_code("0BCDEFGHJKMN", "93.184.216.34").unwrap();
    let _ = app::update(
        &mut state,
        Message::Server(server::ServerMessage::JoinEntered(invite)),
    );
    click(&mut state, "Use code");
    assert!(
        state.server.join_choice.is_none(),
        "the entered invite is the target, not the old pick"
    );
    assert_eq!(state.store.text("online_server"), "93.184.216.34:31333");
    assert_eq!(state.store.text("online_mode"), "join");
    assert!(state.game.is_idle());
}

#[test]
fn home_invite_address_code_asks_the_lan_question_then_joins() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    set_mode(&mut state, "join");
    open(&mut state, Page::Home);
    let code = encode_address("192.168.1.10", 31333).unwrap();
    let _ = app::update(
        &mut state,
        Message::Server(server::ServerMessage::JoinEntered(code)),
    );
    click(&mut state, "Use code");
    let modal = state.modal.as_ref().expect("the LAN warning");
    assert!(
        modal
            .text
            .contains("This invite points to a local network address (192.168.1.10)."),
        "{}",
        modal.text
    );
    // Nothing is written before Yes.
    assert!(state.store.text("online_server").is_empty());
    assert!(state.store.text("room_code").is_empty());
    assert!(!state.server.process.started_by_us);
    assert!(state.game.is_idle());
    click(&mut state, "Yes");
    assert_eq!(state.store.text("online_server"), "192.168.1.10:31333");
    assert_eq!(state.store.text("online_mode"), "join");
    assert!(
        state.store.text("room_code").is_empty(),
        "an address code has no token"
    );
    assert!(!state.server.process.started_by_us);
    assert!(state.game.is_idle());
}

#[test]
fn home_invite_a_code_enter_is_captured_and_warns_first() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    set_mode(&mut state, "join");
    open(&mut state, Page::Home);
    let code = encode_address("192.168.1.10", 31333).unwrap();
    let (statuses, messages) = enter_in_home_invite_field(&state, Some(&code));
    assert_eq!(statuses.first(), Some(&iced::event::Status::Captured));
    assert!(!messages.iter().any(|message| matches!(message, Message::Play)));
    for message in messages {
        let _ = app::update(&mut state, message);
    }
    let modal = state.modal.as_ref().expect("the LAN warning");
    assert!(
        modal
            .text
            .contains("This invite points to a local network address (192.168.1.10)."),
        "{}",
        modal.text
    );
    // Nothing is applied and no game starts before Yes.
    assert!(state.store.text("online_server").is_empty());
    assert!(state.store.text("room_code").is_empty());
    assert!(!state.server.process.started_by_us);
    assert!(state.game.is_idle());
}

#[test]
fn home_invite_accepts_a_spaced_20_character_invite() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    set_mode(&mut state, "join");
    open(&mut state, Page::Home);
    let invite = encode_invite_code("0BCDEFGHJKMN", "93.184.216.34").unwrap();
    // The existing compact parser drops spaces and dashes and an RVX label; only the outer
    // trim is added by the Home handler.
    let pasted = format!("  rvx {}  ", invite.replace('-', " ").to_ascii_lowercase());
    let _ = app::update(
        &mut state,
        Message::Server(server::ServerMessage::JoinEntered(pasted)),
    );
    click(&mut state, "Use code");
    assert_eq!(state.store.text("room_code"), "0BCDEFGHJKMN");
    assert_eq!(state.store.text("online_server"), "93.184.216.34:31333");
    assert_eq!(state.store.text("online_mode"), "join");
    assert!(!state.server.process.started_by_us);
    assert!(state.game.is_idle());
}

#[test]
fn home_invite_a_address_allows_outer_whitespace() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    set_mode(&mut state, "join");
    open(&mut state, Page::Home);
    let code = encode_address("93.184.216.34", 31333).unwrap();
    let _ = app::update(
        &mut state,
        Message::Server(server::ServerMessage::JoinEntered(format!("  {code}  "))),
    );
    click(&mut state, "Use code");
    assert!(state.modal.is_none(), "a public address applies directly");
    assert_eq!(state.store.text("online_server"), "93.184.216.34:31333");
    assert_eq!(state.store.text("online_mode"), "join");
    assert!(state.store.text("room_code").is_empty());
}

#[test]
fn home_invite_a_address_with_internal_whitespace_is_refused() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    let _ = app::update(&mut state, Message::Set("online_server".into(), "".into()));
    set_mode(&mut state, "join");
    open(&mut state, Page::Home);
    let code = encode_address("93.184.216.34", 31333).unwrap();
    // The existing `decode_address` is strict inside (10 payload characters): no parser change
    // is made for this feature, so the refusal is named and changes nothing.
    let mut spaced = code;
    spaced.insert(7, ' ');
    let _ = app::update(
        &mut state,
        Message::Server(server::ServerMessage::JoinEntered(spaced)),
    );
    click(&mut state, "Use code");
    let modal = state.modal.as_ref().expect("the address-code error");
    assert!(matches!(&modal.kind, ModalKind::Error), "{:?}", modal.kind);
    assert!(modal.text.contains("invalid address code"), "{}", modal.text);
    assert!(state.store.text("online_server").is_empty());
    assert!(state.store.text("room_code").is_empty());
    assert_eq!(state.store.text("online_mode"), "join");
    assert!(!state.server.process.started_by_us);
    assert!(state.game.is_idle());
}

#[test]
fn home_invite_coded_private_invite_warns_without_showing_the_room_code() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    set_mode(&mut state, "join");
    open(&mut state, Page::Home);
    let invite = "2V3B-KW4C-MX5E-0N00-GMF4"; // golden: room 0BCDEFGHJKMN, 192.168.1.10
    let _ = app::update(
        &mut state,
        Message::Server(server::ServerMessage::JoinEntered(invite.into())),
    );
    click(&mut state, "Use code");
    let modal = state.modal.as_ref().expect("the LAN warning");
    assert!(
        modal
            .text
            .contains("This invite points to a local network address (192.168.1.10)."),
        "{}",
        modal.text
    );
    // The same wording as a plain LAN host: never the lobby code on screen.
    assert!(
        !modal.text.contains("0BCD-EFGH-JKMN") && !modal.text.contains("0BCDEFGHJKMN"),
        "the LAN question shows the room code: {}",
        modal.text
    );
    assert!(state.store.text("room_code").is_empty());
    assert_eq!(state.store.text("online_mode"), "join");
    click(&mut state, "Yes");
    assert_eq!(state.store.text("room_code"), "0BCDEFGHJKMN");
    assert_eq!(state.store.text("online_server"), "192.168.1.10:31333");
    assert_eq!(state.store.text("online_mode"), "join");
}

#[test]
fn home_invite_keeps_an_owned_host_server_manageable() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    set_mode(&mut state, "host");
    // Models a server this launcher started; tests never start a process.
    state.server.process.started_by_us = true;
    open(&mut state, Page::Home);
    // The existing mode handler and the existing strip are the policy: no silent stop, no
    // second server; the player can still press Stop/Restart.
    set_mode(&mut state, "join");
    assert!(shows(&state, "Local server running (launcher-managed)."));
    assert!(shows(&state, "Stop"));
    assert!(shows(&state, "Restart"));
    let invite = encode_invite_code("0BCDEFGHJKMN", "93.184.216.34").unwrap();
    let _ = app::update(
        &mut state,
        Message::Server(server::ServerMessage::JoinEntered(invite)),
    );
    click(&mut state, "Use code");
    assert_eq!(state.store.text("online_mode"), "join");
    assert!(
        state.server.process.started_by_us,
        "the owned server is left for the player's manual Stop"
    );
    assert!(state.game.is_idle());
}

#[test]
fn home_invite_missing_or_invalid_changes_nothing() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    let _ = app::update(&mut state, Message::Set("online_server".into(), "".into()));
    let _ = app::update(&mut state, Message::Set("web_server".into(), "".into()));
    let _ = app::update(&mut state, Message::Set("room_code".into(), "".into()));
    set_mode(&mut state, "join");
    open(&mut state, Page::Home);

    click(&mut state, "Use code");
    let modal = state.modal.as_ref().expect("the missing-code error");
    assert!(
        matches!(&modal.kind, ModalKind::Error),
        "{:?}",
        modal.kind
    );
    assert_eq!(modal.text, "Enter an invite code first.");

    for (text, expected) in [
        ("not a code!", "invalid room code"),
        // A valid 8-character room code for the existing parser; the refusal here is the missing
        // server target, not an invalid code (unit test pins that distinction).
        ("ABCD-EFGH", "No public server configured"),
    ] {
        state.modal = None;
        let _ = app::update(
            &mut state,
            Message::Server(server::ServerMessage::JoinEntered(text.into())),
        );
        click(&mut state, "Use code");
        let modal = state.modal.as_ref().expect("the named error");
        assert!(
            matches!(&modal.kind, ModalKind::Error),
            "{text}: {:?}",
            modal.kind
        );
        assert!(modal.text.contains(expected), "{text}: {}", modal.text);
        // A refused code never writes a target and never hosts.
        assert_eq!(state.store.text("online_mode"), "join");
        assert!(state.store.text("online_server").is_empty());
        assert!(state.store.text("room_code").is_empty());
        assert!(!state.server.process.started_by_us);
        assert!(state.game.is_idle());
    }
}

#[test]
fn home_invite_entry_fits_the_deck_card_below_player_name() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    set_mode(&mut state, "join");
    open(&mut state, Page::Home);
    let size = Size::new(1280.0, 800.0);
    assert!(shows(&state, "Enter invite code"));
    assert!(shows(&state, "Use code"));
    assert_visible_inside(
        &state,
        size,
        &["Player name", "Enter invite code", "Use code"],
    );
    let player = bounds_at(&state, "Player name", size);
    let invite = bounds_at(&state, "Enter invite code", size);
    assert!(
        invite.y > player.y,
        "the invite row must be below Player name: {player:?} vs {invite:?}"
    );
}

#[test]
fn home_off_keeps_discovery_but_has_no_server_actions() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    set_mode(&mut state, "off");
    open(&mut state, Page::Home);
    assert!(shows(&state, "Find LAN servers at launch"));
    assert!(shows(&state, "Find hosts"));
    assert!(!shows(&state, "Start server"));
    assert!(shows_at(&state, "Connection", Size::new(1280.0, 800.0)));
}

#[test]
fn home_unknown_join_state_is_not_reported_as_connected() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    set_mode(&mut state, "join");
    let _ = app::update(
        &mut state,
        Message::Set("online_server".into(), "192.0.2.10:31333".into()),
    );
    open(&mut state, Page::Home);
    assert!(
        shows(&state, "Checking") || shows(&state, "Unreachable"),
        "unknown reachability must be Checking or Unreachable"
    );
    assert!(!shows(&state, "Connected"));
}

#[test]
fn home_connection_card_is_lower_left_and_needs_no_scroll_area() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    let _ = app::update(
        &mut state,
        Message::Set("player_name".into(), "WingDeck".into()),
    );
    let _ = app::update(
        &mut state,
        Message::Set("online_server".into(), "192.0.2.10:31333".into()),
    );

    for (mode, extra) in [
        ("off", &["Online play off"][..]),
        ("local", &["Start server", "Stop", "Restart"][..]),
        ("host", &["Start server", "Stop", "Restart"][..]),
        ("join", &["Join server"][..]),
        ("code", &["Room-code server"][..]),
        ("shadnet", &["shadNet"][..]),
    ] {
        set_mode(&mut state, mode);
        open(&mut state, Page::Home);
        let mut labels = vec![
            "Connection",
            "LAN discovery",
            "Find LAN servers at launch",
            "Find hosts",
            "Mode",
            "Player name",
        ];
        if mode != "off" {
            labels.push("P2P UDP 3658");
        }
        labels.extend_from_slice(extra);

        // 800 is the Deck's full client; 760 leaves room for the window bar users see. The
        // larger windows are the desktop 1080p/1440p cases the layout must also survive.
        for size in [
            Size::new(1280.0, 800.0),
            Size::new(1280.0, 760.0),
            Size::new(1920.0, 1080.0),
            Size::new(2560.0, 1440.0),
        ] {
            state.window_size = size;
            assert_visible_inside(&state, size, &labels);

            let panel = id_bounds(&state, server::HOME_PANEL_ID, size);
            assert!(
                panel.x < size.width * 0.5,
                "{mode} card is not in the left half at {size:?}: {panel:?}"
            );
            assert!(
                panel.y > size.height * 0.3,
                "{mode} card is not in the lower-left space at {size:?}: {panel:?}"
            );
            let nav_top = size.height - app::BAR_HEIGHT;
            assert!(
                panel.y + panel.height <= nav_top,
                "{mode} card covers the navigation bar at {size:?}: {panel:?}"
            );
            let gap = nav_top - (panel.y + panel.height);
            assert!(
                (gap - 26.0).abs() <= 1.5,
                "{mode} card margin above navigation is {gap} at {size:?}, want 26"
            );
            let discovery = bounds_at(&state, "LAN discovery", size);
            let mode_row = bounds_at(&state, "Mode", size);
            assert!(
                discovery.y < mode_row.y,
                "{mode} LAN discovery is not above Mode at {size:?}: {discovery:?} then {mode_row:?}"
            );
            let play = bounds_at(&state, "PLAY", size);
            assert!(
                play.x > size.width * 0.5 && play.y > size.height * 0.5,
                "{mode} PLAY is not restored to the lower-right at {size:?}: {play:?}"
            );
            assert_eq!(
                home_scroll_areas(&state, size),
                0,
                "{mode} Home must have no scroll area at {size:?}"
            );
        }
    }
}

#[test]
fn home_card_fits_at_auto_scale_on_1080p_and_1440p() {
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    let _ = app::update(
        &mut state,
        Message::Set("player_name".into(), "WingDeck".into()),
    );
    set_mode(&mut state, "host");
    open(&mut state, Page::Home);

    // Auto takes the desktop's zoom unless 1280 × 800 would not fit in 90 % of the monitor. The
    // window's logical size is then the monitor's pixels divided by that zoom, so this is the
    // layout Auto actually draws at 1080p/1440p.
    for (desktop_scale, monitor) in [
        (1.0, Size::new(1920.0, 1080.0)),
        (1.5, Size::new(1920.0, 1080.0)),
        (1.5, Size::new(2560.0, 1440.0)),
    ] {
        let zoom = theme::zoom("auto", desktop_scale, Some(monitor));
        let size = Size::new(monitor.width / zoom, monitor.height / zoom);
        state.window_size = size;
        assert_visible_inside(
            &state,
            size,
            &[
                "Connection",
                "LAN discovery",
                "Find LAN servers at launch",
                "Mode",
                "Player name",
                "Start server",
                "P2P UDP 3658",
            ],
        );
        assert_eq!(
            home_scroll_areas(&state, size),
            0,
            "Home must have no scroll area at Auto zoom {zoom} ({size:?})"
        );
        let panel = id_bounds(&state, server::HOME_PANEL_ID, size);
        assert!(
            panel.x < size.width * 0.5 && panel.y > size.height * 0.3,
            "card is not in the lower-left space at Auto zoom {zoom} ({size:?}): {panel:?}"
        );
        assert!(
            panel.y + panel.height <= size.height - app::BAR_HEIGHT,
            "card covers the navigation bar at Auto zoom {zoom} ({size:?}): {panel:?}"
        );
        let play = bounds_at(&state, "PLAY", size);
        assert!(
            play.x > size.width * 0.5 && play.y > size.height * 0.5,
            "PLAY is not in the lower-right at Auto zoom {zoom} ({size:?}): {play:?}"
        );
    }
}

#[test]
fn home_long_host_and_join_status_wrap_inside_the_card() {
    const LONG_HOST: &str =
        "Gundam Extreme Versus Maxi Boost ON LAN Cabinet Alpha With A Long Name";
    const LONG_JOIN: &str = "gundam-maxiboost-lan-host-with-a-long-name.example.net:31333";
    let dir = tempfile::tempdir().unwrap();
    let mut state = state(dir.path());
    let _ = app::update(
        &mut state,
        Message::Set("player_name".into(), "WingDeck".into()),
    );

    set_mode(&mut state, "host");
    let _ = app::update(
        &mut state,
        Message::Set("server_name".into(), LONG_HOST.into()),
    );
    open(&mut state, Page::Home);
    for size in [
        Size::new(1280.0, 800.0),
        Size::new(1280.0, 760.0),
        Size::new(1920.0, 1080.0),
        Size::new(2560.0, 1440.0),
    ] {
        state.window_size = size;
        assert_visible_inside(&state, size, &[LONG_HOST, "Start server", "P2P UDP 3658"]);
        let host = bounds_at(&state, LONG_HOST, size);
        assert!(
            host.x + host.width <= 560.0,
            "long host escapes the card at {size:?}: {host:?}"
        );
    }

    set_mode(&mut state, "join");
    let _ = app::update(
        &mut state,
        Message::Set("online_server".into(), LONG_JOIN.into()),
    );
    open(&mut state, Page::Home);
    for size in [
        Size::new(1280.0, 800.0),
        Size::new(1280.0, 760.0),
        Size::new(1920.0, 1080.0),
        Size::new(2560.0, 1440.0),
    ] {
        state.window_size = size;
        assert_visible_inside(&state, size, &[LONG_JOIN, "P2P UDP 3658"]);
        let join = bounds_at(&state, LONG_JOIN, size);
        assert!(
            join.x + join.width <= 560.0,
            "long join status escapes the card at {size:?}: {join:?}"
        );
    }
}
