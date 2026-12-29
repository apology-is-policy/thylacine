// gic leaf-API smoke. Verifies version detection landed and the
// distributor + redistributor base addresses are non-zero (i.e.,
// gic_init populated state and didn't quietly return without
// configuring anything). Internal GIC bring-up correctness is tested
// implicitly by the timer.tick_increments test that follows — if the
// distributor / redist / CPU interface init were broken, no timer
// IRQs would fire.

#include "test.h"

#include "../../arch/arm64/gic.h"
#include "../../arch/arm64/hwfeat.h"
#include "../../arch/arm64/timer.h"
#include <thylacine/dtb.h>
#include <thylacine/irqfwd.h>
#include <thylacine/sched.h>
#include <thylacine/smp.h>
#include <thylacine/types.h>

void test_gic_init_smoke(void) {
    // Autodetect landed as one of the two supported versions (DTB-driven;
    // v3 under run-vm.sh's default gic-version=3, v2 under THYLACINE_GIC=2).
    gic_version_t v = gic_version();
    TEST_ASSERT(v == GIC_VERSION_V3 || v == GIC_VERSION_V2,
                "gic_version is neither V2 nor V3 (autodetect failed?)");
    TEST_EXPECT_NE(gic_dist_base(), 0ULL,
                   "gic_dist_base is zero (gic_init didn't run?)");
    // The CPU-side region differs by version: v3 has a redistributor, v2 has
    // the GICC MMIO interface. Whichever the running GIC is, its base must be
    // populated (and the other left zero).
    if (v == GIC_VERSION_V3) {
        TEST_EXPECT_NE(gic_redist_base(), 0ULL,
                       "gic_redist_base is zero on v3 (gic_init didn't run?)");
    } else {
        TEST_EXPECT_NE(gic_cpu_iface_base(), 0ULL,
                       "gic_cpu_iface_base is zero on v2 (gic_init didn't run?)");
    }
}

// V-4c-3 F5 (task #73): the per-CPU IRQ counter's slots must not share a cache
// coherency granule -- every CPU stores to its own slot on every interrupt, so
// two slots in one granule is a write-contended line on the kernel's hottest
// path. The separation is bought with compile-time padding (CACHE_LINE_MAX_BYTES
// in hwfeat.h), which means only a RUNTIME check can hold that constant to
// account against the hardware's actual granule. That is what this test is for:
// a target whose CWG outgrows the pad fails here, loudly, instead of quietly
// resuming the false sharing the padding was added to stop.
void test_gic_cpu_irq_counter_geometry(void) {
    // Alignment, not just size. Padding each slot to a granule separates the
    // slots from each other; only aligning the array keeps slot 0 out of the
    // granule occupied by whatever BSS precedes it.
    for (unsigned i = 0; i < DTB_MAX_CPUS; i++) {
        const void *slot = gic_cpu_irq_count_slot_addr(i);
        TEST_ASSERT(slot != 0, "every in-range CPU has an IRQ counter slot");
        TEST_ASSERT(((uintptr_t)slot % CACHE_LINE_MAX_BYTES) == 0,
                    "IRQ counter slot is coherency-granule aligned");
    }

    // Adjacent slots are a whole granule apart -- the property that actually
    // ends the sharing. Checking the stride rather than sizeof() means a future
    // edit that pads the struct but drops the array's alignment, or vice versa,
    // still fails.
    if (DTB_MAX_CPUS >= 2) {
        uintptr_t a = (uintptr_t)gic_cpu_irq_count_slot_addr(0);
        uintptr_t b = (uintptr_t)gic_cpu_irq_count_slot_addr(1);
        TEST_ASSERT(b - a == CACHE_LINE_MAX_BYTES,
                    "adjacent IRQ counter slots are one full granule apart");
    }
    TEST_ASSERT(gic_cpu_irq_count_slot_addr(DTB_MAX_CPUS) == 0,
                "out-of-range CPU has no slot");

    // The pad is only sufficient if it is at least the hardware's writeback
    // granule. CWG == 0 means the part declines to report one (QEMU TCG does),
    // which is an absence of information rather than a small granule -- so it
    // cannot fail this check, and the pad stands on the architectural bound
    // instead. A part that DOES report is authoritative and must fit.
    // Measured on both accels at the time of writing: CWG == 64 under HVF
    // `-cpu host` (the real M2) and under TCG `-cpu max` alike, so the pad
    // carries 2x margin and the cwg == 0 branch below is currently DEAD on
    // both -- kept because the architecture permits it, not because it runs.
    for (unsigned i = 0; i < smp_cpu_count(); i++) {
        const struct hw_cpu_ident *id = hw_cpu_ident(i);
        if (!id) continue;   // PSCI bring-up failure: no identity recorded
        if (id->cwg == 0) continue;
        TEST_ASSERT((id->cwg & (id->cwg - 1)) == 0,
                    "CTR_EL0.CWG decodes to a power of two");
        TEST_ASSERT(id->cwg <= CACHE_LINE_MAX_BYTES,
                    "CACHE_LINE_MAX_BYTES covers this part's writeback granule "
                    "(bump it -- the IRQ counter padding is now too small)");
    }
}

void test_gic_irq_barrier(void) {
    TEST_ASSERT(!gic_synchronize_cpu(DTB_MAX_CPUS, 100000000ull), "invalid barrier CPU rejected");
    TEST_ASSERT(gic_barrier_send(DTB_MAX_CPUS) == 0, "invalid barrier CPU takes no ticket");
    for (unsigned cpu = 0; cpu < smp_cpu_count(); cpu++) {
        if (cpu && !g_cpu_alive[cpu]) continue;
        TEST_ASSERT(gic_synchronize_cpu(cpu, 100000000ull), "IPI IRQ barrier reaches live CPU");
    }
    // The ticket: served by the handler that read it, and by nothing earlier.
    // Nothing else sends barriers while the suite runs, so done stops at the
    // last ticket taken, and the next ticket is outstanding until its own send.
    unsigned self = smp_cpu_idx_self();
    for (unsigned cpu = 0; cpu < smp_cpu_count(); cpu++) {
        if (cpu == self || !g_cpu_alive[cpu]) continue;
        u64 ticket = gic_barrier_send(cpu);
        TEST_ASSERT(ticket != 0, "a ticket is taken for a live peer");
        TEST_EXPECT_EQ(gic_barrier_requests(cpu), ticket, "the ticket is the request count");
        struct test_limit start = test_limit(TEST_YIELD_BUDGET_NS);
        while (!gic_barrier_reached(cpu, ticket) && test_limit_left(&start))
            __asm__ volatile("yield" ::: "memory");
        TEST_ASSERT(gic_barrier_reached(cpu, ticket), "the peer serves its ticket");
        TEST_ASSERT(!gic_barrier_reached(cpu, ticket + 1),
                    "a ticket not yet taken is not served by an earlier handler");
    }
    TEST_ASSERT(!gic_intid_dispatchable(1020) && !gic_intid_dispatchable(1023),
                "special IAR values are never dispatched");
    TEST_ASSERT(!gic_intid_dispatchable(8191) &&
                !gic_intid_dispatchable(GIC_LPI_MIN + GIC_LPI_COUNT), "LPI bounds are exact");
    if (gic_version() == GIC_VERSION_V3) {
        TEST_ASSERT(gic_intid_dispatchable(GIC_LPI_MIN), "LPI namespace starts at 8192");
        for (unsigned cpu = 0; cpu < dtb_cpu_count(); cpu++) {
            u64 va, pa, typer;
            TEST_ASSERT(gic_redist_for_cpu(cpu, &va, &pa, &typer), "redistributor affinity validated");
            TEST_ASSERT(va && pa, "redistributor has physical and kernel addresses");
        }
    } else {
        TEST_ASSERT(!gic_intid_dispatchable(GIC_LPI_MIN), "v2 has no LPI namespace");
        TEST_ASSERT(!gic_redist_for_cpu(0, NULL, NULL, NULL), "v2 has no redistributor");
    }
}

#include "../../arch/arm64/gic_its.h"
#include "../../arch/arm64/gic_msi.h"

// Sixteen lines have one register of the distributor's. Two CPUs that each set a line of their own in
// it, over and over, find their own as they have set it.
#define TRIGGER_TURNS 4000u
static struct { u32 line[2], wrong[2]; bool here, go, exited; } g_triggers;

static bool trigger_sees(const bool *what) {
    struct test_limit since = test_limit(TEST_YIELD_BUDGET_NS);
    while (!__atomic_load_n(what, __ATOMIC_ACQUIRE)) if (!test_limit_left(&since)) return false;
    return true;
}

static void set_triggers(u32 me) {
    const u32 line = g_triggers.line[me];
    for (u32 i = 0; i < TRIGGER_TURNS; i++) {
        const bool level = i % 2u != 0;         // the last one is what a line has that nobody uses
        if (level) gic_set_spi_level_triggered(line);
        else gic_set_spi_edge_triggered(line);
        g_triggers.wrong[me] += gic_spi_is_level(line) != level;
    }
}

static void trigger_peer(void *arg) {
    (void)arg;
    __atomic_store_n(&g_triggers.here, true, __ATOMIC_RELEASE);
    if (trigger_sees(&g_triggers.go)) set_triggers(1);
    test_kthread_park_terminal(&g_triggers.exited);
}

void test_gic_two_cpus_set_two_lines(void) {
    if (!test_requires(smp_cpu_online_count() >= 2u, "thylacine.smp", 0, true, "one CPU is online")) return;
    u32 found = 0;
    for (u32 id = GIC_SPI_MIN; id <= gic_max_intid() && found < 2u; id++) {
        if (id % 16u == 0) found = 0;
        if (dtb_line_of(gic_node(), id) == DTB_LINE_UNNAMED && !gic_msi_reserved(id) && !kobj_irq_intid_claimed(id) && !gic_intid_enabled(id))
            g_triggers.line[found++] = id;
    }
    TEST_EXPECT_EQ(found, 2u, "premise: two lines that nobody has, in one register");
    g_triggers.wrong[0] = g_triggers.wrong[1] = 0;
    g_triggers.here = g_triggers.go = g_triggers.exited = false;
    struct Thread *const t = test_kthread_create_with_arg(trigger_peer, NULL);
    TEST_ASSERT(t != NULL, "the other CPU's thread");
    const unsigned peer = (smp_cpu_idx_self() + 1u) % smp_cpu_count();
    ready_on(peer, t);
    (void)gic_send_ipi(peer, IPI_RESCHED);
    const bool here = trigger_sees(&g_triggers.here);
    __atomic_store_n(&g_triggers.go, true, __ATOMIC_RELEASE);
    set_triggers(0);
    TEST_ASSERT(test_kthread_join_free(t, &g_triggers.exited), "the other CPU's thread ends");
    TEST_ASSERT(here, "premise: both were at it");
    TEST_EXPECT_EQ(g_triggers.wrong[0] + g_triggers.wrong[1], 0u, "one CPU undid what the other had set");
}
void test_gic_its_commands(void) {
    TEST_ASSERT(gic_its_test_command_ring(), "ITS ring wrap, saturation, stalled/invalid reader and timeout");
}
