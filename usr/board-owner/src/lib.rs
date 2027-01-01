// What the board's owner does with the firmware's answers (docs/BOARD-STORAGE-DESIGN.md section 11). No system call here: those
// are in machine.rs.
//
// Its word for the slot is good as long as it lives: the voltage and the clock that it was told once are asked for again, and
// the first answer that does not fit ends it. The Warden ends the card's server then. So the word is taken back first and
// explained afterwards, for a console can make who writes to it wait. Who only asks has given no word: it says what there is to
// say, and its end is all that anybody hears of it.

#![no_std]

#[cfg(test)]
extern crate std;
#[cfg(feature = "driver")]
pub mod machine;
#[cfg(test)]
mod tests;

use core::fmt;
use emc1::{Observation, SlotState, CONTROLLER, POOL_QUERY, PROFILE, QUERY, SIZE};
use vcmail::{Channel, Mail};

const SECOND: u64 = 1_000_000_000;
/// How often it asks when it only looks, and how long at most: the Warden ends it after 75 s, and a firmware that takes seconds each
/// time would never come to the line that says so.
const LOOKS: u32 = 60;
const MINUTE: u64 = 60 * SECOND;
/// Who vouches gives away how long an answer took that was longer than this and than any before it, for somebody else to say: a firmware that is silent for
/// too long ends the word, so it should be known how near it comes to that.
const SLOW: u64 = SECOND / 10;
/// How far apart the two answers are, at the least, that the word for the slot rests on. It is what a card has to be left alone for when its
/// signals move.
const SETTLE: u64 = SECOND / 200;
/// Where the measured rate stands: the one word that differs from second to second on a good board.
const RATE: usize = 11;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Task {
    /// It says what the firmware answers, for a minute, and has no way to vouch for anything.
    AskOnly,
    /// It vouches for the slot over descriptor 3, and lives as long as that holds.
    Record,
}

/// Only the dedicated physical write comparison calls this parser.
/// It cannot be asked for the weaker read record or an observation run.
pub fn write_task(words: &[Option<&str>]) -> Option<Task> {
    matches!(words, [Some("pool-record=3")]).then_some(Task::Record)
}

/// The one word behind the ordinary grant.
pub fn task(words: &[Option<&str>]) -> Option<Task> {
    match words {
        [Some("ask-only")] => Some(Task::AskOnly),
        [Some("record=3")] => Some(Task::Record),
        _ => None,
    }
}

/// Where the firmware finds `len` bytes that lie at `pa` for the CPU: the `dma-ranges` of `soc`, whose addresses have one cell,
/// below a root with two, and one cell of size.
pub fn for_the_firmware(dma_ranges: &[u8], pa: u64, len: u64) -> Option<u32> {
    if dma_ranges.is_empty() || dma_ranges.len() % 16 != 0 || len == 0 {
        return None;
    }
    let cell = |row: &[u8], at: usize| u32::from_be_bytes([row[at], row[at + 1], row[at + 2], row[at + 3]]);
    dma_ranges.chunks_exact(16).find_map(|row| {
        let (theirs, ours, size) = (cell(row, 0), (cell(row, 4) as u64) << 32 | cell(row, 8) as u64, cell(row, 12) as u64);
        let into = pa.checked_sub(ours)?;
        if into.checked_add(len)? > size || theirs as u64 + into + len > 1 << 32 {
            return None;
        }
        Some(theirs + into as u32)
    })
}

/// What ends a wait.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Event {
    Time,
    /// The Warden wants to know now.
    Asked,
    /// The Warden is gone.
    Gone,
}

pub trait World {
    fn now(&mut self) -> u64;
    /// Until then at most.
    fn wait(&mut self, until: u64) -> Event;
    /// The record, whole, and then the end of its pipe. Nothing of it is written twice.
    fn record(&mut self, bytes: &[u8; SIZE]) -> bool;
    fn ready(&mut self) -> bool;
    fn same(&mut self) -> bool;
    /// The end of stdout, which takes the word for the slot back. Never waits.
    fn take_back(&mut self);
    /// The longest answer so far, in milliseconds, for somebody else to say. Never waits.
    fn slowest(&mut self, ms: u64);
    /// A console can make who writes to it wait, so nothing is said while the word stands.
    fn say(&mut self, what: fmt::Arguments);
}

/// Four tags, each with where its answer begins in the text and how many words it has.
const TAGS: [(&str, usize, usize); 4] =
    [("the clock's state", 2, 2), ("its measured rate", 7, 2), ("the selector's pin", 12, 5), ("its level", 20, 2)];

struct Words<'a>(&'a [u32]);

impl fmt::Display for Words<'_> {
    fn fmt(&self, f: &mut fmt::Formatter) -> fmt::Result {
        self.0.iter().try_for_each(|w| write!(f, " {w:08x}"))
    }
}

/// The answer as it came, the parts that nobody can use too.
fn tell(w: &mut impl World, text: &[u32]) {
    let extra = (text.len() == POOL_QUERY.len()).then_some(("its supported maximum", 25, 2));
    for (what, at, n) in TAGS.into_iter().chain(extra) {
        w.say(format_args!("{what}: {:08x} answered {:08x}:{}", text[at], text[at + 2], Words(&text[at + 3..at + 3 + n])));
    }
}

/// Why nothing is vouched for. The sentence is the one that the design names.
const UNVERIFIED: &str = "SD signalling or card reset state unverified. Card boot disabled.";

/// Why there is no answer to go by, and the page if it came back all the same.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct NoAnswer<const N: usize> {
    why: vcmail::Error,
    text: Option<[u32; N]>,
}

impl<const N: usize> fmt::Display for NoAnswer<N> {
    fn fmt(&self, f: &mut fmt::Formatter) -> fmt::Result {
        match self.why {
            vcmail::Error::Refused(code) => write!(f, "the firmware refuses the question with {code:#010x}"),
            vcmail::Error::Length(bytes) => write!(f, "the firmware answers with {bytes} bytes, and was asked with {}", 4 * N),
            why => write!(f, "the firmware gives no answer that can be read: {why:?}"),
        }
    }
}

fn ask<M: Mail, const N: usize>(mail: &mut Channel<M>, mut text: [u32; N]) -> Result<[u32; N], NoAnswer<N>> {
    match mail.ask(&mut text) {
        Ok(()) => Ok(text),
        Err(why) => Err(NoAnswer { why, text: matches!(why, vcmail::Error::Refused(_) | vcmail::Error::Length(_)).then_some(text) }),
    }
}

/// The record that this answer allows. That the slot is at 3.3 V, and has been since the card was reset, and that the clock keeps
/// between the pair's bounds, are the two things that no answer says: the board's profile stands for them (section 11).
fn vouch(text: &[u32]) -> Option<[u8; SIZE]> {
    Observation::from_reply(text)?.record(CONTROLLER as u64, SlotState::ResetAndSettled3v3, Some(PROFILE))
}

/// The same but for the rate, which only has to stay between the bounds.
fn unmoved<const N: usize>(first: &[u32; N], text: &[u32; N]) -> bool {
    first.iter().zip(text).enumerate().all(|(at, (a, b))| at == RATE || a == b)
}

/// What came in place of the answer that was wanted.
fn explain<const N: usize>(answer: &Result<[u32; N], NoAnswer<N>>, w: &mut impl World) {
    match answer {
        Ok(text) => tell(w, text),
        Err(e) => {
            if let Some(text) = &e.text {
                tell(w, text);
            }
            w.say(format_args!("{e}"));
        }
    }
}

fn first<M: Mail, W: World, const N: usize>(task: Task, mail: &mut Channel<M>, w: &mut W, query: [u32; N]) -> Option<[u32; N]> {
    match ask(mail, query) {
        Ok(text) => Some(text),
        Err(e) => {
            if task == Task::Record {
                w.take_back();
            }
            if let Some(text) = &e.text {
                tell(w, text);
            }
            w.say(format_args!("{e}. {UNVERIFIED}"));
            None
        }
    }
}

/// Runs to its end. False when something was wrong.
pub fn own<M: Mail, W: World>(task: Task, mail: &mut Channel<M>, w: &mut W) -> bool {
    let Some(text) = first(task, mail, w, QUERY) else { return false };
    match task {
        Task::AskOnly => look(text, mail, w),
        Task::Record => hold(text, mail, w, QUERY, vouch),
    }
}

/// Only the simulated provider and the private RAM write comparison.
/// Each fresh answer must reproduce the whole record,
/// including the maximum the firmware reported at startup.
pub fn own_pool<M: Mail, W: World>(mail: &mut Channel<M>, w: &mut W) -> bool {
    let Some(text) = first(Task::Record, mail, w, POOL_QUERY) else { return false };
    hold(text, mail, w, POOL_QUERY, |answer| {
        emc1::pool_record(answer, CONTROLLER as u64, SlotState::ResetAndSettled3v3, Some(emc1::POOL_CLOCK))
    })
}

fn look<M: Mail, W: World>(first: [u32; QUERY.len()], mail: &mut Channel<M>, w: &mut W) -> bool {
    tell(w, &first);
    w.say(format_args!("this answer {}", if vouch(&first).is_some() { "fits, and says nothing of a card" } else { "does not fit: no card with it" }));
    if !w.ready() {
        return false;
    }
    let (mut before, mut least, mut most, mut looks) = (first, first[RATE], first[RATE], 1);
    let mut longest = mail.took();
    let began = w.now();
    while looks < LOOKS && w.now() - began < MINUTE {
        let next = w.now() + SECOND;
        // Nobody asks and nobody is waited for: there is no input here.
        while w.now() < next {
            w.wait(next);
        }
        let mut text = match ask(mail, QUERY) {
            Ok(text) => text,
            Err(e) => {
                if let Some(text) = &e.text {
                    tell(w, text);
                }
                w.say(format_args!("after {looks} answers: {e}"));
                return false;
            }
        };
        looks += 1;
        longest = longest.max(mail.took());
        (least, most) = (least.min(text[RATE]), most.max(text[RATE]));
        let rate = core::mem::replace(&mut text[RATE], before[RATE]);
        if text != before {
            before = text;
            text[RATE] = rate;
            w.say(format_args!("answer {looks} is another one:"));
            tell(w, &text);
        }
    }
    let seconds = (w.now() - began) / SECOND;
    w.say(format_args!("{looks} answers in {seconds} s; the rate was between {least} and {most} Hz, and the firmware took {} us at the longest", longest.div_ceil(1000)));
    true
}

fn hold<M: Mail, W: World, const N: usize>(
    first: [u32; N], mail: &mut Channel<M>, w: &mut W, query: [u32; N], vouch: fn(&[u32]) -> Option<[u8; SIZE]>,
) -> bool {
    let Some(record) = vouch(&first) else {
        w.take_back();
        tell(w, &first);
        w.say(format_args!("{UNVERIFIED}"));
        return false;
    };
    tell(w, &first);
    // A switch that was thrown just before the first answer has not settled, and one that stands elsewhere at the second question shows. What was before
    // the first one, no answer says, and what comes behind the second, the next one does.
    let mut took = mail.took();
    let next = w.now() + SETTLE;
    while w.now() < next {
        if w.wait(next) == Event::Gone {
            return true;
        }
    }
    let again = ask(mail, query);
    if !again.as_ref().is_ok_and(|text| unmoved(&first, text) && vouch(text) == Some(record)) {
        w.take_back();
        explain(&again, w);
        if took > SLOW {
            w.say(format_args!("the first answer took {} ms", took.div_ceil(1_000_000)));
        }
        w.say(format_args!("no second answer is like the first one. {UNVERIFIED}"));
        return false;
    }
    took = took.max(mail.took());
    if !w.record(&record) || !w.ready() {
        w.take_back();
        w.say(format_args!("the record is not taken. {UNVERIFIED}"));
        return false;
    }
    let mut longest = SLOW;
    loop {
        if took > longest {
            longest = took;
            w.slowest(took.div_ceil(1_000_000));
        }
        // A whole second behind the answer, so a firmware that is busy is not pressed.
        let next = w.now() + SECOND;
        let event = loop {
            let event = w.wait(next);
            if event != Event::Time || w.now() >= next {
                break event;
            }
        };
        if event == Event::Gone {
            return true;
        }
        let answer = ask(mail, query);
        if !answer.as_ref().is_ok_and(|text| vouch(text) == Some(record)) {
            w.take_back();
            explain(&answer, w);
            w.say(format_args!("the slot is not what it was, so the card's server has to end"));
            return false;
        }
        took = mail.took();
        if event == Event::Asked && !w.same() {
            return true;
        }
    }
}
