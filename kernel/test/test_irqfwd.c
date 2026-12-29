// IRQ forwarding tests (P4-G).
//
// Verifies the kernel-internal kobj_irq_create/wait/destroy lifecycle
// + the GIC dispatch hook. Tests use SGI 1 (IPI_IRQFWD_TEST) as the
// fire source — software-triggered via gic_send_ipi(self, ...) so we
// don't need a real hardware device.

#include "test.h"

#include <thylacine/irqfwd.h>
#include <thylacine/smp.h>
#include <thylacine/types.h>

#include "../../arch/arm64/early.h"
#include "../../arch/arm64/gic.h"
#include "../../arch/arm64/rtc.h"
#include "../../arch/arm64/timer.h"   // F-A1 (C): timer_now_ns for the timeout test

// Synthetic tests select an unclaimed, non-firmware, non-MSI SPI.
#include <thylacine/dtb.h>
#include "../../arch/arm64/gic_msi.h"
#include "../../arch/arm64/mmio.h"
#include <thylacine/errno.h>
#include <thylacine/mmio_handle.h>
#include <thylacine/poll.h>
#include <thylacine/sched.h>
static bool irq_test_name(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}
static bool firmware_mentions_spi(u32 intid) {
    // Conservatively reject every matching cell in routing properties; this
    // also rejects accidental matches in flags/phandles, which is harmless for
    // a test allocator. No controller-specific routing may be overwritten.
    u32 nodes[64], cursors[64];
    u32 depth = 0; nodes[0] = DTB_NODE_ROOT; cursors[0] = 0;
    for (;;) {
        struct dtb_node_entry e;
        if (!dtb_node_iter(nodes[depth], &cursors[depth], &e)) {
            if (!depth) return false;
            depth--; continue;
        }
        if (e.is_node) {
            if (depth == 63) return true;
            depth++; nodes[depth] = e.off; cursors[depth] = 0;
        } else if (irq_test_name(e.name, "interrupts") ||
                   irq_test_name(e.name, "interrupts-extended") ||
                   irq_test_name(e.name, "interrupt-map")) {
            if (e.datalen % 4) return true;
            for (u32 off = 0; off < e.datalen; off += 4) {
                const u8 *b = e.data + off;
                u32 cell = (u32)b[0] << 24 | (u32)b[1] << 16 | (u32)b[2] << 8 | b[3];
                if (cell == intid || cell == intid - 32) return true;
            }
        }
    }
}
u32 test_irq_choose_spi(void) {
    for (u32 id = gic_max_intid(); id >= 32; id--) {
        if (!gic_msi_reserved(id) && !kobj_irq_intid_claimed(id) &&
            !gic_intid_enabled(id) && !firmware_mentions_spi(id)) return id;
    }
    return 0xffffffffu;
}

// =============================================================================
// Helpers.
// =============================================================================

// Simple busy-wait via the timer counter. We use this instead of
// timer_busy_wait_ticks because we want sub-tick resolution for the
// "did the SGI deliver?" check after sending.
static void busy_spin_loops(unsigned n) {
    for (unsigned i = 0; i < n; i++) {
        __asm__ __volatile__("yield" ::: "memory");
    }
}

// =============================================================================
// Tests.
// =============================================================================

void test_irqfwd_create_destroy(void) {
    u64 before = kobj_irq_live_count();

    struct KObj_IRQ *k = kobj_irq_create(IPI_IRQFWD_TEST, NULL);
    TEST_ASSERT(k != NULL, "kobj_irq_create(SGI 1) succeeds");

    TEST_EXPECT_EQ(kobj_irq_live_count(), before + 1,
                   "live count incremented");
    TEST_EXPECT_EQ(k->intid, (u32)IPI_IRQFWD_TEST, "intid recorded");
    TEST_EXPECT_EQ(k->ref, 1, "fresh ref=1");

    kobj_irq_destroy(k);
    TEST_EXPECT_EQ(kobj_irq_live_count(), before,
                   "live count restored after destroy");
}

void test_irqfwd_refcount_lifecycle(void) {
    u64 before = kobj_irq_live_count();

    struct KObj_IRQ *k = kobj_irq_create(IPI_IRQFWD_TEST, NULL);
    TEST_ASSERT(k != NULL, "create OK");

    kobj_irq_ref(k);
    TEST_EXPECT_EQ(k->ref, 2, "ref=2 after ref");
    TEST_EXPECT_EQ(kobj_irq_live_count(), before + 1,
                   "live count unchanged on ref");

    kobj_irq_unref(k);
    TEST_EXPECT_EQ(k->ref, 1, "ref=1 after first unref");
    TEST_EXPECT_EQ(kobj_irq_live_count(), before + 1,
                   "live count unchanged while ref > 0");

    kobj_irq_unref(k);
    TEST_EXPECT_EQ(kobj_irq_live_count(), before,
                   "live count drops on last unref");
}

void test_irqfwd_wait_wakes_on_sgi(void) {
    u64 fires_before = kobj_irq_total_fires();

    struct KObj_IRQ *k = kobj_irq_create(IPI_IRQFWD_TEST, NULL);
    TEST_ASSERT(k != NULL, "create OK");

    // Send SGI to self. The IRQ may fire before or after kobj_irq_wait
    // enters sleep — both paths are correct: pending_count is
    // incremented either way + sleep's cond catches the early-fire
    // case immediately.
    unsigned self = smp_cpu_idx_self();
    bool sent = gic_send_ipi(self, IPI_IRQFWD_TEST);
    TEST_ASSERT(sent, "gic_send_ipi(self, SGI 1) accepted");

    // Allow the SGI a few cycles to deliver before we hit kobj_irq_wait.
    // This isn't required for correctness (the cond loop handles
    // already-pending), but tightens timing for early-fire path.
    busy_spin_loops(50);

    u32 count = kobj_irq_wait(k);
    TEST_ASSERT(count >= 1, "wait returns at least 1 pending IRQ");

    TEST_ASSERT(kobj_irq_total_fires() >= fires_before + 1,
                "global fire counter incremented");

    kobj_irq_destroy(k);
}

void test_irqfwd_collapses_concurrent_fires(void) {
    struct KObj_IRQ *k = kobj_irq_create(IPI_IRQFWD_TEST, NULL);
    TEST_ASSERT(k != NULL, "create OK");

    // Send 3 IPIs in quick succession before waiting. The GIC may
    // collapse them at the redistributor level (SGI is edge-triggered;
    // re-sending while already pending may be coalesced). The kernel-
    // side counter tracks ACTUAL dispatch invocations.
    unsigned self = smp_cpu_idx_self();
    for (int i = 0; i < 3; i++) {
        gic_send_ipi(self, IPI_IRQFWD_TEST);
        busy_spin_loops(20);
    }
    busy_spin_loops(100);

    u32 count = kobj_irq_wait(k);
    // We can't guarantee exactly 3 fires due to GIC SGI coalescing, but
    // at least 1 must be observed (the IRQ delivered AT LEAST once).
    TEST_ASSERT(count >= 1, "at least 1 IRQ collapsed into wait");

    kobj_irq_destroy(k);
}

// RW-7 R1-F1: the KObj_IRQ Rendez is single-waiter -- sleep() extincts the
// kernel on a 2nd concurrent sleeper. The handle is shared across a multi-
// thread Proc's peer Threads, so kobj_irq_wait must REFUSE a 2nd concurrent
// waiter (return KOBJ_IRQ_WAIT_BUSY) rather than reach sleep(). A real first
// waiter is asleep inside sleep() and cannot be driven from this single-
// threaded test, so we simulate it by setting `waiting` directly: the guard
// is the same lock-protected check either way. Pre-fix, this path reached
// sleep() and extincted.
void test_irqfwd_second_waiter_refused(void) {
    struct KObj_IRQ *k = kobj_irq_create(IPI_IRQFWD_TEST, NULL);
    TEST_ASSERT(k != NULL, "create OK");

    k->waiting = true;          // a peer Thread "already holds" the waiter slot
    u32 r = kobj_irq_wait(k);
    TEST_EXPECT_EQ(r, (u32)KOBJ_IRQ_WAIT_BUSY,
                   "2nd concurrent waiter refused with BUSY (no extinction)");
    TEST_ASSERT(k->waiting, "the busy path leaves the first waiter's slot held");

    k->waiting = false;         // release the simulated slot before teardown
    kobj_irq_destroy(k);
}

// F-A1: the LEVEL mask+ack cycle. A level SPI (virtio-PCI INTx) must be MASKED
// by kobj_irq_dispatch (so a still-asserted line does not storm after EOI) and
// UNMASKED by the next kobj_irq_wait (re-arm) -- so a re-assertion arriving
// while masked re-fires on the next wait instead of being lost (the F-A1
// overlap). Force the level state kobj_irq_create builds for a PCI INTx line.
void test_irqfwd_level_mask_ack(void) {
    u32 intid = test_irq_choose_spi();
    TEST_ASSERT(intid != 0xffffffffu, "topology needs a synthetic test SPI");
    struct KObj_IRQ *k = kobj_irq_create(intid, NULL);
    TEST_ASSERT(k != NULL, "kobj_irq_create(selected SPI) succeeds");
    gic_set_spi_level_triggered(intid);
    k->level = true;
    TEST_ASSERT(gic_intid_enabled(intid),
                "SPI enabled after create");

    // Race-free: pend WHILE DISABLED so the assertion stays latched until the
    // wait's entry re-arm delivers it (test_irq_probe's pend-before-enable
    // pattern) -- otherwise an immediate delivery would run dispatch (and its
    // mask) BEFORE the wait's unmask, and the wait would then re-enable the
    // line, hiding the mask.
    gic_disable_irq(intid);
    TEST_ASSERT(!gic_intid_enabled(intid),
                "disabled before the latched pend");
    (void)gic_set_pending_spi(intid);

    // Wait: entry unmasks -> the latched pending delivers -> dispatch masks the
    // level line + counts -> the wait returns. A guard so a broken re-arm
    // fails via timeout (count 0), never a suite hang.
    u32 c1 = kobj_irq_wait_timed(k, TEST_YIELD_BUDGET_NS);
    TEST_ASSERT(c1 >= 1, "level IRQ delivered on re-arm");
    TEST_ASSERT(!gic_intid_enabled(intid),
                "LEVEL line MASKED by dispatch (mask+ack) -- the discriminator");

    // Re-assert while masked, then wait: the unmask on re-entry re-fires the
    // latched assertion -- it is NOT lost (the property edge-forcing dropped).
    (void)gic_set_pending_spi(intid);
    u32 c2 = kobj_irq_wait_timed(k, TEST_YIELD_BUDGET_NS);
    TEST_ASSERT(c2 >= 1, "level IRQ re-fires after a re-assertion (unmask on re-wait)");
    TEST_ASSERT(!gic_intid_enabled(intid),
                "masked again after the re-fire");

    kobj_irq_destroy(k);   // gic_disable_irq + release the claim
}

// A level line is opened by whoever finds nothing counted, WAIT or poll, and by nobody else. One
// that a WAIT opened over a count fired again for a cause that nobody had seen to yet; and one
// that no poll opened never fired again for a driver that polls and takes its count with a WAIT.
void test_irqfwd_level_line_opens_over_nothing(void) {
    const u32 intid = test_irq_choose_spi();
    TEST_ASSERT(intid != 0xffffffffu, "topology needs a synthetic test SPI");
    struct KObj_IRQ *const k = kobj_irq_create(intid, NULL);
    TEST_ASSERT(k != NULL, "kobj_irq_create(selected SPI) succeeds");
    gic_set_spi_level_triggered(intid);
    k->level = true;

    // It fires before the WAIT, and the device goes on asking.
    irqfwd_test_dispatch(intid, NULL);
    const bool masked = !gic_intid_enabled(intid);
    const short ready = kobj_irq_poll(k, POLLIN, NULL);
    const bool polled_masked = !gic_intid_enabled(intid);
    const u32 first = kobj_irq_wait_timed(k, 1000000ull);
    const bool waited_masked = !gic_intid_enabled(intid);

    // It asks again while it is masked; the driver polls next.
    (void)gic_set_pending_spi(intid);
    short again = 0;
    struct test_limit since = test_limit(TEST_YIELD_BUDGET_NS);
    while (!(again & POLLIN) && test_limit_left(&since)) again = kobj_irq_poll(k, POLLIN, NULL);
    const u32 second = kobj_irq_wait_timed(k, 1000000ull);
    const bool then_masked = !gic_intid_enabled(intid);

    // Nothing more comes: a WAIT opens it and leaves it so.
    const u32 none = kobj_irq_wait_timed(k, 1000000ull);
    const bool open = gic_intid_enabled(intid);
    kobj_irq_destroy(k);

    TEST_ASSERT(masked, "premise: a fire masks the line");
    TEST_EXPECT_EQ((s64)ready, (s64)POLLIN, "a poll does not see the fire");
    TEST_ASSERT(polled_masked, "a poll that found a count opened the line");
    TEST_EXPECT_EQ(first, 1u, "one fire is not one count");
    TEST_ASSERT(waited_masked, "a WAIT that found a count opened the line");
    TEST_ASSERT((again & POLLIN) != 0, "the second fire never came to a driver that polls");
    TEST_EXPECT_EQ(second, 1u, "the second fire is not one count");
    TEST_ASSERT(then_masked, "the line is open behind the second one");
    TEST_EXPECT_EQ(none, 0u, "a third fire came from nothing");
    TEST_ASSERT(open, "a WAIT that found nothing left the line masked");
}

// A line is a level or an edge as the device tree says, and the distributor has it so: of a
// driver's, one of each kind that the tree has, set to the other before; and of the kernel's own.
void test_irqfwd_line_as_the_tree_says(void) {
    u32 seen[2] = { 0, 0 }, wrong = 0, own = 0, id;
    bool level;
    for (id = GIC_SPI_MIN; id <= gic_max_intid() && !(seen[0] && seen[1]); id++) {
        const enum dtb_line line = dtb_line_of(gic_node(), id);
        if ((line != DTB_LINE_LEVEL && line != DTB_LINE_EDGE) || seen[line == DTB_LINE_LEVEL] ||
            gic_msi_reserved(id) || kobj_irq_intid_claimed(id) || gic_intid_enabled(id)) continue;
        if (line == DTB_LINE_LEVEL) gic_set_spi_edge_triggered(id);
        else gic_set_spi_level_triggered(id);
        wrong += gic_spi_is_level(id) == (line == DTB_LINE_LEVEL);
        struct KObj_IRQ *const k = kobj_irq_create(id, NULL);
        if (!k) { gic_set_spi_level_triggered(id); continue; }      // a PCI function's
        wrong += gic_spi_is_level(id) != (line == DTB_LINE_LEVEL) || k->level != (line == DTB_LINE_LEVEL);
        seen[line == DTB_LINE_LEVEL]++;
        kobj_irq_destroy(k);
    }
    if (early_console_spi(&id, &level) && ++own) wrong += gic_spi_is_level(id) != level || !kobj_irq_intid_claimed(id);
    if (rtc_alarm_line(&id, &level) && ++own) wrong += gic_spi_is_level(id) != level || !kobj_irq_intid_claimed(id);
    TEST_ASSERT(seen[1] != 0, "no line of the device tree's is a level, or none can be taken");
    TEST_ASSERT(own != 0, "neither the console nor the clock chip has a line");
    TEST_EXPECT_EQ(wrong, 0u, "a line is otherwise than the device tree says");
}

// Nobody gets a line of which the tree says two things, or nothing that can be read. A sound tree has
// none, and the board that has (tools/board-boots.py) shows by what the console says that this was asked.
void test_irqfwd_refuses_what_the_tree_leaves_open(void) {
    u32 taken = 0, otherwise = 0;
    for (u32 id = GIC_SPI_MIN; id <= gic_max_intid(); id++) {
        const enum dtb_line line = dtb_line_of(gic_node(), id);
        if ((line != DTB_LINE_DISPUTED && line != DTB_LINE_UNREADABLE) || gic_msi_reserved(id) || kobj_irq_intid_claimed(id)) continue;
        int err = 0;
        struct KObj_IRQ *const k = kobj_irq_create(id, &err);
        if (k) kobj_irq_destroy(k);
        taken += k != NULL;
        otherwise += err != -T_E_INVAL || kobj_irq_intid_claimed(id);
    }
    TEST_EXPECT_EQ(taken, 0u, "a line that the device tree leaves open was given out");
    TEST_EXPECT_EQ(otherwise, 0u, "it is refused for another reason, or stays claimed");
}

// A device that asks until it is told, on its own line: an input of a PL061 whose interrupt is on for
// the level that it has. QEMU's virt has one, and its driver comes after this suite.
#define PL061_BIT 1u                    // its first input; the power button is another
#define PL061_DATA (PL061_BIT * 4u)     // the bits of the address are the bits that are read
#define PL061_DIR 0x400u
#define PL061_IS  0x404u                // 1: an interrupt by the level
#define PL061_IEV 0x40cu                // 1: by the high one
#define PL061_IE  0x410u
#define PL061_IC  0x41cu

static void rest(u64 ns) {
    const u64 since = timer_now_ns();
    while (timer_now_ns() - since < ns) busy_spin_loops(10);
}

void test_irqfwd_device_that_goes_on_asking(void) {
    static volatile u8 *at;             // nothing gives such a mapping back
    u32 node, intid;
    u64 pa, size;
    bool level;
    const bool there = dtb_first_enabled("arm,pl061", &node) && dtb_node_spi(node, gic_node(), &intid, &level) &&
                       dtb_node_reg(node, 0, &pa, &size) == DTB_REG_OK && size >= 0x1000u;
    if (!test_board_has(there, "a PL061")) return;
    if (!at) at = kobj_mmio_map_kernel(pa, 0x1000);
    TEST_ASSERT(at != NULL, "its registers");
    struct KObj_IRQ *const k = kobj_irq_create(intid, NULL);
    TEST_ASSERT(k != NULL, "its line");
    const bool by_level = level && k->level;

    const u32 dir = io_read32(at + PL061_DIR), is = io_read32(at + PL061_IS), iev = io_read32(at + PL061_IEV), ie = io_read32(at + PL061_IE);
    io_write32(at + PL061_IE, ie & ~PL061_BIT);
    io_write32(at + PL061_DIR, dir & ~PL061_BIT);
    io_write32(at + PL061_IEV, (iev & ~PL061_BIT) | (io_read32(at + PL061_DATA) ? PL061_BIT : 0u));
    io_write32(at + PL061_IS, is | PL061_BIT);
    struct Rendez r;
    struct poll_waiter pw;
    rendez_init(&r);
    poll_waiter_init(&pw, &r);
    const u64 before = kobj_irq_total_fires();

    // It asks. One fire, however long nobody tells it.
    io_write32(at + PL061_IE, ie | PL061_BIT);
    const u32 first = kobj_irq_wait_timed(k, TEST_YIELD_BUDGET_NS);
    rest(2000000ull);
    const u64 once = kobj_irq_total_fires() - before;

    // A look before it is told costs one more, and that one is for the hook which the look left behind.
    const short now = kobj_irq_poll(k, POLLIN, &pw);
    struct test_limit since = test_limit(TEST_YIELD_BUDGET_NS);
    while (!__atomic_load_n(&pw.ready, __ATOMIC_ACQUIRE) && test_limit_left(&since)) busy_spin_loops(10);
    const bool woken = pw.ready;
    rest(2000000ull);
    const u64 twice = kobj_irq_total_fires() - before;
    const short then = kobj_irq_poll(k, POLLIN, NULL);
    poll_waiter_list_unregister(&pw);
    const u32 second = kobj_irq_wait_timed(k, 2000000ull);

    // Told, and the write has come there, before the next look: quiet.
    io_write32(at + PL061_IE, ie & ~PL061_BIT);
    (void)io_read32(at + PL061_IE);
    const u32 none = kobj_irq_wait_timed(k, 5000000ull);
    const u64 last = kobj_irq_total_fires() - before;

    io_write32(at + PL061_IS, is);
    io_write32(at + PL061_IEV, iev);
    io_write32(at + PL061_DIR, dir);
    io_write32(at + PL061_IC, PL061_BIT);
    io_write32(at + PL061_IE, ie);
    kobj_irq_destroy(k);

    TEST_ASSERT(by_level, "premise: its line is a level");
    TEST_EXPECT_EQ(first, 1u, "it asked, and the WAIT has no fire of it");
    TEST_EXPECT_EQ(once, 1ull, "a line that nobody has let through again fired again");
    TEST_EXPECT_EQ((s64)now, 0, "the poll found a count that the WAIT had taken");
    TEST_ASSERT(woken, "the poll that let the line through was not woken by it");
    TEST_EXPECT_EQ(twice, 2ull, "one look is not one fire");
    TEST_EXPECT_EQ((s64)then, (s64)POLLIN, "the second poll does not see it");
    TEST_EXPECT_EQ(second, 1u, "the second fire is not one count");
    TEST_EXPECT_EQ(none, 0u, "it was told before the look, and fired");
    TEST_EXPECT_EQ(last, 2ull, "a fire came of nothing");
}

// F-A1 (C): the timed wait bounds a no-IRQ wait instead of blocking forever.
void test_irqfwd_wait_timeout(void) {
    struct KObj_IRQ *k = kobj_irq_create(IPI_IRQFWD_TEST, NULL);
    TEST_ASSERT(k != NULL, "create OK");

    // Nothing fires. The wait must RETURN (count 0) near the deadline; the
    // pre-fix no-timeout kobj_irq_wait would block here forever.
    u64 t0 = timer_now_ns();
    u32 c = kobj_irq_wait_timed(k, 50000000ull);   // 50 ms
    u64 dt = timer_now_ns() - t0;
    TEST_EXPECT_EQ((u64)c, (u64)0u, "timeout returns count 0 (no IRQ)");
    TEST_ASSERT(dt >= 30000000ull, "waited ~ the deadline (not an instant return)");
    TEST_ASSERT(dt < TEST_YIELD_BUDGET_NS, "bounded -- did not block forever");

    kobj_irq_destroy(k);
}

// The callback must resolve a live owner before its first object dereference.
// A deliberately invalid callback argument catches the old raw-pointer path
// even without allocator reuse or a particular interrupt/teardown race timing.
void test_irqfwd_detached_dispatch(void) {
    struct KObj_IRQ *k = kobj_irq_create(IPI_IRQFWD_TEST, NULL);
    TEST_ASSERT(k != NULL, "raw IRQ owner");
    u64 before = kobj_irq_total_fires();
    irqfwd_test_dispatch(IPI_IRQFWD_TEST, (void *)1);
    u32 count = kobj_irq_wait_timed(k, 1);
    kobj_irq_unref(k);
    u64 live = kobj_irq_total_fires();
    irqfwd_test_dispatch(IPI_IRQFWD_TEST, (void *)1);
    u64 detached = kobj_irq_total_fires();
    TEST_ASSERT(count == 1 && live == before + 1, "live callback resolved its registered owner");
    TEST_ASSERT(detached == live, "late callback after free observes an empty owner slot");
}

// A thread asleep in the wait goes on when the interrupt fires, long before its own time limit.
static struct KObj_IRQ *g_iw_irq;
static volatile u32     g_iw_count;
static volatile bool    g_iw_exited;

static void iw_entry(void) {
    g_iw_count = kobj_irq_wait_timed(g_iw_irq, TEST_FAR_NS);
    test_kthread_park_terminal(&g_iw_exited);
}

static bool iw_parked(const struct Thread *t) {
    irq_state_t s = spin_lock_irqsave(&g_iw_irq->rendez.lock);
    const bool parked = g_iw_irq->rendez.waiter == t;
    spin_unlock_irqrestore(&g_iw_irq->rendez.lock, s);
    return parked;
}

void test_irqfwd_a_fire_wakes_the_sleeper(void) {
    g_iw_irq = kobj_irq_create(IPI_IRQFWD_TEST, NULL);
    TEST_ASSERT(g_iw_irq != NULL, "create OK");
    g_iw_count  = 99;
    g_iw_exited = false;
    struct Thread *t = test_kthread_create(iw_entry);
    if (!t) kobj_irq_destroy(g_iw_irq);
    TEST_ASSERT(t != NULL, "a waiter");
    ready(t);
    TEST_YIELD_UNTIL_SOFT(iw_parked(t));
    const bool parked = iw_parked(t);
    const bool sent   = gic_send_ipi(smp_cpu_idx_self(), IPI_IRQFWD_TEST);
    TEST_YIELD_UNTIL_SOFT(g_iw_exited);
    const bool woke = g_iw_exited;
    if (!woke) wakeup(&g_iw_irq->rendez);
    if (!test_kthread_join_free(t, &g_iw_exited)) return;      // it still sleeps on the object
    kobj_irq_destroy(g_iw_irq);
    TEST_ASSERT(parked && sent, "the waiter sleeps, and the interrupt is sent");
    TEST_ASSERT(woke, "the fire wakes it");
    TEST_EXPECT_EQ(g_iw_count, 1u, "with its count");
}
