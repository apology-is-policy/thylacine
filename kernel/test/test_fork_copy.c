// A space stands still while a fork copies it (ARCH 6.5, "A fork's copy"; specs/fork_copy.tla).
// The copy goes in pieces and lets the lock go between them, so here a sibling thread of the
// forking Proc runs in the middle of it: the first pause makes it ready and goes on when it
// sleeps for the copy, or has been answered.
//
//   fork_copy.who_waits             each call that changes the mappings or takes their pages, and a
//                                   fault: asleep to the copy's end, and none of it in the child
//   fork_copy.a_commit_that_has_paid   a commit that a copy overtakes while it pays waits too, and
//                                   counts its range again
//   fork_copy.a_commit_in_the_middle   one that comes while a copy goes on asks for no page before it
//                                   has ended
//   fork_copy.who_does_not_wait     a store that still has its leaf, a look, and a touch of a
//                                   copied page by who may not sleep, which is refused
//   fork_copy.stores_in_order       the child has a sibling's stores up to one of them
//   fork_copy.failed_at_each_piece  no room for the child: no trace, and the waiter goes on
//   fork_copy.refused_before_any_work   a space with lent memory has no child, and loses no leaf
//   fork_copy.exit_waits            an exiting thread clears its word after the copy
//   fork_copy.waits_for_who_holds   a copy begins when nobody holds copies off, and waits asleep,
//                                   which the end of the hold does not change
//   fork_copy.two_at_once           two threads fork: one after the other, two whole children
//   fork_copy.waits_once            who waited for a copy goes on before the next one begins
//   fork_copy.a_stopped_waiter      but one that is stopped keeps no copy off
//   fork_copy.a_resumed_waiter      until it goes on
//   fork_copy.a_stop_behind_the_wait   a stop that comes as a note's wait ends goes before its handler
//   fork_copy.notes_beside_forks    a note waits once too, and holds copies off to its frame's end
//   fork_copy.a_store_among_forks   and its store is made, though a fork outranks it on its CPU
//   fork_copy.a_rest_after_a_fault  for no copy begins while its instruction has its first chance
//   fork_copy.forks_take_turns      each fork copies before those that asked later
//   fork_copy.a_stopped_fork        but for one that is stopped, or to die: the next one's turn comes
//   fork_copy.looks_again_at_what_leaves   an unmap that begins while a fork sleeps goes first
//   fork_copy.dying_waiter          a thread that is to die does not wait
//   fork_copy.exit_waits_when_killed   but for the word that it has to clear
//   fork_copy.dying_at_the_end      a fork that has copied everything ends as one that is not

#include "test.h"

#include <thylacine/addrspace.h>
#include <thylacine/burrow.h>
#include <thylacine/caps.h>
#include <thylacine/cow.h>
#include <thylacine/dma_handle.h>
#include <thylacine/errno.h>
#include <thylacine/handle.h>
#include <thylacine/loom.h>
#include <thylacine/loom_service_syscall.h>
#include <thylacine/notes.h>
#include <thylacine/page.h>
#include <thylacine/poll.h>
#include <thylacine/proc.h>
#include <thylacine/sched.h>
#include <thylacine/smp.h>
#include <thylacine/spinlock.h>
#include <thylacine/syscall.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>
#include <thylacine/vivarium.h>
#include <thylacine/vma.h>
#include <thylacine/weft.h>

#include "../../arch/arm64/exception.h"
#include "../../arch/arm64/mmu.h"
#include "../../arch/arm64/timer.h"
#include "../../arch/arm64/uart.h"
#include "../../arch/arm64/uaccess.h"
#include "../../mm/phys.h"
#include "../../mm/slub.h"

#define FC_PAGES  600u                      // three pieces
#define FC_LEN    ((u64)FC_PAGES * PAGE_SIZE)
#define FC_LONG   TEST_YIELD_BUDGET_NS
#define FC_STORED 7777u
#define FC_REFUSED ~0u                      // for `stored`: the space holds what no fork copies

struct fc_case {
    const char *name;
    bool (*first)(struct Proc *p);          // before the fork: what the call needs, or NULL
    bool (*call)(struct Proc *p);           // the sibling's: true when it is answered as it should be
    u32  stored;                            // a page the child has the sibling's store in, or FC_PAGES
};

static struct {
    const struct fc_case *c;
    struct Proc   *p;
    struct Thread *main, *peer;
    u64            va;                      // FC_PAGES of touched memory: page i holds i + 1
    u64            other;                   // what `first` made
    hidx_t         fd;
    u32            gaps;
    void (*gap)(struct AddrSpace *as);      // at each pause of the fork, or NULL for fc_gap
    bool (*meanwhile)(struct Proc *p);      // by the fork's thread while the sibling waits, or NULL
    bool           given;                   // the sibling's note is given to it before its tail
    volatile bool  done, ok;
    bool           slept, early;            // the sibling slept for the copy; was answered in the middle
    const char    *error;
} g_fc;

static bool fc_until(bool (*is)(void)) {
    struct test_limit from = test_limit(FC_LONG);
    while (!is()) {
        if (!test_limit_left(&from)) return false;
        sched();
    }
    return true;
}
static bool fc_done(void)    { return __atomic_load_n(&g_fc.done, __ATOMIC_ACQUIRE); }
// For the end of a copy that runs: a fork waits for its turn, anybody else in the list.
static bool fc_waiting(void) {
    return !poll_waiter_list_empty(&g_fc.p->as->copy_waiters) || addrspace_turns_for_test(g_fc.p->as) > 1u;
}
static bool fc_settled(void) { return fc_waiting() || fc_done(); }
// It is in the list a moment before it sleeps, and in that moment it still looks for a stop itself.
static bool fc_asleep(void)  { return __atomic_load_n(&g_fc.peer->rendez_blocked_on, __ATOMIC_ACQUIRE) != NULL; }

// Both threads of a case work for its test, when that counts the pool.
static void fc_peer(void *arg) {
    (void)capacity_pool_helps_for_test(true);
    (void)arg;
    g_fc.ok = g_fc.c->call(g_fc.p);
    __atomic_store_n(&g_fc.done, true, __ATOMIC_RELEASE);
    thread_exit_self();
}
static void fc_gap(struct AddrSpace *as) {
    (void)as;
    if (current_thread() != g_fc.main) return;                  // the sibling's own fork
    if (g_fc.gaps++ == 0) {
        ready(g_fc.peer);
        if (!fc_until(fc_settled)) g_fc.error = "the sibling neither waits nor ends";
        g_fc.slept = fc_waiting();
        if (g_fc.slept && g_fc.meanwhile && !(fc_until(fc_asleep) && g_fc.meanwhile(g_fc.p)))
            g_fc.error = "what is done meanwhile";
    }
    g_fc.early = fc_done();
}

// The word in the page a space holds for `va`, or 0 for none.
static u32 fc_word(struct AddrSpace *as, u64 va) {
    struct Vma *v = vma_lookup_in(as, va);
    if (!v || !v->burrow || v->burrow->type != BURROW_TYPE_ANON_LAZY) return 0;
    const u32 *w = burrow_lazy_slot_kva(v->burrow, (size_t)((v->burrow_offset + va - v->vaddr_start) / PAGE_SIZE));
    return w ? *w : 0;
}
static bool fc_whole(struct AddrSpace *as, u32 stored) {
    struct Vma *v = vma_lookup_in(as, g_fc.va);
    if (!v || v->vaddr_start != g_fc.va || v->vaddr_end != g_fc.va + FC_LEN || v->prot != VMA_PROT_RW) return false;
    for (u32 i = 0; i < FC_PAGES; i++)
        if (fc_word(as, g_fc.va + i * PAGE_SIZE) != (i == stored ? FC_STORED : i + 1u)) return false;
    return true;
}
static bool fc_memory(struct Proc *p) {
    const s64 va = sys_burrow_attach_lazy_for_proc(p, FC_LEN);
    g_fc.va = (u64)va;
    for (u32 i = 0; va > 0 && i < FC_PAGES; i++)
        if (uaccess_store_u32(g_fc.va + i * PAGE_SIZE, i + 1u) != 0) return false;
    // A mapping of its own above it, which nothing merges with and the calls below may name.
    const s64 other = va > 0 ? sys_burrow_reserve_for_proc(p, 4 * PAGE_SIZE, BURROW_PROT_READ, 0) : -1;
    g_fc.other = (u64)other;
    return other > 0;
}
static u32 fc_mappings(struct AddrSpace *as) {
    u32 n = 0;
    for (struct Vma *v = as->vmas; v; v = v->next) n++;
    return n;
}

// Forks with the sibling made ready at the first pause. The space is as it was before the call
// when the child has it.
static const char *fc_fork(struct Proc *p) {
    g_fc.peer = thread_create_with_arg(p, fc_peer, NULL);
    if (!g_fc.peer) return "fixture: a second thread";
    const u32 maps = fc_mappings(p->as);
    addrspace_copy_hook_for_test(g_fc.gap ? g_fc.gap : fc_gap);
    struct AddrSpace *kid = addrspace_clone(p->as, true);
    addrspace_copy_hook_for_test(NULL);
    if (g_fc.gaps == 0) ready(g_fc.peer);                       // it has to end
    const bool ended = fc_until(fc_done);
    const bool refused = g_fc.c->stored == FC_REFUSED;
    const bool whole = refused ? !kid : kid && fc_whole(kid, g_fc.c->stored) && fc_mappings(kid) == maps;
    if (kid) addrspace_unref(kid);
    if (!ended)          return "the sibling goes on when the copy has ended";
    if (g_fc.error)      return g_fc.error;
    if (!kid && !refused) return "fixture: the space is forked";
    if (g_fc.gaps < 2)   return "fixture: in pieces";
    if (!whole)          return "the child has the space as it was at the end of the copy";
    if (!g_fc.ok)        return "and the sibling's call is served";
    if (p->as->copy_holds) return "nobody holds copies off when all of it is over";
    return NULL;
}

static void fc_run_child(void *arg) {
    (void)capacity_pool_helps_for_test(true);
    const char *(*body)(struct Proc *) = (const char *(*)(struct Proc *))(uintptr_t)arg;
    struct Proc *p = current_thread()->proc;
    g_fc.p    = p;
    g_fc.main = current_thread();
    g_fc.error = fc_memory(p) ? body(p) : "fixture: 600 pages";
    exits(g_fc.error ? "failed" : "ok");
}
static const char *fc_run(const struct fc_case *c, const char *(*body)(struct Proc *)) {
    for (size_t i = 0; i < sizeof(g_fc); i++) ((u8 *)&g_fc)[i] = 0;
    g_fc.c = c;
    int pid = rfork(RFPROC, fc_run_child, (void *)(uintptr_t)body), status = -1;
    if (pid <= 0 || wait_pid_for(pid, 0, &status) != pid) return "fixture: a child, and its end";
    addrspace_copy_hook_for_test(NULL);
    if (g_fc.error) return g_fc.error;
    return status == 0 ? NULL : "a clean exit";
}

// ---------------------------------------------------------------------------
// Three faults, and the calls that change the mappings or take pages away. None is refused for
// having come in the middle of a copy.
static bool fc_store(struct Proc *p) { return uaccess_store_u32(g_fc.va, FC_STORED) == 0 && fc_word(p->as, g_fc.va) == FC_STORED; }
static bool fc_load(struct Proc *p) {
    u32 w = 0;
    (void)p;
    return uaccess_load_u32(g_fc.va, &w) == 0 && w == 1u;
}
static bool fc_fresh(struct Proc *p) { (void)p; return uaccess_store_u32(g_fc.other, 1u) != 0; }    // read-only
static bool fc_attach(struct Proc *p)       { return sys_burrow_attach_for_proc(p, 4 * PAGE_SIZE) > 0; }
static bool fc_attach_lazy(struct Proc *p)  { return sys_burrow_attach_lazy_for_proc(p, 4 * PAGE_SIZE) > 0; }
static bool fc_reserve(struct Proc *p)      { return sys_burrow_reserve_for_proc(p, 4 * PAGE_SIZE, BURROW_PROT_READ, 0) > 0; }
static bool fc_detach(struct Proc *p) {
    return sys_burrow_detach_for_proc(p, g_fc.va, PAGE_SIZE) == 0 && !vma_lookup(p, g_fc.va);
}
static bool fc_detach_all(struct Proc *p) {
    return sys_burrow_detach_for_proc(p, g_fc.va, FC_LEN) == 0 && !vma_lookup(p, g_fc.va);
}
static bool fc_protect(struct Proc *p) {
    return sys_burrow_protect_for_proc(p, g_fc.va, PAGE_SIZE, BURROW_PROT_READ, 0) == 0 &&
           vma_lookup(p, g_fc.va)->prot == VMA_PROT_READ;
}
static bool fc_decommit(struct Proc *p) {
    return sys_burrow_decommit_for_proc(p, g_fc.va, PAGE_SIZE) == 0 && fc_word(p->as, g_fc.va) == 0;
}
static bool fc_dontneed(struct Proc *p) {
    return burrow_dontneed(p, g_fc.va, PAGE_SIZE) == 0 && fc_word(p->as, g_fc.va) == 0;
}
// The store needs no fault then, so nothing but the commit itself can give the page to the child too.
static bool fc_commit(struct Proc *p) {
    return sys_burrow_commit_for_proc(p, g_fc.va, PAGE_SIZE) == 0 && mmu_user_pte_admits(p->as, g_fc.va, true, false) &&
           fc_store(p);
}
static bool fc_map_over(struct Proc *p) {
    return sys_mmap_fixed_anon_for_proc(p, g_fc.va, PAGE_SIZE, VIV_PROT_READ | VIV_PROT_WRITE) == (s64)g_fc.va &&
           fc_word(p->as, g_fc.va) == 0;
}
static bool fc_a_waterhole(struct Proc *p) {
    g_fc.fd = (hidx_t)sys_waterhole_for_proc(p, 4 * PAGE_SIZE, 0);
    return g_fc.fd >= 0;
}
static bool fc_map_waterhole(struct Proc *p) {
    return sys_burrow_map_file_for_proc(p, (u64)g_fc.fd, 0, 4 * PAGE_SIZE, BURROW_PROT_READ, BURROW_MAP_SHARED, 0) > 0;
}
static bool fc_jit_cap(struct Proc *p) { p->caps |= CAP_JIT; return true; }
static bool fc_jit(struct Proc *p) {
    u64 w = 0, x = 0;
    return sys_jit_create_region(p, 4 * PAGE_SIZE, &w, &x) == 0 && sys_jit_destroy_for_proc(p, w) == 0;
}
static const u32 g_fc_code[2] = { 0xd65f03c0u, 0xd65f03c0u };
static bool fc_jit_sealed(struct Proc *p) {
    u64 x = 0;
    return sys_jit_create_sealed_region(p, (const u8 *)g_fc_code, 0, sizeof(g_fc_code), &x) == 0;
}
static bool fc_a_buffer(struct Proc *p) {
    p->caps |= CAP_HW_CREATE;
    struct KObj_DMA *k = kobj_dma_create(4 * PAGE_SIZE, NULL);
    g_fc.fd = k ? handle_alloc(p, KOBJ_DMA, RIGHT_READ | RIGHT_WRITE | RIGHT_MAP, k) : -1;
    if (k && g_fc.fd < 0) kobj_dma_unref(k);
    return g_fc.fd >= 0;
}
static bool fc_map_buffer(struct Proc *p) {
    return sys_dma_map_for_proc(p, (u64)g_fc.fd, 0x140000000ull, VMA_PROT_RW) >= 0;
}
static bool fc_loom(struct Proc *p) {
    struct loom_params kp;
    hidx_t fd = -1;
    return sys_loom_setup_for_proc(p, 8, 0, &kp, &fd) == 0 && handle_close(p, fd) == 0;
}
// Calls that let somebody write to a block past its mapping, which a fork asks of each block.
// The block is writable, so the copy ends there, and the call is served after that.
static bool fc_a_block(struct Proc *p) {
    const s64 va = sys_burrow_attach_for_proc(p, 4 * PAGE_SIZE);
    g_fc.other = (u64)va;
    p->caps |= CAP_HW_CREATE;
    return va > 0;
}
static bool fc_share(struct Proc *p) {
    const s64 id = sys_weft_share_for_proc(p, g_fc.other, 4 * PAGE_SIZE);
    return id > 0 && weft_share_unregister(p, (u64)id) == 0;
}
static bool fc_a_ring(struct Proc *p) {
    struct loom_params kp;
    return sys_loom_setup_for_proc(p, 8, 0, &kp, &g_fc.fd) == 0 && fc_a_block(p);
}
static bool fc_ring_memory(struct Proc *p) {
    const struct loom_buf_reg b = { .va = g_fc.other, .len = 4 * PAGE_SIZE };
    return sys_loom_register_buffers_for_proc(p, g_fc.fd, &b, 1) == 0 && handle_close(p, g_fc.fd) == 0;
}
// A private ring retires on a thread of the kernel's, and its pages go then.
static bool fc_retired(void) { return loom_private_retired() == loom_private_created(); }
static struct Loom *g_fc_private;
static bool fc_a_private_ring(struct Proc *p) {
    g_fc_private = loom_create_private(p, 8, 16, false);
    return g_fc_private && fc_a_block(p);
}
static bool fc_private_ring_memory(struct Proc *p) {
    const struct loom_buf_reg b = { .va = g_fc.other, .len = 4 * PAGE_SIZE };
    const int rc = loom_private_register_buffers(g_fc_private, p, &b, 1);
    loom_unref(g_fc_private);
    return rc == 0 && fc_until(fc_retired);
}
#ifdef LOOM_PRIVATE_QUALIFICATION
static bool fc_private_loom(struct Proc *p) {
    struct loom_params kp;
    hidx_t fd = -1;
    return loom_private_setup_for_proc(p, 8, LOOM_SETUP_PRIVATE_SERVICE, &kp, &fd) == 0 && handle_close(p, fd) == 0 &&
           fc_until(fc_retired);
}
#endif

// A thread on its way back to EL0 takes a note, and writes the handler's frame to pages that the
// copy has passed, under the queue's lock. The call that the note ended is to be restarted.
#define FC_HANDLER 0x1000ull
static bool fc_handler(struct Proc *p) { notes_set_handler(p, FC_HANDLER); return true; }
static bool fc_linux_handler(struct Proc *p) {
    static const struct viv_ksigaction act = { .handler = FC_HANDLER, .flags = VIV_SA_RESTART, .restorer = 0x2000, .mask = 0 };
    p->sigtab = (struct viv_sigtab *)kzalloc(sizeof(struct viv_sigtab), 0);
    if (!p->sigtab) return false;
    p->phenotype = PHENO_LINUX;
    (void)viv_sigtab_set(p->sigtab, VIV_SIGNOTE_USR1, &act);
    viv_sigaction_settled_for_test(p, VIV_SIGNOTE_USR1, &act);
    return true;
}
static struct exception_context *g_fc_frame;
static u64 g_fc_enters;
static u32 g_fc_note_waits;                                     // for copies, of the last note
static bool fc_a_note(struct Proc *p, bool over) {
    struct Thread *t = current_thread();
    struct exception_context ctx;
    g_fc_frame = &ctx;
    for (size_t i = 0; i < sizeof(ctx); i++) ((u8 *)&ctx)[i] = 0;
    ctx.sp      = g_fc.va + 3 * PAGE_SIZE;
    ctx.elr     = 0x8000u;
    ctx.regs[0] = (u64)-(s64)T_E_INTR;
    t->note_call_unwound = t->note_restartable = true;
    t->note_call_x0 = 5u;
    if (notes_post(p, NOTE_NAME_USR1, 0u, NULL, true) != 0) return false;
    if (g_fc.given) proc_caught_note_wake(p);
    const u32 waits = addrspace_copy_waits_for_test();
    irq_state_t s = spin_lock_irqsave(NULL);    // the tail runs masked (#713)
    notes_deliver_at_el0_return(&ctx);
    spin_unlock_irqrestore(NULL, s);
    g_fc_note_waits = addrspace_copy_waits_for_test() - waits;
    u32 w = 0;
    const bool entered = ctx.elr == g_fc_enters && ctx.sp < g_fc.va + 3 * PAGE_SIZE && uaccess_load_u32(ctx.sp, &w) == 0;
    if (p->phenotype != PHENO_LINUX && w != 0x31727375u) return false;          // "usr1"
    return entered && t->note_saved_elr == (over ? 0x8000u : 0x8000u - 4u) &&
           t->note_saved_regs[0] == (over ? (u64)-(s64)T_E_INTR : 5u);
}

// An unmap that has helped another's along, piece by piece, and finds that a copy has begun since.
static bool fc_helped(struct Proc *p) {
    spin_lock(&p->as->lock);
    if (burrow_leaving_finish(p->as)) return false;
    const bool none = !p->as->copying;
    spin_unlock(&p->as->lock);
    return none;
}

// Without a row nothing says that the call goes again.
static bool fc_note(struct Proc *p) { g_fc_enters = FC_HANDLER; return fc_a_note(p, p->sigtab == NULL); }
// One that waited holds the next copy off from then on, so twice while the frame is written.
static bool fc_note_that_waits(struct Proc *p) { return fc_note(p) && notes_frame_holds_for_test() == 2u; }
// Another handler is set while the thread waits, whose code may be gone when that returns. And a
// thread that is stopped there has registers to show (/proc/<pid>/regs).
#define FC_ANOTHER 0x3000ull
static bool fc_note_for_another(struct Proc *p) {
    g_fc_enters = FC_ANOTHER;
    return fc_a_note(p, true) && notes_frame_holds_for_test() == 2u;
}
static bool fc_another_handler(struct Proc *p) {
    notes_set_handler(p, FC_ANOTHER);
    return g_fc.peer->debug_trapframe == g_fc_frame;
}
static bool fc_handler_then_another(struct Proc *p) { g_fc.meanwhile = fc_another_handler; return fc_handler(p); }

// The call was promised not to wait (SYS_NOTED's NINTR), so it is over whatever the row says.
static bool fc_native_row(struct Proc *p) {
    return fc_handler(p) && sys_note_dispose_for_proc(p, NOTE_NAME_USR1, NOTE_DISP_CAUGHT, NOTE_DISP_RESTART) == 0;
}
static bool fc_note_promised(struct Proc *p) {
    current_thread()->note_break = NOTE_BREAK_NOW;
    g_fc_enters = FC_HANDLER;
    return fc_a_note(p, true) && notes_frame_holds_for_test() == 2u;
}

// Who takes a caught note (ARCH 8.8.3). The forking thread lets none in, as musl's fork has it.
// The one that waits for the copy is at its tail soon, so it is chosen, and keeps what it was
// chosen for; else a sibling's poll would end with EINTR in its place.
static bool fc_chosen(void) { return __atomic_load_n(&g_fc.peer->note_target, __ATOMIC_ACQUIRE) != 0; }
static bool fc_masked(struct Proc *p) { g_fc.main->note_mask = ~0ull; return fc_linux_handler(p); }
static bool fc_posts(struct Proc *p) {
    if (notes_post(p, NOTE_NAME_USR1, 0u, NULL, true) != 0) return false;
    proc_caught_note_wake(p);
    return fc_chosen();
}
static bool fc_still_chosen(struct Proc *p) { (void)p; return fc_chosen(); }
static bool fc_posted_meanwhile(struct Proc *p) { g_fc.meanwhile = fc_posts; return fc_masked(p); }
static bool fc_given(struct Proc *p) {
    g_fc.given     = true;
    g_fc.meanwhile = fc_still_chosen;
    return fc_masked(p);
}

// A note that ends the Proc comes behind one that has a handler, which goes first.
static bool fc_a_fatal_one(struct Proc *p) {
    if (notes_post(p, NOTE_NAME_TERM, 0u, NULL, false) != 0) return false;
    proc_interrupt_terminate_wake(p);
    return true;
}
static bool fc_fatal_meanwhile(struct Proc *p) { g_fc.meanwhile = fc_a_fatal_one; return fc_masked(p); }
static bool fc_note_first(struct Proc *p) { return fc_note_that_waits(p) && !notes_death_committed(p); }

static const struct fc_case g_fc_waits[] = {
    { "a store to a page that is copied",   NULL,           fc_store,         FC_PAGES },
    { "a load from one",                    NULL,           fc_load,          FC_PAGES },
    { "a touch that is refused",            NULL,           fc_fresh,         FC_PAGES },
    { "an attach",                          NULL,           fc_attach,        FC_PAGES },
    { "a lazy attach",                      NULL,           fc_attach_lazy,   FC_PAGES },
    { "a reservation",                      NULL,           fc_reserve,       FC_PAGES },
    { "the unmap of a page",                NULL,           fc_detach,        FC_PAGES },
    { "the unmap of all",                   NULL,           fc_detach_all,    FC_PAGES },
    { "an unmap after another's",           NULL,           fc_helped,        FC_PAGES },
    { "a protect",                          NULL,           fc_protect,       FC_PAGES },
    { "a decommit",                         NULL,           fc_decommit,      FC_PAGES },
    { "Linux's MADV_DONTNEED",              NULL,           fc_dontneed,      FC_PAGES },
    { "a commit",                           NULL,           fc_commit,        FC_PAGES },
    { "a map over it",                      NULL,           fc_map_over,      FC_PAGES },
    { "the map of a waterhole",             fc_a_waterhole, fc_map_waterhole, FC_PAGES },
    { "a code region, made and destroyed",  fc_jit_cap,     fc_jit,           FC_PAGES },
    { "a sealed code region",               fc_jit_cap,     fc_jit_sealed,    FC_PAGES },
    { "the map of a DMA buffer",            fc_a_buffer,    fc_map_buffer,    FC_PAGES },
    { "a ring, made and closed",            NULL,           fc_loom,          FC_PAGES },
    { "a note for a handler",               fc_handler,     fc_note_that_waits, FC_PAGES },
    { "a note, and then another handler",   fc_handler_then_another, fc_note_for_another, FC_PAGES },
    { "a note for a Linux handler",         fc_linux_handler, fc_note_that_waits, FC_PAGES },
    { "a note for a native row",            fc_native_row,  fc_note_that_waits, FC_PAGES },
    { "the same, for a call that is over",  fc_native_row,  fc_note_promised, FC_PAGES },
    { "and with a Linux handler",           fc_linux_handler, fc_note_promised, FC_PAGES },
    { "a store, and a note for the Proc",   fc_posted_meanwhile, fc_store,    FC_PAGES },
    { "a note, given to the thread",        fc_given,       fc_note_that_waits, FC_PAGES },
    { "a note, and a fatal one behind it",  fc_fatal_meanwhile, fc_note_first, FC_PAGES },
    { "a share over the weft",              fc_a_block,     fc_share,         FC_REFUSED },
    { "memory for a ring",                  fc_a_ring,      fc_ring_memory,   FC_REFUSED },
    { "memory for a private one",           fc_a_private_ring, fc_private_ring_memory, FC_REFUSED },
#ifdef LOOM_PRIVATE_QUALIFICATION
    { "a private ring, made and closed",    NULL,           fc_private_loom,  FC_PAGES },
#endif
};

static const char *fc_waits(struct Proc *p) {
    if (g_fc.c->first && !g_fc.c->first(p)) return "fixture: what the call needs";
    const char *err = fc_fork(p);
    if (err)                       return err;
    if (!g_fc.slept || g_fc.early) return "it sleeps until the copy has ended";
    return NULL;
}
static const char *fc_does_not(struct Proc *p) {
    const char *err = fc_fork(p);
    if (err)                       return err;
    if (g_fc.slept || !g_fc.early) return "it is answered in the middle of the copy";
    return NULL;
}
static const char *fc_each(const struct fc_case *c, u32 n, const char *(*body)(struct Proc *)) {
    const u64 live = burrow_total_created() - burrow_total_destroyed();
    for (u32 i = 0; i < n; i++) {
        const char *err = fc_run(&c[i], body);
        if (err) { uart_puts("    "); uart_puts(c[i].name); uart_puts("\n"); return err; }
        if (burrow_total_created() - burrow_total_destroyed() != live) return "nothing is left";
    }
    return NULL;
}
#define FC_EACH(cases, body) fc_each(cases, sizeof(cases) / sizeof((cases)[0]), body)

void test_fork_copy_who_waits(void) {
    const char *err = FC_EACH(g_fc_waits, fc_waits);
    TEST_ASSERT(err == NULL, err);
}

// ---------------------------------------------------------------------------
// A commit counts what its range lacks and pays for that with the lock free. Here one page is
// lacking and the pool has none, so it looks for room; a copy begins while it does. From then on
// each page of the range is one that the child has too.
enum { FC_COUNTS, FC_PAYS, FC_COPIES };
static u32 g_fc_parked;
static int g_fc_paying;
static bool fc_at_the_pool(void) { return __atomic_load_n(&g_fc_paying, __ATOMIC_ACQUIRE) == FC_PAYS; }
static bool fc_overtaken(void)   { return __atomic_load_n(&g_fc_paying, __ATOMIC_ACQUIRE) == FC_COPIES; }
static u32 fc_finds_room(u32 want) {
    (void)want;
    if (current_thread() != g_fc.peer || fc_overtaken()) return 0;
    __atomic_store_n(&g_fc_paying, FC_PAYS, __ATOMIC_RELEASE);
    if (!fc_until(fc_overtaken)) return 0;
    capacity_pool_unpark_for_test(g_fc_parked);
    g_fc_parked = 0;
    return 1;
}
static void fc_gap_beside_who_pays(struct AddrSpace *as) {
    (void)as;
    if (g_fc.gaps++ == 0) {
        __atomic_store_n(&g_fc_paying, FC_COPIES, __ATOMIC_RELEASE);
        if (!fc_until(fc_settled)) g_fc.error = "the commit neither waits nor ends";
        g_fc.slept = fc_waiting();
    }
    g_fc.early = fc_done();
}
static bool fc_commit_all(struct Proc *p) {
    bool all = sys_burrow_commit_for_proc(p, g_fc.va, FC_LEN) == 0;
    for (u32 i = 0; all && i < FC_PAGES; i++) all = mmu_user_pte_admits(p->as, g_fc.va + i * PAGE_SIZE, true, false);
    return all && fc_store(p);
}
static const char *fc_paid(struct Proc *p) {
    p->principal_id = 1000;                                     // the system's own is refused by no pool
    g_fc.peer = thread_create_with_arg(p, fc_peer, NULL);
    if (!g_fc.peer || sys_burrow_decommit_for_proc(p, g_fc.va + FC_LEN - PAGE_SIZE, PAGE_SIZE) != 0)
        return "fixture: a second thread, and a page to pay for";
    g_fc_paying = FC_COUNTS;
    g_fc_parked = capacity_pool_pages() - capacity_pool_charged();
    capacity_pool_park_for_test(g_fc_parked);
    capacity_reclaim_only_for_test(fc_finds_room);
    ready(g_fc.peer);
    const bool pays = fc_until(fc_at_the_pool);
    addrspace_copy_hook_for_test(fc_gap_beside_who_pays);
    struct AddrSpace *kid = pays ? addrspace_clone(p->as, true) : NULL;
    addrspace_copy_hook_for_test(NULL);
    __atomic_store_n(&g_fc_paying, FC_COPIES, __ATOMIC_RELEASE);    // it has to end
    const bool ended = fc_until(fc_done);
    capacity_reclaim_restore_for_test();
    if (g_fc_parked) capacity_pool_unpark_for_test(g_fc_parked);
    bool whole = kid != NULL;
    for (u32 i = 0; whole && i < FC_PAGES; i++)
        whole = fc_word(kid, g_fc.va + i * PAGE_SIZE) == (i + 1u < FC_PAGES ? i + 1u : 0u);
    if (kid) addrspace_unref(kid);
    if (!pays)                     return "fixture: a commit that looks for room";
    if (!ended)                    return "the commit goes on when the copy has ended";
    if (g_fc.error)                return g_fc.error;
    if (!kid || g_fc.gaps < 2)     return "fixture: the space is forked, in pieces";
    if (!g_fc.slept || g_fc.early) return "it sleeps until the copy has ended";
    if (!whole)                    return "the child has the space as it was at the end of the copy";
    return g_fc.ok ? NULL : "and the commit is served";
}
void test_fork_copy_a_commit_that_has_paid(void) {
    static const struct fc_case c = { "a commit that has paid", NULL, fc_commit_all, FC_PAGES };
    const u32 pool = test_pool_own();
    const char *err = fc_run(&c, fc_paid);
    TEST_ASSERT(err == NULL, err);
    TEST_EXPECT_EQ(test_pool_own(), pool, "nothing is left of it");
}

// A commit of a page that nobody has touched, and there is none to be had until the first pause of
// the copy is over: who counts and pays before the copy has ended is refused.
static bool fc_a_fresh_page(struct Proc *p) {
    const s64 va = sys_burrow_attach_lazy_for_proc(p, PAGE_SIZE);
    g_fc.other = (u64)va;
    return va > 0;
}
static bool fc_commit_fresh(struct Proc *p) {
    return sys_burrow_commit_for_proc(p, g_fc.other, PAGE_SIZE) == 0 && mmu_user_pte_admits(p->as, g_fc.other, true, false);
}
static u32 fc_finds_none(u32 want) { (void)want; return 0; }
static void fc_gap_without_a_page(struct AddrSpace *as) {
    const u32 parked = g_fc.gaps == 0 ? capacity_pool_pages() - capacity_pool_charged() : 0u;
    if (parked) {
        capacity_reclaim_only_for_test(fc_finds_none);
        capacity_pool_park_for_test(parked);
    }
    fc_gap(as);
    if (parked) {
        capacity_pool_unpark_for_test(parked);
        capacity_reclaim_restore_for_test();
    }
}
static const char *fc_waits_without_a_page(struct Proc *p) {
    p->principal_id = 1000;                                     // the system's own is refused by no pool
    g_fc.gap = fc_gap_without_a_page;
    return fc_waits(p);
}
void test_fork_copy_a_commit_in_the_middle(void) {
    static const struct fc_case c = { "a commit in the middle", fc_a_fresh_page, fc_commit_fresh, FC_PAGES };
    const u32 pool = test_pool_own();
    const char *err = fc_run(&c, fc_waits_without_a_page);
    TEST_ASSERT(err == NULL, err);
    TEST_EXPECT_EQ(test_pool_own(), pool, "nothing is left of it");
}

// ---------------------------------------------------------------------------
// The last page is copied last, so at the first pause its leaf is in.
static bool fc_store_last(struct Proc *p) {
    (void)p;
    return uaccess_store_u32(g_fc.va + FC_LEN - PAGE_SIZE, FC_STORED) == 0;
}
static bool fc_look(struct Proc *p) {
    spin_lock(&p->as->lock);
    struct Vma *v = vma_lookup_in(p->as, g_fc.va);
    const bool there = v && v->vaddr_end == g_fc.va + FC_LEN && !(v->flags & VMA_FLAG_COW);
    spin_unlock(&p->as->lock);
    return there;
}
static spin_lock_t g_fc_lock = SPIN_LOCK_INIT;
static bool fc_store_under_a_lock(struct Proc *p) {
    (void)p;
    spin_lock(&g_fc_lock);
    const bool refused = uaccess_store_u32(g_fc.va, FC_STORED) != 0;
    spin_unlock(&g_fc_lock);
    return refused;
}
static const struct fc_case g_fc_goes_on[] = {
    { "a store to a page not copied yet",     NULL, fc_store_last,         FC_PAGES - 1u },
    { "a look at the mappings",               NULL, fc_look,               FC_PAGES },
    { "a store under a lock that is counted", NULL, fc_store_under_a_lock, FC_PAGES },
};
void test_fork_copy_who_does_not_wait(void) {
    const char *err = FC_EACH(g_fc_goes_on, fc_does_not);
    TEST_ASSERT(err == NULL, err);
}

// ---------------------------------------------------------------------------
// A sibling that counts up, first in the page that is copied first and then in the one that is
// copied last, while its Proc forks again and again. A child that has the second of two stores
// and not the first saw an order that never was.
#define FC_FORKS 40u
static volatile bool g_fc_stop;
static bool fc_counts(struct Proc *p) {
    (void)p;
    bool ok = true;
    for (u32 n = 1; ok && !__atomic_load_n(&g_fc_stop, __ATOMIC_ACQUIRE); n++) {
        ok = uaccess_store_u32(g_fc.va, n) == 0 && uaccess_store_u32(g_fc.va + FC_LEN - PAGE_SIZE, n) == 0;
        if (n % 64u == 0) sched();
    }
    return ok;
}
static const char *fc_in_order(struct Proc *p) {
    const char *err = NULL;
    g_fc_stop = false;
    g_fc.peer = thread_create_with_arg(p, fc_peer, NULL);
    if (!g_fc.peer) return "fixture: a second thread";
    // From one count for both pages.
    if (uaccess_store_u32(g_fc.va, 0u) != 0 || uaccess_store_u32(g_fc.va + FC_LEN - PAGE_SIZE, 0u) != 0)
        return "fixture: two pages";
    ready(g_fc.peer);
    u32 before = 0, moved = 0;
    for (u32 i = 0; i < FC_FORKS && !err; i++) {
        struct AddrSpace *kid = addrspace_clone(p->as, true);
        if (!kid) { err = "fixture: the space is forked"; break; }
        const u32 first = fc_word(kid, g_fc.va), last = fc_word(kid, g_fc.va + FC_LEN - PAGE_SIZE);
        if (first != last && first != last + 1u) err = "the child has the stores up to one of them, in their order";
        moved += first != before;
        before = first;
        addrspace_unref(kid);
        for (u32 k = 0; k < 4; k++) sched();
    }
    __atomic_store_n(&g_fc_stop, true, __ATOMIC_RELEASE);
    if (!fc_until(fc_done)) return "the sibling goes on between the copies";
    if (err)                return err;
    if (!g_fc.ok)           return "every store of the sibling's is served";
    if (moved < 2u)         return "fixture: it counts while its Proc forks";
    return NULL;
}
void test_fork_copy_stores_in_order(void) {
    static const struct fc_case c = { "counts", NULL, fc_counts, FC_PAGES };
    const char *err = fc_run(&c, fc_in_order);
    TEST_ASSERT(err == NULL, err);
}

// ---------------------------------------------------------------------------
// The child may hold what its parent may, so a parent whose budget has shrunk under what it
// holds has no room for one: here in the first piece, in the second and in the third.
static const char *fc_fails(struct Proc *p) {
    static const u32 rooms[] = { 100u, 300u, 550u };
    struct Vma *v = vma_lookup(p, g_fc.va);
    struct page *pg[2] = { burrow_lazy_slot_for_test(v->burrow, 0), burrow_lazy_slot_for_test(v->burrow, FC_PAGES - 1u) };
    const u32 budget = p->as->page_budget, paid = p->as->page_count;
    const u64 live = burrow_total_created() - burrow_total_destroyed();
    for (u32 i = 0; i < 3; i++) {
        g_fc.gaps = 0;
        g_fc.done = g_fc.slept = g_fc.early = false;
        g_fc.peer = thread_create_with_arg(p, fc_peer, NULL);
        if (!g_fc.peer) return "fixture: a second thread";
        p->as->page_budget = rooms[i];
        addrspace_copy_hook_for_test(fc_gap);
        struct AddrSpace *kid = addrspace_clone(p->as, false);
        addrspace_copy_hook_for_test(NULL);
        p->as->page_budget = budget;
        if (g_fc.gaps == 0) ready(g_fc.peer);
        const bool ended = fc_until(fc_done);
        if (kid) { addrspace_unref(kid); return "a child that may not hold as much is not made"; }
        if (g_fc.error)      return g_fc.error;
        if (g_fc.gaps != i)  return "fixture: the room ends in the first piece, the second and the third";
        if (!ended || !g_fc.ok || (i && !g_fc.slept)) return "who waited for a copy that failed goes on";
        if (v->flags & VMA_FLAG_COW || v->burrow->clone_cursor) return "the parent's mapping is as it was";
        if (cow_page_share_for_test(pg[0]) != 1u || cow_page_share_for_test(pg[1]) != 1u) return "and its pages are its own";
        if (p->as->page_count != paid) return "and it pays what it paid";
        if (burrow_total_created() - burrow_total_destroyed() != live) return "nothing is left of the child";
        if (uaccess_store_u32(g_fc.va, 1u) != 0 || !fc_whole(p->as, FC_PAGES)) return "every page can be used";
    }
    return NULL;
}
void test_fork_copy_failed_at_each_piece(void) {
    static const struct fc_case c = { "stores", NULL, fc_store, FC_PAGES };
    const char *err = fc_run(&c, fc_fails);
    TEST_ASSERT(err == NULL, err);
}

// ---------------------------------------------------------------------------
// Memory that another program lent is counted for who maps it, so the space has no child. It is
// mapped above 600 pages of the space's own, which a copy would come to first.
static void fc_count_gaps(struct AddrSpace *as) { (void)as; g_fc.gaps++; }
static const char *fc_lent(struct Proc *p) {
    struct Burrow *ring = burrow_create_anon(PAGE_SIZE, true);
    spin_lock(&p->as->lock);
    const bool lent = ring && burrow_share_into(p, ring, 0x140000000ull, VMA_PROT_READ) == 0;
    spin_unlock(&p->as->lock);
    if (ring) burrow_unref(ring);
    if (!lent) return "fixture: a page of another's";
    addrspace_copy_hook_for_test(fc_count_gaps);
    struct AddrSpace *kid = addrspace_clone(p->as, true);
    addrspace_copy_hook_for_test(NULL);
    if (kid) { addrspace_unref(kid); return "a space with lent memory is not copied"; }
    if (g_fc.gaps || !mmu_user_pte_admits(p->as, g_fc.va, true, false)) return "nor is a copy begun";
    if (sys_burrow_attach_lazy_for_proc(p, PAGE_SIZE) <= 0)             return "and nobody waits for one";
    return NULL;
}
void test_fork_copy_refused_before_any_work(void) {
    const char *err = fc_run(NULL, fc_lent);
    TEST_ASSERT(err == NULL, err);
}

// ---------------------------------------------------------------------------
// Its store after the commit may not sleep, so the thread waits before that. Its word is on a
// page the copy has already, where a store in the middle would be missing from the child
// while later ones are in it.
static void fc_exits(void *arg) {
    (void)arg;
    current_thread()->clear_child_tid = g_fc.va;
    thread_exit_self();
}
static bool fc_word_cleared(void) { return fc_word(g_fc.p->as, g_fc.va) == 0 || fc_waiting(); }
static bool fc_cleared(void)      { return fc_word(g_fc.p->as, g_fc.va) == 0; }
static void fc_exit_gap(struct AddrSpace *as) {
    (void)as;
    if (g_fc.gaps++ == 0) {
        ready(g_fc.peer);
        if (!fc_until(fc_word_cleared)) g_fc.error = "the exiting thread neither waits nor clears its word";
        g_fc.slept = fc_waiting();
    }
    g_fc.early = fc_cleared();
}
static const char *fc_exit(struct Proc *p) {
    g_fc.peer = thread_create_with_arg(p, fc_exits, NULL);
    if (!g_fc.peer) return "fixture: a second thread";
    addrspace_copy_hook_for_test(fc_exit_gap);
    struct AddrSpace *kid = addrspace_clone(p->as, true);
    addrspace_copy_hook_for_test(NULL);
    const bool whole = kid && fc_whole(kid, FC_PAGES);
    if (kid) addrspace_unref(kid);
    const bool cleared = fc_until(fc_cleared);
    if (g_fc.error)                return g_fc.error;
    if (!kid || g_fc.gaps < 2)     return "fixture: the space is forked, in pieces";
    if (!g_fc.slept || g_fc.early) return "the thread sleeps until the copy has ended";
    if (!whole)                    return "the child has the word as it was";
    if (!cleared)                  return "and then the word is cleared";
    // Nobody is counted any more, or this would not end.
    kid = addrspace_clone(p->as, true);
    if (!kid) return "and the space can be forked again";
    addrspace_unref(kid);
    return NULL;
}
void test_fork_copy_exit_waits(void) {
    const char *err = fc_run(NULL, fc_exit);
    TEST_ASSERT(err == NULL, err);
}

// ---------------------------------------------------------------------------
// The other way round: the sibling is in the stretch where it may not wait, and touches memory
// at its end, 20 ms after the fork has asked.
static volatile bool g_fc_held, g_fc_asks, g_fc_copied;
static bool fc_asks(void)   { return __atomic_load_n(&g_fc_asks, __ATOMIC_ACQUIRE); }
static bool fc_copied(void) { return __atomic_load_n(&g_fc_copied, __ATOMIC_ACQUIRE); }
// Its state, which who wakes it changes; the rendez it clears itself, when it runs again.
static bool fc_fork_sleeps(void) { return __atomic_load_n(&g_fc.main->state, __ATOMIC_ACQUIRE) == THREAD_SLEEPING; }
static bool fc_holds(struct Proc *p) {
    addrspace_hold_copies(p->as);
    if (current_thread()->death_held) g_fc.error = "a death reaches the thread again after that call";
    __atomic_store_n(&g_fc_held, true, __ATOMIC_RELEASE);
    const bool asked = fc_until(fc_asks);
    struct test_limit until = test_limit(20000000ull);
    while (test_limit_left(&until)) sched();
    const bool none = asked && __atomic_load_n(&p->as->copying, __ATOMIC_ACQUIRE) == NULL && !fc_copied();
    const bool ok   = uaccess_store_u32(g_fc.va, FC_STORED) == 0;
    irq_state_t s;
    for (;;) {                                                  // no tick between the two looks
        if (!fc_until(fc_fork_sleeps)) g_fc.error = "the fork waits for that asleep";
        s = spin_lock_irqsave(NULL);
        if (g_fc.error || fc_fork_sleeps()) break;
        spin_unlock_irqrestore(NULL, s);
    }
    addrspace_let_copies(p->as);
    if (!g_fc.error && !fc_fork_sleeps()) g_fc.error = "and the end of that does not wake it: it looks at a tick";
    spin_unlock_irqrestore(NULL, s);
    if (!fc_until(fc_copied) && !g_fc.error) g_fc.error = "and copies when nobody holds copies off";
    return none && ok;
}
static bool fc_held(void) { return __atomic_load_n(&g_fc_held, __ATOMIC_ACQUIRE); }
static void fc_copies(struct AddrSpace *as) { (void)as; __atomic_store_n(&g_fc_copied, true, __ATOMIC_RELEASE); }
static const char *fc_waits_for_holder(struct Proc *p) {
    g_fc_held = g_fc_asks = g_fc_copied = false;
    g_fc.peer = thread_create_with_arg(p, fc_peer, NULL);
    if (!g_fc.peer) return "fixture: a second thread";
    g_fc.peer->cpu_pinned = true;
    ready_on(0, g_fc.peer);                                     // whose tick ends every nap of the suite
    if (!fc_until(fc_held)) return "fixture: it holds copies off";
    addrspace_copy_hook_for_test(fc_copies);
    __atomic_store_n(&g_fc_asks, true, __ATOMIC_RELEASE);
    struct AddrSpace *kid = addrspace_clone(p->as, true);
    addrspace_copy_hook_for_test(NULL);
    const bool whole = kid && fc_whole(kid, 0);
    if (kid) addrspace_unref(kid);
    if (!fc_until(fc_done)) return "fixture: the sibling ends";
    if (!g_fc.ok)           return "no copy runs while it holds them off, and its store is served";
    if (g_fc.error)         return g_fc.error;
    if (!whole)             return "and the child, copied after that, has the store";
    return NULL;
}
void test_fork_copy_waits_for_who_holds(void) {
    static const struct fc_case c = { "holds", NULL, fc_holds, 0 };
    const char *err = fc_run(&c, fc_waits_for_holder);
    TEST_ASSERT(err == NULL, err);
}

// ---------------------------------------------------------------------------
static bool fc_forks_too(struct Proc *p) {
    struct AddrSpace *kid = addrspace_clone(p->as, true);
    const bool whole = kid && fc_whole(kid, FC_PAGES);
    if (kid) addrspace_unref(kid);
    return whole;
}
void test_fork_copy_two_at_once(void) {
    static const struct fc_case c = { "forks too", NULL, fc_forks_too, FC_PAGES };
    const char *err = fc_run(&c, fc_waits);
    TEST_ASSERT(err == NULL, err);
}

// ---------------------------------------------------------------------------
// A Proc that forks again at once. Who waited for the first copy has the lock before the second
// begins: threads that fork without a pause would keep it waiting for good.
static const char *g_fc_unfair;
static void fc_next_gap(struct AddrSpace *as) {
    (void)as;
    if (g_fc.gaps++ == 0 && (!fc_until(fc_settled) || !fc_done())) g_fc_unfair = "who waited for a copy goes on before the next";
}
static const char *fc_twice(struct Proc *p) {
    g_fc_unfair = NULL;
    g_fc.peer = thread_create_with_arg(p, fc_peer, NULL);
    if (!g_fc.peer) return "fixture: a second thread";
    addrspace_copy_hook_for_test(fc_gap);
    struct AddrSpace *kid = addrspace_clone(p->as, true);
    if (g_fc.gaps == 0) ready(g_fc.peer);
    g_fc.gaps = 0;
    addrspace_copy_hook_for_test(fc_next_gap);
    struct AddrSpace *next = addrspace_clone(p->as, true);
    addrspace_copy_hook_for_test(NULL);
    const bool ended = fc_until(fc_done);
    const bool whole = kid && fc_whole(kid, FC_PAGES), stored = next && fc_whole(next, 0);
    if (kid)  addrspace_unref(kid);
    if (next) addrspace_unref(next);
    if (g_fc.error)         return g_fc.error;
    if (!kid || !next || !g_fc.slept || !g_fc.gaps) return "fixture: two forks, and a sibling that waits for the first";
    if (!ended || !g_fc.ok) return "its store is served";
    if (g_fc_unfair)        return g_fc_unfair;
    if (!whole || !stored)  return "and the second child has it, and not the first";
    return NULL;
}
void test_fork_copy_waits_once(void) {
    static const struct fc_case c = { "stores", NULL, fc_store, 0 };
    const char *err = fc_run(&c, fc_twice);
    TEST_ASSERT(err == NULL, err);
}

// ---------------------------------------------------------------------------
// But a thread that is stopped while it waits keeps no copy off, for the stop may last, and the
// space may be another Proc's too.
static bool fc_parked(void) {
    return __atomic_load_n(&g_fc.peer->rendez_blocked_on, __ATOMIC_ACQUIRE) == &g_fc.peer->debug_rendez;
}
static bool fc_stop(struct Proc *p, bool on) {
    irq_state_t s = proc_table_lock_acquire();
    bool sent = true;
    if (on) sent = proc_debug_stop_deliver(p);
    else    proc_debug_resume(p);
    proc_table_lock_release(s);
    return sent;
}
static bool fc_stops(struct Proc *p) { return fc_stop(p, true) && fc_until(fc_parked) && !fc_done(); }
static const char *fc_stopped(struct Proc *p) {
    g_fc.peer = thread_create_with_arg(p, fc_peer, NULL);
    if (!g_fc.peer) return "fixture: a second thread";
    g_fc.meanwhile = fc_stops;
    addrspace_copy_hook_for_test(fc_gap);
    struct AddrSpace *kid = addrspace_clone(p->as, true);
    addrspace_copy_hook_for_test(NULL);
    if (g_fc.gaps == 0) ready(g_fc.peer);
    const bool parked = fc_parked(), held = p->as->copy_holds != 0;
    struct AddrSpace *next = held ? NULL : addrspace_clone(p->as, true);    // it would not end
    const bool still = fc_parked() && !fc_done();
    (void)fc_stop(p, false);
    const bool ended = fc_until(fc_done);
    const bool forked = next != NULL;
    if (kid)  addrspace_unref(kid);
    if (next) addrspace_unref(next);
    if (g_fc.error)               return g_fc.error;
    if (!kid || !parked)          return "fixture: a sibling stopped while it waits for a copy";
    if (held || !forked)          return "a stopped thread keeps no copy off";
    if (!still)                   return "fixture: it is stopped until then";
    if (!ended || !g_fc.ok)       return "and its store is served when it goes on";
    if (p->as->copy_holds)        return "nobody holds copies off when all of it is over";
    return NULL;
}
void test_fork_copy_a_stopped_waiter(void) {
    static const struct fc_case c = { "stores", NULL, fc_store, FC_PAGES };
    const char *err = fc_run(&c, fc_stopped);
    TEST_ASSERT(err == NULL, err);
}

// One that goes on before the copy has ended looks again, and is then a waiter as any other.
static bool fc_counted(void) { return fc_waiting() && __atomic_load_n(&g_fc.p->as->copy_holds, __ATOMIC_ACQUIRE) == 1u; }
static bool fc_stops_and_goes_on(struct Proc *p) {
    return fc_counted() && fc_stops(p) && p->as->copy_holds == 0 && fc_stop(p, false) && fc_until(fc_counted);
}
static const char *fc_resumed(struct Proc *p) {
    g_fc.meanwhile = fc_stops_and_goes_on;
    return fc_twice(p);
}
void test_fork_copy_a_resumed_waiter(void) {
    static const struct fc_case c = { "stores", NULL, fc_store, 0 };
    const char *err = fc_run(&c, fc_resumed);
    TEST_ASSERT(err == NULL, err);
}

// A stop that comes when the thread is awake again and has no CPU yet: nobody wakes it for that,
// and there is no CPU to kick. It parks at that very tail, holds nothing off, and has not entered
// the handler.
static bool fc_stop_unseen(struct Proc *p) {
    __atomic_store_n(&p->debug_stop_req, 1u, __ATOMIC_RELEASE);
    return true;
}
static bool fc_parked_or_done(void) { return fc_parked() || fc_done(); }
static const char *fc_stop_behind(struct Proc *p) {
    if (!g_fc.c->first(p)) return "fixture: a handler";
    g_fc.peer = thread_create_with_arg(p, fc_peer, NULL);
    if (!g_fc.peer) return "fixture: a second thread";
    g_fc.meanwhile = fc_stop_unseen;
    addrspace_copy_hook_for_test(fc_gap);
    struct AddrSpace *kid = addrspace_clone(p->as, true);
    addrspace_copy_hook_for_test(NULL);
    if (g_fc.gaps == 0) ready(g_fc.peer);
    const bool parked = fc_until(fc_parked_or_done) && fc_parked();
    const bool outside = parked && g_fc_frame->elr == 0x8000u, held = p->as->copy_holds != 0;
    (void)fc_stop(p, false);
    const bool ended = fc_until(fc_done);
    if (kid) addrspace_unref(kid);
    if (g_fc.error)         return g_fc.error;
    if (!kid || !g_fc.slept) return "fixture: a note waits for a copy";
    if (!parked || !outside) return "a stop that comes as the wait ends goes before the handler";
    if (held)               return "a stopped thread keeps no copy off";
    if (!ended || !g_fc.ok) return "and the note is delivered when it goes on";
    if (p->as->copy_holds)  return "nobody holds copies off when all of it is over";
    return NULL;
}
void test_fork_copy_a_stop_behind_the_wait(void) {
    static const struct fc_case c = { "a note", fc_handler, fc_note, FC_PAGES };
    const char *err = fc_run(&c, fc_stop_behind);
    TEST_ASSERT(err == NULL, err);
}

// ---------------------------------------------------------------------------
// Notes, one after another, beside siblings on other CPUs that fork without a pause: the next
// fork is asked for before the last has ended. A note waits for the copy it finds and for no
// other, though its thread lets the lock go between the wait and the frame. Counted by its waits:
// forks go on ending while nobody waits, and the host may take this thread's CPU away there.
// How many of them find a copy that still runs is the machine's affair, so they go on until enough
// have. Where the guest has little CPU they stop sooner, and the test says how many it had.
#define FC_MEETS       400u
#define FC_MEETS_LEAST 100u
#define FC_MEETS_NS    (20ull * 1000ull * 1000ull * 1000ull)
#define FC_KIDS  8u
static struct { volatile bool stop; volatile u32 left, failed; } g_fc_storm;
static void fc_storms(void *arg) {
    struct Proc *p = (struct Proc *)arg;
    while (!__atomic_load_n(&g_fc_storm.stop, __ATOMIC_ACQUIRE)) {
        struct AddrSpace *kid[FC_KIDS];
        for (u32 i = 0; i < FC_KIDS; i++) {
            kid[i] = addrspace_clone(p->as, true);
            if (!kid[i]) __atomic_fetch_add(&g_fc_storm.failed, 1u, __ATOMIC_RELEASE);
        }
        for (u32 i = 0; i < FC_KIDS; i++) if (kid[i]) addrspace_unref(kid[i]);
    }
    __atomic_fetch_sub(&g_fc_storm.left, 1u, __ATOMIC_RELEASE);
    thread_exit_self();
}
static bool fc_calm(void)    { return __atomic_load_n(&g_fc_storm.left, __ATOMIC_ACQUIRE) == 0; }
static bool fc_copying(void) { return __atomic_load_n(&g_fc.p->as->copying, __ATOMIC_ACQUIRE) != NULL; }
static const char *fc_beside_forks(struct Proc *p) {
    struct Thread *me = current_thread();
    const unsigned home = smp_cpu_idx_self(), cpus = smp_cpu_online_count();
    const char *err = NULL;
    g_fc_storm.stop = false;
    g_fc_storm.left = g_fc_storm.failed = 0;
    if (!fc_handler(p)) return "fixture: a handler";
    me->cpu_pinned = true;
    for (unsigned i = 1; i < cpus && i < 3u && !err; i++) {
        struct Thread *t = thread_create_with_arg(p, fc_storms, p);
        if (!t) { err = "fixture: a thread that forks"; break; }
        t->cpu_pinned = true;                       // so its CPU is told of it
        __atomic_fetch_add(&g_fc_storm.left, 1u, __ATOMIC_RELAXED);
        ready_on((home + i) % cpus, t);
    }
    struct test_limit next = test_limit(FC_LONG);
    const u64 from = timer_now_ns();
    u32 met = 0;
    while (met < FC_MEETS && !err) {
        if (met >= FC_MEETS_LEAST && timer_now_ns() - from > FC_MEETS_NS) break;
        if (!test_limit_left(&next)) { err = "fixture: the notes meet copies"; break; }
        if (!fc_until(fc_copying)) { err = "fixture: a fork copies"; break; }
        if (!fc_note(p)) err = "each note is delivered";
        else if (g_fc_note_waits > 1u) err = "a note waits for one copy, however many follow";
        if (g_fc_note_waits != 0) { met++; next = test_limit(FC_LONG); }
        me->in_handler = false;
        me->note_mask  = me->note_saved_mask;
    }
    __atomic_store_n(&g_fc_storm.stop, true, __ATOMIC_RELEASE);
    const bool calm = fc_until(fc_calm);
    me->cpu_pinned = false;
    if (met < FC_MEETS) { uart_putdec(met); uart_puts(" notes met a copy ... "); }
    if (err)                   return err;
    if (!calm)                 return "fixture: the forks end";
    if (g_fc_storm.failed)     return "fixture: every fork is made";
    return p->as->copy_holds ? "nobody holds copies off when all of it is over" : NULL;
}
void test_fork_copy_notes_beside_forks(void) {
    if (smp_cpu_online_count() < 2u) return;        // a fork and a note at one time
    const char *err = fc_run(NULL, fc_beside_forks);
    TEST_ASSERT(err == NULL, err);
}

// ---------------------------------------------------------------------------
// A thread that stores in EL0, two that fork without a pause, one of them in the band above, and
// one that computes, all on one CPU. Its fault is served, and then the store has to run: if a
// fork had the CPU first, or the computing one had it until the next fork, the page would be
// gone again.
#define FC_BESIDE_STORES 8u                                     // forks that find a new one
#define FC_BESIDE_RESTS  4u                                     // served faults for one; two are ordinary
#define FC_BESIDE_LONG   (2u * FC_LONG)                         // forks of 50 ms and more have to fit
#define FC_TEXT         0x10000ull
#define FC_BESIDE_PAGES 8192u                                   // a copy of a millisecond
static const u32 g_fc_storer[] = {
    0x11000421u,                                                // 1: add  w1, w1, #1
    0xb9000001u,                                                //    str  w1, [x0]
    0xb9400402u,                                                //    ldr  w2, [x0, #4]
    0x34ffffa2u,                                                //    cbz  w2, 1b
    0xd2800548u,                                                //    movz x8, #SYS_THREAD_EXIT
    0xd4000001u,                                                //    svc  #0
};
_Static_assert(SYS_THREAD_EXIT == 42, "the number in g_fc_storer");
static struct { u32 failed, word, stores, rests, most; u64 rest, from; volatile bool over; } g_fc_beside;

// As exec maps a program's text, which a fork shares.
static bool fc_text(struct Proc *p) {
    struct Burrow *b = burrow_create_anon(PAGE_SIZE, true);
    if (!b) return false;
    u32 *text = (u32 *)pa_to_kva(page_to_pa(b->pages));
    for (u32 i = 0; i < sizeof(g_fc_storer) / sizeof(u32); i++) text[i] = g_fc_storer[i];
    arch_icache_sync_range(text, PAGE_SIZE);
    const int rc = burrow_map(p, b, FC_TEXT, PAGE_SIZE, VMA_PROT_RX);
    burrow_unref(b);
    return rc == 0;
}
static void fc_fork_beside(struct Proc *p) {
    struct AddrSpace *kid = addrspace_clone(p->as, true);
    if (kid) addrspace_unref(kid);
    else     __atomic_fetch_add(&g_fc_beside.failed, 1u, __ATOMIC_RELAXED);
    spin_lock(&p->as->lock);
    const u32 w = fc_word(p->as, g_fc.va);
    const u64 rest = p->as->copy_rest_until;
    if (w != g_fc_beside.word) {
        g_fc_beside.word  = w;
        g_fc_beside.rests = 0;
        g_fc_beside.stores++;
    } else if (rest != g_fc_beside.rest && ++g_fc_beside.rests > g_fc_beside.most) {
        g_fc_beside.most = g_fc_beside.rests;
    }
    g_fc_beside.rest = rest;
    if (g_fc_beside.stores >= FC_BESIDE_STORES || g_fc_beside.most > FC_BESIDE_RESTS ||
        timer_now_ns() - g_fc_beside.from > FC_BESIDE_LONG) __atomic_store_n(&g_fc_beside.over, true, __ATOMIC_RELEASE);
    spin_unlock(&p->as->lock);
}
static bool fc_beside_over(void) { return __atomic_load_n(&g_fc_beside.over, __ATOMIC_ACQUIRE); }
static bool fc_stores(void)     { return fc_word(g_fc.p->as, g_fc.va) > 1u; }
static bool fc_alone(void)      { return __atomic_load_n(&g_fc.p->thread_count, __ATOMIC_ACQUIRE) == 1; }
static void fc_outranks(void *arg) {
    while (!fc_beside_over()) fc_fork_beside((struct Proc *)arg);
    thread_exit_self();
}
static void fc_computes(void *arg) {
    (void)arg;
    while (!fc_beside_over()) { }
    thread_exit_self();
}
static const char *fc_store_among(struct Proc *p) {
    struct Thread *me = current_thread();
    const unsigned home = smp_cpu_idx_self();
    for (size_t i = 0; i < sizeof(g_fc_beside); i++) ((u8 *)&g_fc_beside)[i] = 0;
    const s64 more = sys_burrow_attach_lazy_for_proc(p, (u64)FC_BESIDE_PAGES * PAGE_SIZE);
    if (more <= 0) return "fixture: memory";
    for (u32 i = 0; i < FC_BESIDE_PAGES; i++)
        if (uaccess_store_u32((u64)more + (u64)i * PAGE_SIZE, i) != 0) return "fixture: pages";
    if (!fc_text(p)) return "fixture: code";
    struct Thread *storer = thread_create_user(p, FC_TEXT, 0, g_fc.va, 0), *above = thread_create_with_arg(p, fc_outranks, p);
    struct Thread *busy = thread_create_with_arg(p, fc_computes, NULL);
    if (!storer || !above || !busy) return "fixture: three threads";
    me->cpu_pinned = storer->cpu_pinned = above->cpu_pinned = busy->cpu_pinned = true;
    above->band = SCHED_BAND_INTERACTIVE;
    ready_on(home, storer);
    const bool stores = fc_until(fc_stores);
    g_fc_beside.from = timer_now_ns();
    ready_on(home, busy);
    ready_on(home, above);
    while (!fc_beside_over()) fc_fork_beside(p);
    const bool told = uaccess_store_u32(g_fc.va + 4u, 1u) == 0, alone = fc_until(fc_alone);
    me->cpu_pinned = false;
    if (!stores)             return "fixture: it stores";
    if (!told || !alone)     return "fixture: the threads end";
    if (g_fc_beside.failed)  return "fixture: every fork is made";
    if (g_fc_beside.most > FC_BESIDE_RESTS)    return "a page that is served is stored to";
    if (g_fc_beside.stores < FC_BESIDE_STORES) return "a store is made, however many forks follow";
    return p->as->copy_holds ? "nobody holds copies off when all of it is over" : NULL;
}
void test_fork_copy_a_store_among_forks(void) {
    const char *err = fc_run(NULL, fc_store_among);
    TEST_ASSERT(err == NULL, err);
}

// ---------------------------------------------------------------------------
// The fault says so, and the next copy keeps to it, whoever asks for one. Its first piece has
// ended when the hook looks, so the rest here is longer than any piece takes.
#define FC_REST 50000000ull
static void fc_begun(struct AddrSpace *as) {
    if (g_fc.gaps++ == 0 && timer_now_ns() < as->copy_rest_until) g_fc_unfair = "no copy begins until the space has rested";
}
static const char *fc_rests(struct Proc *p) {
    const char *err = fc_twice(p);
    if (err) return err;
    if (p->as->copy_rest_until == 0) return "the space rests after a page fault that waited";
    for (u32 i = 0; i < 2u; i++) {
        spin_lock(&p->as->lock);
        p->as->copy_rest_until = timer_now_ns() + FC_REST;
        spin_unlock(&p->as->lock);
        g_fc.gaps = 0;
        addrspace_copy_hook_for_test(fc_begun);
        struct AddrSpace *kid = addrspace_clone(p->as, true);
        addrspace_copy_hook_for_test(NULL);
        if (!kid || g_fc.gaps == 0) return "fixture: a fork in pieces";
        addrspace_unref(kid);
    }
    return g_fc_unfair;
}
void test_fork_copy_a_rest_after_a_fault(void) {
    static const struct fc_case c = { "stores", NULL, fc_store, 0 };
    const char *err = fc_run(&c, fc_rests);
    TEST_ASSERT(err == NULL, err);
}

// ---------------------------------------------------------------------------
// Three threads ask in the middle of a copy, one after another, and the thread that copies asks
// again as soon as it has its child.
#define FC_ASKERS 3u
static struct {
    struct Thread *t[FC_ASKERS], *order[FC_ASKERS + 2u];        // who asks; whose copies ran
    u32            asked, copies, failed;
    volatile u32   left;
} g_fc_turns;
static bool fc_asked(void) { return addrspace_turns_for_test(g_fc.p->as) == g_fc_turns.asked + 1u; }
static bool fc_served(void) { return __atomic_load_n(&g_fc_turns.left, __ATOMIC_ACQUIRE) == 0; }
static void fc_one_copy(struct AddrSpace *as) {
    (void)as;
    const u32 n = g_fc_turns.copies;
    if (n > 0 && g_fc_turns.order[n - 1u] == current_thread()) return;
    if (n < FC_ASKERS + 2u) g_fc_turns.order[n] = current_thread();
    g_fc_turns.copies++;
    while (n == 0 && g_fc_turns.asked < FC_ASKERS && !g_fc.error) {
        ready(g_fc_turns.t[g_fc_turns.asked++]);
        if (!fc_until(fc_asked)) g_fc.error = "fixture: a fork waits for its turn";
    }
}
static void fc_asks_once(void *arg) {
    struct AddrSpace *kid = addrspace_clone(((struct Proc *)arg)->as, true);
    if (kid) addrspace_unref(kid);
    else     __atomic_fetch_add(&g_fc_turns.failed, 1u, __ATOMIC_RELAXED);
    __atomic_fetch_sub(&g_fc_turns.left, 1u, __ATOMIC_RELEASE);
    thread_exit_self();
}
static const char *fc_turns(struct Proc *p) {
    for (size_t i = 0; i < sizeof(g_fc_turns); i++) ((u8 *)&g_fc_turns)[i] = 0;
    for (u32 i = 0; i < FC_ASKERS; i++)
        if (!(g_fc_turns.t[i] = thread_create_with_arg(p, fc_asks_once, p))) return "fixture: three threads";
    g_fc_turns.left = FC_ASKERS;
    addrspace_copy_hook_for_test(fc_one_copy);
    struct AddrSpace *kid = addrspace_clone(p->as, true), *next = addrspace_clone(p->as, true);
    while (g_fc_turns.asked < FC_ASKERS) ready(g_fc_turns.t[g_fc_turns.asked++]);       // they have to end
    const bool served = fc_until(fc_served);
    addrspace_copy_hook_for_test(NULL);
    const bool both = kid && next;
    if (kid)  addrspace_unref(kid);
    if (next) addrspace_unref(next);
    if (g_fc.error)                             return g_fc.error;
    if (!served || !both || g_fc_turns.failed)  return "each of the forks has its child";
    if (g_fc_turns.copies != FC_ASKERS + 2u)    return "and one copy after another";
    for (u32 i = 0; i < FC_ASKERS; i++)
        if (g_fc_turns.order[i + 1u] != g_fc_turns.t[i]) return "in the order they asked";
    return g_fc_turns.order[FC_ASKERS + 1u] == g_fc.main ? NULL : "and who asks again is behind them";
}
void test_fork_copy_forks_take_turns(void) {
    const char *err = fc_run(NULL, fc_turns);
    TEST_ASSERT(err == NULL, err);
}

// ---------------------------------------------------------------------------
// A second Proc on the same space, as a vfork makes one, whose thread is to die while it waits.
static struct Proc *volatile g_fc_other;
static volatile bool g_fc_go;
static volatile s64  g_fc_answer;
static bool fc_went(void)  { return __atomic_load_n(&g_fc_go, __ATOMIC_ACQUIRE); }
static bool fc_there(void) { return __atomic_load_n(&g_fc_other, __ATOMIC_ACQUIRE) != NULL; }
static void fc_dying_entry(void *arg) {
    (void)arg;
    struct Proc *q = current_thread()->proc;
    __atomic_store_n(&g_fc_other, q, __ATOMIC_RELEASE);
    if (fc_until(fc_went)) g_fc_answer = sys_burrow_attach_lazy_for_proc(q, PAGE_SIZE);
    __atomic_store_n(&g_fc.done, true, __ATOMIC_RELEASE);
    exits("ok");
}
static void fc_kills_it(struct AddrSpace *as) {
    (void)as;
    if (g_fc.gaps++) return;
    __atomic_store_n(&g_fc_go, true, __ATOMIC_RELEASE);
    if (!fc_until(fc_waiting)) { g_fc.error = "fixture: a thread of another Proc waits"; return; }
    proc_group_terminate(g_fc_other, 0, "killed");
    g_fc.early = fc_until(fc_done);
}
static const char *fc_dying(struct Proc *p) {
    g_fc_other  = NULL;
    g_fc_go     = false;
    g_fc_answer = 1;
    int pid = rfork(RFPROC | RFMEM, fc_dying_entry, NULL), status = -1;
    if (pid <= 0 || !fc_until(fc_there)) return "fixture: a second Proc on the space";
    const u32 maps = fc_mappings(p->as);
    addrspace_copy_hook_for_test(fc_kills_it);
    struct AddrSpace *kid = addrspace_clone(p->as, true);
    addrspace_copy_hook_for_test(NULL);
    __atomic_store_n(&g_fc_go, true, __ATOMIC_RELEASE);
    const bool whole = kid && fc_whole(kid, FC_PAGES);
    if (kid) addrspace_unref(kid);
    if (wait_pid_for(pid, 0, &status) != pid) return "fixture: the second Proc ends";
    if (g_fc.error)         return g_fc.error;
    if (!whole)             return "the copy goes on to its end";
    if (!g_fc.early)        return "the thread does not wait for that";
    if (g_fc_answer >= 0 || fc_mappings(p->as) != maps) return "and has changed nothing";
    return NULL;
}
void test_fork_copy_dying_waiter(void) {
    const char *err = fc_run(NULL, fc_dying);
    TEST_ASSERT(err == NULL, err);
}

// ---------------------------------------------------------------------------
// The first of two forks waits for who holds copies off, and is stopped there, or killed. It is
// another Proc's, and the one behind it does not wait for what becomes of that.
static bool g_fc_killed;
static void fc_forking_entry(void *arg) {
    (void)arg;
    struct Proc *q = current_thread()->proc;
    __atomic_store_n(&g_fc_other, q, __ATOMIC_RELEASE);
    struct AddrSpace *kid = fc_until(fc_went) ? addrspace_clone(q->as, true) : NULL;
    if (kid) addrspace_unref(kid);
    __atomic_store_n(&g_fc_answer, kid != NULL, __ATOMIC_RELEASE);
    exits("ok");
}
static bool fc_one_asks(void) { return addrspace_turns_for_test(g_fc.p->as) == 1u; }
static bool fc_two_ask(void)  { return addrspace_turns_for_test(g_fc.p->as) == 2u; }
static bool fc_answered(void) { return __atomic_load_n(&g_fc_answer, __ATOMIC_ACQUIRE) != -1; }
static const char *fc_turn_given_back(struct Proc *p) {
    g_fc_other  = NULL;
    g_fc_go     = false;
    g_fc_answer = -1;
    int pid = rfork(RFPROC | RFMEM, fc_forking_entry, NULL), status = -1;
    if (pid <= 0 || !fc_until(fc_there)) return "fixture: a second Proc on the space";
    g_fc.peer = thread_create_with_arg(p, fc_peer, NULL);
    if (!g_fc.peer) return "fixture: a second thread";
    addrspace_hold_copies(p->as);
    __atomic_store_n(&g_fc_go, true, __ATOMIC_RELEASE);
    bool placed = fc_until(fc_one_asks);
    ready(g_fc.peer);
    placed = fc_until(fc_two_ask) && placed;
    if (g_fc_killed) proc_group_terminate(g_fc_other, 0, "killed");
    else             placed = fc_stop(g_fc_other, true) && placed;
    const bool given = fc_until(fc_one_asks);
    addrspace_let_copies(p->as);
    const bool next = fc_until(fc_done), still = g_fc_killed || !fc_answered();
    if (!g_fc_killed) (void)fc_stop(g_fc_other, false);
    const bool ended = wait_pid_for(pid, 0, &status) == pid;
    if (!placed)            return "fixture: two forks wait, and the first is stopped or killed";
    if (!given)             return "it gives its turn back";
    if (!next || !g_fc.ok)  return "and the next one's comes";
    if (!still || !ended)   return "fixture: it is stopped until then, and its Proc ends";
    if (g_fc_answer != (g_fc_killed ? 0 : 1)) return "a stopped fork is made when it goes on, and a killed one is not";
    return p->as->copy_turns ? "nobody waits for a turn when all of it is over" : NULL;
}
void test_fork_copy_a_stopped_fork(void) {
    static const struct fc_case c = { "forks too", NULL, fc_forks_too, FC_PAGES };
    for (u32 i = 0; i < 2u; i++) {
        g_fc_killed = i == 1u;
        const char *err = fc_run(&c, fc_turn_given_back);
        TEST_ASSERT(err == NULL, err);
    }
}

// ---------------------------------------------------------------------------
// A fork finds nothing on its way out, and waits for who holds copies off. In that time an unmap of
// three pieces begins, and stands after its first until a copy runs. So the fork has to look for
// that again. It may do so, and give back the rest, before the hold has ended.
static u64  g_fc_goes;
static bool g_fc_let;
static bool fc_leaves(struct AddrSpace *as) {
    bool any = false;
    spin_lock(&as->lock);
    for (struct vma_gone *g = as->leaving; g; g = g->next) any |= g->leaving != NULL;
    spin_unlock(&as->lock);
    return any;
}
static void fc_lets_it_copy(struct AddrSpace *as, u64 at) {
    if (at || current_thread() != g_fc.peer || g_fc_let) return;
    g_fc_let = true;
    addrspace_let_copies(as);
    if (!fc_until(fc_copied)) g_fc.error = "the fork copies";
}
static bool fc_first_sleeps(void) { return fc_one_asks() && fc_fork_sleeps(); }
static bool fc_unmaps_meanwhile(struct Proc *p) {
    addrspace_hold_copies(p->as);
    __atomic_store_n(&g_fc_held, true, __ATOMIC_RELEASE);
    const bool asleep = fc_until(fc_first_sleeps);
    burrow_piece_pause_hook_for_test(fc_lets_it_copy);
    const bool gone = sys_burrow_detach_for_proc(p, g_fc_goes, FC_LEN) == 0;
    burrow_piece_pause_hook_for_test(NULL);
    if (!g_fc_let) addrspace_let_copies(p->as);
    return asleep && gone;
}
static void fc_none_leaves(struct AddrSpace *as) {
    if (g_fc.gaps++ == 0 && fc_leaves(as)) g_fc.error = "no copy begins while something is on its way out";
    __atomic_store_n(&g_fc_copied, true, __ATOMIC_RELEASE);
}
static const char *fc_looks_again(struct Proc *p) {
    const s64 goes = sys_burrow_attach_lazy_for_proc(p, FC_LEN);
    for (u32 i = 0; goes > 0 && i < FC_PAGES; i++)
        if (uaccess_store_u32((u64)goes + i * PAGE_SIZE, 1u) != 0) return "fixture: pages";
    g_fc_goes = (u64)goes;
    g_fc_held = g_fc_copied = g_fc_let = false;
    g_fc.peer = thread_create_with_arg(p, fc_peer, NULL);
    if (goes <= 0 || !g_fc.peer) return "fixture: 600 more pages, and a second thread";
    ready(g_fc.peer);
    if (!fc_until(fc_held)) return "fixture: it holds copies off";
    addrspace_copy_hook_for_test(fc_none_leaves);
    struct AddrSpace *kid = addrspace_clone(p->as, true);
    addrspace_copy_hook_for_test(NULL);
    const bool whole = kid && fc_whole(kid, FC_PAGES) && !vma_lookup_in(kid, g_fc_goes);
    if (kid) addrspace_unref(kid);
    if (!fc_until(fc_done))     return "fixture: the sibling ends";
    if (g_fc.error)             return g_fc.error;
    if (!g_fc.ok || !g_fc_let)  return "fixture: an unmap in pieces, begun while the fork sleeps";
    return whole ? NULL : "and the child has what stays, and nothing of what leaves";
}
void test_fork_copy_looks_again_at_what_leaves(void) {
    static const struct fc_case c = { "unmaps", NULL, fc_unmaps_meanwhile, FC_PAGES };
    const char *err = fc_run(&c, fc_looks_again);
    TEST_ASSERT(err == NULL, err);
}

// ---------------------------------------------------------------------------
// The same Proc is killed and its thread has a word to clear. It dies on its way back to EL0,
// where interrupts are masked, and the store waits for the other Proc's fork, which is as long
// as the other's memory. So that wait is a sleep, whether the kill comes before it or in it.
static bool g_fc_killed_first;
static void fc_dies_with_a_word(void *arg) {
    (void)arg;
    current_thread()->clear_child_tid = g_fc.va;
    __atomic_store_n(&g_fc_other, current_thread()->proc, __ATOMIC_RELEASE);
    (void)fc_until(fc_went);
    (void)spin_lock_irqsave(NULL);
    thread_exit_self();
}
static bool fc_exits_asleep(void) {
    const struct Thread *t = __atomic_load_n(&g_fc_other, __ATOMIC_ACQUIRE)->threads;
    return fc_waiting() && t && __atomic_load_n(&t->rendez_blocked_on, __ATOMIC_ACQUIRE) != NULL;
}
static void fc_kills_the_exiting(struct AddrSpace *as) {
    (void)as;
    if (g_fc.gaps++ == 0) {
        if (g_fc_killed_first) proc_group_terminate(g_fc_other, 0, "killed");
        __atomic_store_n(&g_fc_go, true, __ATOMIC_RELEASE);
        if (!fc_until(fc_exits_asleep)) g_fc.error = "the thread to die waits for the copy, asleep";
        if (!g_fc_killed_first) proc_group_terminate(g_fc_other, 0, "killed");
        for (u32 i = 0; i < 100u; i++) sched();
        if (!g_fc.error && !fc_exits_asleep()) g_fc.error = "and no death ends that wait";
    }
    g_fc.early = fc_cleared();
}
static const char *fc_exit_killed(struct Proc *p) {
    g_fc_other  = NULL;
    g_fc_go     = false;
    int pid = rfork(RFPROC | RFMEM, fc_dies_with_a_word, NULL), status = -1;
    if (pid <= 0 || !fc_until(fc_there)) return "fixture: a second Proc on the space";
    addrspace_copy_hook_for_test(fc_kills_the_exiting);
    struct AddrSpace *kid = addrspace_clone(p->as, true);
    addrspace_copy_hook_for_test(NULL);
    __atomic_store_n(&g_fc_go, true, __ATOMIC_RELEASE);
    const bool whole = kid && fc_whole(kid, FC_PAGES);
    if (kid) addrspace_unref(kid);
    if (wait_pid_for(pid, 0, &status) != pid) return "fixture: the second Proc ends";
    if (g_fc.error)               return g_fc.error;
    if (!whole || g_fc.gaps < 2)  return "the child has the word as it was";
    if (g_fc.early)               return "which is cleared when the copy has ended";
    if (!fc_cleared())            return "and it is";
    return NULL;
}
void test_fork_copy_exit_waits_when_killed(void) {
    for (u32 i = 0; i < 2u; i++) {
        g_fc_killed_first = i == 0;
        const char *err = fc_run(NULL, fc_exit_killed);
        TEST_ASSERT(err == NULL, err);
    }
}

// ---------------------------------------------------------------------------
// The walk at the end is as long as the mappings are many, and the fork's thread may be told to
// die in the middle of it. The child is there by then and holds the pages: a parent whose
// mappings are flagged in part would write into it.
#define FC_MANY 600u
static void fc_told_to_die(struct AddrSpace *as) {
    if (vma_lookup_in(as, g_fc.va)->flags & VMA_FLAG_COW) {
        g_fc.gaps++;
        __atomic_store_n(&g_fc.p->group_exit_msg, "killed", __ATOMIC_RELEASE);
    }
}
static const char *fc_dies_late(struct Proc *p) {
    for (u32 i = 0; i < FC_MANY; i++)
        if (sys_burrow_reserve_for_proc(p, PAGE_SIZE, i % 2 ? BURROW_PROT_READ : BURROW_PROT_READ | BURROW_PROT_WRITE, 0) <= 0)
            return "fixture: 600 mappings more";
    const u32 maps = fc_mappings(p->as);
    addrspace_copy_hook_for_test(fc_told_to_die);
    struct AddrSpace *kid = addrspace_clone(p->as, true);
    addrspace_copy_hook_for_test(NULL);
    __atomic_store_n(&p->group_exit_msg, NULL, __ATOMIC_RELEASE);
    const bool whole = kid && fc_whole(kid, FC_PAGES) && fc_mappings(kid) == maps;
    u32 flagged = 0, parked = 0;
    for (struct Vma *v = p->as->vmas; v; v = v->next) {
        flagged += (v->flags & VMA_FLAG_COW) != 0;
        parked  += v->burrow && v->burrow->clone_cursor;
    }
    if (kid) addrspace_unref(kid);
    if (maps < FC_MANY || g_fc.gaps == 0) return "fixture: told to die in the last walk";
    if (!whole)                           return "the child is whole";
    if (flagged != maps)                  return "and every mapping of the parent is copy-on-write";
    if (parked)                           return "and names no clone";
    return NULL;
}
void test_fork_copy_dying_at_the_end(void) {
    const char *err = fc_run(NULL, fc_dies_late);
    TEST_ASSERT(err == NULL, err);
}
