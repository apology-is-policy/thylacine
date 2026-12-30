// SLUB-style slab allocator. Per-cache partial slab list; per-slab
// freelist embedded in the unused object memory (zero overhead per
// free object). Hot path is "pop the cache's first partial slab,
// pop an object from its freelist."
//
// At P1-E we ship single-page slabs only (slab_order = 0). Object
// sizes up to SLUB_MAX_OBJECT_SIZE = 2048 bytes go through slab;
// larger requests bypass to alloc_pages directly. This covers every
// kernel struct we'll allocate at v1.0 (Proc, Thread, Spoor, BURROW,
// Handle are all well under 2 KiB) and the kmalloc-{8..2048}
// general-purpose caches. kmalloc-{4096..262144} from ARCH §6.4 are
// served via alloc_pages — same API surface, different backend.
//
// Bootstrap order:
//   1. Static g_meta_cache initialized first (carries struct
//      kmem_cache instances themselves so kmem_cache_create can
//      allocate them).
//   2. Static g_kmalloc_caches[] initialized in BSS — no allocation
//      needed; one cache descriptor per power-of-two size.
//   3. After slub_init returns, kmalloc / kmem_cache_create are
//      live.
//
// Per ARCHITECTURE.md §6.4.

#include "slub.h"
#include "phys.h"

#include <thylacine/extinction.h>
#include <thylacine/page.h>
#include <thylacine/spinlock.h>
#ifdef KERNEL_TESTS
#include <thylacine/thread.h>
#endif
#include <thylacine/types.h>

// ---------------------------------------------------------------------------
// Cache table.
// ---------------------------------------------------------------------------

// Index = log2(size). Indices 0..2 unused (sizes < 8 round up to 8).
// Indices 3..11 are kmalloc-{8..2048}. Index 12+ is "above SLUB max".
#define KMALLOC_MIN_IDX     3
#define KMALLOC_MAX_IDX     11
#define KMALLOC_NUM_CACHES  (KMALLOC_MAX_IDX + 1)

static struct kmem_cache g_meta_cache;
static struct kmem_cache g_kmalloc_caches[KMALLOC_NUM_CACHES];
static struct kmem_cache *g_cache_list_head;
// RW-1 A-F2: guards g_cache_list_head + every next_cache splice/walk.
// Boot-time creates are serial, but runtime create/destroy (tests) and
// any future list walker (/ctl/mem) race the splice without it. LEAF:
// never held across a cache-lock acquire or an allocation (the destroy
// path unlinks under it, then frees the descriptor after release).
// Zero-init = unlocked, so it is valid from the first init_cache call.
static spin_lock_t g_cache_list_lock;

static const char *KMALLOC_NAMES[KMALLOC_NUM_CACHES] = {
    NULL, NULL, NULL,
    "kmalloc-8",  "kmalloc-16",  "kmalloc-32",   "kmalloc-64",
    "kmalloc-128","kmalloc-256", "kmalloc-512",  "kmalloc-1024",
    "kmalloc-2048",
};

// ---------------------------------------------------------------------------
// Doubly-linked list ops on the per-cache partial list. Sentinel head
// is itself a struct page (only next/prev fields are used).
// ---------------------------------------------------------------------------

static inline void list_init_head(struct page *head) {
    head->next = head;
    head->prev = head;
}

static inline bool list_empty(const struct page *head) {
    return head->next == head;
}

static inline void list_push_front(struct page *head, struct page *p) {
    p->next = head->next;
    p->prev = head;
    head->next->prev = p;
    head->next = p;
}

static inline void list_remove(struct page *p) {
    p->prev->next = p->next;
    p->next->prev = p->prev;
    p->next = NULL;
    p->prev = NULL;
}

// ---------------------------------------------------------------------------
// Bit utilities.
// ---------------------------------------------------------------------------

static inline u64 round_up_size(u64 v, u64 a) {
    return (v + (a - 1)) & ~(a - 1);
}

static inline int ceil_log2_u64(u64 n) {
    if (n <= 1) return 0;
    return 64 - __builtin_clzll(n - 1);
}

// ---------------------------------------------------------------------------
// Cache initialization.
//
// init_cache populates a kmem_cache descriptor in place. Called by
// slub_init for the static caches, and by kmem_cache_create for
// dynamic ones (after kmem_cache_alloc'ing the descriptor itself
// from g_meta_cache).
// ---------------------------------------------------------------------------

static void init_cache(struct kmem_cache *c, const char *name,
                       size_t size, size_t align, unsigned flags) {
    if (align < SLUB_MIN_ALIGN) align = SLUB_MIN_ALIGN;
    size_t actual = size < SLUB_MIN_OBJECT_SIZE ? SLUB_MIN_OBJECT_SIZE : size;
    actual = round_up_size(actual, align);

    c->name        = name;
    c->object_size = size;
    c->actual_size = actual;
    c->align       = align;
    c->flags       = flags;
    c->slab_order  = 0;     // P1-E: single-page slabs only
    // The count lands in the u32 page refcount (the slab's in-use count).
    _Static_assert((PAGE_SIZE << MAX_ORDER) / SLUB_MIN_OBJECT_SIZE <= 0xFFFFFFFFull,
                   "a slab of any buddy order counts its objects in a u32");
    c->objects_per_slab = (unsigned)((PAGE_SIZE << c->slab_order) / actual);
    list_init_head(&c->partial_list);
    list_init_head(&c->full_list);          // F33: track full slabs explicitly
    c->nr_partial      = 0;
    c->nr_full         = 0;
    c->alloc_count     = 0;
    c->free_count      = 0;
    c->slabs_active    = 0;
    c->slabs_drained   = 0;
    spin_lock_init(&c->lock);

    // Link onto the global list (head insertion), under the list lock
    // (RW-1 A-F2).
    irq_state_t s = spin_lock_irqsave(&g_cache_list_lock);
    c->next_cache    = g_cache_list_head;
    g_cache_list_head = c;
    spin_unlock_irqrestore(&g_cache_list_lock, s);
}

// ---------------------------------------------------------------------------
// Slab page management. A "slab" at P1-E is a single 4 KiB page from
// the buddy allocator. The page's struct page carries:
//   - PG_SLAB flag.
//   - slab_cache backref.
//   - slab_freelist: pointer to first free object in the page.
//   - refcount: repurposed as inuse count (allocated objects).
// Free objects within the slab are linked via their first 8 bytes
// (each free object stores a pointer to the next free object).
// ---------------------------------------------------------------------------

// Initialize a fresh slab page's freelist. All objects are free.
//
// P3-Bb: object addresses are kernel direct-map VAs (pa_to_kva), not
// raw physical addresses. The previous PA-as-VA pun worked because
// TTBR0's identity-map made low PA = low VA; with the direct map at
// 0xFFFF_0000_*, kernel pointers must come from there.
static void slab_init_freelist(struct kmem_cache *c, struct page *slab) {
    void *base_kva = pa_to_kva(page_to_pa(slab));
    void *prev = NULL;

    // Walk objects from last to first, threading prev pointers. The
    // resulting freelist starts at object 0 and chains forward.
    for (int i = (int)c->objects_per_slab - 1; i >= 0; i--) {
        void *obj = (char *)base_kva + (size_t)i * c->actual_size;
        *(void **)obj = prev;
        prev = obj;
    }
    slab->slab_freelist = prev;     // = first object
    slab->holder.slab_cache = c;
    slab->flags         = PG_SLAB;
    slab->refcount      = 0;        // inuse
}

// Allocate a new slab page from the buddy and initialize it. Of the caller's flags the page
// takes KP_NOWAIT alone: KP_ZERO is about the object.
static struct page *slab_new(struct kmem_cache *c, unsigned flags) {
    struct page *slab = alloc_pages(c->slab_order, flags & KP_NOWAIT);
    if (!slab) return NULL;
    slab_init_freelist(c, slab);
    c->slabs_active++;
    return slab;
}

// Drain an empty slab back to the buddy.
static void slab_drain(struct kmem_cache *c, struct page *slab) {
    slab->slab_freelist = NULL;
    slab->holder.slab_cache = NULL;
    slab->flags         = 0;
    slab->refcount      = 0;
    c->slabs_active--;
    c->slabs_drained++;
    free_pages(slab, c->slab_order);
}

// ---------------------------------------------------------------------------
// kmem_cache_alloc / kmem_cache_free.
// ---------------------------------------------------------------------------

#ifdef KERNEL_TESTS
static const char    *g_refuse_name;
static struct Thread *g_refuse_thread;
static u32            g_refuse_skip;
static bool           g_refuse_fired;
static long           g_refuse_balance;

static bool refuse_this(const char *cache) {
    const char *name = __atomic_load_n(&g_refuse_name, __ATOMIC_ACQUIRE);
    if (!name || current_thread() != g_refuse_thread) return false;
    while (*name && *name == *cache) { name++; cache++; }
    if (*name || (*cache && *cache != '-')) return false;
    if (g_refuse_skip) { g_refuse_skip--; return false; }
    g_refuse_fired = true;
    __atomic_store_n(&g_refuse_name, NULL, __ATOMIC_RELEASE);
    return true;
}

static void refuse_count(long n) {
    if (g_refuse_thread && current_thread() == g_refuse_thread)
        __atomic_fetch_add(&g_refuse_balance, n, __ATOMIC_RELAXED);
}
#else
static inline bool refuse_this(const char *cache) { (void)cache; return false; }
static inline void refuse_count(long n) { (void)n; }
#endif

static void *cache_alloc_locked(struct kmem_cache *c, unsigned flags) {
    struct page *slab;

    if (!list_empty(&c->partial_list)) {
        slab = c->partial_list.next;
    } else {
        slab = slab_new(c, flags);
        if (!slab) return NULL;
        list_push_front(&c->partial_list, slab);
        c->nr_partial++;
    }

    // Pop one object from the slab's freelist.
    void *obj = slab->slab_freelist;
    slab->slab_freelist = *(void **)obj;
    slab->refcount++;
    c->alloc_count++;
    refuse_count(1);

    // If the slab is now full, move it from partial → full list (F33).
    // Tracking full slabs explicitly closes the destroy-time leak that
    // would otherwise lose the slab + its struct page metadata.
    if (slab->refcount == c->objects_per_slab) {
        list_remove(slab);
        c->nr_partial--;
        list_push_front(&c->full_list, slab);
        c->nr_full++;
    }

    return obj;
}

#ifdef KERNEL_TESTS
void kmem_cache_test_refuse(const char *name, u32 skip) {
    g_refuse_thread = current_thread();
    g_refuse_skip = skip;
    g_refuse_fired = false;
    g_refuse_balance = 0;
    __atomic_store_n(&g_refuse_name, name, __ATOMIC_RELEASE);
}

long kmem_cache_test_balance(void) {
    return g_refuse_balance;
}

bool kmem_cache_test_refused(void) {
    __atomic_store_n(&g_refuse_name, NULL, __ATOMIC_RELEASE);
    return g_refuse_fired;
}
#endif

// actual_size is a multiple of SLUB_MIN_ALIGN, so whole words.
static void object_wipe(const struct kmem_cache *c, void *obj) {
    for (size_t i = 0; i < c->actual_size / sizeof(u64); i++) ((u64 *)obj)[i] = 0;
}

void *kmem_cache_alloc(struct kmem_cache *c, unsigned flags) {
    irq_state_t s = spin_lock_irqsave(&c->lock);
    // Beside the real allocation, so a refusal takes the same way out as a shortfall.
    void *obj = refuse_this(c->name) ? NULL : cache_alloc_locked(c, flags);
    spin_unlock_irqrestore(&c->lock, s);

    if (!obj) return NULL;

    if (flags & KP_ZERO) object_wipe(c, obj);
    return obj;
}

static void cache_free_locked(struct kmem_cache *c, void *obj, struct page *slab) {
    bool was_full = (slab->refcount == c->objects_per_slab);

    *(void **)obj = slab->slab_freelist;
    slab->slab_freelist = obj;
    slab->refcount--;
    c->free_count++;
    refuse_count(-1);

    if (was_full) {
        // slab transitions from full → has-free: move full → partial (F33).
        list_remove(slab);
        c->nr_full--;
        list_push_front(&c->partial_list, slab);
        c->nr_partial++;
    } else if (slab->refcount == 0) {
        // slab fully free → drain to buddy. Remove from partial first.
        list_remove(slab);
        c->nr_partial--;
        slab_drain(c, slab);
    }
}

struct kmem_cache *kmem_cache_of(const void *obj) {
    struct page *slab = pa_to_page(kva_to_pa(obj));
    if (!(slab->flags & PG_SLAB)) extinction("kmem_cache_of: not an object of any cache");
    return slab->holder.slab_cache;
}

void kmem_cache_free(struct kmem_cache *c, void *obj) {
    if (!obj) return;
    // P3-Bb: obj is a kernel direct-map VA; convert to PA via kva_to_pa
    // before walking the page-frame database.
    struct page *slab = pa_to_page(kva_to_pa(obj));
    if (!(slab->flags & PG_SLAB) || slab->holder.slab_cache != c) {
        extinction("kmem_cache_free: object not from this cache");
    }
    // What was in it goes with it, as with a page (free_pages): a dead thread's registers, a name.
    object_wipe(c, obj);
    irq_state_t s = spin_lock_irqsave(&c->lock);
    cache_free_locked(c, obj, slab);
    spin_unlock_irqrestore(&c->lock, s);
}

// ---------------------------------------------------------------------------
// kmem_cache_create / kmem_cache_destroy.
// ---------------------------------------------------------------------------

struct kmem_cache *kmem_cache_create(const char *name, size_t size,
                                     size_t align, unsigned flags) {
    if (size > SLUB_MAX_OBJECT_SIZE) return NULL;

    // RW-1 F-S3: reject an alignment so large that no object fits a
    // single-page slab -- init_cache would then compute objects_per_slab
    // == 0, leaving an empty freelist that NULL-derefs at the first alloc.
    // Mirror init_cache's sizing (min-align floor, min-object floor,
    // round-up-to-align) so the rejection is exact; slab_order is 0 (one
    // page), so any actual_size > PAGE_SIZE yields zero objects.
    {
        size_t a = align < SLUB_MIN_ALIGN ? SLUB_MIN_ALIGN : align;
        size_t actual = size < SLUB_MIN_OBJECT_SIZE ? SLUB_MIN_OBJECT_SIZE : size;
        actual = round_up_size(actual, a);
        if (actual > PAGE_SIZE) return NULL;
    }

    struct kmem_cache *c = kmem_cache_alloc(&g_meta_cache, KP_ZERO);
    if (!c) return NULL;
    init_cache(c, name, size, align, flags);
    return c;
}

#ifdef KERNEL_TESTS
void kmem_cache_destroy(struct kmem_cache *c) {
    if (!c) return;

    // Contract: the caller must have quiesced the cache (no concurrent
    // kmem_cache_alloc/free on any CPU) AND freed every object. Both are
    // the caller's responsibility, so the live-count read + the partial-drain
    // below run without c->lock (RW-1 F-S2).
    //
    // RW-1 F-S1: a cache holding ANY live object must not be destroyed.
    // The partial-drain below returns each partial slab's page to the
    // buddy unconditionally; if such a slab still held a live object the
    // page would be recycled under it -> silent use-after-free. The
    // pre-existing guard tested only `nr_full`, so a *partial* slab with a
    // live object slipped through as a silent free while the (less
    // dangerous) full-slab case was a loud extinction. `alloc_count -
    // free_count` is the exact live-object count across full AND partial
    // slabs -- the complete check, subsuming the old nr_full one.
    if (c->alloc_count - c->free_count != 0) {
        extinction("kmem_cache_destroy: live objects remain");
    }

    // Drain all (now provably empty) partial slabs.
    while (!list_empty(&c->partial_list)) {
        struct page *slab = c->partial_list.next;
        list_remove(slab);
        c->nr_partial--;
        slab_drain(c, slab);
    }

    // Unlink from the global cache list, under the list lock (RW-1
    // A-F2). The descriptor free stays OUTSIDE it — the list lock is a
    // leaf and must never nest a cache-lock acquire.
    irq_state_t s = spin_lock_irqsave(&g_cache_list_lock);
    if (g_cache_list_head == c) {
        g_cache_list_head = c->next_cache;
    } else {
        for (struct kmem_cache *p = g_cache_list_head; p; p = p->next_cache) {
            if (p->next_cache == c) {
                p->next_cache = c->next_cache;
                break;
            }
        }
    }
    spin_unlock_irqrestore(&g_cache_list_lock, s);

    // Return the cache descriptor itself.
    kmem_cache_free(&g_meta_cache, c);
}
#endif // KERNEL_TESTS

// ---------------------------------------------------------------------------
// kmalloc / kfree / kzalloc / kcalloc.
// ---------------------------------------------------------------------------

// Pick the smallest kmalloc-N cache that fits `n`. Returns the cache
// pointer, or NULL if `n` exceeds SLUB_MAX_OBJECT_SIZE.
static struct kmem_cache *kmalloc_cache_for(size_t n) {
    if (n > SLUB_MAX_OBJECT_SIZE) return NULL;
    int idx = ceil_log2_u64((u64)n);
    if (idx < KMALLOC_MIN_IDX) idx = KMALLOC_MIN_IDX;
    if (idx > KMALLOC_MAX_IDX) return NULL;
    return &g_kmalloc_caches[idx];
}

void *kmalloc(size_t n, unsigned flags) {
    if (n == 0) return NULL;

    struct kmem_cache *c = kmalloc_cache_for(n);
    if (c) {
        return kmem_cache_alloc(c, flags);
    }

    // Large request: bypass slab and use alloc_pages directly. The
    // page itself records the order (set by alloc_pages); kfree
    // reads it back.
    // P3-Bb: return a direct-map KVA, not the raw PA.
    // RW-1 A-F1: the rounding below wraps for n within PAGE_SIZE-1 of
    // SIZE_MAX, turning a near-SIZE_MAX request into a 1-page success
    // (which also defeats kcalloc's n*size overflow guard — size==1
    // admits exactly this range). Non-wrapping oversize n is already
    // safe: alloc_locked rejects order > MAX_ORDER.
    if (n > (~(size_t)0) - (PAGE_SIZE - 1)) return NULL;
    size_t pages = (n + PAGE_SIZE - 1) >> PAGE_SHIFT;
    unsigned order = (unsigned)ceil_log2_u64((u64)pages);
    struct page *p = refuse_this("kmalloc-large") ? NULL : alloc_pages(order, flags);
    if (!p) return NULL;
    refuse_count(1);
    return pa_to_kva(page_to_pa(p));
}

static unsigned kmalloc_user_order(size_t n) {
    if (n == 0 || n > (~(size_t)0) - (PAGE_SIZE - 1)) return MAX_ORDER + 1u;
    return (unsigned)ceil_log2_u64((u64)((n + PAGE_SIZE - 1) >> PAGE_SHIFT));
}

u32 kmalloc_user_pages(size_t n) {
    unsigned order = kmalloc_user_order(n);
    return order > MAX_ORDER ? 0 : 1u << order;
}

void *kmalloc_user(size_t n, unsigned flags, bool exempt) {
    unsigned order = kmalloc_user_order(n);
    if (order > MAX_ORDER) return NULL;
    struct page *p = refuse_this("kmalloc-large") ? NULL : alloc_user_pages(order, flags, exempt);
    if (!p) return NULL;
    refuse_count(1);        // kfree takes it back
    return pa_to_kva(page_to_pa(p));
}

bool kmalloc_is_user(const void *p) {
    return (pa_to_page(kva_to_pa(p))->flags & PG_USER) != 0;
}

void *kzalloc(size_t n, unsigned flags) {
    return kmalloc(n, flags | KP_ZERO);
}

#ifdef KERNEL_TESTS
void *kcalloc(size_t n, size_t size, unsigned flags) {
    if (n != 0 && size > (~(size_t)0) / n) return NULL;     // overflow check
    return kzalloc(n * size, flags);
}

#include <thylacine/thread.h>

static const void *g_kfree_large_watch;
static struct Thread *g_kfree_large_watch_thread;
static bool g_kfree_large_watch_fired;

void kfree_large_watch_arm_for_test(const void *obj) {
    struct Thread *me = current_thread();
    if (!me || !obj) extinction("kfree_large_watch_arm_for_test without a thread or object");
    __atomic_store_n(&g_kfree_large_watch_fired, false, __ATOMIC_RELAXED);
    __atomic_store_n(&g_kfree_large_watch_thread, me, __ATOMIC_RELAXED);
    __atomic_store_n(&g_kfree_large_watch, obj, __ATOMIC_RELEASE);
}

void kfree_large_watch_disarm_for_test(void) {
    __atomic_store_n(&g_kfree_large_watch, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_kfree_large_watch_thread, NULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_kfree_large_watch_fired, false, __ATOMIC_RELEASE);
}

bool kfree_large_watch_armed_for_test(void) {
    return __atomic_load_n(&g_kfree_large_watch, __ATOMIC_ACQUIRE) != NULL;
}

bool kfree_large_watch_fired_for_test(void) {
    return __atomic_load_n(&g_kfree_large_watch_fired, __ATOMIC_ACQUIRE);
}

// Keyed to the arming thread as well as the pointer, and nothing of the object
// or its page is read. A notifier on any other thread never stores, however late
// it runs, so a free of a reused address on another CPU cannot land on a later
// arming; the arming thread's own store completes inside its own kfree.
static void kfree_large_watch_note(const void *p) {
    struct Thread *me = current_thread();
    if (!me || me != __atomic_load_n(&g_kfree_large_watch_thread, __ATOMIC_ACQUIRE)) return;
    if (p == __atomic_load_n(&g_kfree_large_watch, __ATOMIC_ACQUIRE))
        __atomic_store_n(&g_kfree_large_watch_fired, true, __ATOMIC_RELEASE);
}
#else
static inline void kfree_large_watch_note(const void *p) { (void)p; }
#endif

void kfree(void *p) {
    if (!p) return;
    // P3-Bb: convert direct-map KVA to PA for page-frame database lookup.
    paddr_t pa = kva_to_pa(p);
    struct page *page = pa_to_page(pa);

    if (page->flags & PG_SLAB) {
        // F32 (audit-r3): validate the pointer is at a slot boundary.
        // The slab base is the page's PA; valid object addresses are
        // base + N * actual_size. An interior pointer (kfree(p +
        // offset)) would dereference the wrong slab metadata at
        // kmem_cache_free's check or corrupt the freelist on push.
        struct kmem_cache *c = page->holder.slab_cache;
        if (!c) {
            extinction("kfree: PG_SLAB page has no slab_cache");
        }
        paddr_t slab_base = page_to_pa(page);
        if ((pa - slab_base) % c->actual_size != 0) {
            extinction("kfree: pointer not at object boundary "
                       "(interior pointer or wrong cache?)");
        }
        kmem_cache_free(c, p);
    } else {
        // Large allocation: the pointer must equal the head-page PA.
        // F32 (audit-r3): an interior pointer to a multi-page allocation
        // would land on a SECOND struct page whose flags / order are
        // uninitialized (post-buddy-split garbage), corrupting buddy
        // accounting via free_pages with wrong order.
        if (pa != page_to_pa(page)) {
            extinction("kfree: large-allocation pointer not page-aligned "
                       "(interior pointer?)");
        }
        kfree_large_watch_note(p);
        refuse_count(-1);
        free_pages(page, page->order);
    }
}

// ---------------------------------------------------------------------------
// Initialization.
// ---------------------------------------------------------------------------

void slub_init(void) {
    g_cache_list_head = NULL;

    // 1. Meta cache for struct kmem_cache. Must be initialized first
    //    so kmem_cache_create can allocate descriptors from it.
    init_cache(&g_meta_cache, "kmem_cache",
               sizeof(struct kmem_cache),
               _Alignof(struct kmem_cache), 0);

    // 2. Standard kmalloc-* caches. Static descriptors in BSS; no
    //    allocation needed.
    for (int i = KMALLOC_MIN_IDX; i <= KMALLOC_MAX_IDX; i++) {
        size_t size = (size_t)1 << i;
        init_cache(&g_kmalloc_caches[i], KMALLOC_NAMES[i],
                   size, SLUB_MIN_ALIGN, 0);
    }
}

// ---------------------------------------------------------------------------
// Diagnostics.
// ---------------------------------------------------------------------------

#ifdef KERNEL_TESTS
// Live (currently-allocated) object count for one cache: the quantity the
// RW-1 F-S1 destroy guard tests. A diagnostic snapshot (cumulative counters
// are u64; a lock-free read may be momentarily stale under concurrent
// alloc/free, which is fine for diagnostics + the quiesced destroy check).
u64 kmem_cache_live_count(const struct kmem_cache *c) {
    if (!c) return 0;
    return c->alloc_count - c->free_count;
}
#endif // KERNEL_TESTS
