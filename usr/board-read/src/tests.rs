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
    pause: u64,
    starts: bool,
    /// What the Warden says, a piece for each look. None is the end.
    says: VecDeque<Option<&'static [u8]>>,
    /// It ends by itself so long after its start, or behind the close.
    dies: Option<u64>,
    lingers: u64,
    with: Option<i32>,
    serves: bool,
    to_write: i64,
    sizes: [u64; 2],
    /// Which sector lies where one is asked for.
    maps: fn(usize, u64) -> (usize, u64),
    /// How many bytes of an answer come at the most, and what a read takes.
    piece: usize,
    takes: u64,
    spoils: fn(usize, u64, &mut [u8]),
    /// The answer of read number so and so.
    fails: Option<(usize, i64)>,
    began: u64,
    closed: Option<u64>,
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
        pause: SECOND / 10,
        starts: true,
        says: [Some(&b"STAYING\n"[..]), None].into(),
        dies: None,
        lingers: 2 * SECOND,
        with: Some(0),
        serves: true,
        to_write: 30,
        sizes: CARD.sectors.map(|n| n * 512),
        maps: |p, s| (p, s),
        piece: usize::MAX,
        takes: SECOND / 1000,
        spoils: |_, _, _| {},
        fails: None,
        began: 0,
        closed: None,
        reads: vec![],
        log: vec![],
        said: vec![],
    }
}

impl World for Made {
    fn now(&mut self) -> u64 {
        self.now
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
        self.log.push("start");
        self.began = self.now;
        self.starts
    }
    fn look(&mut self) -> Seen {
        assert_eq!(self.log[0], "start");
        let over = match (self.dies, self.closed) {
            (Some(at), _) => self.now >= self.began + at,
            (_, Some(at)) => self.now >= at + self.lingers,
            _ => false,
        };
        if over { self.with.map_or(Seen::Lost, Seen::Ended) } else { Seen::Runs }
    }
    fn hear(&mut self, into: &mut [u8]) -> Heard {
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
    fn attach(&mut self) -> bool {
        self.log.push("attach");
        self.serves
    }
    fn open_to_write(&mut self, which: usize) -> i64 {
        self.log.push(["write 2", "write 3"][which]);
        self.to_write
    }
    fn open(&mut self, which: usize) -> Option<u64> {
        self.log.push(["open 2", "open 3"][which]);
        (self.sizes[which] != 0).then_some(self.sizes[which])
    }
    fn read(&mut self, which: usize, at: u64, into: &mut [u8]) -> i64 {
        self.reads.push((which, at, into.len()));
        self.now += self.takes;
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
        self.log.push("close");
        self.closed = Some(self.now);
    }
}

const RIGHT: &str = "THE CARD READS RIGHT.";
const VOID: &str = "the comparison is VOID. It says nothing of the card.";
const LAST: &str = "RAM diagnostic only. Nothing was started from the card. No login or retry.";

fn run(mut w: Made) -> (bool, Made) {
    let good = once(Some(CARD), &mut vec![0; 65536], &mut w);
    let end = w.said[w.said.len() - 2..].to_vec();
    assert_eq!(end, [if good { RIGHT } else { VOID }, LAST]);
    assert_eq!(w.said.iter().filter(|s| s.contains("RIGHT")).count(), good as usize);
    (good, w)
}

/// The line that says why, in front of the last two.
fn void(w: Made) -> (String, Made) {
    let (good, mut w) = run(w);
    assert!(!good);
    (w.said.remove(w.said.len() - 3), w)
}

#[test]
fn a_right_card_is_read_and_said_to_be_right_at_the_very_end() {
    let (good, w) = run(made());
    assert!(good);
    assert_eq!(w.log, ["start", "attach", "write 2", "open 2", "write 3", "open 3", "close"]);
    assert!(w.now >= w.closed.unwrap() + w.lingers);
    assert_eq!(w.said.len(), 5);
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
    let (said, w) = void(Made { now: 0, ..made() });
    assert_eq!((said.as_str(), w.log.len()), ("the clock cannot be read.", 0));
    let (said, _) = void(Made { stands: true, says: VecDeque::new(), ..made() });
    assert_eq!(said, "the clock stands still.");
    let (said, w) = void(Made { takes: 5 * SECOND, ..made() });
    assert_eq!((said.as_str(), w.reads.len()), ("it takes too long.", 120));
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
    assert_eq!((w.log.len(), &w.said[1..]), (0, &["the image does not say what is on the card.".into(), VOID.into(), LAST.into()][..]));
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
    let mut read = |line, name| {
        let (file, sizes) = file(name);
        let mut w = Made { file, sizes, ..made() };
        let good = once(Some(line), &mut vec![0; 65536], &mut w);
        (good, w.said)
    };
    let (good, said) = read(mine, "card");
    assert!(good, "{said:?}");
    assert!(!read(card("other.line"), "card").0, "a card with another salt");
    assert!(!read(mine, "spoilt").0, "one bit of it is wrong");
}
