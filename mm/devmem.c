// See devmem.h.

#include "devmem.h"
#include "phys.h"

#include "../arch/arm64/cache.h"
#include "../arch/arm64/mmu.h"

#include <thylacine/cons.h>
#include <thylacine/page.h>
#include <thylacine/proc.h>
#include <thylacine/sched.h>
#include <thylacine/spinlock.h>

_Static_assert(DEVMEM_FRAME <= DEVICES_ALIGN && DEVMEM_FOR_FRAMES % DEVMEM_FRAME == 0 && DEVMEM_FOR_FRAMES < DEVICES_SIZE,
               "a frame begins at a multiple of its size, and leaves room for others");

static spin_lock_t g_lock = SPIN_LOCK_INIT;         // a leaf: nothing is called under it
static struct devmem g_region;
static u64 g_left;
static u64 g_marked;            // without a region: of buffers that are alive, and g_left
static struct unsaid {
    char who[PROC_NAME_MAX];
    bool others;
    u64 bytes;                  // read without the lock
} g_unsaid;

void devmem_begin(struct devmem *d, struct ram_range all) {
    d->all = all;
    d->low = all.start;
    d->high = all.end;
}

paddr_t devmem_place(struct devmem *d, u64 bytes) {
    if (bytes == DEVMEM_FRAME) {
        if (d->high - d->low < DEVMEM_FRAME) return 0;
        return d->high -= DEVMEM_FRAME;
    }
    const paddr_t last = d->all.end - DEVMEM_FOR_FRAMES, end = d->high < last ? d->high : last;
    u64 block = PAGE_SIZE;
    while (block < bytes) block *= 2;
    const paddr_t at = (d->low + block - 1) & ~(block - 1);
    if (bytes == 0 || at >= end || end - at < bytes) return 0;
    d->low = at + bytes;
    return at;
}

bool devmem_take_back(struct devmem *d, paddr_t at, u64 bytes) {
    if (bytes == DEVMEM_FRAME ? at != d->high || at == d->all.end : at + bytes != d->low) return false;
    if (bytes == DEVMEM_FRAME) d->high += DEVMEM_FRAME;
    else d->low = at;
    return true;
}

bool devmem_rules(void) {
    return phys_devices() != RAM_DEVICES_ANYWHERE;
}

void devmem_init(void) {
    devmem_begin(&g_region, phys_map()->devices);
}

struct page *devmem_alloc(u64 bytes) {
    if (phys_devices() != RAM_DEVICES_PLACED) return NULL;
    spin_lock(&g_lock);
    const paddr_t pa = devmem_place(&g_region, bytes);
    spin_unlock(&g_lock);
    if (pa == 0) return NULL;
    // What the loader has left of it in a cache would be written over it later on. No map of
    // ours lets a cache have these pages. The second barrier ends a part for this CPU, as the next
    // one may be another's.
    for (u64 done = 0, part; done < bytes; done += part) {
        part = bytes - done < SCHED_LOOP_STRIDE * PAGE_SIZE ? bytes - done : SCHED_LOOP_STRIDE * PAGE_SIZE;
        u64 *const at = pa_to_kva(pa + done);
        dc_civac_range(at, part);
        dsb_sy();
        for (u64 i = 0; i < part / sizeof(u64); i++) at[i] = 0;
        dsb_sy();
        sched_yield_if_asked();
    }
    return pa_to_page(pa);
}

void devmem_unused(struct page *p, u64 bytes) {
    spin_lock(&g_lock);
    if (!devmem_take_back(&g_region, page_to_pa(p), bytes)) g_left += bytes;
    spin_unlock(&g_lock);
}

enum devmem_mark devmem_mark(bool *is, u64 bytes) {
    enum devmem_mark m = DEVMEM_BEFORE;
    spin_lock(&g_lock);
    if (!*is) {
        m = bytes <= DEVICES_SIZE - g_marked ? DEVMEM_FIRST : DEVMEM_NO_ROOM;
        if (m == DEVMEM_FIRST) {
            g_marked += bytes;
            *is = true;
        }
    }
    spin_unlock(&g_lock);
    return m;
}

static bool same_name(const char *a, const char *b) {
    for (u32 i = 0; i < PROC_NAME_MAX; i++) {
        if (a[i] != b[i]) return false;
        if (a[i] == '\0') break;
    }
    return true;
}

// Adds to what is to be said. The first name stays, and any other makes it "and others". The
// caller has the lock.
static void to_say(const struct unsaid *more) {
    if (g_unsaid.bytes == 0) {
        for (u32 i = 0; i < PROC_NAME_MAX; i++) g_unsaid.who[i] = more->who[i];
        g_unsaid.others = more->others;
    } else if (more->others || !same_name(g_unsaid.who, more->who)) g_unsaid.others = true;
    __atomic_store_n(&g_unsaid.bytes, g_unsaid.bytes + more->bytes, __ATOMIC_RELAXED);
}

void devmem_left_behind(const char *who, u64 bytes) {
    struct unsaid u = { .bytes = bytes };
    for (u32 i = 0; i < PROC_NAME_MAX - 1u && who[i]; i++) u.who[i] = who[i];
    spin_lock(&g_lock);
    to_say(&u);
    g_left += bytes;
    spin_unlock(&g_lock);
}

// Takes what is to be said, as a line. False when there is nothing. tools/test.sh and tools/test-interactive.sh
// look for it, for on QEMU's machine it is a fault.
static bool take_line(struct cons_diag_line *l, struct unsaid *u) {
    if (__atomic_load_n(&g_unsaid.bytes, __ATOMIC_RELAXED) == 0) return false;
    spin_lock(&g_lock);
    *u = g_unsaid;
    const u64 left = g_left;
    __atomic_store_n(&g_unsaid.bytes, 0, __ATOMIC_RELAXED);
    spin_unlock(&g_lock);
    if (u->bytes == 0) return false;
    cons_diag_line_puts(l, "devices: ");
    cons_diag_line_puts(l, u->who[0] ? u->who : "the kernel");
    cons_diag_line_puts(l, u->others ? " and others leave " : " leaves ");
    cons_diag_line_putdec(l, u->bytes / 1024u);
    cons_diag_line_puts(l, " KiB behind that a device may still go to; ");
    cons_diag_line_putdec(l, left / 1024u);
    cons_diag_line_puts(l, " of ");
    cons_diag_line_putdec(l, DEVICES_SIZE / 1024u);
    cons_diag_line_puts(l, " KiB are lost\n");
    return true;
}

#ifdef KERNEL_TESTS
void devmem_unmark_for_test(u64 bytes) {
    spin_lock(&g_lock);
    g_marked -= bytes;
    spin_unlock(&g_lock);
}

bool devmem_say_into(struct cons_diag_line *l) {
    struct unsaid u;
    return take_line(l, &u);
}
#endif

void devmem_say(void) {
    u8 bytes[224];
    struct cons_diag_line l;
    struct unsaid u;
    cons_diag_line_init(&l, bytes, sizeof bytes);
    if (!take_line(&l, &u) || cons_diag_line_emit_serial(&l)) return;
    // A full ring drops it: then it is said the next time, with what has come to it.
    spin_lock(&g_lock);
    to_say(&u);
    spin_unlock(&g_lock);
}

struct devmem_count devmem_counts(void) {
    spin_lock(&g_lock);
    const struct devmem *const r = &g_region;
    const struct devmem_count c = { r->all.end - r->all.start, r->low - r->all.start + r->all.end - r->high + g_marked, g_left };
    spin_unlock(&g_lock);
    return c;
}
