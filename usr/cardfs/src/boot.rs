// What the program is told, and how it talks: everything of it that makes no system call.

use core::cell::UnsafeCell;
use core::fmt::{self, Write};
use core::sync::atomic::{AtomicUsize, Ordering};

use sdhci::{Input, Regs};

use crate::card::OnCard;
use crate::{Disks, Hangup, Server, MOST};
use ninep::P9_TCLUNK;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Told {
    pub input: Input,
    pub read_only: bool,
    pub notice: bool,
}

/// What stands behind the grant: `emmc2-hz=LEAST-MOST`, what the controller's input clock lies between, and
/// `emmc2-io-mv=3300`, the voltage of its lines. Whoever starts the program answers for both. A slot at 1.8 V cannot
/// be served: the card in it stays there until its power goes. With `read-only` as a third word nothing is written. With
/// `notice=3` descriptor 3 is the end of a pipe that this program holds until it ends, so that people hear of that.
pub fn told(words: &[Option<&str>]) -> Result<Told, &'static str> {
    // Keep the transfer ceiling in the same word as the identification interval.
    // No prefix of that word is an old clock argument. The pool must also have
    // somebody listening for the server's end.
    if let [Some("emmc2-pool-hz=71000000-140000000-800000000"), Some("emmc2-io-mv=3300"), Some("notice=3")] = words {
        return Ok(Told {
            input: Input { least: 71_000_000, most: 140_000_000, never_above: 800_000_000 },
            read_only: false,
            notice: true,
        });
    }
    let (rate, volts, read_only, notice) = match words {
        [Some(rate), Some(volts)] => (rate, volts, false, false),
        [Some(rate), Some(volts), Some("read-only")] => (rate, volts, true, false),
        [Some(rate), Some(volts), Some("notice=3")] => (rate, volts, false, true),
        _ => return Err("it wants the rate of the controller's clock and the voltage of its lines, then read-only or notice=3 or nothing"),
    };
    if *volts != "emmc2-io-mv=3300" {
        return Err("the card's lines are not known to be at 3.3 V: the machine has to be switched off and on");
    }
    let bad = "the rate of the controller's clock is not one";
    let hz = |digits: &str| match digits.starts_with('0') || !digits.bytes().all(|c| c.is_ascii_digit()) {
        true => Err(bad),
        false => digits.parse::<u32>().map_err(|_| bad),
    };
    let (least, most) = rate.strip_prefix("emmc2-hz=").and_then(|both| both.split_once('-')).ok_or(bad)?;
    let input = Input::between(hz(least)?, hz(most)?);
    // Two ends hold only for as long as nobody changes the clock. A read that goes wrong for that is told and does no harm, and a write is not taken back.
    if input.least != input.most && !read_only {
        return Err("a clock that is only known to lie between two rates is for reading alone: who writes needs the word with its ceiling");
    }
    Ok(Told { input, read_only, notice })
}

/// The client's end: bytes both ways, as many at a time as it likes.
pub trait Line {
    /// Waits for some. 0 when there will be no more.
    fn read(&mut self, buf: &mut [u8]) -> Result<usize, ()>;
    fn write(&mut self, buf: &[u8]) -> Result<usize, ()>;
    /// What a poll says of it now, or 0 when that says nothing.
    fn says(&mut self) -> i16;
}

/// A line that was taken down has both, the hang-up and the error. What was sent before may still have to be read.
pub const DOWN: i16 = 0x18;
pub const UNREAD: i16 = 0x01;

/// Why there is nobody to serve any more.
#[derive(Debug, PartialEq, Eq)]
pub enum End {
    /// The client has let go.
    Closed,
    /// The card is not there any more, and the client knows.
    Gone,
    Broken(&'static str),
}

/// Answers the client until it goes, one request after the other. `after` is called when an answer is out, for what
/// is to be said about it.
///
/// The kernel sends the Tclunk of a file that is closed without waiting for the answer, and may take the line down behind
/// it. What it sent before still comes, and then the end. So behind a line that is closed the good answer to a clunk is
/// one that nobody waits for, and nothing but more of these may follow. Any other answer that cannot be written is a
/// fault. So is an end with a file still open: the kernel hangs up on a session that it has given up, too.
pub fn talk<D: Disks>(server: &mut Server<D>, line: &mut impl Line, asked: &mut [u8; MOST], answer: &mut [u8; MOST], mut after: impl FnMut(&mut D)) -> End {
    const CLUNK: usize = 11;
    const UNHEARD: End = End::Broken("the client does not take its answer");
    let (mut have, mut closed) = (0, false);
    loop {
        // There is room: a message that is not whole is shorter than the longest.
        match line.read(&mut asked[have..]) {
            Ok(0) if have == 0 && server.in_use() => return End::Broken("the client went and left a file open"),
            Ok(0) if have == 0 => return End::Closed,
            Ok(0) => return End::Broken("the client went in the middle of a message"),
            Ok(n) => have += n,
            Err(()) => return End::Broken("the client cannot be read"),
        }
        let mut at = 0;
        loop {
            let size = match server.frame(&asked[at..have]) {
                Ok(Some(size)) if size <= have - at => size,
                Ok(_) => break,
                Err(Hangup(why)) => return End::Broken(why),
            };
            // As the kernel makes it: the parser takes a byte more.
            let farewell = size == CLUNK && asked[at + 4] == P9_TCLUNK;
            if closed && !farewell {
                return UNHEARD;
            }
            let mut left = match server.answer(&asked[at..at + size], answer) {
                Ok(n) => &answer[..n],
                Err(Hangup(why)) => return End::Broken(why),
            };
            let done = farewell && left[4] == P9_TCLUNK + 1;
            while !left.is_empty() && !closed {
                match line.write(left) {
                    Ok(n) if n > 0 => left = &left[n.min(left.len())..],
                    _ if done && line.says() & !UNREAD == DOWN => closed = true,
                    _ => return UNHEARD,
                }
            }
            if closed && !done {
                return UNHEARD;
            }
            after(server.disks());
            if server.disks().gone() {
                return End::Gone;
            }
            at += size;
        }
        asked.copy_within(at..have, 0);
        have -= at;
    }
}

/// A line for the console, made without the heap. What does not fit is cut.
pub struct Text {
    at: usize,
    buf: [u8; 512],
}

impl Text {
    const EMPTY: Text = Text { at: 0, buf: [0; 512] };

    pub fn line(what: fmt::Arguments) -> Text {
        let mut t = Text::EMPTY;
        let _ = write!(t, "cardfs: {what}");
        t.buf[t.at] = b'\n';
        t.at += 1;
        t
    }

    pub fn as_str(&self) -> &str {
        core::str::from_utf8(&self.buf[..self.at]).unwrap_or("")
    }
}

impl fmt::Write for Text {
    fn write_str(&mut self, s: &str) -> fmt::Result {
        for c in s.chars().filter(|c| c.is_ascii()) {
            if self.at < self.buf.len() - 1 {
                self.buf[self.at] = c as u8;
                self.at += 1;
            }
        }
        Ok(())
    }
}

/// So many sentences while it serves, and then no more: a card that is bad may give a new one with every request.
pub const SENTENCES: usize = 32;

/// What there is to say once both disks hang on this program. The console may take no line for as long as somebody
/// has a trusted panel open, and the disks must not wait for that. So the server leaves its sentences here, and a
/// thread that serves nobody says them. Each has a place of its own, and there is one more for the pool's end, one for a fault that ends the serving, and one for the end.
pub struct Said {
    texts: [UnsafeCell<Text>; SENTENCES + 3],
    left: AtomicUsize,
}

// SAFETY: a place is written by the one Pen before `left` counts it, and only read from then on.
unsafe impl Sync for Said {}

impl Said {
    pub const fn new() -> Said {
        Said { texts: [const { UnsafeCell::new(Text::EMPTY) }; SENTENCES + 3], left: AtomicUsize::new(0) }
    }

    pub fn split(&mut self) -> (Pen<'_>, Reader<'_>) {
        (Pen { said: self, sentences: 0, pool: true }, Reader(self))
    }
}

impl Default for Said {
    fn default() -> Said {
        Said::new()
    }
}

/// There is one for each `Said`, for `split` borrows it whole.
pub struct Pen<'a> {
    said: &'a Said,
    sentences: usize,
    /// The place for the pool's end is free.
    pool: bool,
}

impl Pen<'_> {
    /// Whether there was a place for it.
    pub fn leave(&mut self, what: fmt::Arguments) -> bool {
        if self.sentences == SENTENCES {
            return false;
        }
        self.sentences += 1;
        self.put(format_args!("{what}{}", if self.sentences == SENTENCES { " (no more of these are told)" } else { "" }));
        true
    }

    /// The one about the pool's end, which has a place however much was told before. It is told once.
    fn pool(&mut self, what: fmt::Arguments) -> bool {
        core::mem::take(&mut self.pool) && {
            self.put(what);
            true
        }
    }

    /// The last one, which always has a place.
    pub fn end(mut self, what: fmt::Arguments) {
        self.put(what);
    }

    fn put(&mut self, what: fmt::Arguments) {
        let n = self.said.left.load(Ordering::Relaxed);
        // SAFETY: the one Pen, and nobody reads a place that is not counted yet.
        unsafe { *self.said.texts[n].get() = Text::line(what) };
        self.said.left.store(n + 1, Ordering::Release);
    }
}

/// What there is to say behind an answer. Whether it was anything.
pub fn behind<R: Regs>(disks: &mut OnCard<R>, pen: &mut Pen) -> bool {
    let mut any = false;
    disks.tell(|what| any |= pen.leave(what));
    disks.without_the_pool(|what| any |= pen.pool(what));
    any
}

/// The last line, behind the fault if one ended it, by why nobody is served any more, and whether that was in order. The error is what the kernel said when it was
/// asked for the client.
pub fn last<R: Regs>(served: Result<End, i64>, disks: &OnCard<R>, mut pen: Pen) -> bool {
    match &served {
        Ok(End::Closed | End::Gone) => disks.at_the_end(|what| pen.end(what)),
        Ok(End::Broken(why)) => {
            pen.put(format_args!("{why}; both disks are gone until the machine starts again"));
            disks.at_the_end(|what| pen.end(what))
        }
        Err(h) => pen.end(format_args!("nobody can be waited for: {h}")),
    }
    served == Ok(End::Closed)
}

pub struct Reader<'a>(&'a Said);

impl Reader<'_> {
    pub fn get(&self, i: usize) -> Option<&str> {
        // SAFETY: it is counted, so it is written and stays.
        (i < self.0.left.load(Ordering::Acquire)).then(|| unsafe { (*self.0.texts[i].get()).as_str() })
    }
}
