// The controller and the card in its slot. docs/BOARD-STORAGE-DESIGN.md sections 5 to 7.
//
// What the BCM2711's controller asks for and others do not mind:
//   - registers are written 32 bits at a time;
//   - while the card's clock is slow, a write to one may be lost if the next one comes before the
//     card's clock has gone round a few times (not for the data port). Nobody says what holds while
//     that clock is off, so the same time goes by then;
//   - it ends a read of several blocks with a CMD12 of its own, asked or not. So it is always asked to. A write is
//     ended by a CMD12 from here, for the answer to it is all that tells of an error in the middle.
//
// Never here: 1.8 V signalling (CMD11), for a card stays in it until its power goes, and the slot's
// power cannot be cut on every board. A card that somebody else has left there is not taken (`level`).

use core::fmt;

/// Bytes of a sector, on every card that is driven here.
pub const SECTOR: usize = 512;

/// The registers of one controller, and a clock.
pub trait Regs {
    fn get(&mut self, at: u32) -> u32;
    fn set(&mut self, at: u32, value: u32);
    /// Nanoseconds, from any start. Never goes back.
    fn now(&mut self) -> u64;
    /// Lets at least so many nanoseconds go by.
    fn pause(&mut self, ns: u64);
}

impl<T: Regs + ?Sized> Regs for &mut T {
    fn get(&mut self, at: u32) -> u32 {
        (**self).get(at)
    }
    fn set(&mut self, at: u32, value: u32) {
        (**self).set(at, value)
    }
    fn now(&mut self) -> u64 {
        (**self).now()
    }
    fn pause(&mut self, ns: u64) {
        (**self).pause(ns)
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Error {
    /// The request leaves the card, or is not made of whole sectors.
    Argument,
    /// It writes where nothing may.
    ReadOnly,
    /// Nothing in the slot answers.
    NoCard,
    /// A controller or a card that is not driven here.
    Unfit(&'static str),
    /// Nobody knows that the card's signals are at 3.3 V. `why` ends with what `word` is: the bus modes that the card names, or what the controller or the card said in place of them.
    Level { why: &'static str, word: u32 },
    /// The controller did not do in time what it was asked.
    Controller(&'static str),
    /// The command ended with these bits in the controller's status.
    Command { index: u8, status: u32 },
    /// The card's answer to the command has these bits: one of them is an error, or they say that it is not ready.
    Card { index: u8, answer: u32 },
    /// It was taken out, stopped answering or never got ready again. It is not asked for anything any more.
    Gone,
}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter) -> fmt::Result {
        match self {
            Error::Argument => f.write_str("a request that the card has no place for"),
            Error::ReadOnly => f.write_str("a write to what can only be read"),
            Error::NoCard => f.write_str("no card answers"),
            Error::Unfit(why) | Error::Controller(why) => f.write_str(why),
            Error::Level { why, word } => write!(f, "{why} {word:#x}. The card gets no clock any more. Switch the machine off, take the card out and put it back: a restart is not enough. If it says so again, use another card"),
            Error::Command { index, status } if status & ERRORS == 0 => write!(f, "CMD{index} did not end in time"),
            Error::Command { index, status } => write!(f, "CMD{index} failed, the controller's status is {status:#010x}"),
            Error::Card { index: 13, answer } if answer & CARD_ERRORS == 0 => write!(f, "the card is not ready in time, its answer to CMD13 is {answer:#010x}"),
            Error::Card { index: 55, answer } if answer & CARD_ERRORS == 0 => write!(f, "the card does not take CMD55 as what it is, its answer is {answer:#010x}"),
            Error::Card { index, answer } => write!(f, "the card answers CMD{index} with an error, {answer:#010x}"),
            Error::Gone => f.write_str("the card is gone"),
        }
    }
}

impl Error {
    /// Whether it is the card that says that something went wrong, and not the way there.
    fn of_the_card(&self) -> bool {
        matches!(self, Error::Card { answer, .. } if answer & CARD_ERRORS & !WIRE_ERRORS != 0)
    }
}

const BLOCK: u32 = 0x04; // size, and count << 16
const ARGUMENT: u32 = 0x08;
const COMMAND: u32 = 0x0c; // transfer mode, and command << 16
const ANSWER: u32 = 0x10;
const DATA: u32 = 0x20;
const PRESENT: u32 = 0x24;
const CONTROL: u32 = 0x28; // host control 1, and power << 8
const CLOCK: u32 = 0x2c; // and timeout << 16, and reset << 24
const STATUS: u32 = 0x30; // and the errors << 16
const STATUS_ON: u32 = 0x34;
const VERSION: u32 = 0xfc; // in the upper half

const CMD_BUSY: u32 = 1 << 0; // PRESENT
const DAT_BUSY: u32 = 1 << 1;

const FOUR_LINES: u32 = 1 << 1; // CONTROL
const HIGH_SPEED: u32 = 1 << 2;
const POWER_3V3: u32 = 0x0e << 8;
const POWER_ON: u32 = 0x01 << 8;

const CLOCK_RUNS: u32 = 1 << 0; // CLOCK
const CLOCK_STABLE: u32 = 1 << 1;
const CLOCK_TO_CARD: u32 = 1 << 2;
const TIMEOUT_LONGEST: u32 = 0x0e << 16;
const RESET_ALL: u32 = 1 << 24;
const RESET_COMMAND: u32 = 1 << 25;
const RESET_DATA: u32 = 1 << 26;

const COMMAND_DONE: u32 = 1 << 0; // STATUS
const TRANSFER_DONE: u32 = 1 << 1;
const ROOM_TO_WRITE: u32 = 1 << 4;
const THERE_TO_READ: u32 = 1 << 5;
const PUT_IN: u32 = 1 << 6;
const TAKEN_OUT: u32 = 1 << 7;
const ERRORS: u32 = 0xffff_0000;
const NO_ANSWER: u32 = 0xf << 16; // none, or one that is spoiled
const DATA_LATE: u32 = 1 << 20;

const COUNTED: u32 = 1 << 1; // COMMAND, transfer mode
const AUTO_CMD12: u32 = 1 << 2;
const TO_HOST: u32 = 1 << 4;
const SEVERAL: u32 = 1 << 5;
const WITH_DATA: u32 = 1 << 21;
const ABORT: u32 = 3 << 22;

// Bits of the card's status (R1).
const CARD_ERRORS: u32 = 0xfdf9_a008;
/// COM_CRC_ERROR (23) and ILLEGAL_COMMAND (22): the last command came with a wrong checksum, or did not fit, as a CMD12
/// does not when the transfer is over already. Nothing of it was done, so these are the wire's and not the card's.
const WIRE_ERRORS: u32 = 3 << 22;
const COM_CRC_ERROR: u32 = 1 << 23;
const OUT_OF_RANGE: u32 = 1 << 31;
/// What the card may say after a read though every block has come and is good: that it looked past its last sector before it was
/// stopped, and that the controller's own CMD12 did not fit any more.
const BESIDE_THE_BLOCKS: u32 = OUT_OF_RANGE | WIRE_ERRORS;
const LOCKED: u32 = 1 << 25;
const READY: u32 = 1 << 8;
/// The next command is taken as one of an SD card's own.
const APPLICATION: u32 = 1 << 5;
const TRANSFER: u32 = 4; // the state in which it takes the next command
const SENDING: u32 = 5;
const RECEIVING: u32 = 6;
const PROGRAMMING: u32 = 7;

const US: u64 = 1_000;
const MS: u64 = 1_000_000;
/// The clock for a card that nobody knows yet. The BCM2711's controller can hang at 100 kHz.
const SLOWEST: u32 = 200_000;
const SLOW: u32 = 400_000;
/// What a card bears before it is switched to High Speed, and for good if it has none.
const USUAL: u32 = 25_000_000;
/// Half of the largest divider there is.
const MOST_HALVES: u32 = 1023;
/// Between two writes to the controller's registers while the card's clock is slow, or off: four of its rounds, as Linux
/// has it. From the slowest that it can be, for nobody knows its rate, only what it lies between.
const APART: u64 = 4 * 1_000_000_000 / SLOWEST as u64;
/// For the controller to say that a command is over. At the slowest clock that is a millisecond, and it says so itself
/// when no answer comes: this is for one that says nothing.
const ANSWER_TIME: u64 = 250 * MS;
/// For the next block of a read. The standard has 100 ms, and a whole second for the registers behind CMD48.
const FETCH: u64 = 1_100 * MS;
/// The longest that a card may take over one write: the standard says 500 ms, and cards say otherwise.
const PROGRAM: u64 = 5_000 * MS;
/// For a card that has nothing to do any more, or stands where it will not get ready by itself.
const AT_ONCE: u64 = 100 * MS;
/// For a request as a whole, whatever its pieces take. After that it is not tried again. The way back is not in it.
const REQUEST: u64 = 30_000 * MS;
/// For the start as a whole, both tries, every way back and the first sector: whoever waits for it ends it after 10 s, and
/// then nobody hears what the card did.
const START: u64 = 8_500 * MS;
/// For each look at the registers behind CMD48, tries and all.
const LOOK: u64 = 1_200 * MS;
const TRIES: u32 = 3;
/// The bus modes (function group 1 of CMD6): the first, which each card has, as it has the bit that stands for "no change"; High Speed;
/// and SDR50, SDR104 and DDR50, which a card has at 1.8 V alone.
const FIRST_MODE: u16 = 0x8001;
const FAST_MODE: u16 = 1 << 1;
const AT_1V8: u16 = 7 << 2;
/// Sectors in one command.
const MOST: usize = 256;

#[derive(Clone, Copy, PartialEq, Eq)]
enum Answer {
    None,
    /// The card's status.
    Status,
    /// The same, and then the card holds a line until it has done it.
    Busy,
    /// 128 bits.
    Long,
    /// 32 bits without a checksum.
    Plain,
    /// 32 bits that are not its status.
    Word,
}

enum Data<'a> {
    None,
    In(&'a mut [u8], usize),
    Out(&'a [u8]),
}

/// What was asked, to know what the card said to it.
#[derive(Clone, Copy)]
struct Asked {
    index: u8,
    answer: Answer,
}

/// How fast the card is taken.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Pace {
    /// One line at 25 MHz.
    Careful,
    /// Four lines and 50 MHz, if the card has them, and `Careful` when that fails on the way.
    Best,
}

/// What the controller's input clock lies between, in Hz: for as long as the card is used, or until the slow clock is left where `never_above` is over `most`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Input {
    pub least: u32,
    pub most: u32,
    /// If it leaves the two later on, it stays at this or below. A card that is known bears any slower clock, so all that comes behind the identification is divided for this
    /// rate. How far it may fall the controller says, not the card: it can hang when the card's clock is under `SLOWEST`.
    pub never_above: u32,
}

impl Input {
    pub const fn exactly(hz: u32) -> Input {
        Input::between(hz, hz)
    }

    /// Whoever says this vouches for the two for as long as the card is used.
    pub const fn between(least: u32, most: u32) -> Input {
        Input { least, most, never_above: most }
    }

    /// Half of the smallest divider that keeps the card's clock at `hz` or below. 0 leaves the input as it is.
    fn halves(self, hz: u32) -> u32 {
        let most = self.most_for(hz);
        if most <= hz { 0 } else { most.div_ceil(2 * hz) }
    }

    /// A card that nobody knows yet wants its clock between two bounds as well, and only the pair is narrow enough for one divider.
    fn most_for(self, hz: u32) -> u32 {
        if hz == SLOW { self.most } else { self.never_above }
    }

    /// Whether the divider for `hz` leaves the card a clock at which this controller is known not to hang.
    fn is_quick_enough(self, hz: u32) -> bool {
        self.least as u64 >= SLOWEST as u64 * (2 * self.halves(hz) as u64).max(1)
    }

    /// Whether one divider makes a clock for a card that nobody knows yet out of every rate between the two. A larger one than
    /// the smallest only makes the lower end worse.
    fn is_fit(self) -> bool {
        self.least <= self.most && self.most <= self.never_above && self.halves(SLOW) <= MOST_HALVES && self.is_quick_enough(SLOW) && self.is_quick_enough(USUAL)
    }
}

/// What the controller knows of its slot.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Slot {
    /// It says when the card is taken out.
    Tells,
    /// It has no line for that, or one that means nothing (`broken-cd` in the device tree).
    Mute,
}

pub struct Card<R: Regs> {
    r: R,
    input: Input,
    /// What the card's clock lies between. 0 when it is off, and at the least where the input may fall.
    hz: (u32, u32),
    /// The slow clock has been left, or was about to be: from there on only `never_above` bounds what the card may have had.
    known: bool,
    control: u32,
    address: u32,
    sectors: u64,
    read_only: bool,
    gone: bool,
    /// The first write or `settle` that failed.
    lost: Option<Error>,
    held_back: Option<Error>,
    /// The bus modes that the card has, a bit for each: function group 1 of CMD6. 0 until it has been asked.
    modes: u16,
    /// Whether the card's cache is on, once it has been looked at.
    cached: Option<bool>,
    /// What the card may say at the end of this request though nothing is wrong. One that looks past its last sector
    /// before it is told to stop complains about it.
    excused: u32,
    /// The card's first sector, as the start has read it.
    first: [u8; SECTOR],
    /// When the request or the start has to be over, whatever it is made of.
    over: u64,
    /// When the way back has to be as well. Only a start has an end for that.
    back: u64,
    /// The end that holds just now, of the two.
    until: u64,
    took: u64,
    /// How often something was good only with help from here, and what was wrong before that the last time.
    repeated: Option<(u32, Error)>,
    /// How many requests came to nothing after every try, and what was wrong with the last of them.
    never_good: Option<(u32, Error)>,
}

impl<R: Regs> Card<R> {
    /// Takes the controller over from whoever had it, and the card as well. While nobody knows the card a clock above `input.most` drives it faster than it
    /// bears, behind that one above `input.never_above`, and one below `input.least` may hang the controller: whoever calls this answers for all of it.
    pub fn start(r: R, input: Input, slot: Slot, pace: Pace) -> Result<Card<R>, Error> {
        if !input.is_fit() {
            return Err(Error::Unfit("no divider fits all that the controller's input clock may be"));
        }
        let mut c = Card {
            r,
            input,
            hz: (0, 0),
            known: false,
            control: 0,
            address: 0,
            sectors: 0,
            read_only: false,
            gone: false,
            lost: None,
            held_back: None,
            modes: 0,
            cached: None,
            excused: 0,
            first: [0; SECTOR],
            over: 0,
            back: 0,
            until: 0,
            took: 0,
            repeated: None,
            never_good: None,
        };
        let end = c.r.now() + START;
        (c.over, c.back, c.until) = (end, end, end);
        match c.begin(slot, pace) {
            Ok(()) => {}
            Err(e @ (Error::Command { .. } | Error::Card { .. } | Error::Controller(_))) if pace == Pace::Best && c.may_wake_it_anew() => {
                // That no time was left for this one says nothing about the card, and the other error does.
                c.begin(slot, Pace::Careful).map_err(|second| if c.r.now() >= end { e } else { second })?;
                c.held_back = Some(e);
            }
            Err(e) => return Err(e),
        }
        let mut first = [0; SECTOR];
        if let Err(e) = c.tried(true, |c| c.read_once(0, &mut first)) {
            let e = if c.r.now() >= end { c.held_back.unwrap_or(e) } else { e };
            c.no_clock();
            return Err(e);
        }
        c.first = first;
        (c.over, c.back, c.until) = (u64::MAX, u64::MAX, u64::MAX);
        c.took = 0;
        Ok(c)
    }

    /// A second try begins with a card that nobody knows, and for that the input has to be between the two again. If it may leave them, they count until the slow clock is
    /// left for the first time, and nobody goes back to it.
    fn may_wake_it_anew(&self) -> bool {
        !self.known || self.input.never_above == self.input.most
    }

    /// One try. If it fails the card has no clock behind it: before the card has said at which voltage it is, nobody knows what that does to it. Only a controller that is
    /// not driven here, or hangs in its reset, is left as it is.
    fn begin(&mut self, slot: Slot, pace: Pace) -> Result<(), Error> {
        self.controller(slot)?;
        let taken = self.take(pace);
        if taken.is_err() {
            self.no_clock();
        }
        taken
    }

    fn take(&mut self, pace: Pace) -> Result<(), Error> {
        self.identify()?;
        self.level()?;
        self.clock(USUAL)?;
        let mut scr = [0u8; 8];
        self.next_is_its_own(self.address)?;
        self.command(51, 0, Answer::Status, Data::In(&mut scr, 8))?;
        if scr[3] & 4 != 0 && self.is_cached()? {
            return Err(Error::Unfit("the card's own cache is on, and what is written could be lost in it. Switch the machine off, take the card out and put it back: a restart is not enough"));
        }
        if pace == Pace::Best {
            self.widen(scr[1] & 4 != 0)?;
        }
        Ok(())
    }

    pub fn sectors(&self) -> u64 {
        self.sectors
    }

    /// Sector 0, which has the partitions.
    pub fn first(&self) -> &[u8; SECTOR] {
        &self.first
    }

    /// The card says that it takes no writes.
    pub fn read_only(&self) -> bool {
        self.read_only
    }

    /// From here on nothing is written to it, whatever it says of itself.
    pub fn only_read(&mut self) {
        self.read_only = true;
    }

    pub fn gone(&self) -> bool {
        self.gone
    }

    /// The card's clock at the most, in Hz, and over how many lines.
    pub fn pace(&self) -> (u32, u32) {
        (self.hz.1, if self.control & FOUR_LINES != 0 { 4 } else { 1 })
    }

    /// The bus modes that the card says it has, none of them one of 1.8 V.
    pub fn modes(&self) -> u16 {
        self.modes
    }

    /// What went wrong when it was taken as fast as it can be, if it is `Careful` for that.
    pub fn held_back(&self) -> Option<Error> {
        self.held_back
    }

    /// Nanoseconds that requests took since this was asked last.
    pub fn took(&mut self) -> u64 {
        core::mem::take(&mut self.took)
    }

    /// How often something was good only with help from here, since the start and with it, and what was wrong the last time: a
    /// transfer that was done again, a card that was asked once more whether it is there, a read that the controller had not
    /// ended, and one behind which the card tells of a spoiled command. Good bytes say nothing of that: a wire that loses every
    /// tenth block brings them too. A card that was started once more, and is held back since, is not among them: `held_back`.
    pub fn repeated(&self) -> Option<(u32, Error)> {
        self.repeated
    }

    /// How many requests never got good, whatever was tried, and what was wrong with the last of them. None of them is among
    /// `repeated`. One that is refused before the card is asked, for its place or since the card is gone already, is not one.
    pub fn never_good(&self) -> Option<(u32, Error)> {
        self.never_good
    }

    fn count(&mut self, e: Error) {
        self.repeated = Some((self.repeated.map_or(0, |r| r.0).saturating_add(1), e));
    }

    #[cfg(any(test, feature = "model"))]
    pub fn regs(&mut self) -> &mut R {
        &mut self.r
    }

    /// All that one request asks of the card, in the time of one: what is not over then has failed.
    pub fn request<T>(&mut self, what: impl FnOnce(&mut Self) -> T) -> T {
        self.within(REQUEST, what)
    }

    pub fn read(&mut self, at: u64, buf: &mut [u8]) -> Result<(), Error> {
        self.fits(at, buf.len())?;
        self.request(|c| {
            for (i, part) in buf.chunks_mut(MOST * SECTOR).enumerate() {
                let at = at + (i * MOST) as u64;
                c.excuse(at, part.len());
                c.tried(true, |c| c.read_once(at, part))?;
            }
            Ok(())
        })
    }

    /// When this comes back without an error the card has programmed all of it. With one, any part of the
    /// range may have the new bytes, and `settle` fails from then on.
    pub fn write(&mut self, at: u64, buf: &[u8]) -> Result<(), Error> {
        self.fits(at, buf.len())?;
        if self.read_only {
            return Err(self.lose(Error::ReadOnly));
        }
        self.request(|c| {
            for (i, part) in buf.chunks(MOST * SECTOR).enumerate() {
                let at = at + (i * MOST) as u64;
                c.excuse(at, part.len());
                c.lasting(|c| c.write_once(at, part))?;
            }
            Ok(())
        })
    }

    /// Whether all that was written is on the card. Nothing is held back here and the card's own cache is off, so
    /// this asks whether the card stands and has no error. After a write that failed, or this, it never says yes again:
    /// a card tells an error once, and a later yes would cover it.
    pub fn settle(&mut self) -> Result<(), Error> {
        if self.gone {
            return Err(Error::Gone);
        }
        if let Some(e) = self.lost {
            return Err(e);
        }
        self.excused = 0;
        self.request(|c| c.lasting(|c| c.ready(PROGRAM)))
    }

    /// Notes that something that was to be on the card is not.
    pub(crate) fn lose(&mut self, e: Error) -> Error {
        self.lost.get_or_insert(e);
        e
    }

    fn lasting(&mut self, what: impl FnMut(&mut Self) -> Result<(), Error>) -> Result<(), Error> {
        self.tried(false, what).map_err(|e| self.lose(e))
    }

    /// Several sectors that end with the card. One alone is not told to stop, so the card has nothing to look past.
    fn excuse(&mut self, at: u64, bytes: usize) {
        self.excused = if bytes > SECTOR && at + (bytes / SECTOR) as u64 == self.sectors { OUT_OF_RANGE } else { 0 };
    }

    /// In so much time, or less if somebody waits for less already.
    fn within<T>(&mut self, ns: u64, what: impl FnOnce(&mut Self) -> T) -> T {
        let before = self.over;
        self.over = before.min(self.r.now().saturating_add(ns));
        let done = what(self);
        self.over = before;
        done
    }

    fn fits(&self, at: u64, bytes: usize) -> Result<(), Error> {
        let n = (bytes / SECTOR) as u64;
        if self.gone {
            return Err(Error::Gone);
        }
        if bytes % SECTOR != 0 || at > self.sectors || n > self.sectors - at {
            return Err(Error::Argument);
        }
        Ok(())
    }

    /// Does it again when it failed on the way and the card is ready once more. The same blocks written twice are the
    /// same blocks, however many of them came over the first time.
    ///
    /// An error of the card itself is asked away for a read alone, for then it is about that read: whatever was before it
    /// was over, and without an error, before anything else was asked. After a write it can be about any sector.
    fn tried(&mut self, reading: bool, mut what: impl FnMut(&mut Self) -> Result<(), Error>) -> Result<(), Error> {
        let start = self.r.now();
        let mut left = TRIES;
        let mut before = None;
        let done = loop {
            self.until = self.over;
            let r = what(self);
            self.until = self.back;
            let Err(mut e) = r else {
                if let Some(e) = before {
                    self.count(e);
                }
                break r;
            };
            left -= 1;
            let meanwhile = match self.recover() {
                Ok(answer) => Error::Card { index: 13, answer },
                // It had no time to come back, and may be there.
                Err(_) if self.r.now() >= self.back => break Err(e),
                Err(gone) => break Err(gone),
            };
            if !e.of_the_card() && meanwhile.of_the_card() {
                e = meanwhile;
            }
            if left == 0 || self.r.now() >= self.over || (!reading && e.of_the_card()) {
                break Err(e);
            }
            before = Some(e);
        };
        self.took += self.r.now() - start;
        if let Err(e) = done {
            self.never_good = Some((self.never_good.map_or(0, |f| f.0).saturating_add(1), e));
        }
        done
    }

    fn read_once(&mut self, at: u64, buf: &mut [u8]) -> Result<(), Error> {
        let several = buf.len() > SECTOR;
        self.command(if several { 18 } else { 17 }, at as u32, Answer::Status, Data::In(buf, SECTOR))?;
        // Every block has come.
        self.excused = BESIDE_THE_BLOCKS;
        if several {
            // The standard has the answer to the controller's own CMD12 here. Nobody has seen yet that this chip does, so it
            // is believed when it looks like one. Nothing rests on it: what the card found it says in the next one.
            let answer = self.r.get(ANSWER + 12);
            if state(answer) == SENDING && answer & CARD_ERRORS & !self.excused != 0 {
                return Err(Error::Card { index: 12, answer });
            }
        }
        // What the card finds while it sends stands in its next answer, once. Without this one that would be a write's, or
        // a flush's, and they are not tried again.
        self.ready(AT_ONCE)
    }

    fn write_once(&mut self, at: u64, buf: &[u8]) -> Result<(), Error> {
        let several = buf.len() > SECTOR;
        self.command(if several { 25 } else { 24 }, at as u32, Answer::Status, Data::Out(buf))?;
        if several {
            // What went wrong with one of the blocks stands in the answer to this and nowhere else, for the card
            // forgets it when it has said it.
            self.command(12, 0, Answer::Busy, Data::None)?;
        }
        self.ready(PROGRAM)
    }

    /// Waits until the card takes the next command: so long, while it is busy with a transfer. One that is still sending after a
    /// millisecond never got the controller's CMD12, and gets one from here.
    fn ready(&mut self, ns: u64) -> Result<(), Error> {
        let start = self.r.now();
        let mut helped = None;
        loop {
            let now = self.r.now();
            let a = self.command(13, self.address, Answer::Status, Data::None)?[0];
            // It is excused behind a read, for the blocks are good. The wire is not.
            if a & COM_CRC_ERROR != 0 {
                helped = Some(Error::Card { index: 13, answer: a });
            }
            if a & READY != 0 && state(a) == TRANSFER {
                if let Some(e) = helped {
                    self.count(e);
                }
                return Ok(());
            }
            let ns = if (TRANSFER..=PROGRAMMING).contains(&state(a)) { ns } else { AT_ONCE };
            if now >= (start + ns).min(self.until) {
                return Err(Error::Card { index: 13, answer: a });
            }
            if state(a) == SENDING && now >= start + MS {
                helped = Some(Error::Controller("the controller's CMD12 did not get to the card, which went on sending"));
                match self.command(12, 0, Answer::Busy, Data::None) {
                    Err(e) if e.of_the_card() => return Err(e),
                    // Where the card stands now it says itself.
                    _ => {}
                }
            } else {
                self.r.pause(20 * US);
            }
        }
    }

    /// Brings controller and card back to where the next command may come, and says all that the card said meanwhile,
    /// for it tells an error once. A card that does not get there is gone.
    fn recover(&mut self) -> Result<u32, Error> {
        let end = (self.r.now() + PROGRAM).min(self.until);
        let (mut misses, mut told) = (0, 0);
        if self.reset_lines().is_err() {
            misses = TRIES;
        }
        while misses < TRIES {
            let late = self.r.now() >= end;
            let a = match self.command(13, self.address, Answer::Word, Data::None) {
                Ok(a) => a[0],
                Err(_) => {
                    misses += 1;
                    continue;
                }
            };
            told |= a;
            match state(a) {
                TRANSFER if a & READY != 0 => return Ok(told & !self.excused),
                SENDING | RECEIVING => {
                    if let Err(Error::Card { answer, .. }) = self.command(12, 0, Answer::Busy, Data::None) {
                        told |= answer;
                    }
                }
                TRANSFER | PROGRAMMING => self.r.pause(100 * US),
                // Any other state is one that only a card has which was started anew.
                _ => break,
            }
            if late {
                break;
            }
        }
        self.gone = true;
        Err(Error::Gone)
    }

    /// The reset leaves nothing of what the one before had set, interrupts included. `hz` is 0 when this begins, in
    /// a second try as well, so its writes keep their distance.
    fn controller(&mut self, slot: Slot) -> Result<(), Error> {
        if self.r.get(VERSION) >> 16 & 0xff < 2 {
            return Err(Error::Unfit("the controller is older than version 3 of the standard"));
        }
        self.put(CLOCK, RESET_ALL);
        self.wait(CLOCK, RESET_ALL, 0, 100 * MS).map_err(|_| Error::Controller("it does not end its reset"))?;
        self.put(CONTROL, POWER_3V3);
        self.control = POWER_3V3 | POWER_ON;
        self.put(CONTROL, self.control);
        self.put(STATUS_ON, if slot == Slot::Tells { !0 } else { !(PUT_IN | TAKEN_OUT) });
        self.clock(SLOW)?;
        // The supply rises, and the card wants 74 rounds of its clock.
        self.r.pause(5 * MS);
        Ok(())
    }

    /// Sets the card's clock to at most `hz`. Not while a command is on its way.
    fn clock(&mut self, hz: u32) -> Result<(), Error> {
        self.known |= hz != SLOW;
        let half = self.input.halves(hz);
        let bits = TIMEOUT_LONGEST | (half & 0xff) << 8 | (half >> 8) << 6;
        self.no_clock();
        self.put(CLOCK, bits | CLOCK_RUNS);
        self.wait(CLOCK, CLOCK_STABLE, CLOCK_STABLE, 150 * MS).map_err(|_| Error::Controller("its clock does not settle"))?;
        self.put(CLOCK, bits | CLOCK_RUNS | CLOCK_TO_CARD);
        let divider = (2 * half).max(1);
        // Nobody says so when the input falls, and the writes have to be far enough apart then as well.
        let least = if self.input.never_above > self.input.most { 0 } else { self.input.least / divider };
        self.hz = (least, self.input.most_for(hz).div_ceil(divider));
        Ok(())
    }

    /// Takes the clock from the card. The controller keeps its own.
    fn no_clock(&mut self) {
        let before = self.r.get(CLOCK) & 0x00ff_ffff;
        self.hz = (0, 0); // it is off now
        self.put(CLOCK, before & !CLOCK_TO_CARD);
    }

    /// The same number is another command to a card that did not take this: 42 is its lock then.
    fn next_is_its_own(&mut self, address: u32) -> Result<(), Error> {
        let answer = self.command(55, address, Answer::Status, Data::None)?[0];
        if answer & APPLICATION == 0 {
            return Err(Error::Card { index: 55, answer });
        }
        Ok(())
    }

    fn identify(&mut self) -> Result<(), Error> {
        let (mut seen, mut lost) = (false, None);
        for _ in 0..TRIES {
            self.command(0, 0, Answer::None, Data::None)?;
            self.r.pause(MS);
            match self.command(8, 0x1aa, Answer::Word, Data::None) {
                Ok(a) if a[0] & 0xfff == 0x1aa => {
                    seen = true;
                    break;
                }
                Ok(_) => return Err(Error::Unfit("the card does not run at 3.3 V")),
                Err(e) => lost = Some(e),
            }
        }
        if !seen {
            // A card of the first version answers this one.
            return match self.command(55, 0, Answer::Word, Data::None) {
                Ok(_) => Err(Error::Unfit("a card of the first version (2 GB at most)")),
                Err(_) => Err(Error::NoCard),
            };
        }
        if let Some(e) = lost {
            self.count(e);
        }
        // It starts itself up while it is asked. 2.7 to 3.6 V, large cards welcome, and no word of 1.8 V.
        let end = (self.r.now() + 2_000 * MS).min(self.until);
        let ocr = loop {
            let late = self.r.now() >= end;
            self.next_is_its_own(0)?;
            let a = self.command(41, 0x40ff_8000, Answer::Plain, Data::None)?[0];
            if a >> 31 != 0 {
                break a;
            }
            if late {
                return Err(Error::Unfit("the card does not get up"));
            }
            self.r.pause(10 * MS);
        };
        if ocr >> 30 & 1 == 0 {
            return Err(Error::Unfit("a card of standard capacity (2 GB at most)"));
        }
        self.command(2, 0, Answer::Long, Data::None)?;
        for _ in 0..TRIES {
            let a = self.command(3, 0, Answer::Word, Data::None)?[0];
            if a & 0xe000 != 0 {
                return Err(Error::Card { index: 3, answer: a });
            }
            // It may choose 0, which selects nobody, and is asked for another one then.
            self.address = a & 0xffff_0000;
            if self.address != 0 {
                break;
            }
        }
        if self.address == 0 {
            return Err(Error::Unfit("the card has no address"));
        }
        let csd = self.command(9, self.address, Answer::Long, Data::None)?;
        if bits(&csd, 127, 126) != 1 {
            return Err(Error::Unfit("the card describes itself in a form that is not known here"));
        }
        self.sectors = (bits(&csd, 69, 48) as u64 + 1) * 1024;
        self.read_only = bits(&csd, 13, 12) != 0;
        let a = self.command(7, self.address, Answer::Busy, Data::None)?[0];
        if a & LOCKED != 0 {
            return Err(Error::Unfit("the card is locked with a password"));
        }
        self.ready(PROGRAM)
    }

    /// Whether the card names a bus mode that only signals of 1.8 V bear. Whoever had it before may have switched it there, and it stays
    /// until its power goes, through CMD0 as well. At 3.3 V a card does not name these. This switches nothing. It is asked with the slow
    /// clock, over one line, before a sector is read. No answer and one that cannot be are not a good one, and `Error::Level` is none that is tried again.
    fn level(&mut self) -> Result<(), Error> {
        // Every card that answers CMD8 knows CMD6.
        let mut now = [0u8; 64];
        let told = self.command(6, 0x00ff_fff1, Answer::Status, Data::In(&mut now, 64));
        told.map_err(|e| match e {
            Error::Command { status: word, .. } => Error::Level { why: "the card did not say at which voltage its signals are, and the controller's status is", word },
            Error::Card { answer: word, .. } => Error::Level { why: "asked at which voltage its signals are the card says that something is wrong, and its answer is", word },
            // The question has not gone out, and a second try may ask it.
            other => other,
        })?;
        self.modes = self.same_modes(&now)?;
        Ok(())
    }

    /// What an answer to CMD6 says of the bus modes. The same card says the same of itself in one start, also in its second try.
    fn same_modes(&self, answer: &[u8; 64]) -> Result<u16, Error> {
        let modes = u16::from_be_bytes([answer[12], answer[13]]);
        if self.modes != 0 && modes != self.modes {
            return Err(Error::Level { why: "nobody knows at which voltage the card's signals are, for the bus modes that it names are not those from before but", word: modes as u32 });
        }
        modes_in(modes)
    }

    /// Whether the card keeps what is written in a cache of its own. That is off when its power comes, but the slot's power
    /// may not have gone since somebody turned it on, and nobody says that CMD0 turns it off. A card that says that it has
    /// the registers for it, and does not give them, may have it on.
    fn is_cached(&mut self) -> Result<bool, Error> {
        if let Some(known) = self.cached {
            return Ok(known);
        }
        match self.look_at_the_cache() {
            Ok(on) => {
                self.cached = Some(on);
                Ok(on)
            }
            Err(_) => {
                // Nobody has the card yet, so it may be started once more, also when it did not come back from this.
                self.gone = false;
                Err(Error::Controller("the card does not say whether its own cache is on"))
            }
        }
    }

    fn look_at_the_cache(&mut self) -> Result<bool, Error> {
        let mut page = [0u8; SECTOR];
        self.look(0, SECTOR, &mut page)?;
        let Some(perf) = performance(&page) else { return Ok(false) };
        self.look(perf + CACHE_ENABLE, 1, &mut page)?;
        Ok(page[0] & 1 != 0)
    }

    /// `n` bytes of the registers behind CMD48, from `at`: the function's number << 18, and where in its space.
    fn look(&mut self, at: u32, n: usize, page: &mut [u8; SECTOR]) -> Result<(), Error> {
        let what = (at >> 18 & 0xf) << 27 | (at & 0x1_ffff) << 9 | (n - 1) as u32;
        self.within(LOOK, |c| {
            c.tried(true, |c| {
                c.command(48, what, Answer::Status, Data::In(&mut page[..], SECTOR))?;
                c.ready(AT_ONCE)
            })
        })
    }

    /// Four lines, if the card has them, and High Speed if it has that, and each only if the first sector then reads as before.
    fn widen(&mut self, four_lines: bool) -> Result<(), Error> {
        let mut before = [0u8; SECTOR];
        self.read_once(0, &mut before)?;
        if four_lines {
            // First its pull-up on the third line goes, by which a slot sees that there is a card.
            self.next_is_its_own(self.address)?;
            self.command(42, 0, Answer::Status, Data::None)?;
            self.next_is_its_own(self.address)?;
            self.command(6, 2, Answer::Status, Data::None)?;
            self.control |= FOUR_LINES;
            self.put(CONTROL, self.control);
            self.reads_as(&before, "four lines read other bytes than one")?;
        }
        if self.modes & FAST_MODE != 0 {
            let mut now = [0u8; 64];
            self.command(6, 0x80ff_fff1, Answer::Status, Data::In(&mut now, 64))?;
            self.same_modes(&now)?;
            if now[16] & 0xf == 1 {
                self.control |= HIGH_SPEED;
                self.put(CONTROL, self.control);
                self.clock(50_000_000)?;
                self.reads_as(&before, "High Speed reads other bytes than 25 MHz")?;
            }
        }
        Ok(())
    }

    fn reads_as(&mut self, before: &[u8; SECTOR], what: &'static str) -> Result<(), Error> {
        let mut now = [0u8; SECTOR];
        self.read_once(0, &mut now)?;
        if now != *before {
            return Err(Error::Controller(what));
        }
        Ok(())
    }

    /// One command, its answer, and its data. After an error the controller's lines are free again, and nothing is
    /// known about the card.
    fn command(&mut self, index: u8, argument: u32, answer: Answer, data: Data) -> Result<[u32; 4], Error> {
        let mut word = (index as u32) << 24;
        word |= match answer {
            Answer::None => 0,
            Answer::Long => 1 << 16 | 1 << 19,
            Answer::Plain => 2 << 16,
            Answer::Status | Answer::Word => 2 << 16 | 3 << 19,
            Answer::Busy => 3 << 16 | 3 << 19,
        };
        let block = match &data {
            Data::None => 0,
            Data::In(buf, size) => {
                word |= WITH_DATA | TO_HOST | COUNTED;
                (*size | (buf.len() / size) << 16) as u32
            }
            Data::Out(buf) => {
                word |= WITH_DATA | COUNTED;
                (SECTOR | (buf.len() / SECTOR) << 16) as u32
            }
        };
        if block >> 16 > 1 {
            word |= SEVERAL | if word & TO_HOST != 0 { AUTO_CMD12 } else { 0 };
        }
        let mut busy = CMD_BUSY;
        if index == 12 {
            word |= ABORT;
        } else if block != 0 || answer == Answer::Busy {
            busy |= DAT_BUSY;
        }

        if self.wait(PRESENT, busy, 0, 100 * MS).is_err() {
            let _ = self.reset_lines();
            return Err(Error::Controller("its lines are not free"));
        }
        self.put(STATUS, !TAKEN_OUT);
        self.status()?;
        if block != 0 {
            self.put(BLOCK, block);
        }
        self.put(ARGUMENT, argument);
        let asked = Asked { index, answer };
        self.put(COMMAND, word);
        self.done(asked, COMMAND_DONE, ANSWER_TIME)?;
        let a = [self.r.get(ANSWER), self.r.get(ANSWER + 4), self.r.get(ANSWER + 8), self.r.get(ANSWER + 12)];
        if matches!(answer, Answer::Status | Answer::Busy) && a[0] & CARD_ERRORS & !self.excused_at(index) != 0 {
            let _ = self.reset_lines();
            return Err(Error::Card { index, answer: a[0] });
        }
        match data {
            Data::None if answer == Answer::Busy => self.done(asked, TRANSFER_DONE, PROGRAM)?,
            Data::None => {}
            Data::In(buf, size) => {
                for block in buf.chunks_exact_mut(size) {
                    self.done(asked, THERE_TO_READ, FETCH)?;
                    for w in block.chunks_exact_mut(4) {
                        w.copy_from_slice(&self.r.get(DATA).to_le_bytes());
                    }
                }
                self.done(asked, TRANSFER_DONE, FETCH)?;
            }
            Data::Out(buf) => {
                for block in buf.chunks_exact(SECTOR) {
                    self.done(asked, ROOM_TO_WRITE, PROGRAM)?;
                    for w in block.chunks_exact(4) {
                        self.r.set(DATA, u32::from_le_bytes([w[0], w[1], w[2], w[3]]));
                    }
                }
                self.done(asked, TRANSFER_DONE, PROGRAM)?;
            }
        }
        Ok(a)
    }

    /// The excuse holds where a transfer ends and not where it begins.
    fn excused_at(&self, index: u8) -> u32 {
        if matches!(index, 12 | 13) { self.excused } else { 0 }
    }

    /// Waits for one bit of the status and takes it away, so that the next one is a new one.
    fn done(&mut self, asked: Asked, bit: u32, ns: u64) -> Result<(), Error> {
        let end = (self.r.now() + ns).min(self.until);
        let mut nap = US;
        loop {
            let late = self.r.now() >= end;
            let status = self.status()?;
            // A transfer that is over is over, though the time for its data ran out just before.
            let errors = status & ERRORS & if status & TRANSFER_DONE != 0 { !DATA_LATE } else { !0 };
            if errors != 0 || (late && status & bit == 0) {
                return Err(self.failed(asked, status));
            }
            if status & bit != 0 {
                self.put(STATUS, bit);
                return Ok(());
            }
            self.r.pause(nap);
            nap = (nap * 2).min(50 * US);
        }
    }

    /// Frees the lines after an error. Whoever looks late can find it together with a good answer of the card that
    /// nobody has read, and the card says an error once.
    fn failed(&mut self, asked: Asked, status: u32) -> Error {
        let mut answer = 0;
        if matches!(asked.answer, Answer::Status | Answer::Busy) && status & (COMMAND_DONE | NO_ANSWER) == COMMAND_DONE {
            answer = self.r.get(ANSWER) & !self.excused_at(asked.index);
        }
        let _ = self.reset_lines();
        let said = Error::Card { index: asked.index, answer };
        if said.of_the_card() { said } else { Error::Command { index: asked.index, status } }
    }

    /// One after the other: QEMU up to 11.0.0 does nothing when it is asked for both at once, and says that it has. What
    /// they leave in the status is wiped before the next command.
    fn reset_lines(&mut self) -> Result<(), Error> {
        for line in [RESET_COMMAND, RESET_DATA] {
            let clock = self.r.get(CLOCK) & 0x00ff_ffff;
            self.put(CLOCK, clock | line);
            self.wait(CLOCK, line, 0, 100 * MS).map_err(|_| Error::Controller("it does not free its lines"))?;
        }
        Ok(())
    }

    /// The controller's status. That the card was taken out goes before all else that stands there, and is never
    /// wiped away, so nothing is asked any more: whatever would answer is another card, or the same one started anew.
    fn status(&mut self) -> Result<u32, Error> {
        let status = self.r.get(STATUS);
        if status & TAKEN_OUT != 0 {
            return Err(Error::Gone);
        }
        Ok(status)
    }

    fn wait(&mut self, at: u32, mask: u32, want: u32, ns: u64) -> Result<(), ()> {
        let end = self.r.now() + ns;
        loop {
            let late = self.r.now() >= end;
            if self.r.get(at) & mask == want {
                return Ok(());
            }
            if late {
                return Err(());
            }
            self.r.pause(US);
        }
    }

    fn put(&mut self, at: u32, value: u32) {
        self.r.set(at, value);
        if self.hz.0 <= SLOW {
            self.r.pause(APART);
        }
    }
}

/// The bus modes that a card names. Only those of a card at 3.3 V are good.
fn modes_in(modes: u16) -> Result<u16, Error> {
    if modes & !FAST_MODE == FIRST_MODE {
        Ok(modes)
    } else if modes & !FAST_MODE & !AT_1V8 == FIRST_MODE {
        Err(Error::Level { why: "the card's signals are still at 1.8 V, from whoever had it before: the bus modes that it names are", word: modes as u32 })
    } else {
        Err(Error::Level { why: "nobody knows at which voltage the card's signals are, for the bus modes that it names are no answer:", word: modes as u32 })
    }
}

fn state(answer: u32) -> u32 {
    answer >> 9 & 0xf
}

/// Bits of a 128-bit answer, numbered as the card's standard has them. The lowest eight, a checksum, are not there.
fn bits(a: &[u32; 4], high: u32, low: u32) -> u32 {
    let whole = a[0] as u128 | (a[1] as u128) << 32 | (a[2] as u128) << 64 | (a[3] as u128) << 96;
    (whole >> (low - 8)) as u32 & ((1u64 << (high - low + 1)) - 1) as u32
}

/// How far behind the start of the performance registers the switch for the cache is.
const CACHE_ENABLE: u32 = 260;

/// Where the card has its performance registers, out of the general information about its extensions: the function's
/// number << 18, and where in its space.
pub(crate) fn performance(info: &[u8; SECTOR]) -> Option<u32> {
    let half = |at: usize| info[at] as usize | (info[at + 1] as usize) << 8;
    let mut at = 16;
    for _ in 0..info[4] {
        if at < 16 || at + 48 > SECTOR {
            return None;
        }
        if half(at) == 2 && info[at + 42] != 0 {
            let found = (half(at + 44) | half(at + 46) << 16) as u32 & 0x3f_ffff;
            return ((found & 0x1_ffff) + CACHE_ENABLE <= 0x1_ffff).then_some(found);
        }
        at = half(at + 40);
    }
    None
}
