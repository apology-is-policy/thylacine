// What lib/dtb.c says of a board's tree, for tools/test-board-tree.py.
//
// The arguments are the kinds of node to ask for. Its input has a line "SHIFT BLOB
// OUT" for each tree, SHIFT being how far past eight bytes the blob is to lie; each
// is answered with a line, the status. A tree is read in a child, so that a fault
// ends one. OUT gets one line for each answer of the reader:
//
//   health N                  dtb_init's reason, 0 for a sound tree; else nothing more
//   bank, first               every bank of memory, and what dtb_get_memory says
//   hold                      the header's table of reserved memory
//   keep NAME nomap reusable  a child of /reserved-memory, with its registers
//   node NAME on|off N        each node, and the number of its registers
//   kind, each                dtb_get_compat_reg_n and dtb_for_each_compat_reg
//   initrd
//
// Registers are ADDRESS+SIZE in hex, "none" or "bad". Status: 0 done, 5 the reader
// contradicts itself, 2 anything else.
#include <thylacine/dtb.h>

#include "dtb/blob.h"

static void say(FILE *out, enum dtb_reg r, u64 pa, u64 size) {
    if (r == DTB_REG_OK) fprintf(out, " %llx+%llx", (unsigned long long)pa, (unsigned long long)size);
    else fprintf(out, r == DTB_REG_NONE ? " none" : " bad");
}

static void registers(FILE *out, u32 node) {
    u64 pa, size;
    const int n = dtb_node_regs(node);
    fprintf(out, " %d", n);
    for (int i = 0; i < n; i++) {
        const enum dtb_reg r = dtb_node_reg(node, (u32)i, &pa, &size);
        say(out, r, pa, size);
    }
    if (dtb_node_reg(node, n < 0 ? 0 : (u32)n, &pa, &size) != (n < 0 ? DTB_REG_BAD : DTB_REG_NONE)) quit(5);
    fprintf(out, "\n");
}

static void all(FILE *out, const char *what, enum dtb_reg (*ask)(u32, u64 *, u64 *)) {
    for (u32 i = 0;; i++) {
        u64 pa, size;
        const enum dtb_reg r = ask(i, &pa, &size);
        if (r == DTB_REG_NONE) return;
        fprintf(out, "%s", what);
        say(out, r, pa, size);
        fprintf(out, "\n");
        if (r == DTB_REG_BAD) return;
    }
}

struct each { FILE *out; u32 seen, stop; };

static int one(u32 idx, u64 base, u64 size, void *arg) {
    struct each *e = arg;
    if (idx != e->seen++) quit(5);
    if (e->out) say(e->out, DTB_REG_OK, base, size);
    return e->seen == e->stop;
}

static void kind(FILE *out, const char *name) {
    u64 pa, size;
    u32 node = DTB_NODE_NONE;
    bool on = false;
    while (dtb_next_compat(name, &node)) on |= dtb_node_enabled(node);
    if (on != dtb_has_compat(name)) quit(5);
    if (!on) return;
    fprintf(out, "kind %s", name);
    for (u32 i = 0; dtb_get_compat_reg_n(name, i, &pa, &size); i++) say(out, DTB_REG_OK, pa, size);
    fprintf(out, "\neach %s", name);
    struct each whole = { .out = out }, first = { .stop = 1 };
    if (dtb_for_each_compat_reg(name, one, &whole) != whole.seen) quit(5);
    if (dtb_for_each_compat_reg(name, one, &first) != first.seen || first.seen != (whole.seen > 0)) quit(5);
    fprintf(out, "\n");
}

static int show(size_t shift, const char *in, const char *to, char **kinds) {
    size_t len;
    unsigned char *blob = load(in, &len);
    FILE *out = fopen(to, "w");
    if (!out) return 2;
    if (shift) {
        unsigned char *moved = room(len + 8);
        blob = memcpy(moved + shift, blob, len);
    }
    const bool sound = dtb_init((paddr_t)(uintptr_t)blob);
    fprintf(out, "health %d\n", dtb_health());
    if (sound != (dtb_health() == DTB_SOUND) || sound != dtb_is_ready()) return 5;
    u64 a = 0, b = 0;
    if (!sound) {
        u32 node = DTB_NODE_NONE;
        struct dtb_reserved r = { .node = DTB_NODE_NONE };
        const bool silent = !dtb_next_node(&node) && !dtb_next_reserved(&r) && !dtb_get_memory(&a, &b) &&
                            dtb_memreserve(0, &a, &b) != DTB_REG_OK && !dtb_get_chosen_initrd(&a, &b);
        return fclose(out) != 0 ? 2 : silent ? 0 : 5;
    }
    all(out, "bank", dtb_memory_reg);
    fprintf(out, "first");
    const bool any = dtb_get_memory(&a, &b);
    say(out, any ? DTB_REG_OK : DTB_REG_NONE, a, b);
    fprintf(out, "\n");
    all(out, "hold", dtb_memreserve);
    for (struct dtb_reserved r = { .node = DTB_NODE_NONE }; dtb_next_reserved(&r); ) {
        fprintf(out, "keep %s%s%s", r.name, r.nomap ? " nomap" : "", r.reusable ? " reusable" : "");
        registers(out, r.node);
    }
    for (u32 node = DTB_NODE_NONE; dtb_next_node(&node); ) {
        const char *name;
        if (!dtb_node_at(node, &name, NULL)) return 5;
        fprintf(out, "node %s %s", *name ? name : "/", dtb_node_enabled(node) ? "on" : "off");
        registers(out, node);
    }
    for (char **k = kinds; *k; k++) kind(out, *k);
    if (dtb_get_chosen_initrd(&a, &b))
        fprintf(out, "initrd %llx-%llx\n", (unsigned long long)a, (unsigned long long)b);
    return fclose(out) != 0 ? 2 : 0;
}

int main(int argc, char **argv) {
    (void)argc;
    char in[1024], to[1024];
    size_t shift;
    if (dtb_init(0) || dtb_health() != DTB_ABSENT) return 5;
    while (scanf("%zu %1023s %1023s", &shift, in, to) == 3) {
        int status;
        pid_t child = fork();
        if (child == 0) quit(show(shift, in, to, argv + 1));
        if (child < 0 || waitpid(child, &status, 0) != child) return 2;
        printf("%d\n", WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status));
        fflush(stdout);
    }
    return 0;
}
