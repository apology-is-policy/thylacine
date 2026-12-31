//! What the clipboard's service and the worker for the Mac say to each other (docs/MAC-RUNNER.md 4.4).
//!
//! The service never waits for the Mac. It leaves a text or a question in `Mail` and finds the answer in a later
//! pass. The worker has one thing in hand at a time, and the Mac may hold it for as long as a person likes: a Get
//! that has waited its whole time for nothing says that the Mac is silent, and none waits for it then until the
//! worker is back.
use crate::across::{Across, Mac, Theirs};
use alloc::vec::Vec;

/// One thing for the worker. A text that is None had no memory here, or is to be forgotten.
pub enum Job {
    Give(Option<Vec<u8>>),
    Back(Option<Vec<u8>>),
    Take,
}

/// Under a lock that neither side holds while it does anything else.
#[derive(Default)]
pub struct Mail {
    there: bool,
    give: Option<Option<Vec<u8>>>,
    back: Option<Option<Vec<u8>>>,
    take: bool,
    answer: Option<Theirs>,
}

impl Mail {
    /// There is a Mac.
    pub fn found(&mut self) {
        self.there = true;
    }
    /// The session has a new text. One that the worker has not come to yet is not worth telling any more.
    /// True: the worker is to be woken.
    pub fn give(&mut self, text: &[u8]) -> bool {
        if self.there {
            let mut copy = Vec::new();
            let held = copy.try_reserve_exact(text.len()).is_ok();
            copy.extend_from_slice(if held { text } else { &[] });
            self.give = Some(held.then_some(copy));
        }
        self.there
    }
    /// What the worker does next. A question comes last: its answer is from behind the session's own copies.
    pub fn next(&mut self) -> Option<Job> {
        if let Some(text) = self.back.take() {
            return Some(Job::Back(text));
        }
        if let Some(text) = self.give.take() {
            return Some(Job::Give(text));
        }
        core::mem::take(&mut self.take).then_some(Job::Take)
    }
    pub fn answer(&mut self, theirs: Theirs) {
        self.answer = Some(theirs);
    }
}

/// What the worker does with a job. An answer goes into the mail, and the service is woken.
pub fn work(job: Job, across: &mut Across, mac: &mut impl Mac) -> Option<Theirs> {
    match job {
        // A Mac that does not take it has an older text, and `Across` knows.
        Job::Give(text) => drop(across.give(mac, text.as_deref())),
        Job::Back(text) => across.back(text),
        Job::Take => return Some(across.take(mac)),
    }
    None
}

/// What a Get that waits is to do now.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Step {
    /// Ask for the seat's question, and `ask` with it.
    Ask,
    Wait,
    /// It is made of what the session has.
    Go,
}

/// The service's side: whose question the worker has. `C` names a connection.
pub struct Asking<C, Q> {
    /// The question is None when nobody waits for its answer any longer.
    flight: Option<(C, Option<Q>)>,
    /// Its answer has come, and its Get may still have to wait for another's check.
    due: Option<C>,
    silent: bool,
}

impl<C, Q> Default for Asking<C, Q> {
    fn default() -> Self {
        Self { flight: None, due: None, silent: false }
    }
}

impl<C: Copy + PartialEq, Q> Asking<C, Q> {
    /// Whether a Get that comes now may wait for the Mac.
    pub fn may_wait(&self, mail: &Mail) -> bool {
        mail.there && !self.silent
    }
    /// The Mac's text and the question that it answers, once. If the seat does not take it: `refused`.
    pub fn answer(&mut self, mail: &mut Mail) -> Option<(Q, Vec<u8>)> {
        let theirs = mail.answer.take()?;
        self.silent = false;
        let (who, question) = self.flight.take()?;
        let Some(question) = question else {
            if let Theirs::New(text) = theirs {
                mail.back = Some(Some(text));
            }
            return None;
        };
        self.due = Some(who);
        match theirs {
            Theirs::New(text) => Some((question, text)),
            Theirs::Same | Theirs::Not(_) => None,
        }
    }
    /// The seat has not taken the text of `answer`, which is gone.
    pub fn refused(&mut self, mail: &mut Mail) {
        mail.back = Some(None);
    }
    /// For each Get that waits, behind `answer`. `over`: its time has passed.
    pub fn step(&mut self, who: C, over: bool) -> Step {
        if self.due == Some(who) {
            return Step::Go;
        }
        if over {
            self.silent |= self.flight.is_some();
            return Step::Go;
        }
        if self.flight.is_none() && self.due.is_none() { Step::Ask } else { Step::Wait }
    }
    /// Behind `Step::Ask`. The worker is to be woken.
    pub fn ask(&mut self, mail: &mut Mail, who: C, question: Q) {
        self.flight = Some((who, Some(question)));
        mail.take = true;
    }
    /// The Get of this connection does not wait any longer, for whatever reason, or it is gone.
    pub fn ended(&mut self, who: C) {
        if self.due == Some(who) {
            self.due = None;
        }
        if let Some((_, question)) = self.flight.as_mut().filter(|f| f.0 == who) {
            *question = None;
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::across::Why;
    use alloc::{format, vec};

    /// A Mac that is asked at once, or holds the worker.
    #[derive(Default)]
    struct Board {
        count: u32,
        text: Vec<u8>,
        reads: usize,
        denied: bool,
    }
    impl Board {
        fn copy(&mut self, text: &[u8]) {
            self.count += 1;
            self.text = text.to_vec();
        }
    }
    impl Mac for Board {
        fn version(&mut self) -> u32 {
            self.count
        }
        fn read(&mut self, at: usize, to: &mut [u8]) -> Result<usize, Why> {
            self.reads += usize::from(at == 0);
            if self.denied {
                return Err(Why::Denied);
            }
            let n = (self.text.len() - at).min(to.len());
            to[..n].copy_from_slice(&self.text[at..at + n]);
            Ok(n)
        }
        fn write(&mut self, text: &[u8]) -> Result<(), Why> {
            self.copy(text);
            Ok(())
        }
    }

    /// The service with its seat: one question is open at a time, and a copy, a Get and an import close it.
    #[derive(Default)]
    struct Service {
        mail: Mail,
        asking: Asking<u32, u32>,
        across: Across,
        mac: Board,
        value: Vec<u8>,
        untold: bool,
        open: u32,
        asked: u32,
        /// Who waits, and for how many more passes.
        waits: Vec<(u32, u32)>,
        got: Vec<(u32, Vec<u8>)>,
        /// Another's check is under way.
        busy: bool,
    }
    const TIME: u32 = 6;
    impl Service {
        fn new(there: &[u8]) -> Self {
            let mut s = Self::default();
            s.mac.copy(there);
            s.mail.found();
            s
        }
        fn copy(&mut self, text: &[u8]) {
            (self.value, self.untold, self.open) = (text.to_vec(), true, 0);
        }
        fn paste(&mut self, who: u32) {
            if self.asking.may_wait(&self.mail) {
                self.waits.push((who, TIME));
            } else {
                self.got.push((who, self.value.clone()));
            }
        }
        fn leaves(&mut self, who: u32) {
            self.waits.retain(|w| w.0 != who);
            self.asking.ended(who);
        }
        fn pass(&mut self) {
            if core::mem::take(&mut self.untold) {
                self.mail.give(&self.value);
            }
            if let Some((question, text)) = self.asking.answer(&mut self.mail) {
                if question == self.open {
                    (self.value, self.open) = (text, 0);
                } else {
                    self.asking.refused(&mut self.mail);
                }
            }
            for (who, left) in core::mem::take(&mut self.waits) {
                match self.asking.step(who, left == 0) {
                    Step::Go if self.busy => self.waits.push((who, left)),
                    Step::Go => {
                        self.open = 0;
                        self.got.push((who, self.value.clone()));
                        self.asking.ended(who);
                    }
                    step => {
                        if step == Step::Ask {
                            self.asked += 1;
                            self.open = self.asked;
                            self.asking.ask(&mut self.mail, who, self.asked);
                        }
                        self.waits.push((who, left.saturating_sub(1)));
                    }
                }
            }
        }
        /// One job, or none is there.
        fn worker(&mut self) -> bool {
            let Some(job) = self.mail.next() else { return false };
            if let Some(theirs) = work(job, &mut self.across, &mut self.mac) {
                self.mail.answer(theirs);
            }
            true
        }
        fn settle(&mut self) {
            for _ in 0..3 {
                self.pass();
                assert!((0..5).any(|_| !self.worker()), "a job comes again and again");
            }
            self.pass();
        }
        fn pasted(&mut self, who: u32) -> Vec<u8> {
            self.paste(who);
            self.settle();
            let (last, text) = self.got.pop().unwrap();
            assert_eq!((last, self.got.len(), self.waits.len()), (who, 0, 0));
            text
        }
    }

    #[test]
    fn a_paste_has_the_macs_text_and_a_copy_is_on_the_mac() {
        let mut s = Service::new(b"theirs");
        assert_eq!(s.pasted(1), b"theirs");
        s.copy(b"ours");
        assert_eq!(s.pasted(1), b"ours");
        assert_eq!((&s.mac.text[..], s.mac.reads), (&b"ours"[..], 1));
        s.mac.copy(b"again theirs");
        assert_eq!((s.pasted(2), s.pasted(1), s.mac.reads), (b"again theirs".to_vec(), b"again theirs".to_vec(), 2));
    }

    #[test]
    fn without_a_mac_nobody_waits_and_nothing_is_kept() {
        let mut s = Service::default();
        s.copy(b"ours");
        s.paste(1);
        assert_eq!((s.got.len(), s.waits.len()), (1, 0));
        s.pass();
        assert!(s.mail.next().is_none() && !s.mail.give(b"ours"));
    }

    #[test]
    fn only_the_newest_copy_is_told_and_a_question_comes_behind_it() {
        let mut mail = Mail::default();
        mail.found();
        assert!(mail.give(b"one") && mail.give(b"two"));
        Asking::default().ask(&mut mail, 1, ());
        assert!(matches!(mail.next(), Some(Job::Give(Some(text))) if text == b"two"));
        assert!(matches!(mail.next(), Some(Job::Take)));
        assert!(mail.next().is_none());
    }

    #[test]
    fn a_mac_that_says_nothing_costs_one_wait_and_its_text_comes_later() {
        let mut s = Service::new(b"theirs");
        s.value = b"ours".to_vec();
        s.paste(1);
        for _ in 0..TIME {
            s.pass();
            assert!(s.got.is_empty());
        }
        s.paste(2);
        s.pass();
        assert_eq!(s.got, [(1, b"ours".to_vec())], "the second has its own time");
        s.paste(3);
        assert_eq!(s.got.pop(), Some((3, b"ours".to_vec())), "and who comes now does not wait");
        for _ in 0..TIME {
            s.pass();
        }
        assert_eq!(s.got.pop(), Some((2, b"ours".to_vec())));
        s.got.clear();
        // The person has answered: nobody waits for it, and nobody is given it unasked.
        assert!(s.worker());
        s.pass();
        assert_eq!((&s.value[..], s.got.len()), (&b"ours"[..], 0));
        assert_eq!((s.pasted(4), s.mac.reads), (b"theirs".to_vec(), 1), "the Mac is not asked twice");
    }

    #[test]
    fn who_goes_away_leaves_the_next_one_its_turn() {
        let mut s = Service::new(b"theirs");
        (s.paste(1), s.paste(2), s.pass());
        s.leaves(1);
        assert!(s.asking.may_wait(&s.mail), "one that did not wait its time says nothing about the Mac");
        s.settle();
        assert_eq!((s.got, s.mac.reads), (vec![(2, b"theirs".to_vec())], 1));
        // Behind the answer, while another's check holds its Get.
        let mut s = Service::new(b"theirs");
        s.busy = true;
        (s.paste(1), s.settle());
        assert_eq!((s.waits.len(), &s.value[..]), (1, &b"theirs"[..]));
        s.leaves(1);
        s.busy = false;
        s.mac.copy(b"newer");
        assert_eq!(s.pasted(2), b"newer");
    }

    #[test]
    fn nobody_asks_before_the_one_that_is_answered_has_gone() {
        let mut s = Service::new(b"theirs");
        s.busy = true;
        (s.paste(1), s.settle());
        s.mac.copy(b"newer");
        (s.paste(2), s.pass());
        // The first one's Get would close the second one's question.
        s.busy = false;
        s.pass();
        s.settle();
        assert_eq!(s.got, [(1, b"theirs".to_vec()), (2, b"newer".to_vec())]);
    }

    #[test]
    fn a_copy_here_while_the_mac_is_asked_is_what_is_pasted() {
        let mut s = Service::new(b"theirs");
        (s.paste(1), s.pass());
        s.copy(b"ours");
        s.settle();
        assert_eq!((s.got.pop(), &s.mac.text[..]), (Some((1, b"ours".to_vec())), &b"ours"[..]));
        assert_eq!(s.pasted(1), b"ours");
    }

    #[test]
    fn a_text_that_the_seat_does_not_take_is_read_again() {
        let mut s = Service::new(b"theirs");
        (s.paste(1), s.pass());
        // Another program's Get.
        s.open = 0;
        s.settle();
        assert_eq!(s.got.pop(), Some((1, b"".to_vec())));
        assert_eq!((s.pasted(1), s.mac.reads), (b"theirs".to_vec(), 2));
    }

    #[test]
    fn a_no_ends_the_wait_and_the_next_paste_asks_again() {
        let mut s = Service::new(b"theirs");
        (s.value, s.mac.denied) = (b"ours".to_vec(), true);
        assert_eq!((s.pasted(1), s.pasted(1), s.mac.reads), (b"ours".to_vec(), b"ours".to_vec(), 2));
        s.mac.denied = false;
        assert_eq!(s.pasted(1), b"theirs");
    }

    /// In any order: each paste ends in its time and once, and one that is made when all is quiet gives the last
    /// copy of both sides.
    #[test]
    fn every_paste_ends_and_the_last_copy_of_both_is_pasted() {
        for seed in 1..=6000u64 {
            let mut state = seed.wrapping_mul(0x9e37_79b9_7f4a_7c15);
            let mut draw = |n: u64| {
                state ^= state << 13;
                state ^= state >> 7;
                state ^= state << 17;
                state % n
            };
            let mut s = Service::new(b"start");
            let (mut pastes, mut left) = (0u32, 0);
            for step in 0..60u32 {
                match draw(12) {
                    0 => s.copy(format!("ours {step}").as_bytes()),
                    1 => s.mac.copy(format!("theirs {step}").as_bytes()),
                    2 | 3 => {
                        let who = draw(4) as u32;
                        if s.waits.iter().all(|w| w.0 != who) {
                            pastes += 1;
                            s.paste(who);
                        }
                    }
                    4 => {
                        let who = draw(4) as u32;
                        left += s.waits.iter().filter(|w| w.0 == who).count();
                        s.leaves(who);
                    }
                    5 => s.busy = draw(3) == 0,
                    6..=8 => s.pass(),
                    _ => drop(s.worker()),
                }
            }
            s.busy = false;
            let most = s.waits.len();
            for _ in 0..=TIME + 1 {
                s.pass();
            }
            assert!(s.waits.is_empty(), "seed {seed}: {} of {most} wait for ever", s.waits.len());
            assert_eq!(s.got.len() + left, pastes as usize, "seed {seed}");
            s.got.clear();
            s.settle();
            // Ours and theirs that crossed: the Mac's is the last then.
            let want = s.mac.text.clone();
            assert_eq!((s.pasted(9), &want), (want.clone(), &want), "seed {seed}");
            s.mac.copy(b"at the end");
            assert_eq!(s.pasted(9), b"at the end", "seed {seed}");
            s.copy(b"ours at the end");
            assert_eq!((s.pasted(9), &s.mac.text[..]), (b"ours at the end".to_vec(), &b"ours at the end"[..]), "seed {seed}");
        }
    }
}
