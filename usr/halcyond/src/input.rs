// Input policy: the held-feed queue + key translation + the keys of a
// transcript under inspection. The feed machinery is aurora's #129/#135/#136 discipline carried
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

use crate::inspect::Motion;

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

/// The tapestry event's modifier bits (keymap.rs).
const MOD_SHIFT: u16 = 1 << 0;
const MOD_CTRL: u16 = 1 << 1;
pub(crate) const MOD_ALT: u16 = 1 << 2;

/// Whether a key asks to read whatever has the screen, a full-screen program's
/// too: Ctrl+Shift+Escape. No binding of the compositor's can be this one:
/// they all have Super, and no key pressed with that reaches a tile.
pub fn inspects(code: u16, mods: u16) -> bool {
    code == 1 && mods & (MOD_SHIFT | MOD_CTRL | MOD_ALT) == MOD_SHIFT | MOD_CTRL
}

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
/// as Escape alone, which a modal application takes as a mode change. A rune-less nav
/// key (arrows / Home / End / page / Del / Ins -- the same evdev table as
/// `key_bytes`) maps to its `KeyCode`, so the kaua-term re-encodes it honoring
/// DECCKM (the app-cursor fidelity the raw-byte console path cannot carry).
pub fn map_key(code: u16, rune: u32, mods: u16, value: u32) -> Option<KeyEvent> {
    if value == 0 {
        return None;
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
        _ => return None,
    };
    Some(KeyEvent::new(kc))
}

/// The key by which ut fetches the session clipboard into its line (vote 52):
/// it carries none of the text.
pub fn paste_key() -> KeyEvent {
    KeyEvent::with(KeyCode::Char('p'), Mods::ALT)
}

/// What a key asks of an inspected transcript (NOR and VIS,
/// docs/HALCYON-INTERACTION.md section 5).
#[derive(PartialEq, Eq, Clone, Copy, Debug)]
pub enum Act {
    Nothing,
    /// Move so many times.
    Move(Motion, usize),
    /// To this row, counting from 1.
    Row(usize),
    /// So many displayed lines, or half pages of them, down when positive.
    Lines(i32),
    HalfPages(i32),
    /// Start or end a selection.
    Select,
    /// Let go of the selection.
    Escape,
    /// Take a text to search for.
    Ask,
    /// To the match so many further on, back when negative.
    Find(i32),
    /// Copy to the register of this text, and paste that.
    Yank,
    Paste,
    /// Copy to the session clipboard, and paste that at the prompt.
    ClipCopy,
    ClipPaste,
    /// Back to the live prompt.
    Insert,
    /// The menu of the object at the caret.
    Open,
    /// A key that edits, and this text cannot be edited.
    ReadOnly,
}

/// The most a count can say, Nora's.
const COUNT_MAX: u32 = 100_000;
/// Stands for the Home key, whose `0` would be a digit after another: a
/// character no key types.
const HOME: char = '\u{10fffe}';

/// The key whose press was the reader's. Its repeats are the reader's too
/// until it comes up: the one that ended an inspection goes on to type nothing.
#[derive(Clone, Copy, Debug, Default)]
pub struct HeldKey(Option<u16>);

impl HeldKey {
    /// Whether an event of key `code` is the reader's, where a press is if it
    /// begins an inspection (`begins`) or one is on (`reads`).
    pub fn takes(&mut self, code: u16, value: u32, begins: bool, reads: bool) -> bool {
        match value {
            0 => {
                self.0 = self.0.filter(|&c| c != code);
                false
            }
            1 if begins || reads => {
                self.0 = Some(code);
                true
            }
            1 => {
                self.0 = self.0.filter(|&c| c != code);
                false
            }
            _ => reads || self.0 == Some(code),
        }
    }
}

/// The count and the prefix typed so far.
#[derive(PartialEq, Eq, Clone, Copy, Debug, Default)]
pub struct Keys {
    /// 0: none.
    count: u32,
    prefix: Option<char>,
}

impl Keys {
    /// One KEY event. A motion repeats while its key is held; every other key
    /// acts, and counts, once per press.
    pub fn feed(&mut self, code: u16, rune: u32, mods: u16, value: u32) -> Act {
        let c = match (char::from_u32(rune), code) {
            _ if value == 0 => return Act::Nothing,
            // Nothing is bound to Alt.
            _ if mods & MOD_ALT != 0 => '\0',
            (None | Some('\0'), 105) => 'h',
            (None | Some('\0'), 108) => 'j',
            (None | Some('\0'), 103) => 'k',
            (None | Some('\0'), 106) => 'l',
            (None | Some('\0'), 102) => HOME,
            (None | Some('\0'), 107) => '$',
            (None | Some('\0'), 104) => '\x15',
            (None | Some('\0'), 109) => '\x04',
            (c, _) => c.unwrap_or('\0'),
        };
        if value > 1 && (self.prefix.is_some() || !repeats(c)) {
            return Act::Nothing;
        }
        if let Some(p) = self.prefix.take() {
            let n = core::mem::take(&mut self.count).max(1) as usize;
            return match (p, c) {
                ('g', 'g') => Act::Move(Motion::Top, 1),
                (']', 'o') => Act::Move(Motion::NextObject, n),
                ('[', 'o') => Act::Move(Motion::PrevObject, n),
                (' ', 'y') => Act::ClipCopy,
                (' ', 'p') => Act::ClipPaste,
                _ => Act::Nothing,
            };
        }
        if let Some(d) = c.to_digit(10).filter(|&d| d != 0 || self.count != 0) {
            self.count = (self.count * 10 + d).min(COUNT_MAX);
            return Act::Nothing;
        }
        if matches!(c, ']' | '[' | ' ') || (c == 'g' && self.count == 0) {
            self.prefix = Some(c);
            return Act::Nothing;
        }
        let count = core::mem::take(&mut self.count);
        let n = count.max(1) as usize;
        let mv = |m| Act::Move(m, n);
        match c {
            'h' => mv(Motion::Left),
            'l' => mv(Motion::Right),
            'j' => Act::Lines(n as i32),
            'k' => Act::Lines(-(n as i32)),
            '\x04' => Act::HalfPages(n as i32),
            '\x15' => Act::HalfPages(-(n as i32)),
            'w' => mv(Motion::WordForward),
            'W' => mv(Motion::LongWordForward),
            'e' => mv(Motion::WordEnd),
            'b' => mv(Motion::WordBack),
            '0' | HOME => mv(Motion::LineStart),
            '$' => mv(Motion::LineEnd),
            // A count goes to that row, at once: `42g`, `42G`.
            'g' => Act::Row(n),
            'G' if count != 0 => Act::Row(n),
            'G' => mv(Motion::Bottom),
            '/' => Act::Ask,
            'n' => Act::Find(n as i32),
            'N' => Act::Find(-(n as i32)),
            'v' => Act::Select,
            'y' => Act::Yank,
            'p' => Act::Paste,
            'i' => Act::Insert,
            '\r' | '\n' => Act::Open,
            // With a count typed, Escape only drops the count.
            '\x1b' if count == 0 => Act::Escape,
            _ if EDITS.contains(c) => Act::ReadOnly,
            _ => Act::Nothing,
        }
    }
}

/// Whether the key goes on acting while it is held.
fn repeats(c: char) -> bool {
    "hjkl\x04\x15wWebnN".contains(c)
}

/// The keys that edit in Nora or in Helix.
const EDITS: &str = "aAcCdDIJoOrRsuUxX~<>";

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::string::String;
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

    /// What typing `keys` asks for, key by key; a tuple's second is the evdev
    /// code of a key without a rune.
    fn typed(keys: &str) -> Vec<Act> {
        let mut k = Keys::default();
        keys.chars().map(|c| k.feed(0, c as u32, 0, 1)).collect()
    }
    fn last(keys: &str) -> Act {
        *typed(keys).last().unwrap()
    }

    #[test]
    fn the_keys_of_an_inspected_transcript() {
        use Motion::*;
        for (key, act) in [
            ("h", Act::Move(Left, 1)),
            ("l", Act::Move(Right, 1)),
            ("j", Act::Lines(1)),
            ("k", Act::Lines(-1)),
            ("w", Act::Move(WordForward, 1)),
            ("W", Act::Move(LongWordForward, 1)),
            ("e", Act::Move(WordEnd, 1)),
            ("b", Act::Move(WordBack, 1)),
            ("0", Act::Move(LineStart, 1)),
            ("$", Act::Move(LineEnd, 1)),
            ("G", Act::Move(Bottom, 1)),
            ("gg", Act::Move(Top, 1)),
            ("]o", Act::Move(NextObject, 1)),
            ("[o", Act::Move(PrevObject, 1)),
            ("\x04", Act::HalfPages(1)),
            ("\x15", Act::HalfPages(-1)),
            ("/", Act::Ask),
            ("n", Act::Find(1)),
            ("N", Act::Find(-1)),
            ("v", Act::Select),
            ("y", Act::Yank),
            ("p", Act::Paste),
            (" y", Act::ClipCopy),
            (" p", Act::ClipPaste),
            ("3 y", Act::ClipCopy),
            ("i", Act::Insert),
            ("\r", Act::Open),
            ("\n", Act::Open),
            ("\x1b", Act::Escape),
        ] {
            let all = typed(key);
            assert_eq!(all.last(), Some(&act), "{key:?}");
            assert!(all[..all.len() - 1].iter().all(|a| *a == Act::Nothing), "{key:?}");
        }
        // The keys without a rune, by their codes.
        for (code, rune) in [(105, 'h'), (108, 'j'), (103, 'k'), (106, 'l'), (102, '0'), (107, '$'), (104, '\x15'), (109, '\x04')] {
            assert_eq!(Keys::default().feed(code, 0, 0, 1), Keys::default().feed(0, rune as u32, 0, 1), "{code}");
        }
        // Editing keys say so; the rest do nothing.
        let any: String = (' '..='~').filter(|&c| last(&String::from(c)) == Act::ReadOnly).collect();
        assert_eq!(any, "<>ACDIJORUXacdorsux~");
        for c in ['z', ' ', '\t', 'q', ':', 'E', 'B', '\x03', '\u{e9}'] {
            assert_eq!(last(&String::from(c)), Act::Nothing, "{c:?}");
        }
        assert_eq!(Keys::default().feed(999, 0, 0, 1), Act::Nothing);
    }

    #[test]
    fn a_space_waits_for_its_key_and_takes_no_other() {
        for c in [' ', 'j', 'v', 'i', '\x1b', '\r', 'Y'] {
            let keys: String = [' ', c, 'j'].iter().collect();
            assert_eq!(typed(&keys), [Act::Nothing, Act::Nothing, Act::Lines(1)], "{c:?}");
        }
        // Held, the second key acts once.
        let mut k = Keys::default();
        k.feed(57, ' ' as u32, 0, 1);
        assert_eq!(k.feed(57, ' ' as u32, 0, 2), Act::Nothing);
        assert_eq!(k.feed(25, 'p' as u32, 0, 1), Act::ClipPaste);
        assert_eq!(k.feed(25, 'p' as u32, 0, 2), Act::Nothing);
    }

    #[test]
    fn the_paste_key_is_the_one_a_hand_would_press() {
        assert_eq!(Some(paste_key()), map_key(25, 'p' as u32, MOD_ALT, 1));
    }

    #[test]
    fn one_key_inspects_whatever_has_the_screen() {
        for mods in 0..16 {
            assert_eq!(inspects(1, mods), mods & 7 == 3, "{mods:#x}");
            assert!(!inspects(2, mods));
        }
    }

    #[test]
    fn a_count_goes_with_the_next_key_and_no_further() {
        use Motion::*;
        assert_eq!(typed("12jj")[2..], [Act::Lines(12), Act::Lines(1)]);
        assert_eq!(last("3w"), Act::Move(WordForward, 3));
        assert_eq!(last("10l"), Act::Move(Right, 10), "0 is a digit after another");
        assert_eq!(last("2\x15"), Act::HalfPages(-2));
        assert_eq!(last("42G"), Act::Row(42));
        assert_eq!(last("42g"), Act::Row(42), "at once, as in Nora");
        assert_eq!(last("3]o"), Act::Move(NextObject, 3));
        assert_eq!(typed("7n2N")[1..], [Act::Find(7), Act::Nothing, Act::Find(-2)]);
        assert_eq!(last("2[o"), Act::Move(PrevObject, 2));
        assert_eq!(last("4294967296999j"), Act::Lines(100_000));
        assert_eq!(typed("5vj")[1..], [Act::Select, Act::Lines(1)]);
        // Home is not a digit.
        let mut k = Keys::default();
        k.feed(0, '5' as u32, 0, 1);
        assert_eq!(k.feed(102, 0, 0, 1), Act::Move(LineStart, 5));
    }

    #[test]
    fn an_unfinished_prefix_or_count_goes_with_whatever_does_not_complete_it() {
        // The key that drops a prefix does nothing else.
        for keys in ["gw", "g\x1b", "]i", "[y", "]g", "g5"] {
            assert_eq!(typed(keys), [Act::Nothing; 2], "{keys:?}");
            let mut k = Keys::default();
            keys.chars().for_each(|c| {
                k.feed(0, c as u32, 0, 1);
            });
            assert_eq!(k, Keys::default(), "{keys:?}");
        }
        // Escape with a count typed drops that and leaves the selection.
        assert_eq!(typed("7\x1b\x1b")[1..], [Act::Nothing, Act::Escape]);
        assert_eq!(typed("3]xj")[2..], [Act::Nothing, Act::Lines(1)], "the prefix takes its count along");
    }

    #[test]
    fn a_held_key_repeats_motions_and_nothing_else() {
        let mut moves = String::new();
        for c in ('\x01'..='~').filter(|c| !"g[]".contains(*c)) {
            let mut k = Keys::default();
            k.feed(0, c as u32, 0, 1);
            let before = k;
            if k.feed(0, c as u32, 0, 2) != Act::Nothing {
                moves.push(c);
            }
            assert_eq!(k, before, "{c:?}: a repeat types no digit");
        }
        assert_eq!(moves, "\x04\x15NWbehjklnw");
        // A held prefix is not typed twice, and waits.
        let mut k = Keys::default();
        k.feed(0, 'g' as u32, 0, 1);
        assert_eq!(k.feed(0, 'g' as u32, 0, 2), Act::Nothing);
        assert_eq!(k.feed(0, 'w' as u32, 0, 2), Act::Nothing, "nor ended by a key still held");
        assert_eq!(k.feed(0, 'g' as u32, 0, 1), Act::Move(Motion::Top, 1));
        // A release says nothing and drops nothing.
        k.feed(0, '3' as u32, 0, 1);
        assert_eq!(k.feed(0, '3' as u32, 0, 0), Act::Nothing);
        assert_eq!(k.feed(0, 'j' as u32, 0, 1), Act::Lines(3));
    }

    #[test]
    fn a_key_with_alt_is_no_key_of_the_transcript() {
        for c in ['j', 'i', 'd', '5', '\x1b'] {
            let mut k = Keys::default();
            assert_eq!(k.feed(0, c as u32, MOD_ALT, 1), Act::Nothing, "{c:?}");
            assert_eq!(k, Keys::default());
        }
        assert_eq!(Keys::default().feed(105, 0, MOD_ALT, 1), Act::Nothing);
        assert_eq!(Keys::default().feed(0, 'G' as u32, 1, 1), Act::Move(Motion::Bottom, 1), "Shift is in the rune");
    }

    // map_key: the tile down-channel translation (14.11.9). A rune passes
    // through as Char (tapestryd already composed it -- Ctrl-folded, shift-
    // resolved); a rune-less nav key maps to its KeyCode so the kaua-term
    // honors DECCKM. A release or an unknown key is None.
    #[test]
    fn map_key_alt_stays_on_a_rune_and_nothing_else_does() {
        // keymap.rs: shift 1, ctrl 2, alt 4, super 8. The rune already holds Shift and Ctrl.
        let p = |m| map_key(25, 0x70, m, 1);
        assert_eq!(p(0), Some(KeyEvent::new(KeyCode::Char('p'))));
        assert_eq!(p(1), Some(KeyEvent::new(KeyCode::Char('p'))));
        assert_eq!(p(2), Some(KeyEvent::new(KeyCode::Char('p'))));
        assert_eq!(p(8), Some(KeyEvent::new(KeyCode::Char('p'))));
        assert_eq!(p(4), Some(KeyEvent::with(KeyCode::Char('p'), Mods::ALT)));
        assert_eq!(p(4 | 1), Some(KeyEvent::with(KeyCode::Char('p'), Mods::ALT)));
        assert_eq!(map_key(25, 0x70, 4, 0), None);
        assert_eq!(map_key(103, 0, 4, 1), Some(KeyEvent::new(KeyCode::Up)));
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
