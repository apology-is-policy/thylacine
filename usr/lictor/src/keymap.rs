// The compositor-owned keymap (TAPESTRY.md section 18.4): every KEY tevent
// carries BOTH the raw evdev code (games read it) and the resolved UTF-32
// rune (shells read it) -- the anti-Wayland-xkb decision. No keymap hand-off
// protocol to a client exists. US QWERTY is the layout that is built in; another
// is a text (layout.rs), which each owner of the keys reads itself (choice.rs).
//
// Modifier tracking lives here too: the compositor folds mod-key press/
// release into a running bitmask stamped on every event.

use crate::layout::{Layout, Sign};

pub const MOD_SHIFT: u16 = 1 << 0;
pub const MOD_CTRL: u16 = 1 << 1;
pub const MOD_ALT: u16 = 1 << 2;
pub const MOD_SUPER: u16 = 1 << 3;

// evdev key codes (linux/input-event-codes.h; QEMU's virtio-keyboard uses
// these verbatim).
const KEY_LEFTCTRL: u16 = 29;
const KEY_LEFTSHIFT: u16 = 42;
pub const KEY_CAPSLOCK: u16 = 58;
const KEY_RIGHTSHIFT: u16 = 54;
const KEY_LEFTALT: u16 = 56;
const KEY_RIGHTCTRL: u16 = 97;
const KEY_RIGHTALT: u16 = 100;
const KEY_LEFTMETA: u16 = 125;
const KEY_RIGHTMETA: u16 = 126;

/// The keyboard's Caps Lock lamp, as an event (linux/input-event-codes.h). Whoever keeps the lock tells its state
/// so: to the keyboard, and to the compositor.
pub const EV_LED: u16 = 0x11;
pub const LED_CAPSL: u16 = 1;
/// Num Lock's. The number pad always types numbers, so this one is always lit.
pub const LED_NUML: u16 = 0;

/// The running modifier state, Caps Lock, which is no held key, and the layout in force.
#[derive(Default)]
pub struct Mods {
    pub caps: bool,
    /// Both Option keys type the layout's third letters, not the right one alone.
    pub both: bool,
    layout: Layout,
    /// The accent that waits for its letter.
    dead: Option<char>,
    /// Where the last key went (`at`).
    place: u64,
    shift_l: bool,
    shift_r: bool,
    ctrl_l: bool,
    ctrl_r: bool,
    alt_l: bool,
    alt_r: bool,
    super_l: bool,
    super_r: bool,
}

impl Mods {
    /// Fold a key transition into the state; returns true if the code was a
    /// modifier key (still delivered as a KEY event -- clients see mods too).
    pub fn update(&mut self, code: u16, pressed: bool) -> bool {
        match code {
            KEY_LEFTSHIFT => self.shift_l = pressed,
            KEY_RIGHTSHIFT => self.shift_r = pressed,
            KEY_LEFTCTRL => self.ctrl_l = pressed,
            KEY_RIGHTCTRL => self.ctrl_r = pressed,
            KEY_LEFTALT => self.alt_l = pressed,
            KEY_RIGHTALT => self.alt_r = pressed,
            KEY_LEFTMETA => self.super_l = pressed,
            KEY_RIGHTMETA => self.super_r = pressed,
            _ => return false,
        }
        true
    }

    /// Every key is up, whatever was seen of it. The lock stays as it is.
    pub fn release(&mut self) {
        let layout = core::mem::take(&mut self.layout);
        *self = Mods { caps: self.caps, both: self.both, layout, ..Mods::default() };
    }

    pub fn layout(&self) -> &Layout { &self.layout }

    /// Another layout from the next key on. What is held stays held.
    pub fn set_layout(&mut self, layout: Layout) {
        self.layout = layout;
        self.dead = None;
    }

    /// Where the next key goes: a program's window, a question. An accent waits for a letter of
    /// the same place.
    pub fn at(&mut self, place: u64) {
        if core::mem::replace(&mut self.place, place) != place { self.dead = None; }
    }

    /// A shortcut that is kept from every program takes the accent as another one does.
    pub fn drop_accent(&mut self) { self.dead = None; }

    fn third(&self) -> bool {
        self.layout.has_third() && (self.alt_r || (self.both && self.alt_l))
    }

    /// The key of a US keyboard whose shortcuts this one has: the one with the letter that is
    /// printed on it.
    pub fn chord(&self, code: u16) -> u16 { self.layout.chord(code) }

    /// What a press of the key types (0 = nothing), or a repeat of one that is held. An accent
    /// types nothing and is on the letter after it; with a letter that has none like it, it is
    /// gone. Twice, or with the space bar, it is typed itself, and so it is with Control, Alt
    /// or Super, which make a shortcut of a key. The lock makes a small letter a capital, so
    /// with Shift it is one too, and it is no part of a shortcut: with Alt or Super the letter
    /// is the one without it.
    pub fn press(&mut self, code: u16, repeat: bool) -> u32 {
        if is_modifier(code) || code == KEY_CAPSLOCK { return 0; }
        let mask = self.mask();
        let sign = self.layout.sign(code, mask & MOD_SHIFT != 0, self.third());
        if mask & (MOD_CTRL | MOD_ALT | MOD_SUPER) != 0 {
            self.dead = None;
            let control = if mask & MOD_CTRL != 0 { self.layout.control(code) } else { None };
            return control.unwrap_or(match sign {
                Sign::Char(c) | Sign::Dead(c) => c as u32,
                Sign::None => 0,
            });
        }
        let c = match sign {
            Sign::Dead(_) if repeat => return 0,
            Sign::Dead(accent) => {
                let Some(before) = self.dead.take() else { self.dead = Some(accent); return 0 };
                match self.layout.pair(before, accent) {
                    Some(both) => both,
                    None if before == accent => accent,
                    None => { self.dead = Some(accent); return 0 }
                }
            }
            Sign::Char(c) => {
                let c = if self.caps { capital(c, self.layout.sign(code, true, self.third())) } else { c };
                match self.dead.take() {
                    Some(accent) => self.layout.pair(accent, c).unwrap_or(if c == ' ' { accent } else { c }),
                    None => c,
                }
            }
            Sign::None => { self.dead = None; return 0 }
        };
        c as u32
    }

    pub fn mask(&self) -> u16 {
        let mut m = 0;
        if self.shift_l || self.shift_r {
            m |= MOD_SHIFT;
        }
        if self.ctrl_l || self.ctrl_r {
            m |= MOD_CTRL;
        }
        let letters = self.layout.has_third();
        if (self.alt_l && !(letters && self.both)) || (self.alt_r && !letters) {
            m |= MOD_ALT;
        }
        if self.super_l || self.super_r {
            m |= MOD_SUPER;
        }
        m
    }
}

/// A key that is held for another's sake: what `Mods::update` folds in. Super's press is the first half of every
/// chord, and reaches the program that has the focus.
pub fn is_modifier(code: u16) -> bool {
    matches!(code, KEY_LEFTSHIFT | KEY_RIGHTSHIFT | KEY_LEFTCTRL | KEY_RIGHTCTRL | KEY_LEFTALT | KEY_RIGHTALT
        | KEY_LEFTMETA | KEY_RIGHTMETA)
}

/// The capital of a small letter: the one that its key has with Shift, for a Turkish i has another,
/// else the one of one character. Any other sign as it is, and so is the micro sign, whose capital is a Greek letter
/// that looks like an M.
fn capital(c: char, shifted: Sign) -> char {
    if c == '\u{b5}' { return c; }
    if let Sign::Char(up) = shifted {
        if up.is_uppercase() && up.to_lowercase().next() == Some(c) { return up; }
    }
    let mut up = c.to_uppercase();
    match (up.next(), up.next()) {
        (Some(one), None) if c.is_lowercase() => one,
        _ => c,
    }
}

/// What a key's event is (0 up, 1 down, 2 repeat), given whether the key was down before it. A press of a key
/// that is down is a repeat: a virtual keyboard may have no word for one and say "down" again, as QEMU's does,
/// and a chord or an answer at the trusted screen is for a press.
pub fn key_value(value: u32, was_down: bool) -> u32 {
    if value == 1 && was_down { 2 } else { value }
}

/// Resolve an evdev keycode + shift state to a UTF-32 rune (0 = none).
/// US QWERTY. Ctrl folds a letter to its control rune (the terminal
/// convention -- Kaua/Aurora consume it directly).
pub fn resolve(code: u16, mods: u16) -> u32 {
    let shift = mods & MOD_SHIFT != 0;
    let base: u32 = match code {
        // Row: `1234567890-=
        41 => sel(shift, b'`', b'~'),
        2 => sel(shift, b'1', b'!'),
        3 => sel(shift, b'2', b'@'),
        4 => sel(shift, b'3', b'#'),
        5 => sel(shift, b'4', b'$'),
        6 => sel(shift, b'5', b'%'),
        7 => sel(shift, b'6', b'^'),
        8 => sel(shift, b'7', b'&'),
        9 => sel(shift, b'8', b'*'),
        10 => sel(shift, b'9', b'('),
        11 => sel(shift, b'0', b')'),
        12 => sel(shift, b'-', b'_'),
        13 => sel(shift, b'=', b'+'),
        // qwertyuiop[]\
        16 => alpha(shift, b'q'),
        17 => alpha(shift, b'w'),
        18 => alpha(shift, b'e'),
        19 => alpha(shift, b'r'),
        20 => alpha(shift, b't'),
        21 => alpha(shift, b'y'),
        22 => alpha(shift, b'u'),
        23 => alpha(shift, b'i'),
        24 => alpha(shift, b'o'),
        25 => alpha(shift, b'p'),
        26 => sel(shift, b'[', b'{'),
        27 => sel(shift, b']', b'}'),
        43 => sel(shift, b'\\', b'|'),
        // asdfghjkl;'
        30 => alpha(shift, b'a'),
        31 => alpha(shift, b's'),
        32 => alpha(shift, b'd'),
        33 => alpha(shift, b'f'),
        34 => alpha(shift, b'g'),
        35 => alpha(shift, b'h'),
        36 => alpha(shift, b'j'),
        37 => alpha(shift, b'k'),
        38 => alpha(shift, b'l'),
        39 => sel(shift, b';', b':'),
        40 => sel(shift, b'\'', b'"'),
        // zxcvbnm,./
        44 => alpha(shift, b'z'),
        45 => alpha(shift, b'x'),
        46 => alpha(shift, b'c'),
        47 => alpha(shift, b'v'),
        48 => alpha(shift, b'b'),
        49 => alpha(shift, b'n'),
        50 => alpha(shift, b'm'),
        51 => sel(shift, b',', b'<'),
        52 => sel(shift, b'.', b'>'),
        53 => sel(shift, b'/', b'?'),
        // The key that an ISO keyboard has beside its left Shift.
        86 => sel(shift, b'<', b'>'),
        // The number pad: always numbers, for nothing here knows a Num Lock.
        71..=73 => (b'7' as u16 + code - 71) as u32,
        75..=77 => (b'4' as u16 + code - 75) as u32,
        79..=81 => (b'1' as u16 + code - 79) as u32,
        82 => b'0' as u32,
        83 => b'.' as u32,
        55 => b'*' as u32,
        74 => b'-' as u32,
        78 => b'+' as u32,
        98 => b'/' as u32,
        117 => b'=' as u32,
        96 => b'\r' as u32,
        // Whitespace + control runes.
        57 => b' ' as u32,
        28 => b'\r' as u32, // Enter
        15 => b'\t' as u32, // Tab
        14 => 0x08,         // Backspace
        1 => 0x1B,          // Esc
        _ => 0,
    };
    if base == 0 {
        return 0;
    }
    // Ctrl folds letters (and a few punctuation runes) to control codes.
    if mods & MOD_CTRL != 0 {
        let lower = if (b'A' as u32..=b'Z' as u32).contains(&base) {
            base + 0x20
        } else {
            base
        };
        if (b'a' as u32..=b'z' as u32).contains(&lower) {
            return lower - (b'a' as u32) + 1;
        }
        return base;
    }
    base
}

#[inline]
fn sel(shift: bool, plain: u8, shifted: u8) -> u32 {
    (if shift { shifted } else { plain }) as u32
}

#[inline]
fn alpha(shift: bool, lower: u8) -> u32 {
    (if shift { lower - 0x20 } else { lower }) as u32
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Every key that a full keyboard prints a letter or a sign on types it, and
    /// no key has a letter that is not on it.
    #[test]
    fn a_key_types_what_is_on_it() {
        let rows: [(u16, &str, &str); 6] = [
            (2, "1234567890-=", "!@#$%^&*()_+"),
            (16, "qwertyuiop[]\r", "QWERTYUIOP{}\r"),
            (30, "asdfghjkl;'`", "ASDFGHJKL:\"~"),
            (43, "\\zxcvbnm,./", "|ZXCVBNM<>?"),
            (71, "789-456+1230.", "789-456+1230."),
            (86, "<", ">"),
        ];
        let one = [(1, '\x1b'), (14, '\x08'), (15, '\t'), (55, '*'), (57, ' '), (96, '\r'), (98, '/'), (117, '=')];
        for shift in [0, MOD_SHIFT] {
            let mut want = [0u32; 256];
            for (from, plain, shifted) in rows {
                for (i, c) in (if shift == 0 { plain } else { shifted }).chars().enumerate() {
                    want[from as usize + i] = c as u32;
                }
            }
            for (code, c) in one {
                want[code] = c as u32;
            }
            for code in 0..256u16 {
                assert_eq!(resolve(code, shift), want[code as usize], "key {code}, shift {shift}");
                assert_eq!(resolve(code, shift | MOD_ALT | MOD_SUPER), want[code as usize], "key {code} with Alt and Super");
            }
        }
        assert_eq!([resolve(46, MOD_CTRL), resolve(46, MOD_CTRL | MOD_SHIFT), resolve(79, MOD_CTRL)], [3, 3, '1' as u32]);
    }

    /// The lock turns small letters and nothing else, and no key that is held.
    #[test]
    fn caps_lock_turns_letters_only() {
        let held: [&[u16]; 7] = [
            &[], &[KEY_LEFTSHIFT], &[KEY_RIGHTCTRL], &[KEY_LEFTALT], &[KEY_RIGHTMETA],
            &[KEY_RIGHTSHIFT, KEY_LEFTCTRL], &[KEY_RIGHTSHIFT, KEY_RIGHTALT],
        ];
        let mut turned = 0;
        for keys in held {
            let (mut plain, mut locked) = (Mods::default(), Mods { caps: true, ..Mods::default() });
            for &key in keys {
                assert!(plain.update(key, true) && locked.update(key, true));
            }
            assert_eq!(plain.mask(), locked.mask(), "the lock is no modifier of a chord");
            for code in 0..256 {
                let (was, is) = (char::from_u32(plain.press(code, false)).unwrap(), char::from_u32(locked.press(code, false)).unwrap());
                assert_eq!(was as u32, resolve(code, plain.mask()), "the layout that is built in is the table");
                let want = if keys.is_empty() { was.to_ascii_uppercase() } else { was };
                assert_eq!(is, want, "key {code} with {keys:?}");
                turned += usize::from(is != was);
            }
            locked.release();
            assert_eq!((locked.mask(), locked.caps), (0, true), "the keys are up and the lock stays");
        }
        assert_eq!(turned, 26);
        assert!(!Mods::default().update(KEY_CAPSLOCK, true), "it is not held as a modifier is");
    }

    #[test]
    fn caps_lock_leaves_the_micro_sign() {
        for shifted in [Sign::None, Sign::Char('\u{b5}'), Sign::Char('\u{ba}')] {
            assert_eq!(capital('\u{b5}', shifted), '\u{b5}');
            assert_eq!(capital('\u{e9}', shifted), '\u{c9}');
        }
    }

    #[test]
    fn a_modifier_is_what_changes_the_mask() {
        for code in 0..=u16::MAX {
            let mut m = Mods::default();
            assert_eq!(is_modifier(code), m.update(code, true), "key {code}");
            assert_eq!(is_modifier(code), m.mask() != 0, "key {code}");
        }
    }

    #[test]
    fn a_press_of_a_key_that_is_down_is_a_repeat() {
        let mut down = false;
        let said = [1, 1, 1, 0, 1, 2, 0, 0].map(|value| {
            let is = key_value(value, down);
            down = is != 0;
            is
        });
        assert_eq!(said, [1, 2, 2, 0, 1, 2, 0, 0]);
    }
}
