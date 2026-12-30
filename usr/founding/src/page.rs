//! A page on the console's screen: a question in a column in the middle, under a band of stripes
//! (docs/FIRST-START.md section 4). A serial line has none, nor has a screen with no room for one.

use alloc::{format, vec::Vec};
use corvus::secret::Secret;
use corvus_crypto::RECOVERY_WORD_COUNT as WORDS;

/// Columns and rows of a screen.
pub type Size = (usize, usize);

pub const WIDTH: usize = 64;
const LEAST: Size = (80, 24);
/// The height a question is placed by, so that the band stands still from one to the next.
pub const QUESTION: usize = 20;
const LOGIN: usize = 12;
pub const STEPS: usize = 4;
/// For the longest page, the one with the words. A page that did not fit would lose its end.
const ROOM: usize = 6 * 1024;
const WORD_ROOM: usize = 9;
const WIPE: &[u8] = b"\x1b[0m\x1b[H\x1b[2J\x1b[3J";
/// The stripes, a quarter for each step: wide at the shoulder, narrow at the tail.
const BAND: [&str; STEPS] = ["█████▊███▊███▊██", "█▋███▋██▋██▋██▋█", "█▌██▌█▌█▌█▌█▌█▌█", "▌█▌█▍█▍█▍▌▌▌▍▍▍▎"];

/// The console's theme says which colour each is.
#[derive(Clone, Copy, PartialEq, Debug)]
pub enum Ink {
    Plain,
    Bright,
    Quiet,
    Stripe,
    Night,
    Frame,
    Wrong,
}
impl Ink {
    fn sgr(self) -> &'static [u8] {
        match self {
            Ink::Plain => b"\x1b[0m",
            Ink::Bright => b"\x1b[97m",
            Ink::Quiet => b"\x1b[37m",
            Ink::Stripe => b"\x1b[33m",
            Ink::Night => b"\x1b[30m",
            Ink::Frame => b"\x1b[90m",
            Ink::Wrong => b"\x1b[91m",
        }
    }
}

/// The screen that shows the console, if a page has room on it. `read` gives the beginning of a file,
/// nothing where it cannot. A renderer says that it is there before it has a picture, and only with
/// the picture how large that is, so there is a `pause` and another look, for five seconds.
pub fn screen(
    mut read: impl FnMut(&str, &mut [u8]) -> usize,
    mut pause: impl FnMut(core::time::Duration),
) -> Option<Size> {
    let mut line = [0u8; 64];
    for _ in 0..250 {
        let n = read("/dev/winsize", &mut line).min(line.len());
        if let Some(size @ (1.., 1..)) = winsize(&line[..n]) {
            return (size.0 >= LEAST.0 && size.1 >= LEAST.1).then_some(size);
        }
        let n = read("/dev/beacon", &mut line).min(line.len());
        match line[..n].strip_prefix(b"beacon ") {
            Some(tier) if !tier.starts_with(b"none") => pause(core::time::Duration::from_millis(20)),
            _ => return None,
        }
    }
    None
}

/// `winsize <columns> <rows>`.
fn winsize(line: &[u8]) -> Option<Size> {
    let mut words = core::str::from_utf8(line).ok()?.split_ascii_whitespace();
    let mut number = || words.next()?.parse::<u16>().ok().map(usize::from);
    // The word itself is no number.
    if number().is_some() {
        return None;
    }
    Some((number()?, number()?))
}

pub struct Page {
    /// The column's first cell and the row that is written next, as the screen counts them: from 1.
    left: usize,
    row: usize,
    /// How much of the row is written.
    col: usize,
    /// The rows that are answered in.
    places: Vec<usize>,
    /// Wiped when it goes: the words of a phrase are in it.
    out: Secret,
}

impl Page {
    /// What `draw` puts on it, its top at a third of the room that is left. It is placed as if it had
    /// `rows` when it has fewer. `draw` runs twice: how high it is says where it begins.
    pub fn new(size: Size, rows: usize, draw: impl Fn(&mut Page)) -> Page {
        let mut page = Page::placed(size, rows, WIPE, &draw);
        page.put(b"\x1b[0m");
        page
    }

    fn placed(size: Size, rows: usize, first: &[u8], draw: &impl Fn(&mut Page)) -> Page {
        let at = |row, room| Page {
            left: size.0.saturating_sub(WIDTH) / 2 + 1,
            row,
            col: 0,
            places: Vec::new(),
            out: Secret::with_room(room),
        };
        let mut measured = at(1, 0);
        draw(&mut measured);
        let rows = rows.max(measured.row - 1);
        let mut page = at(size.1.saturating_sub(rows) / 3 + 1, ROOM);
        page.put(first);
        draw(&mut page);
        page
    }

    fn put(&mut self, bytes: &[u8]) {
        let kept = self.out.push(bytes);
        debug_assert!(kept || self.out.len() + self.out.room() == 0, "the page is longer than its room");
    }

    fn go(&mut self, col: usize) {
        self.put(format!("\x1b[{};{}H", self.row, self.left + col).as_bytes());
    }

    fn next_row(&mut self) {
        self.row += 1;
        self.col = 0;
    }

    pub fn gap(&mut self) {
        self.next_row();
    }

    /// The band, as far as the steps that are done or under way.
    pub fn band(&mut self, steps: usize) {
        self.go(0);
        for (i, part) in BAND.iter().enumerate() {
            self.put(if i < steps { Ink::Stripe } else { Ink::Night }.sgr());
            self.put(part.as_bytes());
        }
        self.next_row();
        self.gap();
    }

    /// The band, the title, and which of the steps it is, if it is one of them.
    pub fn head(&mut self, title: &str, step: Option<usize>) {
        self.band(step.unwrap_or(STEPS));
        self.go(0);
        self.put(Ink::Bright.sgr());
        self.put(title.as_bytes());
        if let Some(step) = step {
            self.go(WIDTH - 6);
            self.put(Ink::Quiet.sgr());
            self.put(format!("{step} of {STEPS}").as_bytes());
        }
        self.next_row();
        self.gap();
    }

    /// Words, one after the other, as many to a row as there is room for. They go on in the row of what
    /// was said last; a line break in `text` ends it.
    pub fn say(&mut self, ink: Ink, text: &str) {
        self.put(ink.sgr());
        for (i, line) in text.split('\n').enumerate() {
            if i > 0 {
                self.next_row();
            }
            self.flow(line);
        }
    }

    /// The same of a text that is broken for a line of 80: it is broken anew.
    pub fn retell(&mut self, ink: Ink, text: &str) {
        self.put(ink.sgr());
        self.flow(text);
        self.next_row();
    }

    fn flow(&mut self, text: &str) {
        for word in text.split_ascii_whitespace() {
            let long = word.chars().count();
            if self.col > 0 && self.col + 1 + long > WIDTH {
                self.next_row();
            }
            if self.col == 0 {
                self.go(0);
            } else {
                self.put(b" ");
                self.col += 1;
            }
            self.put(word.as_bytes());
            self.col += long;
        }
    }

    /// A row that is answered in.
    pub fn place(&mut self) {
        self.places.push(self.row);
        self.next_row();
    }

    /// Under it, what is wrong with the answer before.
    pub fn wrong(&mut self, why: &str) {
        if !why.is_empty() {
            self.gap();
            self.retell(Ink::Wrong, why);
        }
    }

    /// The words of a phrase in a frame, with their numbers, which run down the columns.
    pub fn words(&mut self, words: &[&[u8]; WORDS]) {
        const COLUMNS: usize = 4;
        const ROWS: usize = WORDS / COLUMNS;
        let edge = |page: &mut Page, left: &str, fill: &str, right: &str| {
            page.go(0);
            page.put(Ink::Frame.sgr());
            page.put(left.as_bytes());
            page.put(fill.repeat(WIDTH - 2).as_bytes());
            page.put(right.as_bytes());
            page.next_row();
        };
        edge(self, "╭", "─", "╮");
        edge(self, "│", " ", "│");
        for row in 0..ROWS {
            self.go(0);
            self.put(Ink::Frame.sgr());
            self.put("│".as_bytes());
            for i in (row..WORDS).step_by(ROWS) {
                self.put(Ink::Stripe.sgr());
                self.put(format!("  {:>2}  ", i + 1).as_bytes());
                self.put(Ink::Bright.sgr());
                self.put(words[i]);
                self.put(&[b' '; WORD_ROOM][words[i].len().min(WORD_ROOM)..]);
            }
            self.put(Ink::Frame.sgr());
            self.put("  │".as_bytes());
            self.next_row();
        }
        edge(self, "│", " ", "│");
        edge(self, "╰", "─", "╯");
    }

    pub fn text(&self) -> &[u8] {
        &self.out
    }

    /// `words` in the place `i`, with nothing behind them: the answer follows.
    pub fn prompt(&self, i: usize, ink: Ink, words: &str) -> Vec<u8> {
        let ink = core::str::from_utf8(ink.sgr()).unwrap_or("");
        format!("\x1b[{};{}H\x1b[K{ink}{words}\x1b[0m", self.places[i], self.left).into_bytes()
    }
}

/// `words` in the row over a prompt, which every page leaves free, and the prompt again.
pub fn over(prompt: &[u8], ink: Ink, words: &str) -> Vec<u8> {
    let place = prompt.iter().position(|&b| b == b'H').map_or(0, |at| at + 1);
    [&prompt[..place], b"\x1b[A\x1b[K", ink.sgr(), words.as_bytes(), prompt].concat()
}

/// A page of the recovery at the login: what it says, and as many places as are asked for on it.
pub fn recovery(size: Size, text: &str, hint: &str, places: usize, wrong: &str) -> Page {
    Page::new(size, QUESTION, |page| {
        page.head("A new passphrase, by your recovery phrase", None);
        page.retell(Ink::Plain, text);
        if !hint.is_empty() {
            page.retell(Ink::Quiet, hint);
        }
        for _ in 0..places {
            page.gap();
            page.place();
        }
        page.wrong(wrong);
    })
}

/// The login's page: the whole band, and under it a place for the name and one for the password. What
/// a program before it has left under them stays (`under_the_login`).
pub fn login(size: Size) -> Page {
    let mut page = Page::placed(size, LOGIN, b"\x1b[0m", &|page| {
        // Up to the row over what stays; the band is drawn on what that leaves.
        page.put(format!("\x1b[{};{}H\x1b[1J", page.row + 5, size.0).as_bytes());
        page.band(STEPS);
        page.place();
        page.gap();
        page.place();
    });
    page.put(b"\x1b[0m");
    page
}

/// What the person is to read when the login is offered next, or is refused: it stands under the
/// login's places. Nothing of what was there stays; an empty `text` only takes that away.
pub fn under_the_login(size: Size, ink: Ink, text: &str) -> Page {
    let mut page = Page::placed(size, LOGIN, b"\x1b[0m", &|page| {
        page.row += 6;
        page.go(0);
        page.put(b"\x1b[1G\x1b[J");
        for part in text.split("\n\n") {
            page.retell(ink, part);
        }
    });
    page.put(b"\x1b[0m");
    page
}

/// Nothing is left of any page, nor of what a terminal keeps of the rows that were above it.
pub const CLEAR: &[u8] = WIPE;
/// The page goes from the screen. What a terminal keeps of the lines before it stays.
pub const AWAY: &[u8] = b"\x1b[0m\x1b[H\x1b[2J";
