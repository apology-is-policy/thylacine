// Real board selection, grants, spawn construction and child watch. The
// three process IDs and pipe ends below live only in this test transcript.
use super::*;
use std::collections::VecDeque;

const KEY: i32 = 90;
const OWNER: i32 = 91;
const SERVER: i32 = 92;
// Last nanosecond from which the entire 30-second read interval fits.
const LAST_DWELL_START: u64 = u64::MAX - 30_000_000_000;
const POOL_RECORD: &[u8] = b"EMC2\x00\x00\x34\xfe\x00\x08\xaf\x2f\x00\x65\xcd\x1d";
const RECORD: &[u8] = b"EMC1\x00\x00\x34\xfe\x00\x3b\x58\x08\xe4\x0c\x00\x00";

#[derive(Default)]
struct Run {
    now: u64,
    launches: Vec<i32>,
    stops: Vec<i32>,
    stop_times: Vec<(i32, u64)>,
    withdrawn: Option<u64>,
    reaped: Vec<i32>,
    pipes: BTreeMap<i32, VecDeque<Vec<u8>>>,
    writer_closed: bool,
    eof: bool,
    requests: usize,
    questions: Vec<(u64, bool)>,
    published: bool,
    published_at: u64,
    reply_samples: u8,
    requested: Option<u64>,
    granted: Option<u64>,
    closed: bool,
    sleeping: bool,
    split: usize,
    lines_first: bool,
    line_split: usize,
    polls: usize,
    at_tick: usize,
    previous_tick: u64,
}
impl Run {
    // When SA and then ME (or EOF) become visible, measured from the
    // same question. The second answer tests the post-exit boundary.
    fn fragment_due(&self) -> u64 {
        let last = match mode() {
            "board-write-overlap" | "board-write-stale" if self.requests == 16 => 6_000_000_000,
            "board-write-late" if self.requested.is_some() => 8_000_000_000,
            "board-pool-deadline" if self.published => 8_000_000_000,
            "board-pool-late" if self.published => 2_500_000_000,
            "board-partial-hup" => 3_200_000_000,
            "board-slow-same" | "board-late-same" if !self.published => 6_000_000_000,
            "board-slow-same" => 7_999_999_999,
            "board-late-same" => 8_000_000_000,
            _ => return self.now,
        };
        let delay = if self.pipes[&6].len() == 2 {
            if mode() == "board-pool-late" { 1_000_000_000 } else { 3_000_000_000 }
        } else {
            last
        };
        self.questions.last().unwrap().0 + delay
    }
}
thread_local! { static RUN: RefCell<Run> = RefCell::new(Run::default()); }
fn step<T>(f: impl FnOnce(&mut Run) -> T) -> T {
    RUN.with(|r| f(&mut r.borrow_mut()))
}

// Fail exactly between adjacent observations, preserving the first
// sample at that tick. A poll or syscall is not a prerequisite.
pub(super) fn sample() -> u64 {
    step(|r| {
        // After the final fragment of SAME, receive checks its deadline,
        // challenge timestamps the answer, then the write watch samples
        // again before STAYING or WRITE. Delay only that third observation,
        // never the answer itself or an unrelated periodic renewal.
        if r.reply_samples != 0 {
            r.reply_samples -= 1;
            if r.reply_samples == 0 {
                match (mode(), r.published, r.requested, r.granted) {
                    ("board-write-publish-back", false, _, _)
                    | ("board-write-leave-back", true, Some(_), None) => r.now -= 1,
                    ("board-write-publish-expired", false, _, _)
                    | ("board-write-leave-expired", true, Some(_), None) => r.now += 2_000_000_000,
                    ("board-write-publish-fresh", false, _, _)
                    | ("board-write-leave-fresh", true, Some(_), None) => r.now += 1_999_999_999,
                    _ => {}
                }
            }
        }
        if r.now != r.previous_tick {
            r.at_tick = 0;
            r.previous_tick = r.now;
        }
        r.at_tick += 1;
        match (mode(), r.now, r.at_tick) {
            // From record EOF: receive finishes, start.left() samples
            // the owner, then the new probe deadline reads one tick back.
            ("board-write-probe-back", 1_000_001, 3) => r.now - 1,
            ("board-pool-back-idle", 101_000_000, 2)
            | ("board-write-back-idle", 101_000_000, 2)
            | ("board-pool-back-question", 2_001_000_000, 3) => r.now - 1,
            _ => r.now,
        }
    })
}

pub(super) fn reverse_setup() {
    step(|r| r.now -= 1);
}

pub(super) fn monotonic_ns() -> u64 {
    step(|r| r.now)
}
pub(super) fn sleep(delay: Duration) -> Result<(), ()> {
    step(|r| {
        if mode() == "board-pool-frozen" { return; }
        if matches!(
            mode(),
            "board-ask-frozen" | "board-sim-stalled" | "board-report-stalled"
        ) {
            assert!(!r.sleeping, "continued sleeping on a frozen clock");
            r.sleeping = true;
            return;
        }
        r.sleeping = true;
        r.now += delay.as_nanos() as u64;
        assert!(r.now < 90_000_000_000);
    });
    Ok(())
}

pub(crate) fn pipe() -> Result<(File, File), ()> {
    assert_eq!(step(|r| r.launches.clone()), [KEY]);
    Ok((File(vec![8]), File(vec![9])))
}
impl File {
    pub(super) fn as_raw_fd(&self) -> i32 {
        i32::from(self.0[0])
    }
}
impl Drop for File {
    fn drop(&mut self) {
        if self.0 == b"test card stdin writer" {
            assert!(CARD_WRITER.replace(false));
        }
        if self.0 == [9] && mode().starts_with("board-") {
            step(|r| r.writer_closed = true);
        }
    }
}

pub(super) trait Read {
    fn read(&mut self, buf: &mut [u8]) -> Result<usize, ()>;
}
impl Read for File {
    fn read(&mut self, buf: &mut [u8]) -> Result<usize, ()> {
        step(|r| {
            let fd = self.as_raw_fd();
            let bytes = r
                .pipes
                .get_mut(&fd)
                .unwrap()
                .pop_front()
                .expect("unpolled read");
            if fd == 8 {
                assert!(r.writer_closed);
                assert_eq!(buf.len(), 17);
                if bytes.is_empty() {
                    r.eof = true;
                    if mode() == "board-write-probe-back" {
                        r.now += 1;
                    }
                }
            }
            if fd == 6 && bytes.is_empty() {
                // Pipe hangup remains observable even after EOF was read.
                r.pipes.get_mut(&6).unwrap().push_front(vec![]);
            }
            if fd == 6 && writing() && bytes == b"ME\n" {
                r.reply_samples = 3;
            }
            if fd == 7 && mode() == "board-unsolicited" {
                r.pipes.get_mut(&6).unwrap().push_back(b"SAME\n".to_vec());
            }
            buf[..bytes.len()].copy_from_slice(&bytes);
            Ok(bytes.len())
        })
    }
}
pub(super) trait Write {
    fn write_all(&mut self, buf: &[u8]) -> Result<(), ()>;
}
impl Write for File {
    fn write_all(&mut self, buf: &[u8]) -> Result<(), ()> {
        assert_eq!((self.as_raw_fd(), buf), (5, &b"?"[..]));
        step(|r| {
            if mode() == "board-pool-restart" && r.published {
                assert_eq!(r.launches, [KEY, OWNER, SERVER, 93]);
            } else {
                assert_eq!(r.launches, [KEY, OWNER, SERVER]);
            }
            assert_eq!(r.published, r.requests != 0);
            r.questions.push((r.now, r.reaped.contains(&SERVER)));
            r.requests += 1;
            let stdout = r.pipes.get_mut(&6).unwrap();
            assert!(stdout.is_empty());
            match mode() {
                "board-write-silent" if r.requests == 16 => {}
                "board-write-stale" if r.requested.is_some() => {}
                "board-write-final" if r.reaped.contains(&SERVER) => stdout.push_back(vec![]),
                "board-write-changed" if r.requested.is_some() => stdout.push_back(b"NO\n".to_vec()),
                "board-write-surplus" if r.requested.is_some() => stdout.push_back(b"SAME\n!".to_vec()),
                "board-broken" => return Err(()),
                "board-pool-race" if r.published => {
                    stdout.push_back(vec![]);
                    return Err(());
                }
                "board-silent" => {}
                "board-partial-hup" => {
                    stdout.push_back(b"SA".to_vec());
                    stdout.push_back(vec![]);
                }
                "board-stuck" | "board-fixture-stuck" if r.requests == 2 => {}
                "board-pool-partial" if r.published => stdout.push_back(b"SA".to_vec()),
                "board-pool-stuck" | "board-pool-restart" if r.published => {}
                "board-pool-wrong" if r.published => stdout.push_back(b"NO\n".to_vec()),
                "board-wrong" | "board-pool-before" => stdout.push_back(b"NO\n".to_vec()),
                "board-final" if r.requests == 2 => stdout.push_back(vec![]),
                _ => {
                    stdout.push_back(b"SA".to_vec());
                    stdout.push_back(b"ME\n".to_vec());
                    if mode() == "board-surplus" || (mode() == "board-pool-surplus" && r.published) {
                        stdout.push_back(b"SAME\n".to_vec());
                    }
                }
            }
            Ok(())
        })
    }
}

pub(super) enum PollTimeout {
    Zero,
    Millis(u32),
}
pub(super) enum PollEvents {
    READ,
}
pub(super) struct PollSet(Vec<i32>);
pub(super) struct Event {
    pub fd: i32,
    hup: bool,
}
impl Event {
    pub fn is_err(&self) -> bool {
        mode() == "board-poll-error"
    }
    pub fn is_hup(&self) -> bool {
        self.hup
    }
    pub fn is_readable(&self) -> bool {
        !self.hup
    }
}
impl PollSet {
    pub fn with_capacity(n: usize) -> Self {
        Self(Vec::with_capacity(n))
    }
    pub fn clear(&mut self) {
        self.0.clear();
    }
    pub fn add(&mut self, file: &File, _: PollEvents) {
        self.0.push(file.as_raw_fd());
    }
    pub fn poll(&mut self, timeout: PollTimeout) -> Result<std::vec::IntoIter<Event>, ()> {
        step(|r| {
            r.polls += 1;
            assert!(r.polls < if writing() { 1_000 } else if pool() { 600 } else { 240 }, "unbounded wait");
            let mut events = vec![];
            for &fd in &self.0 {
                if r.pipes[&fd].is_empty() {
                    continue;
                }
                if self.0.len() == 2 && self.0.contains(&8) && ((fd == 8) == r.lines_first) {
                    continue;
                }
                // A zero poll must not see a future fragment either.
                if fd == 6 && r.requests != 0 {
                    let wait = match timeout {
                        PollTimeout::Zero => 0,
                        PollTimeout::Millis(ms) => u64::from(ms) * 1_000_000,
                    };
                    let due = r.fragment_due();
                    if due > r.now + wait {
                        continue;
                    }
                    r.now = r.now.max(due);
                }
                events.push(Event {
                    fd,
                    hup: fd == 8 || r.pipes[&fd].front().unwrap().is_empty(),
                });
            }
            if let PollTimeout::Millis(ms) = timeout {
                assert!((1..=100).contains(&ms));
                if events.is_empty() {
                    // Fault one idle wait only. Reverse the second wait so
                    // a missing guard can continue without unsigned underflow.
                    match mode() {
                        "board-sim-frozen" => {}
                        "board-pool-frozen" if r.published => {}
                        "board-write-stalled" if r.published && !r.sleeping => {}
                        "board-write-back-poll" if r.published && r.now == 101_000_000 => r.now -= 1,
                        _ => r.now += ms as u64 * 1_000_000,
                    }
                    r.sleeping |= r.published;
                    if mode() == "board-pool-idle" && r.published && r.now == 401_000_000 {
                        r.pipes.get_mut(&6).unwrap().push_back(vec![]);
                    }
                }
                if mode() == "board-late" {
                    r.now += 10_000_000_000;
                }
            }
            Ok(events.into_iter())
        })
    }
}

pub(super) fn spawn(cmd: &Command) -> Result<Child, ()> {
    let a = cmd.allow.as_ref().unwrap();
    let grant = BoundResources::parse_descriptor(&cmd.args[0]).unwrap();
    assert_eq!((a.irq_count, a.pci_count), (0, 0));
    let mut child = Child {
        pid: KEY,
        stdin: None,
        stdout: None,
    };
    step(|r| {
        if cmd.power {
            if mode() == "board-pool-restart" && r.published {
                assert_eq!(r.reaped, [KEY]);
                assert!(card_writer_live() && r.closed);
                assert_eq!(cmd.args.len(), 1);
                child.pid = 93;
            } else {
                assert!(r.launches.is_empty());
            }
            assert_eq!((cmd.caps, cmd.perm), (T_CAP_POWER | T_CAP_TCB_DIAL, 0));
            assert_eq!(grant.compatible, SHUTDOWN_KEEPER);
            assert_eq!((a.mmio_count, a.dma_max), (0, 0));
            assert!(!cmd.input && cmd.inherited.is_empty());
        } else if cmd.owner {
            child.pid = OWNER;
            if mode().starts_with("board-fixture") || pool() || mode() == "board-write-sim" {
                assert_eq!((cmd.caps, cmd.perm), (0, 0));
                assert_eq!((a.mmio_count, a.dma_max), (0, 0));
                assert_eq!(
                    grant,
                    BoundResources {
                        compatible: "thylacine,qemu-owner".into(),
                        serves: SERVES_NONE.into(),
                        ..Default::default()
                    }
                );
            } else {
                assert_eq!((cmd.caps, cmd.perm), (T_CAP_HW_CREATE, 0));
                assert_eq!(
                    grant,
                    BoundResources {
                        compatible: "brcm,bcm2835-mbox".into(),
                        serves: SERVES_NONE.into(),
                        mmio: vec![(0xfe00b880, 0x40)],
                        dma_max: 4096,
                        ..Default::default()
                    }
                );
                assert_eq!(
                    (a.mmio_count, a.mmio[0].base, a.mmio[0].size, a.dma_max),
                    (1, 0xfe00b000, 4096, 4096)
                );
            }
            assert_eq!(cmd.args.len(), 2);
            if mode().starts_with("board-ask") {
                assert!(r.launches.is_empty());
                assert_eq!(cmd.args[1], "ask-only");
                assert!(!cmd.input && cmd.inherited.is_empty());
            } else {
                assert_eq!(r.launches, [KEY]);
                assert!(cmd.input && !r.writer_closed);
                assert_eq!(cmd.inherited, [9]);
                assert_eq!(cmd.args[1], if writable() { "pool-record=3" } else { "record=3" });
                let record = match mode() {
                    "board-pool-legacy" | "board-write-legacy" => RECORD,
                    "board-read-pool" => POOL_RECORD,
                    _ if writable() => POOL_RECORD,
                    _ => RECORD,
                };
                child.stdin = Some(File(vec![5]));
                let stream = r.pipes.entry(8).or_default();
                for data in [&record[..r.split], &record[r.split..]] {
                    if !data.is_empty() {
                        stream.push_back(data.to_vec());
                    }
                }
                match mode() {
                    "board-extra" => stream.push_back(vec![0]),
                    "board-bad-ceiling" | "board-pool-record" => stream.front_mut().unwrap()[8] ^= 1,
                    "board-short" => {
                        stream.front_mut().unwrap().pop();
                    }
                    "board-stale" => stream.push_back(RECORD.to_vec()),
                    "board-spawn" => return Err(()),
                    _ => {}
                }
                if mode() != "board-held" {
                    stream.push_back(vec![]);
                }
            }
            let stdout = r.pipes.entry(6).or_default();
            let line = b"READY\n";
            for data in [&line[..r.line_split], &line[r.line_split..]] {
                if !data.is_empty() {
                    stdout.push_back(data.to_vec());
                }
            }
            if matches!(mode(), "board-ask-eof" | "board-pool-refused") {
                stdout.clear();
                stdout.push_back(vec![]);
            }
            if mode() == "board-junk" {
                stdout.back_mut().unwrap().push(0);
            }
            if mode() == "board-early-same" {
                stdout.push_back(b"SAME\n".to_vec());
            }
            child.stdout = Some(File(vec![6]));
        } else {
            assert!(!matches!(mode(), "board-read-pool" | "board-pool-legacy" | "board-write-legacy"),
                    "mixed owner record reached cardfs");
            let rate = if mode().starts_with("board-sim") {
                assert_eq!(r.launches, [KEY]);
                assert!(!r.writer_closed && !r.eof && !r.pipes.contains_key(&6));
                (100_000_000, 100_000_000, true)
            } else {
                assert_eq!(r.launches, [KEY, OWNER]);
                assert!(r.eof && r.pipes[&6].is_empty());
                (71_000_000, 140_000_000, !writable())
            };
            assert!(cmd.input);
            assert_eq!(cmd.inherited, if writable() { &[4][..] } else { &[] });
            assert_eq!(
                (cmd.caps, cmd.perm),
                (T_CAP_HW_CREATE, T_SPAWN_PERM_MAY_POST_SERVICE)
            );
            assert_eq!(grant.mmio, [(0xfe340000, 0x100)]);
            assert_eq!(
                (a.mmio_count, a.mmio[0].base, a.mmio[0].size, a.dma_max),
                (1, 0xfe340000, 4096, 0)
            );
            let tail: Vec<_> = cmd.args[1..].iter().map(|s| Some(s.as_str())).collect();
            let cardfs::boot::Told { input, read_only: ro, notice } = cardfs::boot::told(&tail).unwrap();
            assert_eq!(notice, writable());
            assert_eq!(input.never_above, if writable() { 800_000_000 } else { input.most });
            assert_eq!((input.least, input.most, ro), rate);
            child.pid = SERVER;
            child.stdout = Some(File(vec![7]));
            if matches!(
                mode(),
                "board-probe-hup" | "board-pool-probe" | "board-pool-report" | "board-report" | "board-report-stalled"
            ) {
                r.pipes.get_mut(&6).unwrap().push_back(vec![]);
            }
            if mode() == "board-server-spawn" {
                return Err(());
            }
            child.stdin = Some(File::card_writer());
            let stdout = r.pipes.entry(7).or_default();
            match mode() {
                "board-sim-eof" => stdout.push_back(vec![]),
                "board-probe-partial" => {
                    stdout.push_back(b"REA".to_vec());
                    stdout.push_back(vec![]);
                }
                "board-sim-wrong" => stdout.push_back(b"READY!\n".to_vec()),
                _ => stdout.push_back(b"READY\n".to_vec()),
            }
            if matches!(
                mode(),
                "board-probe-timeout"
                    | "board-probe-hup"
                    | "board-sim-frozen"
                    | "board-sim-timeout"
            ) {
                stdout.clear();
            }
        }
        r.launches.push(child.pid);
        Ok(())
    })?;
    Ok(child)
}

pub(super) fn check(pid: i32) -> Result<Option<ExitStatus>, ()> {
    step(|r| {
        assert!(!r.reaped.contains(&pid));
        if pid == SERVER {
            assert!(card_writer_live());
        }
        let exit = match (pid, mode()) {
            (OWNER, "board-ask" | "board-ask-eof") => r.sleeping,
            (OWNER, "board-report") => r.now >= 201_000_000,
            (OWNER, "board-ask-timeout") => false,
            (OWNER, "board-pool-refused" | "board-pool-report") if r.now > 1_000_000 => {
                assert!(!card_writer_live());
                assert_eq!(event(|l| l.closed.clone()), [4]);
                r.now >= 201_000_000
            }
            (OWNER, "board-pool-idle") if r.reaped.contains(&SERVER) => {
                r.now >= 601_000_000
            }
            (OWNER, "board-pool-report-lost" | "board-pool-hup-report-lost")
                if r.reaped.contains(&SERVER) =>
            {
                r.reaped.push(pid);
                return Err(());
            }
            (OWNER, "board-pool-lost-owner") | (SERVER, "board-pool-lost-server")
                if r.launches.contains(&SERVER) =>
            {
                r.reaped.push(pid);
                return Err(());
            }
            (OWNER, "board-dead") => r.eof,
            (OWNER, "board-lost") if r.eof => {
                r.reaped.push(pid);
                return Err(());
            }
            (OWNER, "board-probe-dead") => r.launches.contains(&SERVER),
            (OWNER, "board-owner-exit") => r.published,
            (OWNER, "board-after") => r.reaped.contains(&SERVER),
            (KEY, "board-key-exit" | "board-sim-key") => r.launches.contains(&SERVER),
            (KEY, "board-sim-end-key") => r.reaped.contains(&SERVER),
            (KEY, "board-watch-key") => r.published && r.sleeping,
            (SERVER, "board-fixture-dies") => r.now > 3_200_000_000,
            (SERVER, "board-write-before") => r.requested.is_some(),
            (SERVER, "board-write-mid") => r.requested.is_some() && r.pipes[&6].len() == 1,
            (KEY, "board-write-key") | (OWNER, "board-write-owner") => r.requested.is_some(),
            (OWNER, "board-write-after") => r.granted.is_some(),
            (SERVER, _) if writing() => r.granted.is_some_and(|at| r.now >= at + 2_500_000_000),
            (SERVER, "board-long") => r.now >= 4_501_000_000,
            (SERVER, "board-mid-exit") => r.requests == 2 && r.pipes[&6].len() == 1,
            (
                SERVER,
                "board-owner-exit" | "board-watch-key" | "board-stuck" | "board-fixture-stuck",
            ) => false,
            (SERVER, _) => r.published && r.sleeping,
            _ => false,
        };
        if !exit {
            return Ok(None);
        }
        r.reaped.push(pid);
        Ok(Some(ExitStatus(i32::from(matches!(
            mode(),
            // An owner that reports a withdrawal exits unsuccessfully.
            "board-server-error" | "board-sim-error" | "board-report" | "board-pool-idle"
        )))))
    })
}
pub(super) fn kill(pid: i32) -> Result<(), ()> {
    step(|r| {
        assert!(!r.reaped.contains(&pid));
        if writing() && pid == SERVER {
            assert!(!card_writer_live(), "killed before dropping the stop pipe");
        }
        r.stops.push(pid);
        r.stop_times.push((pid, r.now));
        Ok(())
    })
}
pub(super) fn reap(pid: i32) -> Result<(), ()> {
    step(|r| {
        assert_eq!(r.stops.last(), Some(&pid));
        assert!(!r.reaped.contains(&pid));
        r.reaped.push(pid);
        Ok(())
    })
}
pub(crate) fn publish() -> Result<(), ()> {
    step(|r| {
        if mode().starts_with("board-sim") {
            assert_eq!(r.requests, 0);
        } else {
            assert_eq!(r.requests, 1);
            assert!(r.pipes[&6].is_empty());
        }
        if matches!(mode(), "board-publish" | "board-sim-publish" | "board-pool-publish") {
            return Err(());
        }
        r.published = true;
        r.published_at = r.now;
        if mode() == "board-watch-hup" || mode().starts_with("board-pool-hup") {
            r.pipes.get_mut(&6).unwrap().push_back(vec![]);
        }
        Ok(())
    })
}

pub(crate) fn close_report() -> i64 {
    step(|r| {
        if writing() {
            assert!(!r.closed);
            if r.granted.is_some() {
                assert_eq!(event(|l| l.closed.clone()), [4]);
            }
        } else {
            assert!(r.published && !r.closed);
        }
        r.closed = true;
        if matches!(mode(), "board-sim-close" | "board-pool-close") {
            -1
        } else {
            0
        }
    })
}

fn ram() -> Tree {
    let mut t = fixture();
    t.props.remove(MARK);
    t.props.remove(BOOT);
    t
}

fn start(
    t: &Tree,
    case: &'static str,
    split: usize,
    line_split: usize,
    lines_first: bool,
) -> (i64, Run) {
    event(|l| {
        *l = Log {
            tree: t.clone(),
            mode: case,
            ..Log::default()
        }
    });
    step(|r| {
        *r = Run {
            now: match case {
                "board-write-dwell-last" => LAST_DWELL_START,
                "board-write-dwell-overflow" => LAST_DWELL_START + 1,
                _ => 1_000_000,
            },
            split,
            line_split,
            lines_first,
            ..Run::default()
        }
    });
    let status = if case == "board-write-sim" {
        writer_fixture::rs_main()
    } else if writing() {
        writer::rs_main()
    } else if case.starts_with("board-ask") {
        diagnostic::rs_main()
    } else if case.starts_with("board-sim") {
        rehearsal::rs_main()
    } else if case.starts_with("board-fixture") {
        owner_fixture::rs_main()
    } else {
        reader::rs_main()
    };
    assert!(!card_writer_live());
    let run = step(std::mem::take);
    assert_eq!(run.reaped.len(), run.launches.len(), "{case}");
    assert_eq!(
        event(|l| l.line.clone()),
        if run.granted.is_some() {
            &b"STAYING\nWRITE\n"[..]
        } else if run.published {
            &b"STAYING\n"[..]
        } else {
            &[]
        }
    );
    (status, run)
}

#[test]
fn diagnostic_cannot_launch_card() {
    let mut t = ram();
    t.props.remove(&format!("{NODE}/reg"));
    let (rc, r) = start(&t, "board-ask", 0, 3, false);
    assert_eq!(rc, 0);
    assert_eq!(r.launches, [OWNER]);
    assert!(!r.published && r.requests == 0 && !r.writer_closed);
    let (rc, r) = start(&t, "board-ask-timeout", 0, 0, false);
    assert_eq!((rc, r.stops), (1, vec![OWNER]));
}

#[test]
fn two_pipes_both_orders() {
    let t = ram();
    for split in 0..=16 {
        for line in 0..=6 {
            for first in [false, true] {
                let (rc, r) = start(&t, "board-ok", split, line, first);
                assert_eq!(rc, 0, "split {split} line {line} first {first}");
                assert!(r.eof && r.published);
                assert_eq!(r.launches, [KEY, OWNER, SERVER]);
                assert_eq!(r.requests, 2);
                assert_eq!(r.stops, [OWNER, KEY]);
            }
        }
    }
}

#[test]
fn reader_refuses_a_pool_record() {
    let (rc, r) = start(&ram(), "board-read-pool", 10, 3, false);
    assert_eq!(rc, 1);
    assert_eq!(r.launches, [KEY, OWNER]);
    assert!(r.eof && r.writer_closed && !r.published);
}

#[test]
fn require_exact_record_and_live_owner() {
    let t = ram();
    for case in [
        "board-spawn",
        "board-extra",
        "board-junk",
        "board-bad-ceiling",
        "board-short",
        "board-stale",
        "board-early-same",
        "board-held",
        "board-late",
        "board-dead",
        "board-lost",
        "board-poll-error",
    ] {
        let (rc, r) = start(&t, case, 16, 6, false);
        assert_eq!(rc, 1, "{case}");
        assert!(!r.launches.contains(&SERVER) && !r.published, "{case}");
        assert!(r.writer_closed, "{case}");
        if case == "board-late" {
            // One expired timed poll and the zero-time HUP check on failure.
            assert_eq!(r.polls, 2);
            assert_eq!(r.now, 10_001_000_000);
        }
    }
}

#[test]
fn revoke_before_publication() {
    let t = ram();
    for case in [
        "board-server-spawn",
        "board-probe-dead",
        "board-probe-timeout",
        "board-key-exit",
        "board-broken",
        "board-silent",
        "board-wrong",
        "board-unsolicited",
        "board-surplus",
        "board-publish",
    ] {
        let (rc, r) = start(&t, case, 16, 6, false);
        assert_eq!(rc, 1, "{case}");
        assert!(!r.published, "{case}");
        if case != "board-server-spawn" {
            assert_eq!(r.stops[0], SERVER, "{case}");
        }
        if case == "board-unsolicited" {
            assert_eq!(r.requests, 0);
        }
        if case == "board-silent" {
            assert_eq!(r.stop_times[0], (SERVER, 8_001_000_000));
        }
    }
}

#[test]
fn one_deadline_for_a_split_confirmation() {
    // At publication the owner can have one firmware query in flight
    // and still owe a fresh one. A clean server exit needs a new check.
    for (case, expected, elapsed) in [
        ("board-slow-same", 0, 7_999_999_999),
        ("board-late-same", 1, 8_000_000_000),
    ] {
        let (rc, r) = start(&ram(), case, 16, 6, false);
        assert!(r.published && r.closed, "{case}");
        assert_eq!(r.questions, [(1_000_000, false), (6_101_000_000, true)]);
        assert_eq!(r.now - r.questions[1].0, elapsed);
        assert_eq!(rc, expected, "{case}");
        assert_eq!(r.stops, [OWNER, KEY]);
    }
}

#[test]
fn withdrawal_interrupts_an_incomplete_confirmation() {
    let (rc, r) = start(&ram(), "board-partial-hup", 16, 6, false);
    assert_eq!(rc, 1);
    assert!(!r.published);
    assert_eq!(r.requests, 1);
    assert_eq!(r.stop_times[0], (SERVER, 3_201_000_000));
    assert_eq!(r.stop_times[1], (OWNER, 4_201_000_000));
    assert_eq!(r.stops, [SERVER, OWNER, KEY]);
    assert!(event(|l| l
        .messages
        .contains("owner closed stdout before SAME")));
}

#[test]
fn closing_stdout_revokes_a_live_owner() {
    for case in ["board-probe-hup", "board-watch-hup"] {
        let (rc, r) = start(&ram(), case, 16, 6, true);
        assert_eq!(rc, 1, "{case}");
        assert_eq!(r.published, case == "board-watch-hup");
        assert_eq!(r.stop_times[0], (SERVER, 1_000_000), "{case}");
        assert_eq!(r.stop_times[1], (OWNER, 1_001_000_000), "{case}");
        assert_eq!(r.stops, [SERVER, OWNER, KEY], "{case}");
    }
}

#[test]
fn withdrawal_allows_a_bounded_report() {
    let (rc, r) = start(&ram(), "board-report", 16, 6, true);
    assert_eq!(rc, 1);
    assert!(!r.published);
    assert_eq!(r.stop_times, [(SERVER, 1_000_000), (KEY, 201_000_000)]);
    assert_eq!(r.reaped, [SERVER, OWNER, KEY]);
    let (rc, r) = start(&ram(), "board-report-stalled", 16, 6, true);
    assert_eq!(rc, 1);
    assert!(r.sleeping);
    assert_eq!(r.stops, [SERVER, OWNER, KEY]);
    let (rc, r) = start(&ram(), "board-ask-eof", 16, 6, true);
    assert_eq!(rc, 1);
    assert_eq!(r.reaped, [OWNER]);
    assert!(r.stops.is_empty());
}

#[test]
fn challenge_during_service_and_again_after_exit() {
    let (rc, r) = start(&ram(), "board-long", 16, 6, false);
    assert_eq!(rc, 0);
    assert_eq!(
        r.questions,
        [
            (1_000_000, false),
            (2_001_000_000, false),
            (4_001_000_000, false),
            (4_501_000_000, true),
        ]
    );
    // Clean server exit between SA and ME must not consume the final check.
    let (rc, r) = start(&ram(), "board-mid-exit", 16, 6, false);
    assert_eq!(rc, 0);
    assert_eq!(
        r.questions,
        [
            (1_000_000, false),
            (2_001_000_000, false),
            (2_001_000_000, true),
        ]
    );
    let (rc, r) = start(&ram(), "board-stuck", 16, 6, false);
    assert_eq!(rc, 1);
    assert!(r.published);
    assert_eq!(r.requests, 2);
    assert_eq!(r.stop_times[0], (SERVER, 10_001_000_000));
    assert_eq!(r.stops, [SERVER, OWNER, KEY]);
}

#[test]
fn keeper_loss_during_watch_stops_the_server() {
    let (rc, r) = start(&ram(), "board-watch-key", 16, 6, false);
    assert_eq!(rc, 1);
    assert!(r.published);
    assert_eq!(r.stops, [SERVER, OWNER]);
    assert_eq!(r.reaped, [KEY, SERVER, OWNER]);
    assert_eq!(r.now, 101_000_000);
}

#[test]
fn loss_voids_the_comparison() {
    for case in [
        "board-owner-exit",
        "board-final",
        "board-server-error",
        "board-after",
    ] {
        let (rc, r) = start(&ram(), case, 12, 4, true);
        assert_eq!(rc, 1, "{case}");
        assert!(r.published, "{case}");
        assert_eq!(r.launches, [KEY, OWNER, SERVER]);
        if case == "board-owner-exit" {
            assert_eq!(r.stops, [SERVER, KEY]);
        }
        if case == "board-final" {
            assert_eq!(r.requests, 2);
        }
    }
}

#[test]
fn scope_of_the_board_grants() {
    let t = ram();
    let mut bad = t.clone();
    bad.props.insert(MARK.into(), vec![]);
    assert!(board::diagnostic(&bad).is_err());
    bad = t.clone();
    bad.props.insert(BOOT.into(), WORDS.into());
    assert!(board::comparison(&bad).is_err());
    let mut overlap = t.props["/soc/ranges"].clone();
    overlap.extend(cells(&[0x7e00b900, 0, 0xfe00b900, 0x100]));
    for (field, b) in [
        ("/soc/ranges", overlap),
        ("/soc/ranges", cells(&[0x7e000000, 0, 0xfe000000, 0xb900])),
        ("/soc/ranges", cells(&[0x7e000000, 0, 0xff000000, 0x10000])),
        (
            "/soc/ranges",
            cells(&[0x7e000000, 0xffffffff, 0xfffff000, 0x1800000]),
        ),
        ("/soc/ranges", vec![0; 17]),
        ("/soc/#address-cells", cells(&[2])),
        ("/soc/dma-ranges", cells(&[0, 0, 0, 0x40000000])),
        ("/soc/firmware/mboxes", cells(&[0xdd])),
        ("/soc/firmware/status", b"disabled\0".to_vec()),
        ("/soc/mailbox@7e00b880/status", b"disabled\0".to_vec()),
        ("/soc/mailbox@7e00b880/reg", cells(&[0x7e00b840, 0x3c])),
        ("/soc/mailbox@7e00b880/#mbox-cells", cells(&[1])),
        (
            "/soc/mailbox@7e00b880/compatible",
            b"brcm,bcm2711-vchiq\0".to_vec(),
        ),
        ("/chosen/phandle", cells(&[0x31])),
        ("/soc/mailbox@7e00b880/linux,phandle", cells(&[0x32])),
    ] {
        let mut bad = t.clone();
        bad.props.insert(field.into(), b);
        assert!(board::diagnostic(&bad).is_err(), "{field}");
        let (rc, r) = start(&bad, "board-bad", 16, 6, false);
        assert!(rc == 1 && r.launches.is_empty(), "{field}");
    }
}

#[test]
fn bad_providers_identify_the_property_before_launch() {
    let t = ram();
    for field in [
        "/soc/compatible",
        "/soc/#size-cells",
        "/soc/firmware/compatible",
        "/soc/cprman@7e101000/reg",
        "/soc/cprman@7e101000/#clock-cells",
        "/sd_vcc_reg/enable-active-high",
        "/sd_vcc_reg/regulator-min-microvolt",
        "/sd_vcc_reg/regulator-max-microvolt",
        "/sd_io_1v8_reg/regulator-min-microvolt",
        "/sd_io_1v8_reg/regulator-max-microvolt",
    ] {
        let mut bad = t.clone();
        assert!(bad.props.remove(field).is_some());
        let (rc, r) = start(&bad, "board-bad", 16, 6, false);
        assert!(rc == 1 && r.launches.is_empty(), "{field}");
        assert!(event(|l| l.messages.contains(field)), "{field}");
        bad.props.insert(field.into(), vec![0xde, 0xad, 0xbe, 0xef]);
        let (rc, r) = start(&bad, "board-bad", 16, 6, false);
        assert!(rc == 1 && r.launches.is_empty(), "{field}");
        assert!(
            event(|l| l.messages.contains(field) && l.messages.contains("[de, ad, be, ef]")),
            "{field}"
        );
    }
    let mut bad = t;
    bad.props.insert("/soc/#size-cells".into(), vec![27; 4096]);
    assert_eq!(start(&bad, "board-bad", 16, 6, false).0, 1);
    event(|l| {
        assert!(l.messages.contains("4096 bytes"));
        assert!(!l.messages.contains('\x1b'));
        assert_eq!(l.messages.matches("1b").count(), 32);
    });
}

fn refusal(t: &Tree, ask: bool) -> String {
    let (rc, run) = start(t, if ask { "board-ask" } else { "board-bad" }, 16, 6, false);
    assert!(rc == 1 && run.launches.is_empty() && !run.published);
    event(|l| l.messages.clone())
}

#[test]
fn no_host_explains_the_search() {
    let mut t = ram();
    let roots = t.dirs.get_mut("").unwrap();
    roots.retain(|name| name != "emmc2-bus@fe000000");
    assert!(refusal(&t, false).contains("no emmc2-bus or emmc2bus under /hw"));

    let mut t = ram();
    t.dirs.get_mut(BUS).unwrap().clear();
    assert!(refusal(&t, false).contains(&format!("no children under /hw{BUS}")));

    let mut t = ram();
    let key = format!("{NODE}/compatible");
    t.props.remove(&key);
    assert!(refusal(&t, false).contains(&format!("missing /hw{key}")));
    for path in [format!("{BUS}/status"), format!("{NODE}/status"), key] {
        let mut t = ram();
        t.props.insert(path.clone(), vec![27, 0, 10, 255]);
        let text = refusal(&t, false);
        assert!(text.contains(&format!("/hw{path} has 4 bytes, starts [1b, 00, 0a, ff]")));
        assert!(!text.contains('\x1b'));
        t.props.insert(path.clone(), vec![27; 4097]);
        let text = refusal(&t, false);
        assert!(text.contains(&format!("cannot read /hw{path}")));
        assert!(!text.contains("no enabled EMMC2 host"));
    }
}

#[test]
fn skipped_siblings_stay_quiet_on_success() {
    let mut t = ram();
    for child in ["off", "different", "missing"] {
        t.dirs.get_mut(BUS).unwrap().insert(0, child.into());
        t.dirs.insert(format!("{BUS}/{child}"), vec![]);
    }
    t.props
        .insert(format!("{BUS}/off/status"), b"disabled\0".to_vec());
    t.props
        .insert(format!("{BUS}/different/compatible"), vec![27; 4096]);
    let (rc, r) = start(&t, "board-ok", 16, 6, false);
    assert!(rc == 0 && r.published);
    assert!(!event(|l| l.messages.contains(&format!("/hw{BUS}/"))));
    t.props
        .insert(format!("{NODE}/status"), b"disabled\0".to_vec());
    let text = refusal(&t, false);
    for field in [
        "off/status",
        "different/compatible",
        "missing/compatible",
        "mmc@7e340000/status",
    ] {
        assert!(text.contains(&format!("/hw{BUS}/{field}")), "{field}");
    }
    assert!(text.contains("4096 bytes"));
    assert_eq!(text.matches("1b").count(), 32);
}

#[test]
fn report_limit_does_not_limit_discovery() {
    let mut t = ram();
    // Two extra buses before the real one. A global bound on remembered
    // lines must neither hide a valid host nor restart at the next bus.
    for bus in ["emmc2bus@a", "emmc2-bus@b"] {
        t.dirs.get_mut("").unwrap().insert(0, bus.into());
        for key in ["compatible", "#address-cells", "#size-cells", "ranges"] {
            t.props.insert(
                format!("/{bus}/{key}"),
                t.props[&format!("{BUS}/{key}")].clone(),
            );
        }
        let children: Vec<_> = (0..130).map(|i| format!("other@{i}")).collect();
        for child in &children {
            t.dirs.insert(format!("/{bus}/{child}"), vec![]);
        }
        t.dirs.insert(format!("/{bus}"), children);
    }
    let (rc, r) = start(&t, "board-ok", 16, 6, false);
    assert!(rc == 0 && r.published);
    assert!(!event(
        |l| l.messages.contains("other@") || l.messages.contains("omitted")
    ));
    t.props.remove(&format!("{NODE}/compatible"));
    let text = refusal(&t, false);
    assert_eq!(text.matches("missing /hw/emmc2").count(), 256);
    assert!(text.contains("5 more EMMC2 candidates omitted"));
}

#[test]
fn rejected_phandles_show_the_property_and_bytes() {
    let mailbox = "/soc/mailbox@7e00b880";
    let key = format!("{mailbox}/phandle");
    let linux = format!("{mailbox}/linux,phandle");
    let mut t = ram();
    t.props.insert(linux.clone(), cells(&[0x32]));
    let text = refusal(&t, true);
    for (name, value) in [(&key, "31"), (&linux, "32")] {
        assert!(text.contains(&format!(
            "/hw{name} has 4 bytes, starts [00, 00, 00, {value}]"
        )));
    }

    for name in [&key, &linux] {
        for bytes in [vec![27, 10], vec![], cells(&[0]), cells(&[u32::MAX])] {
            let mut t = ram();
            t.props.remove(&key);
            t.props.insert(name.clone(), bytes.clone());
            let text = refusal(&t, true);
            let line = format!("/hw{name} has {} bytes, starts {bytes:02x?}", bytes.len());
            assert!(text.contains(&line));
            assert!(!text.contains('\x1b'));
        }
    }

    let mut t = ram();
    t.props.insert(linux.clone(), cells(&[0x31]));
    assert!(board::diagnostic(&t).is_ok());
    t.props.remove(&key);
    assert!(board::diagnostic(&t).is_ok());
    t.props.insert("/chosen/phandle".into(), cells(&[0x31]));
    let text = refusal(&t, true);
    for field in ["/chosen/phandle", &linux] {
        assert!(text.contains(&format!("/hw{field} has 4 bytes, starts [00, 00, 00, 31]")));
    }
    assert!(!text.contains(&format!("/hw{key} has")));
    t.props.insert(key.clone(), cells(&[0x31]));
    let text = refusal(&t, true);
    assert!(text.contains(&format!("/hw{key} has")));
    assert!(text.contains(&format!("/hw{linux} has")));
    t.props.insert(linux.clone(), vec![0; 4097]);
    assert!(refusal(&t, true).contains(&format!("cannot read /hw{linux}")));
}

#[test]
fn query_reports_late_soc_rows_with_a_bound() {
    let mut t = ram();
    let path = "/soc/ranges";
    let mut rows = t.props[path].clone();
    assert_eq!(rows.len(), 48);
    // A zero length invalidates the third row. Keep the two good rows.
    rows[44..].fill(0);
    for size in [48, 64, 4096] {
        rows.resize(size, 0x1b);
        t.props.insert(path.into(), rows.clone());
        let (rc, r) = start(&t, "board-ask", 0, 3, false);
        assert!(rc == 1 && r.launches.is_empty());
        let prefix = &rows[..size.min(64)];
        let line = format!("/hw{path} has {size} bytes, starts {prefix:02x?}");
        assert!(event(|l| l.messages.contains(&line)));
    }
}

#[test]
fn refusals_show_the_bytes_used() {
    let t = ram();
    for field in [
        "/compatible".into(),
        "/status".into(),
        "/#address-cells".into(),
        "/#size-cells".into(),
        "/soc/ranges".into(),
        "/soc/status".into(),
        format!("{BUS}/compatible"),
        format!("{BUS}/ranges"),
        format!("{BUS}/#address-cells"),
        format!("{BUS}/#size-cells"),
        format!("{NODE}/reg"),
        "/aliases/mmc0".into(),
    ] {
        let mut bad = t.clone();
        bad.props
            .insert(field.clone(), vec![0x1b, 0x0a, 0x00, 0xff]);
        let (rc, r) = start(&bad, "board-bad", 16, 6, false);
        assert!(rc == 1 && r.launches.is_empty(), "{field}");
        let line = format!("/hw{field} has 4 bytes, starts [1b, 0a, 00, ff]");
        assert!(event(|l| l.messages.contains(&line)), "{field}");
    }
    // Both translations are structurally valid but name the wrong page.
    for (field, bytes, also) in [
        (
            "/soc/ranges".into(),
            cells(&[0x7e000000, 0, 0xff000000, 0x10000]),
            None,
        ),
        (
            format!("{BUS}/ranges"),
            cells(&[0, 0x7e000000, 0, 0xfdccb000, 0x1800000]),
            Some(format!("{NODE}/reg")),
        ),
    ] {
        let mut bad = t.clone();
        bad.props.insert(field.clone(), bytes.clone());
        let (rc, r) = start(&bad, "board-bad", 16, 6, false);
        assert!(rc == 1 && r.launches.is_empty());
        let line = format!("/hw{field} has {} bytes, starts {bytes:02x?}", bytes.len());
        assert!(event(|l| l.messages.contains(&line)), "{field}");
        if let Some(path) = also {
            assert!(event(|l| l
                .messages
                .contains(&format!("/hw{path} has 12 bytes"))));
        }
    }
}

#[test]
fn only_the_verified_slot() {
    let t = ram();
    for (field, values) in [
        (
            format!("{BUS}/ranges"),
            vec![0, 0x7e000000, 0, 0xfdccb000, 0x1800000],
        ),
        (format!("{NODE}/clocks"), vec![8, 52]),
        (format!("{NODE}/vqmmc-supply"), vec![0x38]),
        (format!("{NODE}/vmmc-supply"), vec![0x37]),
        ("/sd_io_1v8_reg/gpios".into(), vec![11, 4, 1]),
        ("/sd_io_1v8_reg/states".into(), vec![1800000, 0, 3300000, 1]),
        ("/sd_io_1v8_reg/regulator-settling-time-us".into(), vec![1]),
        ("/sd_vcc_reg/gpio".into(), vec![11, 4, 0]),
        ("/soc/firmware/gpio/#gpio-cells".into(), vec![3]),
    ] {
        let mut bad = t.clone();
        bad.props.insert(field.clone(), cells(&values));
        assert!(board::comparison(&bad).is_err(), "{field}");
    }
    let mut renamed = t.clone();
    renamed
        .props
        .insert("/soc/mailbox@7e00b880/phandle".into(), cells(&[0x777]));
    renamed
        .props
        .insert("/soc/firmware/mboxes".into(), cells(&[0x777]));
    assert!(board::comparison(&renamed).is_ok());
}

const SIM_MARK: &str = "/chosen/thylacine,qemu-read";

fn simulation() -> Tree {
    let mut t = ram();
    t.props.insert(SIM_MARK.into(), vec![]);
    t
}

#[test]
fn rehearsal_requires_its_own_tree() {
    let t = simulation();
    assert!(board::diagnostic(&t).is_err());
    assert!(board::comparison(&t).is_err());
    assert!(card::plan(&t, None).is_err());
    assert!(start(&t, "board-ok", 16, 6, false).1.launches.is_empty());
    for (field, bytes) in [
        (SIM_MARK, vec![0]),
        (MARK, vec![]),
        (BOOT, WORDS.to_vec()),
        ("/aliases/mmc0", b"/another\0".to_vec()),
    ] {
        let mut bad = t.clone();
        bad.props.insert(field.into(), bytes);
        let (rc, r) = start(&bad, "board-sim", 0, 0, false);
        assert!(rc == 1 && r.launches.is_empty(), "{field}");
    }
    for bad in [ram(), fixture()] {
        let (rc, r) = start(&bad, "board-sim", 0, 0, false);
        assert!(rc == 1 && r.launches.is_empty());
    }
}

#[test]
fn rehearsal_owner_gets_only_the_protocol() {
    let mut t = ram();
    t.props.insert(card::QEMU_OWNER.into(), vec![]);
    t.props.insert(
        "/chosen/thylacine,owner-scenario".into(),
        b"good\0".to_vec(),
    );
    let (rc, r) = start(&t, "board-fixture", 5, 3, false);
    assert_eq!(rc, 0);
    assert_eq!(r.launches, [KEY, OWNER, SERVER]);
    assert!(r.eof && r.published && r.closed);
    assert_eq!(r.requests, 2);
    assert_eq!(r.stops, [OWNER, KEY]);
    assert!(event(|l| l.messages.contains("QEMU ONLY")));
    let (rc, r) = start(&t, "board-fixture-stuck", 16, 6, false);
    assert_eq!(rc, 1);
    assert_eq!(r.stop_times[0], (SERVER, 10_001_000_000));
    assert_eq!(r.stops, [SERVER, OWNER, KEY]);
}

#[test]
fn owner_fixture_is_a_separate_ram_entry() {
    for name in [card::QEMU_OWNER, card::OWNER_SCENARIO, card::WARDEN_DIES] {
        let mut t = ram();
        t.props.insert(name.into(), vec![]);
        assert!(board::diagnostic(&t).is_err());
        assert!(board::comparison(&t).is_err());
        assert!(card::plan(&t, None).is_err());
        let mut sim = simulation();
        sim.props.insert(name.into(), vec![]);
        assert!(board::rehearsal(&sim).is_err());
        let mut installed = fixture();
        installed.props.insert(name.into(), vec![]);
        assert!(card::plan(&installed, Some(100_000_000)).is_err());
    }
    for (field, bytes) in [
        (card::QEMU_OWNER, vec![0]),
        (SIM_MARK, vec![]),
        (MARK, vec![]),
        (BOOT, WORDS.to_vec()),
        ("/aliases/mmc0", b"/another\0".to_vec()),
    ] {
        let mut bad = ram();
        bad.props.insert(card::QEMU_OWNER.into(), vec![]);
        bad.props.insert(field.into(), bytes);
        let (rc, r) = start(&bad, "board-fixture", 0, 0, false);
        assert!(rc == 1 && r.launches.is_empty(), "{field}");
    }
    for bad in [ram(), fixture(), simulation()] {
        let (rc, r) = start(&bad, "board-fixture", 0, 0, false);
        assert!(rc == 1 && r.launches.is_empty());
    }
}

// Sample the syscall boundary. The harness will unwind after this point.
// Only a guest can demonstrate the kernel's close and the watcher's exit.
pub(crate) fn abrupt_exit(status: i64) -> ! {
    if matches!(mode(), "board-pool-join" | "board-pool-join-start" | "board-pool-join-new") {
        assert!(card_writer_live() && !event(|l| l.joined));
        assert_eq!(step(|r| r.published), mode() == "board-pool-join");
        if mode() == "board-pool-join-new" {
            libthyla_rs::service_worker::discard();
        }
        std::panic::panic_any(("join", status));
    }
    let now = step(|r| {
        assert!(r.published && r.closed && card_writer_live());
        assert!(r.reaped.is_empty() && r.stops.is_empty());
        assert_eq!(r.questions, [(1_000_000, false), (2_001_000_000, false)]);
        assert!(r.pipes[&6].is_empty());
        r.now
    });
    std::panic::panic_any((status, now))
}

#[test]
fn only_the_owner_fixture_can_abandon_a_live_server() {
    let mut t = ram();
    t.props.insert(card::QEMU_OWNER.into(), vec![]);
    t.props.insert(card::WARDEN_DIES.into(), vec![]);
    for (marker, scenario) in [
        (vec![], None),
        (vec![], Some(&b"stuck-after=3\0"[..])),
        (vec![0], Some(&b"good\0"[..])),
    ] {
        let mut bad = t.clone();
        bad.props.insert(card::WARDEN_DIES.into(), marker);
        if let Some(s) = scenario {
            bad.props.insert(card::OWNER_SCENARIO.into(), s.to_vec());
        }
        let (rc, r) = start(&bad, "board-fixture", 0, 0, false);
        assert!(rc == 1 && r.launches.is_empty());
    }
    t.props
        .insert(card::OWNER_SCENARIO.into(), b"good\0".to_vec());
    // A fast comparison can finish before the fault. Never count that
    // as a successful run of this scenario.
    let (rc, r) = start(&t, "board-fixture", 0, 0, false);
    assert_eq!(rc, 1);
    assert!(r.reaped.contains(&SERVER));
    assert!(event(|l| l
        .messages
        .contains("before the planned Warden exit")));
    let exit = std::panic::catch_unwind(|| start(&t, "board-fixture-dies", 0, 0, false))
        .err()
        .expect("rehearsal returned without abrupt exit");
    assert_eq!(exit.downcast_ref::<(i64, u64)>(), Some(&(1, 3_001_000_000)));
}

#[test]
fn read_rehearsal_has_no_mailbox() {
    let (rc, r) = start(&simulation(), "board-sim", 0, 0, false);
    assert_eq!(rc, 0);
    assert!(event(|l| l.messages.contains("QEMU ONLY")));
    assert_eq!(r.launches, [KEY, SERVER]);
    assert!(r.published && r.closed && r.sleeping);
    assert_eq!(r.requests, 0);
    assert_eq!(r.reaped, [SERVER, KEY]);
    assert_eq!(r.stops, [KEY]);
}

#[test]
fn rehearsal_failure_is_final() {
    for case in [
        "board-sim-publish",
        "board-sim-close",
        "board-sim-timeout",
        "board-sim-key",
        "board-sim-error",
        "board-sim-end-key",
    ] {
        let (rc, r) = start(&simulation(), case, 0, 0, false);
        assert_eq!(rc, 1, "{case}");
        assert_eq!(r.launches, [KEY, SERVER]);
        assert_eq!(
            r.published,
            matches!(
                case,
                "board-sim-close" | "board-sim-error" | "board-sim-end-key"
            )
        );
        if !matches!(case, "board-sim-error" | "board-sim-end-key") {
            assert_eq!(r.stops[0], SERVER, "{case}");
        }
    }
}

#[test]
fn a_stalled_clock_ends_startup() {
    let (rc, r) = start(&simulation(), "board-sim-frozen", 0, 0, false);
    assert_eq!((rc, r.published, r.stops), (1, false, vec![SERVER, KEY]));
    let (rc, r) = start(&simulation(), "board-sim-stalled", 0, 0, false);
    assert_eq!((rc, r.published, r.stops), (1, true, vec![SERVER, KEY]));
    let (rc, r) = start(&ram(), "board-ask-frozen", 0, 0, false);
    assert_eq!((rc, r.published, r.stops), (1, false, vec![OWNER]));
}

#[test]
fn identify_the_closed_reply_pipe() {
    for (tree, case, message) in [
        (ram(), "board-ask-eof", "owner closed stdout before READY"),
        (
            ram(),
            "board-probe-partial",
            "cardfs closed stdout before READY",
        ),
        (
            simulation(),
            "board-sim-eof",
            "cardfs closed stdout before READY",
        ),
        (simulation(), "board-sim-wrong", "wrong board line"),
        (ram(), "board-final", "owner closed stdout before SAME"),
    ] {
        let (rc, run) = start(&tree, case, 16, 6, false);
        assert_eq!(rc, 1, "{case}");
        assert_eq!(run.published, case == "board-final", "{case}");
        assert!(event(|l| l.messages.ends_with(message)), "{case}");
    }
}

fn pool_tree() -> Tree {
    let mut t = fixture();
    t.props.insert(card::QEMU_OWNER.into(), vec![]);
    t.props.insert(card::OWNER_SCENARIO.into(), b"good\0".to_vec());
    t
}

fn pool() -> bool {
    mode().starts_with("board-pool")
}

pub(super) fn delayed_setup() {
    step(|r| r.now += 2_000_000_000);
}

pub(super) fn cancelled() -> bool {
    mode() == "board-pool-late" && monotonic_ns() >= 30_001_000_000
}

// The supervisor makes no progress while the worker runs. An unrelated
// exit gives it one trip round the drain loop before the slot is lost.
pub(super) fn wait_pool(flags: i32, word: &mut i32) -> i64 {
    let round = event(|l| {
        assert_eq!(l.closed, [4]);
        l.reaps += 1;
        l.reaps
    });
    let round = if mode() == "board-pool-restart" {
        assert!(round < 24, "no restart");
        if round == 1 {
            assert!(card_writer_live());
            step(|r| r.reaped.push(KEY));
            return i64::from(KEY);
        }
        if !event(|l| l.key_restarted) {
            assert!(card_writer_live());
            assert_ne!(flags & libthyla_rs::T_WAIT_WNOHANG, 0);
            return 0;
        }
        if step(|r| r.reaped.contains(&SERVER)) {
            assert!(!card_writer_live());
            return -1;
        }
        2
    } else { round };
    if round == 1 {
        assert_eq!(flags, libthyla_rs::T_WAIT_PACKED);
        assert!(card_writer_live());
        if mode() == "board-pool-untracked" { return -1; }
        return 81;
    }
    if round > 2 {
        assert!(!card_writer_live());
        let owner_first = mode() == "board-pool-hup-owner";
        if round == 3 && owner_first {
            // The owner was reaped first. Draining the server must not
            // report the same watch failure a second time.
            step(|r| r.reaped.push(SERVER));
            *word = 73 << 8;
            return i64::from(SERVER);
        }
        assert!(round <= 4 + usize::from(owner_first));
        return -1;
    }
    assert!(card_writer_live());
    let pid = match mode() {
        "board-pool-lost-draining" => return -1,
        "board-pool-owner" => OWNER,
        "board-pool-server" | "board-pool-report-lost" | "board-pool-join" => SERVER,
        _ => {
            libthyla_rs::service_worker::run(false);
            assert!(!card_writer_live());
            step(|r| r.withdrawn = Some(r.now));
            // The worker has already observed the fault. The supervisor
            // may learn of the owner or lose the wait before seeing cardfs.
            match mode() {
                "board-pool-hup-owner" => {
                    *word = 1 << 8;
                    OWNER
                }
                "board-pool-hup-wait-lost" => return -1,
                _ => {
                    *word = 73 << 8;
                    SERVER
                }
            }
        }
    };
    step(|r| r.reaped.push(pid));
    i64::from(pid)
}

fn run_pool(case: &'static str) -> Run {
    let tree = pool_tree();
    event(|l| *l = Log { tree, mode: case, ..Log::default() });
    step(|r| *r = Run {
        now: 1_000_000, split: 10, line_split: 3, ..Run::default()
    });
    assert_eq!(owner_pool::rs_main(), 1);
    assert!(!card_writer_live(), "{case}");
    let r = step(std::mem::take);
    event(|l| {
        assert_eq!(l.line, if r.published { &b"STAYING\n"[..] } else { &[] }, "{case}");
        if case != "board-pool-none" {
            assert_eq!(l.closed, [4, 3], "{case}: {}", l.messages);
        }
    });
    r
}

#[test]
fn pool_is_an_explicit_example() {
    let t = pool_tree();
    assert!(board::owner_pool(&t).is_ok());
    assert!(board::owner_rehearsal(&t).is_err());
    assert!(board::comparison(&t).is_err());
    assert!(card::plan(&t, Some(100_000_000)).is_err());
    assert!(card::plan(&t, None).is_err());
    for name in [BOOT, MARK, card::QEMU_OWNER, card::OWNER_SCENARIO] {
        let mut bad = t.clone();
        bad.props.remove(name);
        assert!(board::owner_pool(&bad).is_err(), "{name}");
        bad.props.insert(name.into(), vec![0]);
        assert!(board::owner_pool(&bad).is_err(), "{name}");
    }
    for name in [card::QEMU_READ, card::WARDEN_DIES] {
        let mut bad = t.clone();
        bad.props.insert(name.into(), vec![]);
        assert!(board::owner_pool(&bad).is_err(), "{name}");
    }
    let mut long = [1; 65];
    long[64] = 0;
    for value in [&b"good"[..], b"good\0bad\0", &long] {
        let mut bad = t.clone();
        bad.props.insert(card::OWNER_SCENARIO.into(), value.to_vec());
        assert!(board::owner_pool(&bad).is_err());
    }
    assert!(run_pool("board-pool-none").launches.is_empty());
}

#[test]
fn pool_refuses_a_read_record() {
    let r = run_pool("board-pool-legacy");
    assert_eq!(r.launches, [KEY, OWNER]);
    assert_eq!(r.stops, [OWNER, KEY]);
    assert!(r.eof && r.writer_closed && !r.published);
}

#[test]
fn pool_startup_unwinds_in_reverse() {
    for (case, stopped) in [
        ("board-pool-lost-owner", [SERVER, KEY]),
        ("board-pool-lost-server", [OWNER, KEY]),
        ("board-pool-lost-key", [SERVER, OWNER]),
    ] {
        let r = run_pool(case);
        assert_eq!(r.launches, [KEY, OWNER, SERVER]);
        assert!(!r.published && r.requests == 0, "{case}");
        assert_eq!(r.stops, stopped, "{case}");
    }
    let r = run_pool("board-pool-record");
    assert_eq!(r.launches, [KEY, OWNER]);
    assert_eq!(r.stops, [OWNER, KEY]);
    assert!(!r.published);
    for case in ["board-pool-probe", "board-pool-before", "board-pool-worker",
                 "board-pool-check", "board-pool-expired", "board-pool-publish", "board-pool-close"] {
        let r = run_pool(case);
        assert_eq!(r.launches, [KEY, OWNER, SERVER], "{case}");
        assert_eq!(r.stops, [SERVER, OWNER, KEY], "{case}");
        assert_eq!(r.reaped, r.stops, "{case}");
        assert_eq!(r.published, case == "board-pool-close", "{case}");
        assert_eq!(r.requests, usize::from(case != "board-pool-probe"), "{case}");
    }
}

#[test]
fn pool_reaps_before_diagnosis_without_stale_signals() {
    for case in ["board-pool-server", "board-pool-owner", "board-pool-untracked",
                 "board-pool-lost-draining", "board-pool-report-lost"] {
        let r = run_pool(case);
        assert!(r.closed && r.published);
        assert_eq!(r.requests, 1);
        assert_eq!(r.stops, if case == "board-pool-server" { &[OWNER][..] } else { &[] });
    }
}

#[test]
fn pool_fails_closed_during_a_blocked_wait() {
    for (case, ms, requests) in [
        ("board-pool-stuck", 10_000, 2),
        ("board-pool-partial", 10_000, 2),
        ("board-pool-deadline", 10_000, 2),
        ("board-pool-wrong", 2_000, 2),
        ("board-pool-race", 2_000, 2),
        ("board-pool-surplus", 2_000, 2),
        ("board-pool-hup", 0, 1),
        ("board-pool-idle", 400, 1),
        ("board-pool-frozen", 0, 1),
    ] {
        let r = run_pool(case);
        assert!(r.closed && r.published);
        assert_eq!(r.requests, requests, "{case}");
        // The server can end immediately, even when the owner takes
        // time to print its explanation or never answers at all.
        assert_eq!(r.withdrawn, Some((ms + 1) * 1_000_000), "{case}");
        match case {
            "board-pool-idle" => {
                assert!(r.stops.is_empty());
                assert_eq!(r.reaped, [SERVER, OWNER]);
                assert_eq!(r.now, 601_000_000);
            }
            "board-pool-frozen" => assert_eq!(r.stop_times, [(OWNER, 1_000_000)]),
            _ => assert_eq!(r.stop_times, [(OWNER, (ms + 1001) * 1_000_000)], "{case}"),
        }
    }
}

#[test]
fn pool_renews_through_thirty_seconds_of_silence_on_console() {
    let r = run_pool("board-pool-late");
    assert!(r.closed && r.published);
    assert_eq!(r.withdrawn, Some(30_001_000_000));
    assert!(!event(|l| l.messages.contains("slot watch ended")));
    assert_eq!(r.questions, [0, 2000, 6500, 11000, 15500, 20000, 24500, 29000]
        .map(|ms| ((ms + 1) * 1_000_000, false)));
}

#[test]
fn pool_start_refusal_can_report_after_rollback() {
    for case in ["board-pool-refused", "board-pool-report"] {
        let r = run_pool(case);
        assert!(!r.published && r.requests == 0);
        assert_eq!(r.now, 201_000_000);
        if case == "board-pool-refused" {
            assert_eq!(r.launches, [KEY, OWNER]);
            assert_eq!(r.reaped, [OWNER, KEY]);
            assert_eq!(r.stops, [KEY]);
        } else {
            assert_eq!(r.launches, [KEY, OWNER, SERVER]);
            assert_eq!(r.reaped, [SERVER, OWNER, KEY]);
            assert_eq!(r.stop_times, [(SERVER, 1_000_000), (KEY, 201_000_000)]);
        }
    }
    // Still holding stdout at rejection grants no reporting grace.
    let open = run_pool("board-pool-before");
    assert_eq!(open.now, 1_000_000);
    let hung = run_pool("board-pool-probe");
    assert_eq!(hung.stop_times, [(SERVER, 1_000_000), (OWNER, 1_001_000_000), (KEY, 1_001_000_000)]);
}

#[test]
fn pool_describes_loss_only_after_join() {
    for (case, reason) in [
        ("board-pool-stuck", "board deadline expired"),
        ("board-pool-wrong", "wrong board line"),
        ("board-pool-idle", "owner closed stdout"),
        ("board-pool-race", "owner closed stdout"),
        ("board-pool-frozen", "owner watch clock stalled"),
    ] {
        run_pool(case);
        let fate = if case == "board-pool-idle" { "exited" } else { "stop requested" };
        let report = format!("warden: slot watch ended (owner pid={OWNER} {fate}): {reason}");
        event(|l| {
            assert!(l.joined && !l.in_worker);
            assert_eq!(l.messages.matches("slot watch ended").count(), 1);
            let (before, _) = l.messages.split_once("warden: lost cardfs pid=92 code=Some(73)").unwrap();
            assert!(before.contains(&report), "{case}: {}", l.messages);
        });
    }
}

#[test]
fn pool_reports_owner_fate_after_worker_fault() {
    // All three runs see the same EOF before the wait returns. A failed
    // wait cannot justify claiming a reap, even after a known server exit.
    for (case, fate, next) in [
        ("board-pool-hup-owner", "reaped", "warden: child pid=91 exited"),
        ("board-pool-hup-wait-lost", "untracked", "warden: cannot track cardfs pid=92"),
        ("board-pool-hup-report-lost", "untracked", "warden: lost cardfs pid=92"),
    ] {
        let r = run_pool(case);
        assert!(r.closed && r.published && r.stops.is_empty(), "{case}");
        assert_eq!(r.withdrawn, Some(1_000_000), "{case}");
        if case == "board-pool-hup-owner" {
            assert_eq!(r.reaped, [OWNER, SERVER]);
        }
        let report = format!("warden: slot watch ended (owner pid={OWNER} {fate}): owner closed stdout");
        event(|l| {
            assert!(l.joined && !l.in_worker);
            assert_eq!(l.messages.matches("slot watch ended").count(), 1, "{case}");
            let (before, _) = l.messages.split_once(next).expect("missing wait diagnostic");
            assert!(before.contains(&report), "{case}: {}", l.messages);
        });
    }
}

#[test]
fn pool_join_failure_exits_without_console() {
    for case in ["board-pool-join", "board-pool-join-start", "board-pool-join-new"] {
        let exit = std::panic::catch_unwind(|| run_pool(case))
            .err()
            .expect("survived a failed join");
        assert_eq!(exit.downcast_ref::<(&str, i64)>(), Some(&("join", 1)));
        assert!(!card_writer_live());
        event(|l| {
            assert!(!l.joined);
            assert!(!l.messages.contains("slot watch ended"));
            assert!(!l.messages.contains("writable owner startup failed"));
        });
    }
}

#[test]
fn pool_checks_adjacent_counter_samples() {
    let bad = run_pool("board-pool-back-fresh");
    assert!(!bad.published && bad.requests == 1);
    assert!(event(|l| l.messages.contains("stale owner at handoff")));
    for (case, tick, why) in [
        ("board-pool-back-idle", 101_000_000, "owner watch clock reversed"),
        ("board-pool-back-question", 2_001_000_000, "owner challenge clock reversed"),
    ] {
        let r = run_pool(case);
        assert!(r.published && r.closed);
        assert_eq!(r.requests, 1);
        assert_eq!(r.withdrawn, Some(tick));
        assert!(event(|l| l.messages.contains(why)));
    }
}

#[test]
fn pool_survives_another_resident_restarting() {
    let r = run_pool("board-pool-restart");
    assert!(r.published && r.closed && event(|l| l.key_restarted));
    assert_eq!(r.launches, [KEY, OWNER, SERVER, 93]);
    assert_eq!(r.reaped, [KEY, SERVER, OWNER]);
    assert_eq!(r.requests, 2);
    assert_eq!(r.withdrawn, Some(10_001_000_000));
}

// PID 1's stdin writer stays open through the grant. By default the
// request lands halfway through the second after 30 seconds of service.
fn writing() -> bool {
    mode().starts_with("board-write")
}

fn writable() -> bool {
    writing() || pool()
}

pub(super) fn input_event() -> i16 {
    use libthyla_rs::{T_POLLHUP, T_POLLIN};
    assert!(writing());
    step(|r| {
        if r.closed {
            assert!(r.granted.is_some());
            return match mode() {
                "board-write-extra" => T_POLLIN | T_POLLHUP,
                "board-write-open" => 0,
                _ => T_POLLHUP,
            };
        }
        if r.requested.is_some() {
            return match mode() {
                "board-write-end" => T_POLLHUP,
                "board-write-twice" => T_POLLIN,
                "board-write-buffered" => T_POLLIN | T_POLLHUP,
                _ => 0,
            };
        }
        if !r.published {
            return if mode() == "board-write-start" { T_POLLIN } else { 0 };
        }
        assert_eq!(event(|l| l.closed.clone()), [4]);
        match mode() {
            // End the boundary controls at publication. The usual request
            // at +30.5 s cannot be represented this close to u64::MAX.
            "board-write-eof" | "board-write-dwell-last" | "board-write-dwell-overflow" => T_POLLHUP,
            "board-write-early" if r.now >= 29_901_000_000 => T_POLLIN,
            _ if r.now >= r.published_at + 30_500_000_000 => T_POLLIN,
            _ => 0,
        }
    })
}

pub(super) fn read_request(data: &mut [u8]) -> i64 {
    assert_eq!(input_event(), libthyla_rs::T_POLLIN);
    step(|r| {
        assert!(r.requested.replace(r.now).is_none());
        data[0] = if mode() == "board-write-wrong" { b'!' } else { b'?' };
        if mode() == "board-write-double" {
            data[1] = b'?';
            2
        } else {
            1
        }
    })
}

pub(super) fn write_report(data: &[u8]) -> Result<(), ()> {
    assert!(card_writer_live() && event(|l| l.panic_quiet));
    match data {
        b"STAYING\n" => {
            assert!(event(|l| l.closed.is_empty()));
            if mode() == "board-write-publish" { return Err(()); }
            publish()
        }
        b"WRITE\n" => step(|r| {
            assert!(r.published && !r.closed && r.reaped.is_empty());
            assert!(r.pipes[&6].is_empty());
            assert!(r.questions.last().unwrap().0 >= r.requested.unwrap());
            assert_eq!(event(|l| l.closed.clone()), [4]);
            if mode() == "board-write-deny" { return Err(()); }
            assert!(r.granted.replace(r.now).is_none());
            Ok(())
        }),
        _ => panic!("unexpected write report {data:?}"),
    }
}

fn write_case(case: &'static str) -> (i64, Run) {
    let (rc, run) = start(&ram(), case, 7, 3, true);
    assert!(run.closed, "{case}");
    if !run.launches.is_empty() {
        assert_eq!(event(|l| l.closed.clone()), [4, 3], "{case}");
    }
    (rc, run)
}

#[test]
fn write_entry_requires_private_ram_and_pipes() {
    for case in ["board-write-none", "board-write-fixtures", "board-write-alias", "board-write-sim"] {
        let (rc, r) = write_case(case);
        assert!(rc == 1 && r.launches.is_empty(), "{case}");
    }
    let mut t = ram();
    t.props.insert(card::QEMU_OWNER.into(), vec![]);
    let fails = |t: &Tree, case| {
        let (rc, r) = start(t, case, 5, 3, false);
        assert!(rc == 1 && r.launches.is_empty(), "{case}");
    };
    fails(&t, "board-write-sim");
    t.props.insert(card::OWNER_SCENARIO.into(), b"good\0".to_vec());
    fails(&t, "board-write");
    fails(&pool_tree(), "board-write-sim");
    fails(&fixture(), "board-write");
    let (rc, run) = start(&t, "board-write-sim", 7, 3, false);
    assert!(rc == 0 && run.granted.is_some());
    t.props.insert(card::WARDEN_DIES.into(), vec![]);
    fails(&t, "board-write-sim");
    let (rc, run) = write_case("board-write-legacy");
    assert!(rc == 1 && run.launches == [KEY, OWNER]);
}

#[test]
fn write_grant_needs_a_new_answer() {
    for case in ["board-write", "board-write-open", "board-write-overlap"] {
        let (rc, r) = write_case(case);
        assert_eq!(rc, 0, "{case}");
        assert_eq!(r.launches, [KEY, OWNER, SERVER]);
        assert_eq!(r.stops, [OWNER, KEY]);
        assert_eq!(r.requested, Some(30_501_000_000));
        assert_eq!(r.questions.len(), 19);
        assert_eq!(r.questions[15], (30_001_000_000, false));
        let at = if case == "board-write-overlap" { 36_001_000_000 } else { 30_501_000_000 };
        assert_eq!(r.questions[16..], [(at, false), (at + 2_000_000_000, false), (at + 2_500_000_000, true)]);
        assert_eq!(r.granted, Some(at));
        assert!(event(|l| l.messages.contains("warden: cardfs ready after 0 ms")));
    }
}

#[test]
fn write_probe_cannot_predate_owner() {
    let (rc, r) = write_case("board-write-probe-back");
    assert_eq!(rc, 1);
    assert!(r.eof && r.writer_closed);
    assert_eq!(r.launches, [KEY, OWNER]);
    assert_eq!(r.stops, [OWNER, KEY]);
    assert!(r.questions.is_empty() && !r.published && r.granted.is_none());
    assert!(event(|l| l.messages.contains("write probe clock reversed")));
}

#[test]
fn write_dwell_deadline_must_fit() {
    for (case, at, published, why) in [
        ("board-write-dwell-last", LAST_DWELL_START, true, "write request pipe lost"),
        ("board-write-dwell-overflow", LAST_DWELL_START + 1, false, "write clock overflow"),
    ] {
        let (rc, r) = write_case(case);
        assert_eq!(rc, 1, "{case}");
        assert_eq!(r.questions, [(at, false)], "{case}");
        assert_eq!(r.published, published, "{case}");
        assert!(r.requested.is_none() && r.granted.is_none(), "{case}");
        assert_eq!(r.stops, [SERVER, OWNER, KEY], "{case}");
        assert_eq!(r.stop_times[0], (SERVER, at), "{case}");
        assert!(event(|l| l.messages.contains(why)), "{case}");
    }
}

#[test]
fn write_publication_checks_answer_age() {
    for (case, stopped) in [
        ("board-write-publish-back", 999_999),
        ("board-write-publish-expired", 2_001_000_000),
    ] {
        let (rc, r) = write_case(case);
        assert_eq!(rc, 1, "{case}");
        assert!(!r.published && r.requested.is_none() && r.granted.is_none(), "{case}");
        assert_eq!(r.questions, [(1_000_000, false)], "{case}");
        assert_eq!(r.stop_times[0], (SERVER, stopped), "{case}");
        assert!(event(|l| l.messages.contains("stale comparison at publication")), "{case}");
    }
    let (rc, r) = write_case("board-write-publish-fresh");
    assert_eq!(rc, 0);
    assert_eq!(r.published_at, 2_000_999_999);
    assert!(r.granted.is_some());
}

#[test]
fn write_leave_checks_answer_age() {
    for (case, stopped) in [
        ("board-write-leave-back", 30_500_999_999),
        ("board-write-leave-expired", 32_501_000_000),
    ] {
        let (rc, r) = write_case(case);
        assert_eq!(rc, 1, "{case}");
        assert!(r.published && r.granted.is_none(), "{case}");
        assert_eq!(r.requested, Some(30_501_000_000), "{case}");
        assert_eq!(r.questions.last(), Some(&(30_501_000_000, false)), "{case}");
        assert_eq!(r.stop_times[0], (SERVER, stopped), "{case}");
        assert!(event(|l| l.messages.contains("stale leave to write")), "{case}");
    }
    let (rc, r) = write_case("board-write-leave-fresh");
    assert_eq!(rc, 0);
    assert_eq!(r.granted, Some(32_500_999_999));
}

#[test]
fn write_watch_checks_idle_clock() {
    for (case, stopped, why) in [
        ("board-write-back-idle", 101_000_000, "write watch clock reversed"),
        ("board-write-stalled", 1_000_000, "write watch clock stalled"),
        ("board-write-back-poll", 100_999_999, "write watch clock stalled"),
    ] {
        let (rc, r) = write_case(case);
        assert_eq!(rc, 1, "{case}");
        assert!(r.published && r.requested.is_none() && r.granted.is_none(), "{case}");
        assert_eq!(r.questions, [(1_000_000, false)], "{case}");
        assert_eq!(r.stop_times[0], (SERVER, stopped), "{case}");
        assert!(event(|l| l.messages.contains(why)), "{case}");
    }
}

#[test]
fn write_refusal_stops_before_grant() {
    for case in [
        "board-write-start", "board-write-publish", "board-write-early", "board-write-wrong",
        "board-write-double", "board-write-twice", "board-write-buffered", "board-write-eof",
        "board-write-end", "board-write-before", "board-write-mid", "board-write-owner",
        "board-write-key", "board-write-silent", "board-write-stale", "board-write-late",
        "board-write-surplus", "board-write-changed", "board-write-deny",
    ] {
        let (rc, r) = write_case(case);
        assert!(rc == 1 && r.granted.is_none(), "{case}");
        assert_eq!(r.reaped[0], match case {
            "board-write-owner" => OWNER,
            "board-write-key" => KEY,
            _ => SERVER,
        }, "{case}");
        let at = match case {
            "board-write-silent" => 38_001_000_000,
            "board-write-stale" => 44_001_000_000,
            "board-write-late" => 38_501_000_000,
            _ => continue,
        };
        assert_eq!(r.stop_times[0], (SERVER, at), "{case}");
    }
}

#[test]
fn write_watch_continues_through_final_answer() {
    for case in ["board-write-extra", "board-write-after", "board-write-final"] {
        let (rc, r) = write_case(case);
        assert!(rc == 1 && r.granted.is_some(), "{case}");
        if case == "board-write-final" {
            assert!(r.questions.last().unwrap().1);
        } else {
            assert_eq!(r.stop_times[0], (SERVER, r.granted.unwrap()));
        }
    }
}
