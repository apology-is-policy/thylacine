//! The first program of a machine that writes known bytes to known places of a card that may be lost, and reads them back
//! (docs/BOARD-STORAGE-DESIGN.md section 13). No pool, no login, nothing started from the card, no second try.
//!
//! All that it writes is one list in one order, and what a place has to hold follows from the list and from how far it is. Before
//! the first write everything is read and compared, the slot has been good for half a minute, the card's server says that nothing
//! had to be repeated, and the Warden has asked the slot's owner anew. Whether the bytes stay without power, only the Mac can say.

use crate::{alone, ends, hears, mix, Card, Heard, Others, Seen, Session, Until, Watched, Word, World, LEAST, PARTS, READING, READ_ONLY, SECOND, SECTOR, STARTING, THERE};

#[cfg(test)]
mod tests;

/// So long the card is read before anything is written, from the Warden's word that it is there.
pub const STANDING: u64 = 30 * SECOND;
/// Two answers of the owner, eight seconds each at the most: one may be under way when the Warden is asked. Two more for the pipes.
pub const LEAVE: u64 = 18 * SECOND;
/// One message to the card's server takes no more (`MOST` of usr/cardfs/src/lib.rs). The kernel cuts a longer call there, and then its answer
/// would be about two requests, of which the first may be good.
pub const CHUNK: usize = 31 * 4096;
/// Sectors on each side of a place that have to stay.
pub const BESIDE: u64 = 8;
const MAY: Word = Word {
    line: b"WRITE\n",
    none: "the Warden gives no leave to write.",
    other: "the Warden says something else than a leave to write.",
    gone: "the Warden has ended in place of a leave to write.",
};
/// Partition 3, as PARTS has it.
const POOL: usize = 1;
const S: u64 = SECTOR as u64;

/// What the card's maker (tools/board-write-card.py) says of it.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Plan {
    /// The old bytes, and the sizes.
    pub card: Card,
    /// Of the new ones.
    pub new: u64,
}

impl Plan {
    /// `new=<16 hex digits> ` and the line that a reader gets, with numbers as a partition table has them and the tool writes them.
    pub fn read(text: &[u8]) -> Option<Plan> {
        let (new, card) = text.strip_prefix(b"new=")?.split_at_checked(16)?;
        let plain = new.iter().all(|b| matches!(b, b'0'..=b'9' | b'a'..=b'f'));
        let new = u64::from_str_radix(core::str::from_utf8(new).ok()?, 16).ok()?;
        let text = card.strip_prefix(b" ")?;
        let card = Card::read(text)?;
        let numbers = !text.windows(4).any(|w| matches!(w, b" 2=0" | b" 3=0")) && card.sectors.iter().all(|n| n >> 32 == 0) && card.sectors.iter().sum::<u64>() >> 32 == 0;
        (plain && numbers && new != card.salt).then_some(Plan { card, new })
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Place {
    pub at: u64,
    pub len: u64,
}

const ONCE: usize = 9;
const SCATTERED: usize = 64;
const AGAIN: usize = 4;
/// The table of a card counts its sectors in 32 bits.
const MOST: usize = ONCE + 33 + SCATTERED + AGAIN;

/// Every write there is, in the order in which they go out. tools/board-write-card.py has the same list, made there anew.
pub struct List {
    plan: Plan,
    end: u64,
    places: [Place; MOST],
    n: usize,
}

impl List {
    pub fn new(plan: Plan) -> List {
        let n = plan.card.sectors[POOL];
        let (end, middle) = (n * S, n / 2 * S);
        let mut l = List { plan, end, places: [Place { at: 0, len: 0 }; MOST], n: 0 };
        let scattered = |i| l.plan.word(u64::MAX, u64::MAX, i) % n * S;
        let again = scattered(0);
        for (at, len) in [
            (0, 4096),
            (end - 4096, 4096),
            // It begins at no multiple of a page, and each call takes a part of it.
            (2051 * S, 1 << 20),
            // From here on parts of sectors: the rest of each stays as it was.
            (100, 1000),
            (511, 2),
            (7 * S + 13, 3 * S + 77),
            (middle - 2048, 4096),
            (middle - 1, 2),
            (end - 100, 100),
        ]
        .into_iter()
        // A bit of the address that is lost.
        .chain((0..33).take_while(|&b| 1 << b < n).map(|b| ((1 << b) * S, S)))
        .chain((0..SCATTERED as u64).map(scattered).map(|at| (at, S)))
        // Places that were written before.
        .chain([(0, 4096), (end - S, S), (again, S), (2051 * S + 100_000, 200_000)])
        {
            l.places[l.n] = Place { at, len };
            l.n += 1;
        }
        l
    }

    pub fn all(&self) -> &[Place] {
        &self.places[..self.n]
    }

    /// What the sector holds when the first `done` writes are on the card.
    pub fn sector(&self, sector: u64, done: usize) -> [u8; SECTOR] {
        let mut b = bytes(|i| self.plan.card.word(POOL, sector, i));
        for (k, p) in self.all()[..done].iter().enumerate() {
            let (from, to) = (p.at.max(sector * S), (p.at + p.len).min((sector + 1) * S));
            if from < to {
                let part = (from - sector * S) as usize..(to - sector * S) as usize;
                b[part.clone()].copy_from_slice(&self.payload(sector, k)[part]);
            }
        }
        b
    }

    /// Whether each write shows in each of its sectors: none leaves one as it was at some time before. One byte alone may do that, and then
    /// neither this program nor the Mac could say whether the write was there.
    fn tells(&self) -> bool {
        self.all().iter().enumerate().all(|(k, p)| {
            (p.at / S..(p.at + p.len).div_ceil(S)).all(|s| {
                let changes = |p: &Place| p.at < (s + 1) * S && p.at + p.len > s * S;
                let now = self.sector(s, k + 1);
                (0..=k).filter(|&done| done == 0 || changes(&self.all()[done - 1])).all(|done| self.sector(s, done) != now)
            })
        })
    }

    /// What write `k` has for a sector of which it writes something.
    fn payload(&self, sector: u64, k: usize) -> [u8; SECTOR] {
        bytes(|i| self.plan.word(k as u64, sector, i))
    }

    /// The bytes that write `k` has for this place, which lies within its own.
    fn fill(&self, k: usize, at: u64, into: &mut [u8]) {
        each_sector(at, into, |sector, from, part| part.copy_from_slice(&self.payload(sector, k)[from..from + part.len()]));
    }

    /// The first byte of `got` that is not what lies at `at` behind the first `done` writes.
    fn differs(&self, at: u64, got: &mut [u8], done: usize) -> Option<u64> {
        let mut wrong = None;
        each_sector(at, got, |sector, from, part| {
            if wrong.is_none() {
                let b = self.sector(sector, done);
                wrong = (0..part.len()).find(|&i| part[i] != b[from + i]).map(|i| sector * S + (from + i) as u64);
            }
        });
        wrong
    }

    /// A place and the sectors beside it, within the partition.
    fn around(&self, p: Place) -> Place {
        let first = (p.at / S).saturating_sub(BESIDE) * S;
        Place { at: first, len: ((p.at + p.len).div_ceil(S) + BESIDE).saturating_mul(S).min(self.end) - first }
    }
}

impl Plan {
    fn word(&self, write: u64, sector: u64, i: u64) -> u64 {
        mix(mix(mix(mix(self.new.wrapping_add(PARTS[POOL] as u64)).wrapping_add(write)).wrapping_add(sector)).wrapping_add(i))
    }
}

fn bytes(word: impl Fn(u64) -> u64) -> [u8; SECTOR] {
    let mut b = [0; SECTOR];
    for (i, w) in b.chunks_exact_mut(8).enumerate() {
        w.copy_from_slice(&word(i as u64).to_le_bytes());
    }
    b
}

/// Each sector of a place: its number, where in it the place goes on, and those bytes of the place.
fn each_sector(at: u64, mut rest: &mut [u8], mut each: impl FnMut(u64, usize, &mut [u8])) {
    let mut at = at;
    while !rest.is_empty() {
        let from = (at % S) as usize;
        let (part, behind) = rest.split_at_mut(rest.len().min(SECTOR - from));
        each(at / S, from, part);
        (at, rest) = (at + part.len() as u64, behind);
    }
}

#[derive(Debug, PartialEq, Eq)]
pub enum No {
    /// It is not the next one of the list. Nobody was asked to write it.
    Refused,
    /// What came back in place of its length.
    Failed(i64),
}

/// How far the list is. All that is written goes through `put`.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Way {
    pub write: usize,
    /// Of this one, so many bytes.
    pub done: u64,
}

impl Way {
    /// The next piece, or None behind the last one.
    pub fn next(&self, list: &List) -> Option<Place> {
        let p = list.all().get(self.write)?;
        Some(Place { at: p.at + self.done, len: (p.len - self.done).min(CHUNK as u64) })
    }

    /// Writes these bytes if they are the very next ones: the number of the write, the place, the length and every byte. What a short answer
    /// says was taken counts, and it is an end all the same.
    pub fn put(&mut self, list: &List, write: usize, at: u64, bytes: &mut [u8], sink: impl FnOnce(u64, &[u8]) -> i64) -> Result<(), No> {
        let next = self.next(list).ok_or(No::Refused)?;
        let mut same = (write, at, bytes.len() as u64) == (self.write, next.at, next.len);
        if same {
            each_sector(at, bytes, |sector, from, part| same &= list.payload(sector, write)[from..from + part.len()] == *part);
        }
        if !same {
            return Err(No::Refused);
        }
        match sink(at, bytes) {
            n if n == bytes.len() as i64 => {}
            n => {
                self.done += u64::try_from(n).ok().filter(|&n| n < next.len).unwrap_or(0);
                return Err(No::Failed(n));
            }
        }
        self.done += next.len;
        if self.done == list.all()[self.write].len {
            *self = Way { write: self.write + 1, done: 0 };
        }
        Ok(())
    }
}

/// What goes between the Warden and a program that writes.
pub trait Leave: World {
    /// One question: whether something may be written now.
    fn ask(&mut self) -> bool;
    /// The pipe that ends with the card's server stands, and nothing came out of it.
    fn quiet(&mut self) -> bool;
}

/// What this program can do beside reading.
pub trait Hand: Session + Leave {
    /// Partition 3 anew, for reading and writing in place of reading alone: how many bytes it has.
    fn open_both(&mut self) -> Option<u64>;
    /// How many bytes were taken, or an errno below 0.
    fn write(&mut self, at: u64, bytes: &[u8]) -> i64;
    /// 0, or an errno below 0.
    fn settle(&mut self) -> i64;
    /// What the card's server says of the card, opened anew and read to its end.
    fn health<'a>(&mut self, into: &'a mut [u8]) -> Option<&'a [u8]>;
}

macro_rules! void {
    ($w:expr, $($what:tt)*) => {{
        $w.say(format_args!($($what)*));
        return None;
    }};
}

macro_rules! timely {
    ($w:expr, $asked:expr) => {
        match $asked {
            Ok(it) => it,
            Err(why) => void!($w, "{why}."),
        }
    };
}

/// `room` is for two pieces of a write: one that is read, and one that goes out.
pub fn once(plan: Option<Plan>, room: &mut [u8], w: &mut impl Hand) -> bool {
    w.say(format_args!("this machine runs from memory. The Warden is started once. Partition 3 of the card is written, at the places of one list, and read back."));
    let (mut seen, mut far) = (Watched { served: None, left: None }, None);
    let good = match plan.map(List::new) {
        Some(list) => all(&list, room, w, &mut seen, &mut far),
        None => {
            w.say(format_args!("the image does not say what is on the card."));
            None
        }
    };
    match (good, far) {
        (Some(()), _) => {
            w.say(format_args!("whether the card needed help stands above, in the last line that begins with cardfs: and nowhere else. Without that line nobody knows."));
            w.say(format_args!("THE CARD GIVES BACK WHAT WAS WRITTEN. Whether it stays without power is for the Mac to say."))
        }
        (None, None) => w.say(format_args!("NOTHING WAS WRITTEN. This says nothing of the card.")),
        // The Mac's judge takes these three numbers.
        (None, Some(far)) => w.say(format_args!("THE TEST ENDED EARLY, AND SOMETHING WAS WRITTEN: {far} The Mac says what is there.")),
    }
    alone(seen, w);
    w.say(format_args!("RAM diagnostic only. Nothing was started from the card. No login or retry."));
    good.is_some()
}

/// What the card has been asked to write: all up to here was answered, and behind it so many bytes were asked for and not answered.
#[derive(Clone, Copy)]
struct Far {
    way: Way,
    out: usize,
}

impl core::fmt::Display for Far {
    fn fmt(&self, f: &mut core::fmt::Formatter) -> core::fmt::Result {
        write!(f, "{} write(s) were answered, then {} bytes of the next one, and {} more were asked for.", self.way.write, self.way.done, self.out)
    }
}

/// The monitor's text is painted ten times a second, and a machine that stands leaves nothing but that. So the card is asked for nothing that a
/// line names before the line has been there for so many pauses, of a tenth of a second each: or a film would be some calls behind the card.
const SHOWN: u32 = 3;

pub(crate) fn shown(w: &mut impl World) {
    for _ in 0..SHOWN {
        w.pause();
    }
}

fn all(list: &List, room: &mut [u8], w: &mut impl Hand, seen: &mut Watched, far: &mut Option<Far>) -> Option<()> {
    if !list.tells() {
        void!(w, "two writes of this image's plan leave the same bytes. It is no plan.");
    }
    let mut until = timely!(w, Until::new(w, STARTING));
    if !w.start() {
        void!(w, "the Warden cannot be started.");
    }
    // Its output stays open: the leave comes on it.
    hears(&THERE, false, &mut until, w)?;
    timely!(w, until.next(w, READING));
    // Behind that look: `hears` comes back without one, and what the start took is no time that the slot has stood.
    let there = until.before;
    let done = (|| {
        if !w.attach() {
            void!(w, "the card's server cannot be reached.");
        }
        seen.served = Some(w.others().unwrap_or(Others { server: false, owner: false }));
        timely!(w, until.look(w));
        files(list, &mut until, w)?;
        let (read, out) = room.split_at_mut(room.len() / 2);
        let Some(refused) = (out.len() >= CHUNK).then(|| refuses(list, out)).flatten() else {
            void!(w, "what must not be written is not refused: this program is worth nothing.");
        };
        w.say(format_args!("{refused} writes that are not the next one of the list were asked for and refused."));
        let mut times = 0;
        while times == 0 || until.before - there < STANDING {
            everything(list, 0, read, &mut until, w)?;
            times += 1;
        }
        w.say(format_args!("the old bytes are all there, beside the places too, read {times} time(s) in {} s.", (until.before - there) / SECOND));
        clean(&mut until, w)?;
        leave(&mut until, w)?;
        timely!(w, until.next(w, READING));
        // Only now is there a file that can be written. The card is not asked for that.
        size(list, POOL, Hand::open_both, &mut until, w)?;
        writes(list, read, out, far, &mut until, w)?;
        // Before anything else is asked of the card: with the last call's own line as the film's last one, a card that lost that call would be good.
        w.say(format_args!("all {} writes were answered. Now the flush, and everything is read again.", list.n));
        shown(w);
        stands(&mut until, w)?;
        let n = w.settle();
        timely!(w, until.next(w, READING));
        if n != 0 {
            void!(w, "the flush behind the writes answers {n}.");
        }
        everything(list, list.n, read, &mut until, w)?;
        w.say(format_args!("all {} writes were answered and are read back right, with what lies beside them.", list.n));
        Some(())
    })();
    // Who is left is waited for, and the close asks the server for something. A machine that stands in there never comes to the verdict.
    if let (None, Some(far)) = (done, *far) {
        w.say(format_args!("so far: {far}"));
        shown(w);
    }
    ends(done, seen, &mut until, w)
}

fn files(list: &List, until: &mut Until, w: &mut impl Hand) -> Option<()> {
    let e = w.open_to_write(0);
    timely!(w, until.look(w));
    if e != READ_ONLY {
        void!(w, "partition 2 opened for writing has to answer {READ_ONLY}, and answers {e}.");
    }
    for which in 0..PARTS.len() {
        size(list, which, |w| w.open(which), until, w)?;
    }
    Some(())
}

fn size<W: Hand>(list: &List, which: usize, open: impl FnOnce(&mut W) -> Option<u64>, until: &mut Until, w: &mut W) -> Option<()> {
    let (has, wanted) = (open(w), list.plan.card.sectors[which] * S);
    timely!(w, until.look(w));
    if has != Some(wanted) {
        void!(w, "partition {} has {has:?} bytes, and should have {wanted}.", PARTS[which]);
    }
    Some(())
}

/// `put` is asked for what it must refuse, over a sink that only counts, and for the right piece as well. How many it refused, if it is good.
fn refuses(list: &List, out: &mut [u8]) -> Option<usize> {
    let mut way = Way::default();
    let first = list.all()[0];
    let out = &mut out[..first.len as usize];
    list.fill(0, first.at, out);
    let mut asked = 0;
    let mut tried = |way: &mut Way, write, at, bytes: &mut [u8]| {
        way.put(list, write, at, bytes, |_, b| {
            asked += 1;
            b.len() as i64
        })
    };
    let wrong = [tried(&mut way, 0, first.at + S, out), tried(&mut way, 1, first.at, out), tried(&mut way, 0, first.at, &mut out[..SECTOR]), {
        out[SECTOR] ^= 1;
        let r = tried(&mut way, 0, first.at, out);
        out[SECTOR] ^= 1;
        r
    }];
    let still = way == Way::default();
    let right = tried(&mut way, 0, first.at, out);
    let twice = tried(&mut way, 0, first.at, out);
    let refused = wrong.iter().chain([&twice]).filter(|r| **r == Err(No::Refused)).count();
    (still && right == Ok(()) && refused == 5 && asked == 1).then_some(refused)
}

/// All places with what is beside them, as they have to be behind `done` writes.
fn everything(list: &List, done: usize, room: &mut [u8], until: &mut Until, w: &mut impl Hand) -> Option<()> {
    for p in list.all() {
        compare(list, list.around(*p), done, room, until, w)?;
    }
    Some(())
}

fn compare(list: &List, p: Place, done: usize, room: &mut [u8], until: &mut Until, w: &mut impl Hand) -> Option<()> {
    let mut far = 0;
    while far < p.len {
        let at = p.at + far;
        let want = room.len().min(CHUNK).min((p.len - far) as usize);
        let n = w.read(POOL, at, &mut room[..want]);
        stands(until, w)?;
        if n <= 0 || n as usize > want {
            void!(w, "partition 3, byte {at}: {want} bytes asked for, answer {n}.");
        }
        let got = &mut room[..n as usize];
        if let Some(b) = list.differs(at, got, done) {
            void!(w, "partition 3, byte {b}: it is not what has to be there behind {done} write(s).");
        }
        far += n as u64;
    }
    Some(())
}

/// Looked at behind each request: the time, the Warden, and the pipe that ends with the card's server.
fn stands(until: &mut Until, w: &mut impl Leave) -> Option<()> {
    timely!(w, until.look(w));
    if !matches!(w.look(), Seen::Runs) {
        void!(w, "the Warden has ended.");
    }
    if !w.quiet() {
        void!(w, "the card's server has ended.");
    }
    Some(())
}

/// No request had to be repeated or failed, and the card runs at its best, on four lines, and at one of the two rates of the pool's contract.
pub(crate) fn healthy(said: &[u8]) -> bool {
    matches!(said, b"repeated=0 failed=0 held-back=0 khz=25000 lines=4\n" | b"repeated=0 failed=0 held-back=0 khz=50000 lines=4\n")
}

/// The card's server says that no request had to be repeated or failed, that the card runs at its best, on four lines, and at one of the
/// two rates that the pool's contract has.
fn clean(until: &mut Until, w: &mut impl Hand) -> Option<()> {
    let mut text = [0; 128];
    let said = w.health(&mut text);
    let good = said.is_some_and(healthy);
    match said.map(|t| core::str::from_utf8(t).unwrap_or("?").trim_end()) {
        Some(said) => w.say(format_args!("the card's server says: {said}")),
        None => w.say(format_args!("the card's server does not say how the card has done.")),
    }
    stands(until, w)?;
    if !good {
        void!(w, "that is no card to write to.");
    }
    Some(())
}

/// The Warden asks the slot's owner anew, and what it says to that is the leave.
pub(crate) fn leave(until: &mut Until, w: &mut impl Leave) -> Option<()> {
    // Whatever is there already is no answer to this question.
    match w.hear(&mut [0; 16]) {
        Heard::Nothing => {}
        Heard::End => void!(w, "{}", MAY.none),
        _ => void!(w, "{}", MAY.other),
    }
    timely!(w, until.next(w, LEAVE));
    if !w.ask() {
        void!(w, "the Warden cannot be asked.");
    }
    hears(&MAY, true, until, w)?;
    stands(until, w)?;
    w.say(format_args!("the Warden gives leave to write."));
    Some(())
}

fn writes(list: &List, read: &mut [u8], out: &mut [u8], far: &mut Option<Far>, until: &mut Until, w: &mut impl Hand) -> Option<()> {
    let mut way = Way::default();
    while let Some(next) = way.next(list) {
        let k = way.write;
        // For each call, and before its place is looked at too: where nothing comes behind this line, all that went before it was answered, and
        // the Mac holds the card to that.
        w.say(format_args!("write {} of {} from its byte {}: {} bytes at byte {}.", k + 1, list.n, way.done, next.len, next.at));
        shown(w);
        if way.done == 0 {
            let p = list.all()[k];
            // What is there now: a write before this one that did nothing would be covered by it. Not before the first one: everything was
            // read, and behind `health` and the leave nothing may ask the card for more before something is written.
            if k > 0 {
                stands(until, w)?;
                compare(list, p, k, read, until, w)?;
            }
        }
        let bytes = &mut out[..next.len as usize];
        list.fill(k, next.at, bytes);
        stands(until, w)?;
        let before = way;
        let r = way.put(list, k, next.at, bytes, |at, b| w.write(at, b));
        if r == Err(No::Refused) {
            void!(w, "write {}, byte {}: this program refuses it.", k + 1, next.at);
        }
        // What was not answered of this call was asked for.
        let took = if way.write == k { way.done - before.done } else { next.len };
        *far = Some(Far { way, out: (next.len - took) as usize });
        if let Err(No::Failed(n)) = r {
            void!(w, "write {}, byte {}: {} bytes, answer {n}.", k + 1, next.at, next.len);
        }
        stands(until, w)?;
    }
    Some(())
}

const _: () = assert!(LEAST > 2051 + (1 << 20) / S + BESIDE);
