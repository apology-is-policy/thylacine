// What lib/dtb.c says of a board's tree, for tools/test-board-tree.py.
//
// The arguments are the INTIDs to ask for, in order, and then the kinds of node. Its input has a line "SHIFT BLOB
// OUT" for each tree, SHIFT being how far past eight bytes the blob is to lie; each
// is answered with a line, the status. A tree is read in a child, so that a fault
// ends one. OUT gets one line for each answer of the reader:
//
//   health N                  dtb_init's reason, 0 for a sound tree; else nothing more
//   bank, away                every bank of memory, ours or somebody else's
//   hold                      the header's table of reserved memory
//   keep NAME nomap reusable  a child of /reserved-memory, with its registers
//   node NAME on|off|other N       each node, and the number of its registers
//   line INTID level|edge     its interrupt, when that is a shared line of the GIC
//   clock NAME WHICH, mailbox NAME      who gives the node its one clock, its one mailbox
//   reach NAME DEVICE>, each            the memory that the devices of a bus with `dma-ranges` go to and by which address, up to the first piece that is bad
//   trigger INTID level|edge|disputed   each shared line that some node names; `trigger unreadable` when one of the others may be named where it cannot be read
//   intx DEV PIN INTID level|edge       the lines of the PCI host's functions
//   window 32|64 ADDRESS+SIZE           its windows for BARs
//   kind, each                dtb_get_compat_reg_n and dtb_for_each_compat_reg
//   initrd
//   cpus N, cpu NUMBER psci|spin AT|unnamed|other CAPACITY   the CPUs that are on, by number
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

static int cpus(FILE *out) {
    struct dtb_cpu cpu = { .capacity = 77 };
    const u32 n = dtb_cpu_count();
    fprintf(out, "cpus %u\n", n);
    for (u32 i = 0; i < n && i < DTB_MAX_CPUS; i++) {
        if (!dtb_cpu(i, &cpu)) return 5;
        if (cpu.mpidr == DTB_CPU_NO_NUMBER) fprintf(out, "cpu none");
        else fprintf(out, "cpu %llx", (unsigned long long)cpu.mpidr);
        if (cpu.start == DTB_CPU_SPIN) fprintf(out, " spin %llx", (unsigned long long)cpu.release);
        else fprintf(out, " %s", cpu.start == DTB_CPU_PSCI ? "psci" : cpu.start == DTB_CPU_UNNAMED ? "unnamed" : "other");
        fprintf(out, " %u\n", cpu.capacity);
    }
    cpu.capacity = 77;
    return dtb_cpu(n, &cpu) || dtb_cpu(DTB_MAX_CPUS, &cpu) || dtb_cpu(0, NULL) || cpu.capacity != 77 || dtb_cpu_count() != n ? 5 : 0;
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
    struct dtb_memory m = { .node = DTB_NODE_NONE };
    u32 next = 0;
    if (!sound) {
        u32 node = DTB_NODE_NONE, intid;
        bool level;
        struct dtb_reserved r = { .node = DTB_NODE_NONE };
        const bool silent = dtb_cpu_count() == 0 && !dtb_cpu(0, &(struct dtb_cpu){ 0 }) && !dtb_node_spi(4, 4, &intid, &level) && !dtb_node_clock(4, &node, &intid) && !dtb_timer_ppi(4, &intid) && dtb_stdout(&node) != DTB_REG_OK && !dtb_next_node(&node) && !dtb_next_dma_bus(&node) && !dtb_node_mailbox(4, &node) && dtb_dma_window(4, 0, &a, &a, &b) == DTB_REG_BAD && !dtb_next_reserved(&r) && dtb_next_memory(&m) != DTB_REG_OK &&
                            dtb_next_memreserve(&next, &a, &b) != DTB_REG_OK && dtb_chosen_initrd(&a, &b) != DTB_REG_OK;
        return fclose(out) != 0 ? 2 : silent ? 0 : 5;
    }
    enum dtb_reg r = DTB_REG_OK;
    while (r == DTB_REG_OK && (r = dtb_next_memory(&m)) != DTB_REG_NONE) {
        fprintf(out, r == DTB_REG_BAD || m.ours ? "bank" : "away");
        say(out, r, m.pa, m.size);
        fprintf(out, "\n");
    }
    while ((r = dtb_next_memreserve(&next, &a, &b)) != DTB_REG_NONE) {
        fprintf(out, "hold");
        say(out, r, a, b);
        fprintf(out, "\n");
        if (r == DTB_REG_BAD) break;
    }
    for (struct dtb_reserved r = { .node = DTB_NODE_NONE }; dtb_next_reserved(&r); ) {
        fprintf(out, "keep %s%s%s", r.name, r.nomap ? " nomap" : "", r.reusable ? " reusable" : "");
        registers(out, r.node);
    }
    // The choice of gic_init.
    u32 gic = DTB_NODE_NONE;
    if (!dtb_first_enabled("arm,gic-v3", &gic) && !dtb_first_enabled("arm,gic-400", &gic) &&
        !dtb_first_enabled("arm,cortex-a15-gic", &gic)) gic = DTB_NODE_NONE;
    for (u32 node = DTB_NODE_NONE; dtb_next_node(&node); ) {
        const char *name;
        if (!dtb_node_at(node, &name, NULL)) return 5;
        const enum dtb_state state = dtb_node_state(node);
        if (dtb_node_enabled(node) != (state == DTB_STATE_ON)) return 5;
        fprintf(out, "node %s %s", *name ? name : "/", state == DTB_STATE_ON ? "on" : state == DTB_STATE_OFF ? "off" : "other");
        registers(out, node);
        u32 intid = 7;
        bool level;
        if (dtb_node_spi(node, gic, &intid, &level)) fprintf(out, "line %u %s\n", intid, level ? "level" : "edge");
        else if (intid != 7) return 5;
        u32 from = 7, which = 7;
        if (dtb_node_clock(node, &from, &which)) {
            if (!dtb_node_at(from, &name, NULL)) return 5;
            fprintf(out, "clock %s %u\n", *name ? name : "/", which);
        } else if (from != 7 || which != 7) return 5;
        u32 box = 7;
        if (dtb_node_mailbox(node, &box)) {
            if (!dtb_node_at(box, &name, NULL)) return 5;
            fprintf(out, "mailbox %s\n", *name ? name : "/");
        } else if (box != 7) return 5;
    }
    for (u32 bus = DTB_NODE_NONE; dtb_next_dma_bus(&bus); ) {
        const char *name;
        if (!dtb_node_at(bus, &name, NULL)) return 5;
        fprintf(out, "reach %s", *name ? name : "/");
        u64 dev = 0;
        r = DTB_REG_OK;
        for (u32 i = 0; r == DTB_REG_OK && (r = dtb_dma_window(bus, i, &dev, &a, &b)) != DTB_REG_NONE; i++) {
            if (r == DTB_REG_OK && b != 0) fprintf(out, " %llx>%llx+%llx", (unsigned long long)dev, (unsigned long long)a, (unsigned long long)b);
            else fprintf(out, r == DTB_REG_OK ? " none" : " bad");
        }
        fprintf(out, "\n");
    }
    static const char *const said[] = { "", "edge", "level", "disputed" };
    bool unread = false;
    for (; *kinds && **kinds >= '0' && **kinds <= '9'; kinds++) {
        const u32 intid = (u32)strtoul(*kinds, NULL, 10);
        const enum dtb_line l = gic != DTB_NODE_NONE ? dtb_line_of(gic, intid) : DTB_LINE_UNNAMED;
        if (l == DTB_LINE_UNREADABLE) unread = true;
        else if (l != DTB_LINE_UNNAMED) fprintf(out, "trigger %u %s\n", intid, said[l]);
    }
    if (unread) fprintf(out, "trigger unreadable\n");
    for (u32 dev = 0; dev < 8; dev++) for (u32 pin = 0; pin < 6; pin++) {
        u32 intid = 7;
        bool level;
        if (!dtb_pci_intx_route((u8)dev, (u8)pin, &intid)) { if (intid != 7) return 5; continue; }
        if (!dtb_pci_intid_is_level(intid, &level)) return 5;
        fprintf(out, "intx %u %u %u %s\n", dev, pin, intid, level ? "level" : "edge");
    }
    if (dtb_pci_mem_window(&a, &b)) fprintf(out, "window 32 %llx+%llx\n", (unsigned long long)a, (unsigned long long)b);
    if (dtb_pci_mem_window64(&a, &b)) fprintf(out, "window 64 %llx+%llx\n", (unsigned long long)a, (unsigned long long)b);
    for (char **k = kinds; *k; k++) kind(out, *k);
    if ((r = dtb_chosen_initrd(&a, &b)) == DTB_REG_OK)
        fprintf(out, "initrd %llx-%llx\n", (unsigned long long)a, (unsigned long long)b);
    else if (r == DTB_REG_BAD)
        fprintf(out, "initrd bad\n");
    u32 timer = 7;
    if (dtb_timer_ppi(gic, &timer)) fprintf(out, "timer %u\n", timer);
    else if (timer != 7) return 5;
    u32 console;
    if ((r = dtb_stdout(&console)) == DTB_REG_OK) {
        const char *name;
        if (!dtb_node_at(console, &name, NULL)) return 5;
        fprintf(out, "stdout %s\n", *name ? name : "/");
    } else if (r == DTB_REG_BAD)
        fprintf(out, "stdout bad\n");
    if (cpus(out) != 0) return 5;
    return fclose(out) != 0 ? 2 : 0;
}

int main(int argc, char **argv) {
    (void)argc;
    char in[1024], to[1024];
    size_t shift;
    if (dtb_init(0) || dtb_health() != DTB_ABSENT) return 5;
    while (scanf("%zu %1023s %1023s", &shift, in, to) == 3) {
        const pid_t child = fork_a_case();
        if (child == 0) quit(show(shift, in, to, argv + 1));
        if (child < 0) return 2;
        const int rc = case_ended(child);
        if (rc != 0) return rc;
    }
    return 0;
}
