//! Which keyboard layout is in force (docs/TAPESTRY.md 18.4). Both owners of the keys, the
//! compositor and the trusted screen, keep one of these each and read the texts themselves:
//! what passes between them is a choice, which is a word, and never a layout.
//!
//! The words: `mac` for the layout that is in force on the Mac, the name of a file of the
//! system's, or `system` for what this machine has for whoever has chosen nothing.

use alloc::{format, string::String};
use crate::layout::{Layout, Refusal};

pub const NAME_MAX: usize = 16;
/// The word for whoever has chosen none. Where there is no such file, it is `mac`.
pub const SYSTEM_FILE: &str = "/lib/halcyon/keymap";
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

/// A text that is to be read next.
#[derive(Clone, PartialEq, Eq, Debug)]
pub enum Wanted { System, File(String) }

impl Wanted {
    pub fn path(&self) -> String {
        match self {
            Wanted::System => SYSTEM_FILE.into(),
            Wanted::File(name) => format!("{DIR}{name}"),
        }
    }
}

/// The choice and the texts that were read for it.
#[derive(Default)]
pub struct Kept {
    choice: Choice,
    /// What `system` stands for, once its file was read.
    system: Option<Choice>,
    mac: Option<Layout>,
    /// The last file that was read, and its layout if it is one.
    file: Option<(String, Option<Layout>)>,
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

impl Kept {
    pub const fn new() -> Self {
        Kept { choice: Choice::System, system: None, mac: None, file: None, given: None, next: None, refused: None }
    }

    /// A file is read anew each time it is chosen.
    pub fn choose(&mut self, choice: Choice) {
        self.choice = choice;
        self.system = None;
        self.file = None;
        self.settle();
    }

    fn in_choice(&self) -> Option<&Choice> {
        if self.choice == Choice::System { self.system.as_ref() } else { Some(&self.choice) }
    }

    pub fn wanted(&self) -> Option<Wanted> {
        match self.in_choice() {
            None => Some(Wanted::System),
            Some(Choice::File(name)) if self.file.as_ref().is_none_or(|(read, _)| read != name) => Some(Wanted::File(name.clone())),
            Some(_) => None,
        }
    }

    /// `text` is what `wanted` was found to hold, None where there is no such file. Whoever
    /// read it did so without this at hand, so another choice may have been made meanwhile.
    pub fn read(&mut self, wanted: Wanted, text: Option<&[u8]>) {
        if self.wanted().as_ref() != Some(&wanted) { return; }
        let path = wanted.path();
        match wanted {
            Wanted::System => {
                let word = text.map(|t| core::str::from_utf8(t).unwrap_or("").trim_ascii());
                let choice = word.map(|w| Choice::parse(w).filter(|c| *c != Choice::System));
                if choice == Some(None) { self.refused = Some(format!("{path}: one word was to be there, mac or the name of a layout")); }
                self.system = Some(choice.flatten().unwrap_or(Choice::Mac));
            }
            Wanted::File(name) => {
                let layout = match text.map(Layout::parse) {
                    Some(Ok(layout)) => Some(layout),
                    Some(Err(why)) => { self.refuse(&path, why); None }
                    None => { self.refused = Some(format!("{path}: not found")); None }
                };
                self.file = Some((name, layout));
            }
        }
        self.settle();
    }

    /// The Mac's layout, each time it is another. It is kept while the line to the Mac is gone.
    pub fn mac(&mut self, text: &[u8]) {
        match Layout::parse(text) {
            Ok(layout) => self.mac = Some(layout),
            Err(why) => self.refuse("the Mac's keymap", why),
        }
        self.settle();
    }

    fn refuse(&mut self, what: &str, Refusal { line, why }: Refusal) {
        self.refused = Some(if line == 0 { format!("{what}: {why}") } else { format!("{what}: line {line}: {why}") });
    }

    /// Until a file is read, and where it is no layout, the one before stays.
    fn settle(&mut self) {
        let now = match self.in_choice() {
            Some(Choice::Mac) => self.mac.clone().unwrap_or_default(),
            Some(Choice::File(name)) => match &self.file {
                Some((read, Some(layout))) if read == name => layout.clone(),
                _ => return,
            },
            _ => return,
        };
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
    fn file(name: &str) -> Wanted { Wanted::File(name.into()) }

    #[test]
    fn a_choice_is_a_word_that_leads_nowhere_else() {
        for (word, choice) in [("system", Choice::System), ("mac", Choice::Mac), ("cz", Choice::File("cz".into())),
                               ("us-intl", Choice::File("us-intl".into())), ("0123456789abcdef", Choice::File("0123456789abcdef".into()))] {
            assert_eq!(Choice::parse(word), Some(choice.clone()));
            assert_eq!(choice.word(), word);
        }
        for word in ["", "..", "a/b", "/cz", "CZ", "cz ", "c z", "cz\n", "cz\0", "č", "0123456789abcdefg"] {
            assert_eq!(Choice::parse(word), None, "{word:?}");
        }
        assert_eq!((file("cz").path().as_str(), Wanted::System.path().as_str()), ("/lib/keymap/cz", "/lib/halcyon/keymap"));
    }

    #[test]
    fn without_a_choice_it_is_the_machines_then_the_macs_then_us() {
        // Nothing is in force before the machine's own word was looked for.
        let mut kept = Kept::new();
        kept.mac(text("M1").as_bytes());
        assert_eq!((kept.wanted(), kept.news()), (Some(Wanted::System), News::default()));
        kept.read(Wanted::System, None);
        assert_eq!((kept.wanted(), name(&mut kept)), (None, Some("M1".into())));

        let mut kept = Kept::new();
        kept.read(Wanted::System, None);
        assert_eq!(kept.news(), News::default(), "the owner has that one already");
        kept.mac(text("M1").as_bytes());
        let news = kept.news();
        assert_eq!((news.layout.map(|l| l.name().to_string()), news.chosen), (Some("M1".into()), false), "the Mac's as soon as it is there");

        let mut kept = Kept::new();
        kept.read(Wanted::System, Some(b" cz\n"));
        assert_eq!((kept.wanted(), name(&mut kept)), (Some(file("cz")), None));
        kept.read(file("cz"), Some(text("CZ").as_bytes()));
        assert_eq!((kept.wanted(), name(&mut kept)), (None, Some("CZ".into())));

        // A word that is none is said, and is as if there were no file; `system` is none here.
        for bad in [&b"../x"[..], b"system", b"", b"\xff", b"cz\nde"] {
            let mut kept = Kept::new();
            kept.read(Wanted::System, Some(bad));
            let news = kept.news();
            assert_eq!(news.layout, None, "{bad:?}");
            assert!(news.refused.is_some_and(|r| r.starts_with("/lib/halcyon/keymap: ")), "{bad:?}");
        }
    }

    #[test]
    fn what_is_told_is_what_changed() {
        let mut kept = Kept::new();
        kept.read(Wanted::System, None);
        kept.mac(text("M1").as_bytes());
        assert_eq!(name(&mut kept), Some("M1".into()), "only the last of two");
        assert_eq!(kept.news(), News::default(), "once");
        kept.mac(text("M1").as_bytes());
        assert_eq!(kept.news(), News::default(), "the same one again");
        kept.mac(text("M2").as_bytes());
        kept.mac(text("M1").as_bytes());
        assert_eq!(kept.news(), News::default(), "there and back between two looks");

        kept.choose(Choice::File("de".into()));
        assert_eq!((kept.wanted(), name(&mut kept)), (Some(file("de")), None), "the one before stays until it is read");
        kept.mac(text("M3").as_bytes());
        assert_eq!(name(&mut kept), None, "the Mac's is not in force");
        kept.read(file("de"), Some(text("DE").as_bytes()));
        let news = kept.news();
        assert_eq!((news.layout.map(|l| l.name().to_string()), news.chosen), (Some("DE".into()), true));
        kept.mac(text("M4").as_bytes());
        assert_eq!(kept.news(), News::default());
        kept.choose(Choice::Mac);
        assert_eq!((kept.wanted(), name(&mut kept)), (None, Some("M4".into())), "and it was kept all the same");
        kept.choose(Choice::System);
        assert_eq!((kept.wanted(), name(&mut kept)), (Some(Wanted::System), None));
        kept.choose(Choice::File("de".into()));
        kept.read(file("de"), Some(b"keymap 1\nname US\n"));
        assert_eq!(name(&mut kept), Some("US".into()), "back to the one that is built in");
        assert_eq!(kept.news(), News::default());
    }

    #[test]
    fn a_text_that_is_no_layout_changes_nothing_and_is_said() {
        let mut kept = Kept::new();
        kept.read(Wanted::System, None);
        kept.mac(text("M1").as_bytes());
        kept.news();
        kept.mac(b"keymap 2\n");
        assert_eq!(kept.news(), News { refused: Some("the Mac's keymap: line 1: it does not begin with: keymap 1".into()), ..News::default() });
        kept.choose(Choice::File("xx".into()));
        kept.read(file("xx"), None);
        assert_eq!(kept.news(), News { refused: Some("/lib/keymap/xx: not found".into()), ..News::default() });
        assert_eq!(kept.wanted(), None, "it is not asked for again and again");
        kept.choose(Choice::File("yy".into()));
        kept.read(file("yy"), Some(b"keymap 1\n"));
        assert_eq!(kept.news(), News { refused: Some("/lib/keymap/yy: no name".into()), ..News::default() });
        kept.choose(Choice::File("yy".into()));
        assert_eq!(kept.wanted(), Some(file("yy")), "but when it is chosen again");
    }

    #[test]
    fn an_answer_to_an_earlier_question_is_none() {
        let mut kept = Kept::new();
        kept.choose(Choice::File("de".into()));
        kept.choose(Choice::File("fr".into()));
        kept.read(file("de"), Some(text("DE").as_bytes()));
        kept.read(Wanted::System, Some(b"de"));
        assert_eq!((kept.wanted(), kept.news()), (Some(file("fr")), News::default()));
        kept.read(file("fr"), Some(text("FR").as_bytes()));
        assert_eq!(name(&mut kept), Some("FR".into()));
        kept.read(file("fr"), Some(text("F2").as_bytes()));
        assert_eq!(kept.news(), News::default(), "it was read already");
    }
}
