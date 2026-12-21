// mac-line-probe -- a guest witness of the line to the Mac (docs/MAC-RUNNER.md 4.4). It opens
// /srv/mac as the calling user, so the kernel attaches with that user's principal, and reads the
// tree version 1 through the kernel's 9P client:
//
//   mac-line-probe once <text>   read snarf, check its stat and folders/, see O_RDWR refused,
//                                then set snarf to <text>
//   mac-line-probe hold <n>      connect, then read snarf once a second for n seconds; a read
//                                after the Mac app went away is an error, and is said
//   mac-line-probe beneath <dir> <name> <signal>
//                                hold <dir> as a path handle until the file <signal> reads `go`,
//                                say so, then open <name> through the handle and read it. The
//                                walk starts at the held directory's fid, so if the Mac put a
//                                link in <dir>'s place meanwhile, the app's own refusal answers
//                                (ELOOP); a cwd is a name, re-walked from the root, and never
//                                reaches it
//   mac-line-probe hup <signal>  a connection ends while the line is full: write snarf over one
//                                connection and open FILLERS files over another; once <signal>
//                                reads `stopped` (the app no longer reads its end), put FILLERS
//                                writes in flight, more than the line holds; once it reads `go`
//                                (the driver said the line is full), close the snarf file, whose
//                                Tclunk goes without waiting for its reply, and the connection
//                                behind it at once. The Tclunk is still in the connection when it
//                                ends, and the Mac must get it as a clunk, before the channel's
//                                CLOSE. Then wait for the writes
//   mac-line-probe flood <signal>
//                                open FILLERS files over one connection; once <signal> reads
//                                `stopped`, put FILLERS writes in flight, more than the line
//                                holds, and wait for them: they end when the app does
//
// Every result is one `mac-line-probe:` line on stdout; the status is 0 only when each step went
// as the tree says.

#![no_std]
#![no_main]

extern crate alloc;

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

use alloc::string::String;
use alloc::vec::Vec;
use core::sync::atomic::{AtomicI64, AtomicU32, Ordering};
use core::time::Duration;

use libthyla_rs::io::Write;
use libthyla_rs::{
    t_burrow_attach, t_close, t_fstat, t_open, t_read, t_readdir, t_write, thread, T_OPATH, T_ORDWR,
    T_OREAD, T_OTRUNC, T_OWRITE, T_WALK_OPEN_FROM_ROOT,
};

const S_IFMT: u32 = 0o170000;
const S_IFREG: u32 = 0o100000;
const QTDIR: u8 = 0x80;
/// How many times a signal file is read, 100 ms apart, before the probe gives up.
const SIGNAL_READS: u32 = 200;
/// `hup`'s writes in flight and the bytes of each: 288 KiB, past what the line holds while the app
/// takes nothing (the driver's 16 transmit buffers of one whole 4 KiB frame each, 64 KiB queued
/// behind them, and the socket's few KiB). Each is one Twrite at the tree's msize.
const FILLERS: usize = 12;
const FILL: usize = 24 * 1024;
const FILLER_STACK: u64 = 64 * 1024;
const FILLER_RUNNING: u32 = 0xF111;
const HUP_TEXT: &[u8] = b"from-the-hup";

static FILL_BUF: [u8; FILL] = [b'f'; FILL];
static FILL_FD: [AtomicI64; FILLERS] = [const { AtomicI64::new(-1) }; FILLERS];
static FILL_GOT: [AtomicI64; FILLERS] = [const { AtomicI64::new(0) }; FILLERS];
static FILL_TID: [AtomicU32; FILLERS] = [const { AtomicU32::new(0) }; FILLERS];

struct Out;
impl mac_line_probe::Sink for Out {
    fn write(&mut self, bytes: &[u8]) {
        let _ = libthyla_rs::io::stdout().write_all(bytes);
    }
}

fn say(line: &str) {
    mac_line_probe::say_to(&mut Out, line);
}

fn why(rc: i64) -> String {
    match libthyla_rs::err::Error::from_syscall_return(rc) {
        Err(e) => alloc::format!("{}", e),
        Ok(_) => String::from("no error"),
    }
}

/// The tree's root over a fresh connection to /srv/mac.
fn connect() -> Result<i64, String> {
    let root = unsafe { t_open(T_WALK_OPEN_FROM_ROOT, b"/srv/mac".as_ptr(), 8, T_OREAD) };
    if root < 0 {
        return Err(why(root));
    }
    Ok(root)
}

fn open_at(root: i64, name: &[u8], mode: u32) -> i64 {
    unsafe { t_open(root, name.as_ptr(), name.len(), mode) }
}

/// (uid, gid, mode, qid type) of an open file.
fn stat(fd: i64) -> Result<(u32, u32, u32, u8), String> {
    let mut st = [0u8; 88];
    let rc = unsafe { t_fstat(fd, st.as_mut_ptr()) };
    if rc < 0 {
        return Err(why(rc));
    }
    let u32_at = |o: usize| u32::from_le_bytes([st[o], st[o + 1], st[o + 2], st[o + 3]]);
    Ok((u32_at(72), u32_at(76), u32_at(40), st[52]))
}

fn read_all(fd: i64) -> Result<Vec<u8>, String> {
    let mut got = Vec::new();
    let mut buf = [0u8; 4096];
    loop {
        let n = unsafe { t_read(fd, buf.as_mut_ptr(), buf.len()) };
        if n < 0 {
            return Err(why(n));
        }
        if n == 0 {
            return Ok(got);
        }
        got.extend_from_slice(&buf[..n as usize]);
    }
}

fn read_snarf(root: i64) -> Result<Vec<u8>, String> {
    let fd = open_at(root, b"snarf", T_OREAD);
    if fd < 0 {
        return Err(why(fd));
    }
    let r = read_all(fd);
    unsafe { t_close(fd) };
    r
}

fn once(text: &[u8]) -> bool {
    let root = match connect() {
        Ok(r) => r,
        Err(e) => {
            say(&alloc::format!("connect /srv/mac failed: {}", e));
            return false;
        }
    };
    let mut good = true;
    match read_snarf(root) {
        Ok(b) => say(&alloc::format!(
            "snarf read {} bytes: {}",
            b.len(),
            String::from_utf8_lossy(&b)
        )),
        Err(e) => {
            say(&alloc::format!("snarf read failed: {}", e));
            good = false;
        }
    }
    let fd = open_at(root, b"snarf", T_OREAD);
    match if fd < 0 { Err(why(fd)) } else { stat(fd) } {
        Ok((uid, gid, mode, _)) => {
            say(&alloc::format!(
                "snarf owner uid={} gid={} mode={:o}",
                uid,
                gid,
                mode
            ));
            if mode & S_IFMT != S_IFREG || mode & 0o777 != 0o600 {
                say("snarf's mode is not a regular file 0600");
                good = false;
            }
        }
        Err(e) => {
            say(&alloc::format!("snarf stat failed: {}", e));
            good = false;
        }
    }
    if fd >= 0 {
        unsafe { t_close(fd) };
    }
    let fd = open_at(root, b"snarf", T_ORDWR);
    if fd >= 0 {
        say("snarf opened O_RDWR: the tree says EACCES");
        unsafe { t_close(fd) };
        good = false;
    } else {
        say(&alloc::format!("snarf O_RDWR refused: {}", why(fd)));
    }
    let fd = open_at(root, b"folders", T_OREAD);
    if fd < 0 {
        say(&alloc::format!("folders open failed: {}", why(fd)));
        good = false;
    } else {
        let mut buf = [0u8; 1024];
        let n = unsafe { t_readdir(fd, buf.as_mut_ptr(), buf.len()) };
        let dir = matches!(stat(fd), Ok((_, _, _, q)) if q & QTDIR != 0);
        say(&alloc::format!(
            "folders is {} and lists {} bytes",
            if dir {
                "a directory"
            } else {
                "NOT a directory"
            },
            n
        ));
        good &= dir && n == 0;
        unsafe { t_close(fd) };
    }
    let fd = open_at(root, b"snarf", T_OWRITE | T_OTRUNC);
    if fd < 0 {
        say(&alloc::format!(
            "snarf open for writing failed: {}",
            why(fd)
        ));
        good = false;
    } else {
        let n = unsafe { t_write(fd, text.as_ptr(), text.len()) };
        let c = unsafe { t_close(fd) };
        if n != text.len() as i64 || c < 0 {
            say(&alloc::format!(
                "snarf write gave {} and its close {}",
                n,
                c
            ));
            good = false;
        } else {
            say(&alloc::format!("snarf set {} bytes", n));
        }
    }
    unsafe { t_close(root) };
    say(if good {
        "once: every step as the tree says"
    } else {
        "once: NOT as the tree says"
    });
    good
}

fn hold(secs: u64) -> bool {
    let root = match connect() {
        Ok(r) => r,
        Err(e) => {
            say(&alloc::format!("connect /srv/mac failed: {}", e));
            return false;
        }
    };
    say("hold: connected");
    let mut failed = 0u64;
    for i in 0..secs {
        match read_snarf(root) {
            Ok(b) => say(&alloc::format!("hold {}: snarf read {} bytes", i, b.len())),
            Err(e) => {
                say(&alloc::format!("hold {}: snarf read failed: {}", i, e));
                failed += 1;
            }
        }
        let _ = libthyla_rs::time::sleep(Duration::from_secs(1));
    }
    unsafe { t_close(root) };
    say(&alloc::format!("hold: done, {} read(s) failed", failed));
    true
}

/// Reads the file `signal` every 100 ms until it says `word`: the reads it took, or the reads and
/// the last thing it said.
fn await_signal(signal: &[u8], word: &[u8]) -> Result<u32, (u32, String)> {
    let mut reads = 0u32;
    loop {
        reads += 1;
        let fd = unsafe {
            t_open(
                T_WALK_OPEN_FROM_ROOT,
                signal.as_ptr(),
                signal.len(),
                T_OREAD,
            )
        };
        let last = if fd < 0 {
            why(fd)
        } else {
            let got = read_all(fd);
            unsafe { t_close(fd) };
            match got {
                Ok(b) if b.trim_ascii() == word => return Ok(reads),
                Ok(b) => alloc::format!("{:?}", String::from_utf8_lossy(&b)),
                Err(e) => e,
            }
        };
        if reads == SIGNAL_READS {
            return Err((reads, last));
        }
        let _ = libthyla_rs::time::sleep(Duration::from_millis(100));
    }
}

/// A filler thread: one write, its result kept for the joiner. It prints nothing.
extern "C" fn filler(i: u64) {
    let i = i as usize;
    let _ = thread::set_tid_address(&FILL_TID[i]);
    let fd = FILL_FD[i].load(Ordering::Acquire);
    let n = unsafe { t_write(fd, FILL_BUF.as_ptr(), FILL) };
    FILL_GOT[i].store(n, Ordering::Release);
    thread::exit_self();
}

fn hup(signal: &[u8]) -> bool {
    let signal_s = String::from_utf8_lossy(signal);
    let (w, f) = match (connect(), connect()) {
        (Ok(w), Ok(f)) => (w, f),
        (w, f) => {
            say(&alloc::format!(
                "hup: connect /srv/mac failed: {}",
                w.err().or(f.err()).unwrap_or_default()
            ));
            return false;
        }
    };
    let fd = open_at(w, b"snarf", T_OWRITE | T_OTRUNC);
    let n = if fd < 0 { fd } else { unsafe { t_write(fd, HUP_TEXT.as_ptr(), HUP_TEXT.len()) } };
    if n != HUP_TEXT.len() as i64 {
        say(&alloc::format!("hup: the write to snarf did not go whole: {}", why(n)));
        return false;
    }
    for slot in &FILL_FD {
        let h = open_at(f, b"snarf", T_OWRITE | T_OTRUNC);
        if h < 0 {
            say(&alloc::format!("hup: a filler's snarf did not open: {}", why(h)));
            return false;
        }
        slot.store(h, Ordering::Release);
    }
    say("hup: ready");
    let wait = |word: &[u8]| match await_signal(signal, word) {
        Ok(_) => true,
        Err((n, last)) => {
            say(&alloc::format!(
                "hup: no {} in {} after {} read(s) (last: {})",
                String::from_utf8_lossy(word),
                signal_s,
                n,
                last
            ));
            false
        }
    };
    if !wait(b"stopped") {
        return false;
    }
    let spawned = spawn_fillers();
    if spawned < FILLERS {
        say(&alloc::format!("hup: {} of {} fillers started", spawned, FILLERS));
        return false;
    }
    say("hup: filling");
    if !wait(b"go") {
        return false;
    }
    unsafe {
        t_close(fd);
        t_close(w);
    }
    say("hup: hung up");
    let whole = join_fillers();
    unsafe { t_close(f) };
    say(&alloc::format!("hup: done, {} of {} filler writes whole", whole, FILLERS));
    whole == FILLERS
}

/// Starts a filler on each of FILL_FD's files; how many started.
fn spawn_fillers() -> usize {
    let mut spawned = 0;
    for i in 0..FILLERS {
        let stack = unsafe { t_burrow_attach(FILLER_STACK) };
        if stack < 0 {
            break;
        }
        FILL_TID[i].store(FILLER_RUNNING, Ordering::SeqCst);
        let sp = stack as u64 + FILLER_STACK;
        if unsafe { thread::spawn_raw(filler as *const () as u64, sp, i as u64, 0) }.is_err() {
            FILL_TID[i].store(0, Ordering::SeqCst);
            break;
        }
        spawned += 1;
    }
    spawned
}

/// Joins every filler and closes its file; how many writes went whole.
fn join_fillers() -> usize {
    let mut whole = 0;
    for i in 0..FILLERS {
        let joined = thread::join_tid(&FILL_TID[i], FILLER_RUNNING, Some(Duration::from_secs(60)));
        if joined.is_ok() && FILL_GOT[i].load(Ordering::Acquire) == FILL as i64 {
            whole += 1;
        }
        unsafe { t_close(FILL_FD[i].load(Ordering::Acquire)) };
    }
    whole
}

/// Fills the line from one connection while the app takes nothing, for a leg that then ends the
/// app: the fillers' writes go in flight once <signal> reads `stopped`, and end with the app.
fn flood(signal: &[u8]) -> bool {
    let f = match connect() {
        Ok(f) => f,
        Err(e) => {
            say(&alloc::format!("flood: connect /srv/mac failed: {}", e));
            return false;
        }
    };
    for slot in &FILL_FD {
        let h = open_at(f, b"snarf", T_OWRITE | T_OTRUNC);
        if h < 0 {
            say(&alloc::format!("flood: a filler's snarf did not open: {}", why(h)));
            return false;
        }
        slot.store(h, Ordering::Release);
    }
    say("flood: ready");
    if let Err((n, last)) = await_signal(signal, b"stopped") {
        say(&alloc::format!(
            "flood: no stopped in {} after {} read(s) (last: {})",
            String::from_utf8_lossy(signal),
            n,
            last
        ));
        return false;
    }
    let spawned = spawn_fillers();
    if spawned < FILLERS {
        say(&alloc::format!("flood: {} of {} fillers started", spawned, FILLERS));
        return false;
    }
    say("flood: filling");
    let whole = join_fillers();
    unsafe { t_close(f) };
    say(&alloc::format!("flood: done, {} of {} filler writes whole", whole, FILLERS));
    true
}

fn beneath(dir: &[u8], name: &[u8], signal: &[u8]) -> bool {
    let (dir_s, name_s) = (String::from_utf8_lossy(dir), String::from_utf8_lossy(name));
    let signal_s = String::from_utf8_lossy(signal);
    // A navigation handle: walked, never opened, so the server still walks from its fid.
    let h = unsafe { t_open(T_WALK_OPEN_FROM_ROOT, dir.as_ptr(), dir.len(), T_OPATH) };
    if h < 0 {
        say(&alloc::format!(
            "beneath: {} did not open: {}",
            dir_s,
            why(h)
        ));
        return false;
    }
    say(&alloc::format!("beneath: holding {}", dir_s));
    // A console session's child reads a closed pipe, not the console, so the release comes from
    // the Mac's side: only <signal> reading `go` lets the walk start, and it is said first.
    let reads = match await_signal(signal, b"go") {
        Ok(n) => n,
        Err((n, last)) => {
            say(&alloc::format!(
                "beneath: no go in {} after {} read(s) (last: {})",
                signal_s,
                n,
                last
            ));
            unsafe { t_close(h) };
            return false;
        }
    };
    say(&alloc::format!(
        "beneath: released by go in {} after {} read(s)",
        signal_s,
        reads
    ));
    let fd = open_at(h, name, T_OREAD);
    unsafe { t_close(h) };
    if fd < 0 {
        say(&alloc::format!("beneath: {} refused: {}", name_s, why(fd)));
        return libthyla_rs::err::Error::from_syscall_return(fd)
            == Err(libthyla_rs::err::Error::SymlinkLoop);
    }
    match read_all(fd) {
        Ok(got) => say(&alloc::format!(
            "beneath: {} read {} bytes: {}",
            name_s,
            got.len(),
            String::from_utf8_lossy(&got)
        )),
        Err(e) => say(&alloc::format!(
            "beneath: {} opened, and its read failed: {}",
            name_s,
            e
        )),
    }
    unsafe { t_close(fd) };
    false
}

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    let args: Vec<&[u8]> = libthyla_rs::env::args().collect();
    let ok = match args.get(1).copied() {
        Some(b"once") => once(args.get(2).copied().unwrap_or(b"")),
        Some(b"hold") => {
            let n = args
                .get(2)
                .and_then(|a| core::str::from_utf8(a).ok())
                .and_then(|s| s.parse().ok())
                .unwrap_or(5);
            hold(n)
        }
        Some(b"beneath") if args.len() == 5 => beneath(args[2], args[3], args[4]),
        Some(b"hup") if args.len() == 3 => hup(args[2]),
        Some(b"flood") if args.len() == 3 => flood(args[2]),
        _ => {
            say("usage: mac-line-probe once <text> | hold <seconds> | beneath <dir> <name> <signal> | hup <signal> | flood <signal>");
            false
        }
    };
    if ok {
        0
    } else {
        1
    }
}
