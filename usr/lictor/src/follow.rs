//! The threads that read keyboard layouts for an owner of the keys (choice.rs). A disk or a Mac
//! that does not answer holds up one of them and never the owner's loop, which hears of a
//! change by its pipe. They live as long as the process.

use alloc::{vec, vec::Vec};
use core::{sync::atomic::{AtomicI64, Ordering}, time::Duration};
use libthyla_rs::{
    err::Error, sync::Mutex, t_burrow_attach, t_close, t_lseek, t_open, t_pipe, t_poll, t_read, t_set_nonblock, t_write,
    thread, TPollFd, T_OREAD, T_POLLIN, T_WALK_OPEN_FROM_ROOT,
};
use crate::{choice::{Choice, Kept, News}, layout::FILE_MAX};

/// The service of the Mac's tree, and the file in it: a read of it from the beginning, by
/// whoever has read it, waits until it is another (docs/MAC-RUNNER.md 4.4).
const MAC: &str = "/srv/mac";
const MAC_FILE: &str = "keymap";
/// How soon a line to the Mac that is not there, or is gone, is looked for again: twice as long
/// after each look.
const FIRST: Duration = Duration::from_millis(250);
const LAST: Duration = Duration::from_secs(64);
const STACK: u64 = 64 * 1024;

static KEPT: Mutex<Kept> = Mutex::new(Kept::new());
/// The write ends of the owner's pipe and of the files' reader's.
static WAKE: AtomicI64 = AtomicI64::new(-1);
static KICK: AtomicI64 = AtomicI64::new(-1);

fn pipe() -> Result<(i64, i64), Error> {
    // SAFETY: descriptors of this process only.
    let (r, w) = unsafe { t_pipe() };
    Error::from_syscall_return(r)?;
    // A full pipe has its reader awake already.
    if unsafe { t_set_nonblock(r, true) != 0 || t_set_nonblock(w, true) != 0 } { return Err(Error::Io); }
    Ok((r, w))
}

fn ring(end: &AtomicI64) {
    // SAFETY: one byte of a live array.
    unsafe { t_write(end.load(Ordering::Acquire), [1u8].as_ptr(), 1); }
}

fn drain(fd: i64) {
    let mut bytes = [0u8; 16];
    // SAFETY: the array's own length.
    while unsafe { t_read(fd, bytes.as_mut_ptr(), bytes.len()) } > 0 {}
}

fn spawn(body: extern "C" fn(u64), arg: u64) -> Result<(), Error> {
    // SAFETY: the mapping is the new thread's alone, and is never given back.
    let stack = unsafe { t_burrow_attach(STACK) };
    if stack < 0 { return Err(Error::NoMemory); }
    unsafe { thread::spawn_raw(body as *const () as u64, stack as u64 + STACK, arg, 0) }.map(|_| ())
}

/// Once in a process. The answer is what the owner polls: readable when there is `news`.
pub fn start() -> Result<i64, Error> {
    let (woken, wake) = pipe()?;
    WAKE.store(wake, Ordering::Release);
    let (kicked, kick) = pipe()?;
    KICK.store(kick, Ordering::Release);
    spawn(files, kicked as u64)?;
    spawn(mac, 0)?;
    Ok(woken)
}

pub fn choose(choice: Choice) {
    KEPT.lock().choose(choice);
    ring(&WAKE);
    ring(&KICK);
}

pub fn news(woken: i64) -> News {
    drain(woken);
    KEPT.lock().news()
}

fn open(dir: i64, path: &str) -> Option<i64> {
    // SAFETY: the path's own bytes.
    let fd = unsafe { t_open(dir, path.as_ptr(), path.len(), T_OREAD) };
    (fd >= 0).then_some(fd)
}

/// To its end, or as far as shows that it is too long.
fn whole(fd: i64) -> Option<Vec<u8>> {
    let mut text = vec![0u8; FILE_MAX + 1];
    let mut got = 0;
    while got < text.len() {
        // SAFETY: what is left of the vector.
        let n = unsafe { t_read(fd, text[got..].as_mut_ptr(), text.len() - got) };
        if n < 0 { return None; }
        if n == 0 { break; }
        got += n as usize;
    }
    text.truncate(got);
    Some(text)
}

extern "C" fn files(kicked: u64) {
    let kicked = kicked as i64;
    loop {
        drain(kicked);
        loop {
            // Not held while the disk is asked.
            let wanted = KEPT.lock().wanted();
            let Some(wanted) = wanted else { break };
            let text = open(T_WALK_OPEN_FROM_ROOT, &wanted.path()).and_then(|fd| {
                let text = whole(fd);
                // SAFETY: opened here.
                unsafe { t_close(fd); }
                text
            });
            KEPT.lock().read(wanted, text.as_deref());
            ring(&WAKE);
        }
        let mut poll = [TPollFd { fd: kicked as i32, events: T_POLLIN, revents: 0 }];
        // SAFETY: one live entry.
        if unsafe { t_poll(poll.as_mut_ptr(), 1, -1) } < 0 { let _ = libthyla_rs::time::sleep(FIRST); }
    }
}

extern "C" fn mac(_: u64) {
    let mut wait = FIRST;
    loop {
        let file = open(T_WALK_OPEN_FROM_ROOT, MAC).and_then(|root| {
            let file = open(root, MAC_FILE);
            // SAFETY: opened here; the file holds the line by itself.
            unsafe { t_close(root); }
            file
        });
        if let Some(file) = file {
            let mut before: Option<Vec<u8>> = None;
            // One that is answered with what it had is no wait: the line is asked again later.
            while let Some(text) = whole(file).filter(|t| before.as_ref() != Some(t)) {
                KEPT.lock().mac(&text);
                ring(&WAKE);
                before = Some(text);
                wait = FIRST;
                // SAFETY: a descriptor of this thread's.
                if unsafe { t_lseek(file, 0, 0) } != 0 { break; }
            }
            unsafe { t_close(file); }
        }
        let _ = libthyla_rs::time::sleep(wait);
        wait = (wait * 2).min(LAST);
    }
}
