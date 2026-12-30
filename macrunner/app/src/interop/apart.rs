// The Mac's pasteboard, in two processes of its own: one that reads it and one that sets it.
//
// AppKit's pasteboard is one object for a whole process and has no lock, and AppKit uses it on the main
// thread by itself, for a Copy in an alert. Two threads in it at once end the process, and so does some
// content when it is read. Here that is a process that does nothing else, and the next question starts
// another. A text may be long in coming, since macOS may ask the person before it gives one, and a Mac
// program may not bring what it promised: a set has the other process and does not wait for that.
//
// The one that sets says the change count too, for the same reason.
//
// Such a process is this same program with `ARGUMENT`. Its standard input is a socket, both ways, and it
// has no other descriptor of the app's.
//   to it     'r', the longest text (8 bytes), the change count to leave alone (8, or -1) and the errno
//             of its text (4), the change count that the pasteboard has reached (8)
//             'w', a length (8), so many bytes
//             'c'
//   from it   2 when it is ready
//             to 'r': 1 and a change count (8) each time before it looks at the pasteboard; then 0, what
//             kind of answer it is (1: `NOTHING`, `SAID`, `NO`), an errno (4), a length (8), so many bytes
//             to 'w': the change count of the text (8), or -1 when the pasteboard refused it
//             to 'c': the pasteboard's change count (8)
// Integers are little-endian. It ends when the socket does.
use std::ffi::CString;
use std::io::{self, Read, Write};
use std::os::fd::{AsRawFd, FromRawFd};
use std::os::unix::ffi::OsStringExt;
use std::os::unix::net::UnixStream;
use std::path::PathBuf;
use std::sync::atomic::{AtomicI64, AtomicU64, AtomicUsize, Ordering};
use std::sync::{mpsc, Arc, Mutex, MutexGuard};
use std::time::{Duration, Instant};
use std::{mem, ptr, thread};

use ninep::{E_ACCES, E_FBIG, E_IO};
use objc2::rc::{autoreleasepool, Retained};
use objc2_app_kit::NSPasteboard;
use objc2_foundation::NSString;

use super::snarf::{set_on, text_of, Pasteboard, Question, Step};

/// The program's first argument when it is such a process. `SPEAKS` of the app that starts it follows, and
/// the name of a pasteboard that is not the general one.
pub const ARGUMENT: &str = "--pasteboard";

/// Both ends have to be made of the same two files. An app that was replaced while it ran finds another
/// program in its place, and a version's number does not say whether that one speaks otherwise.
const SPEAKS: u64 = digest(
    digest(0xcbf2_9ce4_8422_2325, include_bytes!("apart.rs")),
    include_bytes!("snarf.rs"),
);

const fn digest(mut h: u64, bytes: &[u8]) -> u64 {
    let mut i = 0;
    while i < bytes.len() {
        h = (h ^ bytes[i] as u64).wrapping_mul(0x100_0000_01b3);
        i += 1;
    }
    h
}

fn speaks() -> String {
    format!("{SPEAKS:016x}")
}

const READ: u8 = b'r';
const SET: u8 = b'w';
const COUNT: u8 = b'c';
const READY: u8 = 2;
const LOOK: u8 = 1;
const ANSWER: u8 = 0;

/// The kinds of an answer. No text is offered.
const NOTHING: u8 = 0;
/// A text, be it empty, or why there is none.
const SAID: u8 = 1;
/// E_ACCES, and a person has said so, by the time that it took.
const NO: u8 = 2;

/// Its exit code when what the pasteboard holds ended it.
const CRASHED: i32 = 70;

/// How long it waits until it sees a text that has been set. If that takes longer the counts have begun
/// again, as when macOS starts its pasteboard's server again.
const BEHIND: Duration = Duration::from_secs(2);
const A_LITTLE: Duration = Duration::from_micros(200);

/// What needs nobody's answer is done in this time, or it never will be: a start, a set, and a count.
const STUCK: Duration = Duration::from_secs(10);
/// A question that nobody waits for any more has so long to be answered before its process is ended. Most
/// are, and a guest that asks and takes it back in a loop does not start a program each time.
const A_CHANCE: Duration = Duration::from_millis(300);
/// How often it is looked whether anybody still waits.
const A_ROUND: Duration = Duration::from_millis(50);
/// After a start that failed, or a set that was not answered, the next is refused for so long: neither does a
/// guest that asks in a loop start a program each time, nor does each text of a session wait for `STUCK`.
const A_REST: Duration = Duration::from_secs(1);
/// After a question that was given up, for which a process was ended, the next one waits before it asks for
/// the text: `A_REST`, then twice as long each time, up to this. macOS may put each of them to the person. It
/// is `A_REST` again after one that was answered, or when none was given up for so long. When the app itself
/// has set a text since the other one looked, the next one does not wait, and when a Mac program copies
/// something it waits no longer: what the others stood on is gone. A process sees that by the pasteboard's
/// change count. It is asked for that from `A_REST` on, and later, up to this too, the more waits a copy
/// has ended: beside a program that copies all the time each of them would be a question to the person.
const A_LONG_REST: Duration = Duration::from_secs(10);
const _: () = assert!(
    A_CHANCE.as_millis() > Patience::FINISHED.as_millis(),
    "a pasteboard without a text is looked at for so long"
);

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
    end: UnixStream,
    /// None when it has ended.
    pid: Option<libc::pid_t>,
}

/// A program and its arguments.
type Words = Vec<CString>;

fn words(program: PathBuf, arguments: &[&str]) -> io::Result<Words> {
    let program = CString::new(program.into_os_string().into_vec())?;
    let all = arguments.iter().map(|a| Ok(CString::new(*a)?));
    std::iter::once(Ok(program)).chain(all).collect()
}

/// Start a program with `its` as the standard input, and with no other descriptor of this process and no
/// signal held back. A descriptor that went along would keep what it belongs to from ending for as long as
/// the program runs. `its` is not 0 itself, which would close it there: Rust has 0 to 2 open from the start.
fn spawn(program: &Words, its: &UnixStream) -> io::Result<libc::pid_t> {
    let mut argv: Vec<*mut libc::c_char> = program.iter().map(|w| w.as_ptr().cast_mut()).collect();
    argv.push(ptr::null_mut());
    let done = |errno| match errno {
        0 => Ok(()),
        _ => Err(io::Error::from_raw_os_error(errno)),
    };
    let flags = libc::POSIX_SPAWN_CLOEXEC_DEFAULT
        | libc::POSIX_SPAWN_SETSIGMASK
        | libc::POSIX_SPAWN_SETSIGDEF;
    let mut pid = 0;
    // SAFETY: every pointer is to something that lives until the last call. The two objects are made
    // before they are used, and to destroy one that was not made does nothing.
    unsafe {
        let (mut how, mut files) = (ptr::null_mut(), ptr::null_mut());
        let (mut none, mut all) = (mem::zeroed(), mem::zeroed());
        libc::sigemptyset(&mut none);
        libc::sigfillset(&mut all);
        let started = (|| {
            done(libc::posix_spawnattr_init(&mut how))?;
            done(libc::posix_spawnattr_setflags(
                &mut how,
                flags as libc::c_short,
            ))?;
            done(libc::posix_spawnattr_setsigmask(&mut how, &none))?;
            done(libc::posix_spawnattr_setsigdefault(&mut how, &all))?;
            done(libc::posix_spawn_file_actions_init(&mut files))?;
            done(libc::posix_spawn_file_actions_adddup2(
                &mut files,
                its.as_raw_fd(),
                0,
            ))?;
            for fd in [1, 2] {
                let null = c"/dev/null".as_ptr();
                let open = libc::posix_spawn_file_actions_addopen;
                done(open(&mut files, fd, null, libc::O_WRONLY, 0))?;
            }
            let environ = *libc::_NSGetEnviron();
            let (name, argv) = (argv[0], argv.as_ptr());
            done(libc::posix_spawn(
                &mut pid, name, &files, &how, argv, environ,
            ))
        })();
        libc::posix_spawn_file_actions_destroy(&mut files);
        libc::posix_spawnattr_destroy(&mut how);
        started.map(|()| pid)
    }
}

impl Process {
    /// One that has said that it is ready. Whatever does not need a person is waited for as long as
    /// `stuck` and no longer.
    fn start(program: io::Result<Words>, stuck: Duration) -> io::Result<Process> {
        let (end, its) = UnixStream::pair()?;
        end.set_read_timeout(Some(stuck))?;
        end.set_write_timeout(Some(stuck))?;
        let pid = Some(spawn(&program?, &its)?);
        drop(its);
        let p = Process { end, pid };
        match bytes(&mut &p.end)? {
            [READY] => Ok(p),
            _ => Err(io::ErrorKind::InvalidData.into()),
        }
    }

    /// Its status when it has ended, which is said once.
    fn status(&mut self, how: libc::c_int) -> Option<libc::c_int> {
        let (pid, mut status) = (self.pid?, 0);
        // SAFETY: a child of this process, and nobody else waits for it.
        while unsafe { libc::waitpid(pid, &mut status, how) } != pid {
            if io::Error::last_os_error().kind() != io::ErrorKind::Interrupted {
                return None;
            }
        }
        self.pid = None;
        Some(status)
    }

    fn has_ended(&mut self) -> bool {
        self.pid.is_none() || self.status(libc::WNOHANG).is_some()
    }

    /// It is gone after this. True when what the pasteboard holds had ended it.
    fn crashed(mut self) -> bool {
        self.finish()
            .is_some_and(|s| libc::WIFEXITED(s) && libc::WEXITSTATUS(s) == CRASHED)
    }

    fn finish(&mut self) -> Option<libc::c_int> {
        // SAFETY: a child that nobody has waited for yet, so the number is still its own.
        unsafe { libc::kill(self.pid?, libc::SIGKILL) };
        self.status(0)
    }
}

impl Drop for Process {
    fn drop(&mut self) {
        self.finish();
    }
}

/// The process that reads, or the one that sets.
#[derive(Default)]
struct Place {
    process: Option<Process>,
    /// Until then none is started.
    rests: Option<Instant>,
}

/// What a question that was given up leaves to the next one.
#[derive(Clone, Copy)]
struct Pause {
    /// Until then it waits, while the last text that was set here is the one of this change count, and the
    /// pasteboard's own count is the one that the other question stood on.
    until: Instant,
    since: i64,
    /// None when that one was given up before it looked: then it is the first count that the wait sees.
    stood: Option<i64>,
    /// From then on a process is asked for the pasteboard's count. AppKit's header says of an access to what
    /// the general pasteboard holds that macOS may ask the person, and nothing like it at `changeCount`.
    looks: Instant,
    /// Since when that count is known to be lower than the one of the last text that was set here.
    behind: Option<Instant>,
}

#[derive(Default)]
struct Reads {
    at: Place,
    /// The change count of what is not asked for again, and the errno of its text: it ended a process, or
    /// the person said no to it.
    skip: Option<(i64, u32)>,
    /// How long the last question that was given up made the next one wait.
    pause: Duration,
    pauses: Option<Pause>,
    /// How long after a question that is given up the next one looks at the count, when more than `A_REST`.
    rest: Duration,
}

impl Reads {
    /// A copy has ended a wait, or a count did not come.
    fn looks_later(&mut self) {
        self.rest = (self.rest * 2).clamp(A_REST * 2, A_LONG_REST);
    }
}

/// The Mac's general pasteboard, or the one of a name.
pub struct SystemPasteboard {
    program: Box<dyn Fn() -> io::Result<Words> + Send + Sync>,
    stuck: Duration,
    chance: Duration,
    reads: Mutex<Reads>,
    sets: Mutex<Place>,
    /// How many texts are being set, or wait for that.
    setting: AtomicUsize,
    /// The change count of the last text that was set here.
    since: AtomicI64,
    /// The change count that was told last. The process that reads may see it a moment later than the one
    /// that was asked for it, and who was told of a text must not get the one before it.
    told: AtomicI64,
    /// The last change count at which a question brought no text, or -1. One may come yet and the count stays:
    /// a copy that takes longer than `Patience::FINISHED`, or a person who allows the app after all. When one
    /// has come the count still says nothing: somebody else may have it with no text. Two where the process
    /// that looked was behind all the time: the count of its look, and the one that was told before.
    bare: [AtomicI64; 2],
    /// The last question that nobody waits for any more.
    given_up: AtomicU64,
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
            let speaks = speaks();
            let all = [Some(ARGUMENT), Some(&speaks), name.as_deref()];
            words(program()?, &all.into_iter().flatten().collect::<Vec<_>>())
        })
    }

    fn by(program: impl Fn() -> io::Result<Words> + Send + Sync + 'static) -> SystemPasteboard {
        SystemPasteboard {
            program: Box::new(program),
            stuck: STUCK,
            chance: A_CHANCE,
            reads: Mutex::default(),
            sets: Mutex::default(),
            setting: AtomicUsize::new(0),
            since: AtomicI64::new(0),
            told: AtomicI64::new(0),
            bare: [const { AtomicI64::new(-1) }; 2],
            given_up: AtomicU64::new(0),
        }
    }

    /// Have a process in `at`, a new one if need be.
    fn start<'a>(&self, at: &'a mut Place) -> Option<&'a Process> {
        if at.process.is_none() && at.rests.is_none_or(|until| Instant::now() >= until) {
            at.process = Process::start((self.program)(), self.stuck).ok();
            at.rests = at.process.is_none().then(|| Instant::now() + A_REST);
        }
        at.process.as_ref()
    }

    /// What the process that sets answers. It never waits for a person. None when there is no such process,
    /// or it does not answer.
    fn setter<T>(&self, ask: impl Fn(&UnixStream) -> io::Result<T>) -> Option<T> {
        let mut at = lock(&self.sets);
        // One that ended while nobody asked is no answer: a new one is asked.
        for _ in 0..2 {
            let stood = match ask(&self.start(&mut at)?.end) {
                Ok(said) => return Some(said),
                Err(e) => e.kind() == io::ErrorKind::WouldBlock,
            };
            at.process = None;
            at.rests = stood.then(|| Instant::now() + A_REST);
        }
        None
    }

    /// Whether a text is being set, or was since the pasteboard's count was `since`.
    fn changes(&self, since: i64) -> bool {
        self.setting.load(Ordering::SeqCst) != 0 || self.since.load(Ordering::SeqCst) != since
    }

    /// The pasteboard is at `count`, and this was known of it before: the last text that was set here, and what
    /// was told last. Where the counts have begun again, go on from there, unless there is a new one by now.
    fn is_at(&self, count: i64, since: i64, told: i64) {
        let o = Ordering::SeqCst;
        for (all, was) in [(&self.since, since), (&self.told, told)] {
            if count < was {
                let _ = all.compare_exchange(was, count, o, o);
            }
        }
    }
}

/// A text is being set for as long as this is there.
struct Setting<'a>(&'a AtomicUsize);

impl Setting<'_> {
    fn begins(texts: &AtomicUsize) -> Setting<'_> {
        texts.fetch_add(1, Ordering::SeqCst);
        Setting(texts)
    }
}

impl Drop for Setting<'_> {
    fn drop(&mut self) {
        self.0.fetch_sub(1, Ordering::SeqCst);
    }
}

fn put(mut end: &UnixStream, q: Question) -> io::Result<()> {
    let (skip, errno) = q.skip.unwrap_or((-1, 0));
    let mut question = vec![READ];
    question.extend_from_slice(&(q.max as u64).to_le_bytes());
    question.extend_from_slice(&skip.to_le_bytes());
    question.extend_from_slice(&errno.to_le_bytes());
    question.extend_from_slice(&q.since.to_le_bytes());
    end.write_all(&question)
}

/// Until there is something to read. An error when the answer has not been `wanted` for `chance`, `since`
/// when is kept from one call to the next.
fn wait(
    end: &UnixStream,
    chance: Duration,
    wanted: &dyn Fn() -> bool,
    since: &mut Option<Instant>,
) -> io::Result<()> {
    loop {
        if !wanted() && since.get_or_insert_with(Instant::now).elapsed() >= chance {
            return Err(io::ErrorKind::TimedOut.into());
        }
        let (fd, events, revents) = (end.as_raw_fd(), libc::POLLIN, 0);
        let mut p = libc::pollfd {
            fd,
            events,
            revents,
        };
        // SAFETY: one pollfd.
        match unsafe { libc::poll(&mut p, 1, A_ROUND.as_millis() as libc::c_int) } {
            0 => (),
            n if n > 0 => return Ok(()),
            _ => match io::Error::last_os_error() {
                e if e.kind() == io::ErrorKind::Interrupted => (),
                e => return Err(e),
            },
        }
    }
}

/// The pasteboard's change count. It needs no person, so it is not waited for longer than `stuck`.
fn count(
    mut end: &UnixStream,
    chance: Duration,
    stuck: Duration,
    wanted: &dyn Fn() -> bool,
) -> io::Result<i64> {
    end.write_all(&[COUNT])?;
    let begun = Instant::now();
    wait(
        end,
        chance,
        &|| wanted() && begun.elapsed() < stuck,
        &mut None,
    )?;
    Ok(i64::from_le_bytes(bytes(&mut end)?))
}

/// The kind of the answer, and the answer. `seen` is the change count of what the process looks at.
fn read(
    mut end: &UnixStream,
    q: Question,
    chance: Duration,
    wanted: &dyn Fn() -> bool,
    seen: &mut Option<i64>,
) -> io::Result<(u8, Result<Vec<u8>, u32>)> {
    put(end, q)?;
    let mut since = None;
    loop {
        // A person may be asked, so it is only here that there is no end to the time.
        wait(end, chance, wanted, &mut since)?;
        match bytes(&mut end)? {
            [LOOK] => *seen = Some(i64::from_le_bytes(bytes(&mut end)?)),
            [ANSWER] => break,
            _ => return Err(io::ErrorKind::InvalidData.into()),
        }
    }
    let [kind] = bytes(&mut end)?;
    let errno = u32::from_le_bytes(bytes(&mut end)?);
    let len = u64::from_le_bytes(bytes(&mut end)?);
    if len > q.max as u64 {
        return Err(io::ErrorKind::InvalidData.into());
    }
    let text = text(&mut end, len)?;
    Ok((kind, if errno == 0 { Ok(text) } else { Err(errno) }))
}

fn set(mut end: &UnixStream, text: &[u8]) -> io::Result<Option<i64>> {
    let mut head = vec![SET];
    head.extend_from_slice(&(text.len() as u64).to_le_bytes());
    end.write_all(&head)?;
    end.write_all(text)?;
    Ok(Some(i64::from_le_bytes(bytes(&mut end)?)).filter(|&count| count != -1))
}

impl SystemPasteboard {
    /// `text`, and for an answer the change count that it is about, where that is known.
    fn asks(
        &self,
        r: &mut Reads,
        max: usize,
        question: u64,
        at: &mut Option<i64>,
    ) -> Result<Vec<u8>, u32> {
        let wanted = || self.given_up.load(Ordering::SeqCst) < question;
        let (mut ended, mut empty) = (0, None);
        // One that ended while nobody asked is no answer: the question goes to a new one.
        while ended < 2 {
            let set = self.since.load(Ordering::SeqCst);
            let told = self.told.load(Ordering::SeqCst);
            let now = Instant::now();
            // A set that the other question had not seen yet ends the wait too.
            let holds = |p: &Pause| p.since == set && p.stood.is_none_or(|stood| set <= stood);
            let pause = r.pauses.filter(|p| now < p.until && holds(p));
            if !wanted() {
                break;
            }
            if let Some(p) = pause {
                let process = (now >= p.looks).then(|| self.start(&mut r.at)).flatten();
                match process.map(|at| count(&at.end, self.chance, self.stuck, &wanted)) {
                    None => thread::sleep(A_ROUND),
                    Some(Err(_)) => {
                        r.at.process = None;
                        r.looks_later();
                        let looks = Instant::now() + r.rest;
                        r.pauses = Some(Pause { looks, ..p });
                    }
                    Some(Ok(count)) if p.stood.is_some_and(|stood| stood != count) => {
                        r.looks_later();
                        r.pauses = Some(Pause { until: now, ..p });
                    }
                    Some(Ok(count)) if count < set.max(told) => {
                        let first = p.behind.unwrap_or(now);
                        let (behind, mut until) = (Some(first), p.until);
                        if now - first >= BEHIND {
                            // The counts have begun again, which ends the wait.
                            self.is_at(count, set, told);
                            until = now;
                        }
                        r.pauses = Some(Pause { behind, until, ..p });
                        thread::sleep(A_ROUND);
                    }
                    Some(Ok(count)) => {
                        let (stood, behind) = (Some(count), None);
                        r.pauses = Some(Pause { stood, behind, ..p });
                        thread::sleep(A_ROUND);
                    }
                }
                continue;
            }
            let process = self.start(&mut r.at).ok_or(E_IO)?;
            let since = self.since.load(Ordering::SeqCst);
            let told = self.told.load(Ordering::SeqCst);
            let (skip, mut count) = (r.skip, None);
            let q = Question {
                max,
                skip,
                since: since.max(told),
            };
            let said = read(&process.end, q, self.chance, &wanted, &mut count);
            let changes = self.changes(since);
            if let Some(count) = count {
                self.is_at(count, since, told);
            }
            if count.is_some_and(|count| skip.is_some_and(|(at, _)| count < at)) {
                r.skip = None;
            }
            if let Ok((kind, said)) = said {
                (r.pause, r.rest, r.pauses) = (Duration::ZERO, Duration::ZERO, None);
                // What is there by the count of an app's own set may be cleared and have no text yet.
                if kind == NOTHING && said.is_ok() && changes {
                    let first = *empty.get_or_insert_with(Instant::now);
                    if first.elapsed() < Patience::CHANGING {
                        thread::sleep(Patience::A_MOMENT);
                        continue;
                    }
                }
                if let (NO, Some(count)) = (kind, count) {
                    r.skip = Some((count, E_ACCES));
                }
                // Without a look it was left alone.
                *at = count.or(skip.map(|(count, _)| count));
                return said;
            }
            let crashed = r.at.process.take().is_some_and(Process::crashed);
            if !wanted() {
                let now = Instant::now();
                let lately = |p: Pause| now < p.until + A_LONG_REST;
                if !r.pauses.is_some_and(lately) {
                    (r.pause, r.rest) = (Duration::ZERO, Duration::ZERO);
                }
                r.pause = (r.pause * 2).clamp(A_REST, A_LONG_REST);
                r.pauses = Some(Pause {
                    until: now + r.pause,
                    since: self.since.load(Ordering::SeqCst),
                    stood: count,
                    looks: now + r.rest.max(A_REST),
                    behind: None,
                });
            }
            if let Some(count) = count {
                if crashed {
                    r.skip = Some((count, E_IO));
                }
                *at = Some(count).filter(|_| wanted());
                break;
            }
            ended += 1;
        }
        Err(E_IO)
    }
}

impl Pasteboard for SystemPasteboard {
    fn text(&self, max: usize, question: u64) -> Result<Vec<u8>, u32> {
        let mut r = lock(&self.reads);
        let mut at = None;
        let told = self.told.load(Ordering::SeqCst);
        let said = self.asks(&mut r, max, question, &mut at);
        let is_there = match &said {
            Ok(text) => !text.is_empty(),
            Err(errno) => *errno == E_FBIG,
        };
        // An errno without a look is about the count that was told last, for that one may be kept with it.
        // A question that was given up has no answer.
        let wanted = self.given_up.load(Ordering::SeqCst) < question;
        let at = at.or_else(|| wanted.then(|| self.told.load(Ordering::SeqCst)));
        if let (false, Some(count)) = (is_there, at) {
            self.bare[0].store(count, Ordering::SeqCst);
            self.bare[1].store(count.max(told), Ordering::SeqCst);
        }
        said
    }

    /// The process that stands in the pasteboard cannot be called back, so it ends.
    fn give_up(&self, question: u64) {
        self.given_up.store(question, Ordering::SeqCst);
    }

    fn can_set(&self) -> bool {
        let mut at = lock(&self.sets);
        if at.process.as_mut().is_some_and(Process::has_ended) {
            at.process = None;
        }
        self.start(&mut at).is_some()
    }

    fn count(&self) -> i64 {
        let count = self.setter(|mut end| {
            end.write_all(&[COUNT])?;
            let count = i64::from_le_bytes(bytes(&mut end)?);
            self.told.store(count, Ordering::SeqCst);
            Ok(count)
        });
        let bare = [0, 1].map(|i| self.bare[i].load(Ordering::SeqCst));
        count.filter(|count| !bare.contains(count)).unwrap_or(0)
    }

    fn set_text(&self, text: &[u8]) -> bool {
        let _setting = Setting::begins(&self.setting);
        let taken = self.setter(|end| {
            let count = set(end, text)?;
            if let Some(count) = count {
                self.since.store(count, Ordering::SeqCst);
            }
            Ok(count.is_some())
        });
        taken.unwrap_or(false)
    }
}

// ------------------------------------------------------------------------------------------------
// The process's own end.

/// What the program is with `ARGUMENT` and `rest` after it.
pub fn process(rest: &[String]) -> ! {
    let name = match rest {
        [s] if *s == speaks() => None,
        [s, name] if *s == speaks() => Some(NSString::from_str(name)),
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
    /// How many copies were looked at that had not been seen before.
    copies: u32,
    /// What the last look that brought nothing was.
    kind: u8,
    /// The last copy that was looked at may still get its text, but there was no end to them.
    unfinished: bool,
}

impl Patience {
    /// What a copy has when it is so old is all that it gets.
    const FINISHED: Duration = Duration::from_millis(200);
    const A_MOMENT: Duration = Duration::from_millis(10);
    /// A pasteboard that others change all the time is looked at for so long, and so many times at least.
    const CHANGING: Duration = Duration::from_secs(2);
    const COPIES: u32 = 8;
    /// No person answers a question so fast.
    const A_PERSON: Duration = Duration::from_millis(100);
    /// A program that was waited for so long for the text it promised does not bring it. A shorter wait says
    /// only that it was busy, and its text may be there now. macOS itself gives up after two minutes.
    const A_PROMISE: Duration = Duration::from_secs(60);

    /// `copy` is the last one of the question before.
    fn new(now: Instant, copy: Option<(i64, Instant)>) -> Patience {
        Patience {
            begun: now,
            looked: now,
            copy,
            copies: 0,
            kind: SAID,
            unfinished: false,
        }
    }

    fn look(&mut self, now: Instant, count: i64) {
        (self.looked, self.kind, self.unfinished) = (now, SAID, false);
        if self.copy.is_none_or(|(c, _)| c != count) {
            self.copy = Some((count, now));
            self.copies += 1;
        }
    }

    /// The last look brought nothing, or a text that is `offered` and did not come. How long to wait before
    /// the next one, or None for no other. Who was asked by macOS and said no is not asked again.
    fn again(
        &mut self,
        now: Instant,
        changed: bool,
        offered: bool,
        refused: bool,
    ) -> Option<Duration> {
        let took = now - self.looked;
        if refused && took >= Self::A_PERSON {
            self.kind = NO;
            return None;
        }
        self.kind = if offered { SAID } else { NOTHING };
        let more = self.copies < Self::COPIES || now - self.begun < Self::CHANGING;
        if changed {
            return more.then_some(Duration::ZERO);
        }
        if offered && took >= Self::A_PROMISE {
            return None;
        }
        let since = self.copy.map_or(self.looked, |(_, since)| since);
        let young = self.looked - since < Self::FINISHED;
        self.unfinished = young && !more;
        (young && more).then_some(Self::A_MOMENT)
    }
}

enum Request {
    Read(Question),
    Set(Vec<u8>),
    Count,
}

fn request(from: &mut impl Read) -> io::Result<Request> {
    let kind = bytes(from)?;
    if kind == [COUNT] {
        return Ok(Request::Count);
    }
    let n = u64::from_le_bytes(bytes(from)?);
    Ok(match kind {
        [READ] => Request::Read(Question {
            max: n as usize,
            skip: Some((
                i64::from_le_bytes(bytes(from)?),
                u32::from_le_bytes(bytes(from)?),
            ))
            .filter(|&(count, _)| count != -1),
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
    // AppKit is at work from here on, so that no look is slow because it is the first.
    autoreleasepool(|_| pasteboard().changeCount());
    say(&[READY]);
    let mut copy = None;
    for r in told {
        autoreleasepool(|_| match r {
            Request::Read(q) => {
                let mut patience = Patience::new(Instant::now(), copy);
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
                    Step::Nothing {
                        changed,
                        offered,
                        refused,
                    } => {
                        let wait = patience.again(Instant::now(), changed, offered, refused);
                        thread::sleep(wait.unwrap_or_default());
                        wait.is_some()
                    }
                };
                let (errno, text) = match text_of(&pasteboard(), q, &mut step) {
                    Ok(_) if patience.unfinished => (E_IO, Vec::new()),
                    Ok(text) => (0, text),
                    Err(errno) => (errno, Vec::new()),
                };
                copy = patience.copy;
                let (errno, len) = (errno.to_le_bytes(), (text.len() as u64).to_le_bytes());
                say(&[&[ANSWER, patience.kind][..], &errno, &len].concat());
                say(&text);
            }
            Request::Set(text) => {
                let count = set_on(&pasteboard(), &String::from_utf8_lossy(&text));
                say(&count.unwrap_or(-1).to_le_bytes());
            }
            Request::Count => say(&(pasteboard().changeCount() as i64).to_le_bytes()),
        });
    }
    leave(0)
}

#[cfg(test)]
pub mod tests {
    use super::super::board::{Board, Said};
    use super::super::snarf::tests::{Ends, Own};
    use super::*;
    use std::env::{args, current_exe};
    use std::fs;
    use std::sync::atomic::AtomicUsize;

    const LAST: &str = "--test-threads=1";
    /// Less than the two minutes after which macOS gives up a promise.
    const LONG: Duration = Duration::from_secs(60);

    #[test]
    #[ignore = "the process that the other tests start"]
    fn the_process() {
        let mine: Vec<String> = args().skip_while(|a| a != LAST).skip(1).collect();
        if !mine.is_empty() {
            process(&mine);
        }
    }

    /// `the_process`, with what `process` gets.
    fn command(speaks: &str, name: &str) -> io::Result<Words> {
        let this = module_path!().split_once("::").unwrap().1;
        let test = format!("{this}::the_process");
        words(
            program()?,
            &[&test, "--exact", "--ignored", LAST, speaks, name],
        )
    }

    fn start(own: &Own) -> Process {
        Process::start(command(&speaks(), &own.0), LONG).unwrap()
    }

    /// The pasteboard `own` through processes, and how many were started.
    pub fn through(own: &Own) -> (Arc<SystemPasteboard>, Arc<AtomicUsize>) {
        let started = Arc::new(AtomicUsize::new(0));
        let (name, counts) = (own.0.clone(), started.clone());
        let pb = SystemPasteboard::by(move || {
            counts.fetch_add(1, Ordering::SeqCst);
            command(&speaks(), &name)
        });
        (Arc::new(pb), started)
    }

    /// A pasteboard whose processes start and never answer.
    pub fn hung() -> SystemPasteboard {
        let say = "printf '\\002' >&0; exec cat";
        SystemPasteboard::by(move || words("/bin/sh".into(), &["-c", say]))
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
            assert!(lock(&pb.reads).at.process.is_none(), "it was ended");
            assert!(matches!(lock(&pb.reads).skip, Some((_, E_IO))));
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
            killed(lock(&pb.sets).process.as_ref().unwrap());
            killed(lock(&pb.reads).at.process.as_ref().unwrap());
            let text = n.to_string().into_bytes();
            assert!(pb.set_text(&text));
            assert_eq!(pb.text(9, 1), Ok(text));
            assert_eq!(started.load(Ordering::SeqCst), 2 + 2 * n);
        }
        assert_eq!(lock(&pb.reads).skip, None);
    }

    #[test]
    fn without_a_process_there_is_an_errno_and_a_set_is_refused() {
        let _ends = Ends::soon();
        let tries = Arc::new(AtomicUsize::new(0));
        let counts = tries.clone();
        let pb = SystemPasteboard::by(move || {
            // The others end at once, as another version of the app does.
            match counts.fetch_add(1, Ordering::SeqCst) {
                0 | 2 => Err(io::ErrorKind::NotFound.into()),
                _ => command("another", "nobody"),
            }
        });
        // None is started for a time after one that failed, however often somebody asks.
        for _ in 0..2 {
            let before = tries.load(Ordering::SeqCst);
            let begun = Instant::now();
            for _ in 0..100 {
                assert_eq!(pb.text(9, 1), Err(E_IO));
            }
            if begun.elapsed() < A_REST {
                assert_eq!(tries.load(Ordering::SeqCst), before + 1);
            }
            thread::sleep(A_REST);
        }
        let before = tries.load(Ordering::SeqCst);
        let begun = Instant::now();
        for _ in 0..100 {
            assert!(!pb.set_text(b"text") && !pb.can_set());
        }
        if begun.elapsed() < A_REST {
            assert_eq!(tries.load(Ordering::SeqCst), before + 1);
        }
        thread::sleep(A_REST);
        assert!(!pb.can_set());
        assert!(tries.load(Ordering::SeqCst) >= before + 2);
    }

    #[test]
    fn the_program_is_found_where_it_is() {
        assert_eq!(
            program().unwrap(),
            fs::canonicalize(current_exe().unwrap()).unwrap()
        );
    }

    fn signal(p: &Process, signal: libc::c_int) {
        // SAFETY: a child that nobody has waited for.
        assert_eq!(unsafe { libc::kill(p.pid.unwrap(), signal) }, 0);
    }

    /// End it and wait until it is, and leave its status for who asks.
    fn killed(p: &Process) {
        signal(p, libc::SIGKILL);
        let (pid, how) = (p.pid.unwrap(), libc::WEXITED | libc::WNOWAIT);
        // SAFETY: a child that nobody has waited for.
        let r = unsafe { libc::waitid(libc::P_PID, pid as _, &mut mem::zeroed(), how) };
        assert_eq!(r, 0);
    }

    /// The status that it ends with by itself.
    fn status(p: &mut Process) -> libc::c_int {
        let begun = Instant::now();
        while begun.elapsed() < LONG {
            if let Some(status) = p.status(libc::WNOHANG) {
                return status;
            }
            thread::sleep(Duration::from_millis(5));
        }
        panic!("it does not end");
    }

    fn code(p: &mut Process) -> Option<i32> {
        let status = status(p);
        libc::WIFEXITED(status).then(|| libc::WEXITSTATUS(status))
    }

    #[test]
    fn it_ends_with_the_app_also_while_it_waits_for_a_text() {
        let own = Own::new();
        for waits in [false, true] {
            let mut p = start(&own);
            let since = own.promises();
            if waits {
                let (max, skip) = (9, None);
                put(&p.end, Question { max, skip, since }).unwrap();
                assert_eq!(bytes::<1>(&mut &p.end).unwrap(), [LOOK]);
            }
            thread::sleep(Duration::from_millis(200));
            assert!(!p.has_ended(), "it stays while the app does");
            p.end.shutdown(std::net::Shutdown::Write).unwrap();
            assert_eq!(code(&mut p), Some(0), "{waits}");
            assert!(p.has_ended());
        }
    }

    #[test]
    fn only_what_says_that_it_is_ready_is_such_a_process() {
        let (own, soon) = (Own::new(), Duration::from_millis(500));
        let no = |program, stuck| Process::start(program, stuck).err().unwrap().kind();
        for speaks in ["another", "0000000000000000", env!("CARGO_PKG_VERSION")] {
            let ended = no(command(speaks, &own.0), LONG);
            assert_eq!(ended, io::ErrorKind::UnexpectedEof, "{speaks}");
        }
        let begun = Instant::now();
        assert_eq!(
            no(words("/bin/cat".into(), &[]), soon),
            io::ErrorKind::WouldBlock,
            "one that says nothing"
        );
        assert!(begun.elapsed() >= soon);
        assert_eq!(
            no(words("/nowhere".into(), &[]), LONG),
            io::ErrorKind::NotFound
        );
        let other = words("/bin/sh".into(), &["-c", "printf x >&0; read a"]);
        assert_eq!(no(other, LONG), io::ErrorKind::InvalidData);
        let both = [&include_bytes!("apart.rs")[..], include_bytes!("snarf.rs")].concat();
        let all = both.iter().fold(0xcbf2_9ce4_8422_2325, |h, b| {
            (h ^ u64::from(*b)).wrapping_mul(0x100_0000_01b3)
        });
        assert_eq!(SPEAKS, all);
    }

    #[test]
    fn a_process_that_never_says_that_it_is_ready_is_waited_for_once_by_all() {
        let _ends = Ends::soon();
        let mut pb = SystemPasteboard::by(|| words("/bin/cat".into(), &[]));
        pb.stuck = Duration::from_millis(500);
        let begun = Instant::now();
        thread::scope(|s| {
            for n in 0..20 {
                let pb = &pb;
                s.spawn(move || match n % 2 {
                    0 => assert!(!pb.can_set()),
                    _ => assert!(!pb.set_text(b"text")),
                });
            }
        });
        assert!(begun.elapsed() >= pb.stuck);
        assert!(begun.elapsed() < pb.stuck * 6, "{:?}", begun.elapsed());
        // One session's own texts, one after the other.
        thread::sleep(A_REST);
        let begun = Instant::now();
        for _ in 0..20 {
            assert!(!pb.set_text(b"text"));
        }
        assert!(begun.elapsed() < pb.stuck * 6, "{:?}", begun.elapsed());
    }

    #[test]
    fn it_has_nothing_of_the_apps_but_its_socket() {
        let own = Own::new();
        let mut pipe = [0; 2];
        // SAFETY: a pipe whose ends are not marked to go when a program starts, this thread's mask, and
        // a signal that no other test uses.
        let (mut end, held) = unsafe {
            assert_eq!(libc::pipe(pipe.as_mut_ptr()), 0);
            let mut held: libc::sigset_t = mem::zeroed();
            libc::sigaddset(&mut held, libc::SIGTERM);
            let mut was = mem::zeroed();
            libc::pthread_sigmask(libc::SIG_BLOCK, &held, &mut was);
            libc::signal(libc::SIGUSR2, libc::SIG_IGN);
            (fs::File::from_raw_fd(pipe[0]), was)
        };
        let (mut p, mut other) = (start(&own), start(&own));
        // SAFETY: the writing end is nobody else's, and the rest is as it was.
        unsafe {
            libc::signal(libc::SIGUSR2, libc::SIG_DFL);
            libc::pthread_sigmask(libc::SIG_SETMASK, &held, ptr::null_mut());
            libc::close(pipe[1]);
        }
        let (tell, told) = mpsc::channel();
        thread::spawn(move || tell.send(end.read(&mut [0]).unwrap()));
        assert_eq!(told.recv_timeout(LONG), Ok(0), "the pipe is at its end");
        assert!(!p.has_ended() && !other.has_ended(), "and they are there");
        for (p, with) in [(&mut p, libc::SIGTERM), (&mut other, libc::SIGUSR2)] {
            signal(p, with);
            let status = status(p);
            assert!(libc::WIFSIGNALED(status) && libc::WTERMSIG(status) == with);
        }
    }

    #[test]
    fn a_crash_is_told_from_an_end_and_nothing_is_left_of_either() {
        use libc::{SIGABRT, SIGBUS, SIGILL, SIGKILL, SIGSEGV, SIGTRAP};
        let own = Own::new();
        for with in [SIGTRAP, SIGSEGV, SIGBUS, SIGILL, SIGABRT, SIGKILL] {
            let p = start(&own);
            let pid = p.pid.unwrap();
            signal(&p, with);
            assert!(bytes::<1>(&mut &p.end).is_err(), "it is gone");
            assert_eq!(p.crashed(), with != SIGKILL, "signal {with}");
            // SAFETY: only a look at whether there is such a child.
            let left = unsafe { libc::waitpid(pid, ptr::null_mut(), libc::WNOHANG) };
            assert_eq!(left, -1, "signal {with}");
        }
        let p = start(&own);
        let pid = p.pid.unwrap();
        drop(p);
        // SAFETY: as above.
        assert_eq!(
            unsafe { libc::waitpid(pid, ptr::null_mut(), libc::WNOHANG) },
            -1
        );
    }

    /// The process that sets does not answer any more, and is waited for this long.
    fn stands(pb: &SystemPasteboard) -> Duration {
        let soon = Duration::from_secs(1);
        let at = lock(&pb.sets);
        let p = at.process.as_ref().unwrap();
        assert_eq!(p.end.read_timeout().unwrap(), Some(pb.stuck));
        assert_eq!(p.end.write_timeout().unwrap(), Some(pb.stuck));
        p.end.set_read_timeout(Some(soon)).unwrap();
        p.end.set_write_timeout(Some(soon)).unwrap();
        signal(p, libc::SIGSTOP);
        soon
    }

    #[test]
    fn a_set_that_stands_is_given_up_and_those_behind_it_do_not_wait_each_for_its_own_time() {
        let own = Own::new();
        let (pb, started) = through(&own);
        assert!(pb.can_set() && pb.can_set());
        assert_eq!(started.load(Ordering::SeqCst), 1);
        assert!(pb.set_text(b"text"));
        let soon = stands(&pb);
        let begun = Instant::now();
        let sets = thread::scope(|s| {
            let all: Vec<_> = (0..30).map(|_| s.spawn(|| pb.set_text(b"new"))).collect();
            let all = all.into_iter().map(|t| t.join().unwrap());
            all.collect::<Vec<_>>()
        });
        let took = begun.elapsed();
        assert!(took >= soon);
        // A thread that began when the rest was over has set its text.
        if took < soon + A_REST {
            assert_eq!(sets, [false; 30]);
            assert_eq!(pb.text(9, 1), Ok(b"text".to_vec()));
        }
        thread::sleep(A_REST);
        // One that is longer than what the socket holds stands before it is all written.
        assert!(pb.can_set());
        stands(&pb);
        assert!(!pb.set_text(&vec![b'x'; 1 << 20]));
        thread::sleep(A_REST);
        assert!(pb.set_text(b"new"));
        assert_eq!(pb.text(9, 2), Ok(b"new".to_vec()));
        // One that ended since is no process to set with.
        killed(lock(&pb.sets).process.as_ref().unwrap());
        let begun = started.load(Ordering::SeqCst);
        assert!(pb.can_set());
        assert_eq!(started.load(Ordering::SeqCst), begun + 1);
    }

    /// The app's end of a process that says what the test wants it to.
    fn pretends(own: &Own) -> (Process, UnixStream) {
        let mut p = start(own);
        let (end, its) = UnixStream::pair().unwrap();
        for s in [&end, &its] {
            s.set_read_timeout(Some(LONG)).unwrap();
        }
        p.end = end;
        (p, its)
    }

    /// The question that comes, and the answer to it after looks at these counts.
    fn answers(mut its: &UnixStream, looks: &[i64], kind: u8, errno: u32) -> Question {
        let Ok(Request::Read(q)) = request(&mut its) else {
            panic!("no read");
        };
        for count in looks {
            its.write_all(&[&[LOOK][..], &count.to_le_bytes()].concat())
                .unwrap();
        }
        let answer = [&[ANSWER, kind][..], &errno.to_le_bytes(), &[0; 8]].concat();
        its.write_all(&answer).unwrap();
        q
    }

    #[test]
    fn what_was_refused_is_left_alone_until_the_counts_begin_again() {
        let own = Own::new();
        let (pb, _) = through(&own);
        let (p, its) = pretends(&own);
        let its = &its;
        lock(&pb.reads).at.process = Some(p);
        pb.has(7);
        let ask = |looks: &[i64], (kind, errno), want: Option<(i64, u32)>| {
            thread::scope(|s| {
                let peer = s.spawn(move || answers(its, looks, kind, errno));
                let said = pb.text(9, 1);
                assert_eq!(said.err().unwrap_or(0), errno);
                assert_eq!(peer.join().unwrap().skip, want);
            })
        };
        let (nobody, no, left_alone) = ((SAID, E_ACCES), (NO, E_ACCES), (SAID, E_ACCES));
        ask(&[7], nobody, None);
        ask(&[7, 8], no, None);
        ask(&[], left_alone, Some((8, E_ACCES)));
        ask(&[], left_alone, Some((8, E_ACCES)));
        ask(&[9], (SAID, 0), Some((8, E_ACCES)));
        ask(&[9], (SAID, E_IO), Some((8, E_ACCES)));
        ask(&[8], no, Some((8, E_ACCES)));
        ask(&[3], (SAID, 0), Some((8, E_ACCES)));
        ask(&[8], (SAID, 0), None);
    }

    #[test]
    fn the_count_is_the_pasteboards_and_a_set_raises_it_by_one() {
        let own = Own::new();
        let (pb, started) = through(&own);
        let first = pb.count();
        for n in 1..=100 {
            assert!(pb.set_text(b"text"));
            assert_eq!(pb.count(), first + n);
        }
        // Another program's copy is seen a moment later.
        let theirs = own.holds("public.utf8-plain-text", b"theirs");
        assert_eq!(theirs, first + 101);
        let begun = Instant::now();
        while pb.count() != theirs {
            assert!(begun.elapsed() < BEHIND, "{} and not {theirs}", pb.count());
        }
        assert_eq!(pb.text(9, 1), Ok(b"theirs".to_vec()));
        assert_eq!(
            started.load(Ordering::SeqCst),
            2,
            "the one that sets says it"
        );
        // It does not wait for a text that stands.
        let promised = own.promises();
        thread::scope(|s| {
            let read = s.spawn(|| pb.text(9, 2));
            let begun = Instant::now();
            while pb.count() != promised && begun.elapsed() < LONG {}
            for _ in 0..100 {
                assert_eq!(pb.count(), promised);
            }
            let stood = !read.is_finished();
            pb.give_up(2);
            assert_eq!(joined(&pb, read), Err(E_IO));
            assert!(stood, "premise: a text stood meanwhile");
        });
        // One that ended is replaced, and what does not answer is not known.
        killed(lock(&pb.sets).process.as_ref().unwrap());
        assert_eq!(pb.count(), promised);
        let soon = stands(&pb);
        let begun = Instant::now();
        assert_eq!([pb.count(), pb.count()], [0, 0]);
        let took = begun.elapsed();
        assert!(
            took >= soon && took < soon * 2 + A_REST,
            "waited for once: {took:?}"
        );
        thread::sleep(A_REST);
        assert_eq!(pb.count(), promised);
    }

    #[test]
    fn a_text_is_no_older_than_the_count_that_was_told_before_it() {
        let own = Own::new();
        let (pb, _) = through(&own);
        let ((p, sets), (r, reads)) = (pretends(&own), pretends(&own));
        lock(&pb.sets).process = Some(p);
        lock(&pb.reads).at.process = Some(r);
        let told = |count: i64| {
            thread::scope(|s| {
                let peer = s.spawn(|| {
                    assert!(matches!(request(&mut &sets), Ok(Request::Count)));
                    (&sets).write_all(&count.to_le_bytes()).unwrap();
                });
                assert_eq!(pb.count(), count);
                peer.join().unwrap();
            })
        };
        // What the next question is told, and how far the pasteboard is when it is answered.
        let asks = |since: i64, at: i64| {
            thread::scope(|s| {
                let peer = s.spawn(|| answers(&reads, &[at], SAID, 0).since);
                assert_eq!(pb.text(9, 1), Ok(Vec::new()));
                assert_eq!(peer.join().unwrap(), since);
            })
        };
        asks(0, 4);
        told(6);
        asks(6, 6);
        // What was set here is known without a question, and the later one of both counts.
        pb.has(8);
        asks(8, 8);
        told(9);
        asks(9, 9);
        // The counts have begun again: whoever hears it first goes on from there.
        asks(9, 3);
        asks(3, 3);
        // Not as far back as the last set.
        told(7);
        asks(7, 5);
        asks(5, 5);
        told(2);
        asks(3, 3);
        pb.has(1);
        asks(2, 2);
        // A count that did not come is none, and takes nothing back.
        told(9);
        *lock(&pb.sets) = Place {
            process: None,
            rests: Some(Instant::now() + LONG),
        };
        assert_eq!(pb.count(), 0);
        asks(9, 9);
        // Whoever gave the question up has still heard where the counts are.
        thread::scope(|s| {
            let read = s.spawn(|| pb.text(9, 2));
            assert!(matches!(request(&mut &reads), Ok(Request::Read(_))));
            (&reads)
                .write_all(&[&[LOOK][..], &4i64.to_le_bytes()].concat())
                .unwrap();
            pb.give_up(2);
            assert_eq!(joined(&pb, read), Err(E_IO));
        });
        assert_eq!(pb.told.load(Ordering::SeqCst), 4);
    }

    #[test]
    fn a_count_whose_text_did_not_come_is_not_told_again() {
        let own = Own::new();
        let (pb, _) = through(&own);
        let copy = |text: &str| {
            own.with(|pb| {
                // SAFETY: an immutable framework constant.
                let kind = unsafe { objc2_app_kit::NSPasteboardTypeString };
                assert!(pb.setString_forType(&NSString::from_str(text), kind));
            })
        };
        let cleared = own.with(|pb| pb.clearContents()) as i64;
        pb.has(cleared);
        assert_eq!(pb.count(), cleared, "nobody has looked");
        assert_eq!(pb.text(9, 1), Ok(Vec::new()));
        assert_eq!(pb.count(), 0);
        // The rest of the copy, which counts for nothing. The process that reads sees it a moment later.
        copy("late");
        assert_eq!(pb.count(), 0, "nobody has looked again");
        let begun = Instant::now();
        while pb.text(9, 1) != Ok(b"late".to_vec()) {
            assert_eq!(pb.count(), 0);
            assert!(begun.elapsed() < BEHIND);
        }
        assert_eq!(pb.count(), 0, "another may have it with no text");
        // A set that empties it, and one that does not.
        assert!(pb.set_text(b""));
        assert_eq!(pb.count(), cleared + 1);
        assert_eq!(pb.text(9, 1), Ok(Vec::new()));
        assert_eq!(pb.count(), 0);
        assert!(pb.set_text(b"text"));
        assert_eq!(pb.count(), cleared + 2, "another copy");
        assert_eq!(pb.text(9, 1), Ok(b"text".to_vec()));
        assert_eq!(pb.count(), cleared + 2);
        // What is too long is there.
        assert_eq!(pb.text(3, 1), Err(E_FBIG));
        assert_eq!(pb.count(), cleared + 2);
    }

    #[test]
    fn what_becomes_of_a_question_says_whether_its_count_is_known() {
        let own = Own::new();
        let (pb, _) = through(&own);
        let (p, its) = pretends(&own);
        lock(&pb.reads).at.process = Some(p);
        let is_bare = |pb: &SystemPasteboard| [0, 1].map(|i| pb.bare[i].load(Ordering::SeqCst));
        let bare_at = |looks: &[i64], (kind, errno), want| {
            thread::scope(|s| {
                let peer = s.spawn(|| answers(&its, looks, kind, errno));
                assert_eq!(pb.text(9, 1).err().unwrap_or(0), errno);
                peer.join().unwrap();
            });
            assert_eq!(is_bare(&pb), want, "{looks:?}");
        };
        let bare = |looks: &[i64], what, want| bare_at(looks, what, [want; 2]);
        bare(&[5], (NOTHING, 0), 5);
        bare(&[6, 7], (SAID, E_IO), 7);
        bare(&[8], (SAID, E_FBIG), 7);
        // A person says no, and the next question is about the same without a look.
        bare(&[9], (NO, E_ACCES), 9);
        pb.bare[0].store(-1, Ordering::SeqCst);
        pb.bare[1].store(-1, Ordering::SeqCst);
        bare(&[], (SAID, E_ACCES), 9);
        // One that is given up has no answer.
        let ends = |its: &UnixStream, ask: u64, end: &dyn Fn()| {
            thread::scope(|s| {
                let read = s.spawn(|| pb.text(9, ask));
                assert!(matches!(request(&mut &*its), Ok(Request::Read(_))));
                let look = [&[LOOK][..], &10i64.to_le_bytes()].concat();
                (&*its).write_all(&look).unwrap();
                end();
                assert_eq!(joined(&pb, read), Err(E_IO));
            });
            is_bare(&pb)
        };
        assert_eq!(ends(&its, 2, &|| pb.give_up(2)), [9; 2]);
        // One whose process has ended has: an errno.
        let (p, its) = pretends(&own);
        let mut r = Reads::default();
        r.at.process = Some(p);
        *lock(&pb.reads) = r;
        let gone = || its.shutdown(std::net::Shutdown::Both).unwrap();
        assert_eq!(ends(&its, 3, &gone), [10; 2]);
        // One that sees the pasteboard as it was before the count that was told: that one may be kept too.
        let (p, its) = pretends(&own);
        let mut r = Reads::default();
        r.at.process = Some(p);
        *lock(&pb.reads) = r;
        pb.told.store(12, Ordering::SeqCst);
        let (peer, said) = thread::scope(|s| {
            let peer = s.spawn(|| answers(&its, &[11], NOTHING, 0));
            (pb.text(9, 4), peer.join())
        });
        assert_eq!((peer, said.is_ok()), (Ok(Vec::new()), true));
        assert_eq!(is_bare(&pb), [11, 12]);
        // Where there is no process to look, a guest may keep the errno with the count that it was told.
        let none = SystemPasteboard::by(|| words("/nowhere".into(), &[]));
        none.told.store(12, Ordering::SeqCst);
        none.give_up(4);
        assert_eq!(none.text(9, 4), Err(E_IO));
        assert_eq!(is_bare(&none), [-1; 2], "given up: no answer");
        assert_eq!(none.text(9, 5), Err(E_IO));
        assert_eq!(is_bare(&none), [12; 2]);
    }

    #[test]
    fn a_set_is_what_the_next_question_is_told_and_one_that_was_refused_is_none() {
        let own = Own::new();
        let (pb, _) = through(&own);
        let (p, its) = pretends(&own);
        lock(&pb.sets).process = Some(p);
        for (said, taken, since) in [(5i64, true, 5), (-1, false, 5), (6, true, 6)] {
            thread::scope(|s| {
                let peer = s.spawn(|| {
                    assert!(matches!(request(&mut &its), Ok(Request::Set(t)) if t == b"text"));
                    assert!(pb.changes(pb.since.load(Ordering::SeqCst)));
                    (&its).write_all(&said.to_le_bytes()).unwrap();
                });
                assert_eq!(pb.set_text(b"text"), taken);
                peer.join().unwrap();
            });
            assert!(!pb.changes(since), "it is set");
            assert_eq!(pb.since.load(Ordering::SeqCst), since);
        }
        // The counts begin again. What a set has reached meanwhile stands.
        let (p, its) = pretends(&own);
        lock(&pb.reads).at.process = Some(p);
        for (at, meanwhile, then) in [(6, None, 2), (2, None, 1), (1, Some(4), 4)] {
            thread::scope(|s| {
                let peer = s.spawn(|| {
                    let Ok(Request::Read(q)) = request(&mut &its) else {
                        panic!("no read");
                    };
                    if let Some(count) = meanwhile {
                        pb.has(count);
                    }
                    let count: i64 = if meanwhile.is_some() { 0 } else { then };
                    let look = [&[LOOK][..], &count.to_le_bytes()].concat();
                    let answer = [&[ANSWER, NOTHING][..], &[0; 12]].concat();
                    (&its).write_all(&[look, answer].concat()).unwrap();
                    if let Some(count) = meanwhile {
                        // Nothing was there, but there is by now.
                        assert_eq!(answers(&its, &[count], NOTHING, 0).since, count);
                    }
                    q.since
                });
                assert_eq!(pb.text(9, 1), Ok(Vec::new()));
                assert_eq!(peer.join().unwrap(), at);
            });
            assert_eq!(pb.since.load(Ordering::SeqCst), then);
        }
    }

    /// What `read` has at its end. Its scope waits for it before the test can fail, so a question
    /// that has none is given up here.
    fn ends<T>(
        pb: &SystemPasteboard,
        read: thread::ScopedJoinHandle<T>,
        meanwhile: impl Fn(),
    ) -> T {
        let begun = Instant::now();
        while !read.is_finished() {
            if begun.elapsed() >= LONG {
                pb.give_up(u64::MAX);
                panic!("the question has no end");
            }
            meanwhile();
        }
        read.join().unwrap()
    }

    fn joined<T>(pb: &SystemPasteboard, read: thread::ScopedJoinHandle<T>) -> T {
        ends(pb, read, || thread::sleep(Duration::from_millis(1)))
    }

    /// Answer each question of `read` with no text until it has one that it takes.
    fn nothing_until_it_ends<T>(
        (pb, its): (&SystemPasteboard, &UnixStream),
        read: thread::ScopedJoinHandle<T>,
    ) -> T {
        ends(pb, read, || {
            let (fd, events, revents) = (its.as_raw_fd(), libc::POLLIN, 0);
            let mut more = libc::pollfd {
                fd,
                events,
                revents,
            };
            // SAFETY: one pollfd.
            if unsafe { libc::poll(&mut more, 1, 10) } == 1 {
                answers(its, &[1], NOTHING, 0);
            }
        })
    }

    #[test]
    fn nothing_there_while_a_text_is_set_is_no_answer() {
        let own = Own::new();
        let (pb, _) = through(&own);
        let (p, its) = pretends(&own);
        lock(&pb.reads).at.process = Some(p);
        thread::scope(|s| {
            let set = Setting::begins(&pb.setting);
            let read = s.spawn(|| pb.text(9, 1));
            // A person may have been asked first.
            thread::sleep(Patience::CHANGING);
            answers(&its, &[1], NOTHING, 0);
            answers(&its, &[1], NOTHING, 0);
            drop(set);
            assert_eq!(nothing_until_it_ends((&pb, &its), read), Ok(Vec::new()));
        });
        // A count that is asked for is no text that is set.
        thread::scope(|s| {
            let _asked = lock(&pb.sets);
            let read = s.spawn(|| pb.text(9, 1));
            answers(&its, &[1], NOTHING, 0);
            its.set_read_timeout(Some(A_REST)).unwrap();
            assert!(request(&mut &its).is_err(), "it was the answer");
            assert_eq!(joined(&pb, read), Ok(Vec::new()));
        });
        its.set_read_timeout(Some(LONG)).unwrap();
        // One that stands does not hold the question up for good, and an empty text is a text.
        let _set = Setting::begins(&pb.setting);
        thread::scope(|s| {
            let read = s.spawn(|| pb.text(9, 1));
            answers(&its, &[1], SAID, 0);
            assert_eq!(joined(&pb, read), Ok(Vec::new()));
        });
        let begun = Instant::now();
        thread::scope(|s| {
            let read = s.spawn(|| pb.text(9, 1));
            assert_eq!(nothing_until_it_ends((&pb, &its), read), Ok(Vec::new()));
        });
        assert!(begun.elapsed() >= Patience::CHANGING);
    }

    #[test]
    fn questions_that_are_given_up_in_a_loop_start_fewer_and_fewer_processes() {
        let own = Own::new();
        let (pb, started) = through(&own);
        let board = Board::new(pb.clone(), 9);
        pb.has(own.promises());
        let begun = Instant::now();
        let mut ask = 0;
        // Each has its chance, and the next one begins a second after it. What waits longer each time is the
        // question for the text.
        while started.load(Ordering::SeqCst) < 4 {
            ask += 1;
            let told = asked(&board, ask);
            thread::sleep(Duration::from_millis(20));
            board.forget(1, ask);
            drop(told);
            assert!(begun.elapsed() < LONG);
        }
        assert!(begun.elapsed() >= (A_CHANCE + A_REST) * 3);
        assert!(ask > 20);
        // One that is answered ends that.
        pb.has(own.holds("public.utf8-plain-text", b"well"));
        let said = asked(&board, ask + 1).recv_timeout(LONG).unwrap();
        assert_eq!(said.unwrap()[..], b"well"[..]);
        assert_eq!(lock(&pb.reads).pause, Duration::ZERO);
    }

    /// How long one that is given up now makes the next one wait, and after what time that looks at the count,
    /// after one with these two that waited until `ago`.
    fn given_up_after(before: (Duration, Duration), ago: Duration) -> (Duration, Duration) {
        let own = Own::new();
        let (pb, _) = through(&own);
        let (p, its) = pretends(&own);
        {
            let mut r = lock(&pb.reads);
            r.at.process = Some(p);
            let until = Instant::now() - ago;
            let p = Pause {
                until,
                since: 0,
                stood: None,
                looks: until,
                behind: None,
            };
            ((r.pause, r.rest), r.pauses) = (before, Some(p));
        }
        thread::scope(|s| {
            let read = s.spawn(|| pb.text(9, 1));
            assert!(matches!(request(&mut &its), Ok(Request::Read(_))));
            (&its)
                .write_all(&[&[LOOK][..], &7i64.to_le_bytes()].concat())
                .unwrap();
            pb.give_up(1);
            assert_eq!(joined(&pb, read), Err(E_IO));
        });
        let r = lock(&pb.reads);
        let p = r.pauses.unwrap();
        assert_eq!(p.stood, Some(7));
        assert!(p.until <= Instant::now() + r.pause);
        (r.pause, p.looks + r.pause - p.until)
    }

    #[test]
    fn what_was_given_up_long_ago_is_forgotten() {
        let _ends = Ends::soon();
        let (one, four, now) = (A_REST, A_REST * 4, Duration::ZERO);
        assert_eq!(given_up_after((four, now), now), (A_REST * 8, one));
        assert_eq!(given_up_after((four, four), now), (A_REST * 8, four));
        assert_eq!(given_up_after((A_REST * 8, now), now), (A_LONG_REST, one));
        assert_eq!(given_up_after((four, four), A_LONG_REST), (one, one));
    }

    /// The next question waits, after one that stood on this change count and was given up a while ago.
    fn pauses(pb: &SystemPasteboard, since: i64, stood: Option<i64>) {
        let (until, looks) = (Instant::now() + LONG, Instant::now());
        lock(&pb.reads).pauses = Some(Pause {
            until,
            since,
            stood,
            looks,
            behind: None,
        });
    }

    #[test]
    fn a_text_that_another_program_copies_is_read_at_once_whatever_was_given_up() {
        let own = Own::new();
        let (pb, started) = through(&own);
        let stood = own.promises();
        pauses(&pb, 0, Some(stood));
        let begun = Instant::now();
        thread::scope(|s| {
            let _end = GivesUp(&pb);
            let read = s.spawn(|| pb.text(9, 1));
            thread::sleep(A_REST);
            assert!(!read.is_finished(), "nobody has copied anything");
            own.holds("public.utf8-plain-text", b"theirs");
            assert_eq!(joined(&pb, read), Ok(b"theirs".to_vec()));
        });
        assert!(begun.elapsed() < LONG);
        assert_eq!(started.load(Ordering::SeqCst), 1);
    }

    /// No question of a test that has failed waits on.
    struct GivesUp<'a>(&'a SystemPasteboard);

    impl Drop for GivesUp<'_> {
        fn drop(&mut self) {
            if thread::panicking() {
                self.0.give_up(u64::MAX);
            }
        }
    }

    #[test]
    fn while_it_waits_the_count_alone_is_asked_for() {
        let own = Own::new();
        let (pb, started) = through(&own);
        let (p, its) = pretends(&own);
        lock(&pb.reads).at.process = Some(p);
        pauses(&pb, 0, Some(5));
        let count = |says: i64| counts(&its, says);
        thread::scope(|s| {
            let _end = GivesUp(&pb);
            let read = s.spawn(|| pb.text(9, 1));
            let (begun, mut asks) = (Instant::now(), 0);
            while begun.elapsed() < A_REST {
                count(5);
                asks += 1;
            }
            assert!(
                asks <= 1 + 2 * A_REST.as_millis() / A_ROUND.as_millis(),
                "{asks}"
            );
            // Also one that is lower: the counts have begun again.
            count(4);
            answers(&its, &[4], SAID, 0);
            assert_eq!(joined(&pb, read), Ok(Vec::new()));
        });
        assert!(lock(&pb.reads).pauses.is_none());
        // When the other one had not looked, the first count is the one that it stood on.
        pauses(&pb, 0, None);
        thread::scope(|s| {
            let _end = GivesUp(&pb);
            let read = s.spawn(|| pb.text(9, 2));
            [5, 5, 6].into_iter().for_each(count);
            answers(&its, &[6], SAID, 0);
            assert_eq!(joined(&pb, read), Ok(Vec::new()));
        });
        // Not at once.
        pauses(&pb, 0, Some(5));
        lock(&pb.reads).pauses.as_mut().unwrap().looks += LONG;
        its.set_read_timeout(Some(A_REST)).unwrap();
        thread::scope(|s| {
            let _end = GivesUp(&pb);
            let read = s.spawn(|| pb.text(9, 3));
            assert!(request(&mut &its).is_err(), "nothing is asked");
            pb.give_up(3);
            assert_eq!(joined(&pb, read), Err(E_IO));
        });
        // One that does not come is given up with the question, and the next process looks later.
        its.set_read_timeout(Some(LONG)).unwrap();
        pauses(&pb, 0, Some(5));
        thread::scope(|s| {
            let _end = GivesUp(&pb);
            let read = s.spawn(|| pb.text(9, 4));
            assert!(matches!(request(&mut &its), Ok(Request::Count)));
            let begun = Instant::now();
            pb.give_up(4);
            assert_eq!(joined(&pb, read), Err(E_IO));
            assert!(begun.elapsed() < LONG);
            let r = lock(&pb.reads);
            assert!(r.at.process.is_none());
            assert_eq!(r.rest, A_REST * 2);
            assert!(r.pauses.unwrap().looks >= begun + r.rest);
        });
        assert_eq!(started.load(Ordering::SeqCst), 0);
    }

    /// The question for the count that comes, and this answer.
    fn counts(mut its: &UnixStream, says: i64) {
        assert!(matches!(request(&mut its), Ok(Request::Count)));
        its.write_all(&says.to_le_bytes()).unwrap();
    }

    #[test]
    fn a_count_that_does_not_come_is_not_waited_for_without_an_end() {
        let own = Own::new();
        let (pb, _) = through(&own);
        let mut pb = Arc::into_inner(pb).unwrap();
        pb.stuck = Duration::from_millis(500);
        let (p, its) = pretends(&own);
        lock(&pb.reads).at.process = Some(p);
        pauses(&pb, 0, Some(5));
        let begun = Instant::now();
        thread::scope(|s| {
            let _end = GivesUp(&pb);
            let read = s.spawn(|| pb.text(9, 1));
            assert!(matches!(request(&mut &its), Ok(Request::Count)));
            // The process is ended while somebody still waits for the answer.
            let gone = bytes::<1>(&mut &its).unwrap_err().kind();
            assert_eq!(gone, io::ErrorKind::UnexpectedEof);
            assert!(begun.elapsed() >= pb.stuck);
            pb.give_up(1);
            assert_eq!(joined(&pb, read), Err(E_IO));
        });
    }

    #[test]
    fn beside_a_program_that_copies_all_the_time_each_wait_lets_the_count_be_for_longer() {
        let own = Own::new();
        let (pb, _) = through(&own);
        let begins = |ask: u64, stood: i64| {
            let (p, its) = pretends(&own);
            pauses(&pb, 0, Some(stood));
            let mut r = lock(&pb.reads);
            r.at.process = Some(p);
            (its, ask, stood)
        };
        let mut long = Vec::new();
        for n in 1..=5 {
            let (its, ask, stood) = begins(n, n as i64);
            thread::scope(|s| {
                let _end = GivesUp(&pb);
                let read = s.spawn(|| pb.text(9, ask));
                // A copy ends the wait, and the question for the text is given up again.
                counts(&its, stood + 1);
                assert!(matches!(request(&mut &its), Ok(Request::Read(_))));
                let look = [&[LOOK][..], &(stood + 1).to_le_bytes()].concat();
                (&its).write_all(&look).unwrap();
                pb.give_up(ask);
                assert_eq!(joined(&pb, read), Err(E_IO));
            });
            let r = lock(&pb.reads);
            let p = r.pauses.unwrap();
            assert_eq!(p.stood, Some(stood + 1));
            long.push((r.pause.as_secs(), (p.looks + r.pause - p.until).as_secs()));
        }
        assert_eq!(long, [(1, 2), (2, 4), (4, 8), (8, 10), (10, 10)]);
        // One that is answered ends that.
        let (its, ask, stood) = begins(6, 6);
        thread::scope(|s| {
            let _end = GivesUp(&pb);
            let read = s.spawn(|| pb.text(9, ask));
            counts(&its, stood + 1);
            answers(&its, &[stood + 1], SAID, 0);
            assert_eq!(joined(&pb, read), Ok(Vec::new()));
        });
        let r = lock(&pb.reads);
        assert_eq!((r.pause, r.rest), (Duration::ZERO, Duration::ZERO));
    }

    #[test]
    fn a_text_that_was_set_while_the_other_question_stood_is_asked_for_at_once() {
        let own = Own::new();
        let (pb, _) = through(&own);
        let (p, its) = pretends(&own);
        lock(&pb.reads).at.process = Some(p);
        pb.has(7);
        pauses(&pb, 7, Some(5));
        thread::scope(|s| {
            let _end = GivesUp(&pb);
            let read = s.spawn(|| pb.text(9, 1));
            assert_eq!(answers(&its, &[7], SAID, 0).since, 7);
            assert_eq!(joined(&pb, read), Ok(Vec::new()));
        });
    }

    #[test]
    fn counts_that_have_begun_again_are_seen_also_where_nobody_waits_for_long() {
        let own = Own::new();
        let (pb, _) = through(&own);
        let (p, its) = pretends(&own);
        lock(&pb.reads).at.process = Some(p);
        pb.has(1000);
        pauses(&pb, 1000, None);
        thread::scope(|s| {
            let _end = GivesUp(&pb);
            let read = s.spawn(|| pb.text(9, 1));
            // One that is behind for a moment has not: it is a process that has not seen the set yet.
            counts(&its, 3);
            counts(&its, 1000);
            pb.give_up(1);
            // A count may be on its way, and is none that is waited for.
            its.set_read_timeout(Some(A_REST)).unwrap();
            if let Ok(Request::Count) = request(&mut &its) {
                (&its).write_all(&1000i64.to_le_bytes()).unwrap();
            }
            assert_eq!(joined(&pb, read), Err(E_IO));
        });
        its.set_read_timeout(Some(LONG)).unwrap();
        let p = lock(&pb.reads).pauses.unwrap();
        assert!(p.stood == Some(1000) && p.behind.is_none());
        // It is the last set that they are behind, or what was told last.
        for (since, told, ask) in [(1000, 0, 2), (3, 1000, 3)] {
            pb.has(since);
            pb.told.store(told, Ordering::SeqCst);
            begin_again(&pb, &its, ask);
            assert!(pb.since.load(Ordering::SeqCst) == 3 && pb.told.load(Ordering::SeqCst) <= 3);
        }
    }

    /// The question `ask` waits, and the pasteboard is at 3 by now.
    fn begin_again(pb: &SystemPasteboard, mut its: &UnixStream, ask: u64) {
        pauses(pb, pb.since.load(Ordering::SeqCst), None);
        thread::scope(|s| {
            let _end = GivesUp(pb);
            let read = s.spawn(move || pb.text(9, ask));
            let begun = Instant::now();
            let q = loop {
                match request(&mut its) {
                    Ok(Request::Count) => its.write_all(&3i64.to_le_bytes()).unwrap(),
                    Ok(Request::Read(q)) => break q,
                    _ => panic!("neither"),
                }
                assert!(begun.elapsed() < BEHIND * 10);
            };
            assert_eq!(q.since, 3);
            assert!(begun.elapsed() >= BEHIND);
            let look = [&[LOOK][..], &3i64.to_le_bytes()].concat();
            let answer = [&[ANSWER, SAID][..], &[0; 12]].concat();
            its.write_all(&[look, answer].concat()).unwrap();
            assert_eq!(joined(&pb, read), Ok(Vec::new()));
        });
        assert_eq!(pb.since.load(Ordering::SeqCst), 3);
    }

    #[test]
    fn a_text_comes_after_the_counts_have_begun_again_though_each_question_is_given_up_soon() {
        let own = Own::new();
        let (pb, _) = through(&own);
        let board = Board::new(pb.clone(), 9);
        pb.has(own.holds("public.utf8-plain-text", b"theirs") + 1000);
        let begun = Instant::now();
        for ask in 1.. {
            let told = asked(&board, ask);
            if let Ok(said) = told.recv_timeout(A_REST) {
                assert_eq!(said.unwrap()[..], b"theirs"[..]);
                break;
            }
            board.forget(1, ask);
            assert!(begun.elapsed() < LONG);
        }
    }

    #[test]
    fn a_text_that_the_app_has_set_is_read_at_once_whatever_was_given_up() {
        let own = Own::new();
        let (pb, _) = through(&own);
        let pauses = |since| pauses(&pb, since, None);
        pauses(0);
        assert!(pb.set_text(b"mine"));
        let begun = Instant::now();
        assert_eq!(pb.text(9, 1), Ok(b"mine".to_vec()));
        assert!(begun.elapsed() < LONG);
        // Without another set it waits, and can be given up meanwhile.
        lock(&pb.reads).at.process = None;
        pauses(pb.since.load(Ordering::SeqCst));
        thread::scope(|s| {
            let read = s.spawn(|| pb.text(9, 1));
            thread::sleep(A_REST);
            assert!(!read.is_finished());
            pb.give_up(1);
            assert_eq!(joined(&pb, read), Err(E_IO));
        });
    }

    #[test]
    fn an_answer_says_whether_a_text_was_offered() {
        let own = Own::new();
        let (pb, _) = through(&own);
        let mut p = start(&own);
        let kind = || {
            let q = Question {
                max: 9,
                skip: None,
                since: 0,
            };
            read(&p.end, q, LONG, &|| true, &mut None).unwrap()
        };
        own.with(|pb| pb.clearContents());
        assert_eq!(kind(), (NOTHING, Ok(Vec::new())));
        assert!(pb.set_text(b""));
        let set = Instant::now();
        while kind() != (SAID, Ok(Vec::new())) {
            assert!(set.elapsed() < LONG, "an empty text is offered");
        }
        assert!(pb.set_text(b"text"));
        while kind() != (SAID, Ok(b"text".to_vec())) {
            assert!(set.elapsed() < LONG);
        }
        assert!(!p.has_ended());
    }

    #[test]
    fn a_pasteboard_that_never_rests_holds_no_question_for_good() {
        let own = Own::new();
        let (pb, _) = through(&own);
        let said = || {
            thread::scope(|s| {
                let read = s.spawn(|| pb.text(9, 1));
                let begun = Instant::now();
                while !read.is_finished() {
                    own.with(|pb| pb.clearContents());
                    thread::sleep(Duration::from_millis(20));
                    assert!(begun.elapsed() < LONG, "it does not end");
                }
                joined(&pb, read)
            })
        };
        // A Mac that is busy may let one copy rest for as long as a finished one does.
        assert!((0..5).any(|_| said() == Err(E_IO)));
    }

    #[test]
    fn a_question_that_is_given_up_ends_though_the_pasteboard_changes_all_the_time() {
        let own = Own::new();
        let (pb, _) = through(&own);
        let (p, its) = pretends(&own);
        lock(&pb.reads).at.process = Some(p);
        thread::scope(|s| {
            let read = s.spawn(|| {
                let said = pb.text(9, 1);
                (said, Instant::now())
            });
            assert!(matches!(request(&mut &its), Ok(Request::Read(_))));
            let mut given_up = None;
            for n in 0i64.. {
                if (&its)
                    .write_all(&[&[LOOK][..], &n.to_le_bytes()].concat())
                    .is_err()
                {
                    break;
                }
                thread::sleep(Duration::from_millis(5));
                assert!(n < 10_000, "it does not end");
                if n == 100 {
                    assert!(!read.is_finished(), "it stands while somebody waits");
                    given_up = Some(Instant::now());
                    pb.give_up(1);
                }
            }
            let (said, at) = joined(&pb, read);
            assert_eq!(said, Err(E_IO));
            assert!(at - given_up.unwrap() >= A_CHANCE);
        });
    }

    /// The memory that is a process's own, in bytes.
    fn footprint(p: &Process) -> u64 {
        // SAFETY: a structure of the version that is asked for.
        unsafe {
            let mut r: libc::rusage_info_v0 = mem::zeroed();
            let into = (&raw mut r).cast();
            let said = libc::proc_pid_rusage(p.pid.unwrap(), libc::RUSAGE_INFO_V0, into);
            assert_eq!(said, 0);
            r.ri_phys_footprint
        }
    }

    #[test]
    fn a_text_that_was_read_or_set_is_not_kept() {
        let own = Own::new();
        let (pb, _) = through(&own);
        let text = vec![b'x'; 1 << 20];
        let round = |from: u64| {
            for n in from..from + 100 {
                assert!(pb.set_text(&text));
                assert!(pb.text(text.len(), n).as_ref() == Ok(&text));
            }
            let (sets, reads) = (lock(&pb.sets), lock(&pb.reads));
            [&sets.process, &reads.at.process].map(|p| footprint(p.as_ref().unwrap()))
        };
        let (first, then) = (round(1), round(101));
        for (a, b) in first.into_iter().zip(then) {
            assert!(b < a + (30 << 20), "{first:?} and then {then:?}");
        }
    }

    fn asked(board: &Board, ask: u64) -> mpsc::Receiver<Said> {
        let (tell, told) = mpsc::channel();
        assert!(board.ask(1, ask, move |said| drop(tell.send(said))));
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
    fn a_question_that_is_taken_back_and_answered_soon_costs_no_process() {
        let own = Own::new();
        let (pb, started) = through(&own);
        let mut pb = Arc::into_inner(pb).unwrap();
        pb.chance = LONG;
        let pb = Arc::new(pb);
        let board = Board::new(pb.clone(), 9);
        let mut stood = 0;
        // With a text, and with none, which is looked for until the copy is an old one.
        for text in [&b"text"[..], b""] {
            pb.has(own.with(|pb| pb.clearContents()) as i64);
            if !text.is_empty() {
                assert!(pb.set_text(text));
            }
            for ask in 1..200 {
                let told = asked(&board, ask);
                while board.askers() > 0 {
                    thread::yield_now();
                }
                stood += board.forget(1, ask) as u32;
                drop(told);
            }
            let said = asked(&board, 200).recv_timeout(LONG).unwrap();
            assert_eq!(said.unwrap()[..], *text);
        }
        assert_ne!(stood, 0, "none was taken back while it stood");
        assert_eq!(started.load(Ordering::SeqCst), 2);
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
        let _ends = Ends::soon();
        let begun = Instant::now();
        let ms = |n| begun + Duration::from_millis(n);
        let (soon, at_once) = (Some(Patience::A_MOMENT), Some(Duration::ZERO));
        // A copy that may not be finished, until a look at 200 ms or later; also when it is not the first.
        for offered in [false, true] {
            let mut p = Patience::new(ms(0), None);
            p.look(ms(5), 7);
            assert_eq!(p.again(ms(5), false, offered, false), soon);
            p.look(ms(204), 7);
            assert_eq!(
                p.again(ms(60_203), false, offered, false),
                soon,
                "the look counts and not the answer"
            );
            p.look(ms(205), 7);
            assert_eq!(p.again(ms(205), false, offered, false), None);
            p.look(ms(206), 8);
            assert_eq!(p.again(ms(206), false, offered, false), soon);
            p.look(ms(406), 8);
            assert_eq!(p.again(ms(406), false, offered, false), None);
        }
        // Who was waited for so long does not bring it, and has not been asked when nothing is offered.
        for (changed, offered, want) in [
            (false, true, None),
            (false, false, soon),
            (true, true, at_once),
        ] {
            let mut p = Patience::new(ms(0), None);
            p.look(ms(0), 7);
            assert_eq!(p.again(ms(60_000), changed, offered, false), want);
        }
        // The question after it knows how old the copy is.
        for (count, want) in [(7, None), (8, soon)] {
            let mut p = Patience::new(ms(900), Some((7, ms(0))));
            p.look(ms(900), count);
            assert_eq!(p.again(ms(900), false, false, false), want);
        }
        // One that changes all the time, for two seconds.
        let mut p = Patience::new(ms(0), None);
        for n in 0..1000 {
            p.look(ms(n), n as i64);
            assert_eq!(p.again(ms(n), true, false, false), at_once);
        }
        p.look(ms(2000), 1000);
        assert_eq!(p.again(ms(2000), true, false, false), None);
        assert!(!p.unfinished, "text_of sees that itself");
        // Also when it changes between two looks and never during one.
        let mut p = Patience::new(ms(0), None);
        for n in 0..100 {
            p.look(ms(20 * n), n as i64);
            assert_eq!(p.again(ms(20 * n), false, false, false), soon);
            assert!(!p.unfinished);
        }
        p.look(ms(2000), 100);
        assert_eq!(p.again(ms(2000), false, false, false), None);
        assert!(p.unfinished, "nobody knows what it would have had");
        p.look(ms(2001), 100);
        assert!(!p.unfinished);
        // And one whose first text took longer than that and never came.
        let mut p = Patience::new(ms(0), None);
        p.look(ms(0), 1);
        for n in 2..=8 {
            assert_eq!(p.again(ms(120_000), true, true, false), at_once, "{n}");
            p.look(ms(120_000), n);
        }
        assert_eq!(p.again(ms(120_000), true, true, false), None);
        // macOS says that it asks: a person has answered, or nobody was asked.
        for changed in [false, true] {
            let mut p = Patience::new(ms(0), None);
            p.look(ms(0), 1);
            assert_eq!(p.kind, SAID, "until a look brings nothing");
            assert!(p.again(ms(99), changed, true, true).is_some());
            assert_eq!(p.kind, SAID);
            assert!(p.again(ms(99), changed, false, false).is_some());
            assert_eq!(p.kind, NOTHING);
            assert_eq!(p.again(ms(100), changed, true, true), None);
            assert_eq!(p.kind, NO);
            p.look(ms(101), 1);
            assert_eq!(p.kind, SAID);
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
                (joined(&pb, read), still.then_some(set))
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

    #[test]
    fn a_pasteboard_without_a_text_is_waited_for_once() {
        let own = Own::new();
        let (pb, _) = through(&own);
        let took = || {
            let begun = Instant::now();
            assert_eq!(pb.text(9, 1), Ok(Vec::new()));
            begun.elapsed()
        };
        pb.has(own.with(|pb| pb.clearContents()) as i64);
        assert!(took() >= Patience::FINISHED, "the copy may not be finished");
        assert!((0..20).any(|_| took() < Patience::FINISHED), "it is old");
        pb.has(own.with(|pb| pb.clearContents()) as i64);
        assert!(took() >= Patience::FINISHED, "another copy");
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
                        // There is one all the time, but between a clearing and its text.
                        let text = told.recv_timeout(LONG).unwrap().unwrap();
                        assert!(text.len() >= 3, "{text:?}");
                    }
                });
            }
        });
        assert_eq!(started.load(Ordering::SeqCst), 2);
    }
}
