"""slowmut3.py: futmut.py's twin for the last line of a machine that is switched off (branch power-line); the same words on the command line."""
import os, sys, pathlib
C, P, N = "kernel/cons.c", "kernel/power.c", "kernel/9p_client.c"
O = "9p_client.frame_for_nobody_is_told_four_times"
W, S, L = "power.words", "power.slow_wire", "cons.line_for_the_serial_side"
Q = "cons.line_waits_for_its_room"
X = "cons.line_on_a_wire_that_stands"
K = {
 "none": ([], ""),
 "the-first-wait-is-the-last": ([(C, "        if (over || unread) return false;\n", "        if (over || unread || i > 0u) return false;\n")], S),
 "a-wire-that-stands-is-given-up": ([(C, "        if (over || unread) return false;\n", "        if (over || unread || (i > 0u && gone == before && gone == at_first)) return false;\n")], X),
 "nobody-reads-is-not-seen": ([(C, "        if (over && !done && gone == at_first) g_cons_tx.unread = true;\n", "        (void)at_first;\n")], W),
 "a-slow-wire-is-one-without-a-reader": ([(C, "if (over && !done && gone == at_first) g_cons_tx.unread = true;", "(void)at_first; if (over && !done) g_cons_tx.unread = true;")], X),
 "a-wire-that-goes-on-is-not-seen": ([(C, "        g_cons_tx.gone++;\n        g_cons_tx.unread = false;\n", "        g_cons_tx.gone++;\n")], X),
 "what-is-echoed-takes-the-room": ([(C, "    u32 room = tx_room();\n", "    u32 room = all_or_nothing ? CONS_TX_RING_SIZE - tx_count_load() : tx_room();\n")], X),
 "the-cpu-is-not-offered": ([(C, "        sched_loop_offer(SCHED_LOOP_STRIDE - 1u);\n", "")], X),
 "said-into-a-ring-that-nothing-drains": ([(C, "    if (!__atomic_load_n(&g_cons_tx.armed, __ATOMIC_RELAXED)) {   // nothing drains the ring yet\n", "    if (0) {\n")], X),
 "what-is-behind-is-waited-for": ([(C, "{ return g_cons_tx.gone >= *(const u64 *)arg; }", "{ return g_cons_tx.gone >= *(const u64 *)arg && tx_count_load() == 0u; }")], S),
 "the-ring-does-not-count": ([(C, "        g_cons_tx.gone++;\n        g_cons_tx.unread = false;\n", "        g_cons_tx.unread = false;\n")], S),
 "no-end-while-it-moves": ([(C, "i > CONS_TX_RING_SIZE || timer_now_ns() - begun >= CONS_TX_FLUSH_MAX_NS;", "i > CONS_TX_RING_SIZE; (void)begun;")], S),
 "no-room-is-kept": ([(C, "tx_count_load() + __atomic_load_n(&g_cons_tx.kept, __ATOMIC_RELAXED);", "tx_count_load();")], S),
 "the-room-stays-kept": ([(C, "    cons_tx_keep(0u, l->len, in ? 0u : l->len);\n", "    cons_tx_keep(0u, 0u, in ? 0u : l->len);\n")], Q),
 "what-waited-is-counted-as-lost": ([(C, "    cons_tx_keep(0u, l->len, in ? 0u : l->len);\n", "    (void)in;\n    cons_tx_keep(0u, l->len, l->len);\n")], Q),
 "what-is-lost-is-not-counted": ([(C, "    cons_tx_keep(0u, l->len, in ? 0u : l->len);\n", "    (void)in;\n    cons_tx_keep(0u, l->len, 0u);\n")], Q),
 "a-full-ring-is-not-waited-for": ([(C, "    const bool in = cons_tx_drain_until(tx_has_taken, l);\n", "    if (0 && cons_tx_drain_until(tx_has_taken, l)) return;\n    const bool in = cons_tx_push_bulk(l->buf, l->len, true) == l->len;\n")], Q),
 "a-cut-line-has-no-end": ([(C, "    cons_diag_line_end(l);\n    cons_tx_keep(", "    l->truncated = false;\n    cons_tx_keep(")], Q),
 "the-role-comes-with-what-was-pushed": ([(C, "    (void)cons_tx_drain_until(tx_is_empty, NULL);\n", "    if (0) (void)cons_tx_drain_until(tx_is_empty, NULL);\n    (void)cons_kernel_flush();\n")], Q),
 "the-line-goes-past-the-ring": ([(C, "    const bool in = cons_tx_drain_until(tx_has_taken, l);\n", "    if (0 && cons_tx_drain_until(tx_has_taken, l)) return;\n    const bool in = true;\n    for (u32 i = 0; i < l->len; i++) uart_putc((char)l->buf[i]);\n")], W),
 "what-is-said-is-on-the-screen": ([(C, "    cons_tx_keep(l->len, 0u, 0u);\n", "    cons_tx_keep(l->len, 0u, 0u);\n    cons_drain_tap_bulk(l->buf, l->len);\n")], L),
 "the-serial-side-is-both": ([(C, "    const bool landed = cons_diag_line_push(l, false);", "    const bool landed = cons_diag_line_push(l, true);")], L),
 "what-was-said-stays-in-the-line": ([(C, "    wakeup(&g_cons_tx_room);\n    cons_diag_line_empty(l);\n", "    wakeup(&g_cons_tx_room);\n")], L),
 "the-line-is-not-waited-for": ([(P, "    (void)cons_kernel_flush();\n    uart_tx_drain_sync();\n", "    uart_tx_drain_sync();\n")], S),
 "one-that-found-no-room-counts": ([(N, "if (c->demux_orphan_told < 4 && say_ownerless(tag, type, c->demux_orphan)) c->demux_orphan_told++;", "if (c->demux_orphan_told < 4) { (void)say_ownerless(tag, type, c->demux_orphan); c->demux_orphan_told++; }")], O),
 "each-is-told": ([(N, "c->demux_orphan_told < 4 &&", "c->demux_orphan_told < 400 &&")], O),
 "a-new-client-goes-on-counting": ([(N, "    c->demux_orphan_told  = 0;\n", "")], O),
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
