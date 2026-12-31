"""restmut.py: cleanmut.py's twin for the rest behind a search for a block in vain (branch block-rest); the same words on the command line."""
import os, sys, pathlib
P = "mm/phys.c"
A, B, C, D, E = "phys.a_search_in_vain_rests", "phys.a_block_that_is_found_ends_the_rest", "phys.a_rest_is_for_one_size", "phys.who_search_side_by_side_count_once", "phys.a_rest_ends_by_the_timer"
REST = "    if (block_search_rests(order)) return NULL;\n"
FIRST = "    struct page *p = alloc_pages(order, flags);\n    if (p || order > BLOCK_RECLAIM_ORDER || (flags & KP_NOWAIT)) return p;\n"
TOP = "    if (ns < BLOCK_REST_MOST_NS) vain++;\n    else                         ns = BLOCK_REST_MOST_NS;\n"
VAIN = "    else if (order) block_search_in_vain(order, was);\n"
CAS = "    (void)__atomic_compare_exchange_n(&g_block_rest[order], &was, ((block_clock() + ns) & ~BLOCK_REST_VAIN) | vain,\n                                      false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);\n"
USER = "(order <= BLOCK_RECLAIM_ORDER && !block_search_rests(order)) || mag_finds_last(order)"
K = {
 "none": ([], ""),
 "it-searches-all-the-same": ([(P, REST, "")], " ".join((A, B, C, D, E))),
 "nobody-notes-it": ([(P, VAIN, "    (void)was;\n    (void)block_search_in_vain;\n")], " ".join((A, B, C, D, E))),
 "each-as-long-as-the-first": ([(P, TOP, "")], A),
 "longer-without-an-end": ([(P, TOP, "    vain++;\n")], A),
 "the-longest-is-two-minutes": ([(P, "#define BLOCK_REST_MOST_NS  60000000000ull", "#define BLOCK_REST_MOST_NS  120000000000ull")], A),
 "the-first-is-twice-as-long": ([(P, "#define BLOCK_REST_FIRST_NS 100000000ull", "#define BLOCK_REST_FIRST_NS 200000000ull")], " ".join((A, B, D, E))),
 "the-first-is-half-as-long": ([(P, "#define BLOCK_REST_FIRST_NS 100000000ull", "#define BLOCK_REST_FIRST_NS 50000000ull")], " ".join((A, B, D, E))),
 "a-find-does-not-end-it": ([(P, "    if (p) __atomic_store_n(&g_block_rest[order], 0ull, __ATOMIC_RELAXED);\n    else if", "    if (p) {}\n    else if")], B + " " + D),
 "a-free-block-ends-it": ([(P, FIRST, FIRST.replace("    if (p ||", "    if (p && order <= BLOCK_RECLAIM_ORDER) __atomic_store_n(&g_block_rest[order], 0ull, __ATOMIC_RELAXED);\n    if (p ||"))], B),
 "a-free-block-is-not-looked-for": ([(P, FIRST, "    if (order <= BLOCK_RECLAIM_ORDER && !(flags & KP_NOWAIT) && block_search_rests(order)) return NULL;\n" + FIRST)], B),
 "nor-for-a-program": ([(P, USER, "(order <= BLOCK_RECLAIM_ORDER ? !block_search_rests(order) : mag_finds_last(order))")], B),
 "one-rest-for-every-size": ([(P, "__atomic_load_n(&g_block_rest[order], __ATOMIC_RELAXED);\n    return rest", "__atomic_load_n(&g_block_rest[BLOCK_RECLAIM_ORDER], __ATOMIC_RELAXED);\n    return rest")], C),
 "a-page-rests-too": ([(P, VAIN, VAIN.replace("else if (order)", "else"))], C),
 "nothing-idle-is-no-search": ([(P, VAIN, VAIN.replace("(order)", "(order && gave)"))], B + " " + D),
 "the-last-to-fail-says-it": ([(P, CAS, "    __atomic_store_n(&g_block_rest[order], ((block_clock() + ns) & ~BLOCK_REST_VAIN) | vain, __ATOMIC_RELAXED);\n")], D),
 "each-of-two-counts": ([(P, VAIN, VAIN.replace("was)", "__atomic_load_n(&g_block_rest[order], __ATOMIC_RELAXED));\n    (void)was"))], D),
 "room-is-made-for-none": ([(P, USER, "order <= BLOCK_RECLAIM_ORDER || mag_finds_last(order)")], A),
 "a-slower-clock": ([(P, "    return timer_now_ns();\n}\n\nstatic bool block_search_rests", "    return timer_now_ns() / 2u;\n}\n\nstatic bool block_search_rests")], E),
 "a-faster-clock": ([(P, "    return timer_now_ns();\n}\n\nstatic bool block_search_rests", "    return timer_now_ns() * 2u;\n}\n\nstatic bool block_search_rests")], E),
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
