// P6-pouch-signals-impl (sub-chunk 13a): kernel notes substrate.
//
// Per ARCH §7.6.1-§7.6.8 (binding design at 237f096) and the API in
// <thylacine/notes.h>. The queue is the truth; the fd is a view (devnotes);
// the async-handler path is a parallel consumer; mutual exclusion across
// the two paths is enforced by the queue lock.
//
// Mechanism — the queue is a fixed-size ring of NOTE_RING_SLOTS entries, of which
// a post may fill NOTE_QUEUE_DEPTH.
// notes_post enqueues (under lock); the EL0-return-tail dispatch and
// devnotes_read each dequeue (under lock). When the queue becomes non-
// empty, the post path wakes the devnotes_read Rendez AND walks the
// SYS_POLL poll_waiter_list. The two consumers race; the queue lock
// serializes the consume.
//
// Coalesce policy — kernel-synthetic posters (notes_post_child_exit on
// exits(), notes_post_pipe on write-to-closed) call notes_post with
// synthetic=true. When the queue count is >= NOTE_COALESCE_THRESHOLD, a
// same-name same-source already-queued entry has its arg overwritten with
// the new value (the last child_exit arg wins). Userspace SYS_POSTNOTE
// passes synthetic=false; queue-full returns -EAGAIN, which the syscall
// surface translates to flat -1.

#include <thylacine/notes.h>

#include <thylacine/addrspace.h>
#include <thylacine/context.h>      // #96: fp_save_area / fp_restore_area
#include <thylacine/errno.h>
#include <thylacine/extinction.h>
#include <thylacine/poll.h>
#include <thylacine/proc.h>
#include <thylacine/rendez.h>
#include <thylacine/spinlock.h>
#include <thylacine/syscall.h>     // SYS_NOTE_DISPOSE's flags, SYS_NOTE_WAIT's take word
#include <thylacine/thread.h>
#include <thylacine/types.h>
#include <thylacine/visibility.h>
#include <thylacine/vivarium.h>     // V-6b: the Linux signal disposition decode

#include "../arch/arm64/timer.h"
#include "../mm/slub.h"

// ---------------------------------------------------------------------------
// Name validation + NOTE_BIT_* lookup.
// ---------------------------------------------------------------------------
//
// The v1.0 supported set is a closed table. notes_name_to_bit returns the
// NOTE_BIT_* index for a supported name, or -1 for an unsupported / bogus
// name. notes_name_is_kill is a fast-path predicate the EL0-return-tail
// dispatch uses to recognize the non-catchable note (N-4).
//
// We accept input names ONLY from the closed v1.0 set. SYS_POSTNOTE rejects
// anything else with -EINVAL (per ARCH §7.6.5; `alarm` has no note yet);
// kernel-synthetic posters only call with the known names (child_exit, pipe).

// #15: `dfl` is the third column. notes_default_action (the NDFLT arm) and
// notes_name_terminate_latch (the EL0-tail uncaught TERMINATE arm) both read
// it, so those two can no longer drift apart. The alternative considered and
// rejected was a tty:susp special case in the NDFLT arm: it would have fixed
// ^Z and left the identical asymmetry waiting for the next non-terminating
// note (#95's `terminate` is already queued, so there WILL be a next one).
//
// THE UNIFICATION IS PARTIAL -- do not read this table as the single source of
// truth it is trying to become (audit #15 F5). Two deciders still sit outside
// it:
//   the uncaught STOP -- job_stop_cb (kernel/proc.c), reached from
//     pts_tty_signal's TTY_SIG_TSTP arm with tty:susp and from
//     proc_job_read_behind with tty:ttin, routes an uncaught one to
//     proc_job_stop_one_locked by hardcoded control flow and never calls
//     notes_default_action. Set such a row to TERMINATE and an uncaught one
//     still STOPS while a caught one NDFLTs to death.
//   the uncaught IGNORE -- there is no reader. notes_deliver_at_el0_return's
//     handler_va == 0 branch leaves a non-terminate-class note QUEUED for the
//     fd-read path, which is retention, not the ignore this column names.
// Folding job_stop_cb onto the column is owed; until then, changing a `dfl`
// value obliges you to check both sites by hand.
// `death_sig` is the POSIX signal a death by the note records (notes.h
// notes_death_signal): non-zero exactly on the TERMINATE rows, which the
// note-table unit test pins, so a row cannot kill without a signal to report.
struct note_name_entry {
    const char       *name;
    u32               bit;
    enum note_default dfl;
    int               death_sig;
};

static const struct note_name_entry g_known_notes[] = {
    { "interrupt",  NOTE_BIT_INTERRUPT,  NOTE_DFL_TERMINATE, NOTE_SIG_INT  },
    { "kill",       NOTE_BIT_KILL,       NOTE_DFL_TERMINATE, NOTE_SIG_KILL },
    { "pipe",       NOTE_BIT_PIPE,       NOTE_DFL_TERMINATE, NOTE_SIG_PIPE },
    // SIGTERM's own note (operator vote 2026-10-13): Pouch used to send SIGTERM
    // as `interrupt`, so a death by it read back as SIGINT and a Proc could not
    // ignore Ctrl-C without ignoring SIGTERM too. Userspace-postable.
    { NOTE_NAME_TERM, NOTE_BIT_TERM,     NOTE_DFL_TERMINATE, NOTE_SIG_TERM },
    // SIGUSR1's and SIGUSR2's (operator vote 2026-11-02): a program's own, and
    // terminating until it says otherwise, as POSIX has them.
    { NOTE_NAME_USR1, NOTE_BIT_USR1,     NOTE_DFL_TERMINATE, NOTE_SIG_USR1 },
    { NOTE_NAME_USR2, NOTE_BIT_USR2,     NOTE_DFL_TERMINATE, NOTE_SIG_USR2 },
    // SIGCHLD's POSIX default is ignore. Before #15 an NDFLT from a
    // child_exit handler killed the Proc; pouch worked around the kernel by
    // spelling this default NCONT instead (patches 0007/0021), which is why
    // no shipping program ever hit it.
    { "child_exit", NOTE_BIT_CHILD_EXIT, NOTE_DFL_IGNORE,    0             },
    // PTY-1b: the tty:* family (kernel-synthetic-POST + catchable; ONE
    // family mask bit, the SNARE per-kind-masking-is-v1.x precedent).
    // notes_post's tty-prefix gate is the ONLY thing keeping userspace
    // posters out of these entries -- load-bearing, unlike the snare
    // future-proofing (snare:* is not in this table at v1.0).
    //
    // The family spans all three dispositions, which is exactly why the
    // per-note column exists: winch/cont ignore, susp/ttin stop, quit/hup
    // terminate. tty:cont is IGNORE because the resume is the KERNEL's side
    // effect (proc_job_resume_one_locked, already done by the time anyone
    // sees the note) -- there is nothing left for the default to do.
    { NOTE_NAME_TTY_WINCH, NOTE_BIT_TTY, NOTE_DFL_IGNORE,    0             },
    { NOTE_NAME_TTY_SUSP,  NOTE_BIT_TTY, NOTE_DFL_STOP,      0             },
    { NOTE_NAME_TTY_TTIN,  NOTE_BIT_TTY, NOTE_DFL_STOP,      0             },
    { NOTE_NAME_TTY_CONT,  NOTE_BIT_TTY, NOTE_DFL_IGNORE,    0             },
    { NOTE_NAME_TTY_QUIT,  NOTE_BIT_TTY, NOTE_DFL_TERMINATE, NOTE_SIG_QUIT },
    { NOTE_NAME_TTY_HUP,   NOTE_BIT_TTY, NOTE_DFL_TERMINATE, NOTE_SIG_HUP  },
    // IM-1: the trusted-path note. Kernel-synthetic-POST (notes_post's
    // exact-name gate is the ONLY thing keeping userspace posters out of
    // this row -- load-bearing, like the tty prefix gate), catchable,
    // IGNORE by default: it is delivered to the TCB (corvus), and a note
    // the TCB does not happen to be reading must never terminate it.
    { NOTE_NAME_SAK,       NOTE_BIT_SAK, NOTE_DFL_IGNORE,    0             },
    // A process's own word to one of its threads (vote 227). notes_direct_bit alone
    // admits it: a post to a process is refused by notes_name_user_postable.
    { NOTE_NAME_THREADINT, NOTE_BIT_THREADINT, NOTE_DFL_IGNORE, 0          },
};
#define NOTE_NUM_KNOWN  (sizeof(g_known_notes) / sizeof(g_known_notes[0]))

// The snare:* family is not in g_known_notes -- no snare note is ever queued;
// proc_fault_terminate kills at the fault -- so the signals its deaths record
// sit in their own rows.
struct note_death_entry {
    const char *name;
    int         death_sig;
};

static const struct note_death_entry g_snare_deaths[] = {
    { NOTE_NAME_SNARE_SEGV,  NOTE_SIG_SEGV },
    { NOTE_NAME_SNARE_BUS,   NOTE_SIG_BUS  },
    { NOTE_NAME_SNARE_ALIGN, NOTE_SIG_BUS  },
    { NOTE_NAME_SNARE_BTI,   NOTE_SIG_ILL  },
    { NOTE_NAME_SNARE_BRK,   NOTE_SIG_TRAP },
    { NOTE_NAME_SNARE_ILL,   NOTE_SIG_ILL  },
    { NOTE_NAME_SNARE_FPE,   NOTE_SIG_FPE  },
    { NOTE_NAME_SNARE_ABORT, NOTE_SIG_ABRT },
};
#define NOTE_NUM_SNARE_DEATHS  (sizeof(g_snare_deaths) / sizeof(g_snare_deaths[0]))

// The phenotype translates Linux signals to these notes and back through its own
// table (vivarium.h); the numbers it uses must be the ones a death reports.
_Static_assert(NOTE_SIG_HUP  == VIV_SIGHUP  && NOTE_SIG_INT  == VIV_SIGINT  &&
               NOTE_SIG_QUIT == VIV_SIGQUIT && NOTE_SIG_ILL  == VIV_SIGILL  &&
               NOTE_SIG_ABRT == VIV_SIGABRT && NOTE_SIG_BUS  == VIV_SIGBUS  &&
               NOTE_SIG_FPE  == VIV_SIGFPE  && NOTE_SIG_KILL == VIV_SIGKILL &&
               NOTE_SIG_SEGV == VIV_SIGSEGV && NOTE_SIG_PIPE == VIV_SIGPIPE &&
               NOTE_SIG_TERM == VIV_SIGTERM && NOTE_SIG_USR1 == VIV_SIGUSR1 &&
               NOTE_SIG_USR2 == VIV_SIGUSR2,
               "NOTE_SIG_* must be the Linux aarch64 numbers vivarium.h names");

// strncmp-style name compare bounded by NOTE_NAME_MAX (so we don't read
// past the in-kernel buffer if the input lacks the NUL).
static int notes_name_eq(const char *a, const char *b) {
    for (u32 i = 0; i < NOTE_NAME_MAX; i++) {
        if (a[i] != b[i]) return 0;
        if (a[i] == 0)    return 1;
    }
    return 0;     // ran off the end without NUL — caller's bug
}

// Returns -1 if `name` is not in the v1.0 supported set; otherwise the
// NOTE_BIT_* index.
static int notes_name_to_bit(const char *name) {
    for (u32 i = 0; i < NOTE_NUM_KNOWN; i++) {
        if (notes_name_eq(name, g_known_notes[i].name)) {
            return (int)g_known_notes[i].bit;
        }
    }
    return -1;
}

// #15: the note's default action. Contract in <thylacine/notes.h>.
VISIBLE_IF_KERNEL_TESTS
enum note_default notes_default_action(const char *name) {
    if (!name) return NOTE_DFL_TERMINATE;
    for (u32 i = 0; i < NOTE_NUM_KNOWN; i++) {
        if (notes_name_eq(name, g_known_notes[i].name)) {
            return g_known_notes[i].dfl;
        }
    }
    return NOTE_DFL_TERMINATE;
}

const char *notes_stop_name(u32 i) {
    for (u32 k = 0; k < NOTE_NUM_KNOWN; k++)
        if (g_known_notes[k].dfl == NOTE_DFL_STOP && i-- == 0) return g_known_notes[k].name;
    return NULL;
}

u32 notes_stop_bit(const char *name) {
    if (!name) return 0;
    const char *stop;
    for (u32 i = 0; (stop = notes_stop_name(i)) != NULL; i++)
        if (notes_name_eq(name, stop)) return 1u << i;
    return 0;
}

u8 notes_stop_signal(const char *name) {
    return notes_name_eq(name, NOTE_NAME_TTY_TTIN) ? NOTE_SIG_TTIN : NOTE_SIG_TSTP;
}

// The signal a death by `name` records. Contract in <thylacine/notes.h>.
int notes_death_signal(const char *name) {
    if (!name) return 0;
    for (u32 i = 0; i < NOTE_NUM_KNOWN; i++) {
        if (notes_name_eq(name, g_known_notes[i].name)) {
            return g_known_notes[i].death_sig;
        }
    }
    for (u32 i = 0; i < NOTE_NUM_SNARE_DEATHS; i++) {
        if (notes_name_eq(name, g_snare_deaths[i].name)) {
            return g_snare_deaths[i].death_sig;
        }
    }
    return 0;
}

// The snare deaths a Proc may choose for itself (operator vote 2026-10-14): the
// five the phenotype's kill already ends its caller with, so both phenotypes
// spell a self-directed fault signal one way (notes.self_death_snare pins the
// two sets equal). align and bti share SIGBUS and SIGILL with bus and ill, and
// no signal names brk to the phenotype, so those three stay the kernel's.
static const char *const g_self_death_snares[] = {
    NOTE_NAME_SNARE_SEGV, NOTE_NAME_SNARE_BUS, NOTE_NAME_SNARE_ILL,
    NOTE_NAME_SNARE_FPE,  NOTE_NAME_SNARE_ABORT,
};
#define NOTE_NUM_SELF_DEATH_SNARES \
    (sizeof(g_self_death_snares) / sizeof(g_self_death_snares[0]))

// Contract in <thylacine/notes.h>.
const char *notes_self_death_snare(const char *name) {
    if (!name) return NULL;
    for (u32 i = 0; i < NOTE_NUM_SELF_DEATH_SNARES; i++) {
        if (notes_name_eq(name, g_self_death_snares[i])) {
            return g_self_death_snares[i];
        }
    }
    return NULL;
}

// P6 hardening #3a (scripture e45a571 -- docs/ERRORS.md): the `snare:`
// prefix is RESERVED for kernel-synthetic posts (the fault-note family
// kept in <thylacine/notes.h> NOTE_NAME_SNARE_*). Userspace SYS_POSTNOTE
// MUST NOT be able to fake a fault note in any Proc's queue. Returns 1
// if `name` starts with "snare:" (bounded read; NOTE_NAME_MAX-safe),
// 0 otherwise.
//
// notes_post enforces the gate explicitly so the rejection survives a
// future supported-set extension (today snare:* isn't in g_known_notes
// so notes_name_to_bit already rejects; the explicit prefix check
// future-proofs against that path being relaxed).
// PTY-1b (round-1 F4): the tty:* prefix is likewise kernel-synthetic-only
// on the POST axis -- but UNLIKE snare:*, the tty names ARE in
// g_known_notes (deliverable + catchable), so this prefix gate is the ONLY
// barrier keeping a userspace SYS_POSTNOTE out of them. Load-bearing:
// without it, `tty:cont` is postable via the ordinary parent-only note
// path (no CAP_DEBUG), letting an unprivileged parent resume a
// debugger-stopped child once the PTY-1f stop machinery reads cont -- the
// I-39 leak the design closes.
static int notes_name_has_tty_prefix(const char *name) {
    static const char prefix[] = "tty:";
    _Static_assert(sizeof(prefix) <= NOTE_NAME_MAX,
                   "tty: prefix must be shorter than NOTE_NAME_MAX so the "
                   "bounded compare below terminates within the name buffer");
    for (u32 i = 0; i + 1 < sizeof(prefix); i++) {
        if (name[i] == '\0') return 0;
        if (name[i] != prefix[i]) return 0;
    }
    return 1;
}

static int notes_name_has_snare_prefix(const char *name) {
    static const char prefix[] = "snare:";
    // F5 audit close: use sizeof(prefix) - 1 directly as the
    // _Static_assert operand. ISO C11 §6.6 requires integer constant
    // expressions for _Static_assert; `static const u32 plen = ...`
    // is accepted by clang as a GNU extension but isn't a constant
    // expression per the standard. sizeof IS.
    _Static_assert(sizeof(prefix) - 1 < NOTE_NAME_MAX,
                   "snare: prefix must be shorter than NOTE_NAME_MAX so the "
                   "bounded compare cannot read past the in-kernel name buffer");
    for (u32 i = 0; i < sizeof(prefix) - 1; i++) {
        // Defense-in-depth: if `name` is shorter than the prefix and
        // NUL-terminates early, the mismatch on the NUL returns 0
        // (not a snare:* note).
        if (name[i] != prefix[i]) return 0;
    }
    return 1;
}

// Contract in <thylacine/notes.h>. The three kernel-synthetic-only families
// (their reasons sit on the prefix helpers above and on NOTE_NAME_SAK) and the
// supported set: notes_post asks this of every userspace post, and
// SYS_POSTNOTE's cross arm asks it before it looks for the target.
bool notes_name_user_postable(const char *name) {
    if (!name) return false;
    if (notes_name_has_snare_prefix(name)) return false;
    if (notes_name_has_tty_prefix(name)) return false;
    if (notes_name_eq(name, NOTE_NAME_SAK)) return false;
    if (notes_name_eq(name, NOTE_NAME_THREADINT)) return false;
    return notes_name_to_bit(name) >= 0;
}

// F10 audit close: return the canonical string-literal pointer for a
// supported note name. The literal lives for the program's lifetime
// (read-only data section), so it's safe to capture by reference into
// p->exit_msg without a per-Proc copy buffer. Returns NULL if the input
// doesn't match a supported name (caller passes "unknown" then).
static const char *notes_canonical_name_ptr(const char *name) {
    for (u32 i = 0; i < NOTE_NUM_KNOWN; i++) {
        if (notes_name_eq(name, g_known_notes[i].name)) {
            return g_known_notes[i].name;
        }
    }
    return NULL;
}

// Bounded strncpy for the in-kernel note name buffer. Always NUL-
// terminates within NOTE_NAME_MAX. Caller has already validated the
// source is short enough.
static void notes_name_copy(char *dst, const char *src) {
    u32 i = 0;
    for (; i < NOTE_NAME_MAX - 1; i++) {
        dst[i] = src[i];
        if (src[i] == 0) break;
    }
    for (; i < NOTE_NAME_MAX; i++) {
        dst[i] = 0;
    }
}

// ---------------------------------------------------------------------------
// Lifecycle.
// ---------------------------------------------------------------------------

// Initialize a NoteQueue in place, for notes_queue_alloc.
static void notes_queue_init(struct NoteQueue *q) {
    spin_lock_init(&q->lock);
    q->head = 0;
    q->tail = 0;
    q->count = 0;
    q->_pad = 0;
    for (u32 i = 0; i < NOTE_RING_SLOTS; i++) {
        for (u32 j = 0; j < NOTE_NAME_MAX; j++) q->ring[i].name[j] = 0;
        q->ring[i].arg = 0;
        q->ring[i].sender_pid = 0;
        q->ring[i].timestamp_ns = 0;
    }
    poll_waiter_list_init(&q->poll_list);
    poll_owed_init(&q->owed, &q->poll_list);
}

struct NoteQueue *notes_queue_alloc(void) {
    struct NoteQueue *q = kmalloc(sizeof(*q), KP_ZERO);
    if (!q) return NULL;
    notes_queue_init(q);
    return q;
}

void notes_queue_free(struct NoteQueue *q) {
    if (!q) return;
    // Defense-in-depth: at free time the queue MUST be quiescent — no
    // registered poll_waiter and no walk's bookmark. proc_free's calling
    // sequence guarantees this (ZOMBIE state set, all Threads EXITING,
    // handles closed, the bookmarks waited out); a violation here would
    // be a serious lifecycle bug.
    if (q->poll_list.head != NULL) {
        extinction("notes_queue_free: poll_waiter still registered on "
                   "q->poll_list (poll caller leaked a hook?)");
    }
    kfree(q);
}

// ---------------------------------------------------------------------------
// Post + dequeue.
// ---------------------------------------------------------------------------

// Find an already-queued same-name same-source entry in [head, tail).
// Returns its ring index (>= 0) or -1 if not found. Caller MUST hold
// q->lock. Used only by the coalesce path (kernel-synthetic posters).
static int notes_find_locked(struct NoteQueue *q, const char *name,
                             u32 sender_pid) {
    u32 idx = q->head;
    for (u32 n = 0; n < q->count; n++) {
        if (q->ring[idx].sender_pid == sender_pid &&
            notes_name_eq(q->ring[idx].name, name)) {
            return (int)idx;
        }
        idx = (idx + 1) % NOTE_RING_SLOTS;
    }
    return -1;
}

// LS-5c (P3-terminate, ARCH 8.8.2): arm the terminate latch when an
// `interrupt` lands in the queue of a Proc whose LS-5b disposition is
// terminate -- no async handler, not self-managing. Caller MUST hold q->lock.
// ALL latch writes are q->lock-serialized (this arm vs the clears in
// notes_set_handler / notes_mark_self_managing / notes_drain_intr_locked) --
// without that, a concurrent SYS_NOTIFY could store its handler and clear
// the latch BETWEEN this function's handler check and its set, stranding a
// stale armed latch behind a registered handler, which would *_INTR every
// future sleep of a surviving Proc. Masks are deliberately NOT consulted:
// they are per-Thread, and both the lock-free sleep predicate
// (thread_die_pending) and the EL0-return tail apply the observing thread's
// own mask. RELEASE pairs with the lock-free acquire reads.
//
// kproc guard: in-kernel tests post notes to kproc's queue via the boot
// thread (devnotes is stateless -- a notes fd reads the CALLER's queue), and
// kproc never registers a handler nor opens a notes fd, so without the guard
// a test's interrupt post would arm kproc and every subsequent kernel-thread
// sleep would return *_INTR; kproc threads also never EL0-return, so the
// latch could never be consumed.
// PTY-1b: the terminate class -- names whose UNCAUGHT default disposition
// is process termination at the EL0-return tail (the LS-5 interrupt pattern
// generalized: interrupt == SIGINT, tty:quit == SIGQUIT, tty:hup == SIGHUP).
// The default of tty:susp and tty:ttin is STOP -- applied at POST time by
// job_stop_cb (PTY-1f) when a thread has the family unmasked, or by the EL0 tail's stop
// consumer when the note had to be QUEUED (every thread masked, or no thread
// yet). Either way it deliberately has NO latch here: the latch is the
// TERMINATE class's lock-free die predicate (it turns every sleep into
// SLEEP_INTR so the Proc reaches the tail and dies), and a STOP has nothing
// to say to a sleeper -- and tty:winch /
// tty:cont are informational (queue for the fd-read path, no default
// action -- the child_exit shape; #237 moved pipe OUT of this shape into
// TERMINATE). Returns the class's LATCH flag
// (PROC_FLAG_INTR_TERMINATE_PENDING for interrupt,
// PROC_FLAG_QUIT_ / PROC_FLAG_HUP_TERMINATE_PENDING for tty:quit and tty:hup, and #237's
// PROC_FLAG_PIPE_TERMINATE_PENDING for pipe -- each latch pairs
// with ITS OWN family mask bit in the lock-free die predicate), or 0 for a
// non-terminate name.
// #15 rewrote the CLASS test (is-this-terminate?) to read g_known_notes' `dfl`
// column instead of re-listing tty:quit / tty:hup by literal here, so a new
// terminate note in an EXISTING family needs no edit. The FAMILY->flag arm
// below is separate: a new terminate FAMILY still adds a case (as #237's pipe
// row did -- TERMINATE in the table catches its class for free, but NOTE_BIT_-
// PIPE had no prior latch, so its bit->flag line was added).
//
// A latch is per family (one flag for interrupt, one for term, ...), except the
// tty family, which latches per note (tty:quit, tty:hup): the latch a committed
// death leaves armed names the note it dies of (ARCH 8.8.2), and those two die
// with different signals. notes_drain_intr_locked clears a latch when the last
// note sharing it is consumed.
//
// ONE terminate-class note deliberately yields NO latch, a load-bearing
// omission rather than an oversight:
//   `kill` -- non-catchable (N-4); the EL0-tail kill branch terminates it
//     before the latch machinery is consulted at all, so a latch would be
//     dead weight.
//
// `pipe` USED to be a second such omission -- the EL0-tail uncaught arm never
// default-terminated on it, contradicting docs/reference/83-pouch-signals.md
// and ARCHITECTURE.md's `pipe` row (#15 named the gap but preserved it, since
// giving `pipe` a latch newly kills native programs that write to a closed
// pipe). #237 closes it: `pipe` now gets PROC_FLAG_PIPE_TERMINATE_PENDING
// below, and the newly-exposed native runtimes (libthyla-rs / libt / the Go
// rt0) mask NOTE_BIT_PIPE at startup so their default stays EPIPE-not-death;
// an unmasked write-to-closed-pipe now default-terminates, making the I-19
// `pipe`=TERMINATE claim finally true.
static u32 notes_name_terminate_latch(const char *name) {
    if (notes_default_action(name) != NOTE_DFL_TERMINATE) return 0;
    int bit = notes_name_to_bit(name);
    if (bit == (int)NOTE_BIT_INTERRUPT)
        return PROC_FLAG_INTR_TERMINATE_PENDING;
    if (bit == (int)NOTE_BIT_TTY) {
        if (notes_name_eq(name, NOTE_NAME_TTY_QUIT)) return PROC_FLAG_QUIT_TERMINATE_PENDING;
        if (notes_name_eq(name, NOTE_NAME_TTY_HUP))  return PROC_FLAG_HUP_TERMINATE_PENDING;
        return 0;
    }
    if (bit == (int)NOTE_BIT_PIPE)
        return PROC_FLAG_PIPE_TERMINATE_PENDING;
    if (bit == (int)NOTE_BIT_TERM)
        return PROC_FLAG_TERM_TERMINATE_PENDING;
    if (bit == (int)NOTE_BIT_USR1)
        return PROC_FLAG_USR1_TERMINATE_PENDING;
    if (bit == (int)NOTE_BIT_USR2)
        return PROC_FLAG_USR2_TERMINATE_PENDING;
    return 0;
}

// ARCH 8.8.2 (vote 35): the note a terminate latch stands for. Each latch is
// armed by one terminate-default note (the tty family latches per note), so the
// one latch a commit leaves armed names the death (notes_death_committed).
static const char *notes_latch_note_name(u32 latch) {
    switch (latch) {
    case PROC_FLAG_INTR_TERMINATE_PENDING: return notes_canonical_name_ptr(NOTE_NAME_INTERRUPT);
    case PROC_FLAG_QUIT_TERMINATE_PENDING: return notes_canonical_name_ptr(NOTE_NAME_TTY_QUIT);
    case PROC_FLAG_HUP_TERMINATE_PENDING:  return notes_canonical_name_ptr(NOTE_NAME_TTY_HUP);
    case PROC_FLAG_PIPE_TERMINATE_PENDING: return notes_canonical_name_ptr(NOTE_NAME_PIPE);
    case PROC_FLAG_TERM_TERMINATE_PENDING: return notes_canonical_name_ptr(NOTE_NAME_TERM);
    case PROC_FLAG_USR1_TERMINATE_PENDING: return notes_canonical_name_ptr(NOTE_NAME_USR1);
    case PROC_FLAG_USR2_TERMINATE_PENDING: return notes_canonical_name_ptr(NOTE_NAME_USR2);
    default:                               return NULL;
    }
}

// Every terminate-latch arm and clear, under q->lock. A committed death freezes
// the latches, because the one it left armed names its note; the commit holds no
// lock, so this write is a compare-and-swap that refuses once it sees it. False
// when the death is committed.
static bool notes_latch_write_locked(struct Proc *p, u32 clear, u32 set) {
    u32 old = __atomic_load_n(&p->proc_flags, __ATOMIC_ACQUIRE);
    for (;;) {
        if (old & PROC_FLAG_TERMINATE_COMMITTED) return false;
        u32 nw = (old & ~clear) | set;
        if (nw == old) return true;
        if (__atomic_compare_exchange_n(&p->proc_flags, &old, nw, false,
                                        __ATOMIC_RELEASE, __ATOMIC_ACQUIRE))
            return true;
    }
}

const char *notes_death_committed(const struct Proc *p) {
    if (!p) return NULL;
    u32 f = __atomic_load_n(&p->proc_flags, __ATOMIC_ACQUIRE);
    if (!(f & PROC_FLAG_TERMINATE_COMMITTED)) return NULL;
    const char *name = notes_latch_note_name(f & PROC_FLAG_TERMINATE_PENDING_MASK);
    if (!name) extinction("notes: a committed death names no note");
    return name;
}

#ifdef KERNEL_TESTS
const char *notes_latch_note_name_for_test(u32 latch) { return notes_latch_note_name(latch); }
#endif

#ifdef KERNEL_TESTS
// Test support: lets the #15 table test assert that the EL0-tail uncaught arm
// and the NDFLT arm read the SAME `dfl` column -- the two used to be
// independent lists, and a future edit that re-splits them fails there.
u32 notes_name_terminate_latch_for_test(const char *name) {
    return notes_name_terminate_latch(name);
}

// The note-table test walks both tables through these, so a row added to either
// is checked without anyone extending a list. NULL past the last row.
const char *notes_known_name_for_test(u32 i) {
    return i < NOTE_NUM_KNOWN ? g_known_notes[i].name : NULL;
}
const char *notes_snare_death_name_for_test(u32 i) {
    return i < NOTE_NUM_SNARE_DEATHS ? g_snare_deaths[i].name : NULL;
}
#endif

// ARCH 8.8.3: is this Proc's disposition per note, in its table? A Linux Proc's
// always is, and a native Proc's is from its first SYS_NOTE_DISPOSE. Everything
// else is Plan 9's: a handler catches every note. Takes an arbitrary Proc: both
// words are single-copy-atomic, and an exec racing this reads as either image's
// answer, the latitude the table's readers have below.
bool notes_table_governs(const struct Proc *p) {
    return __atomic_load_n(&p->phenotype, __ATOMIC_ACQUIRE) == PHENO_LINUX ||
           (__atomic_load_n(&p->proc_flags, __ATOMIC_ACQUIRE) & PROC_FLAG_NOTE_TABLE) != 0;
}

// A native row holds a token, and the write's gate (a handler or a notes fd) says
// nothing after the write: a fork leaves the notes fd's mark behind, and a peer's
// SYS_NOTIFY(0) can cross a dispose that passed it. A token with nobody to take
// the note reads as the default, or no signal could ever end the Proc. A guest's
// row holds an address of its own, whatever its value.
static bool notes_row_has_taker(struct Proc *p, u64 row_handler) {
    return row_handler != VIV_NATIVE_CAUGHT ||
           __atomic_load_n(&p->phenotype, __ATOMIC_ACQUIRE) == PHENO_LINUX ||
           __atomic_load_n(&p->handler_va, __ATOMIC_ACQUIRE) != 0 ||
           proc_is_self_managing_notes(p);
}

// V-8 F2: does THIS Proc have a live handler for `name`? The `handler_va` test
// below answers that for a Proc no table governs, and answers it WRONG for one a
// table does: a Linux guest never calls SYS_NOTIFY -- its handler lives in the
// per-Proc sigtab and `handler_va` stays 0 (see the table branch in
// notes_deliver_at_el0_return, which sits above the handler_va branch for
// exactly this reason), and a native table's rows are per note where `handler_va`
// is all notes. So the "someone will catch this, do not treat it as uncaught"
// exemption never applied to a phenotyped Proc.
//
// Left unfixed that is a HANG, not a fidelity gap. The latch makes
// thread_die_pending() true for every unmasked thread, so every sleep()/tsleep()
// returns SLEEP_INTR at once. On the delivery SUCCESS path the latch is drained
// by notes_drain_intr_locked and it self-corrects -- but both frame-push failure
// returns (an sp too close to the bottom of the guest's mapped stack, or a
// faulting copy-out) leave the note queued AND the latch armed, and every
// EL0-return tail retries and fails identically. The guest then spins at 100%
// forever: it never runs its handler, never blocks, and never terminates.
//
// THIS IS A CROSS-Proc READER, AND IT ACTS ON `handler` ALONE (main#243 F2 --
// the load-bearing sentence, written where it bears the load). `p` is an
// arbitrary Proc -- notes_post's terminate latch and the ^Z fan reach here from
// another Proc's CPU -- and its sigtab may be mid-RESET on p's own thread (an
// exec) with no lock between us. vivarium.c's access discipline makes every
// field single-copy-atomic and zeroes `handler` FIRST, so the only inconsistent
// entry this can observe is {old live handler, fields already zero}. That is
// harmless HERE because the copy is discarded: the answer is "is there a live
// handler", not "what is it". A future cross-Proc reader that CONSUMES the
// copied fields (delivers, composes a mask) does not inherit this argument.
static bool notes_proc_has_live_handler(struct Proc *p, const char *name) {
    if (!notes_table_governs(p))
        return __atomic_load_n(&p->handler_va, __ATOMIC_ACQUIRE) != 0;

    const struct viv_sigtab *tab = __atomic_load_n(&p->sigtab, __ATOMIC_ACQUIRE);
    if (!tab) return false;                 // all-SIG_DFL: genuinely uncaught
    struct viv_ksigaction act;              // discarded -- see above
    return viv_sigtab_note_handler(tab, viv_signote_from_note_name(name), &act) &&
           notes_row_has_taker(p, act.handler);
}

// Would `name`'s DEFAULT action apply to this Proc -- i.e. does nothing
// intercept it? False when a native handler, a table's caught row, or a table's
// ignored row stands in the way.
//
// The ignore leg is why this is not just notes_proc_has_live_handler. That
// predicate serves notes_post's terminate latch, which runs BELOW the V-6b
// SIG_IGN drop -- an ignored note is already gone by then, so the latch never
// has to ask. A decider that runs INSTEAD of notes_post has no such upstream,
// and proc_tty_would_stop_locked is exactly that: its uncaught arm stops
// the Proc without ever generating a note, so the drop cannot run and the
// question has to be asked here.
bool notes_proc_default_applies(struct Proc *p, const char *name) {
    if (!p || !name) return true;
    if (notes_proc_has_live_handler(p, name)) return false;
    if (!notes_table_governs(p)) return true;

    const struct viv_sigtab *tab = __atomic_load_n(&p->sigtab, __ATOMIC_ACQUIRE);
    return !viv_sigtab_note_ignored(tab, viv_signote_from_note_name(name));
}

static void notes_arm_intr_terminate_locked(struct Proc *p, const char *name) {
    u32 latch = notes_name_terminate_latch(name);
    if (latch == 0) return;
    if (p == kproc()) return;
    if (notes_proc_has_live_handler(p, name)) return;
    if (proc_is_self_managing_notes(p)) return;
    (void)notes_latch_write_locked(p, 0, latch);
}

// The caught latch and its claim (proc.h, Proc.note_caught) carry literal masks
// because proc.h does not include notes.h; assert each equals NOTE_MASK_SUPPORTED
// shifted, so a new NOTE_BIT_* family (widening NOTE_MASK_SUPPORTED) can never
// silently outgrow them.
_Static_assert((NOTE_MASK_SUPPORTED << CAUGHT_LATCH_SHIFT) == CAUGHT_LATCH_MASK,
               "item 11: CAUGHT_LATCH_MASK must equal NOTE_MASK_SUPPORTED << SHIFT");
_Static_assert((NOTE_MASK_SUPPORTED << CAUGHT_CLAIM_SHIFT) == CAUGHT_CLAIM_MASK,
               "ARCH 8.8.3: CAUGHT_CLAIM_MASK must equal NOTE_MASK_SUPPORTED << SHIFT");
// A claim is released only through the claimant's own record of it, so a family
// that did not fit Thread.note_claim would be claimed in note_caught forever.
_Static_assert(((u64)NOTE_MASK_SUPPORTED >> (8u * sizeof(((struct Thread *)0)->note_claim))) == 0,
               "ARCH 8.8.3: Thread.note_claim must hold every supported note family");
_Static_assert(((u64)NOTE_MASK_SUPPORTED >> (8u * sizeof(((struct Thread *)0)->note_direct))) == 0,
               "ARCH 7.6.4: Thread.note_direct must hold every supported note family");
_Static_assert(((u64)NOTE_MASK_SUPPORTED >> (8u * sizeof(((struct Thread *)0)->note_target))) == 0,
               "ARCH 8.8.3: Thread.note_target must hold every supported note family");

// item 11 (ARCH 8.8.3): the CAUGHT-note twin of the terminate arm above -- its
// EXACT COMPLEMENT. The terminate arm REFUSES when a live handler exists OR the
// Proc is self-managing; this one arms PRECISELY THEN. A committed note whose
// family is caught (a handler will run it, or a self-managing notes fd will read
// it) arms that family's bit in the caught latch (Proc.note_caught), which
// the lock-free sleep predicate thread_caught_note_deliverable reads. Per-family
// (bit == NOTE_BIT_*) so the sleeper's ~note_mask gate stays precise (the PTY-1b
// reason). KILL is excluded: it is non-catchable and routes through
// group_exit_msg (death), never a caught-deliverable note. The wake of already-
// blocked peers is the caller's duty (proc_caught_note_wake needs g_proc_table_-
// lock); a not-yet-sleeping thread reads the latch at its own register-then-
// observe. Same discipline as the terminate arm: caller holds q->lock; never
// kproc; not rfork-propagated (proc_flags never are).
//
// A self-managing Proc a table governs is the arm's one narrowing: its row says
// whether the note may unwind a wait (ARCH 8.8.3), so with no caught row nothing
// arms, where a self-managing Proc with no table arms for every note and its waits
// never read the bit.
static u32 notes_caught_latch_bit(struct Proc *p, const char *name) {
    if (p == kproc()) return 0;
    int bit = notes_name_to_bit(name);
    if (bit < 0 || bit == (int)NOTE_BIT_KILL) return 0;
    if (!notes_proc_has_live_handler(p, name) &&
        (notes_table_governs(p) || !proc_is_self_managing_notes(p)))
        return 0;
    return 1u << (CAUGHT_LATCH_SHIFT + (u32)bit);
}

static void notes_arm_caught_note_locked(struct Proc *p, const char *name) {
    u32 b = notes_caught_latch_bit(p, name);
    if (b) __atomic_or_fetch(&p->note_caught, b, __ATOMIC_RELEASE);
}

// #240: the STOP twin of the terminate arm above. A committed STOP-disposition
// note (tty:susp, tty:ttin) arms its own freshness bit, which proc_job_stop_self
// reads before it applies #15's deferred stop; any cont clears them all. See the
// susp_stop_armed declaration in <thylacine/proc.h> for the window this closes.
//
// It sits in notes_post rather than in job_stop_cb's caught arm -- the only place
// that posts one -- so that coverage is structural rather than
// remembered: a poster added later is guarded without knowing this exists, and
// the alternative fails in the direction that reads green (an unstamped post
// leaves a stale arm, which is a stop applied against a cont).
//
// NONE of the terminate arm's three gates apply. That path asks whether the
// note will reach the DEFAULT action, so it declines when a handler exists;
// this one arms precisely BECAUSE a handler exists and may ask for the default
// itself. Caller holds q->lock; the important caller (job_stop_cb) also holds
// g_proc_table_lock, which is what makes the arm ordered against the clear.
static void notes_arm_susp_stop_locked(struct Proc *p, const char *name) {
    u32 bit = notes_stop_bit(name);
    if (bit) __atomic_or_fetch(&p->susp_stop_armed, bit, __ATOMIC_RELEASE);
}

// LS-5c: clear the terminate latch when the LAST queued `interrupt` is
// drained (the fd-read path of a Proc holding an inherited notes fd, or the
// dispatcher's handler-delivery pop). Caller MUST hold q->lock. A no-op
// unless the popped note is an interrupt and no interrupt remains queued.
static void notes_drain_intr_locked(struct Proc *p, struct NoteQueue *q,
                                    const struct Note *popped) {
    // PTY-1b: per-CLASS drain -- popping the last terminate-class note of a
    // class clears THAT class's latch (another class's pending note keeps
    // its own latch armed independently).
    u32 latch = notes_name_terminate_latch(popped->name);
    if (latch == 0) return;
    u32 idx = q->head;
    for (u32 n = 0; n < q->count; n++) {
        if (notes_name_terminate_latch(q->ring[idx].name) == latch)
            return;             // another same-class note remains queued
        idx = (idx + 1) % NOTE_RING_SLOTS;
    }
    (void)notes_latch_write_locked(p, latch, 0);
}

// ARCH 8.8.2 (vote 35): the tail is about to hand `name` to a handler. If its
// latch is armed, the latch is stale -- a latch stands for one note name, and
// this one's disposition now catches it, with the re-read still to come -- so it
// is cleared first, by the swap a commit races; one of the two wins, and no note
// is both handled and died of. A committed death hands nothing to a handler:
// the caller unlocks and dies of it. Caller holds q->lock.
static void notes_tail_yield_or_die_locked(struct Proc *p, struct NoteQueue *q,
                                           const char *name) {
    if (notes_latch_write_locked(p, notes_name_terminate_latch(name), 0)) return;
    const char *committed = notes_death_committed(p);
    spin_unlock(&q->lock);
    exits_note(committed);
}

// item 11 (ARCH 8.8.3): the CAUGHT-note twin of notes_drain_intr_locked. When a
// note of family F pops, clear F's caught bit iff no queued note of family F
// remains -- mirroring the terminate drain per-family (the post-time caught
// snapshot is kept while any same-family note is queued, exactly as the
// terminate latch keeps its class). KILL excluded to match the arm. A bit that
// was never armed (an uncaught family) just clears a zero -- harmless. Caller
// MUST hold q->lock.
static void notes_drain_caught_note_locked(struct Proc *p, struct NoteQueue *q,
                                           const struct Note *popped) {
    int bit = notes_name_to_bit(popped->name);
    if (bit < 0 || bit == (int)NOTE_BIT_KILL) return;
    u32 fambit = 1u << (CAUGHT_LATCH_SHIFT + (u32)bit);
    u32 idx = q->head;
    for (u32 n = 0; n < q->count; n++) {
        if (notes_name_to_bit(q->ring[idx].name) == bit)
            return;             // another same-family note remains queued
        idx = (idx + 1) % NOTE_RING_SLOTS;
    }
    // The family's unwind claim is not cleared here: it belongs to the thread
    // that took it and ends at that thread's EL0-return tail (notes_release_-
    // claims). A sleeper's claim CAS that raced this drain fails on the changed
    // word, so no claim is taken for a family with nothing queued.
    __atomic_and_fetch(&p->note_caught, ~fambit, __ATOMIC_RELEASE);
}

// ---------------------------------------------------------------------------
// Thread-directed notes (ARCH 7.6.4, specs/caught_target.tla).
// ---------------------------------------------------------------------------
//
// A word beside the queue, one bit per family. A bit can stand for one name only
// because every name a program may post owns its family: the tty rows share a
// bit, and they are the line discipline's to post. notes.direct_names_own_their_-
// family walks the table to keep that true. `kill` never lands here: it ends the
// group wherever it is aimed.

int notes_direct_bit(const char *name) {
    if (name && notes_name_eq(name, NOTE_NAME_THREADINT)) return (int)NOTE_BIT_THREADINT;
    if (!notes_name_user_postable(name) || notes_name_is_kill(name)) return -1;
    return notes_name_to_bit(name);
}

static const char *notes_direct_name(u32 bit) {
    for (u32 i = 0; i < NOTE_NUM_KNOWN; i++) {
        if (g_known_notes[i].bit == bit && notes_direct_bit(g_known_notes[i].name) >= 0)
            return g_known_notes[i].name;
    }
    return NULL;
}

// The families on `t`'s word that `mask` admits. A word load decides the common case on
// every sleep and tail.
static u32 notes_direct_admitted(const struct Thread *t, u64 mask) {
    return (u32)__atomic_load_n(&t->note_direct, __ATOMIC_ACQUIRE) &
           ~(u32)mask & NOTE_MASK_SUPPORTED;
}

// The same under the mask in force. Atomic for proc_job_stop_queued, which asks for
// threads other than its own; every other caller is the owner.
static u32 notes_direct_unmasked(const struct Thread *t) {
    return notes_direct_admitted(t, __atomic_load_n(&t->note_mask, __ATOMIC_RELAXED));
}

bool notes_direct_is_fatal(struct Proc *p, const char *name) {
    return notes_default_action(name) == NOTE_DFL_TERMINATE &&
           !proc_is_self_managing_notes(p) &&
           notes_proc_default_applies(p, name);
}

bool notes_direct_ignored(struct Proc *p, const char *name) {
    if (!notes_table_governs(p)) return false;
    const struct viv_sigtab *tab = __atomic_load_n(&p->sigtab, __ATOMIC_ACQUIRE);
    return viv_sigtab_note_ignored(tab, viv_signote_from_note_name(name));
}

// The note on `t`'s word that would end the Proc at this thread's tail, or NULL.
// The disposition is read now, not latched at the post: exec, SYS_NOTIFY(0) and a
// table's row can make a caught note fatal while it waits behind a mask.
static const char *notes_direct_fatal_of(struct Proc *p, u32 d) {
    for (; d; d &= d - 1u) {
        const char *name = notes_direct_name((u32)__builtin_ctz(d));
        if (name && notes_direct_is_fatal(p, name)) return name;
    }
    return NULL;
}

static const char *notes_direct_fatal_name(struct Proc *p, const struct Thread *t) {
    return notes_direct_fatal_of(p, notes_direct_unmasked(t));
}

// A note on `t`'s word that a handler will run. It unwinds a wait with no claim:
// the claim keeps a note many threads could take to one sleeper, and this one has
// one taker. The bit stays until the tail, so a 9P call that carries on after a
// lost flush reads it again and unwinds again, as a claim holder does.
static bool notes_direct_caught(struct Proc *p, const struct Thread *t) {
    u32 d = notes_direct_unmasked(t);
    for (; d; d &= d - 1u) {
        const char *name = notes_direct_name((u32)__builtin_ctz(d));
        if (name && notes_proc_has_live_handler(p, name)) return true;
    }
    return false;
}

static void notes_direct_fill(struct Note *out, u32 bit) {
    const char *name = notes_direct_name(bit);
    notes_name_copy(out->name, name ? name : "");
    out->arg = 0;
    out->sender_pid = 0;
    out->timestamp_ns = 0;
}

int notes_post(struct Proc *p, const char *name, u32 arg,
               struct Proc *sender, bool synthetic) {
    if (!p) return -(int)T_E_INVAL;
    if (!p->notes) return -(int)T_E_INVAL;
    if (!name) return -(int)T_E_INVAL;

    // P6 hardening #3a (scripture e45a571): the snare:* fault-note
    // prefix is reserved for kernel-synthetic posters. Userspace
    // SYS_POSTNOTE callers (synthetic=false) MUST NOT be able to
    // fake a fault note in any Proc's queue -- a faked snare:segv
    // would otherwise let a malicious Proc impersonate a memory
    // fault to fool a sibling Proc's fd-read consumer of /dev/notes.
    // (Today snare:* isn't in the supported set so notes_name_to_bit
    // below also rejects -- this explicit prefix check future-proofs
    // against snare:* being added to the supported set for kernel-
    // synthetic-only delivery.)
    //
    // PTY-1b (round-1 F4): the tty:* family is kernel-synthetic-only on the
    // POST axis. Unlike the snare gate this one is load-bearing TODAY (the
    // tty names are in the supported set).
    //
    // IM-1: `sak` is kernel-synthetic-only on the POST axis for the same
    // reason -- a userspace poster could otherwise fake the operator's
    // attention gesture and steer the trusted login authority into a prompt
    // nobody pressed the SAK for.
    //
    // All three live in notes_name_user_postable, the one definition
    // SYS_POSTNOTE's cross arm also asks before its walk.
    if (!synthetic && !notes_name_user_postable(name)) return -(int)T_E_INVAL;

    // Validate name is in the v1.0 supported set (a synthetic post meets this
    // gate alone).
    if (notes_name_to_bit(name) < 0) return -(int)T_E_INVAL;

    u32 sender_pid = sender ? (u32)sender->pid : 0u;
    u64 ts = timer_now_ns();

    struct NoteQueue *q = p->notes;
    spin_lock(&q->lock);

    // VIVARIUM V-6b: a Proc whose table ignores the note -- a Linux guest's
    // SIG_IGN, or a native row (ARCH 8.8.3) -- DISCARDS it here, at generation,
    // exactly as Linux does -- and returns SUCCESS, because on Linux `kill()` to a
    // process ignoring the signal succeeds.
    //
    // POST-time and not delivery-time, which was the first sketch: an ignored
    // note that reached the queue would occupy one of 16 slots, would ARM the
    // LS-5c terminate latch (notes_arm_intr_terminate_locked runs on the
    // enqueue path, and an ignoring Proc has no handler and is not
    // self-managing, so it passes every arm gate), and would then leave every
    // blocked thread unwinding *_INTR until the tail got round to discarding
    // it. Never posting means none of that machinery is touched at all.
    //
    // UNDER q->lock, not before it, so that this read and the enqueue below
    // are one step against the installer: rt_sigaction stores the new
    // disposition and THEN takes q->lock to discard what is already queued
    // (notes_discard_name). A poster that read SIG_DFL here enqueues in the
    // same lock hold, and the discard that follows removes it; a poster that
    // takes the lock after the discard sees SIG_IGN and drops. Read before
    // the lock, the check could see SIG_DFL, lose the lock to the discard,
    // and then enqueue a note the discard had already run for -- the stale
    // note the EL0 tail's discard arm used to be the only answer to.
    //
    // `kill` is deliberately NOT exempted here: SIGKILL cannot reach this
    // point, because vivarium_sigaction_decide refuses SIGKILL outright, so no
    // guest can put VIV_SIGNOTE_KILL in its table. The uncatchable note stays
    // uncatchable by construction rather than by a special case (I-19 N-4), and
    // SYS_NOTE_DISPOSE refuses the name.
    if (notes_table_governs(p)) {
        struct viv_sigtab *tab = __atomic_load_n(&p->sigtab, __ATOMIC_ACQUIRE);
        if (tab && viv_sigtab_note_ignored(tab, viv_signote_from_note_name(name))) {
            spin_unlock(&q->lock);
            return 0;
        }
    }

    // Coalesce path: kernel-synthetic + queue full or near-full + an
    // entry of the same (name, sender) is already present. Overwrite its
    // arg + timestamp (preserve queue position so N-1 ordering for the
    // SOURCE is maintained — the source has one slot's worth of "the
    // most recent thing I posted"). Userspace posts (synthetic == false)
    // never coalesce — -EAGAIN bubbles to userspace cleanly.
    if (q->count >= NOTE_COALESCE_THRESHOLD && synthetic) {
        int found = notes_find_locked(q, name, sender_pid);
        if (found >= 0) {
            q->ring[found].arg = arg;
            q->ring[found].timestamp_ns = ts;
            // LS-5c: the coalesced entry re-evaluates the disposition too --
            // the original post may have declined to arm (a handler existed
            // then) while THIS post's disposition is terminate.
            notes_arm_intr_terminate_locked(p, name);
            // #240: and the STOP twin -- a coalesced susp is still a susp
            // asking for a stop, so it re-arms exactly as a fresh one does.
            notes_arm_susp_stop_locked(p, name);
            // item 11: the CAUGHT-note twin -- re-evaluate the caught
            // disposition too (a handler may have been installed since the
            // original post declined to arm it).
            notes_arm_caught_note_locked(p, name);
            spin_unlock(&q->lock);
            // Wake registered poll_waiters AND devnotes_read's pollers
            // (same list at F3 close), as the enqueue below does.
            proc_wake_or_owe(&q->owed);
            return 0;
        }
    }

    // Full and no coalesce: -EAGAIN.
    if (q->count >= NOTE_QUEUE_DEPTH) {
        spin_unlock(&q->lock);
        return -(int)T_E_AGAIN;
    }

    // Enqueue at tail.
    u32 idx = q->tail;
    notes_name_copy(q->ring[idx].name, name);
    q->ring[idx].arg = arg;
    q->ring[idx].sender_pid = sender_pid;
    q->ring[idx].timestamp_ns = ts;
    q->tail = (q->tail + 1) % NOTE_RING_SLOTS;
    q->count++;

    // LS-5c (P3-terminate): a freshly-enqueued `interrupt` whose disposition
    // is terminate arms the lock-free latch the #811 sleep predicate reads.
    // The WAKE of already-blocked threads is the caller's duty (it walks
    // p->threads under p->threads_lock, never under q->lock): every interrupt-posting
    // site calls proc_interrupt_terminate_wake after this returns. A
    // not-yet-sleeping thread is covered without the wake -- its sleep's
    // register-then-observe reads the latch. (notes_post_pipe does NOT yet do
    // this wake -- #237 F1 is open; see the note there.)
    notes_arm_intr_terminate_locked(p, name);
    // #240: and the STOP twin -- see notes_arm_susp_stop_locked. Armed on the
    // COMMIT, after the -EAGAIN return above: a susp that never made the queue
    // is never delivered, so arming for it would leave the flag set for an
    // NDFLT that a LATER note reaches.
    notes_arm_susp_stop_locked(p, name);
    // item 11 (ARCH 8.8.3): the CAUGHT-note twin -- arms a family bit iff the
    // committed note is caught (handler or self-managing). Same "arm on COMMIT"
    // ordering as the STOP twin. The wake of ALREADY-blocked peers is likewise
    // the caller's duty (proc_caught_note_wake); a
    // not-yet-sleeping thread reads this latch at its own register-then-observe.
    notes_arm_caught_note_locked(p, name);

    spin_unlock(&q->lock);

    // Wake every registered poll_waiter (including any devnotes_read
    // parked on this list per F3 close) AFTER the enqueue is visible:
    // a concurrent dev->poll registers and samples under q->lock, so it
    // either sampled before our enqueue (and its hook is listed now) or
    // after (and saw the entry) -- the poll.h contract is an order, not
    // a lock. Unlocked, so the walk masks nothing; a poster holding
    // g_proc_table_lock (most of them) owes it to the lock's release,
    // which keeps `p` alive through it (proc_wake_or_owe).
    proc_wake_or_owe(&q->owed);
    return 0;
}

// F5/F6 audit close: re-enqueue at head. Caller MUST hold q->lock, and
// wakes q's hooks once it drops it (proc_wake_or_owe(&q->owed)): the
// queue's readiness is back where the pop found it, but a consumer that
// sampled the queue between a pop and this push in a separate hold may
// have registered and parked. Cannot fail at v1.0 since the caller just
// popped (so there is a free slot). Pre-decrement head with wrap; the new
// entry is the next dequeue.
VISIBLE_IF_KERNEL_TESTS
int notes_reenqueue_head_locked(struct NoteQueue *q, const struct Note *n) {
    if (!q || !n) return -1;
    if (q->count >= NOTE_RING_SLOTS) {
        // Should be unreachable for the caller pattern (just popped).
        // Defense-in-depth: refuse.
        return -1;
    }
    // Decrement head with modulo wrap.
    q->head = (q->head + NOTE_RING_SLOTS - 1) % NOTE_RING_SLOTS;
    q->ring[q->head] = *n;
    q->count++;
    return 0;
}

_Static_assert(__builtin_popcount(NOTE_MASK_SUPPORTED) <= NOTE_RING_SPARE,
               "ARCH 7.6.4: one spare ring slot per note family");

// A note whose direct post already answered 0 joins the queue. It cannot be
// refused, so past the depth it coalesces with a queued note of its name or takes
// a spare slot. Spare slots always suffice: only this fills past the depth, each
// time with a name not then queued at sender 0, so a full ring holds
// NOTE_RING_SPARE distinct such names, which is every family, this one included.
// Losing one would be a note its poster was told 0 for: N-2, as kill's re-enqueue.
// The caller wakes q's hooks once it drops q->lock.
static void notes_move_to_queue_locked(struct Proc *p, const char *name) {
    // One thread's wait was meant, and the queue is the process's.
    if (notes_name_eq(name, NOTE_NAME_THREADINT)) return;
    struct NoteQueue *q = p->notes;
    if (q->count < NOTE_QUEUE_DEPTH || notes_find_locked(q, name, 0u) < 0) {
        if (q->count >= NOTE_RING_SLOTS)
            extinction("notes_move_to_queue_locked: no spare slot -- N-2 violation");
        u32 idx = q->tail;
        notes_name_copy(q->ring[idx].name, name);
        q->ring[idx].arg = 0;
        q->ring[idx].sender_pid = 0;
        q->ring[idx].timestamp_ns = timer_now_ns();
        q->tail = (q->tail + 1) % NOTE_RING_SLOTS;
        q->count++;
    }
    notes_arm_caught_note_locked(p, name);
}

int notes_peek_locked(struct Proc *p, struct Thread *t, struct Note *out) {
    if (!p || !p->notes || !out) return 0;
    struct NoteQueue *q = p->notes;
    if (q->count == 0) return 0;

    u64 mask = (t != NULL) ? t->note_mask : 0u;

    // F2 audit close: kill is non-catchable (N-4) — mask MUST NOT defer
    // its delivery. First pass scans for kill regardless of mask.
    {
        u32 idx = q->head;
        for (u32 n = 0; n < q->count; n++) {
            if (notes_name_is_kill(q->ring[idx].name)) {
                *out = q->ring[idx];
                return 1;
            }
            idx = (idx + 1) % NOTE_RING_SLOTS;
        }
    }

    // No kill present; second pass scans for the first mask-permitted
    // entry in FIFO order.
    {
        u32 idx = q->head;
        for (u32 n = 0; n < q->count; n++) {
            int bit = notes_name_to_bit(q->ring[idx].name);
            if (bit >= 0 && (mask & (1u << (u32)bit)) == 0) {
                *out = q->ring[idx];
                return 1;
            }
            idx = (idx + 1) % NOTE_RING_SLOTS;
        }
    }
    return 0;
}

// Pop the entry at `idx` from a ring of count `n` starting at head `head`.
// `idx` is an absolute ring index in [0, NOTE_RING_SLOTS). Updates head/
// tail/count + shifts intermediate entries to preserve N-1 ordering.
static void notes_pop_at_locked(struct NoteQueue *q, u32 idx) {
    // Compute the entry's offset from head (0..count-1).
    u32 off = (idx + NOTE_RING_SLOTS - q->head) % NOTE_RING_SLOTS;
    // Shift down: each subsequent entry moves one slot toward head.
    // Iterate from `idx` forward (count - off - 1) times.
    u32 cur = idx;
    for (u32 i = off; i + 1 < q->count; i++) {
        u32 next = (cur + 1) % NOTE_RING_SLOTS;
        q->ring[cur] = q->ring[next];
        cur = next;
    }
    // Zero the now-empty tail slot (defense-in-depth: dirty entries
    // can't leak into a peek/dequeue).
    u32 last = (q->head + q->count - 1) % NOTE_RING_SLOTS;
    for (u32 j = 0; j < NOTE_NAME_MAX; j++) q->ring[last].name[j] = 0;
    q->ring[last].arg = 0;
    q->ring[last].sender_pid = 0;
    q->ring[last].timestamp_ns = 0;

    q->count--;
    q->tail = (q->head + q->count) % NOTE_RING_SLOTS;
}

// R2-F1 / R2-F6 audit close: fd-read peek that SKIPS kill. Returns the
// first mask-permitted NON-KILL entry, or 0 if no such entry exists.
// kill stays queued for the dispatcher (which uses notes_peek_locked).
int notes_peek_for_fd_locked(struct Proc *p, struct Thread *t,
                             struct Note *out) {
    if (!p || !p->notes || !out) return 0;
    struct NoteQueue *q = p->notes;
    if (q->count == 0) return 0;

    u64 mask = (t != NULL) ? t->note_mask : 0u;
    u32 idx = q->head;
    for (u32 n = 0; n < q->count; n++) {
        if (notes_name_is_kill(q->ring[idx].name)) {
            idx = (idx + 1) % NOTE_RING_SLOTS;
            continue;
        }
        int bit = notes_name_to_bit(q->ring[idx].name);
        if (bit >= 0 && (mask & (1u << (u32)bit)) == 0) {
            *out = q->ring[idx];
            return 1;
        }
        idx = (idx + 1) % NOTE_RING_SLOTS;
    }
    return 0;
}

// R2-F1 audit close: fd-read dequeue. Skips kill. Used by devnotes_read.
int notes_dequeue_for_fd_locked(struct Proc *p, struct Thread *t,
                                struct Note *out) {
    if (!p || !p->notes || !out) return 0;
    struct NoteQueue *q = p->notes;
    if (q->count == 0) return 0;

    u64 mask = (t != NULL) ? t->note_mask : 0u;
    u32 idx = q->head;
    for (u32 n = 0; n < q->count; n++) {
        if (notes_name_is_kill(q->ring[idx].name)) {
            idx = (idx + 1) % NOTE_RING_SLOTS;
            continue;
        }
        int bit = notes_name_to_bit(q->ring[idx].name);
        if (bit >= 0 && (mask & (1u << (u32)bit)) == 0) {
            *out = q->ring[idx];
            notes_pop_at_locked(q, idx);
            // LS-5c: draining the last queued interrupt un-arms the
            // terminate latch (an inherited-notes-fd reader consumed it).
            notes_drain_intr_locked(p, q, out);
            notes_drain_caught_note_locked(p, q, out);  // item 11: the caught twin
            return 1;
        }
        idx = (idx + 1) % NOTE_RING_SLOTS;
    }
    return 0;
}

VISIBLE_IF_KERNEL_TESTS
int notes_dequeue_locked(struct Proc *p, struct Thread *t, struct Note *out) {
    if (!p || !p->notes || !out) return 0;
    struct NoteQueue *q = p->notes;
    if (q->count == 0) return 0;

    u64 mask = (t != NULL) ? t->note_mask : 0u;

    // F2 audit close: kill bypasses the mask (N-4 non-catchable). First
    // pass scans for kill in FIFO order regardless of mask state.
    {
        u32 idx = q->head;
        for (u32 n = 0; n < q->count; n++) {
            if (notes_name_is_kill(q->ring[idx].name)) {
                *out = q->ring[idx];
                notes_pop_at_locked(q, idx);
                return 1;
            }
            idx = (idx + 1) % NOTE_RING_SLOTS;
        }
    }

    // No kill present; second pass scans for the first mask-permitted
    // entry in FIFO order.
    {
        u32 idx = q->head;
        for (u32 n = 0; n < q->count; n++) {
            int bit = notes_name_to_bit(q->ring[idx].name);
            if (bit >= 0 && (mask & (1u << (u32)bit)) == 0) {
                *out = q->ring[idx];
                notes_pop_at_locked(q, idx);
                // LS-5c: the handler-delivery pop of the last queued
                // interrupt un-arms the terminate latch (normally already
                // clear -- notes_set_handler cleared it at registration --
                // so this is defense-in-depth for the dispatcher pop).
                notes_drain_intr_locked(p, q, out);
                notes_drain_caught_note_locked(p, q, out);  // item 11: caught twin
                return 1;
            }
            idx = (idx + 1) % NOTE_RING_SLOTS;
        }
    }
    return 0;
}

// The install-time discard: remove EVERY queued note named `name` from p's
// queue, whatever any thread's mask says, and return how many went. This is
// POSIX 2.4.3 / Linux do_sigaction's flush_sigqueue_mask -- "setting a signal
// action to SIG_IGN for a signal that is pending shall cause the pending
// signal to be discarded, whether or not it is blocked" -- and the phenotype
// rt_sigaction shell calls it whenever the NEW disposition ignores (SIG_IGN,
// or SIG_DFL for a signal whose Linux default is ignore).
//
// It exists because notes_post's SIG_IGN hook only sees notes that arrive
// AFTER the install; a note that arrived first (blocked, or queued in the
// window) sat in the queue and was consumed at the next EL0 return by the
// tail's delivery-time discard arm -- correct for SIG_IGN alone, but visibly
// wrong the moment the guest re-installs a HANDLER before unblocking: Linux
// delivers nothing (the pending instance died at the SIG_IGN), the deferred
// discard ran the handler for a signal POSIX says was gone.
//
// Ordering with the poster: the caller stores the disposition FIRST and takes
// q->lock second; the poster reads the disposition UNDER q->lock. Either the
// poster's read sees the new value (and drops), or it enqueued in a lock hold
// that precedes this one (and is removed here). No stale note survives, so the
// tail's SIG_IGN discard arm is defense-in-depth from here on, not the
// mechanism.
//
// `kill` is never removed (I-19 N-4: nothing can put it in a sigtab, and a
// caller that asks anyway must not be able to erase it). Each removal drains
// the class latch exactly as a dequeue does (an `interrupt` armed under
// SIG_DFL, then ignored while blocked, must not leave the latch set -- that is
// a Proc whose every sleep returns *_INTR for no reason). No poll wake: a
// removal only makes the queue LESS ready, and a poller re-samples on wake.
u32 notes_discard_name(struct Proc *p, const char *name) {
    if (!p || !p->notes || !name) return 0;
    if (notes_name_is_kill(name)) return 0;
    struct NoteQueue *q = p->notes;
    u32 removed = 0;

    spin_lock(&q->lock);
    // Restart from head after each pop: notes_pop_at_locked shifts the tail
    // down, so indices past the popped one moved. Bounded by the ring depth.
    for (;;) {
        int found = -1;
        u32 idx = q->head;
        for (u32 n = 0; n < q->count; n++) {
            if (notes_name_eq(q->ring[idx].name, name)) { found = (int)idx; break; }
            idx = (idx + 1) % NOTE_RING_SLOTS;
        }
        if (found < 0) break;
        struct Note gone = q->ring[found];
        notes_pop_at_locked(q, (u32)found);
        notes_drain_intr_locked(p, q, &gone);
        notes_drain_caught_note_locked(p, q, &gone);  // item 11: caught twin
        removed++;
    }
    spin_unlock(&q->lock);

    // Each thread's word too. A thread-directed post reads the disposition and
    // sets its bit in one hold of threads_lock, and the caller stored the
    // disposition before this hold, so the post either saw it and refused or set
    // the bit first, and it goes here. No q->lock across this: ARCH 7.3.1 has no
    // edge between the two locks.
    int bit = notes_direct_bit(name);
    if (bit >= 0) {
        u16 b = (u16)(1u << (u32)bit);
        irq_state_t s = proc_threads_lock(p);
        for (struct Thread *x = p->threads; x; x = x->next_in_proc) {
            if (__atomic_fetch_and(&x->note_direct, (u16)~b, __ATOMIC_ACQ_REL) & b)
                removed++;
        }
        proc_threads_unlock(p, s);
    }
    return removed;
}

// ---------------------------------------------------------------------------
// Synthetic posters.
// ---------------------------------------------------------------------------

void notes_post_child_exit(struct Proc *parent, int child_pid, int status) {
    if (!parent) return;
    // Pack pid (low 16 bits) + status (low 16 bits) into the 32-bit arg.
    // Truncation is acceptable at v1.0 — pid fits in 16 bits for any
    // realistic concurrent-process count; status is the WIFEXITED low byte
    // plus a flag bit or two. Future wider arg / extended record format
    // is a v1.x extension.
    u32 arg = ((u32)(child_pid & 0xffff) << 16) | (u32)(status & 0xffff);
    (void)notes_post(parent, "child_exit", arg, NULL, true);
}

void notes_post_pipe(struct Proc *writer) {
    if (!writer) return;
    (void)notes_post(writer, "pipe", 0u, NULL, true);
    // #237 F1 (the prosecutor's P2) is OPEN, not fixed here: the naive
    // "mirror the self-post wake" (proc_interrupt_terminate_wake after this
    // post) DETERMINISTICALLY breaks the boot at the L-6c Alpine SIGPIPE gate
    // -- reverted 2026-08-19. The wake's mechanism vs the gate is not yet
    // understood (single-threaded writers should make it a no-op, yet the boot
    // dies), so F1 needs a proper investigation, not a checkpoint-line fix.
    // See memory/audit_237_closed_list.md.
}

// ---------------------------------------------------------------------------
// kill-name predicate (used by the EL0-return-tail dispatch).
// ---------------------------------------------------------------------------

int notes_name_is_kill(const char *name) {
    return notes_name_eq(name, NOTE_NAME_KILL);
}

// ---------------------------------------------------------------------------
// EL0-return-tail dispatch — the async-handler delivery path.
// ---------------------------------------------------------------------------
//
// Called from arch/arm64/exception.c::exception_sync_lower_el at the tail
// of every EL0→EL1→EL0 return (after the syscall arm writes regs[0] but
// before vectors.S erets). The kernel holds no locks at this point.
//
// Pops the next deliverable note for the calling Thread, optionally
// terminates the Proc (`kill` non-catchable; LS-5: an uncaught `interrupt`),
// or rewrites ctx to land the async handler. Notes are LEFT QUEUED when:
//   - no handler is registered (the fd-read path is the only consumer) --
//     EXCEPT an uncaught, unmasked `interrupt` on a NON-self-managing Proc,
//     which default-terminates the Proc (LS-5 P2, ARCH 8.8.2: SIGINT's
//     "default = die, catchable"). A self-managing Proc (opened its notes fd)
//     or one with a registered handler is exempt -- it consumes / catches
//     the interrupt itself.
//   - the thread is already in a handler (re-entrancy guard, N-3)
//   - every queued note is in the thread's mask (deferred)

#include "../arch/arm64/exception.h"
#include "../arch/arm64/uaccess.h"

// LS-5 (P2 default disposition): is there an `interrupt` note in `q`
// deliverable to `t` -- present in the ring AND not masked for `t`? Caller
// MUST hold q->lock. A masked interrupt is NOT deliverable (the program chose
// to defer it), matching the disposition's "NOT masked" clause. The scan (vs.
// just inspecting the dispatcher candidate) is deliberate: a queued interrupt
// behind another unconsumed note must still trigger the terminate -- a non-
// self-managing handler-less Proc never drains its queue, so relying on FIFO
// position would let a leading child_exit/pipe mask the interrupt forever.
// PTY-1b: generalized from the interrupt-only scan -- the first queued
// terminate-class note (interrupt / tty:quit / tty:hup) whose FAMILY mask
// bit is unmasked for `t`, as its canonical .rodata name; NULL if none. A
// masked family's note is NOT deliverable (the program chose to defer it),
// per-family: a thread that masked interrupts still terminates on an
// unmasked tty:hup, and vice versa.
//
// Every hit is ALSO gated per note on notes_proc_default_applies. The class
// test is a table lookup -- "this NAME's uncaught default is terminate" --
// but whether the default applies is a per-Proc, per-note question, and a table
// answers it per note: a Linux guest never calls SYS_NOTIFY, so `handler_va` is 0
// whatever it installed, and a native row says what `handler_va` cannot. Without
// the gate, a SIG_DFL candidate that fell through from the table branch (a masked-
// then-unmasked tty:susp) let this scan return a CAUGHT tty:hup or interrupt
// queued behind it, and the tail exits()ed a guest with its SIGHUP/SIGINT
// handler installed. A native handler with no table catches every note, so the
// predicate answers false for each and the scan finds nothing.
static const char *notes_terminate_pending_under_locked(struct Proc *p,
                                                        const struct Thread *t, u64 mask) {
    struct NoteQueue *q = p->notes;
    // The thread's own note first, so the fault arm's FAULT_USER_DYING finds what
    // thread_die_pending saw, and the tail dies of it.
    if (t) {
        const char *dname = notes_direct_fatal_of(p, notes_direct_admitted(t, mask));
        if (dname) return dname;
    }
    u32 idx = q->head;
    for (u32 n = 0; n < q->count; n++) {
        const char *name = q->ring[idx].name;
        if (notes_name_terminate_latch(name) != 0 &&
            (mask & (1u << (u32)notes_name_to_bit(name))) == 0 &&
            notes_proc_default_applies(p, name))
            return notes_canonical_name_ptr(name);
        idx = (idx + 1) % NOTE_RING_SLOTS;
    }
    return NULL;
}

static const char *notes_terminate_pending_name_locked(struct Proc *p, struct Thread *t) {
    return notes_terminate_pending_under_locked(p, t, t ? t->note_mask : 0u);
}

#ifdef KERNEL_TESTS
// LS-5 P2 (ARCH 8.8.2): would an uncaught `interrupt` default-terminate this
// Proc at the EL0-return tail? True iff (a) no async handler is registered (a
// handler catches interrupt via the async-delivery path), (b) the Proc is not
// self-managing (has not opened its notes fd -- a self-managing Proc consumes
// its own notes via devnotes_read), and (c) a deliverable interrupt (queued
// AND unmasked for `t`) is present. Pure decision; no side effects. The
// dispatcher asks notes_terminate_note_name_locked (below), which this wraps;
// the tests ask here, without driving the noreturn exits(). Caller MUST hold
// p->notes->lock.
int notes_interrupt_should_terminate_locked(struct Proc *p, struct Thread *t) {
    return notes_terminate_note_name_locked(p, t) != NULL;
}
#endif // KERNEL_TESTS

// PTY-1b: the name-returning generalization (interrupt + tty:quit +
// tty:hup). A self-managing Proc consumes its own notes and never default-
// terminates. The tail passes the returned canonical name to exits() so the
// exit_msg reports WHICH signal terminated the Proc. The per-note disposition (a
// table's row for THAT name, or a handler with no table, which catches them all)
// is applied inside the scan.
VISIBLE_IF_KERNEL_TESTS
const char *notes_terminate_note_name_locked(struct Proc *p, struct Thread *t) {
    if (!p || !p->notes) return NULL;
    if (proc_is_self_managing_notes(p)) return NULL;
    return notes_terminate_pending_name_locked(p, t);
}

// The STOP-class twin of the scanner above (round-2 F2). Same shape, reading
// the `dfl` column instead of the terminate latch, so the two spellings of
// "which notes act by default" stay one table lookup apart.
//
// It returns the ring INDEX, and both the peek and the pop below go through
// it, because the alternative silently destroyed notes. The EL0 tail used to
// decide with this class-filtered scan and then consume with the GENERAL
// notes_dequeue_locked, which pops the first mask-permitted entry in FIFO
// order regardless of class -- so a queue of [child_exit, tty:susp] stopped
// correctly while popping (and discarding into an unread stack local) the
// child_exit, leaving the tty:susp queued to re-fire. A decision and its
// consumption written as two scans are two predicates; one index is one.
//
// The disposition gate is per NOTE, inside the scan, for the reason spelled
// out at notes_terminate_pending_name_locked. It used to be a fixed-name
// gate outside the scan (`notes_proc_default_applies(p, NOTE_NAME_TTY_SUSP)`,
// mirroring the one-row STOP class); per-note subsumes fixed-name, and a
// second STOP-class row would otherwise be gated on the first row's sigtab
// entry.
static int notes_stop_pending_idx_locked(struct Proc *p, u64 mask) {
    struct NoteQueue *q = p->notes;
    u32 idx = q->head;
    for (u32 n = 0; n < q->count; n++) {
        const char *name = q->ring[idx].name;
        if (notes_default_action(name) == NOTE_DFL_STOP &&
            (mask & (1u << (u32)notes_name_to_bit(name))) == 0 &&
            notes_proc_default_applies(p, name))
            return (int)idx;
        idx = (idx + 1) % NOTE_RING_SLOTS;
    }
    return -1;
}

#ifdef KERNEL_TESTS
static const char *notes_stop_pending_name_locked(struct Proc *p,
                                                  struct Thread *t) {
    int idx = notes_stop_pending_idx_locked(p, t ? t->note_mask : 0u);
    return (idx < 0) ? NULL
                     : notes_canonical_name_ptr(p->notes->ring[idx].name);
}

// The STOP-class twin of notes_terminate_note_name_locked (round-2 F2): the
// canonical name of the first note whose DEFAULT action is STOP and that is
// deliverable to `t`, or NULL.
//
// A queued stop-class note whose default applies is one the poster (job_stop_cb)
// did not apply: every thread had the family bit masked, or the note was a
// handler's then and the disposition has changed since. POSIX calls that PENDING,
// and the peek only yields the note once the mask lifts -- so this is where a
// deferred ^Z finally lands.
//
// The disposition gate goes through the shared predicate, not a bare
// handler_va load, for the reason spelled out at proc_tty_would_stop_-
// locked: a phenotyped Proc keeps its disposition in the sigtab. It is
// applied per note INSIDE the scan (see notes_stop_pending_idx_locked).
//
// The tests drive this decision directly, as they do the terminate twin: the
// dispatcher takes no Thread argument (it reads current_thread()).
const char *notes_stop_note_name_locked(struct Proc *p, struct Thread *t) {
    if (!p || !p->notes) return NULL;
    if (proc_is_self_managing_notes(p)) return NULL;
    return notes_stop_pending_name_locked(p, t);
}
#endif // KERNEL_TESTS

// The dispatcher's stop consumer: decide and consume in ONE call, sharing the
// peek's index scan so the note that decides the stop is the note that goes.
//
// The general notes_dequeue_locked is deliberately NOT used here: it is
// class-blind, so it pops the queue head whenever the head is not the note the
// stop decision was about. See notes_stop_pending_idx_locked's comment for
// what that cost. Visible to the tests, so one can put a second note in the ring
// and prove the right one goes -- the defect is invisible on a one-note queue,
// which is every queue any prior test built.
//
// The gate list is restated verbatim from notes_stop_note_name_locked rather
// than factored out. That predicate is now TEST-ONLY, and the two must keep
// answering identically or the tests that drive it would be verifying a
// disposition production does not apply. Side-by-side is what makes that
// diffable by eye.
VISIBLE_IF_KERNEL_TESTS
int notes_stop_dequeue_locked(struct Proc *p, struct Thread *t,
                              struct Note *out) {
    if (!p || !p->notes || !out) return 0;
    if (proc_is_self_managing_notes(p)) return 0;
    struct NoteQueue *q = p->notes;
    int idx = notes_stop_pending_idx_locked(p, t ? t->note_mask : 0u);
    if (idx < 0) return 0;
    *out = q->ring[idx];
    notes_pop_at_locked(q, (u32)idx);
    // No terminate-latch bookkeeping here, BY CONSTRUCTION rather than by
    // omission: this pops only names whose `dfl` is STOP, and
    // notes_name_terminate_latch is 0 for every such name (it answers 0 unless
    // `dfl` is TERMINATE), so notes_drain_intr_locked would return at its first
    // line for any note this can ever pop -- present or future. The other pop
    // sites call it because THEY can pop a terminate-class note.
    //
    // The CAUGHT drain (item 11, round F1) is DIFFERENT and MUST run: the
    // caught latch is per-FAMILY, and the TTY family bit is SHARED across
    // tty:winch/susp/cont/quit/hup. A caught tty:winch (a SIGWINCH handler)
    // arms the family bit; this pop removes a same-family sibling (an uncaught
    // tty:susp), so the family bit must be re-evaluated -- else it stays
    // STALE-ARMED with no tty note queued, and thread_caught_note_deliverable
    // reads true forever -> an opted-in reader EINTR-livelocks. notes_drain_-
    // caught_note_locked self-guards (a no-op unless the popped name's family
    // has a caught bit and no same-family note remains).
    notes_drain_caught_note_locked(p, q, out);
    return 1;
}

// What the tail and the start of a wait take: every default stop that `t` lets in, as a set
// of notes_stop_bit, unless `t` lets a fatal note in too. All at once, since the stop is one
// and the order of the queue is not to say by which it is (proc_job_stop_self).
// The Proc dies of a fatal note; stopped first, it would die when the job goes on.
// `next` is the mask `t` goes on with: a handler's, if one comes first, else the one in
// force. Nobody looks between a handler's mask and its first wait, so a stop that it lets
// in goes now if it holds the fatal note.
//
// Leaving the stop decides no death: a ready fd may end the wait, and the mask that goes
// back holds both notes. What keeps a stop that was left from being slept over is that `t`
// looks again when its mask changes, and that whoever takes the fatal note looks for it
// (specs/pty_stop_left.tla).
VISIBLE_IF_KERNEL_TESTS
u32 notes_stop_take_locked(struct Proc *p, struct Thread *t, u64 next) {
    if (notes_terminate_note_name_locked(p, t) != NULL &&
        (notes_terminate_pending_under_locked(p, t, next) != NULL ||
         notes_stop_pending_idx_locked(p, next) < 0))
        return 0;
    u32 stops = 0;
    struct Note n;
    while (notes_stop_dequeue_locked(p, t, &n)) stops |= notes_stop_bit(n.name);
    return stops;
}

// ARCH 8.8.3: a disposition changed, so judge what is pending by it. The post
// judged each queued note by the row it read then. The latches become what the
// queue says now, and the waits are told: a note stranded behind a wait that rode
// it out ends the wait, as one posted now would.
//
// The caller stored the disposition first and this reads it under q->lock, as
// notes_post does. A post whose hold comes before this one's enqueued a note this
// scan sees; one after it reads the new disposition itself. So no latch is left
// reading the old row. The claim half of note_caught is its holders', and is not
// touched. No q->lock across the wakes (ARCH 7.3.1).
//
// A default that stops arms no latch, so a thread that lets it in would sleep over it
// (specs/pty_stop_post.tla, Scan and Retake): the stop is applied here, after the wakes.
bool notes_disposition_reread(struct Proc *p) {
    if (!p || p == kproc() || !p->notes) return false;
    struct NoteQueue *q = p->notes;
    spin_lock(&q->lock);
    bool self_managing = proc_is_self_managing_notes(p);
    bool stops = false;
    u32  term = 0, caught = 0;
    u32  idx = q->head;
    for (u32 n = 0; n < q->count; n++) {
        const char *name = q->ring[idx].name;
        if (!self_managing && notes_proc_default_applies(p, name)) {
            term |= notes_name_terminate_latch(name);
            stops = stops || notes_default_action(name) == NOTE_DFL_STOP;
        }
        caught |= notes_caught_latch_bit(p, name);
        idx = (idx + 1) % NOTE_RING_SLOTS;
    }
    (void)notes_latch_write_locked(p, PROC_FLAG_TERMINATE_PENDING_MASK & ~term, term);
    u32 was_caught = __atomic_load_n(&p->note_caught, __ATOMIC_ACQUIRE) & CAUGHT_LATCH_MASK;
    if (was_caught & ~caught)
        __atomic_and_fetch(&p->note_caught, ~(was_caught & ~caught), __ATOMIC_RELEASE);
    if (caught & ~was_caught)
        __atomic_or_fetch(&p->note_caught, caught & ~was_caught, __ATOMIC_RELEASE);
    spin_unlock(&q->lock);

    proc_interrupt_terminate_wake(p);
    proc_caught_note_wake(p);
    // A direct note a peer is riding out may be fatal or caught now, and only that
    // peer's wait reads its word.
    proc_note_direct_rouse(p);
    return stops && proc_job_stop_queued(p);
}

// LS-5c: the SYS_NOTIFY body. The store keeps RELEASE (pairs with the dispatcher's
// acquire, F9) because the LOCKLESS handler_va readers have no q->lock to order
// them, and comes before notes_disposition_reread's hold of q->lock, which
// serializes against notes_post's check-handler-then-arm. With no handler there is
// nothing for a caught row to enter, so a table's caught rows go back to default;
// a Proc reading its notes from an fd keeps them, because its rows never entered
// a handler. Its ignored rows are not handlers, and stay.
void notes_set_handler(struct Proc *p, u64 handler_va) {
    if (!p) return;
    __atomic_store_n(&p->handler_va, handler_va, __ATOMIC_RELEASE);
    if (!p->notes) return;      // pre-notes-alloc rollback window; no latch can exist
    if (handler_va == 0 && p->phenotype != PHENO_LINUX && notes_table_governs(p) &&
        !proc_is_self_managing_notes(p))
        viv_sigtab_reset_caught(__atomic_load_n(&p->sigtab, __ATOMIC_ACQUIRE));
    (void)notes_disposition_reread(p);
}

// LS-5c: the SYS_NOTE_OPEN tail. The self-managing mark and the latch clear
// run under q->lock, same serialization rationale as notes_set_handler.
void notes_mark_self_managing(struct Proc *p) {
    if (!p) return;
    struct NoteQueue *q = p->notes;
    if (!q) {
        proc_mark_self_managing_notes(p);
        return;
    }
    spin_lock(&q->lock);
    proc_mark_self_managing_notes(p);
    (void)notes_latch_write_locked(p, PROC_FLAG_TERMINATE_PENDING_MASK, 0);
    spin_unlock(&q->lock);

    // The fd has no per-thread reader, and no handler will ever run for a
    // self-managing Proc, so what its threads' words hold moves to the queue
    // (N-2: nothing posted is left where nobody consumes it).
    u32 moved = 0;
    irq_state_t s = proc_threads_lock(p);
    for (struct Thread *x = p->threads; x; x = x->next_in_proc)
        moved |= __atomic_exchange_n(&x->note_direct, (u16)0, __ATOMIC_ACQ_REL);
    proc_threads_unlock(p, s);
    for (; moved; moved &= moved - 1u) {
        const char *name = notes_direct_name((u32)__builtin_ctz(moved));
        if (!name) continue;
        spin_lock(&q->lock);
        notes_move_to_queue_locked(p, name);
        spin_unlock(&q->lock);
        proc_wake_or_owe(&q->owed);
    }

    // A caught row a fork carried here had no taker until now, and what is queued was
    // judged as the default (notes_row_has_taker).
    if (notes_table_governs(p)) (void)notes_disposition_reread(p);
}

// No death reaches this thread's sleeps: with death_held always (two short waits
// that no server is in), and the final close until a kill forces it (ARCH 7.9.1
// part B).
static bool thread_death_held(const struct Thread *t) {
    if (t->death_held) return true;
    if (!t->exit_close_active) return false;
    const struct Proc *p = t->proc;
    return !(p && (__atomic_load_n(&p->proc_flags, __ATOMIC_ACQUIRE) &
                   PROC_FLAG_EXIT_CLOSE_FORCED));
}

// The first armed terminate latch `t` has unmasked, or 0. Each latch pairs with
// its own family's mask bit (both tty latches with NOTE_BIT_TTY), so a thread that
// masked one family never unwinds for another's note -- "a latch-woken thread
// never unwinds into a tail that refuses to act". The pipe latch's pairing is
// where "mask to opt out of Plan 9 pipe-death" lives: libthyla-rs, libt and the
// Go rt0 mask NOTE_BIT_PIPE at startup (#237). The order is fixed, so readers
// with the same mask keep the same latch whichever commits first.
static u32 notes_latch_for(u32 flags, const struct Thread *t) {
    static const struct { u32 latch; u32 bit; } pairs[] = {
        { PROC_FLAG_INTR_TERMINATE_PENDING, NOTE_BIT_INTERRUPT },
        { PROC_FLAG_QUIT_TERMINATE_PENDING, NOTE_BIT_TTY },
        { PROC_FLAG_HUP_TERMINATE_PENDING,  NOTE_BIT_TTY },
        { PROC_FLAG_PIPE_TERMINATE_PENDING, NOTE_BIT_PIPE },
        { PROC_FLAG_TERM_TERMINATE_PENDING, NOTE_BIT_TERM },
        { PROC_FLAG_USR1_TERMINATE_PENDING, NOTE_BIT_USR1 },
        { PROC_FLAG_USR2_TERMINATE_PENDING, NOTE_BIT_USR2 },
    };
    for (u32 i = 0; i < sizeof(pairs) / sizeof(pairs[0]); i++) {
        if ((flags & pairs[i].latch) &&
            !(__atomic_load_n(&t->note_mask, __ATOMIC_RELAXED) & (1ull << pairs[i].bit)))
            return pairs[i].latch;
    }
    return 0;
}

#ifdef KERNEL_TESTS
u32 notes_latch_for_test(u32 flags, const struct Thread *t) { return notes_latch_for(flags, t); }
#endif

// ARCH 8.8.2 (vote 35): commit the Proc's death by a terminate latch. One
// compare-and-swap on proc_flags, the word every latch write changes
// (notes_latch_write_locked), sets PROC_FLAG_TERMINATE_COMMITTED and leaves armed
// only the latch acted on: `forced` for a thread-directed note, otherwise the
// first latch `t` has unmasked in the word the swap compares. True once the death
// is committed, by this call or an earlier one; false when no such latch is left,
// because a handler's or the notes fd's re-read cleared it first. Lock-free, so
// every reader of the death predicate commits, whatever lock it holds.
static bool notes_commit_latch(struct Proc *p, const struct Thread *t, u32 forced) {
    u32 old = __atomic_load_n(&p->proc_flags, __ATOMIC_ACQUIRE);
    for (;;) {
        if (old & PROC_FLAG_TERMINATE_COMMITTED) return true;
        u32 latch = forced ? forced : notes_latch_for(old, t);
        if (latch == 0) return false;
        u32 nw = (old & ~PROC_FLAG_TERMINATE_PENDING_MASK) | latch |
                 PROC_FLAG_TERMINATE_COMMITTED;
        if (__atomic_compare_exchange_n(&p->proc_flags, &old, nw, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return true;
    }
}

// A thread about to die of `name`'s default commits that death first, under
// q->lock, before it lets the lock go: the note stays queued while the Proc
// dies, and a peer's tail that met it after a handler arrived would otherwise
// hand it to the handler (notes_tail_yield_or_die_locked refuses once this is
// set). Answers the note to die of: `name`, or the death a peer committed first.
// A note with no latch (`kill`) is never caught, and needs no commit.
static const char *notes_commit_note_locked(struct Proc *p, const struct Thread *t,
                                            const char *name) {
    u32 latch = notes_name_terminate_latch(name);
    if (latch == 0) return name;
    (void)notes_commit_latch(p, t, latch);
    return notes_death_committed(p);
}

// thread_die_pending's two note legs, read and not acted on: `t` decides its own death.
bool notes_lets_a_fatal_in(struct Proc *p, const struct Thread *t) {
    return notes_latch_for(__atomic_load_n(&p->proc_flags, __ATOMIC_ACQUIRE), t) != 0 ||
           notes_direct_fatal_name(p, t) != NULL;
}

// The widened #811 death predicate (ARCH 8.8.1 + 8.8.2). LOCK-FREE: atomic
// loads of group_exit_msg + proc_flags, the commit's compare-and-swap, and the
// OWNER-read note_mask (`t` is
// always the calling thread at every site -- sleep/tsleep's register-then-
// observe, torpor's post-register check, the 9P reader's unwind decision --
// and once the thread is linked note_mask is written ONLY by its owner -- the
// writers, and the creator's store before the link, are listed at
// Thread.note_mask in thread.h -- never while it is inside one of those waits).
// A masked thread reads false from the latch
// leg until a death is committed: it neither unwinds nor terminates until it
// unmasks (masking defers -- matching the EL0-return tail, which also applies
// the observing thread's mask, so a latch-woken thread never unwinds into a
// tail that refuses to act). A committed death, like group_exit_msg, which is
// checked FIRST, ignores the mask, and el0_return_die_check ends every thread
// by it (death is not deferrable; N-4).
bool thread_die_pending(struct Thread *t) {
    if (!t) return false;
    // #68 F1: the exit-close window is ORDERLY FINALIZATION, not duress.
    // group_exit_msg is set on EVERY SYS_EXIT_GROUP (a clean exit_group(0)
    // included), and the LS-5 interrupt default-terminate path calls
    // exits() with the terminate LATCH deliberately still armed -- so
    // without this gate the closing thread's dev9p write-behind flush and
    // Tclunk sends short-circuited (client_self_dying), silently dropping
    // staged writes and leaking server-side fids on every normal
    // multi-thread exit AND every Ctrl-C'd default-terminate. The gate
    // suppresses BOTH death legs while set, so the final close's
    // sends/waits behave like a live thread's and the parent's wait returns
    // after the flush (I-38). A server that never answers would park the
    // dying Proc there; a kill that finds the Proc already terminating sets
    // PROC_FLAG_EXIT_CLOSE_FORCED (proc_group_kill), and from then on the
    // death legs reach the close again, which hands what it cannot finish
    // to the closer (ARCH 7.9.1 parts B and C). A wait under death_held is
    // held against every death, forced or not: loom_free's SQPOLL kthread
    // join, which abandoned would free a live Thread. Only the owning thread sets or
    // clears either flag and every caller passes self, so the reads need no
    // synchronization; the forced bit is published before the death wake.
    if (thread_death_held(t)) return false;
    struct Proc *p = t->proc;
    if (!p) return false;
    if (__atomic_load_n(&p->group_exit_msg, __ATOMIC_ACQUIRE) != NULL)
        return true;
    // An exec by another thread holds the Proc (ARCH 7.3.3): this thread dies
    // as a group-death victim does, and, like group death, ignores the mask.
    if (proc_exec_dooms(p, t))
        return true;
    // kproc never takes the latch leg (RW-0 F3 defense-in-depth): the sole
    // arm site (notes_arm_intr_terminate_locked) already refuses kproc, but
    // a future arm path that forgot the guard would otherwise put every
    // kernel kthread sleep into perpetual *_INTR unwind -- and kproc threads
    // never EL0-return, so the latch could never be consumed.
    if (p != kproc()) {
        u32 flags = __atomic_load_n(&p->proc_flags, __ATOMIC_ACQUIRE);
        // ARCH 8.8.2 (vote 35): a committed death ends every thread's waits, its
        // mask notwithstanding, as group death does.
        if (flags & PROC_FLAG_TERMINATE_COMMITTED) return true;
        // Reading true for a latch commits the death, so no reader of this
        // predicate hands out an answer given on the footing of a death that a
        // handler installed a moment later would revoke. If the latch's clear
        // wins the swap, the thread is not dying.
        if (notes_latch_for(flags, t) != 0 && notes_commit_latch(p, t, 0))
            return true;
        // A note aimed at this thread alone: its post wakes only this thread, and
        // the commit, by the note's own latch armed by the swap, ends every peer's
        // next wait too. The tail's exits_note runs the group's one death.
        const char *dname = notes_direct_fatal_name(p, t);
        if (dname) {
            u32 dlatch = notes_name_terminate_latch(dname);
            return dlatch == 0 || notes_commit_latch(p, t, dlatch);
        }
    }
    return false;
}

bool thread_death_reaches(struct Thread *t) {
    return t && t->proc && t->proc != kproc() && !thread_death_held(t);
}

// A stopped thread keeps its stop when an interrupt arrives, and a parent
// suspend must not return on a latch a peer can revoke (DEBUG-FS-DESIGN 5g), so
// the waits that honour that ask only this: group death, which nothing revokes,
// or an exec's doom, which only the swap clears and only once this thread is
// gone (ARCH 7.3.3).
bool thread_group_death_pending(struct Thread *t) {
    if (!t || thread_death_held(t)) return false;
    struct Proc *p = t->proc;
    return p && (__atomic_load_n(&p->group_exit_msg, __ATOMIC_ACQUIRE) != NULL ||
                 proc_exec_dooms(p, t));
}

bool thread_death_decided(struct Thread *t) {
    if (thread_group_death_pending(t)) return true;
    return t && t->proc && !thread_death_held(t) && notes_death_committed(t->proc) != NULL;
}

void notes_fault_dying_latch(struct Thread *t) {
    if (!t) return;
    struct Proc *p = t->proc;
    if (!p || p == kproc()) return;
    // The page-in's true read committed the death (ARCH 8.8.2), so the thread dies
    // of the note it names, whatever the queue holds now: a handler installed since
    // leaves no pick, and the instruction would re-execute into the same fault.
    const char *committed = notes_death_committed(p);
    if (committed) exits_note(committed);
}

// item 11 (ARCH 8.8.3): the NON-death sibling of thread_die_pending. True iff a
// CAUGHT, deliverable note of a family UNMASKED for THIS thread is queued -- so
// a caught-note-interruptible sleep should unwind SLEEP_NOTEINTR, return
// -T_E_INTR, and deliver the note at its EL0-return tail WITHOUT dying.
//
// LOCK-FREE, exactly as thread_die_pending: acquire-load proc_flags (pairs with
// notes_arm_caught_note_locked's RELEASE arm), OWNER-read note_mask (written
// only by the owning thread -- see the thread_die_pending contract). The
// caught-note sub-field is per-family; `& ~note_mask` drops the families this
// thread deferred. Gated off for kproc, for the exit_close_active finalization
// window (a closing thread must not EINTR-unwind its orderly handle close) even
// once a kill forces it -- a forced close unwinds as a death, never for a caught
// note -- and for loom_free's kthread join. DISJOINT from thread_die_-
// pending by construction: a caught bit is armed ONLY for a caught note, which
// the terminate arm refuses -- so no note ever sets both a terminate latch and
// a caught bit, and death (checked FIRST at every sleep site) always wins.
static bool notes_caught_pending_for(struct Proc *p, const struct Thread *t) {
    if (notes_direct_caught(p, t)) return true;
    u32 caught = ((u32)__atomic_load_n(&p->note_caught, __ATOMIC_ACQUIRE) &
                  CAUGHT_LATCH_MASK) >> CAUGHT_LATCH_SHIFT;
    return (caught & ~t->note_mask & NOTE_MASK_SUPPORTED) != 0;
}

VISIBLE_IF_KERNEL_TESTS
bool thread_caught_note_deliverable(struct Thread *t) {
    if (!t) return false;
    if (t->exit_close_active || t->death_held) return false;
    // ARCH 8.8.3 (signal(7)'s list): only a wait whose syscall is one a signal
    // may interrupt unwinds for a caught note. Every other wait -- socket(),
    // open(), a regular file's read(), any page-in -- rides the note out and
    // can only be killed, as Linux's TASK_KILLABLE sleeps can; the note then
    // delivers at the syscall's EL0-return tail. Owner-read: the sleep sites
    // evaluate this on `t` itself.
    if (!t->note_interruptible) return false;
    // A note that the N-3 re-entrancy guard will refuse to deliver is NOT
    // deliverable, and treating it as such is a read-interrupt LIVELOCK: the
    // sleep-interrupt predicate returns SLEEP_NOTEINTR, the op unwinds to EL0
    // to deliver -- where notes_deliver_at_el0_return hits `if (t->in_handler)
    // return` and re-queues the note -- so the very next blocking read is
    // interrupted again, and again, with zero forward progress (measured: a
    // pouch shell whose SIGINT handler escaped its frame without rt_sigreturn
    // left in_handler stuck, and the child_exit from a finished `uname | tr`
    // stormed its pts read ~40% of runs). Gate the sleep interrupt on the SAME
    // condition the delivery site does: a note is deliverable only when no
    // handler is running. When in_handler later clears (rt_sigreturn) the note
    // delivers at the next EL0-return; the sleeping read meanwhile parks and
    // wakes on data, exactly as a no-caught-note read would.
    if (t->in_handler) return false;
    struct Proc *p = t->proc;
    if (!p || p == kproc()) return false;
    return notes_caught_pending_for(p, t);
}

VISIBLE_IF_KERNEL_TESTS
bool thread_caught_note_claim(struct Thread *t) {
    if (!thread_caught_note_deliverable(t)) return false;
    struct Proc *p = t->proc;
    if (notes_direct_caught(p, t)) return true;
    u32 flags = __atomic_load_n(&p->note_caught, __ATOMIC_ACQUIRE);
    for (;;) {
        u32 caught  = (flags & CAUGHT_LATCH_MASK) >> CAUGHT_LATCH_SHIFT;
        u32 claimed = (flags & CAUGHT_CLAIM_MASK) >> CAUGHT_CLAIM_SHIFT;
        u32 deliv   = caught & ~t->note_mask & NOTE_MASK_SUPPORTED;
        // A claim this thread holds is its own to unwind on. A wait that claimed
        // and then completed anyway leaves the claim until the call's tail, and
        // the call's next wait must not refuse the note only it may unwind for.
        if (deliv & t->note_claim) return true;
        // A designation becomes the claim when its thread unwinds for it: the
        // posting walk set the claim bit on this thread's behalf, so no CAS is
        // owed. The claim is recorded before the designation goes, so the
        // family's bit always has a holder (the walk's re-wake looks for one).
        u16 tgt = (u16)(__atomic_load_n(&t->note_target, __ATOMIC_ACQUIRE) & deliv);
        if (tgt) {
            __atomic_store_n(&t->note_claim, (u16)(t->note_claim | tgt), __ATOMIC_RELAXED);
            __atomic_and_fetch(&t->note_target, (u16)~tgt, __ATOMIC_RELEASE);
            return true;
        }
        u32 open    = deliv & ~claimed;
        if (open == 0) return false;   // every family deliverable here is taken
        u32 fam = open & (~open + 1u); // the lowest: any one family unwinds us
        if (__atomic_compare_exchange_n(&p->note_caught, &flags,
                                        flags | (fam << CAUGHT_CLAIM_SHIFT),
                                        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&t->note_claim, (u16)(t->note_claim | fam), __ATOMIC_RELAXED);
            return true;
        }
        // `flags` now holds the fresh word: a post, a drain or a peer's claim.
    }
}

// bug-2 (VIVARIUM.md §6.23): detect a PHENO_LINUX note handler that ESCAPED its
// frame -- siglongjmp'd to an ancestor sigsetjmp point without rt_sigreturn --
// so in_handler is stuck true (it is cleared ONLY by notes_noted_restore/exec)
// and the N-3 re-entrancy guard would otherwise refuse EVERY future caught-note
// delivery for the life of the guest (permanent signal-deafness + a
// NOTE_QUEUE_DEPTH pile-up). The caller clears in_handler on a true return.
//
// note_saved_sp_el0 is the PRE-handler sp captured at delivery; the handler is
// launched at ctx->sp = sigframe BELOW it, and nested/deep handlers only push
// lower -- so a LIVE handler is ALWAYS below the saved sp. A siglongjmp target
// must be an ANCESTOR frame ON THAT STACK (jumping to a returned env is UB) --
// older, hence higher -- so a same-stack escape is ALWAYS at or above it: total
// discrimination for a single-contiguous-stack guest, not a heuristic. Both
// operands are the SP_EL0 bank (exception_context.sp is KERNEL_ENTRY's mrs
// sp_el0; the kernel runs EL1h), so the compare is never across banks.
//   F1 (audit): the claim fails ACROSS stacks -- a swapcontext from a handler to
//   a HIGHER-addressed separate stack (a suspended coroutine, not an
//   abandonment) also trips >=, false-clearing in_handler -> a nested delivery
//   overwrites the single note_saved_* slot. Contained (guest-self-corruption,
//   validated user VA, per-Thread, kill-immune) + exotic (no v1.0 target does
//   signal-driven cross-stack coroutine switching). Documented VIVARIUM 6.23 +
//   the section-9 DEGRADED row; the VMA-same-stack hardening is tracked for v1.x.
//
// LOAD-BEARING: this soundness rests on the handler running on the SAME stack as
// the pre-handler sp, which holds only while sigaltstack is unserved. The static
// assert ties this detector to the sigaltstack row so a renumber trips the build;
// the disposition (that 132 resolves to ENOSYS, not a served alt-stack) is pinned
// by the runtime regression in test_notes.c -- a table-row VALUE cannot be
// _Static_asserted. Anyone serving sigaltstack must revisit this and §6.23.
_Static_assert(VIV_LINUX_SIGALTSTACK == 132,
               "bug-2 escape-detector: sigaltstack must stay unserved (its "
               "ENOSYS is load-bearing for the sp-comparison); revisit "
               "thread_note_handler_escaped + VIVARIUM.md 6.23 before serving it");
bool thread_note_handler_escaped(const struct Thread *t, u64 sp_el0) {
    if (!t || !t->in_handler) return false;
    struct Proc *p = t->proc;
    if (!p || p->phenotype != PHENO_LINUX) return false;
    return sp_el0 >= t->note_saved_sp_el0;
}

// 11b-9p (item 11): the caught-note sleep unwind returns -T_E_INTR to userspace;
// gate it on a reader that expects EINTR, which is one whose note the table says
// is caught (ARCH 8.8.3). The row is the per-note answer, thread_caught_note_-
// deliverable's latch has read it, and a Proc no table governs has said nothing.
bool proc_caught_note_eintr_ready(struct Proc *p) {
    return p && notes_table_governs(p);
}

// NINTR's promise, for a wait of the call in hand: the gates are the caught note's own.
// It stays for the whole call, as a note's claim does.
static bool thread_wait_breaks(const struct Thread *t) {
    return (t->note_break & NOTE_BREAK_NOW) &&
           thread_caught_wait_kind(t, true) == CAUGHT_WAIT_UNWINDS;
}

bool thread_caught_note_unwinds(struct Thread *t) {
    if (!t || !proc_caught_note_eintr_ready(t->proc)) return false;
    if (!thread_wait_breaks(t) && !thread_caught_note_claim(t)) return false;
    t->note_call_unwound = true;
    return true;
}

// ARCH 8.8.3: did this call's wait unwind, is the call one to re-issue, and did it
// come back as the unwind left it? The test is the mark, never the return register
// alone: anything can put -4 there, a 9P server's Rlerror(4) among them, and that is
// an error to report. A wait that moved bytes and then unwound returns its count with
// the mark set, so the register is asked too. A call that NINTR promised not to wait has
// that answer for its caller: it is never re-issued, whichever note comes at its tail.
static bool notes_call_unwound_eintr(const struct exception_context *ctx, const struct Thread *t) {
    return t->note_call_unwound && !(t->note_break & NOTE_BREAK_NOW) &&
           ctx->regs[0] == (u64)-(s64)T_E_INTR;
}

// The tail runs nothing for such an sp: it delivers nothing and discards nothing.
static bool notes_tail_refuses_sp(const struct exception_context *ctx) {
    return ctx->sp == 0 || ctx->sp >= UACCESS_USER_VA_TOP || ctx->sp < (u64)NOTE_NAME_MAX;
}

static bool notes_call_restarts(const struct exception_context *ctx, const struct Thread *t) {
    return notes_call_unwound_eintr(ctx, t) && t->note_restartable;
}

// The svc runs again, as Linux's do_signal has it: its x1..x8 are as the caller
// left them. Before any save of the context, so a handler's return re-issues it.
static void notes_call_rewind(struct exception_context *ctx, const struct Thread *t) {
    ctx->elr    -= 4u;
    ctx->regs[0] = t->note_call_x0;
}

// ARCH 8.8.3: the kind of wait `t` is entering. UNWINDS exactly when every
// gate of thread_caught_note_unwinds that cannot change during the wait passes:
// the caller opted in (caught_ok), the call is on signal(7)'s list, and no
// handler, exit close or kthread join holds the thread. What is left can change:
// per family, the mask, the queued note and the claim, which the walk re-checks.
// The calls of a native Proc no table governs are given no class, so its waits
// hold until they end, and a peer's first row in the meantime does not reach
// them (SYS_NOTE_DISPOSE says so to the program).
u8 thread_caught_wait_kind(const struct Thread *t, bool caught_ok) {
    if (!caught_ok || !t->note_interruptible || t->in_handler ||
        t->exit_close_active || t->death_held)
        return CAUGHT_WAIT_HOLDS;
    struct Proc *p = t->proc;
    if (!p || p == kproc())
        return CAUGHT_WAIT_HOLDS;
    return CAUGHT_WAIT_UNWINDS;
}

// Give up the families in `mine`, already cleared from `t`'s claim and
// designation, and walk the Proc again if a note of one is still queued. The
// walk skips `skip`. Called with no lock held.
static void notes_drop_families(struct Thread *t, u32 mine, struct Thread *skip) {
    struct Proc *p   = t->proc;
    u32          was = __atomic_fetch_and(&p->note_caught,
                                          ~(mine << CAUGHT_CLAIM_SHIFT),
                                          __ATOMIC_ACQ_REL);
    u32 caught = (was & CAUGHT_LATCH_MASK) >> CAUGHT_LATCH_SHIFT;
    if ((caught & mine) == 0) return;
    proc_caught_note_walk(p, skip);
}

// ARCH 8.8.3: the hand-off. sleep_common and tsleep_common call this after they
// have published the wait's kind under t->wait_lock and dropped it, when `t`
// holds a designation the wait cannot honour: every family when the wait
// holds, a masked one when it unwinds. The walk re-checks a pick under that
// lock, so it cannot designate `t` again for one of these families until the
// wait ends; a family whose note is still queued goes to another thread now.
void notes_handoff_target(struct Thread *t, u16 keep) {
    u16 drop = (u16)(__atomic_fetch_and(&t->note_target, keep, __ATOMIC_ACQ_REL) & (u16)~keep);
    if (drop == 0 || !t->proc) return;
    notes_drop_families(t, drop, NULL);
}

// ARCH 8.8.3: an exiting thread gives up its claim and its designation at the
// THREAD_EXITING commit. The caller holds p->threads_lock, which every walk
// holds, so no walk can designate `t` after this: the walk refuses an EXITING
// thread.
void notes_exit_drop_locked(struct Thread *t) {
    struct Proc *p = t->proc;
    if (!p || p == kproc()) return;
    ASSERT_TL_HELD(p);
    u32 mine = t->note_claim | __atomic_exchange_n(&t->note_target, 0, __ATOMIC_ACQ_REL);
    __atomic_store_n(&t->note_claim, 0, __ATOMIC_RELAXED);
    if (mine == 0) return;
    u32 was = __atomic_fetch_and(&p->note_caught, ~(mine << CAUGHT_CLAIM_SHIFT),
                                 __ATOMIC_ACQ_REL);
    u32 caught = (was & CAUGHT_LATCH_MASK) >> CAUGHT_LATCH_SHIFT;
    if (caught & mine) proc_caught_note_walk_locked(p, NULL);
}

// The tail's candidate, q->lock held: a queued kill, then the thread's own lowest
// family, then the queue in FIFO order. A thread's own notes come before shared
// ones, as Linux's dequeue_signal takes private before shared. `*direct` is the
// family bit for a note off the word, else -1.
static int notes_tail_candidate_locked(struct Proc *p, struct Thread *t,
                                       struct Note *out, int *direct) {
    *direct = -1;
    int queued = notes_peek_locked(p, t, out);
    if (queued && notes_name_is_kill(out->name)) return 1;
    u32 d = notes_direct_unmasked(t);
    if (d == 0) return queued;
    *direct = __builtin_ctz(d);
    notes_direct_fill(out, (u32)*direct);
    return 1;
}

// Consume the candidate. q->lock serializes the queue, not the word: an
// rt_sigaction on a peer can take a direct bit between the peek and here, and
// then this returns 0 and the caller delivers nothing. Popping whatever came next
// instead would run the handler it built a frame for on some other note.
static int notes_tail_consume_locked(struct Proc *p, struct Thread *t, int direct,
                                     struct Note *out) {
    if (direct < 0) return notes_dequeue_locked(p, t, out);
    u16 b = (u16)(1u << (u32)direct);
    if ((__atomic_fetch_and(&t->note_direct, (u16)~b, __ATOMIC_ACQ_REL) & b) == 0) return 0;
    notes_direct_fill(out, (u32)direct);
    return 1;
}

#ifdef KERNEL_TESTS
// The candidate + consume split with q->lock around each, as the tail holds it
// across both: a test runs a discard between them, which is the race they exist
// for. A kernel test's own thread has no tail to drive them.
int notes_tail_candidate_for_test(struct Proc *p, struct Thread *t, struct Note *out,
                                  int *direct) {
    spin_lock(&p->notes->lock);
    int r = notes_tail_candidate_locked(p, t, out, direct);
    spin_unlock(&p->notes->lock);
    return r;
}
int notes_tail_consume_for_test(struct Proc *p, struct Thread *t, int direct,
                                struct Note *out) {
    spin_lock(&p->notes->lock);
    int r = notes_tail_consume_locked(p, t, direct, out);
    spin_unlock(&p->notes->lock);
    return r;
}
#endif

// Put a consumed candidate back after a push that faulted. Native only. A peer's
// SYS_NOTE_DISPOSE can have ignored the note while it was out, and found no bit to
// discard: the next tail reads the row and discards it, so the bit may go back. A
// peer may have opened the note fd while it was out, and nothing reads a word
// then: the mark stores its flag under
// q->lock, so a flag not seen here means the mark's walk is still to come and
// moves the bit itself.
static void notes_tail_unconsume_locked(struct Proc *p, struct Thread *t, int direct,
                                        const struct Note *n) {
    if (direct >= 0) {
        if (proc_is_self_managing_notes(p)) {
            notes_move_to_queue_locked(p, n->name);
            return;
        }
        __atomic_or_fetch(&t->note_direct, (u16)(1u << (u32)direct), __ATOMIC_RELEASE);
        return;
    }
    (void)notes_reenqueue_head_locked(p->notes, n);
    // item 11 (round F2): the pop drained the caught latch, but the note is back
    // in the queue -- re-arm so a re-blocking sleep_noteintr stays interruptible
    // for it. This native path runs only with a live handler, so the re-arm sets
    // the bit (arm re-checks handler/self-mgmt).
    notes_arm_caught_note_locked(p, n->name);
}

#ifdef KERNEL_TESTS
void notes_tail_unconsume_for_test(struct Proc *p, struct Thread *t, int direct,
                                   const struct Note *n) {
    spin_lock(&p->notes->lock);
    notes_tail_unconsume_locked(p, t, direct, n);
    spin_unlock(&p->notes->lock);
}
#endif

// SA_RESETHAND's store, a disposition write like rt_sigaction's: a second instance
// of the note, queued or on a peer's word, is judged by the default now. In the
// hold of q->lock that consumed the note, which a post and a peer's delivery read
// the row under, so two threads cannot both find the row caught. The caller rereads
// (notes_disposition_reread) once it has dropped the lock.
static void notes_handler_resets_locked(struct Proc *p, enum viv_signote sn) {
    struct viv_sigtab *tab = __atomic_load_n(&p->sigtab, __ATOMIC_ACQUIRE);
    struct viv_ksigaction dfl = { .handler = VIV_SIG_DFL, .flags = 0,
                                  .restorer = 0, .mask = 0 };
    (void)viv_sigtab_set(tab, sn, &dfl);
}

#ifdef KERNEL_TESTS
void notes_handler_resets_for_test(struct Proc *p, u32 sn) {
    spin_lock(&p->notes->lock);
    notes_handler_resets_locked(p, (enum viv_signote)sn);
    spin_unlock(&p->notes->lock);
    (void)notes_disposition_reread(p);
}
#endif

// ARCH 8.8.3: the mask the interrupted code runs under, which a delivery saves and
// a frame reports: a wait's own mask is the call's, and ended with the call.
static u64 notes_interrupted_mask(const struct Thread *t) {
    return (t->note_wait_flags & NOTE_WF_MASK_HELD) ? t->note_saved_mask : t->note_mask;
}

// The mask a handler of `name` runs under. A phenotype's as Linux's signal_delivered has
// it; a native row's is the row's and the note's own family (ARCH 8.8.3).
static u64 notes_handler_mask(const struct Proc *p, const struct Thread *t, const char *name,
                              const struct viv_ksigaction *act) {
    if (p->phenotype == PHENO_LINUX)
        return vivarium_handler_mask(t->note_mask, act->mask, act->flags,
                                     viv_signote_to_signal(viv_signote_from_note_name(name)),
                                     &g_viv_notebits);
    u64 mask = t->note_mask | act->mask;
    int own  = notes_name_to_bit(name);
    if (own >= 0 && !(act->flags & VIV_SA_NODEFER)) mask |= 1ull << (u32)own;
    return mask;
}

// A table says what the notes of `p` do, and `p` leaves them to the tail.
//
// A PHENO_LINUX image is never self-managing. Before Design D that held
// by construction (no translation row for SYS_NOTE_OPEN, and a native
// number reaches the table first); since D it is RESTORED BY RESET --
// execve re-decides the phenotype, so a native image that opened its
// notes fd can be followed by a Linux image in the same Proc, and
// proc_exec_drop_image_state clears the mark at every image load (audit
// F1) so that image never finds the tail's table branch switched off.
// The check is kept: it is the predicate that means "someone else
// consumes this queue", and reading the disposition table would be wrong
// if that were ever true.
static bool notes_disposition_is_tabled(const struct Proc *p) {
    return notes_table_governs(p) && !proc_is_self_managing_notes(p);
}

// The handler that a table has for `name`, with its row in `act`, and in `next` the mask that
// `t` goes on with: that handler's, unless one runs already, or else the mask in force.
//
// The 32-byte entry: the cross-Proc readers (notes_post's SIG_IGN
// hook and its siblings) touch one naturally-aligned u64, the handler
// word (single-copy-atomic on aarch64 -- old or new, never torn). This
// reader takes all four fields, and since N-3 admitted CLONE_THREAD a
// peer thread of this Proc CAN be inside viv_sigtab_set at the same
// moment: it stores flags/restorer/mask RELAXED and then the handler
// RELEASE, so a delivery that loaded the OLD handler can pair it with
// the NEW flags/mask (an SA_SIGINFO handler entered with one argument
// is the visible failure). The paragraph that stood here said no peer
// could exist; that stopped being true at N-3 and the tearing is an
// OPEN, tracked item (the sigtab tearing round) -- a seqlock over the
// entry, or the socktab's lock discipline, is the shape of the close.
static bool notes_row_handler_locked(struct Proc *p, const struct Thread *t, const char *name,
                                     struct viv_ksigaction *act, u64 *next) {
    *next = t->note_mask;
    if (!notes_disposition_is_tabled(p)) return false;
    const struct viv_sigtab *tab = __atomic_load_n(&p->sigtab, __ATOMIC_ACQUIRE);
    if (!viv_sigtab_note_handler(tab, viv_signote_from_note_name(name), act) ||
        !notes_row_has_taker(p, act->handler))
        return false;
    if (!t->in_handler) *next = notes_handler_mask(p, t, name, act);
    return true;
}

// Does the tail drop a note that has no handler and look at the next one? In a Proc whose
// table governs: one that its row ignores, or whose default does nothing.
static bool notes_tail_discards(const struct Proc *p, const char *name) {
    if (!notes_disposition_is_tabled(p)) return false;
    return viv_sigtab_note_ignored(__atomic_load_n(&p->sigtab, __ATOMIC_ACQUIRE),
                                   viv_signote_from_note_name(name)) ||
           notes_default_action(name) == NOTE_DFL_IGNORE;
}

// The note that `t`'s tail, which is next, would end the Proc by, or NULL: a fatal one that
// `t` lets in, unless a handler comes first whose mask holds it. That death is committed.
// What the tail would drop on its way to that note is dropped here. NULL also while a stop
// is in force: that tail parks before it looks at a note.
VISIBLE_IF_KERNEL_TESTS
const char *notes_dies_at_the_tail(struct Thread *t) {
    struct Proc *p = t->proc;
    if (!p || !p->notes || proc_stop_owned(p)) return NULL;
    spin_lock(&p->notes->lock);
    const char *fatal = notes_terminate_note_name_locked(p, t);
    struct Note first;
    int direct;
    while (fatal && notes_tail_candidate_locked(p, t, &first, &direct)) {
        struct viv_ksigaction act;
        struct Note drop;
        u64 next;
        if (!notes_row_handler_locked(p, t, first.name, &act, &next) &&
            notes_tail_discards(p, first.name) &&
            notes_tail_consume_locked(p, t, direct, &drop))
            continue;
        fatal = notes_terminate_pending_under_locked(p, t, next);
        if (fatal) fatal = notes_commit_note_locked(p, t, fatal);
        break;
    }
    spin_unlock(&p->notes->lock);
    return fatal;
}

// Where a peer's step decides: after a delivery gave up q->lock, and after a wait for notes
// that slept, before it looks once more. A test runs a function there.
#ifdef KERNEL_TESTS
static void (*g_notes_test_window)(struct Proc *p, enum notes_test_window where);

void notes_test_set_window(void (*fn)(struct Proc *p, enum notes_test_window where)) {
    __atomic_store_n(&g_notes_test_window, fn, __ATOMIC_RELEASE);
}

static void notes_test_window(struct Proc *p, enum notes_test_window where) {
    void (*fn)(struct Proc *, enum notes_test_window) =
        __atomic_load_n(&g_notes_test_window, __ATOMIC_ACQUIRE);
    if (fn) fn(p, where);
}
#else
#define notes_test_window(p, where) ((void)0)
#endif

// The one way into a handler's mask, and what NINTR promised the interrupted code waits with
// it. SYS_NOTED's restore is the one way out. The caller holds q->lock since the tail's look
// at what is queued. A look for others (proc_job_stop_queued) comes after its own hold, so it
// sees this mask, or the look saw what it did: with the mask stored later, a stop let out in
// between would pass this thread by on the mask that is going, and its handler would sleep
// over it.
static void notes_handler_mask_enter(struct Thread *t, u64 handler_mask) {
    t->note_break       = (t->note_break & NOTE_BREAK_NEXT) ? NOTE_BREAK_SAVED : 0u;
    t->note_saved_mask  = notes_interrupted_mask(t);
    t->note_wait_flags &= (u8)~NOTE_WF_MASK_HELD;
    t->note_mask        = handler_mask;
}

#ifdef KERNEL_TESTS
u64 notes_interrupted_mask_for_test(const struct Thread *t) {
    return notes_interrupted_mask(t);
}
void notes_handler_mask_enter_for_test(struct Thread *t, u64 handler_mask) {
    notes_handler_mask_enter(t, handler_mask);
}
static u32 g_frame_holds;
u32 notes_frame_holds_for_test(void) { return g_frame_holds; }
#endif

// Both kinds of handler get a frame that is written under q->lock, where a fault may not
// sleep. While a fork copies the space every fault has to (ARCH 6.5), so no copy may run from
// before the first store until after the last. False: one does.
static bool notes_frame_begin(struct Proc *p) {
    if (p->as && !addrspace_try_hold_copies(p->as)) return false;
#ifdef KERNEL_TESTS
    if (p->as) g_frame_holds = __atomic_load_n(&p->as->copy_holds, __ATOMIC_RELAXED);
#endif
    return true;
}
static void notes_frame_end(struct Proc *p)   { if (p->as) addrspace_let_copies(p->as); }

// VIVARIUM V-6c: deliver the head note to a Linux-phenotype handler.
//
// Enters with q->lock HELD and the note still queued; releases it. *copy: a fork copies the
// space, and nothing is done. The caller has established that `act` is a real handler
// (not SIG_DFL/SIG_IGN).
//
// The frame is written for READING and `rt_sigreturn` restores from the
// per-Thread snapshot below -- so no field of the user frame ever reaches
// pstate, pc or sp, and §8's "reject any frame that would elevate" obligation
// is discharged structurally rather than by a validator. See VIVARIUM.md §6.22.
//
// True asks for the tail's next pass: SA_RESETHAND let out a stop that was queued behind
// this note, and the thread must park before the handler's first instruction.
static bool notes_deliver_linux_locked(struct exception_context *ctx,
                                       struct Proc *p, struct Thread *t,
                                       struct NoteQueue *q,
                                       enum viv_signote sn,
                                       const struct viv_ksigaction *act,
                                       int direct, bool *copy) {
    u64 signum = viv_signote_to_signal(sn);
    if (signum == 0) {                  // defence in depth: no entry can exist
        spin_unlock(&q->lock);          // for a note no signal maps to
        return false;
    }

    // The Linux aarch64 stack layout, growing DOWN from the interrupted sp:
    //     sp0
    //     [ frame_record { fp, lr } ]   <- next_frame, keeps the chain walkable
    //     [ rt_sigframe             ]   <- sigframe, and the handler's own sp
    u64 sp0 = ctx->sp;
    if (sp0 < (u64)VIV_SIGFRAME_TOTAL + 16u) {     // +16 for the align-down slack
        spin_unlock(&q->lock);
        return false;                    // note stays queued; retried next tail
    }
    u64 next_frame = (sp0 - VIV_FRAME_RECORD_SIZE) & ~(u64)0xf;
    u64 sigframe   = next_frame - VIV_SIGFRAME_SIZE;
    if (sigframe == 0 || sigframe >= next_frame ||
        next_frame >= UACCESS_USER_VA_TOP) {
        spin_unlock(&q->lock);
        return false;
    }
    if (!notes_frame_begin(p)) {
        spin_unlock(&q->lock);
        *copy = true;
        return false;
    }

    // Build in kernel memory, then ONE copy-out. The alternative -- the
    // per-byte loop the Plan 9 path uses for its 16-byte name -- would be ~600
    // store calls with q->lock held.
    struct viv_sigframe_head frame;
    // A rewind first, so the frame's uc_mcontext names the svc, as Linux's does. A
    // failure below puts it back: the note stays queued and armed, and a rewind
    // that outlived it would re-issue into an unwind with no return to EL0.
    bool rewound = (act->flags & VIV_SA_RESTART) && notes_call_restarts(ctx, t);
    u64  unwound_x0 = ctx->regs[0];
    if (rewound) notes_call_rewind(ctx, t);
    vivarium_build_sigframe(&frame, signum,
                            viv_notemask_to_sigset(notes_interrupted_mask(t), &g_viv_notebits),
                            ctx->regs, ctx->sp, ctx->elr, ctx->spsr);

    // uaccess faults here route through p->as->lock (acyclic with q->lock) and
    // the buddy allocator is non-blocking, so holding q->lock across the copy is
    // safe -- the same argument the note-name push makes.
    //
    // It additionally depends on a property of the FAULT ARM the target lands
    // in, not on the memory being anonymous: the arm must have NO SLOW PATH.
    // Sleeping under a spinlock is fatal, and REVENANT's BURROW_TYPE_FILE arm
    // sleeps -- it pins the Burrow and issues a death-interruptible dev->read.
    // Both arms a guest stack can reach are free of that:
    //
    //   BURROW_TYPE_ANON       eager, exec_map_user_stack's initial stack.
    //   BURROW_TYPE_ANON_LAZY  demand-zero, and the arm a phenotyped guest is
    //                          MORE likely to be in than the eager one -- V-2d
    //                          routes mmap(PROT_READ|PROT_WRITE, ANONYMOUS) to
    //                          sys_burrow_attach_lazy_for_proc, so a guest
    //                          running on a makecontext/coroutine stack (the
    //                          obvious use of anonymous mmap) faults HERE.
    //                          Its fill is alloc_pages + install entirely under
    //                          the already-held as->lock: no read, no pin, no
    //                          slow path (fault.c, the ANON_LAZY case).
    //   BURROW_TYPE_ANON_SHARED  demand-zero shared memory (MAP_SHARED|
    //                          MAP_ANONYMOUS, votes 117 + 119): the same fill
    //                          under the held as->lock plus the payer record's
    //                          charge, a spinlock -- no read, no pin, no sleep.
    //
    // File-backed is excluded separately and for a different reason: no
    // WRITABLE mapping is file-backed at v1.0 (REVENANT backs text and R-only
    // rodata), and a copy-out to a read-only page faults without ever entering
    // a demand-page fill. A future arm that acquires a blocking fill -- anon
    // COW, pageout -- has to be checked against THIS site, which is why the
    // property is stated as "which arm" rather than "which memory".
    u64 fr[2] = { ctx->regs[29], ctx->regs[30] };   // fp, lr of the interrupted frame
    const bool wrote = uaccess_copy_out(sigframe, &frame, sizeof(frame)) == 0 &&
                       uaccess_copy_out(next_frame, fr, sizeof(fr)) == 0;
    notes_frame_end(p);
    if (!wrote) {
        spin_unlock(&q->lock);
        if (rewound) { ctx->elr += 4u; ctx->regs[0] = unwound_x0; }
        return false;                    // nothing consumed yet -- see below
    }

    // Consume LAST. Everything that can fail has already succeeded, so unlike
    // the Plan 9 path there is no re-enqueue case to get wrong: a failure above
    // simply leaves the note queued for the next return to EL0.
    struct Note popped;
    if (!notes_tail_consume_locked(p, t, direct, &popped)) {
        spin_unlock(&q->lock);
        if (rewound) { ctx->elr += 4u; ctx->regs[0] = unwound_x0; }
        return false;
    }
    if (act->flags & VIV_SA_RESETHAND) notes_handler_resets_locked(p, sn);
    // The handler-time MASK (Linux signal_delivered: blocked |= sa_mask, and
    // the delivered signal itself unless SA_NODEFER). The frame's uc_sigmask
    // above was built from the PRE-handler mask, and that is what the
    // phenotype's rt_sigreturn puts back (notes_noted_restore, from
    // note_saved_mask -- the frame is written for reading). Under a wait's own mask
    // it is built on that mask, and what goes back is the thread's, as sigsuspend
    // has it. What this changes
    // is the mask a running handler OBSERVES and PASSES ON: rt_sigprocmask
    // reads inside the handler, an execve from inside it (the image inherits
    // mask|sa_mask|sig, as on Linux), a fork from inside it (the child inherits
    // the handler-time mask and ITS sigreturn restores the saved one) -- and a
    // handler's own rt_sigprocmask no longer outlives the handler. Delivery
    // itself is unchanged: the in_handler guard above still holds every caught
    // note for the handler's duration (VIVARIUM 6.22's stated conservative
    // imprecision), so the mask cannot admit a nested delivery here. A default
    // stop is no delivery, and one that this mask lets in is taken.
    notes_handler_mask_enter(t, notes_handler_mask(p, t, popped.name, act));
    spin_unlock(&q->lock);
    notes_test_window(p, NOTES_WINDOW_DELIVERED);
    t->note_call_unwound = false;       // a handler answers for the call now

    // SS first: a step-resume that meets this note stops at the handler's
    // entry, and the saved context never carries the bit (DEBUG-FS-DESIGN 5.5).
    ctx->spsr &= ~SPSR_EL1_SS;
    // The kernel-side save that makes the frame read-only in effect.
    for (u32 i = 0; i < 31; i++) t->note_saved_regs[i] = ctx->regs[i];
    t->note_saved_sp_el0 = ctx->sp;
    t->note_saved_elr    = ctx->elr;
    t->note_saved_spsr   = ctx->spsr;
    // Task #96: and the FP/SIMD half. Unlike the GP registers above -- which
    // come from the `ctx` snapshot the vector code took at EL0 entry -- these
    // are read from the LIVE hardware registers, which still hold the
    // interrupted EL0 values because the kernel never clobbers V regs
    // (-mgeneral-regs-only; the only SIMD in the tree is cpu_switch_context's
    // own save/restore, which round-trips them). Same invariant that path has
    // relied on since P4-Ic5. Revert-probed: disabling this line keeps the
    // kernel suite green AND keeps the native leg passing, and fails the
    // phenotype prover at exactly L157 -- the two save sites are independent.
    fp_save_area(t->note_saved_fp);
    for (u32 i = 0; i < NOTE_NAME_MAX; i++)
        t->note_handling_name[i] = popped.name[i];
    t->in_handler = true;

    // SA_RESETHAND: Linux restores SIG_DFL before invoking the handler, which is
    // what makes the one-shot `sysv_signal` idiom safe against a second signal
    // arriving mid-handler. The store went in above; this judges what is pending.
    bool stopped = (act->flags & VIV_SA_RESETHAND) && notes_disposition_reread(p);

    // The aarch64 signal-delivery register contract (Linux's setup_return):
    //   x0 = signum, x1 = &siginfo, x2 = &ucontext, x29 = &next_frame->fp,
    //   x30 = the guest's own restorer, sp = the frame, pc = the handler.
    //
    // Linux sets x1/x2 only under SA_SIGINFO and otherwise leaves them holding
    // the interrupted values. We always build the full frame, so pointing at it
    // unconditionally is strictly more defined than that -- a `void h(int)`
    // handler simply ignores them.
    ctx->regs[0]  = signum;
    ctx->regs[1]  = sigframe;                                    // siginfo_t *
    ctx->regs[2]  = sigframe + VIV_SIGINFO_SIZE;                 // ucontext_t *
    ctx->regs[29] = next_frame;
    ctx->regs[30] = act->restorer;   // vivarium_sigaction_decide required it
    ctx->sp       = sigframe;
    ctx->elr      = act->handler;
    // BTYPE: the tail may have stopped EL0 between an indirect branch and its
    // target, and the handler is not that target. The save above keeps it for
    // the restore. The handler is entered with BTYPE 0, as at every syscall
    // return, so it needs no landing pad; Linux's setup_return sets BTYPE_C
    // instead, which would make one mandatory on a guarded page. Otherwise the
    // handler runs with the PSTATE EL0 had, as the Plan 9 note path leaves it.
    ctx->spsr    &= ~SPSR_EL1_BTYPE;
    return stopped;
}

void notes_let_copies(struct Thread *t) {
    if (!t->note_holds_copies) return;
    t->note_holds_copies = false;
    addrspace_let_copies(t->proc->as);
}

// One pass over the queue. *copy, with nothing done: a frame is due, and a fork copies the space.
static bool notes_tail_pass(struct exception_context *ctx, u32 *passes, bool *copy) {
    if (!ctx) return false;
    struct Thread *t = current_thread();
    if (!t || !t->proc || !t->proc->notes) return false;
    struct Proc *p = t->proc;
    struct NoteQueue *q = p->notes;

    // F1 audit close: ctx->sp at this point is the attacker-controllable
    // SP_EL0 the user had at syscall entry. uaccess_store_u8 at EL1
    // does NOT validate user-VA bounds (PAN unconfigured at v1.0), so a
    // userspace process that pre-sets SP to a kernel VA would otherwise
    // get the kernel to write the note name into kernel memory. Reject
    // any ctx->sp that isn't a sane user VA. The bound is intentionally
    // strict -- sp must point well within the user half AND must leave
    // NOTE_NAME_MAX bytes below it for the frame.
    //
    // NB: this validation happens BEFORE the in_handler / queue checks so
    // we cannot miss a delivery due to bound failure on the sp. If sp is
    // bogus AND a kill is queued, the kill stays queued until sp becomes
    // sane -- a misbehaving user can't escape kill, but kill cannot do
    // its work either. That's acceptable: a user with corrupted sp is
    // about to fault anyway.
    if (notes_tail_refuses_sp(ctx)) return false;

    // F9 audit close: acquire-load handler_va so a multi-thread Proc
    // observes a coherent value vs a concurrent SYS_NOTIFY's store.
    u64 handler_va = __atomic_load_n(&p->handler_va, __ATOMIC_ACQUIRE);

again:
    // Peek under q->lock to identify the dispatcher candidate.
    spin_lock(&q->lock);
    struct Note candidate;
    int direct;
    if (!notes_tail_candidate_locked(p, t, &candidate, &direct)) {
        spin_unlock(&q->lock);
        return false;
    }

    // R2-F2 audit close: kill is non-catchable and MUST bypass the
    // in_handler re-entrancy guard. The prior code checked in_handler
    // BEFORE the kill peek, so a Proc whose handler was running (or
    // stuck) became kill-immune. Fix: check kill FIRST; if kill is
    // present, fall through to the kill branch regardless of in_handler.
    //
    // R2-F7 audit close: pop the kill atomically with the peek (under
    // the same q->lock) so a concurrent consumer cannot race-pop it
    // between peek and pop. We then drop q->lock to acquire
    // p->threads_lock for the live_peers check (ARCH 7.3.1 has no
    // threads_lock -> q->lock edge and wants no q->lock -> threads_lock
    // one either). If live_peers > 0, re-enqueue the kill at head; else
    // exits.
    if (notes_name_is_kill(candidate.name)) {
        struct Note kill_popped;
        int kill_got = notes_dequeue_locked(p, t, &kill_popped);
        spin_unlock(&q->lock);
        if (!kill_got) {
            // Defense-in-depth: peek returned kill, dequeue under same
            // lock must return kill too. Reaching here would be a bug.
            return false;
        }
        irq_state_t s = proc_threads_lock(p);
        int live_peers = p->live_threads - 1;   // live_threads counts t
        proc_threads_unlock(p, s);
        if (live_peers != 0) {
            // Re-enqueue the kill at head. This path is defense-in-depth
            // for a kernel-internal poster (or the R3-F3 TOCTOU race
            // against SYS_THREAD_SPAWN): since #241 no SYS_POSTNOTE kill
            // reaches the queue at all -- the cross-Proc arm cascades via
            // proc_group_terminate, and the self-post arm cascades once a
            // peer exists. (The comment here used to say SYS_POSTNOTE
            // "refuses kill to multi-thread Procs at v1.0", which stopped
            // being true when that refusal became a cascade.) The kill
            // stays queued; when peer Threads eventually exit on their
            // own, the survivor picks it up.
            //
            // R3-F4 audit close: extinct on re-enqueue failure. Kill
            // loss is a kernel-fatal invariant violation (N-2 + N-4);
            // a silent drop would let the Proc survive a kill that the
            // poster already received "success" for. Better to crash
            // the kernel deliberately so the bug surfaces.
            spin_lock(&q->lock);
            int re_rc = notes_reenqueue_head_locked(q, &kill_popped);
            spin_unlock(&q->lock);
            proc_wake_or_owe(&q->owed);
            if (re_rc != 0) {
                extinction("notes_deliver_at_el0_return: re-enqueue of "
                           "kill failed (queue full) -- N-2/N-4 violation; "
                           "kernel-fatal rather than silently lose kill");
            }
            return false;
        }
        exits_signalled(NOTE_SIG_KILL, "killed");
        // unreachable
    }

    // bug-2 (VIVARIUM.md §6.23): defense-in-depth handler-escape clear, placed
    // at the exact point the N-3 guard below would otherwise refuse. The EL0-
    // entry clear (viv_linux_dispatch) is the PRIMARY -- it fires before a
    // blocking read can park, which the liveness argument requires; this copy
    // covers a fault-return-before-next-syscall window and self-heals the guard
    // here. ctx->sp was validated as a sane user SP_EL0 above (F1). in_handler is
    // written only by the owning thread, and this tail runs on it, so the clear
    // needs no extra lock; q->lock stays held for the delivery that follows.
    if (thread_note_handler_escaped(t, ctx->sp)) t->in_handler = false;

    // Read once: the stop leg asks what mask the candidate's handler would run under, and
    // the delivery must run that one.
    struct viv_ksigaction act;
    u64  next_mask;
    bool have_handler = notes_row_handler_locked(p, t, candidate.name, &act, &next_mask);

    // The STOP class (tty:susp, tty:ttin), uncaught and with no fd reader. Nothing else consumes it,
    // and it comes before any handler, the one that runs now included, whatever was queued
    // first: Linux's get_signal stops before the program runs an instruction of a handler
    // it has picked. Left behind one, the stop would wait for the handler's end, and then
    // for good where the mask that the handler returns to holds the class.
    //
    // Consumed before stopping, and q->lock dropped: proc_job_stop_self takes
    // g_proc_table_lock, and the order is proc_table_lock -> q->lock. It carries the orphan
    // rule (a stop nobody can resume is a hang) and the susp_stop_armed check, so a tty:cont
    // that landed while the note sat masked has disarmed it, and this stop is a no-op.
    //
    // The stop check ran before this leg, so the caller parks for the stop before the thread
    // runs another EL0 instruction, and passes over the queue again after it (DEBUG-FS-DESIGN
    // 4.2). A stop the orphan rule discards asks for the same re-pass: the next note is owed.
    u32 stops = notes_stop_take_locked(p, t, next_mask);
    if (stops) {
        spin_unlock(&q->lock);
        (void)proc_job_stop_self(p, stops);
        return true;
    }

    // N-3 re-entrancy guard: skip non-kill delivery while a handler is
    // running. (R2-F2: kill bypasses this check above.)
    //
    // A fatal note whose row is default does not wait for the handler: as on Linux
    // it ends the Proc from inside one. And it could not wait: a native handler that
    // longjmp'd out never reaches SYS_NOTED (thread_note_handler_escaped stays Linux-
    // only, since a native runtime may run its handler on another stack), the latch
    // stays armed, and every wait would return at once for as long as the Proc spins.
    // The death commits before the lock goes, as the uncaught arm's does: the note
    // stays queued, and a peer's tail must not hand it to a handler installed since.
    if (t->in_handler) {
        const char *fatal = notes_terminate_note_name_locked(p, t);
        if (fatal) fatal = notes_commit_note_locked(p, t, fatal);
        spin_unlock(&q->lock);
        if (fatal) exits_note(fatal);
        return false;
    }

    // -----------------------------------------------------------------------
    // VIVARIUM V-6c: delivery a table governs (ARCH 8.8.3).
    //
    // This sits ABOVE the handler_va branch, not below it, because a Linux
    // guest never calls SYS_NOTIFY: its handler lives in the per-Proc sigtab
    // and `handler_va` is 0, so leaving this underneath would route every
    // Linux signal straight into the Plan 9 no-handler path. A native Proc's
    // caught row leaves here for the async delivery below; its other rows take
    // the same arms as a guest's.
    // -----------------------------------------------------------------------
    u64 deliver_va = handler_va;
    u64 row_flags  = 0;
    enum viv_signote sn = VIV_SIGNOTE_NONE;
    if (notes_disposition_is_tabled(p)) {
        sn = viv_signote_from_note_name(candidate.name);
        // DISCARD, two causes and one action:
        //   SIG_IGN -- DEFENSE-IN-DEPTH, not the mechanism. notes_post drops an
        //     ignored note at generation (its disposition read is under
        //     q->lock), and the rt_sigaction shell discards what was already
        //     queued when the disposition became SIG_IGN (notes_discard_name,
        //     after the store; POSIX 2.4.3). Store-then-lock against read-under-
        //     lock leaves no ordering in which an ignored note survives to
        //     reach this line -- it used to be "the only place that can happen",
        //     and a guest that re-installed a handler before unblocking then had
        //     a discarded signal delivered. Kept because the cost is one
        //     comparison and the cost of its absence, should the argument ever
        //     acquire a hole, is the SIG_DFL-terminate arm below killing a guest
        //     for a signal it ignores.
        //   SIG_DFL whose Linux default is "ignore" (SIGCHLD/SIGWINCH/SIGCONT).
        //     Nothing will ever consume it -- a Linux guest has no notes fd --
        //     so leaving it queued would fill the ring and start failing posts.
        //     THIS cause is live: a child_exit lands under SIG_DFL constantly.
        //     `sak` has no row to say so and ignores by default: at the head of
        //     this queue it would hold every note behind it.
        if (!have_handler && notes_tail_discards(p, candidate.name)) {
            struct Note drop;
            (void)notes_tail_consume_locked(p, t, direct, &drop);
            spin_unlock(&q->lock);
            // Linux's get_signal loops past an ignored signal to the next one
            // pending, so a caught note queued behind this one is delivered on
            // this return, not a later one. Bounded by the ring, so a flood of
            // ignored notes cannot hold the thread here.
            if (++*passes < NOTE_QUEUE_DEPTH) goto again;
            return false;
        }

        if (have_handler && p->phenotype == PHENO_LINUX) {
            notes_tail_yield_or_die_locked(p, q, candidate.name);
            // The helper owns the unlock either way.
            return notes_deliver_linux_locked(ctx, p, t, q, sn, &act, direct, copy);
        }
        row_flags = have_handler ? act.flags : 0;
        if (!have_handler) deliver_va = 0;

        // SIG_DFL with a TERMINATING Linux default: act here, on the
        // candidate, with the Linux table -- not by falling through to the
        // native uncaught arm, whose terminate scan answers the native rules
        // (masks, latches, self-managing), not Linux's. Before #237 gave
        // `pipe` a latch, a SIG_DFL SIGPIPE fell through, the terminate scan
        // skipped it, and it stranded at the head of a queue no fd will ever
        // read -- every later caught signal blocked behind it for the life of
        // the guest. Linux terminates; so does this. exits_note() with the
        // canonical .rodata name, the same way the native arm reports
        // interrupt/hup/quit, so the death records the note's signal and the
        // phenotype wait4 reports it WIFSIGNALED, as Linux does. The lock is
        // dropped first; the note stays in the about-to-be-freed queue.
        if (!have_handler && viv_signote_default_is_terminate(sn)) {
            // sn decoded from a canonical literal, so the lookup cannot miss; a
            // miss (NULL) records no signal, and exits_note stops the kernel.
            const char *tname = notes_commit_note_locked(
                p, t, notes_canonical_name_ptr(candidate.name));
            spin_unlock(&q->lock);
            exits_note(tname);
            // unreachable
        }
        // Otherwise SIG_DFL with a default that stops, which was left above for a fatal
        // note behind it. The branch below ends the Proc by that one.
    }

    // No async handler registered, or a table's default row that stops. A native
    // row with no handler is a SYS_NOTIFY(0) on a peer, part way: its reset is
    // coming and its reread re-judges this note.
    if (deliver_va == 0) {
        // LS-5 P2 (ARCH 8.8.2): an uncaught `interrupt` default-terminates a
        // NON-self-managing Proc -- SIGINT's "default = die, catchable". A
        // self-managing Proc (opened its notes fd) consumes its own notes via
        // devnotes_read, so it is exempt; a program catches interrupt by
        // registering a handler (handler_va != 0, handled below) or masking it
        // (then it is not "deliverable" here). Only `interrupt` newly default-
        // terminates: other uncaught notes (child_exit / pipe) stay queued for
        // the fd-read path as before, and `kill` (N-4) was handled above.
        const char *tname = notes_terminate_note_name_locked(p, t);
        if (tname) {
            tname = notes_commit_note_locked(p, t, tname);
            spin_unlock(&q->lock);
            // exits_note() handles single-thread (-> ZOMBIE, status 1, the
            // note's signal) AND multi-thread (-> the #811 group cascade); it
            // is noreturn. The terminating note is left in the about-to-be-
            // freed queue -- no consume needed; the Proc is dying. Same
            // terminate primitive the `kill` branch uses. PTY-1b: tname is
            // the canonical .rodata name (interrupt / tty:quit / tty:hup) --
            // program-lifetime storage, exits-safe.
            exits_note(tname);
            // unreachable
        }
        // Otherwise leave the note queued for the fd-read path (a self-managing
        // Proc, or a non-interrupt note). The Proc that did SYS_NOTE_OPEN +
        // read on the fd will see it.
        spin_unlock(&q->lock);
        return false;
    }

    // Async-handler delivery. Pop under the SAME q->lock as the peek so
    // the popped note IS the candidate (round-2 audit close M1). Then
    // push under the SAME q->lock so a failing push can re-enqueue at
    // head without losing the note (round-2 close M2 — the F5/F6 race).
    struct Note popped;
    notes_tail_yield_or_die_locked(p, q, candidate.name);
    if (!notes_frame_begin(p)) goto copy_runs;
    int got = notes_tail_consume_locked(p, t, direct, &popped);
    if (!got) {
        notes_frame_end(p);
        // Defense-in-depth: peek returned a candidate, dequeue under the
        // same lock must return the same note. Reaching here would be a
        // queue-mutation bug. Drop the lock and bail.
        spin_unlock(&q->lock);
        return false;
    }

    // Compute new_sp under lock. Defense-in-depth on alignment-down.
    u64 new_sp = (ctx->sp - NOTE_NAME_MAX) & ~(u64)0xf;
    if (new_sp == 0 || new_sp >= UACCESS_USER_VA_TOP) {
        notes_frame_end(p);
        notes_tail_unconsume_locked(p, t, direct, &popped);
        spin_unlock(&q->lock);
        proc_wake_or_owe(&q->owed);     // a direct note comes to the queue where a peer opens the fd just now
        return false;
    }

    // Push the note name into the user-stack frame. uaccess_store_u8
    // faults route through p->as->lock (acyclic with q->lock); buddy is
    // non-blocking at v1.0; so holding q->lock through uaccess is safe.
    // On failure: re-enqueue at head under the same lock (no race — the
    // queue could not have been filled by others during our hold).
    u32 pushed = 0;
    while (pushed < NOTE_NAME_MAX && uaccess_store_u8(new_sp + pushed, (u8)popped.name[pushed]) == 0) pushed++;
    notes_frame_end(p);
    if (pushed < NOTE_NAME_MAX) {
        notes_tail_unconsume_locked(p, t, direct, &popped);
        spin_unlock(&q->lock);
        proc_wake_or_owe(&q->owed);     // as above
        return false;
    }

    if (row_flags & VIV_SA_RESETHAND) notes_handler_resets_locked(p, sn);
    // Asked before the mask: a call that NINTR promised not to wait keeps its answer, and
    // the way into the handler ends the promise that says so.
    const bool restarts = (row_flags & VIV_SA_RESTART) && notes_call_restarts(ctx, t);
    // The handler's mask. A delivery no row governs leaves the mask as it is, and still
    // saves it.
    notes_handler_mask_enter(t, next_mask);
    spin_unlock(&q->lock);
    notes_test_window(p, NOTES_WINDOW_DELIVERED);

    // Everything that can fail has, so the rewind stands. Before the save, as in
    // notes_deliver_linux_locked, so SYS_NOTED's restore re-issues the call.
    if (restarts) notes_call_rewind(ctx, t);
    t->note_call_unwound = false;       // a handler answers for the call now

    // SS first, as in notes_deliver_linux_locked (DEBUG-FS-DESIGN 5.5).
    ctx->spsr &= ~SPSR_EL1_SS;
    // Save the current user context into the Thread (inline cache; the
    // SYS_NOTED(NCONT) restore copies these back).
    for (u32 i = 0; i < 31; i++) {
        t->note_saved_regs[i] = ctx->regs[i];
    }
    t->note_saved_sp_el0 = ctx->sp;
    t->note_saved_elr    = ctx->elr;
    t->note_saved_spsr   = ctx->spsr;
    // Task #96: and the FP/SIMD half, from the live hardware registers. See
    // the twin call in notes_deliver_linux_locked for why that is sound.
    // BOTH delivery paths must save; the restore is shared, so a save missing
    // here would leave the native Plan 9 path silently corrupting FP while
    // the phenotype path was fixed -- revert-probed: disabling this line keeps
    // the kernel suite fully green and fails the in-guest leg with V0 = 0x00
    // (the zeroed save area written back by the still-live restore).
    fp_save_area(t->note_saved_fp);

    // Remember the note name for NDFLT's default action (F10 audit close
    // copies this into the Proc's exit_msg_buf on NDFLT path).
    for (u32 i = 0; i < NOTE_NAME_MAX; i++) {
        t->note_handling_name[i] = popped.name[i];
    }

    // Mark the thread in-handler.
    t->in_handler = true;

    bool stopped = (row_flags & VIV_SA_RESETHAND) && notes_disposition_reread(p);

    // Rewrite ctx to land at handler_va. Plan-9-style handler signature:
    //   void handler(const char *note_name, u32 arg, u64 row_flags);
    // x0 = note_name VA (user-stack pushed); x1 = note arg; x2 = the row's NOTE_DISP_*,
    // so a runtime with its own table need not read it to know the row went back.
    ctx->regs[0] = new_sp;
    ctx->regs[1] = (u64)popped.arg;
    ctx->regs[2] = ((row_flags & VIV_SA_RESTART)   ? (u64)NOTE_DISP_RESTART   : 0) |
                   ((row_flags & VIV_SA_RESETHAND) ? (u64)NOTE_DISP_RESETHAND : 0) |
                   ((row_flags & VIV_SA_NODEFER)   ? (u64)NOTE_DISP_NODEFER   : 0);
    ctx->sp      = new_sp;     // sp_el0 saved back to exception frame's sp
    ctx->elr     = deliver_va;
    // BTYPE, as in notes_deliver_linux_locked; otherwise the handler runs with
    // the PSTATE EL0 had.
    ctx->spsr   &= ~SPSR_EL1_BTYPE;
    return stopped;                 // else the handler runs next and the tail ends, as the Linux arm's does

copy_runs:
    spin_unlock(&q->lock);
    *copy = true;
    return true;
}

// The note stays queued while a copy is waited for, and then all is judged anew: a call that is
// to be restarted for this handler must not return EINTR because of a fork, a sibling may have
// set another handler meanwhile, and a debugger the thread's registers, its sp among them. No
// copy begins until that is done, or siblings that fork without a pause could keep the
// handler from running.
static bool notes_deliver_tail(struct exception_context *ctx, u32 *passes) {
    bool copy = false;
    const bool more = notes_tail_pass(ctx, passes, &copy);
    if (!copy) return more;
    struct Thread *t = current_thread();
    t->debug_trapframe = ctx;        // a stop may find the thread asleep here, short of its own park
    if (!addrspace_wait_hold_copies(t->proc->as)) return true;      // to die: the caller looks
    // A stop that came after the wake found no CPU to kick this thread on, so nothing would park
    // it before the handler has run a while. The caller looks, as for one that came earlier.
    if (proc_stop_owned(t->proc) || thread_death_decided(t)) {
        addrspace_let_copies(t->proc->as);
        return true;
    }
    t->note_holds_copies = true;
    copy = false;
    const bool then = notes_tail_pass(ctx, passes, &copy);
    if (copy) extinction("a copy began though a note held copies off");
    notes_let_copies(t);
    return then;
}

// ARCH 8.8.3: an unwind claim (thread_caught_note_claim) and a designation (the
// posting walk's note_target) last until the thread's EL0-return tail, whatever
// the tail delivered. The tail runs at most one handler and can end short of the
// family's note -- at a frame that would not build, or with its pass budget
// spent -- so the claim cannot wait for that note to drain: the thread may block
// again before it does, and every peer's wait refuses a claimed family.
// Released, the family is open again; if its note is still queued, the walk
// picks a thread for it, and not this one, whose tail has just passed it by.
// Every IRQ return from EL0 reaches here, so the common case reads two fields.
static void notes_release_claims(struct Thread *t) {
    if (t->note_claim == 0 && __atomic_load_n(&t->note_target, __ATOMIC_RELAXED) == 0)
        return;
    u32 mine = t->note_claim | __atomic_exchange_n(&t->note_target, 0, __ATOMIC_ACQ_REL);
    __atomic_store_n(&t->note_claim, 0, __ATOMIC_RELAXED);
    if (mine == 0) return;
    notes_drop_families(t, mine, t);
}

VISIBLE_IF_KERNEL_TESTS
bool notes_call_settle(struct exception_context *ctx, struct Thread *t) {
    bool reissues = notes_call_unwound_eintr(ctx, t) &&
        (t->note_restartable || (t->note_wait_flags & NOTE_WF_NOHAND)) &&
        !proc_is_self_managing_notes(t->proc) && !notes_caught_pending_for(t->proc, t) &&
        !notes_tail_refuses_sp(ctx);    // the note it would come back for would still be there
    if (reissues) notes_call_rewind(ctx, t);
    t->note_call_unwound = false;
    return reissues;
}

static void notes_tail_passes(struct exception_context *ctx) {
    u32 passes = 0;
    while (notes_deliver_tail(ctx, &passes)) {
        el0_return_die_check();
        el0_return_stop_check(ctx);
        if (++passes >= NOTE_QUEUE_DEPTH) break;
    }
}

// The last leg of the synchronous and birth tails (DEBUG-FS-DESIGN 4.2). A stop
// this leg applies itself must park before the thread runs another EL0
// instruction, so it parks through the tail's own die and stop checks and then
// passes over the queue afresh, as Linux's get_signal parks in do_signal_stop
// and loops. One budget bounds the passes and the discards of a look, so a flooded queue
// cannot hold the masked tail.
//
// ARCH 8.8.3: a call that unwound with no handler run here had nothing to report:
// a peer took the note, or its row changed. Re-issued, it was never interrupted as
// far as the program can tell. A note still deliverable keeps -T_E_INTR, because a
// frame that would not build leaves its note queued and armed, and a rewind there
// would spin without returning to EL0. A self-managing Proc re-issues for itself,
// having read the fd.
void notes_deliver_at_el0_return(struct exception_context *ctx) {
    notes_tail_passes(ctx);
    struct Thread *t = current_thread();
    if (t && t->proc) {
        bool reissued = t->note_call_unwound && notes_call_settle(ctx, t);
        t->note_restartable = false;
        // ARCH 8.8.3: no handler took over a wait's own mask, so the call ends it. After
        // the settle, whose read of what is pending is the wait's. Before the release,
        // whose walk gives this thread's families to a thread that admits them.
        //
        // The thread's own mask may let in what the wait's held, and a default stop among
        // it arms nothing that the thread's next sleep reads. So the queue is passed over
        // again. Not for a call that goes again: it goes back under the wait's mask, and
        // what that one holds waits for the call's end. A budget of its own: what the first
        // look met under the wait's mask says nothing of what this one finds.
        bool held = (t->note_wait_flags & NOTE_WF_MASK_HELD) != 0;
        if (held) t->note_mask = t->note_saved_mask;
        t->note_wait_flags = 0;
        if (held && !reissued) notes_tail_passes(ctx);
        notes_release_claims(t);
    }
    ASSERT_IRQS_MASKED("the EL0-return tail's last leg is about to reach "
                       "KERNEL_EXIT, which inherits its mask (#713)");
}

#ifdef KERNEL_TESTS
// Test hook: the release a claimant's tail makes, for a Thread with no tail.
void notes_release_claims_for_test(struct Thread *t) { notes_release_claims(t); }
#endif

// ---------------------------------------------------------------------------
// SYS_NOTE_WAIT, and the phenotype's rt_sigsuspend and rt_sigtimedwait (ARCH 8.8.3).
// ---------------------------------------------------------------------------

_Static_assert(NOTE_MASK_SUPPORTED < NOTE_TAKE_TTY_WINCH,
               "a take word's tty rows sit above every family bit");

static u64 notes_take_bit(const char *name) {
    int bit = notes_name_to_bit(name);
    if (bit < 0 || bit == (int)NOTE_BIT_KILL) return 0;
    if (bit != (int)NOTE_BIT_TTY) return 1ull << (u32)bit;
    if (notes_name_eq(name, NOTE_NAME_TTY_WINCH)) return NOTE_TAKE_TTY_WINCH;
    if (notes_name_eq(name, NOTE_NAME_TTY_SUSP))  return NOTE_TAKE_TTY_SUSP;
    if (notes_name_eq(name, NOTE_NAME_TTY_TTIN))  return NOTE_TAKE_TTY_TTIN;
    if (notes_name_eq(name, NOTE_NAME_TTY_CONT))  return NOTE_TAKE_TTY_CONT;
    if (notes_name_eq(name, NOTE_NAME_TTY_QUIT))  return NOTE_TAKE_TTY_QUIT;
    if (notes_name_eq(name, NOTE_NAME_TTY_HUP))   return NOTE_TAKE_TTY_HUP;
    return 0;
}

// Does `take` name this note? A family bit names every row of its family.
static bool notes_take_names(u64 take, const char *name) {
    int bit = notes_name_to_bit(name);
    if (bit < 0 || bit == (int)NOTE_BIT_KILL) return false;
    return (take & ((1ull << (u32)bit) | notes_take_bit(name))) != 0;
}

bool notes_take_word_valid(u64 take) {
    u64 ok = (u64)NOTE_MASK_SUPPORTED &
             ~((1ull << NOTE_BIT_KILL) | (1ull << NOTE_BIT_SNARE));
    ok |= NOTE_TAKE_TTY_WINCH | NOTE_TAKE_TTY_SUSP | NOTE_TAKE_TTY_CONT |
          NOTE_TAKE_TTY_QUIT | NOTE_TAKE_TTY_HUP | NOTE_TAKE_TTY_TTIN;
    return (take & ~ok) == 0;
}

u64 notes_take_for_sigset(u64 set) {
    u64 take = 0;
    for (u64 sig = 1; sig <= 64u; sig++) {
        if (!(set & (1ull << (sig - 1u)))) continue;
        const char *name = viv_signote_note_name(viv_signal_note(sig));
        if (name) take |= notes_take_bit(name);
    }
    return take;
}

u64 notes_sigset_for_take(u64 take) {
    u64 set = 0;
    for (u64 sig = 1; sig <= 64u; sig++) {
        const char *name = viv_signote_note_name(viv_signal_note(sig));
        if (name && (notes_take_bit(name) & take)) set |= 1ull << (sig - 1u);
    }
    return set;
}

// The thread's own word first, as the tail takes them, then the oldest queued. The
// mask says nothing: a taker blocks what it waits for. A bit a discard took between
// the read and the consume is gone, and the queue may still hold one.
static bool notes_take_locked(struct Proc *p, struct Thread *t, u64 take,
                              struct Note *out, int *direct) {
    struct NoteQueue *q = p->notes;
    *direct = -1;
    u32 word = (u32)__atomic_load_n(&t->note_direct, __ATOMIC_ACQUIRE) & (u32)take &
               NOTE_MASK_SUPPORTED;
    for (; word; word &= word - 1u) {
        int d = __builtin_ctz(word);
        if (notes_tail_consume_locked(p, t, d, out)) {
            *direct = d;
            return true;
        }
    }
    u32 idx = q->head;
    for (u32 n = 0; n < q->count; n++) {
        if (notes_take_names(take, q->ring[idx].name)) {
            *out = q->ring[idx];
            notes_pop_at_locked(q, idx);
            notes_drain_intr_locked(p, q, out);
            notes_drain_caught_note_locked(p, q, out);
            return true;
        }
        idx = (idx + 1) % NOTE_RING_SLOTS;
    }
    return false;
}

// A note on this thread's word, or a queued one a handler would take, that the families
// in `admit` let in. A default-ignored note waits for the tail and ends nothing.
static bool notes_admitted_locked(struct Proc *p, const struct Thread *t, u64 admit) {
    struct NoteQueue *q = p->notes;
    if ((u32)__atomic_load_n(&t->note_direct, __ATOMIC_ACQUIRE) & (u32)admit) return true;
    u32 idx = q->head;
    for (u32 n = 0; n < q->count; n++) {
        int bit = notes_name_to_bit(q->ring[idx].name);
        if (bit >= 0 && (admit & (1ull << (u32)bit)) &&
            notes_proc_has_live_handler(p, q->ring[idx].name)) return true;
        idx = (idx + 1) % NOTE_RING_SLOTS;
    }
    return false;
}

// As devnotes_read's R3-F1: only the EL0-return tail may pop a queued kill.
static bool notes_kill_queued_locked(struct Proc *p, struct Thread *t) {
    struct Note head;
    return notes_peek_locked(p, t, &head) && notes_name_is_kill(head.name);
}

// `n` is gone from the queue without a death. Was it a fatal note, and does a stop lie there
// that a thread may have left for it (notes_stop_take_locked)? That thread may sleep, so the
// taker looks, with q->lock given up: a wait for notes, and a reader of a notes fd that was
// handed to a Proc whose notes keep their defaults.
bool notes_take_bares_a_stop_locked(struct Proc *p, const struct Note *n) {
    return notes_name_terminate_latch(n->name) != 0 &&
           notes_stop_pending_idx_locked(p, 0u) >= 0;
}

static int notes_wait_ready(void *arg) {
    return ((const struct poll_waiter *)arg)->ready ? 1 : 0;
}

// The wait on the queue: a hook on the queue's list, as devnotes_read's, since a note
// a mask holds arms no latch and wakes no thread. A post wakes the list after its
// enqueue, and proc_note_thread after its bit, so the hook goes on before the look.
// `take` names notes to take; `admit` names families that end the wait and stay queued.
static s64 notes_wait_on_queue(struct Thread *t, u64 take, u64 admit, s64 timeout_ns,
                               struct Note *out, int *direct) {
    struct Proc *p = t->proc;
    struct NoteQueue *q = p->notes;

    u64 deadline_ns = 0;
    if (timeout_ns > 0) {
        u64 now = timer_now_ns();
        u64 dl  = now + (u64)timeout_ns;
        if (dl < now) dl = (u64)-1ll;
        if (dl == 0)  dl = 1;
        deadline_ns = dl;
    }

    struct Rendez priv;
    rendez_init(&priv);
    struct poll_waiter pw;
    poll_waiter_init(&pw, &priv);

    for (;;) {
        spin_lock(&q->lock);
        pw.ready = false;
        poll_waiter_list_register(&q->poll_list, &pw);
        bool got = notes_take_locked(p, t, take, out, direct);
        bool end = !got && (notes_kill_queued_locked(p, t) ||
                            notes_admitted_locked(p, t, admit));
        bool bared = got && *direct < 0 && notes_take_bares_a_stop_locked(p, out);
        spin_unlock(&q->lock);
        if (got || end) {
            poll_waiter_list_unregister(&pw);
            if (bared) (void)proc_job_stop_queued(p);
            return got ? 0 : -(s64)T_E_INTR;
        }

        int ts = timeout_ns == 0 ? TSLEEP_TIMEDOUT
                                 : tsleep_noteintr(&priv, notes_wait_ready, &pw, deadline_ns);
        poll_waiter_list_unregister(&pw);
        if (ts == TSLEEP_INTR) return -(s64)T_E_INTR;   // dying: the tail ends the thread
        if (ts == TSLEEP_AWOKEN) continue;

        // The deadline or a caught note. A note the word names that came in the same
        // breath is still the answer.
        notes_test_window(p, NOTES_WINDOW_WAITED);
        spin_lock(&q->lock);
        got   = notes_take_locked(p, t, take, out, direct);
        bared = got && *direct < 0 && notes_take_bares_a_stop_locked(p, out);
        spin_unlock(&q->lock);
        if (bared) (void)proc_job_stop_queued(p);
        if (got) return 0;
        return ts == TSLEEP_NOTEINTR ? -(s64)T_E_INTR : -(s64)T_E_AGAIN;
    }
}

static int notes_wait_never(void *arg) {
    (void)arg;
    return 0;
}

// Linux's sigsuspend: the mask goes in with no window before the wait, because a note
// posted after the store reads the new mask at this thread's register-then-observe,
// and one a mask held until now has already armed what that reads. What arms nothing is
// a default that stops or ignores, queued under the old mask: only the tail acts on it,
// so the call goes there at once, and NOHAND brings it back with the note gone.
s64 notes_wait_suspend(struct Thread *t, u64 mask) {
    struct Proc *p = t ? t->proc : NULL;
    if (!p || !p->notes) return -(s64)T_E_INVAL;
    // Its waits never unwind for a caught note: nothing could end this one.
    if (!notes_table_governs(p)) return -(s64)T_E_INVAL;
    // Here, for the class does not name SYS_NOTE_WAIT; and this wait has no other end.
    t->note_interruptible = true;

    if (t->in_handler) {
        struct Note unused;
        int direct;
        return notes_wait_on_queue(t, 0, ~mask & NOTE_MASK_SUPPORTED, -1, &unused, &direct);
    }

    t->note_saved_mask  = t->note_mask;
    t->note_wait_flags |= NOTE_WF_MASK_HELD | NOTE_WF_NOHAND;
    t->note_mask        = mask;

    // A self-managing Proc's fd holds its notes, and no tail will take them.
    if (!proc_is_self_managing_notes(p)) {
        struct Note candidate;
        int direct;
        spin_lock(&p->notes->lock);
        int queued = notes_tail_candidate_locked(p, t, &candidate, &direct);
        spin_unlock(&p->notes->lock);
        if (queued) {
            t->note_call_unwound = true;
            return -(s64)T_E_INTR;
        }
    }

    struct Rendez r;
    rendez_init(&r);
    (void)tsleep_noteintr(&r, notes_wait_never, NULL, 0u);
    return -(s64)T_E_INTR;
}

// ppoll's and pselect's mask. It differs from sigsuspend's in what can end the call. A
// caught note goes on to the poll: its latch is armed and the poll reads it after a pass
// finds nothing ready, so a ready fd answers first, as Linux's do_poll has it. Any other
// note queued now is the tail's alone, so the call goes to the tail at once, and with no
// time gone a re-issue loses none, whatever the timeout. In a handler no other handler
// can run and the saved slot is in use, so the mask has nothing to do, and no note can
// end the call: only a ready fd or its deadline can.
s64 notes_wait_mask_begin(struct Thread *t, u64 mask, bool forever) {
    if (t->in_handler) return 0;

    t->note_saved_mask  = t->note_mask;
    t->note_wait_flags |= NOTE_WF_MASK_HELD;
    if (forever) t->note_wait_flags |= NOTE_WF_NOHAND;
    t->note_mask        = mask;

    struct Proc *p = t->proc;
    // A self-managing Proc's fd holds its notes, and no tail will take them. With no table
    // the tail leaves a note whose default ignores queued, so a re-issue would find it again.
    if (!p || !p->notes || proc_is_self_managing_notes(p)) return 0;
    struct Note n;
    int direct;
    spin_lock(&p->notes->lock);
    bool to_tail = notes_table_governs(p) && notes_tail_candidate_locked(p, t, &n, &direct) &&
                   !notes_proc_has_live_handler(p, n.name);
    // A call that goes on to its wait would sleep over a default stop, which arms nothing a
    // wait reads: one behind a caught note that a peer may have claimed, or any with no
    // table. So the stop is taken here, and the wait parks for it like any other sleep. Or it
    // is left for a fatal note, and then a ready fd ends the call, or that death the wait.
    u32 stops = to_tail ? 0 : notes_stop_take_locked(p, t, mask);
    spin_unlock(&p->notes->lock);
    if (stops) (void)proc_job_stop_self(p, stops);
    if (!to_tail) return 0;
    t->note_wait_flags  |= NOTE_WF_NOHAND;
    t->note_call_unwound = true;
    return -(s64)T_E_INTR;
}

// Linux's restore_saved_sigmask_unless: what the call answered with is not a note's doing,
// so the tail must not run a handler the caller's own mask holds. Two answers are a note's:
// EINTR, and the 0 the poll core gives a death wake, since it expects the tail to end the
// Proc. Restoring there would hide the fatal note the call's mask let in behind the
// caller's, and an untimed poll would read a timeout. A ready count wins over a fatal note,
// as in Linux: the caller gets its fds, and the note waits behind its mask.
void notes_wait_mask_end(struct Thread *t, s64 result) {
    if (!(t->note_wait_flags & NOTE_WF_MASK_HELD)) return;
    if (result == -(s64)T_E_INTR || (result == 0 && thread_die_pending(t))) return;
    t->note_mask        = t->note_saved_mask;
    t->note_wait_flags &= (u8)~(NOTE_WF_MASK_HELD | NOTE_WF_NOHAND);
}

u64 notes_wait_pending(struct Thread *t) {
    struct Proc *p = t->proc;
    if (!p || !p->notes) return 0;
    struct NoteQueue *q = p->notes;
    u64 held = t->in_handler ? ~0ull : notes_interrupted_mask(t);
    u64 word = 0;
    spin_lock(&q->lock);
    u32 own = (u32)__atomic_load_n(&t->note_direct, __ATOMIC_ACQUIRE);
    for (; own; own &= own - 1u) {
        int d = __builtin_ctz(own);
        const char *name = notes_direct_name((u32)d);
        if (name && (held & (1ull << (u32)d))) word |= notes_take_bit(name);
    }
    u32 idx = q->head;
    for (u32 n = 0; n < q->count; n++) {
        int bit = notes_name_to_bit(q->ring[idx].name);
        if (bit >= 0 && (held & (1ull << (u32)bit))) word |= notes_take_bit(q->ring[idx].name);
        idx = (idx + 1) % NOTE_RING_SLOTS;
    }
    spin_unlock(&q->lock);
    // A take word cannot name the snare family, whose notes are the fault's to deliver.
    return word & ~(1ull << NOTE_BIT_SNARE);
}

s64 notes_wait_take(struct Thread *t, u64 take, s64 timeout_ns, struct Note *out,
                    int *direct) {
    struct Proc *p = t ? t->proc : NULL;
    if (!p || !p->notes || !out || !direct) return -(s64)T_E_INVAL;
    t->note_interruptible = true;       // as notes_wait_suspend's
    if (timeout_ns < 0) t->note_wait_flags |= NOTE_WF_NOHAND;
    return notes_wait_on_queue(t, take, 0, timeout_ns, out, direct);
}

// N-2: a note the caller could not hand over goes back where it came from, with what
// the pop drained: a fatal default stays fatal, a caught note stays armed. A default stop
// arms nothing, and a thread that let it in meanwhile found no note: it is looked for here.
void notes_wait_untake(struct Thread *t, int direct, const struct Note *n) {
    struct Proc *p = t->proc;
    struct NoteQueue *q = p->notes;
    spin_lock(&q->lock);
    notes_tail_unconsume_locked(p, t, direct, n);
    if (direct < 0) notes_arm_intr_terminate_locked(p, n->name);
    spin_unlock(&q->lock);
    proc_wake_or_owe(&q->owed);
    proc_interrupt_terminate_wake(p);
    proc_caught_note_wake(p);
    if (direct < 0 && notes_default_action(n->name) == NOTE_DFL_STOP)
        (void)proc_job_stop_queued(p);
}

// ---------------------------------------------------------------------------
// SYS_NOTED restore + default-action helpers (called from kernel/syscall.c).
// ---------------------------------------------------------------------------

// Restore the saved user context from a Thread's in-handler save block.
// Returns 0 on success, -1 if the Thread is not in a handler. The caller
// (sys_noted_handler) supplies ctx; on success ctx is rewritten with the
// pre-handler user state.
int notes_noted_restore(struct exception_context *ctx, struct Thread *t) {
    if (!ctx || !t) return -1;
    if (!t->in_handler) return -1;

    for (u32 i = 0; i < 31; i++) {
        ctx->regs[i] = t->note_saved_regs[i];
    }
    ctx->sp   = t->note_saved_sp_el0;
    ctx->elr  = t->note_saved_elr;
    ctx->spsr = t->note_saved_spsr;
    // Task #96: restore the FP/SIMD half, undoing whatever the handler left
    // in V0-V31. Written to the live hardware registers rather than to `ctx`
    // (which has no FP fields); the eret out to EL0 carries them.
    fp_restore_area(t->note_saved_fp);

    // The MASK half: Linux restores uc_sigmask from the frame; here it comes from the
    // kernel-side save every delivery wrote beside the registers (the frame is written
    // for reading), so a handler's own mask change does not outlive the handler and the
    // handler-time sa_mask|sig block is lifted, on both phenotypes (operator vote 24).
    t->note_mask = t->note_saved_mask;
    t->note_break = (t->note_break & NOTE_BREAK_SAVED) ? NOTE_BREAK_NEXT : 0u;

    // Clear in-handler state. note_handling_name is left intact — it
    // becomes dead state after in_handler clears (no consumer reads it
    // unless in_handler is true).
    t->in_handler = false;
    return 0;
}

// NINTR (vote 233): NCONT, and the resumed code's next system call does not wait.
int notes_noted_break(struct exception_context *ctx, struct Thread *t) {
    if (notes_noted_restore(ctx, t) != 0) return -1;
    t->note_break = NOTE_BREAK_NEXT;
    return 0;
}

// Take the in-flight note's default action (NDFLT). #15 made this per-note;
// full contract in <thylacine/notes.h> under "SYS_NOTED arg semantics".
// Returns 0 for the STOP and IGNORE dispositions (with `ctx` restored to the
// pre-handler user state), -1 if the restore failed. TERMINATE never returns, nor
// does STOP where the tail behind the call would end the Proc by another note.
//
// The note is ALREADY consumed at this point (delivery dequeued it), so no
// disposition re-queues it -- matching the no-handler stop path, whose own
// test asserts the default stop leaves zero susp notes pending. A stale susp
// surviving a later cont would re-suspend a resumed program.
int notes_noted_default(struct exception_context *ctx, struct Thread *t) {
    if (!ctx || !t || !t->in_handler) {
        // Caller validated in_handler; reaching here is a programmer bug.
        extinction("notes_noted_default: not in handler (caller missed check)");
    }
    // F10 audit close: pass the canonical string-literal pointer to
    // exits — the literal lives in .rodata for the program's lifetime,
    // so p->exit_msg's by-reference capture is safe. The prior code
    // passed t->note_handling_name (a buffer inside struct Thread, freed
    // at thread_free during reap — UAF for any future exit_msg consumer
    // that reads after thread_free + before proc_free).
    const char *msg = notes_canonical_name_ptr(t->note_handling_name);
    if (!msg) {
        // Unreachable: note_handling_name was captured from notes_peek_locked's
        // output, which only returns table rows. A corrupted buffer must not
        // choose a disposition, or reap a death that records no signal.
        extinction("notes_noted_default: the handled note is not a table row");
    }

    // Read the disposition off the CANONICAL name, not the Thread buffer: both
    // hold the same bytes, but the canonical pointer has already proven itself
    // to be a table row, so the lookup cannot silently fall through to the
    // unknown-name TERMINATE default on a corrupted buffer.
    switch (notes_default_action(msg)) {
    case NOTE_DFL_IGNORE:
        // Doing nothing IS the action. Byte-identical to NCONT.
        return notes_noted_restore(ctx, t);

    case NOTE_DFL_STOP:
        // Restore FIRST, then arm. The restore is what makes the resume land
        // on the interrupted instruction rather than inside a handler frame
        // that SYS_NOTED already returned from -- "as if uncaught" means the
        // handler leaves no trace. Arming after it also keeps the failure
        // ordering honest: a restore that fails leaves no stop armed.
        if (notes_noted_restore(ctx, t) != 0) return -1;
        // The mask that is back may let in a fatal note that the handler's held. It goes
        // before the stop here too, and the note of the stop is spent: die of it now.
        const char *fatal = notes_dies_at_the_tail(t);
        if (fatal) { msg = fatal; break; }
        // Discarded rather than applied if the group is orphaned -- see
        // proc_job_stop_self. The stop takes effect at the EL0-return tail,
        // where el0_return_die_check runs FIRST, so a group-terminate racing
        // this dies instead of parking (DeathWinsOverStop, I-24).
        (void)proc_job_stop_self(t->proc, notes_stop_bit(msg));
        return 0;

    case NOTE_DFL_TERMINATE:
    default:
        break;
    }

    exits_note(msg);
    // unreachable
    extinction("notes_noted_default: exits_note returned");
}
