// A firmware that is made up behind the real channel, and a Warden that is. What is said, what is written and when it ended is
// one list: its order is what the tests are about.

use crate::*;
use std::{cell::Cell, collections::VecDeque, format, rc::Rc, string::String, vec, vec::Vec};

const PAGE: u32 = 0xc3f0_0000;
const EMPTY: u32 = 1 << 30;

fn good(hz: u32) -> [u32; 26] {
    let done = 1 << 31;
    [
        104, done, 0x30001, 8, done | 8, 12, 1, 0x30047, 8, done | 8, 12, hz, 0x30043, 20, done | 20, 0, 1, 0, 0, 0, 0x30041, 8, done | 8, 0, 0, 0,
    ]
}

/// Answers by the number of the question; the last one stands for all behind it. None is silence.
struct Firmware<const N: usize = 26> {
    answers: Vec<Option<[u32; N]>>,
    asked: usize,
    page: Vec<u32>,
    from: VecDeque<u32>,
    now: u64,
    /// How long each answer takes, by the number of the question, and when this one is there.
    slow: Vec<u64>,
    due: u64,
}

fn made<const N: usize>(answers: Vec<Option<[u32; N]>>) -> Firmware<N> {
    Firmware { answers, asked: 0, page: vec![0; 1024], from: VecDeque::new(), now: 0, slow: vec![], due: 0 }
}

fn firmware(answers: Vec<Option<[u32; 26]>>) -> Channel<Firmware> {
    Channel::new(made(answers), PAGE, 1024).unwrap()
}

impl<const N: usize> Mail for Firmware<N> {
    fn get(&mut self, at: u32) -> u32 {
        match at {
            0x00 => self.from.pop_front().unwrap_or(0),
            0x18 => if self.from.is_empty() || self.now < self.due { EMPTY } else { 1 },
            0x38 => 0,
            _ => panic!("a register that is none: {at:#x}"),
        }
    }
    fn set(&mut self, at: u32, value: u32) {
        assert_eq!((at, value), (0x20, PAGE | 8));
        let wanted = if N == 31 { &POOL_QUERY[..] } else { &QUERY[..] };
        assert_eq!(&self.page[..N], wanted, "the question");
        let n = self.asked.min(self.answers.len() - 1);
        self.due = self.now + self.slow.get(self.asked).unwrap_or(&0);
        self.asked += 1;
        if let Some(answer) = self.answers[n] {
            self.page[..N].copy_from_slice(&answer);
            self.from.push_back(value);
        }
    }
    fn load(&mut self, word: usize) -> u32 {
        self.page[word]
    }
    fn store(&mut self, word: usize, value: u32) {
        self.page[word] = value;
    }
    fn handed_over(&mut self) {}
    fn taken_back(&mut self) {}
    fn now(&mut self) -> u64 {
        self.now
    }
    fn pause(&mut self, ns: u64) {
        self.now += ns;
    }
}

#[derive(Default)]
struct Warden {
    pool: bool,
    now: u64,
    /// When the Warden asks, and when it is gone.
    asks: VecDeque<u64>,
    gone: Option<u64>,
    /// It was said that it is.
    over: bool,
    /// Which write it does not take.
    deaf: &'static str,
    /// Wakes for nothing before each wait's end.
    early: u32,
    woken: u32,
    /// Its word stands: the Warden may ask, and a console may not let go.
    stands: bool,
    /// When it was given.
    since: u64,
    done: Vec<String>,
}

impl Warden {
    fn takes(&mut self, what: &'static str) -> bool {
        self.done.push(what.into());
        self.deaf != what
    }
    /// Without the sentences.
    fn acts(&self) -> Vec<&str> {
        self.done.iter().map(|d| d.as_str()).filter(|d| !d.starts_with(':')).collect()
    }
    fn said(&self) -> Vec<&str> {
        self.done.iter().filter_map(|d| d.strip_prefix(':')).collect()
    }
}

impl World for Warden {
    fn now(&mut self) -> u64 {
        self.now
    }
    fn wait(&mut self, until: u64) -> Event {
        assert!(until > self.now && until - self.now <= SECOND, "a wait of a second at most");
        assert!(self.now < 1_000 * SECOND, "it goes on for ever");
        assert!(!self.over, "it waits for one that is gone");
        let asks = self.asks.front().copied().filter(|at| *at <= until);
        if let Some(at) = self.gone.filter(|at| *at <= until && asks.is_none_or(|a| *at < a)) {
            (self.now, self.over) = (self.now.max(at), true);
            return Event::Gone;
        }
        if let Some(at) = asks {
            self.asks.pop_front();
            self.now = self.now.max(at);
            return Event::Asked;
        }
        if self.woken < self.early {
            self.woken += 1;
            self.now += 1;
        } else {
            (self.woken, self.now) = (0, until);
        }
        Event::Time
    }
    fn record(&mut self, bytes: &[u8; 16]) -> bool {
        if self.pool {
            assert_eq!(bytes, b"EMC2\0\0\x34\xfe\0\x08\xaf\x2f\0\x65\xcd\x1d");
        } else {
            assert_eq!(bytes, b"EMC1\0\0\x34\xfe\0\x3b\x58\x08\xe4\x0c\0\0");
        }
        (self.stands, self.since) = (true, self.now);
        self.takes("record")
    }
    fn ready(&mut self) -> bool {
        self.takes("READY")
    }
    fn same(&mut self) -> bool {
        self.takes("SAME")
    }
    fn take_back(&mut self) {
        self.stands = false;
        self.done.push("back".into());
    }
    fn slowest(&mut self, ms: u64) {
        self.done.push(format!("{ms} ms"));
    }
    fn say(&mut self, what: fmt::Arguments) {
        assert!(!self.stands, "it says {what} while its word stands");
        self.done.push(format!(":{what}"));
    }
}

fn run(task: Task, answers: Vec<Option<[u32; 26]>>, mut w: Warden) -> (bool, Warden) {
    let good = own(task, &mut firmware(answers), &mut w);
    (good, w)
}

fn high() -> [u32; 26] {
    let mut a = good(100_000_000);
    a[24] = 1;
    a
}

// The kernel may be drawing on a monitor (arch/arm64/fwscreen.c), and it does not hold the mailbox against its owner: a question
// about the picture could take that from under its hands.
#[test]
fn asks_nothing_about_a_picture() {
    let (mut at, mut tags) = (2, vec![]);
    while QUERY[at] != 0 {
        tags.push(QUERY[at]);
        at += 3 + QUERY[at + 1] as usize / 4;
    }
    // A clock's state and its measured rate, a pin's configuration and its state.
    assert_eq!((at, tags), (QUERY.len() - 1, vec![0x30001, 0x30047, 0x30043, 0x30041]));
}

#[test]
fn the_word_behind_the_grant() {
    assert_eq!(task(&[Some("pool-record=3")]), None);
    assert_eq!(write_task(&[Some("pool-record=3")]), Some(Task::Record));
    for bad in [&[Some("record=3")][..], &[Some("ask-only")], &[Some("pool-record=4")],
                &[Some("pool-record=3"), None], &[Some("pool-record=3"), Some("pool-record=3")]] {
        assert_eq!(write_task(bad), None, "{bad:?}");
    }
    assert_eq!(task(&[Some("ask-only")]), Some(Task::AskOnly));
    assert_eq!(task(&[Some("record=3")]), Some(Task::Record));
    for bad in [&[][..], &[None], &[Some("")], &[Some("record")], &[Some("record=4")], &[Some("ask-only "), None], &[Some("ask-only"), Some("record=3")]] {
        assert_eq!(task(bad), None, "{bad:?}");
        assert_eq!(write_task(bad), None, "{bad:?}");
    }
}

#[test]
fn where_the_firmware_finds_a_page() {
    let soc = [0xc0u8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x40, 0, 0, 0];
    let at = |p: &[u8], pa| for_the_firmware(p, pa, 4096);
    assert_eq!(at(&soc, 0), Some(0xc000_0000));
    assert_eq!(at(&soc, 0x3f0_0000), Some(0xc3f0_0000));
    assert_eq!(at(&soc, 0x3fff_f000), Some(0xffff_f000));
    assert_eq!(at(&soc, 0x3fff_f001), None, "its end is behind the first GiB");
    assert_eq!(at(&soc, 0x4000_0000), None);
    assert_eq!(at(&soc, u64::MAX), None);
    assert_eq!(at(&soc[..12], 0), None);
    assert_eq!(at(&[&soc[..], &soc[..4]].concat(), 0), None, "half a row behind a whole one: this is no such list");
    assert_eq!(at(&[], 0), None);
    assert_eq!(for_the_firmware(&soc, 0, 0), None);
    // Two rows, the second for memory above 4 GiB.
    let mut two = soc.to_vec();
    two.extend([0x10, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0x10, 0, 0, 0]);
    assert_eq!(at(&two, 0x1_0000_2000), Some(0x1000_2000));
    assert_eq!((at(&two, 0x1_0fff_f000), at(&two, 0x1_0fff_f800)), (Some(0x1fff_f000), None), "it ends with its row, wherever that is");
    assert_eq!(at(&two, 0x3f0_0000), Some(0xc3f0_0000));
    // A row whose own end is beyond what the firmware's address can say.
    let far = [0xf0u8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x40, 0, 0, 0];
    assert_eq!(at(&far, 0x0fff_f000), Some(0xffff_f000));
    assert_eq!(at(&far, 0x1000_0000), None);
}

#[test]
fn the_pool_asks_for_the_maximum_every_time() {
    let run = |answers: Vec<Option<[u32; 31]>>| {
        let mut mail = Channel::new(made(answers), PAGE, 1024).unwrap();
        let mut w = Warden { pool: true, asks: [SECOND / 2].into(), gone: Some(2 * SECOND), ..Warden::default() };
        (own_pool(&mut mail, &mut w), w)
    };
    let mut a = [0; 31];
    a[..25].copy_from_slice(&good(99_997_560)[..25]);
    a[0] = 124;
    a[25..].copy_from_slice(&[0x30004, 8, 0x80000008, 12, 500_000_000, 0]);
    let mut b = a;
    b[RATE] = 140_000_000;
    let (ok, w) = run(vec![Some(a), Some(b), Some(a)]);
    assert!(ok);
    assert_eq!(w.acts(), ["record", "READY", "SAME"]);
    assert!(w.said()[4].contains("00030004 answered 80000008: 0000000c 1dcd6500"));
    for bad in [None, Some((0, 104)), Some((24, 1)), Some((27, 8)), Some((28, 11)), Some((29, 0)), Some((29, 800_000_001)), Some((29, 500_000_001))] {
        let later = bad.map(|(i, value)| { let mut changed = a; changed[i] = value; changed });
        // A different but eligible maximum is only bad after the first answer.
        let start = usize::from(bad == Some((29, 500_000_001)));
        for n in start..=3 {
            let mut answers = vec![Some(a); n];
            answers.push(later);
            let (ok, w) = run(answers);
            assert!(!ok, "{bad:?} after {n}");
            let want: &[&str] = match n {
                0 | 1 => &["back"],
                2 => &["record", "READY", "back"],
                _ => &["record", "READY", "SAME", "back"],
            };
            assert_eq!(w.acts(), want, "{bad:?} after {n}");
            if n == 0 { assert_eq!(w.done[0], "back"); }
        }
    }
}

#[test]
fn a_good_slot_is_vouched_for_and_asked_again() {
    let w = Warden { asks: [SECOND / 2, 3 * SECOND].into(), gone: Some(5 * SECOND), ..Warden::default() };
    let (good_end, w) = run(Task::Record, vec![Some(good(99_997_560))], w);
    assert!(good_end);
    assert_eq!(w.acts(), ["record", "READY", "SAME", "SAME"]);
    assert_eq!(w.said(), ["the clock's state: 00030001 answered 80000008: 0000000c 00000001", "its measured rate: 00030047 answered 80000008: 0000000c 05f5d778",
        "the selector's pin: 00030043 answered 80000014: 00000000 00000001 00000000 00000000 00000000", "its level: 00030041 answered 80000008: 00000000 00000000"]);
}

#[test]
fn a_slot_that_is_not_good_gets_no_record() {
    let mut inverted = good(100_000_000);
    inverted[17] = 1;
    for answer in [high(), inverted, good(70_999_999), good(140_000_001), good(200_000_000)] {
        let (good_end, w) = run(Task::Record, vec![Some(answer)], Warden::default());
        assert!(!good_end);
        assert_eq!(w.acts(), ["back"]);
        assert_eq!(w.done[0], "back", "its word first and the sentences behind it");
        assert_eq!(w.said().len(), 5);
        assert_eq!(w.said()[4], UNVERIFIED);
    }
    for hz in [71_000_000, 140_000_000] {
        let (_, w) = run(Task::Record, vec![Some(good(hz))], Warden { gone: Some(SECOND / 2), ..Warden::default() });
        assert_eq!(w.acts(), ["record", "READY"], "{hz}");
    }
}

#[test]
fn a_firmware_without_an_answer() {
    // Who only asks has no word to take back, and its stdout ends with it, behind the sentence.
    for (task, acts) in [(Task::Record, &["back"][..]), (Task::AskOnly, &[])] {
        let (good_end, w) = run(task, vec![None], Warden::default());
        assert!(!good_end);
        assert_eq!(w.acts(), acts);
        assert_eq!(w.said(), [format!("the firmware gives no answer that can be read: Silent. {UNVERIFIED}")]);
        assert_eq!(w.done.len(), acts.len() + 1);
        assert!(w.done.last().unwrap().starts_with(':'), "its word first and the sentence behind it");
    }
}

/// A firmware that does not serve the third question says so for all four, and answers the others.
#[test]
fn a_firmware_that_refuses_one_question() {
    let mut partial = good(100_000_000);
    partial[1] = 0x8000_0001;
    partial[14] = 0;
    let mut short = good(100_000_000);
    short[0] = 100;
    for (answer, why) in [
        (partial, "the firmware refuses the question with 0x80000001"),
        (short, "the firmware answers with 100 bytes, and was asked with 104"),
    ] {
        for (task, acts) in [(Task::Record, &["back"][..]), (Task::AskOnly, &[])] {
            let (good_end, w) = run(task, vec![Some(answer)], Warden::default());
            assert!(!good_end);
            assert_eq!((w.acts(), w.said().len()), (acts.to_vec(), 5));
            assert_eq!(w.said()[1], "its measured rate: 00030047 answered 80000008: 0000000c 05f5e100", "the good ones are told");
            assert!(w.said()[2].starts_with(&format!("the selector's pin: 00030043 answered {:08x}:", answer[14])), "and the bad one");
            assert_eq!(w.said()[4], format!("{why}. {UNVERIFIED}"));
        }
        // Later on it is the same: no word stands, and the page is told.
        let ok = Some(good(100_000_000));
        let (good_end, w) = run(Task::Record, vec![ok, ok, Some(answer)], Warden::default());
        assert!(!good_end);
        let back = w.done.iter().position(|d| d == "back").unwrap();
        assert_eq!((w.acts(), w.done.len()), (vec!["record", "READY", "back"], back + 7));
        assert_eq!(w.done[back + 5], format!(":{why}"));
        let (good_end, w) = run(Task::AskOnly, vec![ok, Some(answer)], Warden::default());
        assert!(!good_end);
        assert_eq!((w.acts(), w.said().len()), (vec!["READY"], 10));
        assert_eq!(w.said()[9], format!("after 1 answers: {why}"));
    }
}

#[test]
fn a_later_answer_that_does_not_fit_ends_it() {
    let mut off = good(100_000_000);
    off[6] = 0;
    for later in [Some(high()), Some(good(200_000_000)), Some(off), None] {
        // Asked by the clock, at the fourth question.
        let ok = Some(good(100_000_000));
        let (good_end, w) = run(Task::Record, vec![ok, ok, ok, later], Warden::default());
        assert!(!good_end);
        assert_eq!(w.acts(), ["record", "READY", "back"]);
        assert_eq!(w.now, SETTLE + 2 * SECOND);
        let back = w.done.iter().position(|d| d == "back").unwrap();
        assert_eq!(w.done[back - 1], "READY", "nothing is said before the word is taken back");
        assert!(w.done[back + 1..].iter().all(|d| d.starts_with(':')) && w.done.len() > back + 2, "the reason stands behind it");
        assert_eq!(*w.said().last().unwrap(), "the slot is not what it was, so the card's server has to end");
        // And by the Warden: no SAME for it.
        let (good_end, w) = run(Task::Record, vec![ok, ok, later], Warden { asks: [SECOND / 4].into(), ..Warden::default() });
        assert!(!good_end);
        assert_eq!((w.acts(), w.now), (vec!["record", "READY", "back"], SECOND / 4));
    }
}

/// The word rests on two answers with a pause between them. Whatever is another one in the second but the rate, and a rate that is
/// outside, is no word, and nobody was given one before.
#[test]
fn two_answers_stand_behind_the_word() {
    let ok = Some(good(100_000_000));
    let other = |at: usize, to: u32| {
        let mut a = good(100_000_000);
        a[at] = to;
        Some(a)
    };
    for second in [Some(high()), other(6, 0), other(17, 1), other(18, 1), other(19, 1), Some(good(200_000_000)), Some(good(70_999_999)), other(1, 0x8000_0001), None] {
        let (good_end, w) = run(Task::Record, vec![ok, second, ok], Warden::default());
        assert!(!good_end);
        assert_eq!((w.acts(), w.now), (vec!["back"], SETTLE), "{second:?}");
        // The first answer, its word's end, and then the second one or why there is none.
        assert_eq!(w.done[4], "back");
        assert_eq!(w.said().len(), 4 + if second.is_some() { 4 } else { 0 } + if second.is_some_and(|a| a[1] == 1 << 31) { 0 } else { 1 } + 1);
        assert_eq!(*w.said().last().unwrap(), format!("no second answer is like the first one. {UNVERIFIED}"));
    }
    // How long the first one took is told then, when that was long: nobody else will say it.
    for (ms, told) in [(100, None), (120, Some(":the first answer took 120 ms")), (2_900, Some(":the first answer took 2900 ms"))] {
        let firmware = Firmware { slow: vec![ms * SECOND / 1000], ..made(vec![ok, None]) };
        let mut w = Warden::default();
        assert!(!own(Task::Record, &mut Channel::new(firmware, PAGE, 1024).unwrap(), &mut w));
        assert_eq!(w.done[4], "back");
        assert_eq!(w.done[w.done.len() - 2].as_str(), told.unwrap_or(w.done[5].as_str()));
        assert_eq!(w.done.len(), 7 + told.iter().count());
    }
    // It is a pause, also when it is woken for nothing.
    for early in [0, 1, 7] {
        let (good_end, w) = run(Task::Record, vec![ok], Warden { early, gone: Some(SECOND / 2), ..Warden::default() });
        assert!(good_end);
        assert_eq!((w.acts(), w.since), (vec!["record", "READY"], SETTLE));
    }
    // Or for a question: nobody has the word yet that it asks for, so it gets no answer, and is no end either.
    let (good_end, w) = run(Task::Record, vec![ok], Warden { asks: [1, 2].into(), gone: Some(SECOND / 2), ..Warden::default() });
    assert!(good_end);
    assert_eq!((w.acts(), w.since), (vec!["record", "READY"], SETTLE));
    assert_eq!(SETTLE, 5_000_000);
    // A Warden that is gone by then gets nothing, and nothing was wrong.
    let (good_end, w) = run(Task::Record, vec![ok], Warden { gone: Some(1), ..Warden::default() });
    assert!(good_end && w.acts().is_empty() && w.said().len() == 4);
}

#[test]
fn a_rate_that_moves_between_the_bounds_is_the_same() {
    let rates = [100_000_000, 71_000_000, 140_000_000, 99_997_560].map(|hz| Some(good(hz)));
    let (good_end, w) = run(Task::Record, rates.to_vec(), Warden { gone: Some(9 * SECOND), ..Warden::default() });
    assert!(good_end);
    assert_eq!(w.acts(), ["record", "READY"]);
}

/// The bound for an answer rests on what the board's own firmware takes, so the first look at it says that. The first answer and the
/// last are among them.
#[test]
fn the_longest_answer_is_told() {
    for (at, us) in [(0, 900), (1, 4_000), (30, 70_000), (59, 900_000)] {
        let mut slow = vec![20_000; 60];
        slow[at] = us * 1_000;
        let mut firmware = Firmware { slow, ..made(vec![Some(good(100_000_000))]) };
        firmware.now = 77;
        let mut w = Warden::default();
        assert!(own(Task::AskOnly, &mut Channel::new(firmware, PAGE, 1024).unwrap(), &mut w));
        let said = *w.said().last().unwrap();
        let told: u64 = said.split("the firmware took ").nth(1).unwrap().strip_suffix(" us at the longest").unwrap().parse().unwrap();
        assert!((us..us + 20).contains(&told), "answer {at}: {said}");
    }
}

/// Who vouches gives away how long an answer took that was longer than a tenth of a second and than any before it, behind the word to the
/// Warden, and says nothing itself.
#[test]
fn a_slower_answer_than_any_before_is_told() {
    let firmware = Firmware { slow: [150_000, 90_000, 110_000, 149_000, 2_000_000, 1_900_000].map(|us| us * 1_000).to_vec(), ..made(vec![Some(good(100_000_000))]) };
    let mut w = Warden { asks: [1, 2, 3, 4, 5, 6, 7].map(|s| s * SECOND / 2).into(), gone: Some(9 * SECOND), ..Warden::default() };
    assert!(own(Task::Record, &mut Channel::new(firmware, PAGE, 1024).unwrap(), &mut w));
    assert_eq!(w.done[4..], ["record", "READY", "150 ms", "SAME", "SAME", "SAME", "2000 ms", "SAME", "SAME", "SAME", "SAME"]);
    // Of the two before the word it is the longer one.
    let firmware = Firmware { slow: vec![120_000_000, 150_000_000], ..made(vec![Some(good(100_000_000))]) };
    let mut w = Warden { gone: Some(SECOND / 2), ..Warden::default() };
    assert!(own(Task::Record, &mut Channel::new(firmware, PAGE, 1024).unwrap(), &mut w));
    assert_eq!(w.done[4..], ["record", "READY", "150 ms"]);
    // A tenth is not slow.
    let firmware = Firmware { slow: vec![99_000_000; 9], ..made(vec![Some(good(100_000_000))]) };
    let mut w = Warden { gone: Some(5 * SECOND), ..Warden::default() };
    assert!(own(Task::Record, &mut Channel::new(firmware, PAGE, 1024).unwrap(), &mut w));
    assert_eq!((w.said().len(), &w.acts()[..]), (4, &["record", "READY"][..]));
}

/// One clock for both sides.
struct Tied<T>(Rc<Cell<u64>>, T);

impl Mail for Tied<Firmware> {
    fn get(&mut self, at: u32) -> u32 {
        self.1.now = self.0.get();
        self.1.get(at)
    }
    fn set(&mut self, at: u32, value: u32) {
        self.1.now = self.0.get();
        self.1.set(at, value)
    }
    fn load(&mut self, word: usize) -> u32 {
        self.1.load(word)
    }
    fn store(&mut self, word: usize, value: u32) {
        self.1.store(word, value)
    }
    fn handed_over(&mut self) {}
    fn taken_back(&mut self) {}
    fn now(&mut self) -> u64 {
        self.0.get()
    }
    fn pause(&mut self, ns: u64) {
        self.0.set(self.0.get() + ns)
    }
}

/// The Warden's side: when each wait began and how long it was to be, and what was said last. It is gone behind the fourth, if anybody looks.
impl World for Tied<(Vec<(u64, u64)>, String)> {
    fn now(&mut self) -> u64 {
        self.0.get()
    }
    fn wait(&mut self, until: u64) -> Event {
        self.1.0.push((self.0.get(), until - self.0.get()));
        self.0.set(until);
        if self.1.0.len() == 4 { Event::Gone } else { Event::Time }
    }
    fn record(&mut self, _: &[u8; 16]) -> bool {
        true
    }
    fn ready(&mut self) -> bool {
        true
    }
    fn same(&mut self) -> bool {
        true
    }
    fn take_back(&mut self) {}
    fn slowest(&mut self, _: u64) {}
    fn say(&mut self, what: fmt::Arguments) {
        self.1.1 = format!("{what}");
    }
}

/// The next question comes a second behind the answer, however long that one took, and so does the second one behind the pause.
#[test]
fn a_slow_firmware_is_not_pressed() {
    let clock = Rc::new(Cell::new(0));
    let firmware = Firmware { slow: vec![2 * SECOND; 9], ..made(vec![Some(good(100_000_000))]) };
    let mut w = Tied(clock.clone(), (vec![], String::new()));
    assert!(own(Task::Record, &mut Channel::new(Tied(clock, firmware), PAGE, 1024).unwrap(), &mut w));
    assert_eq!(w.1.0, [(2 * SECOND, SETTLE), (4 * SECOND + SETTLE, SECOND), (7 * SECOND + SETTLE, SECOND), (10 * SECOND + SETTLE, SECOND)]);
}

/// Who only looks comes to its last line within 70 s of its start, however slow the firmware is, and says how long that was.
#[test]
fn a_look_ends_by_the_clock() {
    for (ms, answers, seconds, whole) in [(0, 60, 59, 60), (400, 44, 60, 61), (2_990, 17, 63, 67)] {
        let clock = Rc::new(Cell::new(0));
        let firmware = Firmware { slow: vec![ms * SECOND / 1000; 99], ..made(vec![Some(good(100_000_000))]) };
        let mut w = Tied(clock.clone(), (vec![], String::new()));
        assert!(own(Task::AskOnly, &mut Channel::new(Tied(clock.clone(), firmware), PAGE, 1024).unwrap(), &mut w));
        assert!(w.1.1.starts_with(&format!("{answers} answers in {seconds} s; ")), "{ms} ms: {}", w.1.1);
        assert!(clock.get() < whole * SECOND, "{ms} ms: it took {} ns", clock.get());
    }
}

#[test]
fn a_warden_that_takes_nothing() {
    for (deaf, acts, good) in [("record", vec!["record", "back"], false), ("READY", vec!["record", "READY", "back"], false), ("SAME", vec!["record", "READY", "SAME"], true)] {
        let w = Warden { deaf, asks: [SECOND / 2].into(), gone: Some(9 * SECOND), ..Warden::default() };
        let (good_end, w) = run(Task::Record, vec![Some(super::tests::good(100_000_000))], w);
        assert_eq!((good_end, w.acts()), (good, acts), "{deaf}");
        assert!(w.now < SECOND, "{deaf}");
    }
}

#[test]
fn a_wait_that_ends_too_early_is_no_second() {
    let bad = Some(high());
    let ok = Some(good(100_000_000));
    let (_, w) = run(Task::Record, vec![ok, ok, bad], Warden { early: 7, ..Warden::default() });
    assert_eq!(w.now, SETTLE + SECOND);
}

#[test]
fn looking_for_a_minute_vouches_for_nothing() {
    let mut answers = vec![Some(good(100_000_000)); 10];
    answers.push(Some(good(99_999_000)));
    answers.push(Some(good(100_000_900)));
    let mut other = high();
    other[11] = 100_000_500;
    answers.push(Some(other));
    let (good_end, w) = run(Task::AskOnly, answers, Warden { early: 3, ..Warden::default() });
    assert!(good_end);
    assert_eq!(w.acts(), ["READY"]);
    assert_eq!(w.now, 59 * SECOND);
    let said = w.said();
    assert_eq!(said.len(), 11);
    assert_eq!(said[4], "this answer fits, and says nothing of a card");
    assert_eq!(said[7], "its measured rate: 00030047 answered 80000008: 0000000c 05f5e2f4", "the rate of that answer, not of the first");
    assert_eq!((said[5], said[9]), ("answer 13 is another one:", "its level: 00030041 answered 80000008: 00000000 00000001"));
    assert_eq!(said[10], "60 answers in 59 s; the rate was between 99999000 and 100000900 Hz, and the firmware took 0 us at the longest");
    let ready = w.done.iter().position(|d| d == "READY").unwrap();
    assert_eq!(ready, 5, "ready with the first answers said, good or bad");

    let (good_end, w) = run(Task::AskOnly, vec![Some(high())], Warden::default());
    assert!(good_end, "an answer that nobody can use is what it is there to say");
    assert_eq!((w.acts(), w.said()[4]), (vec!["READY"], "this answer does not fit: no card with it"));

    let (good_end, w) = run(Task::AskOnly, vec![Some(high()), None], Warden::default());
    assert!(!good_end);
    assert_eq!(*w.said().last().unwrap(), "after 1 answers: the firmware gives no answer that can be read: Silent");
    let (good_end, w) = run(Task::AskOnly, vec![Some(high())], Warden { deaf: "READY", ..Warden::default() });
    assert_eq!((good_end, w.now), (false, 0));
}
