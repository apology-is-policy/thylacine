use super::*;
use std::{collections::VecDeque, fs::File, os::unix::fs::FileExt, string::String, vec, vec::Vec};

const CARD: Card = Card { salt: 0x0123_4567_89ab_cdef, sectors: [LEAST + 5, 3 << 20] };

/// A machine whose card is right, and one thing that is not.
struct Made {
    card: Card,
    /// A file that is a card, and where the two partitions begin in it.
    file: Option<(File, [u64; 2])>,
    now: u64,
    stands: bool,
    /// What look number so and so at the clock shows instead, once.
    shows: Option<(usize, fn(u64) -> u64)>,
    looks: usize,
    hears: usize,
    waits: usize,
    pause: u64,
    starts: bool,
    /// What the Warden says, a piece for each look. None is the end.
    says: VecDeque<Option<&'static [u8]>>,
    /// It ends by itself so long after its start, or behind the close.
    dies: Option<u64>,
    lingers: u64,
    with: Option<i32>,
    /// Who else lives, by how often that was asked behind its end, and 0 for while the card is served.
    others: fn(usize) -> Option<Others>,
    /// The server ends with the session alone, whatever became of the Warden.
    unkept: bool,
    over: bool,
    asked: usize,
    serves: bool,
    to_write: i64,
    sizes: [u64; 2],
    /// Which sector lies where one is asked for.
    maps: fn(usize, u64) -> (usize, u64),
    /// How many bytes of an answer come at the most, and what a read takes.
    piece: usize,
    takes: u64,
    /// What one call takes more: the name that the log has for it, or the number of a read, a hear or a look at the Warden.
    slow: Option<(&'static str, usize, u64)>,
    spoils: fn(usize, u64, &mut [u8]),
    /// The answer of read number so and so.
    fails: Option<(usize, i64)>,
    began: u64,
    closed: Option<u64>,
    /// How often the Warden was looked at before the close.
    before: usize,
    reads: Vec<(usize, u64, usize)>,
    log: Vec<&'static str>,
    said: Vec<String>,
}

fn made() -> Made {
    Made {
        card: CARD,
        file: None,
        now: 7 * SECOND,
        stands: false,
        shows: None,
        looks: 0,
        hears: 0,
        waits: 0,
        pause: SECOND / 10,
        starts: true,
        says: [Some(&b"STAYING\n"[..]), None].into(),
        dies: None,
        lingers: 2 * SECOND,
        with: Some(0),
        others: |n| if n == 0 { BOTH } else { NONE },
        unkept: false,
        over: false,
        asked: 0,
        serves: true,
        to_write: 30,
        sizes: CARD.sectors.map(|n| n * 512),
        maps: |p, s| (p, s),
        piece: usize::MAX,
        takes: SECOND / 1000,
        slow: None,
        spoils: |_, _, _| {},
        fails: None,
        began: 0,
        closed: None,
        before: 0,
        reads: vec![],
        log: vec![],
        said: vec![],
    }
}

impl Made {
    fn call(&mut self, name: &'static str) {
        self.log.push(name);
        self.lag(name, 0);
    }
    fn lag(&mut self, name: &'static str, n: usize) {
        if let Some((.., long)) = self.slow.filter(|s| (s.0, s.1) == (name, n)) {
            self.now += long;
        }
    }
}

impl World for Made {
    fn now(&mut self) -> u64 {
        self.now += !self.stands as u64;
        self.looks += 1;
        match self.shows {
            Some((n, shows)) if n == self.looks => shows(self.now),
            _ => self.now,
        }
    }
    fn pause(&mut self) {
        if !self.stands {
            self.now += self.pause;
        }
        assert!(self.now < 5000 * SECOND, "it waits for ever");
    }
    fn say(&mut self, what: Arguments) {
        self.said.push(what.to_string());
    }
    fn start(&mut self) -> bool {
        assert_eq!(self.log, [""; 0]);
        self.began = self.now;
        self.call("start");
        self.starts
    }
    fn look(&mut self) -> Seen {
        if self.log.is_empty() {
            self.over = true;
            return Seen::Lost;
        }
        self.waits += 1;
        self.lag("look", self.waits);
        let over = match (self.dies, self.closed) {
            (Some(at), _) => self.now >= self.began + at,
            (_, Some(at)) => self.now >= at + self.lingers,
            _ => false,
        };
        self.over = over;
        // The kernel tells an end once.
        if over { self.with.take().map_or(Seen::Lost, Seen::Ended) } else { Seen::Runs }
    }
    fn others(&mut self) -> Option<Others> {
        if self.closed.is_none() && self.log.last() == Some(&"attach") {
            return (self.others)(0);
        }
        assert!(self.over, "with the Warden there they may well live");
        self.asked += 1;
        if self.unkept {
            return Some(Others { server: self.closed.is_none(), owner: false });
        }
        (self.others)(self.asked)
    }
    fn hear(&mut self, into: &mut [u8]) -> Heard {
        self.hears += 1;
        self.lag("hear", self.hears);
        match self.says.pop_front() {
            None => Heard::Nothing,
            Some(None) => Heard::End,
            Some(Some(b"")) => Heard::Nothing,
            Some(Some(b"!")) => Heard::Broken,
            Some(Some(piece)) => {
                into[..piece.len()].copy_from_slice(piece);
                Heard::Bytes(piece.len())
            }
        }
    }
}

impl Session for Made {
    fn attach(&mut self) -> bool {
        self.call("attach");
        self.serves
    }
    fn open_to_write(&mut self, which: usize) -> i64 {
        self.call(["write 2", "write 3"][which]);
        self.to_write
    }
    fn open(&mut self, which: usize) -> Option<u64> {
        self.call(["open 2", "open 3"][which]);
        (self.sizes[which] != 0).then_some(self.sizes[which])
    }
    fn read(&mut self, which: usize, at: u64, into: &mut [u8]) -> i64 {
        self.reads.push((which, at, into.len()));
        self.now += self.takes;
        self.lag("read", self.reads.len());
        if let Some((n, answer)) = self.fails {
            if self.reads.len() == n {
                return answer;
            }
        }
        let n = (self.sizes[which].saturating_sub(at)).min(into.len() as u64).min(self.piece as u64) as usize;
        if let Some((file, begin)) = &self.file {
            file.read_exact_at(&mut into[..n], begin[which] + at).unwrap();
            return n as i64;
        }
        for (i, b) in into[..n].iter_mut().enumerate() {
            let at = at + i as u64;
            let (p, s) = (self.maps)(which, at / 512);
            *b = self.card.word(p, s, at % 512 / 8).to_le_bytes()[(at % 8) as usize];
        }
        (self.spoils)(which, at, &mut into[..n]);
        n as i64
    }
    fn close(&mut self) {
        self.call("close");
        self.closed = Some(self.now);
        self.before = self.waits;
    }
}

const RIGHT: &str = "THE CARD READS RIGHT.";
const VOID: &str = "the comparison is VOID. It says nothing of the card.";
const ALONE: &str = "neither the card's server nor the slot's owner runs. Both did while the card was served.";
const NEVER: &str = "neither the card's server nor the slot's owner is seen. No card was served, so nothing shows that they would be.";
const OPEN: &str = " That was seen before the session was closed.";
const LIVES: &str = "THE CARD'S SERVER OR THE SLOT'S OWNER RAN ON WITHOUT A WARDEN.";
const UNKNOWN: &str = "nobody can say whether the card's server still runs.";
const STILL: &str = "the Warden still runs.";
const NONE: Option<Others> = Some(Others { server: false, owner: false });
const SERVER: Option<Others> = Some(Others { server: true, owner: false });
const OWNER: Option<Others> = Some(Others { server: false, owner: true });
const BOTH: Option<Others> = Some(Others { server: true, owner: true });
const LAST: &str = "RAM diagnostic only. Nothing was started from the card. No login or retry.";

fn run(mut w: Made) -> (bool, Made) {
    let good = once(Some(CARD), &mut vec![0; 65536], &mut w);
    let end = w.said[w.said.len() - 3..].to_vec();
    assert_eq!((&end[0][..], &end[2][..]), (if good { RIGHT } else { VOID }, LAST));
    if (w.others)(1) == NONE && (w.others)(0) == BOTH && !w.unkept {
        let said = end[1].strip_suffix(OPEN).filter(|_| !good).unwrap_or(&end[1]);
        assert_eq!(said, if !w.over { STILL } else if w.closed.is_some() && w.serves { ALONE } else { NEVER });
    }
    assert_eq!(w.said.iter().filter(|s| s.contains("RIGHT")).count(), good as usize);
    (good, w)
}

/// The line that says why, in front of the last three.
fn void(w: Made) -> (String, Made) {
    let (good, mut w) = run(w);
    assert!(!good);
    (w.said.remove(w.said.len() - 4), w)
}

#[test]
fn a_right_card_is_read_and_said_to_be_right_at_the_very_end() {
    let (good, w) = run(made());
    assert!(good);
    assert_eq!(w.log, ["start", "attach", "write 2", "open 2", "write 3", "open 3", "close"]);
    assert!(w.now >= w.closed.unwrap() + w.lingers);
    // Nothing is waited for before the close.
    assert!(w.closed.unwrap() - w.began < w.reads.len() as u64 * w.takes + SECOND);
    assert_eq!(w.said.len(), 8);
    let bytes: u64 = w.reads.iter().map(|&(p, at, n)| (n as u64).min((CARD.sectors[p] * 512).saturating_sub(at))).sum();
    assert_eq!(w.said[3], std::format!("{bytes} bytes were compared, at both ends, the middle and places in between, and not the rest of the two partitions."));
    assert!(w.said[2].contains(&std::format!(" {bytes} bytes so far, 0 wrong")) && w.said[4].contains("in the last line that begins with cardfs:"));
    // Whoever looks for the server's words in the log finds the server's line alone.
    assert!(!w.said.iter().any(|s| s.contains("NOT CLEAN") || s.contains("had to be repeated")));
    // Both ends, and nothing beyond what was made: every bit of the greater partition's addresses is used.
    for (which, n) in CARD.sectors.into_iter().enumerate() {
        let of: Vec<_> = w.reads.iter().filter(|r| r.0 == which).map(|r| r.1).collect();
        assert_eq!((of[0], of.contains(&(n * 512)), of.last()), (0, true, Some(&0)));
        for b in 0..54 {
            assert_eq!(of.contains(&(512 << b)), 1 << b < n, "bit {b}");
        }
    }
}

#[test]
fn the_wardens_line_may_come_in_pieces_and_late() {
    let nothing = || std::iter::repeat_n(Some(&b""[..]), 500);
    let says = nothing().chain([Some(&b"STAY"[..]), Some(b""), Some(b"ING"), Some(b"\n"), Some(b""), None]).collect();
    assert!(run(Made { says, ..made() }).0);
    for (says, why) in [
        (vec![None], "the Warden has no card for us."),
        (vec![Some(&b"STAYING"[..]), None], "the Warden has no card for us."),
        (vec![Some(b"READY\n"), None], "the Warden says something else than that there is a card."),
        (vec![Some(b"STAYING\nS"), None], "the Warden says something else than that there is a card."),
        (vec![Some(b"STAYING\n"), Some(b"S"), None], "the Warden says something else than that there is a card."),
        (vec![Some(b"!")], "the Warden says something else than that there is a card."),
        (vec![Some(b"STAYING\n")], "it takes too long."),
        (vec![], "it takes too long."),
    ] {
        let (said, w) = void(Made { says: says.into(), ..made() });
        assert_eq!((said.as_str(), &w.log[..]), (why, &["start"][..]));
    }
}

#[test]
fn a_warden_that_has_ended_has_no_card() {
    for (with, dies) in [(Some(0), 0), (Some(1), 0), (None, 0), (Some(0), SECOND), (Some(0), SECOND / 10)] {
        // The last one ends together with its line.
        let says = if dies != SECOND { made().says } else { VecDeque::new() };
        let (said, w) = void(Made { with, dies: Some(dies), says, ..made() });
        assert_eq!((said.as_str(), w.log.len()), ("the Warden has ended before the card was read.", 1));
    }
    let (said, w) = void(Made { starts: false, ..made() });
    assert_eq!((said.as_str(), w.log.len()), ("the Warden cannot be started.", 1));
}

#[test]
fn only_an_end_with_nought_behind_the_close_makes_it_count() {
    for (with, lingers, why) in [
        (Some(1), SECOND, "the Warden has ended with 1."),
        (Some(-9), 0, "the Warden has ended with -9."),
        (None, SECOND, "nobody can say how the Warden ended."),
        (Some(0), 61 * SECOND, "it takes too long."),
    ] {
        let (said, w) = void(Made { with, lingers, ..made() });
        assert_eq!((said.as_str(), w.log.last()), (why, Some(&"close")));
    }
    assert!(run(Made { lingers: 59 * SECOND, ..made() }).0);
}

/// Whoever has a part in the card and lives on without a Warden is told of, whatever the verdict. That is waited for five seconds
/// long, and not again.
#[test]
fn nobody_outlives_the_warden() {
    let ends: [(fn(usize) -> Option<Others>, &str, usize); 10] = [
        (|n| if n < 40 { BOTH } else { NONE }, ALONE, 40),
        (|n| if n == 0 { SERVER } else { NONE }, "the card's server does not run any more. No owner of the slot was seen, then or now.", 1),
        (|_| BOTH, LIVES, 50),
        (|_| SERVER, LIVES, 50),
        (|n| if n == 0 { BOTH } else { OWNER }, LIVES, 50),
        (|n| if n == 0 { BOTH } else { None }, UNKNOWN, 1),
        (|n| if n < 3 { SERVER } else { None }, UNKNOWN, 3),
        // The server was there and not seen: so it is not seen now either, and that is no proof.
        (|_| NONE, UNKNOWN, 1),
        (|n| if n == 0 { OWNER } else { NONE }, UNKNOWN, 1),
        (|n| if n == 0 { None } else { NONE }, UNKNOWN, 1),
    ];
    let mut last = 0;
    for (others, line, asked) in ends {
        for dies in [None, Some(100 * SECOND)] {
            let (good, w) = run(Made { others, dies, slow: dies.map(|_| ("read", 9, 200 * SECOND)), ..made() });
            let open = if good || line == UNKNOWN { "" } else { OPEN };
            assert_eq!((good, &w.said[w.said.len() - 2][..]), (dies.is_none(), &format!("{line}{open}")[..]));
            assert_eq!(w.asked, asked);
            if good {
                last += (w.now - w.closed.unwrap() - w.lingers) / (SECOND / 10);
            }
        }
    }
    assert!((39 + 3 * 50 + 2..39 + 3 * 50 + 2 + 10).contains(&last), "{last} pauses");
    // One that ends a while after the verdict is waited for too.
    let (_, w) = void(Made { sizes: [0; 2], lingers: 3 * SECOND, ..made() });
    assert_eq!((w.asked, &w.said[w.said.len() - 2][..]), (1, ALONE));
    // At the last look it still ran, and then the others are looked for as long as ever.
    let (_, w) = void(Made { sizes: [0; 2], lingers: 4_950_000_000, others: |n| if n < 40 { BOTH } else { NONE }, ..made() });
    assert_eq!((w.asked, &w.said[w.said.len() - 2][..]), (40, ALONE));
    let (_, w) = void(Made { sizes: [0; 2], lingers: 6 * SECOND, ..made() });
    assert_eq!((w.asked, &w.said[w.said.len() - 2][..]), (0, STILL));
}

/// The close ends the server, whoever kept it. So behind the end of a Warden that ended first it is looked for before that.
#[test]
fn a_server_that_only_the_close_ends_is_found() {
    let dies = || Made { dies: Some(100 * SECOND), slow: Some(("read", 9, 200 * SECOND)), ..made() };
    let (said, w) = void(Made { unkept: true, ..dies() });
    assert_eq!((said.as_str(), &w.said[w.said.len() - 2][..], w.asked), ("the Warden has ended while the card was read.", &format!("{LIVES}{OPEN}")[..], 50));
    // With a Warden to the end nobody asks before the close, and one look is enough behind it.
    let (good, w) = run(Made { unkept: true, others: |n| if n == 0 { SERVER } else { NONE }, ..made() });
    assert_eq!((good, w.asked), (true, 1));
    // One that ends by itself has until then.
    let (_, w) = void(Made { others: |n| if n < 40 { BOTH } else { NONE }, ..dies() });
    assert_eq!((w.asked, &w.said[w.said.len() - 2][..]), (40, &format!("{ALONE}{OPEN}")[..]));
    // The server goes first and a read fails, and the Warden's end is seen a moment later: that is waited for before the close.
    for (dies, open, asked) in [(4 * SECOND, OPEN, 1), (6 * SECOND, "", 1)] {
        let (said, w) = void(Made { dies: Some(dies), fails: Some((9, -5)), ..made() });
        assert!(said.ends_with(" answer -5."), "{said}");
        assert_eq!((w.asked, &w.said[w.said.len() - 2][..]), (asked, &format!("{ALONE}{open}")[..]));
    }
    // All was read and right, and then there is no Warden any more: nobody asked the owner to the end.
    let last = run(made()).1.before;
    let (said, w) = void(Made { dies: Some(100 * SECOND), slow: Some(("look", last, 200 * SECOND)), ..made() });
    assert_eq!((said.as_str(), w.before > last), ("the Warden has ended before the session was closed.", true));
    assert_eq!(w.said[w.said.len() - 2], format!("{ALONE}{OPEN}"));
}

/// All its reads are right, and it even ends with 0.
#[test]
fn a_warden_that_ends_while_the_card_is_read_ends_the_reading() {
    let last = run(made()).1.reads.len();
    for n in [1, 2, 100, last] {
        for with in [Some(0), Some(1), None] {
            let (said, w) = void(Made { with, dies: Some(100 * SECOND), slow: Some(("read", n, 200 * SECOND)), ..made() });
            assert_eq!((said.as_str(), w.reads.len(), w.log.last()), ("the Warden has ended while the card was read.", n, Some(&"close")));
        }
    }
}

#[test]
fn a_card_that_can_be_written_is_not_read() {
    for (to_write, answers) in [(0, "answers 0."), (16, "answers 16."), (5, "answers 5.")] {
        let (said, w) = void(Made { to_write, ..made() });
        assert!(said.ends_with(answers) && said.starts_with("partition 2 opened for writing"), "{said}");
        assert!(w.reads.is_empty() && w.log.last() == Some(&"close"));
    }
}

#[test]
fn the_sizes_have_to_be_the_makers() {
    for (which, size) in [(0, 0), (0, (LEAST + 4) * 512), (1, (3 << 20) * 512 + 1)] {
        let mut w = made();
        w.sizes[which] = size;
        let (said, w) = void(w);
        assert!(said.starts_with(["partition 2 has", "partition 3 has"][which]), "{said}");
        assert!(w.reads.is_empty() && w.log.last() == Some(&"close"));
    }
    let (said, w) = void(Made { serves: false, ..made() });
    assert_eq!((said.as_str(), w.log.last()), ("the card's server cannot be reached.", Some(&"close")));
}

/// Runs, and gives back what was said of the places that are wrong.
fn wrong(w: Made) -> Vec<String> {
    let (good, w) = run(w);
    assert!(!good && w.log.last() == Some(&"close"));
    w.said.into_iter().filter(|s| s.contains("not what was written") || s.contains(" came.")).collect()
}

#[test]
fn every_lost_bit_of_an_address_shows() {
    macro_rules! lost { ($($b:literal)*) => { [$((|p, s| (p, s & !(1 << $b))) as fn(usize, u64) -> (usize, u64)),*] } }
    // Bit 21 is the greater partition's highest. The smaller one has 14 bits.
    for (b, maps) in lost!(0 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21).into_iter().enumerate() {
        assert!(!wrong(Made { maps, ..made() }).is_empty(), "bit {b}");
    }
}

#[test]
fn a_wrong_sector_is_named() {
    let said = wrong(Made { maps: |p, s| if (p, s) == (1, 1 << 20) { (1, 0) } else { (p, s) }, ..made() });
    assert_eq!(said, ["partition 3, byte 536870912: it is not what was written there.", "sector 1048576 was asked for, and sector 0 of partition 3 came."]);
    let said = wrong(Made { maps: |p, s| if p == 1 && s < LEAST { (0, s) } else { (p, s) }, ..made() });
    assert_eq!(said[..2], ["partition 3, byte 0: it is not what was written there.", "sector 0 was asked for, and sector 0 of partition 2 came."]);
    assert_eq!(said.iter().filter(|s| s.contains("not what")).count(), 8);
}

#[test]
fn one_bit_shows_wherever_it_is() {
    let spoilt: [(fn(usize, u64, &mut [u8]), usize); 4] = [
        (|p, at, b| if (p, at, b.len()) == (0, 0, 4096) { b[4095] ^= 1 }, 2), // read first and last
        (|p, at, b| if (p, at) == (1, 512 * (3 << 20) - 100) { b[99] ^= 0x80 }, 1),
        (|p, at, b| if (p, at, b.len()) == (0, 511, 1) { b[0] ^= 4 }, 1),
        (|p, at, b| if (p, at) == (1, (2051 << 9) + (1 << 20) - 65536) { b[65535] ^= 16 }, 1),
    ];
    for (spoils, places) in spoilt {
        assert_eq!(wrong(Made { spoils, ..made() }).iter().filter(|s| s.contains("not what")).count(), places);
    }
}

#[test]
fn an_answer_that_cannot_be_is_the_end() {
    for (n, answer, why) in [
        (1, -5, "partition 2, byte 0: 4096 bytes asked for, answer -5."),
        (1, 4097, "partition 2, byte 0: 4096 bytes asked for, answer 4097."),
        (1, 0, "partition 2, byte 0: the disk ends, and should have 4096 bytes from 0."),
        (3, 101, "partition 2, byte 4196764: 4096 bytes asked for, answer 101."),
        (4, 1, "partition 2, byte 4196864: 3996 bytes asked for, answer 1."),
        (5, 1, "partition 2, byte 4196864: 4096 bytes asked for, answer 1."),
    ] {
        let (said, w) = void(Made { fails: Some((n, answer)), ..made() });
        assert_eq!((said.as_str(), w.reads.len(), w.log.last()), (why, n, Some(&"close")));
    }
    assert!(void(Made { fails: Some((200, -5)), ..made() }).0.starts_with("partition 3, byte "));
}

#[test]
fn short_answers_are_put_together() {
    let (good, w) = run(Made { piece: 700, ..made() });
    assert!(good && w.reads.len() > 3000);
    let (said, _) = void(Made { piece: 300, ..made() });
    assert_eq!(said, "partition 2: no read was long enough to try the comparison on.");
}

#[test]
fn a_clock_that_stands_still_ends_every_wait() {
    for now in [0, u64::MAX - SECOND] {
        let (said, w) = void(Made { now, stands: true, ..made() });
        assert_eq!((said.as_str(), w.log.len()), ("the clock cannot be read.", 0));
    }
    let (said, w) = void(Made { stands: true, says: VecDeque::new(), ..made() });
    assert_eq!((said.as_str(), w.log.len()), ("the clock stands still.", 1));
    let (said, w) = void(Made { takes: 5 * SECOND, ..made() });
    assert_eq!((said.as_str(), w.reads.len()), ("it takes too long.", 120));
}

/// A right card behind a clock that is wrong in one look only, whichever it is.
#[test]
fn a_clock_that_was_wrong_once_is_never_believed_again() {
    let (_, w) = run(made());
    let (looks, reads) = (w.looks, w.reads.len());
    assert!(looks > reads + 10);
    for (shows, why) in [((|_| 0) as fn(u64) -> u64, "the clock goes back."), (|now| now - SECOND / 5, "the clock goes back.")] {
        for n in (2..=looks).filter(|n| *n < 20 || n % 23 == 0 || n + 10 > looks) {
            let (said, w) = void(Made { shows: Some((n, shows)), ..made() });
            assert_eq!((said.as_str(), w.looks), (why, n));
        }
    }
    // The first look has nothing before it: a clock that then goes back is caught by the second.
    let (said, w) = void(Made { shows: Some((1, |now| now + SECOND)), ..made() });
    assert_eq!((said.as_str(), w.log.len()), ("the clock goes back.", 1));
    let (said, w) = void(Made { shows: Some((1, |_| 0)), ..made() });
    assert_eq!((said.as_str(), w.log.len()), ("the clock cannot be read.", 0));
}

/// Every answer is the right one, and one of them comes late.
#[test]
fn what_comes_late_is_no_answer() {
    let (_, w) = run(made());
    // The last look is the one behind the verdict.
    let (last, waits) = (w.reads.len(), w.waits - 1);
    for (name, n, long, calls) in [
        ("start", 0, 60, 1),
        ("hear", 2, 60, 1),
        ("look", 2, 60, 1),
        ("attach", 0, 600, 2),
        ("write 2", 0, 600, 3),
        ("open 3", 0, 600, 6),
        ("read", 1, 600, 6),
        ("read", last, 600, 6),
        ("close", 0, 600, 7),
        ("look", waits, 60, 7),
    ] {
        let (said, w) = void(Made { slow: Some((name, n, long * SECOND)), ..made() });
        // A session that was begun is closed.
        let closed = (2..7).contains(&calls) as usize;
        let reads = if calls == 7 { last } else if name == "read" { n } else { 0 };
        assert_eq!((said.as_str(), w.log.len(), w.reads.len()), ("it takes too long.", calls + closed, reads), "{name} {n}");
    }
    // The end of the Warden's line, and its own end, each at the last look that counts, and at the one behind it.
    let nothing = |n| std::iter::repeat_n(Some(&b""[..]), n).chain(made().says).collect();
    assert!(run(Made { says: nothing(597), ..made() }).0);
    assert_eq!(void(Made { says: nothing(599), ..made() }).0, "it takes too long.");
    assert!(run(Made { lingers: 59 * SECOND + SECOND / 2, pause: SECOND / 2, ..made() }).0);
    assert_eq!(void(Made { lingers: 59 * SECOND + SECOND / 2 + 1000, pause: SECOND / 2, ..made() }).0, "it takes too long.");
}

#[test]
fn the_makers_line_is_whole_or_nothing() {
    let read = |s: &str| Card::read(s.as_bytes());
    assert_eq!(read("salt=0123456789abcdef 2=8197 3=3145728\n"), Some(CARD));
    for s in [
        "", "\n", "salt=0123456789abcdef 2=8197 3=3145728", "salt=0123456789abcdef 2=8197 3=3145728\n\n", "salt=0123456789abcdef 2=8197 3=3145728 \n",
        "salt=0123456789ABCDEF 2=8197 3=3145728\n", "salt=123456789abcdef 2=8197 3=3145728\n", "salt=+123456789abcdef 2=8197 3=3145728\n",
        "salt=0123456789abcdef 3=8197 2=3145728\n", "salt=0123456789abcdef 2=8191 3=3145728\n", "salt=0123456789abcdef 2=8197 3=+3145728\n",
        "salt=0123456789abcdef 2=8197\n", "salt=0123456789abcdef  2=8197 3=3145728\n", "salt=0123456789abcdef 2=8197 3=1099511627777\n",
    ] {
        assert_eq!(read(s), None, "{s:?}");
    }
    let mut w = made();
    assert!(!once(None, &mut [0; 4096], &mut w));
    assert_eq!((w.log.len(), &w.said[1..]), (0, &["the image does not say what is on the card.".into(), VOID.into(), NEVER.into(), LAST.into()][..]));
}

#[test]
fn the_pattern_is_the_makers() {
    // From tools/board-read-card.py, which has it for itself.
    for (which, sector, i, is) in PINNED {
        assert_eq!(CARD.word(which, sector, i), is);
    }
}

const PINNED: [(usize, u64, u64, u64); 4] = [(0, 0, 0, 0xbcc1f1f4547780a9), (0, 8196, 63, 0xc89d145618ecf09f), (1, 1048576, 7, 0xac9aa5b15b472754), (1, u64::MAX, 63, 0x0c4934b75497208c)];

/// tools/test-board-read.py makes the card: the maker has the pattern and the list of places for itself.
#[test]
#[ignore = "tools/test-board-read.py makes the card, and runs this"]
fn the_makers_card_reads_right_and_another_does_not() {
    let at = std::env::var("BOARD_READ").expect("tools/test-board-read.py says where the card is");
    let card = |line| Card::read(&std::fs::read(std::format!("{at}/{line}")).unwrap()).unwrap();
    let file = |name| {
        let file = File::open(std::format!("{at}/{name}")).unwrap();
        let mut table = [0; 512];
        file.read_exact_at(&mut table, 0).unwrap();
        let cell = |at: usize| u32::from_le_bytes(table[at..at + 4].try_into().unwrap()) as u64;
        assert_eq!((table[446 + 4], table[462 + 4], table[478 + 4], &table[510..]), (0x0c, 0x39, 0x39, &[0x55, 0xaa][..]));
        (Some((file, [cell(462 + 8) * 512, cell(478 + 8) * 512])), [cell(462 + 12) * 512, cell(478 + 12) * 512])
    };
    let mine = card("card.line");
    let read = |line, name| {
        let (file, sizes) = file(name);
        let mut w = Made { file, sizes, ..made() };
        let good = once(Some(line), &mut vec![0; 65536], &mut w);
        (good, w.said)
    };
    let mut asked = String::new();
    for (which, part) in PARTS.iter().enumerate() {
        plan(&mine, which, |place, len| Some(asked += &std::format!("{part} {place} {len}\n")));
    }
    assert!(asked == std::fs::read_to_string(std::format!("{at}/places")).unwrap(), "the maker has another list of places");
    let (good, said) = read(mine, "card");
    assert!(good, "{said:?}");
    assert!(!read(card("other.line"), "card").0, "a card with another salt");
    assert!(!read(mine, "spoilt").0, "one bit of it is wrong");
}
