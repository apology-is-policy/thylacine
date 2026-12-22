// /mycelium-probe -- a parent and a confined child over a hypha, from EL0
// (docs/BROWSER-IPC-DESIGN.md sections 4 to 6 and 10). The kernel's own tests cover the
// calls one by one; here two real programs use them through libthyla-rs, as `view` and
// its decoder do. joey runs it at boot.
//
// The child reports what it could reach. It is started twice, one thing apart: plain,
// where it must reach everything, and confined, where it must reach nothing. Without the
// first run, a child that failed for another reason would pass for a confined one.

#![no_std]
#![no_main]

extern crate alloc;

use alloc::vec;

use libthyla_rs::alloc::ThylaAlloc;
use libthyla_rs::env;
use libthyla_rs::err::Error;
use libthyla_rs::fs::File;
use libthyla_rs::handle::Rights;
use libthyla_rs::mycelium::{hypha, Accept, Claimed, Hypha, Waterhole};
use libthyla_rs::notes::{self, NoteTarget};
use libthyla_rs::poll::AsFd;
use libthyla_rs::process::{Child, Command, Stdio};
use libthyla_rs::{println, t_exits, thread};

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
const EVERYTHING: u32 = (1 << 6) - 1;
// And what no child may.
const WRITE_WHAT_IT_READS: u32 = 1 << 8;
const PASS_ON_WHAT_IT_READS: u32 = 1 << 9;
const LOST_WHAT_IT_READS: u32 = 1 << 10;

fn byte(at: u64) -> u8 {
    (at * 7 + (at >> 8)) as u8
}

fn fill(w: &Waterhole, size: u64) -> Result<(), Error> {
    let all: vec::Vec<u8> = (0..size).map(byte).collect();
    w.write_at(&all, 0)
}

fn holds(w: &Waterhole, size: u64) -> bool {
    let mut all = vec![0u8; size as usize];
    w.read_at(&mut all, 0).is_ok() && (0..size).zip(&all).all(|(at, b)| byte(at) == *b)
}

// ---- the child ----

extern "C" fn second_thread(_: u64) -> ! {
    loop {
        let _ = libthyla_rs::time::sleep(libthyla_rs::time::Duration::from_millis(1000));
    }
}

fn reached(given: &Waterhole, end: &Hypha) -> u32 {
    let mut could = 0;
    let mut note = |what: u32, yes: bool| could |= if yes { what } else { 0 };
    note(A_PATH, File::open("/bin/hello").is_ok());
    note(A_RELATIVE_PATH, env::set_current_dir(".").is_ok());
    note(THE_ENVIRONMENT, env::vars().next().is_some() || env::var("MYCELIUM").is_some());
    note(A_PROGRAM, Command::new("/bin/true").spawn().and_then(|mut c| c.wait()).is_ok());
    let mut stack = vec![0u128; 1024];
    let top = unsafe { stack.as_mut_ptr().add(stack.len()) } as u64;
    // SAFETY: the stack is this thread's alone and is never freed; it only sleeps.
    note(A_THREAD, unsafe { thread::spawn_raw(second_thread as *const () as u64, top, 0, 0) }.is_ok());
    core::mem::forget(stack);
    note(MEMORY, Waterhole::new(OVER_BUDGET).is_ok());
    note(WRITE_WHAT_IT_READS, given.write_at(&[0], 0).is_ok());
    note(PASS_ON_WHAT_IT_READS, end.offer(&[(given, Rights::READ)]).is_ok());
    note(LOST_WHAT_IT_READS, given.size() != Ok(GIVEN) || !holds(given, GIVEN));
    could
}

/// Offer a waterhole and say so: what could be reached, then the offer's number.
fn answer(given: &Waterhole, end: &Hypha) -> Result<(), Error> {
    let made = Waterhole::new(MADE)?;
    fill(&made, MADE)?;
    let could = reached(given, end);
    let number = end.offer(&[(&made, Rights::READ)])?;
    let mut m = vec![];
    m.extend_from_slice(&could.to_le_bytes());
    m.extend_from_slice(&number.to_le_bytes());
    end.send(&m)
}

fn child(mode: &str) -> i64 {
    // SAFETY: `start` gives these two, and nothing else here closes them.
    let (given, end) = unsafe { (Waterhole::from_raw_fd(0, Rights::READ), Hypha::from_raw_fd(3, RW)) };
    if answer(&given, &end).is_err() {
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

fn start(mode: &str, confined: bool) -> Result<(Child, Hypha), Error> {
    let given = Waterhole::new(GIVEN)?;
    fill(&given, GIVEN)?;
    let (mine, its) = hypha(4096)?;
    let its = its.share(RW)?;
    let mut c = Command::new(PROBE);
    c.arg(mode).stdin(Stdio::File(given.share(Rights::READ)?.into_file())).inherit_fd(its.as_raw_fd());
    if confined {
        c.no_root().caps(0).env_clear().thread_budget(1).page_budget(BUDGET_PAGES);
    } else {
        c.env("MYCELIUM", "1");
    }
    Ok((c.spawn()?, mine))
}

fn listen(end: &Hypha) -> Option<(u32, u64)> {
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
    let claim = |rights, size| end.claim(number, &[Accept::waterhole(rights, size)]);
    if claim(Rights::READ, MADE - 1).err() != Some(Error::InvalidArgument)
        || claim(RW, MADE).err() != Some(Error::InvalidArgument)
        || end.claim(number, &[Accept::hypha(Rights::READ, MADE)]).err() != Some(Error::InvalidArgument)
    {
        return Err("a claim took what it did not accept");
    }
    let got = claim(Rights::READ, MADE).map_err(|_| "a good claim failed")?;
    let [Claimed::Waterhole(w, size)] = &got[..] else {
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

fn messages() -> Result<(), Error> {
    let (a, b) = hypha(4096)?;
    a.send(b"first")?;
    a.send(b"second")?;
    let mut buf = [0u8; 16];
    let parts = [b.receive(&mut buf[..3])?, b.receive(&mut buf[3..])?];
    let whole = &buf[..5] == b"first" && parts == [3, 2] && b.receive(&mut buf)? == 6;
    let empty = a.send(b"") == Err(Error::InvalidArgument) && a.send(&[0; 2049]).is_err();
    // An offer that its maker drops, and one that ends with the receiving end.
    let w = Waterhole::new(1)?;
    let n = a.offer(&[(&w, RW), (&b, RW)])?;
    a.drop_offer(n)?;
    let gone = b.drop_offer(n) == Err(Error::NotFound);
    drop(b);
    let closed = a.receive(&mut buf)? == 0 && a.offer(&[(&w, RW)]) == Err(Error::BrokenPipe);
    if whole && empty && gone && closed { Ok(()) } else { Err(Error::Io) }
}

fn run() -> Result<(), &'static str> {
    messages().map_err(|_| "messages")?;
    reaches(false, EVERYTHING)?;
    reaches(true, 0)?;

    // The message of a child that has left can be read, and its offer cannot be claimed.
    let (mut c, end) = start("leave", true).map_err(|_| "a child does not start")?;
    let _ = c.wait();
    let (_, number) = listen(&end).ok_or("the last message is gone")?;
    if end.claim(number, &[Accept::waterhole(Rights::READ, MADE)]).err() != Some(Error::NotFound) {
        return Err("an offer outlived its maker");
    }

    // One that does not want to leave.
    let (mut c, end) = start("stay", true).map_err(|_| "a child does not start")?;
    listen(&end).ok_or("a child does not answer")?;
    notes::send(NoteTarget::Pid(c.pid()), "kill").map_err(|_| "a child cannot be ended")?;
    if c.wait().map_err(|_| "a child was lost")?.success() || end.receive(&mut [0u8; 1]) != Ok(0) {
        return Err("a child that was ended is still there");
    }
    Ok(())
}

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    if let Some(mode) = env::args().get_str(1) {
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
