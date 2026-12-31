// Host doubles for tools/test-warden-card.py. Each test has its own transcript.
extern crate alloc;

use libdriver::manifest::{SERVES_NONE, SHUTDOWN_KEEPER};
use libdriver::resource;
use libdriver::{
    best_match, resolve, resolve_gathered, BoundResources, DeviceId, DeviceNode, Disposition, Due,
    KeeperStep, KeptExit, Lifecycle, Manifest, NodeResources, Restart, RunOutcome, Watch,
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
        assert_eq!(
            card::plan(&t, QEMU).err(),
            Some("expected exactly system-disk=card/2 and pool-disk=card/3"),
            "{line}"
        );
    }
}

fn cells(v: &[u32]) -> Vec<u8> {
    v.iter().flat_map(|x| x.to_be_bytes()).collect()
}

// Give the server's real parser the entire tail, as CardServer::probe
// does. An exact fixture clock still has two endpoints. The ordinary
// guest needs its pool writable, unlike a physical read-only test.
fn check_fixture_words(words: &[String], hz: u32, notice: bool) {
    let tail: Vec<_> = words.iter().map(|s| Some(s.as_str())).collect();
    let cardfs::boot::Told { input, read_only, notice: seen } = cardfs::boot::told(&tail).unwrap();
    assert_eq!(seen, notice);
    assert_eq!((input.least, input.most, read_only), (hz, hz, false));
}

#[test]
fn fixture_clock_reaches_both_endpoints() {
    let t = fixture();
    for hz in [99_997_560, 100_000_000, 100_000_003] {
        let p = card::plan(&t, Some(hz)).unwrap().unwrap();
        check_fixture_words(&p.words, hz, false);
    }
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
    tree: Tree,
    closed: Vec<i32>,
    discovery: usize,
    shutdown_starts: usize,
    shutdown_ready: bool,
    shutdown_kills: usize,
    shutdown_waits: usize,
    shutdown_try_waits: usize,
    shutdown_checks: usize,
    starts: usize,
    kills: usize,
    waits: usize,
    card_try_waits: usize,
    reaps: usize,
    card_reaped: bool,
    now_ms: u64,
    compositor_starts: usize,
    in_worker: bool,
    joined: bool,
    panic_quiet: bool,
    key_restarted: bool,
    fixture_binds: usize,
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
    ($($a:tt)*) => {{
        let s = format!($($a)*);
        // A console write can block. Inspect ownership at the call,
        // before the next drain or the end of the enclosing scope.
        crate::event(|l| {
            assert!(!l.in_worker, "console call from owner worker: {s}");
            if l.mode.starts_with("board-write") {
                assert!(!crate::card_writer_live(), "console during write watch: {s}");
            }
            if s.contains("slot watch ended") {
                assert!(l.joined && !crate::card_writer_live());
            }
            if l.mode.starts_with("board-pool") && s.contains("writable owner startup failed") {
                assert_eq!(l.closed, [4]);
                assert!(!crate::card_writer_live());
            }
            if l.mode.starts_with("notice-") && !l.line.is_empty() {
                assert_eq!(l.closed, [4], "notice retained across console wait: {s}");
            }
            if s.contains("up (READY) -> serving /srv/card") {
                assert!(!l.line.is_empty() && crate::card_writer_live());
            } else if s.contains("cardfs pid=")
                || s.contains("shutdown keeper disappeared during card startup")
                || s.contains("readiness line not written")
            {
                assert!(!crate::card_writer_live(), "diagnostic before withdrawal: {s}");
                if l.mode.starts_with("notice-") {
                    assert_eq!(l.closed, [4], "notice still open during log: {s}");
                }
            }
            if s.contains("readiness line not written") && l.shutdown_starts != 0 {
                assert_eq!((l.shutdown_kills, l.shutdown_waits), (1, 1));
            }
            l.messages.push_str(&s);
        });
    }}
}
mod board;
mod card;
mod notice;
mod cm4;
#[path = "warden-owner.rs"]
mod owner;
use owner::{sleep, PollEvents, PollSet, PollTimeout, Read, Write};
use std::time::Duration;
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
#[derive(Default)]
struct Command {
    lictor: bool,
    owner: bool,
    input: bool,
    inherited: Vec<i32>,
    power: bool,
    args: Vec<String>,
    allow: Option<TAllowanceDesc>,
    stdio: u8,
    caps: u64,
    perm: u64,
}
impl Command {
    fn new(name: &str) -> Self {
        assert!(matches!(
            name,
            "/bin/power-key" | "/bin/cardfs" | "/bin/board-owner" | "/bin/lictor"
        ));
        assert!(
            !matches!(
                mode(),
                "installed" | "bind-failed" | "refused" | "absent" | "denied"
            ),
            "unexpected spawn of {name}"
        );
        Self {
            lictor: name == "/bin/lictor",
            power: name == "/bin/power-key",
            owner: name == "/bin/board-owner",
            ..Default::default()
        }
    }
    fn arg(&mut self, word: impl Into<String>) -> &mut Self {
        self.args.push(word.into());
        self
    }
    fn allowance(&mut self, g: TAllowanceDesc) -> &mut Self {
        self.allow = Some(g);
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
    fn inherit_fd(&mut self, fd: i32) -> &mut Self {
        self.inherited.push(fd);
        self
    }
    fn stdin(&mut self, s: Stdio) -> &mut Self {
        self.input = matches!(s, Stdio::Piped);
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
        if mode().starts_with("board-") {
            return owner::spawn(self);
        }
        if self.lictor {
            assert_eq!(mode(), "notice-live");
            assert!(!self.input);
            assert_eq!(self.inherited, [3]);
            let grant = BoundResources::parse_descriptor(&self.args[0]).unwrap();
            assert_eq!(grant.serves, "/srv/lictor");
            let again = event(|l| !l.closed.is_empty());
            if again {
                assert_eq!(&self.args[1..], &[libdriver::supervise::RESTARTED_ARG, "notice=3"]);
            } else {
                assert_eq!(&self.args[1..], &["notice=3"]);
            }
            return Ok(Child { pid: if again { 73 } else { 72 }, stdin: None, stdout: None });
        }
        let armed = mode().starts_with("notice-") && !self.power;
        assert!(!self.owner);
        if armed {
            assert_eq!(self.inherited, [4]);
            assert_eq!(self.args.last().unwrap(), "notice=3");
        } else {
            assert!(self.inherited.is_empty());
        }
        assert_eq!(self.input, !self.power);
        let allow = self.allow.expect("must narrow even for the keyless keeper");
        assert_eq!((allow.irq_count, allow.pci_count, allow.dma_max), (0, 0, 0));
        let grant = BoundResources::parse_descriptor(&self.args[0]).unwrap();
        if self.power {
            // Apply the driver's own probe decision to the bytes from argv,
            // on both the initial launch and every restart.
            assert_eq!(power_key::without_a_button(&grant), Ok(true));
            assert_eq!(self.caps, T_CAP_POWER | T_CAP_TCB_DIAL);
            assert_eq!(self.perm, 0);
            assert_eq!(self.args.len(), 1);
            assert_eq!(allow.mmio_count, 0);
            assert_eq!(
                grant,
                BoundResources {
                    compatible: SHUTDOWN_KEEPER.into(),
                    serves: SERVES_NONE.into(),
                    ..Default::default()
                }
            );
            let tries = event(|l| {
                l.shutdown_starts += 1;
                l.shutdown_starts
            });
            if mode() == "keeper-spawn" || tries > 1 {
                return Err(());
            }
            return Ok(Child {
                pid: 90,
                stdin: None,
                stdout: None,
            });
        }
        assert!(
            event(|l| l.shutdown_ready),
            "cardfs before a ready shutdown service"
        );
        assert_eq!(self.caps, T_CAP_HW_CREATE);
        assert_eq!(self.perm, T_SPAWN_PERM_MAY_POST_SERVICE);
        assert_eq!(self.args.len(), if armed { 4 } else { 3 });
        assert_eq!(
            grant,
            BoundResources {
                compatible: card::COMPAT.into(),
                serves: "/srv/card".into(),
                mmio: vec![(0xfe340000, 0x100)],
                ..Default::default()
            }
        );
        assert_eq!(allow.mmio_count, 1);
        assert_eq!((allow.mmio[0].base, allow.mmio[0].size), (0xfe340000, 4096));
        check_fixture_words(&self.args[1..], 100_000_000, armed);
        event(|l| {
            l.starts += 1;
            assert_eq!(l.starts, 1);
        });
        if mode() == "spawn" {
            Err(())
        } else {
            Ok(Child {
                pid: 42,
                stdin: Some(File::card_writer()),
                stdout: None,
            })
        }
    }
}
struct ExitStatus(i32);
impl ExitStatus {
    fn success(&self) -> bool {
        self.0 == 0
    }
    fn raw(&self) -> i32 {
        self.0
    }
}
struct Child {
    pid: i32,
    stdin: Option<File>,
    stdout: Option<File>,
}
impl Child {
    fn pid(&self) -> i32 {
        self.pid
    }
    fn try_wait(&mut self) -> Result<Option<ExitStatus>, ()> {
        if mode().starts_with("board-") {
            return owner::check(self.pid);
        }
        if self.pid == 90 {
            event(|l| l.shutdown_try_waits += 1);
            if mode() == "keeper-wait-error" {
                return Err(());
            }
            if mode() == "keeper-race" {
                return Ok(Some(ExitStatus(0)));
            }
            event(|l| l.shutdown_ready = true);
            return Ok(None);
        }
        event(|l| l.card_try_waits += 1);
        match mode() {
            "race" => Ok(Some(ExitStatus(7))),
            "untracked" | "notice-untracked" => Err(()),
            _ => Ok(None),
        }
    }
    fn kill(&mut self) -> Result<(), ()> {
        if mode().starts_with("board-") {
            return owner::kill(self.pid);
        }
        if self.pid == 90 {
            event(|l| l.shutdown_kills += 1);
            return Ok(());
        }
        event(|l| l.kills += 1);
        if mode() == "kill" {
            Err(())
        } else {
            Ok(())
        }
    }
    fn wait(&mut self) -> Result<(), ()> {
        if mode().starts_with("board-") {
            return owner::reap(self.pid);
        }
        if self.pid == 90 {
            event(|l| l.shutdown_waits += 1);
            return Ok(());
        }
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
fn await_readiness(child: &mut Child) -> Readiness {
    if child.pid == 90 {
        return match mode() {
            "keeper-no-track" => Readiness::Untracked,
            "keeper-clean" => Readiness::Exited(ExitStatus(0)),
            "keeper-bad" => Readiness::Signalled("READY?".into()),
            "keeper-silent" => Readiness::Timeout,
            _ => Readiness::Signalled("READY".into()),
        };
    }
    assert!(event(|l| l.line.is_empty()));
    match mode() {
        "early" | "notice-early" => Readiness::Exited(ExitStatus(0)),
        "probe" => Readiness::Exited(ExitStatus(19)),
        "bad" => Readiness::Signalled("READY extra".into()),
        "timeout" | "kill" => Readiness::Timeout,
        "gone" | "notice-gone" => Readiness::Untracked,
        _ => Readiness::Signalled("READY".into()),
    }
}
mod libthyla_rs {
    pub const T_S_IFMT: u32 = 0o170000;
    pub const T_POLLIN: i16 = 1;
    pub const T_POLLHUP: i16 = 16;
    pub const T_POLLOUT: i16 = 4;
    pub struct TPollFd {
        pub fd: i32,
        pub events: i16,
        pub revents: i16,
    }
    pub unsafe fn t_fstat(fd: i64, data: *mut u8) -> i64 {
        let m = crate::mode();
        if m.starts_with("board-write") && matches!(fd, 0 | 1) {
            let id = if m == "board-write-alias" { 41 } else { fd as u64 + 42 };
            data.cast::<fs::Metadata>().write(fs::Metadata(0o010000, id));
            return 0;
        }
        assert!(matches!(fd, 3 | 4));
        if matches!((m, fd), ("notice-no-read", 3) | ("notice-no-write", 4)) {
            return -1;
        }
        let kind = if m == "notice-null" { 0o020000 } else { 0o010000 };
        let id = match m {
            "notice-zero" => 0,
            "notice-mix" => fd as u64,
            _ => 41,
        };
        data.cast::<fs::Metadata>().write(fs::Metadata(kind, id));
        0
    }
    pub unsafe fn t_poll(p: *mut TPollFd, count: usize, timeout: i32) -> i64 {
        if count == 1 {
            assert_eq!((timeout, (*p).fd, (*p).events), (0, 0, T_POLLIN));
            (*p).revents = crate::owner::input_event();
            return i64::from((*p).revents != 0);
        }
        assert_eq!((count, timeout), (2, 0));
        let ends = std::slice::from_raw_parts_mut(p, 2);
        if ends[0].fd == 0 {
            assert!(crate::mode().starts_with("board-write"));
            assert_eq!(ends[1].fd, 1);
            ends[1].revents = T_POLLOUT;
            return 1;
        }
        assert_eq!((ends[0].fd, ends[1].fd), (3, 4));
        assert!(ends.iter().all(|e| e.events == T_POLLIN | T_POLLOUT));
        let (reader, writer) = match crate::mode() {
            "notice-swapped" => (4, 0),
            "notice-hup" => (16, 4),
            "notice-data" => (1, 4),
            "notice-same-end" => (0, 0),
            "notice-fail" => return -1,
            _ => (0, 4),
        };
        ends[0].revents = reader;
        ends[1].revents = writer;
        1
    }
    pub unsafe fn t_read(fd: i64, data: *mut u8, len: usize) -> i64 {
        assert_eq!((fd, len), (0, 2));
        crate::owner::read_request(std::slice::from_raw_parts_mut(data, len))
    }
    pub mod last_words {
        pub fn withhold() { crate::event(|l| l.panic_quiet = true); }
    }
    pub mod time {
        pub fn ordered_monotonic_ns() -> u64 { crate::owner::sample() }
        #[allow(dead_code)]
        pub fn monotonic_ns() -> u64 { panic!("unordered board clock") }
    }
    pub mod sync {
        pub struct Mutex<T>(std::sync::Mutex<T>);
        impl<T> Mutex<T> {
            pub fn new(t: T) -> Self { Self(std::sync::Mutex::new(t)) }
            pub fn lock(&self) -> std::sync::MutexGuard<'_, T> { self.0.lock().unwrap() }
        }
    }

    // Deterministic scheduler for the real worker body. The first wait
    // yields to it until loss or cancellation. No host thread timing.
    pub mod service_worker {
        use super::err::Error;
        use std::{cell::RefCell, marker::PhantomData};
        type Job = Box<dyn FnOnce(bool)>;
        thread_local! { static JOB: RefCell<Option<Job>> = const { RefCell::new(None) }; }
        pub struct Control(bool);
        impl Control {
            pub fn ready(&self) -> Result<(), Error> { Ok(()) }
            pub fn stopping(&self) -> bool { self.0 || crate::owner::cancelled() }
        }
        pub fn discard() {
            JOB.with(|slot| drop(slot.borrow_mut().take()));
        }
        pub fn run(cancel: bool) {
            let job = JOB.with(|slot| slot.borrow_mut().take());
            if let Some(job) = job {
                crate::event(|l| l.in_worker = true);
                job(cancel);
                crate::event(|l| l.in_worker = false);
            }
        }
        pub struct ServiceWorker<S>(PhantomData<S>);
        impl<S: Send + Sync + 'static> ServiceWorker<S> {
            pub fn new(state: S, f: fn(&S, &Control) -> Result<(), Error>) -> Result<Self, Error> {
                assert!(crate::event(|l| l.panic_quiet));
                if crate::mode() == "board-pool-worker" { return Err(Error::Denied); }
                JOB.with(|slot| {
                    let job: Job = Box::new(move |cancel| { let _ = f(&state, &Control(cancel)); });
                    assert!(slot.borrow_mut().replace(job).is_none());
                });
                // A failed constructor can leave worker state retained
                // if its own attempt to join the spawned thread failed.
                if crate::mode() == "board-pool-join-new" { return Err(Error::Io); }
                Ok(Self(PhantomData))
            }
            pub fn check(&self) -> Result<(), Error> {
                if crate::mode() == "board-pool-expired" { crate::owner::delayed_setup(); }
                if crate::mode() == "board-pool-back-fresh" { crate::owner::reverse_setup(); }
                if matches!(crate::mode(), "board-pool-check" | "board-pool-join-start") {
                    Err(Error::Io)
                } else { Ok(()) }
            }
            pub fn shutdown(&mut self) -> Result<(), Error> {
                if matches!(crate::mode(), "board-pool-join" | "board-pool-join-start") {
                    return Err(Error::Io);
                }
                run(true);
                crate::event(|l| l.joined = true);
                Ok(())
            }
        }
        impl<S> Drop for ServiceWorker<S> {
            fn drop(&mut self) { run(true); }
        }
    }
    pub mod process {
        pub(crate) use crate::owner::pipe;
    }
    pub fn t_putstr(_: &str) {}
    pub unsafe fn t_exit_group(status: i64) -> ! {
        crate::owner::abrupt_exit(status)
    }
    pub mod env {
        pub fn args() -> impl Iterator<Item = &'static [u8]> {
            let words: &'static [&'static [u8]] = match crate::mode() {
                "absent" | "notice-missing" => &[],
                "notice-repeat" => &[b"card-notice=3,4", b"card-notice=3,4"],
                "notice-bad" => &[b"card-notice=3,5"],
                s if s.starts_with("board-ask") => &[],
                "board-write-fixtures" => &[b"--with-fixtures", b"card-notice=3,4"],
                "board-write-none" => &[b"card-notice=none"],
                s if s.starts_with("board-write") => &[b"card-notice=3,4"],
                "board-pool-none" => &[b"card-notice=none"],
                s if s.starts_with("board-pool") => &[b"card-notice=3,4"],
                "notice-live" => &[b"--with-fixtures", b"card-notice=3,4"],
                s if s.starts_with("notice-") => &[b"card-notice=3,4"],
                _ => &[b"card-notice=none"],
            };
            std::iter::once(&b"warden"[..]).chain(words.iter().copied())
        }
    }
    pub mod err {
        pub enum Error {
            NotFound,
            Denied,
            Io,
        }
    }
    pub mod fs {
        pub struct Metadata(pub u32, pub u64);
        impl Metadata {
            pub fn mode(&self) -> u32 { self.0 }
            pub fn qid_path(&self) -> u64 { self.1 }
        }
        pub struct Entry(String);
        impl Entry {
            pub fn is_dir(&self) -> bool {
                true
            }
            pub fn into_file_name(self) -> String {
                self.0
            }
        }
        pub fn read_dir(path: &str) -> Result<Vec<Result<Entry, ()>>, ()> {
            let key = path.strip_prefix("/hw").unwrap();
            crate::event(|l| {
                let names = l.tree.dirs.get(key).ok_or(())?;
                Ok(names.iter().cloned().map(|n| Ok(Entry(n))).collect())
            })
        }
    }
    pub use crate::{
        t_wait_exitstatus, t_wait_if_exited, t_wait_if_signaled, t_wait_termsig,
        T_SPAWN_PERM_SEAT_SERVICE, T_WAIT_PACKED, T_WAIT_WNOHANG,
    };
    pub mod io {
        pub struct Stdout;
        pub fn stdout() -> Stdout {
            Stdout
        }
        impl Stdout {
            pub fn write_all(&mut self, data: &[u8]) -> Result<(), ()> {
                if crate::mode().starts_with("board-") {
                    if crate::mode().starts_with("board-write") {
                        crate::owner::write_report(data)?;
                    } else {
                        crate::owner::publish()?;
                    }
                }
                if crate::mode().starts_with("notice-") {
                    assert!(crate::event(|l| l.closed.is_empty()));
                    assert!(crate::card_writer_live());
                }
                if matches!(crate::mode(), "pipe" | "notice-pipe") {
                    return Err(());
                }
                if crate::mode().starts_with("board-pool") {
                    assert!(crate::card_writer_live());
                    assert!(crate::event(|l| l.closed.is_empty()));
                }
                crate::event(|l| l.line.extend(data));
                Ok(())
            }
        }
    }
    pub unsafe fn t_close(fd: i32) -> i64 {
        if matches!(fd, 3 | 4) {
            crate::event(|l| l.closed.push(fd));
            return 0;
        }
        assert_eq!(fd, 1);
        if crate::mode().starts_with("notice-") {
            crate::event(|l| assert_eq!(l.closed, [4]));
        }
        if crate::mode().starts_with("board-") {
            if crate::mode().starts_with("board-pool") {
                crate::event(|l| assert_eq!(l.closed, [4]));
            }
            return crate::owner::close_report();
        }
        0
    }
    pub unsafe fn t_wait_pid_for(pid: i32, flags: i32, word: &mut i32) -> i64 {
        if pid == 90 {
            assert_eq!(flags, T_WAIT_WNOHANG);
            return crate::event(|l| {
                l.shutdown_checks += 1;
                match l.mode {
                    "board-pool-lost-key" if crate::card_writer_live() => -1,
                    "button-dead" => 90,
                    "button-untracked" => -1,
                    "keeper-lost" | "notice-keeper" if l.starts > 0 => 90,
                    "keeper-untracked" | "button-probe-untracked" if l.starts > 0 => -1,
                    _ => 0,
                }
            });
        }
        assert_eq!(pid, -1);
        if crate::mode().starts_with("board-pool") {
            return crate::owner::wait_pool(flags, word);
        }
        let blocking = flags == T_WAIT_PACKED;
        crate::event(|l| {
            l.reaps += 1;
            if l.reaps == 1 {
                assert!(crate::card_writer_live());
                if l.mode.starts_with("notice-") {
                    assert_eq!(l.closed, [4]);
                }
            }
            if l.mode == "lost-draining" {
                assert_eq!(blocking, l.reaps == 1 || l.reaps == 3);
                return match l.reaps {
                    1 => 61,
                    2 => -1,
                    3 if !crate::card_writer_live() => 90,
                    4 => 0,
                    _ => panic!("guard retained or PID reused after wait failure"),
                };
            }
            if matches!(l.mode, "keyless" | "no-button" | "notice-live") {
                // Both services are ready. The keeper ends cleanly.
                // Force every restart attempt to fail. Warden must
                // still own the card until that process ends.
                // After reaping the server we still drain the ready list.
                // Its writer must have gone before that final empty wait.
                assert_eq!(crate::card_writer_live(), !l.card_reaped);
                assert!(l.reaps < 20);
                if l.reaps == 1 {
                    assert!(blocking);
                    return 90;
                }
                if blocking {
                    assert_eq!(l.shutdown_starts, 1 + crate::RESTART_LIMIT as usize);
                    l.card_reaped = true;
                    return 42;
                }
                return 0;
            }
            if matches!(
                l.mode,
                "lost" | "notice-lost" | "keeper-untracked" | "button-probe-untracked"
            ) {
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
                    7 => (false, 42, 0),
                    8 => (false, 90, 0),
                    9 => (false, 0, 0),
                    _ => panic!("wait after final exit"),
                };
                assert_eq!(crate::card_writer_live(), l.reaps == 1);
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
                        *word = 1 << 8
                    }
                    42
                }
                3 => 90,
                4 => 0,
                _ => panic!("card PID still watched"),
            }
        })
    }
}

#[derive(Default)]
struct Residents {
    notice: Option<notice::Notice>,
    kept: Vec<Kept>,
    services: Vec<(i32, String)>,
}
fn spawn_compositor(_: &BoundResources) -> Option<Child> {
    event(|l| l.compositor_starts += 1);
    Some(Child {
        pid: 42,
        stdin: None,
        stdout: None,
    })
}
impl Kept {
    fn end(&mut self) {
        panic!("unexpected timeout")
    }
}
fn now_ms() -> u64 {
    event(|l| l.now_ms)
}
fn listen(kept: &mut [Kept], ms: u32) {
    for k in kept {
        if let Some(s) = k.start.take() {
            if mode() == "board-pool-restart" {
                assert_eq!(k.name(), "power-key");
                assert_eq!(s.child.pid(), 93);
                assert!(card_writer_live());
                event(|l| l.key_restarted = true);
            } else {
                assert!(matches!(k.what, Keep::Compositor));
                assert_eq!(s.child.pid(), 42);
            }
            assert!(s.pipe.is_none() && s.said.is_empty());
            k.watch.ready(now_ms());
        }
    }
    event(|l| l.now_ms += ms as u64);
}
include!("broker.rs");

fn button() -> Kept {
    let m = BUILTIN_MANIFESTS
        .iter()
        .map(|text| Manifest::parse(text).unwrap())
        .find(|m| m.name == "power-key")
        .unwrap();
    event(|l| l.shutdown_ready = true);
    Kept::new(Keep::Driver(m), 90, &Default::default())
}
fn simulate(mode: &'static str) -> Log {
    event(|l| {
        *l = Log {
            mode,
            ..Default::default()
        }
    });
    let card = card::plan(&fixture(), QEMU).unwrap();
    assert_eq!(
        finish_bind(
            Residents {
                kept: vec![button()],
                ..Default::default()
            },
            card
        ),
        1,
        "{mode}"
    );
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
        let l = simulate(mode);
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
        // The two untracked cases revoke by close alone. Their PIDs
        // cannot safely be signalled or waited on again.
        let kill = matches!(mode, "timeout" | "bad" | "kill" | "pipe");
        assert_eq!(l.kills, usize::from(kill), "{mode}");
        assert_eq!(l.waits, usize::from(kill && mode != "kill"), "{mode}");
        // One nonblocking check at READY or after a failed kill. No
        // check on lost readiness, and no retry on a lost READY check.
        let check = matches!(mode, "kill" | "untracked" | "race" | "pipe");
        assert_eq!(l.card_try_waits, usize::from(check), "{mode}");
    }
}

#[test]
fn lost_card_wait_closes_the_writer_but_keeps_supervising() {
    let l = simulate("lost-draining");
    assert_eq!((l.kills, l.waits, l.reaps), (0, 0, 4));
    assert!(l.messages.contains("cannot track cardfs pid=42"));
    assert!(!card_writer_live());
}

#[test]
fn headless_card_stays_and_never_restarts() {
    assert_eq!(finish_bind(Residents::default(), None), 0);
    assert!(event(|l| l.line.is_empty() && l.starts == 0));
    for mode in ["exit", "failure", "signal", "lost"] {
        let l = simulate(mode);
        assert!(!card_writer_live());
        assert_eq!(l.line, b"STAYING\n");
        assert_eq!((l.starts, l.kills, l.waits), (1, 0, 0));
        if mode == "exit" {
            assert!(l.messages.contains("cardfs pid=42 ended normally (code 0)"));
            assert!(!l.messages.contains("lost"));
        } else {
            assert!(l.messages.contains("Both disks unavailable until restart"));
            if mode == "failure" {
                assert!(l.messages.contains("code=Some(1) signal=None"));
            } else if mode == "signal" {
                assert!(l.messages.contains("code=None signal=Some(9)"));
            }
        }
        if mode != "lost" {
            assert_eq!(l.reaps, 4);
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
    let display = Kept::new(Keep::Compositor, 73, &Default::default());
    let residents = Residents {
        notice: None,
        kept: vec![display, button()],
        services: vec![],
    };
    assert_eq!(
        finish_bind(residents, card::plan(&fixture(), QEMU).unwrap()),
        1
    );
    let l = event(std::mem::take);
    assert_eq!(l.line, b"READY\n");
    assert_eq!((l.starts, l.compositor_starts, l.reaps), (1, 1, 9));
    assert_eq!(l.messages.matches("lost cardfs pid=42").count(), 1);
    assert!(l.messages.contains("child pid=61"));
    assert!(l.messages.contains("compositor pid=42 exited"));
    assert!(l.messages.contains("compositor stopped cleanly"));
}

// The kernel-facing entry path runs over the same fixture as plan().
// Stand in for devhw reads and optional device enumeration, leaving
// Hardware's error mapping, storage selection and the actual bind loop intact.
// This writer is distinct from the record, challenge and readiness pipes.
// Model its actual lifetime, including any early drop at publication.
thread_local! { static CARD_WRITER: std::cell::Cell<bool> = const { std::cell::Cell::new(false) }; }
fn card_writer_live() -> bool {
    CARD_WRITER.get()
}
struct File(Vec<u8>);
impl File {
    fn card_writer() -> File {
        assert!(!CARD_WRITER.replace(true));
        File(b"test card stdin writer".to_vec())
    }
}
impl File {
    fn open(path: &str) -> Result<File, libthyla_rs::err::Error> {
        use libthyla_rs::err::Error;
        let key = path.strip_prefix("/hw").unwrap();
        event(|l| {
            if l.mode == "denied" && key == BOOT {
                return Err(Error::Denied);
            }
            l.tree
                .props
                .get(key)
                .cloned()
                .map(File)
                .ok_or(Error::NotFound)
        })
    }
}
fn slurp_capped(file: &mut File, limit: usize) -> Result<Vec<u8>, ()> {
    if file.0.len() > limit {
        return Err(());
    }
    Ok(std::mem::take(&mut file.0))
}
struct DtbSource;
impl DtbSource {
    fn new() -> Self {
        Self
    }
    fn enumerate(&self) -> Vec<DeviceNode> {
        event(|l| l.discovery += 1);
        // No card selected. A matching string from discovery alone must
        // never cause a grant of power and TCB dial.
        if mode() == "absent" {
            return vec![DeviceNode::from_compatible(
                "pretender",
                NodeResources {
                    compatible: vec![SHUTDOWN_KEEPER.into()],
                    ..Default::default()
                },
            )];
        }
        if matches!(
            mode(),
            "bind-failed"
                | "button"
                | "no-button"
                | "button-dead"
                | "button-untracked"
                | "button-probe-untracked"
                | "two-buttons"
        ) {
            vec![DeviceNode::from_compatible(
                "gpio",
                NodeResources {
                    compatible: vec!["arm,pl061".into()],
                    reg: vec![(0x9000000, 4096)],
                    interrupts: vec![39],
                    ..Default::default()
                },
            )]
        } else {
            vec![]
        }
    }
}
struct PciSource;
impl PciSource {
    fn new() -> Self {
        Self
    }
    fn enumerate(&self) -> Vec<DeviceNode> {
        vec![]
    }
}
fn is_virtio_mmio(_: &DeviceNode) -> bool {
    false
}
fn bank_window(_: &[&DeviceNode]) -> Option<(u64, u64)> {
    unreachable!()
}
fn run_virtio_mmio_source(_: (u64, u64), _: &[DeviceNode]) -> Vec<DeviceNode> {
    unreachable!()
}
fn supervise(m: &Manifest, g: &BoundResources, _: &str, r: &mut Residents) -> Disposition {
    // The test manifest matches Warden's synthetic restart-test node.
    // It is independent of the card. Do not invent a button for it.
    if m.name == "crash-probe" {
        assert_eq!(mode(), "notice-live");
        assert!(g.mmio.is_empty());
        event(|l| l.fixture_binds += 1);
        return Disposition::Up;
    }
    assert_eq!(m.name, "power-key");
    assert_eq!(g.compatible, "arm,pl061");
    let grant = BoundResources::parse_descriptor(&g.to_descriptor().unwrap()).unwrap();
    assert_eq!(power_key::without_a_button(&grant), Ok(false));
    if mode() == "bind-failed" {
        return Disposition::Failed;
    }
    if mode() != "no-button" {
        r.kept.push(button());
    }
    if mode() == "two-buttons" {
        r.kept.push(button());
    }
    Disposition::Up
}

fn boot(mode: &'static str, guest: bool, tree: Tree) -> (i64, Log) {
    event(|l| {
        *l = Log {
            mode,
            tree,
            ..Default::default()
        }
    });
    let status = if guest {
        emulator::rs_main()
    } else {
        installed::rs_main()
    };
    (status, event(std::mem::take))
}
#[test]
fn notice_must_match_the_selected_boot() {
    for case in ["notice-missing", "notice-repeat", "notice-bad", "notice-no-read",
                 "notice-no-write", "notice-null", "notice-mix", "notice-zero", "notice-swapped",
                 "notice-same-end", "notice-hup", "notice-data", "notice-fail"] {
        let (rc, l) = boot(case, true, fixture());
        assert_eq!((rc, l.discovery, l.starts), (1, 0, 0), "{case}");
        assert!(l.messages.contains("card notice refused"), "{case}");
    }
    let mut t = fixture();
    t.props.remove(BOOT);
    let (rc, l) = boot("notice-live", false, t);
    assert_eq!((rc, l.discovery, l.starts), (1, 0, 0));
    event(|l| l.mode = "private");
    assert!(notice::admit(notice::Profile::Installed).is_err());
    assert!(notice::admit(notice::Profile::NoCard).is_err());
    assert!(notice::admit(notice::Profile::Comparison).unwrap().is_none());
}

#[test]
fn notice_closes_once_before_reporting() {
    for case in ["notice-live", "notice-lost"] {
        let (rc, l) = boot(case, true, fixture());
        assert_eq!((rc, l.starts), (1, 1));
        assert_eq!(l.fixture_binds, usize::from(case == "notice-live"));
        assert_eq!(l.closed, [4, 3]);
        assert!(l.messages.contains(if case == "notice-lost" { "cannot track cardfs" }
                                    else { "ended normally" }));
    }
}

#[test]
fn notice_startup_rollback_precedes_diagnostics() {
    for case in ["notice-early", "notice-gone", "notice-untracked", "notice-keeper", "notice-pipe"] {
        let (rc, l) = boot(case, true, fixture());
        assert_eq!((rc, l.starts, l.reaps), (1, 1, 0), "{case}");
        assert_eq!(l.closed, [4, 3], "{case}");
        assert_eq!(l.kills, usize::from(matches!(case, "notice-keeper" | "notice-pipe")), "{case}");
    }
}

#[test]
fn notice_readers_survive_the_writer() {
    event(|l| *l = Log { mode: "notice-live", ..Default::default() });
    let mut pair = notice::admit(notice::Profile::Installed).unwrap().unwrap();
    let driver = BUILTIN_MANIFESTS.iter().map(|text| Manifest::parse(text).unwrap())
        .find(|m| m.name == "lictor").unwrap();
    let grant = BoundResources {
        compatible: "virtio-pci:16".into(), serves: "/srv/lictor".into(),
        ..Default::default()
    };
    let child = spawn_driver(&driver, &grant, false, &[], Some(&pair)).ok().unwrap();
    assert_eq!(child.pid(), 72);
    let mut kept = Kept::new(Keep::Driver(driver), child.pid(), &grant);
    pair.withdraw();
    assert!(kept.begin(Some(&pair)));
    assert_eq!(kept.pid, 73);
    let mut other = Command::new("/bin/power-key");
    assert!(pair.attach("power-key", &mut other));
    assert!(other.inherited.is_empty() && other.args.is_empty());
    assert!(!pair.attach("cardfs", &mut Command::new("/bin/cardfs")));
    drop(pair);
    assert_eq!(event(|l| l.closed.clone()), [4, 3]);
}

#[test]
fn installed_entry_never_arms_card() {
    let (rc, l) = boot("installed", false, fixture());
    assert_eq!((rc, l.discovery, l.starts), (1, 0, 0));
    assert!(l
        .messages
        .contains("no trusted board clock and signalling provider"));
}
#[test]
fn plan_refusal_precedes_discovery() {
    let mut t = fixture();
    t.props.remove(MARK);
    let (rc, l) = boot("refused", true, t);
    assert_eq!((rc, l.discovery, l.starts), (1, 0, 0));
    assert!(l.messages.contains("card boot refused"));
}
#[test]
fn failed_bind_precedes_card() {
    let (rc, l) = boot("bind-failed", true, fixture());
    assert_eq!((rc, l.discovery, l.starts, l.shutdown_starts), (1, 1, 0, 0));
    assert!(l.messages.contains("1 failed"));
    assert!(l.line.is_empty());
}
#[test]
fn missing_bootargs_still_boots() {
    let mut t = fixture();
    t.props.remove(BOOT);
    let (rc, l) = boot("absent", false, t);
    assert_eq!((rc, l.discovery, l.starts, l.shutdown_starts), (0, 1, 0, 0));
    assert!(l.line.is_empty());
}
#[test]
fn io_failure_is_not_absence() {
    let (rc, l) = boot("denied", false, fixture());
    assert_eq!((rc, l.discovery, l.starts), (1, 0, 0));
    assert!(l.messages.contains("cannot open device tree property"));
}

#[test]
fn card_boot_needs_a_keyless_keeper_if_no_button_is_ready() {
    for mode in ["keyless", "no-button"] {
        let (rc, l) = boot(mode, true, fixture());
        assert_eq!(rc, 1);
        assert_eq!(l.line, b"STAYING\n");
        assert_eq!(l.starts, 1);
        assert_eq!(l.shutdown_checks, 1);
        assert_eq!(l.shutdown_starts, 1 + RESTART_LIMIT as usize);
        assert!(l.card_reaped && !card_writer_live());
        assert!(l
            .messages
            .contains("cardfs pid=42 up (READY) -> serving /srv/card"));
        assert!(l.messages.contains("power-key gave up after"));
        assert!(l.messages.contains("cardfs pid=42 ended normally"));
    }
}
#[test]
fn real_button_is_reused_or_fails_closed() {
    let (rc, l) = boot("button", true, fixture());
    assert_eq!(
        (rc, l.starts, l.shutdown_checks, l.shutdown_starts),
        (1, 1, 2, 0)
    );
    assert_eq!(l.line, b"STAYING\n");
    for mode in ["two-buttons", "button-dead", "button-untracked"] {
        let (rc, l) = boot(mode, true, fixture());
        assert_eq!((rc, l.starts, l.shutdown_starts), (1, 0, 0));
        assert!(l.line.is_empty());
    }
}
#[test]
fn keeper_failure_prevents_card_boot() {
    for mode in [
        "keeper-spawn",
        "keeper-clean",
        "keeper-bad",
        "keeper-silent",
        "keeper-race",
        "keeper-wait-error",
        "keeper-no-track",
    ] {
        let (rc, l) = boot(mode, true, fixture());
        assert_eq!((rc, l.starts, l.shutdown_starts), (1, 0, 1), "{mode}");
        assert!(l.line.is_empty());
        let kill = usize::from(matches!(mode, "keeper-bad" | "keeper-silent"));
        assert_eq!((l.shutdown_kills, l.shutdown_waits), (kill, kill));
        let check = matches!(mode, "keeper-race" | "keeper-wait-error");
        assert_eq!(l.shutdown_try_waits, usize::from(check), "{mode}");
    }
}
#[test]
fn keeper_death_during_probe_stops_card() {
    let (rc, l) = boot("keeper-lost", true, fixture());
    assert_eq!((rc, l.starts, l.shutdown_starts), (1, 1, 1));
    assert_eq!((l.kills, l.waits, l.shutdown_kills), (1, 1, 0));
    assert!(l.line.is_empty());
}
#[test]
fn keeper_wait_error_stops_card_before_publication() {
    // WNOHANG returns zero only for a matching live child. A negative
    // result cannot authorize publication or a kill by the uncertain PID.
    for (mode, launched, checks) in [("keeper-untracked", 1, 1), ("button-probe-untracked", 0, 2)] {
        let (rc, l) = boot(mode, true, fixture());
        assert_eq!(
            (rc, l.starts, l.shutdown_starts),
            (1, 1, launched),
            "{mode}"
        );
        assert_eq!(l.shutdown_checks, checks);
        assert!(l.line.is_empty(), "published after a wait error in {mode}");
        assert!(l
            .messages
            .contains("shutdown keeper disappeared during card startup"));
        assert_eq!((l.kills, l.waits), (1, 1));
        assert_eq!((l.shutdown_kills, l.shutdown_waits, l.reaps), (0, 0, 0));
    }
}
#[test]
fn rollback_only_the_keeper_created_here() {
    for mode in ["early", "pipe"] {
        let (_, l) = boot(mode, true, fixture());
        assert_eq!(
            (
                l.starts,
                l.shutdown_starts,
                l.shutdown_kills,
                l.shutdown_waits
            ),
            (1, 1, 1, 1)
        );
        assert!(l.line.is_empty());
        let l = simulate(mode);
        assert_eq!(
            (l.shutdown_starts, l.shutdown_kills, l.shutdown_waits),
            (0, 0, 0)
        );
    }
}
