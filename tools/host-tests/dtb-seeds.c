// lib/dtb.c's dtb_wipe_seeds_in over blobs, for tools/test-dtb-seeds.py.
//
// Reads commands from its input, a line each, and answers each with a line, the
// command's exit status. A command runs in a child, so that a fault ends one:
//
//   list BLOB OUT    every node and property, as /hw would find them
//   wipe BLOB OUT    wipe two copies, compare them, write one to OUT
//
// Status: 0 done, 3 dtb_init refuses the tree, 5 the reader contradicts itself, 6 the two copies differ, 2 anything else.
#include <thylacine/dtb.h>

#include "dtb/blob.h"

// Every entry must be found again by the offset the iteration gave it.
static void list(FILE *out, u32 node, int depth) {
    u32 cursor = 0;
    struct dtb_node_entry e;
    while (dtb_node_iter(node, &cursor, &e)) {
        const char *name;
        fprintf(out, "%*s%s", 2 * depth, "", e.name);
        if (e.is_node) {
            u32 parent;
            if (!dtb_node_at(e.off, &name, NULL) || strcmp(name, e.name) != 0) quit(5);
            if (!dtb_node_parent(e.off, &parent) || parent != node) quit(5);
            fprintf(out, " {\n");
            list(out, e.off, depth + 1);
        } else {
            const u8 *data;
            u32 len;
            if (!dtb_prop_at(e.off, &name, &data, &len)) quit(5);
            if (strcmp(name, e.name) != 0 || data != e.data || len != e.datalen) quit(5);
            fprintf(out, " =");
            for (u32 i = 0; i < len; i++) fprintf(out, " %02x", data[i]);
            fprintf(out, "\n");
        }
    }
}

static int command(const char *what, const char *in, const char *to) {
    size_t len;
    unsigned char *copy = load(in, &len), *orig = load(in, &len);
    if (len < 40 || !dtb_init((paddr_t)(uintptr_t)copy)) return 3;
    FILE *out = fopen(to, "wb");
    if (!out) return 2;
    if (strcmp(what, "list") == 0) {
        list(out, DTB_NODE_ROOT, 0);
        return fclose(out) != 0 ? 2 : 0;
    }
    if (strcmp(what, "wipe") != 0) return 2;
    dtb_wipe_seeds_in(copy, orig);
    if (memcmp(copy, orig, len) != 0) return 6;
    if ((dtb_get_chosen_kaslr_seed() != 0 || dtb_get_chosen_rng_seed() != 0)) return 5;
    if (fwrite(copy, 1, len, out) != len || fclose(out) != 0) return 2;
    return 0;
}

int main(void) {
    char what[8], in[1024], to[1024];
    while (scanf("%7s %1023s %1023s", what, in, to) == 3) {
        int status;
        pid_t child = fork();
        if (child == 0) quit(command(what, in, to));
        if (child < 0 || waitpid(child, &status, 0) != child) return 2;
        printf("%d\n", WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status));
        fflush(stdout);
    }
    return 0;
}
