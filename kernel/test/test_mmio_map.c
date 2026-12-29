// P4-Ic2: kernel-side tests for MMIO user-VA mapping.
//
// At v1.0 P4-Ic2 we don't exercise the SYS_MMIO_MAP syscall path from
// userspace (that requires a userspace driver — lands at P4-Ic5+ via
// usr/virtio-blk/). Instead we drive `burrow_create_mmio` + `burrow_map`
// directly from kernel context (kproc) to verify:
//
//   1. The Burrow-MMIO + VMA install pipeline works end-to-end.
//   2. burrow_map's mapping_count handoff matches the anon pattern
//      (construction ref → mapping ref via vma_alloc → unref to transfer
//      ownership to the VMA).
//   3. After proc_free, the VMA + Burrow + KObj_MMIO refs all drop
//      coherently (no leaks).
//
// The actual PTE-install + device-memory-PTE-attrs path is exercised
// transitively at P4-Ic5+ when a userspace driver maps + reads MMIO.
// For this chunk, code review of the userland_demand_page changes +
// `make_user_pte_l3(device_memory=true)` path is the verification.

#include "test.h"

#include <thylacine/burrow.h>
#include <thylacine/caps.h>
#include <thylacine/extinction.h>
#include <thylacine/handle.h>
#include <thylacine/mmio_handle.h>
#include <thylacine/page.h>
#include <thylacine/pci_handle.h>
#include <thylacine/proc.h>
#include <thylacine/syscall.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>
#include <thylacine/vma.h>

#include "../../arch/arm64/mmu.h"
#include "../../arch/arm64/uart.h"

// Synthetic MMIO range; chosen to not overlap any real device.
#define MMIO_MAP_PA      0xF00060000ull
#define MMIO_MAP_SIZE    0x1000ull
#define USER_VA_MMIO     0x40000000ull        // 1 GiB into user-VA

// burrow_create_mmio + burrow_map installs a VMA reachable via
// vma_lookup. Verifies the integration pipeline at the kernel API
// level.
void test_mmio_map_install_vma(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");

    struct KObj_MMIO *km = kobj_mmio_create(MMIO_MAP_PA, MMIO_MAP_SIZE, NULL);
    TEST_ASSERT(km != NULL, "kobj_mmio_create failed");

    struct Burrow *b = burrow_create_mmio(km);
    TEST_ASSERT(b != NULL, "burrow_create_mmio failed");

    int rc = burrow_map(p, b, USER_VA_MMIO, MMIO_MAP_SIZE, VMA_PROT_RW);
    TEST_EXPECT_EQ(rc, 0, "burrow_map failed");

    // Drop construction ref — VMA's mapping_count keeps the Burrow alive.
    burrow_unref(b);

    // VMA should be reachable at USER_VA_MMIO.
    struct Vma *vma = vma_lookup(p, USER_VA_MMIO);
    TEST_ASSERT(vma != NULL, "vma_lookup didn't find the new VMA");
    TEST_EXPECT_EQ(vma->vaddr_start, (u64)USER_VA_MMIO, "wrong vaddr_start");
    TEST_EXPECT_EQ(vma->vaddr_end,   (u64)(USER_VA_MMIO + MMIO_MAP_SIZE),
                   "wrong vaddr_end");
    TEST_ASSERT(vma->burrow != NULL, "VMA's burrow is NULL");
    TEST_EXPECT_EQ((int)vma->burrow->type, (int)BURROW_TYPE_MMIO,
                   "VMA's burrow has wrong type");
    TEST_EXPECT_EQ(vma->burrow->pa, (u64)MMIO_MAP_PA, "VMA's burrow has wrong pa");

    // Clean up — proc_free walks VMAs + Burrows, releases everything.
    p->state = 2;     // PROC_STATE_ZOMBIE — required for proc_free
    proc_free(p);

    // After proc_free, the Burrow's mapping_count went to 0, triggering
    // burrow_free_internal which dropped the kobj_mmio ref. The caller's
    // km handle is still alive (we held a ref).
    kobj_mmio_unref(km);
}

// Two map calls to overlapping user-VA ranges: second must be rejected.
void test_mmio_map_overlap_rejected(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");

    struct KObj_MMIO *km1 = kobj_mmio_create(MMIO_MAP_PA, MMIO_MAP_SIZE, NULL);
    TEST_ASSERT(km1 != NULL, "km1 create failed");
    struct Burrow *b1 = burrow_create_mmio(km1);
    TEST_ASSERT(b1 != NULL, "b1 create failed");
    int rc = burrow_map(p, b1, USER_VA_MMIO, MMIO_MAP_SIZE, VMA_PROT_RW);
    TEST_EXPECT_EQ(rc, 0, "first map should succeed");
    burrow_unref(b1);

    // Try to map a different MMIO range at the SAME user-VA.
    struct KObj_MMIO *km2 = kobj_mmio_create(MMIO_MAP_PA + MMIO_MAP_SIZE * 2,
                                             MMIO_MAP_SIZE, NULL);
    TEST_ASSERT(km2 != NULL, "km2 create failed");
    struct Burrow *b2 = burrow_create_mmio(km2);
    TEST_ASSERT(b2 != NULL, "b2 create failed");
    rc = burrow_map(p, b2, USER_VA_MMIO, MMIO_MAP_SIZE, VMA_PROT_RW);
    TEST_EXPECT_EQ(rc, -1, "overlapping map should be rejected");
    burrow_unref(b2);    // claim released since map failed

    p->state = 2;     // PROC_STATE_ZOMBIE
    proc_free(p);
    kobj_mmio_unref(km1);
    kobj_mmio_unref(km2);
}

// proc_free path correctly tears down: VMA → burrow_release_mapping →
// burrow_free_internal → kobj_mmio_unref → claim released. Verified via
// kobj live counter returning to baseline.
void test_mmio_map_proc_free_releases_kobj(void) {
    u64 live_before = kobj_mmio_live_count();

    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");

    struct KObj_MMIO *km = kobj_mmio_create(MMIO_MAP_PA, MMIO_MAP_SIZE, NULL);
    TEST_ASSERT(km != NULL, "kobj_mmio_create failed");
    TEST_EXPECT_EQ(kobj_mmio_live_count(), live_before + 1, "kobj live +1");

    struct Burrow *b = burrow_create_mmio(km);
    TEST_ASSERT(b != NULL, "burrow_create_mmio failed");
    int rc = burrow_map(p, b, USER_VA_MMIO, MMIO_MAP_SIZE, VMA_PROT_RW);
    TEST_EXPECT_EQ(rc, 0, "burrow_map failed");
    burrow_unref(b);   // transfer ref to VMA

    // Drop caller's km ref BEFORE proc_free. The VMA's Burrow still
    // holds one ref → kobj still alive.
    kobj_mmio_unref(km);
    TEST_EXPECT_EQ(kobj_mmio_live_count(), live_before + 1,
                   "kobj should stay alive (VMA's Burrow holds ref)");

    // proc_free walks VMAs → burrow_release_mapping → kobj_mmio_unref.
    p->state = 2;     // PROC_STATE_ZOMBIE
    proc_free(p);
    TEST_EXPECT_EQ(kobj_mmio_live_count(), live_before,
                   "kobj should be freed after proc_free");
}

// Device memory comes with its leaves (ARCH 6.5), by each of the calls that map it. They serve
// the calling Proc, so a child makes them, as a user who has a budget. The device is made up:
// nobody touches the pages.
#define DEV_PA    0xF00070000ull
#define DEV_SIZE  (600u * PAGE_SIZE)      // three pieces, and two of the last level's tables
#define DEV_VA    0x140000000ull
enum { DEV_MMIO, DEV_BAR, DEV_HOSTMEM, DEV_KINDS };
struct dev_map { struct Proc *p; hidx_t fd; int kind; };
static struct KObj_MMIO *g_dev_mmio;
static struct KObj_PCI   g_dev_pci;
static const char       *g_dev_error[DEV_KINDS];

static s64 dev_map_call(void *arg) {
    const struct dev_map *m = arg;
    const u64 fd = (u64)m->fd;
    if (m->kind == DEV_HOSTMEM) return sys_burrow_from_hostmem_handler(fd, 1, 0, DEV_SIZE, T_CACHE_WC);
    const s64 rc = m->kind == DEV_MMIO ? sys_mmio_map_handler(fd, DEV_VA, VMA_PROT_RW)
                                       : sys_pci_map_bar_handler(fd, DEV_VA, 0, VMA_PROT_RW);
    return rc ? rc : (s64)DEV_VA;
}
static void dev_map_undo(void *arg, u64 va) {
    (void)sys_burrow_detach_for_proc(((struct dev_map *)arg)->p, va, DEV_SIZE);
}
// Every leaf names its own page of the device, as the type of memory that the call maps.
static const char *dev_map_leaves(struct dev_map *m) {
    const s64 va = dev_map_call(m);
    if (va <= 0) return "mapped once more";
    const u64 type = m->kind == DEV_HOSTMEM ? MAIR_IDX_NORMAL_NC : MAIR_IDX_DEVICE;
    const char *error = NULL;
    for (u64 at = 0; at < DEV_SIZE && !error; at += PAGE_SIZE) {
        const u64 leaf = test_user_leaf(m->p->as->pgtable_root, (u64)va + at);
        if ((leaf & 0x0000fffffffff000ull) != DEV_PA + at)      error = "each leaf names its own page";
        else if (((leaf >> 2) & 7u) != type)                    error = "as the memory it is";
    }
    dev_map_undo(m, (u64)va);
    return error;
}
static void dev_map_entry(void *arg) {
    (void)arg;
    struct Proc *p = current_thread()->proc;
    proc_apply_identity(p, 1000u, 1000u, NULL, 0);
    __atomic_store_n(&p->caps, CAP_HW_CREATE, __ATOMIC_RELEASE);
    for (int kind = 0; kind < DEV_KINDS; kind++) {
        struct dev_map m = { .p = p, .kind = kind };
        if (kind == DEV_MMIO) kobj_mmio_ref(g_dev_mmio);
        else                  kobj_pci_ref(&g_dev_pci);
        m.fd = handle_alloc(p, kind == DEV_MMIO ? KOBJ_MMIO : KOBJ_PCI, RIGHT_READ | RIGHT_WRITE | RIGHT_MAP,
                            kind == DEV_MMIO ? (void *)g_dev_mmio : (void *)&g_dev_pci);
        g_dev_error[kind] = m.fd < 0 ? "(premise) a handle"
                          : test_comes_with_its_leaves(p, dev_map_call, dev_map_undo, &m, DEV_SIZE, true);
        if (!g_dev_error[kind]) g_dev_error[kind] = dev_map_leaves(&m);
        if (m.fd >= 0) (void)handle_close(p, m.fd);
    }
    exits("ok");
}

void test_mmio_map_comes_with_its_leaves(void) {
    for (int i = 0; i < DEV_KINDS; i++) g_dev_error[i] = "the child did not get here";
    g_dev_mmio = kobj_mmio_create(DEV_PA, DEV_SIZE, NULL);
    TEST_ASSERT(g_dev_mmio != NULL, "a device's registers");
    g_dev_pci.magic           = KOBJ_PCI_MAGIC;
    g_dev_pci.ref             = 1;
    g_dev_pci.bars[0].present = true;
    g_dev_pci.bars[0].pa      = DEV_PA;
    g_dev_pci.bars[0].size    = DEV_SIZE;
    g_dev_pci.bars[0].mmio    = g_dev_mmio;
    g_dev_pci.shm[0].present  = true;       // the whole BAR is its window too
    g_dev_pci.shm[0].shmid    = 1;
    g_dev_pci.shm[0].length   = DEV_SIZE;

    int status = -1, pid = rfork(RFPROC, dev_map_entry, NULL);
    const int ended = pid > 0 ? wait_pid(&status) : -1;
    const int mmio = g_dev_mmio->ref, pci = g_dev_pci.ref;
    kobj_mmio_unref(g_dev_mmio);
    TEST_ASSERT(pid > 0 && ended == pid && status == 0, "the child ran to its end");
    TEST_ASSERT(!g_dev_error[DEV_MMIO], g_dev_error[DEV_MMIO]);
    TEST_ASSERT(!g_dev_error[DEV_BAR], g_dev_error[DEV_BAR]);
    TEST_ASSERT(!g_dev_error[DEV_HOSTMEM], g_dev_error[DEV_HOSTMEM]);
    TEST_ASSERT(mmio == 1 && pci == 1, "and nothing holds the device any more");
}
