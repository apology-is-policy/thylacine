use super::*;

/// The Warden ends at `at` with `with`, or is lost there.
struct Made {
    starts: bool,
    at: u64,
    with: Option<i32>,
    now: u64,
    pause: u64,
    started: u32,
    said: Vec<String>,
}

impl Made {
    fn new(at: u64, with: Option<i32>) -> Self {
        Made { starts: true, at, with, now: 7 * SECOND, pause: SECOND / 10, started: 0, said: vec![] }
    }
    fn run(mut self) -> Self {
        once(&mut self);
        self
    }
}

impl World for Made {
    fn start(&mut self) -> bool {
        self.started += 1;
        self.starts
    }
    fn look(&mut self) -> Seen {
        assert!(self.started == 1 && self.starts, "there is nothing to look at");
        match self.with {
            _ if self.now < self.at => Seen::Runs,
            Some(n) => Seen::Ended(n),
            None => Seen::Lost,
        }
    }
    fn now(&mut self) -> u64 {
        self.now
    }
    fn pause(&mut self) {
        self.now += self.pause;
        assert!(self.now < 500 * SECOND, "it waits for ever");
    }
    fn say(&mut self, what: Arguments) {
        self.said.push(what.to_string());
    }
}

const FIRST: &str = "this machine runs from memory. The Warden is started once, and nothing else.";
const LAST: &str = "nothing else comes. The power can be cut.";

#[test]
fn it_says_how_the_warden_ended() {
    for (with, line) in [
        (Some(0), "the Warden has ended with 0. The look is complete."),
        (Some(1), "the Warden has ended with 1. The look is NOT complete."),
        (Some(-9), "the Warden has ended with -9. The look is NOT complete."),
        (None, "nobody can say how the Warden ended. The look is NOT complete."),
    ] {
        let w = Made::new(68 * SECOND, with).run();
        assert_eq!((w.said, w.started, w.now), (vec![FIRST.into(), line.into(), LAST.into()], 1, 68 * SECOND));
    }
}

#[test]
fn it_waits_ninety_seconds_and_no_longer() {
    let end = 97 * SECOND;
    let w = Made::new(end - 1, Some(0)).run();
    assert_eq!(w.said[1], "the Warden has ended with 0. The look is complete.");
    let w = Made::new(end + 1, Some(0)).run();
    assert_eq!((w.said, w.now), (vec![FIRST.into(), "the Warden still runs after 90 s and is left alone. The look is NOT complete.".into(), LAST.into()], end));
}

#[test]
fn an_end_that_is_seen_late_is_an_end() {
    let w = Made { pause: 200 * SECOND, ..Made::new(20 * SECOND, Some(0)) }.run();
    assert_eq!(w.said[1], "the Warden has ended with 0. The look is complete.");
}

#[test]
fn a_warden_that_does_not_start_is_not_waited_for() {
    let w = Made { starts: false, ..Made::new(0, Some(0)) }.run();
    assert_eq!((w.said, w.started, w.now), (vec![FIRST.into(), "the Warden cannot be started.".into(), LAST.into()], 1, 7 * SECOND));
}
