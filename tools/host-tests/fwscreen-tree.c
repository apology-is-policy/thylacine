// Where the firmware is asked for a picture, by a device tree, for tools/test-fwscreen-tree.py: the real
// arch/arm64/fwscreen_tree.c over lib/dtb.c, mm/ramtree.c and mm/rammap.c.
//
// Its input has a line "BLOB OUT PAGE REACH" for each tree, numbers in hex; each is answered with a line, the status. OUT
// gets "mailbox AT", "page AT" as the firmware has it, "window BUS>ADDRESS+SIZE", or "no: " and why; and a line "held FIRST-END"
// for each run of pages that the display's registers touch. Status: 0 done, 5 something was written without an answer, 2 anything else.
#include <thylacine/dtb.h>
#include <thylacine/page.h>

#include "../../mm/ramtree.h"
#include "../../arch/arm64/fwscreen_tree.h"

#include "dtb/blob.h"

static int board(const char *in, const char *to, paddr_t page, paddr_t reach) {
    size_t len;
    unsigned char *blob = load(in, &len);
    FILE *out = fopen(to, "w");
    if (!out || !dtb_init((paddr_t)(uintptr_t)blob)) return 2;
    static struct ram_map m;
    struct ram_fault f;
    const struct ram_boot b = { { 0x80000, 0x792000 }, 0x1000000, 0x5000, 9ull << 30 };
    if (!ram_from_tree(&m, &b, &f)) return 2;
    struct fwscreen_regs r = { .mailbox = 77 };
    const char *const why = fwscreen_from_tree(&m, reach, page, &r);
    if (why && r.mailbox != 77) return 5;
    if (why) fprintf(out, "no: %s\n", why);
    else fprintf(out, "mailbox %llx\npage %x\nwindow %x>%llx+%llx\n", (unsigned long long)r.mailbox, r.page_bus, r.ram_bus, (unsigned long long)r.ram_pa, (unsigned long long)r.ram_size);
    // One list of whole pages, as the map of memory makes them of a hold.
    static struct ram_map held;
    ram_map_init(&held);
    for (u32 i = 0; fwscreen_display(i); i++)
        for (u32 node = DTB_NODE_NONE; dtb_next_compat(fwscreen_display(i), &node); )
            for (int k = 0; k < dtb_node_regs(node); k++) {
                u64 pa, size;
                if (dtb_node_reg(node, (u32)k, &pa, &size) == DTB_REG_OK && !ram_hold(&held, pa, size, false)) return 2;
            }
    for (u32 i = 0; i < held.held.n; i++) fprintf(out, "held %llx-%llx\n", (unsigned long long)held.held.r[i].start, (unsigned long long)held.held.r[i].end);
    return fclose(out) != 0 ? 2 : 0;
}

int main(void) {
    char in[1024], to[1024];
    unsigned long long page, reach;
    while (scanf("%1023s %1023s %llx %llx", in, to, &page, &reach) == 4) {
        const pid_t child = fork_a_case();
        if (child == 0) quit(board(in, to, page, reach));
        if (child < 0) return 2;
        const int rc = case_ended(child);
        if (rc != 0) return rc;
    }
    return 0;
}
