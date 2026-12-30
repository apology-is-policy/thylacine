"""consmut.py: futmut.py's twin for the console's erase (branch keymap); the same words on the command line."""
import os, sys, pathlib
C, H = "kernel/cons.c", "cons.erase_takes_a_letter"
TAKE = "g_cons.line_len -= cons_last_letter(g_cons.line, g_cons.line_len);"
K = {
 "none": ([], ""),
 "an-erase-takes-a-byte": ([(C, TAKE, "(void)cons_last_letter; g_cons.line_len--;")], H),
 "what-follows-nothing-goes-with-it": ([(C, "        return n <= whole ? n : 1u;\n", "        return whole ? n : 1u;\n")], H),
 "only-whole-letters-go": ([(C, "        return n <= whole ? n : 1u;\n", "        return n == whole ? n : 1u;\n")], H),
 "three-bytes-at-the-most": ([(C, "n <= len && n <= 4u; n++", "n <= len && n <= 3u; n++")], H),
 "a-first-byte-that-is-none": ([(C, "b >= 0xc2u ? 2u : 1u", "b >= 0xc0u ? 2u : 1u")], H),
 "past-the-last-first-byte": ([(C, "u32 whole = b > 0xf4u ? 1u : b", "u32 whole = b > 0xf8u ? 1u : b")], H),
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
