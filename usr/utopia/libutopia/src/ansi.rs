// libutopia::ansi -- ANSI SGR escape emission for the Pale Fire palette.
//
// Per UTOPIA-VISUAL.md section 4.3 -- 24-bit colour escapes
// (`ESC[38;2;R;G;Bm` foreground, `ESC[48;2;R;G;Bm` background,
// `ESC[0m` reset). Capability detection is deferred to v1.x;
// v1.0 emits unconditionally per UTOPIA-VISUAL.md section 4.4
// (terminals that don't grok 24-bit colour degrade in their
// own way).
//
// All emission goes through alloc::string::String -- libutopia is
// no_std + alloc, and the consumer (`ut`, a future coreutil) hands the
// rendered bytes to whatever stdout it uses (libthyla_rs::t_putstr,
// libthyla_rs::io::Write on Stdio, ...).

use crate::palette::{rgb_of, Rgb, Role};
use alloc::format;
use alloc::string::String;

/// The ANSI reset sequence -- `ESC[0m`. Every coloured emission ends
/// with this so colour cannot bleed into subsequent output.
pub const RESET: &str = "\x1b[0m";

/// Compose an ANSI foreground 24-bit colour escape for the given RGB.
/// Returns a heap String; the caller writes it to stdout.
///
/// Format per ECMA-48: `ESC[38;2;R;G;Bm`.
pub fn fg_seq(rgb: Rgb) -> String {
    format!("\x1b[38;2;{};{};{}m", rgb.r, rgb.g, rgb.b)
}

/// Compose an ANSI background 24-bit colour escape for the given RGB.
/// Format per ECMA-48: `ESC[48;2;R;G;Bm`.
pub fn bg_seq(rgb: Rgb) -> String {
    format!("\x1b[48;2;{};{};{}m", rgb.r, rgb.g, rgb.b)
}

/// Wrap `text` with the role's FG escape + reset, returning a fresh
/// String. Common case: emit a path segment in Path colour, the `⊢`
/// glyph in Glyph colour, etc.
pub fn fg(role: Role, text: &str) -> String {
    fg_rgb(rgb_of(role), text)
}

/// `fg` for a RESOLVED colour rather than a role -- the prompt's inks when a
/// Halcyon session hands them down (`palette::PromptRoles`). Same bytes:
/// the 24-bit FG escape, the text, the reset.
pub fn fg_rgb(rgb: Rgb, text: &str) -> String {
    let mut out = fg_seq(rgb);
    out.push_str(text);
    out.push_str(RESET);
    out
}

/// Wrap `text` with the role's BG escape + reset, returning a fresh
/// String. Reserved -- disciplined v1.0 programs do not emit BG
/// explicitly (the terminal renders the bg of every cell already).
pub fn bg(role: Role, text: &str) -> String {
    let rgb = rgb_of(role);
    let mut out = bg_seq(rgb);
    out.push_str(text);
    out.push_str(RESET);
    out
}

/// A name, or another text that is not the shell's own, as a line of the shell's shows
/// it: a control character would move the terminal, so it is a `?`.
pub fn shown(text: &str) -> String {
    text.chars().map(|c| if c.is_control() { '?' } else { c }).collect()
}

/// The cells of each letter of `s`, one or two, as our terminal counts them
/// (`vt::char_width`). A mark that joins the letter before it has none and is no letter
/// of its own. A CSI escape, `ESC [` with its parameter bytes 0x30..=0x3f, intermediate
/// bytes 0x20..=0x2f and final byte, is passed over. Other escapes (OSC, DCS) are not
/// recognized: nothing that is measured holds one.
pub fn letters(s: &str) -> impl Iterator<Item = u8> + '_ {
    let mut chars = s.chars().peekable();
    core::iter::from_fn(move || loop {
        let c = chars.next()?;
        if c == '\x1b' && chars.peek() == Some(&'[') {
            chars.next();
            while chars.next_if(|c| ('\x20'..='\x3f').contains(c)).is_some() {}
            chars.next();
            continue;
        }
        match vt::char_width(c) {
            0 => {}
            w => return Some(w as u8),
        }
    })
}

/// The cells that `s` takes on a row without an end. Used by the line editor for the
/// cursor's place and by the prompt.
pub fn visible_width(s: &str) -> usize {
    letters(s).map(usize::from).sum()
}

#[cfg(test)]
mod width_tests {
    use super::*;

    #[test]
    fn plain_ascii_width() {
        assert_eq!(visible_width("hello"), 5);
        assert_eq!(visible_width(""), 0);
    }

    #[test]
    fn csi_escape_is_zero_width() {
        assert_eq!(visible_width("\x1b[38;2;255;255;255m"), 0);
        assert_eq!(visible_width("\x1b[0m"), 0);
    }

    #[test]
    fn wrapped_text_yields_inner_width() {
        let s = fg(Role::Glyph, "x");
        // fg wraps with CSI + 'x' + RESET; visible width is 1.
        assert_eq!(visible_width(&s), 1);
    }

    #[test]
    fn pale_fire_banner_visible_width() {
        // The U-3 banner shape: ESC[<rgb>m ⊢ ESC[0m
        // The turnstile is 1 visible column.
        let s = fg(Role::Glyph, "\u{22a2}");
        assert_eq!(visible_width(&s), 1);
    }

    #[test]
    fn utf8_multibyte_counts_one() {
        // "é" is 2 bytes UTF-8 but 1 column.
        assert_eq!(visible_width("é"), 1);
        assert_eq!(visible_width("héllo"), 5);
        assert_eq!(visible_width("he\u{301}llo"), 5, "an accent of its own");
        assert_eq!(visible_width("a日本b"), 6);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn fg_seq_matches_scripture() {
        // UTOPIA-VISUAL.md section 4 -- 24-bit colour escape format.
        // Path RGB 0x88 0x98 0xb4 -> 136 152 180 decimal.
        assert_eq!(fg_seq(Rgb::new(0x88, 0x98, 0xb4)),
                   "\x1b[38;2;136;152;180m");
    }

    #[test]
    fn bg_seq_matches_scripture() {
        // Background RGB 0x0e 0x10 0x18 -> 14 16 24 decimal.
        assert_eq!(bg_seq(Rgb::new(0x0e, 0x10, 0x18)),
                   "\x1b[48;2;14;16;24m");
    }

    #[test]
    fn fg_wraps_with_reset() {
        let s = fg(Role::Glyph, "\u{22a2}");
        // The wrapping shape: ESC[...m<text>ESC[0m
        assert!(s.starts_with("\x1b[38;2;"));
        assert!(s.contains("\u{22a2}"));
        assert!(s.ends_with("\x1b[0m"));
    }

    #[test]
    fn reset_is_canonical() {
        assert_eq!(RESET, "\x1b[0m");
    }
}
