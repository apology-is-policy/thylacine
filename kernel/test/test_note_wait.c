// SYS_NOTE_WAIT and the one mask restore (ARCH 8.8.3, operator vote 24). A test's thread
// has no mapped user stack unless it asks for one (g_nw_stack), so in most legs a
// frame never builds, and what runs is everything up to it. A handler entered for real is
// the guest legs' (pouch-hello-signals, viv-pheno-probe).

#include "test.h"
#include "test_registry.h"

#include <thylacine/dev.h>
#include <thylacine/errno.h>
#include <thylacine/notes.h>
#include <thylacine/poll.h>
#include <thylacine/proc.h>
#include <thylacine/sched.h>
#include <thylacine/spinlock.h>
#include <thylacine/syscall.h>
#include <thylacine/thread.h>
#include <thylacine/vivarium.h>

#include "../../arch/arm64/exception.h"
#include "../../arch/arm64/timer.h"
#include "../../arch/arm64/uaccess.h"

#define NW_HANDLER 0x4000u
#define NW_BIT(b)  (1ull << (b))
#define NW_USR1    NW_BIT(NOTE_BIT_USR1)
#define NW_USR2    NW_BIT(NOTE_BIT_USR2)
#define NW_CHILD   NW_BIT(NOTE_BIT_CHILD_EXIT)
#define NW_EINTR   (-(s64)T_E_INTR)
#define NW_POLL_OFF (-2)
#define NW_TERM    NW_BIT(NOTE_BIT_TERM)

static struct Proc *nw_proc(bool handler) {
    struct Proc *p = proc_alloc();
    if (!p) return NULL;
    p->state = PROC_STATE_ALIVE;
    if (handler) notes_set_handler(p, NW_HANDLER);
    return p;
}

static void nw_free(struct Proc *p) {
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}

static u32 nw_queued(struct Proc *p) {
    spin_lock(&p->notes->lock);
    u32 n = p->notes->count;
    spin_unlock(&p->notes->lock);
    return n;
}

static bool nw_name_is(const struct Note *n, const char *want) {
    for (u32 i = 0; i < NOTE_NAME_MAX; i++) {
        if (n->name[i] != want[i]) return false;
        if (want[i] == 0) return true;
    }
    return true;
}

// A Thread for what never sleeps: a poll of the queue reads its word and its mask.
static struct Thread g_nw_fake;

static void nw_fake_on(struct Proc *p) {
    u8 *raw = (u8 *)&g_nw_fake;
    for (u32 i = 0; i < sizeof(g_nw_fake); i++) raw[i] = 0;
    g_nw_fake.magic = THREAD_MAGIC;
    g_nw_fake.proc  = p;
}

// -----------------------------------------------------------------------------
// The take word, on a fake thread: nothing here sleeps.
// -----------------------------------------------------------------------------

// A tty row names itself and no other, the family bit names all five, and what is left
// keeps its order. The control is the poll that finds nothing: a take that ignored the
// word would answer 0 at the first call.
void test_notewait_take_names_its_rows(void) {
    struct Proc *p = nw_proc(false);
    TEST_ASSERT(p != NULL, "proc_alloc");
    nw_fake_on(p);
    struct Note n;
    int d = 0;

    TEST_EXPECT_EQ(notes_post(p, NOTE_NAME_TTY_HUP, 0u, NULL, true), 0, "post hup");
    TEST_EXPECT_EQ(notes_post(p, NOTE_NAME_INTERRUPT, 0u, NULL, true), 0, "post interrupt");
    TEST_EXPECT_EQ(notes_post(p, NOTE_NAME_TTY_WINCH, 0u, NULL, true), 0, "post winch");
    TEST_EXPECT_EQ(notes_post(p, NOTE_NAME_TTY_QUIT, 0u, NULL, true), 0, "post quit");

    s64 none = notes_wait_take(&g_nw_fake, NOTE_TAKE_TTY_SUSP | NW_USR1, 0, &n, &d);
    s64 r1   = notes_wait_take(&g_nw_fake, NOTE_TAKE_TTY_WINCH, 0, &n, &d);
    bool n1  = nw_name_is(&n, NOTE_NAME_TTY_WINCH);
    u32 left = nw_queued(p);
    s64 r2   = notes_wait_take(&g_nw_fake, NW_BIT(NOTE_BIT_TTY), 0, &n, &d);
    bool n2  = nw_name_is(&n, NOTE_NAME_TTY_HUP);
    s64 r3   = notes_wait_take(&g_nw_fake, NW_BIT(NOTE_BIT_TTY), 0, &n, &d);
    bool n3  = nw_name_is(&n, NOTE_NAME_TTY_QUIT);
    s64 r4   = notes_wait_take(&g_nw_fake, 0, 0, &n, &d);
    u32 end  = nw_queued(p);

    g_nw_fake.proc = NULL;
    nw_free(p);

    TEST_EXPECT_EQ(none, -(s64)T_E_AGAIN, "nothing the word names: the poll answers EAGAIN");
    TEST_EXPECT_EQ(r1, 0ll, "the winch row");
    TEST_ASSERT(n1, "takes the winch and not the hangup ahead of it");
    TEST_EXPECT_EQ(left, 3u, "and only the winch");
    TEST_EXPECT_EQ(r2, 0ll, "the family bit");
    TEST_ASSERT(n2, "takes the oldest of the family");
    TEST_EXPECT_EQ(r3, 0ll, "the family bit again");
    TEST_ASSERT(n3, "past the interrupt it does not name");
    TEST_EXPECT_EQ(r4, -(s64)T_E_AGAIN, "an empty word takes nothing");
    TEST_EXPECT_EQ(end, 1u, "the interrupt stays queued");
}

void test_notewait_take_word(void) {
    TEST_ASSERT(notes_take_word_valid(NW_USR1 | NOTE_TAKE_TTY_HUP), "a family and a row");
    TEST_ASSERT(notes_take_word_valid(0), "an empty word: sigwait of signals with no note");
    TEST_ASSERT(!notes_take_word_valid(NW_BIT(NOTE_BIT_KILL)), "kill is nobody's to take");
    TEST_ASSERT(!notes_take_word_valid(NW_BIT(NOTE_BIT_SNARE)), "no snare is ever queued");
    TEST_ASSERT(notes_take_word_valid(NOTE_TAKE_TTY_TTIN), "the last tty row");
    TEST_ASSERT(!notes_take_word_valid(NW_BIT(22)), "above the tty rows");
    TEST_ASSERT(!notes_take_word_valid(NW_BIT(12)), "between the families and the rows");

    const u64 sig = 1ull;
    TEST_EXPECT_EQ(notes_take_for_sigset(sig << (VIV_SIGWINCH - 1)), NOTE_TAKE_TTY_WINCH,
                   "SIGWINCH is its row, not the family");
    TEST_EXPECT_EQ(notes_take_for_sigset(sig << (VIV_SIGINT - 1)), NW_BIT(NOTE_BIT_INTERRUPT),
                   "SIGINT is its family");
    TEST_EXPECT_EQ(notes_take_for_sigset(sig << (VIV_SIGKILL - 1)), 0ull, "SIGKILL names nothing");
    TEST_EXPECT_EQ(notes_take_for_sigset(sig << (14 - 1)), 0ull, "SIGALRM has no note");
    TEST_EXPECT_EQ(notes_take_for_sigset(sig << (VIV_SIGSEGV - 1)), 0ull, "no snare is queued");
    TEST_EXPECT_EQ(notes_take_for_sigset(sig << 63), 0ull, "the top of the set");
    TEST_ASSERT(notes_take_word_valid(notes_take_for_sigset(~0ull)),
                "every signal at once reads as a word SYS_NOTE_WAIT would take");
}

// The caught twin: a stale latch would unwind every later wait for nothing.
static void nw_take_drains_caught(void) {
    struct Proc *p = nw_proc(true);
    TEST_ASSERT(p != NULL, "proc_alloc");
    nw_fake_on(p);
    g_nw_fake.note_mask = NW_USR1;
    struct Note n;
    int d = 0;
    s64 row = sys_note_dispose_for_proc(p, NOTE_NAME_USR1, NOTE_DISP_CAUGHT, 0);
    int posted = notes_post(p, NOTE_NAME_USR1, 0u, NULL, true);
    bool armed = proc_caught_note_pending(p);
    s64 r = notes_wait_take(&g_nw_fake, NW_USR1, 0, &n, &d);
    bool drained = !proc_caught_note_pending(p);
    notes_wait_untake(&g_nw_fake, d, &n);
    bool rearmed = proc_caught_note_pending(p);
    g_nw_fake.proc = NULL;
    nw_free(p);

    TEST_EXPECT_EQ(row, 0ll, "usr1 caught");
    TEST_EXPECT_EQ(posted, 0, "post usr1");
    TEST_ASSERT(armed, "the post armed the caught latch: the fixture has something to drain");
    TEST_EXPECT_EQ(r, 0ll, "taken");
    TEST_ASSERT(drained, "the last usr1 gone, its caught latch is gone");
    TEST_ASSERT(rearmed, "put back, a caught note stays armed");
}

// The pop drains what the post armed, as a read of the fd does; a note the caller could
// not hand over goes back at the head with both latches. N-2: taken exactly once.
void test_notewait_take_drains_and_untake_rearms(void) {
    struct Proc *p = nw_proc(false);
    TEST_ASSERT(p != NULL, "proc_alloc");
    nw_fake_on(p);
    g_nw_fake.note_mask = NW_BIT(NOTE_BIT_TERM);
    struct Note n;
    int d = 0;

    TEST_EXPECT_EQ(sys_note_dispose_for_proc(p, NOTE_NAME_CHILD_EXIT, NOTE_DISP_DEFAULT, 0), 0ll,
                   "a table governs");
    TEST_EXPECT_EQ(notes_post(p, NOTE_NAME_TERM, 0u, NULL, true), 0, "post term");
    TEST_EXPECT_EQ(notes_post(p, NOTE_NAME_INTERRUPT, 0u, NULL, true), 0, "post interrupt");
    bool armed = (__atomic_load_n(&p->proc_flags, __ATOMIC_ACQUIRE) &
                  PROC_FLAG_TERM_TERMINATE_PENDING) != 0;

    s64 r = notes_wait_take(&g_nw_fake, NW_BIT(NOTE_BIT_TERM), 0, &n, &d);
    bool took = nw_name_is(&n, NOTE_NAME_TERM);
    int  from = d;
    bool drained = (__atomic_load_n(&p->proc_flags, __ATOMIC_ACQUIRE) &
                    PROC_FLAG_TERM_TERMINATE_PENDING) == 0;

    notes_wait_untake(&g_nw_fake, d, &n);
    bool rearmed = (__atomic_load_n(&p->proc_flags, __ATOMIC_ACQUIRE) &
                    PROC_FLAG_TERM_TERMINATE_PENDING) != 0;
    u32 back = nw_queued(p);
    struct Note head;
    spin_lock(&p->notes->lock);
    int peeked = notes_peek_for_fd_locked(p, NULL, &head);
    spin_unlock(&p->notes->lock);
    bool at_head = peeked && nw_name_is(&head, NOTE_NAME_TERM);

    g_nw_fake.proc = NULL;
    nw_free(p);

    TEST_ASSERT(armed, "the post armed term's latch: the fixture has something to drain");
    TEST_EXPECT_EQ(r, 0ll, "taken");
    TEST_ASSERT(took, "term");
    TEST_EXPECT_EQ(from, -1, "off the queue");
    TEST_ASSERT(drained, "the last term gone, its latch is gone");
    TEST_ASSERT(rearmed, "put back, a default that ends the Proc stays armed");
    TEST_EXPECT_EQ(back, 2u, "both notes queued");
    TEST_ASSERT(at_head, "and it is next, as it was");
    nw_take_drains_caught();
}

// A thread's own note comes before a shared one of its family, as at the tail. Put back,
// it is on the word again.
void test_notewait_take_own_word_first(void) {
    struct Proc *p = nw_proc(false);
    TEST_ASSERT(p != NULL, "proc_alloc");
    nw_fake_on(p);
    struct Note n;
    int d = 0;

    TEST_EXPECT_EQ(notes_post(p, NOTE_NAME_USR1, 7u, NULL, true), 0, "post usr1");
    g_nw_fake.note_direct = (u16)NW_USR1;
    s64 r1 = notes_wait_take(&g_nw_fake, NW_USR1, 0, &n, &d);
    int d1 = d;
    u32 a1 = n.arg;
    u16 w1 = g_nw_fake.note_direct;
    notes_wait_untake(&g_nw_fake, d, &n);
    u16 w2 = g_nw_fake.note_direct;
    g_nw_fake.note_direct = 0;
    s64 r2 = notes_wait_take(&g_nw_fake, NW_USR1, 0, &n, &d);
    int d2 = d;
    u32 a2 = n.arg;

    g_nw_fake.proc = NULL;
    nw_free(p);

    TEST_EXPECT_EQ(r1, 0ll, "taken");
    TEST_EXPECT_EQ(d1, (int)NOTE_BIT_USR1, "from the word");
    TEST_EXPECT_EQ(a1, 0u, "a word's note has no arg, so it is not the queued one");
    TEST_EXPECT_EQ((u32)w1, 0u, "the bit is gone");
    TEST_EXPECT_EQ((u32)w2, (u32)NW_USR1, "put back on the word");
    TEST_EXPECT_EQ(r2, 0ll, "the queued one is still there");
    TEST_EXPECT_EQ(d2, -1, "off the queue");
    TEST_EXPECT_EQ(a2, 7u, "with its arg");
}

// As devnotes_read's R3-F1: a queued kill sends the thread to the tail, which alone may
// pop it, or a taker would sleep through its own death.
void test_notewait_take_leaves_a_kill(void) {
    struct Proc *p = nw_proc(false);
    TEST_ASSERT(p != NULL, "proc_alloc");
    nw_fake_on(p);
    struct Note n;
    int d = 0;
    TEST_EXPECT_EQ(notes_post(p, NOTE_NAME_KILL, 0u, NULL, true), 0, "post kill");
    s64 r = notes_wait_take(&g_nw_fake, NW_USR1, -1, &n, &d);
    u32 left = nw_queued(p);
    g_nw_fake.proc = NULL;
    nw_free(p);
    TEST_EXPECT_EQ(r, NW_EINTR, "the wait ends without sleeping");
    TEST_EXPECT_EQ(left, 1u, "and the kill is the tail's");
}

// -----------------------------------------------------------------------------
// A thread that really waits.
// -----------------------------------------------------------------------------

static volatile u32  g_nw_done;
static volatile bool g_nw_exited;
static volatile s64  g_nw_rc;
static volatile u64  g_nw_mask_during, g_nw_mask_after, g_nw_elr, g_nw_x0, g_nw_saved_during;
static volatile u8   g_nw_flags_during, g_nw_flags_after;
static volatile bool g_nw_unwound;
static u64           g_nw_old, g_nw_set;
static s64           g_nw_timeout;
static bool          g_nw_take_form, g_nw_in_handler, g_nw_discard_first;
// The poll form's window, with sys_poll_sleep_for standing in for the poll: a kernel test
// has no user array to copy. < 0 is off. The result, when set, is what the call answers.
static s32           g_nw_poll_ms;
static s64           g_nw_poll_result;
static bool          g_nw_poll_answers;
static bool          g_nw_stop_at_the_tail;
static bool          g_nw_via_handler;
static u64           g_nw_h_rec, g_nw_h_timeout;
static volatile s64  g_nw_begun;
static struct Note   g_nw_note;
static volatile int  g_nw_direct;
static u64           g_nw_sp;
static bool          g_nw_tail_in_handler;     // the tail runs as if a handler did, under g_nw_tail_mask
static u64           g_nw_tail_mask;
// A phenotype's frame is larger than a page.
#define NW_STACK     (2u * PAGE_SIZE)
_Static_assert(VIV_SIGFRAME_TOTAL + 16u + 64u <= NW_STACK, "a frame of either kind fits");
static u64           g_nw_stack;               // user pages for the frame, 0 for none
static volatile bool g_nw_handled;             // the tail entered a handler
static bool          g_nw_flood;               // nw_flood runs before the tail
static bool          g_nw_call;                // a restartable call that a note or g_nw_break ends
static u8            g_nw_break;
static volatile u64  g_nw_back_pc, g_nw_back_x0;   // where and with what the handler goes back
static volatile u32  g_nw_flooded;

// A full queue: all but one of its notes are dropped by a look, and the last is a stop. And
// a caught note on the thread's own word, which takes no slot.
static void nw_flood(struct Thread *t) {
    for (u32 i = 0; i + 1u < NOTE_QUEUE_DEPTH; i++)
        (void)notes_post(t->proc, NOTE_NAME_CHILD_EXIT, i, NULL, false);
    (void)notes_post(t->proc, NOTE_NAME_TTY_SUSP, 0u, NULL, true);
    g_nw_flooded = nw_queued(t->proc);
    (void)proc_note_thread(t->proc, t->tid, NOTE_NAME_USR2, NULL);
}

static void nw_entry(void) {
    struct Thread *t = current_thread();
    int d = -2;

    t->note_call_x0       = 0x77u;
    t->note_mask          = g_nw_old;
    if (g_nw_in_handler) {
        t->in_handler      = true;
        t->note_saved_mask = NW_CHILD;
    }
    s64 rc;
    if (g_nw_via_handler) {
        rc = sys_note_wait_handler(NOTE_WAIT_SUSPEND, g_nw_set, g_nw_h_rec, g_nw_h_timeout, 0);
    } else if (g_nw_poll_ms != NW_POLL_OFF) {
        t->note_interruptible = true;
        rc = notes_wait_mask_begin(t, g_nw_set, g_nw_poll_ms < 0);
        g_nw_begun = rc;
        if (rc == 0) {
            rc = g_nw_poll_answers ? g_nw_poll_result : sys_poll_sleep_for(g_nw_poll_ms);
            notes_wait_mask_end(t, rc);
        }
    } else if (g_nw_call) {
        t->note_interruptible = t->note_restartable = true;
        t->note_break = g_nw_break;
        rc = thread_caught_note_unwinds(t) ? NW_EINTR : 0;
    } else {
        rc = g_nw_take_form ? notes_wait_take(t, g_nw_set, g_nw_timeout, &g_nw_note, &d)
                            : notes_wait_suspend(t, g_nw_set);
    }
    t->note_interruptible = false;
    g_nw_rc           = rc;
    g_nw_direct       = d;
    g_nw_mask_during  = t->note_mask;
    g_nw_saved_during = t->note_saved_mask;
    g_nw_flags_during = t->note_wait_flags;
    g_nw_unwound      = t->note_call_unwound;
    if (g_nw_in_handler) {
        t->in_handler = false;
        t->note_mask  = 0;
    }
    if (g_nw_discard_first) (void)notes_discard_name(t->proc, NOTE_NAME_USR1);
    if (g_nw_flood) nw_flood(t);
    // Written once here: the tail's own copy must not have to fill the pages.
    if (g_nw_stack) (void)test_user_pages_in(g_nw_stack, NW_STACK);
    if (g_nw_tail_in_handler) {
        t->in_handler = true;
        t->note_mask  = g_nw_tail_mask;
    }
    if (g_nw_stop_at_the_tail) {
        t->note_mask = 0;
        t->note_wait_flags = 0;
        g_nw_done = 1u;
        test_thread_park_terminal(&g_nw_exited);
    }

    struct exception_context ctx;
    for (size_t k = 0; k < sizeof(ctx); k++) ((u8 *)&ctx)[k] = 0;
    ctx.sp      = g_nw_sp;
    ctx.elr     = 0x8000u;
    ctx.regs[0] = (u64)rc;
    irq_state_t s = spin_lock_irqsave(NULL);   // the tail runs masked (#713)
    notes_deliver_at_el0_return(&ctx);
    spin_unlock_irqrestore(NULL, s);
    g_nw_elr         = ctx.elr;
    g_nw_x0          = ctx.regs[0];
    g_nw_mask_after  = t->note_mask;
    g_nw_flags_after = t->note_wait_flags;
    g_nw_handled     = !g_nw_tail_in_handler && t->in_handler;
    if (g_nw_call && t->in_handler && t->proc->phenotype != PHENO_LINUX) {
        g_nw_back_pc = t->note_saved_elr;
        g_nw_back_x0 = t->note_saved_regs[0];
    } else if (g_nw_call && t->in_handler) {
        u64 pc = 0, x0 = 0;
        if (uaccess_copy_in(&pc, ctx.sp + __builtin_offsetof(struct viv_sigframe_head, uc.uc_mcontext.pc), sizeof(pc)) == 0 &&
            uaccess_copy_in(&x0, ctx.sp + __builtin_offsetof(struct viv_sigframe_head, uc.uc_mcontext.regs), sizeof(x0)) == 0) {
            g_nw_back_pc = pc;
            g_nw_back_x0 = x0;
        }
    }
    t->in_handler    = false;

    g_nw_done = 1u;
    test_thread_park_terminal(&g_nw_exited);
}

struct nw_run {
    struct Proc   *p;
    struct Thread *t;
    int            tid;
    bool           finished;
};

static void nw_reset(u64 old, u64 set, bool take_form, s64 timeout) {
    g_nw_done = 0; g_nw_exited = false; g_nw_rc = 0x7fffffff;
    g_nw_mask_during = g_nw_mask_after = g_nw_saved_during = 0; g_nw_elr = g_nw_x0 = 0;
    g_nw_flags_during = g_nw_flags_after = 0xffu; g_nw_unwound = false;
    g_nw_old = old; g_nw_set = set; g_nw_timeout = timeout;
    g_nw_take_form = take_form; g_nw_in_handler = false; g_nw_discard_first = false;
    g_nw_poll_ms = NW_POLL_OFF; g_nw_poll_result = 0; g_nw_poll_answers = false;
    g_nw_stop_at_the_tail = false;
    g_nw_tail_in_handler = false; g_nw_tail_mask = 0;
    g_nw_via_handler = false; g_nw_h_rec = 0; g_nw_h_timeout = 0;
    g_nw_begun = 0x7fffffff;
    g_nw_direct = -3;
    g_nw_sp = 0x10000000u;
    g_nw_stack = 0; g_nw_handled = false;
    g_nw_flood = false; g_nw_flooded = 0;
    g_nw_call = false; g_nw_break = 0; g_nw_back_pc = g_nw_back_x0 = 0;
    for (u32 i = 0; i < sizeof(g_nw_note); i++) ((u8 *)&g_nw_note)[i] = 0;
}

static bool nw_start(struct nw_run *r, struct Proc *p) {
    r->p = p;
    r->t = thread_create(p, nw_entry);
    r->finished = false;
    if (!r->t) return false;
    r->tid = r->t->tid;
    ready(r->t);
    return true;
}

// Runs the thread until it blocks or is done. Which of them a caller expected is the
// caller's to read off g_nw_done.
static bool nw_until_blocked(struct nw_run *r) {
    struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
    while (test_limit_left(&dl)) {
        if (g_nw_done) return false;
        if (test_thread_sleeping(r->p, r->tid)) return true;
        sched();
    }
    return false;
}

static bool nw_until_done(void) {
    struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
    while (!g_nw_done && test_limit_left(&dl)) sched();
    return g_nw_done != 0;
}

static void nw_finish(struct nw_run *r) {
    if (g_nw_done) {
        test_thread_join_last(r->p, &g_nw_exited);
        r->finished = test_proc_threads_freed(r->p);
    }
    test_proc_free_drained(r->p);
}

// A group that a parent of the same session in another group anchors: the stop of an
// orphaned one is dropped, and a leg that wants none would pass for that reason.
static struct Proc *nw_leader(void) {
    struct Proc *leader = proc_alloc();
    if (leader) proc_test_link(leader);
    return leader;
}

static void nw_anchor(struct Proc *leader, struct Proc *p) {
    p->sid  = (u32)leader->pid;
    p->pgid = (u32)p->pid;
    proc_test_link_child(leader, p);
}

static void nw_leader_free(struct Proc *leader) {
    proc_test_unlink(leader);
    leader->state = PROC_STATE_ZOMBIE;
    proc_free(leader);
}

static bool nw_stack_on(struct Proc *p) {
    g_nw_stack = test_user_pages(p, NW_STACK);
    if (g_nw_stack) g_nw_sp = g_nw_stack + NW_STACK - 64u;
    return g_nw_stack != 0;
}

// The mask is the wait's while it stands. A caught note the wait's mask admits and the
// thread's holds ends it, and a frame that will not build leaves the note queued and
// the EINTR standing: re-issuing would spin. The thread's mask is back all the same.
void test_notewait_suspend_frame_fails_mask_back(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *p = nw_proc(true);
    TEST_ASSERT(p != NULL, "proc_alloc");
    TEST_EXPECT_EQ(sys_note_dispose_for_proc(p, NOTE_NAME_USR1, NOTE_DISP_CAUGHT, 0), 0ll, "row");
    nw_reset(NW_USR1 | NW_USR2, NW_USR2, false, -1);
    struct nw_run r;
    bool started = nw_start(&r, p);
    bool blocked = started && nw_until_blocked(&r);
    bool posted  = false;
    if (blocked) {
        posted = notes_post(p, NOTE_NAME_USR1, 0u, NULL, true) == 0;
        proc_caught_note_wake(p);
    }
    bool done = blocked && nw_until_done();
    u32 left = nw_queued(p);
    nw_finish(&r);

    TEST_ASSERT(started, "thread_create");
    TEST_ASSERT(blocked, "the wait stands before any note");
    TEST_ASSERT(posted && done, "a note the wait's mask admits ends it");
    TEST_EXPECT_EQ(g_nw_rc, NW_EINTR, "sigsuspend answers EINTR");
    TEST_EXPECT_EQ((u64)g_nw_mask_during, NW_USR2, "under the wait's mask");
    TEST_EXPECT_EQ((u32)g_nw_flags_during, NOTE_WF_MASK_HELD | NOTE_WF_NOHAND, "held for the tail");
    TEST_ASSERT(g_nw_unwound, "it unwound for the note");
    TEST_EXPECT_EQ((u64)g_nw_elr, 0x8000ull, "the note is still deliverable: no re-issue");
    TEST_EXPECT_EQ((s64)g_nw_x0, NW_EINTR, "x0 stands");
    TEST_EXPECT_EQ((u64)g_nw_mask_after, NW_USR1 | NW_USR2, "the tail put the thread's mask back");
    TEST_EXPECT_EQ((u32)g_nw_flags_after, 0u, "and ended the marks");
    TEST_EXPECT_EQ(left, 1u, "the note waits under the thread's own mask");
}

// A note that is gone by the tail, a peer's or a row's that changed: no handler ran, so
// the wait was never interrupted as far as the program can tell, and the call goes again
// with its first argument, under the mask the thread had.
void test_notewait_suspend_note_gone_reissues(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *p = nw_proc(true);
    TEST_ASSERT(p != NULL, "proc_alloc");
    TEST_EXPECT_EQ(sys_note_dispose_for_proc(p, NOTE_NAME_USR1, NOTE_DISP_CAUGHT, 0), 0ll, "row");
    nw_reset(NW_USR1, 0, false, -1);
    g_nw_discard_first = true;
    struct nw_run r;
    bool started = nw_start(&r, p);
    bool blocked = started && nw_until_blocked(&r);
    if (blocked) {
        (void)notes_post(p, NOTE_NAME_USR1, 0u, NULL, true);
        proc_caught_note_wake(p);
    }
    bool done = blocked && nw_until_done();
    nw_finish(&r);

    TEST_ASSERT(started && blocked && done, "the wait stood and the note ended it");
    TEST_EXPECT_EQ(g_nw_rc, NW_EINTR, "the wait unwound");
    TEST_EXPECT_EQ((u64)g_nw_elr, 0x7ffcull, "no handler ran: the call is re-issued");
    TEST_EXPECT_EQ((u64)g_nw_x0, 0x77ull, "with its first argument");
    TEST_EXPECT_EQ((u64)g_nw_mask_after, NW_USR1, "and the thread's mask");
}

// The race sigsuspend exists to close: blocked, the note comes, then the wait opens the
// mask. It must not sleep through a note that has already arrived.
void test_notewait_suspend_held_note_ends_it(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *p = nw_proc(true);
    TEST_ASSERT(p != NULL, "proc_alloc");
    TEST_EXPECT_EQ(sys_note_dispose_for_proc(p, NOTE_NAME_USR1, NOTE_DISP_CAUGHT, 0), 0ll, "row");
    TEST_EXPECT_EQ(notes_post(p, NOTE_NAME_USR1, 0u, NULL, true), 0, "posted before the wait");
    nw_reset(NW_USR1, 0, false, -1);
    struct nw_run r;
    bool started = nw_start(&r, p);
    bool done = started && nw_until_done();
    nw_finish(&r);

    TEST_ASSERT(started && done, "the wait ended with nobody waking it");
    TEST_EXPECT_EQ(g_nw_rc, NW_EINTR, "EINTR");
    TEST_ASSERT(g_nw_unwound, "marked for the tail");
    TEST_EXPECT_EQ((u64)g_nw_mask_after, NW_USR1, "the thread's mask is back");
}

// A default that ignores, queued under the mask the thread had. It arms no latch and
// wakes nobody; only the tail acts on it. So the call goes to the tail, the tail discards
// it, and with no handler run the call goes again and now it can sleep. A stop's path is
// the same one, and needs a pgrp to park in: pty-susp-pouch's.
void test_notewait_suspend_tail_note_goes_to_the_tail(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *p = nw_proc(false);
    TEST_ASSERT(p != NULL, "proc_alloc");
    TEST_EXPECT_EQ(sys_note_dispose_for_proc(p, NOTE_NAME_CHILD_EXIT, NOTE_DISP_DEFAULT, 0), 0ll,
                   "a table governs");
    TEST_EXPECT_EQ(notes_post(p, NOTE_NAME_CHILD_EXIT, 0u, NULL, true), 0, "posted under the mask");
    nw_reset(NW_CHILD, 0, false, -1);
    struct nw_run r;
    bool started = nw_start(&r, p);
    bool done = started && nw_until_done();
    u32 left = nw_queued(p);
    nw_finish(&r);

    TEST_ASSERT(started && done, "the call did not sleep on a note only the tail can take");
    TEST_EXPECT_EQ((u64)g_nw_elr, 0x7ffcull, "the tail took it and the call goes again");
    TEST_EXPECT_EQ((u64)g_nw_x0, 0x77ull, "with its first argument");
    TEST_EXPECT_EQ(left, 0u, "the note is gone");
    TEST_EXPECT_EQ((u64)g_nw_mask_after, NW_CHILD, "the thread's mask is back");
}

// The same call and note, with an sp the tail refuses: it takes nothing, so a re-issue
// would find the same note and never come back to EL0. The call reports instead.
void test_notewait_suspend_bad_sp_keeps_eintr(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *p = nw_proc(false);
    TEST_ASSERT(p != NULL, "proc_alloc");
    TEST_EXPECT_EQ(sys_note_dispose_for_proc(p, NOTE_NAME_CHILD_EXIT, NOTE_DISP_DEFAULT, 0), 0ll,
                   "a table governs");
    TEST_EXPECT_EQ(notes_post(p, NOTE_NAME_CHILD_EXIT, 0u, NULL, true), 0, "posted under the mask");
    nw_reset(NW_CHILD, 0, false, -1);
    g_nw_sp = 0;
    struct nw_run r;
    bool started = nw_start(&r, p);
    bool done = started && nw_until_done();
    u32 left = nw_queued(p);
    nw_finish(&r);

    TEST_ASSERT(started && done, "the call did not sleep");
    TEST_EXPECT_EQ((u64)g_nw_elr, 0x8000ull, "no re-issue");
    TEST_EXPECT_EQ((s64)g_nw_x0, NW_EINTR, "EINTR stands");
    TEST_EXPECT_EQ(left, 1u, "the tail took nothing");
    TEST_EXPECT_EQ((u64)g_nw_mask_after, NW_CHILD, "the thread's mask is back");
}

// Its waits never unwind for a caught note, so nothing could end this one. One variable
// from the legs above: the same Proc with a row.
void test_notewait_suspend_refused(void) {
    struct Proc *p = nw_proc(true);
    TEST_ASSERT(p != NULL, "proc_alloc");
    nw_fake_on(p);
    g_nw_fake.note_mask = NW_USR1;
    s64 r = notes_wait_suspend(&g_nw_fake, 0);
    u64 mask = g_nw_fake.note_mask;
    u8 flags = g_nw_fake.note_wait_flags;
    s64 row = sys_note_dispose_for_proc(p, NOTE_NAME_USR1, NOTE_DISP_CAUGHT, 0);
    bool governs = notes_table_governs(p);
    g_nw_fake.proc = NULL;
    nw_free(p);
    TEST_EXPECT_EQ(r, -(s64)T_E_INVAL, "no table: refused");
    TEST_EXPECT_EQ(mask, NW_USR1, "the mask untouched");
    TEST_EXPECT_EQ((u32)flags, 0u, "and no mark");
    TEST_EXPECT_EQ(row, 0ll, "a row");
    TEST_ASSERT(governs, "and then a table governs: what the refusal asks");
}

// No handler can run inside a handler, and the saved slot is the handler's. So the masks
// stay as they are; the wait ends at a note its mask admits, which stays queued for the
// handler's return. A note it holds does not end it.
void test_notewait_suspend_in_a_handler(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *p = nw_proc(true);
    TEST_ASSERT(p != NULL, "proc_alloc");
    TEST_EXPECT_EQ(sys_note_dispose_for_proc(p, NOTE_NAME_USR1, NOTE_DISP_CAUGHT, 0), 0ll, "row");
    TEST_EXPECT_EQ(sys_note_dispose_for_proc(p, NOTE_NAME_USR2, NOTE_DISP_CAUGHT, 0), 0ll, "row");
    nw_reset(NW_USR1 | NW_USR2, NW_USR1, false, -1);
    g_nw_in_handler = true;
    struct nw_run r;
    bool started = nw_start(&r, p);
    bool blocked = started && nw_until_blocked(&r);
    bool rode = false;
    if (blocked) {
        (void)notes_post(p, NOTE_NAME_USR1, 0u, NULL, true);
        proc_caught_note_wake(p);
        for (u32 i = 0; i < 16u; i++) sched();
        (void)notes_post(p, NOTE_NAME_CHILD_EXIT, 0u, NULL, true);
        for (u32 i = 0; i < 16u; i++) sched();
        rode = g_nw_done == 0 && test_thread_sleeping(p, r.tid);
        (void)notes_post(p, NOTE_NAME_USR2, 0u, NULL, true);
        proc_caught_note_wake(p);
    }
    bool done = blocked && nw_until_done();
    u32 left = nw_queued(p);
    nw_finish(&r);

    TEST_ASSERT(started && blocked, "the wait stands");
    TEST_ASSERT(rode, "a note its mask holds does not end it, nor one no handler takes");
    TEST_ASSERT(done, "one it admits does");
    TEST_EXPECT_EQ(g_nw_rc, NW_EINTR, "EINTR");
    TEST_EXPECT_EQ((u64)g_nw_mask_during, NW_USR1 | NW_USR2, "the handler's mask untouched");
    TEST_EXPECT_EQ((u32)g_nw_flags_during, 0u, "nothing held: the saved slot is the handler's");
    TEST_EXPECT_EQ(left, 3u, "all three wait for the handler's return");
}

// A handler no one had installed when the wait began. The class skips a Proc with no
// handler, and a wait with no other end must still unwind for it.
void test_notewait_suspend_handler_installed_late(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *p = nw_proc(false);
    TEST_ASSERT(p != NULL, "proc_alloc");
    TEST_EXPECT_EQ(sys_note_dispose_for_proc(p, NOTE_NAME_CHILD_EXIT, NOTE_DISP_DEFAULT, 0), 0ll,
                   "a table, and no handler");
    nw_reset(0, 0, false, -1);
    struct nw_run r;
    bool started = nw_start(&r, p);
    bool blocked = started && nw_until_blocked(&r);
    s64 row = -1;
    bool posted = false;
    if (blocked) {
        notes_set_handler(p, NW_HANDLER);
        row = sys_note_dispose_for_proc(p, NOTE_NAME_USR1, NOTE_DISP_CAUGHT, 0);
        posted = notes_post(p, NOTE_NAME_USR1, 0u, NULL, true) == 0;
        proc_caught_note_wake(p);
    }
    bool done = blocked && nw_until_done();
    nw_finish(&r);

    TEST_ASSERT(started && blocked, "the wait stands with no handler");
    TEST_EXPECT_EQ(row, 0ll, "the peer's row");
    TEST_ASSERT(posted && done, "the note ends it");
    TEST_EXPECT_EQ(g_nw_rc, NW_EINTR, "EINTR");
    TEST_ASSERT(g_nw_unwound, "it unwound for the note");
}

// Masked, as POSIX asks of a taker: it arms no latch and wakes no walk. The queue's own
// hook is the wake, and a timed form and a forever form differ only in that one may be
// re-issued.
void test_notewait_take_sleeps_until_posted(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *p = nw_proc(true);
    TEST_ASSERT(p != NULL, "proc_alloc");
    TEST_EXPECT_EQ(sys_note_dispose_for_proc(p, NOTE_NAME_USR1, NOTE_DISP_CAUGHT, 0), 0ll, "row");
    nw_reset(NW_USR1, NW_USR1, true, -1);
    struct nw_run r;
    bool started = nw_start(&r, p);
    bool blocked = started && nw_until_blocked(&r);
    if (blocked) (void)notes_post(p, NOTE_NAME_USR1, 42u, NULL, true);
    bool done = blocked && nw_until_done();
    u32 left = nw_queued(p);
    nw_finish(&r);

    TEST_ASSERT(started && blocked, "the wait stands");
    TEST_ASSERT(done, "the post alone wakes a taker that masked the family");
    TEST_EXPECT_EQ(g_nw_rc, 0ll, "taken");
    TEST_ASSERT(nw_name_is(&g_nw_note, NOTE_NAME_USR1), "the note");
    TEST_EXPECT_EQ(g_nw_note.arg, 42u, "with its arg");
    TEST_EXPECT_EQ(left, 0u, "consumed");
    TEST_EXPECT_EQ((u64)g_nw_mask_during, NW_USR1, "the mask never moved");
    TEST_EXPECT_EQ((u32)g_nw_flags_during, NOTE_WF_NOHAND, "a forever wait goes again if no handler ran");
    TEST_EXPECT_EQ((u64)g_nw_elr, 0x8000ull, "a take is an answer, not a re-issue");
    TEST_EXPECT_EQ((u32)g_nw_flags_after, 0u, "the tail ended the mark");
}

// A note posted at this thread, masked. The word is not the queue, so the post has to
// wake the list as well as rouse the thread.
void test_notewait_take_wakes_for_its_word(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *p = nw_proc(true);
    TEST_ASSERT(p != NULL, "proc_alloc");
    TEST_EXPECT_EQ(sys_note_dispose_for_proc(p, NOTE_NAME_USR1, NOTE_DISP_CAUGHT, 0), 0ll, "row");
    nw_reset(NW_USR1, NW_USR1, true, -1);
    struct nw_run r;
    bool started = nw_start(&r, p);
    bool blocked = started && nw_until_blocked(&r);
    int  posted = blocked ? proc_note_thread(p, r.tid, NOTE_NAME_USR1, NULL) : -99;
    bool done = blocked && nw_until_done();
    nw_finish(&r);

    TEST_ASSERT(started && blocked, "the wait stands");
    TEST_EXPECT_EQ(posted, 0, "posted at the thread");
    TEST_ASSERT(done, "its word wakes it");
    TEST_EXPECT_EQ(g_nw_rc, 0ll, "taken");
    TEST_EXPECT_EQ(g_nw_direct, (int)NOTE_BIT_USR1, "off the word");
    TEST_ASSERT(nw_name_is(&g_nw_note, NOTE_NAME_USR1), "the note");
}

// A note that its taker gives back wakes who came to take one meanwhile: that wait looked
// while the note was out. child_exit arms no latch, so the queue's list alone can tell it.
void test_notewait_untake_wakes_another_taker(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *p = nw_proc(false);
    TEST_ASSERT(p != NULL, "proc_alloc");
    nw_fake_on(p);
    struct Note n;
    int d = 0;
    bool took = notes_post(p, NOTE_NAME_CHILD_EXIT, 42u, NULL, true) == 0 &&
                notes_wait_take(&g_nw_fake, NW_CHILD, 0, &n, &d) == 0;
    nw_reset(NW_CHILD, NW_CHILD, true, -1);
    struct nw_run r;
    bool started = nw_start(&r, p);
    bool blocked = started && took && nw_until_blocked(&r);
    if (blocked) notes_wait_untake(&g_nw_fake, d, &n);
    bool done = blocked && nw_until_done();
    u32 left = nw_queued(p);
    g_nw_fake.proc = NULL;
    nw_finish(&r);

    TEST_ASSERT(started && blocked, "the second taker waits: the first has the note");
    TEST_ASSERT(done, "given back, it wakes the second");
    TEST_EXPECT_EQ(g_nw_rc, 0ll, "which takes it");
    TEST_EXPECT_EQ(g_nw_note.arg, 42u, "the same note");
    TEST_EXPECT_EQ(left, 0u, "once");
}

// A post that finds the queue near full writes over the note of its name, and wakes the
// list all the same. The wait is a handler's own, whose thread no other wake may choose:
// it looked while nobody caught the note, and a handler has come since.
void test_notewait_a_coalesced_note_ends_a_wait(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *p = nw_proc(true);
    TEST_ASSERT(p != NULL, "proc_alloc");
    TEST_EXPECT_EQ(sys_note_dispose_for_proc(p, NOTE_NAME_USR2, NOTE_DISP_CAUGHT, 0), 0ll, "row");
    u32 filled = 0;
    while (filled < NOTE_COALESCE_THRESHOLD &&
           notes_post(p, NOTE_NAME_CHILD_EXIT, filled, NULL, true) == 0) filled++;
    nw_reset(NW_CHILD | NW_USR2, NW_USR2, false, -1);
    g_nw_in_handler = true;
    struct nw_run r;
    bool started = nw_start(&r, p);
    bool blocked = started && nw_until_blocked(&r);
    s64  row  = -1;
    bool rode = false;
    if (blocked) {
        row = sys_note_dispose_for_proc(p, NOTE_NAME_CHILD_EXIT, NOTE_DISP_CAUGHT, 0);
        for (u32 i = 0; i < 16u; i++) sched();
        rode = g_nw_done == 0 && test_thread_sleeping(p, r.tid);
        (void)notes_post(p, NOTE_NAME_CHILD_EXIT, 99u, NULL, true);
    }
    bool done = blocked && nw_until_done();
    u32 left = nw_queued(p);
    nw_finish(&r);

    TEST_EXPECT_EQ(filled, NOTE_COALESCE_THRESHOLD, "the queue is near full");
    TEST_ASSERT(started && blocked, "the wait stands over notes nobody catches");
    TEST_EXPECT_EQ(row, 0ll, "a peer's handler");
    TEST_ASSERT(rode, "an old note does not end it");
    TEST_ASSERT(done, "the next one does");
    TEST_EXPECT_EQ(g_nw_rc, NW_EINTR, "EINTR");
    TEST_EXPECT_EQ(left, NOTE_COALESCE_THRESHOLD, "and took no slot of its own");
}

void test_notewait_take_times_out(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *p = nw_proc(true);
    TEST_ASSERT(p != NULL, "proc_alloc");
    nw_reset(NW_USR1, NW_USR1, true, 5ll * 1000ll * 1000ll);
    struct nw_run r;
    bool started = nw_start(&r, p);
    bool done = started && nw_until_done();
    nw_finish(&r);
    TEST_ASSERT(started && done, "the deadline ends the wait");
    TEST_EXPECT_EQ(g_nw_rc, -(s64)T_E_AGAIN, "sigtimedwait's EAGAIN");
    TEST_EXPECT_EQ((u32)g_nw_flags_during, 0u, "a timed wait is not re-issued: it would start again");
}

// A caught note the word does not name: the handler is owed, so the wait ends. A frame
// that will not build keeps the EINTR.
void test_notewait_take_unwinds_for_another_note(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *p = nw_proc(true);
    TEST_ASSERT(p != NULL, "proc_alloc");
    TEST_EXPECT_EQ(sys_note_dispose_for_proc(p, NOTE_NAME_USR2, NOTE_DISP_CAUGHT, 0), 0ll, "row");
    nw_reset(NW_USR1, NW_USR1, true, -1);
    struct nw_run r;
    bool started = nw_start(&r, p);
    bool blocked = started && nw_until_blocked(&r);
    if (blocked) {
        (void)notes_post(p, NOTE_NAME_USR2, 0u, NULL, true);
        proc_caught_note_wake(p);
    }
    bool done = blocked && nw_until_done();
    nw_finish(&r);
    TEST_ASSERT(started && blocked && done, "the wait stood and the note ended it");
    TEST_EXPECT_EQ(g_nw_rc, NW_EINTR, "EINTR");
    TEST_ASSERT(g_nw_unwound, "it unwound");
    TEST_EXPECT_EQ((u64)g_nw_elr, 0x8000ull, "the handler is still owed");
}

// A caught note the word does name, left unmasked: taken, not interrupted, as Linux dequeues
// before it reports EINTR. The post's own list wake ends this wait, so the top look takes it.
// The look after an unwind needs another CPU between a post's enqueue and its wake.
void test_notewait_take_before_unwinding(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *p = nw_proc(true);
    TEST_ASSERT(p != NULL, "proc_alloc");
    TEST_EXPECT_EQ(sys_note_dispose_for_proc(p, NOTE_NAME_USR1, NOTE_DISP_CAUGHT, 0), 0ll, "row");
    nw_reset(0, NW_USR1, true, -1);
    struct nw_run r;
    bool started = nw_start(&r, p);
    bool blocked = started && nw_until_blocked(&r);
    if (blocked) {
        (void)notes_post(p, NOTE_NAME_USR1, 0u, NULL, true);
        proc_caught_note_wake(p);
    }
    bool done = blocked && nw_until_done();
    u32 left = nw_queued(p);
    nw_finish(&r);
    TEST_ASSERT(started && blocked && done, "the wait stood and the note ended it");
    TEST_EXPECT_EQ(g_nw_rc, 0ll, "taken, not interrupted");
    TEST_EXPECT_EQ(left, 0u, "and consumed");
}

// -----------------------------------------------------------------------------
// The one way into a handler's mask and the one way out.
// -----------------------------------------------------------------------------

void test_notewait_handler_mask_enter_and_restore(void) {
    struct Proc *p = nw_proc(true);
    TEST_ASSERT(p != NULL, "proc_alloc");
    nw_fake_on(p);
    struct exception_context ctx;

    // Plain delivery: what goes back is what the interrupted code ran under.
    g_nw_fake.note_mask = NW_USR1;
    u64 i1 = notes_interrupted_mask_for_test(&g_nw_fake);
    notes_handler_mask_enter_for_test(&g_nw_fake, NW_USR1 | NW_USR2);
    u64 s1 = g_nw_fake.note_saved_mask, m1 = g_nw_fake.note_mask;
    g_nw_fake.in_handler = true;
    int r1 = notes_noted_restore(&ctx, &g_nw_fake);
    u64 a1 = g_nw_fake.note_mask;

    // A handler's own change does not outlive it.
    notes_handler_mask_enter_for_test(&g_nw_fake, NW_USR1);
    g_nw_fake.in_handler = true;
    g_nw_fake.note_mask  = NW_CHILD;
    (void)notes_noted_restore(&ctx, &g_nw_fake);
    u64 a2 = g_nw_fake.note_mask;

    // Out of a wait: the handler builds on the wait's mask, a frame reports the thread's,
    // and the thread's goes back. The re-issue mark stays for the tail.
    g_nw_fake.note_saved_mask = NW_CHILD;
    g_nw_fake.note_mask       = NW_USR2;
    g_nw_fake.note_wait_flags = NOTE_WF_MASK_HELD | NOTE_WF_NOHAND;
    u64 i3 = notes_interrupted_mask_for_test(&g_nw_fake);
    notes_handler_mask_enter_for_test(&g_nw_fake, NW_USR2 | NW_USR1);
    u64 s3 = g_nw_fake.note_saved_mask, m3 = g_nw_fake.note_mask;
    u8  f3 = g_nw_fake.note_wait_flags;
    g_nw_fake.in_handler = true;
    (void)notes_noted_restore(&ctx, &g_nw_fake);
    u64 a3 = g_nw_fake.note_mask;

    g_nw_fake.proc = NULL;
    nw_free(p);

    TEST_EXPECT_EQ(i1, NW_USR1, "no wait: the interrupted mask is the thread's");
    TEST_EXPECT_EQ(s1, NW_USR1, "saved");
    TEST_EXPECT_EQ(m1, NW_USR1 | NW_USR2, "the handler runs under its own");
    TEST_EXPECT_EQ(r1, 0, "restored");
    TEST_EXPECT_EQ(a1, NW_USR1, "and it goes back");
    TEST_EXPECT_EQ(a2, NW_USR1, "whatever the handler did");
    TEST_EXPECT_EQ(i3, NW_CHILD, "in a wait: a frame reports the thread's mask");
    TEST_EXPECT_EQ(s3, NW_CHILD, "the save keeps it");
    TEST_EXPECT_EQ(m3, NW_USR2 | NW_USR1, "the handler builds on the wait's");
    TEST_EXPECT_EQ((u32)f3, NOTE_WF_NOHAND, "the handler holds the mask now, the re-issue mark stays");
    TEST_EXPECT_EQ(a3, NW_CHILD, "and its return ends the wait's mask too");
}

// -----------------------------------------------------------------------------
// The row and the call's edges.
// -----------------------------------------------------------------------------

void test_notewait_dispose_row_carries_mask(void) {
    struct Proc *p = nw_proc(true);
    TEST_ASSERT(p != NULL, "proc_alloc");
    u64 mask = NW_USR2 | NW_CHILD;
    s64 r0 = sys_note_dispose_for_proc(p, NOTE_NAME_USR1, NOTE_DISP_CAUGHT,
                                       NOTE_DISP_RESTART | NOTE_DISP_RESETHAND |
                                       NOTE_DISP_NODEFER | NOTE_DISP_MASK(mask));
    struct viv_ksigaction act;
    for (u32 i = 0; i < sizeof(act); i++) ((u8 *)&act)[i] = 0;
    bool read = viv_sigtab_note_handler(p->sigtab, VIV_SIGNOTE_USR1, &act);

    s64 r_bit  = sys_note_dispose_for_proc(p, NOTE_NAME_USR2, NOTE_DISP_CAUGHT, 8u);
    s64 r_gap  = sys_note_dispose_for_proc(p, NOTE_NAME_USR2, NOTE_DISP_CAUGHT, 1u << 15);
    s64 r_mask = sys_note_dispose_for_proc(p, NOTE_NAME_USR2, NOTE_DISP_CAUGHT,
                                           NOTE_DISP_MASK(NOTE_MASK_SUPPORTED + 1ull));
    s64 r_ign  = sys_note_dispose_for_proc(p, NOTE_NAME_USR2, NOTE_DISP_IGNORE, NOTE_DISP_MASK(mask));
    s64 r_good = sys_note_dispose_for_proc(p, NOTE_NAME_USR2, NOTE_DISP_CAUGHT,
                                           NOTE_DISP_MASK(NOTE_MASK_SUPPORTED));

    nw_free(p);
    TEST_EXPECT_EQ(r0, 0ll, "the row takes all of it");
    TEST_ASSERT(read, "and it reads as caught");
    TEST_EXPECT_EQ(act.flags & (u64)VIV_SA_RESTART, (u64)VIV_SA_RESTART, "restart");
    TEST_EXPECT_EQ(act.flags & (u64)VIV_SA_RESETHAND, (u64)VIV_SA_RESETHAND, "resethand");
    TEST_EXPECT_EQ(act.flags & (u64)VIV_SA_NODEFER, (u64)VIV_SA_NODEFER, "nodefer");
    TEST_EXPECT_EQ(act.mask, mask, "the mask, in note bits");
    TEST_EXPECT_EQ(r_bit, -(s64)T_E_INVAL, "a flag this does not name");
    TEST_EXPECT_EQ(r_gap, -(s64)T_E_INVAL, "the gap below the mask");
    TEST_EXPECT_EQ(r_mask, -(s64)T_E_INVAL, "a mask bit no note has");
    TEST_EXPECT_EQ(r_ign, -(s64)T_E_INVAL, "a mask on a row that is not caught");
    TEST_EXPECT_EQ(r_good, 0ll, "every family at once is a mask");
}

// A poll that answers without a note: the mask is back before the tail, so a note only the
// call's mask let in runs no handler and stays queued. The answer here is handed in, so this
// is the restore and not the order: that a ready fd answers first is poll.c's, and only
// the guest legs run it (pouch-hello-signals ppoll-ready, viv-pheno-probe L360).
void test_notewait_poll_ready_keeps_the_note(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *p = nw_proc(true);
    TEST_ASSERT(p != NULL, "proc_alloc");
    TEST_EXPECT_EQ(sys_note_dispose_for_proc(p, NOTE_NAME_USR1, NOTE_DISP_CAUGHT, 0), 0ll, "row");
    TEST_EXPECT_EQ(notes_post(p, NOTE_NAME_USR1, 0u, NULL, true), 0, "posted under the mask");
    nw_reset(NW_USR1 | NW_USR2, 0, false, -1);
    g_nw_poll_ms = -1; g_nw_poll_answers = true; g_nw_poll_result = 1;
    struct nw_run r;
    bool started = nw_start(&r, p);
    bool done = started && nw_until_done();
    u32 left = nw_queued(p);
    nw_finish(&r);

    TEST_ASSERT(started && done, "the call ran");
    TEST_EXPECT_EQ((s64)g_nw_begun, 0ll, "a caught note does not stop the poll");
    TEST_EXPECT_EQ(g_nw_rc, 1ll, "the ready count stands");
    TEST_EXPECT_EQ((u64)g_nw_mask_during, NW_USR1 | NW_USR2, "the thread's mask is back at once");
    TEST_EXPECT_EQ((u32)g_nw_flags_during, 0u, "and the marks are gone");
    TEST_EXPECT_EQ((u64)g_nw_elr, 0x8000ull, "no re-issue");
    TEST_EXPECT_EQ((s64)g_nw_x0, 1ll, "x0 stands");
    TEST_EXPECT_EQ(left, 1u, "the note waits under the thread's own mask");
}

// The same at the deadline: 0 is no note's doing either.
void test_notewait_poll_deadline_restores(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *p = nw_proc(true);
    TEST_ASSERT(p != NULL, "proc_alloc");
    nw_reset(NW_USR2, NW_USR1, false, -1);
    g_nw_poll_ms = 1;
    struct nw_run r;
    bool started = nw_start(&r, p);
    bool done = started && nw_until_done();
    nw_finish(&r);

    TEST_ASSERT(started && done, "the sleep ended by itself");
    TEST_EXPECT_EQ(g_nw_rc, 0ll, "0 at the deadline");
    TEST_EXPECT_EQ((u64)g_nw_mask_during, NW_USR2, "the thread's mask is back at once");
    TEST_EXPECT_EQ((u64)g_nw_mask_after, NW_USR2, "and after the tail");
}

// A caught note the call's mask admits ends the wait, and the mask stays the call's until
// the tail. No frame builds here, so the note stays queued and the EINTR stands: the
// handler's half is the guest legs'.
void test_notewait_poll_note_ends_the_wait(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *p = nw_proc(true);
    TEST_ASSERT(p != NULL, "proc_alloc");
    TEST_EXPECT_EQ(sys_note_dispose_for_proc(p, NOTE_NAME_USR1, NOTE_DISP_CAUGHT, 0), 0ll, "row");
    nw_reset(NW_USR1 | NW_USR2, NW_USR2, false, -1);
    g_nw_poll_ms = -1;
    struct nw_run r;
    bool started = nw_start(&r, p);
    bool blocked = started && nw_until_blocked(&r);
    bool posted  = false;
    if (blocked) {
        posted = notes_post(p, NOTE_NAME_USR1, 0u, NULL, true) == 0;
        proc_caught_note_wake(p);
    }
    bool done = blocked && nw_until_done();
    u32 left = nw_queued(p);
    nw_finish(&r);

    TEST_ASSERT(started && blocked, "the wait stands before any note");
    TEST_ASSERT(posted && done, "a note the call's mask admits ends it");
    TEST_EXPECT_EQ(g_nw_rc, NW_EINTR, "EINTR");
    TEST_EXPECT_EQ((u64)g_nw_mask_during, NW_USR2, "still the call's mask");
    TEST_EXPECT_EQ((u32)g_nw_flags_during, NOTE_WF_MASK_HELD | NOTE_WF_NOHAND, "held for the tail");
    TEST_EXPECT_EQ((u64)g_nw_mask_after, NW_USR1 | NW_USR2, "the tail put the thread's mask back");
    TEST_EXPECT_EQ((u32)g_nw_flags_after, 0u, "and ended the marks");
    TEST_EXPECT_EQ(left, 1u, "the note waits under the thread's own mask");
}

// A note a mask held that no handler takes arms nothing a poll reads. Only the tail acts on
// it, so the call goes there before waiting, and comes back with the note gone, with no
// time lost, so even a timed call re-issues. The window is the call's own.
void test_notewait_poll_tail_note_goes_to_the_tail(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *p = nw_proc(false);
    TEST_ASSERT(p != NULL, "proc_alloc");
    TEST_EXPECT_EQ(sys_note_dispose_for_proc(p, NOTE_NAME_CHILD_EXIT, NOTE_DISP_DEFAULT, 0), 0ll,
                   "a table governs");
    TEST_EXPECT_EQ(notes_post(p, NOTE_NAME_CHILD_EXIT, 0u, NULL, true), 0, "posted under the mask");
    nw_reset(NW_CHILD, 0, false, -1);
    g_nw_poll_ms = 1000;
    struct nw_run r;
    bool started = nw_start(&r, p);
    bool done = started && nw_until_done();
    u32 left = nw_queued(p);
    nw_finish(&r);

    TEST_ASSERT(started && done, "the call did not wait on a note only the tail can take");
    TEST_EXPECT_EQ((s64)g_nw_begun, NW_EINTR, "it went to the tail");
    TEST_EXPECT_EQ((u64)g_nw_elr, 0x7ffcull, "the tail took it and the call goes again");
    TEST_EXPECT_EQ((u64)g_nw_x0, 0x77ull, "with its first argument");
    TEST_EXPECT_EQ(left, 0u, "the note is gone");
    TEST_EXPECT_EQ((u64)g_nw_mask_after, NW_CHILD, "the thread's mask is back");
}

// A suspend that crossed the start of the wait: the mask lets the class in after the fan has
// read it, and the thread sleeps by then. The stop reaches the sleeper, and the wait goes
// on when the job does. The sleep is real; the window hook opens the mask.
static struct Thread *g_nw_opens;
static void nw_open_window(struct Proc *q, bool posted) {
    (void)q;
    if (posted) __atomic_store_n(&g_nw_opens->note_mask, 0, __ATOMIC_RELAXED);
}

static bool nw_view_until(struct nw_run *r, bool stopped) {
    struct test_limit dl = test_limit(TEST_YIELD_BUDGET_NS);
    while (test_limit_left(&dl) && !g_nw_done) {
        struct test_thread_view v = test_thread_view(r->p, r->tid);
        if (v.present && v.state == THREAD_SLEEPING && v.on_debug_rendez == stopped &&
            (stopped || v.blocked_on))
            return true;
        sched();
    }
    return false;
}

// A sleeper that a stop reaches: what is seen of it from the key to the wait's end.
struct nw_sleeper {
    bool blocked, rode, parked, resumed, done;
    int  visits, before, stop;
    u32  queued, left;
    s64  rc;
};

// A note that the Proc's own table calls caught ends any wait here.
static bool nw_end_the_wait(struct Proc *p) {
    notes_set_handler(p, NW_HANDLER);
    if (sys_note_dispose_for_proc(p, NOTE_NAME_USR1, NOTE_DISP_CAUGHT, 0) == 0 &&
        notes_post(p, NOTE_NAME_USR1, 0u, NULL, true) == 0)
        proc_caught_note_wake(p);
    return nw_until_done();
}

static struct nw_sleeper nw_crossed(struct Proc *leader, bool suspend) {
    struct nw_sleeper s = { 0 };
    struct Proc *p = nw_proc(suspend);
    if (!p) return s;
    nw_anchor(leader, p);
    // A suspend needs a table, or nothing could end it.
    bool set = !suspend ||
               sys_note_dispose_for_proc(p, NOTE_NAME_USR1, NOTE_DISP_CAUGHT, 0) == 0;
    nw_reset(NW_BIT(NOTE_BIT_TTY), NW_BIT(NOTE_BIT_TTY), false, -1);
    if (!suspend) g_nw_poll_ms = -1;
    g_nw_stop_at_the_tail = true;
    struct nw_run r;
    bool started = set && nw_start(&r, p);
    s.blocked = started && nw_until_blocked(&r);
    if (s.blocked) {
        g_nw_opens = r.t;
        proc_test_set_job_stop_window(nw_open_window);
        s.visits = proc_job_stop_pgrp(p->pgid);
        proc_test_set_job_stop_window(NULL);
        s.stop    = (int)p->job_stop_req;
        s.left    = nw_queued(p);
        s.parked  = nw_view_until(&r, true);
        (void)proc_job_cont_pgrp(p->pgid);
        s.resumed = nw_view_until(&r, false);
        s.done    = nw_end_the_wait(p);
    }
    s.rc = g_nw_rc;
    proc_test_unlink(p);
    if (started) nw_finish(&r); else nw_free(p);
    return s;
}

void test_notewait_poll_a_stop_that_crossed_the_mask(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *leader = nw_leader();
    TEST_ASSERT(leader != NULL, "proc_alloc");
    struct nw_sleeper legs[2] = { nw_crossed(leader, false), nw_crossed(leader, true) };
    nw_leader_free(leader);

    for (int i = 0; i < 2; i++) {       // a poll, then a suspend
        TEST_ASSERT(legs[i].blocked, "the wait stands before the key");
        TEST_EXPECT_EQ(legs[i].visits, 1, "the fan reaches the Proc");
        TEST_EXPECT_EQ(legs[i].stop, 1, "the stop is applied");
        TEST_EXPECT_EQ(legs[i].left, 0u, "and no note stays");
        TEST_ASSERT(legs[i].parked, "the sleeper is parked for the stop");
        TEST_ASSERT(legs[i].resumed, "and waits on when the job goes on");
        TEST_ASSERT(legs[i].done, "a caught note ends the wait");
        TEST_EXPECT_EQ(legs[i].rc, NW_EINTR, "with EINTR");
    }
}

// The same, with no race: the note is a handler's when it is posted, and the wait rides it
// out. The handler goes, the stop is the default now, and the sleeper lets it in.
static struct nw_sleeper nw_let_out(struct Proc *leader, u64 mask) {
    struct nw_sleeper s = { 0 };
    struct Proc *p = nw_proc(true);
    if (!p) return s;
    nw_anchor(leader, p);
    nw_reset(mask, mask, false, -1);
    g_nw_poll_ms = -1; g_nw_stop_at_the_tail = true;
    struct nw_run r;
    bool started = nw_start(&r, p);
    s.blocked = started && nw_until_blocked(&r);
    if (s.blocked) {
        s.visits  = proc_job_stop_pgrp(p->pgid);
        s.before  = (int)p->job_stop_req;
        s.queued  = nw_queued(p);
        s.rode    = nw_view_until(&r, false);
        notes_set_handler(p, 0);
        s.stop    = (int)p->job_stop_req;
        s.left    = nw_queued(p);
        s.parked  = s.stop != 0 && nw_view_until(&r, true);
        (void)proc_job_cont_pgrp(p->pgid);
        s.resumed = nw_view_until(&r, false);
        s.done    = nw_end_the_wait(p);
    }
    s.rc = g_nw_rc;
    proc_test_unlink(p);
    if (started) nw_finish(&r); else nw_free(p);
    return s;
}

void test_notewait_a_stop_let_out_reaches_a_sleeper(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *leader = nw_leader();
    TEST_ASSERT(leader != NULL, "proc_alloc");
    struct nw_sleeper open = nw_let_out(leader, 0);
    struct nw_sleeper held = nw_let_out(leader, NW_BIT(NOTE_BIT_TTY));
    nw_leader_free(leader);

    TEST_ASSERT(open.blocked && held.blocked, "both waits stand before the key");
    TEST_ASSERT(open.visits == 1 && open.before == 0 && open.queued == 1u,
                "a handler's: queued for it, and no stop");
    TEST_ASSERT(open.rode, "and a wait with no table rides it out");
    TEST_EXPECT_EQ(open.stop, 1, "the handler goes: the stop is applied");
    TEST_EXPECT_EQ(open.left, 0u, "and the note is gone");
    TEST_ASSERT(open.parked, "the sleeper is parked for the stop");
    TEST_ASSERT(open.resumed && open.done, "it waits on when the job does, and ends");
    TEST_ASSERT(held.rode && held.stop == 0 && held.left == 1u,
                "control: a sleeper that holds it is left alone, and the note waits");
    TEST_ASSERT(held.done, "control: and that wait ends");
}

// A timed poll that a caught note unwound, and a peer took the note: the call answers EINTR,
// and the thread's own mask is back. What that mask lets in and the poll's held is acted on
// before the thread runs on. `held` is that note, queued behind the poll's mask. NULL is a
// full queue and an aimed note (nw_flood).
struct nw_own_leg { bool blocked, parked, done, handled; int stop; u32 left; s64 rc; u64 elr, x0, mask; };

static struct nw_own_leg nw_own_mask(struct Proc *leader, s32 poll_ms, const char *held) {
    struct nw_own_leg l = { 0 };
    struct Proc *p = nw_proc(true);
    if (!p) return l;
    nw_anchor(leader, p);
    nw_reset(0, NW_BIT(NOTE_BIT_TTY) | NW_USR2, false, -1);
    bool set = nw_stack_on(p) &&
               sys_note_dispose_for_proc(p, NOTE_NAME_USR1, NOTE_DISP_CAUGHT, 0) == 0 &&
               sys_note_dispose_for_proc(p, NOTE_NAME_USR2, NOTE_DISP_CAUGHT, 0) == 0;
    g_nw_poll_ms = poll_ms;
    g_nw_discard_first = true;
    g_nw_flood = held == NULL;
    struct nw_run r;
    bool started = set && nw_start(&r, p);
    l.blocked = started && nw_until_blocked(&r);
    if (l.blocked) {
        if (held) (void)notes_post(p, held, 0u, NULL, true);
        (void)notes_post(p, NOTE_NAME_USR1, 0u, NULL, true);
        proc_caught_note_wake(p);
        l.parked = nw_view_until(&r, true);
        l.stop   = (int)p->job_stop_req;
        l.left   = nw_queued(p);
        (void)proc_job_cont_pgrp(p->pgid);
        l.done   = nw_until_done();
    }
    l.rc = g_nw_rc; l.elr = g_nw_elr; l.x0 = g_nw_x0; l.mask = g_nw_mask_after;
    l.handled = g_nw_handled;
    proc_test_unlink(p);
    if (started) nw_finish(&r); else nw_free(p);
    return l;
}

void test_notewait_the_own_mask_is_looked_with_too(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *leader = nw_leader();
    TEST_ASSERT(leader != NULL, "proc_alloc");
    struct nw_own_leg stops   = nw_own_mask(leader, 1000, NOTE_NAME_TTY_SUSP);
    struct nw_own_leg handler = nw_own_mask(leader, 1000, NOTE_NAME_USR2);
    struct nw_own_leg again   = nw_own_mask(leader, -1, NOTE_NAME_TTY_SUSP);
    nw_leader_free(leader);

    TEST_ASSERT(stops.blocked && handler.blocked && again.blocked, "three waits stood");
    TEST_ASSERT(stops.done && handler.done && again.done, "and ended");
    TEST_ASSERT(stops.parked && stops.stop == 1 && stops.left == 0u,
                "a stop that only the thread's own mask lets in is applied at that tail");
    TEST_ASSERT(stops.rc == NW_EINTR && stops.elr == 0x8000ull, "and the call answers EINTR");
    TEST_EXPECT_EQ(stops.mask, 0ull, "under the thread's own mask");
    TEST_ASSERT(handler.handled && handler.elr == NW_HANDLER && handler.left == 0u,
                "a caught note that only the own mask lets in runs its handler there");
    TEST_ASSERT(!stops.handled && !handler.parked && handler.stop == 0, "and stops nothing");
    TEST_ASSERT(!again.parked && again.stop == 0 && again.left == 1u,
                "a call that goes again goes back under its mask, and the stop waits");
    TEST_ASSERT(again.elr == 0x7ffcull && again.x0 == 0x77ull, "with its first argument");
}

// The look with the wait's mask drops all but one of a full queue's notes. The look with the
// thread's own mask takes the stop, and still runs the handler that this mask lets in.
void test_notewait_each_look_has_its_own_budget(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *leader = nw_leader();
    TEST_ASSERT(leader != NULL, "proc_alloc");
    struct nw_own_leg l = nw_own_mask(leader, 1000, NULL);
    u32 flooded = g_nw_flooded;
    nw_leader_free(leader);

    TEST_ASSERT(l.blocked && l.done, "the wait stood, and ended");
    TEST_EXPECT_EQ(flooded, NOTE_QUEUE_DEPTH, "the queue is full before the tail");
    TEST_ASSERT(l.parked && l.stop == 1 && l.left == 0u,
                "the first look drops what nobody wants, and the second applies the stop");
    TEST_ASSERT(l.handled && l.elr == NW_HANDLER,
                "and the caught note behind the stop runs its handler at the same return");
}

// A call that a caught note ended, at the tail that enters the note's handler: its row says
// that the call is issued again when the handler is back. One that NINTR had promised not to
// wait (vote 233) is over instead, and its EINTR is what the handler goes back with: issued
// again it would wait, and nothing is left that ends it.
struct nw_call_leg { bool ran, handled; u64 pc, x0; };

static struct nw_call_leg nw_call(bool linux_pheno, u8 promised) {
    struct nw_call_leg l = { 0 };
    struct Proc *p = nw_proc(true);
    if (!p) return l;
    nw_reset(0, 0, false, -1);
    g_nw_call  = true;
    g_nw_break = promised;
    bool set = nw_stack_on(p) &&
               sys_note_dispose_for_proc(p, NOTE_NAME_USR1, NOTE_DISP_CAUGHT,
                                         NOTE_DISP_RESTART) == 0;
    if (set && linux_pheno) {           // the same row, as rt_sigaction has it
        struct viv_ksigaction act = {
            .handler = NW_HANDLER, .restorer = NW_HANDLER, .mask = 0, .flags = VIV_SA_RESTART
        };
        p->phenotype = PHENO_LINUX;
        set = viv_sigtab_set(p->sigtab, VIV_SIGNOTE_USR1, &act);
    }
    set = set && notes_post(p, NOTE_NAME_USR1, 0u, NULL, true) == 0;
    struct nw_run r;
    bool started = set && nw_start(&r, p);
    l.ran     = started && nw_until_done();
    l.handled = g_nw_handled && g_nw_rc == NW_EINTR && g_nw_unwound;
    l.pc      = g_nw_back_pc;
    l.x0      = g_nw_back_x0;
    if (started) nw_finish(&r); else nw_free(p);
    return l;
}

void test_notewait_a_promised_call_is_not_reissued(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct nw_call_leg again = nw_call(false, 0u);
    struct nw_call_leg over  = nw_call(false, NOTE_BREAK_NOW);
    struct nw_call_leg lagain = nw_call(true, 0u);
    struct nw_call_leg lover  = nw_call(true, NOTE_BREAK_NOW);

    TEST_ASSERT(again.ran && over.ran && lagain.ran && lover.ran, "four threads ran");
    TEST_ASSERT(again.handled && over.handled && lagain.handled && lover.handled,
                "each call unwound, and each tail entered the handler");
    TEST_ASSERT(again.pc == 0x7ffcull && again.x0 == 0x77ull,
                "control: a row that restarts goes back to the svc");
    TEST_ASSERT(over.pc == 0x8000ull && over.x0 == (u64)NW_EINTR,
                "a call that was promised not to wait goes back with its EINTR");
    TEST_ASSERT(lagain.pc == 0x7ffcull && lagain.x0 == 0x77ull, "control: so with a Linux frame");
    TEST_ASSERT(lover.pc == 0x8000ull && lover.x0 == (u64)NW_EINTR, "and so does the promise");
}

// A row that goes back to the default as its handler is entered (SA_RESETHAND), and a second
// stop queued behind the first. With NODEFER the handler's own mask lets that one in: the
// thread stops before the handler's first instruction. Without, the mask holds it.
static struct nw_own_leg nw_reset_row(struct Proc *leader, u64 flags, bool linux_pheno) {
    struct nw_own_leg l = { 0 };
    struct Proc *p = nw_proc(true);
    if (!p) return l;
    nw_anchor(leader, p);
    nw_reset(NW_BIT(NOTE_BIT_TTY), 0, false, -1);
    bool set = nw_stack_on(p) &&
               sys_note_dispose_for_proc(p, NOTE_NAME_TTY_SUSP, NOTE_DISP_CAUGHT,
                                         NOTE_DISP_RESETHAND | flags) == 0;
    if (set && linux_pheno) {           // the same row, as rt_sigaction has it
        struct viv_ksigaction act = {
            .handler = NW_HANDLER, .restorer = NW_HANDLER, .mask = 0,
            .flags = VIV_SA_RESETHAND | (flags ? VIV_SA_NODEFER : 0)
        };
        p->phenotype = PHENO_LINUX;
        set = viv_sigtab_set(p->sigtab, VIV_SIGNOTE_TTY_SUSP, &act);
    }
    set = set && notes_post(p, NOTE_NAME_TTY_SUSP, 0u, NULL, true) == 0 &&
               notes_post(p, NOTE_NAME_TTY_SUSP, 0u, NULL, true) == 0;
    struct nw_run r;
    bool started = set && nw_start(&r, p);
    l.blocked = started;
    if (started) {
        l.parked = nw_view_until(&r, true);
        l.stop   = (int)p->job_stop_req;
        l.left   = nw_queued(p);
        (void)proc_job_cont_pgrp(p->pgid);
        l.done   = nw_until_done();
    }
    l.elr = g_nw_elr;
    l.handled = g_nw_handled;
    proc_test_unlink(p);
    if (started) nw_finish(&r); else nw_free(p);
    return l;
}

void test_notewait_a_stop_let_out_by_its_own_handler(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *leader = nw_leader();
    TEST_ASSERT(leader != NULL, "proc_alloc");
    struct nw_own_leg open[2] = { nw_reset_row(leader, NOTE_DISP_NODEFER, false),
                                  nw_reset_row(leader, NOTE_DISP_NODEFER, true) };
    struct nw_own_leg held = nw_reset_row(leader, 0, false);
    nw_leader_free(leader);

    TEST_ASSERT(open[0].blocked && open[1].blocked && held.blocked, "three threads ran");
    TEST_ASSERT(open[0].parked && open[0].stop == 1 && open[0].left == 0u,
                "native: the second stop is applied at the first one's delivery");
    TEST_ASSERT(open[0].done && open[0].handled && open[0].elr == NW_HANDLER,
                "native: and the handler runs when the job goes on");
    TEST_ASSERT(open[1].parked && open[1].stop == 1 && open[1].left == 0u,
                "phenotype: the second stop is applied at the first one's delivery");
    TEST_ASSERT(open[1].done && open[1].handled && open[1].elr == NW_HANDLER,
                "phenotype: and the handler runs when the job goes on");
    TEST_ASSERT(!held.parked && held.stop == 0 && held.left == 1u,
                "control: the handler's mask holds it, and it waits");
    TEST_ASSERT(held.done && held.handled && held.elr == NW_HANDLER, "control: the handler runs");
}

// A fatal note the call's mask lets in, posted while the poll sleeps. The poll core answers
// the death wake with 0, and the mask must stay: the tail ends the Proc under it. Restored,
// the note would wait behind the caller's mask and an untimed poll would read a timeout.
// The harness stops short of the tail, which would end this test's thread.
void test_notewait_poll_death_wake_keeps_the_mask(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *p = nw_proc(false);
    TEST_ASSERT(p != NULL, "proc_alloc");
    TEST_EXPECT_EQ(sys_note_dispose_for_proc(p, NOTE_NAME_TERM, NOTE_DISP_DEFAULT, 0), 0ll,
                   "a table governs");
    nw_reset(NW_TERM, 0, false, -1);
    g_nw_poll_ms = -1;
    g_nw_stop_at_the_tail = true;
    struct nw_run r;
    bool started = nw_start(&r, p);
    bool blocked = started && nw_until_blocked(&r);
    bool posted  = false;
    if (blocked) {
        posted = notes_post(p, NOTE_NAME_TERM, 0u, NULL, true) == 0;
        proc_interrupt_terminate_wake(p);
    }
    bool done = blocked && nw_until_done();
    u32 left = nw_queued(p);
    nw_finish(&r);

    TEST_ASSERT(started && blocked, "the wait stands before any note");
    TEST_ASSERT(posted && done, "the death wake ends it");
    TEST_EXPECT_EQ(g_nw_rc, 0ll, "the poll core's answer to a death wake");
    TEST_EXPECT_EQ((u64)g_nw_mask_during, 0ull, "still the call's mask");
    TEST_EXPECT_EQ((u32)g_nw_flags_during, NOTE_WF_MASK_HELD | NOTE_WF_NOHAND, "held for the tail");
    TEST_EXPECT_EQ(left, 1u, "and the note is the tail's");
}

// Each answer, one variable from the others, with a fatal note the call's mask admits.
void test_notewait_mask_end_reads_the_answer(void) {
    struct Proc *p = nw_proc(false);
    TEST_ASSERT(p != NULL, "proc_alloc");
    TEST_EXPECT_EQ(sys_note_dispose_for_proc(p, NOTE_NAME_TERM, NOTE_DISP_DEFAULT, 0), 0ll,
                   "a table governs");
    nw_fake_on(p);

    #define NW_HOLD() do { g_nw_fake.note_saved_mask = NW_TERM; g_nw_fake.note_mask = 0; \
                           g_nw_fake.note_wait_flags = NOTE_WF_MASK_HELD; } while (0)
    NW_HOLD();
    notes_wait_mask_end(&g_nw_fake, 0);
    u64 quiet_zero = g_nw_fake.note_mask;
    TEST_EXPECT_EQ(notes_post(p, NOTE_NAME_TERM, 0u, NULL, true), 0, "term");
    NW_HOLD();
    notes_wait_mask_end(&g_nw_fake, 0);
    u64 dying_zero = g_nw_fake.note_mask;
    NW_HOLD();
    notes_wait_mask_end(&g_nw_fake, 1);
    u64 dying_ready = g_nw_fake.note_mask;
    NW_HOLD();
    notes_wait_mask_end(&g_nw_fake, -(s64)T_E_FAULT);
    u64 dying_fault = g_nw_fake.note_mask;
    NW_HOLD();
    notes_wait_mask_end(&g_nw_fake, -(s64)T_E_INTR);
    u64 dying_eintr = g_nw_fake.note_mask;
    #undef NW_HOLD
    g_nw_fake.note_wait_flags = 0;
    g_nw_fake.proc = NULL;
    nw_free(p);

    TEST_EXPECT_EQ(quiet_zero, NW_TERM, "control: a deadline with nothing fatal restores");
    TEST_EXPECT_EQ(dying_zero, 0ull, "a death wake's 0 keeps the call's mask");
    TEST_EXPECT_EQ(dying_ready, NW_TERM, "a ready count restores: the fds win");
    TEST_EXPECT_EQ(dying_fault, NW_TERM, "so does a write-back's fault");
    TEST_EXPECT_EQ(dying_eintr, 0ull, "EINTR keeps it");
}

// With no table the tail leaves a note whose default ignores queued, so going to the tail
// for it would re-issue the call for ever. The call waits, under its mask, and answers.
void test_notewait_poll_no_table_has_no_tail_note(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *p = nw_proc(false);
    TEST_ASSERT(p != NULL, "proc_alloc");
    TEST_EXPECT_EQ(notes_post(p, NOTE_NAME_TTY_WINCH, 0u, NULL, true), 0, "posted");
    nw_reset(NW_BIT(NOTE_BIT_TTY), 0, false, -1);
    g_nw_poll_ms = 1;
    struct nw_run r;
    bool started = nw_start(&r, p);
    bool done = started && nw_until_done();
    u32 left = nw_queued(p);
    nw_finish(&r);

    TEST_ASSERT(started && done, "the sleep ended by itself");
    TEST_EXPECT_EQ((s64)g_nw_begun, 0ll, "not sent to a tail that would not take it");
    TEST_EXPECT_EQ(g_nw_rc, 0ll, "0 at the deadline");
    TEST_EXPECT_EQ((u64)g_nw_elr, 0x8000ull, "no re-issue");
    TEST_EXPECT_EQ((u64)g_nw_mask_after, NW_BIT(NOTE_BIT_TTY), "the thread's mask is back");
    TEST_EXPECT_EQ(left, 1u, "the note stays");
}

// A default stop arms nothing a wait reads. One that the call's mask lets in is the tail's if
// the call goes there, and else it is taken at the call's start and applied, since the wait
// would sleep over it: with no table, or behind a caught note, which a peer may have claimed.
struct nw_begun { s64 rc; int stop; u8 report; u32 left; bool unwound; };
#define NW_OWN (NW_BIT(NOTE_BIT_TTY) | NW_USR1 | NW_TERM)

static struct nw_begun nw_begin(struct Proc *p, u64 mask) {
    p->job_stop_req        = 0;
    p->stop_report = 0;
    nw_fake_on(p);
    g_nw_fake.note_mask = NW_OWN;
    struct nw_begun b = { .rc = notes_wait_mask_begin(&g_nw_fake, mask, false) };
    b.stop    = (int)p->job_stop_req;
    b.report  = p->stop_report;
    b.left    = nw_queued(p);
    b.unwound = g_nw_fake.note_call_unwound;
    return b;
}

void test_notewait_poll_takes_a_stop_it_would_sleep_over(void) {
    struct Proc *leader = proc_alloc();
    struct Proc *p = leader ? nw_proc(false) : NULL;
    if (!p) {
        if (leader) proc_free(leader);
        TEST_ASSERT(false, "proc_alloc");
        return;
    }
    proc_test_link(leader);
    p->sid  = (u32)leader->pid;
    p->pgid = (u32)p->pid;
    proc_test_link_child(leader, p);
    const u64 tty = NW_BIT(NOTE_BIT_TTY);
    #define NW_POST(name) (void)notes_post(p, (name), 0u, NULL, true)

    NW_POST(NOTE_NAME_TTY_WINCH);
    struct nw_begun other = nw_begin(p, 0);
    NW_POST(NOTE_NAME_TTY_SUSP);
    struct nw_begun held = nw_begin(p, tty);
    struct nw_begun let_in = nw_begin(p, 0);
    NW_POST(NOTE_NAME_TTY_SUSP); NW_POST(NOTE_NAME_TTY_SUSP);
    struct nw_begun two = nw_begin(p, 0);
    NW_POST(NOTE_NAME_TTY_TTIN);
    struct nw_begun read = nw_begin(p, 0);
    notes_set_handler(p, NW_HANDLER);
    NW_POST(NOTE_NAME_TTY_SUSP);
    struct nw_begun handled = nw_begin(p, 0);

    // From here a table governs: the note its handler takes is ahead of the stop.
    (void)notes_discard_name(p, NOTE_NAME_TTY_WINCH);
    (void)notes_discard_name(p, NOTE_NAME_TTY_SUSP);
    s64 row = sys_note_dispose_for_proc(p, NOTE_NAME_USR1, NOTE_DISP_CAUGHT, 0);
    NW_POST(NOTE_NAME_USR1); NW_POST(NOTE_NAME_TTY_SUSP);
    struct nw_begun behind = nw_begin(p, 0);
    (void)notes_discard_name(p, NOTE_NAME_USR1);
    NW_POST(NOTE_NAME_TTY_SUSP);
    struct nw_begun tails = nw_begin(p, 0);

    // The phenotype's ppoll and pselect6 come here too, with a sigtab for the table.
    (void)notes_discard_name(p, NOTE_NAME_TTY_SUSP);
    struct viv_ksigaction act = { .handler = NW_HANDLER, .flags = 0, .restorer = 0, .mask = 0 };
    p->phenotype = PHENO_LINUX;
    bool linux_row = viv_sigtab_set(p->sigtab, VIV_SIGNOTE_USR1, &act);
    NW_POST(NOTE_NAME_USR1); NW_POST(NOTE_NAME_TTY_SUSP);
    struct nw_begun linux_behind = nw_begin(p, 0);
    (void)notes_discard_name(p, NOTE_NAME_USR1);
    p->phenotype = PHENO_NATIVE;

    // A cont since the post, and a group that nobody could resume: the stop is dropped, and
    // the wait goes on.
    NW_POST(NOTE_NAME_USR1); NW_POST(NOTE_NAME_TTY_SUSP);
    __atomic_store_n(&p->susp_stop_armed, 0u, __ATOMIC_RELEASE);
    struct nw_begun conted = nw_begin(p, 0);
    NW_POST(NOTE_NAME_TTY_SUSP);
    p->sid = (u32)p->pid;
    struct nw_begun orphaned = nw_begin(p, 0);
    #undef NW_POST

    g_nw_fake.note_wait_flags = 0;
    g_nw_fake.proc = NULL;
    proc_test_unlink(p);
    nw_free(p);
    proc_test_unlink(leader);
    leader->state = PROC_STATE_ZOMBIE;
    proc_free(leader);

    TEST_ASSERT(other.rc == 0 && other.stop == 0 && other.left == 1u,
                "control: a note that no tail takes is left alone");
    TEST_ASSERT(held.rc == 0 && held.stop == 0 && held.left == 2u,
                "control: a stop that the call's mask holds waits on");
    TEST_EXPECT_EQ(let_in.stop, 1, "no table: a stop that the mask lets in is applied");
    TEST_EXPECT_EQ(let_in.left, 1u, "no table: it is gone, and the other note stays");
    TEST_ASSERT(let_in.rc == 0 && !let_in.unwound, "no table: and the call goes on to its wait");
    TEST_ASSERT(two.stop == 1 && two.left == 1u, "two stops are one, and both are gone");
    TEST_EXPECT_EQ(let_in.report, NOTE_SIG_TSTP, "a suspend is reported as one");
    TEST_ASSERT(read.rc == 0 && read.stop == 1 && read.left == 1u, "so for a read's stop");
    TEST_EXPECT_EQ(read.report, NOTE_SIG_TTIN, "which is reported as that");
    TEST_ASSERT(handled.rc == 0 && handled.stop == 0 && handled.left == 2u,
                "a handler with no table catches it: no stop");
    TEST_EXPECT_EQ(row, 0ll, "a table governs");
    TEST_EXPECT_EQ(behind.rc, 0ll, "behind a caught note: the call goes on, a ready fd first");
    TEST_EXPECT_EQ(behind.stop, 1, "behind a caught note: the stop is applied");
    TEST_EXPECT_EQ(behind.left, 1u, "behind a caught note: which stays for its handler");
    TEST_ASSERT(tails.rc == NW_EINTR && tails.unwound, "alone, with a table: the tail's");
    TEST_ASSERT(tails.stop == 0 && tails.left == 1u, "alone, with a table: left for it");
    TEST_ASSERT(linux_row && linux_behind.rc == 0 && linux_behind.stop == 1 && linux_behind.left == 1u,
                "a phenotype's: applied behind its caught note");
    TEST_ASSERT(conted.rc == 0 && conted.stop == 0 && conted.left == 1u,
                "a cont since the post: the stop is dropped");
    TEST_ASSERT(orphaned.rc == 0 && orphaned.stop == 0 && orphaned.left == 1u,
                "an orphaned group: the stop is dropped");
}

// A mask that lets in a fatal note beside the stop: the stop is left, and nothing is decided
// by that. A ready fd answers the call, and the thread's own mask holds both again. With
// none, the sleep reads the fatal note, and the Proc dies of it.
struct nw_dies { s64 rc; int stop, later; u32 left; bool early, dies; u64 back; };

static bool nw_stop_proc(struct Proc *p) {
    irq_state_t s = proc_table_lock_acquire();
    bool stopped = proc_job_stop_proc(p);
    proc_table_lock_release(s);
    return stopped;
}

static struct nw_dies nw_dying(struct Proc *leader, bool table, bool with_stop, u64 mask,
                               bool ready) {
    struct nw_dies d = { .rc = -1 };
    struct Proc *p = nw_proc(table);
    if (!p) return d;
    nw_anchor(leader, p);
    if (table) {
        (void)sys_note_dispose_for_proc(p, NOTE_NAME_USR1, NOTE_DISP_CAUGHT, 0);
        (void)notes_post(p, NOTE_NAME_USR1, 0u, NULL, true);
    }
    if (with_stop) (void)notes_post(p, NOTE_NAME_TTY_SUSP, 0u, NULL, true);
    (void)notes_post(p, NOTE_NAME_TERM, 0u, NULL, true);
    struct nw_begun b = nw_begin(p, mask);
    d.rc = b.rc; d.stop = b.stop; d.left = b.left;
    d.early = notes_death_committed(p) != NULL;
    if (ready) notes_wait_mask_end(&g_nw_fake, 1);
    d.back  = g_nw_fake.note_mask;
    d.dies  = thread_die_pending(&g_nw_fake);
    d.later = d.stop ? -1 : (int)nw_stop_proc(p);
    g_nw_fake.note_wait_flags = 0;
    g_nw_fake.proc = NULL;
    proc_test_unlink(p);
    nw_free(p);
    return d;
}

void test_notewait_poll_leaves_a_stop_for_a_death(void) {
    struct Proc *leader = nw_leader();
    TEST_ASSERT(leader != NULL, "proc_alloc");
    struct nw_dies ready  = nw_dying(leader, false, true, 0, true);
    struct nw_dies sleeps = nw_dying(leader, false, true, 0, false);
    struct nw_dies behind = nw_dying(leader, true, true, 0, true);
    struct nw_dies then   = nw_dying(leader, true, true, 0, false);
    struct nw_dies held   = nw_dying(leader, false, true, NW_TERM, false);
    struct nw_dies alone  = nw_dying(leader, false, false, 0, true);
    nw_leader_free(leader);

    TEST_ASSERT(ready.rc == 0 && ready.stop == 0 && ready.left == 2u,
                "no table: a fatal note is let in too, and the stop is left");
    TEST_ASSERT(!ready.early, "no table: with no death decided");
    TEST_ASSERT(ready.back == NW_OWN && !ready.dies,
                "no table: a ready fd answers, and both wait behind the own mask");
    TEST_EXPECT_EQ(ready.later, 1, "and a Proc that goes on can be stopped");
    TEST_ASSERT(sleeps.stop == 0 && !sleeps.early && sleeps.dies,
                "no table: with none, the sleep reads the fatal note");
    TEST_EXPECT_EQ(sleeps.later, 0, "and a dying Proc takes no stop");
    TEST_ASSERT(behind.rc == 0 && behind.stop == 0 && behind.left == 3u && !behind.early &&
                !behind.dies, "behind a caught note: a ready fd answers");
    TEST_ASSERT(then.stop == 0 && then.left == 3u && !then.early && then.dies,
                "behind a caught note: with none, the sleep reads the fatal one");
    TEST_ASSERT(held.rc == 0 && held.stop == 1 && held.left == 1u && !held.dies,
                "control: the mask holds the fatal one, and the stop is applied");
    TEST_ASSERT(alone.rc == 0 && alone.left == 1u && !alone.early && !alone.dies,
                "control: a fatal note alone, and a ready fd");
}

// A stop that was left for a fatal note, or that lay in a taker's hand, and a thread that
// sleeps with it let in. A queued default stop wakes nobody, so the wait for notes that takes
// the fatal one away, or puts the stop back, looks for the sleeper. `sleeper` is the mask it
// sleeps with, and the taker holds everything.
struct nw_bares { s64 rc; int stop; u32 susps, left; };
static struct Thread g_nw_sleeper;

static u32 nw_susps(struct Proc *p) {
    u32 n = 0;
    spin_lock(&p->notes->lock);
    for (u32 i = 0; i < p->notes->count; i++) {
        const char *name = p->notes->ring[(p->notes->head + i) % NOTE_RING_SLOTS].name;
        n += notes_default_action(name) == NOTE_DFL_STOP;
    }
    spin_unlock(&p->notes->lock);
    return n;
}

enum nw_bare_how {
    NW_TAKES, NW_PUTS_BACK, NW_PUTS_BACK_CONTED, NW_TAKES_EXITING,
    NW_READS,               // a read of a notes fd takes it
    NW_TAKES_LATE           // the fatal note and the sleeper's mask come in the take's last breath
};

static u64 g_nw_opens_to;
static void nw_opens_and_posts(struct Proc *p, enum notes_test_window where) {
    if (where != NOTES_WINDOW_WAITED) return;
    __atomic_store_n(&g_nw_sleeper.note_mask, g_nw_opens_to, __ATOMIC_RELAXED);
    (void)notes_post(p, NOTE_NAME_TERM, 0u, NULL, true);
}

// The runner reads as a thread of `p`, under a mask that lets in what `take` names.
static s64 nw_reads(struct Proc *p, u64 take) {
    struct note_record rec;
    struct Thread *me = current_thread();
    struct test_lent lent = test_lend(p);
    u64 own = me->note_mask;
    me->note_mask = NOTE_MASK_SUPPORTED & ~take;
    long got = devnotes.read(NULL, &rec, (long)sizeof(rec), 0);
    me->note_mask = own;
    test_back(lent);
    return got == (long)sizeof(rec) ? 0 : -1;
}

static struct nw_bares nw_bare(struct Proc *leader, const char *second, const char *third,
                               u64 take, u64 sleeper, enum nw_bare_how how) {
    struct nw_bares b = { .rc = -1 };
    struct Proc *p = nw_proc(false);
    if (!p) return b;
    nw_anchor(leader, p);
    nw_fake_on(p);
    g_nw_fake.note_mask = NOTE_MASK_SUPPORTED;
    u8 *raw = (u8 *)&g_nw_sleeper;
    for (u32 i = 0; i < sizeof(g_nw_sleeper); i++) raw[i] = 0;
    g_nw_sleeper.magic        = THREAD_MAGIC;
    g_nw_sleeper.proc         = p;
    bool sleeps_first = how == NW_TAKES || how == NW_TAKES_EXITING || how == NW_READS;
    g_nw_sleeper.note_mask    = sleeps_first ? sleeper : NOTE_MASK_SUPPORTED;
    g_nw_sleeper.next_in_proc = &g_nw_fake;
    if (how == NW_TAKES_EXITING) g_nw_sleeper.state = THREAD_EXITING;
    p->threads = &g_nw_sleeper;

    (void)notes_post(p, NOTE_NAME_TTY_SUSP, 0u, NULL, true);
    if (second) (void)notes_post(p, second, 0u, NULL, true);
    if (third)  (void)notes_post(p, third, 0u, NULL, true);
    struct Note n;
    int d = 0;
    if (how == NW_READS) {
        b.rc = nw_reads(p, take);
    } else if (how == NW_TAKES_LATE) {
        g_nw_opens_to = sleeper;
        notes_test_set_window(nw_opens_and_posts);
        b.rc = notes_wait_take(&g_nw_fake, take, 1, &n, &d);
        notes_test_set_window(NULL);
    } else {
        b.rc = notes_wait_take(&g_nw_fake, take, 0, &n, &d);
    }
    if (b.rc == 0 && (how == NW_PUTS_BACK || how == NW_PUTS_BACK_CONTED)) {
        g_nw_sleeper.note_mask = sleeper;
        if (how == NW_PUTS_BACK_CONTED)
            __atomic_store_n(&p->susp_stop_armed, 0u, __ATOMIC_RELEASE);
        notes_wait_untake(&g_nw_fake, d, &n);
    }
    b.stop  = (int)p->job_stop_req;
    b.susps = nw_susps(p);
    b.left  = nw_queued(p);
    p->threads = NULL;                  // the statics outlive proc_free
    g_nw_sleeper.proc = NULL;
    g_nw_fake.proc = NULL;
    proc_test_unlink(p);
    nw_free(p);
    return b;
}

void test_notewait_who_bares_a_stop_looks_for_it(void) {
    struct Proc *leader = nw_leader();
    TEST_ASSERT(leader != NULL, "proc_alloc");
    const u64 tty = NW_BIT(NOTE_BIT_TTY);
    const char *term = NOTE_NAME_TERM;
    struct nw_bares gone    = nw_bare(leader, term, NULL, NW_TERM, 0, NW_TAKES);
    struct nw_bares held    = nw_bare(leader, term, NULL, NW_TERM, tty, NW_TAKES);
    struct nw_bares other   = nw_bare(leader, term, NOTE_NAME_TTY_WINCH, NOTE_TAKE_TTY_WINCH, 0,
                                      NW_TAKES);
    struct nw_bares another = nw_bare(leader, term, NOTE_NAME_INTERRUPT, NW_TERM, 0, NW_TAKES);
    struct nw_bares exiting = nw_bare(leader, term, NULL, NW_TERM, 0, NW_TAKES_EXITING);
    struct nw_bares back    = nw_bare(leader, NULL, NULL, NOTE_TAKE_TTY_SUSP, 0, NW_PUTS_BACK);
    struct nw_bares behind  = nw_bare(leader, NULL, NULL, NOTE_TAKE_TTY_SUSP, tty, NW_PUTS_BACK);
    struct nw_bares beside  = nw_bare(leader, term, NULL, NOTE_TAKE_TTY_SUSP, 0, NW_PUTS_BACK);
    struct nw_bares conted  = nw_bare(leader, NULL, NULL, NOTE_TAKE_TTY_SUSP, 0,
                                      NW_PUTS_BACK_CONTED);
    nw_leader_free(leader);

    TEST_ASSERT(gone.rc == 0 && gone.stop == 1 && gone.left == 0u,
                "the fatal note is taken: the stop that was left for it is applied");
    TEST_ASSERT(held.rc == 0 && held.stop == 0 && held.susps == 1u,
                "control: a stop that every thread holds waits on");
    TEST_ASSERT(other.rc == 0 && other.stop == 0 && other.susps == 1u && other.left == 2u,
                "control: another note is taken, and the fatal one is still there");
    TEST_ASSERT(another.rc == 0 && another.stop == 0 && another.susps == 1u && another.left == 2u,
                "a second fatal note is still there: the stop is left for that one");
    TEST_ASSERT(exiting.rc == 0 && exiting.stop == 0 && exiting.susps == 1u,
                "a thread that has exited lets nothing in");
    TEST_ASSERT(back.rc == 0 && back.stop == 1 && back.left == 0u,
                "a stop is put back under a thread that let it in meanwhile: applied");
    TEST_ASSERT(behind.rc == 0 && behind.stop == 0 && behind.susps == 1u,
                "control: put back where every thread holds it, it waits");
    TEST_ASSERT(beside.rc == 0 && beside.stop == 0 && beside.susps == 1u && beside.left == 2u,
                "put back beside a fatal note that the thread lets in: left for that one");
    TEST_ASSERT(conted.rc == 0 && conted.stop == 0 && conted.susps == 0u,
                "put back after a cont: dropped");
}

void test_notewait_a_reader_and_a_late_take_look(void) {
    struct Proc *leader = nw_leader();
    TEST_ASSERT(leader != NULL, "proc_alloc");
    const u64 tty = NW_BIT(NOTE_BIT_TTY);
    struct nw_bares read      = nw_bare(leader, NOTE_NAME_TERM, NULL, NW_TERM, 0, NW_READS);
    struct nw_bares read_held = nw_bare(leader, NOTE_NAME_TERM, NULL, NW_TERM, tty, NW_READS);
    struct nw_bares late      = nw_bare(leader, NULL, NULL, NW_TERM, 0, NW_TAKES_LATE);
    struct nw_bares late_held = nw_bare(leader, NULL, NULL, NW_TERM, tty, NW_TAKES_LATE);
    nw_leader_free(leader);

    TEST_ASSERT(read.rc == 0 && read.stop == 1 && read.left == 0u,
                "a reader takes the fatal note: the stop that was left for it is applied");
    TEST_ASSERT(read_held.rc == 0 && read_held.stop == 0 && read_held.susps == 1u &&
                read_held.left == 1u, "control: a stop that every thread holds waits on");
    TEST_ASSERT(late.rc == 0 && late.stop == 1 && late.left == 0u,
                "a take that finds it after its sleep looks as well");
    TEST_ASSERT(late_held.rc == 0 && late_held.stop == 0 && late_held.susps == 1u &&
                late_held.left == 1u, "control: and leaves alone what every thread holds");
}

// The tail takes a default stop before it runs a handler, whatever was queued first, and in
// a handler too. The frame of the note ahead will not build here, so that note stays queued
// and says that the tail went on to it only after the stop. One leg per call: `first` is
// queued ahead of `stop` or NULL, and `held` is whether the tail's mask holds the stop.
struct nw_tail_leg { bool ran, parked, gone_on; int stop; u8 report; u32 left; };

static struct nw_tail_leg nw_tail_stop(struct Proc *leader, const char *first, const char *stop,
                                       bool in_handler, bool held) {
    struct nw_tail_leg l = { 0 };
    const u64 tty = NW_BIT(NOTE_BIT_TTY);
    struct Proc *p = nw_proc(true);
    if (!p) return l;
    p->sid  = (u32)leader->pid;
    p->pgid = (u32)p->pid;
    proc_test_link_child(leader, p);
    bool set = sys_note_dispose_for_proc(p, NOTE_NAME_USR1, NOTE_DISP_CAUGHT, 0) == 0;
    if (first) set = set && notes_post(p, first, 0u, NULL, true) == 0;
    set = set && notes_post(p, stop, 0u, NULL, true) == 0;
    // A suspend whose mask lets both in goes to the tail; in a handler, a poll that answers.
    nw_reset(tty | NW_USR1, 0, false, -1);
    if (in_handler) {
        nw_reset(tty | NW_USR1, tty | NW_USR1, false, -1);
        g_nw_poll_ms = 1; g_nw_poll_answers = true; g_nw_poll_result = 1;
        g_nw_tail_in_handler = true;
        g_nw_tail_mask = held ? tty : 0;
    }
    struct nw_run r;
    l.ran     = set && nw_start(&r, p);
    l.parked  = l.ran && nw_view_until(&r, true);
    l.stop    = (int)p->job_stop_req;
    l.report  = p->stop_report;
    l.left    = nw_queued(p);
    (void)proc_job_cont_pgrp(p->pgid);
    l.gone_on = l.ran && nw_until_done();
    proc_test_unlink(p);
    if (l.ran) nw_finish(&r); else nw_free(p);
    return l;
}

void test_notewait_tail_stops_before_a_handler(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *leader = proc_alloc();
    TEST_ASSERT(leader != NULL, "proc_alloc");
    proc_test_link(leader);
    struct nw_tail_leg behind = nw_tail_stop(leader, NOTE_NAME_USR1, NOTE_NAME_TTY_SUSP, false, false);
    struct nw_tail_leg inside = nw_tail_stop(leader, NULL, NOTE_NAME_TTY_TTIN, true, false);
    struct nw_tail_leg held   = nw_tail_stop(leader, NOTE_NAME_USR1, NOTE_NAME_TTY_SUSP, true, true);
    proc_test_unlink(leader);
    leader->state = PROC_STATE_ZOMBIE;
    proc_free(leader);

    TEST_ASSERT(behind.ran && inside.ran && held.ran, "three threads ran");
    TEST_ASSERT(behind.parked && behind.stop == 1, "a stop behind a caught note is applied");
    TEST_EXPECT_EQ(behind.left, 1u, "before that note's handler: the note is still queued");
    TEST_EXPECT_EQ(behind.report, NOTE_SIG_TSTP, "a suspend is reported as one");
    TEST_ASSERT(behind.gone_on, "and the tail goes on when the job does");
    TEST_ASSERT(inside.parked && inside.stop == 1 && inside.left == 0u,
                "in a handler whose mask lets it in, a queued stop is applied");
    TEST_EXPECT_EQ(inside.report, NOTE_SIG_TTIN, "a read's stop is reported as that");
    TEST_ASSERT(inside.gone_on, "and the handler goes on when the job does");
    TEST_ASSERT(!held.parked && held.stop == 0 && held.left == 2u,
                "control: one that the handler's mask holds stays, behind a note it lets in");
    TEST_ASSERT(held.gone_on, "control: and that tail ends by itself");
}

static int nw_stop_take(struct Proc *p, u64 mask, u64 next) {
    g_nw_fake.note_mask = mask;
    spin_lock(&p->notes->lock);
    u32 stops = notes_stop_take_locked(p, &g_nw_fake, next);
    spin_unlock(&p->notes->lock);
    return stops != 0;
}

// A fatal note that is deliverable too goes first: the Proc dies now, not after a cont. A
// handler may come before both. The stop is taken ahead of one whose mask holds the fatal
// note and lets the stop in, for nobody looks again before that handler's first wait.
void test_notewait_a_fatal_note_goes_before_a_stop(void) {
    struct Proc *p = nw_proc(false);
    TEST_ASSERT(p != NULL, "proc_alloc");
    nw_fake_on(p);
    const u64 tty = NW_BIT(NOTE_BIT_TTY);
    bool posted = notes_post(p, NOTE_NAME_TTY_SUSP, 0u, NULL, true) == 0 &&
                  notes_post(p, NOTE_NAME_TERM, 0u, NULL, true) == 0;
    int  both       = nw_stop_take(p, 0, 0);
    int  next_stop  = nw_stop_take(p, 0, tty);
    int  next_both  = nw_stop_take(p, 0, tty | NW_TERM);
    u32  left       = nw_queued(p);
    bool early      = notes_death_committed(p) != NULL;
    int  next_fatal = nw_stop_take(p, 0, NW_TERM);
    u32  fatal_left = nw_queued(p);
    (void)notes_post(p, NOTE_NAME_TTY_SUSP, 0u, NULL, true);
    int  held       = nw_stop_take(p, NW_TERM, NW_TERM);
    u32  held_left  = nw_queued(p);
    g_nw_fake.note_mask = 0;
    g_nw_fake.proc = NULL;
    nw_free(p);

    TEST_ASSERT(posted, "both notes are queued");
    TEST_EXPECT_EQ(both, 0, "a fatal note is deliverable: the stop is left");
    TEST_EXPECT_EQ(next_stop, 0, "ahead of a handler that holds the stop alone: left");
    TEST_EXPECT_EQ(next_both, 0, "ahead of a handler that holds both: left");
    TEST_ASSERT(left == 2u && !early, "nothing is taken, and no death decided");
    TEST_ASSERT(next_fatal == 1 && fatal_left == 1u,
                "ahead of a handler that holds the fatal one alone: taken");
    TEST_ASSERT(held == 1 && held_left == 1u, "the mask holds the fatal one: the stop is taken");
}

// The same at a tail that runs the handler: usr1 is caught and first, a fatal note and a stop
// behind it, all let in at once. The handler runs in each case, as it does with no stop there.
//
// With `peer`, the suspend has a handler of its own at first, and a peer resets that row just
// after the delivery: the stop is out, and the peer's look for a thread that lets it in goes
// by the mask that the handler is about to run under.
struct nw_first { bool ran, parked, done, handled; int stop; u32 before, left; };

static void nw_peer_resets_susp(struct Proc *p, enum notes_test_window where) {
    static const struct viv_ksigaction dfl;
    if (where != NOTES_WINDOW_DELIVERED) return;
    (void)viv_sigtab_set(p->sigtab, VIV_SIGNOTE_TTY_SUSP, &dfl);
    (void)notes_disposition_reread(p);
}

static struct nw_first nw_handler_first(struct Proc *leader, u64 row, bool linux_pheno,
                                        bool peer) {
    struct nw_first l = { 0 };
    struct Proc *p = nw_proc(true);
    if (!p) return l;
    nw_anchor(leader, p);
    nw_reset(NW_OWN, 0, false, -1);
    bool set = nw_stack_on(p) &&
               sys_note_dispose_for_proc(p, NOTE_NAME_USR1, NOTE_DISP_CAUGHT,
                                         NOTE_DISP_MASK(row)) == 0 &&
               (!peer || sys_note_dispose_for_proc(p, NOTE_NAME_TTY_SUSP, NOTE_DISP_CAUGHT, 0) == 0);
    if (set && linux_pheno) {           // the same row, as rt_sigaction has it
        struct viv_ksigaction act = {
            .handler = NW_HANDLER, .restorer = NW_HANDLER, .flags = 0,
            .mask = (row & NW_TERM ? 1ull << (15u - 1u) : 0) |
                    (row & NW_BIT(NOTE_BIT_TTY) ? 1ull << (20u - 1u) : 0)
        };
        p->phenotype = PHENO_LINUX;
        set = viv_sigtab_set(p->sigtab, VIV_SIGNOTE_USR1, &act);
    }
    set = set && notes_post(p, NOTE_NAME_USR1, 0u, NULL, true) == 0 &&
          notes_post(p, NOTE_NAME_TERM, 0u, NULL, true) == 0 &&
          notes_post(p, NOTE_NAME_TTY_SUSP, 0u, NULL, true) == 0;
    struct nw_run r;
    if (peer) notes_test_set_window(nw_peer_resets_susp);
    l.ran = set && nw_start(&r, p);
    if (l.ran) {
        l.parked = nw_view_until(&r, true);
        notes_test_set_window(NULL);
        l.stop   = (int)p->job_stop_req;
        l.before = nw_queued(p);
        (void)proc_job_cont_pgrp(p->pgid);
        l.done   = nw_until_done();
    }
    notes_test_set_window(NULL);
    l.handled = g_nw_handled;
    l.left    = nw_susps(p);
    proc_test_unlink(p);
    if (l.ran) nw_finish(&r); else nw_free(p);
    return l;
}

void test_notewait_the_handlers_mask_decides(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *leader = nw_leader();
    TEST_ASSERT(leader != NULL, "proc_alloc");
    const u64 tty = NW_BIT(NOTE_BIT_TTY);
    struct nw_first full[2], fatal[2], none[2];
    for (int i = 0; i < 2; i++) {
        full[i]  = nw_handler_first(leader, tty | NW_TERM, i == 1, false);
        fatal[i] = nw_handler_first(leader, NW_TERM, i == 1, false);
        none[i]  = nw_handler_first(leader, 0, i == 1, false);
    }
    nw_leader_free(leader);

    for (int i = 0; i < 2; i++) {
        TEST_ASSERT(full[i].ran && fatal[i].ran && none[i].ran, "three threads ran");
        TEST_ASSERT(full[i].done && full[i].handled,
                    "a mask that holds both: the handler runs");
        TEST_ASSERT(!full[i].parked && full[i].stop == 0 && full[i].before == 2u,
                    "a mask that holds both: and both wait for its end");
        TEST_ASSERT(fatal[i].parked && fatal[i].stop == 1 && fatal[i].before == 2u,
                    "a mask that holds the fatal note alone: the stop goes first");
        TEST_ASSERT(fatal[i].done && fatal[i].handled,
                    "a mask that holds the fatal note alone: then the handler runs");
        TEST_ASSERT(none[i].done && none[i].handled && !none[i].parked && none[i].before == 2u,
                    "a mask that holds neither: the handler, and no stop before the death");
    }
}

// The mask goes in with the look that chose the handler. A peer that lets a stop out between
// that look and the handler finds the thread under the handler's mask, which holds the fatal
// note, and not under the wait's, which let both in and would leave the stop for the death.
void test_notewait_a_peers_look_in_a_delivery(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *leader = nw_leader();
    TEST_ASSERT(leader != NULL, "proc_alloc");
    struct nw_first open[2], held[2];
    for (int i = 0; i < 2; i++) {
        open[i] = nw_handler_first(leader, NW_TERM, i == 1, true);
        held[i] = nw_handler_first(leader, NW_BIT(NOTE_BIT_TTY) | NW_TERM, i == 1, true);
    }
    nw_leader_free(leader);

    TEST_ASSERT(open[0].ran && open[0].done && open[0].handled, "native: the handler runs");
    TEST_ASSERT(open[1].ran && open[1].done && open[1].handled, "phenotype: the handler runs");
    TEST_ASSERT(open[0].stop == 1 && open[0].left == 0u && open[0].before == 1u,
                "native: its mask lets the stop in, and the peer applies it");
    TEST_ASSERT(open[1].stop == 1 && open[1].left == 0u && open[1].before == 1u,
                "phenotype: its mask lets the stop in, and the peer applies it");
    for (int i = 0; i < 2; i++)
        TEST_ASSERT(held[i].done && held[i].handled && held[i].stop == 0 && held[i].left == 1u,
                    "control: a mask that holds the stop: it waits for the handler's end");
}

// What SYS_NOTED(NDFLT) asks before it stops the Proc: the fatal note that the tail behind it
// would die of, under the mask that is back.
static bool nw_is_term(const char *name) {
    const char *want = NOTE_NAME_TERM;
    while (name && *want && *name == *want) { name++; want++; }
    return name && *name == *want;
}

struct nw_death { const char *name; bool decided; u32 left; };

static struct nw_death nw_dies_at_the_tail(const char *ahead, const char *first, u64 row, u64 mask) {
    struct nw_death d = { .name = "no Proc" };
    struct Proc *p = nw_proc(true);
    if (!p) return d;
    nw_fake_on(p);
    g_nw_fake.note_mask = NOTE_MASK_SUPPORTED;
    (void)sys_note_dispose_for_proc(p, NOTE_NAME_USR1, NOTE_DISP_CAUGHT, NOTE_DISP_MASK(row));
    if (ahead) (void)notes_post(p, ahead, 0u, NULL, true);
    if (first) (void)notes_post(p, first, 0u, NULL, true);
    (void)notes_post(p, NOTE_NAME_TERM, 0u, NULL, true);
    g_nw_fake.note_mask = mask;
    d.name    = notes_dies_at_the_tail(&g_nw_fake);
    d.decided = notes_death_committed(p) != NULL;
    d.left    = nw_queued(p);
    g_nw_fake.proc = NULL;
    nw_free(p);
    return d;
}

void test_notewait_the_death_that_a_tail_would_find(void) {
    const char *usr1 = NOTE_NAME_USR1, *child = NOTE_NAME_CHILD_EXIT;
    struct nw_death open    = nw_dies_at_the_tail(NULL, NULL, 0, 0);
    struct nw_death held    = nw_dies_at_the_tail(NULL, NULL, 0, NW_TERM);
    struct nw_death behind  = nw_dies_at_the_tail(NULL, usr1, NW_TERM, 0);
    struct nw_death let_in  = nw_dies_at_the_tail(NULL, usr1, 0, 0);
    struct nw_death dropped = nw_dies_at_the_tail(child, NULL, 0, 0);
    struct nw_death second  = nw_dies_at_the_tail(child, usr1, NW_TERM, 0);
    TEST_ASSERT(nw_is_term(open.name) && open.decided,
                "a fatal note that the mask lets in, and its death is decided");
    TEST_ASSERT(!held.name && !held.decided, "control: one that the mask holds");
    TEST_ASSERT(!behind.name && !behind.decided,
                "a handler comes first and holds it: not at this tail");
    TEST_ASSERT(nw_is_term(let_in.name) && let_in.decided,
                "a handler comes first and lets it in: at this tail");
    TEST_ASSERT(nw_is_term(dropped.name) && dropped.decided && dropped.left == 1u,
                "behind a note that the tail drops: at this tail");
    TEST_ASSERT(!second.name && !second.decided && second.left == 2u,
                "a handler comes first behind a note that the tail drops: not at this tail");
}

// In a handler the saved slot holds the mask the handler returns to, and no note can run
// anyway. The call leaves both alone.
void test_notewait_poll_in_a_handler(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    struct Proc *p = nw_proc(true);
    TEST_ASSERT(p != NULL, "proc_alloc");
    nw_reset(NW_USR1, NW_USR2, false, -1);
    g_nw_in_handler = true;
    g_nw_poll_ms = 1;
    struct nw_run r;
    bool started = nw_start(&r, p);
    bool done = started && nw_until_done();
    nw_finish(&r);

    TEST_ASSERT(started && done, "the sleep ended by itself");
    TEST_EXPECT_EQ(g_nw_rc, 0ll, "0 at the deadline");
    TEST_EXPECT_EQ((u64)g_nw_mask_during, NW_USR1, "the handler's mask is untouched");
    TEST_EXPECT_EQ((u32)g_nw_flags_during, 0u, "and nothing is held");
    // The call's end puts back whatever its start saved, so only the slot can tell.
    TEST_EXPECT_EQ((u64)g_nw_saved_during, NW_CHILD, "the mask the handler returns to is untouched");
}

// What sigpending reads: queued and held, by row where the row is known; the thread's own
// word as well as the queue; nothing the mask lets through; everything in a handler.
void test_notewait_pending_reads_what_is_held(void) {
    struct Proc *p = nw_proc(true);
    TEST_ASSERT(p != NULL, "proc_alloc");
    nw_fake_on(p);

    g_nw_fake.note_mask = NW_USR1 | NW_BIT(NOTE_BIT_TTY);
    u64 empty = notes_wait_pending(&g_nw_fake);
    TEST_EXPECT_EQ(notes_post(p, NOTE_NAME_USR1, 0u, NULL, true), 0, "usr1");
    TEST_EXPECT_EQ(notes_post(p, NOTE_NAME_USR2, 0u, NULL, true), 0, "usr2");
    TEST_EXPECT_EQ(notes_post(p, NOTE_NAME_TTY_WINCH, 0u, NULL, true), 0, "winch");
    u64 held = notes_wait_pending(&g_nw_fake);
    // Term is on the thread's word and not in the queue, so only that word can report it.
    __atomic_store_n(&g_nw_fake.note_direct, (u16)NW_BIT(NOTE_BIT_TERM), __ATOMIC_RELEASE);
    u64 unheld_own = notes_wait_pending(&g_nw_fake);
    g_nw_fake.note_mask |= NW_BIT(NOTE_BIT_TERM);
    u64 held_own = notes_wait_pending(&g_nw_fake);
    __atomic_store_n(&g_nw_fake.note_direct, (u16)0, __ATOMIC_RELEASE);
    g_nw_fake.note_mask = 0;
    u64 none = notes_wait_pending(&g_nw_fake);
    g_nw_fake.in_handler = true;
    u64 in_handler = notes_wait_pending(&g_nw_fake);
    g_nw_fake.in_handler = false;
    g_nw_fake.note_mask = NW_USR2;
    g_nw_fake.note_saved_mask = NW_USR1;
    g_nw_fake.note_wait_flags = NOTE_WF_MASK_HELD;
    u64 call_mask = notes_wait_pending(&g_nw_fake);
    u32 left = nw_queued(p);
    g_nw_fake.proc = NULL;
    nw_free(p);

    TEST_EXPECT_EQ(empty, 0ull, "nothing queued reads nothing");
    TEST_EXPECT_EQ(held, NW_USR1 | NOTE_TAKE_TTY_WINCH, "held notes, by row: usr2 is not held");
    TEST_EXPECT_EQ(unheld_own, NW_USR1 | NOTE_TAKE_TTY_WINCH, "an own bit the mask lets through");
    TEST_EXPECT_EQ(held_own, NW_USR1 | NW_BIT(NOTE_BIT_TERM) | NOTE_TAKE_TTY_WINCH,
                   "an own bit the mask holds");
    TEST_EXPECT_EQ(none, 0ull, "a clear mask holds nothing");
    TEST_EXPECT_EQ(in_handler, NW_USR1 | NW_USR2 | NOTE_TAKE_TTY_WINCH, "a handler holds all of it");
    TEST_EXPECT_EQ(call_mask, NW_USR1, "a wait's own mask is not the thread's");
    TEST_EXPECT_EQ(left, 3u, "and reading it takes nothing");
    TEST_ASSERT(notes_take_word_valid(in_handler), "the answer is a take word");
}

void test_notewait_pending_sigset_names_the_row(void) {
    TEST_EXPECT_EQ(notes_sigset_for_take(NW_USR1), 1ull << (10u - 1u), "usr1 is SIGUSR1");
    TEST_EXPECT_EQ(notes_sigset_for_take(NOTE_TAKE_TTY_WINCH), 1ull << (28u - 1u),
                   "the winch row is SIGWINCH and no other tty signal");
    TEST_EXPECT_EQ(notes_take_for_sigset(notes_sigset_for_take(NW_USR2 | NOTE_TAKE_TTY_HUP)),
                   NW_USR2 | NOTE_TAKE_TTY_HUP, "and back");
    TEST_EXPECT_EQ(notes_sigset_for_take(NOTE_TAKE_TTY_TTIN), 1ull << (21u - 1u),
                   "the ttin row is SIGTTIN and not SIGTSTP");
    TEST_EXPECT_EQ(notes_take_for_sigset(1ull << (21u - 1u)), NOTE_TAKE_TTY_TTIN, "and back, alone");
    TEST_EXPECT_EQ(notes_sigset_for_take(0), 0ull, "nothing is nothing");
}

// SUSPEND through the syscall, where the call could go on: a table governs, so its own gate
// does not answer for the syscall's, and a queued note means the wait does not sleep.
static s64 nw_suspend_via_handler(u64 rec, u64 timeout) {
    struct Proc *p = nw_proc(false);
    if (!p) return 0x7fffffff;
    (void)sys_note_dispose_for_proc(p, NOTE_NAME_CHILD_EXIT, NOTE_DISP_DEFAULT, 0);
    (void)notes_post(p, NOTE_NAME_CHILD_EXIT, 0u, NULL, true);
    nw_reset(NW_CHILD, 0, false, -1);
    g_nw_via_handler = true;
    g_nw_h_rec = rec;
    g_nw_h_timeout = timeout;
    struct nw_run r;
    bool done = nw_start(&r, p) && nw_until_done();
    nw_finish(&r);
    return done ? g_nw_rc : 0x7ffffffell;
}

void test_notewait_syscall_refusals(void) {
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree must be empty at test entry");
    TEST_EXPECT_EQ(nw_suspend_via_handler(0, (u64)-1ll), NW_EINTR, "with neither, the call goes on");
    TEST_EXPECT_EQ(nw_suspend_via_handler(0x1000u, (u64)-1ll), -(s64)T_E_INVAL,
                   "a suspend has no record, on a Proc with a table");
    TEST_EXPECT_EQ(nw_suspend_via_handler(0, 0u), -(s64)T_E_INVAL,
                   "and no timeout, on a Proc with a table");
    TEST_EXPECT_EQ(sys_note_wait_handler(4u, 0, 0, (u64)-1ll, 0), -(s64)T_E_INVAL, "no fifth form");
    TEST_EXPECT_EQ(sys_note_wait_handler(NOTE_WAIT_SUSPEND, 0, 0x1000u, (u64)-1ll, 0), -(s64)T_E_INVAL,
                   "a suspend has no record");
    TEST_EXPECT_EQ(sys_note_wait_handler(NOTE_WAIT_SUSPEND, 0, 0, 0u, 0), -(s64)T_E_INVAL,
                   "and no timeout");
    TEST_EXPECT_EQ(sys_note_wait_handler(NOTE_WAIT_TAKE, NW_BIT(NOTE_BIT_KILL), 0, 0u, 0), -(s64)T_E_INVAL,
                   "kill is nobody's to take");
    TEST_EXPECT_EQ(sys_note_wait_handler(NOTE_WAIT_POLL, 0, 0, 0u, POLL_MAX_NFDS + 1u), -(s64)T_E_INVAL,
                   "nfds over the bound");
    TEST_EXPECT_EQ(sys_note_wait_handler(NOTE_WAIT_POLL, 0, (u64)-16ll, 0u, 1u), -(s64)T_E_FAULT,
                   "a pollfd array that is not the user's");
    TEST_EXPECT_EQ(sys_note_wait_handler(NOTE_WAIT_PENDING, 1u, 0, 0u, 0), -(s64)T_E_INVAL,
                   "pending takes no mask");
    TEST_EXPECT_EQ(sys_note_wait_handler(NOTE_WAIT_PENDING, 0, 0x1000u, 0u, 0), -(s64)T_E_INVAL,
                   "pending takes no address");
    TEST_EXPECT_EQ(sys_note_wait_handler(NOTE_WAIT_PENDING, 0, 0, 1u, 0), -(s64)T_E_INVAL,
                   "pending takes no timeout");
    TEST_EXPECT_EQ(sys_note_wait_handler(NOTE_WAIT_TAKE, NW_USR1, (u64)-16ll, 0u, 0), -(s64)T_E_FAULT,
                   "a record the kernel may not write");
}

void test_vivarium_timespec_to_ns(void) {
    s64 ns = -1;
    s32 err = 0;
    TEST_ASSERT(vivarium_timespec_to_ns(2, 5, &ns, &err), "valid");
    TEST_EXPECT_EQ(ns, 2000000005ll, "seconds and nanoseconds");
    TEST_ASSERT(vivarium_timespec_to_ns(0, 0, &ns, &err), "zero is a poll");
    TEST_EXPECT_EQ(ns, 0ll, "and stays zero");
    TEST_ASSERT(!vivarium_timespec_to_ns(-1, 0, &ns, &err), "negative seconds");
    TEST_EXPECT_EQ(err, (s32)T_E_INVAL, "EINVAL");
    TEST_ASSERT(!vivarium_timespec_to_ns(0, 1000000000, &ns, &err), "nanoseconds past a second");
    TEST_EXPECT_EQ(err, (s32)T_E_INVAL, "EINVAL");
    TEST_ASSERT(!vivarium_timespec_to_ns(0, -1, &ns, &err), "negative nanoseconds");
    TEST_ASSERT(vivarium_timespec_to_ns(0x7FFFFFFFFFFFFFFFll, 999999999, &ns, &err), "the largest");
    TEST_EXPECT_EQ(ns, 0x7FFFFFFFFFFFFFFFll, "saturates: a negative result would wait forever");
}
