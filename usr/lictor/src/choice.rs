//! Which keyboard layout is in force (docs/TAPESTRY.md 18.4). Both owners of the keys, the
//! compositor and the trusted screen, keep one of these each and read the texts themselves:
//! what passes between them is a choice, which is a word, and never a layout.
//!
//! The words: `mac` for the layout that is in force on the Mac, the name of one of the system's
//! layouts, or `system` for what this machine has for whoever has chosen nothing. That is
//! `thylacine.keymap=` and one of the other words on the kernel's command line, else `mac`.
//!
//! The system's layouts are files of the boot image. Both owners were started from it and have
//! it for their root: a disk's files are not in their names, and they have no right to its
//! server. So a layout is there before any disk is, and for the first passphrase.

use alloc::{format, string::String, vec::Vec};
use crate::layout::{Layout, Refusal};

pub const NAME_MAX: usize = 16;
const BOOT_KEY: &[u8] = b"thylacine.keymap=";
const DIR: &str = "/lib/keymap/";

#[derive(Clone, PartialEq, Eq, Debug, Default)]
pub enum Choice {
    #[default]
    System,
    Mac,
    File(String),
}

impl Choice {
    pub fn parse(word: &str) -> Option<Choice> {
        let named = |w: &str| (1..=NAME_MAX).contains(&w.len())
            && w.bytes().all(|b| b.is_ascii_lowercase() || b.is_ascii_digit() || b == b'-');
        match word {
            "system" => Some(Choice::System),
            "mac" => Some(Choice::Mac),
            w if named(w) => Some(Choice::File(w.into())),
            _ => None,
        }
    }
    pub fn word(&self) -> &str {
        match self {
            Choice::System => "system",
            Choice::Mac => "mac",
            Choice::File(name) => name,
        }
    }
}

/// The choice and the texts that were read for it.
pub struct Kept {
    choice: Choice,
    /// What `system` stands for, which is never itself.
    system: Choice,
    /// The system's layout that is chosen, if one is.
    file: Option<Layout>,
    /// The Mac's last one. It is kept while the line to the Mac is gone.
    mac: Option<Layout>,
    /// The last one that was told; None for the one that is built in, by which the owner begins.
    given: Option<Layout>,
    next: Option<Layout>,
    refused: Option<String>,
}

/// What the owner has not heard yet.
#[derive(Default, PartialEq, Eq, Debug)]
pub struct News {
    pub layout: Option<Layout>,
    /// Somebody chose it, so it may be said. What comes without that is not: it can come while a
    /// login prints its prompt.
    pub chosen: bool,
    /// Why a text that was to be in force is not, for the log.
    pub refused: Option<String>,
}

fn refusal(what: &str, Refusal { line, why }: Refusal) -> String {
    if line == 0 { format!("{what}: {why}") } else { format!("{what}: line {line}: {why}") }
}

/// The layout of a name, by whatever reads a file of the boot image.
fn of_file(name: &str, read: impl FnOnce(&str) -> Option<Vec<u8>>) -> Result<Layout, String> {
    let path = format!("{DIR}{name}");
    let text = read(&path).ok_or_else(|| format!("{path}: not found"))?;
    Layout::parse(&text).map_err(|why| refusal(&path, why))
}

impl Kept {
    pub const fn new() -> Self {
        Kept { choice: Choice::System, system: Choice::Mac, file: None, mac: None, given: None, next: None, refused: None }
    }

    /// Before the first key: what the kernel's command line has for this machine, by its last
    /// word for it. One that is no choice, or of a layout that is not there, is said and is none.
    pub fn begin(&mut self, bootargs: &[u8], read: impl FnOnce(&str) -> Option<Vec<u8>>) {
        let words = bootargs.split(|b| b.is_ascii_whitespace() || *b == 0);
        let Some(word) = words.filter_map(|w| w.strip_prefix(BOOT_KEY)).last() else { return };
        let choice = core::str::from_utf8(word).ok().and_then(Choice::parse).filter(|c| *c != Choice::System);
        let file = match &choice {
            None => Err("it is mac or the name of a layout".into()),
            Some(Choice::File(name)) => of_file(name, read).map(Some),
            Some(_) => Ok(None),
        };
        match file {
            Ok(file) => (self.system, self.file) = (choice.unwrap_or(Choice::Mac), file),
            Err(why) => self.refused = Some(format!("thylacine.keymap: {why}")),
        }
        self.settle();
    }

    /// What is refused changes nothing. A file is read each time it is chosen.
    pub fn choose(&mut self, choice: &Choice, read: impl FnOnce(&str) -> Option<Vec<u8>>) -> Result<(), String> {
        let meant = if *choice == Choice::System { &self.system } else { choice };
        self.file = match meant {
            Choice::File(name) => Some(of_file(name, read)?),
            _ => None,
        };
        self.choice = choice.clone();
        self.settle();
        Ok(())
    }

    /// The Mac's layout, each time it is another.
    pub fn mac(&mut self, text: &[u8]) {
        match Layout::parse(text) {
            Ok(layout) => self.mac = Some(layout),
            Err(why) => self.refused = Some(refusal("the Mac's keymap", why)),
        }
        self.settle();
    }

    fn settle(&mut self) {
        let now = self.file.as_ref().or(self.mac.as_ref()).cloned().unwrap_or_default();
        let same = match &self.given { Some(given) => *given == now, None => now == Layout::default() };
        self.next = (!same).then_some(now);
    }

    pub fn news(&mut self) -> News {
        let layout = self.next.take();
        if layout.is_some() { self.given.clone_from(&layout); }
        News { chosen: layout.is_some() && self.choice != Choice::System, layout, refused: self.refused.take() }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::string::ToString;

    fn text(name: &str) -> String { format!("keymap 1\nname {name}\nkey 21 z Z\n") }
    fn name(kept: &mut Kept) -> Option<String> { kept.news().layout.map(|l| l.name().to_string()) }
    fn file(name: &str) -> Choice { Choice::File(name.into()) }
    /// The boot image: cz and de, us, which is the one built in, and one that is no layout.
    fn image(path: &str) -> Option<Vec<u8>> {
        match path {
            "/lib/keymap/cz" => Some(text("CZ").into()),
            "/lib/keymap/de" => Some(text("DE").into()),
            "/lib/keymap/us" => Some(b"keymap 1\nname US\n".to_vec()),
            "/lib/keymap/bad" => Some(b"keymap 1\n".to_vec()),
            _ => None,
        }
    }
    fn unasked(path: &str) -> Option<Vec<u8>> { panic!("{path} was read") }

    #[test]
    fn a_choice_is_a_word_that_leads_nowhere_else() {
        for (word, choice) in [("system", Choice::System), ("mac", Choice::Mac), ("cz", file("cz")),
                               ("us-intl", file("us-intl")), ("0123456789abcdef", file("0123456789abcdef"))] {
            assert_eq!(Choice::parse(word), Some(choice.clone()));
            assert_eq!(choice.word(), word);
        }
        for word in ["", "..", "a/b", "/cz", "CZ", "cz ", "c z", "cz\n", "cz\0", "č", "0123456789abcdefg"] {
            assert_eq!(Choice::parse(word), None, "{word:?}");
        }
    }

    #[test]
    fn without_a_choice_it_is_the_machines_then_the_macs_then_us() {
        let mut kept = Kept::new();
        kept.begin(b"console=ttyAMA0 thylacine.scale=200\0", unasked);
        assert_eq!(kept.news(), News::default(), "the owner has the one that is built in already");
        kept.mac(text("M1").as_bytes());
        let news = kept.news();
        assert_eq!((news.layout.map(|l| l.name().to_string()), news.chosen), (Some("M1".into()), false), "the Mac's as soon as it is there");

        // The last word counts, and only a whole one.
        for line in [&b"thylacine.keymap=cz"[..], b"a thylacine.keymap=de thylacine.keymap=cz\0", b"thylacine.keymap=cz\nxthylacine.keymap=de"] {
            let mut kept = Kept::new();
            kept.begin(line, image);
            let news = kept.news();
            assert_eq!((news.layout.map(|l| l.name().to_string()), news.chosen), (Some("CZ".into()), false), "{line:?}");
            kept.mac(text("M1").as_bytes());
            assert_eq!(kept.news(), News::default(), "the machine has its own");
            kept.choose(&Choice::Mac, unasked).unwrap();
            assert_eq!(name(&mut kept), Some("M1".into()));
            kept.choose(&Choice::System, image).unwrap();
            assert_eq!(name(&mut kept), Some("CZ".into()), "and has it again");
        }
        let mut kept = Kept::new();
        kept.mac(text("M1").as_bytes());
        kept.begin(b"thylacine.keymap=mac", unasked);
        assert_eq!(name(&mut kept), Some("M1".into()));

        for (bad, why) in [("", "it is mac or the name of a layout"), ("system", "it is mac or the name of a layout"), ("../x", "it is mac or the name of a layout"),
                           ("\u{e9}", "it is mac or the name of a layout"), ("xx", "/lib/keymap/xx: not found"), ("bad", "/lib/keymap/bad: no name")] {
            let mut kept = Kept::new();
            kept.begin(format!("thylacine.keymap={bad} x").as_bytes(), image);
            assert_eq!(kept.news(), News { refused: Some(format!("thylacine.keymap: {why}")), ..News::default() }, "{bad:?}");
            kept.choose(&file("de"), image).unwrap();
            kept.choose(&Choice::System, unasked).unwrap();
            kept.mac(text("M1").as_bytes());
            assert_eq!(name(&mut kept), Some("M1".into()), "as if there were no word: {bad:?}");
        }
    }

    #[test]
    fn what_is_told_is_what_changed() {
        let mut kept = Kept::new();
        kept.mac(text("M1").as_bytes());
        assert_eq!(name(&mut kept), Some("M1".into()));
        assert_eq!(kept.news(), News::default(), "once");
        kept.mac(text("M1").as_bytes());
        assert_eq!(kept.news(), News::default(), "the same one again");
        kept.mac(text("M2").as_bytes());
        kept.mac(text("M1").as_bytes());
        assert_eq!(kept.news(), News::default(), "there and back between two looks");

        kept.choose(&file("de"), image).unwrap();
        kept.mac(text("M3").as_bytes());
        let news = kept.news();
        assert_eq!((news.layout.map(|l| l.name().to_string()), news.chosen), (Some("DE".into()), true), "the Mac's is not in force");
        kept.mac(text("M4").as_bytes());
        assert_eq!(kept.news(), News::default());
        kept.choose(&Choice::Mac, unasked).unwrap();
        let news = kept.news();
        assert_eq!((news.layout.map(|l| l.name().to_string()), news.chosen), (Some("M4".into()), true), "and it was kept all the same");
        kept.choose(&file("us"), image).unwrap();
        assert_eq!(name(&mut kept), Some("US".into()), "back to the one that is built in");
        kept.choose(&file("us"), image).unwrap();
        assert_eq!(kept.news(), News::default());
    }

    #[test]
    fn what_is_refused_changes_nothing_and_is_said() {
        let mut kept = Kept::new();
        kept.mac(text("M1").as_bytes());
        kept.news();
        kept.mac(b"keymap 2\n");
        assert_eq!(kept.news(), News { refused: Some("the Mac's keymap: line 1: it does not begin with: keymap 1".into()), ..News::default() });
        kept.choose(&file("de"), image).unwrap();
        kept.news();
        for (word, why) in [("xx", "/lib/keymap/xx: not found"), ("bad", "/lib/keymap/bad: no name")] {
            assert_eq!(kept.choose(&file(word), image), Err(why.into()));
            assert_eq!(kept.news(), News::default(), "whoever chose it is answered, and the one before stays");
        }
        kept.mac(text("M2").as_bytes());
        assert_eq!(kept.news(), News::default(), "the choice before too");
    }
}
