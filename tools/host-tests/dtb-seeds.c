// lib/dtb.c's dtb_wipe_seeds_in over one blob, for tools/test-dtb-seeds.py.
//
//   dtb-seeds list BLOB        every node and property, as /hw would find them
//   dtb-seeds wipe BLOB OUT    wipe two copies, compare them, write one to OUT
//
// Each copy is an allocation of the blob's exact size, so that the address
// sanitizer sees a step outside it. Exit: 0 done, 3 no tree, 4 wipe refused,
// 5 the reader contradicts itself, 6 the two copies differ, 2 anything else.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <thylacine/dtb.h>

static unsigned char *load(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f || fseek(f, 0, SEEK_END) != 0) exit(2);
    *len = (size_t)ftell(f);
    rewind(f);
    unsigned char *p = malloc(*len);
    if (!p || fread(p, 1, *len, f) != *len) exit(2);
    fclose(f);
    return p;
}

static u32 word(const unsigned char *p) {
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
}

// Every entry must be found again by the offset the iteration gave it.
static void list(u32 node, int depth) {
    u32 cursor = 0;
    struct dtb_node_entry e;
    while (dtb_node_iter(node, &cursor, &e)) {
        printf("%*s%s", 2 * depth, "", e.name);
        if (e.is_node) {
            const char *name;
            u32 parent;
            if (!dtb_node_at(e.off, &name, NULL) || strcmp(name, e.name) != 0) exit(5);
            if (!dtb_node_parent(e.off, &parent) || parent != node) exit(5);
            printf(" {\n");
            list(e.off, depth + 1);
        } else {
            const char *name;
            const u8 *data;
            u32 len;
            if (!dtb_prop_at(e.off, &name, &data, &len)) exit(5);
            if (strcmp(name, e.name) != 0 || data != e.data || len != e.datalen) exit(5);
            printf(" =");
            for (u32 i = 0; i < len; i++) printf(" %02x", data[i]);
            printf("\n");
        }
    }
}

int main(int argc, char **argv) {
    if (argc < 3) return 2;
    size_t len;
    unsigned char *copy = load(argv[2], &len);
    if (len < 40 || !dtb_init((paddr_t)(uintptr_t)copy)) return 3;
    if (strcmp(argv[1], "list") == 0) {
        list(DTB_NODE_ROOT, 0);
        return 0;
    }
    if (argc != 4) return 2;
    unsigned char *orig = load(argv[2], &len);
    u32 off = word(copy + 8);
    if (off > len) off = 0;     // the wipe must refuse such a header by itself
    bool done = dtb_wipe_seeds_in(copy + off, orig + off);
    if (memcmp(copy, orig, len) != 0) return 6;
    if (done && (dtb_get_chosen_kaslr_seed() != 0 || dtb_get_chosen_rng_seed() != 0)) return 5;
    FILE *f = fopen(argv[3], "wb");
    if (!f || fwrite(copy, 1, len, f) != len || fclose(f) != 0) return 2;
    return done ? 0 : 4;
}
