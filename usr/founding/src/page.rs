//! A page on the console's screen: a question in a column in the middle, under a band of stripes
//! (docs/FIRST-START.md section 4). A serial line has none, nor has a screen with no room for one.

use alloc::{format, vec::Vec};
use core::sync::atomic::{AtomicU32, Ordering};
use corvus::secret::Secret;
use corvus_crypto::RECOVERY_WORD_COUNT as WORDS;

use crate::Terminal;

/// Columns and rows of a screen.
pub type Size = (usize, usize);

pub const WIDTH: usize = 64;
const LEAST: Size = (80, 24);
/// The height a question is placed by, so that the band stands still from one to the next.
pub const QUESTION: usize = 20;
const LOGIN: usize = 12;
/// Under login's places, counted from the band: why it came to nothing, in so many rows, and behind an
/// empty one what is to be kept: until a session, the next recovery or another size of the window.
const WHY: usize = 6;
const WHY_ROWS: usize = 3;
const KEPT: usize = WHY + WHY_ROWS + 1;
pub const STEPS: usize = 4;
/// For the longest page, the one with the words. A page that did not fit would lose its end.
const ROOM: usize = 6 * 1024;
const WORD_ROOM: usize = 9;
/// What a program that was ended may have left the terminal in: the second screen, another meaning of
/// a row's number, a frame that nobody ends, a region. The places of a page are true without them only.
macro_rules! modes {
    () => {
        "\x1b[?1049l\x1b[?1;6;2026l\x1b[?7;25h\x1b[r\x1b[0m"
    };
}
const MODES: &[u8] = modes!().as_bytes();
/// Nothing is left of any page, nor of what a terminal keeps of the rows that were above it.
const WIPE: &[u8] = concat!(modes!(), "\x1b[H\x1b[2J\x1b[3J").as_bytes();
/// The page goes from the screen. What a terminal keeps of the lines before it stays.
const AWAY: &[u8] = concat!(modes!(), "\x1b[H\x1b[2J").as_bytes();
/// The stripes, a quarter for each step: wide at the shoulder, narrow at the tail.
const BAND: [&str; STEPS] = ["█████▊███▊███▊██", "█▋███▋██▋██▋██▋█", "█▌██▌█▌█▌█▌█▌█▌█", "▌█▌█▍█▍█▍▌▌▌▍▍▍▎"];

/// The console's theme says which colour each is.
#[derive(Clone, Copy, PartialEq, Debug)]
pub enum Ink {
    Plain,
    Bright,
    Quiet,
    Stripe,
    /// Nearer to the ground than a stripe on each of the themes, the light one too.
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
            Ink::Frame => b"\x1b[90m",
            Ink::Wrong => b"\x1b[91m",
        }
    }
}

/// The screen that shows the console, if a page has room on it. `read` gives the beginning of a file,
/// nothing where it cannot. The size stays when its renderer has gone, so that is asked for first. A
/// renderer says that it is there before it has a picture, and only with the picture how large that
/// is, so there is a `pause` and another look, for five seconds: once, as `waited` says.
pub fn screen(
    waited: &mut bool,
    mut read: impl FnMut(&str, &mut [u8]) -> usize,
    mut pause: impl FnMut(core::time::Duration),
) -> Option<Size> {
    let mut line = [0u8; 64];
    let mut left = if *waited { 0 } else { 250 };
    loop {
        let n = read("/dev/beacon", &mut line).min(line.len());
        if line[..n].strip_prefix(b"beacon ").is_none_or(|tier| tier.starts_with(b"none")) {
            return None;
        }
        let n = read("/dev/winsize", &mut line).min(line.len());
        if let Some(size @ (1.., 1..)) = winsize(&line[..n]) {
            return (size.0 >= LEAST.0 && size.1 >= LEAST.1).then_some(size);
        }
        if left == 0 {
            *waited = true;
            return None;
        }
        left -= 1;
        pause(core::time::Duration::from_millis(20));
    }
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

/// The first row of what has `rows` of them.
fn top(size: Size, rows: usize) -> usize {
    size.1.saturating_sub(rows) / 3 + 1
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
        let mut page = at(top(size, rows), ROOM);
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
            self.put(if i < steps { Ink::Stripe } else { Ink::Frame }.sgr());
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

    /// `words` in the place `i`, with nothing behind them: the answer follows. In the last place of a
    /// page an answer before it goes too that was longer than the row.
    pub fn prompt(&self, i: usize, ink: Ink, words: &str) -> Vec<u8> {
        let ink = core::str::from_utf8(ink.sgr()).unwrap_or("");
        let erase = if self.places[i] + 1 == self.row { 'J' } else { 'K' };
        format!("\x1b[{};{}H\x1b[{erase}{ink}{words}\x1b[0m", self.places[i], self.left).into_bytes()
    }
}

/// How far under a prompt that waits something is said: past the place that may be two rows under it.
const UNDER: usize = 4;

/// What has to be said while a `prompt` of a page waits for its answer: under it, or, when the screen ends before that, as `short` in the row over it, which every
/// page leaves free. The answer goes on where it was.
pub fn meanwhile(prompt: &[u8], size: Size, ink: Ink, text: &str, short: &str) -> Secret {
    let place = prompt.split(|&b| b == b'H').next().and_then(|at| at.strip_prefix(b"\x1b["));
    let mut place = place.unwrap_or(b"").split(|&b| b == b';');
    let mut number = || core::str::from_utf8(place.next()?).ok()?.parse::<usize>().ok();
    let (row, left) = (number().unwrap_or(1), number().unwrap_or(1));
    let at = |row, room| Page { left, row, col: 0, places: Vec::new(), out: Secret::with_room(room) };
    let mut under = at(row + UNDER, 0);
    under.retell(ink, text);
    let (row, text) = if under.row <= size.1 + 1 { (row + UNDER, text) } else { (row.saturating_sub(1), short) };
    let mut page = at(row, ROOM);
    page.put(b"\x1b7");
    page.go(0);
    page.put(b"\x1b[K");
    page.retell(ink, text);
    page.put(b"\x1b[0m\x1b8");
    page.out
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
pub(crate) fn login(size: Size) -> Page {
    let mut page = Page::placed(size, LOGIN, MODES, &|page| {
        // Up to the row over what stays; the band is drawn on what that leaves.
        page.put(format!("\x1b[{};{}H\x1b[1J", page.row + 5, size.0).as_bytes());
        page.band(STEPS);
        page.place();
        page.gap();
        page.place();
        page.gap();
    });
    page.put(b"\x1b[0m");
    page
}

/// What the person is to read when the login is offered next, such as why the one before came to
/// nothing: a row or two for each of `lines`, under the login's places. It takes the place of what was
/// said there before, and what is to be kept stays under it. Without `lines` it only takes that away.
pub fn under_the_login(size: Size, ink: Ink, lines: &[&str]) -> Page {
    let mut page = below(size, WHY);
    for _ in 0..WHY_ROWS {
        page.go(0);
        page.put(b"\x1b[2K");
        page.next_row();
    }
    page.row -= WHY_ROWS;
    for line in lines {
        page.retell(ink, line);
    }
    page.put(b"\x1b[0m");
    page
}

/// Under what login says of itself: no refusal of a login takes it away. It stands until a session, or
/// until the next recovery, which begins with a page of its own and has no more than its own end to say.
fn kept(size: Size, ink: Ink, text: &str) -> Page {
    let mut page = below(size, KEPT);
    page.put(b"\x1b[1G\x1b[J");
    page.retell(ink, text);
    page.put(b"\x1b[0m");
    page
}

/// The row of the screen that is `rows` under the band of the login's page.
fn below(size: Size, rows: usize) -> Page {
    let mut page = Page::placed(size, LOGIN, b"\x1b[0m", &|_| {});
    page.row += rows;
    page.go(0);
    page
}

/// Login on the screen that shows the console, from its page to its end: the size of the screen that
/// the page was made for, columns in the upper half; 0 while login is on a line.
pub struct Glass(AtomicU32);

impl Glass {
    pub const fn new() -> Glass {
        Glass(AtomicU32::new(0))
    }

    fn made_for(&self) -> Option<Size> {
        let size = self.0.load(Ordering::Relaxed);
        (size != 0).then_some(((size >> 16) as usize, (size & 0xffff) as usize))
    }

    /// The screen as it is now. A page that was made for another one does not stay: it would stand
    /// beside the next.
    fn look(&self, t: &mut impl Terminal) -> Option<Size> {
        let now = t.screen();
        if now != self.made_for() {
            t.say(AWAY);
        }
        self.0.store(now.map_or(0, |size| (size.0 as u32) << 16 | size.1 as u32), Ordering::Relaxed);
        now
    }

    /// The login's page, where there is a screen for it, with what a login before this one has left
    /// under it.
    pub fn login(&self, t: &mut impl Terminal) -> Option<Page> {
        let size = t.screen()?;
        self.0.store((size.0 as u32) << 16 | size.1 as u32, Ordering::Relaxed);
        let page = login(size);
        t.say(page.text());
        Some(page)
    }

    /// Whether the page still has its places, so that a name can be asked for there again and what
    /// stands under them stays to be read.
    pub fn stands(&self, t: &mut impl Terminal) -> bool {
        match (self.made_for(), t.screen()) {
            (Some(page), Some(now)) => now.0 >= page.0 && now.1 >= page.1,
            _ => false,
        }
    }

    /// What the person is to read of this login, a sentence or two on a line each. On a page it stands
    /// under the login's places, where the next login leaves it until it has something of its own.
    pub fn tell(&self, t: &mut impl Terminal, ink: Ink, lines: &[&str]) {
        match self.look(t) {
            Some(size) => t.say(under_the_login(size, ink, lines).text()),
            None => {
                for line in lines {
                    t.say(line.as_bytes());
                    t.say(b"\n");
                }
            }
        }
    }

    /// The name and the password are typed: why the login before was refused is no news any more. A
    /// name that ran on into the rows below takes the page along, for nothing else would clear them.
    pub fn answered(&self, t: &mut impl Terminal, name: &[u8]) {
        match name.len() > WIDTH {
            true => self.clear(t),
            false => self.tell(t, Ink::Plain, &[]),
        }
    }

    /// The same of what the person needs for the logins behind this one: no refusal takes it away.
    pub fn keep(&self, t: &mut impl Terminal, ink: Ink, text: &str) {
        match self.look(t) {
            Some(size) => t.say(kept(size, ink, text).text()),
            None => {
                t.say(text.as_bytes());
                t.say(b"\n");
            }
        }
    }

    /// Nothing of a page beside what a session shows, and nothing of the session beside the next page.
    pub fn clear(&self, t: &mut impl Terminal) {
        if self.look(t).is_some() {
            t.say(AWAY);
        }
    }

    /// A phrase was on a page: nothing of it is left, and the login's page follows.
    pub fn wipe(&self, t: &mut impl Terminal) {
        if self.look(t).is_some() {
            t.say(WIPE);
        }
    }
}
