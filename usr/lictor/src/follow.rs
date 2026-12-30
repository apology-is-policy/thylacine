//! How an owner of the keys comes by their layout (choice.rs). The system's layouts are read
//! where they are asked for, out of the boot image, which is memory. The Mac's has a thread: a
//! Mac that does not answer holds up that one and never the owner's loop, which hears of a
//! change by its pipe. The thread lives as long as the process.

use alloc::{format, string::String, vec, vec::Vec};
use core::{sync::atomic::{AtomicI64, Ordering}, time::Duration};
use libthyla_rs::{
    err::Error, fs, sync::Mutex, t_burrow_attach, t_close, t_lseek, t_open, t_pipe, t_read, t_set_nonblock, t_write,
    thread, T_OREAD, T_WALK_OPEN_FROM_ROOT,
};
use crate::{choice::{self, Choice, Kept, News}, layout::FILE_MAX};

/// The service of the Mac's tree, and the file in it: a read of it from the beginning, by
/// whoever has read it, waits until it is another (docs/MAC-RUNNER.md 4.4).
const MAC: &str = "/srv/mac";
const MAC_FILE: &str = "keymap";
/// The least between two texts of the Mac's: each wakes both owners of the keys and the session.
const BETWEEN: Duration = Duration::from_millis(100);
const STACK: u64 = 64 * 1024;

static KEPT: Mutex<Kept> = Mutex::new(Kept::new());
/// The lines of the boot image's layouts, once somebody has asked for them.
static FILES: Mutex<String> = Mutex::new(String::new());
/// The write end of the owner's pipe.
static WAKE: AtomicI64 = AtomicI64::new(-1);

fn pipe() -> Result<(i64, i64), Error> {
    // SAFETY: descriptors of this process only.
    let (r, w) = unsafe { t_pipe() };
    Error::from_syscall_return(r)?;
    // A full pipe has its reader awake already.
    if unsafe { t_set_nonblock(r, true) != 0 || t_set_nonblock(w, true) != 0 } { return Err(Error::Io); }
    Ok((r, w))
}

fn ring() {
    // SAFETY: one byte of a live array.
    unsafe { t_write(WAKE.load(Ordering::Acquire), [1u8].as_ptr(), 1); }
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

/// The kernel's command line, read to its end. A line that fills the buffer may
/// have been cut inside a word, so it is read as none, and so is one that cannot
/// be read.
pub fn bootargs(buf: &mut [u8; 1024]) -> &[u8] {
    // SAFETY: a path literal and the caller's buffer.
    let fd = unsafe { t_open(T_WALK_OPEN_FROM_ROOT, b"/hw/chosen/bootargs".as_ptr(), 19, T_OREAD) };
    if fd < 0 { return &[]; }
    let mut got = 0usize;
    // A read may return less than is there, so only the end of the file ends it.
    let whole = loop {
        // SAFETY: `got < buf.len()` here, so the tail lies inside the buffer.
        let n = unsafe { t_read(fd, buf.as_mut_ptr().add(got), buf.len() - got) };
        if n < 0 { break false; }
        if n == 0 { break true; }
        got += n as usize;
        if got >= buf.len() { break false; }
    };
    unsafe { t_close(fd); }
    if !whole { return &[]; }
    &buf[..got]
}

/// Once in a process, with the kernel's command line. The answer is what the owner polls:
/// readable when there is `news`.
pub fn start(bootargs: &[u8]) -> Result<i64, Error> {
    let (woken, wake) = pipe()?;
    WAKE.store(wake, Ordering::Release);
    let of_mac = {
        let mut kept = KEPT.lock();
        kept.begin(bootargs, of_image);
        kept.of_mac()
    };
    ring();
    if of_mac { spawn(mac, 0)?; }
    Ok(woken)
}

/// Why it is refused, if it is; then nothing has changed.
pub fn choose(choice: &Choice) -> Result<(), String> {
    KEPT.lock().choose(choice, of_image)?;
    ring();
    Ok(())
}

/// What may be chosen, a line for each: the Mac's first, where there is one, and then the boot image's by
/// their titles. A file there that is no layout has none, so what is listed is what `choose` takes.
pub fn known() -> String {
    let mut files = FILES.lock();
    if files.is_empty() {
        let mut found: Vec<(String, String)> = fs::read_dir(choice::DIR.trim_end_matches('/'))
            .into_iter().flatten().filter_map(|entry| {
                let entry = entry.ok()?;
                let layout = choice::of_file(entry.file_name(), of_image).ok()?;
                choice::Whose::parse(entry.file_name())?;
                Some((layout.title().into(), choice::listed(entry.file_name(), &layout)))
            }).collect();
        found.sort_unstable();
        *files = found.into_iter().map(|(_, line)| line).collect();
    }
    format!("{}{}", KEPT.lock().macs().unwrap_or_default(), *files)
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

fn of_image(path: &str) -> Option<Vec<u8>> {
    let fd = open(T_WALK_OPEN_FROM_ROOT, path)?;
    let text = whole(fd);
    // SAFETY: opened here.
    unsafe { t_close(fd); }
    text
}

extern "C" fn mac(_: u64) {
    let mut looks = 0u32;
    loop {
        let file = open(T_WALK_OPEN_FROM_ROOT, MAC).and_then(|root| {
            let file = open(root, MAC_FILE);
            // SAFETY: opened here; the file holds the line by itself.
            unsafe { t_close(root); }
            file
        });
        if let Some(file) = file {
            let mut had: Option<Vec<u8>> = None;
            loop {
                let Some(text) = whole(file) else {
                    // A line that has answered and is gone: the Mac may be back at once.
                    if had.is_some() { looks = 0; }
                    break;
                };
                // One that answers with what it gave before is no wait. It is asked again as if it were gone.
                if had.as_ref() == Some(&text) { break; }
                KEPT.lock().mac(&text);
                ring();
                had = Some(text);
                let _ = libthyla_rs::time::sleep(BETWEEN);
                // SAFETY: a descriptor of this thread's.
                if unsafe { t_lseek(file, 0, 0) } != 0 { break; }
            }
            unsafe { t_close(file); }
        }
        let _ = libthyla_rs::time::sleep(choice::look_again(looks));
        looks = looks.saturating_add(1);
    }
}
