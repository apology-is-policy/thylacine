// What the Mac's keys type now, as the text that the guest reads from `keymap` (docs/MAC-RUNNER.md 4.4,
// its form docs/TAPESTRY.md 18.4). The guest gets the places of the keys, which are the same whatever is
// printed on them.
//
// All of it is the main thread's: macOS's input sources are.
use std::cell::{Cell, RefCell};
use std::collections::HashSet;
use std::ffi::c_void;
use std::fmt::Write;

use crate::keymap;

const PAIRS_MAX: usize = 1024;
const TITLE_MAX: usize = 64;
const SPACE_BAR: u16 = 0x31;
/// Carbon's shiftKey and optionKey, as UCKeyTranslate takes them: alone, with Shift, with Option, with both.
const LEVELS: [u32; 4] = [0, 0x02, 0x08, 0x0a];

/// What a key gives: with these modifiers, behind a key that has left this state (0: there was none), and
/// the state that it leaves.
pub type Press<'a> = &'a dyn Fn(u16, u32, u32) -> (Vec<u16>, u32);

/// Whether no accent waits in this state. What is in one is macOS's own affair, and it is not 0 after an
/// accent has been used: so the space bar is asked, which gives a blank then.
fn rests(press: Press, state: u32) -> bool {
    state == 0 || press(SPACE_BAR, 0, state).0 == press(SPACE_BAR, 0, 0).0
}

#[derive(Clone, Copy, PartialEq, Debug)]
enum Sign {
    None,
    Char(char),
    /// An accent that waits for the next key, and the state that it leaves for that.
    Dead(char, u32),
}

/// The one character that this is, if it is one that a key may type in the guest.
fn one(units: &[u16]) -> Option<char> {
    let mut chars = char::decode_utf16(units.iter().copied());
    match (chars.next(), chars.next()) {
        (Some(Ok(c)), None) if !c.is_control() => Some(c),
        _ => None,
    }
}

/// An accent is called what it gives with the space bar. A key that gives a character and the blank
/// then is no accent but a letter that waits for its tone, a Vietnamese vowel: it is typed without one.
fn sign(press: Press, code: u16, level: u32) -> Sign {
    let (units, state) = press(code, level, 0);
    if rests(press, state) {
        return one(&units).map_or(Sign::None, Sign::Char);
    }
    let (alone, after) = press(SPACE_BAR, 0, state);
    if !units.is_empty() || !rests(press, after) {
        return Sign::None;
    }
    // The blank alone is what a state at rest gives, so there is something before it here.
    if let Some((&0x20, letter)) = alone.split_last() {
        return one(letter).map_or(Sign::None, Sign::Char);
    }
    one(&alone).map_or(Sign::None, |accent| Sign::Dead(accent, state))
}

/// A sign as the text has it: itself where a person can read that, else its number.
fn word(c: char) -> String {
    if c.is_ascii_graphic() || c.is_alphanumeric() {
        c.to_string()
    } else {
        format!("U+{:X}", c as u32)
    }
}

/// The number that the guest has for the key at a place (Linux's), where a layout may say what it types.
fn guests(place: u16) -> Option<u16> {
    match keymap::qnum(place)? {
        q @ (2..=13 | 16..=27 | 30..=41 | 43..=53 | 57 | 83 | 86) => Some(q as u16),
        0x73 => Some(89),
        0x7d => Some(124),
        _ => None,
    }
}

/// `language` is the first that the layout is for, as BCP 47 writes it, and `iso` whether the keyboard is
/// one. A key that gives more than one character types nothing in the guest.
pub fn text(language: &str, title: &str, iso: bool, press: Press) -> String {
    let name: String = language.chars().take_while(char::is_ascii_alphabetic).take(3).collect();
    let name = if name.is_empty() { "MAC".into() } else { name.to_ascii_uppercase() };
    let title: String = title.chars().filter(|c| !c.is_control()).take(TITLE_MAX).collect();
    let mut out = format!("keymap 1\nname {name}\n");
    if !title.trim().is_empty() {
        writeln!(out, "title {}", title.trim()).unwrap();
    }

    let mut keys: Vec<_> = (0..0x80)
        .filter_map(|place| Some((guests(place)?, keymap::position(place, iso))))
        .map(|(key, code)| (key, code, LEVELS.map(|level| sign(press, code, level))))
        .collect();
    keys.sort_unstable_by_key(|&(key, ..)| key);
    for (key, _, signs) in &keys {
        write!(out, "key {key}").unwrap();
        for sign in signs {
            match sign {
                Sign::None => out.push_str(" none"),
                Sign::Char(c) => write!(out, " {}", word(*c)).unwrap(),
                Sign::Dead(c, _) => write!(out, " dead:{}", word(*c)).unwrap(),
            }
        }
        out.push('\n');
    }

    // An accent by which key it is typed is one accent to the guest, and so is a letter. What stands
    // first counts: the letters that are typed without Option go before the others.
    let of = |levels: [usize; 2]| {
        keys.iter().flat_map(move |&(_, code, signs)| levels.map(|l| (code, LEVELS[l], signs[l])))
    };
    let (mut said, mut accents) = (HashSet::new(), HashSet::new());
    let dead: Vec<(char, u32)> = of([0, 1])
        .chain(of([2, 3]))
        .filter_map(|(_, _, sign)| match sign {
            Sign::Dead(accent, state) => accents.insert(accent).then_some((accent, state)),
            _ => None,
        })
        .collect();
    for levels in [[0, 1], [2, 3]] {
        for &(accent, state) in &dead {
            for (code, level, sign) in of(levels) {
                let Sign::Char(letter) = sign else { continue };
                let (units, after) = press(code, level, state);
                let Some(made) = one(&units).filter(|&made| made != letter) else { continue };
                if said.len() < PAIRS_MAX
                    && code != SPACE_BAR
                    && rests(press, after)
                    && said.insert((accent, letter))
                {
                    writeln!(out, "pair {} {} {}", word(accent), word(letter), word(made)).unwrap();
                }
            }
        }
    }
    out
}

// ------------------------------------------------------------------------------------------------
// macOS's input sources.

type Ref = *const c_void;
const UTF8: u32 = 0x0800_0100;

#[link(name = "Carbon", kind = "framework")]
extern "C" {
    static kTISPropertyInputSourceID: Ref;
    static kTISPropertyInputSourceLanguages: Ref;
    static kTISPropertyLocalizedName: Ref;
    static kTISPropertyUnicodeKeyLayoutData: Ref;
    fn TISCopyCurrentKeyboardLayoutInputSource() -> Ref;
    fn TISCreateInputSourceList(properties: Ref, all_installed: u8) -> Ref;
    fn TISGetInputSourceProperty(source: Ref, key: Ref) -> Ref;
    fn UCKeyTranslate(
        layout: *const u8,
        code: u16,
        action: u16,
        modifiers: u32,
        keyboard: u32,
        options: u32,
        state: *mut u32,
        room: usize,
        length: *mut usize,
        units: *mut u16,
    ) -> i32;
}

#[link(name = "CoreFoundation", kind = "framework")]
extern "C" {
    static kCFTypeDictionaryKeyCallBacks: c_void;
    static kCFTypeDictionaryValueCallBacks: c_void;
    fn CFRelease(of: Ref);
    fn CFArrayGetCount(array: Ref) -> isize;
    fn CFArrayGetValueAtIndex(array: Ref, at: isize) -> Ref;
    fn CFDataGetBytePtr(data: Ref) -> *const u8;
    fn CFDictionaryCreate(
        allocator: Ref,
        keys: *const Ref,
        values: *const Ref,
        count: isize,
        key_calls: *const c_void,
        value_calls: *const c_void,
    ) -> Ref;
    fn CFStringCreateWithBytes(allocator: Ref, bytes: *const u8, count: isize, encoding: u32, external: u8) -> Ref;
    fn CFStringGetCString(string: Ref, room: *mut u8, size: isize, encoding: u32) -> u8;
}

/// What a function of macOS's that creates or copies has given.
struct Own(Ref);

impl Own {
    fn new(it: Ref) -> Option<Own> {
        // Made only then: one of nothing would give nothing back, which ends the app.
        (!it.is_null()).then(|| Own(it))
    }
}

impl Drop for Own {
    fn drop(&mut self) {
        // SAFETY: this owns one reference, and gives it back once.
        unsafe { CFRelease(self.0) }
    }
}

fn string(of: Ref) -> Option<String> {
    let mut room = [0u8; 1024];
    // SAFETY: a CFString, or null, which is asked first; and an array with its length.
    if of.is_null() || unsafe { CFStringGetCString(of, room.as_mut_ptr(), room.len() as isize, UTF8) } == 0 {
        return None;
    }
    let end = room.iter().position(|&b| b == 0)?;
    String::from_utf8(room[..end].to_vec()).ok()
}

/// The text of an input source, if it is one of a keyboard layout that says what its keys give.
fn of(source: &Own) -> Option<String> {
    // SAFETY: a source, and keys that are macOS's own. What a property is stays the source's.
    let property = |key: Ref| unsafe { TISGetInputSourceProperty(source.0, key) };
    let (data, languages, title) = unsafe {
        (
            property(kTISPropertyUnicodeKeyLayoutData),
            property(kTISPropertyInputSourceLanguages),
            property(kTISPropertyLocalizedName),
        )
    };
    if data.is_null() {
        return None;
    }
    // SAFETY: a CFData, which the source holds while this runs, and a CFArray of CFStrings, or null.
    let layout = unsafe { CFDataGetBytePtr(data) };
    let language = unsafe {
        match languages.is_null() || CFArrayGetCount(languages) == 0 {
            true => None,
            false => string(CFArrayGetValueAtIndex(languages, 0)),
        }
    };
    let keyboard = keymap::keyboard().into();
    let press = |code: u16, modifiers: u32, before: u32| {
        let (mut state, mut length, mut units) = (before, 0, [0u16; 8]);
        // SAFETY: the layout's data as macOS gives it, and room of the length that is said. A key going down
        // is action 0.
        let said = unsafe {
            UCKeyTranslate(layout, code, 0, modifiers, keyboard, 0, &mut state, units.len(), &mut length, units.as_mut_ptr())
        };
        match said {
            0 => (units[..length.min(units.len())].to_vec(), state),
            _ => (Vec::new(), 0),
        }
    };
    let title = string(title).unwrap_or_default();
    Some(text(&language.unwrap_or_default(), &title, keymap::iso_keyboard(), &press))
}

fn in_force() -> Option<String> {
    // SAFETY: it takes nothing, and what it gives is this caller's.
    of(&Own::new(unsafe { TISCopyCurrentKeyboardLayoutInputSource() })?)
}

/// The layout of this name among all that macOS has, in use or not. Nothing is changed by it.
fn named(id: &str) -> Option<String> {
    // SAFETY: bytes with their length; a dictionary of one key and one value, which it keeps; and the first
    // of an array that has one, which the array holds until this returns.
    unsafe {
        let id = Own::new(CFStringCreateWithBytes(std::ptr::null(), id.as_ptr(), id.len() as isize, UTF8, 0))?;
        let (keys, values) = ([kTISPropertyInputSourceID], [id.0]);
        let which = Own::new(CFDictionaryCreate(
            std::ptr::null(),
            keys.as_ptr(),
            values.as_ptr(),
            1,
            &raw const kCFTypeDictionaryKeyCallBacks,
            &raw const kCFTypeDictionaryValueCallBacks,
        ))?;
        let all = Own::new(TISCreateInputSourceList(which.0, 1))?;
        if CFArrayGetCount(all.0) == 0 {
            return None;
        }
        let source = std::mem::ManuallyDrop::new(Own(CFArrayGetValueAtIndex(all.0, 0)));
        of(&source)
    }
}

// ------------------------------------------------------------------------------------------------

struct Kept {
    named: Option<String>,
    put: Box<dyn Fn(String)>,
    keyboard: Cell<u8>,
}

thread_local! {
    // The main thread's. macOS has one layout in force for the whole app.
    static KEPT: RefCell<Option<Kept>> = const { RefCell::new(None) };
}

/// `put` gets the text of the layout in force, now and at each `look`: or of the one with this name. False
/// when there is none.
pub fn keep(named: Option<String>, put: impl Fn(String) + 'static) -> bool {
    let kept = Kept {
        named,
        put: Box::new(put),
        keyboard: Cell::new(0),
    };
    KEPT.set(Some(kept));
    look()
}

/// The layout may be another one.
pub fn look() -> bool {
    KEPT.with_borrow(|kept| {
        let Some(kept) = kept else { return false };
        kept.keyboard.set(keymap::keyboard());
        let text = match &kept.named {
            Some(id) => named(id),
            None => in_force(),
        };
        text.map(|text| (kept.put)(text)).is_some()
    })
}

/// A key goes down. On another kind of keyboard than the last one it can type another sign.
pub fn typed() {
    let another = |kept: &Kept| kept.keyboard.get() != keymap::keyboard();
    if KEPT.with_borrow(|kept| kept.as_ref().is_some_and(another)) {
        look();
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const USED: u32 = 0x1_0000;

    /// A keyboard of a test's: what it says by the code, the level and the state. A state's high half
    /// is what an accent leaves that was used, and says nothing.
    fn press(code: u16, level: u32, state: u32) -> (Vec<u16>, u32) {
        let level = LEVELS.iter().position(|&l| l == level).unwrap();
        let of = |four: [&str; 4]| four[level].to_string();
        let alone = match code {
            SPACE_BAR => of([" ", " ", "\u{a0}", "\u{a0}"]),
            0x0e => of(["e", "E", "ę", "\u{8}"]),
            0x0f => of(["r", "R", "", ""]),
            0x07 => of(["x", "X", "fi", "𝔵"]),
            0x0a => of(["§", "±", "", ""]),
            0x32 => of(["`", "~", "", ""]),
            0x5d => of(["¥", "|", "", ""]),
            0x5e => of(["_", "", "", ""]),
            0x06 => of(["z", "", "", ""]),
            // An e of another key's.
            0x00 => of(["", "", "e", ""]),
            // One that waits for its tone.
            0x01 if state == 0 => of(["", "", "", ""]),
            0x01 => of(["a", "A", "", ""]),
            _ => String::new(),
        };
        // An acute alone and a caron with Shift; the acute again with Option, on whose e it is a grave. One
        // that waits for two keys, and a key that types and leaves an accent.
        let waits = match (code, level) {
            (0x18, 0) => 1,
            (0x18, 1) => 2,
            (0x18, 2) => 3,
            (0x08, 0) => 4,
            (0x06, 0) => 1,
            (0x01, 0) => 5,
            (0x01, 1) => 6,
            _ => 0,
        };
        let accent = match state & 0xffff {
            0 if waits != 0 => return (alone.encode_utf16().collect(), waits),
            4 => return (vec![b'c' as u16], 1),
            0 => return (alone.encode_utf16().collect(), 0),
            1 | 3 => "´",
            2 => "ˇ",
            5 => "a",
            6 => "A",
            _ => unreachable!(),
        };
        let made = match (state & 0xffff, alone.as_str()) {
            (2, "R") => return (vec!['Ř' as u16], 1),
            (1, "e") if code == 0x00 => "ë".into(),
            (2, "ę") => "ě".into(),
            (5 | 6, _) => format!("{accent}{alone}"),
            (_, " " | "\u{a0}") => accent.into(),
            (1, "e") => "é".into(),
            (3, "e") => "è".into(),
            (1 | 3, "E") => "É".into(),
            (1, "ę") => "ę\u{301}".into(),
            (3, "ę") => "ế".into(),
            (2, "r") => "ř".into(),
            // Some layouts give the letter alone.
            (2, "x") => "x".into(),
            _ => format!("{accent}{alone}"),
        };
        (made.encode_utf16().collect(), USED)
    }

    fn lines(text: &str, of: &str) -> Vec<String> {
        text.lines().filter(|l| l.starts_with(of)).map(String::from).collect()
    }

    #[test]
    fn a_keys_line_has_its_four_signs_and_what_the_guest_cannot_type_is_none() {
        let text = text("cs", "Czech", false, &press);
        assert!(text.starts_with("keymap 1\nname CS\ntitle Czech\nkey 2 none none none none\n"), "{text}");
        for line in [
            "key 13 dead:U+B4 dead:ˇ dead:U+B4 none",
            "key 18 e E ę none",
            "key 19 r R none none",
            "key 30 none none e none",
            "key 31 a A none none",
            "key 44 none none none none",
            "key 45 x X none 𝔵",
            "key 46 none none none none",
            "key 57 U+20 U+20 U+A0 U+A0",
            "key 89 _ none none none",
            "key 124 U+A5 | none none",
        ] {
            assert_eq!(lines(&text, &line[..line.match_indices(' ').nth(1).unwrap().0 + 1]), [line]);
        }
        let keys: Vec<u16> = lines(&text, "key ").iter().map(|l| l.split(' ').nth(1).unwrap().parse().unwrap()).collect();
        let all: Vec<u16> = [2..=13, 16..=27, 30..=41, 43..=53, 57..=57, 83..=83, 86..=86, 89..=89, 124..=124].into_iter().flatten().collect();
        assert_eq!(keys, all, "each key that a layout may say something of, once");
    }

    #[test]
    fn a_key_is_where_it_is_on_an_iso_keyboard_too() {
        for (iso, left_of_one, beside_shift) in [(false, "` ~", "U+A7 U+B1"), (true, "U+A7 U+B1", "` ~")] {
            let text = text("en", "x", iso, &press);
            assert_eq!(lines(&text, "key 41"), [format!("key 41 {left_of_one} none none")]);
            assert_eq!(lines(&text, "key 86"), [format!("key 86 {beside_shift} none none")]);
        }
    }

    #[test]
    fn a_pair_is_what_makes_one_character_and_the_first_of_two_counts() {
        let text = text("cs", "Czech", false, &press);
        // The accent of two keys is the first one's, and so is a letter's; one that a letter does not take,
        // that gives two characters or that leaves another accent is none, and what the space bar gives is
        // the accent itself.
        assert_eq!(lines(&text, "pair"), ["pair U+B4 e é", "pair U+B4 E É", "pair ˇ r ř", "pair ˇ ę ě"]);
    }

    #[test]
    fn a_layout_has_a_name_whatever_it_is_for() {
        let first = |language: &str, title: &str| text(language, title, false, &press).lines().take(3).map(String::from).collect::<Vec<_>>();
        assert_eq!(first("zh-Hans", "  Two\nWords "), ["keymap 1", "name ZH", "title TwoWords"]);
        assert_eq!(first("english", "x")[1], "name ENG");
        assert_eq!(first("", " \n"), ["keymap 1", "name MAC", "key 2 none none none none"]);
        assert_eq!(first("de", &"ä".repeat(99))[2], format!("title {}", "ä".repeat(TITLE_MAX)));
    }

    #[test]
    fn pairs_past_the_bound_are_left_out_and_those_without_option_stay() {
        // The keys of the upper row are 48 accents, and each other one gives a letter of its own.
        let many = |code: u16, level: u32, state: u32| {
            let at = LEVELS.iter().position(|&l| l == level).unwrap() as u32;
            let key = code as u32 * 4 + at;
            let char16 = |c: u32| vec![c as u16];
            match (code, state) {
                (SPACE_BAR, 0) => (char16(0x20), 0),
                (SPACE_BAR, s) => (char16(0x2000 + 0x100 + s), 0),
                (0x12..=0x1d, 0) => (Vec::new(), key),
                (_, 0) => (char16(0x4e00 + key), 0),
                (_, s) => (char16(0x5e00 + key * 8 + s % 7), 0),
            }
        };
        let text = text("en", "many", false, &many);
        let pairs = lines(&text, "pair");
        assert_eq!((pairs.len(), lines(&text, "key ").len()), (PAIRS_MAX, 52));
        let letters: HashSet<_> = pairs.iter().map(|p| p.split(' ').nth(2).unwrap().chars().next().unwrap() as u32 - 0x4e00).collect();
        assert!(letters.iter().all(|key| key % 4 < 2), "a letter with Option has pushed out one without");
        assert!(text.len() <= 64 * 1024, "{}", text.len());
    }
}
