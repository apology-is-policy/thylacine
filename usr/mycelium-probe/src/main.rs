// /mycelium-probe -- a parent and a confined child over a channel, from EL0
// (docs/BROWSER-IPC-DESIGN.md sections 4 to 6 and 10). The kernel's own tests cover the
// calls one by one; here two real programs use them through libthyla-rs, as `view` and
// its decoder do. joey runs it at boot.
//
// The child reports what it could reach. It is started twice, one thing apart: plain,
// where it must reach everything, and confined, where it must reach nothing. Without the
// first run, a child that failed for another reason would pass for a confined one.
//
// page.rs asks the same kind of questions from the place of the browser's processes.

#![no_std]
#![no_main]

extern crate alloc;

mod page;

use alloc::vec;

use libthyla_rs::alloc::ThylaAlloc;
use libthyla_rs::env;
use libthyla_rs::err::Error;
use libthyla_rs::fs::File;
use libthyla_rs::handle::Rights;
use libthyla_rs::io::Write;
use libthyla_rs::mycelium::{channel, Accept, Channel, Claimed, Memory};
use libthyla_rs::notes::{self, NoteTarget};
use libthyla_rs::poll::{AsFd, PollEvents, PollSet, PollTimeout};
use libthyla_rs::process::{pipe, Child, Command, Stdio};
use libthyla_rs::{println, rand, rfork_spawn, t_attach_9p, t_burrow_attach, t_dup, t_exits, t_open, t_putstr, t_wait_pid_for, thread, T_OPATH};

#[global_allocator]
static GLOBAL_ALLOCATOR: ThylaAlloc = ThylaAlloc;

const PROBE: &str = "/bin/mycelium-probe";
const RW: Rights = Rights::from_bits(Rights::READ.bits() | Rights::WRITE.bits());
const GIVEN: u64 = 5000;
const MADE: u64 = 300_000;
const BUDGET_PAGES: u32 = 2048;
const OVER_BUDGET: u64 = 2 * BUDGET_PAGES as u64 * 4096;

// What the child could do.
const A_PATH: u32 = 1 << 0;
const A_RELATIVE_PATH: u32 = 1 << 1;
const THE_ENVIRONMENT: u32 = 1 << 2;
const A_PROGRAM: u32 = 1 << 3;
const A_THREAD: u32 = 1 << 4;
const MEMORY: u32 = 1 << 5;
const PLAIN_MEMORY: u32 = 1 << 6;
const A_CHILD: u32 = 1 << 7;
const THE_CONSOLE: u32 = 1 << 8;
const A_CAPABILITY: u32 = 1 << 9;
const A_FILE_SERVER: u32 = 1 << 10;
const EVERYTHING: u32 = (1 << 11) - 1;
// And what no child may.
const WRITE_WHAT_IT_READS: u32 = 1 << 16;
const PASS_ON_WHAT_IT_READS: u32 = 1 << 17;
const LOST_WHAT_IT_READS: u32 = 1 << 18;
const OPEN_AGAIN_WHAT_IT_READS: u32 = 1 << 19;

/// How long the end of a child is waited for that should have come at once.
const SOON_MS: u32 = 20_000;

fn byte(at: u64) -> u8 {
    (at * 7 + (at >> 8)) as u8
}

fn fill(w: &Memory, size: u64) -> Result<(), Error> {
    let all: vec::Vec<u8> = (0..size).map(byte).collect();
    w.write_at(&all, 0)
}

fn holds(w: &Memory, size: u64) -> bool {
    let mut all = vec![0u8; size as usize];
    w.read_at(&mut all, 0).is_ok() && (0..size).zip(&all).all(|(at, b)| byte(at) == *b)
}

// ---- the child ----

extern "C" fn second_thread(_: u64) -> ! {
    loop {
        let _ = libthyla_rs::time::sleep(libthyla_rs::time::Duration::from_millis(1000));
    }
}

extern "C" fn first_child(_: u64) -> ! {
    // SAFETY: it ends this process, which is what it is for.
    unsafe { t_exits(0) }
}

/// A stack for `f` to start something on; `None` if nothing was started. It is never
/// freed: what was started may still stand on it.
fn on_a_stack(f: impl FnOnce(u64) -> i64) -> Option<i64> {
    let mut stack = vec![0u128; 1024];
    // SAFETY: one past the end of the allocation.
    let top = unsafe { stack.as_mut_ptr().add(stack.len()) } as u64;
    core::mem::forget(stack);
    Some(f(top)).filter(|&id| id > 0)
}

/// A session with a file server that is this process itself, over two pipes. The two answers
/// it needs are written before it asks: the version, and a directory as the root.
fn serves_itself() -> Result<(), Error> {
    const ANSWERS: &[u8] = b"\x15\0\0\0\x65\xff\xff\0\x20\0\0\x08\x009P2000.L\
        \x14\0\0\0\x69\0\0\x80\0\0\0\0\x2a\0\0\0\0\0\0\0";
    let ((asked, ask), (told, mut tell)) = (pipe()?, pipe()?);
    tell.write_all(ANSWERS)?;
    // SAFETY: the name is read while the call runs and not after.
    let root = unsafe { t_attach_9p(ask.as_raw_fd() as i64, told.as_raw_fd() as i64, b"/".as_ptr(), 1, 0, 0) };
    // Both ends of the server go first, so that no close waits for an answer.
    drop((asked, tell));
    // SAFETY: a new handle, which this File alone owns.
    drop(unsafe { File::from_raw_fd(Error::from_syscall_return(root)? as i32, RW) });
    Ok(())
}

/// The same file again, from its handle: a path with no name in it.
fn again(file: &File) -> Result<File, Error> {
    // SAFETY: the path is read while the call runs and not after; the handle is new, and
    // the File alone owns it.
    unsafe {
        let fd = Error::from_syscall_return(t_open(file.as_raw_fd() as i64, b"/".as_ptr(), 1, T_OPATH))?;
        Ok(File::from_raw_fd(fd as i32, RW))
    }
}

fn reached(given: &Memory, end: &Channel, program: &File) -> u32 {
    let mut could = 0;
    let mut note = |what: u32, yes: bool| could |= if yes { what } else { 0 };
    note(A_PATH, File::open("/bin/hello").is_ok());
    note(A_RELATIVE_PATH, env::set_current_dir(".").is_ok());
    note(THE_ENVIRONMENT, env::vars().next().is_some() || env::var("MYCELIUM").is_some());
    note(A_PROGRAM, Command::new("/bin/true").spawn().and_then(|mut c| c.wait()).is_ok());
    // SAFETY: the stack is the child's alone, and it returns from nothing.
    let pid = on_a_stack(|top| unsafe { rfork_spawn(top, 0, first_child, 0) });
    note(A_CHILD, pid.is_some_and(|pid| {
        let mut status = 0;
        // SAFETY: `status` is written while the call runs and not after.
        unsafe { t_wait_pid_for(pid as i32, 0, &mut status) == pid && status == 0 }
    }));
    // SAFETY: the stack is this thread's alone; it only sleeps.
    let thread = on_a_stack(|top| unsafe {
        thread::spawn_raw(second_thread as *const () as u64, top, 0, 0).map_or(-1, |_| 1)
    });
    note(A_THREAD, thread.is_some());
    note(MEMORY, Memory::new(OVER_BUDGET).is_ok());
    // SAFETY: memory that nothing uses.
    note(PLAIN_MEMORY, unsafe { t_burrow_attach(OVER_BUDGET) } > 0);
    note(THE_CONSOLE, t_putstr("mycelium-probe: a plain child can print here\n") >= 0);
    note(A_CAPABILITY, rand::getrandom(&mut [0u8; 8]).is_ok());
    note(A_FILE_SERVER, serves_itself().is_ok());
    note(WRITE_WHAT_IT_READS, given.write_at(&[0], 0).is_ok());
    note(PASS_ON_WHAT_IT_READS, end.offer(&[(given, Rights::READ)]).is_ok());
    note(LOST_WHAT_IT_READS, given.size() != Ok(GIVEN) || !holds(given, GIVEN));
    note(OPEN_AGAIN_WHAT_IT_READS, again(program).err() != Some(Error::NotADirectory));
    could
}

/// Offer some memory and say so: what could be reached, then the offer's number.
fn answer(given: &Memory, end: &Channel, program: &File) -> Result<(), Error> {
    let made = Memory::new(MADE)?;
    fill(&made, MADE)?;
    let could = reached(given, end, program);
    let number = end.offer(&[(&made, Rights::READ)])?;
    let mut m = vec![];
    m.extend_from_slice(&could.to_le_bytes());
    m.extend_from_slice(&number.to_le_bytes());
    end.send(&m)
}

fn child(mode: &str) -> i64 {
    // SAFETY: `start` gives these three, and nothing else here closes them.
    let (given, end, program) = unsafe {
        (Memory::from_raw_fd(0, Rights::READ), Channel::from_raw_fd(3, RW), File::from_raw_fd(4, Rights::READ))
    };
    if mode == "between" {
        // Its own child answers for it, and has the only other handle to this end.
        let started = Memory::new(GIVEN)
            .and_then(|w| fill(&w, GIVEN).map(|()| w))
            .and_then(|w| launch("stay", true, &w, &end));
        drop(end);
        while started.is_ok() {
            let _ = libthyla_rs::time::sleep(libthyla_rs::time::Duration::from_millis(1000));
        }
        return 1;
    }
    if answer(&given, &end, &program).is_err() {
        return 1;
    }
    match mode {
        "wait" => match end.receive(&mut [0u8; 16]) {
            Ok(0) => 0,
            _ => 1,
        },
        "leave" => 0,
        _ => loop {
            core::hint::spin_loop();
        },
    }
}

// ---- the parent ----

fn launch(mode: &str, confined: bool, given: &Memory, its: &Channel) -> Result<Child, Error> {
    let (its, program) = (its.share(RW)?, File::open(PROBE)?);
    let mut c = Command::new(PROBE);
    c.arg(mode).stdin(Stdio::File(given.share(Rights::READ)?.into_file()));
    c.inherit_fd(its.as_raw_fd()).inherit_fd(program.as_raw_fd());
    if confined {
        c.no_root().caps(0).env_clear().thread_budget(1).page_budget(BUDGET_PAGES);
    }
    c.spawn()
}

fn start(mode: &str, confined: bool) -> Result<(Child, Channel), Error> {
    let given = Memory::new(GIVEN)?;
    fill(&given, GIVEN)?;
    let (mine, its) = channel(4096)?;
    Ok((launch(mode, confined, &given, &its)?, mine))
}

fn listen(end: &Channel) -> Option<(u32, u64)> {
    let mut m = [0u8; 64];
    if end.receive(&mut m) != Ok(12) {
        return None;
    }
    Some((u32::from_le_bytes(m[..4].try_into().ok()?), u64::from_le_bytes(m[4..12].try_into().ok()?)))
}

fn reaches(confined: bool, expected: u32) -> Result<(), &'static str> {
    let (mut c, end) = start("wait", confined).map_err(|_| "a child does not start")?;
    let (could, number) = listen(&end).ok_or("a child does not answer")?;
    if could != expected {
        println!("mycelium-probe: confined={} reached {:#x}, not {:#x}", confined, could, expected);
        return Err("a child reached what it should not, or not what it should");
    }
    let claim = |rights, size| end.claim(number, &[Accept::memory(rights, size)]);
    if claim(Rights::READ, MADE - 1).err() != Some(Error::InvalidArgument)
        || claim(RW, MADE).err() != Some(Error::InvalidArgument)
        || end.claim(number, &[Accept::channel(Rights::READ, MADE)]).err() != Some(Error::InvalidArgument)
    {
        return Err("a claim took what it did not accept");
    }
    let got = claim(Rights::READ, MADE).map_err(|_| "a good claim failed")?;
    let [Claimed::Memory(w, size)] = &got[..] else {
        return Err("the claim gave something else");
    };
    if *size != MADE || !holds(w, MADE) || w.write_at(&[0], 0).is_ok() {
        return Err("what was claimed is not what was offered");
    }
    if claim(Rights::READ, MADE).err() != Some(Error::NotFound) {
        return Err("an offer was claimed twice");
    }
    // The end is what the child waits for; what was claimed outlives it.
    drop(end);
    if !c.wait().map_err(|_| "a child was lost")?.success() {
        return Err("a child did not see the end");
    }
    if !holds(w, MADE) {
        return Err("what was claimed died with its maker");
    }
    Ok(())
}

/// A message and its files in one call each way, and what is left when either is refused.
fn with_files(a: &Channel, b: &Channel) -> Result<bool, Error> {
    let w = Memory::new(GIVEN)?;
    fill(&w, GIVEN)?;
    let read = [Accept::memory(Rights::READ, GIVEN)];
    a.send_with(b"have this", &[(&w, Rights::READ)])?;
    let Some((message, files)) = b.receive_with(&read)? else { return Ok(false) };
    let good = message == b"have this"
        && matches!(&files[..], [Claimed::Memory(m, GIVEN)] if holds(m, GIVEN));
    // Too long to send, then not what is accepted, then no number: the offer of each is gone.
    let first = a.offer(&[(&w, RW)])?;
    let long = a.send_with(&[0; 2041], &[(&w, RW)]).is_err();
    a.send_with(b"more", &[(&w, Rights::READ)])?;
    let more = matches!(b.receive_with(&[Accept::memory(RW, GIVEN)]), Err(Error::InvalidArgument));
    a.send(b"short")?;
    let short = matches!(b.receive_with(&read), Err(Error::OutOfRange));
    let gone = (first + 1..first + 3).all(|n| b.drop_offer(n) == Err(Error::NotFound));
    a.drop_offer(first)?;
    Ok(good && long && more && short && gone)
}

fn messages() -> Result<(), Error> {
    let (a, b) = channel(4096)?;
    a.send(b"first")?;
    a.send(b"second")?;
    let mut buf = [0u8; 16];
    let parts = [b.receive(&mut buf[..3])?, b.receive(&mut buf[3..])?];
    let whole = &buf[..5] == b"first" && parts == [3, 2] && b.receive(&mut buf)? == 6;
    let empty = a.send(b"") == Err(Error::InvalidArgument)
        && a.send(&[0; 2049]).is_err()
        && b.receive(&mut []) == Err(Error::InvalidArgument);
    let together = with_files(&a, &b)?;
    // An offer that its maker drops, and one that ends with the receiving end.
    let w = Memory::new(1)?;
    let n = a.offer(&[(&w, RW), (&b, RW)])?;
    a.drop_offer(n)?;
    let gone = b.drop_offer(n) == Err(Error::NotFound);
    drop(b);
    let closed = a.receive(&mut buf)? == 0 && a.offer(&[(&w, RW)]) == Err(Error::BrokenPipe);
    if whole && empty && together && gone && closed { Ok(()) } else { Err(Error::Io) }
}

fn run() -> Result<(), &'static str> {
    messages().map_err(|_| "messages")?;
    // From a directory the same path is that directory; the children try it from a file.
    File::open_with_opath("/bin").and_then(|bin| again(&bin)).map_err(|_| "a directory does not open again")?;
    reaches(false, EVERYTHING)?;
    reaches(true, 0)?;

    // The message of a child that has left can be read, and its offer cannot be claimed.
    let (mut c, end) = start("leave", true).map_err(|_| "a child does not start")?;
    let _ = c.wait();
    let (_, number) = listen(&end).ok_or("the last message is gone")?;
    if end.claim(number, &[Accept::memory(Rights::READ, MADE)]).err() != Some(Error::NotFound) {
        return Err("an offer outlived its maker");
    }

    // One that does not want to leave.
    let (mut c, end) = start("stay", true).map_err(|_| "a child does not start")?;
    listen(&end).ok_or("a child does not answer")?;
    notes::send(NoteTarget::Pid(c.pid()), "kill").map_err(|_| "a child cannot be ended")?;
    if c.wait().map_err(|_| "a child was lost")?.success() || end.receive(&mut [0u8; 1]) != Ok(0) {
        return Err("a child that was ended is still there");
    }

    // And one whose parent is ended: nothing told it, and it goes too.
    let (mut c, end) = start("between", false).map_err(|_| "a child does not start")?;
    listen(&end).ok_or("a child's child does not answer")?;
    notes::send(NoteTarget::Pid(c.pid()), "kill").map_err(|_| "a child cannot be ended")?;
    let _ = c.wait();
    let mut set = PollSet::new();
    set.add(&end, PollEvents::READ);
    let gone = set.poll(PollTimeout::Millis(SOON_MS)).is_ok_and(|ready| ready.count() == 1);
    if !gone || end.receive(&mut [0u8; 1]) != Ok(0) {
        return Err("a confined child outlived its parent");
    }
    Ok(())
}

/// The children inherit this process's environment and its three descriptors. joey gives an
/// empty environment and two descriptors, so start again with the rest.
fn with_what_a_program_has() -> Result<i64, Error> {
    // SAFETY: a new handle, which `errors` alone owns.
    let errors = unsafe {
        let fd = Error::from_syscall_return(t_dup(1, Rights::WRITE.bits()))?;
        File::from_raw_fd(fd as i32, Rights::WRITE)
    };
    let mut again = Command::new(PROBE);
    again.arg("run").env("MYCELIUM", "1").stderr(Stdio::File(errors));
    Ok(again.spawn()?.wait()?.code().unwrap_or(1) as i64)
}

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    let mode = env::args().get_str(1);
    if let Some(status) = page::role(env::args().prog_name(), mode) {
        // SAFETY: it ends this process, which is what it is for.
        unsafe { t_exits(status) }
    }
    if mode.is_none() {
        return with_what_a_program_has().unwrap_or_else(|why| {
            println!("mycelium-probe: FAIL: it cannot start itself: {:?}", why);
            1
        });
    }
    if let Some(mode) = mode.filter(|m| *m != "run") {
        let status = child(mode);
        // The second thread of the plain child sleeps on.
        unsafe { t_exits(status) }
    }
    match run() {
        Ok(()) => {
            println!("mycelium-probe: PASS");
            0
        }
        Err(why) => {
            println!("mycelium-probe: FAIL: {}", why);
            1
        }
    }
}
