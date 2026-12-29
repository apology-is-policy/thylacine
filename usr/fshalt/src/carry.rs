//! Carrying a shutdown through (docs/POWER-DESIGN.md section 5), apart from the machine it is done to:
//! end the sessions, wait until every home is unmounted, have the file server write out what it holds
//! and stop, switch the machine off. A save that fails keeps the machine on, and the console says why
//! and what the next press does; that press tries again, and goes on without the save if it fails too.
//! On a machine without a button nobody can agree to that, so it tries again by itself and never goes on
//! without a save that could still be made. What nothing can save any more it says, and goes on a minute later. `device` has the machine, for the driver; the tests here have
//! one of their own.

use crate::{End, State};
use core::fmt::{self, Display};
use core::time::Duration;

/// Longer than a login waits for a home that something holds, before it ends the home's server.
pub const SESSIONS_WAIT: Duration = Duration::from_secs(15);
pub const SESSIONS_AGAIN: Duration = Duration::from_secs(5);
/// A save that takes longer goes on, but whoever is there hears of it and may go on without it.
pub const ANSWER_WAIT: Duration = Duration::from_secs(30);
pub const SERVER_WAIT: Duration = Duration::from_secs(20);
/// Without a button, so long until the first new try, and twice as long each time up to the longest.
pub const NEXT_TRY: Duration = Duration::from_secs(60);
pub const NEXT_TRY_LONGEST: Duration = Duration::from_secs(60 * 60);
const LOOK_AGAIN: Duration = Duration::from_secs(1);

/// What the file server says to `halt`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Answer<E> {
    /// Everything answered so far is on the disk, and it stops.
    Saved,
    /// A write failed, now or before. Another try may do more.
    Failed(E),
    /// It can write nothing more, now or later.
    Wedged,
    /// Anything else, no answer among them.
    Other(E),
}

/// Why a machine stays on after a shutdown went as far as it could.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Stays {
    /// Nothing has begun: the sessions could not be ended.
    Open,
    /// It has begun and is not at its end. Nothing is lost.
    Begun,
    /// What the file server holds is not saved.
    Unsaved(End),
    /// What is not saved is lost: the file server has ended, or can save nothing more and nobody could press a button.
    Lost(End),
    /// It went on without a save, and the machine did not switch itself off.
    Left,
}

impl Stays {
    /// Whether whoever reads the console knows that the next try goes on without a save that fails.
    pub fn told(self) -> bool {
        !matches!(self, Stays::Open | Stays::Begun)
    }

    /// What the button does next.
    pub fn next(self) -> &'static str {
        match self {
            Stays::Unsaved(End::Off) => {
                "try again; if that fails too, the machine switches off without saving"
            }
            Stays::Unsaved(End::Reboot) => {
                "try again; if that fails too, the machine starts anew without saving"
            }
            Stays::Lost(end) => without(end),
            Stays::Open | Stays::Begun | Stays::Left => "try again",
        }
    }
}

/// Why it is not known that everything is on the disk.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Unsaved<E> {
    /// The file server could not be asked.
    Silent(E),
    /// It said something that names no process.
    NoPid,
    /// It can write nothing more, now or later.
    Never,
    /// Its answer, which was no other one the second time.
    Failed(E),
    /// None came in time.
    Late,
    /// It ended, and gave none.
    Ended,
    /// There is none, and nobody has looked since the start whether there was one.
    Unseen,
}

impl<E: Display> Display for Unsaved<E> {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Unsaved::Silent(e) => write!(f, "the file server does not answer: {}", e),
            Unsaved::NoPid => write!(f, "the file server's halt file holds no pid"),
            Unsaved::Never => write!(
                f,
                "saving failed, and the file server can save nothing more"
            ),
            Unsaved::Failed(e) => write!(f, "the file server did not save: {}", e),
            Unsaved::Late => write!(
                f,
                "the file server has not answered in {} s",
                ANSWER_WAIT.as_secs()
            ),
            Unsaved::Ended => write!(
                f,
                "the file server has ended without an answer; what it had not saved is lost"
            ),
            Unsaved::Unseen => write!(
                f,
                "no file server is running; if there was one, what it had not saved is lost"
            ),
        }
    }
}

/// Everything is on the disk, and the server stops.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Saved {
    /// The server's process.
    pub server: u32,
    /// Only the second request went through.
    pub second: bool,
}

/// What was heard first.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Heard<E> {
    Answer(Result<Saved, Unsaved<E>>),
    Press,
    Nothing,
}

/// What a wait ended with.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Event {
    /// The machine has started: its file server is there, if it has one.
    Up,
    Press,
    /// A program asks for the end.
    Asked,
}

/// The machine that is shut down, and the button on it.
pub trait Machine {
    type Error: Copy + Display;

    /// Whether there is a button that anybody could press.
    fn button(&self) -> bool;
    /// Wait for a press, if there is a button, for a program that asks for the end, if `asked` is, and for
    /// the end of the start, if `up` is. That comes first.
    fn wait(&mut self, asked: bool, up: bool) -> Result<Event, Self::Error>;
    /// Forget every press that `wait` could tell now.
    fn forget(&mut self) -> Result<(), Self::Error>;
    /// One line for the console: no session is left to read it, and no log can be written. It returns
    /// when the line is said, and that is after an open panel of the trusted path.
    fn say(&mut self, line: fmt::Arguments<'_>);

    /// The time since some moment.
    fn now(&mut self) -> Duration;
    /// Long enough for a press that was made before to be told, and short for a person.
    fn pause(&mut self);

    fn state(&mut self) -> Result<State, Self::Error>;
    /// Return when a machine that is starting is up.
    fn until_up(&mut self) -> Result<(), Self::Error>;
    /// End the sessions, for this end of the machine.
    fn hangup(&mut self, end: End) -> Result<(), Self::Error>;

    /// Ask the file server to save and stop, without waiting for its answer. Nothing is asked while
    /// an answer is still owed.
    fn halt(&mut self) -> Result<(), Self::Error>;
    /// The answer to `halt`, which is waited for as long as this. None: for ever, or until a press.
    fn heard(&mut self, limit: Option<Duration>) -> Heard<Self::Error>;
    /// Whether there is no file server any more.
    fn no_server(&mut self) -> bool;
    /// Whether this process still runs.
    fn runs(&mut self, pid: u32) -> bool;

    /// The end itself. None: the machine is off. It is not when there is an answer.
    fn end(&mut self, end: End) -> Option<Self::Error>;
}

macro_rules! say {
    ($m:expr, $($a:tt)*) => { $m.say(format_args!($($a)*)) };
}

/// Whether there is a file server, or was one. If there is none any more, it has ended, and only an answer of
/// its own says that it had saved.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum Served {
    /// None at any look, and there was one while the machine started and one when it was up.
    #[default]
    Never,
    Seen,
    /// None at any look, and the first one was after the start.
    Unknown,
}

/// What the tries before came to, as far as the next one has to know.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Before {
    /// Whoever reads the console was told that this try goes on without a save that fails.
    pub told: bool,
    pub served: Served,
    /// It has saved and was stopping: nothing is left that a later failure could lose.
    pub saved: bool,
}

impl Before {
    fn look<M: Machine>(&mut self, m: &mut M) {
        if !m.no_server() {
            self.served = Served::Seen;
        }
    }
}

/// Carry every shutdown through that a press or a program asks for, until the machine is off.
pub fn serve<M: Machine>(m: &mut M) -> Result<(), M::Error> {
    // A shutdown that has begun and is not at its end stays begun: from then on only the button asks.
    // A driver that was started anew has told nobody yet that the next failure loses something.
    // It is started before the file server is, and may be started anew at any time. One that ends in
    // between leaves nothing that tells of it.
    let mut up = !matches!(m.state(), Ok(State::Starting));
    let (mut begun, mut before) = (
        false,
        Before {
            served: if up { Served::Unknown } else { Served::Never },
            ..Before::default()
        },
    );
    before.look(m);
    let (mut again, mut rest) = (false, NEXT_TRY);
    loop {
        let event = if again { Event::Asked } else { m.wait(!begun, !up)? };
        if event == Event::Up {
            up = true;
            before.look(m);
            continue;
        }
        let pressed = event == Event::Press;
        let who = if again {
            "it is tried again"
        } else if pressed {
            "the power button was pressed"
        } else {
            "a program asked for it"
        };
        let Some(stays) = carry(m, who, &mut before) else {
            return Ok(());
        };
        begun |= !pressed || stays != Stays::Open;
        if m.button() {
            before.told = stays.told();
            invite(m, stays.next())?;
        } else {
            // What is lost already is no reason to stay on. Anything else could still be saved.
            before.told = matches!(stays, Stays::Lost(_));
            again = true;
            if matches!(stays, Stays::Lost(_)) {
                wait_for_the_next(m, stays, NEXT_TRY);
            } else {
                wait_for_the_next(m, stays, rest);
                rest = (rest * 2).min(NEXT_TRY_LONGEST);
            }
        }
    }
}

fn wait_for_the_next<M: Machine>(m: &mut M, stays: Stays, rest: Duration) {
    let start = m.now();
    match stays {
        Stays::Lost(end) => say!(
            m,
            "the machine {} in {} s",
            if end == End::Off { "switches off" } else { "starts anew" },
            rest.as_secs()
        ),
        Stays::Unsaved(_) => say!(
            m,
            "it is tried again in {} s; whoever cuts the power before loses what is not saved",
            rest.as_secs()
        ),
        Stays::Open | Stays::Begun | Stays::Left => {
            say!(m, "it is tried again in {} s", rest.as_secs())
        }
    }
    let mut look = LOOK_AGAIN;
    while m.now().saturating_sub(start) < rest {
        m.pause();
        // One that ends meanwhile leaves nothing to wait for.
        if matches!(stays, Stays::Unsaved(_)) && m.now().saturating_sub(start) >= look {
            if m.no_server() {
                return;
            }
            look += LOOK_AGAIN;
        }
    }
}

/// Say what the button does next. A press from before that line does not answer it.
fn invite<M: Machine>(m: &mut M, what: &str) -> Result<(), M::Error> {
    say!(m, "press the power button to {}", what);
    m.pause();
    m.forget()
}

/// One try: the shutdown that has begun, or a new one. `who` asks for it. None: the machine is off.
pub fn carry<M: Machine>(m: &mut M, who: &str, before: &mut Before) -> Option<Stays> {
    // It has the most to do while the sessions end, and may not live through it.
    before.look(m);
    let mut closing = false;
    let end = match close_sessions(m, who, before, &mut closing) {
        Ok(end) => end,
        Err(e) => {
            say!(m, "the sessions could not be ended: {}", e);
            return Some(if closing { Stays::Begun } else { Stays::Open });
        }
    };
    let saved = save(m, *before, end);
    before.saved |= matches!(saved, Ok(Kept::Everything));
    if let Err((why, asked)) = &saved {
        if !asked {
            say!(m, "{}; the machine stays on", why);
            let lost = match why {
                Unsaved::Ended | Unsaved::Unseen => true,
                Unsaved::Never => !m.button(),
                _ => false,
            };
            return Some(if lost {
                Stays::Lost(end)
            } else {
                Stays::Unsaved(end)
            });
        }
        let asked = if m.button() { ", as asked" } else { "" };
        say!(m, "{}; going on without it{}", why, asked);
    }
    let refused = m.end(end)?;
    say!(
        m,
        "the machine does not switch itself off ({}); {}",
        refused,
        match &saved {
            Ok(Kept::Everything) => "everything is saved, so it can be switched off by hand",
            Ok(Kept::Nothing) => "nothing is left to save, so it can be switched off by hand",
            Err(_) => "it can only be switched off by hand",
        }
    );
    Some(if saved.is_ok() {
        Stays::Begun
    } else {
        Stays::Left
    })
}

/// End the sessions, unless that has begun, and wait until the homes are unmounted and what the
/// kernel writes for ended programs is written. `closing` is set once that has begun.
fn close_sessions<M: Machine>(
    m: &mut M,
    who: &str,
    before: &mut Before,
    closing: &mut bool,
) -> Result<End, M::Error> {
    let mut unsaid = Some(who);
    let begun = begin(m, before, &mut unsaid);
    name(m, &mut unsaid);
    let (end, mut left) = begun?;
    *closing = true;
    say!(
        m,
        "{}: ending the sessions",
        if end == End::Off {
            "switching off"
        } else {
            "starting anew"
        }
    );
    let start = m.now();
    let mut again = false;
    while left != 0 {
        let waited = m.now().saturating_sub(start);
        if waited >= SESSIONS_WAIT {
            say!(
                m,
                "{} home(s), program(s) or file(s) are still in use; going on without them",
                left
            );
            return Ok(end);
        }
        // Asked again, the kernel no longer waits for a program that hangs in its last close.
        if waited >= SESSIONS_AGAIN && !again {
            again = true;
            if let Err(e) = m.hangup(end) {
                say!(m, "the sessions could not be ended a second time: {}", e);
            }
        }
        m.pause();
        if let State::Closing(_, n) = m.state()? {
            left = n;
        }
    }
    say!(m, "every session has ended");
    Ok(end)
}

/// Have the sessions ended, unless they are being ended. That comes before the first line, which an
/// open panel of the trusted path holds up: a press acts at once.
fn begin<M: Machine>(
    m: &mut M,
    before: &mut Before,
    unsaid: &mut Option<&str>,
) -> Result<(End, u32), M::Error> {
    loop {
        match m.state()? {
            State::Closing(end, left) => return Ok((end, left)),
            State::Open => m.hangup(End::Off)?,
            State::Starting => {
                name(m, unsaid);
                say!(
                    m,
                    "the machine is still starting; it is shut down when it is up"
                );
                m.until_up()?;
                before.look(m);
            }
        }
    }
}

/// Say who asked, once.
fn name<M: Machine>(m: &mut M, unsaid: &mut Option<&str>) {
    if let Some(who) = unsaid.take() {
        say!(m, "{}", who);
    }
}

/// What a file server that has stopped leaves behind.
enum Kept {
    Everything,
    /// There was none.
    Nothing,
}

/// Have the file server write out what it holds and stop, and wait for its end. The error has why not
/// everything is known to be on the disk, and whether a person wants to go on without it.
fn save<M: Machine>(
    m: &mut M,
    before: Before,
    end: End,
) -> Result<Kept, (Unsaved<M::Error>, bool)> {
    if before.saved {
        say!(m, "everything is saved already");
        return Ok(Kept::Everything);
    }
    // The kernel takes the names of a process when that ends, and nothing takes them before.
    let none = m.no_server();
    if !none {
        say!(m, "the file server is saving");
    }
    let saved = match ask(m, end) {
        Ok(saved) => saved,
        Err(_) if none && before.served == Served::Never => {
            say!(m, "no file server is running, so nothing is left to save");
            return Ok(Kept::Nothing);
        }
        Err((why, pressed)) => {
            return Err((
                if !(none || m.no_server()) {
                    why
                } else if before.served == Served::Unknown {
                    Unsaved::Unseen
                } else {
                    Unsaved::Ended
                },
                pressed || before.told,
            ));
        }
    };
    if saved.second {
        say!(m, "everything is saved, at the second try; if a file was damaged before, its last write is lost");
    } else {
        say!(m, "everything is saved");
    }
    let start = m.now();
    while m.runs(saved.server) {
        if m.now().saturating_sub(start) >= SERVER_WAIT {
            say!(m, "the file server did not end; going on without it");
            return Ok(Kept::Everything);
        }
        m.pause();
    }
    say!(m, "the file server has stopped");
    // On a card its server says then how the slot did. Nobody else waits for that line, and the power would cut it off.
    m.pause();
    Ok(Kept::Everything)
}

/// Ask the file server to save, and wait for its answer: for ever, unless a press gives it up. That
/// press comes after a line which says what it does, so it is the error's second half.
fn ask<M: Machine>(m: &mut M, end: End) -> Result<Saved, (Unsaved<M::Error>, bool)> {
    m.halt().map_err(|e| (Unsaved::Silent(e), false))?;
    let mut heard = m.heard(Some(ANSWER_WAIT));
    if !matches!(heard, Heard::Answer(_)) {
        say!(m, "{}; it is still waited for", Unsaved::<M::Error>::Late);
        if m.button() {
            invite(m, without(end)).map_err(|e| (Unsaved::Silent(e), false))?;
            heard = m.heard(None);
        } else {
            heard = wait_with_nobody(m);
        }
    }
    loop {
        match heard {
            Heard::Answer(answer) => return answer.map_err(|why| (why, false)),
            Heard::Press => return Err((Unsaved::Late, true)),
            Heard::Nothing => heard = m.heard(None),
        }
    }
}

/// The answer, however long it takes: no button gives it up. Whoever reads the console may cut the power, and hears
/// each time what that costs.
fn wait_with_nobody<M: Machine>(m: &mut M) -> Heard<M::Error> {
    let mut rest = NEXT_TRY;
    loop {
        say!(m, "whoever cuts the power before it answers loses what is not saved");
        let heard = m.heard(Some(rest));
        if matches!(heard, Heard::Answer(_)) {
            return heard;
        }
        rest = (rest * 2).min(NEXT_TRY_LONGEST);
    }
}

fn without(end: End) -> &'static str {
    match end {
        End::Off => "switch off without saving",
        End::Reboot => "start anew without saving",
    }
}

/// Ask the file server to save and stop. A write that was lost fails one request, which has saved the
/// rest, and a disk may refuse one write and take the next: a request that failed is made once more.
pub fn request<E>(server: u32, mut ask: impl FnMut() -> Answer<E>) -> Result<Saved, Unsaved<E>> {
    let (answer, second) = match ask() {
        Answer::Failed(_) => (ask(), true),
        first => (first, false),
    };
    match answer {
        Answer::Saved => Ok(Saved { server, second }),
        Answer::Wedged => Err(Unsaved::Never),
        Answer::Failed(e) | Answer::Other(e) => Err(Unsaved::Failed(e)),
    }
}

#[cfg(test)]
mod tests;
