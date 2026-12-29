// /bin/jc-probe -- the PTY-4 job-control E2E (boot-fatal via joey).
//
// The DRIVER plays the human at a terminal: mint a pts, host a REAL `ut` on
// the slave (the ptyhost shape, minus the pumps -- the probe IS the outer
// terminal), and script the job-control ladder against the master.
//
// The stoppable foreground job is `debug-child tick`: it only writes, so what
// those legs show is the stop/report/resume machinery and nothing of who may
// read the terminal. That is the cat legs' subject (PTY-DESIGN 4.2). The tick
// child is ended by `^C`, never by
// its own limit (60 s, past the watchdog): a short job's wall deadline keeps
// running WHILE the job is stopped, so the stop window and the post-resume
// window both race the expiry -- the PTY-4e F2 right edge, and the repro
// artifact that originally masked the re-stop leg (task #19). Its TICKs are
// what `sleep` could not give: a sign the job is running again after `fg`.
//
// No signal waits on a clock to find its job. Each one is sent once the pts's
// foreground group is the job's (read from the master side), and the re-stop
// also once the job is seen running again. A wall-clock pause cannot stand in
// for either: the shell's spawn and handoff are compute, and a `^Z` that
// arrives before them goes to the shell, which ignores it.
//
// The matching discipline: the ut LINE EDITOR redraws the prompt on every
// keystroke, so the master stream is full of escape noise WHILE ut is at its
// prompt -- but a foreground EXTERNAL's OUTPUT window is clean (ut is blocked
// in its stop-aware wait). So the run/health legs match an UPPERCASE token
// emitted only by a `| tr a-z A-Z` pipeline (never in the lowercase editor
// echo -- the LS-CI idiom); the stop legs match the `Stopped` line (produced
// only by ut's job-control report -- signal chars are consumed, never echoed);
// the fg legs match the job command line `bi_fg` echoes before the handoff.
//
// Every silent-hang mode (a mis-routed signal -> a marker that never comes ->
// `t_read` parks forever) is converted into a named FAIL by the watchdog
// thread (PTY-4e F2): normal completion is a couple of seconds; the watchdog
// exit_groups(3) with a message after WATCHDOG_SECS.
//
// Ladder:
//   run    `echo runok | tr a-z A-Z` -> RUNOK  (a clean fg external + pipeline
//          under jc: own pgrp + terminal handoff + the stop-aware wait, clean)
//   stop   foreground `debug-child tick`; once it holds the terminal, `^Z`
//          (0x1a) -> tty:susp -> the kernel stops its group -> ut's
//          WAIT_UNTRACED report -> `[1]+ Stopped` on pts
//   jobs   the listing shows the job Stopped
//   restop `fg` resumes (terminal + SYS_TTY_CONT; a fresh TICK shows it); a
//          second `^Z` re-stops it -- the re-stop IS the resume proof (only a
//          RUNNING job can stop again) and the task-#19 decisive leg
//   bg     `bg` resumes the re-stopped job in the background (the `&` line;
//          no terminal handoff -- the job runs on, reading nothing)
//   int    `fg` foregrounds the RUNNING job (harmless cont); `^C` (0x03) ->
//          interrupt -> the job default-terminates (LS-5) -> a live prompt.
//          Post-resume signal delivery, the F4 leg -- no deadline reliance.
//   health `echo fgok | tr a-z A-Z` -> FGOK (the shell owns the terminal and
//          still runs pipelines after the whole stop/resume cycle)
//   catstop `^Z` on a `cat` that waits for a line. The next line goes to the
//          SHELL, which runs it (TYPED); after `fg` the next one goes to cat.
//          A reader that waited in ptyfs would take the shell's line: its read
//          was let through while it was in front, and a stop does not recall it.
//   ahead  The same with the `^Z` and the shell's line in ONE write, so no time
//          passes between the stop and the line behind it (AHEAD).
//   ttin   `cat &` reads the terminal from behind: `tty:ttin` stops it. `wait`
//          ends at the stop with 149, 128 + SIGTTIN, and the next prompt says
//          `Stopped (tty input)`. `fg` gives it the terminal: it reads a line.
//   eof    `^D` in line mode (PTY-DESIGN 5): after text it hands the text to
//          `cat`, on an empty line it ends cat's input, and cat ends with 0
//          (EOFWAS-0; a `^C` gives 130). Then a `^D` at a job that reads
//          nothing, and `^C`: it must not reach the prompt behind the job, where
//          it is the key that ends the session (ALIVE).
//   nested A shell inside a script. The one that leaves gives the terminal back
//          to the script's group, whose next command reads it. Then the script is
//          stopped under the shell: the outer shell has the terminal, the inner
//          one ends at its first read, and must not hand the terminal on.
//   spinint `debug-child spin-tty` writes SPINNING and spins with no syscall;
//          `^C` must end it and give a prompt. Only an IRQ return reaches a
//          thread that never traps (ARCH 8.8.3, #964: the IRQ tail had no
//          notes leg, and a spinner outlived every ^C into the watchdog).
//   spinnote `debug-child spin-note` registers a handler first; `^C` must run
//          it inside the spin (HANDLED), and the prompt follows its exit.
//   maskst `susp-mask-child` MASKS NOTE_BIT_TTY, so `^Z` finds no thread
//          willing to take the stop and the fan POSTS the note instead
//          (POSIX pending). It reads the queued note back from the kernel,
//          says MASKHELD and keeps ticking -- the ARM assertion, and the leg
//          that must fail LOUDLY -- then unmasks, and the deferred stop lands
//          on the EL0 return from that very syscall.
//          The ONLY leg that reaches the tail's NOTE_DFL_STOP arm: every rung
//          above takes the POST-time stop, which consumes the signal before
//          the note is ever left queued.
//   exit   `exit` -> drain-then-EOF + a clean reap.
//   killst `debug-child dirty` stages a write on a 9P file and spins; /proc's
//          `suspend` job-stops it (the owner a ^Z sets) and `kill` kills it,
//          and it must be reaped with no resume, its write flushed. Its exit
//          close flushes the bytes, and a close that parked for the stop
//          would hold the dying job until a resume that never comes
//          (DEBUG-FS-DESIGN 5g, death wins in the exit close).

#![no_std]
#![no_main]

extern crate alloc;

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use core::sync::atomic::{AtomicBool, AtomicU8, AtomicUsize, Ordering};
use core::time::Duration;
use libthyla_rs::fs::{self, File, OpenOptions};
use libthyla_rs::io::{Read, Write};
use libthyla_rs::process::{Command, Stdio};
use libthyla_rs::time::Instant;
use libthyla_rs::{
    t_burrow_attach, t_close, t_exit_group, t_fstat, t_open, t_putstr, t_read, t_tty_get_fg,
    t_wait_if_stopped, t_wait_pid_for, t_write, thread, T_ORDWR, T_WAIT_UNTRACED, T_WAIT_WNOHANG,
    T_WALK_OPEN_FROM_ROOT,
};

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

/// The ptyfs endpoint-qid contract: PTS_FLAG | N<<8 | filekind (1 = master).
const PTS_FLAG: u64 = 1 << 40;

/// The ut prompt tail: RIGHT TACK (U+22A2) -- see Repl::prompt.
const PROMPT: &[u8] = b"\xe2\x8a\xa2";

/// Per-leg read bound (each read blocks for >= 1 byte; the watchdog is the
/// silent-hang backstop, this caps a chatty-but-wrong stream).
const MAX_READS_PER_LEG: usize = 512;

/// The stoppable job (`debug-child tick`) as typed, as ut echoes it, and what
/// it writes while it runs. MUST match debug-child's tick mode.
const JOB_LINE: &[u8] = b"debug-child tick\r";
const JOB_ECHO: &[u8] = b"debug-child tick";
const TICK: &[u8] = b"TICK";

/// The handoff wait's poll and its bound: a job that never takes the terminal
/// is a named FAIL well inside the watchdog. The bound is elapsed time, not a
/// count of polls, so a slow guest cannot stretch it past the watchdog.
const HANDOFF_POLL: Duration = Duration::from_millis(5);
const HANDOFF_LIMIT: Duration = Duration::from_secs(8);
/// Sixteen in that limit, which the redraws of a line leave room for in the terminal's 4 KiB.
const KEY_EVERY: Duration = Duration::from_millis(500);

/// A pause AFTER a job is known to hold the terminal, for the spin legs' own
/// reason (a spinner past its write's return tail). Nothing fails if it is too
/// short: no signal waits on it to find its job. A handoff that takes longer
/// than this is reported.
const SETTLE: Duration = Duration::from_millis(400);

/// The ticks the masked child writes between MASKHELD and MASKOFF. MUST match
/// susp-mask-child's HOLD_TICKS.
const MASK_HOLD_TICKS: usize = 3;

/// The silent-hang watchdog (PTY-4e F2): a mis-routed signal leaves the ladder
/// blocked in `t_read` with no further bytes ever arriving -- the master is
/// deliberately non-QTPOLL, so no read timeout exists. 40 s covers heavy-host
/// dilation while still converting a hang into a clean named FAIL well inside
/// the 90 s boot timeout.
///
/// Raised from 25 s when the maskstop rung landed: that rung waits on the
/// CHILD's own 250 ms ticks plus a 2 s quiet window. Its dominant term is
/// wall-clock SLEEPING, which does not dilate under TCG the way compute does --
/// but the margin is sized for the whole ladder dilating anyway.
const WATCHDOG_SECS: u64 = 40;
const WATCHDOG_STACK: u64 = 32 * 1024;

/// R2-F3: the disarm. Set by run() the moment the ladder has PASSED, so a
/// slow-but-passing run (the [PASS-print .. process-exit] tail racing the
/// 25 s mark, or a dilated-host ladder) is never converted into a FAIL by
/// the watchdog's exit_group beating the main thread's own exit.
static WD_DISARM: AtomicBool = AtomicBool::new(false);

/// What the watchdog can say of a silent hang: the step that waits, and the last bytes the
/// terminal gave. The main thread writes them and the watchdog reads them while it is parked.
static STEP: [AtomicU8; 32] = [const { AtomicU8::new(0) }; 32];
static SEEN: [AtomicU8; 512] = [const { AtomicU8::new(0) }; 512];
static SEEN_LEN: AtomicUsize = AtomicUsize::new(0);

fn note_step(step: &str) {
    for (i, slot) in STEP.iter().enumerate() {
        slot.store(step.as_bytes().get(i).copied().unwrap_or(0), Ordering::Relaxed);
    }
}

fn note_seen(bytes: &[u8]) {
    let at = SEEN_LEN.load(Ordering::Relaxed);
    for (i, &b) in bytes.iter().enumerate() {
        SEEN[(at + i) % SEEN.len()].store(b, Ordering::Relaxed);
    }
    SEEN_LEN.store(at + bytes.len(), Ordering::Release);
}

fn say_where_it_hangs() {
    let step: Vec<u8> =
        STEP.iter().map(|b| b.load(Ordering::Relaxed)).take_while(|&b| b != 0).collect();
    let end = SEEN_LEN.load(Ordering::Acquire);
    let tail: Vec<u8> = (end.saturating_sub(SEEN.len())..end)
        .map(|i| SEEN[i % SEEN.len()].load(Ordering::Relaxed))
        .collect();
    t_putstr(&format!(
        "jc-probe: it waits at {}; the terminal's last bytes: \"{}\"\n",
        String::from_utf8_lossy(&step),
        tail.escape_ascii()
    ));
    let mut procs = String::new();
    if File::open("/ctl/procs").and_then(|mut f| f.read_to_string(&mut procs)).is_ok() {
        for line in procs.lines() {
            t_putstr(&format!("jc-probe: procs: {}\n", line));
        }
    }
}

extern "C" fn watchdog_main(_arg: u64) {
    let _ = libthyla_rs::time::sleep(Duration::from_secs(WATCHDOG_SECS));
    if WD_DISARM.load(Ordering::Acquire) {
        // The ladder passed while we slept: exit just this thread and let
        // the main thread's exit carry the real status.
        // SAFETY: `!`-returning SVC.
        unsafe { libthyla_rs::t_thread_exit() }
    }
    t_putstr("jc-probe: FAIL (watchdog -- a leg hung silently)\n");
    say_where_it_hangs();
    // SAFETY: `!`-returning SVC.
    unsafe { t_exit_group(3) }
}

fn settle() {
    let _ = libthyla_rs::time::sleep(SETTLE);
}

/// Wait until the terminal is held by a job (`to_job`), or by ut again. ut
/// reads the accepted line, spawns the job, puts it in a group and hands it
/// the terminal; a `^Z`/`^C` sent before the last of those reaches ut
/// (self-managing: note-only) instead of the job, the job runs on and its
/// marker never comes. The master side reads the foreground group at any time
/// (SYS_TTY_GET_FG), so this is the condition itself, with no clock in it.
fn await_terminal(mfd: i64, shell_fg: i64, to_job: bool, leg: &str) -> bool {
    let start = Instant::now();
    loop {
        // SAFETY: SVC wrapper on the live master.
        let fg = unsafe { t_tty_get_fg(mfd) };
        if fg > 0 && (fg != shell_fg) == to_job {
            let ms = start.elapsed().as_millis();
            if ms > SETTLE.as_millis() {
                t_putstr(&format!("jc-probe: {} handoff took {} ms\n", leg, ms));
            }
            return true;
        }
        if start.elapsed() >= HANDOFF_LIMIT {
            break;
        }
        let _ = libthyla_rs::time::sleep(HANDOFF_POLL);
    }
    t_putstr("jc-probe: FAIL (");
    t_putstr(leg);
    t_putstr(if to_job {
        ": the job never took the terminal)\n"
    } else {
        ": ut never took the terminal back)\n"
    });
    false
}

/// Wait until a group that is none of `known` has the terminal, and say which.
fn await_new_group(mfd: i64, known: &[i64], leg: &str) -> Option<i64> {
    let start = Instant::now();
    while start.elapsed() < HANDOFF_LIMIT {
        // SAFETY: SVC wrapper on the live master.
        let fg = unsafe { t_tty_get_fg(mfd) };
        if fg > 0 && !known.contains(&fg) {
            return Some(fg);
        }
        let _ = libthyla_rs::time::sleep(HANDOFF_POLL);
    }
    t_putstr(&format!("jc-probe: FAIL ({}: no new group took the terminal)\n", leg));
    None
}

fn await_group(mfd: i64, group: i64, leg: &str) -> bool {
    let start = Instant::now();
    while start.elapsed() < HANDOFF_LIMIT {
        // SAFETY: SVC wrapper on the live master.
        if unsafe { t_tty_get_fg(mfd) } == group {
            return true;
        }
        let _ = libthyla_rs::time::sleep(HANDOFF_POLL);
    }
    t_putstr(&format!("jc-probe: FAIL ({}: group {} never had the terminal)\n", leg, group));
    false
}

/// Wait until `pid`, a shell that is behind, has ended: a zombie, or reaped. It ends at a read,
/// which it makes when it sees that there is something to read. The shell in front can have taken
/// all of that before it looks, so a space is typed now and then.
fn await_end(d: &Driver, pid: i64, leg: &str) -> bool {
    let start = Instant::now();
    let mut keys = 0;
    while start.elapsed() < HANDOFF_LIMIT {
        let mut status = String::new();
        let read = File::open(&format!("/proc/{}/status", pid))
            .and_then(|mut f| f.read_to_string(&mut status));
        if read.is_err() || status.contains("ZOMBIE") {
            return true;
        }
        if start.elapsed() >= KEY_EVERY * (keys + 1) {
            keys += 1;
            if !d.send(b" ", leg) {
                return false;
            }
        }
        let _ = libthyla_rs::time::sleep(HANDOFF_POLL);
    }
    t_putstr(&format!("jc-probe: FAIL ({}: the inner shell did not end)\n", leg));
    false
}

fn await_handoff(mfd: i64, shell_fg: i64, leg: &str) -> bool {
    await_terminal(mfd, shell_fg, true, leg)
}

/// The killst rung's file and bytes. MUST match debug-child's dirty mode.
const DIRTY_PATH: &str = "/debug-child-dirty";
const DIRTY_PAYLOAD: &[u8] = b"staged by debug-child, flushed by its exit close\n";

/// The killst reap bound (400 x 25 ms). A correct kernel reaps the killed
/// child at once; the bound turns a close parked for the stop into a named
/// FAIL well inside the watchdog.
const KILLST_TRIES: u32 = 400;
const KILLST_POLL: Duration = Duration::from_millis(25);
/// Less than the second for which the kernel holds a write back.
const HELD_FOR: Duration = Duration::from_millis(900);

fn ctl_write(pid: i32, verb: &[u8]) -> bool {
    match OpenOptions::new().write(true).open(&format!("/proc/{}/ctl", pid)) {
        Ok(mut f) => f.write_all(verb).is_ok(),
        Err(_) => false,
    }
}

fn file_holds(path: &str, want: &[u8]) -> bool {
    let mut f = match File::open(path) {
        Ok(f) => f,
        Err(_) => return false,
    };
    let mut buf = [0u8; 128];
    let mut n = 0;
    while n < buf.len() {
        match f.read(&mut buf[n..]) {
            Ok(0) => break,
            Ok(k) => n += k,
            Err(_) => return false,
        }
    }
    &buf[..n] == want
}

/// The killst rung (see the ladder above). A failing run names the failure,
/// then ends and reaps the child, so it never strands it.
fn killstop() -> i64 {
    let _ = fs::remove_file(DIRTY_PATH);
    let began = Instant::now(); // no write of the child's is older
    let mut child = match Command::new("/bin/debug-child")
        .arg("dirty")
        .stdin(Stdio::Piped)
        .stdout(Stdio::Piped)
        .stderr(Stdio::Piped)
        .spawn()
    {
        Ok(c) => c,
        Err(_) => {
            t_putstr("jc-probe: FAIL (spawn debug-child dirty) at leg killst\n");
            return 13;
        }
    };
    let pid = child.pid();

    // The go-ahead: one byte once the write is staged.
    let mut tag = [0u8; 1];
    let got = match child.stdout.as_mut() {
        Some(o) => o.read(&mut tag).unwrap_or(0),
        None => 0,
    };
    let ready = got == 1 && tag[0] == b'R';
    // No look at the file before the kill: a stat or an open of it lands the
    // child's staged run itself (vote M23), and the rung is here to watch the
    // exit close flush it. No observer on the session sees a staged run, so
    // staging itself is the kernel suite's to pin.

    // Stop the job, and see the stop reported (a report, not a reap).
    let suspended = ready && ctl_write(pid, b"suspend");
    let mut stopped = false;
    if suspended {
        let mut st: i32 = 0;
        // SAFETY: SVC wrapper; &mut st is a valid writable i32.
        let r = unsafe { t_wait_pid_for(pid, T_WAIT_UNTRACED, &mut st as *mut i32) };
        stopped = r == pid as i64 && t_wait_if_stopped(st);
    }

    // Kill it while it is stopped, and reap it with no resume.
    let killed = stopped && ctl_write(pid, b"kill");
    let mut reaped = false;
    if killed {
        for _ in 0..KILLST_TRIES {
            let mut st: i32 = 0;
            // SAFETY: as above.
            let r = unsafe { t_wait_pid_for(pid, T_WAIT_WNOHANG, &mut st as *mut i32) };
            if r == pid as i64 {
                reaped = true;
                break;
            }
            if r < 0 {
                break;
            }
            let _ = libthyla_rs::time::sleep(KILLST_POLL);
        }
    }
    if !reaped {
        let why = if !ready {
            "the child did not stage its write"
        } else if !suspended {
            "the /proc suspend write was refused"
        } else if !stopped {
            "the job stop was not reported"
        } else if !killed {
            "the /proc kill write was refused"
        } else {
            "a killed job-stopped child was not reaped: its exit close parked for the stop"
        };
        // Named before the cleanup, which the watchdog bounds if it cannot end.
        t_putstr(&format!("jc-probe: FAIL ({}) at leg killst\n", why));
        // Never strand it: a resume ends a park the kill could not, a kill
        // ends the rest, and the reap blocks until it is gone.
        let _ = ctl_write(pid, b"resume");
        let _ = ctl_write(pid, b"kill");
        let mut st: i32 = 0;
        // SAFETY: as above.
        let _ = unsafe { t_wait_pid_for(pid, 0, &mut st as *mut i32) };
        drop(child);
        let _ = fs::remove_file(DIRTY_PATH);
        return 13;
    }
    drop(child);
    // The kernel saves a held write by itself when it is a second old, and then the
    // exit close had nothing to flush and nothing to park for.
    let took = began.elapsed();
    if took >= HELD_FOR {
        t_putstr(&format!(
            "jc-probe: killst took {} ms, so the exit close's flush is not shown\n",
            took.as_millis()
        ));
    }

    // The flush ran: the kill did not cost the child its accepted write, and a
    // stat of the file shows its size.
    let flushed = file_holds(DIRTY_PATH, DIRTY_PAYLOAD);
    let sized = matches!(fs::metadata(DIRTY_PATH), Ok(m) if m.len() == DIRTY_PAYLOAD.len() as u64);
    let _ = fs::remove_file(DIRTY_PATH);
    if !flushed {
        t_putstr("jc-probe: FAIL (the killed child's exit close did not flush its staged write) at leg killst\n");
        return 13;
    }
    if !sized {
        t_putstr("jc-probe: FAIL (the stat does not show the flushed bytes) at leg killst\n");
        return 13;
    }
    0
}

/// Per-leg breadcrumb: with silent-hang legs bounded only by the watchdog,
/// the UART trail is what names the hung leg.
fn leg(name: &str) {
    t_putstr("jc-probe: leg ");
    t_putstr(name);
    t_putstr("\n");
}

fn open_rdwr(path: &str) -> i64 {
    // SAFETY: t_open is the SYS_OPEN SVC wrapper; path is a valid byte slice.
    unsafe { t_open(T_WALK_OPEN_FROM_ROOT, path.as_ptr(), path.len(), T_ORDWR) }
}

fn occurrences(hay: &[u8], needle: &[u8]) -> usize {
    if needle.is_empty() || hay.len() < needle.len() {
        return 0;
    }
    let mut c = 0;
    let mut i = 0;
    while i + needle.len() <= hay.len() {
        if &hay[i..i + needle.len()] == needle {
            c += 1;
            i += needle.len();
        } else {
            i += 1;
        }
    }
    c
}

struct Driver {
    mfd: i64,
    acc: Vec<u8>,
}

impl Driver {
    fn send(&self, b: &[u8], leg: &str) -> bool {
        note_step(leg);
        // SAFETY: SVC wrapper; b is a valid slice, mfd the live master.
        let ok = unsafe { t_write(self.mfd, b.as_ptr(), b.len()) } == b.len() as i64;
        if !ok {
            t_putstr("jc-probe: FAIL send at leg ");
            t_putstr(leg);
            t_putstr("\n");
        }
        ok
    }

    /// Read the master until `needle` has appeared `count` times in the bytes
    /// accumulated SINCE `mark`. Bounded by MAX_READS_PER_LEG (chatty streams)
    /// + the watchdog (silent ones).
    fn read_until(&mut self, mark: usize, needle: &[u8], count: usize, leg: &str) -> bool {
        note_step(leg);
        let mut reads = 0;
        loop {
            if occurrences(&self.acc[mark..], needle) >= count {
                return true;
            }
            if reads >= MAX_READS_PER_LEG {
                t_putstr("jc-probe: FAIL (marker never arrived) at leg ");
                t_putstr(leg);
                t_putstr("\n");
                return false;
            }
            let mut b = [0u8; 512];
            // SAFETY: SVC wrapper over this fn's stack buffer.
            let n = unsafe { t_read(self.mfd, b.as_mut_ptr(), b.len()) };
            if n <= 0 {
                t_putstr("jc-probe: FAIL (master EOF) at leg ");
                t_putstr(leg);
                t_putstr("\n");
                return false;
            }
            note_seen(&b[..n as usize]);
            self.acc.extend_from_slice(&b[..n as usize]);
            reads += 1;
        }
    }

    /// Read until `want` has appeared `count` times since `mark`, FAILING with
    /// a named diagnosis if `bad` shows up first.
    ///
    /// This exists for the maskstop rung's ARM ASSERTION, where the thing being
    /// asserted is that the child keeps RUNNING through a `^Z`. Without the
    /// `bad` arm a mask that never installed would stop the child, `want` would
    /// never arrive, and the leg would hang into the watchdog -- a failure
    /// that names the leg but not the cause, and reads identically to a kernel
    /// bug in the path the rung is actually testing. `bad` is the shell's
    /// `Stopped` report, which is exactly the witness that the ^Z was applied at
    /// POST time -- i.e. that the precondition was never constructed and nothing
    /// downstream of it would have meant anything.
    fn read_until_unless(
        &mut self,
        mark: usize,
        want: &[u8],
        count: usize,
        bad: &str,
        leg: &str,
    ) -> bool {
        note_step(leg);
        let mut reads = 0;
        loop {
            // Name the token that fired. "precondition never held" was true but
            // said nothing: the three uses fail for three different reasons
            // (the mask never installed / the child ran to completion without
            // stopping / the vehicle could not mask at all), and under sabotage
            // the log line IS the diagnosis.
            if occurrences(&self.acc[mark..], bad.as_bytes()) > 0 {
                t_putstr("jc-probe: FAIL (saw '");
                t_putstr(bad);
                t_putstr("' first) at leg ");
                t_putstr(leg);
                t_putstr("\n");
                return false;
            }
            if occurrences(&self.acc[mark..], want) >= count {
                return true;
            }
            if reads >= MAX_READS_PER_LEG {
                t_putstr("jc-probe: FAIL (marker never arrived) at leg ");
                t_putstr(leg);
                t_putstr("\n");
                return false;
            }
            let mut b = [0u8; 512];
            // SAFETY: SVC wrapper over this fn's stack buffer.
            let n = unsafe { t_read(self.mfd, b.as_mut_ptr(), b.len()) };
            if n <= 0 {
                t_putstr("jc-probe: FAIL (master EOF) at leg ");
                t_putstr(leg);
                t_putstr("\n");
                return false;
            }
            note_seen(&b[..n as usize]);
            self.acc.extend_from_slice(&b[..n as usize]);
            reads += 1;
        }
    }

    /// How many times `needle` occurs since `mark`. The quiet-window assertion
    /// reads this AFTER a positively-terminated window, never as a blocking
    /// wait -- the master is non-QTPOLL, so "read and hope nothing comes" would park
    /// forever exactly when the code under test is WORKING.
    fn count_since(&self, mark: usize, needle: &[u8]) -> usize {
        occurrences(&self.acc[mark..], needle)
    }

    /// Read until EOF (the exit leg). True iff EOF arrived within bounds.
    fn read_to_eof(&mut self, leg: &str) -> bool {
        note_step(leg);
        let mut reads = 0;
        loop {
            if reads >= MAX_READS_PER_LEG {
                t_putstr("jc-probe: FAIL (no EOF) at leg ");
                t_putstr(leg);
                t_putstr("\n");
                return false;
            }
            let mut b = [0u8; 512];
            // SAFETY: SVC wrapper over this fn's stack buffer.
            let n = unsafe { t_read(self.mfd, b.as_mut_ptr(), b.len()) };
            if n <= 0 {
                return true;
            }
            note_seen(&b[..n as usize]);
            self.acc.extend_from_slice(&b[..n as usize]);
            reads += 1;
        }
    }

    fn mark(&self) -> usize {
        self.acc.len()
    }

    /// The offset just past the first `needle` at or after `mark`.
    fn past(&self, mark: usize, needle: &[u8]) -> Option<usize> {
        self.acc[mark..]
            .windows(needle.len())
            .position(|w| w == needle)
            .map(|i| mark + i + needle.len())
    }
}

/// A `cat` in front gets `line` and writes it back: once as the terminal's echo
/// of the typing, once as cat's own output.
fn cat_answers(d: &mut Driver, line: &[u8], leg: &str) -> bool {
    let m = d.mark();
    d.send(line, leg) && d.send(b"\r", leg) && d.read_until(m, line, 2, leg)
}

/// `^C` ends the `cat` in front, and ut has the terminal again.
fn cat_ends(d: &mut Driver, shell_fg: i64, leg: &str) -> bool {
    let m = d.mark();
    d.send(&[0x03], leg)
        && d.read_until(m, PROMPT, 1, leg)
        && await_terminal(d.mfd, shell_fg, false, leg)
}

/// The nested rung's script. It says when it runs, and reading up to that empties the
/// master's ring of the editor's redraws. Its first `head` ends with a line, so the script's
/// group is known before the shell inside takes the terminal.
const NEST_PATH: &str = "/jc-nest.ut";
const NEST_SCRIPT: &[u8] = b"echo nesting | tr a-z A-Z\nhead -n 1\nut\nhead -n 1\n";
const NEST_LINE: &[u8] = b"ut /jc-nest.ut\r";

/// As `cat_answers`, and the offset just past the answer: what follows can come in the
/// same read, so a mark taken afterwards may lie behind it.
fn answered(d: &mut Driver, line: &[u8], leg: &str) -> Option<usize> {
    let m = d.mark();
    if !cat_answers(d, line, leg) {
        return None;
    }
    let echo = d.past(m, line)?;
    d.past(echo, line)
}

/// Runs the script up to the prompt of the shell inside it: (the script's group, the
/// inner shell's).
fn nest(d: &mut Driver, shell_fg: i64, line: &[u8]) -> Option<(i64, i64)> {
    let m = d.mark();
    if !d.send(NEST_LINE, "nested-spawn") || !d.read_until(m, b"NESTING", 1, "nested-spawn") {
        return None;
    }
    let script = await_new_group(d.mfd, &[shell_fg], "nested-script")?;
    let m = answered(d, line, "nested-first")?;
    let inner = await_new_group(d.mfd, &[shell_fg, script], "nested-inner")?;
    d.read_until(m, PROMPT, 1, "nested-inner-prompt")
        .then_some((script, inner))
}

/// The script's last command reads `line`, and the outer shell has the terminal again.
fn nest_ends(d: &mut Driver, shell_fg: i64, line: &[u8]) -> bool {
    let Some(m) = answered(d, line, "nested-last") else {
        return false;
    };
    d.read_until(m, PROMPT, 1, "nested-end")
        && await_terminal(d.mfd, shell_fg, false, "nested-end")
}

fn nested(d: &mut Driver, shell_fg: i64) -> bool {
    let made = File::create(NEST_PATH).and_then(|mut f| f.write_all(NEST_SCRIPT));
    if made.is_err() {
        t_putstr("jc-probe: FAIL (cannot write the script) at leg nested\n");
        return false;
    }
    let ok = nested_gives_back(d, shell_fg) && nested_leaves_alone(d, shell_fg);
    let _ = fs::remove_file(NEST_PATH);
    ok
}

fn nested_gives_back(d: &mut Driver, shell_fg: i64) -> bool {
    let Some((script, _)) = nest(d, shell_fg, b"nestone") else {
        return false;
    };
    // The inner shell's group is empty once it has gone. Had it kept the terminal, the
    // script's `head` would read from behind and be stopped.
    d.send(b"exit\r", "nested-exit")
        && await_group(d.mfd, script, "nested-back")
        && nest_ends(d, shell_fg, b"nesttwo")
}

fn nested_leaves_alone(d: &mut Driver, shell_fg: i64) -> bool {
    let Some((script, inner)) = nest(d, shell_fg, b"nestthree") else {
        return false;
    };
    let m = d.mark();
    if !ctl_write(script as i32, b"suspend") {
        t_putstr("jc-probe: FAIL (the /proc suspend write was refused) at leg nested\n");
        return false;
    }
    // The inner shell ends, and the outer one has only read keys meanwhile: it has run nothing,
    // after which it would have taken the terminal back whoever had it.
    if !d.read_until(m, b"Stopped  ut", 1, "nested-stop")
        || !await_terminal(d.mfd, shell_fg, false, "nested-stop")
        || !d.send(b"echo outer | tr a-z A-Z", "nested-outer")
        || !d.read_until(m, b"outer", 1, "nested-outer")
        || !await_end(d, inner, "nested-inner-end")
    {
        return false;
    }
    // SAFETY: SVC wrapper on the live master.
    let has = unsafe { t_tty_get_fg(d.mfd) };
    if has != shell_fg {
        t_putstr(&format!("jc-probe: FAIL (nested-inner-end: group {} has the terminal)\n", has));
        return false;
    }
    if !d.send(b"\r", "nested-outer") || !d.read_until(m, b"OUTER", 1, "nested-outer") {
        return false;
    }
    let after = d.past(m, b"OUTER").unwrap_or(m);
    d.read_until(after, PROMPT, 1, "nested-outer-prompt")
        && await_terminal(d.mfd, shell_fg, false, "nested-outer")
        && d.send(b"fg\r", "nested-fg")
        && await_group(d.mfd, script, "nested-fg")
        && nest_ends(d, shell_fg, b"nestfour")
}

fn run() -> i64 {
    // The watchdog first: every later hang mode becomes a named FAIL. A
    // spawn failure degrades to the boot-timeout backstop (reported).
    let wd_stack = unsafe { t_burrow_attach(WATCHDOG_STACK) };
    if wd_stack < 0
        || unsafe {
            thread::spawn_raw(
                watchdog_main as *const () as u64,
                wd_stack as u64 + WATCHDOG_STACK,
                0,
                0,
            )
        }
        .is_err()
    {
        t_putstr("jc-probe: watchdog spawn failed (boot timeout is the backstop)\n");
    }

    let mfd = open_rdwr("/dev/pts/ptmx");
    if mfd < 0 {
        t_putstr("jc-probe: FAIL open(/dev/pts/ptmx)\n");
        return 2;
    }
    let mut st = [0u8; 88]; // #100: t_stat ABI is 88 bytes (kernel copies out sizeof(t_stat))
    // SAFETY: SVC wrapper; st is a valid 88-byte t_stat buffer.
    if unsafe { t_fstat(mfd, st.as_mut_ptr()) } != 0 {
        t_putstr("jc-probe: FAIL fstat(master)\n");
        return 2;
    }
    let mut q = [0u8; 8];
    q.copy_from_slice(&st[8..16]);
    let qid = u64::from_le_bytes(q);
    if qid & PTS_FLAG == 0 || (qid & 0xff) != 1 {
        t_putstr("jc-probe: FAIL ptmx qid decode\n");
        return 2;
    }
    let n = (qid >> 8) & 0xff_ffff;

    // Host a real ut on the slave (three Files, one per stdio slot).
    let slave_path = format!("/dev/pts/{}", n);
    let mut slaves = Vec::new();
    for _ in 0..3 {
        match OpenOptions::new().read(true).write(true).open(&slave_path) {
            Ok(f) => slaves.push(f),
            Err(_) => {
                t_putstr("jc-probe: FAIL open(slave)\n");
                return 2;
            }
        }
    }
    let s2 = slaves.pop().unwrap();
    let s1 = slaves.pop().unwrap();
    let s0 = slaves.pop().unwrap();
    let mut cmd = Command::new("/bin/ut");
    cmd.stdin(Stdio::File(s0));
    cmd.stdout(Stdio::File(s1));
    cmd.stderr(Stdio::File(s2));
    let child = match cmd.spawn() {
        Ok(c) => c,
        Err(_) => {
            t_putstr("jc-probe: FAIL spawn(/bin/ut)\n");
            return 2;
        }
    };
    let pid = child.pid();

    let mut d = Driver {
        mfd,
        acc: Vec::new(),
    };

    // (a) The hosted shell's first prompt = the session dance landed and the
    //     pts is in PROMPT mode (raw, -icrnl: `\r` submits).
    leg("first-prompt");
    if !d.read_until(0, PROMPT, 1, "first-prompt") {
        return 3;
    }

    // (b) A clean foreground run under jc via a pipeline. The uppercase RUNOK
    //     appears only in `tr`'s output, never in the (lowercase) editor echo.
    leg("run");
    let m = d.mark();
    if !d.send(b"echo runok | tr a-z A-Z\r", "run") || !d.read_until(m, b"RUNOK", 1, "run") {
        return 4;
    }
    // The prompt that FOLLOWS the output: the editor redraws its prompt at each
    // typed key, so one counted from before the line proves nothing.
    let after_run = d.past(m, b"RUNOK").unwrap_or(m);
    if !d.read_until(after_run, PROMPT, 1, "run-prompt") {
        return 4;
    }
    // ut leads its session, so its group is its pid (SYS_SETSID: sid = pgid =
    // pid). The pipeline held the terminal; the legs below start from ut
    // holding it again.
    let shell_fg = pid as i64;
    if !await_terminal(d.mfd, shell_fg, false, "run") {
        return 4;
    }

    // (c) A foreground job + `^Z`, sent once the job holds the terminal. The
    //     job is ended by `^C`, never by its own limit, so the stop window has
    //     no right edge and the later resumes prove RESUMPTION, never expiry.
    //     Reading to the job's first TICK drains the editor's redraws: the
    //     master's ring is 4 KiB, and a shell parked on a full one hands
    //     nothing over.
    leg("stop");
    let m = d.mark();
    if !d.send(JOB_LINE, "job")
        || !d.read_until(m, TICK, 1, "stop-running")
        || !await_handoff(d.mfd, shell_fg, "stop")
    {
        return 5;
    }
    let stop_mark = d.mark();
    if !d.send(&[0x1a], "stop") || !d.read_until(stop_mark, b"Stopped", 1, "stop") {
        return 5;
    }
    if !d.read_until(stop_mark, PROMPT, 1, "stop-prompt") {
        return 5;
    }

    // (d) `jobs` lists it Stopped.
    leg("jobs");
    let m = d.mark();
    if !d.send(b"jobs\r", "jobs") || !d.read_until(m, b"Stopped", 1, "jobs") {
        return 6;
    }
    if !d.read_until(m, PROMPT, 1, "jobs-prompt") {
        return 6;
    }

    // (e) THE RE-STOP LEG (task #19's decisive experiment): `fg` resumes the
    //     stopped job (terminal handoff + SYS_TTY_CONT; bi_fg echoes the
    //     job's command line first -- the resume-in-progress marker), then a
    //     second `^Z` must stop it AGAIN. Only a RUNNING job can stop, so the
    //     second `Stopped` report is simultaneously the resume proof and the
    //     re-stop proof. (The original sleep-1 ladder could never see this:
    //     the deadline expired while stopped, so the resumed job exited
    //     before the second ^Z -- the artifact behind the #19 report.)
    leg("restop");
    let m = d.mark();
    if !d.send(b"fg\r", "restop-fg") || !d.read_until(m, JOB_ECHO, 1, "restop-fg") {
        return 7;
    }
    // ut hands the terminal over and THEN continues the job. A `^Z` between
    // the two meets a job that is still stopped and is spent on it. A stopped
    // job writes nothing, and it can have had at most one write under way when
    // the stop was posted, so the SECOND TICK after `m` comes from a job that
    // has run on past the stop: it is running again.
    if !await_handoff(d.mfd, shell_fg, "restop") || !d.read_until(m, TICK, 2, "restop-running") {
        return 7;
    }
    let restop_mark = d.mark();
    if !d.send(&[0x1a], "restop") || !d.read_until(restop_mark, b"Stopped", 1, "restop") {
        return 7;
    }
    if !d.read_until(restop_mark, PROMPT, 1, "restop-prompt") {
        return 7;
    }

    // (f) `bg` resumes the re-stopped job in the BACKGROUND (no terminal
    //     handoff; the `&` job line is bi_bg's). The job runs on, holding no
    //     terminal read -- the prompt stays ut's.
    leg("bg");
    let m = d.mark();
    if !d.send(b"bg\r", "bg") || !d.read_until(m, b" &", 1, "bg") {
        return 8;
    }
    if !d.read_until(m, PROMPT, 1, "bg-prompt") {
        return 8;
    }

    // (g) `fg` foregrounds the now-RUNNING job (a harmless cont -- POSIX
    //     SIGCONT on a running group), then `^C` -> interrupt -> the job
    //     default-terminates (LS-5) -> fg's stop-aware wait returns Done ->
    //     a fresh prompt. Post-RESUME signal delivery through the same
    //     pts_tty_signal fan as the susp (the F4 coverage). The prompt
    //     assert is non-vacuous here: the `^C` byte is consumed by the
    //     ldisc (SignalXorByte -- never echoed), so no keystroke redraw can
    //     satisfy it -- only ut's return to the prompt loop.
    leg("int");
    let m = d.mark();
    if !d.send(b"fg\r", "int-fg") || !d.read_until(m, JOB_ECHO, 1, "int-fg") {
        return 9;
    }
    if !await_handoff(d.mfd, shell_fg, "int") {
        return 9;
    }
    let int_mark = d.mark();
    if !d.send(&[0x03], "int") || !d.read_until(int_mark, PROMPT, 1, "int-prompt") {
        return 9;
    }

    // (h) The shell owns the terminal and still runs pipelines after the whole
    //     stop / re-stop / bg / fg / int cycle (FGOK, output-only -- the
    //     non-vacuous health token).
    leg("health");
    let m = d.mark();
    if !d.send(b"echo fgok | tr a-z A-Z\r", "health") || !d.read_until(m, b"FGOK", 1, "health") {
        return 10;
    }

    // (h1) WHO READS THE TERMINAL (PTY-DESIGN 4.2). `cat` in front waits for a
    //      line; `^Z`; the line typed next is the shell's. Its only witness is
    //      uppercase: had cat taken it, the shell would run nothing and the
    //      watchdog would name this leg.
    leg("catstop");
    let m = d.mark();
    if !d.send(b"cat\r", "catstop-spawn")
        || !await_handoff(d.mfd, shell_fg, "catstop")
        || !cat_answers(&mut d, b"firstline", "catstop-first")
    {
        return 16;
    }
    // cat has answered: time for it to wait for its next line, which is the
    // reader the leg is about. Too short a time fails nothing.
    settle();
    let m2 = d.mark();
    if !d.send(&[0x1a], "catstop")
        || !d.read_until(m2, b"Stopped  cat", 1, "catstop")
        || !d.read_until(m2, PROMPT, 1, "catstop-prompt")
        || !d.send(b"echo typed | tr a-z A-Z\r", "catstop-line")
        || !d.read_until(m, b"TYPED", 1, "catstop-line")
    {
        return 16;
    }
    let after = d.past(m, b"TYPED").unwrap_or(m);
    if !d.read_until(after, PROMPT, 1, "catstop-line-prompt")
        || !await_terminal(d.mfd, shell_fg, false, "catstop-line")
        || !d.send(b"fg\r", "catstop-fg")
        || !await_handoff(d.mfd, shell_fg, "catstop-fg")
        || !cat_answers(&mut d, b"secondline", "catstop-second")
    {
        return 16;
    }

    // (h1b) The same, the stop and the line behind it in one write. cat has
    //       answered and has nothing to read, so 400 ms later it waits for a
    //       line and has no read under way; only one under way at that moment
    //       could still take what is typed behind the `^Z`.
    leg("ahead");
    settle();
    let m = d.mark();
    if !d.send(b"\x1aecho ahead | tr a-z A-Z\r", "ahead")
        || !d.read_until(m, b"Stopped  cat", 1, "ahead-stop")
        || !d.read_until(m, b"AHEAD", 1, "ahead-line")
    {
        return 17;
    }
    let after = d.past(m, b"AHEAD").unwrap_or(m);
    if !d.read_until(after, PROMPT, 1, "ahead-prompt")
        || !await_terminal(d.mfd, shell_fg, false, "ahead")
        || !d.send(b"fg\r", "ahead-fg")
        || !await_handoff(d.mfd, shell_fg, "ahead-fg")
        || !cat_answers(&mut d, b"thirdline", "ahead-third")
        || !cat_ends(&mut d, shell_fg, "ahead-end")
    {
        return 17;
    }

    // (h1c) A reader that never was in front. `wait` is what makes this exact:
    //       it ends when the job has stopped, whenever that is, and a job that
    //       went on (or read end-of-input at once) gives another status.
    leg("ttin");
    let m = d.mark();
    if !d.send(b"cat &\r", "ttin-spawn")
        || !d.read_until(m, b"[1] ", 1, "ttin-spawn")
        || !d.send(b"wait\r", "ttin-wait")
        || !d.read_until(m, b"Stopped (tty input)  cat", 1, "ttin-stop")
        || !d.send(b"wait; echo ttin-^$status | tr a-z A-Z\r", "ttin-status")
        || !d.read_until(m, b"TTIN-149", 1, "ttin-status")
    {
        return 18;
    }
    let after = d.past(m, b"TTIN-149").unwrap_or(m);
    if !d.read_until(after, PROMPT, 1, "ttin-prompt")
        || !await_terminal(d.mfd, shell_fg, false, "ttin")
        || !d.send(b"fg\r", "ttin-fg")
        || !await_handoff(d.mfd, shell_fg, "ttin-fg")
        || !cat_answers(&mut d, b"fourthline", "ttin-fourth")
        || !cat_ends(&mut d, shell_fg, "ttin-end")
    {
        return 18;
    }
    // Said once: the second `wait` found it stopped, and told nobody again.
    if d.count_since(m, b"Stopped (tty input)") != 1 {
        t_putstr("jc-probe: FAIL (the stop was not announced exactly once) at leg ttin\n");
        return 18;
    }

    // (h1d) The end of the input, read and unread.
    leg("eof");
    let m = d.mark();
    if !d.send(b"cat; echo eofwas-^$status | tr a-z A-Z\r", "eof-spawn")
        || !await_handoff(d.mfd, shell_fg, "eof")
        || !cat_answers(&mut d, b"fifthline", "eof-fifth")
    {
        return 20;
    }
    let part = d.mark();
    if !d.send(b"unfinished\x04", "eof-part")
        || !d.read_until(part, b"unfinished", 2, "eof-part")
        || !d.send(&[0x04], "eof-end")
        || !d.read_until(m, b"EOFWAS-0", 1, "eof-end")
    {
        return 20;
    }
    let after = d.past(m, b"EOFWAS-0").unwrap_or(m);
    if !d.read_until(after, PROMPT, 1, "eof-prompt")
        || !await_terminal(d.mfd, shell_fg, false, "eof")
    {
        return 20;
    }
    let m = d.mark();
    if !d.send(JOB_LINE, "eof-unread")
        || !await_handoff(d.mfd, shell_fg, "eof-unread")
        || !d.read_until(m, TICK, 1, "eof-unread")
    {
        return 20;
    }
    let m = d.mark();
    if !d.send(&[0x04, 0x03], "eof-unread-int")
        || !d.read_until(m, PROMPT, 1, "eof-unread-prompt")
        || !d.send(b"echo alive | tr a-z A-Z\r", "eof-unread-alive")
        || !d.read_until(m, b"ALIVE", 1, "eof-unread-alive")
    {
        return 20;
    }
    let after = d.past(m, b"ALIVE").unwrap_or(m);
    if !d.read_until(after, PROMPT, 1, "eof-alive-prompt")
        || !await_terminal(d.mfd, shell_fg, false, "eof-alive")
    {
        return 20;
    }

    // (h1e) A shell in a script: which group has the terminal after it.
    leg("nested");
    if !nested(&mut d, shell_fg) {
        return 19;
    }

    // (h2) A foreground job that never enters the kernel takes `^C`. Only an
    //      IRQ return can deliver the interrupt to it (ARCH 8.8.3, #964), and
    //      the kick sends its CPU one at once. SPINNING reaches us from inside
    //      the child's write, before that call's own return tail, so a `^C`
    //      sent at once could still be met there; the settle puts the child in
    //      its loop first. The prompt is non-vacuous for the reason given at (g).
    leg("spinint");
    let m = d.mark();
    if !d.send(b"debug-child spin-tty\r", "spinint-spawn")
        || !d.read_until(m, b"SPINNING", 1, "spinint-spawn")
        || !await_handoff(d.mfd, shell_fg, "spinint")
    {
        return 14;
    }
    settle();
    let spin_mark = d.mark();
    if !d.send(&[0x03], "spinint") || !d.read_until(spin_mark, PROMPT, 1, "spinint-prompt") {
        return 14;
    }

    // (h3) The same with a handler: it runs inside the spin, ends the loop,
    //      and the child writes HANDLED and exits 0. The same settle.
    leg("spinnote");
    let m = d.mark();
    if !d.send(b"debug-child spin-note\r", "spinnote-spawn")
        || !d.read_until(m, b"SPINNING", 1, "spinnote-spawn")
        || !await_handoff(d.mfd, shell_fg, "spinnote")
    {
        return 15;
    }
    settle();
    let note_mark = d.mark();
    if !d.send(&[0x03], "spinnote")
        || !d.read_until(note_mark, b"HANDLED", 1, "spinnote-handled")
        || !d.read_until(note_mark, PROMPT, 1, "spinnote-prompt")
    {
        return 15;
    }

    // (i) THE MASK-CONSTRUCTING RUNG. Every rung above -- and pty-4, and
    //     pty-susp-pouch -- exercises the POST-time stop: the pts ldisc raises
    //     tty:susp, proc_job_stop_pgrp finds a thread willing to take it, and
    //     the Proc stops inside the fan. The kernel's OTHER spelling of the
    //     same default, the EL0-return tail's NOTE_DFL_STOP arm, was reached by
    //     NOTHING -- and not because it is dead. Its precondition is a state no
    //     test constructed: the post-time decider only declines when EVERY
    //     thread masks NOTE_BIT_TTY, in which case the fan POSTS the note and
    //     the stop is owed at the next delivery point. Deleting the arm left
    //     every existing green untouched, which is the whole problem -- those
    //     tests were not wrong, they were irrelevant, and a green cannot tell
    //     the two apart.
    //
    //     susp-mask-child constructs it: mask, absorb a ^Z, unmask. The stop
    //     lands on the EL0 return from the unmask syscall itself.
    //
    //     Read the leg order as the proof it is: the ARM assertion comes first
    //     and fails LOUDLY, because everything after it is meaningless if the
    //     mask never installed -- a ^Z that stopped the child at POST time
    //     would produce a perfectly good `Stopped`, a perfectly quiet window,
    //     and a perfectly good resume, i.e. a full PASS of the wrong mechanism.
    leg("maskstop");
    let m = d.mark();
    if !d.send(b"susp-mask-child\r", "maskstop-spawn")
        || !d.read_until_unless(m, b"MASKREADY", 1, "MASKFAIL", "maskstop-spawn")
        || !await_handoff(d.mfd, shell_fg, "maskstop")
    {
        return 12;
    }
    // POSITIVE 1: the vehicle runs. (MASKREADY is printed only after the child
    // read its own mask back from the kernel, so it is also the in-child half
    // of the arm assertion -- two independent witnesses that the bit is set.)
    let pre = d.mark();
    if !d.read_until(pre, b"MTICK", 2, "maskstop-pre") {
        return 12;
    }
    // THE ARM: the child reads the queued tty:susp back from the kernel and
    // says MASKHELD, which only a running child can do once the fan has posted
    // the note. A `Stopped` first means the fan took the stop -- the deferral
    // never happened, the precondition was never built, and read_until_unless
    // says so by name instead of hanging. No clock orders the `^Z` against the
    // unmask: the child unmasks a count of its own ticks after MASKHELD,
    // however late the `^Z` came.
    let armed = d.mark();
    if !d.send(&[0x1a], "maskstop-susp")
        || !d.read_until_unless(armed, b"MASKHELD", 1, "Stopped", "maskstop-held")
        || !d.read_until_unless(armed, b"MASKOFF", 1, "Stopped", "maskstop-armed")
    {
        return 12;
    }
    // And it kept running with the note queued: its own ticks between the two
    // markers, each written after the kernel said the note was held. The
    // child writes exactly this many, so the count has no stragglers to allow
    // for.
    let held = d.past(armed, b"MASKHELD").unwrap_or(armed);
    let off = d.past(held, b"MASKOFF").unwrap_or(held);
    if occurrences(&d.acc[held..off], b"MTICK") != MASK_HOLD_TICKS {
        t_putstr("jc-probe: FAIL (masked child did not keep running) at leg maskstop-armed\n");
        return 12;
    }
    // THE CLAIM: unmasking delivers the deferred stop. Matched from `armed`,
    // not from a fresh mark: the arm leg above already proved no `Stopped`
    // exists between the ^Z and MASKOFF, so the first one in this window is
    // necessarily the tail's -- and reading from the older mark cannot lose it
    // to a 512-byte chunk that carried MASKOFF and `Stopped` together.
    // MASKDONE is the `bad` arm, and it is what makes the sabotage control
    // cheap: with the tail's stop arm deleted the child simply runs to
    // completion, and this leg then names that in about a second instead of
    // hanging out the 40 s watchdog. MASKDONE cannot legitimately precede
    // `Stopped` -- the child stops on its unmask and only reaches MASKDONE
    // after `fg`.
    if !d.read_until_unless(armed, b"Stopped", 1, "MASKDONE", "maskstop-stop")
        || !d.read_until(armed, PROMPT, 1, "maskstop-prompt")
    {
        return 12;
    }
    // STOPPED, not DEAD: `jobs` still lists it. Without this the quiet window
    // below is equally satisfied by a child that died on the unmask syscall.
    let m = d.mark();
    if !d.send(b"jobs\r", "maskstop-jobs") || !d.read_until(m, b"Stopped", 1, "maskstop-jobs") {
        return 12;
    }
    // THE NEGATIVE, bracketed at BOTH ends by uppercase output tokens.
    //
    // The obvious spelling -- send `sleep 2`, wait for the PROMPT, count -- is
    // broken, and subtly enough that it is worth naming: ut's line editor
    // redraws the prompt on every keystroke, so the PROMPT that closes the
    // window is the ECHO of the command being typed, not the one the finished
    // sleep returns to. The window would collapse to ~0 and the assertion would
    // be vacuous while looking exactly like this one. Sleeping before taking
    // the mark does not fix it either: the mark is a read offset, and unread
    // echo bytes land on the far side of it whenever they were produced.
    //
    // So both ends are `tr`-uppercased tokens, which no echo can forge, and the
    // two commands are sent back-to-back -- the second queues in the pts input
    // buffer while `sleep 2` holds the foreground, so MORE cannot appear until
    // the sleep has finished. A running child would have put its remaining
    // MTICKs inside, or have finished: MASKDONE since the `^Z` is the same
    // failure, a child that was reported stopped and ran on.
    let m = d.mark();
    if !d.send(b"echo quiet | tr a-z A-Z\r", "maskstop-quiet-open")
        || !d.read_until(m, b"QUIET", 1, "maskstop-quiet-open")
    {
        return 12;
    }
    let quiet = d.mark();
    if !d.send(b"sleep 2\r", "maskstop-quiet")
        || !d.send(b"echo more | tr a-z A-Z\r", "maskstop-quiet-close")
        || !d.read_until(quiet, b"MORE", 1, "maskstop-quiet-close")
    {
        return 12;
    }
    if d.count_since(quiet, b"MTICK") != 0 || d.count_since(armed, b"MASKDONE") != 0 {
        t_putstr("jc-probe: FAIL (a job-stopped child kept ticking) at leg maskstop-quiet\n");
        return 12;
    }
    // POSITIVE 2: `fg` resumes it and it runs to its own clean exit. The ticks
    // after the resume are what separate "was stopped" from "was killed", and
    // MASKDONE proves the child returned from the set_mask syscall the stop
    // landed on rather than being unwound out of it.
    let m = d.mark();
    if !d.send(b"fg\r", "maskstop-fg") || !d.read_until(m, b"MTICK", 2, "maskstop-fg") {
        return 12;
    }
    if !d.read_until(m, b"MASKDONE", 1, "maskstop-done") {
        return 12;
    }
    if !d.read_until(m, PROMPT, 1, "maskstop-done-prompt") {
        return 12;
    }

    // (j) `exit` unwinds the session; the master EOFs; the reap is clean.
    leg("exit");
    if !d.send(b"exit\r", "exit") || !d.read_to_eof("exit") {
        return 11;
    }
    let mut status: i32 = -1;
    // SAFETY: SVC wrapper; &mut status is a valid writable i32.
    let reaped = unsafe { t_wait_pid_for(pid, 0, &mut status as *mut i32) };
    let _ = unsafe { t_close(mfd) };
    if reaped != pid as i64 || status != 0 {
        t_putstr("jc-probe: FAIL (hosted ut exit status)\n");
        return 11;
    }

    // (k) A job-stopped child killed with a staged write is reaped, no resume.
    leg("killst");
    let r = killstop();
    if r != 0 {
        return r;
    }

    WD_DISARM.store(true, Ordering::Release);
    t_putstr(
        "jc-probe: PASS (run/stop/jobs/fg-restop/bg/fg-int/catstop/ahead/ttin/nested/spinint/spinnote/maskstop/exit/killst over a hosted ut)\n",
    );
    0
}

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    run()
}
