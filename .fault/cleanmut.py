"""cleanmut.py: futmut.py's twin for a page that is known to be clean (branch page-clean); the same words on the command line."""
import os, sys, pathlib
P, U, M, B, H = "mm/phys.c", "mm/buddy.c", "mm/magazines.c", "kernel/burrow.c", "kernel/include/thylacine/page.h"
W, G, I, D = "phys.a_page_keeps_its_word_through_blocks", "phys.a_clean_page_is_not_cleared_again", "phys.a_block_in_pieces_is_not_cleared_again", "phys.a_doubt_sees_the_last_word"
LIE = "!a_page_that_says_it_is_clean_is_not"
GIVE = "    for (size_t i = 0; i < n; i++) p[i].flags |= PG_CLEAN;\n"
OFF = "        for (size_t i = 0; i < n; i++) p[i].flags &= ~PG_CLEAN;\n    return p;\n"
K = {
 "none": ([], ""),
 "the-word-is-never-given": ([(P, GIVE, "")], G + " " + I),
 "the-head-alone-gives-it": ([(P, GIVE, "    p->flags |= PG_CLEAN;\n")], G + " " + I),
 "given-and-not-wiped": ([(P, "    pages_wipe(p, n);\n" + GIVE, GIVE)], LIE),
 "the-last-page-is-not-wiped": ([(P, "    pages_wipe(p, n);\n" + GIVE, "    pages_wipe(p, n > 1u ? n - 1u : n);\n" + GIVE)], LIE),
 "an-unwritten-one-gets-it": ([(P, "    freed_seen(1u << order);\n", "    freed_seen(1u << order);\n    for (size_t i = 0; i < (size_t)1 << order; i++) p[i].flags |= PG_CLEAN;\n")], LIE),
 "it-stays-on-what-is-given-out": ([(P, OFF, "        {}\n    return p;\n")], LIE),
 "off-the-head-alone": ([(P, OFF, "        p->flags &= ~PG_CLEAN;\n    return p;\n")], LIE),
 "zeroed-and-it-stays": ([(P, "            p[to].flags &= ~PG_CLEAN;\n", "")], I),
 "all-behind-a-clean-one-is": ([(P, "        for (; to < n && is_clean(p + to); to++, clean++) {\n", "        for (; to < n && (is_clean(p + to) || to > at); to++, clean++) {\n")], I),
 "later-is-never": ([(P, "    else if (!(flags & KP_ZERO_LATER))\n", "    else\n")], I),
 "a-programs-memory-does-not-say-later": ([(B, "alloc_user_pages(order, KP_ZERO_LATER, exempt)", "alloc_user_pages(order, 0, exempt)")], I),
 "a-programs-memory-twice": ([(B, "alloc_user_pages(order, KP_ZERO_LATER, exempt)", "alloc_user_pages(order, KP_ZERO, exempt)")], I),
 "a-split-loses-it": ([(U, "        page_becomes(bp, PG_FREE);\n", "        bp->flags = PG_FREE;\n")], W),
 "a-merge-loses-it": ([(U, "        page_becomes(bp, 0);\n", "        bp->flags = 0;\n")], W),
 "a-free-block-loses-it": ([(U, "    p->order    = order;\n    page_becomes(p, PG_FREE);\n", "    p->order    = order;\n    p->flags    = PG_FREE;\n")], W),
 "a-block-taken-loses-it": ([(U, "    page_becomes(p, PG_KERNEL);\n", "    p->flags    = PG_KERNEL;\n")], W),
 "a-parked-page-loses-it": ([(M, "    page_becomes(p, 0); //", "    p->flags = 0; //")], G),
 "a-page-from-the-stack-loses-it": ([(M, "    page_becomes(p, PG_KERNEL);\n", "    p->flags    = PG_KERNEL;\n")], G),
 "nobody-keeps-it": ([(H, "p->flags = flags | (p->flags & PG_CLEAN);", "p->flags = flags;")], G + " " + W),
 "the-last-word-is-not-read": ([(P, "    for (size_t i = 0; i < PAGE_SIZE / 8u; i++) any |= w[i];\n", "    for (size_t i = 0; i + 1u < PAGE_SIZE / 8u; i++) any |= w[i];\n")], D),
 "the-first-is-not": ([(P, "    for (size_t i = 0; i < PAGE_SIZE / 8u; i++) any |= w[i];\n", "    for (size_t i = 1; i < PAGE_SIZE / 8u; i++) any |= w[i];\n")], D),
}
R = {}
F = {**K, **R}
def plant(tree, name):
    for f, a, b in F[name][0]:
        p = pathlib.Path(tree) / f; s = p.read_text(); n = s.count(a)
        assert n == 1, (name, f, a[:70], n)
        p.write_text(s.replace(a, b))
if sys.argv[1] == "list":
    for k, d in (("K", K), ("R", R)):
        if len(sys.argv) < 3 or sys.argv[2] == k:
            for m, (_, t) in d.items():
                if m in os.environ.get("ONLY", m).split(): print(m, k, t)
elif sys.argv[1] == "files": print("\n".join(sorted({f for m in F.values() for f, _, _ in m[0]})))
elif sys.argv[1] == "check":
    bad = 0
    for m, (es, _) in F.items():
        for f, a, _ in es:
            n = (pathlib.Path(sys.argv[2]) / f).read_text().count(a)
            if n != 1: bad += 1; print("ANCHOR", m, f, n, repr(a[:60]))
    print(len(K) - 1, "faults;", bad, "bad anchors"); sys.exit(bad != 0)
else: plant(sys.argv[1], sys.argv[2])
