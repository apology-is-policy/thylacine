// See ramtree.h. Firmware's holds go in first, so that what the loader placed can be
// asked against them alone; ours come after.

#include "ramtree.h"

#include <thylacine/dtb.h>
#include <thylacine/page.h>

// The span decides how many frames there are, whatever the banks have in them: 16 GiB
// are 192 MiB of frames.
#define SPAN_MAX (16ull << 30)

#define IMAGE_BLOCK (2ull << 20)

static bool wrong(struct ram_fault *f, const char *who, const char *why, u64 start, u64 size) {
    *f = (struct ram_fault){ who, why, start, size };
    return false;
}

static const char CONTRADICTS[] = "contradicts itself in the device tree";
static const char TOO_MANY[] = "finds no place in the map of memory";

static bool add_banks(struct ram_map *m, struct ram_fault *f) {
    static const char who[] = "a bank of memory";
    for (u32 i = 0;; i++) {
        u64 pa = 0, size = 0;
        const enum dtb_reg r = dtb_memory_reg(i, &pa, &size);
        if (r == DTB_REG_NONE) break;
        if (r == DTB_REG_BAD) return wrong(f, who, CONTRADICTS, i, 0);
        if (!ram_add_bank(m, pa, size)) return wrong(f, who, TOO_MANY, pa, size);
    }
    return m->banks.n != 0 || wrong(f, "the memory", "is not in the device tree", 0, 0);
}

static bool hold_firmwares(struct ram_map *m, struct ram_fault *f) {
    static const char table[] = "an entry of the table of reserved memory";
    u64 pa = 0, size = 0;
    for (u32 i = 0;; i++) {
        const enum dtb_reg r = dtb_memreserve(i, &pa, &size);
        if (r == DTB_REG_NONE) break;
        if (r == DTB_REG_BAD) return wrong(f, table, CONTRADICTS, i, 0);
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
        if (!ram_hold(m, pa, 8, false)) return wrong(f, word, TOO_MANY, pa, 8);
    }
}

static bool meet(struct ram_range a, struct ram_range b) {
    return a.start < b.end && b.start < a.end;
}

bool ram_from_tree(struct ram_map *m, const struct ram_boot *b, struct ram_fault *f) {
    ram_map_init(m);
    if (!add_banks(m, f)) return false;
    ram_limit(m, b->reach, SPAN_MAX, RAM_USED_MAX);
    if (!hold_firmwares(m, f)) return false;

    u64 from = 0, to = 0;
    const u32 n = dtb_get_chosen_initrd(&from, &to) ? 3 : 2;
    const struct {
        const char *who;
        struct ram_range at;
        const char *over;           // what the next ones say that lie on it
    } loaded[3] = {
        { "the kernel", b->image, "lies over the kernel" },
        { "the device tree", { b->tree, b->tree + b->tree_size }, "lies over the device tree" },
        { "the initial file system", { from, to }, "" },
    };
    for (u32 i = 0; i < n; i++) {
        const u64 start = loaded[i].at.start, size = loaded[i].at.end - start;
        if (!ram_covers(m, start, size))
            return wrong(f, loaded[i].who, "does not lie in one bank of the memory in use", start, size);
        if (ram_meets_nomap(m, start, size))
            return wrong(f, loaded[i].who, "lies where firmware allows no map", start, size);
        // Firmware may name the tree and the file system in its own table.
        if (i == 0 && ram_meets_held(m, start, size))
            return wrong(f, loaded[i].who, "lies over memory that firmware keeps", start, size);
        for (u32 k = 0; k < i; k++)
            if (meet(loaded[k].at, loaded[i].at)) return wrong(f, loaded[i].who, loaded[k].over, start, size);
    }

    // Page 0 is NULL to us. What lies before the kernel in its 2 MiB is whatever brought
    // it here.
    bool ok = !ram_covers(m, 0, PAGE_SIZE) || ram_hold(m, 0, PAGE_SIZE, false);
    const u64 block = b->image.start & ~(IMAGE_BLOCK - 1);
    ok = ok && ram_hold(m, block, b->image.end - block, false);
    for (u32 i = 1; i < n; i++)
        ok = ok && ram_hold(m, loaded[i].at.start, loaded[i].at.end - loaded[i].at.start, false);
    return ok || wrong(f, "what was loaded", TOO_MANY, 0, 0);
}
