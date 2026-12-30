//! The keyboard's layout in the top bar (HALCYON-INSTRUMENT 8.1): what the compositor says is in
//! force, the menu of what may be chosen, and the choice that a person keeps (TAPESTRY 18.4).
//! Words and titles only: a layout's own text is read by the compositor and the trusted screen.

use alloc::string::{String, ToString};
use alloc::vec::Vec;
use alloc::format;

use crate::menu::{Action, Menu, MenuItem, Pointer};

/// Under the home: the choice, as the verb takes it.
pub const USER_REL: &str = "/lib/halcyon/keymap";
/// The compositor's verb, and what the actions of the menu begin with.
pub const VERB: &str = "keymap ";
/// The compositor's list of what the verb takes.
pub const LIST: &str = "keymaps";
/// More than a system has. The list comes from another program.
const LISTED_MAX: usize = 128;
/// Longer than any word of the verb with its ` both`.
const KEPT_MAX: usize = 32;
const MAC: &str = "mac";
const BOTH: &str = " both";

/// What the keys go by. With no name, and so no item in the bar, where the compositor says none.
#[derive(Clone, PartialEq, Eq, Debug, Default)]
pub struct InForce {
    /// `mac`, or the name of one of the system's.
    pub word: String,
    /// Both Option keys type the third letters, not the right one alone.
    pub both: bool,
    pub name: String,
    pub title: String,
}

impl InForce {
    /// The compositor's line, `cz right CZ Czech`.
    pub fn parse(line: &str) -> InForce {
        let parts: Vec<&str> = line.splitn(4, ' ').collect();
        match parts[..] {
            [word, keys @ ("right" | "both"), name, title] if !word.is_empty() && !name.is_empty() => InForce {
                word: word.into(),
                both: keys == "both",
                name: name.into(),
                title: title.into(),
            },
            _ => InForce::default(),
        }
    }
}

/// One that may be chosen: a line of the compositor's list, `cz CZ Czech`.
#[derive(Clone, PartialEq, Eq, Debug)]
pub struct Listed {
    pub word: String,
    pub title: String,
}

pub fn listed(text: &str) -> Vec<Listed> {
    let one = |line: &str| {
        let mut parts = line.splitn(3, ' ');
        let (word, _, title) = (parts.next()?, parts.next()?, parts.next()?);
        (!word.is_empty()).then(|| Listed { word: word.into(), title: title.into() })
    };
    text.lines().take(LISTED_MAX).filter_map(one).collect()
}

/// The menu: the Mac's own where there is a Mac, the Option keys, the system's by their titles. A
/// check stands at what is in force, and the selection is there when it opens.
pub fn menu(now: &InForce, list: &[Listed]) -> Menu {
    let item = |label: &str, word: &str, both: bool, checked: bool| {
        let mut it = MenuItem::new(label, Action::Internal(format!("{VERB}{word}{}", if both { BOTH } else { "" })));
        it.checked = checked;
        it
    };
    let (macs, files): (Vec<&Listed>, Vec<&Listed>) = list.iter().partition(|l| l.word == MAC);
    let keys = if macs.is_empty() { "Both Alt keys type letters" } else { "Both Option keys type letters" };
    let mut items = Vec::new();
    items.extend(macs.first().map(|_| item("As on the Mac", MAC, now.both, now.word == MAC)));
    items.push(item(keys, &now.word, !now.both, now.both));
    for l in files {
        items.push(item(&l.title, &l.word, now.both, now.word == l.word));
    }
    let third = items.len() - list.iter().filter(|l| l.word != MAC).count();
    for ruled in [third - 1, third] {
        if let Some(it) = items.get_mut(ruled).filter(|_| ruled > 0) {
            it.separator_before = true;
        }
    }
    let sel = items.iter().position(|it| it.checked && it.label != keys).unwrap_or(0);
    Menu { ty: "Keyboard".into(), refv: now.title.clone(), items, sel, top: 0, pointer: Pointer::Unseen }
}

/// What the footer says of a choice.
pub fn said(choice: &str, list: &[Listed]) -> String {
    let (word, both) = choice.strip_suffix(BOTH).map_or((choice, false), |word| (word, true));
    let title = match list.iter().find(|l| l.word == word) {
        _ if word == MAC => "As on the Mac".to_string(),
        Some(l) => l.title.clone(),
        None => word.to_string(),
    };
    format!("KEYBOARD \u{b7} {}{}", title.to_uppercase(), if both { " \u{b7} BOTH OPTION KEYS" } else { "" })
}

/// The choice in the person's file: its first line, when that can be one. Whether there is such a
/// layout the compositor says.
pub fn kept(text: &str) -> Option<&str> {
    let line = text.lines().next()?.trim();
    let fits = |b: u8| b.is_ascii_lowercase() || b.is_ascii_digit() || b == b'-' || b == b' ';
    ((1..=KEPT_MAX).contains(&line.len()) && line.bytes().all(fits)).then_some(line)
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec;

    const LIST_TEXT: &str = "mac DE German\nbe BE Belgian\ncz CZ Czech\nus US US\nus-intl US US, International\n";

    fn now(line: &str) -> InForce {
        InForce::parse(line)
    }

    /// Each row: its label, what it does, its check, the rule above it.
    fn rows(m: &Menu) -> Vec<(&str, &str, bool, bool)> {
        m.items
            .iter()
            .map(|it| match &it.action {
                Action::Internal(act) => (it.label.as_str(), act.as_str(), it.checked, it.separator_before),
                Action::Command(c) => panic!("a command for the shell: {c}"),
            })
            .collect()
    }

    #[test]
    fn the_compositors_line_is_whole_or_nothing() {
        let is = |word: &str, both, name: &str, title: &str| InForce { word: word.into(), both, name: name.into(), title: title.into() };
        assert_eq!(now("cz right CZ Czech"), is("cz", false, "CZ", "Czech"));
        assert_eq!(now("mac both EN ABC \u{2013} Extended"), is("mac", true, "EN", "ABC \u{2013} Extended"));
        for none in ["", "cz", "cz right CZ", "cz left CZ Czech", " right CZ Czech", "cz right  Czech", "CZ Czech"] {
            assert_eq!(now(none), InForce::default(), "{none:?}");
        }
    }

    #[test]
    fn the_list_is_read_line_by_line_and_has_an_end() {
        let list = listed(LIST_TEXT);
        assert_eq!(list.len(), 5);
        assert_eq!((list[4].word.as_str(), list[4].title.as_str()), ("us-intl", "US, International"));
        assert_eq!(listed("cz\ncz CZ\n\n CZ Czech\nde DE German\n").len(), 1, "what is no line of it is left out");
        assert_eq!(listed(&"cz CZ Czech\n".repeat(1000)).len(), LISTED_MAX);
    }

    #[test]
    fn the_menu_says_what_is_in_force_and_offers_the_rest() {
        let m = menu(&now("cz right CZ Czech"), &listed(LIST_TEXT));
        assert_eq!((m.ty.as_str(), m.refv.as_str(), m.sel), ("Keyboard", "Czech", 3));
        assert_eq!(rows(&m), vec![
            ("As on the Mac", "keymap mac", false, false),
            ("Both Option keys type letters", "keymap cz both", false, true),
            ("Belgian", "keymap be", false, true),
            ("Czech", "keymap cz", true, false),
            ("US", "keymap us", false, false),
            ("US, International", "keymap us-intl", false, false),
        ]);
        // Both keys: every other choice keeps them, and the row about them gives the left one back.
        let m = menu(&now("mac both DE German"), &listed(LIST_TEXT));
        assert_eq!((m.refv.as_str(), m.sel), ("German", 0));
        assert_eq!(rows(&m)[..3], [
            ("As on the Mac", "keymap mac both", true, false),
            ("Both Option keys type letters", "keymap mac", true, true),
            ("Belgian", "keymap be both", false, true),
        ]);
        // It opens on the layout, not on the check of the keys above it.
        assert_eq!(menu(&now("cz both CZ Czech"), &listed(LIST_TEXT)).sel, 3);
    }

    #[test]
    fn without_a_mac_the_menu_does_not_speak_of_one() {
        let m = menu(&now("us right US US"), &listed(&LIST_TEXT[LIST_TEXT.find('\n').unwrap() + 1..]));
        assert_eq!(rows(&m)[..2], [
            ("Both Alt keys type letters", "keymap us both", false, false),
            ("Belgian", "keymap be", false, true),
        ]);
        assert_eq!((m.items.len(), m.sel), (5, 3));
        // The Mac's went away while it was in force: its word is still what the row about the keys says.
        let m = menu(&now("mac right DE German"), &listed("us US US\n"));
        assert_eq!((rows(&m)[0].1, m.sel), ("keymap mac both", 0));
        // A Mac alone, with none of the system's: the last rule has no row to stand over.
        let m = menu(&now("mac right DE German"), &listed("mac DE German\n"));
        assert_eq!(rows(&m).iter().map(|r| r.3).collect::<Vec<_>>(), [false, true]);
    }

    #[test]
    fn a_choice_is_said_by_its_title() {
        let list = listed(LIST_TEXT);
        assert_eq!(said("cz", &list), "KEYBOARD \u{b7} CZECH");
        assert_eq!(said("us-intl both", &list), "KEYBOARD \u{b7} US, INTERNATIONAL \u{b7} BOTH OPTION KEYS");
        assert_eq!(said("mac", &list), "KEYBOARD \u{b7} AS ON THE MAC");
        assert_eq!(said("xx", &list), "KEYBOARD \u{b7} XX");
    }

    #[test]
    fn the_persons_file_gives_a_choice_or_nothing() {
        for (text, choice) in [
            ("cz", Some("cz")),
            ("cz both\n", Some("cz both")),
            ("  us-intl \nde\n", Some("us-intl")),
            ("", None),
            ("\ncz\n", None),
            ("Cz", None),
            ("../cz", None),
            ("cz\u{7}", None),
        ] {
            assert_eq!(kept(text), choice, "{text:?}");
        }
        assert_eq!(kept(&"x".repeat(KEPT_MAX)).map(str::len), Some(KEPT_MAX));
        assert_eq!(kept(&"x".repeat(KEPT_MAX + 1)), None);
        // What the menu sends is what the file may hold.
        for it in menu(&now("cz both CZ Czech"), &listed(LIST_TEXT)).items {
            let Action::Internal(act) = it.action else { panic!() };
            let choice = act.strip_prefix(VERB).unwrap();
            assert_eq!(kept(choice), Some(choice));
        }
    }
}
