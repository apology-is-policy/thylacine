// Host doubles for tools/test-warden-card.py. Each test has its own transcript.
extern crate alloc;
mod card;

use libdriver::{
    BoundResources, Due, KeeperStep, KeptExit, Lifecycle, Manifest, Restart, RunOutcome, Watch,
    RESTART_LIMIT,
};
use std::cell::RefCell;
use std::collections::BTreeMap;
use std::path::Path;

const BUS: &str = "/emmc2-bus@fe000000";
const NODE: &str = "/emmc2-bus@fe000000/mmc@7e340000";
const BOOT: &str = "/chosen/bootargs";
const MARK: &str = "/chosen/thylacine,qemu-card";
const WORDS: &[u8] = b"thylacine.system-disk=card/2 thylacine.pool-disk=card/3\0";
const QEMU: Option<u32> = Some(100_000_000);

#[derive(Clone, Default)]
struct Tree {
    props: BTreeMap<String, Vec<u8>>,
    dirs: BTreeMap<String, Vec<String>>,
}

impl card::Tree for Tree {
    fn prop(&self, path: &str) -> card::Result<Option<Vec<u8>>> {
        let data = self.props.get(path);
        if data.is_some_and(|bytes| bytes.len() > card::property_limit(path)) {
            return Err("unreadable or oversized device tree property");
        }
        Ok(data.cloned())
    }
    fn dirs(&self, path: &str) -> card::Result<Vec<String>> {
        self.dirs.get(path).cloned().ok_or("no directory")
    }
}

fn fixture() -> Tree {
    fn walk(t: &mut Tree, dir: &str) {
        let path = Path::new("hw").join(dir.trim_start_matches('/'));
        let mut children = vec![];
        for item in std::fs::read_dir(path).unwrap() {
            let item = item.unwrap();
            let name = item.file_name().into_string().unwrap();
            let full = format!("{dir}/{name}");
            if item.file_type().unwrap().is_dir() {
                children.push(name);
                walk(t, &full);
            } else {
                t.props.insert(full, std::fs::read(item.path()).unwrap());
            }
        }
        t.dirs.insert(dir.into(), children);
    }
    let mut t = Tree::default();
    walk(&mut t, "");
    t.props.insert(BOOT.into(), WORDS.into());
    t.props.insert(MARK.into(), vec![]);
    t
}

#[test]
fn normal_and_fixture_are_disjoint() {
    let mut t = fixture();
    assert!(card::plan(&t, None).is_err());
    for line in [
        &b""[..],
        b"thylacine.system-disk=1 thylacine.pool-disk=2\0",
        b"console=ttyS0,115200\0",
    ] {
        t.props.insert(BOOT.into(), line.into());
        assert!(card::plan(&t, None).unwrap().is_none());
        assert!(card::plan(&t, QEMU).is_err());
    }
    t.props.remove(BOOT);
    assert!(card::plan(&t, None).unwrap().is_none());
    assert!(card::plan(&t, QEMU).is_err());
    t.props.insert(BOOT.into(), WORDS.into());
    t.props.remove(MARK);
    assert!(card::plan(&t, QEMU).is_err());
    t.props.insert(MARK.into(), vec![0]);
    assert!(card::plan(&t, QEMU).is_err());
}

#[test]
fn command_line_bounds_and_whole_words() {
    let mut t = fixture();
    for size in [4097, 65536] {
        let mut line = vec![b'x'; size];
        line[size - 1] = 0;
        t.props.insert(BOOT.into(), line);
        assert!(card::plan(&t, None).unwrap().is_none());
    }
    t.props.insert(BOOT.into(), vec![b'x'; 65537]);
    assert_eq!(
        card::plan(&t, None).err(),
        Some("unreadable or oversized device tree property")
    );
    assert_eq!(card::property_limit("/compatible"), 4096);

    for separator in [b'\t', b'\n', b'\r', 12] {
        let mut args = b"xthylacine.system-disk=card/9 thylacine.system-disk=card/2".to_vec();
        args.push(separator);
        args.extend_from_slice(b"thylacine.pool-disk=card/3\0");
        t.props.insert(BOOT.into(), args);
        assert!(card::plan(&t, QEMU).unwrap().is_some());
    }
}

#[test]
fn no_ambiguous_pairs() {
    let mut t = fixture();
    for line in [
        "thylacine.system-disk=card/02 thylacine.pool-disk=card/3",
        "thylacine.system-disk=card/2\x0bthylacine.pool-disk=card/3",
        "thylacine.system-disk=card/2",
        "thylacine.pool-disk=card/3",
        "thylacine.system-disk=card/2 thylacine.pool-disk=1",
        "thylacine.system-disk=card/3 thylacine.pool-disk=card/2",
        "thylacine.system-disk=card/2 thylacine.pool-disk=card/2",
        "thylacine.system-disk=card/2 thylacine.pool-disk=card/30",
        "thylacine.system-disk=card/2 thylacine.pool-disk=card/3 thylacine.pool-disk=card/3",
        "thylacine.system-disk=1 thylacine.system-disk=card/2 thylacine.pool-disk=card/3",
        "thylacine.system-disk=card/2\0thylacine.pool-disk=card/3",
    ] {
        t.props.insert(BOOT.into(), line.as_bytes().into());
        for provider in [None, QEMU] {
            assert!(card::plan(&t, provider).is_err(), "{line}");
        }
    }
}

fn cells(v: &[u32]) -> Vec<u8> {
    v.iter().flat_map(|x| x.to_be_bytes()).collect()
}

#[test]
fn grant_is_the_translated_register_only() {
    let mut t = fixture();
    for pa in [0xfe00_0000, 0x8100_0000] {
        t.props.insert(
            format!("{BUS}/ranges"),
            cells(&[0, 0x7e000000, 0, pa, 0x1800000]),
        );
        let p = card::plan(&t, QEMU).unwrap().unwrap();
        assert_eq!(p.driver.name, "cardfs");
        assert_eq!(p.driver.lifecycle, Lifecycle::Persistent);
        assert_eq!(p.driver.restart, Restart::Never);
        assert!(
            !p.driver.is_kept() && !p.driver.reopen && !p.driver.gather && p.driver.caps.is_empty()
        );
        assert_eq!(
            p.grant,
            BoundResources {
                mmio: vec![(pa as u64 + 0x340000, 0x100)],
                serves: "/srv/card".into(),
                compatible: card::COMPAT.into(),
                ..Default::default()
            }
        );
    }
}

#[test]
fn reject_bad_topology_or_status() {
    let t = fixture();
    for key in ["#address-cells", "#size-cells", "compatible"] {
        for parent in ["", BUS] {
            let mut bad = t.clone();
            bad.props.remove(&format!("{parent}/{key}"));
            assert!(card::plan(&bad, QEMU).is_err());
        }
    }
    for parent in ["", BUS, NODE] {
        for status in [&b"disabled\0"[..], b"okay", b"", b"ok\0bad\0"] {
            let mut bad = t.clone();
            bad.props.insert(format!("{parent}/status"), status.into());
            assert!(card::plan(&bad, QEMU).is_err());
        }
    }
    let mut bad = t.clone();
    bad.props
        .insert("/aliases/mmc0".into(), b"/../soc/mmcnr@7e300000\0".into());
    assert_eq!(
        card::plan(&bad, QEMU).err(),
        Some("mmc0 does not identify this controller")
    );
}

#[test]
fn require_both_board_and_chip() {
    let mut t = fixture();
    for other in [
        &b"raspberrypi,4-model-b\0brcm,bcm2711\0"[..],
        b"raspberrypi,4-compute-module\0brcm,bcm2837\0",
    ] {
        t.props.insert("/compatible".into(), other.into());
        assert_eq!(
            card::plan(&t, QEMU).err(),
            Some("expected an enabled BCM2711 CM4")
        );
    }
}

#[test]
fn reject_wrong_cell_counts() {
    for parent in ["", BUS] {
        for (key, wrong) in [("#address-cells", 1), ("#size-cells", 2)] {
            let mut t = fixture();
            t.props.insert(format!("{parent}/{key}"), cells(&[wrong]));
            assert_eq!(
                card::plan(&t, QEMU).err(),
                Some("unsupported address or size cells")
            );
        }
    }
}

#[test]
fn reject_duplicate_hosts_before_alias_check() {
    let mut bad = fixture();
    bad.dirs.get_mut(BUS).unwrap().push("another".into());
    bad.props.insert(
        format!("{BUS}/another/compatible"),
        b"brcm,bcm2711-emmc2\0".into(),
    );
    bad.props
        .insert(format!("{BUS}/another/reg"), cells(&[0, 0x7e342000, 0x100]));
    // Make the last host individually admissible. A last-wins bug must
    // not be hidden by a stale alias pointing back at the first one.
    bad.props.insert(
        "/aliases/mmc0".into(),
        format!("{BUS}/another\0").into_bytes(),
    );
    assert_eq!(
        card::plan(&bad, QEMU).err(),
        Some("multiple enabled EMMC2 hosts")
    );
    bad.props
        .insert(format!("{NODE}/status"), b"disabled\0".into());
    assert_eq!(
        card::plan(&bad, QEMU).unwrap().unwrap().grant.mmio,
        [(0xfe342000, 0x100)]
    );
}

#[test]
fn no_partial_extra_wrapping_or_out_of_range_window() {
    let t = fixture();
    for key in [format!("{NODE}/reg"), format!("{BUS}/ranges")] {
        let original = &t.props[&key];
        for len in 0..=2 * original.len() {
            if len == original.len() {
                continue;
            }
            let mut bad = t.clone();
            bad.props
                .insert(key.clone(), original.repeat(2)[..len].into());
            assert!(card::plan(&bad, QEMU).is_err(), "{key} {len}");
        }
    }
    for (field, values) in [
        // The register fits, but not the page I-34 would allow.
        (
            format!("{BUS}/ranges"),
            vec![0, 0x7e000000, 0, 0xfe000000, 0x340100],
        ),
        (
            format!("{BUS}/ranges"),
            vec![0, 0x7e000000, 0, 0xfe000000, 0x3400ff],
        ),
        (
            format!("{BUS}/ranges"),
            vec![0, 0x7e000000, 0xffff_ffff, 0xffff_f000, 0x1800000],
        ),
        (
            format!("{BUS}/ranges"),
            vec![0, 0x7e341000, 0, 0xfe000000, 0x1800000],
        ),
        (format!("{NODE}/reg"), vec![0, 0x7e340001, 0x100]),
        (format!("{NODE}/reg"), vec![0, 0x7e340000, 0x101]),
        (format!("{NODE}/reg"), vec![0xffff_ffff, 0xffff_ffff, 0x100]),
    ] {
        let mut bad = t.clone();
        bad.props.insert(field, cells(&values));
        assert!(card::plan(&bad, QEMU).is_err());
    }
}

// Run the actual spawn, publication and reap functions against a deterministic
// child. Observe what the system calls would receive, including argv order.
#[derive(Default)]
struct Log {
    mode: &'static str,
    starts: usize,
    kills: usize,
    waits: usize,
    reaps: usize,
    now_ms: u64,
    compositor_starts: usize,
    line: Vec<u8>,
    messages: String,
}
thread_local! { static STATE:RefCell<Log> = RefCell::new(Log::default()); }
fn event<R>(f: impl FnOnce(&mut Log) -> R) -> R {
    STATE.with(|log| f(&mut log.borrow_mut()))
}
fn mode() -> &'static str {
    event(|l| l.mode)
}
macro_rules! say {
    ($($a:tt)*) => {{ let s = format!($($a)*); event(|l| l.messages.push_str(&s)); }}
}
const T_CAP_HW_CREATE: u64 = 1;
const T_CAP_CSPRNG_READ: u64 = 2;
const T_CAP_POWER: u64 = 4;
const T_CAP_TCB_DIAL: u64 = 8;
const T_SPAWN_PERM_MAY_POST_SERVICE: u64 = 1;
const READY_POLL_MS: u32 = 100;

struct OpenOptions;
impl OpenOptions {
    fn new() -> Self {
        Self
    }
    fn read(self, _: bool) -> Self {
        self
    }
    fn write(self, _: bool) -> Self {
        self
    }
    fn open(self, path: &str) -> Result<(), ()> {
        assert_eq!(path, "/dev/null");
        if mode() == "null" {
            Err(())
        } else {
            Ok(())
        }
    }
}
enum Stdio {
    File(()),
    Piped,
}
fn to_allowance(g: &BoundResources) -> BoundResources {
    g.clone()
}
#[derive(Default)]
struct Command {
    args: Vec<String>,
    grant: BoundResources,
    stdio: u8,
    caps: u64,
    perm: u64,
}
impl Command {
    fn new(name: &str) -> Self {
        assert_eq!(name, "/bin/cardfs");
        Self::default()
    }
    fn arg(&mut self, word: impl Into<String>) -> &mut Self {
        self.args.push(word.into());
        self
    }
    fn allowance(&mut self, g: BoundResources) -> &mut Self {
        self.grant = g;
        self
    }
    fn caps(&mut self, v: u64) -> &mut Self {
        self.caps = v;
        self
    }
    fn perm(&mut self, v: u64) -> &mut Self {
        self.perm = v;
        self
    }
    fn stdin(&mut self, s: Stdio) -> &mut Self {
        assert!(matches!(s, Stdio::File(())));
        self.stdio |= 1;
        self
    }
    fn stdout(&mut self, s: Stdio) -> &mut Self {
        assert!(matches!(s, Stdio::Piped));
        self.stdio |= 2;
        self
    }
    fn stderr(&mut self, s: Stdio) -> &mut Self {
        assert!(matches!(s, Stdio::File(())));
        self.stdio |= 4;
        self
    }
    fn spawn(&mut self) -> Result<Child, ()> {
        assert_eq!(self.stdio, 7);
        assert_eq!(self.caps, T_CAP_HW_CREATE);
        assert_eq!(self.perm, T_SPAWN_PERM_MAY_POST_SERVICE);
        assert_eq!(self.args.len(), 3);
        assert_eq!(
            BoundResources::parse_descriptor(&self.args[0]).unwrap(),
            self.grant
        );
        assert_eq!(self.grant.mmio, [(0xfe340000, 0x100)]);
        assert_eq!(
            libdriver::resource::page_round(self.grant.mmio[0].0, self.grant.mmio[0].1),
            (0xfe340000, 4096)
        );
        assert_eq!(
            cardfs::boot::input_hz(&[Some(&self.args[1]), Some(&self.args[2])]),
            Ok(100_000_000)
        );
        event(|l| {
            l.starts += 1;
            assert_eq!(l.starts, 1);
        });
        if mode() == "spawn" {
            Err(())
        } else {
            Ok(Child)
        }
    }
}
struct ExitStatus(i32);
impl ExitStatus {
    fn raw(&self) -> i32 {
        self.0
    }
}
struct Child;
impl Child {
    fn pid(&self) -> i32 {
        42
    }
    fn try_wait(&mut self) -> Result<Option<ExitStatus>, ()> {
        match mode() {
            "race" => Ok(Some(ExitStatus(7))),
            "untracked" => Err(()),
            _ => Ok(None),
        }
    }
    fn kill(&mut self) -> Result<(), ()> {
        event(|l| l.kills += 1);
        if mode() == "kill" {
            Err(())
        } else {
            Ok(())
        }
    }
    fn wait(&mut self) -> Result<(), ()> {
        event(|l| l.waits += 1);
        Ok(())
    }
}
enum Readiness {
    Exited(ExitStatus),
    Signalled(String),
    Timeout,
    Untracked,
}
fn await_readiness(_: &mut Child) -> Readiness {
    assert!(event(|l| l.line.is_empty()));
    match mode() {
        "early" => Readiness::Exited(ExitStatus(0)),
        "probe" => Readiness::Exited(ExitStatus(19)),
        "bad" => Readiness::Signalled("READY extra".into()),
        "timeout" | "kill" => Readiness::Timeout,
        "gone" => Readiness::Untracked,
        _ => Readiness::Signalled("READY".into()),
    }
}
mod libthyla_rs {
    pub const T_SPAWN_PERM_SEAT_SERVICE: u64 = 2;
    pub const T_WAIT_PACKED: u32 = 1;
    pub const T_WAIT_WNOHANG: u32 = 2;
    pub mod io {
        pub struct Stdout;
        pub fn stdout() -> Stdout {
            Stdout
        }
        impl Stdout {
            pub fn write_all(&mut self, data: &[u8]) -> Result<(), ()> {
                if crate::mode() == "pipe" {
                    return Err(());
                }
                crate::event(|l| l.line.extend(data));
                Ok(())
            }
        }
    }
    pub unsafe fn t_close(fd: i32) -> i64 {
        assert_eq!(fd, 1);
        0
    }
    pub unsafe fn t_wait_pid_for(pid: i32, flags: u32, word: &mut i32) -> i64 {
        assert_eq!(pid, -1);
        let blocking = flags == T_WAIT_PACKED;
        crate::event(|l| {
            l.reaps += 1;
            if l.mode == "lost" {
                return -1;
            }
            if l.mode == "mixed" {
                // A card death and an unrelated exit in the same round.
                // Later the compositor dies. Give its replacement the
                // retired card PID so a stale match is observable.
                let (block, child, status) = match l.reaps {
                    1 => (true, 42, 9),
                    2 => (false, 61, 0),
                    3 => (false, 0, 0),
                    4 => (true, 73, 9),
                    5 | 6 => (false, 0, 0),
                    7 => (true, 42, 0),
                    8 => (false, 0, 0),
                    _ => panic!("wait after final exit"),
                };
                assert_eq!(blocking, block, "wait {}", l.reaps);
                *word = status;
                return child;
            }
            assert_eq!(blocking, l.reaps == 1);
            match l.reaps {
                1 => 61,
                2 => {
                    if l.mode == "signal" {
                        *word = 9
                    }
                    if l.mode == "failure" {
                        *word = -1
                    }
                    42
                }
                3 => 0,
                _ => panic!("card PID still watched"),
            }
        })
    }
    pub fn t_wait_if_exited(w: i32) -> bool {
        w <= 0
    }
    pub fn t_wait_exitstatus(w: i32) -> i32 {
        w
    }
    pub fn t_wait_if_signaled(w: i32) -> bool {
        w > 0
    }
    pub fn t_wait_termsig(w: i32) -> i32 {
        w
    }
}

#[derive(Default)]
struct Residents {
    kept: Vec<Kept>,
    services: Vec<(i32, String)>,
}
#[allow(dead_code)]
enum Keep {
    Compositor,
    Driver(Manifest),
}
struct Kept {
    what: Keep,
    pid: i32,
    start: Option<()>,
    watch: Watch,
    refusals: u32,
}
impl Kept {
    fn begin(&mut self) -> bool {
        assert!(matches!(self.what, Keep::Compositor));
        assert_eq!(self.pid, 0);
        event(|l| l.compositor_starts += 1);
        self.pid = 42;
        self.watch.started(now_ms());
        self.watch.ready(now_ms());
        true
    }
    fn end(&mut self) {
        panic!()
    }
}
fn now_ms() -> u64 {
    event(|l| l.now_ms)
}
fn listen(_: &mut [Kept], ms: u32) {
    event(|l| l.now_ms += ms as u64);
}
include!("broker.rs");

fn run(mode: &'static str) -> Log {
    event(|l| {
        *l = Log {
            mode,
            ..Default::default()
        }
    });
    let card = card::plan(&fixture(), QEMU).unwrap();
    assert_eq!(finish_bind(Residents::default(), card), 1, "{mode}");
    event(std::mem::take)
}

#[test]
fn no_ready_on_failure() {
    for mode in [
        "null",
        "spawn",
        "early",
        "probe",
        "bad",
        "timeout",
        "kill",
        "gone",
        "untracked",
        "race",
        "pipe",
    ] {
        let l = run(mode);
        let detail = match mode {
            "early" => "exited before READY (status 0)",
            "probe" => "exited before READY (status 19)",
            "race" => "exited at READY (status 7)",
            "bad" => "invalid readiness line",
            "timeout" | "kill" => "timed out waiting for READY (10000 ms budget)",
            "gone" => "cannot track cardfs",
            "untracked" => "cannot check cardfs",
            "pipe" => "readiness line not written",
            "null" => "/dev/null open failed",
            "spawn" => "spawn cardfs failed",
            _ => unreachable!(),
        };
        assert!(l.messages.contains(detail), "{mode}: {}", l.messages);
        assert!(l.line.is_empty(), "{mode}");
        assert_eq!(l.reaps, 0, "{mode}");
        assert_eq!(l.starts, usize::from(mode != "null"), "{mode}");
        let kill = !matches!(mode, "null" | "spawn" | "early" | "probe" | "race");
        assert_eq!(l.kills, usize::from(kill), "{mode}");
        assert_eq!(l.waits, usize::from(kill && mode != "kill"), "{mode}");
    }
}

#[test]
fn card_alone_stays_and_never_restarts() {
    assert_eq!(finish_bind(Residents::default(), None), 0);
    assert!(event(|l| l.line.is_empty() && l.starts == 0));
    for mode in ["exit", "failure", "signal", "lost"] {
        let l = run(mode);
        assert_eq!(l.line, b"STAYING\n");
        assert_eq!((l.starts, l.kills, l.waits), (1, 0, 0));
        if mode == "exit" {
            assert!(l.messages.contains("cardfs pid=42 ended normally (code 0)"));
            assert!(!l.messages.contains("lost"));
        } else {
            assert!(l.messages.contains("Both disks unavailable until restart"));
        }
        if mode != "lost" {
            assert_eq!(l.reaps, 3);
            assert!(l.messages.contains("child pid=61"));
        }
    }
}

#[test]
fn card_exit_preserves_compositor_supervision() {
    event(|l| {
        *l = Log {
            mode: "mixed",
            ..Default::default()
        }
    });
    let display = Kept {
        what: Keep::Compositor,
        pid: 73,
        start: None,
        watch: Watch::running(0),
        refusals: 0,
    };
    let residents = Residents {
        kept: vec![display],
        services: vec![],
    };
    assert_eq!(
        finish_bind(residents, card::plan(&fixture(), QEMU).unwrap()),
        1
    );
    let l = event(std::mem::take);
    assert_eq!(l.line, b"READY\n");
    assert_eq!((l.starts, l.compositor_starts, l.reaps), (1, 1, 8));
    assert_eq!(l.messages.matches("lost cardfs pid=42").count(), 1);
    assert!(l.messages.contains("child pid=61"));
    assert!(l.messages.contains("compositor pid=42 exited"));
    assert!(l.messages.contains("compositor stopped cleanly"));
}
