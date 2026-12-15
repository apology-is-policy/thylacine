//! The seat lane across a compositor restart (COMPOSITOR-SUPERVISION section
//! 10, vote M100). A lane belongs to the compositor connection it was set up
//! on, named by an epoch the session moves each time its ring says the
//! compositor is gone. A lane of an older epoch is abandoned and owes nothing:
//! the coordinator it owed a cancellation to died with that compositor. A lane
//! that fails on its own is abandoned at once too, but its debt stands until
//! the session's verdict: the epoch moving within the grace says the
//! coordinator died; otherwise only process death answers for it, as before.

/// How long a failed lane waits for the session's verdict.
pub const VERDICT_GRACE_NS: u64 = 2_000_000_000;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Verdict {
    /// No failed lane awaits a verdict.
    None,
    /// The failed lane's compositor died: it owes nothing.
    Released,
    /// Within the grace.
    Waiting,
    /// No verdict within the grace: process death must answer.
    Exit,
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Relink {
    /// The live lane's epoch.
    link: Option<u64>,
    /// A failed lane's epoch and the end of its grace.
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

    /// True when the live lane belongs to a compositor the session has since
    /// seen die: the caller abandons it, and it owes nothing.
    pub fn outlived(&mut self, epoch: u64) -> bool {
        match self.link {
            Some(e) if e != epoch => {
                self.link = None;
                true
            }
            _ => false,
        }
    }

    /// The live lane failed at `now_ns`; the caller abandons it at once.
    pub fn failed(&mut self, now_ns: u64) {
        if let Some(e) = self.link.take() {
            self.lost = Some((e, now_ns.saturating_add(VERDICT_GRACE_NS)));
        }
    }

    /// The verdict on a failed lane, given the session's epoch now.
    pub fn verdict(&mut self, epoch: u64, now_ns: u64) -> Verdict {
        match self.lost {
            None => Verdict::None,
            Some((e, _)) if e != epoch => {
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

    #[test]
    fn a_lane_of_a_dead_compositor_is_abandoned_and_owes_nothing() {
        let mut r = Relink::new();
        r.installed(0);
        assert!(!r.outlived(0));
        assert!(r.outlived(1));
        assert!(!r.outlived(1));
        assert_eq!(r.verdict(1, 0), Verdict::None);
        assert!(r.may_install(1, 1));
    }

    #[test]
    fn a_failed_lane_is_released_when_the_epoch_moves_within_the_grace() {
        let mut r = Relink::new();
        r.installed(3);
        r.failed(100);
        assert_eq!(r.deadline(), Some(100 + G));
        assert_eq!(r.verdict(3, 100), Verdict::Waiting);
        assert_eq!(r.verdict(3, 100 + G - 1), Verdict::Waiting);
        assert_eq!(r.verdict(4, 100 + G - 1), Verdict::Released);
        assert_eq!(r.verdict(4, 100 + G), Verdict::None);
        assert_eq!(r.deadline(), None);
    }

    #[test]
    fn a_failed_lane_with_no_verdict_must_exit_at_the_grace() {
        let mut r = Relink::new();
        r.installed(0);
        r.failed(7);
        assert_eq!(r.verdict(0, 7 + G - 1), Verdict::Waiting);
        assert_eq!(r.verdict(0, 7 + G), Verdict::Exit);
        assert_eq!(r.verdict(0, 7 + 2 * G), Verdict::Exit);
    }

    #[test]
    fn nothing_goes_in_while_a_verdict_is_owed_or_for_a_dead_compositor() {
        let mut r = Relink::new();
        r.installed(0);
        assert!(!r.may_install(0, 0), "a lane is live");
        r.failed(0);
        assert!(!r.may_install(1, 1), "a verdict is owed");
        assert_eq!(r.verdict(1, 0), Verdict::Released);
        assert!(!r.may_install(0, 1), "set up on a dead compositor");
        assert!(r.may_install(1, 1));
    }

    #[test]
    fn a_failure_with_no_live_lane_owes_no_verdict() {
        let mut r = Relink::new();
        r.failed(5);
        assert_eq!(r.verdict(0, 5 + G), Verdict::None);
        r.installed(0);
        assert!(r.outlived(1));
        r.failed(5);
        assert_eq!(r.verdict(1, 5 + G), Verdict::None);
    }
}
