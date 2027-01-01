---
id: sub-libthyla-rs
type: sub
title: "libthyla-rs — the native runtime: RAII over the handle table, one error type, and two invariants it makes unexpressible"
parent: moc-userspace-runtime
code:
  - usr/lib/libthyla-rs/src/service_worker.rs
  - usr/kaua-term-probe/src/service_owner.rs
  - usr/lib/libthyla-rs/src/alloc.rs
  - usr/lib/libthyla-rs/src/cap.rs
  - usr/lib/libthyla-rs/src/env.rs
  - usr/lib/libthyla-rs/src/err.rs
  - usr/lib/libthyla-rs/src/last_words.rs
  - usr/lib/libthyla-rs/src/fs/dir.rs
  - usr/lib/libthyla-rs/src/fs/file.rs
  - usr/lib/libthyla-rs/src/fs/metadata.rs
  - usr/lib/libthyla-rs/src/fs/mod.rs
  - usr/lib/libthyla-rs/src/fs/options.rs
  - usr/lib/libthyla-rs/src/fs/path.rs
  - usr/lib/libthyla-rs/src/fs/times.rs
  - usr/lib/libthyla-rs/src/handle.rs
  - usr/lib/libthyla-rs/src/hardware.rs
  - usr/lib/libthyla-rs/src/identity.rs
  - usr/lib/libthyla-rs/src/io.rs
  - usr/lib/libthyla-rs/src/jit.rs
  - usr/lib/libthyla-rs/src/loom.rs
  - usr/lib/libthyla-rs/src/memory.rs
  - usr/lib/libthyla-rs/src/loom/ring_abi.rs
  - usr/lib/libthyla-rs/src/mycelium.rs
  - usr/lib/libthyla-rs/src/net.rs
  - usr/lib/libthyla-rs/src/notes.rs
  - usr/lib/libthyla-rs/src/poll.rs
  - usr/lib/libthyla-rs/src/poll_worker.rs
  - usr/lib/libthyla-rs/src/poll_worker/qualification.rs
  - usr/kaua-term-probe/src/readiness_qualification.rs
  - usr/lib/libthyla-rs/src/pty_observer.rs
  - usr/lib/libthyla-rs/src/process.rs
  - usr/lib/libthyla-rs/src/procs.rs
  - usr/lib/libthyla-rs/src/rand.rs
  - usr/lib/libthyla-rs/src/sched.rs
  - usr/lib/libthyla-rs/src/territory.rs
  - usr/lib/libthyla-rs/src/thread.rs
  - usr/lib/libthyla-rs/src/time.rs
  - usr/lib/libthyla-rs/src/torpor.rs
  - usr/lib/libthyla-rs/src/utf8.rs
  - usr/lib/libthyla-rs/src/weft.rs
  - usr/lib/ninep/src/lib.rs
audit: light
guarded-by: [inv-i5, inv-i12, inv-i32]
validated-by: [prose, gate-interactive, gate-smp]
locks: []
hazards: []
abis: [abi-errno, abi-handle-rights]
design:
  - "docs/UTOPIA-SHELL-DESIGN.md section 15"
  - "docs/ARCHITECTURE.md section 3.5"
created: 2026-08-03
updated: 2026-12-31
---
## A hardware create's refusal says why (2026-12-14, operator votes M84, M89, M90, M91)

The kernel's hardware creates answer an errno per cause, so `Mmio::new`,
`Irq::new` and `Dma::new` return the kernel's cause through `hw_error` and
`from_syscall_return`: `Busy`, `NoSpace`, `NoMemory`, `InvalidArgument`,
`PermissionDenied`, `TooManyOpenFiles`. ENODEV (a PCI claim of no such
function) reads `Error::Other(19)`. `hw_error` keeps its -1 arm for the calls
that are not creates (`SYS_MMIO_MAP`, `SYS_IRQ_WAIT`, `SYS_DMA_MAP`).
`PciDev::claim_nth` still maps any failure to `PciError::Claim`.

`Dma`'s comment says what holds on a board that keeps memory for its devices ([[sub-kernel-devmem]]): the
buffer is not cacheable, so no atomic may lie in it; its pages are not given out again after a drop; and
`paddr` is the CPU's address, which a bus with `dma-ranges` calls something else.

**Which barrier is for whom** (2026-12-28). `virtio_rmb` is `dmb ishld` and right for a device that a hypervisor plays: that one is another CPU of
the same domain. A device of a board goes to memory from outside the inner shareable domain, so `dma_rmb` (`dmb oshld`, after it says that it
is done and before its data is read) and `dma_wmb` (`dmb oshst`, after a descriptor is written and before the device may see it) are for those. No emulator shows the difference.

## OutSink holds output to the line (2026-12-14, operator vote M80)

`io::OutSink` wrote each `put` and each `core::fmt` piece in its own write: a
`{:02x} ` is two pieces, padding is one write per character, and hexdump's row
was about forty writes, so another writer's line could land inside one. It now
holds output to the line in a 4 KiB buffer and writes whole lines at once: at a
newline (everything through the last newline of a `put`, with what was held
before it, as one write when it fits), when the buffer fills, before the latch
is read (`failed`, `reader_gone` and `finish` flush first, so the answer covers
everything put), on drop, and on `flush`, which a program calls before it
waits with a prompt or a frame that ends with no newline. `put_whole` writes
what is held and then its buffer in one write, newline or not: lantern's
frames. A line longer than the buffer leaves in more than one write. The
latch's three readers take `&mut self`. Rust's `Stdout` is a `LineWriter` the
same way; Plan 9's print(2) writes once per call; C stdio line-buffers a
terminal only. The host tests (`out_line_*`, `out_sink_latch_is_asked_after_the_flush`)
drive the buffer and the latch under the `host-test` stubs.

## PermissionDenied from a hardware create (2026-12-14, operator vote M83)

`Mmio::new`, `Irq::new` and `Dma::new` answer a refused authority -- no
`CAP_HW_CREATE`, outside the driver's allowance, a revoke at the commit -- as
`Error::PermissionDenied`: the kernel answers -13 there now, and `hw_error`
maps every value but the flat -1 through `from_syscall_return`. The other
rejections carry their own errno since votes M84, M89, M90 and M91 (above).
`PciDev::claim_nth` maps any failure to `PciError::Claim`, as before.

## TooManyFilesInSystem (FT-2, 2026-11-30)

`Error::TooManyFilesInSystem` maps errno 23 (`T_E_NFILE`, `ENFILE`) both ways and displays
"too many files open in system": a 9P session's fid table is full of bound fids (ARCH
21.12). Musl's `ENFILE` is the same 23, so Pouch programs read it unchanged.

## TooManyOpenFiles (vote M75, 2026-12-10)

`Error::TooManyOpenFiles` maps errno 24 (`T_E_MFILE`, `EMFILE`) both ways and displays
"too many open files": the Proc's handle table has no free slot, which every
installing call now answers (it read `Other(24)`, or `Io` where the kernel answered
-1). Musl's `EMFILE` is the same 24.

## Dedicated service owner (October 2)

`ServiceWorker<S>` owns shared state, four nonblocking pipe FDs and a 128-KiB
stack plus 4-KiB guard. Its child borrows those allocations until kernel clear-tid
join. Setup waits five seconds past the worker's last notice, and explicit shutdown
has a five-second bound; ambiguous join
retains storage until Proc exit rather than freeing live memory. Drop emits no
ordinary console write, which could park during SAK. Pipe bytes are coalesced
wake hints; durable caller state and stop/status atomics carry meaning. Reads
drain bounded 64-byte batches; EAGAIN on a write means a wake already exists.

The API deliberately differs from PollWorker: the service owner runs protocol
work itself and never borrows rendering state. Native tests cover progress while
the UI waits, fault notice, joined/idempotent stop, partial-pipe FD rollback and
16,384 wake hints. The explicit `poll-worker-test` feature also supplies service
constructor/publication/loop fault hooks for opt-in probe images. Default builds
contain no armed fault controls. Media failure tests now assert executor-driven
Proc exit and registry repost, not PollWorker's old UI error seam.

## Purpose

The runtime every *authored* Thylacine program stands on. The native half of
the split in ARCHITECTURE.md section 3.5 — code written within Thylacine links
this and calls the kernel directly; code ported from elsewhere goes through
[[moc-pouch-seam]] instead. The shell, the editor, the compositor, the
identity daemon, the driver supervisor and all sixty coreutils are consumers.

**What this dossier covers, precisely.** The crate is 29 files. One of them —
`lib.rs`, the raw `t_*` SVC wrappers and the mirrored constants — is the Rust
copy of the syscall ABI and is described by [[sub-kernel-syscall-abi]], which
owns it. The subject here is the other 28: the typed layer *above* the
wrappers. So the question this dossier answers is not "what can a Thylacine
program ask the kernel to do" but **"what does the library add, and where does
what it adds disagree with what it says it adds"**.

## Contract

**Imperium/Haul ABI mirrors (2026-09-17).** The native wrappers add console
episode operations at 110, propagating grant at 111, and POST_SERVICE bit 13,
while preserving DMA_SEGMENTS=112. The cap helper exposes the grant flag, and
the notes vocabulary includes session hangup. Haul uses existing WALK_CREATE,
SRV_ACCEPT and SRV_PEER wrappers; it grants itself no authority in userspace.

**The `term` note (2026-10-13).** `T_NOTE_BIT_TERM` is 7 and
`T_NOTE_MASK_SUPPORTED` 0xff, mirroring the kernel's `NOTE_BIT_TERM` and
`NOTE_MASK_SUPPORTED` ([[sub-kernel-notes]]); `notes::NoteClass::Term` is the
eighth class in `NoteClass::ALL`. The runtime does not mask it at startup (it
masks only `pipe`), so a native program with no handler and no notes reader
dies of a `term` by the kernel's default, as of an `interrupt`.

**The `usr1` and `usr2` notes (2026-11-02).** `T_NOTE_BIT_USR1` is 8, `T_NOTE_BIT_USR2`
is 9 and `T_NOTE_MASK_SUPPORTED` 0x3ff then; `NoteClass::ALL` had ten classes. Bit positions
are `u8` here, and every mask built from one shifts a `u64`, so nothing narrows them.

**The `threadint` note (2026-12-25, operator vote 227).** `T_NOTE_BIT_THREADINT` is 10,
`T_NOTE_MASK_SUPPORTED` 0x7ff, and `NoteClass::ThreadInt` the eleventh class in
`NoteClass::ALL`. A program posts it to one of its own threads to end that thread's wait; it
is ignored where no handler takes it, and never comes from the note fd.

**`PollNote`, one note that ends a poll (2026-12-25).** A program that opens its note queue is
ended by `kill` alone. `PollNote::catch` leaves it an ordinary program: the first row it writes
makes the kernel's table govern, the handler (`SYS_NOTIFY`) does nothing and is entered for the one
caught row only, and the note's class is masked on this thread but for the time inside
`PollSet::poll_or_note`, which is `SYS_NOTE_WAIT`'s poll form. So a note that comes while the program
works ends its next poll that finds no fd ready, and no other call is interrupted by it. A ready fd is
answered first: beside an fd that always polls ready the note is never seen. The mask holds the whole
class: with `tty:winch` a hangup, a stop and a quit wait for the next poll too, which is why it is
dropped before a wait for a child. A stop that is posted just as a poll puts its mask in can wait
until that poll ends. `let_in` runs one call with the thread's own mask, for a call that the class
has to reach: a read of the terminal from the background, which a thread that masks the class is
refused and never stopped for. The drop gives the note its default action back and the thread its mask.
`tile-follow.exp` is the witness, with a program of its own for the contract.

**`notes::send` reports the kernel's reason (2026-10-14).** `SYS_POSTNOTE`
answers errnos ([[dec-2026-10-14-postnote-errnos]]), and `send` maps them
through `Error::from_syscall_return` instead of flattening every failure to
`InvalidArgument`: `NoSuchProcess` (a new variant, `T_E_SRCH` = 3),
`PermissionDenied` (not the caller's child), `WouldBlock` (a full queue),
`InvalidArgument` (a name no program may post). It still refuses a `snare:`
name before the kernel sees it: the kernel ENDS a caller that self-posts a
fault snare ([[dec-2026-10-14-self-death-snare]]), and `send` returns.

**File times (2026-10-22).** `fs::FileTimes` is std's, plus the file server's
clock: each time is kept, set to a `SystemTime`, or set to the server's now
(`set_accessed_now` / `set_modified_now`). The third is a different permission,
not a convenience: SYS_WSTAT admits write permission only for both times to the
server's now, POSIX's null-times touch, and any explicit time, `SystemTime::now()`
included, needs the owner ([[dec-2026-10-22-wstat-times]]). `File::set_times`
and `set_modified` act on any open file, whatever its rights; `fs::set_times`
opens the path `T_OPATH` as `fs::chmod` does, so a directory or a file the
caller cannot write takes it too, and a `FileTimes` that changes nothing returns
without looking the path up, as two `UTIME_OMIT` do. `File::chmod` and
`File::chown` (std's `fchown` shape, `None` keeping a side) are the descriptor
forms of the same call. The raw `t_wstat_times` passes the two-record pointer in
x6; `t_wstat` sets no x6 and so can carry only the now bits. Times read back are
whole seconds (`Metadata::accessed` / `modified`): `t_stat` has no nanoseconds.


A native binary does three things and gets a runtime:

1. depends on the crate, which supplies `_start` (kept alive across the rlib
   boundary by the linker script's `ENTRY`);
2. defines `#[no_mangle] pub extern "C" fn rs_main() -> i64`;
3. declares a `#[global_allocator]` — conventionally `alloc::ThylaAlloc`.

The third is not optional even for a program that never allocates: the symbol
must resolve at link time. It is also deliberately *not* declared by the crate,
because Rust permits exactly one per binary and the identity daemon already
brings its own static-BSS allocator; declaring one here would break that link.

`_start` calls a small Rust shim that stashes `(argc, argv)` for `env::args()`,
walks the auxv once, then calls `rs_main` and tail-calls the exit syscall with
its return value. A panic says one line and exits with status 1 (`last_words.rs`):
`NAME: panicked at FILE:LINE`, and the text where that is fixed in the source. A message
made of values is left out, for it can hold what the program was given, and some are
given passphrases. Where the heap has refused something the line ends in
`; the heap last refused N KiB` (`alloc::refused`): every allocation that fails panics at the
same line of the `alloc` crate, and the size tells which it was. In whole KiB, so no
passphrase's length is told. The line goes to fd 2 where that is a terminal. A program started
without standard files has something else there, a connection or a file of its own, and
says it on the kernel's console. A program that called `last_words::withhold` says nothing:
a trusted episode holds whoever writes to the console until it ends, and the death of the seat's
service or of the compositor is what ends it. [[sub-lictor]] and [[sub-tapestryd]] call it first
thing (S29-542; from December 25 to 26 a panic of theirs in an episode would have kept the
display dead for up to about 90 s).

`Command` keeps `Stdio::Null` after a spawn, so each child of one command gets it; `Piped` and
`File` are used up by the first, and the next inherits.

- **`utf8::{last_letter, letters}`** (2026-12-30) -- for whoever edits a line of typed bytes:
  how many bytes an erase takes, and how many letters there are to show. A letter that is not
  whole yet goes as one, and what is no UTF-8 goes a byte at a time, the same as the kernel's
  `cons_last_letter` ([[sub-kernel-cons]]). [[sub-corvus]]'s key prompt and [[sub-ptyfs]] use
  them. A width on the screen is not their business: a sign two columns wide counts as one.

## Mechanism

### The prologue does one auxv walk and services four tags

Before `rs_main` runs, the shim walks past argv and envp to the auxv and reads
it once, servicing the tags the runtime cares about:

- the vDSO clock page (a Thylacine-private tag, deliberately outside the
  System V range so a ported libc ignores it) — validated for magic, version
  and a non-zero frequency, then cached in a static;
- the standard hardware-capability word, which is republished into
  `compiler_builtins`' `__aarch64_have_lse_atomics` byte when the CPU reports
  FEAT_LSE;
- the base and the size of the initial thread's stack, for `stack_base()` and `stack_size()`.

The second one is the userspace twin of the kernel's boot-time atomics
patcher: same question (does this core have LSE?), same answer source (the ID
registers, via the kernel), different mechanism (a byte the outline helpers
branch on, rather than rewritten instructions). It is per-binary rather than
shared because the symbol has hidden visibility, so there is no cross-binary
copy to race. The runtime exposes both `hwcap()` and `have_lse_atomics()`
specifically so a prover can assert they agree — a disagreement means either a
broken auxv walk or a false positive that would fault on an ARMv8.0 core.

Everything here lands in statics, because it runs before the allocator exists.

### Ownership is RAII, and the constructor is the gate

`Handle` owns one slot in the calling process's handle table and closes it on
`Drop`. Every resource-bearing type in the crate composes one: `File`,
`Notes`, `Mmio`, `Irq`, `Dma`, `Child`'s pipe ends.

The discipline that makes this more than convenience is that `Handle`'s
constructor is crate-private. External code cannot mint one from an arbitrary
integer, so the only way to hold a handle is to call a typed constructor that
went through a kernel call — which is where rights are set. `Handle` is
deliberately not `Clone`, because the kernel has no duplicate-with-same-rights
operation and a `Clone` impl would imply one.

There is exactly one public escape hatch, `File::from_raw_fd`, and it is
`unsafe` — the seal is the keyword rather than the privacy.

### One error type, decoded in one place

Every fallible operation returns the crate's `Result`, and every syscall return
is decoded by a single function rather than at each call site. Three behaviours
in it are worth naming, because each is a decision rather than a default:

- **A bare `-1` decodes to an I/O error, not a permission error.** The errno
  registry keeps its permission code at 1, so `-T_E_PERM` and the generic
  failure sentinel are the same bit pattern. Reading `-1` as "not permitted"
  mislabelled every flat-error failure — a missing file, a bad descriptor — as
  a permission problem, so it maps to the generic I/O error instead, matching
  the ported side's choice.
- **An unrecognised errno survives as itself.** The catch-all variant carries
  the integer, and its `Display` prints it. This is what makes the registry
  drift in this crate a degradation rather than a silent mislabelling: an
  errno the crate has not enumerated arrives as an unknown-with-its-number,
  never as the wrong known variant.
- **An absurd negative saturates instead of wrapping.** A return below the
  32-bit range would wrap-cast onto a real errno value; it saturates to the
  maximum so the kernel bug surfaces as a visibly impossible error.

### The heap grows, and gives memory back

The global allocator is thyla-heap's ([[sub-thyla-heap]]): dlmalloc for blocks
under 256 KiB aligned to less than that, carved from lazy reservations it opens
as it grows, and a lazy reservation of its own for any larger or more aligned
block, detached when the block is freed.
It has no fixed size and no initialization step. The heap is a constant static,
nothing is reserved before the first allocation, and a reservation costs
address space only until it is touched, so a program that allocates a few
kilobytes has a few kilobytes resident. Memory goes back two ways: dlmalloc's
trim decommits the free tail of its top segment once that tail passes 2 MiB,
and releases a reservation it has emptied; a large block's pages leave with its
detach.

This module supplies the four kernel calls the policy is built from —
`SYS_BURROW_RESERVE` at read-write, `SYS_BURROW_COMMIT`, `SYS_BURROW_DECOMMIT` and the range form of
`SYS_BURROW_DETACH` — and exposes the heap's `footprint()`, `unused()`, `trim()`,
`reservations()`, `lay_ballast()`, `ballast()`, `ballast_used()`, `ballast_lacks()`, `fill_ballast()`, `more_ballast()`, `size_ballast()`, `spare_vec()`, a list for what the program can do without, which is never
had from the ballast, and `at_hand_vec()`, one of what the heap has free already (both unsafe: the program's global allocator has to be `ThylaAlloc`). Since 2026-12-26 the heap commits what it hands out, so at a
limit an allocation is refused and no store to it is. dlmalloc runs under a spinlock, so peer threads' small
allocations serialize; a large block's reserve and detach run outside it, taking
the lock only to count the block.

### Memory that no allocation asks for

A program at its limit can still end by a touch: its stack goes deeper, or a page of its own code runs for
the first time. `memory` has that memory before it is needed (2026-12-26, S29-518). `commit_stack(below)` commits
the pages from the stack pointer down, not past the stack's end, and is false on any stack but the initial
thread's. `commit_data()` commits `.data` and `.bss` (`data_len()` bytes), which the kernel gives page by page as well. `read_image()` has each page of `.text` and `.rodata` read once: a file's mapping cannot be committed, but a page
that a running program maps is not taken back. The pages are the system cache's; the account pays for the page tables, and for the pages of a file that the cache does not keep. The kernel does the reading, by a futex wait that is over at once: a page that is refused
is `EFAULT` there and false here, where the program's own touch would end it. The bounds are symbols that `usr/scripts/aarch64-userspace.ld` provides
to a program that asks for them. `have_own(stack, beside)` does all three, if the account has room for the first two and for `beside` bytes more, and is false
when a part is refused or `beside` is not free after it; `room()` is that figure, of `CLASS_ALLOC`, and 0 when the account cannot be asked. Halcyon's session calls it ([[sub-halcyond]]), and so does the
host of each terminal ([[sub-kaua-term]]). A `service_worker` has its whole stack, 128 KiB,
committed when it is made, or is not made.

### The kernel resolves; userspace only splits

The largest change since this dossier was written, and it is a principle
rather than a fix. The crate used to join a relative path onto the working
directory and **lexically clean** it — popping `..` without proving the popped
component existed, dropping `.` and trailing separators — so the kernel's
resolver never saw the components its gates exist to judge.

Six consequences were measured on the pre-fix library, not reasoned about:
removing `f/` deleted the very file the slash asserts is a directory; removing
`nope/../x` removed `x` through a directory that does not exist; `/a/f/.`
acted on `f`; renaming `d/.` renamed the directory itself; opening `/a/../f`
failed as an invalid argument; opening `f/` opened `f`.

The fix deleted the cleaning entirely. **Nothing in the crate pops a `..` or
drops a dot any more** — verified, not taken on trust. Two shapes replace it:

- **A plain open hands the whole path to the kernel in one call.** The
  working-directory join, dot resolution under containment, the trailing-slash
  and not-a-directory gates, per-component search permission and the real
  errno are all kernel-side. This also retired an N-syscall per-component walk
  in favour of one resolution.
- **The create and mutation paths need a `(parent, leaf)` pair**, so the path
  is split **lexically at the last component only** — no cleaning — and the
  parent prefix goes back through the same resolver. That is what gives
  Linux's parent-walk-first ordering: removing `f/..` reports not-a-directory
  from walking `f`, rather than is-a-directory from the dot row.

**The same defect existed at three layers independently** — the kernel's join,
the ported libc's splitter, and this — each getting it wrong differently. That
is the argument for the principle: when N layers each normalize, they each
normalize wrong, and the fix is not to fix N implementations but to have one.

### A kernel-rendered file is read with one read

devctl renders a `/ctl` leaf, and devproc most `/proc/<pid>` text files
(status, sched, maps, cmdline, exe, cwd, imperium, account), WHOLE on every
`read` and copies out from the caller's offset; nothing ties a second read to
the first rendering. A reader that loops to end-of-file therefore mixes
renderings whenever the file grew in between -- and it grows whenever a number
in it gains a digit, which a running Proc's `CPU_NS` can do at any scheduler
tick. `io::slurp` reads 8 KiB at a time, so it returns the first rendering
followed by the tail of the second; `Read::read_to_end`, a ported program's
stdio and Go's `os.ReadFile` read 1 KiB or less at a time, so their seams fall
inside the table. `cat /ctl/procs` has been seen to end in such a fragment
line, and `ps`, reading the same way, met a line it could not parse and fell
back to its verbatim output (2026-11-11).

`io::read_rendered` reads such a file with ONE read into a `RENDERED_MAX`
buffer, twice `KERNEL_RENDER_MAX` (4096, devctl's `DEVCTL_READ_BUF`; devproc's
`DEVPROC_READ_BUF` is 2048), and refuses a read that fills it (`OutOfRange`).
Halcyon's `ctl_field` calls it. `procs::read_status` (under `ps`, prowl,
srvfull-probe, Halcyon's loaded-systems list and diorama's parent walk),
prowl's `read_ctl_file`, diorama's `read_native`, joey's status readers and the
probes that parse such text (capacity-probe, cpubench, exec-probe, lsp-probe,
u-job-test) do the same thing with one `read` into a buffer of their own, sized
to the kernel's and without the refusal. A buffer only as large as the kernel's
cannot tell a whole text from a cut one by its length, so `procs::field` and
diorama's `parse_kv_dec` read only lines that end in a newline: a status cut
at `ppid:    4` names no parent (host test `a_cut_last_line_is_no_field`).
`read_rendered`'s host tests feed
it a reader whose second read answers from a longer rendering (`read_rendered`
returns the first, and `slurp` beside it returns the splice), a rendering of
exactly `KERNEL_RENDER_MAX` bytes (returned whole), and a reader that fills
any buffer (refused).

Two `/proc/<pid>` files are NOT of this kind and must be read to end-of-file:
`ns` and `environ` are served in windows. Each read returns the bytes from the
caller's offset on -- at most 2048 of `ns`, ending at a line end, and at most
8192 of `environ` -- so one read is one window. `ns`, `ls`'s mount realms and
Halcyon's `root_source` read `ns` to the end (`io::slurp`, `slurp_capped`), and
a listing without its `binds:` line was cut; `env` and joey's
spawn-environment witness read `environ` to the end. The host test
`a_windowed_file_needs_the_loop` shows `read_rendered` returning only the
first window of such a file.

A read longer than the kernel's 4 KiB stack scratch (`SYS_RW_STACK`) goes
through a transient bounce buffer charged to the caller, or past its budget to the
user pool, and when neither has room the kernel shortens the read to 4 KiB instead
of failing it (`sys_read_staged`; a conversation's read is refused). 4 KiB still holds any whole rendering today's
buffers produce. A render buffer grown past 4 KiB would break that: a
shortened read would return a cut rendering that does not fill the 8 KiB
buffer, so the refusal would not see it.

The refusal never fires against today's kernel, and it is not a completeness
check: when a table outgrows the kernel's own buffer the kernel drops whole
rows and the read still looks complete (srvfull-probe checks the margin
instead). A generic reader -- `cat`, a ported program's stdio -- still loops
and can still show a spliced tail. Whether the kernel should hand a
read-to-EOF reader one rendering (a length latched at the first read, or a
per-open snapshot) is an open design question, not settled here.

### The process set is read from `/proc` (`procs`)

A program that reasons over EVERY Proc -- a listing, a monitor, "is there a
Proc named X" -- does not read `/ctl/procs`: that table holds only the rows
that fit one page, and it ends with a cut line when some
did not. `procs::pids` lists `/proc`, whose directory is whole at any number of
Procs (ascending pids), and `procs::read_status` takes one
`/proc/<pid>/status` with one read into a `STATUS_MAX` (2048, devproc's
`DEVPROC_READ_BUF`) buffer. `Row::parse` turns that text into the nine fields
`/ctl/procs` prints (`None` when a field is missing or is not a number, `-`
for a withheld `cpu_ns`), `row` and `list` compose the two. `ps`, prowl,
srvfull-probe and Halcyon's loaded-systems list read rows; diorama reads the
status itself for a parent pid.

A row is one instant of its Proc. The set is not: a Proc that ends between the
listing and its status read is skipped (`read_status` answers `None` when the
open finds no such pid, and also when a read fails with an I/O error and a
second open finds none; a read that is denied is an error), and one born after
the listing passed its pid is seen by the next call.
Pids are never reused, so no row is another Proc's. A status that is read but
does not parse is an error (`Io`), never an absence. `field` matches a key at
the start of a line only, so `pid` does not find `ppid`, and reads only lines
that end in a newline.

`list` costs the square of the set on today's kernel: one open and one read
per Proc, and the kernel walks its Proc table under the table lock for each
(the open's pid lookup, the read's walk), where one read of `/ctl/procs` was
one walk. That belongs to the Proc table's locking (#62), not to this module.

### The 9P serving codec (`ninep`)

`ninep` is the `no_std`/`no_alloc` 9P2000.L wire codec for a native program that
*serves* 9P — the T-message parsers and R-message builders a `/srv` publisher
dispatches (corvus is the canonical consumer; it retired its own private `p9`
module onto this). It operates entirely on caller-supplied buffers: no I/O, no
session state, no fid table, no tag allocation — those live in the server above
it. Only the server side landed; the client side (T-builders + R-parsers) is a
mechanical mirror deferred until a native program needs to make *outgoing* 9P
calls.

Its `E_*` errnos are what a server answers in `Rlerror`. `E_STALE` is the one to use when
a client must tell a dead handle from a lost link, since the kernel reads `E_BADF` as `EIO`
(vote 66).

It speaks every message the kernel's client sends (2026-11-14, for the Mac app's server,
[[sub-mac-app-line]]), as well as the read side:
- the creating and naming half: Tlcreate, Tmkdir, Tsymlink, Tmknod, Tlink, Trename, Trenameat
  and Tunlinkat;
- Treadlink, Tsetattr, Tstatfs and Tfsync, with Tlock and Tgetlock.
Each layout is the kernel's builder's (`kernel/9p_wire.c`), field for field. A name such a
message carries is one path element, never empty and at most 255 bytes, and the parser refuses
any other. `build_rgetattr_attr` carries every Rgetattr field (times, blocks, rdev), and
`build_rgetattr` is its case with those zero. Each reply has the exact length the kernel's
strict parser takes (a host test per shape). A host test reads every message number the crate
names against the kernel's header, so neither can move alone. Mutants of the layouts each turn
a test red (aux-gate resid/ic-mut.py).

It is a crate of its own, `usr/lib/ninep`, which libthyla-rs re-exports as
`libthyla_rs::ninep`, so no caller names it differently. libthyla-rs cannot be
built for the host (its `_start` is ELF assembly), so a test inside it would run
nowhere; the codec's tests run on the host under `tools/test-rust.sh`. It
also holds the one decision both readiness-file servers make,
`ready_answer` (snapshot, arm, refusal, the reply's cut; NET-DESIGN 12.2),
so netd and ptyfs cannot drift apart and the decision is tested once.

Its codec invariants are pure wire properties: `pack_X` then `unpack_X` is the
identity; every unpack short-circuits to `Err(())` rather than over-reading a
short buffer, and every pack rather than over-writing; `build_r*` writes a
placeholder size, then the body, then back-patches the total (so a
variable-length body needs no length known up front); and `parse_twalk` bounds
the wname array twice (`nwname <= 16`, each name `<= 255`). A host test asserts
each of these, and each test was seen to fail with its invariant broken. The
distinction worth stating is what these are **not**: the 9P *session*
invariants — [[inv-i10]] tag
uniqueness, [[inv-i11]] fid stability — are **server-state** invariants the
dispatcher enforces *above* the codec, never codec invariants. The wire
constants, message-type numbers, and struct layouts are the code's (`ninep`),
pinned by the pack/unpack that reads them rather than by `#[repr(C)]`.

### Two invariants are enforced by absence rather than by checking

The hardware wrappers preserve hardware-handle non-transferability
(**[[inv-i5]]**) *by not having a method that could violate it*. There is no
transfer operation on `Mmio`, `Irq` or `Dma` — not one that checks and refuses,
one that does not exist. The types are additionally `!Send` and `!Sync` for
free, because they hold raw pointers.

The JIT surface does the same thing one level up: the capability to emit
executable code is checked once, when a code region is created, and the publish
and destroy calls check nothing — they are reachable only through a region that
the gated constructor produced.

Both are the same shape, and it is the shape worth copying: **an operation you
cannot express is stronger than one you remember to check**, because forgetting
a check is silent and forgetting to add a method is impossible. The kernel
reaches the same conclusion independently on the same JIT surface
([[sub-kernel-syscall-dispatch]]), which is some evidence it is the right one.

### The MMIO accessor is one base-only instruction, and that is a hypervisor requirement

`Mmio::read_u32`/`write_u32` do **not** use `read_volatile`/`write_volatile`;
they funnel through module-level `mmio_read32`/`mmio_write32` primitives — a
single `ldr`/`str` via inline asm, with the register offset folded into the
address in Rust so the emitted instruction is base-register-only (`[xN]`, no
displacement). Two things ride on that shape. The default memory-clobbering asm
options are strictly stronger than `volatile`, so the compiler cannot coalesce or
reorder the access. And a base-only load/store sets `ESR_EL1.ISV=1` (Instruction
Syndrome Valid) on an MMIO abort, which is what lets a hypervisor (HVF on Apple
silicon) decode the emulated access.

A plain `read_volatile` is functionally correct but lets LLVM choose the
addressing mode; once the `#[inline(always)]` driver helpers fold into a
register-dense caller, LLVM emits a writeback form (`str w, [x, #imm]!`) —
`ISV=0`, which trips HVF's `assert(isv)` and kills the guest. (An unscaled
`stur`/`ldur` has no writeback and does carry a syndrome: measured under HVF,
2026-11-10.) This was #890, and its signature was that *kernel* virtio worked under
HVF while *userspace* tripped: the kernel's out-of-line accessors stayed base-only
(ISV=1) by construction, the inlined userspace ones did not. The primitives ship
for all four widths (`mmio_read8`/`16`/`32`/`64` plus the writes) and are the
single ISV-safe MMIO accessor in the tree — every native virtio driver's local
register helper delegates to them (PORTABILITY.md §8). The kernel-installed PTE
carries the Device (nGnRnE) attribute so the hardware also does not reorder; all
three layers are needed and none is redundant.

## Data structures

None crossing a boundary; every ABI record belongs to
[[sub-kernel-syscall-abi]]. The crate's own types:

- **`Handle`** — a slot index plus a rights word. The rights word is the
  problem described in Caveats.
- **`Rights`** — a bitflag newtype over the kernel's right bits, hand-rolled
  to stay dependency-free. It carries its own copy of the all-rights literal,
  which is one more unpinned copy of a bound the kernel also states as a
  literal.
- **`Error`** — a flat enum of errno-mapped variants (measured from `as_errno`,
  2026-12-25: 33 of the registry's 48 values, `DirectoryNotEmpty`'s 39 among
  them since the kernel names it, vote 223), a catch-all
  carrying an integer, and two library-only variants for a read that ended
  early and a write that stopped making progress. No allocation: variants are
  unit or carry one integer, and `Display` uses static strings.
- **`Dialing`** (`net.rs`) — a TCP dial in flight. `TcpStream::dial` writes
  `connect` and returns it. `wait(timeout)` polls the `ready` sibling, opened
  lazily, and returns true once the handshake has settled: POLLOUT on
  ESTABLISHED, or POLLHUP when a RST closed the socket. `finish` opens `data`
  and returns the verdict; netd holds that open until the dial settles.
  `connect` = `dial` + `finish`. `connect_timeout` = `dial` + `wait` +
  `finish`, so a refusal comes back as `ConnectionRefused` at once. It used to
  return `TimedOut`: the old code tested only writability, and a RST sets
  HUP, not POLLOUT, which also made `dial` and `con` print "unreachable" for a
  refused port.
  - `wait` also returns true on POLLERR (a #293 drop sets the slot's `err`).
  - It also returns true on the kernel poll bridge's always-ready fallback when
    it cannot allocate the probe (`dev9p_poll.c`). There `finish` still blocks,
    until netd settles the dial.
- **`TcpStream::try_write` / `UdpSocket::try_send`** (`net.rs`) — a write that takes
  what the network has room for now (`P9_DATA_NOWAIT`) and says `WouldBlock` otherwise;
  poll `ready_fd()` for POLLOUT in between. `write` and `send` wait for room, so a
  program that has to go on reading meanwhile (`udp_pump`, [[sub-coreutils-lib]]) uses
  these.
- **`Stdio` / `PreparedStdio`** — the spawn plumbing. The prepared form splits
  what the parent must hold *through* the syscall from what it keeps *after*,
  which is the distinction that gets end-of-file semantics right.
- **`Command::current_dir`** (2026-10-06) — the child is born in `dir`. The
  record carries the `T_SPAWN_EXT_CWD` tail (`TSpawnExtCwd`, sent in one
  `#[repr(C)]` record with the base so the tail sits at +104, the pointer the
  whole record's). The kernel resolves `dir` in the spawner as chdir would, so a
  bad `dir` fails `spawn` with chdir's error and the caller's cwd never moves; a
  relative program name is looked up from `dir`
  ([[sub-kernel-syscall-dispatch]]).
- **`Command::env`, `env_remove`, `env_clear`** (2026-10-28,
  [[dec-2026-10-28-spawn-env]]) -- the child's environment. With none of the
  three, the record carries no tail and the child gets the kernel's copy of the
  caller's `/env`. Any of them makes `spawn` send the `T_SPAWN_EXT_ENV` tail
  (`TSpawnExtEnv`, at +104, or at +120 after a cwd tail, each pairing one
  `#[repr(C)]` record). Its block is the caller's live `/env`, listed and read
  variable by variable from `/env` itself, so it needs no `/proc` in the
  caller's namespace. Each value is taken in one read into a 4096-byte buffer
  (the kernel's value bound), under one hold of the group's lock, so a writer
  replacing it cannot hand the child half of each (`env::var` reads once for
  the same reason). A variable unset between the listing and its read, or
  removed after its open (a bare `Io`), is skipped; any other failure fails
  `spawn`, with the calls applied in order --
  or only the calls after `env_clear` -- and it becomes the child's whole
  environment. The caller's own `/env` never changes. A key that is empty or
  holds `=` or a NUL, or a value holding a NUL, fails `spawn` with
  `InvalidArgument` before the syscall; a key `/env` would refuse fails it in
  the kernel. A caller variable the flat form cannot carry (a name holding `=`,
  a value holding a NUL) does not reach a child given the tail.
- **`Command::debug_held`** (2026-09-29) — spawns the child held
  ([[sub-kernel-birth-hold]]). `spawn` returns once the child has loaded its
  image and parked before its first instruction, and the child runs only when a
  debugger attached to it releases it, or stops and then starts it. If the
  spawner exits first, the child is killed. The call blocks while the child
  loads, so a thread that serves its own child's image must not spawn it held:
  the two would wait on each other until the spawner is killed. The builder sets
  `T_SPAWN_DEBUG_HELD` in `TSpawnArgs.debug_flags`, a record the build now checks
  against the kernel's layout ([[sub-kernel-syscall-abi]]).
- **`Metadata`** (`fs/metadata.rs`) — the crate's mirror of `t_stat`
  ([[abi-t-stat]]), size-asserted at 88 bytes and nothing more. `dev()`
  returns the whole 64-bit device number, which with `qid_path()` names a
  file across datasets. `accessed()` and `modified()` are the two times as a
  `SystemTime`, whole seconds, in std's always-`Ok` `Result`.
- **`CodeRegion`** — the two aliases of one dual-mapped region. Its mirrored
  record is the only one in the crate pinned with per-field offset assertions
  rather than a size assertion alone.
- **`SealedRegion`** (B-2b, 2026-10-07) — one sealed code region: the bytes
  the kernel copied in, mapped once, execute-only, at a random address
  (`SYS_JIT_CREATE_SEALED`). It holds only the alias's base and length;
  there is no writer pointer to hold. `new` hands the kernel a slice of
  instruction words as their in-memory bytes, which is the instruction stream
  only on a little-endian target, and a const assertion says so. `destroy`
  reports the kernel's answer; `Drop` makes the same call and discards it.

- `Command::account(handle)` -- the memory account the child is born under, a handle from
  `t_account_child`, sent as the `T_SPAWN_EXT_ACCOUNT` tail. `spawn` packs every tail with one
  `SpawnRecord`, in bit order. Without the call, the child is on the caller's account.
- `Command::root(dir)`, `Command::confined_root(dir)` and `Command::no_root()` -- the child's root, an open directory of the
  caller's, the same with the child confined, or none (confined as well), sent as the `T_SPAWN_EXT_ROOT` tail; the last call counts. Not with `current_dir`. Without a root
  the child finds nothing by path, turns no file into code, starts no child and no session with
  a file server, cannot use `SYS_PUTS` or control a terminal, and is killed when its parent ends.
  Its standard files are the parent's where nothing else is said (`Stdio::Inherit`).
- `Command::job(group, terminal)` and `Child::group()` -- the child's process group before it
  runs, 0 for a new one, sent as the `T_SPAWN_EXT_JOB` tail. A new group takes `terminal`; a
  group that is joined leaves the terminal alone. When a group to join has nobody left in it,
  `spawn` asks a second time, for a new group, and `Child::group` says which one it was.
  `T_SPAWN_JOB_MINT_IF_GONE` would do that in one call, but the kernel does not say which
  happened, and `getpgid` afterwards may read a group the child has moved itself to. A program
  that may not be run gives the same `Error::PermissionDenied` as such a group, and then both
  calls give it.
- `Command::page_budget(pages)` and `Command::thread_budget(n)` -- the record's `page_budget`
  and the `T_SPAWN_EXT_THREADS` tail; 0 is the caller's own. A page budget over the caller's
  comes back as the kernel's -1, `Error::Io`.
- `mycelium::{channel, Channel, Memory, Accept, Claimed}` (vote 8's library names for a hypha
  and a waterhole) -- owned ends and memory files over
  SYS_HYPHA, SYS_WATERHOLE, SYS_OFFER and SYS_CLAIM ([[sub-kernel-mycelium]]). `send` is a
  whole message and refuses an empty one, which would read as the end; `receive` answers 0
  at the end and refuses an empty buffer for the same reason. `send_with` and `receive_with`
  do offer, message and claim: the offer's number is 8 bytes, little-endian, in front of the
  message, and a side that fails drops the offer, since nobody else knows its number. Whether an
  end's calls wait (`t_set_nonblock`) is the handle's own, so a `Channel` that came from a claim
  or a spawn waits, whatever its sender had set. `claim` allocates its result before the call, so that a claim that succeeded
  cannot lose its handles, and builds each file from the kind the kernel wrote back.
  `share` is `t_dup` with fewer rights. `Memory` reads and writes at an offset; it has no
  mapping, because a slice over memory that another process can write is not a `&[u8]`.
  `t_account_child` and `t_account_set_limits` are the two control calls, and `t_account_query_of`
  reads an account through its handle ([[abi-memory-account]]).

## Concurrency

The crate has no locks of its own. Three concurrency facts matter:

- **The allocator's init spin terminates for a reason worth stating.** A loser
  of the init race spins in userspace with no syscall. If the winner fails and
  exits, the spinner is not sleeping and would never notice — except that the
  exit cascades a group termination, and the resulting inter-processor
  interrupt lands the spinner in the kernel, where the die-check on the
  interrupt return tail terminates it. So the spin's liveness rests on the
  death check being present on *both* return tails, which it is; note delivery
  is the one that is present on only one ([[seam-el0-irq-tail-no-notes]]).
- **A panic in any thread kills the whole process, and this is checked.** The
  panic handler calls the per-thread exit syscall, not the group exit. That
  used to be a hazard — the same shape as the ported side's abort override —
  and is not one now: the kernel's per-thread exit counts live peers and
  cascades a group termination when it finds any. The thread module states this
  and names the panic handler as the case that depends on it. It is true; the
  kernel does count and cascade.
- **The device wrappers are single-thread by construction.** Raw pointer
  fields make them neither `Send` nor `Sync` without anyone writing a bound.

## Invariants enforced

**None.** The crate is client code over a frozen ABI; the kernel validates
every argument, and a buggy program corrupts only its own state. What the crate
does is *compose* with several invariants, in one of two ways:

**[[inv-i5]]** and **I-42** — composed by absence, as described in Mechanism.
The library cannot express the violating operation.

**[[inv-i32]]** — the heap's reservations cost nothing, and its pages are charged
to the program's page budget as the heap commits them, before it hands them out, and
uncharged as it decommits or detaches them: a native program's footprint
follows what it holds, in both directions.

**I-2** and **I-6** (capability and rights monotonic reduction — neither has a
note yet) — composed by the crate-private handle constructor: rights are fixed
where a kernel call sets them and there is no public path to a handle that
skipped one. The spawn builder likewise defaults its capability mask to the
caller's own set and lets the kernel intersect.

**[[inv-i12]]** — the JIT wrapper's whole reason for existing is that no page
is ever both writable and executable; it hands out two pointers to one region
instead. The publish call between writing and calling is not an optimization:
without the cache maintenance the processor may fetch what the instruction
cache held before, which for a fresh region is a trap instruction and for a
reused one is the previous function.

## Error paths

Uniform: every module returns the crate `Result`, and every syscall return goes
through the one decoder. Two exceptions, one deliberate and one worth watching.

The deliberate one: the JIT module defines its own small error enum with
domain-specific names, and its own copies of four errno constants (`EAGAIN`
joined at B-2b, as `TryAgain`: every code alias goes at a random address, and
none is drawn while the kernel's random source is unseeded), rather than
reporting through the crate error type. Its catch-all preserves the raw value
the same way, so nothing is lost — but the error module's claim to be the type
"every libthyla-rs module reports through" has an exception that does not know
it is one.

The Loom ring's `register_handles` / `register_buffers` used to be a third
exception, answering `InvalidArgument` for every failure; since 2026-10-07
`SYS_LOOM_REGISTER` returns a negative errno and both go through the decoder,
so a failed write-behind flush arrives as its own kind (`Io`, `Other(28)` for
ENOSPC, `Other(4)` for a retryable EINTR) and an unopened fd as `BadHandle`.

The one to watch: the formatting macros — the crate's `print!` family — swallow
write errors by design, so a program whose output is optional does not fail
spuriously. A program that must know whether its output landed has to use the
write methods directly. This is documented at the macros and is easy to miss at
a call site, since the macro looks exactly like the one it is modelled on.
`io::out` is the byte-slice case of the same family: it is for what a program
says beside its work, and what a program exists to print goes through
`OutSink` (below). The coreutils call neither.

Since H-4d-1 the family also writes each statement in a **single** write:
`write_fmt` formats the whole line — and `println!`/`eprintln!` its trailing
newline — into one buffer before the one `SYS_PUTS`, rather than one syscall per
format fragment. This is not a performance tidy: the console's writer role is
claimed PER WRITE, so the fragment-per-syscall form let a concurrent console
writer interleave mid-line (the torn-line the session gate's rc leg first hit).

**`OutSink` is a filter's stdout, and the one place its failure becomes a
status.** It writes whole lines (above), stops writing at the first failure, and records
whether that write found the reader gone (`reader_gone()`: EPIPE, which the
kernel returns for a pipe that has lost its reader). `finish(prog, status)`
turns the outcome into the exit status: a reader that went away had what it
wanted, so the status stands and nothing is printed, while any other failed write is reported as `prog: write
error` and exits 1. It also closes stdout and counts the close's answer as a write's (`Stdout::close`): a
file's server may refuse the last writes only then, and the close of an exit tells nobody. `Child::lost` is the
other end of that. `Command::spawn` lets go of the child's files once the child has them, and when the child has
ended by then the last close, with its answer, is the parent's. A streaming filter checks `failed()` after each line and
stops reading, which is what lets `yes | grep y | head -1` end.

## Performance

**The single largest read the library will issue is 8 KiB, against a kernel
transfer maximum of 128 KiB.** The default trait implementation of read-to-end
uses a 1 KiB stack buffer; the buffering reader defaults to 8 KiB; the copy
helpers use 8 KiB. No `File` override raises any of them.

That is worth stating plainly because the kernel-side bound was raised *from*
4 KiB *to* 128 KiB as a measured throughput fix, on the finding that a
compiler build's reads were overwhelmingly one 4 KiB chunk against a much
larger negotiated message size. The native side of that lift is unclaimed: a
native program reading a megabyte through read-to-end issues about a thousand
syscalls where eight would do. The 1 KiB figure is a stack-frame choice rather
than a considered transfer size, and nothing in the crate connects it to the
kernel bound.

The one place the crate does take the fast path is time: the clock readers go
through the vDSO page when the auxv delivered one, computing the same split
form the kernel uses so the value is identical to the syscall's at the same
instant, and falling back to the syscall when the page is absent.

For device deadlines `time::ordered_monotonic_ns` keeps ISB immediately
before the counter read in one assembly block. Ordinary clock reads
omit that barrier by default. Private board builds enable
`ordered-counter` to cover every read in the crate, including those
used by sleep and paired timestamps. The feature changes neither the
shared page nor the fallback. It orders no DMA or device accesses.

## Prosecution

- **A new resource-bearing type composes `Handle`.** It does not hold a bare
  descriptor integer, because then closing it is a thing someone has to
  remember.
- **A new handle-minting path is crate-private and sets rights where the kernel
  call sets them.** A public constructor taking a raw descriptor must be
  `unsafe`, which is the existing escape hatch's whole justification.
- **A new hardware or code-region type adds no transfer, no `Clone`, and no
  `Send`/`Sync` impl.** The invariants above are held by those absences; adding
  any of them silently converts a structural guarantee into a missing check.
- **A new module reports through the crate error type**, or states why it does
  not — there is one exception already and it is undeclared.
- **A new syscall wrapper decodes through the single decoder**, so the bare
  sentinel and the saturation behaviour stay in one place.
- **A new bulk-I/O buffer size is chosen against the kernel transfer maximum**,
  not against the neighbouring buffer.
- **A capability is checked at mint.** Prefer gating later operations on the
  object the gated constructor produced.

## Seams

- **The spawn builder cannot set a page budget.** The ABI record carries the
  field and the builder hardcodes it to inherit. Nothing native can raise or
  lower a child's budget without hand-building the record, which is the one
  structure the typed layer exists to avoid.
- **The spawn builder has no search path.** `Command::new` hands its name to
  the kernel, which resolves it as an open does: an absolute path from the
  Territory root, a relative one against the working directory. A bare name
  therefore runs the file of that name in the caller's working directory,
  where one can be executed. The shell searches its own path list before it
  spawns, so this reaches a program that spawns another by name: it names a
  system program absolutely, as lantern names `/bin/view` and view `/bin/cat`.
  The `process.rs` header says the same, and that a child starts with a copy of
  the caller's Territory (its working directory included) and environment.
- **Small blocks freed below a live one keep their pages.** dlmalloc returns
  memory only from the top of its newest segment and from a segment it has
  wholly emptied, so a run of small blocks freed beneath one that stays live is
  reused by later allocations but not returned. That is dlmalloc's documented
  behaviour, and glibc's main arena's
  (`dec-2026-09-24-native-heap-large-blocks`). A block of 256 KiB or more is
  exempt: it is its own mapping.
- **Per-command environment and working directory are absent.** Environment is
  inherited wholesale — the ABI's reserved field is still reserved. Working
  directory is a whole-namespace operation, so a per-spawn one needs a
  different surface.

- **There is no `set_var`.** The environment is mutable — writing `/env/NAME`
  is how a program changes it — but the crate exposes only the read side, so a
  program that wants to set a variable opens the file itself. That is the
  library-side half of the shell's inability to implement `export` (#106): the
  shell links the module that documents the mechanism and finds no method for
  it.
- **The thread module is the raw surface only.** There is no closure-taking
  spawn: doing it needs stack allocation, closure marshalling and a join
  protocol, and the module argues it should wait for a consumer. None of the
  native programs is multi-threaded today, so the argument still holds.
- **Vectored and asynchronous I/O are absent** from the trait surface. The
  asynchronous path exists, but through the ring rather than through these
  traits.

## Caveats

- **`OpenOptions::append` carries `T_OAPPEND` since 2026-09-21; before that
  the constant had a definition and no user.** Append was one seek-to-end at
  open, so a write after any seek — and the second of two appenders to one
  file: `>>` from two shells, the history file — landed mid-file over existing
  bytes. Now the open carries the bit (the kernel forwards it to the 9P open;
  Stratum lands each write at the file's current end) AND keeps the seek, which
  is what makes the cursor agree. Inert on a Dev with no append notion. **Not
  atomic against a CONCURRENT appender**: Stratum's append is stat-then-write
  (a documented TOCTOU on its side), so two racing writers can still be handed
  one end. `territory::chroot` / `pivot_root` fail flat — every refusal is
  `InvalidArgument`, whatever the doc comments once promised — and a real swap
  also drops the mount entries the new root cannot reach (ARCH 9.6.10).
  `territory::mount` (and the three `bind_*` shorthands) maps the kernel's flat
  -1 the same way, and since 2026-09-25 passes a NAMED errno through:
  `NotADirectory` for Plan 9's `Emount` (ARCH 9.6.1), a source and mount
  point of different types, or a mount without `REPL` at a point that is not
  a directory. `MountFlags`' doc comments state the kernel's placements: at
  most one of `REPL` / `BEFORE` / `AFTER`, and with none the mount appends.
  Since 2026-10-19 (operator vote 6, `dec-2026-10-19-mount-errnos`) every
  refusal names its errno: the resolver's (`NotFound`, ...), `InvalidArgument`
  for flags, `BadHandle` for the source, `SymlinkLoop` for a cycle and the new
  `Error::NoSpace` (28) for a full table; `territory::unmount` maps the value
  too (`InvalidArgument` when nothing is mounted) instead of answering
  `NotFound` for every failure. A bare -1 still reads as `InvalidArgument`.
  Since 2026-12-29 one mount of a directory on itself is no `SymlinkLoop`:
  with exactly `REPL | CREATE` it makes the directory's own entry, which takes
  the creates of the union that later mounts make there (ARCH 9.5).

- **`Stdio::Null` is `/dev/null`, opened by the spawn** (2026-12-25), for reading at the
  input and for writing at the outputs, in the caller's namespace; where that has no such
  file the spawn fails as the open does. Until then it answered `NotImplemented` for want
  of a device that had long existed, and the first program written against it failed in
  its first guest run (OPEN-BUGS S29-529). `coreutil-smoke` checks both directions on the
  device. The driver supervisor still opens the device itself, in the same three lines twice.

- **A `File`'s rights word is a constant, and its accessor documents the table
  it does not implement.** The handle type's accessor is documented as "the
  rights bits the kernel granted". The file type's accessor is documented far
  more specifically and describes the kernel's actual derivation correctly —
  read-only opens yield read, create yields write, read-write yields both. Both
  of `File`'s constructors then record read-plus-write-plus-transfer
  unconditionally, and say so locally, calling the value "a hint". So a
  read-only file reports rights it does not hold, and the most precise of the
  three statements is the most precisely wrong. Nothing reads it today — the
  handle accessor has exactly one caller, the file accessor has none — so the
  wrong value is currently inert. Task #100.

- **Exhausting memory and a panic are one exit status.** A refused allocation
  panics, and its line names the allocator's source (2026-12-25; until then no
  panic said anything). A program that the kernel ends at a page it finds no
  memory for says nothing. Since 2026-12-26 the heap is refused at the allocation, so the fallible forms
  (`Vec::try_reserve` and the like) report want of memory and the program goes on; a touch that is not the
  heap's still ends it with the same status 1, and whichever program touches ends, since nothing picks a
  victim (ARCH 6.5). So a program whose status 1 is a verdict
  (`cmp`'s "differ", `grep`'s "no match") must not hold an input of unbounded
  size -- the filters stream theirs, a line of at most `LINE_MAX`
  (`coreutils::stream`, sub-coreutils-lib).

- **The rights bitflag carries its own copy of the all-rights literal.** The
  kernel states that bound as an unpinned literal too, at six validation sites
  (#36); this is a seventh copy, in another language, pinned to nothing. The
  type deliberately permits bits outside it, on the argument that the kernel
  rejects them at creation — which is true, and means the type is a vocabulary
  rather than a validator.

  `Path` is now the second type in this crate with that shape, and arrived at
  it the harder way: it *was* a resolver, its resolution was proven wrong six
  ways, and the resolution was deleted rather than corrected. What remains is
  a lexical vocabulary. Both are the right end state; only one of them was
  designed that way.

- **The path splitter is `pub(crate)` and the lossy iterator is `pub`.**
  `components()` still skips empty segments — consecutive slashes, trailing
  slashes — and still classifies `.` and `..`, which is exactly the mechanism
  behind two of the six defects the resolution rewrite measured. The callers
  that resolved with it are gone; the primitive is not, the file contains no
  reference to the rewrite that indicted it, and its rustdoc's worked example
  is `///foo//bar/` — a **trailing-slash input, shown having its slash
  dropped, as an illustration of the iterator working correctly.**

  So a caller outside the crate reaching for "does this path escape my root"
  or "normalize before comparing" finds the lossy function, finds the safe
  splitter unavailable, and finds a doc that reads as encouragement. Task #185.

  Worth contrasting with how the same lesson landed in the kernel, because the
  asymmetry is the point: there it became gates *inside* the resolver, so a new
  kernel caller inherits them. Here it became deletions in the callers, so a
  new userspace caller inherits nothing. **Removing a defect's callers does not
  disarm the primitive.**

- **The environment has two surfaces and they are not the same object** —
  worth stating plainly because both are correct and they can disagree. `/env`
  is authoritative and mutable, inherited by children through the kernel's
  clone. The startup frame's `envp` is a *snapshot* the kernel projected at
  exec, so a later `/env` write does not appear in it; it exists because every
  C runtime expects `environ` on the stack, and because a Linux guest's
  `execve` passes an environment that has nowhere else to land.

  They diverge exactly there: an `execve` from a phenotyped guest puts its
  `envp` on the new image's frame without rewriting `/env`, so the enumerator
  reports what the caller asked for while the single-variable reader reports
  what the process inherited.

  **This is documented well and is recorded as a positive.** The divergence is
  in the module header *and* repeated on the enumerator's own rustdoc, which
  says which one a Thylacine program usually wants and names the two cases
  where the frame is the right answer. A reader at the call site is warned —
  which is the standard the neighbouring `components()` fails.

## Provenance

[[chg-2026-08-03-libthyla-rs-sweep]]. [[chg-2026-09-06-libthyla-rs-currency]]
(a verified currency bump -- body already current, `updated:` field was stale).
[[chg-2026-09-06-hardware-doc-absorb]] folds the ISV-safe MMIO accessor finding
absorbed from docs/reference/89: `mmio_read32`/`write32` must be a single
base-only instruction (ISV=1) so HVF can decode the emulated access -- a plain
`read_volatile` can inline to a writeback/unscaled form (ISV=0) that trips HVF's
`assert(isv)` (#890, the kernel-worked-userspace-tripped signature).

2026-11-14 (vote M15): `Error::CrossesDevices` (18, "invalid cross-device link"), `FileTooLarge` (27),
`ReadOnlyFilesystem` (30) and `NameTooLong` (36), each with its `as_errno`, `From<i32>` and Display, so `mv` can
branch on a rename between two devices and a Mac share's refusal reads "read-only file system" instead of "kernel
error (errno 30)". `tools/check-err-rs.py` holds the three tables to each other at every build. `File::close(self)
-> Result<()>` closes with the kernel's answer instead of Drop's silence: `SYS_CLOSE` reports a dev9p write-behind
failure latched since the last write as EIO, and a copy that ignored it would report success for bytes the server
never took. `fs::create_dir_open(path, mode)` creates a directory with `mode & 0o777` (the umask applies) and keeps
the reading open `SYS_OPEN_CREATE` returns, so a caller examines the directory it made through that handle, not by a
stat of its path, which a rename in between could point at another directory (M15 round 4, F3).
`fs::create_dir_mode(path, mode)` makes the directory and takes no handle (as `remove_file`, `remove_dir` and
`rename` do since vote 216: each hands the kernel the whole path, `T_NAME_IS_PATH`), and `create_dir` is
`create_dir_mode(path, 0o755)`, unchanged for its callers. For votes M19-M21, the calls a walk by descriptor needs:
`File::open_at(name, omode)` (SYS_OPENAT relative to the handle; `T_OPATH | T_ONOFOLLOW` examines an entry without
following it), `unlink_at(name, dir)`, `rename_at(old, &to, new)`, `File::sync_all()` (SYS_FSYNC) and
`ReadDir::from_file(f)` (the listing of a directory already opened for reading).
A `ReadDir` never yields `.` or `..`, although Stratum lists both in every directory: a walk that enters them has no end.
`File::reached_by()` is the kernel's name of an open file, with every link on the way followed (SYS_FD2PATH). It is of
the moment of the opening, so a caller looks at that name again and compares before it relies on it (nora does).
`fs::install(f, tmp, path, data)` gives a file new content, whole or not at all: it writes `data` to `f`, just created
as `tmp` beside `path`, syncs, renames, and syncs again on the same handle, which follows the file. Both answers count.
A server tells a lost write once, at the first sync after it, so a caller that drops that answer renames a broken file
over a good one and hears success from the second. An error of the first three steps leaves `path` as it was. One of the
last sync does not: the new content has the name, and nobody knows what the disk has. aurora, halcyon and halcyond save
through it. It is for a file that the caller owns by its whole path: a rename looks at no mount, so under a bound name it
replaces the file underneath. nora, which saves whatever a person names, writes in place ([[sub-nora-host]]).

2026-10-22: `Error::Unsupported` (95), "operation not supported". G12 made
`SYS_WSTAT` answer `T_E_OPNOTSUPP` for a Dev with no metadata slot (every Dev
but dev9p, so `/dev/null`) and for dev9p's fidless cached open, which reached
native `chmod` and `touch` as `Other(95)`, "kernel error (errno 95)". The
Operator's Manual (File Times) quotes the new text.

2026-09-24: `Error::ConnectionRefused` (111). A refused dial used to surface as
`Other(111)`, "kernel error (errno 111)". Added `Dialing` as above (haul's slow
dial names itself while it waits).

2026-09-16: `PciDev::claim_nth` now unwinds a partial BAR mapping. A mid-loop
`t_pci_map_bar` failure detaches the BARs this call already mapped, because each
live mapping holds its own `kobj_mmio` reference, and the handle's drop alone
left them and their claims until exit. The pci-3 F1 comment had called that
unfixable ("SYS_BURROW_DETACH is confined to the burrow-attach window"); ARCH
6.5's identity rule made the detach reachable. The `t_burrow_detach` doc
comment names both detachable classes.

## Hardware interrupt contract

`hardware::Irq::wait`, and a poll of the handle, let a level line through again when
nothing is counted. The device's acknowledgement must be complete before the next of
either; waking another thread to acknowledge later is insufficient. `Irq`'s own text
says so since 2026-12-28; before, it said that a poll re-enables nothing. Queue state remains the
source of truth when notifications coalesce.

This raw interface is for non-PCI interrupts. PCI drivers use function-bound
`PciIrq` endpoints and protected BAR windows, as specified by
`docs/PCI-INTERRUPTS-DESIGN.md` and [[sub-kernel-pci-irq]].

## Protected PCI mapping windows (2026-09-17)

`PciDev::claim_nth` now queries a bounded list of kernel-approved BAR windows and
maps those fitting the existing small-BAR stride. Routing-only BARs are omitted;
a region is exposed only if one mapped window covers its entire extent. Every
record is checked before mappings begin, and a later failure detaches all earlier
windows. The old PCI_INFO layout remains unchanged. [[abi-pci-windows]] names the
new record and syscall mirrors. Kernel/driver compile checks and guest mapping
tests pass; resident driver migration is boot- and Instrument-verified on HVF.

## PCI interrupt tickets and cleanup (2026-09-17)

`hardware::PciIrq` exposes create, initial arm, replayable ticket wait, complete,
terminal disable and info. EAGAIN completion leaves the source
masked and WAIT delivers a timed retry. `PciIrq` and `Irq` are `AsFd` since 2026-12-25: a
driver polls them beside its other handles (POLLIN while WAIT would return at once, a
retry that falls due included; [[sub-kernel-irqfwd]]). One poll call at a time may have an
endpoint. POLLERR and POLLHUP never clear, so its owner drops it from the set. Drop disables the endpoint before its
handle closes. `PciDev::drop` now detaches its mapped windows; its parent handle
then closes, while an endpoint or hostmem mapping may still retain the function.
Drivers must reset before DMA buffers are destroyed. [[abi-pci-irq]].

`PciIrq::for_virtio` performs the initialization transaction: bounded reset,
create a masked MSI-X endpoint, select config/queue vectors, verify readback,
and reset/unwind before INTx fallback. `PCI_IRQ_MODE` accepts auto, intx or msix;
forced MSI-X fails instead of silently falling back. `mode()` and `vector()`
retain the kernel-reported selection, and drivers skip ISR reads in MSI-X mode.
This helper runs before DMA setup; a bare driver reset afterwards would erase the
selected vectors. `PciIrq::reset_virtio_device` is the one reset after
initialization: the same bounded reset, then the same vectors selected and read
back again, the endpoint armed throughout; the driver then starts the device as
after `for_virtio`. virtio-serial uses it to take back a transmit buffer QEMU
keeps (vote M56, [[sub-mac-line]]). Full fallback fault-injection and the
cross-controller matrix remain required.

## Terminal interaction capacity error

`Error::NoSpace` maps ENOSPC=28 in both directions and reports "no space left".
The kernel terminal interaction pool uses it for bounded capacity or identifier
exhaustion. Existing unknown-error passthrough and the -1 sentinel treatment are
unchanged. The `pty_interaction` records remain pure ABI definitions.

## Typed terminal observer client

`pty_observer::BindingId` accepts only nonzero locators up to INT64_MAX and is
copyable. Construction from an announced locator confers no role; every syscall
rechecks the actual process. `bind` borrows master and observer descriptor numbers,
`state` supplies a fully initialized 80-byte output, and `acknowledge`/`check` build
the exact versioned 24-byte input. Subject zero is allowed for APP acknowledgement;
it cannot pass the kernel's CHECK. A CHECK result does not prove graphical focus.
Unbinding is explicit, so dropping a copied locator cannot revoke another holder.

`watch` adopts the new read-only descriptor in an owning File. Watch implements
AsFd for the existing PollSet; Drop closes only this watch, not its binding. A
read returns one complete state, None on retirement, or the existing WouldBlock
error for an unchanged revision. Partial records are Io errors. The state has
only integer fields and compile-time assertions rule out padding; a mutable byte
view is valid for native reads. Other kernel errors use the shared typed mapping.
No wrapper allocates a maximum buffer or polls periodically. AArch64 checks and the production native EL0 probe pass. Actual application
use and positive observer ACK/CHECK remain the integration obligation in the
Halcyon interaction status.

The native `kaua-term-probe --observer` scenario exercises positive STATE copyout,
watch read/poll/Drop/reopen, observer-only ACK/CHECK refusal and retirement over
real ptyfs and Tapestry transports. A supervisor spawns the binding process sealed;
that process also checks an ordinary child's seals are clear. The probe is added
beside the existing transport test, which keeps its no-argument behavior. Runtime
results belong to the interaction status, not to the probe's mere existence.

## Native readiness aggregation

`poll_worker::PollWorker::new(capacity)` accepts 1..63 watches, reserving the
64th native poll entry for configuration and shutdown. It starts one thread,
registers its clear-child-tid word before publishing startup, and returns only
after observing that handshake. The worker reads no application data and grants
no authority. `AsFd` exposes its private notification reader; `take_ready`
returns a fixed batch. Every ready slot is disarmed until explicit `rearm`.

`register(&File, interest)` duplicates the open object before publishing it.
`File::try_clone` uses existing SYS_DUP (12) with the wrapper's current rights;
the kernel rejects amplification. File offset/open-object state remain shared,
and each descriptor owns its reference. Native raw `t_dup` now mirrors the
existing C wrapper; no syscall number or behavior changed.

`register_owned(File, interest)` instead consumes the sole owned descriptor,
closing it on registration refusal. This is required for /srv listeners and
connection Spoors: the kernel's NoSrvSpoorDup contract deliberately rejects their
duplication. It is not an exception to that rule. `with_fd(id, closure)` resolves
a live slot under the mutex, releases the mutex and invokes the closure while
holding exclusive access to the owner. Removal/shutdown therefore cannot occur;
the worker cannot close a live slot. The returned integer is borrowed for that
closure only and may not be closed or retained for later unsafe I/O. No mutable
slot reference escapes synchronization. This path adds no allocation.

A WatchId includes a process-local monotone worker identity, slot and registration
generation. Every arm has another monotone ticket. `remove` immediately rejects
further use of the ID, but the worker retains its owned handle until returning from
its previous poll; only then can the slot be recycled. Old results require both
matching registration and arm tickets. A token from another worker is refused.
All counters refuse exhaustion rather than wrap. Full tables report Busy;
retired entries can briefly keep a table full until the worker reclaims them.

Shared metadata and each pipe's pending-byte latch are protected by one mutex.
A producer writes only to an empty private pipe; its consumer drains exactly that
one byte before clearing the latch under the same lock. Poll, allocation, final
reference close and join run outside the lock. Both endpoints stay owned until
join. All descriptors have one poll entry even for combined READ/WRITE interest.
The worker blocks indefinitely on readiness; startup and shutdown have separate
five-second waits, not periodic service polling.

Allocation bounds are compile-time asserted: boxed metadata at most 4096 bytes,
returned batch at most 4096 bytes, owner at most 32 bytes, plus a 64 KiB worker
stack and a 4 KiB guard reservation. Temporary poll/ticket/retirement arrays use
that stack. There are at most capacity owned watch handles plus four pipe handles
and one thread, with no request queue or application-buffer allocation.
`shutdown` joins before freeing anything borrowed by the worker. On ambiguous
join failure it retains ownership for retry; Drop reports and retains that
storage until process teardown. Allocation/setup/spawn errors unwind acquired
objects; partial pipe construction is exercised by actual handle exhaustion.

The native readiness probe covers 39 service slots, the 63-slot constructor,
readiness before registration, one-shot disarming, re-arm, independent peer
progress, 64 close/reuse cycles, cross-worker token refusal, joined shutdown and
partial setup rollback. Named mutants remove disarming and worker-ID checks;
both must fail their corresponding diagnostic, followed by a restored pass.
The existing two-connection session media server now uses this worker.
`free_slots` includes retired entries until reclamation completes; listener
admission therefore waits for the worker's reclamation notice. The compositor
charges MEMORY_RESERVE (72 KiB) against its image residual.

The nondefault poll-worker-test feature adds bounded before/after-poll gates,
one-shot acquisition faults, and test-only stack/context accounting. Its native
probe controls stale-result/rearm and last-slot retirement schedules; separate
negative controls must fail the named assertions. The opt-in service-failure
probe checks unpublished rollback and process-exit/repost, not Warden recovery.
See the interaction status for actual results and outstanding expanded-service
qualification. No production ABI or externally writable fault control exists.

## Private Loom ABI module and open ownership work

The private-service mirror `service_abi` moved into the loom-client crate in
NA-3 ([[sub-loom-client]]), beside the Rust client cores that use it, and is
re-exported here as `loom::service_abi`. Its 30 constants and 10 repr(C) records
still match kernel and native C under the independent byte gate. The ring
records (`Params`, `Sqe`, `Cqe`, `BufReg` and a `RingHdr` struct) moved into
`loom/ring_abi.rs`, a file with no crate dependency that
tools/check-loom-service-abi.py compiles against the ring layout table; `loom.rs`
re-exports the public names and derives its header offsets from `RingHdr`.
NA-4b adds the private client: `loom::native` re-exports the adapter
([[sub-loom-native-adapter]]), and `ThylaKernel` implements its `Kernel` trait,
one system call per method (SYS_LOOM_SETUP/REGISTER/ENTER, poll on one
descriptor, close, SYS_BURROW_ATTACH/DETACH, the monotonic clock), with the poll
bits asserted equal to `T_POLL*` at compile time. `ServiceRing` names the ring;
its setup succeeds only in the qualification image.

The legacy `Ring` passes the kernel's errno through `Error::from_syscall_return`
(2026-10-13; it reported every SETUP, REGISTER and ENTER refusal as
`InvalidArgument`): a ring descriptor that names nothing reads as `BadHandle`,
a page cap as `NoMemory`, and so on (LOOM.md 8.2a). No caller matched
`InvalidArgument`; libtapestry maps every Ring error to its own `Loom` error
or passes `as_errno()` into `Transport`.

AS-R8 raw registration is now explicitly unsafe: integer VAs carry the full
asynchronous lifetime and alias-exclusion obligation through terminal completion
or local retirement, including wait errors and table replacement. The owned pool
API remains an AS-3 gate; these declarations alone do not provide it.

## Registered payload ownership correction (AS-R8)

`Ring::register_buffers` is an unsafe raw API. A kernel pin keeps allocation
backing alive; it does not authorize overlapping Rust references during I/O.
The caller must exclude accesses through every alias and retain that obligation
after a failed enter, cancellation request or table replacement until actual
completion/retirement. It cannot infer retirement from CQ head movement.

`RegisteredBuffer::as_slice_range(Range<usize>) -> Option<&[u8]>` and
`as_mut_range -> Option<&mut [u8]>` check ordered in-bounds ranges before directly
forming only that slice, with no intermediate reference to the whole registered
allocation. Empty end ranges work; reversed/overflow-shaped ranges fail. These
methods do not inspect kernel state: raw registration's caller must ensure the
chosen range is locally owned. The future safe pool wrapper will own that state.

`WeftFlow::tx_buf` and `rx_buf` now return Result slices, refusing WouldBlock while
inflight is set. This covers successful admission followed by an enter/reap
error: wait preserves inflight on those errors, and neither getter can create a
reference until the matching terminal CQE is consumed. Ordinary successful
push/wait/pop use is unchanged apart from explicit Result handling. The separate
Weft readiness header retains its atomic protocol.
`WeftFlow::open` answers `NoMemory` where the kernel has no room for the ring's
mapping, and `Io` where there is no ring to be had (S29-792, 2026-12-29).

Actual Loom module compile-fail tests require unsafe registration and reject
range alias/drop misuse. Actual Weft getters/wait are exercised with controlled
enter/reap failures; two removed-guard mutations fail the named borrow assertions.
These host syscall doubles do not qualify real transport ownership. Native
caller build, boot and graphical results are in ASYNC-SERVICE-STATUS.md.
