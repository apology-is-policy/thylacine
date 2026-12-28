// viv-pheno-probe — the VIVARIUM V-1b gate (docs/VIVARIUM.md §5, §12.1).
//
// Proves the phenotype end to end, from the two vantages that matter:
//
//   `viv-pheno-probe native`  — spawned WITHOUT a declaration. Asserts that a
//                               Linux syscall number is NOT translated. This is
//                               the discriminator: without it every "linux" leg
//                               below could conceivably be passing for some
//                               reason other than the phenotype.
//   `viv-pheno-probe linux`   — running inside a vivarium whose manifest
//                               declares `org.thylacine.phenotype: linux`.
//                               Issues ONLY Linux aarch64 numbers, and moves
//                               real bytes through them.
//   `viv-pheno-probe linux-offline` — the same without the legs that need a
//                               socket, in a vivarium that is granted no /net.
//
// WHY THIS BINARY TALKS IN RAW `svc` AND EXITS BY HAND. A PHENO_LINUX Proc has
// no native ABI left: every libthyla-rs call would be fed to the translation
// table, and the ones that are not Linux rows come back -ENOSYS. That includes
// the runtime's own exit -- `_start` ends with `mov x8, #0` (T_SYS_EXITS), and
// Linux 0 is `io_setup`, which is not a row, so returning from rs_main in linux
// mode would park forever in _start's defensive `wfe` loop. So the linux path
// allocates nothing, calls nothing, prints nothing, and terminates through
// Linux `exit_group` (94) itself. That constraint is not an inconvenience to
// work around -- it IS the property under test: a Linux binary is a Linux
// binary all the way down, including how it dies.
//
// REPORTING GOES THROUGH A FILE, and the reason is a finding worth stating: a
// PHENO_LINUX Proc has no native SYS_PUTS and no endowed fds, so the exit
// status looks like the only channel back -- but Thylacine's exit status is
// BOOLEAN at v1.0 (sys_exits_handler / sys_exit_group_handler both collapse any
// nonzero to exits("fail") -> 1; task #91). Per-leg exit codes would all arrive
// as 1, which is worse than useless: it names the wrong leg. So the verdict is
// WRITTEN INTO the bundle's `pheno-scratch` file through Linux write(64), and
// joey reads it back from OUTSIDE the container. That makes the report channel
// reliable AND turns the write path's proof from "the probe read its own write"
// into "a different Proc, in a different territory, read the bytes" -- the
// stronger claim. joey stamps the file with a sentinel BEFORE the run, so a
// stale marker from a previous boot cannot pass the gate.

#![no_std]
#![no_main]

// The libthyla-rs convention (every native Rust binary names the allocator,
// because the lib links `alloc` at its root). Declared for the LINK, not for
// use: the linux path below allocates nothing, and must not -- ThylaAlloc's
// first allocation calls SYS_BURROW_ATTACH_LAZY, which is not a Linux row, so
// under PHENO_LINUX it would come back -ENOSYS and the heap would fail to
// initialise. The native path may allocate freely and doesn't need to.
#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

use core::arch::asm;
use core::sync::atomic::{AtomicU32, AtomicU64, Ordering};
use libthyla_rs::fs::File;
use libthyla_rs::{env, t_execve, t_handle_dup_to, t_putstr};

// ---------------------------------------------------------------------------
// Raw Linux aarch64 syscalls. Six argument registers, x8 = number.
// ---------------------------------------------------------------------------

#[inline(always)]
unsafe fn svc3(nr: u64, a0: u64, a1: u64, a2: u64) -> i64 {
    let mut x0: i64 = a0 as i64;
    asm!(
        "svc #0",
        inlateout("x0") x0,
        in("x1") a1,
        in("x2") a2,
        in("x8") nr,
        options(nostack)
    );
    x0
}

#[inline(always)]
unsafe fn svc4(nr: u64, a0: u64, a1: u64, a2: u64, a3: u64) -> i64 {
    let mut x0: i64 = a0 as i64;
    asm!(
        "svc #0",
        inlateout("x0") x0,
        in("x1") a1,
        in("x2") a2,
        in("x3") a3,
        in("x8") nr,
        options(nostack)
    );
    x0
}

/// Six arguments -- `mmap` is the only caller, and it needs all of them.
#[inline(always)]
#[allow(clippy::too_many_arguments)]
unsafe fn svc6(nr: u64, a0: u64, a1: u64, a2: u64, a3: u64, a4: u64, a5: u64) -> i64 {
    let mut x0: i64 = a0 as i64;
    asm!(
        "svc #0",
        inlateout("x0") x0,
        in("x1") a1,
        in("x2") a2,
        in("x3") a3,
        in("x4") a4,
        in("x5") a5,
        in("x8") nr,
        options(nostack)
    );
    x0
}

// Linux aarch64 numbers under test (the kernel/vivarium.c table's own set).
const NR_OPENAT: u64 = 56;
const NR_CLOSE: u64 = 57;
const NR_LSEEK: u64 = 62;
const NR_READ: u64 = 63;
const NR_WRITE: u64 = 64;
const NR_NEWFSTATAT: u64 = 79;
const NR_FSTAT: u64 = 80;
// The socket family (V-5). aarch64 has no socketcall; each is its own number.
const NR_SOCKET: u64 = 198;
const NR_BIND: u64 = 200;
const NR_LISTEN: u64 = 201;
const NR_ACCEPT: u64 = 202;
const NR_CONNECT: u64 = 203;
const NR_ACCEPT4: u64 = 242;
// Readiness (V-5c). aarch64 has no plain poll(2)/select(2), so ppoll IS poll --
// and 73 collides with the NATIVE SYS_GETUID, which is safe only because a
// PHENO_LINUX Proc can never reach a native number (kernel/vivarium.h).
const NR_PPOLL: u64 = 73;
const NR_PSELECT6: u64 = 72;
// Process creation (LINEAGE L-3d). The flag bits are musl's
// `include/sched.h`, read from the tree; SIGCHLD is the exit signal in the LOW
// BYTE, from `arch/aarch64/bits/signal.h`.
const NR_CLONE: u64 = 220;
const NR_EXECVE: u64 = 221;
const NR_CHDIR: u64 = 49;
// Reaping (LINEAGE L-6b). The option bits are musl's `include/sys/wait.h`;
// WEXITED is carried because it is the COLLISION (Linux 4 == Thylacine's
// WAIT_CONTINUED), not because a correct caller sends it to wait4.
const NR_WAIT4: u64 = 260;
const WNOHANG: u64 = 1;
const WEXITED: u64 = 4;
const CLONE_VM: u64 = 0x00000100;
const CLONE_VFORK: u64 = 0x00004000;
const CLONE_FILES: u64 = 0x00000400;
const CLONE_THREAD: u64 = 0x00010000;
const CLONE_SETTLS: u64 = 0x00080000;
const SIGCHLD: u64 = 17;
const AF_INET: u64 = 2;
const AF_INET6: u64 = 10;
const SOCK_STREAM: u64 = 1;
const SOCK_DGRAM: u64 = 2;
const SOCK_NONBLOCK: u64 = 0o4000;
const SOCK_SEQPACKET: u64 = 5;
// POSIX errno values a Linux libc compares against (musl generic bits/errno.h).
const ENOSYS: i64 = 38;
const ENOTSOCK: i64 = 88;
const EBADF: i64 = 9;
const EPROTONOSUPPORT: i64 = 93;
const EOPNOTSUPP: i64 = 95;
const EAFNOSUPPORT: i64 = 97;
const EISCONN: i64 = 106;
const NR_EXIT_GROUP: u64 = 94;
const NR_BRK: u64 = 214;
const NR_GETPID: u64 = 172;
const NR_MUNMAP: u64 = 215;
const NR_MMAP: u64 = 222;
const NR_MPROTECT: u64 = 226;
const NR_MADVISE: u64 = 233;
const NR_RT_SIGACTION: u64 = 134;
const NR_RT_SIGRETURN: u64 = 139;
const NR_RT_SIGPROCMASK: u64 = 135;

// The time family. Their translators (kernel/vivarium.c) are what a libc's
// timeout path needs; a native Proc issuing these same numbers gets -1 (they are
// above the native ceiling), which is what run_native's brk discriminator proves.
const NR_CLOCK_GETTIME: u64 = 113;
const NR_GETTIMEOFDAY: u64 = 169;
const CLOCK_REALTIME: u64 = 0;
const CLOCK_MONOTONIC: u64 = 1;
const CLOCK_PROCESS_CPUTIME_ID: u64 = 2;   // no Thylacine clock -> EINVAL leg
// A wall clock seeded from the RTC is past this (2023-11-14); a 1970 epoch (the
// ENOSYS-with-no-write failure mode) is far below it. The threshold IS the leg.
const WALL_CLOCK_FLOOR_SEC: u64 = 1_700_000_000;

/// Whether `[seconds, rest]`, `rest` of them to a second, is the wall clock: a date, or on a machine without a
/// clock chip the time since the start (ARCH 22.6), which lies between two readings of MONOTONIC around it.
fn is_wall_clock(at: [u64; 2], rest: u64, before: [u64; 2], after: [u64; 2]) -> bool {
    // The readings around it are in nanoseconds, and are cut off as it was.
    let cut = |m: [u64; 2]| [m[0], m[1] / (1_000_000_000 / rest)];
    at[1] < rest && (at[0] >= WALL_CLOCK_FLOOR_SEC || (at != [0, 0] && cut(before) <= at && at <= cut(after)))
}

fn monotonic_now() -> [u64; 2] {
    let mut m = [0u64; 2];
    let _ = unsafe { svc3(NR_CLOCK_GETTIME, CLOCK_MONOTONIC, m.as_mut_ptr() as u64, 0) };
    m
}

// ---------------------------------------------------------------------------
// The V-6c signal handler, its trampoline, and the evidence it leaves behind.
//
// WHY THE RESTORER IS OURS. vivarium_sigaction_decide REQUIRES SA_RESTORER for
// a real handler: Thylacine will not synthesise a sigreturn trampoline, because
// the only place to put one is the vDSO page and that page is deliberately
// RO+XN. So the guest supplies it -- which is exactly what musl does, and this
// is the same two instructions musl's __restore_rt compiles to.
//
// NO FP/SIMD ANYWHERE IN HERE. Note delivery does not save Q0-Q31 (task #96),
// so a handler that touched them would corrupt the interrupted computation.
// Integer stores into statics only.
// ---------------------------------------------------------------------------

core::arch::global_asm!(
    ".globl viv_restore_rt",
    ".type viv_restore_rt, @function",
    "viv_restore_rt:",
    "    mov x8, #139",          // __NR_rt_sigreturn
    "    svc #0",
    "    brk #0",                // unreachable: sigreturn does not return
);

extern "C" {
    fn viv_restore_rt();
}

// The frame offsets the handler reads, from the ucontext base (x2).
//   uc_mcontext        @ 176
//   ... .pc            @ 176 + 264
//   ... .__reserved[0] @ 176 + 288   (the _aarch64_ctx terminator)
const UC_MCONTEXT: usize = 176;
const MC_PC: usize = 264;
const MC_RESERVED: usize = 288;

static mut SIG_FIRED: u64 = 0;
static mut SIG_SIGNO: u64 = 0;
static mut SIG_INFO_VA: u64 = 0;
static mut SIG_UC_VA: u64 = 0;
static mut SIG_SI_SIGNO: u32 = 0;
static mut SIG_UC_PC: u64 = 0;
static mut SIG_UC_END_MAGIC: u32 = 0xFFFF_FFFF;

/// The COW-privacy witness (LINEAGE L-6b). A forked child writes it; the
/// parent checks its OWN copy is untouched after reaping. Written and read
/// VOLATILE so neither store can be elided as dead -- the child never reads it
/// back and never returns, which is exactly the shape an optimiser is entitled
/// to delete.
static mut COW_WITNESS: u64 = 0x1111_1111;
// A page of this binary's own data segment: mapped, and BELOW the burrow window
// (L23s / L23t -- a release the phenotype may not perform is declined, not
// misreported as a hole, and the page keeps its bytes).
#[repr(C, align(4096))]
struct Page([u8; 4096]);
static mut BELOW_WINDOW_PAGE: Page = Page([0; 4096]);

extern "C" fn viv_sig_handler(signo: i32, info: *const u8, uc: *const u8) {
    unsafe {
        SIG_FIRED += 1;
        SIG_SIGNO = signo as u64;
        SIG_INFO_VA = info as u64;
        SIG_UC_VA = uc as u64;
        if !info.is_null() {
            SIG_SI_SIGNO = core::ptr::read_unaligned(info as *const u32);
        }
        if !uc.is_null() {
            SIG_UC_PC = core::ptr::read_unaligned(
                uc.add(UC_MCONTEXT + MC_PC) as *const u64);
            SIG_UC_END_MAGIC = core::ptr::read_unaligned(
                uc.add(UC_MCONTEXT + MC_RESERVED) as *const u32);
        }
        // Task #96: be a handler that touches FP/SIMD, which is what ordinary
        // compiled C does the moment it uses a float or an autovectorised
        // memcpy. Explicit asm so the clobber is guaranteed -- a handler that
        // happened not to touch V registers would let the L40 check below pass
        // on a kernel with no FP save at all. (Legs L254-L256 -- the true END of
        // the marker space, past L253. Numbered out of order because L39-L41 were
        // already taken just below and renumbering 100+ positional markers would
        // be a far larger change. They were briefly L155-L157, which COLLIDED
        // with the L-3d clone block's own L155-L157 -- a boot failure printing
        // "L156" could then have meant either the FP-save leg or the fork leg;
        // moved to L254-L256 so every fail-marker names exactly one leg.)
        core::arch::asm!(
            "movi v0.16b,  #0x11", "movi v1.16b,  #0x11",
            "movi v2.16b,  #0x11", "movi v3.16b,  #0x11",
            "movi v4.16b,  #0x11", "movi v5.16b,  #0x11",
            "movi v6.16b,  #0x11", "movi v7.16b,  #0x11",
            "movi v8.16b,  #0x11", "movi v9.16b,  #0x11",
            "movi v10.16b, #0x11", "movi v11.16b, #0x11",
            "movi v12.16b, #0x11", "movi v13.16b, #0x11",
            "movi v14.16b, #0x11", "movi v15.16b, #0x11",
            "movi v16.16b, #0x11", "movi v17.16b, #0x11",
            "movi v18.16b, #0x11", "movi v19.16b, #0x11",
            "movi v20.16b, #0x11", "movi v21.16b, #0x11",
            "movi v22.16b, #0x11", "movi v23.16b, #0x11",
            "movi v24.16b, #0x11", "movi v25.16b, #0x11",
            "movi v26.16b, #0x11", "movi v27.16b, #0x11",
            "movi v28.16b, #0x11", "movi v29.16b, #0x11",
            "movi v30.16b, #0x11", "movi v31.16b, #0x11",
            out("v0") _,  out("v1") _,  out("v2") _,  out("v3") _,
            out("v4") _,  out("v5") _,  out("v6") _,  out("v7") _,
            out("v8") _,  out("v9") _,  out("v10") _, out("v11") _,
            out("v12") _, out("v13") _, out("v14") _, out("v15") _,
            out("v16") _, out("v17") _, out("v18") _, out("v19") _,
            out("v20") _, out("v21") _, out("v22") _, out("v23") _,
            out("v24") _, out("v25") _, out("v26") _, out("v27") _,
            out("v28") _, out("v29") _, out("v30") _, out("v31") _,
            options(nostack),
        );
    }
}

/// The note-wait legs (L352-L358): what a handler read of its own mask and of its
/// frame's. uc_sigmask sits at offset 40 of the frame's ucontext.
static mut NW_RUNS: u64 = 0;
static mut NW_MASK_IN: u64 = 0;
static mut NW_UC_MASK: u64 = 0;

extern "C" fn viv_nw_handler(_signo: i32, _info: *const u8, uc: *const u8) {
    unsafe {
        let mut cur = 0u64;
        let _ = svc4(NR_RT_SIGPROCMASK, 0, 0, &mut cur as *mut u64 as u64, 8);
        core::ptr::write_volatile(&raw mut NW_MASK_IN, cur);
        if !uc.is_null() {
            core::ptr::write_volatile(&raw mut NW_UC_MASK,
                core::ptr::read_unaligned(uc.add(40) as *const u64));
        }
        let runs = core::ptr::read_volatile(&raw const NW_RUNS);
        core::ptr::write_volatile(&raw mut NW_RUNS, runs + 1);
    }
}
fn nw_runs() -> u64 { unsafe { core::ptr::read_volatile(&raw const NW_RUNS) } }

/// The fork-in-handler leg (L233-L236; the d3a11c8e round's F1): a handler
/// that fork()s and RETURNS, in both processes. The child's return goes through
/// the restorer -> rt_sigreturn -> the kernel's per-Thread save block, so it
/// only works if that block crossed the fork; a child whose kernel says "not in
/// a handler" gets -1 and runs on into the restorer's `brk #0`. The child marks
/// its own (COW-private) copy of FIH_AM_CHILD so the code after the interrupted
/// write can tell the two processes apart.
static mut FIH_CHILD: i64 = 0;
static mut FIH_AM_CHILD: u64 = 0;

extern "C" fn viv_fork_in_handler(_signo: i32, _info: *const u8, _uc: *const u8) {
    unsafe {
        let pid = svc6(NR_CLONE, SIGCHLD, 0, 0, 0, 0, 0);
        if pid == 0 {
            core::ptr::write_volatile(&raw mut FIH_AM_CHILD, 1);
        } else {
            core::ptr::write_volatile(&raw mut FIH_CHILD, pid);
        }
    }
}
fn fork_handler_addr() -> u64 { viv_fork_in_handler as *const () as usize as u64 }
fn fih_child() -> i64 { unsafe { core::ptr::read_volatile(&raw const FIH_CHILD) } }
fn fih_am_child() -> u64 { unsafe { core::ptr::read_volatile(&raw const FIH_AM_CHILD) } }

/// The handler-time MASK legs (L237-L244). Linux `signal_delivered`: while a
/// handler runs the blocked set is mask | sa_mask | sig (sig omitted under
/// SA_NODEFER), and rt_sigreturn puts the pre-handler mask back, undoing any
/// rt_sigprocmask the handler itself did. This handler READS the mask it runs
/// under (into MH_MASK_IN, before it changes anything), then BLOCKS SIGWINCH --
/// the change the sigreturn must undo -- and, by mode, forks or execs from
/// inside the handler so the mask a handler PASSES ON is witnessed too.
/// SIGWINCH/SIGINT/SIGCHLD/SIGPIPE are used because each maps to a note bit;
/// a signal with no note (SIGALRM) reads back clear no matter what.
static mut MH_MODE: u64 = 0;       // 0 = plain, 1 = fork inside, 2 = exec inside
static mut MH_RUNS: u64 = 0;
static mut MH_MASK_IN: u64 = 0;
static mut MH_CHILD: i64 = 0;
static mut MH_AM_CHILD: u64 = 0;

extern "C" fn viv_mask_handler(_signo: i32, _info: *const u8, _uc: *const u8) {
    unsafe {
        MH_RUNS += 1;
        let mut cur: u64 = 0;
        // rt_sigprocmask(SIG_BLOCK=0, NULL, &cur): query only.
        let _ = svc4(NR_RT_SIGPROCMASK, 0, 0, &mut cur as *mut u64 as u64, 8);
        core::ptr::write_volatile(&raw mut MH_MASK_IN, cur);
        let winch: u64 = 1u64 << (28 - 1);            // SIGWINCH
        let _ = svc4(NR_RT_SIGPROCMASK, 0, &winch as *const u64 as u64, 0, 8);
        match core::ptr::read_volatile(&raw const MH_MODE) {
            1 => {
                let pid = svc6(NR_CLONE, SIGCHLD, 0, 0, 0, 0, 0);
                if pid == 0 {
                    core::ptr::write_volatile(&raw mut MH_AM_CHILD, 1);
                } else {
                    core::ptr::write_volatile(&raw mut MH_CHILD, pid);
                }
            }
            2 => {
                let selfp = b"/bin/viv-pheno-probe\0";
                let c0 = b"viv-pheno-probe\0";
                let c1 = b"maskexec-child\0";
                let cargv: [u64; 3] = [c0.as_ptr() as u64, c1.as_ptr() as u64, 0];
                let _ = svc3(NR_EXECVE, selfp.as_ptr() as u64, cargv.as_ptr() as u64, 0);
                // only reachable if the exec FAILED: the caller exits 1
            }
            _ => {}
        }
    }
}
fn mask_handler_addr() -> u64 { viv_mask_handler as *const () as usize as u64 }
fn mh_set_mode(m: u64) { unsafe { core::ptr::write_volatile(&raw mut MH_MODE, m) } }
fn mh_runs() -> u64 { unsafe { core::ptr::read_volatile(&raw const MH_RUNS) } }
fn mh_mask_in() -> u64 { unsafe { core::ptr::read_volatile(&raw const MH_MASK_IN) } }
fn mh_child() -> i64 { unsafe { core::ptr::read_volatile(&raw const MH_CHILD) } }
fn mh_am_child() -> u64 { unsafe { core::ptr::read_volatile(&raw const MH_AM_CHILD) } }

// ---------------------------------------------------------------------------
// bug-2 (VIVARIUM.md 6.23): the deterministic handler-escape driver (L245-L248).
// ---------------------------------------------------------------------------
//
// A PHENO_LINUX handler that leaves via siglongjmp -- a jump back to a
// sigsetjmp point in the main loop, never reaching rt_sigreturn -- leaves the
// kernel's per-Thread `in_handler` latch set, since notes_noted_restore is its
// only clear. The N-3 re-entrancy guard then refuses EVERY future caught-note
// delivery and the process goes signal-deaf. The bug-2 fix clears the stuck
// latch once it observes the handler has demonstrably unwound above its frame
// (sp >= note_saved_sp_el0) at the next EL0 transition.
//
// r5f9-ash.exp (busybox ash ^C) is a REGRESSION NET, not a control: it passes
// 6/6 on a kernel WITHOUT the fix, because ash reprompts and never takes a
// SECOND caught signal while the latch is stuck. This leg is the missing
// fails-without-fix control -- it forces a second signal across the escape and
// asserts the handler fires TWICE. Without the fix the second SIGPIPE is
// N-3-refused and the handler fires only ONCE (L248 red). It exercises both
// clears jointly (the EL0-entry clear on the unblock does the work here; the
// EL0-return copy is idempotent behind it).
//
// setjmp/longjmp are hand-rolled: there is no libc here, and this is exactly
// the pair a no_std guest would carry. The jmp_buf saves x19-x30, sp, and the
// callee-saved d8-d15 -- a correct primitive, so nothing the compiler parks in
// a callee-saved register across the escape is silently lost. The classic
// returns-twice hazard does not bite: longjmp restores every callee-saved
// register AND sp to the setjmp snapshot (exactly what the caller assumes is
// preserved across the call), and nothing in run_linux's frame is mutated
// between the setjmp return and the synchronous escape.
static mut ESC_JMP: [u64; 22] = [0; 22];
static mut ESC_FIRED: u64 = 0;
static mut ESC_PHASE: u64 = 0; // 0 = escape on next delivery, 1 = count it

core::arch::global_asm!(
    ".globl esc_setjmp",
    ".type  esc_setjmp, @function",
    "esc_setjmp:",
    "    bti     c",
    "    stp     x19, x20, [x0, #0]",
    "    stp     x21, x22, [x0, #16]",
    "    stp     x23, x24, [x0, #32]",
    "    stp     x25, x26, [x0, #48]",
    "    stp     x27, x28, [x0, #64]",
    "    stp     x29, x30, [x0, #80]",
    "    mov     x1, sp",
    "    str     x1, [x0, #96]",
    "    stp     d8,  d9,  [x0, #104]",
    "    stp     d10, d11, [x0, #120]",
    "    stp     d12, d13, [x0, #136]",
    "    stp     d14, d15, [x0, #152]",
    "    mov     x0, #0",
    "    ret",
    ".size esc_setjmp, .-esc_setjmp",
);

core::arch::global_asm!(
    ".globl esc_longjmp",
    ".type  esc_longjmp, @function",
    "esc_longjmp:",
    "    bti     c",
    "    ldp     x19, x20, [x0, #0]",
    "    ldp     x21, x22, [x0, #16]",
    "    ldp     x23, x24, [x0, #32]",
    "    ldp     x25, x26, [x0, #48]",
    "    ldp     x27, x28, [x0, #64]",
    "    ldp     x29, x30, [x0, #80]",
    "    ldr     x2, [x0, #96]",
    "    mov     sp, x2",
    "    ldp     d8,  d9,  [x0, #104]",
    "    ldp     d10, d11, [x0, #120]",
    "    ldp     d12, d13, [x0, #136]",
    "    ldp     d14, d15, [x0, #152]",
    "    cmp     x1, #0",
    "    csinc   x0, x1, xzr, ne", // return val, or 1 when val == 0
    "    ret",
    ".size esc_longjmp, .-esc_longjmp",
);

extern "C" {
    fn esc_setjmp(buf: *mut u64) -> u64;
    fn esc_longjmp(buf: *mut u64, val: u64) -> !;
}

/// The escape handler: on its FIRST delivery it longjmps back to the main loop
/// (the siglongjmp escape -- rt_sigreturn is never reached, so the kernel latch
/// stays set); on any later delivery it just counts and returns normally, so the
/// SECOND delivery -- the one the fix must let through -- unwinds through the
/// restorer and rt_sigreturn as an ordinary handler would.
extern "C" fn viv_escape_handler(_signo: i32, _info: *const u8, _uc: *const u8) {
    unsafe {
        ESC_FIRED += 1;
        if core::ptr::read_volatile(&raw const ESC_PHASE) == 0 {
            core::ptr::write_volatile(&raw mut ESC_PHASE, 1);
            esc_longjmp(&raw mut ESC_JMP as *mut u64, 1); // never returns here
        }
        // phase 1: count only; fall off the end -> restorer -> rt_sigreturn.
    }
}
fn esc_handler_addr() -> u64 { viv_escape_handler as *const () as usize as u64 }
fn esc_fired() -> u64 { unsafe { core::ptr::read_volatile(&raw const ESC_FIRED) } }
fn esc_phase() -> u64 { unsafe { core::ptr::read_volatile(&raw const ESC_PHASE) } }

// L329-L330: a fault taken while a terminate-default note is pending. A write
// to a pipe nobody reads, with SIGPIPE at SIG_DFL, posts `pipe` to this process
// and arms the kernel's terminate latch; the handler below then faults on a
// NULL load -- inside a running handler, where the EL0-return tail defers every
// note but kill. The fd is the reader-less write end the subject made.
static LATCH_PIPE_FD: AtomicU64 = AtomicU64::new(0);
static LATCH_BYTE: u8 = b'x';
extern "C" fn viv_latch_fault_handler(_signo: i32, _info: *const u8, _uc: *const u8) {
    unsafe {
        let fd = LATCH_PIPE_FD.load(Ordering::SeqCst);
        let _ = svc3(NR_WRITE, fd, &LATCH_BYTE as *const u8 as u64, 1);
        asm!("mov {t}, #0", "ldr {t}, [{t}]", t = out(reg) _, options(nostack));
    }
}
fn latch_fault_handler_addr() -> u64 { viv_latch_fault_handler as *const () as usize as u64 }

// L330's half: the same write and fault with SP_EL0 = 8, below what the tail
// needs for a note frame, so it defers every note but kill there too.
// x0 = the reader-less fd, x1 = a byte to write. The exit_group(0) runs only
// if the fault came back.
core::arch::global_asm!(
    ".globl viv_latch_fault_bad_sp",
    ".type viv_latch_fault_bad_sp, @function",
    "viv_latch_fault_bad_sp:",
    "    bti     c",
    "    mov     x9, #8",
    "    mov     sp, x9",
    "    mov     x2, #1",
    "    mov     x8, #64",              // write(fd, buf, 1): EPIPE + the pipe note
    "    svc     #0",
    "    mov     x9, #0",
    "    ldr     x9, [x9]",
    "    mov     x0, #0",
    "    mov     x8, #94",              // exit_group(0)
    "    svc     #0",
    "1:  b       1b",
    ".size viv_latch_fault_bad_sp, .-viv_latch_fault_bad_sp",
);

extern "C" {
    fn viv_latch_fault_bad_sp(fd: u64, buf: u64) -> !;
}

// Task #96 sentinel buffers for the phenotype-path FP check (L39-L41).
static mut FP_SENT: [u8; 512] = [0; 512];
static mut FP_SEEN: [u8; 512] = [0; 512];

fn handler_addr() -> u64 { viv_sig_handler as *const () as usize as u64 }
fn restorer_addr() -> u64 { viv_restore_rt as *const () as usize as u64 }
fn sig_fired() -> u64 { unsafe { core::ptr::read_volatile(&raw const SIG_FIRED) } }
fn sig_signo() -> u64 { unsafe { core::ptr::read_volatile(&raw const SIG_SIGNO) } }
fn sig_info_va() -> u64 { unsafe { core::ptr::read_volatile(&raw const SIG_INFO_VA) } }
fn sig_uc_va() -> u64 { unsafe { core::ptr::read_volatile(&raw const SIG_UC_VA) } }
fn sig_si_signo() -> u32 { unsafe { core::ptr::read_volatile(&raw const SIG_SI_SIGNO) } }
fn sig_uc_pc() -> u64 { unsafe { core::ptr::read_volatile(&raw const SIG_UC_PC) } }
fn sig_uc_end_magic() -> u32 {
    unsafe { core::ptr::read_volatile(&raw const SIG_UC_END_MAGIC) }
}

// V-2d. Values from third_party/musl (generic include/sys/mman.h plus the two
// aarch64 additions in arch/aarch64/bits/mman.h) -- the same source the kernel
// table read, so a drift between the two shows up here as a failed leg.
const PROT_NONE: u64 = 0;
const PROT_READ: u64 = 1;
const PROT_WRITE: u64 = 2;
const PROT_EXEC: u64 = 4;
const MAP_SHARED: u64 = 0x01;
const MAP_PRIVATE: u64 = 0x02;
const MAP_SHARED_VALIDATE: u64 = 0x03;
const MAP_FIXED: u64 = 0x10;
const MAP_ANON: u64 = 0x20;
const MADV_WILLNEED: u64 = 3;
const MADV_DONTNEED: u64 = 4;
const MADV_FREE: u64 = 8;
const MADV_DONTFORK: u64 = 10;
const MADV_POPULATE_WRITE: u64 = 23;

const AT_FDCWD: u64 = (-100i64) as u64;
const AT_SYMLINK_NOFOLLOW: u64 = 0x100;
const O_RDONLY: u64 = 0;
const O_WRONLY: u64 = 1;
const SEEK_SET: u64 = 0;

// The translated-mode answer for a number with no Thylacine counterpart, and
// (until V-3's supervisor exists) for a forwarded one too: -ENOSYS. Natively
// an unassigned number answers -ENOSYS as well (syscall_dispatch's
// `default:`), so leg 1 measures a number the table answers with a value.
const NEG_ENOSYS: i64 = -38;

// V-2d: the T2 shells reproduce Linux's ARGUMENT errors exactly rather than
// collapsing them into a decline, so EINVAL is a distinct expected answer.
const NEG_EINVAL: i64 = -22;
const NEG_ENOMEM: i64 = -12;
const NEG_EACCES: i64 = -13;

// LINEAGE L-6a: execve's failing shapes. ENOENT is the positive statement that
// the argv walk got as far as the resolve; EFAULT is the fault-close.
const NEG_ENOENT: i64 = -2;
const NEG_ENOTDIR: i64 = -20;
const NEG_EFAULT: i64 = -14;
const NEG_ECHILD: i64 = -10;

// #151: close-on-exec. EBADF is the whole assertion on the far side of an
// exec -- a descriptor the sweep closed must be GONE, not merely flagged.
const NEG_EBADF: i64 = -9;

// #218: the MNOEXEC refusal. WEAK ON ITS OWN and deliberately paired with a
// control below -- -1 is also syscall_dispatch's generic sentinel, so "== -1"
// alone is satisfied by almost any breakage. It is the CONTROL leg (the same
// fd mapping fine without PROT_EXEC) that makes this number mean "the exec
// gate refused" rather than "something went wrong".
//
// Why -1 is nevertheless the RIGHT number here, despite errno.h's standing
// "DO NOT RETURN -T_E_PERM FROM A SYSCALL HANDLER": that warning is about the
// pouch boundary line, where __syscall_ret reads a flat -1 as its generic
// sentinel and reports EIO. sys_mmap_file_for_proc has exactly one caller --
// the vivarium dispatch -- so this value only ever reaches a PHENO_LINUX
// guest, for whom -1 IS -EPERM by Linux's own numbering. The exec-side MNOEXEC
// site does not return an errno at all (it fails resolution, yielding NULL).
const NEG_EPERM: i64 = -1;
const NR_FCNTL: u64 = 25;
const F_DUPFD: u64 = 0;
const F_GETFD: u64 = 1;
const F_SETFD: u64 = 2;
const FD_CLOEXEC: u64 = 1;
const F_DUPFD_CLOEXEC: u64 = 1030;

// #157: dup3. aarch64 has NO dup2 number, so musl's dup2() compiles into this
// call with flags 0 -- there is no second way for a shell to redirect an fd.
const NR_DUP3: u64 = 24;

// #155: pipe2. On aarch64 this is the ONLY pipe number -- the generic syscall
// table has no legacy `pipe`, which is why musl's pipe() is this call with
// flags 0.
const NR_PIPE2: u64 = 59;
const O_CLOEXEC: u64 = 0o2000000;
const O_NONBLOCK: u64 = 0o4000;

// A user VA inside the uaccess band (< 2^47) that no Proc maps: the stack tops
// out at 2 GiB and the vDSO sits at 3 GiB, so 64 TiB is unmapped by a wide
// margin. It has to be BOTH -- in-band so the range check passes, unmapped so
// the store is what fails -- because the only path to pipe2's cleanup arm is a
// copy-out that faults AFTER the descriptors exist.
const UNMAPPED_USER_VA: u64 = 0x0000_4000_0000_0000;

// The Linux aarch64 `struct stat` (128 bytes; kernel/include/thylacine/
// vivarium.h `struct viv_linux_stat` is the kernel's copy of this layout).
// Only the fields the legs read are named; the rest is padding by offset.
#[repr(C)]
#[derive(Clone, Copy)]
struct LinuxStat {
    st_dev: u64,
    st_ino: u64,
    st_mode: u32,
    st_nlink: u32,
    st_uid: u32,
    st_gid: u32,
    st_rdev: u64,
    _pad1: u64,
    st_size: i64,
    st_blksize: i32,
    _pad2: i32,
    st_blocks: i64,
    st_atime_sec: i64,
    st_atime_nsec: u64,
    st_mtime_sec: i64,
    st_mtime_nsec: u64,
    st_ctime_sec: i64,
    st_ctime_nsec: u64,
    _unused4: u32,
    _unused5: u32,
}
const _: () = assert!(core::mem::size_of::<LinuxStat>() == 128);

const S_IFMT: u32 = 0o170000;
const S_IFREG: u32 = 0o100000;

// Paths, NUL-terminated because Linux passes a pointer and lets the kernel
// find the end -- which is the whole reason `openat` is a Tier-2 translator
// (SYS_OPEN wants an explicit length, so the kernel must measure).
const SELF_PATH: &[u8] = b"/bin/viv-pheno-probe\0";
const SCRATCH_PATH: &[u8] = b"/pheno-scratch\0";
// The pass marker joey reads back from OUTSIDE the container.
const PASS_MARK: &[u8] = b"OK\n";

#[inline(always)]
unsafe fn linux_exit(code: i64) -> ! {
    asm!(
        "svc #0",
        in("x0") code,
        in("x8") NR_EXIT_GROUP,
        options(noreturn, nostack)
    );
}

// ---------------------------------------------------------------------------
// LINEAGE L-3d: the Linux `clone` shim, and the poison that makes it a test.
// ---------------------------------------------------------------------------
//
// A transliteration of musl's `src/thread/aarch64/clone.s`, because a clone
// CANNOT be wrapped in an ordinary `asm!`: the child comes back from the `svc`
// on a DIFFERENT STACK while still holding the parent's x29/x30, so any
// compiler-generated local access or epilogue would touch the wrong one. musl
// solves it by pushing (func, arg) onto the CHILD's stack before the syscall
// and having the child's first act be a pop-and-`blr`, which establishes a
// correct frame before any compiled code runs. So does this.
//
// WHERE IT DELIBERATELY DIVERGES FROM musl: x2/x3/x4 are loaded with RECOGNISABLE
// POISON rather than left as whatever the caller happened to have there.
//
// musl leaves them uninitialised -- `posix_spawn` calls `__clone` with FOUR
// arguments and clone.s then moves x4/x5/x6 (never set) into x2/x3/x4. That is
// the real hazard the kernel translator has to survive, but "uninitialised" is
// not a value a test can assert against. Poisoning them makes the hazard
// DETERMINISTIC: if the translator ever reads x3 as the child's TLS, the child's
// TPIDR_EL0 becomes CLONE_POISON_TLS and the leg below says so exactly, instead
// of the child faulting somewhere unrelated on a stray thread-local.
//
// x0 = entry, x1 = stack_top, x2 = flags, x3 = arg
core::arch::global_asm!(
    ".section .text.__viv_clone, \"ax\"",
    ".globl __viv_clone",
    ".type   __viv_clone, %function",
    "__viv_clone:",
    "    bti     c",
    // Align down and seed the CHILD's stack with (entry, arg), exactly as
    // clone.s does -- pre-index so x1 IS the child's initial SP.
    "    and     x1, x1, #-16",
    "    stp     x0, x3, [x1, #-16]!",
    // The Linux argument order: flags, stack, parent_tid, tls, child_tid.
    // arm64 is CONFIG_CLONE_BACKWARDS, so tls (x3) precedes child_tid (x4).
    "    uxtw    x0, w2",
    "    mov     x2, #0xBAD2",              // parent_tid -- must never be read
    "    mov     x3, #0xBAD3",              // tls        -- must never be read
    "    mov     x4, #0xBAD4",              // child_tid  -- must never be read
    "    mov     x8, #220",                 // Linux SYS_clone
    "    svc     #0",
    "    cbz     x0, 1f",                   // x0 == 0 -> we are the CHILD
    "    ret",                              // parent: pid, or -errno
    // Child. SP is its own; x29/x30 still point into the parent's stack, so
    // nothing may touch a frame until after the blr establishes one.
    "1:  ldp     x1, x0, [sp], #16",        // x1 := entry, x0 := arg
    "    mov     x29, #0",
    "    mov     x30, #0",
    "    blr     x1",
    "    mov     x8, #94",                  // exit_group -- backstop
    "    mov     x0, #1",
    "    svc     #0",
    "2:  wfe",
    "    b       2b",
    ".size __viv_clone, .-__viv_clone",
);

extern "C" {
    fn __viv_clone(entry: extern "C" fn(u64) -> !, stack_top: u64, flags: u64,
                   arg: u64) -> i64;
}

/// The value the shim leaves in x3. If the kernel ever read that register as
/// the child's TLS, this is what TPIDR_EL0 would hold in the child.
const CLONE_POISON_TLS: u64 = 0xBAD3;

// The child's stack: 16 KiB, 16-aligned, disjoint from the parent's. The kernel
// refuses a zero/misaligned/non-user/equal-to-caller SP but cannot see an
// overlap -- non-overlap is the caller's contract, as for any pthread stack.
#[repr(align(16))]
struct CloneStack(#[allow(dead_code)] [u8; 16 * 1024]);
static mut CLONE_STACK: CloneStack = CloneStack([0; 16 * 1024]);

// The child's witnesses, read by the parent out of the SHARED address space --
// which is itself part of what CLONE_VM has to have delivered.
static CLONE_CHILD_RAN: AtomicU64 = AtomicU64::new(0);
static CLONE_CHILD_TPIDR: AtomicU64 = AtomicU64::new(0);
const CLONE_RAN_TOKEN: u64 = 0x5643_4C4F_4E45_5F31; // "VCLONE_1"

extern "C" fn clone_child_main(_arg: u64) -> ! {
    // Read our own thread pointer BEFORE anything else can disturb it. A vfork
    // child inherits the parent's; a translator that passed the poison would
    // give us CLONE_POISON_TLS instead.
    let tp: u64;
    unsafe {
        core::arch::asm!("mrs {}, tpidr_el0", out(reg) tp,
                         options(nomem, nostack, preserves_flags));
    }
    CLONE_CHILD_TPIDR.store(tp, Ordering::SeqCst);
    // Published LAST, so the parent seeing the token implies it can also see
    // the TPIDR -- the two stores are ordered by SeqCst and by this sequence.
    CLONE_CHILD_RAN.store(CLONE_RAN_TOKEN, Ordering::SeqCst);
    unsafe { linux_exit(0) }
}

// ---------------------------------------------------------------------------
// N-3: the CLONE_THREAD path -- a genuinely concurrent Thread in the CALLER's
// OWN Proc, the shape musl's pthread_create emits. This differs from the fork
// shim in TWO ways that are the whole point:
//   1. The clone word is the EXACT pthread word 0x007D0F00, and x2/x3/x4 are
//      REAL (ptid, tls, ctid), not poison -- a thread NEEDS its TLS + tid
//      publish + exit-clear, so this shim passes them through where __viv_clone
//      poisons them.
//   2. The child exits via SYS_exit(93) -> thread_exit_self (THIS thread only,
//      the Proc lives on), NEVER exit_group(94) which would take the Proc down.
// The child runs CONCURRENTLY (no vfork suspend), so parent/child synchronise
// through futex, exactly as pthread_join does.
const NR_GETTID: u64 = 178;
const NR_FUTEX: u64 = 98;
const NR_EXIT_THREAD: u64 = 93;             // SYS_exit -- a THREAD's exit
const FUTEX_WAIT: u64 = 0;
const FUTEX_WAKE: u64 = 1;
const FUTEX_REQUEUE: u64 = 3;
const FUTEX_PRIVATE: u64 = 0x80;
const CLONE_FLAGS_THREAD: u64 = 0x007D0F00; // the musl pthread_create word

// The child's own stack, disjoint from CLONE_STACK (which the fork/vfork legs
// used). A concurrent thread must not share a live stack with anything.
#[repr(align(16))]
struct ThreadStack(#[allow(dead_code)] [u8; 16 * 1024]);
static mut THREAD_STACK: ThreadStack = ThreadStack([0; 16 * 1024]);

// The tls the parent hands the thread. A REAL mapped VA (the address of a
// static) so that even if the compiler sneaks a thread-local access into the
// child it does not fault -- but the child only READS tpidr_el0 into a register
// (never derefs it), so the value's only job is to prove SETTLS passed x3
// through instead of dropping it or handing over poison.
static mut THREAD_TLS_AREA: [u64; 8] = [0; 8];
static RAN_FUTEX: AtomicU32 = AtomicU32::new(0);      // child sets 1 + FUTEX_WAKE
static THREAD_CHILD_TPIDR: AtomicU64 = AtomicU64::new(0);
static THREAD_CHILD_TID: AtomicU64 = AtomicU64::new(0);
// The CLONE_PARENT_SETTID + CLONE_CHILD_CLEARTID words. Statics (stable .bss
// addresses) so the kernel's uaccess_store_u32 writes them and the parent reads
// them atomically; the join waits on CTID reaching 0. Nonzero-sentinel constants
// mirror musl (ctid starts nonzero, the kernel zeroes it at thread exit).
static PTID_WORD: AtomicU32 = AtomicU32::new(0);
static CTID_WORD: AtomicU32 = AtomicU32::new(0);
const CTID_ARMED: u32 = 0xC71D;                       // ctid before the thread exits
const THREAD_RAN_TOKEN: u32 = 0x5654_3031; // "VT01"-ish, nonzero

#[inline(always)]
unsafe fn linux_thread_exit(code: i64) -> ! {
    asm!(
        "svc #0",
        in("x0") code,
        in("x8") NR_EXIT_THREAD,
        options(noreturn, nostack)
    );
}

// The thread clone shim. Same different-stack discipline as __viv_clone, but the
// clone REGISTERS carry real ptid/tls/ctid and the child backstop is SYS_exit
// (93), not exit_group. Rust ABI: x0=entry, x1=stack_top, x2=flags, x3=arg,
// x4=ptid, x5=tls, x6=ctid. Linux clone(flags, stack, ptid, tls, ctid) wants
// x0=flags, x1=stack, x2=ptid, x3=tls, x4=ctid.
core::arch::global_asm!(
    ".section .text.__viv_clone_thread, \"ax\"",
    ".globl __viv_clone_thread",
    ".type   __viv_clone_thread, %function",
    "__viv_clone_thread:",
    "    bti     c",
    // Seed the CHILD's stack with (entry, arg) and make x1 the child SP.
    "    and     x1, x1, #-16",
    "    stp     x0, x3, [x1, #-16]!",
    // Marshal the clone args. Copy ptid/tls/ctid BEFORE overwriting the source
    // registers: x0<-flags(x2), then x2<-ptid(x4), x3<-tls(x5), x4<-ctid(x6).
    "    uxtw    x0, w2",
    "    mov     x2, x4",
    "    mov     x3, x5",
    "    mov     x4, x6",
    "    mov     x8, #220",                 // Linux SYS_clone
    "    svc     #0",
    "    cbz     x0, 1f",                   // x0 == 0 -> we are the CHILD
    "    ret",                              // parent: tid, or -errno
    // Child: SP is its own; x29/x30 still point into the parent, so establish a
    // frame via blr before any compiled code runs.
    "1:  ldp     x1, x0, [sp], #16",        // x1 := entry, x0 := arg
    "    mov     x29, #0",
    "    mov     x30, #0",
    "    blr     x1",
    "    mov     x8, #93",                  // SYS_exit backstop (thread, not group)
    "    mov     x0, #1",
    "    svc     #0",
    "2:  wfe",
    "    b       2b",
    ".size __viv_clone_thread, .-__viv_clone_thread",
);

extern "C" {
    fn __viv_clone_thread(entry: extern "C" fn(u64) -> !, stack_top: u64,
                          flags: u64, arg: u64, ptid: u64, tls: u64,
                          ctid: u64) -> i64;
}

extern "C" fn thread_child_main(_arg: u64) -> ! {
    // Read our own thread pointer FIRST -- it must equal the tls the parent
    // passed (SETTLS), not the parent's TPIDR and not any poison.
    let tp: u64;
    unsafe {
        core::arch::asm!("mrs {}, tpidr_el0", out(reg) tp,
                         options(nomem, nostack, preserves_flags));
    }
    THREAD_CHILD_TPIDR.store(tp, Ordering::SeqCst);
    // gettid: our own per-Thread id (must differ from the Proc pid, and equal
    // the tid the parent's clone returned).
    let tid = unsafe { svc3(NR_GETTID, 0, 0, 0) };
    THREAD_CHILD_TID.store(tid as u64, Ordering::SeqCst);
    // Publish RAN, then FUTEX_WAKE the parent waiting on it. Store BEFORE the
    // wake so a parent whose WAIT races sees the new value (I-9: no lost wake).
    RAN_FUTEX.store(THREAD_RAN_TOKEN, Ordering::SeqCst);
    unsafe {
        let _ = svc3(NR_FUTEX, core::ptr::addr_of!(RAN_FUTEX) as u64,
                     FUTEX_WAKE | FUTEX_PRIVATE, 1);
    }
    // Exit as a THREAD (93) -> thread_exit_self -> the CLONE_CHILD_CLEARTID
    // handoff zeroes+wakes the ctid word the parent joins on.
    unsafe { linux_thread_exit(0) }
}

// A bounded FUTEX_WAIT loop: block while *addr == expected, up to `spins`
// timed waits (~2s each). Returns true if *addr changed to != expected, false
// if it stayed put across every spin (so a broken wake/wire is a REPORTED leg
// failure, never an unbounded hang that reads as a stuck boot).
unsafe fn futex_wait_until_ne(addr: *const AtomicU32, expected: u32, spins: u32) -> bool {
    // 2 seconds, RELATIVE -- exactly the timespec shape musl sends.
    let ts: [i64; 2] = [2, 0];
    let mut i = 0u32;
    let mut intr = 0u32;
    while i < spins {
        if (*addr).load(Ordering::SeqCst) != expected {
            return true;
        }
        let r = svc6(NR_FUTEX, addr as u64, FUTEX_WAIT | FUTEX_PRIVATE,
                     expected as u64, ts.as_ptr() as u64, 0, 0);
        // A caught signal ends the wait early (ARCH 8.8.3); it is not a spin.
        if r == -4 && intr < 64 {
            intr += 1;
        } else {
            i += 1;
        }
    }
    (*addr).load(Ordering::SeqCst) != expected
}

// wait4, issued again while a caught signal interrupts it. The SIGCHLD handler
// is live through most of the legs below, and a wait that blocks ends in EINTR
// when a signal lands first -- a by-pid wait when ANOTHER child exits -- as on
// Linux (ARCH 8.8.3). Code that waits under a handler without SA_RESTART
// retries, and so does this probe. Bounded: a kernel that answers EINTR
// forever fails the leg rather than hanging the boot.
unsafe fn wait4_r(pid: u64, st: u64, opts: u64) -> i64 {
    let mut r = -4;
    let mut tries = 0u32;
    while r == -4 && tries < 256 {
        r = svc4(NR_WAIT4, pid, st, opts, 0);
        tries += 1;
    }
    r
}

// ---------------------------------------------------------------------------
// NP-5: the peer threads of the fd-table legs (L278-L291). Each runs on
// THREAD_STACK and is joined through CTID_WORD before the next is spawned.
//
// The POLLER blocks in ppoll on the socket in NP5_POLL_FD, having published
// NP5_ENTERED first; it records the return value and revents for the parent.
static NP5_POLL_FD: AtomicU32 = AtomicU32::new(0);
static NP5_ENTERED: AtomicU32 = AtomicU32::new(0);
static NP5_RESULT: AtomicU64 = AtomicU64::new(0);
static NP5_REVENTS: AtomicU32 = AtomicU32::new(0);
const NP5_UNSET: u64 = 0xDEAD;
// What L285's marker reports when the poll did not see the connection: when the
// wait began, how long it lasted, and how many caught notes ran across it. A
// lost wake, a timeout and an interrupted wait each read differently there.
static NP5_ENTER_NS: AtomicU64 = AtomicU64::new(0);
static NP5_WAIT_NS: AtomicU64 = AtomicU64::new(0);
static NP5_SIGS: AtomicU64 = AtomicU64::new(0);
static NP5_INTRS: AtomicU64 = AtomicU64::new(0);

extern "C" fn np5_poller_main(_arg: u64) -> ! {
    #[repr(C)]
    struct Pfd {
        fd: i32,
        events: i16,
        revents: i16,
    }
    let mut pfd = [Pfd { fd: NP5_POLL_FD.load(Ordering::SeqCst) as i32, events: 0x001, revents: 0 }];
    const WAIT_NS: u64 = 5_000_000_000;
    NP5_ENTERED.store(1, Ordering::SeqCst);
    unsafe {
        let _ = svc3(NR_FUTEX, core::ptr::addr_of!(NP5_ENTERED) as u64,
                     FUTEX_WAKE | FUTEX_PRIVATE, 1);
        let s0 = sig_fired();
        let t0 = mono_ns();
        NP5_ENTER_NS.store(t0, Ordering::SeqCst);
        // A caught note ends the wait early (ARCH 8.8.3), and a child's SIGCHLD
        // may unwind THIS thread rather than the main one: a process-directed
        // signal goes to any thread that does not block it. ppoll is never
        // restarted, so the wait is re-issued with the time left, as every other
        // wait here does; only -EINTR is retried, so a lost wake still times out.
        let mut r;
        let mut intrs = 0u64;
        loop {
            let spent = mono_ns().wrapping_sub(t0);
            if spent >= WAIT_NS {
                r = 0;
                break;
            }
            let left = WAIT_NS - spent;
            let ts: [i64; 2] = [(left / 1_000_000_000) as i64, (left % 1_000_000_000) as i64];
            r = svc6(NR_PPOLL, pfd.as_mut_ptr() as u64, 1, ts.as_ptr() as u64, 0, 8, 0);
            if r == -4 && intrs < 64 {
                intrs += 1;
                continue;
            }
            break;
        }
        NP5_INTRS.store(intrs, Ordering::SeqCst);
        NP5_WAIT_NS.store(mono_ns().wrapping_sub(t0), Ordering::SeqCst);
        NP5_SIGS.store(sig_fired().wrapping_sub(s0), Ordering::SeqCst);
        NP5_REVENTS.store(pfd[0].revents as u16 as u32, Ordering::SeqCst);
        NP5_RESULT.store(r as u64, Ordering::SeqCst);
        linux_thread_exit(0)
    }
}

// L331-L333 (ARCH 8.8.3, "Which thread takes a caught note"). The PEER blocks
// in ppoll on an empty pipe and counts the waits a caught note ended. The
// handler records the thread it ran on by its TLS pointer, which it reads
// without a syscall.
static NT_POLL_FD: AtomicU32 = AtomicU32::new(0);
static NT_ENTERED: AtomicU32 = AtomicU32::new(0);
static NT_RESULT: AtomicU64 = AtomicU64::new(0);
static NT_REVENTS: AtomicU32 = AtomicU32::new(0);
static NT_INTRS: AtomicU64 = AtomicU64::new(0);
static NT_FIRED: AtomicU64 = AtomicU64::new(0);
static NT_TP: AtomicU64 = AtomicU64::new(0);
const NT_NO_TP: u64 = u64::MAX;

#[inline(always)]
fn nt_tp() -> u64 {
    let tp: u64;
    unsafe { asm!("mrs {}, tpidr_el0", out(reg) tp, options(nomem, nostack)) };
    tp
}

// The generic timer, read at EL0 (the kernel sets CNTKCTL_EL1.EL0VCTEN), so a
// loop bounded by it makes no syscall.
#[inline(always)]
fn nt_cntvct() -> u64 {
    let v: u64;
    unsafe { asm!("isb", "mrs {}, cntvct_el0", out(reg) v, options(nomem, nostack)) };
    v
}

#[inline(always)]
fn nt_cntfrq() -> u64 {
    let v: u64;
    unsafe { asm!("mrs {}, cntfrq_el0", out(reg) v, options(nomem, nostack)) };
    v
}

extern "C" fn nt_sig_handler(_signo: i32, _info: *const u8, _uc: *const u8) {
    NT_TP.store(nt_tp(), Ordering::SeqCst);
    NT_FIRED.fetch_add(1, Ordering::SeqCst);
}

extern "C" fn nt_poller_main(_arg: u64) -> ! {
    #[repr(C)]
    struct Pfd {
        fd: i32,
        events: i16,
        revents: i16,
    }
    let mut pfd = [Pfd { fd: NT_POLL_FD.load(Ordering::SeqCst) as i32, events: 0x001, revents: 0 }];
    const WAIT_NS: u64 = 8_000_000_000;
    NT_ENTERED.store(1, Ordering::SeqCst);
    unsafe {
        let _ = svc3(NR_FUTEX, core::ptr::addr_of!(NT_ENTERED) as u64,
                     FUTEX_WAKE | FUTEX_PRIVATE, 1);
        let t0 = mono_ns();
        // Re-issued with the time left after an EINTR, as L285's poller does,
        // so a note that interrupts this wait is counted rather than fatal.
        let mut r;
        let mut intrs = 0u64;
        loop {
            let spent = mono_ns().wrapping_sub(t0);
            if spent >= WAIT_NS {
                r = 0;
                break;
            }
            let left = WAIT_NS - spent;
            let ts: [i64; 2] = [(left / 1_000_000_000) as i64, (left % 1_000_000_000) as i64];
            r = svc6(NR_PPOLL, pfd.as_mut_ptr() as u64, 1, ts.as_ptr() as u64, 0, 8, 0);
            if r == -4 && intrs < 64 {
                intrs += 1;
                continue;
            }
            break;
        }
        NT_INTRS.store(intrs, Ordering::SeqCst);
        NT_REVENTS.store(pfd[0].revents as u16 as u32, Ordering::SeqCst);
        NT_RESULT.store(r as u64, Ordering::SeqCst);
        linux_thread_exit(0)
    }
}

// The STORM thread takes the lowest free fd number over and over (F_DUPFD from
// 0 of NP5_STORM_REP, then close) until NP5_STORM_STOP, counting every copy
// that did NOT land on NP5_STORM_EXPECT.
static NP5_STORM_REP: AtomicU32 = AtomicU32::new(0);
static NP5_STORM_EXPECT: AtomicU64 = AtomicU64::new(0);
static NP5_STORM_STOP: AtomicU32 = AtomicU32::new(0);
static NP5_STORM_BAD: AtomicU32 = AtomicU32::new(0);
static NP5_STORM_ITERS: AtomicU32 = AtomicU32::new(0);

extern "C" fn np5_storm_main(_arg: u64) -> ! {
    let rep = NP5_STORM_REP.load(Ordering::SeqCst) as u64;
    let expect = NP5_STORM_EXPECT.load(Ordering::SeqCst) as i64;
    while NP5_STORM_STOP.load(Ordering::SeqCst) == 0 {
        let x = unsafe { svc3(NR_FCNTL, rep, F_DUPFD, 0) };
        if x != expect {
            NP5_STORM_BAD.fetch_add(1, Ordering::SeqCst);
        }
        if x >= 0 {
            unsafe { let _ = svc3(NR_CLOSE, x as u64, 0, 0); }
        }
        NP5_STORM_ITERS.fetch_add(1, Ordering::SeqCst);
    }
    unsafe { linux_thread_exit(0) }
}

// Every leg is `cond or (report, exit)`. The marker goes into the report file
// through Linux write(64) -- the exit status cannot carry it (task #91), so the
// file is what tells joey WHICH property broke. A write failure here leaves the
// sentinel joey stamped, which reads as "died before speaking" -- still a fail,
// never a pass.
macro_rules! leg {
    ($rep:expr, $cond:expr, $mark:expr) => {
        if !($cond) {
            let m: &[u8] = $mark;
            let _ = svc3(NR_WRITE, $rep as u64, m.as_ptr() as u64, m.len() as u64);
            linux_exit(1)
        }
    };
}

/// A monotonic reading in nanoseconds (0 if the clock is refused).
unsafe fn mono_ns() -> u64 {
    let mut ts: [i64; 2] = [0, 0];
    let _ = svc3(NR_CLOCK_GETTIME, CLOCK_MONOTONIC, ts.as_mut_ptr() as u64, 0);
    (ts[0] as u64).wrapping_mul(1_000_000_000).wrapping_add(ts[1] as u64)
}

/// Marker assembly without allocation (the linux path may not allocate):
/// append `b` at `pos`, returning the new end.
fn put_bytes(buf: &mut [u8], pos: usize, b: &[u8]) -> usize {
    buf[pos..pos + b.len()].copy_from_slice(b);
    pos + b.len()
}

/// Append `v` in decimal at `pos`, returning the new end.
fn put_dec(buf: &mut [u8], mut pos: usize, v: i64) -> usize {
    if v < 0 {
        buf[pos] = b'-';
        pos += 1;
    }
    let mut u = v.unsigned_abs();
    let mut tmp = [0u8; 20];
    let mut n = 0;
    loop {
        tmp[n] = b'0' + (u % 10) as u8;
        n += 1;
        u /= 10;
        if u == 0 {
            break;
        }
    }
    while n > 0 {
        n -= 1;
        buf[pos] = tmp[n];
        pos += 1;
    }
    pos
}

/// Pre-stamp a leg whose NEXT step can kill this process outright (a signal
/// whose broken disposition terminates): write the marker at offset 0 and
/// rewind, so a death leaves the leg's name where joey would otherwise read
/// the "??" sentinel. The marker channel is fail-only by design, so this is
/// the one place a marker is written before the verdict is known.
unsafe fn stamp_armed(rep: i64, mark: &[u8]) {
    let _ = svc3(NR_WRITE, rep as u64, mark.as_ptr() as u64, mark.len() as u64);
    let _ = svc3(NR_LSEEK, rep as u64, 0, SEEK_SET);
}

/// Survived: put the sentinel shape back (five bytes, so a five-byte stamp is
/// fully overwritten and a later marker or the OK lands on a clean head) and
/// rewind again.
unsafe fn stamp_disarm(rep: i64) {
    let m: &[u8] = b"??\n\n\n";
    let _ = svc3(NR_WRITE, rep as u64, m.as_ptr() as u64, m.len() as u64);
    let _ = svc3(NR_LSEEK, rep as u64, 0, SEEK_SET);
}

/// The linux-mode body: raw Linux numbers only, no allocation, never returns.
/// Without `net` the container has no /net, and what needs a socket stays out.
unsafe fn run_linux(net: bool) -> ! {
    // The report channel comes FIRST, because a verdict we cannot deliver is
    // not a verdict. joey truncated this file to a sentinel before the run, so
    // "still the sentinel" is itself a readable outcome (the probe died before
    // it could speak) rather than a silent pass.
    let rep = svc4(NR_OPENAT, AT_FDCWD, SCRATCH_PATH.as_ptr() as u64, O_WRONLY, 0);
    // `>= 0`, NOT `> 0`: a container entrypoint spawned by a FD-LESS runner
    // (joey's boot daemons carry no fds, so neither does viv, so neither do we)
    // starts with an empty handle table -- its first open really is fd 0.
    if rep < 0 {
        linux_exit(1);
    }

    // --- L01: we really are translated --------------------------------------
    // `getpid` is a table row and answers this Proc's pid. Natively 172 is
    // unassigned and the dispatcher's default answers -ENOSYS, so this single
    // comparison separates "the phenotype is live" from "the phenotype did
    // nothing". `brk`, the table's one explicit ENOSYS row (the heap is
    // Burrow-based; there is no break pointer to move), cannot: an unassigned
    // native number answers -ENOSYS too.
    leg!(rep, svc3(NR_GETPID, 0, 0, 0) > 0, b"L01\n");
    leg!(rep, svc3(NR_BRK, 0, 0, 0) == NEG_ENOSYS, b"L01b\n");

    // --- L02: an argument error is Linux's, not a decline -------------------
    // Was `munmap -> ENOSYS` while munmap was a FORWARD row. V-2d makes it T2,
    // and the shell reproduces Linux's OWN answer for len == 0 (EINVAL) rather
    // than collapsing it into the decline. This leg is what caught the change:
    // it failed the moment the disposition moved, which is the point of pinning
    // dispositions in the prover.
    leg!(rep, svc3(NR_MUNMAP, 0, 0, 0) == NEG_EINVAL, b"L02\n");

    // --- L03-L06: openat + read + lseek move real bytes ---------------------
    let fd = svc4(NR_OPENAT, AT_FDCWD, SELF_PATH.as_ptr() as u64, O_RDONLY, 0);
    leg!(rep, fd >= 0, b"L03\n");

    let mut magic = [0u8; 4];
    leg!(rep, svc3(NR_READ, fd as u64, magic.as_mut_ptr() as u64, 4) == 4, b"L04\n");
    // Our own ELF header: proof the bytes are the file's, not an artifact.
    leg!(
        rep,
        magic[0] == 0x7f && magic[1] == b'E' && magic[2] == b'L' && magic[3] == b'F',
        b"L05\n"
    );

    leg!(rep, svc3(NR_LSEEK, fd as u64, 0, SEEK_SET) == 0, b"L06\n");

    // --- L07-L09: fstat, the 128-byte struct conversion ---------------------
    let mut st = core::mem::zeroed::<LinuxStat>();
    leg!(
        rep,
        svc3(NR_FSTAT, fd as u64, &mut st as *mut LinuxStat as u64, 0) == 0,
        b"L07\n"
    );
    leg!(rep, st.st_size > 0, b"L08\n");
    leg!(rep, st.st_mode & S_IFMT == S_IFREG, b"L09\n");

    // --- L10-L12: newfstatat, the same conversion by path -------------------
    let mut st2 = core::mem::zeroed::<LinuxStat>();
    leg!(
        rep,
        svc4(
            NR_NEWFSTATAT,
            AT_FDCWD,
            SELF_PATH.as_ptr() as u64,
            &mut st2 as *mut LinuxStat as u64,
            0
        ) == 0,
        b"L10\n"
    );
    // Two independent stat paths -- one by fd, one by name -- must agree on
    // the file's identity. (devno, qid.path) IS Thylacine's file identity
    // (#100), so this cross-check is meaningful, not tautological.
    leg!(rep, st2.st_ino == st.st_ino, b"L11\n");
    leg!(rep, st2.st_dev == st.st_dev, b"L12\n");

    // --- L13: lstat, TRANSLATED since DISTRO D-1 ----------------------------
    // This leg used to assert the OPPOSITE -- that AT_SYMLINK_NOFOLLOW was
    // refused -- and its reasoning named its own expiry: "stat == lstat holds
    // at v1.0 only because symlinks are ABSENT, and admitting it would
    // silently start reporting targets instead of links the day they land."
    // D-1 landed them, and the flag came with the feature rather than after
    // it, so the safeguard was spent as designed rather than deleted.
    //
    // The subject here is a REGULAR file (the probe's own binary), where stat
    // and lstat must agree exactly -- so this asserts BOTH that the call is
    // served and that no-follow did not perturb the answer. The divergence
    // (a real symlink) is proven kernel-side by stalk.symlink_stat_vs_lstat;
    // the container's rootfs has no link to point at.
    leg!(
        rep,
        svc4(
            NR_NEWFSTATAT,
            AT_FDCWD,
            SELF_PATH.as_ptr() as u64,
            &mut st2 as *mut LinuxStat as u64,
            AT_SYMLINK_NOFOLLOW
        ) == 0,
        b"L13\n"
    );
    leg!(rep, st2.st_ino == st.st_ino, b"L13a\n");
    leg!(rep, (st2.st_mode & S_IFMT) == S_IFREG, b"L13b\n");

    leg!(rep, svc3(NR_CLOSE, fd as u64, 0, 0) == 0, b"L14\n");

    // --- L16-L23: mmap + munmap (V-2d) --------------------------------------
    // The row a Linux guest cannot reach main() without: musl mmaps for TLS
    // (__init_tls.c:137) and mallocng mmaps every heap area.
    const MAP_LEN: u64 = 8192;
    let m = svc6(
        NR_MMAP,
        0,
        MAP_LEN,
        PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANON,
        (-1i64) as u64,
        0,
    );
    // A successful mmap must not land in the errno band a Linux caller checks.
    leg!(rep, m > 0 && !(-4095..0).contains(&m), b"L16\n");

    // The pages are REAL: write a pattern through the mapping and read it back.
    // A translation that returned a plausible-looking address without backing
    // it would pass L16 and fail here, which is why this leg exists separately.
    let p = m as *mut u64;
    p.write_volatile(0x5649564152494f4d);          // "VIVARIOM"
    p.add((MAP_LEN / 8 - 1) as usize).write_volatile(0xA5A5_5A5A_1234_5678);
    leg!(rep, p.read_volatile() == 0x5649564152494f4d, b"L17\n");
    leg!(
        rep,
        p.add((MAP_LEN / 8 - 1) as usize).read_volatile() == 0xA5A5_5A5A_1234_5678,
        b"L18\n"
    );

    // The exact-match subset: unmapping what we mapped succeeds.
    leg!(rep, svc3(NR_MUNMAP, m as u64, MAP_LEN, 0) == 0, b"L19\n");

    // PROT_EXEC is the hard line, not a degradation: an executable anonymous
    // mapping is CAP_JIT / I-42 territory and W^X (I-12) forbids it. Proven
    // from INSIDE the guest, which is the only vantage that shows a Linux
    // binary cannot obtain one.
    leg!(
        rep,
        svc6(NR_MMAP, 0, MAP_LEN, PROT_READ | PROT_WRITE | PROT_EXEC,
             MAP_PRIVATE | MAP_ANON, (-1i64) as u64, 0) == NEG_ENOSYS,
        b"L20\n"
    );

    // MAP_FIXED is where `addr` stops being a hint and becomes a requirement --
    // and since DISTRO D-3b the kernel MEETS that requirement instead of
    // declining it (musl's map_library overlays each PT_LOAD onto its whole-span
    // reservation this way, so a dynamic guest cannot load a library without it).
    //
    // The leg therefore asserts the requirement itself: the mapping must land at
    // EXACTLY the requested address, not merely succeed. Asserting "not an errno"
    // would pass on any address the kernel felt like picking, which is the one
    // thing MAP_FIXED forbids.
    //
    // 0x1_4000_0000 -- a GiB into the burrow window, above anything this guest
    // has mapped -- is unmapped here, so this is the FREE-space shape. It is
    // served (Linux places a fixed mapping at an unmapped address rather than
    // failing); answering ENOMEM instead was #196, and ENOMEM is the worse
    // reply because an allocator cannot tell it from real memory pressure.
    // Since B-1a' the fixed arms are CONFINED to the window: a fixed mapping
    // below it could never be unmapped (munmap is the range row, itself
    // window-confined), so such a request is declined (L21d) rather than
    // served into a per-call leak.
    const FIXED_VA: u64 = 0x1_4000_0000;
    let f = svc6(NR_MMAP, FIXED_VA, MAP_LEN, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANON | MAP_FIXED, (-1i64) as u64, 0);
    leg!(rep, f == FIXED_VA as i64, b"L21\n");
    // It is real memory, not just a bookkeeping entry: write and read back
    // through the LAST page, which also proves the whole span got mapped.
    (f as *mut u64).add((MAP_LEN / 8 - 1) as usize).write_volatile(0x5A5A_A5A5);
    leg!(
        rep,
        (f as *mut u64).add((MAP_LEN / 8 - 1) as usize).read_volatile()
            == 0x5A5A_A5A5,
        b"L21b\n"
    );
    // And it can be given back: the range munmap serves it (B-1a'), asserted
    // rather than swallowed -- a fixed mapping that cannot be unmapped is a
    // leak per call. Then the shape the window refuses: a fixed request below
    // it is declined, never faked.
    leg!(rep, svc3(NR_MUNMAP, f as u64, MAP_LEN, 0) == 0, b"L21c\n");
    leg!(
        rep,
        svc6(NR_MMAP, 0x40000000, MAP_LEN, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANON | MAP_FIXED, (-1i64) as u64, 0) == NEG_ENOSYS,
        b"L21d\n"
    );

    // mprotect is a TRANSLATED row since B-1a (the permission ceiling, ARCH
    // 6.5): SYS_BURROW_PROTECT under each mapping's mint-time ceiling. Until
    // then it was the explicit ENOSYS musl's mallocng tolerates, and this leg
    // pinned that; the ceiling is what made a mutation admissible without
    // loosening I-12. Over the range just unmapped it is ENOMEM -- a real
    // lookup ran and found a hole -- while X is refused BEFORE that lookup
    // with EACCES ("X is never a target"): the same unmapped range answers two
    // different errnos on the prot word alone, which is the order made
    // observable. The range is 0x50000000, never mapped by anything in this
    // image -- a range no leg has ever mapped is the only honest "unmapped".
    leg!(
        rep,
        svc3(NR_MPROTECT, 0x50000000, 4096, PROT_READ | PROT_WRITE) == NEG_ENOMEM,
        b"L22\n"
    );
    leg!(
        rep,
        svc3(NR_MPROTECT, 0x50000000, 4096, PROT_READ | PROT_EXEC) == NEG_EACCES,
        b"L22b\n"
    );

    // PROT_NONE is minted EXACTLY since B-1a -- the degradation VIVARIUM.md
    // 6.21 recorded (a writable mapping where none was asked for) ended with
    // the ceiling. The mapping is returned and must be RAISED before it can be
    // touched; a write here would be a snare death, which the native
    // /protect-guard-child proves. These legs prove the reserve-then-commit
    // ladder itself: the raise, the bytes surviving a lowering, X refused on
    // a live mapping, the descent, and Linux's two argument answers.
    let n = svc6(NR_MMAP, 0, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANON,
                 (-1i64) as u64, 0);
    leg!(rep, n > 0 && !(-4095..0).contains(&n), b"L23\n");
    leg!(rep, svc3(NR_MPROTECT, n as u64, 4096, PROT_READ | PROT_WRITE) == 0, b"L23b\n");
    (n as *mut u64).write_volatile(0xDEAD_BEEF);          // committed: writable now
    leg!(rep, svc3(NR_MPROTECT, n as u64, 4096, PROT_READ) == 0, b"L23c\n");
    leg!(rep, (n as *const u64).read_volatile() == 0xDEAD_BEEF, b"L23d\n");   // read-only, bytes kept
    leg!(rep, svc3(NR_MPROTECT, n as u64, 4096, PROT_READ | PROT_EXEC) == NEG_EACCES, b"L23e\n");
    leg!(rep, svc3(NR_MPROTECT, n as u64, 4096, PROT_NONE) == 0, b"L23f\n");
    leg!(rep, svc3(NR_MPROTECT, n as u64, 0, PROT_READ) == 0, b"L23g\n");           // len 0: nothing to do
    leg!(rep, svc3(NR_MPROTECT, n as u64 + 1, 4096, PROT_READ) == NEG_EINVAL, b"L23h\n");
    leg!(rep, svc3(NR_MPROTECT, n as u64 + 1, 0, PROT_READ) == NEG_EINVAL, b"L23i\n");     // alignment before len 0 (Linux order)

    // madvise is a TRANSLATED row since B-1b (ARCH 6.5 "Capacity"): DONTNEED
    // and FREE are the decommit core -- the page goes and a later read faults a
    // fresh zero page in -- while a pure hint answers 0 over a mapped range and
    // ENOMEM over a hole and changes nothing. An advice the tree does not
    // model (DONTFORK: a phenotype fork exists) declines. Linux's argument
    // order: alignment before a zero length.
    leg!(rep, svc3(NR_MPROTECT, n as u64, 4096, PROT_READ | PROT_WRITE) == 0, b"L23j\n");
    (n as *mut u64).write_volatile(0xDEAD_BEEF);
    leg!(rep, svc3(NR_MADVISE, n as u64, 4096, MADV_DONTNEED) == 0, b"L23k\n");
    leg!(rep, (n as *const u64).read_volatile() == 0, b"L23l\n");             // released: zero again
    leg!(rep, svc3(NR_MADVISE, 0x50000000, 4096, MADV_DONTNEED) == NEG_ENOMEM, b"L23m\n");
    leg!(rep, svc3(NR_MADVISE, n as u64, 4096, MADV_WILLNEED) == 0, b"L23n\n");
    leg!(rep, svc3(NR_MADVISE, 0x50000000, 4096, MADV_WILLNEED) == NEG_ENOMEM, b"L23o\n");
    leg!(rep, svc3(NR_MADVISE, n as u64, 4096, MADV_DONTFORK) == NEG_ENOSYS, b"L23p\n");
    leg!(rep, svc3(NR_MADVISE, n as u64 + 1, 4096, MADV_DONTNEED) == NEG_EINVAL, b"L23q\n");
    leg!(rep, svc3(NR_MADVISE, n as u64, 0, MADV_DONTNEED) == 0, b"L23r\n");
    // Outside the burrow window the decommit core declines; a hole there is
    // still Linux's ENOMEM (L23m), a MAPPED page -- this binary's own data --
    // is ENOSYS and keeps its bytes (the positive control that "declined"
    // means untouched).
    let bw = &raw mut BELOW_WINDOW_PAGE as *mut u8;
    bw.write_volatile(0x5a);
    leg!(rep, svc3(NR_MADVISE, bw as u64, 4096, MADV_DONTNEED) == NEG_ENOSYS, b"L23s\n");
    leg!(rep, bw.read_volatile() == 0x5a, b"L23t\n");
    // POPULATE_WRITE is the commit (ARCH 6.5): the pages are there afterwards, zeroed, and one that
    // was written keeps its bytes. It is not confined to the window. A hole is Linux's ENOMEM, and a
    // mapping that may not be written EINVAL. A kernel that did nothing and answered 0 would pass
    // every leg but tg and ti; that the pages are there is commit.linux_populate's to show.
    let pw = svc6(NR_MMAP, 0, 4 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON,
                  (-1i64) as u64, 0);
    leg!(rep, pw > 0 && !(-4095..0).contains(&pw), b"L23ta\n");
    ((pw + 4096) as *mut u64).write_volatile(0xDEAD_BEEF);
    leg!(rep, svc3(NR_MADVISE, pw as u64, 4 * 4096, MADV_POPULATE_WRITE) == 0, b"L23tb\n");
    leg!(rep, ((pw + 4096) as *const u64).read_volatile() == 0xDEAD_BEEF, b"L23tc\n");
    leg!(rep, ((pw + 3 * 4096) as *const u64).read_volatile() == 0, b"L23td\n");
    leg!(rep, svc3(NR_MADVISE, bw as u64, 4096, MADV_POPULATE_WRITE) == 0, b"L23te\n");
    leg!(rep, bw.read_volatile() == 0x5a, b"L23tf\n");
    leg!(rep, svc3(NR_MADVISE, 0x50000000, 4096, MADV_POPULATE_WRITE) == NEG_ENOMEM, b"L23tg\n");
    leg!(rep, svc3(NR_MPROTECT, pw as u64, 4096, PROT_READ) == 0, b"L23th\n");
    leg!(rep, svc3(NR_MADVISE, pw as u64, 4 * 4096, MADV_POPULATE_WRITE) == NEG_EINVAL, b"L23ti\n");
    let _ = svc3(NR_MUNMAP, pw as u64, 4 * 4096, 0);
    let _ = svc3(NR_MUNMAP, n as u64, 4096, 0);

    // Shared anonymous memory (votes 117 + 119, VIVARIUM 6.21): MAP_SHARED|
    // MAP_ANONYMOUS is one object a fork shares, so the child's write is the
    // parent's to read. The private map beside it is the control, one variable
    // away: the same write in the child never reaches the parent. DONTNEED over
    // the shared range drops this process's view and keeps the contents; FREE
    // there is EINVAL, as Linux answers for anything but private anonymous
    // memory; and the anonymous switch has no shared-validate case.
    let sh = svc6(NR_MMAP, 0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON,
                  (-1i64) as u64, 0);
    leg!(rep, sh > 0 && !(-4095..0).contains(&sh), b"L23u\n");
    let pv = svc6(NR_MMAP, 0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON,
                  (-1i64) as u64, 0);
    leg!(rep, pv > 0 && !(-4095..0).contains(&pv), b"L23v\n");
    (sh as *mut u64).write_volatile(0x1111);
    (pv as *mut u64).write_volatile(0x1111);
    let sk = svc6(NR_CLONE, SIGCHLD, 0, 0, 0, 0, 0);
    if sk == 0 {
        // The parent's write is visible before the child writes its own.
        let seen = (sh as *const u64).read_volatile() == 0x1111;
        (sh as *mut u64).write_volatile(0x2222);
        (pv as *mut u64).write_volatile(0x2222);
        linux_exit(if seen { 0 } else { 3 })
    }
    leg!(rep, sk > 0, b"L23w\n");
    let mut shs: i32 = -1;
    leg!(
        rep,
        wait4_r(sk as u64, &mut shs as *mut i32 as u64, 0) == sk
            && (shs & 0x7f) == 0 && ((shs >> 8) & 0xff) == 0,
        b"L23x\n"
    );
    leg!(rep, (sh as *const u64).read_volatile() == 0x2222, b"L23y\n");   // the child's write
    leg!(rep, (pv as *const u64).read_volatile() == 0x1111, b"L23z\n");   // control: still private
    leg!(rep, svc3(NR_MADVISE, sh as u64, 4096, MADV_DONTNEED) == 0, b"L23za\n");
    leg!(rep, (sh as *const u64).read_volatile() == 0x2222, b"L23zb\n");  // the contents kept
    leg!(rep, svc3(NR_MADVISE, sh as u64, 4096, MADV_FREE) == NEG_EINVAL, b"L23zc\n");
    leg!(
        rep,
        svc6(NR_MMAP, 0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED_VALIDATE | MAP_ANON,
             (-1i64) as u64, 0) == NEG_EINVAL,
        b"L23zd\n"
    );
    let _ = svc3(NR_MUNMAP, sh as u64, 4096, 0);
    let _ = svc3(NR_MUNMAP, pv as u64, 4096, 0);

    // --- L24-L31: signals (V-6b) --------------------------------------------
    // musl calls BOTH of these before main(): __init_tls / pthread_create go
    // through rt_sigprocmask, and any signal() is an rt_sigaction. Until this
    // chunk both were ENOSYS.
    //
    // The kernel unit tests cover the DECISION (which requests are in domain);
    // these legs cover the PLUMBING -- the uaccess of two user structs, the
    // lazily-allocated per-Proc table, and the oldact writeback -- which no
    // pure test can see.
    const SIG_BLOCK: u64 = 0;
    const SIG_UNBLOCK: u64 = 1;
    const SIG_DFL: u64 = 0;
    const SIG_IGN: u64 = 1;
    const SIGHUP: u64 = 1;
    const SIGINT: u64 = 2;
    const SIGSEGV: u64 = 11;
    const SIGPIPE: u64 = 13;
    const SIGCHLD: u64 = 17;
    const SIGKILL: u64 = 9;
    const SIGWINCH: u64 = 28;
    const SA_RESTORER: u64 = 0x0400_0000;
    const SA_SIGINFO: u64 = 4;
    let bit = |s: u64| 1u64 << (s - 1);

    // A `struct k_sigaction`: handler, flags, restorer, mask. The 32-byte
    // aarch64 shape -- fixed by the arch, not chosen per call.
    let mut ksa: [u64; 4];
    let mut old: [u64; 4];
    let mut set: u64;
    let mut oldset: u64 = 0;

    // Blocking a signal is accepted at all.
    set = bit(SIGPIPE);
    leg!(
        rep,
        svc4(NR_RT_SIGPROCMASK, SIG_BLOCK, &set as *const u64 as u64,
             &mut oldset as *mut u64 as u64, 8) == 0,
        b"L24\n"
    );

    // ... and it TOOK EFFECT: query the mask back and SIGPIPE is in it. A
    // translation that accepted the call and dropped it would pass L24.
    oldset = 0;
    leg!(
        rep,
        svc4(NR_RT_SIGPROCMASK, SIG_BLOCK, 0, &mut oldset as *mut u64 as u64, 8) == 0
            && (oldset & bit(SIGPIPE)) != 0,
        b"L25\n"
    );

    // THE HONEST OVER-REPORT (§9's DEGRADED tier). The tty family shares ONE
    // note-mask bit, so blocking SIGWINCH really does block SIGHUP -- and the
    // readback SAYS SO rather than showing the guest the tidy answer it asked
    // for. This leg asserts the divergence so it cannot go stale silently.
    set = bit(SIGWINCH);
    oldset = 0;
    let _ = svc4(NR_RT_SIGPROCMASK, SIG_BLOCK, &set as *const u64 as u64, 0, 8);
    leg!(
        rep,
        svc4(NR_RT_SIGPROCMASK, SIG_BLOCK, 0, &mut oldset as *mut u64 as u64, 8) == 0
            && (oldset & bit(SIGWINCH)) != 0
            && (oldset & bit(SIGHUP)) != 0,
        b"L26\n"
    );

    // SIG_IGN on SIGPIPE -- the single most common signal call in real
    // programs. Accepting it allocates the per-Proc table.
    ksa = [SIG_IGN, 0, 0, 0];
    leg!(
        rep,
        svc4(NR_RT_SIGACTION, SIGPIPE, &ksa as *const u64 as u64, 0, 8) == 0,
        b"L27\n"
    );

    // The disposition ROUND-TRIPS: query it back and the table returns SIG_IGN.
    // This is the leg that proves the table was allocated, written and read --
    // and that the oldact writeback lands at the right offsets.
    old = [0xDEAD; 4];
    leg!(
        rep,
        svc4(NR_RT_SIGACTION, SIGPIPE, 0, &mut old as *mut u64 as u64, 8) == 0
            && old[0] == SIG_IGN
            && old[3] == 0,          // mask zeroed, not left as our sentinel
        b"L28\n"
    );

    // A DIFFERENT signal is unaffected -- per-signal, not a blanket mute.
    old = [0xDEAD; 4];
    leg!(
        rep,
        svc4(NR_RT_SIGACTION, SIGINT, 0, &mut old as *mut u64 as u64, 8) == 0
            && old[0] == SIG_DFL,
        b"L29\n"
    );

    // V-6b pinned this leg as DECLINING and said it would invert when the frame
    // landed. It has: a handler WITH a restorer installs, and L32-L35 below
    // prove it actually runs.
    ksa = [0x400000, SA_RESTORER, 0x400100, 0];
    leg!(
        rep,
        svc4(NR_RT_SIGACTION, SIGINT, &ksa as *const u64 as u64, 0, 8) == 0,
        b"L30\n"
    );

    // The three permanent declines, each for its own reason: SIGKILL is
    // uncatchable, SIGSEGV's note never reaches a queue (the fault terminates
    // first), and SIGCHLD+SIG_IGN means AUTO-REAP on Linux, which Thylacine
    // cannot do.
    ksa = [SIG_IGN, 0, 0, 0];
    leg!(
        rep,
        svc4(NR_RT_SIGACTION, SIGKILL, &ksa as *const u64 as u64, 0, 8) == NEG_ENOSYS
            && svc4(NR_RT_SIGACTION, SIGSEGV, &ksa as *const u64 as u64, 0, 8)
                == NEG_ENOSYS
            && svc4(NR_RT_SIGACTION, SIGCHLD, &ksa as *const u64 as u64, 0, 8)
                == NEG_ENOSYS,
        b"L31\n"
    );

    // --- L32-L36: the Tier-1 frame, delivered for real (V-6c) ---------------
    //
    // Everything above proves the TABLE. These prove the HANDLER RUNS -- which
    // is the whole of V-6c, and the difference between an install and a stored
    // lie.
    //
    // The signal is SELF-INFLICTED and therefore race-free: viv hands this
    // process fd 0 as the write end of a pipe with NO READER, so `write()`
    // makes the kernel post `pipe` synchronously, and it is delivered at that
    // very syscall's return to EL0. No other Proc has to time anything, and
    // the handler is provably installed first because WE install it.
    //
    // If delivery is broken the default action for SIGPIPE is terminate, so a
    // regression does not produce a wrong answer -- it kills this process and
    // joey reports the marker that was current when it died.

    // The disposition round-trips through the table with the restorer intact.
    // (L28 proved that for SIG_IGN; this is the handler shape, where the
    // restorer is the field that matters -- it is the only way back out.)
    ksa = [handler_addr(), SA_RESTORER | SA_SIGINFO, restorer_addr(), 0];
    old = [0xDEAD; 4];
    leg!(
        rep,
        svc4(NR_RT_SIGACTION, SIGPIPE, &ksa as *const u64 as u64,
             &mut old as *mut u64 as u64, 8) == 0
            && old[0] == SIG_IGN,     // L27 left SIGPIPE ignored
        b"L32\n"
    );

    // Fire it. A one-byte write to the reader-less fd 0. The write itself must
    // report the error (that is the EPIPE a program actually reads); the note
    // is the SECOND effect, and the two are separate legs so a failure names
    // which link broke.
    let byte: u8 = b'x';
    let wrc = unsafe { svc3(NR_WRITE, 0, &byte as *const u8 as u64, 1) };
    leg!(rep, wrc < 0, b"L33\n");

    // SIGPIPE is still BLOCKED from L24, and that is deliberate: over-blocking
    // must DEFER a signal, never lose it (the claim viv_notemask_to_sigset's
    // header makes about the honest over-report). So the handler must NOT have
    // run yet, even though the note is queued.
    leg!(rep, sig_fired() == 0, b"L34\n");

    // Unblock, and the deferred note is delivered at THIS syscall's own return
    // to EL0 -- the handler runs, sees its own signal number, and returns
    // through the guest's own trampoline. We are still executing, which is the
    // proof that rt_sigreturn worked: had it not, we would be at whatever
    // address the restorer's `svc` left us.
    set = bit(SIGPIPE);
    let _ = svc4(NR_RT_SIGPROCMASK, SIG_UNBLOCK, &set as *const u64 as u64, 0, 8);
    leg!(rep, sig_fired() == 1 && sig_signo() == SIGPIPE as u64, b"L35\n");

    // The three pointer arguments are the aarch64 delivery contract:
    // x1 = &siginfo, x2 = &ucontext, and the ucontext sits exactly 128 bytes
    // (sizeof siginfo_t) above the siginfo. A wrong frame size shows up here
    // before it shows up as a corrupted guest.
    leg!(
        rep,
        sig_info_va() != 0 && sig_uc_va() == sig_info_va() + 128,
        b"L36\n"
    );

    // The frame CONTENT the handler read out of its own ucontext:
    //   si_signo            == SIGPIPE
    //   uc_mcontext.pc      != 0        (the interrupted PC is real)
    //   the _aarch64_ctx chain terminator is present, so a guest walking
    //   __reserved stops at once instead of following stack garbage.
    leg!(
        rep,
        sig_si_signo() == SIGPIPE as u32
            && sig_uc_pc() != 0
            && sig_uc_end_magic() == 0,
        b"L37\n"
    );

    // rt_sigreturn OUTSIDE a handler must be INTERCEPTED, not forwarded. The
    // two answers are distinguishable and that is the point: -1 means the
    // dispatcher routed it to SYS_NOTED (which refused, correctly, because no
    // handler is running), while -ENOSYS would mean the interception is gone --
    // in which case every real handler would run once and never return.
    leg!(rep, svc4(NR_RT_SIGRETURN, 0, 0, 0, 0) == -1, b"L38\n");

    // --- Task #96: FP/SIMD survives a handler, on the PHENOTYPE path --------
    //
    // A handler runs on the SAME thread with no context switch, so
    // cpu_switch_context's eager FP save never fires and the handler's V
    // registers would otherwise leak back into the interrupted computation.
    // The pouch prover covers the NATIVE delivery site
    // (notes_deliver_at_el0_return); this covers notes_deliver_linux_locked,
    // the other save site. The restore is shared, so between them every part
    // of the fix is exercised in-guest -- and it matters most HERE, because
    // this is the path an ordinary compiled-C guest reaches.
    //
    // Block, queue a note, then deliver it from inside ONE asm block. The
    // block is not stylistic: a Rust-level svc4() is an ordinary call, and
    // AAPCS64 lets a call clobber V0-V7 and V16-V31, so a check written
    // around the call could not tell the bug apart from the ABI.
    unsafe {
        for k in 0..32usize {
            for j in 0..16usize { FP_SENT[k * 16 + j] = (0x40 + k) as u8; }
        }
    }
    set = bit(SIGPIPE);
    let _ = svc4(NR_RT_SIGPROCMASK, SIG_BLOCK, &set as *const u64 as u64, 0, 8);
    let fired_before = sig_fired();
    let wrc2 = unsafe { svc3(NR_WRITE, 0, &byte as *const u8 as u64, 1) };
    // Queued but blocked: the handler must NOT have run yet, or the sentinel
    // was never at risk and L40 would prove nothing.
    leg!(rep, wrc2 < 0 && sig_fired() == fired_before, b"L254\n");

    unsafe {
        let sp = &raw const FP_SENT as *const u8;
        let dp = &raw mut FP_SEEN as *mut u8;
        core::arch::asm!(
            "ldp q0,  q1,  [{s}, #0]",   "ldp q2,  q3,  [{s}, #32]",
            "ldp q4,  q5,  [{s}, #64]",  "ldp q6,  q7,  [{s}, #96]",
            "ldp q8,  q9,  [{s}, #128]", "ldp q10, q11, [{s}, #160]",
            "ldp q12, q13, [{s}, #192]", "ldp q14, q15, [{s}, #224]",
            "ldp q16, q17, [{s}, #256]", "ldp q18, q19, [{s}, #288]",
            "ldp q20, q21, [{s}, #320]", "ldp q22, q23, [{s}, #352]",
            "ldp q24, q25, [{s}, #384]", "ldp q26, q27, [{s}, #416]",
            "ldp q28, q29, [{s}, #448]", "ldp q30, q31, [{s}, #480]",
            "svc #0",                    // handler delivered at this eret edge
            "stp q0,  q1,  [{d}, #0]",   "stp q2,  q3,  [{d}, #32]",
            "stp q4,  q5,  [{d}, #64]",  "stp q6,  q7,  [{d}, #96]",
            "stp q8,  q9,  [{d}, #128]", "stp q10, q11, [{d}, #160]",
            "stp q12, q13, [{d}, #192]", "stp q14, q15, [{d}, #224]",
            "stp q16, q17, [{d}, #256]", "stp q18, q19, [{d}, #288]",
            "stp q20, q21, [{d}, #320]", "stp q22, q23, [{d}, #352]",
            "stp q24, q25, [{d}, #384]", "stp q26, q27, [{d}, #416]",
            "stp q28, q29, [{d}, #448]", "stp q30, q31, [{d}, #480]",
            s = in(reg) sp,
            d = in(reg) dp,
            in("x8") NR_RT_SIGPROCMASK,
            inout("x0") SIG_UNBLOCK => _,
            in("x1") &set as *const u64 as u64,
            inout("x2") 0u64 => _,
            inout("x3") 8u64 => _,
            out("v0") _,  out("v1") _,  out("v2") _,  out("v3") _,
            out("v4") _,  out("v5") _,  out("v6") _,  out("v7") _,
            out("v8") _,  out("v9") _,  out("v10") _, out("v11") _,
            out("v12") _, out("v13") _, out("v14") _, out("v15") _,
            out("v16") _, out("v17") _, out("v18") _, out("v19") _,
            out("v20") _, out("v21") _, out("v22") _, out("v23") _,
            out("v24") _, out("v25") _, out("v26") _, out("v27") _,
            out("v28") _, out("v29") _, out("v30") _, out("v31") _,
        );
    }

    // The handler ran (so the registers really were exposed to it) ...
    leg!(rep, sig_fired() == fired_before + 1, b"L255\n");
    // ... and every V register came back exactly as it went in.
    leg!(
        rep,
        unsafe { (0..512).all(|i| FP_SEEN[i] == FP_SENT[i]) },
        b"L256\n"
    );

    // --- L205-L216: SIG_IGN discards a PENDING signal (POSIX 2.4.3) ---------
    //
    // The state the kernel's discard paths exist for -- a note queued BEFORE
    // its disposition became SIG_IGN -- constructed deterministically: block
    // SIGPIPE, raise it (the reader-less fd 0 again), THEN install SIG_IGN.
    // Linux discards the pending instance AT THE INSTALL, blocked or not, and
    // that is observable: a handler installed afterwards, still blocked, must
    // see nothing on unblock. A discard deferred to delivery time runs that
    // handler for a signal POSIX says died at the SIG_IGN -- which is exactly
    // what the EL0 tail's arm did before notes_discard_name.
    //
    // Two rounds. Round A (L205-L211): pending -> SIG_IGN -> unblock. We
    // SURVIVE (a broken discard falls into the SIG_DFL-terminate arm and kills
    // us, so L209 is pre-stamped: that death names its leg instead of leaving
    // joey's "??"), nothing fired, and a handler installed AFTER the unblock
    // finds the queue empty (L210 -- it asserts the install succeeds and nothing
    // fires; it does NOT separate install-time from delivery-time, since the
    // tail's arm would already have dropped the note at L209: L215 is the only
    // leg that does). Round B
    // (L212-L216): pending -> SIG_IGN -> handler -> unblock: install-time, not
    // delivery-time -- nothing fires. Each round ends with a fresh SIGPIPE
    // delivered exactly once, so a queue wedged by the experiment cannot read
    // as "nothing fired".

    // Round A.
    ksa = [SIG_DFL, 0, 0, 0];
    leg!(
        rep,
        svc4(NR_RT_SIGACTION, SIGPIPE, &ksa as *const u64 as u64, 0, 8) == 0,
        b"L205\n"
    );
    set = bit(SIGPIPE);
    leg!(
        rep,
        svc4(NR_RT_SIGPROCMASK, SIG_BLOCK, &set as *const u64 as u64, 0, 8) == 0,
        b"L206\n"
    );
    let fired_a = sig_fired();
    let wrc_a = unsafe { svc3(NR_WRITE, 0, &byte as *const u8 as u64, 1) };
    // Queued, blocked, under SIG_DFL: nothing fired -- and we are alive, which
    // a delivered SIG_DFL SIGPIPE would have ended right here.
    leg!(rep, wrc_a < 0 && sig_fired() == fired_a, b"L207\n");
    ksa = [SIG_IGN, 0, 0, 0];
    leg!(
        rep,
        svc4(NR_RT_SIGACTION, SIGPIPE, &ksa as *const u64 as u64, 0, 8) == 0,
        b"L208\n"
    );
    // The unblock is the moment a broken discard kills us. Stamp the leg
    // FIRST and rewind, so joey reads "L209" off a corpse; on survival the
    // stamp is put back to the sentinel shape before the next assertion.
    stamp_armed(rep, b"L209\n");
    let _ = svc4(NR_RT_SIGPROCMASK, SIG_UNBLOCK, &set as *const u64 as u64, 0, 8);
    stamp_disarm(rep);
    leg!(rep, sig_fired() == fired_a, b"L209\n");
    // Installing the handler now must not deliver anything (the queue is empty
    // whichever discard emptied it -- see the round-A note above).
    ksa = [handler_addr(), SA_RESTORER | SA_SIGINFO, restorer_addr(), 0];
    leg!(
        rep,
        svc4(NR_RT_SIGACTION, SIGPIPE, &ksa as *const u64 as u64, 0, 8) == 0
            && sig_fired() == fired_a,
        b"L210\n"
    );
    // The queue still works: a fresh SIGPIPE reaches the handler exactly once.
    let wrc_a2 = unsafe { svc3(NR_WRITE, 0, &byte as *const u8 as u64, 1) };
    leg!(
        rep,
        wrc_a2 < 0 && sig_fired() == fired_a + 1 && sig_signo() == SIGPIPE,
        b"L211\n"
    );

    // Round B: the install-time proof.
    let fired_b = sig_fired();
    leg!(
        rep,
        svc4(NR_RT_SIGPROCMASK, SIG_BLOCK, &set as *const u64 as u64, 0, 8) == 0,
        b"L212\n"
    );
    let wrc_b = unsafe { svc3(NR_WRITE, 0, &byte as *const u8 as u64, 1) };
    // Pending, blocked, with the handler installed: not delivered yet.
    leg!(rep, wrc_b < 0 && sig_fired() == fired_b, b"L213\n");
    ksa = [SIG_IGN, 0, 0, 0];
    leg!(
        rep,
        svc4(NR_RT_SIGACTION, SIGPIPE, &ksa as *const u64 as u64, 0, 8) == 0,
        b"L214\n"
    );
    ksa = [handler_addr(), SA_RESTORER | SA_SIGINFO, restorer_addr(), 0];
    let _ = svc4(NR_RT_SIGACTION, SIGPIPE, &ksa as *const u64 as u64, 0, 8);
    let _ = svc4(NR_RT_SIGPROCMASK, SIG_UNBLOCK, &set as *const u64 as u64, 0, 8);
    // Nothing fired: the pending instance died at the SIG_IGN, not at the
    // unblock. (Delivery-time discard alone reads fired_b + 1 here.)
    leg!(rep, sig_fired() == fired_b, b"L215\n");
    let wrc_b2 = unsafe { svc3(NR_WRITE, 0, &byte as *const u8 as u64, 1) };
    leg!(
        rep,
        wrc_b2 < 0 && sig_fired() == fired_b + 1 && sig_signo() == SIGPIPE,
        b"L216\n"
    );

    // --- L217-L222: signal state across fork and exec is POSIX (task #127) ---
    //
    // (operator-voted 2026-08-17; scripture c484a7d1.) Set up three facts --
    // SIGPIPE ignored, SIGINT caught, SIGPIPE blocked -- then ask a forked
    // child and an exec'd child what they see. POSIX fork(2): all three
    // inherited. POSIX execve(2): SIG_IGN kept, the caught row back to
    // SIG_DFL, the mask kept. Before this chunk the fork child read all-SIG_DFL
    // with an empty mask, and the exec image lost SIG_IGN and the mask -- so
    // `nohup`, a non-interactive `cmd &`, and `trap '' PIPE; cmd | head` all
    // lost their immunity. The children report a WHICH-fact marker through fd
    // 20 (the report dup) and their exit status; the parent asserts the reap.
    // SIGPIPE is restored to the handler + unblocked afterwards -- the state
    // the socket legs below expect.
    ksa = [SIG_IGN, 0, 0, 0];
    leg!(
        rep,
        svc4(NR_RT_SIGACTION, SIGPIPE, &ksa as *const u64 as u64, 0, 8) == 0,
        b"L217\n"
    );
    ksa = [handler_addr(), SA_RESTORER | SA_SIGINFO, restorer_addr(), 0];
    leg!(
        rep,
        svc4(NR_RT_SIGACTION, SIGINT, &ksa as *const u64 as u64, 0, 8) == 0,
        b"L218\n"
    );
    set = bit(SIGPIPE);
    let _ = svc4(NR_RT_SIGPROCMASK, SIG_BLOCK, &set as *const u64 as u64, 0, 8);

    // The fork half: the child inherits all three.
    let fk = svc6(NR_CLONE, SIGCHLD, 0, 0, 0, 0, 0);
    if fk == 0 {
        svc3(NR_FCNTL, rep as u64, F_DUPFD, 20);
        linux_exit(sigstate_check(20, true))
    }
    leg!(rep, fk > 0, b"L219\n");
    let mut sst: i32 = -1;
    leg!(
        rep,
        wait4_r(fk as u64, &mut sst as *mut i32 as u64, 0) == fk
            && (sst & 0x7f) == 0 && ((sst >> 8) & 0xff) == 0,
        b"L220\n"
    );

    // The exec half: the re-execed image keeps SIG_IGN + the mask, loses the
    // handler.
    let ek = svc6(NR_CLONE, SIGCHLD, 0, 0, 0, 0, 0);
    if ek == 0 {
        svc3(NR_FCNTL, rep as u64, F_DUPFD, 20);
        let selfp = b"/bin/viv-pheno-probe\0";
        let c0 = b"viv-pheno-probe\0";
        let c1 = b"sigexec-child\0";
        let cargv: [u64; 3] = [c0.as_ptr() as u64, c1.as_ptr() as u64, 0];
        svc3(NR_EXECVE, selfp.as_ptr() as u64, cargv.as_ptr() as u64, 0);
        linux_exit(9)                      // only reachable if the exec FAILED
    }
    leg!(rep, ek > 0, b"L221\n");
    sst = -1;
    leg!(
        rep,
        wait4_r(ek as u64, &mut sst as *mut i32 as u64, 0) == ek
            && (sst & 0x7f) == 0 && ((sst >> 8) & 0xff) == 0,
        b"L222\n"
    );

    // Restore what the legs below expect: SIGPIPE caught + unblocked.
    ksa = [handler_addr(), SA_RESTORER | SA_SIGINFO, restorer_addr(), 0];
    let _ = svc4(NR_RT_SIGACTION, SIGPIPE, &ksa as *const u64 as u64, 0, 8);
    let _ = svc4(NR_RT_SIGPROCMASK, SIG_UNBLOCK, &set as *const u64 as u64, 0, 8);

    // --- L229-L232: SIG_DFL for a DEFAULT-IGNORE signal also purges (the
    // 7580c1f7 round, F1) -- Linux sig_handler_ignored covers SIG_DFL +
    // sig_kernel_ignore, and the shell's purge condition has that second
    // disjunct, which nothing else drives. Block SIGCHLD; a child exits (its
    // child_exit note is queued under SIG_DFL -- notes_post drops only
    // SIG_IGN); rt_sigaction(SIGCHLD, SIG_DFL) -> the purge; install a SIGCHLD
    // handler; unblock -> NOTHING fires. Then the POSITIVE CONTROL, one
    // variable away (no SIG_DFL install between the exit and the unblock): the
    // handler fires exactly once. Sabotage: drop the disjunct -> only L231 reddens.
    set = bit(SIGCHLD);
    let _ = svc4(NR_RT_SIGPROCMASK, SIG_BLOCK, &set as *const u64 as u64, 0, 8);
    let fired_c = sig_fired();
    let ck = svc6(NR_CLONE, SIGCHLD, 0, 0, 0, 0, 0);
    if ck == 0 {
        linux_exit(0)
    }
    leg!(rep, ck > 0, b"L229\n");
    sst = -1;
    let _ = wait4_r(ck as u64, &mut sst as *mut i32 as u64, 0);
    ksa = [SIG_DFL, 0, 0, 0];
    leg!(
        rep,
        svc4(NR_RT_SIGACTION, SIGCHLD, &ksa as *const u64 as u64, 0, 8) == 0,
        b"L230\n"
    );
    ksa = [handler_addr(), SA_RESTORER | SA_SIGINFO, restorer_addr(), 0];
    let _ = svc4(NR_RT_SIGACTION, SIGCHLD, &ksa as *const u64 as u64, 0, 8);
    let _ = svc4(NR_RT_SIGPROCMASK, SIG_UNBLOCK, &set as *const u64 as u64, 0, 8);
    leg!(rep, sig_fired() == fired_c, b"L231\n"); // the SIG_DFL install purged it
    let _ = svc4(NR_RT_SIGPROCMASK, SIG_BLOCK, &set as *const u64 as u64, 0, 8);
    let ck2 = svc6(NR_CLONE, SIGCHLD, 0, 0, 0, 0, 0);
    if ck2 == 0 {
        linux_exit(0)
    }
    sst = -1;
    let _ = wait4_r(ck2 as u64, &mut sst as *mut i32 as u64, 0);
    let _ = svc4(NR_RT_SIGPROCMASK, SIG_UNBLOCK, &set as *const u64 as u64, 0, 8);
    leg!(
        rep,
        sig_fired() == fired_c + 1 && sig_signo() == SIGCHLD,
        b"L232\n"
    );
    ksa = [SIG_DFL, 0, 0, 0]; // restore: SIGCHLD back to default
    let _ = svc4(NR_RT_SIGACTION, SIGCHLD, &ksa as *const u64 as u64, 0, 8);

    // --- L233-L236: fork() from INSIDE a handler, and the child RETURNS from
    // it (the d3a11c8e round's F1). Thylacine keeps the interrupted user
    // context kernel-side (the sigframe is written for reading; rt_sigreturn
    // restores from the per-Thread save block), so a child forked inside a
    // handler needs that block copied with the mask -- or its sigreturn is
    // refused and it runs on into the restorer's `brk #0`. POSIX permits
    // fork() in a handler (async-signal-safe); Linux's child just returns to
    // the interruption point off its copied user stack. Here: SIGPIPE raised
    // by the reader-less fd 0 write, the handler forks; BOTH processes return
    // from the handler and resume after the write; the child then exits 0 --
    // chosen because this leg needs clean-vs-failure, not a specific byte (#91
    // now preserves non-zero codes verbatim too) -- and the parent reaps
    // exactly a clean 0. Every failure reads 1: a refused sigreturn (the child
    // dies at `brk #0` -- a `snare:brk` user-fault line names it), or a child
    // that resumed with its store lost (it runs the parent's L234 and exits 1
    // with its own marker, which the parent re-emits below so joey shows the
    // CHILD's leg). Sabotage SF1 (drop the snapshot copy in rfork_internal):
    // L235 reddens; the parent's own return is unaffected.
    ksa = [fork_handler_addr(), SA_RESTORER | SA_SIGINFO, restorer_addr(), 0];
    leg!(
        rep,
        svc4(NR_RT_SIGACTION, SIGPIPE, &ksa as *const u64 as u64, 0, 8) == 0,
        b"L233\n"
    );
    let wrc_f = unsafe { svc3(NR_WRITE, 0, &byte as *const u8 as u64, 1) };
    if fih_am_child() != 0 {
        // The CHILD, back from its own handler return: the save block crossed.
        linux_exit(0)
    }
    leg!(rep, wrc_f < 0 && fih_child() > 0, b"L234\n"); // the handler ran + forked
    sst = -1;
    let wr = wait4_r(fih_child() as u64, &mut sst as *mut i32 as u64, 0);
    if !(wr == fih_child() && (sst & 0x7f) == 0 && ((sst >> 8) & 0xff) == 0) {
        // Re-emit the child's own marker if it left one (its handle shares
        // offset 0 with ours), so the log names the child's leg, not just ours.
        let mut cm: [u8; 5] = [0; 5];
        let _ = svc3(NR_LSEEK, rep as u64, 0, SEEK_SET);
        let _ = svc3(NR_READ, rep as u64, cm.as_mut_ptr() as u64, 5);
        let _ = svc3(NR_LSEEK, rep as u64, 0, SEEK_SET);
        if cm[0] == b'L' { leg!(rep, false, &cm[..]); }
        leg!(rep, false, b"L235\n");
    }
    ksa = [handler_addr(), SA_RESTORER | SA_SIGINFO, restorer_addr(), 0]; // SIGPIPE back to the counting handler
    leg!(
        rep,
        svc4(NR_RT_SIGACTION, SIGPIPE, &ksa as *const u64 as u64, 0, 8) == 0,
        b"L236\n"
    );

    // --- L237-L244: the handler-time mask discipline (Linux signal_delivered
    // + rt_sigreturn). While a handler runs, blocked = mask | sa_mask | sig
    // (sig omitted under SA_NODEFER); sigreturn puts the PRE-handler mask back,
    // undoing the handler's own rt_sigprocmask; an exec from inside the
    // handler inherits the handler-time mask; a fork from inside it gives the
    // child the handler-time mask AND a sigreturn that restores the saved one.
    // Delivery is unchanged (the in_handler guard still holds every note for
    // the handler's duration); what these witness is the mask a handler
    // OBSERVES and PASSES ON. The pre-handler mask is {SIGCHLD}, NON-ZERO on
    // purpose: a restore that puts back zero must not pass (L240/L243). sa_mask
    // = {SIGINT}; the handler blocks SIGWINCH; the signal is SIGPIPE via the
    // reader-less fd 0 -- four signals that each map to a note bit.
    // Sabotages: SM1 (no handler-time mask) -> L239/L242/L243; SM2 (no restore)
    // -> L240/L241/L244; SM3 (the fork copy skips note_saved_mask) -> L244.
    // The pre-handler mask is made EXACT first: L26 blocked SIGWINCH (the tty
    // family) and nothing since unblocked it, so a restore that put the tty
    // bit back was read as "the handler's block persisted" on the first boot
    // -- the fixture's premise, not the mechanism. Unblocked here, re-blocked
    // at the end so the legs below run under the state they always had.
    const SA_NODEFER: u64 = 0x4000_0000;
    set = bit(SIGWINCH);
    let _ = svc4(NR_RT_SIGPROCMASK, SIG_UNBLOCK, &set as *const u64 as u64, 0, 8);
    set = bit(SIGCHLD);
    let _ = svc4(NR_RT_SIGPROCMASK, SIG_BLOCK, &set as *const u64 as u64, 0, 8);
    let mut pre: u64 = 0;
    let _ = svc4(NR_RT_SIGPROCMASK, SIG_BLOCK, 0, &mut pre as *mut u64 as u64, 8);
    leg!(
        rep,
        (pre & bit(SIGCHLD)) != 0
            && (pre & (bit(SIGWINCH) | bit(SIGINT) | bit(SIGPIPE))) == 0,
        b"L237\n"                          // the premise, asserted, not assumed
    );
    mh_set_mode(0);
    ksa = [mask_handler_addr(), SA_RESTORER | SA_SIGINFO, restorer_addr(), bit(SIGINT)];
    leg!(
        rep,
        svc4(NR_RT_SIGACTION, SIGPIPE, &ksa as *const u64 as u64, 0, 8) == 0,
        b"L238\n"
    );
    let mh0 = mh_runs();
    let wrc_m = unsafe { svc3(NR_WRITE, 0, &byte as *const u8 as u64, 1) };
    let inside = mh_mask_in();
    leg!(
        rep,
        wrc_m < 0 && mh_runs() == mh0 + 1
            && (inside & bit(SIGPIPE)) != 0      // the delivered signal
            && (inside & bit(SIGINT)) != 0       // sa_mask
            && (inside & bit(SIGCHLD)) != 0,     // the pre-handler mask, kept
        b"L239\n"
    );
    let mut now: u64 = 0;
    let _ = svc4(NR_RT_SIGPROCMASK, SIG_BLOCK, 0, &mut now as *mut u64 as u64, 8);
    leg!(rep, (now & bit(SIGWINCH)) == 0, b"L240\n"); // the handler's own block, undone
    leg!(
        rep,
        (now & (bit(SIGPIPE) | bit(SIGINT))) == 0 && (now & bit(SIGCHLD)) != 0,
        b"L241\n"                                       // exactly the pre-handler mask
    );
    // SA_NODEFER: sa_mask still applied, the signal itself not.
    ksa = [mask_handler_addr(), SA_RESTORER | SA_SIGINFO | SA_NODEFER, restorer_addr(), bit(SIGINT)];
    let _ = svc4(NR_RT_SIGACTION, SIGPIPE, &ksa as *const u64 as u64, 0, 8);
    let wrc_n = unsafe { svc3(NR_WRITE, 0, &byte as *const u8 as u64, 1) };
    let inside_n = mh_mask_in();
    leg!(
        rep,
        wrc_n < 0 && (inside_n & bit(SIGINT)) != 0 && (inside_n & bit(SIGPIPE)) == 0,
        b"L242\n"
    );
    // exec from INSIDE the handler: the image inherits mask | sa_mask | sig,
    // plus the handler's own block (Linux keeps the current blocked set across
    // execve). The child forks first so the parent survives its own exec.
    ksa = [mask_handler_addr(), SA_RESTORER | SA_SIGINFO, restorer_addr(), bit(SIGINT)];
    let _ = svc4(NR_RT_SIGACTION, SIGPIPE, &ksa as *const u64 as u64, 0, 8);
    let xk = svc6(NR_CLONE, SIGCHLD, 0, 0, 0, 0, 0);
    if xk == 0 {
        svc3(NR_FCNTL, rep as u64, F_DUPFD, 20);
        mh_set_mode(2);
        let _ = svc3(NR_WRITE, 0, &byte as *const u8 as u64, 1);
        linux_exit(1)                      // the handler did not run / exec failed
    }
    sst = -1;
    let xr = wait4_r(xk as u64, &mut sst as *mut i32 as u64, 0);
    if !(xk > 0 && xr == xk && (sst & 0x7f) == 0 && ((sst >> 8) & 0xff) == 0) {
        let mut cm: [u8; 5] = [0; 5];
        let _ = svc3(NR_LSEEK, rep as u64, 0, SEEK_SET);
        let _ = svc3(NR_READ, rep as u64, cm.as_mut_ptr() as u64, 5);
        let _ = svc3(NR_LSEEK, rep as u64, 0, SEEK_SET);
        if cm[0] == b'L' { leg!(rep, false, &cm[..]); }
        leg!(rep, false, b"L243\n");
    }
    // fork from INSIDE the handler: the child returns through ITS sigreturn and
    // must read the PRE-handler mask -- the snapshot's mask half crossed the
    // fork (SIGCHLD set; SIGPIPE/SIGINT/SIGWINCH clear).
    mh_set_mode(1);
    let _ = unsafe { svc3(NR_WRITE, 0, &byte as *const u8 as u64, 1) };
    if mh_am_child() != 0 {
        let mut cmask: u64 = 0;
        let _ = svc4(NR_RT_SIGPROCMASK, SIG_BLOCK, 0, &mut cmask as *mut u64 as u64, 8);
        if (cmask & bit(SIGCHLD)) != 0
            && (cmask & (bit(SIGPIPE) | bit(SIGINT) | bit(SIGWINCH))) == 0
        {
            linux_exit(0)
        }
        let _ = svc3(NR_LSEEK, rep as u64, 0, SEEK_SET);
        let m = b"L244\n";
        let _ = svc3(NR_WRITE, rep as u64, m.as_ptr() as u64, m.len() as u64);
        linux_exit(1)
    }
    sst = -1;
    let kr = wait4_r(mh_child() as u64, &mut sst as *mut i32 as u64, 0);
    if !(mh_child() > 0 && kr == mh_child() && (sst & 0x7f) == 0 && ((sst >> 8) & 0xff) == 0) {
        let mut cm: [u8; 5] = [0; 5];
        let _ = svc3(NR_LSEEK, rep as u64, 0, SEEK_SET);
        let _ = svc3(NR_READ, rep as u64, cm.as_mut_ptr() as u64, 5);
        let _ = svc3(NR_LSEEK, rep as u64, 0, SEEK_SET);
        if cm[0] == b'L' { leg!(rep, false, &cm[..]); }
        leg!(rep, false, b"L244\n");
    }
    mh_set_mode(0);
    // Restore what the legs below expect: SIGPIPE on the counting handler +
    // unblocked; SIGCHLD back to its counting handler and unblocked -- via a
    // SIG_DFL install first, which purges the child_exit notes the reaps above
    // queued under the block (L231's mechanism), so nothing fires late.
    ksa = [handler_addr(), SA_RESTORER | SA_SIGINFO, restorer_addr(), 0];
    let _ = svc4(NR_RT_SIGACTION, SIGPIPE, &ksa as *const u64 as u64, 0, 8);
    ksa = [SIG_DFL, 0, 0, 0];
    let _ = svc4(NR_RT_SIGACTION, SIGCHLD, &ksa as *const u64 as u64, 0, 8);
    ksa = [handler_addr(), SA_RESTORER | SA_SIGINFO, restorer_addr(), 0];
    let _ = svc4(NR_RT_SIGACTION, SIGCHLD, &ksa as *const u64 as u64, 0, 8);
    set = bit(SIGCHLD) | bit(SIGINT) | bit(SIGPIPE);
    let _ = svc4(NR_RT_SIGPROCMASK, SIG_UNBLOCK, &set as *const u64 as u64, 0, 8);
    set = bit(SIGWINCH);                   // back to L26's state for the legs below
    let _ = svc4(NR_RT_SIGPROCMASK, SIG_BLOCK, &set as *const u64 as u64, 0, 8);

    // --- V-5a: sockets -----------------------------------------------------
    // With `net` the container's manifest grants /net, so these run against the LIVE
    // netd through the guest's own territory -- which is the point: a translated
    // socket call reaches exactly what this Proc could reach by opening /net
    // by hand (I-43), and nothing more.

    // The argument domain, refused BEFORE anything touches /net. Each errno is
    // one a Linux program acts on differently, so collapsing them to EINVAL
    // would change behaviour, not just the message.
    leg!(
        rep,
        svc3(NR_SOCKET, AF_INET6, SOCK_STREAM, 0) == -EAFNOSUPPORT,
        b"L39\n"
    );
    leg!(
        rep,
        svc3(NR_SOCKET, AF_INET, SOCK_SEQPACKET, 0) == -EPROTONOSUPPORT,
        b"L40\n"
    );
    // 127.0.0.1:9 (discard), for connect(). sockaddr_in: family LE, port NETWORK
    // order, then the four address octets.
    let sa: [u8; 16] = [
        AF_INET as u8, 0, // sin_family
        0, 9, // sin_port = 9, network order
        127, 0, 0, 1, // sin_addr
        0, 0, 0, 0, 0, 0, 0, 0,
    ];
    const NR_DUP: u64 = 23;
    const F_GETFL: u64 = 3;
    if net {
        // N-1a: SOCK_NONBLOCK/SOCK_CLOEXEC are ADMITTED now (musl's DNS socket asks
        // for both). The flags are applied to the ctl fd -- a nonblock socket gets
        // EAGAIN, an un-cloexec'd one leaks across exec -- rather than refused.
        // socket() with them succeeds; close the fd so the leg leaks nothing.
        let nbfd = svc3(NR_SOCKET, AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
        leg!(rep, nbfd >= 0, b"L41\n");
        if nbfd >= 0 {
            svc3(NR_CLOSE, nbfd as u64, 0, 0);
        }

        // A real UDP socket. UDP is the deterministic choice: netd's udp_connect
        // binds a local port and records the remote with NO handshake, so this
        // proves the whole path without needing a peer or a live network.
        let sfd = svc3(NR_SOCKET, AF_INET, SOCK_DGRAM, 0);
        leg!(rep, sfd >= 0, b"L42\n");

        // The fd currently denotes the connection's `ctl` file. Record its qid.
        let mut cst = core::mem::zeroed::<LinuxStat>();
        leg!(
            rep,
            svc3(NR_FSTAT, sfd as u64, &mut cst as *mut LinuxStat as u64, 0) == 0,
            b"L43\n"
        );
        let ctl_ino = cst.st_ino;

        leg!(
            rep,
            svc3(NR_CONNECT, sfd as u64, sa.as_ptr() as u64, sa.len() as u64) == 0,
            b"L44\n"
        );

        // THE FD IDENTITY CHANGE, observed. The same fd number now denotes the
        // connection's `data` file -- a DIFFERENT object with a different qid. This
        // is the mechanism the whole design rests on: after this point read/write
        // on this fd are untranslated T1 rows on an ordinary Spoor.
        let mut dst = core::mem::zeroed::<LinuxStat>();
        leg!(
            rep,
            svc3(NR_FSTAT, sfd as u64, &mut dst as *mut LinuxStat as u64, 0) == 0,
            b"L45\n"
        );
        leg!(rep, dst.st_ino != ctl_ino, b"L46\n");

        // A second connect is EISCONN, which means the socktab state advanced --
        // not merely that the fd changed.
        leg!(
            rep,
            svc3(NR_CONNECT, sfd as u64, sa.as_ptr() as u64, sa.len() as u64) == -EISCONN,
            b"L47\n"
        );

        // connect() on an fd that is not a socket is ENOTSOCK, not a dial written
        // to some unrelated file.
        leg!(
            rep,
            svc3(NR_CONNECT, rep as u64, sa.as_ptr() as u64, sa.len() as u64) == -ENOTSOCK,
            b"L48\n"
        );

        // THE CLOSE HOOK, live. Close the socket, then confirm the fd index no
        // longer resolves to a socket. Without the hook the entry would survive,
        // and a later connect() on whatever reused this index would dial a
        // stranger's connection. EBADF, not ENOTSOCK: the socket arms split the
        // two the way Linux does (a closed fd fails the fd lookup first), and the
        // split keeps the discrimination -- the row is consulted BEFORE the fd
        // liveness, so a surviving stale row would make connect proceed, never
        // answer EBADF.
        leg!(rep, svc3(NR_CLOSE, sfd as u64, 0, 0) == 0, b"L49\n");
        leg!(
            rep,
            svc3(NR_CONNECT, sfd as u64, sa.as_ptr() as u64, sa.len() as u64) == -EBADF,
            b"L50\n"
        );

        // And the table recycles: a fresh socket still works after the close.
        let sfd2 = svc3(NR_SOCKET, AF_INET, SOCK_DGRAM, 0);
        leg!(rep, sfd2 >= 0, b"L51\n");
        leg!(rep, svc3(NR_CLOSE, sfd2 as u64, 0, 0) == 0, b"L52\n");

        // --- V-5b: the server path ---------------------------------------------
        // THE WHOLE ROUND-TRIP RUNS IN THIS ONE SINGLE-THREADED PROCESS, which is
        // not a shortcut but the only shape available: a PHENO_LINUX Proc cannot
        // spawn a peer THREAD (the clone row admits the fork and vfork shapes only,
        // never CLONE_THREAD -- #158; and it CAN fork since L-6a, which this comment
        // used to deny). A forked child would be a separate Proc with its own
        // socktab, so it could not serve as the peer this leg would need. It works
        // because TCP establishes in netd's STACK, not in accept(): the client's
        // connect() completes the handshake against the announced listener, and
        // the server's accept() then finds the connection already waiting. That is
        // exactly what a listen backlog is.

        // The refusals first, none of which touch /net.
        leg!(rep, svc3(NR_BIND, rep as u64, 0, 0) == -ENOTSOCK, b"L53\n");
        leg!(rep, svc3(NR_LISTEN, rep as u64, 1, 0) == -ENOTSOCK, b"L54\n");
        leg!(rep, svc3(NR_ACCEPT, rep as u64, 0, 0) == -ENOTSOCK, b"L55\n");

        // A UDP socket cannot listen: netd's walk has no `listen` file outside
        // /net/tcp, and ctl_announce refuses a non-TCP slot outright.
        let ufd = svc3(NR_SOCKET, AF_INET, SOCK_DGRAM, 0);
        leg!(rep, ufd >= 0, b"L56\n");
        leg!(rep, svc3(NR_LISTEN, ufd as u64, 1, 0) == -EOPNOTSUPP, b"L57\n");
        leg!(rep, svc3(NR_CLOSE, ufd as u64, 0, 0) == 0, b"L58\n");

        // The server. bind() is REMEMBERED, not written -- netd has no bind verb,
        // so nothing has reached it yet at this point.
        let srv = svc3(NR_SOCKET, AF_INET, SOCK_STREAM, 0);
        leg!(rep, srv >= 0, b"L59\n");

        // An unbound TCP socket cannot listen either: Linux would auto-bind an
        // ephemeral port, netd's announce parser rejects port 0, and inventing one
        // would be a translation the guest did not ask for. So it DECLINES.
        leg!(rep, svc3(NR_LISTEN, srv as u64, 1, 0) == -EOPNOTSUPP, b"L60\n");

        // 127.0.0.1:7789. The address must be EXPLICIT loopback, not INADDR_ANY:
        // netd migrates an explicitly-announced 127.x listener onto its loopback
        // stack, while a `*` listener stays on the NIC and never sees this
        // connect. The wildcard/concrete split in the announce builder is what
        // makes that reachable.
        let srv_sa: [u8; 16] = [
            AF_INET as u8, 0, // sin_family
            0x1E, 0x6D, // sin_port = 7789, network order
            127, 0, 0, 1, // sin_addr
            0, 0, 0, 0, 0, 0, 0, 0,
        ];
        leg!(
            rep,
            svc3(NR_BIND, srv as u64, srv_sa.as_ptr() as u64, srv_sa.len() as u64) == 0,
            b"L61\n"
        );

        // accept() before listen() is EINVAL -- and, critically, does NOT block.
        leg!(rep, svc3(NR_ACCEPT, srv as u64, 0, 0) == -22, b"L62\n");

        leg!(rep, svc3(NR_LISTEN, srv as u64, 1, 0) == 0, b"L63\n");
        // A repeat listen() is a POSIX success, not an error.
        leg!(rep, svc3(NR_LISTEN, srv as u64, 5, 0) == 0, b"L64\n");

        // accept4 with flags is REFUSED for the same reason socket() refuses
        // SOCK_NONBLOCK: a guest that asked for a non-blocking accepted socket and
        // got a blocking one blocks where it expected EAGAIN.
        leg!(
            rep,
            svc4(NR_ACCEPT4, srv as u64, 0, 0, SOCK_NONBLOCK) == -22,
            b"L65\n"
        );

        // The client. A CONSTRAINED bind before connect() must be DECLINED rather
        // than silently ignored: netd's dial verb carries only the remote endpoint,
        // so honouring a source port is impossible and pretending to would be the
        // mistranslation the argument domain forbids.
        let cbad = svc3(NR_SOCKET, AF_INET, SOCK_STREAM, 0);
        leg!(rep, cbad >= 0, b"L66\n");
        let cb_sa: [u8; 16] = [AF_INET as u8, 0, 0x30, 0x39, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0];
        leg!(
            rep,
            svc3(NR_BIND, cbad as u64, cb_sa.as_ptr() as u64, cb_sa.len() as u64) == 0,
            b"L67\n"
        );
        leg!(
            rep,
            svc3(NR_CONNECT, cbad as u64, srv_sa.as_ptr() as u64, srv_sa.len() as u64)
                == -EOPNOTSUPP,
            b"L68\n"
        );
        leg!(rep, svc3(NR_CLOSE, cbad as u64, 0, 0) == 0, b"L69\n");

        // The real client. This connect completes the handshake against the
        // listener, so the server's accept below has a connection waiting.
        let cli = svc3(NR_SOCKET, AF_INET, SOCK_STREAM, 0);
        leg!(rep, cli >= 0, b"L70\n");
        leg!(
            rep,
            svc3(NR_CONNECT, cli as u64, srv_sa.as_ptr() as u64, srv_sa.len() as u64) == 0,
            b"L71\n"
        );

        // THE ACCEPT. Returns a NEW fd -- unlike connect, which swaps in place --
        // and fills the peer address as a value-result parameter.
        let mut peer: [u8; 16] = [0xAA; 16];
        // NOT 16. addrlen is value-result, so seeding it with the answer would make
        // the "plen == 16" leg below satisfiable by a kernel that never writes it.
        // 0xFFFF is a large-enough capacity for the full copy AND a value only the
        // kernel can turn into 16.
        let mut plen: u32 = 0xFFFF;
        let afd = svc3(
            NR_ACCEPT,
            srv as u64,
            peer.as_mut_ptr() as u64,
            &mut plen as *mut u32 as u64,
        );
        leg!(rep, afd >= 0, b"L72\n");
        leg!(rep, afd != srv && afd != cli, b"L73\n");
        // The peer address was written: AF_INET, and the loopback address the
        // client dialled from. Its PORT is ephemeral, so only the family and
        // address are asserted -- asserting a port netd chose would be asserting
        // netd's allocator, not this translation.
        leg!(rep, plen == 16, b"L74\n");
        leg!(rep, peer[0] == AF_INET as u8 && peer[1] == 0, b"L75\n");
        leg!(
            rep,
            peer[4] == 127 && peer[5] == 0 && peer[6] == 0 && peer[7] == 1,
            b"L76\n"
        );

        // THE BYTES CROSS. Both fds now denote `data` files, so these are
        // untranslated T1 read/write -- which is the point of the whole design:
        // once a socket is connected, the hot path has no socket code in it.
        let msg = b"v5b";
        leg!(
            rep,
            svc3(NR_WRITE, cli as u64, msg.as_ptr() as u64, msg.len() as u64) == 3,
            b"L77\n"
        );
        let mut got = [0u8; 8];
        let n = svc3(NR_READ, afd as u64, got.as_mut_ptr() as u64, got.len() as u64);
        leg!(rep, n == 3, b"L78\n");
        leg!(rep, got[0] == b'v' && got[1] == b'5' && got[2] == b'b', b"L79\n");

        // And back the other way, so the accepted fd is proven writable too.
        let msg2 = b"ok";
        leg!(
            rep,
            svc3(NR_WRITE, afd as u64, msg2.as_ptr() as u64, msg2.len() as u64) == 2,
            b"L80\n"
        );
        let mut got2 = [0u8; 8];
        let n2 = svc3(NR_READ, cli as u64, got2.as_mut_ptr() as u64, got2.len() as u64);
        leg!(rep, n2 == 2, b"L81\n");
        leg!(rep, got2[0] == b'o' && got2[1] == b'k', b"L82\n");

        // --- the socktab across images (operator-voted A, 2026-08-18: COPY at
        // fork, ALIAS on dup/dup3/F_DUPFD; VIVARIUM 5.5.2) ------------------------
        // fork -> the CHILD serves the accepted connection. `afd` is a socket to
        // the child only if fork COPIED its row: listen() on a tracked CONNECTED
        // fd answers EINVAL (L83's idiom below), on an untracked one ENOTSOCK --
        // and read/write cannot tell the two apart (T1 rows on a real Spoor),
        // which is why the listen probe is the discriminator. The child then
        // writes on it and the parent reads the bytes off `cli`: the
        // accept-then-fork server shape, end to end. The child's exit status is
        // the verdict; its own table dies with it.
        let fk2 = svc6(NR_CLONE, SIGCHLD, 0, 0, 0, 0, 0);
        if fk2 == 0 {
            let tracked = svc3(NR_LISTEN, afd as u64, 1, 0) == -22;
            let m3 = b"fk";
            let wrote = svc3(NR_WRITE, afd as u64, m3.as_ptr() as u64, m3.len() as u64) == 2;
            linux_exit(if tracked && wrote { 0 } else { 1 })
        }
        leg!(rep, fk2 > 0, b"L257\n");
        let mut fst: i32 = -1;
        leg!(
            rep,
            wait4_r(fk2 as u64, &mut fst as *mut i32 as u64, 0) == fk2
                && (fst & 0x7f) == 0 && ((fst >> 8) & 0xff) == 0,
            b"L258\n"
        );
        let mut got3 = [0u8; 8];
        leg!(
            rep,
            svc3(NR_READ, cli as u64, got3.as_mut_ptr() as u64, got3.len() as u64) == 2
                && got3[0] == b'f' && got3[1] == b'k',
            b"L259\n"
        );
        // The parent's own row survived the child's exit: the child's table was
        // its own copy, so its death dropped ITS rows, not ours.
        leg!(rep, svc3(NR_LISTEN, afd as u64, 1, 0) == -22, b"L260\n");

        // dup(): the alias is a tracked socket; closing it leaves the original
        // (each alias carries its own row, so the close hook drops only its own).
        let d1 = svc3(NR_DUP, afd as u64, 0, 0);
        leg!(rep, d1 >= 0 && d1 != afd, b"L261\n");
        leg!(rep, svc3(NR_LISTEN, d1 as u64, 1, 0) == -22, b"L262\n");
        leg!(rep, svc3(NR_CLOSE, d1 as u64, 0, 0) == 0, b"L263\n");
        leg!(rep, svc3(NR_LISTEN, afd as u64, 1, 0) == -22, b"L264\n");
        // dup3(): the inetd idiom, dup2(connfd, N) onto a fixed number (29: above
        // every fd this probe holds).
        leg!(rep, svc3(NR_DUP3, afd as u64, 29, 0) == 29, b"L265\n");
        leg!(rep, svc3(NR_LISTEN, 29, 1, 0) == -22, b"L266\n");
        leg!(rep, svc3(NR_CLOSE, 29, 0, 0) == 0, b"L267\n");
        // F_DUPFD: the same rule through fcntl.
        let d3 = svc3(NR_FCNTL, afd as u64, F_DUPFD, 30);
        leg!(rep, d3 >= 30, b"L268\n");
        leg!(rep, svc3(NR_LISTEN, d3 as u64, 1, 0) == -22, b"L269\n");
        leg!(rep, svc3(NR_CLOSE, d3 as u64, 0, 0) == 0, b"L270\n");
        leg!(rep, svc3(NR_LISTEN, afd as u64, 1, 0) == -22, b"L271\n");

        // The accepted fd IS a tracked socket, in CONNECTED state. EINVAL (a
        // connected socket cannot listen) rather than ENOTSOCK (no entry at all)
        // is what distinguishes the two -- and it is the ONLY leg that would catch
        // accept() forgetting to claim its socktab entry, since read/write on the
        // returned fd work either way (they are untranslated T1 rows on a real
        // Spoor, indifferent to whether the socket table knows about it).
        leg!(rep, svc3(NR_LISTEN, afd as u64, 1, 0) == -22, b"L83\n");

        // The listener SURVIVED the accept -- netd re-armed N with a fresh socket
        // during the swap, so it is still ANNOUNCED. If accept had consumed the
        // listener, a server could accept exactly one connection ever.
        leg!(rep, svc3(NR_LISTEN, srv as u64, 1, 0) == 0, b"L84\n");

        // ...and prove it by ACCEPTING A SECOND CONNECTION, which is the claim
        // `listen() == 0` only gestures at: that asserts the socktab state, this
        // asserts netd actually re-armed the listening socket.
        let cli2 = svc3(NR_SOCKET, AF_INET, SOCK_STREAM, 0);
        leg!(rep, cli2 >= 0, b"L85\n");
        leg!(
            rep,
            svc3(NR_CONNECT, cli2 as u64, srv_sa.as_ptr() as u64, srv_sa.len() as u64) == 0,
            b"L86\n"
        );

        // A SHORT addrlen, to pin the value-result truncation: the address is
        // clipped to the caller's buffer, but *addrlen reports the FULL size, so a
        // Linux caller can tell it was truncated. Byte 8 must stay untouched.
        let mut peer2: [u8; 16] = [0xBB; 16];
        let mut plen2: u32 = 8;
        let afd2 = svc3(
            NR_ACCEPT,
            srv as u64,
            peer2.as_mut_ptr() as u64,
            &mut plen2 as *mut u32 as u64,
        );
        leg!(rep, afd2 >= 0, b"L87\n");
        leg!(rep, plen2 == 16, b"L88\n");
        leg!(rep, peer2[0] == AF_INET as u8 && peer2[4] == 127, b"L89\n");
        leg!(rep, peer2[8] == 0xBB, b"L90\n");
        leg!(rep, svc3(NR_CLOSE, afd2 as u64, 0, 0) == 0, b"L91\n");
        leg!(rep, svc3(NR_CLOSE, cli2 as u64, 0, 0) == 0, b"L92\n");

        leg!(rep, svc3(NR_CLOSE, afd as u64, 0, 0) == 0, b"L93\n");
        leg!(rep, svc3(NR_CLOSE, cli as u64, 0, 0) == 0, b"L94\n");
        leg!(rep, svc3(NR_CLOSE, srv as u64, 0, 0) == 0, b"L95\n");
        // The close hook covers the accepted fd too: its socktab entry was claimed
        // by accept(), so it must be released by close() like any other. Paired
        // with L83, this brackets the entry's whole life: EINVAL while open,
        // EBADF once closed (a surviving stale row would answer EINVAL again --
        // the row is consulted before the fd liveness -- so EBADF is the drop).
        leg!(rep, svc3(NR_LISTEN, afd as u64, 1, 0) == -EBADF, b"L96\n");
    } else {
        // No /net: socket() says so, which is also what shows that this container has none,
        // and a file is still no socket.
        leg!(
            rep,
            svc3(NR_SOCKET, AF_INET, SOCK_STREAM, 0) == NEG_ENOENT
                && svc3(NR_SOCKET, AF_INET, SOCK_DGRAM, 0) == NEG_ENOENT,
            b"L377\n"
        );
        leg!(
            rep,
            svc3(NR_CONNECT, rep as u64, sa.as_ptr() as u64, sa.len() as u64) == -ENOTSOCK
                && svc3(NR_BIND, rep as u64, 0, 0) == -ENOTSOCK
                && svc3(NR_LISTEN, rep as u64, 1, 0) == -ENOTSOCK
                && svc3(NR_ACCEPT, rep as u64, 0, 0) == -ENOTSOCK,
            b"L378\n"
        );
        // A second number for a file has the file's mode, and once it is closed the calls for
        // sockets say that there is no such descriptor, not that it is no socket.
        let d = svc3(NR_DUP, rep as u64, 0, 0);
        leg!(
            rep,
            d >= 0
                && d != rep
                && svc3(NR_FCNTL, d as u64, F_GETFL, 0) == O_WRONLY as i64
                && svc3(NR_CLOSE, d as u64, 0, 0) == 0
                && svc3(NR_CONNECT, d as u64, sa.as_ptr() as u64, sa.len() as u64) == -EBADF
                && svc3(NR_LISTEN, d as u64, 1, 0) == -EBADF,
            b"L379\n"
        );
    }

    // --- two readers blocked on ONE empty pipe (the shared-Spoor sleeper) ---
    // Every pipe end a fork or dup hands out is the SAME kernel object, so
    // two children blocked in read() on one empty pipe are two sleepers on
    // one ring -- a jobserver, a prefork pool. The kernel's per-direction
    // Rendez was single-waiter and the second sleeper EXTINCTED it (an
    // unprivileged crash); the multi-waiter rewrite lets both sleep. Each
    // child closes its write-end copy first (else the pipe can never EOF),
    // then blocks; the parent lets them settle, writes 2 bytes (exactly one
    // child gets them), closes its write end (the other gets EOF), and reaps
    // both. A child exits 0 on either outcome and 1 on anything else; the
    // verdict is the two statuses. Pre-fix this leg never returned.
    let mut pp: [i32; 2] = [-1, -1];
    leg!(rep, svc3(NR_PIPE2, pp.as_mut_ptr() as u64, 0, 0) == 0, b"L272\n");
    let (prd, pwr) = (pp[0] as u64, pp[1] as u64);
    let mut kids: [i64; 2] = [0, 0];
    for k in 0..2 {
        let f = svc6(NR_CLONE, SIGCHLD, 0, 0, 0, 0, 0);
        if f == 0 {
            let _ = svc3(NR_CLOSE, pwr, 0, 0);
            let mut b = [0u8; 4];
            let n = svc3(NR_READ, prd, b.as_mut_ptr() as u64, b.len() as u64);
            let ok = (n == 2 && b[0] == b'p' && b[1] == b'q') || n == 0;
            linux_exit(if ok { 0 } else { 1 })
        }
        kids[k] = f;
    }
    leg!(rep, kids[0] > 0 && kids[1] > 0, b"L273\n");
    // Let both children reach their blocking read (ppoll with no fds is the
    // phenotype's sleep). Not load-bearing for the post-fix verdict; it is
    // what made the pre-fix extinction deterministic.
    let ts: [i64; 2] = [0, 200_000_000];
    let _ = svc4(NR_PPOLL, 0, 0, ts.as_ptr() as u64, 0);
    let two = b"pq";
    leg!(rep, svc3(NR_WRITE, pwr, two.as_ptr() as u64, 2) == 2, b"L274\n");
    leg!(rep, svc3(NR_CLOSE, pwr, 0, 0) == 0, b"L275\n");
    for k in 0..2 {
        let mut st: i32 = -1;
        leg!(
            rep,
            wait4_r(kids[k] as u64, &mut st as *mut i32 as u64, 0) == kids[k]
                && (st & 0x7f) == 0 && ((st >> 8) & 0xff) == 0,
            b"L276\n"
        );
    }
    leg!(rep, svc3(NR_CLOSE, prd, 0, 0) == 0, b"L277\n");

    // --- V-5c: readiness ----------------------------------------------------
    // A Linux `struct pollfd` -- and the native one is byte-identical, which is
    // why only the FD needs translating.
    #[repr(C)]
    #[derive(Clone, Copy)]
    struct PollFd {
        fd: i32,
        events: i16,
        revents: i16,
    }
    const POLLIN: i16 = 0x001;
    const POLLOUT: i16 = 0x004;

    // The argument domain first, since these need no sockets at all. Each is a
    // shape this kernel cannot serve, and each says so with its own code.
    let mut pfd = [PollFd { fd: rep as i32, events: POLLIN, revents: 0 }];
    let ts_zero: [i64; 2] = [0, 0];

    // nfds == 0 is Linux for "sleep for the timeout", and it is SERVED -- this
    // leg asserted -ENOSYS until V-5c-2 taught the zero-fd forms to route to a
    // real timed sleep. A zero timeout makes it a no-op that returns 0.
    //
    // THIS LEG PROVES PLUMBING, NOT BEHAVIOUR: a kernel that returned 0 without
    // ever waiting would pass it, because nothing here can read a clock (the
    // phenotype has no clock_gettime row). That the sleep actually SLEEPS is
    // measured in `poll.sleep_for_waits`, where timer_now_ns() is reachable.
    leg!(
        rep,
        svc6(NR_PPOLL, pfd.as_mut_ptr() as u64, 0, ts_zero.as_ptr() as u64, 0, 8, 0) == 0,
        b"L97\n"
    );
    // One entry more than there can be descriptors: EINVAL, before any is read.
    leg!(
        rep,
        svc6(NR_PPOLL, pfd.as_mut_ptr() as u64, 1025, ts_zero.as_ptr() as u64, 0, 8, 0) == -22,
        b"L98\n"
    );
    // A mask with a zero timeout changes nothing about the answer. What the mask
    // does is L359 on; a size is only looked at beside a mask, as Linux's
    // set_user_sigmask has it.
    let sigmask: [u64; 1] = [0];
    leg!(
        rep,
        svc6(
            NR_PPOLL,
            pfd.as_mut_ptr() as u64,
            1,
            ts_zero.as_ptr() as u64,
            sigmask.as_ptr() as u64,
            8,
            0
        ) == 1
            && svc6(NR_PPOLL, pfd.as_mut_ptr() as u64, 1, ts_zero.as_ptr() as u64,
                    sigmask.as_ptr() as u64, 4, 0) == -22
            && svc6(NR_PPOLL, pfd.as_mut_ptr() as u64, 1, ts_zero.as_ptr() as u64, 0, 4, 0) == 1,
        b"L99\n"
    );
    // A malformed timespec is Linux's own EINVAL, not ours.
    let ts_bad: [i64; 2] = [0, 1_000_000_000];
    leg!(
        rep,
        svc6(NR_PPOLL, pfd.as_mut_ptr() as u64, 1, ts_bad.as_ptr() as u64, 0, 8, 0) == -22,
        b"L100\n"
    );

    // A NON-socket fd passes through untranslated. The report file is a regular
    // file, and a regular file is always ready -- so this also proves the
    // translation is not applied indiscriminately.
    pfd[0] = PollFd { fd: rep as i32, events: POLLIN, revents: 0 };
    leg!(
        rep,
        svc6(NR_PPOLL, pfd.as_mut_ptr() as u64, 1, ts_zero.as_ptr() as u64, 0, 8, 0) == 1,
        b"L101\n"
    );
    leg!(rep, pfd[0].revents & POLLIN != 0, b"L102\n");
    // ...and the caller's own fd number came back unchanged. The kernel polled a
    // different handle underneath; if that leaked into the array the guest would
    // be holding a readiness-file fd where it wrote a socket.
    leg!(rep, i64::from(pfd[0].fd) == rep, b"L103\n");

    if net {
        // Now the real thing: a fresh server + client pair, polled at both ends.
        let srv3 = svc3(NR_SOCKET, AF_INET, SOCK_STREAM, 0);
        leg!(rep, srv3 >= 0, b"L104\n");
        // A DIFFERENT port from the V-5b pair above (7789): those listeners are
        // closed by now, but netd's announce would refuse a live collision, and a
        // port clash would read as a poll bug rather than the setup error it is.
        let srv3_sa: [u8; 16] = [
            AF_INET as u8, 0, // sin_family
            0x1E, 0x6C, // sin_port = 7788, network order
            127, 0, 0, 1, // sin_addr
            0, 0, 0, 0, 0, 0, 0, 0,
        ];
        leg!(
            rep,
            svc3(NR_BIND, srv3 as u64, srv3_sa.as_ptr() as u64, srv3_sa.len() as u64) == 0,
            b"L105\n"
        );
        leg!(rep, svc3(NR_LISTEN, srv3 as u64, 1, 0) == 0, b"L106\n");

        // THE #220 LEG, half one: an announced listener with NO call pending must
        // NOT report POLLIN. If it did, a select()-loop server would spin calling
        // accept() on nothing.
        //
        // ON ITS OWN THIS LEG PROVES NOTHING -- a kernel that never reported
        // readiness for anything would pass it. It is meaningful only PAIRED with
        // L110 below, which shows the same fd DOES report POLLIN once a call
        // arrives: together they say the signal fires when it should and not when
        // it should not. (A real timeout, not zero: a zero-timeout call is answered
        // by netd's snapshot alone, and only a call that waits also shows that no
        // arm wakes it with a false "ready".)
        let ts_200ms: [i64; 2] = [0, 200_000_000];
        pfd[0] = PollFd { fd: srv3 as i32, events: POLLIN, revents: 0 };
        leg!(
            rep,
            svc6(NR_PPOLL, pfd.as_mut_ptr() as u64, 1, ts_200ms.as_ptr() as u64, 0, 8, 0) == 0,
            b"L107\n"
        );

        let cli3 = svc3(NR_SOCKET, AF_INET, SOCK_STREAM, 0);
        leg!(rep, cli3 >= 0, b"L108\n");
        leg!(
            rep,
            svc3(NR_CONNECT, cli3 as u64, srv3_sa.as_ptr() as u64, srv3_sa.len() as u64) == 0,
            b"L109\n"
        );

        // THE #220 LEG, half two, and the reason this chunk touches netd at all.
        // POSIX defines POLLIN on a listener as "a connection is pending -- accept
        // will not block". netd computed readiness from can_recv(), which is false
        // for a listening socket in EVERY state, so this returned 0 forever while a
        // real client sat connected. A server that polls before accepting -- the
        // whole point of poll -- could never learn it had a caller.
        let ts_2s: [i64; 2] = [2, 0];
        pfd[0] = PollFd { fd: srv3 as i32, events: POLLIN, revents: 0 };
        leg!(
            rep,
            svc6(NR_PPOLL, pfd.as_mut_ptr() as u64, 1, ts_2s.as_ptr() as u64, 0, 8, 0) == 1,
            b"L110\n"
        );
        leg!(rep, pfd[0].revents & POLLIN != 0, b"L111\n");

        let afd3 = svc3(NR_ACCEPT, srv3 as u64, 0, 0);
        leg!(rep, afd3 >= 0, b"L112\n");

        // POLLOUT FIRST, and the order is the point: an accepted socket is writable
        // at once, so this establishes that readiness for THIS fd is being answered
        // truthfully before anything below asks it to stay silent.
        //
        // It also pins the zero-timeout answer (task #98). The kernel asks netd for
        // a readiness snapshot, which netd answers at once, and decides only after
        // the answer is in, so a zero-timeout scan of a plainly writable socket
        // reports it writable although the call never waits. Answer that scan from
        // anything but the snapshot -- as the kernel did before, from a cache the
        // freshly opened `ready` fd did not have -- and this leg fails.
        pfd[0] = PollFd { fd: afd3 as i32, events: POLLOUT, revents: 0 };
        leg!(
            rep,
            svc6(NR_PPOLL, pfd.as_mut_ptr() as u64, 1, ts_zero.as_ptr() as u64, 0, 8, 0) == 1,
            b"L113\n"
        );
        leg!(rep, pfd[0].revents & POLLOUT != 0, b"L114\n");

        // NOW the silence means something. A connected socket with an empty receive
        // buffer must TIME OUT on POLLIN -- and this is THE leg that proves the
        // readiness-file translation, because the socket's own fd names
        // /net/tcp/N/data, an ordinary dev9p file, and an ordinary file is
        // ALWAYS-READY. Without the swap to the QTPOLL `ready` sibling this would
        // return 1 immediately and every poll-driven read would spin.
        let ts_100ms: [i64; 2] = [0, 100_000_000];
        pfd[0] = PollFd { fd: afd3 as i32, events: POLLIN, revents: 0 };
        leg!(
            rep,
            svc6(NR_PPOLL, pfd.as_mut_ptr() as u64, 1, ts_100ms.as_ptr() as u64, 0, 8, 0) == 0,
            b"L115\n"
        );
        leg!(rep, pfd[0].revents == 0, b"L116\n");

        // And once the peer sends, POLLIN arrives -- through the DEFERRED path,
        // since the bytes are not there when the poll parks.
        leg!(
            rep,
            svc3(NR_WRITE, cli3 as u64, b"hi".as_ptr() as u64, 2) == 2,
            b"L117\n"
        );
        pfd[0] = PollFd { fd: afd3 as i32, events: POLLIN, revents: 0 };
        leg!(
            rep,
            svc6(NR_PPOLL, pfd.as_mut_ptr() as u64, 1, ts_2s.as_ptr() as u64, 0, 8, 0) == 1,
            b"L118\n"
        );
        leg!(rep, pfd[0].revents & POLLIN != 0, b"L119\n");
        let mut got3 = [0u8; 8];
        leg!(
            rep,
            svc3(NR_READ, afd3 as u64, got3.as_mut_ptr() as u64, got3.len() as u64) == 2,
            b"L120\n"
        );
        leg!(rep, got3[0] == b'h' && got3[1] == b'i', b"L121\n");

        leg!(rep, svc3(NR_CLOSE, afd3 as u64, 0, 0) == 0, b"L122\n");
        leg!(rep, svc3(NR_CLOSE, cli3 as u64, 0, 0) == 0, b"L123\n");
        leg!(rep, svc3(NR_CLOSE, srv3 as u64, 0, 0) == 0, b"L124\n");
    }

    // --- V-5c-2: pselect6, the fd_set reshape -------------------------------
    // Three 1024-bit bitmaps in, one pollfd array out, three bitmaps back. The
    // conversion itself is unit-driven (vivarium.fdset_*); these legs prove the
    // PLUMBING -- that x0..x5 arrive where the translator expects them, that the
    // sets are read from and written back to the caller's own memory, and that
    // the declines are reachable through a real syscall rather than only in a
    // direct call to the pure function.
    //
    // fd_set is 128 bytes = 16 u64 words; bit `fd` lives in word fd/64.
    let mut rdset: [u64; 16] = [0; 16];
    let mut wrset: [u64; 16] = [0; 16];
    let mut exset: [u64; 16];

    // A zero timeout, so every leg below returns without waiting.
    let ts0: [i64; 2] = [0, 0];

    // The rep fd is an ordinary open file, which POSIX says is ALWAYS ready --
    // both for reading and for writing. So asking about it both ways must come
    // back with BOTH bits set, and the return must be 2: the count is of BITS,
    // not of fds, which is the contract a caller's "while (n--) find next bit"
    // loop depends on.
    rdset[(rep as usize) / 64] = 1u64 << ((rep as usize) % 64);
    wrset[(rep as usize) / 64] = 1u64 << ((rep as usize) % 64);
    let n_ready = svc6(
        NR_PSELECT6,
        (rep + 1) as u64,
        rdset.as_mut_ptr() as u64,
        wrset.as_mut_ptr() as u64,
        0,
        ts0.as_ptr() as u64,
        0,
    );
    leg!(rep, n_ready == 2, b"L125\n");
    leg!(
        rep,
        rdset[(rep as usize) / 64] & (1u64 << ((rep as usize) % 64)) != 0,
        b"L126\n"
    );
    leg!(
        rep,
        wrset[(rep as usize) / 64] & (1u64 << ((rep as usize) % 64)) != 0,
        b"L127\n"
    );

    // THE SETS ARE OVERWRITTEN, NOT MERGED. A bit the caller set for an fd that
    // did NOT become ready must come home CLEAR -- that is how select reports.
    // Bit 0 is asked about and is not a live fd here... which would be POLLNVAL
    // and EBADF, so instead assert the property on a set the kernel never
    // reports into: a zeroed exceptfds passed alongside a ready read.
    rdset = [0; 16];
    exset = [0; 16];
    rdset[(rep as usize) / 64] = 1u64 << ((rep as usize) % 64);
    let n_ex = svc6(
        NR_PSELECT6,
        (rep + 1) as u64,
        rdset.as_mut_ptr() as u64,
        0,
        exset.as_mut_ptr() as u64,
        ts0.as_ptr() as u64,
        0,
    );
    leg!(rep, n_ex == 1, b"L128\n");
    leg!(rep, exset.iter().all(|w| *w == 0), b"L129\n");

    // A SET exceptfds bit declines. There is no POLLPRI to map it to, and the
    // alternative -- dropping it and polling the rest -- turns a pure exceptfds
    // wait into an infinite block instead of an error.
    exset = [0; 16];
    exset[(rep as usize) / 64] = 1u64 << ((rep as usize) % 64);
    leg!(
        rep,
        svc6(
            NR_PSELECT6,
            (rep + 1) as u64,
            0,
            0,
            exset.as_mut_ptr() as u64,
            ts0.as_ptr() as u64,
            0,
        ) == -ENOSYS,
        b"L130\n"
    );

    // The sixth argument is a POINTER TO A PAIR, not a mask. A pair holding no mask
    // is no mask, whatever its size says; a pair holding one wants the size right.
    rdset = [0; 16];
    rdset[(rep as usize) / 64] = 1u64 << ((rep as usize) % 64);
    let sigword: u64 = 0;
    let sigpair: [u64; 2] = [0, 4];
    let sigreal: [u64; 2] = [&sigword as *const u64 as u64, 8];
    let sigshort: [u64; 2] = [&sigword as *const u64 as u64, 4];
    leg!(
        rep,
        svc6(
            NR_PSELECT6,
            (rep + 1) as u64,
            rdset.as_mut_ptr() as u64,
            0,
            0,
            ts0.as_ptr() as u64,
            sigpair.as_ptr() as u64,
        ) == 1
            && svc6(NR_PSELECT6, (rep + 1) as u64, rdset.as_mut_ptr() as u64, 0, 0,
                    ts0.as_ptr() as u64, sigreal.as_ptr() as u64) == 1
            && svc6(NR_PSELECT6, (rep + 1) as u64, rdset.as_mut_ptr() as u64, 0, 0,
                    ts0.as_ptr() as u64, sigshort.as_ptr() as u64) == -22,
        b"L131\n"
    );

    // A negative nfds is Linux's own EINVAL.
    leg!(
        rep,
        svc6(NR_PSELECT6, (-1i64) as u64, 0, 0, 0, ts0.as_ptr() as u64, 0) == -22,
        b"L132\n"
    );

    // Every set NULL is the zero-fd form: `select(0, NULL, NULL, NULL, &tv)`,
    // the classic portable sleep. With a zero timeout it is a no-op returning 0.
    // (Like L97, this proves the ROUTING, not that the sleep sleeps -- that is
    // measured in poll.sleep_for_waits, where a clock is reachable.)
    leg!(
        rep,
        svc6(NR_PSELECT6, 0, 0, 0, 0, ts0.as_ptr() as u64, 0) == 0,
        b"L133\n"
    );

    // An absurd nfds is CLAMPED, not refused -- Linux does the same, because a
    // bit above the fd table names an fd that cannot exist. With no sets passed
    // there is nothing to find, so this is the sleep form again.
    leg!(
        rep,
        svc6(NR_PSELECT6, 100000, 0, 0, 0, ts0.as_ptr() as u64, 0) == 0,
        b"L134\n"
    );

    let ts_200: [i64; 2] = [0, 200_000_000];
    if net {
        // --- V-5d SA-2: pselect6 over a REAL SOCKET -----------------------------
        // Every leg above uses `rep`, an ordinary file -- which is never translated,
        // so `opened[i]` stays -1 and the fd in the pollfd array is never rewritten.
        // That makes all of them blind to the restore in viv_poll_translated, and
        // L103 above (which claims to test it) blind for the same reason: it also
        // polls a regular file. Delete the restore loop and the whole gate stays
        // green -- which is why these legs exist.
        //
        // A socket fd IS translated: the kernel opens the connection's `ready`
        // sibling and polls THAT. For ppoll the substitution is invisible (only
        // `revents` is written back), but pselect6 uses the pollfd's fd as the BIT
        // INDEX, so an unrestored array reports the READINESS handle's number as
        // the ready fd -- a number the guest never opened.
        let psock = svc3(NR_SOCKET, AF_INET, SOCK_DGRAM, 0);
        leg!(rep, psock >= 0, b"L135\n");
        leg!(
            rep,
            svc3(NR_CONNECT, psock as u64, sa.as_ptr() as u64, sa.len() as u64) == 0,
            b"L136\n"
        );

        // A real timeout, though zero would now do: the leg is about the restored
        // fd numbers, and L113 already owns the zero-timeout answer (task #98).
        wrset = [0; 16];
        wrset[(psock as usize) / 64] = 1u64 << ((psock as usize) % 64);
        leg!(
            rep,
            svc6(
                NR_PSELECT6,
                (psock + 1) as u64,
                0,
                wrset.as_mut_ptr() as u64,
                0,
                ts_200.as_ptr() as u64,
                0,
            ) == 1,
            b"L137\n"
        );
        // THE RESTORE PROOF. The bit that came back must be the SOCKET's, not the
        // readiness handle's.
        leg!(
            rep,
            wrset[(psock as usize) / 64] & (1u64 << ((psock as usize) % 64)) != 0,
            b"L138\n"
        );

        // THE OVERWRITE PROOF, which L129 could not give: a bit set GOING IN for an
        // fd that does not become ready must come home CLEAR. A connected UDP socket
        // with nothing sent to it is writable but not readable, so asking about the
        // read side alone is a wait that times out -- and the bit must be gone.
        rdset = [0; 16];
        rdset[(psock as usize) / 64] = 1u64 << ((psock as usize) % 64);
        leg!(
            rep,
            svc6(
                NR_PSELECT6,
                (psock + 1) as u64,
                rdset.as_mut_ptr() as u64,
                0,
                0,
                ts_200.as_ptr() as u64,
                0,
            ) == 0,
            b"L139\n"
        );
        leg!(rep, rdset.iter().all(|w| *w == 0), b"L140\n");
        leg!(rep, svc3(NR_CLOSE, psock as u64, 0, 0) == 0, b"L141\n");
    }

    // --- V-5d SA-3: a bit ABOVE nfds is cleared too -------------------------
    // Linux copies FDS_BYTES(n) bytes back out of a buffer it zeroed, so a bit
    // above nfds but inside the same 8-byte unit is in range of the COPY even
    // though it was out of range of the SCAN -- and comes home clear. nfds = 1
    // examines fd 0 only, so bit 5 is never looked at, and the call is the
    // no-fd sleep form returning 0.
    rdset = [0; 16];
    rdset[0] = 1u64 << 5;
    leg!(
        rep,
        svc6(NR_PSELECT6, 1, rdset.as_mut_ptr() as u64, 0, 0, ts0.as_ptr() as u64, 0) == 0,
        b"L142\n"
    );
    leg!(rep, rdset[0] == 0, b"L143\n");

    // L375-L376: a hang-up says nothing about writing. A pipe's read end, its writer gone, in
    // the write set alone: Linux waits, and 0 is the timeout's answer. One that came at once
    // would have a program with no timeout ask again for ever.
    {
        let mut hung: [i32; 2] = [-1, -1];
        leg!(
            rep,
            svc3(NR_PIPE2, hung.as_mut_ptr() as u64, 0, 0) == 0
                && svc3(NR_CLOSE, hung[1] as u64, 0, 0) == 0,
            b"L375\n"
        );
        wrset = [0; 16];
        wrset[(hung[0] as usize) / 64] = 1u64 << ((hung[0] as usize) % 64);
        let ts_60: [i64; 2] = [0, 60_000_000];
        let t0 = mono_ns();
        let n = svc6(
            NR_PSELECT6,
            (hung[0] + 1) as u64,
            0,
            wrset.as_mut_ptr() as u64,
            0,
            ts_60.as_ptr() as u64,
            0,
        );
        leg!(
            rep,
            n == 0
                && wrset.iter().all(|w| *w == 0)
                && mono_ns().wrapping_sub(t0) >= 30_000_000,
            b"L376\n"
        );
        let _ = svc3(NR_CLOSE, hung[0] as u64, 0, 0);
    }

    // --- V-5d F1: a NEGATIVE fd is INERT ------------------------------------
    // poll(2): "If fd is negative, then the corresponding events field is
    // ignored and the revents field returns zero." It contributes nothing to
    // the count -- that is how a fixed-array event loop disables a slot without
    // compacting. Thylacine's NATIVE poll says the opposite and documents it
    // (negative => POLLNVAL, and poll_scan_one counts it READY), which is a fine
    // native ABI and is not Linux's.
    //
    // So the translator cannot pass these through: any disabled slot would make
    // the native fast path fire, and a ppoll asked to block FOREVER would return
    // AT ONCE, every time. This leg is the one that catches that, and it needs a
    // real timeout to do it -- with ts0 a correct kernel and a broken one both
    // return promptly, and the leg would prove nothing.
    let mut pfd2 = [
        PollFd { fd: -1, events: POLLIN, revents: 0 },
        PollFd { fd: -1, events: POLLIN, revents: 0 },
    ];
    leg!(
        rep,
        svc6(NR_PPOLL, pfd2.as_mut_ptr() as u64, 1, ts_200.as_ptr() as u64, 0, 8, 0) == 0,
        b"L144\n"
    );
    leg!(rep, pfd2[0].revents == 0, b"L145\n");

    // And MIXED: an always-ready regular file beside a disabled slot must report
    // exactly one ready fd -- not two, and not the file's readiness lost to the
    // disabled slot's early return.
    pfd2[0] = PollFd { fd: rep as i32, events: POLLIN, revents: 0 };
    pfd2[1] = PollFd { fd: -1, events: POLLIN, revents: 0 };
    leg!(
        rep,
        svc6(NR_PPOLL, pfd2.as_mut_ptr() as u64, 2, ts_200.as_ptr() as u64, 0, 8, 0) == 1,
        b"L146\n"
    );
    leg!(
        rep,
        pfd2[0].revents & POLLIN != 0 && pfd2[1].revents == 0 && pfd2[1].fd == -1,
        b"L147\n"
    );

    if net {
        // --- V-5d F2: a failed accept must not keep the connection --------------
        // By the time accept writes the peer address it has fully committed: the
        // accepted fd is open, its socktab entry is claimed, and netd's connection
        // is live and held by that fd ALONE. A bare EFAULT there hands the guest
        // three resources and tells it nothing -- the fd number was the return
        // value it just lost -- so they are reclaimable only by Proc death. netd's
        // slot pool is shared across every /net client on the box, which is what
        // lifts this above a self-inflicted leak.
        //
        // MEASURING IT NEEDS A RUN OF fds, NOT ONE. accept internally opens listen,
        // remote and data and closes two of them, so a single probe fd lands on the
        // same number whether or not the third leaked. Comparing a RUN taken before
        // against the same run taken after is independent of that internal
        // ordering: a leak anywhere in the low range shifts the tail.
        let srv4 = svc3(NR_SOCKET, AF_INET, SOCK_STREAM, 0);
        leg!(rep, srv4 >= 0, b"L148\n");
        let srv4_sa: [u8; 16] = [
            AF_INET as u8, 0, // sin_family
            0x1E, 0x6E, // sin_port = 7790, network order
            127, 0, 0, 1, // sin_addr
            0, 0, 0, 0, 0, 0, 0, 0,
        ];
        leg!(
            rep,
            svc3(NR_BIND, srv4 as u64, srv4_sa.as_ptr() as u64, srv4_sa.len() as u64) == 0,
            b"L149\n"
        );
        leg!(rep, svc3(NR_LISTEN, srv4 as u64, 1, 0) == 0, b"L150\n");

        // THE CLIENT COMES FIRST, and the ordering is the whole measurement. Taking
        // `before` while cli4 did not yet exist would compare a landscape without
        // the client against one with it -- the two runs would differ by one fd for
        // a reason that has nothing to do with a leak, and the leg would fail
        // against correct code. (It did, on the first run of this probe.)
        let cli4 = svc3(NR_SOCKET, AF_INET, SOCK_STREAM, 0);
        leg!(
            rep,
            cli4 >= 0
                && svc3(NR_CONNECT, cli4 as u64, srv4_sa.as_ptr() as u64, srv4_sa.len() as u64)
                    == 0,
            b"L151\n"
        );

        let mut before = [0i64; 3];
        for k in 0..3 {
            before[k] = svc3(NR_SOCKET, AF_INET, SOCK_DGRAM, 0);
        }
        for k in 0..3 {
            svc3(NR_CLOSE, before[k] as u64, 0, 0);
        }
        leg!(rep, before[0] >= 0 && before[1] >= 0 && before[2] >= 0, b"L152\n");

        // A call is pending, so accept commits -- and then fails on the address
        // write-back, because addrlen names an address that cannot be read. That is
        // the FIRST of the four arms, reached before anything is written.
        let mut peer_sa = [0u8; 16];
        leg!(
            rep,
            svc4(
                NR_ACCEPT4,
                srv4 as u64,
                peer_sa.as_mut_ptr() as u64,
                1, /* an unreadable addrlen pointer */
                0,
            ) == -14, /* EFAULT */
            b"L153\n"
        );

        let mut after = [0i64; 3];
        for k in 0..3 {
            after[k] = svc3(NR_SOCKET, AF_INET, SOCK_DGRAM, 0);
        }
        leg!(
            rep,
            after[0] == before[0] && after[1] == before[1] && after[2] == before[2],
            b"L154\n"
        );
        for k in 0..3 {
            svc3(NR_CLOSE, after[k] as u64, 0, 0);
        }
        svc3(NR_CLOSE, cli4 as u64, 0, 0);
        svc3(NR_CLOSE, srv4 as u64, 0, 0);
    }

    // --- L155-L162 (LINEAGE L-3d): clone ------------------------------------
    //
    // THE DECLINES FIRST, and deliberately: they need no child, so if the
    // domain check is broken they say so before any second process exists to
    // confuse the picture. Each is issued with a bare svc6 -- a call that
    // declines creates nothing, so there is no different-stack return to
    // arrange for.
    let clone_sp = core::ptr::addr_of!(CLONE_STACK) as u64 + (16 * 1024);

    // CLONE_VM without CLONE_VFORK. The caller has said "do not suspend me";
    // serving it anyway would key a suspend off RFMEM and deadlock the guest
    // the moment its child neither execs nor exits. This is the chunk's central
    // decision, so it is the first thing asserted.
    leg!(
        rep,
        svc6(NR_CLONE, CLONE_VM | SIGCHLD, clone_sp, 0, 0, 0, 0) == NEG_ENOSYS,
        b"L155\n"
    );

    // A plain fork(): clone(SIGCHLD, 0), exactly what musl's fork() -> _Fork()
    // emits. Until L-6a this leg asserted a DECLINE, on the stated grounds that
    // "copy-on-write does not exist yet (L-4/L-5)" -- and it kept passing after
    // L-4 and L-5 landed, because a decline is also what a domain that simply
    // never widened produces. The reason expired underneath a leg that could
    // not tell the difference, which is why it had to be looked for.
    //
    // A BARE svc6, not the __viv_clone shim: fork returns twice on the SAME SP
    // in each Proc's own private copy, so there is no different-stack return to
    // arrange. This is also what makes it a real test of L-3b's frame copy --
    // both sides resume at the instruction after this svc.
    //
    // THE CHILD MUST NOT FALL THROUGH into the remaining legs. It would report
    // a second, interleaved verdict into the same file and both would be
    // garbage, so it exits immediately.
    let fpid = svc6(NR_CLONE, SIGCHLD, 0, 0, 0, 0, 0);
    if fpid == 0 {
        // The child. It WRITES THE WITNESS before exiting (L-6b): with a
        // private copy-on-write address space this store must be invisible to
        // the parent, and the parent checks exactly that at L170c. Volatile so
        // the store survives -- nothing in this child reads it back and the
        // child never returns, so a non-volatile write is dead by inspection.
        unsafe {
            core::ptr::write_volatile(core::ptr::addr_of_mut!(COW_WITNESS), 0x2222_2222u64);
            linux_exit(0)                    // never returns
        }
    }
    leg!(rep, fpid > 0, b"L156\n");

    // The fork word is EXACT, like the vfork one: CLONE_FILES on top of it asks
    // to SHARE the handle table (Plan 9 RFFDG), which L-3c-1 deliberately does
    // not do -- it copies. Asserted here as well as in the unit test because
    // this is the side that proves the shell reaches the domain check at all.
    leg!(
        rep,
        svc6(NR_CLONE, CLONE_FILES | SIGCHLD, 0, 0, 0, 0, 0) == NEG_ENOSYS,
        b"L156b\n"
    );

    // CLONE_THREAD as a stray bit on the VFORK word declines. Since N-3 the
    // pure pthread word IS served (the L164+ legs below spawn a real thread), but
    // this combo is NOT that word -- it carries CLONE_VFORK+SIGCHLD and lacks
    // FS/FILES/SIGHAND/SYSVSEM/SETTLS/PARENT_SETTID/CHILD_CLEARTID/DETACHED -- so
    // exact-equality declines it. The point it pins: the THREAD arm is a
    // SEPARATE exact word, not a bit admitted into the fork/vfork words.
    leg!(
        rep,
        svc6(NR_CLONE, CLONE_VM | CLONE_VFORK | CLONE_THREAD | SIGCHLD,
             clone_sp, 0, 0, 0, 0) == NEG_ENOSYS,
        b"L157\n"
    );

    // CLONE_SETTLS. This one is load-bearing rather than tidy: admitting it
    // would make x3 MEANINGFUL, and the translator's whole safety argument is
    // that it never reads x3 (which musl leaves uninitialised).
    leg!(
        rep,
        svc6(NR_CLONE, CLONE_VM | CLONE_VFORK | CLONE_SETTLS | SIGCHLD,
             clone_sp, 0, 0, 0, 0) == NEG_ENOSYS,
        b"L158\n"
    );

    // stack == 0 is Linux's vfork() proper -- "share the parent's stack".
    // Option B (2026-08-31; LINEAGE.md 3.1) SERVES it as a FORK, a private
    // copy-on-write child, rather than weakening SYS_RFORK's child_sp rule
    // (Plan 9 has no two-Procs-one-stack shape; option A was rejected as
    // anti-lineage). So this is now the L156 fork leg wearing the vfork flags
    // word: it PRODUCES A CHILD, and the child must exit at once rather than
    // fall through into the remaining legs (which would interleave a second,
    // garbage verdict stream into the same file -- the exact failure the
    // pre-B assertion caused when this became a served fork). Until 2026-08-31
    // this asserted `== NEG_ENOSYS`; the leg number and its place in the ladder
    // are kept so the marker sequence a boot gate greps for is stable.
    let vfpid = svc6(NR_CLONE, CLONE_VM | CLONE_VFORK | SIGCHLD, 0, 0, 0, 0, 0);
    if vfpid == 0 {
        unsafe { linux_exit(0) }             // the fork child; never returns
    }
    leg!(rep, vfpid > 0, b"L159\n");
    // Reap it AT ONCE, by pid, blocking. The wait4 accounting below (L170-L176)
    // is written for EXACTLY the two zombies L156 (fork) and L160 (vfork)
    // leave outstanding, and L174 asserts "every child reaped -> ECHILD".
    // Option B makes this leg a real fork that leaves a THIRD zombie; reaping it
    // here restores the by-construction count the ladder depends on and adds no
    // new outstanding state. It cannot disturb fpid/cpid -- a by-pid wait
    // touches only vfpid, and cpid is not even created until L160 below.
    {
        let mut _vst: i32 = -1;
        // Assert the reap (F3): the ladder's "two zombies by construction"
        // count below depends on this child being gone, and a by-pid wait
        // returning anything but vfpid would otherwise surface as a baffling
        // L171 miscount two legs downstream rather than here at the cause.
        leg!(
            rep,
            wait4_r(vfpid as u64, &mut _vst as *mut i32 as u64, 0) == vfpid,
            b"L159b\n"
        );
    }

    // NOW THE REAL ONE. Through the musl-shaped shim, because the child returns
    // on a different stack; the shim also poisons x2/x3/x4, which is what makes
    // the TPIDR leg below an assertion rather than a hope.
    let cpid = __viv_clone(
        clone_child_main,
        clone_sp,
        CLONE_VM | CLONE_VFORK | SIGCHLD,
        0,
    );
    leg!(rep, cpid > 0, b"L160\n");

    // THE SUSPEND. We are executing, so something released us -- and the only
    // release is the child's exit (it does not exec). The child publishes its
    // token BEFORE exiting, so if the suspend were absent we would be racing a
    // merely-runnable child and would read 0 here.
    //
    // This also proves CLONE_VM delivered: the token lives in OUR .bss, and the
    // child wrote it.
    leg!(
        rep,
        CLONE_CHILD_RAN.load(Ordering::SeqCst) == CLONE_RAN_TOKEN,
        b"L161\n"
    );

    // THE GARBAGE-REGISTER GUARD. A vfork child inherits the parent's thread
    // pointer -- it runs the parent's C, thread-locals and all, until it execs.
    // If the translator had reached for x3 as the child's TLS it would have
    // handed it CLONE_POISON_TLS instead, and this is where that shows up
    // rather than in some unrelated thread-local access later.
    let my_tp: u64;
    asm!("mrs {}, tpidr_el0", out(reg) my_tp,
         options(nomem, nostack, preserves_flags));
    let child_tp = CLONE_CHILD_TPIDR.load(Ordering::SeqCst);
    leg!(rep, child_tp != CLONE_POISON_TLS, b"L162\n");
    leg!(rep, child_tp == my_tp, b"L163\n");

    // --- L164-L169 (N-3): a REAL CLONE_THREAD, spawned + run + joined --------
    //
    // The pure pthread word 0x007D0F00 spawns a Thread in THIS Proc (shared
    // address space, one pid), the shape musl's pthread_create emits. These legs
    // are the positive witness that the crux is WIRED: boot OK and the
    // clone_decide unit test do not prove a thread actually runs, only this does.
    // Sabotage viv_clone_thread or viv_futex and a marker vanishes. The child
    // runs CONCURRENTLY (no vfork suspend), so every wait here is a BOUNDED
    // futex loop that reports on timeout rather than hanging the boot.
    let tls = core::ptr::addr_of!(THREAD_TLS_AREA) as u64;   // a real, mapped VA
    CTID_WORD.store(CTID_ARMED, Ordering::SeqCst);           // nonzero BEFORE clone
    PTID_WORD.store(0, Ordering::SeqCst);
    let tstack = core::ptr::addr_of!(THREAD_STACK) as u64 + (16 * 1024);

    // Spawn. The shim passes REAL ptid/tls/ctid (the fork shim poisons them).
    let ttid = __viv_clone_thread(
        thread_child_main,
        tstack,
        CLONE_FLAGS_THREAD,
        0,
        core::ptr::addr_of!(PTID_WORD) as u64,
        tls,
        core::ptr::addr_of!(CTID_WORD) as u64,
    );
    leg!(rep, ttid > 0, b"L164\n");

    // The thread RAN, proven by a futex round-trip: the child stores RAN_FUTEX
    // and FUTEX_WAKEs it, the parent FUTEX_WAITs until it changes. This drives
    // futex WAIT (parent) + WAKE (child) -- the pthread mutex/cond primitive. A
    // broken wire (or an unrun thread) times out across the spins and REPORTS
    // rather than hanging.
    leg!(
        rep,
        futex_wait_until_ne(core::ptr::addr_of!(RAN_FUTEX), 0, 8)
            && RAN_FUTEX.load(Ordering::SeqCst) == THREAD_RAN_TOKEN,
        b"L165\n"
    );

    // SETTLS worked: the thread's TPIDR_EL0 is the tls the parent passed, NOT
    // the parent's own TPIDR and NOT poison. A thread whose TLS is wrong dies
    // fast (musl derefs it for errno almost immediately), so a clean read of the
    // exact value is a strong witness for the crux's tls arm.
    leg!(rep, THREAD_CHILD_TPIDR.load(Ordering::SeqCst) == tls, b"L166\n");

    // gettid: the thread's OWN tid equals the clone return value, and is DISTINCT
    // from the parent thread's tid (getpid stays per-Proc; tid is per-Thread).
    let parent_tid = svc3(NR_GETTID, 0, 0, 0);
    leg!(rep, THREAD_CHILD_TID.load(Ordering::SeqCst) == ttid as u64, b"L167\n");
    leg!(rep, THREAD_CHILD_TID.load(Ordering::SeqCst) != parent_tid as u64, b"L167b\n");
    // L167c: the parent is this Proc's main thread, whose tid IS the pid, as
    // Linux programs assume (ARCH 7.3.4: one id space, the first thread takes
    // the pid).
    {
        const NR_GETPID: u64 = 172;
        leg!(rep, parent_tid == svc3(NR_GETPID, 0, 0, 0), b"L167c\n");
    }

    // CLONE_PARENT_SETTID: the kernel published the new tid into *ptid before the
    // thread was made runnable (the parent sees it after the RAN handshake).
    leg!(rep, PTID_WORD.load(Ordering::SeqCst) as i64 == ttid, b"L168\n");

    // JOIN via CLONE_CHILD_CLEARTID. The thread exits with SYS_exit(93) ->
    // thread_exit_self, whose handoff zeroes *ctid and FUTEX_WAKEs it -- exactly
    // what musl's __tl_sync barrier joins on. A thread that never reached
    // thread_exit_self (wrong exit routing -- e.g. 93 aliasing PTY_REGISTER) or a
    // missing handoff leaves ctid at CTID_ARMED and this leg reports, not hangs.
    leg!(
        rep,
        futex_wait_until_ne(core::ptr::addr_of!(CTID_WORD), CTID_ARMED, 8)
            && CTID_WORD.load(Ordering::SeqCst) == 0,
        b"L169\n"
    );

    // L169c: FUTEX_REQUEUE is SERVED (not ENOSYS). musl's pthread_cond wake-chain
    // needs it -- op 3 unserved DEADLOCKS a broadcast with >=2 waiters on a
    // default mutex. A no-waiter REQUEUE returns 0 woken (a served op) where an
    // ENOSYS regression returns -38, so this pins the arm reached + served and
    // exercises the val+val2 marshal. The full wake-a-cond-waiter integration is
    // the real-musl follow-on: a standalone REQUEUE-wakes-a-waiter test carries
    // an inherent register-before-wait race that only the cond barrier state
    // closes, so it is NOT built here -- but the WAKE primitive REQUEUE dispatches
    // onto is itself E2E-proven by L165.
    let mut rq_src: u32 = 0;
    let mut rq_dst: u32 = 0;
    leg!(
        rep,
        svc6(NR_FUTEX, &mut rq_src as *mut u32 as u64,
             FUTEX_REQUEUE | FUTEX_PRIVATE, 0, 1,
             &mut rq_dst as *mut u32 as u64, 0) == 0,
        b"L169c\n"
    );

    // L169d (audit F1 regression, P0): a FUTEX_WAIT with an OUT-OF-BAND timeout
    // pointer must return -EFAULT, NOT extinct the kernel. `viv_futex` copies the
    // relative timespec from x3; before the fix it did so with NO
    // sys_validate_user_buf, so a kernel/non-canonical timeout VA faulted with
    // `vaddr >= UACCESS_USER_VA_TOP` -- which the EL1 fixup deliberately does NOT
    // rescue -> unprivileged EL0 input extincting the whole kernel. The validate
    // closes it. THE POINTER MUST BE OUT-OF-BAND: an in-band unmapped VA (like
    // UNMAPPED_USER_VA) routes through uaccess_copy_in's OWN fixup to -EFAULT and
    // never reaches the F1 gate, so it is a kernel VA here. Fails-without-fix by
    // EXTINCTION (the boot dies), which is exactly the defect; passes as -EFAULT.
    // The uaddr (RAN_FUTEX) is valid -- only the timeout pointer is hostile, and
    // the timeout copy-in is the FIRST thing WAIT does, before *uaddr/val matter.
    let kernel_va: u64 = 0xFFFF_FFFF_FFFF_FFF0;   // >= UACCESS_USER_VA_TOP (2^47)
    leg!(
        rep,
        svc6(NR_FUTEX, core::ptr::addr_of!(RAN_FUTEX) as u64,
             FUTEX_WAIT | FUTEX_PRIVATE, 0xDEAD_BEEF, kernel_va, 0, 0) == NEG_EFAULT,
        b"L169d\n"
    );

    const F_SETFL: u64 = 4;
    const NR_SENDTO: u64 = 206;
    const NR_RECVMSG: u64 = 212;
    if net {
        // --- L278-L285 (NP-5): a peer thread's poll puts nothing in the fd table --
        //
        // ppoll polls a /net socket through its readiness file. Until NP-5 that file
        // was a TRANSIENT fd in the guest's own table for the whole wait, closed BY
        // NUMBER when the poll ended -- so while one thread polled, another thread's
        // fresh fd was not the lowest free number, and an fd the other thread put at
        // the transient's number was closed by the kernel under it. Now the poll
        // takes a readiness Spoor held outside the table. A peer thread blocks in
        // ppoll on a listener while this thread checks both properties; a
        // connection then wakes the poll, proving it waited on the real readiness.
        let lsn = svc3(NR_SOCKET, AF_INET, SOCK_STREAM, 0);
        leg!(rep, lsn >= 0, b"L278\n");
        let lsn_sa: [u8; 16] = [
            AF_INET as u8, 0, // sin_family
            0x1E, 0x6F, // sin_port = 7791, network order
            127, 0, 0, 1, // sin_addr
            0, 0, 0, 0, 0, 0, 0, 0,
        ];
        leg!(
            rep,
            svc3(NR_BIND, lsn as u64, lsn_sa.as_ptr() as u64, lsn_sa.len() as u64) == 0
                && svc3(NR_LISTEN, lsn as u64, 1, 0) == 0,
            b"L279\n"
        );
        // The lowest free number, measured rather than assumed: F_DUPFD from 0
        // takes it, and the close gives it back.
        let lowest = svc3(NR_FCNTL, rep as u64, F_DUPFD, 0);
        leg!(rep, lowest >= 0 && svc3(NR_CLOSE, lowest as u64, 0, 0) == 0, b"L280\n");

        NP5_POLL_FD.store(lsn as u32, Ordering::SeqCst);
        NP5_ENTERED.store(0, Ordering::SeqCst);
        NP5_RESULT.store(NP5_UNSET, Ordering::SeqCst);
        NP5_REVENTS.store(0, Ordering::SeqCst);
        CTID_WORD.store(CTID_ARMED, Ordering::SeqCst);
        let np5_stack = core::ptr::addr_of!(THREAD_STACK) as u64 + (16 * 1024);
        let np5_tls = core::ptr::addr_of!(THREAD_TLS_AREA) as u64;
        let poller = __viv_clone_thread(
            np5_poller_main,
            np5_stack,
            CLONE_FLAGS_THREAD,
            0,
            core::ptr::addr_of!(PTID_WORD) as u64,
            np5_tls,
            core::ptr::addr_of!(CTID_WORD) as u64,
        );
        leg!(
            rep,
            poller > 0 && futex_wait_until_ne(core::ptr::addr_of!(NP5_ENTERED), 0, 8),
            b"L281\n"
        );
        // Let the poller reach its wait. The zero-fd ppoll is a served sleep.
        let ts_300ms: [i64; 2] = [0, 300_000_000];
        let _ = svc6(NR_PPOLL, 0, 0, ts_300ms.as_ptr() as u64, 0, 8, 0);

        // While it waits, this thread's next fd is the lowest free number...
        let d = svc3(NR_FCNTL, rep as u64, F_DUPFD, 0);
        let lowest_free = d == lowest;
        // ...and a copy this thread puts AT that number stays this thread's.
        let placed = svc3(NR_DUP3, rep as u64, lowest as u64, 0) == lowest;

        // Wake the poll: a pending connection makes the listener readable.
        let cli = svc3(NR_SOCKET, AF_INET, SOCK_STREAM, 0);
        let dialed = cli >= 0
            && svc3(NR_CONNECT, cli as u64, lsn_sa.as_ptr() as u64, lsn_sa.len() as u64) == 0;
        let conn_ns = mono_ns().wrapping_sub(NP5_ENTER_NS.load(Ordering::SeqCst));
        let joined = futex_wait_until_ne(core::ptr::addr_of!(CTID_WORD), CTID_ARMED, 8)
            && CTID_WORD.load(Ordering::SeqCst) == 0;

        // The kernel did not close it when the poll ended (the by-number close).
        leg!(rep, placed && svc3(NR_FCNTL, lowest as u64, F_GETFD, 0) >= 0, b"L282\n");
        leg!(rep, lowest_free, b"L283\n");
        leg!(rep, dialed && joined, b"L284\n");
        // The poll saw the connection: 1 ready, POLLIN.
        let np5_r = NP5_RESULT.load(Ordering::SeqCst) as i64;
        let np5_ev = NP5_REVENTS.load(Ordering::SeqCst);
        if !(np5_r == 1 && np5_ev & (POLLIN as u16 as u32) != 0) {
            let mut mk = [0u8; 160];
            let mut k = put_bytes(&mut mk, 0, b"L285 r=");
            k = put_dec(&mut mk, k, np5_r);
            k = put_bytes(&mut mk, k, b" ev=");
            k = put_dec(&mut mk, k, np5_ev as i64);
            k = put_bytes(&mut mk, k, b" wait_ms=");
            k = put_dec(&mut mk, k, (NP5_WAIT_NS.load(Ordering::SeqCst) / 1_000_000) as i64);
            k = put_bytes(&mut mk, k, b" conn_ms=");
            k = put_dec(&mut mk, k, (conn_ns / 1_000_000) as i64);
            k = put_bytes(&mut mk, k, b" sigs=");
            k = put_dec(&mut mk, k, NP5_SIGS.load(Ordering::SeqCst) as i64);
            k = put_bytes(&mut mk, k, b" signo=");
            k = put_dec(&mut mk, k, sig_signo() as i64);
            k = put_bytes(&mut mk, k, b" intrs=");
            k = put_dec(&mut mk, k, NP5_INTRS.load(Ordering::SeqCst) as i64);
            k = put_bytes(&mut mk, k, b"\n");
            leg!(rep, false, &mk[..k]);
        }
        if d >= 0 && d != lowest {
            svc3(NR_CLOSE, d as u64, 0, 0);
        }
        svc3(NR_CLOSE, lowest as u64, 0, 0);
        svc3(NR_CLOSE, cli as u64, 0, 0);
        svc3(NR_CLOSE, lsn as u64, 0, 0);

        // --- L286-L290 (NP-5c): a nonblocking socket's mode reaches netd --------
        //
        // O_NONBLOCK on a /net socket has two homes: the fd's own flag, which
        // F_GETFL reports, and netd's mode for the connection, which decides
        // whether an empty read parks or answers EAGAIN. Until NP-5c only the first
        // was set, so a nonblocking read of an empty socket BLOCKED, and recvmsg
        // turned the 0 of a genuine end of stream into EAGAIN -- a closed peer read
        // as "try again" forever. The end-of-stream leg runs first: on a kernel
        // without the fix it fails cleanly, where an empty read would hang.
        const EAGAIN: i64 = 11;
        let lsn3 = svc3(NR_SOCKET, AF_INET, SOCK_STREAM, 0);
        let c3 = svc3(NR_SOCKET, AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
        let lsn3_sa: [u8; 16] = [
            AF_INET as u8, 0, // sin_family
            0x1E, 0x71, // sin_port = 7793, network order
            127, 0, 0, 1, // sin_addr
            0, 0, 0, 0, 0, 0, 0, 0,
        ];
        leg!(
            rep,
            lsn3 >= 0
                && c3 >= 0
                && svc3(NR_BIND, lsn3 as u64, lsn3_sa.as_ptr() as u64, lsn3_sa.len() as u64) == 0
                && svc3(NR_LISTEN, lsn3 as u64, 1, 0) == 0
                && svc3(NR_CONNECT, c3 as u64, lsn3_sa.as_ptr() as u64, lsn3_sa.len() as u64) == 0,
            b"L286\n"
        );
        // The server end hangs up at once; the poll waits for its FIN to land.
        let a3 = svc3(NR_ACCEPT, lsn3 as u64, 0, 0);
        leg!(rep, a3 >= 0 && svc3(NR_CLOSE, a3 as u64, 0, 0) == 0, b"L287\n");
        let mut p3 = [PollFd { fd: c3 as i32, events: POLLIN, revents: 0 }];
        let ts_2s: [i64; 2] = [2, 0];
        let polled = svc6(NR_PPOLL, p3.as_mut_ptr() as u64, 1, ts_2s.as_ptr() as u64, 0, 8, 0);
        // One buffer + msghdr for every recvmsg below (aarch64 layout: name,
        // namelen + pad, iov, iovlen, control, controllen, flags + pad).
        let mut rbuf = [0u8; 16];
        let iov: [u64; 2] = [rbuf.as_mut_ptr() as u64, rbuf.len() as u64];
        let mut mh: [u64; 7] = [0, 0, iov.as_ptr() as u64, 1, 0, 0, 0];
        // End of stream on a NONBLOCKING socket reads 0, exactly as on a blocking one.
        leg!(
            rep,
            polled == 1 && svc3(NR_RECVMSG, c3 as u64, mh.as_mut_ptr() as u64, 0) == 0,
            b"L288\n"
        );
        svc3(NR_CLOSE, c3 as u64, 0, 0);
        svc3(NR_CLOSE, lsn3 as u64, 0, 0);

        // An EMPTY nonblocking socket answers EAGAIN, whether it was born
        // nonblocking (socket's SOCK_NONBLOCK) or made so later (F_SETFL). A fresh
        // UDP socket has no connection to read until a sendto dials one; port 9
        // (discard) never answers, so the socket stays empty.
        let discard_sa: [u8; 16] = [
            AF_INET as u8, 0, // sin_family
            0, 9, // sin_port = 9 (discard), network order
            127, 0, 0, 1, // sin_addr
            0, 0, 0, 0, 0, 0, 0, 0,
        ];
        let u = svc3(NR_SOCKET, AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
        let b = svc3(NR_SOCKET, AF_INET, SOCK_DGRAM, 0);
        leg!(
            rep,
            u >= 0
                && b >= 0
                && svc3(NR_FCNTL, u as u64, F_GETFL, 0) & (O_NONBLOCK as i64) != 0
                && svc3(NR_FCNTL, b as u64, F_GETFL, 0) & (O_NONBLOCK as i64) == 0
                && svc3(NR_FCNTL, b as u64, F_SETFL, O_NONBLOCK) == 0
                && svc3(NR_FCNTL, b as u64, F_GETFL, 0) & (O_NONBLOCK as i64) != 0,
            b"L289\n"
        );
        leg!(
            rep,
            svc6(NR_SENDTO, u as u64, b"np5".as_ptr() as u64, 3, 0,
                 discard_sa.as_ptr() as u64, discard_sa.len() as u64) == 3
                && svc3(NR_RECVMSG, u as u64, mh.as_mut_ptr() as u64, 0) == -EAGAIN
                && svc6(NR_SENDTO, b as u64, b"np5".as_ptr() as u64, 3, 0,
                        discard_sa.as_ptr() as u64, discard_sa.len() as u64) == 3
                && svc3(NR_RECVMSG, b as u64, mh.as_mut_ptr() as u64, 0) == -EAGAIN,
            b"L290\n"
        );

        // --- L291-L296 (NP-5b): datagrams, a dial and a mode change mint no fd ---
        //
        // The same class as L278-L285 in the other socket arms: UDP sendto and
        // recvmsg on an unconnected socket each opened the connection's data file
        // as a transient fd across their RPCs, and connect() parked the data file on
        // a temporary fd before moving it into the socket. Now each is a Spoor
        // outside the table, as is the ctl file F_SETFL writes netd's mode through
        // (NP-5c). A peer thread takes the lowest free number over and over while
        // this thread sends, receives, sets the mode and dials; none of those calls
        // allocates a number, so every one of the peer's copies must land on the
        // same number. (A leak of this class shows up as a copy that lands higher,
        // whenever the peer runs inside one of those RPCs.)
        let lsn2 = svc3(NR_SOCKET, AF_INET, SOCK_STREAM, 0);
        let cli2 = svc3(NR_SOCKET, AF_INET, SOCK_STREAM, 0);
        leg!(rep, lsn2 >= 0 && cli2 >= 0, b"L291\n");
        let lsn2_sa: [u8; 16] = [
            AF_INET as u8, 0, // sin_family
            0x1E, 0x70, // sin_port = 7792, network order
            127, 0, 0, 1, // sin_addr
            0, 0, 0, 0, 0, 0, 0, 0,
        ];
        leg!(
            rep,
            svc3(NR_BIND, lsn2 as u64, lsn2_sa.as_ptr() as u64, lsn2_sa.len() as u64) == 0
                && svc3(NR_LISTEN, lsn2 as u64, 1, 0) == 0,
            b"L292\n"
        );
        let lowest2 = svc3(NR_FCNTL, rep as u64, F_DUPFD, 0);
        leg!(rep, lowest2 >= 0 && svc3(NR_CLOSE, lowest2 as u64, 0, 0) == 0, b"L293\n");

        NP5_STORM_REP.store(rep as u32, Ordering::SeqCst);
        NP5_STORM_EXPECT.store(lowest2 as u64, Ordering::SeqCst);
        NP5_STORM_STOP.store(0, Ordering::SeqCst);
        NP5_STORM_BAD.store(0, Ordering::SeqCst);
        NP5_STORM_ITERS.store(0, Ordering::SeqCst);
        CTID_WORD.store(CTID_ARMED, Ordering::SeqCst);
        let storm = __viv_clone_thread(
            np5_storm_main,
            np5_stack,
            CLONE_FLAGS_THREAD,
            0,
            core::ptr::addr_of!(PTID_WORD) as u64,
            np5_tls,
            core::ptr::addr_of!(CTID_WORD) as u64,
        );
        // Wait (bounded) until the storm is running.
        let ts_10ms: [i64; 2] = [0, 10_000_000];
        let mut waits = 0u32;
        while storm > 0 && NP5_STORM_ITERS.load(Ordering::SeqCst) == 0 && waits < 200 {
            let _ = svc6(NR_PPOLL, 0, 0, ts_10ms.as_ptr() as u64, 0, 8, 0);
            waits += 1;
        }

        let mut calls_ok = true;
        let mut i = 0;
        while i < 32 {
            if svc6(NR_SENDTO, u as u64, b"np5".as_ptr() as u64, 3, 0,
                    discard_sa.as_ptr() as u64, discard_sa.len() as u64) != 3 {
                calls_ok = false;
            }
            mh[0] = 0;
            mh[1] = 0;
            if svc3(NR_RECVMSG, u as u64, mh.as_mut_ptr() as u64, 0) != -EAGAIN {
                calls_ok = false;
            }
            if svc3(NR_FCNTL, u as u64, F_SETFL, O_NONBLOCK) != 0 {
                calls_ok = false;
            }
            i += 1;
        }
        let dialed2 = svc3(NR_CONNECT, cli2 as u64, lsn2_sa.as_ptr() as u64, lsn2_sa.len() as u64) == 0;
        NP5_STORM_STOP.store(1, Ordering::SeqCst);
        let joined2 = futex_wait_until_ne(core::ptr::addr_of!(CTID_WORD), CTID_ARMED, 8)
            && CTID_WORD.load(Ordering::SeqCst) == 0;

        leg!(rep, storm > 0 && joined2 && NP5_STORM_ITERS.load(Ordering::SeqCst) > 0, b"L294\n");
        leg!(rep, calls_ok && dialed2, b"L295\n");
        leg!(rep, NP5_STORM_BAD.load(Ordering::SeqCst) == 0, b"L296\n");
        svc3(NR_CLOSE, cli2 as u64, 0, 0);
        svc3(NR_CLOSE, lsn2 as u64, 0, 0);
        svc3(NR_CLOSE, b as u64, 0, 0);
        svc3(NR_CLOSE, u as u64, 0, 0);

        // --- L297-L300 (NP-5): a disabled slot, and one readiness fid per socket --
        //
        // ppoll drops a caller-disabled entry (fd -1) before polling, so a socket
        // behind one moves down a slot, and its readiness file must move with it: a
        // socket polled by its own fd reads as always ready (it names an ordinary
        // /net file). An idle listener behind a -1 must wait out the timeout (L297),
        // and once a call is pending it must answer at ITS index (L298). Then the
        // listener's dups, a full table of them polled at once: each answers (L300).
        // L299 checks that the table is full. That they share one readiness file at
        // netd is the kernel test vivarium's to show: netd has room for one each.
        const EMFILE: i64 = 24;
        let lsn4 = svc3(NR_SOCKET, AF_INET, SOCK_STREAM, 0);
        let lsn4_sa: [u8; 16] = [
            AF_INET as u8, 0, // sin_family
            0x1E, 0x72, // sin_port = 7794, network order
            127, 0, 0, 1, // sin_addr
            0, 0, 0, 0, 0, 0, 0, 0,
        ];
        let up4 = lsn4 >= 0
            && svc3(NR_BIND, lsn4 as u64, lsn4_sa.as_ptr() as u64, lsn4_sa.len() as u64) == 0
            && svc3(NR_LISTEN, lsn4 as u64, 1, 0) == 0;
        let mut p4 = [
            PollFd { fd: -1, events: POLLIN, revents: 0 },
            PollFd { fd: lsn4 as i32, events: POLLIN, revents: 0 },
        ];
        let ts_200ms: [i64; 2] = [0, 200_000_000];
        let idle4 = svc6(NR_PPOLL, p4.as_mut_ptr() as u64, 2, ts_200ms.as_ptr() as u64, 0, 8, 0);
        leg!(rep, up4 && idle4 == 0 && p4[0].revents == 0 && p4[1].revents == 0, b"L297\n");
        let cli4 = svc3(NR_SOCKET, AF_INET, SOCK_STREAM, 0);
        let dialed4 = cli4 >= 0
            && svc3(NR_CONNECT, cli4 as u64, lsn4_sa.as_ptr() as u64, lsn4_sa.len() as u64) == 0;
        p4[1].revents = 0;
        let woke4 = svc6(NR_PPOLL, p4.as_mut_ptr() as u64, 2, ts_2s.as_ptr() as u64, 0, 8, 0);
        leg!(
            rep,
            dialed4 && woke4 == 1 && p4[0].revents == 0 && p4[1].revents == POLLIN,
            b"L298\n"
        );
        let mut dups4 = [-1i64; 62];
        let mut ndup4 = 0usize;
        while ndup4 < 62 {
            let d = svc3(NR_DUP, lsn4 as u64, 0, 0);
            if d < 0 {
                break;
            }
            dups4[ndup4] = d;
            ndup4 += 1;
        }
        leg!(rep, ndup4 == 62 && svc3(NR_DUP, lsn4 as u64, 0, 0) == -EMFILE, b"L299\n");
        let mut p63 = [PollFd { fd: lsn4 as i32, events: POLLIN, revents: 0 }; 63];
        let mut k = 0usize;
        while k < 62 {
            p63[k + 1].fd = dups4[k] as i32;
            k += 1;
        }
        let all63 = svc6(NR_PPOLL, p63.as_mut_ptr() as u64, 63, ts_2s.as_ptr() as u64, 0, 8, 0);
        let mut each_in = true;
        k = 0;
        while k < 63 {
            if p63[k].revents != POLLIN {
                each_in = false;
            }
            k += 1;
        }
        leg!(rep, all63 == 63 && each_in, b"L300\n");
        k = 0;
        while k < ndup4 {
            svc3(NR_CLOSE, dups4[k] as u64, 0, 0);
            k += 1;
        }
        let a4 = svc3(NR_ACCEPT, lsn4 as u64, 0, 0);
        if a4 >= 0 {
            svc3(NR_CLOSE, a4 as u64, 0, 0);
        }
        svc3(NR_CLOSE, cli4 as u64, 0, 0);
        svc3(NR_CLOSE, lsn4 as u64, 0, 0);
    }

    // --- L300b-L300h: a vector is one transfer -------------------------------
    //
    // readv and writev went entry by entry until 2026-12-23: a pipe that held just
    // the first entry's bytes put readv to sleep for the second's, and each entry of
    // a writev on a datagram socket went out as a datagram of its own. recvmsg took
    // what the vector had no room for off a datagram and did not say so. The other
    // end here is a conversation this program holds as files, reading and writing
    // with the address header in front (NET-DESIGN 3.5): it answers whoever asked.
    // Every wait on it is a poll of two seconds first, so that a loss is a leg.
    const NR_READV: u64 = 65;
    const NR_WRITEV: u64 = 66;
    const NR_PREAD64: u64 = 67;
    const NR_PWRITE64: u64 = 68;
    const DATA_ADDR: u64 = 1 << 61;
    const HDR: usize = 52;
    const MSG_TRUNC: u64 = 0x20;
    let mut vp = [0i32; 2];
    let (mut v1, mut v2) = ([0u8; 4], [0u8; 40]);
    let short_iov: [u64; 4] = [v1.as_mut_ptr() as u64, 4, v2.as_mut_ptr() as u64, 4];
    leg!(
        rep,
        svc3(NR_PIPE2, vp.as_mut_ptr() as u64, 0, 0) == 0
            && svc3(NR_WRITE, vp[1] as u64, b"abcd".as_ptr() as u64, 4) == 4
            && svc3(NR_READV, vp[0] as u64, short_iov.as_ptr() as u64, 2) == 4
            && v1 == *b"abcd",
        b"L300b\n"
    );
    svc3(NR_CLOSE, vp[0] as u64, 0, 0);
    svc3(NR_CLOSE, vp[1] as u64, 0, 0);

    // A write goes on until all of it is taken. Four entries of 2 KiB on a pipe that
    // holds 4 KiB: the child reads them, and answers how many bytes came and whether
    // they came in order.
    const BIG_LEN: u64 = 2 * 1024 * 1024 + 4096;
    static mut WV: [u8; 256 * 1024] = [0; 256 * 1024];
    let wv = core::ptr::addr_of_mut!(WV) as u64;
    let mut i = 0usize;
    while i < 256 * 1024 {
        core::ptr::write((wv as *mut u8).add(i), (i ^ (i >> 8)) as u8);
        i += 1;
    }
    let four: [u64; 8] = [wv, 2048, wv + 2048, 2048, wv + 4096, 2048, wv + 6144, 2048];
    let up = svc3(NR_PIPE2, vp.as_mut_ptr() as u64, 0, 0) == 0;
    let kid = if up { svc6(NR_CLONE, SIGCHLD, 0, 0, 0, 0, 0) } else { -1 };
    if kid == 0 {
        svc3(NR_CLOSE, vp[1] as u64, 0, 0);
        let (mut got, mut same) = (0usize, true);
        loop {
            let mut b = [0u8; 1000];
            let n = svc3(NR_READ, vp[0] as u64, b.as_mut_ptr() as u64, b.len() as u64);
            if n <= 0 {
                break;
            }
            for &c in &b[..n as usize] {
                same &= c == (got ^ (got >> 8)) as u8;
                got += 1;
            }
        }
        linux_exit(if got == 8192 && same { 0 } else { 1 });
    }
    let wrote = if kid > 0 { svc3(NR_WRITEV, vp[1] as u64, four.as_ptr() as u64, 4) } else { -1 };
    svc3(NR_CLOSE, vp[0] as u64, 0, 0);
    svc3(NR_CLOSE, vp[1] as u64, 0, 0);
    let mut wst: i32 = -1;
    leg!(
        rep,
        kid > 0
            && wait4_r(kid as u64, &mut wst as *mut i32 as u64, 0) == kid
            && wrote == 8192
            && wst == 0,
        b"L300b2\n"
    );

    // A file: 200 KiB in one writev, which is more than one step and more than one 9P
    // message; then all of it in one readv, page by page out of the cache.
    let two: [u64; 4] = [wv, 100 * 1024, wv + 100 * 1024, 100 * 1024];
    // The report file serves, behind its first page: it is made anew for every run.
    let vf = svc4(NR_OPENAT, AT_FDCWD, SCRATCH_PATH.as_ptr() as u64, 2, 0);
    svc3(NR_LSEEK, vf as u64, 4096, 0);
    let wrote = svc3(NR_WRITEV, vf as u64, two.as_ptr() as u64, 2);
    i = 0;
    while i < 200 * 1024 {
        core::ptr::write((wv as *mut u8).add(i), 0);
        i += 1;
    }
    svc3(NR_LSEEK, vf as u64, 4096, 0);
    let read = svc3(NR_READV, vf as u64, two.as_ptr() as u64, 2);
    let mut same = true;
    i = 0;
    while i < 200 * 1024 {
        same &= core::ptr::read((wv as *const u8).add(i)) == (i ^ (i >> 8)) as u8;
        i += 1;
    }
    let end = svc3(NR_READV, vf as u64, two.as_ptr() as u64, 2);
    svc3(NR_CLOSE, vf as u64, 0, 0);
    leg!(rep, vf >= 0 && wrote == 200 * 1024, b"L300b3\n");
    leg!(rep, read == 200 * 1024 && same && end == 0, b"L300b4\n");

    // The most one call moves, Linux's MAX_RW_COUNT: 1024 entries of 2 MiB and a page,
    // which are one buffer, on a file that takes anything.
    let big = svc6(NR_MMAP, 0, BIG_LEN, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON,
                   (-1i64) as u64, 0);
    static mut MANY: [u64; 2048] = [0; 2048];
    let many = core::ptr::addr_of_mut!(MANY) as *mut u64;
    i = 0;
    while i < 1024 {
        core::ptr::write(many.add(2 * i), big as u64);
        core::ptr::write(many.add(2 * i + 1), BIG_LEN);
        i += 1;
    }
    let nul = svc4(NR_OPENAT, AT_FDCWD, b"/dev/null\0".as_ptr() as u64, 2, 0);
    leg!(
        rep,
        big > 0 && nul >= 0 && svc3(NR_WRITEV, nul as u64, many as u64, 1024) == 0x7fff_f000,
        b"L300b5\n"
    );
    svc3(NR_CLOSE, nul as u64, 0, 0);
    svc3(NR_MUNMAP, big as u64, BIG_LEN, 0);

    if net {
        let ts_2s: [i64; 2] = [2, 0];
        let vs_ctl = svc4(NR_OPENAT, AT_FDCWD, b"/net/udp/clone\0".as_ptr() as u64, 2, 0);
        let mut path = *b"/net/udp/\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0";
        let mut num = [0u8; 8];
        let got = svc3(NR_READ, vs_ctl as u64, num.as_mut_ptr() as u64, num.len() as u64);
        let mut at = 9;
        for &c in num.iter().take(if got > 0 { got as usize } else { 0 }) {
            if c.is_ascii_digit() {
                path[at] = c;
                at += 1;
            }
        }
        path[at..at + 5].copy_from_slice(b"/data");
        let verb = b"announce 127.0.0.1!7795";
        let vs = if svc3(NR_WRITE, vs_ctl as u64, verb.as_ptr() as u64, verb.len() as u64) > 0 {
            svc4(NR_OPENAT, AT_FDCWD, path.as_ptr() as u64, 2, 0)
        } else {
            -1
        };
        leg!(rep, vs_ctl >= 0 && at > 9 && vs >= 0, b"L300c\n");
        let vs_sa: [u8; 16] = [
            AF_INET as u8, 0, // sin_family
            0x1E, 0x73, // sin_port = 7795, network order
            127, 0, 0, 1, // sin_addr
            0, 0, 0, 0, 0, 0, 0, 0,
        ];
        let mut dg = [0u8; HDR + 64];
        let mut ps = [PollFd { fd: vs as i32, events: POLLIN, revents: 0 }];

        // One vector of three entries, one of them empty: one datagram.
        let du = svc3(NR_SOCKET, AF_INET, SOCK_DGRAM, 0);
        let out_iov: [u64; 6] = [b"one ".as_ptr() as u64, 4, 0, 0, b"datagram".as_ptr() as u64, 8];
        leg!(
            rep,
            du >= 0
                && svc3(NR_CONNECT, du as u64, vs_sa.as_ptr() as u64, vs_sa.len() as u64) == 0
                && svc3(NR_WRITEV, du as u64, out_iov.as_ptr() as u64, 3) == 12
                && svc6(NR_PPOLL, ps.as_mut_ptr() as u64, 1, ts_2s.as_ptr() as u64, 0, 8, 0) == 1
                && svc4(NR_PREAD64, vs as u64, dg.as_mut_ptr() as u64, dg.len() as u64, DATA_ADDR)
                    == HDR as i64 + 12
                && dg[HDR..HDR + 12] == *b"one datagram",
            b"L300d\n"
        );
        svc3(NR_CLOSE, du as u64, 0, 0);

        // An unconnected socket asks; the answers are 40 bytes and 14, the room is 14.
        let du = svc3(NR_SOCKET, AF_INET, SOCK_DGRAM, 0);
        ps[0].revents = 0;
        leg!(
            rep,
            du >= 0
                && svc6(NR_SENDTO, du as u64, b"ask".as_ptr() as u64, 3, 0,
                        vs_sa.as_ptr() as u64, vs_sa.len() as u64) == 3
                && svc6(NR_PPOLL, ps.as_mut_ptr() as u64, 1, ts_2s.as_ptr() as u64, 0, 8, 0) == 1
                && svc4(NR_PREAD64, vs as u64, dg.as_mut_ptr() as u64, dg.len() as u64, DATA_ADDR)
                    == HDR as i64 + 3,
            b"L300e\n"
        );
        let mut i = 0;
        while i < 40 {
            dg[HDR + i] = 0x40 + i as u8;
            i += 1;
        }
        leg!(
            rep,
            svc4(NR_PWRITE64, vs as u64, dg.as_ptr() as u64, HDR as u64 + 40, DATA_ADDR)
                == HDR as i64 + 40
                && svc4(NR_PWRITE64, vs as u64, dg.as_ptr() as u64, HDR as u64 + 14, DATA_ADDR)
                    == HDR as i64 + 14,
            b"L300f\n"
        );
        let mut from = [0u8; 16];
        let in_iov: [u64; 6] =
            [v1.as_mut_ptr() as u64, 4, 0, 0, v2.as_mut_ptr() as u64, 10];
        let mut pd = [PollFd { fd: du as i32, events: POLLIN, revents: 0 }];
        let mut k = 0;
        while k < 2 {
            let mut mv: [u64; 7] = [from.as_mut_ptr() as u64, 16, in_iov.as_ptr() as u64, 3, 0, 9, 0x7777];
            from = [0; 16];
            v2 = [0; 40];
            pd[0].revents = 0;
            let ok = svc6(NR_PPOLL, pd.as_mut_ptr() as u64, 1, ts_2s.as_ptr() as u64, 0, 8, 0) == 1
                && svc3(NR_RECVMSG, du as u64, mv.as_mut_ptr() as u64, 0) == 14
                && v1 == [0x40, 0x41, 0x42, 0x43]
                && v2[0] == 0x44
                && v2[9] == 0x4D
                && v2[10] == 0
                && from == vs_sa
                && mv[1] as u32 == 16
                && mv[5] == 0
                && mv[6] as u32 as u64 == if k == 0 { MSG_TRUNC } else { 0 };
            leg!(rep, ok, if k == 0 { b"L300g\n" } else { b"L300h\n" });
            k += 1;
        }
        svc3(NR_CLOSE, du as u64, 0, 0);
        svc3(NR_CLOSE, vs as u64, 0, 0);
        svc3(NR_CLOSE, vs_ctl as u64, 0, 0);
    }

    // --- L170-L176 (LINEAGE L-6b): wait4 -------------------------------------
    //
    // Two zombies are outstanding here by construction -- `fpid` from the L156
    // fork and `cpid` from the L160 vfork -- so these legs reap what the
    // preceding ones created rather than manufacturing a subject. That is also
    // what discharges L156's stated gap: with a PRIVATE address space the fork
    // child had no channel back, so "the child RAN" could not be asserted until
    // there was a reap to assert it with.
    let mut st: i32 = -1;

    // BY-PID, BLOCKING. Returning fpid proves the child reached linux_exit --
    // it ran the frame L-3b copied for it, on its own address space, to
    // completion.
    leg!(
        rep,
        wait4_r(fpid as u64, &mut st as *mut i32 as u64, 0) == fpid,
        b"L170\n"
    );
    // WIFEXITED(st) && WEXITSTATUS(st) == 0. Proves the status was WRITTEN
    // (it was poisoned to -1 above), not that it was packed -- 0 packs to 0,
    // so the encoding proof needs a NON-ZERO exit and gets one at L173.
    leg!(rep, (st & 0x7f) == 0 && ((st >> 8) & 0xff) == 0, b"L170b\n");

    // COW PRIVACY, from the parent's side. The child wrote 0x22222222 into the
    // witness before exiting; the reap above orders that write strictly before
    // this read. Our copy must still hold the original -- L-4b's break gave the
    // child its own page, and if it had not, the parent's .data would now be
    // carrying the child's store.
    leg!(
        rep,
        unsafe { core::ptr::read_volatile(core::ptr::addr_of!(COW_WITNESS)) } == 0x1111_1111,
        b"L170c\n"
    );

    // THE ANY-CHILD SELECTOR (-1), reaping the vfork child. wait_pid_for's
    // selectors ARE Linux's, so this passes through unjudged -- the leg proves
    // that correspondence end-to-end rather than only in a comment.
    st = -1;
    leg!(
        rep,
        wait4_r((-1i64) as u64, &mut st as *mut i32 as u64, 0) == cpid,
        b"L171\n"
    );

    // THE PACKED-STATUS PROOF, which needs a child that exits NON-ZERO: the
    // kernel returns the RAW exit status unless a PTY-1e flag was passed, and
    // this wait passes none, so the translator must pack. Raw 7 would fail
    // WIFEXITED outright ((7 & 0x7f) != 0 reads as "killed by signal 7"), and
    // packed 7 is 0x700. The two are distinguishable, which 0 was not.
    //
    // #91 (LANDED): this asserts a DISTINCTIVE non-1 code (7) -- a value the
    // pre-#91 collapse could never deliver (sys_exits_handler / exit_group both
    // turned every non-zero into "fail" -> 1). The child's real exit byte now
    // survives end to end through exit_group(7) -> proc_group_terminate_code ->
    // wait4, which asserting == 7 (not == 1) proves.
    let xpid = svc6(NR_CLONE, SIGCHLD, 0, 0, 0, 0, 0);
    if xpid == 0 {
        unsafe { linux_exit(7) }             // the child; never returns
    }
    leg!(rep, xpid > 0, b"L172\n");
    st = -1;
    leg!(
        rep,
        wait4_r(xpid as u64, &mut st as *mut i32 as u64, 0) == xpid,
        b"L172b\n"
    );
    leg!(rep, (st & 0x7f) == 0 && ((st >> 8) & 0xff) == 7, b"L173\n");

    // ECHILD. Every child is now reaped, so this is the reap-loop termination
    // condition -- and the errno is the point: a bare -1 would reach a Linux
    // libc as EPERM (the #100 class), which is not a refusal a shell can act
    // on. T_E_CHILD was appended for exactly this line.
    leg!(
        rep,
        svc4(NR_WAIT4, (-1i64) as u64, &mut st as *mut i32 as u64, WNOHANG, 0)
            == NEG_ECHILD,
        b"L174\n"
    );

    // THE COLLISION GUARD, end-to-end. WEXITED is waitid's flag, and its VALUE
    // is Thylacine's WAIT_CONTINUED -- so a translator that passed the option
    // word through would silently opt this call into continue-reports and the
    // packed encoding, and (having no children) it would answer ECHILD like the
    // line above. ENOSYS vs ECHILD is precisely what tells the allow-list from
    // a passthrough.
    leg!(
        rep,
        wait4_r((-1i64) as u64, &mut st as *mut i32 as u64, WEXITED)
            == NEG_ENOSYS,
        b"L175\n"
    );

    // rusage declines rather than being zeroed. musl's waitpid passes a literal
    // 0, so this only turns away a deliberate wait4(..., &ru) -- and turning it
    // away beats reporting a child that used no CPU.
    let mut ru: [u64; 18] = [0; 18];
    leg!(
        rep,
        svc4(NR_WAIT4, (-1i64) as u64, &mut st as *mut i32 as u64, 0,
             &mut ru as *mut [u64; 18] as u64) == NEG_ENOSYS,
        b"L176\n"
    );

    // NOT PROVEN HERE, and named rather than left as a silence: the WNOHANG
    // "alive but nothing to report" return of 0. It needs a child that is
    // reliably alive-and-not-yet-exited at a chosen instant, which needs a
    // synchronisation channel this phenotype does not have (pipe2 is not a row,
    // and a private address space rules out shared memory). Timing a loop would
    // be a flake in a boot-fatal probe. L-6c's shell exercises it naturally.

    // --- L164-L169 (LINEAGE L-6a): execve ------------------------------------
    //
    // ONLY THE FAILING SHAPES, and that is a coverage decision worth stating: a
    // SUCCESSFUL execve replaces this image, so the probe would stop being the
    // probe and could never report. The native /exec-probe already proves the
    // success path end to end (it is the same sys_execve_core), so what is left
    // uncovered here is exactly the phenotype's own work -- the `char *const
    // argv[]` walk -- and a failing execve exercises ALL of it.
    //
    // THE ERRNO IS THE DISCRIMINATOR. A resolve that fails answers ENOENT, and
    // reaching the resolve at all means the walk measured every string, built
    // the blob, and passed the core's NUL-count-vs-argc self-check. A builder
    // bug produces EINVAL from that check instead, so ENOENT is a positive
    // statement about the blob and not merely "it failed".
    let miss = b"/nonexistent-l6a\0";
    let a0 = b"argv0\0";
    let a1 = b"a longer second argument\0";
    let argv_ok: [u64; 3] = [a0.as_ptr() as u64, a1.as_ptr() as u64, 0];

    leg!(
        rep,
        svc3(NR_EXECVE, miss.as_ptr() as u64, argv_ok.as_ptr() as u64, 0)
            == NEG_ENOENT,
        b"L164\n"
    );

    // L369-L370: operator vote 26. A file that resolves and may run, and is no image,
    // reads ENOEXEC: text, and then nothing at all. The bundle supplies both, 0755. ENOENT
    // would mean the bundle lost them and EACCES that their x bit did not take.
    {
        const NEG_ENOEXEC: i64 = -8;
        leg!(rep, svc3(NR_EXECVE, b"/pheno-notelf\0".as_ptr() as u64, argv_ok.as_ptr() as u64, 0)
            == NEG_ENOEXEC, b"L369\n");
        leg!(rep, svc3(NR_EXECVE, b"/pheno-empty\0".as_ptr() as u64, argv_ok.as_ptr() as u64, 0)
            == NEG_ENOEXEC, b"L370\n");
        // L373: operator vote 32. The program is fine and its interpreter is no image, so
        // a shell must not take the program for a script. Only the bundle's file gives
        // this answer: a loader that never reached the interpreter reads something else.
        const NEG_ELIBBAD: i64 = -80;
        leg!(rep, svc3(NR_EXECVE, b"/pheno-badinterp\0".as_ptr() as u64, argv_ok.as_ptr() as u64, 0)
            == NEG_ELIBBAD, b"L373\n");
        // L374: operator vote 33. A W+X image may not run: not a script's reading.
        leg!(rep, svc3(NR_EXECVE, b"/pheno-wx\0".as_ptr() as u64, argv_ok.as_ptr() as u64, 0)
            == NEG_EACCES, b"L374\n");
    }

    // A NULL argv is argc == 0, the Shape-A frame. Linux itself tolerates it
    // (with a warning since 5.18), and the blob builder must produce no blob at
    // all rather than a zero-length one -- the core rejects `argc == 0` paired
    // with a non-zero length, so a builder that emitted an empty buffer here
    // would answer EINVAL.
    leg!(
        rep,
        svc3(NR_EXECVE, miss.as_ptr() as u64, 0, 0) == NEG_ENOENT,
        b"L165\n"
    );

    // THE ENVP DECLINE IS GONE (#140). It used to answer ENOSYS here -- checked
    // BEFORE the path, so a non-empty envp declined even when the path was the
    // thing that did not exist. Now envp is honoured, so this call gets no
    // further than the missing path and answers ENOENT like every other leg.
    //
    // Asserting ENOENT is a WEAK leg on its own: it is the same answer L167
    // gives, so it proves the decline was removed but says nothing about
    // whether the environment arrives. L182-L184 below are the delivery proof.
    let e0 = b"FOO=bar\0";
    let envp_full: [u64; 2] = [e0.as_ptr() as u64, 0];
    leg!(
        rep,
        svc3(NR_EXECVE, miss.as_ptr() as u64, argv_ok.as_ptr() as u64,
             envp_full.as_ptr() as u64) == NEG_ENOENT,
        b"L166\n"
    );

    // An EMPTY envp is honoured exactly rather than refused: the guest asked
    // for nothing and gets nothing. Both spellings -- a NULL pointer (L164/165
    // above) and a present-but-empty array.
    let envp_empty: [u64; 1] = [0];
    leg!(
        rep,
        svc3(NR_EXECVE, miss.as_ptr() as u64, argv_ok.as_ptr() as u64,
             envp_empty.as_ptr() as u64) == NEG_ENOENT,
        b"L167\n"
    );

    // A bad path pointer must fault-close rather than reach the walk.
    leg!(
        rep,
        svc3(NR_EXECVE, 0, argv_ok.as_ptr() as u64, 0) == NEG_EFAULT,
        b"L168\n"
    );

    // AND WE ARE STILL HERE. The L-2a ordering property -- everything that can
    // fail happens before anything observable changes -- reached through the
    // SECOND front end. Six failed execves and the caller still owns its image,
    // its stack and its report fd.
    leg!(
        rep,
        svc3(NR_WRITE, rep as u64, b"".as_ptr() as u64, 0) == 0,
        b"L169\n"
    );

    // --- L177-L179 (#151): close-on-exec, ACROSS A REAL execve ---------------
    //
    // The kernel unit tests prove `handle_close_on_exec` does what it says.
    // NOTHING ELSE PROVES IT IS WIRED INTO execve -- delete the call from
    // `sys_execve_core` and every one of them still passes. This is that leg,
    // and it needs a real exec, so it needs an image we can afford to lose.
    //
    // A fork gives us one. The child re-execs THIS binary in a third mode, so
    // something survives to report; the parent stays behind to reap.
    //
    // FIXED fd numbers, because the re-execed image has no memory of what the
    // pre-exec one chose -- it must be able to NAME the descriptors by
    // construction. `F_DUPFD`'s minimum is what makes that possible, so the leg
    // exercises the very argument the shell's savefd() needs.
    let kid = svc6(NR_CLONE, SIGCHLD, 0, 0, 0, 0, 0);
    if kid == 0 {
        // 20: the child's report channel -- plain, so the sweep must SPARE it.
        //     That it survives is not incidental; without it a failing child
        //     could not say so.
        // 21: close-on-exec -- must be GONE on the far side.
        // 22: plain -- must be LIVE, which is what stops "the sweep closed
        //     everything" from passing as success.
        svc3(NR_FCNTL, rep as u64, F_DUPFD, 20);
        svc3(NR_FCNTL, rep as u64, F_DUPFD_CLOEXEC, 21);
        svc3(NR_FCNTL, rep as u64, F_DUPFD, 22);

        let selfp = b"/bin/viv-pheno-probe\0";
        let c0 = b"viv-pheno-probe\0";
        let c1 = b"cloexec-child\0";
        let cargv: [u64; 3] = [c0.as_ptr() as u64, c1.as_ptr() as u64, 0];
        svc3(NR_EXECVE, selfp.as_ptr() as u64, cargv.as_ptr() as u64, 0);
        // Only reachable if the exec FAILED. Distinct from the child's own
        // verdict exits so the two cannot be confused -- though #91 collapses
        // every non-zero to 1, so today only zero/non-zero is readable.
        linux_exit(9)
    }
    leg!(rep, kid > 0, b"L177\n");
    st = -1;
    leg!(
        rep,
        wait4_r(kid as u64, &mut st as *mut i32 as u64, 0) == kid,
        b"L178\n"
    );
    // Exited cleanly => the re-execed image found 21 closed and 22 open.
    leg!(rep, (st & 0x7f) == 0 && ((st >> 8) & 0xff) == 0, b"L179\n");

    // --- L182-L184 (#140): the environment ARRIVES, across a real execve -----
    //
    // L166 above only proves the decline was removed. What nothing else proves
    // is that the strings reach the new image's stack -- and that is the whole
    // task: for years the kernel wrote a lone NULL for envp no matter what it
    // was asked, and every test passed, because a Proc with an empty
    // environment and one whose environment was DROPPED look identical.
    //
    // So this hands a known envp to a real execve and has the far side read its
    // OWN startup frame back. Same shape as the close-on-exec legs above, and
    // for the same reason: only a real exec can be wrong here.
    let kid2 = svc6(NR_CLONE, SIGCHLD, 0, 0, 0, 0, 0);
    if kid2 == 0 {
        // 20 again: the child's report channel, so a failing child can say
        // WHICH way it went wrong rather than just dying.
        svc3(NR_FCNTL, rep as u64, F_DUPFD, 20);

        let selfp = b"/bin/viv-pheno-probe\0";
        let c0 = b"viv-pheno-probe\0";
        let c1 = b"env-child\0";
        let cargv: [u64; 3] = [c0.as_ptr() as u64, c1.as_ptr() as u64, 0];
        // TWO records, so the far side can check ORDER and the terminator, not
        // just presence. Distinctive names -- a single "FOO=bar" could in
        // principle have come from somewhere else.
        let v0 = b"VIVENVA=alpha\0";
        let v1 = b"VIVENVB=beta\0";
        let cenvp: [u64; 3] = [v0.as_ptr() as u64, v1.as_ptr() as u64, 0];
        svc3(NR_EXECVE, selfp.as_ptr() as u64, cargv.as_ptr() as u64,
             cenvp.as_ptr() as u64);
        linux_exit(9)                      // only reachable if the exec FAILED
    }
    leg!(rep, kid2 > 0, b"L182\n");
    st = -1;
    leg!(
        rep,
        wait4_r(kid2 as u64, &mut st as *mut i32 as u64, 0) == kid2,
        b"L183\n"
    );
    leg!(rep, (st & 0x7f) == 0 && ((st >> 8) & 0xff) == 0, b"L184\n");

    // --- L187-L192 (#155): pipe2 --------------------------------------------
    // The unit test proves the DECISION (which flags are in the domain). These
    // legs prove the SHELL, which the unit test cannot reach: the int[2] lands
    // in the guest's memory, the descriptors are real and connected, the flag is
    // applied to both ends, and a failed copy-out gives the two fds BACK.
    let mut fds: [i32; 2] = [-1, -1];
    leg!(rep, svc3(NR_PIPE2, fds.as_mut_ptr() as u64, 0, 0) == 0, b"L187\n");

    // Connected, not merely allocated. A pair of descriptors that read nothing
    // would satisfy "returned 0 and wrote two numbers" perfectly.
    let tx: [u8; 1] = [0x5a];
    let mut rx: [u8; 1] = [0];
    leg!(
        rep,
        fds[0] >= 0
            && fds[1] >= 0
            && fds[0] != fds[1]
            && svc3(NR_WRITE, fds[1] as u64, tx.as_ptr() as u64, 1) == 1
            && svc3(NR_READ, fds[0] as u64, rx.as_mut_ptr() as u64, 1) == 1
            && rx[0] == 0x5a,
        b"L188\n"
    );
    let _ = svc3(NR_CLOSE, fds[0] as u64, 0, 0);
    let _ = svc3(NR_CLOSE, fds[1] as u64, 0, 0);

    // O_CLOEXEC on BOTH ends -- pipe2's flag is not per-end, and applying it to
    // only the read end would still pass any check that looked at one fd.
    let mut cfds: [i32; 2] = [-1, -1];
    leg!(
        rep,
        svc3(NR_PIPE2, cfds.as_mut_ptr() as u64, O_CLOEXEC, 0) == 0
            && svc3(NR_FCNTL, cfds[0] as u64, F_GETFD, 0) == 1
            && svc3(NR_FCNTL, cfds[1] as u64, F_GETFD, 0) == 1,
        b"L189\n"
    );
    let _ = svc3(NR_CLOSE, cfds[0] as u64, 0, 0);
    let _ = svc3(NR_CLOSE, cfds[1] as u64, 0, 0);

    // The allow-list, from the guest side. O_NONBLOCK is a flag Linux's pipe2
    // really does accept, so this leg is the difference between a domain that
    // was chosen and one that admits whatever it was not told about.
    leg!(
        rep,
        svc3(NR_PIPE2, fds.as_mut_ptr() as u64, O_NONBLOCK, 0) == NEG_ENOSYS,
        b"L190\n"
    );

    // The copy-out failure path, which is the ONLY way to reach the cleanup.
    // A NULL pointer would not do: it is refused by the range check BEFORE the
    // pipe is made, so it would exercise the cheap rejection and report success
    // for a shell that leaks. This VA is inside the uaccess band (< 2^47) and
    // far above anything a Proc maps, so the range check passes and the STORE
    // is what fails -- with two live descriptors already in hand.
    leg!(
        rep,
        svc3(NR_PIPE2, UNMAPPED_USER_VA, 0, 0) == NEG_EFAULT,
        b"L191\n"
    );

    // And the leak assertion the previous leg sets up. 600 failures burn 1200
    // descriptors if the cleanup does not run -- past the 1024 a Linux program
    // may hold -- so a leaking shell cannot get through this and still make one
    // more pipe.
    let mut i = 0;
    while i < 600 {
        let _ = svc3(NR_PIPE2, UNMAPPED_USER_VA, 0, 0);
        i += 1;
    }
    leg!(rep, svc3(NR_PIPE2, fds.as_mut_ptr() as u64, 0, 0) == 0, b"L192\n");
    let _ = svc3(NR_CLOSE, fds[0] as u64, 0, 0);
    let _ = svc3(NR_CLOSE, fds[1] as u64, 0, 0);

    // --- L193-L199 (#157): dup3 ---------------------------------------------
    // The unit tests prove the DECISION (the flags domain) and the PRIMITIVE
    // (handle_dup_to's index, rights, flag and counter behaviour). These legs
    // prove the SHELL, which neither can reach: Linux's check ORDER, the
    // EINVAL-not-ENOSYS distinction, and the socktab obligations -- which need
    // a live /net socket and so exist only in-guest.

    // The redirection itself, which is the whole reason the row exists. Write
    // through the DUPLICATE and read from the original pipe's read end: a dup3
    // that returned the right number while wiring nothing would pass a check
    // that only looked at the return value.
    let mut pfd: [i32; 2] = [-1, -1];
    let _ = svc3(NR_PIPE2, pfd.as_mut_ptr() as u64, 0, 0);
    let dup_at: u64 = 30;
    let tx2: [u8; 1] = [0x7e];
    let mut rx2: [u8; 1] = [0];
    leg!(
        rep,
        svc3(NR_DUP3, pfd[1] as u64, dup_at, 0) == dup_at as i64
            && svc3(NR_WRITE, dup_at, tx2.as_ptr() as u64, 1) == 1
            && svc3(NR_READ, pfd[0] as u64, rx2.as_mut_ptr() as u64, 1) == 1
            && rx2[0] == 0x7e,
        b"L193\n"
    );

    // THE ARGUMENT ERRORS, in Linux's own order and with Linux's own errnos.
    // A bad flag is EINVAL, NOT the ENOSYS decline every other T2 row gives --
    // this row's served set is EQUAL to Linux's, so refusing O_NONBLOCK here is
    // us reproducing Linux exactly rather than declining to serve. Getting this
    // wrong is invisible to the unit test, which sees only the verdict.
    leg!(
        rep,
        svc3(NR_DUP3, pfd[0] as u64, dup_at, O_NONBLOCK) == NEG_EINVAL,
        b"L194\n"
    );
    // old == new is EINVAL even though both are perfectly good descriptors --
    // the documented dup2/dup3 difference. musl's dup2 never sends it (it
    // short-circuits via fcntl first), so only a direct dup3 reaches this.
    leg!(
        rep,
        svc3(NR_DUP3, pfd[0] as u64, pfd[0] as u64, 0) == NEG_EINVAL,
        b"L195\n"
    );
    // ...and EINVAL WINS OVER EBADF when both apply, because the equality check
    // precedes the lookup. 250 is inside the table but empty, so `old == new`
    // is being asserted against a pair that would otherwise be EBADF.
    leg!(
        rep,
        svc3(NR_DUP3, 250, 250, 0) == NEG_EINVAL
            && svc3(NR_DUP3, 250, dup_at, 0) == NEG_EBADF
            && svc3(NR_DUP3, pfd[0] as u64, 100000, 0) == NEG_EBADF,
        b"L196\n"
    );

    // close-on-exec is taken from the FLAG, not inherited. Flag the source
    // first so a dup3 that copied the source's bit instead would come out 1.
    let _ = svc3(NR_FCNTL, pfd[0] as u64, F_SETFD, FD_CLOEXEC);
    leg!(
        rep,
        svc3(NR_DUP3, pfd[0] as u64, 31, 0) == 31
            && svc3(NR_FCNTL, 31, F_GETFD, 0) == 0
            && svc3(NR_DUP3, pfd[0] as u64, 32, O_CLOEXEC) == 32
            && svc3(NR_FCNTL, 32, F_GETFD, 0) == 1,
        b"L197\n"
    );
    let _ = svc3(NR_CLOSE, 31, 0, 0);
    let _ = svc3(NR_CLOSE, 32, 0, 0);
    let _ = svc3(NR_CLOSE, dup_at, 0, 0);

    // THE ALIAS RULE (the socktab-across-images vote, operator A 2026-08-18;
    // VIVARIUM 5.5.2): dup3 of a socket source no longer DECLINES -- the target
    // number gets its OWN copy of the row (fresh epoch). This leg used to pin
    // the #157 decline as a DECISION rather than an oversight; it now pins the
    // replacement the same way. A UDP socket cannot listen (L57's EOPNOTSUPP),
    // which is the discriminator: EOPNOTSUPP on 33 means the alias IS a
    // tracked socket, ENOTSOCK would mean the number got no row. The source
    // stays tracked, closing the alias drops only its own row: afterwards the
    // source still listens EOPNOTSUPP, 33 is CLOSED (F_GETFD and listen both
    // say EBADF -- Linux's sockfd_lookup_light fails before any socket check;
    // this leg pinned ENOTSOCK for a closed fd until the socktab holotype F5),
    // and the alias rule's NEGATIVE half: a plain file (the report fd) dup3'd
    // onto 33 is a live non-socket, so listen(33) is ENOTSOCK -- the answer
    // Linux gives for a file fd, and proof that a non-socket source mints no
    // row on the number it lands on.
    if net {
        let sd = svc3(NR_SOCKET, AF_INET, SOCK_DGRAM, 0);
        leg!(
            rep,
            sd >= 0 && svc3(NR_DUP3, sd as u64, 33, 0) == 33
                && svc3(NR_LISTEN, 33, 1, 0) == -EOPNOTSUPP
                && svc3(NR_LISTEN, sd as u64, 1, 0) == -EOPNOTSUPP
                && svc3(NR_CLOSE, 33, 0, 0) == 0
                && svc3(NR_LISTEN, sd as u64, 1, 0) == -EOPNOTSUPP
                && svc3(NR_FCNTL, 33, F_GETFD, 0) == -EBADF
                && svc3(NR_LISTEN, 33, 1, 0) == -EBADF
                && svc3(NR_DUP3, rep as u64, 33, 0) == 33
                && svc3(NR_LISTEN, 33, 1, 0) == -ENOTSOCK
                && svc3(NR_CLOSE, 33, 0, 0) == 0,
            b"L198\n"
        );

        // THE fd-FREEING OBLIGATION, from the guest side, and the reason it cannot
        // be a unit test: dup3 CLOSES its target, so a socktab entry keyed on that
        // number must not outlive it. Overwrite the socket fd with the pipe's read
        // end, then bind() the number. With the drop, viv_sock_bind finds no entry
        // and answers ENOTSOCK. WITHOUT it, bind finds the stale FRESH entry and
        // SUCCEEDS -- stamping an address onto a connection the fd no longer names.
        let mut sa: [u8; 16] = [0; 16];
        sa[0] = 2; // AF_INET, little-endian u16
        sa[2] = 0x1f;
        sa[3] = 0x90; // port 8080, network order
        leg!(
            rep,
            svc3(NR_DUP3, pfd[0] as u64, sd as u64, 0) == sd
                && svc3(NR_BIND, sd as u64, sa.as_ptr() as u64, 16) == -ENOTSOCK,
            b"L199\n"
        );
        let _ = svc3(NR_CLOSE, sd as u64, 0, 0);
    }
    let _ = svc3(NR_CLOSE, pfd[0] as u64, 0, 0);
    let _ = svc3(NR_CLOSE, pfd[1] as u64, 0, 0);

    // --- L200-L204 (#218): MNOEXEC is LIVE on this container's mounts -------
    //
    // #217 proved every kernel link in isolation (5 sabotages, 5 distinct
    // attributions). The link nothing proved is the LAST one: that viv's ACTUAL
    // mounts carry the bit in a running container. Every arc gate passing shows
    // only that noexec does not BREAK a container -- not that it is APPLIED to
    // one, and those are two readings of the same green. Had some path dropped
    // the flag between viv's t_mount and PgrpMount.flags, the whole tree would
    // still be green, which is the standing "boot OK does not prove a gate is
    // wired" rule.
    //
    // THE PAIR IS CHOSEN SO ONLY THE MOUNT FLAG DIFFERS:
    //   /bin/viv-pheno-probe   dev9p, may_back_exec, arrived by CHROOT -> R+X ok
    //   /proc/meminfo          dev9p, may_back_exec, MNOEXEC MOUNT     -> refused
    // Same Dev, same mapping machinery, same phenotype arm. /env and the /dev
    // leaves cannot witness this AT ALL: the may_back_exec FLOOR (#217 F1)
    // refuses them before the mount flag is ever consulted, so a denial there
    // would prove nothing about MNOEXEC. Choosing a target the floor does NOT
    // cover is the entire point of the pair.
    const XMAP: u64 = 4096;
    let selfp2 = b"/bin/viv-pheno-probe\0";
    let fd_self = svc4(NR_OPENAT, AT_FDCWD, selfp2.as_ptr() as u64, O_RDONLY, 0);
    leg!(rep, fd_self >= 0, b"L200\n");
    // CONTROL 1: an R+X FILE mapping is reachable here at all. Without it the
    // deny leg is satisfied by "a container can never map R+X", which is a
    // different and much weaker claim than "this mount forbids it".
    let xok = svc6(NR_MMAP, 0, XMAP, PROT_READ | PROT_EXEC, MAP_PRIVATE,
                   fd_self as u64, 0);
    leg!(rep, xok > 0 && !(-4095..0).contains(&xok), b"L201\n");
    let _ = svc3(NR_MUNMAP, xok as u64, XMAP, 0);
    let _ = svc3(NR_CLOSE, fd_self as u64, 0, 0);

    let memp = b"/proc/meminfo\0";
    let fd_mem = svc4(NR_OPENAT, AT_FDCWD, memp.as_ptr() as u64, O_RDONLY, 0);
    leg!(rep, fd_mem >= 0, b"L202\n");
    // CONTROL 2: the file on the noexec mount IS mappable without PROT_EXEC.
    // noexec bounds what may become CODE, not what may be read -- and without
    // this leg the deny below is satisfied by the file being unmappable, the fd
    // being bad, or the mount being broken.
    let rok = svc6(NR_MMAP, 0, XMAP, PROT_READ, MAP_PRIVATE, fd_mem as u64, 0);
    leg!(rep, rok > 0 && !(-4095..0).contains(&rok), b"L203\n");
    let _ = svc3(NR_MUNMAP, rok as u64, XMAP, 0);
    // THE WITNESS. Same fd that just mapped cleanly, one bit added.
    leg!(
        rep,
        svc6(NR_MMAP, 0, XMAP, PROT_READ | PROT_EXEC, MAP_PRIVATE,
             fd_mem as u64, 0) == NEG_EPERM,
        b"L204\n"
    );
    let _ = svc3(NR_CLOSE, fd_mem as u64, 0, 0);

    // === bug-2 (VIVARIUM.md 6.23): the deterministic handler-escape driver ===
    // The fails-without-fix control r5f9-ash.exp could not be (it is a
    // regression net -- 6/6 with OR without the fix). Force a siglongjmp escape
    // out of a SIGPIPE handler, then deliver a SECOND SIGPIPE across it. With
    // the fix the stuck in_handler latch is cleared at the escape's first EL0
    // entry and the second delivery lands (the handler fires twice); without it
    // the N-3 guard refuses the second (the handler fires once) -> L248 red.
    {
        // Self-contained: install the escape handler + unblock SIGPIPE here,
        // whatever disposition the prior legs left it in.
        let eksa: [u64; 4] =
            [esc_handler_addr(), SA_RESTORER | SA_SIGINFO, restorer_addr(), 0];
        leg!(
            rep,
            svc4(NR_RT_SIGACTION, SIGPIPE, eksa.as_ptr() as u64, 0, 8) == 0,
            b"L245\n"
        );
        let pset = bit(SIGPIPE);
        let _ = svc4(NR_RT_SIGPROCMASK, SIG_UNBLOCK,
                     &pset as *const u64 as u64, 0, 8);

        let jv = esc_setjmp(&raw mut ESC_JMP as *mut u64);
        if jv == 0 {
            // First pass: raise SIGPIPE (a one-byte write to the reader-less fd
            // 0). The handler MUST escape via longjmp and never let this write
            // return -- reaching the leg below means the escape did not happen
            // (delivery broke, or the handler returned normally).
            let byte: u8 = b'e';
            let _ = svc3(NR_WRITE, 0, &byte as *const u8 as u64, 1);
            leg!(rep, false, b"L246\n");
        }
        // Escaped. The handler ran exactly once and jumped back here; the kernel
        // latch is now stuck (no rt_sigreturn ran), and SIGPIPE is still blocked
        // by the handler's auto-mask that no sigreturn will lift.
        leg!(rep, esc_fired() == 1 && esc_phase() == 1, b"L247\n");
        // This unblock is ALSO the EL0-entry syscall the fix uses to observe the
        // escape (sp >= note_saved_sp_el0) and clear the stuck latch.
        let _ = svc4(NR_RT_SIGPROCMASK, SIG_UNBLOCK,
                     &pset as *const u64 as u64, 0, 8);
        // The SECOND delivery -- the whole point. Fires iff the latch was
        // cleared; the handler is now in phase 1, so it counts and returns
        // normally through the restorer.
        let byte2: u8 = b'E';
        let _ = svc3(NR_WRITE, 0, &byte2 as *const u8 as u64, 1);
        leg!(rep, esc_fired() == 2 && esc_phase() == 1, b"L248\n");
    }

    // --- the time family (clock_gettime 113 + gettimeofday 169) -------------
    // Each leg is deterministic fail-without-fix: before the translators land,
    // these numbers FORWARD -> -ENOSYS, so the `== 0` guard is false and the
    // marker is written. curl/git/TLS all bound their waits with these.
    {
        // L249: clock_gettime(REALTIME) writes a wall clock seeded from the RTC.
        // The 1970 epoch that a no-write ENOSYS leaves behind is far below the
        // floor, and tv_nsec must be a real sub-second remainder.
        let mut rt = [0u64; 2];
        let before = monotonic_now();
        let rc = svc3(NR_CLOCK_GETTIME, CLOCK_REALTIME, rt.as_mut_ptr() as u64, 0);
        leg!(rep, rc == 0 && is_wall_clock(rt, 1_000_000_000, before, monotonic_now()), b"L249\n");

        // L250: MONOTONIC is sane and never runs backward across two reads.
        let mut m0 = [0u64; 2];
        let mut m1 = [0u64; 2];
        let mono_ok = svc3(NR_CLOCK_GETTIME, CLOCK_MONOTONIC, m0.as_mut_ptr() as u64, 0) == 0
            && svc3(NR_CLOCK_GETTIME, CLOCK_MONOTONIC, m1.as_mut_ptr() as u64, 0) == 0
            && m0[1] < 1_000_000_000
            && m1[1] < 1_000_000_000
            && (m1[0] > m0[0] || (m1[0] == m0[0] && m1[1] >= m0[1]));
        leg!(rep, mono_ok, b"L250\n");

        // L251: gettimeofday converts ns -> a MICROsecond timeval. tv_usec <
        // 1e6 is the conversion's signature -- a shell that wrote nanoseconds
        // would overflow it -- and the seconds track a real wall clock.
        let mut tv = [0u64; 2];
        let before = monotonic_now();
        let rc = svc3(NR_GETTIMEOFDAY, tv.as_mut_ptr() as u64, 0, 0);
        leg!(rep, rc == 0 && is_wall_clock(tv, 1_000_000, before, monotonic_now()), b"L251\n");

        // L252: the validated writeback rejects a bad pointer with EFAULT on
        // BOTH calls -- never a silent write into unmapped space, never a crash.
        leg!(
            rep,
            svc3(NR_CLOCK_GETTIME, CLOCK_REALTIME, UNMAPPED_USER_VA, 0) == NEG_EFAULT
                && svc3(NR_GETTIMEOFDAY, UNMAPPED_USER_VA, 0, 0) == NEG_EFAULT,
            b"L252\n"
        );

        // L253: a clk_id with no Thylacine clock is a SERVED EINVAL (Linux's own
        // answer), NOT a decline-to-ENOSYS and NOT a wrong value.
        let mut junk = [0u64; 2];
        leg!(
            rep,
            svc3(NR_CLOCK_GETTIME, CLOCK_PROCESS_CPUTIME_ID, junk.as_mut_ptr() as u64, 0)
                == NEG_EINVAL,
            b"L253\n"
        );
    }

    // --- L301-L310 (ARCH 8.8.3, VIVARIUM 6.22): a caught signal interrupts
    // only the calls signal(7) lets it interrupt. Before the amendment every
    // 9P-backed call was interruptible here: a SIGCHLD handler made socket(),
    // openat(), newfstatat() and a regular file's read() fail with EINTR, and
    // NP-5's SMP gate caught socket() doing it in 3 boots of 50.
    //
    // Two halves, one variable apart. The POSITIVE control comes first, with `net`: a
    // blocking read on a socket (a slow file) MUST return EINTR when a child's
    // SIGCHLD lands mid-wait. It proves the handler is live and the note does
    // interrupt, so the negative half cannot pass merely because no note came.
    // Then the NEGATIVE half: children exit on a stagger while a loop issues
    // only calls off the list, and none of those calls may fail.
    const NEG_EINTR: i64 = -4;
    ksa = [handler_addr(), SA_RESTORER | SA_SIGINFO, restorer_addr(), 0]; // no SA_RESTART
    leg!(
        rep,
        svc4(NR_RT_SIGACTION, SIGCHLD, &ksa as *const u64 as u64, 0, 8) == 0,
        b"L301\n"
    );
    set = bit(SIGCHLD);
    leg!(
        rep,
        svc4(NR_RT_SIGPROCMASK, SIG_UNBLOCK, &set as *const u64 as u64, 0, 8) == 0,
        b"L302\n"
    );

    if net {
        let isa: [u8; 16] = [
            AF_INET as u8, 0, // sin_family
            0x1E, 0x73, // sin_port = 7795, network order
            127, 0, 0, 1, // sin_addr
            0, 0, 0, 0, 0, 0, 0, 0,
        ];
        let ils = svc3(NR_SOCKET, AF_INET, SOCK_STREAM, 0);
        leg!(
            rep,
            ils >= 0
                && svc3(NR_BIND, ils as u64, isa.as_ptr() as u64, isa.len() as u64) == 0
                && svc3(NR_LISTEN, ils as u64, 1, 0) == 0,
            b"L303\n"
        );
        let ics = svc3(NR_SOCKET, AF_INET, SOCK_STREAM, 0);
        leg!(
            rep,
            ics >= 0 && svc3(NR_CONNECT, ics as u64, isa.as_ptr() as u64, isa.len() as u64) == 0,
            b"L303b\n"
        );
        let iss = svc3(NR_ACCEPT, ils as u64, 0, 0);
        leg!(rep, iss >= 0, b"L303c\n");

        // A read the note failed to interrupt would block forever, so a rescuer
        // child writes one byte into the connection after 10 s: a broken kernel
        // then FAILS L305 instead of hanging the probe. A passing run stands the
        // rescuer down through a pipe the moment the read returns.
        let mut irp: [i32; 2] = [-1, -1];
        leg!(rep, svc3(NR_PIPE2, irp.as_mut_ptr() as u64, 0, 0) == 0, b"L304\n");
        let fired_pre = sig_fired();
        let rescuer = svc6(NR_CLONE, SIGCHLD, 0, 0, 0, 0, 0);
        if rescuer == 0 {
            let _ = svc3(NR_CLOSE, irp[1] as u64, 0, 0);
            let mut pfd = [PollFd { fd: irp[0], events: POLLIN, revents: 0 }];
            let ts: [i64; 2] = [10, 0];
            if svc4(NR_PPOLL, pfd.as_mut_ptr() as u64, 1, ts.as_ptr() as u64, 0) == 0 {
                let x = b"x";
                let _ = svc3(NR_WRITE, ics as u64, x.as_ptr() as u64, 1);
            }
            linux_exit(0)
        }
        // The interrupter: its exit is the SIGCHLD. One second is far longer than
        // the few instructions between this fork and the read below.
        let interrupter = svc6(NR_CLONE, SIGCHLD, 0, 0, 0, 0, 0);
        if interrupter == 0 {
            let ts: [i64; 2] = [1, 0];
            let _ = svc4(NR_PPOLL, 0, 0, ts.as_ptr() as u64, 0);
            linux_exit(0)
        }
        let fired0 = sig_fired();
        let mut one = [0u8; 4];
        let n = svc3(NR_READ, iss as u64, one.as_mut_ptr() as u64, 1);
        let k = b"k";
        let _ = svc3(NR_WRITE, irp[1] as u64, k.as_ptr() as u64, 1);
        leg!(rep, rescuer > 0 && interrupter > 0, b"L304b\n");
        // The slow read WAS interrupted. On failure the marker names what the read
        // returned (d data = the rescue, z EOF, a EAGAIN, b EBADF, n another error)
        // and whether the handler ran before the read began (E) or not (L).
        let nc = match n { 1 => b'd', 0 => b'z', -11 => b'a', -9 => b'b', _ if n < 0 => b'n', _ => b'p' };
        let rc = if fired0 > fired_pre { b'E' } else { b'L' }; // the handler ran Early, before the read
        let l305 = [b'L', b'3', b'0', b'5', nc, rc, b'\n'];
        leg!(rep, n == NEG_EINTR, &l305);
        leg!(rep, sig_fired() > fired0, b"L305b\n"); // and the handler ran
        for kid in [rescuer, interrupter] {
            let mut ws: i32 = -1;
            let mut r = NEG_EINTR;
            while r == NEG_EINTR {
                r = svc4(NR_WAIT4, kid as u64, &mut ws as *mut i32 as u64, 0, 0);
            }
            leg!(rep, r == kid && (ws & 0x7f) == 0 && ((ws >> 8) & 0xff) == 0, b"L306\n");
        }
        for fd in [iss, ics, ils, irp[0] as i64, irp[1] as i64] {
            let _ = svc3(NR_CLOSE, fd as u64, 0, 0);
        }
    }

    // The negative half. Each call in the loop is a 9P round trip (netd, or
    // the pool that holds this container's rootfs), so the children's exits
    // land inside those waits. The loop runs until every child is reaped, so
    // every exit happened while it ran.
    const KIDS: usize = 6;
    let mut kids = [0i64; KIDS];
    for (i, slot) in kids.iter_mut().enumerate() {
        let f = svc6(NR_CLONE, SIGCHLD, 0, 0, 0, 0, 0);
        if f == 0 {
            let ts: [i64; 2] = [0, (i as i64 + 1) * 40_000_000];
            let _ = svc4(NR_PPOLL, 0, 0, ts.as_ptr() as u64, 0);
            linux_exit(0)
        }
        *slot = f;
    }
    leg!(rep, kids.iter().all(|&f| f > 0), b"L307\n");
    let fired1 = sig_fired();
    let mut reaped = [false; KIDS];
    let mut left = KIDS;
    let mut bad: u32 = 0; // the FIRST call that failed: 1 socket, 2 openat, 3 read, 4 newfstatat
    let mut iters: u32 = 0;
    let mut nst = core::mem::zeroed::<LinuxStat>();
    let mut buf = [0u8; 64];
    while left > 0 && iters < 100_000 {
        if net {
            let s = svc3(NR_SOCKET, AF_INET, SOCK_STREAM, 0);
            if s < 0 {
                if bad == 0 { bad = 1; }
            } else {
                let _ = svc3(NR_CLOSE, s as u64, 0, 0);
            }
        }
        let fd = svc4(NR_OPENAT, AT_FDCWD, SELF_PATH.as_ptr() as u64, O_RDONLY, 0);
        if fd < 0 {
            if bad == 0 { bad = 2; }
        } else {
            if svc3(NR_READ, fd as u64, buf.as_mut_ptr() as u64, 64) != 64 && bad == 0 {
                bad = 3;
            }
            let _ = svc3(NR_CLOSE, fd as u64, 0, 0);
        }
        if svc4(NR_NEWFSTATAT, AT_FDCWD, SELF_PATH.as_ptr() as u64,
                &mut nst as *mut LinuxStat as u64, 0) != 0 && bad == 0 {
            bad = 4;
        }
        for i in 0..KIDS {
            if !reaped[i] {
                let mut ws: i32 = -1;
                if svc4(NR_WAIT4, kids[i] as u64, &mut ws as *mut i32 as u64, WNOHANG, 0)
                    == kids[i]
                {
                    reaped[i] = true;
                    left -= 1;
                }
            }
        }
        iters += 1;
    }
    leg!(rep, left == 0, b"L308\n"); // every child exited while the loop ran
    let which: &[u8] = match bad {
        1 => b"L309a\n", // socket()
        2 => b"L309b\n", // openat()
        3 => b"L309c\n", // a regular file's read()
        _ => b"L309d\n", // newfstatat()
    };
    leg!(rep, bad == 0, which);
    leg!(rep, sig_fired() > fired1, b"L310\n"); // the notes were delivered late, not lost

    // --- L311-L318 (ARCH 8.8.3): the waits the kernel serves itself. L305
    // proved a 9P wait; these are a pipe read and write, ppoll with an fd and
    // with none (musl's pause() is ppoll with none), pselect6, wait4 and a
    // futex WAIT. Each must return EINTR, with the handler run, when a child's
    // SIGCHLD lands mid-wait. Every wait is bounded -- by its own 10 s timeout,
    // or by a rescuer that ends it after 10 s -- so a kernel that rides the
    // signal out FAILS the leg instead of hanging the probe. The legs all run
    // and report together, so one run on a kernel without the fix names every
    // leg it breaks rather than the first.
    const NEG_EAGAIN: i64 = -11;
    // A child that exits after `secs`: its exit is the SIGCHLD.
    unsafe fn fork_interrupter(secs: i64) -> i64 {
        let f = svc6(NR_CLONE, SIGCHLD, 0, 0, 0, 0, 0);
        if f == 0 {
            let ts: [i64; 2] = [secs, 0];
            let _ = svc4(NR_PPOLL, 0, 0, ts.as_ptr() as u64, 0);
            linux_exit(0)
        }
        f
    }
    // A child that waits 10 s for a byte on the stand-down pipe `sd`; given
    // none, it moves one byte with `op` (NR_READ or NR_WRITE) on `fd` to end
    // the parent's wait, then exits. With `op` 0 its exit is the rescue.
    unsafe fn fork_rescuer(sd: [i32; 2], op: u64, fd: i32) -> i64 {
        let f = svc6(NR_CLONE, SIGCHLD, 0, 0, 0, 0, 0);
        if f == 0 {
            let _ = svc3(NR_CLOSE, sd[1] as u64, 0, 0);
            let mut pfd = [PollFd { fd: sd[0], events: POLLIN, revents: 0 }];
            let ts: [i64; 2] = [10, 0];
            if svc4(NR_PPOLL, pfd.as_mut_ptr() as u64, 1, ts.as_ptr() as u64, 0) == 0
                && op != 0
            {
                let mut b = [b'r'; 1];
                let _ = svc3(op, fd as u64, b.as_mut_ptr() as u64, 1);
            }
            linux_exit(0)
        }
        f
    }
    unsafe fn stand_down(sd: [i32; 2]) {
        let k = b"k";
        let _ = svc3(NR_WRITE, sd[1] as u64, k.as_ptr() as u64, 1);
    }
    unsafe fn reap(kid: i64) -> bool {
        let mut ws: i32 = -1;
        wait4_r(kid as u64, &mut ws as *mut i32 as u64, 0) == kid && (ws & 0x7f) == 0
    }
    // One leg's verdict: `n` is EINTR and the handler ran after `f0`. A failure
    // appends "<mark><n><when> " -- n: d a byte or pid (the rescue), z 0, t
    // ETIMEDOUT, a EAGAIN, c ECHILD, h EINTR with no handler run, w EINTR with
    // the select set written back, e another error; when: E if the handler ran
    // before the call began (the leg tested nothing), else L.
    fn note_leg(bad: &mut [u8; 72], nbad: &mut usize, mark: &[u8; 4], n: i64,
                kept: bool, f_pre: u64, f0: u64) {
        let ran = sig_fired() > f0;
        if n == NEG_EINTR && ran && kept {
            return;
        }
        let c = match n {
            NEG_EINTR if !ran => b'h',
            NEG_EINTR => b'w',
            0 => b'z',
            -110 => b't',
            NEG_EAGAIN => b'a',
            NEG_ECHILD => b'c',
            _ if n > 0 => b'd',
            _ => b'e',
        };
        let w = if f0 > f_pre { b'E' } else { b'L' };
        if *nbad + 7 <= bad.len() {
            bad[*nbad..*nbad + 4].copy_from_slice(mark);
            bad[*nbad + 4] = c;
            bad[*nbad + 5] = w;
            bad[*nbad + 6] = b' ';
            *nbad += 7;
        }
    }
    let mut bad = [0u8; 72];
    let mut nbad = 0usize;
    let mut p: [i32; 2] = [-1, -1];
    let mut q: [i32; 2] = [-1, -1];
    leg!(
        rep,
        svc3(NR_PIPE2, p.as_mut_ptr() as u64, 0, 0) == 0
            && svc3(NR_PIPE2, q.as_mut_ptr() as u64, 0, 0) == 0,
        b"L311\n"
    );

    // L311a: a read on an empty pipe. The rescuer writes the byte it waits for.
    let mut sd: [i32; 2] = [-1, -1];
    leg!(rep, svc3(NR_PIPE2, sd.as_mut_ptr() as u64, 0, 0) == 0, b"L311b\n");
    let f_pre = sig_fired();
    let res = fork_rescuer(sd, NR_WRITE, p[1]);
    let int = fork_interrupter(1);
    let f0 = sig_fired();
    let mut one = [0u8; 4];
    let n = svc3(NR_READ, p[0] as u64, one.as_mut_ptr() as u64, 1);
    stand_down(sd);
    note_leg(&mut bad, &mut nbad, b"L31a", n, true, f_pre, f0);
    leg!(rep, res > 0 && int > 0 && reap(res) && reap(int), b"L311c\n");
    let _ = svc3(NR_CLOSE, sd[0] as u64, 0, 0);
    let _ = svc3(NR_CLOSE, sd[1] as u64, 0, 0);

    // L312: a write on a full pipe. Fill it without knowing its size: write
    // non-blocking until a write would block -- 512 at a time, then single
    // bytes, since a write of n <= PIPE_BUF is atomic and a 512 that does not
    // fit takes nothing -- then make the end blocking again. The rescuer reads
    // the byte of room the write waits for.
    let chunk = [0x5au8; 512];
    let mut filled: i64 = 0;
    let mut last: i64 = 0;
    let mut ok = svc3(NR_FCNTL, q[1] as u64, F_SETFL, O_NONBLOCK) == 0;
    for len in [512u64, 1] {
        while ok && filled < (1 << 20) {
            last = svc3(NR_WRITE, q[1] as u64, chunk.as_ptr() as u64, len);
            if last <= 0 {
                break;
            }
            filled += last;
        }
    }
    ok = ok && last == NEG_EAGAIN && filled > 0
        && svc3(NR_FCNTL, q[1] as u64, F_SETFL, 0) == 0;
    leg!(rep, ok, b"L312\n");
    leg!(rep, svc3(NR_PIPE2, sd.as_mut_ptr() as u64, 0, 0) == 0, b"L312b\n");
    let f_pre = sig_fired();
    let res = fork_rescuer(sd, NR_READ, q[0]);
    let int = fork_interrupter(1);
    let f0 = sig_fired();
    let n = svc3(NR_WRITE, q[1] as u64, chunk.as_ptr() as u64, 1);
    stand_down(sd);
    note_leg(&mut bad, &mut nbad, b"L31b", n, true, f_pre, f0);
    leg!(rep, res > 0 && int > 0 && reap(res) && reap(int), b"L312c\n");
    let _ = svc3(NR_CLOSE, sd[0] as u64, 0, 0);
    let _ = svc3(NR_CLOSE, sd[1] as u64, 0, 0);

    // L313: ppoll with no fds -- pause(), bounded so a miss returns 0.
    let ten: [i64; 2] = [10, 0];
    let f_pre = sig_fired();
    let int = fork_interrupter(1);
    let f0 = sig_fired();
    let n = svc4(NR_PPOLL, 0, 0, ten.as_ptr() as u64, 0);
    note_leg(&mut bad, &mut nbad, b"L31c", n, true, f_pre, f0);
    leg!(rep, int > 0 && reap(int), b"L313\n");

    // L314: ppoll on the empty pipe's read end.
    let f_pre = sig_fired();
    let int = fork_interrupter(1);
    let f0 = sig_fired();
    let mut pfd = [PollFd { fd: p[0], events: POLLIN, revents: 0 }];
    let n = svc4(NR_PPOLL, pfd.as_mut_ptr() as u64, 1, ten.as_ptr() as u64, 0);
    note_leg(&mut bad, &mut nbad, b"L31d", n, true, f_pre, f0);
    leg!(rep, int > 0 && reap(int), b"L314\n");

    // L315: pselect6 on the same fd. Linux writes no set back on an error, so
    // the bit must still be set.
    let bit = 1u64 << (p[0] as u64 % 64);
    let mut rfds = [0u64; 16];
    rfds[p[0] as usize / 64] = bit;
    let f_pre = sig_fired();
    let int = fork_interrupter(1);
    let f0 = sig_fired();
    let n = svc6(NR_PSELECT6, p[0] as u64 + 1, rfds.as_mut_ptr() as u64, 0, 0,
                 ten.as_ptr() as u64, 0);
    let kept = rfds[p[0] as usize / 64] == bit;
    note_leg(&mut bad, &mut nbad, b"L31e", n, kept, f_pre, f0);
    leg!(rep, int > 0 && reap(int), b"L315\n");

    // L316: wait4 for one child while another exits. The waited child is the
    // rescuer: it exits after 10 s unless stood down.
    leg!(rep, svc3(NR_PIPE2, sd.as_mut_ptr() as u64, 0, 0) == 0, b"L316\n");
    let f_pre = sig_fired();
    let res = fork_rescuer(sd, 0, -1);
    let int = fork_interrupter(1);
    let f0 = sig_fired();
    let mut ws: i32 = -1;
    let n = svc4(NR_WAIT4, res as u64, &mut ws as *mut i32 as u64, 0, 0);
    stand_down(sd);
    note_leg(&mut bad, &mut nbad, b"L31f", n, true, f_pre, f0);
    leg!(rep, res > 0 && int > 0 && (n == res || reap(res)) && reap(int), b"L316b\n");
    let _ = svc3(NR_CLOSE, sd[0] as u64, 0, 0);
    let _ = svc3(NR_CLOSE, sd[1] as u64, 0, 0);

    // L317: a futex WAIT on a word that holds what it expects.
    let word: u32 = 0;
    let f_pre = sig_fired();
    let int = fork_interrupter(1);
    let f0 = sig_fired();
    let n = svc6(NR_FUTEX, &word as *const u32 as u64, FUTEX_WAIT | FUTEX_PRIVATE, 0,
                 ten.as_ptr() as u64, 0, 0);
    note_leg(&mut bad, &mut nbad, b"L31g", n, true, f_pre, f0);
    leg!(rep, int > 0 && reap(int), b"L317\n");

    for fd in [p[0], p[1], q[0], q[1]] {
        let _ = svc3(NR_CLOSE, fd as u64, 0, 0);
    }
    if nbad > 0 {
        bad[nbad - 1] = b'\n';
    }
    leg!(rep, nbad == 0, &bad[..nbad]); // L318: every leg above, by name

    // --- L319-L328 (VIVARIUM 6.29): the sleep rows. Before them nanosleep
    // and clock_nanosleep FORWARDed to ENOSYS, so musl's sleep(), usleep() and
    // nanosleep() returned at once. Like L311-L318 the legs all run and report
    // together, so a kernel without the rows names every leg it breaks. A
    // failure appends "<mark><n> " -- n: s ENOSYS, z 0, i EINTR, v EINVAL,
    // o EOPNOTSUPP, f EFAULT, e another error, k the expected answer with the
    // clock or the time left wrong.
    const NR_NANOSLEEP: u64 = 101;
    const NR_CLOCK_NANOSLEEP: u64 = 115;
    const TIMER_ABSTIME: u64 = 1;
    const CLOCK_MONOTONIC_RAW: u64 = 4;
    const CLOCK_MONOTONIC_COARSE: u64 = 6;
    const NEG_EOPNOTSUPP: i64 = -95;
    const MS: u64 = 1_000_000;
    const SEC: u64 = 1_000_000_000;
    unsafe fn clock_ns(clk: u64) -> u64 {
        let mut t = [0u64; 2];
        let _ = svc3(NR_CLOCK_GETTIME, clk, t.as_mut_ptr() as u64, 0);
        t[0] * SEC + t[1]
    }
    fn ns_leg(bad: &mut [u8; 96], nbad: &mut usize, mark: &[u8; 4], n: i64, want: i64,
              also: bool) {
        if n == want && also {
            return;
        }
        let c = if n == want {
            b'k'
        } else {
            match n {
                NEG_ENOSYS => b's',
                0 => b'z',
                NEG_EINTR => b'i',
                NEG_EINVAL => b'v',
                NEG_EOPNOTSUPP => b'o',
                NEG_EFAULT => b'f',
                _ => b'e',
            }
        };
        if *nbad + 6 <= bad.len() {
            bad[*nbad..*nbad + 4].copy_from_slice(mark);
            bad[*nbad + 4] = c;
            bad[*nbad + 5] = b' ';
            *nbad += 6;
        }
    }
    let mut sbad = [0u8; 96];
    let mut nsb = 0usize;
    let req: [i64; 2] = [0, (20 * MS) as i64];

    // L319: nanosleep(20 ms) lasts at least 20 ms on CLOCK_MONOTONIC.
    let t0 = clock_ns(CLOCK_MONOTONIC);
    let n = svc3(NR_NANOSLEEP, req.as_ptr() as u64, 0, 0);
    let slept = clock_ns(CLOCK_MONOTONIC) - t0;
    ns_leg(&mut sbad, &mut nsb, b"L319", n, 0, slept >= 20 * MS);

    // L320: a relative clock_nanosleep on CLOCK_REALTIME, the same.
    let t0 = clock_ns(CLOCK_MONOTONIC);
    let n = svc4(NR_CLOCK_NANOSLEEP, CLOCK_REALTIME, 0, req.as_ptr() as u64, 0);
    let slept = clock_ns(CLOCK_MONOTONIC) - t0;
    ns_leg(&mut sbad, &mut nsb, b"L320", n, 0, slept >= 20 * MS);

    // L321: an absolute CLOCK_MONOTONIC sleep returns once the clock reads it.
    let target = clock_ns(CLOCK_MONOTONIC) + 20 * MS;
    let at: [i64; 2] = [(target / SEC) as i64, (target % SEC) as i64];
    let n = svc4(NR_CLOCK_NANOSLEEP, CLOCK_MONOTONIC, TIMER_ABSTIME, at.as_ptr() as u64, 0);
    ns_leg(&mut sbad, &mut nsb, b"L321", n, 0, clock_ns(CLOCK_MONOTONIC) >= target);

    // L322: and an absolute CLOCK_REALTIME one, on the wall clock.
    let target = clock_ns(CLOCK_REALTIME) + 20 * MS;
    let at: [i64; 2] = [(target / SEC) as i64, (target % SEC) as i64];
    let n = svc4(NR_CLOCK_NANOSLEEP, CLOCK_REALTIME, TIMER_ABSTIME, at.as_ptr() as u64, 0);
    ns_leg(&mut sbad, &mut nsb, b"L322", n, 0, clock_ns(CLOCK_REALTIME) >= target);

    // L323: a tv_nsec of 1e9, on both rows, and a negative tv_sec are EINVAL.
    let big: [i64; 2] = [0, SEC as i64];
    let neg: [i64; 2] = [-1, 0];
    let n = svc3(NR_NANOSLEEP, big.as_ptr() as u64, 0, 0);
    ns_leg(&mut sbad, &mut nsb, b"L323", n, NEG_EINVAL, true);
    let n = svc4(NR_CLOCK_NANOSLEEP, CLOCK_MONOTONIC, 0, big.as_ptr() as u64, 0);
    ns_leg(&mut sbad, &mut nsb, b"L323", n, NEG_EINVAL, true);
    let n = svc3(NR_NANOSLEEP, neg.as_ptr() as u64, 0, 0);
    ns_leg(&mut sbad, &mut nsb, b"L323", n, NEG_EINVAL, true);

    // L324: an unmapped request is EFAULT.
    let n = svc3(NR_NANOSLEEP, UNMAPPED_USER_VA, 0, 0);
    ns_leg(&mut sbad, &mut nsb, b"L324", n, NEG_EFAULT, true);

    // L325: the clocks Linux reads but keeps no sleep for are EOPNOTSUPP, judged
    // before the request is read; a clock clock_gettime refuses is EINVAL.
    let n = svc4(NR_CLOCK_NANOSLEEP, CLOCK_MONOTONIC_COARSE, 0, req.as_ptr() as u64, 0);
    ns_leg(&mut sbad, &mut nsb, b"L325", n, NEG_EOPNOTSUPP, true);
    let n = svc4(NR_CLOCK_NANOSLEEP, CLOCK_MONOTONIC_RAW, 0, UNMAPPED_USER_VA, 0);
    ns_leg(&mut sbad, &mut nsb, b"L325", n, NEG_EOPNOTSUPP, true);
    let n = svc4(NR_CLOCK_NANOSLEEP, CLOCK_PROCESS_CPUTIME_ID, 0, req.as_ptr() as u64, 0);
    ns_leg(&mut sbad, &mut nsb, b"L325", n, NEG_EINVAL, true);

    // L326: a zero sleep returns 0.
    let zero: [i64; 2] = [0, 0];
    let n = svc3(NR_NANOSLEEP, zero.as_ptr() as u64, 0, 0);
    ns_leg(&mut sbad, &mut nsb, b"L326", n, 0, true);

    // L327: a child's SIGCHLD mid-sleep ends nanosleep with EINTR once the
    // handler has run, and rem holds what was left: more than 0, less than the
    // 10 s asked. The child exits after 1 s; the 10 s window (L313-L317's) keeps
    // a slow host from letting the deadline win first.
    let ten: [i64; 2] = [10, 0];
    let mut rem: [i64; 2] = [-1, -1];
    let f_pre = sig_fired();
    let int = fork_interrupter(1);
    let f0 = sig_fired();
    let n = svc3(NR_NANOSLEEP, ten.as_ptr() as u64, rem.as_mut_ptr() as u64, 0);
    let ran = sig_fired() > f0 && f0 == f_pre;
    let left = rem[0].wrapping_mul(SEC as i64).wrapping_add(rem[1]);
    ns_leg(&mut sbad, &mut nsb, b"L327", n, NEG_EINTR,
           ran && (0..SEC as i64).contains(&rem[1]) && left > 0 && left < 10 * SEC as i64);
    leg!(rep, int > 0 && reap(int), b"L327b\n");

    if nsb > 0 {
        sbad[nsb - 1] = b'\n';
    }
    leg!(rep, nsb == 0, &sbad[..nsb]); // L328: every sleep leg above, by name
    ksa = [SIG_DFL, 0, 0, 0];
    let _ = svc4(NR_RT_SIGACTION, SIGCHLD, &ksa as *const u64 as u64, 0, 8);

    // --- L329-L330: a fault taken while a terminate-default note is pending --
    //
    // A write to a pipe nobody reads, with SIGPIPE at SIG_DFL, arms the kernel's
    // terminate latch; a fault taken then is the note's death. The EL0-return
    // tail defers that note while a handler runs (L329: a SIGCHLD handler that
    // makes the write and faults) and while the user SP is unusable (L330), so
    // the kernel must end the thread at the fault itself: returning from it
    // re-executes the faulting load into the same fault forever. Each case runs
    // in a forked subject the parent reaps within ~4 s, and the subject must
    // die of the note: wait4 reads WIFSIGNALED SIGPIPE (the kernel records the
    // death's signal, docs/ERRORS.md), where a death by the fault itself would
    // read SIGSEGV. The failure marker says "hung" for a subject still alive
    // there (it is then killed, so it does not spin past the leg), "lived" for
    // one that came back from the fault, "wrongdeath" for any other status,
    // "nofork" for a failed fork.
    unsafe fn reap_within(kid: i64) -> Option<i32> {
        let nap: [i64; 2] = [0, 50_000_000];
        for _ in 0..80 {
            let mut ws: i32 = -1;
            if wait4_r(kid as u64, &mut ws as *mut i32 as u64, WNOHANG) == kid {
                return Some(ws);
            }
            let _ = svc4(NR_PPOLL, 0, 0, nap.as_ptr() as u64, 0);
        }
        None
    }
    // The status within ~4 s, or None for a child still alive then, which is
    // killed and given another ~4 s to be reaped.
    unsafe fn reap_or_kill(kid: i64) -> Option<i32> {
        let ws = reap_within(kid);
        if ws.is_none() {
            let _ = svc3(NR_KILL, kid as u64, SIGKILL, 0);
            let _ = reap_within(kid);
        }
        ws
    }
    let mut lbad = [0u8; 40];
    let mut nlb = 0usize;
    for (mark, in_handler) in [(b"L329", true), (b"L330", false)] {
        let kid = svc6(NR_CLONE, SIGCHLD, 0, 0, 0, 0, 0);
        if kid == 0 {
            ksa = [SIG_DFL, 0, 0, 0];
            let _ = svc4(NR_RT_SIGACTION, SIGPIPE, &ksa as *const u64 as u64, 0, 8);
            let mut pp: [i32; 2] = [-1, -1];
            if svc3(NR_PIPE2, pp.as_mut_ptr() as u64, 0, 0) != 0
                || svc3(NR_CLOSE, pp[0] as u64, 0, 0) != 0
            {
                linux_exit(0)
            }
            LATCH_PIPE_FD.store(pp[1] as u64, Ordering::SeqCst);
            let un = (1u64 << (SIGCHLD - 1)) | (1u64 << (SIGPIPE - 1));
            let _ = svc4(NR_RT_SIGPROCMASK, SIG_UNBLOCK, &un as *const u64 as u64, 0, 8);
            if in_handler {
                ksa = [latch_fault_handler_addr(), SA_RESTORER | SA_SIGINFO, restorer_addr(), 0];
                let _ = svc4(NR_RT_SIGACTION, SIGCHLD, &ksa as *const u64 as u64, 0, 8);
                if svc6(NR_CLONE, SIGCHLD, 0, 0, 0, 0, 0) == 0 {
                    linux_exit(0)               // its exit is the SIGCHLD
                }
                let ts: [i64; 2] = [5, 0];
                let _ = svc4(NR_PPOLL, 0, 0, ts.as_ptr() as u64, 0);
            } else {
                viv_latch_fault_bad_sp(pp[1] as u64, &LATCH_BYTE as *const u8 as u64);
            }
            linux_exit(0)
        }
        let why: &[u8] = if kid < 0 {
            b"nofork"
        } else {
            match reap_or_kill(kid) {
                Some(ws) if (ws & 0x7f) == SIGPIPE as i32 => b"",
                Some(ws) if ws == 0 => b"lived",
                Some(_) => b"wrongdeath",
                None => b"hung",
            }
        };
        if !why.is_empty() {
            for &c in mark.iter().chain(b" ".iter()).chain(why.iter()).chain(b" ".iter()) {
                lbad[nlb] = c;
                nlb += 1;
            }
        }
    }
    if nlb > 0 {
        lbad[nlb - 1] = b'\n';
    }
    leg!(rep, nlb == 0, &lbad[..nlb]);

    // --- L331-L333: a caught note goes to the running main thread ----------
    //
    // ARCH 8.8.3, "Which thread takes a caught note" (operator votes
    // 2026-10-12). A peer thread blocks in ppoll on an empty pipe. This thread
    // forks a child that exits after a short sleep, then spins with no syscall,
    // bounded by the generic timer. The child's SIGCHLD must run its handler on
    // THIS thread, inside the spin: the walk prefers a thread that is not
    // blocked, main first, and only an IRQ return reaches a thread that never
    // traps (#964: the IRQ tail had no notes leg). The peer's poll must not end
    // in EINTR: before the walk chose one thread it woke every blocked thread,
    // and the first to claim unwound (L285). Each failure marker carries every
    // reading, because the two defects fail L332 differently: with no IRQ-tail
    // delivery nothing runs in the spin; with the old walk the peer runs the
    // handler.
    const NT_SIG_SETMASK: u64 = 2;
    let mut nt_pp: [i32; 2] = [-1, -1];
    let nt_pipe = svc3(NR_PIPE2, nt_pp.as_mut_ptr() as u64, 0, 0) == 0;
    ksa = [nt_sig_handler as *const () as usize as u64, SA_RESTORER | SA_SIGINFO, restorer_addr(), 0];
    let nt_act = svc4(NR_RT_SIGACTION, SIGCHLD, &ksa as *const u64 as u64, 0, 8) == 0;
    // Unblocked before the clone, so the peer inherits it: both threads can
    // take the note, and the choice is the kernel's.
    let nt_un = 1u64 << (SIGCHLD - 1);
    let mut nt_old = 0u64;
    let nt_mask = svc4(NR_RT_SIGPROCMASK, SIG_UNBLOCK, &nt_un as *const u64 as u64,
                       &mut nt_old as *mut u64 as u64, 8) == 0;
    NT_POLL_FD.store(nt_pp[0] as u32, Ordering::SeqCst);
    NT_ENTERED.store(0, Ordering::SeqCst);
    NT_RESULT.store(NP5_UNSET, Ordering::SeqCst);
    NT_REVENTS.store(0, Ordering::SeqCst);
    NT_INTRS.store(0, Ordering::SeqCst);
    NT_FIRED.store(0, Ordering::SeqCst);
    NT_TP.store(NT_NO_TP, Ordering::SeqCst);
    CTID_WORD.store(CTID_ARMED, Ordering::SeqCst);
    let nt_tls = core::ptr::addr_of!(THREAD_TLS_AREA) as u64;
    let nt_peer = if nt_pipe {
        __viv_clone_thread(
            nt_poller_main,
            core::ptr::addr_of!(THREAD_STACK) as u64 + (16 * 1024),
            CLONE_FLAGS_THREAD,
            0,
            core::ptr::addr_of!(PTID_WORD) as u64,
            nt_tls,
            core::ptr::addr_of!(CTID_WORD) as u64,
        )
    } else {
        -1
    };
    let nt_entered = nt_peer > 0 && futex_wait_until_ne(core::ptr::addr_of!(NT_ENTERED), 0, 8);
    // Let the peer reach its wait.
    let nt_settle: [i64; 2] = [0, 300_000_000];
    let _ = svc6(NR_PPOLL, 0, 0, nt_settle.as_ptr() as u64, 0, 8, 0);

    let main_tp = nt_tp();
    let fired0 = NT_FIRED.load(Ordering::SeqCst);
    let nt_kid = svc6(NR_CLONE, SIGCHLD, 0, 0, 0, 0, 0);
    if nt_kid == 0 {
        // The sleep puts the exit, and so the SIGCHLD, inside the parent's spin.
        let nap: [i64; 2] = [0, 200_000_000];
        let _ = svc6(NR_PPOLL, 0, 0, nap.as_ptr() as u64, 0, 8, 0);
        linux_exit(0)
    }
    let fired_early = NT_FIRED.load(Ordering::SeqCst) - fired0;
    let freq = nt_cntfrq().max(1);
    let c0 = nt_cntvct();
    let mut c = c0;
    while NT_FIRED.load(Ordering::SeqCst) == fired0 && c.wrapping_sub(c0) < 3 * freq {
        c = nt_cntvct();
    }
    let spin_ms = c.wrapping_sub(c0) * 1000 / freq;
    let fired_in_spin = NT_FIRED.load(Ordering::SeqCst) - fired0;
    let ran_on_main = NT_TP.load(Ordering::SeqCst) == main_tp;

    // Wake the peer: a byte makes the pipe readable.
    let one = [b'x'];
    let wrote = nt_pipe && svc3(NR_WRITE, nt_pp[1] as u64, one.as_ptr() as u64, 1) == 1;
    let nt_joined = nt_entered
        && futex_wait_until_ne(core::ptr::addr_of!(CTID_WORD), CTID_ARMED, 8)
        && CTID_WORD.load(Ordering::SeqCst) == 0;
    let mut nt_ws: i32 = -1;
    let nt_reaped = nt_kid > 0
        && wait4_r(nt_kid as u64, &mut nt_ws as *mut i32 as u64, 0) == nt_kid;
    let fired_total = NT_FIRED.load(Ordering::SeqCst) - fired0;
    ksa = [SIG_DFL, 0, 0, 0];
    let _ = svc4(NR_RT_SIGACTION, SIGCHLD, &ksa as *const u64 as u64, 0, 8);
    if nt_mask {
        let _ = svc4(NR_RT_SIGPROCMASK, NT_SIG_SETMASK, &nt_old as *const u64 as u64, 0, 8);
    }
    if nt_pipe {
        svc3(NR_CLOSE, nt_pp[0] as u64, 0, 0);
        svc3(NR_CLOSE, nt_pp[1] as u64, 0, 0);
    }
    leg!(
        rep,
        nt_pipe && nt_act && nt_mask && nt_entered && nt_kid > 0 && wrote && nt_joined
            && nt_reaped && main_tp != nt_tls,
        b"L331\n"
    );
    let nt_r = NT_RESULT.load(Ordering::SeqCst) as i64;
    let nt_ev = NT_REVENTS.load(Ordering::SeqCst);
    let nt_intrs = NT_INTRS.load(Ordering::SeqCst);
    let mut nt_mk = [0u8; 160];
    let mut nk = 0usize;
    if !(fired_early == 0 && fired_in_spin == 1 && ran_on_main) {
        nk = put_bytes(&mut nt_mk, 0, b"L332 early=");
    } else if !(nt_r == 1 && nt_ev & 0x001 != 0 && nt_intrs == 0 && fired_total == 1) {
        nk = put_bytes(&mut nt_mk, 0, b"L333 early=");
    }
    if nk > 0 {
        nk = put_dec(&mut nt_mk, nk, fired_early as i64);
        nk = put_bytes(&mut nt_mk, nk, b" spin=");
        nk = put_dec(&mut nt_mk, nk, fired_in_spin as i64);
        nk = put_bytes(&mut nt_mk, nk, b" on_main=");
        nk = put_dec(&mut nt_mk, nk, ran_on_main as i64);
        nk = put_bytes(&mut nt_mk, nk, b" spin_ms=");
        nk = put_dec(&mut nt_mk, nk, spin_ms as i64);
        nk = put_bytes(&mut nt_mk, nk, b" r=");
        nk = put_dec(&mut nt_mk, nk, nt_r);
        nk = put_bytes(&mut nt_mk, nk, b" ev=");
        nk = put_dec(&mut nt_mk, nk, nt_ev as i64);
        nk = put_bytes(&mut nt_mk, nk, b" intrs=");
        nk = put_dec(&mut nt_mk, nk, nt_intrs as i64);
        nk = put_bytes(&mut nt_mk, nk, b" total=");
        nk = put_dec(&mut nt_mk, nk, fired_total as i64);
        nk = put_bytes(&mut nt_mk, nk, b"\n");
    }
    leg!(rep, nk == 0, &nt_mk[..nk]);

    // --- L334-L338: the kill family -----------------------------------------
    //
    // VIVARIUM 6.22 (operator vote 2026-10-13): kill, tkill and tgkill post a
    // signal's note through SYS_POSTNOTE's own gate -- the caller itself, or a
    // live child -- and a self-directed signal a snare:* death carries ends the
    // caller with that death. L334: a child's tkill(gettid(), SIGABRT) kills it
    // with SIGABRT; a kernel that queued a note instead, or refused, lets the
    // child exit with the call's answer. L335: a sleeping child is admitted by a
    // signal-0 probe (the positive control for L336), refused a SIGSEGV (a
    // snare:* death is never another Proc's to cause), and dies of SIGTERM.
    // L336: the probe's parent is not its child, so a probe of it is EPERM --
    // a shell that skipped the gate answers 0. L337: the refusals by shape, and
    // the self probes they stand beside. L338: SIGTERM at a handler, through
    // each of the three calls, runs it exactly once with signo SIGTERM while
    // SIGINT is ignored: `term` is a note of its own, not `interrupt`'s.
    const NR_KILL: u64 = 129;
    const NR_TKILL: u64 = 130;
    const NR_TGKILL: u64 = 131;
    const NR_GETPPID: u64 = 173;
    const NEG_ESRCH: i64 = -3;
    const SIGABRT: u64 = 6;
    const SIGALRM: u64 = 14;
    const SIGTERM: u64 = 15;
    // A boot hands out pids and tids from 1 upward and never gets near this.
    const KF_NO_ID: u64 = 0x3fff_fff0;
    let kf_pid = svc3(NR_GETPID, 0, 0, 0);
    let kf_tid = svc3(NR_GETTID, 0, 0, 0);
    let kf_ppid = svc3(NR_GETPPID, 0, 0, 0);

    let ab = svc6(NR_CLONE, SIGCHLD, 0, 0, 0, 0, 0);
    if ab == 0 {
        let rc = svc3(NR_TKILL, svc3(NR_GETTID, 0, 0, 0) as u64, SIGABRT, 0);
        linux_exit(if rc < 0 { -rc } else { 100 })
    }
    let ab_ws = if ab > 0 { reap_or_kill(ab) } else { None };
    let mut kf_mk = [0u8; 96];
    let mut kn = 0usize;
    if !matches!(ab_ws, Some(ws) if (ws & 0x7f) == SIGABRT as i32) {
        kn = put_bytes(&mut kf_mk, 0, b"L334 fork=");
        kn = put_dec(&mut kf_mk, kn, ab);
        kn = put_bytes(&mut kf_mk, kn, b" ws=");
        kn = put_dec(&mut kf_mk, kn, ab_ws.map_or(-1, |w| w as i64));
        kn = put_bytes(&mut kf_mk, kn, b"\n");
    }
    leg!(rep, kn == 0, &kf_mk[..kn]);

    let tm = svc6(NR_CLONE, SIGCHLD, 0, 0, 0, 0, 0);
    if tm == 0 {
        ksa = [SIG_DFL, 0, 0, 0];
        let _ = svc4(NR_RT_SIGACTION, SIGTERM, &ksa as *const u64 as u64, 0, 8);
        let un = 1u64 << (SIGTERM - 1);
        let _ = svc4(NR_RT_SIGPROCMASK, SIG_UNBLOCK, &un as *const u64 as u64, 0, 8);
        let ts: [i64; 2] = [10, 0];
        let _ = svc4(NR_PPOLL, 0, 0, ts.as_ptr() as u64, 0);
        linux_exit(0)
    }
    let tm_probe = if tm > 0 { svc3(NR_KILL, tm as u64, 0, 0) } else { 1 };
    let tm_segv = if tm > 0 { svc3(NR_KILL, tm as u64, SIGSEGV, 0) } else { 1 };
    let tm_term = if tm > 0 { svc3(NR_KILL, tm as u64, SIGTERM, 0) } else { 1 };
    let tm_ws = if tm > 0 { reap_or_kill(tm) } else { None };
    kn = 0;
    if !(tm_probe == 0 && tm_segv == NEG_EINVAL && tm_term == 0
         && matches!(tm_ws, Some(ws) if (ws & 0x7f) == SIGTERM as i32))
    {
        kn = put_bytes(&mut kf_mk, 0, b"L335 fork=");
        kn = put_dec(&mut kf_mk, kn, tm);
        kn = put_bytes(&mut kf_mk, kn, b" probe=");
        kn = put_dec(&mut kf_mk, kn, tm_probe);
        kn = put_bytes(&mut kf_mk, kn, b" segv=");
        kn = put_dec(&mut kf_mk, kn, tm_segv);
        kn = put_bytes(&mut kf_mk, kn, b" term=");
        kn = put_dec(&mut kf_mk, kn, tm_term);
        kn = put_bytes(&mut kf_mk, kn, b" ws=");
        kn = put_dec(&mut kf_mk, kn, tm_ws.map_or(-1, |w| w as i64));
        kn = put_bytes(&mut kf_mk, kn, b"\n");
    }
    leg!(rep, kn == 0, &kf_mk[..kn]);

    let pp = svc3(NR_KILL, kf_ppid as u64, 0, 0);
    kn = 0;
    if !(kf_ppid > 0 && kf_ppid != kf_pid && pp == NEG_EPERM) {
        kn = put_bytes(&mut kf_mk, 0, b"L336 ppid=");
        kn = put_dec(&mut kf_mk, kn, kf_ppid);
        kn = put_bytes(&mut kf_mk, kn, b" rc=");
        kn = put_dec(&mut kf_mk, kn, pp);
        kn = put_bytes(&mut kf_mk, kn, b"\n");
    }
    leg!(rep, kn == 0, &kf_mk[..kn]);

    // A refusal that posted instead could end the probe (SIGHUP's tty:hup
    // terminates by default), so the leg is stamped across the calls.
    stamp_armed(rep, b"L337\n");
    // 'o'-'r': pid, tid and sig are ints, so a register's high half is not
    // part of them (Linux narrows it away); a sign-extended -1 stays EINVAL.
    let kf_junk = 0xdead_beef_0000_0000u64;
    let kf_cases: [(u8, i64, i64); 18] = [
        (b'a', svc3(NR_KILL, KF_NO_ID, 0, 0), NEG_ESRCH),
        (b'b', svc3(NR_KILL, (-1i64) as u64, 0, 0), NEG_EPERM),   // a group
        (b'c', svc3(NR_KILL, 0, 65, 0), NEG_EINVAL),              // past _NSIG
        (b'd', svc3(NR_KILL, 0, SIGALRM, 0), NEG_EINVAL),         // no note
        (b'e', svc3(NR_KILL, 0, SIGHUP, 0), NEG_EINVAL),          // tty:* only
        (b'f', svc3(NR_TKILL, 0, 0, 0), NEG_EINVAL),
        (b'g', svc3(NR_TKILL, KF_NO_ID, 0, 0), NEG_ESRCH),
        (b'h', svc3(NR_TGKILL, kf_pid as u64, 0, 0), NEG_EINVAL),
        (b'i', svc3(NR_TGKILL, kf_pid as u64, KF_NO_ID, 0), NEG_ESRCH),
        (b'j', svc3(NR_TGKILL, kf_ppid as u64, kf_tid as u64, 0), NEG_ESRCH),
        (b'k', svc3(NR_KILL, 0, 0, 0), 0),
        (b'l', svc3(NR_KILL, kf_pid as u64, 0, 0), 0),
        (b'm', svc3(NR_TKILL, kf_tid as u64, 0, 0), 0),
        (b'n', svc3(NR_TGKILL, kf_pid as u64, kf_tid as u64, 0), 0),
        (b'o', svc3(NR_KILL, kf_pid as u64, kf_junk, 0), 0),
        (b'p', svc3(NR_KILL, kf_junk | kf_pid as u64, 0, 0), 0),
        (b'q', svc3(NR_KILL, 0, (-1i64) as u64, 0), NEG_EINVAL),
        (b'r', svc3(NR_TGKILL, kf_pid as u64, kf_tid as u64, kf_junk), 0),
    ];
    stamp_disarm(rep);
    let mut kc_mk = [0u8; 200];
    kn = 0;
    for (c, got, want) in kf_cases {
        if got != want {
            if kn == 0 {
                kn = put_bytes(&mut kc_mk, 0, b"L337");
            }
            kn = put_bytes(&mut kc_mk, kn, &[b' ', c, b'=']);
            kn = put_dec(&mut kc_mk, kn, got);
        }
    }
    if kn > 0 {
        kn = put_bytes(&mut kc_mk, kn, b"\n");
    }
    leg!(rep, kn == 0, &kc_mk[..kn]);

    ksa = [handler_addr(), SA_RESTORER | SA_SIGINFO, restorer_addr(), 0];
    let h_term = svc4(NR_RT_SIGACTION, SIGTERM, &ksa as *const u64 as u64, 0, 8) == 0;
    ksa = [SIG_IGN, 0, 0, 0];
    let h_int = svc4(NR_RT_SIGACTION, SIGINT, &ksa as *const u64 as u64, 0, 8) == 0;
    let kf_un = 1u64 << (SIGTERM - 1);
    let mut kf_oldmask = 0u64;
    let h_mask = svc4(NR_RT_SIGPROCMASK, SIG_UNBLOCK, &kf_un as *const u64 as u64,
                      &mut kf_oldmask as *mut u64 as u64, 8) == 0;
    kn = 0;
    if !(h_term && h_int && h_mask) {
        kn = put_bytes(&mut kc_mk, 0, b"L338 setup\n");
    } else {
        // A handler that never took would leave SIGTERM's default to end us.
        stamp_armed(rep, b"L338\n");
        for (c, nr, a0, a1, a2) in [
            (b'k', NR_KILL, 0, SIGTERM, 0),
            (b'g', NR_TGKILL, kf_pid as u64, kf_tid as u64, SIGTERM),
            (b't', NR_TKILL, kf_tid as u64, SIGTERM, 0),
        ] {
            let f0 = sig_fired();
            let r = svc3(nr, a0, a1, a2);
            let fired = sig_fired() - f0;
            let signo = sig_signo();
            if !(r == 0 && fired == 1 && signo == SIGTERM) {
                if kn == 0 {
                    kn = put_bytes(&mut kc_mk, 0, b"L338");
                }
                kn = put_bytes(&mut kc_mk, kn, &[b' ', c, b'=']);
                kn = put_dec(&mut kc_mk, kn, r);
                kn = put_bytes(&mut kc_mk, kn, b"/");
                kn = put_dec(&mut kc_mk, kn, fired as i64);
                kn = put_bytes(&mut kc_mk, kn, b"/");
                kn = put_dec(&mut kc_mk, kn, signo as i64);
            }
        }
        stamp_disarm(rep);
        if kn > 0 {
            kn = put_bytes(&mut kc_mk, kn, b"\n");
        }
    }
    ksa = [SIG_DFL, 0, 0, 0];
    let _ = svc4(NR_RT_SIGACTION, SIGTERM, &ksa as *const u64 as u64, 0, 8);
    let _ = svc4(NR_RT_SIGACTION, SIGINT, &ksa as *const u64 as u64, 0, 8);
    if h_mask {
        let _ = svc4(NR_RT_SIGPROCMASK, NT_SIG_SETMASK, &kf_oldmask as *const u64 as u64, 0, 8);
    }
    leg!(rep, kn == 0, &kc_mk[..kn]);

    // --- L350-L351: chdir answers what the resolver found ----------------------
    //
    // A file is not a missing directory, and this reads apart from the miss only
    // while the Linux row passes the native errno through.
    let cd_miss = b"/nonexistent-l6a\0";
    leg!(rep, svc3(NR_CHDIR, cd_miss.as_ptr() as u64, 0, 0) == NEG_ENOENT, b"L350\n");
    leg!(rep, svc3(NR_CHDIR, SELF_PATH.as_ptr() as u64, 0, 0) == NEG_ENOTDIR, b"L351\n");

    // --- L344-L345: SIGUSR1 and SIGUSR2 have a note each ----------------------
    //
    // Operator vote 15 (2026-11-02). Their family bits are past the first byte, so
    // the mask round trip is part of the claim. L344: each runs its handler with its
    // own number through kill, tgkill and tkill while its twin is blocked; the blocked
    // twin's tkill runs nothing until the unblock, and then runs it once. L345: each
    // ends a child asleep with no handler, and the wait reads its number.
    const SIGUSR1: u64 = 10;
    const SIGUSR2: u64 = 12;
    let mut ku_mk = [0u8; 200];
    let mut ku_n = 0;
    ksa = [handler_addr(), SA_RESTORER | SA_SIGINFO, restorer_addr(), 0];
    let ku_h1 = svc4(NR_RT_SIGACTION, SIGUSR1, &ksa as *const u64 as u64, 0, 8) == 0;
    let ku_h2 = svc4(NR_RT_SIGACTION, SIGUSR2, &ksa as *const u64 as u64, 0, 8) == 0;
    let mut ku_oldmask = 0u64;
    let ku_query = svc4(NR_RT_SIGPROCMASK, SIG_BLOCK, 0, &mut ku_oldmask as *mut u64 as u64, 8) == 0;
    if !(ku_h1 && ku_h2 && ku_query) {
        ku_n = put_bytes(&mut ku_mk, 0, b"L344 setup\n");
    } else {
        stamp_armed(rep, b"L344\n");
        for (sig, twin) in [(SIGUSR1, SIGUSR2), (SIGUSR2, SIGUSR1)] {
            let only_twin = 1u64 << (twin - 1);
            let _ = svc4(NR_RT_SIGPROCMASK, NT_SIG_SETMASK, &only_twin as *const u64 as u64, 0, 8);
            let mut seen = 0u64;
            let _ = svc4(NR_RT_SIGPROCMASK, SIG_BLOCK, 0, &mut seen as *mut u64 as u64, 8);
            if seen != only_twin && ku_n == 0 {
                ku_n = put_bytes(&mut ku_mk, 0, b"L344 mask read back wrong\n");
            }
            for (c, nr, a0, a1, a2) in [
                (b'k', NR_KILL, 0, sig, 0),
                (b'g', NR_TGKILL, kf_pid as u64, kf_tid as u64, sig),
                (b't', NR_TKILL, kf_tid as u64, sig, 0),
            ] {
                let f0 = sig_fired();
                let r = svc3(nr, a0, a1, a2);
                let fired = sig_fired() - f0;
                let signo = sig_signo();
                if !(r == 0 && fired == 1 && signo == sig) && ku_n == 0 {
                    ku_n = put_bytes(&mut ku_mk, 0, b"L344 ");
                    ku_n = put_bytes(&mut ku_mk, ku_n, &[c, b'=']);
                    ku_n = put_dec(&mut ku_mk, ku_n, r);
                    ku_n = put_bytes(&mut ku_mk, ku_n, b"/");
                    ku_n = put_dec(&mut ku_mk, ku_n, fired as i64);
                    ku_n = put_bytes(&mut ku_mk, ku_n, b"/");
                    ku_n = put_dec(&mut ku_mk, ku_n, signo as i64);
                    ku_n = put_bytes(&mut ku_mk, ku_n, b"\n");
                }
            }
            let f0 = sig_fired();
            let r = svc3(NR_TKILL, kf_tid as u64, twin, 0);
            let held = sig_fired() - f0;
            let none = 0u64;
            let _ = svc4(NR_RT_SIGPROCMASK, NT_SIG_SETMASK, &none as *const u64 as u64, 0, 8);
            let after = sig_fired() - f0;
            let signo = sig_signo();
            if !(r == 0 && held == 0 && after == 1 && signo == twin) && ku_n == 0 {
                ku_n = put_bytes(&mut ku_mk, 0, b"L344 twin=");
                ku_n = put_dec(&mut ku_mk, ku_n, r);
                ku_n = put_bytes(&mut ku_mk, ku_n, b"/");
                ku_n = put_dec(&mut ku_mk, ku_n, held as i64);
                ku_n = put_bytes(&mut ku_mk, ku_n, b"/");
                ku_n = put_dec(&mut ku_mk, ku_n, after as i64);
                ku_n = put_bytes(&mut ku_mk, ku_n, b"/");
                ku_n = put_dec(&mut ku_mk, ku_n, signo as i64);
                ku_n = put_bytes(&mut ku_mk, ku_n, b"\n");
            }
        }
        stamp_disarm(rep);
    }
    ksa = [SIG_DFL, 0, 0, 0];
    let _ = svc4(NR_RT_SIGACTION, SIGUSR1, &ksa as *const u64 as u64, 0, 8);
    let _ = svc4(NR_RT_SIGACTION, SIGUSR2, &ksa as *const u64 as u64, 0, 8);
    if ku_query {
        let _ = svc4(NR_RT_SIGPROCMASK, NT_SIG_SETMASK, &ku_oldmask as *const u64 as u64, 0, 8);
    }
    leg!(rep, ku_n == 0, &ku_mk[..ku_n]);

    ku_n = 0;
    for sig in [SIGUSR1, SIGUSR2] {
        let kid = svc6(NR_CLONE, SIGCHLD, 0, 0, 0, 0, 0);
        if kid == 0 {
            let un = 1u64 << (sig - 1);
            let _ = svc4(NR_RT_SIGPROCMASK, SIG_UNBLOCK, &un as *const u64 as u64, 0, 8);
            let ts: [i64; 2] = [10, 0];
            let _ = svc4(NR_PPOLL, 0, 0, ts.as_ptr() as u64, 0);
            linux_exit(0)
        }
        // Posted at once, the note beats the child's first entry and kills it there, and
        // no sleeper is ever woken. Correct code passes either way, so a late child is safe.
        let settle: [i64; 2] = [0, 200_000_000];
        let _ = svc4(NR_PPOLL, 0, 0, settle.as_ptr() as u64, 0);
        let posted = if kid > 0 { svc3(NR_KILL, kid as u64, sig, 0) } else { 1 };
        let ws = if kid > 0 { reap_or_kill(kid) } else { None };
        if !(posted == 0 && matches!(ws, Some(w) if (w & 0x7f) == sig as i32)) && ku_n == 0 {
            ku_n = put_bytes(&mut ku_mk, 0, b"L345 sig=");
            ku_n = put_dec(&mut ku_mk, ku_n, sig as i64);
            ku_n = put_bytes(&mut ku_mk, ku_n, b" fork=");
            ku_n = put_dec(&mut ku_mk, ku_n, kid);
            ku_n = put_bytes(&mut ku_mk, ku_n, b" kill=");
            ku_n = put_dec(&mut ku_mk, ku_n, posted);
            ku_n = put_bytes(&mut ku_mk, ku_n, b" ws=");
            ku_n = put_dec(&mut ku_mk, ku_n, ws.map_or(-1, |w| w as i64));
            ku_n = put_bytes(&mut ku_mk, ku_n, b"\n");
        }
    }
    leg!(rep, ku_n == 0, &ku_mk[..ku_n]);

    // --- L346-L349: the kernel restarts a call for SA_RESTART -----------------
    //
    // ARCH 8.8.3 (operator vote 19). Each runs in a child with its own rows: SIGUSR1
    // caught under SA_RESTART, SIGCHLD back to default so no exit ends these waits. The
    // child says it is about to wait, the parent settles and posts, then sends the byte
    // that lets the wait finish.
    //   L346: a pipe read returns the byte, and the frame's pc names the svc, so the
    //         rewind came before the frame was built.
    //   L347: wait4 reaps the child it was waiting for.
    //   L348: an untimed futex wait is woken by its peer, not ended by the note.
    //   L349: ppoll is on signal(7)'s never-restarted list, so it reads EINTR anyway.
    // A note that beat the wait is no witness of it: the child exits 9 and the parent
    // tries again with a longer settle.
    const SA_RESTART: u64 = 0x1000_0000;
    const RS_EARLY: i32 = 9;
    static RS_WORD: AtomicU32 = AtomicU32::new(0);
    static RS_DATA_FD: AtomicU32 = AtomicU32::new(0);

    extern "C" fn rs_waker_main(_arg: u64) -> ! {
        unsafe {
            let un = 1u64 << (SIGUSR1 - 1);
            let _ = svc4(NR_RT_SIGPROCMASK, SIG_BLOCK, &un as *const u64 as u64, 0, 8);
            let mut one = [0u8; 1];
            let _ = svc3(NR_READ, RS_DATA_FD.load(Ordering::SeqCst) as u64,
                         one.as_mut_ptr() as u64, 1);
            RS_WORD.store(1, Ordering::SeqCst);
            let _ = svc3(NR_FUTEX, core::ptr::addr_of!(RS_WORD) as u64,
                         FUTEX_WAKE | FUTEX_PRIVATE, 1);
            linux_thread_exit(0)
        }
    }

    unsafe fn rs_child(mode: u32, status_w: i32, data_r: i32) -> ! {
        let ksa: [u64; 4] = [handler_addr(), SA_RESTORER | SA_SIGINFO | SA_RESTART,
                             restorer_addr(), 0];
        let dfl: [u64; 4] = [SIG_DFL, 0, 0, 0];
        let un = 1u64 << (SIGUSR1 - 1);
        if svc4(NR_RT_SIGACTION, SIGUSR1, &ksa as *const u64 as u64, 0, 8) != 0
            || svc4(NR_RT_SIGACTION, SIGCHLD, &dfl as *const u64 as u64, 0, 8) != 0
            || svc4(NR_RT_SIGPROCMASK, SIG_UNBLOCK, &un as *const u64 as u64, 0, 8) != 0
        {
            linux_exit(10)
        }
        let pre = sig_fired();
        let say = b"R";
        let mut one = [0u8; 1];
        match mode {
            0 => {
                let _ = svc3(NR_WRITE, status_w as u64, say.as_ptr() as u64, 1);
                let n = svc3(NR_READ, data_r as u64, one.as_mut_ptr() as u64, 1);
                if n != 1 || one[0] != b'D' {
                    linux_exit(11)
                }
                if sig_fired() <= pre {
                    linux_exit(12)
                }
                const SVC_0: u32 = 0xD400_0001;
                if core::ptr::read_volatile(sig_uc_pc() as *const u32) != SVC_0 {
                    linux_exit(RS_EARLY as i64)
                }
            }
            1 => {
                let gc = svc6(NR_CLONE, SIGCHLD, 0, 0, 0, 0, 0);
                if gc == 0 {
                    let _ = svc3(NR_READ, data_r as u64, one.as_mut_ptr() as u64, 1);
                    linux_exit(7)
                }
                let _ = svc3(NR_WRITE, status_w as u64, say.as_ptr() as u64, 1);
                let mut ws: i32 = -1;
                let r = svc4(NR_WAIT4, gc as u64, &mut ws as *mut i32 as u64, 0, 0);
                if r != gc || (ws & 0x7f) != 0 || ((ws >> 8) & 0xff) != 7 {
                    linux_exit(13)
                }
                if sig_fired() <= pre {
                    linux_exit(RS_EARLY as i64)
                }
            }
            2 => {
                RS_DATA_FD.store(data_r as u32, Ordering::SeqCst);
                let peer = __viv_clone_thread(
                    rs_waker_main,
                    core::ptr::addr_of!(THREAD_STACK) as u64 + (16 * 1024),
                    CLONE_FLAGS_THREAD,
                    0,
                    core::ptr::addr_of!(PTID_WORD) as u64,
                    core::ptr::addr_of!(THREAD_TLS_AREA) as u64,
                    core::ptr::addr_of!(CTID_WORD) as u64,
                );
                if peer <= 0 {
                    linux_exit(14)
                }
                let _ = svc3(NR_WRITE, status_w as u64, say.as_ptr() as u64, 1);
                let r = svc6(NR_FUTEX, core::ptr::addr_of!(RS_WORD) as u64,
                             FUTEX_WAIT | FUTEX_PRIVATE, 0, 0, 0, 0);
                if r != 0 && r != -11 {
                    linux_exit(15)
                }
                if RS_WORD.load(Ordering::SeqCst) != 1 {
                    linux_exit(16)
                }
                if sig_fired() <= pre {
                    linux_exit(RS_EARLY as i64)
                }
            }
            _ => {
                let _ = svc3(NR_WRITE, status_w as u64, say.as_ptr() as u64, 1);
                let ts: [i64; 2] = [3, 0];
                let r = svc6(NR_PPOLL, 0, 0, ts.as_ptr() as u64, 0, 8, 0);
                if r == 0 && sig_fired() > pre {
                    linux_exit(RS_EARLY as i64)
                }
                if r != -4 || sig_fired() <= pre {
                    linux_exit(17)
                }
            }
        }
        linux_exit(0)
    }

    let mut rs_mk = [0u8; 80];
    let mut rs_n = 0usize;
    for (mode, mark) in [(0u32, b"L346"), (1, b"L347"), (2, b"L348"), (3, b"L349")] {
        let mut settle_ns: i64 = 200_000_000;
        let mut ws: Option<i32> = None;
        let mut kid = -1i64;
        for _ in 0..3 {
            let mut rp: [i32; 2] = [-1, -1];
            let mut dp: [i32; 2] = [-1, -1];
            if svc3(NR_PIPE2, rp.as_mut_ptr() as u64, 0, 0) != 0
                || svc3(NR_PIPE2, dp.as_mut_ptr() as u64, 0, 0) != 0
            {
                break;
            }
            kid = svc6(NR_CLONE, SIGCHLD, 0, 0, 0, 0, 0);
            if kid == 0 {
                let _ = svc3(NR_CLOSE, rp[0] as u64, 0, 0);
                let _ = svc3(NR_CLOSE, dp[1] as u64, 0, 0);
                rs_child(mode, rp[1], dp[0])
            }
            let _ = svc3(NR_CLOSE, rp[1] as u64, 0, 0);
            let _ = svc3(NR_CLOSE, dp[0] as u64, 0, 0);
            let mut one = [0u8; 1];
            let _ = svc3(NR_READ, rp[0] as u64, one.as_mut_ptr() as u64, 1);
            let settle: [i64; 2] = [settle_ns / 1_000_000_000, settle_ns % 1_000_000_000];
            let _ = svc4(NR_PPOLL, 0, 0, settle.as_ptr() as u64, 0);
            if kid > 0 {
                let _ = svc3(NR_KILL, kid as u64, SIGUSR1, 0);
            }
            let after: [i64; 2] = [0, 100_000_000];
            let _ = svc4(NR_PPOLL, 0, 0, after.as_ptr() as u64, 0);
            let d = b"D";
            let _ = svc3(NR_WRITE, dp[1] as u64, d.as_ptr() as u64, 1);
            ws = if kid > 0 { reap_or_kill(kid) } else { None };
            let _ = svc3(NR_CLOSE, rp[0] as u64, 0, 0);
            let _ = svc3(NR_CLOSE, dp[1] as u64, 0, 0);
            if !matches!(ws, Some(w) if (w & 0x7f) == 0 && ((w >> 8) & 0xff) == RS_EARLY) {
                break;
            }
            settle_ns *= 2;
        }
        if !matches!(ws, Some(0)) && rs_n == 0 {
            rs_n = put_bytes(&mut rs_mk, 0, mark);
            rs_n = put_bytes(&mut rs_mk, rs_n, b" fork=");
            rs_n = put_dec(&mut rs_mk, rs_n, kid);
            rs_n = put_bytes(&mut rs_mk, rs_n, b" ws=");
            rs_n = put_dec(&mut rs_mk, rs_n, ws.map_or(-1, |w| w as i64));
            rs_n = put_bytes(&mut rs_mk, rs_n, b"\n");
        }
    }
    leg!(rep, rs_n == 0, &rs_mk[..rs_n]);

    // --- L339-L343: tgkill reaches exactly the thread it names ---------------
    //
    // ARCH 7.6.4 (operator vote 5, 2026-10-21). A peer blocks in ppoll with
    // SIGTERM open in both threads. L339: the setup. L340: tgkill(pid, peer) runs
    // the handler once, on the peer, and its ppoll reads EINTR; a process-directed
    // post runs it on this thread instead, at the tail of the tgkill itself, and
    // the peer's wait never moves. L341: this thread's own ppolls across that all
    // ran their full time. L342: this thread blocks SIGTERM and tgkills itself:
    // the open, blocked peer must leave it alone, and unblocking runs the handler
    // here. L343: in a child with no handler, tgkill at a peer blocked in ppoll
    // ends the group with SIGTERM while the caller, which blocks it, sleeps.
    const TD_LONG_NS: i64 = 200_000_000;
    let mut td_pp: [i32; 2] = [-1, -1];
    let td_pipe = svc3(NR_PIPE2, td_pp.as_mut_ptr() as u64, 0, 0) == 0;
    ksa = [nt_sig_handler as *const () as usize as u64, SA_RESTORER | SA_SIGINFO, restorer_addr(), 0];
    let td_act = svc4(NR_RT_SIGACTION, SIGTERM, &ksa as *const u64 as u64, 0, 8) == 0;
    let td_un = 1u64 << (SIGTERM - 1);
    let mut td_old = 0u64;
    let td_mask = svc4(NR_RT_SIGPROCMASK, SIG_UNBLOCK, &td_un as *const u64 as u64,
                       &mut td_old as *mut u64 as u64, 8) == 0;
    NT_POLL_FD.store(td_pp[0] as u32, Ordering::SeqCst);
    NT_ENTERED.store(0, Ordering::SeqCst);
    NT_RESULT.store(NP5_UNSET, Ordering::SeqCst);
    NT_REVENTS.store(0, Ordering::SeqCst);
    NT_INTRS.store(0, Ordering::SeqCst);
    NT_FIRED.store(0, Ordering::SeqCst);
    NT_TP.store(NT_NO_TP, Ordering::SeqCst);
    CTID_WORD.store(CTID_ARMED, Ordering::SeqCst);
    let td_tls = core::ptr::addr_of!(THREAD_TLS_AREA) as u64;
    let td_peer = if td_pipe {
        __viv_clone_thread(
            nt_poller_main,
            core::ptr::addr_of!(THREAD_STACK) as u64 + (16 * 1024),
            CLONE_FLAGS_THREAD,
            0,
            core::ptr::addr_of!(PTID_WORD) as u64,
            td_tls,
            core::ptr::addr_of!(CTID_WORD) as u64,
        )
    } else {
        -1
    };
    let td_entered = td_peer > 0 && futex_wait_until_ne(core::ptr::addr_of!(NT_ENTERED), 0, 8);
    let td_settle: [i64; 2] = [0, 300_000_000];
    let _ = svc6(NR_PPOLL, 0, 0, td_settle.as_ptr() as u64, 0, 8, 0);

    let td_pid = svc3(NR_GETPID, 0, 0, 0);
    let td_self = svc3(NR_GETTID, 0, 0, 0);
    let td_main_tp = nt_tp();
    let td_rc = svc3(NR_TGKILL, td_pid as u64, td_peer as u64, SIGTERM);
    // Each nap is a wait a note taken here would end in EINTR.
    let td_nap: [i64; 2] = [0, 50_000_000];
    let mut td_main_intrs = 0i64;
    let mut td_naps = 0u32;
    while NT_FIRED.load(Ordering::SeqCst) == 0 && td_naps < 80 {
        if svc6(NR_PPOLL, 0, 0, td_nap.as_ptr() as u64, 0, 8, 0) == -4 {
            td_main_intrs += 1;
        }
        td_naps += 1;
    }
    let td_full: [i64; 2] = [0, TD_LONG_NS];
    let td_main_r = svc6(NR_PPOLL, 0, 0, td_full.as_ptr() as u64, 0, 8, 0);
    let td_fired1 = NT_FIRED.load(Ordering::SeqCst);
    let td_on_peer = NT_TP.load(Ordering::SeqCst) == td_tls;

    NT_TP.store(NT_NO_TP, Ordering::SeqCst);
    let td_blocked = svc4(NR_RT_SIGPROCMASK, SIG_BLOCK, &td_un as *const u64 as u64, 0, 8) == 0;
    let td_rc2 = svc3(NR_TGKILL, td_pid as u64, td_self as u64, SIGTERM);
    let _ = svc6(NR_PPOLL, 0, 0, td_full.as_ptr() as u64, 0, 8, 0);
    let td_held = NT_FIRED.load(Ordering::SeqCst) - td_fired1;
    let _ = svc4(NR_RT_SIGPROCMASK, SIG_UNBLOCK, &td_un as *const u64 as u64, 0, 8);
    let td_after = NT_FIRED.load(Ordering::SeqCst) - td_fired1;
    let td_on_main = NT_TP.load(Ordering::SeqCst) == td_main_tp;

    let td_one = [b'x'];
    let td_wrote = td_pipe && svc3(NR_WRITE, td_pp[1] as u64, td_one.as_ptr() as u64, 1) == 1;
    let td_joined = td_entered
        && futex_wait_until_ne(core::ptr::addr_of!(CTID_WORD), CTID_ARMED, 8)
        && CTID_WORD.load(Ordering::SeqCst) == 0;
    let td_r = NT_RESULT.load(Ordering::SeqCst) as i64;
    let td_intrs = NT_INTRS.load(Ordering::SeqCst);

    // Drained first, so a child inheriting this pipe polls an empty one.
    let mut td_drain = [0u8; 1];
    let _ = svc3(NR_READ, td_pp[0] as u64, td_drain.as_mut_ptr() as u64, 1);
    let td_kid = svc6(NR_CLONE, SIGCHLD, 0, 0, 0, 0, 0);
    if td_kid == 0 {
        ksa = [SIG_DFL, 0, 0, 0];
        let _ = svc4(NR_RT_SIGACTION, SIGTERM, &ksa as *const u64 as u64, 0, 8);
        NT_ENTERED.store(0, Ordering::SeqCst);
        CTID_WORD.store(CTID_ARMED, Ordering::SeqCst);
        let kp = __viv_clone_thread(
            nt_poller_main,
            core::ptr::addr_of!(THREAD_STACK) as u64 + (16 * 1024),
            CLONE_FLAGS_THREAD,
            0,
            core::ptr::addr_of!(PTID_WORD) as u64,
            td_tls,
            core::ptr::addr_of!(CTID_WORD) as u64,
        );
        if kp <= 0 || !futex_wait_until_ne(core::ptr::addr_of!(NT_ENTERED), 0, 8) {
            linux_exit(3)
        }
        let _ = svc6(NR_PPOLL, 0, 0, td_settle.as_ptr() as u64, 0, 8, 0);
        if svc4(NR_RT_SIGPROCMASK, SIG_BLOCK, &td_un as *const u64 as u64, 0, 8) != 0 {
            linux_exit(4)
        }
        if svc3(NR_TGKILL, svc3(NR_GETPID, 0, 0, 0) as u64, kp as u64, SIGTERM) != 0 {
            linux_exit(5)
        }
        let td_hold: [i64; 2] = [5, 0];
        let _ = svc6(NR_PPOLL, 0, 0, td_hold.as_ptr() as u64, 0, 8, 0);
        linux_exit(6)
    }
    let mut td_ws: i32 = -1;
    let td_reaped = td_kid > 0
        && wait4_r(td_kid as u64, &mut td_ws as *mut i32 as u64, 0) == td_kid;

    ksa = [SIG_DFL, 0, 0, 0];
    let _ = svc4(NR_RT_SIGACTION, SIGTERM, &ksa as *const u64 as u64, 0, 8);
    if td_mask {
        let _ = svc4(NR_RT_SIGPROCMASK, NT_SIG_SETMASK, &td_old as *const u64 as u64, 0, 8);
    }
    if td_pipe {
        svc3(NR_CLOSE, td_pp[0] as u64, 0, 0);
        svc3(NR_CLOSE, td_pp[1] as u64, 0, 0);
    }
    leg!(
        rep,
        td_pipe && td_act && td_mask && td_entered && td_wrote && td_joined && td_blocked
            && td_main_tp != td_tls && td_rc == 0 && td_rc2 == 0 && td_kid > 0,
        b"L339\n"
    );
    let mut td_mk = [0u8; 160];
    let mut tn = 0usize;
    if !(td_fired1 == 1 && td_on_peer && td_intrs == 1 && td_r == 1) {
        tn = put_bytes(&mut td_mk, 0, b"L340 fired=");
    } else if !(td_main_intrs == 0 && td_main_r == 0) {
        tn = put_bytes(&mut td_mk, 0, b"L341 fired=");
    } else if !(td_held == 0 && td_after == 1 && td_on_main) {
        tn = put_bytes(&mut td_mk, 0, b"L342 fired=");
    } else if !(td_reaped && td_ws & 0x7f == SIGTERM as i32) {
        tn = put_bytes(&mut td_mk, 0, b"L343 fired=");
    }
    if tn > 0 {
        tn = put_dec(&mut td_mk, tn, td_fired1 as i64);
        tn = put_bytes(&mut td_mk, tn, b" on_peer=");
        tn = put_dec(&mut td_mk, tn, td_on_peer as i64);
        tn = put_bytes(&mut td_mk, tn, b" intrs=");
        tn = put_dec(&mut td_mk, tn, td_intrs as i64);
        tn = put_bytes(&mut td_mk, tn, b" r=");
        tn = put_dec(&mut td_mk, tn, td_r);
        tn = put_bytes(&mut td_mk, tn, b" main=");
        tn = put_dec(&mut td_mk, tn, td_main_intrs);
        tn = put_bytes(&mut td_mk, tn, b"/");
        tn = put_dec(&mut td_mk, tn, td_main_r);
        tn = put_bytes(&mut td_mk, tn, b" held=");
        tn = put_dec(&mut td_mk, tn, td_held as i64);
        tn = put_bytes(&mut td_mk, tn, b" after=");
        tn = put_dec(&mut td_mk, tn, td_after as i64);
        tn = put_bytes(&mut td_mk, tn, b" on_main=");
        tn = put_dec(&mut td_mk, tn, td_on_main as i64);
        tn = put_bytes(&mut td_mk, tn, b" ws=");
        tn = put_dec(&mut td_mk, tn, td_ws as i64);
        tn = put_bytes(&mut td_mk, tn, b"\n");
    }
    leg!(rep, tn == 0, &td_mk[..tn]);

    // --- L352-L358: rt_sigsuspend and rt_sigtimedwait -------------------------
    //
    // Operator vote 24. The one mechanism, from the side a Linux guest sees.
    //   L352: a note held by the caller's mask ends a suspend that opens it. The handler
    //         runs under the wait's mask, sa_mask and its own bit; its frame's uc_sigmask
    //         reads the caller's mask, not the wait's; and the caller's mask is back at
    //         its return, so the next note stays held.
    //   L353: an SA_RESTART row changes nothing: a sigsuspend is never restarted.
    //   L354: rt_sigtimedwait takes a held note and runs no handler; the note is gone.
    //   L355: its timeout reads EAGAIN, after the time.
    //   L356: the refusals: sigsetsize, a bad timespec, bad pointers.
    //   L357: a child asleep in each wait is ended by a post from its parent.
    //   L358: with no handler the post ends the child in its wait.
    const NR_RT_SIGSUSPEND: u64 = 133;
    const NR_RT_SIGTIMEDWAIT: u64 = 137;
    const NW_SI_CODE_KERNEL: i32 = 128;
    const NW_EAGAIN: i64 = -11;
    const NW_EINTR: i64 = -4;
    const NW_EFAULT: i64 = -14;
    let nw_addr = viv_nw_handler as *const () as usize as u64;
    let nw_usr1 = 1u64 << (SIGUSR1 - 1);
    let nw_usr2 = 1u64 << (SIGUSR2 - 1);
    let nw_term = 1u64 << (SIGTERM - 1);
    let nw_held = nw_usr1 | nw_usr2;
    let mut nw_oldmask = 0u64;
    let nw_query = svc4(NR_RT_SIGPROCMASK, SIG_BLOCK, 0, &mut nw_oldmask as *mut u64 as u64, 8) == 0;
    ksa = [nw_addr, SA_RESTORER | SA_SIGINFO, restorer_addr(), nw_term];
    let nw_h1 = svc4(NR_RT_SIGACTION, SIGUSR1, &ksa as *const u64 as u64, 0, 8) == 0;
    let nw_h2 = svc4(NR_RT_SIGACTION, SIGUSR2, &ksa as *const u64 as u64, 0, 8) == 0;
    leg!(rep, nw_query && nw_h1 && nw_h2, b"L352 setup\n");

    let _ = svc4(NR_RT_SIGPROCMASK, NT_SIG_SETMASK, &nw_held as *const u64 as u64, 0, 8);
    let nw_r0 = svc3(NR_TKILL, kf_tid as u64, SIGUSR1, 0);
    let nw_before = nw_runs();
    let nw_wait_mask = nw_usr2;
    let nw_r1 = svc4(NR_RT_SIGSUSPEND, &nw_wait_mask as *const u64 as u64, 8, 0, 0);
    let nw_after = nw_runs();
    let nw_in = core::ptr::read_volatile(&raw const NW_MASK_IN);
    let nw_uc = core::ptr::read_volatile(&raw const NW_UC_MASK);
    let mut nw_back = 0u64;
    let _ = svc4(NR_RT_SIGPROCMASK, SIG_BLOCK, 0, &mut nw_back as *mut u64 as u64, 8);
    let nw_r2 = svc3(NR_TKILL, kf_tid as u64, SIGUSR1, 0);
    let nw_after2 = nw_runs();
    let mut nw_mk = [0u8; 160];
    let mut nw_n = 0usize;
    if !(nw_r0 == 0 && nw_before == 0 && nw_r1 == NW_EINTR && nw_after == 1
        && nw_in == (nw_usr2 | nw_term | nw_usr1) && nw_uc == nw_held
        && nw_back == nw_held && nw_r2 == 0 && nw_after2 == 1)
    {
        nw_n = put_bytes(&mut nw_mk, 0, b"L352 r=");
        nw_n = put_dec(&mut nw_mk, nw_n, nw_r1);
        nw_n = put_bytes(&mut nw_mk, nw_n, b" runs=");
        nw_n = put_dec(&mut nw_mk, nw_n, nw_before as i64);
        nw_n = put_bytes(&mut nw_mk, nw_n, b"/");
        nw_n = put_dec(&mut nw_mk, nw_n, nw_after as i64);
        nw_n = put_bytes(&mut nw_mk, nw_n, b"/");
        nw_n = put_dec(&mut nw_mk, nw_n, nw_after2 as i64);
        nw_n = put_bytes(&mut nw_mk, nw_n, b" in=");
        nw_n = put_dec(&mut nw_mk, nw_n, nw_in as i64);
        nw_n = put_bytes(&mut nw_mk, nw_n, b" uc=");
        nw_n = put_dec(&mut nw_mk, nw_n, nw_uc as i64);
        nw_n = put_bytes(&mut nw_mk, nw_n, b" back=");
        nw_n = put_dec(&mut nw_mk, nw_n, nw_back as i64);
        nw_n = put_bytes(&mut nw_mk, nw_n, b"\n");
    }
    leg!(rep, nw_n == 0, &nw_mk[..nw_n]);

    ksa = [nw_addr, SA_RESTORER | SA_SIGINFO | SA_RESTART, restorer_addr(), nw_term];
    let _ = svc4(NR_RT_SIGACTION, SIGUSR1, &ksa as *const u64 as u64, 0, 8);
    let nw_r3 = svc4(NR_RT_SIGSUSPEND, &nw_wait_mask as *const u64 as u64, 8, 0, 0);
    leg!(rep, nw_r3 == NW_EINTR && nw_runs() == 2, b"L353\n");

    let nw_r4 = svc3(NR_TKILL, kf_tid as u64, SIGUSR2, 0);
    let nw_before = nw_runs();
    let mut nw_si = [0u8; 128];
    let nw_only2 = nw_usr2;
    let nw_r5 = svc4(NR_RT_SIGTIMEDWAIT, &nw_only2 as *const u64 as u64,
                     nw_si.as_mut_ptr() as u64, 0, 8);
    let nw_signo = core::ptr::read_unaligned(nw_si.as_ptr() as *const i32);
    let nw_code = core::ptr::read_unaligned(nw_si.as_ptr().add(8) as *const i32);
    let nw_zero: [i64; 2] = [0, 0];
    let nw_r6 = svc4(NR_RT_SIGTIMEDWAIT, &nw_only2 as *const u64 as u64, 0,
                     nw_zero.as_ptr() as u64, 8);
    leg!(rep, nw_r4 == 0 && nw_r5 == SIGUSR2 as i64 && nw_signo == SIGUSR2 as i32
        && nw_code == NW_SI_CODE_KERNEL && nw_runs() == nw_before && nw_r6 == NW_EAGAIN,
        b"L354\n");

    let nw_ts: [i64; 2] = [0, 30_000_000];
    let nw_t0 = mono_ns();
    let nw_r7 = svc4(NR_RT_SIGTIMEDWAIT, &nw_only2 as *const u64 as u64, 0,
                     nw_ts.as_ptr() as u64, 8);
    let nw_spent = mono_ns() - nw_t0;
    leg!(rep, nw_r7 == NW_EAGAIN && nw_spent >= 25_000_000, b"L355\n");

    let nw_bad1: [i64; 2] = [0, 2_000_000_000];
    let nw_bad2: [i64; 2] = [-1, 0];
    leg!(rep, svc4(NR_RT_SIGSUSPEND, &nw_only2 as *const u64 as u64, 4, 0, 0) == NEG_EINVAL
        && svc4(NR_RT_SIGSUSPEND, 8, 8, 0, 0) == NW_EFAULT
        && svc4(NR_RT_SIGTIMEDWAIT, &nw_only2 as *const u64 as u64, 0, 0, 4) == NEG_EINVAL
        && svc4(NR_RT_SIGTIMEDWAIT, 8, 0, 0, 8) == NW_EFAULT
        && svc4(NR_RT_SIGTIMEDWAIT, &nw_only2 as *const u64 as u64, 0,
                nw_bad1.as_ptr() as u64, 8) == NEG_EINVAL
        && svc4(NR_RT_SIGTIMEDWAIT, &nw_only2 as *const u64 as u64, 0,
                nw_bad2.as_ptr() as u64, 8) == NEG_EINVAL,
        b"L356\n");

    // SIGUSR1 stays held until the wait opens it, so a post that beats the child to its
    // wait waits there too.
    nw_n = 0;
    let nw_only1 = nw_usr1;
    let nw_none = 0u64;
    for mode in 0..3u32 {
        let mut rp: [i32; 2] = [-1, -1];
        if svc3(NR_PIPE2, rp.as_mut_ptr() as u64, 0, 0) != 0 {
            nw_n = put_bytes(&mut nw_mk, 0, b"L357 pipe\n");
            break;
        }
        let kid = svc6(NR_CLONE, SIGCHLD, 0, 0, 0, 0, 0);
        if kid == 0 {
            if mode == 2 {
                ksa = [SIG_DFL, 0, 0, 0];
                let _ = svc4(NR_RT_SIGACTION, SIGUSR1, &ksa as *const u64 as u64, 0, 8);
            }
            let r = b"R";
            let _ = svc3(NR_WRITE, rp[1] as u64, r.as_ptr() as u64, 1);
            let runs = nw_runs();
            if mode == 1 {
                let got = svc4(NR_RT_SIGTIMEDWAIT, &nw_only1 as *const u64 as u64, 0, 0, 8);
                linux_exit(if got == SIGUSR1 as i64 && nw_runs() == runs { 0 } else { 71 })
            }
            let got = svc4(NR_RT_SIGSUSPEND, &nw_none as *const u64 as u64, 8, 0, 0);
            linux_exit(if mode == 0 && got == NW_EINTR && nw_runs() == runs + 1 { 0 } else { 72 })
        }
        let _ = svc3(NR_CLOSE, rp[1] as u64, 0, 0);
        let mut one = [0u8; 1];
        let _ = svc3(NR_READ, rp[0] as u64, one.as_mut_ptr() as u64, 1);
        let _ = svc3(NR_CLOSE, rp[0] as u64, 0, 0);
        let settle: [i64; 2] = [0, 100_000_000];
        let _ = svc4(NR_PPOLL, 0, 0, settle.as_ptr() as u64, 0);
        let posted = if kid > 0 { svc3(NR_KILL, kid as u64, SIGUSR1, 0) } else { 1 };
        let ws = if kid > 0 { reap_or_kill(kid) } else { None };
        let good = posted == 0 && match (mode, ws) {
            (2, Some(w)) => (w & 0x7f) == SIGUSR1 as i32,
            (_, Some(w)) => w == 0,
            _ => false,
        };
        if !good && nw_n == 0 {
            nw_n = put_bytes(&mut nw_mk, 0, if mode == 2 { b"L358" } else { b"L357" });
            nw_n = put_bytes(&mut nw_mk, nw_n, b" mode=");
            nw_n = put_dec(&mut nw_mk, nw_n, mode as i64);
            nw_n = put_bytes(&mut nw_mk, nw_n, b" fork=");
            nw_n = put_dec(&mut nw_mk, nw_n, kid);
            nw_n = put_bytes(&mut nw_mk, nw_n, b" ws=");
            nw_n = put_dec(&mut nw_mk, nw_n, ws.map_or(-1, |w| w as i64));
            nw_n = put_bytes(&mut nw_mk, nw_n, b"\n");
        }
    }
    leg!(rep, nw_n == 0, &nw_mk[..nw_n]);

    // --- L359-L368: ppoll's and pselect6's mask, and rt_sigpending ------------
    //
    // Operator vote 28. A mask in for one call that can also end some other way.
    //   L359: a held note a ppoll's mask opens ends the ppoll with EINTR. The handler
    //         runs under the call's mask, sa_mask and its own bit; its frame reads the
    //         caller's mask, which is back at its return, so the next note stays held.
    //   L360: a ready fd beside that note answers ready and runs no handler. The
    //         caller's mask is back, and the note is still pending: rt_sigpending
    //         shows it, and rt_sigtimedwait takes it.
    //   L361: a deadline restores too, and the next note stays held.
    //   L362-L364: the same three for pselect6, whose sets come home on the ready one.
    //   L365: the forms with no fds take a mask as well.
    //   L366: the refusals.
    //   L367: rt_sigpending names what is held, and only that.
    //   L368: a child asleep in each form is ended by a post, handled or not. A held note
    //         whose row terminates ends it at once when the mask opens it. One whose
    //         default is ignore is not an EINTR: the wait goes on, to its deadline.
    const NV_POLLIN: i16 = 1;
    #[inline(always)]
    unsafe fn nv_mask() -> u64 {
        let mut m = 0u64;
        let _ = svc4(NR_RT_SIGPROCMASK, 0, 0, &mut m as *mut u64 as u64, 8);
        m
    }
    #[inline(always)]
    unsafe fn nv_pending() -> u64 {
        let mut m = !0u64;
        let r = svc3(NR_RT_SIGPENDING, &mut m as *mut u64 as u64, 8, 0);
        if r == 0 { m } else { !0u64 }
    }
    const NR_RT_SIGPENDING: u64 = 136;
    let mut nv_mk = [0u8; 200];
    let mut nv_n = 0usize;
    let mut nv_pipe: [i32; 2] = [-1, -1];
    let nv_piped = svc3(NR_PIPE2, nv_pipe.as_mut_ptr() as u64, 0, 0) == 0;
    ksa = [nw_addr, SA_RESTORER | SA_SIGINFO, restorer_addr(), nw_term];
    let nv_h1 = svc4(NR_RT_SIGACTION, SIGUSR1, &ksa as *const u64 as u64, 0, 8) == 0;
    leg!(rep, nv_piped && nv_h1 && nv_mask() == nw_held && nv_pending() == 0, b"L359 setup\n");
    let nv_rd = nv_pipe[0];
    let nv_two_s: [i64; 2] = [2, 0];
    let nv_short: [i64; 2] = [0, 30_000_000];
    let nv_zero: [i64; 2] = [0, 0];
    let nv_open = nw_usr2;
    let nv_byte = b"x";

    // The two calls, one variable apart from each other: which one, and its deadline.
    // The answer and, for pselect6, whether the read set came home holding the fd.
    #[inline(always)]
    unsafe fn nv_wait(pselect: bool, fd: i32, ts: *const i64, mask: *const u64) -> (i64, bool) {
        if pselect {
            let mut rd = [0u64; 16];
            rd[(fd as usize) / 64] = 1u64 << ((fd as usize) % 64);
            let pair: [u64; 2] = [mask as u64, 8];
            let r = svc6(NR_PSELECT6, (fd + 1) as u64, rd.as_mut_ptr() as u64, 0, 0, ts as u64,
                         pair.as_ptr() as u64);
            (r, rd[(fd as usize) / 64] & (1u64 << ((fd as usize) % 64)) != 0)
        } else {
            let mut one = NvPollFd { fd, events: NV_POLLIN, revents: 0 };
            let r = svc6(NR_PPOLL, &mut one as *mut NvPollFd as u64, 1, ts as u64, mask as u64, 8, 0);
            (r, one.revents & NV_POLLIN != 0)
        }
    }
    #[repr(C)]
    struct NvPollFd { fd: i32, events: i16, revents: i16 }

    for (pselect, m_note, m_ready, m_dead) in
        [(false, b"L359", b"L360", b"L361"), (true, b"L362", b"L363", b"L364")]
    {
        // The note the call's mask opens: EINTR, the handler, the mask back.
        let r0 = svc3(NR_TKILL, kf_tid as u64, SIGUSR1, 0);
        let before = nw_runs();
        let (r1, _) = nv_wait(pselect, nv_rd, nv_two_s.as_ptr(), &nv_open);
        let runs = nw_runs();
        let inn = core::ptr::read_volatile(&raw const NW_MASK_IN);
        let uc = core::ptr::read_volatile(&raw const NW_UC_MASK);
        let back = nv_mask();
        let r2 = svc3(NR_TKILL, kf_tid as u64, SIGUSR1, 0);
        let held = nw_runs() == runs;
        let taken = svc4(NR_RT_SIGTIMEDWAIT, &nw_usr1 as *const u64 as u64, 0, nv_zero.as_ptr() as u64, 8);
        if !(r0 == 0 && r1 == NW_EINTR && runs == before + 1
            && inn == (nw_usr2 | nw_term | nw_usr1) && uc == nw_held
            && back == nw_held && r2 == 0 && held && taken == SIGUSR1 as i64)
            && nv_n == 0
        {
            nv_n = put_bytes(&mut nv_mk, 0, m_note);
            nv_n = put_bytes(&mut nv_mk, nv_n, b" r=");
            nv_n = put_dec(&mut nv_mk, nv_n, r1);
            nv_n = put_bytes(&mut nv_mk, nv_n, b" runs=");
            nv_n = put_dec(&mut nv_mk, nv_n, (runs - before) as i64);
            nv_n = put_bytes(&mut nv_mk, nv_n, b" in=");
            nv_n = put_dec(&mut nv_mk, nv_n, inn as i64);
            nv_n = put_bytes(&mut nv_mk, nv_n, b" uc=");
            nv_n = put_dec(&mut nv_mk, nv_n, uc as i64);
            nv_n = put_bytes(&mut nv_mk, nv_n, b" back=");
            nv_n = put_dec(&mut nv_mk, nv_n, back as i64);
            nv_n = put_bytes(&mut nv_mk, nv_n, b" taken=");
            nv_n = put_dec(&mut nv_mk, nv_n, taken);
            nv_n = put_bytes(&mut nv_mk, nv_n, b"\n");
        }

        // A ready fd first: no handler, the mask back, the note still there.
        let w = svc3(NR_WRITE, nv_pipe[1] as u64, nv_byte.as_ptr() as u64, 1);
        let r0 = svc3(NR_TKILL, kf_tid as u64, SIGUSR1, 0);
        let before = nw_runs();
        let (r1, ready) = nv_wait(pselect, nv_rd, nv_two_s.as_ptr(), &nv_open);
        let runs = nw_runs();
        let back = nv_mask();
        let pend = nv_pending();
        let taken = svc4(NR_RT_SIGTIMEDWAIT, &nw_usr1 as *const u64 as u64, 0, nv_zero.as_ptr() as u64, 8);
        let pend2 = nv_pending();
        let mut drain = [0u8; 1];
        let d = svc3(NR_READ, nv_rd as u64, drain.as_mut_ptr() as u64, 1);
        if !(w == 1 && r0 == 0 && r1 == 1 && ready && runs == before && back == nw_held
            && pend == nw_usr1 && taken == SIGUSR1 as i64 && pend2 == 0 && d == 1)
            && nv_n == 0
        {
            nv_n = put_bytes(&mut nv_mk, 0, m_ready);
            nv_n = put_bytes(&mut nv_mk, nv_n, b" r=");
            nv_n = put_dec(&mut nv_mk, nv_n, r1);
            nv_n = put_bytes(&mut nv_mk, nv_n, b" runs=");
            nv_n = put_dec(&mut nv_mk, nv_n, (runs - before) as i64);
            nv_n = put_bytes(&mut nv_mk, nv_n, b" back=");
            nv_n = put_dec(&mut nv_mk, nv_n, back as i64);
            nv_n = put_bytes(&mut nv_mk, nv_n, b" pend=");
            nv_n = put_dec(&mut nv_mk, nv_n, pend as i64);
            nv_n = put_bytes(&mut nv_mk, nv_n, b"/");
            nv_n = put_dec(&mut nv_mk, nv_n, pend2 as i64);
            nv_n = put_bytes(&mut nv_mk, nv_n, b"\n");
        }

        // The deadline, with nothing to open it for: the mask back, and it works.
        let t0 = mono_ns();
        let (r1, _) = nv_wait(pselect, nv_rd, nv_short.as_ptr(), &nv_open);
        let spent = mono_ns() - t0;
        let back = nv_mask();
        let before = nw_runs();
        let r2 = svc3(NR_TKILL, kf_tid as u64, SIGUSR1, 0);
        let runs = nw_runs();
        let taken = svc4(NR_RT_SIGTIMEDWAIT, &nw_usr1 as *const u64 as u64, 0, nv_zero.as_ptr() as u64, 8);
        if !(r1 == 0 && spent >= 25_000_000 && back == nw_held && r2 == 0 && runs == before
            && taken == SIGUSR1 as i64)
            && nv_n == 0
        {
            nv_n = put_bytes(&mut nv_mk, 0, m_dead);
            nv_n = put_bytes(&mut nv_mk, nv_n, b" r=");
            nv_n = put_dec(&mut nv_mk, nv_n, r1);
            nv_n = put_bytes(&mut nv_mk, nv_n, b" back=");
            nv_n = put_dec(&mut nv_mk, nv_n, back as i64);
            nv_n = put_bytes(&mut nv_mk, nv_n, b"\n");
        }
    }
    leg!(rep, nv_n == 0, &nv_mk[..nv_n]);

    // No fds. ppoll's and pselect6's sleep are two paths through the kernel, and both
    // hold the mask: the note ends each, and a sleep with nothing to end it restores.
    let nv_pair: [u64; 2] = [&nv_open as *const u64 as u64, 8];
    let mut nv_bad = 0u32;
    for pselect in [false, true] {
        let sleep = |ts: *const i64| -> i64 {
            if pselect {
                svc6(NR_PSELECT6, 0, 0, 0, 0, ts as u64, nv_pair.as_ptr() as u64)
            } else {
                svc6(NR_PPOLL, 0, 0, ts as u64, &nv_open as *const u64 as u64, 8, 0)
            }
        };
        let r0 = svc3(NR_TKILL, kf_tid as u64, SIGUSR1, 0);
        let before = nw_runs();
        let r1 = sleep(nv_two_s.as_ptr());
        if !(r0 == 0 && r1 == NW_EINTR && nw_runs() == before + 1 && nv_mask() == nw_held) {
            nv_bad |= 1 << (pselect as u32);
        }
        let r2 = sleep(nv_short.as_ptr());
        if !(r2 == 0 && nv_mask() == nw_held) {
            nv_bad |= 4 << (pselect as u32);
        }
    }
    let mut nv_mk2 = [0u8; 40];
    let mut nv_n2 = 0usize;
    if nv_bad != 0 {
        nv_n2 = put_bytes(&mut nv_mk2, 0, b"L365 bad=");
        nv_n2 = put_dec(&mut nv_mk2, nv_n2, nv_bad as i64);
        nv_n2 = put_bytes(&mut nv_mk2, nv_n2, b"\n");
    }
    leg!(rep, nv_n2 == 0, &nv_mk2[..nv_n2]);

    // No refusal leaves a mask in place: L366's last term.
    let nv_badaddr: [u64; 2] = [8, 8];
    let nv_nomask: [u64; 2] = [0, 4];
    let nv_shortlen: [u64; 2] = [&nv_open as *const u64 as u64, 4];
    let mut nv_sel = [0u64; 16];
    nv_sel[(nv_rd as usize) / 64] = 1u64 << ((nv_rd as usize) % 64);
    let mut nv_one = NvPollFd { fd: nv_rd, events: NV_POLLIN, revents: 0 };
    let nv_ppoll_addr = &mut nv_one as *mut NvPollFd as u64;
    let nv_sel_addr = nv_sel.as_mut_ptr() as u64;
    let nv_tsz = nv_zero.as_ptr() as u64;
    let nv_refused = svc6(NR_PPOLL, nv_ppoll_addr, 1, nv_tsz, &nv_open as *const u64 as u64, 4, 0) == NEG_EINVAL
        && svc6(NR_PPOLL, nv_ppoll_addr, 1, nv_tsz, &nv_open as *const u64 as u64, 16, 0) == NEG_EINVAL
        && svc6(NR_PPOLL, nv_ppoll_addr, 1, nv_tsz, 8, 8, 0) == NW_EFAULT
        && svc6(NR_PPOLL, 0, 0, nv_tsz, 8, 8, 0) == NW_EFAULT
        && svc6(NR_PPOLL, nv_ppoll_addr, 1, nv_tsz, 0, 4, 0) == 0
        && svc6(NR_PSELECT6, (nv_rd + 1) as u64, nv_sel_addr, 0, 0, nv_tsz, nv_shortlen.as_ptr() as u64) == NEG_EINVAL
        && svc6(NR_PSELECT6, (nv_rd + 1) as u64, nv_sel_addr, 0, 0, nv_tsz, nv_badaddr.as_ptr() as u64) == NW_EFAULT
        && svc6(NR_PSELECT6, (nv_rd + 1) as u64, nv_sel_addr, 0, 0, nv_tsz, 8) == NW_EFAULT
        && svc6(NR_PSELECT6, (nv_rd + 1) as u64, nv_sel_addr, 0, 0, nv_tsz, nv_nomask.as_ptr() as u64) == 0;
    leg!(rep, nv_refused && nv_mask() == nw_held, b"L366\n");

    // Held by the mask, by thread or by process, each shows. A note nothing holds does
    // not wait to be seen: it has run.
    let nv_pid = svc3(NR_GETPID, 0, 0, 0);
    let nv_empty = nv_pending();
    let _ = svc3(NR_TKILL, kf_tid as u64, SIGUSR1, 0);
    let nv_p1 = nv_pending();
    let _ = svc3(NR_KILL, nv_pid as u64, SIGUSR2, 0);
    let nv_p2 = nv_pending();
    let nv_t1 = svc4(NR_RT_SIGTIMEDWAIT, &nw_usr1 as *const u64 as u64, 0, nv_tsz, 8);
    let nv_p3 = nv_pending();
    let nv_t2 = svc4(NR_RT_SIGTIMEDWAIT, &nw_usr2 as *const u64 as u64, 0, nv_tsz, 8);
    let nv_p4 = nv_pending();
    let nv_before = nw_runs();
    let _ = svc4(NR_RT_SIGPROCMASK, NT_SIG_SETMASK, &nw_usr2 as *const u64 as u64, 0, 8);
    let _ = svc3(NR_TKILL, kf_tid as u64, SIGUSR1, 0);
    let nv_p5 = nv_pending();
    let nv_ran = nw_runs() == nv_before + 1;
    let _ = svc4(NR_RT_SIGPROCMASK, NT_SIG_SETMASK, &nw_held as *const u64 as u64, 0, 8);
    let mut nv_word = 0u64;
    let nv_shape = svc3(NR_RT_SIGPENDING, &mut nv_word as *mut u64 as u64, 4, 0) == NEG_EINVAL
        && svc3(NR_RT_SIGPENDING, &mut nv_word as *mut u64 as u64, 16, 0) == NEG_EINVAL
        && svc3(NR_RT_SIGPENDING, 8, 8, 0) == NW_EFAULT;
    nv_n2 = 0;
    if !(nv_empty == 0 && nv_p1 == nw_usr1 && nv_p2 == nw_held && nv_t1 == SIGUSR1 as i64
        && nv_p3 == nw_usr2 && nv_t2 == SIGUSR2 as i64 && nv_p4 == 0 && nv_p5 == 0 && nv_ran && nv_shape)
    {
        nv_n2 = put_bytes(&mut nv_mk2, 0, b"L367 ");
        nv_n2 = put_dec(&mut nv_mk2, nv_n2, nv_p1 as i64);
        nv_n2 = put_bytes(&mut nv_mk2, nv_n2, b"/");
        nv_n2 = put_dec(&mut nv_mk2, nv_n2, nv_p2 as i64);
        nv_n2 = put_bytes(&mut nv_mk2, nv_n2, b"/");
        nv_n2 = put_dec(&mut nv_mk2, nv_n2, nv_p3 as i64);
        nv_n2 = put_bytes(&mut nv_mk2, nv_n2, b"/");
        nv_n2 = put_dec(&mut nv_mk2, nv_n2, nv_p5 as i64);
        nv_n2 = put_bytes(&mut nv_mk2, nv_n2, b"\n");
    }
    leg!(rep, nv_n2 == 0, &nv_mk2[..nv_n2]);

    // Modes: 0 ppoll, 1 pselect6, 2 ppoll with no fds: a post ends each, and the handler
    // ran. 3: the same with no handler, and the post ends the child. 4: a note already
    // held, whose row terminates, which the mask opens: the wait never starts. 5: one whose
    // default is ignore, which only the tail can drop: the timed wait goes on to its
    // deadline, and reads no EINTR.
    nv_n = 0;
    for mode in 0..6u32 {
        let mut rp: [i32; 2] = [-1, -1];
        if svc3(NR_PIPE2, rp.as_mut_ptr() as u64, 0, 0) != 0 {
            nv_n = put_bytes(&mut nv_mk, 0, b"L368 pipe\n");
            break;
        }
        let kid = svc6(NR_CLONE, SIGCHLD, 0, 0, 0, 0, 0);
        if kid == 0 {
            if mode == 3 || mode == 4 {
                ksa = [SIG_DFL, 0, 0, 0];
                let _ = svc4(NR_RT_SIGACTION, SIGUSR1, &ksa as *const u64 as u64, 0, 8);
            }
            let r = b"R";
            let _ = svc3(NR_WRITE, rp[1] as u64, r.as_ptr() as u64, 1);
            let runs = nw_runs();
            let me = svc3(NR_GETTID, 0, 0, 0);
            if mode == 5 {
                let chld = 1u64 << (SIGCHLD - 1);
                let more = nw_held | chld;
                ksa = [SIG_DFL, 0, 0, 0];
                let _ = svc4(NR_RT_SIGACTION, SIGCHLD, &ksa as *const u64 as u64, 0, 8);
                let _ = svc4(NR_RT_SIGPROCMASK, NT_SIG_SETMASK, &more as *const u64 as u64, 0, 8);
                let _ = svc3(NR_TKILL, me as u64, SIGCHLD, 0);
                if nv_pending() != chld {
                    linux_exit(75)
                }
                let t0 = mono_ns();
                let (got, _) = nv_wait(false, nv_rd, nv_short.as_ptr(), &nw_none);
                let spent = mono_ns() - t0;
                linux_exit(if got == 0 && spent >= 25_000_000 && nv_mask() == more && nv_pending() == 0
                    { 0 } else { 73 })
            }
            if mode == 4 {
                let _ = svc3(NR_TKILL, me as u64, SIGUSR1, 0);
            }
            let got = match mode {
                1 => nv_wait(true, nv_rd, core::ptr::null(), &nw_none).0,
                2 => svc6(NR_PPOLL, 0, 0, 0, &nw_none as *const u64 as u64, 8, 0),
                _ => nv_wait(false, nv_rd, core::ptr::null(), &nw_none).0,
            };
            linux_exit(if mode < 3 && got == NW_EINTR && nw_runs() == runs + 1 && nv_mask() == nw_held
                { 0 } else { 74 })
        }
        let _ = svc3(NR_CLOSE, rp[1] as u64, 0, 0);
        let mut one = [0u8; 1];
        let _ = svc3(NR_READ, rp[0] as u64, one.as_mut_ptr() as u64, 1);
        let _ = svc3(NR_CLOSE, rp[0] as u64, 0, 0);
        let settle: [i64; 2] = [0, 100_000_000];
        let _ = svc4(NR_PPOLL, 0, 0, settle.as_ptr() as u64, 0);
        let posted = if mode >= 4 { 0 } else if kid > 0 { svc3(NR_KILL, kid as u64, SIGUSR1, 0) } else { 1 };
        let ws = if kid > 0 { reap_or_kill(kid) } else { None };
        let good = posted == 0 && match (mode, ws) {
            (3, Some(w)) | (4, Some(w)) => (w & 0x7f) == SIGUSR1 as i32,
            (_, Some(w)) => w == 0,
            _ => false,
        };
        if !good && nv_n == 0 {
            nv_n = put_bytes(&mut nv_mk, 0, b"L368 mode=");
            nv_n = put_dec(&mut nv_mk, nv_n, mode as i64);
            nv_n = put_bytes(&mut nv_mk, nv_n, b" fork=");
            nv_n = put_dec(&mut nv_mk, nv_n, kid);
            nv_n = put_bytes(&mut nv_mk, nv_n, b" ws=");
            nv_n = put_dec(&mut nv_mk, nv_n, ws.map_or(-1, |w| w as i64));
            nv_n = put_bytes(&mut nv_mk, nv_n, b"\n");
        }
    }
    let _ = svc3(NR_CLOSE, nv_pipe[0] as u64, 0, 0);
    let _ = svc3(NR_CLOSE, nv_pipe[1] as u64, 0, 0);
    leg!(rep, nv_n == 0, &nv_mk[..nv_n]);

    if net {
        // L371: a socket's first poll opens its readiness file, one RPC to netd, with the note
        // the mask opened already pending. The note may end that open's wait, and the socket is
        // not at fault: the call owes EINTR, never POLLNVAL or EBADF. Two listeners, because
        // the readiness file is cached after a first poll.
        nv_n = 0;
        for (sel, port) in [(false, 0xA0u8), (true, 0xA1u8)] {
            let s = svc3(NR_SOCKET, AF_INET, SOCK_STREAM, 0);
            // sin_port = 7840 and 7841, in network order: past the other listeners'.
            let sa: [u8; 16] = [AF_INET as u8, 0, 0x1E, port, 127, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0];
            if s < 0 || svc3(NR_BIND, s as u64, sa.as_ptr() as u64, sa.len() as u64) != 0
                || svc3(NR_LISTEN, s as u64, 1, 0) != 0
            {
                nv_n = put_bytes(&mut nv_mk, 0, b"L371 setup\n");
                break;
            }
            let r0 = svc3(NR_TKILL, kf_tid as u64, SIGUSR1, 0);
            let before = nw_runs();
            let (r1, _) = nv_wait(sel, s as i32, nv_two_s.as_ptr(), &nv_open);
            let runs = nw_runs();
            let back = nv_mask();
            let _ = svc3(NR_CLOSE, s as u64, 0, 0);
            if !(r0 == 0 && r1 == NW_EINTR && runs == before + 1 && back == nw_held) && nv_n == 0 {
                nv_n = put_bytes(&mut nv_mk, 0, b"L371 sel=");
                nv_n = put_dec(&mut nv_mk, nv_n, sel as i64);
                nv_n = put_bytes(&mut nv_mk, nv_n, b" r=");
                nv_n = put_dec(&mut nv_mk, nv_n, r1);
                nv_n = put_bytes(&mut nv_mk, nv_n, b" runs=");
                nv_n = put_dec(&mut nv_mk, nv_n, (runs - before) as i64);
                nv_n = put_bytes(&mut nv_mk, nv_n, b"\n");
            }
        }
        leg!(rep, nv_n == 0, &nv_mk[..nv_n]);
    }

    // L372: a note only the call's mask holds, arriving during a sleep with no fds. The
    // caller's mask is back before the tail, so the handler runs at this return: the read
    // of the count after the svc makes no other way into the kernel. A post that came
    // too near the deadline says nothing, so the child's stamp lets the parent tell.
    nv_n = 0;
    for sel in [false, true] {
        let mut rp: [i32; 2] = [-1, -1];
        if svc3(NR_PIPE2, rp.as_mut_ptr() as u64, 0, 0) != 0 {
            nv_n = put_bytes(&mut nv_mk, 0, b"L372 pipe\n");
            break;
        }
        let kid = svc6(NR_CLONE, SIGCHLD, 0, 0, 0, 0, 0);
        if kid == 0 {
            let nv_second: [i64; 2] = [1, 0];
            let nv_hold: [u64; 2] = [&nw_held as *const u64 as u64, 8];
            let _ = svc4(NR_RT_SIGPROCMASK, NT_SIG_SETMASK, &nw_none as *const u64 as u64, 0, 8);
            let runs = nw_runs();
            let stamp = mono_ns().to_ne_bytes();
            let _ = svc3(NR_WRITE, rp[1] as u64, stamp.as_ptr() as u64, 8);
            let got = if sel {
                svc6(NR_PSELECT6, 0, 0, 0, 0, nv_second.as_ptr() as u64, nv_hold.as_ptr() as u64)
            } else {
                svc6(NR_PPOLL, 0, 0, nv_second.as_ptr() as u64, nv_hold[0], 8, 0)
            };
            let after = nw_runs();
            linux_exit(if got == 0 && after == runs + 1 && nv_mask() == nw_none { 0 } else { 76 })
        }
        let _ = svc3(NR_CLOSE, rp[1] as u64, 0, 0);
        let mut stamp = [0u8; 8];
        let _ = svc3(NR_READ, rp[0] as u64, stamp.as_mut_ptr() as u64, 8);
        let _ = svc3(NR_CLOSE, rp[0] as u64, 0, 0);
        let settle: [i64; 2] = [0, 100_000_000];
        let _ = svc4(NR_PPOLL, 0, 0, settle.as_ptr() as u64, 0);
        let posted = if kid > 0 { svc3(NR_KILL, kid as u64, SIGUSR1, 0) } else { 1 };
        let spent = mono_ns().wrapping_sub(u64::from_ne_bytes(stamp));
        let ws = if kid > 0 { reap_or_kill(kid) } else { None };
        let good = posted == 0 && (ws == Some(0) || spent > 800_000_000);
        if !good && nv_n == 0 {
            nv_n = put_bytes(&mut nv_mk, 0, b"L372 sel=");
            nv_n = put_dec(&mut nv_mk, nv_n, sel as i64);
            nv_n = put_bytes(&mut nv_mk, nv_n, b" fork=");
            nv_n = put_dec(&mut nv_mk, nv_n, kid);
            nv_n = put_bytes(&mut nv_mk, nv_n, b" ws=");
            nv_n = put_dec(&mut nv_mk, nv_n, ws.map_or(-1, |w| w as i64));
            nv_n = put_bytes(&mut nv_mk, nv_n, b"\n");
        }
    }
    leg!(rep, nv_n == 0, &nv_mk[..nv_n]);

    ksa = [SIG_DFL, 0, 0, 0];
    let _ = svc4(NR_RT_SIGACTION, SIGUSR1, &ksa as *const u64 as u64, 0, 8);
    let _ = svc4(NR_RT_SIGACTION, SIGUSR2, &ksa as *const u64 as u64, 0, 8);
    let _ = svc4(NR_RT_SIGPROCMASK, NT_SIG_SETMASK, &nw_oldmask as *const u64 as u64, 0, 8);

    // --- the verdict, which is also the write leg ---------------------------
    // Linux write(64) puts these bytes in the file; joey reads them from its
    // own territory. If the renumber were wrong the bytes would not be there,
    // so "joey sees OK" is simultaneously the pass signal and write's proof.
    if svc3(NR_WRITE, rep as u64, PASS_MARK.as_ptr() as u64, PASS_MARK.len() as u64)
        != PASS_MARK.len() as i64
    {
        // write failed: say so through the one channel left.
        linux_exit(1);
    }
    leg!(rep, svc3(NR_CLOSE, rep as u64, 0, 0) == 0, b"L15\n");

    // --- the last leg is the exit itself ------------------------------------
    // exit_group is a Tier-1 row. If 94 were NOT translated it would reach
    // native SYS_TTY_SIGNAL, this process would not die, and joey's by-pid
    // wait would never return -- so a clean reap IS the assertion.
    linux_exit(0)
}

/// The native-mode body: the discriminator, plus proof the native ABI is
/// untouched by the branch's existence.
fn run_native() -> i64 {
    // Un-translated, Linux getpid's number is unassigned to the native
    // dispatcher, which answers -ENOSYS. Seeing -ENOSYS here and a pid in
    // linux mode is what proves the phenotype -- and only the phenotype --
    // changed the answer.
    let pid = unsafe { svc3(NR_GETPID, 0, 0, 0) };
    if pid != NEG_ENOSYS {
        t_putstr("viv-pheno-probe: FAIL native getpid number not -ENOSYS\n");
        return 1;
    }
    if let Err(why) = native_note_table() {
        t_putstr("viv-pheno-probe: FAIL native note table: ");
        t_putstr(why);
        t_putstr("\n");
        return 1;
    }
    // A native Proc still has its native ABI: this call is the proof, and it
    // is also how the result gets reported at all.
    t_putstr("viv-pheno-probe: native PASS\n");
    0
}

/// ARCH 8.8.3: the third native form, a self-managing reader with rows. Only a caught
/// row's note unwinds a wait, the error reaches the reader whatever the row's restart
/// flag says, and it drains the fd and re-issues. The poll legs are one variable apart:
/// the same queued note, the same timed wait, and only its row differs.
fn native_note_table() -> Result<(), &'static str> {
    use libthyla_rs::err::Error;
    use libthyla_rs::notes::{dispose, send, Disposition, NoteTarget, Notes};
    use libthyla_rs::{t_pipe, t_poll, t_read, t_write, TPollFd, T_POLLIN};

    const NEG_EINTR: i64 = -4;
    let caught_nofd = dispose("usr1", Disposition::Caught { restart: false });
    if caught_nofd != Err(Error::InvalidArgument) {
        return Err("a caught row with nothing to take it was not refused");
    }
    if dispose("kill", Disposition::Ignore) != Err(Error::InvalidArgument) {
        return Err("a row for kill was not refused");
    }
    if dispose("nosuchnote", Disposition::Ignore) != Err(Error::InvalidArgument) {
        return Err("a row for an unknown name was not refused");
    }

    let notes = Notes::open_self().map_err(|_| "open_self")?;
    let (rd, wr) = unsafe { t_pipe() };
    if rd < 0 || wr < 0 {
        return Err("pipe");
    }
    let poll_ms = |ms: i32| -> i64 {
        let mut pf = TPollFd { fd: rd as i32, events: T_POLLIN, revents: 0 };
        unsafe { t_poll(&mut pf as *mut TPollFd, 1, ms) }
    };

    dispose("usr2", Disposition::Default).map_err(|_| "row usr2 default")?;
    send(NoteTarget::SelfProc, "usr2").map_err(|_| "post usr2")?;
    if poll_ms(50) != 0 {
        return Err("a default row's note ended a wait");
    }
    match notes.try_read() {
        Ok(Some(n)) if n.name == "usr2" => {}
        _ => return Err("a default row's note did not stay queued for the fd"),
    }

    dispose("usr1", Disposition::Caught { restart: true }).map_err(|_| "row usr1 caught")?;
    send(NoteTarget::SelfProc, "usr1").map_err(|_| "post usr1")?;
    if poll_ms(2000) != NEG_EINTR {
        return Err("a caught row's note did not end poll");
    }
    let mut one = [0u8; 1];
    if unsafe { t_read(rd, one.as_mut_ptr(), 1) } != NEG_EINTR {
        return Err("a self-managing read was restarted, or was not interrupted");
    }
    match notes.try_read() {
        Ok(Some(n)) if n.name == "usr1" => {}
        _ => return Err("the unwound note was not left on the fd"),
    }
    if unsafe { t_write(wr, b"x".as_ptr(), 1) } != 1 || unsafe { t_read(rd, one.as_mut_ptr(), 1) } != 1 {
        return Err("the re-issued read did not take the byte");
    }

    dispose("usr2", Disposition::Ignore).map_err(|_| "row usr2 ignore")?;
    send(NoteTarget::SelfProc, "usr2").map_err(|_| "post usr2 ignored")?;
    if !matches!(notes.try_read(), Ok(None)) {
        return Err("an ignored row's note reached the fd");
    }
    Ok(())
}

/// #151: the re-execed image, and its whole job is to answer one question --
/// did the close-on-exec sweep run when execve replaced the image?
///
/// It reports through fd 20, which it can only do BECAUSE that descriptor was
/// dup'd WITHOUT the flag: the mechanism under test, in the direction that must
/// not fire, is also the channel the verdict travels on.
///
/// `F_GETFD` is the probe rather than a write, and the choice matters: it
/// distinguishes GONE (EBADF) from PRESENT-BUT-CLEAR (0) exactly, whereas a
/// zero-length write can short-circuit before the descriptor is even looked at.
/// Still phenotype code -- exec does not change the phenotype, so this image
/// speaks raw Linux numbers like the one that exec'd it.
unsafe fn run_cloexec_child() -> ! {
    let dead = svc3(NR_FCNTL, 21, F_GETFD, 0);
    let live = svc3(NR_FCNTL, 22, F_GETFD, 0);

    if dead != NEG_EBADF || live != 0 {
        // Say WHICH way it went wrong: a sweep that ran on nothing and a sweep
        // that ran on everything are different bugs.
        let m: &[u8] = if dead != NEG_EBADF { b"L180\n" } else { b"L181\n" };
        let _ = svc3(NR_WRITE, 20, m.as_ptr() as u64, m.len() as u64);
        linux_exit(1)
    }
    // Silence on success is deliberate: joey reads the report from offset 0 and
    // requires "OK" there, so anything written here would displace the parent's
    // verdict and fail the leg it just passed.
    linux_exit(0)
}

/// #140: the re-execed image whose job is to read back the environment its
/// exec'er handed it -- the one thing no kernel unit test can prove, because
/// building the frame and RUNNING on it are different questions.
///
/// It reads the frame through `env::vars()`, which walks past `argv[argc]` to
/// `envp[0]` exactly as the ABI says -- the same arithmetic the runtime already
/// used to find the auxv, so a wrong frame shape would break the vDSO too.
///
/// Reports through fd 20 like the cloexec child, and for the same reason: a
/// silent wrong answer is worse than a loud one.
unsafe fn run_env_child() -> ! {
    let mut n = 0usize;
    let mut ok_a = false;
    let mut ok_b = false;
    for (i, v) in env::vars().enumerate() {
        // ORDER matters: the frame must present them as the exec'er packed
        // them, not merely contain them somewhere.
        if i == 0 && v == b"VIVENVA=alpha".as_slice() {
            ok_a = true;
        }
        if i == 1 && v == b"VIVENVB=beta".as_slice() {
            ok_b = true;
        }
        n += 1;
    }
    if n != 2 || !ok_a || !ok_b {
        // Distinguish "nothing arrived" (the pre-#140 behaviour, and the one
        // this leg exists to catch) from "something arrived, wrong" -- they are
        // different bugs and a single marker would conflate them.
        let m: &[u8] = if n == 0 { b"L185\n" } else { b"L186\n" };
        let _ = svc3(NR_WRITE, 20, m.as_ptr() as u64, m.len() as u64);
        linux_exit(1)
    }
    linux_exit(0)
}

/// #127: what a forked / exec'd child must see of its parent's signal state.
/// `as_forked` = the fork half (SIGINT still CAUGHT); false = the exec half
/// (SIGINT back to SIG_DFL). SIGPIPE must be ignored and blocked either way.
/// Reports the FIRST wrong fact through `fd` (L223-L225 fork, L226-L228 exec)
/// and returns the exit status; silent on success (joey reads "OK" at offset
/// 0 -- see run_cloexec_child).
unsafe fn sigstate_check(fd: u64, as_forked: bool) -> i64 {
    const SIG_DFL: u64 = 0;
    const SIG_IGN: u64 = 1;
    const SIGINT: u64 = 2;
    const SIGPIPE: u64 = 13;
    const SIG_BLOCK: u64 = 0;
    let mut old: [u64; 4] = [0xDEAD; 4];
    let mut oldset: u64 = 0;
    let (m1, m2, m3): (&[u8], &[u8], &[u8]) = if as_forked {
        (b"L223\n", b"L224\n", b"L225\n")
    } else {
        (b"L226\n", b"L227\n", b"L228\n")
    };
    if svc4(NR_RT_SIGACTION, SIGPIPE, 0, &mut old as *mut u64 as u64, 8) != 0
        || old[0] != SIG_IGN
    {
        let _ = svc3(NR_WRITE, fd, m1.as_ptr() as u64, m1.len() as u64);
        return 1;
    }
    old = [0xDEAD; 4];
    let want_int = if as_forked { handler_addr() } else { SIG_DFL };
    if svc4(NR_RT_SIGACTION, SIGINT, 0, &mut old as *mut u64 as u64, 8) != 0
        || old[0] != want_int
    {
        let _ = svc3(NR_WRITE, fd, m2.as_ptr() as u64, m2.len() as u64);
        return 1;
    }
    if svc4(NR_RT_SIGPROCMASK, SIG_BLOCK, 0, &mut oldset as *mut u64 as u64, 8) != 0
        || (oldset & (1u64 << (SIGPIPE - 1))) == 0
    {
        let _ = svc3(NR_WRITE, fd, m3.as_ptr() as u64, m3.len() as u64);
        return 1;
    }
    0
}

/// #127: the re-execed image of the exec half -- still phenotype code (exec
/// does not change the phenotype), reporting through fd 20 like its siblings.
unsafe fn run_sigexec_child() -> ! {
    linux_exit(sigstate_check(20, false))
}

/// L243: the image exec'd from INSIDE a signal handler. Linux carries the
/// current blocked set across execve, and inside a handler that set is
/// mask | sa_mask | sig plus whatever the handler blocked itself -- here
/// {SIGCHLD} | {SIGINT} | {SIGPIPE} | {SIGWINCH}. Reports through fd 20.
unsafe fn run_maskexec_child() -> ! {
    const SIGINT: u64 = 2;
    const SIGPIPE: u64 = 13;
    const SIGCHLD: u64 = 17;
    const SIGWINCH: u64 = 28;
    let mut m: u64 = 0;
    let want = (1u64 << (SIGINT - 1)) | (1u64 << (SIGPIPE - 1))
             | (1u64 << (SIGCHLD - 1)) | (1u64 << (SIGWINCH - 1));
    if svc4(NR_RT_SIGPROCMASK, 0, 0, &mut m as *mut u64 as u64, 8) == 0
        && (m & want) == want
    {
        linux_exit(0)
    }
    let mk = b"L243\n";
    let _ = svc3(NR_LSEEK, 20, 0, SEEK_SET);
    let _ = svc3(NR_WRITE, 20, mk.as_ptr() as u64, mk.len() as u64);
    linux_exit(1)
}

/// The BARE-SPAWN phenotype witness (VIVARIUM section 13, the /viv/bin
/// resolver-subtree-scope channel). `linux` above is CONTAINER-shaped: its
/// signal legs (L32-L36) require the spawner to hand fd 0 as a reader-less pipe
/// for the SIGPIPE self-inflict, which viv sets up and a bare joey spawn does
/// not. This mode assumes NOTHING from the spawner -- an empty handle table, so
/// /pheno-scratch really is this process's fd 0 -- and proves the ONE claim the
/// mount channel makes: a Proc spawned through an MPHENO_LINUX mount, carrying
/// NO manifest and NO spawn-arg declaration, is PHENO_LINUX.
///
/// That is the brk discriminator (translated -> -ENOSYS; native 214 is unknown
/// to the dispatcher -> -1) plus real byte movement through translated
/// openat/read (our own ELF magic) and write (the verdict). The full Linux-ABI
/// conformance chain stays in `linux`, driven by the container leg -- this
/// witness is deliberately narrow, so a failure here names a broken MECHANISM,
/// never an incidental bare-namespace ABI gap.
unsafe fn run_linux_loc() -> ! {
    let rep = svc4(NR_OPENAT, AT_FDCWD, SCRATCH_PATH.as_ptr() as u64, O_WRONLY, 0);
    // >= 0, not > 0: a bare spawn hands an empty handle table, so this first
    // open really is fd 0 (the same reasoning run_linux states).
    if rep < 0 {
        linux_exit(1);
    }

    // The discriminator. getpid is a table row and answers this Proc's pid;
    // natively 172 is unassigned and the dispatcher answers -ENOSYS. A pid
    // here <=> the mount stamped this Proc PHENO_LINUX -- the whole of the
    // claim, in one comparison. (brk, the table's explicit ENOSYS row, would
    // answer -ENOSYS either way.)
    leg!(rep, svc3(NR_GETPID, 0, 0, 0) > 0, b"L01\n");

    // Real bytes through translated openat + read: open our own image and read
    // its ELF magic. A translation that returned plausible values without
    // moving bytes passes the discriminator and fails here.
    let fd = svc4(NR_OPENAT, AT_FDCWD, SELF_PATH.as_ptr() as u64, O_RDONLY, 0);
    leg!(rep, fd >= 0, b"L03\n");
    let mut magic = [0u8; 4];
    leg!(rep, svc3(NR_READ, fd as u64, magic.as_mut_ptr() as u64, 4) == 4, b"L04\n");
    leg!(
        rep,
        magic[0] == 0x7f && magic[1] == b'E' && magic[2] == b'L' && magic[3] == b'F',
        b"L05\n"
    );
    leg!(rep, svc3(NR_CLOSE, fd as u64, 0, 0) == 0, b"L14\n");

    // The verdict, at offset 0 so it lands on the sentinel joey stamped (no
    // passing leg wrote, so the offset is still 0; the lseek is defensive).
    let _ = svc3(NR_LSEEK, rep as u64, 0, SEEK_SET);
    if svc3(NR_WRITE, rep as u64, PASS_MARK.as_ptr() as u64, PASS_MARK.len() as u64)
        != PASS_MARK.len() as i64
    {
        linux_exit(1);
    }
    linux_exit(0)
}

/// A number past the 1024 a Linux program may hold, in a block of its own.
const WIDE: u64 = 1500;

/// `wide`, spawned native: hold a file at WIDE and nowhere else, then become the Linux
/// program below. The handle table crosses an execve, so that program holds a number it
/// could not have taken itself.
fn run_wide() -> i64 {
    let dup = {
        let Ok(f) = File::open("/bin/viv-pheno-probe") else {
            t_putstr("viv-pheno-probe: wide: cannot open its own file\n");
            return 1;
        };
        unsafe { t_handle_dup_to(f.as_raw_fd() as i64, WIDE as i64, 0) }
    };
    if dup != WIDE as i64 {
        t_putstr("viv-pheno-probe: wide: a native program cannot hold the number\n");
        return 1;
    }
    let _ = unsafe { t_execve(b"/viv/probe-bin/viv-pheno-probe", b"viv-pheno-probe\0linux-wide\0", 2) };
    t_putstr("viv-pheno-probe: wide: execve returned\n");
    1
}

/// `linux-wide`: what is held stays good, no new number passes the limit, and pselect6
/// reads and writes sets as long as the table, not as long as an fd_set.
unsafe fn run_linux_wide() -> ! {
    const NEG_EMFILE: i64 = -24;
    const LAST: u64 = 1023;
    const WORD: usize = (WIDE / 64) as usize;
    const BIT: u64 = 1 << (WIDE % 64);
    const GUARD: u64 = 0x5a5a_5a5a_5a5a_5a5a;
    let rep = svc4(NR_OPENAT, AT_FDCWD, SCRATCH_PATH.as_ptr() as u64, O_WRONLY, 0);
    if rep < 0 {
        linux_exit(1);
    }
    leg!(rep, svc3(NR_GETPID, 0, 0, 0) > 0, b"W01\n");
    leg!(rep, svc3(NR_FCNTL, WIDE, F_GETFD, 0) == 0, b"W02\n");
    leg!(
        rep,
        svc3(NR_FCNTL, WIDE, F_DUPFD, LAST) == LAST as i64
            && svc3(NR_FCNTL, WIDE, F_DUPFD, LAST) == NEG_EMFILE
            && svc3(NR_FCNTL, WIDE, F_DUPFD, LAST + 1) == NEG_EINVAL
            && svc3(NR_DUP3, WIDE, LAST + 1, 0) == NEG_EBADF,
        b"W03\n"
    );

    // An open file is ready both ways, so each call counts two bits. The table has blocks up
    // to number 1535, so an absurd nfds covers the same 24 words, and the guard word after
    // them is neither read (a set bit there would be EBADF) nor cleared.
    let ts0: [i64; 2] = [0, 0];
    for nfds in [WIDE + 1, 100_000] {
        let mut rd = [0u64; WORD + 2];
        let mut wr = [0u64; WORD + 2];
        rd[WORD] = BIT;
        wr[WORD] = BIT;
        rd[WORD + 1] = GUARD;
        wr[WORD + 1] = GUARD;
        let n = svc6(NR_PSELECT6, nfds, rd.as_mut_ptr() as u64, wr.as_mut_ptr() as u64, 0,
                     ts0.as_ptr() as u64, 0);
        leg!(rep, n == 2, b"W04\n");
        leg!(rep, rd[WORD] == BIT && wr[WORD] == BIT, b"W05\n");
        leg!(rep, rd[WORD + 1] == GUARD && wr[WORD + 1] == GUARD, b"W06\n");
        leg!(rep, rd[..WORD].iter().chain(&wr[..WORD]).all(|w| *w == 0), b"W07\n");
    }
    // A number whose block was never made is a closed one, and the set stays as it was.
    let mut rd = [0u64; WORD + 2];
    rd[WORD - 2] = 1;
    leg!(
        rep,
        svc6(NR_PSELECT6, WIDE + 1, rd.as_mut_ptr() as u64, 0, 0, ts0.as_ptr() as u64, 0) == NEG_EBADF
            && rd[WORD - 2] == 1,
        b"W08\n"
    );
    leg!(rep, svc3(NR_CLOSE, WIDE, 0, 0) == 0 && svc3(NR_FCNTL, WIDE, F_GETFD, 0) == NEG_EBADF, b"W09\n");

    let m = b"WIDE\n";
    let _ = svc3(NR_LSEEK, rep as u64, 0, SEEK_SET);
    if svc3(NR_WRITE, rep as u64, m.as_ptr() as u64, m.len() as u64) != m.len() as i64 {
        linux_exit(1);
    }
    linux_exit(0)
}

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    let mode: &[u8] = env::args().nth(1).unwrap_or(&[]);
    if mode == b"linux".as_slice() {
        unsafe { run_linux(true) }
    }
    if mode == b"linux-offline".as_slice() {
        unsafe { run_linux(false) }
    }
    if mode == b"linux-loc".as_slice() {
        unsafe { run_linux_loc() }
    }
    if mode == b"wide".as_slice() {
        return run_wide();
    }
    if mode == b"linux-wide".as_slice() {
        unsafe { run_linux_wide() }
    }
    if mode == b"cloexec-child".as_slice() {
        unsafe { run_cloexec_child() }
    }
    if mode == b"env-child".as_slice() {
        unsafe { run_env_child() }
    }
    if mode == b"sigexec-child".as_slice() {
        unsafe { run_sigexec_child() }
    }
    if mode == b"maskexec-child".as_slice() {
        unsafe { run_maskexec_child() }
    }
    if mode == b"native".as_slice() {
        return run_native();
    }
    t_putstr("viv-pheno-probe: usage: viv-pheno-probe native|linux|linux-offline\n");
    2
}
