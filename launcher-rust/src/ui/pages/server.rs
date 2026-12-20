//! Network page: the online mode, the supervised gvnet-server, LAN hosts, room codes and shadNet.

use iced::time::Instant;
use iced::widget::text::Span;
use iced::widget::{button, column, container, rich_text, span, text, text_input};
use iced::{Color, Element, Fill, Font};

use crate::core::i18n::{tr, tr_fmt};
use crate::core::invite::{
    decode_invite_code, discovered_invite, encode_address, encode_invite_code, format_code,
    format_code_entry, invite_link, is_public_ipv4, looks_like_invite_code, normalize_code,
    parse_invite, server_host, Invite, INVITE_DEFAULT_PORT, INVITE_LABEL, INVITE_PLACEHOLDER,
};
use crate::core::options::ONLINE_MODES;
use crate::core::server::{select_auto_host, AutoHosts, Check, StartupDiscovery};
use crate::ui::app::{Message, State};
use crate::ui::pages::Page;
use crate::ui::theme::{self, palette, HEADING_SMALL};
use crate::ui::widgets::modal::{ModalKind, PROMPT_FIELD};
use crate::ui::widgets::row::actions;
use crate::ui::widgets::{checkbox, row, section, section_fold, select, Modal};

/// What a click or a field on the Network page asks for.
#[derive(Debug, Clone)]
pub enum ServerMessage {
    Start,
    Stop,
    Restart,
    RefreshLog,
    Discover,
    /// Remember this discovered host as the Join target for this session.
    SelectJoinHost(String),
    GenerateCode,
    Copy(String),
    /// Copy the Host mode invite code and explain the router state in the toast.
    CopyInvite(String),
    JoinEntered(String),
    Join,
    JoinInvite(String),
    /// Join the address and optional code typed in the Join card.
    JoinHost,
    /// The Home card's "Use code": parse and apply the invite text without starting PLAY.
    SubmitInvite,
    /// Open the room-code pop-up without starting PLAY.
    ChangeRoomCode,
    /// The masked field was clicked: show it and focus it.
    FocusRoomCode,
    /// Ask the widget whether the room-code field still has the focus.
    PollRoomCodeFocus,
    RoomCodeFocusChanged(bool),
    /// The pop-up's OK: fill the Join settings from its text.
    JoinEntryConfirmed,
    /// The pop-up's OK, then PLAY with the code that was entered.
    JoinEntryConfirmedPlay,
    /// Yes to the LAN warning: apply the entry that named a private address.
    JoinEntryLanConfirmed(JoinEntry, bool),
    /// PLAY chose this discovered host in the chooser.
    PlayWithDiscovered(String),
    /// Show or hide the Host mode code.
    RevealHostCode,
    /// Copy the Host mode code (grouped) to the clipboard.
    CopyHostCode,
    /// Ask before rotating the Host mode code.
    RegenerateHostCode,
    /// The dialog's Yes: rotate the code and restart the server.
    RegenerateHostCodeConfirmed,
}

fn action<'a>(label: &str, message: Message) -> Element<'a, Message> {
    action_maybe(label, Some(message))
}

/// A button that is disabled (grey, no press) when there is no message for it.
fn action_maybe<'a>(label: &str, message: Option<Message>) -> Element<'a, Message> {
    let button = button(text(label.to_string()).size(13))
        .padding([6, 12])
        .style(theme::button_flat);
    match message {
        Some(message) => button.on_press(message).into(),
        None => button.into(),
    }
}

fn field<'a>(placeholder: &str, value: String, key: &'static str) -> Element<'a, Message> {
    text_input(placeholder, &value)
        .id(iced::widget::Id::from(format!("text:{key}")))
        .on_input(move |text| Message::Set(key.into(), text.into()))
        .padding([6, 10])
        .width(Fill)
        .style(theme::text_input_dark)
        .into()
}

/// The Join page's room-code field: the label is needed by the focus poll.
pub const ROOM_CODE_FIELD: &str = "join-room-code-field";

/// The Home card's invite field. It shows the same `join_input` value as the Network page's
/// "Join with code" field; the id is for the headless input tests and the focus order.
pub const HOME_INVITE_FIELD: &str = "text:home_invite";

/// What the room-code pop-up fills in. P2 extends the parser, not the callers: a field that is
/// empty/`None` is left as it was.
#[derive(Clone, PartialEq, Eq, Default)]
pub struct JoinEntry {
    pub room_code: String,
    pub online_server: Option<String>,
    /// The port to use with an invite's address; `None` leaves a link/address as typed.
    pub port: Option<u16>,
    /// True when the entry names a private/reserved address and needs the LAN warning.
    pub lan_only: bool,
}

impl std::fmt::Debug for JoinEntry {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        // The room code is a lobby secret; a stray `dbg!` or debug log must not print it.
        f.debug_struct("JoinEntry")
            .field(
                "room_code",
                &if self.room_code.is_empty() {
                    ""
                } else {
                    "<redacted>"
                },
            )
            .field("online_server", &self.online_server)
            .field("port", &self.port)
            .field("lan_only", &self.lan_only)
            .finish()
    }
}

/// The pop-up's one input handler: a bare/gapped room code, a 20-character compact invite, an
/// `A-` address code, an `exmbo://join/...` invite or an `https://.../join/...` link becomes the
/// Join settings it should fill. P2 accepts more invite forms here and nowhere else. An invite
/// leaves the port to the pop-up (default 31333 or the Custom port field).
pub fn join_entry(text: &str) -> Result<JoinEntry, String> {
    if looks_like_invite_code(text) {
        let invite = decode_invite_code(text)?;
        return Ok(JoinEntry {
            room_code: invite.room,
            online_server: Some(invite.ip.to_string()),
            port: Some(crate::core::invite::INVITE_DEFAULT_PORT),
            lan_only: invite.lan_only,
        });
    }
    let invite = parse_invite(text)?;
    Ok(JoinEntry {
        room_code: invite.code.unwrap_or_default(),
        online_server: invite.server,
        port: None,
        lan_only: invite.lan_only,
    })
}

/// A complete room code (12-character short or old 16-character) becomes a mask.
fn room_code_complete(state: &State) -> bool {
    crate::core::room_code::RoomCode::parse(&state.store.text("room_code")).is_ok()
}

/// Whether the Join page should poll the room-code field for a focus change.
pub fn room_code_focus_needed(state: &State) -> bool {
    // Only the code-mode page still renders the inline room-code field; Join uses the pop-up.
    state.store.text("online_mode") == "code" && room_code_complete(state)
}

/// No room code, or one that normalisation rejects.
pub fn room_code_missing(state: &State) -> bool {
    normalize_code(&state.store.text("room_code")).map_or(true, |code| code.is_empty())
}

/// Opens the small room-code dialog and focuses its field, which opens the Steam keyboard.
pub fn open_join_prompt(state: &mut State, play: bool) -> iced::Task<Message> {
    let current = format_code_entry(&state.store.text("room_code"));
    let ok = Message::Server(if play {
        ServerMessage::JoinEntryConfirmedPlay
    } else {
        ServerMessage::JoinEntryConfirmed
    });
    let mut modal = Modal::prompt(
        tr(&state.lang, "Enter the host's invite code"),
        INVITE_PLACEHOLDER,
        ok,
    );
    if let Modal {
        kind: ModalKind::Prompt { value, .. },
        ..
    } = &mut modal
    {
        *value = current;
    }
    state.modal = Some(modal);
    iced::widget::operation::focus(PROMPT_FIELD)
}

/// Reads the prompt, fills the Join settings it names and, for a PLAY prompt, continues PLAY.
fn confirm_join_entry(state: &mut State, play: bool) -> iced::Task<Message> {
    let text = state
        .modal
        .as_ref()
        .and_then(Modal::prompt_value)
        .unwrap_or_default()
        .to_string();
    let (custom_port, port_text) = state
        .modal
        .as_ref()
        .and_then(Modal::prompt_port)
        .map(|(custom, port)| (custom, port.to_string()))
        .unwrap_or((false, String::new()));
    let selected_port = if custom_port {
        match crate::core::invite::parse_port(&port_text) {
            Some(port) => port,
            None => {
                state.modal = Some(Modal::error(tr(
                    &state.lang,
                    "Enter a port from 1 to 65535.",
                )));
                return iced::Task::none();
            }
        }
    } else {
        crate::core::invite::INVITE_DEFAULT_PORT
    };
    let mut entry = match join_entry(&text) {
        Ok(entry) => entry,
        Err(error) => {
            state.modal = Some(Modal::error(tr(&state.lang, &error)));
            return iced::Task::none();
        }
    };
    if entry.port.is_some() {
        if let Some(host) = entry.online_server.take() {
            entry.online_server = Some(crate::core::invite::server_with_port(&host, selected_port));
        }
    }
    if entry.lan_only {
        // A private address needs an explicit warning before anything is written or started.
        let invite = Invite {
            raw: text.clone(),
            code: (!entry.room_code.is_empty()).then(|| entry.room_code.clone()),
            server: entry.online_server.clone(),
            address_code: false,
            lan_only: true,
        };
        let question = match invite_question(state, &invite) {
            Ok(question) => question,
            Err(message) => {
                state.modal = Some(Modal::error(message));
                return iced::Task::none();
            }
        };
        state.modal = Some(Modal::ask(
            question,
            Message::Server(ServerMessage::JoinEntryLanConfirmed(entry, play)),
            Message::Modal(crate::ui::widgets::modal::ModalMessage::Dismiss),
        ));
        return iced::Task::none();
    }
    apply_join_entry(state, entry, play)
}

/// Writes a confirmed room-code prompt entry into the Join settings (and continues PLAY).
fn apply_join_entry(state: &mut State, entry: JoinEntry, play: bool) -> iced::Task<Message> {
    state.modal = None;
    // The invite is the explicit intent; a Home picker selection from before it is gone (same
    // rule as `confirm_invite`), so the entered target cannot be overridden by a discovered host.
    state.server.join_choice = None;
    let mut changed = false;
    if !entry.room_code.is_empty() {
        changed |= state.store.set("room_code", entry.room_code.clone().into());
    } else if entry.online_server.is_some() {
        // An address invite carries no lobby token: a stale code from another host must not
        // follow the player to the server it names.
        changed |= state.store.set("room_code", "".into());
    }
    let mut server = entry.online_server;
    if server.is_none() && state.store.text("online_server").trim().is_empty() {
        // A code from an old Room-code invite still names the public host that used to be
        // configured; keep that address rather than silently dropping it.
        let web = state.store.text("web_server");
        if !web.trim().is_empty() {
            server = Some(web.trim().to_string());
        }
    }
    if let Some(server) = server {
        changed |= state.store.set("online_server", server.into());
    }
    changed |= state.store.set("online_mode", "join".into());
    if changed {
        crate::ui::app::cancel_pending_play(state);
        state.server.refresh_host_code(&state.store);
    }
    if play && !room_code_missing(state) {
        return iced::Task::done(Message::Play);
    }
    iced::Task::none()
}

/// The Home card's invite field. Typing stores the text in the one shared `join_input` value; a
/// complete public invite is also applied immediately so PLAY and a later reopening keep it.
/// Incomplete text, LAN addresses (which need the warning question) and invalid text wait for
/// the button or Enter; no parse error, probe, server action or game start happens while typing.
///
/// It matches the room-code pop-up: the same masked placeholder and the same caption (one
/// constant, one i18n key), with the address-code note on a second line so it fits the narrow
/// card.
fn home_invite_row<'a>(state: &State) -> Element<'a, Message> {
    let lang = state.lang.as_str();
    let field = row(
        state.rtl,
        &tr(lang, "Enter invite code"),
        text_input(INVITE_PLACEHOLDER, &state.server.join_input)
            .id(HOME_INVITE_FIELD)
            .on_input(|text| Message::Server(ServerMessage::JoinEntered(text)))
            // `on_submit` is what makes iced's text input consume (capture) Enter. The app's
            // `keyboard::listen` subscription forwards only ignored events, so the Home Enter→PLAY
            // shortcut cannot also fire while this field is focused; the test asserts the capture.
            .on_submit(Message::Server(ServerMessage::SubmitInvite))
            .padding([6, 10])
            .width(Fill)
            .style(theme::text_input_dark)
            .into(),
        None,
    );
    column![
        field,
        text(tr(lang, "Invite code (20 characters)"))
            .size(12)
            .color(palette::MUTED),
        text(tr(lang, "or an A- address code"))
            .size(12)
            .color(palette::MUTED),
    ]
    .spacing(2)
    .into()
}

/// The focus op for a deliberate switch to Join: puts the cursor in the Home invite field and
/// opens the on-screen keyboard for pad/Deck players. It is never issued at start or page load.
pub fn focus_home_invite() -> iced::Task<Message> {
    iced::widget::operation::focus(HOME_INVITE_FIELD)
}

/// Saves a complete public invite as soon as it is typed or pasted into the Home field, so the
/// next PLAY or reopening uses it without a separate button press. Incomplete entries, LAN
/// addresses and invalid codes are left for "Use code" or Enter, which keep their warnings and
/// error messages. It never starts or stops a server and never launches the game.
fn auto_apply_home_invite(state: &mut State) {
    let text = state.server.join_input.trim().to_string();
    let Ok(mut entry) = join_entry(&text) else {
        return;
    };
    if entry.lan_only || entry.online_server.is_none() {
        return;
    }
    // A compact invite has no port; it uses the same default as the explicit submit.
    if entry.port.is_some() {
        if let Some(host) = entry.online_server.take() {
            entry.online_server =
                Some(crate::core::invite::server_with_port(&host, INVITE_DEFAULT_PORT));
        }
    }
    let _ = apply_join_entry(state, entry, false);
}

/// The Home card's "Use code": parse and validate the shared invite text, ask the LAN question for
/// a private address, then write it through the same application the room-code prompt uses. It
/// never starts or stops a server and never launches the game; PLAY stays the player's own action.
fn submit_home_invite(state: &mut State) -> iced::Task<Message> {
    let text = state.server.join_input.trim().to_string();
    if text.is_empty() {
        state.modal = Some(Modal::error(tr(&state.lang, "Enter an invite code first.")));
        return iced::Task::none();
    }
    let mut entry = match join_entry(&text) {
        Ok(entry) => entry,
        Err(error) => {
            state.modal = Some(Modal::error(tr(&state.lang, &error)));
            return iced::Task::none();
        }
    };
    // A compact invite's address has no port of its own: it uses the same default the prompt
    // uses. An `A-` address code and a link keep the port they carry.
    if entry.port.is_some() {
        if let Some(host) = entry.online_server.take() {
            entry.online_server =
                Some(crate::core::invite::server_with_port(&host, INVITE_DEFAULT_PORT));
        }
    }
    // A bare room code still needs the server it belongs to. Never guess one and never host.
    if entry.online_server.is_none()
        && state.store.text("online_server").trim().is_empty()
        && state.store.text("web_server").trim().is_empty()
    {
        state.modal = Some(Modal::error(tr(
            &state.lang,
            "No public server configured — set Web server on the Network page.",
        )));
        return iced::Task::none();
    }
    if entry.lan_only {
        // Same warning and same Yes/No as the room-code prompt; nothing is written before Yes.
        let invite = Invite {
            raw: text,
            code: (!entry.room_code.is_empty()).then(|| entry.room_code.clone()),
            server: entry.online_server.clone(),
            address_code: false,
            lan_only: true,
        };
        let question = match invite_question(state, &invite) {
            Ok(question) => question,
            Err(message) => {
                state.modal = Some(Modal::error(message));
                return iced::Task::none();
            }
        };
        state.modal = Some(Modal::ask(
            question,
            Message::Server(ServerMessage::JoinEntryLanConfirmed(entry, false)),
            Message::Modal(crate::ui::widgets::modal::ModalMessage::Dismiss),
        ));
        return iced::Task::none();
    }
    apply_join_entry(state, entry, false)
}

/// The Join page's code controls: the mask beside Enter code/Change code, plus Clear. The
/// pop-up itself is opened by the button, so choosing Join never opens it automatically.
fn join_code_controls<'a>(state: &State) -> Element<'a, Message> {
    let lang = state.lang.as_str();
    let code = normalize_code(&state.store.text("room_code")).unwrap_or_default();
    let mut controls: iced::widget::Row<'a, Message> = iced::widget::Row::new().spacing(6);
    if !code.is_empty() {
        let mask = if code.len() == crate::core::room_code::SHORT_CODE_CHARS {
            "••••-••••-••••"
        } else {
            "••••-••••-••••-••••"
        };
        controls = controls.push(
            text(mask)
                .font(theme::CODE_FONT)
                .size(14)
                .color(palette::TEXT),
        );
    }
    controls = controls.push(action(
        &tr(
            lang,
            if code.is_empty() {
                "Enter invite code"
            } else {
                "Change invite code"
            },
        ),
        Message::Server(ServerMessage::ChangeRoomCode),
    ));
    if !code.is_empty() {
        controls = controls.push(action(
            &tr(lang, "Clear"),
            Message::Set("room_code".into(), "".into()),
        ));
    }
    controls.into()
}

/// Whether the room code is drawn as a mask: complete and no longer focused.
#[doc(hidden)]
pub fn room_code_masked(state: &State) -> bool {
    room_code_complete(state) && !state.server.room_code_focused
}

/// The room code, shown as text while it is being entered and masked only when it is complete
/// and has lost the focus. Clicking the mask gives the field the focus again.
///
/// iced 0.14's `text_input` has no AccessKit/screen-reader tree, so there is no accessibility
/// node to mark sensitive, and no focus-conditional `secure`: `.secure(true)` would also bullet
/// the value while it is being typed, which the user does not want. The sensitive value is
/// therefore only drawn by this input while it is being edited; the resting state is the
/// dots-only mask. It is never logged, and `Settings`' `Debug` redacts `room_code`. Snapshot
/// fixtures leave Join untouched, so the code is not in a reference image. iced's text input
/// has one value colour, so the field uses the code font and the normal text colour; the large
/// Host display adds the per-digit accent colour.
fn room_code_field<'a>(state: &State) -> Element<'a, Message> {
    if room_code_masked(state) {
        let count = state
            .store
            .text("room_code")
            .chars()
            .filter(|character| *character != '-')
            .count();
        let mask = if count == crate::core::room_code::SHORT_CODE_CHARS {
            "••••-••••-••••"
        } else {
            "••••-••••-••••-••••"
        };
        return button(text(mask).font(theme::CODE_FONT).size(14))
            .padding([6, 10])
            .width(Fill)
            .style(theme::button_flat)
            .on_press(Message::Server(ServerMessage::FocusRoomCode))
            .into();
    }
    text_input(
        "XXXX-XXXX-XXXX",
        &format_code_entry(&state.store.text("room_code")),
    )
    .font(theme::CODE_FONT)
    .id(ROOM_CODE_FIELD)
    .on_input(|text| Message::Set("room_code".into(), format_code_entry(&text).into()))
    .padding([6, 10])
    .width(Fill)
    .style(theme::text_input_dark)
    .into()
}

/// A grouped code as coloured spans: digits in the accent blue, dashes dimmer, letters in the
/// normal text colour. Colour is an extra cue; [`theme::CODE_FONT`] does the real work.
fn code_text<'a>(code: &str, size: f32) -> Element<'a, Message> {
    let spans: Vec<Span<'a, (), Font>> = code
        .chars()
        .map(|character| {
            let colour = if character.is_ascii_digit() {
                theme::CODE_DIGIT
            } else if character == '-' {
                theme::CODE_DASH
            } else {
                palette::TEXT
            };
            span(character.to_string())
                .font(theme::CODE_FONT)
                .color(colour)
        })
        .collect();
    rich_text(spans)
        .font(theme::CODE_FONT)
        .size(size)
        .line_height(1.2)
        .into()
}

/// `host:port`, adding the default port when the player typed only a host.
fn join_address(value: &str) -> Option<String> {
    let value = value.trim();
    if value.is_empty() {
        return None;
    }
    crate::core::invite::valid_host_port(value)
        .or_else(|| crate::core::invite::valid_host_port(&format!("{value}:31333")))
}

fn port_field<'a>(value: String, key: &'static str) -> Element<'a, Message> {
    text_input("31333", &value)
        .id(iced::widget::Id::from(format!("text:{key}")))
        .on_input(move |text| Message::Set(key.into(), text.into()))
        .padding([6, 10])
        .width(Fill)
        .style(theme::text_input_dark)
        .into()
}

fn detail(check: &Check) -> String {
    let mark = match check.ok {
        Some(true) => "✓",
        Some(false) => "✗",
        None => "?",
    };
    format!("{mark} {}", check.detail)
}

/// The question shown before an invite is applied; it names the room and the server. A bare room
/// code with no public server configured is an error the player must fix first.
pub fn invite_question(state: &State, invite: &Invite) -> Result<String, String> {
    let lang = state.lang.as_str();
    let code = invite
        .code
        .as_deref()
        .map(format_code)
        .unwrap_or_else(|| tr(lang, "this room"));
    let question = if let Some(server) = &invite.server {
        if invite.code.is_none() || invite.lan_only {
            // A local-network question names only the address, like a plain LAN host: the room
            // code is a lobby secret and is never put on screen while the player answers.
            tr_fmt(lang, "Join the server {}?", &[server])
        } else {
            tr_fmt(lang, "Join room {} on {}?", &[&code, server])
        }
    } else {
        let web = state.store.text("web_server");
        let web = web.trim();
        if web.is_empty() {
            return Err(tr(
                lang,
                "No public server configured — set Web server on the Network page.",
            ));
        }
        tr_fmt(lang, "Join room {} on {}?", &[&code, web])
    };
    if invite.lan_only {
        if let Some(server) = &invite.server {
            return Ok(format!("{question}\n\n{}", lan_warning(lang, server)));
        }
    }
    Ok(question)
}

/// The explicit warning for an invite that names a private/reserved address.
fn lan_warning(lang: &str, server: &str) -> String {
    tr_fmt(
        lang,
        "This invite points to a local network address ({}). It only works on the host's own network.",
        &[server_host(server)],
    )
}

/// Applies a confirmed invite. Nothing here runs before the player presses Yes.
pub fn confirm_invite(state: &mut State, invite: &Invite) {
    // The invite is the explicit intent; a Home picker selection from before it is gone.
    state.server.join_choice = None;
    match (&invite.code, &invite.server) {
        (Some(code), Some(server)) => {
            state.store.set("room_code", code.clone().into());
            state.store.set("online_server", server.clone().into());
            state.store.set("online_mode", "join".into());
        }
        (Some(code), None) => {
            let web = state.store.text("web_server");
            // The UI asks first and refuses this case; a direct caller must not create it either.
            if web.trim().is_empty() {
                return;
            }
            state.store.set("room_code", code.clone().into());
            state.store.set("online_server", web.trim().into());
            state.store.set("online_mode", "join".into());
        }
        (None, Some(server)) => {
            // A bare address / discovered host with no advertised code joins with no lobby
            // token; a stale code from another server must not follow us there.
            state.store.set("room_code", "".into());
            state.store.set("online_server", server.clone().into());
            state.store.set("online_mode", "join".into());
        }
        (None, None) => {}
    }
}

/// The address an invite should advertise: the configured web server in room-code mode (empty when
/// none is set), this PC's LAN address and port in host mode, otherwise the join host.
pub fn invite_server(state: &State) -> String {
    let port = state
        .store
        .text("server_port")
        .trim()
        .parse::<u16>()
        .ok()
        .filter(|port| *port != 0)
        .unwrap_or(31333);
    if state.store.text("online_mode") == "code" {
        // A room-code invite must name the public server. With none configured the link is
        // unavailable; never fall back to a stale join host or this PC's loopback address.
        return state.store.text("web_server").trim().to_string();
    }
    if state.store.text("online_mode") == "host" {
        let addresses = crate::core::server::local_ipv4();
        let chosen = addresses
            .iter()
            .find(|ip| {
                ip.parse::<std::net::Ipv4Addr>()
                    .is_ok_and(|ip| ip.is_private())
            })
            .or_else(|| addresses.iter().find(|ip| *ip != "127.0.0.1"));
        if let Some(ip) = chosen {
            return format!("{ip}:{port}");
        }
    }
    let address = state.store.text("online_server");
    if address.trim().is_empty() {
        format!("127.0.0.1:{port}")
    } else {
        address
    }
}

/// The server the current mode actually uses; a discovered Local override is included.
struct EffectiveServer {
    mode: String,
    name: String,
    address: String,
    discovered: Option<(String, u64, u64)>,
}

fn effective_server(state: &State) -> EffectiveServer {
    let lang = state.lang.as_str();
    let mode = state.store.text("online_mode");
    let port = state
        .store
        .text("server_port")
        .trim()
        .parse::<u16>()
        .ok()
        .filter(|port| *port != 0)
        .unwrap_or(31333);
    let server_name = || {
        let name = state.store.text("server_name");
        if name.trim().is_empty() {
            None
        } else {
            Some(name)
        }
    };
    match mode.as_str() {
        "local" => match state.server.auto_join.as_ref() {
            Some(host) => EffectiveServer {
                mode,
                name: host.name.clone(),
                address: host.server(),
                discovered: Some((host.name.clone(), host.players, host.rooms)),
            },
            None => EffectiveServer {
                mode,
                name: server_name().unwrap_or_else(|| tr(lang, "Local server")),
                address: format!("127.0.0.1:{port}"),
                discovered: None,
            },
        },
        "host" => EffectiveServer {
            mode,
            name: server_name().unwrap_or_else(|| tr(lang, "LAN host")),
            address: host_address(port).unwrap_or_else(|| format!("0.0.0.0:{port}")),
            discovered: None,
        },
        "join" => match crate::ui::play::join_discovered_target(state) {
            Some(host) => EffectiveServer {
                mode,
                name: host.name.clone(),
                address: host.server(),
                discovered: Some((host.name.clone(), host.players, host.rooms)),
            },
            None => {
                let address = state.store.text("online_server");
                EffectiveServer {
                    mode,
                    name: tr(lang, "Join server"),
                    address: if address.trim().is_empty() {
                        tr(lang, "LAN discovery")
                    } else {
                        address
                    },
                    discovered: None,
                }
            }
        },
        "code" => {
            let address = state.store.text("web_server");
            EffectiveServer {
                mode,
                name: tr(lang, "Room-code server"),
                address: if address.trim().is_empty() {
                    tr(lang, "not set")
                } else {
                    address
                },
                discovered: None,
            }
        }
        "shadnet" => {
            let npid = state.store.text("shadnet_npid");
            EffectiveServer {
                mode,
                name: if npid.trim().is_empty() {
                    tr(lang, "shadNet")
                } else {
                    npid
                },
                address: state.store.text("shadnet_server"),
                discovered: None,
            }
        }
        _ => EffectiveServer {
            mode: "off".into(),
            name: tr(lang, "Online play off"),
            address: String::new(),
            discovered: None,
        },
    }
}

fn host_address(port: u16) -> Option<String> {
    let addresses = crate::core::server::local_ipv4();
    let chosen = addresses
        .iter()
        .find(|ip| {
            ip.parse::<std::net::Ipv4Addr>()
                .is_ok_and(|ip| ip.is_private())
        })
        .or_else(|| addresses.iter().find(|ip| *ip != "127.0.0.1"))?;
    Some(format!("{chosen}:{port}"))
}

fn check_mark(check: &Check) -> &'static str {
    match check.ok {
        Some(true) => "✓",
        Some(false) => "✗",
        None => "?",
    }
}

fn connection_state(state: &State, effective: &EffectiveServer) -> (&'static str, Color) {
    if effective.mode == "off" {
        return ("Online play off", palette::MUTED);
    }
    if let Some((_, _, _)) = &effective.discovered {
        let address = &effective.address;
        let still_listed = state
            .server
            .discovery
            .hosts()
            .iter()
            .any(|host| &host.server() == address);
        return if still_listed {
            ("Reachable", palette::OK)
        } else {
            ("Unreachable", palette::WARN)
        };
    }
    let snapshot = state.server.probe.snapshot();
    let started = state.server.process.started_by_us;
    if effective.mode == "local" || effective.mode == "host" {
        if snapshot.ready || (effective.mode == "local" && state.server.local_healthy()) {
            if effective.mode == "host" {
                ("Hosting", palette::OK)
            } else {
                ("Reachable", palette::OK)
            }
        } else if started {
            if snapshot.checks.is_empty() {
                ("Starting", palette::MUTED)
            } else {
                ("Unreachable", palette::WARN)
            }
        } else if snapshot.checks.is_empty() {
            ("Checking", palette::MUTED)
        } else {
            ("Not running", palette::MUTED)
        }
    } else if snapshot.ready {
        ("Reachable", palette::OK)
    } else if snapshot.checks.is_empty() {
        ("Checking", palette::MUTED)
    } else {
        ("Unreachable", palette::WARN)
    }
}

fn server_counts(state: &State, effective: &EffectiveServer) -> Option<String> {
    let lang = state.lang.as_str();
    if let Some(status) = &state.server.probe.snapshot().status {
        return Some(format!(
            "{} · {} {} · {} {}",
            status.name,
            status.totals.players,
            tr(lang, "players"),
            status.totals.rooms,
            tr(lang, "rooms")
        ));
    }
    if let Some((name, players, rooms)) = &effective.discovered {
        if *players > 0 || *rooms > 0 {
            return Some(format!(
                "{} · {} {} · {} {}",
                name,
                players,
                tr(lang, "players"),
                rooms,
                tr(lang, "rooms")
            ));
        }
    }
    None
}

fn compact_checks(state: &State) -> Option<String> {
    let snapshot = state.server.probe.snapshot();
    if snapshot.checks.is_empty() {
        return None;
    }
    let lang = state.lang.as_str();
    let parts: Vec<String> = ["TCP", "Status", "UDP"]
        .into_iter()
        .filter_map(|label| {
            snapshot
                .checks
                .iter()
                .find(|check| check.label == label)
                .map(|check| format!("{} {}", tr(lang, label), check_mark(check)))
        })
        .collect();
    (!parts.is_empty()).then(|| parts.join(" · "))
}

/// The mode drop-down shared by Home and Network.
pub fn mode_selector(state: &State, compact: bool) -> Element<'_, Message> {
    let lang = state.lang.as_str();
    let hint = if compact {
        None
    } else {
        Some(tr(
            lang,
            "Off: no online play. Host: this PC runs the server for LAN or internet friends. Join: a host address, or leave it empty to use a discovered LAN host. Invite codes are part of Host and Join.",
        ))
    };
    row(
        state.rtl,
        &tr(lang, "Mode"),
        select(
            "online_mode",
            ONLINE_MODES,
            &state.store.text("online_mode"),
            lang,
        ),
        hint.as_deref(),
    )
}

/// The current discovery sentence, shared by both panels.
fn discovery_status(state: &State) -> String {
    let lang = state.lang.as_str();
    let hosts = state.server.discovered_hosts();
    if !state.store.flag("server_auto_discovery") {
        return tr(
            lang,
            "Automatic LAN discovery is off. Find hosts still works.",
        );
    }
    if let Some((host, stale)) = state.server.auto_join.as_ref().and_then(|host| {
        let listed = state.game.is_live()
            || (state.store.text("online_mode") == "local"
                && hosts.iter().any(|known| known.server() == host.server()));
        listed.then(|| {
            let stale = hosts
                .iter()
                .find(|known| known.server() == host.server())
                .is_some_and(|known| known.stale);
            (host, stale)
        })
    }) {
        return if stale {
            tr_fmt(
                lang,
                "Using LAN server {} ({}), not answering.",
                &[&host.name, &host.server()],
            )
        } else {
            tr_fmt(
                lang,
                "Using LAN server {} ({}).",
                &[&host.name, &host.server()],
            )
        };
    }
    if state.server.local_healthy() {
        if hosts.is_empty() {
            return tr(lang, "Found the local server.");
        }
        return tr_fmt(
            lang,
            "Discovered {} LAN servers.",
            &[&hosts.len().to_string()],
        );
    }
    if hosts.is_empty() {
        let looking = matches!(
            state.server.startup,
            StartupDiscovery::WaitingForLocal { .. } | StartupDiscovery::Searching { .. }
        );
        return tr(
            lang,
            if looking {
                "Looking for LAN servers…"
            } else {
                "No host answered yet."
            },
        );
    }
    let count = hosts.len().to_string();
    if state.store.text("online_mode") != "local" {
        return tr_fmt(lang, "Discovered {} LAN servers.", &[&count]);
    }
    match select_auto_host(
        &hosts,
        state.server.auto_choice.as_deref(),
        &state.store.text("room_code"),
    ) {
        AutoHosts::One(host) => tr_fmt(
            lang,
            "LAN server {} ({}) will be used for PLAY.",
            &[&host.name, &host.server()],
        ),
        AutoHosts::Choose(_) => tr_fmt(
            lang,
            "Discovered {} LAN servers. PLAY will ask which one to use.",
            &[&count],
        ),
        AutoHosts::None => tr_fmt(lang, "Discovered {} LAN servers.", &[&count]),
    }
}

/// The LAN discovery toggle, Find hosts action and current status. Always the first block.
pub fn auto_discovery(state: &State, compact: bool) -> Element<'_, Message> {
    let lang = state.lang.as_str();
    let mut block = column![];
    if compact {
        block = block.push(
            text(tr(lang, "LAN discovery"))
                .font(HEADING_SMALL)
                .size(15)
                .color(palette::ACCENT_HI),
        );
    } else {
        block = block.push(section(state.rtl, &tr(lang, "LAN discovery")));
    }
    let hint = if compact {
        None
    } else {
        Some(tr(
            lang,
            "Sweeps the LAN once for GVNET matching servers when no local server runs. Off stops automatic scans and listening; Find hosts still works.",
        ))
    };
    block = block
        .push(checkbox(
            state.rtl,
            "server_auto_discovery",
            &tr(lang, "Find LAN servers at launch"),
            state.store.flag("server_auto_discovery"),
            hint.as_deref(),
        ))
        .push(actions(
            state.rtl,
            if compact {
                "home-server-discover"
            } else {
                "server-discover"
            },
            action(
                &tr(lang, "Find hosts"),
                Message::Server(ServerMessage::Discover),
            ),
            None,
        ))
        .push(text(discovery_status(state)).size(12).color(palette::MUTED));
    block.into()
}

/// The player name shared with the LAN identity and profile 1.
pub fn player_name_row(state: &State, compact: bool) -> Element<'_, Message> {
    let lang = state.lang.as_str();
    let hint = if compact {
        None
    } else {
        Some(tr(lang, "Used for the LAN identity and profile 1."))
    };
    row(
        state.rtl,
        &tr(lang, "Player name"),
        field("Player", state.store.text("player_name"), "player_name"),
        hint.as_deref(),
    )
}

/// One line for the Host page: did the router open the ports? The server reports this on
/// `/status`; a missing field means an older server or one that has not started yet. The same
/// text is the toast after Copy invite code.
pub fn host_status_text(state: &State) -> String {
    let lang = state.lang.as_str();
    let tcp = state
        .store
        .text("server_port")
        .trim()
        .parse::<u16>()
        .ok()
        .filter(|port| *port != 0)
        .unwrap_or(31333);
    let udp = tcp.saturating_add(1);
    let configured = state
        .store
        .text("public_ip")
        .trim()
        .parse::<std::net::Ipv4Addr>()
        .ok();
    let status = state.server.probe.snapshot().status;
    let host_state = crate::core::server::classify_host(
        hosting(state),
        state.store.flag("upnp"),
        status.as_ref(),
        configured,
    );
    crate::core::server::host_status_message(lang, host_state, tcp, udp, 3658)
}

/// `host_status_text` as a muted line (the Host section under the UPnP switch).
fn upnp_status(state: &State) -> String {
    host_status_text(state)
}

/// Start/Stop/Restart for Local and Host. The same messages drive both panels.
pub fn server_actions(state: &State, compact: bool) -> Element<'_, Message> {
    let mode = state.store.text("online_mode");
    if !matches!(mode.as_str(), "local" | "host") {
        return column![].into();
    }
    let lang = state.lang.as_str();
    let started = state.server.process.started_by_us;
    let hint = if compact {
        None
    } else {
        Some(tr(
            lang,
            "The launcher runs the standalone gvnet-server; it never embeds it. A server started elsewhere is left alone.",
        ))
    };
    actions(
        state.rtl,
        if compact {
            "home-server-actions"
        } else {
            "server-actions"
        },
        iced::widget::row![
            action_maybe(
                &tr(lang, "Start server"),
                (!started).then_some(Message::Server(ServerMessage::Start)),
            ),
            action_maybe(
                &tr(lang, "Stop"),
                started.then_some(Message::Server(ServerMessage::Stop)),
            ),
            action_maybe(
                &tr(lang, "Restart"),
                started.then_some(Message::Server(ServerMessage::Restart)),
            ),
        ]
        .spacing(6)
        .into(),
        hint.as_deref(),
    )
}

/// The public IPv4 the server reports, or the player's configured fallback.
fn detected_public_ip(state: &State) -> Option<std::net::Ipv4Addr> {
    state
        .server
        .probe
        .snapshot()
        .status
        .and_then(|status| status.public_ip.trim().parse::<std::net::Ipv4Addr>().ok())
        .filter(|ip| is_public_ipv4(*ip))
}

fn configured_public_ip(state: &State) -> Option<std::net::Ipv4Addr> {
    state
        .store
        .text("public_ip")
        .trim()
        .parse::<std::net::Ipv4Addr>()
        .ok()
        .filter(|ip| is_public_ipv4(*ip))
}

fn host_invite_code(state: &State) -> Result<String, String> {
    let Some(code) = state.server.host_code.as_ref() else {
        return Err(tr(&state.lang, "Code unavailable").to_string());
    };
    if !code.is_short() {
        return Err(tr(
            &state.lang,
            "This code cannot be used in an invite; make an invite code.",
        )
        .to_string());
    }
    let ip = configured_public_ip(state)
        .or_else(|| detected_public_ip(state))
        .ok_or_else(|| {
            tr(
                &state.lang,
                "Set your public IPv4 address to make an invite code.",
            )
            .to_string()
        })?;
    encode_invite_code(code.canonical(), &ip.to_string())
}

/// The Host mode port shown beside the invite; the code itself never carries it.
fn host_port(state: &State) -> u16 {
    state
        .store
        .text("server_port")
        .trim()
        .parse::<u16>()
        .ok()
        .filter(|port| *port != 0)
        .unwrap_or(INVITE_DEFAULT_PORT)
}

/// The Host invite card: the one code players share. Masked until shown, with Copy, Regenerate
/// and the public-IP fallback. It is both the compact Home card and the Network page's Host card.
pub fn host_invite_card(state: &State, compact: bool) -> Element<'_, Message> {
    if state.store.text("online_mode") != "host" {
        return column![].into();
    }
    let lang = state.lang.as_str();
    let mut content = column![];
    if compact {
        content = content.push(
            text(tr(lang, "Your invite code"))
                .font(HEADING_SMALL)
                .size(15)
                .color(palette::ACCENT_HI),
        );
    } else {
        content = content.push(section(state.rtl, &tr(lang, "Your invite code")));
    }

    let Some(code) = state.server.host_code.as_ref() else {
        content = content.push(
            text(tr(
                lang,
                if hosting(state) {
                    "Set your public IPv4 address to make an invite code."
                } else {
                    "Start hosting to get your invite code"
                },
            ))
            .size(12)
            .color(palette::MUTED),
        );
        if let Some(error) = &state.server.host_code_error {
            content = content.push(text(error.clone()).size(11).color(palette::WARN));
        }
        content = content.push(
            text(host_status_text(state))
                .size(11)
                .color(palette::MUTED),
        );
        return content.into();
    };

    if !code.is_short() {
        // Do not teach the old format: one action makes the code this UI shows.
        content = content.push(action(
            &tr(lang, "Make an invite code"),
            Message::Server(ServerMessage::RegenerateHostCode),
        ));
        if let Some(error) = &state.server.host_code_error {
            content = content.push(text(error.clone()).size(11).color(palette::WARN));
        }
        content = content.push(
            text(host_status_text(state))
                .size(11)
                .color(palette::MUTED),
        );
        return content.into();
    }

    let configured = state.store.text("public_ip");
    let shown_ip = if configured.trim().is_empty() {
        detected_public_ip(state)
            .map(|ip| ip.to_string())
            .unwrap_or_default()
    } else {
        configured.trim().to_string()
    };
    if !compact {
        content = content.push(row(
            state.rtl,
            &tr(lang, "Your public IP"),
            field("203.0.113.10", shown_ip.clone(), "public_ip"),
            Some(&tr(
                lang,
                "Detected from the server or UPnP when available; set it if your router does not report it.",
            )),
        ));
    }
    if shown_ip.is_empty() {
        content = content.push(
            text(tr(
                lang,
                if hosting(state) {
                    "Set your public IPv4 address to make an invite code."
                } else {
                    "Start hosting to get your invite code"
                },
            ))
            .size(12)
            .color(palette::MUTED),
        );
        if let Some(error) = &state.server.host_code_error {
            content = content.push(text(error.clone()).size(11).color(palette::WARN));
        }
        content = content.push(
            text(host_status_text(state))
                .size(11)
                .color(palette::MUTED),
        );
        return content.into();
    }

    match host_invite_code(state) {
        Ok(code) => {
            let port = host_port(state);
            let copy = if port == INVITE_DEFAULT_PORT {
                code.clone()
            } else {
                format!("{code}:{port}")
            };
            let shown: Element<'_, Message> = if state.server.host_code_revealed {
                code_text(&code, 26.0)
            } else {
                text("••••-••••-••••-••••-••••")
                    .font(theme::CODE_FONT)
                    .size(26)
                    .color(palette::TEXT)
                    .into()
            };
            let mut line = iced::widget::row![shown].spacing(0);
            if port != INVITE_DEFAULT_PORT {
                line = line
                    .push(
                        text(" : ")
                            .font(theme::CODE_FONT)
                            .size(26)
                            .color(theme::CODE_DASH),
                    )
                    .push(code_text(&port.to_string(), 26.0));
            }
            content = content
                .push(
                    text(INVITE_LABEL)
                        .font(theme::MONO_FONT)
                        .size(13)
                        .color(palette::MUTED),
                )
                .push(line)
                .push(actions(
                    state.rtl,
                    if compact {
                        "home-host-code-actions"
                    } else {
                        "host-code-actions"
                    },
                    iced::widget::row![
                        action(
                            &tr(
                                lang,
                                if state.server.host_code_revealed {
                                    "Hide"
                                } else {
                                    "Show"
                                },
                            ),
                            Message::Server(ServerMessage::RevealHostCode),
                        ),
                        action(
                            &tr(lang, "Copy invite code"),
                            Message::Server(ServerMessage::CopyInvite(copy)),
                        ),
                        action(
                            &tr(lang, "Regenerate"),
                            Message::Server(ServerMessage::RegenerateHostCode),
                        ),
                    ]
                    .spacing(6)
                    .into(),
                    None,
                ))
                .push(
                    text(tr(
                        lang,
                        "LAN players on Join + discovery don't need it; share your invite code with internet friends",
                    ))
                    .size(11)
                    .color(palette::MUTED),
                );
        }
        Err(error) => {
            content = content.push(text(error).size(12).color(palette::MUTED));
        }
    }
    if let Some(error) = &state.server.host_code_error {
        content = content.push(text(error.clone()).size(11).color(palette::WARN));
    }
    // The same state the Network Host section shows, next to the code the player is about to
    // share: server down, router/UPnP failure, CGNAT, or ports open.
    content = content.push(
        text(host_status_text(state))
            .size(11)
            .color(palette::MUTED),
    );
    content.into()
}

/// The bundled server is running or was started by this launcher.
fn hosting(state: &State) -> bool {
    state.server.process.started_by_us || state.server.process.is_running()
}

/// A launcher-owned server stays manageable after switching to a non-local mode.
pub fn active_server_strip(state: &State) -> Element<'_, Message> {
    let mode = state.store.text("online_mode");
    if !state.server.process.started_by_us || matches!(mode.as_str(), "local" | "host") {
        return column![].into();
    }
    let lang = state.lang.as_str();
    column![
        text(tr(lang, "Local server running (launcher-managed)."))
            .size(12)
            .color(palette::WARN),
        iced::widget::row![
            action(&tr(lang, "Stop"), Message::Server(ServerMessage::Stop)),
            action(
                &tr(lang, "Restart"),
                Message::Server(ServerMessage::Restart)
            ),
        ]
        .spacing(6),
    ]
    .spacing(6)
    .into()
}

/// The effective name/address, truthful state, optional counts and TCP/Status/UDP checks.
pub fn status_summary(state: &State, compact: bool) -> Element<'_, Message> {
    let lang = state.lang.as_str();
    let effective = effective_server(state);
    let mut block = column![];
    if effective.mode == "off" {
        block = block.push(text(tr(lang, "Online play off")).size(13));
        return block.into();
    }
    let (state_text, colour) = connection_state(state, &effective);
    block = block.push(
        iced::widget::row![
            text(effective.name.clone()).size(13),
            text(effective.address.clone())
                .size(12)
                .color(palette::MUTED),
        ]
        .spacing(8),
    );
    block = block.push(text(state_text).size(12).color(colour));
    if let Some(counts) = server_counts(state, &effective) {
        block = block.push(text(counts).size(11).color(palette::MUTED));
    }
    if effective.discovered.is_none() {
        if compact {
            if let Some(checks) = compact_checks(state) {
                block = block.push(text(checks).size(11).color(palette::MUTED));
            }
        } else {
            let snapshot = state.server.probe.snapshot();
            if snapshot.checks.is_empty() {
                block = block.push(text(tr(lang, "Checking…")).size(12));
            } else {
                for check in &snapshot.checks {
                    block = block.push(row(
                        state.rtl,
                        &tr(lang, &check.label),
                        text(detail(check)).size(13).into(),
                        None,
                    ));
                }
            }
        }
    }
    block = block.push(
        text(tr(lang, "P2P UDP 3658"))
            .size(11)
            .color(palette::MUTED),
    );
    block.into()
}

/// The compact Home picker for Join mode: at most four discovered hosts, each one click away
/// from becoming this session's Join target. The advertised code stays in `join_choice`.
pub fn join_host_picker(state: &State) -> Element<'_, Message> {
    if state.store.text("online_mode") != "join" {
        return column![].into();
    }
    let lang = state.lang.as_str();
    let hosts = state.server.discovered_hosts();
    if hosts.is_empty() {
        return column![].into();
    }
    let mut block = column![text(tr(lang, "Discovered hosts"))
        .size(12)
        .color(palette::ACCENT_HI)]
    .spacing(3);
    if let Some(choice) = crate::ui::play::join_discovered_target(state) {
        // A selected host that left the list has moved or stopped answering: show it as stale
        // instead of losing the warning once the old endpoint is gone.
        let stale = hosts
            .iter()
            .find(|host| host.server() == choice.server())
            .map_or(true, |host| host.stale);
        let line = if stale {
            tr_fmt(
                lang,
                "Will join {} ({}), not answering.",
                &[&choice.name, &choice.server()],
            )
        } else {
            tr_fmt(
                lang,
                "Will join {} ({}).",
                &[&choice.name, &choice.server()],
            )
        };
        block = block.push(text(line).size(11).color(palette::MUTED));
    }
    const SHOWN: usize = 4;
    for host in hosts.iter().take(SHOWN) {
        let mut label = format!(
            "{} · {}:{} · {} players · {} rooms",
            host.name, host.addr, host.tcp, host.players, host.rooms
        );
        if host.password {
            label.push_str(" · ");
            label.push_str(&tr(lang, "password-protected"));
        }
        if host.stale {
            label.push_str(" · ");
            label.push_str(&tr(lang, "not answering"));
        }
        if state
            .server
            .join_choice
            .as_ref()
            .is_some_and(|choice| choice.server() == host.server())
        {
            label.insert_str(0, "✓ ");
        }
        block = block.push(action(
            &label,
            Message::Server(ServerMessage::SelectJoinHost(host.server())),
        ));
    }
    if hosts.len() > SHOWN {
        block = block.push(action(
            &tr_fmt(
                lang,
                "+{} more on the Network page",
                &[&(hosts.len() - SHOWN).to_string()],
            ),
            Message::ShowPage(Page::Network),
        ));
    }
    block.into()
}

/// Hosts discovered on the LAN, with the explicit Join action per host.
pub fn hosts_section(state: &State) -> Element<'_, Message> {
    let lang = state.lang.as_str();
    let hosts = state.server.discovered_hosts();
    let mut block = column![section(state.rtl, &tr(lang, "Hosts on your network"))];
    if hosts.is_empty() {
        block = block.push(text(tr(lang, "No host answered yet.")).size(12));
        return block.into();
    }
    for host in hosts {
        let mut label = format!(
            "{} · {}:{} · {} players · {} rooms",
            host.name, host.addr, host.tcp, host.players, host.rooms
        );
        if host.password {
            label.push_str(" · ");
            label.push_str(&tr(lang, "password-protected"));
        }
        if host.stale {
            label.push_str(" · ");
            label.push_str(&tr(lang, "not answering"));
        }
        block = block.push(row(
            state.rtl,
            &host.name,
            action(
                &label,
                Message::Server(ServerMessage::JoinInvite(host.server())),
            ),
            None,
        ));
    }
    block.into()
}

/// The Home connection card container, so layout tests can assert its lower-left anchor.
pub const HOME_PANEL_ID: &str = "home-connection-panel";

/// The compact interactive connection panel on Home: the same actions as Network. It lives in
/// the left empty space and is sized to its content, so Home never needs a scroll area.
pub fn home_connection_panel(state: &State) -> Element<'_, Message> {
    let lang = state.lang.as_str();
    let mode = state.store.text("online_mode");
    // Adaptive but bounded: the left column keeps the branding on the right readable at Deck and
    // smaller window sizes, and the rows wrap instead of hiding controls.
    let width = (state.window_size.width * 0.42).clamp(320.0, 520.0);
    let mut content = column![
        text(tr(lang, "Connection"))
            .font(HEADING_SMALL)
            .size(16)
            .color(palette::ACCENT_HI),
        // LAN discovery comes first, above the mode and the rest of the connection controls.
        auto_discovery(state, true),
        mode_selector(state, true),
        player_name_row(state, true),
    ]
    .spacing(5);
    if matches!(mode.as_str(), "local" | "host") {
        content = content.push(server_actions(state, true));
        if mode == "host" {
            content = content.push(host_invite_card(state, true));
        }
    }
    if state.server.process.started_by_us && !matches!(mode.as_str(), "local" | "host") {
        content = content.push(active_server_strip(state));
    }
    if mode == "join" {
        // Directly below Player name, as the one discoverable place to paste an invite. "Use
        // code" applies it without PLAY; the action is not called "Join" because the Mode
        // drop-down already displays that word.
        content = content
            .push(home_invite_row(state))
            .push(actions(
                state.rtl,
                "home-invite-actions",
                action(
                    &tr(lang, "Use code"),
                    Message::Server(ServerMessage::SubmitInvite),
                ),
                None,
            ))
            .push(join_host_picker(state));
    }
    content = content.push(status_summary(state, true));
    container(content)
        .padding(12)
        .width(width)
        .style(theme::container_card)
        .id(HOME_PANEL_ID)
        .into()
}

fn server_basic_rows(state: &State) -> Element<'_, Message> {
    let lang = state.lang.as_str();
    column![
        row(
            state.rtl,
            &tr(lang, "Server name"),
            field(
                "Gundam host",
                state.store.text("server_name"),
                "server_name"
            ),
            Some(&tr(lang, "Shown in the LAN host list and /status.")),
        ),
        row(
            state.rtl,
            &tr(lang, "Server password"),
            field("", state.store.text("server_password"), "server_password"),
            Some(&tr(
                lang,
                "Optional; sent to the server through its environment, never its command line.",
            )),
        ),
        row(
            state.rtl,
            &tr(lang, "Server port"),
            port_field(state.store.text("server_port"), "server_port"),
            Some(&tr(lang, "The game's TCP port; UDP is the next port.")),
        ),
        row(
            state.rtl,
            &tr(lang, "Status port"),
            port_field(state.store.text("server_status_port"), "server_status_port",),
            Some(&tr(lang, "HTTP /status; 0 disables it.")),
        ),
        row(
            state.rtl,
            &tr(lang, "Discovery port"),
            port_field(
                state.store.text("server_discovery_port"),
                "server_discovery_port",
            ),
            Some(&tr(lang, "UDP port for hosts on your network.")),
        ),
    ]
    .spacing(2)
    .into()
}

fn server_advanced(state: &State) -> Element<'_, Message> {
    let lang = state.lang.as_str();
    const OPEN: &str = "server-advanced";
    let open = state.open_sections.contains(&OPEN);
    let mut block = column![section_fold(
        state.rtl,
        &tr(lang, "Advanced server options"),
        open,
        OPEN
    )];
    if open {
        block = block
            .push(row(
                state.rtl,
                &tr(lang, "Start command"),
                field(
                    "bundled gvnet-server",
                    state.store.text("server_start_command"),
                    "server_start_command",
                ),
                Some(&tr(
                    lang,
                    "Empty: the bundled gvnet-server with this mode's arguments, run without a shell. A command typed here is a shell command (systemctl, podman...).",
                )),
            ))
            .push(row(
                state.rtl,
                &tr(lang, "Stop command"),
                field(
                    "",
                    state.store.text("server_stop_command"),
                    "server_stop_command",
                ),
                None,
            ))
            .push(row(
                state.rtl,
                &tr(lang, "Status token"),
                field(
                    "",
                    state.store.text("server_status_token"),
                    "server_status_token",
                ),
                Some(&tr(
                    lang,
                    "Used for a server you start yourself; the bundled server gets a fresh one per launch.",
                )),
            ));
        if state.store.text("online_mode") == "host" {
            if let Some(code) = &state.server.host_code {
                let access: Element<'_, Message> = text(code.display())
                    .font(theme::CODE_FONT)
                    .size(13)
                    .color(palette::TEXT)
                    .into();
                block = block.push(row(
                    state.rtl,
                    &tr(lang, "Server access code (inside your invite code)"),
                    iced::widget::row![
                        access,
                        action(
                            &tr(lang, "Copy code"),
                            Message::Server(ServerMessage::CopyHostCode),
                        ),
                    ]
                    .spacing(6)
                    .into(),
                    Some(&tr(
                        lang,
                        "For running your own server; players normally only need the invite code.",
                    )),
                ));
            }
        }
        block = block
            .push(actions(
                state.rtl,
                "server-log-refresh",
                action(
                    &tr(lang, "Refresh"),
                    Message::Server(ServerMessage::RefreshLog),
                ),
                None,
            ))
            .push(
                text(if state.server.log_tail.is_empty() {
                    tr(lang, "No log yet.")
                } else {
                    state.server.log_tail.clone()
                })
                .size(11)
                .font(theme::MONO_FONT),
            );
    }
    block.into()
}

fn this_pc_rows(state: &State) -> Element<'_, Message> {
    let lang = state.lang.as_str();
    let port = state
        .store
        .text("server_port")
        .trim()
        .parse()
        .unwrap_or(31333);
    let mut block = column![section(state.rtl, &tr(lang, "This PC"))];
    for ip in crate::core::server::local_ipv4() {
        let address = format!("{ip}:{port}");
        let code = encode_address(&ip, port).unwrap_or_default();
        block = block.push(row(
            state.rtl,
            &tr(lang, "This PC"),
            iced::widget::row![
                action(
                    &address,
                    Message::Server(ServerMessage::Copy(address.clone()))
                ),
                action(
                    &tr(lang, "Copy address code"),
                    Message::Server(ServerMessage::Copy(code.clone())),
                ),
            ]
            .spacing(6)
            .into(),
            Some(&tr(
                lang,
                "The address code starts with A-; the Join with code box accepts it.",
            )),
        ));
    }
    block.into()
}

/// The page body: discovery first, then only the selected mode's controls.
pub fn view(state: &State) -> Element<'_, Message> {
    let lang = state.lang.as_str();
    let mode = state.store.text("online_mode");
    let room_code = state.store.text("room_code");
    let code_shown = normalize_code(&room_code).unwrap_or_default();
    let invite_target = invite_server(state);

    let mut page = column![
        auto_discovery(state, false),
        section(state.rtl, &tr(lang, "Online play")),
        mode_selector(state, false),
    ];

    match mode.as_str() {
        "off" => {
            page = page.push(
                text(tr(
                    lang,
                    "Online play is off. LAN discovery stays available above.",
                ))
                .size(12)
                .color(palette::MUTED),
            );
        }
        "local" => {
            page = page
                .push(server_actions(state, false))
                .push(checkbox(
                    state.rtl,
                    "server_auto_start",
                    &tr(lang, "Start the server when PLAY needs it"),
                    state.store.flag("server_auto_start"),
                    None,
                ))
                .push(checkbox(
                    state.rtl,
                    "server_stop_on_exit",
                    &tr(lang, "Stop server when the game exits"),
                    state.store.flag("server_stop_on_exit"),
                    None,
                ))
                .push(checkbox(
                    state.rtl,
                    "server_keep_running",
                    &tr(lang, "Keep running after the game"),
                    state.store.flag("server_keep_running"),
                    None,
                ))
                .push(section(state.rtl, &tr(lang, "Local server settings")))
                .push(row(
                    state.rtl,
                    &tr(lang, "Bind"),
                    text("127.0.0.1").size(13).into(),
                    Some(&tr(lang, "Local play stays on this PC.")),
                ))
                .push(server_basic_rows(state))
                .push(server_advanced(state));
        }
        "host" => {
            page = page
                .push(server_actions(state, false))
                .push(host_invite_card(state, false))
                .push(checkbox(
                    state.rtl,
                    "server_auto_start",
                    &tr(lang, "Start the server when PLAY needs it"),
                    state.store.flag("server_auto_start"),
                    None,
                ))
                .push(checkbox(
                    state.rtl,
                    "server_stop_on_exit",
                    &tr(lang, "Stop server when the game exits"),
                    state.store.flag("server_stop_on_exit"),
                    None,
                ))
                .push(checkbox(
                    state.rtl,
                    "server_keep_running",
                    &tr(lang, "Keep running after the game"),
                    state.store.flag("server_keep_running"),
                    None,
                ))
                .push(section(state.rtl, &tr(lang, "Host settings")))
                .push(row(
                    state.rtl,
                    &tr(lang, "Bind"),
                    text("0.0.0.0").size(13).into(),
                    Some(&tr(lang, "Host mode listens on every LAN interface.")),
                ))
                .push(row(
                    state.rtl,
                    &tr(lang, "LAN announce"),
                    text(tr(lang, "On in Host mode")).size(13).into(),
                    Some(&tr(
                        lang,
                        "gvnet-server broadcasts its presence for LAN discovery.",
                    )),
                ))
                .push(checkbox(
                    state.rtl,
                    "upnp",
                    &tr(lang, "Open ports automatically (UPnP)"),
                    state.store.flag("upnp"),
                    Some(&tr(
                        lang,
                        "Asks your router to open the game's ports while you play online; turn off if you forward ports yourself or your network forbids it.",
                    )),
                ))
                .push(text(upnp_status(state)).size(12).color(palette::MUTED))
                .push(server_basic_rows(state))
                .push(this_pc_rows(state))
                .push(server_advanced(state));
        }
        "join" => {
            page = page
                .push(section(state.rtl, &tr(lang, "Join server")))
                .push(row(
                    state.rtl,
                    &tr(lang, "Join address"),
                    field(
                        "host:port",
                        state.store.text("online_server"),
                        "online_server",
                    ),
                    Some(&tr(
                        lang,
                        "The host PC's address; port 31333 when none is given.",
                    )),
                ))
                .push(row(
                    state.rtl,
                    &tr(lang, "Invite code"),
                    join_code_controls(state),
                    Some(&tr(
                        lang,
                        "Joining a private server? Enter its invite code.",
                    )),
                ))
                .push(row(
                    state.rtl,
                    &tr(lang, "Join password"),
                    field("", state.store.text("server_password"), "server_password"),
                    Some(&tr(
                        lang,
                        "Sent to the host for sign-in; empty uses the local default.",
                    )),
                ))
                .push(actions(
                    state.rtl,
                    "server-join-host",
                    action(&tr(lang, "Join"), Message::Server(ServerMessage::JoinHost)),
                    None,
                ));
        }
        "code" => {
            page = page
                .push(section(state.rtl, &tr(lang, "Public host")))
                .push(row(
                    state.rtl,
                    &tr(lang, "Web server"),
                    field("host:port", state.store.text("web_server"), "web_server"),
                    Some(&tr(
                        lang,
                        "The public matching server; room codes connect here.",
                    )),
                ))
                .push(row(
                    state.rtl,
                    &tr(lang, "Join web page"),
                    field(
                        "https://example.com",
                        state.store.text("web_join_url"),
                        "web_join_url",
                    ),
                    Some(&tr(lang, "Invite links use this page when set.")),
                ))
                .push(section(state.rtl, &tr(lang, "Room code")))
                .push(row(
                    state.rtl,
                    &tr(lang, "Room code"),
                    room_code_field(state),
                    Some(&tr(
                        lang,
                        "Room codes are 12 characters (old 16-character codes still work); empty is the public lobby.",
                    )),
                ))
                .push(actions(
                    state.rtl,
                    "server-code-actions",
                    iced::widget::row![
                        action(
                            &tr(lang, "Generate"),
                            Message::Server(ServerMessage::GenerateCode)
                        ),
                        action_maybe(
                            &tr(lang, "Copy code"),
                            (!code_shown.is_empty()).then(|| {
                                Message::Server(ServerMessage::Copy(format_code(&code_shown)))
                            }),
                        ),
                        action_maybe(
                            &tr(lang, "Copy invite link"),
                            (!code_shown.is_empty() && !invite_target.is_empty()).then(|| {
                                Message::Server(ServerMessage::Copy(invite_link(
                                    &state.store.text("web_join_url"),
                                    &invite_target,
                                    &code_shown,
                                )))
                            }),
                        ),
                    ]
                    .spacing(6)
                    .into(),
                    None,
                ))
                .push(row(
                    state.rtl,
                    &tr(lang, "Join with code"),
                    text_input(
                        "XXXX-XXXX, A-…, exmbo:// or https://…/join/…",
                        &state.server.join_input,
                    )
                    .id("text:join_with_code")
                    .on_input(|text| Message::Server(ServerMessage::JoinEntered(text)))
                    .padding([6, 10])
                    .width(Fill)
                    .style(theme::text_input_dark)
                    .into(),
                    None,
                ))
                .push(actions(
                    state.rtl,
                    "server-join",
                    action(&tr(lang, "Join"), Message::Server(ServerMessage::Join)),
                    None,
                ))
                .push(row(
                    state.rtl,
                    &tr(lang, "Room password"),
                    field("", state.store.text("server_password"), "server_password"),
                    Some(&tr(
                        lang,
                        "Sent to the public host for room sign-in; empty uses the local default.",
                    )),
                ));
        }
        "shadnet" => {
            page = page
                .push(section(state.rtl, &tr(lang, "shadNet")))
                .push(row(
                    state.rtl,
                    &tr(lang, "Server"),
                    field(
                        "host:port",
                        state.store.text("shadnet_server"),
                        "shadnet_server",
                    ),
                    None,
                ))
                .push(row(
                    state.rtl,
                    &tr(lang, "Account"),
                    field("NPID", state.store.text("shadnet_npid"), "shadnet_npid"),
                    None,
                ))
                .push(row(
                    state.rtl,
                    &tr(lang, "Password"),
                    field(
                        "password",
                        state.store.text("shadnet_password"),
                        "shadnet_password",
                    ),
                    None,
                ))
                .push(row(
                    state.rtl,
                    &tr(lang, "Token"),
                    field("token", state.store.text("shadnet_token"), "shadnet_token"),
                    None,
                ));
        }
        _ => {}
    }

    page = page
        .push(active_server_strip(state))
        .push(section(state.rtl, &tr(lang, "Status")))
        .push(status_summary(state, false));
    if mode != "shadnet" {
        page = page.push(hosts_section(state));
    }
    // On by default. It sits last so the UPnP/host controls above stay in their own block and
    // the two Network-page patches do not rewrite the same rows.
    page = page
        .push(section(state.rtl, &tr(lang, "Connection diagnostics")))
        .push(checkbox(
            state.rtl,
            "net_diagnostics",
            &tr(lang, "Record connection stats"),
            state.store.flag("net_diagnostics"),
            Some(&tr(
                lang,
                "Connection stats only: peer counts, ping/jitter and frame pacing. No names, IP addresses or invite codes. On by default.",
            )),
        ));
    page.spacing(2).into()
}

/// Handles a Network-page message. No probe, DNS lookup or process wait runs here.
pub fn update(state: &mut State, message: ServerMessage) -> iced::Task<Message> {
    match message {
        ServerMessage::Start => {
            if state.server.probe.snapshot().ready && !state.server.process.started_by_us {
                state.modal = Some(Modal::info(tr(
                    &state.lang,
                    "A server is already running; the launcher did not start it.",
                )));
                return iced::Task::none();
            }
            match state.server.process.start(&state.store, &state.paths) {
                Ok(()) => {
                    state.server.probe.refresh();
                    state.server.refresh_host_code(&state.store);
                }
                Err(error) => state.modal = Some(Modal::error(error)),
            }
        }
        ServerMessage::Restart => {
            if !state.server.process.started_by_us {
                state.modal = Some(Modal::info(tr(
                    &state.lang,
                    "This server is managed externally; restart it where it was started.",
                )));
                return iced::Task::none();
            }
            match state.server.process.stop(&state.store, &state.paths) {
                Ok(()) => {
                    state.server.restart_at =
                        Some(Instant::now() + std::time::Duration::from_millis(700));
                    state.server.probe.refresh();
                }
                Err(error) => state.modal = Some(Modal::info(error)),
            }
        }
        ServerMessage::Stop => match state.server.process.stop(&state.store, &state.paths) {
            Ok(()) => state.server.probe.refresh(),
            Err(error) => {
                state.modal = Some(Modal::info(if error == "managed externally" {
                    tr(
                        &state.lang,
                        "This server is managed externally; stop it where it was started.",
                    )
                } else {
                    error
                }));
            }
        },
        ServerMessage::RefreshLog => {
            state.server.log_tail =
                crate::core::server::read_log_tail(&state.server.process.log_path, 200);
        }
        ServerMessage::Discover => state.server.discovery.find_now(),
        ServerMessage::SelectJoinHost(key) => {
            let host = state
                .server
                .discovered_hosts()
                .into_iter()
                .find(|host| host.server() == key);
            if let Some(host) = host {
                if host.password {
                    // Same explanation as the Network/PLAY chooser: a password host is not
                    // silently selected and then launched against the wrong password.
                    state.server.join_choice = None;
                    state.server.auto_join = None;
                    state.modal = Some(Modal::info(tr_fmt(
                        &state.lang,
                        "{} is password-protected. Enter its password in Server password and join it from the Network page.",
                        &[&format!("{} ({})", host.name, host.server())],
                    )));
                    return iced::Task::none();
                }
                crate::ui::app::cancel_pending_play(state);
                state.store.set("online_server", host.server().into());
                state.store.set("room_code", "".into());
                state.server.join_choice = Some(host.clone());
                state.server.auto_join = None;
                state.server.auto_choice = None;
                state.modal = None;
                state.status = tr_fmt(
                    &state.lang,
                    "Will join {} ({}).",
                    &[&host.name, &host.server()],
                );
            }
        }
        ServerMessage::PlayWithDiscovered(key) => {
            state.modal = None;
            let host = state
                .server
                .discovered_hosts()
                .into_iter()
                .find(|host| host.server() == key);
            match host {
                Some(host) if host.password => {
                    state.server.auto_join = None;
                    state.modal = Some(Modal::info(tr_fmt(
                        &state.lang,
                        "{} is password-protected. Enter its password in Server password and join it from the Network page.",
                        &[&format!("{} ({})", host.name, host.server())],
                    )));
                }
                Some(host) => {
                    state.server.auto_choice = Some(host.server());
                    state.server.auto_join = Some(host.clone());
                    if state.store.text("online_mode") == "join" {
                        state.server.join_choice = Some(host.clone());
                        state.store.set("online_server", host.server().into());
                        state.store.set("room_code", "".into());
                    }
                    state.status = tr_fmt(
                        &state.lang,
                        "Using LAN server {} ({}).",
                        &[&host.name, &host.server()],
                    );
                    return iced::Task::done(Message::Play);
                }
                None => {
                    state.server.auto_join = None;
                    state.modal = Some(Modal::info(tr(
                        &state.lang,
                        "That LAN server is no longer answering. PLAY will look again.",
                    )));
                }
            }
        }
        ServerMessage::RevealHostCode => {
            state.server.host_code_revealed = !state.server.host_code_revealed;
        }
        ServerMessage::CopyHostCode => {
            if let Some(code) = &state.server.host_code {
                return iced::clipboard::write(code.display());
            }
        }
        ServerMessage::RegenerateHostCode => {
            let text = if state.server.process.started_by_us {
                "Regenerate your invite code? The server restarts and everyone must use the new invite code."
            } else {
                "Regenerate your invite code? The launcher does not manage this server, so restart it yourself; everyone must use the new invite code."
            };
            state.modal = Some(Modal::ask(
                tr(&state.lang, text),
                Message::Server(ServerMessage::RegenerateHostCodeConfirmed),
                Message::Modal(crate::ui::widgets::modal::ModalMessage::Dismiss),
            ));
        }
        ServerMessage::RegenerateHostCodeConfirmed => {
            state.modal = None;
            match crate::core::room_code::regenerate_host_code(&state.paths) {
                Ok(code) => {
                    state.server.host_code = Some(code);
                    state.server.host_code_error = None;
                    if state.server.process.started_by_us {
                        match state.server.process.stop(&state.store, &state.paths) {
                            Ok(()) => {
                                state.server.restart_at =
                                    Some(Instant::now() + std::time::Duration::from_millis(700));
                                state.server.probe.refresh();
                            }
                            Err(error) => {
                                state.modal = Some(Modal::info(tr_fmt(
                                    &state.lang,
                                    "The code changed, but the server did not restart: {}. Restart it to apply the new code.",
                                    &[&error],
                                )));
                            }
                        }
                    } else {
                        state.modal = Some(Modal::info(tr(
                            &state.lang,
                            "The code changed. Restart the server yourself so it reads the new code.",
                        )));
                    }
                }
                Err(error) => state.modal = Some(Modal::error(error)),
            }
        }
        ServerMessage::ChangeRoomCode => return open_join_prompt(state, false),
        ServerMessage::FocusRoomCode => {
            state.server.room_code_focused = true;
            return iced::widget::operation::focus(ROOM_CODE_FIELD);
        }
        ServerMessage::PollRoomCodeFocus => {
            return iced::widget::operation::is_focused(ROOM_CODE_FIELD)
                .map(|focused| Message::Server(ServerMessage::RoomCodeFocusChanged(focused)));
        }
        ServerMessage::RoomCodeFocusChanged(focused) => {
            state.server.room_code_focused = focused;
        }
        ServerMessage::JoinEntryConfirmed => return confirm_join_entry(state, false),
        ServerMessage::JoinEntryConfirmedPlay => return confirm_join_entry(state, true),
        ServerMessage::JoinEntryLanConfirmed(entry, play) => {
            return apply_join_entry(state, entry, play);
        }
        ServerMessage::GenerateCode => match crate::core::room_code::RoomCode::generate() {
            Ok(code) => {
                state
                    .store
                    .set("room_code", code.canonical().to_string().into());
                // A new code replaces the old online intent: no old wait or chooser may continue.
                crate::ui::app::cancel_pending_play(state);
            }
            Err(error) => state.modal = Some(Modal::error(error)),
        },
        ServerMessage::Copy(text) => return iced::clipboard::write(text),
        ServerMessage::CopyInvite(text) => {
            // The toast is where a player who just copied the code learns whether the router
            // opened the ports, or why internet friends will not reach them.
            state.status = host_status_text(state);
            return iced::clipboard::write(text);
        }
        ServerMessage::JoinEntered(value) => {
            state.server.join_input = value;
            if state.page == Page::Home {
                auto_apply_home_invite(state);
            }
        }
        ServerMessage::SubmitInvite => return submit_home_invite(state),
        ServerMessage::JoinInvite(address) => {
            // A discovered host carries its code in the reply. A host without one keeps the
            // legacy no-token LAN lobby.
            let code = state
                .server
                .discovery
                .hosts()
                .into_iter()
                .find(|host| host.server() == address)
                .and_then(|host| host.room_code);
            let invite = discovered_invite(&address, code.as_deref());
            match invite_question(state, &invite) {
                Ok(question) => {
                    state.pending_invite = Some(invite);
                    state.modal = Some(Modal::ask(
                        question,
                        Message::InviteConfirmed,
                        Message::Modal(crate::ui::widgets::modal::ModalMessage::Dismiss),
                    ));
                }
                Err(message) => {
                    state.pending_invite = None;
                    state.modal = Some(Modal::info(message));
                }
            }
        }
        ServerMessage::JoinHost => {
            let Some(server) = join_address(&state.store.text("online_server")) else {
                state.modal = Some(Modal::error(tr(
                    &state.lang,
                    "Enter the host address (host:port) first.",
                )));
                return iced::Task::none();
            };
            let code = crate::core::room_code::normalize(&state.store.text("room_code"))
                .filter(|code| !code.is_empty());
            let invite = discovered_invite(&server, code.as_deref());
            match invite_question(state, &invite) {
                Ok(question) => {
                    state.pending_invite = Some(invite);
                    state.modal = Some(Modal::ask(
                        question,
                        Message::InviteConfirmed,
                        Message::Modal(crate::ui::widgets::modal::ModalMessage::Dismiss),
                    ));
                }
                Err(message) => {
                    state.pending_invite = None;
                    state.modal = Some(Modal::info(message));
                }
            }
        }
        ServerMessage::Join => {
            let raw = state.server.join_input.clone();
            let raw = if raw.trim().is_empty() {
                normalize_code(&state.store.text("room_code"))
                    .map(|code| format_code(&code))
                    .unwrap_or_default()
            } else {
                raw
            };
            let parsed = if looks_like_invite_code(&raw) {
                decode_invite_code(&raw).map(|invite| Invite {
                    raw: raw.clone(),
                    code: Some(invite.room),
                    server: Some(format!(
                        "{}:{}",
                        invite.ip,
                        crate::core::invite::INVITE_DEFAULT_PORT
                    )),
                    address_code: false,
                    lan_only: invite.lan_only,
                })
            } else {
                parse_invite(&raw)
            };
            match parsed {
                Ok(invite) => match invite_question(state, &invite) {
                    Ok(question) => {
                        state.pending_invite = Some(invite);
                        state.modal = Some(Modal::ask(
                            question,
                            Message::InviteConfirmed,
                            Message::Modal(crate::ui::widgets::modal::ModalMessage::Dismiss),
                        ));
                    }
                    Err(message) => {
                        state.pending_invite = None;
                        state.modal = Some(Modal::info(message));
                    }
                },
                Err(error) => {
                    state.modal = Some(Modal::error(tr(&state.lang, &error)));
                }
            }
        }
    }
    iced::Task::none()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn join_entry_debug_redacts_the_code() {
        let entry = join_entry("ABCD-EFGH").unwrap();
        let text = format!("{entry:?}");
        assert!(!text.contains("ABCDEFGH"), "{text}");
        assert!(text.contains("<redacted>"), "{text}");
        assert!(text.contains("online_server"), "{text}");
    }

    #[test]
    fn join_entry_reads_codes_addresses_and_invites() {
        let entry = join_entry("abcd-efgh").unwrap();
        assert_eq!(entry.room_code, "ABCDEFGH");
        assert_eq!(entry.online_server, None);
        assert_eq!(entry.port, None);
        assert!(!entry.lan_only);

        let entry = join_entry("A-0000000000").unwrap_err();
        assert!(entry.contains("address code"), "{entry}");
        let address = encode_address("192.0.2.10", 31333).unwrap();
        let entry = join_entry(&address).unwrap();
        assert!(entry.room_code.is_empty());
        assert_eq!(entry.online_server.as_deref(), Some("192.0.2.10:31333"));
        assert_eq!(entry.port, None);
        assert!(entry.lan_only, "a reserved A- code is LAN-only");

        let entry = join_entry("exmbo://join/ABCD-EFGH?server=192.0.2.10:31333").unwrap();
        assert_eq!(entry.room_code, "ABCDEFGH");
        assert_eq!(entry.online_server.as_deref(), Some("192.0.2.10:31333"));
        assert_eq!(entry.port, None);
        assert!(entry.lan_only, "a reserved server= is LAN-only");

        let invite =
            crate::core::invite::encode_invite_code("0BCDEFGHJKMN", "93.184.216.34").unwrap();
        let entry = join_entry(&invite).unwrap();
        assert_eq!(entry.room_code, "0BCDEFGHJKMN");
        assert_eq!(entry.online_server.as_deref(), Some("93.184.216.34"));
        assert_eq!(entry.port, Some(crate::core::invite::INVITE_DEFAULT_PORT));
        assert!(!entry.lan_only);

        assert!(join_entry("").is_err());
        assert!(join_entry("not a code!").is_err());
    }

    #[test]
    fn a_refused_invite_error_never_echoes_the_invite() {
        // The field can hold a room code (a lobby secret) and a server address; the dialog text
        // must name the problem, never print what was typed.
        for invite in [
            "not a code!",
            "https://match.example/join/ABCD-EFGH",
            "A-0000000000",
            "RVX-0000-0000-0000-0000-00",
        ] {
            let error = join_entry(invite).unwrap_err();
            assert!(!error.contains(invite), "{error:?} echoes {invite:?}");
        }
    }

    #[test]
    fn a_bare_room_code_is_valid_and_only_the_missing_server_refuses_it() {
        // `ABCD-EFGH` is a valid 8-character room code for the existing parser (4..=16, dashes
        // removed), so the Home error is the missing-server check, not an "invalid room code"
        // one. R2 asked for this distinction; the integration test relies on it.
        let entry = join_entry("ABCD-EFGH").expect("a valid 8-character room code");
        assert_eq!(entry.room_code, "ABCDEFGH");
        assert_eq!(entry.online_server, None);
    }

    #[test]
    fn an_a_address_is_strict_inside_and_trims_around() {
        // The existing `decode_address` trims the ends and needs exactly 10 payload characters;
        // no parser change is made here. This pins the policy so a spaced 20-character invite
        // (which the compact parser accepts) cannot be mistaken for an accepted spaced A code.
        let address = encode_address("93.184.216.34", 31333).expect("a public A- address");
        assert!(join_entry(&format!("  {address}  ")).is_ok());
        let mut spaced = address;
        spaced.insert(7, ' ');
        assert_eq!(join_entry(&spaced).unwrap_err(), "invalid address code");
    }
}
