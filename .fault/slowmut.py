"""slowmut.py: futmut.py's twin for the last line of a machine that is switched off (branch power-line); the same words on the command line."""
import os, sys, pathlib
C, P = "kernel/cons.c", "kernel/power.c"
W, S = "power.words", "power.slow_wire"
K = {
 "none": ([], ""),
 "the-first-wait-is-the-last": ([(C, "        if (full && gone == last) return false;\n", "        if (full) return false;\n        (void)last;\n")], S),
 "nobody-reads-is-not-seen": ([(C, "        if (full && gone == last) return false;\n", "        (void)full; (void)last;\n")], W),
 "what-is-behind-is-waited-for": ([(C, "(!all && gone >= upto)", "(!all && gone >= upto && false)")], S),
 "the-ring-does-not-count": ([(C, "        g_cons_tx.gone++;\n", "")], S),
 "no-end-while-it-moves": ([(C, "        if (timer_now_ns() - begun >= CONS_TX_FLUSH_MAX_NS) return false;\n", "        (void)begun;\n")], S),
 "a-full-ring-is-one-that-nobody-reads": ([(P, "for (int go = 0; go < 2; go++) {", "for (int go = 0; go < 1; go++) {")], S),
 "the-line-goes-past-the-ring": ([(P, "        if (cons_diag_line_emit(&l)) return;\n        if (!cons_kernel_flush()) break;\n", "        break;\n")], W),
 "the-line-is-not-waited-for": ([(P, "    (void)cons_kernel_flush();\n    uart_tx_drain_sync();\n", "    uart_tx_drain_sync();\n")], S),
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
