// The firmware here is made up: two mailboxes of eight, a page that it sees only once it was handed over, and whose
// answer is seen only once it was taken back.

use crate::*;
use std::collections::VecDeque;
use std::vec::Vec;

const PAGE: u32 = 0xc001_0000;
const MAIL: u32 = PAGE | 8;
/// Two questions of Astra's four: the state of clock 12, and what the selector says.
const TEXT: [u32; 13] = [52, 0, 0x30001, 8, 0, 12, 0, 0x30041, 8, 0, 132, 0, 0];

#[derive(Clone, Copy, PartialEq, Debug)]
enum Whim {
    None,
    Mute,
    /// It answers, after so many nanoseconds.
    Late(u64),
    Code(u32),
    Length(u32),
    /// Mail for somebody else, before its answer.
    Others(u32),
    /// The answer comes with another channel, or for another page, and then not at all.
    Instead(u32),
}

struct Made {
    whim: Whim,
    now: u64,
    from: VecDeque<u32>,
    to: VecDeque<u32>,
    /// What the CPU has stored, what the firmware sees, and what the CPU loads.
    ours: Vec<u32>,
    theirs: Vec<u32>,
    seen: Vec<u32>,
    due: Option<u64>,
    /// So long it takes no mail.
    full_until: u64,
    endless: bool,
    dead: bool,
    /// Loads and stores while the page was the firmware's.
    trespass: u32,
    asked: u32,
}

impl Made {
    fn new(whim: Whim) -> Made {
        let z = || std::vec![0xeeee_eeee; 1024];
        Made { whim, now: 5, from: VecDeque::new(), to: VecDeque::new(), ours: z(), theirs: z(), seen: z(), due: None, full_until: 0, endless: false, dead: false, trespass: 0, asked: 0 }
    }

    fn work(&mut self) {
        if self.due.is_none_or(|at| self.now < at) {
            return;
        }
        self.due = None;
        let n = self.theirs[0] as usize / 4;
        let mut at = 2;
        while at + 3 <= n && self.theirs[at] != 0 {
            let room = self.theirs[at + 1];
            self.theirs[at + 2] = 1 << 31 | room;
            self.theirs[at + 4] = 0x1000 + self.theirs[at];
            at += 3 + room as usize / 4;
        }
        self.theirs[1] = if let Whim::Code(c) = self.whim { c } else { 0x8000_0000 };
        if let Whim::Length(l) = self.whim {
            self.theirs[0] = l;
        }
        match self.whim {
            Whim::Others(n) => (0..n).for_each(|i| self.from.push_back(0xd000_0000 + (i << 4) | i & 0xf)),
            Whim::Instead(w) => return self.from.push_back(w),
            _ => {}
        }
        self.from.push_back(MAIL);
    }
}

impl Mail for &mut Made {
    fn get(&mut self, at: u32) -> u32 {
        self.now += 100;
        self.work();
        if self.dead {
            return !0;
        }
        match at {
            0x00 => self.from.pop_front().unwrap_or(0x1234_5678),
            0x18 => if self.endless || !self.from.is_empty() { self.from.len() as u32 & 0xf } else { 1 << 30 },
            0x38 => if self.now < self.full_until { 1 << 31 | 8 } else { self.to.len() as u32 },
            _ => panic!("a register that is none: {at:#x}"),
        }
    }
    fn set(&mut self, at: u32, value: u32) {
        assert_eq!((at, value), (0x20, MAIL), "the mail");
        assert!(self.now >= self.full_until, "mail into a full mailbox");
        self.asked += 1;
        self.due = match self.whim {
            Whim::Mute => None,
            Whim::Late(ns) => Some(self.now + ns),
            _ => Some(self.now + 40_000),
        };
    }
    fn load(&mut self, word: usize) -> u32 {
        self.trespass += self.due.is_some() as u32;
        self.seen[word]
    }
    fn store(&mut self, word: usize, value: u32) {
        self.trespass += self.due.is_some() as u32;
        self.ours[word] = value;
    }
    fn handed_over(&mut self) {
        self.theirs = self.ours.clone();
    }
    fn taken_back(&mut self) {
        self.seen = self.theirs.clone();
    }
    fn now(&mut self) -> u64 {
        self.now += 50;
        self.now
    }
    fn pause(&mut self, ns: u64) {
        self.now += ns;
    }
}

fn ask(m: &mut Made) -> (Result<(), Error>, [u32; 13]) {
    let mut text = TEXT;
    let r = Channel::new(m, PAGE, 1024).unwrap().ask(&mut text);
    (r, text)
}

const ANSWERED: [u32; 13] = [52, 1 << 31, 0x30001, 8, 1 << 31 | 8, 12, 0x31001, 0x30041, 8, 1 << 31 | 8, 132, 0x31041, 0];

#[test]
fn a_question_has_its_answer() {
    let mut m = Made::new(Whim::None);
    assert_eq!(ask(&mut m), (Ok(()), ANSWERED));
    assert_eq!((m.trespass, m.asked), (0, 1));
}

#[test]
fn one_after_the_other() {
    let mut m = Made::new(Whim::None);
    let mut c = Channel::new(&mut m, PAGE, 1024).unwrap();
    for _ in 0..20 {
        let mut text = TEXT;
        assert_eq!((c.ask(&mut text), text), (Ok(()), ANSWERED));
    }
}

#[test]
fn an_answer_may_take_three_seconds_and_a_look() {
    // The third is there at the last look, which begins behind the second.
    for (ns, want) in [(1, Ok(())), (2_999_000_000, Ok(())), (3_000_005_000, Ok(())), (3_001_000_000, Err(Error::Silent))] {
        let mut m = Made::new(Whim::Late(ns));
        assert_eq!(ask(&mut m).0, want, "{ns}");
        assert!(m.now < 3_200_000_000);
    }
}

/// From the mail to the look that finds the answer, and not what was waited for before: the board's own firmware has to say how
/// long that may be. A refusal is an answer.
#[test]
fn how_long_an_answer_took_is_known() {
    let mut m = Made::new(Whim::None);
    m.full_until = 50_000_000;
    let mut c = Channel::new(&mut m, PAGE, 1024).unwrap();
    assert_eq!(c.took(), 0);
    for ns in [3_000_000, 20_000, 7_000_000] {
        c.m.whim = Whim::Late(ns);
        assert_eq!(c.ask(&mut TEXT.clone()), Ok(()));
        assert!((ns..ns + 20_000).contains(&c.took()), "{ns}: {}", c.took());
    }
    c.m.whim = Whim::Code(0x8000_0001);
    assert_eq!(c.ask(&mut TEXT.clone()), Err(Error::Refused(0x8000_0001)));
    assert!((40_000..60_000).contains(&c.took()), "{}", c.took());
}

#[test]
fn after_a_question_without_an_answer_none_is_asked() {
    for (whim, why) in [
        (Whim::Mute, Error::Silent),
        (Whim::Code(0x8000_0001), Error::Refused(0x8000_0001)),
        (Whim::Code(0), Error::Refused(0)),
        (Whim::Length(48), Error::Length(48)),
        (Whim::Length(0), Error::Length(0)),
        (Whim::Instead(PAGE | 1), Error::Silent),
        (Whim::Instead(PAGE + 16 | 8), Error::Silent),
    ] {
        let mut m = Made::new(whim);
        let mut c = Channel::new(&mut m, PAGE, 1024).unwrap();
        let mut text = TEXT;
        assert_eq!(c.ask(&mut text), Err(why), "{whim:?}");
        // A page that came back is handed on, though nothing in it counts.
        let mut there = if why == Error::Silent { TEXT } else { ANSWERED };
        match why {
            Error::Refused(code) => there[1] = code,
            Error::Length(length) => there[0] = length,
            _ => {}
        }
        assert_eq!(text, there, "{whim:?}");
        assert_eq!(c.ask(&mut text), Err(Error::Lost), "{whim:?}");
        assert_eq!((m.asked, m.trespass), (1, 0), "{whim:?}");
        assert!(m.now < 3_200_000_000, "{whim:?}");
    }
}

#[test]
fn a_late_answer_is_not_the_next_ones() {
    // Mail with our own address that lies there from before says nothing about our question.
    let mut m = Made::new(Whim::None);
    m.from.extend([MAIL, 0x55, MAIL]);
    m.theirs[1] = 1 << 31;
    assert_eq!(ask(&mut m), (Ok(()), ANSWERED));
    assert_eq!(m.trespass, 0);
}

#[test]
fn mail_for_others_is_passed_over() {
    for n in [1, 7, 40] {
        assert_eq!(ask(&mut Made::new(Whim::Others(n))), (Ok(()), ANSWERED), "{n}");
    }
}

#[test]
fn a_mailbox_that_is_none_or_never_ready() {
    let mut m = Made::new(Whim::None);
    m.dead = true;
    assert_eq!(ask(&mut m), (Err(Error::NoMailbox), TEXT));
    let mut m = Made::new(Whim::None);
    m.endless = true;
    assert_eq!(ask(&mut m), (Err(Error::Flood), TEXT));
    for (ns, want) in [(50_000_000, Ok(())), (100_005_000, Ok(())), (150_000_000, Err(Error::NoRoom))] {
        let mut m = Made::new(Whim::None);
        m.full_until = ns;
        assert_eq!(ask(&mut m).0, want);
        assert_eq!(m.asked, want.is_ok() as u32);
        assert!(m.now < 160_000_000);
    }
}

#[test]
fn a_question_is_a_whole_one() {
    let mut m = Made::new(Whim::None);
    let mut c = Channel::new(&mut m, PAGE, 13).unwrap();
    for (at, value) in [(0, 48), (0, 0), (1, 1), (12, 1)] {
        let mut text = TEXT;
        text[at] = value;
        assert_eq!(c.ask(&mut text), Err(Error::Argument), "{at}");
    }
    assert_eq!((c.ask(&mut [0; 0]), c.ask(&mut [8, 0])), (Err(Error::Argument), Err(Error::Argument)));
    let mut long = [0; 14];
    long[0] = 56;
    assert_eq!(c.ask(&mut long), Err(Error::Argument));
    assert_eq!(c.ask(&mut TEXT.clone()), Ok(()));
    assert_eq!(m.asked, 1);
    for page in [PAGE + 1, PAGE + 8] {
        assert_eq!(Channel::new(&mut m, page, 1024).err(), Some(Error::Argument));
    }
}
