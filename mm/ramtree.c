// See ramtree.h. Firmware's holds go in first, so that what the loader placed can be
// asked against them alone; ours come after.

#include "ramtree.h"

#include <thylacine/dtb.h>
#include <thylacine/page.h>

// The span decides how many frames there are, whatever the banks have in them: 16 GiB
// are 192 MiB of frames.
#define SPAN_MAX (16ull << 30)

#define IMAGE_BLOCK (2ull << 20)

_Static_assert(DEVICES_ALIGN % (2ull << 20) == 0 && DEVICES_SIZE % (2ull << 20) == 0, "the direct map has the devices' memory in blocks");

static bool wrong(struct ram_fault *f, const char *who, const char *why, u64 start, u64 size) {
    f->who = who;
    f->why = why;
    f->start = start;
    f->size = size;
    return false;
}

static const char CONTRADICTS[] = "contradicts itself in the device tree";
static const char TOO_MANY[] = "finds no place in the map of memory";

static bool add_banks(struct ram_map *m, struct ram_fault *f) {
    static const char who[] = "a bank of memory";
    struct dtb_memory b = { .node = DTB_NODE_NONE };
    for (enum dtb_reg r; (r = dtb_next_memory(&b)) != DTB_REG_NONE; ) {
        if (r == DTB_REG_BAD) return wrong(f, who, CONTRADICTS, 0, 0);
        if (!(b.ours ? ram_add_bank(m, b.pa, b.size) : ram_hold(m, b.pa, b.size, true)))
            return wrong(f, who, TOO_MANY, b.pa, b.size);
    }
    return m->banks.n != 0 || wrong(f, "the memory", "is not in the device tree", 0, 0);
}

struct loaded {
    const char *who;
    struct ram_range at;            // bytes
    const char *over;               // what is said of another that lies on it
};

static bool meet(struct ram_range a, struct ram_range b) {
    return a.start < b.end && b.start < a.end;
}

static bool hold_firmwares(struct ram_map *m, const struct loaded *l, u32 n, struct ram_fault *f) {
    static const char table[] = "an entry of the table of reserved memory";
    u64 pa = 0, size = 0;
    for (u32 next = 0;;) {
        const enum dtb_reg r = dtb_next_memreserve(&next, &pa, &size);
        if (r == DTB_REG_NONE) break;
        if (r == DTB_REG_BAD) return wrong(f, table, CONTRADICTS, pa, size);
        if (!ram_hold(m, pa, size, false)) return wrong(f, table, TOO_MANY, pa, size);
    }
    for (struct dtb_reserved r = { .node = DTB_NODE_NONE }; dtb_next_reserved(&r); ) {
        const int tuples = dtb_node_regs(r.node);
        // It names a place and we cannot say which.
        if (r.placed && tuples <= 0) return wrong(f, r.name, CONTRADICTS, 0, 0);
        for (int i = 0; i < tuples; i++) {
            const enum dtb_reg got = dtb_node_reg(r.node, (u32)i, &pa, &size);
            if (got == DTB_REG_NONE) continue;
            if (got == DTB_REG_BAD) return wrong(f, r.name, CONTRADICTS, (u64)i, 0);
            if (!ram_hold(m, pa, size, r.nomap)) return wrong(f, r.name, TOO_MANY, pa, size);
        }
    }
    // A CPU that is not started yet, a disabled one too, waits in firmware's code for
    // this word to change.
    static const char word[] = "the word that releases a CPU";
    for (u32 node = DTB_NODE_NONE;;) {
        const enum dtb_reg r = dtb_next_release(&node, &pa);
        if (r == DTB_REG_NONE) return true;
        if (r == DTB_REG_BAD) return wrong(f, word, CONTRADICTS, 0, 0);
        // What we load over it has started the CPU, or is changed when we do.
        for (u32 k = 0; k < n; k++)
            if (meet(l[k].at, (struct ram_range){ pa, pa + 8 })) return wrong(f, word, l[k].over, pa, 8);
        if (!ram_hold(m, pa, 8, false)) return wrong(f, word, TOO_MANY, pa, 8);
    }
}

static bool lie_well(const struct ram_map *m, const struct loaded *l, u32 n, struct ram_fault *f) {
    for (u32 i = 0; i < n; i++) {
        const u64 start = l[i].at.start, size = l[i].at.end - start;
        if (!ram_covers(m, start, size))
            return wrong(f, l[i].who, "does not lie in one bank of the memory in use", start, size);
        if (ram_meets_nomap(m, start, size))
            return wrong(f, l[i].who, "lies where firmware allows no map", start, size);
        // Firmware may name the tree and the file system in its own table.
        if (i == 0 && ram_meets_held(m, start, size))
            return wrong(f, l[i].who, "lies over memory that firmware keeps", start, size);
        for (u32 k = 0; k < i; k++)
            if (meet(l[k].at, l[i].at)) return wrong(f, l[i].who, l[k].over, start, size);
    }
    return true;
}

static bool hold_loaded(struct ram_map *m, const struct loaded *l, u32 n) {
    for (u32 i = 0; i < n; i++)
        if (!ram_hold(m, l[i].at.start, l[i].at.end - l[i].at.start, false)) return false;
    return true;
}

// The lowest place at *at or behind it that lies in one window of this bus.
static enum dtb_reg within_reach(u32 bus, paddr_t *at) {
    enum dtb_reg r, any = DTB_REG_NONE;
    u64 dev, pa, size, best = 0;
    for (u32 i = 0; (r = dtb_dma_window(bus, i, &dev, &pa, &size)) != DTB_REG_NONE; i++) {
        if (r == DTB_REG_BAD) return r;
        const u64 from = pa > *at ? pa : *at;
        const u64 first = (from + DEVICES_ALIGN - 1) & ~(DEVICES_ALIGN - 1);
        // A window does not wrap, so what lies in it does not.
        if (first < from || first - pa >= size || size - (first - pa) < DEVICES_SIZE) continue;
        if (any == DTB_REG_NONE || first < best) best = first;
        any = DTB_REG_OK;
    }
    if (any == DTB_REG_OK) *at = best;
    return any;
}

enum ram_devices ram_place_for_devices(struct ram_map *m) {
    paddr_t at = 0;
    // Whoever moves it on has all the others asked again, and nobody moves it back.
    for (;;) {
        const paddr_t asked = at;
        bool limited = false;
        for (u32 bus = DTB_NODE_NONE; dtb_next_dma_bus(&bus); limited = true) {
            const enum dtb_reg r = within_reach(bus, &at);
            if (r != DTB_REG_OK) return r == DTB_REG_BAD ? RAM_DEVICES_CONTRADICTS : RAM_DEVICES_NO_ROOM;
        }
        if (!limited) return RAM_DEVICES_ANYWHERE;
        if (!ram_find(m, DEVICES_SIZE, DEVICES_ALIGN, at, &at)) return RAM_DEVICES_NO_ROOM;
        if (at == asked) break;
    }
    if (!ram_hold(m, at, DEVICES_SIZE, false)) return RAM_DEVICES_NO_ROOM;
    m->devices = (struct ram_range){ at, at + DEVICES_SIZE };
    return RAM_DEVICES_PLACED;
}

bool ram_from_tree(struct ram_map *m, const struct ram_boot *b, struct ram_fault *f) {
    ram_map_init(m);
    f->known = false;
    if (!add_banks(m, f)) return false;
    ram_limit(m, b->reach, SPAN_MAX, RAM_USED_MAX);

    static const char files[] = "the initial file system";
    u64 from = 0, to = 0;
    const enum dtb_reg r = dtb_chosen_initrd(&from, &to);
    if (r == DTB_REG_BAD) return wrong(f, files, CONTRADICTS, 0, 0);
    const u32 n = r == DTB_REG_OK ? 3 : 2;
    const struct loaded loaded[3] = {
        { "the kernel", b->image, "lies over the kernel" },
        { "the device tree", { b->tree, b->tree + b->tree_size }, "lies over the device tree" },
        { files, { from, to }, "lies over the initial file system" },
    };
    if (!hold_firmwares(m, loaded, n, f)) return false;
    if (!lie_well(m, loaded, n, f)) {
        // Whoever asks this map where to write a line must not be sent into one of them: a
        // tree that leaves the kernel out of its RAM may name a device there.
        f->known = hold_loaded(m, loaded, n);
        return false;
    }

    // Page 0 is NULL to us. What lies before the kernel in its 2 MiB is whatever brought
    // it here.
    bool ok = !ram_covers(m, 0, PAGE_SIZE) || ram_hold(m, 0, PAGE_SIZE, false);
    const u64 block = b->image.start & ~(IMAGE_BLOCK - 1);
    ok = ok && ram_hold(m, block, b->image.end - block, false);
    ok = ok && hold_loaded(m, loaded, n);
    return ok || wrong(f, "what was loaded", TOO_MANY, 0, 0);
}
