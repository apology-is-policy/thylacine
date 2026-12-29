// libthyla-rs::time — sleep + Duration re-export.
//
// Foundation chunk: U-2g per docs/UTOPIA-SHELL-DESIGN.md section 15.6.11.
//
// `sleep` is built on the only ambient-time primitive the kernel has for
// blocking -- `SYS_TORPOR_WAIT` with a timeout against a stack-local sentinel
// atomic the caller never wakes (kernel returns `-ETIMEDOUT` -> `Ok(())`; nobody
// else has the atomic's address, so spurious matches are impossible).
//
// Timestamps (`now`/`Instant`/`SystemTime`, below) land on `CLOCK_MONOTONIC` /
// `CLOCK_REALTIME`: the #343 vDSO fast-path (CNTVCT_EL0 + the kernel timekeeping
// page, no syscall -- read_clock -> crate::vdso_now_ns) with a
// `SYS_CLOCK_GETTIME` (LS-K) fallback when the page is absent.
//
// `Duration` is re-exported from `core::time` since libthyla-rs is no_std.

pub use core::time::Duration;
use core::sync::atomic::AtomicU32;

use crate::err::{Error, Result};
use crate::torpor;
use crate::{T_CLOCK_MONOTONIC, T_CLOCK_REALTIME, t_clock_gettime, t_clock_settime};

/// Block the calling Thread for at least `dur`.
///
/// Built on `SYS_TORPOR_WAIT` with a stack-local sentinel atomic and
/// a non-matching expected -- the kernel sleeps the calling thread
/// for the timeout and returns ETIMEDOUT. We map that to success.
///
/// `Duration::ZERO` is a no-op (returns immediately).
///
/// Every outcome routes through the monotonic-deadline loop (PTY-4e
/// R2-F2), so a duration beyond the kernel's 1-hour per-wait cap
/// sleeps its FULL length across multiple clamped waits -- the old
/// "saturates at the cap" behavior is retired. The one exception is a
/// dead monotonic clock (the `read_clock` ZERO fallback): a full
/// kernel timeout with no observable clock progress returns rather
/// than looping forever (the old saturation, deliberately kept as the
/// fail-soft arm).
///
/// Spurious wakes are part of the futex contract (PTY-4e #19: the
/// job-stop cascade wakes every torpor waiter of a stopped Proc --
/// pre-fix it even fabricated a completion, and a conformant caller
/// must tolerate either), so a `Woken` re-sleeps the REMAINDER
/// against the deadline rather than returning early -- a
/// `^Z`-stopped-then-resumed `sleep 30` keeps sleeping.
///
/// Errors:
///   - `Error::Io`: defense-in-depth on a kernel return that's
///     neither 0 nor -ETIMEDOUT. Unreachable in practice.
pub fn sleep(dur: Duration) -> Result<()> {
    if dur.is_zero() {
        return Ok(());
    }
    let start = Instant::now();
    // Stack-local sentinel. We initialize to 0 and pass expected = 0,
    // so the kernel's "value matches => sleep" path is taken. Nobody
    // else can WAKE this stack slot by address -- but the proc-WIDE
    // stop-cascade wake (and any future proc-wide waker) can still
    // spuriously end the wait, hence the deadline loop.
    let sentinel = AtomicU32::new(0);
    let mut last_elapsed = Duration::ZERO;
    loop {
        let elapsed = start.elapsed();
        let remaining = dur.saturating_sub(elapsed);
        if remaining.is_zero() {
            return Ok(());
        }
        match torpor::wait(&sentinel, 0, Some(remaining)) {
            Ok(torpor::WaitResult::TimedOut) => {
                // The kernel timeout lapsed. For dur <= the 1-hour cap the
                // deadline check above terminates next iteration; a longer
                // dur re-sleeps the rest (the wait was cap-clamped). The
                // dead-clock guard: a full timeout with NO clock progress
                // means the monotonic source is inert (the read_clock ZERO
                // fallback) -- return (the old saturation, fail-soft)
                // instead of looping forever.
                if elapsed == last_elapsed {
                    return Ok(());
                }
                last_elapsed = elapsed;
                continue;
            }
            Ok(torpor::WaitResult::Woken) => continue, // spurious: re-sleep the rest
            Ok(torpor::WaitResult::ValueMismatch) => {
                // Unreachable: we wrote 0 ourselves and passed expected = 0.
                // Defense-in-depth -- treat as spurious and re-check the clock.
                continue;
            }
            Err(e) => return Err(e),
        }
    }
}

// `Error` is imported for the public surface only; the inner Result<()>
// uses `?` propagation through torpor::wait already.
#[allow(dead_code)]
fn _force_error_in_scope(_e: Error) {}

// ---------------------------------------------------------------------------
// LS-K: monotonic + wall-clock timestamps over SYS_CLOCK_GETTIME (ARCH §22.6).
// ---------------------------------------------------------------------------

// Mirror of the kernel's `struct t_timespec` (syscall.h): 16 bytes, two i64.
// Also the record SYS_WSTAT's times pointer names (fs::FileTimes).
#[repr(C)]
#[derive(Copy, Clone)]
pub(crate) struct TimeSpec {
    pub(crate) tv_sec: i64,
    pub(crate) tv_nsec: i64,
}
const _: () = assert!(core::mem::size_of::<TimeSpec>() == 16);

// Read a clock into a Duration. Fast-path: the #343 vDSO page (CNTVCT_EL0 + the
// kernel timekeeping page, no syscall) when present. Fallback: SYS_CLOCK_GETTIME
// (an older kernel without the vDSO). The kernel only returns non-zero on a bad
// clk_id (we pass the two valid constants) or a bad buffer (ours is a valid
// stack slot), so a non-zero return is unreachable here -- map it to ZERO
// defensively. tv_sec >= 0 (epoch or uptime); tv_nsec is clamped to [0, 1e9).
fn read_clock(clk_id: u64) -> Duration {
    let ns = read_clock_ns::<false>(clk_id);
    Duration::new(ns / 1_000_000_000, (ns % 1_000_000_000) as u32)
}

// The primitive both the Duration and the raw-ns surfaces are built on. Keeping
// ONE vDSO-first reader is the point of V-4c-3 SA-4: a consumer that wants
// nanoseconds and reaches past this for `t_clock_gettime` silently opts out of
// the #343 fast path, and nothing about the call site makes that visible.
fn read_clock_ns<const ORDERED: bool>(clk_id: u64) -> u64 {
    if let Some(ns) = crate::vdso_now_ns::<ORDERED>(clk_id) {
        return ns;
    }
    let mut ts = TimeSpec { tv_sec: 0, tv_nsec: 0 };
    let rc = unsafe { t_clock_gettime(clk_id, &mut ts as *mut TimeSpec as u64) };
    if rc != 0 {
        return 0;
    }
    (ts.tv_sec.max(0) as u64)
        .saturating_mul(1_000_000_000)
        .saturating_add(ts.tv_nsec.clamp(0, 999_999_999) as u64)
}

/// Nanoseconds since boot (`CLOCK_MONOTONIC`).
///
/// Takes the #343 vDSO page when present (a `CNTVCT_EL0` read, no syscall) and
/// falls back to `SYS_CLOCK_GETTIME` on an older kernel. 0 if the clock is
/// unreadable, matching `Instant`'s fail-soft posture.
pub fn monotonic_ns() -> u64 {
    read_clock_ns::<false>(T_CLOCK_MONOTONIC)
}

/// As `monotonic_ns`, with an instruction barrier immediately before a
/// userspace counter read. For closely spaced device deadline samples.
pub fn ordered_monotonic_ns() -> u64 {
    read_clock_ns::<true>(T_CLOCK_MONOTONIC)
}

/// Nanoseconds since the Unix epoch (`CLOCK_REALTIME`). Same fast path and same
/// fail-soft 0 as [`monotonic_ns`].
pub fn realtime_ns() -> u64 {
    read_clock_ns::<false>(T_CLOCK_REALTIME)
}

/// `(monotonic_ns, realtime_ns)` from a SINGLE clock sample.
///
/// Use this instead of calling the two readers when the DIFFERENCE matters --
/// `realtime - monotonic` is the wall time at boot (`/proc/stat`'s `btime`),
/// and two independently-taken samples let whatever happens between them, a
/// preemption or an interrupt, leak into that difference as error. On the vDSO
/// path both values derive from one `CNTVCT_EL0` read, so the difference is
/// exactly the kernel's wall offset.
///
/// The syscall fallback cannot offer that guarantee -- two `SYS_CLOCK_GETTIME`
/// calls are two samples -- so it is back-to-back reads and no better than the
/// caller could do itself. That is the pre-vDSO behaviour, not a regression.
pub fn monotonic_realtime_ns() -> (u64, u64) {
    if let Some(pair) = crate::vdso_now_pair_ns() {
        return pair;
    }
    (read_clock_ns::<false>(T_CLOCK_MONOTONIC), read_clock_ns::<false>(T_CLOCK_REALTIME))
}

/// A monotonic timestamp (`CLOCK_MONOTONIC` -- nanoseconds since boot). Never
/// goes backward; use it to measure elapsed intervals.
#[derive(Clone, Copy, PartialEq, Eq, PartialOrd, Ord, Debug)]
pub struct Instant(Duration);

impl Instant {
    /// The current monotonic time.
    pub fn now() -> Instant {
        Instant(read_clock(T_CLOCK_MONOTONIC))
    }

    /// The Duration elapsed since this Instant (saturating at zero).
    pub fn elapsed(&self) -> Duration {
        Instant::now().0.saturating_sub(self.0)
    }

    /// The Duration from `earlier` to `self` (saturating at zero).
    pub fn duration_since(&self, earlier: Instant) -> Duration {
        self.0.saturating_sub(earlier.0)
    }

    /// Time since boot, this Instant's absolute value.
    ///
    /// `CLOCK_MONOTONIC` on Thylacine counts from boot (ARCH section 22.6), so
    /// an Instant is meaningful on its own and not only as one end of an
    /// interval -- which is what `/proc/uptime` needs. Its absence is what sent
    /// the diorama around this API to the raw syscall (V-4c-3 SA-4).
    pub fn since_boot(&self) -> Duration {
        self.0
    }
}

/// A wall-clock timestamp (`CLOCK_REALTIME`), as a Duration since the Unix
/// epoch. May read `1970 + uptime` on a platform with no real-time clock (the
/// fail-soft path; ARCH §22.6).
#[derive(Clone, Copy, PartialEq, Eq, PartialOrd, Ord, Debug)]
pub struct SystemTime(Duration);

impl SystemTime {
    /// 1970-01-01T00:00:00Z.
    pub const UNIX_EPOCH: SystemTime = SystemTime(Duration::ZERO);

    /// The current wall-clock time.
    pub fn now() -> SystemTime {
        SystemTime(read_clock(T_CLOCK_REALTIME))
    }

    /// A wall-clock time `secs`.`nsecs` after the Unix epoch (`nsecs` clamped to
    /// [0, 1e9)). The SNTP client builds its computed time this way before
    /// stepping the clock.
    pub fn from_unix(secs: u64, nsecs: u32) -> SystemTime {
        SystemTime(Duration::new(secs, nsecs.min(999_999_999)))
    }

    /// The Duration since the Unix epoch.
    pub fn since_epoch(&self) -> Duration {
        self.0
    }

    /// The Duration from `earlier` to `self`; `Err` (carrying the back-step
    /// amount) if `earlier` is later. Like std's `duration_since`, with the
    /// `SystemTimeError` collapsed to the Duration it would carry.
    pub fn duration_since(&self, earlier: SystemTime) -> core::result::Result<Duration, Duration> {
        if self.0 >= earlier.0 {
            Ok(self.0 - earlier.0)
        } else {
            Err(earlier.0 - self.0)
        }
    }
}

/// Step `CLOCK_REALTIME` to `t` (net-7a; the SNTP client's clock-step path).
/// Requires `CAP_HOSTOWNER` -- a clock step is system-global, so it is the host
/// owner's authority. `CLOCK_MONOTONIC` is unaffected.
///
/// Errors:
///   - `Error::PermissionDenied`: the caller lacks `CAP_HOSTOWNER` (the common,
///     expected case for a non-elevated tool).
///   - `Error::InvalidArgument`: the time is out of range (only reachable for an
///     epoch beyond ~year 2286; `SystemTime::now`/`from_unix` stay well within).
///   - `Error::BadAddress` / `Error::Io`: defense-in-depth on the kernel return.
pub fn set_realtime(t: SystemTime) -> Result<()> {
    let ts = TimeSpec { tv_sec: t.0.as_secs() as i64, tv_nsec: t.0.subsec_nanos() as i64 };
    let rc = unsafe { t_clock_settime(T_CLOCK_REALTIME, &ts as *const TimeSpec as u64) };
    Error::from_syscall_return(rc).map(|_| ())
}
