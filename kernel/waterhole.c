// The waterhole: see waterhole.h for what it promises and
// docs/BROWSER-IPC-DESIGN.md section 5 for why. The memory itself, its mapping and
// its page tables are burrow.c's (BURROW_TYPE_WATERHOLE); this file is the open file
// around it.
//
// A process pays for the memory by the slots that name the file, so the memory goes
// with the last DESCRIPTOR and not the last reference: a mount, a Loom registration
// or a call in flight keeps the Spoor and is counted nowhere.

#include <thylacine/burrow.h>
#include <thylacine/dev.h>
#include <thylacine/errno.h>
#include <thylacine/extinction.h>
#include <thylacine/page.h>
#include <thylacine/proc.h>
#include <thylacine/spinlock.h>
#include <thylacine/spoor.h>
#include <thylacine/syscall.h>
#include <thylacine/types.h>
#include <thylacine/waterhole.h>

#include "../mm/slub.h"

struct waterhole {
    u32            magic;
    u64            size;        // bytes: 0 until it is given one, then fixed
    spin_lock_t    lock;        // the rest, and the one change of the size
    bool           shut;        // the last descriptor has closed
    struct Burrow *memory;      // one handle reference, from the size to the shut
};

static struct kmem_cache *g_waterhole_cache;
static u64                g_waterhole_allocated;
static u64                g_waterhole_freed;
static u64                g_waterhole_next_id = 1;

static struct waterhole *hole_of(struct Spoor *c) {
    if (!c || !c->aux) return NULL;
    struct waterhole *w = c->aux;
    if (w->magic != WATERHOLE_MAGIC)
        extinction("waterhole: corrupted waterhole (use-after-free?)");
    return w;
}

// =============================================================================
// Lifetime.
// =============================================================================

int waterhole_pages(u64 size, u32 *pages) {
    if (size > (u64)WATERHOLE_PAGES_MAX * PAGE_SIZE) return -T_E_INVAL;
    *pages = (u32)((size + PAGE_SIZE - 1) / PAGE_SIZE);
    return 0;
}

int waterhole_create(u64 size, bool exempt, struct Spoor **out) {
    if (!g_waterhole_cache) extinction("waterhole_create before waterhole_init");
    *out = NULL;
    u32 pages;
    int rc = waterhole_pages(size, &pages);
    if (rc < 0) return rc;

    struct waterhole *w = kmem_cache_alloc(g_waterhole_cache, KP_ZERO);
    if (!w) return -T_E_NOMEM;
    w->magic = WATERHOLE_MAGIC;
    spin_lock_init(&w->lock);
    struct Spoor *c = spoor_alloc(&devwaterhole);
    if (c && pages) w->memory = burrow_create_waterhole((size_t)size, exempt);
    if (!c || (pages && !w->memory)) {
        if (c) spoor_clunk(c);              // it has no aux yet: closes nothing
        kmem_cache_free(g_waterhole_cache, w);
        return -T_E_NOMEM;
    }
    w->size = size;

    c->aux      = w;
    c->mode     = 2;            // ORDWR
    c->qid.type = 0;
    c->qid.path = __atomic_fetch_add(&g_waterhole_next_id, 1u, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_waterhole_allocated, 1u, __ATOMIC_RELAXED);
    *out = c;
    return 0;
}

int waterhole_give(struct Spoor *c, void *gift) {
    struct waterhole *w = hole_of(c);
    const struct waterhole_gift *g = gift;
    if (!w) return -T_E_BADF;
    int rc = 0;
    spin_lock(&w->lock);
    if (w->shut)       rc = -T_E_BADF;
    else if (w->size)  rc = -T_E_INVAL;
    else {
        __atomic_store_n(&w->memory, g->memory, __ATOMIC_RELEASE);
        __atomic_store_n(&w->size, g->size, __ATOMIC_RELEASE);
    }
    spin_unlock(&w->lock);
    return rc;
}

bool waterhole_is(struct Spoor *c, u64 *size) {
    if (!c || c->dev != &devwaterhole) return false;
    struct waterhole *w = hole_of(c);
    *size = w ? __atomic_load_n(&w->size, __ATOMIC_ACQUIRE) : 0;
    return true;
}

struct Burrow *waterhole_memory(struct Spoor *c) {
    struct waterhole *w = hole_of(c);
    if (!w) return NULL;
    spin_lock(&w->lock);
    struct Burrow *v = w->memory;
    if (v) burrow_ref(v);
    spin_unlock(&w->lock);
    return v;
}

// Doing it again changes nothing. What is mapped stays (I-7).
static void hole_shut(struct waterhole *w) {
    spin_lock(&w->lock);
    struct Burrow *v = w->memory;
    w->memory = NULL;
    w->shut   = true;
    spin_unlock(&w->lock);
    if (v) burrow_unref(v);
}

static int devwaterhole_fd_close(struct Spoor *c, bool heard) {
    (void)heard;
    struct waterhole *w = hole_of(c);
    if (w) hole_shut(w);
    return 0;
}

static int devwaterhole_close(struct Spoor *c) {
    struct waterhole *w = hole_of(c);
    if (!w) return 0;
    hole_shut(w);
    c->aux   = NULL;
    w->magic = 0;
    kmem_cache_free(g_waterhole_cache, w);
    __atomic_fetch_add(&g_waterhole_freed, 1u, __ATOMIC_RELAXED);
    return 0;
}

#ifdef KERNEL_TESTS
u64 waterhole_total_allocated(void) {
    return __atomic_load_n(&g_waterhole_allocated, __ATOMIC_RELAXED);
}

u64 waterhole_total_freed(void) {
    return __atomic_load_n(&g_waterhole_freed, __ATOMIC_RELAXED);
}
#endif

// The claims are on the memory, so that a Proc with a descriptor and a mapping pays once.
static struct retainee devwaterhole_held(struct Spoor *c) {
    struct waterhole *w = hole_of(c);
    struct Burrow *v = w ? __atomic_load_n(&w->memory, __ATOMIC_ACQUIRE) : NULL;
    return v ? burrow_retainee(v) : (struct retainee){ 0 };
}

// One without a size has nothing to pay for yet, so it is not ready.
static u32 devwaterhole_offer_kind(struct Spoor *c, u64 *size) {
    *size = 0;
    return waterhole_is(c, size) && *size ? SYS_OFFER_WATERHOLE : 0;
}

// =============================================================================
// Bytes.
// =============================================================================

// Copies between the caller's kernel buffer and the memory at `off`, which holds all
// n bytes. No lock: the pages stay for the caller's reference to v, and whoever has
// them mapped may be writing them now, as with any shared memory.
typedef u64 __attribute__((aligned(1), may_alias)) u64_unaligned;
static void hole_copy(struct Burrow *v, u64 off, u8 *in, const u8 *out, u64 n) {
    for (u64 done = 0; done < n; ) {
        u64 at    = off + done;
        u64 inpg  = at & (PAGE_SIZE - 1);
        u64 chunk = PAGE_SIZE - inpg < n - done ? PAGE_SIZE - inpg : n - done;
        u8 *page  = burrow_waterhole_kva(v, (size_t)(at / PAGE_SIZE));
        if (!page) extinction("waterhole: a page is missing");
        u8       *dst = in ? in + done : page + inpg;
        const u8 *src = in ? page + inpg : out + done;
        u64 i = 0;
        for (; chunk - i >= 8u; i += 8u)
            *(u64_unaligned *)(dst + i) = *(const u64_unaligned *)(src + i);
        for (; i < chunk; i++) dst[i] = src[i];
        done += chunk;
    }
}

// Exactly one of `in` (a read) and `out` (a write) is the buffer.
static long hole_io(struct Spoor *c, u8 *in, const u8 *out, long n, s64 off) {
    struct waterhole *w = hole_of(c);
    if (!w)                                return -1;
    if (n < 0 || off < 0 || (!in && !out)) return -T_E_INVAL;
    if (n == 0)                            return 0;

    spin_lock(&w->lock);
    bool           shut = w->shut;
    u64            size = w->size;
    struct Burrow *v    = w->memory;
    if (v) burrow_ref(v);
    spin_unlock(&w->lock);
    if (shut) return -T_E_BADF;            // closed under the call

    if ((u64)off >= size) {
        if (v) burrow_unref(v);
        return in ? 0 : -T_E_NOSPC;
    }
    u64 len = size - (u64)off < (u64)n ? size - (u64)off : (u64)n;
    hole_copy(v, (u64)off, in, out, len);
    burrow_unref(v);
    return (long)len;
}

static long devwaterhole_read(struct Spoor *c, void *buf, long n, s64 off) {
    return hole_io(c, buf, NULL, n, off);
}

static long devwaterhole_write(struct Spoor *c, const void *buf, long n, s64 off) {
    return hole_io(c, NULL, buf, n, off);
}

static int devwaterhole_stat_native(struct Spoor *c, struct t_stat *out) {
    struct waterhole *w = hole_of(c);
    if (!w || !out) return -1;
    for (size_t i = 0; i < sizeof(*out); i++) ((u8 *)out)[i] = 0;
    out->size     = __atomic_load_n(&w->size, __ATOMIC_ACQUIRE);
    out->mode     = T_S_IFREG | 0600u;
    out->nlink    = 1;
    out->qid_path = c->qid.path;
    out->devno    = c->devno;
    out->blksize  = (u32)PAGE_SIZE;
    out->blocks   = (out->size + PAGE_SIZE - 1) / PAGE_SIZE * (PAGE_SIZE / 512);
    out->uid      = PRINCIPAL_SYSTEM;
    out->gid      = GID_SYSTEM;
    return 0;
}

// =============================================================================
// The Dev. A waterhole has no name, so nothing attaches, walks, opens or creates.
// =============================================================================

static void devwaterhole_nothing(void) { }
static struct Spoor *devwaterhole_attach(const char *spec) { (void)spec; return NULL; }
static struct Walkqid *devwaterhole_walk(struct Spoor *c, struct Spoor *nc,
                                         const char **name, int nname) {
    (void)c; (void)nc; (void)name; (void)nname;
    return NULL;
}
static int devwaterhole_stat(struct Spoor *c, u8 *dp, int n) {
    (void)c; (void)dp; (void)n;
    return -1;
}
static struct Spoor *devwaterhole_open(struct Spoor *c, int omode) {
    (void)c; (void)omode;
    return NULL;
}
static struct Spoor *devwaterhole_create(struct Spoor *c, const char *name, int omode,
                                         u32 perm, u32 gid) {
    (void)c; (void)name; (void)omode; (void)perm; (void)gid;
    return NULL;
}
static struct Block *devwaterhole_bread(struct Spoor *c, long n, s64 off) {
    (void)c; (void)n; (void)off;
    return NULL;
}
static long devwaterhole_bwrite(struct Spoor *c, struct Block *bp, s64 off) {
    (void)c; (void)bp; (void)off;
    return -1;
}
static void devwaterhole_remove(struct Spoor *c) { (void)c; }
static int devwaterhole_wstat(struct Spoor *c, u8 *dp, int n) {
    (void)c; (void)dp; (void)n;
    return -1;
}
static struct Spoor *devwaterhole_power(struct Spoor *c, int on) {
    (void)c; (void)on;
    return NULL;
}

struct Dev devwaterhole = {
    .dc             = DEVWATERHOLE_DC,
    .name           = "waterhole",
    .seekable       = true,
    .stored         = dev_all_stored,
    .reset          = devwaterhole_nothing,
    .init           = devwaterhole_nothing,
    .shutdown       = devwaterhole_nothing,
    .attach         = devwaterhole_attach,
    .walk           = devwaterhole_walk,
    .stat           = devwaterhole_stat,
    .stat_native    = devwaterhole_stat_native,
    .open           = devwaterhole_open,
    .create         = devwaterhole_create,
    .close          = devwaterhole_close,
    .fd_close       = devwaterhole_fd_close,
    .held           = devwaterhole_held,
    .offer_kind     = devwaterhole_offer_kind,
    .read           = devwaterhole_read,
    .bread          = devwaterhole_bread,
    .write          = devwaterhole_write,
    .bwrite         = devwaterhole_bwrite,
    .remove         = devwaterhole_remove,
    .wstat          = devwaterhole_wstat,
    .power          = devwaterhole_power,
};

void waterhole_init(void) {
    if (g_waterhole_cache) return;
    g_waterhole_cache = kmem_cache_create("waterhole", sizeof(struct waterhole), 8, 0);
    if (!g_waterhole_cache) extinction("kmem_cache_create(waterhole) returned NULL");
    dev_register(&devwaterhole);
}
