// /debug-child -- the target Proc for the Stage-8a debug-fs in-guest E2E
// (debug-probe drives it). It exists to be a GENUINELY-parked EL0 thread that a
// cross-Proc debugger stops, inspects, resumes, and (8a-2b) HW-breakpoints -- the
// one thing a kernel unit test cannot produce (a kthread never EL0-returns, so it
// never reaches the stop checkpoint or carries an EL0 trapframe).
//
// The contract with debug-probe (all values below MUST match its constants):
//   * x20 holds SENTINEL_REG for the whole park loop -- the debugger reads
//     /proc/<pid>/regs and asserts x20 == SENTINEL_REG (the exact register proof
//     against a real trapframe).
//   * x21 holds the address of a 4-word stack region; region[0] = SENTINEL_MEM
//     (the debugger READ-checks it via /proc/<pid>/mem), region[1] = a resume
//     flag the debugger WRITES to 1 (loop1 -> loop2), region[2] = an exit flag
//     the debugger WRITES to 1 (loop2 -> the watch phase), region[3] = the WATCH
//     TARGET (8a-2b-3): the debugger arms a WRITE watchpoint on &region[3] (VA =
//     x21 + 24), then the watched store below traps (EC 0x34 -> the whole-Proc
//     stop). After the debugger removes the wp and resumes, the store completes.
//   * x22 holds the VA of bp_landmark() -- the debugger reads it from the stopped
//     frame and arms a HW breakpoint there (8a-2b). The FIRST loop2 call traps.
//   * loop1 yields each iteration (SYS_YIELD), so the debug stop parks us at the
//     SYNC EL0-return tail with x20/x21/x22 captured verbatim in the trapframe
//     (the kernel saves+restores all GPRs across a syscall).
//   * `debug-child spin` (DEBUG-FS-DESIGN 5g) runs a loop with no syscall in it
//     instead, so a debug stop parks it at an IRQ tail: x20 holds SENTINEL_SPIN,
//     x21 the region, region[1] is a counter the loop increments, and region[2]
//     a flag the debugger WRITES to 1 to end the loop.
//   * `debug-child spin-caught` (DEBUG-FS-DESIGN 4.2, 5.5) registers a native
//     note handler and then spins: x20 holds SENTINEL_CAUGHT, x21 the region,
//     x22 the handler's VA and x24 the loop's first instruction, whose `add` is
//     the only write to x23. The handler counts its runs in region[3] and
//     returns with NCONT; region[2] ends the loop as in spin mode.
//   * `debug-child spin-tty` and `debug-child spin-note` (ARCH 8.8.3, #964;
//     jc-probe drives them on a pty) write SPINNING to fd 1 and then spin with
//     no syscall, so only an IRQ return can deliver a note to them. spin-tty
//     takes `^C`'s default and dies; spin-note registers a handler that ends
//     the loop, then writes HANDLED and exits 0.
//   * `debug-child tick` (jc-probe's stoppable job) writes TICK to fd 1 every
//     100 ms and reads nothing, so it holds no terminal read while it is
//     stopped. A TICK is the job running: a driver that reads one after a
//     point where the job was stopped knows it has resumed. `^C` ends it; so
//     does a write that takes nothing or fails and, far past any driver's own
//     bound, its tick limit. A terminal whose master is gone still takes
//     writes until its ring is full, so the limit is what ends an orphan.
//   * `debug-child fgtick` (the interactive scenarios' stoppable job) is tick
//     mode for a driver that cannot ask the terminal who holds it. It writes
//     FGTICK only while it leads a process group of its own and that group is
//     the foreground group of its terminal, so a driver that reads one
//     knows that a stop or an interrupt key typed now reaches this job. Run it
//     alone, never in a pipeline: the shell mints a job's group from its first
//     member's pid. In the background it writes at most the one FGTICK it had
//     already decided on when it was stopped. It asks the terminal through
//     the first of fd 0, 1 and 2 that reaches it: a job the shell starts in
//     the background has a pipe on fd 0. It ends as tick mode does, and with
//     FGNOTTY and status 2 when none of the three is a terminal of its session.
//   * `debug-child dirty` (5g, death wins in the exit close; jc-probe drives
//     it) leaves a small write staged on a 9P file, writes one byte to stdout
//     (its driver's pipe) once it has, and then spins as spin mode does.
//   * `debug-child threads` (DEBUG-FS-DESIGN 5h) spawns THREADS_SPIN threads
//     that spin beside main, then one more, the newest, which exits at once.
//     Main joins the newest through its clear-tid word, so the kernel has
//     committed its exit, then sets region[0] = 1 (2 if a spawn or the join
//     failed) and spins too. Every spinner holds SENTINEL_THREADS in x20, the
//     region in x21 and its index in x22 (main 0, then 1..); x23 counts its
//     loop and changes only in the loop's first instruction. region[1] is the
//     debugger's exit flag, and region[2..] the spawned threads' tids, the
//     newest last.
//   * `debug-child leaver keep` (ls-logout.exp) starts a copy of itself that
//     leaves the login session with setsid, says LEFT on fd 1 and stays, with
//     the home still in its namespace. `leaver drop` lets the home go first and,
//     once the session's leader is gone, reads from the console and says TOOK
//     with whatever it was given: what somebody typed at the next login.
//   * `debug-child unsynced <file>` (ls-power.exp, which switches the machine off
//     under it) writes a line to the file, keeps it open, asks nobody to save it,
//     and waits without running. It says WRITTEN once write() took the line, and
//     REFUSED, with status 1, if it did not. Where the line is then depends on
//     the mount: a home's server has it, and for a file of the system's the kernel
//     holds it back until the close, or until it is a second old.
//   * `debug-child stray <file>` starts the same in a session of its own, passes
//     on what that one says, STRAY in the place of WRITTEN, and exits.
//   * `debug-child synced <file>` (ls-power-cut.exp) writes the line, asks for the
//     file to be saved, says SYNCED, and exits. The server saves all it has then.
//
// debug-probe guarantees termination (it writes the flags + `start`, or `killgrp`
// on any failure path), so both loops are deliberately unbounded -- the parent
// owns our lifetime.

#![no_std]
#![no_main]

extern crate alloc;

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

use core::sync::atomic::{AtomicU32, Ordering};
use core::time::Duration;
use libthyla_rs::fs::File;
use libthyla_rs::io::{Read, Write};
use libthyla_rs::process::{pipe, Command, Stdio};
use libthyla_rs::thread;
use libthyla_rs::{t_chdir, t_exits, t_getpgid, t_getpid, t_getsid, t_read, t_setsid};
use libthyla_rs::{t_tty_get_fg, t_unmount, t_write};

// MUST match debug-probe.
const SENTINEL_REG: u64 = 0xDEB0_DEB0;
const SENTINEL_MEM: u64 = 0xDEB0_0001_CAFE_0001;
// 8a-2b-3: the value the watched store writes into region[3]. Its exact value is
// immaterial to the E2E (the debugger verifies the STOP, not the byte); it just has
// to be a store the WRITE watchpoint traps.
const WATCH_VALUE: u64 = 0xDEB0_0002_CAFE_0002;
// Spin mode's in-loop proof, the counterpart of SENTINEL_REG.
const SENTINEL_SPIN: u64 = 0xDEB0_0003_CAFE_0003;
// Caught mode's.
const SENTINEL_CAUGHT: u64 = 0xDEB0_0004_CAFE_0004;
// Threads mode's, and its spinners besides main.
const SENTINEL_THREADS: u64 = 0xDEB0_0005_CAFE_0005;
const THREADS_SPIN: usize = 2;

// The 8a-2b breakpoint landmark: debug-probe arms a HW breakpoint at this
// function's entry (its VA is pinned in x22 during the park loop, so the debugger
// reads it from /proc/<pid>/regs), then loop2 calls it and the bp fires (EC 0x30
// -> the whole-Proc stop; the debugger's regs.pc == this VA). #[inline(never)] +
// the volatile nops keep it a real, called-into function with a stable entry.
// The RUN of nops makes it single-STEPPABLE (8a-2b-2): from the bp'd entry the
// debugger steps a few times and each step advances pc by exactly one A64
// instruction (4 bytes) through the linear prologue+nops -- so it exercises both
// the SS machine AND the step-over-breakpoint dance (the first step is FROM the
// breakpointed entry, which the step-over must skip).
#[no_mangle]
#[inline(never)]
extern "C" fn bp_landmark() {
    unsafe {
        core::arch::asm!(
            "nop", "nop", "nop", "nop", "nop", "nop",
            options(nostack, preserves_flags),
        );
    }
}

// Cooperative yield (SYS_YIELD = 87) so the probe runs at -smp 1 between our
// loop iterations. x0 is the syscall return; x8 the number.
#[inline(always)]
fn yield_now() {
    unsafe {
        core::arch::asm!("mov x8, #87", "svc #0", out("x8") _, lateout("x0") _, options(nostack));
    }
}

// Spin mode (DEBUG-FS-DESIGN 5g). Parked at an IRQ tail, a thread that left its
// park for a latched interrupt would run on with its stop still set, so the
// counter is the witness: stopped, it must not move. A note still pending when
// the loop ends is met at the yield's tail.
fn spin(ptr: *mut u64) -> ! {
    unsafe {
        core::arch::asm!(
            "2:",
            "ldr x9, [x21, #8]",   // region[1] += 1
            "add x9, x9, #1",
            "str x9, [x21, #8]",
            "ldr x10, [x21, #16]", // region[2]: the debugger's exit flag
            "cbz x10, 2b",
            in("x20") SENTINEL_SPIN,
            in("x21") ptr,
            out("x9") _,
            out("x10") _,
        );
    }
    yield_now();
    unsafe { t_exits(0) }
}

// Caught mode (DEBUG-FS-DESIGN 4.2, 5.5). With a handler registered, a posted
// note is delivered rather than left queued or terminating, so a debugger that
// steps this loop can watch where the delivery lands: x23 changes only in the
// loop's first instruction, so a step from there that meets the note shows
// whether that instruction ran first.
fn spin_caught(ptr: *mut u64) -> ! {
    unsafe {
        core::arch::asm!(
            "adr x22, 3f",
            "mov x0, x22",
            "mov x8, #45",         // SYS_NOTIFY(the handler)
            "svc #0",
            "adr x24, 2f",
            "mov x23, #0",
            "2:",
            "add x23, x23, #1",
            "ldr x10, [x21, #16]", // region[2]: the debugger's exit flag
            "cbz x10, 2b",
            "b 4f",
            "3:",                  // the handler: region[3] += 1, then NCONT
            "ldr x9, [x21, #24]",
            "add x9, x9, #1",
            "str x9, [x21, #24]",
            "mov x0, #0",
            "mov x8, #46",         // SYS_NOTED(NCONT)
            "svc #0",
            "4:",
            in("x20") SENTINEL_CAUGHT,
            in("x21") ptr,
            out("x0") _,
            out("x8") _,
            out("x9") _,
            out("x10") _,
            out("x22") _,
            out("x23") _,
            out("x24") _,
        );
    }
    yield_now();
    unsafe { t_exits(0) }
}

// The pty modes (ARCH 8.8.3, #964). MUST match jc-probe.
const SPIN_READY: &[u8] = b"SPINNING\n";
const SPIN_HANDLED: &[u8] = b"HANDLED\n";
const TICK_MARK: &[u8] = b"TICK\n";
const TICK_EVERY: Duration = Duration::from_millis(100);
/// 60 s of ticks: past jc-probe's watchdog, so the limit never ends the job
/// inside the ladder, and short enough that an abandoned one does not linger.
const TICK_LIMIT: u32 = 600;

fn tick() -> ! {
    for _ in 0..TICK_LIMIT {
        // SAFETY: SVC wrapper; TICK_MARK is a valid static buffer.
        if unsafe { t_write(1, TICK_MARK.as_ptr(), TICK_MARK.len()) } <= 0 {
            break;
        }
        let _ = libthyla_rs::time::sleep(TICK_EVERY);
    }
    // SAFETY: `!`-returning SVC.
    unsafe { t_exits(0) }
}

// The scenarios' token and refusal. MUST match tools/interactive/lib.exp.
const FGTICK_MARK: &[u8] = b"FGTICK\n";
const FGTICK_NOTTY: &[u8] = b"FGNOTTY\n";

// The terminal's foreground group, or a negative errno when no standard fd
// reaches a terminal of this session. A slave answers only members of its
// session, so a slave that answers is the controlling terminal; a master would
// answer anyone, and a job has none on fd 0-2. The kernel wants read rights on
// the fd it is asked through, which the terminal fds a job inherits carry.
fn terminal_fg() -> i64 {
    let mut fg = -1;
    for fd in 0..3 {
        // SAFETY: SVC wrapper.
        fg = unsafe { t_tty_get_fg(fd) };
        if fg >= 0 {
            break;
        }
    }
    fg
}

fn fgtick() -> ! {
    // SAFETY: SVC wrapper.
    let me = unsafe { t_getpid() };
    for _ in 0..TICK_LIMIT {
        // The group is read every time and must be this process's own. A shell
        // may place a job only after starting it, and until then the job is in
        // the shell's group, which holds the terminal: "my group is the
        // foreground group" would be true there, false once the job is moved,
        // and true again after the handoff.
        // SAFETY: SVC wrapper; 0 names the caller.
        let (own, fg) = (unsafe { t_getpgid(0) }, terminal_fg());
        if own <= 0 || fg < 0 {
            // SAFETY: SVC wrappers; FGTICK_NOTTY is a valid static buffer.
            unsafe {
                let _ = t_write(1, FGTICK_NOTTY.as_ptr(), FGTICK_NOTTY.len());
                t_exits(2)
            }
        }
        // SAFETY: SVC wrapper; FGTICK_MARK is a valid static buffer.
        if own == me
            && fg == own
            && unsafe { t_write(1, FGTICK_MARK.as_ptr(), FGTICK_MARK.len()) } <= 0
        {
            break;
        }
        let _ = libthyla_rs::time::sleep(TICK_EVERY);
    }
    // SAFETY: `!`-returning SVC.
    unsafe { t_exits(0) }
}

// spin-tty: the loop never traps and nothing ends it, so the only way out is a
// note taken at an IRQ return.
fn spin_tty(ptr: *mut u64) -> ! {
    // SAFETY: SVC wrapper; SPIN_READY is a valid static buffer.
    let _ = unsafe { t_write(1, SPIN_READY.as_ptr(), SPIN_READY.len()) };
    spin(ptr);
}

// spin-note: the handler, registered before SPINNING is written, sets
// region[2] and returns with NCONT, which ends the loop.
fn spin_note(ptr: *mut u64) -> ! {
    unsafe {
        core::arch::asm!(
            "adr x0, 3f",
            "mov x8, #45",         // SYS_NOTIFY(the handler)
            "svc #0",
            "mov x0, #1",
            "mov x1, x12",
            "mov x2, x13",
            "mov x8, #10",         // SYS_WRITE(1, SPIN_READY)
            "svc #0",
            "2:",
            "ldr x10, [x21, #16]", // region[2]: the handler's exit flag
            "cbz x10, 2b",
            "b 4f",
            "3:",                  // the handler: region[2] = 1, then NCONT
            "mov x9, #1",
            "str x9, [x21, #16]",
            "mov x0, #0",
            "mov x8, #46",         // SYS_NOTED(NCONT)
            "svc #0",
            "4:",
            in("x21") ptr,
            in("x12") SPIN_READY.as_ptr(),
            in("x13") SPIN_READY.len(),
            out("x0") _,
            out("x1") _,
            out("x2") _,
            out("x8") _,
            out("x9") _,
            out("x10") _,
        );
    }
    // SAFETY: SVC wrapper; SPIN_HANDLED is a valid static buffer.
    let _ = unsafe { t_write(1, SPIN_HANDLED.as_ptr(), SPIN_HANDLED.len()) };
    unsafe { t_exits(0) }
}

// Threads mode (DEBUG-FS-DESIGN 5h). Each thread's frame names it in x22, so a
// debugger reading one thread's registers can tell which thread it got; the
// newest thread's exit leaves a tid that must have no files.
const THREAD_STACK: usize = 16384;

#[repr(C, align(16))]
struct ThreadStacks([[u8; THREAD_STACK]; THREADS_SPIN + 1]);

static mut THREAD_STACKS: ThreadStacks = ThreadStacks([[0; THREAD_STACK]; THREADS_SPIN + 1]);
static mut THREADS_REGION: [u64; 3 + THREADS_SPIN] = [0; 3 + THREADS_SPIN];
// The kernel clears it when the newest thread's exit commits.
static NEWEST_TID_WORD: AtomicU32 = AtomicU32::new(0);

fn threads_spin(region: *mut u64, index: u64) {
    unsafe {
        core::arch::asm!(
            "mov x23, #0",
            "2:",
            "add x23, x23, #1",
            "ldr x10, [x21, #8]",  // region[1]: the debugger's exit flag
            "cbz x10, 2b",
            in("x20") SENTINEL_THREADS,
            in("x21") region,
            in("x22") index,
            out("x10") _,
            out("x23") _,
        );
    }
}

extern "C" fn threads_entry(index: u64) -> ! {
    if index as usize > THREADS_SPIN {
        thread::set_tid_address(&NEWEST_TID_WORD);
        thread::exit_self();
    }
    threads_spin(core::ptr::addr_of_mut!(THREADS_REGION) as *mut u64, index);
    thread::exit_self();
}

fn threads() -> ! {
    let region = core::ptr::addr_of_mut!(THREADS_REGION) as *mut u64;
    let stacks = core::ptr::addr_of_mut!(THREAD_STACKS) as *mut u8;
    NEWEST_TID_WORD.store(u32::MAX, Ordering::Release);
    let mut ok = true;
    for index in 1..=THREADS_SPIN + 1 {
        // SAFETY: each thread gets its own stack, whose top is 16-aligned; the
        // entry takes one u64 and never returns.
        let top = unsafe { stacks.add(index * THREAD_STACK) } as u64;
        match unsafe { thread::spawn_raw((threads_entry as extern "C" fn(u64) -> !) as usize as u64, top, index as u64, 0) } {
            Ok(tid) => unsafe { core::ptr::write_volatile(region.add(1 + index), tid as u64) },
            Err(_) => ok = false,
        }
    }
    if ok && thread::join_tid(&NEWEST_TID_WORD, u32::MAX, Some(Duration::from_secs(10))).is_err() {
        ok = false;
    }
    unsafe { core::ptr::write_volatile(region, if ok { 1 } else { 2 }) };
    threads_spin(region, 0);
    yield_now();
    unsafe { t_exits(0) }
}

// Dirty mode's file and bytes. MUST match jc-probe.
const DIRTY_PATH: &str = "/debug-child-dirty";
const DIRTY_PAYLOAD: &[u8] = b"staged by debug-child, flushed by its exit close\n";

// Dirty mode (DEBUG-FS-DESIGN 5g, death wins in the exit close). A small write
// to a file this fd created is held back by dev9p's write-behind for the close
// to flush. The fd stays open and the child spins, so the file stays dirty for the
// exit close, if that comes within a second: the kernel saves it by itself then.
// One byte on stdout says which: 'R' staged, 'E' not.
fn dirty(ptr: *mut u64) -> ! {
    let staged = match File::create(DIRTY_PATH) {
        Ok(mut f) => {
            let ok = f.write_all(DIRTY_PAYLOAD).is_ok();
            core::mem::forget(f); // the exit close owns the fd
            ok
        }
        Err(_) => false,
    };
    let tag: &[u8] = if staged { b"R" } else { b"E" };
    // SAFETY: SVC wrapper; `tag` is a valid 1-byte buffer.
    let _ = unsafe { t_write(1, tag.as_ptr(), 1) };
    spin(ptr);
}

// Leaver mode MUST match ls-logout.exp, unsynced and stray modes ls-power.exp.
const UNSYNCED_PAYLOAD: &[u8] = b"written and never synced\n";

fn tell(text: &[u8]) {
    // SAFETY: SVC wrapper; `text` is a valid buffer.
    let _ = unsafe { t_write(1, text.as_ptr(), text.len()) };
}

fn leaver(how: &str) -> ! {
    // The leader of a job cannot leave its session, a child of the leader can.
    let started = Command::new("/bin/debug-child")
        .arg("leaver-child")
        .arg(how)
        .stdin(Stdio::Inherit)
        .stdout(Stdio::Inherit)
        .stderr(Stdio::Inherit)
        .spawn();
    // SAFETY: `!`-returning SVC.
    unsafe { t_exits(started.is_err() as i64) }
}

fn leaver_child(drop_home: bool) -> ! {
    // SAFETY: SVC wrappers; 0 names the caller.
    let (login, own) = unsafe { (t_getsid(0), t_setsid()) };
    let mut left = login > 0 && own > 0 && own != login;
    if drop_home {
        // The home is mounted twice: /tmp is a directory of it.
        let home = libthyla_rs::env::var("HOME").unwrap_or_default();
        for at in ["/tmp", home.as_str()] {
            // SAFETY: SVC wrapper; `at` is a valid buffer.
            left &= unsafe { t_unmount(at.as_ptr(), at.len()) } == 0;
        }
        // SAFETY: SVC wrapper; a valid 1-byte path.
        left &= unsafe { t_chdir(b"/".as_ptr(), 1) } == 0;
    }
    if !left {
        tell(b"STAYED\n");
        // SAFETY: `!`-returning SVC.
        unsafe { t_exits(1) }
    }
    tell(b"LEFT\n");
    // SAFETY: SVC wrapper. A leader that is not reaped yet still answers.
    while !drop_home || unsafe { t_getsid(login) } > 0 {
        let _ = libthyla_rs::time::sleep(Duration::from_millis(20));
    }
    loop {
        let mut took = [0u8; 64];
        // Its output is the console's one handle, which reads as well. It is
        // refused while another read holds the console.
        // SAFETY: SVC wrapper; `took` is a valid buffer.
        let n = unsafe { t_read(1, took.as_mut_ptr(), took.len()) };
        if n > 0 {
            tell(b"TOOK ");
            tell(&took[..n as usize]);
            tell(b"\n");
        } else {
            let _ = libthyla_rs::time::sleep(Duration::from_millis(20));
        }
    }
}

fn path_operand() -> &'static str {
    let path = libthyla_rs::env::args().operands().nth(1);
    path.and_then(|p| core::str::from_utf8(p).ok())
        .unwrap_or("")
}

fn unsynced(mark: &[u8]) -> ! {
    let taken = File::create(path_operand()).is_ok_and(|mut f| {
        let ok = f.write_all(UNSYNCED_PAYLOAD).is_ok();
        core::mem::forget(f); // the exit close owns the fd
        ok
    });
    if !taken {
        tell(b"REFUSED\n");
        // SAFETY: `!`-returning SVC.
        unsafe { t_exits(1) }
    }
    tell(mark);
    loop {
        let _ = libthyla_rs::time::sleep(Duration::from_secs(3600));
    }
}

fn synced() -> ! {
    let saved = File::create(path_operand())
        .is_ok_and(|mut f| f.write_all(UNSYNCED_PAYLOAD).is_ok() && f.sync_all().is_ok());
    tell(if saved { b"SYNCED\n" } else { b"REFUSED\n" });
    // SAFETY: `!`-returning SVC.
    unsafe { t_exits(if saved { 0 } else { 1 }) }
}

fn stray() -> ! {
    let null = || File::open("/dev/null").map(Stdio::File);
    let told = (|| {
        let (mut from, to) = pipe()?;
        Command::new("/bin/debug-child")
            .arg("stray-child")
            .arg(path_operand())
            .stdin(null()?)
            .stdout(Stdio::File(to))
            .stderr(null()?)
            .spawn()?;
        let mut text = [0u8; 32];
        let n = from.read(&mut text)?;
        tell(&text[..n]);
        Ok::<bool, libthyla_rs::err::Error>(text.starts_with(b"STRAY"))
    })();
    if told.is_err() {
        tell(b"REFUSED\n");
    }
    // SAFETY: `!`-returning SVC.
    unsafe { t_exits(if told == Ok(true) { 0 } else { 1 }) }
}

// A child of stray's, because the leader of a job cannot leave its session.
fn stray_child() -> ! {
    // SAFETY: SVC wrapper.
    if unsafe { t_setsid() } < 0 {
        tell(b"NO SESSION\n");
        // SAFETY: `!`-returning SVC.
        unsafe { t_exits(1) }
    }
    unsynced(b"STRAY\n")
}

// NB: debug-child prints NOTHING to the console. It runs concurrently with
// debug-probe on another CPU; any console write would interleave (byte-race)
// with the probe's output and make the E2E report unreadable. Its liveness is
// proven by debug-probe successfully stopping + inspecting it. Dirty mode's one
// byte goes to fd 1, which its driver spawns as a pipe.
#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    // A 4-word stack region the debugger reaches via /proc/<pid>/mem:
    //   [0] = SENTINEL_MEM  (read-checked)
    //   [1] = resume flag   (written 1 to release loop1 into loop2)
    //   [2] = exit flag     (written 1 to release loop2 into the watch phase)
    //   [3] = watch target  (8a-2b-3: the WRITE watchpoint is armed on &region[3];
    //                        the watched store below traps). Pre-initialized here
    //                        (before any wp is armed) so its page is resident.
    // write_volatile pins the initial stores before the asm block reads region[1]
    // and before the debugger reads region[0].
    let mut region: [u64; 4] = [0; 4];
    unsafe {
        core::ptr::write_volatile(&mut region[0], SENTINEL_MEM);
        core::ptr::write_volatile(&mut region[1], 0u64);
        core::ptr::write_volatile(&mut region[2], 0u64);
        core::ptr::write_volatile(&mut region[3], 0u64);
    }
    let ptr = region.as_mut_ptr();
    if libthyla_rs::env::args().operands().next() == Some(&b"spin"[..]) {
        spin(ptr);
    }
    if libthyla_rs::env::args().operands().next() == Some(&b"spin-caught"[..]) {
        spin_caught(ptr);
    }
    if libthyla_rs::env::args().operands().next() == Some(&b"dirty"[..]) {
        dirty(ptr);
    }
    if libthyla_rs::env::args().operands().next() == Some(&b"leaver"[..]) {
        let drop_home = libthyla_rs::env::args().operands().nth(1) == Some(&b"drop"[..]);
        leaver(if drop_home { "drop" } else { "keep" });
    }
    if libthyla_rs::env::args().operands().next() == Some(&b"leaver-child"[..]) {
        leaver_child(libthyla_rs::env::args().operands().nth(1) == Some(&b"drop"[..]));
    }
    if libthyla_rs::env::args().operands().next() == Some(&b"unsynced"[..]) {
        unsynced(b"WRITTEN\n");
    }
    if libthyla_rs::env::args().operands().next() == Some(&b"synced"[..]) {
        synced();
    }
    if libthyla_rs::env::args().operands().next() == Some(&b"stray"[..]) {
        stray();
    }
    if libthyla_rs::env::args().operands().next() == Some(&b"stray-child"[..]) {
        stray_child();
    }
    if libthyla_rs::env::args().operands().next() == Some(&b"tick"[..]) {
        tick();
    }
    if libthyla_rs::env::args().operands().next() == Some(&b"fgtick"[..]) {
        fgtick();
    }
    if libthyla_rs::env::args().operands().next() == Some(&b"spin-tty"[..]) {
        spin_tty(ptr);
    }
    if libthyla_rs::env::args().operands().next() == Some(&b"spin-note"[..]) {
        spin_note(ptr);
    }
    if libthyla_rs::env::args().operands().next() == Some(&b"threads"[..]) {
        threads();
    }
    let bp = (bp_landmark as extern "C" fn()) as usize as u64;

    // loop1: pin SENTINEL_REG in x20, the region pointer in x21, and the bp
    // landmark VA in x22 across a yield loop. `in("x20"/"x21"/"x22")` reserve all
    // three for the whole block, and the yield's trapframe save/restore preserves
    // them, so a debug stop at any tail freezes them at exactly these values. We
    // spin until the debugger sets region[1] != 0, then fall through to loop2.
    unsafe {
        core::arch::asm!(
            "2:",
            "mov x8, #87",        // SYS_YIELD
            "svc #0",
            "ldr x9, [x21, #8]",  // reload the resume flag (region[1])
            "cbz x9, 2b",
            in("x20") SENTINEL_REG,
            in("x21") ptr,
            in("x22") bp,
            out("x8") _,
            out("x9") _,
        );
    }

    // loop2: call the breakpointed landmark each iteration until the debugger sets
    // region[2] != 0. The FIRST call traps (the armed bp -> the whole-Proc stop);
    // after the debugger disarms the bp, sets region[2], and resumes, the landmark
    // runs clean and we fall through to the watch phase.
    loop {
        bp_landmark();
        if unsafe { core::ptr::read_volatile(&region[2]) } != 0 {
            break;
        }
        yield_now();
    }

    // 8a-2b-3 watch phase: a single store to region[3]. If the debugger armed a
    // WRITE watchpoint on &region[3] (which it did, before releasing loop2 above),
    // this STR traps (EC 0x34 -> the whole-Proc stop; the debugger's regs.pc == this
    // store instruction). After the debugger removes the wp (hwrmwatch, stopped-only)
    // and resumes, the STR re-executes untrapped and we exit(0). The wp is the ONLY
    // reason this store stops -- no bp is armed here (the debugger disarmed it).
    unsafe { core::ptr::write_volatile(&mut region[3], WATCH_VALUE); }

    // Keep `region` live to the asm (its address escaped into the block).
    let _ = unsafe { core::ptr::read_volatile(&region[1]) };
    unsafe { t_exits(0) }
}
