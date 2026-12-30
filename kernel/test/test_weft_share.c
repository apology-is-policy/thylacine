// Weft-6a-2: the share_id registry + the SYS_WEFT_SHARE handler + the per-flow
// ring binding lifetime (kernel/weft.c + kernel/syscall.c; NET-THROUGHPUT.md
// section 6).
//
//   weft.share_register_claim
//     register -> a fresh share_id; claim consumes it exactly once (a replay
//     returns NULL); the claim TRANSFERS the registration pin (handle_count) to
//     the caller, who then frees the ring with the final unref.
//
//   weft.share_full
//     The registry is bounded: fill it, the next register returns 0 (the flow
//     stays byte-copy) without leaking a pin. release_owner GCs every entry.
//
//   weft.share_owner_gc
//     release_owner(A) drops the pins of A's un-claimed shares ONLY -- a second
//     owner B's shares survive (the netd-death backstop, weft.tla
//     ShareBoundedByFlow).
//
//   weft.syscall_share
//     sys_weft_share_for_proc over a real attached ring: the happy path mints a
//     share_id whose claim returns the VMA's Burrow; ring_va not a VMA start and
//     a size mismatch are each rejected (-1), touching no registry slot.
//
//   weft.map_binding_lifetime
//     The full claim->share_into->bind->release path: the weft_binding OWNS the
//     registration pin (handle_count), the guest's ring mapping is reclaimed by
//     vma_drain (mapping_count) -- the ring frees only when BOTH drop (the
//     cross-Proc #847 dual count, the Loom-ring teardown precedent).

#include "test.h"

#include <thylacine/9p_client.h>   // G-3: the reaper tests' fake session
#include <thylacine/9p_session.h>
#include <thylacine/addrspace.h>   // the exec-swap reap test
#include <thylacine/burrow.h>
#include <thylacine/caps.h>
#include <thylacine/dev9p.h>        // struct dev9p_priv: a data fd's binding slot
#include <thylacine/dma_handle.h>   // G-2: the weave mint + kobj live count
#include <thylacine/errno.h>
#include <thylacine/exec.h>
#include <thylacine/image.h>
#include <thylacine/memaccount.h>
#include <thylacine/proc.h>
#include <thylacine/retain.h>
#include <thylacine/sched.h>
#include <thylacine/smp.h>
#include <thylacine/types.h>
#include <thylacine/vdso.h>
#include <thylacine/vma.h>
#include <thylacine/weft.h>
#include <thylacine/pci_handle.h>   // V-2: synthetic KObj_PCI for the hostmem test
#include "../../arch/arm64/mmu.h"   // V-2: MAIR_IDX_* for burrow_create_hostmem
#include "../../mm/slub.h"          // V-2: kmalloc/kfree/KP_ZERO
#include "../../mm/phys.h"          // the pool, parked full
#include <thylacine/syscall.h>
#include <thylacine/thread.h>
#include "../../arch/arm64/gic.h"       // a claim on another CPU
#include "../../arch/arm64/fault.h"     // M102: the refill tests' synthetic touch

#define WEFT_TEST_VA 0x12000000ull

static struct Proc *make_proc(void) {
    return proc_alloc();
}

// The three calls that want the space's lock held. An assertion returns, so none may stand
// between a lock and its unlock.
static int share_locked(struct Proc *p, struct Burrow *v, u64 va, u32 prot) {
    spin_lock(&p->as->lock);
    int rc = burrow_share_into(p, v, va, prot);
    spin_unlock(&p->as->lock);
    return rc;
}

static int map_locked(struct Proc *p, struct Burrow *v, u64 va, size_t len, u32 prot) {
    spin_lock(&p->as->lock);
    int rc = burrow_map(p, v, va, len, prot);
    spin_unlock(&p->as->lock);
    return rc;
}

static int unmap_locked(struct Proc *p, u64 va, size_t len) {
    spin_lock(&p->as->lock);
    int rc = burrow_unmap(p, va, len);
    spin_unlock(&p->as->lock);
    return rc;
}

static void drop_proc(struct Proc *p) {
    if (!p) return;
    p->state = 2;            // PROC_STATE_ZOMBIE
    proc_free(p);
}

void test_weft_share_register_claim(void) {
    struct Proc *netd = make_proc();
    TEST_ASSERT(netd != NULL, "proc_alloc failed");

    struct Burrow *v = burrow_create_anon(PAGE_SIZE, false);   // {h:1, m:0}
    TEST_ASSERT(v != NULL, "burrow_create_anon failed");

    int h_before = burrow_handle_count(v);

    u64 id = weft_share_register(netd, v);
    TEST_ASSERT(id != 0, "register should mint a non-zero share_id");
    TEST_EXPECT_EQ(burrow_handle_count(v), h_before + 1,
        "register takes the registration pin (handle_count + 1)");

    // A bad / never-minted id claims nothing.
    TEST_ASSERT(weft_share_claim_from(0, proc_stripes(netd), NULL) == NULL, "share_id 0 is never valid");
    TEST_ASSERT(weft_share_claim_from(id + 1, proc_stripes(netd), NULL) == NULL, "an un-minted id claims nothing");

    // Reverse broker import must match the registering peer, and a forged
    // peer claim must leave the real share consumable (no theft or DoS).
    TEST_ASSERT(weft_share_claim_from(id, 0, NULL) == NULL, "zero peer refused");
    TEST_ASSERT(weft_share_claim_from(id, proc_stripes(netd) + 1, NULL) == NULL,
        "different peer cannot steal a share");
    TEST_EXPECT_EQ(burrow_handle_count(v), h_before + 1, "refused import retains the registration pin");
    // The real id claims the burrow exactly once; the pin is TRANSFERRED (no
    // count change -- ownership moved from the registry to us).
    struct Burrow *claimed = weft_share_claim_from(id, proc_stripes(netd), NULL);
    TEST_EXPECT_EQ(claimed, v, "claim returns the registered Burrow");
    TEST_EXPECT_EQ(burrow_handle_count(v), h_before + 1,
        "claim transfers the pin -- handle_count unchanged");

    // Consume-once: a replay of a claimed id finds nothing.
    TEST_ASSERT(weft_share_claim_from(id, proc_stripes(netd), NULL) == NULL, "consume-once: replay claims nothing");

    // We own the transferred pin now; drop it + the construction handle -> free.
    u64 destroyed_before = burrow_total_destroyed();
    burrow_unref(v);   // drop the (claimed) registration pin: h_before+1 -> h_before
    TEST_EXPECT_EQ(burrow_total_destroyed(), destroyed_before,
        "construction handle still holds v");
    burrow_unref(v);   // drop the construction handle: -> {h:0, m:0} free
    TEST_EXPECT_EQ(burrow_total_destroyed(), destroyed_before + 1,
        "v frees when the last ref drops");

    drop_proc(netd);
}

void test_weft_share_full(void) {
    struct Proc *netd = make_proc();
    TEST_ASSERT(netd != NULL, "proc_alloc failed");

    // The registry holds WEFT_MAX_SHARES (64). Register that many + assert the
    // next one is refused (0) without leaking a pin. We register over ONE shared
    // Burrow (the pin count is the witness): each register takes a pin.
    struct Burrow *v = burrow_create_anon(PAGE_SIZE, false);
    TEST_ASSERT(v != NULL, "burrow_create_anon failed");
    int h0 = burrow_handle_count(v);

    int registered = 0;
    for (int i = 0; i < 80; i++) {
        u64 id = weft_share_register(netd, v);
        if (id == 0) break;
        registered++;
    }
    TEST_ASSERT(registered > 0, "at least one register succeeds");
    TEST_EXPECT_EQ(burrow_handle_count(v), h0 + registered,
        "each successful register took exactly one pin");

    // The next register over the (now full) table returns 0 + leaks no pin.
    int h_full = burrow_handle_count(v);
    u64 over = weft_share_register(netd, v);
    TEST_EXPECT_EQ(over, 0u, "a full registry refuses with 0");
    TEST_EXPECT_EQ(burrow_handle_count(v), h_full,
        "a refused register drops the pin it tentatively took");

    // release_owner GCs every one of netd's entries -> all pins dropped.
    weft_share_release_owner(netd);
    TEST_EXPECT_EQ(burrow_handle_count(v), h0,
        "release_owner drops every registered pin");

    burrow_unref(v);   // drop the construction handle
    drop_proc(netd);
}

void test_weft_share_owner_gc(void) {
    struct Proc *a = make_proc();
    struct Proc *b = make_proc();
    TEST_ASSERT(a != NULL && b != NULL, "proc_alloc failed");

    struct Burrow *va = burrow_create_anon(PAGE_SIZE, false);
    struct Burrow *vb = burrow_create_anon(PAGE_SIZE, false);
    TEST_ASSERT(va != NULL && vb != NULL, "burrow_create_anon failed");
    int ha = burrow_handle_count(va);
    int hb = burrow_handle_count(vb);

    TEST_ASSERT(weft_share_register(a, va) != 0, "register A");
    TEST_ASSERT(weft_share_register(b, vb) != 0, "register B");
    TEST_EXPECT_EQ(burrow_handle_count(va), ha + 1, "A's pin taken");
    TEST_EXPECT_EQ(burrow_handle_count(vb), hb + 1, "B's pin taken");

    // GC owner A -> A's pin dropped, B's untouched (the per-owner backstop).
    weft_share_release_owner(a);
    TEST_EXPECT_EQ(burrow_handle_count(va), ha, "A's pin GC'd");
    TEST_EXPECT_EQ(burrow_handle_count(vb), hb + 1, "B's pin survives A's GC");

    weft_share_release_owner(b);
    TEST_EXPECT_EQ(burrow_handle_count(vb), hb, "B's pin GC'd");

    burrow_unref(va);
    burrow_unref(vb);
    drop_proc(a);
    drop_proc(b);
}

// What a space pays for besides its page tables, which come and go with what it maps.
static u32 held_by(const struct Proc *p) { return p->as->page_count - p->as->pgtable_pages; }

// A share that nobody came for goes back whole: the entry and its hold, and, where the sharer's
// own mapping has gone, the memory and what the sharer pays for it. One that was claimed, or that
// another server offers, is left alone.
void test_weft_share_given_back(void) {
    enum { MAPPED, UNMAPPED, CLAIMED, ANOTHERS, LEGS };
    struct test_retained was = test_retained_now();
    struct Proc *netd = make_proc(), *other = make_proc();
    TEST_ASSERT(netd != NULL && other != NULL, "proc_alloc failed");
    netd->caps = CAP_HW_CREATE;
    const u64 me = proc_stripes(netd);
    const u32 base = held_by(netd);
    s64  va[LEGS], id[LEGS];
    u32  pays[LEGS];
    int  holds[LEGS];
    u64  freed[LEGS];
    bool left[LEGS];
    proc_test_link(netd);                // a refund looks for the space among the Procs
    proc_test_link(other);               // and finds this one's before it
    const u32 had = other->as->page_count += 8;
    for (int leg = 0; leg < LEGS; leg++) {
        va[leg] = sys_burrow_attach_for_proc(netd, PAGE_SIZE);
        id[leg] = va[leg] > 0 ? sys_weft_share_for_proc(netd, (u64)va[leg], PAGE_SIZE) : -1;
        if (id[leg] <= 0) break;
        struct Burrow *v = vma_lookup(netd, (u64)va[leg])->burrow;
        struct Burrow *mine = leg == CLAIMED ? weft_share_claim_from((u64)id[leg], me, NULL) : NULL;
        if (leg == UNMAPPED) (void)sys_burrow_detach_for_proc(netd, (u64)va[leg], PAGE_SIZE);
        const u64 before = burrow_total_destroyed();
        weft_share_give_back((u64)id[leg], me + (leg == ANOTHERS));
        weft_share_give_back((u64)id[leg], 0);
        freed[leg] = burrow_total_destroyed() - before;
        pays[leg]  = held_by(netd) - base;
        holds[leg] = freed[leg] ? 0 : burrow_handle_count(v);
        struct Burrow *still = weft_share_claim_from((u64)id[leg], me, NULL);
        left[leg] = still != NULL;
        if (still) burrow_unref(still);
        if (mine)  burrow_unref(mine);
        if (leg != UNMAPPED) (void)sys_burrow_detach_for_proc(netd, (u64)va[leg], PAGE_SIZE);
    }
    const u32 end = held_by(netd) - base;
    const u32 others = had - other->as->page_count;
    other->as->page_count -= 8;
    proc_test_unlink(other);
    proc_test_unlink(netd);
    drop_proc(other);
    drop_proc(netd);

    const u32 one = (u32)burrow_backing_pages(PAGE_SIZE);
    for (int leg = 0; leg < LEGS; leg++) TEST_ASSERT(id[leg] > 0, "a ring is attached and shared");
    TEST_ASSERT(!left[MAPPED] && !left[UNMAPPED], "the entry is free");
    TEST_EXPECT_EQ(holds[MAPPED], 0, "its hold has gone");
    TEST_EXPECT_EQ(freed[MAPPED], (u64)0, "the sharer still maps the memory");
    TEST_EXPECT_EQ((u64)pays[MAPPED], (u64)one, "and pays for it");
    TEST_EXPECT_EQ(freed[UNMAPPED], (u64)1, "unmapped by the sharer, the memory goes too");
    TEST_EXPECT_EQ((u64)pays[UNMAPPED], (u64)0, "and the sharer pays no more");
    TEST_EXPECT_EQ(holds[CLAIMED], 1, "whoever claimed the share keeps its hold");
    TEST_ASSERT(left[ANOTHERS], "another server cannot give it back");
    TEST_EXPECT_EQ(holds[ANOTHERS], 1, "nor touch its hold");
    TEST_EXPECT_EQ((u64)end, (u64)0, "everything is paid back");
    TEST_EXPECT_EQ((u64)others, (u64)0, "to the space that paid");
    TEST_ASSERT(test_retained_same(&was), "and the sharer's account has no claim left");
}

void test_weft_syscall_share(void) {
    struct Proc *netd = make_proc();
    TEST_ASSERT(netd != NULL, "proc_alloc failed");
    netd->caps = CAP_HW_CREATE;   // Weft-7 F1: SYS_WEFT_SHARE is driver-tier gated.

    // netd attaches a ring (the SYS_BURROW_ATTACH shape: {h:0, m:1} -- the VMA
    // alone holds it). sys_weft_share_for_proc resolves the VA -> that Burrow.
    s64 va = sys_burrow_attach_for_proc(netd, PAGE_SIZE);
    TEST_ASSERT(va > 0, "burrow_attach a ring");
    struct Vma *vma = vma_lookup(netd, (u64)va);
    TEST_ASSERT(vma != NULL && vma->burrow != NULL, "ring VMA present");
    struct Burrow *v = vma->burrow;
    int h_before = burrow_handle_count(v);

    // Rejects: a VA that is not a VMA start; a size that is not the whole ring.
    TEST_EXPECT_EQ(sys_weft_share_for_proc(netd, 0, PAGE_SIZE), -1,
        "ring_va not a VMA start rejected");
    TEST_EXPECT_EQ(sys_weft_share_for_proc(netd, (u64)va, 2u * PAGE_SIZE), -1,
        "ring_size != the Burrow size rejected (whole-ring contract)");
    TEST_EXPECT_EQ(burrow_handle_count(v), h_before,
        "rejected shares take no pin");

    // Happy path: a share_id whose claim returns this exact Burrow + holds a pin.
    s64 id = sys_weft_share_for_proc(netd, (u64)va, PAGE_SIZE);
    TEST_ASSERT(id > 0, "share mints a positive share_id");
    TEST_EXPECT_EQ(burrow_handle_count(v), h_before + 1,
        "the share holds the registration pin");
    struct Burrow *claimed = weft_share_claim_from((u64)id, proc_stripes(netd), NULL);
    TEST_EXPECT_EQ(claimed, v, "claim returns the ring's Burrow");

    // Drop the claimed pin; vma_drain drops the mapping -> the ring frees.
    u64 destroyed_before = burrow_total_destroyed();
    burrow_unref(v);                 // the claimed pin
    vma_drain(netd);                 // the ring VMA mapping
    TEST_EXPECT_EQ(burrow_total_destroyed(), destroyed_before + 1,
        "ring frees once the pin + the mapping both drop");

    drop_proc(netd);
}

// A share is claimed read-write and whole, so it is offered from a mapping that is both:
// not the kernel's clock page, nor a piece, nor what may only be read. And what was offered
// can no more be shared by a fork as a block that nobody writes.
void test_weft_share_gives_what_it_has(void) {
    struct Proc *netd = make_proc();
    struct Proc *other = make_proc();       // the clock page alone, so that no fork below meets it
    TEST_ASSERT(netd != NULL && other != NULL && vdso_clock_burrow() != NULL, "two Procs, and the clock page");
    netd->caps = other->caps = CAP_HW_CREATE;
    const u64 size = 2u * PAGE_SIZE;
    const bool clock = burrow_map(other, vdso_clock_burrow(), WEFT_TEST_VA, PAGE_SIZE, VMA_PROT_READ) == 0;
    const s64 page = sys_weft_share_for_proc(other, WEFT_TEST_VA, PAGE_SIZE);
    const s64 va = sys_burrow_attach_for_proc(netd, size);
    s64 piece = 0, only = 0, id = -1;
    bool ok = clock && va > 0;
    if (ok) {
        ok    = burrow_protect_in(netd->as, false, (u64)va + PAGE_SIZE, PAGE_SIZE, VMA_PROT_READ, false) == 0;
        piece = sys_weft_share_for_proc(netd, (u64)va, size);
        ok    = ok && burrow_protect_in(netd->as, false, (u64)va, size, VMA_PROT_READ, false) == 0;
        only  = sys_weft_share_for_proc(netd, (u64)va, size);
        ok    = ok && burrow_protect_in(netd->as, false, (u64)va, size, VMA_PROT_RW, false) == 0;
    }
    // Sealed and never offered, a fork shares it. Offered first, not.
    struct Proc *still = make_proc();
    const s64 vs = still ? sys_burrow_attach_for_proc(still, size) : -1;
    ok = ok && vs > 0 && burrow_protect_in(still->as, false, (u64)vs, size, VMA_PROT_READ, true) == 0;
    struct AddrSpace *kid = ok ? addrspace_clone(still->as, false) : NULL;
    if (ok) id = sys_weft_share_for_proc(netd, (u64)va, size);
    ok = ok && burrow_protect_in(netd->as, false, (u64)va, size, VMA_PROT_READ, true) == 0;
    struct AddrSpace *torn = ok ? addrspace_clone(netd->as, false) : NULL;
    const bool shared = kid != NULL, forked = torn != NULL;
    if (kid)  { vma_drain_in(kid);  addrspace_unref(kid); }
    if (torn) { vma_drain_in(torn); addrspace_unref(torn); }
    if (id > 0) (void)weft_share_unregister(netd, (u64)id);
    drop_proc(still);
    drop_proc(other);
    drop_proc(netd);

    TEST_ASSERT(ok, "the clock page, and two blocks of two pages");
    TEST_EXPECT_EQ(page, -1, "the kernel's clock page is not the caller's to give away");
    TEST_EXPECT_EQ(piece, -1, "nor a piece of a block for the whole");
    TEST_EXPECT_EQ(only, -1, "nor what the caller itself may only read");
    TEST_ASSERT(id > 0, "a whole mapping that it may write is");
    TEST_ASSERT(shared, "a sealed block is shared by a fork");
    TEST_ASSERT(!forked, "but not one that was offered, which others may write");
}

void test_weft_map_binding_lifetime(void) {
    struct Proc *netd  = make_proc();   // owns the ring (a mapping in its own AS)
    struct Proc *guest = make_proc();   // receives the share (a mapping only)
    TEST_ASSERT(netd != NULL && guest != NULL, "proc_alloc failed");

    // Build the ring with the real refcount shape: netd maps it whole, then the
    // construction handle drops (the SYS_BURROW_ATTACH posture: {h:0, m:1}).
    struct Burrow *v = burrow_create_anon(PAGE_SIZE, false);   // {h:1, m:0}
    TEST_ASSERT(v != NULL, "burrow_create_anon failed");
    TEST_EXPECT_EQ(burrow_map(netd, v, WEFT_TEST_VA, PAGE_SIZE, VMA_PROT_RW), 0,
        "netd maps the ring");
    burrow_unref(v);                                     // drop construction -> {h:0, m:1}
    TEST_EXPECT_EQ(burrow_handle_count(v), 0, "no construction handle (attach shape)");
    TEST_EXPECT_EQ(burrow_mapping_count(v), 1, "netd's mapping holds the ring");

    // netd registers it (the registration pin) + the kernel claims it.
    u64 id = weft_share_register(netd, v);              // {h:1, m:1}
    TEST_ASSERT(id != 0, "register");
    struct Burrow *claimed = weft_share_claim_from(id, proc_stripes(netd), NULL);   // pin transferred to us
    TEST_EXPECT_EQ(claimed, v, "claim");
    TEST_EXPECT_EQ(burrow_handle_count(v), 1, "the registration pin (now ours)");

    // The kernel shares the ring into the guest + binds it (the binding OWNS the
    // pin). {h:1, m:2}.
    TEST_EXPECT_EQ(share_locked(guest, v, WEFT_TEST_VA, VMA_PROT_RW), 0,
        "share the ring into the guest");
    TEST_EXPECT_EQ(burrow_mapping_count(v), 2, "netd + guest mappings");

    // ring_entries = 8: [hdr 64][ready 128][desc 8*16=128][payload 3776] fits one page.
    struct weft_binding *b = weft_binding_alloc(v, WEFT_TEST_VA, (u32)PAGE_SIZE, 8, guest->pid);
    TEST_ASSERT(b != NULL, "binding alloc + view");

    u64 destroyed_before = burrow_total_destroyed();

    // dev9p_close -> weft_binding_release drops the registration pin (handle_-
    // count), NOT the guest mapping. The ring stays alive on the two mappings.
    weft_binding_release(b);                             // {h:0, m:2}
    TEST_EXPECT_EQ(burrow_handle_count(v), 0, "binding release drops the pin");
    TEST_EXPECT_EQ(burrow_total_destroyed(), destroyed_before,
        "ring alive on the two mappings (the pin is gone)");

    // The binding's release leaves the guest's mapping alone: here it goes with the space.
    vma_drain(guest);                                    // {h:0, m:1}
    TEST_EXPECT_EQ(burrow_mapping_count(v), 1, "guest mapping dropped by vma_drain");
    TEST_EXPECT_EQ(burrow_total_destroyed(), destroyed_before,
        "ring alive on netd's mapping");

    vma_drain(netd);                                     // {h:0, m:0} -> free
    TEST_EXPECT_EQ(burrow_total_destroyed(), destroyed_before + 1,
        "ring frees when the LAST ref (a mapping) drops -- the cross-Proc #847 count");

    drop_proc(netd);
    drop_proc(guest);
}

// Weft-7 F1: SYS_WEFT_SHARE is gated to the NIC-owning driver tier
// (CAP_HW_CREATE). Ungated, any EL0 Proc could squat the fixed WEFT_MAX_SHARES
// registry and starve netd's weft_ensure -> every flow
// system-wide degrades to byte-copy (a cross-Proc availability DoS). A Proc
// WITHOUT the cap is refused before it touches a registry slot; the cap lets it
// through. Fails on pre-fix code (the cap-less share returned a positive id).
void test_weft_share_cap_gate(void) {
    struct Proc *p = make_proc();           // a fresh Proc has caps == 0
    TEST_ASSERT(p != NULL, "proc_alloc failed");

    s64 va = sys_burrow_attach_for_proc(p, PAGE_SIZE);
    TEST_ASSERT(va > 0, "burrow_attach a ring");
    struct Vma *vma = vma_lookup(p, (u64)va);
    TEST_ASSERT(vma != NULL && vma->burrow != NULL, "ring VMA present");
    struct Burrow *v = vma->burrow;
    int h_before = burrow_handle_count(v);

    // No CAP_HW_CREATE: the share is refused (-1) and touches NO registry slot
    // (the pin count is the witness -- the gate fires before weft_share_register).
    TEST_ASSERT((p->caps & CAP_HW_CREATE) == 0, "test Proc starts cap-less");
    TEST_EXPECT_EQ(sys_weft_share_for_proc(p, (u64)va, PAGE_SIZE), -1,
        "SYS_WEFT_SHARE without CAP_HW_CREATE is refused");
    TEST_EXPECT_EQ(burrow_handle_count(v), h_before,
        "a cap-refused share takes no registration pin");

    // Grant the driver-tier cap: the share now passes the gate + mints an id.
    p->caps = CAP_HW_CREATE;
    s64 id = sys_weft_share_for_proc(p, (u64)va, PAGE_SIZE);
    TEST_ASSERT(id > 0, "SYS_WEFT_SHARE with CAP_HW_CREATE succeeds");
    TEST_EXPECT_EQ(burrow_handle_count(v), h_before + 1,
        "the granted share holds the registration pin");

    // Tidy up: claim the id (transfers the pin), drop it + the mapping -> free.
    struct Burrow *claimed = weft_share_claim_from((u64)id, proc_stripes(p), NULL);
    TEST_EXPECT_EQ(claimed, v, "claim returns the ring");
    u64 destroyed_before = burrow_total_destroyed();
    burrow_unref(v);                 // the claimed pin
    vma_drain(p);                    // the ring mapping
    TEST_EXPECT_EQ(burrow_total_destroyed(), destroyed_before + 1,
        "ring frees once the pin + mapping drop");

    drop_proc(p);
}

// =============================================================================
// G-2: the DMA-weave share admission + the disarm + the shared-in budget
// (TAPESTRY.md §18.1 + §18.11 F3/F10 + §18.12 R2-F1/R2-F3/R2-F5).
// =============================================================================

// The R2-F1 structural gate: a PLAIN DMA region (the device-command class --
// virtqueue / descriptor table, minted by kobj_dma_create WITHOUT the weave
// bit) is as unshareable as MMIO. Both the register-side gate
// (sys_weft_share_for_proc) and the claim-side gate (burrow_share_into)
// refuse it. Fails on pre-fix code only if someone widens either gate to
// "any DMA".
void test_weft_share_rejects_plain_dma(void) {
    struct Proc *server = make_proc();
    struct Proc *client = make_proc();
    TEST_ASSERT(server != NULL && client != NULL, "proc_alloc failed");
    server->caps = CAP_HW_CREATE;

    struct KObj_DMA *k = kobj_dma_create(PAGE_SIZE, NULL);      // plain: weave == false
    TEST_ASSERT(k != NULL, "kobj_dma_create");
    TEST_ASSERT(!k->weave, "plain DMA carries no weave bit");
    struct Burrow *v = burrow_create_dma(k);              // {h:1, m:0}; kobj ref +1
    TEST_ASSERT(v != NULL, "burrow_create_dma");
    kobj_dma_unref(k);   // drop the construction ref: the burrow's ref is now
                         // the sole holder (the real flow parks this ref in the
                         // handle table; the test has none)

    // Map it into the server (the SYS_DMA_MAP shape), construction ref kept as
    // the test's own handle.
    TEST_EXPECT_EQ(map_locked(server, v, WEFT_TEST_VA, PAGE_SIZE, VMA_PROT_RW), 0,
        "server maps its plain DMA region");

    // Register-side: refused before any registry slot is touched.
    int h_before = burrow_handle_count(v);
    TEST_EXPECT_EQ(sys_weft_share_for_proc(server, WEFT_TEST_VA, PAGE_SIZE), -1,
        "SYS_WEFT_SHARE refuses a plain (non-weave) DMA region");
    TEST_EXPECT_EQ(burrow_handle_count(v), h_before,
        "the refused share takes no registration pin");

    // Claim-side (defense-in-depth): burrow_share_into refuses it directly.
    TEST_EXPECT_EQ(share_locked(client, v, WEFT_TEST_VA, VMA_PROT_RW), -1,
        "burrow_share_into refuses a plain DMA Burrow");
    TEST_EXPECT_EQ(client->as->shared_map_pages, 0u,
        "a refused share charges nothing");

    // weft_claimed_kind: inadmissible regardless of the declared geometry.
    TEST_EXPECT_EQ(weft_claimed_kind(v, 0), -1, "plain DMA never claims as weave");
    TEST_EXPECT_EQ(weft_claimed_kind(v, 8), -1, "plain DMA never claims as ring");

    // Teardown: unmap + drop the construction handle -> burrow free -> kobj free.
    u64 live_before = kobj_dma_live_count();
    vma_drain(server);
    burrow_unref(v);
    TEST_EXPECT_EQ(kobj_dma_live_count(), live_before - 1,
        "kobj chunk freed with its burrow");
    drop_proc(server);
    drop_proc(client);
}

// The full weave arc: mint (kernel-set immutable bit) -> register (the gate
// ADMITS the weave) -> claim-kind decision (type-derived + declaration
// cross-check) -> share_into (budget charged) -> the weave binding (no ring
// view; every Tweftio consumer closed by the validate_rw kind gate) ->
// teardown (uncharge + the #847 dual count across the KObj_DMA second domain).
void test_weft_weave_share_and_claim(void) {
    struct Proc *server = make_proc();    // tapestryd's role
    struct Proc *client = make_proc();    // the surface client's role
    TEST_ASSERT(server != NULL && client != NULL, "proc_alloc failed");
    server->caps = CAP_HW_CREATE;

    struct KObj_DMA *k = kobj_dma_create_weave(2u * PAGE_SIZE, NULL);
    TEST_ASSERT(k != NULL, "kobj_dma_create_weave");
    TEST_ASSERT(k->weave, "the weave bit is kernel-minted at create");
    struct Burrow *v = burrow_create_dma(k);              // {h:1, m:0}
    TEST_ASSERT(v != NULL, "burrow_create_dma over the weave kobj");
    kobj_dma_unref(k);   // drop the construction ref (handle-table stand-in);
                         // the burrow's kobj ref is now the sole holder

    TEST_EXPECT_EQ(map_locked(server, v, WEFT_TEST_VA, 2u * PAGE_SIZE, VMA_PROT_RW), 0,
        "server maps its weave");
    burrow_unref(v);                       // the SYS_DMA_MAP shape: {h:0, m:1}

    // Register: the share gate ADMITS the kernel-minted weave subtype.
    s64 id = sys_weft_share_for_proc(server, WEFT_TEST_VA, 2u * PAGE_SIZE);
    TEST_ASSERT(id > 0, "SYS_WEFT_SHARE admits the weave");
    TEST_EXPECT_EQ(burrow_handle_count(v), 1, "the registration pin held");

    // Claim + the kind decision: the kernel-minted type is the authority; the
    // server's declaration must AGREE (weave => ring_entries == 0).
    struct Burrow *claimed = weft_share_claim_from((u64)id, proc_stripes(server), NULL);
    TEST_EXPECT_EQ(claimed, v, "claim returns the weave");
    TEST_EXPECT_EQ(weft_claimed_kind(v, 0), (int)WEFT_BIND_WEAVE,
        "weave + entries==0 -> the weave kind");
    TEST_EXPECT_EQ(weft_claimed_kind(v, 8), -1,
        "weave + a declared ring geometry -> mismatch, fail closed");

    // Share into the client: the budget charges npages (2) exactly.
    TEST_EXPECT_EQ(client->as->shared_map_pages, 0u, "client starts uncharged");
    TEST_EXPECT_EQ(share_locked(client, v, WEFT_TEST_VA, VMA_PROT_RW), 0,
        "share the weave into the client");
    TEST_EXPECT_EQ(client->as->shared_map_pages, 2u, "the shared-in budget charged");
    TEST_EXPECT_EQ(burrow_mapping_count(v), 2, "server + client mappings");
    struct Vma *cvma = vma_lookup(client, WEFT_TEST_VA);
    TEST_ASSERT(cvma != NULL && (cvma->flags & VMA_FLAG_SHARED_IN),
        "the client VMA carries the SHARED_IN flag");

    // The weave binding: no ring view; the validate_rw kind gate closes every
    // Tweftio fast path at one chokepoint. The RING allocator refuses the
    // weave outright (pages == NULL + non-ANON).
    struct weft_binding *b =
        weft_binding_alloc_maponly(v, WEFT_TEST_VA, 2u * PAGE_SIZE, client->pid);
    TEST_ASSERT(b != NULL, "weave binding alloc");
    u32 off = 0;
    TEST_EXPECT_EQ(weft_binding_validate_rw(b, WEFT_TEST_VA + 64, 128, &off), -1,
        "a WEAVE binding never validates a Tweftio drive (the kind gate)");
    TEST_ASSERT(weft_binding_alloc(v, WEFT_TEST_VA, 2u * PAGE_SIZE, 8, client->pid) == NULL,
        "the RING allocator refuses a weave Burrow");

    // Teardown: the binding drops the pin; the client unmap uncharges; the
    // server drain drops the last mapping -> burrow free -> the KObj_DMA
    // second-refcount domain frees the pixel chunk (R2-F1's fold).
    u64 destroyed_before = burrow_total_destroyed();
    u64 live_before = kobj_dma_live_count();
    weft_binding_release(b);                              // {h:0, m:2}
    TEST_EXPECT_EQ(unmap_locked(client, WEFT_TEST_VA, 2u * PAGE_SIZE), 0,
        "client unmaps the weave");
    TEST_EXPECT_EQ(client->as->shared_map_pages, 0u,
        "the unmap uncharges the shared-in budget");
    TEST_EXPECT_EQ(burrow_total_destroyed(), destroyed_before,
        "weave alive on the server mapping");
    vma_drain(server);                                    // {h:0, m:0} -> free
    TEST_EXPECT_EQ(burrow_total_destroyed(), destroyed_before + 1,
        "weave frees when the last ref drops");
    TEST_EXPECT_EQ(kobj_dma_live_count(), live_before - 1,
        "the KObj_DMA pixel chunk freed with its burrow (the second domain)");

    drop_proc(server);
    drop_proc(client);
}

// Warp-2 (GPU-DESIGN.md 6.1): the GPU-BO subtype rides the weave's whole
// share/claim/budget/binding path with its own kernel-minted bit and its own
// kind. Mirrors test_weft_weave_share_and_claim; fails on pre-Warp-2 code
// (no gpu_bo bit existed: the mint had no entry point and the admission gate
// rejected everything but ANON + weave).
void test_weft_gpu_bo_share_and_claim(void) {
    struct Proc *server = make_proc();    // the GPU service's role (tapestryd)
    struct Proc *client = make_proc();    // the 3D client's role
    TEST_ASSERT(server != NULL && client != NULL, "proc_alloc failed");
    server->caps = CAP_HW_CREATE;

    // Envelope: over-bound mints must fail without allocating.
    TEST_ASSERT(kobj_dma_create_gpu_bo(KOBJ_DMA_GPU_BO_MAX_SIZE + 1, NULL) == NULL,
        "a GPU BO past its envelope must not mint");
    TEST_ASSERT(kobj_dma_create_gpu_bo(0, NULL) == NULL, "a zero-size GPU BO must not mint");

    struct KObj_DMA *k = kobj_dma_create_gpu_bo(2u * PAGE_SIZE, NULL);
    TEST_ASSERT(k != NULL, "kobj_dma_create_gpu_bo");
    TEST_ASSERT(k->gpu_bo, "the gpu_bo bit is kernel-minted at create");
    TEST_ASSERT(!k->weave, "the two subtype bits are mutually exclusive");
    struct Burrow *v = burrow_create_dma(k);              // {h:1, m:0}
    TEST_ASSERT(v != NULL, "burrow_create_dma over the gpu_bo kobj");
    kobj_dma_unref(k);

    TEST_EXPECT_EQ(map_locked(server, v, WEFT_TEST_VA, 2u * PAGE_SIZE, VMA_PROT_RW), 0,
        "server maps its GPU BO");
    burrow_unref(v);                       // the SYS_DMA_MAP shape: {h:0, m:1}

    // Register: the share gate ADMITS the kernel-minted GPU-BO subtype.
    s64 id = sys_weft_share_for_proc(server, WEFT_TEST_VA, 2u * PAGE_SIZE);
    TEST_ASSERT(id > 0, "SYS_WEFT_SHARE admits the GPU BO");
    TEST_EXPECT_EQ(burrow_handle_count(v), 1, "the registration pin held");

    // Claim + the kind decision: GPU_BO, and ONLY with entries == 0.
    struct Burrow *claimed = weft_share_claim_from((u64)id, proc_stripes(server), NULL);
    TEST_EXPECT_EQ(claimed, v, "claim returns the GPU BO");
    TEST_EXPECT_EQ(weft_claimed_kind(v, 0), (int)WEFT_BIND_GPU_BO,
        "gpu_bo + entries==0 -> the GPU-BO kind (not WEAVE, not RING)");
    TEST_EXPECT_EQ(weft_claimed_kind(v, 8), -1,
        "gpu_bo + a declared ring geometry -> mismatch, fail closed");

    // Share into the client: budget charges exactly npages.
    TEST_EXPECT_EQ(share_locked(client, v, WEFT_TEST_VA, VMA_PROT_RW), 0,
        "share the GPU BO into the client");
    TEST_EXPECT_EQ(client->as->shared_map_pages, 2u, "the shared-in budget charged");

    // The map-only binding records the ACTUAL kind; the Tweftio kind gate and
    // the ring allocator both refuse it, like the weave.
    struct weft_binding *b =
        weft_binding_alloc_maponly(v, WEFT_TEST_VA, 2u * PAGE_SIZE, client->pid);
    TEST_ASSERT(b != NULL, "map-only binding alloc over a GPU BO");
    TEST_EXPECT_EQ((int)b->kind, (int)WEFT_BIND_GPU_BO,
        "the binding kind names the gpu_bo subtype");
    u32 off = 0;
    TEST_EXPECT_EQ(weft_binding_validate_rw(b, WEFT_TEST_VA + 64, 128, &off), -1,
        "a GPU-BO binding never validates a Tweftio drive (the kind gate)");
    TEST_ASSERT(weft_binding_alloc(v, WEFT_TEST_VA, 2u * PAGE_SIZE, 8, client->pid) == NULL,
        "the RING allocator refuses a GPU-BO Burrow");

    // Teardown mirrors the weave: unmap uncharges; the last mapping frees
    // both refcount domains.
    u64 destroyed_before = burrow_total_destroyed();
    u64 live_before = kobj_dma_live_count();
    weft_binding_release(b);
    TEST_EXPECT_EQ(unmap_locked(client, WEFT_TEST_VA, 2u * PAGE_SIZE), 0,
        "client unmaps the GPU BO");
    TEST_EXPECT_EQ(client->as->shared_map_pages, 0u,
        "the unmap uncharges the shared-in budget");
    vma_drain(server);                                    // {h:0, m:0} -> free
    TEST_EXPECT_EQ(burrow_total_destroyed(), destroyed_before + 1,
        "GPU BO frees when the last ref drops");
    TEST_EXPECT_EQ(kobj_dma_live_count(), live_before - 1,
        "the KObj_DMA chunk freed with its burrow");

    drop_proc(server);
    drop_proc(client);
}

// The F3/R2-F5 disarm: weft_share_unregister removes an UN-claimed entry
// (owner-gated) + drops the pin, so a late claim fails closed -- the kernel
// half of the retire-vs-claim NoStaleMap gate (registry-removal-before-free +
// the claim's live-registry lookup). Fails on pre-fix code (no unregister
// existed: a stale share stayed claimable until owner death).
void test_weft_unshare_disarm(void) {
    struct Proc *a = make_proc();
    struct Proc *b = make_proc();
    TEST_ASSERT(a != NULL && b != NULL, "proc_alloc failed");

    struct Burrow *v = burrow_create_anon(PAGE_SIZE, false);
    TEST_ASSERT(v != NULL, "burrow_create_anon");
    int h0 = burrow_handle_count(v);

    u64 id = weft_share_register(a, v);
    TEST_ASSERT(id != 0, "register");
    TEST_EXPECT_EQ(burrow_handle_count(v), h0 + 1, "pin held");

    // The owner gate: a stranger cannot disarm A's share; the entry survives.
    TEST_EXPECT_EQ(weft_share_unregister(b, id), -1,
        "a non-owner's unregister is refused");
    TEST_EXPECT_EQ(burrow_handle_count(v), h0 + 1, "the entry + pin survive");

    // The owner disarms: entry removed, pin dropped, the late claim fails
    // closed (the NoStaleMap realization).
    TEST_EXPECT_EQ(weft_share_unregister(a, id), 0, "the owner disarms");
    TEST_EXPECT_EQ(burrow_handle_count(v), h0, "the disarm drops the pin");
    TEST_ASSERT(weft_share_claim_from(id, proc_stripes(a), NULL) == NULL,
        "a claim after the disarm fails closed");

    // Idempotence-adjacent: a second unregister of the same id is -1 (gone);
    // an unregister of a CLAIMED id is -1 (the client mapped legitimately --
    // retire proceeds by quiesce, not by yanking).
    TEST_EXPECT_EQ(weft_share_unregister(a, id), -1, "double-disarm is -1");
    u64 id2 = weft_share_register(a, v);
    TEST_ASSERT(id2 != 0, "re-register");
    struct Burrow *c = weft_share_claim_from(id2, proc_stripes(a), NULL);
    TEST_EXPECT_EQ(c, v, "claim consumes");
    TEST_EXPECT_EQ(weft_share_unregister(a, id2), -1,
        "an unregister after the claim is -1 (already consumed)");
    burrow_unref(v);                       // the claimed pin
    TEST_EXPECT_EQ(burrow_handle_count(v), h0, "pin balance restored");

    burrow_unref(v);                       // the construction handle -> free
    drop_proc(a);
    drop_proc(b);
}

// The R2-F3 budget: a non-exempt client whose shared-in pages fill its space's page budget
// cannot take another share (fails clean: -ENOMEM, no VMA, no ref, no charge), and one with more than
// the 128 MiB that used to be everybody's bound can. The SYSTEM TCB is exempt.
void test_weft_shared_map_budget_cap(void) {
    struct Proc *client = make_proc();     // principal 0 -> NON-exempt
    TEST_ASSERT(client != NULL, "proc_alloc failed");
    TEST_ASSERT(!proc_resource_exempt(client), "test Proc is non-exempt");

    struct Burrow *v = burrow_create_anon(PAGE_SIZE, false);
    TEST_ASSERT(v != NULL, "burrow_create_anon");
    int m0 = burrow_mapping_count(v);

    // Pre-load the counter to the budget: the next share must fail CLEAN.
    u32 sm0 = client->as->shared_map_pages;
    const u32 full = client->as->page_budget, once = 128u * 256u;
    TEST_ASSERT(full > once, "(premise) a budget past the old bound");
    client->as->shared_map_pages = full;
    TEST_EXPECT_EQ(share_locked(client, v, WEFT_TEST_VA, VMA_PROT_RW), -(int)T_E_NOMEM,
        "an over-budget share is refused, as no room");
    TEST_EXPECT_EQ(burrow_mapping_count(v), m0, "no mapping ref taken");
    TEST_ASSERT(vma_lookup(client, WEFT_TEST_VA) == NULL, "no VMA installed");
    TEST_EXPECT_EQ(client->as->shared_map_pages, full, "the refused share charged nothing");
    client->as->shared_map_pages = once;
    TEST_EXPECT_EQ(share_locked(client, v, WEFT_TEST_VA, VMA_PROT_RW), 0,
        "past 128 MiB there is room while the budget has it");
    vma_drain(client);
    TEST_EXPECT_EQ(client->as->shared_map_pages, once, "and it comes back");

    // Back under the cap: the share succeeds + charges; the drain uncharges.
    client->as->shared_map_pages = sm0;
    TEST_EXPECT_EQ(share_locked(client, v, WEFT_TEST_VA, VMA_PROT_RW), 0,
        "an under-budget share succeeds");
    TEST_EXPECT_EQ(client->as->shared_map_pages, 1u, "charged one page");
    vma_drain(client);
    TEST_EXPECT_EQ(client->as->shared_map_pages, 0u, "the drain uncharges");

    burrow_unref(v);                       // construction handle -> free
    drop_proc(client);
}

// The G-2 audit F1 close: the weave clunk-unmap must be IDENTITY-guarded --
// the binding's guest_va is a record, not a live claim. After the client
// explicitly detaches the weave, an unrelated fresh mapping landing at the
// same VA must SURVIVE the fid close (pre-fix, the close unmapped whatever
// sat at the recorded VA). Also pins the pid gate + the happy path's
// unmap-and-uncharge. Fails on pre-fix logic by construction (leg (b)).
void test_weft_weave_clunk_unmap_guard(void) {
    struct Proc *server = make_proc();
    struct Proc *client = make_proc();
    TEST_ASSERT(server != NULL && client != NULL, "proc_alloc failed");
    server->caps = CAP_HW_CREATE;

    struct KObj_DMA *k = kobj_dma_create_weave(PAGE_SIZE, NULL);
    TEST_ASSERT(k != NULL, "kobj_dma_create_weave");
    struct Burrow *weave = burrow_create_dma(k);
    TEST_ASSERT(weave != NULL, "burrow_create_dma");
    kobj_dma_unref(k);
    TEST_EXPECT_EQ(map_locked(server, weave, WEFT_TEST_VA, PAGE_SIZE, VMA_PROT_RW), 0,
        "server maps its weave");
    burrow_unref(weave);                    // the SYS_DMA_MAP shape {h:0, m:1}

    // Share into the client at VA X + build the WEAVE binding (holding its
    // own pin via an explicit ref, the claim-transfer stand-in).
    burrow_ref(weave);                      // the binding's pin
    TEST_EXPECT_EQ(share_locked(client, weave, WEFT_TEST_VA, VMA_PROT_RW), 0,
        "share the weave into the client");
    struct weft_binding *b =
        weft_binding_alloc_maponly(weave, WEFT_TEST_VA, (u32)PAGE_SIZE, client->pid);
    TEST_ASSERT(b != NULL, "weave binding");

    // (c) The pid gate: a different Proc's close skips (the mapping survives).
    TEST_EXPECT_EQ(weft_binding_clunk_unmap(b, server), -1,
        "a non-mapping Proc's close skips the unmap");
    TEST_ASSERT(vma_lookup(client, WEFT_TEST_VA) != NULL, "mapping survives");

    // (a) The happy path: the mapping Proc's close unmaps + uncharges.
    TEST_EXPECT_EQ(client->as->shared_map_pages, 1u, "charged");
    TEST_EXPECT_EQ(weft_binding_clunk_unmap(b, client), 0,
        "the mapping Proc's close unmaps the weave");
    TEST_ASSERT(vma_lookup(client, WEFT_TEST_VA) == NULL, "weave mapping gone");
    TEST_EXPECT_EQ(client->as->shared_map_pages, 0u, "the clunk-unmap uncharged");

    // (b) THE F1 GUARD: an unrelated mapping now sits at the recorded VA
    // (the detach-and-reuse shape); a second close attempt must leave it
    // untouched -- the binding's burrow no longer backs the VMA at guest_va.
    struct Burrow *other = burrow_create_anon(PAGE_SIZE, false);
    TEST_ASSERT(other != NULL, "burrow_create_anon");
    TEST_EXPECT_EQ(map_locked(client, other, WEFT_TEST_VA, PAGE_SIZE, VMA_PROT_RW), 0,
        "an unrelated mapping lands at the stale VA");
    TEST_EXPECT_EQ(weft_binding_clunk_unmap(b, client), -1,
        "the stale-VA close is refused (the F1 identity guard)");
    struct Vma *survivor = vma_lookup(client, WEFT_TEST_VA);
    TEST_ASSERT(survivor != NULL && survivor->burrow == other,
        "the unrelated mapping SURVIVES the weave fid's close");

    // Teardown: release the binding (its pin), drain both procs, drop `other`'s
    // construction handle; the weave frees on the server drain (last mapping).
    u64 live_before = kobj_dma_live_count();
    weft_binding_release(b);
    vma_drain(client);
    vma_drain(server);
    burrow_unref(other);
    TEST_EXPECT_EQ(kobj_dma_live_count(), live_before - 1,
        "the weave's pixel chunk freed at full teardown");
    drop_proc(server);
    drop_proc(client);
}

// =============================================================================
// G-3 (R2-F3): the orphaned-weave force-reclaim. A WEAVE binding whose
// SERVING session dies is reclaimed after the grace: the client's stale
// mapping cross-Proc-unmaps (budget uncharged), the registration pin drops
// (the pixel chunk frees at once), and the eventual dev9p-close-equivalent
// (clunk_unmap + release) is a harmless no-op on the disarmed binding --
// no double-free, no UAF, no counter corruption.
// =============================================================================

// A fake serving session the tests flip: is_open reads magic + session.state,
// so OPEN/closed is one field write (the reaper's production source is the
// same accessor over the real client).
static void *fx_reap_fake_client_slot;
static struct p9_client *fx_reap_fake_client(void) {
    return test_fixture(&fx_reap_fake_client_slot, sizeof(struct p9_client));
}

static void reap_fake_session_init(bool open) {
    // Freestanding: no libc memset. Byte-zero the fixture in place (it starts
    // zeroed; later runs must clear the prior state).
    volatile u8 *raw = (volatile u8 *)fx_reap_fake_client();
    for (size_t i = 0; i < sizeof(struct p9_client); i++) raw[i] = 0;
    fx_reap_fake_client()->magic = P9_CLIENT_MAGIC;
    spin_lock_init(&fx_reap_fake_client()->lock);
    fx_reap_fake_client()->session.magic = P9_SESSION_MAGIC;
    fx_reap_fake_client()->session.state = open ? P9_SESS_OPEN : P9_SESS_CLOSED;
}

static void reap_fake_session_kill(void) {
    fx_reap_fake_client()->session.state = P9_SESS_CLOSED;
}

// Build the standard weave-share fixture: server maps + shares a 2-page
// weave (or GPU buffer), client claims + maps it, the binding owns the pin.
// Out-params carry the binding + burrow (the TEST_* macros return void, so
// the fixture is void too; an assert failure leaves *out_b NULL and the
// caller's own assert fails the test).
static void reap_fixture_kind(struct Proc *server,
                              struct Proc *client,
                              bool gpu_bo,
                              struct Burrow **out_v,
                              struct weft_binding **out_b) {
    *out_v = NULL;
    *out_b = NULL;
    server->caps = CAP_HW_CREATE;
    struct KObj_DMA *k = gpu_bo ? kobj_dma_create_gpu_bo(2u * PAGE_SIZE, NULL)
                                : kobj_dma_create_weave(2u * PAGE_SIZE, NULL);
    TEST_ASSERT(k != NULL, "kobj_dma_create_weave / kobj_dma_create_gpu_bo");
    struct Burrow *v = burrow_create_dma(k);
    TEST_ASSERT(v != NULL, "burrow_create_dma");
    kobj_dma_unref(k);

    TEST_EXPECT_EQ(map_locked(server, v, WEFT_TEST_VA, 2u * PAGE_SIZE, VMA_PROT_RW), 0,
        "server maps its weave");
    burrow_unref(v);

    s64 id = sys_weft_share_for_proc(server, WEFT_TEST_VA, 2u * PAGE_SIZE);
    TEST_ASSERT(id > 0, "share registered");
    struct Burrow *claimed = weft_share_claim_from((u64)id, proc_stripes(server), NULL);
    TEST_EXPECT_EQ(claimed, v, "claimed");

    TEST_EXPECT_EQ(share_locked(client, v, WEFT_TEST_VA, VMA_PROT_RW), 0,
        "shared into the client");

    struct weft_binding *b =
        weft_binding_alloc_maponly(v, WEFT_TEST_VA, 2u * PAGE_SIZE, client->pid);
    TEST_ASSERT(b != NULL, "weave binding alloc");
    *out_v = v;
    *out_b = b;
}

static void reap_fixture(struct Proc *server,
                         struct Proc *client,
                         struct Burrow **out_v,
                         struct weft_binding **out_b) {
    reap_fixture_kind(server, client, false, out_v, out_b);
}

// L-7 F5: the reaper's find callback walks the LIVE Proc table, and kproc is in
// it -- ALIVE, pid 0, and (since L-1) `as == NULL`. Before L-1 that callback read
// an INLINE vma_lock and could not fault; L-1 turned it into a pointer deref and
// this site did not gain the guard its devproc/devctl siblings did. Drive the
// walk at kproc's pid and require the sweep to survive it.
//
// REVERT PROBE: without the `if (!q->as) return 1;` guard this does not fail --
// it EXTINCTS the boot on a NULL deref, which is the honest signature for a
// missing NULL guard and the reason this test exists rather than a comment.
void test_weft_reap_kproc_pid_survives_walk(void) {
    struct Proc *server = make_proc();
    struct Proc *client = make_proc();
    TEST_ASSERT(server != NULL && client != NULL, "proc_alloc failed");
    struct Burrow *v = NULL;
    struct weft_binding *b = NULL;
    reap_fixture(server, client, &v, &b);
    TEST_ASSERT(b != NULL, "fixture built");

    proc_test_link(client);
    reap_fake_session_init(true);
    weft_reap_register_for_test(b, fx_reap_fake_client());

    // Point the binding at kproc. This is what the G-2 bare-u32 pid wrap would
    // eventually produce on its own; here it is produced deliberately.
    b->map_pid = 0u;

    u64 now = 2000ull * 1000 * 1000;
    vma_drain(server);
    reap_fake_session_kill();
    TEST_EXPECT_EQ(weft_reap_sweep_for_test(now), 0, "dead sweep 1: stamps, no reclaim");

    // The walk visits kproc, matches pid 0, and must decline it rather than
    // locking a NULL address space. The entry still reclaims -- there is simply
    // no client mapping to unmap, which is exactly true of a Proc with no
    // address space.
    TEST_EXPECT_EQ(weft_reap_sweep_for_test(now + WEFT_REAP_GRACE_NS + 1), 1,
        "past the grace: reclaimed without dereferencing kproc's NULL as");
    TEST_EXPECT_EQ(weft_reap_sweep_for_test(now + 10 * WEFT_REAP_GRACE_NS), 0,
        "the reclaimed entry left the registry");

    // The client's own mapping is untouched: the reaper never resolved to it.
    TEST_ASSERT(vma_lookup(client, WEFT_TEST_VA) != NULL,
        "the real client mapping was not collaterally unmapped");

    weft_reap_unregister(b);
    weft_binding_release(b);
    proc_test_unlink(client);
    drop_proc(server);
    drop_proc(client);
}

void test_weft_reap_orphan_reclaimed(void) {
    struct Proc *server = make_proc();
    struct Proc *client = make_proc();
    TEST_ASSERT(server != NULL && client != NULL, "proc_alloc failed");
    struct Burrow *v = NULL;
    struct weft_binding *b = NULL;
    reap_fixture(server, client, &v, &b);
    TEST_ASSERT(b != NULL, "fixture built");

    // The reaper resolves the mapping Proc through the live table walk --
    // link the synthetic client under kproc for the sweep's duration.
    proc_test_link(client);
    reap_fake_session_init(true);
    weft_reap_register_for_test(b, fx_reap_fake_client());

    u64 now = 1000ull * 1000 * 1000;

    // Alive session: sweeps reclaim nothing, however late.
    TEST_EXPECT_EQ(weft_reap_sweep_for_test(now), 0, "live session: no reclaim");
    TEST_EXPECT_EQ(weft_reap_sweep_for_test(now + 100 * WEFT_REAP_GRACE_NS), 0,
        "live session: still no reclaim");
    TEST_ASSERT(vma_lookup(client, WEFT_TEST_VA) != NULL,
        "the client mapping is untouched while the session lives");

    // Kill the session: the FIRST dead sweep only stamps the orphan clock;
    // within the grace nothing reclaims; past it the mapping force-unmaps,
    // the budget uncharges, and the pin drops (the chunk frees at once --
    // the server's own mapping was drained first so the reclaim is the
    // LAST ref, proving the pin actually dropped).
    vma_drain(server);   // server dead first (the compositor-crash shape)
    reap_fake_session_kill();
    TEST_EXPECT_EQ(weft_reap_sweep_for_test(now), 0, "dead sweep 1: stamps, no reclaim");
    TEST_EXPECT_EQ(weft_reap_sweep_for_test(now + WEFT_REAP_GRACE_NS / 2), 0,
        "within the grace: no reclaim");
    TEST_EXPECT_EQ(client->as->shared_map_pages, 2u, "still charged pre-reclaim");
    u64 destroyed_before = burrow_total_destroyed();
    u64 live_before = kobj_dma_live_count();
    TEST_EXPECT_EQ(weft_reap_sweep_for_test(now + WEFT_REAP_GRACE_NS + 1), 1,
        "past the grace: reclaimed");
    TEST_ASSERT(vma_lookup(client, WEFT_TEST_VA) == NULL,
        "the stale client mapping is force-unmapped");
    TEST_EXPECT_EQ(client->as->shared_map_pages, 0u,
        "the shared-in budget uncharged by the reclaim");
    TEST_EXPECT_EQ(burrow_total_destroyed(), destroyed_before + 1,
        "the weave freed at reclaim (mapping + pin both dropped)");
    TEST_EXPECT_EQ(kobj_dma_live_count(), live_before - 1,
        "the pixel chunk freed with it");

    // A second sweep is a no-op (the entry unlinked).
    TEST_EXPECT_EQ(weft_reap_sweep_for_test(now + 10 * WEFT_REAP_GRACE_NS), 0,
        "the reclaimed entry left the registry");

    // A map on the same file answers no address, whatever is there now: a guard has no Burrow, as
    // the disarmed binding has none.
    TEST_EXPECT_EQ(weft_binding_again(b, client), -1, "it is mapped nowhere");
    struct Vma *guard = vma_alloc_guard(WEFT_TEST_VA, WEFT_TEST_VA + PAGE_SIZE);
    spin_lock(&client->as->lock);
    const int guarded = guard ? vma_insert(client, guard) : -1;
    spin_unlock(&client->as->lock);
    TEST_EXPECT_EQ(guarded, 0, "a guard at its address");
    TEST_EXPECT_EQ(weft_binding_again(b, client), -1, "nor is that it");

    // The eventual close-equivalent on the DISARMED binding: unregister is
    // idempotent, the clunk-unmap identity guard cannot match a NULL burrow,
    // and release NULL-guards the unref -- no double-free / UAF.
    weft_reap_unregister(b);
    TEST_EXPECT_EQ(weft_binding_clunk_unmap(b, client), -1,
        "clunk-unmap on the disarmed binding refuses");
    weft_binding_release(b);

    proc_test_unlink(client);
    drop_proc(server);
    drop_proc(client);
}

// A weave may be leaving with the rest of a long unmap when its lender lets it go. No list of the
// space has it then and it has no leaf: the fid's close and the sweep find nothing to
// unmap, and take nothing else for it, but for the same weave mapped there again. The
// memory and what it is counted for stay until the mapping has gone.
void test_weft_weave_let_go_while_it_leaves(void) {
    struct Proc *server = make_proc();
    struct Proc *client = make_proc();
    TEST_ASSERT(server != NULL && client != NULL, "proc_alloc failed");
    struct Burrow *v = NULL;
    struct weft_binding *b = NULL;
    reap_fixture(server, client, &v, &b);
    TEST_ASSERT(b != NULL, "fixture built");
    struct AddrSpace *as = client->as;
    const u64 from = WEFT_TEST_VA - SCHED_LOOP_STRIDE * PAGE_SIZE;
    bool ok = true;
    spin_lock(&as->lock);
    for (u64 at = from; ok && at < WEFT_TEST_VA; at += PAGE_SIZE) {      // what goes in the hold
        struct Vma *g = vma_alloc_guard(at, at + PAGE_SIZE);
        ok = g && vma_insert_in(as, true, g) == 0;
    }
    struct vma_gone gone;
    int rc = vma_unmap_in(as, true, client, from, WEFT_TEST_VA + 2u * PAGE_SIZE - from, &gone);
    const bool leaves = gone.leaving && gone.leaving->burrow == v && !gone.leaving->next;
    spin_unlock(&as->lock);
    const u32 counted = as->shared_map_pages;
    const int close_finds = weft_binding_clunk_unmap(b, client);
    const int again = share_locked(client, v, WEFT_TEST_VA, VMA_PROT_RW);
    const int close_unmaps = weft_binding_clunk_unmap(b, client);
    const bool only_that = !vma_lookup(client, WEFT_TEST_VA) && gone.leaving && as->shared_map_pages == 2u;

    proc_test_link(client);
    reap_fake_session_init(true);
    weft_reap_register_for_test(b, fx_reap_fake_client());
    vma_drain(server);
    reap_fake_session_kill();
    const u64 now = 1000ull * 1000 * 1000, chunks = kobj_dma_live_count();
    const int stamps = weft_reap_sweep_for_test(now);
    const int reaps  = weft_reap_sweep_for_test(now + WEFT_REAP_GRACE_NS + 1);
    const bool kept  = kobj_dma_live_count() == chunks && as->shared_map_pages == 2u;
    burrow_gone_end(as, &gone);
    const bool ends  = kobj_dma_live_count() == chunks - 1 && as->shared_map_pages == 0u && !as->leaving;
    weft_reap_unregister(b);
    weft_binding_release(b);
    proc_test_unlink(client);
    drop_proc(server);
    drop_proc(client);

    TEST_ASSERT(ok && rc == 0 && leaves, "fixture: 256 guards go in the hold, and the weave leaves");
    TEST_EXPECT_EQ(counted, 2u, "a weave that leaves is counted");
    TEST_EXPECT_EQ(close_finds, -1, "the close finds nothing to unmap");
    TEST_ASSERT(again == 0 && close_unmaps == 0 && only_that, "and the weave mapped there again, and only that");
    TEST_ASSERT(stamps == 0 && reaps == 1, "the sweep lets the orphan go");
    TEST_ASSERT(kept, "its memory stays for the mapping that leaves");
    TEST_ASSERT(ends, "and goes with it");
}

// vmaguard audit F1: exec swaps a Proc's address space under g_proc_table_lock
// alone, after the reaper's find has released that lock. The sweep must finish
// on the space its find pinned -- unmap the stale mapping from it -- and never
// touch the space the Proc moved to. The window hook makes the swap there, as an
// exec would (exec takes the table lock for it; the find no longer holds it,
// which is the point), and reads what the find left on the old space: a pin, and
// no lock, since a lock taken under the table lock is the wait the find must
// not make.
static struct Proc      *g_reap_swap_proc;
static struct AddrSpace *g_reap_swap_to;
static bool              g_reap_window_locked;
static int               g_reap_window_refs;

static void reap_window_exec_swap(void) {
    struct AddrSpace *old = g_reap_swap_proc->as;
    g_reap_window_locked = __atomic_load_n(&old->lock.value, __ATOMIC_ACQUIRE) != 0u;
    g_reap_window_refs   = addrspace_ref_count(old);
    g_reap_swap_proc->as = g_reap_swap_to;
}

void test_weft_reap_unmaps_the_space_it_pinned(void) {
    struct Proc *server = make_proc();
    struct Proc *client = make_proc();
    TEST_ASSERT(server != NULL && client != NULL, "proc_alloc failed");
    struct Burrow *v = NULL;
    struct weft_binding *b = NULL;
    reap_fixture(server, client, &v, &b);
    TEST_ASSERT(b != NULL, "fixture built");
    struct AddrSpace *old = client->as;
    struct AddrSpace *nas = addrspace_alloc(proc_default_page_budget());
    TEST_ASSERT(nas != NULL, "a fresh space for the exec");

    proc_test_link(client);
    reap_fake_session_init(true);
    weft_reap_register_for_test(b, fx_reap_fake_client());

    u64 now = 3000ull * 1000 * 1000;
    vma_drain(server);
    reap_fake_session_kill();
    TEST_EXPECT_EQ(weft_reap_sweep_for_test(now), 0, "dead sweep 1: stamps, no reclaim");
    TEST_EXPECT_EQ(old->shared_map_pages, 2u, "(premise) the old space is charged");
    int refs_before = addrspace_ref_count(old);

    g_reap_swap_proc     = client;
    g_reap_swap_to       = nas;
    g_reap_window_locked = true;
    g_reap_window_refs   = -1;
    weft_reap_test_set_window_hook(reap_window_exec_swap);
    int reclaimed = weft_reap_sweep_for_test(now + WEFT_REAP_GRACE_NS + 1);
    weft_reap_test_set_window_hook(NULL);

    // Observe first, then put the fixture back, then assert: a sweep that left
    // a lock held must not leave this test's Procs linked over it.
    bool swapped    = client->as == nas;
    bool old_free   = __atomic_load_n(&old->lock.value, __ATOMIC_ACQUIRE) == 0u;
    bool new_free   = __atomic_load_n(&nas->lock.value, __ATOMIC_ACQUIRE) == 0u;
    bool unmapped   = vma_lookup_in(old, WEFT_TEST_VA) == NULL;
    u32  old_pages  = old->shared_map_pages;
    int  refs_after = addrspace_ref_count(old);
    if (!old_free) spin_unlock_raw(&old->lock);
    if (!new_free) spin_unlock_raw(&nas->lock);
    client->as = old;
    proc_test_unlink(client);

    TEST_EXPECT_EQ(reclaimed, 1, "past the grace: reclaimed");
    TEST_ASSERT(swapped, "(premise) the swap landed between the find and the unmap");
    TEST_ASSERT(!g_reap_window_locked, "the find held no lock past the table walk");
    TEST_EXPECT_EQ(g_reap_window_refs, refs_before + 1, "it pinned the space it found");
    TEST_ASSERT(unmapped, "the stale mapping left the space the find pinned");
    TEST_EXPECT_EQ(old_pages, 0u, "and that space's shared-in budget was uncharged");
    TEST_ASSERT(old_free && new_free, "no lock is left held on either space");
    TEST_EXPECT_EQ(refs_after, refs_before, "and the pin is dropped");

    addrspace_unref(nas);
    weft_reap_unregister(b);
    weft_binding_release(b);
    drop_proc(server);
    drop_proc(client);
}

// vmaguard audit r2: a Proc whose exit close has begun is left to its own close
// and drain -- its device quiesce walks the list without the lock -- so the
// sweep reclaims the binding but does not unmap from that Proc's space. The
// close runs as exits() runs it: the flag, then the quiesce.
void test_weft_reap_skips_an_exit_closing_proc(void) {
    struct Proc *server = make_proc();
    struct Proc *client = make_proc();
    TEST_ASSERT(server != NULL && client != NULL, "proc_alloc failed");
    struct Burrow *v = NULL;
    struct weft_binding *b = NULL;
    reap_fixture(server, client, &v, &b);
    TEST_ASSERT(b != NULL, "fixture built");

    proc_test_link(client);
    reap_fake_session_init(true);
    weft_reap_register_for_test(b, fx_reap_fake_client());

    u64 now = 4000ull * 1000 * 1000;
    vma_drain(server);
    reap_fake_session_kill();
    TEST_EXPECT_EQ(weft_reap_sweep_for_test(now), 0, "dead sweep 1: stamps, no reclaim");
    __atomic_or_fetch(&client->proc_flags, PROC_FLAG_EXIT_CLOSING, __ATOMIC_RELEASE);
    (void)proc_quiesce_owned_devices(client);
    bool marked = client->as->quiesced;
    int reclaimed = weft_reap_sweep_for_test(now + WEFT_REAP_GRACE_NS + 1);
    bool kept = vma_lookup(client, WEFT_TEST_VA) != NULL;
    bool free_lock = __atomic_load_n(&client->as->lock.value, __ATOMIC_ACQUIRE) == 0u;
    __atomic_and_fetch(&client->proc_flags, ~PROC_FLAG_EXIT_CLOSING, __ATOMIC_RELEASE);
    proc_test_unlink(client);

    TEST_ASSERT(marked, "(premise) the sole owner's quiesce marked its space");
    TEST_EXPECT_EQ(reclaimed, 1, "past the grace: the binding is reclaimed");
    TEST_ASSERT(kept, "the exit-closing Proc's mapping is left to its own drain");
    TEST_ASSERT(free_lock, "and the sweep released the lock it took to read the flag");

    weft_reap_unregister(b);
    weft_binding_release(b);
    drop_proc(server);
    drop_proc(client);
}

// The skip is the quiesce's own predicate -- one OWNER -- not a reference count:
// a kernel pin (a private ring holds one through the close) raises `ref` but not
// `owners`, so the quiesce still walks this space without the lock, and the
// sweep must still keep out. The skip used to read `ref == 1`, which the pin
// made 2: the sweep unmapped under the walk.
void test_weft_reap_skips_a_pinned_sole_owner(void) {
    struct Proc *server = make_proc();
    struct Proc *client = make_proc();
    TEST_ASSERT(server != NULL && client != NULL, "proc_alloc failed");
    struct Burrow *v = NULL;
    struct weft_binding *b = NULL;
    reap_fixture(server, client, &v, &b);
    TEST_ASSERT(b != NULL, "fixture built");
    addrspace_pin(client->as);
    int owners = addrspace_owner_count(client->as);
    int refs   = addrspace_ref_count(client->as);

    proc_test_link(client);
    reap_fake_session_init(true);
    weft_reap_register_for_test(b, fx_reap_fake_client());

    u64 now = 4500ull * 1000 * 1000;
    vma_drain(server);
    reap_fake_session_kill();
    TEST_EXPECT_EQ(weft_reap_sweep_for_test(now), 0, "dead sweep 1: stamps, no reclaim");
    __atomic_or_fetch(&client->proc_flags, PROC_FLAG_EXIT_CLOSING, __ATOMIC_RELEASE);
    (void)proc_quiesce_owned_devices(client);
    int reclaimed = weft_reap_sweep_for_test(now + WEFT_REAP_GRACE_NS + 1);
    bool kept = vma_lookup(client, WEFT_TEST_VA) != NULL;
    __atomic_and_fetch(&client->proc_flags, ~PROC_FLAG_EXIT_CLOSING, __ATOMIC_RELEASE);
    proc_test_unlink(client);
    addrspace_unpin(client->as);

    TEST_EXPECT_EQ(owners, 1, "(premise) the client owns its space alone");
    TEST_EXPECT_EQ(refs, 2, "(premise) and a pin holds a second reference");
    TEST_EXPECT_EQ(reclaimed, 1, "past the grace: the binding is reclaimed");
    TEST_ASSERT(kept, "the pinned sole owner's mapping is left to its own drain");

    weft_reap_unregister(b);
    weft_binding_release(b);
    drop_proc(server);
    drop_proc(client);
}

// vmaguard audit r3 F1: the skip is for a space the exiting Proc holds alone. A
// space an RFMEM sharer still holds is not walked by the quiesce, and nothing
// else would unmap the stale mapping before the sharer's own death, so the
// sweep unmaps it as usual.
void test_weft_reap_unmaps_a_shared_exit_closing_space(void) {
    struct Proc *server = make_proc();
    struct Proc *client = make_proc();
    TEST_ASSERT(server != NULL && client != NULL, "proc_alloc failed");
    struct Burrow *v = NULL;
    struct weft_binding *b = NULL;
    reap_fixture(server, client, &v, &b);
    TEST_ASSERT(b != NULL, "fixture built");
    struct Proc *sharer = proc_alloc_in(client->as, client->page_budget);
    TEST_ASSERT(sharer != NULL, "an RFMEM sharer of the client's space");
    TEST_EXPECT_EQ(addrspace_owner_count(client->as), 2, "(premise) the space has two owners");

    proc_test_link(client);
    reap_fake_session_init(true);
    weft_reap_register_for_test(b, fx_reap_fake_client());

    u64 now = 5000ull * 1000 * 1000;
    vma_drain(server);
    reap_fake_session_kill();
    TEST_EXPECT_EQ(weft_reap_sweep_for_test(now), 0, "dead sweep 1: stamps, no reclaim");
    __atomic_or_fetch(&client->proc_flags, PROC_FLAG_EXIT_CLOSING, __ATOMIC_RELEASE);
    (void)proc_quiesce_owned_devices(client);
    bool marked = client->as->quiesced;
    int reclaimed = weft_reap_sweep_for_test(now + WEFT_REAP_GRACE_NS + 1);
    bool unmapped  = vma_lookup(client, WEFT_TEST_VA) == NULL;
    u32  pages     = client->as->shared_map_pages;
    bool free_lock = __atomic_load_n(&client->as->lock.value, __ATOMIC_ACQUIRE) == 0u;
    __atomic_and_fetch(&client->proc_flags, ~PROC_FLAG_EXIT_CLOSING, __ATOMIC_RELEASE);
    proc_test_unlink(client);

    TEST_ASSERT(!marked, "(premise) a shared space's quiesce does not walk it");
    TEST_EXPECT_EQ(reclaimed, 1, "past the grace: the binding is reclaimed");
    TEST_ASSERT(unmapped, "the shared space's stale mapping is unmapped despite the exit close");
    TEST_EXPECT_EQ(pages, 0u, "and its shared-in budget uncharged");
    TEST_ASSERT(free_lock, "and the space's lock released");

    weft_reap_unregister(b);
    weft_binding_release(b);
    drop_proc(sharer);
    drop_proc(server);
    drop_proc(client);
}

void test_weft_reap_live_session_untouched(void) {
    struct Proc *server = make_proc();
    struct Proc *client = make_proc();
    TEST_ASSERT(server != NULL && client != NULL, "proc_alloc failed");
    struct Burrow *v = NULL;
    struct weft_binding *b = NULL;
    reap_fixture(server, client, &v, &b);
    TEST_ASSERT(b != NULL, "fixture built");

    proc_test_link(client);
    reap_fake_session_init(true);
    weft_reap_register_for_test(b, fx_reap_fake_client());

    // Arbitrarily many sweeps over a LIVE session never touch the mapping;
    // a dead stamp from a transient... (a session cannot revive, but the
    // stamp-reset arm keeps the machine two-valued -- drive it anyway).
    for (int i = 0; i < 5; i++)
        TEST_EXPECT_EQ(weft_reap_sweep_for_test((u64)(i + 1) * WEFT_REAP_GRACE_NS), 0,
            "live session: swept, never reclaimed");
    TEST_ASSERT(vma_lookup(client, WEFT_TEST_VA) != NULL, "mapping intact");
    TEST_EXPECT_EQ(client->as->shared_map_pages, 2u, "budget intact");

    // Normal teardown: unregister (the close order), clunk-unmap unmaps,
    // release drops the pin.
    weft_reap_unregister(b);
    TEST_EXPECT_EQ(weft_binding_clunk_unmap(b, client), 0, "normal clunk-unmap");
    weft_binding_release(b);
    vma_drain(server);
    proc_test_unlink(client);
    drop_proc(server);
    drop_proc(client);
}

void test_weft_reap_close_unregisters(void) {
    struct Proc *server = make_proc();
    struct Proc *client = make_proc();
    TEST_ASSERT(server != NULL && client != NULL, "proc_alloc failed");
    struct Burrow *v = NULL;
    struct weft_binding *b = NULL;
    reap_fixture(server, client, &v, &b);
    TEST_ASSERT(b != NULL, "fixture built");

    proc_test_link(client);
    reap_fake_session_init(false);   // born dead -- the harshest ordering
    weft_reap_register_for_test(b, fx_reap_fake_client());

    // The close races ahead of the reaper: unregister FIRST (the dev9p_close
    // order), then no later sweep -- however dead + late -- touches the
    // binding or the mapping.
    weft_reap_unregister(b);
    TEST_EXPECT_EQ(weft_reap_sweep_for_test(100 * WEFT_REAP_GRACE_NS), 0,
        "an unregistered binding is invisible to the sweep");
    TEST_ASSERT(vma_lookup(client, WEFT_TEST_VA) != NULL,
        "the mapping survives (the close path owns it)");

    TEST_EXPECT_EQ(weft_binding_clunk_unmap(b, client), 0, "close unmaps");
    weft_binding_release(b);
    vma_drain(server);
    proc_test_unlink(client);
    drop_proc(server);
    drop_proc(client);
}

// The live kthread runs weft_reap_sweep beside the suite on the real clock. A
// binding a test registered is invisible to it -- no stamp, no reclaim, however
// late -- and the test's own sweep, one call away, stamps and reclaims the same
// binding (the positive control). The live sweeps here run on the test's clock
// over the real partition too; that is safe only because no real binding exists
// while they run (the real registers are SYS_WEFT_MAP's, and userspace starts
// after the suite, and that of the test that wakes the reaper, gone when it ends).
void test_weft_reap_live_sweep_leaves_test_bindings(void) {
    struct Proc *server = make_proc();
    struct Proc *client = make_proc();
    TEST_ASSERT(server != NULL && client != NULL, "proc_alloc failed");
    struct Burrow *v = NULL;
    struct weft_binding *b = NULL;
    reap_fixture(server, client, &v, &b);
    TEST_ASSERT(b != NULL, "fixture built");

    proc_test_link(client);
    reap_fake_session_init(true);
    weft_reap_register_for_test(b, fx_reap_fake_client());

    u64 now = 5000ull * 1000 * 1000;
    vma_drain(server);
    reap_fake_session_kill();
    TEST_EXPECT_EQ(weft_reap_sweep(now), 0, "the live sweep reclaims nothing");
    TEST_EXPECT_EQ(b->orphan_since_ns, 0ull, "the live sweep took no orphan stamp");
    TEST_EXPECT_EQ(weft_reap_sweep(now + 10 * WEFT_REAP_GRACE_NS), 0,
        "the live sweep, long past any grace, still reclaims nothing");
    TEST_ASSERT(vma_lookup(client, WEFT_TEST_VA) != NULL,
        "the mapping survives the live sweeps");

    TEST_EXPECT_EQ(weft_reap_sweep_for_test(now), 0, "the test sweep stamps");
    TEST_EXPECT_EQ(b->orphan_since_ns, now, "the test sweep's stamp is its own clock");
    TEST_EXPECT_EQ(weft_reap_sweep_for_test(now + WEFT_REAP_GRACE_NS + 1), 1,
        "the test sweep reclaims the same binding");
    TEST_ASSERT(vma_lookup(client, WEFT_TEST_VA) == NULL,
        "the reclaim unmapped it");

    weft_reap_unregister(b);
    TEST_EXPECT_EQ(weft_binding_clunk_unmap(b, client), -1,
        "clunk-unmap on the disarmed binding refuses");
    weft_binding_release(b);
    proc_test_unlink(client);
    drop_proc(server);
    drop_proc(client);
}

// While there is no binding the kthread sleeps without a deadline: only the registration of the
// first one sets it going. This is a real one, over a session that lives, so the kthread's own
// sweep, a second later at the soonest, would leave it alone.
void test_weft_reap_a_first_binding_wakes_the_reaper(void) {
    struct Proc *server = make_proc();
    struct Proc *client = make_proc();
    TEST_ASSERT(server != NULL && client != NULL, "proc_alloc failed");
    struct Burrow *v = NULL;
    struct weft_binding *b = NULL;
    reap_fixture(server, client, &v, &b);
    TEST_ASSERT(b != NULL, "fixture built");
    proc_test_link(client);
    reap_fake_session_init(true);

    TEST_YIELD_UNTIL_SOFT(weft_reaper_rests_for_test());
    const bool rested = weft_reaper_rests_for_test();
    weft_reap_register(b, NULL, fx_reap_fake_client());
    TEST_YIELD_UNTIL_SOFT(!weft_reaper_rests_for_test());
    const bool woke = !weft_reaper_rests_for_test();
    weft_reap_unregister(b);

    TEST_EXPECT_EQ(weft_binding_clunk_unmap(b, client), 0, "close unmaps");
    weft_binding_release(b);
    vma_drain(server);
    proc_test_unlink(client);
    drop_proc(server);
    drop_proc(client);
    TEST_ASSERT(rested, "with nothing registered the reaper rests");
    TEST_ASSERT(woke, "the first binding wakes it");
}

// =============================================================================
// Who pays to keep a share alive (SHARED-MEMORY-ACCOUNTING.md section 16): the sharer until
// its share is claimed, withdrawn or orphaned; the client for its mapping and for the pin of
// its binding, each of which can outlive the other.
// =============================================================================

struct share_pay {
    struct test_retained  was;
    struct MemoryAccount *maker, *taker;
    struct Proc          *server, *client;
};
static u64 kept(const struct MemoryAccount *a) { return account_used(a, CLASS_RETAIN); }
static bool share_pay_begin(struct share_pay *f) {
    f->was    = test_retained_now();
    f->maker  = account_child(account_root());
    f->taker  = account_child(account_root());
    f->server = make_proc();
    f->client = make_proc();
    if (!f->maker || !f->taker || !f->server || !f->client) return false;
    test_proc_adopt(f->server, f->maker);
    test_proc_adopt(f->client, f->taker);
    f->server->caps = CAP_HW_CREATE;
    return true;
}
// Both Procs end here, whatever they still hold. True when nothing is left of either.
static bool share_pay_end(struct share_pay *f) {
    drop_proc(f->client);
    drop_proc(f->server);
    bool none = (!f->maker || kept(f->maker) == 0u) && (!f->taker || kept(f->taker) == 0u);
    if (f->maker) account_unref(f->maker);
    if (f->taker) account_unref(f->taker);
    return test_retained_same(&f->was) && none;
}

static const char *share_retention(const struct share_pay *f) {
    const char *error = NULL;
    struct Proc *s = f->server;
    struct Burrow *small = NULL;
    u64 id[64];
#define SR(c, msg) do { if (!(c)) { error = msg; goto done; } } while (0)
    s64 va = sys_burrow_attach_for_proc(s, 3u * PAGE_SIZE);      // a block of four pages
    SR(va > 0, "a region");
    struct Burrow *v = vma_lookup(s, (u64)va)->burrow;
    static const char *const step[] = { "retain_unit", "retain_member" };
    for (unsigned i = 0; i < 2; i++) {
        struct test_retained now = test_retained_now();
        int pins = burrow_handle_count(v);
        kmem_cache_test_refuse(step[i], 0);
        u64 no = weft_share_register(s, v);
        SR(kmem_cache_test_refused() && no == 0u, "a share whose claim is refused is not made");
        SR(burrow_handle_count(v) == pins && kept(f->maker) == 0u && test_retained_same(&now),
           "and leaves nothing");
    }
    id[0] = weft_share_register(s, v);
    SR(id[0] && kept(f->maker) == 4u, "a share pays for the whole block");
    SR(weft_share_unregister(f->client, id[0]) == -1 && kept(f->maker) == 4u, "a stranger cannot end that");
    SR(!weft_share_unregister(s, id[0]) && kept(f->maker) == 0u, "withdrawn, it is given back");

    // A full table: the pin and the claim it had taken both go.
    small = burrow_create_anon(PAGE_SIZE, false);
    SR(small, "a page");
    for (unsigned i = 0; i < 64; i++) SR((id[i] = weft_share_register(s, v)) != 0u, "64 shares of one region");
    SR(kept(f->maker) == 4u, "cost it once");
    struct test_retained full = test_retained_now();
    SR(!weft_share_register(s, small) && kept(f->maker) == 4u && burrow_handle_count(small) == 1,
       "the 65th is refused and pays nothing");
    burrow_unref(small);                 // the record it was given stays with it, and goes with it
    small = NULL;
    SR(test_retained_same(&full), "and leaves nothing");
    for (unsigned i = 1; i < 64; i++) SR(!weft_share_unregister(s, id[i]), "63 withdrawn");
    SR(kept(f->maker) == 4u, "the last still pays");

    // Claimed: the claim comes with the pin, for the claimant to settle after its own.
    struct retain_claim sharer;
    SR(!sys_burrow_detach_for_proc(s, (u64)va, 3u * PAGE_SIZE) && kept(f->maker) == 4u,
       "without its mapping the share pays");
    SR(weft_share_claim_from(id[0], proc_stripes(s), &sharer) == v, "claimed");
    SR(kept(f->maker) == 4u, "and still paid for");
    burrow_unref(v);                     // the last reference: the region is freed
    SR(kept(f->maker) == 4u, "even by the time it is gone");
    retain_settle(&sharer);
    SR(kept(f->maker) == 0u, "until the claimant settles");

    // The owner dies: the registry drops the pin for it.
    va = sys_burrow_attach_for_proc(s, PAGE_SIZE);
    SR(va > 0, "another region");
    v = vma_lookup(s, (u64)va)->burrow;
    SR(weft_share_register(s, v) && weft_share_register(s, v) && kept(f->maker) == 1u, "shared twice");
    weft_share_release_owner(s);
    SR(kept(f->maker) == 0u, "a dead owner's shares are paid for by nobody");
done:
    if (small) burrow_unref(small);
#undef SR
    return error;
}
void test_weft_share_pays_retention(void) {
    struct share_pay f;
    const char *error = share_pay_begin(&f) ? share_retention(&f) : "two Procs and their accounts";
    if (f.server) weft_share_release_owner(f.server);
    bool none = share_pay_end(&f);
    TEST_ASSERT(error == NULL, error);
    TEST_ASSERT(none, "no claim, record or account is left");
}

static void *fx_pay_priv_slot;
// A data fd's private part and its session, zeroed but for what SYS_WEFT_MAP reads.
static struct dev9p_priv *pay_priv(struct Proc *server) {
    struct dev9p_priv *priv = test_fixture(&fx_pay_priv_slot, sizeof(*priv));
    volatile u8 *raw = (volatile u8 *)priv;
    for (size_t i = 0; i < sizeof(*priv); i++) raw[i] = 0;
    reap_fake_session_init(true);
    priv->client = fx_reap_fake_client();
    priv->client->server_stripes = proc_stripes(server);
    return priv;
}
// The server's buffer at WEFT_TEST_VA, shared; its id.
static u64 pay_share_of(struct Proc *server, bool gpu_bo, u64 length) {
    struct KObj_DMA *k = gpu_bo ? kobj_dma_create_gpu_bo(length, NULL)
                                : kobj_dma_create_weave(length, NULL);
    struct Burrow *v = k ? burrow_create_dma(k) : NULL;
    if (k) kobj_dma_unref(k);
    if (!v) return 0;
    spin_lock(&server->as->lock);
    int rc = burrow_map(server, v, WEFT_TEST_VA, length, VMA_PROT_RW);
    spin_unlock(&server->as->lock);
    burrow_unref(v);
    s64 id = rc ? 0 : sys_weft_share_for_proc(server, WEFT_TEST_VA, length);
    return id > 0 ? (u64)id : 0;
}
static u64 pay_share(struct Proc *server, bool gpu_bo) {
    return pay_share_of(server, gpu_bo, 2u * PAGE_SIZE);
}
// What dev9p_close does with a binding.
static void pay_close(struct dev9p_priv *priv, struct Proc *client) {
    struct weft_binding *b = priv->weft;
    priv->weft = NULL;
    weft_reap_unregister(b);
    (void)weft_binding_clunk_unmap(b, client);
    weft_binding_release(b);
}

static const char *map_retention(const struct share_pay *f, struct dev9p_priv *priv) {
    const char *error = NULL;
    struct Proc *s = f->server, *c = f->client;
#define MR(c, msg) do { if (!(c)) { error = msg; goto done; } } while (0)
    u64 id = pay_share(s, false);
    MR(id && kept(f->maker) == 2u, "a weave, shared");
    struct Burrow *v = vma_lookup(s, WEFT_TEST_VA)->burrow;

    // Each allocation refused in turn: of the client's two claims, the mapping's own, and the
    // binding's, the only one of kmalloc's, when all else stands. The share is consumed.
    static const struct { const char *name; u32 skip; } step[] = {
        { "retain_hold", 0 }, { "retain_unit", 0 }, { "retain_member", 0 }, { "retain_member", 1 },
        { "retain_hold", 1 }, { "retain_unit", 1 }, { "retain_member", 2 }, { "retain_member", 3 },
        { "vma", 0 }, { "kmalloc", 0 },
    };
    for (unsigned i = 0; i < sizeof(step) / sizeof(step[0]); i++) {
        kmem_cache_test_refuse(step[i].name, step[i].skip);
        s64 no = weft_map_claimed(c, priv, id, 0, 0);
        MR(kmem_cache_test_refused() && no == -T_E_NOMEM, "a map that is refused memory says so, and is not made");
        MR(!priv->weft && burrow_handle_count(v) == 0 && burrow_mapping_count(v) == 1 &&
           kept(f->maker) == 0u && kept(f->taker) == 0u, "and nobody pays for it");
        MR(weft_map_claimed(c, priv, id, 0, 0) == -1, "nor is there a second map on one share");
        s64 again = sys_weft_share_for_proc(s, WEFT_TEST_VA, 2u * PAGE_SIZE);
        MR(again > 0, "shared again");
        id = (u64)again;
    }
    // No room for it, in each of three ways. The caller can tell that from a share that is none.
    static const char *const no_room[] = {
        "a map past what others may lend the client costs neither side",
        "one past its mappings neither", "one past its addresses neither" };
    const u32 count = c->as->shared_map_pages, maps = c->as->vma_count;
    for (u32 way = 0; way < 3u; way++) {
        if (way) id = (u64)sys_weft_share_for_proc(s, WEFT_TEST_VA, 2u * PAGE_SIZE);
        MR((s64)id > 0 && kept(f->maker) == 2u, "shared for the next refusal");
        s64 all = 0;
        if (way == 0u) c->as->shared_map_pages = c->as->page_budget;
        if (way == 1u) c->as->vma_count = PROC_VMA_MAX;
        if (way == 2u) all = sys_burrow_reserve_for_proc(c, BURROW_RESERVE_MAX, VMA_PROT_RW, 0);
        const s64 no = weft_map_claimed(c, priv, id, 0, 0);
        if (way == 0u) c->as->shared_map_pages = count;
        if (way == 1u) c->as->vma_count = maps;
        const bool back = way != 2u || (all > 0 && !sys_burrow_detach_for_proc(c, (u64)all, BURROW_RESERVE_MAX));
        MR(back, "(premise) every address taken, and given back");
        MR(no == -T_E_NOMEM && !priv->weft && kept(f->maker) == 0u && kept(f->taker) == 0u &&
           c->as->shared_map_pages == count && c->as->vma_count == maps, no_room[way]);
    }

    // Plain memory is shared as a ring. One whose geometry is none is no share, and is not mapped.
    struct Burrow *page = burrow_create_anon(PAGE_SIZE, false);
    u64 ring = page ? weft_share_register(s, page) : 0;
    if (page) burrow_unref(page);
    struct test_retained shared = test_retained_now();
    MR(ring && kept(f->maker) == 1u, "a page, shared");
    MR(weft_map_claimed(c, priv, ring, 3, 0) == -1 && !priv->weft, "a ring of three entries is not bound");
    MR(kept(f->maker) == 0u && kept(f->taker) == 0u && test_retained_now().holds == shared.holds &&
       c->as->shared_map_pages == count, "and costs neither side");

    // Mapped: the server's own mapping, made without a claim here, is not what pays.
    s64 again = sys_weft_share_for_proc(s, WEFT_TEST_VA, 2u * PAGE_SIZE);
    MR(again > 0 && kept(f->maker) == 2u, "shared again");
    s64 va = weft_map_claimed(c, priv, (u64)again, 0, 0);
    MR(va > 0 && priv->weft, "mapped");
    MR(kept(f->maker) == 0u && kept(f->taker) == 2u, "the client pays, once, and the server no more");

    // A second map on the same fd loses to the first and gives its own claims back.
    u64 other = 0;
    struct Burrow *one = burrow_create_anon(PAGE_SIZE, false);
    if (one) { other = weft_share_register(s, one); burrow_unref(one); }
    MR(other && weft_map_claimed(c, priv, other, 8, 0) == va, "the loser answers the winner's address");
    MR(kept(f->maker) == 0u && kept(f->taker) == 2u, "and what it had claimed is given back");

    MR(!sys_burrow_detach_for_proc(c, (u64)va, 2u * PAGE_SIZE) && kept(f->taker) == 2u,
       "without its mapping the binding's pin pays");
    pay_close(priv, c);
    MR(kept(f->taker) == 0u, "and the close gives it back");

    again = sys_weft_share_for_proc(s, WEFT_TEST_VA, 2u * PAGE_SIZE);
    va = again > 0 ? weft_map_claimed(c, priv, (u64)again, 0, 0) : -1;
    MR(va > 0 && kept(f->taker) == 2u, "mapped again");
    pay_close(priv, c);
    MR(!vma_lookup(c, (u64)va) && kept(f->taker) == 0u, "a close unmaps it, and gives back both");

    again = sys_weft_share_for_proc(s, WEFT_TEST_VA, 2u * PAGE_SIZE);
    va = again > 0 ? weft_map_claimed(c, priv, (u64)again, 0, 0) : -1;
    MR(va > 0 && kept(f->taker) == 2u, "and once more");
    struct weft_binding *b = priv->weft;
    priv->weft = NULL;
    weft_reap_unregister(b);
    weft_binding_release(b);
    MR(kept(f->taker) == 2u, "without the binding the mapping pays");
    MR(vma_lookup(c, (u64)va) != NULL, "and the Proc's end is left to unmap it");
done:
    if (priv->weft) pay_close(priv, c);
#undef MR
    return error;
}
// What is shared in comes with its leaves (ARCH 6.5): a compositor's window, a GPU buffer and a
// flow's ring, claimed by a client with room for just that, or for a page less.
struct shared_in { const struct share_pay *f; struct dev9p_priv *priv; bool ring; };
static s64 shared_in_call(void *arg) {
    struct shared_in *m = arg;
    struct Proc *s = m->f->server;
    s64 id = 0;
    if (m->ring) {
        struct Burrow *one = burrow_create_anon(2u * PAGE_SIZE, false);
        if (one) { id = (s64)weft_share_register(s, one); burrow_unref(one); }
    } else {
        id = sys_weft_share_for_proc(s, WEFT_TEST_VA, 2u * PAGE_SIZE);
    }
    if (id <= 0) return -1;
    s64 va = weft_map_claimed(m->f->client, m->priv, (u64)id, m->ring ? 8 : 0, 0);
    // Refused, it is neither bound nor paid for on either side.
    return va == -T_E_NOMEM && (m->priv->weft || kept(m->f->maker) || kept(m->f->taker)) ? -1 : va;
}
static void shared_in_undo(void *arg, u64 va) {
    struct shared_in *m = arg;
    (void)va;
    pay_close(m->priv, m->f->client);
}
void test_weft_map_comes_with_its_leaves(void) {
    const char *error[3] = { 0 };
    bool none = true;
    for (int kind = 0; kind < 3; kind++) {
        struct share_pay f;
        struct shared_in m = { .f = &f, .ring = kind == 2 };
        if (!share_pay_begin(&f)) error[kind] = "two Procs and their accounts";
        else {
            m.priv = pay_priv(f.server);
            u64 id = kind < 2 ? pay_share(f.server, kind == 1) : 0;     // made, and withdrawn
            if (kind < 2 && (!id || weft_share_unregister(f.server, id) != 0)) error[kind] = "a buffer to share";
            else error[kind] = test_comes_with_its_leaves(f.client, shared_in_call, shared_in_undo, &m,
                                                          2u * PAGE_SIZE, true);
        }
        if (f.server) weft_share_release_owner(f.server);
        none &= share_pay_end(&f);
    }
    TEST_ASSERT(!error[0], error[0]);
    TEST_ASSERT(!error[1], error[1]);
    TEST_ASSERT(!error[2], error[2]);
    TEST_ASSERT(none, "no claim, record or account is left");
}
// Killed between two pieces of the leaves, a map is not left behind: no binding says that it is
// there, so in a space that lives on no close would take it out.
#define LONG_WEAVE (600u * PAGE_SIZE)
static struct Proc *g_killed_in_gap;
static const char *volatile g_weft_dies;
static void kill_in_gap(struct AddrSpace *as, u64 at) {
    (void)as; (void)at;
    if (g_killed_in_gap) __atomic_store_n(&g_killed_in_gap->group_exit_msg, "killed", __ATOMIC_RELEASE);
    g_killed_in_gap = NULL;
}
static const char *map_killed(const struct share_pay *f, struct dev9p_priv *priv) {
    struct Proc *self = current_thread()->proc;
    const struct AddrSpace *as = f->client->as;
    const u32 maps = as->vma_count, lent = as->shared_map_pages, paid = as->page_count;
    u64 id = pay_share_of(f->server, false, LONG_WEAVE);
    if (!id) return "a weave of three pieces, shared";
    g_killed_in_gap = self;
    burrow_piece_pause_hook_for_test(kill_in_gap);
    s64 va = weft_map_claimed(f->client, priv, id, 0, 0);
    burrow_piece_pause_hook_for_test(NULL);
    __atomic_store_n(&self->group_exit_msg, NULL, __ATOMIC_RELEASE);
    if (g_killed_in_gap || va != -(s64)T_E_IO)               return "killed between two pieces it says so";
    if (priv->weft)                                          return "it is not bound";
    if (as->vma_count != maps || as->shared_map_pages != lent || as->page_count != paid)
        return "nor left mapped";
    if (kept(f->maker) || kept(f->taker))                    return "and nobody pays for it";
    s64 again = sys_weft_share_for_proc(f->server, WEFT_TEST_VA, LONG_WEAVE);
    va = again > 0 ? weft_map_claimed(f->client, priv, (u64)again, 0, 0) : -1;
    bool all = va > 0;
    for (u64 at = 0; all && at < LONG_WEAVE; at += PAGE_SIZE)
        all = mmu_user_pte_admits(f->client->as, (u64)va + at, true, false);
    if (va > 0) pay_close(priv, f->client);
    return all ? NULL : "control: one that is not killed has every leaf";
}
static void map_killed_child(void *arg) {
    (void)arg;
    struct share_pay f;
    const char *error = share_pay_begin(&f) ? map_killed(&f, pay_priv(f.server))
                                            : "two Procs and their accounts";
    if (f.server) weft_share_release_owner(f.server);
    if (!share_pay_end(&f) && !error) error = "no claim, record or account is left";
    g_weft_dies = error;
    exits("ok");
}
void test_weft_map_killed_between_the_leaves(void) {
    g_weft_dies = "the child did not get here";
    int status = -1, pid = rfork(RFPROC, map_killed_child, NULL);
    const int ended = pid > 0 ? wait_pid(&status) : -1;
    TEST_ASSERT(pid > 0 && ended == pid && status == 0, "fixture: a child");
    TEST_ASSERT(!g_weft_dies, g_weft_dies);
}

// What Weft takes out by itself, a long weave or GPU buffer, goes as an unmap of the program's
// does: its leaves in pieces, with the space's lock free between two of them, and the mapping at
// the end. A sibling that puts something else there in between keeps it. The reaper is a thread of
// the kernel's, and gives the CPU away between two pieces only, as a call's body does.
enum { GOES_CLOSED, GOES_LOST, GOES_REAPED, GOES_REFILLED, GOES_REPLACED, GOES_QUIESCED, GOES };
static struct { struct Proc *p; u64 va; u32 gaps, bodies; bool whole, replace, quiesce, ok; } g_goes;
static bool goes_leaf(const struct AddrSpace *as, u64 at) {
    return mmu_user_pte_admits((struct AddrSpace *)as, g_goes.va + at, true, false);
}
static void goes_gap(struct AddrSpace *as, u64 at) {
    struct Proc *p = g_goes.p;
    if (at || !p || as != p->as) return;             // a fill's pause, or another space's
    const u32 gap = g_goes.gaps++;
    g_goes.bodies += current_thread()->in_syscall != 0;
    const u64 piece = (u64)SCHED_LOOP_STRIDE * PAGE_SIZE;
    spin_lock(&as->lock);
    const struct Vma *m = vma_lookup_in(as, g_goes.va);
    g_goes.whole &= m && m->vaddr_start == g_goes.va && m->vaddr_end == g_goes.va + LONG_WEAVE &&
                    !goes_leaf(as, gap * piece) && goes_leaf(as, (gap + 1u) * piece);
    if (g_goes.quiesce) as->quiesced = true;
    spin_unlock(&as->lock);
    if (!g_goes.replace || gap) return;
    g_goes.p  = NULL;                                // these pause too
    g_goes.ok = sys_burrow_detach_for_proc(p, g_goes.va, LONG_WEAVE) == 0;
    struct Burrow *own = burrow_create_anon(LONG_WEAVE, false);
    if (own && g_goes.ok) {
        spin_lock(&as->lock);
        g_goes.ok = burrow_map(p, own, g_goes.va, LONG_WEAVE, VMA_PROT_RW) == 0;
        if (g_goes.ok) g_goes.ok = burrow_fill(p, own, g_goes.va, LONG_WEAVE) == 0;
        else           spin_unlock(&as->lock);
    }
    g_goes.ok &= own != NULL;
    if (own) burrow_unref(own);
    g_goes.p = p;
}
static const char *weft_goes(const struct share_pay *f, struct dev9p_priv *priv, u32 how) {
    struct Proc *s = f->server, *c = f->client;
    const u32 lent = c->as->shared_map_pages;
    u64 id = pay_share_of(s, how == GOES_REFILLED, LONG_WEAVE);
    s64 va = id ? weft_map_claimed(c, priv, id, 0, 0) : -1, won = 0;
    if (va <= 0) return "600 pages, shared and mapped";
    struct weft_binding *b = priv->weft;
    const u64 now = 9000ull * 1000 * 1000;
    if (how == GOES_LOST) {
        // Of two maps on one fd the second finds the first's binding, and takes its own out.
        id = (u64)sys_weft_share_for_proc(s, WEFT_TEST_VA, LONG_WEAVE);
        spin_lock(&c->as->lock);
        const int gap = vma_find_gap(c, LONG_WEAVE, EXEC_USER_BURROW_BASE, EXEC_USER_BURROW_TOP, &g_goes.va);
        spin_unlock(&c->as->lock);
        if (gap != 0) return "room for another";
    } else {
        g_goes.va = (u64)va;
        if (how >= GOES_REAPED) {
            weft_reap_unregister(b);
            weft_reap_register_for_test(b, priv->client);
            proc_test_link(c);
            reap_fake_session_kill();
            (void)weft_reap_sweep_for_test(now);
        }
    }
    g_goes.p = c;
    g_goes.gaps = g_goes.bodies = 0;
    g_goes.whole = g_goes.ok = true;
    g_goes.replace = how == GOES_REPLACED;
    g_goes.quiesce = how == GOES_QUIESCED;
    int swept = 1;
    const u8 marker = current_thread()->in_syscall;
    burrow_piece_pause_hook_for_test(goes_gap);
    if (how == GOES_CLOSED)    pay_close(priv, c);
    else if (how == GOES_LOST) won = weft_map_claimed(c, priv, id, 0, 0);
    else                       swept = weft_reap_sweep_for_test(now + WEFT_REAP_GRACE_NS + 1);
    burrow_piece_pause_hook_for_test(NULL);
    if (how >= GOES_REAPED) proc_test_unlink(c);
    c->as->quiesced = false;

    const struct Vma *m = vma_lookup(c, g_goes.va);
    const bool first = goes_leaf(c->as, 0), last = goes_leaf(c->as, LONG_WEAVE - PAGE_SIZE);
    const u32 still = c->as->shared_map_pages;
    const char *error = NULL;
    if (!g_goes.whole)                                     error = "a piece a hold, and the mapping there until the end";
    else if (g_goes.gaps != (how >= GOES_REPLACED ? 1u : 2u)) error = "three pieces of 600 leaves";
    else if (how >= GOES_REAPED && (g_goes.bodies != g_goes.gaps || current_thread()->in_syscall != marker))
        error = "the reaper's pieces go as a call's do, and then it is a thread of the kernel's again";
    else if (swept != 1 || !g_goes.ok || (how == GOES_LOST && won != va)) error = "what was asked for came of it";
    else if (how == GOES_QUIESCED ? !m || first || !last || still != lent + 600u
           : how == GOES_REPLACED ? !m || !first || !last || still != lent
           : how == GOES_REFILLED ? !m || first || last || still != lent
           : m || first || last || still != (how == GOES_LOST ? lent + 600u : lent))
        error = "what is there after it";
    if (priv->weft) pay_close(priv, c);
    if (how >= GOES_REPLACED && sys_burrow_detach_for_proc(c, g_goes.va, LONG_WEAVE) && !error)
        error = "what was left alone goes with an unmap";
    return error;
}
void test_weft_what_it_unmaps_goes_in_pieces(void) {
    const char *error[GOES] = { 0 };
    bool none[GOES];
    for (u32 how = 0; how < GOES; how++) {
        struct share_pay f;
        error[how] = share_pay_begin(&f) ? weft_goes(&f, pay_priv(f.server), how)
                                         : "two Procs and their accounts";
        if (f.server) weft_share_release_owner(f.server);
        none[how] = share_pay_end(&f);
    }
    for (u32 how = 0; how < GOES; how++) {
        TEST_ASSERT(!error[how], error[how]);
        TEST_ASSERT(none[how], "no claim, record or account is left");
    }
}

// A map that is refused a page table has taken its mapping out by itself. A sibling that maps the
// same buffer there before the call is through keeps what it was given.
static struct { struct Proc *p; struct dev9p_priv *priv; u64 id; u32 budget, maps; s64 va; } g_again;
static void maps_it_again(struct AddrSpace *as, u64 at) {
    struct Proc *p = g_again.p;
    if (at || !p || as != p->as || as->vma_count != g_again.maps) return;
    g_again.p = NULL;
    as->page_budget = g_again.budget;
    g_again.va = weft_map_claimed(p, g_again.priv, g_again.id, 0, 0);
}
static const char *refused_beside(const struct share_pay *f, struct dev9p_priv *priv) {
    struct Proc *s = f->server, *c = f->client;
    struct AddrSpace *as = c->as;
    const u32 paid = as->page_count, budget = as->page_budget;
    g_again.priv   = priv;
    g_again.budget = budget;
    g_again.maps   = as->vma_count;
    g_again.va     = -1;
    u64 id = pay_share_of(s, false, LONG_WEAVE);
    s64 va = id ? weft_map_claimed(c, priv, id, 0, 0) : -1;
    if (va <= 0) return "600 pages, shared and mapped";
    const u32 tables = as->page_count - paid;
    const u32 beside = as->shared_map_pages;      // within the same budget, counted apart
    pay_close(priv, c);
    id         = (u64)sys_weft_share_for_proc(s, WEFT_TEST_VA, LONG_WEAVE);
    g_again.id = (u64)sys_weft_share_for_proc(s, WEFT_TEST_VA, LONG_WEAVE);
    if (as->page_count != paid || tables < 2u) return "(premise) it has page tables, and they go with it";
    as->page_count  = paid + beside;               // room for what is lent: the tables decide
    as->page_budget = paid + beside + tables - 1u;
    g_again.p = c;
    burrow_piece_pause_hook_for_test(maps_it_again);
    s64 rc = weft_map_claimed(c, priv, id, 0, 0);
    burrow_piece_pause_hook_for_test(NULL);
    as->page_budget = budget;
    as->page_count -= beside;
    const char *error = NULL;
    if (g_again.p || rc != -(s64)T_E_NOMEM) error = "short of its last table it is refused";
    else if (g_again.va != va)              error = "(premise) the sibling is given the same address";
    else if (!vma_lookup(c, (u64)va) || !priv->weft || priv->weft->guest_va != (u64)va)
        error = "what the sibling was given stays";
    for (u64 at = 0; !error && at < LONG_WEAVE; at += PAGE_SIZE)
        if (!mmu_user_pte_admits(as, (u64)va + at, true, false)) error = "with every leaf";
    if (priv->weft) pay_close(priv, c);
    return error;
}
void test_weft_refused_map_leaves_a_siblings(void) {
    struct share_pay f;
    const char *error = share_pay_begin(&f) ? refused_beside(&f, pay_priv(f.server))
                                            : "two Procs and their accounts";
    if (f.server) weft_share_release_owner(f.server);
    bool none = share_pay_end(&f);
    TEST_ASSERT(!error, error);
    TEST_ASSERT(none, "no claim, record or account is left");
}
void test_weft_map_pays_retention(void) {
    struct share_pay f;
    const char *error = share_pay_begin(&f) ? map_retention(&f, pay_priv(f.server))
                                            : "two Procs and their accounts";
    if (f.server) weft_share_release_owner(f.server);
    bool none = share_pay_end(&f);
    TEST_ASSERT(error == NULL, error);
    TEST_ASSERT(none, "no claim, record or account is left");
}

// Wherever the share, the binding or the client's mapping is the last to keep the buffer, its
// pages go first and their price after.
static u64 pay_share_alone(struct Proc *server) {        // the share alone keeps it
    u64 id = pay_share(server, false);
    if (!id) return 0;
    spin_lock(&server->as->lock);
    int rc = burrow_unmap(server, WEFT_TEST_VA, 2u * PAGE_SIZE);
    spin_unlock(&server->as->lock);
    return rc == 0 ? id : 0;
}
// Read where a refund leaves nobody paying: a sharer's goes back earlier, while the client pays.
static const struct share_pay *g_pays;
static u64 live_unpaid(void) {
    return kept(g_pays->maker) || kept(g_pays->taker) ? 0u : kobj_dma_live_count();
}
enum { LAST_WITHDRAWN, LAST_OWNER, LAST_REFUSED, LAST_LIMIT, LAST_PIN, LAST_MAPPING, LASTS };
static const char *retention_ends_last(const struct share_pay *f, struct dev9p_priv *priv) {
    static const char *const late[LASTS] = {
        "a withdrawn share's pages go before their price", "a dead owner's share's do",
        "a map refused for want of memory lets go first", "a map past the limit does",
        "a binding's pin goes first", "a mapping that outlives its binding does" };
    struct Proc *s = f->server, *c = f->client;
    for (u32 last = 0; last < LASTS; last++) {
        u64 none = kobj_dma_live_count(), id = pay_share_alone(s);
        if (!id || kept(f->maker) != 2u) return "a buffer that its share alone keeps";
        s64 va = 0;
        u32 count = c->as->shared_map_pages;
        if (last >= LAST_PIN) {
            va = weft_map_claimed(c, priv, id, 0, 0);
            if (va <= 0 || !priv->weft) return "mapped";
        }
        if (last == LAST_PIN && sys_burrow_detach_for_proc(c, (u64)va, 2u * PAGE_SIZE)) return "detached";
        if (last == LAST_MAPPING) {
            struct weft_binding *b = priv->weft;
            priv->weft = NULL;
            weft_reap_unregister(b);
            weft_binding_release(b);
        }
        g_pays = f;
        (void)retain_watch_for_test(live_unpaid);
        bool ok = true;
        switch (last) {
        case LAST_WITHDRAWN: ok = weft_share_unregister(s, id) == 0; break;
        case LAST_OWNER:     weft_share_release_owner(s); break;
        case LAST_REFUSED:
            kmem_cache_test_refuse("retain_hold", 0);
            ok = weft_map_claimed(c, priv, id, 0, 0) == -T_E_NOMEM && kmem_cache_test_refused();
            break;
        case LAST_LIMIT:
            c->as->shared_map_pages = c->as->page_budget;
            ok = weft_map_claimed(c, priv, id, 0, 0) == -T_E_NOMEM;
            c->as->shared_map_pages = count;
            break;
        case LAST_PIN:       pay_close(priv, c); break;
        default:             ok = sys_burrow_detach_for_proc(c, (u64)va, 2u * PAGE_SIZE) == 0; break;
        }
        u64 seen = retain_watch_for_test(NULL);
        if (!ok || kept(f->maker) || kept(f->taker)) return "let go of, and nobody pays";
        if (seen != none) return late[last];
    }
    return NULL;
}
void test_weft_retention_ends_last(void) {
    struct share_pay f;
    struct dev9p_priv *priv = share_pay_begin(&f) ? pay_priv(f.server) : NULL;
    const char *error = priv ? retention_ends_last(&f, priv) : "two Procs and their accounts";
    (void)retain_watch_for_test(NULL);
    if (priv && priv->weft) pay_close(priv, f.client);
    if (f.server) weft_share_release_owner(f.server);
    bool none = share_pay_end(&f);
    TEST_ASSERT(error == NULL, error);
    TEST_ASSERT(none, "no claim, record or account is left");
}

// A ring that its sharer unmaps before the guest comes is paid for by the sharer until then, and
// no longer. Refused, its memory goes too; mapped, it is the guest that is counted for it. One that
// it unmaps after the guest came (NOT_FIRST) it pays for until then. One that is its own guest
// (FIRST_OWN) is counted as any guest is.
enum { FIRST_KIND, FIRST_CLAIM, FIRST_LIMIT, FIRST_GEOMETRY, FIRST_MAPPED, FIRST_OWN, NOT_FIRST, FIRSTS };
static const char *sharer_unmaps_first(const struct share_pay *f, struct dev9p_priv *priv) {
    static const char *const pays[FIRSTS] = {
        "a ring said to be a window is refused, and its sharer pays on", "so is one whose claim is refused",
        "and one past the guest's limit", "and one of three entries", "a guest maps it, and its sharer pays on",
        "a sharer that is its own guest pays twice", "a sharer that maps its ring yet pays for it" };
    struct Proc *s = f->server;
    const u64 size = 2u * PAGE_SIZE;
    for (u32 how = 0; how < FIRSTS; how++) {
        struct Proc *c = how == FIRST_OWN ? s : f->client;
        const u32 paid = held_by(s), count = c->as->shared_map_pages;
        const u64 gone = burrow_total_destroyed();
        s64 va = sys_burrow_attach_for_proc(s, size);
        s64 id = va > 0 ? sys_weft_share_for_proc(s, (u64)va, size) : -1;
        const u64 at = (u64)va;
        if (id <= 0 || (how != NOT_FIRST && sys_burrow_detach_for_proc(s, at, size) != 0))
            return "a ring, shared and unmapped";
        const u32 pages = (u32)burrow_backing_pages(size);
        if (held_by(s) != paid + pages) return "the share keeps it, and its sharer pays";
        if (how == FIRST_CLAIM) kmem_cache_test_refuse("retain_hold", 0);
        if (how == FIRST_LIMIT) c->as->shared_map_pages = c->as->page_budget;
        va = weft_map_claimed(c, priv, (u64)id, how == FIRST_KIND ? 0 : how == FIRST_GEOMETRY ? 3 : 8, 0);
        if (how == FIRST_LIMIT) c->as->shared_map_pages = count;
        if (how == FIRST_CLAIM && !kmem_cache_test_refused()) return "no claim was asked for";
        if ((how >= FIRST_MAPPED) != (va > 0)) return "the last three are mapped";
        if (held_by(s) != paid + (how == NOT_FIRST ? pages : 0u)) return pays[how];
        if (how == NOT_FIRST && sys_burrow_detach_for_proc(s, at, size) != 0) return "the sharer unmaps it too";
        if (how >= FIRST_MAPPED) {
            if (held_by(s) != paid) return "its last unmap ends what it pays";
            if (c->as->shared_map_pages != count + 2u) return "the guest is counted for it";
            if (how == NOT_FIRST && sys_burrow_detach_for_proc(c, (u64)va, size) != 0) return "the guest unmaps it";
            pay_close(priv, c);                         // unmaps it where the guest has not
            if (c->as->shared_map_pages != count) return "the guest is counted for it no more";
        }
        if (burrow_total_destroyed() != gone + 1u) return "then the memory goes";
        if (held_by(s) != paid) return "and nothing is given back twice";
    }
    return NULL;
}
void test_weft_sharer_unmaps_first(void) {
    struct share_pay f;
    struct dev9p_priv *priv = share_pay_begin(&f) ? pay_priv(f.server) : NULL;
    const char *error = "two Procs and their accounts";
    if (priv) {
        proc_test_link(f.server);        // a refund looks for the space among the Procs
        proc_test_link(f.client);        // and finds this one's before it
        f.client->as->page_count += 8;
        const u32 had = held_by(f.client);
        error = sharer_unmaps_first(&f, priv);
        if (!error && held_by(f.client) != had) error = "the space that paid is refunded";
        f.client->as->page_count -= 8;
        if (priv->weft) pay_close(priv, f.client);
        proc_test_unlink(f.client);
        proc_test_unlink(f.server);
    }
    if (f.server) weft_share_release_owner(f.server);
    bool none = share_pay_end(&f);
    TEST_ASSERT(error == NULL, error);
    TEST_ASSERT(none, "no claim, record or account is left");
}

// A service is exempt from the pool's size, so what it allocates for a client may come out of the
// system's reserve. A program does not get to keep that: with the pool past its size a ring is
// refused, and a buffer from outside the pool enters it as the program's own memory would.
static u32 g_reserve_asked, g_reserve_gives;
static u32 reserve_reclaim(u32 npages) {
    (void)npages;
    g_reserve_asked++;
    const u32 gives = g_reserve_gives;
    g_reserve_gives = 0;
    if (gives) capacity_pool_unpark_for_test(gives);
    return gives;
}
// One more claim of the same buffer, that comes while the first looks for room: from inside the
// first's reclaim. It takes half of what that gives, or all of it, which the first may hear of or not.
static struct KObj_DMA *g_reserve_beside;
static bool g_reserve_beside_in, g_reserve_beside_tells;
static u32 reserve_beside(u32 npages) {
    (void)npages;
    struct KObj_DMA *k = g_reserve_beside;
    const u32 gives = g_reserve_gives;
    g_reserve_beside = NULL;
    g_reserve_gives = 0;
    if (!k) return 0;
    capacity_pool_unpark_for_test(gives);
    g_reserve_beside_in = kobj_dma_enter_pool(k);
    return g_reserve_beside_tells ? gives : 0u;
}
// A weave of two blocks enters the pool whole, and once: beside another claim, with room for both
// charges for a moment, or for one. A buffer whose voucher is still to be spent is there already.
// The charge and its mark are one hold of the accounts' lock, so no claim meets the one without the
// other. A claim that came first shows afterwards: FOR_ONE by the try that follows the reclaim,
// FOR_ONE_UNTOLD, where the reclaim says that it found nothing, by the look before the refusal.
static const char *enters_the_pool_once(u32 *parked) {
    const u64 size = SKEIN_BLOCK + PAGE_SIZE;
    const u32 plan = (u32)kobj_dma_plan_pages(size);
    enum { ALONE, FOR_TWO, FOR_ONE, FOR_ONE_UNTOLD, VOUCHER, LEGS };
    for (u32 leg = 0; leg < LEGS; leg++) {
        const u32 pool = capacity_pool_charged();
        const u64 outside = account_unpooled();
        int err = 0;
        struct KObj_DMA *k = leg == VOUCHER ? kobj_dma_create_funded(size, false, &err) : kobj_dma_create_weave(size, &err);
        if (!k) return "two blocks";
        const u64 out = account_unpooled() - outside;
        const u32 room = leg == ALONE ? plan : 0u;
        *parked = capacity_pool_pages() - capacity_pool_charged() - room;
        const u32 gives = leg == FOR_TWO ? 2u * plan : leg == FOR_ONE || leg == FOR_ONE_UNTOLD ? plan : 0u;
        capacity_pool_park_for_test(*parked);
        g_reserve_beside = gives ? k : NULL;
        g_reserve_beside_in = false;
        g_reserve_beside_tells = leg != FOR_ONE_UNTOLD;
        g_reserve_gives = gives;
        *parked -= gives;
        const u32 before = capacity_pool_charged() - gives;
        const bool in = kobj_dma_enter_pool(k);
        const bool beside = g_reserve_beside_in;
        g_reserve_beside = NULL;
        g_reserve_gives = 0;
        const u32 took = capacity_pool_charged() - before;
        const u64 left = account_unpooled() - outside;
        kobj_dma_unref(k);
        const bool back = capacity_pool_charged() == before && account_unpooled() == outside;
        capacity_pool_unpark_for_test(*parked);
        *parked = 0;
        if (out != (leg == VOUCHER ? 0u : plan)) return "(premise) outside the pool, but for a voucher's";
        if (gives && !beside) return "(premise) another claim came first";
        if (!in) return "it is in the pool, whoever took it in";
        if (took != (leg == VOUCHER ? 0u : plan) || left != 0u) return "with all its blocks, and once";
        if (leg != VOUCHER && (!back || capacity_pool_charged() != pool)) return "and all of it comes back";
        if (leg == VOUCHER && (account_unpooled() != outside || capacity_pool_charged() != pool))
            return "a voucher's block that no account holds is not charged again";
    }
    return NULL;
}
void test_weft_enters_the_pool_once(void) {
    u32 parked = 0;
    capacity_reclaim_only_for_test(reserve_beside);
    const char *error = enters_the_pool_once(&parked);
    capacity_reclaim_restore_for_test();
    if (parked) capacity_pool_unpark_for_test(parked);
    TEST_ASSERT(error == NULL, error);
    struct page *p = alloc_user_cache_page(account_root());
    if (p) free_pages(p, 0);
    TEST_ASSERT(p, "a cache has a page again after the searches");
}
// Two claims of one buffer, and room for one: the other comes in behind the question that the first was
// refused, and before the count by which its search ends. The buffer is in the pool all the same.
static struct { struct KObj_DMA *k; u32 plan; bool in; } g_last;
static void the_other_claims(void) {
    capacity_reclaim_spare_asked_for_test(NULL);
    capacity_pool_unpark_for_test(g_last.plan);
    g_last.in = kobj_dma_enter_pool(g_last.k);
}
void test_weft_a_claim_beside_the_last_look_counts(void) {
    u32 tries = 0, room;
    bool in, quiet;
    capacity_reclaim_only_for_test(NULL);
    capacity_reclaim_spare_for_test(0);
    do {
        int err = 0;
        g_last.k = kobj_dma_create_weave(PAGE_SIZE, &err);
        if (!g_last.k) break;
        g_last.plan = (u32)kobj_dma_plan_pages(PAGE_SIZE);
        g_last.in   = false;
        test_pool_leave(0);
        capacity_reclaim_spare_asked_for_test(the_other_claims);
        in    = kobj_dma_enter_pool(g_last.k);
        room  = capacity_pool_pages() - capacity_pool_charged();
        kobj_dma_unref(g_last.k);
        quiet = test_pool_back();
    } while (!quiet && ++tries < TEST_POOL_TRIES);
    capacity_reclaim_restore_for_test();
    TEST_ASSERT(g_last.k, "a buffer");
    TEST_ASSERT(quiet, "premise: a pool that nobody else moves");
    TEST_ASSERT(g_last.in, "premise: another claim, when the first has been refused");
    TEST_ASSERT(in, "it is in the pool, by the other claim");
    TEST_EXPECT_EQ(room, 0u, "and once");
}
// Each step of the reclaim can give as little as one page, so a thread that is to die goes no
// further than the step it is in: the look for the pool's size, the charge, and what is set aside
// for a voucher, which can be as much as the pool.
static u32 g_reserve_steps;
static u32 reserve_page_by_page(u32 npages) {
    (void)npages;
    g_reserve_steps++;
    capacity_pool_unpark_for_test(1u);
    return 1u;
}
enum reserve_way { RESERVE_LOOK, RESERVE_CHARGE, RESERVE_ASIDE, RESERVE_WAYS };
static const char *reserve_looks(enum reserve_way way, bool dies) {
    struct Proc *self = current_thread()->proc;
    const u32 want = 4u;
    const u32 parked = capacity_pool_pages() - capacity_pool_charged() + (way == RESERVE_LOOK ? want : 0u);
    capacity_pool_park_for_test(parked);
    g_reserve_steps = 0;
    if (dies) __atomic_store_n(&self->group_exit_msg, "killed", __ATOMIC_RELEASE);
    const bool room = way == RESERVE_LOOK   ? capacity_within_size()
                    : way == RESERVE_CHARGE ? capacity_charge_in_turns(want)
                                            : account_reserve(self->account, CLASS_ALLOC, want, false);
    __atomic_store_n(&self->group_exit_msg, NULL, __ATOMIC_RELEASE);
    if (room && way == RESERVE_CHARGE) capacity_uncharge(want);
    if (room && way == RESERVE_ASIDE)  account_unreserve(self->account, CLASS_ALLOC, want);
    const u32 steps = g_reserve_steps;
    capacity_pool_unpark_for_test(parked - steps);
    if (dies) return room || steps != 1u ? "a thread that is to die goes one step" : NULL;
    return !room || steps != want ? "control: another goes on until there is room" : NULL;
}
static void reserve_dies_child(void *arg) {
    (void)arg;
    const char *error = NULL;
    capacity_reclaim_only_for_test(reserve_page_by_page);
    for (u32 leg = 0; !error && leg < 2u * RESERVE_WAYS; leg++)
        error = reserve_looks((enum reserve_way)(leg / 2u), (leg & 1u) != 0u);
    capacity_reclaim_restore_for_test();
    g_weft_dies = error;
    exits("ok");
}
void test_weft_reclaim_stops_for_a_death(void) {
    g_weft_dies = "the child did not get here";
    int status = -1, pid = rfork(RFPROC, reserve_dies_child, NULL);
    const int ended = pid > 0 ? wait_pid(&status) : -1;
    TEST_ASSERT(pid > 0 && ended == pid && status == 0, "fixture: a child");
    TEST_ASSERT(!g_weft_dies, g_weft_dies);
}
static const char *nothing_from_the_reserve(const struct share_pay *f, struct dev9p_priv *priv, u32 *parked) {
    enum { REFUSED, RECLAIMED, ROOM, EXEMPT, LEGS };
    struct Proc *s = f->server, *c = f->client;
    const u64 size = 2u * PAGE_SIZE;
    // The client has the page table that its mapping goes into: only the pages are in question.
    const s64 warm = sys_burrow_attach_for_proc(c, PAGE_SIZE);
    if (warm <= 0) return "a page of the client's own";
    for (u32 ring = 0; ring < 2u; ring++) {
        for (u32 leg = 0; leg < LEGS; leg++) {
            const u32 pool = capacity_pool_charged(), lent = c->as->shared_map_pages;
            const u64 outside = account_unpooled();
            const s64 at = ring ? sys_burrow_attach_for_proc(s, size) : 0;
            const s64 id = !ring ? (s64)pay_share(s, false)
                         : at > 0 ? sys_weft_share_for_proc(s, (u64)at, size) : -1;
            if (id <= 0) return "a ring or a weave, shared";
            if (account_unpooled() != outside + (ring ? 0u : 2u)) return "(premise) only the weave is outside the pool";
            // The ring is counted already and the weave is not: each lacks one page, or has four.
            const u32 had = capacity_pool_charged(), bound = capacity_pool_pages();
            const u32 full = bound - had - (ring ? 0u : 2u) + 1u;
            *parked = leg == ROOM ? full - 5u : full;
            capacity_pool_park_for_test(*parked);
            g_reserve_asked = 0;
            g_reserve_gives = leg == RECLAIMED ? 1u : 0u;
            if (leg == RECLAIMED) *parked -= 1u;
            const u32 before = capacity_pool_charged();
            if (leg == EXEMPT) c->principal_id = PRINCIPAL_SYSTEM;
            const s64 va = weft_map_claimed(c, priv, (u64)id, ring ? 8 : 0, 0);
            c->principal_id = PRINCIPAL_INVALID;
            const u32 after = capacity_pool_charged();
            const u32 asked = g_reserve_asked;
            capacity_pool_unpark_for_test(*parked);
            *parked = 0;
            if (leg == REFUSED) {
                if (va != -(s64)T_E_NOMEM || priv->weft) return "what the pool has no room for is refused";
                if (asked != 1u) return "after a reclaim that has nothing";
                if (after != before || c->as->shared_map_pages != lent) return "with nothing charged";
                if (account_unpooled() != outside + (ring ? 0u : 2u)) return "and nothing moved into the pool";
            } else {
                if (va <= 0 || !priv->weft) return "with room, or for the system, it is mapped";
                if (asked != (leg == RECLAIMED ? 1u : 0u)) return "and the pool reclaims only when it is short";
                const u32 enters = !ring && leg != EXEMPT ? 2u : 0u;
                if (after != before + enters - (leg == RECLAIMED ? 1u : 0u)) return "a weave is in the pool then, once";
                if (account_unpooled() != outside + (ring ? 0u : 2u) - enters) return "and outside no more";
                // Shared again it is there already, whoever maps it, and a full pool has nothing
                // to say about it.
                if (enters) {
                    *parked = bound - capacity_pool_charged();
                    capacity_pool_park_for_test(*parked);
                    const u32 now = capacity_pool_charged();
                    const s64 more = sys_weft_share_for_proc(s, WEFT_TEST_VA, size);
                    struct weft_binding *first = priv->weft;
                    priv->weft = NULL;
                    const s64 again = more > 0 ? weft_map_claimed(c, priv, (u64)more, 0, 0) : -1;
                    if (again > 0) pay_close(priv, c);
                    priv->weft = first;
                    const u32 then = capacity_pool_charged();
                    capacity_pool_unpark_for_test(*parked);
                    *parked = 0;
                    if (again <= 0 || then != now) return "a second map asks for nothing more";
                }
                pay_close(priv, c);
                if (vma_lookup(c, (u64)va)) return "and it goes with its file";
            }
            if (sys_burrow_detach_for_proc(s, ring ? (u64)at : WEFT_TEST_VA, size) != 0) return "the server unmaps it";
            if (capacity_pool_charged() != pool || account_unpooled() != outside) return "and all of it comes back";
        }
    }
    return NULL;
}
void test_weft_nothing_from_the_reserve(void) {
    struct share_pay f;
    struct dev9p_priv *priv = share_pay_begin(&f) ? pay_priv(f.server) : NULL;
    const char *error = "two Procs and their accounts";
    u32 parked = 0;
    if (priv) {
        f.server->principal_id = PRINCIPAL_SYSTEM;       // as netd and the compositor are
        capacity_reclaim_only_for_test(reserve_reclaim);
        error = nothing_from_the_reserve(&f, priv, &parked);
        capacity_reclaim_restore_for_test();
        if (parked) capacity_pool_unpark_for_test(parked);
        if (priv->weft) pay_close(priv, f.client);
    }
    if (f.server) weft_share_release_owner(f.server);
    bool none = share_pay_end(&f);
    TEST_ASSERT(error == NULL, error);
    TEST_ASSERT(none, "no claim, record or account is left");
}

// SYS_WEFT_SHARE looks the ring up under the space's lock and enters it in the table without that
// lock, with a reference of its own between the two. A sibling that unmaps the ring there leaves it
// to the entry, and the space pays until the entry goes; with the table full it goes at once.
static const char *unmapped_before_its_entry(struct Proc *s, struct Proc *filler, struct Burrow *fill) {
    for (u32 full = 0; full < 2u; full++) {
        const u32 paid = held_by(s);
        const u64 gone = burrow_total_destroyed();
        const s64 va = sys_burrow_attach_for_proc(s, 2u * PAGE_SIZE);
        if (va <= 0) return "a ring";
        spin_lock(&s->as->lock);
        struct Vma *vma = vma_lookup(s, (u64)va);
        struct Burrow *v = vma ? vma->burrow : NULL;
        if (v) burrow_ref(v);
        spin_unlock(&s->as->lock);
        const bool out = v && sys_burrow_detach_for_proc(s, (u64)va, 2u * PAGE_SIZE) == 0;
        const bool kept_so = held_by(s) == paid + 2u && burrow_total_destroyed() == gone;
        while (out && full && weft_share_register(filler, fill)) { }
        const u64 id = out ? weft_share_register(s, v) : 0;
        if (v) weft_pin_drop(v);
        if (!out) return "looked up, then unmapped";
        if (!kept_so) return "the look keeps it, and its sharer pays";
        if ((id == 0u) != (full != 0u)) return "a full table refuses it, and only that";
        if (!full) {
            if (held_by(s) != paid + 2u || burrow_total_destroyed() != gone) return "the entry keeps it, and its sharer pays";
            weft_share_release_owner(s);
        }
        if (burrow_total_destroyed() != gone + 1u) return "then the memory goes";
        if (held_by(s) != paid) return "and its sharer pays no more";
    }
    return NULL;
}
void test_weft_unmapped_before_its_entry(void) {
    struct Proc *s = make_proc(), *filler = make_proc();
    struct Burrow *fill = burrow_create_anon(PAGE_SIZE, false);
    const char *error = "two Procs and a block";
    if (s && filler && fill) {
        proc_test_link(s);               // a refund looks for the space among the Procs
        error = unmapped_before_its_entry(s, filler, fill);
        proc_test_unlink(s);
        weft_share_release_owner(s);
        weft_share_release_owner(filler);
    }
    if (fill) burrow_unref(fill);
    drop_proc(filler);
    drop_proc(s);
    TEST_ASSERT(error == NULL, error);
}

// What a file has mapped goes with it, a flow's ring as well as a window (S29-703), and a further
// map on the file answers only the space that has the first: not one that let it go, nor another
// that has the file.
#define NO_SHARE (~0ull)
static u64 file_share(struct Proc *s, bool ring, u64 size) {
    if (!ring) {
        const s64 id = sys_weft_share_for_proc(s, WEFT_TEST_VA, size);
        return id > 0 ? (u64)id : 0;
    }
    struct Burrow *one = burrow_create_anon(size, false);
    const u64 id = one ? weft_share_register(s, one) : 0;
    if (one) burrow_unref(one);
    return id;
}
static const char *goes_with_its_file(const struct share_pay *f, struct dev9p_priv *priv, bool ring) {
    struct Proc *s = f->server, *c = f->client;
    const u64 size = 2u * PAGE_SIZE;
    const u32 lent = c->as->shared_map_pages;
    if (!ring) {
        const u64 made = pay_share(s, false);
        if (!made || weft_share_unregister(s, made) != 0) return "a window to share";
    }
    for (u32 let_go = 0; let_go < 2u; let_go++) {
        u64 id = file_share(s, ring, size);
        const s64 va = id ? weft_map_claimed(c, priv, id, ring ? 8 : 0, 0) : -1;
        if (va <= 0 || c->as->shared_map_pages != lent + 2u) return "mapped, and counted";
        if (weft_map_claimed(c, priv, NO_SHARE, 0, 0) != va) return "a further map answers the same address";
        if (weft_map_claimed(s, priv, NO_SHARE, 0, 0) != -1) return "and not to another Proc with the file";
        id = file_share(s, ring, size);
        if (!id || weft_map_claimed(s, priv, id, ring ? 8 : 0, 0) != -1)
            return "nor to one whose own map came second";
        if (weft_binding_clunk_unmap(priv->weft, s) != -1 || !vma_lookup(c, (u64)va))
            return "nor does another Proc's close take it out";
        struct Burrow *own = NULL;
        if (let_go) {
            struct Burrow *v = vma_lookup(c, (u64)va)->burrow;       // the binding's pin keeps it
            if (sys_burrow_detach_for_proc(c, (u64)va, size) != 0) return "unmapped by its Proc";
            if (weft_map_claimed(c, priv, NO_SHARE, 0, 0) != -1) return "it is nowhere";
            if (share_locked(c, v, (u64)va - PAGE_SIZE, VMA_PROT_RW) != 0) return "the same memory, a page below";
            const s64 below = weft_map_claimed(c, priv, NO_SHARE, 0, 0);
            if (unmap_locked(c, (u64)va - PAGE_SIZE, size) != 0) return "which goes again";
            if (below != -1) return "that is another mapping of it";
            own = burrow_create_anon(size, false);
            const int rc = own ? map_locked(c, own, (u64)va, size, VMA_PROT_RW) : -1;
            const bool told = rc == 0 && weft_map_claimed(c, priv, NO_SHARE, 0, 0) != -1;
            if (own) burrow_unref(own);
            if (rc != 0) return "other memory at its address";
            if (told) return "which is not what the file has mapped";
        }
        pay_close(priv, c);
        const struct Vma *left = vma_lookup(c, (u64)va);
        if (let_go ? !left || left->burrow != own : left != NULL)
            return let_go ? "the close leaves the other memory" : "the close takes it out";
        if (c->as->shared_map_pages != lent || kept(f->taker) != 0u) return "and nothing is counted or paid";
        if (let_go && unmap_locked(c, (u64)va, size) != 0) return "the other memory goes";
    }
    return NULL;
}
void test_weft_goes_with_its_file(void) {
    const char *error[2] = { 0 };
    bool none = true;
    for (u32 ring = 0; ring < 2u; ring++) {
        struct share_pay f;
        struct dev9p_priv *priv = share_pay_begin(&f) ? pay_priv(f.server) : NULL;
        error[ring] = priv ? goes_with_its_file(&f, priv, ring != 0u) : "two Procs and their accounts";
        if (priv && priv->weft) pay_close(priv, f.client);
        if (f.server) weft_share_release_owner(f.server);
        none &= share_pay_end(&f);
    }
    TEST_ASSERT(!error[0], error[0]);
    TEST_ASSERT(!error[1], error[1]);
    TEST_ASSERT(none, "no claim, record or account is left");
}

// An owner that has left the space which paid: that one is refunded when the owner's shares go.
void test_weft_owner_left_the_space(void) {
    struct Proc *stays = make_proc(), *owner = make_proc();
    TEST_ASSERT(stays && owner, "proc_alloc failed");
    owner->caps = CAP_HW_CREATE;
    struct AddrSpace *const own = owner->as;
    owner->as = stays->as;               // as a child with its parent's memory has it
    const u32 paid = held_by(stays);
    const s64 va = sys_burrow_attach_for_proc(owner, PAGE_SIZE);
    const s64 id = va > 0 ? sys_weft_share_for_proc(owner, (u64)va, PAGE_SIZE) : -1;
    const bool gone = id > 0 && sys_burrow_detach_for_proc(owner, (u64)va, PAGE_SIZE) == 0;
    const u32 meanwhile = held_by(stays) - paid;
    owner->as = own;                     // it runs another program
    proc_test_link(stays);
    weft_share_release_owner(owner);
    proc_test_unlink(stays);
    const u32 after = held_by(stays) - paid, others = held_by(owner);
    drop_proc(owner);
    drop_proc(stays);
    TEST_ASSERT(gone, "a ring, shared and unmapped");
    TEST_EXPECT_EQ(meanwhile, (u32)burrow_backing_pages(PAGE_SIZE), "the share keeps it, and the space pays");
    TEST_EXPECT_EQ(after, 0u, "until the owner ends");
    TEST_EXPECT_EQ(others, 0u, "whose own space has nothing to do with it");
}

// The reaper takes a dead server's buffer away: from a weave's client the mapping too, from
// a GPU buffer's the pages under it. Either way nobody pays for the buffer any more, and the
// zero pages put in its place are the client's private memory, which no claim is for.
static const char *reap_retention(const struct share_pay *f, struct dev9p_priv *priv, bool gpu_bo) {
    const char *error = NULL;
    struct Proc *c = f->client;
    bool linked = false;
#define MR(c, msg) do { if (!(c)) { error = msg; goto done; } } while (0)
    u64 id = pay_share(f->server, gpu_bo);
    s64 va = id ? weft_map_claimed(c, priv, id, 0, 0) : -1;
    MR(va > 0 && kept(f->taker) == 2u, "mapped and paid for");
    struct weft_binding *b = priv->weft;
    weft_reap_unregister(b);                             // from the live sweep to the test's
    weft_reap_register_for_test(b, priv->client);
    proc_test_link(c);
    linked = true;
    vma_drain(f->server);
    reap_fake_session_kill();
    u64 now = 7000ull * 1000 * 1000, live = kobj_dma_live_count();
    MR(weft_reap_sweep_for_test(now) == 0 && kept(f->taker) == 2u, "within the grace the client pays");
    (void)retain_watch_for_test(kobj_dma_live_count);
    int swept = weft_reap_sweep_for_test(now + WEFT_REAP_GRACE_NS + 1);
    u64 seen = retain_watch_for_test(NULL);
    MR(swept == 1, "reclaimed");
    MR(kobj_dma_live_count() == live - 1 && kept(f->taker) == 0u, "the buffer and its price are gone");
    MR(seen == live - 1, "the buffer first");
    MR((vma_lookup(c, (u64)va) != NULL) == gpu_bo, "a GPU buffer's address stays mapped");
    pay_close(priv, c);
    MR(kept(f->taker) == 0u && account_unpaired() == f->was.unpaired, "and the close settles nothing twice");
done:
    if (priv->weft) pay_close(priv, c);
    if (linked) proc_test_unlink(c);
#undef MR
    return error;
}
void test_weft_reap_settles_retention(void) {
    const char *error[2] = { NULL, NULL };
    bool none[2] = { false, false };
    for (unsigned i = 0; i < 2; i++) {
        struct share_pay f;
        error[i] = share_pay_begin(&f) ? reap_retention(&f, pay_priv(f.server), i == 1)
                                       : "two Procs and their accounts";
        if (f.server) weft_share_release_owner(f.server);
        none[i] = share_pay_end(&f);
    }
    TEST_ASSERT(error[0] == NULL, error[0]);
    TEST_ASSERT(none[0], "a weave's client leaves no claim");
    TEST_ASSERT(error[1] == NULL, error[1]);
    TEST_ASSERT(none[1], "nor a GPU buffer's");
}

// =============================================================================
// Vote M102 (COMPOSITOR-SUPERVISION.md section 10): a GPU buffer's or a
// host-visible range's orphan is REFILLED, not unmapped -- Vulkan keeps memory
// mapped from a lost device valid for host access. A weave's orphan is still
// unmapped (weft.reap_orphan_reclaimed).
// =============================================================================

// A synthetic EL0 data abort at `va` (the demand-page tests' shape).
static void reap_fi(struct fault_info *fi, u64 va, bool is_write) {
    fi->vaddr          = va;
    fi->elr            = 0;
    fi->esr            = 0;
    fi->ec             = 0x24;     // EC_DATA_ABORT_LOWER
    fi->fsc            = 0x07;     // FSC_TRANS_FAULT_L3
    fi->fault_level    = 3;
    fi->from_user      = true;
    fi->is_instruction = false;
    fi->is_write       = is_write;
    fi->is_translation = true;
    fi->is_permission  = false;
    fi->is_access_flag = false;
    fi->is_alignment   = false;
    fi->is_external    = false;
}

// Past the grace the client's address is the client's own demand-zero memory,
// at the same VA, length, prot and ceiling: the dead compositor's buffer
// frees (no pin is left on it), the shared-in charge goes, and nothing is
// committed until a touch, which commits one zero page charged to the client.
// The binding is re-armed on the zero Burrow, so the clunk unmaps it as it
// would have unmapped the buffer, and the release frees it.
void test_weft_reap_refills_a_gpu_buffer(void) {
    struct Proc *server = make_proc();
    struct Proc *client = make_proc();
    TEST_ASSERT(server != NULL && client != NULL, "proc_alloc failed");
    struct Burrow *v = NULL;
    struct weft_binding *b = NULL;
    reap_fixture_kind(server, client, true, &v, &b);
    TEST_ASSERT(b != NULL, "fixture built");
    TEST_EXPECT_EQ((int)b->kind, (int)WEFT_BIND_GPU_BO, "(premise) a GPU-buffer binding");

    proc_test_link(client);
    reap_fake_session_init(true);
    weft_reap_register_for_test(b, fx_reap_fake_client());

    u64 now = 4000ull * 1000 * 1000;
    vma_drain(server);
    reap_fake_session_kill();
    TEST_EXPECT_EQ(weft_reap_sweep_for_test(now), 0, "dead sweep 1: stamps, no reclaim");
    TEST_EXPECT_EQ(client->as->shared_map_pages, 2u, "(premise) the share is charged");
    u32 held0 = held_by(client);
    u64 destroyed_before = burrow_total_destroyed();
    u64 live_before = kobj_dma_live_count();

    TEST_EXPECT_EQ(weft_reap_sweep_for_test(now + WEFT_REAP_GRACE_NS + 1), 1,
        "past the grace: reclaimed");
    struct Vma *nv = vma_lookup(client, WEFT_TEST_VA);
    TEST_ASSERT(nv != NULL, "the address stays mapped");
    struct Burrow *z = nv->burrow;
    TEST_ASSERT(z != NULL && z != v, "by another Burrow");
    TEST_EXPECT_EQ((int)z->type, (int)BURROW_TYPE_ANON_LAZY,
        "the client's own demand-zero memory");
    TEST_EXPECT_EQ(nv->vaddr_start, WEFT_TEST_VA, "at the same address");
    TEST_EXPECT_EQ(nv->vaddr_end, WEFT_TEST_VA + 2u * PAGE_SIZE, "over the same length");
    TEST_EXPECT_EQ(nv->prot, (u32)VMA_PROT_RW, "with the same prot");
    TEST_EXPECT_EQ(vma_prot_max(nv), (u32)VMA_PROT_RW, "and the same ceiling");
    TEST_ASSERT(!(nv->flags & VMA_FLAG_SHARED_IN), "no longer a shared-in mapping");
    TEST_EXPECT_EQ(client->as->shared_map_pages, 0u,
        "the shared-in charge went with the buffer");
    TEST_EXPECT_EQ(burrow_total_destroyed(), destroyed_before + 1,
        "the dead compositor's buffer freed");
    TEST_EXPECT_EQ(kobj_dma_live_count(), live_before - 1, "and its chunk with it");
    TEST_EXPECT_EQ(b->burrow, z, "the binding is re-armed on the zero pages");
    TEST_EXPECT_EQ(held_by(client), held0, "nothing is committed before a touch");
    TEST_EXPECT_EQ(weft_reap_sweep_for_test(now + 10 * WEFT_REAP_GRACE_NS), 0,
        "the refilled entry left the registry");

    struct fault_info fi;
    reap_fi(&fi, WEFT_TEST_VA + 64, true);
    TEST_EXPECT_EQ(userland_demand_page(client, &fi), FAULT_HANDLED,
        "a write to the orphaned address resolves");
    TEST_EXPECT_EQ(held_by(client), held0 + 1, "one page, charged to the client");
    spin_lock(&z->lock);
    struct page *pg = pagemap_get(&z->pm, 0);
    spin_unlock(&z->lock);
    TEST_ASSERT(pg != NULL, "the page is the zero Burrow's");
    volatile u64 *w = (volatile u64 *)pa_to_kva(page_to_pa(pg));
    bool zero = true;
    for (size_t i = 0; i < PAGE_SIZE / sizeof(u64); i++)
        if (w[i] != 0) zero = false;
    TEST_ASSERT(zero, "and it reads zero");
    w[8] = 0x5a5a5a5a5a5a5a5aull;          // where the write at +64 lands
    reap_fi(&fi, WEFT_TEST_VA + 64, false);
    TEST_EXPECT_EQ(userland_demand_page(client, &fi), FAULT_HANDLED, "a re-touch resolves");
    spin_lock(&z->lock);
    struct page *pg2 = pagemap_get(&z->pm, 0);
    spin_unlock(&z->lock);
    TEST_EXPECT_EQ(pg2, pg, "to the same page");
    TEST_EXPECT_EQ(w[8], 0x5a5a5a5a5a5a5a5aull, "which keeps what was written");
    TEST_EXPECT_EQ(held_by(client), held0 + 1, "charged once");

    TEST_EXPECT_EQ(weft_binding_again(b, client), (s64)WEFT_TEST_VA, "a map on the same file answers them");
    weft_reap_unregister(b);
    TEST_EXPECT_EQ(weft_binding_clunk_unmap(b, client), 0, "the clunk unmaps the zero pages");
    TEST_ASSERT(vma_lookup(client, WEFT_TEST_VA) == NULL, "the address is free again");
    TEST_EXPECT_EQ(held_by(client), held0, "and its page is uncharged");
    u64 destroyed_mid = burrow_total_destroyed();
    weft_binding_release(b);
    TEST_EXPECT_EQ(burrow_total_destroyed(), destroyed_mid + 1,
        "the release frees the zero Burrow");

    proc_test_unlink(client);
    drop_proc(server);
    drop_proc(client);
}

// The host-visible kind refills too. A synthetic KObj_PCI as
// weft.hostmem_share builds it, kept at ref >= 1 and freed with kfree.
void test_weft_reap_refills_a_hostmem_range(void) {
    struct KObj_PCI *k = kmalloc(sizeof(*k), KP_ZERO);
    TEST_ASSERT(k != NULL, "kmalloc KObj_PCI");
    k->magic = KOBJ_PCI_MAGIC;
    k->ref   = 1;
    k->bars[0].present = true;
    k->bars[0].pa      = 0x80000000ull;
    k->bars[0].size    = 0x10000;
    k->shm[0].present  = true;
    k->shm[0].shmid    = 1;
    k->shm[0].bar      = 0;
    k->shm[0].offset   = 0x1000;
    k->shm[0].length   = 0x4000;
    u64 pa = k->bars[0].pa + k->shm[0].offset;
    struct Burrow *v = burrow_create_hostmem(k, pa, 2u * PAGE_SIZE, MAIR_IDX_NORMAL_NC);
    TEST_ASSERT(v != NULL, "burrow_create_hostmem");

    struct Proc *client = make_proc();
    TEST_ASSERT(client != NULL, "proc_alloc client");
    TEST_EXPECT_EQ(share_locked(client, v, WEFT_TEST_VA, VMA_PROT_RW), 0,
        "the host-visible range is shared into the client");
    burrow_ref(v);                       // the claim's pin, which the binding adopts
    struct weft_binding *b =
        weft_binding_alloc_maponly(v, WEFT_TEST_VA, 2u * PAGE_SIZE, client->pid);
    TEST_ASSERT(b != NULL, "map-only binding over the range");
    TEST_EXPECT_EQ((int)b->kind, (int)WEFT_BIND_HOSTMEM, "(premise) a host-visible binding");

    proc_test_link(client);
    reap_fake_session_init(true);
    weft_reap_register_for_test(b, fx_reap_fake_client());
    u64 now = 5000ull * 1000 * 1000;
    reap_fake_session_kill();
    TEST_EXPECT_EQ(weft_reap_sweep_for_test(now), 0, "dead sweep 1: stamps, no reclaim");
    TEST_EXPECT_EQ(weft_reap_sweep_for_test(now + WEFT_REAP_GRACE_NS + 1), 1,
        "past the grace: reclaimed");
    struct Vma *nv = vma_lookup(client, WEFT_TEST_VA);
    TEST_ASSERT(nv != NULL, "the address stays mapped");
    TEST_ASSERT(nv->burrow != v, "by another Burrow");
    TEST_EXPECT_EQ((int)nv->burrow->type, (int)BURROW_TYPE_ANON_LAZY,
        "the client's own demand-zero memory");
    TEST_EXPECT_EQ(client->as->shared_map_pages, 0u, "the shared-in charge went");
    TEST_EXPECT_EQ(b->burrow, nv->burrow, "the binding is re-armed on the zero pages");
    TEST_EXPECT_EQ(burrow_handle_count(v), 1, "the range keeps only its construction ref");
    TEST_EXPECT_EQ(burrow_mapping_count(v), 0, "and no mapping");

    weft_reap_unregister(b);
    TEST_EXPECT_EQ(weft_binding_clunk_unmap(b, client), 0, "the clunk unmaps the zero pages");
    weft_binding_release(b);
    proc_test_unlink(client);
    drop_proc(client);
    burrow_unref(v);                     // {h:1,m:0} -> free; kobj_pci 2 -> 1
    TEST_EXPECT_EQ((u64)k->ref, 1u, "the range's kobj_pci ref was released at free");
    kfree(k);
}

// The refill's pages are the client's, so they meet the client's cap: at its
// budget the touch is refused (the fault path's answer, snare:segv), and the
// same touch under the budget resolves.
void test_weft_reap_refill_at_cap_faults(void) {
    struct Proc *server = make_proc();
    struct Proc *client = make_proc();
    TEST_ASSERT(server != NULL && client != NULL, "proc_alloc failed");
    TEST_ASSERT(!proc_resource_exempt(client), "(premise) the client is bounded");
    struct Burrow *v = NULL;
    struct weft_binding *b = NULL;
    reap_fixture_kind(server, client, true, &v, &b);
    TEST_ASSERT(b != NULL, "fixture built");

    proc_test_link(client);
    reap_fake_session_init(true);
    weft_reap_register_for_test(b, fx_reap_fake_client());
    u64 now = 6000ull * 1000 * 1000;
    vma_drain(server);
    reap_fake_session_kill();
    TEST_EXPECT_EQ(weft_reap_sweep_for_test(now), 0, "dead sweep 1: stamps, no reclaim");
    TEST_EXPECT_EQ(weft_reap_sweep_for_test(now + WEFT_REAP_GRACE_NS + 1), 1,
        "past the grace: refilled");

    struct fault_info fi;
    reap_fi(&fi, WEFT_TEST_VA, true);
    u32 budget0 = client->as->page_budget;
    client->as->page_budget = client->as->page_count;
    enum fault_result at_cap = userland_demand_page(client, &fi);
    client->as->page_budget = budget0;
    TEST_EXPECT_EQ(at_cap, FAULT_UNHANDLED_USER, "at its budget the touch is refused");
    TEST_EXPECT_EQ(userland_demand_page(client, &fi), FAULT_HANDLED,
        "under it the same touch resolves");

    weft_reap_unregister(b);
    TEST_EXPECT_EQ(weft_binding_clunk_unmap(b, client), 0, "the clunk unmaps the zero pages");
    weft_binding_release(b);
    proc_test_unlink(client);
    drop_proc(server);
    drop_proc(client);
}

// A slab shortfall at the refill changes nothing: the buffer stays mapped,
// charged and registered, the unused zero Burrow is freed, and the next sweep
// refills. Unmapping instead would turn the kernel's own transient shortfall
// into the client's fault.
void test_weft_reap_refill_retries_when_short(void) {
    struct Proc *server = make_proc();
    struct Proc *client = make_proc();
    TEST_ASSERT(server != NULL && client != NULL, "proc_alloc failed");
    struct Burrow *v = NULL;
    struct weft_binding *b = NULL;
    reap_fixture_kind(server, client, true, &v, &b);
    TEST_ASSERT(b != NULL, "fixture built");

    proc_test_link(client);
    reap_fake_session_init(true);
    weft_reap_register_for_test(b, fx_reap_fake_client());
    u64 now = 7000ull * 1000 * 1000;
    vma_drain(server);
    reap_fake_session_kill();
    TEST_EXPECT_EQ(weft_reap_sweep_for_test(now), 0, "dead sweep 1: stamps, no reclaim");

    u64 destroyed_before = burrow_total_destroyed();
    vma_refuse_alloc_for_test(true);
    int short_sweep = weft_reap_sweep_for_test(now + WEFT_REAP_GRACE_NS + 1);
    vma_refuse_alloc_for_test(false);
    TEST_EXPECT_EQ(short_sweep, 0, "short of slab: nothing reclaimed");
    struct Vma *ov = vma_lookup(client, WEFT_TEST_VA);
    TEST_ASSERT(ov != NULL && ov->burrow == v, "the buffer is still mapped");
    TEST_EXPECT_EQ(client->as->shared_map_pages, 2u, "and still charged");
    TEST_EXPECT_EQ(b->burrow, v, "the binding still holds the buffer");
    TEST_EXPECT_EQ(burrow_total_destroyed(), destroyed_before + 1,
        "the unused zero Burrow was freed, the buffer was not");

    TEST_EXPECT_EQ(weft_reap_sweep_for_test(now + WEFT_REAP_GRACE_NS + 2), 1,
        "the next sweep refills it");
    struct Vma *nv = vma_lookup(client, WEFT_TEST_VA);
    TEST_ASSERT(nv != NULL && nv->burrow != v &&
                nv->burrow->type == BURROW_TYPE_ANON_LAZY, "refilled");

    weft_reap_unregister(b);
    TEST_EXPECT_EQ(weft_binding_clunk_unmap(b, client), 0, "the clunk unmaps the zero pages");
    weft_binding_release(b);
    proc_test_unlink(client);
    drop_proc(server);
    drop_proc(client);
}

// Refills short of slab, however many, do not keep a sweep from a weave behind
// them: its unmap needs no slab and gives memory back. The registry is newest
// first, so the weave registers first, and eight buffers fill the pass's bound
// on pinned spaces.
#define REAP_SHORT_N 8
void test_weft_reap_short_refills_pass_a_weave(void) {
    struct Proc *server = make_proc();
    TEST_ASSERT(server != NULL, "proc_alloc failed");
    struct Proc *client[REAP_SHORT_N + 2];
    struct Burrow *v[REAP_SHORT_N + 2];
    struct weft_binding *b[REAP_SHORT_N + 2];
    reap_fake_session_init(true);
    for (int i = 0; i < REAP_SHORT_N + 2; i++) {
        client[i] = make_proc();
        TEST_ASSERT(client[i] != NULL, "proc_alloc failed");
        reap_fixture_kind(server, client[i], i > 0, &v[i], &b[i]);   // [0] is the weave
        TEST_ASSERT(b[i] != NULL, "fixture built");
        vma_drain(server);
        if (i == 1) vma_drain(client[1]);   // a buffer its client unmapped, its fid still open
        proc_test_link(client[i]);
        weft_reap_register_for_test(b[i], fx_reap_fake_client());
    }
    u64 now = 8000ull * 1000 * 1000;
    reap_fake_session_kill();
    TEST_EXPECT_EQ(weft_reap_sweep_for_test(now), 0, "dead sweep 1: stamps, no reclaim");

    u64 live = kobj_dma_live_count();
    vma_refuse_alloc_for_test(true);
    int short_sweep = weft_reap_sweep_for_test(now + WEFT_REAP_GRACE_NS + 1);
    vma_refuse_alloc_for_test(false);
    TEST_EXPECT_EQ(short_sweep, 2,
        "short of slab: the weave is reclaimed, and the buffer nothing maps, behind them all");
    TEST_ASSERT(vma_lookup(client[0], WEFT_TEST_VA) == NULL, "the weave is unmapped");
    TEST_EXPECT_EQ(kobj_dma_live_count(), live - 2, "and their memory came back");
    for (int i = 2; i < REAP_SHORT_N + 2; i++) {
        struct Vma *ov = vma_lookup(client[i], WEFT_TEST_VA);
        TEST_ASSERT(ov != NULL && ov->burrow == v[i], "each mapped buffer is still there");
    }

    TEST_EXPECT_EQ(weft_reap_sweep_for_test(now + WEFT_REAP_GRACE_NS + 2), REAP_SHORT_N,
        "with slab again the next sweep refills them all");
    TEST_EXPECT_EQ(kobj_dma_live_count(), live - 2 - REAP_SHORT_N, "every buffer came back too");

    for (int i = 0; i < REAP_SHORT_N + 2; i++) {
        weft_reap_unregister(b[i]);
        TEST_EXPECT_EQ(weft_binding_clunk_unmap(b[i], client[i]), i > 1 ? 0 : -1,
            "the clunk unmaps a buffer's zero pages, and nothing for the two that had no refill");
        weft_binding_release(b[i]);
        proc_test_unlink(client[i]);
        drop_proc(client[i]);
    }
    drop_proc(server);
}

// ---------------------------------------------------------------------------
// weft.sharer_charge_released_at_detach (#131)
//
// The sharer's I-32 charge is settled when the SHARER walks away, not when the
// pages free -- because those are different moments and only the first one is
// reachable from a Proc that can name the payer.
//
// The live shape: netd allocates a flow ring (charged to netd), shares it into
// the guest, and detaches its own mapping at flow close (slot_unref) while the
// guest's mapping and the binding pin live on. The LAST drop is then the
// guest's teardown -- generic vma code, in another Proc, holding that Proc's
// as->lock, with no way to name netd. Under the pre-#131 `freed`-only rule
// nothing settled the charge at all, and netd leaked a ring per closed
// zero-copy flow.
//
// The assertion that discriminates: after the sharer's detach the charge is
// back to baseline WHILE THE REGION IS STILL ALIVE. A rule that waits for
// `freed` cannot produce that state.
// ---------------------------------------------------------------------------
void test_weft_sharer_charge_released_at_detach(void) {
    struct Proc *sharer = make_proc();
    struct Proc *client = make_proc();
    TEST_ASSERT(sharer != NULL && client != NULL, "proc_alloc failed");

    // Distinct pids: proc_alloc stamps 0 (rfork_internal assigns the real one),
    // and the charge record is keyed by pid, so leaving both at 0 would let the
    // client match the sharer's record by coincidence rather than by identity.
    sharer->pid = 90011;
    client->pid = 90012;
    TEST_ASSERT(test_tables_first(sharer), "page tables for what follows");

    u32 base  = __atomic_load_n(&sharer->as->page_count, __ATOMIC_ACQUIRE);
    u32 cbase = __atomic_load_n(&client->as->page_count, __ATOMIC_ACQUIRE);

    s64 va = sys_burrow_attach_for_proc(sharer, PAGE_SIZE);
    TEST_ASSERT(va > 0, "the sharer attaches a ring page");
    u32 pages = (u32)burrow_backing_pages(PAGE_SIZE);
    TEST_ASSERT(pages > 0, "the ring occupies at least one page");
    TEST_EXPECT_EQ((u64)__atomic_load_n(&sharer->as->page_count, __ATOMIC_ACQUIRE),
                   (u64)(base + pages), "the attach charged the sharer");

    spin_lock(&sharer->as->lock);
    struct Vma *sv = vma_lookup(sharer, (u64)va);
    struct Burrow *v = sv ? sv->burrow : NULL;
    spin_unlock(&sharer->as->lock);
    TEST_ASSERT(v != NULL, "the ring's Burrow");

    // The guest maps it (the SYS_WEFT_MAP half). page_count is deliberately NOT
    // charged to the client -- its cross-Proc pin rides the shared_map_pages
    // axis instead -- which is exactly why the client can never settle this.
    TEST_EXPECT_EQ(share_locked(client, v, WEFT_TEST_VA, VMA_PROT_RW), 0,
        "share the ring into the client");
    TEST_EXPECT_EQ((u64)__atomic_load_n(&client->as->page_count, __ATOMIC_ACQUIRE),
                   (u64)cbase, "a share does not charge the client's page_count");
    TEST_EXPECT_EQ(burrow_mapping_count(v), 2, "sharer + client mappings");

    // Flow close: the sharer drops its own mapping. The pages do NOT free here.
    TEST_EXPECT_EQ(sys_burrow_detach_for_proc(sharer, (u64)va, PAGE_SIZE), 0L,
        "the sharer detaches its own ring mapping");
    TEST_EXPECT_EQ(burrow_mapping_count(v), 1, "the client still maps the ring");
    TEST_EXPECT_EQ((u64)burrow_get_size(v), (u64)PAGE_SIZE,
        "the region is still alive -- so `freed` was false here");
    TEST_EXPECT_EQ((u64)__atomic_load_n(&sharer->as->page_count, __ATOMIC_ACQUIRE),
                   (u64)base,
                   "the sharer's charge is released when the SHARER walks away");

    // The client's teardown frees the pages and refunds nobody: it never paid,
    // and the sharer's record was already claimed, so there is no second refund.
    vma_drain(client);
    TEST_EXPECT_EQ((u64)__atomic_load_n(&sharer->as->page_count, __ATOMIC_ACQUIRE),
                   (u64)base, "the client's teardown did not double-refund the sharer");
    TEST_EXPECT_EQ((u64)__atomic_load_n(&client->as->page_count, __ATOMIC_ACQUIRE),
                   (u64)cbase, "the client was never charged, so never refunded");

    drop_proc(client);
    drop_proc(sharer);
}

// V-2: BURROW_TYPE_HOSTMEM -- the mint primitive, the weft claim-kind, and the
// share admission. Constructs a synthetic KObj_PCI (ref=1, one BAR + one shm
// window) as test_pci_handle does, and frees it with kfree -- never
// kobj_pci_unref, which would quiesce a device that does not exist -- by keeping
// its ref >= 1 across the Burrow's own ref/unref.
void test_weft_hostmem_share(void) {
    struct KObj_PCI *k = kmalloc(sizeof(*k), KP_ZERO);
    TEST_ASSERT(k != NULL, "kmalloc KObj_PCI");
    k->magic = KOBJ_PCI_MAGIC;
    k->ref   = 1;                          // a claimed KObj_PCI starts at 1
    k->bars[0].present = true;
    k->bars[0].pa      = 0x80000000ull;    // page-aligned synthetic BAR PA
    k->bars[0].size    = 0x10000;
    k->shm[0].present  = true;
    k->shm[0].shmid    = 1;
    k->shm[0].bar      = 0;
    k->shm[0].offset   = 0x1000;           // window at +4 KiB in the BAR
    k->shm[0].length   = 0x4000;           // 16 KiB window

    u64 pa = k->bars[0].pa + k->shm[0].offset;   // 0x80001000, page-aligned
    struct Burrow *v = burrow_create_hostmem(k, pa, 2u * PAGE_SIZE, MAIR_IDX_NORMAL_NC);
    TEST_ASSERT(v != NULL, "burrow_create_hostmem");
    TEST_EXPECT_EQ((u64)burrow_get_size(v), (u64)(2u * PAGE_SIZE), "size");
    TEST_EXPECT_EQ((u64)k->ref, 2u, "the Burrow took its own kobj_pci ref");
    TEST_EXPECT_EQ((u64)k->hostmem_burrows, 1u,
        "F1: the live hostmem mapping is counted (drives DMA-only quiesce on death)");

    // Weft claim-kind: HOSTMEM is a map-only kind, whole-region (entries == 0).
    TEST_EXPECT_EQ(weft_claimed_kind(v, 0), (int)WEFT_BIND_HOSTMEM,
        "hostmem + entries==0 -> the hostmem kind");
    TEST_EXPECT_EQ(weft_claimed_kind(v, 8), -1,
        "hostmem + a declared ring geometry -> mismatch, fail closed");
    TEST_ASSERT(weft_kind_maponly(WEFT_BIND_HOSTMEM), "hostmem is map-only");

    // Share admission: burrow_share_into ADMITS hostmem into a second Proc.
    struct Proc *client = make_proc();
    TEST_ASSERT(client != NULL, "proc_alloc client");
    TEST_EXPECT_EQ(share_locked(client, v, WEFT_TEST_VA, VMA_PROT_RW), 0,
        "burrow_share_into admits BURROW_TYPE_HOSTMEM");

    // V-3b-1c-2b F1 regression: the map-only binding alloc records the ACTUAL
    // kind. This is the leg the V-2 test was missing -- weft_binding_alloc_maponly
    // had no HOSTMEM arm, so a REGISTERED + CLAIMED hostmem share fell through to
    // NULL (the client's t_weft_map unwound to -1): a live-looking half-widen the
    // create/kind/share asserts above could not see. It must now return a
    // WEFT_BIND_HOSTMEM binding, and the Tweftio kind gate + the RING allocator
    // both refuse it, exactly like the weave/gpu_bo siblings. Fails on pre-fix
    // code (b == NULL).
    //
    // weft_binding_alloc_maponly is ref-NEUTRAL (it inherits the registration
    // pin the claim holds in the real map path); weft_binding_release
    // DROPS that pin. Take an explicit handle ref to stand in for the claim's
    // pin, so the release balances it and leaves the construction handle for the
    // burrow_unref below -- the gpu_bo sibling gets this pin from
    // sys_weft_share_for_proc.
    burrow_ref(v);
    struct weft_binding *hb =
        weft_binding_alloc_maponly(v, WEFT_TEST_VA, 2u * PAGE_SIZE, client->pid);
    TEST_ASSERT(hb != NULL, "F1: map-only binding alloc over a hostmem burrow");
    TEST_EXPECT_EQ((int)hb->kind, (int)WEFT_BIND_HOSTMEM,
        "F1: the binding kind names the hostmem subtype");
    u32 hoff = 0;
    TEST_EXPECT_EQ(weft_binding_validate_rw(hb, WEFT_TEST_VA + 64, 128, &hoff), -1,
        "a hostmem binding never validates a Tweftio drive (the kind gate)");
    TEST_ASSERT(weft_binding_alloc(v, WEFT_TEST_VA, 2u * PAGE_SIZE, 8, client->pid) == NULL,
        "the RING allocator refuses a hostmem Burrow");
    weft_binding_release(hb);   // drops the pin taken by burrow_ref above

    vma_drain(client);                     // release the client mapping (m -> 0)
    drop_proc(client);
    burrow_unref(v);                       // {h:1,m:0} -> free; kobj_pci 2 -> 1
    TEST_EXPECT_EQ((u64)k->ref, 1u, "the Burrow's kobj_pci ref was released at free");
    TEST_EXPECT_EQ((u64)k->hostmem_burrows, 0u,
        "F1: the count drops at free -- the last unref would then clear MEM_SPACE");
    kfree(k);                              // ref stays 1: never kobj_pci_free_internal

    // Reject paths (each returns NULL, taking no kobj_pci ref).
    struct KObj_PCI *k2 = kmalloc(sizeof(*k2), KP_ZERO);
    TEST_ASSERT(k2 != NULL, "kmalloc k2");
    k2->magic = KOBJ_PCI_MAGIC;
    k2->ref   = 1;
    TEST_ASSERT(burrow_create_hostmem(k2, 0x80001000ull, 2u * PAGE_SIZE, MAIR_IDX_DEVICE) == NULL,
        "reject Device MAIR (host memory is Normal WB/NC)");
    TEST_ASSERT(burrow_create_hostmem(k2, 0x80001000ull, 0, MAIR_IDX_NORMAL_WB) == NULL,
        "reject zero length");
    TEST_ASSERT(burrow_create_hostmem(k2, 0x80001800ull, 2u * PAGE_SIZE, MAIR_IDX_NORMAL_WB) == NULL,
        "reject non-page-aligned base PA");
    TEST_EXPECT_EQ((u64)k2->ref, 1u, "rejected creates took no kobj_pci ref");
    kfree(k2);
}

// V-3b-1c-2b F2: SYS_HOSTMEM_REFCOUNT's testable core -- resolve a hostmem VA to
// its Burrow's TOTAL #847 ref count (handle_count + mapping_count), the value
// tapestryd's reap-vs-park decision reads. The load-bearing leg is the audit-F1
// window: a client that has CLAIMED the weft share holds the TRANSFERRED
// registration pin (a handle ref) BEFORE burrow_share_into bumps mapping_count,
// so a reclaim keyed on mapping_count ALONE would free the offset under a client
// irrevocably about to map. The pin makes the SUM >= 2, so the reap parks. Proc A
// holds the tapestryd-shape burrow {handle:0, mapping:1}. Exercises: clean==1 (reap-safe),
// pin-not-mapped==2 (PARK -- the F1 window), pin+map==3, back to 1 after both
// drop, and every reject path (-T_E_INVAL).
void test_weft_hostmem_refcount(void) {
    struct KObj_PCI *k = kmalloc(sizeof(*k), KP_ZERO);
    TEST_ASSERT(k != NULL, "kmalloc KObj_PCI");
    k->magic = KOBJ_PCI_MAGIC;
    k->ref   = 1;
    k->bars[0].present = true;
    k->bars[0].pa      = 0x80000000ull;
    k->bars[0].size    = 0x10000;
    k->shm[0].present  = true;
    k->shm[0].shmid    = 1;
    k->shm[0].bar      = 0;
    k->shm[0].offset   = 0x1000;
    k->shm[0].length   = 0x4000;
    u64 pa = k->bars[0].pa + k->shm[0].offset;
    struct Burrow *v = burrow_create_hostmem(k, pa, 2u * PAGE_SIZE, MAIR_IDX_NORMAL_NC);
    TEST_ASSERT(v != NULL, "burrow_create_hostmem");

    // A is tapestryd's stand-in: map the ring, then DROP the construction handle
    // (the SYS_BURROW_FROM_HOSTMEM shape) so A holds exactly {handle:0, mapping:1}
    // like a real host3d ring -- total ref count 1.
    struct Proc *a = make_proc();
    TEST_ASSERT(a != NULL, "make_proc A");
    TEST_EXPECT_EQ(share_locked(a, v, WEFT_TEST_VA, VMA_PROT_RW), 0, "share hostmem into A");
    burrow_unref(v);                                  // drop construction -> {h:0, m:1}
    TEST_EXPECT_EQ((int)burrow_handle_count(v), 0, "no construction handle (the ring shape)");
    TEST_EXPECT_EQ(hostmem_refcount_query(a, WEFT_TEST_VA, PAGE_SIZE), 1,
        "clean ring: total ref count 1 -- REAP-SAFE");
    TEST_EXPECT_EQ(hostmem_refcount_query(a, WEFT_TEST_VA, 2u * PAGE_SIZE), 1,
        "whole-region len resolves the same VMA");

    // The audit-F1 window: a client has CLAIMED (holds the transferred pin) but
    // not yet mapped. mapping_count is STILL 1, but the pin makes the total 2 --
    // the reap MUST park, not reclaim. burrow_ref stands in for the claim's
    // pin transfer.
    burrow_ref(v);                                    // the transferred claim pin -> {h:1, m:1}
    TEST_EXPECT_EQ((int)burrow_mapping_count(v), 1, "mapping_count alone is still 1 -- the trap");
    TEST_EXPECT_EQ(hostmem_refcount_query(a, WEFT_TEST_VA, PAGE_SIZE), 2,
        "F1: claimed-not-yet-mapped -> total 2 -> PARK (mapping_count alone would miss it)");

    // The client then maps (burrow_share_into into B): total 3.
    struct Proc *b = make_proc();
    TEST_ASSERT(b != NULL, "make_proc B");
    TEST_EXPECT_EQ(share_locked(b, v, WEFT_TEST_VA, VMA_PROT_RW), 0, "client B maps the ring");
    TEST_EXPECT_EQ(hostmem_refcount_query(a, WEFT_TEST_VA, PAGE_SIZE), 3,
        "claimed + mapped -> total 3 -> PARK");

    // The client releases its pin (weft_binding_release): still mapped, total 2.
    burrow_unref(v);                                  // release the pin -> {h:0, m:2}
    TEST_EXPECT_EQ(hostmem_refcount_query(a, WEFT_TEST_VA, PAGE_SIZE), 2,
        "pin released but B still maps -> total 2 -> PARK");

    // Reject paths: -T_E_INVAL, never a plausible count.
    TEST_EXPECT_EQ(hostmem_refcount_query(a, WEFT_TEST_VA + 0x10000000ull, PAGE_SIZE),
        (s64)(-T_E_INVAL), "an unmapped VA is refused");
    TEST_EXPECT_EQ(hostmem_refcount_query(a, WEFT_TEST_VA, 4u * PAGE_SIZE),
        (s64)(-T_E_INVAL), "a len past the VMA is refused, not clamped");
    TEST_EXPECT_EQ(hostmem_refcount_query(a, WEFT_TEST_VA, 0),
        (s64)(-T_E_INVAL), "zero len is refused");

    // A non-hostmem VMA (an anon burrow) is refused -- no general introspection.
    struct Burrow *anon = burrow_create_anon(PAGE_SIZE, false);
    TEST_ASSERT(anon != NULL, "burrow_create_anon");
    u64 anon_va = WEFT_TEST_VA + 0x1000000ull;
    TEST_EXPECT_EQ(share_locked(a, anon, anon_va, VMA_PROT_RW), 0, "map anon into A");
    TEST_EXPECT_EQ(hostmem_refcount_query(a, anon_va, PAGE_SIZE), (s64)(-T_E_INVAL),
        "a non-hostmem burrow is refused (the count is hostmem-only)");

    vma_drain(a);              // drops A's hostmem map (m 2->1) + A's anon map (1->0)
    vma_drain(b);              // drops B's hostmem map (m 1->0) -> v frees {h:0,m:0}
    drop_proc(a);
    drop_proc(b);
    burrow_unref(anon);        // {h:1, m:0} -> free
    TEST_EXPECT_EQ((u64)k->ref, 1u, "the hostmem Burrow's kobj_pci ref was released");
    kfree(k);
}

// V-2 (audit F2): the pure subrange resolver behind SYS_BURROW_FROM_HOSTMEM --
// the security-load-bearing shm-scan + OOB rejects + base_pa arithmetic, tested
// without the syscall's Proc/handle setup.
void test_weft_hostmem_resolve(void) {
    struct KObj_PCI *k = kmalloc(sizeof(*k), KP_ZERO);
    TEST_ASSERT(k != NULL, "kmalloc KObj_PCI");
    k->magic = KOBJ_PCI_MAGIC;
    k->ref   = 1;
    k->bars[0].present = true;
    k->bars[0].pa      = 0x80000000ull;
    k->bars[0].size    = 0x10000;
    k->shm[0].present  = true;
    k->shm[0].shmid    = 1;
    k->shm[0].bar      = 0;
    k->shm[0].offset   = 0x1000;
    k->shm[0].length   = 0x4000;   // window [bar.pa+0x1000, +0x5000)

    u64 pa = 0;
    // In-bounds: base_pa = bar.pa + window offset + caller offset.
    TEST_EXPECT_EQ(hostmem_resolve_subrange(k, 1, 0x1000, PAGE_SIZE, &pa), 0,
        "in-bounds subrange resolves");
    TEST_EXPECT_EQ(pa, 0x80000000ull + 0x1000 + 0x1000,
        "base_pa = bar.pa + window offset + caller offset");
    TEST_EXPECT_EQ(hostmem_resolve_subrange(k, 1, 0, 0x4000, &pa), 0, "whole window");
    TEST_EXPECT_EQ(pa, 0x80001000ull, "base_pa at the window base");
    // Rejects (the I-45 bounds + the ABI guards).
    TEST_EXPECT_EQ(hostmem_resolve_subrange(k, 2, 0, PAGE_SIZE, &pa), -1, "wrong shmid misses");
    TEST_EXPECT_EQ(hostmem_resolve_subrange(k, 1, 0x4000, PAGE_SIZE, &pa), -1,
        "offset == window length (no room) rejects");
    TEST_EXPECT_EQ(hostmem_resolve_subrange(k, 1, 0x3000, 0x2000, &pa), -1,
        "offset+length past the window rejects (no wrap)");
    TEST_EXPECT_EQ(hostmem_resolve_subrange(k, 1, 0x800, PAGE_SIZE, &pa), -1,
        "non-page-aligned offset rejects");
    TEST_EXPECT_EQ(hostmem_resolve_subrange(k, 1, 0, 0x800, &pa), -1,
        "non-page-aligned length rejects");
    TEST_EXPECT_EQ(hostmem_resolve_subrange(k, 1, 0, 0, &pa), -1, "zero length rejects");
    TEST_EXPECT_EQ(hostmem_resolve_subrange(k, 0x100, 0, PAGE_SIZE, &pa), -1,
        "shmid > 0xff rejects (the u8 truncation guard)");
    // A valid SHM descriptor is not authority over kernel routing pages.
    k->msix.cap_offset = 0x40;
    k->msix.entries = 1;
    k->msix.table_bar = 0;
    k->msix.table_offset = 0x2800;
    k->msix.pba_bar = 0;
    k->msix.pba_offset = 0x3800;
    TEST_EXPECT_EQ(hostmem_resolve_subrange(k, 1, 0x1000, PAGE_SIZE, &pa), -1,
        "hostmem alias cannot expose table page");
    TEST_EXPECT_EQ(hostmem_resolve_subrange(k, 1, 0x2000, PAGE_SIZE, &pa), -1,
        "hostmem alias cannot expose PBA page");
    TEST_EXPECT_EQ(hostmem_resolve_subrange(k, 1, 0, PAGE_SIZE, &pa), 0,
        "unprotected hostmem prefix remains available");
    kfree(k);
}
