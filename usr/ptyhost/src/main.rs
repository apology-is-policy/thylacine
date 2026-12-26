// /bin/ptyhost -- the PTY-4 native session host (thematic candidate: `den`,
// held per PTY-DESIGN section 10).
//
// The first real consumer of the pty master side: mint a pts, host the shell
// on the slave as its fd 0/1/2 (a session, or `ut --run` for the program that
// the arguments name), and pump bytes between
// the OUTER terminal (this process's own fd 0/1 -- the console when run from
// a console `ut`, or an outer pts when nested) and the master. This is the
// mux's core mechanism -- mint / host / pump / relay is exactly what each
// tmux window does -- with one window and no UI (PTY-DESIGN section 14).
//
// The mint/seed/host core now lives in `ptyhold` (shared with the kaua-term,
// KT-1); ptyhost keeps only its RELAY policy -- the two raw byte pumps below.
//
// The composition that keeps this trivial (section 14.2): `ptyhost` is
// registered in ut's `is_raw_command`, so the OUTER shell's LS-7 dance flips
// the outer console RAW (-isig) around it and restores it after. The outer
// terminal collapses to a byte pipe -- `^C`/`^Z` arrive here as raw
// 0x03/0x1a bytes, are pumped inward, and the PTS is the one line
// discipline that cooks them into the INNER session's fg-pgrp signals. The
// host itself never touches consctl (I-27) and installs no discipline of
// its own; the hosted shell's session dance (`ut: init_pts_session`) does
// the setsid/acquire/set_fg on ITS side of the slave.
//
// Topology + teardown: the hosted shell exits -> its slave fds close
// (#68/#926 close-at-exit) -> the master read drains-then-EOFs (PTY-2d) ->
// the main pump ends -> reap + exit; process exit closes the master (the
// last-master edge -> tty:hup to any survivor in the inner session, whom
// the kernel orphan rule also covers). If instead the OUTER stdin EOFs
// (the outer session died), the input pump ends the whole host
// (`t_exit_group`) and the same master-close teardown follows.
//
// Two pump threads: the pty DATA endpoints (master + slave)
// are non-QTPOLL (reads park server-side), so the natural shape here is one
// thread per direction. The main thread runs master->fd1 (it ends
// deterministically at the child's exit); the spawned thread runs fd0->master
// and is unwound by the process-exit group cascade (#809) when the main thread
// finishes. (item 10 added a SEPARATE per-pts /dev/pts/<n>ready QTPOLL file for
// a native SLAVE poller (ut) to block on; the master + the data files stay
// non-QTPOLL, so ptyhost's blocking-pump model is unchanged.)

#![no_std]
#![no_main]

extern crate alloc;

use alloc::string::String;
use alloc::vec::Vec;
use libthyla_rs::poll::{PollEvents, PollSet, PollTimeout};
use libthyla_rs::time::{sleep, Duration};
use libthyla_rs::{
    env, eprintln, t_burrow_attach, t_close, t_exit_group, t_read, t_thread_exit, t_wait_pid_for,
    t_write, thread,
};
use ptyhold::typed::{Offer, Typed, Wait};
use ptyhold::{HoldError, Master};

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

/// How long the outer terminal may take to say its size, as in the kaua programs.
const SIZE_QUERY_TIMEOUT_MS: u32 = 150;

/// The input-pump thread's stack (a fixed read/write loop; generous).
const PUMP_STACK: u64 = 64 * 1024;

/// The input pump: OUTER stdin -> the master, byte-for-byte. Runs on its own
/// thread (`arg` = the master fd). What the master refuses is held and offered
/// again (`ptyhold::typed`), and the pump goes on listening. Ends the WHOLE host on
/// outer-stdin EOF (the outer session died -- nothing left to host for); exits just
/// itself if the master write fails (the main thread is already tearing down).
extern "C" fn pump_in(arg: u64) {
    let mfd = arg as i64;
    let mut buf = [0u8; 512];
    let mut typed = Typed::new();
    // The outer terminal may be a pts, whose data file cannot be polled.
    let ready = kaua::source::pts_ready_fd();
    let mut outer = PollSet::new();
    outer.add_raw(ready.as_ref().map_or(0, |r| r.raw()), PollEvents::READ);
    let mut ended = false;
    loop {
        let heard = match typed.wait() {
            // What was typed before the end is the program's, if it reads.
            Wait::Idle if ended => break,
            Wait::Listen(_) | Wait::Rest(_) if ended && typed.is_stuck() => break,
            Wait::Listen(ms) if !ended => {
                // An error is the read's to report.
                outer.poll(PollTimeout::Millis(ms)).map_or(true, |mut r| r.next().is_some())
            }
            Wait::Listen(ms) | Wait::Rest(ms) => {
                let _ = sleep(Duration::from_millis(u64::from(ms)));
                false
            }
            Wait::Idle => true,
        };
        if heard {
            // SAFETY: SVC wrapper over this thread's own stack buffer.
            let n = unsafe { t_read(0, buf.as_mut_ptr(), buf.len()) };
            if n <= 0 {
                ended = true;
                continue;
            }
            typed.push(&buf[..n as usize]);
        }
        // SAFETY: SVC wrapper over the bytes the callee was handed.
        match typed.offer(&mut |b| unsafe { t_write(mfd, b.as_ptr(), b.len()) }) {
            // Master unusable: the main thread owns the teardown.
            // SAFETY: `!`-returning SVC.
            Offer::Failed => unsafe { t_thread_exit() },
            Offer::Cut(n) => eprintln!("ptyhost: {} typed bytes dropped: the program does not read", n),
            Offer::Taken | Offer::Held => {}
        }
    }
    // Outer stdin ended: end the host (the group cascade unwinds the main
    // thread's parked master read; process exit closes the master).
    // SAFETY: `!`-returning SVC.
    unsafe { t_exit_group(0) }
}

fn run() -> i64 {
    // argv: `ptyhost [prog [args...]]`; default the session shell.
    let mut args = env::args();
    let _argv0 = args.next();
    let mut argv: Vec<String> = Vec::new();
    for a in args {
        match core::str::from_utf8(a) {
            Ok(s) => argv.push(String::from(s)),
            Err(_) => {
                eprintln!("ptyhost: non-utf8 argument");
                return 2;
            }
        }
    }
    let argv = libhalcyon::tag::hosted(&argv, None);

    // 0. The Beacon tier this relay declares to the program it hosts
    //    (KAUA-TERM.md R1; H-4d): the inherited word iff this host's own
    //    stdout is a terminal something renders -- the frames it relays land
    //    there -- else none. A relay renders nothing itself; declaring
    //    nothing would hand an upstream `rich` to a sink that cannot show
    //    it. Written before the spawn: the app's env is a deep copy of ours.
    let tier = ptyhold::relayed_tier();
    if !ptyhold::declare_beacon(tier) {
        eprintln!(
            "ptyhost: /env/BEACON write failed (the hosted program inherits the caller's tier)"
        );
    }

    // 1. Mint: the returned master fd IS this host's endpoint (ptyhold owns
    //    the clone-open + qid validation; its failures close the fd for us).
    let master = match Master::mint() {
        Ok(m) => m,
        Err(HoldError::Mint) => {
            eprintln!("ptyhost: open(/dev/pts/ptmx) failed");
            return 2;
        }
        Err(HoldError::Fstat) => {
            eprintln!("ptyhost: fstat(master) failed");
            return 2;
        }
        Err(HoldError::NotMaster) => {
            eprintln!("ptyhost: ptmx qid is not a pts master");
            return 2;
        }
        Err(_) => return 2,
    };
    let mfd = master.mfd;

    // 2. The pts has the size of the terminal this host runs in, since a program
    //    on a pts takes its size from there and asks nobody. 80x24 when that is not
    //    known. The outer terminal's later resizes are not followed.
    let outer = if libthyla_rs::stdout_is_terminal() {
        Some(kaua::query::terminal_size(SIZE_QUERY_TIMEOUT_MS))
    } else {
        None
    };
    let (cols, rows) = outer.as_ref().and_then(|o| o.size).unwrap_or((80, 24));
    master.seed_winsize(cols, rows);
    // What was typed before the terminal's answer is the hosted program's.
    if let Some(o) = outer.filter(|o| !o.pending.is_empty()) {
        // SAFETY: SVC wrapper over a live buffer; a fresh ring has room for it.
        let _ = unsafe { t_write(mfd, o.pending.as_ptr(), o.pending.len()) };
    }

    // 3+4. Host the program on the slave. The child runs its own session dance
    //      (ut detects fd-0-is-a-pts and does setsid/acquire/set_fg). On any
    //      failure past mint we own the master fd, so we close it.
    let child = match master.spawn_on_slave(&argv) {
        Ok(c) => c,
        Err(HoldError::OpenSlave) => {
            eprintln!("ptyhost: open(slave) failed");
            let _ = unsafe { t_close(mfd) };
            return 2;
        }
        Err(HoldError::Spawn) => {
            eprintln!("ptyhost: spawn failed");
            let _ = unsafe { t_close(mfd) };
            return 2;
        }
        Err(_) => {
            let _ = unsafe { t_close(mfd) };
            return 2;
        }
    };
    let pid = child.pid();

    // 5. The input pump (outer fd 0 -> master) on its own thread. A spawn
    //    failure degrades to output-only (the hosted program still runs and
    //    renders; it just cannot be typed at) -- reported, not fatal.
    let stack = unsafe { t_burrow_attach(PUMP_STACK) };
    if stack < 0
        || unsafe {
            thread::spawn_raw(
                pump_in as *const () as u64,
                stack as u64 + PUMP_STACK,
                mfd as u64,
                0,
            )
        }
        .is_err()
    {
        eprintln!("ptyhost: input pump spawn failed (output-only)");
    }

    // 6. The output pump (master -> outer fd 1) on THIS thread: it ends
    //    deterministically when the hosted program exits (drain-then-EOF).
    let mut buf = [0u8; 512];
    loop {
        // SAFETY: SVC wrappers over this thread's own stack buffer.
        let rn = unsafe { t_read(mfd, buf.as_mut_ptr(), buf.len()) };
        if rn <= 0 {
            break;
        }
        let mut off = 0usize;
        while off < rn as usize {
            let w = unsafe { t_write(1, buf.as_ptr().add(off), rn as usize - off) };
            if w <= 0 {
                break;
            }
            off += w as usize;
        }
    }

    // 7. Reap + propagate; process exit closes the master (tty:hup inward)
    //    and unwinds the input-pump thread (the #809 group cascade).
    let mut status: i32 = 0;
    // SAFETY: SVC wrapper; &mut status is a valid writable i32.
    let reaped = unsafe { t_wait_pid_for(pid, 0, &mut status as *mut i32) };
    let _ = unsafe { t_close(mfd) };
    if reaped == pid as i64 {
        status as i64
    } else {
        2
    }
}

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    run()
}
