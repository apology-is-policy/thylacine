#!/usr/bin/env python3
"""kfault9.py -- as kfault3.py: who paid for a block taken whole gets it back with his last mapping of it."""
import re, subprocess, sys

B, V, AD, E, Y, L, T = "kernel/burrow.c", "kernel/vma.c", "kernel/addrspace.c", "kernel/exec.c", "kernel/syscall.c", "kernel/loom.c", "kernel/test/test.c"
LM, SO, SG, SH = "addrspace.a_block_goes_back_with_the_last_mapping", "addrspace.a_region_shared_out_is_paid_for_to_the_last", "exec.a_segment_taken_whole_is_charged", "weft.share_gives_what_it_has"
LF = "loom.a_block_it_writes_is_not_forked"
ASIDE = []
FAULTS = [   # file, test, name, old, new (# stands for the switch being on)
    (V, LM, "a cut's piece stands alone", "    if (!vma_is_block(v)) return;\n    block_join(below", "    if (!vma_is_block(v) || #) return;\n    block_join(below"),
    (V, LM, "a child's piece stands alone", "    if (!vma_block_first(v)) {\n        if (!b->bprev->twin)", "    if (!vma_block_first(v) && !#) {\n        if (!b->bprev->twin)"),
    (V, LM, "every piece that goes is the last", "settle_as && vma_block_last(v);", "settle_as && (# || vma_block_last(v));"),
    (V, LM, "no piece is ever the last", "v->burrow, payer, last, (v->flags & VMA_FLAG_WHOLE) != 0, out_refund);", "v->burrow, payer, last && !#, (v->flags & VMA_FLAG_WHOLE) != 0, out_refund);"),
    (V, LM, "a detach's new piece forgets who paid", "        piece->flags = first->flags;\n", "        piece->flags = first->flags & ~(# ? VMA_FLAG_WHOLE : 0u);\n"),
    (V, SG, "a protect's right piece forgets who paid", "        rpiece->flags = last->flags;\n", "        rpiece->flags = last->flags & ~(# ? VMA_FLAG_WHOLE : 0u);\n"),
    (V, SO, "a guest's mapping is the sharer's", "           !(v->flags & VMA_FLAG_SHARED_IN);\n", "           (# || !(v->flags & VMA_FLAG_SHARED_IN));\n"),
    (AD, LM, "a child's mapping does not say it paid", "            flags = VMA_FLAG_WHOLE;\n", "            flags = # ? 0u : VMA_FLAG_WHOLE;\n"),
    (AD, LM, "a child has paid for the clock page", "        if (backing != vdso_clock_burrow()) {\n", "        if (# && backing == vdso_clock_burrow()) flags = VMA_FLAG_WHOLE;\n        if (backing != vdso_clock_burrow()) {\n"),
    (AD, LM, "a child pays for each piece", "            if (vma_block_first(src_vma)) whole", "            if (# || vma_block_first(src_vma)) whole"),
    (AD, SH, "a fork shares what was offered", "|| backing->written_past) return false;", "|| (backing->written_past && !#)) return false;"),
    (E, SG, "a file's segment does not say it is paid", "    if (!sparse) vma_paid_whole_in(as, g.floor);\n    burrow_unref(b);\n", "    if (!sparse && !#) vma_paid_whole_in(as, g.floor);\n    burrow_unref(b);\n"),
    (E, SG, "a segment from memory does not say it is paid", "    if (!sparse) vma_paid_whole_in(as, g.floor);\n    // Drop", "    if (!sparse && !#) vma_paid_whole_in(as, g.floor);\n    // Drop"),
    (B, LM, "a handle holds nothing back", "(v->handle_count == 0 || v->shared_out)", "(v->handle_count == 0 || # || v->shared_out)"),
    (B, SO, "a region shared out settles with any piece", "should_free || (last && ", "should_free || ((last || (# && v->shared_out)) && "),
    (B, SO, "the share's handle holds the sharer's pages", "    v->shared_out = true;\n", "    v->shared_out = !#;\n"),
    (B, LM, "the parent settles only when the block is freed", "    u32  refund  = settles ? ", "    u32  refund  = (# ? should_free : settles) ? "),
    (B, LM, "a handle keeps a child's pages", "    if (whole && last) ", "    if (whole && last && !(# && v->handle_count != 0)) "),
    (B, LM, "the pages mapped go back, not the block", "refund += (u32)burrow_backing_pages(v->size);", "refund += # ? (u32)(v->size / PAGE_SIZE) : (u32)burrow_backing_pages(v->size);"),
    (Y, SH, "what the caller may only read is shared", "    if ((vma->prot & VMA_PROT_WRITE) == 0 ||\n        vma->vaddr_end", "    if (((vma->prot & VMA_PROT_WRITE) == 0 && !#) ||\n        vma->vaddr_end"),
    (Y, SH, "a piece is shared for the whole", "        vma->vaddr_end - vma->vaddr_start != ring_size ||\n        (u64)burrow", "        (!# && vma->vaddr_end - vma->vaddr_start != ring_size) ||\n        (u64)burrow"),
    (Y, SH, "nobody notes the offer", "    burrow_note_written_past(v); ", "    if (!#) burrow_note_written_past(v); "),
    (V, LM, "a detach's tail joins below the head", "            vma_cut_join(v, piece, false);\n", "            vma_cut_join(v, piece, #);\n"),
    (L, LF, "a registered buffer is not marked", "    burrow_note_written_past(vma->burrow); ", "    if (!#) burrow_note_written_past(vma->burrow); "),
    (L, LF, "a ring's own block is not marked", "    burrow_note_written_past(r); ", "    if (!#) burrow_note_written_past(r); "),
]
SWEEP = """#include <thylacine/burrow.h>
#include <thylacine/vdso.h>
extern int kf_on;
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
                if (vdso_clock_burrow()) vdso_clock_burrow()->written_past = false;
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
