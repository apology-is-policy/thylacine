#!/usr/bin/env python3
"""kfault8.py -- as kfault3.py: what the open of a union keeps for its listings."""
import re, subprocess, sys

S, PR, E, K, T = "kernel/syscall.c", "kernel/proc.c", "kernel/exec.c", "kernel/stalk.c", "kernel/test/test.c"
H, SP, Y = "kernel/handle.c", "kernel/spoor.c", "kernel/syscall.c"
OU, UR, FK = "stalk.an_open_union_is_counted", "stalk.union_readdir", "stalk.a_fork_with_an_open_srv_union"
AD, SG = "kernel/addrspace.c", "exec.a_segment_taken_whole_is_charged"
VD = "vivsock.a_directory_is_no_connection"
RI, LL, PO = "vivsock.a_refused_install_leaves_nothing", "stalk.a_listing_outlasts_the_close", "stalk.a_private_open_keeps_no_list"
WB, US, MG = "stalk.a_walks_memory_is_counted", "stalk.union_shortage_is_no_hole", "mycelium.groups"
# With a fault on, the checks that would end the kernel stand aside.
ASIDE = [
    (PR, "    if (__atomic_load_n(&p->call_pages, __ATOMIC_RELAXED))\n", "    if (!kf_on && __atomic_load_n(&p->call_pages, __ATOMIC_RELAXED))\n"),
    (PR, "pages, __ATOMIC_RELAXED) < pages)\n", "pages, __ATOMIC_RELAXED) < pages && !kf_on)\n"),
    (PR, "    if (__atomic_load_n(&p->exec_builder, __ATOMIC_RELAXED))\n", "    if (!kf_on && __atomic_load_n(&p->exec_builder, __ATOMIC_RELAXED))\n"),
    (PR, "    if (__atomic_load_n(&p->exec_builder, __ATOMIC_RELAXED) != current_thread())\n",
         "    if (!kf_on && __atomic_load_n(&p->exec_builder, __ATOMIC_RELAXED) != current_thread())\n"),
]
FAULTS = [   # file, test, name, old, new (# stands for the switch being on)
    (K, OU, "the call does not count the list", "    if (proc_call_charge(p, pages)) {\n        *paid = pages;", "    const u32 want = # ? 0u : pages;\n    if (proc_call_charge(p, want)) {\n        *paid = want;"),
    (K, OU, "the call keeps the count", "    proc_call_uncharge(p, snap_pages);\n    return quarry;", "    if (!#) proc_call_uncharge(p, snap_pages);\n    return quarry;"),
    (K, OU, "a refused one keeps the count", "    proc_call_uncharge(p, snap_pages);\n    return NULL;", "    if (!#) proc_call_uncharge(p, snap_pages);\n    return NULL;"),
    (H, OU, "no table pays", "(c->union_snap ? c->union_snap->pages : 0)", "(c->union_snap && !# ? c->union_snap->pages : 0)"),
    (H, OU, "the list outlives the descriptors", "    spoor_union_left(c);\n", "    if (!#) spoor_union_left(c);\n"),
    (H, OU, "any close ends the list", "    if (!spoor_fd_drop(c)) return 0;\n", "    if (!spoor_fd_drop(c)) { if (#) spoor_union_left(c); return 0; }\n"),
    (Y, OU, "a refused open leaves its Spoors", "        if (rc != 0) spoor_clunk(sp);\n        return rc != 0", "        if (rc != 0 && !#) spoor_clunk(sp);\n        return rc != 0"),
    (K, OU, "the handle keeps no twin", "        if (w->dc != h->dc ||", "        if (# || w->dc != h->dc ||"),
    (SP, OU, "a member's Spoors cost nothing", "sizeof(struct union_member) + 2u * sizeof(struct Spoor)", "sizeof(struct union_member) + (# ? 0u : 2u) * sizeof(struct Spoor)"),
    (Y, OU, "a listing that came too late reads as empty", "    if (!list)                                       return -T_E_BADF;", "    if (!list)                                       return # ? 0 : -T_E_BADF;"),
    (Y, UR, "a listing's members stay counted", "    union_list_unref(list);\n    proc_call_uncharge(p, pages);", "    union_list_unref(list);\n    if (!#) proc_call_uncharge(p, pages);"),
    (H, FK, "the child pays for a hole", "            holes += obj_held_pages(", "            if (!#) holes += obj_held_pages("),
    (AD, SG, "each piece of a cut block is paid for", "            if (vma_block_first(src_vma)) whole", "            if (# || vma_block_first(src_vma)) whole"),
    (Y, VD, "accept takes a directory", "    if (dsp->qid.type & QTDIR) {      // as for socket()'s ctl\n        handle_unreserve(", "    if (!# && (dsp->qid.type & QTDIR)) {\n        handle_unreserve("),
    (Y, VD, "connect takes a directory", "    if (dsp->qid.type & QTDIR) {      // as for socket()'s ctl\n        (void)viv_socktab_abort_connect(", "    if (!# && (dsp->qid.type & QTDIR)) {\n        (void)viv_socktab_abort_connect("),
    (Y, VD, "connect refused stays under way", "        (void)viv_socktab_abort_connect(tab, (s32)(s64)fd_raw, e->epoch);\n        spoor_clunk(dsp);", "        if (!#) (void)viv_socktab_abort_connect(tab, (s32)(s64)fd_raw, e->epoch);\n        spoor_clunk(dsp);"),
    (Y, VD, "socket takes a directory", "    if (ctl->qid.type & QTDIR) {", "    if (!# && (ctl->qid.type & QTDIR)) {"),
    (Y, VD, "the table keeps a directory", "if (rc >= 0 && (sp->qid.type & QTDIR)) {", "if (!# && rc >= 0 && (sp->qid.type & QTDIR)) {"),
    (Y, RI, "refused, socket keeps its row", "    if (irc != 0) {\n        viv_socktab_drop(", "    if (irc != 0) {\n        if (!#) viv_socktab_drop("),
    (Y, RI, "refused, accept says fault", "    why = irc;\n", "    if (!#) why = irc;\n"),
    (Y, LL, "a listing's members are nobody's", "const bool counted = proc_call_charge(p, pages);", "const bool counted = proc_call_charge(p, # ? 0u : pages);"),
    (Y, PO, "a private open keeps its list", "    if (rc == 0) spoor_union_forget(*out);", "    if (rc == 0 && !#) spoor_union_forget(*out);"),
    (Y, PO, "a program's resolution keeps its list", "    spoor_union_forget(quarry);", "    if (!#) spoor_union_forget(quarry);"),
]
SWEEP = """extern int kf_on;
__attribute__((weak)) int kf_on;
static void kf_sweep(void) {
    static const struct { const char *test, *name; } k[] = {
%s    };
    for (u32 pass = 0; pass < 3; pass++)
        for (u32 i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
            bool on = pass == 1, first = true;
            for (u32 j = 0; j < i; j++) first &= k[j].test != k[i].test;
            if (!on && !first) continue;
            for (int t = 0; g_tests[t].fn != NULL; t++) {
                const char *a = g_tests[t].name, *b = k[i].test;
                while (*a && *a == *b) { a++; b++; }
                if (*a != *b) continue;
                current_test = &g_tests[t];
                current_test->failed = false;
                kf_on = on ? (int)i + 1 : 0;
                current_test->fn();
                kf_on = 0;
                uart_puts(current_test->failed ? "\\nKF red   " : "\\nKF GREEN ");
                uart_puts(on ? k[i].name : pass ? "(afterwards)" : "(nothing planted)");
                uart_puts(" | "); uart_puts(k[i].test); uart_puts(" | ");
                uart_puts(current_test->failed ? current_test->fail_msg : "-");
                uart_puts("\\n");
                current_test->failed = false;
            }
        }
    extinction("KF sweep done");
}
"""
SW = re.compile(r"#(?![0-9])")         # "#100" is a comment's
tree, what = sys.argv[1], sys.argv[2]
FILES = sorted({f for f, *_ in FAULTS} | {f for f, *_ in ASIDE} | {T})
if what == "tests":
    print(len({f[1] for f in FAULTS}), len(FAULTS))
    sys.exit(0)
if what == "restore":
    sys.exit(subprocess.call(["git", "-C", tree, "checkout", "-q", "--", *FILES]))
src = {f: open(f"{tree}/{f}").read() for f in FILES}
bad = 0
for i, (f, test, name, old, new) in enumerate(FAULTS):
    if src[f].count(old) != 1 or f'"{test}"' not in src[T] or len(SW.findall(new)) != 1:
        bad = 1
        print(f"{i + 1} {name}: text found {src[f].count(old)} times in {f}")
for f, old, new in ASIDE:
    if src[f].count(old) != 1:
        bad = 1
        print(f"aside: found {src[f].count(old)} times in {f}: {old[:50]!r}")
if bad or what == "check":
    print("NOT READY" if bad else f"all {len(FAULTS)} found once")
    sys.exit(bad)
for i, (f, _, name, old, new) in enumerate(FAULTS):
    if src[f].count(old) != 1:
        sys.exit(f"{name}: found {src[f].count(old)} times once the others stand")
    src[f] = src[f].replace(old, SW.sub(f"kf({i + 1})", new))
for f in FILES:
    if f != T:
        src[f] = "extern int kf_on;\n__attribute__((weak)) int kf_on;\n#define kf(n) (kf_on == (n))\n#line 1\n" + src[f]
for f, old, new in ASIDE:
    if src[f].count(old) != 1:
        sys.exit(f"aside: found {src[f].count(old)} times: {old[:50]!r}")
    src[f] = src[f].replace(old, new)
order = list(dict.fromkeys(f[1] for f in FAULTS))
decl = "".join(f'static const char kf_t{j}[] = "{n}";\n' for j, n in enumerate(order))
rows = "".join(f'        {{ kf_t{order.index(t)}, "{n}" }},\n' for _, t, n, *_ in FAULTS)
at = "void test_run_all(void) {\n"
assert src[T].count(at) == 1
src[T] = src[T].replace(at, decl + SWEEP % rows + at + "    kf_sweep();\n")
for f in FILES:
    open(f"{tree}/{f}", "w").write(src[f])
print(len(FAULTS), "planted")
