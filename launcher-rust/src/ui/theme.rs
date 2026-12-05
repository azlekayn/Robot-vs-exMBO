//! Palette, fonts, widget styles, the zoom rule and the right-to-left mirror of the launcher.

use iced::alignment::Horizontal;
use iced::font::Family;
use iced::widget::{button, checkbox, container, pick_list, text, text_input};
use iced::{Background, Border, Color, Font, Padding, Size, Theme};

use crate::core::options::ui_scale_choice;
use crate::ui::app::WINDOW_SIZE;

/// Colours of the launcher (spec section 3.3).
pub mod palette {
    use iced::Color;

    /// Night blue behind everything, then the panels and cards over it.
    pub const BG: Color = Color::from_rgb8(0x07, 0x0a, 0x12);
    pub const PANEL: Color = Color::from_rgb8(0x0d, 0x14, 0x20);
    pub const CARD: Color = Color::from_rgb8(0x13, 0x1c, 0x2b);
    pub const LINE: Color = Color::from_rgb8(0x22, 0x30, 0x4a);
    pub const TEXT: Color = Color::from_rgb8(0xe8, 0xf1, 0xff);
    pub const MUTED: Color = Color::from_rgb8(0x8f, 0xa6, 0xc2);
    /// The blue suit's beam: PLAY, the selected tab, the hairline under a heading.
    pub const ACCENT: Color = Color::from_rgb8(0x1f, 0x6f, 0xe0);
    pub const ACCENT_HI: Color = Color::from_rgb8(0x4c, 0x9d, 0xff);
    /// Values in a table, one step below TEXT.
    pub const TEXT_DIM: Color = Color::from_rgb8(0xc3, 0xd4, 0xe8);
    /// The red suit's pink, for what must stand out from the blue (Ok chips, unlocked trophies).
    pub const HIGHLIGHT: Color = Color::from_rgb8(0xff, 0x5f, 0x9e);
    /// iced's own success and warning colours (checkbox ticks, destructive buttons).
    pub const OK: Color = Color::from_rgb8(0x2e, 0xcc, 0x9b);
    pub const WARN: Color = Color::from_rgb8(0xff, 0xb3, 0x47);
}

use palette::{ACCENT, ACCENT_HI, BG, CARD, LINE, MUTED, PANEL, TEXT};

/// Mockup `.input`: its background, its edge, and the text of an empty field.
const INPUT_BG: Color = Color::from_rgb8(0x0a, 0x10, 0x1a);
const INPUT_LINE: Color = Color::from_rgb8(0x1e, 0x2b, 0x40);
const INPUT_PLACEHOLDER: Color = Color::from_rgb8(0x5c, 0x6f, 0x8c);
/// A hovered field's edge (mockup `#langbtn:hover`).
const LINE_HOVER: Color = Color::from_rgb8(0x35, 0x4a, 0x67);

/// Page titles and the PLAY button: Rajdhani Bold (OFL), a condensed squared techno face for the
/// suit's stencilled lettering. Latin only: other scripts fall back to the system's fonts.
pub const HEADING: Font = Font {
    family: Family::Name("Rajdhani"),
    weight: iced::font::Weight::Bold,
    ..Font::DEFAULT
};
/// Tabs and section headings: Rajdhani SemiBold.
pub const HEADING_SMALL: Font = Font {
    family: Family::Name("Rajdhani"),
    weight: iced::font::Weight::Semibold,
    ..Font::DEFAULT
};
/// Everything else: Alegreya Sans (OFL), bundled so the text looks the same on Windows, Linux and
/// the Steam Deck. Arabic, Chinese, Japanese and Korean fall back to the system's fonts.
pub const UI_FONT: Font = Font {
    family: Family::Name("Alegreya Sans"),
    ..Font::DEFAULT
};
pub const MONO_FONT: Font = Font::MONOSPACE;
/// The invite and room codes: JetBrains Mono (OFL), bundled as a small subset with a dotted zero,
/// a flagged 1, a tailed l and distinct S/5, Z/2, B/8 and G/6. The dashes and underscore are in
/// the subset for the grouped code and the `____-____` placeholder.
pub const CODE_FONT: Font = Font {
    family: Family::Name("JetBrains Mono"),
    ..Font::DEFAULT
};
/// Digits in a code, an extra cue beside the letterforms. ACCENT_HI keeps ≥4.5:1 on every surface.
pub const CODE_DIGIT: Color = palette::ACCENT_HI;
/// The code's dash separators: dimmer than the letters, still ≥4.5:1 on every surface.
pub const CODE_DASH: Color = palette::MUTED;

/// The embedded faces, to hand to `iced::application(...).font(...)`.
pub fn font_bytes() -> [&'static [u8]; 5] {
    [
        include_bytes!("../../assets/Rajdhani-Bold.ttf"),
        include_bytes!("../../assets/Rajdhani-SemiBold.ttf"),
        include_bytes!("../../assets/AlegreyaSans-Regular.ttf"),
        include_bytes!("../../assets/AlegreyaSans-Medium.ttf"),
        include_bytes!("../../assets/JetBrainsMono-Code.ttf"),
    ]
}

pub fn theme() -> Theme {
    Theme::custom(
        crate::APP_NAME.to_string(),
        iced::theme::Palette {
            background: BG,
            text: TEXT,
            primary: ACCENT,
            success: palette::OK,
            warning: palette::WARN,
            danger: ACCENT_HI,
        },
    )
}

fn border(color: Color) -> Border {
    Border {
        color,
        width: 1.0,
        radius: 4.0.into(),
    }
}

pub fn button_play(_theme: &Theme, status: button::Status) -> button::Style {
    let fill = match status {
        button::Status::Hovered | button::Status::Pressed => ACCENT_HI,
        _ => ACCENT,
    };
    let text_color = match status {
        button::Status::Disabled => MUTED,
        _ => TEXT,
    };
    button::Style {
        background: Some(Background::Color(fill)),
        text_color,
        border: Border {
            radius: 4.0.into(),
            ..Border::default()
        },
        ..button::Style::default()
    }
}

/// `color` at `opacity` of its own alpha (the Home block behind a wide drawer).
pub fn faded(color: Color, opacity: f32) -> Color {
    color.scale_alpha(opacity)
}

/// `style` with its fill, text and border at `opacity` of their own alpha.
pub fn faded_button(style: button::Style, opacity: f32) -> button::Style {
    button::Style {
        background: style
            .background
            .map(|background| background.scale_alpha(opacity)),
        text_color: faded(style.text_color, opacity),
        border: Border {
            color: faded(style.border.color, opacity),
            ..style.border
        },
        ..style
    }
}

pub fn button_flat(_theme: &Theme, status: button::Status) -> button::Style {
    let edge = match status {
        button::Status::Hovered | button::Status::Pressed => ACCENT_HI,
        _ => LINE,
    };
    button::Style {
        background: Some(Background::Color(CARD)),
        text_color: if matches!(status, button::Status::Disabled) {
            MUTED
        } else {
            TEXT
        },
        border: border(edge),
        ..button::Style::default()
    }
}

/// A page tab; the underline of the active one is drawn by the tab bar.
pub fn tab(active: bool) -> impl Fn(&Theme, button::Status) -> button::Style {
    move |_theme, status| {
        let hovered = matches!(status, button::Status::Hovered | button::Status::Pressed);
        button::Style {
            background: active.then_some(Background::Color(CARD)),
            text_color: if active || hovered { ACCENT_HI } else { MUTED },
            border: Border::default(),
            ..button::Style::default()
        }
    }
}

pub fn container_panel(_theme: &Theme) -> container::Style {
    container::Style {
        background: Some(Background::Color(PANEL)),
        text_color: Some(TEXT),
        ..container::Style::default()
    }
}

pub fn container_card(_theme: &Theme) -> container::Style {
    container::Style {
        background: Some(Background::Color(CARD)),
        text_color: Some(TEXT),
        border: border(LINE),
        ..container::Style::default()
    }
}

pub fn checkbox_red(_theme: &Theme, status: checkbox::Status) -> checkbox::Style {
    let (checked, hovered) = match status {
        checkbox::Status::Active { is_checked } | checkbox::Status::Disabled { is_checked } => {
            (is_checked, false)
        }
        checkbox::Status::Hovered { is_checked } => (is_checked, true),
    };
    let edge = if checked || hovered { ACCENT_HI } else { LINE };
    checkbox::Style {
        background: Background::Color(if checked { ACCENT } else { CARD }),
        icon_color: TEXT,
        border: border(edge),
        text_color: Some(TEXT),
    }
}

pub fn pick_list_dark(_theme: &Theme, status: pick_list::Status) -> pick_list::Style {
    let edge = match status {
        pick_list::Status::Active => LINE,
        _ => ACCENT_HI,
    };
    pick_list::Style {
        text_color: TEXT,
        placeholder_color: MUTED,
        handle_color: MUTED,
        background: Background::Color(CARD),
        border: border(edge),
    }
}

/// Mockup `.input`: the folder fields.
pub fn text_input_dark(_theme: &Theme, status: text_input::Status) -> text_input::Style {
    let edge = match status {
        text_input::Status::Focused { .. } => ACCENT_HI,
        text_input::Status::Hovered => LINE_HOVER,
        _ => INPUT_LINE,
    };
    text_input::Style {
        background: Background::Color(INPUT_BG),
        border: Border {
            color: edge,
            width: 1.0,
            radius: 3.0.into(),
        },
        icon: MUTED,
        placeholder: INPUT_PLACEHOLDER,
        value: palette::TEXT_DIM,
        selection: ACCENT,
    }
}

pub fn text_muted(_theme: &Theme) -> text::Style {
    text::Style { color: Some(MUTED) }
}

/// Zoom factor of the stored GUI Scale, in screen pixels per logical pixel whatever the desktop's
/// scale (R90): 1x or 1.5x, or `None` for Auto (`options::ui_scale_choice` maps an older file's
/// values).
pub fn ui_scale(mode: &str) -> Option<f32> {
    match ui_scale_choice(mode) {
        "1" => Some(1.0),
        "1.5" => Some(1.5),
        _ => None,
    }
}

/// GUI Scale Auto: the desktop's own scale, at most what keeps the 1280 × 800 window within the
/// 90 % of the monitor (`monitor_px`, in screen pixels) that `fitted_window` allows, and never
/// below 1x.
pub fn auto_zoom(desktop_scale: f32, monitor_px: Option<Size>) -> f32 {
    let fit = monitor_px.map_or(f32::INFINITY, |monitor| {
        (0.9 * monitor.width / WINDOW_SIZE.width).min(0.9 * monitor.height / WINDOW_SIZE.height)
    });
    if !desktop_scale.is_finite() || desktop_scale <= 0.0 {
        return 1.0;
    }
    // `min` and `max` drop a NaN fit, so a bogus monitor leaves the desktop's scale.
    desktop_scale.min(fit).max(1.0)
}

/// The zoom of the stored GUI Scale on this desktop and monitor (`auto_zoom` for Auto).
pub fn zoom(mode: &str, desktop_scale: f32, monitor_px: Option<Size>) -> f32 {
    ui_scale(mode).unwrap_or_else(|| auto_zoom(desktop_scale, monitor_px))
}

/// The scale factor iced applies on top of the desktop's own (which it already draws at), so the
/// interface shows at `scale` screen pixels per logical pixel.
pub fn window_zoom(scale: f32, desktop_scale: f32) -> f32 {
    if desktop_scale > 0.0 {
        scale / desktop_scale
    } else {
        scale
    }
}

/// `side` as a right-to-left language shows it: left and right swap.
pub fn mirror_x(side: Horizontal, rtl: bool) -> Horizontal {
    match side {
        Horizontal::Left if rtl => Horizontal::Right,
        Horizontal::Right if rtl => Horizontal::Left,
        side => side,
    }
}

/// `padding` as a right-to-left language shows it: the left and right sides swap.
pub fn mirror_padding(padding: Padding, rtl: bool) -> Padding {
    if rtl {
        Padding {
            left: padding.right,
            right: padding.left,
            ..padding
        }
    } else {
        padding
    }
}
#[cfg(test)]
mod tests {
    use super::*;

    fn hex(c: iced::Color) -> String {
        let [r, g, b, _] = c.into_rgba8();
        format!("#{r:02x}{g:02x}{b:02x}")
    }

    #[test]
    fn palette_matches_the_mecha_look() {
        let expected = [
            (palette::BG, "#070a12"),
            (palette::PANEL, "#0d1420"),
            (palette::CARD, "#131c2b"),
            (palette::LINE, "#22304a"),
            (palette::TEXT, "#e8f1ff"),
            (palette::MUTED, "#8fa6c2"),
            (palette::ACCENT, "#1f6fe0"),
            (palette::ACCENT_HI, "#4c9dff"),
            (palette::TEXT_DIM, "#c3d4e8"),
            (palette::HIGHLIGHT, "#ff5f9e"),
        ];
        for (color, spec) in expected {
            assert_eq!(hex(color), spec);
        }
    }

    #[test]
    fn a_faded_button_keeps_its_colours_at_the_opacity() {
        let style = faded_button(button_flat(&theme(), button::Status::Active), 0.35);
        assert_eq!(
            style.background,
            Some(Background::Color(CARD.scale_alpha(0.35)))
        );
        assert_eq!(style.text_color, TEXT.scale_alpha(0.35));
        assert_eq!(style.border.color, LINE.scale_alpha(0.35));
        assert_eq!(faded(MUTED, 0.35), MUTED.scale_alpha(0.35));
    }

    #[test]
    fn ui_scale_rules() {
        // 1x and 1.5x are absolute on any desktop (`window_zoom` leaves the desktop's own scale
        // out); an older file's "2" is 1.5x. Auto (the default) has no fixed zoom.
        assert_eq!(ui_scale("1"), Some(1.0));
        assert_eq!(ui_scale("1.5"), Some(1.5));
        assert_eq!(ui_scale("2"), Some(1.5));
        assert_eq!(ui_scale("auto"), None);
        assert_eq!(ui_scale("bogus"), None);
        assert_eq!(ui_scale(""), None);
    }

    #[test]
    fn auto_zoom_follows_the_desktop_and_fits_the_screen() {
        let px = |w, h| Some(Size::new(w, h));
        // A Retina Mac (2x, 2940 × 1912): the desktop's 2x, the window still fits.
        assert_eq!(auto_zoom(2.0, px(2940.0, 1912.0)), 2.0);
        // A 4K monitor at 150 %.
        assert_eq!(auto_zoom(1.5, px(3840.0, 2160.0)), 1.5);
        // A 1080p laptop at 125 %: 800 × 1.25 would not fit in 90 % of 1080, so 1.215.
        assert!((auto_zoom(1.25, px(1920.0, 1080.0)) - 1.215).abs() < 1e-6);
        // 100 % desktops and screens too small for 1280 × 800 stay at 1x.
        assert_eq!(auto_zoom(1.0, px(1920.0, 1080.0)), 1.0);
        assert_eq!(auto_zoom(1.5, px(1366.0, 768.0)), 1.0);
        // Before the monitor is known, the desktop's scale alone; a bogus scale is 1x.
        assert_eq!(auto_zoom(2.0, None), 2.0);
        assert_eq!(auto_zoom(0.0, None), 1.0);
        assert_eq!(auto_zoom(f32::NAN, px(1920.0, 1080.0)), 1.0);
    }

    #[test]
    fn zoom_is_the_chosen_scale_or_auto() {
        let monitor = Some(Size::new(2940.0, 1912.0));
        assert_eq!(zoom("1", 2.0, monitor), 1.0);
        assert_eq!(zoom("1.5", 2.0, monitor), 1.5);
        assert_eq!(zoom("auto", 2.0, monitor), 2.0);
    }

    fn relative_luminance(color: Color) -> f32 {
        let channel = |value: f32| {
            if value <= 0.04045 {
                value / 12.92
            } else {
                ((value + 0.055) / 1.055).powf(2.4)
            }
        };
        0.2126 * channel(color.r) + 0.7152 * channel(color.g) + 0.0722 * channel(color.b)
    }

    fn contrast(a: Color, b: Color) -> f32 {
        let (a, b) = (relative_luminance(a), relative_luminance(b));
        let (high, low) = if a > b { (a, b) } else { (b, a) };
        (high + 0.05) / (low + 0.05)
    }

    #[test]
    fn code_colours_stay_readable_on_every_surface() {
        for background in [palette::BG, palette::PANEL, palette::CARD, INPUT_BG] {
            assert!(
                contrast(CODE_DIGIT, background) >= 4.5,
                "digits {CODE_DIGIT:?} on {background:?}: {}",
                contrast(CODE_DIGIT, background)
            );
            assert!(
                contrast(palette::TEXT, background) >= 4.5,
                "letters on {background:?}: {}",
                contrast(palette::TEXT, background)
            );
            assert!(
                contrast(CODE_DASH, background) >= 4.5,
                "dashes on {background:?}: {}",
                contrast(CODE_DASH, background)
            );
        }
    }

    #[test]
    fn fonts_are_embedded() {
        for bytes in font_bytes() {
            assert!(!bytes.is_empty());
            assert!(bytes.starts_with(&[0, 1, 0, 0]) || bytes.starts_with(b"true"));
        }
    }
}
