// What a machine says while it runs, kept: the guest's console, and QEMU's own words. Each comes over a
// descriptor and goes to a file under a bound: a guest can write to its console without end, and the
// Mac's disk is not the guest's to fill. The last of it is kept in memory for the window to show.
use std::fs::{File, OpenOptions, TryLockError};
use std::io::{ErrorKind, Read, Write};
use std::os::unix::fs::OpenOptionsExt;
use std::path::{Path, PathBuf};
use std::sync::{Arc, Condvar, Mutex};
use std::time::{Duration, Instant};

/// A file that reaches this is set aside as `<name>.old`, over the one set aside before it.
const FILE_MAX: u64 = 4 << 20;
/// What is kept in memory.
const TAIL_MAX: usize = 8 << 10;
/// Words older than this say nothing of an end that comes now.
const RECENT: Duration = Duration::from_secs(30);
/// More apps than this do not run on one Mac.
const APPS: u32 = 99;

/// The logs of one app, in a directory it may share with others that run: the first has the plain
/// names, the second `<name>-2.log`, and so on. Each holds a lock on its own for as long as it is
/// there, so that none takes a file away that another one writes.
pub struct Logs {
    dir: PathBuf,
    mark: String,
    _lock: Option<File>,
}

impl Logs {
    /// No machine waits for this: a directory that cannot be had is said when there is something to
    /// write in it.
    pub fn open(dir: &Path) -> Logs {
        std::fs::create_dir_all(dir).ok();
        for n in 1..=APPS {
            let mark = match n {
                1 => String::new(),
                n => format!("-{n}"),
            };
            let of = dir.join(format!(".lock{mark}"));
            let (mark, lock) = match locked(&of) {
                Ok(lock) => (mark, Some(lock)),
                // Another app's, or another user's: one that was run by root leaves some.
                Err(TryLockError::WouldBlock) => continue,
                Err(TryLockError::Error(e)) if e.kind() == ErrorKind::PermissionDenied => continue,
                // There are no locks on this file system.
                Err(TryLockError::Error(_)) => break,
            };
            return Logs {
                dir: dir.to_path_buf(),
                mark,
                _lock: lock,
            };
        }
        Logs {
            dir: dir.to_path_buf(),
            mark: String::new(),
            _lock: None,
        }
    }

    pub fn path(&self, name: &str) -> PathBuf {
        self.dir.join(format!("{name}{}.log", self.mark))
    }
}

fn locked(path: &Path) -> Result<File, TryLockError> {
    let lock = OpenOptions::new()
        .write(true)
        .create(true)
        .truncate(false)
        .mode(0o600)
        .open(path)
        .map_err(TryLockError::Error)?;
    lock.try_lock()?;
    Ok(lock)
}

#[derive(Default)]
struct Last {
    bytes: Vec<u8>,
    all: u64,            // how many came, with those that are not held any more
    at: Option<Instant>, // when the last of them came
    ended: bool,         // nothing more comes
}

pub struct Record {
    last: Arc<(Mutex<Last>, Condvar)>,
    kept: Arc<Mutex<Kept>>,
}

enum To {
    /// The machine is not up yet. The last of what is said, in memory.
    Memory(Vec<u8>),
    /// This run's own file, made when there is something to write in it.
    File(Option<File>, u64),
}

struct Kept {
    of: String,
    path: PathBuf,
    max: u64,
    to: To,
    lost: bool, // the last write failed, and that was said
}

impl Kept {
    // A file of this run's own. The one that is there is set aside, but for an empty one: that says
    // nothing, and would take the place of one that does. What is there is not followed: it may be a
    // link, and one that leads nowhere is there too.
    fn fresh(&self) -> std::io::Result<File> {
        match std::fs::symlink_metadata(&self.path) {
            Ok(there) if there.is_file() && there.len() == 0 => std::fs::remove_file(&self.path)?,
            Ok(_) => std::fs::rename(&self.path, self.path.with_extension("log.old"))?,
            Err(e) if e.kind() == ErrorKind::NotFound => {}
            Err(e) => return Err(e),
        }
        // What a guest says on its console is its owner's business alone.
        OpenOptions::new()
            .write(true)
            .create_new(true)
            .mode(0o600)
            .open(&self.path)
    }

    fn write(&mut self, bytes: &[u8]) -> std::io::Result<()> {
        let more = bytes.len() as u64;
        let full = |len: u64| len + more > self.max && len > 0;
        let (file, len) = match &mut self.to {
            To::Memory(held) => {
                held.extend_from_slice(bytes);
                let over = held.len().saturating_sub(TAIL_MAX);
                held.drain(..over);
                return Ok(());
            }
            To::File(Some(file), len) if !full(*len) => (file, len),
            To::File(..) => {
                self.to = To::File(Some(self.fresh()?), 0);
                return self.write(bytes);
            }
        };
        *len += more;
        file.write_all(bytes)
    }

    // The words of a machine that did not come up go after the last one's, in its file: they are few,
    // and what that one ended with may be why it is started again.
    fn add_to_last(&self, bytes: &[u8]) -> std::io::Result<()> {
        let room = std::fs::symlink_metadata(&self.path)
            .is_ok_and(|t| t.is_file() && t.len() + bytes.len() as u64 <= self.max);
        let mut file = match room {
            true => OpenOptions::new()
                .append(true)
                .custom_flags(libc::O_NOFOLLOW)
                .open(&self.path)?,
            false => self.fresh()?,
        };
        file.write_all(bytes)
    }

    // What cannot be kept is said once, and the next is tried: a full disk may have room again.
    fn told(&mut self, done: std::io::Result<()>) {
        if let (Err(e), false) = (&done, self.lost) {
            let (of, path) = (&self.of, self.path.display());
            eprintln!("thylacine-mac: some of the {of} is not kept: {path}: {e}");
        }
        self.lost = done.is_err();
    }

    fn take(&mut self, bytes: &[u8]) {
        let done = self.write(bytes);
        self.told(done);
    }

    fn came_up(&mut self) {
        if let To::Memory(held) = &mut self.to {
            let held = std::mem::take(held);
            self.to = To::File(None, 0);
            if !held.is_empty() {
                self.take(&held);
            }
        }
    }

    fn never_came_up(&mut self) {
        if let To::Memory(held) = &mut self.to {
            let held = std::mem::take(held);
            if !held.is_empty() {
                let done = self.add_to_last(&held);
                self.told(done);
            }
        }
    }
}

impl Record {
    /// Keep what comes from `source` in `path`, on a thread of its own, until its other end closes.
    /// The source is read on whatever becomes of the file: QEMU waits for the reader of a guest's
    /// console. `hears` is told all of it on that thread, as it comes.
    pub fn keep(
        name: &str,
        source: impl Read + Send + 'static,
        path: &Path,
        hears: impl FnMut(&[u8]) + Send + 'static,
    ) -> std::io::Result<Record> {
        Record::keep_under(name, source, path, FILE_MAX, hears)
    }

    fn keep_under(
        name: &str,
        mut source: impl Read + Send + 'static,
        path: &Path,
        max: u64,
        mut hears: impl FnMut(&[u8]) + Send + 'static,
    ) -> std::io::Result<Record> {
        let last: Arc<(Mutex<Last>, Condvar)> = Arc::default();
        let kept = Arc::new(Mutex::new(Kept {
            of: name.to_string(),
            path: path.to_path_buf(),
            max,
            to: To::Memory(Vec::new()),
            lost: false,
        }));
        let (heard, keeps) = (last.clone(), kept.clone());
        std::thread::Builder::new()
            .name(name.into())
            .spawn(move || {
                let mut buf = [0u8; 4096];
                loop {
                    let n = match source.read(&mut buf) {
                        Ok(0) => break,
                        Ok(n) => n,
                        Err(e) if e.kind() == ErrorKind::Interrupted => continue,
                        Err(_) => break,
                    };
                    {
                        let mut last = heard.0.lock().unwrap();
                        last.at = Some(Instant::now());
                        last.all += n as u64;
                        let tail = &mut last.bytes;
                        tail.extend_from_slice(&buf[..n]);
                        let over = tail.len().saturating_sub(TAIL_MAX);
                        tail.drain(..over);
                    }
                    keeps.lock().unwrap().take(&buf[..n]);
                    hears(&buf[..n]);
                }
                keeps.lock().unwrap().never_came_up();
                heard.0.lock().unwrap().ended = true;
                heard.1.notify_all();
            })?;
        Ok(Record { last, kept })
    }

    /// The machine is there: what it said and says is this run's, in a file of its own.
    pub fn came_up(&self) {
        self.kept.lock().unwrap().came_up();
    }

    /// The last line said that is not blank, by a source that has ended or is about to: its end is
    /// waited for, for at most `limit`. None if it was said long before.
    pub fn last_words(&self, limit: Duration) -> Option<String> {
        self.last_line(limit, RECENT)
    }

    /// How far it has come, for `since`.
    pub fn now(&self) -> u64 {
        self.last.0.lock().unwrap().all
    }

    /// What was said after that, as far as it is held.
    pub fn since(&self, mark: u64) -> String {
        let last = self.last.0.lock().unwrap();
        let new = last.all.saturating_sub(mark).min(last.bytes.len() as u64) as usize;
        String::from_utf8_lossy(&last.bytes[last.bytes.len() - new..]).into_owned()
    }

    fn last_line(&self, limit: Duration, recent: Duration) -> Option<String> {
        let (last, ended) = &*self.last;
        let last = ended
            .wait_timeout_while(last.lock().unwrap(), limit, |l| !l.ended)
            .unwrap()
            .0;
        if last.at.is_none_or(|at| at.elapsed() > recent) {
            return None;
        }
        String::from_utf8_lossy(&last.bytes)
            .lines()
            .map(str::trim)
            .rfind(|l| !l.is_empty())
            .map(String::from)
    }
}

// One that goes before the machine came up has no more to wait for. The thread ends with its source.
impl Drop for Record {
    fn drop(&mut self) {
        self.kept.lock().unwrap().never_came_up();
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::os::unix::net::UnixStream;

    struct Dir(PathBuf);
    impl Dir {
        fn new(name: &str) -> Dir {
            let d = std::env::temp_dir()
                .join(format!("thylacine-record-{name}-{}", std::process::id()));
            std::fs::create_dir(&d).unwrap();
            Dir(d)
        }
    }
    impl Drop for Dir {
        fn drop(&mut self) {
            for f in ["a.log", "a.log.old", ".lock", ".lock-2"] {
                std::fs::remove_file(self.0.join(f)).ok();
            }
            std::fs::remove_dir(&self.0).ok();
        }
    }

    // A wait that is cut short by what it waits for.
    const LONG: Duration = Duration::from_secs(30);

    fn until(what: &str, mut done: impl FnMut() -> bool) {
        let end = Instant::now() + Duration::from_secs(5);
        while !done() {
            assert!(Instant::now() < end, "{what}");
            std::thread::sleep(Duration::from_millis(5));
        }
    }

    #[test]
    fn a_flood_leaves_two_files_under_the_bound_and_the_reader_running() {
        let d = Dir::new("flood");
        let path = d.0.join("a.log");
        let (mut said, heard) = UnixStream::pair().unwrap();
        let r = Record::keep_under("test", heard, &path, 10_000, |_| ()).unwrap();
        r.came_up();
        for i in 0..5000 {
            writeln!(said, "line {i:06}").unwrap();
        }
        writeln!(said, "the end\n\n").unwrap();
        drop(said);
        assert_eq!(r.last_words(LONG).as_deref(), Some("the end"));
        let size = |p: &Path| std::fs::metadata(p).unwrap().len();
        until("the file has the end", || {
            std::fs::read_to_string(&path).unwrap().contains("the end")
        });
        assert!(size(&path) <= 10_000);
        let old = path.with_extension("log.old");
        assert!(size(&old) <= 10_000 && size(&old) > 5_000);
    }

    #[test]
    fn a_run_sets_the_last_runs_file_aside() {
        let d = Dir::new("aside");
        let path = d.0.join("a.log");
        for run in ["first", "second"] {
            let (mut said, heard) = UnixStream::pair().unwrap();
            let r = Record::keep_under("test", heard, &path, 10_000, |_| ()).unwrap();
            writeln!(said, "{run}").unwrap();
            r.came_up();
            until("the file", || {
                std::fs::read_to_string(&path).is_ok_and(|s| s == format!("{run}\n"))
            });
            // One that is still there is not waited for past the limit.
            let now = Duration::ZERO;
            until(run, || r.last_words(now).as_deref() == Some(run));
        }
        let old = std::fs::read_to_string(path.with_extension("log.old")).unwrap();
        assert_eq!(old, "first\n");
    }

    #[test]
    fn what_is_said_after_a_file_could_not_be_written_is_kept_again() {
        use std::os::unix::fs::PermissionsExt;
        let d = Dir::new("room");
        let path = d.0.join("a.log");
        let may =
            |mode| std::fs::set_permissions(&d.0, std::fs::Permissions::from_mode(mode)).unwrap();
        let (mut said, heard) = UnixStream::pair().unwrap();
        let r = Record::keep_under("test", heard, &path, 10, |_| ()).unwrap();
        r.came_up();
        let mut say = |what: &str| {
            said.write_all(what.as_bytes()).unwrap();
            until("it is heard", || {
                r.last.0.lock().unwrap().bytes.ends_with(what.as_bytes())
            });
        };
        say("the first\n");
        until("it is written", || {
            std::fs::read_to_string(&path).is_ok_and(|s| s == "the first\n")
        });
        // The next one needs a new file, and there can be none.
        may(0o500);
        say("the second\n");
        // Heard is before written: a third one is read once the second has been tried.
        say("the third\n");
        may(0o700);
        say("the fourth\n");
        until("it is written again", || {
            std::fs::read_to_string(&path).is_ok_and(|s| s.ends_with("the fourth\n"))
        });
    }

    fn kept(path: &Path) -> Kept {
        Kept {
            of: "test".into(),
            path: path.to_path_buf(),
            max: 100,
            to: To::File(None, 0),
            lost: false,
        }
    }

    #[test]
    fn a_run_that_said_nothing_does_not_push_out_one_that_did() {
        let d = Dir::new("empty");
        let path = d.0.join("a.log");
        let old = path.with_extension("log.old");
        std::fs::write(&old, "a crash").unwrap();
        // A full disk has room for a file and none for what is to be in it.
        std::fs::write(&path, "").unwrap();
        kept(&path).write(b"the next run").unwrap();
        assert_eq!(std::fs::read_to_string(&old).unwrap(), "a crash");
        assert_eq!(std::fs::read_to_string(&path).unwrap(), "the next run");
        // A link in the file's place is set aside, wherever it leads.
        std::fs::remove_file(&path).unwrap();
        std::os::unix::fs::symlink(d.0.join("nowhere"), &path).unwrap();
        kept(&path).write(b"here").unwrap();
        assert!(std::fs::symlink_metadata(&old).unwrap().is_symlink());
        assert_eq!(std::fs::read_to_string(&path).unwrap(), "here");
    }

    #[test]
    fn the_words_of_a_start_that_failed_go_after_the_crash_before_it() {
        let d = Dir::new("failed");
        let path = d.0.join("a.log");
        std::fs::write(&path, "an assertion\n").unwrap();
        for gone_first in [true, false] {
            let (mut said, heard) = UnixStream::pair().unwrap();
            let r = Record::keep_under("test", heard, &path, 10_000, |_| ()).unwrap();
            writeln!(said, "no lock").unwrap();
            let now = Duration::ZERO;
            until("it is heard", || r.last_words(now).is_some());
            // The machine's program ends, or the app gives it up.
            if gone_first {
                drop(said);
                assert_eq!(r.last_words(LONG).as_deref(), Some("no lock"));
            } else {
                drop(r);
            }
        }
        until("both are there", || {
            std::fs::read_to_string(&path).unwrap() == "an assertion\nno lock\nno lock\n"
        });
        assert!(!path.with_extension("log.old").exists());
    }

    #[test]
    fn words_of_long_ago_are_not_the_last() {
        let d = Dir::new("long-ago");
        let (mut said, heard) = UnixStream::pair().unwrap();
        let r = Record::keep_under("test", heard, &d.0.join("a.log"), 10_000, |_| ()).unwrap();
        writeln!(said, "a warning").unwrap();
        drop(said);
        assert_eq!(r.last_line(LONG, LONG).as_deref(), Some("a warning"));
        std::thread::sleep(Duration::from_millis(20));
        assert_eq!(r.last_line(LONG, Duration::from_millis(10)), None);
    }

    #[test]
    fn whoever_listens_hears_all_of_it_in_its_order() {
        let d = Dir::new("hears");
        let (mut said, heard) = UnixStream::pair().unwrap();
        let (tell, told) = std::sync::mpsc::channel();
        let hears = move |bytes: &[u8]| tell.send(bytes.to_vec()).unwrap();
        // Of a file that takes nothing too.
        let r = Record::keep_under("test", heard, &d.0.join("no/a.log"), 10, hears).unwrap();
        r.came_up();
        let all: Vec<u8> = (0..20_000u32).flat_map(u32::to_le_bytes).collect();
        said.write_all(&all).unwrap();
        drop(said);
        assert!(told.iter().flatten().eq(all), "until the source ends");
    }

    #[test]
    fn what_came_after_a_mark() {
        let d = Dir::new("mark");
        let (mut said, heard) = UnixStream::pair().unwrap();
        let r = Record::keep_under("test", heard, &d.0.join("a.log"), 1 << 20, |_| ()).unwrap();
        assert_eq!((r.now(), r.since(0).as_str()), (0, ""));
        said.write_all(b"before\n").unwrap();
        until("it is heard", || r.now() == 7);
        let mark = r.now();
        assert_eq!(r.since(mark), "");
        said.write_all(b"after\n").unwrap();
        until("it is heard", || r.now() == 13);
        assert_eq!(
            (r.since(mark).as_str(), r.since(0).as_str()),
            ("after\n", "before\nafter\n")
        );
        // More than is held.
        said.write_all(&[b'x'; 2 * TAIL_MAX]).unwrap();
        said.write_all(b"end").unwrap();
        until("it is heard", || r.now() == 16 + 2 * TAIL_MAX as u64);
        let held = r.since(mark);
        assert!(
            held.len() == TAIL_MAX && held.ends_with("xend"),
            "{}",
            held.len()
        );
        assert_eq!(r.since(r.now() + 5), "");
    }

    #[test]
    fn two_apps_have_a_log_each() {
        let d = Dir::new("shared");
        let first = Logs::open(&d.0);
        let second = Logs::open(&d.0);
        assert_eq!(first.path("a"), d.0.join("a.log"));
        assert_eq!(second.path("a"), d.0.join("a-2.log"));
        drop(first);
        assert_eq!(Logs::open(&d.0).path("a"), d.0.join("a.log"));
    }

    #[test]
    fn a_log_that_cannot_be_had_keeps_nothing_from_starting() {
        use std::os::unix::fs::PermissionsExt;
        let d = Dir::new("locked");
        let may = |p: &Path, mode| {
            std::fs::set_permissions(p, std::fs::Permissions::from_mode(mode)).unwrap()
        };
        // A lock of root's, as this user finds it.
        std::fs::write(d.0.join(".lock"), "").unwrap();
        may(&d.0.join(".lock"), 0);
        assert_eq!(Logs::open(&d.0).path("a"), d.0.join("a-2.log"));
        // No file can be made there, and none can be locked where there is no directory.
        may(&d.0, 0o500);
        let path = Logs::open(&d.0).path("b");
        may(&d.0, 0o700);
        assert_eq!(path, d.0.join("b-2.log"));
        let nowhere = d.0.join(".lock").join("in a file");
        let path = Logs::open(&nowhere).path("a");
        assert_eq!(path, nowhere.join("a.log"));
        let (mut said, heard) = UnixStream::pair().unwrap();
        let r = Record::keep_under("test", heard, &path, 10_000, |_| ()).unwrap();
        r.came_up();
        writeln!(said, "heard").unwrap();
        drop(said);
        assert_eq!(r.last_words(LONG).as_deref(), Some("heard"));
    }
}
