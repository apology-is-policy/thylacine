// lib/dtb.c's dtb_wipe_seeds_in over blobs, for tools/test-dtb-seeds.py.
//
// Reads commands from its input, a line each, and answers each with a line, the
// command's exit status. A command runs in a child, so that a fault ends one:
//
//   list BLOB OUT    every node and property, as /hw would find them
//   wipe BLOB OUT    wipe two copies, compare them, write one to OUT
//
// Behind each copy lies what a step outside it runs into: the address
// sanitizer's red zone, or without it a page that is not mapped. Status: 0 done, 3 no tree,
// 4 the wipe refused it (OUT is written all the same: it says what was touched),
// 5 the reader contradicts itself, 6 the two copies differ, 2 anything else.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <thylacine/dtb.h>

#if defined(__SANITIZE_ADDRESS__)
#define SANITIZED 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define SANITIZED 1
#endif
#endif

// The end of a command. Its blobs are never freed, which a leak checker at exit()
// would take for its own answer.
static _Noreturn void quit(int status) {
    fflush(NULL);
    _exit(status);
}

static unsigned char *room(size_t len) {
#ifdef SANITIZED
    return malloc(len);
#else
    size_t page = (size_t)sysconf(_SC_PAGESIZE), whole = (len + page - 1) / page * page;
    unsigned char *p = mmap(NULL, whole + page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED || mprotect(p + whole, page, PROT_NONE) != 0) return NULL;
    return p + ((whole - len) & ~(size_t)7);     // a blob is aligned to eight
#endif
}

static unsigned char *load(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f || fseek(f, 0, SEEK_END) != 0) quit(2);
    *len = (size_t)ftell(f);
    rewind(f);
    unsigned char *p = room(*len);
    if (!p || fread(p, 1, *len, f) != *len) quit(2);
    fclose(f);
    return p;
}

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
    bool done = dtb_wipe_seeds_in(copy, orig);
    if (memcmp(copy, orig, len) != 0) return 6;
    if (done && (dtb_get_chosen_kaslr_seed() != 0 || dtb_get_chosen_rng_seed() != 0)) return 5;
    if (fwrite(copy, 1, len, out) != len || fclose(out) != 0) return 2;
    return done ? 0 : 4;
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
