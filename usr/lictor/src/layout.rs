//! A keyboard layout: what each key types, and the text file that says it (docs/TAPESTRY.md 18.4).
//!
//! ```text
//! keymap 1
//! name CZ
//! title Czech
//! key 3 ě 2 none @
//! key 13 dead:´ dead:ˇ
//! pair ´ e é
//! ```
//! A key's line has what it types alone, with Shift, with the right Option key, and with both;
//! what is left out types nothing. A sign is itself, `U+` and its number, `dead:` and an accent
//! that waits for the next key, or `none`. A pair is an accent, a letter and what the two make.
//! Keys without a line are those of a US keyboard. Enter, Escape, Tab, Backspace and the number
//! pad's digits can have none, and no sign is a control character: the trusted screen takes its
//! answers as those.

use alloc::{string::String, vec::Vec};
use crate::keymap::{resolve, MOD_SHIFT};

pub const FILE_MAX: usize = 64 * 1024;
pub const PAIRS_MAX: usize = 1024;
/// Of the short name, which stands in the bar, and of the title.
pub const NAME_MAX: usize = 3;
pub const TITLE_MAX: usize = 64;
const KEYS: usize = 128;

#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub enum Sign {
    #[default]
    None,
    Char(char),
    /// Types nothing, and changes what the next key types.
    Dead(char),
}

#[derive(Clone, PartialEq, Eq, Debug)]
pub struct Layout {
    name: String,
    title: String,
    /// By key: alone, with Shift, with the third level's key, with both.
    keys: Vec<[Sign; 4]>,
    /// Accent, letter and result, in order.
    pairs: Vec<(char, char, char)>,
    chords: Vec<u8>,
    third: bool,
}

/// Why a file is no layout, and in which line, counted from 1.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Refusal {
    pub line: usize,
    pub why: &'static str,
}

impl Default for Layout {
    fn default() -> Self {
        let us = |code: usize, mods| match char::from_u32(resolve(code as u16, mods)) {
            Some(c) if c != '\0' => Sign::Char(c),
            _ => Sign::None,
        };
        let keys = (0..KEYS).map(|k| [us(k, 0), us(k, MOD_SHIFT), Sign::None, Sign::None]).collect();
        Layout { name: "US".into(), title: "US".into(), chords: chords_of(&keys), keys, pairs: Vec::new(), third: false }
    }
}

/// A key that a layout may say something of.
fn may_have_a_line(code: usize) -> bool {
    matches!(code, 2..=13 | 16..=27 | 30..=41 | 43..=53 | 57 | 83 | 86 | 89 | 124)
}

/// The Latin letter of a key of a US keyboard, 0 for a.
fn us_letter(code: usize) -> Option<usize> {
    latin(char::from_u32(resolve(code as u16, 0))?)
}

fn latin(c: char) -> Option<usize> {
    c.is_ascii_lowercase().then(|| c as usize - 'a' as usize)
}

/// For each key the one of a US keyboard whose shortcuts it has: that with the Latin letter
/// that is printed on it, else its own. Where that one's letter is printed on another key, the
/// two change places, so that no two keys have the same.
fn chords_of(keys: &Vec<[Sign; 4]>) -> Vec<u8> {
    let mut printed = [None; 26];
    let mut own = [None; KEYS];
    for (code, key) in keys.iter().enumerate() {
        let (Sign::Char(c) | Sign::Dead(c)) = key[0] else { continue };
        let Some(letter) = latin(c) else { continue };
        if printed[letter].is_none() {
            printed[letter] = Some(code);
            own[code] = (0..KEYS).find(|&k| us_letter(k) == Some(letter));
        }
    }
    let other = |code: usize| us_letter(code).and_then(|letter| printed[letter]);
    (0..KEYS)
        .map(|code| {
            // No key's letter leads to `code`, so the way from it cannot be a ring.
            own[code].unwrap_or_else(|| core::iter::successors(Some(code), |&k| other(k)).last().unwrap_or(code)) as u8
        })
        .collect()
}

fn one_char(word: &str) -> Option<char> {
    let mut chars = word.chars();
    let first = chars.next()?;
    let c = if chars.next().is_none() {
        first
    } else {
        let hex = word.strip_prefix("U+")?;
        if !(2..=6).contains(&hex.len()) || !hex.bytes().all(|b| b.is_ascii_hexdigit()) { return None; }
        char::from_u32(u32::from_str_radix(hex, 16).ok()?)?
    };
    (!c.is_control()).then_some(c)
}

fn sign(word: &str) -> Option<Sign> {
    if word == "none" { return Some(Sign::None); }
    match word.strip_prefix("dead:") {
        Some(accent) => one_char(accent).map(Sign::Dead),
        None => one_char(word).map(Sign::Char),
    }
}

impl Layout {
    pub fn name(&self) -> &str { &self.name }
    pub fn title(&self) -> &str { &self.title }
    /// The right Option key types letters in it, and is no Alt.
    pub fn has_third(&self) -> bool { self.third }

    /// What a key types. One that has nothing for the third level's key types what it does
    /// without it.
    pub fn sign(&self, code: u16, shift: bool, third: bool) -> Sign {
        let Some(key) = self.keys.get(code as usize) else { return Sign::None };
        let third = third && key[2..] != [Sign::None; 2];
        key[usize::from(shift) + 2 * usize::from(third)]
    }

    /// The key of a US keyboard whose shortcuts this one has.
    pub fn chord(&self, code: u16) -> u16 {
        self.chords.get(code as usize).map_or(code, |&k| k.into())
    }

    /// The Latin letter for Control with this key: the printed one, or in a layout that has
    /// none there, a US keyboard's.
    pub fn control(&self, code: u16) -> Option<u32> {
        us_letter(self.chord(code).into()).map(|letter| letter as u32 + 1)
    }

    pub fn pair(&self, accent: char, letter: char) -> Option<char> {
        let at = self.pairs.binary_search_by_key(&(accent, letter), |&(a, l, _)| (a, l)).ok()?;
        Some(self.pairs[at].2)
    }

    pub fn parse(file: &[u8]) -> Result<Layout, Refusal> {
        let no = |line, why| Err(Refusal { line, why });
        if file.len() > FILE_MAX { return no(0, "the file is too long"); }
        let Ok(text) = core::str::from_utf8(file) else { return no(0, "the file is no UTF-8 text") };
        let mut new = Layout { name: String::new(), title: String::new(), ..Layout::default() };
        let mut said = [false; KEYS];
        let mut begun = false;
        for (at, line) in text.lines().enumerate() {
            let at = at + 1;
            let line = line.trim_matches([' ', '\t']);
            if line.is_empty() || line.starts_with('#') { continue; }
            let (what, rest) = line.split_once([' ', '\t']).unwrap_or((line, ""));
            let rest = rest.trim_matches([' ', '\t']);
            let mut words = rest.split([' ', '\t']).filter(|w| !w.is_empty());
            if !begun {
                if (what, rest) != ("keymap", "1") { return no(at, "it does not begin with: keymap 1"); }
                begun = true;
                continue;
            }
            match what {
                "name" => {
                    if !new.name.is_empty() { return no(at, "a second name"); }
                    if !(1..=NAME_MAX).contains(&rest.len()) || !rest.bytes().all(|b| b.is_ascii_alphanumeric()) {
                        return no(at, "a name is one to three letters or digits");
                    }
                    new.name = rest.into();
                }
                "title" => {
                    if !new.title.is_empty() { return no(at, "a second title"); }
                    if rest.is_empty() || rest.chars().count() > TITLE_MAX || rest.chars().any(char::is_control) {
                        return no(at, "a title is up to 64 characters");
                    }
                    new.title = rest.into();
                }
                "key" => {
                    let code = words.next().and_then(|w| w.parse::<usize>().ok());
                    let Some(code) = code.filter(|&c| may_have_a_line(c)) else { return no(at, "no key that a layout may change") };
                    if core::mem::replace(&mut said[code], true) { return no(at, "a second line for this key"); }
                    let mut key = [Sign::None; 4];
                    let mut n = 0;
                    for word in words {
                        let Some(s) = sign(word) else { return no(at, "a sign that no key can type") };
                        if n == key.len() { return no(at, "a key has four signs at most"); }
                        key[n] = s;
                        n += 1;
                    }
                    if n == 0 { return no(at, "a key without a sign"); }
                    new.keys[code] = key;
                }
                "pair" => {
                    let mut three = [' '; 3];
                    for c in &mut three {
                        let Some(is) = words.next().and_then(one_char) else { return no(at, "a pair is an accent, a letter and a result") };
                        *c = is;
                    }
                    if words.next().is_some() { return no(at, "a pair is an accent, a letter and a result"); }
                    if new.pairs.len() == PAIRS_MAX { return no(at, "too many pairs"); }
                    new.pairs.push((three[0], three[1], three[2]));
                }
                _ => return no(at, "a line that begins with no known word"),
            }
        }
        if new.name.is_empty() { return no(0, "no name"); }
        if new.title.is_empty() { new.title = new.name.clone(); }
        new.pairs.sort_unstable();
        if new.pairs.windows(2).any(|w| (w[0].0, w[0].1) == (w[1].0, w[1].1)) { return no(0, "a pair stands there twice"); }
        new.third = new.keys.iter().any(|key| key[2..] != [Sign::None; 2]);
        new.chords = chords_of(&new.keys);
        Ok(new)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::keymap::{Mods, KEY_CAPSLOCK};
    use alloc::format;
    extern crate std;

    const SHIFT: u16 = 42;
    const CTRL: u16 = 29;
    const ALT: u16 = 56;
    const RIGHT_ALT: u16 = 100;
    const SUPER: u16 = 125;

    const CZECH: &str = "# a comment\nkeymap 1\nname CZ\ntitle Czech\n\
        key 2 + 1 ! ~\nkey 3 ě 2 @\nkey 13 dead:´ dead:ˇ\nkey 21 z Z\nkey 44 y Y U+0023\n\
        \tkey  40\t§ !  \r\nkey 41 dead:U+005E dead:°\nkey 83 ,\n\
        pair ´ e é\npair ´ E É\npair ˇ r ř\npair ^ ´ ấ\npair ° U+0020 U+00B0\n";

    fn czech() -> Mods {
        let mut mods = Mods::default();
        mods.set_layout(Layout::parse(CZECH.as_bytes()).unwrap());
        mods
    }

    /// What the keys type, one after another; one in `held` stays down while the next goes.
    fn typed(mods: &mut Mods, keys: &[u16]) -> String {
        let mut out = String::new();
        for &code in keys {
            if mods.update(code, true) { assert_eq!(mods.press(code, false), 0); continue; }
            if let Some(c) = char::from_u32(mods.press(code, false)).filter(|&c| c != '\0') { out.push(c); }
            for held in [SHIFT, CTRL, ALT, RIGHT_ALT, SUPER] { mods.update(held, false); }
        }
        out
    }

    #[test]
    fn a_key_types_what_its_line_says_and_another_what_a_us_one_does() {
        let mut m = czech();
        assert_eq!((m.layout().name(), m.layout().title(), m.layout().has_third()), ("CZ", "Czech", true));
        assert_eq!(typed(&mut m, &[2, SHIFT, 2, 3, SHIFT, 3, 21, SHIFT, 44, 30, 4, 40, 83]), "+1ě2zYa3§,");
        // The third level, and a key that has none of it; one whose fourth is empty types nothing.
        assert_eq!(typed(&mut m, &[RIGHT_ALT, 2, RIGHT_ALT, SHIFT, 2, RIGHT_ALT, 3, RIGHT_ALT, SHIFT, 3, RIGHT_ALT, 30, RIGHT_ALT, 57]), "!~@a ");
        // The left Option is Alt until both are to type letters; without a third level both are.
        for (both, mask, typed_by_it) in [(false, 1u16 << 2, "ě"), (true, 0, "@")] {
            m.both = both;
            m.update(ALT, true);
            assert_eq!(m.mask(), mask);
            assert_eq!(typed(&mut m, &[3]), typed_by_it);
            m.update(RIGHT_ALT, true);
            assert_eq!(m.mask(), 0, "the right one is no Alt");
            m.update(RIGHT_ALT, false);
        }
        m.set_layout(Layout::default());
        m.update(RIGHT_ALT, true);
        assert_eq!((m.mask(), typed(&mut m, &[3])), (1 << 2, "2".into()));
    }

    #[test]
    fn an_accent_is_on_the_letter_after_it() {
        let mut m = czech();
        let (acute, circumflex, e, r, x) = (13, 41, 18, 19, 45);
        assert_eq!(typed(&mut m, &[acute, e, e]), "ée", "once");
        assert_eq!(typed(&mut m, &[acute, SHIFT, e]), "É", "Shift is no key between them");
        assert_eq!(typed(&mut m, &[SHIFT, acute, r]), "ř");
        assert_eq!(typed(&mut m, &[acute, x, acute, 57, acute, acute, e]), "x´´e", "no pair, the space bar, twice");
        assert_eq!(typed(&mut m, &[SHIFT, circumflex, 57]), "°", "a pair with the space bar goes first");
        assert_eq!(typed(&mut m, &[circumflex, acute, e]), "ấe", "two accents that are a pair");
        assert_eq!(typed(&mut m, &[acute, SHIFT, acute, r]), "ř", "two that are none: the second waits");
        assert_eq!(typed(&mut m, &[acute, 103, e, acute, 28, e]), "e\re", "an arrow or Enter ends it");
        assert_eq!(typed(&mut m, &[acute, CTRL, 46, e, SUPER, acute, e]), "\u{3}e´e", "a shortcut too, and it has the sign itself");
        // A repeat neither ends nor doubles it, and the lock and the layout's change do what they say.
        assert_eq!((m.press(acute, false), m.press(acute, true), m.press(acute, true), m.press(e, false)), (0, 0, 0, 'é' as u32));
        m.press(acute, false);
        assert_eq!(m.press(KEY_CAPSLOCK, false), 0);
        m.caps = true;
        assert_eq!(typed(&mut m, &[e]), "É");
        assert_eq!(m.press(acute, false), 0);
        m.set_layout(Layout::parse(CZECH.as_bytes()).unwrap());
        assert_eq!(typed(&mut m, &[e]), "E");
        assert_eq!(m.press(acute, false), 0);
        m.release();
        assert_eq!((typed(&mut m, &[e]).as_str(), m.layout().name()), ("E", "CZ"), "the keys let go take it along and nothing else");
    }

    #[test]
    fn an_accent_is_for_a_letter_of_the_same_place() {
        let mut m = czech();
        let (acute, e) = (13, 18);
        m.at(7);
        assert_eq!(m.press(acute, false), 0);
        m.at(7);
        assert_eq!(m.press(e, false), 'é' as u32, "where it was typed");
        for places in [&[8][..], &[8, 7], &[0]] {
            m.at(7);
            assert_eq!(m.press(acute, false), 0);
            for &place in places { m.at(place); }
            assert_eq!(m.press(e, false), 'e' as u32, "{places:?}");
        }
        m.press(acute, false);
        m.drop_accent();
        assert_eq!(m.press(e, false), 'e' as u32, "a shortcut that no program saw");
    }

    #[test]
    fn control_is_with_a_key_that_types_nothing_too() {
        let mut m = Mods::default();
        m.set_layout(Layout::parse(b"keymap 1\nname X\nkey 46 none none none none\nkey 21 none Z\nkey 44 y Y\nkey 2 none\n").unwrap());
        assert_eq!(typed(&mut m, &[46, CTRL, 46, CTRL, 44]), "\u{3}\u{19}", "by its place, as where there is no Latin letter");
        assert_eq!(typed(&mut m, &[CTRL, 2, ALT, 46, SUPER, 46]), "", "and nothing else makes a letter of it");
    }

    #[test]
    fn the_lock_turns_every_letter_that_has_a_capital() {
        let mut m = Mods::default();
        m.set_layout(Layout::parse("keymap 1\nname X\nkey 3 ě 2\nkey 4 ß ẞ\nkey 5 ŉ\nkey 6 я Я\nkey 7 ª º".as_bytes()).unwrap());
        m.caps = true;
        assert_eq!(typed(&mut m, &[3, SHIFT, 3, 4, SHIFT, 4, 5, 6, SHIFT, 6, 7, 30, SHIFT, 30]), "Ě2ẞẞŉЯЯªAA");
        assert_eq!(typed(&mut m, &[ALT, 3, SUPER, 30]), "ěa", "but none of a shortcut");
    }

    /// Control and the shortcuts go by the letter that is printed on a key, and by its place
    /// where there is no Latin one. No two keys have the same.
    #[test]
    fn a_shortcut_is_where_its_letter_is_printed() {
        let french = "keymap 1\nname FR\nkey 2 & 1\nkey 3 é 2\nkey 16 a A\nkey 17 z Z\nkey 30 q Q\nkey 39 m M\nkey 44 w W\n\
            key 50 , ?\nkey 51 ; .\n";
        let russian = "keymap 1\nname RU\nkey 46 с С\nkey 45 ч Ч\nkey 39 ж Ж\n";
        for (file, keys) in [
            (CZECH, &[(21u16, 44u16), (44, 21), (3, 3), (30, 30), (125, 125)][..]),
            (french, &[(16, 30), (30, 16), (17, 44), (44, 17), (39, 50), (50, 39), (2, 2), (51, 51)]),
            (russian, &[(46, 46), (45, 45), (39, 39)]),
        ] {
            let layout = Layout::parse(file.as_bytes()).unwrap();
            for &(code, chord) in keys { assert_eq!(layout.chord(code), chord, "{} key {code}", layout.name()); }
        }
        let mut m = Mods::default();
        m.set_layout(Layout::parse(french.as_bytes()).unwrap());
        assert_eq!(typed(&mut m, &[CTRL, 16, CTRL, 39, CTRL, SHIFT, 39, CTRL, 50, CTRL, 2]), "\u{1}\r\r,&");
        assert_eq!((m.chord(16), m.chord(30), m.chord(18)), (30, 16, 18));
        m.set_layout(Layout::parse(russian.as_bytes()).unwrap());
        assert_eq!(typed(&mut m, &[CTRL, 46, 46, CTRL, 39, CTRL, 28]), "\u{3}сж\r");
        assert_eq!((m.chord(200), m.press(200, false)), (200, 0), "a key past the table");
    }

    fn draw(x: &mut u64, n: usize) -> usize {
        *x ^= *x << 13; *x ^= *x >> 7; *x ^= *x << 17;
        (*x >> 11) as usize % n
    }

    /// Any letters on any keys: each key has one key's shortcuts, and one printed letter its own.
    #[test]
    fn no_two_keys_have_the_same_shortcuts() {
        let (mut x, mut moved, mut twice) = (0x9E37_79B9_7F4A_7C15u64, 0, 0);
        for _ in 0..400 {
            let mut keys: Vec<[Sign; 4]> = Layout::default().keys;
            for _ in 0..draw(&mut x, 60) {
                let code = draw(&mut x, KEYS);
                keys[code][0] = [Sign::None, Sign::Char('ě'), Sign::Dead('´'), Sign::Char((b'a' + draw(&mut x, 26) as u8) as char)][draw(&mut x, 4)];
            }
            let chords = chords_of(&keys);
            let mut had = [false; KEYS];
            for &k in &chords { assert!(!core::mem::replace(&mut had[k as usize], true), "{chords:?}"); }
            let mut seen = [false; 26];
            for (code, key) in keys.iter().enumerate() {
                let Sign::Char(c) = key[0] else { continue };
                let Some(letter) = latin(c) else { continue };
                if core::mem::replace(&mut seen[letter], true) { twice += 1; continue; }
                assert_eq!(us_letter(chords[code] as usize), Some(letter));
                moved += usize::from(chords[code] as usize != code);
            }
        }
        assert!(moved > 1000 && twice > 1000, "{moved} {twice}");
    }

    #[test]
    fn a_file_that_is_none_is_refused_and_says_where() {
        let good = "keymap 1\nname US\n";
        for (line, more) in [
            (3, "name CZ"), (3, "key 28 a"), (3, "key 1 a"), (3, "key 15 a"), (3, "key 14 a"), (3, "key 96 a"), (3, "key 71 a"),
            (3, "key 300 a"), (3, "key x a"), (3, "key"), (3, "key 2"), (3, "key 2 ab"), (3, "key 2 a b c d e"), (3, "key -2 a"),
            (3, "key 2 U+000D"), (3, "key 2 a U+001B"), (3, "key 2 \u{7f}"), (3, "key 2 dead:\u{8}"), (3, "key 2 U+0085"), (3, "key 2 dead:"),
            (3, "key 2 U+D800"), (3, "key 2 U+110000"), (3, "key 2 U+1"), (3, "key 2 U+0000041"), (3, "key 2 U++041"),
            (3, "pair a b"), (3, "pair a b c d"), (3, "pair a b U+0003"), (3, "pair none b c"), (3, "keymap 1"), (3, "Key 2 a"),
            (3, "title"), (3, "title a\u{1b}[2J"), (4, "key 2 a\nkey 2 b"), (4, "title a\ntitle b"), (0, "pair a b c\npair a b d"),
        ] {
            let got = Layout::parse(format!("{good}{more}\n").as_bytes()).map_err(|r| r.line);
            assert_eq!(got, Err(line), "{more:?}");
        }
        for (line, all) in [(0, ""), (0, "keymap 1\n"), (1, "keymap 2\nname US"), (1, "name US"), (2, "keymap 1\nname"), (2, "keymap 1\nname FOUR"),
            (2, "keymap 1\nname É"), (1, "\u{feff}keymap 1")] {
            assert_eq!(Layout::parse(all.as_bytes()).map_err(|r| r.line), Err(line), "{all:?}");
        }
        assert!(Layout::parse(b"keymap 1\nname \xff\n").is_err());
        // Each bound: what it lets in, and one more.
        let pairs = |n: u32| (0..n).fold(String::from(good), |s, i| s + &format!("pair ´ U+{:04X} a\n", 0x100 + i));
        assert_eq!(Layout::parse(pairs(PAIRS_MAX as u32).as_bytes()).unwrap().pairs.len(), PAIRS_MAX);
        assert_eq!(Layout::parse(pairs(PAIRS_MAX as u32 + 1).as_bytes()).map_err(|r| r.line), Err(PAIRS_MAX + 3));
        let long = |n: usize| { let mut s = String::from(good); while s.len() < n { s.push('#'); } s };
        assert!(Layout::parse(long(FILE_MAX).as_bytes()).is_ok() && Layout::parse(long(FILE_MAX + 1).as_bytes()).is_err());
        for (n, ok) in [(TITLE_MAX, true), (TITLE_MAX + 1, false)] {
            let title: String = core::iter::repeat('ě').take(n).collect();
            assert_eq!(Layout::parse(format!("{good}title {title}").as_bytes()).is_ok(), ok);
        }
        assert_eq!(Layout::parse(good.as_bytes()).unwrap(), Layout::default(), "a file without a key is the one built in");
    }

    const DIR: &str = concat!(env!("CARGO_MANIFEST_DIR"), "/../lib/keymap");

    #[test]
    fn the_quotes_of_a_us_keyboard_are_typed_with_the_space_bar_where_they_wait() {
        let mut m = Mods::default();
        m.set_layout(Layout::parse(&std::fs::read(format!("{DIR}/us-intl")).unwrap()).unwrap());
        assert_eq!(typed(&mut m, &[40, 57, SHIFT, 40, 57, 40, 18, SHIFT, 40, 22]), "'\"éü");
    }

    /// The layouts that every system has (tools/keymap-from-xkb.py). Each can type what a shell
    /// asks for, by a key or by an accent and the space bar.
    #[test]
    fn the_systems_own_layouts() {
        let mut names = Vec::new();
        for file in std::fs::read_dir(DIR).unwrap() {
            let file = file.unwrap();
            let word = file.file_name().into_string().unwrap();
            if word == "COPYING" { continue; }
            assert!(matches!(crate::choice::Whose::parse(&word), Some(crate::choice::Whose::File(_))), "{word}");
            let layout = Layout::parse(&std::fs::read(file.path()).unwrap()).unwrap_or_else(|why| panic!("{word}: {why:?}"));
            assert!(!names.contains(&layout.name), "{word}: a second {}", layout.name);
            names.push(layout.name.clone());
            let mut can = Vec::new();
            for (shift, third) in [(false, false), (true, false), (false, true), (true, true)] {
                for code in (0..KEYS as u16).filter(|&c| may_have_a_line(c.into())) {
                    let mut m = Mods::default();
                    m.set_layout(layout.clone());
                    let hold = |m: &mut Mods, down| { m.update(SHIFT, shift && down); m.update(RIGHT_ALT, third && down && m.layout().has_third()); };
                    hold(&mut m, true);
                    let one = m.press(code, false);
                    hold(&mut m, false);
                    can.push(if one != 0 { one } else { m.press(57, false) });
                }
            }
            for c in ' '..='~' { assert!(can.contains(&(c as u32)), "{word} cannot type {c}"); }
            let letters = (0..KEYS).filter(|&k| layout.chord(k as u16) != k as u16).count();
            assert!(('a'..='z').all(|c| layout.keys.iter().any(|k| k[0] == Sign::Char(c))), "{word} has not every letter on a key; {letters} are elsewhere");
            assert_eq!(word == "us", layout.keys == Layout::default().keys && layout.pairs.is_empty(), "{word}");
        }
        assert!(names.len() >= 20, "{}", names.len());
    }

    #[test]
    fn the_lock_takes_a_keys_own_capital() {
        let file = |name: &str| Layout::parse(&std::fs::read(format!("{DIR}/{name}")).unwrap()).unwrap();
        for (name, keys, plain, locked) in [("tr", [23u16, 40, 30], "ıia", "Iİ" ), ("cz", [3, 21, 31], "ězs", "ĚZS"), ("de", [12, 39, 21], "ßöz", "ßÖZ")] {
            let mut m = Mods::default();
            m.set_layout(file(name));
            assert_eq!(typed(&mut m, &keys), plain, "{name}");
            m.caps = true;
            assert!(typed(&mut m, &keys).starts_with(locked), "{name}");
        }
        let mut m = Mods::default();
        m.set_layout(file("cz"));
        m.caps = true;
        assert_eq!(typed(&mut m, &[RIGHT_ALT, 31]), "Đ", "not the sharp S that its key has with Shift");
    }

    /// Whatever stands in a file: if it is taken, Enter, Escape, Tab, Backspace and the pad
    /// are where they were, and no other key types a control character without Control.
    #[test]
    fn no_file_moves_the_answers_of_the_trusted_screen() {
        const WORDS: [&str; 24] = ["key 2 ", "key 28 ", "key 1 ", "key 57 ", "key 83 ", "pair ", "\n", "\n", "\n", " ", "none", "dead:", "U+000D", "U+001B ",
            "U+0061 ", "é ", "´ ", "a ", "\r", "\u{1b}", "\t", "# ", "key 13 dead:´ ", "pair ´ a á\n"];
        let (mut x, mut taken) = (0x2545_F491_4F6C_DD1Du64, 0);
        let us = Layout::default();
        for _ in 0..60_000 {
            let mut file = String::from("keymap 1\nname X\n");
            for _ in 0..1 + draw(&mut x, 7) { file += WORDS[draw(&mut x, WORDS.len())]; }
            let Ok(layout) = Layout::parse(file.as_bytes()) else { continue };
            taken += usize::from(layout.keys != us.keys);
            let mut m = Mods::default();
            m.set_layout(layout);
            for code in 0..KEYS as u16 {
                let c = char::from_u32(m.press(code, false)).unwrap();
                if matches!(code, 1 | 14 | 15 | 28 | 55 | 71..=82 | 96 | 98 | 117) {
                    assert_eq!(c as u32, resolve(code, 0), "{file:?}");
                } else {
                    assert!(c == '\0' || !c.is_control(), "key {code}: {file:?}");
                }
            }
        }
        assert!(taken > 1000, "{taken}");
    }
}
