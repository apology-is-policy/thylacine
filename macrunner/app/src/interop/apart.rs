// The Mac's pasteboard, in two processes of its own: one that reads it and one that sets it.
//
// AppKit's pasteboard is one object for a whole process and has no lock, and AppKit uses it on the main
// thread by itself, for a Copy in an alert. Two threads in it at once end the process, and so does some
// content when it is read. Here that is a process that does nothing else, and the next question starts
// another. A text may be long in coming, since macOS may ask the person before it gives one, and a Mac
// program may not bring what it promised: a set has the other process and does not wait for that.
//
// Such a process is this same program with `ARGUMENT`. Its standard input is a socket, both ways.
//   to it     'r', the longest text (8 bytes), the change count to leave alone (8, or -1), the one
//             that the pasteboard has reached (8)
//             'w', a length (8), so many bytes
//   from it   to 'r': 1 and a change count (8) each time before it looks at the pasteboard; then 0, an
//             errno (4), a length (8), so many bytes
//             to 'w': the change count of the text (8), or -1 when the pasteboard refused it
// Integers are little-endian. It ends when the socket does.
use std::io::{self, Read, Write};
use std::os::fd::{FromRawFd, OwnedFd};
use std::os::unix::ffi::OsStringExt;
use std::os::unix::net::UnixStream;
use std::path::PathBuf;
use std::process::{Child, Command, Stdio};
use std::sync::atomic::{AtomicI64, Ordering};
use std::sync::{mpsc, Arc, Mutex, MutexGuard};
use std::time::{Duration, Instant};
use std::{mem, ptr, thread};

use ninep::E_IO;
use objc2::rc::{autoreleasepool, Retained};
use objc2_app_kit::NSPasteboard;
use objc2_foundation::NSString;

use super::snarf::{set_on, text_of, Pasteboard, Question, Step};

/// The program's first argument when it is such a process. The version of the app that starts it
/// follows, and the name of a pasteboard that is not the general one.
pub const ARGUMENT: &str = "--pasteboard";

const READ: u8 = b'r';
const SET: u8 = b'w';
const LOOK: u8 = 1;
const ANSWER: u8 = 0;

/// Its exit code when what the pasteboard holds ended it.
const CRASHED: i32 = 70;

/// How long it waits until it sees a text that has been set. If that takes longer the counts have begun
/// again, as when macOS starts its pasteboard's server again.
const BEHIND: Duration = Duration::from_secs(2);
const A_LITTLE: Duration = Duration::from_micros(200);

fn lock<T>(m: &Mutex<T>) -> MutexGuard<'_, T> {
    m.lock().unwrap_or_else(|e| e.into_inner())
}

fn bytes<const N: usize>(from: &mut impl Read) -> io::Result<[u8; N]> {
    let mut b = [0; N];
    from.read_exact(&mut b)?;
    Ok(b)
}

fn text(from: &mut impl Read, len: u64) -> io::Result<Vec<u8>> {
    let mut text = Vec::new();
    from.take(len).read_to_end(&mut text)?;
    match text.len() as u64 == len {
        true => Ok(text),
        false => Err(io::ErrorKind::UnexpectedEof.into()),
    }
}

// ------------------------------------------------------------------------------------------------
// The app's end.

struct Process {
    end: Arc<UnixStream>,
    child: Child,
}

impl Process {
    fn start(command: io::Result<Command>) -> io::Result<Process> {
        // For a moment a new socket goes to every program that is started, and one that had the other
        // process's would keep that one alive after the app.
        static ONE: Mutex<()> = Mutex::new(());
        let _one = lock(&ONE);
        let (end, its) = UnixStream::pair()?;
        let child = command?
            .stdin(OwnedFd::from(its))
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .spawn()?;
        let end = Arc::new(end);
        Ok(Process { end, child })
    }

    /// It is gone after this. True when what the pasteboard holds had ended it.
    fn crashed(mut self) -> bool {
        let _ = self.child.kill();
        self.child.wait().is_ok_and(|s| s.code() == Some(CRASHED))
    }
}

impl Drop for Process {
    fn drop(&mut self) {
        let _ = self.child.kill();
        let _ = self.child.wait();
    }
}

#[derive(Default)]
struct Reads {
    process: Option<Process>,
    /// The change count of what ended a process: it is not asked for again.
    skip: Option<i64>,
}

/// The question that stands, so that it can be given up.
#[derive(Default)]
struct Standing {
    given_up: u64,
    end: Option<Arc<UnixStream>>,
}

/// The Mac's general pasteboard, or the one of a name.
pub struct SystemPasteboard {
    command: Box<dyn Fn() -> io::Result<Command> + Send + Sync>,
    reads: Mutex<Reads>,
    sets: Mutex<Option<Process>>,
    /// The change count of the last text that was set here.
    since: AtomicI64,
    standing: Mutex<Standing>,
}

/// Where this program is now. The app may have been moved since it was started.
fn program() -> io::Result<PathBuf> {
    let mut path = vec![0u8; libc::PROC_PIDPATHINFO_MAXSIZE as usize];
    // SAFETY: a buffer and its length.
    let n =
        unsafe { libc::proc_pidpath(libc::getpid(), path.as_mut_ptr().cast(), path.len() as u32) };
    if n <= 0 {
        return Err(io::Error::last_os_error());
    }
    path.truncate(n as usize);
    Ok(std::ffi::OsString::from_vec(path).into())
}

impl SystemPasteboard {
    pub fn new(name: Option<String>) -> SystemPasteboard {
        SystemPasteboard::by(move || {
            let mut c = Command::new(program()?);
            c.args([ARGUMENT, env!("CARGO_PKG_VERSION")]).args(&name);
            Ok(c)
        })
    }

    fn by(command: impl Fn() -> io::Result<Command> + Send + Sync + 'static) -> SystemPasteboard {
        SystemPasteboard {
            command: Box::new(command),
            reads: Mutex::default(),
            sets: Mutex::default(),
            since: AtomicI64::new(0),
            standing: Mutex::default(),
        }
    }
}

fn put(mut end: &UnixStream, q: Question) -> io::Result<()> {
    let mut question = vec![READ];
    question.extend_from_slice(&(q.max as u64).to_le_bytes());
    question.extend_from_slice(&q.skip.unwrap_or(-1).to_le_bytes());
    question.extend_from_slice(&q.since.to_le_bytes());
    end.write_all(&question)
}

/// `seen` is the change count of what the process looks at.
fn read(
    mut end: &UnixStream,
    q: Question,
    seen: &mut Option<i64>,
) -> io::Result<Result<Vec<u8>, u32>> {
    put(end, q)?;
    while bytes(&mut end)? == [LOOK] {
        *seen = Some(i64::from_le_bytes(bytes(&mut end)?));
    }
    let errno = u32::from_le_bytes(bytes(&mut end)?);
    let len = u64::from_le_bytes(bytes(&mut end)?);
    if len > q.max as u64 {
        return Err(io::ErrorKind::InvalidData.into());
    }
    let text = text(&mut end, len)?;
    Ok(if errno == 0 { Ok(text) } else { Err(errno) })
}

fn set(mut end: &UnixStream, text: &[u8]) -> io::Result<Option<i64>> {
    let mut head = vec![SET];
    head.extend_from_slice(&(text.len() as u64).to_le_bytes());
    end.write_all(&head)?;
    end.write_all(text)?;
    Ok(Some(i64::from_le_bytes(bytes(&mut end)?)).filter(|&count| count != -1))
}

impl Pasteboard for SystemPasteboard {
    fn text(&self, max: usize, question: u64) -> Result<Vec<u8>, u32> {
        let mut r = lock(&self.reads);
        // One that ended while nobody asked is no answer: the question goes to a new one.
        for _ in 0..2 {
            let process = match r.process.take() {
                Some(p) => p,
                None => Process::start((self.command)()).map_err(|_| E_IO)?,
            };
            let given_up = {
                let mut s = lock(&self.standing);
                s.end = Some(process.end.clone());
                s.given_up >= question
            };
            if given_up {
                r.process = Some(process);
                break;
            }
            let since = self.since.load(Ordering::SeqCst);
            let (skip, mut seen) = (r.skip, None);
            let said = read(&process.end, Question { max, skip, since }, &mut seen);
            if let Some(count) = seen.filter(|&count| count < since) {
                // The counts have begun again. Unless a text was set meanwhile, go on from there.
                let (o, all) = (Ordering::SeqCst, &self.since);
                let _ = all.compare_exchange(since, count, o, o);
            }
            if let Ok(said) = said {
                r.process = Some(process);
                return said;
            }
            let crashed = process.crashed();
            if seen.is_some() {
                if crashed {
                    r.skip = seen;
                }
                break;
            }
        }
        Err(E_IO)
    }

    /// The process that stands in the pasteboard cannot be called back, so it ends.
    fn give_up(&self, question: u64) {
        let mut s = lock(&self.standing);
        s.given_up = question;
        if let Some(end) = s.end.take() {
            let _ = end.shutdown(std::net::Shutdown::Both);
        }
    }

    fn set_text(&self, text: &[u8]) -> bool {
        let mut process = lock(&self.sets);
        for _ in 0..2 {
            if process.is_none() {
                *process = Process::start((self.command)()).ok();
            }
            let Some(p) = process.as_ref() else {
                return false;
            };
            if let Ok(count) = set(&p.end, text) {
                if let Some(count) = count {
                    self.since.store(count, Ordering::SeqCst);
                }
                return count.is_some();
            }
            *process = None;
        }
        false
    }
}

// ------------------------------------------------------------------------------------------------
// The process's own end.

/// What the program is with `ARGUMENT` and `rest` after it. An app that was replaced while it ran finds
/// another version in its place, and that one may speak otherwise.
pub fn process(rest: &[String]) -> ! {
    let name = match rest {
        [version] if version == env!("CARGO_PKG_VERSION") => None,
        [version, name] if version == env!("CARGO_PKG_VERSION") => Some(NSString::from_str(name)),
        _ => leave(2),
    };
    serve(|| match &name {
        Some(name) => NSPasteboard::pasteboardWithName(name),
        None => NSPasteboard::generalPasteboard(),
    })
}

fn leave(code: i32) -> ! {
    // SAFETY: it ends this process, whatever its other thread is at.
    unsafe { libc::_exit(code) }
}

extern "C" fn ended(_: libc::c_int) {
    leave(CRASHED)
}

/// How long a pasteboard that gives no text is looked at again.
struct Patience {
    begun: Instant,
    looked: Instant,
    /// The change count of the copy that is looked at, and when that was seen first.
    copy: Option<(i64, Instant)>,
    changes: u32,
}

impl Patience {
    /// What a copy has when it is so old is all that it gets.
    const FINISHED: Duration = Duration::from_millis(200);
    const A_MOMENT: Duration = Duration::from_millis(10);
    /// A pasteboard that others change all the time is looked at for so long, and so many times at least.
    const CHANGING: Duration = Duration::from_secs(2);
    const CHANGES: u32 = 8;
    /// No person answers a question so fast.
    const A_PERSON: Duration = Duration::from_millis(100);

    fn new(now: Instant) -> Patience {
        Patience {
            begun: now,
            looked: now,
            copy: None,
            changes: 0,
        }
    }

    fn look(&mut self, now: Instant, count: i64) {
        self.looked = now;
        if self.copy.is_none_or(|(c, _)| c != count) {
            self.copy = Some((count, now));
        }
    }

    /// The last look brought nothing. How long to wait before the next one, or None for no other. Who
    /// was asked by macOS and said no is not asked again.
    fn again(&mut self, now: Instant, changed: bool, refused: bool) -> Option<Duration> {
        if refused && now - self.looked >= Self::A_PERSON {
            return None;
        }
        if changed {
            self.changes += 1;
            let more = self.changes < Self::CHANGES || now - self.begun < Self::CHANGING;
            return more.then_some(Duration::ZERO);
        }
        let since = self.copy.map_or(self.looked, |(_, since)| since);
        (self.looked - since < Self::FINISHED).then_some(Self::A_MOMENT)
    }
}

enum Request {
    Read(Question),
    Set(Vec<u8>),
}

fn request(from: &mut impl Read) -> io::Result<Request> {
    let kind = bytes(from)?;
    let n = u64::from_le_bytes(bytes(from)?);
    Ok(match kind {
        [READ] => Request::Read(Question {
            max: n as usize,
            skip: Some(i64::from_le_bytes(bytes(from)?)).filter(|&s| s != -1),
            since: i64::from_le_bytes(bytes(from)?),
        }),
        [SET] => Request::Set(text(from, n)?),
        _ => return Err(io::ErrorKind::InvalidData.into()),
    })
}

/// The pasteboard is this thread's alone. The other one reads the socket, so that its end is this
/// process's also while the pasteboard is asked.
fn serve(pasteboard: impl Fn() -> Retained<NSPasteboard>) -> ! {
    // SAFETY: a handler that only leaves. macOS writes no report of a process that ends so, and
    // tells the person nothing.
    unsafe {
        let mut a: libc::sigaction = mem::zeroed();
        a.sa_sigaction = ended as extern "C" fn(libc::c_int) as usize;
        a.sa_flags = libc::SA_ONSTACK;
        for signal in [
            libc::SIGTRAP,
            libc::SIGSEGV,
            libc::SIGBUS,
            libc::SIGILL,
            libc::SIGABRT,
        ] {
            libc::sigaction(signal, &a, ptr::null_mut());
        }
    }
    // SAFETY: descriptor 0 is the app's socket and nothing else here uses it.
    let end = Arc::new(unsafe { UnixStream::from_raw_fd(0) });
    let (tell, told) = mpsc::channel();
    let from = end.clone();
    let reader = thread::Builder::new().spawn(move || {
        while let Ok(r) = request(&mut &*from) {
            let _ = tell.send(r);
        }
        leave(0)
    });
    if reader.is_err() {
        leave(1);
    }
    let say = |what: &[u8]| {
        if (&*end).write_all(what).is_err() {
            leave(0);
        }
    };
    for r in told {
        autoreleasepool(|_| match r {
            Request::Read(q) => {
                let mut patience = Patience::new(Instant::now());
                let mut step = |s| match s {
                    Step::Behind => {
                        thread::sleep(A_LITTLE);
                        patience.begun.elapsed() < BEHIND
                    }
                    Step::Look(count) => {
                        patience.look(Instant::now(), count);
                        say(&[&[LOOK][..], &count.to_le_bytes()].concat());
                        true
                    }
                    Step::Nothing { changed, refused } => {
                        let wait = patience.again(Instant::now(), changed, refused);
                        thread::sleep(wait.unwrap_or_default());
                        wait.is_some()
                    }
                };
                let (errno, text) = match text_of(&pasteboard(), q, &mut step) {
                    Ok(text) => (0, text),
                    Err(errno) => (errno, Vec::new()),
                };
                let len = text.len() as u64;
                say(&[&[ANSWER][..], &errno.to_le_bytes(), &len.to_le_bytes()].concat());
                say(&text);
            }
            Request::Set(text) => {
                let count = set_on(&pasteboard(), &String::from_utf8_lossy(&text));
                say(&count.unwrap_or(-1).to_le_bytes());
            }
        });
    }
    leave(0)
}

#[cfg(test)]
pub mod tests {
    use super::super::board::{Board, Said};
    use super::super::snarf::tests::Own;
    use super::*;
    use std::env::{current_exe, var};
    use std::fs;
    use std::sync::atomic::AtomicUsize;

    const NAME: &str = "THYLACINE_TEST_PASTEBOARD";
    const VERSION: &str = "THYLACINE_TEST_VERSION";
    /// Less than the two minutes after which macOS gives up a promise.
    const LONG: Duration = Duration::from_secs(60);

    #[test]
    #[ignore = "the process that the other tests start"]
    fn the_process() {
        if let (Ok(name), Ok(version)) = (var(NAME), var(VERSION)) {
            process(&[version, name]);
        }
    }

    fn command(name: &str, version: &str) -> io::Result<Command> {
        let mut c = Command::new(program()?);
        let this = module_path!().split_once("::").unwrap().1;
        c.arg(format!("{this}::the_process"))
            .args(["--exact", "--ignored", "--test-threads=1"])
            .env(NAME, name)
            .env(VERSION, version);
        Ok(c)
    }

    /// The pasteboard `own` through processes, and how many were started.
    pub fn through(own: &Own) -> (Arc<SystemPasteboard>, Arc<AtomicUsize>) {
        let started = Arc::new(AtomicUsize::new(0));
        let (name, counts) = (own.0.clone(), started.clone());
        let pb = SystemPasteboard::by(move || {
            counts.fetch_add(1, Ordering::SeqCst);
            command(&name, env!("CARGO_PKG_VERSION"))
        });
        (Arc::new(pb), started)
    }

    impl SystemPasteboard {
        /// What a test has put on the pasteboard itself, with this change count, is what is read next.
        fn has(&self, count: i64) {
            self.since.store(count, Ordering::SeqCst);
        }
    }

    #[test]
    fn what_is_set_is_read_and_is_there_when_the_processes_are_gone() {
        let own = Own::new();
        let (pb, started) = through(&own);
        assert_eq!(pb.text(9, 1), Ok(Vec::new()), "nothing on it");
        for text in ["one", "", "tw\u{f6}\n\0"] {
            assert!(pb.set_text(text.as_bytes()));
            assert_eq!(pb.text(9, 1), Ok(text.as_bytes().to_vec()));
        }
        assert!(pb.set_text(b"a\xffb"));
        assert_eq!(pb.text(5, 1), Ok("a\u{fffd}b".as_bytes().to_vec()));
        assert_eq!(pb.text(4, 1), Err(ninep::E_FBIG));
        assert_eq!(
            started.load(Ordering::SeqCst),
            2,
            "one that reads and one that sets"
        );
        drop(pb);
        assert_eq!(
            through(&own).0.text(5, 1),
            Ok("a\u{fffd}b".as_bytes().to_vec())
        );
        let long = vec![b'x'; 16 << 20];
        let (pb, _) = through(&own);
        assert!(pb.set_text(&long));
        assert!(pb.text(long.len(), 1).as_ref() == Ok(&long));
    }

    #[test]
    fn a_text_that_was_set_is_in_the_next_read() {
        let own = Own::new();
        let (pb, _) = through(&own);
        for n in 0..3000 {
            let text = n.to_string().into_bytes();
            assert!(pb.set_text(&text));
            assert_eq!(pb.text(9, 1), Ok(text));
        }
    }

    #[test]
    fn content_that_ends_the_process_ends_one_and_the_next_text_comes() {
        let own = Own::new();
        let (pb, started) = through(&own);
        for round in 0..20 {
            // One byte of what has two in AppKit's converter.
            pb.has(own.holds("public.utf16-external-plain-text", b"x"));
            let begun = started.load(Ordering::SeqCst);
            assert_eq!(pb.text(9, 1), Err(E_IO), "round {round}");
            assert!(lock(&pb.reads).process.is_none(), "it was ended");
            assert!(lock(&pb.reads).skip.is_some());
            for _ in 0..3 {
                assert_eq!(pb.text(9, 1), Err(E_IO));
            }
            let more = started.load(Ordering::SeqCst) - begun;
            assert_eq!(
                more,
                1 + (round == 0) as usize,
                "and no second one by the same"
            );
            pb.has(own.holds("public.utf8-plain-text", b"well"));
            assert_eq!(pb.text(9, 1), Ok(b"well".to_vec()));
        }
    }

    #[test]
    fn a_process_that_ended_while_nobody_asked_is_replaced() {
        let own = Own::new();
        let (pb, started) = through(&own);
        assert!(pb.set_text(b"text"));
        assert_eq!(pb.text(9, 1), Ok(b"text".to_vec()));
        for n in 1..4 {
            lock(&pb.sets).as_mut().unwrap().child.kill().unwrap();
            lock(&pb.reads)
                .process
                .as_mut()
                .unwrap()
                .child
                .kill()
                .unwrap();
            let text = n.to_string().into_bytes();
            assert!(pb.set_text(&text));
            assert_eq!(pb.text(9, 1), Ok(text));
            assert_eq!(started.load(Ordering::SeqCst), 2 + 2 * n);
        }
        assert_eq!(lock(&pb.reads).skip, None);
    }

    #[test]
    fn without_a_process_there_is_an_errno_and_a_set_is_refused() {
        let tries = Arc::new(AtomicUsize::new(0));
        let counts = tries.clone();
        let pb = SystemPasteboard::by(move || {
            // The second and third end at once, as another version of the app does.
            match counts.fetch_add(1, Ordering::SeqCst) {
                0 | 3 => Err(io::ErrorKind::NotFound.into()),
                _ => command("nobody", "another"),
            }
        });
        assert_eq!(pb.text(9, 1), Err(E_IO));
        assert_eq!(pb.text(9, 2), Err(E_IO));
        assert_eq!(tries.load(Ordering::SeqCst), 3);
        assert!(!pb.set_text(b"text"));
        assert!(!pb.set_text(b"text"));
        assert_eq!(tries.load(Ordering::SeqCst), 6);
    }

    #[test]
    fn the_program_is_found_where_it_is() {
        assert_eq!(
            program().unwrap(),
            fs::canonicalize(current_exe().unwrap()).unwrap()
        );
    }

    /// The code that it ends with by itself.
    fn code(p: &mut Process) -> Option<i32> {
        let begun = Instant::now();
        while begun.elapsed() < LONG {
            if let Some(status) = p.child.try_wait().unwrap() {
                return status.code();
            }
            thread::sleep(Duration::from_millis(5));
        }
        None
    }

    #[test]
    fn it_ends_with_the_app_also_while_it_waits_for_a_text() {
        let own = Own::new();
        let start = |version| Process::start(command(&own.0, version)).unwrap();
        assert_eq!(
            code(&mut start("another")),
            Some(2),
            "another version of the app"
        );
        for waits in [false, true] {
            let mut p = start(env!("CARGO_PKG_VERSION"));
            let since = own.promises();
            let mut end = &*p.end;
            end.set_read_timeout(Some(LONG)).unwrap();
            if waits {
                let (max, skip) = (9, None);
                put(end, Question { max, skip, since }).unwrap();
                assert_eq!(bytes::<1>(&mut end).unwrap(), [LOOK]);
            }
            thread::sleep(Duration::from_millis(200));
            assert!(
                p.child.try_wait().unwrap().is_none(),
                "it stays while the app does"
            );
            p.end.shutdown(std::net::Shutdown::Write).unwrap();
            assert_eq!(code(&mut p), Some(0), "{waits}");
        }
    }

    fn asked(board: &Board, ask: u64) -> mpsc::Receiver<Said> {
        let (tell, told) = mpsc::channel();
        assert!(board.ask(1, ask, move |said| tell.send(said).unwrap()));
        told
    }

    #[test]
    fn a_text_that_does_not_come_holds_no_set_up_and_can_be_given_up() {
        let own = Own::new();
        let (pb, started) = through(&own);
        let board = Board::new(pb.clone(), 9);
        pb.has(own.with(|pb| pb.clearContents()) as i64);
        assert!(asked(&board, 1)
            .recv_timeout(LONG)
            .unwrap()
            .unwrap()
            .is_empty());
        for ask in [2u64, 4, 6] {
            pb.has(own.promises());
            let told = asked(&board, ask);
            let waits = told.recv_timeout(Duration::from_millis(300));
            assert_eq!(
                waits,
                Err(mpsc::RecvTimeoutError::Timeout),
                "it is promised"
            );
            if ask != 6 {
                assert!(pb.set_text(b"set"));
            }
            assert!(board.forget(1, ask));
            if ask == 6 {
                assert!(pb.set_text(b"set"));
            }
            let said = asked(&board, ask + 1).recv_timeout(LONG).unwrap();
            assert_eq!(said.unwrap()[..], b"set"[..]);
            assert!(told.try_recv().is_err(), "the one given up has no answer");
        }
        assert_eq!(
            lock(&pb.reads).skip,
            None,
            "what was given up is asked for again"
        );
        assert_eq!(started.load(Ordering::SeqCst), 5);
    }

    #[test]
    fn a_question_given_up_before_it_is_put_is_not_put() {
        let own = Own::new();
        let (pb, _) = through(&own);
        pb.has(own.promises());
        pb.give_up(1);
        assert_eq!(pb.text(9, 1), Err(E_IO));
        pb.has(own.holds("public.utf8-plain-text", b"well"));
        assert_eq!(pb.text(9, 2), Ok(b"well".to_vec()));
        pb.give_up(2);
        assert_eq!(
            pb.text(9, 3),
            Ok(b"well".to_vec()),
            "given up when it had been answered"
        );
    }

    #[test]
    fn a_pasteboard_that_gives_nothing_is_looked_at_again_for_a_time() {
        let begun = Instant::now();
        let ms = |n| begun + Duration::from_millis(n);
        let (soon, at_once) = (Some(Patience::A_MOMENT), Some(Duration::ZERO));
        // A copy that may not be finished, until a look at 200 ms or later; also when it is not the first.
        let mut p = Patience::new(ms(0));
        p.look(ms(5), 7);
        assert_eq!(p.again(ms(5), false, false), soon);
        p.look(ms(204), 7);
        assert_eq!(
            p.again(ms(900), false, false),
            soon,
            "the look counts and not the answer"
        );
        p.look(ms(205), 7);
        assert_eq!(p.again(ms(205), false, false), None);
        p.look(ms(206), 8);
        assert_eq!(p.again(ms(206), false, false), soon);
        p.look(ms(406), 8);
        assert_eq!(p.again(ms(406), false, false), None);
        // One that changes all the time, for two seconds.
        let mut p = Patience::new(ms(0));
        for n in 0..1000 {
            p.look(ms(n), n as i64);
            assert_eq!(p.again(ms(n), true, false), at_once);
        }
        p.look(ms(2000), 1000);
        assert_eq!(p.again(ms(2000), true, false), None);
        // And one whose first text took longer than that and never came.
        let mut p = Patience::new(ms(0));
        p.look(ms(0), 1);
        for n in 1..8 {
            assert_eq!(p.again(ms(120_000), true, false), at_once, "{n}");
        }
        assert_eq!(p.again(ms(120_000), true, false), None);
        // macOS says that it asks: a person has answered, or nobody was asked.
        for changed in [false, true] {
            let mut p = Patience::new(ms(0));
            p.look(ms(0), 1);
            assert!(p.again(ms(99), changed, true).is_some());
            assert_eq!(p.again(ms(100), changed, true), None);
        }
    }

    #[test]
    fn a_text_that_comes_a_moment_after_the_clearing_is_read() {
        let own = Own::new();
        let (pb, _) = through(&own);
        assert_eq!(pb.text(9, 1), Ok(Vec::new()));
        // A read that began too late, or was not waited for long enough, says nothing about it.
        let mut waited = 0;
        for _ in 0..200 {
            pb.has(own.with(|pb| pb.clearContents()) as i64);
            let begun = Instant::now();
            let (said, set) = thread::scope(|s| {
                let read = s.spawn(|| pb.text(9, 1));
                thread::sleep(Duration::from_millis(40));
                let still = !read.is_finished();
                own.with(|pb| set_on_as_it_is(pb, "text"));
                let set = begun.elapsed();
                (read.join().unwrap(), still.then_some(set))
            });
            if set.is_some_and(|set| set < Patience::FINISHED / 2) {
                waited += 1;
                assert_eq!(said, Ok(b"text".to_vec()));
            }
            if waited == 10 {
                return;
            }
        }
        panic!("{waited} reads that were waiting");
    }

    /// The second step of a copy: the text on what was cleared.
    fn set_on_as_it_is(pb: &NSPasteboard, text: &str) {
        // SAFETY: an immutable framework constant.
        let kind = unsafe { objc2_app_kit::NSPasteboardTypeString };
        assert!(pb.setString_forType(&NSString::from_str(text), kind));
    }

    #[test]
    fn counts_that_have_begun_again_are_waited_for_once() {
        let own = Own::new();
        let (pb, _) = through(&own);
        assert!(pb.set_text(b"text"));
        let count = pb.since.load(Ordering::SeqCst);
        pb.has(count + 1000);
        let begun = Instant::now();
        assert_eq!(pb.text(9, 1), Ok(b"text".to_vec()));
        assert!(begun.elapsed() >= BEHIND);
        assert_eq!(
            pb.since.load(Ordering::SeqCst),
            count,
            "and from here on it is this"
        );
    }

    #[test]
    fn many_threads_read_and_set_one_pasteboard() {
        let own = Own::new();
        let (pb, started) = through(&own);
        let board = Board::new(pb.clone(), 9);
        assert!(pb.set_text(b"0 0"));
        thread::scope(|s| {
            for who in 0..8 {
                let (board, pb) = (&board, &pb);
                s.spawn(move || {
                    for n in 0..100 {
                        if who < 2 {
                            assert!(pb.set_text(format!("{who} {n}").as_bytes()));
                            continue;
                        }
                        let (tell, told) = mpsc::channel();
                        assert!(board.ask(who, n, move |said| tell.send(said).unwrap()));
                        // The process that sets may stand between the clearing and the text.
                        let text = told.recv_timeout(LONG).unwrap().unwrap();
                        assert!(text.is_empty() || text.len() >= 3, "{text:?}");
                    }
                });
            }
        });
        assert_eq!(started.load(Ordering::SeqCst), 2);
    }
}
