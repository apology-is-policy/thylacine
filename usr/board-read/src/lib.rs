//! The first program of a machine that only reads its card (docs/BOARD-STORAGE-DESIGN.md section 11, step 2). It starts the
//! Warden once, reads both partitions of a card that was made for this, and compares every byte with what has to be there.
//! No disk is written, nothing is started from the card, no login, no second try.
//!
//! What it read counts when the Warden has ended with 0: only then has the board's owner been asked once more behind the last
//! byte. Until then it says what it compared, and not that the card is good.
#![cfg_attr(not(test), no_std)]

extern crate alloc;

use core::fmt::Arguments;

#[cfg(test)]
mod tests;
/// The program that writes as well, on what this one has.
pub mod write;
/// The program that lets Stratum's server have the card, and writes files.
pub mod pool;

pub const SECOND: u64 = 1_000_000_000;
/// The Warden gives the owner and cardfs 10 s each to start, then 8 s to confirm the slot before publication.
pub const STARTING: u64 = 60 * SECOND;
/// The session, the sizes, and some 5 MB on a bus that may be slow.
pub const READING: u64 = 600 * SECOND;
/// The server's last answer, and the owner's.
pub const ENDING: u64 = 60 * SECOND;
/// Whoever had a part in the card ends with the Warden, whatever ended that. They get this many pauses, five seconds.
pub const OUTLIVING: u32 = 50;

pub const SECTOR: usize = 512;
/// What stands for a descriptor that is not open (EBADF). With -1 the kernel would look for a name among this machine's own files (T_WALK_OPEN_FROM_ROOT).
pub const SHUT: i64 = -9;
/// The partitions of the card, as its table numbers them.
pub const PARTS: [u32; 2] = [2, 3];
/// Fewer than this and the plan's reads would lie over each other.
pub const LEAST: u64 = 8192;
/// The errno of a disk that is not to be written.
const READ_ONLY: i64 = 30;
/// So many wrong places are told. All are counted.
const TOLD: u32 = 8;

/// What the card's maker (tools/board-read-card.py) put on it.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Card {
    pub salt: u64,
    /// How many sectors each partition has.
    pub sectors: [u64; 2],
}

impl Card {
    /// `salt=<16 hex digits> 2=<sectors> 3=<sectors>` and the end of the line, and nothing else.
    pub fn read(text: &[u8]) -> Option<Card> {
        let line = core::str::from_utf8(text).ok()?.strip_suffix('\n')?;
        let mut words = line.split(' ');
        let salt = words.next()?.strip_prefix("salt=")?;
        let mut number = |name| {
            let digits: &str = words.next()?.strip_prefix(name)?;
            let n: u64 = digits.parse().ok()?;
            (digits.bytes().all(|b| b.is_ascii_digit()) && (LEAST..=1 << 40).contains(&n)).then_some(n)
        };
        let sectors = [number("2=")?, number("3=")?];
        let plain = salt.len() == 16 && salt.bytes().all(|b| matches!(b, b'0'..=b'9' | b'a'..=b'f'));
        (plain && words.next().is_none()).then_some(Card { salt: u64::from_str_radix(salt, 16).ok()?, sectors })
    }

    /// Word `i` of a sector: no two sectors of the card are alike, and any of them can be made without the others.
    pub fn word(&self, which: usize, sector: u64, i: u64) -> u64 {
        mix(mix(mix(self.salt.wrapping_add(PARTS[which] as u64)).wrapping_add(sector)).wrapping_add(i))
    }

    fn byte(&self, which: usize, at: u64) -> u8 {
        self.word(which, at / SECTOR as u64, at % SECTOR as u64 / 8).to_le_bytes()[(at % 8) as usize]
    }

    /// The first byte of `got` that is not what lies at `at`.
    pub fn differs(&self, which: usize, at: u64, got: &[u8]) -> Option<usize> {
        (0..got.len()).find(|&i| got[i] != self.byte(which, at + i as u64))
    }

    /// The sector that `got` begins with, if it is one that a lost or a wrong bit of the address leads to.
    fn found(&self, which: usize, sector: u64, got: &[u8]) -> Option<(u32, u64)> {
        let near = (0..40).map(|b| sector ^ 1 << b).chain([sector, sector.wrapping_add(1), sector.wrapping_sub(1)]);
        let part = [which, 1 - which];
        let start = got.get(..SECTOR)?;
        near.flat_map(|s| part.map(|p| (p, s)))
            .find(|&(p, s)| s < self.sectors[p] && self.differs(p, s * SECTOR as u64, start).is_none())
            .map(|(p, s)| (PARTS[p], s))
    }
}

/// The last step of splitmix64, behind its increment.
fn mix(n: u64) -> u64 {
    let n = n.wrapping_add(0x9e37_79b9_7f4a_7c15);
    let n = (n ^ n >> 30).wrapping_mul(0xbf58_476d_1ce4_e5b9);
    let n = (n ^ n >> 27).wrapping_mul(0x94d0_49bb_1331_11eb);
    n ^ n >> 31
}

pub enum Seen {
    Runs,
    Ended(i32),
    /// The kernel does not say what became of it, or it was never started.
    Lost,
}

pub enum Heard {
    Nothing,
    Bytes(usize),
    End,
    Broken,
}

/// Who of those that have a part in the card lives.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Others {
    pub server: bool,
    pub owner: bool,
}

/// What the machine gives without a wait for any server.
pub trait World {
    /// 0 from a clock that cannot be read.
    fn now(&mut self) -> u64;
    /// A tenth of a second.
    fn pause(&mut self);
    fn say(&mut self, what: Arguments);
    /// Whether the Warden was started.
    fn start(&mut self) -> bool;
    fn look(&mut self) -> Seen;
    /// None: the kernel does not say.
    fn others(&mut self) -> Option<Others>;
    /// What the Warden has written, without waiting for it.
    fn hear(&mut self, into: &mut [u8]) -> Heard;
}

/// The session with the card's server. Each of these calls waits for what that one answers.
pub trait Session: World {
    /// The only one that the server takes in its life.
    fn attach(&mut self) -> bool;
    /// The errno of an open for writing, and 0 of one that worked.
    fn open_to_write(&mut self, which: usize) -> i64;
    /// Opened for reading: how many bytes it has.
    fn open(&mut self, which: usize) -> Option<u64>;
    /// How many bytes came, or an errno below 0.
    fn read(&mut self, which: usize, at: u64, into: &mut [u8]) -> i64;
    /// All of the session, which ends the server.
    fn close(&mut self);
}

/// The one clock of the whole run, and up to when the present part of it may take. It is looked at behind every call that may
/// block and before anything is accepted: what comes late is no answer, and a clock that was wrong once is never believed again.
struct Until {
    end: u64,
    before: u64,
}

impl Until {
    fn new(w: &mut impl World, long: u64) -> Result<Until, &'static str> {
        let before = w.now();
        let end = before.checked_add(long).filter(|_| before != 0).ok_or("the clock cannot be read")?;
        Ok(Until { end, before })
    }

    /// The next part begins, if the one before it is over in time.
    fn next(&mut self, w: &mut impl World, long: u64) -> Result<(), &'static str> {
        self.look(w)?;
        self.end = self.before.saturating_add(long);
        Ok(())
    }

    /// Whether there is time left. Between two looks the kernel was called, so a clock that shows the same time stands.
    fn look(&mut self, w: &mut impl World) -> Result<(), &'static str> {
        let now = w.now();
        if now < self.before {
            return Err("the clock goes back");
        }
        if now == self.before {
            return Err("the clock stands still");
        }
        self.before = now;
        if now < self.end { Ok(()) } else { Err("it takes too long") }
    }

    fn pause(&mut self, w: &mut impl World) -> Result<(), &'static str> {
        w.pause();
        self.look(w)
    }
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

/// The places that are read in a partition of `sectors`: where, and how much is asked for.
/// tools/board-read-card.py has the same list, for it writes these sectors and no others.
pub fn plan(card: &Card, which: usize, mut each: impl FnMut(u64, usize) -> Option<()>) -> Option<()> {
    let (n, s) = (card.sectors[which], SECTOR as u64);
    let (end, middle) = (n * s, n / 2 * s);
    for (at, len) in [
        (0, 4096),
        (end - 4096, 4096),
        // Past the end there is nothing.
        (end - 100, 4096),
        (end, 4096),
        // Across the middle, and across the borders of sectors.
        (middle - 2048, 4096),
        (middle - 1, 2),
        (511, 1),
        (511, 2),
        (100, 1000),
        (7 * s + 13, 3 * SECTOR + 77),
        // A long run.
        (2051 * s, 1 << 20),
    ] {
        each(at, len)?;
    }
    // A bit of the address that is lost shows in the sector that has this bit alone, or all below it.
    for b in (0..64).take_while(|&b| 1 << b < n) {
        each((1 << b) * s, SECTOR)?;
        each(((1 << b) - 1) * s, SECTOR)?;
    }
    for i in 0..64 {
        each(card.word(which, u64::MAX, i) % n * s, SECTOR)?;
    }
    each(0, 4096)
}

/// `room` is what one read asks for at the most.
pub fn once(card: Option<Card>, room: &mut [u8], w: &mut impl Session) -> bool {
    w.say(format_args!("this machine runs from memory. The Warden is started once, the card is read and never written."));
    let mut seen = Watched { served: None, left: None };
    let good = match card {
        Some(card) => all(&card, room, w, &mut seen),
        None => {
            w.say(format_args!("the image does not say what is on the card."));
            None
        }
    };
    match good {
        Some(bytes) => {
            w.say(format_args!("{bytes} bytes were compared, at both ends, the middle and places in between, and not the rest of the two partitions."));
            w.say(format_args!("whether the card needed help for that stands above, in the last line that begins with cardfs: and nowhere else. Without that line nobody knows."));
            w.say(format_args!("THE CARD READS RIGHT."))
        }
        None => w.say(format_args!("the comparison is VOID. It says nothing of the card.")),
    }
    alone(seen, w);
    // The Warden may still run, and print: so nothing is said about what comes.
    w.say(format_args!("RAM diagnostic only. Nothing was started from the card. No login or retry."));
    good.is_some()
}

/// What was seen of the others.
struct Watched {
    /// While the card was served. A look that did not find the server then proves nothing later.
    served: Option<Others>,
    /// Who was left before the session was closed, when the Warden had ended by then.
    left: Option<Left>,
}

enum Left {
    Nobody,
    Somebody,
    Unknown,
    /// The Warden runs, so they may too.
    Watched,
}

/// Who is left without a Warden. That one has five seconds to end, and then the others have as long. The clock may be what was wrong, so
/// the pauses are counted.
fn left(w: &mut impl World) -> Left {
    let mut pauses = 0;
    while matches!(w.look(), Seen::Runs) {
        if pauses == OUTLIVING {
            return Left::Watched;
        }
        pauses += 1;
        w.pause();
    }
    for _ in 0..OUTLIVING {
        match w.others() {
            None => return Left::Unknown,
            Some(Others { server: false, owner: false }) => return Left::Nobody,
            Some(_) => w.pause(),
        }
    }
    Left::Somebody
}

/// Nobody may have the slot whom no Warden watches (section 12). It says nothing of the card, so it comes behind the verdict.
fn alone(seen: Watched, w: &mut impl World) {
    let (left, open) = match seen.left {
        Some(left) => (left, " That was seen before the session was closed."),
        None => (left(w), ""),
    };
    let what = match (left, seen.served) {
        (Left::Watched, _) => return w.say(format_args!("the Warden still runs.")),
        (Left::Nobody, None) => return w.say(format_args!("neither the card's server nor the slot's owner is seen. No card was served, so nothing shows that they would be.")),
        (Left::Somebody, _) => "THE CARD'S SERVER OR THE SLOT'S OWNER RAN ON WITHOUT A WARDEN.",
        (Left::Nobody, Some(Others { server: true, owner: true })) => "neither the card's server nor the slot's owner runs. Both did while the card was served.",
        (Left::Nobody, Some(Others { server: true, owner: false })) => "the card's server does not run any more. No owner of the slot was seen, then or now.",
        (Left::Nobody, Some(_)) | (Left::Unknown, _) => return w.say(format_args!("nobody can say whether the card's server still runs.")),
    };
    w.say(format_args!("{what}{open}"))
}

fn all(card: &Card, room: &mut [u8], w: &mut impl Session, seen: &mut Watched) -> Option<u64> {
    let mut until = timely!(w, Until::new(w, STARTING));
    if !w.start() {
        void!(w, "the Warden cannot be started.");
    }
    hears(&THERE, true, &mut until, w)?;
    timely!(w, until.next(w, READING));
    let read = (|| {
        if !w.attach() {
            void!(w, "the card's server cannot be reached.");
        }
        seen.served = Some(w.others().unwrap_or(Others { server: false, owner: false }));
        timely!(w, until.look(w));
        sizes(card, &mut until, w)?;
        compare(card, room, &mut until, w)
    })();
    ends(read, seen, &mut until, w)
}

/// The session is closed, and what was found counts when the Warden ends well behind that.
fn ends<T>(read: Option<T>, seen: &mut Watched, until: &mut Until, w: &mut impl Session) -> Option<T> {
    // The close ends the server, so whoever is to have ended by itself is looked for before. When the reading went wrong, the Warden
    // may be about to end, and its end may be seen a moment later than the server's.
    let kept = matches!(w.look(), Seen::Runs);
    if read.is_none() || !kept {
        seen.left = Some(left(w)).filter(|left| !matches!(left, Left::Watched));
    }
    w.close();
    let found = read?;
    if !kept {
        void!(w, "the Warden has ended before the session was closed.");
    }
    timely!(w, until.next(w, ENDING));
    loop {
        match w.look() {
            Seen::Ended(0) => {
                timely!(w, until.look(w));
                return Some(found);
            }
            Seen::Ended(n) => void!(w, "the Warden has ended with {n}."),
            Seen::Lost => void!(w, "nobody can say how the Warden ended."),
            Seen::Runs => timely!(w, until.pause(w)),
        }
    }
}

/// A line of the Warden's, and what is said when it does not come: an end instead, another line, no Warden.
struct Word {
    line: &'static [u8],
    none: &'static str,
    other: &'static str,
    gone: &'static str,
}

const THERE: Word = Word {
    line: b"STAYING\n",
    none: "the Warden has no card for us.",
    other: "the Warden says something else than that there is a card.",
    gone: "the Warden has ended before the card was read.",
};

/// The whole line and nothing else, the end of the Warden's output behind it if `end`, and a Warden that is still there.
fn hears(word: &Word, end: bool, until: &mut Until, w: &mut impl World) -> Option<()> {
    let mut wanted = word.line;
    loop {
        let mut said = [0; 16];
        let over = match w.hear(&mut said) {
            Heard::Nothing => false,
            Heard::Bytes(n) if n > 0 && n <= wanted.len() && said[..n] == wanted[..n] => {
                wanted = &wanted[n..];
                wanted.is_empty() && !end
            }
            Heard::End if wanted.is_empty() && end => true,
            Heard::End => void!(w, "{}", word.none),
            _ => void!(w, "{}", word.other),
        };
        match w.look() {
            Seen::Runs if over => return Some(()),
            Seen::Runs => timely!(w, until.pause(w)),
            _ => void!(w, "{}", word.gone),
        }
    }
}

fn sizes(card: &Card, until: &mut Until, w: &mut impl Session) -> Option<()> {
    for (which, part) in PARTS.iter().enumerate() {
        let e = w.open_to_write(which);
        timely!(w, until.look(w));
        if e != READ_ONLY {
            void!(w, "partition {part} opened for writing has to answer {READ_ONLY}, and answers {e}.");
        }
        let (has, wanted) = (w.open(which), card.sectors[which] * SECTOR as u64);
        timely!(w, until.look(w));
        if has != Some(wanted) {
            void!(w, "partition {part} has {has:?} bytes, and should have {wanted}.");
        }
    }
    Some(())
}

/// How many bytes were compared, if none was wrong.
fn compare(card: &Card, room: &mut [u8], until: &mut Until, w: &mut impl Session) -> Option<u64> {
    let (mut places, mut bytes, mut wrong) = (0u32, 0u64, 0u32);
    for (which, part) in PARTS.iter().enumerate() {
        let size = card.sectors[which] * SECTOR as u64;
        let mut unproven = true;
        plan(card, which, |place, asked| {
            let there = (size - place).min(asked as u64);
            let mut done = 0;
            // Each read asks for all that is wanted, so one past the end shows whether the end is kept.
            while done < asked as u64 {
                let at = place + done;
                let want = room.len().min((asked as u64 - done) as usize);
                let n = w.read(which, at, &mut room[..want]);
                timely!(w, until.look(w));
                // Without it nobody asks the board's owner any more, and the card's server does not know.
                let Seen::Runs = w.look() else { void!(w, "the Warden has ended while the card was read.") };
                if n < 0 || n as usize > want || n as u64 > there - done {
                    void!(w, "partition {part}, byte {at}: {want} bytes asked for, answer {n}.");
                }
                if n == 0 {
                    break;
                }
                let got = &room[..n as usize];
                if let Some(i) = card.differs(which, at, got) {
                    wrong += 1;
                    if wrong <= TOLD {
                        w.say(format_args!("partition {part}, byte {}: it is not what was written there.", at + i as u64));
                        if at % SECTOR as u64 == 0 {
                            if let Some((p, s)) = card.found(which, at / SECTOR as u64, got) {
                                w.say(format_args!("sector {} was asked for, and sector {s} of partition {p} came.", at / SECTOR as u64));
                            }
                        }
                    }
                }
                // The comparison itself: it has to see another partition's bytes, and one bit of the last byte.
                if unproven && wrong == 0 && n as usize >= SECTOR {
                    unproven = false;
                    let (last, got) = (n as usize - 1, &mut room[..n as usize]);
                    let other = card.differs(1 - which, at, got).is_some();
                    got[last] ^= 1;
                    if !other || card.differs(which, at, got) != Some(last) {
                        void!(w, "a wrong byte is not seen: this comparison is worth nothing.");
                    }
                }
                done += n as u64;
            }
            if done != there {
                void!(w, "partition {part}, byte {}: the disk ends, and should have {there} bytes from {place}.", place + done);
            }
            places += 1;
            bytes += done;
            Some(())
        })?;
        if unproven && wrong == 0 {
            void!(w, "partition {part}: no read was long enough to try the comparison on.");
        }
        w.say(format_args!("partition {part} is through: {places} places, {bytes} bytes so far, {wrong} wrong reads."));
    }
    (wrong == 0).then_some(bytes)
}
