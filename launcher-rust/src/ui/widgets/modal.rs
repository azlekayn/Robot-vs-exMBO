//! Info, error and yes/no dialogs over a dim layer.

use iced::widget::{button, column, container, mouse_area, row, text, text_input};
use iced::{Background, Center, Color, Element, Fill, Right};

use crate::core::i18n::{is_rtl, tr};
use crate::ui::app::Message;
use crate::ui::theme::{self, palette, HEADING_SMALL};

/// What a dialog asks.
// The Yes/No answers carry a `Message`, which now holds a `Release`: boxing every answer costs
// more than the bytes.
#[allow(clippy::large_enum_variant)]
#[derive(Debug, Clone)]
pub enum ModalKind {
    Info,
    Error,
    YesNo {
        yes: Message,
        no: Message,
    },
    /// A one-line text prompt (a room code or an invite), with OK and Cancel. The field gets
    /// the focus when the dialog opens, which opens the on-screen keyboard on a handheld.
    Prompt {
        value: String,
        placeholder: String,
        ok: Message,
        choice: PromptChoice,
        /// The Join prompt's optional port: off means the default 31333.
        custom_port: bool,
        port: String,
    },
    /// A short list of explicit choices, each its own button (PLAY's LAN server chooser).
    Choose {
        choices: Vec<(String, Message)>,
        cancel: Message,
    },
}

/// Which prompt button the D-pad has selected.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum PromptChoice {
    Ok,
    Cancel,
}

/// The prompt's text field; the opener focuses it so the Steam keyboard appears.
pub const PROMPT_FIELD: &str = "modal-prompt-field";
/// The prompt's custom-port field; turning the toggle on focuses it for the numeric keyboard.
pub const PROMPT_PORT_FIELD: &str = "modal-prompt-port-field";

/// An open dialog.
#[derive(Debug, Clone)]
pub struct Modal {
    pub kind: ModalKind,
    pub title: String,
    pub text: String,
}

impl Modal {
    fn titled(kind: ModalKind, text: String) -> Self {
        Self {
            kind,
            title: crate::APP_NAME.to_string(),
            text,
        }
    }

    /// An OK-only notice.
    pub fn info(text: String) -> Self {
        Self::titled(ModalKind::Info, text)
    }

    /// An OK-only failure notice.
    pub fn error(text: String) -> Self {
        Self::titled(ModalKind::Error, text)
    }

    /// A Yes/No question with explicit answers.
    pub fn ask(text: String, yes: Message, no: Message) -> Self {
        Self::titled(ModalKind::YesNo { yes, no }, text)
    }

    /// A Yes/No question where No just closes the dialog.
    pub fn confirm(text: String, yes: Message) -> Self {
        Self::ask(text, yes, Message::Modal(ModalMessage::Dismiss))
    }

    /// One-line text input with OK and Cancel. The caller focuses [`PROMPT_FIELD`] when it opens
    /// the dialog; `ok` runs with the value still in the modal.
    pub fn prompt(text: String, placeholder: impl Into<String>, ok: Message) -> Self {
        Self::titled(
            ModalKind::Prompt {
                value: String::new(),
                placeholder: placeholder.into(),
                ok,
                choice: PromptChoice::Ok,
                custom_port: false,
                port: String::new(),
            },
            text,
        )
    }

    pub fn prompt_value(&self) -> Option<&str> {
        match &self.kind {
            ModalKind::Prompt { value, .. } => Some(value),
            _ => None,
        }
    }

    /// The prompt's custom-port toggle and its digits.
    pub fn prompt_port(&self) -> Option<(bool, &str)> {
        match &self.kind {
            ModalKind::Prompt {
                custom_port, port, ..
            } => Some((*custom_port, port)),
            _ => None,
        }
    }

    /// A question with one button per explicit choice; Cancel closes the dialog.
    pub fn choose(text: String, choices: Vec<(String, Message)>) -> Self {
        Self::titled(
            ModalKind::Choose {
                choices,
                cancel: Message::Modal(ModalMessage::Dismiss),
            },
            text,
        )
    }
}

/// Dialog events.
#[derive(Debug, Clone)]
pub enum ModalMessage {
    Dismiss,
    /// The prompt's text changed.
    PromptInput(String),
    /// The custom-port toggle changed.
    PromptCustomPort(bool),
    /// The custom-port field changed (digits only, at most five).
    PromptPortInput(String),
    /// D-pad up/down: flip the custom-port toggle.
    PromptTogglePort,
    /// Enter or the focused OK button.
    PromptSubmit,
    /// Cancel, Esc or the focused Cancel button.
    PromptCancel,
    /// D-pad left/up: OK.
    PromptPrevious,
    /// D-pad right/down: Cancel.
    PromptNext,
}

/// Width of the card.
const CARD_WIDTH: f32 = 440.0;

pub fn modal<'a>(kind: ModalKind, title: &str, body: &str, lang: &str) -> Element<'a, Message> {
    let title_color = match kind {
        ModalKind::Error => palette::ACCENT_HI,
        _ => palette::TEXT,
    };
    let ok = || {
        crate::ui::nav::tag(
            &crate::ui::nav::action_id("modal-ok"),
            button(text(tr(lang, "OK")))
                .style(theme::button_flat)
                .on_press(Message::Modal(ModalMessage::Dismiss))
                .into(),
        )
    };
    let mut content = column![
        text(title.to_string())
            .font(HEADING_SMALL)
            .size(18)
            .color(title_color),
        text(body.to_string()),
    ]
    .spacing(14);
    let buttons: Element<'a, Message> = match kind {
        ModalKind::Info | ModalKind::Error => row![ok()].spacing(8).into(),
        ModalKind::YesNo { yes, no } => row![
            crate::ui::nav::tag(
                &crate::ui::nav::action_id("modal-yes"),
                button(text(tr(lang, "Yes")))
                    .style(theme::button_play)
                    .on_press(yes)
                    .into(),
            ),
            crate::ui::nav::tag(
                &crate::ui::nav::action_id("modal-no"),
                button(text(tr(lang, "No")))
                    .style(theme::button_flat)
                    .on_press(no)
                    .into(),
            ),
        ]
        .spacing(8)
        .into(),
        ModalKind::Prompt {
            value,
            placeholder,
            choice,
            custom_port,
            port,
            ..
        } => {
            let code = text_input(&placeholder, &value)
                .font(theme::CODE_FONT)
                .id(PROMPT_FIELD)
                .on_input(|text| Message::Modal(ModalMessage::PromptInput(text)))
                .on_submit(Message::Modal(ModalMessage::PromptSubmit))
                .padding([6, 10])
                .width(Fill)
                .style(theme::text_input_dark);
            let mut first_row = row![].spacing(6);
            if custom_port {
                first_row = first_row.push(code).push(
                    text(":")
                        .font(theme::CODE_FONT)
                        .size(20)
                        .color(palette::TEXT_DIM),
                );
                first_row = first_row.push(
                    text_input("31333", &port)
                        .font(theme::CODE_FONT)
                        .id(PROMPT_PORT_FIELD)
                        .on_input(|text| Message::Modal(ModalMessage::PromptPortInput(text)))
                        .on_submit(Message::Modal(ModalMessage::PromptSubmit))
                        .padding([6, 10])
                        .width(90)
                        .style(theme::text_input_dark),
                );
            } else {
                first_row = first_row.push(code);
            }
            content = content
                .push(first_row)
                .push(crate::ui::nav::tag(
                    &crate::ui::nav::action_id("modal-custom-port"),
                    crate::ui::widgets::checkbox::toggle_row(
                        is_rtl(lang),
                        &tr(lang, "Custom port"),
                        custom_port,
                        Some(|on| Message::Modal(ModalMessage::PromptCustomPort(on))),
                        None,
                    ),
                ))
                .push(
                    text(tr(lang, "Invite code (20 characters)"))
                        .size(12)
                        .color(palette::MUTED),
                );
            if custom_port {
                content = content.push(
                    text(tr(lang, "Ask the host for the port"))
                        .size(12)
                        .color(palette::MUTED),
                );
            }
            let ok_style = if choice == PromptChoice::Ok {
                theme::button_play
            } else {
                theme::button_flat
            };
            let cancel_style = if choice == PromptChoice::Cancel {
                theme::button_play
            } else {
                theme::button_flat
            };
            row![
                crate::ui::nav::tag(
                    &crate::ui::nav::action_id("modal-ok"),
                    button(text(tr(lang, "OK")))
                        .style(ok_style)
                        .on_press(Message::Modal(ModalMessage::PromptSubmit))
                        .into(),
                ),
                crate::ui::nav::tag(
                    &crate::ui::nav::action_id("modal-cancel"),
                    button(text(tr(lang, "Cancel")))
                        .style(cancel_style)
                        .on_press(Message::Modal(ModalMessage::PromptCancel))
                        .into(),
                ),
            ]
            .spacing(8)
            .into()
        }
        ModalKind::Choose { choices, cancel } => {
            let mut list = column![].spacing(6);
            for (index, (label, message)) in choices.into_iter().enumerate() {
                list = list.push(crate::ui::nav::tag_line(
                    &format!("modal-choice:{index}"),
                    button(text(label))
                        .style(theme::button_flat)
                        .width(Fill)
                        .on_press(message)
                        .into(),
                ));
            }
            list.push(crate::ui::nav::tag(
                &crate::ui::nav::action_id("modal-cancel"),
                button(text(tr(lang, "Cancel")))
                    .style(theme::button_flat)
                    .on_press(cancel)
                    .into(),
            ))
            .into()
        }
    };
    let card = container(
        content
            .push(container(buttons).width(Fill).align_x(Right))
            .spacing(14),
    )
    .padding(20)
    .width(CARD_WIDTH)
    .style(theme::container_card);
    let layer = container(card)
        .width(Fill)
        .height(Fill)
        .align_x(Center)
        .align_y(Center)
        .style(|_| container::Style {
            background: Some(Background::Color(Color {
                a: 0.6,
                ..palette::BG
            })),
            ..container::Style::default()
        });
    // Swallows clicks so nothing under the dialog reacts.
    mouse_area(layer).on_press(Message::Noop).into()
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::APP_NAME;

    #[test]
    fn constructors_title_the_dialog_with_the_app_name() {
        let info = Modal::info("a".to_string());
        assert!(matches!(info.kind, ModalKind::Info));
        let error = Modal::error("b".to_string());
        assert!(matches!(error.kind, ModalKind::Error));
        let ask = Modal::ask("c".to_string(), Message::Noop, Message::Noop);
        assert!(matches!(ask.kind, ModalKind::YesNo { .. }));
        let confirm = Modal::confirm("d".to_string(), Message::Noop);
        match &confirm.kind {
            ModalKind::YesNo { yes, no } => {
                assert!(matches!(yes, Message::Noop));
                assert!(matches!(no, Message::Modal(ModalMessage::Dismiss)));
            }
            other => panic!("expected YesNo, got {other:?}"),
        }
        for (modal, text) in [(&info, "a"), (&error, "b"), (&ask, "c"), (&confirm, "d")] {
            assert_eq!(modal.title, APP_NAME);
            assert_eq!(modal.text, text);
        }
    }
}
