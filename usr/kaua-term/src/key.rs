// What a key of the keyboard is to a terminal's program: the one table between
// the compositor's key event and the encoder, for a tile (which sends the
// `KeyEvent` down to its terminal) and for the two console renderers (which
// write the bytes to /dev/consfeed).

use alloc::vec::Vec;
use kaua::{KeyCode, KeyEvent, Mods};

/// The bytes of one key event on a console. The cursor keys are always in their
/// normal form: the bytes are made ahead of the program's terminal, and nothing
/// tells this side of DECCKM.
pub fn key_bytes(code: u16, rune: u32, mods: u16, value: u32, out: &mut Vec<u8>) {
    if let Some(ev) = map_key(code, rune, mods, value) {
        crate::encode_key(&ev, false, out);
    }
}

/// Whether a parser reads ESC before this rune as Alt on it. `[` and `O` open a CSI and an SS3
/// there, so the app sees nothing and the next key is eaten as their parameter.
fn alt_reads_back(rune: u32) -> bool {
    (0x20..=0x7e).contains(&rune) && rune != 0x5b && rune != 0x4f
}

/// The tapestry event's modifier bits (keymap.rs MOD_SHIFT, MOD_CTRL, MOD_ALT).
const MOD_SHIFT: u16 = 1 << 0;
const MOD_CTRL: u16 = 1 << 1;
const MOD_ALT: u16 = 1 << 2;

const KEY_TAB: u16 = 15;

/// Map a tapestryd `TEV_KEY` (`code` = evdev keycode, `rune` = the composed
/// terminal rune, `value` 0=release/1=press/2=repeat) to a kaua `KeyEvent` for
/// the program in a tile (HALCYON.md 14.11.9) or on a console. `None` for a
/// release or an unencodable key.
///
/// tapestryd's keymap composes the rune (folds Ctrl -> control byte, resolves
/// shift; `keymap.rs::resolve`), so a char/control key passes through as
/// `Char(rune)` with only Alt left to say. `encode_key` then emits UTF-8, and an
/// ESC before it for Alt on a printable rune. ESC before anything else reads back
/// as Escape alone, which a modal application takes as a mode change. A rune-less
/// key (arrows / Home / End / page / Del / Ins, F1 to F12) maps to its `KeyCode`
/// with the modifiers held, so a tile's terminal encodes it honoring DECCKM and
/// names them in the sequence's own parameter. Shift+Tab composes the rune of a Tab and is a key
/// of its own to a terminal's program.
pub fn map_key(code: u16, rune: u32, mods: u16, value: u32) -> Option<KeyEvent> {
    if value == 0 {
        return None;
    }
    if code == KEY_TAB && mods & MOD_SHIFT != 0 {
        return Some(KeyEvent::new(KeyCode::BackTab));
    }
    if rune != 0 {
        let key = KeyCode::Char(char::from_u32(rune)?);
        return Some(if mods & MOD_ALT != 0 && alt_reads_back(rune) {
            KeyEvent::with(key, Mods::ALT)
        } else {
            KeyEvent::new(key)
        });
    }
    let kc = match code {
        103 => KeyCode::Up,
        108 => KeyCode::Down,
        106 => KeyCode::Right,
        105 => KeyCode::Left,
        102 => KeyCode::Home,
        107 => KeyCode::End,
        104 => KeyCode::PageUp,
        109 => KeyCode::PageDown,
        111 => KeyCode::Delete,
        110 => KeyCode::Insert,
        59..=68 => KeyCode::F((code - 58) as u8),
        87 | 88 => KeyCode::F((code - 76) as u8),
        _ => return None,
    };
    let mut held = Mods::NONE;
    for (bit, m) in [(MOD_SHIFT, Mods::SHIFT), (MOD_CTRL, Mods::CTRL), (MOD_ALT, Mods::ALT)] {
        if mods & bit != 0 {
            held |= m;
        }
    }
    Some(KeyEvent::with(kc, held))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_console_gets_the_bytes_of_the_key() {
        let bytes = |code, rune, mods, value| {
            let mut out = Vec::new();
            key_bytes(code, rune, mods, value, &mut out);
            out
        };
        assert_eq!(bytes(30, 0x61, 0, 1), b"a");
        assert_eq!(bytes(30, 0x61, 0, 2), b"a", "a repeat feeds");
        assert_eq!(bytes(30, 0x61, 0, 0), b"", "a release is silent");
        assert_eq!(bytes(30, 0xe9, 0, 1), "\u{e9}".as_bytes(), "a rune feeds as UTF-8");
        // The keymap has made these what the console's line discipline cooks.
        for rune in [0x03, 0x08, 0x09, 0x0d, 0x1b, 0x7f] {
            assert_eq!(bytes(30, rune, 0, 1), [rune as u8]);
        }
        let plain: [(u16, &[u8]); 12] = [
            (103, b"\x1b[A"), (108, b"\x1b[B"), (106, b"\x1b[C"), (105, b"\x1b[D"), (102, b"\x1b[H"), (107, b"\x1b[F"),
            (104, b"\x1b[5~"), (109, b"\x1b[6~"), (111, b"\x1b[3~"), (110, b"\x1b[2~"), (63, b"\x1b[15~"), (88, b"\x1b[24~"),
        ];
        for (code, seq) in plain {
            assert_eq!(bytes(code, 0, 0, 1), seq, "{code}");
        }
        assert_eq!(bytes(15, 9, 1, 1), b"\x1b[Z", "Shift+Tab");
        assert_eq!(bytes(106, 0, 2, 1), b"\x1b[1;5C", "Ctrl+Right");
        assert_eq!(bytes(25, 0x70, 4, 1), b"\x1bp", "Alt+p");
        assert_eq!(bytes(9999, 0, 0, 1), b"");
    }

    // map_key: the tile down-channel translation (14.11.9). A rune passes
    // through as Char (tapestryd already composed it -- Ctrl-folded, shift-
    // resolved); a rune-less nav key maps to its KeyCode so the kaua-term
    // honors DECCKM. A release or an unknown key is None.
    #[test]
    fn a_rune_keeps_alt_and_no_other_modifier() {
        // keymap.rs: shift 1, ctrl 2, alt 4, super 8. The rune already holds Shift and Ctrl.
        let p = |m| map_key(25, 0x70, m, 1);
        assert_eq!(p(0), Some(KeyEvent::new(KeyCode::Char('p'))));
        assert_eq!(p(1), Some(KeyEvent::new(KeyCode::Char('p'))));
        assert_eq!(p(2), Some(KeyEvent::new(KeyCode::Char('p'))));
        assert_eq!(p(8), Some(KeyEvent::new(KeyCode::Char('p'))));
        assert_eq!(p(4), Some(KeyEvent::with(KeyCode::Char('p'), Mods::ALT)));
        assert_eq!(p(4 | 1), Some(KeyEvent::with(KeyCode::Char('p'), Mods::ALT)));
        assert_eq!(map_key(25, 0x70, 4, 0), None);
    }

    /// Each key without a rune, with each set of modifiers, through the bytes a
    /// program reads and back: kaua sees the key that was pressed.
    #[test]
    fn a_key_without_a_rune_reaches_a_program_with_its_modifiers() {
        let read = |ev: &KeyEvent| {
            let (mut bytes, mut p) = (Vec::new(), kaua::input::Parser::new());
            crate::encode_key(ev, false, &mut bytes);
            let seen: Vec<KeyEvent> = bytes.iter().filter_map(|b| p.feed(*b)).collect();
            assert_eq!(seen.len(), 1, "{ev:?} is one key: {bytes:?}");
            seen[0]
        };
        let nav = [103, 108, 106, 105, 102, 107, 104, 109, 111, 110];
        let mut codes = Vec::new();
        for code in nav.into_iter().chain(59..=68).chain([87, 88]) {
            for mods in 0..16u16 {
                let ev = map_key(code, 0, mods, 1).expect("a key");
                assert_eq!(read(&ev), ev, "{code} with {mods:#x}");
                assert_eq!(ev.mods.contains(Mods::SHIFT), mods & 1 != 0);
                assert_eq!(ev.mods.contains(Mods::CTRL), mods & 2 != 0);
                assert_eq!(ev.mods.contains(Mods::ALT), mods & 4 != 0);
                assert_eq!(map_key(code, 0, mods, 2), Some(ev), "a repeat is the key again");
                assert_eq!(map_key(code, 0, mods, 0), None, "a release is none");
            }
            codes.push(map_key(code, 0, 0, 1).unwrap().code);
        }
        let f: Vec<KeyCode> = (1..=12).map(KeyCode::F).collect();
        assert_eq!(codes[10..], f[..], "F1 to F12, in order");
        assert_eq!(read(&map_key(15, 9, 1, 1).unwrap()).code, KeyCode::BackTab);
        assert_eq!(read(&map_key(15, 9, 0, 1).unwrap()).code, KeyCode::Tab);
    }

    #[test]
    fn alt_on_a_rune_kaua_would_read_as_escape_is_the_plain_key() {
        // Backspace, Enter, Tab, Ctrl-Alt-A, Delete and a rune past ASCII: ESC before any of
        // them comes back from the tile's parser as Esc, and Nora would leave Insert.
        // ESC [ and ESC O open a sequence, which eats the next key.
        for rune in [0x08, 0x0d, 0x09, 0x01, 0x7f, 0xe9, 0x5b, 0x4f] {
            let plain = Some(KeyEvent::new(KeyCode::Char(char::from_u32(rune).unwrap())));
            assert_eq!(map_key(14, rune, 4, 1), plain, "rune {rune:#x}");
        }
        for rune in [0x20, 0x7e, 0x5a, 0x5c, 0x4e, 0x50] {
            let alt = Some(KeyEvent::with(KeyCode::Char(char::from_u32(rune).unwrap()), Mods::ALT));
            assert_eq!(map_key(57, rune, 4, 1), alt, "rune {rune:#x}");
        }
    }

    #[test]
    fn map_key_release_is_none() {
        assert_eq!(map_key(30, 0x61, 0, 0), None); // 'a' release
    }

    #[test]
    fn map_key_rune_passes_through_as_char() {
        // a printable, a Ctrl-folded control rune, Enter, Tab, Esc, Backspace --
        // all arrive from tapestryd as the composed rune, so all are Char(rune).
        assert_eq!(
            map_key(30, 0x61, 0, 1),
            Some(KeyEvent::new(KeyCode::Char('a')))
        );
        assert_eq!(
            map_key(46, 0x03, 0, 1), // Ctrl-C -> 0x03
            Some(KeyEvent::new(KeyCode::Char('\u{3}')))
        );
        assert_eq!(
            map_key(28, 0x0d, 0, 1),
            Some(KeyEvent::new(KeyCode::Char('\r')))
        );
        assert_eq!(
            map_key(15, 0x09, 0, 1),
            Some(KeyEvent::new(KeyCode::Char('\t')))
        );
        assert_eq!(
            map_key(1, 0x1b, 0, 1),
            Some(KeyEvent::new(KeyCode::Char('\u{1b}')))
        );
        assert_eq!(
            map_key(14, 0x08, 0, 1), // Backspace -> 0x08
            Some(KeyEvent::new(KeyCode::Char('\u{8}')))
        );
        // Ctrl-D -> 0x04, the E2E logout key (ut reads it as EOF).
        assert_eq!(
            map_key(32, 0x04, 0, 1),
            Some(KeyEvent::new(KeyCode::Char('\u{4}')))
        );
    }

    #[test]
    fn map_key_nav_keys_map_to_keycodes() {
        assert_eq!(map_key(103, 0, 0, 1), Some(KeyEvent::new(KeyCode::Up)));
        assert_eq!(map_key(108, 0, 0, 1), Some(KeyEvent::new(KeyCode::Down)));
        assert_eq!(map_key(106, 0, 0, 1), Some(KeyEvent::new(KeyCode::Right)));
        assert_eq!(map_key(105, 0, 0, 1), Some(KeyEvent::new(KeyCode::Left)));
        assert_eq!(map_key(102, 0, 0, 1), Some(KeyEvent::new(KeyCode::Home)));
        assert_eq!(map_key(107, 0, 0, 1), Some(KeyEvent::new(KeyCode::End)));
        assert_eq!(map_key(104, 0, 0, 1), Some(KeyEvent::new(KeyCode::PageUp)));
        assert_eq!(map_key(109, 0, 0, 1), Some(KeyEvent::new(KeyCode::PageDown)));
        assert_eq!(map_key(111, 0, 0, 1), Some(KeyEvent::new(KeyCode::Delete)));
        assert_eq!(map_key(110, 0, 0, 1), Some(KeyEvent::new(KeyCode::Insert)));
    }

    #[test]
    fn map_key_unknown_runeless_is_none() {
        assert_eq!(map_key(9999, 0, 0, 1), None);
    }
}
