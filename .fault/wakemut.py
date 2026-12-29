"""wakemut.py: futmut.py's twin for the two drains of the console's ring that free room (branch net-m13): the same words on the command line."""
import os, sys, pathlib
C = "kernel/cons.c"
IRQ, FLUSH = "cons.tx_room_wait_and_deadline", "cons.tx_flush_wakes_the_writer"
K = {
 "none": ([], ""),
 "the-flush-wakes-nobody": ([(C, "        if (gone != before) wakeup(&g_cons_tx_room);   // as cons_tx_drain_from_irq does\n", "")], FLUSH),
 "the-flush-wakes-for-nothing-only": ([(C, "        if (gone != before) wakeup(&g_cons_tx_room);", "        if (gone == before) wakeup(&g_cons_tx_room);")], FLUSH),
 "the-interrupt-wakes-nobody": ([(C, "    if (freed) wakeup(&g_cons_tx_room);\n", "    (void)freed;\n")], IRQ),
}
R = {"all": ([], FLUSH + " " + IRQ)}   # never planted: the list that pick.py reads names both tests by it
F = {**K}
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
