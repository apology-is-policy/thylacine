// arch/arm64/firstmap.c for tools/test-first-map.py: ROUNDS SEED.
//
// Each round takes an image that lies in its 2 MiB as the kernel does, with guards in it,
// and a device tree of up to 2 MiB that shares no byte with it, near it or near a multiple
// of 2 MiB or 1 GiB. The tables are walked from the root down, and every leaf that is
// there has to be one that the two say, and each of those has to be there. A table's
// address is its own pointer, as in the kernel with the MMU off.
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <thylacine/extinction.h>
#include <thylacine/page.h>

#include "firstmap.h"

#define BLOCK (1ull << 21)
#define GIB (1ull << 30)
#define TOP (512ull << 30)
#define SLICES 8u
#define LEAF(pa) ((pa) | PTE_KERN_RO)

static u64 seed, state;
static u64 root[512] __attribute__((aligned(4096))), pool[FIRSTMAP_TABLES + 1][512] __attribute__((aligned(4096)));
static u64 images[SLICES * 512] __attribute__((aligned(4096))), before[SLICES * 512];
static struct ram_range image, tree;
static u64 leaves, same_block, two_gibs, full;

static u64 any(u64 below) {             // splitmix64
    u64 z = (state += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return (z ^ (z >> 31)) % below;
}

static _Noreturn void differ(const char *what, ...) {
    va_list ap;
    va_start(ap, what);
    printf("FAIL round seed %llu: ", (unsigned long long)seed);
    vprintf(what, ap);
    printf(" (image %llx-%llx, tree %llx-%llx)\n", (unsigned long long)image.start, (unsigned long long)image.end,
           (unsigned long long)tree.start, (unsigned long long)tree.end);
    exit(1);
}

void extinction(const char *msg) {
    differ("extinction: %s", msg);
}

static u64 *table(u64 entry) {
    if ((entry & 3u) != 3u) differ("%llx is no table", (unsigned long long)entry);
    return (u64 *)(uintptr_t)(entry & ~0xfffull);
}

static u64 expected(paddr_t pa) {
    if (pa >= tree.start && pa < tree.end) return LEAF(pa);
    return pa >= image.start && pa < image.end ? before[(pa - (image.start & ~(BLOCK - 1))) / PAGE_SIZE] : 0;
}

static void walk(void) {
    u64 found = 0, wanted = (tree.end - tree.start) / PAGE_SIZE;
    for (paddr_t pa = image.start; pa < image.end; pa += PAGE_SIZE) wanted += expected(pa) != 0;
    for (u64 i = 0; i < 512; i++) {
        if (!root[i]) continue;
        const u64 *l1 = table(root[i]);
        for (u64 j = 0; j < 512; j++) {
            if (!l1[j]) continue;
            const u64 *l2 = table(l1[j]);
            for (u64 k = 0; k < 512; k++) {
                if (!l2[k]) continue;
                const u64 *l3 = table(l2[k]);
                for (u64 p = 0; p < 512; p++) {
                    const paddr_t va = (i << 39) + (j << 30) + (k << 21) + (p << 12);
                    if (l3[p] != expected(va)) differ("%llx is %llx", (unsigned long long)va, (unsigned long long)l3[p]);
                    found += l3[p] != 0;
                }
            }
        }
    }
    if (found != wanted) differ("%llu pages and not %llu", (unsigned long long)found, (unsigned long long)wanted);
    leaves += found;
}

static void round_of(u64 max_blocks) {
    static const u64 step[] = { BLOCK, GIB };
    memset(root, 0, sizeof root);
    memset(pool, 0, sizeof pool);
    memset(images, 0, sizeof images);
    // The last blocks of a GiB now and then, so that the image goes on in the next.
    image.start = any(any(4) ? 8 : 500) * GIB + (any(2) ? any(512) : 511 - any(4)) * BLOCK + 0x80000;
    image.end = image.start + (1 + any((max_blocks * BLOCK - 0x80000) / PAGE_SIZE)) * PAGE_SIZE;
    do {
        const u64 size = (any(3) ? any(64) : any(512)) * 4096 + 40 + any(4000);
        const u64 near = any(3) ? image.start + any(6) * BLOCK - BLOCK : any(TOP / BLOCK) * BLOCK;
        const u64 unit = step[any(2)], edge = (image.start / unit + any(4)) * unit;
        const u64 at = (any(4) ? near : edge) + (any(2) ? any(BLOCK) : 0) - (any(2) ? any(size) : 0);
        tree.start = at & ~7ull & ~0xfffull;
        tree.end = (at + size + PAGE_SIZE - 1) & ~0xfffull;
    } while (tree.end > TOP || tree.start >= tree.end || tree.end - tree.start > BLOCK + PAGE_SIZE ||
             (tree.start < image.end && image.start < tree.end));
    for (paddr_t pa = image.start; pa < image.end; pa += PAGE_SIZE)
        if (any(16)) images[(pa - (image.start & ~(BLOCK - 1))) / PAGE_SIZE] = pa | (any(2) ? PTE_KERN_TEXT : PTE_KERN_RW);
    memcpy(before, images, sizeof images);

    struct firstmap f = { root, image, images, pool, 0 };
    if (!firstmap_image(&f)) differ("the image finds no room");
    for (paddr_t pa = tree.start; pa < tree.end; pa += PAGE_SIZE)
        if (!firstmap_page(&f, pa, PTE_KERN_RO)) differ("%llx finds no room", (unsigned long long)pa);
    if (memcmp(before, images, sizeof images)) differ("the image's own tables were written to");
    if (f.used == FIRSTMAP_TABLES) {
        // None is left, and a page far from both would want two.
        const paddr_t far = (image.start / GIB + 256) % 512 * GIB + GIB / 2;
        if (tree.start / GIB != far / GIB && tree.end / GIB != far / GIB && firstmap_page(&f, far, PTE_KERN_RO))
            differ("a page was mapped with a table more than there are");
    }
    if (f.used > FIRSTMAP_TABLES) differ("%u tables are taken", f.used);
    for (u64 i = 0; i < 512; i++)
        if (pool[FIRSTMAP_TABLES][i]) differ("a table more than there are");
    walk();
    // What is there is not written over.
    if (firstmap_page(&f, tree.start, PTE_KERN_RW)) differ("the tree's first page was mapped twice");
    if (expected(image.start) && firstmap_page(&f, image.start, PTE_KERN_RW)) differ("the image's first page was mapped twice");
    if (firstmap_image(&f)) differ("the image was mapped twice");
    same_block += (tree.start / BLOCK <= (image.end - 1) / BLOCK && (tree.end - 1) / BLOCK >= image.start / BLOCK);
    two_gibs += tree.start / GIB != (tree.end - 1) / GIB;
    full += f.used == FIRSTMAP_TABLES;
}

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    const u64 rounds = strtoull(argv[1], NULL, 10), first = strtoull(argv[2], NULL, 10) * 1000000;
    for (u64 i = 0; i < rounds; i++) {
        state = seed = first + i;
        round_of(1 + any(SLICES - 1));
    }
    printf("leaves %llu same-block %llu two-gibs %llu all-tables %llu\n", (unsigned long long)leaves,
           (unsigned long long)same_block, (unsigned long long)two_gibs, (unsigned long long)full);
    return 0;
}
