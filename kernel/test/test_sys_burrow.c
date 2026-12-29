// P6-pouch-mem: SYS_BURROW_ATTACH / SYS_BURROW_DETACH tests.
//
// Drives the _for_proc cores of the SVC handlers (kernel/syscall.c) on a fresh
// proc_alloc'd Proc:
//
//   sys_burrow.attach_returns_window_va
//     attach installs an anonymous RW VMA in the burrow-attach window;
//     the backing Burrow has mapping_count 1, handle_count 0 (Tier 1).
//   sys_burrow.attach_detach_round_trip
//     attach then detach removes the VMA and frees the Burrow; the freed
//     range is reused by the next attach.
//   sys_burrow.attach_distinct
//     repeated attaches yield distinct, non-overlapping, in-window VMAs.
//   sys_burrow.attach_rounds_up
//     a sub-page-multiple request is rounded up to a whole-page span.
//   sys_burrow.attach_rejects_bad_length
//     length 0 / length > BURROW_ATTACH_MAX / NULL Proc → -1.
//   sys_burrow.detach_rejects
//     wrong base / wrong length / unaligned base / zero length /
//     double-detach → -1, and the VMA survives every rejected detach.
//   sys_burrow.detach_window_confined
//     an ANON VMA and a guard VMA below the window (the shapes of an ELF
//     segment, the stack and its guard) are refused and survive.
//   sys_burrow.detach_dma_map_by_identity
//     a DMA map a driver placed below the window detaches (exact-match
//     still enforced) and the DMA object is freed -- ARCH 6.5's identity
//     rule; one variable (the Burrow type) away from the ANON control.
//   sys_burrow.detach_mmio_map_by_identity
//     an MMIO map below the window, larger than BURROW_ATTACH_MAX,
//     detaches and releases the device-register claim.
//   sys_burrow.memory_comes_with_its_leaves
//     an attach, a Loom's ring, a DMA map and a sealed code region: with room for
//     exactly what it costs every page has its leaf, with less it is refused whole.
//   sys_burrow.a_sibling_between_the_leaves
//   sys_burrow.dying_between_the_leaves
//     what a sibling unmaps or protects while a long attach puts its leaves in.

#include "test.h"

#include <thylacine/addrspace.h>
#include <thylacine/burrow.h>
#include <thylacine/dev.h>          // D-3c F1: a stub Dev with a close hook
#include <thylacine/errno.h>        // B-1a': the range detach's -T_E_* refusals
#include <thylacine/dma_handle.h>   // ARCH 6.5 identity detach: a DMA map below the window
#include <thylacine/exec.h>
#include <thylacine/mmio_handle.h>  // ARCH 6.5 identity detach: an MMIO map below the window
#include <thylacine/page.h>
#include <thylacine/proc.h>
#include <thylacine/spoor.h>        // D-3c F1: spoor_alloc for a FILE burrow
#include <thylacine/syscall.h>
#include <thylacine/thread.h>       // D-3c F1: current_thread()->preempt_count
#include <thylacine/types.h>
#include <thylacine/vma.h>
#include <thylacine/caps.h>
#include <thylacine/handle.h>
#include <thylacine/loom.h>
#include "../../arch/arm64/mmu.h"

static void drop_proc(struct Proc *p) {
    if (!p) return;
    p->state = 2;             // PROC_STATE_ZOMBIE; proc_free drains VMAs
    proc_free(p);
}

// DISTRO D-3b: burrow_map_fixed under the lock its contract requires.
// D-3c re-audit F5: mirror the production arms -- capture the replaced old Burrow
// and free it AFTER the unlock (a sleeping FILE free must not run under as->lock).
static int map_fixed_locked(struct Proc *p, struct Burrow *b, u64 va,
                            size_t len, u32 prot, u64 off) {
    struct vma_gone gone;
    spin_lock(&p->as->lock);
    int rc = burrow_map_fixed(p, b, va, len, prot, off, &gone);
    spin_unlock(&p->as->lock);
    burrow_gone_end(p->as, &gone);
    return rc;
}

// A fresh lazy-anon Burrow with ONE ref for the caller.
static struct Burrow *fresh_anon(size_t len) {
    return burrow_create_anon_lazy(len);
}

// The property the whole split rests on: for every VA a surviving VMA still
// covers, the byte it names is unchanged. `burrow_offset + (va - vaddr_start)`
// IS that byte's identity -- it is exactly the expression the demand-page arms
// (arch/arm64/fault.c) and the #190 post-sleep geometry check compute.
static u64 byte_identity(struct Vma *v, u64 va) {
    return v->burrow_offset + (va - v->vaddr_start);
}

// True iff `va` is inside the burrow-attach window.
static bool in_window(u64 va) {
    return va >= EXEC_USER_BURROW_BASE && va < EXEC_USER_BURROW_TOP;
}

void test_sys_burrow_attach_returns_window_va(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");

    s64 r = sys_burrow_attach_for_proc(p, PAGE_SIZE);
    TEST_ASSERT(r > 0, "attach returned a non-positive result");
    u64 va = (u64)r;
    TEST_ASSERT(in_window(va), "attach VA outside the burrow window");
    TEST_ASSERT((va & (PAGE_SIZE - 1)) == 0, "attach VA not page-aligned");

    struct Vma *vma = vma_lookup(p, va);
    TEST_ASSERT(vma != NULL, "no VMA at the attached VA");
    TEST_EXPECT_EQ(vma->vaddr_start, va,             "VMA start == attach VA");
    TEST_EXPECT_EQ(vma->vaddr_end,   va + PAGE_SIZE, "VMA spans one page");
    TEST_EXPECT_EQ(vma->prot,        VMA_PROT_RW,    "VMA prot is RW");

    // Tier 1: the VMA owns the Burrow — mapping_count 1, handle_count 0.
    struct Burrow *b = vma->burrow;
    TEST_ASSERT(b != NULL, "VMA has no backing Burrow");
    TEST_EXPECT_EQ(burrow_mapping_count(b), 1, "Burrow mapping_count == 1");
    TEST_EXPECT_EQ(burrow_handle_count(b),  0, "Burrow handle_count == 0");

    drop_proc(p);
}

void test_sys_burrow_attach_detach_round_trip(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");

    u64 destroyed_before = burrow_total_destroyed();

    s64 r = sys_burrow_attach_for_proc(p, PAGE_SIZE);
    TEST_ASSERT(r > 0, "attach failed");
    u64 va = (u64)r;

    TEST_EXPECT_EQ(sys_burrow_detach_for_proc(p, va, PAGE_SIZE), 0,
        "detach of an attached region succeeds");
    TEST_ASSERT(vma_lookup(p, va) == NULL, "VMA gone after detach");
    TEST_EXPECT_EQ(burrow_total_destroyed() - destroyed_before, 1ull,
        "detach freed exactly one Burrow");

    // The detached range is free again — the next attach reuses it.
    s64 r2 = sys_burrow_attach_for_proc(p, PAGE_SIZE);
    TEST_ASSERT(r2 > 0 && (u64)r2 == va, "re-attach reuses the detached gap");

    drop_proc(p);
}

void test_sys_burrow_attach_distinct(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");

    s64 a = sys_burrow_attach_for_proc(p, PAGE_SIZE);
    s64 b = sys_burrow_attach_for_proc(p, PAGE_SIZE);
    s64 c = sys_burrow_attach_for_proc(p, 2 * PAGE_SIZE);
    TEST_ASSERT(a > 0 && b > 0 && c > 0, "three attaches succeed");
    TEST_ASSERT((u64)a != (u64)b && (u64)b != (u64)c && (u64)a != (u64)c,
        "attaches return distinct VAs");
    TEST_ASSERT(in_window((u64)a) && in_window((u64)b) && in_window((u64)c),
        "every attach VA is inside the window");

    // Each VA resolves to its own VMA — the three regions don't overlap.
    struct Vma *va = vma_lookup(p, (u64)a);
    struct Vma *vb = vma_lookup(p, (u64)b);
    struct Vma *vc = vma_lookup(p, (u64)c);
    TEST_ASSERT(va && vb && vc, "each attach VA resolves to a VMA");
    TEST_ASSERT(va != vb && vb != vc && va != vc, "three distinct VMAs");

    drop_proc(p);
}

void test_sys_burrow_attach_rounds_up(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");

    // A request of one page + 1 byte rounds up to a two-page span.
    s64 r = sys_burrow_attach_for_proc(p, PAGE_SIZE + 1);
    TEST_ASSERT(r > 0, "attach of PAGE_SIZE+1 failed");
    u64 va = (u64)r;

    struct Vma *vma = vma_lookup(p, va);
    TEST_ASSERT(vma != NULL, "no VMA at the attached VA");
    TEST_EXPECT_EQ(vma->vaddr_end - vma->vaddr_start, 2ull * PAGE_SIZE,
        "PAGE_SIZE+1 request rounded up to a 2-page VMA");

    // Detach accepts the original (un-rounded) length — it rounds the
    // same way the attach did, so the spans match.
    TEST_EXPECT_EQ(sys_burrow_detach_for_proc(p, va, PAGE_SIZE + 1), 0,
        "detach with the un-rounded length matches the rounded span");
    TEST_ASSERT(vma_lookup(p, va) == NULL, "VMA gone after detach");

    // An exact page-multiple request is not rounded — the span matches.
    s64 r3 = sys_burrow_attach_for_proc(p, 3 * PAGE_SIZE);
    TEST_ASSERT(r3 > 0, "attach of an exact 3-page multiple failed");
    struct Vma *v3 = vma_lookup(p, (u64)r3);
    TEST_ASSERT(v3 != NULL, "no VMA at the 3-page attach");
    TEST_EXPECT_EQ(v3->vaddr_end - v3->vaddr_start, 3ull * PAGE_SIZE,
        "exact 3-page request spans exactly 3 pages");

    drop_proc(p);
}

void test_sys_burrow_attach_rejects_bad_length(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");

    TEST_EXPECT_EQ(sys_burrow_attach_for_proc(p, 0), -1L,
        "attach of length 0 rejected");
    TEST_EXPECT_EQ(sys_burrow_attach_for_proc(p, (u64)BURROW_ATTACH_MAX + 1),
                   -1L, "attach above BURROW_ATTACH_MAX rejected");
    TEST_EXPECT_EQ(sys_burrow_attach_for_proc(NULL, PAGE_SIZE), -1L,
        "attach with a NULL Proc rejected");

    // No rejected call installed a VMA.
    TEST_ASSERT(p->as->vmas == NULL, "rejected attach must not install a VMA");

    drop_proc(p);
}

void test_sys_burrow_detach_rejects(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");

    s64 r = sys_burrow_attach_for_proc(p, PAGE_SIZE);
    TEST_ASSERT(r > 0, "attach failed");
    u64 va = (u64)r;

    // The shape refusals: an unaligned base and a zero length answer -1, and
    // the VMA survives each.
    TEST_EXPECT_EQ(sys_burrow_detach_for_proc(p, va + 1, PAGE_SIZE),
                   -1L, "detach with an unaligned base rejected");
    TEST_EXPECT_EQ(sys_burrow_detach_for_proc(p, va, 0),
                   -1L, "detach with zero length rejected");
    TEST_ASSERT(vma_lookup(p, va) != NULL, "VMA survives the rejected detaches");

    // B-1a' (the range form, Linux munmap semantics): a range that maps
    // nothing is an empty detach -- 0, nothing changed -- where the exact-match
    // detach answered -1 to a "wrong base".
    TEST_EXPECT_EQ(sys_burrow_detach_for_proc(p, va + PAGE_SIZE, PAGE_SIZE),
                   0L, "a detach over nothing mapped is the Linux no-op success");
    TEST_ASSERT(vma_lookup(p, va) != NULL, "the mapping is untouched by an empty detach");

    // A range LONGER than the mapping removes it whole (the "wrong length" the
    // exact-match rule refused): the mapping lies inside the range.
    TEST_EXPECT_EQ(sys_burrow_detach_for_proc(p, va, 2 * PAGE_SIZE),
                   0L, "a range covering the mapping and beyond removes it");
    TEST_ASSERT(vma_lookup(p, va) == NULL, "the mapping is gone");

    // A second detach of the same range is an empty detach: 0 again. munmap
    // is idempotent; "double-detach rejected" was the exact-match rule.
    TEST_EXPECT_EQ(sys_burrow_detach_for_proc(p, va, PAGE_SIZE), 0L,
        "a repeated detach is an empty detach (Linux: 0)");

    drop_proc(p);
}

// F1 regression (P6-pouch-mem-a audit): SYS_BURROW_DETACH must refuse a
// vaddr outside the burrow-attach window, so a caller cannot pass the
// coordinates of its own ELF-segment / stack / guard VMA and have
// burrow_unmap dismantle it. Pre-fix this detach succeeded.
void test_sys_burrow_detach_window_confined(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");
    struct Burrow *burrow = burrow_create_anon(PAGE_SIZE, false);
    TEST_ASSERT(burrow != NULL, "burrow_create_anon failed");

    // Install a VMA BELOW the burrow window — the shape of an ELF
    // segment or the stack (vaddr < EXEC_USER_BURROW_BASE).
    u64 outside = 0x10000000ull;     // 256 MiB — well below the window
    TEST_EXPECT_EQ(burrow_map(p, burrow, outside, PAGE_SIZE, VMA_PROT_RW), 0,
        "install an out-of-window VMA");

    // Detach must reject it — and the VMA must survive untouched.
    TEST_EXPECT_EQ(sys_burrow_detach_for_proc(p, outside, PAGE_SIZE), -1L,
        "detach of a sub-window VMA rejected");
    TEST_ASSERT(vma_lookup(p, outside) != NULL,
        "the out-of-window VMA survives the rejected detach");

    // A guard VMA (the stack guard's shape: no Burrow at all) below the window
    // is refused too -- the identity rule admits only DMA- and MMIO-backed maps.
    u64 guard_va = outside + 16 * PAGE_SIZE;
    struct Vma *guard = vma_alloc_guard(guard_va, guard_va + PAGE_SIZE);
    TEST_ASSERT(guard != NULL, "vma_alloc_guard failed");
    spin_lock(&p->as->lock);
    int grc = vma_insert(p, guard);
    spin_unlock(&p->as->lock);
    TEST_EXPECT_EQ(grc, 0, "install a sub-window guard VMA");
    TEST_EXPECT_EQ(sys_burrow_detach_for_proc(p, guard_va, PAGE_SIZE), -1L,
        "detach of a sub-window guard VMA rejected");
    TEST_ASSERT(vma_lookup(p, guard_va) != NULL,
        "the guard VMA survives the rejected detach");

    vma_drain(p);
    p->state = 2;                    // PROC_STATE_ZOMBIE
    proc_free(p);
    burrow_unref(burrow);
}

// ARCH 6.5 (detach by identity): a DMA map a CAP_HW_CREATE driver placed below
// the window -- tapestryd's weaves sit at 0x0240_0000 -- is detachable, and the
// detach is what frees the object. Before the identity rule this detach returned
// -1 and the mapping held the pages for the life of the process.
void test_sys_burrow_detach_dma_map_by_identity(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");

    u64 live_before = kobj_dma_live_count();
    struct KObj_DMA *kd = kobj_dma_create(4 * PAGE_SIZE, NULL);
    TEST_ASSERT(kd != NULL, "kobj_dma_create failed");
    struct Burrow *b = burrow_create_dma(kd);        // {h:1, m:0}; kd ref 2
    TEST_ASSERT(b != NULL, "burrow_create_dma failed");

    u64 below = 0x02400000ull;                       // tapestryd's weave base
    spin_lock(&p->as->lock);
    int rc = burrow_map(p, b, below, 4 * PAGE_SIZE, VMA_PROT_RW);
    spin_unlock(&p->as->lock);
    TEST_EXPECT_EQ(rc, 0, "install a sub-window DMA map");
    burrow_unref(b);                                 // the VMA owns the Burrow
    kobj_dma_unref(kd);                              // the driver closed its handle
    TEST_EXPECT_EQ(kobj_dma_live_count(), live_before + 1,
        "the mapping alone keeps the DMA object alive");

    // Exact-match still binds the identity arm.
    TEST_EXPECT_EQ(sys_burrow_detach_for_proc(p, below, PAGE_SIZE), -1L,
        "a short span of the DMA map is refused");
    TEST_EXPECT_EQ(sys_burrow_detach_for_proc(p, below + PAGE_SIZE, 3 * PAGE_SIZE), -1L,
        "an interior base of the DMA map is refused");
    TEST_ASSERT(vma_lookup(p, below) != NULL,
        "the DMA map survives the refused detaches");

    TEST_EXPECT_EQ(sys_burrow_detach_for_proc(p, below, 4 * PAGE_SIZE), 0L,
        "a sub-window DMA map detaches by identity");
    TEST_ASSERT(vma_lookup(p, below) == NULL, "the DMA map's VMA is gone");
    TEST_EXPECT_EQ(kobj_dma_live_count(), live_before,
        "the detach freed the DMA object");

    drop_proc(p);
}

// ARCH 6.5, the MMIO half: a BAR-shaped map below the window, larger than
// BURROW_ATTACH_MAX (a 64-bit BAR can be), detaches, and dropping the mapping
// releases the device-register claim -- the same PA window can be claimed again.
void test_sys_burrow_detach_mmio_map_by_identity(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");

    const u64 pa   = 0xE00000000ull;                // 56 GiB: no RAM, no device, inside a 36-bit PA size
    const u64 size = 512ull * 1024 * 1024;          // > BURROW_ATTACH_MAX
    TEST_ASSERT(size > BURROW_ATTACH_MAX, "the span must exceed BURROW_ATTACH_MAX");
    struct KObj_MMIO *km = kobj_mmio_create(pa, size, NULL);
    TEST_ASSERT(km != NULL, "kobj_mmio_create failed");
    struct Burrow *b = burrow_create_mmio(km);
    TEST_ASSERT(b != NULL, "burrow_create_mmio failed");

    u64 below = 0x20000000ull;                      // [512 MiB, 1 GiB)
    spin_lock(&p->as->lock);
    int rc = burrow_map(p, b, below, size, VMA_PROT_RW);
    spin_unlock(&p->as->lock);
    TEST_EXPECT_EQ(rc, 0, "install a sub-window MMIO map");
    burrow_unref(b);
    kobj_mmio_unref(km);                            // the driver closed its fd
    TEST_ASSERT(kobj_mmio_create(pa, PAGE_SIZE, NULL) == NULL,
        "the mapping still holds the claim");

    TEST_EXPECT_EQ(sys_burrow_detach_for_proc(p, below, size), 0L,
        "a sub-window MMIO map detaches by identity");
    TEST_ASSERT(vma_lookup(p, below) == NULL, "the MMIO map's VMA is gone");

    struct KObj_MMIO *again = kobj_mmio_create(pa, PAGE_SIZE, NULL);
    TEST_ASSERT(again != NULL, "the detach released the device-register claim");
    kobj_mmio_unref(again);

    drop_proc(p);
}

// Overcommit / I-32 (ARCH section 6.5): a lazy attach reserves a window VA + an
// ANON_LAZY VMA but commits NO pages (page_count stays 0 -- the free reservation);
// the I-32 VMA-count axis IS charged. The fault-side demand-zero behavior is covered
// in test_demand_page (lazy_zero_fill / decommit_refault / charge_on_fault_oom).
void test_sys_burrow_attach_lazy_window_va(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");

    s64 r = sys_burrow_attach_lazy_for_proc(p, PAGE_SIZE);
    TEST_ASSERT(r > 0, "lazy attach returned a non-positive result");
    u64 va = (u64)r;
    TEST_ASSERT(in_window(va), "lazy attach VA outside the burrow window");
    TEST_ASSERT((va & (PAGE_SIZE - 1)) == 0, "lazy attach VA not page-aligned");

    struct Vma *vma = vma_lookup(p, va);
    TEST_ASSERT(vma != NULL, "no VMA at the lazy-attached VA");
    TEST_EXPECT_EQ(vma->vaddr_start, va,             "lazy VMA start == attach VA");
    TEST_EXPECT_EQ(vma->vaddr_end,   va + PAGE_SIZE, "lazy VMA spans one page");
    TEST_EXPECT_EQ(vma->prot,        VMA_PROT_RW,    "lazy VMA prot is RW");

    // Tier 1: the VMA owns the Burrow -- mapping_count 1, handle_count 0.
    struct Burrow *b = vma->burrow;
    TEST_ASSERT(b != NULL, "lazy VMA has no backing Burrow");
    TEST_EXPECT_EQ(burrow_mapping_count(b), 1, "lazy Burrow mapping_count == 1");
    TEST_EXPECT_EQ(burrow_handle_count(b),  0, "lazy Burrow handle_count == 0");

    // A lazy reservation commits no pages (page_count 0) but charges the VMA axis.
    TEST_EXPECT_EQ((u64)p->as->page_count, 0ull, "lazy attach charges no pages (free reservation)");
    TEST_EXPECT_EQ((u64)p->as->vma_count,  1ull, "lazy attach charges one VMA (I-32 4th axis)");

    drop_proc(p);
}

// Audit F1 regression: a LAZY reservation must NOT be capped at the eager
// BURROW_ATTACH_MAX (256 MiB) -- a lazy region commits no pages at attach, so the
// reservation can be large (Go-stock reserves a ~512-MiB page-summary). The lazy
// cap is BURROW_RESERVE_MAX (B-1a': the whole burrow window). Pre-fix, the lazy
// attach reused the 256-MiB eager cap and -1'd a 512-MiB reservation, making the
// #321 Go-stock proof impossible.
void test_sys_burrow_attach_lazy_large(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");

    // 512 MiB -- ABOVE the eager 256-MiB cap, BELOW the 1-GiB reservation cap. The
    // eager SYS_BURROW_ATTACH would -1 this; the lazy attach must SUCCEED, committing
    // NO pages (the free reservation -> page_count stays 0).
    const u64 BIG = 512ull * 1024 * 1024;
    s64 r = sys_burrow_attach_lazy_for_proc(p, BIG);
    TEST_ASSERT(r > 0, "lazy attach of 512 MiB (> BURROW_ATTACH_MAX) must succeed");
    u64 va = (u64)r;
    TEST_ASSERT(in_window(va), "big lazy attach VA in the burrow window");
    struct Vma *vma = vma_lookup(p, va);
    TEST_ASSERT(vma != NULL && vma->vaddr_end - vma->vaddr_start == BIG,
        "the 512-MiB VMA spans the whole reservation");
    TEST_EXPECT_EQ((u64)p->as->page_count, 0ull,
        "a 512-MiB lazy reservation commits NO pages (page_count 0)");

    // Above BURROW_RESERVE_MAX (the window) is still rejected: no reservation
    // can be longer than the address space it lives in.
    TEST_EXPECT_EQ(sys_burrow_attach_lazy_for_proc(p, BURROW_RESERVE_MAX + PAGE_SIZE),
                   -1L, "lazy attach above BURROW_RESERVE_MAX rejected");

    drop_proc(p);
}

// CL-4: the dual-ABI length selection. SYS_BURROW_ATTACH_LAZY accepts the
// native 1-arg form AND the Linux 6-arg anon-mmap form (musl's __init_tls
// issues the latter raw). The gate must honour the 6-arg reading ONLY for an
// anonymous-private request: the pouch wrapper's file-backed / MAP_FIXED
// refusals are libc-side, so a direct syscall(SYS_mmap, ...) would otherwise
// get anonymous zero pages where it asked for a FILE -- silently wrong data
// where pre-CL-4 it was a loud MAP_FAILED (ARCH 6.5).
void test_sys_burrow_lazy_len_from_args(void) {
    enum { MAP_PRIVATE = 0x02, MAP_FIXED = 0x10, MAP_ANON = 0x20 };
    const u64 LEN = 64ull * 1024;
    const u64 NOFD = (u64)(s64)-1;

    // Native 1-arg: length in x0, x1..x5 undefined -- must ignore them entirely.
    TEST_EXPECT_EQ(burrow_lazy_len_from_args(LEN, 0xdeadbeef, 0xdeadbeef, 7),
                   LEN, "native 1-arg takes x0 regardless of the other regs");

    // Linux 6-arg anonymous-private (what __init_tls issued before pouch 0046,
    // and a binary linked against that libc still issues): length from x1.
    TEST_EXPECT_EQ(burrow_lazy_len_from_args(0, LEN, MAP_ANON | MAP_PRIVATE, NOFD),
                   LEN, "6-arg anonymous-private takes the length from x1");

    // FILE-BACKED must fail closed -- this is the F1 regression.
    TEST_EXPECT_EQ(burrow_lazy_len_from_args(0, LEN, MAP_PRIVATE, 7),
                   0ull, "6-arg file-backed mmap refused (no anonymous fallback)");

    // MAP_FIXED picks the VA; the kernel chooses, so refuse.
    TEST_EXPECT_EQ(burrow_lazy_len_from_args(0, LEN, MAP_ANON | MAP_FIXED, NOFD),
                   0ull, "6-arg MAP_FIXED refused");

    // Anonymous but carrying a real fd is malformed -- refuse rather than guess.
    TEST_EXPECT_EQ(burrow_lazy_len_from_args(0, LEN, MAP_ANON | MAP_PRIVATE, 3),
                   0ull, "6-arg anonymous with a real fd refused");

    // The native wrappers pin x1 = 0, so a native length of 0 stays a clean
    // reject instead of depending on whatever the compiler left in x1.
    TEST_EXPECT_EQ(burrow_lazy_len_from_args(0, 0, 0, NOFD),
                   0ull, "length 0 with x1 pinned 0 stays a reject");
}

// =============================================================================
// DISTRO D-3b -- the MAP_FIXED split/replace surgery.
//
// This is the audit-bearing half of D-3b: it is the FIRST producer of a
// non-zero vma->burrow_offset in the tree (grep says every other vma_alloc call
// passes a literal 0, or copies one that can only be 0), so the arithmetic these
// cases exercise has never run in production before.
//
// Every case asserts BYTE IDENTITY on the survivors, not merely their bounds. A
// split that gets the bounds right and the offset wrong yields a VMA that looks
// perfect and serves the wrong page -- which is precisely the corruption the
// #190 fix exists to refuse, arriving from the other direction.
// =============================================================================

#define D3B_PAGES 8
#define D3B_LEN   ((u64)D3B_PAGES * PAGE_SIZE)

// Attach an 8-page lazy anon mapping and return its base, or 0 on failure --
// TEST_ASSERT returns void, so the assertion belongs at each call site. The VMA
// this produces has burrow_offset 0, which is what every real mapping in the
// tree looked like before D-3b.
static u64 d3b_base(struct Proc *p) {
    s64 r = sys_burrow_attach_lazy_for_proc(p, D3B_LEN);
    return r > 0 ? (u64)r : 0;
}

// Replace the TAIL of a VMA: survivor on the left, no right remainder. This is
// the shape EVERY real split takes on the stock Alpine rootfs -- map_library's
// span ends exactly at the last PT_LOAD's page-rounded end, so the overlay
// always reaches the end of the reservation.
void test_burrow_map_fixed_split_left(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");
    u64 base = d3b_base(p);
    TEST_ASSERT(base != 0, "lazy attach failed");

    // Replace the last 3 pages.
    u64 cut = base + 5 * PAGE_SIZE;
    struct Burrow *nb = fresh_anon(3 * PAGE_SIZE);
    TEST_ASSERT(nb != NULL, "anon create failed");
    TEST_EXPECT_EQ(map_fixed_locked(p, nb, cut, 3 * PAGE_SIZE, VMA_PROT_RW, 0),
                   0, "tail replace must succeed");
    burrow_unref(nb);

    struct Vma *left = vma_lookup(p, base);
    struct Vma *mid  = vma_lookup(p, cut);
    TEST_ASSERT(left && mid, "both pieces must exist");
    TEST_ASSERT(left != mid, "the pieces must be distinct VMAs");
    TEST_EXPECT_EQ(left->vaddr_start, base, "left keeps the original start");
    TEST_EXPECT_EQ(left->vaddr_end,   cut,  "left ends at the cut");
    TEST_EXPECT_EQ(mid->vaddr_start,  cut,  "mid starts at the cut");
    TEST_EXPECT_EQ(mid->vaddr_end, base + D3B_LEN, "mid runs to the old end");
    TEST_ASSERT(mid->burrow == nb, "mid carries the NEW backing");

    // The left survivor's bytes are untouched: same Burrow, same identity.
    TEST_EXPECT_EQ(left->burrow_offset, 0ull, "left keeps offset 0");
    TEST_EXPECT_EQ(byte_identity(left, base + 4 * PAGE_SIZE),
                   4ull * PAGE_SIZE, "left byte identity unchanged");

    drop_proc(p);
}

// Replace the HEAD: survivor on the right. THE CASE THAT MOVES burrow_offset --
// the right remainder must advance its offset by exactly the same delta as its
// start, or every byte it serves is shifted.
void test_burrow_map_fixed_split_right(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");
    u64 base = d3b_base(p);
    TEST_ASSERT(base != 0, "lazy attach failed");

    u64 cut = base + 3 * PAGE_SIZE;             // replace the first 3 pages
    struct Burrow *nb = fresh_anon(3 * PAGE_SIZE);
    TEST_ASSERT(nb != NULL, "anon create failed");
    TEST_EXPECT_EQ(map_fixed_locked(p, nb, base, 3 * PAGE_SIZE, VMA_PROT_RW, 0),
                   0, "head replace must succeed");
    burrow_unref(nb);

    struct Vma *mid   = vma_lookup(p, base);
    struct Vma *right = vma_lookup(p, cut);
    TEST_ASSERT(mid && right, "both pieces must exist");
    TEST_ASSERT(mid != right, "the pieces must be distinct VMAs");
    TEST_EXPECT_EQ(mid->vaddr_start,   base, "mid starts at the base");
    TEST_EXPECT_EQ(mid->vaddr_end,     cut,  "mid ends at the cut");
    TEST_EXPECT_EQ(right->vaddr_start, cut,  "right starts at the cut");
    TEST_EXPECT_EQ(right->vaddr_end, base + D3B_LEN, "right runs to the old end");

    // THE LOAD-BEARING ASSERTION. Before the split, base+5*PAGE named byte
    // 5*PAGE of the Burrow. It must still.
    TEST_EXPECT_EQ(right->burrow_offset, 3ull * PAGE_SIZE,
                   "right advances its offset by the cut delta");
    TEST_EXPECT_EQ(byte_identity(right, base + 5 * PAGE_SIZE),
                   5ull * PAGE_SIZE, "right byte identity unchanged by the split");
    TEST_EXPECT_EQ(byte_identity(right, cut), 3ull * PAGE_SIZE,
                   "the first surviving page still names its own byte");

    drop_proc(p);
}

// Replace the MIDDLE: survivors on BOTH sides. Unreachable from the stock
// rootfs (see the left-split note), so this is its only coverage.
void test_burrow_map_fixed_split_three_way(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");
    u64 base = d3b_base(p);
    TEST_ASSERT(base != 0, "lazy attach failed");

    u64 lo = base + 2 * PAGE_SIZE, hi = base + 5 * PAGE_SIZE;
    struct Burrow *nb = fresh_anon(hi - lo);
    TEST_ASSERT(nb != NULL, "anon create failed");
    TEST_EXPECT_EQ(map_fixed_locked(p, nb, lo, (size_t)(hi - lo), VMA_PROT_RW, 0),
                   0, "interior replace must succeed");
    burrow_unref(nb);

    struct Vma *left  = vma_lookup(p, base);
    struct Vma *mid   = vma_lookup(p, lo);
    struct Vma *right = vma_lookup(p, hi);
    TEST_ASSERT(left && mid && right, "all three pieces must exist");
    TEST_ASSERT(left != mid && mid != right && left != right,
                "the three pieces must be distinct VMAs");
    TEST_EXPECT_EQ(left->vaddr_end,     lo, "left ends at the low cut");
    TEST_EXPECT_EQ(mid->vaddr_start,    lo, "mid starts at the low cut");
    TEST_EXPECT_EQ(mid->vaddr_end,      hi, "mid ends at the high cut");
    TEST_EXPECT_EQ(right->vaddr_start,  hi, "right starts at the high cut");
    TEST_EXPECT_EQ(right->vaddr_end, base + D3B_LEN, "right runs to the old end");

    // Both survivors keep byte identity, and they are backed by the SAME
    // Burrow -- the split did not duplicate it.
    TEST_ASSERT(left->burrow == right->burrow, "survivors share the old Burrow");
    TEST_EXPECT_EQ(byte_identity(left,  base + PAGE_SIZE),     1ull * PAGE_SIZE,
                   "left byte identity unchanged");
    TEST_EXPECT_EQ(byte_identity(right, base + 6 * PAGE_SIZE), 6ull * PAGE_SIZE,
                   "right byte identity unchanged");

    drop_proc(p);
}

// Replace the WHOLE VMA: no remainder. The one case that removes the old VMA,
// and therefore the one whose rollback has to put a mapping back.
void test_burrow_map_fixed_exact_cover(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");
    u64 base = d3b_base(p);
    TEST_ASSERT(base != 0, "lazy attach failed");

    struct Burrow *nb = fresh_anon(D3B_LEN);
    TEST_ASSERT(nb != NULL, "anon create failed");
    TEST_EXPECT_EQ(map_fixed_locked(p, nb, base, (size_t)D3B_LEN, VMA_PROT_RW, 0),
                   0, "exact-cover replace must succeed");

    struct Vma *only = vma_lookup(p, base);
    TEST_ASSERT(only != NULL, "the replacement must exist");
    TEST_EXPECT_EQ(only->vaddr_start, base,            "start preserved");
    TEST_EXPECT_EQ(only->vaddr_end,   base + D3B_LEN,  "end preserved");
    TEST_ASSERT(only->burrow == nb, "the new backing replaced the old");
    // The mapping now owns the Burrow (mapping_count 1); our construction ref
    // is still outstanding, so drop it and confirm the mapping keeps it alive.
    TEST_EXPECT_EQ(burrow_mapping_count(nb), 1, "exactly one mapping");
    burrow_unref(nb);
    TEST_ASSERT(vma_lookup(p, base) != NULL, "the mapping survives the unref");

    drop_proc(p);
}

// A non-zero burrow_offset on the REPLACEMENT is carried through verbatim --
// this is what lets a caller name a window into the middle of a backing object.
void test_burrow_map_fixed_carries_offset(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");
    u64 base = d3b_base(p);
    TEST_ASSERT(base != 0, "lazy attach failed");

    struct Burrow *nb = fresh_anon(4 * PAGE_SIZE);
    TEST_ASSERT(nb != NULL, "anon create failed");
    u64 cut = base + 2 * PAGE_SIZE;
    TEST_EXPECT_EQ(map_fixed_locked(p, nb, cut, 2 * PAGE_SIZE, VMA_PROT_RW,
                                    2 * PAGE_SIZE),
                   0, "offset replace must succeed");
    burrow_unref(nb);

    struct Vma *mid = vma_lookup(p, cut);
    TEST_ASSERT(mid != NULL, "the replacement must exist");
    TEST_EXPECT_EQ(mid->burrow_offset, 2ull * PAGE_SIZE, "offset carried verbatim");
    TEST_EXPECT_EQ(byte_identity(mid, cut), 2ull * PAGE_SIZE,
                   "the window names the requested byte, not byte 0");

    drop_proc(p);
}

// Every refusal, and each one asserted to have changed NOTHING. A surgery that
// refuses but has already cut is worse than one that never ran.
void test_burrow_map_fixed_refusals(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");
    u64 base = d3b_base(p);
    TEST_ASSERT(base != 0, "lazy attach failed");

    struct Burrow *nb = fresh_anon(D3B_LEN);
    TEST_ASSERT(nb != NULL, "anon create failed");

    // NOTE an unmapped target is NOT here, and that is the #196 correction: a
    // fixed map into free space SUCCEEDS (Linux places it there rather than
    // failing). burrow.map_fixed_into_free_space covers it positively -- and
    // since B-1a' a window that overruns or straddles a mapping is served too
    // (the range detach trims it; the served overrun is at the end of this test).

    // Misaligned address and length.
    TEST_ASSERT(map_fixed_locked(p, nb, base + 1, PAGE_SIZE, VMA_PROT_RW, 0) != 0,
                "a misaligned address is refused");
    TEST_ASSERT(map_fixed_locked(p, nb, base, PAGE_SIZE + 1, VMA_PROT_RW, 0) != 0,
                "a misaligned length is refused");
    TEST_ASSERT(map_fixed_locked(p, nb, base, 0, VMA_PROT_RW, 0) != 0,
                "a zero length is refused");

    // W+X: vma_alloc rejects it, and the surgery must surface that as a clean
    // refusal rather than a half-applied split (I-12).
    TEST_ASSERT(map_fixed_locked(p, nb, base + PAGE_SIZE, PAGE_SIZE,
                                 VMA_PROT_WRITE | VMA_PROT_EXEC | VMA_PROT_READ,
                                 0) != 0,
                "a W+X replacement is refused");

    // A SHARED_IN mapping the window would CUT is refused (EACCES): it is
    // another Proc's memory whose exact span is what the sharer's teardown
    // matches. Set the flag directly -- building a real shared mapping here
    // would test burrow_share_into, not this. (A COW survivor is served since
    // B-1a': the per-page share counts make a cut sound, as the protect path
    // already relies on -- protect.cow_split_then_break.)
    struct Vma *v = vma_lookup(p, base);
    TEST_ASSERT(v != NULL, "the base VMA must exist");
    u32 saved = v->flags;
    v->flags = VMA_FLAG_SHARED_IN;
    TEST_EXPECT_EQ(map_fixed_locked(p, nb, base + PAGE_SIZE, PAGE_SIZE,
                                    VMA_PROT_RW, 0), -(int)T_E_ACCES,
                   "a window cutting a SHARED_IN mapping is refused (EACCES)");
    v->flags = saved;

    // NOTHING above may have cut. One VMA, original bounds, original identity.
    struct Vma *still = vma_lookup(p, base);
    TEST_ASSERT(still != NULL, "the original mapping must survive every refusal");
    TEST_EXPECT_EQ(still->vaddr_start, base,           "start untouched");
    TEST_EXPECT_EQ(still->vaddr_end,   base + D3B_LEN, "end untouched");
    TEST_EXPECT_EQ(still->burrow_offset, 0ull,         "offset untouched");
    TEST_ASSERT(vma_lookup(p, base + 7 * PAGE_SIZE) == still,
                "the whole span is still ONE VMA -- no refusal left a seam");

    // B-1a': a window overrunning the mapping's end is SERVED -- the range
    // detach trims the tail and the new mapping lands across the old end.
    _Static_assert(D3B_LEN > 6 * PAGE_SIZE && D3B_LEN < 10 * PAGE_SIZE,
                   "the overrun window must start inside the mapping and end past it");
    TEST_EXPECT_EQ(map_fixed_locked(p, nb, base + 6 * PAGE_SIZE, 4 * PAGE_SIZE,
                                    VMA_PROT_RW, 0), 0,
                   "a window overrunning the VMA is served");
    struct Vma *head = vma_lookup(p, base);
    struct Vma *win  = vma_lookup(p, base + 6 * PAGE_SIZE);
    TEST_ASSERT(head != NULL && head->vaddr_end == base + 6 * PAGE_SIZE,
                "the old mapping keeps its head, trimmed at the window");
    TEST_ASSERT(win != NULL && win->burrow == nb &&
                win->vaddr_end == base + 10 * PAGE_SIZE,
                "the window is the new mapping, across the old end");

    burrow_unref(nb);
    drop_proc(p);
}

// Successive overlays compose, which is what map_library actually does: the
// span is cut once per PT_LOAD past the lowest, each cut landing inside the
// remainder the previous one left.
void test_burrow_map_fixed_successive(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");
    u64 base = d3b_base(p);
    TEST_ASSERT(base != 0, "lazy attach failed");

    struct Burrow *a = fresh_anon(2 * PAGE_SIZE);
    struct Burrow *b = fresh_anon(2 * PAGE_SIZE);
    TEST_ASSERT(a && b, "anon create failed");

    // First overlay: pages 2-3. Second: pages 6-7, inside the right remainder.
    TEST_EXPECT_EQ(map_fixed_locked(p, a, base + 2 * PAGE_SIZE, 2 * PAGE_SIZE,
                                    VMA_PROT_RW, 0), 0, "first overlay");
    TEST_EXPECT_EQ(map_fixed_locked(p, b, base + 6 * PAGE_SIZE, 2 * PAGE_SIZE,
                                    VMA_PROT_RW, 0), 0, "second overlay");
    burrow_unref(a);
    burrow_unref(b);

    // Four pieces: [0,2) old, [2,4) a, [4,6) old, [6,8) b.
    struct Vma *p0 = vma_lookup(p, base);
    struct Vma *p1 = vma_lookup(p, base + 2 * PAGE_SIZE);
    struct Vma *p2 = vma_lookup(p, base + 4 * PAGE_SIZE);
    struct Vma *p3 = vma_lookup(p, base + 6 * PAGE_SIZE);
    TEST_ASSERT(p0 && p1 && p2 && p3, "all four pieces must exist");
    TEST_ASSERT(p0 != p1 && p1 != p2 && p2 != p3, "pieces must be distinct");
    TEST_EXPECT_EQ(p0->vaddr_end,   base + 2 * PAGE_SIZE, "piece 0 bounds");
    TEST_EXPECT_EQ(p1->vaddr_end,   base + 4 * PAGE_SIZE, "piece 1 bounds");
    TEST_EXPECT_EQ(p2->vaddr_start, base + 4 * PAGE_SIZE, "piece 2 bounds");
    TEST_EXPECT_EQ(p2->vaddr_end,   base + 6 * PAGE_SIZE, "piece 2 end");
    TEST_EXPECT_EQ(p3->vaddr_start, base + 6 * PAGE_SIZE, "piece 3 bounds");

    // The two OLD survivors both still name their own bytes, though only one of
    // them ever had its offset moved.
    TEST_ASSERT(p0->burrow == p2->burrow, "both survivors share the old Burrow");
    TEST_EXPECT_EQ(byte_identity(p0, base + PAGE_SIZE),     1ull * PAGE_SIZE,
                   "survivor 0 byte identity");
    TEST_EXPECT_EQ(byte_identity(p2, base + 5 * PAGE_SIZE), 5ull * PAGE_SIZE,
                   "survivor 2 byte identity after TWO overlays");

    drop_proc(p);
}

// A MAP_FIXED into FREE space -- no VMA to split. THE CASE THE SPLIT TESTS
// ABOVE ARE STRUCTURALLY BLIND TO: each of them attaches a mapping first, so
// none could ever reach the no-covering-VMA arm. That blindness is exactly how
// #196 shipped past a green suite and was caught only by the in-guest probe.
//
// Linux MAP_FIXED does not require the range to be mapped already; refusing
// here made the shell answer ENOMEM, which an allocator reads as OOM.
void test_burrow_map_fixed_into_free_space(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");

    // Anchor inside the burrow window, then map at a DISTANT free address so
    // nothing covers it. The anchor exists only to prove the address space is
    // otherwise live -- the target itself must be unmapped.
    u64 anchor = d3b_base(p);
    TEST_ASSERT(anchor != 0, "lazy attach failed");
    u64 target = anchor + 256 * PAGE_SIZE;
    TEST_ASSERT(vma_lookup(p, target) == NULL, "the target must be unmapped");

    struct Burrow *nb = fresh_anon(2 * PAGE_SIZE);
    TEST_ASSERT(nb != NULL, "anon create failed");
    TEST_EXPECT_EQ(map_fixed_locked(p, nb, target, 2 * PAGE_SIZE, VMA_PROT_RW, 0),
                   0, "a fixed map into free space must SUCCEED, not ENOMEM");
    burrow_unref(nb);

    struct Vma *v = vma_lookup(p, target);
    TEST_ASSERT(v != NULL, "the mapping must exist at the requested address");
    TEST_EXPECT_EQ(v->vaddr_start, target, "it lands EXACTLY where asked");
    TEST_EXPECT_EQ(v->vaddr_end, target + 2 * PAGE_SIZE, "with the asked span");
    TEST_ASSERT(v->burrow == nb, "backed by the requested Burrow");

    // The anchor is untouched -- a free-space map splits nothing.
    struct Vma *a = vma_lookup(p, anchor);
    TEST_ASSERT(a != NULL, "the anchor survives");
    TEST_EXPECT_EQ(a->vaddr_end, anchor + D3B_LEN, "the anchor was not cut");

    // B-1a': a range that starts free and runs INTO an existing VMA is served
    // -- the range detach trims the anchor's head and the new mapping lands
    // across its old start (Linux MAP_FIXED semantics; #199's refusal ended).
    struct Burrow *ob = fresh_anon(4 * PAGE_SIZE);
    TEST_ASSERT(ob != NULL, "anon create failed");
    TEST_EXPECT_EQ(map_fixed_locked(p, ob, anchor - 2 * PAGE_SIZE, 4 * PAGE_SIZE,
                                    VMA_PROT_RW, 0), 0,
                   "a range straddling a VMA's start is served");
    struct Vma *ov = vma_lookup(p, anchor - 2 * PAGE_SIZE);
    TEST_ASSERT(ov != NULL && ov->burrow == ob &&
                ov->vaddr_end == anchor + 2 * PAGE_SIZE,
                "the new mapping spans the straddle");
    TEST_ASSERT(vma_lookup(p, anchor + 2 * PAGE_SIZE) == a,
                "the anchor survives as its own tail");
    TEST_EXPECT_EQ(a->vaddr_start, anchor + 2 * PAGE_SIZE, "trimmed at the window's end");
    TEST_EXPECT_EQ(byte_identity(a, anchor + 2 * PAGE_SIZE), 2ull * PAGE_SIZE,
                   "its offset moved by the same delta -- every surviving byte kept its identity");
    burrow_unref(ob);

    drop_proc(p);
}

// =============================================================================
// #199 (D-3c): sys_munmap_range_for_proc -- the range detach the phenotype
// munmap row serves. D-3b's split turns one library map into 2-3 VMAs; musl's
// unmap_library munmaps the WHOLE span in one call, which the exact-match
// detach refused, leaking the library. B-1a' made it the Linux range form
// outright: every VMA wholly inside goes, a straddled one is trimmed, an empty
// range succeeds (Linux no-op).
// =============================================================================

// The musl unmap_library shape: a lazy reservation cut into three VMAs by a
// MAP_FIXED overlay, then ONE whole-span munmap. All three go; the space is
// reusable; the I-32 counters return to their pre-attach values.
void test_burrow_munmap_range_tiled(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");
    u32 pages0 = p->as->page_count;
    u32 vmas0  = p->as->vma_count;

    u64 base = d3b_base(p);
    TEST_ASSERT(base != 0, "lazy attach failed");

    // Cut [base+2P, base+5P) out of the middle: left | mid | right = 3 VMAs.
    u64 cut = base + 2 * PAGE_SIZE;
    struct Burrow *nb = fresh_anon(3 * PAGE_SIZE);
    TEST_ASSERT(nb != NULL, "anon create failed");
    TEST_EXPECT_EQ(map_fixed_locked(p, nb, cut, 3 * PAGE_SIZE, VMA_PROT_RW, 0),
                   0, "three-way split must succeed");
    burrow_unref(nb);
    TEST_ASSERT(vma_lookup(p, base) && vma_lookup(p, cut) &&
                vma_lookup(p, base + 5 * PAGE_SIZE), "three pieces exist");

    // The musl call: munmap(dso->map, dso->map_len) -- the WHOLE span.
    TEST_EXPECT_EQ(sys_munmap_range_for_proc(p, base, D3B_LEN), 0,
                   "whole-span munmap over 3 VMAs succeeds");
    TEST_ASSERT(vma_lookup(p, base) == NULL, "left piece gone");
    TEST_ASSERT(vma_lookup(p, cut) == NULL, "mid piece gone");
    TEST_ASSERT(vma_lookup(p, base + 5 * PAGE_SIZE) == NULL, "right piece gone");

    // The counters return to baseline: the lazy pieces refund their resident
    // count (0 -- nothing faulted) and the eager mid refunds only a RECORDED
    // charge (none -- the test mapped it directly, nothing billed page_count),
    // the #122 positive-allowlist working as attribution.
    TEST_EXPECT_EQ((u64)p->as->page_count, (u64)pages0, "page axis back to baseline");
    TEST_EXPECT_EQ((u64)p->as->vma_count,  (u64)vmas0,  "VMA axis back to baseline");

    // The space is genuinely free: a fresh attach can land again.
    u64 again = d3b_base(p);
    TEST_ASSERT(again != 0, "the range is reusable after the range munmap");

    drop_proc(p);
}

// B-1a': a range that cuts INTO a VMA (its start lies outside) is the Linux
// partial unmap, and it is served: the straddled mapping is trimmed to what
// lies outside the range and the one wholly inside goes -- in one locked pass,
// nothing half-done. (Before B-1a' this was refused whole.)
void test_burrow_munmap_range_partial_trims(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");
    u64 base = d3b_base(p);
    TEST_ASSERT(base != 0, "lazy attach failed");
    u32 vmas0 = p->as->vma_count;

    u64 cut = base + 4 * PAGE_SIZE;
    struct Burrow *nb = fresh_anon(4 * PAGE_SIZE);
    TEST_ASSERT(nb != NULL, "anon create failed");
    TEST_EXPECT_EQ(map_fixed_locked(p, nb, cut, 4 * PAGE_SIZE, VMA_PROT_RW, 0),
                   0, "tail replace must succeed");
    burrow_unref(nb);
    TEST_EXPECT_EQ((u64)p->as->vma_count, (u64)vmas0 + 1, "two mappings after the overlay");

    // [base+P, end): the first VMA straddles the range's left edge -- it is
    // trimmed to [base, base+P); the SECOND lies wholly inside and goes.
    TEST_EXPECT_EQ(sys_munmap_range_for_proc(p, base + PAGE_SIZE,
                                             D3B_LEN - PAGE_SIZE),
                   0, "a boundary-straddling range is served (partial unmap)");
    struct Vma *left = vma_lookup(p, base);
    TEST_ASSERT(left != NULL, "the straddled VMA survives as its head");
    TEST_EXPECT_EQ(left->vaddr_end, base + PAGE_SIZE, "trimmed at the range's start");
    TEST_ASSERT(vma_lookup(p, base + PAGE_SIZE) == NULL, "the cut part is gone");
    TEST_ASSERT(vma_lookup(p, cut) == NULL, "the wholly-inside VMA is gone");
    TEST_EXPECT_EQ((u64)p->as->vma_count, (u64)vmas0, "one mapping remains");

    drop_proc(p);
}

// Linux munmap over nothing is a success no-op. The exact-match detach called
// this -1; the phenotype row needs the honest 0.
void test_burrow_munmap_range_empty_ok(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");

    // A window inside the attach range with nothing mapped: find one by
    // attaching, remembering, and detaching -- the hole left behind is known
    // to be inside the window bounds.
    u64 base = d3b_base(p);
    TEST_ASSERT(base != 0, "lazy attach failed");
    TEST_EXPECT_EQ(sys_burrow_detach_for_proc(p, base, D3B_LEN), 0,
                   "exact detach clears the range");

    TEST_EXPECT_EQ(sys_munmap_range_for_proc(p, base, D3B_LEN), 0,
                   "munmap of an empty range is the Linux no-op success");

    drop_proc(p);
}

// =============================================================================
// #F1 (D-3c FOCUSED round): the teardown twin of #193. A FILE Burrow's free
// reaches spoor_clunk -> dev->close, which may sleep (a 9P Tclunk); the detach
// / munmap / drain paths run under as->lock, so an INLINE free is the
// lock-across-sleep extinction. The fix defers the free past the unlock.
//
// This does not need a REAL sleep to discriminate: a stub Dev's .close records
// current_thread()->preempt_count at free time. Pre-fix the free runs under
// as->lock (spin_lock bumped preempt_count -> the hook sees >= 1); post-fix it
// runs after the unlock (0). The assertion is on the RECORDED value, so it is
// deterministic rather than relying on an actual sleep to trip the extinction.
// =============================================================================

static int g_f1_close_calls   = 0;
static u32 g_f1_close_preempt = 0xffffffffu;   // sentinel: "close never ran"

static int f1_stub_close(struct Spoor *c) {
    (void)c;
    g_f1_close_calls++;
    struct Thread *t = current_thread();
    g_f1_close_preempt = t ? t->preempt_count : 0xdeadu;
    return 0;
}

// A minimal read so the FILE Burrow's backing Dev is byte-I/O-able (never
// actually read here -- the mapping is torn down before any fault).
static long f1_stub_read(struct Spoor *c, void *buf, long n, s64 off) {
    (void)c; (void)off;
    for (long i = 0; i < n; i++) ((u8 *)buf)[i] = 0;
    return n;
}

static struct Dev g_f1_dev = {
    .dc    = 'F',
    .name  = "f1test",
    .read  = f1_stub_read,
    .close = f1_stub_close,
};

// Build a mapped, in-window FILE Burrow whose ONLY ref is the mapping (handle
// dropped) -- so detach's mapping-drop is the last ref and MUST free. Returns
// the VA, or 0 on setup failure.
static u64 f1_map_file(struct Proc *p, u64 va) {
    struct Spoor *s = spoor_alloc(&g_f1_dev);
    if (!s) return 0;
    s->qid.type = QTFILE;
    struct Burrow *v = burrow_create_file(s, 0, PAGE_SIZE, false);   // adopts s
    if (!v) { spoor_clunk(s); return 0; }
    spin_lock(&p->as->lock);
    int rc = burrow_map(p, v, va, PAGE_SIZE, VMA_PROT_READ);
    spin_unlock(&p->as->lock);
    if (rc != 0) { burrow_unref(v); return 0; }
    burrow_unref(v);          // drop the construction handle: mapping is the last ref
    return va;
}

void test_burrow_detach_file_frees_outside_lock(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");

    g_f1_close_calls = 0; g_f1_close_preempt = 0xffffffffu;
    u64 va = f1_map_file(p, EXEC_USER_BURROW_BASE);
    TEST_ASSERT(va != 0, "FILE burrow map setup failed");

    // The exact detach: the mapping-drop is the last ref -> the Burrow frees ->
    // spoor_clunk (last spoor ref) -> f1_stub_close.
    TEST_EXPECT_EQ(sys_burrow_detach_for_proc(p, va, PAGE_SIZE), (s64)0,
                   "detach of a mapped FILE burrow succeeds");
    TEST_EXPECT_EQ(g_f1_close_calls, 1, "the backing Dev's close ran (Burrow freed)");
    TEST_EXPECT_EQ((u64)g_f1_close_preempt, 0ull,
                   "the free ran with as->lock DROPPED (preempt_count 0) -- #F1");

    drop_proc(p);
}

void test_burrow_munmap_range_file_frees_outside_lock(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");

    g_f1_close_calls = 0; g_f1_close_preempt = 0xffffffffu;
    // Two adjacent FILE burrows, torn down by ONE range munmap -- the multi-free
    // path (the deferred_free_next chain), which is exactly the amplified shape
    // (musl's whole-span unmap_library over several segment Images).
    u64 a = f1_map_file(p, EXEC_USER_BURROW_BASE);
    u64 b = f1_map_file(p, EXEC_USER_BURROW_BASE + PAGE_SIZE);
    TEST_ASSERT(a != 0 && b != 0, "two-FILE-burrow setup failed");

    TEST_EXPECT_EQ(sys_munmap_range_for_proc(p, a, 2 * PAGE_SIZE), (s64)0,
                   "range munmap over two FILE burrows succeeds");
    TEST_EXPECT_EQ(g_f1_close_calls, 2, "both backing Devs closed (both freed)");
    TEST_EXPECT_EQ((u64)g_f1_close_preempt, 0ull,
                   "the deferred frees ran with as->lock DROPPED -- #F1");

    drop_proc(p);
}

// D-3c re-audit F5 [P1]: the FOURTH inline-free-under-as->lock site F1 missed --
// vma_replace_range_in's exact-cover arm. A MAP_FIXED that EXACTLY covers an
// existing FILE mapping frees that mapping's Burrow; pre-fix it did so INLINE
// under as->lock (spoor_clunk -> may sleep -> lock-across-sleep extinction).
// The fix defers the replaced Burrow's free past the unlock, like the F1 sites.
// Same discriminator: the stub Dev's .close records preempt_count at free time
// (pre-fix >= 1, held under the lock; post-fix 0, freed after the unlock). Revert-
// probed: restoring the inline `vma_free(old)` at vma.c:360 reddens this leg.
void test_burrow_map_fixed_replace_file_frees_outside_lock(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");

    g_f1_close_calls = 0; g_f1_close_preempt = 0xffffffffu;
    // A mapped FILE burrow at {h:0,m:1} (the bypass shape) -- the OLD mapping the
    // MAP_FIXED will replace.
    u64 va = f1_map_file(p, EXEC_USER_BURROW_BASE);
    TEST_ASSERT(va != 0, "FILE burrow map setup failed");

    // MAP_FIXED exact-cover it with a fresh anon burrow. The replace drops the OLD
    // FILE burrow's last mapping ref -> free -> spoor_clunk -> f1_stub_close.
    // map_fixed_locked frees the handed-back dead Burrow AFTER dropping as->lock
    // (the production pattern), so the close must observe preempt_count 0.
    struct Burrow *nb = fresh_anon(PAGE_SIZE);
    TEST_ASSERT(nb != NULL, "fresh anon burrow alloc failed");
    int rc = map_fixed_locked(p, nb, va, PAGE_SIZE, VMA_PROT_RW, 0);
    TEST_EXPECT_EQ(rc, 0, "MAP_FIXED exact-cover of a FILE mapping succeeds");
    burrow_unref(nb);         // drop the construction handle; the mapping holds it

    TEST_EXPECT_EQ(g_f1_close_calls, 1,
                   "the replaced FILE burrow's backing Dev closed (it was freed)");
    TEST_EXPECT_EQ((u64)g_f1_close_preempt, 0ull,
                   "the replaced-Burrow free ran with as->lock DROPPED -- #F5");

    drop_proc(p);
}

// D-3c re-audit F8 [P3]: vma_replace_range_in must refuse a CODE-alias VMA -- the
// parity the detach core (vma_detach_range_in) enforces for every caller. A CODE
// region is a JIT pair over one charge; MAP_FIXED-replacing one alias would orphan
// its peer (SYS_JIT_DESTROY then refuses it), the I-42 lifetime harm. Unreachable in
// production (MAP_FIXED is phenotype-only, CODE is native-only) -- a parity guard.
// Revert-probe: dropping the CODE check in vma_replace_range_in lets the replace
// succeed (rc 0) and reddens this leg.
void test_burrow_map_fixed_refuses_code_alias(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");

    // A CODE burrow mapped RX in the window -- the JIT-alias shape.
    struct Burrow *code = burrow_create_code(PAGE_SIZE);
    TEST_ASSERT(code != NULL, "burrow_create_code failed");
    u64 va = EXEC_USER_BURROW_BASE;
    spin_lock(&p->as->lock);
    int mrc = burrow_map(p, code, va, PAGE_SIZE, VMA_PROT_READ | VMA_PROT_EXEC);
    spin_unlock(&p->as->lock);
    TEST_EXPECT_EQ(mrc, 0, "map the CODE burrow RX");
    burrow_unref(code);        // drop the construction handle; the mapping holds it

    // MAP_FIXED exact-cover it -- MUST be refused (EACCES), CODE VMA survives intact.
    struct Burrow *nb = fresh_anon(PAGE_SIZE);
    TEST_ASSERT(nb != NULL, "fresh anon burrow alloc failed");
    int rc = map_fixed_locked(p, nb, va, PAGE_SIZE, VMA_PROT_RW, 0);
    TEST_EXPECT_EQ(rc, -(int)T_E_ACCES, "MAP_FIXED over a CODE alias is refused (I-42 parity)");
    burrow_unref(nb);          // refused before any acquire_mapping -> our ref frees it

    struct Vma *vma = vma_lookup(p, va);
    TEST_ASSERT(vma != NULL && vma->burrow == code,
                "the CODE VMA survives the refused replace");

    drop_proc(p);
}

// =============================================================================
// A call that hands out memory which is there owes the page tables too (ARCH 6.5).
// =============================================================================

const char *test_comes_with_its_leaves(struct Proc *p, s64 (*call)(void *), void (*undo)(void *, u64),
                                       void *arg, u64 length, bool write) {
    struct AddrSpace *as = p->as;
    const u32 budget = as->page_budget, tables = as->pgtable_pages;
    const u32 maps = as->vma_count, lent = as->shared_map_pages;
    u32 paid = as->page_count;
#define UNCHANGED() (as->page_count == paid && as->pgtable_pages == tables && as->vma_count == maps && \
                     as->shared_map_pages == lent)
    s64 va = call(arg);
    if (va <= 0) return "the call, with room to spare";
    const u32 cost = as->page_count - paid, for_tables = as->pgtable_pages - tables;
    const u32 beside = as->shared_map_pages;
    undo(arg, (u64)va);
    if (!UNCHANGED()) return "undone, it costs nothing";
    if (!for_tables) return "(premise) it has page tables of its own";

    // What is lent to the space has to fit the same budget, counted apart. With as many pages of
    // its own beforehand it does, and the page tables decide.
    paid += beside;
    as->page_count = paid;
    const char *error = NULL;
    for (u32 room = cost - for_tables; room <= cost && !error; room++) {
        as->page_budget = paid + room;
        va = call(arg);
        if (room < cost && va != -(s64)T_E_NOMEM) error = "short of a page table it is refused";
        else if (room < cost && !UNCHANGED())     error = "and leaves nothing behind";
        else if (room == cost && va <= 0)         error = "with room for just what it costs it is made";
        for (u64 at = 0; !error && va > 0 && at < length; at += PAGE_SIZE)
            if (!mmu_user_pte_admits(as, (u64)va + at, write, !write)) error = "a page has no leaf";
        if (va > 0) undo(arg, (u64)va);
    }
    as->page_budget = budget;
    if (!error && !UNCHANGED()) error = "nothing is left of it";
    as->page_count -= beside;
#undef UNCHANGED
    return error;
}

bool test_tables_first(struct Proc *p) { return sys_burrow_attach_for_proc(p, PAGE_SIZE) > 0; }

struct maker {
    struct Proc *p;
    u64          length;
    hidx_t       fd;
};
static s64 attach_call(void *arg) {
    struct maker *m = arg;
    return sys_burrow_attach_for_proc(m->p, m->length);
}
static void detach_undo(void *arg, u64 va) {
    struct maker *m = arg;
    (void)sys_burrow_detach_for_proc(m->p, va, m->length);
}
static s64 ring_call(void *arg) {
    struct maker *m = arg;
    struct loom_params kp = { 0 };
    int rc = sys_loom_setup_for_proc(m->p, 64, 0, &kp, &m->fd);
    m->length = kp.ring_size;
    return rc ? rc : (s64)kp.ring_va;
}
static void ring_undo(void *arg, u64 va) {
    struct maker *m = arg;
    (void)handle_close(m->p, m->fd);
    detach_undo(arg, va);
}
#define MAKER_DMA_VA 0x140000000ull
static s64 dma_call(void *arg) {
    struct maker *m = arg;
    s64 pa = sys_dma_map_for_proc(m->p, (u64)m->fd, MAKER_DMA_VA, VMA_PROT_RW);
    return pa < 0 && pa != SYS_DMA_MAP_PA_SCATTERED ? pa : (s64)MAKER_DMA_VA;
}
static s64 sealed_call(void *arg) {
    static const u8 code[8] = { 0 };
    struct maker *m = arg;
    u64 va = 0;
    s64 rc = sys_jit_create_sealed_region(m->p, code, 0, sizeof(code), &va);
    return rc ? rc : (s64)va;
}
static void sealed_undo(void *arg, u64 va) {
    struct maker *m = arg;
    (void)sys_jit_destroy_for_proc(m->p, va);
}

// Long enough for two of the last level's tables, and for three pieces.
#define LONG_ATTACH (600u * PAGE_SIZE)

void test_sys_burrow_memory_comes_with_its_leaves(void) {
    struct maker m = { .p = proc_alloc(), .length = PAGE_SIZE };
    TEST_ASSERT(m.p != NULL, "proc_alloc failed");
    m.p->caps = CAP_HW_CREATE | CAP_JIT;
    const char *of[5] = { 0 };
    of[0] = test_comes_with_its_leaves(m.p, attach_call, detach_undo, &m, PAGE_SIZE, true);
    m.length = LONG_ATTACH;
    of[1] = test_comes_with_its_leaves(m.p, attach_call, detach_undo, &m, LONG_ATTACH, true);
    s64 ring = ring_call(&m);
    if (ring > 0) ring_undo(&m, (u64)ring);
    of[2] = ring > 0 && m.length > PAGE_SIZE
          ? test_comes_with_its_leaves(m.p, ring_call, ring_undo, &m, m.length, true) : "(premise) a ring";
    struct KObj_DMA *k = kobj_dma_create_weave(LONG_ATTACH, NULL);
    m.length = LONG_ATTACH;
    m.fd = k ? handle_alloc(m.p, KOBJ_DMA, RIGHT_READ | RIGHT_WRITE | RIGHT_MAP, k) : -1;
    of[3] = m.fd >= 0 ? test_comes_with_its_leaves(m.p, dma_call, detach_undo, &m, m.length, true)
                      : "(premise) a buffer";
    if (m.fd >= 0) (void)handle_close(m.p, m.fd);
    of[4] = test_comes_with_its_leaves(m.p, sealed_call, sealed_undo, &m, PAGE_SIZE, false);
    // An attach is one block of memory, so its leaves name one page after another.
    const s64 va = sys_burrow_attach_for_proc(m.p, LONG_ATTACH);
    struct Vma *v = va > 0 ? vma_lookup(m.p, (u64)va) : NULL;
    bool each = v != NULL;
    for (u64 at = 0; each && at < LONG_ATTACH; at += PAGE_SIZE)
        each = (test_user_leaf(m.p->as->pgtable_root, (u64)va + at) & 0x0000fffffffff000ull) ==
               page_to_pa(v->burrow->pages) + at;
    drop_proc(m.p);
    TEST_ASSERT(!of[0], of[0]);
    TEST_ASSERT(!of[1], of[1]);
    TEST_ASSERT(!of[2], of[2]);
    TEST_ASSERT(!of[3], of[3]);
    TEST_ASSERT(!of[4], of[4]);
    TEST_ASSERT(each, "each leaf names its own page");
}

// A sibling's turn in the gaps of one attach: in gap `at` (from 1), once.
enum beside { DETACHES, PROTECTS, CUTS, REPLACES, FORKS, DIES };
#define CUT_AT (EXEC_USER_BURROW_BASE + 300u * PAGE_SIZE)      // the page that is read-only then
static struct { struct Proc *p; u32 at, seen; enum beside does; s64 rc; } g_beside;
static void beside_the_leaves(struct AddrSpace *as, u64 at) {
    (void)at;
    if (!g_beside.p || as != g_beside.p->as || ++g_beside.seen != g_beside.at) return;
    struct Proc *p = g_beside.p;
    g_beside.p = NULL;                  // its own gaps are not another turn
    if (g_beside.does == DIES) {
        __atomic_store_n(&p->group_exit_msg, "killed", __ATOMIC_RELEASE);
        g_beside.rc = 0;
        return;
    }
    if (g_beside.does == FORKS) {       // a block that may be written to is in no copy
        struct AddrSpace *copy = addrspace_clone(p->as, false);
        g_beside.rc = copy ? -1 : 0;
        if (copy) addrspace_unref(copy);
        return;
    }
    g_beside.rc = g_beside.does == CUTS
                ? sys_burrow_protect_for_proc(p, CUT_AT, PAGE_SIZE, VMA_PROT_READ, 0)
                : g_beside.does == PROTECTS
                ? sys_burrow_protect_for_proc(p, EXEC_USER_BURROW_BASE, LONG_ATTACH, 0, 0)
                : sys_burrow_detach_for_proc(p, EXEC_USER_BURROW_BASE, LONG_ATTACH);
    if (g_beside.does == REPLACES && g_beside.rc == 0)
        g_beside.rc = sys_burrow_attach_lazy_for_proc(p, LONG_ATTACH) == (s64)EXEC_USER_BURROW_BASE ? 0 : -1;
}
static s64 attach_beside(struct Proc *p, u32 at, enum beside does) {
    g_beside.p = p; g_beside.at = at; g_beside.seen = 0; g_beside.does = does; g_beside.rc = -1;
    burrow_piece_pause_hook_for_test(beside_the_leaves);
    s64 va = sys_burrow_attach_for_proc(p, LONG_ATTACH);
    burrow_piece_pause_hook_for_test(NULL);
    g_beside.p = NULL;
    return va;
}

void test_sys_burrow_a_sibling_between_the_leaves(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc failed");
    struct AddrSpace *as = p->as;
    const u64 base = EXEC_USER_BURROW_BASE;
    const u32 backing = (u32)burrow_backing_pages(LONG_ATTACH), budget = as->page_budget;

    // Unmapped after its first piece, and after its second: the attach has its address, and
    // whichever drop is the last gives the pages and their charge back.
    for (u32 gap = 1; gap <= 2; gap++) {
        u64 gone = burrow_total_destroyed();
        s64 va = attach_beside(p, gap, DETACHES);
        TEST_EXPECT_EQ(va, (s64)base, "the attach answers as if the unmap had come after it");
        TEST_EXPECT_EQ(g_beside.rc, 0, "(premise) the sibling unmapped it in the gap");
        TEST_ASSERT(vma_lookup(p, base) == NULL, "nothing is mapped");
        TEST_EXPECT_EQ(as->page_count, 0u, "nothing is charged");
        TEST_EXPECT_EQ(burrow_total_destroyed(), gone + 1, "the pages are back");
    }

    // Protected to none in the gap: the leaves that a touch may not have stay out.
    s64 va = attach_beside(p, 1, PROTECTS);
    TEST_EXPECT_EQ(va, (s64)base, "attached");
    TEST_EXPECT_EQ(g_beside.rc, 0, "(premise) the sibling took its rights away");
    bool any = false;
    for (u64 at = 0; at < LONG_ATTACH; at += PAGE_SIZE)
        any |= test_user_leaf(as->pgtable_root, base + at) != 0;
    TEST_ASSERT(!any, "no page has a leaf, not one either that only the kernel could use");
    TEST_EXPECT_EQ(sys_burrow_detach_for_proc(p, base, LONG_ATTACH), 0, "detached");
    TEST_EXPECT_EQ(as->page_count, 0u, "for nothing");

    // One page made read-only in the gap: each has the leaf that it may have.
    va = attach_beside(p, 1, CUTS);
    TEST_EXPECT_EQ(va, (s64)base, "attached");
    TEST_EXPECT_EQ(g_beside.rc, 0, "(premise) the sibling cut it in three");
    bool each = true;
    for (u64 at = 0; at < LONG_ATTACH; at += PAGE_SIZE)
        each &= mmu_user_pte_admits(as, base + at, base + at != CUT_AT, false);
    TEST_ASSERT(each && !mmu_user_pte_admits(as, CUT_AT, true, false), "every page has its leaf, with its rights");
    TEST_EXPECT_EQ(sys_burrow_detach_for_proc(p, base, LONG_ATTACH), 0, "detached");
    TEST_EXPECT_EQ(as->page_count, 0u, "for nothing");

    // Cut so and refused its last table, it goes in all of its pieces.
    as->page_budget = backing + 3u;
    u64 were = burrow_total_destroyed();
    va = attach_beside(p, 1, CUTS);
    as->page_budget = budget;
    TEST_EXPECT_EQ(va, -(s64)T_E_NOMEM, "short of its last table it is refused");
    TEST_EXPECT_EQ(g_beside.rc, 0, "(premise) the sibling cut it in three");
    TEST_ASSERT(!as->vmas && as->page_count == 0u, "and leaves no piece, nor a charge");
    TEST_EXPECT_EQ(burrow_total_destroyed(), were + 1, "the pages are back");

    // Memory of the sibling's own in its place gets none of its leaves.
    va = attach_beside(p, 1, REPLACES);
    TEST_EXPECT_EQ(va, (s64)base, "attached");
    TEST_EXPECT_EQ(g_beside.rc, 0, "(premise) the sibling put lazy memory there");
    TEST_EXPECT_EQ(as->page_count, 0u, "which nobody has touched");
    TEST_EXPECT_EQ(sys_burrow_detach_for_proc(p, base, LONG_ATTACH), 0, "detached");

    // A fork in the gap is refused, and the rest of the leaves go in.
    va = attach_beside(p, 1, FORKS);
    TEST_EXPECT_EQ(va, (s64)base, "attached");
    TEST_EXPECT_EQ(g_beside.rc, 0, "(premise) the sibling's fork was refused");
    bool all = true;
    for (u64 at = 0; at < LONG_ATTACH; at += PAGE_SIZE)
        all &= mmu_user_pte_admits(as, base + at, true, false);
    TEST_ASSERT(all, "every page may be written to");
    TEST_EXPECT_EQ(sys_burrow_detach_for_proc(p, base, LONG_ATTACH), 0, "detached");
    TEST_EXPECT_EQ(as->page_count, 0u, "for nothing");

    // Refused its last table, which the third piece needs, and unmapped by a sibling while
    // it is on its way out itself: refused, and given back once.
    as->page_budget = backing + 3u;
    u64 gone = burrow_total_destroyed();
    va = attach_beside(p, 3, DETACHES);
    as->page_budget = budget;
    TEST_EXPECT_EQ(va, -(s64)T_E_NOMEM, "short of its last table it is refused");
    TEST_EXPECT_EQ(g_beside.rc, 0, "(premise) the sibling was there first");
    TEST_ASSERT(vma_lookup(p, base) == NULL, "nothing is mapped");
    TEST_EXPECT_EQ(as->page_count, 0u, "nothing is charged");
    TEST_EXPECT_EQ(burrow_total_destroyed(), gone + 1, "the pages are back");
    drop_proc(p);
}

// A thread that is to die is told so between two pieces. The mapping stands, for a sibling
// that lives on to unmap, with the leaves so far and paid for once.
static const char *volatile g_fill_dies;
static void fill_dies_child(void *arg) {
    (void)arg;
    struct Proc *p = current_thread()->proc;
    struct AddrSpace *as = p->as;
    const u64 base = EXEC_USER_BURROW_BASE;
    const u32 had = as->page_count, tables = as->pgtable_pages;
    const s64 rc = attach_beside(p, 1, DIES);
    __atomic_store_n(&p->group_exit_msg, NULL, __ATOMIC_RELEASE);
    const struct Vma *v = vma_lookup(p, base);
    const char *error = NULL;
    if (g_beside.rc != 0 || rc != -(s64)T_E_IO)             error = "it stops between two pieces";
    else if (!v || v->vaddr_end - v->vaddr_start != LONG_ATTACH) error = "what it has mapped stands";
    else if (!mmu_user_pte_admits(as, base + 255u * PAGE_SIZE, true, false) ||
             mmu_user_pte_admits(as, base + 256u * PAGE_SIZE, true, false)) error = "with its first piece";
    else if (as->page_count != had + (u32)burrow_backing_pages(LONG_ATTACH) + (as->pgtable_pages - tables))
        error = "paid for once";
    else if (sys_burrow_detach_for_proc(p, base, LONG_ATTACH) != 0 || as->page_count != had)
        error = "and an unmap gives all of it back";
    g_fill_dies = error;
    exits("ok");
}
void test_sys_burrow_dying_between_the_leaves(void) {
    g_fill_dies = "the child did not get here";
    int status = -1, pid = rfork(RFPROC, fill_dies_child, NULL);
    const int ended = pid > 0 ? wait_pid(&status) : -1;
    TEST_ASSERT(pid > 0 && ended == pid && status == 0, "fixture: a child");
    TEST_ASSERT(!g_fill_dies, g_fill_dies);
}
