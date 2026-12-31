// Userspace syscall dispatch (P3-Ec).
//
// Per ARCHITECTURE.md §13 (syscalls). Plan 9 Thylacine uses a small
// syscall surface — at v1.0 P3-Ec the absolute minimum to demonstrate
// userspace runs:
//
//   SYS_EXITS(status)    — terminate calling process. Maps to kernel
//                           exits("ok"/"fail") based on status==0 / !=0.
//                           Never returns.
//   SYS_PUTS(buf, len)   — write `len` bytes from `buf` to the log: what
//                           a program says about itself. #76: goes through
//                           the console's one writer, so it is atomic
//                           against every other console write. It is on the
//                           serial line and on the screen of a console
//                           renderer, or on the serial line alone if the
//                           renderer asks for that (DISPLAY-MODES.md 3.5). What a person has to
//                           know belongs on a console descriptor.
//                           Returns the count ACCEPTED, which may
//                           be short of `len` if the #67 stalled-consumer
//                           deadline or a #811 death cuts the write off;
//                           -1 on argument validation failure (NULL /
//                           oversized / bad user VA) or a copy-in fault.
//
// AArch64 ABI (matches Linux for familiarity):
//   x8       = syscall number
//   x0..x5   = arguments (positional)
//   x0       = return value
//
// EL0 issues `svc #imm` (imm currently ignored at v1.0 — Phase 5+ may
// use it as a class selector). The hardware delivers a sync exception
// at EL1 with EC=0x15 (EC_SVC_AARCH64). exception_sync_lower_el routes
// to syscall_dispatch.
//
// Phase 5+ extends with the full Thylacine syscall set: open / close /
// read / write / mount / bind / rfork / wait / mmap / munmap /
// notify / etc. Each syscall lands in its own translation unit; this
// header just lists numbers + the dispatch entry.

#ifndef THYLACINE_SYSCALL_H
#define THYLACINE_SYSCALL_H

#include <thylacine/errno.h>
#include <thylacine/types.h>

#ifdef KERNEL_TESTS
#include <thylacine/caps.h>       // caps_t, in the tests' declarations below
#include <thylacine/handle.h>     // hidx_t, likewise
#include <thylacine/vivarium.h>   // enum viv_signote, struct viv_ksigaction, likewise
#endif

// Syscall numbers. v1.0 P3-Ec stable; new syscalls append.
enum {
    SYS_EXITS       = 0,
    SYS_PUTS        = 1,
    // P4-Ib: hardware-handle creation + IRQ wait. Caller must hold
    // CAP_HW_CREATE (proc->caps). Returns hidx_t handle index (>=0)
    // on success; -T_E_ACCES on permission denied (no CAP_HW_CREATE, a
    // resource outside a narrowed allowance, a revoke that wins the race to
    // the commit); -T_E_MFILE on a full handle table; otherwise an errno
    // per cause: -T_E_INVAL for a bad argument or an inadmissible kind,
    // -T_E_BUSY for a resource already claimed, -T_E_NOSPC for a full claim
    // table, -T_E_NOMEM for OOM. The DMA creates answer the same.
    // Maps to specs/handles.tla HandleAlloc with k \in HwKObjs precondition.
    SYS_MMIO_CREATE = 2,    // arg: pa (x0), size (x1), rights (x2)
    SYS_IRQ_CREATE  = 3,    // arg: intid (x0), rights (x1)
    SYS_IRQ_WAIT    = 4,    // arg: handle (x0)
    // P4-Ic2: install a user-VA mapping for a KObj_MMIO handle. arg:
    // handle (x0), vaddr (x1), prot (x2). The Burrow + VMA carry the
    // KObj_MMIO ref so the mapping lifetime is bound to the proc's
    // address space (proc exit → VMA tear-down → burrow_release_mapping
    // → final unref of the kobj_mmio). 0; -T_E_NOMEM when a page table is
    // refused, with nothing mapped (ARCH 6.5); -1 for the rest.
    SYS_MMIO_MAP    = 5,    // arg: handle (x0), vaddr (x1), prot (x2)
    // P4-Ic5b1b: DMA-buffer allocation + mapping. Caller must hold
    // CAP_HW_CREATE. Distinct from MMIO at the syscall level because
    // the kernel chooses the PA (via alloc_pages) instead of the caller
    // specifying it.
    //
    // SYS_DMA_CREATE allocates a contiguous pinned page chunk of `size`
    // bytes (page-aligned, ≤ KOBJ_DMA_MAX_SIZE) and returns a KOBJ_DMA
    // handle. The PA is stable for the handle's lifetime; the kernel
    // doesn't migrate the pages.
    //
    // On a board whose devices do not reach all of its memory, or do not see the
    // CPU's caches, the buffer comes from a part of it that is kept for them:
    //   - It is not cacheable. There is no cache to clean, exclusive and atomic
    //     instructions have no defined effect in it, and a barrier still has to
    //     order the writes before the one that starts the device: of the outer
    //     shareable domain (`dmb oshst`), for an inner one does not reach it.
    //   - Once its address was told (SYS_DMA_MAP, SYS_DMA_SEGMENTS) its pages go to
    //     nobody again before the machine starts anew, also when the driver closes
    //     the handle itself. A driver makes its buffers once and keeps them.
    //     -T_E_NOMEM: that part is used up, or the board has none.
    //   - 4 MiB in one piece, exactly, are to be had by a Proc whose own
    //     allowance is as large: a frame of a panel.
    //   - The address is the CPU's. What the device has to be told is another one
    //     where its bus has `dma-ranges`; the driver works it out from there.
    //
    // SYS_DMA_MAP installs a user-VA mapping for an existing KOBJ_DMA
    // handle and returns the underlying PA so the driver can embed it
    // into device-visible descriptors (VirtIO virtqueue rings etc.).
    // Returns a non-negative PA on success; -T_E_NOMEM when a page table
    // is refused, with nothing mapped; -1 on any other failure. PA fits in
    // 40 bits (IPS bound at v1.0) so the sign bit is never set for a
    // valid PA; a negative return is an error, but for SYS_DMA_MAP_PA_SCATTERED.
    //
    // An address is told once and for good. A driver whose device the kernel may be
    // unable to stop (an allowance with anything but virtio slots and PCI functions in
    // it, or with no registers at all) has the pages of any buffer whose address it was
    // told until the machine starts anew, on every board. A weave or a GPU BO has no
    // address for a program without registers: SYS_DMA_MAP maps it and answers
    // SYS_DMA_MAP_PA_SCATTERED, SYS_DMA_SEGMENTS -1. Another program's device goes to it by
    // SYS_SEAT_IMPORT, and that one is told. Where no part of the memory is kept for devices,
    // 64 MiB may go this way; after that such a driver is told no address: SYS_DMA_MAP
    // answers -T_E_NOMEM and has mapped nothing, and so does SYS_DMA_SEGMENTS. A buffer in
    // several pieces has no one address to tell, so that one is still mapped
    // (SYS_DMA_MAP_PA_SCATTERED), and its list is refused.
    SYS_DMA_CREATE  = 6,    // arg: size (x0), rights (x1)
    SYS_DMA_MAP     = 7,    // arg: handle (x0), vaddr (x1), prot (x2)

    // P5-fd-pipe: create a connected Spoor pair via `pipe_create_charged()`,
    // install both as KOBJ_SPOOR handles in the caller's HandleTable.
    // No arguments; returns the read-end fd in x0 and the write-end fd
    // in x1. On failure x0 is -T_E_MFILE (handle table full) or -T_E_NOMEM
    // (no memory for the pipe) and nothing is held.
    //
    // This is the first userspace consumer of KOBJ_SPOOR. The handle-
    // table release path (handle_release_obj at P5-fd-pipe) calls
    // spoor_clunk on KOBJ_SPOOR, so closing the handle (or the Proc
    // exiting) tears down the underlying Spoor end-to-end.
    SYS_PIPE        = 8,    // no args; returns rd in x0, wr in x1

    // P5-fd-rw: read / write through a KOBJ_SPOOR fd. Each routes
    // through the Spoor's Dev vtable (`dev->read` / `dev->write`)
    // after validating the user-VA buffer and the handle's rights
    // (RIGHT_READ for SYS_READ; RIGHT_WRITE for SYS_WRITE).
    //
    // SYS_READ(fd, buf_va, len)  → bytes read (>=0), 0 on EOF, -1 on error
    // SYS_WRITE(fd, buf_va, len) → bytes written (>=0), -1 on error
    //
    // A write returns once all of `len` is taken, as write(2) has it. It is
    // short only where something stopped it after bytes had moved: O_NONBLOCK
    // with no more room, a peer that went away, an error, a caught note, death;
    // and from a mapped Weft ring, where it is as much as the server took.
    // A read of a file whose bytes are stored (Dev.stored) goes on to `len` or
    // the file's end. Any other read is one question, and may be short.
    //
    // The kernel does either in steps of SYS_RW_MAX at most, each staged in
    // kernel memory: up to SYS_RW_STACK on the kernel stack, above it in a
    // transient kmalloc bounce. uaccess_copy_in / uaccess_copy_out do the bulk
    // user-VA copy with fault-fixup. No call moves more than 0x7ffff000 bytes.
    SYS_READ        = 9,    // arg: fd (x0), buf_va (x1), len (x2)
    SYS_WRITE       = 10,   // arg: fd (x0), buf_va (x1), len (x2)

    // P5-fd-close: thin wrapper over handle_close. Returns 0 on
    // success or -1 if the fd is invalid / not present. For
    // KOBJ_SPOOR handles, handle_release_obj (wired at P5-fd-pipe)
    // routes to spoor_clunk → frees the underlying Spoor on last ref.
    //
    // P5-fd-dup: wraps handle_dup; allocates a new handle slot
    // pointing at the same kobj as `oldfd` with `new_rights`
    // (subset of the original's rights — elevation is rejected).
    // For KOBJ_SPOOR, handle_acquire_obj (wired at P5-fd-pipe) calls
    // spoor_ref so the dup'd handle has its own reference.
    SYS_CLOSE       = 11,   // arg: fd (x0)
    SYS_DUP         = 12,   // arg: oldfd (x0), new_rights (x1)

    // P5-attach-syscall: wrap a byte-pipe Spoor pair (tx + rx) in a
    // p9_client + drive the Tversion + Tattach handshake; return a
    // KOBJ_SPOOR fd for the resulting 9P tree's root (a dev9p Spoor
    // whose close tears down the entire attach session).
    //
    // For duplex byte pipes (Unix socket, vsock — Phase 5+), userspace
    // passes the same fd as both tx_fd and rx_fd. For half-duplex
    // (Plan 9 pipes from SYS_PIPE), userspace creates two pipe pairs
    // and passes the matching write-end and read-end.
    //
    // SYS_ATTACH_9P(tx_fd, rx_fd, aname_va, aname_len, n_uname, flags)
    //   x0 = tx_fd (client→server byte pipe)
    //   x1 = rx_fd (server→client byte pipe)
    //   x2 = aname_va (user-VA pointer to the attach name string)
    //   x3 = aname_len
    //   x4 = n_uname (u32; vestigial -- the kernel asserts the caller's
    //        principal, or no user under the cape)
    //   x5 = flags (SYS_ATTACH_9P_CAPE, the identity cape -- IDENTITY-DESIGN
    //        3.2; SYS_ATTACH_9P_REMOTE, the remote declaration -- LR-1,
    //        HAUL-DESIGN 4.8; unknown bits reject, LOOSE included. The #112
    //        ABI discipline: EVERY caller sets x5 -- the libt/libthyla-rs
    //        wrappers take it as an explicit parameter)
    // Returns: x0 = new fd (>=0) on success; -1 on:
    //   - invalid tx_fd or rx_fd (not KOBJ_SPOOR / out-of-range)
    //   - missing RIGHT_READ on rx_fd / RIGHT_WRITE on tx_fd
    //   - aname_va outside user-VA bound / aname_len > SYS_ATTACH_ANAME_MAX
    //   - an unknown flags bit
    //   - kmalloc OOM for adapter / p9_attached_create handshake failure
    //   - handle table full
    // -EACCES in a process started confined, here and in SYS_ATTACH_9P_SRV.
    SYS_ATTACH_9P   = 13,   // arg: tx_fd, rx_fd, aname_va, aname_len, n_uname, flags

    // P5-mount-syscall: graft a Spoor's tree at a target path in the
    // caller's Territory mount table. The source Spoor can be ANY
    // KOBJ_SPOOR — a dev9p-backed root from SYS_ATTACH_9P, a kernel
    // synthetic Dev root, a pipe end (degenerate but legal — walking
    // a pipe-as-mount mostly produces -1, but the lifetime discipline
    // composes regardless), or a future cross-territory share.
    //
    // SYS_MOUNT(path_va, path_len, source_spoor_fd, flags) → 0 or -T_E_*
    //   x0 = path_va  (user VA of the absolute mount-point path)
    //   x1 = path_len (1 .. SYS_OPEN_PATH_MAX; bytes, NUL-free)
    //   x2 = source_spoor_fd (hidx_t; must be a KOBJ_SPOOR handle)
    //   x3 = flags (u32; MREPL / MBEFORE / MAFTER / MCREATE / MNOEXEC /
    //        MPHENO_LINUX)
    // stalk-2: path-keyed (was an abstract target_path_id). The kernel
    // `stalk`s `path` from the caller's Territory root to the mount-point
    // Spoor (STALK_MOUNT: resolve, do NOT cross the final mount, do NOT
    // open -- so re-mounting onto an already-mounted point MREPL-replaces
    // it) and records the mount keyed by the mount point's
    // (dc, devno, qid.path) identity. The MOUNT POINT MUST EXIST and be
    // of the source's type: a directory over a directory (Plan 9 M1;
    // devramfs ships /srv + /proc, the disk FS provides its own), a file
    // over a file, and at a file only with MREPL. The final component is
    // never followed (DISTRO D-1), so a symlink point is not a directory; a
    // trailing '/' follows it to its target, unless a file is mounted on the
    // link itself (the mount wins, and the path is refused). Resolves from
    // root only at v1.0 (absolute paths); a relative-mount start_fd is a v1.x
    // add.
    // Returns 0 on success, or one errno per refusal (ERRORS.md "Mount and
    // unmount"; operator vote 2026-10-19):
    //   - -T_E_INVAL: an empty, over-long or NUL-embedded path; flags with
    //     bits outside the MREPL|MBEFORE|MAFTER|MCREATE|MNOEXEC|MPHENO_LINUX
    //     set, or more than one of MREPL / MBEFORE / MAFTER
    //   - -T_E_FAULT: a path the kernel cannot read
    //   - the resolver's errno for a point that does not resolve (a trailing
    //     '/' on a point that is not a directory is unresolvable: stalk
    //     refuses it before the type check below can run)
    //   - -T_E_BADF: source_spoor_fd is not a live KOBJ_SPOOR handle (an index
    //     at or above the table size, judged at full width, included), or
    //     lacks RIGHT_READ (the source must be consumable as a tree)
    //   - -T_E_NOTDIR on Plan 9's Emount (ARCH 9.6.1): the source's type
    //     (directory or not) differs from the mount point's, under any flag,
    //     or the flags lack MREPL at a point that is not a directory (a
    //     flagless mount appends; Plan 9's flag 0 is MREPL)
    //   - -T_E_LOOP: the mount would close a cycle in the mount graph (I-3)
    //   - -T_E_NOSPC: the territory mount table holds PGRP_MOUNT_CAP entries
    //   - -T_E_NOMEM: the kernel could not allocate the mount's entries
    //
    // Lifecycle (per ARCH §9.6.6): `mount` bumps the source Spoor's refcount
    // (the mount-table entry holds its own ref). The caller can close
    // their source_spoor_fd afterward; the mount table keeps the Spoor
    // alive. unmount() (or Territory destruction) drops the per-entry
    // ref; if it was the last ref, the Spoor's Dev close runs (which,
    // for dev9p-backed Spoors set up by SYS_ATTACH_9P, tears down the
    // entire 9P session). The handler clunks its transient mount-point
    // Spoor; the table keeps the point's identity, and its own reference to
    // the Spoor only when the mount starts a union (the covered member,
    // ARCH 9.5).
    SYS_MOUNT       = 14,   // arg: path_va, path_len, source_spoor_fd, flags

    // SYS_UNMOUNT(path_va, path_len) → 0 or -T_E_*
    //   x0 = path_va  (user VA of the absolute mount-point path)
    //   x1 = path_len (1 .. SYS_OPEN_PATH_MAX)
    // stalk-2: path-keyed. The kernel `stalk`s `path` (STALK_MOUNT) to the
    // mount point's own identity and removes the FIRST mount entry matching
    // (dc, devno, qid.path).
    // Returns 0 on success, or: the path's -T_E_INVAL / -T_E_FAULT and the
    // resolver's errno, as SYS_MOUNT answers them; -T_E_INVAL when no entry
    // stands at that mount-point identity in the caller's Territory.
    //
    // Drops the per-entry Spoor ref; the Spoor's Dev close runs if
    // this was the last ref.
    SYS_UNMOUNT     = 15,   // arg: path_va, path_len

    // P5-corvus-syscalls: v1.0 hardening syscalls per CORVUS-DESIGN.md
    // §4.1.1 + ARCH §11.2b. corvus + per-user stratumd call these at
    // startup; ordinary user procs use them at discretion. Each sets
    // a one-way per-Proc flag (PROC_FLAG_*) or performs a one-shot
    // action (explicit_bzero, getrandom).

    // SYS_MLOCKALL(flags) → 0/-1
    //   x0 = flags (u32; currently unused, reserved for MCL_CURRENT /
    //                MCL_FUTURE distinction at v1.x when swap exists)
    // Pin all currently-mapped and future-mapped pages. Caller must
    // hold CAP_LOCK_PAGES. Sets PROC_FLAG_MLOCKED on the Proc. v1.0
    // has no swap; the flag is forward-compat scaffolding consumed by
    // corvus at startup. Returns 0 on success, -1
    // on missing cap.
    SYS_MLOCKALL     = 16,   // arg: flags (x0)

    // SYS_SET_DUMPABLE(dumpable) → 0/-1
    //   x0 = dumpable (u32; 0 = disable core dump, 1 = enable [default])
    // One-way: setting to 0 sets PROC_FLAG_NODUMP. Setting to 1 from a
    // Proc that already has PROC_FLAG_NODUMP set is REFUSED (-1).
    // NOT forward-compat scaffolding any more (2026-09-24): the flag is the
    // EXTRACTION seal: while set, every /proc/<pid> file that hands out
    // something the Proc holds -- environ, maps, ns, cwd, exe, cmdline, and
    // reads of mem/regs/fpregs/kregs -- is refused to every other Proc including a
    // CAP_HOSTOWNER holder (DEBUG-FS-DESIGN 3.2). Self still reads its own.
    // status, sched and imperium are NOT sealed -- the kernel's record ABOUT a
    // Proc. It does not refuse CONTROL (SYS_SET_TRACEABLE's), and a peer that
    // may still drive a Proc can make it disclose itself. This call is UNGATED
    // and IRREVERSIBLE: a caller is choosing permanent opacity of its image,
    // not only future dumps.
    SYS_SET_DUMPABLE = 17,   // arg: dumpable (x0)

    // SYS_SET_TRACEABLE(traceable) → 0/-1
    //   x0 = traceable (u32; 0 = seal against debugging, 1 = allow [default])
    // The CONTROL seal (DEBUG-FS-DESIGN 3.2): 0 sets PROC_FLAG_NOTRACE, and
    // devproc_debug_authorized then refuses every caller -- CAP_HOSTOWNER and
    // CAP_DEBUG included -- at attach, step, breakpoints, wait, kregs, kstack
    // and mem/regs/fpregs in both directions. A debugger attached BEFORE the
    // seal keeps its slot's run-control verbs (stop/start/exitkill), so seal
    // before the Proc is exposed. UNGATED and IRREVERSIBLE: setting to 1 from a
    // Proc that has the flag is REFUSED. Guarding a secret takes
    // SYS_SET_DUMPABLE(0) as well.
    SYS_SET_TRACEABLE = 18,  // arg: traceable (x0)

    // SYS_EXPLICIT_BZERO(buf_va, len) → 0/-1
    //   x0 = buf_va (user-VA; same bound checks as SYS_PUTS)
    //   x1 = len (bytes; ≤ SYS_RW_STACK = 4096 per call)
    // Compiler-barrier'd memset of the user-VA buffer to zero. Used by
    // corvus to wipe secrets without the optimizer eliding the memset
    // (ported code, stratumd included, uses its libc's explicit_bzero). Returns 0 on success, -1 on user-VA bound
    // violation. Length cap matches SYS_PUTS / SYS_RW_STACK (CF-3 A kept
    // the secret-scrub arm at the 4 KiB reject bound -- RW-3 R2-F1);
    // userspace loops for larger buffers.
    SYS_EXPLICIT_BZERO = 19, // arg: buf_va (x0), len (x1)

    // SYS_GETRANDOM(buf_va, len, flags) → bytes_read / -1
    //   x0 = buf_va (user-VA destination)
    //   x1 = len (bytes; ≤ SYS_RW_STACK = 4096 per call)
    //   x2 = flags (u32; 0 = block until kernel CSPRNG seeded [default];
    //                    GRND_NONBLOCK (= 1) = return -1 if not seeded)
    // Read `len` bytes from the kernel CSPRNG into the user-VA buffer.
    // Caller must hold CAP_CSPRNG_READ. Returns bytes read (= len on
    // success) or -1 on: missing cap / bad user-VA / CSPRNG not seeded
    // (when GRND_NONBLOCK set) / CSPRNG hardware fault. v1.0 backend
    // is ARM RNDR (FEAT_RNG); always-seeded if available. Each call is
    // a fresh CSPRNG read — no caching.
    SYS_GETRANDOM    = 20,   // arg: buf_va (x0), len (x1), flags (x2)

    // SYS_SPAWN(name_va, name_len) → child_pid / -1
    //   x0 = name_va (user-VA; NUL not required — name_len authoritative)
    //   x1 = name_len (bytes; 1..SYS_SPAWN_NAME_MAX = 64)
    // Look up the binary by name in the boot initrd (devramfs), allocate
    // a fresh child Proc via rfork(RFPROC, ...), exec_setup the binary
    // into the child, and return its PID. Returns -1 on:
    //   - name_len out of range / name_va bound violation
    //   - binary not resolvable in the caller's namespace (stalk miss / X-deny)
    //   - executable exceeds EXEC_FILE_MAX (256 MiB sanity ceiling; REVENANT R-4
    //     retired the old 1-MiB SYS_SPAWN_BLOB_MAX slurp cap)
    //   - kmalloc / rfork OOM
    //   - exec_setup_from_spoor failure (child exits "fail-exec" → parent's
    //     SYS_WAIT_PID observes non-zero status)
    // The child inherits no capabilities (CAP_ALL & 0u = 0). v1.0 model
    // is "the child fully describes its needs"; future SYS_RFORK with a
    // cap-mask argument lands at P5-spawn-caps when needed.
    SYS_SPAWN        = 21,   // arg: name_va (x0), name_len (x1)

    // SYS_WAIT_PID(want_pid, flags, status_out_va) → reaped_pid / 0 / -1
    //   x0 = want_pid (-1 = any child; >0 = that child; 0 = any child in the
    //                  caller's process group; <-1 = any in group -want_pid)
    //   x1 = flags (WAIT_WNOHANG = 1: do not block — return 0 if no
    //               matching zombie is ready; any other bit set → -1)
    //   x2 = status_out_va (user-VA; 4-byte int destination, or 0 to skip)
    // Reap a ZOMBIE child, optionally filtered by pid and/or non-blocking.
    // Writes the child's exit_status to *status_out_va (if non-zero) on a
    // successful reap. Returns the reaped PID (>0); 0 under WAIT_WNOHANG
    // when a matching child is alive but not yet a zombie (0 is never a
    // valid child pid); -1 if there is no matching child OR a flag bit
    // outside WAIT_WNOHANG is set. Mirrors kernel/proc.c::wait_pid_for
    // (POSIX waitpid(pid, flags) shape; the WAIT_WNOHANG value lives in
    // proc.h, mirrored by the userspace libs). NB (v2 ABI): x1/x2 are NEW —
    // any caller not going through the libt / libthyla-rs wrapper MUST set
    // (zero) them; a stale-register x1/x2 from a pre-v2 binary is rejected
    // (garbage flags → -1) rather than silently reaping the wrong child.
    SYS_WAIT_PID     = 22,   // args: want_pid (x0), flags (x1), status_out_va (x2)

    // SYS_SPAWN_WITH_FDS(name_va, name_len, fd_list_va, fd_count) → child_pid / -1
    //   x0 = name_va        user-VA pointer to the binary name
    //   x1 = name_len       bytes; 1..SYS_SPAWN_NAME_MAX = 64
    //   x2 = fd_list_va     user-VA pointer to u32[fd_count] array (or 0 if fd_count==0)
    //   x3 = fd_count       0..SYS_SPAWN_MAX_FDS = 16
    // Like SYS_SPAWN, but with explicit fd inheritance: the listed fds
    // (which must all be KOBJ_SPOOR in the caller's handle table at
    // v1.0) are installed in the spawned child's handle table at
    // slots 0..fd_count-1 BEFORE exec_setup. The child's main() finds
    // those fds pre-populated. The parent retains its own holds on the
    // same handles (caller-side refcount unchanged); the inheritance
    // is "give the child its own ref," not "transfer."
    //
    // KOBJ_SPOOR-only at v1.0 because (a) it covers the production
    // use case (pipes + 9P transports) and (b) ARCH I-5 prohibits
    // KOBJ_MMIO / KOBJ_IRQ / KOBJ_DMA from cross-Proc transfer.
    // KOBJ_BURROW inheritance lands when a v1.x workload needs it.
    //
    // Returns -1 on:
    //   - same as SYS_SPAWN (name validation / binary lookup / blob size / OOM)
    //   - fd_count > SYS_SPAWN_MAX_FDS
    //   - fd_list_va bound violation (when fd_count > 0)
    //   - any fd in the list is not a valid open handle in the caller
    //   - any fd in the list is not KOBJ_SPOOR
    SYS_SPAWN_WITH_FDS = 23, // arg: name_va, name_len, fd_list_va, fd_count

    // SYS_SPAWN_WITH_CAPS(name_va, name_len, cap_mask) → child_pid / -1
    //   x0 = name_va        user-VA pointer to the binary name
    //   x1 = name_len       bytes; 1..SYS_SPAWN_NAME_MAX = 64
    //   x2 = cap_mask       caps_t bitmask of caps to grant the child
    // Like SYS_SPAWN, but the child's caps are `parent->caps & cap_mask`
    // (not zero). Wraps the existing kernel-internal `rfork_with_caps`
    // which enforces ARCH I-2 / I-6 monotonic-reduction: even if
    // cap_mask sets bits the parent doesn't hold, the AND clamps to
    // the parent's actual caps. v1.0 use case: joey spawns corvus
    // with cap_mask = CAP_LOCK_PAGES | CAP_CSPRNG_READ (a subset of
    // joey's CAP_ALL).
    //
    // The child inherits no Spoor handles (use SYS_SPAWN_WITH_FDS
    // or future SYS_SPAWN_FULL if both inheritance modes are needed).
    //
    // Returns -1 on:
    //   - same as SYS_SPAWN (name validation / binary lookup / blob / OOM)
    //   - cap_mask outside the u64 range of caps_t (validation already
    //     happens via the cast; no separate rejection)
    SYS_SPAWN_WITH_CAPS = 24, // arg: name_va, name_len, cap_mask

    // SYS_SPAWN_FULL(name_va, name_len, fd_list_va, fd_count, cap_mask)
    //   x0 = name_va
    //   x1 = name_len
    //   x2 = fd_list_va    user-VA to u32[fd_count] (or 0 if fd_count==0)
    //   x3 = fd_count      0..SYS_SPAWN_MAX_FDS = 16
    //   x4 = cap_mask      caps_t bitmask; child gets parent->caps & mask
    // Combination of SYS_SPAWN_WITH_FDS + SYS_SPAWN_WITH_CAPS: child gets
    // both the listed Spoor fds (slots 0..fd_count-1) AND the cap-subset.
    // Needed at P5-corvus-bringup where joey spawns /sbin/corvus with a
    // pipe pair (for login communication) AND CAP_LOCK_PAGES +
    // CAP_CSPRNG_READ. The previous variants stay because each call site
    // expresses intent more clearly than passing zeros to SYS_SPAWN_FULL.
    //
    // Returns -1 on the union of SYS_SPAWN_WITH_FDS and SYS_SPAWN_WITH_CAPS
    // failure conditions.
    SYS_SPAWN_FULL   = 25,   // arg: name_va, name_len, fd_list_va, fd_count, cap_mask

    // 26 — RETIRED (stalk-3c). Was SYS_POST_SERVICE. Posting a /srv service
    // is now SYS_WALK_CREATE on a /srv directory (create=post; the create
    // perm's DMSRVBYTE bit selects byte- vs 9P-mode) -> devsrv_post_listener.
    // The number stays reserved: no reuse, no compat shim.

    // P5-corvus-srv-impl-a3b: SYS_SRV_ACCEPT(service_handle) →
    // connection_handle / -1
    //   x0 = service_handle   the KObj_Srv handle from SYS_POST_SERVICE
    // Accept one kernel-minted /srv connection for the service the caller
    // posted (CORVUS-DESIGN.md §6.2). BLOCKS until a client opens the
    // service — corvus calls SYS_SRV_ACCEPT in a loop, one accept per
    // client connection. Returns a KObj_Spoor connection handle: the
    // server endpoint, on which corvus reads client→server 9P frame bytes
    // with SYS_READ and writes server→client bytes with SYS_WRITE; close
    // tears the connection down.
    //
    // Gated to the service's poster — the caller must hold the service
    // handle AND its stripes must match the registry entry's poster.
    //
    // A listener that does not wait (SYS_SET_NONBLOCK) answers at once: -T_E_AGAIN
    // when no client stands there. A caught note ends a wait with -T_E_INTR.
    //
    // Returns the connection handle (hidx ≥ 0) on success, -1 on:
    //   - service_handle is not a KObj_Srv service handle the caller holds
    //   - the caller is not the service's current poster
    //   - the service ceased to be LIVE while the accept blocked
    //   - kmalloc OOM for the connection Spoor / handle table full
    SYS_SRV_ACCEPT   = 27,   // arg: service_handle (x0)

    // P5-corvus-srv-impl-a3c: SYS_SRV_PEER(connection_handle, out_va) → 0/-1
    //   x0 = connection_handle  the KObj_Spoor endpoint from SYS_SRV_ACCEPT
    //   x1 = out_va             user-VA pointer to a struct srv_peer_info
    // Read a /srv connection's kernel-stamped peer identity (CORVUS-DESIGN
    // §6.3; invariant C-22). corvus calls this per request to learn who is
    // on the other end of a connection — the identity is stamped by the
    // kernel, never supplied by the client, never cached on corvus's fid
    // state.
    //
    // The kernel writes a struct srv_peer_info to *out_va:
    //   - `stripes` + `console` are the peer Proc's IMMUTABLE identity,
    //     captured by value on the connection at mint — available even
    //     after the peer exits (no Proc lookup, no use-after-free).
    //   - `caps` is the peer's MUTABLE capability set, read LIVE under the
    //     process-table lock. `alive` is 1 iff an ALIVE Proc still carries
    //     `stripes`; when the peer has exited (zombie / reaped) the
    //     dead-Proc guard fail-closes — `alive` = 0 and `caps` = 0, never
    //     a stale snapshot (specs/corvus.tla ConnOpPeerWasLive).
    //
    // Gated to the service's poster: the connection captured the poster's
    // identity at mint, and the caller's stripes must match it — only
    // corvus may query its own connections' peers.
    //
    // Returns 0 on success, -1 on:
    //   - connection_handle is not a KObj_Spoor /srv connection endpoint
    //     the caller holds (with RIGHT_READ)
    //   - the caller is not the connection's service poster
    //   - out_va is outside the user-VA bound
    SYS_SRV_PEER     = 28,   // arg: connection_handle (x0), out_va (x1)

    // P5-poll-a: SYS_POLL(fds_va, nfds, timeout_ms) → ready-fd count / -1
    //   x0 = fds_va        user-VA pointer to a `struct pollfd[nfds]` array
    //                      (8 B each; layout pinned by <thylacine/poll.h>)
    //   x1 = nfds          0..POLL_MAX_NFDS. 0 sleeps for the timeout, and
    //                      x0 is not read: a caught note ends it with -T_E_INTR.
    //   x2 = timeout_ms    s32: <0 = block indefinitely, 0 = non-blocking,
    //                           >0 = block at most this many milliseconds
    // The multi-fd wait primitive (ARCH §23.3; specs/poll.tla). Parks the
    // caller until at least one of the listed fds becomes ready, or the
    // timeout elapses. Returns the number of pollfds with revents != 0
    // (≥ 0) or -1 on error. `revents` is written back to the user array
    // per pollfd; a partial write fault scrubs already-written bytes.
    //
    // Returns -T_E_NOMEM without memory for a call of more than POLL_FEW_NFDS
    // entries, and -1 on:
    //   - nfds > POLL_MAX_NFDS
    //   - fds_va outside the user-VA bound (or fds_va == 0 with nfds > 0)
    //   - a partial-write fault on the revents writeback
    //
    // POLLNVAL is set in revents (kernel-filled) for a per-pollfd invalid
    // fd; the call as a whole still returns a non-negative count.
    SYS_POLL         = 29,   // arg: fds_va (x0), nfds (x1), timeout_ms (x2)

    // 30 — RETIRED (stalk-3c). Was SYS_SRV_CONNECT. Connecting to a /srv
    // service is now SYS_OPEN on /srv/<name> (open=connect -> devsrv_open_
    // connect: a 9P-mode service yields a dev9p root Spoor, a byte-mode
    // service a CSRVCLIENT conn Spoor). Reserved: no reuse, no compat shim.

    // P5-corvus-srv-impl-b3a: SYS_SPAWN_WITH_PERMS(name_va, name_len,
    //                                              fd_list_va, fd_count,
    //                                              cap_mask, perm_flags)
    //                                              → pid / -1
    //   x0..x4 — name + fd_list + cap_mask, identical to SYS_SPAWN_FULL.
    //   x5 = perm_flags — bitmask of SPAWN_PERM_* bits stamped on the
    //                     child Proc atomically inside the spawn thunk
    //                     (BEFORE the child's exec_setup, so the child
    //                     never observes the un-stamped intermediate
    //                     state — race-free vs. a stamp-after-spawn race
    //                     where the child might call SYS_POST_SERVICE
    //                     before the parent's mark lands).
    //
    // PROC_FLAG_MAY_POST_SERVICE is the design's "kernel-stamped" gate
    // for the /srv service registry (CORVUS-DESIGN.md §6.1; the flag is
    // NOT a cap_mask bit because rfork must not propagate it across the
    // OS-internal trust chain). SYS_SPAWN_WITH_PERMS is the production
    // path joey uses to confer the bit on /sbin/corvus at spawn time.
    //
    // Granting any SPAWN_PERM_* bit requires the caller to be
    // console-attached (the local-console trust anchor — joey is, an
    // ordinary Proc is not). The check fires per-bit: a call with
    // perm_flags=0 behaves identically to SYS_SPAWN_FULL.
    //
    // Returns -1 on:
    //   - perm_flags contains an unknown SPAWN_PERM_* bit
    //   - any SPAWN_PERM_* bit is set AND the caller is not console-
    //     attached
    //   - any condition that SYS_SPAWN_FULL itself returns -1 on
    //     (bad fds / missing binary / oversized name / OOM / etc.)
    SYS_SPAWN_WITH_PERMS = 31,  // arg: name_va, name_len, fd_list_va, fd_count,
                                //      cap_mask, perm_flags

    // P5-hostowner-b-b: SYS_CAP_GRANT(cap_mask, target_stripes) and
    // SYS_CAP_USE(cap_mask) — userspace bridges to the kernel `cap` device
    // (CORVUS-DESIGN.md §5.5.1). A namespace-aware open exists since
    // stalk (SYS_OPEN resolves paths), but the syscall bridges REMAIN the
    // production path because the two writers are CHROOTED — corvus to its
    // storage capability, the redeemer to its session tree — and a /cap
    // file walk is not reachable from those roots (the argued file-first
    // deviation; CLAUDE.md A-4 row). The Dev write op (devcap_write on
    // /cap/grant or /cap/use) stays the conceptual path for un-chrooted
    // writers + tests. Same gate semantics as the Dev op
    // (CAP_GRANT_HOSTOWNER for grant; PROC_FLAG_CONSOLE_-
    // ATTACHED + matching stripes + matching cap_mask for use).
    //
    // SYS_CAP_GRANT returns 0 on success (a synthetic "wrote frame" ack;
    // we don't echo the byte count the file-write op returns since this
    // is a syscall, not a fd write). -1 on any gate fail / bad args / no
    // living Proc with those stripes.
    //
    // SYS_CAP_USE returns 0 on success; -1 on gate fail / no pending
    // grant / mismatched cap / writer stripes == 0.
    SYS_CAP_GRANT    = 32,   // arg: cap_mask (x0), target_stripes (x1)
    SYS_CAP_USE      = 33,   // arg: cap_mask (x0)

    // P5-stratumd-stub-bringup-e1: walk-and-open a single path component
    // through a Spoor's Dev vtable; the v1.0 minimal walk-through-mount
    // primitive. Composes spoor_clone + dev->walk + dev->open + handle_
    // alloc to give userspace a way to reach a file under an attached /
    // mounted root without going through the (still-absent) Plan-9-style
    // open(name, mode) namec walker. Single-component-only at v1.0 — no
    // '/' splitting, no '.' / '..', no leading or trailing slashes; the
    // multi-component walker lands with the production open() syscall.
    //
    // SYS_WALK_OPEN(spoor_fd, name_va, name_len, omode) → opened_fd / -1
    //   A resolution of one component (SYS_OPEN's, from spoor_fd): mounts and
    //   unions on the directory and on what is found are met as in a path. A link
    //   there is not followed: -T_E_LOOP, or with OPATH the link itself.
    //   x0 = spoor_fd   (hidx_t; must be KOBJ_SPOOR with RIGHT_READ — OR
    //                    the SYS_WALK_OPEN_FROM_ROOT sentinel == (u64)-1,
    //                    in which case the kernel uses the caller's
    //                    territory's root_spoor as the walk source.
    //                    P5-stratumd-stub-bringup-e2.)
    //   x1 = name_va    (user-VA pointer to the component name)
    //   x2 = name_len   (bytes; > 0, ≤ SYS_WALK_OPEN_NAME_MAX)
    //   x3 = omode      (u32; Plan 9 OREAD=0 / OWRITE=1 / ORDWR=2 / OEXEC=3
    //                    in the low 2 bits, optionally OTRUNC=0x10. Bits
    //                    outside SYS_WALK_OPEN_OMODE_VALID are rejected.)
    // Returns: x0 = opened KOBJ_SPOOR fd (>=0) on success, or -T_E_*:
    //   - EBADF: spoor_fd is no KOBJ_SPOOR or lacks RIGHT_READ
    //   - ENOTDIR: it is no directory
    //   - ENOENT: no such name; FROM_ROOT without a root
    //   - EINVAL: the name is empty, too long, holds '/' or '\0', or is "." or
    //     ".."; omode has bits outside SYS_WALK_OPEN_OMODE_VALID
    //   - EFAULT: name_va is no user memory
    //   - what SYS_OPEN answers for the rest of a resolution and of an open
    //
    // The returned handle's rights are DERIVED FROM omode (A-3b F1,
    // rights_for_omode: OREAD→RIGHT_READ, OWRITE→RIGHT_WRITE, ORDWR→R|W,
    // OEXEC→RIGHT_READ, +OTRUNC→+RIGHT_WRITE; a normally-opened handle
    // adds RIGHT_TRANSFER; T_OPATH keeps the born-R|W navigation base
    // with NO TRANSFER) — the capability axis cannot exceed the access
    // the perm_check validated. The server additionally enforces the
    // fid's omode (defense in depth, no longer the only gate).
    //
    // Lifecycle: dev9p_walk allocates a fresh fid + populates the new
    // Spoor's priv with fid_owned=true. dev9p_close on the new Spoor
    // clunks that fid. A failed walk OR open spoor_clunks the new Spoor
    // (which clunks the fid if walk had succeeded, or no-ops if it
    // hadn't). The source Spoor's fid is untouched. For the FROM_ROOT
    // sentinel path the source is the Territory's root_spoor (held by
    // the Territory; not freed by the syscall).
    SYS_WALK_OPEN    = 34,   // arg: spoor_fd, name_va, name_len, omode

    // P5-stratumd-stub-bringup-e2: stamp the calling Proc's Territory
    // root_spoor to the given Spoor. The pivoted root is the Spoor at
    // which name resolution starts for the SYS_WALK_OPEN_FROM_ROOT
    // sentinel (spoor_fd == -1). Maps to specs/territory.tla::Chroot.
    //
    // SYS_CHROOT(spoor_fd) → 0 / -1
    //   x0 = spoor_fd   (hidx_t; must be KOBJ_SPOOR with RIGHT_READ)
    // Lifecycle: the Territory takes its own refcount on the source Spoor
    // (via territory_chroot → spoor_ref). The caller MAY close their
    // spoor_fd afterward; the Territory keeps the Spoor alive until a
    // subsequent SYS_CHROOT replaces it (spoor_clunk on the displaced
    // root) OR until Territory destruction (proc_free → territory_unref
    // → spoor_clunk on root_spoor). Idempotent: SYS_CHROOT to the same
    // Spoor returns 0 without bumping refcount. A directory that is open for
    // reading serves as well as one opened to walk from (O_PATH): the root is
    // then the same directory, not opened.
    //
    // A real swap also REMOVES mount entries: every entry whose mount point
    // lies in a device instance unreachable from the new root is dropped under
    // the same lock hold (ARCH 9.6.10). Nothing resolved from the new root
    // changes; an fd-relative walk from a directory fd opened before the swap
    // can.
    //
    // Returns 0 on success, -1 (flat; no errno) on:
    //   - spoor_fd not KOBJ_SPOOR / out-of-range / missing RIGHT_READ
    //   - spoor_fd is not a DIRECTORY (QTDIR)
    //   - spoor_fd is open, and its server refuses a copy of it
    //   - the caller has no Territory (kernel invariant; structurally
    //     impossible for a userspace Proc, defense-in-depth)
    //
    // Audit-bearing: touches `kernel/territory.c` (CLAUDE.md §25.4 trigger
    // surface — cycle-freedom, isolation, mount-refcount consistency).
    SYS_CHROOT       = 35,   // arg: spoor_fd

    // P6-pouch-kernel-auxv: SYS_SET_TID_ADDRESS(tidptr) → tid
    //   x0 = tidptr   user-VA of the calling thread's tid word (the
    //                 "clear-child-tid" address, per the Linux
    //                 set_tid_address(2) contract).
    // A C runtime (pouch — the Thylacine POSIX libc) calls this once at
    // thread startup (musl's __init_tp) to learn the thread id. Returns
    // the calling thread's tid (struct Thread.tid). That is NOT the pid,
    // even for the main thread: tids come from one kernel-wide counter.
    //
    // `tidptr` is stored as the thread's clear-child-tid word: at thread
    // exit the kernel zeroes *tidptr and wakes its torpor waiters
    // (thread_clear_child_tid_handoff). 0 clears it. Fails (-1) for a
    // tidptr that is not 4-byte aligned or not below the user VA top.
    SYS_SET_TID_ADDRESS = 36,  // arg: tidptr (x0)

    // P6-pouch-mem: SYS_BURROW_ATTACH(length) → vaddr
    //   x0 = length   bytes; 1..BURROW_ATTACH_MAX. Rounded up to a
    //                 PAGE_SIZE multiple.
    // Attach an anonymous Burrow of `length` bytes into the calling
    // Proc's address space and return its base user-VA. The kernel
    // chooses the address — a first-fit scan (vma_find_gap) of the
    // burrow-attach window (EXEC_USER_BURROW_BASE..TOP, well above the
    // user stack). The region is RW, demand-zero. The v1.0 native
    // memory-growth primitive (ARCHITECTURE.md §6.5 Tier 1) — the
    // substrate for libt's and pouch's malloc.
    //
    // Wraps the audited burrow_create_anon → burrow_map(RW) →
    // burrow_unref discipline: the installed VMA's mapping_count keeps
    // the Burrow alive, handle_count is 0 (no handle — Tier 1). Pages
    // are eagerly allocated by burrow_create_anon (power-of-2 page
    // rounding), and every leaf is in when the call returns: no touch
    // needs memory (ARCH 6.5).
    //
    // Returns the page-aligned base VA (≥ EXEC_USER_BURROW_BASE, so
    // never negative) on success, -T_E_NOMEM when the pages or the page
    // tables are refused, with nothing mapped or charged, -1 on:
    //   - length == 0 or length > BURROW_ATTACH_MAX
    //   - no free range of the rounded length in the burrow window
    //   - burrow_map OOM
    SYS_BURROW_ATTACH = 37,  // arg: length (x0)

    // P6-pouch-mem: SYS_BURROW_DETACH(vaddr, length) → 0 / -1
    //   x0 = vaddr    the base VA of the mapping: one a prior
    //                 SYS_BURROW_ATTACH* returned, or one the caller
    //                 chose for SYS_DMA_MAP / SYS_MMIO_MAP /
    //                 SYS_PCI_MAP_BAR
    //   x1 = length   the mapped length — the caller's original
    //                 request OR any value that page-rounds to the
    //                 same span (the match is on the page-rounded
    //                 [vaddr, vaddr + round_up(length)) range)
    // Unmap [vaddr, vaddr + round_up(length)) -- the Linux munmap form since
    // B-1a' (ARCH 6.5 "Range detach"; kernel/vma.c::vma_detach_range_in).
    // Inside the window the range is served whatever it cuts: a mapping
    // wholly inside it goes, one cut at an end is trimmed in place, one the
    // range lies strictly inside is split around it (one new mapping), holes
    // are fine, and a range that maps nothing answers 0. A lazy region's pages
    // under the range are released and uncharged; an eager region's block
    // goes, and is refunded, with its LAST piece; a whole shared-in mapping
    // refunds its shared-in budget. Any length up to the window
    // (BURROW_RESERVE_MAX) -- a 4 GiB reservation detaches in one call.
    //
    // Which mappings are detachable is decided by IDENTITY (ARCH 6.5):
    // anything inside the burrow-attach window [EXEC_USER_BURROW_BASE,
    // EXEC_USER_BURROW_TOP), and a DMA- or MMIO-backed mapping wherever
    // the driver placed it, whole. An ELF segment, the stack, its guard and
    // the vDSO sit below the window and are never hardware-backed, so they
    // stay refused.
    //
    // Returns 0 on success, -1 on (nothing changed on any refusal):
    //   - length == 0, vaddr not page-aligned, or the span leaves the
    //     user address space
    //   - a span outside the window whose VMA is not DMA- or MMIO-backed,
    //     or that does not cover such a mapping exactly
    //   - a JIT code alias anywhere in the range (the JIT syscalls own
    //     that lifetime)
    //   - a shared-in mapping the range CUTS (its exact span is what the
    //     sharer's teardown matches; whole is fine)
    //   - no headroom for the mapping a split adds (PROC_VMA_MAX), or no
    //     slab for it
    SYS_BURROW_DETACH = 38,  // arg: vaddr (x0), length (x1)

    // P6-pouch-wait-addr (sub-chunk 8): the `torpor` wait-on-address
    // primitive (POUCH-DESIGN.md §10) — Thylacine's futex-equivalent.
    // The substrate over which pouch's pthread mutex/condvar
    // implementation runs (sub-chunk 9 `pouch-threads`).
    //
    // SYS_TORPOR_WAIT(addr_va, expected, timeout_us) → 0 / -errno
    //   x0 = addr_va      user-VA pointer to a 4-byte aligned u32 word
    //   x1 = expected     compare against *addr_va under the kernel's
    //                     bucket lock; if they don't match, return 0
    //                     immediately (fast path — userspace re-evaluates)
    //   x2 = timeout_us   s64 — < 0 = block indefinitely; >= 0 = block
    //                     at most this many microseconds (TORPOR_MAX_TIMEOUT_US
    //                     = 1 hour caps the explicit values; 0 is a probe
    //                     that returns -ETIMEDOUT immediately if the value
    //                     still matched)
    //
    // Returns 0 on success (woken OR value mismatch); explicit -errno on
    // failure (Linux/musl-numeric, decoded by pouch's syscall_ret.c):
    //   -EINVAL   (-22)   bad addr_va alignment / outside user VA / null
    //                     Proc / timeout_us > TORPOR_MAX_TIMEOUT_US
    //   -EFAULT   (-14)   addr_va in range but unmapped or
    //                     permission-denied at load
    //   -ETIMEDOUT (-110) timeout lapsed with no wake
    //
    // No-lost-wakeup proof (specs/torpor.tla): the consumer
    // atomically (under its bucket's lock) loads *addr_va and registers
    // before sleeping; the producer's WAKE takes the same lock
    // to walk. Lock-acquire/release pairing handles all interleavings —
    // either WAKE-unlock precedes WAIT-lock (consumer sees the
    // producer's store, returns 0 without sleep), or WAIT-lock precedes
    // WAKE-lock (consumer is registered, WAKE delivers the wakeup).
    // Spurious wakes are possible; userspace re-checks the atomic word
    // (standard futex discipline).
    SYS_TORPOR_WAIT  = 39,   // arg: addr_va, expected, timeout_us

    // SYS_TORPOR_WAKE(addr_va, count) → woken / -errno
    //   x0 = addr_va      user-VA pointer; same alignment + bound rules
    //                     as SYS_TORPOR_WAIT. WAKE does NOT load the
    //                     word — it only hashes the address and walks
    //                     the wait queue.
    //   x1 = count        max waiters to wake. 0 is a no-op (returns 0);
    //                     UINT32_MAX is the "wake all" pattern
    //                     (pthread_cond_broadcast).
    // Returns the number of waiters actually woken (`>= 0`), or
    // -EINVAL on bad args. Cross-Proc shared-futex semantics
    // deferred to v1.x with Tier-2 burrows (POUCH-DESIGN.md §10);
    // v1.0 hashing is `(Proc *, addr_va)`-keyed.
    SYS_TORPOR_WAKE  = 40,   // arg: addr_va, count

    // P6-pouch-threads (sub-chunk 9): the kernel-side thread-spawn /
    // thread-exit pair. The substrate over which pouch's pthread_create
    // / pthread_exit / pthread_join run. POUCH-DESIGN.md §7 [RESOLVED 7.3].
    //
    // SYS_THREAD_SPAWN(entry_va, sp_va, arg, tls_va, ptid_va) → tid / -errno
    //   x0 = entry_va   user-VA of the entry function (EL0 PC)
    //   x1 = sp_va      user-VA of the new thread's user stack TOP (the
    //                   address that will be installed into SP_EL0; must
    //                   be 16-byte-aligned per AAPCS64)
    //   x2 = arg        user value passed as x0 (AAPCS64 arg-0) to the
    //                   entry function. Opaque to the kernel.
    //   x3 = tls_va     user-VA written to TPIDR_EL0 before eret; 0 is
    //                   permitted (no TLS yet — musl's __pthread_self is
    //                   then a faulting deref until the entry function
    //                   does its own TLS setup).
    //   x4 = ptid_va    CLONE_PARENT_SETTID (#112): user-VA of a 4-byte
    //                   word the kernel publishes the new tid into BEFORE
    //                   the child is made runnable. 0 opts out (no
    //                   publish). Non-zero must be 4-byte aligned + within
    //                   user VA (same gate as SYS_SET_TID_ADDRESS's
    //                   tidptr); a bad ptid is -EINVAL. Because parent and
    //                   child share the address space, this one write
    //                   serves both — pouch passes &new->tid so neither
    //                   the parent nor the child ever observes new->tid==0
    //                   (retires the #111 tid==0 window at its root).
    //
    // Allocates a new Thread + 16 KiB kstack in the CALLING Proc (same
    // pgtable_root + ASID — the new thread shares the caller's address
    // space). The new Thread is registered on the run-tree as RUNNABLE;
    // the first dispatch lands at thread_user_trampoline, which takes the
    // EL0-return tail over a frame entering EL0 at entry_va on sp_va with
    // x0 = arg (TPIDR_EL0 = tls_va from ctx).
    //
    // Returns the new thread's tid (positive int) on success. Returns
    // negative -errno on failure (Linux/musl-numeric; pouch's
    // syscall_ret.c decodes [-4095, -2]):
    //   -EINVAL  bad alignment / out-of-bound entry_va / out-of-bound
    //            sp_va / out-of-bound tls_va / bad ptid_va / caller is kproc
    //   -EAGAIN  the Proc's thread budget reached (#65, I-32; ARCH 7.3.5),
    //            or the id space spent
    //   -ENOMEM  the user pool refused the thread's charge, or the kstack /
    //            Thread cache alloc failed
    // The ptid publish is best-effort: a fault writing *ptid_va (a buggy
    // caller; the address passed align+bound but is unmapped) is tolerated
    // -- the spawn still succeeds and the tid is returned in x0 -- mirroring
    // the exit-time clear_child_tid store's discipline.
    //
    // The new Thread inherits no user state from the caller but its note
    // mask (POSIX pthread_create; ARCH 7.6.2) -- the entry function is the
    // responsible adult. fd inheritance is implicit (single handle table per
    // Proc); register state is the four parked args + zeros.
    SYS_THREAD_SPAWN = 41,   // arg: entry_va, sp_va, arg, tls_va, ptid_va

    // SYS_THREAD_EXIT — terminate the calling Thread. NEVER returns.
    //   (no args)
    //
    // In order (thread_exit_self, proc.h):
    //   1. Commit THREAD_EXITING under p->threads_lock; the LAST live
    //      thread first closes the Proc's handles, then commits and
    //      transitions the Proc to ZOMBIE (exit_status 0, or the group
    //      claim's) + wakes the parent's child_waiters.
    //   2. If clear_child_tid != 0 on this Thread (set via
    //      SYS_SET_TID_ADDRESS): uaccess_store_u32(0) at that user-VA +
    //      torpor_wake(UINT32_MAX) on the same address. Best-effort --
    //      a failed store skips the wake but does not extinct.
    //   3. yield via sched(); never returns.
    //
    // After-exit reaping: the Thread descriptor + kstack are freed by
    // the resume path of the thread's last switch-out (ARCH 7.3.2). It
    // stops counting against the thread budget at step 1's commit, before
    // step 2 wakes a joiner.
    //
    // Never returns to userspace — userspace must treat any return as
    // a kernel bug. The x0 the SVC dispatch writes on a fall-through
    // path is undefined; v1.0 reaches sched() unconditionally.
    SYS_THREAD_EXIT  = 42,   // no args

    // 43 — RETIRED (stalk-3c). Was SYS_POST_SERVICE_BYTE. Byte-mode posting
    // is now SYS_WALK_CREATE on a /srv dir with the DMSRVBYTE perm bit
    // (create=post). Reserved: no reuse, no compat shim.

    // P6-pouch-signals-impl (sub-chunk 13a): the note delivery primitive.
    // Design in ARCH §7.6.1-§7.6.8 (binding scripture at 237f096); the
    // novel angle (fd-first, async-handler as opt-in) is NOVEL.md §3.1.

    // SYS_NOTE_OPEN — mint a fd to the calling Proc's note Spoor read end.
    //   (no args)
    // Idempotent: each call mints a fresh handle against the same kernel-
    // owned note Spoor (`devnotes`). Closing one fd doesn't affect the
    // queue or future opens; the queue lives with the Proc (N-5).
    //
    // The returned fd reads `struct note_record` (32 bytes — name + arg +
    // sender_pid + timestamp_ns; ABI-pinned in <thylacine/notes.h>) one
    // record per read() call at v1.0. poll() integrates: POLLIN iff the
    // queue has at least one entry whose NOTE_BIT_* is NOT in the calling
    // Thread's note_mask.
    //
    // Returns the new fd (>= 0) on success, -1 on:
    //   - handle table full
    //   - devnotes_open failure (defense-in-depth; structurally impossible)
    SYS_NOTE_OPEN    = 44,

    // SYS_NOTIFY(handler_va) — register / clear the async note handler.
    //   x0 = handler_va   user-VA of the handler function (0 to clear).
    // The handler is per-Proc (inherited across rfork(RFPROC) — the v1.0
    // rfork path is single-Proc-spawn; the inheritance lands when
    // pthread_create-equivalent rfork-share semantics arrive). When set,
    // the EL0-return-tail dispatch in arch/arm64/exception.c pops the
    // next deliverable note from the queue and lands the handler on it.
    //
    // Returns 0 on success, -1 on:
    //   - handler_va is non-zero AND outside the user-VA bound
    SYS_NOTIFY       = 45,

    // SYS_NOTED(arg) — return from a running note handler.
    //   x0 = arg    NCONT (= 0; restore saved user context + resume)
    //               NDFLT (= 1; take the note's default action)
    //               NINTR (= 2; as NCONT, and the resumed code's next system
    //               call does not wait: a wait of it that a caught note may
    //               end answers -T_E_INTR at once. For that one call, used
    //               or not; notes.h, "SYS_NOTED arg semantics")
    //
    // NDFLT's action is PER-NOTE since #15 -- it is NOT "exits(name)" for
    // every note, which is what this block used to say. The kernel looks the
    // in-flight note's name up in its default-action table and does one of
    // three things:
    //   TERMINATE  interrupt / kill / pipe / tty:quit / tty:hup
    //              -> exits(name); the Proc goes ZOMBIE (multi-thread: the
    //              whole Proc, via the group-terminate cascade). NEVER RETURNS.
    //   STOP       tty:susp / tty:ttin
    //              -> the saved user context is restored exactly as NCONT
    //              restores it, then the kernel job-stops the Proc; execution
    //              resumes at the interrupted instruction when a tty:cont
    //              arrives. RETURNS (x0 = the restored pre-handler value).
    //              DISCARDED, having done nothing, if the caller's process
    //              group is orphaned -- POSIX, because no one could resume it.
    //              An implementer cannot distinguish that from a stop-then-
    //              resume, and should not need to.
    //              DOES NOT RETURN where the mask that is back lets in a queued
    //              note whose default is TERMINATE, and no handler that holds it
    //              comes first: the Proc dies of that note instead of stopping,
    //              as it would at the return of any call. With a stop in force
    //              already the Proc stays stopped, and that note is met after it.
    //   IGNORE     child_exit / tty:winch / tty:cont
    //              -> restore and return; byte-identical to NCONT, because
    //              doing nothing IS the default action. RETURNS.
    //
    // So NCONT never returns normally, and NDFLT returns for two of its three
    // dispositions, for STOP with the exception above. In every returning case the exception_context has been
    // rewritten from t->note_saved_*, so x0 carries the pre-handler value
    // rather than a status.
    //
    // Returns -1 on:
    //   - caller is NOT in a handler (t->in_handler == false)
    //   - arg is none of the three
    SYS_NOTED        = 46,

    // SYS_POSTNOTE(pid, name_va, name_len) — post a note to another Proc.
    //   x0 = pid        target Proc's pid, OR the self-post sentinel
    //                    pid == 0 (P6-pouch-signals sub-chunk 13b — used
    //                    by pouch's raise() since pouch has no userspace
    //                    getpid path at v1.0). POSIX kill(0, sig) means
    //                    every process in the caller's process group; the
    //                    gate below admits one Proc at a time, so the
    //                    sentinel reaches only the caller. A negative pid
    //                    names no Proc (-T_E_SRCH); Pouch's kill and the
    //                    phenotype's refuse a group target with EPERM
    //                    before they get here
    //   x1 = name_va    user-VA pointer to the note name bytes
    //   x2 = name_len   bytes (1..NOTE_NAME_MAX-1; NUL not required —
    //                    name_len is authoritative). 0 is the PROBE
    //                    (kill(pid, 0); operator vote 2026-10-14 #6): the
    //                    gate below is asked and nothing is posted; x1 is
    //                    not read. Self (pid == 0 or the caller's own)
    //                    answers 0; another pid answers the post's own
    //                    gate: 0 for the caller's child (dead but unreaped
    //                    included), -T_E_ACCES for any other Proc,
    //                    -T_E_SRCH for none.
    //
    // Permission gate at v1.0: caller must be the target's parent OR
    // pid == caller's own pid OR pid == 0 (self-post is always allowed).
    // Future: CAP_KILL (ARCH §7.6.8 [OPEN Q 7.6.B]) plus the long-term
    // namespace-shape (write to /proc/<pid>/note when path resolution
    // arrives).
    //
    // Returns 0 on success, else a negative errno (operator vote 2026-10-14):
    //   -T_E_INVAL  name_len > NOTE_NAME_MAX - 1; a NUL or non-printable
    //               byte; a name not in the supported set (NOTE_NAME_* in
    //               <thylacine/notes.h>); a kernel-only name (tty:*, sak,
    //               a snare:* to another Proc)
    //   -T_E_FAULT  name_va outside the user-VA bound / unmapped
    //   -T_E_SRCH   no Proc holds pid
    //   -T_E_ACCES  the target is not the caller's child (never -T_E_PERM,
    //               which is -1, the flat sentinel)
    //   -T_E_AGAIN  the target's note queue is full
    // The name is judged first, before the pid is looked for: a refused name is
    // -T_E_INVAL whatever the target, a missing one included. A child that is
    // dead but not yet reaped answers 0 to a name it may be sent and receives
    // nothing. A self-post of snare:segv, snare:bus, snare:ill, snare:fpe or
    // snare:abort NEVER RETURNS: the kernel ends the caller with that snare
    // through its fault path (notes_self_death_snare).
    SYS_POSTNOTE     = 47,

    // SYS_NOTE_MASK(new_mask, old_mask_out_va) — set the calling Thread's
    //   x0 = new_mask         the new mask (bit set = defer that note)
    //   x1 = old_mask_out_va  user-VA pointer to a u64; the previous mask
    //                          is written there if old_mask_out_va != 0
    // The mask is per-Thread (POSIX pthread_sigmask semantics). A new thread
    // starts with its creator's mask (SYS_THREAD_SPAWN and the phenotype's
    // clone); a native exec clears it.
    // Unsupported bits are tolerated (set but unused) so future supported-
    // note additions don't break old userspace that wrote a wider mask.
    //
    // Returns 0 on success, -1 on:
    //   - old_mask_out_va is non-zero AND outside the user-VA bound /
    //     unmapped at store time
    SYS_NOTE_MASK    = 48,

    // SYS_SPAWN_FULL_ARGV(req_va) — combined spawn primitive that subsumes
    // SYS_SPAWN / SYS_SPAWN_WITH_FDS / SYS_SPAWN_WITH_CAPS / SYS_SPAWN_FULL
    // / SYS_SPAWN_WITH_PERMS and adds argv pass-through (P6-pouch-stratumd-
    // boot sub-chunk 16b-alpha). v1.0 spawn surfaces inherit argv =
    // [name] (one entry); stratumd in sub-chunk 16b-beta needs real argv
    // (binary path + --keyfile + --listen + ...). Rather than adding yet
    // another permutation to the SYS_SPAWN_* family, this entry takes a
    // single user pointer to a struct sys_spawn_args carrying every
    // existing spawn feature plus the new argv buffer.
    //
    //   x0 = req_va         user-VA pointer to a struct sys_spawn_args
    //                       (must be fully mapped + readable; alignment
    //                        is not required — the kernel reads byte-by-
    //                        byte to be alignment-tolerant)
    //
    // The struct's wire fields (see struct sys_spawn_args below) carry
    // name + argv + fds + cap_mask + perm_flags. Validation rules + error
    // semantics mirror the SYS_SPAWN_WITH_PERMS handler one-to-one for the
    // shared fields; the new argv fields are validated against the
    // SYS_SPAWN_ARGV_* bounds + the NUL-termination invariant.
    //
    // Lifetime: the kernel copies the argv_data buffer into kernel memory
    // BEFORE rfork. The buffer is owned by the spawn_args struct until the
    // child thunk consumes it via exec_setup_with_argv; the user-side
    // buffer is never observed post-syscall. argv buffer never crosses
    // Proc boundaries by handle transfer (strings only — I-4 + I-5
    // structurally upheld; argv contains no handles).
    //
    // The child observes argv via the System V startup frame at sp
    // (exec_build_init_stack lays out argc / argv[] / envp[] / auxv +
    // strings region; pouch's musl _start exposes argv to main).
    //
    // Returns the child's pid on success (positive), a -T_E_* on failure, the walk's
    // own reason, -T_E_NOEXEC for a file that is no image and -T_E_ACCES for one I-12 or
    // the NX rule refuses among them. An interpreter is the child's to load, so one that
    // is missing or no image reads a pid and a child that exits. The failures:
    //   - req_va outside the user-VA bound / unmapped at struct-copy time
    //   - any field outside its documented bounds (name_len, argv_data_len,
    //     argc, fd_count, perm_flags, cap_mask — same as the legacy
    //     SYS_SPAWN_WITH_PERMS rejections)
    //   - ext_flags carries a bit outside SPAWN_EXT_FLAGS_ALL (a caller
    //     cannot announce a tail this kernel does not read)
    //   - argv_data does not end in NUL OR NUL count != argc
    //   - argc > 0 but argv_data_len == 0 (or vice versa — the two
    //     fields are tied; argc == 0 requires argv_data_len == 0 and
    //     vice versa)
    //   - perm_flags carries any bit outside SPAWN_PERM_ALL
    //   - perm_flags nonzero but caller is not console-attached
    //   - any inherited fd is not a KOBJ_SPOOR handle
    //   - binary not resolvable in the namespace, OR exceeds EXEC_FILE_MAX
    //     (REVENANT R-4 retired the 1-MiB SYS_SPAWN_BLOB_MAX slurp cap)
    //   - kmalloc OOM at any step
    //   - rfork_with_caps OOM (Proc / Thread allocation)
    SYS_SPAWN_FULL_ARGV = 49,

    // SYS_FSTAT(spoor_fd, stat_va) → 0 / -errno (P6-pouch-stratumd-boot sub-chunk
    // 16b-gamma; A-2a grew it to 80). Populate the user-VA `struct t_stat` with
    // metadata for the file opened on `spoor_fd`. The Thylacine-native stat
    // surface — Plan 9 9P qid identity carried verbatim alongside POSIX-shaped
    // mode/size/timestamps so pouch's `fstat()` can translate to musl's
    // `struct stat` without losing 9P provenance.
    //
    //   x0 = spoor_fd   (hidx_t; must be KOBJ_SPOOR — any rights)
    //   x1 = stat_va    user-VA pointer to an 88-byte struct t_stat (must be
    //                   fully mapped + writable; alignment NOT required — the
    //                   kernel stores byte-by-byte for alignment tolerance)
    //
    // The kernel dispatches to dev->stat_landed or stat_native. Every Dev a namespace fd can
    // carry implements it except devcap (/cap); a slotless Dev answers -T_E_IO.
    //
    // Rights: none (kind-gate only, the SYS_LSEEK precedent) — #46. fstat
    // observes metadata, not content; POSIX fstat(2) works on any valid fd
    // (Linux: O_WRONLY, O_PATH, anything; Plan 9 Tstat / 9P2000.L Tgetattr
    // have no open/read requirement). The original RIGHT_READ tightening
    // ("every v1.0 caller that fstats also reads") was falsified by the
    // standard write-then-stat pattern: an O_WRONLY create mints a
    // WRITE-only handle (omode-derived rights, A-3 F1), and cmd/go's
    // putIndexEntry fstats exactly such an fd — the -1 self-deleted every
    // fresh go-cache index entry. The tightening also guarded nothing for
    // any Proc that can WALK the path: metadata is already reachable by
    // re-walking it O_PATH (#81 keeps fstat allowed on O_PATH by design).
    // The one real residual (#46 audit F1) -- a spawn-endowed
    // rights-stripped handle in a child whose Territory cannot walk the
    // file now reveals its metadata -- is ACCEPTED by the POSIX/Plan 9
    // fd-passing precedent (a passed fd conveys fstat; rights-stripping
    // bounds read/write/transfer, never metadata secrecy).
    //
    // Returns 0 on success (out_stat populated), or:
    //   - -T_E_BADF: spoor_fd names no Spoor and no /srv listener, which is a
    //     socket (empty, closed, out of range, or another kind)
    //   - -T_E_FAULT: stat_va outside the user-VA bound / unmapped at store time
    //   - the Dev's refusal: its -errno when in [-4095,-2] (dev9p carries the
    //     server's), else -T_E_IO (no stat_native slot, or a flat Dev failure);
    //     a Dev's -T_E_BADF reads -T_E_IO too, since the handle is live
    //
    // Audit-bearing: touches `kernel/syscall.c` (rights gate + uaccess store)
    // + `kernel/devramfs.c` (the stat_native implementation). CLAUDE.md
    // §"stratumd boot mount close" audit-trigger row.
    SYS_FSTAT        = 50,   // arg: spoor_fd (x0), stat_va (x1)

    // SYS_LSEEK(spoor_fd, offset, whence) → new_offset / -errno (P6-pouch-stratumd-
    // boot sub-chunk 16b-gamma). Position the kernel-side read/write cursor
    // for `spoor_fd`. Maps to POSIX `lseek(2)`. The cursor is the `s64 offset`
    // field of the Spoor that SYS_READ / SYS_WRITE advance per call.
    //
    //   x0 = spoor_fd   (hidx_t; must be KOBJ_SPOOR; rights not required —
    //                    the cursor is metadata local to the open file, not
    //                    a read or write of content)
    //   x1 = offset     signed 64-bit offset; interpretation depends on
    //                   `whence` (treated as s64 throughout)
    //   x2 = whence     T_SEEK_SET (0) / T_SEEK_CUR (1) / T_SEEK_END (2)
    //
    // Semantics:
    //   - T_SEEK_SET: new_offset = offset                  (offset >= 0)
    //   - T_SEEK_CUR: new_offset = c->offset + offset      (overflow check)
    //   - T_SEEK_END: new_offset = file_size + offset      (overflow check;
    //                 file_size queried via dev->stat_native; Devs without
    //                 stat_native answer -T_E_IO)
    //
    // The kernel rejects new_offset < 0 (POSIX EINVAL). The cursor is set
    // ATOMICALLY relative to a concurrent reader/writer on the same Spoor
    // — concurrent SYS_READ / SYS_WRITE on the same fd from different
    // threads is unspecified at v1.0 (no per-Spoor cursor lock yet); the
    // POSIX user should serialize themselves.
    //
    // Returns the new offset (>= 0) on success, or:
    //   - -T_E_BADF: spoor_fd names no Spoor (empty, closed, out of range, or
    //     another kind)
    //   - -T_E_INVAL: whence not in {T_SEEK_SET, T_SEEK_CUR, T_SEEK_END}, or
    //     new_offset would be < 0 or overflow (T_SEEK_SET with offset < 0;
    //     T_SEEK_CUR or T_SEEK_END past either end)
    //   - -T_E_IO: T_SEEK_END on a Dev without stat_native, or its stat fails
    //   - -1: a Dev that is not seekable (POSIX names ESPIPE, which the
    //     registry does not yet; the #100 residual)
    //
    // Audit-bearing: per the SYS_FSTAT row in CLAUDE.md.
    SYS_LSEEK        = 51,   // arg: spoor_fd (x0), offset (x1), whence (x2)

    // P6-pouch-stratumd-boot 16c: SYS_ATTACH_9P_SRV(srv_fd, aname_va,
    //                                                 aname_len, n_uname,
    //                                                 flags)
    //                                                 -> spoor_fd / -1
    //   x0 = srv_fd      (hidx_t; must be a byte-mode CSRVCLIENT conn Spoor
    //                    (KOBJ_SPOOR) the caller holds, with RIGHT_READ +
    //                    RIGHT_WRITE -- the kernel 9P client writes
    //                    Twalk/Tread/Twrite and reads Rwalk/Rread/Rwrite
    //                    over the conn's c2s/s2c rings)
    //   x1 = aname_va    (user-VA pointer to the attach name string;
    //                    NUL not required -- aname_len authoritative)
    //   x2 = aname_len   (bytes; <= SYS_ATTACH_ANAME_MAX = 256;
    //                    zero-length aname is permitted)
    //   x3 = n_uname     (u32; 0 for no-auth attach at v1.0)
    //   x4 = flags       (B1: SYS_ATTACH_9P_LOOSE opts the minted client
    //                    into the per-attach loose mode -- the mounter
    //                    asserts the single-writer premise for THIS attach
    //                    (docs/chase/B1-VOTE.md + the ARCH I-38 row); a
    //                    cached-open whose RPC-free hint fully hits then
    //                    skips the per-open wire revalidation.
    //                    Unknown bits reject, SYS_ATTACH_9P_CAPE and
    //                    SYS_ATTACH_9P_REMOTE among them: over /srv the
    //                    identity cape and the remote declaration are the
    //                    POSTER's -- a service posted DMSRVCAPE capes every
    //                    attach over it (IDENTITY-DESIGN 3.2), and one
    //                    posted DMSRVREMOTE marks every attach over it
    //                    remote (HAUL-DESIGN 4.8).
    //                    The #112 ABI discipline: EVERY
    //                    caller sets x4 -- the libt/libthyla-rs wrappers
    //                    take it as an explicit parameter)
    //
    // Parallel to SYS_ATTACH_9P but the transport is a byte-mode SrvConn
    // reached by open=connect (SYS_OPEN on a byte-mode /srv service ->
    // devsrv_open_connect -> a CSRVCLIENT conn Spoor) rather than a Spoor
    // pair. Pre-stalk-3b-β the endpoint was a KObj_Srv handle from
    // SYS_SRV_CONNECT; C1 retargeted it to the KOBJ_SPOOR conn Spoor. The
    // composition (srvconn_attach_dev9p_root):
    //   1. handle_get(srv_fd) -> KOBJ_SPOOR slot; CSRVCLIENT flag check;
    //      devsrv_conn_of -> the SrvConn
    //   2. atomic-ACQUIRE on cn->byte_mode; reject if 9P-mode (a 9P-mode
    //      service is connected via open=connect directly, not attached)
    //   3. kmalloc + p9_srvconn_transport_init (takes 1 srvconn_ref) +
    //      srvconn_set_kernel_attached (the rings become load-bearing for
    //      the kernel 9P client; userspace I/O on the conn Spoor is then
    //      refused by devsrv_read/write's kernel_attached guard)
    //   4. p9_attached_create -> drives Tversion + Tattach on the
    //      kernel-owned p9_client wrapping the adapter (the per-SrvConn
    //      embedded 9P client was retired in stalk-3b-β-D; this SHARED
    //      kernel client is the only one over the rings)
    //   5. p9_attached_root_spoor -> dev9p Spoor pointing at the bound
    //      root_fid
    //   6. handle_alloc KOBJ_SPOOR with RIGHT_READ | WRITE | TRANSFER
    //      (same rights envelope as SYS_ATTACH_9P)
    //
    // The returned KOBJ_SPOOR fd can be passed to SYS_MOUNT to graft
    // the resulting 9P tree at a target path in the caller's territory.
    //
    // Lifetime: the caller's conn-Spoor handle reference is INDEPENDENT
    // of the adapter's reference. Userspace closing the source srv_fd
    // does NOT tear down the SrvConn while the returned KOBJ_SPOOR is
    // still alive (the conn Spoor's close honors kernel_attached: skip
    // teardown, unref only; the p9_attached holds the adapter holds its
    // own srvconn_ref). The SrvConn lives until ALL holders unref --
    // matches the SYS_ATTACH_9P discipline for transport-Spoor refs
    // (p9_attached_install_transport).
    //
    // Returns: x0 = new fd (>=0) on success; -1 on:
    //   - invalid srv_fd (not KOBJ_SPOOR / not CSRVCLIENT / not a devsrv
    //     conn Spoor / out-of-range / corrupted)
    //   - srv_fd missing RIGHT_READ or RIGHT_WRITE
    //   - srv_fd is 9P-mode (byte-mode gate)
    //   - aname_va outside user-VA bound OR aname_len > SYS_ATTACH_ANAME_MAX
    //   - n_uname > U32_MAX
    //   - kmalloc OOM for adapter / p9_attached_create handshake failure
    //   - handle table full
    //
    // Audit-bearing: CLAUDE.md §"Audit-triggering changes" SYS_ATTACH_
    // 9P_SRV row.
    SYS_ATTACH_9P_SRV = 52,  // arg: srv_fd, aname_va, aname_len, n_uname, flags

    // P6-pouch-stratumd-boot 16c: SYS_PIVOT_ROOT(new_root_fd) -> 0 / -1
    //   x0 = new_root_fd   (hidx_t; must be KOBJ_SPOOR with RIGHT_READ)
    //
    // Atomic root_spoor swap for the caller's Territory. Unlike
    // SYS_CHROOT (which is documented for initial-chroot use and
    // typically called by kproc at boot to stamp the devramfs root),
    // SYS_PIVOT_ROOT is the long-running-Proc primitive that exchanges
    // an existing root for a new one. Joey calls this LAST in its
    // bringup, swapping its devramfs root for stratumd's mounted FS
    // root (the dev9p Spoor from SYS_ATTACH_9P_SRV + SYS_MOUNT).
    //
    // Semantics (mirrors Linux pivot_root(2) minus the put_old arg --
    // the displaced root is simply unreferenced via spoor_clunk, which
    // tears down the underlying tree IF this was the last holder):
    //   1. handle_get(new_root_fd) -> KOBJ_SPOOR slot
    //   2. validate rights (RIGHT_READ on the new root)
    //   3. territory_pivot_root(territory, new_root_spoor):
    //        a. spoor_ref(new) -- bump BEFORE swap (extincts on
    //           corrupted source under spoor_ref's invariant; pre-
    //           swap any failure leaves the territory unchanged)
    //        b. atomically replace root_spoor with new
    //        c. spoor_clunk(old) -- if territory was last holder,
    //           Dev close hook runs (frees underlying state)
    //
    // Idempotent on same-spoor (returns 0 without bumping refcount).
    //
    // Why distinct from SYS_CHROOT (not a re-chroot): semantic clarity
    // for the audit trail + future v1.x extensibility (e.g., preserving
    // specific bind mounts across the pivot) without re-litigating
    // SYS_CHROOT's contract. Closes the v1.x note in usr/joey/joey.c
    // around line 293-304 ("v1.x adds SYS_UNCHROOT or a proper
    // pivot_root").
    //
    // Like SYS_CHROOT, a real swap REMOVES the mount entries the new root
    // cannot reach (ARCH 9.6.10) -- which is why a non-directory is refused
    // here as it always was there: a bad pivot used to wedge resolution until
    // the caller pivoted back; with the shed it would strip the table for good.
    //
    // Returns: 0 on success, -1 (flat; no errno) on:
    //   - new_root_fd not KOBJ_SPOOR / out-of-range / missing RIGHT_READ
    //   - new_root_fd is not a DIRECTORY (QTDIR)
    //   - new_root_fd is open, and its server refuses a copy of it (an open
    //     directory serves as SYS_CHROOT's does)
    //   - the caller has NO CURRENT ROOT (pivot exchanges a root; the initial
    //     root is SYS_CHROOT's to install)
    //   - caller has no Territory (kernel invariant -- structurally
    //     impossible for userspace; defense-in-depth)
    //
    // Audit-bearing: CLAUDE.md §"Audit-triggering changes" SYS_PIVOT_
    // ROOT + territory_pivot_root row.
    SYS_PIVOT_ROOT   = 53,   // arg: new_root_fd (x0)

    // Convergence-detour FS-mutation foundation (IDENTITY-DESIGN.md §9.2).
    //
    // SYS_WALK_CREATE(parent_fd, name_va, name_len, omode, perm) -> opened_fd / -1
    //   The create-then-open sibling of SYS_WALK_OPEN. Creates the single
    //   component `name` inside the directory `parent_fd` and returns a NEW
    //   opened KOBJ_SPOOR fd referring to the created object (file OR dir).
    //   What is mounted on the directory is met: the create lands in the mounted
    //   root, in a union in its member that takes creates (EACCES without one).
    //   x0 = parent_fd  (hidx_t; KOBJ_SPOOR with RIGHT_WRITE -- create mutates
    //                    the directory -- OR the SYS_WALK_OPEN_FROM_ROOT
    //                    sentinel (u64)-1 for the caller's Territory root --
    //                    OR SYS_NAME_IS_PATH: mkdir of a whole path, which
    //                    answers 0 and installs no handle.)
    //   x1 = name_va    (user-VA of the single component name.)
    //   x2 = name_len   (bytes; > 0, <= SYS_WALK_OPEN_NAME_MAX; reject '/' '\0'
    //                    + the "." / ".." entries, same shape as SYS_WALK_OPEN.)
    //   x3 = omode      (Plan 9 open mode for the returned fd; OREAD/OWRITE/
    //                    ORDWR + optional OTRUNC; SYS_WALK_OPEN_OMODE_VALID.
    //                    For a DMDIR create the new dir is opened OREAD
    //                    regardless -- you readdir a directory, never write it.)
    //   x4 = perm       (u32 Plan 9 perm. Low 9 bits = rwxrwxrwx mode. The
    //                    DMDIR bit (0x80000000) selects directory creation
    //                    (Tmkdir) instead of a file (Tlcreate). Bits outside
    //                    SYS_WALK_CREATE_PERM_VALID are rejected.)
    //
    // The created object's group is the parent directory's (IDENTITY-DESIGN
    // 3.5 F-5), carried into the 9P Tlcreate/Tmkdir gid field; its mode is the
    // asked mode less the caller's umask, bounded by the parent's (9.7 M8).
    //
    // Returns: x0 = opened KOBJ_SPOOR fd (>=0; R|W|TRANSFER, matching
    // SYS_WALK_OPEN) on success, or -1 on:
    //   - parent_fd not KOBJ_SPOOR / missing RIGHT_WRITE (excluding FROM_ROOT)
    //   - FROM_ROOT sentinel used but no pivoted root_spoor
    //   - backing Dev has no walk or no create vtable op (e.g. read-only ramfs)
    //   - name_va outside user-VA / name_len 0 / > 64 / contains '/' or '\0' /
    //     "." / ".."
    //   - omode has bits outside SYS_WALK_OPEN_OMODE_VALID
    //   - perm has bits outside SYS_WALK_CREATE_PERM_VALID
    //   - dev->create fails (Rlerror: name exists / no space / server perm)
    //   - handle table full
    //
    // Audit-bearing: CLAUDE.md FS-mutation-syscalls row.
    SYS_WALK_CREATE  = 54,   // arg: parent_fd, name_va, name_len, omode, perm

    // SYS_FSYNC(fd, datasync) -> 0 / -errno (FS-mutation foundation; §9.2).
    //   x0 = fd        (hidx_t; KOBJ_SPOOR with RIGHT_WRITE -- fsync is the
    //                   write-side durability barrier.)
    //   x1 = datasync  (u32; 0 = full fsync [data + metadata], 1 = data only.)
    // The "write-then-fsync = durable" contract on the integrity FS. Dispatches
    // dev->fsync (dev9p -> p9_client_fsync -> Stratum Tsync; in-memory-durable
    // Devs no-op success). Returns -T_E_BADF for an fd that is not a
    // KOBJ_SPOOR or lacks RIGHT_WRITE; -T_E_OPNOTSUPP when the Dev has no
    // .fsync slot (a pipe, the console); the Dev's -errno (a server Rlerror)
    // otherwise, or a legacy Dev's bare -1.
    // Audit-bearing: CLAUDE.md FS-mutation-syscalls row.
    SYS_FSYNC        = 55,   // arg: fd (x0), datasync (x1)

    // SYS_READDIR(fd, buf_va, buf_len) -> bytes_written (>=0) / -1 (§9.2).
    //   x0 = fd        (hidx_t; KOBJ_SPOOR opened on a directory, RIGHT_READ.)
    //   x1 = buf_va    (user-VA out buffer.)
    //   x2 = buf_len   (1 .. SYS_RW_STACK (4096).)
    // Reads the next run of directory entries into buf, advancing the Spoor's
    // offset (the same offset SYS_READ / SYS_LSEEK use); 0 bytes returned ==
    // end-of-directory. The buffer is the raw 9P2000.L Treaddir dirent stream
    // (per entry: qid(13) + offset(8) + type(1) + name_len(2 LE) + name); the
    // caller parses it. Dispatches dev->readdir (dev9p -> p9_client_readdir).
    // Returns -1 on: fd not KOBJ_SPOOR / missing RIGHT_READ; buf_len 0 or >
    // SYS_RW_STACK; buf_va outside user-VA; the Dev has no .readdir slot;
    // server Rlerror. Audit-bearing: CLAUDE.md FS-mutation-syscalls row.
    SYS_READDIR      = 56,   // arg: fd (x0), buf_va (x1), buf_len (x2)

    // Convergence-detour FS-gamma (IDENTITY-DESIGN.md §9.3). rename + unlink,
    // pulled forward ahead of A-1b to give corvus's identity-DB persistence the
    // classic write-tmp + fsync + atomic rename-swap substrate (and owed for the
    // A-2 coreutils mv/rm/rmdir). The kernel 9P client already implements the
    // wire half (p9_client_renameat / unlinkat); these are the syscall wrappers
    // + two new Dev vtable slots (.rename / .unlink). Unlike SYS_WALK_CREATE,
    // renameat/unlinkat operate on the dirfid(s) BY NAME and do not transition
    // them, so the handlers run the op DIRECTLY on the looked-up dir Spoor(s)
    // with no clone-walk (mirrors SYS_FSYNC / SYS_READDIR).
    //
    // SYS_RENAME(olddir_fd, oldname_va, oldname_len, newdir_fd, newname_va, newname_len) -> 0 / -1
    //   Atomically rename/move the single component `oldname` in directory
    //   `olddir_fd` to `newname` in `newdir_fd`. POSIX rename(2) / 9P Trenameat:
    //   an existing destination is ATOMICALLY REPLACED (the property A-1b's
    //   DB-swap relies on).
    //   x0 = olddir_fd  (hidx_t; KOBJ_SPOOR directory with RIGHT_WRITE -- OR the
    //                    SYS_WALK_OPEN_FROM_ROOT sentinel (u64)-1 for the
    //                    Territory root -- OR SYS_NAME_IS_PATH: x1 and x2 are
    //                    a whole path. Both directories are mutated.)
    //   x1 = oldname_va (user-VA of the source single-component name.)
    //   x2 = oldname_len(1 .. SYS_WALK_OPEN_NAME_MAX; reject '/' '\0' "." "..".)
    //   x3 = newdir_fd  (hidx_t; KOBJ_SPOOR directory with RIGHT_WRITE -- OR
    //                    FROM_ROOT, OR SYS_NAME_IS_PATH for x4 and x5. Must
    //                    be the SAME device as olddir_fd -- a 9P renameat is
    //                    within one server; else -T_E_XDEV.)
    //   x4 = newname_va (user-VA of the destination single-component name.)
    //   x5 = newname_len(1 .. SYS_WALK_OPEN_NAME_MAX; reject '/' '\0' "." "..".)
    //   Returns 0 on success, -1 on: either fd not KOBJ_SPOOR / missing
    //   RIGHT_WRITE; FROM_ROOT with no pivoted root; name bounds / '/' / '\0' /
    //   "." / ".."; cross-Dev (or, for dev9p, cross-session); Dev has no .rename
    //   slot; server Rlerror (source ENOENT; dest a non-empty dir; EXDEV; perm).
    //   Audit-bearing: CLAUDE.md FS-mutation-syscalls (rename / unlink) row.
    SYS_RENAME       = 57,   // arg: olddir_fd, oldname_va, oldname_len, newdir_fd, newname_va, newname_len

    // SYS_UNLINK(parent_fd, name_va, name_len, flags) -> 0 / -1 (FS-gamma; §9.3).
    //   Remove the single component `name` from directory `parent_fd` -- a
    //   non-directory, or (with SYS_UNLINK_REMOVEDIR) an EMPTY directory. 9P
    //   Tunlinkat. What is mounted on the directory is met, as in SYS_RENAME: a
    //   union loses the name in the member that holds it.
    //   x0 = parent_fd  (hidx_t; KOBJ_SPOOR directory with RIGHT_WRITE -- OR
    //                    FROM_ROOT -- OR SYS_NAME_IS_PATH: x1 and x2 are a
    //                    whole path.)
    //   x1 = name_va    (user-VA of the single-component name to remove.)
    //   x2 = name_len   (1 .. SYS_WALK_OPEN_NAME_MAX; reject '/' '\0' "." "..".)
    //   x3 = flags      (u32; 0 = unlink a non-directory; SYS_UNLINK_REMOVEDIR
    //                    = rmdir an empty directory. Any other bit set -> -1.)
    //   Returns 0 on success, -1 on: parent not KOBJ_SPOOR / missing
    //   RIGHT_WRITE; FROM_ROOT with no pivoted root; name bounds / '/' / '\0' /
    //   "." / ".."; reserved flag bit; Dev has no .unlink slot; server Rlerror
    //   (ENOENT; ENOTEMPTY for rmdir on a non-empty dir; EISDIR/ENOTDIR mode
    //   mismatch; perm). Audit-bearing: CLAUDE.md FS-mutation (rename/unlink) row.
    SYS_UNLINK       = 58,   // arg: parent_fd, name_va, name_len, flags

    // Convergence-detour A-2a (IDENTITY-DESIGN.md §9.5). The chmod/chown
    // MECHANISM: set a file's mode/owner/group via 9P Tsetattr. The kernel 9P
    // client already implements the wire half (p9_client_setattr); this is the
    // syscall wrapper + a new NULL-permitted Dev vtable slot (.wstat_native ->
    // dev9p_wstat_native). Register-passed: mode + uid + gid fit in x1..x4 with
    // the valid mask in x1. SIZE (truncate) later took x5 (Go Stage 5), and
    // ATIME/MTIME took x6, a pointer to the two times (G12, vote 18 of
    // 2026-10-22: one metadata syscall, the Plan 9 wstat shape, rather than a
    // separate utimens number).
    //
    // This chunk builds the MECHANISM only. The per-file rwx PERMISSION check
    // (who may chmod/chown -- owner-only chmod, CAP_HOSTOWNER chown) is A-2d
    // (the kernel rwx-enforcement layer); at A-2a the handle RIGHT_WRITE gate was
    // the only gate, and I-22 stands (no rwx enforcement exists yet to bypass).
    //
    // #47 (the #46 sibling, landed with #37): the RIGHT_WRITE gate is DROPPED --
    // the fd is kind-gated only (KOBJ_SPOOR, any rights). POSIX fchmod(2)/
    // fchown(2) work on an fd opened O_RDONLY: the authority to change metadata
    // is the IDENTITY axis (owner-or-CAP -- perm_wstat_check, live since A-2d/
    // A-3), never the handle's byte-I/O envelope. An O_RDONLY open mints a
    // RIGHT_READ-only handle (A-3 F1 omode-derived rights), so the old gate made
    // fchmod on it fail -1 while guarding nothing (metadata mutation stayed
    // reachable by re-walking the path -- the fd is just a name for the file;
    // the SYS_FSTAT/#46 + SYS_LSEEK precedent).
    //
    // SYS_WSTAT(fd, valid, mode, uid, gid, size, times) -> 0 / -errno
    //   x0 = fd     (hidx_t; must be KOBJ_SPOOR -- any rights (kind-gate only,
    //                #47) for the METADATA axes. The write-authority gate for
    //                mode/uid/gid is perm_wstat_check on perm-enforced Devs,
    //                an identity check, not a rights check. T_WSTAT_SIZE is
    //                the exception: a CONTENT mutation (POSIX ftruncate(2)),
    //                so the fd must carry RIGHT_WRITE -- "opened for writing"
    //                under the A-3 F1 omode-derived rights; the open-time
    //                perm_check already enforced the identity W axis.)
    //   x1 = valid  (u32 bitmask of the T_WSTAT_* bits below; at least one
    //                set; any other bit -> EINVAL; a _SET bit without its time
    //                bit -> EINVAL.)
    //   x2 = mode   (u32; new permission bits when T_WSTAT_MODE. The 9 rwx bits
    //                only -- setuid/setgid/sticky (07000) + any bit outside 0777
    //                are REJECTED (EINVAL). setuid is explicitly unsupported, §S5.)
    //   x3 = uid    (u32; new owner principal-id when T_WSTAT_UID. PRINCIPAL_-
    //                INVALID (0) -> EINVAL.)
    //   x4 = gid    (u32; new group when T_WSTAT_GID. GID_INVALID (0) -> EINVAL.)
    //   x5 = size   (u64; new file length when T_WSTAT_SIZE (Go Stage 5:
    //                ftruncate for cmd/go's module cache). size > INT64_MAX
    //                -> EINVAL (the s64 offset domain). Shrink discards; extend
    //                zero-fills (Tsetattr semantics, Stratum-side).)
    //   x6 = times  (user pointer to struct t_timespec[2], atime then mtime,
    //                read ONLY when T_WSTAT_ATIME_SET or T_WSTAT_MTIME_SET is
    //                set in an otherwise well-formed mask (a malformed one is
    //                EINVAL before x6 is read), and only the entry whose _SET
    //                bit is set. tv_sec < 0,
    //                or tv_nsec outside [0, 999999999] -> EINVAL; an unreadable
    //                pointer -> EFAULT. T_WSTAT_ATIME / T_WSTAT_MTIME alone set
    //                that time to the file server's clock and read nothing.)
    //   Times follow POSIX utimensat(2): a time needs the owner or
    //   CAP_HOSTOWNER, except that both times to "now" (ATIME | MTIME with no
    //   _SET bit, POSIX's null-times touch) also admit a caller with write
    //   permission on the file (perm_check W). Like chmod they work through an
    //   O_PATH handle. ctime is the server's: every change stamps it.
    //   Returns 0, or a -errno per refusal:
    //     EINVAL      the mask or a value above is out of its domain;
    //     EBADF       fd is not a KOBJ_SPOOR handle; T_WSTAT_SIZE on a handle
    //                 without RIGHT_WRITE or on an O_PATH handle;
    //     EFAULT      x6 unreadable while a well-formed mask has a _SET bit;
    //     EACCES      perm_wstat_check denial (perm-enforced Dev; caller neither
    //                 owner nor CAP-holder, or for the touch without write
    //                 permission); a caped session refusing chown/chgrp. Never
    //                 EPERM: -EPERM is -1, which the pouch boundary-line reads
    //                 as EIO (<thylacine/errno.h>). The POSIX front ends answer
    //                 EPERM where ownership is the only possible refusal (mode,
    //                 uid, gid, any time but the touch);
    //     EOPNOTSUPP  the Dev has no .wstat_native slot;
    //     ESTALE      the fd is a loose cached open (dev9p) of a file renamed,
    //                 unlinked or replaced since its open;
    //     the server's errno (crossing by value, -1 folded to EACCES like every
    //     dev9p mutation) for a Tsetattr Rlerror or a write-behind flush
    //     failure; the file's stat failing answers its errno; EIO otherwise.
    //   Audit-bearing: CLAUDE.md A-2 FS-permission row.
    SYS_WSTAT        = 59,   // arg: fd (x0), valid (x1), mode (x2), uid (x3), gid (x4), size (x5), times (x6)

    // SYS_EXIT_GROUP(status) -- terminate the WHOLE Proc (POSIX exit_group(2)).
    // NEVER returns. Cascades termination to every peer Thread of the calling
    // Proc (proc_group_terminate flags the Proc + wakes/kicks its Threads so
    // each self-exits at its EL0-return die-check), then exits the caller; the
    // LAST Thread out transitions the Proc to ZOMBIE with `status` collapsed to
    // the ok/fail convention (status == 0 -> "ok"/0, else -> "fail"/1; the
    // structured 64-bit status is a Phase-5+ deferral). Replaces the v1.0
    // behavior where _Exit / exit_group routed to SYS_EXITS and EXTINCTED the
    // kernel when the Proc had live peer Threads. pouch rewires
    // __NR_exit_group -> 60; a single-thread Proc gets exits(status)-equivalent
    // semantics. Audit-bearing: CLAUDE.md "Group termination / cross-thread
    // shootdown" row; ARCH §7.9.1 + invariant I-24.
    //   x0 = status (int; 0 = clean exit, non-zero = error)
    SYS_EXIT_GROUP   = 60,   // arg: status (x0); NEVER returns

    // SYS_CAP_GRANT_CLEARANCE -- the A-4a clearance grant-side bridge (the
    // legate analog of SYS_CAP_GRANT). Registers a pending CLEARANCE grant for
    // `target_stripes` by calling cap_register_clearance_grant_for_writer; gated
    // on the writer holding CAP_GRANT_CLEARANCE (corvus). The 32-byte
    // /cap/grant Dev write (devcap_write) is the conceptual production path, but
    // corvus is chrooted to its storage cap and reaches the cap device by
    // syscall (not a /cap file walk) -- exactly as the hostowner grant already
    // does via SYS_CAP_GRANT. The REDEEM still rides SYS_CAP_USE (its unified
    // handler already kind-branches to the clearance core); only the grant side
    // needs this bridge. Returns 0 on success, -1 on any gate/bounds failure
    // (writer lacks CAP_GRANT_CLEARANCE, cap_mask escapes CAP_GRANTABLE_CLEARANCE
    // or is 0, no living Proc carries target_stripes, session_id == 0 or > u32).
    //   x0 = cap_mask, x1 = target_stripes, x2 = valid_for_ns, x3 = session_id
    SYS_CAP_GRANT_CLEARANCE = 61,

    // A-5a (login + session): the three boot->session-transition syscalls. The
    // session shape is "joey persists as init": joey runs its boot-test asserts,
    // signals SYS_BOOT_COMPLETE (the banner fires here, NOT on joey exit), drops
    // its boot console-attach (SYS_CONSOLE_RELINQUISH, I-27), and getty-loops
    // /sbin/login on a console handle (SYS_CONSOLE_OPEN). See IDENTITY-DESIGN.md
    // section 9.9 + the ARCH section 25.4 "A-5" audit-trigger row.

    // SYS_BOOT_COMPLETE -- init signals "boot-test asserts passed; the system is
    // up." The kernel prints the "Thylacine boot OK" banner (TOOLING.md section
    // 10 ABI) exactly ONCE here, replacing the post-joey-exit print: joey no
    // longer exits on success (it persists as the session supervisor), so the
    // banner cannot ride joey's reap. GATE: caller must be console-attached (the
    // boot console-trust anchor -- joey, pre-relinquish), so a spawned child
    // cannot spoof a premature banner (-> a false test PASS). ONE-SHOT (a 2nd
    // call is a no-op). No args. Returns 0 (or -1 if not console-attached).
    SYS_BOOT_COMPLETE = 62,

    // SYS_CONSOLE_RELINQUISH -- the caller drops its OWN console-attach
    // (PROC_FLAG_CONSOLE_ATTACHED) and, if it is the current g_console_owner,
    // clears the owner pointer. I-27 carry: during a user session corvus must be
    // the SOLE console-attached Proc, so joey (the boot anchor) relinquishes at
    // the bringup->session boundary -- else a post-SAK state is {joey,corvus}
    // both-attached. SELF-ONLY (cannot revoke another Proc). GATE: caller must be
    // console-attached (can only relinquish what you hold). No args. Returns 0
    // (or -1 if not console-attached).
    SYS_CONSOLE_RELINQUISH = 63,

    // SYS_CONSOLE_OPEN -- attach the kernel UART console Dev (/dev/cons, dc='c')
    // and install a KOBJ_SPOOR handle with RIGHT_READ|RIGHT_WRITE. The session
    // getty (joey) opens this and hands it to /sbin/login as fd 0/1/2 (the Unix
    // login-reads-the-tty model); the A-4c-1 devcons_read blocking read drains
    // the RX ring. No args. Returns the fd (>= 0) or -1. GATED on the caller
    // being console-attached (A-5a audit F2): /dev/cons is a single-reader global,
    // so an ungated open would let a user Proc steal/deny the getty's console
    // input. joey opens it while still attached -- BEFORE SYS_CONSOLE_RELINQUISH --
    // and hands it to login; login + the user shell are never console-attached.
    SYS_CONSOLE_OPEN = 64,

    // SYS_OPEN -- the multi-component pathname open (stalk-1; A-5b-0;
    // docs/STALK-DESIGN.md). Generalizes SYS_WALK_OPEN from one component to a
    // full path resolved by the `stalk` resolver (per-component X-search;
    // '.'/'..' contained at the base; one Dev at v1.0 -- mount-crossing is
    // stalk-2). Supersedes SYS_WALK_OPEN going forward (which remains as the
    // single-component fast path until its callers migrate).
    //   x0 = start_fd : a KOBJ_SPOOR handle (RIGHT_READ) on a directory
    //                   (-T_E_NOTDIR otherwise, whatever the path) OR
    //                   SYS_WALK_OPEN_FROM_ROOT ((u64)-1) for the Territory root.
    //                   With the sentinel, a RELATIVE path is first joined
    //                   against the LS-4 cwd (`territory_join_cwd`) -- i.e.
    //                   the sentinel is POSIX AT_FDCWD, not "root" alone. NOTE
    //                   the asymmetry with SYS_WALK_CREATE, whose identically-
    //                   named sentinel does NOT join and always means the root.
    //   x1 = path_va  : user-VA of the path bytes (NUL-free; '/'-separated).
    //   x2 = path_len : 1 .. SYS_OPEN_PATH_MAX.
    //   x3 = omode    : OREAD/OWRITE/ORDWR/OEXEC (+ OTRUNC); SYS_WALK_OPEN_OPATH
    //                   selects a walk-only (unopened) handle.
    // Returns an opened (or O_PATH walkable) KOBJ_SPOOR fd (>= 0) or -1.
    SYS_OPEN = 65,

    // Loom -- the io_uring-inverted shared-memory ring transport for 9P
    // (docs/LOOM.md; ABI in <thylacine/loom.h>). Userspace posts 9P-shaped ops
    // into a submission ring living in a shared Burrow; the kernel's #841
    // elected-reader 9P client drives them; R-messages return as completion
    // queue entries. The opcodes ARE the p9_client_* surface -- no new opcode
    // namespace.

    // SYS_LOOM_SETUP(entries, params_va) -> loom_fd / -1   (Loom-2a)
    //   x0 = entries   : SQ entries; power of two, 1..LOOM_MAX_ENTRIES.
    //   x1 = params_va : user-VA of a `struct loom_params`. IN: params.flags
    //                    (LOOM_SETUP_*; must be 0 at Loom-2a -- SQPOLL/CQSIZE
    //                    land later). OUT: the ring geometry (ring_va + the
    //                    per-region offsets/sizes) the caller maps.
    // Allocates the ring Burrow, maps it RW into the caller (the burrow-attach
    // window), installs a KObj_Loom handle, fills params, returns the fd. -1 on
    // bad args / non-zero flags / OOM / handle-table-full.
    SYS_LOOM_SETUP   = 66,   // arg: entries (x0), params_va (x1)

    // SYS_LOOM_REGISTER(loom_fd, op, arg_va, nargs) -> 0 / -errno   (Loom-2a)
    //   x0 = loom_fd : a KObj_Loom handle.
    //   x1 = op      : LOOM_REGISTER_HANDLES (install the fixed-handle table)
    //                  or LOOM_REGISTER_BUFFERS (pin the buffer table, Loom-6).
    //   x2 = arg_va  : LOOM_REGISTER_HANDLES -> user-VA of a u32[nargs] of fds
    //                  (each must name a file of a 9P server). The
    //                  call REPLACES the whole table (IORING_REGISTER_FILES
    //                  semantics); each registered handle is resolved + its
    //                  rights snapshotted (the I-30 submit-time-pin substrate).
    //                  LOOM_REGISTER_BUFFERS -> a struct loom_buf_reg[nargs].
    //                  A block with a registered buffer is shared by no fork from
    //                  then on, sealed or not: the ring writes it past the mapping.
    //   x3 = nargs   : 0..LOOM_MAX_REG_HANDLES (or LOOM_MAX_REG_BUFFERS).
    // -EBADF: loom_fd names no ring (closed, or not a Loom), or a listed fd is
    // not open or not a Spoor. -EFAULT: the array is unreadable. A dev9p
    // Spoor's write-behind flush failing, or an error an earlier flush latched,
    // returns that errno (-ENOSPC, the server's -EIO, a caught note's -EINTR;
    // operator vote 2026-10-07). -EINVAL otherwise: an unknown op, nargs out of
    // range, a listed file that is not a 9P server's, a buffer range that is not one writable anon VMA. loom_fd, op and
    // nargs are refused, never truncated, when they do not fit 32 bits.
    SYS_LOOM_REGISTER = 67,  // arg: loom_fd (x0), op (x1), arg_va (x2), nargs (x3)

    // SYS_LOOM_ENTER(loom_fd, to_submit, min_complete, flags) -> n / -1  (Loom-3)
    //   x0 = loom_fd      : a KObj_Loom handle.
    //   x1 = to_submit    : consume up to this many SQEs from the SQ (in SQ-index
    //                       order), dispatch each to the 9P engine (async submit
    //                       + the submit-time pin, docs/LOOM.md 8.5). One that
    //                       finds no room stays in the ring, and is taken in the
    //                       wait below when there is some.
    //   x2 = min_complete : after submitting, drive the engine reader until at
    //                       least this many CQEs are available to reap (bounded
    //                       by in-flight ops and the CQ's entries -- never blocks for
    //                       completions that cannot arrive). The wait is
    //                       death-interruptible (#811).
    //   x3 = flags        : LOOM_ENTER_* (LOOM_ENTER_GETEVENTS / _NONBLOCK).
    // Returns the number of SQEs accepted (>= 0; a slot with a bad index is consumed,
    // counted in `dropped` and not here; always 0 on an SQPOLL ring; a private ring
    // counts what it consumed, ASYNC-SERVICE-ABI.md), -T_E_BADF when loom_fd names
    // no ring (a descriptor wider than an index names none), or -T_E_INVAL
    // for an unknown flag; to_submit, min_complete and flags are refused
    // (-T_E_INVAL), never truncated, when they do not fit 32 bits. Per-op
    // failures (bad opcode / handle / rights) surface as an error CQE (result <
    // 0), NOT a syscall error -- the SQE was still consumed. v1.0 dispatches the
    // no-payload opcodes (NOP / FSYNC); the payload opcodes (READ/WRITE/GETATTR/
    // ...) land with Loom-6's registered-buffer surface and post -ENOSYS until
    // then (docs/LOOM.md 10).
    SYS_LOOM_ENTER   = 68,   // arg: loom_fd (x0), to_submit (x1), min_complete (x2), flags (x3)

    // SYS_CHDIR(path_va, path_len) -> 0 / -1  (LS-4)
    //   Set the caller's Territory per-Proc cwd ("dot") to `path`. A relative
    //   path resolves against the current cwd; an absolute path against the
    //   Territory root. The target must resolve, be a directory, and the caller
    //   must hold search (X) permission on it (a perm_enforced Dev). On success
    //   the cwd becomes the cleaned absolute path; a subsequent SYS_OPEN of a
    //   relative path (with the FROM_ROOT sentinel) resolves against it -- POSIX
    //   openat(AT_FDCWD, ...). dot is SHARED by a Proc's threads (per-process
    //   cwd) and INHERITED by children at spawn (an independent snapshot).
    //   Name-based at v1.0 (a cleaned path string; LIFE-SUPPORT.md LS-4): a
    //   handle-based dot Spoor is the v1.x upgrade, landing with symlinks.
    SYS_CHDIR  = 69,   // arg: path_va (x0), path_len (x1)

    // SYS_GETCWD(buf_va, buf_len) -> len / -1  (LS-4)
    //   Copy the caller's cwd (a cleaned absolute path; "/" until the first
    //   chdir) into the user buffer, NUL-terminated. Returns the path length
    //   (excluding the NUL), or -1 if buf_len is too small for path + NUL.
    SYS_GETCWD = 70,   // arg: buf_va (x0), buf_len (x1)

    // SYS_FD2PATH(fd, buf_va, buf_len) -> len / -1  (#66; the Plan 9 fd2path(2))
    //   Copy the namespace name the fd was reached by (the cleaned path it was
    //   walked/opened along -- e.g. "/bin/joey", "/srv/stratum") into the user
    //   buffer, NUL-terminated. Returns the path length (excluding the NUL), or
    //   -1 if `fd` is not a held KOBJ_SPOOR handle or buf_len is too small for
    //   path + NUL. A fd with NO known name (a nameless attach root, or a walk
    //   from a nameless fd) returns 0 (an empty result -- "unknown"); a real
    //   path always begins with '/', so len == 0 unambiguously means unknown.
    //   No access RIGHT is required (the name is of something the caller already
    //   holds -- or, for an inherited fd, something the spawner walked). The name
    //   is best-effort introspection metadata, NEVER load-bearing (ARCHITECTURE.md
    //   I-33): it may be unknown (empty) OR STALE -- it is the path the Spoor was
    //   reached by, not a live lookup, so a later rename / unmount of a component
    //   can leave it naming a different object. Do NOT use it as a re-open key.
    SYS_FD2PATH = 71,  // arg: fd (x0), buf_va (x1), buf_len (x2)

    // LS-K identity reads (ARCH §22.6). Each returns the calling Proc's field;
    // no args, no memory write, no capability. The field values are < 2^32, so
    // the s64 return is always non-negative (never aliases an error).
    SYS_GETPID = 72,   // -> pid (the per-Proc pid, always > 0)
    SYS_GETUID = 73,   // -> principal_id (the durable user; A-1a)
    SYS_GETGID = 74,   // -> primary_gid (the durable primary group; A-1a)

    // SYS_CLOCK_GETTIME(clk_id, timespec_va) -> 0 / -EINVAL / -EFAULT  (LS-K)
    //   Fill a struct t_timespec at timespec_va for clk_id:
    //     T_CLOCK_REALTIME  (0): wall-clock ns since the Unix epoch
    //     T_CLOCK_MONOTONIC (1): ns since boot (CNTVCT; never goes backward)
    //   Returns 0 on success, -T_E_INVAL on an unknown clk_id, -T_E_FAULT on a
    //   bad timespec_va. The clk_id is validated FIRST, so a bad id never reads
    //   the buffer. See ARCH §22.6.
    SYS_CLOCK_GETTIME = 75,  // arg: clk_id (x0), timespec_va (x1)

    // virtio-PCI transport (pci-1c; docs/VIRTIO-PCI-DESIGN.md). The userspace
    // half of the KObj_PCI mechanism: a CAP_HW_CREATE driver claims a PCI
    // function, maps its BARs, and reads its resolved topology. KObj_PCI is
    // non-transferable (I-5) -- the claimer is always the driver.

    // SYS_PCI_CLAIM(virtio_device_id | nth<<32) -> handle / -1  (pci-1c; G-7c)
    //   Claim the nth (0-based, enumeration-order) VirtIO-PCI function
    //   matching the low-32 virtio device id (1 = net, 4 = rng, 18 = input,
    //   ...). nth rides the HIGH 32 bits of the one arg: a bare id (every
    //   pre-G-7c caller; typed-u64 wrappers zero the high word) selects
    //   nth 0 = the historical first match, byte-identical. nth 1+ reaches a
    //   second same-id function (G-7c: virtio-input keyboard + tablet). The
    //   device table is boot-built + immutable, so (id, nth) -> (bus,dev,fn)
    //   is stable -- the I-34 allowance gate resolves the SAME function the
    //   claim picks. The kernel assigns + enables the function's memory BARs,
    //   walks the VIRTIO_PCI_CAP_* list into the region map, and resolves the
    //   INTx GIC INTID. On success mints a KOBJ_PCI handle with FIXED rights
    //   R|W|MAP (never TRANSFER -- I-5): a device owner always needs read +
    //   write + map, and the handle cannot be passed, so there is no
    //   partial-rights use case. Requires CAP_HW_CREATE (like
    //   SYS_MMIO_CREATE). Returns -T_E_ACCES on: cap-missing / a function
    //   outside a narrowed allowance / a revoke at the commit; -T_E_MFILE on a
    //   full handle table; -T_E_INVAL for an id past 16 bits; -T_E_NODEV for
    //   no such function (an over-large nth included); -T_E_BUSY for a claimed
    //   one; -T_E_NOSPC for a full claim table or a used-up BAR window; -T_E_IO
    //   for a function that fails its setup; -T_E_NOMEM for OOM.
    SYS_PCI_CLAIM = 76,    // arg: virtio_device_id | nth<<32 (x0)

    // SYS_PCI_MAP_BAR(handle, vaddr, bar_index, prot) -> 0 / -T_E_NOMEM / -1  (pci-1c)
    //   Install a user-VA mapping at `vaddr` for BAR `bar_index` of a KOBJ_PCI
    //   handle. `prot` is bounded by the handle rights (R|W|MAP); EXEC is
    //   rejected (device memory is not executable) and W-without-R is rejected
    //   (AArch64 has no W-only AP encoding). The mapping spans the full decoded
    //   BAR size; the driver indexes the VIRTIO_PCI_CAP_* regions within it by
    //   the offsets SYS_PCI_INFO reports. Requires RIGHT_MAP + CAP_HW_CREATE.
    //   Returns -1 on: bad handle / wrong kind / missing RIGHT_MAP / out-of-range
    //   or absent BAR / prot exceeds rights / EXEC / prot == 0 / W-without-R /
    //   OOM / VMA overlap; -T_E_NOMEM when a page table is refused (ARCH 6.5).
    SYS_PCI_MAP_BAR = 77,  // arg: handle (x0), vaddr (x1), bar_index (x2), prot (x3)

    // SYS_PCI_INFO(handle, info_va) -> 0 / -1  (pci-1c)
    //   Copy a struct t_pci_info (the resolved BAR + VIRTIO_PCI_CAP_* region map
    //   + the swizzled INTID + bdf) for a KOBJ_PCI handle into the user buffer
    //   at info_va. Requires RIGHT_READ (the fixed claim always has it). Returns
    //   -1 on: bad handle / wrong kind / missing RIGHT_READ / bad info_va.
    SYS_PCI_INFO = 78,     // arg: handle (x0), info_va (x1)

    // SYS_CLOCK_SETTIME(clk_id, timespec_va) -> 0 / -EINVAL / -EFAULT / -EACCES
    //   (net-7a; NET-DESIGN section 10). Step CLOCK_REALTIME to the wall time at
    //   timespec_va. clk_id MUST be T_CLOCK_REALTIME -- MONOTONIC is non-settable
    //   (-T_E_INVAL), the Linux/POSIX rule. Re-anchors the single wall-clock
    //   offset (g_wallclock_offset_ns) at runtime; MONOTONIC is untouched. Gated
    //   on CAP_HOSTOWNER (the fs/clock-admin authority; -T_E_ACCES otherwise) --
    //   a clock step is system-global, so it is the host owner's, never an
    //   identity's. Validates clk_id + the cap BEFORE reading the buffer; a bad
    //   timespec_va -> -T_E_FAULT, a tv_nsec outside [0,1e9) or tv_sec < 0 ->
    //   -T_E_INVAL. The SNTP client (net-7a) is the consumer. See ARCH section
    //   22.6 + the audit-trigger row.
    SYS_CLOCK_SETTIME = 79,  // arg: clk_id (x0), timespec_va (x1)

    // SYS_FD_DEVCLASS(fd) -> the Dev class char / -T_E_BADF  (H-1;
    //   docs/SYS-FD-DEVCLASS-SPEC.md is the binding spec). Read-only fd
    //   introspection: returns the `struct Dev.dc` character (a positive byte)
    //   of the Dev backing `fd`, so userspace can tell the console from a pipe
    //   (the isatty gap the coreutils --color=auto + the Beacon emission gate
    //   both need, BEACON.md 12.4). rights == 0 (any KOBJ_SPOOR handle -- the
    //   SYS_FD2PATH posture); no capability; no memory write; confers nothing
    //   (the class char is not a handle -- I-5/I-22 unaffected). The dc is the
    //   KERNEL's own Dev field cached on the Spoor at spoor_alloc -- never a
    //   server-supplied stat/qid bit, so it is unforgeable by a 9P server.
    //   One normalization (bound at H-1): a /dev/cons fd walked through the
    //   devdev directory reports 'c' (the console), same as a SYS_CONSOLE_OPEN
    //   fd -- so is-a-terminal is exactly (dc == 'c'). Every other devdev leaf
    //   reports devdev's own 'd'. Non-Spoor fd kinds: -T_E_BADF (every v1.0 fd
    //   is a Spoor).
    SYS_FD_DEVCLASS = 80,  // arg: fd (x0)

    // SYS_WEFT_SHARE(ring_va, ring_size) -> share_id / -1  (Weft-6a-2;
    //   NET-THROUGHPUT.md section 6). The netd side of the per-flow zero-copy
    //   ring: register an ANON Burrow (mapped at ring_va in the caller's AS,
    //   whole-ring, RW / no-exec) as a flow ring. Takes the I-30 registration
    //   pin (burrow_ref) + mints a kernel-scoped share_id (never 0) the kernel
    //   echoes in Rweft and claims at SYS_WEFT_MAP. The share_id is inert in any
    //   other hand: it maps a ring only when it comes back in the Rweft of a
    //   session this Proc serves, or that relays it (SYS_WEFT_MAP). Needs CAP_HW_CREATE, because the registry is
    //   small and global. -1 on: NULL Proc / no CAP_HW_CREATE /
    //   ring_va not an ANON-Burrow VMA start / ring_size != the Burrow size /
    //   a mapping that is not the whole region, or that the caller may not write
    //   (so no executable one) / a full registry. A block offered here is shared by
    //   no fork from then on, sealed or not.
    SYS_WEFT_SHARE = 81,   // arg: ring_va (x0), ring_size (x1)

    // SYS_WEFT_MAP(data_fd, hint_va) -> ring_va / -1  (Weft-6a-2;
    //   NET-THROUGHPUT.md section 6). The guest side: lazily map a /net data
    //   fd's per-flow ring into the caller. Resolves data_fd -> (client, fid F)
    //   via dev9p_client_fid, issues Tweft(F) -> Rweft(share_id) on the first
    //   zero-copy use, claims the share_id (consume-once, and only if the Proc
    //   that serves the session made the share or, as the seat's compositor,
    //   passes on the seat service's), burrow_share_into's
    //   the ring, and records the binding in the data Spoor's dev9p_priv.
    //   Idempotent (a second call returns the same ring_va without a second
    //   Tweft, and -1 to a caller that has the mapping no more, or whose address
    //   space never had it). The mapping ends with the last close of the file, when the
    //   Proc that mapped it makes that close, and else with its space. hint_va is reserved (v1.0 ignores it; the kernel picks the VA in
    //   the burrow-attach window). -1 on: bad fd / not a dev9p file / Tweft
    //   failure (e.g. a server with no Tweft handler) / a bad share_id / a share
    //   that is not the server's to offer; -T_E_NOMEM when the caller has no room: its
    //   account or the pool refuses the claim or a page table, what others share in would
    //   pass its page budget, it has no VMA or no addresses left, or the kernel has no
    //   memory for its record of the mapping. The share is used up then. Every leaf is in
    //   when the call returns, so no touch needs memory (ARCH 6.5).
    //   The mapping can be written; no right is asked for, except of a confined Proc:
    //   -T_E_ACCES without the write right.
    SYS_WEFT_MAP = 82,     // arg: data_fd (x0), hint_va (x1)

    // Overcommit / I-32 (ARCH section 6.5 "The overcommit model"). A DEDICATED
    // lazy-attach syscall (user-voted 2026-06-23 over a flags-on-SYS_BURROW_ATTACH
    // arg, for blast-radius discipline -- the eager SYS_BURROW_ATTACH = 37 stays a
    // 1-arg syscall, byte-identical; the Plan 9 small-syscall idiom).
    //
    // SYS_BURROW_ATTACH_LAZY(length) -> vaddr / -1. The demand-ZERO twin of
    //   SYS_BURROW_ATTACH: reserves a VA + VMA + a sparse BURROW_TYPE_ANON_LAZY
    //   Burrow in the burrow-attach window but commits NO physical pages. Each page
    //   faults in zero-filled (RW/XN, W^X-clean) on first touch, and the I-32
    //   page_count is charged THERE (per page) -- the whole point is a free
    //   reservation, so page_count tracks true RSS. The VMA-count axis (PROC_VMA_MAX)
    //   IS charged at attach, so a free reservation cannot exhaust the vma slab.
    //   -1 on: length == 0 / length > BURROW_RESERVE_MAX (the window: B-1a') /
    //   no free gap / OOM. Same page-rounding as SYS_BURROW_ATTACH.
    SYS_BURROW_ATTACH_LAZY = 83,  // arg: length (x0)

    // SYS_BURROW_DECOMMIT(vaddr, length) -> 0 / -1. The madvise(MADV_DONTNEED)
    //   analog: release the resident pages backing [vaddr, vaddr+length) of a
    //   BURROW_TYPE_ANON_LAZY mapping WITHOUT removing the VMA. Clears each PTE
    //   (+ TLBI before the page frees to the buddy), frees the page, NULLs the sparse
    //   slot, and uncharges page_count. The VMA + reservation stay; a later touch
    //   re-faults a fresh zero page. Idempotent on never-faulted pages. Confined to
    //   the burrow-attach window (like SYS_BURROW_DETACH); the range may span the
    //   pieces a protect cut (B-1a'), but every mapping in it must be a plain
    //   ANON_LAZY one and there may be no hole -- else -1 with nothing changed.
    //   The pagemap's nodes emptied by the release are freed and uncharged with
    //   the pages. Backs the Go runtime's sysUnused (the GC shrinks RSS). -1 on a
    //   bad range / wrong VMA type / a hole.
    SYS_BURROW_DECOMMIT = 84,     // arg: vaddr (x0), length (x1)

    // Positioned byte I/O (#37; the go-build clean+perf mission P2.1). The Dev
    // vtable read/write have ALWAYS taken an explicit byte offset (the Plan 9
    // shape) -- the per-Spoor cursor is syscall-layer sugar -- so pread/pwrite
    // are the same lookup + rights + O_PATH gates as SYS_READ/SYS_WRITE with the
    // caller's offset passed through and the cursor NEVER read or advanced.
    // That absence is the whole point: concurrent positioned ops on one fd share
    // NO mutable state (POSIX pread(2); Go io.ReaderAt's documented parallel-use
    // contract) -- a property no Seek+Read emulation can provide.
    //
    // SYS_PREAD(fd, buf, len, off) -> bytes read (0 = EOF) / -1 / -errno
    //   x0 = fd   (hidx_t; KOBJ_SPOOR with RIGHT_READ; CWALKONLY/O_PATH
    //              rejected, as SYS_READ.)
    //   x1 = buf  (user VA; staged like SYS_READ: a buffer that fails
    //              validation or faults in the copy is -T_E_FAULT.)
    //   x2 = len  (as SYS_READ: whole from a stored file, else maybe short.)
    //   x3 = off  (s64 absolute byte offset. off < 0 -> -T_E_INVAL; off + len
    //              past INT64_MAX -> -T_E_INVAL. Requires dev->seekable (the
    //              SYS_LSEEK gate) -- positioned I/O on a pipe/cons/srv stream
    //              fails up front with the flat -1 (the POSIX ESPIPE shape),
    //              never silently acts as a cursor read.)
    //   Returns like SYS_READ: bytes read, 0 at EOF, -1 sentinel, or the
    //   Dev's -errno passthrough (#3). The Spoor cursor is untouched on
    //   every path, success or failure.
    SYS_PREAD  = 85,   // arg: fd (x0), buf (x1), len (x2), off (x3)

    // SYS_PWRITE(fd, buf, len, off) -> bytes written / -1 / -errno
    //   The write twin: RIGHT_WRITE + the same off >= 0 / overflow /
    //   dev->seekable gates; cursor untouched. The kernel still has no append
    //   MODE of its own: SYS_PWRITE writes exactly at `off`. O_APPEND is
    //   DELEGATED to the FS -- SYS_WALK_OPEN_OAPPEND rides to the 9P Tlopen and
    //   Stratum positions each write at EOF server-side (the git chunk,
    //   VIVARIUM.md 6.27). For an append fd the kernel cursor is advisory: the
    //   server ignores the client offset, so a raw phenotype binary (git) gets
    //   correct appends without the kernel or a libc emulating them. (Pouch
    //   ports pass the same bit from openat()'s O_APPEND translation; before
    //   that existed they emulated O_APPEND with one seek at open, so a write
    //   after a seek landed mid-file.)
    SYS_PWRITE = 86,   // arg: fd (x0), buf (x1), len (x2), off (x3)

    // SYS_YIELD() -> 0 (#33)
    //   Voluntary yield: if another non-idle thread is queued runnable on the
    //   calling CPU, requeue the caller at the back of its band's rotation and
    //   dispatch the queued work (the sched_alpha.tla StartSwitch kind="yield"
    //   transition -- the same one tick preemption drives). If the only local
    //   tree occupant is the CPU's pinned idle, return WITHOUT switching (a
    //   dispatch would bounce through the idle thread and back: two context
    //   switches for nothing). The peek is advisory (lock-free head loads);
    //   yield is a hint, never a fairness guarantee -- the POSIX
    //   sched_yield(2) shape. No arguments; always returns 0. Consumers: the
    //   Go runtime's osyield (spin-loop backoff), musl sched_yield via the
    //   pouch seam, libt/libthyla-rs t_yield.
    SYS_YIELD = 87,    // no args

    // SYS_STAT(path_va, path_len, stat_va) -> 0 / -1 / -errno (POUNCE;
    // docs/POUNCE-DESIGN.md section 7)
    //   Path-stat in ONE syscall: resolve `path` through the caller's
    //   Territory (absolute from root_spoor; relative joined with the LS-4
    //   cwd, exactly like SYS_OPEN's FROM_ROOT arm) and fill the 88-byte
    //   struct t_stat at stat_va with the LEAF's metadata. The X-search is
    //   identical to the O_PATH walk-open + SYS_FSTAT + close emulation it
    //   replaces (POSIX stat authority = the path X-search only; the leaf's
    //   own R/W bits are irrelevant) -- but on a walk_attrs-capable Dev
    //   (dev9p/devramfs) the resolution is the stalk POUNCE walk-QUERY: the
    //   attrs arrive fused with the walk and NO handle, Spoor, or server fid
    //   is ever created. os.Stat = 1 RPC (was 13). A final symlink is
    //   followed (DISTRO D-1); SYS_LSTAT (136) is the no-follow twin.
    //   x0 = path_va  (user VA; NUL-free; '/'-separated multi-component)
    //   x1 = path_len (1 .. SYS_OPEN_PATH_MAX bytes)
    //   x2 = stat_va  (user VA of an 88-byte struct t_stat; copy-out)
    //   Returns 0 on success; -errno from resolution (-T_E_NOENT walk-miss,
    //   -T_E_ACCES X-denial -- the fail-ordering invariant guarantees an
    //   X-denial at component k masks everything past k, so a caller cannot
    //   existence-probe under a forbidden directory); the bare -1 on
    //   argument-validation / copy-out faults (the SYS_FSTAT shape).
    SYS_STAT = 88,     // arg: path_va (x0), path_len (x1), stat_va (x2)

    // =========================================================================
    // PTY-1a (PTY-DESIGN.md section 4; the 2026-07-17 signed-off PTY ABI):
    // POSIX sessions + process groups. sid/pgid live on struct Proc
    // (rfork-inherited: a child joins its parent's session + group; a
    // parentless Proc defaults to its own). These four are the membership
    // surface; the controlling-terminal + tty-signal syscalls (93-97) land
    // with the pts registry (PTY-1c/1d).
    //
    // Errno note: POSIX-EPERM contours return -T_E_ACCES (13) -- -T_E_PERM
    // (= -1) would alias the bare error sentinel (the errno.h warning). The
    // pouch boundary-line (PTY-3) re-maps ACCES -> EPERM at the libc surface
    // for these calls. -T_E_SRCH (3) = no such process.
    // =========================================================================

    // SYS_SETSID() -> new sid (> 0) / -T_E_ACCES / -1 (POSIX setsid(2)).
    //   The caller becomes the leader of a NEW session and a NEW process
    //   group (sid = pgid = pid) with NO controlling terminal. Fails
    //   -T_E_ACCES if the caller is already a process-group leader, or if another
    //   process is in the group that has the caller's number.
    SYS_SETSID = 89,   // no args

    // SYS_SETPGID(pid, pgid) -> 0 / -T_E_SRCH / -T_E_ACCES / -T_E_INVAL
    //   (POSIX setpgid(2)). pid 0 = the caller; pgid 0 = the target's own
    //   pid (mint a new group). The target must be the caller or a LIVE
    //   direct child (-T_E_SRCH otherwise, ZOMBIE included), must share the
    //   caller's session, and must not be a session leader (-T_E_ACCES).
    //   pgid must equal the target's pid (minting) or name an existing
    //   group in the caller's session (-T_E_ACCES). pgid < 0 -> -T_E_INVAL.
    //   The POSIX "child already exec'd -> EACCES" rule has no analog
    //   (spawn is a fused fork+exec).
    SYS_SETPGID = 90,  // arg: pid (x0), pgid (x1)

    // SYS_GETPGID(pid) -> pgid / -T_E_SRCH (POSIX getpgid(2)).
    //   pid 0 = the caller. Read-only, no privilege gate; a ZOMBIE target
    //   answers (a corpse still has a pgid -- waitpid(-pgid) matches by it).
    SYS_GETPGID = 91,  // arg: pid (x0)

    // SYS_GETSID(pid) -> sid / -T_E_SRCH (POSIX getsid(2)). Same contours
    //   as SYS_GETPGID.
    SYS_GETSID = 92,   // arg: pid (x0)

    // =========================================================================
    // PTY-1c (PTY-DESIGN.md section 3): the pts registry. The server-mediated
    // (connection, qid) -> pts correlation that makes the PTY signal seam
    // realizable -- ptyfs registers each pty pair's master mint and slave
    // serves; the kernel later resolves a slave fd to its pts without a server
    // round-trip (grant-is-the-share). The registered SERVER (ptyfs) is the
    // only legal caller: op MINT requires a server-endpoint conn fd + the
    // MAY_POST_SERVICE service tier; SLAVE/FREE additionally require the
    // caller to be the pts's MINTING server. See <thylacine/pts.h>.
    // =========================================================================

    // SYS_PTY_REGISTER(op, ...) -> per-op result / -T_E_* (below).
    //   op PTY_REG_MINT  (x1 = conn fd, x2 = master qid, x3 = 0):
    //     record the master-side (connection, qid) + mint the gen-stamped
    //     pts -> pts_id (> 0). The conn fd must be a SERVER-endpoint devsrv
    //     connection Spoor (the accept product; a CSRVCLIENT endpoint or any
    //     other fd kind -> -T_E_INVAL); the caller must carry
    //     PROC_FLAG_MAY_POST_SERVICE (-T_E_ACCES). -T_E_EXIST if (conn, qid)
    //     is already bound; -T_E_AGAIN if the registry is full.
    //   op PTY_REG_SLAVE (x1 = conn fd, x2 = slave qid, x3 = pts_id):
    //     bind the slave-side (connection, qid) to the pts. Idempotent for
    //     an identical re-bind. -T_E_ACCES unless the caller is the minting
    //     server; -T_E_INVAL for a stale/malformed pts_id (the gen guard);
    //     -T_E_EXIST if (conn, qid) is bound to a different pts; -T_E_NOMEM
    //     if the entry's binding rows are full.
    //   op PTY_REG_FREE  (x1 = pts_id, x2 = 0, x3 = 0):
    //     drop the pts: unbind everything, bump the slot generation (stale
    //     ids fail closed from here on). Gates as SLAVE.
    //   qid 0 is rejected everywhere (the dev9p attach-root qid is reserved).
    SYS_PTY_REGISTER = 93,   // arg: op (x0), per-op x1..x3

    // =========================================================================
    // PTY-1d (PTY-DESIGN.md section 3): the tty signal seam + the kernel
    // controlling-terminal syscalls. The seam property (I-22): the server can
    // NEVER name a process group -- SYS_TTY_SIGNAL reports a signal-class
    // event on a pts the caller MINTED, and the KERNEL routes pts -> its
    // controlling session -> that session's fg_pgid. tcsetpgrp/tcgetpgrp +
    // acquisition are kernel syscalls keyed on the pts resolved from the
    // caller's own fd (round-1 F1/F2 -- never server-served ctl writes).
    // EPERM contours answer -T_E_ACCES (the errno.h -1-alias rule).
    // A read of the controlling terminal from outside its foreground group posts
    // tty:ttin to the reader's group (default: it stops, and the read goes on when it is
    // continued in front) or answers -T_E_IO where nothing would stop it (section 4.2).
    // =========================================================================

    // SYS_TTY_SIGNAL(pts_id, class) -> posted count (>= 0) / -T_E_ACCES (not
    //   the minting server) / -T_E_INVAL (stale id -- the gen guard -- or bad
    //   class). 0 = the pts has no controlling session (routes nowhere).
    //   TTY_SIG_HUP reaches the foreground group AND the controlling process
    //   (the session leader) when the leader is not in the foreground group
    //   -- the two POSIX carrier-loss targets. TTY_SIG_TSTP (live since
    //   PTY-1f) is the job-control suspend: per fg-group member, a CAUGHT
    //   susp (handler / self-managing / all-threads-masked) delivers the
    //   tty:susp note only; an uncaught one on a non-orphaned group takes
    //   the default STOP (job_stop_req -- the second stop owner beside the
    //   debugger's, parked at the same EL0-return checkpoint; the parent's
    //   WAIT_UNTRACED wait reports it); an uncaught one on an ORPHANED
    //   group is discarded (POSIX -- nobody could resume it).
    SYS_TTY_SIGNAL = 94,   // arg: pts_id (x0), class (x1)

    // SYS_TTY_ACQUIRE(slave_fd) -> 0 / -T_E_ACCES / -T_E_INVAL / -T_E_NOENT.
    //   The POSIX controlling-terminal dance: a session leader with no
    //   controlling terminal acquires the pts behind its SLAVE fd (binds
    //   session <-> pts, seats fg_pgid = the leader's pgid). A pts already
    //   controlled by another session is never stolen (-T_E_ACCES); re-
    //   acquiring one's own answers 0 (the second open inherits). A MASTER-
    //   side fd answers -T_E_INVAL. O_NOCTTY lives in the Pouch boundary-
    //   line (PTY-3): acquisition here is always explicit. ACQUIRE, SET_FG and
    //   CONT answer -T_E_ACCES in a confined Proc (BROWSER-IPC-DESIGN 10.2).
    SYS_TTY_ACQUIRE = 95,  // arg: slave fd (x0)

    // SYS_TTY_SET_FG(fd, pgid) -> 0 / -T_E_ACCES / -T_E_INVAL / -T_E_NOENT
    //   (POSIX tcsetpgrp). The caller must be in the pts's controlling
    //   session, and pgid must name a group with an ALIVE member in that
    //   session. With a group in x1's high half (TTY_SET_FG_IF) it is seated
    //   only while that one has the terminal, else -T_E_BUSY with nothing
    //   changed (docs/PTY-DESIGN.md 4.3).
    SYS_TTY_SET_FG = 96,   // arg: fd (x0), pgid | expected << 32 (x1)

    // SYS_TTY_GET_FG(fd) -> fg_pgid (0 = none seated) / -T_E_ACCES /
    //   -T_E_INVAL / -T_E_NOENT (POSIX tcgetpgrp). A MASTER-side fd reads
    //   unconditionally (the terminal emulator owns the terminal); a SLAVE-
    //   side fd requires the caller in the controlling session.
    SYS_TTY_GET_FG = 97,   // arg: fd (x0)

    // SYS_TTY_CONT(fd, pgid) -> visited-member count / -T_E_ACCES /
    //   -T_E_INVAL / -T_E_NOENT (PTY-1f; user-signed-off 2026-07-17 as the
    //   one number beyond the 89-97 pin). The shell's `fg`/`bg` resume --
    //   the ONE named path by which a session member resumes a job-stopped
    //   group in its session (tty:cont stays kernel-synthetic-only on the
    //   POST axis, so no SYS_POSTNOTE reaches it -- the I-39 F4 gate; and
    //   ordinary kill covers only one's OWN group). Gated exactly like
    //   SYS_TTY_SET_FG: `fd` a binding of the caller's controlling terminal
    //   + `pgid` a group with an ALIVE member in that session. Per member:
    //   the tty:cont note (catchable-informational) + the job-stop clear +
    //   the parked-thread wake + the parent's WAIT_CONTINUED report. Clears
    //   ONLY the job owner -- a debugger-stopped member re-parks (the
    //   per-owner separation, pty_stop.tla StopCompatI39). The target group
    //   need not be the foreground group (bg) nor stopped (POSIX SIGCONT).
    SYS_TTY_CONT = 98,     // arg: fd (x0), pgid (x1)

    // SYS_DMA_CREATE_WEAVE(size, rights) -> hidx / < 0  (G-2; TAPESTRY.md
    //   §18.1 + §18.12 R2-F1; the ABI addition user-signed-off 2026-07-19).
    //   Identical contract to SYS_DMA_CREATE -- CAP_HW_CREATE + the I-34
    //   allowance HW_RES_DMA gate + kernel-chosen PA -- with TWO differences:
    //   the size envelope is KOBJ_DMA_WEAVE_MAX_SIZE (64 MiB; framebuffer-
    //   class, vs the general 1 MiB), and the minted KObj_DMA carries the
    //   KERNEL-MINTED create-immutable `weave` bit that admits its Burrow
    //   into the cross-Proc share gate (burrow_share_into + SYS_WEFT_SHARE).
    //   A DELIBERATELY SEPARATE NUMBER, not a flags arg on SYS_DMA_CREATE:
    //   existing two-arg callers (stratumd's pouch seam, every virtio driver)
    //   leave x2 as garbage, and a garbage-read flags word could accidentally
    //   set the share-admissibility bit -- the exact #112 missed-caller class,
    //   eliminated structurally by the fresh number. The weave subtype is how
    //   a device-command DMA region (virtqueue / descriptor table, allocated
    //   via plain SYS_DMA_CREATE) stays as structurally unshareable as MMIO:
    //   admissibility is minted at allocation by the KERNEL, never asserted
    //   by the creator afterward. A weave conveys no hardware authority --
    //   pinned Normal-WB RAM, and one that is shared the device only DMA-reads
    //   (pixels): its owner shares none that it has the device write.
    SYS_DMA_CREATE_WEAVE = 99,   // arg: size (x0), rights (x1)

    // SYS_WEFT_UNSHARE(share_id) -> 0 / -1  (G-2; TAPESTRY.md §18.11 F3 +
    //   §18.12 R2-F5; closes the #289 seam). Disarm ONE of the caller's own
    //   un-claimed shares: removes the registry entry + drops the I-30
    //   registration pin, so a subsequent claim of this id FAILS CLOSED --
    //   the kernel half of the retire/reweave NoStaleMap guard (the
    //   tapestry_present.tla Map-guard realization: registry-removal-before-
    //   free + the claim's live-registry lookup). Returns -1 when no live
    //   entry matches (already claimed -- the client holds a legitimate
    //   mapping and retire proceeds by quiesce -- or already GC'd / forged /
    //   another owner's; indistinguishable, deliberately). CAP_HW_CREATE-
    //   gated like SYS_WEFT_SHARE; the owner check is the real authority.
    //   Consumers: tapestryd's surface retire (a weave share must not linger
    //   claimable past RETIRING), netd's GC of a minted-but-never-claimed
    //   flow id (#289 -- a client that died between Tweft and claim).
    SYS_WEFT_UNSHARE = 100,      // arg: share_id (x0)

    // ===================================================================
    // I-42 -- the JIT capability (CL-7k; docs/JIT-ON-WX-DESIGN.md,
    // LLVM-DESIGN.md section 8). The ONLY path by which bytes a Proc wrote
    // become bytes it can execute.
    // ===================================================================

    // SYS_JIT_CREATE(length, out_va) -> 0 / -errno. CAP_JIT-gated.
    //   Reserve a CODE Burrow of `length` bytes (rounded up to whole pages)
    //   and install BOTH of its aliases in the caller's own address space:
    //   a WRITER alias mapped RW and an EXEC alias mapped RX, each a separate
    //   VMA over the same physical pages. Writes {writer_va, exec_va} as a
    //   `struct t_jit_region` to out_va.
    //
    //   The region is a RESERVATION, like SYS_BURROW_ATTACH_LAZY's memory:
    //   create allocates and charges no page. Each page is committed, zeroed,
    //   I-cache-invalidated and charged to the I-32 page budget ONCE, by the
    //   first touch through either alias. A touch over the budget terminates
    //   the Proc at the touch (I-32's clean failure); it never surfaces as an
    //   errno here, so a JIT cannot learn its budget from create.
    //
    //   ONE syscall installs BOTH aliases, deliberately. Splitting create from
    //   map would admit a state in which an RX alias exists with no writer (or
    //   a writer with no RX), and would put the rollback for a half-installed
    //   pair on the caller. Here the pair is installed under a single
    //   as->lock hold and either both aliases exist or neither does -- on a
    //   W^X boundary that atomicity is worth more than the flexibility. It is
    //   also exactly the shape the scripture specifies for the userspace
    //   layer: "create -> (writer_ptr, exec_ptr)".
    //
    //   The two aliases are INDEPENDENT VMAs at unrelated VAs. No PTE is ever
    //   W AND X: the writer alias is RW (UXN set, never executable) and the
    //   exec alias is RX (AP_RO, never writable). I-12 holds at page
    //   granularity exactly as for any other mapping -- the code Burrow does
    //   not relax the W^X check, it just holds two views that each satisfy it.
    //
    //   Emitted bytes are NOT fetchable until SYS_ICACHE_SYNC has run over
    //   them (below). Freshly-created pages are zero, which decodes as the
    //   permanently-undefined AArch64 UDF #0 -- so executing an un-emitted
    //   page traps rather than running residue.
    //
    //   Errors: -EACCES (no CAP_JIT), -EINVAL (length 0 or > JIT_REGION_MAX),
    //   -ENOMEM (the VMA cap, no VA gap, or the allocator), -EAGAIN (the
    //   kernel CSPRNG is not yet seeded, so no address can be drawn: B-2b
    //   places each alias at an independent random address), -EFAULT (out_va
    //   not writable by the caller).
    //
    //   The denial is -T_E_ACCES (13), NOT -T_E_PERM: errno.h forbids a
    //   handler returning -T_E_PERM because its value (1) collides with the
    //   kernel's flat -1 generic-failure sentinel, so userspace decodes it as
    //   "unspecified failure" and a caller could never tell "you lack CAP_JIT"
    //   from "something broke". Same choice SYS_CLOCK_SETTIME's cap gate makes.
    SYS_JIT_CREATE = 101,   // arg: length (x0), out_va (x1)

    // SYS_JIT_DESTROY(writer_va) -> 0 / -errno.
    //   Tear down BOTH aliases of the code region whose WRITER alias starts at
    //   writer_va, free the pages it committed and refund their charge.
    //   Identified by the writer VA alone: the kernel remembers the pairing,
    //   so a caller cannot destroy half a region or pass two VAs that name
    //   different regions. A SEALED region (SYS_JIT_CREATE_SEALED) has no
    //   writer, so it is named by the base of its one execute-only alias.
    //
    //   NOT CAP_JIT-gated. Destroying your own mapping is not an exercise of
    //   the emission authority, and gating it would mean a Proc whose legate
    //   scope expired could no longer free the code it had already created --
    //   turning a capability expiry into a memory leak. Authority to create is
    //   the scarce thing; authority to release is not.
    //
    //   Errors: -EINVAL (writer_va is not the base of a live code region's
    //   writer, or of a sealed region, in this Proc; an exec alias of a
    //   writable region is refused). Idempotent only in the sense that a second call fails
    //   cleanly; it never tears down an unrelated mapping.
    SYS_JIT_DESTROY = 102,  // arg: writer_va (x0)

    // SYS_ICACHE_SYNC(vaddr, length) -> 0 / -errno.
    //   Publish emitted bytes: clean the data cache to the point of
    //   unification and invalidate the instruction cache over the range, so a
    //   subsequent fetch through the EXEC alias sees what was written through
    //   the WRITER alias. This is the `dc cvau` / `dsb ish` / `ic ivau` /
    //   `dsb ish` / `isb` sequence the architecture requires between a data
    //   write and an instruction fetch of the same location -- the same dance
    //   the kernel's own W1.5 alternatives-patcher performs, lifted to a
    //   syscall. When any CPU reports a non-PIPT I-cache, the invalidate is
    //   `ic ialluis` instead: an invalidate by the kernel's alias of the page
    //   is exact only on a PIPT I-cache. Pages of the range not yet committed
    //   are skipped; their commit invalidates them.
    //
    //   The range must lie within ONE of the caller's code-region aliases
    //   (either the writer or the exec alias -- both name the same physical
    //   pages, so either is a valid way to name the range). Confining it to a
    //   code region is what makes this "publish my JIT output" rather than a
    //   general cache-maintenance primitive over arbitrary process memory,
    //   which is the I-42 region-confinement property.
    //
    //   NOT CAP_JIT-gated, and it does not need to be: the range check already
    //   requires the caller to own a code region, which it could only have
    //   obtained by holding CAP_JIT at create. Gating it again would mean a
    //   Proc whose legate expired mid-compile could no longer publish the
    //   region it legitimately owns -- a half-state with no security value.
    //
    //   CROSS-PE CONTRACT (CL-7k-3 audit F2). The `ic ivau` is Inner-Shareable
    //   BROADCAST, so the CACHE half is cross-CPU correct -- every PE's I-cache
    //   drops the stale lines. The trailing `isb`, however, retires prefetched
    //   instructions on the CALLING PE only. A DIFFERENT thread, on a different
    //   CPU, that has previously executed at those exec-alias addresses may
    //   still hold them prefetched, and the architecture permits it to run them.
    //
    //   So: publish makes the bytes FETCHABLE everywhere; a PE other than the
    //   caller must additionally take a context-synchronization event before
    //   branching in. Any syscall or exception return is one, so a thread woken
    //   through the kernel is already covered -- the exposed case is a peer
    //   spin-waiting on a flag in userspace with no intervening trap.
    //
    //   Consumers honor it in userspace. JavaScriptCore installs a compiler
    //   thread's code after an ISB on the JS thread, and the JS thread runs one
    //   wherever it resumes the VM's code (MachineThreads::unparkCurrentThread),
    //   which covers code the collector patched with the world stopped and a
    //   JSLock handed across CPUs. Code published to threads that never
    //   pass such a point (Wasm's BBQ and OMG tiers) needs the event on the
    //   other CPUs as well: SYS_ICACHE_SYNC_SPACE (128) provides it.
    //
    //   Errors: -EINVAL (range empty, wraps, or is not contained in a single
    //   live code-region alias of this Proc).
    SYS_ICACHE_SYNC = 103,  // arg: vaddr (x0), length (x1)

    // SYS_EXECVE(path_va, path_len, argv_data_va, argv_data_len, argc)
    //   -> DOES NOT RETURN on success; -errno on failure (LINEAGE L-2,
    //   docs/LINEAGE.md section 5.2, invariant I-44).
    //
    // Replace the calling Proc's program image in place. This is the first
    // Thylacine syscall that changes a LIVE Proc's address space -- every other
    // path (the whole SYS_SPAWN_* family) creates a fresh child and loads into
    // its empty one.
    //
    //   x0 = path_va        user-VA of the program path (NOT NUL-terminated;
    //                       path_len gives the length). Resolved through `stalk`
    //                       in the CALLER's Territory with OEXEC, exactly as
    //                       SYS_SPAWN does -- so I-28 containment and the
    //                       per-component X-search apply unchanged, and a
    //                       confined Proc can exec only what its namespace names.
    //   x1 = path_len       1..SYS_OPEN_PATH_MAX
    //   x2 = argv_data_va   user-VA of `argc` concatenated NUL-terminated
    //                       strings (the SYS_SPAWN_FULL_ARGV packing). 0 iff
    //                       argv_data_len == 0.
    //   x3 = argv_data_len  bytes including the NULs; <= SYS_SPAWN_ARGV_DATA_MAX.
    //                       The last byte MUST be NUL.
    //   x4 = argc           number of strings; <= SYS_SPAWN_ARGV_MAX. Must be 0
    //                       iff argv_data_len is 0.
    //
    // On SUCCESS there is no return value, because there is no caller left to
    // return to: the trapframe's PC and SP are rewritten to the new image's
    // entry and initial stack and every GPR is zeroed, so the syscall's own eret
    // starts the new program. envp is NOT passed -- the environment is the per-
    // Proc /env device (ARCH section 9.7), which survives exec on its own.
    //
    // On FAILURE the caller's address space is COMPLETELY untouched and the
    // error is a real -errno:
    //   -T_E_NOENT / -T_E_ACCES / -T_E_NOTDIR ...  the path did not resolve
    //   -T_E_NOEXEC   resolved, but not a runnable image
    //   -T_E_LIBBAD   a good program whose interpreter is not a runnable image
    //   -T_E_NOMEM    out of memory building the new image
    //   -T_E_FAULT    a user pointer was unreadable
    //   -T_E_INVAL    an argument was out of bounds
    //
    // A thread that loses the claim to a peer's execve, or finds the Proc dying,
    // does not come back: it dies with the others. The caller's peers die with
    // the old image (ARCH 7.9.1), so no thread count refuses this call.
    SYS_EXECVE = 104,

    // SYS_RFORK(flags, child_sp, child_tls)
    //   -> child pid to the PARENT, 0 to the CHILD, -errno on failure
    //   (LINEAGE L-3b, docs/LINEAGE.md section 5.4, invariant I-44).
    //
    // The first Thylacine syscall that RETURNS TWICE. Both Procs resume at the
    // instruction after this `svc`, on the same saved frame, and x0 is the only
    // thing that distinguishes them -- which is why the child cannot be handed a
    // return value the normal way and why the dispatch treats this like
    // SYS_EXECVE rather than an ordinary handler.
    //
    //   x0 = flags      RFPROC (fork) or RFPROC|RFMEM (vfork). See below.
    //   x1 = child_sp   the child's initial SP_EL0; 0 means INHERIT the caller's.
    //                   Under RFMEM it is MANDATORY and may not equal the
    //                   caller's own: two Procs in one address space sharing a
    //                   stack pointer corrupt each other's frames on the first
    //                   push. Under RFPROC alone 0 is the NORMAL value and what
    //                   fork() means -- the child runs on its own COW copy of the
    //                   parent's stack, at the same VA. Any nonzero value must be
    //                   16-aligned and below UACCESS_USER_VA_TOP. Not validated
    //                   for MAPPEDNESS (the child faults at EL0 if it is wrong --
    //                   the SYS_THREAD_SPAWN contract) nor for OVERLAP with the
    //                   parent's live stack, which is the caller's contract
    //                   exactly as it is for a pthread stack.
    //   x2 = child_tls  the child's TPIDR_EL0; 0 means INHERIT the caller's.
    //                   Inheriting is fork semantics and what a vfork child
    //                   needs -- it runs the parent's C, thread-locals and all,
    //                   until it execs.
    //
    // The child inherits identity, capabilities (minus CAP_ELEVATION_ONLY),
    // phenotype, hardware allowance, environment, session + process group and a
    // CLONE of the Territory -- everything an rfork child has always inherited,
    // because both shapes run one body.
    //
    // The child's HANDLE TABLE is a COPY of the caller's, at the SAME slot
    // indices -- CLONE_VM without CLONE_FILES, which is both posix_spawn's shape
    // and POSIX fork's (LINEAGE L-3c-1). Descriptors a child may not alias --
    // hardware per I-5, a /srv connection Spoor, a Loom ring -- are SKIPPED,
    // leaving a HOLE at that index rather than refusing the fork;
    // handle_table_copy_into's header carries that reasoning.
    //
    // Note this inheritance is the FORK shape's alone. A kernel-entry rfork
    // child (every SYS_SPAWN_*) still gets a fresh empty table, because spawn
    // endows its fds explicitly via fd_list and inheriting on top of that would
    // hand the child the parent's whole table.
    //
    // (Before L-3c-1 this comment called the then-empty table "exactly
    // posix_spawn's shape". It was not: CLONE_VM without CLONE_FILES gives a
    // COPIED table, which is why posix_spawn's file_actions do not disturb the
    // parent. Empty and copied are different shapes.)
    //
    // THE TWO SHAPES (LINEAGE L-5 lifted the RFPROC-alone refusal this paragraph
    // used to record):
    //
    //   RFPROC|RFMEM  vfork. The child SHARES the caller's address space, so the
    //                 caller SUSPENDS until the child execs or dies -- otherwise
    //                 the child would be running on stack the parent has since
    //                 returned from. child_sp is mandatory precisely because the
    //                 stack is shared.
    //   RFPROC        fork. The child gets a COPY-ON-WRITE clone of the caller's
    //                 address space, and both Procs run. Writable anonymous pages
    //                 are shared read-only until either side writes, at which
    //                 point the writer takes a private copy; read-only file-backed
    //                 text is shared outright and never copied at all.
    //
    // Every other Plan 9 flag stays reserved: each shares a different per-Proc
    // structure and each should arrive with its own reasoning.
    //
    //   -T_E_INVAL   flags neither RFPROC nor RFPROC|RFMEM; child_sp misaligned or
    //                out of the user range; or, under RFMEM only, child_sp zero or
    //                equal to the caller's own SP
    //   -T_E_AGAIN   the child could not be created (the I-32 child cap, a
    //                narrowed hardware allowance, or OOM)
    SYS_RFORK = 105,

    // SYS_DMA_CREATE_GPU_BO(size, rights) -> hidx / < 0  (Warp-2; GPU-DESIGN.md
    //   §6.1; the ABI addition signed off via the Warp-0 scripture commit
    //   e29cd096). Byte-for-byte the SYS_DMA_CREATE_WEAVE contract -- the SAME
    //   CAP_HW_CREATE gate + I-34 allowance HW_RES_DMA CreateBegin/CreateCommit
    //   pair -- differing only in the envelope (KOBJ_DMA_GPU_BO_MAX_SIZE) and
    //   the kernel-minted create-immutable `gpu_bo` subtype bit, the SECOND
    //   share-admissible DMA kind (burrow_share_into + SYS_WEFT_SHARE). A
    //   separate number for the same reason the weave got one (the #112
    //   garbage-x2 missed-caller class): existing two-arg mint callers leave
    //   x2 as garbage, and a flags word read from garbage could accidentally
    //   select a share-admissible kind. The GPU BO's safety argument is
    //   DISTINCT from the weave's -- device-WRITTEN, bounded by owner-programmed
    //   GPU translation -- and is recorded on KObj_DMA.gpu_bo.
    SYS_DMA_CREATE_GPU_BO = 106,   // arg: size (x0), rights (x1)
    // SYS_BURROW_FROM_HOSTMEM(pci_handle, shmid, offset, length, cache_policy)
    //   -> mapped VA / -T_E_NOMEM (a page table refused) / -1  (Warp-6 V-2;
    //   GPU-DESIGN.md §6.2.1). Mints a Burrow
    //   over a subrange of a PCI hostmem BAR (host-visible shared memory,
    //   VIRTIO_PCI_CAP_SHARED_MEMORY_CFG / cfg_type=8) owned by the caller's
    //   pci_handle claim, and maps it into the caller's burrow-attach window at
    //   the host-dictated cache attribute (t_cache_policy -> MAIR index). The
    //   returned VA feeds SYS_WEFT_SHARE, delivering the mapping to a client via
    //   the audited share/budget/reaper path. Gated by owning the claim (KOBJ_PCI
    //   is I-5 non-transferable, so holding the handle IS the authority). A
    //   separate number so a garbage x2..x4 from a shorter-arg caller cannot be
    //   misread as a valid subrange (the #112 missed-caller class).
    SYS_BURROW_FROM_HOSTMEM = 107,   // arg: pci_handle(x0) shmid(x1) offset(x2) length(x3) cache_policy(x4)
    // SYS_HOSTMEM_REFCOUNT(va, len) -> handle_count+mapping_count (>=1) / -errno
    //   (Warp-6 V-3b-1c-2b F2; WARP-V3-DESIGN.md 0.11.3). Read-only. Resolves
    //   [va, va+len) to a SINGLE BURROW_TYPE_HOSTMEM VMA the CALLER owns and
    //   returns its TOTAL #847 reference count (handle_count + mapping_count):
    //   EVERY live reference on the host-visible ring backing -- the caller's own
    //   mapping PLUS any weft-shared client's mapping AND its transferred
    //   registration pin. The host-side reclaim (tapestryd's drop of a HOST3D
    //   ring's QEMU subregion + offset) is a userspace op OUTSIDE the kernel's
    //   dual-count, so tapestryd must OBSERVE this count -- after disarming the
    //   weft share -- and reclaim only at count==1 (its own sole map, no client
    //   ref of ANY kind). The SUM, not mapping_count alone, is what excludes a
    //   client that has CLAIMED (holds the transferred pin) but not yet mapped
    //   (audit F1): the claim transfers the pin BEFORE burrow_share_into
    //   bumps mapping_count. image.c's handle_count==1 && mapping_count==0
    //   eviction gate, folded to one value. NOT general introspection: no other
    //   burrow type, no other Proc, no per-kind breakdown, no kernel address (the
    //   KASLR surface stays closed). A garbage/foreign/non-hostmem va ->
    //   -T_E_INVAL, never a plausible count.
    SYS_HOSTMEM_REFCOUNT = 108,   // arg: va (x0), len (x1)

    // SYS_OPEN_CREATE(start_fd, path_va, path_len, omode, perm) -> opened_fd / -errno
    //   The path-based open-or-create -- the create(name, mode, perm) row
    //   ARCH section 11.2 has carried since Phase 0, minted for the #50
    //   path-mutation family (VIVARIUM.md section 6.24; scripture commit
    //   b417b307). Heritage: Plan 9's create(2) is path-based and its kernel
    //   (namec Acreate) composes create-else-open internally; Linux v9fs does
    //   the same as a bounded client loop. Both idioms agree: EXCLUSIVE
    //   create is atomic at the server (Tlcreate); open-if-present is a
    //   bounded retry loop. This syscall is that composition, kernel-side.
    //
    //   x0 = start_fd  (hidx_t KOBJ_SPOOR with RIGHT_READ -- a NAVIGATION
    //                   base, exactly SYS_OPEN's gate, a directory or
    //                   -T_E_NOTDIR whatever the path; the write-side gate is
    //                   the A-2d W|X check on the RESOLVED parent directory,
    //                   identical to the two-step SYS_OPEN(OPATH) +
    //                   SYS_WALK_CREATE envelope -- OR the FROM_ROOT sentinel
    //                   (u64)-1: resolve at the Territory root, and a RELATIVE
    //                   path first joins the LS-4 cwd EXACTLY as SYS_OPEN does.
    //                   That join-parity is the point: SYS_WALK_CREATE's
    //                   identical-looking sentinel resolves at the ROOT with no
    //                   cwd join, which is the silent wrong-directory hazard
    //                   [VIVARIUM.md 6.20 blocker 3] this syscall exists to
    //                   close. Both call sites share one join helper so the
    //                   parity is structural, not copied.)
    //   x1 = path_va   (user-VA of the multi-component path; '/' allowed.)
    //   x2 = path_len  (bytes; 1 .. SYS_OPEN_PATH_MAX; no embedded NUL.)
    //   x3 = omode     (OREAD/OWRITE/ORDWR + optional OTRUNC + optional
    //                   SYS_WALK_OPEN_NOFOLLOW + optional SYS_WALK_OPEN_OEXCL.
    //                   OPATH is REJECTED -- a navigation handle cannot want
    //                   creation. Mask: SYS_OPEN_CREATE_OMODE_VALID.)
    //   x4 = perm      (u32 Plan 9 perm: low 9 mode bits, plus DMDIR to create
    //                   a DIRECTORY -- the mkdir-by-path row, create-only.
    //                   SYS_WALK_CREATE_PERM_VALID; the DMSRV* service-post
    //                   bits are NOT admitted here -- a service post remains
    //                   SYS_WALK_CREATE's fd-based shape, and a path-create
    //                   whose parent resolves to a /srv registry answers
    //                   -T_E_OPNOTSUPP.)
    //
    //   Semantics rows (the leaf is classified LEXICALLY before any RPC; the
    //   split classifies, never resolves -- the parent PREFIX resolves through
    //   stalk with full I-28 containment + symlink expansion + mount-cross):
    //   - trailing-slash, ".", "..", or root leaf -> -T_E_ISDIR (the Linux
    //     open_last_lookups rows: O_CREAT with a non-NORM last component).
    //   - OEXCL or DMDIR: ONE create attempt on the resolved parent --
    //     server-atomic; an existing leaf answers -T_E_EEXIST honestly.
    //   - plain (no OEXCL, no DMDIR): open-first via the full-path stalk
    //     (OTRUNC applies on this leg); -T_E_NOENT -> create on the parent
    //     (OTRUNC stripped -- a fresh file is already empty); a create lost to
    //     an exists-race -> retry the open; bounded at 2 rounds, then the last
    //     real error. Two racing creators converge (the loser opens the
    //     winner's file); racing OTRUNC writers may truncate each other
    //     exactly as on Linux.
    //   - NOFOLLOW composes: a final symlink answers -T_E_LOOP (live or
    //     dangling), never creates through. WITHOUT NOFOLLOW a DANGLING final
    //     symlink answers -T_E_EEXIST after the bounded loop (Linux would
    //     create the TARGET; documented degradation, VIVARIUM.md 6.24).
    //
    //   Returns: opened KOBJ_SPOOR fd (rights_for_omode + RIGHT_TRANSFER; a
    //   DMDIR create returns the dir opened OREAD per the SYS_WALK_CREATE
    //   contract) or -errno: -T_E_INVAL (bad omode/perm, a NUL in the path),
    //   -T_E_FAULT (path_va), -T_E_NAMETOOLONG (the path, or its last
    //   component), -T_E_ISDIR (the leaf rows), -T_E_NOENT (an empty path, or a
    //   parent prefix missing), -T_E_NOTDIR (start_fd or a prefix component not a
    //   dir), -T_E_ACCES
    //   (per-component X / parent W|X denial), -T_E_EEXIST (OEXCL/DMDIR loser,
    //   or the bounded-loop exit), -T_E_LOOP (NOFOLLOW final symlink),
    //   -T_E_OPNOTSUPP (parent Dev cannot create / /srv registry parent),
    //   -T_E_NOMEM (clone/handle-table), server Rlerror passthrough.
    //
    //   Audit-bearing: the #50 path-mutation-family row (AUDIT-TRIGGERS.md).
    SYS_OPEN_CREATE = 109,   // arg: start_fd(x0) path_va(x1) path_len(x2) omode(x3) perm(x4)

    // IM-1 (IMPERIUM-DESIGN.md 11.3; TRUSTED-PATH.md 12; I-27 ENFORCED on the
    // serial medium): SYS_CONSOLE_EPISODE(op) -> 0 / -1 -- the trusted
    // EPISODE's two control ops, callable ONLY by the trusted login authority
    // (the Proc joey established with SPAWN_PERM_CONSOLE_TRUSTED: corvus).
    //
    //   SYS_CONSOLE_EPISODE_ARM (1): declare the caller an episode CONSUMER.
    //     From then on a serial BREAK (the SAK) that lands with the caller
    //     alive and no episode open OPENS one: every pending console input
    //     byte is discarded, the line discipline is forced RAW, every
    //     non-attached console read / write / poll / consctl write / renderer
    //     feed is FROZEN (parked, never dropped), and the `sak` note is posted
    //     to the caller. UNARMED, a SAK is the A-4c-2 attach handoff exactly
    //     as before -- the kernel alone can never freeze a console that nobody
    //     is there to unfreeze. Sticky until the caller dies; idempotent.
    //   SYS_CONSOLE_EPISODE_END (2): end the open episode: restore the saved
    //     termios, unfreeze the non-attached world, and hand the pre-SAK
    //     console OWNER (the Ctrl-C target) back if nobody claimed the slot
    //     meanwhile. -1 with no open episode. The caller stays console-
    //     attached (I-27 as today).
    //
    //   NO kernel timeout: an episode ended behind the consumer's back would
    //   route the next keystrokes -- the secret -- to the shell; the consumer
    //   bounds its own prompt and ENDs. The trusted Proc's death, or its own
    //   SYS_CONSOLE_RELINQUISH, ends an open episode fail-safe: the untrusted
    //   world unfreezes, and no secret is in flight because its only reader
    //   is gone.
    //
    //   Audit-bearing: the IM-1 trusted-episode row (AUDIT-TRIGGERS.md).
    SYS_CONSOLE_EPISODE = 110,   // arg: op(x0)

    // IM-2 (IMPERIUM-DESIGN.md 11.4; I-25 STRENGTHENED; specs/imperium.tla):
    // SYS_CAP_GRANT_IMPERIUM(cap_mask, target_stripes, valid_for_ns,
    // session_id, flags) -> 0 / -1 -- the clearance grant with a FLAGS word
    // (the 40-byte /cap/grant form; the syscall bridge because corvus is
    // chrooted, exactly as SYS_CAP_GRANT_CLEARANCE). flags == 0 is a plain
    // clearance grant. CAP_GRANT_FLAG_PROPAGATING (1) makes the scope the
    // redeemer creates a PROPAGATING one: the redeemed caps (bounded to
    // CAP_GRANTABLE_IMPERIUM = DAC_OVERRIDE|CHOWN|KILL|POST_SERVICE|POWER) FLOW to its rfork
    // descendants, which die with it. Gated on CAP_GRANT_CLEARANCE (corvus).
    // The REDEEM still rides SYS_CAP_USE; a PROPAGATING grant is redeemable
    // only by a Proc in NO scope (propagating never nests -- abdicate first).
    // -1 on any clearance-grant failure, an unknown flag bit, or a
    // PROPAGATING cap_mask outside CAP_GRANTABLE_IMPERIUM.
    //   x0 = cap_mask, x1 = target_stripes, x2 = valid_for_ns,
    //   x3 = session_id, x4 = flags
    SYS_CAP_GRANT_IMPERIUM = 111,

    // WEAVE-SKEIN (docs/WEAVE-SKEIN-DESIGN.md §3.5): read a KObj_DMA's
    // backing SEGMENT LIST -- the physically-contiguous runs behind the
    // object, in ascending buffer order. Returns the count, or -1.
    //
    // Why a new number rather than widening SYS_DMA_MAP: the map's return is a
    // single s64, and a scattered object has N addresses to report. Once the
    // weave became a skein there was no value SYS_DMA_MAP could return that is
    // both a PA and honest, so it now REFUSES (SYS_DMA_MAP_PA_SCATTERED) and
    // this call carries the list. Splitting them also keeps every pre-skein
    // caller's contract byte-identical.
    //
    // Same gate as SYS_DMA_MAP (CAP_HW_CREATE + a RIGHT_MAP handle) because it
    // discloses the same thing: where the caller's own buffer physically
    // lives. REFUSES when count > max_entries rather than truncating -- a
    // short list would be attached as a whole backing and read past its end.
    // -T_E_NOMEM as SYS_DMA_MAP. On a board that keeps a part of its memory for
    // devices the list of a surface or of a GPU's buffer is refused: such an object
    // lies anywhere, and a device that is sent there may end up elsewhere.
    // 110 and 111 implement SYS_CONSOLE_EPISODE and SYS_CAP_GRANT_IMPERIUM.
    // Do not fill them: both numbers already have consumers on a live branch,
    // and duplicate enum values are legal C -- a second minting would compile
    // silently on both sides and surface as two dispatch cases colliding.
    SYS_DMA_SEGMENTS = 112,  // arg: handle(x0) buf_va(x1) max_entries(x2)
    SYS_PCI_MAP_WINDOW = 113, // h, va, bar, prot, offset, length (page aligned); answers as SYS_PCI_MAP_BAR
    SYS_PCI_WINDOWS = 114,    // h, out records, capacity; returns count, never truncates

    SYS_PCI_IRQ_CREATE = 115,
    SYS_PCI_IRQ_ARM = 116,
    SYS_PCI_IRQ_WAIT = 117,
    SYS_PCI_IRQ_COMPLETE = 118,
    SYS_PCI_IRQ_DISABLE = 119,
    SYS_PCI_IRQ_INFO = 120,
    // Kernel-bound trusted display/input endpoint; seat.h fixes the envelope.
    SYS_TRUSTED_SEAT = 121,
    // Trusted seat imports a share-admissible DMA buffer from its accepted
    // connection peer; no raw PA is accepted. Returns non-transferable DMA fd;
    // -T_E_ACCES for a caller that is not the seat service, with no
    // CAP_HW_CREATE, over the DMA allowance, or for a revoke at the commit;
    // -T_E_BADF for a handle that is not its connection; -T_E_NOENT for an
    // unregistered, dead or other peer's share (never which); -T_E_INVAL for
    // an inadmissible kind.
    SYS_SEAT_IMPORT = 122,
    // Whether calls on a file wait; fd, boolean. It is the open file's, so every
    // handle to that open file shares it, as Unix has it -- except on an end of a
    // hypha, where it is the handle's: a duplicate and a fork's child start with a
    // copy, a file handed over at a spawn or by SYS_CLAIM starts waiting, and no
    // holder can change another's. A /srv listener keeps it too, for SYS_SRV_ACCEPT.
    SYS_SET_NONBLOCK = 123,

    // B-1a -- the permission ceiling (ARCH 6.5 "The permission ceiling",
    // operator-ratified 2026-09-23; scripture 96f24314). Two new syscalls rather
    // than flags on SYS_BURROW_ATTACH_LAZY, per the 2026-06-23 blast-radius
    // precedent. Both answer -T_E_* (never a bare -1), like every syscall
    // minted since the errno registry.
    //
    // SYS_BURROW_RESERVE(length, prot, align_log2) -> vaddr / -errno. The lazy
    //   reservation with MINT-TIME attributes: a demand-zero anonymous region in
    //   the burrow-attach window, minted at prot in {none, R, RW}
    //   (BURROW_PROT_*) under a ceiling of RW, its base aligned to
    //   2^align_log2 (0 = page; else 12..30, Fuchsia's ZX_VM_ALIGN_*). The
    //   Linux PROT_NONE-reserve-then-commit idiom minted exactly instead of
    //   degraded to RW, and the alignment retires an allocator's
    //   over-map-and-trim. Same page-rounding and I-32 posture as
    //   SYS_BURROW_ATTACH_LAZY (pages charged at fault; the VMA count at
    //   reserve). Refused: prot with X (-EACCES: never a target), W-without-R
    //   or other bits / align out of range / length 0 (-EINVAL), length >
    //   BURROW_RESERVE_MAX / no aligned gap / OOM / VMA cap (-ENOMEM).
    SYS_BURROW_RESERVE = 124,  // arg: length (x0), prot (x1), align_log2 (x2)

    // SYS_BURROW_PROTECT(vaddr, length, prot, flags) -> 0 / -errno. Move every
    //   page of [vaddr, vaddr+length) to prot in {none, R, RW}, subject to each
    //   mapping's mint-time ceiling; BURROW_PROTECT_SEAL also lowers the ceiling
    //   to prot, irrevocably (Mach vm_protect(set_maximum)). X is NEVER a
    //   target: refused at this boundary before any lookup, so an RX mapping only
    //   descends. No capability gates the call (ARCH 6.5: attenuation creates
    //   no authority; CAP_JIT gates the creation of code). Any user mapping the
    //   kernel admits, in any region -- RELRO lives in the image, thread stacks
    //   in the burrow window. All-or-nothing across a multi-mapping range; the
    //   cut ends are split, interior mappings change in place, and equal
    //   neighbours merge back. A resident page keeps its contents and its
    //   charge and costs one re-fault (SYS_BURROW_DECOMMIT returns pages).
    //   Refused: X (-EACCES, first), other bits / W-without-R / unknown flags /
    //   unaligned vaddr / length 0 (-EINVAL), a hole or a guard in the range or
    //   no room for the split (-ENOMEM), a shared-in / CODE / hardware mapping
    //   or a prot above the ceiling (-EACCES). Nothing changes on a refusal.
    SYS_BURROW_PROTECT = 125,  // arg: vaddr (x0), length (x1), prot (x2), flags (x3)

    // SYS_BURROW_MAP_FILE(fd, offset, length, prot, flags, addr) -> vaddr /
    //   -errno. B-1d (ARCH 6.5 "Dynamic loading"; the addr argument voted
    //   2026-09-24): the native form of DISTRO D-3's three file-map arms, for
    //   the dynamic loader. Without BURROW_MAP_FIXED: `length` bytes of the
    //   file from `offset`, read-only (R) or executable (R|X), at an address
    //   the kernel chooses in the burrow window, demand-paged through the
    //   Image cache. With it: [addr, addr+length) in the burrow window is
    //   mapped whatever it held (the caller's own mappings there are replaced;
    //   a CODE alias or a cut shared-in mapping refuses, as munmap does) -- an
    //   R or R|X file window through the Image cache, an RW file window as an
    //   eager private copy (I-36: there is no writable file mapping), and fd -1
    //   an anonymous demand-zero window (none, R or RW). The private copy comes
    //   with its page tables, so no store into it asks for memory. -ENOMEM for
    //   its pages leaves the window as it was; -ENOMEM for its tables leaves it
    //   empty: what it held has gone, as POSIX lets a refused MAP_FIXED do.
    //   Executable file bytes
    //   need a may_back_exec Dev on a mount not marked MNOEXEC (-EACCES, the
    //   vouching; the cores' EPERM is the Linux phenotype's, and returned
    //   natively -T_E_PERM would decode as EIO, errno.h). Refused before any lookup: W|X, X on the anonymous window,
    //   or W without BURROW_MAP_FIXED (-EACCES); unknown prot or flag bits,
    //   W without R, a file map without R, a nonzero addr without
    //   BURROW_MAP_FIXED, a nonzero offset on the anonymous window (-EINVAL).
    //   Then the arms' own: an unaligned offset or addr, length 0 (-EINVAL), a
    //   bad fd (-EBADF), a directory / symlink / append-only / O_PATH handle or
    //   a Dev with no read (-EINVAL), an unknown file size (-EIO), a window
    //   outside the burrow window or over the length cap, no gap, OOM, the VMA
    //   cap (-ENOMEM).
    //   With BURROW_MAP_SHARED (docs/BROWSER-IPC-DESIGN.md section 5): `length` bytes
    //   of a waterhole's own memory from `offset`, R or RW, at an address the kernel
    //   chooses. Only a waterhole has it, and a waterhole maps in no other way
    //   (-ENODEV both). RW needs the handle's write right, any map its read right
    //   (-EACCES); X is refused (-EACCES), as is a range past the waterhole's last
    //   page, one that has no size yet, W without R, and BURROW_MAP_FIXED or an addr
    //   (-EINVAL). The page tables are built and the whole object is counted against
    //   the shared memory one address space may map, its page budget, for each mapping
    //   (-ENOMEM, nothing mapped), so no touch of it can fail. The mapping stays as
    //   made: SYS_BURROW_PROTECT refuses it and SYS_BURROW_DETACH takes it whole. It
    //   outlives the handle. A fork is refused while one is mapped.
    SYS_BURROW_MAP_FILE = 126,  // arg: fd (x0), offset (x1), length (x2), prot (x3), flags (x4), addr (x5)

    // SYS_JIT_CREATE_SEALED(src_va, length, out_va) -> 0 / -errno. CAP_JIT-gated.
    //   B-2b (dec-2026-10-07-jit-sealed-thunk): a code region BORN sealed. The
    //   kernel copies `length` bytes from src_va into a fresh code region,
    //   commits and charges its pages (I-32), invalidates the I-cache over
    //   them, and maps ONE alias, EXECUTE-ONLY (AP[2:1]=10, UXN=0, PXN): EL0
    //   may fetch it and may neither load nor store it. No writer alias ever
    //   exists. Writes the alias's VA as a u64 to out_va. The tail of the last
    //   page past `length` is zero (UDF #0). The region is placed at a random
    //   address, as SYS_JIT_CREATE's aliases are.
    //
    //   It holds code whose bytes must not be readable -- JavaScriptCore's
    //   write thunk carries the writer alias's base as immediates. Every
    //   kernel read on EL0's behalf is unprivileged (uaccess.S LDTR/STTR), so
    //   a syscall cannot read the page for its caller either; /proc/<pid>/mem
    //   refuses it. SYS_JIT_DESTROY(exec_va) releases it and refunds its
    //   charge; SYS_ICACHE_SYNC over it is accepted and has nothing to do.
    //
    //   Errors: -EACCES (no CAP_JIT), -EINVAL (length 0 or > JIT_SEALED_MAX),
    //   -EFAULT (src_va unreadable by the caller, or out_va unwritable),
    //   -EAGAIN (the kernel CSPRNG is not yet seeded, so no address can be
    //   drawn), -ENOMEM (the page budget, the VMA cap, no VA gap, or the
    //   allocator). A failure leaves nothing mapped and nothing charged.
    SYS_JIT_CREATE_SEALED = 127,  // arg: src_va (x0), length (x1), out_va (x2)

    // SYS_ICACHE_SYNC_SPACE() -> 0 (B-2e2; JIT-ON-WX-DESIGN B-2 item 4).
    //   Returns once every OTHER CPU that was running a thread of the caller's
    //   address space when the call began has run the barrier interrupt's
    //   handler after observing this call's request, and returned from it.
    //   That return is a context-synchronization event, so code the caller
    //   published with SYS_ICACHE_SYNC is what those threads execute next --
    //   the event SYS_ICACHE_SYNC gives only the calling CPU. A thread of the
    //   space not running takes its event at its next switch-in's eret.
    //   Linux's membarrier(MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE); Plan
    //   9's procflushseg.
    //
    //   No arguments (operator vote 2026-10-13: its own number, not a mode of
    //   SYS_ICACHE_SYNC, whose callers leave x2 unset). No capability: it
    //   interrupts only CPUs running the caller's own threads, reads no
    //   memory and changes no mapping. No timeout: it waits until every
    //   target unmasks IRQs, and offers its CPU to other threads meanwhile.
    //
    //   Linux arm64's 128 is restart_syscall, which the vivarium answers with
    //   ENOSYS before native dispatch (vivarium.c, the per-number check).
    //
    //   Errors: -EINVAL only for a caller with no address space (never EL0).
    SYS_ICACHE_SYNC_SPACE = 128,

    // Read metadata from the caller's own handle slot without allocating,
    // borrowing the object, or requiring READ/WRITE rights. Returns a flag word:
    // the close-on-image-replacement bit (SYS_HANDLE_CLOSE_ON_EXEC) and the
    // open-file status (SYS_HANDLE_STATUS_*: open mode, nonblock, append), all
    // read under one table-lock hold; -EBADF for a non-live/out-of-range slot,
    // -EINVAL without a current Proc. This is an instantaneous query, not a pin
    // against concurrent close/reuse.
    SYS_HANDLE_FLAGS_GET = 129, // arg: fd (x0); no user-memory pointer
    // Caller-local metadata / exact-target replacement. SET takes 0 or bit0.
    // DUP_TO takes bit0 and SYS_HANDLE_DUP_LOWEST: without it x1 is the exact
    // target; with it x1 is a floor and the new descriptor goes to the lowest
    // free index at or above it (dup, F_DUPFD). Validate Proc, flags and the
    // source's full-width bound (EBADF). Exact form: the target's bound
    // (EBADF), distinct indices (EINVAL), then under the table lock a
    // non-live source (EBADF), a forbidden alias kind (EACCES) and a target
    // that is another call's reserved number (EBUSY, as Linux's dup2). Lowest
    // form, all under the lock: a non-live source (EBADF, so a closed fd
    // outranks a bad floor), the floor's bound (EINVAL), a forbidden alias
    // kind (EACCES), no free index at or above the floor (EMFILE).
    // SYS_HANDLE_MOVE, with the exact form only (EINVAL beside DUP_LOWEST): the
    // source's number is free when the call returns, so every kind may go (no
    // EACCES). The other refusals are the exact form's.
    // SYS_HANDLE_EXPECT, with the exact form only (EINVAL beside DUP_LOWEST): only the
    // file that x3 (devno) and x4 (qid path) name is replaced, else ESTALE.
    // No EPERM; no cross-Proc authority.
    SYS_HANDLE_FLAGS_SET = 130, // x0 fd, x1 flags -> 0
    SYS_HANDLE_DUP_TO = 131,    // x0 source, x1 target or floor, x2 flags
                                // (x3 devno, x4 qid path) -> new index

    // The calling Proc's parent's pid. 0 when the parent is kproc (pid 0) --
    // init, and an orphan adopted while init is not alive -- or there is none
    // (kproc itself). init's pid is not fixed (a test kernel allocates Procs
    // before it), so Linux's `getppid() == 1` orphan test does not hold here.
    // No args, no memory, no capability, and
    // like SYS_GETPID it never fails for a Proc (operator vote 2026-10-14
    // #6, the twin Pouch's getppid needs). The value is a snapshot: the parent
    // may exit and the Proc be reparented the moment after.
    SYS_GETPPID = 132,

    // The calling Proc's creation mask (IDENTITY-DESIGN 9.7 M8; operator vote
    // 2026-10-19): set it to x0 and return the previous one. Every create
    // drops these rwx bits before the parent directory's bound applies. A mask
    // with a bit outside 0777 is -EINVAL and changes nothing, as SYS_WSTAT
    // refuses stray mode bits; the POSIX front ends pass mask & 0777, so their
    // umask cannot fail. No memory, no capability; the Proc's threads share it
    // and a spawned child inherits it.
    SYS_UMASK = 133,

    // D7: a session's private /srv registry root (docs/SRV-SESSION-REGISTRY-
    // DESIGN.md). Vote 13 (2026-10-19) fixed it at 134 so the branches could land
    // in any order; vivarium.c argues Linux's rt_sigaction there.
    SYS_SRV_REGISTRY_NEW = 134, // boot O_PATH fd, 40-byte routes, count, flags=0

    // The native symlink reads (operator vote 2026-10-20,
    // dec-2026-10-20-native-lstat-readlink): entries over the two cores the
    // phenotype's readlinkat and newfstatat already call. Both resolve `path`
    // as SYS_STAT does -- absolute from root_spoor, relative joined with the
    // LS-4 cwd, contained at root_spoor (I-28) -- and neither follows its
    // final component. Their path checks are SYS_OPEN_CREATE's: an empty or
    // over-long path or an embedded NUL is -T_E_INVAL, an unreadable one
    // -T_E_FAULT. A path that does not resolve answers the resolver's errno; a
    // relative path whose cwd join outgrows SYS_OPEN_PATH_MAX, a bare -1.
    //
    // SYS_READLINK(path_va, path_len, buf_va, bufsiz) -> bytes placed / -errno
    //   Copies min(target length, bufsiz) bytes of the final link's target to
    //   buf_va and writes no NUL (readlink(2)). -T_E_INVAL for bufsiz 0 or a
    //   final component that is not a link (or is one on a Dev with no
    //   .readlink); -T_E_FAULT for an unwritable buf_va; the Dev's own errno
    //   (-T_E_INTR, -T_E_IO) when the read of the target fails.
    SYS_READLINK = 135,

    // SYS_LSTAT(path_va, path_len, stat_va) -> 0 / -errno
    //   SYS_STAT's no-follow twin: the same walk-query (one RPC and no handle
    //   on a walk_attrs Dev), filling the 88-byte struct t_stat with the final
    //   component's OWN record, so a link reports T_S_IFLNK. -T_E_FAULT for an
    //   unwritable stat_va.
    SYS_LSTAT = 136,

    // SYS_FILE_LOCK(fd, op, start, len, out_va) -> 0 / -errno
    //   A byte-range lock held by the file's server (ARCH 9.6.11; operator
    //   votes 34-35). op = a type (SYS_FILE_LOCK_RD / _WR / _UN) | _WAIT |
    //   _TEST | _PROC; any other bit, or type 3, is -T_E_INVAL. len 0 runs to
    //   the end of the file; a range reaching 2^64 is -T_E_INVAL. _PROC makes the
    //   Proc the owner (POSIX F_SETLK); without it the open file is (OFD,
    //   flock). _WR needs a descriptor open for writing and _RD one open for
    //   reading (-T_E_BADF); _UN and _TEST need neither. -T_E_AGAIN when
    //   another owner holds a conflicting lock; _WAIT retries until it does
    //   not, and a caught note ends the wait with -T_E_INTR where the caller's
    //   waits are note-interruptible (ARCH 8.8.3). _TEST changes nothing and
    //   writes a struct t_file_lock to out_va (-T_E_FAULT if it cannot); a
    //   test of _UN is -T_E_INVAL. -T_E_NOLCK when the file's Dev serves no
    //   locks, the server refuses, the Proc's owner table is full, or the server
    //   has no room for staged writes that must land before a take and the wait
    //   for some gave up.
    SYS_FILE_LOCK = 137,

    // SYS_POSTNOTE_TID(tid, name_va, name_len): post a note at ONE thread of the
    // caller's own Proc (ARCH 7.6.4; operator vote 2026-11-02). It reaches no
    // other Proc: SYS_POSTNOTE's parent gate is for Procs, and a thread is only
    // ever named from inside its own.
    //   x0 = tid        a thread of the caller's Proc, or 0 for the caller
    //   x1 = name_va    as SYS_POSTNOTE
    //   x2 = name_len   as SYS_POSTNOTE
    //
    // Only that thread takes the note, at its next EL0-return with the note's
    // bit unmasked; a masked note stays pending on it, never on a peer. `kill`
    // and a self-chosen snare death end the whole Proc, whichever thread is
    // named. Pending notes of one family at one thread coalesce.
    //
    // Returns 0 on success, else a negative errno:
    //   -T_E_INVAL  as SYS_POSTNOTE's name rules; a tid wider than an int
    //   -T_E_FAULT  name_va outside the user-VA bound / unmapped
    //   -T_E_SRCH   the caller's Proc holds no such thread
    //   -T_E_AGAIN  a Proc reading its notes from an fd, with a full queue
    // The name is judged before the tid, and the tid before any death.
    //
    // Linux's 138 is rt_sigqueueinfo, an ENOSYS row consumed before the native
    // switch (vivarium.c).
    SYS_POSTNOTE_TID = 138,

    // SYS_NOTE_DISPOSE(name_va, name_len, disposition, flags): write this Proc's
    // row for one note in its table (ARCH 8.8.3; operator vote 18, 2026-11-03).
    //   x0 = name_va     as SYS_POSTNOTE
    //   x1 = name_len    as SYS_POSTNOTE
    //   x2 = disposition NOTE_DISP_DEFAULT, _IGNORE or _CAUGHT
    //   x3 = flags       on a caught row, any of NOTE_DISP_RESTART, _RESETHAND,
    //                    _NODEFER, and NOTE_DISP_MASK(m); otherwise 0
    //
    // From the first call until the next exec the table governs this Proc:
    //   - a note whose row is default takes the kernel's default and never reaches
    //     the handler;
    //   - an ignored note is dropped at the post, and one already pending goes now;
    //   - a caught note runs handler_va, and interrupts a wait on signal(7)'s list.
    // Under NOTE_DISP_RESTART the kernel re-issues a restartable call the note
    // interrupted. A Proc reading its notes from an fd writes a caught row to let
    // the note interrupt a listed wait; the note stays queued for the fd, and the
    // kernel never restarts for it. The write re-reads what is already pending, so
    // a note stranded behind a wait is judged by the new row.
    // Write the first row before a second thread waits: a wait that began while no
    // table governed the Proc is not interrupted by a caught note, whichever row
    // comes meanwhile. The next wait is.
    //
    // A handler a row caught runs with the thread's mask, plus NOTE_DISP_MASK's notes,
    // plus the note's own family unless NOTE_DISP_NODEFER; SYS_NOTED puts the mask back
    // whatever the handler did to it. No note reaches a thread in a handler in any case,
    // so this is the mask the handler reads and what a fork or thread it makes inherits.
    // Under NOTE_DISP_RESETHAND the row goes back to the default as the handler is
    // entered. The handler receives the row's flags in x2.
    //
    // Returns 0 on success, else a negative errno:
    //   -T_E_INVAL  as SYS_POSTNOTE's name rules; a name with no row (`sak`, any
    //               snare), and `kill`; a disposition or flag this does not name;
    //               a mask bit no note has; any flag on a row that is not caught; a
    //               caught row with no handler and no notes fd to take it
    //   -T_E_FAULT  name_va outside the user-VA bound / unmapped
    //   -T_E_NOMEM  no memory for the table
    //
    // Explicitly 139, the next free number. Linux's 139 is rt_sigreturn, which
    // viv_linux_dispatch intercepts before the table (vivarium.c).
    SYS_NOTE_DISPOSE = 139,

    // SYS_ACCOUNT(handle, op, rec_va, rec_size), with thylacine/account.h's records
    // (SHARED-MEMORY-ACCOUNTING.md sections 13, 14 and 17, operator votes 47, 48 and 58), on
    // a KOBJ_ACCOUNT handle or ACCOUNT_SELF, which must arrive sign-extended. Returns 0,
    // CHILD's new handle or ALLOCATE_FUNDED's KOBJ_DMA handle, or a -T_E_* below. CHILD
    // also makes the caller NOTRACE for good, as SYS_SET_TRACEABLE(0) does, whether or not
    // the handle then finds a slot: those born under the account must not reach its control.
    //   -T_E_INVAL      op names no operation; rec_size, version, size, flags or pad
    //                   is wrong; incarnation is 0 on a handle (0 is ACCOUNT_SELF's);
    //                   ALLOCATE_FUNDED on a handle; a voucher's class, size, kind or
    //                   rights that no object can have
    //   -T_E_STALE      incarnation is another account's (operator vote 76); a voucher's
    //                   number that names none of this account's (VOUCHER_CLOSE), or none
    //                   on this connection (ALLOCATE_FUNDED)
    //   -T_E_BADF       a handle that is not a live KOBJ_ACCOUNT of the caller's; `conn`
    //                   is not the caller's end of a /srv connection
    //   -T_E_ACCES      SET_LIMITS on ACCOUNT_SELF, or a limit above an ancestor's;
    //                   ALLOCATE_FUNDED without CAP_HW_CREATE, outside the allowance, or
    //                   on a connection of a service that another Proc posted
    //   -T_E_NOSPC      CHILD at the depth limit; VOUCHER_CREATE past 8 of the caller's or
    //                   64 of the connection's
    //   -T_E_NOMEM      no memory; VOUCHER_CREATE past a limit or the caller's page budget,
    //                   or with the pool full; ALLOCATE_FUNDED with less left in the voucher
    //   -T_E_PIPE       VOUCHER_CREATE on a connection that has ended
    //   -T_E_AGAIN      VOUCHER_CREATE before there are random numbers
    //   -T_E_MFILE      no free handle slot for CHILD or ALLOCATE_FUNDED
    //   -T_E_FAULT      the record is not memory of the caller it may read, and write for
    //                   QUERY, CHILD and VOUCHER_CREATE, in which case any part of it may
    //                   have been written. A child or a voucher that could not be told is
    //                   ended; the reason of an ALLOCATE_FUNDED refused may go untold
    //
    // Linux's 140 is setpriority, which has no row, so a Linux Proc takes ENOSYS before
    // the native switch (vivarium.c).
    SYS_ACCOUNT = 140,

    // SYS_NOTE_WAIT(how, set, rec_va, timeout_ns): wait for a note under a mask of the
    // call's own, or take one with no handler (ARCH 8.8.3; operator vote 24,
    // 2026-11-03). POSIX sigsuspend and sigtimedwait, with no window between the mask
    // and the wait.
    //
    // NOTE_WAIT_SUSPEND: x1 = the mask for the wait, as SYS_NOTE_MASK; x2 = 0; x3 < 0.
    //   Waits until a caught note's handler has run, under that mask plus the row's,
    //   and answers -T_E_INTR, under NOTE_DISP_RESTART as well. The handler's return
    //   puts the caller's mask back. A note no handler takes leaves the wait standing,
    //   so a stop and a cont do not end it. In a handler no other handler can run: the
    //   call waits until a note the mask admits is queued and answers -T_E_INTR, and
    //   that note runs when the handler returns.
    //
    // NOTE_WAIT_TAKE: x1 = a take word; x2 = a struct note_record *, or 0; x3 = the
    //   timeout in ns, < 0 for none, 0 to poll. Takes the note the word names, the
    //   caller's thread-directed ones first and then the oldest queued, masked or not,
    //   and runs no handler for it. POSIX has the caller block the set first: a note it
    //   left unmasked may reach a handler or its default on another thread. Answers 0.
    //
    // NOTE_WAIT_POLL: x1 = the mask for the call, as SYS_NOTE_MASK; x2 = a struct pollfd *;
    //   x3 = the timeout in ns, < 0 for none, 0 not to wait, rounded up to the poll's ms;
    //   x4 = nfds, up to POLL_MAX_NFDS, 0 to sleep for the timeout. POSIX ppoll and
    //   pselect, with no window between the mask and the wait. Answers the ready count,
    //   0 at the deadline. With either answer the caller's mask is back before it returns
    //   and no handler has run for a note only the call's mask let in. A caught note that
    //   ends the wait runs its handler under the call's mask, and -T_E_INTR, with no
    //   restart under NOTE_DISP_RESTART, as poll's. A fatal note the call's mask lets in
    //   ends the Proc under that mask. A queued stop that the call's mask lets in is applied
    //   at the call's start, before any fd is looked at; the wait goes on after the cont.
    //   In a handler no note can end the call, only a ready fd or its deadline. A Proc no
    //   table governs gets the mask and the wait, and no note ends it but a fatal one. A
    //   self-managing Proc's EINTR says a note is on its fd. x4 is read by this form alone.
    //
    // NOTE_WAIT_PENDING: x1, x2 and x3 = 0. POSIX sigpending: answers a take word naming
    //   what is queued for this thread and its mask holds. In a handler, every note is
    //   held.
    //
    // A take word: 1 << NOTE_BIT_* names a family; NOTE_TAKE_TTY_* name one row of the
    // tty family, whose rows share a mask bit, so that waiting for a winch does not eat
    // a hangup. `kill` and the snare family cannot be named.
    //
    // Returns a negative errno otherwise:
    //   -T_E_INTR   a caught note outside the wait's set ran its handler, or is about to
    //   -T_E_AGAIN  the timeout passed (NOTE_WAIT_TAKE)
    //   -T_E_INVAL  a form or word this does not name; rec_va or a timeout on a suspend;
    //               NOTE_WAIT_SUSPEND in a Proc no table governs, where no note could
    //               end the wait; nfds over the bound; an argument NOTE_WAIT_PENDING
    //               does not take
    //   -T_E_FAULT  rec_va outside the user-VA bound / unmapped; the note stays queued.
    //               The pollfd array likewise
    //
    // Explicitly 141, the next free number after SYS_ACCOUNT. Linux's 141 is
    // getpriority, which has no row (vivarium.c).
    SYS_NOTE_WAIT = 141,

    // SYS_HYPHA(flags, queue_bytes): a two-way channel that keeps message
    // boundaries (ARCH 18.6; docs/BROWSER-IPC-DESIGN.md section 4). Answers its
    // two ends in x0 and x1, the lowest free numbers, as SYS_PIPE does; what one
    // end writes the other reads.
    //   x0 = flags         SYS_HANDLE_CLOSE_ON_EXEC on both ends, or 0
    //   x1 = queue_bytes   what each direction queues: 4 KiB to 256 KiB, rounded
    //                      up to a power of two, or 0 for 64 KiB. Fixed for ever,
    //                      and all of it exists before the call returns
    //
    // An end is an ordinary file for SYS_READ, SYS_WRITE, SYS_POLL, SYS_FSTAT,
    // SYS_DUP and SYS_CLOSE:
    //   SYS_WRITE  sends the whole message or nothing. It blocks while the queue
    //              has no room. -T_E_MSGSIZE: longer than the largest message, 32
    //              KiB or half the queue if that is less (fstat's blksize).
    //              -T_E_PIPE with the `pipe` note: the other end is closed. An
    //              empty message is not sent: 0
    //   SYS_READ   answers bytes of the first message only; a short read leaves
    //              the rest for the next. 0 means the other end is closed and all
    //              it sent has been read
    //   SYS_POLL   readable: a message, or the end. Writable: the largest message
    //              would fit. POLLHUP: the other end is closed
    //   SYS_FSTAT  size: what is left of the first message
    //   SYS_CLOSE  of the last handle to an end closes it at once: a call another
    //              thread has in it answers -T_E_BADF
    // -T_E_AGAIN stands for a wait through a handle that does not wait. That is
    // each handle's own (SYS_SET_NONBLOCK), whoever else holds the end.
    // -T_E_NOMEM: a call past 4 KiB that found no kernel buffer. It moved nothing,
    // where a byte stream's call would have been shortened.
    //
    // The kernel does not say who holds the other end. Two processes that both
    // block in a write and never read wait for each other: code that sends both
    // ways uses handles that do not wait.
    //
    // Returns a negative errno otherwise, with nothing made:
    //   -T_E_INVAL  another flag, or queue_bytes out of range
    //   -T_E_MFILE  no two free handle numbers
    //   -T_E_NOMEM  no memory for the queues, or more than this process may hold:
    //               a process pays for the queue of every end it has a handle to,
    //               up to 128 MiB or its page budget if that is smaller. A spawn
    //               that would give a child more than the child may hold fails with
    //               the same errno, and there is no child
    //
    // Linux's 142 is reboot, which has no row, so a Linux Proc takes ENOSYS before
    // the native switch (vivarium.c).
    SYS_HYPHA = 142,

    // SYS_WATERHOLE(size, flags) -> fd: a block of memory that is an open file (ARCH
    // 18.6; docs/BROWSER-IPC-DESIGN.md section 5). Processes that hold the file map
    // its memory and see each other's writes. The lowest free number, readable and
    // writable; a handle with fewer rights (SYS_DUP) gives fewer.
    //   x0 = size   bytes, up to 128 MiB, or 0 to have it set once by SYS_WSTAT.
    //               Every page exists, zeroed, before the call returns
    //   x1 = flags  SYS_HANDLE_CLOSE_ON_EXEC, or 0
    //
    //   SYS_BURROW_MAP_FILE  with BURROW_MAP_SHARED maps it. Touching a mapped page
    //              cannot fail: creating and mapping are what can
    //   SYS_READ, SYS_WRITE and the positioned calls work at an offset. A read ends at
    //              the size; a write that reaches it is short, then -T_E_NOSPC
    //   SYS_WSTAT  of the size gives one created with 0 its size, once. Its own size
    //              again changes nothing: 0. -T_E_INVAL: another one, or over 128
    //              MiB. -T_E_BUSY: another process holds the file too, or a spawn is
    //              passing it to one. -T_E_NOMEM as below. Any other field:
    //              -T_E_OPNOTSUPP
    //   SYS_CLOSE  of the last handle, in whatever process, frees the memory but for
    //              what is mapped, which goes with its last mapping
    //
    // Returns a negative errno otherwise, with nothing made:
    //   -T_E_INVAL  another flag, or a size over 128 MiB
    //   -T_E_MFILE  no free handle number
    //   -T_E_NOMEM  no memory, or more than this process may hold: a process pays for
    //               the whole of every waterhole it has a handle to, in one count with
    //               its hyphae (SYS_HYPHA)
    //
    // Linux's 143 is setregid, which has no row, so a Linux Proc takes ENOSYS before
    // the native switch (vivarium.c).
    SYS_WATERHOLE = 143,

    // SYS_OFFER(end, files_va, count, flags) -> number: offers open files on a hypha
    // (ARCH 18.6; docs/BROWSER-IPC-DESIGN.md section 6). A holder of the OTHER end
    // takes them with SYS_CLAIM and the number, which the program sends it in a
    // message. The caller keeps its own handles.
    //   x0 = end       a hypha end, with RIGHT_WRITE
    //   x1 = files_va  struct t_offer_file[count]
    //   x2 = count     1 to SYS_OFFER_FILES_MAX; the group is claimed whole
    //   x3 = flags     0
    //
    // The offer ends when it is claimed, when either side drops it, when this process
    // closes its last handle to `end` or exits, or when the other end closes. Until
    // then this process pays for the files as if it had them open.
    //
    // Returns the number, which is positive and used once on that hypha, or a negative
    // errno with nothing offered:
    //   -T_E_BADF       end is no hypha end with that right; a listed fd is no handle
    //   -T_E_ACCES      a listed handle lacks RIGHT_TRANSFER or a right to pass on
    //   -T_E_OPNOTSUPP  a listed handle is not a file that may be offered: only hypha
    //                   ends and waterholes may
    //   -T_E_INVAL      a bad count, flag or right; a waterhole that has no size yet
    //   -T_E_PIPE       the other end is closed. No note is sent
    //   -T_E_AGAIN      too many files wait: 1024 in this direction, or 65536 in all
    //                   that this process offered
    //   -T_E_NOMEM, -T_E_FAULT
    //
    // Linux's 144 is setgid, which its row consumes before the native switch
    // (vivarium.c).
    SYS_OFFER = 144,

    // SYS_CLAIM(end, number, files_va, count, flags) -> 0: takes the files of an offer
    // that waits at `end`, all or none, or ends the offer.
    //   x0 = end       a hypha end, with RIGHT_READ
    //   x1 = number    what SYS_OFFER answered
    //   x2 = files_va  struct t_claim_file[count]: what is accepted, then what is there
    //   x3 = count     the size of the group
    //   x4 = flags     SYS_HANDLE_CLOSE_ON_EXEC on all of them, or 0
    //
    // Each new handle has exactly the rights that were asked for.
    //
    // With SYS_CLAIM_DROP alone in flags, and files_va and count 0, the offer ends and
    // its files go back. The process that made it may do that too, on its own end, for
    // which it needs RIGHT_WRITE.
    //
    // Returns 0, or a negative errno and the offer still waits:
    //   -T_E_BADF    end is no hypha end with that right
    //   -T_E_NOENT   no such offer: it was claimed, dropped or has ended, or never was
    //   -T_E_RANGE   the group has another size
    //   -T_E_INVAL   a bad count, flag, right or kind, with the array as it was; or a
    //                file is not what its entry accepts, and then every entry says what
    //                is there, with an fd of -1
    //   -T_E_MFILE   fewer free handle numbers than files
    //   -T_E_NOMEM   no memory, or more than this process may hold (SYS_HYPHA)
    //   -T_E_FAULT   the array cannot be read; or it cannot be written although it could
    //                be read, and then the offer is gone and the new handles are closed
    //
    // Linux's 145 is setreuid, which has no row, so a Linux Proc takes ENOSYS before the
    // native switch (vivarium.c).
    SYS_CLAIM = 145,

    // SYS_VECTOR_IO(fd, vec_va, count, off, flags) -> bytes moved: one read or one
    // write over several buffers. It does what SYS_READ, SYS_WRITE, SYS_PREAD or
    // SYS_PWRITE does with one buffer as long as all of them together, and answers what
    // that one would: a message stays whole, a write a pipe takes whole or not at all
    // is judged by the sum, and a short read has filled the buffers in front.
    //
    //   x0 = fd
    //   x1 = vec_va   an array of struct t_vec
    //   x2 = count    its entries, at most SYS_VECTOR_MAX. One of no bytes names no
    //                 memory, and its base is not looked at
    //   x3 = off      the position with SYS_VECTOR_AT, else 0
    //   x4 = flags    SYS_VECTOR_WRITE: a write, else a read
    //                 SYS_VECTOR_AT:    at off, else at the file's own position
    //
    // The whole array is judged before a byte moves. Beside those calls' own errors:
    //   -T_E_INVAL  another flag, an off without SYS_VECTOR_AT or below 0, too many
    //               entries, or lengths that together pass INT64_MAX
    //   -T_E_FAULT  the array, or a buffer in it, is no memory of the caller's
    //
    // Linux's 146 is setuid, whose row never reaches the native switch (vivarium.c).
    SYS_VECTOR_IO = 146,

    // SYS_SRV_PEER_CHILD(connection_handle, child_pid, out_va) -> 0: what SYS_SRV_PEER
    // says of a connection's peer, of a living direct child of that peer
    // (CORVUS-DESIGN.md 5.7 and 6.3; operator vote 238). corvus registers a grant for a
    // process that was born without a root and cannot ask; its parent asked, and this
    // is how corvus knows that the pid it was told is that parent's own child.
    //
    //   x0 = connection_handle  as for SYS_SRV_PEER, for the service's poster only
    //   x1 = child_pid          the pid the peer knows its child by
    //   x2 = out_va             a struct srv_peer_info: `stripes`, `caps`, `pid`,
    //                           `flags` and the identity are the CHILD's, `console` says
    //                           whether the child is console-attached now, `alive` is 1
    //
    // The caller holds CAP_GRANT_CLEARANCE. A peer shows itself to a service by
    // connecting; its child did not, so what it holds is told only to the one that may
    // make a grant out to it.
    //
    // The child is looked up in the peer's own list of children, in the same walk that
    // finds the peer by its stripes. The answer is a moment's: a grant is made out to
    // the stripes in it, which no other process ever carries.
    //   -T_E_FAULT  out_va is no memory of the caller's; a range that cannot be the
    //               caller's is refused before anything else is looked at
    //   -T_E_ACCES  the caller does not hold CAP_GRANT_CLEARANCE
    //   -T_E_BADF   not an accepted connection of a service the caller posted
    //   -T_E_INVAL  child_pid is 0 or no pid can be that large
    //   -T_E_SRCH   the peer is gone, or it has no living direct child of that pid
    //               (nobody's, somebody else's and a dead one are one answer)
    SYS_SRV_PEER_CHILD = 147,

    // SYS_BURROW_COMMIT(vaddr, length) -> 0 / -errno. The twin of SYS_BURROW_DECOMMIT
    //   (operator vote 2026-12-26; ARCH 6.5 "Commit"): every page of the range that is not
    //   there is charged, zeroed and mapped now, all or none, so no touch of the range can
    //   be refused afterwards until the program changes it. `length` is rounded up to a
    //   page. The range is plain lazy memory that the caller may write, anywhere in its
    //   space. -EINVAL: the shape, a hole, any other mapping. -ENOMEM: a limit, the pool or
    //   the machine has no room; nothing has changed, unless another thread gave back
    //   memory of the range meanwhile, and then what is in stays.
    SYS_BURROW_COMMIT = 148,  // arg: vaddr (x0), length (x1)

    // NOT A SYSCALL. One past the highest assigned number, so that
    // VIV_NATIVE_CEILING can be pinned to a value the compiler recomputes
    // rather than to a symbol a person must remember to re-point.
    //
    // This exists because the identity-pinned form it replaces was blind in
    // exactly one direction, and that blindness fired four times: it catches a
    // RENUMBER of the named top, but a NEW number appended above it moves
    // nothing the assert reads. Appending here moves this sentinel, so the
    // assert in vivarium.c fails until the ceiling is bumped with it.
    //
    // Load-bearing only while syscalls are appended in ascending order at the
    // tail -- which is the append-only rule the number space already runs on.
    SYS__NATIVE_TOP,
};

// SYS_VECTOR_IO. ABI: mirrored by libt and libthyla-rs. The entry is a C library's
// struct iovec. There may be sixteen more of them than its IOV_MAX, for what a library
// puts around its caller's own: a header in front, room for a message's end behind.
struct t_vec {
    u64 base;
    u64 len;
};
_Static_assert(sizeof(struct t_vec) == 16 && __builtin_offsetof(struct t_vec, len) == 8,
               "t_vec ABI");
#define SYS_VECTOR_MAX    1040u
#define SYS_VECTOR_WRITE  1u
#define SYS_VECTOR_AT     2u

// SYS_OFFER and SYS_CLAIM. ABI: mirrored by libt and libthyla-rs.
#define SYS_OFFER_FILES_MAX  256u
struct t_offer_file {
    u32 fd;
    u32 rights;         // RIGHT_*: the most that the other side may have
};
_Static_assert(sizeof(struct t_offer_file) == 8 &&
               __builtin_offsetof(struct t_offer_file, rights) == 4, "t_offer_file ABI");

// The kinds of file that can be offered.
#define SYS_OFFER_HYPHA      1u
#define SYS_OFFER_WATERHOLE  2u
#define SYS_OFFER_KINDS_ALL  (SYS_OFFER_HYPHA | SYS_OFFER_WATERHOLE)
struct t_claim_file {
    u32 kinds;          // in: SYS_OFFER_* accepted.   out: the one it is
    u32 rights;         // in: RIGHT_* wanted.         out: those that were offered
    u64 size;           // in: the largest accepted.   out: its size: a waterhole's own,
                        //     or the queue that a hypha's end reads from
    s32 fd;             // in: 0.                      out: the new handle, or -1
    u32 _reserved;      // 0
};
_Static_assert(sizeof(struct t_claim_file) == 24 &&
               __builtin_offsetof(struct t_claim_file, rights) == 4 &&
               __builtin_offsetof(struct t_claim_file, size) == 8 &&
               __builtin_offsetof(struct t_claim_file, fd) == 16, "t_claim_file ABI");

#define SYS_CLAIM_DROP       2u     // beside SYS_HANDLE_CLOSE_ON_EXEC in the flags word
_Static_assert(SYS_OFFER_FILES_MAX == 256u && SYS_OFFER_HYPHA == 1u &&
               SYS_OFFER_WATERHOLE == 2u && SYS_CLAIM_DROP == 2u, "offer and claim ABI");

#define SYS_HANDLE_CLOSE_ON_EXEC 1u
_Static_assert(SYS_HANDLE_CLOSE_ON_EXEC == 1u, "handle flag ABI");
// SYS_HANDLE_DUP_TO only: x1 is a floor, not a target (B-3b, vote 7).
#define SYS_HANDLE_DUP_LOWEST    2u
// SYS_HANDLE_DUP_TO only, without DUP_LOWEST: the source is moved, not copied
// (operator vote 219).
#define SYS_HANDLE_MOVE          4u
// SYS_HANDLE_DUP_TO only, without DUP_LOWEST: x3 and x4 are the devno and the qid path
// that SYS_FSTAT told of the file at the target. A target that is free by now, or names
// another file, is ESTALE and nothing has changed (operator vote 234). A /srv listener is
// no file here: as a target it is ESTALE always. So is the root of a 9P session (a mount's own
// descriptor, or its root opened by path alone): the kernel does not keep the qid that its
// server gives the root, and SYS_FSTAT tells the server's.
#define SYS_HANDLE_EXPECT        8u
_Static_assert(SYS_HANDLE_DUP_LOWEST == 2u && SYS_HANDLE_MOVE == 4u && SYS_HANDLE_EXPECT == 8u,
               "descriptor replacement ABI");
// SYS_HANDLE_FLAGS_GET's open-file status, beside bit0 and never accepted by
// SYS_HANDLE_FLAGS_SET. The open mode is the Spoor's OREAD/OWRITE/ORDWR/OEXEC
// (0-3; 0-2 are byte-equal to Linux O_RDONLY/O_WRONLY/O_RDWR); NONBLOCK is what
// SYS_SET_NONBLOCK set; APPEND that it was opened SYS_WALK_OPEN_OAPPEND. A
// non-Spoor descriptor reports mode 0 with neither bit.
#define SYS_HANDLE_STATUS_OMODE_SHIFT 8u
#define SYS_HANDLE_STATUS_OMODE_MASK  (3u << SYS_HANDLE_STATUS_OMODE_SHIFT)
#define SYS_HANDLE_STATUS_NONBLOCK    (1u << 10)
#define SYS_HANDLE_STATUS_APPEND      (1u << 11)
_Static_assert(SYS_HANDLE_DUP_LOWEST == 2u && SYS_HANDLE_MOVE == 4u &&
               SYS_HANDLE_STATUS_OMODE_MASK == 0x300u &&
               SYS_HANDLE_STATUS_NONBLOCK == 0x400u &&
               SYS_HANDLE_STATUS_APPEND == 0x800u,
               "handle flag ABI: mirrored by libt, libthyla-rs and Pouch");
_Static_assert(((SYS_HANDLE_CLOSE_ON_EXEC | SYS_HANDLE_DUP_LOWEST | SYS_HANDLE_MOVE) &
                (SYS_HANDLE_STATUS_OMODE_MASK | SYS_HANDLE_STATUS_NONBLOCK |
                 SYS_HANDLE_STATUS_APPEND)) == 0,
               "the status bits never overlap a flag DUP_TO or SET accepts");

// SYS_FILE_LOCK's op word (x1): the lock type in the low bits, three flags
// above it. The type values and the TEST answer's are 9P2000.L's
// (P9_LOCK_TYPE_*), so they cross the wire unchanged. ABI: mirrored by
// libthyla-rs and Pouch.
#define SYS_FILE_LOCK_RD        0u
#define SYS_FILE_LOCK_WR        1u
#define SYS_FILE_LOCK_UN        2u
#define SYS_FILE_LOCK_TYPE_MASK 0xfu
#define SYS_FILE_LOCK_WAIT      0x10u
#define SYS_FILE_LOCK_TEST      0x20u
#define SYS_FILE_LOCK_PROC      0x40u
#define SYS_FILE_LOCK_FLAGS_ALL (SYS_FILE_LOCK_WAIT | SYS_FILE_LOCK_TEST | \
                                 SYS_FILE_LOCK_PROC)
_Static_assert(SYS_FILE_LOCK_RD == 0u && SYS_FILE_LOCK_WR == 1u &&
               SYS_FILE_LOCK_UN == 2u && SYS_FILE_LOCK_WAIT == 0x10u &&
               SYS_FILE_LOCK_TEST == 0x20u && SYS_FILE_LOCK_PROC == 0x40u,
               "file lock op ABI: mirrored by libthyla-rs and Pouch");
_Static_assert((SYS_FILE_LOCK_FLAGS_ALL & SYS_FILE_LOCK_TYPE_MASK) == 0,
               "no flag overlaps the type field");

// SYS_FILE_LOCK's TEST answer: type SYS_FILE_LOCK_UN when the lock would be
// granted (start and len then echo the request), else the first conflicting
// lock's type and range (len 0 = to the end of the file). pid is always -1:
// an owner here is an open file or a Proc's table, never a process id, which
// is Linux's answer for an OFD lock.
struct t_file_lock {
    u8  type;
    u8  _pad0[7];
    u64 start;
    u64 len;
    s32 pid;
    u32 _pad1;
};
_Static_assert(sizeof(struct t_file_lock) == 32, "t_file_lock ABI: size");
_Static_assert(__builtin_offsetof(struct t_file_lock, type)  == 0,  "t_file_lock ABI: type@0");
_Static_assert(__builtin_offsetof(struct t_file_lock, start) == 8,  "t_file_lock ABI: start@8");
_Static_assert(__builtin_offsetof(struct t_file_lock, len)   == 16, "t_file_lock ABI: len@16");
_Static_assert(__builtin_offsetof(struct t_file_lock, pid)   == 24, "t_file_lock ABI: pid@24");

// SYS_CONSOLE_EPISODE ops (x0). ABI: mirrored by libthyla-rs
// T_CONSOLE_EPISODE_* and docs/ERRORS.md.
#define SYS_CONSOLE_EPISODE_ARM  1u
#define SYS_CONSOLE_EPISODE_END  2u

// WEAVE-SKEIN: SYS_DMA_MAP's return when the object is a skein (nblk > 1).
//
// THE MAPPING SUCCEEDED -- the VA is live and the caller owns it -- but the
// object has no single PA to report, so none is invented. Distinct from -1
// (the map itself failed and no VA exists), because the two demand opposite
// unwinds: -1 leaves nothing to release, this leaves a live mapping the caller
// must t_burrow_detach if it gives up.
//
// A caller that does not recognize the value sees a negative and fails, which
// is correct: code written against a single PA cannot drive a scattered
// buffer, and failing beats programming a device to run off the end of the
// first block. Callers that can, call SYS_DMA_SEGMENTS.
//
// Also the answer for a surface or a GPU's buffer of any size on a board that keeps a
// part of its memory for devices: there it is all that is said, and SYS_DMA_SEGMENTS refuses.
#define SYS_DMA_MAP_PA_SCATTERED  ((s64)-2)

// WEAVE-SKEIN: one entry of SYS_DMA_SEGMENTS' output -- a physically-
// contiguous run of the object's backing. `len` is the run's contribution to
// the BUFFER, so the sum over the returned entries is exactly the object's
// size (the last run's allocation may be larger than its contribution; the
// excess is not the caller's and is never reported).
struct t_dma_seg {
    u64 pa;
    u64 len;
};
_Static_assert(sizeof(struct t_dma_seg) == 16, "t_dma_seg ABI: size");
_Static_assert(__builtin_offsetof(struct t_dma_seg, pa)  == 0, "t_dma_seg ABI: pa@0");
_Static_assert(__builtin_offsetof(struct t_dma_seg, len) == 8, "t_dma_seg ABI: len@8");

// V-2 (GPU-DESIGN §6.2.1): the host-dictated cache attribute a
// SYS_BURROW_FROM_HOSTMEM mapping is created with. The kernel maps each to a
// MAIR attribute index at the syscall boundary. On ARM64 write-combining and
// uncached both realize as Normal Non-Cacheable (there is no distinct WC memory
// type; Normal-NC permits gathering, unlike Device); CACHED is Normal Write-Back.
// The stage-2 attribute forces the weaker of the guest/host pair (GPU-DESIGN
// §6.2), so this is a REQUEST for the host's attribute, honored where they agree.
enum t_cache_policy {
    T_CACHE_CACHED   = 0,   // Normal Write-Back (host-coherent)
    T_CACHE_WC       = 1,   // Normal Non-Cacheable (write-combining)
    T_CACHE_UNCACHED = 2,   // Normal Non-Cacheable (host non-coherent)
};

// SYS_JIT_CREATE out-parameter: the two aliases of one code region.
// `writer_va` is RW (emit here), `exec_va` is RX (call here). Both cover
// exactly `length` rounded up to whole pages, and both are page-aligned.
// The offset of an instruction is identical in the two aliases, so a JIT
// computes branch targets in exec-alias coordinates while writing at
// writer_va + off -- ORC's native working/execution address split.
struct t_jit_region {
    u64 writer_va;
    u64 exec_va;
};
_Static_assert(sizeof(struct t_jit_region) == 16, "t_jit_region ABI: size");
_Static_assert(__builtin_offsetof(struct t_jit_region, writer_va) == 0, "t_jit_region ABI: writer_va@0");
_Static_assert(__builtin_offsetof(struct t_jit_region, exec_va) == 8,   "t_jit_region ABI: exec_va@8");

// Largest single code region (I-42): JavaScriptCore's executable pool, and
// inside AArch64's +-128 MiB direct-branch range. The region is a reservation,
// so the bound is on address space; the pages a JIT touches are charged one at
// a time against the I-32 page budget, as SYS_BURROW_ATTACH_LAZY's are.
#define JIT_REGION_MAX  (128u * 1024u * 1024u)

// Largest sealed region (SYS_JIT_CREATE_SEALED). A sealed region holds a
// thunk or a few trampolines, and the create commits and copies every page of
// it before returning, so the bound is on that per-call work: 1 MiB is 256
// pages, far above any thunk and far below the budget.
#define JIT_SEALED_MAX  (1u * 1024u * 1024u)

// SYS_TTY_SET_FG's second word where the caller names the group it expects in front.
#define TTY_SET_FG_IF(pgid, expected)  (((u64)(u32)(expected) << 32) | (u32)(pgid))

// SYS_PTY_REGISTER ops.
#define PTY_REG_MINT   0u
#define PTY_REG_SLAVE  1u
#define PTY_REG_FREE   2u

// HI-1 terminal ownership ABI; kernel observation and admission operations.
// SYS_PTY_REGISTER subops 16..21: docs/HALCYON-INTERACTION-PTY-ABI.md.
// Existing server-only subops 0..2 keep their contract. Records are little-endian
// on the native AArch64 ABI. No padding, pointer fields or userspace bearer grant.
#define PTY_INTERACTION_BIND 16u
#define PTY_INTERACTION_UNBIND 17u
#define PTY_INTERACTION_WATCH 18u
#define PTY_INTERACTION_STATE 19u
#define PTY_INTERACTION_ACK 20u
#define PTY_INTERACTION_CHECK 21u
#define PTY_INTERACTION_VERSION 1u
#define PTY_INTERACTION_STATE_BYTES 80u
#define PTY_INTERACTION_CHECK_BYTES 24u
#define PTY_INTERACTION_LIVE 1u
#define PTY_INTERACTION_ACKNOWLEDGED 2u
#define PTY_INTERACTION_ID_MAX 0x7fffffffffffffffULL

struct t_pty_interaction_state {
    u32 version;
    u32 flags;
    u64 binding_id;
    u64 pts_id;
    u64 foreground_epoch;
    u64 acknowledged_epoch;
    u64 revision;
    u32 controlling_sid;
    u32 foreground_pgid;
    u64 subject_stripes;
    u64 binder_stripes;
    u32 binder_pid;
    u32 reserved;
};
_Static_assert(sizeof(struct t_pty_interaction_state) == 80, "t_pty_interaction_state: size");
_Static_assert(_Alignof(struct t_pty_interaction_state) == 8, "t_pty_interaction_state: alignment");
_Static_assert(__builtin_offsetof(struct t_pty_interaction_state, version) == 0, "t_pty_interaction_state: version");
_Static_assert(__builtin_offsetof(struct t_pty_interaction_state, flags) == 4, "t_pty_interaction_state: flags");
_Static_assert(__builtin_offsetof(struct t_pty_interaction_state, binding_id) == 8, "t_pty_interaction_state: binding_id");
_Static_assert(__builtin_offsetof(struct t_pty_interaction_state, pts_id) == 16, "t_pty_interaction_state: pts_id");
_Static_assert(__builtin_offsetof(struct t_pty_interaction_state, foreground_epoch) == 24, "t_pty_interaction_state: foreground_epoch");
_Static_assert(__builtin_offsetof(struct t_pty_interaction_state, acknowledged_epoch) == 32, "t_pty_interaction_state: acknowledged_epoch");
_Static_assert(__builtin_offsetof(struct t_pty_interaction_state, revision) == 40, "t_pty_interaction_state: revision");
_Static_assert(__builtin_offsetof(struct t_pty_interaction_state, controlling_sid) == 48, "t_pty_interaction_state: controlling_sid");
_Static_assert(__builtin_offsetof(struct t_pty_interaction_state, foreground_pgid) == 52, "t_pty_interaction_state: foreground_pgid");
_Static_assert(__builtin_offsetof(struct t_pty_interaction_state, subject_stripes) == 56, "t_pty_interaction_state: subject_stripes");
_Static_assert(__builtin_offsetof(struct t_pty_interaction_state, binder_stripes) == 64, "t_pty_interaction_state: binder_stripes");
_Static_assert(__builtin_offsetof(struct t_pty_interaction_state, binder_pid) == 72, "t_pty_interaction_state: binder_pid");
_Static_assert(__builtin_offsetof(struct t_pty_interaction_state, reserved) == 76, "t_pty_interaction_state: reserved");

struct t_pty_interaction_check {
    u32 version;
    u32 size;
    u64 expected_epoch;
    u64 subject_stripes;
};
_Static_assert(sizeof(struct t_pty_interaction_check) == 24, "t_pty_interaction_check: size");
_Static_assert(_Alignof(struct t_pty_interaction_check) == 8, "t_pty_interaction_check: alignment");
_Static_assert(__builtin_offsetof(struct t_pty_interaction_check, version) == 0, "t_pty_interaction_check: version");
_Static_assert(__builtin_offsetof(struct t_pty_interaction_check, size) == 4, "t_pty_interaction_check: size");
_Static_assert(__builtin_offsetof(struct t_pty_interaction_check, expected_epoch) == 8, "t_pty_interaction_check: expected_epoch");
_Static_assert(__builtin_offsetof(struct t_pty_interaction_check, subject_stripes) == 16, "t_pty_interaction_check: subject_stripes");

// SYS_TTY_SIGNAL classes. Values are ABI (append-only). The class carries
// no payload; WINCH consumers re-read the winsize from the pts ctl (the
// server-owned half of the seam).
#define TTY_SIG_INT    1u   // -> "interrupt" (LS-5 catchable-default-terminate)
#define TTY_SIG_QUIT   2u   // -> "tty:quit"  (the terminate class, PTY-1b)
#define TTY_SIG_TSTP   3u   // -> "tty:susp" caught / default job STOP (PTY-1f)
#define TTY_SIG_WINCH  4u   // -> "tty:winch" (catchable; ignored if uncaught)
#define TTY_SIG_HUP    5u   // -> "tty:hup"   (the terminate class; dual target)

// SYS_CLOCK_GETTIME clock ids. Values match Linux clockid_t so a future pouch
// boundary-line maps clock_gettime 1:1.
#define T_CLOCK_REALTIME   0
#define T_CLOCK_MONOTONIC  1

// SYS_CLOCK_GETTIME timestamp record. 16 bytes, the musl/arm64 struct timespec
// layout (time_t tv_sec = i64, long tv_nsec = i64). _Static_asserts pin the
// size + offsets so libt / libthyla-rs / a future pouch patch decode a fixed
// record. tv_nsec is in [0, 1e9).
struct t_timespec {
    s64 tv_sec;    // 0: seconds (since the Unix epoch for REALTIME; since boot
                   //    for MONOTONIC)
    s64 tv_nsec;   // 8: nanoseconds within the second, [0, 1000000000)
};
_Static_assert(sizeof(struct t_timespec) == 16,
               "struct t_timespec is a SYS_CLOCK_GETTIME ABI type -- pinned at "
               "16 bytes (the musl/arm64 struct timespec layout)");
_Static_assert(__builtin_offsetof(struct t_timespec, tv_sec)  == 0,
               "t_timespec.tv_sec at ABI offset 0");
_Static_assert(__builtin_offsetof(struct t_timespec, tv_nsec) == 8,
               "t_timespec.tv_nsec at ABI offset 8");

// SYS_PCI_INFO record (pci-1c). The kernel copies a zero-initialized,
// fully-filled t_pci_info out (no uninitialized padding -> no info leak); the
// _Static_asserts pin every field offset so libt / libthyla-rs / a future pouch
// patch decode a fixed layout. All fields are fixed-width + naturally aligned;
// explicit _pad makes the layout deterministic. The PA/size fields name the
// device's own BAR window (the owner already controls it) -- no kernel-VA /
// RAM-PA leak (the BAR window is the host-bridge MMIO aperture, not RAM).
struct t_pci_bar {
    u64 pa;        // 0:  assigned device PA (page-aligned); 0 if !present
    u64 size;      // 8:  decoded BAR size (power of 2); 0 if !present
    u8  present;   // 16: 1 if an implemented, assigned MEM BAR
    u8  is_64;     // 17: 1 if a 64-bit BAR (consumes the following slot)
    u8  _pad[6];   // 18: pad to 24
};
_Static_assert(sizeof(struct t_pci_bar) == 24, "t_pci_bar ABI size 24");
_Static_assert(__builtin_offsetof(struct t_pci_bar, pa)      == 0,  "t_pci_bar.pa @0");
_Static_assert(__builtin_offsetof(struct t_pci_bar, size)    == 8,  "t_pci_bar.size @8");
_Static_assert(__builtin_offsetof(struct t_pci_bar, present) == 16, "t_pci_bar.present @16");
_Static_assert(__builtin_offsetof(struct t_pci_bar, is_64)   == 17, "t_pci_bar.is_64 @17");

struct t_pci_region {
    u32 offset;    // 0: byte offset of the cap structure within bars[bar]
    u32 length;    // 4: byte length (offset + length <= bars[bar].size)
    u8  bar;       // 8: which BAR holds it (< 6, present)
    u8  present;   // 9: 1 if this VIRTIO_PCI_CAP region was resolved
    u8  _pad[2];   // 10: pad to 12
};
_Static_assert(sizeof(struct t_pci_region) == 12, "t_pci_region ABI size 12");
_Static_assert(__builtin_offsetof(struct t_pci_region, offset)  == 0, "t_pci_region.offset @0");
_Static_assert(__builtin_offsetof(struct t_pci_region, length)  == 4, "t_pci_region.length @4");
_Static_assert(__builtin_offsetof(struct t_pci_region, bar)     == 8, "t_pci_region.bar @8");
_Static_assert(__builtin_offsetof(struct t_pci_region, present) == 9, "t_pci_region.present @9");

// A discovered VIRTIO shared-memory region (cfg_type 8 — virtio-gpu hostmem,
// virtio-fs DAX). 64-bit offset/length: the hostmem BAR is the one BAR class
// that outgrows u32 (Warp; GPU-DESIGN.md §6.2). Discovery-only at this ABI:
// mapping a subrange is a separate, explicit act by the device owner.
struct t_pci_shm {
    u64 offset;    // 0:  byte offset within bars[bar]
    u64 length;    // 8:  byte length (offset + length <= bars[bar].size)
    u8  bar;       // 16: which BAR holds it (< 6, present)
    u8  present;   // 17: 1 if this slot holds a discovered region
    u8  shmid;     // 18: the cap's id byte (gpu hostmem = 1, fs DAX = 0)
    u8  _pad[5];   // 19: pad to 24
};
_Static_assert(sizeof(struct t_pci_shm) == 24, "t_pci_shm ABI size 24");
_Static_assert(__builtin_offsetof(struct t_pci_shm, offset)  == 0,  "t_pci_shm.offset @0");
_Static_assert(__builtin_offsetof(struct t_pci_shm, length)  == 8,  "t_pci_shm.length @8");
_Static_assert(__builtin_offsetof(struct t_pci_shm, bar)     == 16, "t_pci_shm.bar @16");
_Static_assert(__builtin_offsetof(struct t_pci_shm, present) == 17, "t_pci_shm.present @17");
_Static_assert(__builtin_offsetof(struct t_pci_shm, shmid)   == 18, "t_pci_shm.shmid @18");

struct t_pci_info {
    struct t_pci_bar    bars[6];     // 0:   the assigned memory BARs
    struct t_pci_region regions[4];  // 144: VIRTIO_PCI_CAP regions, (cfg_type - 1):
                                     //      [0]=COMMON [1]=NOTIFY [2]=ISR [3]=DEVICE
    u32 notify_off_multiplier;       // 192: from the NOTIFY_CFG cap
    u32 intid;                       // 196: swizzled GIC INTID (valid iff intid_valid)
    u8  intid_valid;                 // 200: 1 if the DTB interrupt-map resolved
    u8  bus;                         // 201
    u8  dev;                         // 202
    u8  fn;                          // 203
    u16 virtio_device_id;            // 204
    u8  _pad[2];                     // 206: pad to 208
    struct t_pci_shm shm[2];         // 208: cfg_type 8 regions, discovery order
                                     //      (appended; prior offsets unchanged)
};
_Static_assert(sizeof(struct t_pci_info) == 256, "t_pci_info ABI size 256");
_Static_assert(__builtin_offsetof(struct t_pci_info, bars)    == 0,   "t_pci_info.bars @0");
_Static_assert(__builtin_offsetof(struct t_pci_info, regions) == 144, "t_pci_info.regions @144");
_Static_assert(__builtin_offsetof(struct t_pci_info, notify_off_multiplier) == 192,
               "t_pci_info.notify_off_multiplier @192");
_Static_assert(__builtin_offsetof(struct t_pci_info, intid)       == 196, "t_pci_info.intid @196");
_Static_assert(__builtin_offsetof(struct t_pci_info, intid_valid) == 200, "t_pci_info.intid_valid @200");
_Static_assert(__builtin_offsetof(struct t_pci_info, bus)         == 201, "t_pci_info.bus @201");
_Static_assert(__builtin_offsetof(struct t_pci_info, dev)         == 202, "t_pci_info.dev @202");
_Static_assert(__builtin_offsetof(struct t_pci_info, fn)          == 203, "t_pci_info.fn @203");
_Static_assert(__builtin_offsetof(struct t_pci_info, virtio_device_id) == 204,
               "t_pci_info.virtio_device_id @204");
_Static_assert(__builtin_offsetof(struct t_pci_info, shm)         == 208, "t_pci_info.shm @208");

// SYS_WALK_OPEN's FROM_ROOT sentinel: when passed as the spoor_fd, the
// kernel uses the caller's Territory's root_spoor as the walk source
// instead of looking up a handle. (u64)-1 chosen because hidx_t fds are
// non-negative; the cast is unambiguous.
#define SYS_WALK_OPEN_FROM_ROOT  ((u64)(-1))

// The directory argument of SYS_UNLINK, SYS_RENAME (either side) and SYS_WALK_CREATE
// that says: the name beside it is a WHOLE PATH, 1 .. SYS_OPEN_PATH_MAX bytes,
// absolute or relative to the caller's current directory. The kernel finds the
// directory itself, so the call needs no free handle (IDENTITY-DESIGN 9.3.1, vote
// 216, with the answers for a last component that is the root, "." or "..", or ends
// in '/'). SYS_WALK_CREATE is then mkdir: `omode` 0, `perm` with DMDIR, and it
// answers 0 instead of a handle.
#define SYS_NAME_IS_PATH         ((u64)(-2))
_Static_assert(SYS_NAME_IS_PATH != SYS_WALK_OPEN_FROM_ROOT &&
               SYS_NAME_IS_PATH > 0xFFFFFFFFull,
               "SYS_NAME_IS_PATH is neither the root sentinel nor any handle number");

// SYS_SPAWN_WITH_PERMS perm_flags bits — must mirror the libt / libthyla-rs
// constants. New bits add atomically without an ABI break (a Proc spawned
// by a parent that did not know the new bit behaves identically to today).
//
// SPAWN_PERM_MAY_POST_SERVICE stamps PROC_FLAG_MAY_POST_SERVICE on the
// spawned child (CORVUS-DESIGN.md §6.1). joey grants this to /sbin/corvus
// so corvus may call SYS_POST_SERVICE("corvus") and become the /srv/corvus
// 9P server. NOT a cap because rfork does not propagate it.
#define SPAWN_PERM_MAY_POST_SERVICE  (1u << 0)
// SPAWN_PERM_CONSOLE_TRUSTED (A-4c-2) records the spawned child as the trusted
// login authority -- the target a kernel SAK re-grants the console to
// (proc_set_console_trusted -> g_console_trusted_proc). joey grants this to
// /sbin/corvus. Like every SPAWN_PERM_* bit it is gate-checked at spawn (the
// granting caller must itself be console-attached), so only the console-trust
// chain can designate the SAK re-grant target. NOT a cap (rfork does not
// propagate it).
#define SPAWN_PERM_CONSOLE_TRUSTED   (1u << 1)
// SPAWN_PERM_CONSOLE_OWNER (LS-5) records the spawned child as the console
// OWNER (g_console_owner) -- the Proc that receives the `interrupt` note when
// the human hits Ctrl-C on /dev/cons. This is console-*owner* ("who receives
// Ctrl-C"), strictly DISTINCT from console-*attach* (PROC_FLAG_CONSOLE_ATTACHED
// / SPAWN_PERM_CONSOLE_TRUSTED, the SAK + hostowner-elevation gate, I-27): the
// owner bit NEVER confers attach, so I-27 is untouched. Gated to a
// console-attached granter OR the session factory (PROC_FLAG_SESSION_REGISTRY),
// so trusted /sbin/login -- holding that role from joey -- confers it on the
// session shell `ut`, and no other service poster can. NOT a cap (rfork does not
// propagate it); the child becomes the owner but, lacking the role, cannot
// itself re-designate the owner.
#define SPAWN_PERM_CONSOLE_OWNER     (1u << 2)
// SPAWN_PERM_CONSOLE_RENDERER (G-4; TAPESTRY.md section 18.12 R2-F6) records
// the spawned child as the bound console RENDERER (g_console_renderer) -- the
// single Proc allowed to open the /dev/consdrain + /dev/consfeed pair (Aurora:
// console output rings into the drain it reads; its decoded keyboard input
// enters the LS-8 line discipline via the feed). The THIRD console role, I-27's
// three-role split: it confers NO elevation authority (not attach) and NO
// Ctrl-C-target authority (not owner). Gated NARROW like CONSOLE_TRUSTED --
// console-attach-only, never delegable by a MAY_POST_SERVICE holder (the pair
// reads ALL console output and injects input; only the boot trust anchor may
// designate it). Single-holder: the grant is refused while a live renderer
// holds the role. NOT a cap (rfork does not propagate it).
#define SPAWN_PERM_CONSOLE_RENDERER  (1u << 3)
// SPAWN_PERM_MAY_RAISE_PAGE_BUDGET (CL-5; docs/LLVM-DESIGN.md section 7) stamps
// PROC_FLAG_MAY_RAISE_PAGE_BUDGET on the child: the authority to spawn a child
// whose page_budget EXCEEDS the spawner's own. LOWERING a child's budget needs
// no authority at all (monotonic reduction, the I-2 shape -- a free sandboxing
// primitive), so this bit gates exactly one direction.
//
// Gated like MAY_POST_SERVICE (a console-attached granter OR a Proc that
// already holds the bit) -- the audited #827b one-hop delegation. That shape is
// what lets joey confer it on /sbin/login, login on the session shell, and the
// shell on a build driver, without any of them being console-attached.
//
// A raise is still bounded by proc_page_budget_hard_max() (the user pool,
// B-1a'), so this bit buys a LARGER
// budget, never an unbounded one: the box-cliff protection does not rest on it.
// NOT a cap (rfork does not propagate it) -- but note the BUDGET ITSELF is
// inherited, so a raised child passes its budget to its own children without
// needing this bit. That is deliberate: it is what carries a raise down through
// pouch programs (make, clang) that cannot set a budget themselves.
#define SPAWN_PERM_MAY_RAISE_PAGE_BUDGET (1u << 4)
// SPAWN_PERM_SESSION_HANGUP (arm-6, IDENTITY-DESIGN §9.9.1): make the child a
// NEW session leader (proc_setsid in the spawn thunk -- the leader-guard passes
// post-rfork since the child still carries the parent's pgid; SPAWN_EXT_JOB beside
// this bit is -T_E_INVAL) AND arm
// PROC_FLAG_SESSION_HANGUP on it, so when that leader exits the kernel
// terminates the remaining members of its session, and what else the session started
// (Proc.login_sid; the legate-teardown pattern
// applied to the login session -- proc_become_zombie_locked). This is what
// finally implements A-5 decision (3)'s "no orphaned session Proc": logout
// terminates the user's session so its per-user encrypted-home mount is fully
// released. Gated like MAY_POST_SERVICE (a console-attached granter OR a holder
// of the one-hop bit) -- the login-session-management authority login already
// holds for CONSOLE_OWNER; the terminate reaches the leader's descendants only (a Proc
// could already kill its own), so it confers no cross-authority reach.
// NOT a cap (rfork does not propagate proc_flags), so only the marked leader
// carries the flag.
#define SPAWN_PERM_SESSION_HANGUP    (1u << 5)
#define SPAWN_PERM_SEAT_MANAGER      (1u << 6)
#define SPAWN_PERM_SEAT_SERVICE      (1u << 7)
#define SPAWN_PERM_SEAT_CLIENT       (1u << 8)
// SPAWN_PERM_SEAL ((U) F1, widened by F5; STALK-DESIGN section 5.2 / D8, ARCH 28
// I-39) seals the child against the two ways a same-principal peer could reach
// what it holds: it stamps BOTH PROC_FLAG_NOTRACE (no debug attach) and
// PROC_FLAG_NODUMP (no core dump) before the child's first EL0 instruction --
// the same two bits proc_set_seat_service stamps on a seat service, for the same
// stated reason. It was SPAWN_PERM_NOTRACE until audit round 2 (F5) showed the
// seal covered trace but not dump; renamed and widened before the bit was ever
// pushed. v1.0 has no core dumps, but a future owner-readable dump would reopen
// the reach by another mechanism, and widening a published bit later would be a
// format break.
//
// NOT "for the whole of its life" in the literal sense: rfork publishes the child
// before the thunk runs, so a window exists in which proc_flags is still 0 and the
// child reads as UNSEALED, its parent-copied image included (DEBUG-FS-DESIGN 3.2).
// For a reader admitted by the child's NEW identity it is closed by the lock, not a
// load order: the thunk stamps the seal through proc_seal, under g_proc_table_lock,
// before it publishes that identity, and every /proc reader holds the same lock.
// Stamping before rfork links the child (decision A's mechanism) closes the rest.
//
// What it is for: the /srv connect gate admits a TCB byte service only to a
// CAP_TCB_DIAL holder, and in a login session the per-user home proxy is the
// sole holder. But the proxy runs AS the user (login .identity()s it so the
// coordinator attributes the user's home files to him), so the user's shell is
// the SAME principal -- and devproc_debug_authorized's owner axis admitted an
// owner outright when this seal was written. Without it the shell attached to the
// proxy and drove its live coordinator transport, reaching the SYSTEM store with
// no capability at all: the gate held at the front door and stood open at the
// side one. Since 2026-09-24 the owner axis ALSO requires that the caller's caps
// cover the target's (DEBUG-FS-DESIGN 3.1), which refuses that attach on its own
// because the shell lacks CAP_TCB_DIAL -- so the seal is now the SECOND of two
// independent answers, kept because it is the one that still holds between peers
// of EQUAL authority (a caps-0 native fork of this proxy is covered by every
// same-principal peer, and only the seal could speak to that).
//
// Why spawn-time and not a self-call to SYS_SET_TRACEABLE(0) / SYS_SET_DUMPABLE(0):
// a self-call is racy. It leaves the child attachable between exec and the call,
// and a same-principal Proc that could take that window really exists -- a
// second login, or a backgrounded process left over from a prior session.
// Stamping in the thunk closes the window rather than narrowing it.
//
// Why this bit alone is UNGATED in spawn_perm_grant_check, where every other
// SPAWN_PERM_* is gated: it confers no authority the child does not already
// have. ANY Proc may call SYS_SET_TRACEABLE(0) and SYS_SET_DUMPABLE(0) on itself
// with no capability, so a gate here could only change WHEN the seal arrives,
// never WHETHER it could. The bit strictly REDUCES what may be done to the
// child, so there is nothing to escalate. COUPLING: if either self-call ever
// acquires a gate, this bit needs the same one or it becomes a bypass. NOT a cap
// (rfork does not propagate proc_flags).
#define SPAWN_PERM_SEAL              (1u << 9)
// SPAWN_PERM_MAY_RAISE_THREAD_BUDGET (thread-model C6, ARCH 7.3.5) stamps
// PROC_FLAG_MAY_RAISE_THREAD_BUDGET on the child: the authority to spawn a
// child whose thread budget (SPAWN_EXT_THREADS) exceeds the spawner's own. The
// page-budget bit's rules exactly: gated one-hop (a console-attached granter
// or a holder), a raise still bounded by proc_thread_budget_hard_max(),
// lowering needs no authority, NOT a cap (rfork does not propagate it) though
// the budget itself is inherited.
#define SPAWN_PERM_MAY_RAISE_THREAD_BUDGET (1u << 10)
#define SPAWN_PERM_SESSION_REGISTRY (1u << 11)
#define SPAWN_PERM_ALL               (SPAWN_PERM_MAY_POST_SERVICE | \
                                      SPAWN_PERM_CONSOLE_TRUSTED | \
                                      SPAWN_PERM_CONSOLE_OWNER | \
                                      SPAWN_PERM_CONSOLE_RENDERER | \
                                      SPAWN_PERM_MAY_RAISE_PAGE_BUDGET | \
                                      SPAWN_PERM_SESSION_HANGUP | \
                                      SPAWN_PERM_SEAT_MANAGER | \
                                      SPAWN_PERM_SEAT_SERVICE | \
                                      SPAWN_PERM_SEAT_CLIENT | \
                                      SPAWN_PERM_SEAL | \
                                      SPAWN_PERM_MAY_RAISE_THREAD_BUDGET | \
                                      SPAWN_PERM_SESSION_REGISTRY)
// Derived from the list, as PROC_FLAGS_ALL's check is: the bits are disjoint iff
// the union's popcount is the sum of theirs, so two perms given one bit fail here.
_Static_assert(__builtin_popcount(SPAWN_PERM_ALL) ==
    __builtin_popcount(SPAWN_PERM_MAY_POST_SERVICE) +
    __builtin_popcount(SPAWN_PERM_CONSOLE_TRUSTED) +
    __builtin_popcount(SPAWN_PERM_CONSOLE_OWNER) +
    __builtin_popcount(SPAWN_PERM_CONSOLE_RENDERER) +
    __builtin_popcount(SPAWN_PERM_MAY_RAISE_PAGE_BUDGET) +
    __builtin_popcount(SPAWN_PERM_SESSION_HANGUP) +
    __builtin_popcount(SPAWN_PERM_SEAT_MANAGER) +
    __builtin_popcount(SPAWN_PERM_SEAT_SERVICE) +
    __builtin_popcount(SPAWN_PERM_SEAT_CLIENT) +
    __builtin_popcount(SPAWN_PERM_SEAL) +
    __builtin_popcount(SPAWN_PERM_MAY_RAISE_THREAD_BUDGET) +
    __builtin_popcount(SPAWN_PERM_SESSION_REGISTRY),
    "two SPAWN_PERM_* bits alias");

// A-1a (docs/IDENTITY-DESIGN.md §9.1): sys_spawn_args.identity_flags bits.
// SPAWN_IDENTITY_SET requests that the child be born with the principal_id
// / primary_gid / supp_gids carried in the struct (instead of inheriting
// the parent's identity). FAIL-CLOSED gate: a SET request from a caller
// lacking CAP_SET_IDENTITY is rejected with -1 (never silently inherited).
// Clear -> the child inherits (the default; no cap needed).
#define SPAWN_IDENTITY_SET           (1u << 0)
#define SPAWN_IDENTITY_FLAGS_ALL     (SPAWN_IDENTITY_SET)

// Menagerie build-arc step 5 (docs/MENAGERIE.md §4; ARCH §28 I-34):
// sys_spawn_args.allowance_flags bits. SPAWN_ALLOWANCE_SET requests that the
// child be born with the NARROWED hardware allowance described by the
// t_allowance_desc at allowance_va (instead of inheriting the parent's), so a
// warden-spawned driver may create KObj_MMIO/IRQ/DMA handles ONLY within its
// device's resources. The grant is a NARROWING: the kernel rejects (-1) a
// conferred set not within the *parent's* own allowance (I-2's hardware-axis
// analog -- a broad parent, allowance == NULL, may confer anything; a narrowed
// parent only a subset of its own). Clear -> the child inherits the parent's
// allowance (the default; the as-built broad-server path). No capability is
// required to NARROW (you cannot gain authority by restricting), so this is a
// perm/identity-shaped spawn-time grant, never an rfork-propagated cap bit.
#define SPAWN_ALLOWANCE_SET          (1u << 0)
#define SPAWN_ALLOWANCE_FLAGS_ALL    (SPAWN_ALLOWANCE_SET)

// VIVARIUM V-1b (docs/VIVARIUM.md section 12.1) + Design D (section 13.10):
// sys_spawn_args.pheno_flags bits. SPAWN_PHENO_LINUX declares the child a
// LINUX WORLD at the NAMESPACE level: in the spawn thunk, before EL0, it sets
// TERRITORY_ROOT_PHENO_LINUX on the child's freshly cloned Territory
// (territory_declare_linux), and the child's own image is then decided
// PHENO_LINUX by the same rule every image load uses (phenotype_decide: an
// MPHENO_LINUX crossing OR the resolving Territory's declaration). Because the
// declaration rides the namespace and every image load -- every spawn variant
// and execve -- re-decides from the namespace, the child's execve'd helpers and
// its rfork descendants (territory_clone copies the flag) stay Linux without
// any per-Proc inheritance across exec. This deepened the flag's meaning from
// V-1b's per-Proc stamp (which execve used to carry forward); its value,
// position, and every existing producer's intent ("this container is Linux")
// are unchanged. A phenotype is the ABI of the LOADED IMAGE; rfork preserves
// it (no new image), execve re-decides it.
//
// DELIBERATELY UNGATED -- and that is I-43 doing the work, not an oversight:
// a phenotype confers ABI SHAPE, NEVER AUTHORITY. Every translated call lands
// on the same sys_*_for_proc body, behind the same capability / namespace /
// permission / resource gates, that a native caller reaches. A parent that
// mis-declares its child gains nothing it could not get by spawning a binary
// of its own authorship natively -- the mis-branded child merely decodes its
// own numbers wrong and breaks itself. Contrast every SPAWN_PERM_* bit, which
// DOES confer a role and is therefore gate-checked.
//
// Only SYS_SPAWN_FULL_ARGV carries the declaration (the struct has the field;
// the register-argument spawn variants cannot DECLARE -- section 12.1 rule 3 --
// though since Design D 13.10.6 they too resolve through the pheno-aware
// resolver and decide by the same rule, so a child spawned through one from a
// /viv/bin location, or inside a declared Territory, is Linux by location or by
// inheritance of the clone). The v1.0 producer is `viv`, which sets the bit on a
// container's ENTRYPOINT spawn when the bundle manifest's annotation
// `org.thylacine.phenotype` says "linux"; the diorama spawn passes 0.
#define SPAWN_PHENO_LINUX            (1u << 0)
#define SPAWN_PHENO_FLAGS_ALL        (SPAWN_PHENO_LINUX)

// SYS_SPAWN_FULL_ARGV debug_flags (the birth hold; DEBUG-FS-DESIGN 5f; I-39).
// SPAWN_DEBUG_HELD asks for the child to be held: the spawn returns once the
// child has loaded its image and parked before its first instruction, and the
// child runs nothing until a debugger's `stop` takes the hold over and resumes
// it, or the owner's `start` / an explicit `detach` releases it. A held child
// whose spawner exits first is killed.
//
// UNGATED, for the reason the phenotype is: the hold restricts only the
// spawner's own child and hands it no access to that child -- reading or
// controlling the held child still takes an attach through the I-39 gate.
// Unknown bits are rejected (-1), the unknown-bits rule.
#define SPAWN_DEBUG_HELD             (1u << 0)
#define SPAWN_DEBUG_FLAGS_ALL        (SPAWN_DEBUG_HELD)

// SYS_SPAWN_FULL_ARGV record tails (sys_spawn_args.ext_flags). Each bit says a
// tail follows the 104-byte record in the caller's memory; tails follow in bit
// order, each present iff its bit is set, and the kernel reads none it was not
// told of. The record itself never grows again: the go fork, shared by every
// tree, carries a copy held to each tree's kernel header, so a grown record
// breaks whichever tree it does not match until that tree merges.
//
// SPAWN_EXT_CWD: a struct sys_spawn_ext_cwd names the cwd the child is born
// with. The spawner resolves it as SYS_CHDIR does (STALK-DESIGN 4.3), so a bad
// cwd fails the spawn with chdir's errno and no child exists. Ungated: the cwd
// is a name, re-resolved under the child's own identity at every use.
#define SPAWN_EXT_CWD                (1u << 0)
// SPAWN_EXT_THREADS: a struct sys_spawn_ext_threads sets the child's thread
// budget (ARCH 7.3.5), as page_budget sets its page budget, except that the
// tail's presence is the request: a budget of 0 is EINVAL (clear the bit to
// inherit). At or below the spawner's own needs no authority; above it needs
// PROC_FLAG_MAY_RAISE_THREAD_BUDGET; over proc_thread_budget_hard_max() is
// refused (-1), never clamped.
#define SPAWN_EXT_THREADS            (1u << 1)
// SPAWN_EXT_ENV: a struct sys_spawn_ext_env names the child's WHOLE environment
// (ARCH 9.7; dec-2026-10-28-spawn-env): env_len bytes of NUL-terminated
// "NAME=VALUE" records at env_va, the argv packing. The child's /env holds
// exactly those records, in place of the copy of the spawner's; a later record
// for a name replaces an earlier one, and env_len 0 is an empty environment.
// The spawner's kernel builds the child's group before any child exists, so a
// refusal makes no child: -T_E_2BIG for env_len past SYS_SPAWN_ENV_DATA_MAX, a
// value past ENV_VALUE_MAX or more than ENV_MAX_ENTRIES names; -T_E_INVAL for an
// unterminated block, a record with no '=', or a name /env refuses (empty, at
// least ENV_NAME_MAX bytes, ".", "..", or holding a '/'); -1 for env_flags != 0.
// Ungated: the spawner could write the same variables into its own /env before
// spawning.
#define SPAWN_EXT_ENV                (1u << 2)
// SPAWN_EXT_ACCOUNT: a struct sys_spawn_ext_account names the memory account the child
// is born under, by a KOBJ_ACCOUNT handle of the spawner's own (not a live one of that
// kind: -T_E_BADF) and that account's incarnation (0: -T_E_INVAL; another: -T_E_STALE). No gate: the handle is the authority, and it only ever names a
// descendant of the spawner's account, so the child's budget can only be narrower.
// docs/SHARED-MEMORY-ACCOUNTING.md section 13.
#define SPAWN_EXT_ACCOUNT            (1u << 3)
// SPAWN_EXT_ROOT: a struct sys_spawn_ext_root names the child's root: a directory the
// spawner holds open for reading or to walk from (O_PATH), or none. The child is born with the mounts that can be
// reached from there and with "/" as its cwd. The program is looked up in the spawner's
// namespace, its interpreter, if it names one, in the child's. Refused before any child
// exists: -T_E_BADF for no such handle, -T_E_NOTDIR, -T_E_INVAL together with
// SPAWN_EXT_CWD, for a root_fd beside SPAWN_ROOT_NONE or for both root_flags at once, and
// the errno of a server that will not have that directory walked from. Ungated: the child can only end up with less
// than the spawner has. docs/BROWSER-IPC-DESIGN.md section 10.
#define SPAWN_EXT_ROOT               (1u << 4)
// SPAWN_EXT_JOB: a struct sys_spawn_ext_job names the child's process group, and whether that
// group takes a terminal, both set before anybody can see the child. The group follows
// SYS_SETPGID's rule and the terminal SYS_TTY_SET_FG's, with their errnos, and a refusal
// leaves no child. Ungated beyond them: the spawner could make both calls a moment later.
// -T_E_INVAL beside SPAWN_PERM_SESSION_HANGUP: that child starts a session, and is alone there.
// docs/PTY-DESIGN.md, "A job at birth".
#define SPAWN_EXT_JOB                (1u << 5)
#define SPAWN_EXT_FLAGS_ALL          (SPAWN_EXT_CWD | SPAWN_EXT_THREADS | SPAWN_EXT_ENV | SPAWN_EXT_ACCOUNT | SPAWN_EXT_ROOT | SPAWN_EXT_JOB)

// sys_spawn_ext_job.job_flags. MINT_IF_GONE: when the group to join has no live member left,
// the child leads a new one instead of the spawn failing. FOREGROUND: the child's group
// becomes the foreground group of the terminal tty_fd names.
#define SPAWN_JOB_MINT_IF_GONE       (1u << 0)
#define SPAWN_JOB_FOREGROUND         (1u << 1)
#define SPAWN_JOB_FLAGS_ALL          (SPAWN_JOB_MINT_IF_GONE | SPAWN_JOB_FOREGROUND)

// sys_spawn_ext_root.root_flags. NONE: no root. Every lookup by path is ENOENT, and the child
// is confined. CONFINED: the child has the root that root_fd names, with the mounts that can
// be reached from there, and is confined all the same. It is given no other directory: from
// one on the same device it could cross mounts that its own root does not lead to.
// Confined, for its whole life: it cannot turn a file into code, whatever it opens later;
// SYS_RFORK and SYS_PUTS answer it -T_E_ACCES, and so does SYS_SPAWN_FULL_ARGV for a program
// it can look up at all (the older spawn calls answer every refusal with -1); SYS_WSTAT asks
// for the write right whatever it sets; and it is killed when its parent ends, its last close
// waiting for no server. The threads inside it are its own affair.
#define SPAWN_ROOT_NONE              (1u << 0)
#define SPAWN_ROOT_CONFINED          (1u << 1)
#define SPAWN_ROOT_FLAGS_ALL         (SPAWN_ROOT_NONE | SPAWN_ROOT_CONFINED)

// SYS_SPAWN_FULL_ARGV hardware-allowance descriptor (Menagerie build-arc step
// 5). The warden fills this in user memory and points sys_spawn_args.
// allowance_va at it with SPAWN_ALLOWANCE_SET; the kernel uaccess-copies it,
// validates the counts, gates it against the parent's allowance, and confers
// it on the child Proc before the child enters EL0 (the proc_confer_allowance
// set-once-before-EL0 contract). The mmio[]/irq[] caps mirror the kernel
// struct Allowance's ALLOWANCE_MMIO_MAX / ALLOWANCE_IRQ_MAX (both 8; a
// _Static_assert in kernel/syscall.c pins the equality). A binding ABI type:
// the layout is offset-pinned below.
//
//   mmio[8]      8 x { u64 base; u64 size; }  -- permitted MMIO PA windows
//   mmio_count   u32  -- 0..8; entries [mmio_count..8) ignored
//   irq_count    u32  -- 0..8; entries [irq_count..8) ignored
//   irq[8]       8 x u32                       -- permitted IRQ INTIDs (SPI>=32)
//   dma_max      u64  -- max bytes per KObj_DMA; 0 = no DMA permitted
//   pci_count    u32  -- 0..8; entries [pci_count..8) ignored
//   pci[8]       8 x u32 (packed bus<<16|dev<<8|fn) -- permitted PCI functions
//   _pad_pci     u32  -- explicit tail pad (216 = 8-aligned; no implicit pad)
struct t_hw_window {
    u64 base;
    u64 size;
};

struct t_allowance_desc {
    struct t_hw_window mmio[8];
    u32 mmio_count;
    u32 irq_count;
    u32 irq[8];
    u64 dma_max;
    u32 pci_count;
    u32 pci[8];
    u32 _pad_pci;
};

_Static_assert(sizeof(struct t_allowance_desc) == 216,
               "struct t_allowance_desc is a SYS_SPAWN_FULL_ARGV ABI type "
               "-- pinned at 216 bytes (mmio[8] 128 + mmio_count 4 + "
               "irq_count 4 + irq[8] 32 + dma_max 8 + pci_count 4 + pci[8] 32 "
               "+ _pad_pci 4); no implicit padding");
_Static_assert(__builtin_offsetof(struct t_allowance_desc, mmio) == 0,
               "t_allowance_desc.mmio at ABI offset 0");
_Static_assert(__builtin_offsetof(struct t_allowance_desc, mmio_count) == 128,
               "t_allowance_desc.mmio_count at ABI offset 128");
_Static_assert(__builtin_offsetof(struct t_allowance_desc, irq_count) == 132,
               "t_allowance_desc.irq_count at ABI offset 132");
_Static_assert(__builtin_offsetof(struct t_allowance_desc, irq) == 136,
               "t_allowance_desc.irq at ABI offset 136");
_Static_assert(__builtin_offsetof(struct t_allowance_desc, dma_max) == 168,
               "t_allowance_desc.dma_max at ABI offset 168");
_Static_assert(__builtin_offsetof(struct t_allowance_desc, pci_count) == 176,
               "t_allowance_desc.pci_count at ABI offset 176");
_Static_assert(__builtin_offsetof(struct t_allowance_desc, pci) == 180,
               "t_allowance_desc.pci at ABI offset 180");

// SYS_SRV_PEER result — the kernel-stamped peer identity of a /srv
// connection (CORVUS-DESIGN.md §6.3). The kernel writes one of these to
// the SYS_SRV_PEER out_va buffer. A syscall-ABI type: the layout is
// pinned by the _Static_asserts so a userspace consumer (corvus, at
// P5-corvus-srv-impl-b) decodes a fixed 40-byte record.
//
// A-1a (docs/IDENTITY-DESIGN.md §9.1) appended the identity fields AFTER
// `alive` (24 -> 40 bytes; existing offsets unchanged). principal_id /
// primary_gid are resolved FRESH per query (same walk as caps + alive);
// a dead/reaped peer fail-closes them to PRINCIPAL_NONE / GID_NONE.
struct srv_peer_info {
    u64 stripes;       // @0  peer Proc's identity tag (0 → unidentifiable peer)
    u64 caps;          // @8  peer's live capability set; 0 when alive == 0
    u32 console;       // @16 1 iff the peer is console-attached, else 0
    u32 alive;         // @20 1 iff an ALIVE Proc still carries `stripes`, else 0
    u32 principal_id;  // @24 A-1a: peer's durable identity; NONE when alive == 0
    u32 primary_gid;   // @28 A-1a: peer's primary group; NONE when alive == 0
    u32 flags;         // @32 cfg-3: bit 0 = SRV_PEER_FLAG_CONSOLE_RENDERER
                       //     (the peer holds the LIVE G-4 console-renderer
                       //     role); N-3a-3: bit 1 = SRV_PEER_FLAG_CONSOLE_OWNER
                       //     (the peer's session currently OWNS the console --
                       //     the person at the keyboard, NOCTURNE.md 6.8). Both
                       //     0 when alive == 0. Other bits reserved 0;
                       //     APPEND-ONLY — consumers scan by bit, unknown-clear
                       //     means absent (the AT_HWCAP discipline).
    u32 pid;           // @36 VIVARIUM V-4a-0b: peer's pid; 0 when alive == 0.
                       //     Fills the former A-1a reserved pad -- same size,
                       //     same offsets, so this is an APPEND-in-place, not
                       //     an ABI break (a pre-V-4a consumer read 0 here and
                       //     0 remains the "unknown" value). Rides the same
                       //     alive-gated walk as caps/principal_id, so a dead
                       //     peer fail-closes to 0 rather than reporting a pid
                       //     that a REUSED table entry now owns. The diorama
                       //     needs it to answer /proc/self/* for its caller
                       //     (docs/VIVARIUM.md section 6.6): `stripes` is an
                       //     opaque tag with no userspace pid mapping, so
                       //     without this a 9P server cannot tell WHICH Proc
                       //     is talking to it -- only which principal.
                       //     Disclosure-neutral: /ctl/procs already lists every
                       //     pid to everyone, and the poster gate means the pid
                       //     reaches only the server the peer chose to connect
                       //     to.
};

// cfg-3 (AURORA-CONFIG.md section 3.3): srv_peer_info.flags bits. The
// tapestryd apply-authority gate admits the authority-bearing global ctl
// verbs (`mode`, `clock-rate`, later `chord`/`gaps`) only from a conn
// whose peer carries this LIVE role stamp — resolved in the same
// alive-gated g_proc_table_lock walk as `caps`, against the single-holder
// g_console_renderer; a dead peer fail-closes the whole flags word to 0.
#define SRV_PEER_FLAG_CONSOLE_RENDERER (1u << 0)

// N-3a-3 (NOCTURNE.md 6.8): the peer's session currently OWNS the console (the
// foreground session -- "the person at the keyboard"), from
// proc_console_owner_in_session on the alive-gated peer walk. Distinct from the
// `console` field, which is console-ATTACHMENT (I-27 corvus-only). nocturned's
// sink-authority gate reads this so the console-owner session can set the
// volume with no clearance; a dead peer fail-closes the whole flags word to 0.
#define SRV_PEER_FLAG_CONSOLE_OWNER (1u << 1)

_Static_assert(sizeof(struct srv_peer_info) == 40,
               "struct srv_peer_info is a SYS_SRV_PEER ABI type — pinned "
               "at 40 bytes (A-1a appended principal_id + primary_gid + "
               "flags + _reserved after the live `alive` field), naturally "
               "aligned with no implicit padding");
_Static_assert(__builtin_offsetof(struct srv_peer_info, stripes) == 0,
               "srv_peer_info.stripes at ABI offset 0");
_Static_assert(__builtin_offsetof(struct srv_peer_info, caps) == 8,
               "srv_peer_info.caps at ABI offset 8");
_Static_assert(__builtin_offsetof(struct srv_peer_info, console) == 16,
               "srv_peer_info.console at ABI offset 16");
_Static_assert(__builtin_offsetof(struct srv_peer_info, alive) == 20,
               "srv_peer_info.alive at ABI offset 20");
_Static_assert(__builtin_offsetof(struct srv_peer_info, principal_id) == 24,
               "srv_peer_info.principal_id at ABI offset 24 (after alive@20)");
_Static_assert(__builtin_offsetof(struct srv_peer_info, primary_gid) == 28,
               "srv_peer_info.primary_gid at ABI offset 28");
_Static_assert(__builtin_offsetof(struct srv_peer_info, flags) == 32,
               "srv_peer_info.flags at ABI offset 32");
_Static_assert(__builtin_offsetof(struct srv_peer_info, pid) == 36,
               "srv_peer_info.pid at ABI offset 36 (VIVARIUM V-4a-0b: fills the "
               "former A-1a _reserved pad in place -- same size, same offsets, "
               "so 0 stays the 'unknown' value a pre-V-4a consumer read there)");
_Static_assert(sizeof(struct srv_peer_info) == 40,
               "srv_peer_info stays 40 bytes across the V-4a-0b pid append -- "
               "the libt / libthyla-rs mirrors are pinned to the same size, and "
               "a growth here silently overflows every caller's stack buffer "
               "(the #100 t_stat lesson: a per-mirror size assert proves only "
               "THAT mirror's size, never that it matches the kernel's).");

// SYS_FSTAT result — the Thylacine-native file metadata record (P6-pouch-
// stratumd-boot sub-chunk 16b-gamma). Plan-9-shaped at the core (qid carries
// the 9P identity verbatim), POSIX-shaped at the surface (mode + size +
// timestamps) so pouch's fstat() implementation can fill musl's
// arch-specific `struct stat` from this without a Linux-shaped intermediate.
//
// 88 bytes, naturally aligned; the _Static_asserts pin every field offset
// so a userspace consumer (libt, pouch's fstat patch, libthyla-rs) decodes a
// fixed record. A-2a (IDENTITY-DESIGN.md §9.5) appended uid + gid AFTER the
// 72-byte 16b-gamma tail (existing offsets unchanged), the durable owner +
// group the kernel rwx layer (A-2d) reads; #100 appended devno at 80. There is
// no reserved tail today; a
// further field add extends the record again (every consumer rebuilds in
// lockstep -- no persistent on-disk consumer of this ABI exists). devramfs
// reports PRINCIPAL_SYSTEM / GID_SYSTEM (the boot FS is system-owned); dev9p
// reports the server's Rgetattr uid/gid verbatim.
struct t_stat {
    u64 size;            // 0: file size in bytes
    u64 qid_path;        // 8: 9P qid.path (unique within Dev — inode-ish)
    u64 atime_sec;       // 16: access time (epoch seconds; v1.0 = 0)
    u64 mtime_sec;       // 24: modify time (epoch seconds; v1.0 = 0)
    u64 ctime_sec;       // 32: change time (epoch seconds; v1.0 = 0)
    u32 mode;            // 40: POSIX mode bits (S_IFREG|0644 typical)
    u32 nlink;           // 44: link count (1 for regular files at v1.0)
    u32 qid_vers;        // 48: 9P qid.vers (version counter; v1.0 = 0)
    u8  qid_type;        // 52: 9P qid.type (QTFILE / QTDIR / ...)
    u8  _pad_qid[3];     // 53: padding to align blksize
    u32 blksize;         // 56: preferred I/O size hint
    u32 _pad_blksize;    // 60: padding to align blocks
    u64 blocks;          // 64: count of 512-byte blocks
    u32 uid;             // 72: A-2a owner principal-id (PRINCIPAL_SYSTEM/NONE/real)
    u32 gid;             // 76: A-2a owning group (GID_SYSTEM/NONE/real)
    u64 devno;           // 80: #100 -- per-instance device number (Plan 9 Chan.dev /
                         //     POSIX st_dev): the mount/session identity that makes a
                         //     qid.path unambiguous ACROSS datasets. A single-instance
                         //     Dev has one of its own; dev9p mints one per attach
                         //     session (spoor_next_devno), inherited by walked/cloned
                         //     descendants. Consumers key file identity on (devno,
                         //     qid.path) -- e.g. gopls robustio FileID. 64 bits since
                         //     devno-u64, over the old _pad_dev at 84: the minter
                         //     never wraps, so the pair stays an identity, and a
                         //     reader of the low 32 bits at 80 sees what it always did.
};

_Static_assert(sizeof(struct t_stat) == 88,
               "struct t_stat is a SYS_FSTAT/SYS_STAT ABI type — pinned at 88 bytes "
               "(A-2a appended u32 uid+gid -> 80; #100 appended u32 devno+pad -> 88; "
               "devno-u64 widened devno over the pad, still 88). "
               "EVERY mirror (libt, libthyla-rs, pouch patches 0010/0019/0021/0024, the go-thylacine "
               "syscall.Stat_t) MUST grow in lockstep: the kernel writes sizeof(88) "
               "bytes into the caller's buffer, so a mirror left at 80 overflows it.");
_Static_assert(__builtin_offsetof(struct t_stat, size)      ==  0, "t_stat.size at ABI offset 0");
_Static_assert(__builtin_offsetof(struct t_stat, qid_path)  ==  8, "t_stat.qid_path at ABI offset 8");
_Static_assert(__builtin_offsetof(struct t_stat, atime_sec) == 16, "t_stat.atime_sec at ABI offset 16");
_Static_assert(__builtin_offsetof(struct t_stat, mtime_sec) == 24, "t_stat.mtime_sec at ABI offset 24");
_Static_assert(__builtin_offsetof(struct t_stat, ctime_sec) == 32, "t_stat.ctime_sec at ABI offset 32");
_Static_assert(__builtin_offsetof(struct t_stat, mode)      == 40, "t_stat.mode at ABI offset 40");
_Static_assert(__builtin_offsetof(struct t_stat, nlink)     == 44, "t_stat.nlink at ABI offset 44");
_Static_assert(__builtin_offsetof(struct t_stat, qid_vers)  == 48, "t_stat.qid_vers at ABI offset 48");
_Static_assert(__builtin_offsetof(struct t_stat, qid_type)  == 52, "t_stat.qid_type at ABI offset 52");
_Static_assert(__builtin_offsetof(struct t_stat, blksize)   == 56, "t_stat.blksize at ABI offset 56");
_Static_assert(__builtin_offsetof(struct t_stat, blocks)    == 64, "t_stat.blocks at ABI offset 64");
_Static_assert(__builtin_offsetof(struct t_stat, uid)       == 72, "t_stat.uid at ABI offset 72 (A-2a)");
_Static_assert(__builtin_offsetof(struct t_stat, gid)       == 76, "t_stat.gid at ABI offset 76 (A-2a)");
_Static_assert(__builtin_offsetof(struct t_stat, devno)     == 80, "t_stat.devno at ABI offset 80 (#100)");
_Static_assert(sizeof(((struct t_stat *)0)->devno)          ==  8, "t_stat.devno is 64 bits (devno-u64, in place over _pad_dev)");

// 8a-1b-gamma-2 (I-39; docs/DEBUG-FS-DESIGN.md 4.5): the /proc/<pid>/regs read/
// write format -- the saved EL0 GPR frame in the Linux arm64 `user_pt_regs`
// layout, so the dlv arm64 backend maps it directly. `pstate` (SPSR_EL1) is
// READ-ONLY on a write: an arbitrary SPSR could eret the target to EL1 (privilege
// escalation), so the kernel keeps the saved SPSR and ignores this field on
// write (step-related SPSR.SS is 8a-2). `pc` = ELR_EL1 (the resume PC), `sp` =
// SP_EL0. Read reflects the live saved frame.
struct t_user_regs {
    u64 regs[31];   // x0..x30 (x30 = lr)
    u64 sp;         // SP_EL0
    u64 pc;         // ELR_EL1 (resume PC)
    u64 pstate;     // SPSR_EL1 (READ-ONLY on write -- privilege guard)
};
_Static_assert(sizeof(struct t_user_regs) == 272,
               "struct t_user_regs is the /proc/<pid>/regs ABI (Linux user_pt_regs): "
               "31*8 GPR + sp + pc + pstate = 272 bytes");
_Static_assert(__builtin_offsetof(struct t_user_regs, sp)     == 248, "t_user_regs.sp at ABI offset 248");
_Static_assert(__builtin_offsetof(struct t_user_regs, pc)     == 256, "t_user_regs.pc at ABI offset 256");
_Static_assert(__builtin_offsetof(struct t_user_regs, pstate) == 264, "t_user_regs.pstate at ABI offset 264");

// /proc/<pid>/fpregs -- the saved FP/SIMD state (V0..V31 + FPSR + FPCR), the
// Linux arm64 `user_fpsimd_state` core (minus its reserved tail). All fields are
// user-writable (no privilege bits).
struct t_user_fpregs {
    u8  vregs[512]; // V0..V31 (32 x 16 B Q-reg payloads)
    u32 fpsr;
    u32 fpcr;
};
_Static_assert(sizeof(struct t_user_fpregs) == 520,
               "struct t_user_fpregs is the /proc/<pid>/fpregs ABI: 512 V-reg bytes "
               "+ FPSR + FPCR = 520 bytes");
_Static_assert(__builtin_offsetof(struct t_user_fpregs, fpsr) == 512, "t_user_fpregs.fpsr at ABI offset 512");
_Static_assert(__builtin_offsetof(struct t_user_fpregs, fpcr) == 516, "t_user_fpregs.fpcr at ABI offset 516");

// 8a-1b-gamma-3 (I-39; docs/DEBUG-FS-DESIGN.md 4.5/4.6): the /proc/<pid>/kregs
// READ-ONLY format -- a stopped thread's saved KERNEL-side callee-saved GP frame
// (from t->ctx). It is the input to the unified kernel stack walk
// (/proc/<pid>/kstack: fp + lr feed the frame-pointer chain) AND carries
// tpidr_el0, the EL0 TLS base dlv reads to recover the Go `g` (DEBUG-FS 4.5).
// Callee-saved-only (x19..x28 + fp/lr/sp) because those are exactly what
// cpu_switch_context preserves; the caller-saved x0..x18 are not saved across a
// switch (the EL0-frame copies live in /proc/<pid>/regs). ttbr0 is DELIBERATELY
// omitted (a kernel pgtable PA + ASID -- an info-leak with no debug value). No
// writable path (0400): the kernel-side frame is inspected, never edited.
//
// I-16: the kernel half (x[], fp, lr, sp) is raw slid kernel state -- a debug-parked
// thread's lr minus its link address is the KASLR slide -- so it is filled only for a
// CAP_DEBUG/CAP_HOSTOWNER reader; the owner axis reads those fields as zero and gets
// tpidr_el0 alone. For the dump seal the file is image (tpidr_el0 is an EL0 register
// the Proc holds): a NODUMP-sealed target refuses the read.
//
// The field offsets deliberately mirror struct Context's GP region (context.h:
// fp@80, lr@88, sp@96, tpidr_el0@104) so the build is a verbatim copy.
struct t_kernel_regs {
    u64 x[10];      // x19..x28 (AAPCS64 callee-saved)
    u64 fp;         // x29 (kernel frame pointer -- the kstack-walk start)
    u64 lr;         // x30 (kernel resume PC -- the walk's frame 0)
    u64 sp;         // kernel SP
    u64 tpidr_el0;  // EL0 TLS base (dlv reads the Go g from here)
};
_Static_assert(sizeof(struct t_kernel_regs) == 112,
               "struct t_kernel_regs is the /proc/<pid>/kregs ABI: 10 callee-saved "
               "GP (x19..x28) + fp + lr + sp + tpidr_el0 = 14*8 = 112 bytes");
_Static_assert(__builtin_offsetof(struct t_kernel_regs, fp)        == 80,  "t_kernel_regs.fp at ABI offset 80");
_Static_assert(__builtin_offsetof(struct t_kernel_regs, lr)        == 88,  "t_kernel_regs.lr at ABI offset 88");
_Static_assert(__builtin_offsetof(struct t_kernel_regs, sp)        == 96,  "t_kernel_regs.sp at ABI offset 96");
_Static_assert(__builtin_offsetof(struct t_kernel_regs, tpidr_el0) == 104, "t_kernel_regs.tpidr_el0 at ABI offset 104");

// SYS_LSEEK whence values (P6-pouch-stratumd-boot sub-chunk 16b-gamma).
// Mirror POSIX SEEK_SET / SEEK_CUR / SEEK_END but stay namespaced so
// the kernel ABI never depends on a libc header. The libt + pouch arms
// surface the standard POSIX names on top of these.
#define T_SEEK_SET  0
#define T_SEEK_CUR  1
#define T_SEEK_END  2

// POSIX-shaped mode bits used in struct t_stat.mode. Subset that v1.0
// devs actually populate (regular file / directory / character device /
// FIFO); kept inline rather than pulling in a POSIX header so the kernel
// does not learn a libc.
#define T_S_IFMT    0170000u
#define T_S_IFREG   0100000u
#define T_S_IFDIR   0040000u
#define T_S_IFCHR   0020000u
// main#96 / aux#148: pipes. POSIX requires fstat(2) on a pipe fd to succeed
// and report S_IFIFO; before this, devpipe had no .stat_native at all, so
// fstat on a pipe returned -1 and any program that treats that as fatal died.
// Both branches hit it independently, through different consumers -- clang's
// FixupStandardFileDescriptors, musl's stdio (which chooses its buffering mode
// from exactly this), and viv's endow-my-container's-stdio check. The pouch
// boundary-line passes t_stat.mode straight through to st_mode, so this value
// must stay POSIX S_IFIFO (0010000) for S_ISFIFO to work.
#define T_S_IFIFO   0010000u
// DISTRO D-1: symlinks. Reported by a lstat-shaped stat (the resolver's
// STALK_NOFOLLOW path) on a link's own record, so `S_ISLNK(st.st_mode)` works
// across the pouch boundary-line -- which is what `ls -l` and every
// tree-walker branch on. The dev9p mapper derives it from the 9P qid's
// P9_QTSYMLINK bit when the server's Tgetattr mode does not already carry it;
// the value must stay POSIX S_IFLNK (0120000).
#define T_S_IFLNK   0120000u
// A socket's data or listen file, for a Dev that serves one (netd). Fstat's type
// is how the kernel knows a read of it may wait for a peer (ARCH 8.8.3).
#define T_S_IFSOCK  0140000u

// SYS_NOTE_DISPOSE's dispositions and flags (ARCH 8.8.3). The row's mask rides in the
// flags word, so no register is read that a caller with no mask left unset.
#define NOTE_DISP_DEFAULT    0u
#define NOTE_DISP_IGNORE     1u
#define NOTE_DISP_CAUGHT     2u
#define NOTE_DISP_RESTART    1u
#define NOTE_DISP_RESETHAND  2u
#define NOTE_DISP_NODEFER    4u
#define NOTE_DISP_FLAGS      (NOTE_DISP_RESTART | NOTE_DISP_RESETHAND | NOTE_DISP_NODEFER)
#define NOTE_DISP_MASK_SHIFT 16u
#define NOTE_DISP_MASK(m)    ((u64)(m) << NOTE_DISP_MASK_SHIFT)

// SYS_NOTE_WAIT's forms, and a take word's rows of the tty family.
#define NOTE_WAIT_SUSPEND    0u
#define NOTE_WAIT_TAKE       1u
#define NOTE_WAIT_POLL       2u
#define NOTE_WAIT_PENDING    3u
#define NOTE_TAKE_TTY_WINCH  (1ull << 16)
#define NOTE_TAKE_TTY_SUSP   (1ull << 17)
#define NOTE_TAKE_TTY_CONT   (1ull << 18)
#define NOTE_TAKE_TTY_QUIT   (1ull << 19)
#define NOTE_TAKE_TTY_HUP    (1ull << 20)
#define NOTE_TAKE_TTY_TTIN   (1ull << 21)

// SYS_WSTAT valid-mask bits (A-2a; IDENTITY-DESIGN.md §9.5). Which of the
// (mode, uid, gid, size, times) arguments the kernel applies. Chosen to
// equal the 9P Tsetattr P9_SETATTR_* bit values so
// dev9p_wstat_native maps the mask with no translation; the equality is
// pinned by a _Static_assert in dev9p.c (the only TU that sees both).
// Userspace chmod() sets T_WSTAT_MODE; chown() sets T_WSTAT_UID |
// T_WSTAT_GID (or just one); ftruncate() sets T_WSTAT_SIZE (Go Stage 5);
// utimensat() sets the time bits (G12).
// SIZE is a CONTENT axis: it additionally requires RIGHT_WRITE on the fd
// (POSIX ftruncate needs a write-opened fd), unlike the #47 kind-gate-only
// metadata axes.
#define T_WSTAT_MODE   (1u << 0)
#define T_WSTAT_UID    (1u << 1)
#define T_WSTAT_GID    (1u << 2)
#define T_WSTAT_SIZE   (1u << 3)
// The times, as 9P2000.L's Tsetattr has them: ATIME / MTIME set that time to
// the file server's clock; with ATIME_SET / MTIME_SET as well, to the value
// x6 points at. A _SET bit alone is EINVAL. Bit 6, the wire's CTIME, stays
// reserved: ctime is the server's to stamp.
#define T_WSTAT_ATIME      (1u << 4)
#define T_WSTAT_MTIME      (1u << 5)
#define T_WSTAT_ATIME_SET  (1u << 7)
#define T_WSTAT_MTIME_SET  (1u << 8)
#define T_WSTAT_TIMES  (T_WSTAT_ATIME | T_WSTAT_MTIME | \
                        T_WSTAT_ATIME_SET | T_WSTAT_MTIME_SET)
#define T_WSTAT_VALID  (T_WSTAT_MODE | T_WSTAT_UID | T_WSTAT_GID | \
                        T_WSTAT_SIZE | T_WSTAT_TIMES)

// Permission bits a SYS_WSTAT mode may carry (the 9 rwx bits). setuid/setgid/
// sticky (07000) + any bit outside 0777 are rejected -- setuid is explicitly
// unsupported (IDENTITY-DESIGN.md §S5; the kernel never honors a setuid bit).
#define T_WSTAT_MODE_MASK  0777u

// SYS_GETRANDOM flags.
#define GRND_NONBLOCK    1u

// Maximum aname length per SYS_ATTACH_9P call. The aname is a server-
// side path or capability string (typically short — "/", "tcp!host!port",
// "pool/data"). 256 bytes is generous.
#define SYS_ATTACH_ANAME_MAX  256u

// SYS_ATTACH_9P_SRV flags (x4). SYS_ATTACH_9P_LOOSE = the B1 per-attach
// I-38 opt-in (user-voted option B, 2026-07-11; docs/chase/B1-VOTE.md +
// the ARCH I-38 row): the mounter asserts the single-writer premise for
// THIS attach, and the minted client's cached-opens serve full hint hits
// without the per-open wire revalidation (first touch / any hint miss
// still wires; strict clients byte-unchanged). Unknown bits reject.
#define SYS_ATTACH_9P_LOOSE   0x1u
// SYS_ATTACH_9P (x5): the identity cape (IDENTITY-DESIGN 3.2, HAUL-DESIGN 4.7;
// operator vote 2026-09-23, "mounter owns"). The session reports the ATTACHING
// principal as every file's owner and its primary gid as the group, with the
// server's per-file mode kept; the Tattach names no user, a create sends gid
// (u32)-1, and chown/chgrp are refused. For a server whose ids are not
// Thylacine principals. SYS_ATTACH_9P_SRV refuses the bit: over /srv the cape
// is the poster's decision (DMSRVCAPE), never the attacher's.
#define SYS_ATTACH_9P_CAPE    0x2u
// SYS_ATTACH_9P (x5): the remote declaration (LR-1, HAUL-DESIGN 4.8; operator
// vote 2026-09-24). The attacher states that the session's transport leaves
// the machine, and /proc/<pid>/ns ends the line of every mount sourced from the
// session in " remote". It grants nothing. The one decision that reads it
// narrows: the resolver contains a symlink the session serves beneath the
// mount it was reached through (DISTRO 4.6); no check, cache or exec decision
// consults it. SYS_ATTACH_9P_SRV refuses the bit: over /srv the poster
// declares (DMSRVREMOTE), as with the cape.
#define SYS_ATTACH_9P_REMOTE  0x4u

// Maximum bytes one step of SYS_READ / SYS_WRITE / SYS_PREAD / SYS_PWRITE
// stages. A longer call goes on in further steps (spoor_rw_user).
//
// CF-3 A lifted this from 4096 to 128 KiB: the 4 KiB stack scratch was
// the binding constraint on every bulk read RPC -- 67% of a go build's
// Treads were exactly-4096 userspace chunks against a 32 KiB negotiated
// msize (the CF3 Tread-stream measurement), i.e. the transport frame was
// never the limit, the syscall bounce was. Ops above SYS_RW_STACK bounce
// through a transient kmalloc (freed before return; degrades to the
// stack tier on allocation failure -- memory pressure shortens an op,
// never fails it). 128 KiB is sized for the CF-3 transport lift (the
// Stratum server's msize default); the negotiated msize still clamps a
// single RPC's payload until that lands.
#define SYS_RW_MAX  (128u * 1024u)

// The stack-bounce bound: byte-I/O ops <= this stay on the 4 KiB kernel-
// stack scratch (no allocation on the metadata-storm path). SYS_READDIR
// and SYS_GETRANDOM keep THIS as their per-call bound (their handlers
// stack-allocate the scratch; the scrub arm additionally REJECTS oversize
// per RW-3 R2-F1 rather than capping). Matches PIPE_BUF_SIZE.
#define SYS_RW_STACK  4096u

// Maximum binary name length for SYS_SPAWN. Most callers pass short
// devramfs/`/bin` names, but the on-device Go toolchain (Stage 4c) execs
// absolute tool paths (`/goroot/pkg/tool/thylacine_arm64/compile`) and
// $WORK-relative output paths, so 256 bytes accommodates a deep namespace
// path. Bounds the kernel-stack `name[]` scratch (257 bytes — small).
#define SYS_SPAWN_NAME_MAX  256u

// Maximum ELF blob size for SYS_SPAWN. v1.0 userspace binaries that
// stay near the cap: /pouch-hello-sodium = 276848 bytes at sub-chunk 14
// (libsodium ed25519 + chacha20-poly1305 + SHA-256 + BLAKE2b pulled in
// from libsodium.a). stratumd (sub-chunk 16) will pull in libsodium too
// and is expected to land around 600-800 KiB. kmalloc routes >2 KiB
// requests through alloc_pages so larger sizes just allocate more pages
// — no algorithmic cost — bounded by MAX_ORDER (1 GiB).
#define SYS_SPAWN_BLOB_MAX  1048576u

// Maximum number of fds that can be inherited via SYS_SPAWN_WITH_FDS
// per call. 16 is generous for the v1.0 use case (joey passes 2 to
// stratumd-stub; future per-user stratumd takes 2-3). Bounds the
// kernel-stack scratch for the fd-list copy.
#define SYS_SPAWN_MAX_FDS   16u

// Maximum argc for SYS_SPAWN_FULL_ARGV. Raised from 16 (the original
// stratumd-CLI sizing) to 512 for the on-device Go toolchain (Stage 4c):
// `go build` execs `compile` with one argv entry per source file plus its
// flags, and the widest stdlib package (runtime/arm64) is ~200 .go+.s
// files. 512 leaves headroom. Bounds the argv-pointer array in
// exec_build_init_stack ((argc+1)*8 = ~4 KiB at 512).
#define SYS_SPAWN_ARGV_MAX  512u

// Maximum total bytes of the argv buffer for SYS_SPAWN_FULL_ARGV (the
// concatenated NUL-terminated strings). Raised from 4 KiB to 64 KiB for the
// Go toolchain: a runtime compile passes ~200 $WORK-relative source paths
// (~50 B each) ≈ 25 KiB + flags. The kernel copies it via kmalloc (the
// handler's buffer is heap, NOT a kernel-stack array — the 16 KiB kstack
// could not hold 64 KiB), and the System V init frame (structured + the
// strings region, ≤ ~68 KiB) sits at the top of the 8 MiB user stack
// (EXEC_USER_STACK_SIZE; 1 MiB until B-1b) with all but that to spare.
#define SYS_SPAWN_ARGV_DATA_MAX  65536u

// Maximum bytes of the SPAWN_EXT_ENV tail's records. It is the bound exec holds
// a child's environment to when it projects /env onto the new image's stack
// (EXEC_ENV_DATA_MAX; syscall.c asserts the two equal), so the tail admits no
// environment the child could not be exec'd with.
#define SYS_SPAWN_ENV_DATA_MAX   32768u

// Maximum single-component name length for SYS_WALK_OPEN. Matches the
// Plan 9 + 9P2000.L practical cap for a single path element; bounds the
// kernel-stack scratch + the per-byte uaccess loop. 255 = the Linux
// NAME_MAX / 9P2000.L-conventional per-component bound (the wire codec's
// s16 cap is larger). The original 64 was sized for the bringup probes'
// short server-stamped names and silently broke every content-addressed
// name: the Go build cache's 66-char entry basenames (64-hex + "-a")
// EINVAL'd at the stalk component check, so /go-cache could neither read
// the baked entries nor persist device-written ones (#36 -- the total
// GOCACHE miss; cmd/go treats every cache error as a silent best-effort
// miss). Per-site cost: the [MAX+1] kernel-stack scratches grow 65 -> 256
// bytes (at most two live at once, in rename).
#define SYS_WALK_OPEN_NAME_MAX  255u

// Maximum full-path length for SYS_OPEN (stalk-1). Bounds the kernel-stack
// path scratch + the per-byte uaccess copy. A path is at most STALK_MAX_DEPTH
// components, each <= SYS_WALK_OPEN_NAME_MAX, plus separators; 1024 comfortably
// covers v1.0 absolute paths (/var/lib/corvus, /home/<user>/...).
#define SYS_OPEN_PATH_MAX  1024u

// Permitted omode bits for SYS_WALK_OPEN. Plan 9 modes: OREAD=0,
// OWRITE=1, ORDWR=2, OEXEC=3 (low 2 bits) plus the OTRUNC modifier
// (0x10). Phase 5+ may extend (ORCLOSE=0x40, OEXCL=0x1000) as callers
// materialize -- NOT 0x20, which D-1 took for SYS_WALK_OPEN_NOFOLLOW below.
// Any bit outside this mask → -1.
//
// FS-delta (IDENTITY-DESIGN.md §9.4): SYS_WALK_OPEN_OPATH = 0x80 is the
// Linux-O_PATH / Plan-9-walk equivalent -- walk to the component but do
// NOT Tlopen it, returning a NON-OPENED, walkable KObj_Spoor. 9P forbids
// Twalk from an OPENED fid, so a normally-opened handle is NOT a valid
// base for creating/walking/renaming/unlinking/fsync'ing CHILDREN; an
// O_PATH handle IS (and is a valid SYS_CHROOT target). When set, the
// access bits are ignored (the handle carries no byte-I/O open).
#define SYS_WALK_OPEN_OPATH        0x80u
// ARCH 8.8.3 (operator vote 20, 2026-11-03): this open's wait for the peer is one a
// caught note may interrupt, returning -T_E_INTR, and SA_RESTART may re-issue it.
// Pouch sets it on the one open that waits for a peer (accept's listen, connect's
// data). SYS_OPEN only, and only on a Proc whose table governs; stripped before
// anything sees it. Outside SYS_WALK_OPEN_OMODE_VALID, so every other open refuses
// it. A regular open stays uninterruptible.
#define SYS_WALK_OPEN_OINTR        0x2000u
// D-1 (DISTRO.md section 4.3): do NOT follow a symlink at the path's FINAL
// component -- the Linux O_NOFOLLOW / lstat-shape resolution flag. Consumed by
// SYS_OPEN (threaded into the resolver as STALK_NOFOLLOW; the bit is STRIPPED
// before the omode reaches Dev.open, so no server sees it). Composable with
// OPATH (the Linux O_PATH|O_NOFOLLOW open-the-link-itself idiom: the returned
// navigation handle IS the link; SYS_FSTAT on it reports the link's own
// metadata -- the native lstat emulation). Without OPATH, a final symlink
// answers -T_E_LOOP (a symlink cannot be byte-opened). A trailing slash on the
// path overrides the flag (POSIX 4.13).
//
// SYS_WALK_OPEN always resolves as if the bit were set: its name is one component
// and a link there is never followed. Without OPATH it is -T_E_LOOP, never an open
// of the link itself: the DAC check on such an open would read the LINK's mode --
// 0777 by POSIX convention, so it passes for everyone. SYS_WALK_CREATE does still ignore it: a created child is
// never a symlink (there is no create-a-link mode), so the flag is vacuous
// there by construction rather than by omission.
//
// The bit is STRIPPED before the omode reaches Dev.open / Dev.create on every
// path, so no server and no Spoor.mode ever sees it.
#define SYS_WALK_OPEN_NOFOLLOW     0x20u
// The valid omode bit set: access(0x3) + OTRUNC(0x10) + NOFOLLOW(0x20) +
// OAPPEND(0x40) + OPATH(0x80). Bit 0x40 (OAPPEND) joined at the git chunk
// (VIVARIUM.md 6.27); the OAPPEND _Static_assert below pins it inside this mask.
#define SYS_WALK_OPEN_OMODE_VALID  0xF3u

// The OTRUNC modifier the comment above names, given its symbol so the strips
// in the create core reference the ABI value by meaning rather than literal
// (the value is pinned inside SYS_WALK_OPEN_OMODE_VALID's bit 4 regardless).
#define SYS_WALK_OPEN_OTRUNC       0x10u
// The git chunk (VIVARIUM.md section 6.27): the APPEND modifier. dev9p passes it
// to the 9P Tlopen as O_APPEND, and Stratum enforces the append server-side --
// each Twrite to an O_APPEND fid writes at the file's current EOF (server.c
// h_write). The kernel gains NO append MODE: its write path and its cursor are
// unchanged, and the FS does the positioning (the append face of "the
// filesystem is the OS"). Bit 0x40 is Thylacine's own; Plan 9's 0x40 (ORCLOSE)
// is not implemented here, so there is no collision of MEANING, only of value.
#define SYS_WALK_OPEN_OAPPEND      0x40u
_Static_assert(SYS_WALK_OPEN_OAPPEND == 0x40u &&
               (SYS_WALK_OPEN_OMODE_VALID & SYS_WALK_OPEN_OAPPEND) != 0,
               "SYS_WALK_OPEN_OAPPEND must be a bit inside SYS_WALK_OPEN_OMODE_VALID");
_Static_assert((SYS_WALK_OPEN_OMODE_VALID & SYS_WALK_OPEN_OINTR) == 0,
               "only SYS_OPEN's handler admits SYS_WALK_OPEN_OINTR");
// #50 (VIVARIUM.md section 6.24): the EXCLUSIVE-create modifier, at the value
// the comment above pre-reserved for it. Meaningful ONLY to SYS_OPEN_CREATE
// (create-first, once; an existing leaf answers -T_E_EEXIST -- atomic at the
// server, the lockfile primitive). SYS_WALK_OPEN / SYS_OPEN / SYS_WALK_CREATE
// do not admit it: their masks are unchanged, so the bit arrives there as an
// invalid-omode reject, never a silent drop.
#define SYS_WALK_OPEN_OEXCL        0x1000u
// SYS_OPEN_CREATE's omode envelope: access bits + OTRUNC + NOFOLLOW + OEXCL.
// OPATH is deliberately absent (a navigation handle cannot want creation) --
// its bit here is a loud -T_E_INVAL.
#define SYS_OPEN_CREATE_OMODE_VALID \
    ((SYS_WALK_OPEN_OMODE_VALID & ~SYS_WALK_OPEN_OPATH) | SYS_WALK_OPEN_OEXCL)

// SYS_WALK_CREATE perm: the Plan 9 perm word. Low 9 bits are the POSIX
// rwxrwxrwx mode; the DMDIR bit selects directory creation. All other Plan 9
// DM* bits (DMAPPEND 0x40000000, DMEXCL 0x20000000, DMTMP 0x04000000, ...) are
// reserved 0 at v1.0 -- a perm with any bit outside SYS_WALK_CREATE_PERM_VALID
// is rejected with -1 (so a future bit cannot be silently ignored).
#define SYS_WALK_CREATE_DMDIR       0x80000000u
// DMSRVBYTE (Thylacine extension; stalk-3b, STALK-DESIGN.md §5.3 / D6): on a
// CREATE against a /srv directory (a devsrv root), this perm bit posts the new
// service in BYTE mode; its absence posts 9P mode (the Plan 9 DM* perm-bit
// idiom -- mode-of-the-service is an attribute, not an open intent). Bit 25 is
// unused by Plan 9's standard DM set (DMDIR/DMAPPEND/DMEXCL/DMMOUNT/DMAUTH/
// DMTMP occupy the top six bits), so it cannot collide. It is admitted by
// SYS_WALK_CREATE_PERM_VALID so it reaches the devsrv-post branch of
// sys_walk_create_handler; that branch is the ONLY place it is meaningful -- a
// regular (non-/srv) create rejects it (it must not leak into a dev9p Tlcreate
// perm). For a service post the valid perm bits are {0, DMSRVBYTE} |
// {0, DMSRVBULK} | {0, DMSRVCAPE} | {0, DMSRVREMOTE}, DMSRVCAPE only with
// DMSRVBYTE.
#define SYS_WALK_CREATE_DMSRVBYTE   0x02000000u
// DMSRVBULK (Thylacine extension; CF-3 B, CONCURRENT-FS.md): on a /srv
// service post, selects the BULK ring class -- every connection minted on
// the service gets rings sized for SRVCONN_BULK_MSIZE (128 KiB) frames and
// the kernel dev9p client proposes that msize (stratumd's
// STM_9P_MSIZE_DEFAULT accepts exactly 128 KiB), so one bulk read/write
// RPC carries 4x the default payload. Its absence posts the default
// 32 KiB class. Bit 24 is the next free bit below DMSRVBYTE (bits 26..31
// are Plan 9's standard DM set -- DMTMP occupies 0x04000000). Like
// DMSRVBYTE it is meaningful ONLY on the devsrv-post branch; a regular
// create rejects it. The pouch AF_UNIX boundary-line maps a pre-bind
// setsockopt(SO_SNDBUF/SO_RCVBUF >= 128 KiB) to this bit (stratumd's
// listener setup is the consumer).
#define SYS_WALK_CREATE_DMSRVBULK   0x01000000u
// DMSRVCAPE (Thylacine extension; IDENTITY-DESIGN 3.2, HAUL-DESIGN 4.7): on a
// /srv service post, capes every SYS_ATTACH_9P_SRV over the service -- what
// SYS_ATTACH_9P_CAPE does to a pipe attach, and the ONLY way a /srv attach is
// caped (SYS_ATTACH_9P_SRV refuses the flag). Admitted ONLY beside DMSRVBYTE: a
// byte-mode attacher holds the raw transport, so the cape grants it nothing;
// a 9P-mode opener never does. Only the POSTER can set it, and the poster is
// the server's own side. Part of the service IDENTITY on a tombstone rebind,
// like the mode and the ring class. Bit 23 is the next free bit below
// DMSRVBULK. Like the other DMSRV bits it is meaningful ONLY on the
// devsrv-post branch; a regular create rejects it.
#define SYS_WALK_CREATE_DMSRVCAPE   0x00800000u
// DMSRVREMOTE (Thylacine extension; LR-1, HAUL-DESIGN 4.8): on a /srv service
// post, the poster declares that the service's transport leaves the machine,
// and every attach over the service -- SYS_ATTACH_9P_SRV on a byte conn, or
// devsrv's own attach for a 9P-mode opener -- marks its session remote, as
// SYS_ATTACH_9P_REMOTE does a pipe attach. Either mode admits it: DMSRVCAPE's
// byte-mode rule rests on what the attacher could already do, and a
// declaration that only narrows (DISTRO 4.6) grants nothing to restrict. Part
// of the service IDENTITY on a tombstone rebind, like the mode, the ring class
// and the cape. Bit 22 is the next free bit below DMSRVCAPE. Meaningful ONLY on
// the devsrv-post branch; a regular create rejects it.
#define SYS_WALK_CREATE_DMSRVREMOTE 0x00400000u
// Every service-post bit: the one set a regular create refuses, so a new
// DMSRV bit joins every refusal by joining this.
#define SYS_WALK_CREATE_DMSRV_BITS  (SYS_WALK_CREATE_DMSRVBYTE | \
                                     SYS_WALK_CREATE_DMSRVBULK | \
                                     SYS_WALK_CREATE_DMSRVCAPE | \
                                     SYS_WALK_CREATE_DMSRVREMOTE)
#define SYS_WALK_CREATE_PERM_VALID  (0x1FFu | SYS_WALK_CREATE_DMDIR | \
                                     SYS_WALK_CREATE_DMSRV_BITS)
_Static_assert((SYS_WALK_CREATE_DMSRVBYTE &
                (0x1FFu | SYS_WALK_CREATE_DMDIR)) == 0,
               "DMSRVBYTE must not collide with the mode bits or DMDIR");
_Static_assert((SYS_WALK_CREATE_DMSRVBULK &
                (0x1FFu | SYS_WALK_CREATE_DMDIR |
                 SYS_WALK_CREATE_DMSRVBYTE)) == 0,
               "DMSRVBULK must not collide with the mode bits, DMDIR, or "
               "DMSRVBYTE");
_Static_assert((SYS_WALK_CREATE_DMSRVCAPE &
                (0x1FFu | SYS_WALK_CREATE_DMDIR |
                 SYS_WALK_CREATE_DMSRVBYTE | SYS_WALK_CREATE_DMSRVBULK)) == 0,
               "DMSRVCAPE must not collide with the mode bits, DMDIR, "
               "DMSRVBYTE, or DMSRVBULK");
_Static_assert((SYS_WALK_CREATE_DMSRVREMOTE &
                (0x1FFu | SYS_WALK_CREATE_DMDIR | SYS_WALK_CREATE_DMSRVBYTE |
                 SYS_WALK_CREATE_DMSRVBULK | SYS_WALK_CREATE_DMSRVCAPE)) == 0,
               "DMSRVREMOTE must not collide with the mode bits, DMDIR, "
               "DMSRVBYTE, DMSRVBULK, or DMSRVCAPE");

// SYS_UNLINK flags: the only permitted bit at v1.0 is SYS_UNLINK_REMOVEDIR
// (rmdir an empty directory vs unlink a non-directory). Mirrors the wire
// constant P9_UNLINK_AT_REMOVEDIR; passed straight through dev9p_unlink to
// p9_client_unlinkat (a _Static_assert in kernel/syscall.c pins the equality).
// Any other bit in the flags arg is rejected with -1.
#define SYS_UNLINK_REMOVEDIR        0x200u

// Maximum length for a single SYS_BURROW_ATTACH (and the matching
// SYS_BURROW_DETACH). A v1.0 sanity bound: burrow_create_anon allocates
// pages eagerly through the buddy allocator (which tops out at order 18
// = 1 GiB; ARCHITECTURE.md §6.3), so a single attach far larger than any
// v1.0 workload's arena is almost certainly a bug or an overflow. 256
// MiB is generous headroom for stratumd / libsodium yet keeps the eager
// allocation bounded — pouch's mallocng makes many modest attaches,
// never one enormous one. Being page-aligned, it also bounds the
// page-rounding so `length + PAGE_SIZE` cannot overflow.
#define BURROW_ATTACH_MAX  (256u * 1024u * 1024u)

// Overcommit / I-32 (ARCH 6.5 "Capacity"): the maximum length of a single LAZY
// reservation (SYS_BURROW_ATTACH_LAZY / SYS_BURROW_RESERVE), of a decommit range,
// of a MAP_FIXED window and of a detach range -- the WHOLE burrow window.
// DISTINCT from BURROW_ATTACH_MAX because a lazy reservation commits NO data
// pages at attach and, since B-1a', no metadata either until a slot is touched:
// the per-page slot table is a 512-ary radix (kernel/pagemap.h) whose nodes are
// allocated as slots fill and charged to page_count like the pages they index,
// so an untouched reservation costs one small struct however large it is. The
// real bounds on a lazy region's resource use are page_count (charged at FAULT,
// per touched page and per node) + PROC_VMA_MAX -- never the reservation's byte
// size, which is why a JS engine's 4 GiB region and a Wasm linear memory's
// reservation are both admitted. Spelled in the window's own numbers because
// this is the ABI header and cannot pull exec.h; kernel/syscall.c pins it equal
// to EXEC_USER_BURROW_TOP - EXEC_USER_BURROW_BASE with a _Static_assert.
#define BURROW_RESERVE_MAX  (0x0000400000000000ull - 0x0000000100000000ull)

// B-1a: the prot word of SYS_BURROW_RESERVE / SYS_BURROW_PROTECT. The values
// are the kernel's own VMA_PROT_* bits and, by construction, Linux's PROT_*
// (kernel/syscall.c pins the former with a _Static_assert; the latter is what
// lets the phenotype mprotect row pass its word through). EXEC is named only so
// its refusal can be spelled: it is never accepted as a target (ARCH 6.5).
#define BURROW_PROT_NONE    0u
#define BURROW_PROT_READ    1u
#define BURROW_PROT_WRITE   2u
#define BURROW_PROT_EXEC    4u

// SYS_BURROW_PROTECT flags (x3). SEAL lowers each affected mapping's ceiling to
// the new prot; a guard page is a range sealed at none.
#define BURROW_PROTECT_SEAL 1u

// SYS_BURROW_MAP_FILE flags (x4). FIXED places the window at addr (x5), which
// is read only under it. SHARED does not go with it.
#define BURROW_MAP_FIXED    1u
#define BURROW_MAP_SHARED   2u      // the file's own memory: a waterhole's

// SYS_BURROW_RESERVE align_log2 bounds: 0 means page alignment; otherwise the
// exponent lies in [12, 30] -- a 4 KiB page up to 1 GiB. The alignment bound is
// ABI and stayed when B-1a' lifted the length bound to the window.
#define BURROW_RESERVE_ALIGN_MIN_LOG2 12u
#define BURROW_RESERVE_ALIGN_MAX_LOG2 30u

// SYS_SPAWN_FULL_ARGV argument record (P6-pouch-stratumd-boot sub-chunk
// 16b-alpha). The caller fills this in user memory and passes its
// user-VA in x0; the kernel uaccess-copies the struct, then each
// referenced buffer (name, argv_data, fd_list) by walking the pointers.
//
// The layout is the binding ABI for the syscall — fields are 8-aligned.
// The record is fixed at 104 bytes; `ext_flags` announces any tail after it
// (SPAWN_EXT_*), which is how the record extends from here on.
//
// Wire fields (offsets pinned by _Static_assert below):
//   name_va         u64  — user-VA of the binary name (no NUL required)
//   argv_data_va    u64  — user-VA of the argv buffer (concatenated NUL-
//                          terminated strings; argc strings; total bytes
//                          == argv_data_len; the final byte MUST be NUL)
//   fd_list_va      u64  — user-VA of fd_count u32 fd indices to inherit
//   name_len        u32  — 1..SYS_SPAWN_NAME_MAX
//   argv_data_len   u32  — 0..SYS_SPAWN_ARGV_DATA_MAX; 0 iff argc == 0
//   argc            u32  — 0..SYS_SPAWN_ARGV_MAX; NUL count in argv_data
//                          MUST equal argc
//   fd_count        u32  — 0..SYS_SPAWN_MAX_FDS
//   perm_flags      u32  — SPAWN_PERM_* bits; bits outside SPAWN_PERM_ALL
//                          are rejected
//   ext_flags       u32  — SPAWN_EXT_* bits, each announcing a tail after
//                          the record; bits outside SPAWN_EXT_FLAGS_ALL are
//                          rejected
//   cap_mask        u64  — caps_t bits; AND'd with parent caps by
//                          rfork_with_caps (I-2 monotonic reduction holds
//                          structurally)
struct sys_spawn_args {
    u64 name_va;
    u64 argv_data_va;
    u64 fd_list_va;
    u32 name_len;
    u32 argv_data_len;
    u32 argc;
    u32 fd_count;
    u32 perm_flags;
    u32 ext_flags;      // SPAWN_EXT_* bits; outside SPAWN_EXT_FLAGS_ALL -> -1
    u64 cap_mask;
    // A-1a identity extension (append-only; 56 -> 80). Honored only when
    // identity_flags & SPAWN_IDENTITY_SET; gated FAIL-CLOSED on the
    // caller holding CAP_SET_IDENTITY (else the syscall returns -1).
    u32 principal_id;   // [1, 0xFFFFFFFD] or PRINCIPAL_NONE; INVALID/SYSTEM → -1
    u32 primary_gid;    // [1, 0xFFFFFFFD] or GID_NONE; INVALID/SYSTEM → -1
    u64 supp_gids_va;   // user-VA of supp_gid_count u32 gids (0 → none)
    u32 supp_gid_count; // 0..PROC_SUPP_GIDS_MAX (15)
    u32 identity_flags; // SPAWN_IDENTITY_* bits; outside SPAWN_IDENTITY_FLAGS_ALL → -1
    // Menagerie build-arc step 5 (I-34; append-only, 80 -> 96). Honored only
    // when allowance_flags & SPAWN_ALLOWANCE_SET; the child is conferred the
    // narrowed allowance at allowance_va before it enters EL0. Gated as a
    // NARROWING vs the caller's own allowance (no cap needed). Clear (0) ->
    // the child inherits the parent's allowance (every existing caller, who
    // zero-fills this struct, gets the as-built broad behavior).
    u64 allowance_va;    // user-VA of a struct t_allowance_desc (0 unless SET)
    u32 allowance_flags; // SPAWN_ALLOWANCE_* bits; outside SPAWN_ALLOWANCE_FLAGS_ALL → -1
    // CL-5 (Clade F4): the child's anon page budget, in 4-KiB pages. Claims the
    // former _pad_allow forward-compat slot; 0 means INHERIT the spawner's
    // budget, which is what every pre-CL-5 caller zero-fills, so the historical
    // behaviour is preserved by construction.
    //
    // Non-zero requests a specific budget. <= the spawner's own is always
    // allowed (monotonic reduction, no authority). ABOVE it requires
    // SPAWN_PERM_MAY_RAISE_PAGE_BUDGET. Anything over the hard maximum (the
    // user pool; proc_page_budget_hard_max) is
    // REFUSED outright (never clamped -- a silent clamp would hand back a
    // budget the caller did not ask for and hide the misconfiguration).
    // Resolved by proc_spawn_budget_resolve; a refusal fails the spawn with -1.
    u32 page_budget;

    // VIVARIUM V-1b: the phenotype declaration (section 12.1 rule 1). 0 --
    // what every pre-V-1b caller zero-fills -- means "inherit", byte-identical
    // to the old must-be-0 behavior. SPAWN_PHENO_LINUX stamps the child
    // PHENO_LINUX before EL0; ungated (I-43: shape, never authority). Unknown
    // bits are rejected (-1), the unknown-bits rule.
    //
    // THE MERGE GREW THE STRUCT FOR THIS FIELD (96 -> 104), because CL-5 and
    // V-1b independently claimed the SAME `_pad_allow` slot at offset 92 --
    // one scarce forward-compat slot, two branches, neither census caught it.
    // page_budget keeps 92 (it is the merge target's); pheno_flags took the
    // fresh 96. Growth is the struct's documented idiom (56 -> 80 -> 96 -> 104),
    // NOT an exception to it. Every mirror must grow in lockstep -- see the
    // size assert below for why a per-mirror size assert cannot catch a miss.
    u32 pheno_flags;     // SPAWN_PHENO_* bits; outside SPAWN_PHENO_FLAGS_ALL -> -1

    // The birth hold (DEBUG-FS-DESIGN 5f) claims the forward-compat slot the
    // merge left at 100. 0 -- what every earlier caller zero-fills, and what the
    // old poison check required -- means "not held", so those callers are
    // byte-identical. It was the LAST pad slot: the record now extends only by
    // the tails ext_flags announces (SPAWN_EXT_*), never by growing.
    u32 debug_flags;     // SPAWN_DEBUG_* bits; outside SPAWN_DEBUG_FLAGS_ALL -> -1
};

_Static_assert(sizeof(struct sys_spawn_args) == 104,
               "struct sys_spawn_args is a SYS_SPAWN_FULL_ARGV ABI type "
               "— pinned at 104 bytes (A-1a appended the identity block at "
               "56..80; the Menagerie step-5 allowance block appended at "
               "80..96: allowance_va 8 + allowance_flags 4 + page_budget 4; "
               "the aux-2 merge appended 96..104: pheno_flags 4 + the slot at "
               "100 the birth hold now uses as debug_flags, because CL-5 and "
               "VIVARIUM V-1b had independently claimed the SAME _pad_allow "
               "slot at 92); no implicit padding.\n"
               "THIS ASSERT CANNOT CATCH A STALE MIRROR. It verifies the "
               "KERNEL's own layout only; libt / libthyla-rs / the pouch "
               "0026 patch / the go fork each carry their own copy and their "
               "own size assert, and a mirror left at 96 passes ITS assert "
               "while overflowing at runtime (the #100 lesson, paid for once "
               "already). tools/check-spawn-args-mirrors.py, run by every "
               "build, compares every mirror with this struct field by "
               "field, reading the layout from the offsetof asserts below: "
               "a new field needs its own assert or the build stops.");
_Static_assert(__builtin_offsetof(struct sys_spawn_args, name_va) == 0,
               "sys_spawn_args.name_va at ABI offset 0");
_Static_assert(__builtin_offsetof(struct sys_spawn_args, argv_data_va) == 8,
               "sys_spawn_args.argv_data_va at ABI offset 8");
_Static_assert(__builtin_offsetof(struct sys_spawn_args, fd_list_va) == 16,
               "sys_spawn_args.fd_list_va at ABI offset 16");
_Static_assert(__builtin_offsetof(struct sys_spawn_args, name_len) == 24,
               "sys_spawn_args.name_len at ABI offset 24");
_Static_assert(__builtin_offsetof(struct sys_spawn_args, argv_data_len) == 28,
               "sys_spawn_args.argv_data_len at ABI offset 28");
_Static_assert(__builtin_offsetof(struct sys_spawn_args, argc) == 32,
               "sys_spawn_args.argc at ABI offset 32");
_Static_assert(__builtin_offsetof(struct sys_spawn_args, fd_count) == 36,
               "sys_spawn_args.fd_count at ABI offset 36");
_Static_assert(__builtin_offsetof(struct sys_spawn_args, perm_flags) == 40,
               "sys_spawn_args.perm_flags at ABI offset 40");
_Static_assert(__builtin_offsetof(struct sys_spawn_args, ext_flags) == 44,
               "sys_spawn_args.ext_flags at ABI offset 44 -- the slot that was "
               "_pad_envp (must be 0), so every zero-filling caller announces "
               "no tail.");
_Static_assert(__builtin_offsetof(struct sys_spawn_args, cap_mask) == 48,
               "sys_spawn_args.cap_mask at ABI offset 48");
_Static_assert(__builtin_offsetof(struct sys_spawn_args, principal_id) == 56,
               "sys_spawn_args.principal_id at ABI offset 56");
_Static_assert(__builtin_offsetof(struct sys_spawn_args, primary_gid) == 60,
               "sys_spawn_args.primary_gid at ABI offset 60");
_Static_assert(__builtin_offsetof(struct sys_spawn_args, supp_gids_va) == 64,
               "sys_spawn_args.supp_gids_va at ABI offset 64");
_Static_assert(__builtin_offsetof(struct sys_spawn_args, supp_gid_count) == 72,
               "sys_spawn_args.supp_gid_count at ABI offset 72");
_Static_assert(__builtin_offsetof(struct sys_spawn_args, identity_flags) == 76,
               "sys_spawn_args.identity_flags at ABI offset 76");
_Static_assert(__builtin_offsetof(struct sys_spawn_args, allowance_va) == 80,
               "sys_spawn_args.allowance_va at ABI offset 80");
_Static_assert(__builtin_offsetof(struct sys_spawn_args, allowance_flags) == 88,
               "sys_spawn_args.allowance_flags at ABI offset 88");
_Static_assert(__builtin_offsetof(struct sys_spawn_args, page_budget) == 92,
               "CL-5 sys_spawn_args.page_budget REUSES the former _pad_allow "
               "slot at ABI offset 92; every zero-filling caller keeps the "
               "pre-CL-5 behaviour (0 == inherit).");
_Static_assert(__builtin_offsetof(struct sys_spawn_args, pheno_flags) == 96,
               "VIVARIUM V-1b sys_spawn_args.pheno_flags at ABI offset 96. It "
               "was authored at 92 -- the same _pad_allow slot CL-5 took -- and "
               "the aux-2 merge moved it here, growing the struct to 104. 0 == "
               "inherit == the pre-V-1b must-be-0 behavior, so zero-filling "
               "callers are unaffected by the move.");
_Static_assert(__builtin_offsetof(struct sys_spawn_args, debug_flags) == 100,
               "sys_spawn_args.debug_flags at ABI offset 100 -- the forward-"
               "compat slot the merge left, claimed by the birth hold; 0 == "
               "not held.");

// The SPAWN_EXT_CWD tail, at the record's address + sizeof(struct
// sys_spawn_args) when that bit is set (the first tail).
struct sys_spawn_ext_cwd {
    u64 cwd_va;         // user-VA of the path (no NUL required)
    u32 cwd_len;        // 1..SYS_OPEN_PATH_MAX; 0 -> T_E_INVAL (clear the bit to inherit)
    u32 cwd_flags;      // must be 0 -> else -1, the unknown-bits rule
};
_Static_assert(sizeof(struct sys_spawn_ext_cwd) == 16,
               "struct sys_spawn_ext_cwd is a SYS_SPAWN_FULL_ARGV ABI type -- "
               "16 bytes, no implicit padding; tools/check-spawn-args-mirrors.py "
               "compares its mirrors with it.");
_Static_assert(__builtin_offsetof(struct sys_spawn_ext_cwd, cwd_va) == 0,
               "sys_spawn_ext_cwd.cwd_va at ABI offset 0");
_Static_assert(__builtin_offsetof(struct sys_spawn_ext_cwd, cwd_len) == 8,
               "sys_spawn_ext_cwd.cwd_len at ABI offset 8");
_Static_assert(__builtin_offsetof(struct sys_spawn_ext_cwd, cwd_flags) == 12,
               "sys_spawn_ext_cwd.cwd_flags at ABI offset 12");

// The SPAWN_EXT_THREADS tail, after the SPAWN_EXT_CWD tail when that bit is
// set too, else directly after the record.
struct sys_spawn_ext_threads {
    u32 thread_budget;  // 1..proc_thread_budget_hard_max(); 0 -> T_E_INVAL
    u32 threads_flags;  // must be 0 -> else -1, the unknown-bits rule
};
_Static_assert(sizeof(struct sys_spawn_ext_threads) == 8,
               "struct sys_spawn_ext_threads is a SYS_SPAWN_FULL_ARGV ABI type -- "
               "8 bytes, no implicit padding; tools/check-spawn-args-mirrors.py "
               "compares its mirrors with it.");
_Static_assert(__builtin_offsetof(struct sys_spawn_ext_threads, thread_budget) == 0,
               "sys_spawn_ext_threads.thread_budget at ABI offset 0");
_Static_assert(__builtin_offsetof(struct sys_spawn_ext_threads, threads_flags) == 4,
               "sys_spawn_ext_threads.threads_flags at ABI offset 4");

// The SPAWN_EXT_ENV tail, after the cwd and thread tails whose bits are set, else
// directly after the record. Every tail before it is a multiple of 8 bytes, so
// env_va is always 8-aligned.
struct sys_spawn_ext_env {
    u64 env_va;         // user-VA of the records; may be 0 when env_len is 0
    u32 env_len;        // 0..SYS_SPAWN_ENV_DATA_MAX bytes incl. the NULs; past it -> T_E_2BIG
    u32 env_flags;      // must be 0 -> else -1, the unknown-bits rule
};
_Static_assert(sizeof(struct sys_spawn_ext_env) == 16,
               "struct sys_spawn_ext_env is a SYS_SPAWN_FULL_ARGV ABI type -- "
               "16 bytes, no implicit padding; tools/check-spawn-args-mirrors.py "
               "compares its mirrors with it.");
_Static_assert(__builtin_offsetof(struct sys_spawn_ext_env, env_va) == 0,
               "sys_spawn_ext_env.env_va at ABI offset 0");
_Static_assert(__builtin_offsetof(struct sys_spawn_ext_env, env_len) == 8,
               "sys_spawn_ext_env.env_len at ABI offset 8");
_Static_assert(__builtin_offsetof(struct sys_spawn_ext_env, env_flags) == 12,
               "sys_spawn_ext_env.env_flags at ABI offset 12");

// The SPAWN_EXT_ACCOUNT tail, after every lower tail whose bit is set, else directly
// after the record.
struct sys_spawn_ext_account {
    u32 account_h;      // the spawner's KOBJ_ACCOUNT handle
    u32 account_flags;  // must be 0 -> else -1, the unknown-bits rule
    u64 incarnation;    // the account's; 0 is not an answer, as it is for no handle
};
_Static_assert(sizeof(struct sys_spawn_ext_account) == 16,
               "struct sys_spawn_ext_account is a SYS_SPAWN_FULL_ARGV ABI type -- "
               "16 bytes, no implicit padding; tools/check-spawn-args-mirrors.py "
               "compares its mirrors with it.");
_Static_assert(__builtin_offsetof(struct sys_spawn_ext_account, incarnation) == 8,
               "sys_spawn_ext_account.incarnation at ABI offset 8");
_Static_assert(__builtin_offsetof(struct sys_spawn_ext_account, account_h) == 0,
               "sys_spawn_ext_account.account_h at ABI offset 0");
_Static_assert(__builtin_offsetof(struct sys_spawn_ext_account, account_flags) == 4,
               "sys_spawn_ext_account.account_flags at ABI offset 4");

// The SPAWN_EXT_ROOT tail, after every lower tail whose bit is set, else directly after
// the record.
struct sys_spawn_ext_root {
    u32 root_fd;        // the spawner's handle; 0 with SPAWN_ROOT_NONE
    u32 root_flags;     // SPAWN_ROOT_*; another bit -> -1, the unknown-bits rule
};
_Static_assert(sizeof(struct sys_spawn_ext_root) == 8,
               "struct sys_spawn_ext_root is a SYS_SPAWN_FULL_ARGV ABI type -- "
               "8 bytes, no implicit padding; tools/check-spawn-args-mirrors.py "
               "compares its mirrors with it.");
_Static_assert(__builtin_offsetof(struct sys_spawn_ext_root, root_fd) == 0,
               "sys_spawn_ext_root.root_fd at ABI offset 0");
_Static_assert(__builtin_offsetof(struct sys_spawn_ext_root, root_flags) == 4,
               "sys_spawn_ext_root.root_flags at ABI offset 4");

// The SPAWN_EXT_JOB tail, after every lower tail whose bit is set, else directly after
// the record.
struct sys_spawn_ext_job {
    u32 pgid;           // 0: the child leads a new group; else the group it joins
    u32 job_flags;      // SPAWN_JOB_*; another bit -> -1, the unknown-bits rule
    u32 tty_fd;         // the spawner's terminal; 0 without SPAWN_JOB_FOREGROUND
    u32 job_reserved;   // must be 0 -> else -1
};
_Static_assert(sizeof(struct sys_spawn_ext_job) == 16,
               "struct sys_spawn_ext_job is a SYS_SPAWN_FULL_ARGV ABI type -- "
               "16 bytes, no implicit padding; tools/check-spawn-args-mirrors.py "
               "compares its mirrors with it.");
_Static_assert(__builtin_offsetof(struct sys_spawn_ext_job, pgid) == 0,
               "sys_spawn_ext_job.pgid at ABI offset 0");
_Static_assert(__builtin_offsetof(struct sys_spawn_ext_job, job_flags) == 4,
               "sys_spawn_ext_job.job_flags at ABI offset 4");
_Static_assert(__builtin_offsetof(struct sys_spawn_ext_job, tty_fd) == 8,
               "sys_spawn_ext_job.tty_fd at ABI offset 8");
_Static_assert(__builtin_offsetof(struct sys_spawn_ext_job, job_reserved) == 12,
               "sys_spawn_ext_job.job_reserved at ABI offset 12");

struct exception_context;

// Dispatch entry called from arch/arm64/exception.c::exception_sync_lower_el
// on EC_SVC_AARCH64. Reads nr from ctx->regs[8] and args from
// ctx->regs[0..5]. Writes the result to ctx->regs[0] (clobbered for
// SYS_EXITS which never returns).
//
// SYS_EXITS doesn't return — it transitions through the kernel's exits()
// path and sched()'s context-switch picks another thread. The user
// thread is left in EXITING state until the resume path of its last
// switch-out frees it (ARCH 7.3.2).
void syscall_dispatch(struct exception_context *ctx);

struct Spoor;

#ifdef KERNEL_TESTS
// Calls that reached the native switch's unknown arm (defined in syscall.c).
// A test tells "no native handler" from a handler that also answers -1 by it.
u64 syscall_unknown_count(void);

// The follow-up round's F1 gate predicate (defined in syscall.c): SYS_ATTACH_9P
// admits pipe pairs ONLY -- the spoor transport is sound solely over a
// non-blocking tx, and CNBFRAME is honored by devpipe alone (a /srv byte-conn or
// a dev9p file tx BLOCKS under the 9P client's held c->lock, the #360 lock-
// across-sleep extinction). The regression (test_pipe.c) exercises the ACTUAL
// predicate the handler gates on, not a re-derivation.
bool sys_attach_9p_ends_are_pipes(const struct Spoor *tx, const struct Spoor *rx);
#endif // KERNEL_TESTS

// The identity cape's and the remote declaration's two admission predicates
// (defined in syscall.c; the regressions exercise the handlers' own rules):
//   - the flags word: SYS_ATTACH_9P takes SYS_ATTACH_9P_CAPE and
//     SYS_ATTACH_9P_REMOTE (`srv` false); SYS_ATTACH_9P_SRV takes
//     SYS_ATTACH_9P_LOOSE only;
//   - a /srv service post's perm (SYS_WALK_CREATE's devsrv branch): DMSRV
//     bits only, and DMSRVCAPE only beside DMSRVBYTE (DMSRVREMOTE with
//     either mode).
bool sys_attach_9p_flags_ok(u64 flags, bool srv);
#ifdef KERNEL_TESTS
bool sys_srv_post_perm_ok(u32 perm);
#endif // KERNEL_TESTS

struct AddrSpace;
struct Burrow;
struct KObj_PCI;
struct Proc;
struct pollfd;
struct spawn_allowance;
struct srv_route;

// Which directory an operation on a directory at hand acts on, for a ring's operations: `base` is
// borrowed, and what comes back is ref-held: `base` itself where nothing is mounted, so the caller
// changes nothing in it. It is SYS_WALK_CREATE's, SYS_UNLINK's and SYS_RENAME's
// own resolution: what is mounted on `base` is crossed, and of a union it is the member that takes
// creates or the one that holds the name. A name is a component; it need not end in a NUL. Each
// may block on a server. 0, or a negative -T_E_*.
s64 dir_taking_entries(struct Proc *p, struct Spoor *base, struct Spoor **out);
s64 dir_holding_entry(struct Proc *p, struct Spoor *base, const char *name, u32 len,
                      struct Spoor **out);
s64 dirs_of_rename(struct Proc *p, struct Spoor *obase, const char *old, u32 old_len,
                   struct Spoor *nbase, const char *new, u32 new_len,
                   struct Spoor **odp, struct Spoor **ndp);

#ifdef KERNEL_TESTS
// The in-kernel tests' reach into syscall.c (.claude/rules/kernel-code.md,
// "Cross-file declarations"): hooks compiled only with the tests, and
// functions that are static in a production build (VISIBLE_IF_KERNEL_TESTS).
bool apply_spawn_perms(struct Proc *p, u32 perm_flags);
u64 burrow_lazy_len_from_args(u64 x0, u64 x1, u64 flags, u64 fd_raw);
s64 exec_claim_or_drop_for_test(struct Proc *p, struct AddrSpace *nas, struct Spoor *exe);
// Set, it stands for an execve's load: called with the turn held, its answer the loader's.
extern int (*volatile g_exec_build_for_test)(struct Proc *p);
s64 hostmem_refcount_query(struct Proc *p, u64 va, u64 len);
int hostmem_resolve_subrange(const struct KObj_PCI *k, u64 shmid, u64 offset,
                             u64 length, u64 *base_pa_out);
struct Burrow *mmap_eager_copy_for_test(struct AddrSpace *as, bool exempt,
                                        struct Spoor *sp, u64 offset, u64 length);
int spawn_perm_grant_check(struct Proc *p, u32 perm_flags);
int spoor_devclass(struct Spoor *c);
s64 sys_unlink_kpath_for_proc(struct Proc *p, const char *kpath, u64 klen, u32 flags);
s64 sys_rename_kpath_for_proc(struct Proc *p, const char *old, u64 old_len,
                              const char *new, u64 new_len);
s64 sys_unlink_kname_for_proc(struct Proc *p, u64 dir_raw, const char *name, u64 len, u32 flags);
s64 sys_rename_kname_for_proc(struct Proc *p, u64 olddir_raw, const char *old, u64 old_len,
                              u64 newdir_raw, const char *new, u64 new_len);
s64 sys_mkdir_kpath_for_proc(struct Proc *p, const char *kpath, u64 klen, u64 perm_raw);
s64 spoor_rename_in_dirs(struct Proc *p, struct Spoor *od, struct Spoor *nd,
                         const char *old_name, const char *new_name);
s64 spoor_readdir_run(struct Spoor *c, u8 *scratch, long want,
                      u64 *last_cookie_out);
s64 sys_attach_9p_for_proc(struct Proc *p, u64 tx_fd_raw, u64 rx_fd_raw,
                           const u8 *aname, u64 aname_len, u64 n_uname,
                           u64 flags);
s64 sys_attach_9p_srv_for_proc(struct Proc *p, u64 srv_fd_raw,
                               const u8 *aname, u64 aname_len,
                               u64 n_uname, u64 flags);
s64 sys_burrow_attach_for_proc(struct Proc *p, u64 length_raw);
s64 sys_burrow_attach_lazy_for_proc(struct Proc *p, u64 length_raw);
s64 sys_burrow_decommit_core(struct Proc *p, u64 vaddr_raw, u64 length_raw);
s64 sys_burrow_dontneed_core(struct Proc *p, u64 vaddr_raw, u64 length_raw);
s64 sys_burrow_decommit_for_proc(struct Proc *p, u64 vaddr_raw, u64 length_raw);
s64 sys_burrow_commit_for_proc(struct Proc *p, u64 vaddr_raw, u64 length_raw);
s64 sys_burrow_map_file_for_proc(struct Proc *p, u64 fd_raw, u64 offset,
                                 u64 length_raw, u64 prot_raw, u64 flags_raw,
                                 u64 addr_raw);
s64 sys_burrow_protect_for_proc(struct Proc *p, u64 vaddr_raw, u64 length_raw,
                                u64 prot_raw, u64 flags_raw);
s64 sys_burrow_reserve_for_proc(struct Proc *p, u64 length_raw, u64 prot_raw,
                                u64 align_log2);
s64 sys_clock_gettime_handler(u64 clk_id, u64 ts_va, u64 a2, u64 a3);
s64 sys_clock_settime_handler(u64 clk_id, u64 ts_va, u64 a2, u64 a3);
s64 sys_close_for_test(struct Proc *p, u64 h);
hidx_t sys_console_open_for_proc(struct Proc *p);
s64 sys_dir_landed_name(struct Proc *p, const char *path, u64 len,
                        char *joined, u32 joined_cap,
                        char *name, u32 name_cap);
s64 sys_dma_segments_for_proc(struct Proc *p, u64 hraw, u64 buf_va, u64 max_entries);
__attribute__((noreturn)) void sys_exit_group_for_test(u64 status);
s64 sys_getgid_handler(u64 a0, u64 a1, u64 a2, u64 a3);
s64 sys_getpid_handler(u64 a0, u64 a1, u64 a2, u64 a3);
s64 sys_getuid_handler(u64 a0, u64 a1, u64 a2, u64 a3);
s64 sys_icache_sync_for_proc(struct Proc *p, u64 vaddr, u64 length);
s64 sys_jit_create_for_proc(struct Proc *p, u64 length_raw, u64 out_va);
s64 sys_jit_create_region(struct Proc *p, u64 length_raw,
                          u64 *out_writer, u64 *out_exec);
s64 sys_jit_create_sealed_region(struct Proc *p, const u8 *ksrc, u64 usrc,
                                 u64 length_raw, u64 *out_exec);
s64 sys_jit_destroy_for_proc(struct Proc *p, u64 writer_va);
int sys_mlockall_for_proc(struct Proc *p, u32 flags);
s64 sys_mmap_file_for_proc(struct Proc *p, u64 fd_raw, u64 length_raw,
                           bool exec, u64 offset);
s64 sys_mmap_anon_core(struct Proc *p, u64 length_raw, u32 prot, u32 ceiling,
                       bool shared);
s64 sys_mmap_fixed_anon_core(struct Proc *p, u64 addr, u64 length_raw, u32 pr,
                             u32 ceiling, bool shared);
s64 sys_mmap_fixed_anon_for_proc(struct Proc *p, u64 addr, u64 length_raw,
                                 u32 pr);
s64 sys_mmap_fixed_file_for_proc(struct Proc *p, u64 addr, u64 fd_raw,
                                 u64 length_raw, u32 pr, u64 offset);
int sys_new_root_for_proc(struct Proc *p, u64 fd_raw, bool pivot);
int sys_mount_for_proc(struct Proc *p, hidx_t source_fd,
                       struct Spoor *mountpoint, u32 flags);
s64 sys_munmap_range_for_proc(struct Proc *p, u64 vaddr_raw, u64 length_raw);
s64 sys_open_kpath_for_proc(struct Proc *p, u64 start_fd_raw,
                            const char *kpath, u64 klen, u64 omode_raw);
s64 sys_open_create_kpath_for_proc(struct Proc *p, u64 start_fd_raw,
                                   const char *kpath, u64 klen,
                                   u64 omode_raw, u64 perm_raw);
s64 sys_open_finish_for_test(struct Proc *p, const char *kpath, u64 klen,
                             u64 omode, bool create, u64 perm, bool cloexec,
                             bool dir_required, struct Spoor **keep);
s64 sys_pci_claim_handler(u64 virtio_device_id, u64 a1);
s64 sys_pci_info_handler(u64 hraw, u64 info_va);
s64 sys_pci_map_bar_handler(u64 hraw, u64 vaddr, u64 bar_index, u64 prot_raw);
s64 sys_mmio_map_handler(u64 hraw, u64 vaddr, u64 prot_raw);
s64 sys_burrow_from_hostmem_handler(u64 pci_hraw, u64 shmid, u64 offset, u64 length, u64 cache_policy);
s64 sys_dma_map_for_proc(struct Proc *p, u64 hraw, u64 vaddr, u64 prot_raw);
s64 sys_hypha_for_proc(struct Proc *p, u64 flags, u64 queue_bytes, hidx_t out[2]);
s64 sys_waterhole_for_proc(struct Proc *p, u64 size, u64 flags);
s64 sys_offer_for_proc(struct Proc *p, hidx_t end, const struct t_offer_file *files,
                       u64 count, u64 flags);
s64 sys_claim_for_proc(struct Proc *p, hidx_t end, u64 number, struct t_claim_file *files,
                       u64 count, u64 flags, struct Spoor **got, bool *told);
int sys_pipe_for_proc(struct Proc *p, hidx_t *out_rd, hidx_t *out_wr);
s64 sys_postnote_cross_for_test(struct Proc *caller, int target_pid,
                                const char *name);
s64 sys_postnote_self_for_test(struct Proc *caller, const char *name);
s64 sys_postnote_tid_for_test(struct Proc *caller, int tid, const char *name);
s64 sys_note_wait_handler(u64 how, u64 set, u64 rec_va, u64 timeout_raw, u64 nfds_raw);
s64 sys_note_dispose_for_proc(struct Proc *p, const char *name, u64 disposition,
                              u64 flags);
s64 sys_pread_for_proc(struct Proc *p, hidx_t h, u8 *kbuf, u64 len, s64 off);
s64 sys_pty_register_for_proc(struct Proc *p, u64 op, u64 a1, u64 a2, u64 a3);
s64 sys_pwrite_for_proc(struct Proc *p, hidx_t h, const u8 *kbuf, u64 len,
                        s64 off);
s64 sys_read_for_proc(struct Proc *p, hidx_t h, u8 *kbuf, u64 len);
s64 sys_read_staged(struct Proc *p, hidx_t h, u64 buf_va, u64 len, bool positioned,
                    s64 off);
s64 sys_rfork_handler(struct exception_context *ctx);
s64 sys_seat_import_for_proc(struct Proc *p, u64 conn, u64 share_id);
int sys_set_dumpable_for_proc(struct Proc *p, u32 dumpable);
int sys_set_traceable_for_proc(struct Proc *p, u32 traceable);
int sys_spawn_for_proc(struct Proc *p, const char *name, size_t name_len);
int sys_spawn_full_argv_cwd_for_proc(struct Proc *p,
        const char *name, size_t name_len,
        const char *argv_data, u32 argv_data_len, u32 argc,
        const u32 *fds, u32 fd_count,
        caps_t cap_mask, u32 perm_flags,
        bool set_identity, u32 principal_id, u32 primary_gid,
        const u32 *supp_gids, u32 supp_gid_count,
        const struct spawn_allowance *want_allowance,
        u32 req_budget, u32 pheno_flags, u32 debug_flags,
        const char *cwd, u32 cwd_len, u32 req_threads);
struct MemoryAccount;
struct proc_birth_job;
int sys_spawn_full_argv_env_for_proc(struct Proc *p,
        const char *name, size_t name_len,
        const char *argv_data, u32 argv_data_len, u32 argc,
        const u32 *fds, u32 fd_count,
        caps_t cap_mask, u32 perm_flags,
        bool set_identity, u32 principal_id, u32 primary_gid,
        const u32 *supp_gids, u32 supp_gid_count,
        const struct spawn_allowance *want_allowance,
        u32 req_budget, u32 pheno_flags, u32 debug_flags,
        const char *cwd, u32 cwd_len, u32 req_threads,
        bool env_set, const char *env_block, u32 env_len,
        struct MemoryAccount *account, bool root_set, struct Spoor *root, bool root_confined,
        const struct proc_birth_job *job);
int sys_spawn_full_argv_debug_for_proc(struct Proc *p,
        const char *name, size_t name_len,
        const char *argv_data, u32 argv_data_len, u32 argc,
        const u32 *fds, u32 fd_count,
        caps_t cap_mask, u32 perm_flags,
        bool set_identity, u32 principal_id, u32 primary_gid,
        const u32 *supp_gids, u32 supp_gid_count,
        const struct spawn_allowance *want_allowance,
        u32 req_budget, u32 pheno_flags, u32 debug_flags);
int sys_spawn_full_argv_for_proc(struct Proc *p,
                                 const char *name, size_t name_len,
                                 const char *argv_data, u32 argv_data_len,
                                 u32 argc,
                                 const u32 *fds, u32 fd_count,
                                 caps_t cap_mask, u32 perm_flags);
int sys_spawn_full_argv_identity_for_proc(struct Proc *p,
        const char *name, size_t name_len,
        const char *argv_data, u32 argv_data_len, u32 argc,
        const u32 *fds, u32 fd_count,
        caps_t cap_mask, u32 perm_flags,
        bool set_identity, u32 principal_id, u32 primary_gid,
        const u32 *supp_gids, u32 supp_gid_count,
        const struct spawn_allowance *want_allowance);
int sys_spawn_full_argv_validate_req(const struct sys_spawn_args *req);
int sys_spawn_full_for_proc(struct Proc *p, const char *name, size_t name_len,
                            const u32 *fds, u32 fd_count, caps_t cap_mask);
int sys_spawn_with_caps_for_proc(struct Proc *p, const char *name, size_t name_len,
                                 caps_t cap_mask);
int sys_spawn_with_fds_for_proc(struct Proc *p, const char *name, size_t name_len,
                                const u32 *fds, u32 fd_count);
int sys_spawn_with_perms_for_proc(struct Proc *p,
                                  const char *name, size_t name_len,
                                  const u32 *fds, u32 fd_count,
                                  caps_t cap_mask, u32 perm_flags);
int sys_srv_accept_for_proc(struct Proc *p, hidx_t service_h);
struct MemoryAccount;
struct account_fund_rec;
s64 sys_account_child_for_proc(struct Proc *p, struct MemoryAccount *a, struct MemoryAccount **out,
                               u64 *created);
s64 sys_voucher_create_for_proc(struct Proc *p, struct MemoryAccount *a, hidx_t conn, u32 cls,
                                u64 bytes, u64 *id);
s64 sys_voucher_close_for_proc(struct Proc *p, struct MemoryAccount *a, hidx_t conn, u64 id);
s64 sys_allocate_funded_for_proc(struct Proc *p, struct account_fund_rec *r);
struct Proc *fund_closed_at_once_for_test(struct Proc *p);
u32 fund_shortage(u64 pages, u64 free);
int sys_srv_peer_for_proc(struct Proc *p, hidx_t conn_h,
                          struct srv_peer_info *out);
s64 sys_srv_peer_child_for_proc(struct Proc *p, hidx_t conn_h, u64 child_pid,
                                struct srv_peer_info *out);
int srv_peer_info_store(u64 out_va, const struct srv_peer_info *info);
s64 sys_srv_registry_new_for_proc(struct Proc *p, u64 source_fd,
    const struct srv_route *routes, u64 count, u64 flags);
s64 sys_stat_for_proc(struct Proc *p, const char *path, u64 path_len,
                      u32 stalk_flags, struct t_stat *out_k);
s64 sys_thread_spawn_for_test(u64 entry_va, u64 sp_va, u64 arg_va, u64 tls_va, u64 ptid_va);
s64 sys_tty_fd_op_for_proc(struct Proc *p, u64 fd_raw, u64 op_num, u64 arg);
bool sys_tty_groups_word(u64 word, u32 *pgid, u32 *expected);
s64 sys_tty_signal_for_proc(struct Proc *p, u64 pts_id, u64 sig_class);
int sys_unmount_for_proc(struct Proc *p, struct Spoor *mountpoint);
s64 sys_walk_open_kname_for_proc(struct Proc *p, u64 fd_raw, const char *name, u64 len, u64 omode_raw);
s64 sys_walk_create_kname_for_proc(struct Proc *p, u64 parent_fd_raw,
                                   const char *kname, u64 klen,
                                   u64 omode_raw, u64 perm_raw);
s64 sys_weft_map_for_proc(struct Proc *p, hidx_t data_fd, u64 hint_va);
s64 sys_weft_share_for_proc(struct Proc *p, u64 ring_va, u64 ring_size_raw);
s64 sys_write_for_proc(struct Proc *p, hidx_t h, const u8 *kbuf, u64 len);
s64 sys_write_staged(struct Proc *p, hidx_t h, u64 buf_va, u64 len, bool positioned,
                     s64 off);
s64 sys_wstat_for_proc(struct Proc *p, hidx_t h, u32 valid, u32 mode,
                       u32 uid, u32 gid, u64 size,
                       const struct t_timespec *times);
struct dev9p_priv;
s64 weft_map_claimed(struct Proc *p, struct dev9p_priv *priv,
                     u64 share_id, u32 ring_entries, u64 hint_va);
s64 union_readdir_run(struct Proc *p, struct Spoor *c, u8 *out, long want,
                      u64 in_ordinal);
s64 viv_accept_for_test(struct Proc *p, u64 fd);
s64 sys_open_private(struct Proc *p, const char *kpath, u64 klen, u64 omode_raw,
                     struct Spoor **out, rights_t *rights_out);
s64 viv_clone_thread_for_test(struct exception_context *ctx, const u64 *args);
u64 viv_dirent64_encode_run(const u8 *src, u64 src_len,
                            u8 *dst, u64 dst_cap,
                            u64 *last_cookie_out);
s64 viv_dup3_for_test(struct Proc *p, u64 oldfd, u64 newfd, u64 flags);
s64 viv_dup_for_test(struct Proc *p, u64 fd);
s64 viv_fcntl_for_test(struct Proc *p, u64 fd, u64 cmd, u64 arg);
struct pollfd;
s64 viv_poll_translated(struct Proc *p, struct pollfd *kfds, u64 nfds, s64 timeout_ms);
bool file_is_slow_for_test(struct Proc *p, u64 fd);
struct Thread;
void native_note_class_for_test(struct Thread *t, struct Proc *p,
                                const struct exception_context *ctx);
s64 viv_getdents64_for_test(struct Proc *p, u64 fd, u64 dirp, u64 count);
s64 viv_getsockopt_for_test(struct Proc *p, u64 fd, u64 level, u64 optname,
                            u64 optval_va, u64 optlen_va);
s64 viv_kill_for_test(struct Proc *caller, int pid, int tid, u64 sig);
void viv_sigaction_settled_for_test(struct Proc *p, enum viv_signote note,
                                    const struct viv_ksigaction *act);
bool viv_linux_dispatch_for_test(struct exception_context *ctx, struct Proc *p);
s64 viv_listen_for_test(struct Proc *p, u64 fd);
s64 viv_pipe2_for_test(struct Proc *p, u64 fds_va, u64 flags);
s64 viv_readv_for_test(struct Proc *p, u64 fd, u64 iov_va, u64 iovcnt);
s64 viv_recvfrom_empty_for_test(struct Proc *p, u64 fd);
s64 viv_recvmsg_for_test(struct Proc *p, u64 fd, u64 msg_va);
s64 viv_sendto_empty_for_test(struct Proc *p, u64 fd);
s64 viv_sock_connect_for_test(struct Proc *p, u64 fd, const u8 ip4[4], u16 port);
s64 viv_sock_dgram_send_for_test(struct Proc *p, u64 fd, const u8 ip4[4], u16 port);
s32 viv_sock_pending_error_for_test(struct Proc *p, u64 fd);
void viv_sock_pin_hook_for_test(void (*hook)(struct Proc *, u64));
s64 viv_socket_for_test(struct Proc *p, u64 domain, u64 type, u64 protocol);
s64 viv_writev_for_test(struct Proc *p, u64 fd, u64 iov_va, u64 iovcnt);
s64 sys_fstat_for_proc(struct Proc *p, u64 hraw, struct t_stat *out_k);
s64 sys_fsync_for_proc(struct Proc *p, hidx_t h, u64 datasync_raw);
s64 sys_getppid_for_test(struct Proc *p);
s64 sys_getppid_handler(u64 a0, u64 a1, u64 a2, u64 a3);
s64 sys_handle_dup_to_for_test(struct Proc *p, u64 old, u64 target, u64 flags);
s64 sys_handle_dup_to_expect_for_test(struct Proc *p, u64 old, u64 target, u64 flags,
                                      u64 devno, u64 qid_path);
s64 sys_handle_flags_get_for_test(struct Proc *p, u64 h);
s64 sys_handle_flags_set_for_test(struct Proc *p, u64 h, u64 flags);
s64 sys_lstat_handler(u64 path_va, u64 path_len_raw, u64 stat_va);
s64 sys_postnote_probe_for_test(struct Proc *caller, u64 pid_raw);
s64 sys_pread_for_test(struct Proc *p, u64 h, u64 buf_va, u64 len, u64 off);
s64 sys_pwrite_for_test(struct Proc *p, u64 h, u64 buf_va, u64 len, u64 off);
s64 sys_readlink_handler(u64 path_va, u64 path_len_raw, u64 buf_va, u64 bufsiz);
s64 sys_readlink_for_proc(struct Proc *p, const char *path, u64 path_len, u64 buf_va, u64 bufsiz);
s64 sys_readlink_target_for_proc(struct Proc *p, const char *path, u64 path_len,
                                 char *tgt);
s64 sys_umask_for_test(struct Proc *p, u64 mask);
s64 sys_umask_handler(u64 a0, u64 a1, u64 a2, u64 a3);
s64 sys_wstat_spoor_for_proc(struct Proc *p, struct Spoor *c,
                             u32 valid, u32 mode, u32 uid, u32 gid,
                             const struct t_timespec *times);
s64 viv_select_wait(struct Proc *p, struct pollfd *kfds, u32 count, u32 set_bytes,
                    u8 *rd, u8 *wr, u8 *ex, s64 timeout_ms, u32 *bits);
s64 viv_umask_for_test(struct Proc *p, u64 mask);
#endif // KERNEL_TESTS

#endif // THYLACINE_SYSCALL_H
