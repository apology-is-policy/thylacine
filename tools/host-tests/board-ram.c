// A board's memory from its tree to the buddy, for tools/test-board-ram.py: the real
// lib/dtb.c, mm/ramtree.c, mm/rammap.c and mm/buddy.c.
//
// Its input has a line "BLOB OUT IMAGE IMAGE_END TREE TREE_SIZE REACH" for each board,
// numbers in hex; each is answered with a line, the status. OUT gets the reason of a
// refusal, or the map: all RAM when it is not the banks, banks, held, nomap, the memory for devices or why there is none, the frames, the free runs, and the pages
// that are used and free. Then every page is taken from the buddy, one by one, and has
// to be a free one and to come once; and when all are back no block may lie over a page
// that was not free. No page of a board says that it is clean: nobody has wiped one. Status: 0 done,
// 5 the buddy did not agree, 2 anything else.
//
// With the argument "tables" the direct map's tables take their place before the frames do, as in
// the kernel, and are told in a line. (tools/test-ram-trees.py)
#include <thylacine/dtb.h>
#include <thylacine/extinction.h>
#include <thylacine/page.h>

#include "../../mm/buddy.h"
#include "../../mm/ramtree.h"
#include "../../arch/arm64/console_tree.h"
#include "../../arch/arm64/directmap.h"

#include "dtb/blob.h"

void extinction(const char *msg) {
    fprintf(stderr, "extinction: %s\n", msg);
    quit(7);
}

static void list(FILE *out, const char *what, const struct ram_list *l) {
    for (u32 i = 0; i < l->n; i++)
        fprintf(out, "%s %llx-%llx\n", what, (unsigned long long)l->r[i].start, (unsigned long long)l->r[i].end);
}

static int buddy_agrees(const struct ram_map *m, struct ram_range span) {
    const u64 pages = (span.end - span.start) / PAGE_SIZE;
    unsigned char *is_free = calloc(pages, 1);
    u64 count = 0;
    for (struct ram_range r = { 0, 0 }; ram_next_free(m, &r); )
        for (paddr_t pa = r.start; pa < r.end; pa += PAGE_SIZE, count++) is_free[(pa - span.start) / PAGE_SIZE] = 1;
    if (g_zone0.total_free_pages != count || count != ram_free_pages(m)) return 5;

    for (u64 i = 0; i < pages; i++) if (_g_struct_pages[i].flags & PG_CLEAN) return 5;

    struct page **taken = calloc(count + 1, sizeof(*taken));
    u64 n = 0;
    for (struct page *p; (p = buddy_alloc(&g_zone0, 0)) != NULL; n++) {
        unsigned char *f = &is_free[(page_to_pa(p) - span.start) / PAGE_SIZE];
        if (*f != 1) return 5;
        *f = 2;
        taken[n] = p;
    }
    if (n != count) return 5;
    // Back in no order, so that blocks of different sizes lie side by side.
    for (u64 state = count; n; n--) {
        state = state * 6364136223846793005ull + 1442695040888963407ull;
        const u64 k = (state >> 33) % n;
        buddy_free(&g_zone0, taken[k], 0);
        taken[k] = taken[n - 1];
    }
    if (g_zone0.total_free_pages != count) return 5;
    u64 in_blocks = 0;
    for (u64 i = 0; i < pages; i++) {
        const struct page *p = &_g_struct_pages[i];
        if (!(p->flags & PG_FREE)) continue;
        for (u64 k = i; k < i + (1ull << p->order); k++, in_blocks++)
            if (k >= pages || is_free[k] != 2) return 5;
    }
    return in_blocks == count ? 0 : 5;
}

static void console(FILE *out, const struct ram_map *m) {
    struct console_regs c;
    const enum console_state s = console_from_tree(m, 1ull << 40, &c);
    if (s == CONSOLE_FOUND && c.kind == UART_AUX) fprintf(out, "console %llx, switched at %llx\n", (unsigned long long)c.pa, (unsigned long long)c.power);
    else if (s == CONSOLE_FOUND && c.kind == UART_PL011 && c.power == 0) fprintf(out, "console %llx\n", (unsigned long long)c.pa);
    else if (s == CONSOLE_FOUND) fprintf(out, "console of no kind\n");
    else fprintf(out, "console: %s\n", console_state_str(s));
}

static int board(const char *in, const char *to, struct ram_boot b, bool tables) {
    size_t len;
    unsigned char *blob = load(in, &len);
    FILE *out = fopen(to, "w");
    if (!out || !dtb_init((paddr_t)(uintptr_t)blob)) return 2;
    static struct ram_map m;
    struct ram_fault f;
    if (!ram_from_tree(&m, &b, &f)) {
        fprintf(out, "%s %s\n", f.who, f.why);
        if (f.known) console(out, &m);
        return fclose(out) != 0 ? 2 : 0;
    }
    const enum ram_devices devices = ram_place_for_devices(&m);
    if (m.ram.n != m.banks.n || memcmp(m.ram.r, m.banks.r, m.ram.n * sizeof m.ram.r[0])) list(out, "ram", &m.ram);
    list(out, "bank", &m.banks);
    list(out, "held", &m.held);
    list(out, "nomap", &m.nomap);
    if ((devices == RAM_DEVICES_PLACED) != (m.devices.end != 0)) return 5;
    if (devices == RAM_DEVICES_PLACED) list(out, "devices", &(struct ram_list){ 1, { m.devices } });
    else if (devices != RAM_DEVICES_ANYWHERE) fprintf(out, "devices: %s\n", devices == RAM_DEVICES_NO_ROOM ? "no room" : "contradicts itself");
    if (tables) {
        struct directmap d = { .ram = &m, .image = { b.image.start, (b.image.end + PAGE_SIZE - 1) & ~(paddr_t)(PAGE_SIZE - 1) } };
        const u64 bytes = (u64)directmap_tables(&d) * PAGE_SIZE;
        if (!ram_find(&m, bytes, PAGE_SIZE, 0, &d.tables) || !ram_hold(&m, d.tables, bytes, false)) {
            fprintf(out, "no room for the tables\n");
            return fclose(out) != 0 ? 2 : 0;
        }
        fprintf(out, "tables %llx-%llx\n", (unsigned long long)d.tables, (unsigned long long)(d.tables + bytes));
    }
    struct ram_range span, frames;
    if (!ram_place_frames(&m, sizeof(struct page), &span, &frames)) {
        fprintf(out, "no room for the frames\n");
        console(out, &m);
        return fclose(out) != 0 ? 2 : 0;
    }
    fprintf(out, "frames %llx-%llx\n", (unsigned long long)frames.start, (unsigned long long)frames.end);
    for (struct ram_range r = { 0, 0 }; ram_next_free(&m, &r); )
        fprintf(out, "free %llx-%llx\n", (unsigned long long)r.start, (unsigned long long)r.end);
    fprintf(out, "pages %llu\n", (unsigned long long)ram_pages(&m));
    console(out, &m);
    if (fclose(out) != 0) return 2;

    struct page *pages = (struct page *)(void *)room((span.end - span.start) / PAGE_SIZE * sizeof(struct page));
    if (!pages) return 2;
    buddy_zone_init(&g_zone0, span.start, span.end, pages);
    for (struct ram_range r = { 0, 0 }; ram_next_free(&m, &r); ) buddy_free_region(&g_zone0, r.start, r.end);
    return buddy_agrees(&m, span);
}

int main(int argc, char **argv) {
    const bool tables = argc == 2 && strcmp(argv[1], "tables") == 0;
    char in[1024], to[1024];
    unsigned long long v[5];
    while (scanf("%1023s %1023s %llx %llx %llx %llx %llx", in, to, &v[0], &v[1], &v[2], &v[3], &v[4]) == 7) {
        const pid_t child = fork_a_case();
        if (child == 0) quit(board(in, to, (struct ram_boot){ { v[0], v[1] }, v[2], v[3], v[4] }, tables));
        if (child < 0) return 2;
        const int rc = case_ended(child);
        if (rc != 0) return rc;
    }
    return 0;
}
