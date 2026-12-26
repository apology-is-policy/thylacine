//! When the serve loop may sleep until something wakes it, and when a clock has to bring
//! it back (TRUSTED-PATH, "How the owner learns of a change").
//!
//! The loop polls its listener, its connections, the input thread's pipe, the GPU's
//! interrupt and `/dev/seat`. What none of those reports is named here, one field each,
//! and a pass ends by filling in all of them: `Left` has no default, so that a new reason
//! cannot be left out where it is built. A reason forgotten here is a display that hangs.

/// Work that goes one step a pass.
pub const STEP_MS: i32 = 1;
/// A state that a clock ends, or that nothing signals the end of.
pub const PACE_MS: i32 = 10;
/// Chains on the device and nothing else. Their interrupt tells of each retirement; this
/// is for the bound on one that never retires, and for an interrupt that was lost, which
/// the synchronous wait looks for at the same pace.
pub const CHAIN_MS: i32 = 100;

/// Milliseconds to a look that is due in `due_ms` and that the next pass may be unable to
/// take (`can` false): whatever keeps it from that ends on a clock of its own.
pub fn look(due_ms: u64, can: bool) -> u64 {
    if can { due_ms } else { due_ms.max(PACE_MS as u64) }
}

/// What a pass leaves that no poll entry reports.
#[derive(Clone, Copy, Debug)]
pub struct Left {
    /// The next pass has something to do already.
    pub ready: bool,
    /// The retire of a gone compositor's objects takes its next step, or a parked chain
    /// waits for the pump that publishes it.
    pub stepping: bool,
    /// The seat is not normal: its deadlines, the notice of a failure, a restore that is
    /// asked for until it is done.
    pub episode: bool,
    /// Between two compositors: the hold's bound, the field, a peer that may die unseen.
    pub gap: bool,
    /// A request waits for the chains that can reach its object, at most so long.
    pub parked: bool,
    /// The trusted screen waits for a changed display to stand, or to ask again.
    pub display: bool,
    /// Frees owed to the device, and retirements not finished.
    pub debts: bool,
    /// The engine or the pointer's lane is behind a chain that missed its deadline.
    pub stalled: bool,
    /// Chains on the device.
    pub chains: bool,
    /// Milliseconds to the next look at the host rings that programs still map.
    pub look_ms: Option<u64>,
    /// This boot declares levers, and they run on clocks of their own.
    pub levers: bool,
}
impl Left {
    /// The poll's timeout: the soonest that anything left asks for, and -1 when all that
    /// can happen next will wake the loop.
    pub fn sleep_ms(&self) -> i32 {
        if self.ready { return 0; }
        let paced = self.episode || self.gap || self.parked || self.display || self.debts || self.stalled || self.levers;
        [
            self.stepping.then_some(STEP_MS),
            paced.then_some(PACE_MS),
            self.chains.then_some(CHAIN_MS),
            // At least one, so that a look due now does not spin before it is taken.
            self.look_ms.map(|ms| ms.clamp(1, i32::MAX as u64) as i32),
        ].into_iter().flatten().min().unwrap_or(-1)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    const REST: Left = Left { ready: false, stepping: false, episode: false, gap: false, parked: false, display: false,
        debts: false, stalled: false, chains: false, look_ms: None, levers: false };
    /// Each reason, and the sleep it allows on its own.
    const REASONS: [(fn(&mut Left), i32); 11] = [
        (|l| l.ready = true, 0),
        (|l| l.stepping = true, STEP_MS),
        (|l| l.episode = true, PACE_MS),
        (|l| l.gap = true, PACE_MS),
        (|l| l.parked = true, PACE_MS),
        (|l| l.display = true, PACE_MS),
        (|l| l.debts = true, PACE_MS),
        (|l| l.stalled = true, PACE_MS),
        (|l| l.levers = true, PACE_MS),
        (|l| l.look_ms = Some(40), 40),
        (|l| l.chains = true, CHAIN_MS),
    ];

    #[test]
    fn nothing_left_sleeps_until_it_is_woken() {
        assert_eq!(REST.sleep_ms(), -1);
    }

    #[test]
    fn the_soonest_of_any_reasons_left_ends_the_sleep() {
        for set in 1u32..1 << REASONS.len() {
            let mut left = REST;
            let mut soonest = i32::MAX;
            for (i, (leave, ms)) in REASONS.iter().enumerate() {
                if set & (1 << i) != 0 {
                    leave(&mut left);
                    soonest = soonest.min(*ms);
                }
            }
            assert_eq!(left.sleep_ms(), soonest, "{left:?}");
        }
    }

    /// An episode can last ninety seconds, and the look that fell due in its first one
    /// waits for its end.
    #[test]
    fn a_look_that_cannot_be_taken_yet_keeps_no_faster_a_clock_than_its_reason() {
        for due in [0, 1, 9] {
            let episode = Left { episode: true, look_ms: Some(look(due, false)), ..REST };
            assert_eq!(episode.sleep_ms(), PACE_MS);
            assert_eq!(look(due, true), due);
        }
        assert_eq!(look(700, false), 700);
    }

    #[test]
    fn a_look_due_now_or_far_off_is_a_sleep_with_an_end() {
        assert_eq!(Left { look_ms: Some(0), ..REST }.sleep_ms(), 1);
        assert_eq!(Left { look_ms: Some(u64::MAX), ..REST }.sleep_ms(), i32::MAX);
    }
}
