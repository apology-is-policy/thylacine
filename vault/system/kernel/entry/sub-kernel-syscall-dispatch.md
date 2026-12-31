---
id: sub-kernel-syscall-dispatch
type: sub
parent: moc-kernel-entry
title: "The syscall dispatcher — argument marshalling, the staging tiers, and where a gate is allowed to live"
code:
  - kernel/syscall.c
  - kernel/test/test_argwidth_probe.c
  - kernel/test/test_syscall.c
  - usr/argwidth-probe/argwidth-probe.c
  - tools/check-arg-width.py
  - kernel/test/test_spawn_cwd.c
  - kernel/test/test_spawn_env.c
  - kernel/test/test_spawn_root.c
  - kernel/test/test_spawn_job.c
  - kernel/test/test_sys_spawn_full_argv.c
  - kernel/test/test_exec_namespace.c
audit: hard
guarded-by: [inv-i12, inv-i13, inv-i32, inv-i22, inv-i27, inv-i34, inv-i43, inv-i44]
validated-by: [prose, gate-smp, gate-interactive]
locks: []
abis: []
design:
  - "docs/ARCHITECTURE.md section 13"
  - "docs/VIVARIUM.md"
  - "docs/LINEAGE.md"
created: 2026-08-03
updated: 2026-12-31
---
## The hardware creates answer an errno per cause (2026-12-14, operator votes M84, M89, M90, M91)

Every refusal of the seven that is not one of authority answers its own errno,
where it answered the flat -1. `kobj_mmio_create`, `kobj_irq_create`, the three
`kobj_dma_create*` and `kobj_pci_claim` take an `int *err`, the convention of
`srv_domain_create`, and each handler returns it unchanged ([[sub-kernel-hwcap]],
[[sub-kernel-irqfwd]]); the handlers' own checks answer directly:

- EINVAL: bad rights; a bad, out-of-bound or RAM range; a DMA size of 0 or past
  its envelope; an SGI, a PPI or an INTID past the GIC or past 32 bits; a PCI
  device id past 16 bits; an imported share of an inadmissible kind.
- EBUSY: an MMIO overlap, a kernel reservation included; an INTID already claimed
  or held by a PCI function's routing, the MSI pool or the kernel; a claimed PCI
  function.
- ENODEV: a PCI device id no function carries, an over-large ordinal included.
- ENOSPC: a full claim table (32 MMIO ranges, 8 PCI functions) or a used-up BAR
  window, as `srv_domain_create`'s limit (M89).
- EIO: a PCI function that fails its setup -- an undecodable BAR, a malformed
  capability list, a transport that does not reset, an MSI-X table that does
  not read back (M90).
- ENOMEM: an allocation that fails, a failed control mapping included; for a plain DMA buffer also the
  devices' own memory, used up or not to be had ([[sub-kernel-devmem]]).

`SYS_SEAT_IMPORT` checks its role first: a Proc that is not the seat service
answers EACCES, as a missing `CAP_HW_CREATE` does; a handle that is not its
accepted connection EBADF; a share that is unregistered, already imported, a
dead peer's or another peer's one ENOENT, so the import never says which.

`handle_hw.<create>_answers_each_cause` (MMIO, IRQ, the three DMA mints, PCI
claim) drives every cause through the dispatcher, each one variable from a
create that commits, and checks the live counts. The causes no request
reaches -- an allocation, a full PCI table, a transport reset -- are armed by
`hw_create_fault_arm_for_test` ([[sub-kernel-allowance]]). The MMIO table is
filled with real claims. `devsrv.seat_import_gates` asserts the import's.

## The hardware creates refuse authority with EACCES (2026-12-14, operator vote M83)

SYS_MMIO_CREATE, SYS_IRQ_CREATE, SYS_DMA_CREATE, SYS_DMA_CREATE_WEAVE,
SYS_DMA_CREATE_GPU_BO, SYS_PCI_CLAIM and SYS_SEAT_IMPORT answer -T_E_ACCES, as
SYS_PCI_IRQ_CREATE has since vote M78, at each of their three refusals of
authority: no `CAP_HW_CREATE`, a resource outside the caller's narrowed
allowance ([[sub-kernel-allowance]]), and a revoke of that allowance that wins
the race to the handle's commit. They answered the flat -1, which the
libthyla-rs typed wrappers read as `InvalidArgument`; a refusal now reads
`PermissionDenied`. The commit's answer is `allowance_handle_alloc`'s own, so
all eight creates pass it up unchanged and a full table stays EMFILE;
SYS_PCI_IRQ_CREATE's per-site mapping is gone. SYS_SEAT_IMPORT's kind check
and allowance check were one condition and are two: only the allowance
answers EACCES. Every other refusal of the seven answers its own errno since
votes M84, M89, M90 and M91 (above). SYS_MMIO_CREATE judges its range first: a
size of 0 or one that wraps is -T_E_INVAL whatever the allowance, which such a
range could never be inside (`allowance.mmio_create_empty_range_is_einval`).

`allowance.<create>_refusals_are_eacces` (MMIO, IRQ, the three DMA mints, PCI
claim) drives all three refusals: no capability from an rforked child, outside
the allowance and the race on kproc narrowed for the call, each one variable
away from a create that commits (the same call holding the capability under a
broad allowance; the same narrowed call with no revoke armed), and every leg
releases its resource. `devsrv.seat_import_gates` does the same for the import.

## Every installing call answers EMFILE for a full table (2026-12-10, operator vote M75)

A call that would install a handle into a Proc that is at its limit
answers -T_E_MFILE, the installer's own answer passed up ([[sub-kernel-handle]]):
SYS_OPEN's core and SYS_WALK_CREATE's (through `sys_open_finish`, which lost its
per-core `full_rc`), SYS_WALK_OPEN, the pty watch, SYS_PIPE, SYS_HANDLE_DUP, the
9P attaches, the srv accept, the console and note opens, and the hardware
creates through `allowance_handle_alloc`. They answered the flat -1, or ENOMEM
(the #80 seam's comment at the walk-open is gone). A revoked allowance answers
EACCES at the commit, as at the gate (votes M78 and M83, 2026-12-14; above).
Since the table grows (vote M116, 2026-12-22) the installer has a second answer, -T_E_NOMEM
when no page is left for the block it needs, and the same sites pass that up. So a site
returns the number it was given and never writes an errno of its own over it.

**A raw handle argument is compared with `HANDLE_NUMBER_MAX` (65536) before it is narrowed**,
and never with a limit: which numbers are live is the table's to answer, and a handle held
since before a limit applied stays good.

A spawn's files go into the child's table inside `rfork_internal`, before the child is
published. A child that may not hold their memory is refused there: `handle_table_endow`
answers -T_E_NOMEM, and every spawn that takes files passes it up (I-32,
[[sub-kernel-handle]]).

The Linux phenotype's `pipe2` answers the same EMFILE for a full table, and
ENFILE -- Linux's own answer (`create_pipe_files`) -- for a pipe that cannot
be made, which the native `SYS_PIPE` answers with ENOMEM (vote 22,
[[dec-2026-12-22-b4-same-file-again]]; it was -1)
(`vivarium.pipe2_full_table_and_failed_pipe_answer_apart`, through
`pipe_fail_creates_for_test`).

`syscall_dispatch`'s own arm for SYS_PIPE turned every refusal into -1 again until audit round 4 of
B-4 saw it: the kernel tests call `sys_pipe_for_proc` and cannot. A new errno needs a witness that
makes the system call: `sys_pipe.a_program_reads_the_errno` goes through the dispatcher, and
`pipe-probe` (through libt) and `pouch-hello-fd` (leg `pipe-full`) fill a real program's table.

## The calls by descriptor resolve as a path does

A handle on a directory and one name in it say the same as a path from there. So these calls have no walk of
their own and no rule about mounts of their own:

- `SYS_WALK_OPEN` is `sys_resolve_from`, SYS_OPEN's core, over one component with `SYS_WALK_OPEN_NOFOLLOW`
  (`sys_walk_open_kname_for_proc`). `sys_copy_name` refuses what is no component (`kname_is_component`: empty, too
  long, a `/`, a NUL, `.`, `..`). Its own are also the right it asks (`RIGHT_READ`) and that FROM_ROOT is the root and
  never the working directory.
- `SYS_WALK_CREATE`, `SYS_UNLINK` and `SYS_RENAME` ask `sys_dir_to_change` for the directory they act on: `RIGHT_WRITE`
  on the handle, then stalk's answer to `/` from it when something is mounted there or the handle is a union's. A
  create gets the mounted root or the union's member that takes creates; a removal and a rename get the root, or a
  union uncrossed, and `entry_dir` picks the member that holds the name, as for a path.
- A ring's six directory operations have the directory at hand and no descriptor. They come in below the handle:
  `dir_to_change` is `sys_dir_to_change` behind the lookup, `entry_settled` and `rename_settled` are the removal's and the
  rename's turns without the operation, and `dir_taking_entries`, `dir_holding_entry` and `dirs_of_rename` are the ring's
  names for them ([[sub-kernel-loom]]).
- A directory with nothing on it is used as it is, without a clone: a 9P server refuses a walk from an opened fid,
  and neither a removal nor a rename needs one.

Until this change `SYS_WALK_OPEN` saw the first member of a union alone, and the three others changed the
directory under a mount that was made after their handle was taken. Tests:
`stalk.by_descriptor_through_mounts` (nothing, a union with and without a member that takes creates, one mount, and
nothing again; by a handle taken before the mounts, by one taken after them, by the root),
`stalk.walk_open_is_one_component`, `stalk.union_dissolved_at_the_share`. An unlink or a rename finds its
directories first and the member that has the name afterwards; when a peer thread has taken the union apart in
between, `entry_dir` says `ENTRY_AGAIN` and the call resolves its names once more, by which the answer is what
is there now and not `ENOENT` (`stalk.union_changes_under_a_change`, 2026-12-31). It does so 40 times at most
(`ENTRY_TURNS`), then it answers `EBUSY`.

**A rename's two directories are of one moment.** They are found one after the other. When a peer thread changes in
between what a path means, the first is the old state's and the second the new one's, and the file would move
between two directories that neither state names together, over what is there. A server says nothing to that when
both are its own. So `rename_named` works in turns:

- A turn resolves both names, chooses both directories and asks what an ending `/` says of the source
  (`rename_dirs`). It comes to two directories or to a refusal, and moves nothing.
- It is taken when nothing was changed in it: `territory_edits` counts each edit of the mount table, each new root
  and each new working directory, and is read before the first name and after all of the turn. What a peer changes
  after that, it changes after the rename.
- It is also taken when it came to the same two directories, by their mount identity, or to the same refusal, as the turn before
  (`rename_turn_alike`). The count is of the whole Territory, so without this a peer that binds something elsewhere without a rest
  would hold every rename of its program. One change tears one turn and never two.
- After 40 turns the answer is `EBUSY`. A death ends the turns (`stalk_call_ended`). A caught note does not: a rename
  is not of a class that a note interrupts, and neither is an unlink.

Two things it does not promise. A peer that undoes its change and makes it again in step with the call can tear two turns
alike, and the file goes to such a mixture then. And a descriptor number is looked up when its name is resolved, so a
peer that puts another file on the number between the two names is not seen.

Before 2026-12-31 a rename took whatever the two names came to, by path as by descriptor (audit round 1 of this
change, F1; round 2, G1 to G3, for the ending `/`, the root and the working directory, and the busy peer).
`stalk.union_changes_under_a_change` has a peer that takes a union apart, joins a second directory, changes a mount of the
other name, covers the directory of a name with an ending `/`, and changes the root (chroot and pivot) or the
working directory. In `stalk.a_call_ends_beside_a_busy_peer` the peer never rests, elsewhere and in step with the call.

`rename_settled` and `entry_settled` are the loops of the calls (`rename_named`, `unlink_named`), of a ring's operations
([[sub-kernel-loom]]) and of the kernel's tests: an entry's name comes as `struct entry_name`, whose text is the caller's
memory, or the kernel's own copy (`kname`) beside the directory that a ring has registered (`base`). A test gives a `kname`
to a descriptor or a path (`sys_unlink_kname_for_proc`, `sys_rename_kname_for_proc`, `sys_rename_kpath_for_proc`).

## Unlink, rename and mkdir by a whole path (2026-12-22, vote 216)

`SYS_NAME_IS_PATH` (`(u64)-2`) in the directory argument of SYS_UNLINK, SYS_RENAME (either side) and SYS_WALK_CREATE
says that the name beside it is a whole path (IDENTITY-DESIGN 9.3.1), so the call needs no free handle. Both forms
fill one `struct dir_entry` (`dir_entry_at`): the directory, the name, whether the path ended in `/`, and whether the
last component was the root, `.` or `..`. For a path that is `dir_entry_of_kpath`: the cwd join, the lexical split,
`stalk_remove_parent` for the parent, and only then what is wrong with the last component. `entry_dir` picks the
member in a union, for a path as for a directory handle; `rename_dirs`, `rename_named` and `unlink_named` hold Linux's answers;
`entry_is_dir` settles an ending `/` by an lstat of the entry in its directory, which asks for search permission
there first. mkdir (`sys_mkdir_path`) is SYS_OPEN_CREATE's exclusive arm with the Spoor kept and dropped instead of
installed. The phenotype's unlinkat, renameat and mkdirat are the same functions, after their decide.

A path has no handle, so no RIGHT_WRITE is asked; W|X on the parent is, in `spoor_unlink_in_dir`,
`spoor_rename_in_dirs` and `spoor_create_install`, as for a handle. The functions that hold a path buffer are out of
line: a rename resolves two paths, one after the other, with no buffer of the first left on the stack.
Tests: `stalk.path_unlink`, `path_rename`, `path_names_in_unions_and_mounts`, `path_calls_need_no_handle`,
`path_too_long`; on the device pouch-hello-fs and fs-mut-smoke.

## SYS_RENAME answers EXDEV across devices; a readdir run's names are checked; fsync takes either right (2026-11-14, votes M15, M22, M22a)

`spoor_rename_in_dirs` (SYS_RENAME and the phenotype's renameat) first asks whether the two directories are one
device: the same Dev and the same instance of it, `od->dev != nd->dev || od->devno != nd->devno`. Two devices answer
`-T_E_XDEV` before the missing-slot check (`-T_E_OPNOTSUPP`) and before the permission stats, so a move between two
devices is EXDEV whatever either Dev would have said, as Linux compares mounts before it asks the file system. dev9p
mints one devno per attach session (`dev9p_attach_client` runs once per session), so two 9P sessions are two
devices, and the devno is the st_dev a stat reports. The case a guest meets is its /tmp (bound from its home's
Stratum session) against /mnt/mac (the Mac app's session). `mv` answers EXDEV with POSIX's copy-then-remove
([[sub-coreutils-filters]]). Older kernels answered EINVAL, or EOPNOTSUPP for a source Dev with no rename slot.
Test: `dev9p.rename_in_dirs_two_devs` (ramfs and dev9p both ways, two dev9p sessions both ways, and the controls
within one device, which reach the slot check and the stat).

`spoor_readdir_run`, the run every directory listing passes through (native SYS_READDIR, the phenotype's
getdents64, and a union's merged run), refuses a run holding an entry whose name is empty or holds '/' or NUL:
`-T_E_IO`, a malformed stream, as Linux's `verify_dirent_name` refuses it; the walk is `p9_dirent_run_check`
([[sub-kernel-ninep-wire]]), which Loom's READDIR asks too ([[sub-kernel-loom]]). A recursive walker (rm -r, cp -r, mv's
removal) joins each name to the path it lists, so a server's '/' would steer it out of that tree (I-28, I-14). The
refusal returns before the caller commits the cookie, so a retry reads the same run again. "." and ".." pass, and
the walkers skip them by name. Test: `dev9p.readdir_refuses_bad_names` (the responder's name knob `g_rd_name`).

`sys_fsync_for_proc` (SYS_FSYNC; viv's FSYNC degrades to it) takes a handle holding RIGHT_READ or RIGHT_WRITE, as
POSIX fsync works on a descriptor opened only for reading: `mv` syncs its destination directory through a reading
open before it removes the source (vote M22). A navigation (T_OPATH, CWALKONLY) handle syncs too, where Linux
answers EBADF, because corvus's rename-swap barrier syncs its directories through one (vote M22a,
IDENTITY-DESIGN 9.2). A handle with neither right answers EBADF and nothing is sent. Test: `dev9p.fsync_rights`.

## Session registry factory

Native call 134 copies at most sixteen 40-byte route records into bounded
kernel scratch before construction. It checks the explicit factory role before
copyin; source-fd validation takes and releases a handle snapshot. Invalid
flags/count, copy faults, wrong handle kind/rights, private source roots,
allocation failure and full descriptor tables fail without publishing a root.
All spawn-permission entry paths retain the shared grant check; public bit 10
cannot be delegated by a caller lacking internal factory role bit 29.
The C/kernel, C/libt and Rust compiled ABI witnesses agree on number, bit and
record layout. See [[sub-kernel-devsrv]].

Since the join with main (2026-11-03) every number from 44 through 138 is
assigned; the table's holes are 26, 30 and 43.
`syscall.native_holes_unassigned` (`kernel/test/test_syscall.c`) pins them by
the unknown arm's own counter, `syscall_unknown_count()`, rather than by the -1
that arm answers, because many native handlers refuse zeroed arguments with the
same -1. Its controls leave the counter alone: 134 answers the factory-role gate
and 138, whose empty name is its own refusal, answers EINVAL.

Native call 138 is POSTNOTE_TID, which posts to one thread of the caller's own Proc
([[sub-kernel-syscall-abi]], [[sub-kernel-notes]]). It shares `postnote_copy_name` with
`SYS_POSTNOTE`.

## SYS_WSTAT on a resolved Spoor (2026-10-22, G12)

`sys_wstat_for_proc` splits into `wstat_prepare` (the mask sanity, the per-field
bounds, the times copied by their _SET bits) and `wstat_apply` (the O_PATH size
refusal, the Dev's `wstat_bind`, perm_wstat_check, the Dev), with the handle lookup between them, so its
order (EINVAL before EBADF) is unchanged. `sys_wstat_spoor_for_proc` runs the
same two on a Spoor the kernel resolved for itself, refuses SIZE (no write
envelope) and leaves the caller's reference alone. The phenotype's utimensat and
fchmodat use it with `sys_resolve_kpath_for_proc` so they install no descriptor
a peer thread could close and reuse ([[sub-kernel-vivarium]]); each folds only
the wstat's EACCES into Linux's EPERM, never the resolve's (a search denied on
the way stays EACCES). `dev9p.wstat_spoor_private` covers it.
Since that bind, a loose cached open of a file that moved since its open answers
`-T_E_STALE`, not `-T_E_OPNOTSUPP`.

## SYS_FSTAT's errnos (2026-10-20, ERRORS.md ER-2)

`sys_fstat_for_proc(p, hraw, out_k)` is the core that `sys_fstat_handler` (50)
and the phenotype's fstat share. It answers -T_E_BADF when
`sys_lookup_rw_handle` finds no Spoor at the index, which covers an empty,
closed or out-of-range slot and a handle of another kind. It asks by
`spoor_stat_landed`: the Dev's `stat_landed`, or `stat_native` where it has none, so a file's held writes land before
its times are told ([[sub-kernel-ninep-dev9p]]); SEEK_END, a mapping's probe and the slow-file question ask `spoor_stat_native`, which lands nothing of the open's own.
A failure of either is mapped as stalk's `err_code` maps it, so `fstat` and
`stat` answer one object's failure alike: a -errno in [-4095,-2] crosses as
itself, and anything else (a NULL `stat_native`, a Dev's flat -1, a server
EPERM arriving as -1) reads -T_E_IO. The one exception is a Dev's -T_E_BADF,
which also reads -T_E_IO: the handle is live at that point, so a Dev's EBADF
cannot pass for the handle gate's verdict (a 9P server's never arrives: the
client folds it at `map_error`, vote 2026-10-21 #16), and an
EBADF from fstat always means the number names nothing (round 1 F1: Pouch's
`O_DIRECTORY` unwind and its ioctl refusal both rely on that). The core's
`!p` and `!out_k` guards and the handler's `!t` and `!p` still answer -1; no
EL0 call reaches them (ER-3).

The handler validates the 88-byte destination before the lookup, as
`sys_lstat_handler` does, and copies the record out a byte at a time; either
refusal is -T_E_FAULT. A bad destination therefore answers -T_E_FAULT whatever
the handle, where Linux asks the descriptor first. The phenotype's fstat copies
out after the core, in Linux's order, and returns the core's answer unchanged,
so a Linux guest reads -EBADF for a dead descriptor.

The core is exported, with a prototype, so `syscall.fstat_errnos`
(test_syscall) drives it without EL0: a live write-only handle stats; a closed,
out-of-range or other-kind handle is -T_E_BADF; a Dev with no `stat_native`
(devzero) is -T_E_IO; a mock Dev's refusals cross or read -T_E_IO at each edge
of the window, and its -T_E_BADF reads -T_E_IO; and through the dispatcher a
NULL destination is -T_E_FAULT, a closed handle -T_E_BADF, and a live handle
whose destination faults at the first store (0x10000000, on kproc, whose user
half is empty) -T_E_FAULT from the copy-out.

## The native symlink reads: SYS_READLINK and SYS_LSTAT (2026-10-20, B-3f')

`sys_readlink_handler` (135) marshals x0-x3 and `sys_lstat_handler` (136)
x0-x2; [[sub-kernel-syscall-abi]] has the contracts
([[dec-2026-10-20-native-lstat-readlink]]). Each copies its path in as
`sys_stat_handler` does: the span is validated as user memory, loaded a byte at
a time with an embedded NUL refused, and NUL-terminated in a kernel scratch of
SYS_OPEN_PATH_MAX + 1. At those steps they answer SYS_OPEN_CREATE's errnos,
-T_E_INVAL for an empty or over-long path or a NUL and -T_E_FAULT for an
unreadable one, where SYS_STAT answers a bare -1. `sys_lstat_handler` validates
the 88-byte destination before the walk, runs `sys_stat_for_proc` with
`STALK_NOFOLLOW` (the flag the phenotype's newfstatat passes for
AT_SYMLINK_NOFOLLOW), and copies the record out a byte at a time; any fault is
-T_E_FAULT.

The readlink path is two functions, so the suite drives the core without EL0:

- `sys_readlink_target_for_proc(p, path, len, tgt)` resolves with
  `STALK_WALK | STALK_NOFOLLOW` through `stalk_err`, so a walk failure keeps its
  cause (EACCES at a component without X-search, ELOOP on an earlier link's
  cycle). A quarry that is not `QTSYMLINK`, or whose Dev has no `.readlink`, is
  -T_E_INVAL. Otherwise it reads the target into kernel memory and answers the
  length (1..SYS_OPEN_PATH_MAX). A negative answer from the Dev is its own
  errno and passes through, because EINVAL there would tell a caller such as
  git's real_path that the component is a plain file. An empty or over-long
  answer is -T_E_INVAL.
- `sys_readlink_for_proc` is the shell both entries share, the phenotype's
  readlinkat and SYS_READLINK. bufsiz 0 is -T_E_INVAL before any walk. After
  the core it copies min(target, bufsiz) bytes out, once `sys_validate_user_buf`
  has checked exactly that span: `uaccess_copy_out`'s fixup engages only for
  user-half addresses (the getdents64 P0 class). The phenotype's readlinkat
  answers as it did before the split.

The readlink entry holds two SYS_OPEN_PATH_MAX + 1 buffers on its 16 KiB
kernel stack (the path scratch, the core's cwd join); the target is the
call's own memory (`proc_stage_alloc`). Tests: `sys_stat.lstat_readlink_for_proc`
(test_stalk, the cores over the D-1 symlink fixture) and
`syscall.dispatch_symlink_reads` (both numbers reach their handlers).

**An open joins a relative path in a frame of its own (2026-12-25).** `sys_resolve_kpath_for_proc`
sends a relative path with the `FROM_ROOT` sentinel to `sys_resolve_in_cwd` (noinline), which
joins it to the cwd and comes back with an absolute one. The joined path is a KiB of the kernel
stack with the whole resolution below it; an absolute path, and the open leg of a create, which
has joined already, do without. It is entered once, since what it hands back begins with '/'.

**What lies on the stack above a resolution (2026-12-25).** A path is a KiB, and a resolution
with a 9P client under it takes up to seven. So:

- `viv_linux_dispatch` is out of line, and the Linux calls that take a path (`openat`,
  `newfstatat`, `faccessat`, `fchmodat`, `readlinkat`, `utimensat`) keep its copy in functions of
  their own (`viv_open_path` and its neighbours). A buffer in `viv_tier2` lay under every call of
  either ABI, since the compiler gives a function one frame for all its cases.
- An `execve`'s path (either ABI's), a relative program name's join, a link's target, the join of
  an entry to remove, and a create's join and leaf name (`struct create_path`) are the call's own
  memory, counted on the Proc; without it the call answers `-T_E_NOMEM` before it has done
  anything.

## The sync create chokepoint: session ends, the created mode, SYS_UMASK (2026-10-19, B-3e M7 + M8)

`spoor_create_install` admits a create through a 9P session only to a principal
at one of the session's two ends
([[dec-2026-10-18-create-speaks-for-a-session-end]], IDENTITY-DESIGN 9.7 M7):
the server stamps a create with its session's credential, never the caller's,
so anyone else's create would be recorded as an end's.
`dev9p_create_admits(src, principal_id, caps)` ([[sub-kernel-ninep-dev9p]]; an
authority that overrides every mode is admitted where both ends are the system's,
since 2026-12-29) answers
it before the `/srv` branch and answers true for every other Dev, so a service
post is unaffected. The parent's stat block now runs where the Dev enforces rwx
OR the create is not admitted, and the refusal joins the W|X one: -T_E_ACCES,
except that a caller holding X on the parent gets -T_E_EXIST for a name that is
there (the existing `stalk_union_has_child` probe), so ported code that tests
for EEXIST after a failed mkdir keeps working on a mount it may not create on. It is
decided where the Dev does not enforce rwx too, and whatever the caller's DAC
override: `perm_check` answers for the mode bits, not for whom the server will
name as the creator. `sys_attach_9p_for_proc` stamps a pipe session's ends as
(the attacher, PRINCIPAL_INVALID) beside the `/ctl/9p-sessions` owners it
already stamped, since the kernel cannot name the server behind a
caller-supplied transport; the `/srv` attach stamps the conn's own ends
([[sub-kernel-ninep-attach]]). Loom's `MKDIR`, `MKNOD` and `SYMLINK`, the one
other way to create through a session, ask the same at their own gate
([[sub-kernel-loom]]). The same function charges an unexempt attacher
for the session's memory and puts its cache on the user pool
([[sub-kernel-ninep-attach]], "Whose memory a session is").

After the `/srv` branch and the DMSRV reject, the create's rwx bits are
rewritten ([[dec-2026-10-19-create-mode-bound-and-umask]], M8): `perm = (perm &
~0777) | perm_create_mode(perm, perm & DMDIR, proc_umask(p), bound_by)`
([[sub-kernel-perm]]). `bound_by` is the parent's stat, the one the block above
took, where `dev->perm_enforced`, and NULL elsewhere, so a Dev whose modes
carry no authority gets the umask alone. The server applies neither: Stratum
stamps `mode & 07777` as it receives it, the 9P2000.L convention in which the
client masks, so the kernel must, here and in Loom's `MKDIR` and `MKNOD`
([[sub-kernel-loom]]). The create then opens
the new file with the access asked, never checked against its new mode (Plan 9
and POSIX create semantics): a file created 0400 is writable through the
descriptor that created it.

**The created group (2026-10-19, [[dec-2026-10-19-create-group-from-parent]],
IDENTITY-DESIGN 3.5 F-5).** The create sends the parent directory's group,
`parent_st.gid`, where it sent the caller's `primary_gid` before: Stratum stamps
the gid it is sent, so a group directory now keeps what is made in it. The stat
block above runs only where the Dev enforces rwx or the create is not admitted;
on every other Dev the parent's stat is taken after the DMSRV reject, so a
`/srv` post still takes none. A parent that cannot be stat'd refuses the create
with -T_E_IO, as on the enforcing Devs, and a parent whose stat names no group
(GID_INVALID: the server left the gid out of Rgetattr) passes GID_INVALID on. A
caped session's create still carries `P9_NOGID` ([[sub-kernel-ninep-dev9p]]),
and Loom's gid-0 default asks the same of its own stat ([[sub-kernel-loom]]).

`sys_umask_handler` (133) calls `umask_of`: a bit outside 0777 anywhere in the
64-bit argument is -T_E_INVAL with the mask unchanged, as `sys_wstat` refuses
stray mode bits; otherwise `proc_umask_exchange` stores the new mask and
returns the previous one ([[sub-kernel-proc]]). No user memory, no capability,
no lock. The phenotype's umask (Linux 166, a Tier-2 row) is `viv_umask`: it
keeps `mask & 0777` and exchanges through the same accessor, so the two ABIs
share the Proc's one mask, and it never fails, as Linux's does not.
`sys_umask_for_test` and `viv_umask_for_test` drive the two cores.

Witnesses: `dev9p.create_admits_session_ends`,
`dev9p.create_refuses_invalid_principal`, `dev9p.create_refusal_keeps_eexist`,
`dev9p.create_refusal_without_rwx`, `dev9p.open_create_refuses_non_end`
(SYS_OPEN_CREATE's create leg reaches the same chokepoint),
`dev9p.create_mode_on_the_wire` (the wire mode through both create doors, each
leg one input from a neighbour), `sys_attach_9p.stamps_attacher_end` and
`proc_identity.umask_syscall` (the exchange, a refusal anywhere in the
register, the phenotype's masking). Every M7 creator holds CAP_DAC_OVERRIDE, so
the mode bits admit it and only M7 can refuse.

## Native descriptor mutations (October 11; main B-3b)

Native 130/131 validate full-width arguments before invoking existing locked
handle operations. No user pointers, allocation or cross-process target.
Checked duplication errors are produced within the replacement lock, not by
querying a source again after failure. Linux tkill/tgkill (130/131) are
Vivarium TIER2 rows, consumed before these handlers. See [[sub-kernel-handle]]
and [[sub-kernel-syscall-abi]].

## Handle metadata query (October 11; main B-3b)

Native 129 range-checks the full u64 argument before narrowing, then calls
`handle_get_status` for the current process, which reads the slot's
close-on-exec flag, its open mode and its nonblock flag in one hold of the
table lock, and answers the status word: bit 0 close-on-exec, the access mode
in bits 8-9 (masked, so OTRUNC and OAPPEND never reach it), nonblock 0x400 and
append 0x800 (from the open mode's OAPPEND) -- the layout
[[sub-kernel-syscall-abi]] gives. No user-memory access, object operation,
allocation or rights/capability acquisition occurs. EBADF describes an invalid
slot; EINVAL describes a missing current thread/process. Linux kill (129) is a
Vivarium TIER2 row, consumed before native dispatch. The metadata does not
protect against concurrent close/reuse. See [[sub-kernel-syscall-abi]].

## SYS_ACCOUNT (2026-11-03, MM-1)

140 is SYS_ACCOUNT ([[abi-memory-account]]). Its voucher operations are `sys_voucher_op` and
`sys_allocate_funded`, over cores that the suite calls with a Proc; `conn_end_get` finds the connection
behind a descriptor and says whose end it is ([[sub-kernel-voucher]]). The empty 139 reaches the unknown arm, and `syscall.native_holes_unassigned`
pins that, with 140 as a control that does not.

A record's size picks its version (`account_record_version(op, size)`: QUERY at 168 is version 1, at 192 version 2, every other operation only version 1 at its own size); any other size is `-EINVAL` before the record is read, and `account_rec_hdr_ok` refuses a header whose version does not pair with the size. A version-2 QUERY copies out the 192-byte record; a version-1 caller still gets 168 bytes ([[sub-kernel-accounts]]).

## Trusted-seat and nonblocking entries

Native calls 121/122/123 are TRUSTED_SEAT, SEAT_IMPORT and SET_NONBLOCK;
the native ceiling is now 140 (the reserved ACCOUNT; [[sub-kernel-vivarium]]). [[abi-trusted-seat]] and [[abi-native-nonblock]] pin
the mirrors. TRUSTED_SEAT snapshots the bounded 544-byte envelope before taking
the process lock, scrubs temporary key material and validates copyout. SEAT_IMPORT
checks the bound service, owned live peer connection and DMA allowance before
claiming that peer's weave/GPU-BO share; its body is `sys_seat_import_for_proc`
(the `sys_weft_share_for_proc` shape) so the suite drives every refusal arm
with synthetic Procs. The order is load-bearing: both IDENTITY gates (designated
service, `CAP_HW_CREATE`) run before the claim, because the claim consumes the
share -- a stranger must never be able to burn one. SET_NONBLOCK calls
`handle_set_nonblock`, the same helper the phenotype's fcntl(F_SETFL) uses, so
one function owns whose flag it is (the open file's, or on a hypha's end the handle's) and the
flag word's lock-domain rules; a non-Spoor fd is a no-op success, as there.

## Purpose

The single chokepoint where untrusted register values become typed C arguments.
[[sub-kernel-syscall-abi]] declares what crosses; this is the machinery that
takes it across — the dispatch switch, the user-pointer validator, the staging
buffers, and the split between the layer that talks to userspace and the layer
that does the work.

**What this dossier covers, precisely.** The file is 14749 lines and holds all
107 handlers. Most of a handler is *policy belonging to its own subsystem* — a
Burrow handler is described by [[sub-kernel-burrow]], a pts handler by
[[sub-kernel-pts]], and so on across roughly thirty dossiers. The subject here
is what surrounds them: dispatch, marshalling, validation, staging, error
convention, and the layering rule that decides where an authority check may sit.
A handler's own semantics are its subsystem's; a handler's *shape* is this
dossier's.

## Contract

**The single-hop open's failure cause is per-Dev (U, 2026-09-23).**
An open's failure is read by the resolver, for every call that opens, through `spoor_open_errno`
([[sub-kernel-dev]]), which dispatches by Dev char, so a `/srv` connect refused
by the (U) capability gate ([[sub-kernel-devsrv]]) surfaces as EACCES. dev9p's
behaviour and the `-1 -> T_E_IO` fallback are unchanged. The read stays BEFORE
the clunk -- the clunk frees the Dev-private struct holding the cause.


**Imperium entry points (2026-09-17).** Dispatch 110 validates and executes
the trusted-reader console-episode operation; 111 marshals the propagating
clearance grant, preserving its kernel cap-subset and flag checks. DMA_SEGMENTS
remains dispatch 112. On a board that keeps memory for its devices it answers -1 for a surface or a GPU's buffer, and
SYS_DMA_MAP answers SYS_DMA_MAP_PA_SCATTERED for one: no device may be sent there. A caller whose allowance has no registers gets the same answers on any board (`kobj_dma_has_address` decides for both calls). Both ask `kobj_dma_tell` before they
tell an address ([[sub-kernel-hwcap]]) and answer -T_E_NOMEM when it refuses. The map asks last, behind all that can fail, and then takes its
mapping back: a call that fails has told nobody anything. Haul posting uses the existing WALK_CREATE devsrv branch,
not a new syscall; its authorization and bounded reservation live in
[[sub-kernel-devsrv]].

**B-1a (2026-09-23).** Dispatch 124 / 125 are the two permission-ceiling
syscalls (`sys_burrow_reserve_handler` / `sys_burrow_protect_handler`), and
`VIV_LINUX_MPROTECT` is a tier-2 arm in the phenotype prologue; the section at
the end of this dossier carries them.


`syscall_dispatch` receives the interrupted register frame. Since the phenotype
prologue landed it no longer starts by reading `x8`: it first resolves the
calling process and, if that process declared a Linux phenotype, hands the whole
frame to the translation layer, which may answer the call outright or **rewrite
the number and the argument registers in place** before the native switch sees
them. Only then is `x8` read and switched on.

Most arms then behave as before: read arguments from `x0..x5`, call a handler,
write the result to `x0`, return. Three arms never return — the two exit calls
and the thread-exit call, which abandon the frame on the exiting thread's kernel
stack until the resume path of its last switch-out frees it ([[inv-i48]]). Three others take **the frame itself** and
so break the uniform result-write; see below.

An unknown number writes `-T_E_NOSYS` (38, Linux's `ENOSYS`) and returns.

**The dispatcher is no longer contentless.** The pre-phenotype claim — no
validation, no capability check, no bookkeeping, every gate a handler's — held
exactly and is now wrong in one precise way: the prologue does real work for a
phenotyped process, including one side effect (a socket-table drop) that must
happen before a native handler runs. It still holds no *authority* check, which
is the part [[inv-i43]] cares about: the prologue changes what number is being
called, never what the caller is allowed to do.

## Mechanism

### The dispatch is exactly as wide as the ABI says

107 syscall numbers are live and the switch has exactly 107 distinct arms;
neither set has a member the other lacks. (A grep for case labels finds 110 —
three of them belong to a second, inner switch that routes the three pts control
calls to their tty backends, not to the dispatcher.) Almost every arm reads only
`x0` through `x5` and `x8`, the argument window the ABI declares; the three
frame-taking arms below are the stated exceptions. Three syscalls use the sixth
argument; most use one or two.

**No arm falls through to its neighbour, and here that is enforced rather than
observed.** The three arms with no `return` are the never-returning ones, and
each of their handlers carries `__attribute__((noreturn))` — so a handler that
gained a return path would be a compile error at the handler, not a silent
fallthrough into the next syscall's arm. Each also ends in an `extinction()`
backstop for the case where the noreturn primitive beneath it returns anyway.
The width claim itself is still a measurement rather than a mechanism.

### The phenotype prologue: what a Linux-shaped call meets before the switch

A process declares a phenotype at spawn and re-decides it at every execve (the
Design D re-decision under execve, below). `PHENO_NATIVE` is the default and
every process outside a declared vivarium; the branch is one predictable test on
an already-hot cache line and the native path is byte-unchanged. A
`PHENO_LINUX` process goes through `viv_linux_dispatch`, which lives in this
file (not in the vivarium module) precisely because it is dispatch. It does four
distinguishable things:

- **Intercepts the one call that rewrites the frame.** Linux's `rt_sigreturn` is
  the phenotyped spelling of the note-return call, and it is handled by direct
  interception rather than by a translation row, because both of the other
  shapes are wrong for it: a renumber would copy six argument words when the
  Linux call takes none, so a garbage sub-command would arrive where a literal
  zero is required; and a tier-2 shell returns a value the caller stores into
  `x0`, which would immediately overwrite the `x0` the note restore just put
  back. The interception *is* the implementation.
- **Runs two entry hooks with side effects.** A phenotyped `close` drops the
  process's socket-table entry for that descriptor *before* the native close
  runs, unconditionally, because the descriptor index is freed by the native
  path and reused — so a surviving `(proto, N)` entry would later be found by an
  unrelated file's operation and a dial verb written to a stranger's connection.
  The hook is deliberately not a translation row: `close` must stay a plain
  renumber that falls through, so descriptor teardown keeps exactly one
  implementation. That implementation, `SYS_CLOSE`, returns `-EBADF` for a dead
  descriptor and, since 2026-10-07, `-EIO` when the last close's Dev hook failed
  (a dev9p write-behind flush), and since 2026-11-17 `-ENOSPC` or `-EDQUOT` when
  the server refused that flush for space (vote M28) -- the descriptor gone either
  way
  ([[sub-kernel-handle]]'s `handle_close_report`). And a phenotyped `read`, `write`, `readv`, `writev`,
  `pread64` or `pwrite64` on a socket whose connect a signal interrupted
  finishes that connect first
  (`viv_sock_finish_before_io`, 2026-09-30): the fd still names `ctl` until the
  connect swaps it onto `data`, so the renumbered call would otherwise read the
  conversation number or feed netd's verb parser. A failure (an `EINTR` in the
  handshake wait, a refused dial) is the call's result and the native handler
  never runs ([[sub-kernel-vivarium]]).
- **Translates in place and falls through.** The common case rewrites `x8` and
  the six argument registers from the translation result and returns *true*,
  meaning the native switch runs — on registers that are no longer the ones
  userspace set.
- **Names four different kinds of "no".** A tier-2 row that declined these
  arguments, a number with no translator, a number declined by recorded policy,
  and a number absent from the table are all reported separately even though all
  four return the same errno. The distinction is the point: "widen this domain"
  and "write this translator" are different jobs, and hiding the considered
  decline behind the never-considered one would make a guest failure unreadable.

The `true`/`false` convention is worth stating because it inverts the intuitive
reading: **false means handled** (the frame is final, write no result), true
means fall through to the native switch.

Nothing pins the translation table's native targets to real dispatch arms by
construction — but a compile-time assertion pins the table's native/Linux
boundary constant to the highest assigned native number, and a census of every
native symbol the table can emit finds a dispatch arm for each. A translated
number with no arm would land on `default` and return `ENOSYS` with no
unserved report, which is the one failure shape the four-way naming above does
not cover.

### Three handlers take the frame, and the reason is a category

Most handlers take register values. Three take `struct exception_context *`
itself, and they share a property: **the frame is the subject of the call, not
the means of returning from it.**

- **execve** rewrites it — zeroing every general-purpose register and repointing
  the exception-return address and stack at the new image, so the syscall's own
  return *is* the transition into the new program. There is no separate entry
  path and no window where the new address space is live while the program
  counter still points into the old one.
- **rfork** copies it, so a second thread can return onto it. The mirror image:
  the child's `x0` is set to zero in *its* copy and the parent's store never
  touches it, because the child is a different thread on a different stack that
  never returns through the dispatcher at all.
- **noted** restores it from a saved pre-handler snapshot.

This forces the dispatcher to abandon the uniform "write the result to `x0`"
rule for exactly one arm: execve's result is stored **only if non-zero**,
because on success the handler has already zeroed `x0` on purpose and storing a
return value would hand a fresh program a register it never asked for. rfork's
store is unconditional and safe for the reason above; noted's arm stores nothing.

One more execve detail since B-1a' (round 3, F15): `sys_execve_core` maps the
loader's `-T_E_NOMEM` -- a refused allocation, [[sub-kernel-exec]] -- to
ENOMEM and every other loader failure to EINVAL, so a Proc at the pool's edge
is no longer told its binary is malformed.

### Two layers, and the rule about which one may hold a gate

Fifty syscalls are split in two. A `_handler` takes raw register values,
resolves the current thread, validates user pointers, stages buffers, and calls
a `_for_proc` inner that takes an explicit process and kernel-side buffers.
Forty-five of those inners are non-static, and that is what makes them the
testable half — most are called from the kernel's own test suite, and several
from production kernel code that needs the operation without a syscall frame.

The layering rule follows from that: **the handler may own only what is about
userspace.** Thread resolution, pointer validation, staging, register
narrowing. Everything else — and every authority gate in particular — belongs in
the inner, because an inner is separately callable and a gate above it is a gate
some caller does not pass.

The rule holds nearly everywhere. Where a syscall has no inner, the gate is in
the handler by default and nothing can bypass it. Where a syscall has an inner,
the gates are in the inner. One exception is in Caveats.

### A third shape: one core, two front ends differing in argument *shape*

execve and rfork are split a different way, and the difference is worth naming
because the two splits answer different questions. The handler/inner split
separates *userspace concerns* from *the work*. The core split separates *the
argument shape* from *the decision* — and it exists because the same syscall
arrives in two incompatible register layouts:

- **execve.** The native ABI passes an argument blob already concatenated in
  user memory; the Linux ABI passes a pointer array that must be walked and
  repacked, and has no single user address to hand over. Both front ends produce
  kernel-side buffers and call one core.
- **rfork.** The native ABI's registers are flags/stack/tls. A Linux `clone`
  arrives in a different order entirely, and on the call that matters carries
  *garbage* in three of them — values the boundary library's `__clone` moved
  from registers the caller never set. So the phenotype shell must supply
  translated values rather than hand the core a raw frame. The core takes its
  three arguments explicitly and the native reader is a four-line register read.

The gate-placement rule generalises to this shape and the code says so
explicitly. In execve, the multi-thread claim (thread-model C5; before it, an
up-front refusal) sits in the core rather than in each front end **so it cannot
be forgotten by one**. The argument blob's
packing contract is validated in the core for the same reason and a sharper one:
the stack builder *extincts* on a NUL count that disagrees with the argument
count, so a mis-packed blob from either front end must become a clean `-EINVAL`
before it reaches the loader. Validating once, below both builders, turns a bug
in either front end into an error return instead of a dead kernel.

### execve's ordering is the file's most consequential, and it is ordered by what can still fail

The sequence is: copy both user-side vectors into kernel memory (after this the
user addresses mean something else entirely) → resolve the program in the
**caller's** namespace, through the same helper every spawn uses so exec and
spawn cannot diverge on what is executable → build the whole new image in a
**detached** address space → claim the process (`exec_claim_or_drop`: with live
peers, doom them and wait until the caller is alone, [[sub-kernel-proc]]) →
commit → stamp identity → consume close-on-exec → rewrite the frame.

Two placements in that list are load-bearing and each carries its reason in the
source:

- **Detached build.** Nothing touches the calling process until the commit, so a
  load failure leaves it running its old image untouched. On failure the
  detached space is the only reference and its release drains whatever got
  mapped.
- **The claim comes after the last thing that can fail.** A refused claim
  (another exec, or a group death, holds the process) or one a group death
  abandons means this thread is dying too, so its error never reaches EL0;
  `exec_claim_or_drop` drops the new space and the program file and returns
  EAGAIN, and the caller dies at its EL0-return die-check. Claimed earlier, a
  load failure would have doomed the peers of a process that then keeps running
  its old image.
- **Everything that closes or renames happens *after* the last thing that can
  fail.** The name and executable-path stamps land after the commit, because a
  process advertising a program it is not running is worse than one that is
  briefly unnamed. Close-on-exec runs after the commit for the same reason and a
  second one: those closes *sleep* (a descriptor's teardown sends a 9P clunk),
  which is legal at that point and would not be earlier. It runs *before* the
  frame rewrite so no instruction of the new image can observe a descriptor that
  was supposed to be gone.
- **The phenotype is re-decided at the resolve, not inherited from the caller.**
  The new image's ABI shape is `phenotype_decide(crossed_pheno,
  territory_root_pheno)` — the `MPHENO_LINUX` flag the resolver crossed on the way
  to the binary, OR-ed with the territory's declared root phenotype ([[sub-kernel-territory]]) —
  and it is committed in `proc_exec_replace`'s single infallible region alongside
  the address-space swap, so the number space the next instruction meets and the
  memory it runs in flip together or not at all. This is [[inv-i43]]'s Design D:
  a native binary exec'd inside a Linux vivarium comes out native, because the
  shape follows the *image*, never the caller. It remains shape and not authority
  — the decision picks a syscall numbering, never a capability.

The frontier this exposes: the native execve **preserves the environment** and
takes no envp argument at all. That is the ABI meaning rather than a shortcut —
the request is `execv`'s, "run this program, keep my environment" — and a caller
that wants to replace the environment writes `/env` first. The projection is
staged before the commit so a later failure cannot have disturbed the caller's
own environment.

### The spawn-permission gate is two sites, and the split is the security property

`SYS_SPAWN_WITH_PERMS` and `SYS_SPAWN_FULL_ARGV` carry a `perm_flags` word of
`SPAWN_PERM_*` bits the parent asks to stamp on the child — `MAY_POST_SERVICE`
(the child may register a `/srv/<name>` server, [[sub-kernel-devsrv]]),
`CONSOLE_TRUSTED` (the SAK re-grant anchor), `CONSOLE_OWNER` (the Ctrl-C target),
the I-32 `MAY_RAISE_PAGE_BUDGET` above and its thread twin
`MAY_RAISE_THREAD_BUDGET` (bit 10, thread-model C6; the same one-hop gate, the
thunk's `proc_mark_may_raise_thread_budget`), the arm-6 `SESSION_HANGUP` (below), and
the (U) `SEAL` (bit 9; `NOTRACE` until the F5 widening) — which stamps
`PROC_FLAG_NODUMP` and `PROC_FLAG_NOTRACE` through the same one-way setters
`SYS_SET_DUMPABLE(0)` and `SYS_SET_TRACEABLE(0)` use. The bits have one writer,
`proc_seal` (`proc_seal_locked` for `proc_set_seat_service`, which holds the lock
already), and five callers: this arm, the two syscalls, the seat service, and since
2026-12-24 `SYS_ACCOUNT`'s CHILD, `sys_account_child_for_proc`, which sets `NOTRACE`
alone on its CALLER before the new handle stands ([[sub-kernel-accounts]]).
The mechanism is deliberately **two sites, and neither is the other's
redundancy**:

- **The grant gate runs at the entry, before a single user-VA byte is read.**
  `spawn_perm_grant_check` (`kernel/syscall.c`) adjudicates every requested
  bit against the *parent's* authority and rejects the whole call on any failure,
  placed ahead of the argument copy-in so a hostile caller cannot probe gate
  behaviour with a side effect — the same "check before the copy, where the check
  has no user-memory dependency" discipline the staging tiers use. Any bit outside
  `SPAWN_PERM_ALL` is rejected here outright.
- **The stamp runs at the thunk, in the child's own thread context, before
  `exec_setup`.** `apply_spawn_perms` (`kernel/syscall.c`) translates the
  parent-vetted bits into their `proc_*` marks in the child, and its placement —
  before the image is set up, hence before any
  user-mode instruction of the child — is the whole point. The naive "spawn, then
  mark the returned pid" pattern leaves a window in which the child, scheduled
  onto another CPU between the parent's spawn-return and its next syscall, reaches
  `SYS_POST_SERVICE` before the mark lands; baking the stamp into the thunk closes
  it structurally, because no `userland_enter` runs before the stamp.

The per-bit rules are where the trust model lives, and one distinction is
load-bearing:

- **`CONSOLE_TRUSTED` is console-attach-only and never delegable.** A process
  that can post services must not be able to confer the console-trust used for
  hostowner elevation — that would collapse [[inv-i27]] — so only a
  console-attached process grants it.
- **`MAY_POST_SERVICE` is holder-delegable: console-attached OR an existing
  holder** (the A-5b one-hop delegation). This is what lets init — the console
  root — confer it on `/sbin/login`, which, now a holder, re-confers it on the
  per-user proxy, neither later link being console-attached. It is the same
  one-hop shape the I-32 raise authority takes, applied to a different bit.
- **`CONSOLE_OWNER` takes console-attached OR the session factory**
  (`PROC_FLAG_SESSION_REGISTRY`, which joey gives only login). A console owner's
  every thread reads `/dev/cons` into INTERACTIVE with no ration, and
  `MAY_POST_SERVICE` is held by OS servers and a session's own compositor.
  Login's session shell is the tree's one grant.
- **`SESSION_HANGUP` takes the same holder-delegable one-hop shape** (arm-6,
  IDENTITY-DESIGN 9.9.1), and its `apply_spawn_perms` arm is the only one in the
  family that does two steps: `proc_setsid(child)` — the child becomes a fresh
  session leader (the leader-guard passes because post-`rfork` it still carries
  the parent's pgid, not its own pid, and a spawn with a `SPAWN_EXT_JOB` tail
  beside this bit is refused `-T_E_INVAL`) — then `proc_arm_session_hangup`. A refused
  setsid (another thread of the spawner made the child a group leader before its thunk
  ran) makes `apply_spawn_perms` answer false, and both thunks end the child with
  `fail-session`: its spawner holds the pid and would take it for a session's leader, and
  its jobs would outlive it. An arming that is refused because the machine is closing
  ([[sub-kernel-power]]) ends the child the same way, and so does an identity that is refused
  for that reason (`proc_spawn_identity`), with `fail-closing`. The [[sub-kernel-death]] hangup hook re-checks `sid == pid`
  regardless. Test: `spawn_job.a_refused_session`.
  The bit confers no cross-authority reach: a hangup-armed leader can only
  terminate members of *its own* fresh session and what that session started (all of them
  its descendants), so the gate —
  console-attached OR a `MAY_POST_SERVICE` holder — is about *who may set up a
  self-reclaiming session*, not kill authority; the termination is kernel
  session-*lifecycle* ([[sub-kernel-death]]), so [[inv-i26]] is untouched. login's
  session shell (`ut`) and graphical session (`halcyond`) are spawned with it.

None of these is a `cap_mask` bit and none is `rfork`-propagated: each is a
`perm_flags` *spawn-time* decision, so I-2 — the fork-grantable capability set
only reduces — is untouched by the whole family. The backstop for the two-site
split is an `extinction` at the tail of `apply_spawn_perms`: a bit outside
`SPAWN_PERM_ALL` surviving to the thunk means the entry gate failed to reject it,
which is a kernel invariant violation, not a runtime error.

### The capability is checked once, at mint, and the object type carries it after

The JIT surface is the clearest instance of the pattern that makes the layering
rule tractable. Emitting executable code requires a capability — but only the
create call checks it. Neither the publish call nor the teardown call re-checks
anything, and that is deliberate rather than an omission: publish requires its
range to lie inside a live VMA whose Burrow is of the code type, and only the
capability-gated create mints one. Teardown is explicitly reasoned about in the
source — releasing memory you already own is not an exercise of the emit
authority, and gating it would turn a capability expiry into a leak.

So the authority is enforced by *kernel-minted object type*, not by repeating a
capability check at every touch. A re-check would be the weaker design: it has
to be added to each new operation, and forgetting one is silent.

**Since B-2a (2026-10-07) the create allocates nothing.** `sys_jit_create_region`
mints a demand-zero code Burrow and installs both aliases; it charges nothing
and needs no contiguous block, so its `-ENOMEM` now means a VMA, gap or slab
failure, never "the pool could not be zeroed up front". Each page is committed
and charged once by its first touch through either alias
([[sub-kernel-fault]]). `SYS_JIT_DESTROY` reads the region's footprint --
resident pages plus pagemap nodes, exact because every commit runs under
`as->lock`, which destroy holds -- and refunds it only when both unmaps
succeed; a surviving alias keeps the charge for a retry or for exit, where the
count dies with the address space. A region can be 128 MiB, so since 2026-12-25
destroy takes its leaves out 256 pages at a time with the lock free in between
(`burrow_piece_pause`), asks for the region anew in each hold, and frees the pages
after the last one (`long_loops.jit_destroy`, `.jit_free`, `.jit_destroyed_beside`).
Nobody sees that: the page of a leaf that is gone is still there, and a touch puts the
leaf back until the last hold takes both mappings. `SYS_ICACHE_SYNC` walks the range slot by
slot under `b->lock` and syncs only committed pages: an uncommitted slot holds
nothing the caller wrote, and its own commit will invalidate it. A page it
reads stays valid after the lock drops, because no code slot is ever emptied or
swapped while the region lives and the call holds a ref. The walk is bounded
by the caller's own length (`JIT_REGION_MAX` / page size slots).

**Since B-2b (2026-10-07) every alias goes at a random address, and a region
can be born sealed.** `jit_place_locked` takes a random page of the burrow
window as its start and the first gap at or above it, wrapping to the base
when nothing above fits; the window is about 2^34 pages, so the start cannot be
guessed although the pick is not uniform over gaps. First-fit had put the
writer directly below the exec alias that every return address names, the one
mapping an exploit wants. The random words are drawn BEFORE `as->lock` (the
CSPRNG may reseed, which is no work for a spinlock), and with the CSPRNG
unseeded the call fails `-EAGAIN` rather than fall back to a predictable
address. A random alias costs its own page tables while it lives; they go back
with its last leaf ([[sub-kernel-mmu]]), so create/destroy churn does not
accumulate them.

`SYS_JIT_CREATE_SEALED` (`sys_jit_create_sealed_region` under the
`_for_proc` copy-out, the split SYS_JIT_CREATE has, so the kernel tests drive
the mechanism with a kernel source) checks `CAP_JIT` before any argument, then
the length (1 .. `JIT_SEALED_MAX`) and that exactly one source is named. It
mints a code Burrow and fills it page by page with NO lock held -- the copy
from user memory can fault, and the fault path takes `as->lock` -- because
nothing else can reach the Burrow yet (no handle, no mapping) and the charge
is CAS-safe without the lock: charge one page, allocate it, give it the
demand-zero commit's `cow_page_set_sole`, copy, sync it to the I-cache,
install it in the slot table. Only then, under `as->lock`, is the one alias
placed and mapped `VMA_PROT_EXEC` -- execute-only ([[sub-kernel-vma]],
[[sub-kernel-mmu]]) -- so no state of the region has a writer or an
EL0-readable view. Any failure frees the Burrow and refunds exactly its
footprint (pages plus pagemap nodes), read before the free. `SYS_JIT_DESTROY`
accepts the sealed alias's base: one unmap, and the footprint refunded iff it
succeeds. The secret the region keeps -- a write thunk's burned-in writer base --
holds only because every kernel copy of user memory is an unprivileged access
([[sub-kernel-uaccess]]).

### The FS handlers carry the identity gate, and walk-open sets the handle rights

Three A-3 touches live on the FS-mutation and walk-open handlers, all in this
file. First, the **identity gate reaches FS mutation** (A-3b/F2): once `dev9p`
enforces (`dev->perm_enforced`), `sys_rename_handler` runs
`perm_check(PERM_W | PERM_X)` on **both** parent directories — POSIX rename
needs write+search on source and destination — and `sys_unlink_handler` on the
parent, mirroring `sys_walk_create_handler` and gated on the same flag so a
non-enforcing Dev (devramfs, whose leaves have no `.rename`) is unaffected.
Before A-3b these gated on `RIGHT_WRITE` alone, so an `O_PATH`-born `R|W` handle
to a no-`other-w` directory could rename or unlink its entries once the FS
enforced; the `perm_check` closes that. The *check* is [[sub-kernel-perm]]'s;
the *placement* — in the handler, behind `perm_enforced` — is this file's.

Second, **walk-open sets the handle rights** (A-3b/F1): it derives the envelope
from `omode` via `rights_for_omode` (so the capability axis cannot exceed the
access `perm_check` validated) and then ORs `RIGHT_TRANSFER` as caller policy —
with one exception, the `T_OPATH` walk-only handle, born `R|W` with NO
`RIGHT_TRANSFER` (the confined-storage navigation base). `rights_for_omode`
itself sets neither the transfer bit nor the `T_OPATH` base; both are decided
here, at the mint site — the same "policy lives at the caller, the pure map
lives in the leaf" split as the gate-placement rule above.

Third, **the attach handlers assert the caller's identity** (M4): `sys_attach_9p`
and `sys_attach_9p_srv` substitute the calling Proc's kernel-stamped
`principal_id` for the userspace `n_uname` Tattach field (still validated for
ABI hygiene, then superseded). Against a trusted-local Stratum server this is
inert — the live identity channel is `SO_PEERCRED` ([[sub-pouch-net]]) — so
`n_uname` is forward-compat for a v1.x foreign server that honours it but has no
peer-cred, gated behind a recorded trust-stamp seam
([[seam-nuname-trust-stamp]]). Under the identity cape the attach asserts no
identity at all: `n_uname` goes out as `PRINCIPAL_NONE` (next section).

The pipe attach also stamps the session's ends for `/ctl/9p-sessions`
([[dec-2026-10-06-9p-sessions-ends]]): the attaching Proc's principal,
loaded with acquire, and `PRINCIPAL_INVALID` for the server, which the kernel
cannot name behind a caller-supplied transport. The `/srv` attach stamps both
ends inside the shared helper ([[sub-kernel-ninep-attach]]).

**`SYS_CHDIR` stores where the walk landed** (2026-10-06,
[[dec-2026-10-06-chdir-physical]]). It joins the argument to the cwd verbatim,
resolves the join from the Territory root with `stalk_landed`, X-checks the
directory, and stores the name the resolver reports ([[sub-kernel-stalk]]); a
name that does not walk back to the same node fails the call. The
name lands in the argument's own scratch buffer, which is free after the join,
so the handler's frame does not grow. Until then the handler stored a lexically
cleaned copy of the join, which named a different directory from the one
validated whenever a link stood in the path.

**One resolver, its errno (2026-10-06).** `sys_dir_landed_name` is the steps
above as one function, shared by `SYS_CHDIR` and the spawn's cwd tail (below).
It answers each refusal's errno: `T_E_NOENT` for a missing component,
`T_E_NOTDIR` for a target that is not a directory, `T_E_ACCES` for a refused
search (the walk's or the final X check's), `T_E_INVAL` for an empty, over-long
or NUL-bearing path or a name the walk cannot name back, and a failing stat's
or re-walk's own errno (`T_E_IO` when it carries none). A walk's own reason crosses
as it does for `SYS_OPEN`, and only a miss reads `T_E_NOENT` (ERRORS.md ER-2).
`SYS_CHDIR` passes
it through, with `T_E_FAULT` for a bad buffer
and `T_E_NOMEM` for the store; until then it answered every failure the bare -1
that pouch and Go read as `EPERM` (ERRORS.md's binding rule). The landed name
may overwrite the path it came from, which is how chdir keeps its frame.

**The spawn's cwd tail (2026-10-06, [[dec-2026-10-06-spawn-cwd]]).** When the
record's `ext_flags` carries `SPAWN_EXT_CWD`, `sys_spawn_full_argv_handler` reads
the 16-byte tail at the record's address + 104 -- never otherwise -- after every
other field's checks, refuses a nonzero `cwd_flags` with -1, a `cwd_len` of 0 or
past `SYS_OPEN_PATH_MAX` with `T_E_INVAL`, and copies the path into a kmalloc'd
buffer (the frame already carries the allowance bundle).
`sys_spawn_full_argv_cwd_for_proc` is now the gate site; after the perm,
budget, allowance and identity gates it resolves the path with
`sys_dir_landed_name` in the spawner, so a bad cwd fails the spawn with chdir's
errno before any child exists. The body joins a relative image name to the
landed cwd rather than the spawner's, as a child that changed directory before
it ran would resolve it, and carries the name inline in the spawn args (as it
carries `name`); the thunk installs it as the child's dot first, before it frees
the args, and an allocation failure there ends the child (`fail-cwd`) with the
thunk's other pre-EL0 failures. The spawner's own dot never moves: the child's
Territory is rfork's clone.

**The spawn's thread-budget tail (thread-model C6, ARCH 7.3.5).** When
`ext_flags` carries `SPAWN_EXT_THREADS`, the handler reads the 8-byte
`sys_spawn_ext_threads` tail (`thread_budget`, `threads_flags`) after the cwd
tail when `SPAWN_EXT_CWD` is set too, else at the record's address + 104. It
reads it before the cwd tail, as it allocates nothing: an unreadable tail is
`T_E_FAULT`, a nonzero `threads_flags` -1 (the unknown-bits rule), a
`thread_budget` of 0 `T_E_INVAL` (clear the bit to inherit). The gate site
(`sys_spawn_full_argv_cwd_for_proc`, its trailing `req_threads`, 0 = inherit)
resolves it with `proc_spawn_thread_budget_resolve` ([[sub-kernel-proc]]) and
refuses -1 on a 0 answer; the args carry the decided budget and the thunk
stores it in the child before EL0, while the thunk is the child's only thread,
so no admission has read the value it replaces. A held spawn returns only
after that stamp (it parks later), which is what lets a caller read the
budget at once. The one that a stop of the child alone ends can return before
it ([[sub-kernel-birth-hold]]). Regressions: `spawn_cwd.thread_budget_resolves`
(`kernel/test/test_spawn_cwd.c`, which holds the cwd tail's `spawn_cwd.*` too);
the `sys_spawn_full_argv.*` validate legs (`kernel/test/test_sys_spawn_full_argv.c`); joey's `probe_thread_budget`
([[sub-stratum-boot]]) drives the real ABI, both tails included.

**The spawn's environment tail (2026-10-28, [[dec-2026-10-28-spawn-env]], restated in
[[dec-2026-10-29-spawn-env-r2]]).**
When `ext_flags` carries `SPAWN_EXT_ENV`, the handler reads the 16-byte
`sys_spawn_ext_env` tail at the record's address + 104 plus the cwd tail's 16
and the thread tail's 8 when their bits are set. It checks the fields before it
allocates anything: an unreadable tail is `T_E_FAULT`, a nonzero `env_flags`
-1 (the unknown-bits rule), an `env_len` past `SYS_SPAWN_ENV_DATA_MAX`
`T_E_2BIG`, a block that is not user memory `T_E_FAULT`. After the cwd copy it
copies the records once into pages of the call, and nothing reads the user
block again, so a peer thread rewriting it cannot change a record between the
check and the use. The gate site is now `sys_spawn_full_argv_env_for_proc`
(`sys_spawn_full_argv_cwd_for_proc` became the kernel-test wrapper with no
environment). After every gate, the cwd and the lookup of the program the body
builds the child's environment with `env_from_block` ([[sub-kernel-content]]), so a malformed block fails the
spawn with that errno before any child exists. It hands the built group
to the child in the spawn args and forks with `RFCENVG`, so the child is born
with no environment rather than a copy of the spawner's; a refused spawn
frees the group. A static assert pins the
offset arithmetic to the cwd and thread tails, so a tail on another lower bit
fails the build until the handler counts it. The thunk installs it first, before the cwd and before
`exec_setup_from_spoor` projects `/env` onto the new stack: an install cannot
fail, and once it has run the group is the child's and is freed with it on
every exit below. The spawner's own environment never changes. Regressions:
`spawn_env.*` (`kernel/test/test_spawn_env.c`: the parse and its refusals, `.`
and `..` among them against `.a` and `...`, the in-place refill, a held child's
environment against the block with its first id 1 (born empty, not a refilled
copy), the inherit control and an empty block, refused spawns that make no
child, and a spawn of a missing program whose built group the live Env count
sees freed); the
`sys_spawn_full_argv.validate_req` leg for the new bit; joey's
`probe_spawn_env` ([[sub-stratum-boot]]) drives the real ABI, the tail after
each earlier tail included.

When `ext_flags` carries `SPAWN_EXT_ACCOUNT`, the handler reads the 8-byte
`sys_spawn_ext_account` tail after the lower tails whose bits are set: an unreadable tail is
`T_E_FAULT`, a nonzero `account_flags` -1 (the unknown-bits rule). It resolves the handle last,
just before the entry, as `T_E_BADF` when it is absent or another kind, and holds it across
the entry, so the child is born under that account and receives no handle to it. The tail
carries the account and no authority beyond naming one the caller already controls
([[sub-kernel-accounts]]).

**The spawn's root tail (`SPAWN_EXT_ROOT`; `docs/BROWSER-IPC-DESIGN.md` 10).** The handler reads it
after every lower tail and resolves the directory last, holding it across the entry: `T_E_BADF`
for no handle or no read right, `T_E_NOTDIR` for a file, `T_E_INVAL` for a `root_fd` or
`SPAWN_ROOT_CONFINED` beside `SPAWN_ROOT_NONE`, so each of the three states has one form. The entry refuses it together with a cwd (`T_E_INVAL`), because a cwd is
resolved in the spawner's namespace. The program is resolved there too, before the child
exists. The directory becomes an UNOPENED Spoor first (`stalk_unopened`, [[sub-kernel-stalk]]),
because a 9P server refuses a walk from an open file (`spawn_root.an_open_directory`). That is no
lookup: it asks the spawner for no search permission and does not cross a mount on the
directory, which goes to the child with its `noexec` mark (`spawn_root.the_directory_itself`).
`rfork_internal` then sets the child's own clone before it publishes the child: `territory_chroot`
and "/" as the cwd for a directory, the confined mark beside it with `SPAWN_ROOT_CONFINED`, and `proc_confine` for none
([[sub-kernel-proc]]). An interpreter
is so looked up in the child's namespace. Tests of the confined child with a root:
`spawn_root.confined_with_a_root` (what it reaches and every refusal below, each beside a child with the same root and
without the flag, which gets code and starts a program), `a_joined_root` (a union as the root: every member, both ways), `ends_with_its_parent`, `the_tail`.

**The spawn's job tail (`SPAWN_EXT_JOB`; `docs/PTY-DESIGN.md` 4.1).** The handler reads it after
every lower tail: `T_E_FAULT` for a tail that is not there, -1 for an unknown flag or a nonzero
reserved word (the unknown-bits rule), `T_E_INVAL` for a negative group or a `tty_fd` without
`SPAWN_JOB_FOREGROUND`. The terminal is looked up last, as `SYS_TTY_SET_FG` looks it up, and its
Spoor is held across the entry, so the transport the kernel compares stays the one the handle
named. The entry asks `pts_tty_may_set_fg` before anything is made ([[sub-kernel-pts]]);
`rfork_internal` judges the group and writes both ([[sub-kernel-proc]]). Tests: `spawn_job.*`,
of which `the_tail` reads the tail behind each combination of lower ones a caller can send.

**`SYS_PUTS` is the log.** It hands its bytes to `cons_log_write`, not to `cons_output_write`: the same writer,
but a renderer may keep the log off its screen ([[sub-kernel-cons]]).

**What a confined Proc is refused here** ([[dec-2026-12-22-b4-confinement]]). `SYS_PUTS` answers
`-T_E_ACCES` before it looks at its arguments: it needs no name, so nothing else stands between
such a Proc and the terminal a password is typed at. `SYS_ATTACH_9P` and `SYS_ATTACH_9P_SRV`
answer it too ([[dec-2026-12-22-b4-sessions-and-rings]]): such a Proc could be the server itself,
over two pipes, and what a client keeps of a server's files is kernel memory in no budget
([[sub-kernel-ninep-client]]; witness `spawn_root.no_server_of_its_own`). `exec_map_vouched` answers no for every file.
`SYS_RFORK` and the spawn calls pass up `rfork_internal`'s `-T_E_ACCES`; every other failure of
SYS_RFORK is still -EAGAIN. SYS_WSTAT asks it for `RIGHT_WRITE` on every axis (below).
`sys_tty_fd_op_for_proc` answers `-T_E_ACCES` for ACQUIRE, SET_FG and CONT, before the fd is looked
at: the Proc is in its parent's session (vote 23, [[dec-2026-12-22-b4-same-file-again]]; witness
`pts.syscall_gates`), and the phenotype's TCSETS on the console answers it EPERM, as it does a Proc of
another session (`vivarium.ioctl_cons_identity_and_gate`). SET_FG's second word has the group it expects in front in its high
half (`sys_tty_groups_word`, `TTY_SET_FG_IF`), which was refused when it was not zero; CONT's is one number, as before. A new
system call that reaches a console, a name or another process without a
handle has to ask `proc_confined` too.

**A file it was given stays as it was given.** The rights are on the handle, and a second handle to
the same file would have rights of its own. Four calls could make one, and each is closed:
SYS_OPEN and SYS_OPEN_CREATE from a file (for every Proc, below); SYS_MOUNT, whose source may be a
file for the read right, answers a confined Proc `-T_E_ACCES`, because a mounted file has a name and
a name opens with the user's authority; Loom's `LINK`, which gives it a second name, asks for the
write right on it ([[sub-kernel-loom]]); and SYS_WEFT_MAP, whose mapping is read and written, asks for
both rights. SYS_WEFT_MAP asks no right of anybody else ON PURPOSE: libtapestry, SDL, Mesa and
Lictor open the map file for reading and write through the mapping (witness
`9p_srvconn_transport.weft_map_of_a_confined`, both ways). SYS_WALK_OPEN refuses an empty name and a
file, SYS_CHROOT a file. An `O_PATH` handle is born with the write right, so SYS_WSTAT through one is
allowed: a parent that hands one over gives that.

**A lookup by path without a root is `T_E_NOENT`** in every native call and in the
phenotype's unlink; a `FROM_ROOT` directory argument of rename and unlink gets it from
`sys_no_dir`. The older spawn calls answer -1 to every refusal, this one included. Tests:
`spawn_root.*`, whose `no_path_resolves` runs each call with a root and then without.

### The identity cape: one admission rule per word, a stamp before publication, two inners (2026-09-23)

The cape (IDENTITY-DESIGN 3.2, HAUL-DESIGN 4.7) enters this file on two ABI
words. `SYS_ATTACH_9P` takes an x5 `flags` word and `SYS_ATTACH_9P_SRV` an x4
one, and every caller passes it (the #112 discipline).
`sys_attach_9p_flags_ok(flags, srv)` is the one rule: the pipe attach takes
`SYS_ATTACH_9P_CAPE` (and, since LR-1, `SYS_ATTACH_9P_REMOTE`, below), the
`/srv` attach takes the per-attach `LOOSE` opt-in, and every other bit is
refused with the bare -1 before any handle lookup. Over `/srv` the cape is the poster's decision (DMSRVCAPE, read off the
conn by the shared helper); the attacher's flag was withdrawn from
`SYS_ATTACH_9P_SRV` on 2026-09-24 (B), before it was ever pushed. On the create word the service-post
bits (three at the cape, four since LR-1) share one derived mask, `SYS_WALK_CREATE_DMSRV_BITS`:
- the `/srv` post branch admits a perm only through `sys_srv_post_perm_ok`:
  nothing outside the mask, and `DMSRVCAPE` only beside `DMSRVBYTE`, because a
  byte-mode attacher holds the raw transport and a 9P-mode opener never does;
- the fd create and the path create refuse any of the bits with `-EINVAL`
  before a Dev sees the perm.

A new service bit joins the mask once, and all three sites follow.

The pipe handler decides its cape itself, in this order:
1. `n_uname` goes to `p9_attached_create` as `PRINCIPAL_NONE`, because the
   Tattach happens inside the create;
2. `p9_client_set_cape(principal_id, primary_gid)` stamps the still-private
   client;
3. only then does `p9_attached_root_spoor` publish the root.

No stat can run on the session before the stamp, and the Larder is per-client,
so nothing uncaped is ever cached for it. The `/srv` handler passes its flags
through, and [[sub-kernel-ninep-attach]]'s `srvconn_attach_dev9p_root` decides
there, because a caped byte connection capes an attach that passed no flag.

Two handlers thin to inners so the cape's refusals are testable without EL0, in
the `sys_open_create_kpath_for_proc` pattern:
- `sys_attach_9p_srv_for_proc` takes a kernel aname. The handler copies it
  first; every refusal before the attach is the bare -1, so moving the copy
  ahead of them changes no answer.
- `sys_walk_create_kname_for_proc` takes a kernel name NUL-terminated at its
  length and repeats the handler's checks. A kernel caller meets the same
  refusals; a syscall already passed them, so its precedence is unchanged.

Both keep their gates in the inner, as the first Prosecution rule requires.
Tests: `dev9p.walk_create_refuses_dmsrv_bits`, `srv_client.cape_post_syscall`,
and the `/srv` legs of `9p_srvconn_transport.cape_attach`.

### The remote declaration rides the cape's two paths (LR-1, 2026-09-28)

The operator's `la` vote puts a display label on the 9P session (HAUL-DESIGN
4.8, [[dec-2026-09-28-remote-label-carrier-r2]]). It enters this file on the
cape's two words:
- the pipe attach admits `SYS_ATTACH_9P_REMOTE` (0x4) beside the cape. The
  `/srv` attach refuses it like any unknown bit, because over `/srv` the
  poster declares;
- `SYS_WALK_CREATE_DMSRVREMOTE` (bit 22) joins `SYS_WALK_CREATE_DMSRV_BITS`,
  so the fd create and the path create refuse it with no new code.
  `sys_srv_post_perm_ok` admits it with either mode: the cape's byte-mode
  rule protects an authority, and a label grants none.

The label grants nothing, and one thing in the kernel does read it: a session that
carries it, or the cape, caches in the user pool even when the system attached it
([[sub-kernel-larder]], "Whose memory").

`spoor_create_install`'s devsrv branch hands the bit to
`devsrv_post_listener` as `remote`. The pipe inner stamps
`p9_client_set_remote` after the cape and before `p9_attached_root_spoor`
publishes the root, under the cape's ordering argument. Nothing in this file
reads the declaration after the stamp. Its one reader anywhere is
`territory_format_ns` ([[sub-kernel-territory]]).

Both attach inners also name the root they mint, for `/proc/<pid>/ns`, by the
file its session came over (operator vote 2026-09-28):
`dev9p_stamp_origin(root, tx)` in the pipe inner (a pipe has no name, so its
device spec, `#|`) and `dev9p_stamp_origin(root, conn_spoor)` in the /srv
inner (the connection's `->path`, which stalk's adoption arm set to the opened
`/srv/<name>`), each after the root is minted and before `handle_alloc`
publishes it ([[sub-kernel-ninep-dev9p]]). `sys_attach_9p.names_root_by_its_pipe`
and `9p_srvconn_transport.srv_attach_names_root` drive the real inners: a
pipe's device spec; a named connection's own Path, shared, then a nameless
one's `#s`; the Path's count back to one once both Spoors are gone.

The pipe handler thinned to a third inner, `sys_attach_9p_for_proc` (a kernel
aname), so its own rules are testable without EL0. The handler now copies the
aname before the `n_uname` and flags refusals and before the transport lookup.
Every refusal there is the bare -1, so the reordering changes no answer, and a
faulting copy no longer has two transport references to release.

Tests:
- `sys_attach_9p.declarations`: the inner over pre-staged pipes, reading each
  flag word's cape and remote marks back off the client; the refusals send
  nothing;
- `sys_attach_9p.rejection_paths`: every refusal before the wire, beside an
  admitted control;
- `srv_client.remote_admission` (both predicates, bit by bit),
  `srv_client.remote_post_syscall`, the REMOTE rows of
  `dev9p.walk_create_refuses_dmsrv_bits`, and
  `9p_srvconn_transport.remote_attach_srv`.

The LR-1 sabotage boots turned each of these mutants red on its predicted
test: the pipe mask dropping REMOTE, the `/srv` mask admitting it, the pipe
stamp deleted, the `n_uname` check deleted, the mask without REMOTE, and the
post branch ignoring the bit.

### SYS_WSTAT is the third FS identity gate, and it splits metadata from content

`sys_wstat_handler` thins to `sys_wstat_for_proc(p, h, valid, mode, uid, gid,
size, times)` — the handler/inner split that makes the gate testable without a
live EL0 thread (the #37 pattern). The handler's one piece of work is the x6
copy-in: the two `struct t_timespec` (atime, mtime) are read from the caller only
when `ATIME_SET` or `MTIME_SET` is in the mask, so the residue a chmod or a "now"
leaves in x6 is never touched; an unreadable pointer is EFAULT. The mask's shape
(`wstat_mask_check`: a known bit, no reserved one, no `_SET` without its time)
is checked before the copy, so a malformed mask is EINVAL whatever x6 holds; with
the copy first, joey's `_SET`-alone leg answered EFAULT on its first device run
(lease 5), an errno that depended on register residue. The inner takes a
kernel copy. It validates structurally first, each refusal EINVAL: at least one
known `valid` bit and no reserved one (so a future `T_WSTAT_*` cannot be silently
dropped), no `_SET` bit without its time bit, the mode masked to the rwx nine
(setuid/setgid/sticky reject), `uid`/`gid` rejected on the invalid sentinel, a
`size` with its sign bit set rejected up front, and an explicit time with a
negative second or an nsec outside [0, 999999999]. Only a `_SET` entry is read
and checked; the Dev is handed a local copy holding those entries alone, so the
other slot never travels.

**The fd is kind-gated, not rights-gated — for the metadata axes.** The handle
need only be a `KOBJ_SPOOR` of *any* rights (it rejects `KOBJ_SRV`), so `fchmod(2)`
/`fchown(2)` work on an fd opened `O_RDONLY`: the authority to change metadata is
the *identity* axis ([[sub-kernel-perm]]'s `perm_wstat_check`), never the handle's
byte-I/O envelope (#47 — the "fchmod on a read-only fd is correct" semantic is
carried at [[sub-pouch-fs]] and [[sub-kernel-dev]]). The old `RIGHT_WRITE` gate
guarded nothing — the caller can re-walk the path — while breaking POSIX; the #46
endowed-fd exception is the same rule, a rights-stripped handle passed cross-Proc
still wstats iff the *receiver* passes the identity check.

A **confined** receiver ([[dec-2026-12-22-b4-confinement]]) is asked for `RIGHT_WRITE` on
these axes too: it has no path to walk again, so its handle is all the authority there is, and
a file given to it for reading must not have its mode changed by it, though it runs as the
file's owner (audit round 2, C2-4; `dev9p.wstat_readonly_fd`).

**`T_WSTAT_SIZE` is the exception: a truncate is content, so it alone demands
`RIGHT_WRITE`** — the POSIX `ftruncate` model, gated on the open-time W that the
[[sub-kernel-stalk]] walk already checked, so no identity re-check applies to it
(the policy side of this split is [[sub-kernel-perm]]'s `T_WSTAT_SIZE`-has-no-arm
reasoning). That split opens a hole this handler closes: an `O_PATH` (`CWALKONLY`)
handle is born `RIGHT_WRITE` but is `perm_check`-exempt at open, so its write right
is *hollow* — a truncate through it would mutate a file the caller has no W on. The
#81 read-bypass close ([[sub-kernel-stalk]]'s reject of read/write/readdir on a
navigation handle) is therefore **extended to the size axis here**: `T_WSTAT_SIZE`
with `CWALKONLY` set is rejected. A navigation handle is not a byte-I/O channel,
and truncate is byte I/O.

**The metadata policy check is placed here; the policy itself is not.**
`perm_wstat_check` runs for `{MODE, UID, GID}` and the time bits, only on a
`perm_enforced` Dev, reading the file's *current* stat first — the who-may
adjudication is [[sub-kernel-perm]]'s table (owner or CAP for a time, also
write permission for the touch, both times to "now"). A size-only call skips it (its identity check
was the open-time `perm_check`). Since #47 this is the *sole* write-authority gate
on the mode/uid/gid/times path: load-bearing, not additive to a handle right. The
times, like chmod, work through an `O_PATH` handle, which is how a path-form
`utimensat` reaches them.

**Every refusal answers its errno** (G12, operator vote 18 of 2026-10-22; until
then a flat -1): EINVAL for the structure above, EBADF for a handle naming no
Spoor and for a truncate through a handle without `RIGHT_WRITE` or through
`O_PATH`, EFAULT for x6, EACCES for the policy's denial, EOPNOTSUPP for a Dev
with no `.wstat_native`, and a stat's or the Dev's `-errno` by `wstat_dev_errno`,
which is `SYS_FSTAT`'s rule (a value in [-4095,-2] as itself, EBADF and anything
else as EIO, so a live fd is never blamed). The denial is EACCES, never EPERM:
`-EPERM` is -1, the pouch seam's EIO sentinel ([[sub-pouch-seam]]). The POSIX
front ends answer EPERM where ownership is the only refusal; the vivarium's
fchmodat does so here, turning the inner's EACCES into Linux's -EPERM.
Witnesses: `dev9p.wstat_times_wire`, `dev9p.wstat_times_einval`,
`dev9p.wstat_times_permission`, `dev9p.wstat_errnos`, and the errno-asserting
legs of `dev9p.wstat_readonly_fd` / `dev9p.wstat_size`.

### Positioned byte I/O reuses the read/write inner with the cursor held still

`SYS_PREAD` (85) and `SYS_PWRITE` (86) are POSIX positioned I/O: a byte transfer
at a caller-supplied absolute offset that **never reads or advances the fd
cursor**. The absence of cursor traffic is the contract, not an optimisation —
`io.ReaderAt`'s documented parallel-use guarantee, and every archive and loader
reader built on it, rides on two positioned ops sharing no mutable state, and no
Seek+Read emulation can provide it.

The kernel half is thin because the Dev vtable **always** took an explicit offset
— the Plan 9 `Dev.read(c, buf, n, off)` shape — and the per-Spoor cursor is
syscall-layer sugar. So `sys_read_for_proc` and `sys_write_for_proc` were
refactored onto a shared inner (`spoor_read_common` / `spoor_write_common`)
carrying a `positioned` flag: cleared, it reads `c->offset` and advances it after
the transfer; set, it passes the caller's offset straight through and touches the
cursor on no path. The read side's cursor is an acquire load and a release
advance (`__atomic_add_fetch`, 2026-11-13): what a Dev published beside the cursor
before its read returned, devctl's `/ctl/procs` snapshot in `Spoor.aux`, is seen
by the next read at the advanced cursor on another CPU. As plain accesses, a
second thread sharing the open file could see the advanced cursor and not the
snapshot, and read end of file in the table's middle (audit round 29 F2). Two
threads reading one open file at once still share one cursor, as on Plan 9;
only the ordering is promised. The add keeps two reads from losing an advance,
but the cursor's other writers stay plain (`spoor_write_on`, weft's fast paths,
lseek, readdir's cookie), and a read and its advance are not one step: two
readers can both read the bytes at one cursor. POSIX 2.9.7 asks read, write and
lseek on a shared regular file to be atomic with respect to each other (Linux's
`f_pos_lock`); that is owed, as its own item.

Three positioned-specific gates guard the offset, and their ORDER is load-bearing:

- **`off < 0` is rejected before the handle lookup.**
- **A non-seekable Dev is rejected with the POSIX ESPIPE shape**, and the check
  sits *before* the `len == 0` short-circuit — so even a zero-length positioned
  probe on a pipe, cons, or `/srv` stream reports the refusal instead of
  succeeding as a cursor-free no-op. `dev->seekable` (true only for devramfs and
  dev9p) is what marks a byte-offset Dev.
- **`len > INT64_MAX - off` is rejected** as a `u64`-arithmetic overflow guard, so
  the offset addition never wraps.

A buffer the range check refuses (outside the user half, or NULL with a nonzero
length) answers -T_E_FAULT before any of them, as `SYS_READ` / `SYS_WRITE` do
(#100); until B-3b it was a flat -1, which Pouch read as EIO
(`sys_prw.bad_buffer_is_efault`, with an in-range buffer as its control).
Everything else is byte-identical to the cursored path: the ref-held lookup, the
`CWALKONLY` reject, the errno clamp. One asymmetry is worth holding onto — a
copy-out fault mid-`pread` loses nothing, because the cursor never moved and the
caller can repeat, unlike `SYS_READ`'s consumed-bytes-lost window. The one known
divergence is consumer-side, not here: the Go `syscall.Pread`/`Pwrite` wrapper
returns `(0, nil)` on a `len == 0` call rather than trapping, because indexing an
empty slice panics — so a zero-length positioned op on a non-seekable fd is seen
as success by that one caller where the kernel reports the ESPIPE-shaped refusal.
The soundness pin on the metadata sibling — `dev_register` extincts a
`wstat_native` Dev that is not `perm_enforced`, since `perm_wstat_check` is the
only write-authority gate there — lives with the Dev registration
([[sub-kernel-dev]]), not here.

### The native descriptor handlers and the create order (B-3b)

HANDLE_FLAGS_GET / FLAGS_SET / DUP_TO (129-131) are thin `_handler` wrappers
over `sys_handle_*_in(p, ...)` bodies, so the kernel tests drive the real
argument checks on a synthetic Proc (`sys_handle_*_for_test`). DUP_TO's
DUP_LOWEST flag never narrows a floor: one at or past `HANDLE_NUMBER_MAX` is
CLAMPED to it and handed to `handle_dup_posix_checked`, which tests the source
first and answers the floor EINVAL second -- a closed fd is EBADF whatever the
floor, and a 64-bit floor such as 2^32+10 cannot alias slot 10. The Linux
F_DUPFD arm does the same and passes EBADF and EINVAL through.

`spoor_create_install`'s A-2d parent check now asks existence before it
refuses: when the caller lacks W|X on a perm-enforced parent, or is not one of
the 9P session's ends (M7, on any Dev; the 2026-10-19 section), but holds X, it
probes the leaf with `stalk_union_has_child` (a one-component walk: no perm
check, no symlink follow) and answers -T_E_EXIST if the name is there,
-T_E_ACCES if not. Without X it answers EACCES and discloses nothing. Every
exclusive create and mkdir takes this path. A plain create opens first, so an
existing name is opened there; the one name a plain create can still meet
here is a dangling final link (the open finds nothing, the create never
follows a link and answers EEXIST), and after the retry that case answers
-T_E_NOENT, never EEXIST (`stalk.open_create_exists_before_access`'s
`p_lnk` leg). Ported code's `mkdir(p) < 0 && errno
!= EEXIST` relies on Linux's lookup-then-may_create order
(`stalk.open_create_exists_before_access`). A probe a caught note or a death
ended answers -T_E_INTR, and the create returns it, not EACCES (audit round 10
of M15, F1; the test's `n_kid` leg). A union's merged readdir ends the same
way: a member's readdir failing while the call's note mark is set, or a dedup
probe answering -T_E_INTR, stops the merge, which returns the entries it has
gathered, else EINTR ([[sub-kernel-stalk]]; `stalk.union_note_ends_the_search`).
A shortage of the caller's (EMFILE, ENFILE, ENOMEM) in either stops it too, with that
reason: a probe not made would move every later ordinal by one
(`stalk.union_shortage_is_no_hole`).

### The hardware-mint sequence, and where the same idea is factored and where it is copied

The three DMA-family create calls — plain, weave, and GPU buffer object — each
run the identical [[inv-i34]] sequence: resolve the thread, load the
hardware-create capability atomically, validate the rights word against the
full-rights mask, reject a zero size, ask the allowance whether it permits a
buffer of that size (**CreateBegin**), mint the object, then install the handle
through the allowance-aware allocator that re-checks revocation under the
allowance lock (**CreateCommit**), releasing the object if the install loses that
race.

The two-step create is the whole point: the lock-free permit check followed by
an install that re-checks under the lock is what closes the in-flight-create vs
device-removal race that would otherwise let a revoked driver keep a fresh
handle.

Which makes it worth recording *how* the three copies are related, because the
same three-subtype family is factored on one side of this boundary and
duplicated on the other. The object layer parameterises it — one body taking
size, envelope, and subtype, with three one-line wrappers. This file does not:
the three handlers are twenty-six-line copies differing in **exactly one token**,
the name of the mint function they call. See Caveats.

### Staging is two-tier, and the tiers exist for opposite reasons

Byte I/O bounces through kernel memory. Operations up to the 4 KiB stack scratch
use a stack buffer; larger ones take a transient heap allocation so a single
call can move up to the 128 KiB transfer maximum. The stack tier exists to make
the metadata-storm path free; the heap tier exists because the stack tier was
the bulk-read ceiling — two thirds of a compiler build's reads were exactly one
4 KiB chunk against a much larger negotiated message size.

The heap tier is user-drivable kernel memory held across a potentially
indefinite device operation, so somebody pays for it (`struct sys_stage`,
`sys_stage_take` / `sys_stage_drop` over `proc_stage_alloc`, [[sub-kernel-proc]]). First the process's bounce budget
(`PROC_BOUNCE_MAX`, 512 KiB), charged with the block's real size, which for the
largest datagram and its header is 32 KiB. Past that the user pool, counted as
the Proc's call pages (`proc_call_alloc`, [[inv-i32]]) and refused past its
`page_budget`. The trusted boot chain is exempt from both.

What a call needs for a path is taken the same way: the joined path of a create, a removal, a
rename, a spawn or an exec, the target of a link, a union's reading batch. Such a buffer goes
back at the end of the call, so it is no memory of the program's, and one that is at its
account's limit can still save its file and remove another. When these buffers left the kernel
stack (2026-12-25) they were call pages at once, which ask the limit, so `mkdir` answered
`ENOMEM` there (audit round 9, F3). `stalk.path_calls_at_a_memory_limit`.

`struct pollfds`, a long poll's copy of the caller's entries, and the guest's two arrays
in `viv_poll_translated` are call pages too. So is what `SYS_SPAWN_FULL_ARGV`,
`SYS_EXECVE` and a Linux `execve` copy of their caller's (`struct call_copy`): they hold it
while they look the program up, which a file server of the caller's own can make last for
ever. Until 2026-12-24 it came from the kernel heap and was counted on nobody, up to
100 KiB a thread. The child's environment is built only after that lookup, and the
argument block the child takes along is the user pool's, one a child. `SYS_OFFER` and
`SYS_CLAIM` keep the records of up to eight files on the stack and of more in call pages, since
a copy from or to user memory can sleep on a page's server.

`sys_execve_core` builds one image at a time for a Proc: it takes exec's turn
([[sub-kernel-proc]]) between the lookup and the detached space.

What happens when neither has room depends on the file. A file's step may be
smaller, so it goes on with the 4 KiB of the frame. A message's
may not (`spoor_keeps_messages`): a Dev may keep whole messages
([[sub-kernel-dev]], `whole_messages`), and a conversation's bytes (`QTPOLL` on the qid)
can be one datagram. A terminal's slave carries that bit too and is asked for by name
(`pts_resolve_spoor`): its bytes are a row, so a long write or read of it goes on by
the frame (`tty_read.short_of_memory`). A cut message is lost in part while the caller reads success. Such a
call answers `-T_E_NOMEM` and the
Dev is not asked. Judge and transfer have the same Spoor in hand, so a number that
changes hands in between decides nothing. Until 2026-12-23 the
over-budget transfer was cut for every file, and sixteen threads in
`recvfrom(64K)` were enough to cut a datagram (B-3k audit K-F2).

A step that may be smaller asks for a block that is there (`KP_NOWAIT` for the kernel's
heap and for the pool, `proc_stage_try`; [[sub-kernel-mm-phys]]): 128 KiB in pieces of 4 KiB is 32
steps, and each would ask the machine for its last try. A message is asked for with that
try, since its refusal reaches the program.

There is one staging function each way, `spoor_write_staged` and `spoor_read_staged`,
on a file the caller holds, at the cursor or at an offset. Each is one STEP of a
transfer, and `spoor_rw_user` is the one loop over steps, for SYS_READ, SYS_PREAD,
SYS_WRITE, SYS_PWRITE (by way of `sys_write_staged` / `sys_read_staged`, which look
the handle up first), SYS_VECTOR_IO, and a guest's readv and writev (by way of
`sys_vector_io`):

- A step stages `SYS_RW_MAX` (128 KiB) at most, and to or from a conversation
  `SYS_RW_CONV`: its largest datagram behind the header, and a byte more for netd to
  refuse. A long stream write to netd therefore goes in steps of 32 KiB, every one
  but the first at `P9_DATA_ASK | P9_DATA_REST`, so that an error that stops the
  rest stays standing for the next call (NET-DESIGN 3.5).
- No message a Dev keeps whole is split: the largest is under `SYS_RW_MAX`, so a longer
  write reaches the Dev as a first step that is no message, and it refuses that. A read
  of such a file stages at most the largest message: the stage is the caller's budget for
  as long as the read waits, and readers that offer long buffers to a channel would
  otherwise use it up asleep (`sys_hypha.a_read_holds_one_message`).
- **A write goes on until all of it is taken**, as write(2) has it. A Dev that took
  some is asked again, and waits, or says why it takes no more. With `O_NONBLOCK` (the
  handle's on a Dev with `read_now`, the open file's on every other) a
  short step is the answer, unless the file is stored: only pipes, `/srv` connections,
  conversations and a terminal's slave know the flag, and the server of a terminal's
  master takes what fits and would hold the next step.
- **A read goes on only where the bytes are stored** (`Dev.stored`,
  [[sub-kernel-dev]]): a page of a cached file, or a 9P message, ends such a read
  short of what it asked for, with more behind it. Every other read is one question.
  The next one could sleep with bytes in hand: musl's stdio reads a terminal with a
  readv of two entries, and one that went on would wait for the second line. That
  is why the rule is not "seekable", which a terminal behind ptyfs is too.
- Bytes that moved win over what stopped the rest. Between two steps the call looks
  whether its thread is to die, and gives way if its CPU was asked to reschedule
  (`sched_yield_if_asked`): nothing there has to sleep, and a syscall body is not
  preempted, so 2 GiB to `/dev/null` would hold the CPU for as long as the copies take.
  A stop parks it there too, the rest undone, and it goes on when it is continued: a
  Dev need not sleep, and the flush of a held write puts a stop off
  (`thread_stop_requested`; DEBUG-FS-DESIGN 5c.8). It holds its reference to the file
  and no stage.
- One call moves 0x7ffff000 bytes at most, as on Linux, so none is without end.

Until 2026-12-23 each call was one step, clamped to 128 KiB, and a vector ended at
its first short step: a writev of 8 KiB on a pipe stopped at 4, one of more than a
9P message at a message's end, and a readv of a warm cached file after one page
(B-3k audit R2K-1). Programs that take a short write for a full disk or a dead peer
lost the rest. Tests: `vivarium.a_vector_is_one_transfer` (steps, offsets, cursor),
`pipe.a_long_write_is_whole`, `sys_prw.no_room_for_the_stage`,
`sys_prw.a_short_answer_goes_on`, `sys_prw.a_long_call_gives_way`,
`sys_prw.a_long_call_parks_for_a_stop`.

(A call with both a dead
descriptor and an unmapped buffer is EBADF, as on Linux; until 2026-12-23 the
copy came first and it was EFAULT.) `viv_sock_dgram_send` and `viv_sock_recvmsg`
take their message's room from the same `sys_stage`.

The caller's side of a transfer is a `struct sys_user`: one buffer, or a vector from
some byte of it on, native (`struct t_vec`) or a Linux guest's (the same sixteen bytes). `sys_user_move` copies between it and the
stage and answers how many bytes went. It reads a vector's entries again, whatever
judged them before, and checks each one's range right before it is used. A gather
that comes up short is a fault, because it would send what the heap block held
before. On the way out a fault costs a stored file nothing: what the caller did get is
the answer. A conversation's, a pipe's or a terminal's bytes are gone, and the call is
EFAULT. The cursor goes by the answer, once, after the copy (`rw_file_read_at`, then
`spoor_read_done`). Until round 3 of the audit it went by what was read and came back
(R2K-2), so a peer thread's lseek in between left it negative; and it asked `seekable`,
which a terminal is (R3K-2).

**The two peer queries share their gate and their way out.** `srv_conn_of_poster` resolves the connection,
refuses the client's end and asks that the caller posted the service; `srv_peer_info_store` writes the record and
leaves nothing of it behind a fault. `sys_srv_peer_for_proc` and `sys_srv_peer_child_for_proc` differ in whom they
then look up.

**The vector calls are one function**, `sys_vector_io`: SYS_VECTOR_IO with a direction
and perhaps a position, and a guest's readv and writev, which differ in the most
entries they may have (1040 and 1024). It looks the descriptor up once, before the
vector, and holds the Spoor for the whole call: a peer thread that closes the number
and opens another file on it meets no later step. `sys_vector_check` then judges the
whole array before a byte moves: its count, its own span (before the first copy, for
the uaccess fixup covers the caller's half alone), the sum, and the range of every
entry that has bytes. A sum past `SSIZE_MAX` is EINVAL also where an earlier entry's
range is bad: the refusal of a range waits for the last length. It keeps nothing, for 1040 entries are more than a kernel stack;
`sys_user_move` reads them again and trusts none. A position asks the same two things
as SYS_PREAD's, and a pipe has the same flat -1 for it. A call for no bytes ends in the
gates (`rw_file_write`, `rw_file_read_at`) and reaches no Dev, but for a question to a
conversation. Tests: `sys_hypha.native_vector_is_one_transfer`,
`waterhole.a_vector_is_one_transfer`.

### The copy happens before the lock, on purpose

The console write stages its bytes into kernel memory *before* claiming the
console writer role. Faulting a user page can sleep, and holding the console
across an unbounded page-in would stall every other writer behind it. The same
shape appears wherever a handler stages then acts: validate, copy, then engage
the subsystem.

### Two error conventions, and the collision that forced the steering

Older syscalls return a bare `-1`. Newer ones return a negative errno. The
errno registry keeps its permission code at 1, so `-T_E_PERM` is bit-identical
to the bare sentinel — a deliberate collision, documented, which is why handlers
on the errno convention steer permission-shaped failures to the access code
instead.

Where a device's error is forwarded, an out-of-window negative is clamped to a
generic I/O error, so a device cannot punch a value through the boundary
library's error window and have it read as an enormous success.

The 9P attach path is the concrete instance of both halves (A-3c). Both attach
handlers refine their return from a bare `{-1, fd}` to `{-errno, fd}` via
`attach_err_to_ret`, which surfaces the value only if it lies in the
`[-4095, -2]` passthrough window and otherwise clamps to `-1`. The value comes
from `p9_attached_create`'s `out_err` param, which threads the Tattach failure
out — a per-user stratumd's dataset-scope refusal arrives as `Rlerror(EACCES)`,
mapped to `-T_E_ACCES`. So an out-of-scope attach now returns `-EACCES` (pouch
presents `errno == EACCES`) where it once collapsed to a bare `-1` — the reason
that identity refusal is observable from Thylacine at all
([[sub-kernel-ninep-attach]]).

### The wrapper clears note_interruptible (ARCH 8.8.3)

The single exit also clears the thread's `note_interruptible`, which the
vivarium dispatcher sets for a Linux call on signal(7)'s list
([[sub-kernel-vivarium]]) and `native_note_class` sets for a native call on the same
list where a table governs ([[sub-kernel-notes]]), `SYS_FILE_LOCK`'s waiting take (F_SETLKW)
among them. The class is asked for every Proc a table governs, with or without a
handler: a peer can install the first one while the call waits, and what may end a
wait is settled when it begins (`notes.handler_comes_during_the_wait`). The stat that
the class may need is spared for a file whose Dev is stored (`file_is_slow`). Both also record `note_call_x0` and `note_restartable`, which the return tail
reads and clears, for the kernel's re-issue under `SA_RESTART`. Clearing it at the one exit is what keeps a wait
outside that syscall -- a page-in at EL0, the next syscall's own waits -- from
inheriting its interruptibility ([[dec-2026-09-29-caught-signal-slow-calls]]).
Most classed handlers never clear the flag themselves. `notes.native_class` witnesses
the clear through the real wrapper: it presets the flag, dispatches `SYS_GETPID` and
reads the flag cleared. As its control, the handler called alone leaves the flag set.
No table governs the harness's Proc, so the classifier cannot overwrite the preset.

### The body runs with interrupts ON (ARCH 8.12)

`syscall_dispatch` is now a thin wrapper around the unchanged body. It sets the
calling thread's in-syscall marker, unmasks, runs the body, re-masks, and
clears the marker. Everything the dispatcher did before is in the body, and the
body is where every handler still lives.

The current thread is **asserted, not guarded**. A NULL thread here would run
the body unmasked AND preemptible -- an involuntary switch inside a syscall
body, the one thing the model forbids -- and an `if (t)` would let that happen
in silence. No live path reaches the wrapper without a current thread, which is
exactly why the impossible case is loud rather than tolerated: every other
precondition in the wrapper is an assert, and this one was the odd branch out.
Changed by the ARCH 8.12 audit round (F6).

Three things about it are load-bearing rather than incidental:

**It is a wrapper, not an edit to the vector.** The re-mask must precede
KERNEL_EXIT, which installs ELR/SPSR and `eret`s under an INHERITED mask -- the
one surviving #713-class window that does not mask locally. A single-exit
wrapper makes "the unmask leaks past the return tail" structurally impossible
rather than merely intended. It also confines the unmask to the SVC body, so
kernel fault handling, which shares the EL0-synchronous slot, still runs masked
and the recursion guard on that slot keeps its discriminator.

**The order is load-bearing in both directions.** Marker THEN unmask on entry:
unmasking first opens a window in which an interrupt sees no marker and
preempts a thread already inside its syscall. Re-mask THEN clear on exit:
clearing first leaves a window that is unmasked with no marker. Each order has
its own buggy cfg in [[spec-syscall-irqs]].

**The re-mask is unconditional, not save/restore.** The entry state is known by
construction, so a saved value would be a variable standing in for a constant,
and #713's window must not depend on one. The consequence is that a caller
which was NOT masked gets masked on return -- which is why the kernel tests
that drive `syscall_dispatch` directly bracket it with a mask-only
`spin_lock_irqsave(NULL)`; that was found by the interrupt-state assert firing,
not by review.

`ASSERT_IRQS_ENABLED` sits at the top of the body, so the property is checked
on every syscall of every boot rather than sampled by a test.

## Data structures

None owned. The dispatcher operates on the exception frame
([[sub-kernel-exception]]) and on per-process state it does not define. Its own
state is the two staging buffers, both stack-local, and a per-process atomic
byte counter for the heap tier.

A spawn looks its program up FIRST, because that can wait on a server of the caller's own, and
gives its files last (`spawn_files`, `struct handle_endowment`): from the first look at a file
to its slot in the child nothing waits, and no file is on its way and counted by nobody
(`sys_hypha.no_file_is_on_its_way`). So a missing program is answered before a bad fd.

## Concurrency

Each syscall runs on its caller's own thread with its own stack frame, so the
staging buffers are private by construction. Three shared concerns:

- **The heap budget counter** is a per-process atomic updated by
  compare-and-swap. Sibling threads of one process contend on it; the loop is
  the standard bounded retry.
- **Handle lookups return a held reference.** The lookup helpers acquire the
  object's reference under the handle-table lock and transfer it to the caller,
  who must release it on every exit path. This is what makes a blocking device
  operation safe against a sibling thread closing the same descriptor
  mid-call — the pre-existing contract returned a bare pointer into the live
  table, which was exactly that race.
- **A reference is taken across a lock drop where the work is long.** The
  instruction-cache publish takes a Burrow reference under the address-space
  lock, drops the lock, does the maintenance, and releases — so a sibling
  tearing the region down concurrently frees it there instead of underneath.
- **A charge is settled inside the drop that could free its record.** The
  detach core (`vma_detach_range_in`, [[sub-kernel-vma]] since B-1a') snapshots
  the Burrow pointer rather than the VMA — the removal frees the VMA struct, so
  that pointer dangles the moment it returns — and settles the page charge
  *inside* the mapping drop (`vma_free_settled_deferred`, AS-R9): a freeing drop
  takes the payment record with it, and a claim taken before a non-final drop
  could only be put back through a pointer another holder's final drop may
  already have freed.
- **An attach that is refused gives its pages back first, and the charge after them.**
  `attach_refused` is what each refusal of `sys_burrow_attach_for_proc` behind the charge
  ends in. The last drop of the region wipes every page of it ([[sub-kernel-mm-phys]]), up to
  256 MiB, so it runs outside the address-space lock; and the space pays until the drop has
  returned, or its other threads could hold as much again while the pages are wiped.

- **A claim is taken before the lock and settled after the drop** (MM-2,
  [[sub-kernel-retention]]). `sys_dma_map_for_proc`, the shared arm of the file map,
  `weft_map_claimed`, `sys_seat_import_for_proc` and `waterhole_resize_for_proc` each take the
  claims of what they are about to publish while they hold nothing, and on every refusal give
  them back after the reference has gone. All but the import can answer `-T_E_NOMEM` for a claim's
  record alone; the import's is its new handle's. Every call that removes a mapping ends in
  `vma_dead_finish`, which frees what lost its last mapping and then settles the claims that ended
  with it ([[sub-kernel-vma]]). `dma_map.each_remover_settles` asks it of a detach, a munmap and both
  kinds of MAP_FIXED. That order includes the call's own reference: a DMA mapping that is refused lets
  go of the handle it borrowed before it gives the claim back.

### Detach admission is decided by identity (2026-09-16)

`SYS_BURROW_DETACH`'s gate is three halves:
- `detach_shape_check` checks the shape.
- `detach_in_window` bounds the address.
- `detach_is_hw_map_locked` admits a DMA- or MMIO-backed VMA outside the window,
  read under `as->lock`.

`sys_munmap_range_for_proc` keeps the window whole (a range below it answers
`-T_E_NOSYS`; `detach_args_check` went with the exact-match form at B-1a'),
because it removes a range the phenotype cannot have placed elsewhere -- the
fixed arms are confined to the same window ([[sub-kernel-vivarium]]). Both
syscalls are then one call into the core (below). The rule and its soundness argument live in
[[sub-kernel-vma]]'s Prosecution section; ARCH 6.5 is the scripture. The gate is
a caller-entitlement decision made before a geometry-only remover runs, which is
exactly the kind of gate this file is allowed to hold.

### Who paid is recorded, not inferred

The detach path's refund used to be decided by shape: an eager anonymous region
refunds its recomputed occupancy. That is wrong in both directions once a region
can be shared into another process, and the correction is a good example of the
distinction this file has to keep straight.

The failure it fixed: when a region survives because it was **shared out**, the
detaching process has walked away from pages it can no longer reach. Charging it
caps it for nothing, and nothing downstream can settle the charge either — the
last drop is then the *consumer's* teardown, generic code in another process
holding that process's lock, with no way to name the payer. That is the shape the
network daemon hits on every closed zero-copy flow, and it leaked sixty-four
pages a flow.

The replacement is attribution: a nonzero claim means "this process is the
recorded payer for this region", which is strictly narrower than "this is an
eager anonymous region". A region that was never charged now refunds nothing,
enforced by attribution rather than by enumerating shapes. Two discriminations
are load-bearing and easy to collapse: **shared-out**, not "does anything else
still hold this" (the process's *own* other claim also keeps the region alive,
and there the charge must stay); and **the claim taken inside the drop**,
under the Burrow's lock -- not after it, when a freeing drop has taken the
record with it, and not before it with a restore on a nonfinal drop, which
AS-R9 showed is a use-after-free write.

## Invariants enforced

**[[inv-i13]]** — the user-pointer validator is the boundary. It rejects null,
rejects anything at or above the user-VA top, and rejects a length that would
wrap or cross that top. Eighty-eight call sites use it. It validates a *range*,
not a pointer: a zero length passes unconditionally, which is correct because
nothing is dereferenced, and is why every caller pairs it with the length it
will actually touch.

**[[inv-i12]]** — since B-1a this file holds the BOUNDARY refusal of X as a
protect target: `burrow_prot_word_check` runs first in both ceiling syscalls
and answers `-T_E_ACCES` before any lookup; the mechanism's own refusal is
[[sub-kernel-vma]]'s. `SYS_BURROW_PROTECT` carries no capability check, on
purpose: attenuation creates no authority, and the one way bytes a Proc wrote
become executable stays `CAP_JIT`'s dual map.

**[[inv-i32]]** — the staging budget is this file's contribution to the
per-process resource floor, joined by two more axes since: the page charge's
payer attribution above, and the spawn-time page budget, which a child inherits
unless the parent holds the raise authority. That authority is itself a
spawn-permission bit taking the one-hop delegation shape — console-attached
**or** an existing holder — so a chain from init through login and the shell to a
build driver can carry it without any of them being console-attached. The bit
gates conferring the *authority*; the raise it authorises is still bounded by
the hard maximum. Both thread-create arms (`sys_thread_spawn_handler` and
`viv_clone_thread`) first refuse a dying Proc -EAGAIN (`group_exit_msg` set: a
thread made then would only die at its first die-check, after a kstack
allocation, and the spawner dies at the call's own return), then pre-check
`proc_thread_cap_ok`; both reads are lockless early refusals, and
`proc_thread_admit` decides both exactly under [[lock-proc-threads]]. Both copy
the creating thread's `note_mask` into the new thread before that admit links it
(operator vote 2026-10-29, POSIX `pthread_create`; [[sub-kernel-notes]]): no
reader reaches an unlinked thread, and the mask is owner-written after. The cap
counts live threads (`live_threads`, operator vote 7): a thread stops counting at
its EXITING commit, and its joiner is woken only after that commit, so a Proc at
the cap that has just joined a thread can start another at once, though the
thread stays on the list until the resume path of its last switch-out frees it,
at most one per CPU ([[inv-i48]], [[inv-i32]], [[sub-kernel-thread]]). A create
that then fails on a spent id space answers EAGAIN, a system limit, not ENOMEM;
one the user pool refuses (its stack and slot, [[sub-kernel-thread]]) answers
ENOMEM. The cap is the Proc's `thread_budget` (thread-model C6; 4096 by
default, was the fixed `PROC_THREAD_MAX` 256). The Loom SQPOLL setup, the
budget's third consumer, charges through `proc_sqpoll_charge` against the same
count.

**[[inv-i34]]** — the three hardware-mint handlers carry the CreateBegin /
CreateCommit pair described above. The allowance is what bounds them; this file
is where the two steps are written.

**[[inv-i43]]** — the phenotype prologue is where "shape, never authority" is
kept. It renumbers and remaps arguments; it reads the capability word nowhere and
writes it nowhere. A phenotyped process meets exactly the same gates in exactly
the same handlers as a native one. Design D adds a second place the invariant
lives: execve re-decides the phenotype from the resolved image (above), which
changes the ABI numbering the process will present and nothing about what it may
do — shape re-chosen at each image load, authority never touched.

**[[inv-i44]]** — execve's detached build and rfork's frame copy are this file's
half of address-space integrity under sharing. The decisions live here; the
copy-on-write machinery itself is [[sub-kernel-burrow]]'s and the address-space
object's.

**[[inv-i22]]** and **[[inv-i27]]** — several handlers carry identity and
console-trust gates. They are enforced here in the sense that this is where the
check is written; the authority model itself is [[moc-kernel-security]]'s. The
spawn-permission gate above is one of them: `CONSOLE_TRUSTED` is granted only by
a console-attached process and never by a mere service-poster, which is the I-27
line held at the child-creation boundary.

## Error paths

Every handler returns a negative on failure and the dispatcher writes it back
unexamined — there is no central error translation. The unknown-number arm
returns `-T_E_NOSYS` (`ENOSYS`), as Linux does, and does not terminate the
caller.

The device-error clamp is the one piece of central error handling, and it lives
in the shared read and write bodies rather than in the dispatcher.

## Performance

The staging tiers are the measured surface: raising the transfer maximum from
4 KiB to 128 KiB was a throughput fix, not a cleanup, and the stack tier is
preserved precisely so the small-operation path pays nothing for it.

The zero-copy network fast path bypasses staging entirely when a large
transfer's buffer lies inside a flow's shared ring, and is gated on a size
threshold so small transfers never pay the extra handle lookup.

## Prosecution

- **A new syscall's authority gate goes in the inner, not the handler**, unless
  the syscall has no inner. An inner is separately callable; a gate above it is
  advisory to anyone who does not come through the handler.
- **A new handler reads only `x0..x5`** — unless the frame is the *subject* of
  the call, which is a short and closed list. Taking `ctx` to read a seventh
  argument is the wrong reason; taking it to rewrite, copy, or restore the frame
  is the only right one, and it obliges the dispatch arm to say what it does with
  the result.
- **Every arm returns, and a never-returning handler is marked.** The switch has
  no fallthrough and gains none; the three arms without a `return` are protected
  by `noreturn` at the handler plus an `extinction()` backstop, not by the
  reader's attention.
- **A gate belongs below every front end that can reach it.** Where a syscall
  has two argument shapes, the gate goes in the shared core even when that costs
  a wasted copy on a refusing path — a gate in one front end is a gate the other
  does not pass, which is the handler/inner rule restated for the core split.
- **A new `SPAWN_PERM_*` bit is gated at the entry and stamped at the thunk, and
  the two placements are not interchangeable.** The grant check must run before
  the argument copy-in so a refusal has no user-memory dependency to probe; the
  stamp must run in the child's thunk before `exec_setup`, so no user-mode
  instruction of the child precedes it. A delegable bit (`MAY_POST_SERVICE`)
  widens the trust chain by one hop; `CONSOLE_TRUSTED` never
  delegates, because a service-poster conferring console-trust would breach
  [[inv-i27]]. The tail `extinction` in `apply_spawn_perms` is the proof the two
  sites agree.
- **One `SPAWN_PERM_*` bit is deliberately ungated, and the reason is the test
  for any future one.** The `SEAL` ((U) F1/F5) passes `spawn_perm_grant_check`
  unconditionally, because any Proc may already call `SYS_SET_TRACEABLE(0)` and
  `SYS_SET_DUMPABLE(0)` on itself with no authority at all: a gate could only change *when* the flag
  arrives, never *whether* it could, and the bit strictly REDUCES what may be done
  to the child. So the question a new bit must answer is not "who should be
  allowed to ask for this" but "does asking for it obtain anything the child could
  not obtain alone" — if not, gating it is theatre. The coupling to watch: if
  `SYS_SET_TRACEABLE` or `SYS_SET_DUMPABLE` ever acquires a gate, this bit needs
  the same one or it becomes a bypass. `SPAWN_PERM_SEAL`'s header comment now
  says so.
- **The spawn-time stamp is a RACE fix, not a tidiness preference.** What
  the `SEAL` buys over the self-calls is the closing of the window between `exec`
  and the call, and that window is reachable: login's per-user home proxy holds
  `CAP_TCB_DIAL` plus a live transport to the system store while running AS the
  user, so a same-principal Proc (a second login, a process backgrounded from a
  prior session) could attach first and drive the transport — the identity axis
  of [[inv-i39]] admits an owner. Any refactor that moves a stamp later than
  pre-`exec_setup` reopens whatever that stamp was protecting.
- **Pre-EL0 is not pre-VISIBLE, and what closes that gap is a property of the
  debug gate rather than of the stamp.** `rfork` publishes the child into the proc
  table BEFORE the thunk runs, so there is a real window in which a `/proc` reader
  can see a child whose `SPAWN_PERM_*` marks have not landed -- the CL-5
  page-budget comment right beside the `apply_spawn_perms` call already concedes
  exactly this ("nothing observes the inherited value except a /proc reader"). For
  NOTRACE that window is harmless ONLY because `devproc_debug_authorized` is
  re-consulted on every INSPECTION -- eight call sites in `kernel/devproc.c`,
  covering mem, regs, fpregs, hwbreak, hwwatch, step, kstack and wait -- rather
  than once at attach. **Correction to an earlier claim of mine: that is NOT
  every debug operation.** Run control (`stop`/`start`/`waitstop`/`exitkill`) is
  gated on slot ownership ALONE (`devproc_runctl_walk_cb`: `target->debug_owner
  != rc->ctl`), deliberately -- "the debugger already passed the I-39 attach
  gate". So a Proc that won the race to attach keeps run control over a sealed
  target and loses only the reads. The payoff is bounded at denial of service,
  because [[inv-i26]] already lets an owner kill its own Proc, which is why this
  is a P3 and not a hole -- but the bound is the reason, not the re-check. **This is a latent coupling: an optimisation
  that hoisted the authority check to attach-time and cached the verdict for the
  session would silently make that window exploitable.** A raced attach can still
  claim the debug slot and stop the target, which is a denial of service rather
  than an escalation, since an owner may already kill its own Proc ([[inv-i26]]).
- **A positioned-I/O gate order is part of its contract.** The non-seekable
  refusal must precede the `len == 0` short-circuit, or a zero-length positioned
  probe on a stream Dev succeeds where POSIX reports ESPIPE; the overflow guard
  must precede the offset's use; and the shared `positioned` flag must leave the
  cursor untouched on every path, because a single advanced cursor breaks the
  parallel-use guarantee the whole surface exists to provide.
- **A new phenotype row confers shape, not authority.** A translation may
  renumber and remap arguments; it may not read or write the capability word, and
  the native gate it lands on must be the same one a native caller meets.
- **A new hardware-mint subtype does not become a fourth copy.** The
  CreateBegin/CreateCommit pair is the [[inv-i34]] enforcement; three identical
  copies of it already exist and nothing pins them together.
- **A new staging site charges before allocating and uncharges on every exit**,
  including the fault and error paths, and must not reassign the length variable
  between the two while an allocation is held.
- **A new user-pointer use is validated with the length actually touched**, not
  with the caller's buffer size — see Caveats for the sibling pair that
  disagrees about this.
- **A lookup's reference is released on every path.** The helpers transfer
  ownership; a missed release is a leak that outlives the call.
- **A capability is checked at mint.** Prefer gating later operations on the
  kernel-minted object type over re-checking the capability, which must be
  remembered at each new site.

## Seams

- **The two error conventions are not converging, and the newest arrivals took
  opposite sides.** New syscalls use errno, old ones the bare sentinel, and a
  caller cannot tell which from the number alone. The three syscalls added since
  this dossier was written split down that seam by *lineage* rather than by date:
  execve and rfork return errno throughout, while the GPU-buffer mint returns the
  bare sentinel — because it was written as a copy of the weave mint, which was
  written as a copy of the plain DMA mint. The convention propagates along the
  copy, not along the calendar.
- **The unknown-syscall arm has no notification.** Documented as owed. It is
  also the one hole in the phenotype layer's otherwise careful four-way naming of
  refusals: a *translated* number that had no native arm would land here and
  return `ENOSYS` with no unserved report at all. Nothing constructs that
  case today — every native symbol the table can emit has an arm, and a
  compile-time assertion pins the native/Linux boundary constant — but the
  guarantee is a census, not a mechanism.
- **The environment's bounds answer a different error code than argv's, on
  purpose.** Over-long environment data answers `E2BIG` — a caller acts on the
  difference, since it says the request was well-formed and splitting will work —
  while the argv bounds beside it still answer `EINVAL`, because that is a landed
  ABI whose error code is reserved to the errno rollout rather than changed as a
  side effect. The asymmetry is deliberate and recorded.
- **A debugger cannot publish a target's instruction cache.** The publish call
  resolves the *caller's* process, so a cross-process write into a JIT region —
  which the debug surface permits — cannot be followed by the maintenance that
  makes it visible. The source names this as a missing kernel mechanism rather
  than a caller error, which is the correct reading: it is the composition of
  two surfaces that were each sound alone.

## Caveats

**A word-sized uaccess takes an aligned address or none (2026-11-10).** The
32-bit crossings fault on an unaligned address when the page behind it is
device memory, and that fault is fatal by design ([[sub-kernel-exception]]), so
every handler either refuses an unaligned word pointer or reads the word byte
by byte. The Linux-phenotype `accept` was the one that did neither: it loaded
and stored the guest's `addrlen` with the 32-bit primitives straight from the
guest's register. It now uses the byte-wise helpers its `getsockopt` sibling
already used. No Proc could reach the fault (a Linux-phenotype Proc cannot hold
a device mapping), which is why no test turns red without the change.

- **Two syscalls of identical shape disagree about oversized buffers, and the
  disagreement is a fix applied to one of them.** Both the working-directory
  read and the descriptor-name read copy a bounded kernel string into a user
  buffer and return its length. The working-directory one computes the string
  first, then validates and copies *exactly* the bytes it will write, and
  carries a comment explaining why: the earlier version rejected any buffer
  larger than the path maximum, which broke every caller using the
  near-universal idiom of passing a page-sized buffer — the comment names the
  build tools it broke and the error they emitted.

  The descriptor-name read still has both halves of that rule. It rejects a
  buffer larger than the path maximum, and it validates the caller's *whole*
  buffer rather than the handful of bytes it writes. Neither is load-bearing:
  the real fit check happens twenty lines later against the actual string
  length, and the validator is overflow-safe without an upper bound. All three
  copies of the ABI document only the too-*small* failure; none mentions
  too-large.

  It is unreached today — the sole caller is a boot probe with a 64-byte
  buffer — and the caller class the fix's own comment enumerates is exactly the
  one that would meet it. The rule was written down as two coupled corrections
  with their rationale, and landed on one of the two places that had it.

- **One authority gate sits in the handler above a separately-callable inner.**
  The console-open gate — the check that only the console-trust anchor may take
  the single-reader console — is in the handler, while its inner is non-static
  and reachable. No production caller uses the inner today; the kernel test
  suite does, which is legitimate and is also the demonstration that the bypass
  exists. A future kernel-side console consumer would acquire the descriptor
  without the check.

- **The validator's zero-length pass is a range property, not a pointer
  property.** A null pointer with zero length validates successfully. Every
  current caller pairs it with the length it will touch, so this is correct; a
  caller that validated with zero and then dereferenced would be unprotected,
  and nothing prevents that shape.

- **The [[inv-i34]] mint sequence exists in three copies here, and the same
  three-member family is factored one layer down.** The plain, weave, and
  GPU-buffer create handlers are twenty-six lines each and differ in **exactly
  one token** — which mint function they call. Everything else is identical: the
  capability load, the rights validation, the zero-size rejection, the
  CreateBegin permit, the CreateCommit install-under-recheck, and the
  release-on-lost-race.

  Two things make this worth recording rather than filing as taste. First, the
  object layer beneath already solved it: its three creates are one-line wrappers
  over a shared body parameterised by size envelope and subtype. So the same
  family is parameterised on one side of this boundary and copied on the other,
  and the copied side is the one holding the invariant. An I-34 correction — a
  reordering of the two steps, an added axis, a fix to the revoke re-check —
  must be applied three times, and the third omission is silent.

  Second, **the comments describe the factored version, not this one.** Both
  derived handlers say they differ from their model "only in the size envelope
  and the minted subtype bit" — but the envelope is not in the handler at all.
  It is an argument to the shared body one layer down. The sentence is an
  accurate description of `dma_handle.c` sitting on top of `syscall.c`'s copy,
  which is how a reader is most likely to believe the parameterisation is here.

## Spawn budget ownership predicate (AS-2a)

The pre-EL0 spawn budget stamp uses `addrspace_owner_count(as) == 1` rather than
the total descriptor reference count. Kernel retirement pins confer no process
sharing, so they cannot masquerade as an owner and suppress the resolved budget.
Actual shared address spaces retain their existing cap. This changes no syscall
record or memory limit; [[sub-kernel-addrspace]] owns the new internal distinction.

## Provenance

[[chg-2026-08-03-syscall-dispatch-sweep]] established the file.
[[chg-2026-08-15-syscall-dispatch-lineage]] is the re-sweep after ~3500 lines
moved: the phenotype prologue, the three frame-taking handlers, the core/front-end
split, and the payer attribution.
[[chg-2026-09-05-syscall-dispatch-census]] re-derives the census after ~4300
more lines (14731 total): 107 live/107 arms, 50 split (45 non-static inners), 88
validator sites, and adds execve's Design-D phenotype re-decision.
[[chg-2026-09-05-h4d2-family-fold]] folds H-4d-2a: `sys_fd_devclass_handler`'s
inline class-pick became the named classifier `spoor_devclass` (adding the
pts-slave `'t'` arm via `pts_resolve_spoor`; master stays `'9'`), +18 lines ->
14749. Not a new split -- a classifier, not a `_handler`/`_for_proc` pair -- so
the 50/45 metric is unchanged.
[[chg-2026-09-06-9p-identity-absorb]] folds the A-3 syscall-path atoms absorbed
from docs/reference/100: the attach-error surfacing (`attach_err_to_ret`), the
FS-mutation identity gate (F2 rename/unlink `perm_check` behind `perm_enforced`),
the walk-open handle-rights caller policy, and the M4 `n_uname = principal`
substitution.

[[chg-2026-09-06-fs-permission-absorb]] folds the SYS_WSTAT handler
(`sys_wstat_for_proc`) absorbed from docs/reference/99: the kind-gate-not-rights-
gate metadata authority (#47), the `T_WSTAT_SIZE` content/metadata split, the
#81-class truncate-via-`O_PATH` close, and the `perm_wstat_check` placement.

[[chg-2026-09-06-spawn-perms-absorb]] folds the SPAWN_PERM_* grant gate absorbed
from docs/reference/73: the two-site security split (`spawn_perm_grant_check` at
the entry before the user-VA read, `apply_spawn_perms` in the child thunk before
`exec_setup`, closing the SMP mark-after-spawn race), the per-bit rules
(`CONSOLE_TRUSTED` never-delegable I-27, `MAY_POST_SERVICE` holder-delegable
one-hop, `CONSOLE_OWNER` from the session factory), and the I-2 non-propagation (perm bits are spawn-time,
not `cap_mask`).

[[chg-2026-09-06-positioned-io-absorb]] folds the SYS_PREAD/PWRITE syscall-layer
mechanism absorbed from docs/reference/130: the cursor-untouched contract (the
shared `spoor_read_common`/`spoor_write_common` inner + the `positioned` flag),
the three ordered gates (off<0; non-seekable -> ESPIPE-shape, before the len==0
short-circuit; off+len overflow), the repeat-safe mid-`pread` fault asymmetry, and
the consumer-side Go len==0 divergence. The Dev-half `seekable` flag stays with
[[sub-kernel-ninep-dev9p]]; the ABI numbers with [[sub-kernel-syscall-abi]]; the
`wstat_native`/`perm_enforced` pin with [[sub-kernel-dev]]; SYS_WSTAT #47 was
already folded above.

2026-09-23 (L), the identity cape: the x5 flags word and its predicate, the
DMSRV mask and `sys_srv_post_perm_ok`, the pipe handler's stamp order, and the
two inners (the section above).

2026-09-24 (B): `SYS_ATTACH_9P_SRV` refuses the cape flag; the `/srv` cape is
the poster's mark alone (the section above).

[[chg-2026-10-22-thread-model-c1]]: the thread-create arms and the SQPOLL
charge no longer free exited peers; the resume path of each one's last
switch-out does.

Thread-model C6 (2026-10-27): the `SPAWN_EXT_THREADS` tail and
`SPAWN_PERM_MAY_RAISE_THREAD_BUDGET`; `SYS_SET_TID_ADDRESS` / VIV `gettid`
answer a main thread's tid, which is now its pid.

## A diagnostic on this path emits ONE unit, never a run of `uart_*` calls (2026-08-18)

`uart_puts` is a bare per-character loop that takes **no lock**, so a direct
emitter takes neither the console writer role nor the TX ring lock, and reaches
the UART by a road neither serializer gates. Two consequences, both live:

- It interleaves at BYTE granularity with any concurrent console writer. This
  was observed, not theorised: #76 removed the same loop from `SYS_PUTS` after
  a login prompt came out as `patapestrssyd: mworodd:e`.
- It bypasses the extinction ring claim (`cons_tx_claim_for_dump`), whose hold
  stops every ring producer and the drain but cannot stop a peer writing the
  FIFO directly -- so those bytes can land inside an `EXTINCTION:` line, which
  costs the multi-boot classifier a corruption verdict and can invert a
  `test-fault.sh` result.

`viv_report_unserved` was the second instance (main#243), and the worse one:
an unprivileged EL0 program chooses when it fires by issuing a syscall the
phenotype does not serve. It now builds one `cons_diag_line` and emits it in a
single push. The volume is bounded independently -- deduped per syscall number,
and `g_viv_unserved_reports` caps the total at 96 for the whole boot and is NOT
reset when the census owner changes, so spawning cannot re-arm it.

**The rule for any new diagnostic on the dispatch path**: build a
`cons_diag_line` and emit once. The remaining direct `uart_*` emitters in
`syscall.c`, `sched.c`, `exec.c`, `9p_client.c` and friends are the residual
(main#243) and are NOT a mechanical sweep -- boot-time and crash-path emitters
are deliberately raw, because the ring is unarmed or its lock may be held by a
dying peer.

## PCI mapping windows (2026-09-17)

The old four-register BAR-map handler and new six-register window-map handler
share validation, preserving old unused argument-register semantics. Both enforce
MSI-X table/PBA page exclusions, CAP_HW_CREATE, MAP and requested protection
rights. The window query copies only fully initialized records and rejects short
capacity rather than truncating a list. Hostmem resolution applies the same
routing exclusion before creating a shareable alias. [[abi-pci-windows]].

## PCI endpoint dispatch (2026-09-17)

Calls 115..120 derive interrupt authority from acquired writable PCI handles,
check BDF allowances, and publish through the allowance revocation recheck.
Endpoint handle arguments are bounded before narrowing. WAIT's output copy
cannot consume an event: only COMPLETE spends a ticket, allowing replay after
EFAULT. INFO copies a fully initialized record. [[abi-pci-irq]].

`SYS_WALK_OPEN` and `SYS_OPEN` answer a failed open with the server's bounded
errno, or EIO for an unspecified or non-9P failure, both from stalk. No syscall number or argument
record changes; see [[sub-kernel-ninep-dev9p]].

## B-1a: the ceiling syscalls, the mprotect arm, the exact anon mints, the lazy-piece refund (2026-09-23)

**The boundary half of "X is never a target" lives here.**
`burrow_prot_word_check` runs first in both `sys_burrow_reserve_for_proc` and
`sys_burrow_protect_for_proc`: `BURROW_PROT_EXEC` -> `-T_E_ACCES` before any
other test and before any lookup, then stray bits and W-without-R ->
`-T_E_INVAL` (no write-only AP, the RW-1 C-F3 rule). The order is observable
-- `protect(X)` over an unmapped range is EACCES where `protect(R)` is ENOMEM
-- and `protect.x_refused_before_lookup` plus the probe's leg 5 pin it. The
mechanism refuses X a second time in `vma_reprotect_precheck_in`, so the
boundary is not the only gate; it is the one a guest sees.

**`sys_burrow_reserve_for_proc(p, length, prot, align_log2)`** is
`SYS_BURROW_ATTACH_LAZY`'s posture with mint-time attributes: the prot word
check; `align_log2` 0 or in [12, 30]; length non-zero and at most
`BURROW_RESERVE_MAX`; page-round; then under `as->lock`,
`vma_find_gap_aligned` in the burrow window `[EXEC_USER_BURROW_BASE,
EXEC_USER_BURROW_TOP)`, `burrow_create_anon_lazy`, `burrow_map` at the
requested prot, and -- under the SAME lock hold, before anything can observe
the mapping -- the ceiling raised to RW through `vma_lookup` +
`vma_set_prot_max`, because `vma_alloc` sets a mint's ceiling to its mint prot
(the safe default for every other mint) and a reservation's whole point is to
commit later. No page charge: pages are charged at fault and the VMA cap
bounds the free reservation. The success-path `burrow_unref` is outside the
lock (#193).

**`sys_burrow_protect_for_proc(p, vaddr, length, prot, flags)`**: the prot
word check, then flags (only `BURROW_PROTECT_SEAL`), length 0, an unaligned
`vaddr`, the round-up wrap and the span wrap (all `-T_E_INVAL`), `USER_VA_TOP`
(`-T_E_NOMEM`: never mapped), and then `burrow_protect`, which takes `as->lock` itself. **No
window confinement, deliberately**: RELRO is in the image region, a thread
stack in the burrow window, a library's data wherever ldso placed it, and what
may be protected is decided by the mapping (type, flags, ceiling) in the
precheck, not by its address. That is the opposite of the detach gate above,
and the two are different questions: a detach REMOVES a mapping the caller
must be entitled to dismantle; a protect moves one within a ceiling the mint
fixed.

**The phenotype rows.** `VIV_LINUX_MPROTECT` (226) is a tier-2 arm over
`SYS_BURROW_PROTECT`: `vivarium_mprotect_decide` admits R / W / X in any
combination and declines BTI / MTE / GROWS* ([[sub-kernel-vivarium]]); a zero
length succeeds having touched nothing and an unaligned address is the
target's EINVAL (Linux's two specific answers, reproduced); `PROT_WRITE` alone
maps RW as Linux/AArch64 does; X is passed through to the boundary and refused
there as EACCES, so the guest sees the target's stated refusal and not ENOSYS.
`VIV_LINUX_MMAP`'s anonymous arm mints the Linux prot EXACTLY through
`sys_burrow_reserve_for_proc` (PROT_NONE at none, PROT_READ at R, PROT_WRITE
at RW, all under the RW ceiling; `rc < 0` -> `-ENOMEM`), ending VIVARIUM
6.21's degradation ("PROT_NONE yields a writable mapping"): a guard page is
protective and a read-only anonymous mapping is read-only. The fixed-anon arm
admits `PROT_NONE` (a FIXED none window over an existing mapping is a guard,
or a reservation ldso will raise), and `sys_mmap_fixed_anon_for_proc` raises
the new piece's ceiling to RW after `burrow_map_fixed` succeeds, under the
same lock hold.

**The lazy-piece refund (B-1a, the first of the chunk's three findings) is
the range core's release since B-1a'.** `detach_one_locked` used to uncharge
the WHOLE lazy Burrow's resident count once per detached VMA -- correct while a
lazy Burrow had one VMA, an I-32 under-count once one has several (a D-3b
window reached it; a protect split reaches it on every thread stack); B-1a made
it the piece's own range through `burrow_decommit` on the exact match. B-1a'
deleted `detach_one_locked` and `detach_args_check` outright: the refund, the
ANON arm's payer attribution (claimed inside the drop since AS-R9) and the CODE
refusal all live in `vma_detach_range_in`, once, for every caller (the B-1a'
section below).

**The phenotype `munmap`'s window confinement no longer leaks a MAP_FIXED
mapping below the window (closed at B-1a').** The row is window-confined
(`vaddr < EXEC_USER_BURROW_BASE` is `-T_E_NOSYS`), and until B-1a' the two
D-3b fixed arms accepted any page-aligned non-zero address, so
`viv-pheno-probe` L21's `MAP_FIXED` mapping at `0x40000000` was served and its
`munmap` declined (`vivarium: unserved linux syscall nr=215` in every boot
log) -- a mapping leaked for the Proc's life. Now `fixed_addr_ok`
([[sub-kernel-vivarium]]) declines a fixed request outside
`[EXEC_USER_BURROW_BASE, EXEC_USER_BURROW_TOP)` (`VIV_FORWARD` -> ENOSYS +
the unserved line) and `mmap_fixed_window` bounds it again in the kernel
(`-T_E_NOMEM` outside, the length by `BURROW_RESERVE_MAX`), so every fixed
mapping the phenotype serves lies where its `munmap` row can remove it. Real
ldso overlays land inside the whole-span reservation (in the window), so
nothing served is lost. L21 moved to `0x1_4000_0000`; L21c asserts its
`munmap` answers 0; L21d asserts a fixed request at `0x40000000` is ENOSYS.
Memory `bug_pheno_munmap_below_window_leaks_fixed_mapping` closes.

**The holotype audit's corrections in this file (the close commit).** F2
(P2): `sys_munmap_range_for_proc`'s two loops re-scanned the list from the
head per mapping (the pre-existing twin of the reprotect's four passes,
[[sub-kernel-vma]]); the validation loop walked successors after one scan and
the detach loop read `nx = v->next` BEFORE `detach_one_locked` freed `v`; at
B-1a' both loops were replaced by the one core's single scan
(`vma_detach_range_in`). F4 (P3): B-1a's fixed-anon arm admits `PROT_WRITE` alone (the
R-required gate went when `PROT_NONE` was admitted), and `mmap_fixed_window`
mapped the word bit for bit, so `vma_alloc`'s W-without-R refusal surfaced as
ENOMEM for a legal request; the window now promotes W to RW as the non-fixed
anon arm and the `mprotect` arm do, for both fixed arms
(`sys_mmap.fixed_anon_w_alone_maps_rw`). F6 (P3): the `mprotect` arm
short-circuited a zero length before testing the alignment; Linux's
`do_mprotect_pkey` tests the alignment first, so `mprotect(unaligned, 0,
prot)` is EINVAL there and answered 0 here -- reordered, and viv-pheno-probe
L23i pins it. F5 (P3, closed at B-1a'): the per-piece refund never
reached ORPHANED slots -- a D-3b window replaced inside a touched lazy mapping
left the replaced slots resident and charged, `burrow_decommit` over a
detached piece's own range did not see them, and the Burrow's last free
returned them uncharged; a regression from the whole-Burrow refund, in the
SAFE direction only (the Proc capped tighter). Closed by construction: the
replace is a detach of the window, whose release runs before the swap
(`capacity.replace_window_releases_orphans`; [[spec-capacity]]'s
`BUGGY_REPLACE_KEEPS_ORPHANS` is the shape as it was).

## B-1a': the range detach over one core, and the window (2026-09-23)

**`sys_burrow_detach_for_proc(p, vaddr, length)`** is a shape check
(`detach_shape_check`: -1 for a zero length, an unaligned base, a span
leaving user VA) and then `burrow_detach_range` for a range in the window
(`detach_in_window`; [[sub-kernel-burrow]]), or, for exactly a hardware window
(`detach_is_hw_map_locked`), ONE call under `as->lock`:
`vma_detach_range_in(p->as, proc_resource_exempt(p), p, vaddr, length, 0,
&dead)`; the chain of dead Burrows goes to `burrow_free_deferred` after the
unlock (the possibly-sleeping FILE frees run with no lock held). The ABI stays
`0 / -1` (`rc == 0 ? 0 : -1`): `SYS_BURROW_DETACH` 38 answers the Linux
`munmap` shape inside the window -- a mapping wholly inside the range goes,
one cut at an end is trimmed in place, one the range lies strictly inside is
split around it, holes are fine, and a range that maps nothing answers 0 (the
exact-match detach answered -1 to a second detach of the same range; netd's
retirement oracle depended on that and was rewritten, [[sub-netd-server]]).
The I-32 settlement -- the lazy overlap released before the geometry changes,
the eager record claimed and refunded iff the drop freed the pages or the
region lives on only in another Proc (#130/#131), a whole shared-in mapping
refunding its shared-in budget, a CODE alias anywhere refused (I-42), a CUT
shared-in mapping refused, a middle cut refused at `PROC_VMA_MAX` -- is the
core's ([[sub-kernel-vma]]). Such a map's leaves go ahead in pieces as others' do (`burrow_unmap_ahead`, since
2026-12-27), between two looks at what is there. The identity rule is unchanged: outside the
window only the exact geometry of a DMA / MMIO map, whole. Any length up to
the window: `detach_in_window` bounds it by `BURROW_RESERVE_MAX`, which is the
window since B-1a' (`_Static_assert(BURROW_RESERVE_MAX == EXEC_USER_BURROW_TOP
- EXEC_USER_BURROW_BASE)` in this file, because `syscall.h` cannot include
`exec.h` and spells the bound numerically); the >256 MiB refusal that
stranded every large lazy region is gone (`detach.lazy_over_256mib_detaches`).

**`sys_munmap_range_for_proc(p, vaddr, length)`** is the same core with the
errno through: the shape answers `-T_E_INVAL`, a range below the window
`-T_E_NOSYS` (every ELF, stack, guard and vDSO mapping lives there and the
row is not served; claiming success would leave a mapping the guest believes
is gone), and the core's `-T_E_ACCES` (a CODE region) / `-T_E_NOMEM` (no
headroom to split) pass through. `VIV_LINUX_MUNMAP` (tier 2) reproduces
Linux's two argument errors first (an unaligned `addr`, a zero `len`: EINVAL)
and then returns the call's value as is -- the row no longer maps every
refusal to ENOSYS.

**The fixed arms are window-bounded and speak the surgery's errno.**
`mmap_fixed_window` refuses a length over `BURROW_RESERVE_MAX` (`-T_E_NOMEM`),
a zero or unaligned address (`-T_E_INVAL`), and -- the kernel half of the
vivarium's `fixed_addr_ok` rule -- an address below `EXEC_USER_BURROW_BASE` or
a span past `EXEC_USER_BURROW_TOP` (`-T_E_NOMEM`); the W-to-RW promotion
(B-1a's F4) stays. `sys_mmap_fixed_file_for_proc` and
`sys_mmap_fixed_anon_for_proc` return `burrow_map_fixed`'s `-T_E_*` (INVAL for
the shape, ACCES for a CODE alias or a cut shared-in mapping, NOMEM for
headroom or slab) where they answered a flat ENOMEM. What was there goes as an unmap's
range does ([[sub-kernel-burrow]]): its leaves ahead, itself in the hold that puts the new
mapping in, and what it held given back after it (`burrow_unmap_ahead`,
`burrow_map_fixed`, `burrow_gone_end`). A writable file arm that
fails after its copy gives back the copy's footprint, pages and pagemap nodes
(`mmap_eager_unwind`; `demand_page.eager_copy_charge_pairing` asks it of a
run with nodes and of one without). Once it is mapped the copy has its page tables put in as well
(2026-12-27, `burrow_fill_private`); refused those, it goes again by an unmap, which gives the footprint
back by itself, and the window is left empty.

**The other window bounds.** `sys_burrow_attach_lazy_for_proc` and
`sys_burrow_reserve_for_proc` admit any length up to the window: a lazy
reservation commits no data pages and, with the pagemap, no metadata until a
slot is touched, so `page_count` (pages and nodes, at fault) and `PROC_VMA_MAX`
bound the real resource use, never the reservation's byte size -- which is why
a JS engine's 4 GiB region and a Wasm linear memory's reservation are both
admitted. `sys_burrow_decommit_for_proc` is bounded by the window too and, via
`advise_release`, spans the pieces a protect cut -- refusing, changing
nothing, a hole or any mapping in the range that is not a plain ANON_LAZY one
([[sub-kernel-burrow]]). The spawn validator
(`sys_spawn_full_argv_validate_req`) refuses a `page_budget` over
`proc_page_budget_hard_max()` -- the user pool, no longer a constant
([[sub-kernel-proc]]).

Deleted: `detach_one_locked` and `detach_args_check` (their bodies are the
core's phases), and every `PROC_PAGE_MAX` / `PROC_PAGE_HARD_MAX` mention in
this file's comments. The holotype audit of this surface is owed.

## Cleared Aux integration (2026-09-24)
`sys_loom_setup_handler` supplies the caller's resource-exemption verdict to
`loom_create` and binds ring identity before publication. Both independent
contracts survive the Astra merge;1691/1691 kernel tests pass on the merged CI
image. The new Aux test calls use the existing non-exempt false argument.

## Loom private routing (NA-1, 2026-10-12)

The SETUP handler sends PRIVATE_SERVICE or SERVICE_BUFFERS to
`loom_private_setup_held_for_proc`, everything else to
`sys_loom_setup_held_for_proc`, and returns a refusal's negative errno. The legacy path
returns the errnos of LOOM.md 8.2a (operator vote 7, 2026-10-13; it answered -1
before). REGISTER ops 2..9 go to `sys_loom_register_private`, which
copies the op's fixed-size record once, onto the stack for up to 64 bytes and into
kmalloc'd memory for TARGET and POOL, and results return through
`loom_record_copyout_user`. HANDLES on a private ring is -EOPNOTSUPP.
BUFFERS and ENTER branch on `loom_is_private`. Both held setups hand the handler its own
ring reference, kept across the params copyout; a copyout fault on either ring
kind passes it to `sys_loom_setup_rollback`, which closes the descriptor and
detaches the ring only while they still name this ring (2026-10-13: by number
and by range before, which a sibling thread's reuse turned against its own
file or mapping). Without the qualification lever,
every private arm is -EOPNOTSUPP. `sys_weft_share_for_proc` refuses a
private-ring VMA, so no other Proc can map one ([[sub-kernel-weft]]). Mechanism
and fixes: [[sub-kernel-loom-bridge]].

A descriptor that names no ring (a dead slot, or a handle of another kind)
answers -T_E_BADF from ENTER and, once its arguments pass, from REGISTER: the
legacy ops in every image, the private ops in the qualification image (without
the lever a private op answers -T_E_OPNOTSUPP before any lookup). An unknown
REGISTER op answers -T_E_INVAL (operator vote 6, 2026-10-13; before it ENTER
and the legacy REGISTER answered -1, which ERRORS.md forbids). A client tells
a ring closed under it from its own error by this answer. The legacy
REGISTER's argument refusals come first: -T_E_INVAL for nargs over the cap,
-T_E_FAULT for an array the kernel cannot read (vote 7). An argument wider than
its declared type is refused, never truncated (vote 8, ERRORS.md principle 6):
`sys_hidx_arg` turns a descriptor above 31 bits into an index that names
nothing, so the lookup answers -T_E_BADF after the default image's private-op
-T_E_OPNOTSUPP; an op, entries count, ENTER count or flags word above 32 bits
answers -T_E_INVAL before any lookup, and nargs is checked at full width on
both routes. Pins: `loom.setup_rejects`, `loom.setup_resource_refusals`,
`loom.register_rejects`, `loom.register_buffers_rejects`,
`loom.sqpoll_charges_thread_budget`, and `loom-bridge-probe`'s
`ordinary_refusals`, run in both images.

## Terminal interaction suboperations

SYS_PTY_REGISTER subops 16..21 use [[abi-pty-interaction]]. BIND borrows two
RIGHT_READ Spoors, resolves the real master, and takes observer stripes from
an actual devsrv client or SrvConn-backed dev9p root. It refuses the slave side,
server endpoints and other transports. Spoors stay held until the process/pts
check completes. No PID argument supplies observer identity. Existing ptyfs
subops 0..2 keep their server-only gates.

STATE/ACK/CHECK validate exact sizes and user ranges; ACK/CHECK copy into a kernel
record before the lifecycle/pts hold, STATE copies out afterward. UNBIND/WATCH
refuse nonzero unused arguments. WATCH installs only RIGHT_READ; handle-table
failure clunks the new Spoor, releasing its bounded reservation. Allocation and
uaccess never run under the process or pts spinlocks. Private reservation/read/
poll operations 32..35 have no native dispatch path.

Fresh role, incarnation, group, principal and epoch checks live in
[[sub-kernel-pts]]. The frontend cannot replace them with its earlier fd lookup.
A copyout fault may lose a consumed watch notification; the caller recovers via
STATE. A successful CHECK applies only to that admission, not a reusable token.

A KERNEL_TESTS-only wrapper calls the actual static native PTY marshaller using
the test thread's current process and TTBR0. Boot tests verify unmapped copyin/
copyout faults, wrong record sizes, wrapping user ranges and unchanged nomination
after failed copyin. This is fault-path coverage, not a positive EL0 client test.
The wrapper adds no syscall operation and is excluded from the production build.

## B-1d: SYS_BURROW_MAP_FILE over the three D-3 cores (2026-09-24)

**`sys_burrow_map_file_for_proc(p, fd, offset, length, prot, flags, addr)`**
is the native door onto the three cores the phenotype's file-backed `mmap`
rows already used, so the vouching, the eager copy and the Image cache are each
spelled once. (The phenotype's row, `viv_mmap`, looks its descriptor up once in
Linux's order, turns a readable `/dev/zero` into the anonymous call (vote 115)
and hands the held Spoor to the cores' bodies; the native door does neither,
since native code asks for anonymous memory directly, and keeps its
length-first order.) It decides the native word and dispatches:

- no `BURROW_MAP_FIXED` -> `sys_mmap_file_for_proc` (arm 1: a kernel-chosen
  window, R or R|X, through the Image cache);
- FIXED with fd -1 -> `sys_mmap_fixed_anon_for_proc` (arm 3: demand-zero at
  none / R / RW);
- FIXED with a file -> `sys_mmap_fixed_file_for_proc` (arm 2: R or R|X
  through the Image cache, RW as `mmap_eager_copy`'s private copy).

`BURROW_MAP_SHARED` (B-4) goes to none of the three: `map_shared_for_proc` maps the
memory of a [[sub-kernel-waterhole]] itself, at an address the kernel picks. Its word is
decided first, before any lookup: X is `-EACCES`; no R, FIXED or a nonzero `addr` is
`-EINVAL`. Without the flag a waterhole is refused by the cores (`-ENODEV`).

Both Image-cache arms pass `image_lookup_or_create_at` the mapper's space and
its I-32 verdict (vote 118): a private image's every minted page is charged
to the space that created the mapping ([[sub-kernel-image]],
[[sub-kernel-fault]]). They key the Image on the qid version their size probe
answered with (`spoor_file_size_vers`), not the descriptor's open-time one, so
a mapping made after a write on the client finds no Image from before it
(LARDER-DESIGN 12.6).

The order is fixed and observable: the prot and flag masks, W|X (`-EACCES`),
W without R (`-EINVAL`, no write-only AP), then per arm -- a nonzero `addr`
without FIXED (`-EINVAL`), fd -1 without FIXED (`-EBADF`), W without FIXED
(`-EACCES`), X or a nonzero offset on the anonymous window, a file map without
R -- and only then the cores, which own the lookups (`sys_lookup_mapping_spoor`,
Linux's relative descriptor order, after the cores' own length and window
checks: one naming nothing or opened `O_PATH` is `-EBADF`, one
not open for reading `-EACCES` -- until audit round 32 they answered `-EBADF`
and `-EINVAL` for the last two; `vivarium.mmap_descriptor_errnos` drives both
cores, with a readable descriptor reaching the `may_back_mapping` floor as the
control), the window check
(`mmap_fixed_window`: `[EXEC_USER_BURROW_BASE, EXEC_USER_BURROW_TOP]`), the
vouching (`exec_map_vouched`: a `may_back_exec` Dev AND a file that is no conversation
AND a mount not marked `MNOEXEC`, asked of the file with `mount_noexec_covers_file`, so that
a session which took a dead one's place is covered too, AND a Proc that is not confined,
`proc_confined`), the floor (`spoor_backs_mapping`: a `may_back_mapping` Dev AND no
conversation, `QTPOLL`) and the replace (`burrow_map_fixed` -> `vma_replace_gone_in`, the
B-1a' range detach, whose refusal set is the munmap gate's). The prot word
passes straight through: a `_Static_assert` pins `BURROW_PROT_*` equal to
`VIV_PROT_*`. One answer does not: the cores refuse an unvouched exec map with
the Linux phenotype's `-T_E_PERM`, which natively is Pouch's flat `-1` (EIO),
so the native door returns `-T_E_ACCES` in its place (`errno.h`'s rule; the
device prover's noexec leg saw the EIO first).

**What changed for the cores is who reaches them.** They were
phenotype-only ("Native scope: NONE", DISTRO D-3); a native Proc can now hold
mappings a container never could -- JIT dual maps, MMIO / DMA allowances, Loom
rings, weft shares, GPU contexts, tapestry surfaces, sealed ranges -- so the
FIXED replace's refusal set is prosecuted against every such kind (the B-1d row
in `docs/AUDIT-TRIGGERS.md`).

Two smaller moves ride the same chunk. `exec_load_into` lost its `pheno`
parameter, so `sys_execve_core` no longer threads the decided phenotype into
the load ([[sub-kernel-exec]]). And `sys_mount_for_proc`'s comment now says
what B-1d-u made true: `territory.c::mount` retains the mountpoint Spoor, with
its own reference, only as the covered member of a union the mount starts
([[sub-kernel-territory]]); the handler still releases its own.

**B-1d-v (2026-09-25): `SYS_MOUNT`'s type check.** `sys_mount_for_proc` looks
the source up (RIGHT_READ), then refuses Plan 9's `Emount` cases before
`mount()` runs: a source whose `QTDIR` bit differs from the point's, under any
flag, and any mount without `MREPL` at a point without `QTDIR` (Plan 9's
`order != MREPL`; a flagless mount appends here, where Plan 9's flag 0 is
`MREPL`). The check reads the flags and the two types only, so it takes no
lock, and it is made once, on the point's own Spoor at install: a 9P server
can re-type the point afterwards, so the resolver keeps its own type gates
([[sub-kernel-stalk]]). The refusal clunks the lookup's reference and returns `-T_E_NOTDIR`, the
one named errno in a call whose other refusals stay the flat -1
([[sub-kernel-syscall-abi]]); the votes are
[[dec-2026-09-25-mrepl-only-at-a-file]], which replaced
[[dec-2026-09-25-sys-mount-emount]].

**Vote 6 (2026-10-19): an errno per refusal.** `sys_mount_for_proc` answers
`-T_E_INVAL` for its flag checks and `-T_E_BADF` for a failed source lookup,
and maps `mount()`'s -3 (cycle) to `-T_E_LOOP` and -2 (full table) to
`-T_E_NOSPC`; `sys_unmount_for_proc` answers `-T_E_INVAL` when no entry
matches. Only the NULL guards, which EL0 cannot reach, stay -1.
`sys_resolve_mountpoint` reports its refusal through an out-parameter:
`SYS_OPEN_CREATE`'s path checks, then `stalk_err`'s cause, and a 0 from it
never reads as success. The `SYS_MOUNT` handler bounds the source index at
full width before the cast to `hidx_t`, so 2^32 + 3 no longer names handle 3
([[dec-2026-10-19-mount-errnos]]).

**Vote 5 (2026-10-19): -4 is ENOMEM.** The dynamic mount table
([[dec-2026-10-19-mount-table-dynamic]]; [[sub-kernel-territory]]) allocates a
mount's entries per mount, before `ns_lock`, and `mount()` answers -4 when it
cannot; `sys_mount_for_proc` maps that to `-T_E_NOMEM`, the namespace
unchanged. -2 now means the table holds `PGRP_MOUNT_CAP` (1024) entries.

## viv_poll_translated passes a zero timeout through (2026-09-28, #98 NP-4c)

The guest poll translation no longer widens a literal timeout of 0 to
`VIV_PPOLL_PROBE_MS` when a socket is in the set; `any_socket` and the budget
are deleted. The budget covered for a poll core that answered a remote
readiness file from a cache. The core now sends each remote file a snapshot
its server answers at once and decides only after every snapshot of the pass
is answered ([[sub-kernel-poll]]), so `sys_poll_for_proc` with timeout 0
returns netd's real verdict without the widening. Everything else in the
translation is unchanged: each socket's fd is swapped for its QTPOLL `ready`
sibling (opened per call, which is the guest-fd consumption V-5d F6 records
and NP-5 retires), caller-disabled entries are compacted away first (V-5d F1),
and the result is mapped back to the guest's fd numbers.

## The vivarium's /net files leave the guest's fd table (2026-09-29, NP-5)

The NP-4c section above names the readiness fd "opened per call ... NP-5
retires": retired here, together with four more arms of the same shape and one
older defect found on the way. The phenotype-side account is
[[sub-kernel-vivarium]]; this is the dispatcher's.

**The open core splits.** `sys_resolve_kpath_for_proc` is everything an open
does short of installing an fd: the cwd join, stalk, the permission and rights
policy, returning a referenced Spoor and the rights an fd for it would carry.
`sys_open_kpath_for_proc` is that plus `handle_alloc`. The vivarium's socket
arms call the resolve half only, so a file they hold privately passes the same
walk and the same gates a guest open would.

**Only a directory is a base** (vote 21, [[dec-2026-12-22-b4-same-file-again]]). A starting handle
that is not one answers `-T_E_NOTDIR` before the walk, whatever the path, here and in the create
core. The walk refused every real name, `.` and `..` already; a path made of slashes has no
component, so it ended on the base itself, cloned it and opened the clone with the rights of the new
open (audit round 3 of B-4, A3-1). Witness: `spawn_root.no_path_resolves`.

**One file in a read or a write.** `sys_lookup_rw_file` answers a `struct rw_file`: the
Spoor, ref-held, and whether THIS handle's calls do not wait, both from one lock hold
(`handle_get_nowait`). `rw_file_read_at` / `rw_file_write` are every gate after the handle lookup
(CWALKONLY, the positioned seekability and overflow checks, the zero length, the missing method,
the errno clamp), and the one place that chooses between the Dev's `read` and `read_now`
([[sub-kernel-dev]]). The native calls reach them through the stage (above), the kernel tests'
`sys_{read,write,pread,pwrite}_for_proc` (built with the tests only since 2026-12-23) with a
lookup and no stage. `spoor_read_on` / `spoor_write_on` are the same body for a Spoor no fd
names, the vivarium's private ones, and always wait.

**The arms.** `viv_poll_translated` polls each socket through the readiness
Spoor its socktab row caches (resolved on the socket's first poll; polled via
`sys_poll_for_proc_spoors`, [[sub-kernel-poll]]); its `ready[]` array of owned
references follows the V-5d F1 compaction and is released on every return. `connect` resolves `data` privately and hands
that reference to `handle_replace_hooked`. `accept` resolves `listen`, `remote` and
`data` privately and installs only `data`, with `handle_alloc` (a full table
is EMFILE, as Linux answers it; it was ECONNABORTED). An unconnected UDP
`sendto` and `recvmsg` resolve `data` per call (`viv_sock_resolve`) and move the
datagram through `spoor_write_on` / `spoor_read_on`.

**NP-5c, the nonblocking verb.** netd, not the Spoor, decides whether an empty
`data` read parks or answers EAGAIN, by its per-connection `nonblock` ctl verb,
and the dispatcher never wrote it: `socket(SOCK_NONBLOCK)` and `F_SETFL` set
CNONBLOCK alone, which dev9p never reads, so a nonblocking read of an empty
socket blocked, and recvmsg's 0 -> EAGAIN mapping (built on the premise that
netd answered 0 on an empty socket) reported a closed peer as EAGAIN.
`viv_sock_sync_nonblock` now writes the verb through a private `ctl` Spoor,
carrying the flag as read back after each write lands and repeating while a
peer thread moved it, so the two copies agree once the setters stop with no
lock held across an RPC. `F_SETFL` on a socket row goes through
`viv_sock_set_nonblock` (a failed verb restores the bit); `socket()` unwinds on
a failed verb; both answer ENOMEM for a shortage and EIO otherwise. recvmsg's
0 is 0 whatever the mode.

## The held spawn: `SPAWN_DEBUG_HELD` through the spawn body (2026-09-29)

`SYS_SPAWN_FULL_ARGV`'s record carries a `debug_flags` word at offset 100
([[sub-kernel-syscall-abi]]), whose one bit, `SPAWN_DEBUG_HELD`, asks for the
child to be parked before its first instruction ([[sub-kernel-birth-hold]]).
The dispatch side is four decisions.

**The bit is refused twice and gated nowhere.** A bit outside
`SPAWN_DEBUG_FLAGS_ALL` is refused with -1 by `sys_spawn_full_argv_validate_req`
at the syscall boundary, and again at the top of the spawn body, which kernel
tests call directly. Both run before anything is allocated. The bit has no
entry in the spawn-permission gate: it restricts only the spawner's own child
and confers no access to it. Reading or controlling the child still takes an
attach through the [[inv-i39]] gate.

**The request picks the entry; the child's mark decides the wait.** The body
reads the bit into a local before `rfork`, because the argument block belongs
to the child once `rfork` returns, and hands it to the thunk as
`sa->debug_held`. The thunk then enters EL0 through `userland_enter_held`
instead of `userland_enter`, after `exec_setup` and after the spawn-permission
stamp, so the stamp still lands before any user instruction. Whether the child
waits at its birth park is read from its live mark, `Proc.debug_birth_hold`, so
a hold released while the child was still loading simply falls through.

**The fork marks the child before it is findable.** A held spawn forks with
`rfork_spawn_held`, which stores the UNBORN mark in the same table-lock hold that
links the child, so no reparent, sweep or `/proc` walk sees it linked but
unmarked. An unheld spawn keeps `rfork_with_caps` and the path it always had.

**The return waits for the park, on the calling Proc's children.**
`spawn_await_birth` returns once the child has parked, had its hold released,
stopped being ALIVE, or left the caller's children. The parent it waits on is
`current_thread()->proc`, the Proc `rfork` forked, which a kernel test's `p` is
not always. A caller killed while waiting unwinds (#811), and its own death then
kills the child through the orphan rule. `sys_spawn_full_argv_env_for_proc`,
its no-environment wrapper `sys_spawn_full_argv_cwd_for_proc`, the no-cwd
wrapper `sys_spawn_full_argv_debug_for_proc` and the budget wrapper under that
are the kernel-test entries, declared where the tests call them.

## `viv_wait4` answers a caught note with EINTR (2026-10-05)

`wait_pid_for` returns `WAIT_PID_NOTEINTR` (-2) when a caught note ends a Linux
`wait4`'s park ([[sub-kernel-proc]], [[chg-2026-10-05-signal7-list]]).
`viv_wait4` maps it to `-T_E_INTR` BEFORE the `reaped < 0` line that answers
`ECHILD`: read as `-1`, the interrupted wait would tell the guest it has no
children, and a shell would stop waiting for a job that is still running.
Nothing was reaped, so nothing is written to `wstatus`; the handler runs at the
call's tail. The native `SYS_WAIT` handler and the kernel's own reaper in
`joey.c` never see -2: neither runs with `note_interruptible` set.

## `SYS_WAIT_PID` admits `WAIT_PACKED`; `viv_wait4` always asks for it (2026-10-12)

`sys_wait_pid_handler` rejects any flag bit outside `WAIT_WNOHANG |
WAIT_UNTRACED | WAIT_CONTINUED | WAIT_PACKED` (-1), so a caller learns that a
flag is unknown instead of getting a word it did not ask for. gcpark-b added
`WAIT_PACKED` (8): the Linux `wait(2)` word for an exit or a death, with no stop
or continue report and neither latch consumed ([[sub-kernel-proc]]). Pouch's
`waitpid` passes it on every call. `viv_wait4` passes it too, and stores the
word the kernel returns unchanged. It used to pack the word itself when no
PTY-1e flag was asked for, deciding before the call because a raw status and a
packed stop can be the same number; that repack could only ever say "exited",
so a guest whose child died of `pipe` read exit 1. Now the kernel records the
death's signal and the guest reads `WIFSIGNALED` `SIGPIPE`, as on Linux
(viv-pheno-probe L329/L330 require it). Native callers that pass no packing
flag still get the raw status, where every death by note reads 1.

## The sleep rows' shells (2026-10-05, VIVARIUM 6.29)

`viv_nanosleep(req, rem)` and `viv_clock_nanosleep(clk, flags, req, rem)` are
the uaccess half of the sleep rows; the sleep itself is `vivarium_clock_sleep`
([[sub-kernel-vivarium]]). The order is Linux's: `clock_nanosleep` judges the
clock (`vivarium_clock_nanosleep_decide`) before it touches `req`; then
`viv_sleep_req` validates and copies the request in (EFAULT) and judges it
(EINVAL); then `viv_sleep` sleeps. `struct t_timespec` is Linux's timespec
field for field, so the copy is a copy. `rem` is written only for a relative
sleep that a caught note ended, with what was left, and through
`uaccess_copy_out`, which takes any alignment; a faulting `rem` turns the
`EINTR` into `EFAULT`, as Linux's copy-out does. An absolute sleep never writes
`rem`, and a completed sleep never touches it. Both dispatch arms return the
shell's s64 straight into `x0`, so 101 and 115 never reach the native
`SYS_JIT_CREATE` and `SYS_PCI_IRQ_CREATE` arms for a Linux caller.

`SYS_PCI_IRQ_CREATE`'s two permission refusals, no `CAP_HW_CREATE` and a function outside the
caller's allowance, are `-EACCES`; they were `-T_E_PERM`, the flat -1 ERRORS forbids a handler.
`sys_burrow_map_file_for_proc` translates the same value from the file-map cores for its native
caller, and the Linux phenotype's arms keep EPERM.

## A `kill` note forces a final close already under way (2026-10-07)

`SYS_POSTNOTE`'s kill cascade (`postnote_kill_cascade_locked`) terminates the
target through `proc_group_kill`. On a target already terminating that sets
`PROC_FLAG_EXIT_CLOSE_FORCED` before the death wake, so a final close waiting
on a 9P server stops waiting and hands the rest to the closer (ARCH 7.9.1 part
B, [[sub-kernel-death]]); a first kill terminates exactly as before, except that a confined
Proc's final close is forced by the first one too.

## SYS_POSTNOTE's walk serves the phenotype's kill family (2026-10-13, S-2)

The Linux phenotype's `kill`, `tkill` and `tgkill` ([[sub-kernel-vivarium]],
"The kill family") post through `SYS_POSTNOTE`'s own two arms rather than a
gate of their own: `postnote_self` for the caller, and the parent-gated walk
for anyone else. One shell, `viv_kill(ctx, p, pid, tid, sig)`, serves all
three numbers from `viv_tier2` (`tkill` and `tgkill` refuse an id <= 0 with
`EINVAL` first, as Linux does). The walk's context gained two fields:

- `target_tid` (> 0): the target is the Proc holding that thread, found with
  `proc_holds_tid`, which walks the candidate's threads under its thread lock
  ([[lock-proc-threads]]); a `tgkill` whose tgid is a different Proc names no
  thread (`ESRCH`). Tids and pids are one id space (thread-model C6), so a tid
  never equals another Proc's pid, and a main thread's tid is its pid, so
  `tgkill(pid, pid)` names the main thread, as Linux programs assume. Both spawn arms build the thread unlinked and admit it with
  `proc_thread_admit` (the claim and the cap again, then the link, in one hold),
  after lockless pre-checks that spare a doomed spawn its allocation; each reads
  the new tid before `ready()`.
- `err`: with `result` -1, why, as `SYS_POSTNOTE` answers it since S-3 (below):
  `ESRCH` for a mismatched tgid, `EACCES` for the gate, `notes_post`'s own
  `EINVAL` or `EAGAIN`. `viv_kill` turns `EACCES` back into Linux's `EPERM`.

A NULL `name` is signal 0: the gate runs, nothing is posted. The order inside
the walk is the gate, then ALIVE, then the post, so a dead target that is not
the caller's child reads the gate's refusal. (S-2 added a `target_dead` field
for the phenotype's zombie answer; S-3 moved that rule into the walk itself.)
`viv_tier2` narrows `pid`, `tid` and `sig` to `int` before the shell sees
them, as Linux's prototypes do: a guest may leave the high half of a register
unspecified.
`viv_kill_for_test` drives the real shell with an explicit caller and a NULL
`ctx`; a self-directed `snare:*` death answers 1 there instead of ending the
harness (`notes.kill_family_gate`). A tid goes to `proc_note_thread` with the caller
as sender, which only a self-managing target's queue records
(`notes.direct_fallback_records_its_sender`).

`rt_sigaction`'s tail is `viv_sigaction_settled`: what a stored disposition means for
what is already pending. One that ignores discards it (`notes_discard_name`); one that
terminates rouses every peer with a pending word (`proc_note_direct_rouse`,
[[sub-kernel-notes]]). `viv_sigaction_settled_for_test` drives it.

## SYS_POSTNOTE answers errnos; a self-posted fault snare ends the caller (2026-10-14, S-3)

`sys_postnote_handler(ctx, pid, name_va, name_len)` answers every refusal
with its own errno ([[dec-2026-10-14-postnote-errnos]]): `-T_E_INVAL` for a
zero or over-long length, a NUL or non-printable byte, or a name `notes_post`
refuses; `-T_E_FAULT` for a name it cannot read; then the arms' own answers.
The cross arm is `postnote_cross(caller, pid, name)`: first the name, through
`notes_name_user_postable` (the gates `notes_post` asks of every userspace
post, in one function), so a refused name is `-T_E_INVAL` whatever the target
-- dead, missing or alive -- as the phenotype's `kill` judges its signal
before its walk; then the walk under `proc_for_each`, then 0, `-T_E_SRCH` when no Proc holds the pid, or the walk's
`err` -- `-T_E_ACCES` from the gate, never `-T_E_PERM`, which is the flat `-1`
Pouch's seam reads as `EIO`. The walk accepts a post to a target past ALIVE
and posts nothing: only the caller's own children get past the gate, and a
dead one is still a process until it is reaped. `postnote_self` returns
`notes_post`'s errno.

The handler takes `ctx` for one reason. Before the self arm it asks
`notes_self_death_snare(name)` ([[sub-kernel-notes]]); a self-post of
`snare:segv`, `snare:bus`, `snare:ill`, `snare:fpe` or `snare:abort` calls
`proc_fault_terminate(snare, ctx->elr)` with the kernel's own literal and
never returns ([[dec-2026-10-14-self-death-snare]]) -- the death `viv_kill`'s
SELF_DEATH arm gives the Linux phenotype, so the two phenotypes share one
spelling. A snare posted to another Proc reaches `notes_post`, which refuses
it.

`sys_postnote_cross_for_test` now drives `postnote_cross` and returns the
syscall's own answer. `notes.postnote_errnos` pins each refusal on both arms
against a control post that lands, and `notes.self_death_snare` compares the
native set with the phenotype's row by row.

## The empty name is the probe; SYS_GETPPID (2026-10-15, B-3b vote 6)

A zero `name_len` no longer answers `-T_E_INVAL`: it is the probe `kill(pid,
0)` maps to, handled by `postnote_probe(p, pid_raw)` before the name is
read (x1 is ignored). Self -- `pid` 0, or the caller's own after the same
`(int)` narrowing a post applies -- answers 0 with no gate; any other pid goes
to `postnote_cross(p, pid, NULL)`, whose name check now skips a NULL name, and
the walk's existing `!w->name` arm answers after the parent gate and the
past-ALIVE check without posting. So a probe answers 0 for the caller's child
(dead but unreaped included), `-T_E_ACCES` for any other Proc and `-T_E_SRCH`
for none, and never `-T_E_INVAL` or `-T_E_AGAIN`; it discloses nothing a
post with a valid name does not. `sys_postnote_probe_for_test` drives it;
`notes.postnote_errnos` pins self, pid 0, child, a 2^32-aliased child,
non-child, missing pid, a child probing its parent, a dead child and a dead
non-child, with no note queued by any of them.

`sys_getppid_handler` (132) returns `proc_parent_pid(p)` through its arm
`getppid_of`, the accessor the phenotype's getppid shell already used, under
`g_proc_table_lock`. `clock.identity_syscalls` asks the handler as the test
thread, which runs as kproc, whose pid and parent pid are both 0, so that
assert alone cannot tell the parent from the Proc itself; it also asks the arm
(`sys_getppid_for_test`) and the accessor of the child of a linked pair, where
the two differ.

## `lseek(fd, 0, SEEK_CUR)` does not store (2026-11-02, B-3h audit round 3)

It answers the cursor and writes nothing, so `ftell` or a lock request's `SEEK_CUR`
cannot rewind a read a peer thread has just finished. Linux's `fcntl` never writes
`f_pos` either. Any other `lseek` still stores without a lock, and so does a read's
own advance, so two threads racing on one cursor can lose an update, against POSIX's
atomicity list (2.9.7).

## SYS_LOOM_REGISTER answers -errno (2026-10-07, B-2b)

`sys_loom_register_handler` and its two `_for_proc` cores moved from the bare
-1 set to the errno set ([[dec-2026-10-07-loom-register-errno]]): `-EBADF`
when `handle_get` fails for the ring or for a listed fd (the rollback clunks
the refs already taken), `-EFAULT` when the argument array fails validation or
a byte of it faults, the errno `loom_register_handles` returns -- a failed
write-behind flush's own, passed through from `dev9p_loom_register`
([[sub-kernel-loom]], [[sub-kernel-ninep-dev9p]]) -- and `-EINVAL` for the
rest (not a Loom, an unknown op, `nargs` over the table). `nargs` is a u32 by
the ABI, so its upper bits are ignored as before.

## Loom setup rollback (2026-10-12)

A params-copyout fault in the SYS_LOOM_SETUP handler calls
`sys_loom_setup_rollback`: `handle_close` followed by the charge-settling
`sys_burrow_detach_for_proc`. It no longer uses the unsettled `burrow_unmap`, so a
faulting caller never leaks the ring's charge. Mechanism and the setup's own
reference: [[sub-kernel-loom]].

## B-2e2: `SYS_ICACHE_SYNC_SPACE` and 128 MiB regions (2026-10-13)

Dispatch 128 (`sys_icache_sync_space_handler`) takes no argument: it refuses
only a caller with no address space (unreachable from EL0) and otherwise calls
[[sub-kernel-sched]]'s `sched_sync_space` on the caller's space and returns 0.
That returns once every other CPU whose per-CPU record names the space has
acknowledged a barrier IPI by ticket ([[sub-kernel-gic]]), the event
`SYS_ICACHE_SYNC` gives only the calling CPU, for code published to threads
that never pass a resume point (Wasm's BBQ and OMG, B-2e3). It is not gated:
it interrupts only CPUs running the caller's own threads, reads no memory and
changes no mapping. It has no timeout and yields between checks, the kernel
being non-preemptible in a syscall. Design: `JIT-ON-WX-DESIGN.md` B-2 item 4;
decision `dec-2026-10-13-icache-sync-space`.

`JIT_REGION_MAX` is 128 MiB (operator vote `dec-2026-10-13-jit-region-128`),
JavaScriptCore's ARM64 pool without jump islands. Every quantity sized by it
is a bound, not an allocation: `SYS_JIT_CREATE`'s length check, the
`SYS_ICACHE_SYNC` range check and its page walk (32768 slots at most, paid by
the caller's own length), and the slot table, whose nodes are charged as a
touch creates them. `jit.max_region_is_a_reservation` creates a region of
exactly the bound and touches its last page; `jit.region_is_128_mib` pins the
value; `jit.create_rejects_bad_args` refuses one byte more.

The doubling has a cost the bound does not hide. A syscall body is not
preemptible, so a `SYS_ICACHE_SYNC` of a whole region keeps its CPU from every
other thread for the whole walk, twice as long as at 64 MiB: interrupts are
still taken, the walk is bounded, and the caller pays with its own length
(JavaScriptCore syncs only what it has just emitted). On a part whose I-cache
aliases, `arch_icache_sync_range` invalidates the whole I-cache once per page,
32768 broadcast invalidates for a full region where one after the walk would
do; no current target takes that path (QEMU and the Pi are PIPT,
`arch/arm64/hwfeat.h`). Both were weighed in the B-2e2 audit (round 1, F4, P3)
and left as they are.
## Argument width (2026-10-13, vote 8)

Every argument reaches a handler as a whole register, and a handler that reads
a narrower type refuses a value that does not fit instead of casting the high
bits away (ERRORS.md principle 6; the forms are in [[sub-kernel-syscall-abi]]).
The helpers sit at the top of `syscall.c`: `sys_hidx_arg` (a descriptor wider
than an index becomes -1, so the lookup refuses it after any check that
precedes the lookup), `sys_s32_arg` (pids, poll's timeout: exactly the
sign-extension an `int` binding produces) and `sys_word32_arg` (torpor's
expected value: either extension). An unsigned 32-bit word is compared against
`0xffffffff` where the cast used to be, so every earlier refusal keeps its
order. `tools/check-arg-width.py` runs in `build_ramfs` beside the invariant
registry check, self-tests first, and fails on any cast to a narrower type in
`syscall.c` of a raw word (a `u64` parameter, a register read from the
exception frame such as `ctx->regs[0]`, or a `u64` local copied from one) that
no full-width compare, mask with a 64-bit complement or helper precedes. The
frame rule found `sys_rfork_handler`, which took the whole frame and cast its
flags word down: it now refuses a flags word wider than 32 bits with -EINVAL,
and `fork.rfork_arg_rejection` pins it against the RFPROC leg one bit away. A
deliberate narrowing carries a `// width:`
note on its line or the line above (exits' status byte, pci_claim's packed
ordinal, a protection word `burrow_prot_word_check` or `sys_attach_9p_flags_ok`
already refused). It reads the cast, not the value: a constant bound named in
capitals passes unread, and a comparison whose result is ignored would pass,
so the audit still reads each guard. Functions named `viv_*` are exempt: they
translate Linux calls, whose narrowing is Linux's ([[sub-kernel-vivarium]]).
`/bin/argwidth-probe`, spawned by `syscall.argwidth_probe`, makes each covered
call twice from EL0, the second time with a bit set above the declared width,
and requires the refusal from the wide call and anything else from the narrow
one. A narrow call that could change a shared file (wstat) names a closed
descriptor, so it passes the width check and stops at the lookup's -1: the
probe runs inside the suite, and a chmod of a ramfs binary would outlive it.
Not covered at runtime, because their refusals share the flat -1 (ER-3)
or need hardware or a service: the hardware handles (irq_wait, mmio_map,
dma_map, dma_segments, pci_info, burrow_from_hostmem), weft_map, mount,
attach_9p and attach_9p_srv, srv_accept and srv_peer, the tty pair,
walk_create and the create form of open. Those rest on the static check.

**The two root calls.** `SYS_CHROOT` and `SYS_PIVOT_ROOT` are one body,
`sys_new_root_for_proc(p, fd, pivot)`, over `sys_lookup_root_source`: the read
right, a directory, and for one that is open its unopened form
([[sub-kernel-territory]]).

**Width audit round 1 append (2026-10-14).** `sys_lookup_root_source` (chroot,
pivot_root) and `sys_resolve_dir_wr` (unlink, both rename directories) cast a
raw fd down unchecked; both now take `sys_hidx_arg`. The width checker had
never read them: its function pattern stopped at a `*` in the return type. It
now reads pointer-returning functions, ignores a `// width:` inside a string,
and counts a compare as a guard only when its statement refuses (returns, or
opens a block that returns). `spoor_create_install`'s rights cast carries a
note naming its callers' full-width omode check, which the old rule had taken
from a strip. The native arms now live in `syscall_native_switch`; the
phenotype branch stays in `syscall_dispatch_body`. Probe pairs: unlink's
parent fd and rename's two directory fds, through a path handle and a missing
name. chroot and pivot_root are covered statically only (the probe shares its
parent's namespace).

**Width audit round 2 append (2026-10-14).** The checker keeps char literals
whole when it strips comments (a `'"'` had paired with a string's quote and
blanked the rest of its line), and a compare on a cast of the word (`(u32)x >=
N`) no longer counts as a guard: it is a low-half compare. A guard that returns
any value counts, `return 0;` included; the cast never sees the wide word,
and the answer's errno is review's question. Self-test cases charq, castcmp,
castmask and clamp.

**Width audit round 3 append (2026-10-14).** The checker normalises spacing
before it searches for a guard, so `(u32)  x >= N` is still a cast compare
(self-test castnote), and the mask guard takes the same uncast rule.

The guard search normalises every run of whitespace, newlines included, so a
cast split from its word across a line is still a cast compare (self-test
castnl).

## A failed call publishes no descriptor (2026-10-14, vote 10)

Twelve sites installed a descriptor and, on a later failure, closed it by
number. A peer thread could close and reuse the number in between and have
its own file closed. The sweep moved every one of them onto the reserved slot
of [[sub-kernel-handle]] ([[dec-2026-10-14-descriptor-slot-reservation]]).
The pattern is reserve, do the work that can fail, install last.

- **The open and create cores take a finish policy** (`struct
  sys_open_finish`: `cloexec`, `dir_required`, `keep`). `sys_open_finish`
  checks O_DIRECTORY on the resolved Spoor's qid before anything is
  installed. It sets close-on-exec in the install's own hold
  (`handle_alloc_cloexec`), or hands the Spoor back instead of installing
  it. `sys_open_kpath_how` and `sys_open_create_kpath_how` thread the policy
  through `open_create_try_create` and `spoor_create_install`. The `_for_proc`
  names keep their old behaviour with a NULL policy.
- `sys_copy_open_path` is SYS_OPEN's user-path copy, shared with the
  phenotype's openat and fchmodat.
- `sys_wstat_spoor_consume` is the wstat core's second half: field words
  already checked, the Spoor's reference consumed. fchmodat calls it on a
  Spoor it never installed.
- **pipe**: `sys_pipe_reserve` takes both numbers and creates the pipe,
  `sys_pipe_install` fills both, and `sys_pipe_abandon` returns both. Native
  SYS_PIPE is reserve plus install. A table with one free number now refuses
  before anything is published, where it used to install the read end and
  close it.
- **hypha** (2026-12-22): `sys_hypha_for_proc` has the same order, both numbers
  reserved before the hypha is made, then the room for both queues in the held count, so a refused
  call allocates nothing. It passes each refusal's errno up.
- **waterhole** (2026-12-22): `sys_waterhole_for_proc` takes the number, then the room in the
  held count, then the memory. `map_shared_for_proc` is `SYS_BURROW_MAP_FILE`'s fourth arm;
  `sys_wstat_for_proc` sends a waterhole's size, and only that, to `waterhole_resize_for_proc`.
- **offer and claim** (2026-12-22): `sys_offer_for_proc` and `sys_claim_for_proc` check the words
  and leave the rest to [[sub-kernel-mycelium]]. The handlers bound `count` before they allocate,
  copy the array in once and never read it again. A claim copies it out on 0 and on a mismatch
  (`told`), not on any other refusal. If that copy fails after a claim, the new handles are closed
  by number and object, with references held so that no other file can have taken an address.

- **connect**: `viv_sock_connect_dial` takes the socket's ctl Spoor once and
  runs `viv_sock_connect_dial_on` on it. The dial is written to it, and
  `handle_replace_hooked` swaps only while the number still names it
  ([[sub-kernel-vivarium]]). `viv_socket_for_test` drives the real socket arm
  through `viv_tier2`.
- **The socket arms' row lookup** (`viv_sock_row`) refuses a number that is not
  live before it reads the row, so a reserved number's row is EBADF.
- **close's hook** (`viv_socktab_drop_closing`) drops the row inside the
  handle-table hold that answers whether the number is reserved
  (`handle_locked_unless_reserved`, [[sub-kernel-handle]]).

The phenotype sites are in [[sub-kernel-vivarium]].

## The socket verb arms prove their ctl (2026-10-19, 17:09Z)

`viv_sock_pin_ctl` is the one place the three arms that write netd a ctl verb
reach the fd: it pins with `sys_lookup_rw_handle` and keeps the pin only if
`viv_socktab_ctl_is` says it is the row's own ctl, before any side effect (the
identity, its lifecycle and the refusal errnos are in [[sub-kernel-vivarium]]).
None of the three writes by number any more; `spoor_write_common` keeps its
native callers.

- **connect.** `viv_sock_connect_dial` pins through it -- RIGHT_WRITE for a
  fresh dial, no right for a CONNECTING finish, which writes nothing -- and
  `viv_sock_connect_dial_on`'s swap is `handle_replace_hooked` with connect's
  commit (`viv_socktab_connected_locked`) as the hook, so the swap and the
  CONNECTED transition are one step ([[sub-kernel-handle]]). The commit carries
  the ctl Spoor the swap took out, so it also lands on a row a peer re-made
  with that identity. A refused swap whose same-epoch row is CONNECTED returns
  0: a peer finished the same connect.
- **the datagram sendto.** `viv_sock_dgram_sendto` copies and parses the
  destination and hands it to `viv_sock_dgram_send`, which pins, writes the
  re-dial to the pin, and holds the pin through the data open and the send: a
  fid on connection N keeps netd from handing N to another socket while data is
  opened by path. A caught signal during the re-dial stays EINTR; any other
  short write is ECONNREFUSED.
- **listen.** `viv_sock_listen` pins after its decide and writes the announce to
  the pin.

Test drivers beside the others: `viv_listen_for_test` (the real arm through
`viv_tier2`), `viv_sock_dgram_send_for_test` (past the parse, with a kernel
address and an empty payload, so no user memory is read), and the KERNEL_TESTS
hook `viv_sock_pin_hook_for_test`, which runs a test's stand-in peer thread
between an arm's row read and its pin.


## A refused eager attach frees behind the lock (2026-12-29)

`SYS_BURROW_ATTACH` (37) makes its memory, up to 256 MiB, before it takes `as->lock` to place it, and can be refused then: the
space ends, the window has no gap, or the space has no mapping left. The Burrow's last reference goes after the unlock on
each of the three, for a free wipes ([[sub-kernel-mm-phys]]): under the lock that was some 4 ms of one CPU without a
switch on the development Mac, as often as a program asked with its window full. Witness: `long_loops.a_refused_attach_is_wiped_unlocked`, which counts the locks held.

## Lazy reservations share one core, and it merges (2026-10-19, B-3e vote 2)

`lazy_reserve_core` is now the one body of `SYS_BURROW_RESERVE` (124; the
phenotype's anonymous `mmap` reaches it through the reserve handler) and
`SYS_BURROW_ATTACH_LAZY` (83). Under `as->lock` it places the range first-fit
in the burrow window, then tries `vma_extend_anon_in` ([[sub-kernel-vma]]),
which serves the range from an adjacent lazy mapping's Burrow and adds no VMA;
when nothing qualifies it mints a fresh Burrow, maps it and raises the ceiling
to RW, as before. The core answers `-T_E_NOMEM`; `SYS_BURROW_ATTACH_LAZY` still
answers -1 for every refusal, its long-standing ABI. The construction handle is
dropped in the same `as->lock` hold as the map (the mapping holds the Burrow,
so the drop cannot free it), so a sibling thread's reservation beside it never
finds the Burrow named by a handle and mints where it would extend: the mapping
shape does not depend on scheduling. `MAP_FIXED` anonymous maps keep their own
path and are never served by an extension; the anonymous arm drops its handle
in the same hold on success, and a later kernel-placed reservation may extend
the mapping like any lazy mapping in the window.

Five unmaps re-take `as->lock` after dropping it since their own map: the Loom ring
setup's three failure paths (`sys_loom_ring_detach`) and weft map's failure and CAS-loser
paths (`burrow_unmap_made`, [[sub-kernel-burrow]]). Each unmaps only while
the VMA at `va` is still the Burrow this call mapped, over exactly that range:
the identity check the weft clunk already made (G-2 audit F1). Without it a
sibling thread could swap its own lazy mapping in at the VA and have it
removed, and with the merge the orphaned slots became an extinction
([[sub-kernel-burrow]], OPEN-BUGS 20:36Z).

## Shared anonymous memory through the mmap row (2026-11-14, votes 117 + 119)

`lazy_reserve_core(p, length, align, prot, ceiling, shared)` gained the mint's
ceiling and a shared bit. A shared reservation never extends a neighbour (an
extension serves the range from another Burrow, which would make private
memory shared or shared memory private), and neither does one under a ceiling
below RW; otherwise it mints `burrow_create_anon_shared(length, p->as,
exempt)` -- the payer set BEFORE `burrow_map`, so `vma_payer_mark_fresh` finds
that the creator pays ([[sub-kernel-vma]]) -- or the private lazy Burrow, then
sets the ceiling. The two existing callers pass `(VMA_PROT_RW, false)` and are
unchanged. `sys_mmap_anon_core(p, length, prot, ceiling, shared)` is the
phenotype's anonymous body over it (`prot` above the ceiling `-T_E_ACCES`, a
zero length `-T_E_INVAL`, a length past `BURROW_RESERVE_MAX` `-T_E_NOMEM`), and
`sys_mmap_fixed_anon_core(p, addr, length, prot, ceiling, shared)` is the
`MAP_FIXED` overlay's, which `sys_mmap_fixed_anon_for_proc` (the native door's
arm 3) wraps at `(VMA_PROT_RW, false)`. `sys_get_mapping_spoor` reports the
descriptor's write right beside its read right, for `viv_mmap`'s `/dev/zero`
rules, which answer a length past the window (`ENOMEM`) before any of them
([[sub-kernel-vivarium]] has the order and the mapping of each case).

The madvise row's release split in two: `advise_release_core(p, vaddr, length,
shared_ok)` is the shape-checking body, `sys_burrow_decommit_core` its
`shared_ok = false` form (`MADV_FREE`; the native 84 still flattens it to -1)
and `sys_burrow_dontneed_core` its `shared_ok = true` form (`MADV_DONTNEED`),
which over a shared mapping only uninstalls ([[sub-kernel-burrow]]). No
syscall number, native word or Linux row was added.
