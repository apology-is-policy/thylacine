//! A machine of the tests' own: its clock goes on where something waits, and nowhere else.
use super::*;
use std::collections::VecDeque;

/// A press is told this long after it is made, as the other thread writes it.
const LAG: u64 = 20;
const PAUSE: u64 = 50;
const SERVER: u32 = 17;

type Said = Result<Saved, Unsaved<&'static str>>;

#[derive(Default)]
struct Fake {
    keyless: bool,
    now: u64,
    said: Vec<String>,
    /// When a line with this text is said, somebody presses the button so much later.
    presses_after: VecDeque<(&'static str, u64)>,
    presses: VecDeque<u64>,
    /// A program asks for this end, at this time.
    asked: Option<(u64, End)>,
    up_at: u64,
    /// A panel of the trusted path is open until then, and every line waits for it.
    panel: u64,
    closing: Option<End>,
    /// How many are left for so long after the first hangup, and none after the last of them; the
    /// time stands still for them until the second hangup if `hangs`.
    left: Vec<(u64, u32)>,
    hangs: bool,
    hangups: Vec<(u64, End)>,
    /// So many looks at the state fail; so does the first one after a line with this text.
    blind: u32,
    blind_after: Option<&'static str>,
    /// The answers of the file server, each so long after its question.
    answers: VecDeque<(u64, Said)>,
    owed: Option<(u64, Said)>,
    asks: u32,
    /// So often a wait without a bound comes back with nothing.
    idle: u32,
    /// The server is gone, so much after it saved.
    ends: Option<u64>,
    ended_at: Option<u64>,
    /// It is not there before.
    comes_at: u64,
    gone: bool,
    /// It dies at this time, unasked.
    dies_at: Option<u64>,
    /// It ends with the answer to this question, which is no save.
    dies: Option<u32>,
    /// It has said that it can save nothing more, and says that to every question from then on.
    wedged: bool,
    /// The firmware's refusals, one for each time that it is asked.
    refusals: VecDeque<&'static str>,
    /// When it was said that the file server has stopped.
    stopped: Option<u64>,
    off: Option<End>,
}

impl Fake {
    fn new() -> Fake {
        Fake {
            left: vec![(100, 1)],
            ends: Some(100),
            ..Fake::default()
        }
    }

    fn answering(answers: &[(u64, Said)]) -> Fake {
        Fake {
            answers: answers.iter().cloned().collect(),
            ..Fake::new()
        }
    }

    fn press_after(mut self, line: &'static str, later: u64) -> Fake {
        self.presses_after.push_back((line, later));
        self
    }

    fn pressed(mut self) -> Fake {
        self.presses.push_back(self.now);
        self
    }

    fn told(&self) -> Option<u64> {
        self.presses.front().map(|at| at + LAG)
    }

    fn take_presses(&mut self) {
        while self.told().is_some_and(|at| at <= self.now) {
            self.presses.pop_front();
        }
    }

    /// Carry shutdowns through until the machine is off or nothing more comes.
    fn run(mut self) -> Fake {
        let _ = serve(&mut self);
        self
    }

    fn lines(&self) -> Vec<&str> {
        self.said.iter().map(String::as_str).collect()
    }

    #[track_caller]
    fn says(&self, lines: &[&str]) {
        assert_eq!(self.lines(), lines, "at {} ms", self.now);
    }
}

impl Machine for Fake {
    type Error = &'static str;

    fn button(&self) -> bool {
        !self.keyless
    }

    fn wait(&mut self, asked: bool, up: bool) -> Result<Event, &'static str> {
        assert!(asked || !self.keyless, "nothing could end this wait");
        let press = self.told().map(|at| at.max(self.now));
        let program = self
            .asked
            .filter(|_| asked && self.closing.is_none())
            .map(|(at, _)| at.max(self.now).max(self.up_at));
        let begun = self.closing.filter(|_| asked).map(|_| self.now);
        let started = up.then_some(self.now.max(self.up_at));
        // The first of them, and at the same time in this order.
        let events = [
            (started, Event::Up),
            (press, Event::Press),
            (program, Event::Asked),
            (begun, Event::Asked),
        ];
        let first = events.iter().filter_map(|(at, e)| Some(((*at)?, *e))).min_by_key(|(at, _)| *at);
        let (at, event) = first.ok_or("nothing more comes")?;
        self.now = at;
        match event {
            Event::Press => self.take_presses(),
            Event::Asked if self.closing.is_none() => {
                let (_, end) = self.asked.unwrap();
                self.closing = Some(end);
                self.hangups.push((at, end));
            }
            _ => {}
        }
        Ok(event)
    }

    fn forget(&mut self) -> Result<(), &'static str> {
        assert!(!self.keyless);
        self.take_presses();
        Ok(())
    }

    fn say(&mut self, line: fmt::Arguments<'_>) {
        let line = line.to_string();
        self.now = self.now.max(self.panel);
        if self
            .presses_after
            .front()
            .is_some_and(|(text, _)| line.contains(text))
        {
            let (_, later) = self.presses_after.pop_front().unwrap();
            self.presses.push_back(self.now + later);
        }
        if self.blind_after.is_some_and(|text| line.contains(text)) {
            (self.blind, self.blind_after) = (1, None);
        }
        if line == STOPPED {
            self.stopped = Some(self.now);
        }
        self.said.push(line);
        assert!(
            self.said.len() < 200,
            "it says the same for ever: {:?}",
            &self.said[190..]
        );
    }

    fn now(&mut self) -> Duration {
        Duration::from_millis(self.now)
    }

    fn pause(&mut self) {
        self.now += PAUSE;
    }

    fn state(&mut self) -> Result<State, &'static str> {
        if self.blind > 0 {
            self.blind -= 1;
            return Err("out of memory");
        }
        if self.now < self.up_at {
            return Ok(State::Starting);
        }
        let Some(end) = self.closing else {
            return Ok(State::Open);
        };
        let from = if self.hangs {
            self.hangups.get(1)
        } else {
            self.hangups.first()
        };
        let since = from.map_or(0, |(at, _)| self.now - at);
        Ok(State::Closing(
            end,
            self.left
                .iter()
                .find(|(until, _)| since < *until)
                .map_or(0, |l| l.1),
        ))
    }

    fn until_up(&mut self) -> Result<(), &'static str> {
        self.now = self.now.max(self.up_at);
        Ok(())
    }

    fn hangup(&mut self, end: End) -> Result<(), &'static str> {
        self.closing.get_or_insert(end);
        self.hangups.push((self.now, end));
        Ok(())
    }

    fn halt(&mut self) -> Result<(), &'static str> {
        // As the driver's machine has it: a save that came late stands, and a failure is asked about anew.
        if self
            .owed
            .is_some_and(|(at, said)| at <= self.now && said.is_err())
        {
            self.owed = None;
        }
        if self.owed.is_none() {
            self.asks += 1;
            let (after, said) = match self.no_server() {
                true => (0, Err(Unsaved::Silent("not found"))),
                false if self.wedged => (0, NOTHING_MORE),
                false => self.answers.pop_front().unwrap_or((
                    0,
                    Ok(Saved {
                        server: SERVER,
                        second: false,
                    }),
                )),
            };
            self.owed = Some((self.now.saturating_add(after), said));
        }
        Ok(())
    }

    fn heard(&mut self, limit: Option<Duration>) -> Heard<&'static str> {
        let (at, said) = self.owed.expect("nothing was asked");
        if limit.is_none() && self.idle > 0 {
            self.idle -= 1;
            return Heard::Nothing;
        }
        let press = self
            .told()
            .filter(|_| limit.is_none())
            .map(|p| p.max(self.now));
        let until = limit.map_or(u64::MAX, |d| self.now + d.as_millis() as u64);
        if at <= until && press.is_none_or(|p| at <= p) && at < NEVER {
            self.now = self.now.max(at);
            self.owed = None;
            self.wedged |= said == NOTHING_MORE;
            if said.is_ok() {
                self.ended_at = self.ends.map(|e| self.now + e);
            } else if self.dies == Some(self.asks) {
                self.gone = true;
            }
            return Heard::Answer(said);
        }
        if let Some(p) = press {
            self.now = p;
            self.take_presses();
            return Heard::Press;
        }
        assert!(
            until < u64::MAX,
            "it waits for ever, and nobody can end that: {:?}",
            self.said
        );
        self.now = until;
        Heard::Nothing
    }

    fn no_server(&mut self) -> bool {
        self.gone
            || self.now < self.comes_at
            || [self.ended_at, self.dies_at]
                .iter()
                .flatten()
                .any(|&at| at <= self.now)
    }

    fn runs(&mut self, pid: u32) -> bool {
        assert_eq!(pid, SERVER);
        self.ended_at.is_none_or(|at| at > self.now)
    }

    fn end(&mut self, end: End) -> Option<&'static str> {
        let since = self.stopped.map(|at| self.now - at);
        assert!(since.is_none_or(|ms| ms >= PAUSE), "the card's server has no time for its last line");
        let refused = self.refusals.pop_front();
        if refused.is_none() {
            self.off = Some(end);
        }
        refused
    }
}

const NEVER: u64 = u64::MAX;
const EIO: Said = Err(Unsaved::Failed("I/O error"));
const NOTHING_MORE: Said = Err(Unsaved::Never);
const OK: Said = Ok(Saved {
    server: SERVER,
    second: false,
});

const PRESSED: &str = "the power button was pressed";
const ENDING: &str = "switching off: ending the sessions";
const ENDED: &str = "every session has ended";
const SAVING: &str = "the file server is saving";
const SAVED: &str = "everything is saved";
const STOPPED: &str = "the file server has stopped";
const EIO_STAYS: &str = "the file server did not save: I/O error; the machine stays on";
const EIO_GOES: &str = "the file server did not save: I/O error; going on without it, as asked";
const LAST_TRY: &str = "press the power button to try again; if that fails too, the machine switches off without saving";
const LATE: &str = "the file server has not answered in 30 s; it is still waited for";
const WITHOUT: &str = "press the power button to switch off without saving";
const AGAIN: &str = "press the power button to try again";
const ALREADY: &str = "everything is saved already";
const STARTING: &str = "the machine is still starting; it is shut down when it is up";
const NONE: &str = "no file server is running, so nothing is left to save";
const LOST_STAYS: &str = "the file server has ended without an answer; what it had not saved is lost; the machine stays on";
const UNSEEN_STAYS: &str = "no file server is running; if there was one, what it had not saved is lost; the machine stays on";
const UNSEEN_GOES: &str = "no file server is running; if there was one, what it had not saved is lost; going on without it, as asked";
const LOST_GOES: &str = "the file server has ended without an answer; what it had not saved is lost; going on without it, as asked";

#[test]
fn a_press_ends_the_machine_in_order() {
    let m = Fake::new().pressed().run();
    m.says(&[PRESSED, ENDING, ENDED, SAVING, SAVED, STOPPED]);
    assert_eq!((m.off, m.asks, m.hangups.len()), (Some(End::Off), 1, 1));
}

/// Without a button: a program asks, and nobody can press anything afterwards.
fn keyless(end: End, answers: &[(u64, Said)]) -> Fake {
    Fake {
        keyless: true,
        asked: Some((0, end)),
        ..Fake::answering(answers)
    }
}

const ASKED: &str = "a program asked for it";
const ONCE_MORE: &str = "it is tried again";
const COSTS: &str = "whoever cuts the power before it answers loses what is not saved";

#[test]
fn without_a_button_a_program_ends_the_machine() {
    let m = keyless(End::Off, &[]).run();
    m.says(&[ASKED, ENDING, ENDED, SAVING, SAVED, STOPPED]);
    assert_eq!((m.off, m.asks), (Some(End::Off), 1));
}

#[test]
fn without_a_button_nothing_is_given_up() {
    for (failure, why) in failures().into_iter().filter(|f| f.0 != NOTHING_MORE) {
        let m = keyless(End::Off, &[(0, failure), (0, failure), (0, failure)]).run();
        let stays = format!("{why}; the machine stays on");
        let next = |s: u32| format!("it is tried again in {s} s; whoever cuts the power before loses what is not saved");
        m.says(&[
            ASKED, ENDING, ENDED, SAVING, &stays, &next(60), ONCE_MORE, ENDING, ENDED, SAVING, &stays, &next(120),
            ONCE_MORE, ENDING, ENDED, SAVING, &stays, &next(240), ONCE_MORE, ENDING, ENDED, SAVING, SAVED, STOPPED,
        ]);
        assert_eq!((m.off, m.asks), (Some(End::Off), 4));
        assert!((420_000..425_000).contains(&m.now), "{}", m.now);
    }
    // However long that takes. It never goes on without, and it does not ask more often than once in an hour.
    let m = keyless(End::Off, &[(0, EIO); 20]).run();
    assert_eq!((m.off, m.asks), (Some(End::Off), 21));
    assert!(!m.lines().iter().any(|l| l.contains("going on")));
    assert!(m.lines().iter().filter(|l| l.contains("in 3600 s")).count() == 14, "{:?}", m.lines());
}

#[test]
fn without_a_button_a_slow_answer_is_waited_for() {
    let m = keyless(End::Off, &[(500_000, OK)]).run();
    // After 30, 90, 210 and 450 s: whoever comes to the console later reads it too.
    m.says(&[ASKED, ENDING, ENDED, SAVING, LATE, COSTS, COSTS, COSTS, COSTS, SAVED, STOPPED]);
    assert_eq!((m.off, m.asks), (Some(End::Off), 1));
    // An answer that is no save is one more try's, and it is not said more often than once in an hour.
    let m = keyless(End::Off, &[(24 * 3_600_000, EIO)]).run();
    assert_eq!((m.off, m.asks), (Some(End::Off), 2));
    assert_eq!(m.lines().iter().filter(|l| **l == COSTS).count(), 6 + 23);
    assert!(m.lines().contains(&EIO_STAYS));
}

/// A pool that takes no write any more never takes one again, so another try saves nothing.
#[test]
fn without_a_button_what_nothing_can_save_ends_it() {
    let (stays, goes) = (
        "saving failed, and the file server can save nothing more; the machine stays on",
        "saving failed, and the file server can save nothing more; going on without it",
    );
    for (end, ending, soon) in [
        (End::Off, ENDING, "the machine switches off in 60 s"),
        (End::Reboot, "starting anew: ending the sessions", "the machine starts anew in 60 s"),
    ] {
        let m = keyless(end, &[(0, NOTHING_MORE)]).run();
        m.says(&[ASKED, ending, ENDED, SAVING, stays, soon, ONCE_MORE, ending, ENDED, SAVING, goes]);
        assert_eq!((m.off, m.asks), (Some(end), 2));
    }
    // With one there is somebody to ask, and the next press goes on.
    let m = Fake::answering(&[(0, NOTHING_MORE)]).pressed().press_after(LAST_TRY, 60).run();
    m.says(&[
        PRESSED, ENDING, ENDED, SAVING, stays, LAST_TRY, PRESSED, ENDING, ENDED, SAVING,
        "saving failed, and the file server can save nothing more; going on without it, as asked",
    ]);
    assert_eq!(m.off, Some(End::Off));
}

/// A minute, whatever came before: the next try after three that failed would be 8 minutes away.
#[test]
fn without_a_button_the_last_wait_is_a_minute() {
    for last in [NOTHING_MORE, EIO] {
        let m = Fake {
            dies: (last == EIO).then_some(4),
            ..keyless(End::Off, &[(0, EIO), (0, EIO), (0, EIO), (0, last)])
        }
        .run();
        assert!(m.lines().contains(&"the machine switches off in 60 s"), "{:?}", m.lines());
        assert_eq!(m.off, Some(End::Off));
        assert!((480_000..485_000).contains(&m.now), "{}", m.now);
    }
    // The file server ends ten seconds into a wait of four minutes: nothing is left to wait for.
    let m = Fake { dies_at: Some(190_000), ..keyless(End::Off, &[(0, EIO); 3]) }.run();
    assert!(m.lines().contains(&"it is tried again in 240 s; whoever cuts the power before loses what is not saved"));
    assert!(m.lines().contains(&LOST_STAYS));
    assert!((250_000..255_000).contains(&m.now), "{}", m.now);
}

/// Nobody was told anything by a try that saved nothing because it came to no save.
#[test]
fn without_a_button_a_look_that_fails_warns_of_nothing() {
    for blind in [2, 0] {
        let m = Fake {
            blind,
            blind_after: (blind == 0).then_some(ENDING),
            ..keyless(End::Off, &[(0, EIO)])
        }
        .run();
        assert!(m.lines().iter().any(|l| l.starts_with("the sessions could not be ended")));
        assert!(m.lines().contains(&EIO_STAYS) && m.lines().contains(&SAVED));
        assert!(!m.lines().iter().any(|l| l.contains("going on")), "{:?}", m.lines());
        assert_eq!((m.off, m.asks), (Some(End::Off), 2));
    }
}

/// What the file server took with it is lost, and staying on does not bring it back.
#[test]
fn without_a_button_what_is_lost_already_ends_it() {
    for (end, ending, goes) in [
        (End::Off, ENDING, "the machine switches off in 60 s"),
        (End::Reboot, "starting anew: ending the sessions", "the machine starts anew in 60 s"),
    ] {
        let m = Fake {
            dies: Some(1),
            ..keyless(end, &[(10, EIO)])
        }
        .run();
        m.says(&[
            ASKED, ending, ENDED, SAVING, LOST_STAYS, goes, ONCE_MORE, ending, ENDED,
            "the file server has ended without an answer; what it had not saved is lost; going on without it",
        ]);
        assert_eq!(m.off, Some(end));
    }
    // It fails first, and is gone at the next try: that is said before the machine goes.
    let m = Fake {
        dies: Some(2),
        ..keyless(End::Off, &[(0, EIO), (0, EIO)])
    }
    .run();
    assert_eq!(m.lines().iter().filter(|l| **l == LOST_STAYS).count(), 1);
    assert_eq!((m.off, m.asks), (Some(End::Off), 3));
}

#[test]
fn without_a_button_a_refusal_is_no_end() {
    let m = Fake {
        refusals: ["not supported"; 3].into(),
        ..keyless(End::Off, &[])
    }
    .run();
    let refused = "the machine does not switch itself off (not supported); everything is saved, so it can be switched off by hand";
    assert_eq!(m.lines()[6..12], [refused, "it is tried again in 60 s", ONCE_MORE, ENDING, ENDED, ALREADY]);
    assert_eq!((m.off, m.asks), (Some(End::Off), 1));
    // Nor is a look that fails, when nothing or something has begun.
    for blind in [2, 0] {
        let m = Fake {
            blind,
            blind_after: (blind == 0).then_some(ENDING),
            ..keyless(End::Off, &[])
        }
        .run();
        assert_eq!(m.off, Some(End::Off));
        assert!(m.lines().contains(&"it is tried again in 60 s"));
    }
}

#[test]
fn a_program_asks() {
    let m = Fake {
        asked: Some((5000, End::Reboot)),
        ..Fake::new()
    }
    .run();
    m.says(&[
        "a program asked for it",
        "starting anew: ending the sessions",
        ENDED,
        SAVING,
        SAVED,
        STOPPED,
    ]);
    assert_eq!(
        (m.off, m.hangups.len()),
        (Some(End::Reboot), 1),
        "it is not hung up again"
    );
}

#[test]
fn a_machine_that_starts() {
    let m = Fake {
        up_at: 9000,
        ..Fake::new()
    }
    .pressed()
    .run();
    m.says(&[
        PRESSED,
        "the machine is still starting; it is shut down when it is up",
        ENDING,
        ENDED,
        SAVING,
        SAVED,
        STOPPED,
    ]);
    assert_eq!(m.off, Some(End::Off));
    assert!(m.hangups[0].0 >= 9000);
}

#[test]
fn the_sessions_are_waited_for() {
    let m = Fake {
        left: vec![(1000, 3), (4900, 1)],
        ..Fake::new()
    }
    .pressed()
    .run();
    m.says(&[PRESSED, ENDING, ENDED, SAVING, SAVED, STOPPED]);
    assert_eq!(m.hangups.len(), 1, "not hung up again before 5 s");
    assert!(m.now > 4900);

    let m = Fake {
        left: vec![(300, 2)],
        hangs: true,
        ..Fake::new()
    }
    .pressed()
    .run();
    m.says(&[PRESSED, ENDING, ENDED, SAVING, SAVED, STOPPED]);
    let at: Vec<u64> = m.hangups.iter().map(|h| h.0).collect();
    assert_eq!(at.len(), 2, "hung up again, once");
    assert!((5000..5200).contains(&(at[1] - at[0])), "{at:?}");

    let m = Fake {
        left: vec![(NEVER, 2)],
        ..Fake::new()
    }
    .pressed()
    .run();
    let stuck = "2 home(s), program(s) or file(s) are still in use; going on without them";
    m.says(&[PRESSED, ENDING, stuck, SAVING, SAVED, STOPPED]);
    assert_eq!(
        (m.off, m.hangups.len()),
        (Some(End::Off), 2),
        "and what can be saved is saved"
    );
    assert!((15_000..15_500).contains(&m.now), "{}", m.now);
}

/// Every way in which a save fails, with what is said of it.
fn failures() -> [(Said, &'static str); 5] {
    [
        (EIO, "the file server did not save: I/O error"),
        (
            Err(Unsaved::Failed("no space")),
            "the file server did not save: no space",
        ),
        (
            Err(Unsaved::Never),
            "saving failed, and the file server can save nothing more",
        ),
        (
            Err(Unsaved::NoPid),
            "the file server's halt file holds no pid",
        ),
        (
            Err(Unsaved::Silent("timed out")),
            "the file server does not answer: timed out",
        ),
    ]
}

#[test]
fn nothing_is_lost_before_a_person_knows_of_it() {
    for (failure, why) in failures() {
        let m = Fake::answering(&[(10, failure)]).pressed().run();
        m.says(&[
            PRESSED,
            ENDING,
            ENDED,
            SAVING,
            &format!("{why}; the machine stays on"),
            LAST_TRY,
        ]);
        assert_eq!(m.off, None);
    }
}

#[test]
fn the_next_press_tries_again_first() {
    for (failure, why) in failures().into_iter().filter(|f| f.0 != NOTHING_MORE) {
        let m = Fake::answering(&[(10, failure), (10, OK)])
            .pressed()
            .press_after(LAST_TRY, 60)
            .run();
        let stays = format!("{why}; the machine stays on");
        m.says(&[
            PRESSED, ENDING, ENDED, SAVING, &stays, LAST_TRY, PRESSED, ENDING, ENDED, SAVING,
            SAVED, STOPPED,
        ]);
        assert_eq!((m.off, m.asks), (Some(End::Off), 2));
    }
}

#[test]
fn and_goes_on_without_if_that_fails_too() {
    for (failure, why) in failures() {
        let m = Fake::answering(&[(10, EIO), (10, failure)])
            .pressed()
            .press_after(LAST_TRY, 60)
            .run();
        let goes = format!("{why}; going on without it, as asked");
        m.says(&[
            PRESSED, ENDING, ENDED, SAVING, EIO_STAYS, LAST_TRY, PRESSED, ENDING, ENDED, SAVING,
            &goes,
        ]);
        assert_eq!((m.off, m.asks), (Some(End::Off), 2));
    }
}

#[test]
fn the_line_says_which_end_it_is() {
    let asked = Some((0, End::Reboot));
    let m = Fake {
        asked,
        ..Fake::answering(&[(0, EIO), (0, EIO)])
    }
    .press_after("starts anew without saving", 60)
    .run();
    let last = "press the power button to try again; if that fails too, the machine starts anew without saving";
    assert!(m.lines().contains(&last), "{:?}", m.said);
    assert_eq!(m.off, Some(End::Reboot));
    let m = Fake {
        asked,
        ..Fake::answering(&[(NEVER, OK)])
    }
    .press_after("to start anew without saving", 60)
    .run();
    assert!(
        m.lines()
            .contains(&"press the power button to start anew without saving"),
        "{:?}",
        m.said
    );
    assert_eq!(m.off, Some(End::Reboot));
}

#[test]
fn a_press_from_before_the_line_does_not_answer_it() {
    // Made while the server was asked, and made as the line before it was said.
    for (line, later) in [(SAVING, 5), ("the machine stays on", 0)] {
        let m = Fake::answering(&[(10, EIO), (10, EIO)])
            .pressed()
            .press_after(line, later)
            .run();
        m.says(&[PRESSED, ENDING, ENDED, SAVING, EIO_STAYS, LAST_TRY]);
        assert_eq!(m.off, None);
    }
    for (line, later) in [(SAVING, 5), ("still waited for", 0)] {
        let m = Fake::answering(&[(40_000, EIO)])
            .pressed()
            .press_after(line, later)
            .run();
        m.says(&[
            PRESSED, ENDING, ENDED, SAVING, LATE, WITHOUT, EIO_STAYS, LAST_TRY,
        ]);
        assert_eq!(m.off, None);
    }
}

#[test]
fn a_file_server_that_takes_its_time() {
    let m = Fake::answering(&[(29_000, OK)]).pressed().run();
    m.says(&[PRESSED, ENDING, ENDED, SAVING, SAVED, STOPPED]);
    let m = Fake::answering(&[(100_000, OK)]).pressed().run();
    m.says(&[
        PRESSED, ENDING, ENDED, SAVING, LATE, WITHOUT, SAVED, STOPPED,
    ]);
    assert_eq!(m.off, Some(End::Off), "nobody has to press again");
}

#[test]
fn a_file_server_that_hangs() {
    let goes = "the file server has not answered in 30 s; going on without it, as asked";
    let m = Fake::answering(&[(NEVER, OK)])
        .pressed()
        .press_after(WITHOUT, 7000)
        .run();
    m.says(&[PRESSED, ENDING, ENDED, SAVING, LATE, WITHOUT, goes]);
    assert_eq!(m.off, Some(End::Off));
    // A save that is late has not failed: whoever was told what a failure does is asked all the same.
    let m = Fake::answering(&[(0, EIO), (NEVER, OK)])
        .pressed()
        .press_after(LAST_TRY, 60)
        .press_after(WITHOUT, 7000);
    let m = m.run();
    m.says(&[
        PRESSED, ENDING, ENDED, SAVING, EIO_STAYS, LAST_TRY, PRESSED, ENDING, ENDED, SAVING, LATE,
        WITHOUT, goes,
    ]);
    assert_eq!(m.off, Some(End::Off));
}

#[test]
fn a_second_try_has_all_the_time_it_needs() {
    let m = Fake::answering(&[(0, EIO), (45_000, OK)])
        .pressed()
        .press_after(LAST_TRY, 60)
        .run();
    m.says(&[
        PRESSED, ENDING, ENDED, SAVING, EIO_STAYS, LAST_TRY, PRESSED, ENDING, ENDED, SAVING, LATE,
        WITHOUT, SAVED, STOPPED,
    ]);
    assert_eq!((m.off, m.asks), (Some(End::Off), 2));
    // One that fails in the end does what the console said of it.
    let m = Fake::answering(&[(0, EIO), (45_000, EIO)])
        .pressed()
        .press_after(LAST_TRY, 60)
        .run();
    assert_eq!((m.lines().last(), m.off), (Some(&EIO_GOES), Some(End::Off)));
}

#[test]
fn a_wait_that_comes_back_with_nothing_is_no_press() {
    let m = Fake {
        idle: 3,
        ..Fake::answering(&[(100_000, OK)])
    }
    .pressed()
    .run();
    m.says(&[
        PRESSED, ENDING, ENDED, SAVING, LATE, WITHOUT, SAVED, STOPPED,
    ]);
    assert_eq!(m.idle, 0);
}

#[test]
fn an_answer_that_was_given_up() {
    // It comes while the machine is on without it. A failure is asked about anew, and a save stands.
    for (late, asks) in [(EIO, 2), (OK, 1)] {
        let refusals = ["not supported"].into();
        let m = Fake {
            refusals,
            ..Fake::answering(&[(40_000, late), (10, OK)])
        };
        let m = m
            .pressed()
            .press_after(WITHOUT, 2000)
            .press_after("to try again", 60_000)
            .run();
        assert_eq!(
            &m.lines()[8..],
            [AGAIN, PRESSED, ENDING, ENDED, SAVING, SAVED, STOPPED],
            "{late:?}"
        );
        assert_eq!((m.off, m.asks), (Some(End::Off), asks), "{late:?}");
    }
}

#[test]
fn an_open_panel_holds_up_the_lines_and_not_the_press() {
    let m = Fake {
        panel: 60_000,
        ..Fake::new()
    }
    .pressed()
    .run();
    m.says(&[PRESSED, ENDING, ENDED, SAVING, SAVED, STOPPED]);
    assert_eq!(m.hangups, [(LAG, End::Off)]);
    assert_eq!(m.off, Some(End::Off));
}

#[test]
fn what_has_not_begun_is_still_waited_for() {
    // The state cannot be read; then a program asks.
    let m = Fake {
        blind: 2,
        asked: Some((60_000, End::Off)),
        ..Fake::new()
    }
    .pressed()
    .run();
    m.says(&[
        PRESSED,
        "the sessions could not be ended: out of memory",
        AGAIN,
        "a program asked for it",
        ENDING,
        ENDED,
        SAVING,
        SAVED,
        STOPPED,
    ]);
    assert_eq!(m.off, Some(End::Off));
}

#[test]
fn what_has_begun_is_not_carried_in_a_circle() {
    let m = Fake {
        blind: 2,
        asked: Some((10, End::Off)),
        ..Fake::new()
    }
    .press_after(AGAIN, 60)
    .run();
    m.says(&[
        "a program asked for it",
        "the sessions could not be ended: out of memory",
        AGAIN,
        PRESSED,
        ENDING,
        ENDED,
        SAVING,
        SAVED,
        STOPPED,
    ]);
    let m = Fake {
        asked: Some((10, End::Off)),
        ..Fake::answering(&[(0, EIO)])
    }
    .run();
    assert_eq!(
        m.lines().last(),
        Some(&LAST_TRY),
        "only the button asks for another try"
    );
    let m = Fake::answering(&[(0, EIO)]).pressed().run();
    assert_eq!(m.lines().last(), Some(&LAST_TRY), "after a press too");
}

#[test]
fn a_machine_without_a_file_server() {
    let m = Fake {
        gone: true,
        up_at: 1,
        ..Fake::new()
    }
    .pressed()
    .run();
    m.says(&[PRESSED, ENDING, ENDED, NONE]);
    assert_eq!(m.off, Some(End::Off));
    let m = Fake {
        gone: true,
        up_at: 1,
        refusals: ["not supported"].into(),
        ..Fake::new()
    }
    .pressed()
    .run();
    let by_hand = "the machine does not switch itself off (not supported); nothing is left to save, so it can be switched off by hand";
    m.says(&[PRESSED, ENDING, ENDED, NONE, by_hand, AGAIN]);
}

#[test]
fn a_file_server_that_ends_without_an_answer() {
    // Under the question: what it held is lost, and a person hears of it before the machine is off.
    let m = Fake {
        dies: Some(1),
        ..Fake::answering(&[(10, EIO)])
    }
    .pressed()
    .press_after(WITHOUT, 60)
    .run();
    m.says(&[
        PRESSED, ENDING, ENDED, SAVING, LOST_STAYS, WITHOUT, PRESSED, ENDING, ENDED, LOST_GOES,
    ]);
    assert_eq!(m.off, Some(End::Off));
    // At the second try, which was said to be the last.
    let m = Fake {
        dies: Some(2),
        ..Fake::answering(&[(0, EIO), (10, EIO)])
    };
    let m = m.pressed().press_after(LAST_TRY, 60).run();
    m.says(&[
        PRESSED, ENDING, ENDED, SAVING, EIO_STAYS, LAST_TRY, PRESSED, ENDING, ENDED, SAVING,
        LOST_GOES,
    ]);
    assert_eq!(m.off, Some(End::Off));
    // The firmware refuses: it is not said that everything is saved.
    let refusals = ["no", "no"].into();
    let m = Fake {
        dies: Some(1),
        refusals,
        ..Fake::answering(&[(10, EIO)])
    }
    .pressed()
    .press_after(WITHOUT, 60)
    .run();
    assert_eq!(
        m.lines()[10],
        "the machine does not switch itself off (no); it can only be switched off by hand"
    );
}

#[test]
fn a_file_server_that_ends_unasked() {
    // While the sessions end, when it has the most to write; long before the press; in both, a person
    // hears of it before the machine is off.
    for (dies_at, press) in [(60, 0), (1_000, 5_000)] {
        let m = Fake {
            dies_at: Some(dies_at),
            presses: [press].into(),
            ..Fake::new()
        };
        let m = m.press_after(WITHOUT, 60).run();
        m.says(&[
            PRESSED, ENDING, ENDED, LOST_STAYS, WITHOUT, PRESSED, ENDING, ENDED, LOST_GOES,
        ]);
        assert_eq!(m.off, Some(End::Off));
    }
}

/// The driver is started before the file server. One that comes, takes writes and ends before anybody asks for
/// anything is not one that never was.
#[test]
fn a_file_server_that_came_after_the_driver_and_is_gone() {
    let there = |comes_at, dies_at| Fake {
        up_at: 1_000,
        comes_at,
        dies_at: Some(dies_at),
        ..Fake::new()
    };
    let m = Fake { presses: [5_000].into(), ..there(500, 2_000) }.press_after(WITHOUT, 60).run();
    m.says(&[
        PRESSED, ENDING, ENDED, LOST_STAYS, WITHOUT, PRESSED, ENDING, ENDED, LOST_GOES,
    ]);
    // The press comes during the start, and it ends while the sessions do.
    let m = Fake { presses: [600].into(), ..there(800, 1_050) }.press_after(WITHOUT, 60).run();
    m.says(&[
        PRESSED, STARTING, ENDING, ENDED, LOST_STAYS, WITHOUT, PRESSED, ENDING, ENDED, LOST_GOES,
    ]);
    // Without a button.
    let m = Fake { keyless: true, asked: Some((5_000, End::Off)), ..there(500, 2_000) }.run();
    assert_eq!(m.lines()[..5], [ASKED, ENDING, ENDED, LOST_STAYS, "the machine switches off in 60 s"]);
    assert!(m.off == Some(End::Off) && m.now >= 65_000);
    // One that is there is asked, however late it came.
    let m = Fake { up_at: 1_000, comes_at: 900, presses: [5_000].into(), ..Fake::new() }.run();
    m.says(&[PRESSED, ENDING, ENDED, SAVING, SAVED, STOPPED]);
}

/// The limit of that: nobody looks between the driver's start and the end of the machine's. One that comes and
/// ends in between leaves nothing that tells of it. A moment longer, and it is known.
#[test]
fn a_file_server_that_came_and_went_unseen() {
    let there = |dies_at| Fake {
        up_at: 1_000,
        comes_at: 500,
        dies_at: Some(dies_at),
        presses: [5_000].into(),
        ..Fake::new()
    };
    let m = there(1_000).run();
    m.says(&[PRESSED, ENDING, ENDED, NONE]);
    assert_eq!(m.off, Some(End::Off));
    let m = there(1_001).press_after(WITHOUT, 60).run();
    assert_eq!(m.lines()[3], LOST_STAYS);
    // A press during the start is a look.
    let m = Fake { presses: [600].into(), ..there(900) }.press_after(WITHOUT, 60).run();
    assert_eq!(m.lines()[..4], [PRESSED, STARTING, ENDING, ENDED]);
    assert_eq!(m.lines()[4], LOST_STAYS);
}

/// A driver that is started anew cannot know what was before it.
#[test]
fn a_driver_that_came_too_late_says_what_it_does_not_know() {
    let m = Fake { gone: true, ..Fake::new() }.pressed().press_after(WITHOUT, 60).run();
    m.says(&[
        PRESSED, ENDING, ENDED, UNSEEN_STAYS, WITHOUT, PRESSED, ENDING, ENDED, UNSEEN_GOES,
    ]);
    assert_eq!(m.off, Some(End::Off));
    // The shutdown has begun already.
    let m = Fake { gone: true, keyless: true, closing: Some(End::Off), ..Fake::new() }.run();
    m.says(&[
        ASKED, ENDING, ENDED, UNSEEN_STAYS, "the machine switches off in 60 s", ONCE_MORE, ENDING, ENDED,
        "no file server is running; if there was one, what it had not saved is lost; going on without it",
    ]);
    // What the machine is doing cannot be read.
    let m = Fake { gone: true, blind: 1, ..Fake::new() }.pressed().press_after(WITHOUT, 60).run();
    assert_eq!(m.lines()[3], UNSEEN_STAYS);
    // A file server that it finds is one that it knows.
    let m = Fake { dies_at: Some(1_000), presses: [2_000].into(), ..Fake::new() }.press_after(WITHOUT, 60).run();
    assert_eq!(m.lines()[3], LOST_STAYS);
}

#[test]
fn what_is_saved_stays_saved() {
    // The server hangs in its end and the firmware refuses: the next try asks for no second save.
    let m = Fake {
        ends: None,
        refusals: ["no", "no"].into(),
        ..Fake::new()
    };
    let m = m.pressed().press_after(AGAIN, 60).run();
    let by_hand = "the machine does not switch itself off (no); everything is saved, so it can be switched off by hand";
    m.says(&[
        PRESSED,
        ENDING,
        ENDED,
        SAVING,
        SAVED,
        "the file server did not end; going on without it",
        by_hand,
        AGAIN,
        PRESSED,
        ENDING,
        ENDED,
        ALREADY,
        by_hand,
        AGAIN,
    ]);
    assert_eq!(m.asks, 1);
}

#[test]
fn a_file_server_that_does_not_end() {
    let m = Fake {
        ends: None,
        ..Fake::new()
    }
    .pressed()
    .run();
    m.says(&[
        PRESSED,
        ENDING,
        ENDED,
        SAVING,
        SAVED,
        "the file server did not end; going on without it",
    ]);
    assert_eq!(m.off, Some(End::Off));
    assert!((20_000..20_500).contains(&m.now), "{}", m.now);
}

#[test]
fn a_firmware_that_refuses() {
    let m = Fake {
        refusals: ["not supported"].into(),
        ..Fake::new()
    }
    .pressed()
    .press_after(AGAIN, 60)
    .run();
    m.says(&[
        PRESSED, ENDING, ENDED, SAVING, SAVED, STOPPED,
        "the machine does not switch itself off (not supported); everything is saved, so it can be switched off by hand",
        AGAIN, PRESSED, ENDING, ENDED, ALREADY,
    ]);
    let refusals = ["not supported"].into();
    let m = Fake {
        refusals,
        ..Fake::answering(&[(0, EIO), (0, EIO), (0, EIO)])
    };
    let m = m
        .pressed()
        .press_after(LAST_TRY, 60)
        .press_after("to try again", 60)
        .run();
    m.says(&[
        PRESSED, ENDING, ENDED, SAVING, EIO_STAYS, LAST_TRY, PRESSED, ENDING, ENDED, SAVING, EIO_GOES,
        "the machine does not switch itself off (not supported); it can only be switched off by hand", AGAIN,
        PRESSED, ENDING, ENDED, SAVING, EIO_GOES,
    ]);
    assert_eq!(
        (m.off, m.asks),
        (Some(End::Off), 3),
        "a save is still tried first"
    );
}

#[test]
fn only_the_line_just_said_counts() {
    // The second press comes to no save, and says no more than to try again: the third one is asked again.
    let m = Fake {
        blind_after: Some(LAST_TRY),
        ..Fake::answering(&[(0, EIO), (0, EIO)])
    };
    let m = m
        .pressed()
        .press_after(LAST_TRY, 60)
        .press_after(AGAIN, 60)
        .run();
    m.says(&[
        PRESSED,
        ENDING,
        ENDED,
        SAVING,
        EIO_STAYS,
        LAST_TRY,
        PRESSED,
        "the sessions could not be ended: out of memory",
        AGAIN,
        PRESSED,
        ENDING,
        ENDED,
        SAVING,
        EIO_STAYS,
        LAST_TRY,
    ]);
    assert_eq!(m.off, None);
}

#[test]
fn what_a_try_came_to() {
    let served = Before {
        served: Served::Seen,
        ..Before::default()
    };
    let unknown = Before {
        served: Served::Unknown,
        ..Before::default()
    };
    let (told, saved) = (
        Before {
            told: true,
            ..served
        },
        Before {
            saved: true,
            ..served
        },
    );
    let refused = |answers| Fake {
        refusals: ["no"].into(),
        ..Fake::answering(answers)
    };
    let gone = || Fake {
        gone: true,
        ..Fake::new()
    };
    for (mut m, before, stays, after) in [
        (Fake::new(), Before::default(), None, true),
        (refused(&[]), told, Some(Stays::Begun), true),
        (refused(&[(0, EIO)]), told, Some(Stays::Left), false),
        (
            Fake::answering(&[(0, EIO)]),
            Before::default(),
            Some(Stays::Unsaved(End::Off)),
            false,
        ),
        (
            Fake {
                dies: Some(1),
                ..Fake::answering(&[(0, EIO)])
            },
            Before::default(),
            Some(Stays::Lost(End::Off)),
            false,
        ),
        (
            Fake {
                dies_at: Some(60),
                ..Fake::new()
            },
            Before::default(),
            Some(Stays::Lost(End::Off)),
            false,
        ),
        (gone(), Before::default(), None, false),
        (gone(), served, Some(Stays::Lost(End::Off)), false),
        (gone(), unknown, Some(Stays::Lost(End::Off)), false),
        (Fake::new(), unknown, None, true),
        (gone(), told, None, false),
        (gone(), saved, None, true),
        (
            Fake {
                blind: 1,
                ..Fake::new()
            },
            served,
            Some(Stays::Open),
            false,
        ),
        (
            Fake {
                blind_after: Some(ENDING),
                ..Fake::new()
            },
            Before::default(),
            Some(Stays::Begun),
            false,
        ),
    ] {
        let (mut b, served) = (before, if m.gone { before.served } else { Served::Seen });
        assert_eq!(
            carry(&mut m, "somebody asked", &mut b),
            stays,
            "{:?}",
            m.said
        );
        assert_eq!(
            b,
            Before {
                told: before.told,
                served,
                saved: after
            },
            "{:?}",
            m.said
        );
    }
}

#[test]
fn the_answers_to_halt() {
    use Answer::*;
    let saved = |second| Ok(super::Saved { server: 5, second });
    for (answers, want) in [
        (&[Saved][..], saved(false)),
        (&[Failed(1), Saved], saved(true)),
        (&[Failed(1), Wedged], Err(Unsaved::Never)),
        (&[Wedged], Err(Unsaved::Never)),
        (&[Failed(1), Failed(2)], Err(Unsaved::Failed(2))),
        (&[Failed(1), Other(2)], Err(Unsaved::Failed(2))),
        (&[Other(1)], Err(Unsaved::Failed(1))),
    ] {
        let mut left = answers.iter();
        assert_eq!(
            request(5, || *left.next().expect("asked too often")),
            want,
            "{answers:?}"
        );
        assert_eq!(left.len(), 0, "{answers:?}: not asked again");
    }
}

#[test]
fn a_save_at_the_second_try() {
    let m = Fake::answering(&[(
        0,
        Ok(Saved {
            server: SERVER,
            second: true,
        }),
    )])
    .pressed()
    .run();
    let second = "everything is saved, at the second try; if a file was damaged before, its last write is lost";
    m.says(&[PRESSED, ENDING, ENDED, SAVING, second, STOPPED]);
    assert_eq!(m.off, Some(End::Off));
}

/// The Mac app shows a person what the button does next only if it knows the words.
#[test]
fn the_app_knows_what_the_button_does() {
    let app = include_str!("../../../../macrunner/app/src/stuck.rs");
    for stays in [Stays::Open, Stays::Begun, Stays::Left].into_iter().chain(
        [End::Off, End::Reboot]
            .into_iter()
            .flat_map(|e| [Stays::Unsaved(e), Stays::Lost(e)]),
    ) {
        assert!(
            app.contains(&format!("    \"{}\",\n", stays.next())),
            "{stays:?}"
        );
    }
}
