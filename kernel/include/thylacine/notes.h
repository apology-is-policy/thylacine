// P6-pouch-signals-impl (sub-chunk 13a): Thylacine's note delivery primitive.
//
// Per ARCH §7.6.1-§7.6.8 (design landed at 237f096). Notes are the kernel's
// asynchronous-event mechanism — the Plan 9 model adapted to fit Thylacine's
// "the filesystem is the OS" conviction: notes are FD-SHAPED FIRST.
//
// Two delivery paths consume the same per-Proc NoteQueue:
//
//   1. THE FD-SHAPED PATH (the documented default; NOVEL.md §3.1):
//      Every Proc opens a kernel-owned note Spoor via SYS_NOTE_OPEN; reads
//      from the fd yield 32-byte struct note_record records; poll integrates
//      for free. Modern daemons (stratumd, libsodium) read notes in their
//      normal event loop — no async-cancel-safety hell, no siginfo_t ABI
//      nightmare.
//
//   2. THE ASYNC-HANDLER PATH (libc-compat opt-in):
//      A Proc registers a handler via SYS_NOTIFY(handler_va). At the EL0-
//      return tail (after the syscall handler writes ctx->regs[0] but before
//      the eret), the kernel pops the next deliverable note from the queue,
//      saves the current user context into per-Thread fields, mutates the
//      exception_context to land at handler_va with x0 = note name VA on
//      the user stack + x1 = note arg, and erets. The handler ends with
//      SYS_NOTED(NCONT) which restores the saved context.
//
// MUTUAL EXCLUSION across the two paths: every posted NON-kill note is
// consumed exactly once. The queue lock is the consume serializer — either
// the EL0-return-tail pops first (handler path wins) or devnotes_read pops
// first (fd-read path wins). `kill` is the exception: it bypasses the
// handler and mask, terminating the Proc at the next EL0-return.
//
// THE I-9 / I-19 invariants — ARCH §7.6.7 (sub-invariants N-1..N-5):
//   N-1 (queue ordering): notes consumed in post order per source.
//        EXCEPTION 1 (R3-F5 audit close): `kill` is special-cased -- it
//        is always delivered FIRST regardless of FIFO position, and on
//        re-enqueue (live_peers > 0 defer) it goes to the head, not the
//        original position.
//        EXCEPTION 2 (R4-F1 audit close): non-kill notes also relax to
//        BEST-EFFORT FIFO when a re-enqueue-at-head happens on user-stack
//        push failure (dispatcher's non-kill branch). The popped note
//        goes to head, which can reverse cross-name order vs mask-
//        deferred earlier same-source entries still in queue. This is a
//        v1.x perf-vs-correctness tradeoff (strict FIFO would require a
//        re-enqueue-at-original-index primitive with more bookkeeping).
//   N-2 (consumed exactly once): every non-`kill` note consumed once across
//        the handler + fd-read paths.
//   N-3 (handler re-entrancy): while in_handler == true, no further delivery
//        to that Thread. EXCEPTION (R2-F2 audit close): `kill` bypasses
//        in_handler -- kill is fully non-catchable.
//   N-4 (`kill` non-catchable): a `kill` note terminates the Proc at next
//        EL0-return regardless of mask / handler / in_handler. EXCEPTION
//        (R3-F3 documented v1.0 limitation): if the kill arrives in the
//        narrow TOCTOU window where the target Proc transitions from
//        single-thread to multi-thread (via SYS_THREAD_SPAWN), the kill
//        cannot be delivered until cross-thread shootdown lands (v1.x).
//   N-5 (fd lifecycle): a closed note Spoor fd does not affect future
//        SYS_NOTE_OPEN or queue state. The queue lives with the Proc.
//
// SYS_NOTED arg semantics (R4-F6 audit close; rewritten by #15):
//   - arg = 0 (NCONT): restore saved user context; resume pre-handler
//     execution. Always succeeds while in_handler.
//   - arg = 1 (NDFLT): take the note's TRUE default action -- the one
//     `notes_default_action(name)` names, which is what would have happened
//     had no handler been installed. THREE outcomes, not one:
//       TERMINATE -- exits(name); noreturn. Single-thread goes ZOMBIE,
//         multi-thread cascades via proc_group_terminate (#811).
//       STOP      -- restore the pre-handler context exactly as NCONT does,
//         then arm the job stop; the EL0-return tail parks the thread. The
//         Proc resumes at the interrupted PC on tty:cont, which is what
//         "as if uncaught" means for a suspend. A fatal note that the
//         restored mask lets in goes first, as it does at a tail: noreturn.
//       IGNORE    -- restore and return. Identical to NCONT by construction:
//         doing nothing IS the default action.
//     Returns 0 for STOP/IGNORE (with ctx restored, so the EL0 x0 is the
//     saved pre-handler value, not this 0), -1 if not in a handler.
//   - arg = 2 (NINTR; vote 233): as NCONT, and the next system call that the
//     resumed code makes does not wait: a wait of it that a caught note may
//     end answers -T_E_INTR at once, whatever SA_RESTART says, and a call
//     that has no need to wait answers as always. A poll that finds nothing
//     ready answers -T_E_INTR at a zero timeout too, as with a note pending.
//     It lasts for that one call, used or not. A handler between the two that
//     calls the kernel itself does not use it up. (FreeBSD's thr_wake(2) on
//     the caller's own thread and NetBSD's _lwp_wakeup are the kin.) It closes
//     the window between a program's look at a flag that a handler sets and
//     the wait behind it.
//
//     HISTORY, because the removed rule outlived its removal in this comment:
//     NDFLT once required `live_peers == 0` and returned -1 in a multi-thread
//     Proc. RW-8 R5-F1 deleted that refusal after #809/#811 made exits()
//     cascade instead of extinct -- the refusal had been silently swallowing
//     SIGINT/SIGTERM in multi-thread pouch daemons. There is no live-peers
//     gate today.
//
// Spec-to-code suspended (CLAUDE.md, broadened 2026-05-23) — no
// specs/notes.tla module. The invariants above are pinned by the queue-lock
// discipline + the focused audit round + the runtime test suite.

#ifndef THYLACINE_NOTES_H
#define THYLACINE_NOTES_H

#include <thylacine/poll.h>
#include <thylacine/rendez.h>
#include <thylacine/spinlock.h>
#include <thylacine/types.h>

struct Proc;
struct Thread;

// Maximum length of a note name (including the NUL terminator). 16 bytes
// bounds the v1.0 supported set (the longest name "child_exit" is 11 + NUL
// = 12 bytes; the cap leaves slack for future entries). Plan 9 used 128; we
// pick 16 because v1.0 has a closed supported set and the smaller bound
// fits the ABI-pinned 32-byte struct note_record cleanly.
#define NOTE_NAME_MAX  16u

// Bounded per-Proc queue depth. 16 entries is enough that a Proc handling
// one note at a time can't easily fill the queue under normal load; the
// kernel-synthetic posters (child_exit on exits, pipe on write-to-closed)
// coalesce same-name notes when the queue is near capacity (see
// NOTE_COALESCE_THRESHOLD below) so synthetic delivery is contractually
// infallible.
#define NOTE_QUEUE_DEPTH  16u

// Slots past the depth, which no post may fill. A direct note the post already
// answered 0 for and that must move to the queue cannot be refused, and it takes
// one of these unless a note of its name is queued (notes_move_to_queue_locked).
// One per family suffices; notes.c asserts it.
#define NOTE_RING_SPARE   11u
#define NOTE_RING_SLOTS   (NOTE_QUEUE_DEPTH + NOTE_RING_SPARE)

// Coalesce threshold: when count >= this, kernel-synthetic posters of an
// already-queued same-name note merge (preserving the most recent arg,
// post-order ordering unchanged for that name). Userspace SYS_POSTNOTE
// callers see -EAGAIN at full queue instead — coalescing is a kernel-
// synthetic-only opportunistic relief valve, not a userspace contract.
#define NOTE_COALESCE_THRESHOLD  12u

// NOTE_BIT_* — the bit position of each supported note in the per-Thread
// note_mask. Bit set = the Thread defers delivery of that note. The mask
// is per-Thread so multi-thread Procs can have different threads accept
// different signals (POSIX pthread_sigmask semantics).
#define NOTE_BIT_INTERRUPT   0u
#define NOTE_BIT_KILL        1u
#define NOTE_BIT_PIPE        2u
#define NOTE_BIT_CHILD_EXIT  3u
// F4 audit close (P6 hardening #3a): reserved bit for the snare:*
// fault-note family. Setting the bit defers delivery of EVERY snare:*
// note (per-fault-kind masking is a v1.x extension). At v1.0 snare:*
// names are NOT in g_known_notes (proc_fault_terminate calls exits
// directly without going through notes_post), so this bit has no
// consumer today; it's reserved so the docs/ERRORS.md "Bit-position
// assignment in note_mask" claim is honored by a real symbol. v1.x
// adds snare:* to g_known_notes for substrate-based delivery; this
// bit becomes load-bearing then.
#define NOTE_BIT_SNARE       4u

// Bitmask of every supported note. Userspace SYS_NOTE_MASK calls that set
// bits outside this mask succeed (we tolerate unknown bits — they just
// have no effect at v1.0; the supported set grows per chunk without ABI
// break). SYS_POSTNOTE with an unsupported note name returns -EINVAL.
//
// PTY-1b: the tty:* family bit. ONE bit for the whole family (winch /
// susp / cont / quit / hup) -- per-kind masking is a v1.x extension, the
// NOTE_BIT_SNARE precedent. Unlike SNARE this bit is load-bearing at
// v1.0: the tty:* names ARE in g_known_notes (deliverable, catchable),
// and a thread masking the bit defers every tty note.
#define NOTE_BIT_TTY         5u

// IM-1 (IMPERIUM-DESIGN.md 11.3, ratified fork F3): the `sak` trusted-path
// note -- "a serial BREAK opened a trusted EPISODE; you are its consumer".
// Posted by proc_console_sak to the trusted login authority (corvus), which
// reads it off its notes fd. Kernel-synthetic-only on the POST axis (the
// tty:* gate's shape: notes_post refuses a userspace poster by name) --
// else any Proc could fake the operator's attention gesture and drive the
// authority into a prompt nobody asked for. Default IGNORE: a note nobody
// consumes must never terminate the TCB. Its own bit, so a consumer can
// mask exactly it.
#define NOTE_BIT_SAK         6u

// The `term` note (SIGTERM; docs/ERRORS.md "The terminate-request note"): a
// request to end, catchable, default terminate. Its own bit, apart from
// INTERRUPT's, so a Proc that ignores Ctrl-C still dies of an unhandled term.
#define NOTE_BIT_TERM        7u

// The user-defined notes (SIGUSR1, SIGUSR2; docs/ERRORS.md "The user-defined
// notes"): catchable, default terminate, and meaning whatever the program says.
// A bit each, so a program can catch or mask one alone.
#define NOTE_BIT_USR1        8u
#define NOTE_BIT_USR2        9u

// The `threadint` note (operator vote 227; docs/ERRORS.md "The note to a thread's
// wait"): a process ends a wait of one of its own threads. It goes to one thread, by
// SYS_POSTNOTE_TID; no other process can post it, nor the process to itself as a whole.
// Ignored unless a handler takes it. Its own bit, so that a mask for it holds no other.
#define NOTE_BIT_THREADINT   10u

// F4 audit close: includes NOTE_BIT_SNARE (bit 4) for the snare:*
// family even though no v1.0 consumer exists; reserves the bit
// position for v1.x. PTY-1b adds NOTE_BIT_TTY (bit 5), live. IM-1 adds
// NOTE_BIT_SAK (bit 6), live. The signal chunk adds NOTE_BIT_TERM (bit 7), live.
// The user-defined pair takes bits 8 and 9, `threadint` bit 10. A family word is therefore wider than
// a byte: Thread's note_target, note_claim and note_direct are u16, and
// Proc.note_caught holds latch and claim in a u32. notes.c asserts each fits.
#define NOTE_MASK_SUPPORTED  0x7ffu

// Thread.note_wait_flags. MASK_HELD: this call runs under a mask of its own, and
// note_saved_mask holds the thread's. NOHAND: the tail re-issues the call if it
// unwound and no handler ran, whatever the row says, as Linux's ERESTARTNOHAND does.
#define NOTE_WF_MASK_HELD  0x01u
#define NOTE_WF_NOHAND     0x02u

// Thread.note_break, NINTR's promise (SYS_NOTED). NEXT: to the code that runs in EL0
// now, for its next system call. NOW: that call is in hand, and its waits unwind. SAVED:
// to the code that the running handler interrupted; the handler's own calls wait.
#define NOTE_BREAK_NEXT   0x01u
#define NOTE_BREAK_NOW    0x02u
#define NOTE_BREAK_SAVED  0x04u

// #15: the DEFAULT ACTION of a note -- what happens when nobody catches it.
// One value per row of `g_known_notes`, so a note's disposition is a property
// OF the note rather than of whichever call site is asking. Before #15 the
// kernel had no such notion: SYS_NOTED(NDFLT) took the same action (terminate)
// for every name, which made ^Z under SIG_DFL a choice between dying and being
// ignored, and would have made child_exit's default fatal.
//
// The values are the three POSIX default dispositions, minus "core dump"
// (Thylacine has no core files at v1.0 -- tty:quit terminates without one).
enum note_default {
    NOTE_DFL_TERMINATE = 0,  // interrupt, kill, pipe, tty:quit, tty:hup
    NOTE_DFL_STOP      = 1,  // tty:susp, tty:ttin -- the job-control stops (I-20)
    NOTE_DFL_IGNORE    = 2,  // child_exit, tty:winch, tty:cont
};

// The signal a parent's wait reports a job stop by, for a note whose default is one.
u8 notes_stop_signal(const char *name);

// The i-th note whose default is a job stop, from 0; NULL after the last.
const char *notes_stop_name(u32 i);
// The bit of such a note, 1 << i, in a set of them (Proc.susp_stop_armed); 0 for any other.
u32 notes_stop_bit(const char *name);

#ifdef KERNEL_TESTS
// The default action for a supported note name; NOTE_DFL_TERMINATE for an
// unknown one. PURE -- a table lookup with no side effects, which is the point:
// the policy is unit-testable without driving the noreturn terminate leg.
//
// TERMINATE for an unknown name is deliberate. It is both what the kernel did
// for every name before #15 (so no name's behaviour regresses) and the POSIX
// majority disposition, and an unknown name cannot actually arrive: every
// caller passes a name that came out of `g_known_notes` in the first place.
enum note_default notes_default_action(const char *name);
#endif // KERNEL_TESTS

// In-kernel note record. The ring lives in `struct NoteQueue.ring` (inline
// — the queue is heap-allocated once per Proc at proc_alloc).
struct Note {
    char  name[NOTE_NAME_MAX];   // NUL-terminated within
    u32   arg;                    // small int slot (child_exit packs pid+status; pipe = 0; interrupt = 0; kill = 0)
    u32   sender_pid;             // posting Proc's pid; 0 for kernel-synthetic
    u64   timestamp_ns;           // monotonic kernel time at post (timer_now_ns)
};
_Static_assert(sizeof(struct Note) == 32,
               "struct Note size pinned at 32 bytes (16 name + 4 arg + 4 "
               "sender_pid + 8 timestamp). Adjusting the layout grows the "
               "per-Proc NoteQueue allocation; update this assert "
               "deliberately so the change is intentional.");

// ABI-pinned SYS_NOTE_OPEN read-side wire record. devnotes_read copies one
// of these per read() call (vectored reads are a v1.x extension). The 32-
// byte layout matches struct Note byte-for-byte — devnotes_read does a
// straight memcpy under the queue lock; no field-level marshalling.
struct note_record {
    char  name[NOTE_NAME_MAX];
    u32   arg;
    u32   sender_pid;
    u64   timestamp_ns;
};
_Static_assert(sizeof(struct note_record) == 32,
               "struct note_record size pinned at 32 bytes — ABI for fd-"
               "shaped reads. devnotes_read copies one record per read() "
               "call at v1.0.");
_Static_assert(sizeof(struct note_record) == sizeof(struct Note),
               "struct note_record and struct Note must match byte-for-byte "
               "so devnotes_read can memcpy under the queue lock without "
               "field-level marshalling.");

// Per-Proc note queue. Allocated by notes_queue_alloc at proc_alloc; freed
// by notes_queue_free at proc_free. The `lock` serializes all queue
// mutations (post + dequeue); `poll_list` is the multi-waiter hook list
// shared by devnotes_read (a private Rendez + stack-allocated poll_waiter
// per read call -- R2-F3 audit close restructured from single-waiter
// Rendez to this pattern to break the ABBA with notes_post's wake) AND
// SYS_POLL on /dev/notes -- producers wake the entire list under q->lock.
struct NoteQueue {
    spin_lock_t              lock;
    u32                      head;        // index of next dequeue
    u32                      tail;        // index of next enqueue
    u32                      count;
    u32                      _pad;        // explicit 8-byte alignment
    struct Note              ring[NOTE_RING_SLOTS];
    // F3 audit close (sub-chunk 13a): devnotes_read uses the poll_-
    // waiter_list mechanism — each reader has its own private Rendez +
    // stack-allocated poll_waiter; producers wake via poll_waiter_list_-
    // wake which is multi-waiter-safe. No per-queue single-waiter Rendez.
    struct poll_waiter_list  poll_list;   // register-then-observe hooks (devnotes_read AND SYS_POLL)
    // The walk of `poll_list` a post under g_proc_table_lock owes
    // (proc_wake_or_owe; specs/poll_owed.tla). Under g_proc_table_lock.
    struct poll_owed         owed;
};

// `kill` recognition — the special-case non-catchable note. The constant is
// the byte sequence in struct Note.name (NUL-padded), surfaced here so the
// EL0-return-tail check and the syscall handlers can match it without
// re-typing the literal.
#define NOTE_NAME_KILL "kill"

// The two remaining v1.0 supported names, given macros so a second reader
// (VIVARIUM's signal decode) matches `g_known_notes` by symbol rather than by
// a re-typed literal. Same role as NOTE_NAME_KILL above.
#define NOTE_NAME_PIPE       "pipe"
#define NOTE_NAME_CHILD_EXIT "child_exit"

// LS-5 (P2 default disposition): the cooked-Ctrl-C note. A .rodata string
// literal -- safe to pass to exits() (whose by-reference exit_msg capture
// requires program-lifetime storage; F10 audit close). Used by the EL0-
// return-tail uncaught-interrupt default-terminate.
#define NOTE_NAME_INTERRUPT "interrupt"

// The request-to-end note, SIGTERM's (NOTE_BIT_TERM above). Userspace-
// postable, like `interrupt`.
#define NOTE_NAME_TERM "term"

_Static_assert(sizeof(NOTE_NAME_TERM) <= NOTE_NAME_MAX,
               "NOTE_NAME_TERM does not fit NOTE_NAME_MAX");

// The user-defined notes, SIGUSR1's and SIGUSR2's. Userspace-postable.
#define NOTE_NAME_USR1 "usr1"
#define NOTE_NAME_USR2 "usr2"

_Static_assert(sizeof(NOTE_NAME_USR1) <= NOTE_NAME_MAX &&
               sizeof(NOTE_NAME_USR2) <= NOTE_NAME_MAX,
               "NOTE_NAME_USR1 and NOTE_NAME_USR2 do not fit NOTE_NAME_MAX");

// A process's own, to one of its threads (NOTE_BIT_THREADINT).
#define NOTE_NAME_THREADINT "threadint"

_Static_assert(sizeof(NOTE_NAME_THREADINT) <= NOTE_NAME_MAX,
               "NOTE_NAME_THREADINT does not fit NOTE_NAME_MAX");

// `snare:*` family — kernel-synthetic notes posted on EL0 unhandled
// fault. Per docs/ERRORS.md "Fault-note naming". Each name fits within
// NOTE_NAME_MAX = 16 bytes including NUL. The `snare:` prefix is
// reserved for kernel-synthetic posters; userspace SYS_POSTNOTE with
// a `snare:`-prefixed name is rejected at notes_post.
//
// Default action for any unhandled snare:* note: terminate the
// offending Proc via exits(name). The kernel does NOT extinct on EL0
// unhandled fault at v1.0 -- see kernel/proc.c::proc_fault_terminate
// + arch/arm64/exception.c::exception_sync_lower_el.
#define NOTE_NAME_SNARE_SEGV   "snare:segv"   // no VMA / W^X / perm
#define NOTE_NAME_SNARE_BUS    "snare:bus"    // VMA-covered but burrow can't satisfy
#define NOTE_NAME_SNARE_ALIGN  "snare:align"  // EL0 PC/SP alignment fault
#define NOTE_NAME_SNARE_BTI    "snare:bti"    // EL0 BTI fault
#define NOTE_NAME_SNARE_BRK    "snare:brk"    // EL0 brk #imm (assertion/debug)
#define NOTE_NAME_SNARE_ILL    "snare:ill"    // EL0 unknown sync EC
#define NOTE_NAME_SNARE_FPE    "snare:fpe"    // EL0 floating-point trap (reserved; no v1.0 path emits this)
#define NOTE_NAME_SNARE_ABORT  "snare:abort"  // EL0 brk #SNARE_ABORT_BRK_IMM -- Pouch's abort()

// The `brk` immediate Pouch's abort() executes (patch 0011), read back from
// ESR's ISS by the EL0 brk handler, which reports snare:abort for it and
// snare:brk for every other immediate. Clear of every immediate a toolchain or
// runtime in the tree emits: 0x1 (clang __builtin_trap), 0x3e8 (gcc
// __builtin_trap), 0xf000 (debugger breakpoints), 0x5500-0x55ff (UBSan's trap
// mode), 0xc471 (WebKit's WTFCrash and the JSC JIT's breakpoint). Pouch's copy
// is checked by the boot probe, which sees SIGABRT only if the two agree.
#define SNARE_ABORT_BRK_IMM    0xab06u

// Length sanity -- the longest name + NUL must fit NOTE_NAME_MAX. The
// constants above are #define'd as string literals; sizeof on the
// literal returns the byte count INCLUDING the trailing NUL. Pin the
// longest one ("snare:align" = 11+1 = 12) at compile time.
//
// F7 audit close: the `<=` here (not `<`) is deliberate -- a literal
// of exactly NOTE_NAME_MAX bytes is 15 chars + NUL, which fits
// notes_name_copy's discipline of writing up to NOTE_NAME_MAX - 1
// source bytes + padding dst[NOTE_NAME_MAX - 1] = 0 (the padding NUL
// coincides bit-for-bit with the source NUL). Future entries up to
// the boundary are safe.
// `tty:*` family -- kernel-synthetic-POST, CATCHABLE notes (PTY-1b;
// PTY-DESIGN.md section 4, round-1 F4 + round-2 R2-F3). A NEW note class
// between `interrupt` (anyone-post + catchable) and `snare:*` (kernel-post
// + uncatchable-terminate): only the kernel may POST them (the tty signal
// seam + the controlling-terminal paths -- notes_post rejects a userspace
// SYS_POSTNOTE of any `tty:`-prefixed name, closing the parent-posts-cont-
// to-a-debug-stopped-child I-39 leak), but a target Proc may CATCH or mask
// them like any note (bash/vim/tmux install SIGTSTP handlers; SIGWINCH is
// routinely caught). Uncaught defaults: tty:quit / tty:hup TERMINATE (the
// LS-5 interrupt pattern -- fires only with no handler + not self-managing
// + unmasked); tty:susp STOPS (LIVE since PTY-1f: when some thread has the
// family unmasked and nothing catches it, proc_job_stop_pgrp applies the
// stop at POST time and queues nothing; the susp is QUEUED when a handler
// or self-management catches it, when EVERY thread masks the family (POSIX
// pending), or when the Proc has no thread yet. The deferred default of the
// last two is applied by whoever lets the note out: a thread at its EL0 tail
// or at the start of a wait with a mask of its own, the poster when a mask
// changed under it, or the change of a disposition); tty:ttin (a read of the
// terminal from the background, PTY-DESIGN 4.2) stops the same way, but the kernel
// posts it for the reader's own group and never for an orphaned one; tty:winch /
// tty:cont are informational (queue for the fd-read path, no default
// action -- the pipe/child_exit shape; cont's RESUME side effect is the
// kernel stop-clear -- proc_job_cont_pgrp -- not a note disposition).
#define NOTE_NAME_TTY_WINCH  "tty:winch"  // SIGWINCH -- winsize changed
#define NOTE_NAME_TTY_SUSP   "tty:susp"   // SIGTSTP  -- default STOP (PTY-1f)
#define NOTE_NAME_TTY_TTIN   "tty:ttin"   // SIGTTIN  -- default STOP (PTY-DESIGN 4.2)
#define NOTE_NAME_TTY_CONT   "tty:cont"   // SIGCONT  -- resume (kernel side)
#define NOTE_NAME_TTY_QUIT   "tty:quit"   // SIGQUIT  -- default terminate
#define NOTE_NAME_TTY_HUP    "tty:hup"    // SIGHUP   -- default terminate

_Static_assert(sizeof(NOTE_NAME_TTY_WINCH) <= NOTE_NAME_MAX,
               "NOTE_NAME_TTY_WINCH does not fit NOTE_NAME_MAX");
_Static_assert(sizeof(NOTE_NAME_TTY_SUSP) <= NOTE_NAME_MAX,
               "NOTE_NAME_TTY_SUSP does not fit NOTE_NAME_MAX");
_Static_assert(sizeof(NOTE_NAME_TTY_TTIN) <= NOTE_NAME_MAX,
               "NOTE_NAME_TTY_TTIN does not fit NOTE_NAME_MAX");
_Static_assert(sizeof(NOTE_NAME_TTY_CONT) <= NOTE_NAME_MAX,
               "NOTE_NAME_TTY_CONT does not fit NOTE_NAME_MAX");
_Static_assert(sizeof(NOTE_NAME_TTY_QUIT) <= NOTE_NAME_MAX,
               "NOTE_NAME_TTY_QUIT does not fit NOTE_NAME_MAX");
_Static_assert(sizeof(NOTE_NAME_TTY_HUP) <= NOTE_NAME_MAX,
               "NOTE_NAME_TTY_HUP does not fit NOTE_NAME_MAX");

// IM-1: the trusted-path note (NOTE_BIT_SAK above). ONE name, no family
// prefix: there is exactly one attention gesture. Kernel-synthetic-POST
// (notes_post refuses it from SYS_POSTNOTE by exact name), catchable,
// default IGNORE. ABI: docs/ERRORS.md "The trusted-path note".
#define NOTE_NAME_SAK        "sak"

_Static_assert(sizeof(NOTE_NAME_SAK) <= NOTE_NAME_MAX,
               "NOTE_NAME_SAK does not fit NOTE_NAME_MAX");

_Static_assert(sizeof(NOTE_NAME_SNARE_ALIGN) <= NOTE_NAME_MAX,
               "NOTE_NAME_SNARE_ALIGN does not fit NOTE_NAME_MAX");
_Static_assert(sizeof(NOTE_NAME_SNARE_SEGV)  <= NOTE_NAME_MAX,
               "NOTE_NAME_SNARE_SEGV does not fit NOTE_NAME_MAX");
_Static_assert(sizeof(NOTE_NAME_SNARE_BUS)   <= NOTE_NAME_MAX,
               "NOTE_NAME_SNARE_BUS does not fit NOTE_NAME_MAX");
_Static_assert(sizeof(NOTE_NAME_SNARE_BTI)   <= NOTE_NAME_MAX,
               "NOTE_NAME_SNARE_BTI does not fit NOTE_NAME_MAX");
_Static_assert(sizeof(NOTE_NAME_SNARE_BRK)   <= NOTE_NAME_MAX,
               "NOTE_NAME_SNARE_BRK does not fit NOTE_NAME_MAX");
_Static_assert(sizeof(NOTE_NAME_SNARE_ILL)   <= NOTE_NAME_MAX,
               "NOTE_NAME_SNARE_ILL does not fit NOTE_NAME_MAX");
_Static_assert(sizeof(NOTE_NAME_SNARE_FPE)   <= NOTE_NAME_MAX,
               "NOTE_NAME_SNARE_FPE does not fit NOTE_NAME_MAX");
_Static_assert(sizeof(NOTE_NAME_SNARE_ABORT) <= NOTE_NAME_MAX,
               "NOTE_NAME_SNARE_ABORT does not fit NOTE_NAME_MAX");

// The POSIX signal a Proc's death by a note records (Proc.term_sig), which the
// packed wait word reports (proc.h WAIT_STATUS_SIGNALED). Linux aarch64
// numbering, the wait word's own, so the Pouch and phenotype boundary-lines pass
// it through unchanged; vivarium.c pins each against its VIV_SIG* twin.
// docs/ERRORS.md "Exit-status semantics" is the table in prose.
enum note_death_sig {
    NOTE_SIG_HUP  = 1,  NOTE_SIG_INT  = 2,  NOTE_SIG_QUIT = 3,  NOTE_SIG_ILL  = 4,
    NOTE_SIG_TRAP = 5,  NOTE_SIG_ABRT = 6,  NOTE_SIG_BUS  = 7,  NOTE_SIG_FPE  = 8,
    NOTE_SIG_KILL = 9,  NOTE_SIG_USR1 = 10, NOTE_SIG_SEGV = 11, NOTE_SIG_USR2 = 12,
    NOTE_SIG_PIPE = 13, NOTE_SIG_TERM = 15,
    NOTE_SIG_TSTP = 20, NOTE_SIG_TTIN = 21,   // what a job stop is reported by
};

// The signal a death by the note `name` records: a snare:* name, or a
// terminate-default row of g_known_notes. 0 for a note that cannot kill (an
// IGNORE or STOP row) and for a name that is no note at all. PURE.
int notes_death_signal(const char *name);

// A snare death the caller may post to itself: SYS_POSTNOTE's self arm ends the
// caller with it rather than queueing it (operator vote 2026-10-14). Returns the
// matching NOTE_NAME_SNARE_* literal -- proc_fault_terminate's contract wants
// the literal, never a caller's buffer -- or NULL for every other name. PURE.
const char *notes_self_death_snare(const char *name);

// True when a userspace post may carry `name`: a supported note outside the
// kernel-synthetic-only families (snare:*, tty:*, sak). notes_post refuses any
// other name from userspace with -T_E_INVAL; SYS_POSTNOTE's cross arm asks it
// before the walk, so a refused name is refused whatever the target's state.
// The self-death snares are not postable: the self arm ends the caller with
// them before it posts. PURE.
bool notes_name_user_postable(const char *name);

// ============================================================================
// Public API
// ============================================================================

// Allocate a fresh NoteQueue (kmalloc'd; KP_ZERO + rendez_init + lock_init).
// Returns NULL on OOM. proc_alloc calls this; proc_free calls
// notes_queue_free.
struct NoteQueue *notes_queue_alloc(void);

// Release a NoteQueue. Caller must ensure no thread is currently
// registered on `q->poll_list` (handled by proc_free's ordering: ZOMBIE
// state is set, all threads EXITING, no devnotes_read can be in flight)
// and no walk's bookmark is on it (proc_free waits them out).
void notes_queue_free(struct NoteQueue *q);

// Post a note to `p->notes`. `name` is bounded to NOTE_NAME_MAX-1 chars +
// NUL; longer or empty names return -EINVAL. `sender` is the posting Proc
// (for sender_pid; pass NULL for kernel-synthetic). Returns 0 on success,
// -EINVAL on bad name, -EAGAIN on queue full (after coalesce attempt for
// kernel-synthetic; userspace SYS_POSTNOTE callers see -EAGAIN immediately).
//
// `synthetic == true` enables coalesce-on-full (last-arg-wins for same-name
// posts when queue count >= NOTE_COALESCE_THRESHOLD); false (userspace
// SYS_POSTNOTE path) skips coalesce — -EAGAIN bubbles to userspace.
//
// Known caveat (RW-0 F2, accepted): a console Ctrl-C is a synthetic
// `interrupt` post, so when the target queue already holds NOTE_QUEUE_DEPTH
// entries NONE of which is an interrupt, the coalesce pass finds no
// same-name slot to overwrite -> -EAGAIN -> the interrupt is dropped AND
// the LS-5c terminate latch is never armed (the arm rides a landed post).
// That Ctrl-C is lost. Unreachable for a typical foreground coreutil (its
// queue is near-empty; the precondition is 16 queued, unconsumed
// child_exit/pipe/user notes), so accepted at v1.0; a queue-pressure
// poster would revisit (e.g. reserve the head slot for interrupt/kill).
//
// Wakes every registered hook on q->poll_list (devnotes_read parkers AND
// SYS_POLL pollers; multi-waiter via the poll_waiter_list mechanism), after
// dropping q->lock; a poster holding g_proc_table_lock owes the walk to the
// lock's release instead (proc_wake_or_owe).
int notes_post(struct Proc *p, const char *name, u32 arg,
               struct Proc *sender, bool synthetic);

#ifdef KERNEL_TESTS
// Dequeue the next deliverable note for `t` — the DISPATCHER variant.
// Two passes: (1) kill-first scan regardless of mask (N-4 non-catchable),
// (2) first mask-permitted non-kill entry. Returns 1 if a note was popped
// (written to *out), 0 if no deliverable note is present (queue empty or
// every entry masked AND no kill present). Caller MUST hold
// p->notes->lock.
//
// USED BY THE EL0-RETURN-TAIL DISPATCHER ONLY. The fd-read path uses
// `notes_dequeue_for_fd_locked` so that `kill` is invisible to fd consumers
// (R2-F1: a Proc reading /dev/notes would otherwise consume its own kill).
int notes_dequeue_locked(struct Proc *p, struct Thread *t,
                         struct Note *out);
#endif // KERNEL_TESTS

// Peek the dispatcher's next deliverable note (kill-first; mask-permitted
// otherwise). Returns 1 if an entry exists (copied to *out), 0 if empty.
// Caller MUST hold p->notes->lock. Used by the EL0-return-tail dispatcher.
int notes_peek_locked(struct Proc *p, struct Thread *t,
                      struct Note *out);

// R2-F1 audit close: fd-read variant of dequeue. Skips kill entirely
// (kill is non-catchable and only the EL0-return-tail dispatcher may pop
// it). Returns the first mask-permitted NON-KILL entry. Used by
// devnotes_read.
int notes_dequeue_for_fd_locked(struct Proc *p, struct Thread *t,
                                struct Note *out);

// After a take of `n` from the queue, in the same hold: may a thread have left a queued
// default stop for it? Then the taker calls proc_job_stop_queued once the lock is gone.
bool notes_take_bares_a_stop_locked(struct Proc *p, const struct Note *n);

// R2-F1 / R2-F6 audit close: fd-read peek. Same kill-skip semantics as
// notes_dequeue_for_fd_locked. Used by devnotes_poll for POLLIN sampling
// (so the fd doesn't advertise readability based on a kill the fd-read
// would refuse to consume).
int notes_peek_for_fd_locked(struct Proc *p, struct Thread *t,
                             struct Note *out);

// Predicate: 1 iff `name` is the literal "kill". Used by the EL0-return-
// tail dispatcher (the non-catchable detection), devnotes_read's R3-F1
// fix (detecting a kill-only queue to bail out of tsleep loop), and
// devnotes_poll's R4-F2 fix (POLLERR for kill-only queue).
//
// Contract (R4-F5 audit close): `name` MUST be either NUL-terminated
// within NOTE_NAME_MAX characters, OR be at least NOTE_NAME_MAX bytes
// long. The comparison is bounded at NOTE_NAME_MAX so a 16-byte non-
// terminated buffer is safe; a shorter non-terminated buffer would read
// past its end.
int notes_name_is_kill(const char *name);

// The install-time discard (POSIX 2.4.3 / Linux flush_sigqueue_mask): remove
// every queued note named `name` from p's queue regardless of any thread's
// mask, draining the class latch per removal; returns the count removed. Never
// removes `kill` (N-4). Takes p->notes->lock itself -- call with NO note lock
// held. The phenotype rt_sigaction shell calls it AFTER storing a disposition
// that ignores (SIG_IGN, or SIG_DFL whose Linux default is ignore); the store-
// then-lock order against notes_post's under-lock disposition read is what
// makes "no stale ignored note survives" hold. See kernel/notes.c.
u32 notes_discard_name(struct Proc *p, const char *name);

// Thread-directed notes (ARCH 7.6.4). notes_direct_bit: the family bit of a name a
// program may aim at one thread, or -1 (`kill`, and every name no program may
// post). notes_direct_is_fatal: this name's default would end `p` now.
// notes_direct_ignored: `p` has chosen to ignore it, so a post drops it.
int  notes_direct_bit(const char *name);
bool notes_direct_is_fatal(struct Proc *p, const char *name);
bool notes_direct_ignored(struct Proc *p, const char *name);

#ifdef KERNEL_TESTS
// F5 + F6 audit close (sub-chunk 13a): re-enqueue a previously-dequeued
// note at the HEAD of the queue. Used by devnotes_read on uaccess failure
// and by notes_deliver_at_el0_return on user-stack-push failure to
// preserve the N-2 (consumed exactly once) invariant — the note is put
// back so the next consume can pick it up. Caller MUST hold
// p->notes->lock, and wakes the queue's hooks after dropping it
// (proc_wake_or_owe(&q->owed)): this does not. Returns 0 on success. Cannot
// fail at v1.0 since the caller just popped (so there is space).
int notes_reenqueue_head_locked(struct NoteQueue *q, const struct Note *n);

// LS-5 P2 (ARCH 8.8.2): would an uncaught `interrupt` default-terminate `p` at
// the EL0-return tail? True iff no async handler is registered, `p` is not
// self-managing (has not opened its notes fd), and a deliverable interrupt
// (queued AND unmasked for `t`) is present. Pure decision; no side effects.
// notes_deliver_at_el0_return calls it under q->lock and, on true, drops the
// lock + calls exits(NOTE_NAME_INTERRUPT). Exposed so the unit test can drive
// the full decision without the noreturn exits() path. Caller MUST hold
// p->notes->lock.
int notes_interrupt_should_terminate_locked(struct Proc *p, struct Thread *t);
#endif // KERNEL_TESTS

// ARCH 8.8.3: is `p`'s disposition per note, in its table? A Linux Proc's always
// is, a native Proc's from its first SYS_NOTE_DISPOSE until its next exec. Pure; no
// lock required.
bool notes_table_governs(const struct Proc *p);

// Would `name` take its DEFAULT action on `p`? False iff something intercepts
// it: a native handler with no table (handler_va), a table's caught row, or a
// table's ignored row. Pure; no lock required (each read is a single atomic load).
//
// Exists because a decider that runs INSTEAD of notes_post cannot rely on the
// SIG_IGN drop inside it. proc_tty_would_stop_locked is the caller that
// needs this: its uncaught arm stops the Proc directly, generating no note, so
// a phenotyped Proc's disposition has to be consulted before the decision
// rather than during the post.
bool notes_proc_default_applies(struct Proc *p, const char *name);

#ifdef KERNEL_TESTS
// PTY-1b: the name-returning generalization of the above -- the canonical
// (.rodata, program-lifetime) name of the first DELIVERABLE terminate-class
// note (interrupt / tty:quit / tty:hup: queued AND its family bit unmasked
// for `t`), or NULL. Same handler / self-managing gates. The EL0-return
// tail passes the returned name to exits() so the exit_msg reports WHICH
// signal terminated the Proc. Caller MUST hold p->notes->lock.
const char *notes_terminate_note_name_locked(struct Proc *p, struct Thread *t);

// The STOP-class twin (round-2 F2): the canonical name of the first note whose
// DEFAULT action is STOP and that is deliverable to `t` (queued AND its family
// bit unmasked), or NULL. Same reader gates as the terminate twin, except the
// disposition test goes through notes_proc_default_applies so a phenotyped
// Proc's sigtab is consulted.
//
// A stop-class note is QUEUED whenever the post-time fan (job_stop_cb)
// declined to apply the stop, and it posts on EVERY such reason: a handler or
// self-management catches it, every thread masks the family (the POSIX "a
// blocked stop signal becomes pending" case), or the Proc has no thread yet
// (the spawn window). The reader gates plus the per-note disposition gate keep
// the first out of this arm; this is where a pending stop lands once the mask
// lifts, and where a spawn-window ^Z -- posted with susp_stop_armed set -- is
// taken by the first thread's first EL0 return.
//
// PREDICATE ONLY, and NOT on the dispatcher's path -- the dispatcher uses
// notes_stop_dequeue_locked below, which answers the same question and
// consumes in one call. (It used to call this and then dequeue separately;
// that is the split that let the two disagree.) This is kept because the
// dispatcher takes no Thread argument, so a unit test can only drive the
// DECISION here -- but a test that drives only this is testing a function
// production no longer calls, so pair it with the consumer.
// Caller MUST hold p->notes->lock.
const char *notes_stop_note_name_locked(struct Proc *p, struct Thread *t);

// Consume the note notes_stop_note_name_locked selected. Returns 1 and writes
// `out` on a hit, 0 otherwise. Same gates, same class-filtered scan. The tail and the
// start of a wait call it through notes_stop_take_locked, which takes every stop that `t`
// lets in and returns them as a set of notes_stop_bit, or leaves them all where a
// fatal note is deliverable to `t` as well. `next` there is the mask that `t` goes on with:
// under a handler's that holds the fatal note and lets the stop in, the stop goes first.
//
// It exists because the general notes_dequeue_locked is CLASS-BLIND: it pops
// the first mask-permitted entry in FIFO order, which is the queue head, not
// necessarily the note the stop decision was about. With [child_exit,
// tty:susp] queued, the tail stopped correctly and popped the child_exit into
// a stack local nobody reads -- destroying it -- while the tty:susp stayed
// queued to re-fire. Never reach for the general dequeue from a path that
// selected its note by class. Caller MUST hold p->notes->lock.
int notes_stop_dequeue_locked(struct Proc *p, struct Thread *t,
                              struct Note *out);
u32 notes_stop_take_locked(struct Proc *p, struct Thread *t, u64 next);

// SYS_NOTED(NDFLT)'s question before it stops the Proc: the note that `t`'s next tail would
// end it by, with that death committed, or NULL.
const char *notes_dies_at_the_tail(struct Thread *t);

// A function to run where a peer's step decides, on the thread that is there and with no
// lock held; NULL clears it.
enum notes_test_window { NOTES_WINDOW_DELIVERED, NOTES_WINDOW_WAITED };
void notes_test_set_window(void (*fn)(struct Proc *p, enum notes_test_window where));
#endif // KERNEL_TESTS

// PTY-1b (PTY-DESIGN.md section 4): kernel-synthetic note fan-out to a
// process group -- the pgrp generalization of proc_console_post_interrupt.
// Delivers `name` (synthetic; the tty seam + controlling-terminal paths are
// the callers) to every ALIVE member of `pgid` EXACTLY ONCE, under one
// g_proc_table_lock hold: membership (p->pgid) is read under the same lock
// that serializes setpgid/rfork/exit, so a concurrent membership mutation
// orders entirely before or after the whole fan-out -- never a
// half-delivered group (the F14 argument); the hold also pins each member
// across its post, and the per-member LS-5c terminate-wake runs under it
// (the wake's contract). pgid 0 (the boot session's group -- kproc + joey)
// is REFUSED, fan-out count 0: the boot group is never a tty-signal target
// (defense-in-depth; the seam's fg_pgid can never be 0 since acquisition
// copies a setsid'd leader's pgid). Returns the count of members posted.
// Implemented in kernel/proc.c (needs the static g_proc_table_lock).
int notes_post_pgrp(u32 pgid, const char *name, u32 arg);

// The single-Proc sibling (PTY-1d): deliver `name` (synthetic) to the ALIVE
// Proc with `pid`, with the same one-lock-hold post + terminate-wake
// discipline. The tty seam's F13 second SIGHUP target (the controlling
// process -- the session leader -- when it is not in the foreground group)
// is the caller. Returns 1 if posted, 0 if no such ALIVE Proc.
// Implemented in kernel/proc.c.
int notes_post_pid(int pid, const char *name, u32 arg);

// =============================================================================
// LS-5c (ARCH 8.8.2): the terminate latches.
// =============================================================================
//
// One PROC_FLAG_*_TERMINATE_PENDING bit per terminate-default note (proc.h)
// caches "this note, queued and uncaught, ends the Proc at an EL0-return tail",
// so the death predicate reads it LOCK-FREE (the sleep path must never take
// q->lock -- the devnotes F3-close ABBA). Every arm and clear runs under
// p->notes->lock through notes_latch_write_locked: the post's arm, the drain of
// a class's last note, the disposition re-read, the self-managing mark, the
// tail's yield. A read that finds a latch commits the death by a lock-free swap
// (vote 35): PROC_FLAG_TERMINATE_COMMITTED, with the latch it acted on left
// armed. Every latch write refuses once that is set, so a handler installed
// after the read revokes nothing, and one installed before it clears the latch
// and the read is false. The RW-0 F4 caveat that stood here -- a handler
// installed after a latch-woken unwind left the thread living with an answer
// given for its death -- was that window.

// ARCH 8.8.3: a disposition just changed. Discards nothing: it sets the terminate
// and caught latches to what the queue says under the new disposition, then wakes
// and rouses as a post would. A queued stop whose default applies now is applied, if a
// thread lets it in (proc_job_stop_queued): true says that it was, and a caller past its
// tail's stop check must go back to it. The caller stored the disposition first and holds
// no lock (it takes q->lock, p->threads_lock and g_proc_table_lock). `p` is the caller's
// own, or one it pins.
bool notes_disposition_reread(struct Proc *p);

// Register/clear the async note handler (the SYS_NOTIFY body). Stores
// handler_va with RELEASE (pairs with the dispatcher's acquire, F9); clearing it
// resets a native table's caught rows; then notes_disposition_reread, so no stale
// latch is left behind a registered handler (which would *_INTR every future sleep
// of a surviving Proc) and none is missing behind a cleared one.
void notes_set_handler(struct Proc *p, u64 handler_va);

// Mark `p` self-managing (the SYS_NOTE_OPEN tail; wraps
// proc_mark_self_managing_notes) and clear the terminate latch -- both under
// q->lock, same serialization rationale as notes_set_handler.
void notes_mark_self_managing(struct Proc *p);

// SYS_NOTE_WAIT's forms, and the phenotype's rt_sigsuspend, rt_sigtimedwait, ppoll,
// pselect6 and rt_sigpending (ARCH 8.8.3). notes_wait_suspend always answers a negative
// errno. notes_wait_take answers 0 with the note in *out and where it came from in
// *direct, which notes_wait_untake takes back if the caller cannot hand the note over.
// notes_take_for_sigset is a Linux sigset as a take word: a signal with no note
// names nothing, and SIGKILL's note is nobody's to take. notes_sigset_for_take goes the
// other way, for a word that names rows.
//
// notes_wait_mask_begin puts a mask in place for one call that can also end some other
// way: 0 to go on, or -T_E_INTR when only the tail can act on what is queued. A queued
// default stop that the mask lets in is applied before a 0, and the caller's wait parks for
// it; so the caller holds no lock (g_proc_table_lock is taken). `forever`
// says the call has no timeout, so that re-issuing it loses nothing. notes_wait_mask_end
// takes the call's answer: anything but -T_E_INTR had no note to report, and puts the
// mask back at once. Neither does anything in a handler. notes_wait_pending answers a
// take word of what is queued for this thread and held.
s64  notes_wait_suspend(struct Thread *t, u64 mask);
s64  notes_wait_take(struct Thread *t, u64 take, s64 timeout_ns, struct Note *out,
                     int *direct);
void notes_wait_untake(struct Thread *t, int direct, const struct Note *n);
s64  notes_wait_mask_begin(struct Thread *t, u64 mask, bool forever);
void notes_wait_mask_end(struct Thread *t, s64 result);
u64  notes_wait_pending(struct Thread *t);
u64  notes_take_for_sigset(u64 set);
u64  notes_sigset_for_take(u64 take);
bool notes_take_word_valid(u64 take);

// The SYS_NOTED bodies. notes_noted_restore puts back the user context saved
// at delivery (NCONT): 0, or -1 when `t` is not in a handler. notes_noted_default
// takes the note's default action (NDFLT); its STOP and IGNORE dispositions
// return, but a STOP that another note's death goes before does not. notes_noted_break
// is NCONT with the promise of NINTR.
struct exception_context;
int notes_noted_restore(struct exception_context *ctx, struct Thread *t);
int notes_noted_break(struct exception_context *ctx, struct Thread *t);
int notes_noted_default(struct exception_context *ctx, struct Thread *t);

// The WIDENED #811 death predicate (ARCH 8.8.1 + 8.8.2): true iff `t`, on
// returning to its EL0-return tail now, will die there -- its Proc is
// group-terminating (group_exit_msg set), OR a terminate latch is armed for a
// family not masked for `t` (a masked thread defers: it neither unwinds nor
// terminates until it unmasks), OR a fatal note aimed at `t`, OR the Proc's
// death is committed. Reading true for a latch or an aimed note commits the
// death (ARCH 8.8.2): a handler installed after the read revokes nothing.
// LOCK-FREE (atomic loads, one compare-and-swap, the owner-read note_mask):
// callable from sleep/tsleep's register-then-observe under wait_lock/r->lock,
// from torpor's post-register check under its bucket's lock, and from the 9P
// client's reader-unwind decision. Replaces every direct group_exit_msg load at
// those sites.
bool thread_die_pending(struct Thread *t);

// ARCH 8.8.2 (vote 35): the note `p`'s committed death is by -- the one terminate
// latch the commit left armed -- or NULL when no death is committed. Lock-free.
const char *notes_death_committed(const struct Proc *p);

// Does `t` let in a note whose default ends `p`? Commits nothing: `t` may yet leave the note
// behind its own mask. Lock-free, for a caller that is not `t` and holds p->threads_lock.
bool notes_lets_a_fatal_in(struct Proc *p, const struct Thread *t);

// thread_die_pending's group-death leg alone, with the same holds (the exit
// close until forced, the kthread join): never a terminate latch. The
// predicate of sleep_death_only (DEBUG-FS-DESIGN §5g).
bool thread_group_death_pending(struct Thread *t);

// The same, or a death that some thread of the Proc has committed (ARCH 8.8.2). Commits none
// itself. The predicate of sleep_brief.
bool thread_death_decided(struct Thread *t);

// The EL0 fault arm's act on a death a page-in gave up for: thread_die_pending
// read true and the caller filtered group death, so a death is committed (ARCH
// 8.8.2), and this exits() with the note it names. The tail would defer it while
// a handler runs or the user SP is unusable, and the faulting instruction would
// re-execute into the same fault forever. Returns only when nothing is committed,
// which no true read leaves. Owner thread only.
void notes_fault_dying_latch(struct Thread *t);

// Can a death end this thread's sleeps? Not a kernel thread's (no death
// reaches kproc), not one inside an exit close until a kill forces it, and not
// loom_free's kthread join: a wait either one starts ends only when its event
// comes.
bool thread_death_reaches(struct Thread *t);

#ifdef KERNEL_TESTS
const char *notes_latch_note_name_for_test(u32 latch);

// The latch thread_die_pending would commit for `t` in `flags`, without
// committing: the per-family pairing, read apart from the commit.
u32 notes_latch_for_test(u32 flags, const struct Thread *t);

// item 11 (ARCH §8.8.3): the NON-death sibling of thread_die_pending. True iff a
// CAUGHT, deliverable note (a handler is installed OR the Proc self-manages its
// notes fd) of a family UNMASKED for `t` is queued -- so `t`'s caught-note-
// interruptible sleep should unwind SLEEP_NOTEINTR and return -T_E_INTR while
// LIVING (the note delivers at the EL0-return tail). LOCK-FREE, same shape as
// thread_die_pending; read only at the sleep sites' caught_ok arm, ALWAYS after
// the die-check (death wins). Disjoint from thread_die_pending: the caught
// latch and the terminate latch are never both set for one note. False unless
// `t`'s current syscall marked its wait interruptible (t->note_interruptible,
// ARCH 8.8.3's signal(7) amendment): every other wait rides the note out.
bool thread_caught_note_deliverable(struct Thread *t);

// ARCH 8.8.3: the sleep sites' unwind decision. True iff a family deliverable to
// `t` is claimed by `t` already, or designated to it by the posting walk (the
// designation becomes the claim), or is not yet claimed AND `t` claims it (a CAS
// on proc_flags' claim sub-field that also re-validates the caught bit, recorded
// in t->note_claim), so one caught note unwinds ONE interruptible sleeper -- as
// Linux interrupts one thread for a process-directed signal -- and every other
// sleeper re-parks. The claim holds until `t`'s next EL0-return tail, which
// releases it and walks the Proc again if its note is still queued. The sleep
// sites evaluate it LAST, only when every other unwind gate has passed.
bool thread_caught_note_claim(struct Thread *t);

// ARCH 8.8.3: the tail's last word on a call whose wait unwound with no handler run
// here. Re-issues it if nothing is left to report, and says so; clears the mark.
struct exception_context;
bool notes_call_settle(struct exception_context *ctx, struct Thread *t);
#endif // KERNEL_TESTS

// ARCH 8.8.3 (dec-2026-10-12-note-target): the posting walk's designation.
// thread_caught_wait_kind is the enum caught_wait of the wait `t` is entering
// (sleep_common/tsleep_common publish it under t->wait_lock). notes_handoff_
// target ends the designations that wait cannot honour, keeping only `keep`,
// and walks again for a family still queued; no lock held. notes_exit_drop_
// locked ends `t`'s claim and designation at its THREAD_EXITING commit, under
// t->proc->threads_lock.
u8   thread_caught_wait_kind(const struct Thread *t, bool caught_ok);
void notes_handoff_target(struct Thread *t, u16 keep);
void notes_exit_drop_locked(struct Thread *t);

// bug-2 (VIVARIUM 6.23): does `t` hold a PHENO_LINUX note handler that ESCAPED
// its frame -- siglongjmp'd to an ancestor sigsetjmp point without rt_sigreturn,
// so in_handler is stuck true and the N-3 re-entrancy guard would otherwise
// refuse every future caught-note delivery for the life of the guest? True iff
// in_handler is set, the Proc is PHENO_LINUX, and the current SP_EL0 (sp_el0,
// the caller's ctx->sp) has unwound AT OR ABOVE the pre-handler sp captured at
// delivery (note_saved_sp_el0). A live handler always runs BELOW that sp (the
// sigframe is pushed below it; nested/deep handlers only go lower), and a
// siglongjmp target must be an ANCESTOR frame ON THAT STACK (returned env is UB)
// -- older, hence higher -- so the discrimination is total for a single-stack
// guest, not a heuristic (the cross-stack swapcontext-to-a-higher-stack case is
// the documented F1 exception -- VIVARIUM 6.23 + the section-9 DEGRADED row).
// Both operands are the SP_EL0 bank. PURE: the caller clears in_handler on true.
// LOAD-BEARING: sigaltstack(132) stays ENOSYS (else an alt-stack handler runs at
// an unrelated sp and the compare is meaningless).
bool thread_note_handler_escaped(const struct Thread *t, u64 sp_el0);

// 11b-9p (item 11): does `p`'s reader handle -T_E_INTR? A caught-note wait unwind
// returns EINTR to userspace, and a reader that does not expect it breaks (the
// native ut $(cmd) capture, 11b-core's build bug). A Proc whose table governs has
// said which notes it expects (ARCH 8.8.3): the latch reads the row, so only a
// caught row's note unwinds. Every other Proc has said nothing, and its opted-in
// sleep degrades to death-only (the note delivers late, as before item 11).
bool proc_caught_note_eintr_ready(struct Proc *p);

// ARCH 8.8.3: the caught-note unwind decision, all but the wait's own condition
// (a wake that carries data wins, so a caller tests `!cond` first): `t`'s reader
// handles EINTR, and `t` holds or takes the claim -- last, because a claim is taken
// only by a sleeper that then unwinds. The sleep primitives' four caught arms
// ask it, and so does a wait loop whose sleep a producer can keep satisfied
// (poll's verdict), so the rule has one spelling. A caller that sees true
// RETURNS -T_E_INTR; it never sleeps again in the same call, where its own claim
// would unwind every sleep at once. A call that NINTR promised not to wait
// (NOTE_BREAK_NOW) unwinds here too, with no note and no claim.
bool thread_caught_note_unwinds(struct Thread *t);

// What a system call's entry makes of Thread.note_break: the promise is this call's.
static inline u8 notes_break_enter(u8 was) {
    return (u8)((was & NOTE_BREAK_SAVED) | ((was & NOTE_BREAK_NEXT) ? NOTE_BREAK_NOW : 0u));
}

// =============================================================================
// Synthetic posters — kernel-internal callers (proc.c::exits, pipe.c write
// path). These wrap notes_post with the appropriate canonical name + arg
// packing + synthetic=true.
// =============================================================================

// Post the `child_exit` note to `parent` (a child of `parent` exited; arg
// packs `(child_pid << 16) | (status & 0xffff)`). Tolerant of NULL parent
// (no-op if exits has no parent — the init-Proc edge case). Tolerant of
// queue-full via coalesce: a queue that already holds a `child_exit` near
// the threshold has its head-of-bucket arg overwritten with the latest
// (child_pid, status); the parent still observes "a child exited" but may
// have to wait_pid() through the others in a loop.
void notes_post_child_exit(struct Proc *parent, int child_pid, int status);

// Post the `pipe` note to `writer` (a Proc that just write()d to a closed
// pipe). The kernel's write path also returns -EPIPE; the note is the
// signal-equivalent. Tolerant of queue-full via coalesce.
void notes_post_pipe(struct Proc *writer);

// =============================================================================
// Bring-up
// =============================================================================

// The last leg of every EL0-return tail (vectors.S), after the die and stop
// checks: delivers the deliverable notes before the thread re-enters EL0.
void notes_deliver_at_el0_return(struct exception_context *ctx);

// A death ends the delivery it came upon: gives back what that held off (Thread.note_holds_copies).
void notes_let_copies(struct Thread *t);

#ifdef KERNEL_TESTS
// The in-kernel tests' reach into notes.c (.claude/rules/kernel-code.md,
// "Cross-file declarations"): hooks compiled only with the tests, and
// functions that are static in a production build (VISIBLE_IF_KERNEL_TESTS).
const char *notes_known_name_for_test(u32 i);
u32 notes_name_terminate_latch_for_test(const char *name);
void notes_release_claims_for_test(struct Thread *t);
const char *notes_snare_death_name_for_test(u32 i);
int notes_tail_candidate_for_test(struct Proc *p, struct Thread *t, struct Note *out,
                                  int *direct);
int notes_tail_consume_for_test(struct Proc *p, struct Thread *t, int direct,
                                struct Note *out);
void notes_tail_unconsume_for_test(struct Proc *p, struct Thread *t, int direct,
                                   const struct Note *n);
u64  notes_interrupted_mask_for_test(const struct Thread *t);
void notes_handler_mask_enter_for_test(struct Thread *t, u64 handler_mask);
// How many held copies off as the last handler's frame was begun, itself among them.
u32 notes_frame_holds_for_test(void);
void notes_handler_resets_for_test(struct Proc *p, u32 sn);   // an enum viv_signote
#endif // KERNEL_TESTS

#endif  // THYLACINE_NOTES_H
