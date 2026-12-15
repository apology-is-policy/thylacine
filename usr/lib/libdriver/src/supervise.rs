// The supervision decision -- the pure policy half of the warden's restart loop
// (MENAGERIE.md section 5). Given the outcome of one driver run, the manifest's
// restart policy, and how many restarts have already been spent on this device,
// decide whether to re-spawn (with a back-off delay) or settle on a terminal
// disposition.
//
// PURE (no libthyla-rs), like `manifest` + `resource` + `source`: the state
// machine -- the part with the subtle edges (crash-vs-clean, the give-up bound,
// the policy cross-product) -- is exercised on the host. The warden owns the
// impure half (spawn / poll readiness / reap / sleep) and merely feeds each run's
// result in and acts on the returned step.
//
// The load-bearing distinction is `GaveUp` (SOFT) vs `Failed` (HARD): a driver
// that crashes and exhausts its restarts leaves its device unavailable but the
// system fine -- it must NOT fail the boot. Only a structural failure (the warden
// could not even spawn the binary) is hard. The warden's exit code keys on the
// hard count alone.

use crate::manifest::Restart;

/// The result of one driver run attempt, as the supervisor sees it. The warden
/// maps its impure spawn/readiness/reap result into one of these.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum RunOutcome {
    /// The driver signalled readiness and served until the warden removed it
    /// (DeviceRemoved), i.e. a clean bring-up. Not a candidate for restart --
    /// the removal was deliberate.
    Served,
    /// The driver exited on its own with this status code (`None` = killed with
    /// no code, e.g. a hung driver the warden had to terminate -- treated as a
    /// crash). The supervisor reads crash-vs-clean as `code != Some(0)`.
    ///
    /// v1.0 SEAM: the kernel collapses every non-"ok" exit to status `1`
    /// (`sys_exits_handler`; the structured 64-bit exit_status is a v1.x lift per
    /// docs/ERRORS.md), so the warden only ever feeds `Some(0)` or `Some(1)` here
    /// -- the supervisor distinguishes clean-vs-crashed, NOT specific codes. A
    /// finer policy (e.g. do-not-restart `EXIT_BIND` since it is a warden bug, vs
    /// restart `EXIT_PROBE`) needs the structured status and lands with it.
    /// `next_step` already handles arbitrary codes, so no change is owed here when
    /// it arrives -- only the warden's `RunOutcome` mapping.
    Exited(Option<i32>),
    /// The warden could not spawn or track the driver (a missing binary, an OOM,
    /// a descriptor-encode bug) -- structural, never a restart candidate.
    HardFail,
}

/// A device's terminal supervision disposition -- what the warden tallies.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Disposition {
    /// The device came up (served then removed, or a clean one-shot proof).
    Up,
    /// The driver crashed and the supervisor exhausted its restarts (or the
    /// policy was `never`). A SOFT per-device failure: the device is
    /// unavailable, the system is not. Does NOT fail the boot.
    GaveUp,
    /// A structural failure (the warden could not spawn/track the driver). A
    /// HARD failure -- fails the boot, since it signals a misconfiguration (a
    /// driver binary that did not bake) rather than a device that misbehaved.
    Failed,
}

/// What the supervisor should do next after one run.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum SuperviseStep {
    /// Re-spawn the driver after `delay_ms` of back-off. The caller increments
    /// the restart count it passes back on the next `next_step`.
    Restart { delay_ms: u32 },
    /// Stop. The device's terminal disposition.
    Settle(Disposition),
}

/// The maximum number of restarts the supervisor will spend on a crashing driver
/// before giving up (a total of `RESTART_LIMIT + 1` spawns: the initial plus the
/// restarts). Small + bounded: a crash-loop must converge quickly to "device
/// unavailable" rather than wedge the boot ladder.
pub const RESTART_LIMIT: u32 = 3;

/// The base back-off before the first restart (milliseconds). Doubles per
/// restart, capped at `BACKOFF_MAX_MS`.
pub const BACKOFF_BASE_MS: u32 = 50;

/// The back-off cap (milliseconds) -- a crashing driver never delays the ladder
/// by more than this between attempts.
pub const BACKOFF_MAX_MS: u32 = 500;

/// The back-off before the `restart_n`-th restart (1-based). Exponential from
/// `BACKOFF_BASE_MS`, capped at `BACKOFF_MAX_MS`. `restart_n == 0` is no delay.
/// Saturating, so a pathological count can never wrap.
pub fn backoff_ms(restart_n: u32) -> u32 {
    if restart_n == 0 {
        return 0;
    }
    // Cap the shift well before u32's width so `1 << shift` never overflows; the
    // BACKOFF_MAX_MS clamp dominates long before then anyway.
    let shift = (restart_n - 1).min(16);
    BACKOFF_BASE_MS
        .saturating_mul(1u32 << shift)
        .min(BACKOFF_MAX_MS)
}

/// Decide the next supervision step from one run's outcome, the manifest policy,
/// and the restarts already spent on this device.
///
/// - `Served` -> `Up` (deliberate removal, never restart).
/// - `HardFail` -> `Failed` (structural, never restart).
/// - `Exited(code)`: crash = `code != Some(0)`. Whether to restart follows the
///   policy (`Never` no; `OnCrash` iff crashed; `Always` yes). When restarting
///   is wanted but `restarts_so_far` has reached `RESTART_LIMIT`, settle:
///   `GaveUp` if the last exit crashed, else `Up` (an `Always` one-shot did its
///   job each time -- we simply stop respawning).
pub fn next_step(outcome: RunOutcome, policy: Restart, restarts_so_far: u32) -> SuperviseStep {
    match outcome {
        RunOutcome::Served => SuperviseStep::Settle(Disposition::Up),
        RunOutcome::HardFail => SuperviseStep::Settle(Disposition::Failed),
        RunOutcome::Exited(code) => {
            let crashed = code != Some(0);
            let want_restart = match policy {
                Restart::Never => false,
                Restart::OnCrash => crashed,
                Restart::Always => true,
            };
            if !want_restart || restarts_so_far >= RESTART_LIMIT {
                return SuperviseStep::Settle(if crashed {
                    Disposition::GaveUp
                } else {
                    Disposition::Up
                });
            }
            SuperviseStep::Restart {
                delay_ms: backoff_ms(restarts_so_far + 1),
            }
        }
    }
}

/// How one incarnation of the kept compositor ended, as the warden's keeper
/// reads its exit (COMPOSITOR-SUPERVISION.md section 3).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum KeptExit {
    /// Exited 0: a deliberate stop. Not restarted.
    Clean,
    /// Exited `EXIT_REFUSED`: the seat broker would not admit it, because the
    /// seat could not designate it yet (a seat failed by an episode until it is
    /// restored). Not counted as a crash while the refusals are recent.
    Refused,
    /// Anything else: a crash, a kill, a failed readiness, a failed spawn.
    Crashed,
}

/// What the keeper does after an incarnation ends.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum KeeperStep {
    /// Start a new incarnation after `delay_ms`.
    Restart { delay_ms: u32 },
    /// A clean exit: start nothing.
    Stop,
    /// The restart budget is spent: start nothing, and say so.
    GiveUp,
}

/// An incarnation that served this long before it crashed clears the restart
/// count (vote M92): a crash loop still gives up within seconds, and crashes far
/// apart never use up the boot's budget.
pub const KEEPER_SERVED_RESET_MS: u64 = 60_000;

/// How long refusals are retried without counting: past this, from the first
/// refusal of a run, they count once as a crash.
pub const KEEPER_REFUSED_WINDOW_MS: u64 = 30_000;

/// How long the warden waits for a started incarnation's readiness before it
/// kills it, which the keeper counts as a crash. The warden's readiness poll
/// is built from it.
pub const READY_WAIT_MS: u64 = 10_000;

/// What a start may cost past its back-off and readiness wait: the spawn, the
/// readiness loop's own work between its polls, a failed start's teardown.
/// An allowance, not a measurement.
pub const KEEPER_START_SLACK_MS: u64 = 1_000;

/// The longest one start takes, from the keeper's decision to the
/// incarnation's readiness or its end.
pub const KEEPER_START_MS: u64 = BACKOFF_MAX_MS as u64 + READY_WAIT_MS + KEEPER_START_SLACK_MS;

/// The longest the keeper takes, from an incarnation's end, to have a ready
/// incarnation or to give up. It gives up at its `RESTART_LIMIT`-th counted
/// crash at most; between two counted crashes come one start ending in a
/// refusal or a crash, the refused starts retried within the window from
/// that refusal, and the start whose refusal lands past it. A client that
/// waits this long has waited out every incarnation the keeper will start.
pub const KEEPER_HORIZON_MS: u64 =
    RESTART_LIMIT as u64
        * (KEEPER_REFUSED_WINDOW_MS + 2 * KEEPER_START_MS);

/// The keeper's restart budget: the driver policy (`RESTART_LIMIT`, `backoff_ms`)
/// with the count cleared by a long-served incarnation, and refusals of a start
/// the seat could not designate retried apart from it.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Keeper {
    restarts: u32,
    refused_since: Option<u64>,
    refused_tries: u32,
}

impl Keeper {
    pub const fn new() -> Self {
        Keeper { restarts: 0, refused_since: None, refused_tries: 0 }
    }

    /// The crashes counted against `RESTART_LIMIT`.
    pub fn restarts(&self) -> u32 {
        self.restarts
    }

    /// The next step after an incarnation ended with `exit`, having served
    /// `served_ms` since its readiness (0 if it never became ready), at `now_ms`
    /// on a monotonic clock.
    pub fn next(&mut self, exit: KeptExit, served_ms: u64, now_ms: u64) -> KeeperStep {
        match exit {
            KeptExit::Clean => KeeperStep::Stop,
            KeptExit::Refused => {
                let since = *self.refused_since.get_or_insert(now_ms);
                if now_ms.saturating_sub(since) < KEEPER_REFUSED_WINDOW_MS {
                    self.refused_tries = self.refused_tries.saturating_add(1);
                    return KeeperStep::Restart { delay_ms: backoff_ms(self.refused_tries) };
                }
                self.crash()
            }
            KeptExit::Crashed => {
                if served_ms >= KEEPER_SERVED_RESET_MS {
                    self.restarts = 0;
                }
                self.crash()
            }
        }
    }

    fn crash(&mut self) -> KeeperStep {
        self.refused_since = None;
        self.refused_tries = 0;
        if self.restarts >= RESTART_LIMIT {
            return KeeperStep::GiveUp;
        }
        self.restarts += 1;
        KeeperStep::Restart { delay_ms: backoff_ms(self.restarts) }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Run the pure state machine to its terminal disposition, the way the
    /// warden's impure loop would (minus the actual spawn/sleep). `runs` yields
    /// the outcome of each successive attempt.
    fn drive(policy: Restart, mut runs: impl FnMut(u32) -> RunOutcome) -> (Disposition, u32) {
        let mut restarts = 0u32;
        let mut attempt = 0u32;
        loop {
            let outcome = runs(attempt);
            attempt += 1;
            match next_step(outcome, policy, restarts) {
                SuperviseStep::Settle(d) => return (d, restarts),
                SuperviseStep::Restart { .. } => restarts += 1,
            }
        }
    }

    #[test]
    fn served_is_up_under_every_policy() {
        for p in [Restart::Never, Restart::OnCrash, Restart::Always] {
            assert_eq!(
                next_step(RunOutcome::Served, p, 0),
                SuperviseStep::Settle(Disposition::Up)
            );
        }
    }

    #[test]
    fn hard_fail_is_failed_and_never_restarts() {
        for p in [Restart::Never, Restart::OnCrash, Restart::Always] {
            assert_eq!(
                next_step(RunOutcome::HardFail, p, 0),
                SuperviseStep::Settle(Disposition::Failed)
            );
        }
    }

    #[test]
    fn clean_oneshot_is_up_without_restart_under_oncrash() {
        assert_eq!(
            next_step(RunOutcome::Exited(Some(0)), Restart::OnCrash, 0),
            SuperviseStep::Settle(Disposition::Up)
        );
    }

    #[test]
    fn crash_under_oncrash_restarts_until_limit_then_gives_up() {
        // The crash-probe scenario: EXIT_PROBE (72) every time, on-crash policy.
        let (d, restarts) = drive(Restart::OnCrash, |_| RunOutcome::Exited(Some(72)));
        assert_eq!(d, Disposition::GaveUp);
        assert_eq!(restarts, RESTART_LIMIT); // RESTART_LIMIT restarts, then give up
    }

    #[test]
    fn crash_under_never_gives_up_immediately() {
        let (d, restarts) = drive(Restart::Never, |_| RunOutcome::Exited(Some(72)));
        assert_eq!(d, Disposition::GaveUp);
        assert_eq!(restarts, 0); // never restarted
    }

    #[test]
    fn clean_exit_under_never_is_up() {
        assert_eq!(
            next_step(RunOutcome::Exited(Some(0)), Restart::Never, 0),
            SuperviseStep::Settle(Disposition::Up)
        );
    }

    #[test]
    fn transient_crash_then_recovers_is_up() {
        // Crashes once, then comes up: counts as up, having spent one restart.
        let (d, restarts) = drive(Restart::OnCrash, |attempt| {
            if attempt == 0 {
                RunOutcome::Exited(Some(72))
            } else {
                RunOutcome::Served
            }
        });
        assert_eq!(d, Disposition::Up);
        assert_eq!(restarts, 1);
    }

    #[test]
    fn killed_no_code_counts_as_crash() {
        // A hung driver the warden terminated (no exit code) is a crash.
        assert_eq!(
            next_step(RunOutcome::Exited(None), Restart::OnCrash, 0),
            SuperviseStep::Restart {
                delay_ms: backoff_ms(1)
            }
        );
    }

    #[test]
    fn always_respawns_a_clean_exit_then_settles_up() {
        // `Always` re-spawns even a clean one-shot, bounded; the final settle is
        // Up (it served each time), not GaveUp.
        let (d, restarts) = drive(Restart::Always, |_| RunOutcome::Exited(Some(0)));
        assert_eq!(d, Disposition::Up);
        assert_eq!(restarts, RESTART_LIMIT);
    }

    #[test]
    fn backoff_is_exponential_and_capped() {
        assert_eq!(backoff_ms(0), 0);
        assert_eq!(backoff_ms(1), 50);
        assert_eq!(backoff_ms(2), 100);
        assert_eq!(backoff_ms(3), 200);
        assert_eq!(backoff_ms(4), 400);
        assert_eq!(backoff_ms(5), 500); // capped at BACKOFF_MAX_MS
        assert_eq!(backoff_ms(100), 500); // still capped, no overflow
    }

    #[test]
    fn keeper_clean_exit_stops() {
        let mut k = Keeper::new();
        assert_eq!(k.next(KeptExit::Clean, 5, 5), KeeperStep::Stop);
        assert_eq!(k.restarts(), 0);
    }

    #[test]
    fn keeper_crash_loop_gives_up_after_the_limit() {
        let mut k = Keeper::new();
        for n in 1..=RESTART_LIMIT {
            assert_eq!(
                k.next(KeptExit::Crashed, 10, 1000 * n as u64),
                KeeperStep::Restart { delay_ms: backoff_ms(n) }
            );
        }
        assert_eq!(k.next(KeptExit::Crashed, 10, 9000), KeeperStep::GiveUp);
        assert_eq!(k.restarts(), RESTART_LIMIT);
    }

    /// The keeper's clock run over one schedule from an incarnation's death:
    /// each start lasts `last(i, delay_ms)` and ends `exit(i)`. Returns when
    /// it gives up.
    fn give_up_at(
        mut last: impl FnMut(u32, u32) -> u64, mut exit: impl FnMut(u32) -> KeptExit,
    ) -> u64 {
        let mut k = Keeper::new();
        let (mut now, mut how, mut i) = (0u64, KeptExit::Crashed, 0u32);
        loop {
            match k.next(how, 0, now) {
                KeeperStep::GiveUp => return now,
                KeeperStep::Restart { delay_ms } => {
                    let d = last(i, delay_ms);
                    assert!(d >= delay_ms as u64);
                    now += d;
                }
                KeeperStep::Stop => unreachable!(),
            }
            how = exit(i);
            i += 1;
            assert!(i < 100_000, "the keeper never gave up");
        }
    }

    #[test]
    fn keeper_horizon_outlasts_every_schedule_and_is_reached() {
        // A start ends at most a back-off, a readiness wait and its slack
        // after the keeper's decision: derived from the step's own delay,
        // not from KEEPER_START_MS.
        let full = |_: u32, delay: u32| delay as u64 + READY_WAIT_MS + KEEPER_START_SLACK_MS;
        // The schedule that reaches it: per counted crash, a full start
        // refused, a start that ends just inside the window, then a full one.
        let edge = give_up_at(
            |i, delay| {
                if i % 3 == 1 {
                    KEEPER_REFUSED_WINDOW_MS - 1
                } else {
                    full(i, delay)
                }
            },
            |_| KeptExit::Refused,
        );
        assert!(edge <= KEEPER_HORIZON_MS, "{edge} past the horizon");
        // Loose only by the back-offs, which the horizon takes at their cap.
        assert!(
            edge + RESTART_LIMIT as u64 * (2 * BACKOFF_MAX_MS as u64 + 1) >= KEEPER_HORIZON_MS,
            "the horizon is loose: {edge}"
        );
        // And no other schedule passes it: lengths and exits from an LCG.
        let mut x = 0x9e37_79b9_7f4a_7c15u64;
        let mut next = move || {
            x = x.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
            x >> 33
        };
        for _ in 0..2000 {
            let mut lens = alloc::vec::Vec::new();
            let mut exits = alloc::vec::Vec::new();
            for _ in 0..64 {
                lens.push(next());
                exits.push(next() % 3);
            }
            let at = give_up_at(
                |i, delay| {
                    let top = full(i, delay);
                    let r = lens[i as usize % 64];
                    if r % 4 == 0 { top } else { delay as u64 + r % (top - delay as u64 + 1) }
                },
                |i| if exits[i as usize % 64] == 0 { KeptExit::Crashed } else { KeptExit::Refused },
            );
            assert!(at <= KEEPER_HORIZON_MS, "{at} past the horizon");
        }
    }

    #[test]
    fn keeper_a_long_served_incarnation_clears_the_count() {
        let mut spent = Keeper::new();
        for n in 1..=RESTART_LIMIT {
            let _ = spent.next(KeptExit::Crashed, 10, n as u64);
        }
        let mut control = spent;
        // One millisecond short of the bound: the budget is spent.
        assert_eq!(
            control.next(KeptExit::Crashed, KEEPER_SERVED_RESET_MS - 1, 100),
            KeeperStep::GiveUp
        );
        // At the bound the count starts again.
        assert_eq!(
            spent.next(KeptExit::Crashed, KEEPER_SERVED_RESET_MS, 100),
            KeeperStep::Restart { delay_ms: backoff_ms(1) }
        );
        assert_eq!(spent.restarts(), 1);
    }

    #[test]
    fn keeper_refusals_inside_the_window_are_not_counted() {
        let mut k = Keeper::new();
        let mut tries = 0u32;
        let mut now = 1_000u64;
        while now < 1_000 + KEEPER_REFUSED_WINDOW_MS {
            tries += 1;
            assert_eq!(
                k.next(KeptExit::Refused, 0, now),
                KeeperStep::Restart { delay_ms: backoff_ms(tries) }
            );
            now += backoff_ms(tries) as u64;
        }
        assert_eq!(k.restarts(), 0);
        assert!(tries > RESTART_LIMIT);
    }

    #[test]
    fn keeper_refusals_past_the_window_count_once() {
        let mut k = Keeper::new();
        assert_eq!(k.next(KeptExit::Refused, 0, 0), KeeperStep::Restart { delay_ms: backoff_ms(1) });
        assert_eq!(
            k.next(KeptExit::Refused, 0, KEEPER_REFUSED_WINDOW_MS - 1),
            KeeperStep::Restart { delay_ms: backoff_ms(2) }
        );
        assert_eq!(k.restarts(), 0);
        assert_eq!(
            k.next(KeptExit::Refused, 0, KEEPER_REFUSED_WINDOW_MS),
            KeeperStep::Restart { delay_ms: backoff_ms(1) }
        );
        assert_eq!(k.restarts(), 1);
        // The count ended that run: the next refusal opens a new window.
        assert_eq!(
            k.next(KeptExit::Refused, 0, KEEPER_REFUSED_WINDOW_MS + 1),
            KeeperStep::Restart { delay_ms: backoff_ms(1) }
        );
        assert_eq!(k.restarts(), 1);
    }

    #[test]
    fn keeper_refusals_on_a_spent_budget_give_up() {
        let mut k = Keeper::new();
        for n in 1..=RESTART_LIMIT {
            let _ = k.next(KeptExit::Crashed, 10, n as u64);
        }
        assert_eq!(k.next(KeptExit::Refused, 0, 100), KeeperStep::Restart { delay_ms: backoff_ms(1) });
        assert_eq!(k.next(KeptExit::Refused, 0, 100 + KEEPER_REFUSED_WINDOW_MS), KeeperStep::GiveUp);
    }

    #[test]
    fn keeper_a_crash_ends_a_run_of_refusals() {
        let mut k = Keeper::new();
        let _ = k.next(KeptExit::Refused, 0, 0);
        let _ = k.next(KeptExit::Crashed, 0, 10);
        assert_eq!(k.restarts(), 1);
        // A refusal 29 s after the first one is the start of a new run.
        assert_eq!(
            k.next(KeptExit::Refused, 0, KEEPER_REFUSED_WINDOW_MS - 1_000),
            KeeperStep::Restart { delay_ms: backoff_ms(1) }
        );
        assert_eq!(
            k.next(KeptExit::Refused, 0, 2 * KEEPER_REFUSED_WINDOW_MS - 1_001),
            KeeperStep::Restart { delay_ms: backoff_ms(2) }
        );
        assert_eq!(k.restarts(), 1);
    }
}
