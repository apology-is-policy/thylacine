// See devmem.h.

#include "devmem.h"
#include "phys.h"

#include "../arch/arm64/cache.h"
#include "../arch/arm64/mmu.h"

#include <thylacine/cons.h>
#include <thylacine/page.h>
#include <thylacine/proc.h>
#include <thylacine/spinlock.h>

_Static_assert(DEVMEM_FRAME <= DEVICES_ALIGN && DEVMEM_FOR_FRAMES % DEVMEM_FRAME == 0 && DEVMEM_FOR_FRAMES < DEVICES_SIZE,
               "a frame begins at a multiple of its size, and leaves room for others");

static spin_lock_t g_lock = SPIN_LOCK_INIT;         // a leaf
static struct devmem g_region;
static u64 g_left;
static struct {
    char who[PROC_NAME_MAX];
    u64 bytes;              // read without the lock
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
    // What the loader has left of it in a cache would be written over it later on. Nobody has
    // had these pages since, and no map of ours lets a cache have them.
    u64 *const at = pa_to_kva(pa);
    dc_civac_range(at, bytes);
    dsb_sy();
    for (u64 i = 0; i < bytes / sizeof(u64); i++) at[i] = 0;
    dsb_sy();
    return pa_to_page(pa);
}

// The caller has the lock.
static void say(void) {
    if (g_unsaid.bytes == 0) return;
    u8 bytes[192];
    struct cons_diag_line l;
    cons_diag_line_init(&l, bytes, sizeof bytes);
    cons_diag_line_puts(&l, "devices: ");
    cons_diag_line_puts(&l, g_unsaid.who[0] ? g_unsaid.who : "the kernel");
    cons_diag_line_puts(&l, " leaves ");
    cons_diag_line_putdec(&l, g_unsaid.bytes / 1024u);
    cons_diag_line_puts(&l, " KiB behind that its device may still go to; ");
    cons_diag_line_putdec(&l, g_left / 1024u);
    cons_diag_line_puts(&l, " of ");
    cons_diag_line_putdec(&l, DEVICES_SIZE / 1024u);
    cons_diag_line_puts(&l, " KiB are lost\n");
    // A full ring drops it: then it is said the next time, with what has come to it.
    if (cons_diag_line_emit_serial(&l)) __atomic_store_n(&g_unsaid.bytes, 0, __ATOMIC_RELAXED);
}

void devmem_left_behind(const char *who, u64 bytes) {
    spin_lock(&g_lock);
    bool same = true;
    for (u32 i = 0; i < PROC_NAME_MAX && same; i++) {
        same = g_unsaid.who[i] == who[i];
        if (who[i] == '\0') break;
    }
    if (!same) {
        say();
        for (u32 i = 0; i < PROC_NAME_MAX; i++) g_unsaid.who[i] = who[i];
        __atomic_store_n(&g_unsaid.bytes, 0, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&g_unsaid.bytes, g_unsaid.bytes + bytes, __ATOMIC_RELAXED);
    g_left += bytes;
    spin_unlock(&g_lock);
}

void devmem_say(void) {
    if (__atomic_load_n(&g_unsaid.bytes, __ATOMIC_RELAXED) == 0) return;
    spin_lock(&g_lock);
    say();
    spin_unlock(&g_lock);
}

struct devmem_count devmem_counts(void) {
    spin_lock(&g_lock);
    const struct devmem *const r = &g_region;
    const struct devmem_count c = { r->all.end - r->all.start, r->low - r->all.start + r->all.end - r->high, g_left };
    spin_unlock(&g_lock);
    return c;
}
