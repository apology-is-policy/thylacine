//! The seat lane across a compositor restart (COMPOSITOR-SUPERVISION section
//! 10, vote M100). A lane has two connections to one compositor process: its
//! control lane, and the session's own, which carries its reservation and its
//! admission channel. The coordinator in that process holds the member's debt
//! until the member's process dies, so a lane that ends owes it, unless the
//! coordinator died too. The kernel says which: it ends the reads on a
//! connection whose server end closed with device-gone (I-29, vote M107), and
//! a compositor that dies closes both at once. One that drops a single
//! connection lives on, and only process death answers it.

/// How long an ended lane's connections have to say the compositor closed them.
pub const VERDICT_GRACE_NS: u64 = 2_000_000_000;

/// The connections of an ended lane that said device-gone.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Closed {
    /// The control lane.
    pub control: bool,
    /// The session's connection, by the lane's channel on it.
    pub session: bool,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Verdict {
    /// No ended lane awaits a verdict.
    None,
    /// The ended lane's compositor died: it owes nothing.
    Released,
    /// Within the grace.
    Waiting,
    /// No verdict within the grace: process death must answer.
    Exit,
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Relink {
    /// The live lane's epoch: the session's count of compositors it saw die.
    link: Option<u64>,
    /// An ended lane's epoch and the end of its grace.
    lost: Option<(u64, u64)>,
}

impl Relink {
    pub const fn new() -> Self {
        Relink { link: None, lost: None }
    }

    /// A lane was set up for `epoch`.
    pub fn installed(&mut self, epoch: u64) {
        self.link = Some(epoch);
    }

    /// True when the session has since seen the live lane's connection end:
    /// the caller ends the lane, which owes until its verdict.
    pub fn outlived(&self, epoch: u64) -> bool {
        self.link.is_some_and(|e| e != epoch)
    }

    /// The live lane ended at `now_ns`.
    pub fn ended(&mut self, now_ns: u64) {
        if let Some(e) = self.link.take() {
            self.lost = Some((e, now_ns.saturating_add(VERDICT_GRACE_NS)));
        }
    }

    /// The verdict on an ended lane, given what its connections said and the
    /// session's epoch now, which moves when the session's own ring says its
    /// connection ended.
    pub fn verdict(&mut self, epoch: u64, closed: Closed, now_ns: u64) -> Verdict {
        match self.lost {
            None => Verdict::None,
            Some((e, _)) if closed.control && (closed.session || e != epoch) => {
                self.lost = None;
                Verdict::Released
            }
            Some((_, end)) if now_ns >= end => Verdict::Exit,
            Some(_) => Verdict::Waiting,
        }
    }

    /// When the pending verdict is due, for the owner's wait.
    pub fn deadline(&self) -> Option<u64> {
        self.lost.map(|(_, end)| end)
    }

    /// Whether a lane set up for `setup_epoch` may go in now: none is live,
    /// none awaits a verdict, and it was set up on the session's current
    /// compositor.
    pub fn may_install(&self, setup_epoch: u64, epoch: u64) -> bool {
        self.link.is_none() && self.lost.is_none() && setup_epoch == epoch
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const G: u64 = VERDICT_GRACE_NS;
    const NEITHER: Closed = Closed { control: false, session: false };
    const CONTROL: Closed = Closed { control: true, session: false };
    const SESSION: Closed = Closed { control: false, session: true };
    const BOTH: Closed = Closed { control: true, session: true };

    #[test]
    fn a_lane_that_heard_both_ends_close_owes_nothing_whatever_the_session_knows() {
        // The session's thread may be busy for longer than the grace: the
        // lane's own two connections are enough.
        let mut r = Relink::new();
        r.installed(3);
        r.ended(100);
        assert_eq!(r.deadline(), Some(100 + G));
        assert_eq!(r.verdict(3, NEITHER, 100), Verdict::Waiting);
        assert_eq!(r.verdict(3, CONTROL, 100), Verdict::Waiting);
        assert_eq!(r.verdict(3, BOTH, 100 + 5 * G), Verdict::Released);
        assert_eq!(r.verdict(3, NEITHER, 100 + 5 * G), Verdict::None);
        assert_eq!(r.deadline(), None);
    }

    #[test]
    fn the_sessions_own_ring_answers_for_the_sessions_connection() {
        let mut r = Relink::new();
        r.installed(0);
        assert!(!r.outlived(0));
        assert!(r.outlived(1));
        r.ended(0);
        assert!(!r.outlived(1), "ended already");
        assert_eq!(r.verdict(1, NEITHER, 1), Verdict::Waiting);
        assert_eq!(r.verdict(1, CONTROL, 1), Verdict::Released);
    }

    #[test]
    fn a_coordinator_that_lives_is_answered_by_process_death() {
        // It dropped the session's connection and kept the control lane.
        let mut r = Relink::new();
        r.installed(0);
        r.ended(7);
        assert_eq!(r.verdict(1, SESSION, 7 + G - 1), Verdict::Waiting);
        assert_eq!(r.verdict(1, SESSION, 7 + G), Verdict::Exit);
        assert_eq!(r.verdict(1, SESSION, 7 + 2 * G), Verdict::Exit);
        // Or the reverse, with the session's connection still up.
        let mut r = Relink::new();
        r.installed(0);
        r.ended(7);
        assert_eq!(r.verdict(0, CONTROL, 7 + G), Verdict::Exit);
    }

    #[test]
    fn nothing_goes_in_while_a_verdict_is_owed_or_for_a_dead_compositor() {
        let mut r = Relink::new();
        r.installed(0);
        assert!(!r.may_install(0, 0), "a lane is live");
        r.ended(0);
        assert!(!r.may_install(1, 1), "a verdict is owed");
        assert_eq!(r.verdict(1, CONTROL, 0), Verdict::Released);
        assert!(!r.may_install(0, 1), "set up on a dead compositor");
        assert!(r.may_install(1, 1));
    }

    #[test]
    fn an_end_with_no_live_lane_owes_no_verdict() {
        let mut r = Relink::new();
        r.ended(5);
        assert_eq!(r.deadline(), None);
        assert_eq!(r.verdict(0, NEITHER, 5 + G), Verdict::None);
        r.installed(0);
        assert!(r.outlived(1));
        r.ended(5);
        assert_eq!(r.verdict(1, NEITHER, 5 + G), Verdict::Exit);
    }
}
