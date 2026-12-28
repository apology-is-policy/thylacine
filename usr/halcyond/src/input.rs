// Input policy: the held-feed queue + key translation + the modal key
// map. The feed machinery is aurora's #129/#135/#136 discipline carried
// over WITH its policy selftest arms -- here they are real host tests
// (the lib+bin split's whole point; aurora could only self-test in-guest).
//
// The contract (see aurora main.rs for the full case law): consfeed
// returns a SHORT count under back-pressure (the bytes are still ours);
// ONE write attempt per pass (a retry spin would wedge the renderer
// against a legitimately-stalled reader); drop the NEWEST over the bound
// (n_tty's rule -- a dropped prefix leaves a complete but DIFFERENT
// command); a negative return is an ERROR (clear + report), not
// back-pressure; and a non-empty queue must couple to a BOUNDED wait
// (a hidden surface receives no frame ticks).

use alloc::vec::Vec;
use kaua::{KeyCode, KeyEvent, Mods};

/// The held-input bound: ~8x the kernel ring; far past any human burst.
pub const FEED_PENDING_MAX: usize = 4096;
/// The bounded-wait nap while input is held (paces the pass rate, not a
/// per-pass retry).
pub const FEED_RETRY_MS: u64 = 50;

#[derive(PartialEq, Eq, Clone, Copy, Debug)]
pub enum FeedLoss {
    None,
    OverBound,
    WriteErr,
}

/// One drain attempt against an injected writer. Returns what was lost
/// and why (the #136 F5 split: an I/O failure must never read "backlog").
pub fn feed_drain_with(
    write: &mut dyn FnMut(&[u8]) -> i64,
    pending: &mut Vec<u8>,
    cap: usize,
    dropped: &mut u64,
) -> FeedLoss {
    if pending.is_empty() {
        return FeedLoss::None;
    }
    let n = write(pending.as_slice());
    if n < 0 {
        *dropped += pending.len() as u64;
        pending.clear();
        return FeedLoss::WriteErr;
    }
    let took = n as usize;
    if took >= pending.len() {
        pending.clear();
        return FeedLoss::None;
    }
    if took > 0 {
        pending.drain(..took);
    }
    if pending.len() > cap {
        let excess = pending.len() - cap;
        pending.truncate(cap);
        *dropped += excess as u64;
        return FeedLoss::OverBound;
    }
    FeedLoss::None
}

/// Must this pass bound its wait? (Non-empty queue <=> bounded wait.)
pub fn wait_is_bounded(held: usize) -> bool {
    held != 0
}

/// Translate one KEY event into terminal bytes (press + autorepeat feed;
/// release silent; runes as UTF-8; non-rune keys to the classic CSI
/// sequences ut's editor and Kaua parse). Aurora's table, shared intent.
pub fn key_bytes(code: u16, value: u32, rune: u32, out: &mut Vec<u8>) {
    if value == 0 {
        return;
    }
    if rune != 0 {
        if let Some(ch) = char::from_u32(rune) {
            let mut b = [0u8; 4];
            out.extend_from_slice(ch.encode_utf8(&mut b).as_bytes());
        }
        return;
    }
    let seq: &[u8] = match code {
        103 => b"\x1b[A",
        108 => b"\x1b[B",
        106 => b"\x1b[C",
        105 => b"\x1b[D",
        102 => b"\x1b[H",
        107 => b"\x1b[F",
        104 => b"\x1b[5~",
        109 => b"\x1b[6~",
        111 => b"\x1b[3~",
        110 => b"\x1b[2~",
        _ => return,
    };
    out.extend_from_slice(seq);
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
/// a tile's down-channel (HALCYON.md 14.11.9). `None` for a release or an
/// unencodable key.
///
/// tapestryd's keymap composes the rune (folds Ctrl -> control byte, resolves
/// shift; `keymap.rs::resolve`), so a char/control key passes through as
/// `Char(rune)` with only Alt left to say. The kaua-term's `encode_char` then
/// emits UTF-8, byte-identical to the console `key_bytes` rune arm above, and an
/// ESC before it for Alt on a printable rune. ESC before anything else reads back
/// as Escape alone, which a modal application takes as a mode change. A rune-less
/// key (arrows / Home / End / page / Del / Ins, F1 to F12) maps to its `KeyCode`
/// with the modifiers held, so the kaua-term re-encodes it honoring DECCKM (the
/// app-cursor fidelity the raw-byte console path cannot carry) and names them in
/// the sequence's own parameter. Shift+Tab composes the rune of a Tab and is a key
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

/// The transcript's two keyboard modes (HALCYON.md section 4: the
/// Helix-modal transcript). Esc leaves Insert; `i` returns to the
/// writable prompt (jumping the view to the bottom).
#[derive(PartialEq, Eq, Clone, Copy, Debug)]
pub enum Mode {
    Insert,
    Normal,
}

/// What a Normal-mode key asks of the view. Selection verbs arrive at
/// H-2d-4; v0 is navigation.
#[derive(PartialEq, Eq, Clone, Copy, Debug)]
pub enum NormalAct {
    None,
    ScrollLines(i32),
    ScrollHalfPage(i32),
    Top,
    Bottom,
    ToInsert,
    /// `v`: toggle the selection anchor.
    ToggleSelect,
    /// `y`: yank the selected rows.
    Yank,
    /// `p`: paste the yank register into the prompt (returns to Insert).
    Paste,
    /// Esc in Normal: collapse the selection to the cursor.
    Collapse,
    /// `w` / `b`: select the next / previous obj run (H-3c).
    NextRun,
    PrevRun,
    /// Enter: open the verb menu for the selected obj run (H-3c).
    Act,
}

/// Map a Normal-mode key (rune-first, then code) to its action.
/// Positive scroll = toward older content (up).
pub fn normal_key(code: u16, rune: u32) -> NormalAct {
    match rune {
        0x6a => NormalAct::ScrollLines(-1),           // j: down (newer)
        0x6b => NormalAct::ScrollLines(1),            // k: up (older)
        0x64 | 0x04 => NormalAct::ScrollHalfPage(-1), // d / ctrl-d
        0x75 | 0x15 => NormalAct::ScrollHalfPage(1),  // u / ctrl-u
        0x67 => NormalAct::Top,                       // g (gg collapsed to one press in v0)
        0x47 => NormalAct::Bottom,                    // G
        0x69 => NormalAct::ToInsert,                  // i
        0x76 => NormalAct::ToggleSelect,              // v
        0x79 => NormalAct::Yank,                      // y
        0x70 => NormalAct::Paste,                     // p
        0x1b => NormalAct::Collapse,                  // Esc
        0x77 => NormalAct::NextRun,                   // w
        0x62 => NormalAct::PrevRun,                   // b
        0x0d | 0x0a => NormalAct::Act,                // Enter
        _ => match code {
            103 => NormalAct::ScrollLines(1),     // Up
            108 => NormalAct::ScrollLines(-1),    // Down
            104 => NormalAct::ScrollHalfPage(1),  // PgUp
            109 => NormalAct::ScrollHalfPage(-1), // PgDn
            102 => NormalAct::Top,                // Home
            107 => NormalAct::Bottom,             // End
            _ => NormalAct::None,
        },
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec::Vec;

    // Aurora's #129/#135/#136 selftest arms (a)-(f), as host tests.

    #[test]
    fn full_accept_empties() {
        let mut q: Vec<u8> = Vec::new();
        let mut dropped = 0u64;
        q.extend_from_slice(b"abcd");
        let mut seen: Vec<Vec<u8>> = Vec::new();
        let mut w = |b: &[u8]| {
            seen.push(b.to_vec());
            4i64
        };
        assert_eq!(
            feed_drain_with(&mut w, &mut q, 8, &mut dropped),
            FeedLoss::None
        );
        assert!(q.is_empty());
        assert_eq!(seen[0].as_slice(), b"abcd");
        assert_eq!(dropped, 0);
    }

    #[test]
    fn zero_accept_loses_nothing() {
        let mut q: Vec<u8> = Vec::new();
        let mut dropped = 0u64;
        q.extend_from_slice(b"abcd");
        let mut w = |_: &[u8]| 0i64;
        assert_eq!(
            feed_drain_with(&mut w, &mut q, 8, &mut dropped),
            FeedLoss::None
        );
        assert_eq!(q.as_slice(), b"abcd");
        assert_eq!(dropped, 0);
    }

    #[test]
    fn partial_accept_keeps_order() {
        let mut q: Vec<u8> = Vec::new();
        let mut dropped = 0u64;
        q.extend_from_slice(b"abcd");
        let mut w = |_: &[u8]| 2i64;
        assert_eq!(
            feed_drain_with(&mut w, &mut q, 8, &mut dropped),
            FeedLoss::None
        );
        assert_eq!(q.as_slice(), b"cd");
    }

    #[test]
    fn over_bound_drops_newest_and_reports() {
        let mut q: Vec<u8> = Vec::new();
        let mut dropped = 0u64;
        q.extend_from_slice(b"0123456789AB");
        let mut w = |_: &[u8]| 0i64;
        assert_eq!(
            feed_drain_with(&mut w, &mut q, 8, &mut dropped),
            FeedLoss::OverBound
        );
        assert_eq!(
            q.as_slice(),
            b"01234567",
            "the newest went, the oldest survive"
        );
        assert_eq!(dropped, 4);
    }

    #[test]
    fn write_error_clears_and_reports_as_error() {
        let mut q: Vec<u8> = Vec::new();
        let mut dropped = 0u64;
        q.extend_from_slice(b"abcd");
        let mut w = |_: &[u8]| -1i64;
        assert_eq!(
            feed_drain_with(&mut w, &mut q, 8, &mut dropped),
            FeedLoss::WriteErr
        );
        assert!(q.is_empty());
        assert_eq!(dropped, 4);
    }

    #[test]
    fn pacing_couples_to_held() {
        assert!(!wait_is_bounded(0));
        assert!(wait_is_bounded(1));
        assert!(wait_is_bounded(FEED_PENDING_MAX));
    }

    #[test]
    fn key_translation() {
        let mut out = Vec::new();
        key_bytes(30, 0, 0x61, &mut out);
        assert!(out.is_empty(), "release is silent");
        key_bytes(30, 1, 0x61, &mut out);
        assert_eq!(out.as_slice(), b"a");
        out.clear();
        key_bytes(103, 1, 0, &mut out);
        assert_eq!(out.as_slice(), b"\x1b[A");
        out.clear();
        key_bytes(30, 1, 0xe9, &mut out);
        assert_eq!(out.as_slice(), "\u{e9}".as_bytes(), "runes feed as UTF-8");
    }

    #[test]
    fn normal_mode_map() {
        assert_eq!(normal_key(0, 0x6b), NormalAct::ScrollLines(1));
        assert_eq!(normal_key(0, 0x6a), NormalAct::ScrollLines(-1));
        assert_eq!(normal_key(0, 0x69), NormalAct::ToInsert);
        assert_eq!(normal_key(0, 0x77), NormalAct::NextRun);
        assert_eq!(normal_key(0, 0x62), NormalAct::PrevRun);
        assert_eq!(normal_key(28, 0x0d), NormalAct::Act);
        assert_eq!(normal_key(0, 0x47), NormalAct::Bottom);
        assert_eq!(normal_key(104, 0), NormalAct::ScrollHalfPage(1));
        assert_eq!(normal_key(0, 0x76), NormalAct::ToggleSelect);
        assert_eq!(normal_key(0, 0x79), NormalAct::Yank);
        assert_eq!(normal_key(0, 0x70), NormalAct::Paste);
        assert_eq!(normal_key(0, 0x1b), NormalAct::Collapse);
        assert_eq!(normal_key(0, 0x7a), NormalAct::None);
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
            kaua_term::encode_key(ev, false, &mut bytes);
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
            map_key(14, 0x08, 0, 1), // Backspace -> 0x08 (matches the console key_bytes arm)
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
