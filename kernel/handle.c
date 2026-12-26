// Kernel handle table impl (P2-Fc).
//
// Per ARCHITECTURE.md §18 + specs/handles.tla. Implements the spec's
// HandleAlloc / HandleClose / HandleDup actions on a per-Proc HandleTable that
// grows a page of numbers at a time (operator vote M116; handle.h).
//
// State invariants (from specs/handles.tla, TLC-checked):
//   RightsCeiling     — handle.rights subset of origin_rights[handle.kobj].
//                       Enforced by handle_dup's subset check before insert.
//   HwHandlesAtOrigin — hw-typed handles non-transferable. A fork copies and a
//                       spawn gives only what handle_slot_may_alias admits, and
//                       only files are offered; pinned by the
//                       _Static_assert on KOBJ_KIND_COUNT.
//   CrossesOnlyByRule — a handle enters another Proc's table only at that Proc's
//                       birth (handle_table_copy_into, handle_table_endow) or by
//                       its own claim (mycelium_claim, through
//                       handle_install_group_locked). No system call names the
//                       table of another Proc.
//   OffersOptIn       — only files whose Dev says so wait in an offer
//                       (Dev.offer_kind).
//
// The table grows a block at a time (struct HandleBlock).
//
// #844 (handle-lifetime pass): the per-Proc handle-table lock for SMP safety
// is now LANDED -- struct HandleTable::lock serializes alloc / close / get /
// dup. handle_get takes a snapshot + bumps the obj refcount UNDER the lock and
// returns it by value; handle_put drops that borrowed ref OUTSIDE the lock.
// This closes the multi-thread-Proc TOCTOU where a sibling handle_close freed
// a slot's obj / zeroed the slot under a concurrent handle_get's live pointer
// (esp. across blocking dev I/O / accept / 9P handshake). Per-kind refcount
// integration (burrow / spoor / srvconn / mmio / irq / dma) is wired via
// handle_acquire_obj / handle_release_obj; all are SMP-safe (burrow gained a
// per-Burrow lock in #847, the rest are atomic ACQ_REL).

#include <thylacine/cons.h>
#include <thylacine/dev.h>
#include <thylacine/devsrv.h>
#include <thylacine/dma_handle.h>
#include <thylacine/extinction.h>
#include <thylacine/errno.h>
#include <thylacine/handle.h>
#include <thylacine/irqfwd.h>
#include <thylacine/loom.h>
#include <thylacine/memaccount.h>
#include <thylacine/mmio_handle.h>
#include <thylacine/mycelium.h>
#include <thylacine/page.h>
#include <thylacine/pci_handle.h>
#include <thylacine/proc.h>
#include <thylacine/sched.h>      // sched_yield_hint
#include <thylacine/spoor.h>
#include <thylacine/srvconn.h>
#include <thylacine/syscall.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>
#include <thylacine/burrow.h>
#include <thylacine/visibility.h>

#include "../mm/phys.h"
#include "../mm/slub.h"

static u64                g_handle_allocated;
static u64                g_handle_freed;

// Every table acquire refuses a leaf hold (spinlock.h): the vivarium socket
// table's lock nests INSIDE this one (the fork snapshot, the close hook's
// drop), so taking this one under it would close an ABBA cycle.
static inline void table_lock(struct HandleTable *t) {
    spin_leaf_refuse("handle table lock taken under a leaf lock");
    spin_lock(&t->lock);
}

// =============================================================================
// Type classifiers — implement the spec's TxKObjs / HwKObjs partition.
// =============================================================================

VISIBLE_IF_KERNEL_TESTS
bool kobj_kind_is_transferable(enum kobj_kind k) {
    if (k <= KOBJ_INVALID || k >= KOBJ_KIND_COUNT) return false;
    return ((1u << (unsigned)k) & KOBJ_KIND_TRANSFERABLE_MASK) != 0;
}

#ifdef KERNEL_TESTS
bool kobj_kind_is_hw(enum kobj_kind k) {
    if (k <= KOBJ_INVALID || k >= KOBJ_KIND_COUNT) return false;
    return ((1u << (unsigned)k) & KOBJ_KIND_HW_MASK) != 0;
}

bool kobj_kind_is_srv(enum kobj_kind k) {
    if (k <= KOBJ_INVALID || k >= KOBJ_KIND_COUNT) return false;
    return ((1u << (unsigned)k) & KOBJ_KIND_SRV_MASK) != 0;
}
#endif // KERNEL_TESTS

// =============================================================================
// Blocks: what a table is made of, and how it grows.
//
// No page is allocated under the table lock. A call that needs a block that does
// not exist drops the lock, makes the block, and looks at the whole table again:
// in between a peer thread may have closed its source, made the same block, or
// taken every number the new one gave.
// =============================================================================

// A table's header, directory and first six blocks are eight pages, what every
// table took when its size was fixed: kernel memory, like the rest of what a Proc
// costs. A block from this one up is charged to the Proc's account and the user
// pool, so the reserve's share for a Proc has not grown with the table.
#define HANDLE_BLOCK_CHARGED 6

#ifdef KERNEL_TESTS
static struct Proc *g_grow_hook_proc;
static void       (*g_grow_hook_fn)(void *);
static void        *g_grow_hook_arg;
static struct Proc *g_grow_refuse_proc;

void handle_grow_hook_for_test(struct Proc *p, void (*fn)(void *), void *arg) {
    g_grow_hook_fn  = fn;
    g_grow_hook_arg = arg;
    __atomic_store_n(&g_grow_hook_proc, p, __ATOMIC_RELEASE);
}

void handle_grow_refuse_for_test(struct Proc *p) {
    __atomic_store_n(&g_grow_refuse_proc, p, __ATOMIC_RELEASE);
}

bool handle_grow_disarm_for_test(void) {
    struct Proc *hook   = __atomic_exchange_n(&g_grow_hook_proc, NULL, __ATOMIC_ACQ_REL);
    struct Proc *refuse = __atomic_exchange_n(&g_grow_refuse_proc, NULL, __ATOMIC_ACQ_REL);
    return hook || refuse;
}

static bool taken_for_test(struct Proc **armed, struct Proc *p) {
    return __atomic_compare_exchange_n(armed, &p, NULL, false,
                                       __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
}
#endif // KERNEL_TESTS

struct HandleTable *handle_table_alloc(void) {
    // Reachable from rfork, so a full machine answers NULL and never extincts;
    // the caller unwinds. KP_ZERO makes every slot free.
    struct HandleTable *t = kmalloc(sizeof(struct HandleTable), KP_ZERO);
    if (!t) return NULL;
    t->first = kpage_alloc(KP_ZERO);
    if (!t->first) {
        kfree(t);
        return NULL;
    }
    t->nblocks = 1;
    t->ref     = 1;
    return t;
}

// The block that holds numbers [b * HANDLE_BLOCK_SLOTS, ...), or NULL.
static struct HandleBlock *block_at(const struct HandleTable *t, u32 b) {
    if (b == 0) return t->first;
    return t->dir && b < HANDLE_DIR_ENTRIES ? t->dir[b] : NULL;
}

// Number h's slot, or NULL when no block holds h: such a number is free. Under
// the table lock, as everything below that takes a table.
static struct Handle *slot_at(const struct HandleTable *t, hidx_t h) {
    struct HandleBlock *k = h < 0 ? NULL : block_at(t, (u32)h / HANDLE_BLOCK_SLOTS);
    return k ? &k->slots[(u32)h % HANDLE_BLOCK_SLOTS] : NULL;
}

// The same, only while h names an object.
static struct Handle *live_at(const struct HandleTable *t, hidx_t h) {
    struct Handle *s = slot_at(t, h);
    return s && s->magic == HANDLE_MAGIC ? s : NULL;
}

void handle_table_get(struct HandleTable *t) {
    if (__atomic_fetch_add(&t->ref, 1, __ATOMIC_RELAXED) <= 0)
        extinction("handle_table_get of a table that is gone");
}

void handle_table_put(struct HandleTable *t) {
    int pre = __atomic_fetch_sub(&t->ref, 1, __ATOMIC_ACQ_REL);
    if (pre <= 0) extinction("handle table: refcount underflow");
    if (pre > 1) return;
    if (t->offering) extinction("handle_table_put: an offer has lost its maker");
    if (t->first)    extinction("handle_table_put: the table's Proc is not done with it");
    kfree(t);
}

void handle_table_lock(struct HandleTable *t) {
    table_lock(t);
}

void handle_table_unlock(struct HandleTable *t) {
    spin_unlock(&t->lock);
}

const struct Handle *handle_slot_locked(const struct HandleTable *t, hidx_t h) {
    return live_at(t, h);
}

// h's two bits, close-on-exec and nowait. h is a number of a block that exists.
static bool slot_bit(const u64 *map, hidx_t h) {
    u32 i = (u32)h % HANDLE_BLOCK_SLOTS;
    return (map[i / 64] >> (i % 64)) & 1u;
}

static void slot_bit_set(u64 *map, hidx_t h, bool on) {
    u32 i   = (u32)h % HANDLE_BLOCK_SLOTS;
    u64 bit = 1ull << (i % 64);
    if (on) map[i / 64] |=  bit;
    else    map[i / 64] &= ~bit;
}

static bool cloexec_get_locked(const struct HandleTable *t, hidx_t h) {
    return slot_bit(block_at(t, (u32)h / HANDLE_BLOCK_SLOTS)->cloexec, h);
}

static void cloexec_set_locked(struct HandleTable *t, hidx_t h, bool on) {
    slot_bit_set(block_at(t, (u32)h / HANDLE_BLOCK_SLOTS)->cloexec, h, on);
}

static bool nowait_get_locked(const struct HandleTable *t, hidx_t h) {
    return slot_bit(block_at(t, (u32)h / HANDLE_BLOCK_SLOTS)->nowait, h);
}

static void nowait_set_locked(struct HandleTable *t, hidx_t h, bool on) {
    slot_bit_set(block_at(t, (u32)h / HANDLE_BLOCK_SLOTS)->nowait, h, on);
}

// A live or reserved number becomes free. Its flags go with the descriptor, so
// the next one at this number does not start with them.
static void slot_clear_locked(struct HandleTable *t, hidx_t h) {
    struct Handle *s = slot_at(t, h);
    s->magic  = 0;
    s->kind   = KOBJ_INVALID;
    s->rights = RIGHT_NONE;
    s->obj    = NULL;
    cloexec_set_locked(t, h, false);
    nowait_set_locked(t, h, false);
    block_at(t, (u32)h / HANDLE_BLOCK_SLOTS)->taken--;
}

// The same for a number whose descriptor ends with it: all but a move's.
static void slot_vacate_locked(struct HandleTable *t, hidx_t h) {
    if (live_at(t, h)) __atomic_fetch_add(&g_handle_freed, 1, __ATOMIC_RELAXED);
    slot_clear_locked(t, h);
}

struct Handle *handle_next_live(struct HandleTable *t, hidx_t *h) {
    u32 n = (u32)*h;
    for (; n / HANDLE_BLOCK_SLOTS < t->nblocks;
         n = (n / HANDLE_BLOCK_SLOTS + 1) * HANDLE_BLOCK_SLOTS) {
        struct HandleBlock *k = block_at(t, n / HANDLE_BLOCK_SLOTS);
        if (!k || k->taken == 0) continue;
        for (u32 i = n % HANDLE_BLOCK_SLOTS; i < HANDLE_BLOCK_SLOTS; i++) {
            if (k->slots[i].magic != HANDLE_MAGIC) continue;
            *h = (hidx_t)(n - n % HANDLE_BLOCK_SLOTS + i);
            return &k->slots[i];
        }
    }
    return NULL;
}

static u32 handle_limit(const struct Proc *p, const struct HandleTable *t) {
#ifdef KERNEL_TESTS
    if (t->test_limit) return t->test_limit;
#else
    (void)t;
#endif
    if (p->phenotype == PHENO_LINUX) return PROC_HANDLE_LIMIT_LINUX;
    return proc_resource_exempt(p) ? PROC_HANDLE_LIMIT_EXEMPT : PROC_HANDLE_LIMIT;
}

// The lowest free number in [from, limit); -T_E_MFILE when there is none; or
// -T_E_AGAIN when its block does not exist, with that block in *need.
static int free_number_locked(const struct HandleTable *t, u32 limit, hidx_t from,
                              u32 *need) {
    for (u32 n = (u32)from; n < limit;
         n = (n / HANDLE_BLOCK_SLOTS + 1) * HANDLE_BLOCK_SLOTS) {
        const struct HandleBlock *k = block_at(t, n / HANDLE_BLOCK_SLOTS);
        if (!k) {
            *need = n / HANDLE_BLOCK_SLOTS;
            return -T_E_AGAIN;
        }
        if (k->taken == HANDLE_BLOCK_SLOTS) continue;
        u32 base = n - n % HANDLE_BLOCK_SLOTS;
        for (u32 i = n - base; i < HANDLE_BLOCK_SLOTS && base + i < limit; i++)
            if (k->slots[i].magic == 0) return (int)(base + i);
    }
    return -T_E_MFILE;
}

// Every call that may take a new number asks this first, whether or not its table
// has room, so a caller that holds a spinlock is found on its first run and not
// on the day the table is full.
static void refuse_under_lock(void) {
    struct Thread *self = current_thread();
    if (self && self->preempt_count != 0u)
        extinction("a handle table may grow: called with a spinlock held");
}

static struct HandleBlock *block_alloc(struct Proc *p, u32 b) {
#ifdef KERNEL_TESTS
    if (taken_for_test(&g_grow_refuse_proc, p)) return NULL;
#endif
    if (b < HANDLE_BLOCK_CHARGED) return kpage_alloc(KP_ZERO);
    struct page *pg = alloc_user_pages_for(p->account, 0, KP_ZERO,
                                           proc_resource_exempt(p));
    return pg ? pa_to_kva(page_to_pa(pg)) : NULL;
}

// Make block b of p's table t, unless a peer has by then. 0 or -T_E_NOMEM. The
// caller holds no lock, and looks at the table again.
static int table_grow(struct Proc *p, struct HandleTable *t, u32 b) {
    if (b == 0 || b >= HANDLE_DIR_ENTRIES)
        extinction("handle table grown outside its directory");
    struct HandleBlock *k = block_alloc(p, b);
    if (!k) return -T_E_NOMEM;
    // Set once and never cleared, so a directory seen here is there below.
    struct HandleBlock **dir = NULL;
    if (!__atomic_load_n(&t->dir, __ATOMIC_ACQUIRE)) {
        dir = kpage_alloc(KP_ZERO);
        if (!dir) {
            kpage_free(k);
            return -T_E_NOMEM;
        }
    }
#ifdef KERNEL_TESTS
    if (taken_for_test(&g_grow_hook_proc, p)) g_grow_hook_fn(g_grow_hook_arg);
#endif
    table_lock(t);
    if (!t->dir) {
        __atomic_store_n(&t->dir, dir, __ATOMIC_RELEASE);
        dir = NULL;
    }
    if (!t->dir[b]) {
        t->dir[b] = k;
        k = NULL;
        if (b >= t->nblocks) t->nblocks = b + 1;
    }
    spin_unlock(&t->lock);
    kpage_free(k);
    kpage_free(dir);
    return 0;
}

// Per-kind release of the underlying kernel object reference. Called
// from handle_close (caller passes a Proc) and handle_table_free
// (orphan path; no Proc available — table outlives it).
//
// At v1.0 P2-Fd: KOBJ_BURROW has refcount integration via burrow_unref;
// other kinds are no-op. As subsystems land:
//   KOBJ_SPOOR     — Phase 4 (spoor_unref via 9P client).
//   KOBJ_MMIO     — landed P4-Ib (kobj_mmio_unref releases PA claim).
//   KOBJ_IRQ      — landed P4-Ib (kobj_irq_unref disables GIC INTID).
//   KOBJ_DMA      — landed P4-Ic5b1b (kobj_dma_unref releases page chunk).
//   KOBJ_PROCESS  — Phase 5+ (proc_unref when struct Proc gets refs).
//   KOBJ_THREAD   — Phase 5+.
//   KOBJ_INTERRUPT — Phase 5+.
//
// R5-F F54 close: explicit `default:` extincts on out-of-enum kind to
// catch memory corruption (the static_assert defends at compile time;
// the default arm defends at runtime).
//
// Returns what a Spoor's last close reported (spoor_clunk_rc); 0 for every
// other kind.
static int handle_release_obj(enum kobj_kind kind, void *obj) {
    if (!obj) return 0;
    switch (kind) {
    case KOBJ_BURROW:
        burrow_unref((struct Burrow *)obj);
        break;
    case KOBJ_MMIO:
        // P4-Ib: KObj_MMIO release drops the refcount; the last unref
        // releases the PA-range claim back to g_mmio_claims so a
        // subsequent kobj_mmio_create can reuse the range.
        kobj_mmio_unref((struct KObj_MMIO *)obj);
        break;
    case KOBJ_IRQ:
        // P4-Ib: KObj_IRQ release drops the refcount; the last unref
        // disables the IRQ + unregisters the GIC handler. Existing
        // refcount machinery from P4-G (kernel/irqfwd.c).
        kobj_irq_unref((struct KObj_IRQ *)obj);
        break;
    case KOBJ_DMA:
        // P4-Ic5b1b: KObj_DMA release drops the refcount; the last
        // unref calls free_pages on the underlying buddy chunk. The
        // Burrow's separate reference (if any) is dropped independently
        // via burrow_free_internal's DMA case; either side dropping
        // last triggers the free.
        kobj_dma_unref((struct KObj_DMA *)obj);
        break;
    case KOBJ_SPOOR:
        // P5-fd-pipe: KOBJ_SPOOR release drops the Spoor's per-handle
        // reference. spoor_clunk runs the Dev's close hook (which sets
        // pipe EOF + wakes the other side per P5-pipe-blocking) and
        // then unrefs the Spoor; ref hits 0 → underlying Spoor freed.
        // Closing one end of a pipe through the handle table now
        // exercises the full lifecycle end-to-end.
        return spoor_clunk_rc((struct Spoor *)obj);
    case KOBJ_SRV: {
        // A KObj_Srv handle's obj is discriminated by the magic word at
        // offset 0. Post-stalk-3c a KObj_Srv handle is ONLY a service
        // listener:
        //   SRV_SERVICE_MAGIC — a service registry entry from create=post
        //     (devsrv_post_listener). Every handle/snapshot pins the containing
        //     registry. Dropping that ref does not unpost a service or clear
        //     its name; entries live until their registry's final unref.
        //   SRV_CONN_MAGIC — a SrvConn. Before stalk-3c a client connection
        //     was a KObj_Srv handle (the retired SYS_SRV_CONNECT); now the
        //     connection ENDPOINTS are KOBJ_SPOOR conn Spoors (released via
        //     spoor_clunk -> devsrv_close), so this arm no longer fires for a
        //     KObj_Srv handle. It is RETAINED as a UAF/corruption guard +
        //     belt-and-suspenders close (CORVUS-DESIGN.md §6.2): tear the
        //     connection down — EOF both rings so the peer wakes — then
        //     release the reference; teardown is idempotent.
        //
        //     kernel_attached exception (16c): when srvconn_is_kernel_attached
        //     is true (SYS_ATTACH_9P_SRV wrapped the conn in a kernel 9P
        //     client) teardown would break the FS attach — the c2s/s2c rings
        //     are still in use. Skip teardown; only unref. The connection
        //     tears down when the LAST KOBJ_SPOOR handle referencing the
        //     attach session closes (the adapter's transport.close at
        //     p9_attached_destroy runs srvconn_teardown + srvconn_unref).
        u64 m = *(const u64 *)obj;
        if (m == SRV_CONN_MAGIC) {
            struct SrvConn *cn = (struct SrvConn *)obj;
            if (!srvconn_is_kernel_attached(cn)) {
                srvconn_teardown(cn);
            }
            srvconn_unref(cn);
        } else if (m == SRV_SERVICE_MAGIC) {
            srv_registry_unref(((struct SrvService *)obj)->reg);
        } else {
            extinction("handle_release_obj(KOBJ_SRV): obj has neither "
                       "service nor connection magic (corruption / UAF)");
        }
        break;
    }
    case KOBJ_INVALID:
    case KOBJ_PROCESS:
    case KOBJ_THREAD:
    case KOBJ_INTERRUPT:
    case KOBJ_KIND_COUNT:
        // No refcount integration yet for these. KOBJ_PROCESS /
        // KOBJ_THREAD wait for struct Proc / Thread to gain refs
        // (Phase 5+); KOBJ_INTERRUPT lands with the Phase 5+
        // interrupt-eventfd surface.
        break;
    case KOBJ_LOOM:
        // Loom-2a: the last handle drop tears down the ring. loom_unref's last
        // ref clunks every registered Spoor + burrow_unref's the ring Burrow
        // (releasing the kernel's handle_count; a lingering user mapping's
        // mapping_count independently keeps the pages until its VMA tears down).
        loom_unref((struct Loom *)obj);
        break;
    case KOBJ_PCI:
        // pci-1b: the last handle drop releases the claimed PCI function --
        // kobj_pci_unref's last ref quiesces the device + drops each assigned
        // BAR's KObj_MMIO ref (a live user mapping's burrow ref independently
        // keeps that BAR's pages alive until its VMA tears down -- #847 dual
        // lifetime) + frees the (bus,dev,fn) exclusivity slot.
        kobj_pci_unref((struct KObj_PCI *)obj);
        break;
    case KOBJ_ACCOUNT:
        // MM-1c: the control handle holds one reference. Its last close changes no limit
        // and frees nothing a Proc or a block still holds (section 4's orphan rule).
        account_unref((struct MemoryAccount *)obj);
        break;
    case KOBJ_ACCOUNT_WATCH:
        account_watch_unref((struct account_watch *)obj);
        break;
    default:
        extinction("handle_release_obj: out-of-enum kobj_kind (memory corruption?)");
    }
    return 0;
}

// Per-kind acquire of the underlying kernel object reference. Called
// from handle_dup (the dup'd handle is a NEW reference; must be ref'd
// to balance the future close).
//
// R5-F F54 close: explicit `default:` extincts on out-of-enum kind.
static void handle_acquire_obj(enum kobj_kind kind, void *obj) {
    if (!obj) return;
    switch (kind) {
    case KOBJ_BURROW:
        burrow_ref((struct Burrow *)obj);
        break;
    case KOBJ_MMIO:
        // P4-Ib: in v1.0 dup is rejected for KOBJ_MMIO (NoHwDup), so
        // handle_acquire_obj will never be called with KOBJ_MMIO from
        // handle_dup. Including the case anyway as defense-in-depth +
        // forward-compatibility for the Phase 5+ transfer-via-9P path
        // (which is also forbidden for hw kinds per HwHandlesAtOrigin,
        // but the static_assert pins that).
        kobj_mmio_ref((struct KObj_MMIO *)obj);
        break;
    case KOBJ_IRQ:
        // P4-Ib: same rationale as KOBJ_MMIO above.
        kobj_irq_ref((struct KObj_IRQ *)obj);
        break;
    case KOBJ_DMA:
        // P4-Ic5b1b: same rationale as KOBJ_MMIO above (NoHwDup forbids
        // dup of hw kinds; this case is dead code at v1.0 but kept for
        // defense-in-depth + matching switch coverage so the static
        // assert on KIND_COUNT doesn't have to be revisited).
        kobj_dma_ref((struct KObj_DMA *)obj);
        break;
    case KOBJ_SPOOR:
        // P5-fd-pipe: KOBJ_SPOOR acquire bumps the Spoor refcount so
        // the dup'd handle has its own reference. Each holder
        // independently releases via spoor_clunk on close.
        spoor_ref((struct Spoor *)obj);
        break;
    case KOBJ_SRV:
        // NoSrvDup rejects dup, but handle_get reaches this under the table
        // lock. A snapshot keeps entries[] and its embedded poll list alive
        // across concurrent close; poll releases it only after unregistering.
        // Production KObj_Srv objects are exclusively service listeners.
        if (*(const u64 *)obj == SRV_SERVICE_MAGIC)
            srv_registry_ref(((struct SrvService *)obj)->reg);
        break;
    case KOBJ_INVALID:
    case KOBJ_PROCESS:
    case KOBJ_THREAD:
    case KOBJ_INTERRUPT:
    case KOBJ_KIND_COUNT:
        break;
    case KOBJ_LOOM:
        // Loom-2a: KObj_Loom is non-dup-able (not in TRANSFERABLE_MASK, so
        // handle_dup rejects it), but handle_GET also acquires -- it holds a
        // ref so the snapshot's obj stays alive across the borrow, paired with
        // handle_put's loom_unref. So this MUST bump (a no-op would underflow
        // the refcount on the get/put pairing and free the ring early).
        loom_ref((struct Loom *)obj);
        break;
    case KOBJ_PCI:
        // pci-1b: KObj_PCI is non-dup-able (in HW_MASK, so handle_dup rejects
        // it), but handle_GET acquires -- it holds a ref so the snapshot's obj
        // stays alive across the borrow (esp. the pci-1c MAP_BAR / INFO paths),
        // paired with handle_put's kobj_pci_unref. MUST bump (a no-op would
        // underflow the get/put refcount and free the claim early), exactly like
        // KOBJ_LOOM (both name ref-counted objects).
        kobj_pci_ref((struct KObj_PCI *)obj);
        break;
    case KOBJ_ACCOUNT:
        // Non-dup-able like KOBJ_LOOM, and handle_get holds a reference the same way.
        account_ref((struct MemoryAccount *)obj);
        break;
    case KOBJ_ACCOUNT_WATCH:
        account_watch_ref((struct account_watch *)obj);
        break;
    default:
        extinction("handle_acquire_obj: out-of-enum kobj_kind (memory corruption?)");
    }
}

// The memory a slot keeps alive by naming obj. The claim on it is taken before the slot is
// filled and settled after its reference is gone: a DMA buffer's for each slot, a file's
// (Dev.held, or the members an open of a union keeps) once for the table, however many of
// its slots and offers name the file. No
// call puts a Burrow in a handle; the first that does owes it a claim here, at a dup and
// at a fork.
static struct retainee slot_retainee(enum kobj_kind kind, void *obj) {
    if (!obj) return (struct retainee){ 0 };
    if (kind == KOBJ_DMA) return kobj_dma_retainee((struct KObj_DMA *)obj);
    struct Spoor *c = kind == KOBJ_SPOOR ? (struct Spoor *)obj : NULL;
    if (!c) return (struct retainee){ 0 };
    struct retainee own = c->dev && c->dev->held ? c->dev->held(c) : (struct retainee){ 0 };
    if (!c->union_snap || !c->union_snap->pages) return own;
    // One slot, one claim: a Dev with memory of its own has no directories to open.
    if (own.pages) extinction("slot_retainee: a union's directory with memory of its own");
    return (struct retainee){ &c->union_snap->retain, c->union_snap->pages };
}

// A table without an account has claimed nothing: a child's, when its birth failed.
struct retain_claim handle_claim_name(const struct HandleTable *t, enum kobj_kind kind,
                                      void *obj) {
    if (!t->account) return (struct retain_claim){ 0 };
    return retain_name(slot_retainee(kind, obj), t->account);
}

// t keeps a claim that p's call took, on `pages`. Written once, because whoever releases
// an offer of t's reads it without the lock.
static void claim_kept_locked(struct HandleTable *t, const struct Proc *p, u64 pages) {
    if (pages && !t->account) t->account = p->account;
}

// Gives up the claims that p's call took on f[0, n), whose references are the caller's.
static void files_unclaim(const struct Proc *p, const struct handle_file *f, u32 n) {
    for (u32 i = 0; i < n; i++) {
        struct retain_claim c = retain_name(slot_retainee(KOBJ_SPOOR, f[i].c), p->account);
        retain_settle(&c);
    }
}

// The release path for a handle that is genuinely CLOSING, as distinct from
// handle_put's return of a borrowed reference: a private Loom latches shut and
// wakes its waiters here, so a poller sees POLLHUP at the close of the fd and
// not only at the last reference. Borrow returns and rolled-back dup acquires
// deliberately keep the plain release -- no handle ceases to exist on those, and
// latching there would mark a live ring closing on every borrow.
static int handle_release_owner(enum kobj_kind kind, void *obj) {
    if (kind == KOBJ_LOOM && obj) loom_handle_closed((struct Loom *)obj);
    return handle_release_obj(kind, obj);
}

void handle_private_exec_latch(struct Proc *p) {
    struct HandleTable *t = p->handles;
    if (!t) return;
    table_lock(t);
    struct Handle *s;
    for (hidx_t h = 0; (s = handle_next_live(t, &h)) != NULL; h++) {
        if (s->kind == KOBJ_LOOM) loom_exec_latch((struct Loom *)s->obj);
    }
    spin_unlock(&t->lock);
}

// A slot has come to name obj. Under the table lock.
static void handle_fd_count(enum kobj_kind kind, void *obj) {
    if (kind == KOBJ_SPOOR && obj) spoor_fd_ref((struct Spoor *)obj);
}

// =============================================================================
// B-3h: the Proc owner of SYS_FILE_LOCK_PROC locks (ARCH 9.6.11; the contract is
// at struct lock_owner_ent in handle.h).
// =============================================================================

static struct HandleTable *proc_handles_or_extinct(struct Proc *p);

// The entry naming c's file, or NULL. Under t->lock. Dev.lock_same_file is
// non-blocking by contract, and is asked only of an entry of c's own Dev.
static struct lock_owner_ent *lock_owner_find_locked(struct HandleTable *t,
                                                     struct Spoor *c) {
    struct Dev *d = c->dev;
    if (!d || !d->lock_same_file) return NULL;
    for (u32 i = 0; i < t->nlockowners; i++) {
        struct lock_owner_ent *e = &t->lockowners[i];
        if (!e->dead && e->spoor->dev == d && d->lock_same_file(e->spoor, c))
            return e;
    }
    return NULL;
}

// Remove an entry, keeping the live ones packed at the front. Under t->lock;
// the caller owns the returned Spoor's table reference.
static struct Spoor *lock_owner_remove_locked(struct HandleTable *t,
                                              struct lock_owner_ent *e) {
    struct Spoor *sp = e->spoor;
    struct lock_owner_ent *last = &t->lockowners[t->nlockowners - 1];
    *e = *last;
    last->spoor   = NULL;
    last->users   = 0;
    last->granted = 0;
    last->dead    = 0;
    // Stored atomically: lock_owners_on_close reads the count without t->lock.
    __atomic_store_n(&t->nlockowners, t->nlockowners - 1, __ATOMIC_RELAXED);
    return sp;
}

int handle_lock_owner_get(struct Proc *p, struct Spoor *c, bool mint,
                          struct Spoor **out) {
    struct HandleTable *t = proc_handles_or_extinct(p);
    *out = NULL;
    struct Dev *d = c ? c->dev : NULL;
    if (!d || !d->lock || !d->lock_owner || !d->lock_same_file)
        return -T_E_NOLCK;
    // Settle which file c names before any entry is compared with it: an
    // entry may name the file that took the number of c's dead one.
    if (d->lock_ident) {
        int ir = d->lock_ident(c);
        if (ir != 0) return ir;
    }

    table_lock(t);
    struct lock_owner_ent *e = lock_owner_find_locked(t, c);
    if (e) {
        e->users++;
        spoor_ref(e->spoor);
        *out = e->spoor;
    }
    spin_unlock(&t->lock);
    if (*out || !mint) return 0;

    // Minting sends a walk, so it runs outside the table lock; a peer that
    // minted the same file meanwhile wins, and ours is dropped.
    int err = -T_E_NOLCK;
    struct Spoor *n = d->lock_owner(c, &err);
    if (!n) return err < 0 ? err : -T_E_NOLCK;

    struct Spoor *drop = NULL;
    int rc = 0;
    table_lock(t);
    e = lock_owner_find_locked(t, c);
    if (e) {
        e->users++;
        spoor_ref(e->spoor);
        *out = e->spoor;
        drop = n;
    } else if (t->nlockowners >= PROC_LOCK_OWNER_MAX) {
        drop = n;
        rc = -T_E_NOLCK;
    } else {
        e = &t->lockowners[t->nlockowners];
        __atomic_store_n(&t->nlockowners, t->nlockowners + 1, __ATOMIC_RELAXED);
        e->spoor   = n;            // the mint's reference becomes the table's
        e->users   = 1;
        e->granted = 0;
        e->dead    = 0;
        spoor_ref(n);              // and this one the caller's
        *out = n;
    }
    spin_unlock(&t->lock);
    if (drop) spoor_clunk(drop);   // nothing was locked on it
    return rc;
}

void handle_lock_owner_put(struct Proc *p, struct Spoor *owner, bool granted) {
    if (!owner) return;
    struct HandleTable *t = proc_handles_or_extinct(p);
    struct Spoor *drop = NULL;
    table_lock(t);
    // An entry is only ever removed with users == 0, so it is still here.
    for (u32 i = 0; i < t->nlockowners; i++) {
        struct lock_owner_ent *e = &t->lockowners[i];
        if (e->spoor != owner) continue;
        if (e->users == 0) extinction("handle_lock_owner_put: entry not in use");
        if (granted) e->granted = 1;
        if (--e->users == 0 && (!e->granted || e->dead))
            drop = lock_owner_remove_locked(t, e);
        break;
    }
    spin_unlock(&t->lock);
    spoor_clunk(owner);            // the caller's reference
    if (drop) spoor_clunk(drop);   // the table's: it holds no lock
}

void handle_lock_owner_retire(struct Proc *p, struct Spoor *owner) {
    if (!owner) return;
    struct HandleTable *t = proc_handles_or_extinct(p);
    table_lock(t);
    for (u32 i = 0; i < t->nlockowners; i++) {
        struct lock_owner_ent *e = &t->lockowners[i];
        if (e->spoor != owner) continue;
        if (e->users == 0) extinction("handle_lock_owner_retire: entry not in use");
        e->dead = 1;
        break;
    }
    spin_unlock(&t->lock);
}

// A walk of the table, on its caller's frame and listed in the table while it is
// at work.
struct lock_walk {
    struct lock_walk *next;
    struct Spoor     *owner;
    hidx_t            at;       // it looks at the live slots from here on
    hidx_t            again;    // the lowest one below `at` to look at again
};

// Under t->lock: the open that `old` names gets one more number, `slot`, by a dup or
// a move. A walk that has still to come to `old` but not to `slot` would miss the open
// if `old` is given up before it gets there, so it goes back. An open whose old number
// it has passed was looked at there.
static void lock_walks_note_locked(struct HandleTable *t, int old, int slot,
                                   enum kobj_kind kind, void *obj) {
    if (kind != KOBJ_SPOOR) return;
    struct Spoor *c = (struct Spoor *)obj;
    for (struct lock_walk *w = t->walks; w; w = w->next) {
        int due = w->at < w->again ? w->at : w->again;      // from here on it has to look
        if (slot < due && old >= due && c && c->dev == w->owner->dev &&
            c->dev->lock_same_file(w->owner, c))
            w->again = slot;
    }
}

static void lock_walk_end_locked(struct HandleTable *t, struct lock_walk *w) {
    struct lock_walk **at = &t->walks;
    while (*at != w) at = &(*at)->next;
    *at = w->next;
}

// The walk: one live slot per lock hold, so no sync runs under the lock.
// A slot closed or reused mid-walk is either seen or not. A descriptor of the
// file opened after the walk passed its slot was opened during the event that
// asked for it: a cached open minted before a take's grant keeps its snapshot
// under the lock (ARCH 9.6.11). One that was open before is seen whatever number
// it has moved to meanwhile (lock_walks_note_locked); a program that keeps moving
// it can keep its own walk going, so a walk that goes back lets others run.
//
// A take's release (stop_cancelled) ends at a flush a caught note cancelled, the
// mark still set: one more RPC answered in time would clear it (client_run), and
// the call's EINTR would be one no restart follows. A close or an unlock goes on to
// every open: it is not to be refused, and gives the lock up next.
static int lock_sync_table(struct HandleTable *t, struct Spoor *owner, u32 how,
                           bool stop_cancelled) {
    struct Dev *d = owner->dev;
    if (!d || !d->lock_sync || !d->lock_same_file) return 0;
    struct lock_walk w = { .owner = owner, .at = 0, .again = HANDLE_NUMBER_MAX };
    table_lock(t);
    w.next   = t->walks;
    t->walks = &w;
    spin_unlock(&t->lock);
    int ended = 0;
    for (;;) {
        struct Spoor *sp = NULL;
        table_lock(t);
        hidx_t at = w.at;
        struct Handle *h = handle_next_live(t, &at);
        bool back = !h && w.again < HANDLE_NUMBER_MAX;
        if (back) {
            at      = w.again;
            w.again = HANDLE_NUMBER_MAX;
            h       = handle_next_live(t, &at);
        }
        if (ended != 0 || !h) {
            lock_walk_end_locked(t, &w);
            spin_unlock(&t->lock);
            return ended;
        }
        w.at = at + 1;
        if (h->kind == KOBJ_SPOOR && h->obj) {
            struct Spoor *c = (struct Spoor *)h->obj;
            if (c->dev == d && d->lock_same_file(owner, c)) {
                spoor_ref(c);
                sp = c;
            }
        }
        spin_unlock(&t->lock);
        if (back) (void)sched_yield_hint();
        if (sp) {
            int rc = d->lock_sync(sp, how);
            spoor_clunk(sp);
            // A release lands what it can. A take that cannot have an open of
            // its file read the server is refused, unless that open answers
            // ESTALE: it can no longer reach the file (a loose cached open of a
            // file renamed since) and keeps its snapshot, and the take through
            // the descriptor that can reach it stands. A dead file refuses that
            // descriptor's own sync first.
            if (rc != 0 && rc != -T_E_STALE && how == DEV_LOCK_SYNC_ACQUIRE)
                ended = rc;
            struct Thread *self = current_thread();
            if (stop_cancelled && rc == -T_E_INTR && self && self->note_call_unwound)
                ended = rc;
        }
    }
}

int handle_lock_sync_file(struct Proc *p, struct Spoor *owner, u32 how,
                          bool stop_cancelled) {
    if (!owner) return 0;
    return lock_sync_table(proc_handles_or_extinct(p), owner, how, stop_cancelled);
}

u32 handle_lock_owner_count(struct Proc *p) {
    struct HandleTable *t = proc_handles_or_extinct(p);
    table_lock(t);
    u32 n = t->nlockowners;
    spin_unlock(&t->lock);
    return n;
}

// A descriptor naming `obj` has just left t (its slot is already empty) and obj
// is not yet released. Linux drops every POSIX lock the process holds on the
// file at any close of it, so if the Proc owns locks on obj's file: land the
// file's staged writes (obj's own, and every other open of it the table still
// holds), unlock the whole file through the entry and wait for the answer, and
// remove the entry unless a lock call is using it (struct lock_owner_ent). The
// release is sent only after the flushes return (ARCH 9.6.11).
static void lock_owners_on_close(struct HandleTable *t, enum kobj_kind kind,
                                 void *obj) {
    if (kind != KOBJ_SPOOR || !obj) return;
    // A navigation-only descriptor is no open of the file, and chmod(path) and
    // utimensat(path) close one inside the call. Linux's filp_flush skips the
    // POSIX-lock release under FMODE_PATH.
    if (((struct Spoor *)obj)->flag & CWALKONLY) return;
    // Read without t->lock. An entry inserted before the slot was emptied (both
    // under t->lock) is visible here; one inserted after was taken after this
    // close, and the post-grant fd re-check covers a take through this fd.
    if (__atomic_load_n(&t->nlockowners, __ATOMIC_RELAXED) == 0) return;
    struct Spoor *c = (struct Spoor *)obj;

    // An entry found by number alone may name the file that took the number
    // of c's dead one, so a candidate makes c learn its identity first (a
    // round trip at most once per Spoor, and only on a match). If c cannot
    // learn it, no entry can be shown to name c's file, and an entry that
    // names another file must keep its locks; one that does name c's file
    // keeps them until the Proc's next close of the file or its exit.
    struct Dev *cd = c->dev;
    if (cd && cd->lock_ident) {
        table_lock(t);
        bool candidate = lock_owner_find_locked(t, c) != NULL;
        spin_unlock(&t->lock);
        if (!candidate) return;
        if (cd->lock_ident(c) != 0) return;
    }

    struct Spoor *owner = NULL;
    table_lock(t);
    struct lock_owner_ent *e = lock_owner_find_locked(t, c);
    if (e) {
        e->users++;
        spoor_ref(e->spoor);
        owner = e->spoor;
    }
    spin_unlock(&t->lock);
    if (!owner) return;

    struct Dev *d = owner->dev;
    if (d->lock_sync) (void)d->lock_sync(c, DEV_LOCK_SYNC_RELEASE);
    (void)lock_sync_table(t, owner, DEV_LOCK_SYNC_RELEASE, /*stop_cancelled=*/false);
    // A refusal (a dying thread cannot send) still removes the entry below, and
    // its clunk releases every lock the fid held.
    (void)d->lock(owner, SYS_FILE_LOCK_UN, 0, 0, NULL);

    struct Spoor *drop = NULL;
    table_lock(t);
    for (u32 i = 0; i < t->nlockowners; i++) {
        if (t->lockowners[i].spoor != owner) continue;
        if (--t->lockowners[i].users == 0)
            drop = lock_owner_remove_locked(t, &t->lockowners[i]);
        break;
    }
    spin_unlock(&t->lock);
    spoor_clunk(owner);            // this hook's reference
    if (drop) spoor_clunk(drop);   // the table's
}

// A slot has stopped naming a Spoor. Its last close runs here, on this thread,
// though other references may keep the Spoor alive. The lock that close drops
// admits a waiter, so every open of the file the table still holds lands its
// writes first (ARCH 9.6.11). 0, or the close's negative errno.
static int handle_fd_drop(struct HandleTable *t, enum kobj_kind kind, void *obj,
                          bool heard) {
    if (kind != KOBJ_SPOOR || !obj) return 0;
    struct Spoor *c = (struct Spoor *)obj;
    if (!spoor_fd_drop(c)) return 0;
    spoor_union_left(c);
    struct Dev *d = c->dev;
    if (!d || !d->fd_close) return 0;
    if (d->lock_held && d->lock_held(c))
        (void)lock_sync_table(t, c, DEV_LOCK_SYNC_RELEASE, /*stop_cancelled=*/false);
    return d->fd_close(c, heard);
}

// The held count (HandleTable.held_pages; I-32) and the rings that make it cheap:
// a table may be long, and no close or dup may walk it. All under t->lock.

// What naming obj costs: its Dev's answer, and the members that the open of a union
// keeps for its listings (union_snap.pages). Both stay the same while a slot names it.
static u32 obj_held_pages(enum kobj_kind kind, void *obj) {
    return kind == KOBJ_SPOOR ? (u32)slot_retainee(kind, obj).pages : 0;
}

// Slot h, just filled, joins `peer`'s ring; its own when peer is -1. It then pays for
// a file that only offers of this table named until now.
static void ring_join_locked(struct HandleTable *t, hidx_t h, hidx_t peer) {
    struct Handle *s = slot_at(t, h);
    s->next = s->prev = (u16)h;
    if (peer < 0) {
        struct offered *e = t->offering ? offered_find_locked(t, s->obj) : NULL;
        if (e && e->loose) {
            e->loose = false;
            t->held_loose -= obj_held_pages(s->kind, s->obj);
        }
        return;
    }
    struct Handle *q = slot_at(t, peer);
    s->prev = (u16)peer;
    s->next = q->next;
    slot_at(t, q->next)->prev = (u16)h;
    q->next = (u16)h;
}

// What one more slot naming obj costs, and the slot whose ring it joins. The walk
// is for a file that somebody names already; one that no descriptor names, as
// none does a newly made file, is in no slot here, because a slot's count is
// dropped only after the slot was vacated. `but` is a slot about to be swapped.
struct held_in {
    u32    pages;
    hidx_t peer;
};
static struct held_in held_in_locked(struct HandleTable *t, enum kobj_kind kind,
                                     void *obj, hidx_t but) {
    struct held_in in = { .pages = obj_held_pages(kind, obj), .peer = -1 };
    if (!in.pages) return in;
    if (__atomic_load_n(&((struct Spoor *)obj)->fd_refs, __ATOMIC_ACQUIRE) == 0) return in;
    const struct Handle *s;
    for (hidx_t i = 0; (s = handle_next_live(t, &i)) != NULL; i++) {
        if (i == but || s->obj != obj) continue;
        in.pages = 0;
        in.peer  = i;
        break;
    }
    if (in.peer < 0 && t->offering && offered_find_locked(t, obj)) in.pages = 0;
    return in;
}

// Obj has just gone into a slot of t with a claim of the call's own. If t names the file
// already, that is one too many: named here, under the lock, because a sibling may
// close the file as soon as it is dropped, and settled by the caller after it.
static struct retain_claim claim_spare_locked(const struct HandleTable *t, enum kobj_kind kind,
                                              void *obj, struct held_in in) {
    if (kind != KOBJ_SPOOR || in.pages) return (struct retain_claim){ 0 };
    return handle_claim_name(t, kind, obj);
}

// Live slot h is about to stop naming its object: it leaves its ring. When it was the
// last of this table to name a counted file, handle_fd_left owes the rest: the offers
// this table made on it have ended, and its pages go back, unless another offer of
// the table's keeps the file.
struct held_out {
    u32           pages;
    struct offer *ended;
};
static struct held_out held_leave_locked(struct HandleTable *t, hidx_t h) {
    struct held_out out = { 0, NULL };
    struct Handle *s = slot_at(t, h);
    if (s->next != (u16)h) {
        slot_at(t, s->prev)->next = s->next;
        slot_at(t, s->next)->prev = s->prev;
        return out;
    }
    u32 pages = obj_held_pages(s->kind, s->obj);
    if (!pages) return out;
    out.ended = mycelium_left_locked(t, s->obj);
    struct offered *e = t->offering ? offered_find_locked(t, s->obj) : NULL;
    if (e) e->loose = true;
    else   out.pages = pages;
    t->held_loose += pages;
    return out;
}

// False, with nothing counted, when p may not hold that much more.
static bool held_charge_locked(const struct Proc *p, struct HandleTable *t, u32 pages) {
    if (!pages) return true;
    u32 limit = proc_held_limit(p);
    if (t->held_pages > limit || pages > limit - t->held_pages) return false;
    t->held_pages += pages;
    return true;
}

static void held_uncharge_locked(struct HandleTable *t, u32 pages) {
    if (pages > t->held_pages) extinction("handle table: more pages given back than held");
    t->held_pages -= pages;
}

void handle_held_gone(struct HandleTable *t, u32 pages) {
    table_lock(t);
    held_uncharge_locked(t, pages);
    t->held_loose -= pages;
    spin_unlock(&t->lock);
}

// What a slot that named obj owes once it has left its ring: the last close if it was
// one, the offers the table had made there, then the slot's reference, and only then the
// pages the slot was the last to pay for, and their claim. The offers come after the
// close because an end may be offered on itself: whichever drops its last descriptor
// frees its queue, and the pages go back after that.
static int slot_left(struct HandleTable *t, enum kobj_kind kind, void *obj, bool heard,
                     struct held_out out) {
    struct retain_claim own = { 0 };
    if (kind != KOBJ_SPOOR || out.pages) own = handle_claim_name(t, kind, obj);
    int frc = handle_fd_drop(t, kind, obj, heard);
    mycelium_release(out.ended);
    int crc = handle_release_owner(kind, obj);
    if (out.pages) handle_held_gone(t, out.pages);
    retain_settle(&own);
    return frc ? frc : crc;
}

// A descriptor naming `obj` has left t, by close or by replacement.
static int handle_fd_left(struct HandleTable *t, enum kobj_kind kind, void *obj,
                          bool heard, struct held_out out) {
    lock_owners_on_close(t, kind, obj);
    return slot_left(t, kind, obj, heard, out);
}

void handle_table_free(struct HandleTable *t) {
    if (!t) return;

    // Close any in-use handles before releasing the table. Calls the
    // per-kind release path so underlying refcounts (KOBJ_BURROW at P2-Fd)
    // are decremented correctly even on orphan-table cleanup. The blocks go
    // last: a close still walks them (handle_fd_drop, the lock owners).
    //
    // #844: NO table lock here -- this is the teardown path. It is reached at
    // proc_free (all threads reaped), at orphan-table cleanup, AND (since
    // #926, generalized by #68) at BOTH at-exit close sites -- exits() and
    // thread_exit_self's last-out -- where live_threads == 1 (the closer
    // alone) was determined under p->threads_lock. thread_count may exceed 1
    // there (unreaped EXITING peers -- it decrements only at reap), but
    // exactly ONE live thread (the closer) exists, an EXITING peer's
    // residual execution (clear-child-tid handoff + sched()) never touches
    // the handle table, AND no production path ever touches a FOREIGN ALIVE
    // Proc's handle table -- every handle op derives its Proc from
    // current_thread()->proc (self). So the sole live thread freeing the
    // table cannot race a sibling. (The release MUST run lockless
    // regardless -- it may sleep.) FOOTGUN: a future cross-Proc handle
    // accessor -- e.g. a /proc/<pid>/fd surface inspecting a LIVE peer's
    // table -- breaks the self-only premise and would need the table lock
    // here AND coordination with the #926/#68 at-exit close.
    //
    // Another Proc does reach this table when it claims or drops an offer made
    // here, but never a slot: only the held count and the offers, which are
    // under the lock, and it holds a reference while it does.
    // B-3h: land each locked file's staged writes before its owner gives the
    // lock up. The entries go after the slots: a last close that cannot wait
    // hands its run and its clunk to a closer, and the owner's clunk must not
    // overtake it.
    // Each slot leaves its ring as at a close, so the last to name a file settles what
    // the table owes for it. A file in an offer that somebody is releasing now is that
    // release's to settle, on this table, which its reference keeps.
    // Each owner costs a walk of every live slot, so a full table with many of them
    // gives the CPU up in between.
    for (u32 j = 0; j < t->nlockowners; j++) {
        lock_sync_table(t, t->lockowners[j].spoor, DEV_LOCK_SYNC_RELEASE,
                        /*stop_cancelled=*/false);
        (void)sched_yield_hint();
    }
    struct Handle *s;
    for (hidx_t h = 0; (s = handle_next_live(t, &h)) != NULL; h++) {
        table_lock(t);
        struct held_out out = held_leave_locked(t, h);
        spin_unlock(&t->lock);
        (void)slot_left(t, s->kind, s->obj, /*heard=*/false, out);
        slot_vacate_locked(t, h);
    }
    while (t->nlockowners) {
        struct Spoor *sp = lock_owner_remove_locked(t, &t->lockowners[0]);
        // No slot ever named an owner, so nothing counted it: this is its
        // last close.
        if (sp->dev->fd_close) (void)sp->dev->fd_close(sp, /*heard=*/false);
        spoor_clunk(sp);
    }
    // The slots go now, whatever offers still hold the table, for they are pages of
    // this Proc's account.
    for (u32 b = 0; b < t->nblocks; b++) kpage_free(block_at(t, b));
    kpage_free(t->dir);
    t->first   = NULL;
    t->dir     = NULL;
    t->nblocks = 0;
    handle_table_put(t);
}

u32 handle_table_span(struct Proc *p) {
    struct HandleTable *t = proc_handles_or_extinct(p);
    table_lock(t);
    u32 n = t->nblocks * HANDLE_BLOCK_SLOTS;
    spin_unlock(&t->lock);
    return n;
}

#ifdef KERNEL_TESTS
int handle_table_count(const struct HandleTable *t) {
    if (!t) return 0;
    int n = 0;
    for (u32 b = 0; b < t->nblocks; b++) {
        const struct HandleBlock *k = block_at(t, b);
        for (u32 i = 0; k && i < HANDLE_BLOCK_SLOTS; i++)
            if (k->slots[i].magic == HANDLE_MAGIC) n++;
    }
    return n;
}

void handle_table_limit_for_test(struct Proc *p, u32 limit) {
    struct HandleTable *t = proc_handles_or_extinct(p);
    if (limit > HANDLE_NUMBER_MAX) extinction("handle_table_limit_for_test: past the directory");
    table_lock(t);
    t->test_limit = limit;
    spin_unlock(&t->lock);
}

struct Handle *handle_peek_for_test(struct Proc *p, hidx_t h) {
    return live_at(proc_handles_or_extinct(p), h);
}

bool handle_block_present_for_test(struct Proc *p, hidx_t h) {
    struct HandleTable *t = proc_handles_or_extinct(p);
    table_lock(t);
    bool there = slot_at(t, h) != NULL;
    spin_unlock(&t->lock);
    return there;
}
#endif // KERNEL_TESTS

// =============================================================================
// Handle ops.
// =============================================================================

static struct HandleTable *proc_handles_or_extinct(struct Proc *p) {
    if (!p)                             extinction("handle op on NULL Proc");
    if (p->magic != PROC_MAGIC)         extinction("handle op on corrupted Proc");
    if (!p->handles)                    extinction("handle op on Proc with NULL handle table");
    return p->handles;
}

// Whose is "do not wait" of c: each handle's, or the open file's (CNONBLOCK)?
static bool nowait_is_the_handles(const struct Spoor *c) {
    return c->dev && c->dev->read_now;
}

// Validate kind + rights for an alloc/dup. Returns true if all checks
// pass; false if the caller should reject with -1.
static bool valid_alloc_args(enum kobj_kind kind, rights_t rights) {
    if (kind <= KOBJ_INVALID || kind >= KOBJ_KIND_COUNT) return false;
    if (rights == RIGHT_NONE) return false;
    if (rights & ~RIGHT_ALL) return false;
    return true;
}

// Number h comes to name obj, under the table lock: a free number, this call's
// own reservation, or (dup3) a live one whose occupant the caller has taken. The
// one place a slot is written. A move is this and no more: the file keeps the
// descriptor it had.
//
// The close-on-exec bit is written here for every install, never inherited: a
// reused number must not carry the flag of the descriptor that had it before.
//
// `nowait` is written with it: true only for a second handle to a file whose first
// one does not wait. `peer` is a number that names obj already, or -1 (struct held_in).
static void slot_name_locked(struct HandleTable *t, hidx_t h, enum kobj_kind kind,
                             rights_t rights, void *obj, bool cloexec, bool nowait,
                             hidx_t peer) {
    struct Handle *s = slot_at(t, h);
    if (s->magic == 0) block_at(t, (u32)h / HANDLE_BLOCK_SLOTS)->taken++;
    t->installs++;
    s->magic  = HANDLE_MAGIC;
    s->kind   = kind;
    s->rights = rights;
    s->obj    = obj;
    ring_join_locked(t, h, peer);
    cloexec_set_locked(t, h, cloexec);
    nowait_set_locked(t, h, nowait);
}

// Every other fill makes a descriptor. It takes no reference on obj; the caller
// accounts for that.
static void handle_fill_locked(struct HandleTable *t, hidx_t h, enum kobj_kind kind,
                               rights_t rights, void *obj, bool cloexec, bool nowait,
                               hidx_t peer) {
    slot_name_locked(t, h, kind, rights, obj, cloexec, nowait, peer);
    handle_fd_count(kind, obj);
    __atomic_fetch_add(&g_handle_allocated, 1, __ATOMIC_RELAXED);
}

// The accounted-reference guards every install of a fresh object passes:
// handle_alloc, handle_alloc_cloexec and handle_install_reserved.
static void alloc_obj_accounted(enum kobj_kind kind, void *obj) {
    // R5-F F49 close: defensive runtime check for KOBJ_BURROW. The
    // contract is "the caller has already accounted for one ref"
    // (typically: burrow_create_anon's initial handle_count=1, OR a
    // pre-call burrow_ref from a future Phase 4 transfer-via-9p path).
    // Future-buggy callers that pass a Burrow without holding a ref
    // would create a slot with no backing count — the first
    // handle_close would underflow burrow_unref's count check.
    //
    // Catching here makes the convention enforced at runtime, not
    // just documented. The check is a no-op for non-KOBJ_BURROW kinds
    // and for NULL obj (test paths).
    if (kind == KOBJ_BURROW && obj) {
        struct Burrow *v = (struct Burrow *)obj;
        if (v->magic != VMO_MAGIC)
            extinction("handle_alloc(KOBJ_BURROW): obj has bad magic (not a Burrow or UAF)");
        if (v->handle_count <= 0)
            extinction("handle_alloc(KOBJ_BURROW): caller has not accounted for "
                       "the slot's reference (call burrow_ref first, or use the "
                       "burrow_create_anon-consumed-reference convention)");
    }

    // RW-5 R1-F2: the KOBJ_LOOM analog of the KOBJ_BURROW guard above. Like a
    // Burrow, a Loom carries the consumed-ref convention (loom_create returns
    // refcount = 1, the handle's ref). A caller installing a Loom with no
    // accounted ref would underflow the get/put + close refcount. Defense in
    // depth (the sole loom caller is correct), matching the burrow arm.
    if (kind == KOBJ_LOOM && obj) {
        struct Loom *l = (struct Loom *)obj;
        if (l->magic != LOOM_MAGIC)
            extinction("handle_alloc(KOBJ_LOOM): obj has bad magic (not a Loom or UAF)");
        if (__atomic_load_n(&l->refcount, __ATOMIC_ACQUIRE) <= 0)
            extinction("handle_alloc(KOBJ_LOOM): caller has not accounted for the "
                       "slot's reference (loom_create's initial refcount=1 convention)");
    }
}

hidx_t handle_alloc(struct Proc *p, enum kobj_kind kind,
                    rights_t rights, void *obj) {
    return handle_alloc_cloexec(p, kind, rights, obj, false);
}

hidx_t handle_alloc_cloexec(struct Proc *p, enum kobj_kind kind,
                            rights_t rights, void *obj, bool cloexec) {
    struct HandleTable *t = proc_handles_or_extinct(p);

    if (!valid_alloc_args(kind, rights)) return -1;
    alloc_obj_accounted(kind, obj);
    refuse_under_lock();
    struct retainee own = slot_retainee(kind, obj);
    if (!retain(own, p->account)) return -T_E_NOMEM;

    // The scan and the fill share one hold, so two threads making a descriptor at
    // once cannot both take one number.
    u32 limit = handle_limit(p, t);
    u32 need = 0;
    int h, grown = 0;
    struct retain_claim spare = { 0 };
    do {
        table_lock(t);
        h = free_number_locked(t, limit, 0, &need);
        if (h >= 0) {
            struct held_in in = held_in_locked(t, kind, obj, -1);
            if (held_charge_locked(p, t, in.pages)) {
                claim_kept_locked(t, p, own.pages);
                handle_fill_locked(t, h, kind, rights, obj, cloexec, /*nowait=*/false, in.peer);
                spare = claim_spare_locked(t, kind, obj, in);
            } else {
                h = -T_E_NOMEM;
            }
        }
        spin_unlock(&t->lock);
    } while (h == -T_E_AGAIN && (grown = table_grow(p, t, need)) == 0);
    if (h == -T_E_AGAIN) h = grown;
    if (h < 0) spare = retain_name(own, p->account);    // the caller still has the object
    retain_settle(&spare);
    return h;
}

hidx_t handle_reserve(struct Proc *p, hidx_t from) {
    struct HandleTable *t = proc_handles_or_extinct(p);
    refuse_under_lock();
    u32 limit = handle_limit(p, t);
    if (from < 0 || (u32)from >= limit) return -T_E_INVAL;

    for (;;) {
        u32 need = 0;
        table_lock(t);
        int h = free_number_locked(t, limit, from, &need);
        if (h >= 0) {
            slot_at(t, h)->magic = HANDLE_RESERVED;
            block_at(t, (u32)h / HANDLE_BLOCK_SLOTS)->taken++;
        }
        spin_unlock(&t->lock);
        if (h != -T_E_AGAIN) return h;
        int rc = table_grow(p, t, need);
        if (rc != 0) return rc;
    }
}

// No other path writes a reserved slot (every scan wants magic 0, every
// live-slot operation wants HANDLE_MAGIC, dup3 refuses it), so a slot that is
// not RESERVED here means this caller lost track of its own number.
static struct Handle *reserved_slot_locked(struct HandleTable *t, hidx_t h,
                                           const char *who) {
    struct Handle *s = slot_at(t, h);
    if (!s || s->magic != HANDLE_RESERVED) extinction(who);
    return s;
}

static void install_reserved(struct Proc *p, hidx_t h, enum kobj_kind kind, rights_t rights,
                             void *obj, bool cloexec, u64 claimed) {
    struct HandleTable *t = proc_handles_or_extinct(p);
    if (!valid_alloc_args(kind, rights))
        extinction("handle_install_reserved: invalid kind or rights");
    if (obj_held_pages(kind, obj))
        extinction("handle_install_reserved: a file whose memory is counted can be refused");
    alloc_obj_accounted(kind, obj);

    table_lock(t);
    (void)reserved_slot_locked(t, h, "handle_install_reserved: slot not reserved");
    claim_kept_locked(t, p, claimed);
    handle_fill_locked(t, h, kind, rights, obj, cloexec, /*nowait=*/false, -1);
    spin_unlock(&t->lock);
}

void handle_install_reserved(struct Proc *p, hidx_t h, enum kobj_kind kind,
                             rights_t rights, void *obj, bool cloexec) {
    if (slot_retainee(kind, obj).pages)
        extinction("handle_install_reserved: nobody has claimed this object's memory");
    install_reserved(p, h, kind, rights, obj, cloexec, 0);
}

bool handle_claim(struct Proc *p, enum kobj_kind kind, void *obj) {
    return retain(slot_retainee(kind, obj), p->account);
}

void handle_unclaim(struct Proc *p, enum kobj_kind kind, void *obj) {
    struct retain_claim c = retain_name(slot_retainee(kind, obj), p->account);
    retain_settle(&c);
}

void handle_install_claimed(struct Proc *p, hidx_t h, enum kobj_kind kind,
                            rights_t rights, void *obj) {
    install_reserved(p, h, kind, rights, obj, /*cloexec=*/false, slot_retainee(kind, obj).pages);
}

int handle_install_reserved_file(struct Proc *p, hidx_t h, rights_t rights,
                                 struct Spoor *c, bool cloexec) {
    struct handle_file f = { .c = c, .rights = rights, .h = h };
    return handle_install_reserved_files(p, &f, 1, cloexec, /*paid=*/0);
}

#ifdef KERNEL_TESTS
static bool g_refuse_install;
void handle_refuse_install_for_test(void) { g_refuse_install = true; }
bool handle_refuse_install_disarm_for_test(void) {
    const bool was = g_refuse_install;
    g_refuse_install = false;
    return was;
}
#endif

int handle_install_reserved_files(struct Proc *p, const struct handle_file *f,
                                  u32 n, bool cloexec, u32 paid) {
    struct HandleTable *t = proc_handles_or_extinct(p);
#ifdef KERNEL_TESTS
    if (g_refuse_install) { g_refuse_install = false; return -T_E_NOMEM; }
#endif
    struct retain_claim spare[HANDLE_RESERVED_FILES_MAX] = { 0 };
    if (n > HANDLE_RESERVED_FILES_MAX)
        extinction("handle_install_reserved_files: too many files");
    refuse_under_lock();
    for (u32 i = 0; i < n; i++) {
        if (retain(slot_retainee(KOBJ_SPOOR, f[i].c), p->account)) continue;
        files_unclaim(p, f, i);
        return -T_E_NOMEM;
    }

    table_lock(t);
    u32 held = 0;
    for (u32 i = 0; i < n; i++) {
        bool again = false;
        for (u32 j = 0; j < i && !again; j++) again = f[j].c == f[i].c;
        if (!again) held += held_in_locked(t, KOBJ_SPOOR, f[i].c, -1).pages;
    }
    held_uncharge_locked(t, paid);
    if (!held_charge_locked(p, t, held)) {
        t->held_pages += paid;
        spin_unlock(&t->lock);
        files_unclaim(p, f, n);
        return -T_E_NOMEM;
    }
    t->held_loose -= paid;
    for (u32 i = 0; i < n; i++) {
        if (!valid_alloc_args(KOBJ_SPOOR, f[i].rights))
            extinction("handle_install_reserved_files: invalid rights");
        (void)reserved_slot_locked(t, f[i].h, "handle_install_reserved_files: slot not reserved");
        // Asked again: an earlier file of the group may be this one.
        struct held_in in = held_in_locked(t, KOBJ_SPOOR, f[i].c, -1);
        claim_kept_locked(t, p, in.pages);
        handle_fill_locked(t, f[i].h, KOBJ_SPOOR, f[i].rights, f[i].c, cloexec,
                           /*nowait=*/false, in.peer);
        spare[i] = claim_spare_locked(t, KOBJ_SPOOR, f[i].c, in);
    }
    spin_unlock(&t->lock);
    for (u32 i = 0; i < n; i++) retain_settle(&spare[i]);
    return 0;
}

// Where c is, or would be, among the group's seats.
static u16 *group_seat(struct handle_group *g, const void *c) {
    u32 at = (u32)(((u64)(uintptr_t)c * 0x9E3779B97F4A7C15ull) >> 55);
    _Static_assert(sizeof(g->seat) / sizeof(g->seat[0]) == 512, "the top nine bits");
    while (g->seat[at] && g->f[g->seat[at] - 1].c != c) at = (at + 1) & 511u;
    return &g->seat[at];
}

int handle_install_group_locked(struct Proc *p, struct handle_group *g, u32 n,
                                bool cloexec) {
    struct HandleTable *t = proc_handles_or_extinct(p);
    if (n == 0 || n > HANDLE_GROUP_MAX)
        extinction("handle_install_group_locked: bad count");
    for (u32 i = 0; i < sizeof(g->seat) / sizeof(g->seat[0]); i++) g->seat[i] = 0;
    for (u32 i = 0; i < n; i++) {
        if (!valid_alloc_args(KOBJ_SPOOR, g->f[i].rights))
            extinction("handle_install_group_locked: invalid rights");
        u16 *seat = group_seat(g, g->f[i].c);
        if (!*seat) *seat = (u16)(i + 1);
        g->peer[i] = -1;
    }

    u32 limit = handle_limit(p, t);
    hidx_t from = 0;
    for (u32 i = 0; i < n; i++) {
        int h = free_number_locked(t, limit, from, &g->need);
        if (h < 0) return h;
        g->f[i].h = h;
        from = h + 1;
    }
    const struct Handle *s;
    for (hidx_t h = 0; (s = handle_next_live(t, &h)) != NULL; h++) {
        u16 first = s->kind == KOBJ_SPOOR ? *group_seat(g, s->obj) : 0;
        if (first) g->peer[first - 1] = h;
    }

    u32 held = 0;
    for (u32 i = 0; i < n; i++) {
        g->enters[i] = false;
        if (*group_seat(g, g->f[i].c) != i + 1 || g->peer[i] >= 0) continue;
        if (t->offering && offered_find_locked(t, g->f[i].c)) continue;
        g->enters[i] = true;
        held += obj_held_pages(KOBJ_SPOOR, g->f[i].c);
    }
    if (!held_charge_locked(p, t, held)) return -T_E_NOMEM;
    claim_kept_locked(t, p, held);

    for (u32 i = 0; i < n; i++) {
        hidx_t *peer = &g->peer[*group_seat(g, g->f[i].c) - 1];
        handle_acquire_obj(KOBJ_SPOOR, g->f[i].c);
        handle_fill_locked(t, g->f[i].h, KOBJ_SPOOR, g->f[i].rights, g->f[i].c, cloexec,
                           /*nowait=*/false, *peer);
        *peer = g->f[i].h;
    }
    return 0;
}

int handle_group_grow(struct Proc *p, const struct handle_group *g) {
    refuse_under_lock();
    return table_grow(p, proc_handles_or_extinct(p), g->need);
}

int handle_held_reserve(struct Proc *p, u32 pages) {
    struct HandleTable *t = proc_handles_or_extinct(p);
    table_lock(t);
    bool room = held_charge_locked(p, t, pages);
    if (room) t->held_loose += pages;
    spin_unlock(&t->lock);
    return room ? 0 : -T_E_NOMEM;
}

void handle_held_unreserve(struct Proc *p, u32 pages) {
    handle_held_gone(proc_handles_or_extinct(p), pages);
}

int handle_held_give(struct Proc *p, struct Spoor *c, u32 pages,
                     int (*give)(struct Spoor *c, void *arg), void *arg) {
    struct HandleTable *t = proc_handles_or_extinct(p);
    table_lock(t);
    // A file with nothing to count is in no ring yet, so its slots are looked for.
    int mine = 0;
    const struct Handle *s;
    for (hidx_t i = 0; (s = handle_next_live(t, &i)) != NULL; i++)
        if (s->obj == c) mine++;
    int rc = !mine ? -T_E_BADF
           : __atomic_load_n(&c->fd_refs, __ATOMIC_ACQUIRE) != mine ? -T_E_BUSY
           : give(c, arg);
    if (rc == 0) {
        if (obj_held_pages(KOBJ_SPOOR, c) != pages)
            extinction("handle_held_give: the file was given another size than was counted");
        claim_kept_locked(t, p, pages);
        t->held_loose -= pages;
        hidx_t peer = -1;
        for (hidx_t i = 0; (s = handle_next_live(t, &i)) != NULL; i++) {
            if (s->obj != c) continue;
            ring_join_locked(t, i, peer);
            peer = i;
        }
    }
    spin_unlock(&t->lock);
    return rc;
}

#ifdef KERNEL_TESTS
u64 handle_table_installs(struct Proc *p) {
    struct HandleTable *t = proc_handles_or_extinct(p);
    table_lock(t);
    u64 n = t->installs;
    spin_unlock(&t->lock);
    return n;
}

u32 handle_held_pages(struct Proc *p) {
    struct HandleTable *t = proc_handles_or_extinct(p);
    table_lock(t);
    u32 held = t->held_pages;
    spin_unlock(&t->lock);
    return held;
}

u32 handle_held_recount(struct Proc *p) {
    struct HandleTable *t = proc_handles_or_extinct(p);
    table_lock(t);
    u32  held = 0;
    bool sound = true;
    const struct Handle *s, *o;
    for (hidx_t i = 0; (s = handle_next_live(t, &i)) != NULL; i++) {
        u32    ring = 0, named = 0;
        bool   first = true;
        hidx_t j = i;
        do {
            const struct Handle *q = live_at(t, j);
            const struct Handle *n = q ? live_at(t, q->next) : NULL;
            sound = sound && n && q->obj == s->obj && n->prev == j;
            j = q ? q->next : i;
        } while (sound && j != i && ++ring < HANDLE_NUMBER_MAX);
        u32 pages = obj_held_pages(s->kind, s->obj);
        if (!pages) continue;
        for (hidx_t k = 0; (o = handle_next_live(t, &k)) != NULL; k++) {
            if (o->obj != s->obj) continue;
            named++;
            if (k < i) first = false;
        }
        sound = sound && named == ring + 1;
        if (first) held += pages;
    }
    u32 offering = 0;
    for (u32 b = 0; b < HANDLE_OFFERED_BUCKETS; b++) {
        for (const struct offered *e = t->offered[b]; e; e = e->next) {
            bool slot = false;
            for (hidx_t k = 0; !slot && (o = handle_next_live(t, &k)) != NULL; k++)
                slot = o->obj == e->c;
            sound = sound && e->loose == !slot;
            offering += e->refs;
            if (e->loose) held += obj_held_pages(KOBJ_SPOOR, e->c);
        }
    }
    sound = sound && offering == t->offering;
    spin_unlock(&t->lock);
    return sound ? held : ~0u;
}

bool handle_is_reserved(struct Proc *p, hidx_t h) {
    struct HandleTable *t = proc_handles_or_extinct(p);
    table_lock(t);
    const struct Handle *s = slot_at(t, h);
    bool r = s && s->magic == HANDLE_RESERVED;
    spin_unlock(&t->lock);
    return r;
}
#endif // KERNEL_TESTS

bool handle_locked_unless_reserved(struct Proc *p, hidx_t h,
                                   void (*fn)(void *), void *arg) {
    struct HandleTable *t = proc_handles_or_extinct(p);
    table_lock(t);
    const struct Handle *s = slot_at(t, h);
    bool run = !s || s->magic != HANDLE_RESERVED;
    if (run) fn(arg);
    spin_unlock(&t->lock);
    return run;
}

void handle_unreserve(struct Proc *p, hidx_t h) {
    struct HandleTable *t = proc_handles_or_extinct(p);
    table_lock(t);
    (void)reserved_slot_locked(t, h, "handle_unreserve: slot not reserved");
    slot_vacate_locked(t, h);
    spin_unlock(&t->lock);
}

// handle_close, handle_close_report and handle_close_obj: the slot is vacated
// only while it still names (kind, obj) when `obj` is non-NULL, decided in the
// same hold as the vacate; *close_rc is what the object's last close reported.
static int handle_close_matching(struct Proc *p, hidx_t h, enum kobj_kind kind,
                                 const void *obj, int *close_rc, bool heard) {
    struct HandleTable *t = proc_handles_or_extinct(p);

    *close_rc = 0;

    // #844: capture + zero the slot UNDER the table lock; run the per-kind
    // release (which may sleep -- spoor_clunk's Dev close hook, SrvConn
    // teardown) OUTSIDE the lock. A concurrent handle_get either observes the
    // live slot (and takes its OWN ref before this release) or the zeroed slot
    // (and fails) -- never a torn read, never a freed obj under a live ref.
    table_lock(t);
    struct Handle *slot = live_at(t, h);
    if (!slot || (obj && (slot->kind != kind || slot->obj != obj))) {
        spin_unlock(&t->lock);
        return -1;
    }
    enum kobj_kind  gone_kind = slot->kind;
    void           *gone_obj  = slot->obj;
    struct held_out out       = held_leave_locked(t, h);
    slot_vacate_locked(t, h);
    spin_unlock(&t->lock);

    *close_rc = handle_fd_left(t, gone_kind, gone_obj, heard, out);
    return 0;
}

int handle_close_report(struct Proc *p, hidx_t h, int *close_rc) {
    return handle_close_matching(p, h, KOBJ_INVALID, NULL, close_rc, /*heard=*/true);
}

VISIBLE_IF_KERNEL_TESTS
int handle_close(struct Proc *p, hidx_t h) {
    int close_rc;
    return handle_close_matching(p, h, KOBJ_INVALID, NULL, &close_rc, /*heard=*/false);
}

int handle_close_obj(struct Proc *p, hidx_t h, enum kobj_kind kind, const void *obj) {
    if (!obj) return -1;
    int close_rc;
    return handle_close_matching(p, h, kind, obj, &close_rc, /*heard=*/false);
}

#ifdef KERNEL_TESTS
// VIVARIUM V-5 (docs/VIVARIUM.md section 5.5.1): swap a live slot's object in
// place. The header carries the rationale + the invariant argument; this body
// is close's capture-under-lock followed by an install into the SAME slot,
// with the outgoing release outside the lock exactly as close does it.
int handle_replace(struct Proc *p, hidx_t h, const void *expect,
                   enum kobj_kind kind, rights_t rights, void *obj) {
    return handle_replace_hooked(p, h, expect, kind, rights, obj, NULL, NULL);
}
#endif // KERNEL_TESTS

int handle_replace_hooked(struct Proc *p, hidx_t h, const void *expect,
                          enum kobj_kind kind, rights_t rights, void *obj,
                          void (*under_lock)(void *arg), void *arg) {
    struct HandleTable *t = proc_handles_or_extinct(p);

    if (!valid_alloc_args(kind, rights))    return -1;

    // The narrow gate (I-5 / I-6, header). Checked BEFORE the lock and before
    // anything is disturbed, so a refusal leaves the caller's reference intact
    // and the table untouched. The outgoing kind is checked under the lock,
    // where it can be read without racing a peer's close.
    if (kind != KOBJ_SPOOR)                 return -1;
    refuse_under_lock();
    struct retainee own = slot_retainee(kind, obj);
    if (!retain(own, p->account))           return -1;

    table_lock(t);
    struct Handle *slot = live_at(t, h);
    // Refuse to replace anything but a Spoor. A hardware slot in particular must not be
    // reachable here: quietly dropping a KObj_MMIO/IRQ/DMA/PCI handle out of a live fd is
    // a lifetime event I-5 gives no path for, and this primitive is not the place to
    // invent one. And only the caller's object: a peer thread may have closed it and put
    // its own file at this number while the caller slept.
    bool ok = slot && slot->kind == KOBJ_SPOOR && slot->obj == expect;
    struct held_in in = { .pages = 0, .peer = -1 };
    if (ok) {
        in = held_in_locked(t, kind, obj, h);
        ok = held_charge_locked(p, t, in.pages);
    }
    if (!ok) {
        spin_unlock(&t->lock);
        struct retain_claim none = retain_name(own, p->account);
        retain_settle(&none);
        return -1;
    }
    claim_kept_locked(t, p, own.pages);
    enum kobj_kind  old_kind = slot->kind;
    void           *old_obj  = slot->obj;
    struct held_out out      = held_leave_locked(t, h);

    // Overwrite in place. The index does not change, which is the entire
    // point -- the guest is holding this number. Rights come from the caller
    // (derived from the incoming object's open mode); the outgoing slot's
    // rights are DISCARDED, never OR'd or inherited.
    //
    // #151: close-on-exec is deliberately NOT touched, and the reason is the
    // same fact that motivates the whole flag living in a per-slot bitmap: it
    // belongs to the DESCRIPTOR, and the descriptor is precisely what survives
    // here. A socket opened SOCK_CLOEXEC and then connect()ed must still be
    // close-on-exec afterwards; clearing it would silently revoke a guarantee
    // the guest obtained before the swap it never asked to observe. Nowait is the
    // handle's only while its file's Dev says so, so it goes with the file.
    slot->kind   = kind;
    slot->rights = rights;
    slot->obj    = obj;
    nowait_set_locked(t, h, false);
    t->installs++;
    ring_join_locked(t, h, in.peer);
    handle_fd_count(kind, obj);
    struct retain_claim spare = claim_spare_locked(t, kind, obj, in);
    if (under_lock) under_lock(arg);
    spin_unlock(&t->lock);

    // May sleep (spoor_clunk's Dev close hook) -- outside the lock, and after
    // the new object is already installed, so the slot is never momentarily
    // empty for a peer thread to allocate into.
    (void)handle_fd_left(t, old_kind, old_obj, /*heard=*/false, out);
    retain_settle(&spare);
    return 0;
}

int handle_get(struct Proc *p, hidx_t h, struct Handle *out) {
    bool nowait;
    return handle_get_nowait(p, h, out, &nowait);
}

int handle_get_nowait(struct Proc *p, hidx_t h, struct Handle *out, bool *nowait) {
    *nowait = false;
    // Zero the snapshot first so every -1 path leaves a clean, put-safe struct
    // (handle_put treats magic != HANDLE_MAGIC as a no-op).
    if (out) {
        out->magic  = 0;
        out->kind   = KOBJ_INVALID;
        out->rights = RIGHT_NONE;
        out->obj    = NULL;
    }
    // Graceful (non-extinct) failure -- matches the old NULL-returning
    // contract. Handle lookups on syscall entry must fail closed on a bad fd /
    // bad Proc, never extinct.
    if (!out) return -1;
    if (!p || p->magic != PROC_MAGIC || !p->handles) return -1;

    struct HandleTable *t = p->handles;
    table_lock(t);
    struct Handle *slot = live_at(t, h);
    if (!slot) {
        spin_unlock(&t->lock);
        return -1;
    }
    // Bump the obj refcount UNDER the lock (non-blocking) so the snapshot's obj
    // outlives the lock release + any concurrent handle_close; then copy the
    // snapshot by value. The caller drops this borrowed ref via handle_put.
    handle_acquire_obj(slot->kind, slot->obj);
    *out    = *slot;
    *nowait = nowait_get_locked(t, h);
    spin_unlock(&t->lock);
    return 0;
}

void handle_put(struct Handle *h) {
    if (!h) return;
    if (h->magic != HANDLE_MAGIC) return;   // zeroed / already-put / failed-get
    handle_release_obj(h->kind, h->obj);
    // Zero the snapshot so a double handle_put is a no-op.
    h->magic  = 0;
    h->kind   = KOBJ_INVALID;
    h->rights = RIGHT_NONE;
    h->obj    = NULL;
}

// May a SECOND handle be made to name this slot's object? Every caller creates
// exactly that -- `handle_dup` a second slot in the SAME table, the LINEAGE
// L-3c fork copy and a spawn's endowment a slot in a NEW Proc's table -- so all
// ask the identical question and must not answer it differently. That is why this
// is one predicate rather than three lists: a kind admitted here is admitted to
// all, and a kind added to `enum kobj_kind` is refused by all until someone
// deliberately classifies it.
//
// Caller holds the slot's table lock (the fields are read, not copied first).
static bool handle_slot_may_alias(const struct Handle *s) {
    // P4-Ib NoHwDup + P5-corvus-srv NoSrvDup: forbidden for every
    // NON-transferable kind. Maps to specs/handles.tla's HandleDup
    // precondition `h.kobj \in TxKObjs` -- the runtime guard is its exact
    // negation, `!kobj_kind_is_transferable`.
    //   - Hardware (MMIO / IRQ / DMA / Interrupt / PCI): drivers hold exactly
    //     one handle per hw resource -- extends I-5 to "non-duplicable at all",
    //     and across a fork that is I-5 proper (the handle is pinned to the
    //     Proc that created it; a child is a different Proc).
    //   - Srv: exactly one connection Spoor per Proc (CORVUS-DESIGN.md section 6.2).
    //   - Loom: a ring is pinned to the Proc whose handle table its REGISTERED
    //     handles index, so a copy would name the wrong table (Loom-2a).
    if (!kobj_kind_is_transferable(s->kind)) return false;

    // stalk-3b-beta NoSrvSpoorDup: a devsrv Spoor (dc='s' -- a /srv root, a
    // service-ref, or a CONNECTION endpoint) is pinned to its Proc; a second
    // handle naming the one connection would blur the SO_PEERCRED origin
    // (handles.tla SrvHandlesAtOrigin) and double-drive the SrvConn /
    // registry-ref lifecycle at close. dev9p roots (dc='9') stay dup-able.
    if (s->kind == KOBJ_SPOOR && s->obj && ((struct Spoor *)s->obj)->dc == 's')
        return false;

    return true;
}

void handle_snapshot_spoor(struct Handle *out, struct Spoor *sp) {
    handle_acquire_obj(KOBJ_SPOOR, sp);
    out->magic  = HANDLE_MAGIC;
    out->kind   = KOBJ_SPOOR;
    out->rights = RIGHT_READ;
    out->obj    = sp;
}

static void ring_seen(struct HandleTable *t, hidx_t h, bool seen) {
    hidx_t i = h;
    do {
        slot_bit_set(block_at(t, (u32)i / HANDLE_BLOCK_SLOTS)->seen, i, seen);
        i = slot_at(t, i)->next;
    } while (i != h);
}

// A table that nobody else can reach yet names files it has no claim on: one for each, on
// p's account. False, with none taken and the table still without an account, for want
// of memory. Nothing else in a new table is claimed, because only a file crosses.
static bool table_claim(struct Proc *p, struct HandleTable *t) {
    bool ok = true;
    u64 pages = 0;
    struct Handle *s;
    for (hidx_t h = 0; ok && (s = handle_next_live(t, &h)) != NULL; h++) {
        struct retainee r = slot_retainee(s->kind, s->obj);
        if (!r.pages || slot_bit(block_at(t, (u32)h / HANDLE_BLOCK_SLOTS)->seen, h)) continue;
        ok = retain(r, p->account);
        if (!ok) break;
        pages += r.pages;
        ring_seen(t, h, true);
    }
    for (hidx_t h = 0; pages && (s = handle_next_live(t, &h)) != NULL; h++) {
        if (!slot_bit(block_at(t, (u32)h / HANDLE_BLOCK_SLOTS)->seen, h)) continue;
        ring_seen(t, h, false);
        if (ok) continue;
        struct retain_claim c = retain_name(slot_retainee(s->kind, s->obj), p->account);
        retain_settle(&c);
    }
    if (ok) claim_kept_locked(t, p, pages);
    return ok;
}

#ifdef KERNEL_TESTS
// LINEAGE L-3c: copy `src`'s handle table into `dst`, PRESERVING slot indices.
// The header carries the contract; this body is `handle_dup`'s capture-acquire-
// install repeated per slot, with two differences that are the whole of it:
// the install goes to a FIXED index rather than the first free one (POSIX: the
// child's fd N is the parent's fd N, so a skipped slot must leave a hole, never
// renumber the ones after it), and the rights are carried VERBATIM rather than
// narrowed by a caller-supplied ceiling.
int handle_table_copy_into(struct Proc *dst, struct Proc *src) {
    return handle_table_copy_into_hooked(dst, src, NULL, NULL);
}
#endif // KERNEL_TESTS

int handle_table_copy_into_hooked(struct Proc *dst, struct Proc *src,
                                  void (*under_src_lock)(void *arg), void *arg) {
    struct HandleTable *dt = proc_handles_or_extinct(dst);
    struct HandleTable *st = proc_handles_or_extinct(src);
    // Not merely unexpected -- the two-lock hold below would deadlock on
    // itself, and a table cannot meaningfully be copied onto itself.
    if (dt == st) extinction("handle_table_copy_into: src and dst share a table");
    refuse_under_lock();
    int copied = 0;

    // The child gets every block the parent has a number in, before anything is
    // copied. The look that finds none missing and the copy share one hold of the
    // source lock, so nothing the parent opens in between is lost. Nobody else can
    // reach dt yet, so its blocks are read here without its lock.
    for (;;) {
        u32 need = 0;
        table_lock(st);
        for (u32 b = 1; b < st->nblocks && !need; b++) {
            const struct HandleBlock *k = block_at(st, b);
            if (k && k->taken && !block_at(dt, b)) need = b;
        }
        if (!need) break;
        spin_unlock(&st->lock);
        int rc = table_grow(dst, dt, need);
        if (rc != 0) return rc;
    }

    // Lock order: SOURCE then DESTINATION. No cycle is possible because this and
    // handle_table_endow are the only two-table operations, and because `dst` is a Proc
    // rfork_internal has allocated but not yet linked into its parent's
    // children list -- nothing else can reach it to take its lock at all. The
    // destination lock is therefore uncontended by construction; it is taken
    // anyway so this stays correct if publication ever moves earlier.
    //
    // Holding the source lock across the WHOLE walk is what makes the child's
    // table a coherent snapshot: a peer thread of a multi-threaded parent
    // cannot close fd 3 and open a different object at 3 midway through
    // (the #844 shared-table hazard).
    table_lock(dt);
    const struct Handle *s;
    u32 holes = 0;
    for (hidx_t i = 0; (s = handle_next_live(st, &i)) != NULL; i++) {
        if (!handle_slot_may_alias(s)) {
            // The child does not pay for a hole. No second slot names the file: a dup
            // refuses it too.
            holes += obj_held_pages(s->kind, s->obj);
            continue;
        }
        struct Handle *d = slot_at(dt, i);
        if (d->magic != 0)
            extinction("handle_table_copy_into: destination slot not free");

        // The copy is a NEW reference; the child's own close (or its
        // handle_table_free at death) releases it. Non-blocking under the lock,
        // exactly as handle_dup does it.
        handle_acquire_obj(s->kind, s->obj);
        // Rights VERBATIM. I-6 requires rights to be non-increasing across a
        // dup/transfer/endow, and equal satisfies that -- POSIX fork gives the
        // child the same access the parent had, and narrowing here would make
        // an inherited fd silently less capable than the one it was forked from.
        //
        // Fork PRESERVES close-on-exec -- POSIX, and the only reading that
        // makes the flag usable. A shell sets it on a bookkeeping fd once and
        // then forks per command; clearing it here would leak that fd into every
        // child, which is the exact thing it was set to prevent. (Linux keeps it
        // for the same reason: dup_fd copies the close_on_exec bitmap.) Nowait starts
        // as the parent's stands and is the child's own from here.
        handle_fill_locked(dt, i, s->kind, s->rights, s->obj,
                           cloexec_get_locked(st, i), nowait_get_locked(st, i), -1);
        // The same numbers name the same objects, so the rings are the same: a
        // ring is copied whole or not at all, its object deciding.
        d->next = s->next;
        d->prev = s->prev;
        copied++;
    }
    // The child pays for what its slots name, as the parent does, and not for what
    // the parent is still releasing. It cannot be too much: rfork gave the child
    // the parent's budget and identity, so its limit too.
    dt->held_pages += st->held_pages - st->held_loose - holes;
    // Side-table snapshots ride the same hold (see the header): whatever the
    // hook copies is coherent with the slots above, because no peer could
    // have changed a slot since the walk began.
    if (under_src_lock) under_src_lock(arg);
    spin_unlock(&dt->lock);
    spin_unlock(&st->lock);

    return table_claim(dst, dt) ? copied : -T_E_NOMEM;
}

// The number below i that gives the child the same file, or -1. Under st's lock.
static hidx_t endowed_before(const struct HandleTable *st, const struct handle_endowment *e,
                             u32 i) {
    for (u32 j = 0; j < i; j++)
        if (slot_at(st, (hidx_t)e->fds[j])->obj == slot_at(st, (hidx_t)e->fds[i])->obj)
            return (hidx_t)j;
    return -1;
}

// Locks as in the copy above. One hold covers the asking and the installing, so what
// was judged is what the child gets.
int handle_table_endow(struct Proc *child, const struct handle_endowment *e) {
    struct HandleTable *dt = proc_handles_or_extinct(child);
    struct HandleTable *st = proc_handles_or_extinct(e->from);
    if (dt == st) extinction("handle_table_endow: a table cannot endow itself");
    // The first block is there from birth, so the child's table never has to grow here.
    if (e->n > HANDLE_BLOCK_SLOTS) extinction("handle_table_endow: more files than one block");
    refuse_under_lock();

    int rc   = 0;
    u32 held = 0;
    table_lock(st);
    table_lock(dt);
    for (u32 i = 0; i < e->n && rc == 0; i++) {
        const struct Handle *s = handle_slot_locked(st, (hidx_t)e->fds[i]);
        if (!s || s->kind != KOBJ_SPOOR) rc = -1;
        else if (!handle_slot_may_alias(s)) rc = -T_E_OPNOTSUPP;
        else if (endowed_before(st, e, i) < 0) held += obj_held_pages(s->kind, s->obj);
    }
    if (rc == 0 && held > e->limit) rc = -T_E_NOMEM;
    for (u32 i = 0; i < e->n && rc == 0; i++) {
        const struct Handle *s = slot_at(st, (hidx_t)e->fds[i]);
        if (slot_at(dt, (hidx_t)i)->magic != 0)
            extinction("handle_table_endow: the child has files already");
        handle_acquire_obj(s->kind, s->obj);
        handle_fill_locked(dt, (hidx_t)i, s->kind, s->rights, s->obj, /*cloexec=*/false,
                           /*nowait=*/false,
                           obj_held_pages(s->kind, s->obj) ? endowed_before(st, e, i) : -1);
    }
    if (rc == 0) dt->held_pages += held;
    spin_unlock(&dt->lock);
    spin_unlock(&st->lock);
    if (rc == 0 && !table_claim(child, dt)) rc = -T_E_NOMEM;
    return rc;
}

// #151: the shared body of handle_dup (rights-reducing, first free slot, flag
// clear) and handle_dup_posix (rights verbatim, lowest slot >= min_idx, flag as
// asked). The three differences are parameters; everything else -- the
// non-transferable refusal, the devsrv-Spoor refusal, the one-lock-hold TOCTOU
// discipline, the rollback -- is identical and must stay that way, because both
// create a second handle naming one object and so face the same hazards.
// `into` >= 0 fills that reservation instead of scanning from min_idx; a
// refusal then leaves the reservation in place for the caller to return.
//
// The object's reference is taken only once there is a number for it, so no
// refusal has one to give back. A number whose block does not exist is made with
// the lock dropped, and then everything is asked again: the source may be gone.
//
// B-3b: the reason for a refusal is decided HERE, under the lock that decided
// it -- -T_E_BADF (no such source), -T_E_INVAL (min_idx out of range),
// -T_E_ACCES (a kind or rights the dup may not copy), -T_E_MFILE (no free slot
// at or above min_idx), -T_E_NOMEM (one could not be made) -- so no caller has to
// re-query a slot to tell them
// apart (a re-query races a peer's close or reuse). The flat-error wrappers
// below keep their -1 contract. A closed source outranks a bad minimum, as
// Linux's fcntl looks the descriptor up before it reads the argument.
static int handle_dup_common(struct Proc *p, hidx_t h, rights_t new_rights,
                             bool inherit_rights, hidx_t min_idx,
                             bool cloexec, hidx_t into) {
    struct HandleTable *t = proc_handles_or_extinct(p);
    if (into < 0) refuse_under_lock();
    u32 limit = handle_limit(p, t);

again:
    // #844: validate the parent + acquire the child's ref + install the child
    // slot under ONE table-lock hold, so a concurrent handle_close of the
    // parent cannot slip between the lookup and the dup (the old code called
    // handle_get then handle_alloc -- two separate lock acquisitions with a
    // TOCTOU window). handle_acquire_obj is non-blocking (atomic / per-Burrow-
    // lock bump).
    table_lock(t);
    struct Handle *parent = live_at(t, h);
    if (!parent) {
        spin_unlock(&t->lock);
        return -T_E_BADF;
    }
    if (into < 0 && (min_idx < 0 || (u32)min_idx >= limit)) {
        spin_unlock(&t->lock);
        return -T_E_INVAL;
    }

    // P4-Ib NoHwDup + P5-corvus-srv NoSrvDup: dup is forbidden for every
    // NON-transferable kind. Maps to specs/handles.tla's HandleDup
    // precondition `h.kobj \in TxKObjs` — the runtime guard is its exact
    // negation, `!kobj_kind_is_transferable`.
    //   - Hardware (MMIO / IRQ / DMA / Interrupt): drivers hold exactly one
    //     handle per hw resource — extends I-5 to "non-duplicable at all".
    //   - Srv: exactly one connection Spoor per Proc (CORVUS-DESIGN.md §6.2).
    if (!kobj_kind_is_transferable(parent->kind)) {
        spin_unlock(&t->lock);
        return -T_E_ACCES;
    }

    // stalk-3b-β NoSrvSpoorDup: a devsrv Spoor (dc='s' -- a /srv root, a
    // service-ref, or a CONNECTION endpoint) is pinned to its Proc; a second
    // handle naming the one connection would blur the SO_PEERCRED origin
    // (handles.tla SrvHandlesAtOrigin) and double-drive the SrvConn /
    // registry-ref lifecycle at close. dev9p roots (dc='9') stay dup-able.
    if (parent->kind == KOBJ_SPOOR && parent->obj &&
        ((struct Spoor *)parent->obj)->dc == 's') {
        spin_unlock(&t->lock);
        return -T_E_ACCES;
    }

    // #151: POSIX dup gives the new descriptor the SAME access as the old, so
    // the inherit form reads the rights here, under the one lock hold, rather
    // than making the caller do a handle_get first -- which would be the TOCTOU
    // this whole function is shaped to avoid. Equal rights satisfy I-6's
    // non-increasing requirement, exactly as handle_table_copy_into's verbatim
    // carry does.
    if (inherit_rights) new_rights = parent->rights;

    // Rights monotonic reduction: new_rights MUST be a subset of
    // parent->rights (specs/handles.tla RightsCeiling; rejects the
    // BuggyDupElevate counterexample). The inherit form passes it trivially,
    // and is deliberately NOT routed around the check -- a future change to
    // where `new_rights` comes from should still have to clear this bar.
    if ((new_rights & parent->rights) != new_rights) {
        spin_unlock(&t->lock);
        return -T_E_ACCES;
    }
    if (!valid_alloc_args(parent->kind, new_rights)) {
        spin_unlock(&t->lock);
        return -T_E_ACCES;
    }

    hidx_t child = into;
    if (into >= 0) {
        (void)reserved_slot_locked(t, into, "handle_dup_into_reserved: slot not reserved");
    } else {
        u32 need = 0;
        child = free_number_locked(t, limit, min_idx, &need);
        if (child < 0) {
            spin_unlock(&t->lock);
            if (child != -T_E_AGAIN) return child;
            int rc = table_grow(p, t, need);
            if (rc != 0) return rc;
            goto again;
        }
    }
    // The dup'd handle is a NEW reference; its eventual handle_close releases
    // it. Acquire under the lock (non-blocking).
    handle_acquire_obj(parent->kind, parent->obj);
    handle_fill_locked(t, child, parent->kind, new_rights, parent->obj, cloexec,
                       nowait_get_locked(t, h), h);
    lock_walks_note_locked(t, h, child, parent->kind, parent->obj);
    spin_unlock(&t->lock);
    return child;
}

hidx_t handle_dup(struct Proc *p, hidx_t h, rights_t new_rights) {
    int r = handle_dup_common(p, h, new_rights, /*inherit_rights=*/false,
                              /*min_idx=*/0, /*cloexec=*/false, /*into=*/-1);
    if (r == -T_E_MFILE || r == -T_E_NOMEM) return r;
    return r < 0 ? -1 : (hidx_t)r;
}

int handle_dup_posix_checked(struct Proc *p, hidx_t h, hidx_t min_idx,
                             bool cloexec) {
    return handle_dup_common(p, h, RIGHT_NONE, /*inherit_rights=*/true,
                             min_idx, cloexec, /*into=*/-1);
}

#ifdef KERNEL_TESTS
hidx_t handle_dup_posix(struct Proc *p, hidx_t h, hidx_t min_idx, bool cloexec) {
    int r = handle_dup_posix_checked(p, h, min_idx, cloexec);
    return r < 0 ? -1 : (hidx_t)r;
}
#endif // KERNEL_TESTS

int handle_dup_into_reserved(struct Proc *p, hidx_t src, hidx_t h, bool cloexec) {
    if (h < 0) extinction("handle_dup_into_reserved: slot not reserved");
    int r = handle_dup_common(p, src, RIGHT_NONE, /*inherit_rights=*/true,
                              /*min_idx=*/0, cloexec, h);
    return r < 0 ? r : 0;
}

static bool slot_is_file_locked(const struct Handle *slot, const struct file_ident *want) {
    if (!slot || slot->magic != HANDLE_MAGIC || slot->kind != KOBJ_SPOOR || !slot->obj)
        return false;
    struct Spoor *s = (struct Spoor *)slot->obj;
    // SYS_FSTAT marks the console's path (cons_stat_native_fill), and no other file's.
    u64 told = s->qid.path | (spoor_is_console(s) ? CONS_STAT_QID_FLAG : 0);
    return s->devno == want->devno && told == want->qid_path;
}

// #157: dup onto a SPECIFIC index. The header carries the contract and why this
// is not close-then-dup; the body is handle_dup_common's capture-and-acquire
// followed by handle_replace's install-then-release-outside-the-lock, with the
// install going to a caller-named slot that may be free.
//
// A MOVE is the same call with the source slot vacated in the same hold. The
// object keeps one descriptor, so nothing is acquired, its count of descriptors
// stands, and the alias gate has nothing to refuse: it forbids a second handle.
//
// `want` (NULL: whatever stands there) is asked before anything is taken or made.
static int handle_to_checked(struct Proc *p, hidx_t old, hidx_t new_h, bool cloexec,
                             bool move, const struct file_ident *want) {
    struct HandleTable *t = proc_handles_or_extinct(p);
    refuse_under_lock();
    if (new_h < 0 || (u32)new_h >= handle_limit(p, t)) return -T_E_BADF;
    // Defence in depth: the caller returns EINVAL for this. Serving it here
    // would be nearly harmless for a dup (acquire, capture the same slot, install
    // the same values, release -- net zero) EXCEPT that it would set cloexec on a
    // descriptor POSIX says dup2 returns untouched; a move would vacate the slot it
    // had just filled. Refusing is one line.
    if (old == new_h) return -T_E_INVAL;

again:
    table_lock(t);
    struct Handle *src = live_at(t, old);
    if (!src) {
        spin_unlock(&t->lock);
        return -T_E_BADF;
    }
    // The SAME predicate handle_dup and the fork copy use -- all three create a
    // second handle naming one object, so all three must answer identically.
    if (!move && !handle_slot_may_alias(src)) {
        spin_unlock(&t->lock);
        return -T_E_ACCES;
    }

    struct Handle *dst = slot_at(t, new_h);
    if (want && !slot_is_file_locked(dst, want)) {
        spin_unlock(&t->lock);
        return -T_E_STALE;
    }

    // The target's block is made with the lock dropped, and then the source is
    // looked up again: a peer may have closed it.
    if (!dst) {
        spin_unlock(&t->lock);
        int rc = table_grow(p, t, (u32)new_h / HANDLE_BLOCK_SLOTS);
        if (rc != 0) return rc;
        goto again;
    }

    // Another call's number in flight: Linux's dup2/dup3 answer EBUSY here.
    // Taking the slot would let that call's install overwrite this dup.
    if (dst->magic == HANDLE_RESERVED) {
        spin_unlock(&t->lock);
        return -T_E_BUSY;
    }

    enum kobj_kind kind   = src->kind;
    rights_t       rights = src->rights;    // VERBATIM (POSIX; I-6 non-increasing)
    void          *obj    = src->obj;

    // The new descriptor is a NEW reference; its eventual close releases it.
    // Non-blocking under the lock, exactly as handle_dup does it. Neither a dup nor a
    // move adds to the held count: `old` names the object already.
    if (!move) handle_acquire_obj(kind, obj);

    // Capture the outgoing occupant BEFORE overwriting. `had` is what decides
    // both the release below and the counter arithmetic: a dup3 onto a LIVE
    // slot destroys one descriptor and creates one, so the live count
    // (allocated - freed) must be unchanged; onto a FREE slot it creates one.
    // A move creates none.
    bool            had      = (dst->magic == HANDLE_MAGIC);
    enum kobj_kind  old_kind = had ? dst->kind : KOBJ_INVALID;
    void           *old_obj  = had ? dst->obj  : NULL;
    struct held_out out      = { 0, NULL };
    if (had) out = held_leave_locked(t, new_h);

    // Close-on-exec is what the caller asked (dup3's O_CLOEXEC), whatever `old`
    // or the outgoing descriptor carried: POSIX is explicit that dup2 clears it.
    // Nowait is copied: both numbers are this holder's, and dup keeps O_NONBLOCK.
    const bool nowait = nowait_get_locked(t, old);
    if (move) {
        // new_h names the file before old leaves it, so that ends no offer and gives
        // no page back.
        slot_name_locked(t, new_h, kind, rights, obj, cloexec, nowait, old);
        (void)held_leave_locked(t, old);
        slot_clear_locked(t, old);
    } else {
        handle_fill_locked(t, new_h, kind, rights, obj, cloexec, nowait, old);
    }
    if (had) __atomic_fetch_add(&g_handle_freed, 1, __ATOMIC_RELAXED);
    lock_walks_note_locked(t, old, new_h, kind, obj);
    spin_unlock(&t->lock);

    // May sleep (spoor_clunk's Dev close hook) -- outside the lock, and AFTER
    // the new object is installed, so the slot is never momentarily empty for a
    // peer thread to allocate into. handle_replace does it in this order for
    // the same reason.
    if (had) (void)handle_fd_left(t, old_kind, old_obj, /*heard=*/false, out);
    return new_h;
}

int handle_dup_to_checked(struct Proc *p, hidx_t old, hidx_t new_h, bool cloexec) {
    return handle_to_checked(p, old, new_h, cloexec, /*move=*/false, NULL);
}

int handle_move_to(struct Proc *p, hidx_t old, hidx_t new_h, bool cloexec) {
    return handle_to_checked(p, old, new_h, cloexec, /*move=*/true, NULL);
}

int handle_replace_expected(struct Proc *p, hidx_t old, hidx_t new_h, bool cloexec,
                            bool move, const struct file_ident *want) {
    return handle_to_checked(p, old, new_h, cloexec, move, want);
}

// Preserve the historical flat-error contract for existing Vivarium callers, with the
// two refusals they answer differently kept apart.
hidx_t handle_dup_to(struct Proc *p, hidx_t old, hidx_t new_h, bool cloexec) {
    int ret = handle_dup_to_checked(p, old, new_h, cloexec);
    if (ret == -T_E_BUSY) return HANDLE_DUP_TO_BUSY;
    if (ret == -T_E_NOMEM) return ret;
    return ret < 0 ? -1 : (hidx_t)ret;
}

int handle_set_cloexec(struct Proc *p, hidx_t h, bool on) {
    struct HandleTable *t = proc_handles_or_extinct(p);
    table_lock(t);
    // The slot must be LIVE: a flag set on a free number would be a promise about
    // an fd that does not exist.
    bool live = live_at(t, h) != NULL;
    if (live) cloexec_set_locked(t, h, on);
    spin_unlock(&t->lock);
    return live ? 0 : -1;
}

int handle_get_cloexec(struct Proc *p, hidx_t h) {
    struct HandleTable *t = proc_handles_or_extinct(p);
    table_lock(t);
    int on = !live_at(t, h) ? -1 : cloexec_get_locked(t, h) ? 1 : 0;
    spin_unlock(&t->lock);
    return on;
}

// The /srv listener that slot names, with a hold on its registry (handle_release_obj),
// or NULL. Its flag stands under the registry's lock, which is taken with this table's
// given back.
static struct SrvService *listener_hold_locked(const struct Handle *slot) {
    if (slot->kind != KOBJ_SRV || !slot->obj ||
        *(const u64 *)slot->obj != SRV_SERVICE_MAGIC) return NULL;
    handle_acquire_obj(slot->kind, slot->obj);
    return (struct SrvService *)slot->obj;
}

static bool listener_nowait(struct Proc *p, struct SrvService *svc) {
    bool on = srv_listener_nowait(svc, proc_stripes(p));
    (void)handle_release_obj(KOBJ_SRV, svc);
    return on;
}

// #91-follow (git-stash / non-blocking pipes): O_NONBLOCK is a per-open-file
// (per-Spoor) status flag -- CNONBLOCK on the Spoor -- unlike FD_CLOEXEC, which
// is per-fd (the cloexec bitmap above). handle_set_nonblock sets/clears it on
// the fd's Spoor, or on a /srv listener, which is no Spoor and keeps it itself
// (vote 222). Any other KObj is a no-op SUCCESS: Linux permits F_SETFL on any fd. The table lock pins the slot -- and thus the Spoor ref -- across the
// mutation, which is a LIFETIME guarantee only (a concurrent close needs the
// same lock to clear the slot, so the Spoor cannot be freed under us). It does
// NOT serialize the RMW against other writers: fork SHARES the Spoor with a peer
// Proc (its table has a different lock), and CDEBUGOWNER is RMW'd from
// g_proc_table_lock -- so the flag word is touched from multiple lock domains
// and the mutation MUST be atomic (spoor_flag_set/clear), never a plain `|=`
// under one domain's lock, or a concurrent set from another domain lost-updates.
//
// A file whose Dev has read_now keeps the flag per handle instead (Dev.read_now says
// why): the table's nowait bit, which this lock alone covers.
int handle_set_nonblock(struct Proc *p, hidx_t h, bool on) {
    struct HandleTable *t = proc_handles_or_extinct(p);
    table_lock(t);
    const struct Handle *slot = live_at(t, h);
    if (!slot) {
        spin_unlock(&t->lock);
        return -1;
    }
    if (slot->kind == KOBJ_SPOOR && slot->obj) {
        struct Spoor *s = (struct Spoor *)slot->obj;
        if (nowait_is_the_handles(s)) nowait_set_locked(t, h, on);
        else if (on)                  spoor_flag_set(s, CNONBLOCK);
        else                          spoor_flag_clear(s, CNONBLOCK);
    }
    struct SrvService *svc = listener_hold_locked(slot);
    spin_unlock(&t->lock);
    if (svc) {
        srv_listener_set_nowait(svc, proc_stripes(p), on);
        (void)handle_release_obj(KOBJ_SRV, svc);
    }
    return 0;
}

// Does a call through slot h, which names s, wait? The Spoor's word is RMW'd from
// other lock domains (handle_set_nonblock), so it is read atomically even here.
static bool nonblock_locked(const struct HandleTable *t, hidx_t h, struct Spoor *s) {
    if (nowait_is_the_handles(s)) return nowait_get_locked(t, h);
    return (spoor_flag_get(s) & CNONBLOCK) != 0;
}

// #91-follow: read the fd's open-file status for F_GETFL. Writes the Spoor's
// native omode masked to its access mode (s->mode & 3 -- OREAD/OWRITE/ORDWR,
// which the Plan 9 encoding shares byte-for-byte with Linux O_RDONLY/WRONLY/
// RDWR) to *omode_out, and the CNONBLOCK bit to *nonblock_out. A non-Spoor fd
// reports omode 0 + nonblock false. Returns 0, or -1 for a bad/closed fd.
int handle_get_status_flags(struct Proc *p, hidx_t h,
                            int *omode_out, bool *nonblock_out) {
    if (omode_out)    *omode_out    = 0;
    if (nonblock_out) *nonblock_out = false;

    struct HandleTable *t = proc_handles_or_extinct(p);
    table_lock(t);
    const struct Handle *slot = live_at(t, h);
    if (!slot) {
        spin_unlock(&t->lock);
        return -1;
    }
    if (slot->kind == KOBJ_SPOOR && slot->obj) {
        struct Spoor *s = (struct Spoor *)slot->obj;
        if (omode_out)    *omode_out    = s->mode & 3;   // mode is open-time, plain
        if (nonblock_out) *nonblock_out = nonblock_locked(t, h, s);
    }
    struct SrvService *svc = listener_hold_locked(slot);
    spin_unlock(&t->lock);
    if (svc) {
        bool on = listener_nowait(p, svc);
        if (omode_out)    *omode_out    = 2;             // a socket is open both ways
        if (nonblock_out) *nonblock_out = on;
    }
    return 0;
}

int handle_get_status(struct Proc *p, hidx_t h, struct handle_status *out) {
    out->cloexec  = false;
    out->omode    = 0;
    out->nonblock = false;

    struct HandleTable *t = proc_handles_or_extinct(p);
    table_lock(t);
    const struct Handle *slot = live_at(t, h);
    if (!slot) {
        spin_unlock(&t->lock);
        return -1;
    }
    out->cloexec = cloexec_get_locked(t, h);
    if (slot->kind == KOBJ_SPOOR && slot->obj) {
        struct Spoor *s = (struct Spoor *)slot->obj;
        out->omode    = (u32)s->mode;                        // open-time, plain
        out->nonblock = nonblock_locked(t, h, s);
    }
    struct SrvService *svc = listener_hold_locked(slot);
    spin_unlock(&t->lock);
    if (svc) {
        out->omode    = 2;                                   // a socket is open both ways
        out->nonblock = listener_nowait(p, svc);
    }
    return 0;
}

int handle_close_on_exec(struct Proc *p) {
    struct HandleTable *t = proc_handles_or_extinct(p);

    // A block at a time: take its bits and clear them in one lock hold, then close
    // outside. Two properties come from doing it in that order rather than testing
    // and closing slot by slot:
    //
    //   - the closes may SLEEP (a Spoor's Dev close hook sends a 9P Tclunk), so
    //     they cannot happen under the lock at all;
    //   - having cleared the bits first, nothing can read them again and try to
    //     close the same slot twice, whatever a future caller does.
    //
    // The snapshot cannot go stale in the only caller that exists: execve
    // runs this only once it is the Proc's sole thread (proc_exec_claim,
    // re-checked inside proc_exec_replace), so no peer is running to open or
    // close anything while this walks, and no block is added behind it. The
    // clear-first form does not DEPEND on that, which is the point of writing it
    // this way.
    int closed = 0;
    for (u32 b = 0;; b++) {
        u64 pending[HANDLE_BLOCK_SLOTS / 64] = { 0 };
        table_lock(t);
        bool past = b >= t->nblocks;
        struct HandleBlock *k = past ? NULL : block_at(t, b);
        for (u32 i = 0; k && k->taken && i < HANDLE_BLOCK_SLOTS; i++) {
            // A private ring never survives the image it was admitted against, and
            // control of a memory account never passes to an image that does not know
            // it has it, so each closes on exec whether or not userspace left it marked.
            const struct Handle *s = &k->slots[i];
            if (s->magic != HANDLE_MAGIC) continue;
            hidx_t h = (hidx_t)(b * HANDLE_BLOCK_SLOTS + i);
            if (cloexec_get_locked(t, h) || s->kind == KOBJ_ACCOUNT ||
                (s->kind == KOBJ_LOOM && loom_is_private((struct Loom *)s->obj)))
                pending[i / 64] |= 1ull << (i % 64);
            cloexec_set_locked(t, h, false);
        }
        spin_unlock(&t->lock);
        if (past) break;

        for (u32 w = 0; w < HANDLE_BLOCK_SLOTS / 64; w++) {
            while (pending[w]) {
                u32 bit = (u32)__builtin_ctzll(pending[w]);
                pending[w] &= pending[w] - 1;
                // A -1 here means the slot was already free. That is not reachable
                // today (a freed slot's bit is clear), so it is ignored rather than
                // counted: this returns how many fds the exec actually closed,
                // which is what a test can assert on.
                if (handle_close(p, (hidx_t)(b * HANDLE_BLOCK_SLOTS + w * 64 + bit)) == 0)
                    closed++;
            }
        }
    }
    return closed;
}

#ifdef KERNEL_TESTS
u64 handle_total_allocated(void) { return __atomic_load_n(&g_handle_allocated, __ATOMIC_RELAXED); }
u64 handle_total_freed(void)     { return __atomic_load_n(&g_handle_freed, __ATOMIC_RELAXED); }
#endif // KERNEL_TESTS
