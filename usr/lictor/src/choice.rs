//! Which keyboard layout is in force (docs/TAPESTRY.md 18.4). Both owners of the keys, the
//! compositor and the trusted screen, keep one of these each and read the texts themselves:
//! what passes between them is a choice, which is a word, and never a layout.
//!
//! The words: `mac` for the layout that is in force on the Mac, the name of one of the system's
//! layouts, or `system` for what this machine has for whoever has chosen nothing. That is
//! the last `thylacine.keymap=` with one of the other words on the kernel's command line, else the
//! layout that is built in. With ` both` behind it both Option keys type the layout's third
//! letters, else the right one.
//!
//! There is a Mac's layout only where the command line has `thylacine.keymap=mac`, which whoever
//! starts the machine with a line to a Mac puts there. Without it `/srv/mac` is a name that any
//! service of the system might take, and a layout from there would stand before the trusted screen.
//!
//! The system's layouts are files of the boot image. Both owners were started from it and have
//! it for their root: a disk's files are not in their names, and they have no right to its
//! server. So a layout is there before any disk is, and for the first passphrase.

use alloc::{format, string::String, vec::Vec};
use core::time::Duration;
use crate::layout::{Layout, Refusal};

pub const NAME_MAX: usize = 16;
const BOOT_KEY: &[u8] = b"thylacine.keymap=";
pub const DIR: &str = "/lib/keymap/";

#[derive(Clone, PartialEq, Eq, Debug, Default)]
pub enum Whose {
    #[default]
    System,
    Mac,
    File(String),
}

impl Whose {
    pub fn parse(word: &str) -> Option<Whose> {
        let named = |w: &str| (1..=NAME_MAX).contains(&w.len())
            && w.bytes().all(|b| b.is_ascii_lowercase() || b.is_ascii_digit() || b == b'-');
        match word {
            "system" => Some(Whose::System),
            "mac" => Some(Whose::Mac),
            w if named(w) => Some(Whose::File(w.into())),
            _ => None,
        }
    }
    pub fn word(&self) -> &str {
        match self {
            Whose::System => "system",
            Whose::Mac => "mac",
            Whose::File(name) => name,
        }
    }
}

#[derive(Clone, PartialEq, Eq, Debug, Default)]
pub struct Choice {
    pub whose: Whose,
    /// Both Option keys type the third letters, not the right one alone.
    pub both: bool,
}

impl Choice {
    pub fn parse(text: &str) -> Option<Choice> {
        let (word, both) = text.strip_suffix(" both").map_or((text, false), |word| (word, true));
        Some(Choice { whose: Whose::parse(word)?, both })
    }
    pub fn text(&self) -> String {
        format!("{}{}", self.whose.word(), if self.both { " both" } else { "" })
    }
}

/// The layout by which the keys go, whose it is, which is never `system`, and how.
#[derive(Clone, PartialEq, Eq, Debug)]
pub struct InForce {
    pub whose: Whose,
    pub both: bool,
    pub layout: Layout,
}

impl Default for InForce {
    /// The one that is built in, by which an owner begins.
    fn default() -> Self {
        InForce { whose: Whose::File("us".into()), both: false, layout: Layout::default() }
    }
}

impl InForce {
    /// As the compositor's `ctl` says it: whose, which Option keys, the short name, the title.
    pub fn line(&self) -> String {
        let keys = if self.both { "both" } else { "right" };
        format!("{} {} {} {}", self.whose.word(), keys, self.layout.name(), self.layout.title())
    }
}

/// How long after its `n`th look the line to the Mac is looked for again. It is up some seconds after its
/// owners are, and a login that waits meanwhile is typed at by the layout that is built in: so soon,
/// for two minutes, and then for as long as the machine runs.
pub const fn look_again(n: u32) -> Duration {
    if n < 480 { Duration::from_millis(250) } else { Duration::from_secs(4) }
}

/// One that may be chosen, as the compositor's `keymaps` lists it: the word, the short name, the title.
pub fn listed(word: &str, layout: &Layout) -> String {
    format!("{} {} {}\n", word, layout.name(), layout.title())
}

/// The choice and the texts that were read for it.
pub struct Kept {
    choice: Choice,
    /// The command line has a Mac.
    of_mac: bool,
    /// What `system` stands for, which is never itself; None for the layout that is built in.
    system: Option<Whose>,
    /// The system's layout that is chosen, if one is, and its name.
    file: Option<(String, Layout)>,
    /// The Mac's last one. It is kept while the line to the Mac is gone.
    mac: Option<Layout>,
    /// The last one that was told; None for the one by which the owner begins.
    given: Option<InForce>,
    next: Option<InForce>,
    refused: Option<String>,
}

/// What the owner has not heard yet.
#[derive(Default, PartialEq, Eq, Debug)]
pub struct News {
    pub in_force: Option<InForce>,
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
pub fn of_file(name: &str, read: impl FnOnce(&str) -> Option<Vec<u8>>) -> Result<Layout, String> {
    let path = format!("{DIR}{name}");
    let text = read(&path).ok_or_else(|| format!("{path}: not found"))?;
    Layout::parse(&text).map_err(|why| refusal(&path, why))
}

impl Kept {
    pub const fn new() -> Self {
        Kept {
            choice: Choice { whose: Whose::System, both: false }, of_mac: false, system: None,
            file: None, mac: None, given: None, next: None, refused: None,
        }
    }

    /// Before the first key: what the kernel's command line has for this machine, by its last
    /// word for it. One that is no choice, or of a layout that is not there, is said and is none.
    pub fn begin(&mut self, bootargs: &[u8], read: impl FnOnce(&str) -> Option<Vec<u8>>) {
        let words = bootargs.split(|b| b.is_ascii_whitespace() || *b == 0);
        let mut last = None;
        for word in words.filter_map(|w| w.strip_prefix(BOOT_KEY)) {
            if word == Whose::Mac.word().as_bytes() { (self.of_mac, self.system) = (true, Some(Whose::Mac)); }
            last = Some(word);
        }
        let Some(word) = last else { return };
        let whose = core::str::from_utf8(word).ok().and_then(Whose::parse).filter(|w| *w != Whose::System);
        let file = match &whose {
            None => Err("it is mac or the name of a layout".into()),
            Some(Whose::File(name)) => of_file(name, read).map(|layout| Some((name.clone(), layout))),
            Some(_) => Ok(None),
        };
        match file {
            Ok(file) => (self.system, self.file) = (whose, file),
            Err(why) => self.refused = Some(format!("thylacine.keymap: {why}")),
        }
        self.settle();
    }

    /// What is refused changes nothing. A file is read each time it is chosen.
    pub fn choose(&mut self, choice: &Choice, read: impl FnOnce(&str) -> Option<Vec<u8>>) -> Result<(), String> {
        if choice.whose == Whose::Mac && !self.of_mac { return Err("this machine has no line to a Mac".into()); }
        let meant = if choice.whose == Whose::System { self.system.as_ref() } else { Some(&choice.whose) };
        self.file = match meant {
            Some(Whose::File(name)) => Some((name.clone(), of_file(name, read)?)),
            _ => None,
        };
        self.choice = choice.clone();
        self.settle();
        Ok(())
    }

    /// Whether there is a Mac to be asked for its layout.
    pub fn of_mac(&self) -> bool { self.of_mac }

    /// The Mac's layout, each time it is another.
    pub fn mac(&mut self, text: &[u8]) {
        match Layout::parse(text) {
            Ok(layout) => self.mac = Some(layout),
            Err(why) => self.refused = Some(refusal("the Mac's keymap", why)),
        }
        self.settle();
    }

    fn settle(&mut self) {
        let begun = InForce::default();
        let (whose, layout) = match (&self.file, &self.mac) {
            (Some((name, layout)), _) => (Whose::File(name.clone()), layout.clone()),
            (None, Some(layout)) => (Whose::Mac, layout.clone()),
            (None, None) => (begun.whose.clone(), begun.layout.clone()),
        };
        let now = InForce { whose, both: self.choice.both, layout };
        let same = now == *self.given.as_ref().unwrap_or(&begun);
        self.next = (!same).then_some(now);
    }

    /// The line of the Mac's in the list, where there is one.
    pub fn macs(&self) -> Option<String> { self.mac.as_ref().map(|layout| listed(Whose::Mac.word(), layout)) }

    pub fn news(&mut self) -> News {
        let in_force = self.next.take();
        if in_force.is_some() { self.given.clone_from(&in_force); }
        News { chosen: in_force.is_some() && self.choice != Choice::default(), in_force, refused: self.refused.take() }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::string::ToString;

    fn text(name: &str) -> String { format!("keymap 1\nname {name}\nkey 21 z Z\n") }
    fn name(kept: &mut Kept) -> Option<String> { kept.news().in_force.map(|l| l.layout.name().to_string()) }
    fn by(whose: Whose) -> Choice { Choice { whose, both: false } }
    fn file(name: &str) -> Choice { by(Whose::File(name.into())) }
    /// Whose the layout is that is told, its name, and whether somebody chose it.
    fn told(kept: &mut Kept) -> Option<(String, String, bool)> {
        let news = kept.news();
        news.in_force.map(|l| (l.whose.word().into(), l.layout.name().into(), news.chosen))
    }
    fn told_is(whose: &str, name: &str, chosen: bool) -> Option<(String, String, bool)> {
        Some((whose.into(), name.into(), chosen))
    }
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
    /// Of a machine that a Mac runs.
    fn of_a_mac() -> Kept {
        let mut kept = Kept::new();
        kept.begin(b"thylacine.keymap=mac", unasked);
        assert_eq!(kept.news(), News::default(), "nothing is there yet");
        kept
    }

    #[test]
    fn a_choice_is_a_word_that_leads_nowhere_else() {
        for (word, choice) in [("system", by(Whose::System)), ("mac", by(Whose::Mac)), ("cz", file("cz")), ("both", file("both")),
                               ("us-intl", file("us-intl")), ("0123456789abcdef", file("0123456789abcdef"))] {
            assert_eq!(Choice::parse(word), Some(choice.clone()));
            assert_eq!(choice.text(), word);
            let (word, choice) = (format!("{word} both"), Choice { both: true, ..choice });
            assert_eq!(Choice::parse(&word), Some(choice.clone()));
            assert_eq!(choice.text(), word);
        }
        for word in ["", "..", "a/b", "/cz", "CZ", "cz ", "c z", "cz\n", "cz\0", "č", "0123456789abcdefg",
                     " both", "cz  both", "cz both ", "cz both both", "cz\tboth", "../cz both"] {
            assert_eq!(Choice::parse(word), None, "{word:?}");
        }
    }

    #[test]
    fn without_a_choice_it_is_the_machines_then_the_macs_then_us() {
        let mut kept = Kept::new();
        kept.begin(b"console=ttyAMA0 thylacine.scale=200\0", unasked);
        assert_eq!(kept.news(), News::default(), "the owner has the one that is built in already");
        assert!(!kept.of_mac());
        kept.choose(&file("de"), image).unwrap();
        assert_eq!(name(&mut kept), Some("DE".into()));
        kept.choose(&Choice::default(), unasked).unwrap();
        assert_eq!(told(&mut kept), told_is("us", "US", false), "and has it again");

        let mut kept = of_a_mac();
        assert!(kept.of_mac());
        kept.mac(text("M1").as_bytes());
        assert_eq!(told(&mut kept), told_is("mac", "M1", false), "the Mac's as soon as it is there");

        // The last word counts, and only a whole one.
        for line in [&b"thylacine.keymap=cz"[..], b"a thylacine.keymap=de thylacine.keymap=cz\0", b"thylacine.keymap=cz\nxthylacine.keymap=mac"] {
            let mut kept = Kept::new();
            kept.begin(line, image);
            assert_eq!(told(&mut kept), told_is("cz", "CZ", false), "{line:?}");
            assert_eq!(kept.choose(&by(Whose::Mac), unasked), Err("this machine has no line to a Mac".into()));
            assert!(!kept.of_mac());
            assert_eq!(kept.news(), News::default(), "and nothing has changed");
        }
        for line in [&b"thylacine.keymap=mac thylacine.keymap=cz"[..], b"thylacine.keymap=cz thylacine.keymap=mac x thylacine.keymap=cz\0"] {
            let mut kept = Kept::new();
            kept.begin(line, image);
            assert_eq!(told(&mut kept), told_is("cz", "CZ", false), "{line:?}");
            kept.mac(text("M1").as_bytes());
            assert_eq!(kept.news(), News::default(), "the machine has its own");
            kept.choose(&by(Whose::Mac), unasked).unwrap();
            assert_eq!(name(&mut kept), Some("M1".into()));
            kept.choose(&Choice::default(), image).unwrap();
            assert_eq!(name(&mut kept), Some("CZ".into()), "and has it again");
        }
        for (bad, why) in [("", "it is mac or the name of a layout"), ("system", "it is mac or the name of a layout"), ("../x", "it is mac or the name of a layout"),
                           ("\u{e9}", "it is mac or the name of a layout"), ("xx", "/lib/keymap/xx: not found"), ("bad", "/lib/keymap/bad: no name")] {
            let mut kept = Kept::new();
            kept.begin(format!("thylacine.keymap={bad} x").as_bytes(), image);
            assert_eq!(kept.news(), News { refused: Some(format!("thylacine.keymap: {why}")), ..News::default() }, "{bad:?}");
            kept.choose(&file("de"), image).unwrap();
            kept.choose(&Choice::default(), unasked).unwrap();
            assert_eq!(kept.news(), News::default(), "as if there were no word: {bad:?}");
            let mut kept = Kept::new();
            kept.begin(format!("thylacine.keymap=mac thylacine.keymap={bad} x").as_bytes(), image);
            assert_eq!(kept.news().refused, Some(format!("thylacine.keymap: {why}")));
            assert!(kept.of_mac(), "it is asked: {bad:?}");
            kept.mac(text("M1").as_bytes());
            assert_eq!(told(&mut kept), told_is("mac", "M1", false), "the Mac is there all the same: {bad:?}");
        }
    }

    #[test]
    fn what_is_told_is_what_changed() {
        let mut kept = of_a_mac();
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
        assert_eq!(told(&mut kept), told_is("de", "DE", true), "the Mac's is not in force");
        kept.mac(text("M4").as_bytes());
        assert_eq!(kept.news(), News::default());
        kept.choose(&by(Whose::Mac), unasked).unwrap();
        assert_eq!(told(&mut kept), told_is("mac", "M4", true), "and it was kept all the same");
        kept.choose(&file("us"), image).unwrap();
        assert_eq!(name(&mut kept), Some("US".into()), "back to the one that is built in");
        kept.choose(&file("us"), image).unwrap();
        assert_eq!(kept.news(), News::default());
    }

    #[test]
    fn what_is_refused_changes_nothing_and_is_said() {
        let mut kept = of_a_mac();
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

    #[test]
    fn which_option_keys_type_letters_is_told_with_the_layout() {
        let both = |choice: &str, kept: &mut Kept| {
            kept.choose(&Choice::parse(choice).unwrap(), image).unwrap();
            let news = kept.news();
            news.in_force.map(|l| (l.line(), news.chosen))
        };
        let mut kept = of_a_mac();
        assert_eq!(both("system both", &mut kept), Some(("us both US US".into(), true)), "also of the one that is built in");
        assert_eq!(both("system", &mut kept), Some(("us right US US".into(), false)));
        assert_eq!(both("us", &mut kept), None, "its file is the same one");
        assert_eq!(both("cz both", &mut kept), Some(("cz both CZ CZ".into(), true)));
        assert_eq!(both("cz both", &mut kept), None);
        kept.mac(b"keymap 1\nname M1\ntitle A b\n");
        assert_eq!(kept.news(), News::default());
        assert_eq!(both("mac both", &mut kept), Some(("mac both M1 A b".into(), true)));
        assert_eq!(kept.choose(&Choice::parse("xx").unwrap(), image), Err("/lib/keymap/xx: not found".into()));
        kept.mac(text("M2").as_bytes());
        assert_eq!(kept.news().in_force.map(|l| l.line()), Some("mac both M2 M2".into()), "a refused choice leaves it too");
    }

    #[test]
    fn the_list_has_the_macs_when_there_is_one() {
        let mut kept = of_a_mac();
        assert_eq!(kept.macs(), None);
        kept.mac(b"keymap 1\nname CS\ntitle Czech \xe2\x80\x93 QWERTY\n");
        assert_eq!(kept.macs(), Some("mac CS Czech – QWERTY\n".into()));
        kept.choose(&file("de"), image).unwrap();
        assert_eq!(kept.macs(), Some("mac CS Czech – QWERTY\n".into()), "whatever is in force");
        assert_eq!(listed("cz", &of_file("cz", image).unwrap()), "cz CZ CZ\n");
    }

    #[test]
    fn the_line_to_the_mac_is_looked_for_soon_and_for_ever() {
        let up_to = |n: u32| (0..n).map(look_again).sum::<Duration>();
        assert_eq!(up_to(480), Duration::from_secs(120));
        assert!((0..480).all(|n| look_again(n) <= Duration::from_millis(250)), "a login waits for it");
        assert!([480, 481, u32::MAX].iter().all(|&n| look_again(n) == Duration::from_secs(4)), "at rest it costs a look in four seconds");
    }
}
