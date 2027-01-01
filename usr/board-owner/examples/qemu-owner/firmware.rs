// A firmware that knows the card's slot, for a machine that has none: made up, and wrong when it is told to be.
//
// It stands behind the registers of the mailbox, so the channel (usr/lib/vcmail) and all of the owner above it are the real ones.

use board_owner::{Event, World};
use emc1::{POOL_QUERY, QUERY, SIZE};
use vcmail::Mail;

const WORDS: usize = POOL_QUERY.len();
/// Where the page would be for the firmware, if there were one.
pub const PAGE: u32 = 0xc3f0_0000;
const FROM: u32 = 0x00;
const FROM_STATUS: u32 = 0x18;
const TO: u32 = 0x20;
const TO_STATUS: u32 = 0x38;
const EMPTY: u32 = 1 << 30;
const DONE: u32 = 1 << 31;
const REFUSED: u32 = DONE | 1;
/// Where the selector's level stands in the answer.
const LEVEL: usize = 24;
/// And the highest rate, behind the pool's fifth question.
const HIGHEST: usize = 29;

/// The four answers of a slot at 3.3 V whose controller gets 100 MHz.
#[rustfmt::skip]
const GOOD: [u32; QUERY.len()] = [
    104, DONE,
    0x30001, 8, DONE | 8, 12, 1,
    0x30047, 8, DONE | 8, 12, 100_000_000,
    0x30043, 20, DONE | 20, 0, 1, 0, 0, 0,
    0x30041, 8, DONE | 8, 0, 0,
    0,
];

/// From when on it is not good any more.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum When {
    /// Behind so many good answers.
    After(u32),
    /// From this second of the clock on, which counts since the machine was started. Whoever knows that clock knows when, and nobody has
    /// to say it.
    At(u32),
    /// So many seconds behind the second good answer, which is the last thing before the word. The owner asks by itself each second and
    /// whenever the Warden does, so a number of answers is no time.
    Into(u32),
}

/// What becomes of it then.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Then {
    /// The slot is switched to 1.8 V.
    High,
    /// The same, and nobody says so: under a trusted panel whoever says something may have to wait.
    Unsaid,
    /// The firmware does not serve the question any more.
    Refused,
    /// No answer comes.
    Silent,
    /// The owner itself stands still, and lives.
    Stuck,
    /// The same, and nobody says so.
    Still,
    /// The slot is switched as with `High`, and the console makes the owner wait for its first sentence.
    Slow,
    /// Everything is as it was but the highest rate that the slot's clock may get, and that one is in the pool's question alone.
    Faster,
    /// Each answer is good and takes `LATE`, and `LONGER` more than the one before took.
    Late,
}

/// Far on the way to the three seconds that the channel waits.
const LATE: u64 = 2_200_000_000;
/// So the owner has a new longest answer each time and says so each time, also while the console makes who writes to it wait.
const LONGER: u64 = 8_000_000;
const LONGEST: u64 = 2_900_000_000;
const SECOND: u64 = 1_000_000_000;

/// `good`, or one of `high`, `unsaid`, `refused`, `silent`, `stuck`, `still`, `slow`, `faster` and `late` with `-after=N`, so many good answers and then that, or
/// with `-at=N`, good answers up to that second, or with `-into=N`, so many seconds into the word. N is up to 3600.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Scenario(pub Option<(When, Then)>);

impl Scenario {
    /// A string of the device tree, with its end.
    pub fn read(property: &[u8]) -> Option<Scenario> {
        let text = core::str::from_utf8(property).ok()?.strip_suffix('\0')?;
        if text == "good" {
            return Some(Scenario(None));
        }
        let whens = [("-after=", When::After as fn(u32) -> When), ("-at=", When::At), ("-into=", When::Into)];
        let ((what, n), when) = whens.into_iter().find_map(|(by, when)| Some((text.split_once(by)?, when)))?;
        let then = match what {
            "high" => Then::High,
            "unsaid" => Then::Unsaid,
            "refused" => Then::Refused,
            "silent" => Then::Silent,
            "stuck" => Then::Stuck,
            "still" => Then::Still,
            "slow" => Then::Slow,
            "faster" => Then::Faster,
            "late" => Then::Late,
            _ => return None,
        };
        let plain = n.bytes().all(|c| c.is_ascii_digit()) && (n == "0" || !n.starts_with('0'));
        let n = n.parse().ok().filter(|n| plain && *n <= 3600)?;
        Some(Scenario(Some((when(n), then))))
    }
}

/// A Warden's side whose console holds the first sentence behind the end of the word back until `wait` is over. An owner that only
/// ended would look the same to the Warden as one that takes its word back first: here the two differ by that time.
pub struct Held<W, F> {
    pub warden: W,
    pub wait: Option<F>,
    pub back: bool,
}

impl<W: World, F: FnOnce()> World for Held<W, F> {
    fn now(&mut self) -> u64 {
        self.warden.now()
    }
    fn wait(&mut self, until: u64) -> Event {
        self.warden.wait(until)
    }
    fn record(&mut self, bytes: &[u8; SIZE]) -> bool {
        self.warden.record(bytes)
    }
    fn ready(&mut self) -> bool {
        self.warden.ready()
    }
    fn same(&mut self) -> bool {
        self.warden.same()
    }
    fn take_back(&mut self) {
        self.back = true;
        self.warden.take_back()
    }
    fn slowest(&mut self, ms: u64) {
        self.warden.slowest(ms)
    }
    fn say(&mut self, what: core::fmt::Arguments) {
        if let Some(wait) = self.wait.take_if(|_| self.back) {
            wait();
        }
        self.warden.say(what)
    }
}

pub trait Time {
    fn now(&mut self) -> u64;
    fn pause(&mut self, ns: u64);
    /// What is wrong from now on, once and before it is: from there it is measured how soon it is found out.
    fn tell(&mut self, what: &str);
    /// Never comes back.
    fn stand_still(&mut self) -> !;
}

pub struct MadeUp<T> {
    time: T,
    scenario: Scenario,
    /// Good answers so far.
    good: u32,
    /// When the second of them was given.
    word: Option<u64>,
    page: [u32; WORDS],
    mail: Option<u32>,
    /// When it was asked for a late answer, and when that mail is there.
    asked: Option<u64>,
    due: u64,
    /// How long the next late answer takes.
    late: u64,
    told: bool,
}

impl<T> MadeUp<T> {
    /// So many words the channel may use.
    pub const WORDS: usize = WORDS;

    pub fn new(scenario: Scenario, time: T) -> MadeUp<T> {
        MadeUp { time, scenario, good: 0, word: None, page: [0; WORDS], mail: None, asked: None, due: 0, late: LATE, told: false }
    }
}

impl<T: Time> MadeUp<T> {
    /// What it does with the next question, if that is not to answer it well and at once.
    fn then(&mut self) -> Option<Then> {
        let (when, then) = self.scenario.0?;
        let now = match when {
            When::After(n) => self.good >= n,
            When::At(second) => self.time.now() >= second as u64 * SECOND,
            When::Into(n) => self.word.is_some_and(|word| self.time.now() >= word + n as u64 * SECOND),
        };
        now.then_some(then)
    }
}

impl<T: Time> Mail for MadeUp<T> {
    fn get(&mut self, at: u32) -> u32 {
        match at {
            FROM => {
                // From what it really took: a machine that stood still meanwhile would leave the owner without a longest answer for long.
                if let Some(asked) = self.asked.take() {
                    self.late = LONGEST.min(self.time.now() - asked + LONGER);
                }
                self.mail.take().unwrap_or(0)
            }
            FROM_STATUS if self.mail.is_none() || self.time.now() < self.due => EMPTY,
            FROM_STATUS => 1,
            TO_STATUS => EMPTY,
            _ => 0,
        }
    }
    fn set(&mut self, at: u32, value: u32) {
        // What is not this question gets no answer.
        let pool = self.page == POOL_QUERY;
        if at != TO || value & !0xf != PAGE || (!pool && self.page[..QUERY.len()] != QUERY) {
            return;
        }
        let question = self.page;
        self.page[..QUERY.len()].copy_from_slice(&GOOD);
        if pool {
            self.page[0] = 124;
            self.page[25..].copy_from_slice(&[0x30004, 8, DONE | 8, 12, 500_000_000, 0]);
        }
        let then = self.then();
        let what = match then {
            Some(Then::High | Then::Slow) => Some("the slot is switched"),
            Some(Then::Refused) => Some("the question is refused"),
            Some(Then::Silent) => Some("no answer comes"),
            Some(Then::Faster) => Some("the highest rate is another one"),
            Some(Then::Stuck) => Some("it stands still"),
            Some(Then::Unsaid | Then::Still | Then::Late) | None => None,
        };
        if let (false, Some(what)) = (self.told, what) {
            self.told = true;
            self.time.tell(what);
        }
        match then {
            Some(Then::High | Then::Unsaid | Then::Slow) => self.page[LEVEL] = 1,
            Some(Then::Refused) => {
                self.page = question;
                self.page[1] = REFUSED;
            }
            Some(Then::Silent) => return,
            Some(Then::Faster) => self.page[HIGHEST] = 600_000_000,
            Some(Then::Stuck | Then::Still) => self.time.stand_still(),
            Some(Then::Late) => {
                let now = self.time.now();
                self.asked = Some(now);
                self.due = now + self.late;
            }
            None => {
                self.good += 1;
                if self.good == 2 {
                    self.word = Some(self.time.now());
                }
            }
        }
        self.mail = Some(value);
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
        self.time.now()
    }
    fn pause(&mut self, ns: u64) {
        self.time.pause(ns)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use board_owner::{own, Task};
    use std::cell::RefCell;
    use std::panic::{catch_unwind, AssertUnwindSafe};
    use vcmail::{Channel, Error};

    /// The clock, what was told, and how long the machine stands still in the next pause.
    struct Made(u64, Vec<String>, u64);

    impl Time for Made {
        fn now(&mut self) -> u64 {
            self.0
        }
        fn pause(&mut self, ns: u64) {
            self.0 += ns + std::mem::take(&mut self.2);
        }
        fn tell(&mut self, what: &str) {
            self.1.push(what.into());
        }
        fn stand_still(&mut self) -> ! {
            panic!("it stands still")
        }
    }

    fn channel(scenario: Scenario) -> Channel<MadeUp<Made>> {
        Channel::new(MadeUp::new(scenario, Made(0, vec![], 0)), PAGE, WORDS).unwrap()
    }

    /// The Warden: when it has the word it wants it anew each second, and goes after so many.
    #[derive(Default)]
    struct Warden {
        now: u64,
        asks: u32,
        wrote: Vec<String>,
        slowest: Vec<u64>,
    }

    impl World for Warden {
        fn now(&mut self) -> u64 {
            self.now
        }
        fn wait(&mut self, until: u64) -> Event {
            if self.wrote.is_empty() {
                self.now = until;
                return Event::Time;
            }
            self.now += SECOND / 2;
            if self.asks == 0 {
                return Event::Gone;
            }
            self.asks -= 1;
            Event::Asked
        }
        fn record(&mut self, _: &[u8; 16]) -> bool {
            self.wrote.push("record".into());
            true
        }
        fn ready(&mut self) -> bool {
            self.wrote.push("READY".into());
            true
        }
        fn same(&mut self) -> bool {
            self.wrote.push("SAME".into());
            true
        }
        fn take_back(&mut self) {
            self.wrote.push("back".into());
        }
        fn slowest(&mut self, ms: u64) {
            self.slowest.push(ms);
        }
        fn say(&mut self, _: core::fmt::Arguments) {}
    }

    #[test]
    fn a_scenario_is_one_word_or_none() {
        assert_eq!(Scenario::read(b"good\0"), Some(Scenario(None)));
        for (text, n, then) in [("high", 0, Then::High), ("unsaid", 5, Then::Unsaid), ("refused", 7, Then::Refused), ("silent", 60, Then::Silent), ("stuck", 3600, Then::Stuck), ("still", 9, Then::Still), ("slow", 3, Then::Slow), ("faster", 16, Then::Faster), ("late", 2, Then::Late)] {
            assert_eq!(Scenario::read(format!("{text}-after={n}\0").as_bytes()), Some(Scenario(Some((When::After(n), then)))));
            assert_eq!(Scenario::read(format!("{text}-at={n}\0").as_bytes()), Some(Scenario(Some((When::At(n), then)))));
            assert_eq!(Scenario::read(format!("{text}-into={n}\0").as_bytes()), Some(Scenario(Some((When::Into(n), then)))));
        }
        for text in ["", "\0", "good", "good\0\0", "Good\0", "good \0", "high\0", "high-after=\0", "high-after=3601\0", "high-after=-1\0", "high-after=+1\0", "high-after=01\0", "low-after=1\0", "high-at\0", "high-at=\0", "high-at=3601\0", "low-at=1\0", "high-at-after=1\0", "high-into\0", "high-into=3601\0", "low-into=1\0", "high-after=1 good\0", "high-after=99999999999\0"] {
            assert_eq!(Scenario::read(text.as_bytes()), None, "{text:?}");
        }
        assert_eq!(Scenario::read(b"good\xff\0"), None);
    }

    #[test]
    fn a_pool_slot_can_also_be_withdrawn() {
        let mut w = Warden { asks: 4, ..Warden::default() };
        assert!(board_owner::own_pool(&mut channel(Scenario(None)), &mut w));
        assert_eq!(w.wrote, ["record", "READY", "SAME", "SAME", "SAME", "SAME"]);
        for then in [Then::High, Then::Refused, Then::Silent, Then::Faster] {
            let mut w = Warden { asks: 4, ..Warden::default() };
            assert!(!board_owner::own_pool(&mut channel(Scenario(Some((When::After(3), then)))), &mut w));
            assert_eq!(w.wrote, ["record", "READY", "SAME", "back"]);
        }
        // The highest rate and nothing else.
        let mut c = channel(Scenario(Some((When::After(1), Then::Faster))));
        let (mut a, mut b) = (POOL_QUERY, POOL_QUERY);
        assert_eq!((c.ask(&mut a), c.ask(&mut b)), (Ok(()), Ok(())));
        let unlike: Vec<usize> = (0..a.len()).filter(|&i| a[i] != b[i]).collect();
        assert_eq!((unlike, a[25], a[29], b[29]), (vec![29], 0x30004, 500_000_000, 600_000_000));
    }

    /// Over the owner that a board gets.
    #[test]
    fn a_good_slot_is_vouched_for_until_it_is_not() {
        let mut w = Warden { asks: 500, ..Warden::default() };
        assert!(own(Task::Record, &mut channel(Scenario(None)), &mut w));
        assert_eq!((w.wrote.len(), &w.wrote[..3], w.wrote.last().unwrap().as_str()), (502, &["record".into(), "READY".into(), "SAME".into()][..], "SAME"));
        for then in [Then::High, Then::Unsaid, Then::Refused, Then::Silent, Then::Slow] {
            for n in [0, 1, 2, 9] {
                let mut w = Warden { asks: 500, ..Warden::default() };
                assert!(!own(Task::Record, &mut channel(Scenario(Some((When::After(n), then)))), &mut w));
                let mut want = vec![];
                // Two of them are behind the word.
                if n > 1 {
                    want.extend(["record", "READY"]);
                    want.extend(std::iter::repeat_n("SAME", n as usize - 2));
                }
                want.push("back");
                assert_eq!(w.wrote, want, "{then:?} after {n}");
            }
        }
    }

    /// It is late and right, so it is vouched for; and each takes longer than the one before, as far as the channel waits.
    #[test]
    fn a_firmware_that_takes_its_time() {
        let mut w = Warden { asks: 100, ..Warden::default() };
        assert!(own(Task::Record, &mut channel(Scenario(Some((When::After(3), Then::Late)))), &mut w));
        let grown: Vec<u64> = (0..=87).map(|n| 2_200 + 8 * n).chain([2_900]).collect();
        assert_eq!((w.wrote.len(), w.wrote.last().unwrap().as_str(), w.slowest), (102, "SAME", grown));
        let mut c = channel(Scenario(Some((When::After(1), Then::Late))));
        for late in [0, 2_200, 2_208, 2_216] {
            let mut text = QUERY;
            assert_eq!((c.ask(&mut text), text), (Ok(()), GOOD));
            assert_eq!(c.took() / 1_000_000, late);
        }
    }

    /// One answer of a machine that stood still, and the next one is longer again: the owner is not left without something to say.
    #[test]
    fn a_machine_that_stands_still_for_a_while() {
        let mut firmware = MadeUp::new(Scenario(Some((When::After(0), Then::Late))), Made(0, vec![], 0));
        let mut took = vec![];
        for stands in [0, 0, 226_000_000, 0, 0, 9 * SECOND, 0] {
            firmware.page[..QUERY.len()].copy_from_slice(&QUERY);
            firmware.set(TO, PAGE | 8);
            let asked = firmware.time.0;
            firmware.time.2 = stands;
            while firmware.get(FROM_STATUS) == EMPTY {
                firmware.pause(1_000_000);
            }
            assert_eq!(firmware.get(FROM), PAGE | 8);
            took.push((firmware.time.0 - asked) / 1_000_000);
        }
        // The pause that the machine stood still in was over before the answer was there, but for the one of nine seconds.
        assert_eq!(took, [2_200, 2_208, 2_216, 2_224, 2_232, 9_001, 2_900]);
    }

    /// Good up to that second of the clock, however many answers that were, and wrong from it on.
    #[test]
    fn it_goes_wrong_by_the_clock() {
        for (then, level) in [(Then::Unsaid, 1), (Then::High, 1), (Then::Late, 0)] {
            let mut firmware = MadeUp::new(Scenario(Some((When::At(3), then))), Made(0, vec![], 0));
            for (now, wrong) in [(0, false), (1, false), (SECOND, false), (2 * SECOND, false), (3 * SECOND - 1, false), (3 * SECOND, true), (4 * SECOND, true)] {
                firmware.time.0 = now;
                firmware.page[..QUERY.len()].copy_from_slice(&QUERY);
                firmware.set(TO, PAGE | 8);
                assert_eq!((firmware.page[LEVEL], firmware.asked), (if wrong { level } else { 0 }, (wrong && then == Then::Late).then_some(now)), "{then:?} at {now}");
                firmware.get(FROM);
            }
            assert_eq!((firmware.good, firmware.time.1.len()), (5, (then == Then::High) as usize));
        }
    }

    /// Seconds from the second good answer on, however many there are behind it.
    #[test]
    fn it_goes_wrong_so_long_into_the_word() {
        let mut firmware = MadeUp::new(Scenario(Some((When::Into(3), Then::High))), Made(0, vec![], 0));
        for (now, wrong) in [(0, false), (5 * SECOND, false), (6 * SECOND, false), (8 * SECOND - 1, false), (8 * SECOND, true), (9 * SECOND, true)] {
            firmware.time.0 = now;
            firmware.page[..QUERY.len()].copy_from_slice(&QUERY);
            firmware.set(TO, PAGE | 8);
            assert_eq!(firmware.page[LEVEL], wrong as u32, "at {now}");
            firmware.get(FROM);
        }
    }

    /// The first sentence behind the word's end waits, once, and no other.
    #[test]
    fn a_console_that_makes_it_wait() {
        struct Told<'a>(Warden, &'a RefCell<Vec<&'static str>>);
        impl World for Told<'_> {
            fn now(&mut self) -> u64 {
                self.0.now()
            }
            fn wait(&mut self, until: u64) -> Event {
                self.0.wait(until)
            }
            fn record(&mut self, bytes: &[u8; SIZE]) -> bool {
                assert_eq!(&bytes[..4], b"EMC1");
                self.1.borrow_mut().push("record");
                self.0.record(bytes)
            }
            fn ready(&mut self) -> bool {
                self.1.borrow_mut().push("READY");
                true
            }
            fn same(&mut self) -> bool {
                self.1.borrow_mut().push("SAME");
                true
            }
            fn take_back(&mut self) {
                self.1.borrow_mut().push("back");
            }
            fn slowest(&mut self, _: u64) {}
            fn say(&mut self, _: core::fmt::Arguments) {
                self.1.borrow_mut().push("said");
            }
        }
        for (slow, want) in [
            (true, &["said", "said", "said", "said", "record", "READY", "SAME", "back", "waited", "said", "said", "said", "said", "said"][..]),
            (false, &["said", "said", "said", "said", "record", "READY", "SAME", "back", "said", "said", "said", "said", "said"]),
        ] {
            let list = RefCell::new(vec![]);
            let wait = slow.then_some(|| list.borrow_mut().push("waited"));
            let mut w = Held { warden: Told(Warden { asks: 9, ..Warden::default() }, &list), wait, back: false };
            assert!(!own(Task::Record, &mut channel(Scenario(Some((When::After(3), Then::Slow)))), &mut w));
            assert_eq!(*list.borrow(), want);
        }
    }

    #[test]
    fn another_question_gets_no_answer() {
        let mut other = QUERY;
        other[5] = 1; // another clock
        assert_eq!(channel(Scenario(None)).ask(&mut other), Err(Error::Silent));
    }

    /// Once, and not before the answer that is wrong.
    #[test]
    fn it_says_when_it_goes_wrong() {
        for (then, what) in [(Then::High, "the slot is switched"), (Then::Slow, "the slot is switched"), (Then::Refused, "the question is refused"), (Then::Silent, "no answer comes"), (Then::Stuck, "it stands still"), (Then::Faster, "the highest rate is another one")] {
            let mut firmware = MadeUp::new(Scenario(Some((When::After(2), then))), Made(0, vec![], 0));
            let mut told = vec![];
            for _ in 0..4 {
                firmware.page[..QUERY.len()].copy_from_slice(&QUERY);
                let _ = catch_unwind(AssertUnwindSafe(|| firmware.set(TO, PAGE | 8)));
                told.push(firmware.time.1.len());
            }
            assert_eq!((&told[..], &firmware.time.1[..]), (&[0, 0, 1, 1][..], &[what.to_string()][..]), "{then:?}");
        }
        for then in [Then::Unsaid, Then::Still, Then::Late] {
            let mut firmware = MadeUp::new(Scenario(Some((When::After(0), then))), Made(0, vec![], 0));
            firmware.page[..QUERY.len()].copy_from_slice(&QUERY);
            let _ = catch_unwind(AssertUnwindSafe(|| firmware.set(TO, PAGE | 8)));
            assert!(firmware.time.1.is_empty());
        }
    }

    #[test]
    fn it_goes_wrong_in_the_way_that_was_asked_for() {
        for n in [0, 3] {
            let mut last = vec![];
            for then in [Then::High, Then::Unsaid, Then::Slow, Then::Refused, Then::Silent, Then::Stuck, Then::Still] {
                let mut c = channel(Scenario(Some((When::After(n), then))));
                for _ in 0..n {
                    let mut text = QUERY;
                    assert_eq!((c.ask(&mut text), text), (Ok(()), GOOD));
                }
                let mut text = QUERY;
                last.push((catch_unwind(AssertUnwindSafe(|| c.ask(&mut text))).ok(), text[1], text[LEVEL]));
            }
            assert_eq!(last, [(Some(Ok(())), DONE, 1), (Some(Ok(())), DONE, 1), (Some(Ok(())), DONE, 1), (Some(Err(Error::Refused(REFUSED))), REFUSED, 0), (Some(Err(Error::Silent)), 0, 0), (None, 0, 0), (None, 0, 0)]);
        }
    }
}
