// The session's latency record (ASYNC-SERVICE-LIFECYCLE AS-4f; HALCYON-INTERACTION
// 12: "record render latency and idle wakeups before/after instead of asserting
// 'smooth' from a still image"). Test builds only: the session loop feeds it under
// the `test-mode` feature, which production strips (vote 136).
//
// A BURST opens at the first key a tile's input queue accepts. It ends once no key
// or answer has come for QUIET_NS AND no tile that took one of its keys has presented
// new program output for OUTPUT_QUIET_NS, with no tile owed an answer and no taken key
// still in halcyond's queue to its program; GIVE_UP_NS after the last of those events
// whatever is owed; or SPAN_MAX_NS after it opened, whatever else (`cut=1`). Its one
// line says, in microseconds:
//   - first-output: from a tile's first unanswered key entering its queue to that
//     tile's first present after the program's NEXT output, whatever that output
//     answers. Later keys ride with it. Under a backlog the next output answers an
//     older key, so this is a lower bound on input latency, not the latency itself;
//   - settle: from the burst's last key to the present after the last program output
//     on a tile that took its keys -- when the screen caught up with everything typed,
//     backlog included, as long as the program never paused longer than
//     OUTPUT_QUIET_NS mid-backlog (a longer pause ends the burst, and output after it
//     is not in the record: settle is then a lower bound);
//   - frame: one tile's render + present, every one presented while the burst is open;
//   - busy-max: the longest stretch from the loop's wake to its next wait; an event can
//     sit unread across the tail of one stretch and the head of the next, so for at
//     most twice that;
//   - wakes: how often the loop's wait returned while the burst was open.
// A line before it, `latency split:`, says where the time went: each frame's render
// (pixels) and present (the compositor's write) apart, and for the slowest
// first-output sample and the slowest frame, their legs -- queue (until halcyond's
// queue to the program emptied), echo (until the program's next output was read),
// wait (until the answering frame began), render, present. A leg whose marks are
// missing or out of order reads `-`.
// `owed-tiles` counts first unanswered keys never answered (a tile that left takes
// its stamp with it, and still counts); `queued-tiles` the tiles still holding a taken
// key in halcyond's queue at the end; a riding key is not checked one by one. Nothing
// opens a burst but a key, so the record adds no wake to an idle session (the idle
// tally below only counts the wakes that come anyway).

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

/// A burst with nothing owed ends this long after its last key or answer...
pub const QUIET_NS: u64 = 600_000_000;
/// ...and this long after the last output presented on a tile that took its keys.
pub const OUTPUT_QUIET_NS: u64 = 2_000_000_000;
/// A burst ends this long after its last event even with keys still owed.
pub const GIVE_UP_NS: u64 = 5_000_000_000;
/// A burst ends this long after it opened, whatever is still happening.
pub const SPAN_MAX_NS: u64 = 30_000_000_000;
/// Samples kept per burst and kind; past it a sample counts in `over` and the
/// maximum stays exact.
pub const SAMPLES_MAX: usize = 4096;

/// The value at the nearest rank `p` percent into `sorted` (ascending).
pub fn percentile(sorted: &[u32], p: usize) -> Option<u32> {
    if sorted.is_empty() {
        return None;
    }
    let rank = (p * sorted.len()).div_ceil(100).max(1);
    Some(sorted[rank.min(sorted.len()) - 1])
}

fn us(ns: u64) -> u32 {
    (ns / 1000).min(u32::MAX as u64) as u32
}

/// Microseconds from `a` to `b`, or `-` when a mark is missing or out of order.
fn leg(a: u64, b: u64) -> String {
    if a == 0 || b < a {
        String::from("-")
    } else {
        format!("{}", us(b - a))
    }
}

/// Where one answered key's time went, as monotonic ns marks (0 = not seen).
#[derive(Clone, Copy, Default)]
pub struct Legs {
    /// halcyond's queue to the program emptied.
    pub written: u64,
    /// The program's first output after the key was read.
    pub echoed: u64,
    /// The answering frame began.
    pub frame: u64,
    /// That frame's pixels were done, before its present.
    pub rendered: u64,
}

/// What a burst says once it is over: the split first, so that whoever has read the
/// burst's line has read its split.
#[derive(Debug, PartialEq, Eq)]
pub struct Burst {
    pub split: String,
    pub line: String,
}

#[derive(Clone, Copy)]
struct Slowest {
    stamped: u64,
    now: u64,
    nth: u32,
    legs: Legs,
}

#[derive(Clone, Copy)]
struct SlowFrame {
    start: u64,
    rendered: u64,
    now: u64,
}

fn spread(samples: &mut [u32], max: u64) -> String {
    samples.sort_unstable();
    match (percentile(samples, 50), percentile(samples, 99)) {
        (Some(p50), Some(p99)) => format!("p50={} p99={} max={}", p50, p99, us(max)),
        _ => String::from("p50=- p99=- max=-"),
    }
}

#[derive(Default)]
pub struct Latency {
    open: bool,
    first_ns: u64,
    last_ns: u64,
    last_key_ns: u64,
    last_output_ns: u64,
    keys: u32,
    dropped: u32,
    answered: u32,
    stamps: u32,
    key_us: Vec<u32>,
    key_max_ns: u64,
    frames: u32,
    frame_us: Vec<u32>,
    frame_max_ns: u64,
    render_us: Vec<u32>,
    render_max_ns: u64,
    present_us: Vec<u32>,
    present_max_ns: u64,
    slowest: Option<Slowest>,
    slow_frame: Option<SlowFrame>,
    over: u32,
    busy_max_ns: u64,
    wakes: u32,
    woke_ns: Option<u64>,
}

impl Latency {
    pub fn new() -> Self {
        Self::default()
    }

    pub fn is_open(&self) -> bool {
        self.open
    }

    fn keep(&mut self, kind_is_key: bool, ns: u64) {
        let v = if kind_is_key { &mut self.key_us } else { &mut self.frame_us };
        if v.len() < SAMPLES_MAX {
            v.push(us(ns));
        } else {
            self.over = self.over.saturating_add(1);
        }
    }

    /// A key went into a tile's input queue at `now`; `stamped` when it is that
    /// tile's first unanswered key (the one `answered` will measure).
    pub fn key(&mut self, now: u64, stamped: bool) {
        if !self.open {
            self.open = true;
            self.first_ns = now;
        }
        self.keys = self.keys.saturating_add(1);
        if stamped {
            self.stamps = self.stamps.saturating_add(1);
        }
        self.last_key_ns = self.last_key_ns.max(now);
        self.last_ns = self.last_ns.max(now);
    }

    /// A tile's input queue refused a key (its program stopped draining); counted
    /// only inside a burst.
    pub fn dropped(&mut self) {
        if self.open {
            self.dropped = self.dropped.saturating_add(1);
        }
    }

    /// A tile that took one of the burst's keys presented at `now` after its
    /// program wrote.
    pub fn output_presented(&mut self, now: u64) {
        if !self.open {
            return;
        }
        self.last_output_ns = self.last_output_ns.max(now);
    }

    /// The first present after the output answering a key stamped at `stamped_at`,
    /// with the marks its legs are measured between.
    pub fn answered(&mut self, stamped_at: u64, legs: Legs, now: u64) {
        if !self.open {
            return;
        }
        let ns = now.saturating_sub(stamped_at);
        self.answered = self.answered.saturating_add(1);
        self.stamps = self.stamps.saturating_sub(1);
        if self.slowest.is_none() || ns > self.key_max_ns {
            self.slowest = Some(Slowest { stamped: stamped_at, now, nth: self.answered, legs });
        }
        self.key_max_ns = self.key_max_ns.max(ns);
        self.keep(true, ns);
        self.last_ns = self.last_ns.max(now);
    }

    /// One tile's render + present, started at `start`, its pixels done at
    /// `rendered`, its present returned at `now`.
    pub fn frame(&mut self, start: u64, rendered: u64, now: u64) {
        if !self.open {
            return;
        }
        let ns = now.saturating_sub(start);
        let rendered = rendered.clamp(start, now.max(start));
        let (render, present) = (rendered - start, now.saturating_sub(rendered));
        self.frames = self.frames.saturating_add(1);
        if self.slow_frame.is_none() || ns > self.frame_max_ns {
            self.slow_frame = Some(SlowFrame { start, rendered, now });
        }
        self.frame_max_ns = self.frame_max_ns.max(ns);
        self.render_max_ns = self.render_max_ns.max(render);
        self.present_max_ns = self.present_max_ns.max(present);
        if self.frame_us.len() < SAMPLES_MAX {
            self.render_us.push(us(render));
            self.present_us.push(us(present));
        }
        self.keep(false, ns);
    }

    fn split_line(&mut self) -> String {
        let render = spread(&mut self.render_us, self.render_max_ns);
        let present = spread(&mut self.present_us, self.present_max_ns);
        let output = match self.slowest {
            Some(s) => {
                let l = s.legs;
                let from = if l.written >= s.stamped { l.written } else { s.stamped };
                format!(
                    "us={} nth={} at-ms={} queue={} echo={} wait={} render={} present={}",
                    us(s.now.saturating_sub(s.stamped)),
                    s.nth,
                    s.stamped.saturating_sub(self.first_ns) / 1_000_000,
                    leg(s.stamped, l.written),
                    leg(from, l.echoed),
                    leg(l.echoed, l.frame),
                    leg(l.frame, l.rendered),
                    leg(l.rendered, s.now)
                )
            }
            None => String::from("-"),
        };
        let frame = match self.slow_frame {
            Some(f) => format!(
                "us={} at-ms={} render={} present={}",
                us(f.now.saturating_sub(f.start)),
                f.start.saturating_sub(self.first_ns) / 1_000_000,
                us(f.rendered.saturating_sub(f.start)),
                us(f.now.saturating_sub(f.rendered))
            ),
            None => String::from("-"),
        };
        format!(
            "halcyond: latency split: render-us {} present-us {} slowest-output {} slowest-frame {}",
            render, present, output, frame
        )
    }

    /// The loop's wait returned at `now`.
    pub fn woke(&mut self, now: u64) {
        self.woke_ns = Some(now);
        if self.open {
            self.wakes = self.wakes.saturating_add(1);
        }
    }

    /// The loop is about to wait at `now`.
    pub fn waiting(&mut self, now: u64) {
        if let Some(w) = self.woke_ns.take() {
            if self.open {
                self.busy_max_ns = self.busy_max_ns.max(now.saturating_sub(w));
            }
        }
    }

    /// When the burst is over by quiet or give-up, with `queued` tiles still
    /// holding a taken key in halcyond's queue.
    fn quiet_at(&self, queued: u32) -> u64 {
        let last = self.last_ns.max(self.last_output_ns);
        if self.stamps > 0 || queued > 0 {
            last.saturating_add(GIVE_UP_NS)
        } else {
            let output = match self.last_output_ns {
                0 => 0,
                t => t.saturating_add(OUTPUT_QUIET_NS),
            };
            self.last_ns.saturating_add(QUIET_NS).max(output)
        }
    }

    /// Milliseconds until an open burst may end, for the loop's wait.
    pub fn due_ms(&self, now: u64, queued: u32) -> Option<u64> {
        if !self.open {
            return None;
        }
        let at = self.quiet_at(queued).min(self.first_ns.saturating_add(SPAN_MAX_NS));
        Some(at.saturating_sub(now).div_ceil(1_000_000).max(1))
    }

    /// The burst's two lines, once it is over, and a fresh record (the caller forgets
    /// every tile's stamp when they come back).
    pub fn end(&mut self, now: u64, queued: u32) -> Option<Burst> {
        if !self.open {
            return None;
        }
        let quiet = now >= self.quiet_at(queued);
        let cut = !quiet && now >= self.first_ns.saturating_add(SPAN_MAX_NS);
        if !quiet && !cut {
            return None;
        }
        let keys = spread(&mut self.key_us, self.key_max_ns);
        let frames = spread(&mut self.frame_us, self.frame_max_ns);
        let settle = if self.last_output_ns > self.last_key_ns {
            format!("{}", us(self.last_output_ns - self.last_key_ns))
        } else {
            String::from("-")
        };
        let line = format!(
            "halcyond: latency: keys={} dropped={} answered={} owed-tiles={} queued-tiles={} first-output-us {} settle-us={} frames={} frame-us {} busy-max-us={} wakes={} span-ms={} cut={} over={}",
            self.keys,
            self.dropped,
            self.answered,
            self.stamps,
            queued,
            keys,
            settle,
            self.frames,
            frames,
            us(self.busy_max_ns),
            self.wakes,
            self.last_ns.max(self.last_output_ns).saturating_sub(self.first_ns) / 1_000_000,
            cut as u8,
            self.over
        );
        let split = self.split_line();
        *self = Self::default();
        Some(Burst { split, line })
    }
}

/// An idle stretch says why it woke after this many polls (`said=polls`)...
pub const IDLE_POLLS_SAID: u32 = 1000;
/// ...or at its first poll this long after it began (`said=time`), whichever
/// comes first; and when a burst ends it (`said=burst`). No line is said without
/// a wake that came anyway.
pub const IDLE_SAY_NS: u64 = 5_000_000_000;
/// Distinct surface event kinds an idle tally names; later kinds count in `events`.
pub const IDLE_KINDS: usize = 4;
/// A wait armed for less than this is `short`: a deadline, not idleness.
pub const IDLE_SHORT_MS: i32 = 50;
/// A wait armed for at least this (or unbounded) is `long`.
pub const IDLE_LONG_MS: i32 = 1000;

fn armed(timeout: i32, long: &mut u32, short: &mut u32) {
    if timeout < 0 || timeout >= IDLE_LONG_MS {
        *long += 1;
    } else if timeout < IDLE_SHORT_MS {
        *short += 1;
    }
}

/// Why the session loop (the UI thread) woke while no burst was open (test
/// builds): its iterations, how long each wait was armed for, its poll's returns
/// by cause, the tile surface events it drained by kind, and its tile presents.
/// `bare` counts ring wakes after which no tile event was drained: the chrome,
/// status and rail surfaces share the ring and are not counted by kind.
#[derive(Default)]
pub struct IdleTally {
    since_ns: u64,
    iterations: u32,
    polls: u32,
    long: u32,
    short: u32,
    timeouts: u32,
    ring: u32,
    bare: u32,
    up: u32,
    other: u32,
    events: u32,
    kinds: [(u16, u32); IDLE_KINDS],
    presents: u32,
    last_ring: bool,
    events_mark: u32,
}

impl IdleTally {
    pub fn new() -> Self {
        Self::default()
    }

    pub fn iteration(&mut self) {
        self.iterations = self.iterations.saturating_add(1);
    }

    pub fn presented(&mut self) {
        self.presents = self.presents.saturating_add(1);
    }

    /// A tile's surface event of `kind` was drained.
    pub fn event(&mut self, kind: u16) {
        self.events = self.events.saturating_add(1);
        for slot in self.kinds.iter_mut() {
            if slot.1 == 0 {
                *slot = (kind, 1);
                return;
            }
            if slot.0 == kind {
                slot.1 = slot.1.saturating_add(1);
                return;
            }
        }
    }

    /// A burst is open at `now`: the stretch it ended says its line (once), and
    /// the tally starts afresh.
    pub fn stretch_end(&mut self, now: u64) -> Option<String> {
        let line = (self.polls > 0).then(|| self.line(now, "burst"));
        *self = Self::default();
        line
    }

    /// The poll, armed for `timeout` ms (negative: no bound), returned `rc` at
    /// `now`; which of its entries were ready. The line, when due, and a fresh
    /// tally.
    pub fn polled(&mut self, now: u64, timeout: i32, rc: i64, ring: bool, up: bool, other: bool) -> Option<String> {
        if self.polls == 0 {
            self.since_ns = now;
            // The pass that ended a burst began while it was open, uncounted.
            if self.iterations == 0 {
                self.iterations = 1;
            }
        } else if self.last_ring && self.events == self.events_mark {
            self.bare += 1;
        }
        self.last_ring = ring;
        self.events_mark = self.events;
        self.polls += 1;
        armed(timeout, &mut self.long, &mut self.short);
        if rc == 0 {
            self.timeouts += 1;
        }
        self.ring += ring as u32;
        self.up += up as u32;
        self.other += other as u32;
        let said = if self.polls >= IDLE_POLLS_SAID {
            "polls"
        } else if now.saturating_sub(self.since_ns) >= IDLE_SAY_NS {
            "time"
        } else {
            return None;
        };
        let line = self.line(now, said);
        *self = Self::default();
        Some(line)
    }

    fn line(&self, now: u64, said: &str) -> String {
        let mut kinds = String::new();
        for (kind, n) in self.kinds.iter().filter(|k| k.1 > 0) {
            if !kinds.is_empty() {
                kinds.push(',');
            }
            kinds.push_str(&format!("{}:{}", kind, n));
        }
        if kinds.is_empty() {
            kinds.push('-');
        }
        format!(
            "halcyond: idle wakes: polls={} ms={} iterations={} long={} short={} timeout={} ring={} bare={} up={} other={} events={} kinds={} presents={} said={}",
            self.polls,
            now.saturating_sub(self.since_ns) / 1_000_000,
            self.iterations,
            self.long,
            self.short,
            self.timeouts,
            self.ring,
            self.bare,
            self.up,
            self.other,
            self.events,
            kinds,
            self.presents,
            said
        )
    }
}

/// Why the session's service worker (the place service's owner thread) woke
/// (test builds), whatever the session is doing: how long each wait was armed
/// for (`zero`: something was already runnable) and which entries were ready.
#[derive(Default)]
pub struct OwnerTally {
    since_ns: u64,
    polls: u32,
    zero: u32,
    long: u32,
    short: u32,
    timeouts: u32,
    control: u32,
    seat: u32,
    admission: u32,
    listener: u32,
    conns: u32,
}

impl OwnerTally {
    pub fn new() -> Self {
        Self::default()
    }

    /// The owner's poll, armed for `timeout` ms, returned `rc` at `now`; which
    /// of its entries were ready. The line, when due, and a fresh tally.
    #[allow(clippy::too_many_arguments)]
    pub fn polled(
        &mut self,
        now: u64,
        timeout: i32,
        rc: i64,
        control: bool,
        seat: bool,
        admission: bool,
        listener: bool,
        conns: bool,
    ) -> Option<String> {
        if self.polls == 0 {
            self.since_ns = now;
        }
        self.polls += 1;
        if timeout == 0 {
            self.zero += 1;
        } else {
            armed(timeout, &mut self.long, &mut self.short);
        }
        if rc == 0 {
            self.timeouts += 1;
        }
        self.control += control as u32;
        self.seat += seat as u32;
        self.admission += admission as u32;
        self.listener += listener as u32;
        self.conns += conns as u32;
        if self.polls < IDLE_POLLS_SAID && now.saturating_sub(self.since_ns) < IDLE_SAY_NS {
            return None;
        }
        let line = format!(
            "halcyond: owner wakes: polls={} ms={} zero={} long={} short={} timeout={} control={} seat={} admission={} listener={} conns={}",
            self.polls,
            now.saturating_sub(self.since_ns) / 1_000_000,
            self.zero,
            self.long,
            self.short,
            self.timeouts,
            self.control,
            self.seat,
            self.admission,
            self.listener,
            self.conns
        );
        *self = Self::default();
        Some(line)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const MS: u64 = 1_000_000;

    #[test]
    fn the_idle_tally_says_once_per_thousand_polls() {
        let mut t = IdleTally::new();
        for i in 0..(IDLE_POLLS_SAID - 1) {
            t.iteration();
            let timeout = match i % 3 {
                0 => -1,
                1 => IDLE_SHORT_MS - 1,
                _ => IDLE_SHORT_MS,
            };
            assert_eq!(t.polled(1_000 * MS + i as u64 * MS, timeout, if i % 2 == 0 { 0 } else { 1 }, i % 2 == 1, false, i % 4 == 1), None);
        }
        t.presented();
        let line = t.polled(1_000 * MS + 999 * MS, 0, 1, false, true, false).unwrap();
        assert_eq!(
            line,
            "halcyond: idle wakes: polls=1000 ms=999 iterations=999 long=333 short=334 timeout=500 ring=499 bare=499 up=1 other=250 events=0 kinds=- presents=1 said=polls"
        );
        assert_eq!(t.polled(5_000 * MS, -1, 0, false, false, false), None);
    }

    #[test]
    fn the_idle_tally_says_on_time_and_counts_long_waits() {
        let mut t = IdleTally::new();
        t.iteration();
        assert_eq!(t.polled(10_000 * MS, IDLE_LONG_MS - 1, 0, false, false, false), None);
        assert_eq!(t.polled(10_000 * MS + IDLE_SAY_NS - 1, IDLE_LONG_MS, 0, false, false, false), None);
        let line = t.polled(10_000 * MS + IDLE_SAY_NS, -1, 0, false, false, false).unwrap();
        assert!(line.starts_with("halcyond: idle wakes: polls=3 ms=5000 iterations=1 long=2 short=0 timeout=3 "), "{}", line);
        assert!(line.ends_with(" said=time"), "{}", line);
    }

    #[test]
    fn a_bare_ring_wake_is_one_no_tile_event_followed() {
        let mut t = IdleTally::new();
        let _ = t.polled(0, -1, 1, true, false, false);
        t.event(TEST_FRAME);
        let _ = t.polled(MS, -1, 1, true, false, false); // the first wake drained an event
        let _ = t.polled(2 * MS, -1, 1, true, false, false); // the second drained none
        let line = t.stretch_end(3 * MS).unwrap();
        assert!(line.contains(" ring=3 bare=1 "), "{}", line);
        assert!(line.contains(" events=1 kinds=5:1 "), "{}", line);
    }

    const TEST_FRAME: u16 = 5;

    #[test]
    fn a_burst_ends_the_stretch_once_and_counts_its_closing_pass() {
        let mut t = IdleTally::new();
        assert_eq!(t.stretch_end(MS), None, "no poll, nothing to say");
        let _ = t.polled(10 * MS, -1, 1, true, false, false); // no iteration() first: the pass began inside a burst
        let line = t.stretch_end(20 * MS).unwrap();
        assert!(line.starts_with("halcyond: idle wakes: polls=1 ms=10 iterations=1 "), "{}", line);
        assert!(line.ends_with(" said=burst"), "{}", line);
        assert_eq!(t.stretch_end(30 * MS), None);
    }

    #[test]
    fn the_idle_tally_names_the_first_kinds_and_counts_the_rest() {
        let mut t = IdleTally::new();
        for kind in [7u16, 3, 7, 9, 11, 7, 13, 13, 3] {
            t.event(kind);
        }
        for _ in 0..(IDLE_POLLS_SAID - 1) {
            assert_eq!(t.polled(0, -1, 1, true, false, false), None);
        }
        let line = t.polled(MS, -1, 1, true, false, false).unwrap();
        assert!(line.contains(" events=9 kinds=7:3,3:2,9:1,11:1 presents=0 said=polls"), "{}", line);
        t.event(5);
        for _ in 0..IDLE_POLLS_SAID {
            let _ = t.polled(0, -1, 1, true, false, false);
        }
        assert_eq!(t.events, 0, "the line resets the kinds too");
        assert_eq!(t.kinds, [(0, 0); IDLE_KINDS]);
    }

    #[test]
    fn the_owner_tally_splits_waits_and_entries() {
        let mut t = OwnerTally::new();
        assert_eq!(t.polled(0, 0, 1, false, true, false, false, false), None);
        assert_eq!(t.polled(MS, 20, 0, false, false, false, false, false), None);
        assert_eq!(t.polled(2 * MS, -1, 1, true, false, true, true, true), None);
        let line = t.polled(IDLE_SAY_NS, 2_000, 1, false, false, false, false, true).unwrap();
        assert_eq!(
            line,
            "halcyond: owner wakes: polls=4 ms=5000 zero=1 long=2 short=1 timeout=1 control=1 seat=1 admission=1 listener=1 conns=2"
        );
        for i in 0..(IDLE_POLLS_SAID - 1) {
            assert_eq!(t.polled(10_000 * MS + i as u64, 0, 1, false, false, false, false, false), None);
        }
        assert!(t.polled(10_000 * MS + 999, 0, 1, false, false, false, false, false).is_some());
    }

    #[test]
    fn percentile_is_nearest_rank() {
        let v: Vec<u32> = (1..=100).collect();
        assert_eq!(percentile(&v, 50), Some(50));
        assert_eq!(percentile(&v, 99), Some(99));
        assert_eq!(percentile(&[7], 50), Some(7));
        assert_eq!(percentile(&[7], 99), Some(7));
        assert_eq!(percentile(&[1, 2], 50), Some(1));
        assert_eq!(percentile(&[1, 2], 99), Some(2));
        assert_eq!(percentile(&[], 50), None);
    }

    #[test]
    fn nothing_but_a_key_opens_a_burst() {
        let mut l = Latency::new();
        l.woke(MS);
        l.frame(MS, 2 * MS, 2 * MS);
        l.answered(MS, Legs::default(), 3 * MS);
        l.output_presented(3 * MS);
        l.waiting(4 * MS);
        assert!(!l.is_open());
        assert_eq!(l.due_ms(5 * MS, 0), None);
        assert_eq!(l.end(10_000 * MS, 0), None);
    }

    #[test]
    fn a_burst_reports_once_quiet_and_resets() {
        let mut l = Latency::new();
        l.woke(100 * MS);
        l.key(100 * MS, true);
        l.frame(101 * MS, 103 * MS, 103 * MS);
        l.waiting(104 * MS);
        l.woke(110 * MS);
        l.answered(100 * MS, Legs::default(), 112 * MS);
        l.waiting(113 * MS);
        assert_eq!(l.due_ms(112 * MS, 0), Some(600));
        assert_eq!(l.end(711 * MS, 0), None);
        let line = l.end(712 * MS, 0).expect("quiet for QUIET_NS").line;
        assert_eq!(
            line,
            "halcyond: latency: keys=1 dropped=0 answered=1 owed-tiles=0 queued-tiles=0 first-output-us p50=12000 p99=12000 max=12000 settle-us=- frames=1 frame-us p50=2000 p99=2000 max=2000 busy-max-us=4000 wakes=1 span-ms=12 cut=0 over=0"
        );
        assert!(!l.is_open());
        assert_eq!(l.end(10_000 * MS, 0), None);
    }

    #[test]
    fn frames_before_the_first_key_are_not_the_bursts() {
        let mut l = Latency::new();
        l.frame(0, 9 * MS, 9 * MS);
        l.answered(0, Legs::default(), 9 * MS);
        l.key(10 * MS, true);
        l.frame(11 * MS, 12 * MS, 12 * MS);
        l.answered(10 * MS, Legs::default(), 12 * MS);
        let line = l.end(12 * MS + QUIET_NS, 0).unwrap().line;
        assert!(line.contains("keys=1 dropped=0 answered=1 owed-tiles=0 queued-tiles=0 first-output-us p50=2000 "), "{}", line);
        assert!(line.contains("frames=1 frame-us p50=1000 p99=1000 max=1000 "), "{}", line);
    }

    #[test]
    fn the_next_burst_starts_from_nothing() {
        let mut l = Latency::new();
        l.key(0, true);
        l.frame(0, 50 * MS, 50 * MS);
        l.answered(0, Legs::default(), 50 * MS);
        l.woke(51 * MS);
        l.waiting(80 * MS);
        assert!(l.end(50 * MS + QUIET_NS, 0).is_some());
        let t = 10_000 * MS;
        l.key(t, true);
        l.answered(t, Legs::default(), t + 2 * MS);
        let line = l.end(t + 2 * MS + QUIET_NS, 0).unwrap().line;
        assert_eq!(
            line,
            "halcyond: latency: keys=1 dropped=0 answered=1 owed-tiles=0 queued-tiles=0 first-output-us p50=2000 p99=2000 max=2000 settle-us=- frames=0 frame-us p50=- p99=- max=- busy-max-us=0 wakes=0 span-ms=2 cut=0 over=0"
        );
    }

    #[test]
    fn an_owed_key_holds_the_burst_until_give_up() {
        let mut l = Latency::new();
        l.key(0, true);
        assert_eq!(l.end(QUIET_NS + MS, 0), None);
        assert_eq!(l.due_ms(0, 0), Some(GIVE_UP_NS / MS));
        let line = l.end(GIVE_UP_NS, 0).expect("give up").line;
        assert!(line.contains("keys=1 dropped=0 answered=0 owed-tiles=1 queued-tiles=0 first-output-us p50=- p99=- max=- settle-us=-"), "{}", line);
        assert!(line.contains(" cut=0 "), "{}", line);
    }

    #[test]
    fn a_taken_key_still_queued_holds_the_burst_until_give_up() {
        let mut l = Latency::new();
        l.key(0, false);
        assert_eq!(l.end(QUIET_NS, 1), None);
        assert_eq!(l.due_ms(0, 1), Some(GIVE_UP_NS / MS));
        assert_eq!(l.end(GIVE_UP_NS - 1, 1), None);
        let line = l.end(GIVE_UP_NS, 1).expect("give up").line;
        assert!(line.contains("owed-tiles=0 queued-tiles=1 "), "{}", line);
    }

    #[test]
    fn a_long_stall_is_measured_not_given_up() {
        let mut l = Latency::new();
        l.key(0, true);
        assert_eq!(l.end(2_000 * MS, 0), None);
        l.answered(0, Legs::default(), 2_000 * MS);
        let line = l.end(2_000 * MS + QUIET_NS, 0).expect("quiet").line;
        assert!(line.contains("first-output-us p50=2000000 p99=2000000 max=2000000"), "{}", line);
    }

    #[test]
    fn output_on_a_keyed_tile_holds_the_burst_for_output_quiet() {
        let mut l = Latency::new();
        l.key(0, true);
        l.answered(0, Legs::default(), MS);
        l.output_presented(MS);
        assert_eq!(l.end(MS + QUIET_NS, 0), None, "keys are quiet, output is not");
        assert_eq!(l.due_ms(MS + QUIET_NS, 0), Some((OUTPUT_QUIET_NS - QUIET_NS) / MS));
        assert_eq!(l.end(MS + OUTPUT_QUIET_NS - 1, 0), None);
        let line = l.end(MS + OUTPUT_QUIET_NS, 0).expect("output quiet").line;
        assert!(line.contains(" settle-us=1000 "), "{}", line);
    }

    #[test]
    fn settle_runs_from_the_last_key_to_the_last_output_and_holds_the_burst() {
        let mut l = Latency::new();
        l.key(0, true);
        l.answered(0, Legs::default(), 5 * MS); // an early answer: output for this key or any other
        l.key(30 * MS, true);
        l.key(60 * MS, false); // the last key rides; a backlog keeps the program writing
        l.answered(30 * MS, Legs::default(), 70 * MS);
        l.output_presented(400 * MS);
        assert_eq!(l.end(400 * MS + OUTPUT_QUIET_NS - 1, 0), None, "output keeps the burst open");
        l.output_presented(900 * MS);
        l.dropped();
        assert_eq!(l.end(2_899 * MS, 0), None);
        let line = l.end(900 * MS + OUTPUT_QUIET_NS, 0).expect("quiet after the last output").line;
        assert!(line.contains("keys=3 dropped=1 answered=2 owed-tiles=0 queued-tiles=0 first-output-us p50=5000 "), "{}", line);
        assert!(line.contains("settle-us=840000 "), "{}", line);
        assert!(line.contains("span-ms=900 cut=0 "), "{}", line);
    }

    #[test]
    fn output_before_the_first_key_and_drops_outside_a_burst_count_nothing() {
        let mut l = Latency::new();
        l.output_presented(MS);
        l.dropped();
        assert!(!l.is_open());
        l.key(10 * MS, true);
        let line = l.end(GIVE_UP_NS + 10 * MS, 0).unwrap().line;
        assert!(line.contains("keys=1 dropped=0 "), "{}", line);
        assert!(line.contains("settle-us=- "), "{}", line);
    }

    #[test]
    fn a_burst_that_never_quiets_is_cut_at_its_span() {
        let mut l = Latency::new();
        l.key(0, true);
        let mut t = 0;
        while t < SPAN_MAX_NS - 100 * MS {
            t += 100 * MS;
            l.output_presented(t);
            assert_eq!(l.end(t, 0), None);
        }
        assert_eq!(l.due_ms(t, 0), Some(100));
        let line = l.end(SPAN_MAX_NS, 0).expect("cut").line;
        assert!(line.contains(" cut=1 "), "{}", line);
    }

    #[test]
    fn a_burst_that_quieted_is_not_cut_however_late_it_is_ended() {
        let mut l = Latency::new();
        l.key(0, true);
        l.answered(0, Legs::default(), MS);
        let line = l.end(SPAN_MAX_NS + 7_000 * MS, 0).expect("quiet long ago").line;
        assert!(line.contains(" span-ms=1 cut=0 "), "{}", line);
    }

    #[test]
    fn samples_past_the_cap_count_and_max_stays_exact() {
        let mut l = Latency::new();
        l.key(0, false);
        for i in 0..(SAMPLES_MAX as u64 + 3) {
            l.frame(0, (i + 1) * 1000, (i + 1) * 1000);
        }
        let line = l.end(QUIET_NS, 0).unwrap().line;
        assert!(line.contains(&format!("frames={}", SAMPLES_MAX + 3)), "{}", line);
        assert!(line.contains(&format!("max={} ", SAMPLES_MAX + 3)), "{}", line);
        assert!(line.ends_with("over=3"), "{}", line);
    }

    #[test]
    fn busy_counts_only_inside_a_burst_and_pairs_wake_with_wait() {
        let mut l = Latency::new();
        l.woke(0);
        l.waiting(50 * MS); // before the burst: not counted
        l.woke(60 * MS);
        l.key(61 * MS, true);
        l.waiting(70 * MS); // the key's own iteration: 10 ms
        l.waiting(500 * MS); // no wake in between: nothing to pair
        l.answered(61 * MS, Legs::default(), 65 * MS);
        let line = l.end(70 * MS + QUIET_NS, 0).unwrap().line;
        assert!(line.contains("busy-max-us=10000 wakes=0"), "{}", line);
    }

    #[test]
    fn output_before_a_burst_neither_holds_it_open_nor_settles_it() {
        let mut l = Latency::new();
        l.output_presented(1_000 * MS);
        l.key(1_500 * MS, true);
        l.answered(1_500 * MS, Legs::default(), 1_510 * MS);
        let line = l.end(1_510 * MS + QUIET_NS, 0).unwrap().line;
        assert!(line.contains(" settle-us=- "), "{}", line);
    }

    #[test]
    fn the_polls_rule_names_a_line_due_by_both() {
        let mut t = IdleTally::new();
        for i in 0..(IDLE_POLLS_SAID - 1) {
            assert_eq!(t.polled(i as u64 * MS, -1, 1, true, false, false), None);
        }
        let line = t.polled(IDLE_SAY_NS, -1, 1, true, false, false).unwrap();
        assert!(line.ends_with(" said=polls"), "{}", line);
    }

    #[test]
    fn the_split_names_the_slowest_sample_and_frame_with_their_legs() {
        let mut l = Latency::new();
        l.key(MS, true);
        l.frame(2 * MS, 3 * MS, 4 * MS);
        let slow = Legs { written: 2 * MS, echoed: 5 * MS, frame: 6 * MS, rendered: 7 * MS };
        l.answered(MS, slow, 9 * MS);
        l.key(20 * MS, true);
        let quick = Legs { written: 21 * MS, echoed: 22 * MS, frame: 23 * MS, rendered: 24 * MS };
        l.answered(20 * MS, quick, 25 * MS);
        l.frame(23 * MS, 24 * MS, 30 * MS);
        l.frame(31 * MS, 32 * MS, 33 * MS);
        let split = l.end(25 * MS + QUIET_NS, 0).unwrap().split;
        assert!(split.starts_with("halcyond: latency split: render-us p50=1000 p99=1000 max=1000 present-us p50=1000 p99=6000 max=6000 "), "{}", split);
        assert!(split.contains(" slowest-output us=8000 nth=1 at-ms=0 queue=1000 echo=3000 wait=1000 render=1000 present=2000 "), "{}", split);
        assert!(split.ends_with(" slowest-frame us=7000 at-ms=22 render=1000 present=6000"), "{}", split);
    }

    #[test]
    fn a_later_slower_answer_takes_the_split_with_its_own_legs() {
        let mut l = Latency::new();
        l.key(MS, true);
        l.answered(MS, Legs { written: 2 * MS, echoed: 3 * MS, frame: 4 * MS, rendered: 5 * MS }, 6 * MS);
        l.key(20 * MS, true);
        l.answered(20 * MS, Legs { written: 22 * MS, echoed: 25 * MS, frame: 29 * MS, rendered: 34 * MS }, 40 * MS);
        let split = l.end(40 * MS + QUIET_NS, 0).unwrap().split;
        assert!(split.contains(" slowest-output us=20000 nth=2 at-ms=19 queue=2000 echo=3000 wait=4000 render=5000 present=6000 "), "{}", split);
    }

    #[test]
    fn a_leg_without_its_marks_reads_a_dash() {
        let mut l = Latency::new();
        l.key(0, true);
        l.answered(MS, Legs::default(), 3 * MS);
        l.frame(MS, 2 * MS, 3 * MS);
        let split = l.end(3 * MS + QUIET_NS, 0).unwrap().split;
        assert!(split.contains(" slowest-output us=2000 nth=1 at-ms=1 queue=- echo=- wait=- render=- present=- "), "{}", split);
        l.key(0, true);
        assert_eq!(
            l.end(GIVE_UP_NS, 0).unwrap().split,
            "halcyond: latency split: render-us p50=- p99=- max=- present-us p50=- p99=- max=- slowest-output - slowest-frame -"
        );
    }

    #[test]
    fn a_missing_or_stale_write_mark_measures_the_echo_from_the_key() {
        for written in [0, 9 * MS] {
            let mut l = Latency::new();
            l.key(10 * MS, true);
            let legs = Legs { written, echoed: 14 * MS, frame: 15 * MS, rendered: 17 * MS };
            l.answered(10 * MS, legs, 20 * MS);
            let split = l.end(20 * MS + QUIET_NS, 0).unwrap().split;
            assert!(split.contains(" queue=- echo=4000 wait=1000 render=2000 present=3000 "), "{}", split);
        }
    }

    #[test]
    fn a_sample_of_no_length_is_named_and_a_tie_keeps_the_first() {
        let mut l = Latency::new();
        l.key(5 * MS, true);
        l.answered(5 * MS, Legs { written: 5 * MS, echoed: 5 * MS, frame: 5 * MS, rendered: 5 * MS }, 5 * MS);
        l.frame(5 * MS, 5 * MS, 5 * MS);
        l.key(8 * MS, true);
        l.answered(8 * MS, Legs::default(), 8 * MS);
        l.frame(8 * MS, 8 * MS, 8 * MS);
        let split = l.end(8 * MS + QUIET_NS, 0).unwrap().split;
        assert!(split.contains(" slowest-output us=0 nth=1 at-ms=0 queue=0 echo=0 wait=0 render=0 present=0 "), "{}", split);
        assert!(split.ends_with(" slowest-frame us=0 at-ms=0 render=0 present=0"), "{}", split);
    }

    #[test]
    fn a_render_mark_outside_its_frame_is_clamped_into_it() {
        for (rendered, legs) in [(5, "render=0 present=2000"), (20, "render=2000 present=0")] {
            let mut l = Latency::new();
            l.key(MS, false);
            l.frame(10 * MS, rendered * MS, 12 * MS);
            let split = l.end(MS + QUIET_NS, 0).unwrap().split;
            assert!(split.ends_with(&format!(" slowest-frame us=2000 at-ms=9 {}", legs)), "{}", split);
        }
    }

    #[test]
    fn a_split_past_the_cap_keeps_its_maxima_exact() {
        let mut l = Latency::new();
        l.key(0, false);
        for _ in 0..SAMPLES_MAX {
            l.frame(0, 1000, 3000);
        }
        for _ in 0..SAMPLES_MAX + 2 {
            l.frame(0, 5000, 12_000);
        }
        let split = l.end(QUIET_NS, 0).unwrap().split;
        assert!(split.contains(" render-us p50=1 p99=1 max=5 present-us p50=2 p99=2 max=7 "), "{}", split);
        assert!(split.ends_with(" slowest-frame us=12 at-ms=0 render=5 present=7"), "{}", split);
    }

    #[test]
    fn the_next_bursts_split_starts_from_nothing() {
        let mut l = Latency::new();
        l.key(0, true);
        l.answered(0, Legs::default(), 90 * MS);
        l.frame(0, 40 * MS, 90 * MS);
        assert!(l.end(90 * MS + QUIET_NS, 0).is_some());
        let t = 10_000 * MS;
        l.key(t, true);
        l.answered(t + MS, Legs::default(), t + 3 * MS);
        l.frame(t + MS, t + 2 * MS, t + 3 * MS);
        assert_eq!(
            l.end(t + 3 * MS + QUIET_NS, 0).unwrap().split,
            "halcyond: latency split: render-us p50=1000 p99=1000 max=1000 present-us p50=1000 p99=1000 max=1000 slowest-output us=2000 nth=1 at-ms=1 queue=- echo=- wait=- render=- present=- slowest-frame us=2000 at-ms=1 render=1000 present=1000"
        );
    }
}
