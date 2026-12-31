// The session against a real host folder, request by request, as the kernel's client sends them
// (kernel/9p_wire.c's layouts).
use super::*;
use crate::interop::shares::MAX_SHARES;
use crate::interop::apart::tests::{hung, through};
use crate::interop::snarf::tests::Own;
use crate::interop::snarf::MemoryPasteboard;
use std::fs;
use std::os::unix::fs::{symlink, PermissionsExt};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU64, AtomicUsize, Ordering};
use std::sync::mpsc;
use std::thread;
use std::time::{Duration, Instant};

const ME: u32 = 1000;

struct Dir(PathBuf);

impl Dir {
    fn new(tag: &str) -> Dir {
        static MADE: AtomicU64 = AtomicU64::new(0);
        let n = MADE.fetch_add(1, Ordering::Relaxed);
        let d =
            std::env::temp_dir().join(format!("thylacine-tree-{tag}-{}.{n}", std::process::id()));
        fs::create_dir(&d).unwrap();
        Dir(d.canonicalize().unwrap())
    }
}

impl Drop for Dir {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

/// A T-message body, field by field.
#[derive(Default)]
struct B(Vec<u8>);

impl B {
    fn u8(mut self, v: u8) -> B {
        self.0.push(v);
        self
    }
    fn u16(mut self, v: u16) -> B {
        self.0.extend_from_slice(&v.to_le_bytes());
        self
    }
    fn u32(mut self, v: u32) -> B {
        self.0.extend_from_slice(&v.to_le_bytes());
        self
    }
    fn u64(mut self, v: u64) -> B {
        self.0.extend_from_slice(&v.to_le_bytes());
        self
    }
    fn s(self, v: &[u8]) -> B {
        let mut b = self.u16(v.len() as u16);
        b.0.extend_from_slice(v);
        b
    }
}

/// An R-message: its type and body.
struct R {
    t: u8,
    body: Vec<u8>,
}

impl R {
    fn ok(&self, want: u8) -> &[u8] {
        assert_eq!(
            self.t,
            want,
            "wanted R{want}, got R{} (errno {:?})",
            self.t,
            self.errno()
        );
        &self.body
    }
    fn errno(&self) -> Option<u32> {
        (self.t == P9_RLERROR).then(|| u32::from_le_bytes(self.body[..4].try_into().unwrap()))
    }
    fn qid(&self, at: usize) -> Qid {
        let b = &self.body[at..];
        Qid {
            kind: b[0],
            version: u32::from_le_bytes(b[1..5].try_into().unwrap()),
            path: u64::from_le_bytes(b[5..13].try_into().unwrap()),
        }
    }
}

struct Client {
    s: Session,
    tag: u16,
    pb: Arc<MemoryPasteboard>,
    shares: Arc<Shares>,
    log: PathBuf,
    told: mpsc::Receiver<Answer>,
}

impl Client {
    fn new(shares: Vec<Share>, snarf: &str, log_dir: &Dir) -> Client {
        Client::bounded(shares, snarf, log_dir, None, (FILES_MAX, BYTES_MAX))
    }

    /// With a directory that no share enters, and room for so many open files and bytes on the line.
    fn bounded(
        shares: Vec<Share>,
        snarf: &str,
        log_dir: &Dir,
        barred: Option<&Path>,
        (files, bytes): (usize, usize),
    ) -> Client {
        let pb = Arc::new(MemoryPasteboard::new(snarf));
        Client::over(pb.clone(), pb, shares, log_dir, barred, |shared| {
            shared.files = Meter::new(files, None);
            shared.bytes = Meter::new(bytes, None);
        })
    }

    /// Over `board`, which is `pb` or a test's own.
    fn over(
        board: Arc<dyn Pasteboard>,
        pb: Arc<MemoryPasteboard>,
        shares: Vec<Share>,
        log_dir: &Dir,
        barred: Option<&Path>,
        bounds: impl FnOnce(&mut Shared),
    ) -> Client {
        let log_path = log_dir.0.join("line.log");
        let log = Arc::new(Log::open(Some(&log_path)).unwrap());
        let shares = Arc::new(Shares::new(shares, barred).unwrap());
        let mut shared = Shared::new(shares, board, Arc::default(), log);
        bounds(&mut shared);
        Client::of(7, Arc::new(shared), pb, log_path)
    }

    /// One more session on a line.
    fn of(chan: u32, shared: Arc<Shared>, pb: Arc<MemoryPasteboard>, log: PathBuf) -> Client {
        let (tell, told) = mpsc::channel();
        let tell: Tell = Arc::new(move |answer| {
            let _ = tell.send(answer);
        });
        let mut c = Client {
            shares: shared.shares.clone(),
            s: Session::new(chan, shared, tell),
            tag: 0,
            pb,
            log,
            told,
        };
        c.call(P9_TVERSION, B::default().u32(65536).s(b"9P2000.L"))
            .ok(P9_RVERSION);
        c.call(
            P9_TATTACH,
            B::default().u32(1).u32(P9_NOFID).s(b"").s(b"").u32(ME),
        )
        .ok(P9_RATTACH);
        c
    }

    /// The pasteboard's next answer, which the session has not taken yet.
    fn heard(&mut self) -> Answer {
        self.told
            .recv_timeout(Duration::from_secs(10))
            .expect("the pasteboard did not answer")
    }

    /// The pasteboard's next answer, and the replies that it brings.
    fn answer(&mut self) -> Vec<u8> {
        let a = self.heard();
        self.takes(a)
    }

    fn takes(&mut self, a: Answer) -> Vec<u8> {
        let mut out = Vec::new();
        self.s.told(a, &mut |r| out.extend_from_slice(r));
        out
    }

    fn call(&mut self, t: u8, body: B) -> R {
        let mut out = self.send(t, body);
        if out.is_empty() {
            out = self.answer();
        }
        let h = peek_header(&out).unwrap();
        assert_eq!(
            (h.size as usize, h.tag),
            (out.len(), self.tag),
            "one whole reply, to this tag"
        );
        R {
            t: h.mtype,
            body: out[P9_HDR_LEN..].to_vec(),
        }
    }

    /// One request, under the next tag, and what comes back at once.
    fn send(&mut self, t: u8, body: B) -> Vec<u8> {
        self.tag += 1;
        let mut msg = Vec::new();
        msg.extend_from_slice(&((P9_HDR_LEN + body.0.len()) as u32).to_le_bytes());
        msg.push(t);
        msg.extend_from_slice(&self.tag.to_le_bytes());
        msg.extend_from_slice(&body.0);
        let mut out = Vec::new();
        self.s
            .feed(&msg, &mut |r| out.extend_from_slice(r))
            .unwrap();
        out
    }

    /// Walk from the attach root to `path` as `newfid`.
    fn walk(&mut self, newfid: u32, path: &str) -> R {
        let names: Vec<&str> = path.split('/').filter(|s| !s.is_empty()).collect();
        let mut b = B::default().u32(1).u32(newfid).u16(names.len() as u16);
        for n in &names {
            b = b.s(n.as_bytes());
        }
        self.call(P9_TWALK, b)
    }

    /// How many of the names of `path` a walk finds.
    fn found(&mut self, newfid: u32, path: &str) -> u16 {
        let r = self.walk(newfid, path);
        match r.t {
            P9_RWALK => u16::from_le_bytes(r.body[..2].try_into().unwrap()),
            _ => 0,
        }
    }

    fn open(&mut self, fid: u32, flags: u32) -> R {
        self.call(P9_TLOPEN, B::default().u32(fid).u32(flags))
    }

    fn read(&mut self, fid: u32, off: u64, count: u32) -> Vec<u8> {
        let r = self.call(P9_TREAD, B::default().u32(fid).u64(off).u32(count));
        r.ok(P9_RREAD)[4..].to_vec()
    }

    fn clunk(&mut self, fid: u32) {
        self.call(P9_TCLUNK, B::default().u32(fid)).ok(P9_RCLUNK);
    }

    /// mode, uid, gid, size of a getattr.
    fn attr(&mut self, fid: u32) -> (u32, u32, u32, u64) {
        let r = self.call(P9_TGETATTR, B::default().u32(fid).u64(P9_GETATTR_BASIC));
        let b = r.ok(P9_RGETATTR);
        assert_eq!(b.len(), P9_RGETATTR_BODY_LEN);
        let u = |at: usize| u32::from_le_bytes(b[at..at + 4].try_into().unwrap());
        let size = u64::from_le_bytes(b[8 + 13 + 12 + 16..8 + 13 + 12 + 24].try_into().unwrap());
        (u(21), u(25), u(29), size)
    }

    /// The qid a getattr gives.
    fn qid_of(&mut self, fid: u32) -> Qid {
        let r = self.call(P9_TGETATTR, B::default().u32(fid).u64(P9_GETATTR_BASIC));
        r.ok(P9_RGETATTR);
        r.qid(8)
    }

    /// Every name a readdir of the open directory `fid` lists, `count` bytes at a time.
    fn names(&mut self, fid: u32, count: u32) -> Vec<String> {
        let mut out = Vec::new();
        let mut off = 0u64;
        loop {
            let r = self.call(P9_TREADDIR, B::default().u32(fid).u64(off).u32(count));
            let b = r.ok(P9_RREADDIR);
            let n = u32::from_le_bytes(b[..4].try_into().unwrap()) as usize;
            if n == 0 {
                return out;
            }
            let mut p = 4;
            while p < 4 + n {
                let next = u64::from_le_bytes(b[p + 13..p + 21].try_into().unwrap());
                let len = u16::from_le_bytes(b[p + 22..p + 24].try_into().unwrap()) as usize;
                out.push(String::from_utf8(b[p + 24..p + 24 + len].to_vec()).unwrap());
                assert!(next > off, "cookies only grow");
                off = next;
                p += 24 + len;
            }
        }
    }

    fn logged(&self) -> String {
        fs::read_to_string(&self.log).unwrap_or_default()
    }
}

fn share(name: &str, d: &Dir, read_only: bool) -> Share {
    Share {
        name: name.to_string(),
        path: d.0.clone(),
        read_only,
        volume: None,
    }
}

#[test]
fn the_root_lists_what_the_mac_has_and_everything_is_the_attachers() {
    let logs = Dir::new("root-log");
    let mut c = Client::new(vec![], "", &logs);
    assert_eq!(c.attr(1), (S_IFDIR | 0o500, ME, ME, 0));
    c.walk(2, "").ok(P9_RWALK);
    c.open(2, 0).ok(P9_RLOPEN);
    assert_eq!(c.names(2, 8192), ["folders", "keymap", "snarf"]);
    c.walk(3, "folders").ok(P9_RWALK);
    c.open(3, 0).ok(P9_RLOPEN);
    assert!(c.names(3, 8192).is_empty(), "nothing shared: an empty list");
    assert_eq!(c.walk(4, "nothing").errno(), Some(E_NOENT));
    assert!(
        c.logged()
            .contains("chan 7 attach n_uname=1000 uname='' aname=''"),
        "{}",
        c.logged()
    );
}

/// The guest's cache of files goes by them.
#[test]
fn each_file_of_the_root_has_a_qid_of_its_own_wherever_it_is_said() {
    let logs = Dir::new("root-qid-log");
    let mut c = Client::new(vec![], "", &logs);
    let mut seen = vec![c.qid_of(1).path];
    c.walk(2, "").ok(P9_RWALK);
    c.open(2, 0).ok(P9_RLOPEN);
    let list = c.call(P9_TREADDIR, B::default().u32(2).u64(0).u32(8192));
    let mut at = 4;
    for (fid, name) in [(3, "folders"), (4, "keymap"), (5, "snarf")] {
        let path = c.walk(fid, name).qid(2).path;
        let said = [list.qid(at).path, c.qid_of(fid).path, c.open(fid, 0).qid(0).path];
        assert_eq!(said, [path; 3], "{name}: the list's, a getattr's and an open's are the walk's");
        assert!(!seen.contains(&path), "{name} has another's");
        seen.push(path);
        at += P9_QID_LEN + 8 + 1 + 2 + name.len();
    }
}

#[test]
fn a_sync_reaches_an_open_file_and_directory_and_is_recorded() {
    let d = Dir::new("fsync");
    fs::create_dir(d.0.join("sub")).unwrap();
    fs::write(d.0.join("sub/f.txt"), b"synced\n").unwrap();
    let logs = Dir::new("fsync-log");
    let mut c = Client::new(vec![share("work", &d, false)], "", &logs);
    let sync = |c: &mut Client, fid: u32| c.call(P9_TFSYNC, B::default().u32(fid).u32(0));
    c.walk(2, "folders/work/sub/f.txt").ok(P9_RWALK);
    assert_eq!(sync(&mut c, 2).errno(), Some(E_BADF), "an unopened fid");
    c.open(2, 0).ok(P9_RLOPEN);
    sync(&mut c, 2).ok(P9_RFSYNC);
    c.walk(3, "folders/work/sub").ok(P9_RWALK);
    c.open(3, 0).ok(P9_RLOPEN);
    sync(&mut c, 3).ok(P9_RFSYNC);
    let log = c.logged();
    for line in [
        "fsync 'folders/work/sub/f.txt' -> errno 9",
        "fsync 'folders/work/sub/f.txt' -> ok",
        "fsync 'folders/work/sub' -> ok",
    ] {
        assert!(log.contains(line), "no [{line}] in {log}");
    }
}

#[test]
fn one_host_file_has_one_qid_whichever_share_reaches_it() {
    let d = Dir::new("qid-outer");
    fs::create_dir(d.0.join("sub")).unwrap();
    fs::write(d.0.join("sub/f.txt"), b"one file\n").unwrap();
    fs::write(d.0.join("g.txt"), b"another\n").unwrap();
    let logs = Dir::new("qid-log");
    let inner = Share {
        name: "inner".to_string(),
        path: d.0.join("sub"),
        read_only: false,
        volume: None,
    };
    let mut c = Client::new(vec![share("outer", &d, false), inner], "", &logs);
    let via_outer = c.walk(2, "folders/outer/sub/f.txt");
    via_outer.ok(P9_RWALK);
    let via_inner = c.walk(3, "folders/inner/f.txt");
    via_inner.ok(P9_RWALK);
    let other = c.walk(4, "folders/outer/g.txt");
    other.ok(P9_RWALK);
    let (a, b, g) = (
        via_outer.qid(2 + 3 * P9_QID_LEN).path,
        via_inner.qid(2 + 2 * P9_QID_LEN).path,
        other.qid(2 + 2 * P9_QID_LEN).path,
    );
    assert_eq!(a, b, "one host file, one qid path, through either share");
    assert_ne!(a, g, "two host files, two qid paths");
    let dir_outer = c.walk(5, "folders/outer/sub");
    dir_outer.ok(P9_RWALK);
    let dir_inner = c.walk(6, "folders/inner");
    dir_inner.ok(P9_RWALK);
    assert_eq!(
        dir_outer.qid(2 + 2 * P9_QID_LEN).path,
        dir_inner.qid(2 + P9_QID_LEN).path,
        "the inner share's root is the outer share's sub directory"
    );
}

#[test]
fn snarf_reads_the_pasteboard_and_a_clunked_write_sets_it() {
    let logs = Dir::new("snarf-log");
    let mut c = Client::new(vec![], "hello from the mac", &logs);
    c.walk(2, "snarf").ok(P9_RWALK);
    assert_eq!(c.attr(2), (S_IFREG | 0o600, ME, ME, 0), "size 0, mode 0600");
    assert_eq!(c.open(2, 2).errno(), Some(E_ACCES), "O_RDWR");
    c.open(2, 0).ok(P9_RLOPEN);
    assert_eq!(c.read(2, 0, 5), b"hello");
    // Later offsets continue the snapshot, whatever the pasteboard does meanwhile.
    c.pb.set_text(b"changed");
    assert_eq!(c.read(2, 5, 100), b" from the mac");
    c.clunk(2);

    c.walk(3, "snarf").ok(P9_RWALK);
    c.open(3, 1 | 0o1000).ok(P9_RLOPEN);
    c.call(
        P9_TWRITE,
        B::default()
            .u32(3)
            .u64(0)
            .u32(4)
            .bytes(&[b'f', 0xff, b'o', b'o']),
    )
    .ok(P9_RWRITE);
    assert_eq!(
        String::from_utf8(c.pb.text(SNARF_MAX, 0).unwrap()).unwrap(),
        "changed",
        "set only at the clunk"
    );
    c.clunk(3);
    assert_eq!(
        String::from_utf8(c.pb.text(SNARF_MAX, 0).unwrap()).unwrap(),
        "f\u{fffd}oo",
        "invalid UTF-8 becomes U+FFFD"
    );
    assert!(
        c.logged()
            .contains("chan 7 snarf set 6 bytes 'f\u{fffd}oo'"),
        "{}",
        c.logged()
    );

    // A write past 16 MiB answers EFBIG.
    c.walk(4, "snarf").ok(P9_RWALK);
    c.open(4, 1).ok(P9_RLOPEN);
    let chunk = vec![b'x'; 60000];
    let mut off = 0u64;
    let errno = loop {
        let r = c.call(
            P9_TWRITE,
            B::default()
                .u32(4)
                .u64(off)
                .u32(chunk.len() as u32)
                .bytes(&chunk),
        );
        if r.t != P9_RWRITE {
            break r.errno();
        }
        off += chunk.len() as u64;
    };
    assert_eq!(errno, Some(E_FBIG));
    assert!(off as usize <= SNARF_MAX && off as usize + chunk.len() > SNARF_MAX);
    // One byte would have fitted beside what had arrived, and would make a text without its middle.
    let one = B::default().u32(4).u64(off).u32(1).bytes(b"y");
    assert_eq!(c.call(P9_TWRITE, one).errno(), Some(E_FBIG), "nothing more either");
    c.clunk(4);
    assert_eq!(
        String::from_utf8(c.pb.text(SNARF_MAX, 0).unwrap()).unwrap(),
        "f\u{fffd}oo",
        "a part of a text is not set"
    );
}

/// A text that did not find room to its end is not set by whatever ends its fid, and holds no memory
/// until then. The control in the same session: a text that did is set.
#[test]
fn a_text_refused_in_the_middle_leaves_the_pasteboard_alone() {
    for end in ["", "hangup: ", "version: "] {
        let logs = Dir::new(&format!("refused-log-{}", end.trim_end_matches(": ")));
        // The session's three message buffers, and 40 KiB: two writes of 16 KiB and no third.
        let half = (3 * 64 + 40) << 10;
        let mut c = Client::bounded(vec![], "before", &logs, None, (4, 2 * half));
        let write = |fid: u32, at: usize, n: usize, what: u8| {
            let to = B::default().u32(fid).u64(at as u64).u32(n as u32);
            to.bytes(&vec![what; n])
        };
        const PART: usize = 16 << 10;
        c.walk(6, "snarf").ok(P9_RWALK);
        c.open(6, 1 | 0o1000).ok(P9_RLOPEN);
        c.call(P9_TWRITE, write(6, 0, PART, b'x')).ok(P9_RWRITE);
        c.call(P9_TWRITE, write(6, PART, PART, b'x')).ok(P9_RWRITE);
        assert_eq!(c.call(P9_TWRITE, write(6, 2 * PART, PART, b'x')).errno(), Some(E_NOMEM));
        // There is room again, for others: this text has its hole.
        assert_eq!(c.call(P9_TWRITE, write(6, 2 * PART, 1, b'x')).errno(), Some(E_NOMEM));
        assert_eq!(c.pb.text(SNARF_MAX, 0).unwrap(), b"before");
        c.walk(7, "snarf").ok(P9_RWALK);
        c.open(7, 1 | 0o1000).ok(P9_RLOPEN);
        c.call(P9_TWRITE, write(7, 0, PART, b'y')).ok(P9_RWRITE);
        c.call(P9_TWRITE, write(7, PART, PART, b'y')).ok(P9_RWRITE);
        c.clunk(7);
        let whole = vec![b'y'; 2 * PART];
        assert!(c.pb.text(SNARF_MAX, 0).unwrap() == whole, "the control: a whole text is set");

        match end {
            "" => c.clunk(6),
            "hangup: " => c.s.hangup(),
            _ => {
                c.call(P9_TVERSION, B::default().u32(65536).s(b"9P2000.L")).ok(P9_RVERSION);
            }
        }
        assert!(c.pb.text(SNARF_MAX, 0).unwrap() == whole, "{end}it is as it was");
        let log = c.logged();
        assert!(log.contains(&format!("chan 7 {end}snarf not set: a write to it was refused")), "{log}");
        assert_eq!(log.matches("snarf set").count(), 1, "the control's: {log}");
    }
}

/// A pasteboard of this change count.
struct Counted(i64);

impl Pasteboard for Counted {
    fn text(&self, _: usize, _: u64) -> Result<Vec<u8>, u32> {
        Ok(Vec::new())
    }
    fn count(&self) -> i64 {
        self.0
    }
    fn set_text(&self, _: &[u8]) -> bool {
        true
    }
}

#[test]
fn the_version_of_snarf_is_the_pasteboards_change_count() {
    let logs = Dir::new("count-log");
    // What the walk, the open, and a stat before and after that say.
    let said = |c: &mut Client, fid: u32, flags: u32| {
        let walk = c.walk(fid, "snarf");
        assert_eq!(walk.ok(P9_RWALK).len(), 2 + 13);
        let (walk, stat) = (walk.qid(2), c.qid_of(fid));
        let open = c.open(fid, flags);
        open.ok(P9_RLOPEN);
        let all = [walk, stat, open.qid(0), c.qid_of(fid)];
        for q in all {
            assert_eq!((q.kind, q.path), (P9_QTFILE, Q_SNARF));
        }
        all.map(|q| q.version)
    };
    let mut c = Client::new(vec![], "one", &logs);
    assert_eq!(said(&mut c, 2, 0), [1; 4]);
    // A copy on the Mac.
    c.pb.set_text(b"two");
    assert_eq!(c.qid_of(2).version, 2, "of a fid that is open too");
    assert_eq!(said(&mut c, 3, 0), [2; 4]);
    // The guest's own text raises it by one, and when it is set.
    assert_eq!(said(&mut c, 4, 1), [2; 4]);
    let body = B::default().u32(4).u64(0).u32(5).bytes(b"three");
    c.call(P9_TWRITE, body).ok(P9_RWRITE);
    assert_eq!(c.qid_of(4).version, 2);
    c.clunk(4);
    assert_eq!((c.qid_of(2).version, c.read(2, 0, 9)), (3, b"three".to_vec()));
    // Nothing else has it.
    c.walk(5, "folders").ok(P9_RWALK);
    c.walk(6, "keymap").ok(P9_RWALK);
    assert_eq!([1, 5, 6].map(|fid| c.qid_of(fid).version), [0; 3]);
    let layout = c.open(6, 0);
    layout.ok(P9_RLOPEN);
    assert_eq!(layout.qid(0).version, 0);
    let none = Arc::new(MemoryPasteboard::new(""));
    for (count, version) in [(0, 0), (7, 7), ((3 << 32) + 5, 5)] {
        let mut c = Client::over(Arc::new(Counted(count)), none.clone(), vec![], &logs, None, |_| ());
        assert_eq!(said(&mut c, 2, 1), [version; 4], "{count}");
    }
}

#[test]
fn the_folders_do_not_stand_with_the_process_that_says_the_version() {
    let (logs, work) = (Dir::new("hung-log"), Dir::new("hung"));
    fs::write(work.0.join("a.txt"), "in the folder").unwrap();
    let none = Arc::new(MemoryPasteboard::new(""));
    let all = vec![share("work", &work, true)];
    let mut c = Client::over(Arc::new(hung()), none, all, &logs, None, |_| ());
    let begun = Instant::now();
    assert_eq!(c.walk(2, "snarf").qid(2).version, 0);
    let first = begun.elapsed();
    // While that question stands nobody waits for it again.
    let begun = Instant::now();
    for fid in 3..50 {
        assert_eq!(c.walk(fid, "snarf").qid(2).version, 0);
        assert_eq!(c.qid_of(fid).version, 0);
        c.walk(100 + fid, "folders/work/a.txt").ok(P9_RWALK);
    }
    let then = begun.elapsed();
    let limit = Duration::from_secs(5);
    assert!(first < limit && then < limit, "{first:?}, then {then:?}");
}

/// A pasteboard that gives what the test says and when it says it, as macOS does when it asks the
/// person first.
struct Slow {
    asked: AtomicUsize,
    given_up: AtomicUsize,
    say: Mutex<Says>,
    says: Mutex<mpsc::Receiver<Result<Vec<u8>, u32>>>,
}

impl Pasteboard for Slow {
    fn text(&self, _: usize, _: u64) -> Result<Vec<u8>, u32> {
        self.asked.fetch_add(1, Ordering::SeqCst);
        let says = self.says.lock().unwrap();
        says.recv_timeout(Duration::from_secs(20)).unwrap_or(Err(E_IO))
    }
    fn give_up(&self, _: u64) {
        self.given_up.fetch_add(1, Ordering::SeqCst);
        self.say.lock().unwrap().send(Err(E_IO)).unwrap();
    }
    fn set_text(&self, _: &[u8]) -> bool {
        true
    }
}

impl Slow {
    /// Until so many questions have been put.
    fn stands(&self, asked: usize) {
        let begun = std::time::Instant::now();
        while self.asked.load(Ordering::SeqCst) < asked {
            assert!(begun.elapsed().as_secs() < 10, "no question {asked}");
            thread::yield_now();
        }
    }
}

type Says = mpsc::Sender<Result<Vec<u8>, u32>>;

/// A client of a slow pasteboard, with `snarf` open for reading as fid 2.
fn slow(shares: Vec<Share>, logs: &Dir) -> (Client, Arc<Slow>, Says) {
    let (say, says) = mpsc::channel();
    let board = Arc::new(Slow {
        asked: AtomicUsize::new(0),
        given_up: AtomicUsize::new(0),
        say: Mutex::new(say.clone()),
        says: Mutex::new(says),
    });
    let none = Arc::new(MemoryPasteboard::new(""));
    let mut c = Client::over(board.clone(), none, shares, logs, None, |_| ());
    c.walk(2, "snarf").ok(P9_RWALK);
    c.open(2, 0).ok(P9_RLOPEN);
    (c, board, say)
}

fn tread(fid: u32, off: u64, count: u32) -> B {
    B::default().u32(fid).u64(off).u32(count)
}

/// Each reply of `out`: its tag, and an Rread's bytes or an Rlerror's errno.
fn reads(out: &[u8]) -> Vec<(u16, Result<Vec<u8>, u32>)> {
    let (mut at, mut all) = (0, Vec::new());
    while at < out.len() {
        let h = peek_header(&out[at..]).unwrap();
        let r = R {
            t: h.mtype,
            body: out[at + P9_HDR_LEN..at + h.size as usize].to_vec(),
        };
        let what = match r.errno() {
            Some(e) => Err(e),
            None => Ok(r.ok(P9_RREAD)[4..].to_vec()),
        };
        all.push((h.tag, what));
        at += h.size as usize;
    }
    all
}

#[test]
fn while_the_pasteboard_is_asked_the_session_answers_everything_else() {
    let (logs, work) = (Dir::new("slow-log"), Dir::new("slow"));
    fs::write(work.0.join("a.txt"), "in the folder").unwrap();
    let (mut c, board, say) = slow(vec![share("work", &work, true)], &logs);
    assert!(c.send(P9_TREAD, tread(2, 0, 5)).is_empty(), "it waits");
    let first = c.tag;
    assert!(c.send(P9_TREAD, tread(2, 5, 100)).is_empty(), "and so does the next of its text");
    let second = c.tag;
    c.walk(3, "folders/work/a.txt").ok(P9_RWALK);
    c.open(3, 0).ok(P9_RLOPEN);
    assert_eq!(c.read(3, 0, 100), b"in the folder");

    say.send(Ok(b"hello from the mac".to_vec())).unwrap();
    let out = c.answer();
    assert_eq!(
        reads(&out),
        [(first, Ok(b"hello".to_vec())), (second, Ok(b" from the mac".to_vec()))]
    );
    assert_eq!(c.read(2, 6, 4), b"from", "and later offsets have the same text");
    assert_eq!(board.asked.load(Ordering::SeqCst), 1, "one question for all of it");
    assert!(c.send(P9_TREAD, tread(2, 0, 9)).is_empty(), "a read from the beginning asks again");
    assert!(c.send(P9_TREAD, tread(2, 1, 9)).is_empty(), "and nothing more is read of the old text");
    say.send(Ok(b"new".to_vec())).unwrap();
    let texts: Vec<_> = reads(&c.answer()).into_iter().map(|r| r.1).collect();
    assert_eq!(texts, [Ok(b"new".to_vec()), Ok(b"ew".to_vec())]);
    assert_eq!(board.asked.load(Ordering::SeqCst), 2);
}

#[test]
fn a_read_that_waits_is_flushed_and_its_text_kept() {
    let logs = Dir::new("flush-log");
    let (mut c, board, say) = slow(vec![], &logs);
    assert!(c.send(P9_TREAD, tread(2, 0, 5)).is_empty());
    let (gone, _) = (c.tag, c.send(P9_TREAD, tread(2, 1, 2)));
    let stays = c.tag;
    c.call(P9_TFLUSH, B::default().u16(gone)).ok(P9_RFLUSH);
    say.send(Ok(b"late".to_vec())).unwrap();
    let out = c.answer();
    assert_eq!(reads(&out), [(stays, Ok(b"at".to_vec()))], "nothing for the one flushed");
    assert_eq!(c.read(2, 2, 9), b"te");
    assert_eq!(board.asked.load(Ordering::SeqCst), 1);
}

#[test]
fn an_answer_goes_to_the_fid_that_asked_and_to_no_later_one_of_its_number() {
    let logs = Dir::new("later-log");
    let (mut c, _, say) = slow(vec![], &logs);
    assert!(c.send(P9_TREAD, tread(2, 0, 9)).is_empty());
    let old = c.tag;
    c.clunk(2);
    c.walk(2, "snarf").ok(P9_RWALK);
    c.open(2, 0).ok(P9_RLOPEN);
    assert!(c.send(P9_TREAD, tread(2, 0, 9)).is_empty());
    let new = c.tag;
    say.send(Ok(b"one".to_vec())).unwrap();
    say.send(Ok(b"two".to_vec())).unwrap();
    // Both may have asked before the pasteboard was, and then one text is for both.
    let got = [reads(&c.answer()), reads(&c.answer())].concat();
    assert_eq!(got.len(), 2, "{got:?}");
    assert_eq!(got[0], (old, Err(E_BADF)), "the clunked one");
    assert_eq!(got[1].0, new);
    assert!(matches!(&got[1].1, Ok(t) if t == b"one" || t == b"two"), "{got:?}");
}

#[test]
fn a_version_forgets_the_reads_that_wait() {
    let logs = Dir::new("forget-log");
    let (mut c, board, say) = slow(vec![], &logs);
    assert!(c.send(P9_TREAD, tread(2, 0, 9)).is_empty());
    board.stands(1);
    c.call(P9_TVERSION, B::default().u32(65536).s(b"9P2000.L"))
        .ok(P9_RVERSION);
    assert_eq!(board.given_up.load(Ordering::SeqCst), 1);
    c.call(P9_TATTACH, B::default().u32(1).u32(u32::MAX).s(b"").s(b"").u32(1000)).ok(P9_RATTACH);
    c.walk(2, "snarf").ok(P9_RWALK);
    c.open(2, 0).ok(P9_RLOPEN);
    assert!(c.send(P9_TREAD, tread(2, 0, 9)).is_empty());
    let new = c.tag;
    say.send(Ok(b"later".to_vec())).unwrap();
    let a = c.heard();
    assert_eq!(a.ask, 2, "the numbers go on, and the first has no answer");
    assert_eq!(reads(&c.takes(a)), [(new, Ok(b"later".to_vec()))]);
}

#[test]
fn an_answer_that_was_on_its_way_at_a_version_is_nobodys() {
    let logs = Dir::new("way-log");
    let (mut c, _, say) = slow(vec![], &logs);
    assert!(c.send(P9_TREAD, tread(2, 0, 9)).is_empty());
    say.send(Ok(b"late".to_vec())).unwrap();
    let a = c.heard();
    c.call(P9_TVERSION, B::default().u32(65536).s(b"9P2000.L"))
        .ok(P9_RVERSION);
    assert_eq!(c.s.asking, [(1, Text::Snarf)], "it comes yet");
    assert!(c.takes(a).is_empty(), "its tag is another's by now");
    assert!(c.s.asking.is_empty());
}

#[test]
fn a_question_that_no_read_waits_for_is_not_put_and_not_counted() {
    let logs = Dir::new("nobody-log");
    let (mut c, board, say) = slow(vec![], &logs);
    c.walk(3, "snarf").ok(P9_RWALK);
    c.open(3, 0).ok(P9_RLOPEN);
    assert!(c.send(P9_TREAD, tread(2, 0, 9)).is_empty());
    let first = c.tag;
    board.stands(1);
    // Interrupted again and again, as by ^C, while the first question stands.
    for n in 0..3 * ASKS_OWN {
        let fid = 10 + n as u32;
        c.walk(fid, "snarf").ok(P9_RWALK);
        c.open(fid, 0).ok(P9_RLOPEN);
        assert!(c.send(P9_TREAD, tread(fid, 0, 9)).is_empty(), "{n}");
        let tag = c.tag;
        c.call(P9_TFLUSH, B::default().u16(tag)).ok(P9_RFLUSH);
        assert_eq!(c.s.shared.board.askers(), 0);
        if n % 2 == 0 {
            c.clunk(fid);
        }
    }
    assert_eq!(c.s.asking, [(1, Text::Snarf)]);
    assert_eq!(board.given_up.load(Ordering::SeqCst), 0, "that one has a read that waits");
    // Of two reads that wait for one question one is interrupted: it is put.
    assert!(c.send(P9_TREAD, tread(3, 0, 9)).is_empty());
    let gone = c.tag;
    assert!(c.send(P9_TREAD, tread(3, 1, 9)).is_empty());
    let stays = c.tag;
    c.call(P9_TFLUSH, B::default().u16(gone)).ok(P9_RFLUSH);
    say.send(Ok(b"one".to_vec())).unwrap();
    say.send(Ok(b"two".to_vec())).unwrap();
    assert_eq!(reads(&c.answer()), [(first, Ok(b"one".to_vec()))]);
    assert_eq!(reads(&c.answer()), [(stays, Ok(b"wo".to_vec()))]);
    assert_eq!(board.asked.load(Ordering::SeqCst), 2);

    // The only one that stands, interrupted: the next read of the same fid asks again.
    assert!(c.send(P9_TREAD, tread(2, 0, 9)).is_empty());
    let tag = c.tag;
    board.stands(3);
    c.call(P9_TFLUSH, B::default().u16(tag)).ok(P9_RFLUSH);
    assert_eq!(board.given_up.load(Ordering::SeqCst), 1);
    assert!(c.s.asking.is_empty());
    assert!(c.send(P9_TREAD, tread(2, 0, 9)).is_empty());
    say.send(Ok(b"three".to_vec())).unwrap();
    assert_eq!(reads(&c.answer()), [(c.tag, Ok(b"three".to_vec()))]);
}

#[test]
fn a_text_that_is_kept_back_or_too_long_is_an_errno_and_not_an_empty_one() {
    let logs = Dir::new("refused-log");
    let (mut c, _, say) = slow(vec![], &logs);
    for (says, want) in [(Err(E_ACCES), E_ACCES), (Ok(vec![b'x'; SNARF_MAX + 1]), E_FBIG)] {
        say.send(says).unwrap();
        assert_eq!(c.call(P9_TREAD, tread(2, 0, 9)).errno(), Some(want));
    }
    assert!(c.logged().contains("chan 7 snarf read refused: errno 13"), "{}", c.logged());
    say.send(Ok(b"yes".to_vec())).unwrap();
    assert_eq!(c.read(2, 0, 9), b"yes", "and it can be asked again");
    say.send(Ok(vec![b'x'; SNARF_MAX])).unwrap();
    assert_eq!(c.read(2, 0, 9), b"xxxxxxxxx");
}

/// A pasteboard whose text is another one each time.
struct Counts(AtomicUsize);

impl Pasteboard for Counts {
    fn text(&self, _: usize, _: u64) -> Result<Vec<u8>, u32> {
        let n = self.0.fetch_add(1, Ordering::SeqCst);
        Ok(format!("{n:06}{n:06}").into_bytes())
    }
    fn set_text(&self, _: &[u8]) -> bool {
        true
    }
}

#[test]
fn each_fid_that_asks_gets_one_text_and_keeps_it() {
    let logs = Dir::new("own-log");
    let board = Arc::new(Counts(AtomicUsize::new(0)));
    let none = Arc::new(MemoryPasteboard::new(""));
    let mut c = Client::over(board.clone(), none, vec![], &logs, None, |_| ());
    let fids: Vec<u32> = (2..2 + ASKS_OWN as u32).collect();
    for &fid in &fids {
        c.walk(fid, "snarf").ok(P9_RWALK);
        c.open(fid, 0).ok(P9_RLOPEN);
    }
    for _ in 0..20 {
        let mut asked = HashMap::new();
        for &fid in &fids {
            assert!(c.send(P9_TREAD, tread(fid, 0, 6)).is_empty());
            asked.insert(c.tag, fid);
        }
        let refused = c.walk(99, "snarf").t == P9_RWALK && c.open(99, 0).t == P9_RLOPEN;
        assert!(refused && c.send(P9_TREAD, tread(99, 0, 1)).len() == 11, "one question too many");
        c.clunk(99);
        for _ in &fids {
            let got = reads(&c.answer());
            assert_eq!(got.len(), 1, "{got:?}");
            let half = got[0].1.clone().unwrap();
            let fid = asked.remove(&got[0].0).unwrap();
            assert_eq!(c.read(fid, 6, 9), half, "the rest of the same text");
        }
    }
    let n = board.0.load(Ordering::SeqCst);
    assert!(n < 20 * ASKS_OWN, "those who wait are asked for together: {n} questions");
}

#[test]
fn the_reads_that_wait_have_a_bound_and_each_is_answered_once() {
    let logs = Dir::new("wait-log");
    let (mut c, _, say) = slow(vec![], &logs);
    let text: Vec<u8> = (0..1000).map(|i| i as u8).collect();
    for round in 0..2 {
        let first = c.tag + 1;
        for _ in 0..LATER_MAX {
            assert!(c.send(P9_TREAD, tread(2, 0, 1000)).is_empty(), "round {round}");
        }
        assert_eq!(c.call(P9_TREAD, tread(2, 0, 1)).errno(), Some(E_NOMEM), "one too many");
        c.call(P9_TFLUSH, B::default().u16(first)).ok(P9_RFLUSH);
        say.send(Ok(text.clone())).unwrap();
        // More of them than are sent in one piece.
        let got = reads(&c.answer());
        let tags: Vec<u16> = got.iter().map(|r| r.0).collect();
        assert_eq!(tags, (first + 1..first + LATER_MAX as u16).collect::<Vec<_>>());
        assert!(got.iter().all(|r| r.1.as_ref() == Ok(&text)));
    }
}

#[test]
fn a_text_counts_from_the_moment_it_is_handed_over() {
    let logs = Dir::new("bytes-log");
    let board = Arc::new(MemoryPasteboard::new(&"x".repeat(9000)));
    let mut c = Client::over(board.clone(), board, vec![], &logs, None, |shared| {
        shared.bytes = Meter::new(65536, None);
    });
    for fid in 2..6 {
        c.walk(fid, "snarf").ok(P9_RWALK);
        c.open(fid, 0).ok(P9_RLOPEN);
        assert!(c.send(P9_TREAD, tread(fid, 0, 1)).is_empty());
    }
    let last = c.tag;
    // Three texts and the fids are what a session's half of 65,536 bytes has room for.
    let all: Vec<_> = (0..4).map(|_| c.heard()).collect();
    assert_eq!(all.iter().filter(|a| a.text.is_ok()).count(), 3);
    let mut got: Vec<_> = all.into_iter().flat_map(|a| reads(&c.takes(a))).collect();
    got.sort_by_key(|r| r.0);
    assert_eq!(got[3], (last, Err(E_NOMEM)));
    assert!(got[..3].iter().all(|r| r.1 == Ok(b"x".to_vec())));
    c.clunk(2);
    assert_eq!(c.read(5, 0, 1), b"x", "what a fid had is there again");

    // And while the refusal of a clunked fid is being sent.
    c.clunk(3);
    c.clunk(4);
    assert!(c.send(P9_TREAD, tread(5, 0, 1)).is_empty());
    c.clunk(5);
    let (a, bytes, mut seen) = (c.heard(), c.s.bytes.clone(), 0);
    c.s.told(a, &mut |r| {
        assert_eq!(reads(r)[0].1, Err(E_BADF));
        assert!(bytes.take(32768 - 9000).is_none(), "the text is counted yet");
        seen += 1;
    });
    assert_eq!(seen, 1);
    assert!(bytes.take(32768 - 9000).is_some(), "and then it is not");
}

#[test]
fn sessions_that_have_ended_keep_nobody_from_asking() {
    let logs = Dir::new("dead-log");
    let (mut c, board, say) = slow(vec![], &logs);
    assert!(c.send(P9_TREAD, tread(2, 0, 3)).is_empty());
    board.stands(1);
    let shared = c.s.shared.clone();
    for chan in 0..3 * CHANNELS_MAX as u32 {
        let mut s = Session::new(chan, shared.clone(), Arc::new(|_| ()));
        let mut out = Vec::new();
        let mut tag = 0;
        let mut send = |t: u8, body: B| {
            tag += 1;
            let mut m = ((P9_HDR_LEN + body.0.len()) as u32).to_le_bytes().to_vec();
            m.push(t);
            m.extend_from_slice(&u16::to_le_bytes(tag));
            m.extend_from_slice(&body.0);
            s.feed(&m, &mut |r| out.extend_from_slice(r)).unwrap();
        };
        send(P9_TVERSION, B::default().u32(8192).s(b"9P2000.L"));
        send(P9_TATTACH, B::default().u32(1).u32(u32::MAX).s(b"").s(b"").u32(1000));
        send(P9_TWALK, B::default().u32(1).u32(2).u16(1).s(b"snarf"));
        send(P9_TLOPEN, B::default().u32(2).u32(0));
        send(P9_TREAD, tread(2, 0, 1));
        assert_eq!(shared.board.askers(), 1, "{out:?}");
    }
    assert_eq!(shared.board.askers(), 0);
    say.send(Ok(b"one".to_vec())).unwrap();
    assert_eq!(reads(&c.answer())[0].1, Ok(b"one".to_vec()));
}

#[test]
fn a_write_does_not_wait_for_a_question_and_the_next_read_has_it() {
    let (logs, work) = (Dir::new("set-log"), Dir::new("set"));
    fs::write(work.0.join("a.txt"), "in the folder").unwrap();
    let (say, says) = mpsc::channel();
    let board = Arc::new(Holds {
        text: Mutex::new("the mac's".into()),
        asked: AtomicUsize::new(0),
        says: Mutex::new(says),
    });
    let none = Arc::new(MemoryPasteboard::new(""));
    let mut c = Client::over(board.clone(), none, vec![share("work", &work, true)], &logs, None, |_| ());
    for fid in [2, 5] {
        c.walk(fid, "snarf").ok(P9_RWALK);
        c.open(fid, 0).ok(P9_RLOPEN);
    }
    assert!(c.send(P9_TREAD, tread(2, 0, 99)).is_empty());
    while board.asked.load(Ordering::SeqCst) == 0 {
        thread::yield_now();
    }
    for text in ["first", "second"] {
        c.walk(3, "snarf").ok(P9_RWALK);
        c.open(3, 1).ok(P9_RLOPEN);
        c.call(P9_TWRITE, B::default().u32(3).u64(0).u32(text.len() as u32).bytes(text.as_bytes()))
            .ok(P9_RWRITE);
        c.clunk(3);
        assert_eq!(*board.text.lock().unwrap(), text, "set when the clunk is answered");
        let log = c.logged();
        assert!(log.contains(&format!("chan 7 snarf set {} bytes '{text}'", text.len())), "{log}");
    }
    c.walk(4, "folders/work/a.txt").ok(P9_RWALK);
    c.open(4, 0).ok(P9_RLOPEN);
    assert_eq!(c.read(4, 0, 100), b"in the folder");
    assert!(c.send(P9_TREAD, tread(5, 0, 99)).is_empty());
    say.send(()).unwrap();
    say.send(()).unwrap();
    assert_eq!(reads(&c.answer())[0].1, Ok(b"the mac's".to_vec()), "asked before the write");
    assert_eq!(reads(&c.answer())[0].1, Ok(b"second".to_vec()), "and after it");
}

/// A pasteboard that holds a text and gives it when the test says so.
struct Holds {
    text: Mutex<String>,
    asked: AtomicUsize,
    says: Mutex<mpsc::Receiver<()>>,
}

impl Pasteboard for Holds {
    fn text(&self, _: usize, _: u64) -> Result<Vec<u8>, u32> {
        let text = self.text.lock().unwrap().clone().into_bytes();
        self.asked.fetch_add(1, Ordering::SeqCst);
        let _ = self.says.lock().unwrap().recv();
        Ok(text)
    }
    fn set_text(&self, text: &[u8]) -> bool {
        *self.text.lock().unwrap() = String::from_utf8(text.to_vec()).unwrap();
        true
    }
}

/// A pasteboard whose first question does not come back as it should, and that refuses what is set. The
/// second time it says so before.
struct Falls(AtomicUsize, AtomicUsize);

impl Pasteboard for Falls {
    fn text(&self, _: usize, _: u64) -> Result<Vec<u8>, u32> {
        match self.0.fetch_add(1, Ordering::SeqCst) {
            0 => panic!("planted"),
            _ => Ok(b"well".to_vec()),
        }
    }
    fn can_set(&self) -> bool {
        self.1.fetch_add(1, Ordering::SeqCst) == 0
    }
    fn set_text(&self, _: &[u8]) -> bool {
        false
    }
}

#[test]
fn a_question_that_fails_is_answered_and_a_set_that_is_refused_is_an_errno() {
    let logs = Dir::new("falls-log");
    let none = Arc::new(MemoryPasteboard::new(""));
    let board = Arc::new(Falls(AtomicUsize::new(0), AtomicUsize::new(0)));
    let mut c = Client::over(board, none, vec![], &logs, None, |_| ());
    c.walk(2, "snarf").ok(P9_RWALK);
    c.open(2, 0).ok(P9_RLOPEN);
    assert_eq!(c.call(P9_TREAD, tread(2, 0, 9)).errno(), Some(E_IO));
    assert_eq!(c.read(2, 0, 9), b"well");
    c.walk(3, "snarf").ok(P9_RWALK);
    c.open(3, 1).ok(P9_RLOPEN);
    assert!(!c.logged().contains("refused the text"));
    let three = || B::default().u32(3);
    assert_eq!(c.call(P9_TCLUNK, three()).errno(), Some(E_IO));
    assert!(c.logged().contains("chan 7 the pasteboard refused the text"), "{}", c.logged());
    assert_eq!(c.call(P9_TCLUNK, three()).errno(), Some(E_BADF), "the fid is gone all the same");
    // When it is known before, who opens it for writing is told, and who reads is not.
    c.walk(3, "snarf").ok(P9_RWALK);
    assert_eq!(c.open(3, 1).errno(), Some(E_IO));
    c.open(3, 0).ok(P9_RLOPEN);
    assert_eq!(c.read(3, 0, 9), b"well");
}

/// A client with `keymap` open as fid 2, and the text that it reads.
fn with_a_layout(logs: &Dir, text: &str) -> (Client, Arc<Keymap>) {
    let mut c = Client::new(vec![], "", logs);
    let keymap = c.s.shared.keymap.clone();
    keymap.put(text.into());
    c.walk(2, "keymap").ok(P9_RWALK);
    c.open(2, 0).ok(P9_RLOPEN);
    (c, keymap)
}

#[test]
fn a_layout_is_read_at_once_and_then_when_it_is_another() {
    let logs = Dir::new("keymap-log");
    let (mut c, keymap) = with_a_layout(&logs, "the first layout");
    assert_eq!(c.attr(2), (S_IFREG | 0o400, ME, ME, 0));
    assert_eq!(c.read(2, 0, 9), b"the first");
    assert_eq!((c.read(2, 9, 99), c.read(2, 16, 99)), (b" layout".to_vec(), vec![]), "and it has an end");

    // From the beginning again: it waits, and so does the rest of what comes then. The session goes on.
    assert!(c.send(P9_TREAD, tread(2, 0, 3)).is_empty());
    let first = c.tag;
    assert!(c.send(P9_TREAD, tread(2, 3, 99)).is_empty());
    let rest = c.tag;
    keymap.put(b"the first layout".to_vec());
    assert!(c.told.try_recv().is_err(), "the same again is no other");
    c.walk(3, "keymap").ok(P9_RWALK);
    c.open(3, 0).ok(P9_RLOPEN);
    assert_eq!(c.read(3, 0, 99), b"the first layout", "one that has read nothing does not wait");
    keymap.put(b"another".to_vec());
    let out = c.answer();
    assert_eq!(reads(&out), [(first, Ok(b"ano".to_vec())), (rest, Ok(b"ther".to_vec()))]);
    assert_eq!(c.read(3, 4, 99), b"first layout", "whoever is in the middle of one has that");
    assert_eq!(c.read(3, 0, 99), b"another", "and does not wait for what is there already");
    let log = c.logged();
    assert_eq!(log.matches("chan 7 keymap read 16 bytes").count(), 2, "{log}");
    assert_eq!(log.matches("chan 7 keymap read 7 bytes").count(), 2, "{log}");
}

#[test]
fn before_there_is_a_layout_a_read_of_it_waits() {
    let logs = Dir::new("no-keymap-log");
    let mut c = Client::new(vec![], "", &logs);
    c.walk(2, "keymap").ok(P9_RWALK);
    c.open(2, 0).ok(P9_RLOPEN);
    assert!(c.send(P9_TREAD, tread(2, 0, 9)).is_empty());
    let tag = c.tag;
    c.s.shared.keymap.clone().put(b"here".to_vec());
    assert_eq!(reads(&c.answer()), [(tag, Ok(b"here".to_vec()))]);
}

#[test]
fn a_flushed_read_of_a_layout_asks_for_no_more_than_it_did() {
    let logs = Dir::new("keymap-flush-log");
    let (mut c, keymap) = with_a_layout(&logs, "one");
    assert_eq!(c.read(2, 0, 9), b"one");
    assert!(c.send(P9_TREAD, tread(2, 0, 9)).is_empty());
    let old = c.tag;
    assert_eq!(keymap.askers(), 1);
    c.call(P9_TFLUSH, B::default().u16(old)).ok(P9_RFLUSH);
    assert_eq!(keymap.askers(), 0);
    assert_eq!(c.read(2, 1, 9), b"ne", "what it has is there still");
    assert!(c.send(P9_TREAD, tread(2, 0, 9)).is_empty(), "and it waits for another than that");
    let tag = c.tag;
    keymap.put(b"two".to_vec());
    assert_eq!(reads(&c.answer()), [(tag, Ok(b"two".to_vec()))], "the flushed one has no answer");
}

#[test]
fn a_flush_that_crosses_the_answer_loses_no_change() {
    let logs = Dir::new("keymap-cross-log");
    let (mut c, keymap) = with_a_layout(&logs, "one");
    assert_eq!(c.read(2, 0, 9), b"one");
    assert!(c.send(P9_TREAD, tread(2, 0, 9)).is_empty());
    let old = c.tag;
    keymap.put(b"two".to_vec());
    assert_eq!(keymap.askers(), 0, "the answer is on its way");
    c.call(P9_TFLUSH, B::default().u16(old)).ok(P9_RFLUSH);
    assert!(reads(&c.answer()).is_empty(), "and nobody waits for it");
    assert_eq!(c.read(2, 1, 9), b"ne", "the file is as it was");
    assert_eq!(c.read(2, 0, 9), b"two", "so the next read has the change at once");
    assert!(c.send(P9_TREAD, tread(2, 0, 9)).is_empty(), "and the one after it waits");
}

#[test]
fn a_read_that_waits_for_a_layout_ends_with_its_file_and_with_its_session() {
    let logs = Dir::new("keymap-clunk-log");
    let (mut c, keymap) = with_a_layout(&logs, "one");
    assert_eq!(c.read(2, 0, 9), b"one");
    assert!(c.send(P9_TREAD, tread(2, 0, 9)).is_empty());
    let tag = c.tag;
    let clunked = c.send(P9_TCLUNK, B::default().u32(2));
    assert_eq!(peek_header(&clunked).unwrap().mtype, P9_RCLUNK);
    assert_eq!(reads(&c.answer()), [(tag, Err(E_BADF))], "nobody waits for days");
    assert_eq!(keymap.askers(), 0);

    c.walk(2, "keymap").ok(P9_RWALK);
    c.open(2, 0).ok(P9_RLOPEN);
    assert_eq!(c.read(2, 0, 9), b"one");
    assert!(c.send(P9_TREAD, tread(2, 0, 9)).is_empty());
    assert_eq!(keymap.askers(), 1);
    drop(c);
    assert_eq!(keymap.askers(), 0);
}

#[test]
fn those_who_wait_for_a_layout_keep_nobody_from_the_clipboard() {
    let logs = Dir::new("keymap-many-log");
    let (mut c, _keymap) = with_a_layout(&logs, "one");
    let all = 10..10 + ASKS_OWN as u32;
    for fid in all.clone() {
        c.walk(fid, "keymap").ok(P9_RWALK);
        c.open(fid, 0).ok(P9_RLOPEN);
        assert_eq!(c.read(fid, 0, 9), b"one");
    }
    for fid in all {
        assert!(c.send(P9_TREAD, tread(fid, 0, 9)).is_empty());
    }
    let more = c.send(P9_TREAD, tread(2, 0, 9));
    assert_eq!(reads(&more), [(c.tag, Err(E_NOMEM))], "a session has so many");
    c.walk(3, "snarf").ok(P9_RWALK);
    c.open(3, 0).ok(P9_RLOPEN);
    assert_eq!(c.read(3, 0, 9), b"");
}

#[test]
fn a_layout_is_the_macs_to_change() {
    let logs = Dir::new("keymap-write-log");
    let (mut c, _keymap) = with_a_layout(&logs, "one");
    c.walk(3, "keymap").ok(P9_RWALK);
    assert_eq!([1, 2, 3].map(|how| c.open(3, how).errno()), [Some(E_ACCES), Some(E_ACCES), Some(E_INVAL)]);
    let write = B::default().u32(2).u64(0).u32(1).bytes(b"x");
    assert_eq!(c.call(P9_TWRITE, write).errno(), Some(E_BADF));
    let of = |valid: u32| B::default().u32(3).u32(valid).u32(0).u32(ME).u32(ME).u64(0).u64(0).u64(0).u64(0).u64(0);
    for valid in [P9_SETATTR_MODE, P9_SETATTR_SIZE, P9_SETATTR_MTIME] {
        assert_eq!(c.call(P9_TSETATTR, of(valid)).errno(), Some(E_PERM), "{valid}");
    }
    assert_eq!(c.walk(4, "keymap/x").errno(), None, "a walk that ends at it is a short one");
    assert_eq!(c.found(5, "keymap/x"), 1);
}

#[test]
fn many_sessions_read_and_set_the_macs_own_pasteboard() {
    let (own, logs) = (Own::new(), Dir::new("crowd-log"));
    let (board, started) = through(&own);
    assert!(board.set_text(b"0 0"));
    let none = Arc::new(MemoryPasteboard::new(""));
    let first = Client::over(board, none.clone(), vec![], &logs, None, |_| ());
    let shared = first.s.shared.clone();
    thread::scope(|s| {
        for who in 0..6 {
            let (shared, none, log) = (shared.clone(), none.clone(), first.log.clone());
            s.spawn(move || {
                let mut c = Client::of(who, shared, none, log);
                for n in 0..50 {
                    c.walk(2, "snarf").ok(P9_RWALK);
                    c.open(2, (n % 2) as u32).ok(P9_RLOPEN);
                    if n % 2 == 1 {
                        let text = format!("{who} {n}");
                        let body = B::default().u32(2).u64(0).u32(text.len() as u32);
                        c.call(P9_TWRITE, body.bytes(text.as_bytes())).ok(P9_RWRITE);
                    } else {
                        // There is one all the time, but between a clearing and its text.
                        let text = c.read(2, 0, 99);
                        assert!(text.len() >= 3, "{text:?}");
                    }
                    c.clunk(2);
                }
            });
        }
    });
    assert_eq!(started.load(Ordering::SeqCst), 2);
}

#[test]
fn a_hangup_clunks_every_fid_and_a_write_never_clunked_sets_snarf() {
    let logs = Dir::new("hangup-log");
    let mut c = Client::new(vec![], "hello from the mac", &logs);
    for (fid, text) in [(4u32, &b"last"[..]), (3, &b"unsaved"[..])] {
        c.walk(fid, "snarf").ok(P9_RWALK);
        c.open(fid, 1 | 0o1000).ok(P9_RLOPEN);
        c.call(
            P9_TWRITE,
            B::default().u32(fid).u64(0).u32(text.len() as u32).bytes(text),
        )
        .ok(P9_RWRITE);
    }
    c.walk(5, "snarf").ok(P9_RWALK);
    c.open(5, 0).ok(P9_RLOPEN);
    assert_eq!(
        String::from_utf8(c.pb.text(SNARF_MAX, 0).unwrap()).unwrap(),
        "hello from the mac",
        "nothing set before the hangup"
    );
    c.s.hangup();
    assert_eq!(
        String::from_utf8(c.pb.text(SNARF_MAX, 0).unwrap()).unwrap(),
        "last",
        "each write set, lowest fid first"
    );
    let log = c.logged();
    let (a, b, n) = (
        log.find("chan 7 hangup: snarf set 7 bytes 'unsaved'"),
        log.find("chan 7 hangup: snarf set 4 bytes 'last'"),
        log.find("chan 7 hangup: 4 fid(s)"),
    );
    assert!(a.is_some() && b.is_some() && n.is_some() && a < b && b < n, "{log}");
    assert_eq!(log.matches("hangup: snarf set").count(), 2, "a read sets nothing: {log}");
    // Every fid went: the root too, and a second hangup has nothing to clunk.
    assert_eq!(c.call(P9_TWALK, B::default().u32(1).u32(6).u16(0)).errno(), Some(E_BADF));
    c.s.hangup();
    let log = c.logged();
    assert_eq!(log.matches("hangup: snarf set").count(), 2, "{log}");
    assert!(log.ends_with("chan 7 hangup: 0 fid(s)\n"), "{log}");
}

/// A Tversion begins the session again and drops a snarf write never clunked, so the hangup
/// after it has none to set; the control, one step away, is the same session without it.
#[test]
fn a_version_clunks_every_fid_and_its_snarf_write_is_set() {
    for version in [false, true] {
        let logs = Dir::new(if version { "version-hangup-log" } else { "no-version-hangup-log" });
        let mut c = Client::new(vec![], "before", &logs);
        c.walk(4, "snarf").ok(P9_RWALK);
        c.open(4, 1 | 0o1000).ok(P9_RLOPEN);
        c.call(P9_TWRITE, B::default().u32(4).u64(0).u32(5).bytes(b"after")).ok(P9_RWRITE);
        if version {
            c.call(P9_TVERSION, B::default().u32(65536).s(b"9P2000.L")).ok(P9_RVERSION);
            assert_eq!(String::from_utf8(c.pb.text(SNARF_MAX, 0).unwrap()).unwrap(), "after", "set by the Tversion");
        }
        c.s.hangup();
        let log = c.logged();
        assert_eq!(String::from_utf8(c.pb.text(SNARF_MAX, 0).unwrap()).unwrap(), "after", "{log}");
        let set = if version { "chan 7 version: snarf set 5 bytes" } else { "chan 7 hangup: snarf set 5 bytes" };
        assert!(log.contains(set), "{log}");
        assert_eq!(log.matches("snarf set").count(), 1, "set once: {log}");
        let held = if version { "chan 7 hangup: 0 fid(s)" } else { "chan 7 hangup: 2 fid(s)" };
        assert!(log.contains(held), "{log}");
    }
}

impl B {
    fn bytes(mut self, v: &[u8]) -> B {
        self.0.extend_from_slice(v);
        self
    }
}

#[test]
fn a_folder_is_read_and_written_as_the_mac_user_and_reports_the_attacher() {
    let logs = Dir::new("rw-log");
    let d = Dir::new("rw");
    fs::write(d.0.join("a.txt"), b"alpha").unwrap();
    fs::set_permissions(d.0.join("a.txt"), fs::Permissions::from_mode(0o654)).unwrap();
    let mut c = Client::new(vec![share("work", &d, false)], "", &logs);
    c.walk(2, "folders").ok(P9_RWALK);
    c.open(2, 0).ok(P9_RLOPEN);
    assert_eq!(c.names(2, 8192), ["work"]);

    c.walk(3, "folders/work/a.txt").ok(P9_RWALK);
    let (mode, uid, gid, size) = c.attr(3);
    assert_eq!(
        (mode, uid, gid, size),
        (S_IFREG | 0o600, ME, ME, 5),
        "owner bits rw-, group and other none"
    );
    c.open(3, 0).ok(P9_RLOPEN);
    assert_eq!(c.read(3, 1, 100), b"lpha");

    // Create, write, read back on the Mac.
    c.walk(4, "folders/work").ok(P9_RWALK);
    let r = c.call(
        P9_TLCREATE,
        B::default().u32(4).s(b"new").u32(1).u32(0o644).u32(ME),
    );
    assert_eq!(r.ok(P9_RLCREATE).len(), 17);
    c.call(P9_TWRITE, B::default().u32(4).u64(0).u32(3).bytes(b"new"))
        .ok(P9_RWRITE);
    c.clunk(4);
    assert_eq!(fs::read(d.0.join("new")).unwrap(), b"new");
    c.walk(5, "folders/work").ok(P9_RWALK);
    assert_eq!(
        c.call(
            P9_TLCREATE,
            B::default().u32(5).s(b"new").u32(1).u32(0o644).u32(ME)
        )
        .errno(),
        Some(E_EXIST)
    );

    // mkdir, and an rmdir of a directory that is not empty: ENOTEMPTY in Linux's numbering.
    c.call(P9_TMKDIR, B::default().u32(5).s(b"sub").u32(0o755).u32(ME))
        .ok(P9_RMKDIR);
    fs::write(d.0.join("sub/inner"), b"").unwrap();
    assert_eq!(
        c.call(
            P9_TUNLINKAT,
            B::default().u32(5).s(b"sub").u32(P9_UNLINK_AT_REMOVEDIR)
        )
        .errno(),
        Some(E_NOTEMPTY)
    );
    assert_eq!(
        c.call(P9_TUNLINKAT, B::default().u32(5).s(b"sub").u32(0))
            .errno(),
        Some(E_ISDIR)
    );
    fs::remove_file(d.0.join("sub/inner")).unwrap();
    c.call(
        P9_TUNLINKAT,
        B::default().u32(5).s(b"sub").u32(P9_UNLINK_AT_REMOVEDIR),
    )
    .ok(P9_RUNLINKAT);
    assert!(!d.0.join("sub").exists());
    // Each unlink is recorded, refused or not, in order: a move's removal of its source is told
    // apart from a look at it.
    let log = c.logged();
    let at = |line: &str| {
        log.find(line)
            .unwrap_or_else(|| panic!("no [{line}] in {log}"))
    };
    let full = at("unlink 'folders/work/sub' -> errno 39");
    let isdir = at("unlink 'folders/work/sub' -> errno 21");
    let gone = at("unlink 'folders/work/sub' -> ok");
    assert!(full < isdir && isdir < gone, "out of order in {log}");
}

#[test]
fn a_rename_moves_the_file_and_the_fids_below_it_follow() {
    let logs = Dir::new("mv-log");
    let d = Dir::new("mv");
    fs::create_dir_all(d.0.join("old/deep")).unwrap();
    fs::write(d.0.join("old/deep/f"), b"F").unwrap();
    let mut c = Client::new(vec![share("w", &d, false)], "", &logs);
    c.walk(2, "folders/w").ok(P9_RWALK);
    c.walk(3, "folders/w/old/deep/f").ok(P9_RWALK);
    c.call(P9_TRENAMEAT, B::default().u32(2).s(b"old").u32(2).s(b"new"))
        .ok(P9_RRENAMEAT);
    assert!(d.0.join("new/deep/f").exists());
    c.open(3, 0).ok(P9_RLOPEN);
    assert_eq!(
        c.read(3, 0, 10),
        b"F",
        "the fid named old/deep/f and now names new/deep/f"
    );
    // Trename: the fid's own file moves into another directory.
    c.walk(4, "folders/w/new/deep/f").ok(P9_RWALK);
    c.call(P9_TRENAME, B::default().u32(4).u32(2).s(b"top"))
        .ok(P9_RRENAME);
    assert_eq!(fs::read(d.0.join("top")).unwrap(), b"F");
    // A share's root is no file to move.
    assert_eq!(
        c.call(P9_TRENAME, B::default().u32(2).u32(2).s(b"x"))
            .errno(),
        Some(E_BUSY)
    );
    // Each is recorded, refused or not, in order with the walks and syncs.
    let log = c.logged();
    for line in [
        "rename 'folders/w/old' -> 'folders/w/new' -> ok",
        "rename 'folders/w/new/deep/f' -> 'folders/w/top' -> ok",
        "rename 'folders/w' -> 'folders/w/x' -> errno 16",
    ] {
        assert!(log.contains(line), "no [{line}] in {log}");
    }
}

#[test]
fn a_change_that_keeps_the_size_and_the_time_is_a_new_version() {
    let d = Dir::new("vers");
    fs::write(d.0.join("f"), b"one\n").unwrap();
    let logs = Dir::new("vers-log");
    let mut c = Client::new(vec![share("w", &d, false)], "", &logs);
    c.walk(2, "folders/w/f").ok(P9_RWALK);
    let before = c.qid_of(2);
    assert_eq!(
        c.qid_of(2).version,
        before.version,
        "unchanged: the same version"
    );
    let t = fs::metadata(d.0.join("f")).unwrap().modified().unwrap();
    // The same size, and the modification time set back to the nanosecond: only the change time
    // tells.
    fs::write(d.0.join("f"), b"two\n").unwrap();
    fs::File::options()
        .write(true)
        .open(d.0.join("f"))
        .unwrap()
        .set_modified(t)
        .unwrap();
    assert_eq!(fs::metadata(d.0.join("f")).unwrap().modified().unwrap(), t);
    let after = c.qid_of(2);
    assert_eq!(after.path, before.path, "the same file");
    assert_ne!(after.version, before.version, "rewritten: a new version");
}

#[test]
fn a_read_only_folder_answers_erofs_to_every_change() {
    let logs = Dir::new("ro-log");
    let d = Dir::new("ro");
    fs::write(d.0.join("f"), b"x").unwrap();
    fs::set_permissions(d.0.join("f"), fs::Permissions::from_mode(0o644)).unwrap();
    let mut c = Client::new(vec![share("r", &d, true)], "", &logs);
    c.walk(2, "folders/r/f").ok(P9_RWALK);
    assert_eq!(
        c.attr(2).0,
        S_IFREG | 0o400,
        "no write bit in a read-only folder"
    );
    assert_eq!(c.open(2, 1).errno(), Some(E_ROFS));
    assert_eq!(
        c.open(2, 0o1000).errno(),
        Some(E_ROFS),
        "O_TRUNC changes the file too"
    );
    let chmod = B::default()
        .u32(2)
        .u32(P9_SETATTR_MODE)
        .u32(0o600)
        .u32(0)
        .u32(0)
        .u64(0)
        .u64(0)
        .u64(0)
        .u64(0)
        .u64(0);
    assert_eq!(c.call(P9_TSETATTR, chmod).errno(), Some(E_ROFS));
    c.walk(3, "folders/r").ok(P9_RWALK);
    assert_eq!(
        c.call(
            P9_TLCREATE,
            B::default().u32(3).s(b"n").u32(1).u32(0o644).u32(ME)
        )
        .errno(),
        Some(E_ROFS)
    );
    assert_eq!(
        c.call(P9_TMKDIR, B::default().u32(3).s(b"d").u32(0o755).u32(ME))
            .errno(),
        Some(E_ROFS)
    );
    assert_eq!(
        c.call(P9_TUNLINKAT, B::default().u32(3).s(b"f").u32(0))
            .errno(),
        Some(E_ROFS)
    );
    c.open(2, 0).ok(P9_RLOPEN);
    assert_eq!(
        c.read(2, 0, 10),
        b"x",
        "reading is what a read-only folder is for"
    );
}

#[test]
fn a_link_is_served_as_a_link_and_never_walked_through() {
    let logs = Dir::new("ln-log");
    let d = Dir::new("ln");
    let outside = Dir::new("ln-outside");
    fs::write(outside.0.join("secret"), b"s").unwrap();
    symlink(&outside.0, d.0.join("out")).unwrap();
    let mut c = Client::new(vec![share("l", &d, false)], "", &logs);
    let r = c.walk(2, "folders/l/out");
    assert_eq!(r.qid(2 + 2 * P9_QID_LEN).kind, P9_QTSYMLINK);
    let r = c.walk(3, "folders/l/out/secret");
    assert_eq!(
        u16::from_le_bytes(r.ok(P9_RWALK)[..2].try_into().unwrap()),
        3,
        "the walk stops at the link"
    );
    assert_eq!(
        c.open(3, 0).errno(),
        Some(E_BADF),
        "a partial walk makes no fid"
    );
    assert_eq!(c.open(2, 0).errno(), Some(E_LOOP));
    let r = c.call(P9_TREADLINK, B::default().u32(2));
    assert_eq!(
        unpack_str(r.ok(P9_RREADLINK), 0).unwrap().0,
        outside.0.as_os_str().as_encoded_bytes()
    );
    c.walk(4, "folders/l").ok(P9_RWALK);
    c.call(
        P9_TSYMLINK,
        B::default().u32(4).s(b"made").s(b"../anywhere").u32(ME),
    )
    .ok(P9_RSYMLINK);
    assert_eq!(
        fs::read_link(d.0.join("made")).unwrap().to_str(),
        Some("../anywhere")
    );
}

#[test]
fn a_walk_from_a_directory_the_mac_replaced_with_a_link_is_refused_and_recorded() {
    let logs = Dir::new("swap-log");
    let d = Dir::new("swap");
    let outside = Dir::new("swap-outside");
    fs::create_dir(d.0.join("d")).unwrap();
    fs::write(outside.0.join("secret"), b"outside").unwrap();
    let mut c = Client::new(vec![share("l", &d, false)], "", &logs);
    c.walk(2, "folders/l/d").ok(P9_RWALK);
    fs::rename(d.0.join("d"), d.0.join("d-before")).unwrap();
    symlink(&outside.0, d.0.join("d")).unwrap();
    let r = c.call(P9_TWALK, B::default().u32(2).u32(3).u16(1).s(b"secret"));
    assert_eq!(
        r.errno(),
        Some(E_LOOP),
        "the held fid's walk meets the link"
    );
    let log = c.logged();
    assert!(
        log.contains("chan 7 walk '/' ['folders', 'l', 'd'] -> 3 of 3"),
        "{log}"
    );
    assert!(
        log.contains("chan 7 walk 'folders/l/d' ['secret'] -> errno 40"),
        "{log}"
    );
    c.walk(4, "folders/l/d-before").ok(P9_RWALK);
    c.call(P9_TWALK, B::default().u32(4).u32(5).u16(1).s(b"none"));
    c.call(P9_TWALK, B::default().u32(99).u32(6).u16(0));
    let log = c.logged();
    assert!(
        log.contains("chan 7 walk 'folders/l/d-before' ['none'] -> errno 2"),
        "{log}"
    );
    assert!(log.contains("chan 7 walk no fid [] -> errno 9"), "{log}");
}

#[test]
fn ownership_never_changes_and_a_device_is_never_made() {
    let logs = Dir::new("own-log");
    let d = Dir::new("own");
    fs::write(d.0.join("f"), b"").unwrap();
    let mut c = Client::new(vec![share("o", &d, false)], "", &logs);
    c.walk(2, "folders/o/f").ok(P9_RWALK);
    let chown = |uid: u32| {
        B::default()
            .u32(2)
            .u32(P9_SETATTR_UID)
            .u32(0)
            .u32(uid)
            .u32(0)
            .u64(0)
            .u64(0)
            .u64(0)
            .u64(0)
            .u64(0)
    };
    assert_eq!(c.call(P9_TSETATTR, chown(0)).errno(), Some(E_PERM));
    c.call(P9_TSETATTR, chown(ME)).ok(P9_RSETATTR);
    let trunc = B::default()
        .u32(2)
        .u32(P9_SETATTR_SIZE)
        .u32(0)
        .u32(0)
        .u32(0)
        .u64(3)
        .u64(0)
        .u64(0)
        .u64(0)
        .u64(0);
    c.call(P9_TSETATTR, trunc).ok(P9_RSETATTR);
    assert_eq!(fs::metadata(d.0.join("f")).unwrap().len(), 3);
    c.walk(3, "folders/o").ok(P9_RWALK);
    let mknod = B::default()
        .u32(3)
        .s(b"fifo")
        .u32(0o10644)
        .u32(0)
        .u32(0)
        .u32(ME);
    assert_eq!(c.call(P9_TMKNOD, mknod).errno(), Some(E_PERM));
    assert_eq!(
        c.call(P9_TLINK, B::default().u32(3).u32(2).s(b"hard"))
            .errno(),
        Some(E_PERM)
    );
}

#[test]
fn an_operation_this_server_lacks_is_eopnotsupp_and_a_broken_stream_is_an_error() {
    let logs = Dir::new("ops-log");
    let mut c = Client::new(vec![], "", &logs);
    // Txattrwalk, and the kernel's fused walk (POUNCE): the kernel falls back on EOPNOTSUPP.
    assert_eq!(
        c.call(30, B::default().u32(1).u32(9).s(b"user.x")).errno(),
        Some(E_OPNOTSUPP)
    );
    assert_eq!(
        c.call(140, B::default().u32(1).u32(9).u64(0).u16(0))
            .errno(),
        Some(E_OPNOTSUPP)
    );
    assert!(c.logged().contains("chan 7 unanswered T140"));
    assert!(
        c.s.feed(&[3, 0, 0, 0, 100, 0, 0], &mut |_| ()).is_err(),
        "a size below the header"
    );
}

#[test]
fn readdir_continues_from_its_cookie_a_few_entries_at_a_time() {
    let logs = Dir::new("rd-log");
    let d = Dir::new("rd");
    let want: Vec<String> = (0..40).map(|i| format!("entry-{i:02}")).collect();
    for n in &want {
        fs::write(d.0.join(n), b"").unwrap();
    }
    let mut c = Client::new(vec![share("r", &d, false)], "", &logs);
    c.walk(2, "folders/r").ok(P9_RWALK);
    c.open(2, 0).ok(P9_RLOPEN);
    let mut got = c.names(2, 100);
    got.sort();
    assert_eq!(got, want);
}

#[test]
fn a_lock_is_arbitrated_between_owners_and_a_clunk_lets_it_go() {
    let logs = Dir::new("lk-log");
    let d = Dir::new("lk");
    fs::write(d.0.join("db"), b"").unwrap();
    let mut c = Client::new(vec![share("k", &d, false)], "", &logs);
    c.walk(2, "folders/k/db").ok(P9_RWALK);
    c.open(2, 2).ok(P9_RLOPEN);
    c.walk(3, "folders/k/db").ok(P9_RWALK);
    c.open(3, 2).ok(P9_RLOPEN);
    let lock = |fid: u32, kind: u8, pid: u32| {
        B::default()
            .u32(fid)
            .u8(kind)
            .u32(0)
            .u64(0)
            .u64(0)
            .u32(pid)
            .s(b"thylacine")
    };
    assert_eq!(
        c.call(P9_TLOCK, lock(2, P9_LOCK_TYPE_WRLCK, 10))
            .ok(P9_RLOCK),
        [P9_LOCK_SUCCESS]
    );
    assert_eq!(
        c.call(P9_TLOCK, lock(3, P9_LOCK_TYPE_RDLCK, 11))
            .ok(P9_RLOCK),
        [P9_LOCK_BLOCKED]
    );
    let r = c.call(
        P9_TGETLOCK,
        B::default()
            .u32(3)
            .u8(P9_LOCK_TYPE_RDLCK)
            .u64(0)
            .u64(0)
            .u32(11)
            .s(b"thylacine"),
    );
    let b = r.ok(P9_RGETLOCK);
    assert_eq!(
        (b[0], u32::from_le_bytes(b[17..21].try_into().unwrap())),
        (P9_LOCK_TYPE_WRLCK, 10)
    );
    c.clunk(2);
    assert_eq!(
        c.call(P9_TLOCK, lock(3, P9_LOCK_TYPE_RDLCK, 11))
            .ok(P9_RLOCK),
        [P9_LOCK_SUCCESS]
    );
}

#[test]
fn what_is_shared_changes_under_a_session_that_is_open() {
    let logs = Dir::new("now-log");
    let (a, b) = (Dir::new("now-a"), Dir::new("now-b"));
    fs::write(a.0.join("f"), b"of a").unwrap();
    fs::write(b.0.join("f"), b"of b").unwrap();
    let mut c = Client::new(vec![share("a", &a, false)], "", &logs);
    c.walk(2, "folders").ok(P9_RWALK);
    c.open(2, 0).ok(P9_RLOPEN);
    assert_eq!(c.names(2, 8192), ["a"]);
    // One more, for the session that is there and the listing it has open.
    c.shares.add(share("b", &b, false)).unwrap();
    assert_eq!(c.names(2, 8192), ["a", "b"]);
    c.walk(3, "folders/b/f").ok(P9_RWALK);
    c.open(3, 2).ok(P9_RLOPEN);
    assert_eq!(c.read(3, 0, 100), b"of b");
    c.walk(4, "folders/b").ok(P9_RWALK);
    c.walk(5, "folders/a/f").ok(P9_RWALK);
    c.open(5, 0).ok(P9_RLOPEN);

    // Stopped: no name in it and no file that was open is reached, to read, to write or to make.
    assert!(c.shares.stop("b") && !c.shares.stop("b"));
    assert_eq!(c.names(2, 8192), ["a"]);
    // A walk that stops on its way says how many names it found.
    assert_eq!(c.walk(6, "folders/b").ok(P9_RWALK)[..2], [1, 0]);
    let read = B::default().u32(3).u64(0).u32(10);
    assert_eq!(c.call(P9_TREAD, read).errno(), Some(E_STALE));
    let write = B::default().u32(3).u64(0).u32(1).bytes(b"X");
    assert_eq!(c.call(P9_TWRITE, write).errno(), Some(E_STALE));
    let attr = B::default().u32(3).u64(P9_GETATTR_BASIC);
    assert_eq!(c.call(P9_TGETATTR, attr).errno(), Some(E_STALE));
    let mkdir = B::default().u32(4).s(b"d").u32(0o755).u32(0);
    assert_eq!(c.call(P9_TMKDIR, mkdir).errno(), Some(E_STALE));
    assert_eq!(fs::read(b.0.join("f")).unwrap(), b"of b");
    assert!(!b.0.join("d").exists());
    // The other one is as it was, and the fids of the first are given back as ever.
    assert_eq!(c.read(5, 0, 100), b"of a");
    c.clunk(3);
    c.clunk(4);

    // Shared again it is another folder: a fid from before does not come back to life.
    c.walk(4, "folders/a").ok(P9_RWALK);
    assert!(c.shares.set_read_only("a", true));
    assert_eq!(c.names(2, 8192), ["a"]);
    let mkdir = B::default().u32(4).s(b"d").u32(0o755).u32(0);
    assert_eq!(c.call(P9_TMKDIR, mkdir).errno(), Some(E_STALE));
    c.walk(7, "folders/a").ok(P9_RWALK);
    let mkdir = B::default().u32(7).s(b"d").u32(0o755).u32(0);
    assert_eq!(c.call(P9_TMKDIR, mkdir).errno(), Some(E_ROFS));
    // Asked for what it is already, it stays the same one.
    assert!(c.shares.set_read_only("a", true));
    c.walk(8, "folders/a/f").ok(P9_RWALK);
    let read_only: Vec<bool> = c.shares.list().iter().map(|s| s.read_only).collect();
    assert_eq!(read_only, [true]);
}

#[test]
fn a_folder_replaced_is_found_again_and_a_link_in_its_place_is_not_followed() {
    let logs = Dir::new("swap-log");
    let (d, other) = (Dir::new("swap"), Dir::new("swap-other"));
    fs::write(other.0.join("secret"), b"not shared").unwrap();
    let at = Dir(d.0.join("in"));
    fs::create_dir(&at.0).unwrap();
    let mut c = Client::new(vec![share("in", &at, false)], "", &logs);
    // A guest that may write to the folder above puts a link there before anybody has looked.
    let link = |c: &mut Client| {
        fs::rename(&at.0, d.0.join("aside")).unwrap();
        symlink(&other.0, &at.0).unwrap();
        assert!(c.found(2, "folders/in/secret") < 3, "through a link");
        fs::remove_file(&at.0).unwrap();
        fs::rename(d.0.join("aside"), &at.0).unwrap();
    };
    link(&mut c);
    fs::write(at.0.join("f"), b"").unwrap();
    assert_eq!(c.found(3, "folders/in/f"), 3, "the folder is back");
    // And when the share was opened before, and when it is made anew.
    link(&mut c);
    assert!(c.shares.set_read_only("in", true));
    link(&mut c);
    // Another folder at its place is the share from the next walk on, though the first is open.
    assert_eq!(c.found(6, "folders/in/f"), 3);
    fs::rename(&at.0, d.0.join("old")).unwrap();
    fs::create_dir(&at.0).unwrap();
    fs::write(at.0.join("g"), b"").unwrap();
    assert_eq!(c.found(4, "folders/in/g"), 3, "the new one");
    assert_eq!(c.found(5, "folders/in/f"), 2, "and not the old one");
}

#[test]
fn no_share_enters_the_directory_that_is_barred() {
    let logs = Dir::new("bar-log");
    let d = Dir::new("bar");
    let own = d.0.join("app");
    fs::create_dir(&own).unwrap();
    fs::write(own.join("pool.img"), b"").unwrap();
    fs::write(d.0.join("f"), b"").unwrap();
    let all = vec![share("d", &d, false), share("own", &Dir(own.clone()), false)];
    fs::create_dir_all(&own).unwrap();
    fs::write(own.join("pool.img"), b"").unwrap();
    let mut c = Client::bounded(all, "", &logs, Some(&own), (FILES_MAX, BYTES_MAX));
    assert_eq!(c.found(2, "folders/d/f"), 3, "control: what is beside it");
    assert!(c.found(3, "folders/d/app/pool.img") < 4);
    assert!(c.found(4, "folders/own/pool.img") < 3);
    c.walk(5, "folders/d").ok(P9_RWALK);
    let aside = B::default().u32(5).s(b"app").u32(5).s(b"aside");
    assert_eq!(c.call(P9_TRENAMEAT, aside).errno(), Some(E_ACCES));
    assert!(own.join("pool.img").exists());
}

#[test]
fn nothing_that_leads_to_the_barred_directory_is_moved_removed_or_replaced() {
    let logs = Dir::new("lead-log");
    let d = Dir::new("lead");
    // Where macOS has an app keep its things, moved to a larger disk by hand: a link is in its place.
    fs::create_dir_all(d.0.join("Library/Support")).unwrap();
    fs::create_dir_all(d.0.join("big/app")).unwrap();
    fs::create_dir(d.0.join("other")).unwrap();
    let own = d.0.join("Library/Support/app");
    symlink(d.0.join("big/app"), &own).unwrap();
    let mut c = Client::bounded(
        vec![share("d", &d, false)],
        "",
        &logs,
        Some(&own),
        (FILES_MAX, BYTES_MAX),
    );
    c.walk(2, "folders/d").ok(P9_RWALK);
    c.walk(3, "folders/d/Library/Support").ok(P9_RWALK);
    let to = |fid: u32, name: &str| B::default().u32(fid).s(name.as_bytes());
    for (fid, name) in [(2, "Library"), (2, "big"), (3, "app")] {
        let aside = to(fid, name).u32(2).s(b"aside");
        assert_eq!(c.call(P9_TRENAMEAT, aside).errno(), Some(E_ACCES), "{name}");
    }
    let gone = c.call(P9_TUNLINKAT, to(3, "app").u32(0));
    assert_eq!(gone.errno(), Some(E_ACCES), "the link");
    let over = to(2, "other").u32(3).s(b"app");
    assert_eq!(
        c.call(P9_TRENAMEAT, over).errno(),
        Some(E_ACCES),
        "in the link's place"
    );
    // By its fid, as well.
    c.walk(4, "folders/d/Library").ok(P9_RWALK);
    let aside = B::default().u32(4).u32(2).s(b"aside");
    assert_eq!(c.call(P9_TRENAME, aside).errno(), Some(E_ACCES));
    assert!(own.is_symlink() && own.exists());
    // Control: what leads nowhere may.
    c.call(P9_TRENAMEAT, to(2, "other").u32(3).s(b"other"))
        .ok(P9_RRENAMEAT);
}

#[test]
fn a_process_has_its_locks_through_another_fid_of_the_file() {
    let logs = Dir::new("own-locks-log");
    let d = Dir::new("own-locks");
    fs::write(d.0.join("f"), b"old").unwrap();
    let mut c = Client::new(vec![share("d", &d, false)], "", &logs);
    let walk = |from: u32, to: u32| B::default().u32(from).u32(to).u16(0);
    for fid in [2, 3] {
        c.walk(fid, "folders/d/f").ok(P9_RWALK);
        c.open(fid, 2).ok(P9_RLOPEN);
    }
    // Nowhere from an open fid, and not away from what it has open.
    let up = B::default().u32(2).u32(4).u16(1).s(b"..");
    assert_eq!(c.call(P9_TWALK, up).errno(), Some(E_BADF));
    assert_eq!(c.call(P9_TWALK, walk(2, 2)).errno(), Some(E_BADF));
    assert_eq!(c.read(2, 0, 9), b"old");
    c.call(P9_TWALK, walk(2, 4)).ok(P9_RWALK);
    c.call(P9_TWALK, walk(4, 5)).ok(P9_RWALK);
    // On the Mac another file takes the name.
    fs::rename(d.0.join("f"), d.0.join("g")).unwrap();
    fs::write(d.0.join("f"), b"new").unwrap();
    let lock = |fid: u32, who: u32| {
        let b = B::default().u32(fid).u8(P9_LOCK_TYPE_WRLCK).u32(0);
        b.u64(0).u64(0).u32(who).s(b"thylacine")
    };
    let status = |r: R| r.ok(P9_RLOCK)[0];
    assert_eq!(status(c.call(P9_TLOCK, lock(5, 10))), P9_LOCK_SUCCESS);
    assert_eq!(status(c.call(P9_TLOCK, lock(3, 11))), P9_LOCK_BLOCKED);
    c.walk(6, "folders/d/f").ok(P9_RWALK);
    assert_eq!(status(c.call(P9_TLOCK, lock(6, 11))), P9_LOCK_SUCCESS);
    // The locks go with the fid that they came through.
    c.clunk(4);
    assert_eq!(status(c.call(P9_TLOCK, lock(3, 11))), P9_LOCK_BLOCKED);
    c.clunk(5);
    assert_eq!(status(c.call(P9_TLOCK, lock(3, 11))), P9_LOCK_SUCCESS);
    // An owner's name is kept with each lock.
    let named = |n: usize| {
        let b = B::default().u32(6).u8(P9_LOCK_TYPE_RDLCK).u32(0);
        b.u64(9).u64(1).u32(11).s(&vec![b'n'; n])
    };
    assert_eq!(
        c.call(P9_TLOCK, named(CLIENT_MAX + 1)).errno(),
        Some(E_INVAL)
    );
    assert_eq!(status(c.call(P9_TLOCK, named(CLIENT_MAX))), P9_LOCK_BLOCKED);
}

#[test]
fn a_fid_that_opens_a_file_locks_that_file_and_not_what_it_was_made_from() {
    let logs = Dir::new("made-from-log");
    let d = Dir::new("made-from");
    fs::write(d.0.join("f"), b"old").unwrap();
    let mut c = Client::new(vec![share("d", &d, false)], "", &logs);
    let clone = |from: u32, to: u32| B::default().u32(from).u32(to).u16(0);
    let lock = |fid: u32, who: u32| {
        let b = B::default().u32(fid).u8(P9_LOCK_TYPE_WRLCK).u32(0);
        b.u64(0).u64(0).u32(who).s(b"thylacine")
    };
    // Two files made in one directory, each through a fid of it that was open.
    c.walk(2, "folders/d").ok(P9_RWALK);
    c.open(2, 0).ok(P9_RLOPEN);
    for (fid, name) in [(3, "one"), (4, "two")] {
        c.call(P9_TWALK, clone(2, fid)).ok(P9_RWALK);
        let make = B::default().u32(fid).s(name.as_bytes());
        c.call(P9_TLCREATE, make.u32(2).u32(0o600).u32(0))
            .ok(P9_RLCREATE);
        assert_eq!(
            c.call(P9_TLOCK, lock(fid, fid)).ok(P9_RLOCK)[0],
            P9_LOCK_SUCCESS
        );
    }
    // And one that is opened after another file took its name.
    c.walk(5, "folders/d/f").ok(P9_RWALK);
    c.open(5, 2).ok(P9_RLOPEN);
    c.call(P9_TWALK, clone(5, 6)).ok(P9_RWALK);
    fs::rename(d.0.join("f"), d.0.join("g")).unwrap();
    fs::write(d.0.join("f"), b"new").unwrap();
    c.open(6, 2).ok(P9_RLOPEN);
    assert_eq!(c.read(6, 0, 9), b"new");
    for fid in [5, 6] {
        assert_eq!(
            c.call(P9_TLOCK, lock(fid, fid)).ok(P9_RLOCK)[0],
            P9_LOCK_SUCCESS
        );
    }
}

#[test]
fn the_paths_that_fids_name_are_counted() {
    let logs = Dir::new("paths-log");
    let d = Dir::new("paths");
    let long = "n".repeat(200);
    fs::create_dir_all(d.0.join("a").join(&long).join("in")).unwrap();
    fs::create_dir_all(d.0.join("deep").join(&long).join(&long)).unwrap();
    fs::write(d.0.join("a/f"), b"").unwrap();
    // A name costs 48 and its bytes: a session's half is eight fids and 2000.
    let half = 8 * FID_COST + 2000;
    let mut c = Client::bounded(
        vec![share("d", &d, false)],
        "",
        &logs,
        None,
        (FILES_MAX, 2 * half),
    );
    let far = format!("folders/d/a/{long}/in");
    c.walk(16, "folders/d").ok(P9_RWALK);
    c.walk(17, "folders/d/a").ok(P9_RWALK);
    for fid in 10..15 {
        c.walk(fid, &far).ok(P9_RWALK); // 49 + 248 + 50 each
    }
    assert_eq!(c.walk(15, &far).errno(), Some(E_NOMEM));
    // A name more, and one that all of them get longer by.
    let create = |name: &[u8]| B::default().u32(17).s(name).u32(2).u32(0o600).u32(ME);
    assert_eq!(
        c.call(P9_TLCREATE, create(&[b'c'; 200])).errno(),
        Some(E_NOMEM)
    );
    assert!(
        !d.0.join("a").join("c".repeat(200)).exists(),
        "refused and made"
    );
    let deeper = |c: &mut Client| {
        c.walk(18, &format!("folders/d/deep/{long}")).errno();
        c.call(
            P9_TRENAMEAT,
            B::default().u32(16).s(b"a").u32(16).s(long.as_bytes()),
        )
    };
    assert_eq!(deeper(&mut c).errno(), Some(E_NOMEM));
    assert!(d.0.join("a/f").exists(), "refused and moved");
    for fid in 11..15 {
        c.clunk(fid);
    }
    deeper(&mut c).ok(P9_RRENAMEAT);
    let moved = d.0.join(&long);
    assert!(moved.join("f").exists());
    // The fids follow, at their new price: it is given back whole.
    let attr = |fid: u32| B::default().u32(fid).u64(P9_GETATTR_BASIC);
    c.call(P9_TGETATTR, attr(10)).ok(P9_RGETATTR);
    let held = 5 * FID_COST + (248 + 248 + 50) + 248 + (52 + 248); // the root, 16, 10, 17 and 18
    assert!(c.s.bytes.take(half - held).is_some());
    assert!(c.s.bytes.take(half - held + 1).is_none(), "the old price");
    for fid in [1, 10, 16, 17, 18] {
        c.clunk(fid);
    }
    assert!(c.s.bytes.take(half).is_some(), "all of it is free again");
}

#[test]
fn fids_that_name_nothing_long_are_counted_too() {
    let logs = Dir::new("fids-log");
    let mut c = Client::bounded(vec![], "", &logs, None, (FILES_MAX, 20 * FID_COST));
    // The root is one of a session's ten.
    let clone = |fid: u32| B::default().u32(1).u32(fid).u16(0);
    for fid in 2..11 {
        c.call(P9_TWALK, clone(fid)).ok(P9_RWALK);
    }
    assert_eq!(c.call(P9_TWALK, clone(11)).errno(), Some(E_NOMEM));
    assert_eq!(c.walk(11, "snarf").errno(), Some(E_NOMEM));
    let attach = B::default().u32(11).u32(P9_NOFID).s(b"").s(b"").u32(ME);
    assert_eq!(c.call(P9_TATTACH, attach).errno(), Some(E_NOMEM));
    c.clunk(5);
    c.walk(11, "snarf").ok(P9_RWALK);
}

#[test]
fn a_session_has_the_buffers_there_is_room_for() {
    let logs = Dir::new("msize-log");
    let mut c = Client::bounded(vec![], "", &logs, None, (FILES_MAX, 6 * 65536 + 4096));
    let mut agreed = |msize: u32| {
        let r = c.call(P9_TVERSION, B::default().u32(msize).s(b"9P2000.L"));
        let got = u32::from_le_bytes(r.ok(P9_RVERSION)[..4].try_into().unwrap());
        assert!(
            c.s.reply.capacity() >= got as usize
                && c.s.reply.capacity() < 2 * got.max(MSIZE_FIRST) as usize
        );
        got
    };
    // A request of 64 KiB, its reply, and the replies on their way are what this one may have.
    assert_eq!(agreed(65536), 65536);
    assert_eq!(agreed(1 << 20), MSIZE_FIRST);
    assert_eq!(agreed(65536), 65536, "what it had is given back");
    assert_eq!(agreed(MSIZE_MIN), MSIZE_MIN);
    assert!(c.s.bytes.take(3 * 65536).is_some());
}

#[test]
fn the_buffer_for_requests_goes_with_the_room_for_it() {
    let logs = Dir::new("shrink-log");
    let mut c = Client::new(vec![], "", &logs);
    let version = |msize: u32| B::default().u32(msize).s(b"9P2000.L");
    c.call(P9_TVERSION, version(1 << 20)).ok(P9_RVERSION);
    // One request of 1 MiB in the pieces that frames bring it in: to a fid that is none.
    let mut ask = (1u32 << 20).to_le_bytes().to_vec();
    ask.push(P9_TWRITE);
    ask.resize(1 << 20, 0);
    let mut grew = 0;
    for piece in ask.chunks(65527) {
        c.s.feed(piece, &mut |_| {}).unwrap();
        grew = grew.max(c.s.buf.capacity());
        assert!(c.s.buf.capacity() <= 2 << 20);
    }
    assert!(grew >= (1 << 20) - 65527, "control: {grew}");
    c.call(P9_TVERSION, version(MSIZE_MIN)).ok(P9_RVERSION);
    assert!(c.s.room.is_none() && c.s.buf.capacity() <= MSIZE_FIRST as usize);
}

#[test]
fn what_is_asked_for_at_once_is_not_held_at_once() {
    let logs = Dir::new("batch-log");
    let d = Dir::new("batch");
    fs::write(d.0.join("f"), vec![7u8; 60000]).unwrap();
    let mut c = Client::new(vec![share("d", &d, false)], "", &logs);
    c.walk(2, "folders/d/f").ok(P9_RWALK);
    c.open(2, 0).ok(P9_RLOPEN);
    let mut asks = Vec::new();
    for tag in 0..200u16 {
        asks.extend_from_slice(&23u32.to_le_bytes());
        asks.push(P9_TREAD);
        asks.extend_from_slice(&tag.to_le_bytes());
        asks.extend_from_slice(&B::default().u32(2).u64(0).u32(60000).0);
    }
    let (mut most, mut all) = (0, 0);
    let mut sent = |r: &[u8]| {
        most = most.max(r.len());
        all += r.len();
    };
    c.s.feed(&asks, &mut sent).unwrap();
    assert_eq!(all, 200 * (60000 + IOHDR));
    assert!(most <= REPLIES + 65536, "{most} bytes were held");
}

#[test]
fn what_a_session_has_open_is_bounded_and_given_back() {
    let logs = Dir::new("many-log");
    let d = Dir::new("many-open");
    fs::write(d.0.join("f"), b"").unwrap();
    // The session's half of the bytes: its three message buffers, and 40 KiB for fids and texts.
    let half = (3 * 64 + 40) << 10;
    let mut c = Client::bounded(vec![share("d", &d, false)], "", &logs, None, (4, 2 * half));
    for fid in 2..5 {
        c.walk(fid, "folders/d/f").ok(P9_RWALK);
    }
    // Half of the line's four are this session's.
    c.open(2, 0).ok(P9_RLOPEN);
    c.open(3, 0).ok(P9_RLOPEN);
    assert_eq!(c.open(4, 0).errno(), Some(E_NFILE));
    c.clunk(2);
    c.open(4, 0).ok(P9_RLOPEN);

    // What is written to snarf waits for the clunk in memory: two times 16 KiB fit, a third does not.
    c.walk(6, "snarf").ok(P9_RWALK);
    c.open(6, 1).ok(P9_RLOPEN);
    let write = |at: u64| {
        let chunk = [b'x'; 16 << 10];
        let to = B::default().u32(6).u64(at).u32(chunk.len() as u32);
        to.bytes(&chunk)
    };
    c.call(P9_TWRITE, write(0)).ok(P9_RWRITE);
    c.call(P9_TWRITE, write(16 << 10)).ok(P9_RWRITE);
    assert_eq!(c.call(P9_TWRITE, write(32 << 10)).errno(), Some(E_NOMEM));
    c.clunk(6);
    c.walk(6, "snarf").ok(P9_RWALK);
    c.open(6, 1).ok(P9_RLOPEN);
    c.call(P9_TWRITE, write(0)).ok(P9_RWRITE);
}

/// Has this process the file at `path` open?
fn is_open(path: &Path) -> bool {
    use std::os::unix::ffi::OsStrExt;
    (0..1024).any(|fd| {
        let mut at = [0u8; libc::PATH_MAX as usize];
        // SAFETY: a buffer of PATH_MAX bytes, and a number that is no descriptor is EBADF.
        let rc = unsafe { libc::fcntl(fd, libc::F_GETPATH, at.as_mut_ptr()) };
        let end = at.iter().position(|b| *b == 0).unwrap_or(0);
        rc == 0 && &at[..end] == path.as_os_str().as_bytes()
    })
}

#[test]
fn a_share_that_is_stopped_lets_go_of_its_files_and_locks() {
    let logs = Dir::new("let-log");
    let d = Dir::new("let");
    let db = d.0.join("db");
    fs::write(&db, b"").unwrap();
    let mut c = Client::new(vec![share("k", &d, false)], "", &logs);
    let lock = |fid: u32, pid: u32| {
        let kind = B::default().u32(fid).u8(P9_LOCK_TYPE_WRLCK).u32(0);
        kind.u64(0).u64(0).u32(pid).s(b"thylacine")
    };
    c.walk(2, "folders/k/db").ok(P9_RWALK);
    c.open(2, 2).ok(P9_RLOPEN);
    assert_eq!(c.call(P9_TLOCK, lock(2, 10)).ok(P9_RLOCK), [P9_LOCK_SUCCESS]);
    assert!(is_open(&db), "control");
    // The guest gives nothing back.
    assert!(c.shares.stop("k"));
    let closed = (0..200).any(|_| {
        thread::sleep(std::time::Duration::from_millis(10));
        !is_open(&db)
    });
    assert!(closed, "still open two seconds after the share was stopped");
    c.shares.add(share("k", &d, false)).unwrap();
    c.walk(3, "folders/k/db").ok(P9_RWALK);
    c.open(3, 2).ok(P9_RLOPEN);
    assert_eq!(c.call(P9_TLOCK, lock(3, 11)).ok(P9_RLOCK), [P9_LOCK_SUCCESS]);
}

#[test]
fn a_share_too_many_and_a_name_twice_are_refused() {
    let d = Dir::new("many");
    let all = Shares::new(vec![share("s", &d, false)], None).unwrap();
    let twice = all.add(share("s", &d, true)).unwrap_err();
    assert!(twice.contains("named 's'"), "{twice}");
    for i in 1..MAX_SHARES {
        all.add(share(&format!("s{i}"), &d, false)).unwrap();
    }
    assert!(all.add(share("more", &d, false)).is_err());
    // One that is stopped makes room, and gives its name back.
    assert!(all.stop("s"));
    all.add(share("s", &d, false)).unwrap();
}
