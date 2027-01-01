// libthyla-rs — Thylacine userspace runtime (Rust side).
//
// Mirror of usr/lib/libt/ on the Rust side. Provides:
//   - Syscall numbers (T_SYS_*) — kernel/include/thylacine/syscall.h.
//   - Right bits (T_RIGHT_*)    — kernel/include/thylacine/handle.h.
//   - Prot bits (T_PROT_*)      — kernel/include/thylacine/vma.h.
//   - SVC wrappers              — t_exits, t_puts, t_putstr, t_mmio_create,
//                                 t_mmio_map, t_irq_create, t_irq_wait.
//   - _start                    — global_asm; ENTRY(_start) in
//                                 usr/scripts/aarch64-userspace.ld keeps it
//                                 alive across the rlib boundary so the
//                                 binary doesn't need to redeclare it.
//   - #[panic_handler]          — says where in one line, then t_exits(1). A
//                                 binary that wants a richer handler depends
//                                 on libthyla-rs with `default-features =
//                                 false` and provides its own (Phase 5+
//                                 hook).
//
// Binaries link libthyla-rs and define `#[no_mangle] pub extern "C" fn
// rs_main() -> i64` as their entry point. _start invokes rs_main and
// tail-calls SYS_EXITS with the return value.
//
// Extracted at P4-Ic4 from usr/hello-rs/src/main.rs (where these lived
// inline at P4-Ia2) to unblock P4-Ic5 (the virtio-blk driver crate).

#![no_std]

#[cfg(all(feature = "host-test", target_os = "none"))]
compile_error!("host-test answers every syscall with ENOSYS; it is for a development machine");

// The syscall instruction. `host-test` builds a crate's tests for a development machine,
// where `svc` would be that machine's own syscall, so there every call answers ENOSYS and
// a call that cannot return stops the test.
#[cfg(not(feature = "host-test"))]
macro_rules! svc {
    () => {
        "svc #0"
    };
}
#[cfg(not(feature = "host-test"))]
macro_rules! svc_noreturn {
    () => {
        "svc #0"
    };
}
#[cfg(feature = "host-test")]
macro_rules! svc {
    () => {
        "mov x0, #-38"
    };
}
#[cfg(feature = "host-test")]
macro_rules! svc_noreturn {
    () => {
        "brk #1"
    };
}

use core::arch::asm;
#[cfg(not(feature = "host-test"))]
use core::arch::global_asm;
#[cfg(not(feature = "host-test"))]
use core::panic::PanicInfo;

// =============================================================================
// libthyla-rs uplift — typed Rust modules (U-2a..U-2-test).
// =============================================================================
//
// Per docs/UTOPIA-SHELL-DESIGN.md §15, libthyla-rs is being uplifted
// from "raw SVC wrappers + constants" into an idiomatic Rust API
// covering every Thylacine kernel surface. Each U-2X sub-chunk lands
// one module; existing callers continue to use the bare wrappers
// + T_* constants below for backwards compatibility during the
// transition.
//
// U-2a: err + handle.
// U-2b: alloc.
// U-2c-path: fs::{Path, PathBuf, Components}.
// U-2c-io: io::{Read, Write, Seek, BufRead, BufReader, Cursor, SeekFrom} + fs::File.
// U-2c-fs: fs::{OpenOptions, Metadata} + free functions (metadata, exists, is_file, is_dir).
// U-2d: process::{Command, Child, ExitStatus, Stdio, pipe}.
// U-2e: notes + poll.
// U-2f: territory + cap.
// U-2g: torpor + time + rand + thread.
// U-2h-ninep: ninep (9P2000.L server-side codec, lifted from corvus; now its
//   own crate, re-exported here, so that its tests run on the host).
// U-2h-hardware: hardware::{Mmio, Irq, Dma} (typed RAII over KObj_MMIO/IRQ/DMA).
//
// `extern crate alloc` brings the standard `alloc` crate (String,
// Vec, Box, Borrow, ToOwned) into libthyla-rs's namespace so
// internal modules (t::fs::path's PathBuf wraps String, etc.) can
// name them. Renamed to `alloc_crate` because libthyla-rs's own
// heap allocator module is `pub mod alloc`; the rename avoids
// resolution collision at every internal `alloc::` path.
//
// CONSEQUENCE FOR CONSUMERS: every binary that links libthyla-rs
// must declare a `#[global_allocator]`. The canonical choice is
// `libthyla_rs::alloc::ThylaAlloc` (one-liner; see the alloc-smoke
// header for the pattern). Sets the project-wide convention that
// every native Thylacine Rust binary opts in to ThylaAlloc unless
// it has a specific reason to differ (corvus uses a static-BSS
// allocator for its own pre-heap startup; the virtio-* drivers
// and hello-rs et al. use ThylaAlloc even when they never allocate
// -- the symbol just needs to resolve at link time).
extern crate alloc as alloc_crate;

pub mod err;
pub mod handle;
pub mod alloc;
pub mod cap;
pub mod env;
pub mod fs;
pub mod hardware;
pub mod identity;
pub mod io;
pub mod jit;
#[cfg_attr(feature = "host-test", allow(dead_code))]
pub mod last_words;
pub mod loom;
pub mod memory;
pub mod mycelium;
pub mod net;
pub use ninep;
pub mod notes;
pub mod poll;
pub mod account;
pub mod pty_interaction;
pub use pty_interaction::*;
pub mod pty_observer;
pub mod poll_worker;
pub mod service_worker;
pub mod process;
pub mod procs;
pub mod rand;
pub mod sched;
pub mod sync;
pub mod territory;
pub mod thread;
pub mod time;
pub mod torpor;
pub mod utf8;
pub mod weft;

// =============================================================================
// Syscall numbers — MUST mirror kernel/include/thylacine/syscall.h.
// =============================================================================

pub const T_SYS_EXITS: u64           = 0;
pub const T_SYS_PUTS: u64            = 1;
pub const T_SYS_MMIO_CREATE: u64     = 2;
pub const T_SYS_IRQ_CREATE: u64      = 3;
pub const T_SYS_IRQ_WAIT: u64        = 4;
pub const T_SYS_MMIO_MAP: u64        = 5;
pub const T_SYS_DMA_CREATE: u64      = 6;
pub const T_SYS_DMA_MAP: u64         = 7;
// P5-fd-* family — byte I/O surface used by corvus's Spoor server loop.
pub const T_SYS_PIPE: u64            = 8;
pub const T_SYS_READ: u64            = 9;
pub const T_SYS_WRITE: u64           = 10;
pub const T_SYS_CLOSE: u64           = 11;
pub const T_SYS_DUP: u64             = 12;
// P5-attach-syscall: a 9P attach over a byte-pipe pair (tx, rx). Backs
// t_attach_9p; the byte-mode /srv twin is T_SYS_ATTACH_9P_SRV (52).
pub const T_SYS_ATTACH_9P: u64       = 13;
// P5-spawn-wait: reap one zombie child + return its (pid, status). Backs
// t::process::Child::wait (U-2d).
pub const T_SYS_WAIT_PID: u64        = 22;
// P6-pouch-stratumd-boot 16b-alpha: combined spawn with argv pass-through.
// Subsumes all earlier SYS_SPAWN_* surfaces; backs t::process::Command::spawn
// (U-2d). Takes a single user-VA pointer to a struct TSpawnArgs (80 bytes).
pub const T_SYS_SPAWN_FULL_ARGV: u64 = 49;
// P5-corvus-syscalls (kernel side at 0db0dcf/d10d4ee). v1.0 hardening
// syscalls used by /sbin/corvus startup.
pub const T_SYS_MLOCKALL: u64        = 16;
pub const T_SYS_SET_DUMPABLE: u64    = 17;
pub const T_SYS_SET_TRACEABLE: u64   = 18;
pub const T_SYS_EXPLICIT_BZERO: u64  = 19;
pub const T_SYS_GETRANDOM: u64       = 20;
pub const T_SYS_SPAWN_FULL: u64      = 25;
// /srv mechanism — kernel-owned 9P transport. 26 (post) + 30 (connect) are
// RETIRED (stalk-3c): posting is SYS_WALK_CREATE on a /srv dir (create=post),
// connecting is SYS_OPEN on /srv/<name> (open=connect); accept + peer remain.
pub const T_SYS_SRV_ACCEPT: u64      = 27;
pub const T_SYS_SRV_PEER: u64        = 28;
// P5-poll-a: the multi-fd wait/wake primitive. Backs corvus's main loop
// (a single thread serving N /srv/corvus connections) and the future
// musl `poll(2)` shim. ABI matches Linux event values for shim triviality.
pub const T_SYS_POLL: u64            = 29;
// P5-corvus-srv-impl-b3a: spawn_full + perm_flags (atomic kernel stamp
// of PROC_FLAG_* bits on the spawned child, gated on caller console-attach).
pub const T_SYS_SPAWN_WITH_PERMS: u64 = 31;
// P5-hostowner-b-b: register / redeem a pending cap grant via the `cap`
// device (CORVUS-DESIGN.md §5.5.1). Bridges the kernel's pending grants
// to userspace until a generic t_open lands.
pub const T_SYS_CAP_GRANT: u64        = 32;
pub const T_SYS_CAP_USE: u64          = 33;

// P6-pouch-mem: anonymous-memory grow/shrink, the Tier-1 native memory
// primitive (ARCHITECTURE.md §6.5). Backs t::alloc's #[global_allocator]
// in libthyla-rs (U-2b) and every libt-equivalent userspace allocator.
pub const T_SYS_BURROW_ATTACH: u64    = 37;
pub const T_SYS_BURROW_DETACH: u64    = 38;

// P6-pouch-signals-impl (sub-chunk 13a): the note delivery primitive.
// Async-event mechanism, Plan 9-shaped, FD-first per NOVEL.md §3.1.
// Backs t::notes (U-2e). SYS_NOTIFY + SYS_NOTED are the async-handler
// opt-in path (libc-compat); at v1.0 libthyla-rs exposes the canonical
// fd-shaped path only (open self -> read records -> poll integration).
pub const T_SYS_NOTE_OPEN: u64        = 44;
pub const T_SYS_NOTIFY: u64           = 45;
pub const T_SYS_NOTED: u64            = 46;
pub const T_SYS_POSTNOTE: u64         = 47;
pub const T_SYS_POSTNOTE_TID: u64     = 138;
pub const T_SYS_NOTE_DISPOSE: u64     = 139;
// The memory account call, with `account`'s records.
pub const T_SYS_ACCOUNT: u64          = 140;
pub const T_SYS_NOTE_WAIT: u64        = 141;
pub const T_SYS_HYPHA: u64            = 142;
pub const T_SYS_WATERHOLE: u64        = 143;
pub const T_SYS_OFFER: u64            = 144;
pub const T_SYS_CLAIM: u64            = 145;
pub const T_SYS_VECTOR_IO: u64        = 146;
pub const T_SYS_SRV_PEER_CHILD: u64   = 147;
pub const T_SYS_BURROW_COMMIT: u64    = 148;  // charge and map every missing page now, all or none
pub const T_SYS_BURROW_MAP_FILE: u64  = 126;
/// SYS_BURROW_MAP_FILE: the file's own memory, which only a waterhole has.
pub const T_BURROW_MAP_SHARED: u64    = 2;
pub const T_SYS_NOTE_MASK: u64        = 48;

// P5-mount-syscall + P5-chroot-syscall + P6-16c-pivot_root: namespace
// composition syscalls. Plan 9 mount-table semantics adapted to fd-
// shaped Spoor sources. Backs t::territory (U-2f).
pub const T_SYS_MOUNT: u64            = 14;
pub const T_SYS_UNMOUNT: u64          = 15;
pub const T_SYS_CHROOT: u64           = 35;
pub const T_SYS_ATTACH_9P_SRV: u64    = 52;     // 16c: 9P attach over a byte-mode /srv conn
pub const T_SYS_PIVOT_ROOT: u64       = 53;

// P6-pouch-wait-addr (sub-chunk 8) + P6-pouch-threads (sub-chunk 9a):
// wait-on-address + kernel-level thread spawn/exit. Futex-style
// no-lost-wakeup primitive (the lock-acquire serializing event takes
// the kernel's bucket lock); thread spawn shares pgtable_root + ASID
// + handle table with the calling Proc. Backs t::torpor + t::thread
// (U-2g) and the pouch boundary-line patches.
pub const T_SYS_TORPOR_WAIT: u64      = 39;
pub const T_SYS_TORPOR_WAKE: u64      = 40;
pub const T_SYS_THREAD_SPAWN: u64     = 41;
pub const T_SYS_THREAD_EXIT: u64      = 42;
// P6-pouch-kernel-auxv: SYS_SET_TID_ADDRESS — installs the calling
// thread's "clear-child-tid" address. SYS_THREAD_EXIT stores 0 there
// + torpor_wakes UINT32_MAX (the canonical join-on-exit signal).
// Backs t::thread's join helpers + the U-2-test thread roundtrip.
pub const T_SYS_SET_TID_ADDRESS: u64  = 36;

// SYS_TORPOR_WAIT timeout sentinels (mirror kernel/torpor.c).
//   < 0 = block indefinitely
//   = 0 = probe (returns -ETIMEDOUT immediately if value still matched)
//   > 0 = block at most `timeout_us` microseconds.
// TORPOR_MAX_TIMEOUT_US caps explicit values at 1 hour.
pub const T_TORPOR_TIMEOUT_INDEFINITE: i64 = -1;
pub const T_TORPOR_MAX_TIMEOUT_US: i64     = 3600 * 1_000_000; // 1 hour

// P5-stratumd-stub-bringup-e1: walk-and-open one path component from a
// Spoor (or from the territory root via T_WALK_OPEN_FROM_ROOT sentinel).
// Multi-component paths are walked per-component by the caller.
// P6-pouch-stratumd-boot sub-chunk 16b-γ-syscalls: lseek + fstat for
// POSIX file-position semantics. Backs t::fs::File (U-2c-io) and
// t::fs::Metadata (U-2c-fs).
pub const T_SYS_WALK_OPEN: u64        = 34;
pub const T_SYS_FSTAT: u64            = 50;
pub const T_SYS_LSEEK: u64            = 51;
// #37: positioned byte I/O -- the per-Spoor cursor is neither read nor
// advanced, so concurrent positioned ops on one fd share no mutable state
// (the POSIX pread/pwrite contract).
pub const T_SYS_PREAD: u64            = 85;
pub const T_SYS_PWRITE: u64           = 86;
pub const T_SYS_YIELD: u64            = 87;
// I-42 / CL-7k -- the JIT capability (docs/JIT-ON-WX-DESIGN.md).
pub const T_SYS_JIT_CREATE: u64       = 101;    // (length, out_va) -> 0; CAP_JIT-gated
pub const T_SYS_JIT_DESTROY: u64      = 102;    // (writer_va) -> 0
pub const T_SYS_ICACHE_SYNC: u64      = 103;    // (vaddr, length) -> 0
pub const T_SYS_JIT_CREATE_SEALED: u64 = 127;   // (src_va, length, out_va) -> 0; CAP_JIT-gated
pub const T_SYS_ICACHE_SYNC_SPACE: u64 = 128;   // () -> 0; the space's other CPUs take a CSE
pub const T_SYS_STAT: u64             = 88;
// PTY-1a (PTY-DESIGN.md section 4): POSIX sessions + process groups. EPERM
// contours arrive as -13 (EACCES -- the kernel errno.h -1-alias rule);
// no-such-process is -3 (ESRCH).
pub const T_SYS_SETSID: u64           = 89;
pub const T_SYS_SETPGID: u64          = 90;
pub const T_SYS_GETPGID: u64          = 91;
pub const T_SYS_GETSID: u64           = 92;
// PTY-1c: pts registry ops (ptyfs the server is the only legal caller).
pub const T_SYS_PTY_REGISTER: u64     = 93;
pub const T_PTY_REG_MINT: u64         = 0;
pub const T_PTY_REG_SLAVE: u64        = 1;
pub const T_PTY_REG_FREE: u64         = 2;
// PTY-1d: the tty signal seam + the kernel controlling-terminal syscalls.
pub const T_SYS_TTY_SIGNAL: u64       = 94;
pub const T_SYS_TTY_ACQUIRE: u64      = 95;
pub const T_SYS_TTY_SET_FG: u64       = 96;
pub const T_SYS_TTY_GET_FG: u64       = 97;
// PTY-1f: the shell's fg/bg resume of a job-stopped pgrp (gated like SET_FG).
pub const T_SYS_TTY_CONT: u64         = 98;
pub const T_TTY_SIG_INT: u64          = 1;
pub const T_TTY_SIG_QUIT: u64         = 2;
pub const T_TTY_SIG_TSTP: u64         = 3;   // live since PTY-1f (default job STOP)
pub const T_TTY_SIG_WINCH: u64        = 4;
pub const T_TTY_SIG_HUP: u64          = 5;
// FS-mutation foundation (IDENTITY-DESIGN.md section 9.2): create-then-open,
// durability barrier, directory enumeration.
pub const T_SYS_WALK_CREATE: u64      = 54;
pub const T_SYS_FSYNC: u64            = 55;
pub const T_SYS_READDIR: u64          = 56;
// FS-gamma (IDENTITY-DESIGN.md section 9.3): atomic rename/move + remove.
pub const T_SYS_RENAME: u64           = 57;
pub const T_SYS_UNLINK: u64           = 58;
// #50 (VIVARIUM.md section 6.24): path-based open-or-create -- the ARCH
// section 11.2 create(name, mode, perm) row, minted. One syscall replaces the
// userspace split + parent-T_OPATH + WALK_CREATE dance (and its cwd
// handling): the kernel joins the cwd exactly as SYS_OPEN, stalks the parent,
// and composes create-else-open bounded (T_OEXCL / DMDIR are the exclusive
// arms, server-atomic).
pub const T_SYS_OPEN_CREATE: u64      = 109;
pub const T_SYS_DMA_SEGMENTS: u64     = 112;   // WEAVE-SKEIN: a KObj_DMA's backing segment list (110/111 are Imperium)
// IM-1 (IMPERIUM-DESIGN.md 11.3): the trusted EPISODE's control ops --
// callable only by the trusted login authority (corvus). ARM declares the
// caller an episode consumer (a serial BREAK then opens an episode: input
// discarded, RAW forced, the non-attached world frozen, the `sak` note
// posted); END closes the open episode. 0 / -1.
pub const T_SYS_CONSOLE_EPISODE: u64  = 110;
pub const T_CONSOLE_EPISODE_ARM: u64  = 1;
pub const T_CONSOLE_EPISODE_END: u64  = 2;
// A-2a (IDENTITY-DESIGN.md section 9.5): chmod/chown via Tsetattr.
pub const T_SYS_WSTAT: u64            = 59;
pub const T_SYS_EXIT_GROUP: u64       = 60;
pub const T_SYS_CAP_GRANT_CLEARANCE: u64 = 61;  // A-4a clearance grant-side bridge
// A-5a: attach the kernel UART console Dev (/dev/cons) as an fd. Gated on the
// caller being console-ATTACHED -- the boot anchor (joey) and, post-SAK, the
// trusted login authority (corvus; IM-3 reads the imperium key and writes the
// provincia through it). -1 otherwise.
pub const T_SYS_CONSOLE_OPEN: u64     = 64;
// IM-2 (IMPERIUM-DESIGN.md 11.4): the clearance grant with a flags word (the
// 40-byte /cap/grant form). flags 0 = a plain clearance grant;
// T_CAP_GRANT_FLAG_PROPAGATING = the redeemed caps FLOW to the legate root's
// rfork descendants (bounded to DAC_OVERRIDE|CHOWN|KILL|POST_SERVICE|POWER
// by the kernel).
pub const T_SYS_CAP_GRANT_IMPERIUM: u64 = 111;
pub const T_CAP_GRANT_FLAG_PROPAGATING: u64 = 1 << 0;
pub const T_SYS_OPEN: u64             = 65;     // A-5b-0/stalk-1 multi-component open
// Loom -- the io_uring-inverted 9P ring transport (docs/LOOM.md). Backs the
// native t::loom::Ring API (Loom-6d). SETUP maps the SQ/CQ Burrow + reports
// geometry; REGISTER installs fixed handles / pins buffers; ENTER submits +
// reaps.
pub const T_SYS_LOOM_SETUP: u64       = 66;
pub const T_SYS_LOOM_REGISTER: u64    = 67;
pub const T_SYS_LOOM_ENTER: u64       = 68;
pub const T_SYS_CHDIR: u64            = 69;     // LS-4 per-Proc cwd: set dot
pub const T_SYS_GETCWD: u64           = 70;     // LS-4 per-Proc cwd: read dot
pub const T_SYS_FD2PATH: u64          = 71;     // #66 fd -> namespace name (Plan 9 fd2path)
pub const T_SYS_GETPID: u64           = 72;     // LS-K identity: pid
pub const T_SYS_GETUID: u64           = 73;     // LS-K identity: principal_id
pub const T_SYS_GETGID: u64           = 74;     // LS-K identity: primary_gid
pub const T_SYS_CLOCK_GETTIME: u64    = 75;     // LS-K clock: realtime/monotonic
pub const T_SYS_PCI_CLAIM: u64        = 76;     // pci-1c: claim a VirtIO-PCI function
pub const T_SYS_PCI_MAP_BAR: u64      = 77;     // pci-1c: map a KObj_PCI BAR
pub const T_SYS_PCI_IRQ_CREATE: u64 = 115;
pub const T_SYS_PCI_IRQ_ARM: u64 = 116;
pub const T_SYS_PCI_IRQ_WAIT: u64 = 117;
pub const T_SYS_PCI_IRQ_COMPLETE: u64 = 118;
pub const T_SYS_PCI_IRQ_DISABLE: u64 = 119;
pub const T_SYS_PCI_IRQ_INFO: u64 = 120;
pub const T_SYS_TRUSTED_SEAT: u64 = 121;
pub const T_SYS_SEAT_IMPORT: u64 = 122;
pub const T_SYS_SET_NONBLOCK: u64 = 123;
/// Set whether calls on a file wait. It is the open file's, so every handle to it
/// shares it, except on an end of a hypha, where it is this handle's alone. EAGAIN means
/// retry after readiness; a successful write can be short, though never on a hypha. No
/// authority is added.
pub unsafe fn t_set_nonblock(fd: i64, on: bool) -> i64 {
    let mut result = fd;
    asm!(svc!(), inlateout("x0") result, in("x1") on as u64,
         in("x8") T_SYS_SET_NONBLOCK, options(nostack));
    result
}

pub const T_SYS_PCI_MAP_WINDOW: u64   = 113;
pub const T_SYS_PCI_WINDOWS: u64      = 114;
pub const T_SYS_PCI_INFO: u64         = 78;     // pci-1c: read KObj_PCI topology
pub const T_SYS_CLOCK_SETTIME: u64    = 79;     // net-7a: step CLOCK_REALTIME (CAP_HOSTOWNER)
pub const T_SYS_FD_DEVCLASS: u64      = 80;     // H-1: fd -> Dev class char ('c' = console)
pub const T_SYS_WEFT_SHARE: u64       = 81;     // Weft-6a-2: register a per-flow ring -> share_id
pub const T_SYS_WEFT_MAP: u64         = 82;     // Weft-6a-2: map a /net data fd's ring -> ring_va
pub const T_SYS_DMA_CREATE_WEAVE: u64 = 99;     // G-2: mint a share-admissible DMA weave
pub const T_SYS_WEFT_UNSHARE: u64     = 100;    // G-2: disarm an un-claimed share (retire/GC)
pub const T_SYS_DMA_CREATE_GPU_BO: u64 = 106;   // Warp-2: mint a share-admissible GPU BO
pub const T_SYS_BURROW_FROM_HOSTMEM: u64 = 107; // Warp-6 V-2: map a PCI hostmem BAR subrange -> client VA
pub const T_SYS_HOSTMEM_REFCOUNT: u64 = 108;    // Warp-6 V-3b-1c-2b F2: read a hostmem burrow's total ref count (handle+mapping)
// SYS_BURROW_FROM_HOSTMEM cache_policy -- mirrors the kernel enum t_cache_policy
// (kernel/include/thylacine/syscall.h); ABI-pinned. The host DICTATES the
// attribute (map_blob returns it as map_info); the guest must pass the MATCHING
// T_CACHE_* -- GPU-DESIGN 6.2 "honored exactly". A guest attribute that disagrees
// with the host's (e.g. guest NC vs host WB) is the ARM64 mismatched-alias hazard
// and loses coherency; do NOT guess. On KVM the host maps a HOST3D ring CACHED,
// so the guest ring is CACHED too.
pub const T_CACHE_CACHED: u64   = 0; // Normal Write-Back (host-coherent)
pub const T_CACHE_WC: u64       = 1; // Normal Non-Cacheable (write-combining)
pub const T_CACHE_UNCACHED: u64 = 2; // Normal Non-Cacheable (host non-coherent)
pub const T_SYS_EXECVE: u64           = 104;    // LINEAGE L-2: replace this Proc's image in place
pub const T_SYS_RFORK: u64            = 105;    // LINEAGE L-3b: fork sharing the address space
// SYS_RFORK flags (kernel/include/thylacine/proc.h). SYS_RFORK serves RFPROC
// (a copy-on-write fork, L-5) and RFPROC|RFMEM and refuses every other word.
pub const T_RFPROC: u64               = 0x0001;
pub const T_RFMEM: u64                = 0x0002;
// Overcommit memory model (#321): reserve cheaply, commit on first touch,
// release via decommit. SYS_BURROW_ATTACH (37) stays the eager path for
// kernel-internal copy-target callers; the native heap reserves lazily.
pub const T_SYS_BURROW_ATTACH_LAZY: u64 = 83;   // reserve demand-zero VA, no pages until touched
pub const T_SYS_BURROW_DECOMMIT: u64    = 84;   // drop resident pages (madvise DONTNEED analog)
// B-1a: the permission ceiling (ARCH 6.5; scripture 96f24314). A reservation
// minted at a prot under an RW ceiling, and the one permission mutation.
pub const T_SYS_BURROW_RESERVE: u64     = 124;  // (length, prot, align_log2) -> vaddr / -errno
pub const T_SYS_BURROW_PROTECT: u64     = 125;  // (vaddr, length, prot, flags) -> 0 / -errno
// The prot word of both (kernel BURROW_PROT_*; the values are Linux's PROT_*).
// There is no EXEC: it is never a target, and naming it here would only
// invite a call the kernel refuses with EACCES.
pub const T_BURROW_PROT_NONE: u64       = 0;
pub const T_BURROW_PROT_READ: u64       = 1;
pub const T_BURROW_PROT_WRITE: u64      = 2;
// SYS_BURROW_PROTECT flags: SEAL lowers the ceiling to the new prot for good.
pub const T_BURROW_PROTECT_SEAL: u64    = 1;
// SYS_CLOCK_GETTIME clock ids (match Linux clockid_t).
pub const T_CLOCK_REALTIME: u64       = 0;
pub const T_CLOCK_MONOTONIC: u64      = 1;
// SYS_UNLINK flags: rmdir an empty directory vs unlink a non-directory.
// Mirrors the kernel's SYS_UNLINK_REMOVEDIR / wire P9_UNLINK_AT_REMOVEDIR.
pub const T_UNLINK_REMOVEDIR: u32     = 0x200;

// SYS_WSTAT valid-mask bits (A-2a). Mirror the kernel T_WSTAT_* / wire
// P9_SETATTR_* bits. chmod sets T_WSTAT_MODE; chown sets T_WSTAT_UID|GID.
// A time bit alone sets that time to the file server's clock; with its _SET
// bit as well, to the value x6 points at (G12). A _SET bit alone is EINVAL.
pub const T_WSTAT_MODE: u32           = 0x1;
pub const T_WSTAT_UID: u32            = 0x2;
pub const T_WSTAT_GID: u32            = 0x4;
pub const T_WSTAT_SIZE: u32           = 0x8;
pub const T_WSTAT_ATIME: u32          = 0x10;
pub const T_WSTAT_MTIME: u32          = 0x20;
pub const T_WSTAT_ATIME_SET: u32      = 0x80;
pub const T_WSTAT_MTIME_SET: u32      = 0x100;
pub const T_WSTAT_MODE_MASK: u32      = 0o777;

// SYS_WALK_OPEN omode bits — must mirror SYS_WALK_OPEN_OMODE_VALID in
// kernel/include/thylacine/syscall.h. Plan 9 OREAD/OWRITE/ORDWR/OEXEC
// in the low two bits; OTRUNC (truncate-on-open for write-shaped opens)
// in bit 4. Bits outside SYS_WALK_OPEN_OMODE_VALID are rejected by the kernel.
pub const T_OREAD: u32                = 0;
pub const T_OWRITE: u32               = 1;
pub const T_ORDWR: u32                = 2;
pub const T_OEXEC: u32                = 3;
pub const T_OTRUNC: u32               = 0x10;
/// The git 6.27 append bit: dev9p forwards it to the 9P Tlopen as O_APPEND and
/// Stratum positions each write at EOF server-side (the kernel has no append mode).
pub const T_OAPPEND: u32              = 0x40;
// DISTRO D-1: do not expand a symlink FINAL component. What that yields depends
// on the rest of the omode, which is why it is a flag and not an access mode:
// with T_OPATH the returned handle IS the link (the v1.0 lstat spelling --
// fstat it for the link's own record); without it the open answers T_E_LOOP,
// Linux O_NOFOLLOW. Non-final components expand regardless -- the flag scopes to
// the quarry. A trailing '/' OVERRIDES it (POSIX 4.13: the path asserts a
// directory, so the link must be followed to check).
pub const T_ONOFOLLOW: u32            = 0x20;
// FS-delta (IDENTITY-DESIGN.md §9.4): walk-without-open (Linux O_PATH / Plan 9
// walk). SYS_WALK_OPEN with T_OPATH returns a NON-OPENED, walkable KObj_Spoor --
// the valid base for creating/walking/renaming/unlinking children + a valid
// SYS_CHROOT target (a normally-opened handle is not: 9P forbids Twalk from an
// opened fid). Access bits are ignored when set.
pub const T_OPATH: u32                = 0x80;
// #50 (VIVARIUM.md section 6.24): EXCLUSIVE create, meaningful ONLY to
// SYS_OPEN_CREATE (create-first, once; an existing leaf answers EEXIST --
// atomic at the server, the lockfile primitive). The other omode-taking
// syscalls reject the bit. Mirrors SYS_WALK_OPEN_OEXCL.
pub const T_OEXCL: u32                = 0x1000;
// A caught note may interrupt this open's wait for a peer. SYS_OPEN only; every
// other open refuses the bit. Mirrors SYS_WALK_OPEN_OINTR.
pub const T_OINTR: u32                = 0x2000;

// SYS_WALK_CREATE perm: low 9 bits = POSIX mode; DMDIR selects a directory.
// Must mirror SYS_WALK_CREATE_PERM_VALID / SYS_WALK_CREATE_DMDIR in the kernel.
pub const T_WALK_CREATE_DMDIR: u32    = 0x8000_0000;
// DMSRVBYTE (stalk-3b/3c; STALK-DESIGN.md §5.3 / D6): on a SYS_WALK_CREATE
// against a /srv directory, this perm bit posts the new service in BYTE mode;
// its absence posts 9P mode. Mirrors SYS_WALK_CREATE_DMSRVBYTE in the kernel.
pub const T_WALK_CREATE_DMSRVBYTE: u32 = 0x0200_0000;
// DMSRVBULK (CF-3 B; CONCURRENT-FS.md): on a /srv service post, selects the
// BULK ring class -- connections carry 128 KiB-frame rings and a
// kernel-attached mount negotiates a 128 KiB msize. Mirrors
// SYS_WALK_CREATE_DMSRVBULK in the kernel. No native poster uses it yet
// (netd's /net stays default-class); stratumd posts it via the pouch
// SO_SNDBUF mapping.
pub const T_WALK_CREATE_DMSRVBULK: u32 = 0x0100_0000;
// DMSRVCAPE (IDENTITY-DESIGN 3.2): on a BYTE-mode /srv service post, capes
// every attach over the service -- what T_ATTACH_9P_CAPE does to a pipe
// attach, and the only way a /srv attach is caped. Refused without DMSRVBYTE.
// Mirrors SYS_WALK_CREATE_DMSRVCAPE in the kernel.
pub const T_WALK_CREATE_DMSRVCAPE: u32 = 0x0080_0000;
// DMSRVREMOTE (HAUL-DESIGN 4.8): on a /srv service post in either mode, every
// attach over the service is declared remote -- what T_ATTACH_9P_REMOTE does
// to a pipe attach -- and /proc/<pid>/ns marks each mount from it ` remote`.
// It grants nothing: the resolver reads it only to narrow, containing a link
// the session serves beneath its mount (DISTRO 4.6). Mirrors
// SYS_WALK_CREATE_DMSRVREMOTE in the kernel.
pub const T_WALK_CREATE_DMSRVREMOTE: u32 = 0x0040_0000;

// SYS_WALK_OPEN sentinel for "walk from the calling Proc's territory
// root spoor" (P5-stratumd-stub-bringup-e2). Passed as spoor_fd when
// no source Spoor is held; the kernel substitutes the Territory's
// root_spoor.
pub const T_WALK_OPEN_FROM_ROOT: i64  = -1;

// For t_unlink, t_rename (either side) and t_walk_create in place of the
// directory: the name beside it is a whole path, absolute or relative to the
// current directory (SYS_NAME_IS_PATH; IDENTITY-DESIGN.md 9.3.1).
// t_walk_create is then mkdir: omode 0, perm with T_WALK_CREATE_DMDIR, and it
// answers 0 instead of a handle.
pub const T_NAME_IS_PATH: i64         = -2;

// Maximum single-component name length for SYS_WALK_OPEN. Multi-
// component paths split at '/' and call SYS_WALK_OPEN per component.
pub const T_WALK_OPEN_NAME_MAX: usize = 255;

// SYS_LSEEK whence values — must mirror kernel/include/thylacine/syscall.h.
pub const T_SEEK_SET: u32             = 0;
pub const T_SEEK_CUR: u32             = 1;
pub const T_SEEK_END: u32             = 2;

// POSIX-shaped mode bits returned in struct t_stat.mode — must mirror
// kernel/include/thylacine/syscall.h. Subset that v1.0 Devs populate
// (regular file / directory / character device / symlink). T_S_IFMT is
// the mask for extracting the type.
pub const T_S_IFMT:  u32              = 0o170000;
pub const T_S_IFREG: u32              = 0o100000;
pub const T_S_IFDIR: u32              = 0o040000;
pub const T_S_IFCHR: u32              = 0o020000;
// DISTRO D-1. Only ever observed through a NON-EXPANDING stat -- an ordinary
// stat of a link reports the TARGET's type, so a caller that sees this asked
// not to follow (T_ONOFOLLOW + T_OPATH, then fstat).
pub const T_S_IFLNK: u32              = 0o120000;
pub const T_S_IFSOCK: u32             = 0o140000;

// SYS_SPAWN_FULL_ARGV bounds — must mirror SYS_SPAWN_ARGV_MAX +
// SYS_SPAWN_ARGV_DATA_MAX in kernel/include/thylacine/syscall.h.
pub const T_SYS_SPAWN_ARGV_MAX: usize        = 512;
pub const T_SYS_SPAWN_ARGV_DATA_MAX: usize   = 65536;
// Mirror SYS_SPAWN_ENV_DATA_MAX: the T_SPAWN_EXT_ENV tail's records, in bytes.
pub const T_SYS_SPAWN_ENV_DATA_MAX: usize    = 32768;

// Maximum binary name length (mirror SYS_SPAWN_NAME_MAX).
pub const T_SPAWN_NAME_MAX: usize    = 256;

// Maximum inherited-fd count (mirror SYS_SPAWN_MAX_FDS).
pub const T_SPAWN_MAX_FDS: usize     = 16;

// (T_CAP_* constants are defined earlier in this file alongside the
// other rights/caps mirrors; not re-declared here.)

// SYS_SPAWN_FULL_ARGV argument record (80 bytes; ABI-pinned per
// kernel/include/thylacine/syscall.h + libt mirror). #[repr(C)] so the
// kernel reads our struct byte-for-byte. A-1a appended the identity block
// (56 -> 80); leave identity_flags == 0 to spawn an INHERIT child (setting
// T_SPAWN_IDENTITY_SET requires the caller to hold CAP_SET_IDENTITY).
#[repr(C)]
pub struct TSpawnArgs {
    pub name_va:        u64, // 0
    pub argv_data_va:   u64, // 8
    pub fd_list_va:     u64, // 16
    pub name_len:       u32, // 24
    pub argv_data_len:  u32, // 28
    pub argc:           u32, // 32
    pub fd_count:       u32, // 36
    pub perm_flags:     u32, // 40
    pub ext_flags:      u32, // 44 — SPAWN_EXT_* tails after the record; 0 = none
    pub cap_mask:       u64, // 48
    pub principal_id:   u32, // 56 — A-1a (honored iff identity_flags & SET)
    pub primary_gid:    u32, // 60 — A-1a
    pub supp_gids_va:   u64, // 64 — A-1a (user-VA of supp_gid_count u32s)
    pub supp_gid_count: u32, // 72 — A-1a (0..15)
    pub identity_flags: u32, // 76 — A-1a (T_SPAWN_IDENTITY_SET)
    // Menagerie step 5 (append-only, 80 -> 96): the hardware-allowance grant.
    // Leave allowance_flags == 0 to inherit the parent's allowance (broad).
    pub allowance_va:    u64, // 80 — user-VA of a TAllowanceDesc
    pub allowance_flags: u32, // 88 — T_SPAWN_ALLOWANCE_SET
    pub page_budget:     u32, // 92 — CL-5: anon page budget; 0 == inherit
    // VIVARIUM V-1b: the phenotype declaration (docs/VIVARIUM.md section 12.1
    // rule 1). 0 — what every existing caller writes — means "inherit". Set
    // T_SPAWN_PHENO_LINUX to spawn a child whose syscall numbers are decoded
    // as Linux aarch64. Ungated (I-43: a phenotype confers ABI shape, never
    // authority). Authored at offset 92 (the same `_pad_allow` slot CL-5 took)
    // and moved to 96 by the aux-2 merge, which grew the struct 96 -> 104
    // rather than drop either feature.
    pub pheno_flags:     u32, // 96 — T_SPAWN_PHENO_*
    // The birth hold (DEBUG-FS-DESIGN 5f): T_SPAWN_DEBUG_HELD asks for the child
    // to be held before its first instruction; 0 — what every existing caller
    // writes — is "not held". It claimed the last forward-compat slot, so the
    // next field grows the struct and every mirror of it.
    pub debug_flags:     u32, // 100 — T_SPAWN_DEBUG_*
}
// Compile-time pin matching kernel's _Static_assert(sizeof(...) == 104).
// It pins this mirror to a LITERAL, not to the kernel -- if the kernel grows
// again and this number is not updated, this assert still passes and the
// struct underruns at runtime (#100). The kernel header is the source of truth.
const _: () = assert!(core::mem::size_of::<TSpawnArgs>() == 104);
const _: () = assert!(core::mem::offset_of!(TSpawnArgs, allowance_va) == 80);
const _: () = assert!(core::mem::offset_of!(TSpawnArgs, allowance_flags) == 88);
// The three tail fields are pinned INDIVIDUALLY because the aux-2 merge is
// exactly the event they exist to catch: CL-5 and V-1b each authored a field
// into the same slot at 92 on separate branches, so the size assert alone
// (which both sides would have satisfied at 96) could not tell them apart.
// Adding a field here without moving these numbers is what the merge proved is
// a live mistake, not a theoretical one -- this pin caught it once already.
const _: () = assert!(core::mem::offset_of!(TSpawnArgs, page_budget) == 92);
const _: () = assert!(core::mem::offset_of!(TSpawnArgs, pheno_flags) == 96);
const _: () = assert!(core::mem::offset_of!(TSpawnArgs, debug_flags) == 100);

// The birth hold (mirror SPAWN_DEBUG_* in the kernel header): the spawn returns
// once the child has loaded its image and parked before its first instruction;
// a debugger's `stop` takes the hold over, `start` / `detach` release it, and a
// held child whose spawner exits first is killed. Ungated.
pub const T_SPAWN_DEBUG_HELD: u32 = 1 << 0;

// SYS_SPAWN_FULL_ARGV ext_flags (mirror SPAWN_EXT_* in the kernel header): each
// bit says a tail follows the 104-byte record, in bit order. T_SPAWN_EXT_CWD's
// tail is a TSpawnExtCwd naming the cwd the child is born with, resolved by the
// spawner as chdir resolves one (STALK-DESIGN 4.3).
pub const T_SPAWN_EXT_CWD: u32 = 1 << 0;
// T_SPAWN_EXT_THREADS: a TSpawnExtThreads sets the child's thread budget (ARCH
// 7.3.5), after the cwd tail when both are set.
pub const T_SPAWN_EXT_THREADS: u32 = 1 << 1;
// T_SPAWN_EXT_ENV: a TSpawnExtEnv names the child's whole environment as
// NUL-terminated "NAME=VALUE" records (ARCH 9.7), after the cwd and thread tails
// whose bits are set.
pub const T_SPAWN_EXT_ENV: u32 = 1 << 2;
// T_SPAWN_EXT_ACCOUNT: a TSpawnExtAccount names the memory account the child is born
// under, by a control handle of the spawner's, after every lower tail whose bit is set.
pub const T_SPAWN_EXT_ACCOUNT: u32 = 1 << 3;
// T_SPAWN_EXT_ROOT: a TSpawnExtRoot names the child's root, a directory the spawner holds
// open for reading, or none, after every lower tail whose bit is set. Not with
// T_SPAWN_EXT_CWD: the child starts at its own "/".
pub const T_SPAWN_EXT_ROOT: u32 = 1 << 4;
// T_SPAWN_EXT_JOB: a TSpawnExtJob names the child's process group, and whether that group
// takes a terminal, after every lower tail whose bit is set.
pub const T_SPAWN_EXT_JOB: u32 = 1 << 5;
// Every bit the kernel knows (mirror SPAWN_EXT_FLAGS_ALL); a bit outside it is
// refused with -1. tools/check-spawn-args-mirrors.py holds the members and this
// mask to the kernel's.
pub const T_SPAWN_EXT_FLAGS_ALL: u32 = T_SPAWN_EXT_CWD | T_SPAWN_EXT_THREADS | T_SPAWN_EXT_ENV | T_SPAWN_EXT_ACCOUNT | T_SPAWN_EXT_ROOT | T_SPAWN_EXT_JOB;
// No root: the child finds nothing by path, and no file can become code in it or in what
// descends from it.
pub const T_SPAWN_ROOT_NONE: u32 = 1 << 0;
// A root, and confined as a child without one is. It is given no other directory: from one on
// the same device it could cross mounts that its own root does not lead to.
pub const T_SPAWN_ROOT_CONFINED: u32 = 1 << 1;
// TSpawnExtJob.job_flags. MINT_IF_GONE: when the group to join has no live member left, the
// child leads a new one instead of the spawn failing. FOREGROUND: the child's group becomes
// the foreground group of the terminal tty_fd names.
pub const T_SPAWN_JOB_MINT_IF_GONE: u32 = 1 << 0;
pub const T_SPAWN_JOB_FOREGROUND: u32 = 1 << 1;

/// The T_SPAWN_EXT_CWD tail, directly after the record (mirror
/// `struct sys_spawn_ext_cwd`; tools/check-spawn-args-mirrors.py compares them).
#[repr(C)]
pub struct TSpawnExtCwd {
    pub cwd_va:    u64, // 0 — the path (no NUL required)
    pub cwd_len:   u32, // 8 — 1..1024
    pub cwd_flags: u32, // 12 — must be 0
}
const _: () = assert!(core::mem::size_of::<TSpawnExtCwd>() == 16);
const _: () = assert!(core::mem::offset_of!(TSpawnExtCwd, cwd_len) == 8);
const _: () = assert!(core::mem::offset_of!(TSpawnExtCwd, cwd_flags) == 12);

/// The T_SPAWN_EXT_THREADS tail (mirror `struct sys_spawn_ext_threads`;
/// tools/check-spawn-args-mirrors.py compares them).
#[repr(C)]
pub struct TSpawnExtThreads {
    pub thread_budget: u32, // 0 — 1..the hard max; 0 is EINVAL
    pub threads_flags: u32, // 4 — must be 0
}
const _: () = assert!(core::mem::size_of::<TSpawnExtThreads>() == 8);
const _: () = assert!(core::mem::offset_of!(TSpawnExtThreads, threads_flags) == 4);

/// The T_SPAWN_EXT_ENV tail (mirror `struct sys_spawn_ext_env`;
/// tools/check-spawn-args-mirrors.py compares them).
#[repr(C)]
pub struct TSpawnExtEnv {
    pub env_va:    u64, // 0 — the records; may be 0 when env_len is 0
    pub env_len:   u32, // 8 — 0..T_SYS_SPAWN_ENV_DATA_MAX incl. the NULs
    pub env_flags: u32, // 12 — must be 0
}
const _: () = assert!(core::mem::size_of::<TSpawnExtEnv>() == 16);
const _: () = assert!(core::mem::offset_of!(TSpawnExtEnv, env_len) == 8);
const _: () = assert!(core::mem::offset_of!(TSpawnExtEnv, env_flags) == 12);

/// The T_SPAWN_EXT_ACCOUNT tail (mirror `struct sys_spawn_ext_account`;
/// tools/check-spawn-args-mirrors.py compares them).
#[repr(C)]
pub struct TSpawnExtAccount {
    pub account_h:     u32, // 0 — the spawner's control handle
    pub account_flags: u32, // 4 — must be 0
    pub incarnation:   u64, // 8 — the account's
}
const _: () = assert!(core::mem::size_of::<TSpawnExtAccount>() == 16);
const _: () = assert!(core::mem::offset_of!(TSpawnExtAccount, account_flags) == 4);
const _: () = assert!(core::mem::offset_of!(TSpawnExtAccount, incarnation) == 8);

/// The T_SPAWN_EXT_ROOT tail (mirror `struct sys_spawn_ext_root`;
/// tools/check-spawn-args-mirrors.py compares the two).
#[repr(C)]
pub struct TSpawnExtRoot {
    pub root_fd: u32,       // 0 with T_SPAWN_ROOT_NONE
    pub root_flags: u32,    // T_SPAWN_ROOT_NONE, T_SPAWN_ROOT_CONFINED or 0
}
const _: () = assert!(core::mem::size_of::<TSpawnExtRoot>() == 8);
const _: () = assert!(core::mem::offset_of!(TSpawnExtRoot, root_flags) == 4);

/// The T_SPAWN_EXT_JOB tail (mirror `struct sys_spawn_ext_job`;
/// tools/check-spawn-args-mirrors.py compares the two).
#[repr(C)]
pub struct TSpawnExtJob {
    pub pgid: u32,          // 0: a new group; else the group to join
    pub job_flags: u32,     // T_SPAWN_JOB_*
    pub tty_fd: u32,        // 0 without T_SPAWN_JOB_FOREGROUND
    pub job_reserved: u32,  // must be 0
}
const _: () = assert!(core::mem::size_of::<TSpawnExtJob>() == 16);
const _: () = assert!(core::mem::offset_of!(TSpawnExtJob, job_flags) == 4);
const _: () = assert!(core::mem::offset_of!(TSpawnExtJob, tty_fd) == 8);
const _: () = assert!(core::mem::offset_of!(TSpawnExtJob, job_reserved) == 12);

// VIVARIUM V-1b: pheno_flags bits (mirror SPAWN_PHENO_* in the kernel header).
pub const T_SPAWN_PHENO_LINUX: u32 = 1 << 0;

// A-1a: identity_flags bits (mirror SPAWN_IDENTITY_* in the kernel header).
pub const T_SPAWN_IDENTITY_SET: u32 = 1 << 0;

// Menagerie step 5: allowance_flags bits (mirror SPAWN_ALLOWANCE_* in the
// kernel header) + the hardware-allowance descriptor (mirror struct
// t_allowance_desc). A warden fills a TAllowanceDesc, points allowance_va at
// it, and sets allowance_flags |= T_SPAWN_ALLOWANCE_SET; the kernel gates the
// conferred set as a narrowing of the caller's own allowance and confers it on
// the child before EL0. ALLOWANCE_MMIO_MAX / ALLOWANCE_IRQ_MAX are both 8.
pub const T_SPAWN_ALLOWANCE_SET: u32 = 1 << 0;
pub const T_ALLOWANCE_MMIO_MAX: usize = 8;
pub const T_ALLOWANCE_IRQ_MAX: usize = 8;
pub const T_ALLOWANCE_PCI_MAX: usize = 8;

/// Pack a PCI (bus, dev, fn) into the u32 token the PCI allowance axis stores
/// (the warden's mirror of the kernel `PCI_BDF_PACK`). Disjoint bit ranges
/// (bus 16..23, dev 8..15, fn 0..7), so the pack is injective.
pub const fn t_pci_bdf_pack(bus: u8, dev: u8, fname: u8) -> u32 {
    ((bus as u32) << 16) | ((dev as u32) << 8) | (fname as u32)
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct THwWindow {
    pub base: u64,
    pub size: u64,
}
#[repr(C)]
#[derive(Clone, Copy)]
pub struct TAllowanceDesc {
    pub mmio: [THwWindow; T_ALLOWANCE_MMIO_MAX],
    pub mmio_count: u32,
    pub irq_count: u32,
    pub irq: [u32; T_ALLOWANCE_IRQ_MAX],
    pub dma_max: u64,
    pub pci_count: u32,
    pub pci: [u32; T_ALLOWANCE_PCI_MAX], // packed bus<<16 | dev<<8 | fn
    pub _pad_pci: u32,
}
const _: () = assert!(core::mem::size_of::<TAllowanceDesc>() == 216);
const _: () = assert!(core::mem::offset_of!(TAllowanceDesc, mmio) == 0);
const _: () = assert!(core::mem::offset_of!(TAllowanceDesc, mmio_count) == 128);
const _: () = assert!(core::mem::offset_of!(TAllowanceDesc, irq_count) == 132);
const _: () = assert!(core::mem::offset_of!(TAllowanceDesc, irq) == 136);
const _: () = assert!(core::mem::offset_of!(TAllowanceDesc, dma_max) == 168);
const _: () = assert!(core::mem::offset_of!(TAllowanceDesc, pci_count) == 176);
const _: () = assert!(core::mem::offset_of!(TAllowanceDesc, pci) == 180);

impl TAllowanceDesc {
    /// An empty descriptor (no MMIO/IRQ/DMA/PCI conferred). Build one, push the
    /// device's resources, then pass it to `Command::allowance`.
    pub const fn empty() -> Self {
        TAllowanceDesc {
            mmio: [THwWindow { base: 0, size: 0 }; T_ALLOWANCE_MMIO_MAX],
            mmio_count: 0,
            irq_count: 0,
            irq: [0; T_ALLOWANCE_IRQ_MAX],
            dma_max: 0,
            pci_count: 0,
            pci: [0; T_ALLOWANCE_PCI_MAX],
            _pad_pci: 0,
        }
    }
    /// Add a permitted MMIO window. Returns false if the 8-window cap is full.
    pub fn push_mmio(&mut self, base: u64, size: u64) -> bool {
        let i = self.mmio_count as usize;
        if i >= T_ALLOWANCE_MMIO_MAX {
            return false;
        }
        self.mmio[i] = THwWindow { base, size };
        self.mmio_count += 1;
        true
    }
    /// Add a permitted IRQ INTID. Returns false if the 8-IRQ cap is full.
    pub fn push_irq(&mut self, intid: u32) -> bool {
        let i = self.irq_count as usize;
        if i >= T_ALLOWANCE_IRQ_MAX {
            return false;
        }
        self.irq[i] = intid;
        self.irq_count += 1;
        true
    }
    /// Set the per-DMA-buffer byte ceiling (0 = no DMA permitted).
    pub fn set_dma_max(&mut self, dma_max: u64) {
        self.dma_max = dma_max;
    }
    /// Add a permitted PCI function (bus, dev, fn). Returns false if the 8-slot
    /// cap is full. The driver may then SYS_PCI_CLAIM a device id that resolves
    /// to this (bus,dev,fn) -- "a PCI device's allowance IS its claimed BARs".
    pub fn push_pci(&mut self, bus: u8, dev: u8, fname: u8) -> bool {
        let i = self.pci_count as usize;
        if i >= T_ALLOWANCE_PCI_MAX {
            return false;
        }
        self.pci[i] = t_pci_bdf_pack(bus, dev, fname);
        self.pci_count += 1;
        true
    }
}

// A-1a: reserved principal-id / gid sentinels (mirror <thylacine/proc.h>).
// None is privileged (I-22); real ids are corvus-assigned in [1, 0xFFFFFFFD].
pub const T_PRINCIPAL_INVALID: u32 = 0;
pub const T_PRINCIPAL_SYSTEM:  u32 = 0xFFFF_FFFE;
pub const T_PRINCIPAL_NONE:    u32 = 0xFFFF_FFFF;
pub const T_GID_INVALID:       u32 = 0;
pub const T_GID_SYSTEM:        u32 = 0xFFFF_FFFE;
pub const T_GID_NONE:          u32 = 0xFFFF_FFFF;

// SYS_SPAWN_WITH_PERMS perm_flags — must mirror SPAWN_PERM_* in
// kernel/include/thylacine/syscall.h.
pub const T_SPAWN_PERM_MAY_POST_SERVICE: u64 = 1 << 0;
// A-4c-2: records the spawned child as the trusted login authority (the SAK
// re-grant target). Granting it requires the parent to be console-attached.
pub const T_SPAWN_PERM_CONSOLE_TRUSTED: u64 = 1 << 1;
// LS-5: records the spawned child as the console OWNER -- the Proc that receives
// the `interrupt` note on Ctrl-C. Distinct from CONSOLE_TRUSTED (never confers
// console-attach, I-27); gated on the session factory's role, so trusted /sbin/login
// confers it on the session shell `ut`.
pub const T_SPAWN_PERM_CONSOLE_OWNER: u64 = 1 << 2;
// arm-6 (IDENTITY-DESIGN §9.9.1): make the child a NEW session leader + arm the
// kernel session hangup, so when that leader exits the kernel terminates the
// rest of its session -- how /sbin/login reclaims the user's session (and its
// per-user encrypted home) at logout. Gated like MAY_POST_SERVICE (login holds
// it). Bit 5 matches SPAWN_PERM_SESSION_HANGUP (bits 3/4/10 -- RENDERER and the
// two RAISEs -- are unused by native callers, so they are not mirrored here).
pub const T_SPAWN_PERM_SESSION_HANGUP: u64 = 1 << 5;
pub const T_SPAWN_PERM_SEAT_MANAGER: u64 = 1 << 6;
pub const T_SPAWN_PERM_SEAT_SERVICE: u64 = 1 << 7;
pub const T_SPAWN_PERM_SEAT_CLIENT: u64 = 1 << 8;
// T_SPAWN_PERM_SEAL ((U) F1/F5): seal the child before its first instruction --
// PROC_FLAG_NOTRACE (the CONTROL seal: the /proc debug surface refuses every
// attach, one from the SAME principal included) and PROC_FLAG_NODUMP (the
// EXTRACTION seal: every /proc/<pid> file that hands out something the child
// holds -- environ, maps, ns, cwd, exe, cmdline, reads of mem/regs -- is refused
// to every other Proc, CAP_HOSTOWNER included; status, sched and imperium stay
// readable, the kernel's record ABOUT a Proc). The pair a seat service carries.
// The case that matters is a service spawned as the user it serves (login's home
// proxy). Both bits land in one step, under the lock every /proc reader holds.
// Sealed before its first instruction, NOT before it is visible in /proc: in that
// window its image is its parent's copy (DEBUG-FS-DESIGN 3.2). Ungated: a Proc may
// already seal itself with SYS_SET_TRACEABLE(0) + SYS_SET_DUMPABLE(0), so this only
// moves the seal earlier than the child could manage for itself.
pub const T_SPAWN_PERM_SEAL: u64 = 1 << 9;

// poll event bits — MUST mirror POLL* in kernel/include/thylacine/poll.h.
// Linux values; the future musl shim is a no-op.
pub const T_POLLIN: i16   = 0x001;
pub const T_POLLOUT: i16  = 0x004;
pub const T_POLLERR: i16  = 0x008;
pub const T_POLLHUP: i16  = 0x010;
pub const T_POLLNVAL: i16 = 0x020;

// =============================================================================
// Mount flags ABI mirror — MUST match kernel/include/thylacine/territory.h.
// =============================================================================
//
// Plan 9 mount semantics. At v1.0 only MREPL has distinguished semantics
// in the kernel (MBEFORE/MAFTER are accepted but treated as additive at
// the C-API level; MCREATE is reserved). Backs t::territory (U-2f).

pub const T_MREPL:   u32              = 0x0001;
pub const T_MBEFORE: u32              = 0x0002;
pub const T_MAFTER:  u32              = 0x0004;
pub const T_MCREATE: u32              = 0x0008;
// #217: the mounted device instance may not back an executable mapping --
// refuses exec resolution AND the file-backed PROT_EXEC phenotype mmap arm.
pub const T_MNOEXEC: u32              = 0x0010;
// VIVARIUM section 13: a binary whose exec resolution CROSSES this mount runs the
// Linux phenotype (the /viv/bin subtree-scope declaration channel). Ungated: an
// ABI-shape declaration, never authority (I-43).
pub const T_MPHENO_LINUX: u32        = 0x0020;

// path_id_t — abstract path token used by the mount/unmount/bind
// surface at v1.0. The kernel comment is the canonical reference:
// "abstract path token at v1.0 — the same numeric ID used by bind/
// unbind in the existing PgrpBind / PgrpMount C-API. String-path
// resolution lands with the fd-syscall walk subsystem in a later
// chunk." Userspace callers establish their own path_id <-> string
// convention until then.
pub type TPathId = u32;

// =============================================================================
// Notes ABI mirror — MUST match kernel/include/thylacine/notes.h.
// =============================================================================

// NOTE_NAME_MAX — bytes including the trailing NUL. The note name proper
// is bounded to NOTE_NAME_MAX-1 = 15 bytes; SYS_POSTNOTE rejects shorter
// non-printable + empty names.
pub const T_NOTE_NAME_MAX: usize  = 16;

// SYS_NOTE_DISPOSE dispositions and flags (kernel syscall.h). A caught row's
// flags word holds the handler's sa_mask, in note bits, from T_NOTE_DISP_MASK_SHIFT.
pub const T_NOTE_DISP_DEFAULT: u64 = 0;
pub const T_NOTE_DISP_IGNORE: u64  = 1;
pub const T_NOTE_DISP_CAUGHT: u64  = 2;
pub const T_NOTE_DISP_RESTART: u64 = 1;
pub const T_NOTE_DISP_RESETHAND: u64 = 2;
pub const T_NOTE_DISP_NODEFER: u64 = 4;
pub const T_NOTE_DISP_MASK_SHIFT: u32 = 16;

// SYS_NOTE_WAIT's forms, and the rows of the tty family a take word can name one
// at a time (kernel syscall.h). The other families are 1 << T_NOTE_BIT_*.
pub const T_NOTE_WAIT_SUSPEND: u64 = 0;
pub const T_NOTE_WAIT_TAKE: u64    = 1;
pub const T_NOTE_WAIT_POLL: u64    = 2;
pub const T_NOTE_WAIT_PENDING: u64 = 3;
pub const T_NOTE_TAKE_TTY_WINCH: u64 = 1 << 16;
pub const T_NOTE_TAKE_TTY_SUSP: u64  = 1 << 17;
pub const T_NOTE_TAKE_TTY_CONT: u64  = 1 << 18;
pub const T_NOTE_TAKE_TTY_QUIT: u64  = 1 << 19;
pub const T_NOTE_TAKE_TTY_HUP: u64   = 1 << 20;
pub const T_NOTE_TAKE_TTY_TTIN: u64  = 1 << 21;

// NOTE_BIT_* — bit position of each supported note in the per-Thread
// note_mask. Bit set = defer delivery of that note. Per-Thread, NOT
// per-fd (matches POSIX pthread_sigmask semantics).
pub const T_NOTE_BIT_INTERRUPT:  u8 = 0;
pub const T_NOTE_BIT_KILL:       u8 = 1;
pub const T_NOTE_BIT_PIPE:       u8 = 2;
pub const T_NOTE_BIT_CHILD_EXIT: u8 = 3;
pub const T_NOTE_BIT_SNARE:      u8 = 4;
// The tty:* family -- ONE bit for winch / susp / cont / quit / hup / ttin. Unlike
// SNARE (bit 4, reserved for v1.x) this one is LOAD-BEARING at v1.0: the
// tty:* names are in the kernel's g_known_notes, so masking the bit really
// does defer a ^Z, and the kernel routes an all-masked pgrp's tty:susp to a
// note POST whose stop is applied later at the EL0-return tail.
pub const T_NOTE_BIT_TTY:        u8 = 5;
// IM-1: the `sak` trusted-path note -- kernel-synthetic-only (a SYS_POSTNOTE
// of the name is refused), posted to the trusted login authority when a
// serial BREAK opens a trusted episode. Default IGNORE. Its own bit.
pub const T_NOTE_BIT_SAK:        u8 = 6;
// `term` -- SIGTERM's note (the signal chunk's S-2): a request to end,
// catchable, default terminate. Its own bit, so a program masks or catches it
// apart from `interrupt`.
pub const T_NOTE_BIT_TERM:       u8 = 7;
// `usr1` and `usr2` -- SIGUSR1's and SIGUSR2's notes: a program's own to mean what
// it likes. Catchable, default terminate, a bit each.
pub const T_NOTE_BIT_USR1:       u8 = 8;
pub const T_NOTE_BIT_USR2:       u8 = 9;
// `threadint` -- a process ends a wait of one of its own threads. Posted to a thread
// alone (SYS_POSTNOTE_TID), by its own process alone. Default ignore.
pub const T_NOTE_BIT_THREADINT:  u8 = 10;

// NOTE_MASK_SUPPORTED — the union of every NOTE_BIT_* the kernel knows
// about today. Setting bits outside this is tolerated (no-op) so future
// note additions don't break old userspace; SYS_POSTNOTE with an
// unsupported note NAME returns -1.
//
// MIRROR of NOTE_MASK_SUPPORTED in <thylacine/notes.h>. It sat at 0x1f from
// before PTY-1b through every chunk that made the tty bit live -- nothing
// consumed it, so nothing could notice. The const assertion in notes.rs now
// ties it to the NoteClass set at compile time, which catches a variant added
// without the bit; it CANNOT catch the kernel growing a bit this file never
// hears about, because both sides of that check live here.
pub const T_NOTE_MASK_SUPPORTED: u64 = 0x7ff;

// SYS_POSTNOTE sentinel for "send to my own Proc" (kernel maps pid == 0
// to the calling Proc's pid; matches POSIX kill(0, sig) "send to my
// process group" — Thylacine has no process groups at v1.0, so the
// nearest equivalent is "self").
pub const T_POSTNOTE_SELF_PID: i64   = 0;

// SYS_NOTED arg values — terminate a running note handler. Reserved for
// the async-handler path (libc-compat opt-in); libthyla-rs's t::notes
// wraps the fd-shaped path at v1.0 and does not surface them
// directly. Constants are provided for callers that want to drive the
// handler path manually (kernel/syscall.c::sys_noted_handler).
pub const T_NOTED_NCONT: u64         = 0;
pub const T_NOTED_NDFLT: u64         = 1;
// As NCONT, and the resumed code's next system call does not wait: EINTR at once.
pub const T_NOTED_NINTR: u64         = 2;

// TNoteRecord — userspace ABI of one entry read from the SYS_NOTE_OPEN
// fd. devnotes_read copies one of these per read() call. Mirrors
// kernel `struct note_record` (kernel/include/thylacine/notes.h)
// byte-for-byte; the kernel-side `_Static_assert(sizeof(...) == 32)`
// pins the layout on its end; the const-assert below pins ours.
#[repr(C)]
#[derive(Copy, Clone, Debug, Default)]
pub struct TNoteRecord {
    pub name:         [u8; T_NOTE_NAME_MAX],  //  0
    pub arg:          u32,                     // 16
    pub sender_pid:   u32,                     // 20
    pub timestamp_ns: u64,                     // 24
}
const _: () = assert!(core::mem::size_of::<TNoteRecord>() == 32);

// =============================================================================
// Caps — MUST mirror CAP_* bits in kernel/include/thylacine/caps.h.
// =============================================================================

pub const T_CAP_HW_CREATE: u64       = 1 << 0;
pub const T_CAP_LOCK_PAGES: u64      = 1 << 1;
pub const T_CAP_CSPRNG_READ: u64     = 1 << 2;
pub const T_CAP_HOSTOWNER: u64       = 1 << 3;   // elevation-only; not in CAP_ALL
pub const T_CAP_GRANT_HOSTOWNER: u64 = 1 << 4;   // fork-grantable; joey → corvus
pub const T_CAP_SET_IDENTITY: u64    = 1 << 5;   // A-1a; fork-grantable; gates SPAWN_IDENTITY_SET
// A-4a clearance/legate caps (mirror kernel/include/thylacine/caps.h).
pub const T_CAP_GRANT_CLEARANCE: u64 = 1 << 6;   // fork-grantable; corvus-only; register clearance grants
pub const T_CAP_DAC_OVERRIDE: u64    = 1 << 7;   // elevation-only; perm_check rwx bypass
pub const T_CAP_CHOWN: u64           = 1 << 8;   // elevation-only; chown/chgrp-to-any
pub const T_CAP_KILL: u64            = 1 << 9;   // elevation-only; cross-identity kill override
pub const T_CAP_DEBUG: u64           = 1 << 10;  // elevation-only; cross-Proc debug authority (I-39)
pub const T_CAP_POST_SERVICE: u64 = 1 << 13; // elevated /srv posting, propagated by imperium
// (U) fork-grantable; gates open=connect on a TCB byte service in /srv
// (STALK-DESIGN 5.2 / D8). joey -> login -> the per-user home proxy; the
// user's shell is deliberately NOT given it.
pub const T_CAP_TCB_DIAL: u64        = 1 << 14;
/// Fork-grantable: writes `/ctl/power` (docs/POWER-DESIGN.md).
pub const T_CAP_POWER: u64           = 1 << 15;
pub const T_CAP_JIT: u64             = 1 << 11;  // elevation-only; code-Burrow creation (I-42)
pub const T_CAP_AUDIO_GRAPH: u64     = 1 << 12;  // elevation-only; Nocturne whole-sink authority (I-46; NOCTURNE.md 6.8)

// =============================================================================
// Rights — MUST mirror RIGHT_* bits in kernel/include/thylacine/handle.h.
// =============================================================================

pub const T_RIGHT_READ: u32     = 1 << 0;
pub const T_RIGHT_WRITE: u32    = 1 << 1;
pub const T_RIGHT_MAP: u32      = 1 << 2;
pub const T_RIGHT_TRANSFER: u32 = 1 << 3;
pub const T_RIGHT_DMA: u32      = 1 << 4;
pub const T_RIGHT_SIGNAL: u32   = 1 << 5;
// MUST mirror the kernel-side RIGHT_ALL = 0x3f (six bits). A constant
// included here so consuming crates can assert their requested rights
// stay within the bound at compile time (Phase 5+ rights expansion).
pub const T_RIGHT_ALL: u32      = 0x3f;

// The right-bit subset that the kernel will accept on a fresh hw-handle
// (MMIO / IRQ / DMA). I-5 forbids transfer; the kernel rejects
// RIGHT_TRANSFER on hw handles at create time. Drivers should pass a
// subset of this when constructing hw handles.
pub const T_RIGHT_HW_ALLOWED: u32 =
    T_RIGHT_READ | T_RIGHT_WRITE | T_RIGHT_MAP | T_RIGHT_SIGNAL;

// =============================================================================
// Prot bits — MUST mirror VMA_PROT_* in kernel/include/thylacine/vma.h.
// =============================================================================

pub const T_PROT_READ: u32  = 1 << 0;
pub const T_PROT_WRITE: u32 = 1 << 1;
pub const T_PROT_EXEC: u32  = 1 << 2;

// =============================================================================
// SVC wrappers.
// =============================================================================

// t_exits — terminate the calling process with `status`. Never returns.
// status==0 ⇒ kernel exits("ok"); non-zero ⇒ exits("fail").
#[inline(always)]
pub unsafe fn t_exits(status: i64) -> ! {
    asm!(
        svc_noreturn!(),
        in("x0") status,
        in("x8") T_SYS_EXITS,
        options(noreturn, nostack)
    );
}

// t_exit_group — SYS_EXIT_GROUP (ARCH 7.9.1, I-24): terminate the WHOLE Proc
// (cascade peer-Thread termination), not just the calling Thread. Never
// returns. status==0 ⇒ "ok"; non-zero ⇒ "fail". POSIX exit_group(2): a
// single-thread Proc is equivalent to t_exits(status); a multi-thread Proc has
// every peer Thread self-exit at its EL0-return die-check. (No native v1.0
// consumer — the boundary is pouch's __NR_exit_group -> 60; exported for ABI
// completeness + a future native multi-thread program.)
#[inline(always)]
pub unsafe fn t_exit_group(status: i64) -> ! {
    asm!(
        svc_noreturn!(),
        in("x0") status,
        in("x8") T_SYS_EXIT_GROUP,
        options(noreturn, nostack)
    );
}

// t_puts — write `len` bytes from `buf` to the kernel diagnostic UART.
// Returns `len` on success, -1 on validation failure (NULL buf,
// oversized len, fault on user-VA copy).
//
// Safety: caller must ensure `buf` points to at least `len` readable
// bytes in valid user-VA memory.
#[inline(always)]
pub unsafe fn t_puts(buf: *const u8, len: usize) -> i64 {
    let mut x0: i64 = buf as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") len as u64,
        in("x8") T_SYS_PUTS,
        options(nostack)
    );
    x0
}

// t_putstr — convenience: write a `&str` to the log via t_puts. Safe wrapper
// because `&str` carries length and points to valid memory. A screen need not
// show the log: what a person has to know goes to a console descriptor.
#[inline]
pub fn t_putstr(s: &str) -> i64 {
    unsafe { t_puts(s.as_ptr(), s.len()) }
}

// t_mmio_create — create a KObj_MMIO handle for the PA range
// [pa, pa+size). Requires CAP_HW_CREATE in proc->caps. Returns a
// non-negative handle index on success; -EACCES on cap missing / outside the
// allowance / a revoke at the commit; -EMFILE on a full handle table; -EINVAL
// on alignment / IPS-bound / RAM; -EBUSY on overlap (a kernel-reserved range
// included); -ENOSPC on a full claim table; -ENOMEM.
//
// Safety: caller must hold the capability + the PA range must be a
// real device range (not RAM owned by the kernel). The kernel-side
// kobj_mmio_create enforces every check; this wrapper just marshals
// args.
#[inline(always)]
pub unsafe fn t_mmio_create(pa: u64, size: u64, rights: u32) -> i64 {
    let mut x0: i64 = pa as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") size,
        in("x2") rights as u64,
        in("x8") T_SYS_MMIO_CREATE,
        options(nostack)
    );
    x0
}

// t_mmio_map — install user-VA mappings for a KObj_MMIO handle.
// `vaddr` must be page-aligned (4 KiB); `prot` must be non-zero, only
// R/W bits set, no EXEC (kernel rejects EXEC+device-memory per R10
// F157), and W-without-R is rejected (R10 F155 — AArch64 has no W-only
// AP encoding). Returns 0 on success, -1 on validation failure.
//
// Safety: handle must be valid + held by the caller.
#[inline(always)]
pub unsafe fn t_mmio_map(handle: i64, vaddr: u64, prot: u32) -> i64 {
    let mut x0: i64 = handle;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") vaddr,
        in("x2") prot as u64,
        in("x8") T_SYS_MMIO_MAP,
        options(nostack)
    );
    x0
}

// TPciInfo — mirror of the kernel struct t_pci_info (pci-1c). `#[repr(C)]`
// pins the byte layout; the const asserts pin size + offsets against the
// kernel header. Filled by t_pci_info (SYS_PCI_INFO). The rich `PciDev` safe
// wrapper lands in hardware.rs at pci-2; pci-1c ships the ABI surface.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct TPciBar {
    pub pa: u64,        // 0
    pub size: u64,      // 8
    pub present: u8,    // 16
    pub is_64: u8,      // 17
    pub _pad: [u8; 6],  // 18
}
#[repr(C)]
#[derive(Clone, Copy)]
pub struct TPciRegion {
    pub offset: u32,    // 0
    pub length: u32,    // 4
    pub bar: u8,        // 8
    pub present: u8,    // 9
    pub _pad: [u8; 2],  // 10
}
#[repr(C)]
#[derive(Clone, Copy)]
pub struct TPciShm {
    pub offset: u64,    // 0
    pub length: u64,    // 8
    pub bar: u8,        // 16
    pub present: u8,    // 17
    pub shmid: u8,      // 18 (gpu hostmem = 1, fs DAX = 0)
    pub _pad: [u8; 5],  // 19
}
#[repr(C)]
#[derive(Clone, Copy)]
pub struct TPciInfo {
    pub bars: [TPciBar; 6],         // 0
    pub regions: [TPciRegion; 4],   // 144
    pub notify_off_multiplier: u32, // 192
    pub intid: u32,                 // 196
    pub intid_valid: u8,            // 200
    pub bus: u8,                    // 201
    pub dev: u8,                    // 202
    pub fn_: u8,                    // 203 ('fn' is a Rust keyword)
    pub virtio_device_id: u16,      // 204
    pub _pad: [u8; 2],              // 206
    pub shm: [TPciShm; 2],          // 208 (cfg_type 8, discovery order)
}
// Pin EVERY field offset against the kernel header (syscall.h:1466-1509), not
// just size + a sample -- a future kernel field reorder must fail this compile,
// the Loom 6d-F1 drift-defense (a sample-only assert silently accepts a reorder
// that lands a field outside the sampled set).
const _: () = assert!(core::mem::size_of::<TPciBar>() == 24);
const _: () = assert!(core::mem::offset_of!(TPciBar, pa) == 0);
const _: () = assert!(core::mem::offset_of!(TPciBar, size) == 8);
const _: () = assert!(core::mem::offset_of!(TPciBar, present) == 16);
const _: () = assert!(core::mem::offset_of!(TPciBar, is_64) == 17);
const _: () = assert!(core::mem::size_of::<TPciRegion>() == 12);
const _: () = assert!(core::mem::offset_of!(TPciRegion, offset) == 0);
const _: () = assert!(core::mem::offset_of!(TPciRegion, length) == 4);
const _: () = assert!(core::mem::offset_of!(TPciRegion, bar) == 8);
const _: () = assert!(core::mem::offset_of!(TPciRegion, present) == 9);
const _: () = assert!(core::mem::size_of::<TPciShm>() == 24);
const _: () = assert!(core::mem::offset_of!(TPciShm, offset) == 0);
const _: () = assert!(core::mem::offset_of!(TPciShm, length) == 8);
const _: () = assert!(core::mem::offset_of!(TPciShm, bar) == 16);
const _: () = assert!(core::mem::offset_of!(TPciShm, present) == 17);
const _: () = assert!(core::mem::offset_of!(TPciShm, shmid) == 18);
const _: () = assert!(core::mem::size_of::<TPciInfo>() == 256);
const _: () = assert!(core::mem::offset_of!(TPciInfo, bars) == 0);
const _: () = assert!(core::mem::offset_of!(TPciInfo, regions) == 144);
const _: () = assert!(core::mem::offset_of!(TPciInfo, notify_off_multiplier) == 192);
const _: () = assert!(core::mem::offset_of!(TPciInfo, intid) == 196);
const _: () = assert!(core::mem::offset_of!(TPciInfo, intid_valid) == 200);
const _: () = assert!(core::mem::offset_of!(TPciInfo, bus) == 201);
const _: () = assert!(core::mem::offset_of!(TPciInfo, dev) == 202);
const _: () = assert!(core::mem::offset_of!(TPciInfo, fn_) == 203);
const _: () = assert!(core::mem::offset_of!(TPciInfo, virtio_device_id) == 204);
const _: () = assert!(core::mem::offset_of!(TPciInfo, shm) == 208);

impl TPciInfo {
    /// An all-zero `TPciInfo` to hand to `t_pci_info` for fill. All fields are
    /// POD integers, so zero is a valid bit pattern; the syscall overwrites
    /// every byte on success (the caller reads it only after a 0 return).
    pub const fn zeroed() -> Self {
        Self {
            bars: [TPciBar { pa: 0, size: 0, present: 0, is_64: 0, _pad: [0; 6] }; 6],
            regions: [TPciRegion { offset: 0, length: 0, bar: 0, present: 0, _pad: [0; 2] }; 4],
            notify_off_multiplier: 0,
            intid: 0,
            intid_valid: 0,
            bus: 0,
            dev: 0,
            fn_: 0,
            virtio_device_id: 0,
            _pad: [0; 2],
            shm: [TPciShm { offset: 0, length: 0, bar: 0, present: 0, shmid: 0, _pad: [0; 5] }; 2],
        }
    }
}

#[repr(C)]
#[derive(Clone, Copy, Default, Debug)]
pub struct TPciIrqEvent {
    pub generation: u64,
    pub sequence: u64,
    pub count: u32,
    pub reason: u32,
    pub retry_after_ns: u64,
}
#[repr(C)]
#[derive(Clone, Copy, Default, Debug)]
pub struct TPciIrqInfo {
    pub generation: u64,
    pub deliveries: u64,
    pub retries: u64,
    pub cooldowns: u64,
    pub mode: u32,
    pub state: u32,
    pub table_index: u32,
    pub reserved: u32,
}
const _: () = assert!(core::mem::size_of::<TPciIrqEvent>() == 32);
const _: () = assert!(core::mem::size_of::<TPciIrqInfo>() == 48);
// Private register shaper shared by the named PCI endpoint wrappers.
unsafe fn pci_irq_call(nr: u64, h: i64, a1: u64, a2: u64) -> i64 {
    let mut x0 = h;
    asm!(svc!(), inlateout("x0") x0, in("x1") a1, in("x2") a2,
        in("x8") nr, options(nostack));
    x0
}
pub unsafe fn t_pci_irq_create(pci: i64, mode: u32, ordinal: u32) -> i64 {
    pci_irq_call(T_SYS_PCI_IRQ_CREATE, pci, mode as u64, ordinal as u64)
}
pub unsafe fn t_pci_irq_arm(h: i64) -> i64 { pci_irq_call(T_SYS_PCI_IRQ_ARM, h, 0, 0) }
pub unsafe fn t_pci_irq_disable(h: i64) -> i64 { pci_irq_call(T_SYS_PCI_IRQ_DISABLE, h, 0, 0) }
pub unsafe fn t_pci_irq_complete(h: i64, generation: u64, sequence: u64) -> i64 {
    pci_irq_call(T_SYS_PCI_IRQ_COMPLETE, h, generation, sequence)
}
pub unsafe fn t_pci_irq_wait(h: i64, timeout_ns: u64, event: *mut TPciIrqEvent) -> i64 {
    pci_irq_call(T_SYS_PCI_IRQ_WAIT, h, timeout_ns, event as u64)
}
pub unsafe fn t_pci_irq_info(h: i64, info: *mut TPciIrqInfo) -> i64 {
    pci_irq_call(T_SYS_PCI_IRQ_INFO, h, info as u64, 0)
}

/// A page-aligned mappable BAR window, excluding kernel-owned MSI-X pages.
#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct TPciWindow {
    pub offset: u64,
    pub length: u64,
    pub bar: u32,
    pub reserved: u32,
}
const _: () = assert!(core::mem::size_of::<TPciWindow>() == 24);
const _: () = assert!(core::mem::offset_of!(TPciWindow, bar) == 16);
pub const T_PCI_WINDOW_MAX: usize = 8;

/// Fill the complete window list. A short buffer fails; no partial list is valid.
/// # Safety
/// `out` must address `capacity` writable records.
pub unsafe fn t_pci_windows(h: i64, out: *mut TPciWindow, capacity: u64) -> i64 {
    let mut x0 = h;
    asm!(svc!(), inlateout("x0") x0, in("x1") out, in("x2") capacity,
        in("x8") T_SYS_PCI_WINDOWS, options(nostack));
    x0
}

/// Map an allowed page-aligned range of the caller's BAR.
/// # Safety
/// `va` must be an available user VA range of `length` bytes.
pub unsafe fn t_pci_map_window(h: i64, va: u64, bar: u64, prot: u32,
                               offset: u64, length: u64) -> i64 {
    let mut x0 = h;
    asm!(svc!(), inlateout("x0") x0, in("x1") va, in("x2") bar,
        in("x3") prot as u64, in("x4") offset, in("x5") length,
        in("x8") T_SYS_PCI_MAP_WINDOW, options(nostack));
    x0
}

// t_pci_claim — the arg packs `virtio_device_id | nth<<32` (G-7c): the low 32
// bits are the VIRTIO device id (1 = net, 4 = rng, 18 = input, ...), the high
// 32 the 0-based enumeration-order instance selecting the nth same-id
// function (a bare id is nth 0 = the first match; `PciDev::claim_nth` packs
// this). Returns a non-negative KOBJ_PCI handle (fixed rights R|W|MAP,
// non-transferable) on success; -EACCES on cap-missing / outside the allowance /
// a revoke at the commit; -EMFILE on a full handle table; -EINVAL for an id
// past 16 bits; -ENODEV (Error::Other(19)) for no such function, an over-large
// nth included; -EBUSY if claimed; -ENOSPC for a full claim table or BAR
// window; -EIO for a function that fails its setup; -ENOMEM. Requires
// CAP_HW_CREATE.
//
// Safety: claiming a function gives the caller exclusive control of a real
// device; the kernel does every check (cap, exclusivity, BAR assignment).
#[inline(always)]
pub unsafe fn t_pci_claim(virtio_device_id: u64) -> i64 {
    let mut x0: i64 = virtio_device_id as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x8") T_SYS_PCI_CLAIM,
        options(nostack)
    );
    x0
}

// t_pci_map_bar — map BAR `bar_index` of a KOBJ_PCI handle at `vaddr`. `prot`
// is bounded by the handle rights; EXEC + W-without-R are rejected. Returns 0
// on success, -1 on bad handle / out-of-range BAR / prot violation / overlap.
//
// Safety: `vaddr` must be a page-aligned user-VA region the caller has chosen
// and is not currently mapped; the kernel rejects overlaps + bad alignment.
#[inline(always)]
pub unsafe fn t_pci_map_bar(handle: i64, vaddr: u64, bar_index: u64, prot: u32) -> i64 {
    let mut x0: i64 = handle;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") vaddr,
        in("x2") bar_index,
        in("x3") prot as u64,
        in("x8") T_SYS_PCI_MAP_BAR,
        options(nostack)
    );
    x0
}

// t_burrow_from_hostmem — Warp-6 V-3b: map a subrange of the PCI hostmem BAR
// (device PA = bar.pa + shm-window offset + `offset`, `length` bytes) into this
// Proc's burrow-attach window and return the guest VA. `handle` is the caller's
// KObj_PCI claim (RIGHT_MAP required -- holding it IS the authority, I-5).
// `cache_policy` is a T_CACHE_* value. Returns the VA, or < 0 on a bad
// handle / missing right / OOB subrange / unknown cache policy.
//
// Safety: makes a raw syscall; the returned VA aliases device memory (the
// hostmem BAR), so the caller owns its lifetime until proc exit / unmap.
#[inline(always)]
pub unsafe fn t_burrow_from_hostmem(
    handle: i64,
    shmid: u64,
    offset: u64,
    length: u64,
    cache_policy: u64,
) -> i64 {
    let mut x0: i64 = handle;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") shmid,
        in("x2") offset,
        in("x3") length,
        in("x4") cache_policy,
        in("x8") T_SYS_BURROW_FROM_HOSTMEM,
        options(nostack)
    );
    x0
}

// t_hostmem_refcount -- Warp-6 V-3b-1c-2b F2: read the TOTAL #847 reference count
// (handle_count + mapping_count) of the BURROW_TYPE_HOSTMEM burrow that backs
// `[va, va+len)` in THIS Proc's address space (a hostmem ring minted by
// t_burrow_from_hostmem). Returns >= 1 (the caller maps it, so its own mapping
// always counts) -- EVERY live ref: the caller's map plus any weft-shared
// client's map AND its transferred registration pin -- or < 0 (-errno) if the
// range does not resolve to a single hostmem VMA the caller owns. Read-only. The
// reclaim discipline lives in the caller: disarm the weft share FIRST, then a
// count of 1 means the caller's own map is the ONLY reference (no client map and
// no client that has claimed-but-not-yet-mapped -- the pin makes the sum >= 2),
// so the host-side offset is safe to reclaim (WARP-V3-DESIGN 0.11.3).
#[inline(always)]
pub unsafe fn t_hostmem_refcount(va: u64, len: u64) -> i64 {
    let mut x0: i64 = va as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") len,
        in("x8") T_SYS_HOSTMEM_REFCOUNT,
        options(nostack)
    );
    x0
}

// t_pci_info — fill `*out` with the KOBJ_PCI handle's resolved BAR + region
// map + INTID + bdf. Returns 0 on success, -1 on bad handle / bad pointer.
//
// Safety: `out` must point to a writable, properly-aligned TPciInfo the kernel
// may fill (208 bytes).
#[inline(always)]
pub unsafe fn t_pci_info(handle: i64, out: *mut TPciInfo) -> i64 {
    let mut x0: i64 = handle;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") out as u64,
        in("x8") T_SYS_PCI_INFO,
        options(nostack)
    );
    x0
}

// t_irq_create — create a KObj_IRQ handle for the given INTID.
// Requires CAP_HW_CREATE + the INTID must be SPI (32..1019; SGI/PPI
// are kernel-reserved per R9 F142 + F145). Returns a non-negative
// handle index on success; -EACCES on cap missing / outside the allowance /
// a revoke at the commit; -EMFILE on a full handle table; -EINVAL on an
// SGI/PPI or an INTID past the GIC; -EBUSY on a line already claimed or held
// by PCI routing, the MSI pool or the kernel; -ENOMEM.
#[inline(always)]
pub unsafe fn t_irq_create(intid: u32, rights: u32) -> i64 {
    let mut x0: i64 = intid as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") rights as u64,
        in("x8") T_SYS_IRQ_CREATE,
        options(nostack)
    );
    x0
}

// t_irq_wait — block until the KObj_IRQ has fired one or more times.
// Returns the (collapsed) pending count consumed (always ≥ 1 on the
// success path — `kobj_irq_wait` blocks on a rendez until pending_count
// strictly exceeds zero, then atomically reads-and-clears under the
// rendez lock); -1 on validation failure (bad handle, missing
// RIGHT_SIGNAL).
//
// Multiple fires while the waiter is blocked collapse to a single counter
// increment per actual GIC dispatch, but the returned value reflects the
// count seen at wake time. x1 = 0 (wait forever); use t_irq_wait_timeout for
// a bounded wait (F-A1 C -- SYS_IRQ_WAIT reads x1 as a ns timeout, so x1 MUST
// be set even for the forever case, else a stale register reads as a timeout).
#[inline(always)]
pub unsafe fn t_irq_wait(handle: i64) -> i64 {
    let mut x0: i64 = handle;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") 0u64,
        in("x8") T_SYS_IRQ_WAIT,
        options(nostack)
    );
    x0
}

// t_irq_wait_timeout — like t_irq_wait but bounded by `timeout_ns` relative
// nanoseconds (0 == forever). On a timeout the return is a collapsed count of
// 0 (indistinguishable from death at the ABI, which is intended: both mean "no
// IRQ to service -- re-check the device or unwind"). F-A1 (C): a level driver's
// timeout wake re-checks the device used-ring, catching a lost completion
// instead of hanging forever on a never-delivered interrupt.
#[inline(always)]
pub unsafe fn t_irq_wait_timeout(handle: i64, timeout_ns: u64) -> i64 {
    let mut x0: i64 = handle;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") timeout_ns,
        in("x8") T_SYS_IRQ_WAIT,
        options(nostack)
    );
    x0
}

// t_dma_create — create a KObj_DMA handle backed by `size` bytes of
// kernel-allocated contiguous pinned memory. Requires CAP_HW_CREATE in
// proc->caps. Size must be > 0 and ≤ 1 MiB at v1.0; kernel rounds up to
// the next page boundary. Returns a non-negative handle index on
// success; -EACCES on cap missing / over the allowance / a revoke at the
// commit; -EMFILE on a full handle table; -EINVAL on size out of range;
// -ENOMEM.
//
// The DMA buffer's PA is chosen by the kernel and is stable for the
// handle's lifetime. Use t_dma_map to install it in your address space
// and obtain the PA for use in device-visible descriptors.
#[inline(always)]
pub unsafe fn t_dma_create(size: u64, rights: u32) -> i64 {
    let mut x0: i64 = size as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") rights as u64,
        in("x8") T_SYS_DMA_CREATE,
        options(nostack)
    );
    x0
}

// t_dma_create_weave — mint a SHARE-ADMISSIBLE device-passive DMA weave (G-2;
// TAPESTRY.md §18.1; ABI signed off 2026-07-19). The SYS_DMA_CREATE contract
// (CAP_HW_CREATE + the I-34 allowance gate; kernel-chosen PA) with a
// framebuffer-class 64 MiB envelope and the kernel-minted immutable `weave`
// bit: the returned region — and ONLY a region minted here — is admissible to
// burrow_share_into / SYS_WEFT_SHARE, so a compositor's scanout backing can be
// mapped into a client while its virtqueues (plain t_dma_create) stay as
// structurally unshareable as MMIO. Map it with t_dma_map for the VA + PA
// (ATTACH_BACKING wants the PA; the client map arrives via the weave fid).
#[inline(always)]
pub unsafe fn t_dma_create_weave(size: u64, rights: u32) -> i64 {
    let mut x0: i64 = size as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") rights as u64,
        in("x8") T_SYS_DMA_CREATE_WEAVE,
        options(nostack)
    );
    x0
}

// t_dma_create_gpu_bo — mint a SHARE-ADMISSIBLE GPU buffer (Warp-2;
// GPU-DESIGN.md section 6.1). Byte-for-byte the t_dma_create_weave contract
// (CAP_HW_CREATE + the I-34 allowance gate; kernel-chosen PA; 64 MiB
// envelope) with the kernel-minted immutable `gpu_bo` bit instead — the
// SECOND admissible kind, whose safety argument is device-WRITTEN (a render
// target / readback destination bounded by owner-programmed GPU translation),
// not the weave's device-read passivity. The GPU service mints these per
// client BO request, ATTACH_BACKINGs the PA, and shares the mapping to the
// client via the bo map fid (the Tweft path).
#[inline(always)]
pub unsafe fn t_dma_create_gpu_bo(size: u64, rights: u32) -> i64 {
    let mut x0: i64 = size as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") rights as u64,
        in("x8") T_SYS_DMA_CREATE_GPU_BO,
        options(nostack)
    );
    x0
}

// t_dma_map — install user-VA mappings for a KObj_DMA handle and return
// the underlying PA. `vaddr` must be page-aligned (4 KiB); `prot` must be
// non-zero, only R/W bits set (EXEC rejected per W^X), no W-without-R.
//
// Conflating -2 with the other negative returns leaks memory:
//   >= 0  the buffer's PA (fits in 40 bits at v1.0). Embed it in device-
//         visible descriptors (VirtIO virtqueue rings, etc.).
//   -2    T_DMA_MAP_PA_SCATTERED -- THE MAPPING SUCCEEDED. The object is a
//         SKEIN (physically scattered) and has no single PA, so none is
//         invented. The VA is live and YOURS: t_burrow_detach it if you give
//         up. Call t_dma_segments for the backing list.
//   -1    validation failure. Nothing is installed; nothing to release.
//   other an -errno, and nothing is installed either. -T_E_NOMEM also when
//         the kernel may tell no more addresses (SYS_DMA_MAP in the kernel's
//         syscall.h).
//
// On a board that keeps a part of its memory for devices, a weave or a GPU BO
// is told no address at all: -2 whatever its size, and t_dma_segments refuses.
// No device of that board can be sent there.
//
// Which objects scatter: weaves and GPU BOs above SKEIN_BLOCK (2 MiB). Plain
// t_dma_create is always contiguous, so a virtio driver cannot see -2 -- but
// `if rc < 0 { close(h) }` is the WRONG shape the moment a caller's handle
// comes from anywhere else, because it drops a live mapping on the floor.
//
// Safety: handle must be valid + held by the caller.
#[inline(always)]
pub unsafe fn t_dma_map(handle: i64, vaddr: u64, prot: u32) -> i64 {
    let mut x0: i64 = handle;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") vaddr,
        in("x2") prot as u64,
        in("x8") T_SYS_DMA_MAP,
        options(nostack)
    );
    x0
}

// WEAVE-SKEIN (docs/WEAVE-SKEIN-DESIGN.md): t_dma_map's return when the object
// is a SKEIN -- physically scattered backing with no single PA.
//
// THE MAPPING SUCCEEDED. The VA is live and yours; what does not exist is a
// base PA, so the kernel returns this rather than inventing one. Distinct from
// -1 (the map failed, no VA exists) because the unwinds differ: -1 leaves
// nothing to release, this leaves a mapping you must t_burrow_detach if you
// give up. Call t_dma_segments for the backing list.
pub const T_DMA_MAP_PA_SCATTERED: i64 = -2;

// One entry of t_dma_segments' output: a physically-contiguous run of a
// KObj_DMA's backing. `len` is the run's contribution to the BUFFER, so the
// entries sum to exactly the object's size.
#[repr(C)]
#[derive(Clone, Copy, Default, PartialEq, Eq, Debug)]
pub struct TDmaSeg {
    pub pa: u64,
    pub len: u64,
}
// The kernel pins this record's size and both field offsets with
// _Static_asserts; the Rust mirror must too. `repr(C)` fixes the ORDER but
// nothing here would notice a field whose type changed width -- the
// audit_pci3 F3 class, where the TPciInfo mirror asserted 3 of its offsets
// and the drift landed in the fourth.
const _: () = assert!(core::mem::size_of::<TDmaSeg>() == 16);
const _: () = assert!(core::mem::align_of::<TDmaSeg>() == 8);
// The OFFSETS are the half that catches the drift actually worth catching.
// Size and alignment alone are satisfied by a field SWAP -- `{ len, pa }` is
// still 16 bytes, 8-aligned, and repr(C) lays it out faithfully swapped, so
// every consumer would read a length where the kernel wrote a PA and hand the
// device a length as an address. Narrowing `len` to u32 passes them too
// (12 padded to 16). These are the mirror of the kernel's offsetof asserts.
const _: () = assert!(core::mem::offset_of!(TDmaSeg, pa) == 0);
const _: () = assert!(core::mem::offset_of!(TDmaSeg, len) == 8);

// t_dma_segments — read a KObj_DMA's backing segment list (SYS_DMA_SEGMENTS).
//
// Fills `out` with the object's contiguous runs in ascending buffer order and
// returns the count; -1 on failure, or -T_E_NOMEM as t_dma_map says it. REFUSES
// rather than truncating when the object has more runs than `out` holds, so a
// short buffer is an error you see instead of a partial backing you attach and
// believe whole. Refuses a weave or a GPU BO on a board that keeps a part of its
// memory for devices.
//
// Same gate as t_dma_map (CAP_HW_CREATE + a RIGHT_MAP handle): it discloses
// the same thing -- where your own buffer physically lives.
//
// Safety: handle must be valid + held by the caller.
#[inline(always)]
pub unsafe fn t_dma_segments(handle: i64, out: &mut [TDmaSeg]) -> i64 {
    let mut x0: i64 = handle;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") out.as_mut_ptr() as u64,
        in("x2") out.len() as u64,
        in("x8") T_SYS_DMA_SEGMENTS,
        options(nostack)
    );
    x0
}

// =============================================================================
// P5-fd-* family — byte I/O surface.
// =============================================================================
//
// Mirror of usr/lib/libt/include/thyla/syscall.h::t_pipe / t_read /
// t_write / t_close. The kernel-side handlers landed at P5-fd-pipe
// (0f66f5c/65293f5), P5-fd-rw (54d900b/a134782), P5-fd-syscalls
// (5fd72f6/3948bd4).

// t_pipe — create a connected Spoor pair. On success, returns the
// (rd_fd, wr_fd) tuple. On failure rd is -EMFILE (the table is full) or
// -ENOMEM (no memory for the pipe), and wr is 0.
//
// Both fds are KOBJ_SPOOR handles installed in the caller's table.
// The ring is shared between them; spoor_clunk on either
// side propagates EOF to the other.
#[inline(always)]
pub unsafe fn t_pipe() -> (i64, i64) {
    let mut x0: i64;
    let mut x1: i64;
    asm!(
        svc!(),
        out("x0") x0,
        out("x1") x1,
        in("x8") T_SYS_PIPE,
        options(nostack)
    );
    (x0, x1)
}

/// A two-way channel that keeps message boundaries: what one end writes the
/// other reads, one message at a time. `queue_bytes`: 4 to 256 KiB for each
/// direction, 0 for 64 KiB. `flags`: T_HANDLE_CLOSE_ON_EXEC or 0. Answers both
/// ends, or a negative errno in the first with nothing made.
#[inline(always)]
pub unsafe fn t_hypha(flags: u64, queue_bytes: u64) -> (i64, i64) {
    let mut x0 = flags as i64;
    let mut x1 = queue_bytes as i64;
    asm!(svc!(), inlateout("x0") x0, inlateout("x1") x1,
         in("x8") T_SYS_HYPHA, options(nostack));
    (x0, x1)
}

/// A block of memory that is an open file: `size` bytes, up to 128 MiB, all of it
/// there and zeroed, or 0 to give it its size once with t_wstat. `flags`:
/// T_HANDLE_CLOSE_ON_EXEC or 0. Answers the fd, or a negative errno with nothing made.
#[inline(always)]
pub unsafe fn t_waterhole(size: u64, flags: u64) -> i64 {
    let mut x0 = size as i64;
    asm!(svc!(), inlateout("x0") x0, in("x1") flags,
         in("x8") T_SYS_WATERHOLE, options(nostack));
    x0
}

/// One file of an offer: `rights` (T_RIGHT_*) is the most the other side may have.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct TOfferFile {
    pub fd: u32,
    pub rights: u32,
}

/// One file of a claim: what is accepted, overwritten with what is there.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct TClaimFile {
    /// T_OFFER_*: those accepted, then the one it is.
    pub kinds: u32,
    /// T_RIGHT_*: those wanted, then those that were offered.
    pub rights: u32,
    /// The largest size accepted, then its size.
    pub size: u64,
    /// 0, then the new fd or -1.
    pub fd: i32,
    pub reserved: u32,
}
const _: () = assert!(core::mem::size_of::<TOfferFile>() == 8);
const _: () = assert!(core::mem::size_of::<TClaimFile>() == 24);

pub const T_OFFER_HYPHA: u32     = 1;
pub const T_OFFER_WATERHOLE: u32 = 2;
/// t_claim's flag that ends an offer: alone, with no files.
pub const T_CLAIM_DROP: u64      = 2;

/// Offer open files (1 to 256: hypha ends and waterholes, from handles with
/// T_RIGHT_TRANSFER) to whoever holds the other end of `end`. Answers the number that
/// t_claim takes, or a negative errno with nothing offered. The offer ends unclaimed
/// when this process closes its last handle to `end` or exits.
///
/// # Safety
/// `files` must be valid for reads of `count` entries.
#[inline(always)]
pub unsafe fn t_offer(end: i64, files: *const TOfferFile, count: usize) -> i64 {
    let mut x0 = end;
    asm!(svc!(), inlateout("x0") x0, in("x1") files, in("x2") count, in("x3") 0u64,
         in("x8") T_SYS_OFFER, options(nostack));
    x0
}

/// Take the files of offer `number` that waits at `end`, all or none. Each entry says
/// what is accepted and is overwritten with what is there and the new fd, which has
/// exactly the rights asked for. `flags`: T_HANDLE_CLOSE_ON_EXEC or 0; or T_CLAIM_DROP
/// with a null `files` and a `count` of 0, which ends the offer. Answers 0, or a
/// negative errno with the offer still waiting.
///
/// # Safety
/// `files` must be valid for reads and writes of `count` entries.
#[inline(always)]
pub unsafe fn t_claim(end: i64, number: i64, files: *mut TClaimFile, count: usize,
                      flags: u64) -> i64 {
    let mut x0 = end;
    asm!(svc!(), inlateout("x0") x0, in("x1") number, in("x2") files, in("x3") count,
         in("x4") flags, in("x8") T_SYS_CLAIM, options(nostack));
    x0
}

/// Map `length` bytes of a waterhole's own memory from `offset`, read-only (`prot` 1)
/// or, through an fd with the write right, read-write (3). Answers the address, or a
/// negative errno. t_burrow_detach undoes it, whole; it outlives the fd.
#[inline(always)]
pub unsafe fn t_map_shared(fd: i64, offset: u64, length: u64, prot: u64) -> i64 {
    let mut x0 = fd;
    asm!(svc!(), inlateout("x0") x0, in("x1") offset, in("x2") length, in("x3") prot,
         in("x4") T_BURROW_MAP_SHARED, in("x5") 0u64,
         in("x8") T_SYS_BURROW_MAP_FILE, options(nostack));
    x0
}

/// Duplicate a descriptor with the requested subset of its current rights.
/// The caller must keep oldfd live through this call; success owns a new fd.
#[inline(always)]
pub unsafe fn t_dup(oldfd: i64, rights: u32) -> i64 {
    let mut result = oldfd;
    asm!(svc!(), inlateout("x0") result, in("x1") rights as u64,
         in("x8") T_SYS_DUP, options(nostack));
    result
}

// t_read — read up to `len` bytes from `fd` into `buf`. Returns:
//   > 0  : bytes actually read (may be < len; caller loops for full reads)
//   = 0  : EOF (peer closed write side)
//   < 0  : error (-1 on invalid fd / bad buf / fault)
//
// A file whose bytes are stored is read to `len` or its end. A pipe, a
// terminal, a socket or a served file gives what it has: loop for more.
//
// Safety: caller must ensure `buf` points to at least `len` writable
// bytes in valid user-VA memory.
#[inline(always)]
pub unsafe fn t_read(fd: i64, buf: *mut u8, len: usize) -> i64 {
    let mut x0: i64 = fd;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") buf as u64,
        in("x2") len as u64,
        in("x8") T_SYS_READ,
        options(nostack)
    );
    x0
}

// t_write — write up to `len` bytes from `buf` to `fd`. Returns:
//   > 0  : bytes actually written (may be < len)
//   = 0  : peer's read side closed (EOF on write)
//   < 0  : error (-1)
//
// Safety: caller must ensure `buf` points to at least `len` readable
// bytes in valid user-VA memory.
#[inline(always)]
pub unsafe fn t_write(fd: i64, buf: *const u8, len: usize) -> i64 {
    let mut x0: i64 = fd;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") buf as u64,
        in("x2") len as u64,
        in("x8") T_SYS_WRITE,
        options(nostack)
    );
    x0
}

// pollfd — userspace ABI of SYS_POLL. The kernel struct pollfd is
// `{ i32 fd; i16 events; i16 revents }` (8 bytes). `#[repr(C)]` pins
// the layout; the static asserts in <thylacine/poll.h> pin the kernel
// side. fd is an i32 handle index; events is a bitmask of T_POLL*;
// revents is kernel-filled.
#[repr(C)]
#[derive(Copy, Clone, Default, Debug)]
pub struct TPollFd {
    pub fd: i32,
    pub events: i16,
    pub revents: i16,
}

// t_poll — block until at least one of `fds` (a slice of `TPollFd`)
// becomes ready, or `timeout_ms` elapses. `timeout_ms`:
//   < 0 → block indefinitely (poll(-1));
//   = 0 → return immediately after the first scan (non-blocking probe);
//   > 0 → block for at most `timeout_ms` milliseconds.
//
// Returns the number of pollfds with `revents != 0` (≥ 0), or -1 on
// error (nfds > 1024, or fds points outside user-VA), or -T_E_NOMEM for
// more than 64 without kernel memory.
//
// `nfds` is bounded by the kernel at POLL_MAX_NFDS (1024). The kernel
// writes `revents` back to each pollfd in `fds` in place.
//
// Safety: `fds` must point to `nfds` writable `TPollFd` records in
// valid user-VA memory.
#[inline(always)]
pub unsafe fn t_poll(fds: *mut TPollFd, nfds: usize, timeout_ms: i32) -> i64 {
    let mut x0: i64 = fds as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") nfds as u64,
        in("x2") timeout_ms as i64 as u64,
        in("x8") T_SYS_POLL,
        options(nostack)
    );
    x0
}

// t_note_open — mint a fresh handle on the calling Proc's note Spoor.
// Idempotent: every call returns a new fd against the same per-Proc
// queue. Reads from the fd yield TNoteRecord (32 bytes each); poll
// integrates via POLLIN iff the queue holds at least one entry the
// calling Thread's mask permits.
//
// Returns the new fd (>= 0) on success, -1 on handle-table-full or
// devnotes_open failure.
#[inline(always)]
pub unsafe fn t_note_open() -> i64 {
    let mut x0: i64;
    asm!(
        svc!(),
        lateout("x0") x0,
        in("x8") T_SYS_NOTE_OPEN,
        options(nostack)
    );
    x0
}

// t_postnote — post a note to a Proc. `pid` is the target's pid, OR
// `T_POSTNOTE_SELF_PID` (== 0) for self-post; the kernel rewrites
// pid == 0 to the caller's own pid. `name_va` is a user-VA pointer to
// `name_len` printable [0x20..0x7e] bytes; NUL terminator is NOT
// required (`name_len` is authoritative). Permission gate: caller
// must be self OR the target's parent.
//
// Returns 0 on success, else a negative errno: -T_E_SRCH no such Proc,
// -T_E_ACCES not the caller's child, -T_E_AGAIN the target's queue is full,
// -T_E_INVAL a name no program may post, -T_E_FAULT an unreadable name. A
// self-post of `snare:segv`/`bus`/`ill`/`fpe`/`abort` does not return: the
// kernel ends the caller with that snare.
//
// Safety: `name_va` must point to `name_len` readable bytes in user-
// VA memory.
#[inline(always)]
pub unsafe fn t_postnote(pid: i64, name_va: *const u8, name_len: usize) -> i64 {
    let mut x0: i64 = pid;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") name_va as u64,
        in("x2") name_len as u64,
        in("x8") T_SYS_POSTNOTE,
        options(nostack)
    );
    x0
}

// t_postnote_tid -- post a note at one thread of the caller's own Proc; `tid` 0
// is the caller. Only that thread takes it, and a masked note stays pending on
// it. `kill` and a self-chosen snare death end the whole Proc.
//
// Returns 0 on success, else a negative errno: -T_E_SRCH the Proc holds no such
// thread, -T_E_INVAL a name no program may post, -T_E_FAULT an unreadable name,
// -T_E_AGAIN a Proc reading its notes from an fd with a full queue.
//
// Safety: `name_va` must point to `name_len` readable bytes in user-VA memory.
#[inline(always)]
pub unsafe fn t_postnote_tid(tid: i64, name_va: *const u8, name_len: usize) -> i64 {
    let mut x0: i64 = tid;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") name_va as u64,
        in("x2") name_len as u64,
        in("x8") T_SYS_POSTNOTE_TID,
        options(nostack)
    );
    x0
}

// t_note_dispose -- write the calling Proc's row for one note. The first call
// makes the table govern the Proc until its next exec: a note whose row is
// default gets the kernel's default and never reaches the handler.
//
// Returns 0, or:
// -T_E_INVAL a name with no row (a name the kernel does not know, `kill`), an
//            unknown disposition or flag, a flag on a row that is not caught,
//            or a caught row with neither a handler nor a notes fd to take it.
// -T_E_NOMEM the table could not be allocated.
//
// Safety: `name_va` must point to `name_len` readable bytes in user-VA memory.
#[inline(always)]
pub unsafe fn t_note_dispose(name_va: *const u8, name_len: usize, disposition: u64, flags: u64) -> i64 {
    let mut x0: i64 = name_va as i64;
    asm!(
        "svc #0",
        inlateout("x0") x0,
        in("x1") name_len as u64,
        in("x2") disposition,
        in("x3") flags,
        in("x8") T_SYS_NOTE_DISPOSE,
        options(nostack)
    );
    x0
}

// t_note_wait — wait for a note under a mask of the call's own
// (T_NOTE_WAIT_SUSPEND: `set` the mask, `record` null, `timeout_ns` < 0), or take
// one with no handler (T_NOTE_WAIT_TAKE: `set` a take word, `record` a TNoteRecord
// or null, `timeout_ns` < 0 for none and 0 to poll).
//
// Returns 0 on a take. -T_E_INTR when a caught note outside the wait's set ran its
// handler or is about to; -T_E_AGAIN when the timeout passed; -T_E_INVAL for a form
// or word it does not name; -T_E_FAULT for a bad `record`, and the note stays queued.
//
// Safety: `record` is either null OR points to a writable TNoteRecord in user-VA
// memory.
#[inline(always)]
pub unsafe fn t_note_wait(how: u64, set: u64, record: *mut TNoteRecord, timeout_ns: i64) -> i64 {
    let mut x0: i64 = how as i64;
    asm!(
        "svc #0",
        inlateout("x0") x0,
        in("x1") set,
        in("x2") record as u64,
        in("x3") timeout_ns,
        in("x8") T_SYS_NOTE_WAIT,
        options(nostack)
    );
    x0
}

// t_note_poll -- t_note_wait's third form (T_NOTE_WAIT_POLL): poll `nfds` records
// under the note mask `mask`, with no window between the mask and the wait.
// `timeout_ns` < 0 waits without end, 0 does not wait. The caller's mask is back
// when it returns.
//
// Returns the count of ready fds, 0 at the deadline; -T_E_INTR when a caught note the
// mask admits ended it, whose handler has run; -T_E_INVAL, -T_E_FAULT as t_poll.
//
// Safety: `fds` must point to `nfds` writable TPollFd records in user-VA memory.
#[inline(always)]
pub unsafe fn t_note_poll(mask: u64, fds: *mut TPollFd, nfds: usize, timeout_ns: i64) -> i64 {
    let mut x0: i64 = T_NOTE_WAIT_POLL as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") mask,
        in("x2") fds as u64,
        in("x3") timeout_ns,
        in("x4") nfds as u64,
        in("x8") T_SYS_NOTE_WAIT,
        options(nostack)
    );
    x0
}

// t_notify -- register the Proc's note handler, or take it back with 0. The kernel
// enters it on the user stack with x0 = the note's name, x1 = its argument and x2 = its
// row's flags, and it ends with SYS_NOTED. With no table (t_note_dispose) it catches
// every note.
//
// Returns 0, or -1 for an address that is none of the caller's or not 4-aligned.
//
// Safety: `handler_va` must be a function that ends with SYS_NOTED and touches nothing
// that the code it interrupts may hold.
#[inline(always)]
pub unsafe fn t_notify(handler_va: u64) -> i64 {
    let mut x0: i64 = handler_va as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x8") T_SYS_NOTIFY,
        options(nostack)
    );
    x0
}

// t_note_mask — swap the calling Thread's note_mask. `new_mask` is the
// new mask (bit set = defer that note); if `old_mask_out_va` is
// non-null, the previous mask is written there. Bits outside
// `T_NOTE_MASK_SUPPORTED` are tolerated (set but unused).
//
// Returns 0 on success, -1 on `old_mask_out_va` non-null but
// outside user-VA / unmapped at store time.
//
// Safety: `old_mask_out_va` is either null OR points to a writable u64
// in user-VA memory.
#[inline(always)]
pub unsafe fn t_note_mask(new_mask: u64, old_mask_out_va: *mut u64) -> i64 {
    let mut x0: i64 = new_mask as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") old_mask_out_va as u64,
        in("x8") T_SYS_NOTE_MASK,
        options(nostack)
    );
    x0
}

// t_mount — graft `source_spoor_fd`'s tree onto the mount-point directory named
// by the absolute `path` (`path_len` bytes) in the calling Proc's territory
// (stalk-2: path-keyed; was an abstract target_path_id). The kernel `stalk`s
// `path` to the mount point's (dc, devno, qid.path) identity. `flags` is a
// bitmask of T_MREPL / T_MBEFORE / T_MAFTER / T_MCREATE / T_MNOEXEC /
// T_MPHENO_LINUX; bits outside that union are rejected. The mount point MUST
// EXIST and be of the source's type (a directory over a directory, a file over
// a file), and at a file only T_MREPL is accepted.
//
// Returns 0 on success, or one -errno per refusal (ERRORS.md "Mount and
// unmount"):
//   - -22 (EINVAL): an empty, over-long or NUL-embedded path; flags with bits
//     outside the supported set, or more than one of T_MREPL / T_MBEFORE /
//     T_MAFTER
//   - -14 (EFAULT): a path the kernel cannot read
//   - the resolver's -errno for a point that does not resolve (a trailing '/'
//     on a point that is not a directory is unresolvable)
//   - -9 (EBADF): source_spoor_fd is not a live KOBJ_SPOOR handle, or lacks
//     RIGHT_READ
//   - -20 (ENOTDIR): Plan 9's Emount (ARCH 9.6.1)
//   - -40 (ELOOP): the mount would close a cycle in the mount graph (I-3)
//   - -28 (ENOSPC): the territory mount table is full
//   - -12 (ENOMEM): the kernel could not allocate the mount's entries; the
//     namespace is unchanged
//
// The flags' width and the handle index's range are judged before the mount
// point is resolved, everything else after it (ERRORS.md "Mount and unmount").
#[inline(always)]
pub unsafe fn t_mount(path: *const u8, path_len: usize,
                      source_spoor_fd: i64, flags: u32) -> i64 {
    let mut x0: i64 = path as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") path_len as u64,
        in("x2") source_spoor_fd,
        in("x3") flags as u64,
        in("x8") T_SYS_MOUNT,
        options(nostack)
    );
    x0
}

// t_unmount — remove the mount entry whose mount-point identity matches the
// absolute `path` (`path_len` bytes) in the calling Proc's territory. Returns
// 0 on success, -EINVAL if no entry matches, or the resolver's -errno. Drops
// the per-entry Spoor refcount; the Spoor's Dev close runs if this was the
// last ref.
#[inline(always)]
pub unsafe fn t_unmount(path: *const u8, path_len: usize) -> i64 {
    let mut x0: i64 = path as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") path_len as u64,
        in("x8") T_SYS_UNMOUNT,
        options(nostack)
    );
    x0
}

// t_chroot — replace the calling Proc's Territory root_spoor with
// `spoor_fd`'s tree (atomic spoor_ref / spoor_clunk-displaced under
// the territory lock). Plan 9 chroot semantics; intended for the
// initial chroot. Idempotent on same-spoor.
//
// Returns 0 on success, -1 on:
//   - spoor_fd not a KOBJ_SPOOR or out-of-range
//   - missing RIGHT_READ on the source
#[inline(always)]
pub unsafe fn t_chroot(spoor_fd: i64) -> i64 {
    let mut x0: i64 = spoor_fd;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x8") T_SYS_CHROOT,
        options(nostack)
    );
    x0
}

// t_pivot_root — long-running-Proc root swap. Mirrors Linux
// pivot_root(2) minus the put_old argument: under the Proc's territory
// lock, swap root_spoor to `new_root_fd`'s tree and unref the
// displaced root. Distinct from t_chroot for audit-trackability and
// semantic clarity (joey uses this post-mount-bind to flip from
// devramfs to the disk-backed Stratum FS).
//
// Returns 0 on success, -1 on:
//   - new_root_fd not a KOBJ_SPOOR / out-of-range
//   - missing RIGHT_READ on the source
#[inline(always)]
pub unsafe fn t_pivot_root(new_root_fd: i64) -> i64 {
    let mut x0: i64 = new_root_fd;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x8") T_SYS_PIVOT_ROOT,
        options(nostack)
    );
    x0
}

/// t_attach_9p -- drive a 9P attach over a byte-pipe PAIR (SYS_ATTACH_9P):
/// `tx_fd` carries client->server bytes (needs RIGHT_WRITE), `rx_fd`
/// server->client bytes (needs RIGHT_READ) -- two Plan 9 pipes from `t_pipe`
/// with the matching ends handed to the server (the stub-driver shape), or one
/// duplex Spoor passed as both. The kernel runs Tversion + Tattach (asserting
/// the caller's kernel-stamped principal as `n_uname`; the value passed here
/// is vestigial) and returns a KOBJ_SPOOR rooting the attached tree
/// (R|W|TRANSFER). `flags` is 0 or any of [`T_ATTACH_9P_CAPE`] and
/// [`T_ATTACH_9P_REMOTE`]; unknown bits reject.
/// The attach holds its own refs on both transport Spoors, so the pipe fds may
/// be closed afterwards. Returns the new fd (>= 0) or -1.
#[inline(always)]
pub unsafe fn t_attach_9p(tx_fd: i64, rx_fd: i64, aname: *const u8, aname_len: usize,
                          n_uname: u64, flags: u64) -> i64 {
    let mut x0: i64 = tx_fd;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") rx_fd as u64,
        in("x2") aname as u64,
        in("x3") aname_len as u64,
        in("x4") n_uname,
        in("x5") flags,
        in("x8") T_SYS_ATTACH_9P,
        options(nostack)
    );
    x0
}

/// SYS_ATTACH_9P_SRV flags: the B1 per-attach loose mode (I-38 opt-in --
/// the caller asserts the single-writer premise for this attach;
/// cached-opens then serve full Larder-hint hits without the per-open
/// wire revalidation). docs/chase/B1-VOTE.md + the ARCH I-38 row.
pub const T_ATTACH_9P_LOOSE: u64 = 0x1;

/// SYS_ATTACH_9P flags: the identity cape (IDENTITY-DESIGN 3.2). Every file on
/// the session reports the attaching principal as owner and its primary group
/// as group, with the server's mode kept; the attach names no user, a create
/// leaves the server's group alone, and chown/chgrp are refused. For a server
/// whose ids are not Thylacine principals (Haul's npxf). SYS_ATTACH_9P_SRV
/// refuses it: over /srv the cape is the poster's ([`T_WALK_CREATE_DMSRVCAPE`]).
pub const T_ATTACH_9P_CAPE: u64 = 0x2;

/// SYS_ATTACH_9P flags: the remote declaration (HAUL-DESIGN 4.8). The attacher
/// declares that the session's transport leaves the machine; `/proc/<pid>/ns`
/// marks every mount whose source comes from the session ` remote`, and `ls`,
/// `stat`, `realm` and `ns` read it. The resolver reads it only to narrow: a
/// link the session serves resolves beneath its mount (DISTRO 4.6).
/// SYS_ATTACH_9P_SRV refuses it: over /srv the poster declares
/// ([`T_WALK_CREATE_DMSRVREMOTE`]).
pub const T_ATTACH_9P_REMOTE: u64 = 0x4;

/// t_attach_9p_srv -- drive a 9P attach over a byte-mode `/srv` connection
/// (16c; SYS_ATTACH_9P_SRV). `srv_fd` is a KOBJ_SPOOR CLIENT byte-conn from
/// open=connect on a byte-mode service (must carry R+W; the kernel 9P client
/// reads + writes the rings). The kernel runs Tversion + Tattach (substituting
/// the caller's principal_id for `n_uname`) and returns a KOBJ_SPOOR rooting
/// the attached tree (R|W|TRANSFER). `aname` is the server-side path /
/// capability string (<= SYS_ATTACH_ANAME_MAX; pass NULL+0 for the default
/// root). `flags` is 0 (strict close-to-open) or T_ATTACH_9P_LOOSE; unknown
/// bits reject, T_ATTACH_9P_CAPE and T_ATTACH_9P_REMOTE among them (over /srv
/// both are the poster's: a service posted DMSRVCAPE / DMSRVREMOTE marks every
/// attach over it). After a
/// successful attach the `srv_fd` handle may be closed -- the attach holds its
/// own ref and the rings are kernel_attached.
/// Returns the new fd (>= 0) or -1.
#[inline(always)]
pub unsafe fn t_attach_9p_srv(srv_fd: i64, aname: *const u8, aname_len: usize,
                              n_uname: u64, flags: u64) -> i64 {
    let mut x0: i64 = srv_fd;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") aname as u64,
        in("x2") aname_len as u64,
        in("x3") n_uname,
        in("x4") flags,
        in("x8") T_SYS_ATTACH_9P_SRV,
        options(nostack)
    );
    x0
}

// t_torpor_wait — futex-style wait-on-address.
//   addr_va    user-VA pointer to a 4-byte-aligned u32 (the futex word)
//   expected   compared under the kernel's bucket lock -- mismatch =>
//              return 0 immediately (value already changed)
//   timeout_us see T_TORPOR_TIMEOUT_INDEFINITE / T_TORPOR_MAX_TIMEOUT_US
//
// Returns 0 on success (woken OR value mismatch), or a negative
// errno per the kernel documentation:
//   -22 EINVAL    bad alignment / outside user VA / null Proc /
//                 timeout > TORPOR_MAX_TIMEOUT_US
//   -14 EFAULT    addr_va unmapped / permission-denied at load
//   -110 ETIMEDOUT timeout lapsed with no wake
//
// Safety: addr_va must point to a 4-byte-aligned writable u32 in
// user-VA memory.
#[inline(always)]
pub unsafe fn t_torpor_wait(addr_va: *const u32, expected: u32, timeout_us: i64) -> i64 {
    let mut x0: i64 = addr_va as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") expected as u64,
        in("x2") timeout_us as u64,
        in("x8") T_SYS_TORPOR_WAIT,
        options(nostack)
    );
    x0
}

// t_torpor_wake — wake up to `count` waiters on `addr_va`. Does NOT
// load the word; only hashes the address and walks the queue. count =
// u32::MAX is the wake-all pattern.
//
// Returns the number of waiters actually woken (>= 0), or -22 EINVAL
// on bad alignment / outside user VA.
//
// Safety: addr_va must point to a 4-byte-aligned writable u32 in
// user-VA memory.
#[inline(always)]
pub unsafe fn t_torpor_wake(addr_va: *const u32, count: u32) -> i64 {
    let mut x0: i64 = addr_va as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") count as u64,
        in("x8") T_SYS_TORPOR_WAKE,
        options(nostack)
    );
    x0
}

// t_thread_spawn — kernel-level thread spawn. The new Thread shares
// pgtable_root + ASID + handle table + Territory with the calling
// Proc; only the entry / stack / x0 arg / TPIDR_EL0 are fresh.
//
//   entry_va   EL0 PC where the new thread starts
//   sp_va      stack TOP (must be 16-byte aligned per AAPCS64)
//   arg        the new thread's x0 on first entry
//   tls_va     loaded into TPIDR_EL0 before eret (0 OK; the entry
//              function then has to set up its own TLS)
//
// Returns the new tid (positive int) on success, or a negative
// errno:
//   -22 EINVAL  bad alignment / out-of-bound entry_va / sp_va / tls_va
//   -12 ENOMEM  kstack alloc fail / Thread cache alloc fail
//
// Safety: The new thread runs in the calling Proc's address space.
// `entry_va`, `sp_va`, `tls_va` must point to user-VA memory the
// caller controls (the caller owns the stack lifetime; libthyla-rs
// does not allocate or free the stack).
// x4 = ptid_va (#112, CLONE_PARENT_SETTID): user-VA of a 4-byte word the
// kernel publishes the new tid into before the child runs, or 0 to opt out.
// Native callers that read the tid from the return value (see spawn_raw)
// pass 0; the pouch pthread layer passes &new->tid.
#[inline(always)]
pub unsafe fn t_thread_spawn(entry_va: u64, sp_va: u64, arg: u64, tls_va: u64,
                            ptid_va: u64) -> i64 {
    let mut x0: i64 = entry_va as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") sp_va,
        in("x2") arg,
        in("x3") tls_va,
        in("x4") ptid_va,
        in("x8") T_SYS_THREAD_SPAWN,
        options(nostack)
    );
    x0
}

// t_set_tid_address — install `tidptr` as the calling thread's
// clear-child-tid address. SYS_THREAD_EXIT will uaccess_store_u32(0)
// to `tidptr` + torpor_wake(UINT32_MAX). Returns the calling thread's
// tid (positive); never fails for a userspace caller. A null tidptr
// clears the registration (no clear-on-exit).
//
// Safety: `tidptr` must be either null OR point to a 4-byte-aligned
// writable u32 in user-VA memory that remains valid until the
// calling thread exits.
#[inline(always)]
pub unsafe fn t_set_tid_address(tidptr: *mut u32) -> i64 {
    let mut x0: i64 = tidptr as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x8") T_SYS_SET_TID_ADDRESS,
        options(nostack)
    );
    x0
}

// t_thread_exit — terminate the calling Thread. NEVER returns.
//
// Atomically: clear_child_tid hand-off (best-effort), THREAD_EXITING
// transition, last-thread-also-exits-the-Proc collapse, and yield.
// Userspace must treat any apparent return as a kernel bug.
#[inline(always)]
pub unsafe fn t_thread_exit() -> ! {
    asm!(
        svc_noreturn!(),
        in("x8") T_SYS_THREAD_EXIT,
        options(nostack, noreturn)
    );
}

// t_close — release the handle at `fd`. For KOBJ_SPOOR handles the
// kernel's release path routes through spoor_clunk (atomic refcount
// drop; sets pipe EOF + wakes the other side per P5-pipe-blocking).
// Returns 0 on success, -1 on invalid fd.
#[inline(always)]
pub unsafe fn t_close(fd: i64) -> i64 {
    let mut x0: i64 = fd;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x8") T_SYS_CLOSE,
        options(nostack)
    );
    x0
}

// =============================================================================
// P5-corvus-syscalls — v1.0 hardening syscalls.
// =============================================================================
//
// Implemented at P5-corvus-syscalls (commit 0db0dcf/d10d4ee). These five
// wrappers are the Rust mirror of the C-side stubs in
// usr/lib/libt/include/thyla/syscall.h. Used by /sbin/corvus (and any
// future security-sensitive daemon) at startup.

// t_mlockall — pin all currently-mapped and future-mapped pages so they
// cannot be evicted to swap or any future paging tier. `flags` is
// reserved at v1.0 (must be 0). Sets PROC_FLAG_MLOCKED on the Proc.
//
// Requires CAP_LOCK_PAGES in proc->caps. Returns 0 on success, -1 on
// missing cap or non-zero flags. Once set, the flag is permanent for
// the Proc's lifetime — there's no t_munlockall at v1.0.
#[inline(always)]
pub unsafe fn t_mlockall(flags: u64) -> i64 {
    let mut x0: i64 = flags as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x8") T_SYS_MLOCKALL,
        options(nostack)
    );
    x0
}

// t_set_dumpable — control core-dump permission for the calling Proc.
// One-way to 0: t_set_dumpable(0) sets PROC_FLAG_NODUMP (permanent);
// t_set_dumpable(1) on a Proc that already has the flag is REFUSED
// (kernel returns -1). Returns 0 on first successful set-to-0; -1 on
// any other input or attempted re-enable.
//
// THIS IS NOT ONLY ABOUT CORE DUMPS, and it is not forward-compat
// scaffolding (changed 2026-09-24, DEBUG-FS-DESIGN 3.2). The flag is the
// EXTRACTION seal: while set, every /proc/<pid> file that hands out something
// you hold -- environ, maps, ns, cwd, exe, cmdline, and reads of
// mem/regs/fpregs/kregs -- is refused to every OTHER Proc, a CAP_HOSTOWNER holder
// included. The calling Proc still reads its own. /proc/<pid>/status, sched and
// imperium are NOT sealed, deliberately -- they are the kernel's record ABOUT a
// Proc, and an audited Proc must not be able to switch off the audit.
//
// It does NOT stop a peer that may still DRIVE you: a debugger that can attach
// and write your registers can make you disclose yourself. Guarding a secret
// takes t_set_traceable(0) as well -- both, as corvus and login do.
//
// So calling this is choosing PERMANENT opacity of your image to the rest of
// the machine, irreversibly and with no capability required. That is usually what a hardening sequence wants; make sure it is
// what YOU want. Core dumps do not exist at v1.0, and when they land the
// dump path must refuse a Proc with NODUMP set as well.
#[inline(always)]
pub unsafe fn t_set_dumpable(dumpable: u64) -> i64 {
    let mut x0: i64 = dumpable as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x8") T_SYS_SET_DUMPABLE,
        options(nostack)
    );
    x0
}

// t_set_traceable — the CONTROL seal (DEBUG-FS-DESIGN 3.2). t_set_traceable(0)
// sets PROC_FLAG_NOTRACE: every debugger is refused -- CAP_HOSTOWNER and
// CAP_DEBUG included -- at attach, step, breakpoints, wait, kregs, kstack and
// mem/regs/fpregs in both directions. A debugger that attached BEFORE the call
// keeps its slot's run-control verbs, so seal before the Proc is exposed.
// Ungated and one-way: t_set_traceable(1) on a sealed Proc is REFUSED.
// Guarding a secret takes t_set_dumpable(0) as well.
#[inline(always)]
pub unsafe fn t_set_traceable(traceable: u64) -> i64 {
    let mut x0: i64 = traceable as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x8") T_SYS_SET_TRACEABLE,
        options(nostack)
    );
    x0
}

// t_explicit_bzero — compiler-barrier'd memset to zero of `len` bytes at
// `buf`. The kernel performs a per-byte uaccess_store_u8 loop which the
// optimizer cannot elide. Returns 0 on success, -1 on validation
// failure (buf in kernel-VA, len > SYS_RW_STACK, mid-stream fault).
//
// Use this for in-RAM secrets immediately after they're consumed —
// passphrase buffers, derived KEKs, unwrapped DEKs. Without it, the
// compiler's dead-store elimination can remove a plain `*buf = 0; *buf
// = 0; ...` loop entirely.
//
// Safety: caller must ensure `buf` points to at least `len` writable
// bytes in valid user-VA memory.
#[inline(always)]
pub unsafe fn t_explicit_bzero(buf: *mut u8, len: usize) -> i64 {
    let mut x0: i64 = buf as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") len as u64,
        in("x8") T_SYS_EXPLICIT_BZERO,
        options(nostack)
    );
    x0
}

// t_getrandom — read `len` random bytes into `buf` from the kernel
// CSPRNG. `flags` is reserved at v1.0 (must be 0). Caller must hold
// CAP_CSPRNG_READ. Per-call cap is SYS_RW_STACK (4 KiB) at v1.0.
//
// Returns `len` on success, -1 on cap missing / non-zero flags /
// oversized len / mid-stream uaccess fault. The kernel CSPRNG is
// seeded from ARM RNDR at boot; if RNDR is unavailable or returns
// failure, getrandom returns -1 (caller must NOT proceed with
// guessable entropy).
//
// On mid-stream uaccess failure (kernel/syscall.c::sys_getrandom_handler
// per R15-d F237 close), the kernel best-effort zeros the partial range
// before returning -1, so a caller seeing -1 should still NOT trust the
// buffer's prior contents.
//
// Safety: caller must ensure `buf` points to at least `len` writable
// bytes in valid user-VA memory + hold CAP_CSPRNG_READ.
#[inline(always)]
pub unsafe fn t_getrandom(buf: *mut u8, len: usize, flags: u64) -> i64 {
    let mut x0: i64 = buf as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") len as u64,
        in("x2") flags,
        in("x8") T_SYS_GETRANDOM,
        options(nostack)
    );
    x0
}

// =============================================================================
// P5-corvus-srv-impl-b3b — /srv service syscall wrappers.
// =============================================================================
//
// Used by corvus (server side) and joey (client side) to consume the
// kernel-owned /srv transport landed at P5-corvus-srv-impl-a/-b2.

// TSrvPeerInfo — SYS_SRV_PEER's writeback buffer. Layout pinned by
// kernel-side struct srv_peer_info (kernel/include/thylacine/syscall.h)
// to a fixed 40-byte ABI record (A-1a appended the identity block after
// `alive`). Repr-C + the kernel's static asserts pin both sides.
//   principal_id : peer's durable identity; PRINCIPAL_NONE when alive == 0
//   primary_gid  : peer's primary group; GID_NONE when alive == 0
//   flags        : cfg-3 — bit 0 (T_SRV_PEER_FLAG_CONSOLE_RENDERER) = the
//                  peer holds the LIVE console-renderer role (the tapestryd
//                  apply-authority gate's admitted set); N-3a-3 — bit 1
//                  (T_SRV_PEER_FLAG_CONSOLE_OWNER) = the peer's session OWNS
//                  the console (NOCTURNE.md 6.8, "the person at the keyboard").
//                  Both 0 when alive == 0. Append-only: scan by bit,
//                  unknown-clear = absent.
#[repr(C)]
#[derive(Copy, Clone, Default, Debug)]
pub struct TSrvPeerInfo {
    pub stripes: u64,
    pub caps: u64,
    pub console: u32,
    pub alive: u32,
    pub principal_id: u32,
    pub primary_gid: u32,
    pub flags: u32,
    /// V-4a-0b: the peer's pid; 0 when `alive == 0` (fills the former reserved
    /// pad -- same size + offsets, so this is an append-in-place). The diorama
    /// resolves `/proc/self/*` through it: `stripes` is an opaque tag with no
    /// userspace pid mapping.
    pub pid: u32,
}
const _: () = assert!(core::mem::size_of::<TSrvPeerInfo>() == 40);

// cfg-3 + N-3a-3: TSrvPeerInfo.flags bits (append-only; mirror the kernel's
// SRV_PEER_FLAG_* in <thylacine/syscall.h>).
pub const T_SRV_PEER_FLAG_CONSOLE_RENDERER: u32 = 1 << 0;
// The peer's session currently OWNS the console (the foreground session, "the
// person at the keyboard") -- NOCTURNE.md 6.8's sink-authority axis. Distinct
// from `console` (console-ATTACHMENT, I-27 corvus-only).
pub const T_SRV_PEER_FLAG_CONSOLE_OWNER: u32 = 1 << 1;

// t_srv_accept — block until a client connects, return the server-side
// endpoint as a KObj_Spoor handle (byte I/O — plain t_read/t_write). The
// handshake (Tversion + Tattach + Twalk + Tlopen) was driven by the
// kernel before the client's SYS_SRV_CONNECT returned, so the very first
// t_read on the returned handle observes a fully-attached client.
//
// Each accepted connection has its own kernel-stamped peer identity;
// fetch it via t_srv_peer on the returned handle. The Spoor returned is
// transferable (KObj_Spoor) — corvus can hand it to a worker thread once
// concurrency lands at v1.x. At v1.0 corvus serves all conns single-
// threaded via t_poll.
//
// Returns the connection Spoor fd (>=0) on success, -T_E_INTR when a caught note
// ended the wait, -T_E_AGAIN on a listener that does not wait (t_set_nonblock) when no
// client stands there, -1 on:
//   - service_handle is not a KObj_Srv listener
//   - listener torn down (poster exited / unposted)
#[inline(always)]
pub unsafe fn t_srv_accept(service_handle: i64) -> i64 {
    let mut x0: i64 = service_handle;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x8") T_SYS_SRV_ACCEPT,
        options(nostack)
    );
    x0
}

// t_srv_peer — read the kernel-stamped peer identity of a /srv
// connection into `out`. The fields are:
//   - stripes : the peer Proc's identity tag (immutable by-value capture
//               at mint; 0 means "the peer never had stripes assigned" —
//               unreachable at v1.0).
//   - caps    : the peer's LIVE capability set (looked up under the
//               proc table lock at call time). If the peer Proc has
//               exited/been reaped (`alive == 0`), caps is 0.
//   - console : 1 iff the peer was console-attached at mint (immutable).
//   - alive   : 1 iff an ALIVE Proc still carries this stripes value at
//               call time, else 0. Use this to decide whether to honor
//               caps; an alive==0 peer's caps is fail-closed.
//
// Refuses any caller whose stripes differ from the connection's poster
// (the gate prevents a non-server Proc from reading peer identity off a
// connection it just SYS_SRV_ACCEPT'd onto someone else's listener —
// which can't happen at v1.0 but is structurally pinned).
//
// Returns 0 on success, -1 on bad handle / wrong kind / SrvConn
// gate violation / bad user-VA.
//
// Safety: `out` must point to a writable TSrvPeerInfo (40 bytes) in
// valid user-VA memory.
#[inline(always)]
pub unsafe fn t_srv_peer(connection_handle: i64, out: *mut TSrvPeerInfo) -> i64 {
    let mut x0: i64 = connection_handle;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") out as u64,
        in("x8") T_SYS_SRV_PEER,
        options(nostack)
    );
    x0
}

// t_srv_peer_child — the same record, of a living direct child of the
// connection's peer, named by the pid the peer knows it by. For the service's
// poster only. `stripes` is the child's; `console` says whether the child is
// console-attached now.
//
// Returns 0, or -EACCES (the caller may not make out clearances,
// T_CAP_GRANT_CLEARANCE), -EBADF (no connection of a service this process posted),
// -ESRCH (no such living child, or the peer is gone), -EINVAL, -EFAULT.
//
// Safety: `out` must point to a writable TSrvPeerInfo.
#[inline(always)]
pub unsafe fn t_srv_peer_child(connection_handle: i64, child_pid: u32, out: *mut TSrvPeerInfo) -> i64 {
    let mut x0: i64 = connection_handle;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") child_pid as u64,
        in("x2") out as u64,
        in("x8") T_SYS_SRV_PEER_CHILD,
        options(nostack)
    );
    x0
}

/// The memory account call, docs/SHARED-MEMORY-ACCOUNTING.md section 13. `rec` carries
/// the record both ways. Returns 0 or a negated errno.
///
/// # Safety
/// `rec` must be valid for `rec_size` bytes of reads and writes.
#[inline(always)]
pub unsafe fn t_account(handle: i64, op: u64, rec: *mut u8, rec_size: u64) -> i64 {
    let mut x0: i64 = handle;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") op,
        in("x2") rec as u64,
        in("x3") rec_size,
        in("x8") T_SYS_ACCOUNT,
        options(nostack)
    );
    x0
}

/// Reads the account `handle` names into `q`, with `expected` its incarnation, or the
/// caller's own with `ACCOUNT_SELF` and 0. Returns 0 or a negated errno.
pub fn t_account_query_of(handle: i32, expected: u64, q: &mut account::AccountQuery) -> i64 {
    let size = core::mem::size_of::<account::AccountQuery>();
    *q = account::AccountQuery::default();
    q.h.version = account::ACCOUNT_VERSION;
    q.h.size = size as u32;
    q.h.incarnation = expected;
    let rec = q as *mut account::AccountQuery as *mut u8;
    // SAFETY: rec is the whole of an exclusively borrowed record of that size.
    unsafe { t_account(handle as i64, account::ACCOUNT_QUERY as u64, rec, size as u64) }
}

/// The same with the fid slots and the room of each class behind it.
pub fn t_account_query3_of(handle: i32, expected: u64, q: &mut account::AccountQuery3) -> i64 {
    let size = core::mem::size_of::<account::AccountQuery3>();
    *q = account::AccountQuery3::default();
    let h = &mut q.q.q.h;
    h.version = account::ACCOUNT_QUERY_VERSION3;
    h.size = size as u32;
    h.incarnation = expected;
    let rec = q as *mut account::AccountQuery3 as *mut u8;
    // SAFETY: rec is the whole of an exclusively borrowed record of that size.
    unsafe { t_account(handle as i64, account::ACCOUNT_QUERY as u64, rec, size as u64) }
}

/// A handle on the caller's own account that can be queried and polled and nothing else. Returns
/// it or a negated errno, and writes the account's incarnation, which a query through it names.
/// It is ready until it is first queried, so to query and then to wait misses nothing.
pub fn t_account_watch(incarnation: &mut u64) -> i64 {
    let size = core::mem::size_of::<account::AccountWatchRec>();
    let mut r = account::AccountWatchRec::default();
    r.h.version = account::ACCOUNT_VERSION;
    r.h.size = size as u32;
    let rec = &mut r as *mut account::AccountWatchRec as *mut u8;
    // SAFETY: rec is the whole of a local record of that size.
    let h = unsafe { t_account(account::ACCOUNT_SELF as i64, account::ACCOUNT_WATCH as u64, rec, size as u64) };
    if h >= 0 {
        *incarnation = r.h.incarnation;
    }
    h
}

/// Reads the caller's own account into `q`. Returns 0 or a negated errno.
pub fn t_account_query(q: &mut account::AccountQuery) -> i64 {
    t_account_query_of(account::ACCOUNT_SELF, 0, q)
}

/// Makes a child of the account `parent` names, with `expected` its incarnation, or of the
/// caller's own with `ACCOUNT_SELF` and 0. Returns the child's control handle or a negated
/// errno, and writes its incarnation to `created`. From then on nobody can debug the caller,
/// as after `t_set_traceable(0)`.
pub fn t_account_child(parent: i32, expected: u64, created: &mut u64) -> i64 {
    let size = core::mem::size_of::<account::AccountChildRec>();
    let mut r = account::AccountChildRec::default();
    r.h.version = account::ACCOUNT_VERSION;
    r.h.size = size as u32;
    r.h.incarnation = expected;
    let rec = &mut r as *mut account::AccountChildRec as *mut u8;
    // SAFETY: rec is the whole of a local record of that size.
    let h = unsafe { t_account(parent as i64, account::ACCOUNT_CHILD as u64, rec, size as u64) };
    if h >= 0 {
        *created = r.created;
    }
    h
}

/// Replaces the limit vector of the account a control handle names, whose incarnation is
/// `expected`. Returns 0 or a negated errno.
pub fn t_account_set_limits(
    handle: i32,
    expected: u64,
    limit: &[u64; account::ACCOUNT_CLASSES],
) -> i64 {
    let size = core::mem::size_of::<account::AccountLimitsRec>();
    let mut r = account::AccountLimitsRec { limit: *limit, ..Default::default() };
    r.h.version = account::ACCOUNT_VERSION;
    r.h.size = size as u32;
    r.h.incarnation = expected;
    let rec = &mut r as *mut account::AccountLimitsRec as *mut u8;
    // SAFETY: rec is the whole of a local record of that size.
    unsafe { t_account(handle as i64, account::ACCOUNT_SET_LIMITS as u64, rec, size as u64) }
}

fn voucher_op(op: u32, payer: i32, expected: u64, r: &mut account::AccountVoucherRec) -> i64 {
    let size = core::mem::size_of::<account::AccountVoucherRec>();
    r.h.version = account::ACCOUNT_VERSION;
    r.h.size = size as u32;
    r.h.incarnation = expected;
    let rec = r as *mut account::AccountVoucherRec as *mut u8;
    // SAFETY: rec is the whole of an exclusively borrowed record of that size.
    unsafe { t_account(payer as i64, op as u64, rec, size as u64) }
}

/// Sets aside what one object of `bytes` takes, on the account `payer` names with `expected`
/// its incarnation, or on the caller's own with `ACCOUNT_SELF` and 0, for the server of the
/// connection behind `conn`: the caller's end of it, or any file of a 9P session over it.
/// Returns 0 or a negated errno, and writes the voucher's number to `id`.
pub fn t_voucher_create(payer: i32, expected: u64, conn: i32, bytes: u64, id: &mut u64) -> i64 {
    let mut r = account::AccountVoucherRec { conn, cls: account::CLASS_ALLOC, bytes, ..Default::default() };
    let rc = voucher_op(account::VOUCHER_CREATE, payer, expected, &mut r);
    if rc == 0 {
        *id = r.id;
    }
    rc
}

/// Gives back what is left in voucher `id`. Returns 0 or a negated errno.
pub fn t_voucher_close(payer: i32, expected: u64, conn: i32, id: u64) -> i64 {
    let mut r = account::AccountVoucherRec { conn, id, ..Default::default() };
    voucher_op(account::VOUCHER_CLOSE, payer, expected, &mut r)
}

/// Allocates `size` bytes of `kind`, a weave or a GPU buffer, paid for by voucher `id` of the
/// connection whose server's end `conn` is. Returns the handle or a negated errno, with the
/// reason in `out`.
pub fn t_allocate_funded(conn: i32, kind: u32, id: u64, size: u64, rights: u32,
                         out: &mut account::AccountOutcome) -> i64 {
    let bytes = core::mem::size_of::<account::AccountFundRec>();
    let mut r = account::AccountFundRec { conn, kind, rights, id, size, ..Default::default() };
    r.h.version = account::ACCOUNT_VERSION;
    r.h.size = bytes as u32;
    let rec = &mut r as *mut account::AccountFundRec as *mut u8;
    // SAFETY: rec is the whole of a local record of that size.
    let rc = unsafe {
        t_account(account::ACCOUNT_SELF as i64, account::ALLOCATE_FUNDED as u64, rec, bytes as u64)
    };
    *out = r.out;
    rc
}

// =============================================================================
// P5-corvus-srv-impl-b3a — t_spawn_with_perms.
// =============================================================================
//
// SYS_SPAWN_WITH_PERMS extends SYS_SPAWN_FULL with a sixth argument
// `perm_flags` carrying T_SPAWN_PERM_* bits. The kernel stamps each set
// bit as the corresponding PROC_FLAG_* on the spawned child atomically
// inside the spawn thunk (BEFORE the child's exec_setup), so the child's
// very first user-mode instruction observes the final proc_flags.
//
// Any nonzero perm_flags bit requires the calling Proc to be console-
// attached. Designed for joey (the v1.0 console anchor): joey grants
// /sbin/corvus T_SPAWN_PERM_MAY_POST_SERVICE so corvus may call
// SYS_POST_SERVICE("corvus"). Bits are NOT propagated by rfork (the
// design's "kernel-stamped" gate, not a cap).
//
// Returns the child PID (>0) on success, -1 on:
//   - perm_flags has unknown bits
//   - any perm_flags bit set AND caller is not console-attached
//   - any condition that t_spawn_full would return -1 on
//
// Safety: `name` must point to `name_len` readable bytes; `fds` (if
// fd_count > 0) must point to `fd_count` u32 entries; all in valid
// user-VA.
#[inline(always)]
pub unsafe fn t_spawn_with_perms(name: *const u8, name_len: usize,
                                 fds: *const u32, fd_count: usize,
                                 cap_mask: u64, perm_flags: u64) -> i64 {
    let mut x0: i64 = name as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") name_len as u64,
        in("x2") fds as u64,
        in("x3") fd_count as u64,
        in("x4") cap_mask,
        in("x5") perm_flags,
        in("x8") T_SYS_SPAWN_WITH_PERMS,
        options(nostack)
    );
    x0
}

// =============================================================================
// P5-hostowner-b-b — t_cap_grant / t_cap_use.
// =============================================================================
//
// Userspace bridges to the kernel `cap` elevation device
// (CORVUS-DESIGN.md §5.5.1). The Dev write op (devcap_write) is the
// eventual production path via a future namespace-aware open; at v1.0
// we lack t_open, so the two writers reach the cores directly.
//
// t_cap_grant — register a pending grant for `target_stripes`. Caller
// must hold CAP_GRANT_HOSTOWNER. Returns 0 on success, -1 on gate fail /
// bad args / no living process with those stripes. At v1.0 only CAP_HOSTOWNER
// is grantable.
#[inline(always)]
pub unsafe fn t_cap_grant(cap_mask: u64, target_stripes: u64) -> i64 {
    let mut x0: i64 = cap_mask as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") target_stripes,
        in("x8") T_SYS_CAP_GRANT,
        options(nostack)
    );
    x0
}

// t_cap_use — redeem a pending grant for the caller's own stripes.
// Caller must hold PROC_FLAG_CONSOLE_ATTACHED and have a non-expired
// pending grant with matching cap_mask. On success, caller's caps gains
// `cap_mask`; the grant is consumed (one-shot). Returns 0 on success,
// -1 on gate fail / no pending grant / mismatch.
#[inline(always)]
pub unsafe fn t_cap_use(cap_mask: u64) -> i64 {
    let mut x0: i64 = cap_mask as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x8") T_SYS_CAP_USE,
        options(nostack)
    );
    x0
}

// t_cap_grant_clearance — register a pending CLEARANCE grant for
// `target_stripes` (the A-4a legate grant-side bridge; the analog of
// t_cap_grant). Caller must hold CAP_GRANT_CLEARANCE (corvus). `cap_mask` is a
// non-empty subset of CAP_GRANTABLE_CLEARANCE; `valid_for_ns` is the legate
// lifetime duration (0 = no time bound); `session_id` is corvus's audit tag
// (nonzero, fits u32). The target redeems via t_cap_use (SYS_CAP_USE) -> it
// becomes a legate root. Returns 0 on success, -1 on gate fail / bad args /
// no living process with those stripes.
#[inline(always)]
pub unsafe fn t_cap_grant_clearance(
    cap_mask: u64,
    target_stripes: u64,
    valid_for_ns: u64,
    session_id: u64,
) -> i64 {
    let mut x0: i64 = cap_mask as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") target_stripes,
        in("x2") valid_for_ns,
        in("x3") session_id,
        in("x8") T_SYS_CAP_GRANT_CLEARANCE,
        options(nostack)
    );
    x0
}

// t_cap_grant_imperium -- SYS_CAP_GRANT_IMPERIUM (IM-2): t_cap_grant_clearance
// with a `flags` word. `flags` is 0 (a plain clearance grant) or
// T_CAP_GRANT_FLAG_PROPAGATING (the target's scope becomes PROPAGATING: its
// redeemed caps flow to its rfork descendants, which die with it; `cap_mask`
// must then be within DAC_OVERRIDE|CHOWN|KILL|POST_SERVICE|POWER). Caller must hold
// CAP_GRANT_CLEARANCE (corvus). The target redeems via t_cap_use; a
// PROPAGATING grant is redeemable only by a Proc in NO legate scope. Returns
// 0 on success, -1 on gate fail / bad args / unknown flag / no living process
// with those stripes.
///
/// # Safety
/// A raw syscall: the kernel validates every argument and fails closed, so
/// the only contract is the ABI (register-passed scalars, no memory).
#[inline(always)]
pub unsafe fn t_cap_grant_imperium(
    cap_mask: u64,
    target_stripes: u64,
    valid_for_ns: u64,
    session_id: u64,
    flags: u64,
) -> i64 {
    let mut x0: i64 = cap_mask as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") target_stripes,
        in("x2") valid_for_ns,
        in("x3") session_id,
        in("x4") flags,
        in("x8") T_SYS_CAP_GRANT_IMPERIUM,
        options(nostack)
    );
    x0
}

// t_burrow_attach — request `length` bytes of anonymous, zeroed,
// read-write memory and have the kernel install it in the calling
// Proc's address space. Every page is allocated and charged by the call
// (so t_burrow_commit refuses such a range: it is for lazy memory). Returns the page-aligned base user-VA on
// success (always >= EXEC_USER_BURROW_BASE = 0x0000_0001_0000_0000),
// -1 on:
//   - length == 0 or length > BURROW_ATTACH_MAX (= 256 MiB)
//   - no free gap of round_up(length) in the burrow window
//   - burrow_create_anon / burrow_map OOM
//
// The kernel rounds `length` up to a page (4 KiB) and chooses the
// virtual address (first-fit in EXEC_USER_BURROW_BASE..TOP). Only the
// page-table entries come on demand, via the user-fault path.
//
// Tier-1 native memory primitive (ARCHITECTURE.md §6.5). Backs
// libthyla-rs's t::alloc global heap (U-2b).
#[inline(always)]
pub unsafe fn t_burrow_attach(length: u64) -> i64 {
    let mut x0: i64 = length as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x8") T_SYS_BURROW_ATTACH,
        options(nostack)
    );
    x0
}

// t_burrow_detach — unmap [vaddr, vaddr + round_up(length)): the Linux munmap
// form since B-1a' (ARCH 6.5 "Range detach"). Inside the burrow window the
// range is served whatever it cuts -- a mapping wholly inside it goes, one it
// cuts at an end is trimmed, one it lies strictly inside is split around it,
// holes are fine, and a range that maps nothing answers 0. Pages the range
// covered are released and uncharged (a lazy region's per page; an eager
// region's block with its LAST piece). Below the window only a hardware map
// the caller placed with t_dma_map / t_mmio_map / t_pci_map_bar is detachable,
// by identity and whole (ELF, stack, guard and vDSO stay refused). Returns 0
// on success, -1 on:
//   - length == 0, vaddr not page-aligned, or the span leaves user VA
//   - an out-of-window span that is not a hardware map
//   - a JIT code alias anywhere in the range (the JIT syscalls own it)
//   - a range that CUTS a mapping shared in from another Proc (whole is fine)
//   - no headroom for the extra mapping a split needs (PROC_VMA_MAX)
//
// `length` may be the original request OR any value that page-rounds to the
// same span; the kernel works on the rounded range.
#[inline(always)]
pub unsafe fn t_burrow_detach(vaddr: u64, length: u64) -> i64 {
    let mut x0: i64 = vaddr as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") length,
        in("x8") T_SYS_BURROW_DETACH,
        options(nostack)
    );
    x0
}

// t_burrow_attach_lazy — like t_burrow_attach, but the region is RESERVED,
// not committed: no physical pages are allocated until each page is first
// touched (the Linux overcommit contract; ARCHITECTURE.md §6.5). The kernel
// zero-fills + installs RW/XN on the first fault, charging the page to the
// Proc then (so RSS == what was touched, not what was reserved). Returns the
// page-aligned base user-VA on success, -1 on:
//   - length == 0 or length > BURROW_RESERVE_MAX (= the whole burrow window
//     since B-1a': an untouched reservation costs nothing, so its size is not
//     the resource; the pages touched and the mappings held are)
//   - no free gap of round_up(length) in the burrow window
//   - VMA-slab cap (PROC_VMA_MAX) or burrow OOM
//
// This is the substrate the native global heap reserves on (alloc.rs), so a
// program that allocates little commits little.
#[inline(always)]
pub unsafe fn t_burrow_attach_lazy(length: u64) -> i64 {
    let mut x0: i64 = length as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        // CL-4: the dispatch also accepts the Linux 6-arg anon-mmap shape
        // (length in x1 when x0 == 0), so x1 must not be left holding whatever
        // the compiler had live there -- otherwise length == 0 would return a
        // mapping on one build and -1 on another. Pinning it 0 keeps the
        // documented "length == 0 -> -1" above deterministically true.
        in("x1") 0u64,
        in("x8") T_SYS_BURROW_ATTACH_LAZY,
        options(nostack)
    );
    x0
}

// t_burrow_decommit — drop the resident pages of [vaddr, vaddr + length) of a
// lazily-attached region (the madvise(MADV_DONTNEED) analog): clear the PTEs,
// free the pages, and uncharge them; the VMA reservation stays, so a later
// touch re-faults a fresh zero page. Returns 0 on success, -1 on:
//   - the range is not within one BURROW_TYPE_ANON_LAZY VMA
//   - vaddr not page-aligned or length == 0 / > BURROW_RESERVE_MAX
#[inline(always)]
pub unsafe fn t_burrow_decommit(vaddr: u64, length: u64) -> i64 {
    let mut x0: i64 = vaddr as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") length,
        in("x8") T_SYS_BURROW_DECOMMIT,
        options(nostack)
    );
    x0
}

// t_burrow_commit -- memory before it is touched (ARCH 6.5 "Commit"): every page of
// [vaddr, vaddr + length) that is not there is charged, zeroed and mapped, all or none. 0,
// or -errno: -ENOMEM when a limit or the machine has no room (nothing changed), -EINVAL for
// a hole or for anything but lazy memory that may be written. After a 0 no touch of the
// range ends the program for want of memory, until it is decommitted, protected or forked.
#[inline(always)]
pub unsafe fn t_burrow_commit(vaddr: u64, length: u64) -> i64 {
    let mut x0: i64 = vaddr as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") length,
        in("x8") T_SYS_BURROW_COMMIT,
        options(nostack)
    );
    x0
}

// t_burrow_reserve -- the lazy reservation with MINT-TIME attributes (B-1a;
// ARCH 6.5 "The permission ceiling"). Like t_burrow_attach_lazy -- a
// demand-zero region in the burrow window, pages charged on first touch -- but
// minted at `prot` (T_BURROW_PROT_NONE / READ / READ|WRITE) under a ceiling of
// RW, so a PROT_NONE reservation faults until t_burrow_protect raises it, and
// with its base aligned to 2^align_log2 (0 = page; else 12..30). Returns the
// VA, or -errno: -EACCES for a prot with X (never a target), -EINVAL for
// W-without-R / stray bits / a bad alignment / length 0, -ENOMEM for a length
// over the reservation max, no aligned gap, or the VMA cap.
#[inline(always)]
pub unsafe fn t_burrow_reserve(length: u64, prot: u64, align_log2: u64) -> i64 {
    let mut x0: i64 = length as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") prot,
        in("x2") align_log2,
        in("x8") T_SYS_BURROW_RESERVE,
        options(nostack)
    );
    x0
}

// t_burrow_protect -- move [vaddr, vaddr + length) among none / R / RW under
// each mapping's mint-time ceiling (B-1a; ARCH 6.5). X is never a target
// (-EACCES, refused before any lookup); a raise past the ceiling is -EACCES; a
// hole in the range is -ENOMEM; an unaligned vaddr, a zero length or unknown
// flags are -EINVAL. T_BURROW_PROTECT_SEAL also lowers the ceiling to `prot`,
// irrevocably -- a range sealed at none is a guard. All-or-nothing: a refusal
// changes nothing. A resident page keeps its contents and its charge across a
// lowering (t_burrow_decommit is how pages are returned).
#[inline(always)]
pub unsafe fn t_burrow_protect(vaddr: u64, length: u64, prot: u64, flags: u64) -> i64 {
    let mut x0: i64 = vaddr as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") length,
        in("x2") prot,
        in("x3") flags,
        in("x8") T_SYS_BURROW_PROTECT,
        options(nostack)
    );
    x0
}

// t_loom_setup — create a Loom ring with `entries` SQ slots; the kernel maps the
// SQ/CQ Burrow into this Proc and fills the `struct loom_params` at `params_va`
// with the ring geometry (ring_va + region offsets/sizes). Returns the loom_fd
// (>= 0) or a negated errno (LOOM.md 8.2a). Backs t::loom::Ring::setup (Loom-6d).
#[inline(always)]
pub unsafe fn t_loom_setup(entries: u64, params_va: u64) -> i64 {
    let mut x0: i64 = entries as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") params_va,
        in("x8") T_SYS_LOOM_SETUP,
        options(nostack)
    );
    x0
}

// t_loom_register — install fixed handles (op = 0) or pin buffers (op = 1) for a
// ring. `arg_va` points at `nargs` elements (u32 fd indices, or struct
// loom_buf_reg). Returns 0 or a negated errno: -EBADF when `fd` names no ring
// (LOOM.md 8.2a). Backs t::loom::Ring::register_*.
#[inline(always)]
pub unsafe fn t_loom_register(loom_fd: u64, op: u64, arg_va: u64, nargs: u64) -> i64 {
    let mut x0: i64 = loom_fd as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") op,
        in("x2") arg_va,
        in("x3") nargs,
        in("x8") T_SYS_LOOM_REGISTER,
        options(nostack)
    );
    x0
}

// t_loom_enter — consume up to `to_submit` queued SQEs, then block until at least
// `min_complete` CQEs are available (unless LOOM_ENTER_NONBLOCK in `flags`).
// Returns the SQEs consumed (>= 0) or a negated errno: -EBADF when `fd` names
// no ring (LOOM.md 8.2a).
// Backs t::loom::Ring::enter.
#[inline(always)]
pub unsafe fn t_loom_enter(loom_fd: u64, to_submit: u64, min_complete: u64, flags: u64) -> i64 {
    let mut x0: i64 = loom_fd as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") to_submit,
        in("x2") min_complete,
        in("x3") flags,
        in("x8") T_SYS_LOOM_ENTER,
        options(nostack)
    );
    x0
}

// t_walk_open — walk one path component from `spoor_fd` (or from the
// caller's Territory root if `spoor_fd == T_WALK_OPEN_FROM_ROOT`) and
// open the resulting Spoor with `omode`. The single-step walk reflects
// the kernel surface: multi-component paths are walked per-component
// in userspace (t::fs::File does this internally).
//
// Returns:
//   >= 0  — opened KOBJ_SPOOR fd, rights = READ | WRITE | TRANSFER.
//           The underlying fid's omode is what the server actually
//           enforces; a write to an OREAD-opened fid gets the server's
//           Rlerror via SYS_WRITE.
//   -1    — bad spoor_fd / missing RIGHT_READ / name out of bounds /
//           name contains '/' or '\0' / omode invalid / walk-or-open
//           failure / handle table full.
//
// Backs t::fs::File::open (U-2c-io).
#[inline(always)]
pub unsafe fn t_walk_open(spoor_fd: i64, name: *const u8, name_len: usize, omode: u32) -> i64 {
    let mut x0: i64 = spoor_fd;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") name as u64,
        in("x2") name_len as u64,
        in("x3") omode as u64,
        in("x8") T_SYS_WALK_OPEN,
        options(nostack)
    );
    x0
}

/// t_open -- open a (possibly multi-component) path via the kernel `stalk`
/// resolver (A-5b-0; SYS_OPEN; docs/STALK-DESIGN.md). `start_fd` is a
/// KOBJ_SPOOR handle or T_WALK_OPEN_FROM_ROOT; `path` is '/'-separated;
/// `omode` is as for t_walk_open (+ T_OPATH for a walk-only handle).
/// Returns the opened (or O_PATH) fd (>= 0) or -1. Supersedes t_walk_open
/// for paths of more than one component.
#[inline(always)]
pub unsafe fn t_open(start_fd: i64, path: *const u8, path_len: usize, omode: u32) -> i64 {
    let mut x0: i64 = start_fd;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") path as u64,
        in("x2") path_len as u64,
        in("x3") omode as u64,
        in("x8") T_SYS_OPEN,
        options(nostack)
    );
    x0
}

// t_chdir -- set the per-Proc cwd ("dot") to `path` (LS-4). Returns 0 / -1.
// See env::set_current_dir for the safe wrapper.
#[inline(always)]
pub unsafe fn t_chdir(path: *const u8, path_len: usize) -> i64 {
    let mut x0: i64 = path as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") path_len as u64,
        in("x8") T_SYS_CHDIR,
        options(nostack)
    );
    x0
}

// t_getcwd -- copy the per-Proc cwd into `buf` (NUL-terminated) (LS-4). Returns
// the path length (excluding NUL) / -1 if buf is too small. See
// env::current_dir for the safe wrapper.
#[inline(always)]
pub unsafe fn t_getcwd(buf: *mut u8, buf_len: usize) -> i64 {
    let mut x0: i64 = buf as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") buf_len as u64,
        in("x8") T_SYS_GETCWD,
        options(nostack)
    );
    x0
}

// t_fd2path -- copy the namespace name `fd` was reached by into `buf`
// (NUL-terminated) (#66; the Plan 9 fd2path(2)). Returns the path length
// (excluding NUL), or 0 if the name is unknown (a real path always begins with
// '/', so 0 unambiguously means unknown), or -1 if `fd` is not a held Spoor
// handle or `buf` is too small. The name is best-effort metadata, never
// load-bearing (ARCHITECTURE.md I-33): it may be unknown OR stale (the path the
// fd was reached by, not a live lookup) -- do not use it as a re-open key.
#[inline(always)]
pub unsafe fn t_fd2path(fd: i32, buf: *mut u8, buf_len: usize) -> i64 {
    let mut x0: i64 = fd as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") buf as u64,
        in("x2") buf_len as u64,
        in("x8") T_SYS_FD2PATH,
        options(nostack)
    );
    x0
}

// t_fd_devclass -- the Dev class char backing `fd` (H-1;
// docs/SYS-FD-DEVCLASS-SPEC.md). Returns a positive byte ('c' = the console --
// a SYS_CONSOLE_OPEN fd or a walked /dev/cons fd; 't' = a pts SLAVE the
// kernel's pts registry knows (H-4d: a terminal its host renders -- a Halcyon
// tile); '|' = a pipe; '9' = a dev9p file, a pts MASTER included; ...), or a
// negative errno for a closed / non-Spoor fd. Read-only introspection: no
// access right required, confers nothing. The Beacon emission gate
// (BEACON.md 12.4) and --color=auto both key on stdout_is_terminal() --
// exactly (t_fd_devclass(1) == 'c' || == 't').
#[inline(always)]
pub unsafe fn t_fd_devclass(fd: i32) -> i64 {
    let mut x0: i64 = fd as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x8") T_SYS_FD_DEVCLASS,
        options(nostack)
    );
    x0
}

// fd_devclass -- the safe wrapper: Some(dc byte) for a live Spoor fd, None
// otherwise. stdout_is_terminal() is the isatty(3)-shaped convenience the
// emission gates use.
pub fn fd_devclass(fd: i32) -> Option<u8> {
    let r = unsafe { t_fd_devclass(fd) };
    if r > 0 && r <= 0x7e { Some(r as u8) } else { None }
}

pub fn stdout_is_terminal() -> bool {
    matches!(fd_devclass(1), Some(b'c') | Some(b't'))
}

/// The same of fd 0: input that is typed, and has no end of its own.
pub fn stdin_is_terminal() -> bool {
    matches!(fd_devclass(0), Some(b'c') | Some(b't'))
}

// t_getpid / t_getuid / t_getgid -- the calling Proc's pid / principal_id /
// primary_gid (LS-K). No args; the value is the return (always >= 0, < 2^32).
// See the `identity` module for the safe u32 wrappers.
#[inline(always)]
pub unsafe fn t_getpid() -> i64 {
    let mut x0: i64 = 0;
    asm!(svc!(), inlateout("x0") x0, in("x8") T_SYS_GETPID, options(nostack));
    x0
}

#[inline(always)]
pub unsafe fn t_getuid() -> i64 {
    let mut x0: i64 = 0;
    asm!(svc!(), inlateout("x0") x0, in("x8") T_SYS_GETUID, options(nostack));
    x0
}

// t_setsid / t_setpgid / t_getpgid / t_getsid -- POSIX sessions + process
// groups (PTY-1a). setsid returns the new sid (> 0) or -13 (already a group
// leader); setpgid moves self (pid 0) or a live direct child (pgid 0 mints a
// new group of the target's own pid) and returns 0 or a negative errno; the
// reads take pid 0 = self and return the id or -3 (ESRCH).
#[inline(always)]
pub unsafe fn t_setsid() -> i64 {
    let mut x0: i64 = 0;
    asm!(svc!(), inlateout("x0") x0, in("x8") T_SYS_SETSID, options(nostack));
    x0
}

#[inline(always)]
pub unsafe fn t_setpgid(pid: i64, pgid: i64) -> i64 {
    let mut x0: i64 = pid;
    asm!(svc!(), inlateout("x0") x0, in("x1") pgid, in("x8") T_SYS_SETPGID,
         options(nostack));
    x0
}

#[inline(always)]
pub unsafe fn t_getpgid(pid: i64) -> i64 {
    let mut x0: i64 = pid;
    asm!(svc!(), inlateout("x0") x0, in("x8") T_SYS_GETPGID, options(nostack));
    x0
}

#[inline(always)]
pub unsafe fn t_getsid(pid: i64) -> i64 {
    let mut x0: i64 = pid;
    asm!(svc!(), inlateout("x0") x0, in("x8") T_SYS_GETSID, options(nostack));
    x0
}

#[inline(always)]
pub unsafe fn t_getgid() -> i64 {
    let mut x0: i64 = 0;
    asm!(svc!(), inlateout("x0") x0, in("x8") T_SYS_GETGID, options(nostack));
    x0
}

// t_pty_register -- pts registry ops (PTY-1c; ptyfs the server is the only
// legal caller). op T_PTY_REG_MINT(conn_fd, master_qid, 0) -> pts_id > 0;
// T_PTY_REG_SLAVE(conn_fd, slave_qid, pts_id) -> 0; T_PTY_REG_FREE(pts_id,
// 0, 0) -> 0. Negative errno per the SYS_PTY_REGISTER contours.
#[inline(always)]
pub unsafe fn t_pty_register(op: u64, a1: u64, a2: u64, a3: u64) -> i64 {
    let mut x0: i64 = op as i64;
    asm!(svc!(), inlateout("x0") x0, in("x1") a1, in("x2") a2, in("x3") a3,
         in("x8") T_SYS_PTY_REGISTER, options(nostack));
    x0
}

// t_tty_signal -- report a signal-class event on a pts the caller MINTED
// (PTY-1d; the server half of the tty seam). Returns the posted count or
// negative errno per the SYS_TTY_SIGNAL contours.
#[inline(always)]
pub unsafe fn t_tty_signal(pts_id: u64, sig_class: u64) -> i64 {
    let mut x0: i64 = pts_id as i64;
    asm!(svc!(), inlateout("x0") x0, in("x1") sig_class,
         in("x8") T_SYS_TTY_SIGNAL, options(nostack));
    x0
}

// t_tty_acquire -- acquire the pts behind `slave_fd` as the calling session
// leader's controlling terminal (PTY-1d; POSIX acquisition semantics).
#[inline(always)]
pub unsafe fn t_tty_acquire(slave_fd: i64) -> i64 {
    let mut x0: i64 = slave_fd;
    asm!(svc!(), inlateout("x0") x0, in("x8") T_SYS_TTY_ACQUIRE,
         options(nostack));
    x0
}

// t_tty_set_fg / t_tty_get_fg -- tcsetpgrp / tcgetpgrp (PTY-1d).
#[inline(always)]
pub unsafe fn t_tty_set_fg(fd: i64, pgid: u64) -> i64 {
    let mut x0: i64 = fd;
    asm!(svc!(), inlateout("x0") x0, in("x1") pgid,
         in("x8") T_SYS_TTY_SET_FG, options(nostack));
    x0
}

// t_tty_set_fg_if -- the same, only while `expected` has the terminal; else
// -T_E_BUSY with nothing changed (docs/PTY-DESIGN.md 4.3).
#[inline(always)]
pub unsafe fn t_tty_set_fg_if(fd: i64, pgid: u32, expected: u32) -> i64 {
    t_tty_set_fg(fd, (expected as u64) << 32 | pgid as u64)
}

#[inline(always)]
pub unsafe fn t_tty_get_fg(fd: i64) -> i64 {
    let mut x0: i64 = fd;
    asm!(svc!(), inlateout("x0") x0, in("x8") T_SYS_TTY_GET_FG,
         options(nostack));
    x0
}

// t_tty_cont -- resume job-stopped `pgid` via a slave fd of one's controlling
// terminal (PTY-1f; the shell's fg/bg). Gated like t_tty_set_fg; returns the
// visited-member count or -errno.
#[inline(always)]
pub unsafe fn t_tty_cont(fd: i64, pgid: u64) -> i64 {
    let mut x0: i64 = fd;
    asm!(svc!(), inlateout("x0") x0, in("x1") pgid,
         in("x8") T_SYS_TTY_CONT, options(nostack));
    x0
}

// t_clock_gettime -- fill a 16-byte struct t_timespec { i64 tv_sec; i64 tv_nsec }
// at `ts_va` for `clk_id` (T_CLOCK_REALTIME / T_CLOCK_MONOTONIC) (LS-K). Returns
// 0 / -EINVAL (bad clk_id) / -EFAULT (bad va). See the `time` module for the safe
// Instant / SystemTime API.
#[inline(always)]
pub unsafe fn t_clock_gettime(clk_id: u64, ts_va: u64) -> i64 {
    let mut x0: i64 = clk_id as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") ts_va,
        in("x8") T_SYS_CLOCK_GETTIME,
        options(nostack)
    );
    x0
}

// t_clock_settime -- step CLOCK_REALTIME to the struct t_timespec at `ts_va`
// (net-7a). clk_id must be T_CLOCK_REALTIME (MONOTONIC is non-settable).
// Requires CAP_HOSTOWNER. Returns 0 / -EINVAL (bad clk_id or out-of-range time) /
// -EFAULT (bad va) / -EACCES (not the host owner). See the `time` module for the
// safe setter.
#[inline(always)]
pub unsafe fn t_clock_settime(clk_id: u64, ts_va: u64) -> i64 {
    let mut x0: i64 = clk_id as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") ts_va,
        in("x8") T_SYS_CLOCK_SETTIME,
        options(nostack)
    );
    x0
}

// t_weft_share -- register an ANON ring Burrow (mapped whole at `ring_va`, RW)
// as a per-flow zero-copy ring; returns a kernel-scoped share_id (> 0) the
// kernel claims via SYS_WEFT_MAP, or -1. The netd side of the Weft dataplane
// (Weft-6a-2); netd embeds the share_id + geometry in its Rweft reply.
#[inline(always)]
pub unsafe fn t_weft_share(ring_va: u64, ring_size: u64) -> i64 {
    let mut x0: i64 = ring_va as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") ring_size,
        in("x8") T_SYS_WEFT_SHARE,
        options(nostack)
    );
    x0
}

// t_weft_unshare -- disarm one of the caller's own UN-claimed shares (G-2):
// removes the registry entry + drops the registration pin, so a late claim of
// this id fails closed. Returns 0 (removed) or -1 (no live entry under this
// owner: already claimed [the client mapped -- retire by quiesce], GC'd, or
// not yours). The retire/reweave NoStaleMap disarm (a weave share must not
// linger claimable past RETIRING) + the #289 minted-but-never-claimed flow GC.
#[inline(always)]
pub unsafe fn t_weft_unshare(share_id: u64) -> i64 {
    let mut x0: i64 = share_id as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x8") T_SYS_WEFT_UNSHARE,
        options(nostack)
    );
    x0
}

// t_execve -- replace THIS Proc's program image in place (LINEAGE L-2, I-44).
//
// `path` is the program, resolved through the caller's own namespace exactly as
// spawn resolves one (I-28: contained at the Territory root, per-component
// X-search, OEXEC on the leaf). `argv_data` is the packed argv the spawn family
// already uses: `argc` NUL-terminated strings back to back, the last byte a NUL.
//
// ON SUCCESS THIS DOES NOT RETURN -- the kernel repoints this thread's PC and SP
// at the new image and the syscall's own eret starts it, so there is no caller
// left to come back to. That is why the signature returns i64 rather than `!`:
// the only way it returns is by FAILING, and then the caller is completely
// intact and the value is a real -errno.
//
// Notable errors: -T_E_NOENT / -T_E_ACCES (the path did not resolve, or I-12 or the NX rule
// refuses the image),
// -T_E_NOEXEC (not a runnable image), -T_E_LIBBAD (its interpreter is not).
//
// The environment is NOT passed: it is the per-Proc /env device, which survives
// exec on its own.
#[inline(always)]
pub unsafe fn t_execve(path: &[u8], argv_data: &[u8], argc: u64) -> i64 {
    let mut x0: i64 = path.as_ptr() as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") path.len() as u64,
        in("x2") argv_data.as_ptr() as u64,
        in("x3") argv_data.len() as u64,
        in("x4") argc,
        in("x8") T_SYS_EXECVE,
        options(nostack)
    );
    x0
}

// t_weft_map -- lazily map a /net data fd's per-flow ring into this Proc; returns
// the guest ring VA, -ENOMEM (no room) or -1. Idempotent (a second call returns the same VA, while
// the mapping is there). The mapping goes with the last close of the file.
// `hint_va` is reserved (v1.0 ignores it). The guest side of the Weft dataplane
// (Weft-6a-2): on the first call the kernel issues Tweft on the fd's 9P client
// and shares netd's ring in.
#[inline(always)]
pub unsafe fn t_weft_map(data_fd: u64, hint_va: u64) -> i64 {
    let mut x0: i64 = data_fd as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") hint_va,
        in("x8") T_SYS_WEFT_MAP,
        options(nostack)
    );
    x0
}

// t_walk_create — create-then-open the single component `name` inside the
// directory `parent_fd` (KOBJ_SPOOR with RIGHT_WRITE, or T_WALK_OPEN_FROM_ROOT
// for the Territory root) and return a new opened KOBJ_SPOOR fd. `perm`'s low 9
// bits are the POSIX mode; T_WALK_CREATE_DMDIR selects a directory. The created
// object's group is the caller's primary_gid. `omode` is the open mode for the
// returned fd (a directory is opened OREAD). FS-mutation foundation
// (IDENTITY-DESIGN.md section 9.2). Returns the new fd (>= 0) or -1.
#[inline(always)]
pub unsafe fn t_walk_create(parent_fd: i64, name: *const u8, name_len: usize,
                            omode: u32, perm: u32) -> i64 {
    let mut x0: i64 = parent_fd;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") name as u64,
        in("x2") name_len as u64,
        in("x3") omode as u64,
        in("x4") perm as u64,
        in("x8") T_SYS_WALK_CREATE,
        options(nostack)
    );
    x0
}

// t_open_create — path-based open-or-create (#50; SYS_OPEN_CREATE = 109).
// `start_fd` is a RIGHT_READ navigation base or T_WALK_OPEN_FROM_ROOT (a
// relative path then joins the cwd EXACTLY as SYS_OPEN — the parity the
// syscall exists for). `omode` admits access + T_OTRUNC + T_ONOFOLLOW +
// T_OEXCL (T_OPATH rejected); `perm` is the low-9 mode, plus
// T_WALK_CREATE_DMDIR for mkdir-by-path (create-only, opened OREAD).
// Plain create is open-first / create-on-NOENT / bounded-retry in the
// KERNEL; T_OEXCL and DMDIR are one server-atomic create. Returns the new
// fd (>= 0) or -T_E_* (a real errno, not a bare -1).
#[inline(always)]
pub unsafe fn t_open_create(start_fd: i64, path: *const u8, path_len: usize,
                            omode: u32, perm: u32) -> i64 {
    let mut x0: i64 = start_fd;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") path as u64,
        in("x2") path_len as u64,
        in("x3") omode as u64,
        in("x4") perm as u64,
        in("x8") T_SYS_OPEN_CREATE,
        options(nostack)
    );
    x0
}

// t_console_open — attach the kernel console Dev (/dev/cons) and return an fd
// carrying RIGHT_READ | RIGHT_WRITE, or -1 when the caller is not console-
// attached (the A-5a gate: the console-trust anchor only -- joey at bringup,
// the trusted login authority post-SAK). Reads drain the one global RX ring
// under the single-reader slot; writes reach the UART through the console
// writer role (an attached writer passes the IM-1 freeze).
#[inline(always)]
pub unsafe fn t_console_open() -> i64 {
    let mut x0: i64;
    asm!(
        svc!(),
        lateout("x0") x0,
        in("x8") T_SYS_CONSOLE_OPEN,
        options(nostack)
    );
    x0
}

// t_console_episode — the trusted EPISODE's control ops (IM-1). `op` is
// T_CONSOLE_EPISODE_ARM or T_CONSOLE_EPISODE_END. Callable only by the trusted
// login authority; -1 otherwise, on a bad op, or on END with no open episode.
#[inline(always)]
pub unsafe fn t_console_episode(op: u64) -> i64 {
    let mut x0: i64 = op as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x8") T_SYS_CONSOLE_EPISODE,
        options(nostack)
    );
    x0
}

// t_fsync — durability barrier on `fd` (KOBJ_SPOOR, RIGHT_READ or RIGHT_WRITE;
// a navigation handle syncs too). datasync 0 =
// full, non-zero = data only. Returns 0 / -1. FS-mutation foundation (§9.2).
#[inline(always)]
pub unsafe fn t_fsync(fd: i64, datasync: u32) -> i64 {
    let mut x0: i64 = fd;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") datasync as u64,
        in("x8") T_SYS_FSYNC,
        options(nostack)
    );
    x0
}

// t_readdir — read the next run of 9P2000.L dirents from directory `fd`
// (KOBJ_SPOOR, RIGHT_READ) into `buf` (<= SYS_RW_STACK = 4096), advancing the Spoor's
// offset. Returns bytes (>= 0; 0 = end-of-directory), -1 on error. Each entry:
// qid(13) + offset(8 LE) + type(1) + name_len(2 LE) + name. FS-mutation
// foundation (§9.2).
#[inline(always)]
pub unsafe fn t_readdir(fd: i64, buf: *mut u8, buf_len: usize) -> i64 {
    let mut x0: i64 = fd;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") buf as u64,
        in("x2") buf_len as u64,
        in("x8") T_SYS_READDIR,
        options(nostack)
    );
    x0
}

// t_rename — atomically rename/move the single component `oldname` in directory
// `olddir_fd` to `newname` in `newdir_fd` (both KOBJ_SPOOR dirs, RIGHT_WRITE, or
// T_WALK_OPEN_FROM_ROOT). POSIX rename / 9P Trenameat: an existing destination is
// atomically replaced. olddir_fd + newdir_fd must be on the same Dev/session.
// Returns 0 / -1. FS-gamma (IDENTITY-DESIGN.md section 9.3).
#[inline(always)]
pub unsafe fn t_rename(olddir_fd: i64, oldname: *const u8, oldname_len: usize,
                       newdir_fd: i64, newname: *const u8, newname_len: usize) -> i64 {
    let mut x0: i64 = olddir_fd;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") oldname as u64,
        in("x2") oldname_len as u64,
        in("x3") newdir_fd,
        in("x4") newname as u64,
        in("x5") newname_len as u64,
        in("x8") T_SYS_RENAME,
        options(nostack)
    );
    x0
}

// t_unlink — remove the single component `name` from directory `parent_fd`
// (KOBJ_SPOOR, RIGHT_WRITE, or T_WALK_OPEN_FROM_ROOT). flags 0 = unlink a
// non-directory; T_UNLINK_REMOVEDIR = rmdir an empty directory. Returns 0 / -1.
// FS-gamma (IDENTITY-DESIGN.md section 9.3).
#[inline(always)]
pub unsafe fn t_unlink(parent_fd: i64, name: *const u8, name_len: usize, flags: u32) -> i64 {
    let mut x0: i64 = parent_fd;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") name as u64,
        in("x2") name_len as u64,
        in("x3") flags as u64,
        in("x8") T_SYS_UNLINK,
        options(nostack)
    );
    x0
}

// t_lseek — reposition the byte offset of an open Spoor. Mirrors
// POSIX lseek(2): whence is T_SEEK_SET (absolute), T_SEEK_CUR (relative),
// or T_SEEK_END (relative to file size). Returns the new offset on
// success, -1 on bad fd / invalid whence / new_offset < 0 / SEEK_END on
// a Dev without stat_native. Backs t::io::Seek for t::fs::File (U-2c-io).
#[inline(always)]
pub unsafe fn t_lseek(spoor_fd: i64, offset: i64, whence: u32) -> i64 {
    let mut x0: i64 = spoor_fd;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") offset,
        in("x2") whence as u64,
        in("x8") T_SYS_LSEEK,
        options(nostack)
    );
    x0
}

// t_pread — read up to `len` bytes from `spoor_fd` at absolute byte
// offset `off` (#37). The per-Spoor cursor is neither read nor advanced.
// Returns bytes read (>0), 0 at EOF, -1 / -errno on error -- including
// off < 0 and a non-seekable Dev (the POSIX ESPIPE shape: pread on a
// pipe fails). As t_read for how much one call gives.
#[inline(always)]
pub unsafe fn t_pread(spoor_fd: i64, buf: *mut u8, len: usize, off: i64) -> i64 {
    let mut x0: i64 = spoor_fd;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") buf as u64,
        in("x2") len as u64,
        in("x3") off,
        in("x8") T_SYS_PREAD,
        options(nostack)
    );
    x0
}

// t_pwrite — write up to `len` bytes to `spoor_fd` at absolute byte
// offset `off` (#37). Cursor untouched; same gates as t_pread. Returns
// bytes written (>=0), -1 / -errno on error.
#[inline(always)]
pub unsafe fn t_pwrite(spoor_fd: i64, buf: *const u8, len: usize, off: i64) -> i64 {
    let mut x0: i64 = spoor_fd;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") buf as u64,
        in("x2") len as u64,
        in("x3") off,
        in("x8") T_SYS_PWRITE,
        options(nostack)
    );
    x0
}

/// An entry of `t_vector_io`: a buffer, or a part of one.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct TVec {
    pub base: *mut u8,
    pub len: usize,
}
const _: () = assert!(core::mem::size_of::<TVec>() == 16);
/// The most entries that `t_vector_io` takes.
pub const T_VECTOR_MAX: usize = 1040;
/// `t_vector_io`: a write, else a read.
pub const T_VECTOR_WRITE: u64 = 1;
/// `t_vector_io`: at the position given, else at the file's own.
pub const T_VECTOR_AT: u64 = 2;

// t_vector_io — one read or one write over several buffers: what t_read, t_write, t_pread
// or t_pwrite does with one buffer as long as all of `vec` together. `off` is 0 without
// T_VECTOR_AT. Returns bytes moved (>=0), or -errno.
//
// # Safety
// Every entry names memory of the caller's that may be read, and without T_VECTOR_WRITE
// written, for its length.
#[inline(always)]
pub unsafe fn t_vector_io(spoor_fd: i64, vec: &[TVec], off: i64, flags: u64) -> i64 {
    let mut x0: i64 = spoor_fd;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") vec.as_ptr() as u64,
        in("x2") vec.len() as u64,
        in("x3") off,
        in("x4") flags,
        in("x8") T_SYS_VECTOR_IO,
        options(nostack)
    );
    x0
}

// t_jit_create — mint a dual-mapped code region (I-42; CAP_JIT-gated).
// Writes a `struct t_jit_region` {writer_va, exec_va} to `out_va`. Returns 0,
// or -errno (-EACCES without CAP_JIT, -EINVAL on a bad length, -ENOMEM, -EFAULT
// on an unwritable out_va). EACCES, not EPERM: errno.h forbids a handler
// returning -T_E_PERM, whose value (1) aliases the flat -1 failure sentinel.
//
// # Safety
// `out_va` must point to 16 writable bytes owned by the caller.
#[inline(always)]
pub unsafe fn t_jit_create(length: u64, out_va: u64) -> i64 {
    let mut x0: i64;
    asm!(
        svc!(),
        inlateout("x0") length => x0,
        in("x1") out_va,
        in("x8") T_SYS_JIT_CREATE,
        options(nostack)
    );
    x0
}

// t_jit_create_sealed — mint a SEALED code region: the kernel copies `length`
// bytes from `src_va` into fresh pages, publishes them, and maps ONE
// execute-only alias at a random address, written as a u64 to `out_va`. No
// writer ever exists, and EL0 cannot read the bytes back. Returns 0, or -errno
// (-EACCES without CAP_JIT, -EINVAL on a length of 0 or over JIT_SEALED_MAX,
// -EFAULT on an unreadable source or unwritable out_va, -EAGAIN while the
// kernel's random source is unseeded, -ENOMEM).
//
// # Safety
// `src_va` must point to `length` readable bytes, `out_va` to 8 writable ones.
#[inline(always)]
pub unsafe fn t_jit_create_sealed(src_va: u64, length: u64, out_va: u64) -> i64 {
    let mut x0: i64;
    asm!(
        svc!(),
        inlateout("x0") src_va => x0,
        in("x1") length,
        in("x2") out_va,
        in("x8") T_SYS_JIT_CREATE_SEALED,
        options(nostack)
    );
    x0
}

// t_jit_destroy — tear down BOTH aliases of the region whose WRITER alias
// starts at `writer_va`, and free its pages; a sealed region is named by its
// one alias's base. Returns 0, or -EINVAL if the VA is neither.
//
// # Safety
// Any pointer into either alias is dangling afterwards.
#[inline(always)]
pub unsafe fn t_jit_destroy(writer_va: u64) -> i64 {
    let mut x0: i64;
    asm!(
        svc!(),
        inlateout("x0") writer_va => x0,
        in("x8") T_SYS_JIT_DESTROY,
        options(nostack)
    );
    x0
}

// t_icache_sync — publish emitted bytes over [vaddr, vaddr+length): clean the
// D-cache to PoU and invalidate the I-cache, so a fetch through the exec alias
// sees what was written through the writer alias. The range must lie within a
// single alias of one of the caller's live code regions. Returns 0 / -EINVAL.
//
// # Safety
// The range must name memory the caller owns as a code region.
#[inline(always)]
pub unsafe fn t_icache_sync(vaddr: u64, length: u64) -> i64 {
    let mut x0: i64;
    asm!(
        svc!(),
        inlateout("x0") vaddr => x0,
        in("x1") length,
        in("x8") T_SYS_ICACHE_SYNC,
        options(nostack)
    );
    x0
}

// t_icache_sync_space — return once every other CPU that was running a thread
// of the caller's address space has handled an interrupt that observed this
// call, so those threads next execute what t_icache_sync published (Linux's
// membarrier SYNC_CORE). Always returns 0.
#[inline(always)]
pub fn t_icache_sync_space() -> i64 {
    let mut x0: i64;
    unsafe {
        asm!(
            svc!(),
            lateout("x0") x0,
            in("x8") T_SYS_ICACHE_SYNC_SPACE,
            options(nostack)
        );
    }
    x0
}

// t_yield — voluntary yield (#33). If another thread is queued runnable on
// the calling CPU, the caller is requeued behind it and it runs; otherwise
// returns immediately. A hint (POSIX sched_yield shape); always returns 0.
#[inline(always)]
pub fn t_yield() -> i64 {
    let mut x0: i64;
    unsafe {
        asm!(
            svc!(),
            lateout("x0") x0,
            in("x8") T_SYS_YIELD,
            options(nostack)
        );
    }
    x0
}

// t_stat_path — path-stat in ONE syscall (POUNCE; SYS_STAT = 88): resolve
// `path` (absolute from the Territory root; relative joined with the cwd)
// and fill the 88-byte `struct t_stat` at stat_va with the LEAF's metadata.
// On the disk FS the whole resolution is a single fused Twalkgetattr RPC and
// no handle/Spoor/fid is ever created. The X-search authority equals the
// O_PATH+fstat emulation it replaces (path-X only). Returns 0, -errno
// (-T_E_NOENT / -T_E_ACCES) on resolution failure, -1 on argument faults.
// Backs t::fs::metadata (the free function).
#[inline(always)]
pub unsafe fn t_stat_path(path: *const u8, path_len: usize, stat_va: *mut u8) -> i64 {
    let mut x0: i64 = path as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") path_len as u64,
        in("x2") stat_va as u64,
        in("x8") T_SYS_STAT,
        options(nostack)
    );
    x0
}

// t_fstat — fill a user-VA 88-byte `struct t_stat` (laid out per
// kernel/include/thylacine/syscall.h's ABI pins) with the open Spoor's
// metadata. Returns 0 on success, -T_E_BADF for a bad fd, -T_E_FAULT for a
// stat_va outside user VA, or the Dev's -errno (-T_E_IO when it has none).
//
// `stat_va` must point to at least 88 bytes of writable, 8-byte-aligned
// user memory. Backs t::fs::Metadata (U-2c-fs).
#[inline(always)]
pub unsafe fn t_fstat(spoor_fd: i64, stat_va: *mut u8) -> i64 {
    let mut x0: i64 = spoor_fd;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") stat_va as u64,
        in("x8") T_SYS_FSTAT,
        options(nostack)
    );
    x0
}

// t_wstat — chmod/chown an open Spoor `fd` (KOBJ_SPOOR, any rights) via
// Tsetattr. `valid` selects which of (mode, uid, gid) to apply (T_WSTAT_*
// bits; at least one), and may add T_WSTAT_ATIME / T_WSTAT_MTIME ("now"),
// never a _SET bit, whose x6 this wrapper does not set. `mode` is the 9 rwx
// bits only (setuid/setgid/sticky rejected). Returns 0 / -errno (EINVAL,
// EBADF, EACCES, EOPNOTSUPP, the server's). A-2a (the mechanism; the
// per-file permission policy is A-2d). Backs t::fs metadata mutation.
#[inline(always)]
pub unsafe fn t_wstat(fd: i64, valid: u32, mode: u32, uid: u32, gid: u32) -> i64 {
    let mut x0: i64 = fd;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") valid as u64,
        in("x2") mode as u64,
        in("x3") uid as u64,
        in("x4") gid as u64,
        in("x8") T_SYS_WSTAT,
        options(nostack)
    );
    x0
}

// t_wstat_size — give the open file `fd` the length `size`: what is added is
// zeros. Needs a handle that can write. Returns 0 / -errno (EBADF, EINVAL,
// EACCES, EOPNOTSUPP, the server's).
#[inline(always)]
pub unsafe fn t_wstat_size(fd: i64, size: u64) -> i64 {
    let mut x0: i64 = fd;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") T_WSTAT_SIZE as u64,
        in("x2") 0u64,
        in("x3") 0u64,
        in("x4") 0u64,
        in("x5") size,
        in("x6") 0u64,
        in("x8") T_SYS_WSTAT,
        options(nostack)
    );
    x0
}

// t_wstat_times — set `fd`'s atime and/or mtime (G12). `valid` holds only
// T_WSTAT_ATIME / T_WSTAT_MTIME, each optionally with its _SET bit; `times_va`
// points at two struct t_timespec (atime, mtime), read only for the entries
// whose _SET bit is set. Any explicit time needs the owner or CAP_HOSTOWNER;
// ATIME | MTIME alone (both to the server's clock) also admits write
// permission. Returns 0 / -errno (EINVAL, EBADF, EFAULT, EACCES, EOPNOTSUPP,
// the server's). Backs t::fs::FileTimes.
#[inline(always)]
pub unsafe fn t_wstat_times(fd: i64, valid: u32, times_va: u64) -> i64 {
    let mut x0: i64 = fd;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") valid as u64,
        in("x2") 0u64,
        in("x3") 0u64,
        in("x4") 0u64,
        in("x5") 0u64,
        in("x6") times_va,
        in("x8") T_SYS_WSTAT,
        options(nostack)
    );
    x0
}

// t_spawn_full_argv — combined-spawn primitive with argv pass-through.
// Subsumes every earlier SYS_SPAWN_* surface. Reads the calling Proc's
// 80-byte `TSpawnArgs` struct at `req_va` and rfork-execs a fresh child.
// Returns the child's pid (positive) on success, a -T_E_* on any rejection
// (see SYS_SPAWN_FULL_ARGV kernel header for the full list).
//
// Backs t::process::Command::spawn (U-2d).
#[inline(always)]
pub unsafe fn t_spawn_full_argv(req_va: *const TSpawnArgs) -> i64 {
    let mut x0: i64 = req_va as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x8") T_SYS_SPAWN_FULL_ARGV,
        options(nostack)
    );
    x0
}

/// `WAIT_WNOHANG` — `t_wait_pid_for` flag: do not block; return 0 if no
/// matching zombie is ready. Mirrors POSIX `WNOHANG` and the kernel's
/// `WAIT_WNOHANG` (proc.h); the value MUST match.
pub const T_WAIT_WNOHANG: i32 = 1;

/// PTY-1e job-control wait flags (mirror POSIX `WUNTRACED`/`WCONTINUED`
/// and the kernel proc.h values). Passing either OPTS INTO the packed
/// status encoding (the Linux wait(2) layout); a stop/continue REPORT
/// returns the child's pid WITHOUT reaping it. `want_pid` extends to the
/// POSIX group selectors: 0 = any child in the caller's process group;
/// < -1 = any child in group `-want_pid`.
pub const T_WAIT_UNTRACED: i32 = 2;
pub const T_WAIT_CONTINUED: i32 = 4;
/// The packed encoding with no stop or continue reports: a child that died of
/// a note reads as signalled (docs/ERRORS.md "The wait status").
pub const T_WAIT_PACKED: i32 = 8;
/// A stop report: 0x7f, and the signal that stopped the child above it: 20 for
/// `tty:susp`, 21 for `tty:ttin` (a read of the terminal from the background).
pub const fn t_wait_status_stopped_by(sig: i32) -> i32 {
    0x7f | (sig << 8)
}
pub const T_WAIT_STATUS_STOPPED: i32 = t_wait_status_stopped_by(20);
pub const T_WAIT_STATUS_CONTINUED: i32 = 0xffff;
#[inline(always)] pub fn t_wait_if_exited(st: i32) -> bool { (st & 0x7f) == 0 }
#[inline(always)] pub fn t_wait_exitstatus(st: i32) -> i32 { (st >> 8) & 0xff }
#[inline(always)] pub fn t_wait_if_signaled(st: i32) -> bool { (st & 0x7f) != 0 && (st & 0x7f) != 0x7f }
#[inline(always)] pub fn t_wait_termsig(st: i32) -> i32 { st & 0x7f }
#[inline(always)] pub fn t_wait_if_stopped(st: i32) -> bool { (st & 0xff) == 0x7f }
#[inline(always)] pub fn t_wait_stopsig(st: i32) -> i32 { (st >> 8) & 0xff }
#[inline(always)] pub fn t_wait_if_continued(st: i32) -> bool { st == 0xffff }

// t_wait_pid_for — reap a ZOMBIE child, filtered by pid and/or flags.
//   want_pid: -1 = any child; >0 = that specific child.
//   flags:    T_WAIT_WNOHANG = do not block.
// Returns the reaped pid (>0); 0 (WNOHANG set + a matching child is alive
// but not yet a zombie); -1 (no matching child). On a successful reap,
// writes the child's exit status to *status_out (if non-null). Mirrors
// kernel/proc.c::wait_pid_for (POSIX waitpid(pid, flags) shape).
#[inline(always)]
pub unsafe fn t_wait_pid_for(want_pid: i32, flags: i32, status_out: *mut i32) -> i64 {
    let mut x0: i64 = want_pid as i64;
    asm!(
        svc!(),
        inlateout("x0") x0,
        in("x1") flags as i64,
        in("x2") status_out as i64,
        in("x8") T_SYS_WAIT_PID,
        options(nostack)
    );
    x0
}

// t_wait_pid — reap ANY zombie child, blocking. Equivalent to
// t_wait_pid_for(-1, 0, status_out). Plan 9 wait(2) shape.
//
// Backs t::process::Child::wait (U-2d) for the legacy any-reap callers.
#[inline(always)]
pub unsafe fn t_wait_pid(status_out: *mut i32) -> i64 {
    t_wait_pid_for(-1, 0, status_out)
}

// =============================================================================
// VIRTIO memory-ordering helpers.
// =============================================================================
//
// virtio_rmb — read-side barrier for the driver's view of the used ring.
// VIRTIO 1.2 §2.7.13.2 mandates the driver execute a barrier of this
// shape between observing `used.idx` advance and reading `used.ring[k]`
// or the data buffer the descriptor pointed at. Without it, an
// out-of-order ARM core may speculatively issue the data-buffer reads
// before the used.idx load, returning stale (pre-advance) bytes.
//
// `dmb ishld` is the LoadLoad barrier scoped to the Inner Shareable
// domain — the minimum sufficient for guest-CPU-vs-guest-CPU ordering of
// Normal-WB memory backing the virtqueue. Matches what Linux's
// `virtio_rmb()` compiles to on AArch64. So it is right only for a device
// that a hypervisor plays: that one is another CPU. A device of a board
// goes to memory from outside that domain: dma_rmb and dma_wmb below.
//
// Today on QEMU TCG (in-order execution) this is a no-op in practice,
// but emitting it preserves correctness on real ARM cores (the v1.0
// deployment target). The cost is one barrier instruction per used.idx
// read.
#[inline(always)]
pub fn virtio_rmb() {
    unsafe { asm!("dmb ishld", options(nostack, preserves_flags)) }
}

// The same for a device of a board that goes to memory by itself. It stands
// outside the CPUs' inner shareable domain, and a buffer that is not cacheable
// is outer shareable, so an `ish` barrier need not order anything for it.
// Linux's names, and what they compile to there.
//
// dma_rmb: after the device has said that it is done (a register, or an owner
// bit in the buffer) and before what it has written is read.
#[inline(always)]
pub fn dma_rmb() {
    unsafe { asm!("dmb oshld", options(nostack, preserves_flags)) }
}

// dma_wmb: after a buffer or a descriptor is written and before the write that
// lets the device at it, be that an owner bit or a register.
#[inline(always)]
pub fn dma_wmb() {
    unsafe { asm!("dmb oshst", options(nostack, preserves_flags)) }
}

// =============================================================================
// _start — entry point.
// =============================================================================
//
// The kernel's userland_enter delivers control here with sp pointing at the
// System V startup frame's argc word (EXEC_USER_STACK_TOP - frame_size;
// kernel/include/thylacine/exec.h "Shape A / Shape B"). _start captures the
// argv frame for env::args() (DOC-GAP G03) BEFORE any prologue runs — a
// function prologue moves sp, so the capture has to be the very first thing
// _start does — then calls the app's rs_main() through a tiny Rust shim that
// stashes (argc, argv) into process-global statics. Defined in asm for full
// control over the BTI marker + the pre-prologue sp read; mirrors
// usr/lib/libt/src/start.S (the C side's _start).
//
// Both startup shapes are handled by the SAME capture: argc lives at [sp]
// and argv[] begins at sp + 8 in both Shape A (argc = 0; env::args() then
// reports no operands) and Shape B (real argc + argv).
//
// Flow:
//   bti c                       — BTI landing pad for indirect entry.
//   ldr x0, [sp]                — x0 := argc       (startup frame[0])
//   add x1, sp, #8              — x1 := &argv[0]   (startup frame + 8)
//   bl __libthyla_rt_start      — stash (argc, argv); x0 := rs_main()
//   mov x8, T_SYS_EXITS         — syscall number
//   svc #0                      — never returns
//   wfe + b 1b                  — defensive: SYS_EXITS doesn't return, but
//                                 if the kernel were to deliver us back
//                                 (impossible at v1.0), park forever.
//
// ENTRY(_start) in usr/scripts/aarch64-userspace.ld keeps _start as a
// liveness root, so the linker pulls this symbol from libthyla-rs.rlib
// even though no Rust code references it directly.
#[cfg(not(feature = "host-test"))]
global_asm!(
    ".section .text._start, \"ax\"",
    ".globl _start",
    ".type _start, %function",
    "_start:",
    "    bti     c",                       // BTI landing pad for indirect entry
    "    ldr     x0, [sp]",                // x0 := argc        (startup frame[0])
    "    add     x1, sp, #8",              // x1 := &argv[0]    (startup frame + 8)
    "    bl      __libthyla_rt_start",     // stash (argc, argv); x0 := rs_main()
    "    mov     x8, #0",                  // T_SYS_EXITS
    "    svc     #0",                      // never returns
    "1:  wfe",                             // defensive; SYS_EXITS doesn't return
    "    b       1b",
    ".size _start, .-_start",
);

// =============================================================================
// LINEAGE L-3b: rfork(RFPROC|RFMEM) -- the returns-twice primitive.
// =============================================================================
//
// SYS_RFORK cannot be wrapped by an ordinary `asm!` the way every other
// syscall here is, and the reason is worth stating rather than discovering:
// the child comes back on a DIFFERENT STACK.
//
// After the eret, the child holds every one of the parent's registers except
// x0 -- including x29 (frame pointer) and x30 (link register), both of which
// point into the PARENT's stack -- while SP points at fresh, empty memory.
// So the child's frame pointer and its stack pointer describe two different
// stacks. Any compiler-generated access to a local, any epilogue, any `ret`
// would read or write the wrong one. A Rust wrapper that returned 0 into safe
// code would be handing the child a frame that does not exist.
//
// musl's aarch64 clone.s solves this the only way it can be solved, and this
// is a transliteration of it: the caller's function pointer and argument are
// pushed onto the CHILD's stack before the syscall, and the child's very first
// act is to pop them and `blr` -- which establishes a fresh, correct frame on
// its own stack before any compiled code runs. The child never returns to this
// wrapper, so there is no stale frame to return through.
//
// # Safety
//
// - `stack_top` must be the TOP of a writable region the child owns
//   exclusively, 16-byte aligned, and must not overlap the caller's stack.
//   The kernel rejects zero / misaligned / non-user / equal-to-caller's-SP,
//   but it cannot see an overlap, and an overlapping stack corrupts both
//   Procs silently.
// - `entry` must not return. It runs on a stack with no caller beneath it;
//   this shim exits the child if it does return, but that is a backstop, not
//   a contract to rely on.
// - The child shares the address space, so `arg` may point at anything the
//   parent can see -- that sharing is the whole point -- but the two Procs are
//   then racing over it, with no synchronisation this primitive provides.
//
// Returns the child's pid to the parent, or a negative errno. Never returns
// in the child.
#[cfg(not(feature = "host-test"))]
global_asm!(
    ".section .text.__thyla_rfork_spawn, \"ax\"",
    ".globl __thyla_rfork_spawn",
    ".type __thyla_rfork_spawn, %function",
    // x0 = flags, x1 = stack_top, x2 = tls, x3 = entry, x4 = arg
    "__thyla_rfork_spawn:",
    "    bti     c",
    // Seed the CHILD's stack with (entry, arg) and hand the kernel the
    // adjusted pointer. Pre-index so x1 IS the child's initial SP.
    "    stp     x3, x4, [x1, #-16]!",
    // NOTE: this literal must track T_SYS_RFORK above -- naked asm cannot see
    // the const, so this file carries the number TWICE and only this comment
    // couples them. An edit that moves the const and leaves this behind
    // compiles, links, boots, and calls the wrong syscall.
    "    mov     x8, #105",               // T_SYS_RFORK
    "    svc     #0",
    "    cbz     x0, 1f",                 // x0 == 0 -> we are the CHILD
    "    ret",                            // parent: x0 = child pid, or -errno
    // Child. SP is its own; x29/x30 still point into the parent's stack, so
    // nothing may touch a frame until after the blr establishes one.
    "1:  ldp     x1, x0, [sp], #16",      // x1 := entry, x0 := arg
    "    mov     x29, #0",                // terminate the frame chain here --
    "    mov     x30, #0",                // a backtrace must not walk into the
    "    blr     x1",                     // parent's stack
    "    mov     x8, #0",                 // T_SYS_EXITS -- backstop if entry returns
    "    mov     x0, #0",
    "    svc     #0",
    "2:  wfe",
    "    b       2b",
    ".size __thyla_rfork_spawn, .-__thyla_rfork_spawn",
);

extern "C" {
    fn __thyla_rfork_spawn(flags: u64, stack_top: u64, tls: u64,
                           entry: extern "C" fn(u64) -> !, arg: u64) -> i64;
}

/// Fork a child that shares this Proc's address space and runs `entry(arg)`
/// on `stack_top`. Returns the child pid; never returns in the child.
///
/// # Safety
/// See `__thyla_rfork_spawn` above: `stack_top` must be exclusively the
/// child's, 16-aligned, and non-overlapping with the caller's stack; `entry`
/// must not return.
pub unsafe fn rfork_spawn(stack_top: u64, tls: u64,
                          entry: extern "C" fn(u64) -> !, arg: u64) -> i64 {
    __thyla_rfork_spawn(T_RFPROC | T_RFMEM, stack_top, tls, entry, arg)
}

// =============================================================================
// Native runtime argv capture (DOC-GAP G03).
// =============================================================================
//
// _start hands (argc, &argv[0]) to this shim, which records them for
// env::args() and then calls the app's rs_main(). A non-naked fn is correct
// here because _start already captured argc/argv into x0/x1 before this
// shim's prologue could move sp; the values arrive as ordinary C arguments.
//
// The stores are Release and rt_raw_args' loads are Acquire so a peer thread
// (which gets its own stack but shares this address space) observes the
// values; in practice they are written exactly once at startup before any
// thread is spawned, but the ordering makes the cross-thread read
// unimpeachable rather than relying on the spawn syscall's barrier.

use core::sync::atomic::{AtomicPtr, AtomicUsize, Ordering};

static RT_ARGC: AtomicUsize = AtomicUsize::new(0);
static RT_ARGV: AtomicPtr<*const u8> = AtomicPtr::new(core::ptr::null_mut());

extern "C" {
    fn rs_main() -> i64;
}

// What the program and the assembly above provide in a real image.
#[cfg(feature = "host-test")]
mod host_test_symbols {
    #[no_mangle]
    extern "C" fn rs_main() -> i64 {
        -38
    }
    #[no_mangle]
    extern "C" fn __thyla_rfork_spawn() -> i64 {
        -38
    }
    #[no_mangle]
    static __thyla_image_start: u8 = 0;
    #[no_mangle]
    static __thyla_image_end: u8 = 0;
    #[no_mangle]
    static __thyla_data_start: u8 = 0;
    #[no_mangle]
    static __thyla_data_end: u8 = 0;
}

#[no_mangle]
unsafe extern "C" fn __libthyla_rt_start(argc: usize, argv: *const *const u8) -> i64 {
    RT_ARGC.store(argc, Ordering::Release);
    RT_ARGV.store(argv as *mut *const u8, Ordering::Release);
    capture_auxv(argc, argv);
    // #237: mask the `pipe` note by default -- a native Rust program that writes
    // to a closed pipe gets EPIPE, not death (the kernel's I-19 default is now
    // TERMINATE; a program unmasks T_NOTE_BIT_PIPE to opt into Plan 9 pipe-death).
    // A native Proc resets note_mask to 0 at exec, so a plain SET is correct. The
    // libt (C) _start carries the identical mask for C-native bins.
    //
    // SCOPE: note_mask is per-thread, and a thread started via thread::spawn_raw
    // starts with its creator's mask (ARCH 7.6.2), so every thread main makes, and
    // every thread they make, inherits this mask too. A thread that wants
    // pipe-death unmasks NOTE_BIT_PIPE itself.
    let _ = t_note_mask(1u64 << T_NOTE_BIT_PIPE, core::ptr::null_mut());
    rs_main()
}

/// The captured (argc, &argv[0]) from process startup. Returns `(0, null)`
/// shaped values only before `_start` runs (never observable from app code).
/// Backs `env::args()`.
#[inline]
pub(crate) fn rt_raw_args() -> (usize, *const *const u8) {
    let argc = RT_ARGC.load(Ordering::Acquire);
    let argv = RT_ARGV.load(Ordering::Acquire) as *const *const u8;
    (argc, argv)
}

// =============================================================================
// Monotonic-clock vDSO (Thylacine #343). The kernel maps a read-only
// timekeeping page into every Proc and delivers its VA in the AT_VDSO_CLOCK
// auxv entry. Reading CNTVCT_EL0 (EL0-enabled by the kernel) + this page
// computes CLOCK_MONOTONIC / CLOCK_REALTIME with NO syscall. See
// docs/VDSO-DESIGN.md + kernel/include/thylacine/vdso.h. Best-effort: if the
// page is absent (an older kernel, or an exec OOM left no AT_VDSO_CLOCK), the
// clock reads fall back to t_clock_gettime.
// =============================================================================

const AT_NULL_TAG: usize = 0;
const AT_HWCAP_TAG: usize = 16; // standard SysV AT_HWCAP (CF-4 A)
const AT_VDSO_CLOCK_TAG: usize = 0x5654;
const AT_STACK_BASE_TAG: usize = 0x5342;
const AT_STACK_SIZE_TAG: usize = 0x5353;
const VDSO_CLOCK_MAGIC: u64 = 0x5644534f4c4b3031; // "VDSOLK01"
const VDSO_CLOCK_VERSION: u64 = 1;

// Mirror of struct vdso_clock (kernel/include/thylacine/vdso.h): 64 bytes.
#[repr(C)]
struct VdsoClock {
    magic: u64,
    version: u64,
    freq: u64,           // CNTVCT Hz (write-once before smp_init)
    wall_offset_ns: u64, // CLOCK_REALTIME = mono + this (atomic; settime updates)
    _reserved: [u64; 4],
}

// The validated page pointer, or null to fall back to the syscall. Set once in
// capture_vdso_clock at startup; read-only thereafter (Release/Acquire so a peer
// thread sharing the address space observes it).
static RT_VDSO_CLOCK: AtomicPtr<VdsoClock> = AtomicPtr::new(core::ptr::null_mut());

static RT_STACK_BASE: AtomicUsize = AtomicUsize::new(0);
static RT_STACK_SIZE: AtomicUsize = AtomicUsize::new(0);

/// The lowest usable address of the initial thread's stack, as exec mapped it, or 0 where
/// no exec said so (a host test). A peer thread runs on another stack.
pub fn stack_base() -> usize {
    RT_STACK_BASE.load(Ordering::Acquire)
}

/// The size of the initial thread's stack, or 0 where no exec said so.
pub fn stack_size() -> usize {
    RT_STACK_SIZE.load(Ordering::Acquire)
}

// Walk the auxv (after argv + envp on the initial stack -- the _start frame
// gives argc + &argv[0]) once, servicing every tag we care about: AT_VDSO_CLOCK
// (validate magic/version/freq and cache the page), AT_HWCAP (publish
// FEAT_LSE to the outline-atomics helpers), AT_STACK_BASE and AT_STACK_SIZE. One walk, because the auxv is short
// and a second pass would cost another cache-cold stride for no benefit.
unsafe fn capture_auxv(argc: usize, argv: *const *const u8) {
    if argv.is_null() {
        return;
    }
    // argv[argc] is the NULL terminator; argv[argc+1] is envp[0]. Skip envp to
    // its NULL terminator, then the separator lands us on auxv[0].
    let mut p = argv.add(argc + 1);
    while !(*p).is_null() {
        p = p.add(1);
    }
    p = p.add(1);
    let mut a = p as *const usize; // auxv: (tag, val) pairs, AT_NULL-terminated
    loop {
        let tag = *a;
        if tag == AT_NULL_TAG {
            return;
        }
        match tag {
            AT_VDSO_CLOCK_TAG => {
                let pg = *a.add(1) as *const VdsoClock;
                if !pg.is_null()
                    && (*pg).magic == VDSO_CLOCK_MAGIC
                    && (*pg).version == VDSO_CLOCK_VERSION
                    && (*pg).freq != 0
                {
                    RT_VDSO_CLOCK.store(pg as *mut VdsoClock, Ordering::Release);
                }
            }
            AT_HWCAP_TAG => publish_have_lse_atomics(*a.add(1)),
            AT_STACK_BASE_TAG => RT_STACK_BASE.store(*a.add(1), Ordering::Release),
            AT_STACK_SIZE_TAG => RT_STACK_SIZE.store(*a.add(1), Ordering::Release),
            _ => {}
        }
        a = a.add(2);
    }
}

// =============================================================================
// FEAT_LSE publication for outline atomics (W1u-b, #71).
// =============================================================================
//
// W1u-a compiled every Rust binary with `+outline-atomics`, so an atomic RMW
// becomes `bl __aarch64_<op>`, and that helper branches on the byte
// `__aarch64_have_lse_atomics`: set -> one LSE instruction; clear -> an LL/SC
// retry loop. compiler_builtins DEFINES the byte (zero-initialized) and never
// sets it -- on a bare-metal target there is no OS for it to ask. Thylacine has
// one: the kernel publishes AT_HWCAP (arch/arm64/hwfeat.c, landed by CF-4 A),
// so _start answers the question the helpers are asking.
//
// Leaving it clear is CORRECT on every ARMv8 part -- LL/SC is the v8.0 floor --
// which is what let W1u-a land the A72 fix on its own. This is purely the speed
// half: it must never be set on a core whose AT_HWCAP does not claim ATOMICS,
// because a false positive is a `snare:ill` on the first atomic.
//
// The `+lse` bit is 8, matching the kernel's THWCAP_ATOMICS, musl's
// bits/hwcap.h, and compiler-rt's cpu_model/aarch64/hwcap.inc.
const HWCAP_ATOMICS: usize = 1 << 8;

// The raw AT_HWCAP word as delivered by this exec. Zero means "the auxv walk
// never saw the tag" -- distinguishable from a real word because the kernel
// always reports at least FP|ASIMD (arch/arm64/hwfeat.c), which is what lets a
// prover tell a broken walk apart from a featureless CPU.
static RT_HWCAP: AtomicUsize = AtomicUsize::new(0);

extern "C" {
    // Defined (hidden, zero-init BSS) by compiler_builtins' outline-atomics
    // support; every __aarch64_* helper loads it with a plain `ldrb`. Hidden
    // visibility bounds it to this link unit, which is what makes a per-binary
    // store the right granularity -- there is no shared copy to race.
    static __aarch64_have_lse_atomics: core::sync::atomic::AtomicU8;
}

// Store-release rather than a plain byte store: the helpers read it with a
// relaxed `ldrb` from every thread, and a peer thread's address space is
// published by the spawn syscall (a full barrier) long after this runs, so the
// release side is free and makes the pairing explicit instead of implied.
// AtomicU8::store lowers to `stlrb` -- a plain store-release, NOT an RMW, so it
// does not itself route through an outline helper.
#[inline]
fn publish_have_lse_atomics(hwcap: usize) {
    RT_HWCAP.store(hwcap, Ordering::Release);
    if hwcap & HWCAP_ATOMICS != 0 {
        // SAFETY: the symbol is a single byte owned by compiler_builtins,
        // written exactly once here before rs_main() and read-only thereafter.
        unsafe { __aarch64_have_lse_atomics.store(1, Ordering::Release) };
    }
}

/// The `AT_HWCAP` feature word this process was exec'd with, or 0 if the auxv
/// carried no such tag. Bit meanings are Linux uapi (`HWCAP_*`); the kernel
/// derives the word from the CPU ID registers at boot.
#[inline]
pub fn hwcap() -> usize {
    RT_HWCAP.load(Ordering::Acquire)
}

/// Whether the outline-atomics helpers in THIS binary will take their FEAT_LSE
/// arm. Reads the same byte `__aarch64_cas*` / `__aarch64_ldadd*` / ... branch
/// on, so it reports what the CPU is actually executing -- not a cached guess.
/// Must equal `hwcap() & HWCAP_ATOMICS != 0`; a prover asserting that agreement
/// catches both a broken auxv walk and a false positive that would `snare:ill`
/// on an ARMv8.0 core.
#[inline]
pub fn have_lse_atomics() -> bool {
    // SAFETY: a plain byte read of a symbol written once at startup.
    unsafe { __aarch64_have_lse_atomics.load(Ordering::Acquire) != 0 }
}

#[inline(always)]
fn read_cntvct<const ORDERED: bool>() -> u64 {
    let cnt: u64;
    // SAFETY: CNTVCT_EL0 is EL0-readable (the kernel sets CNTKCTL_EL1.EL0VCTEN);
    // ISB is permitted at EL0. Both instructions preserve stack and flags.
    // Counter monotonicity alone does not order speculative reads. Keep
    // the pair in one asm block for device clocks. The board packers
    // extend that rule to shared sleep paths and check the linked pair.
    // Neither instruction substitutes for MMIO or DMA synchronization.
    unsafe {
        if ORDERED || cfg!(feature = "ordered-counter") {
            core::arch::asm!("isb", "mrs {c}, cntvct_el0", c = out(reg) cnt,
                             options(nostack, preserves_flags));
        } else {
            core::arch::asm!("mrs {c}, cntvct_el0", c = out(reg) cnt,
                             options(nomem, nostack, preserves_flags));
        }
    }
    cnt
}

/// Nanoseconds for `clk_id` (T_CLOCK_REALTIME / T_CLOCK_MONOTONIC) read from the
/// vDSO page, or None if the page is absent (caller falls back to the syscall).
/// Replicates the kernel's timer_now_ns() split form (no u64 overflow), so the
/// value is bit-identical to SYS_CLOCK_GETTIME at the same instant.
#[inline]
pub(crate) fn vdso_now_ns<const ORDERED: bool>(clk_id: u64) -> Option<u64> {
    let pg = RT_VDSO_CLOCK.load(Ordering::Acquire);
    if pg.is_null() {
        return None;
    }
    // SAFETY: pg is a validated, kernel-mapped RO page; freq is write-once
    // non-zero; wall_offset_ns is a single aligned u64 (read volatile so the
    // kernel's atomic settime update is observed, never cached).
    unsafe {
        let freq = (*pg).freq;
        let cnt = read_cntvct::<ORDERED>();
        let mono = (cnt / freq) * 1_000_000_000 + (cnt % freq) * 1_000_000_000 / freq;
        if clk_id == T_CLOCK_REALTIME {
            Some(mono.wrapping_add(core::ptr::read_volatile(&(*pg).wall_offset_ns)))
        } else {
            Some(mono)
        }
    }
}

/// `(CLOCK_MONOTONIC, CLOCK_REALTIME)` in ns from ONE counter sample, or None if
/// the vDSO page is absent.
///
/// Not merely two `vdso_now_ns` calls spliced together: both values derive from
/// a single `CNTVCT_EL0` read, so `realtime - monotonic` is exactly the wall
/// offset with no interval between the samples. That difference IS boot wall
/// time (`/proc/stat`'s `btime`), and computing it from two separately-sampled
/// clocks lets any delay between them -- a preemption, an interrupt -- leak in
/// as error.
#[inline]
pub(crate) fn vdso_now_pair_ns() -> Option<(u64, u64)> {
    let pg = RT_VDSO_CLOCK.load(Ordering::Acquire);
    if pg.is_null() {
        return None;
    }
    // SAFETY: as vdso_now_ns -- a validated kernel-mapped RO page, write-once
    // non-zero freq, and a single aligned u64 read volatile so a concurrent
    // settime update is observed rather than cached.
    unsafe {
        let freq = (*pg).freq;
        let cnt = read_cntvct::<false>();
        let mono = (cnt / freq) * 1_000_000_000 + (cnt % freq) * 1_000_000_000 / freq;
        let real = mono.wrapping_add(core::ptr::read_volatile(&(*pg).wall_offset_ns));
        Some((mono, real))
    }
}

// =============================================================================
// Panic handler.
// =============================================================================
//
// Required by no_std: one line (`last_words`), then status 1. The line goes to fd 2 only where that
// is a terminal. A program that was started without standard files has something else there, a
// connection or a file of its own, and says it on the kernel's console, as services do. One that
// asked for it (`last_words::withhold`) says nothing.
#[cfg(not(feature = "host-test"))]
#[panic_handler]
fn panic(info: &PanicInfo) -> ! {
    if last_words::withheld() {
        // SAFETY: SVC wrapper; does not return.
        unsafe { t_exits(1) }
    }
    let (file, line) = info.location().map_or(("?", 0), |l| (l.file(), l.line()));
    let name = env::args().next().unwrap_or(b"?");
    let said = last_words::Line::new(name, file, line, info.message().as_str(), alloc::refused());
    let said = said.bytes();
    // SAFETY: SVC wrappers over the live line.
    unsafe {
        if !matches!(fd_devclass(2), Some(b'c') | Some(b't'))
            || t_write(2, said.as_ptr(), said.len()) != said.len() as i64
        {
            let _ = t_puts(said.as_ptr(), said.len());
        }
        t_exits(1)
    }
}

// =============================================================================
// Best-effort stdout/stderr formatting macros (DOC-GAP G05).
// =============================================================================
//
// `print!`/`println!`/`eprint!`/`eprintln!` format to fd 1 / fd 2 via the
// io::{Stdout, Stderr} handles. They are BEST-EFFORT: a write error (e.g. an
// unwired fd 1 on a standalone run -- DOC-GAP G06) is swallowed, so a program
// whose output is optional does not spuriously fail. A program that must know
// whether output reached its sink uses `io::stdout().write_all(...)?` directly.
//
// Exported at the crate root, so callers write `libthyla_rs::println!(...)`.
// `$crate` keeps the expansion hygienic without the caller importing the io
// traits.

/// Format to standard output (fd 1), best-effort. See the module note.
#[macro_export]
macro_rules! print {
    ($($arg:tt)*) => {{
        let _ = <$crate::io::Stdout as $crate::io::Write>::write_fmt(
            &mut $crate::io::stdout(), core::format_args!($($arg)*));
    }};
}

/// Format to standard output (fd 1) followed by a newline, best-effort.
#[macro_export]
macro_rules! println {
    () => {{
        let _ = <$crate::io::Stdout as $crate::io::Write>::write_all(
            &mut $crate::io::stdout(), b"\n");
    }};
    // The line AND its newline in one write (Stdout::write_fmt formats the
    // whole statement first): a newline written separately let another
    // writer's line glue onto this one's end.
    ($($arg:tt)*) => {{
        $crate::print!("{}\n", core::format_args!($($arg)*));
    }};
}

/// Format to standard error (fd 2), best-effort.
#[macro_export]
macro_rules! eprint {
    ($($arg:tt)*) => {{
        let _ = <$crate::io::Stderr as $crate::io::Write>::write_fmt(
            &mut $crate::io::stderr(), core::format_args!($($arg)*));
    }};
}

/// Format to standard error (fd 2) followed by a newline, best-effort.
#[macro_export]
macro_rules! eprintln {
    () => {{
        let _ = <$crate::io::Stderr as $crate::io::Write>::write_all(
            &mut $crate::io::stderr(), b"\n");
    }};
    ($($arg:tt)*) => {{
        $crate::eprint!("{}\n", core::format_args!($($arg)*));
    }};
}

// D7: explicit login-only factory role; never a fork-grantable capability.
pub const T_SPAWN_PERM_SESSION_REGISTRY: u64 = 1 << 11;
pub const T_SYS_SRV_REGISTRY_NEW: u64 = 134;
#[repr(C)]
#[derive(Clone, Copy)]
pub struct SrvRoute { pub name_len: u32, pub reserved: u32, pub name: [u8; 32] }
const _: () = assert!(core::mem::size_of::<SrvRoute>() == 40);
#[inline(always)]
pub unsafe fn t_srv_registry_new(source: i64, routes: *const SrvRoute, count: usize, flags: u64) -> i64 {
    let mut x0 = source;
    asm!(svc!(), inlateout("x0") x0, in("x1") routes, in("x2") count,
         in("x3") flags, in("x8") T_SYS_SRV_REGISTRY_NEW, options(nostack));
    x0
}

/// Native descriptor metadata, not a lifetime pin. Returns -EBADF if absent.
pub const T_SYS_HANDLE_FLAGS_GET: u64 = 129;
pub const T_HANDLE_CLOSE_ON_EXEC: u64 = 1;
/// `t_handle_dup_to` only: the target is a floor (lowest free at or above).
pub const T_HANDLE_DUP_LOWEST: u64 = 2;
/// `t_handle_dup_to` only, without `T_HANDLE_DUP_LOWEST`: the source number is
/// free afterwards.
pub const T_HANDLE_MOVE: u64 = 4;
/// `t_handle_dup_to_expected` sets it: replace the named file or nothing.
pub const T_HANDLE_EXPECT: u64 = 8;
/// `t_handle_flags_get`'s open-file status beside bit0 (kernel SYS_HANDLE_STATUS_*).
pub const T_HANDLE_STATUS_OMODE_SHIFT: u64 = 8;
pub const T_HANDLE_STATUS_OMODE_MASK: u64 = 0x300;
pub const T_HANDLE_STATUS_NONBLOCK: u64 = 0x400;
pub const T_HANDLE_STATUS_APPEND: u64 = 0x800;
pub unsafe fn t_handle_flags_get(fd: i64) -> i64 {
    let mut x0 = fd;
    asm!(svc!(), inout("x0") x0, in("x8") T_SYS_HANDLE_FLAGS_GET,
         options(nostack));
    x0
}
pub const T_SYS_HANDLE_FLAGS_SET: u64 = 130;
pub const T_SYS_HANDLE_DUP_TO: u64 = 131;
/// Set caller-local descriptor flags. Returns raw native negative errno.
pub unsafe fn t_handle_flags_set(fd: i64, flags: u64) -> i64 {
    let mut x0 = fd as u64;
    asm!(svc!(), inout("x0") x0, in("x1") flags,
         in("x8") T_SYS_HANDLE_FLAGS_SET, options(nostack));
    x0 as i64
}
/// Atomically replace a distinct caller-local target; preserve source rights.
pub unsafe fn t_handle_dup_to(source: i64, target: i64, flags: u64) -> i64 {
    let mut x0 = source as u64;
    asm!(svc!(), inout("x0") x0, in("x1") target as u64, in("x2") flags,
         in("x8") T_SYS_HANDLE_DUP_TO, options(nostack));
    x0 as i64
}
/// The same, when `target` names the file (`devno`, `qid_path`) that fstat told: a target
/// that is free by now or names another file is `-T_E_STALE`, and nothing has changed.
pub unsafe fn t_handle_dup_to_expected(source: i64, target: i64, flags: u64, devno: u64, qid_path: u64) -> i64 {
    let mut x0 = source as u64;
    asm!(svc!(), inout("x0") x0, in("x1") target as u64, in("x2") flags | T_HANDLE_EXPECT,
         in("x3") devno, in("x4") qid_path, in("x8") T_SYS_HANDLE_DUP_TO, options(nostack));
    x0 as i64
}
pub const T_SYS_GETPPID: u64 = 132;
/// The caller's parent's pid, 0 when that parent is kproc or there is none
/// (vote 2026-10-14 #6).
#[inline(always)]
pub unsafe fn t_getppid() -> i64 {
    let mut x0: i64 = 0;
    asm!(svc!(), inlateout("x0") x0, in("x8") T_SYS_GETPPID, options(nostack));
    x0
}
pub const T_SYS_UMASK: u64 = 133;
/// Set the caller's creation mask and return the previous one (IDENTITY-DESIGN
/// 9.7 M8). A mask with a bit outside 0o777 is `-T_E_INVAL` and changes nothing.
#[inline(always)]
pub unsafe fn t_umask(mask: u64) -> i64 {
    let mut x0 = mask;
    asm!(svc!(), inout("x0") x0, in("x8") T_SYS_UMASK, options(nostack));
    x0 as i64
}
pub const T_SYS_FILE_LOCK: u64 = 137;
/// `t_file_lock`'s op word (kernel SYS_FILE_LOCK_*): a type, then the flags.
pub const T_FILE_LOCK_RD: u64 = 0;
pub const T_FILE_LOCK_WR: u64 = 1;
pub const T_FILE_LOCK_UN: u64 = 2;
pub const T_FILE_LOCK_TYPE_MASK: u64 = 0xf;
pub const T_FILE_LOCK_WAIT: u64 = 0x10;
pub const T_FILE_LOCK_TEST: u64 = 0x20;
pub const T_FILE_LOCK_PROC: u64 = 0x40;
pub const T_FILE_LOCK_FLAGS_ALL: u64 = T_FILE_LOCK_WAIT | T_FILE_LOCK_TEST | T_FILE_LOCK_PROC;
/// A TEST's answer: type `T_FILE_LOCK_UN` when the lock would be granted,
/// else the first conflicting lock (len 0 = to the end of the file).
#[repr(C)]
#[derive(Clone, Copy, Default, Debug)]
pub struct TFileLock {
    pub type_: u8,
    pub _pad0: [u8; 7],
    pub start: u64,
    pub len: u64,
    pub pid: i32,
    pub _pad1: u32,
}
const _: () = assert!(core::mem::size_of::<TFileLock>() == 32);
const _: () = assert!(core::mem::offset_of!(TFileLock, start) == 8);
const _: () = assert!(core::mem::offset_of!(TFileLock, len) == 16);
const _: () = assert!(core::mem::offset_of!(TFileLock, pid) == 24);
/// A byte-range lock the file's server holds (ARCH 9.6.11). With
/// `T_FILE_LOCK_PROC` the Proc owns it (POSIX F_SETLK), otherwise the open
/// file does (OFD, flock). Returns 0 or a raw native negative errno.
pub unsafe fn t_file_lock(fd: i64, op: u64, start: u64, len: u64,
                          out: *mut TFileLock) -> i64 {
    let mut x0 = fd as u64;
    asm!(svc!(), inout("x0") x0, in("x1") op, in("x2") start, in("x3") len,
         in("x4") out, in("x8") T_SYS_FILE_LOCK, options(nostack));
    x0 as i64
}
