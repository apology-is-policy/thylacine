"""wipemut.py: futmut.py's twin for memory that is wiped as it comes back (branch wipe-back); the same words on the command line."""
import os, sys, pathlib
P, S, T, L, B, D = "mm/phys.c", "mm/slub.c", "kernel/thread.c", "kernel/larder.c", "kernel/burrow.c", "kernel/dma_handle.c"
A, E, O = "phys.what_comes_back_is_wiped", "phys.a_wipe_is_exact", "slub.what_comes_back_is_wiped"
Q = "thread.kstack_recycled_stack_is_fully_poisoned"
Y, Z = "long_loops.a_block_is_wiped", "long_loops.a_cache_is_wiped"
U, V = "larder.a_users_is_user_memory", "larder.gives_way"
C, H, I, M = "kernel/syscall.c", "arch/arm64/hwfeat.c", "kernel/image.c", "kernel/burrow.c"
RA, RI, RL = "long_loops.a_refused_attach_is_wiped_unlocked", "demand_page.reclaim_asks_for_the_shortfall", "larder.one_step_is_bounded"
AZ, AO, AB, AS, A1 = "phys.the_block_of_every_cpu", "phys.whoever_is_refused_asks_once_more", "phys.a_block_that_came_back_is_had", "phys.a_long_search_offers_the_cpu", "phys.who_finds_nothing_waits"
SN, WO = "demand_page.a_strip_counts_the_nodes", "phys.a_wrong_order_wipes_nothing"
UNL = "        proc_page_uncharge(p, npages);\n        spin_unlock(&p->as->lock);\n"
def under(head, drop): return [(C, head + UNL + drop, head + drop + UNL)]
K = {
 "none": ([], ""),
 "a-block-is-not-wiped": ([(P, "    pages_wipe(p, (size_t)1 << order);\n    free_pages_unwritten(p, order);\n", "    free_pages_unwritten(p, order);\n")], A),
 "only-its-first-page-is": ([(P, "    pages_wipe(p, (size_t)1 << order);\n    free_pages_unwritten(p, order);\n", "    pages_wipe(p, 1);\n    free_pages_unwritten(p, order);\n")], A),
 "only-the-first-piece-is": ([(P, "        pages_wipe(p + at, n);\n", "        if (at == 0) pages_wipe(p + at, n);\n")], A),
 "refused-at-the-spaces-end-under-its-lock": ([(C, "        if (lives) spin_unlock(&p->as->lock);\n        return attach_refused(p, b, npages, -T_E_NOMEM);", "        if (!lives) spin_lock(&p->as->lock);\n        const s64 no = attach_refused(p, b, npages, -T_E_NOMEM);\n        spin_unlock(&p->as->lock);\n        return no;")], RA),
 "refused-for-want-of-a-gap-under-the-lock": ([(C, "                     EXEC_USER_BURROW_TOP, &vaddr) != 0) {\n        spin_unlock(&p->as->lock);\n        return attach_refused(p, b, npages, -1);\n", "                     EXEC_USER_BURROW_TOP, &vaddr) != 0) {\n        const s64 no = attach_refused(p, b, npages, -1);\n        spin_unlock(&p->as->lock);\n        return no;\n")], RA),
 "refused-a-mapping-under-the-lock": ([(C, "    if (burrow_map(p, b, vaddr, length, VMA_PROT_RW) != 0) {\n        spin_unlock(&p->as->lock);\n        return attach_refused(p, b, npages, -1);\n", "    if (burrow_map(p, b, vaddr, length, VMA_PROT_RW) != 0) {\n        const s64 no = attach_refused(p, b, npages, -1);\n        spin_unlock(&p->as->lock);\n        return no;\n")], RA),
 "an-images-pages-under-its-caches-lock": ([(I, "    if (taken) { g_image_reclaims++; g_image_reclaimed_pages += taken; }\n    spin_unlock(&g_image_lock);\n", "    if (taken) { g_image_reclaims++; g_image_reclaimed_pages += taken; }\n"), (I, "        free_pages(pg, 0);\n    }\n    return taken;\n", "        free_pages(pg, 0);\n    }\n    spin_unlock(&g_image_lock);\n    return taken;\n")], RI),
 "an-images-nodes-are-lost": ([(M, "leaves(leaving, nodes[k]);", "(void)nodes[k];")], RI),
 "an-image-gives-twice-as-much-in-a-step": ([(I, "#define IMAGE_RECLAIM_STEP SCHED_LOOP_STRIDE\n", "#define IMAGE_RECLAIM_STEP (2u * SCHED_LOOP_STRIDE)\n")], RI),
 "a-session-gives-under-the-lists-lock": ([(L, "    spin_unlock(&g_pooled_lock);\n    leaving_free(/*pooled=*/true, leaving);     // only such sessions are on the list\n", "    leaving_free(/*pooled=*/true, leaving);\n    spin_unlock(&g_pooled_lock);\n")], RL),
 "a-larger-block-holds": ([(H, "    return block < so_far ? block : so_far;\n", "    return so_far == ZVA_NOT_ASKED || block > so_far ? block : so_far;\n")], AZ),
 "nobody-forbids-it": ([(H, "(dczid & (1u << 4)) ? 0u : 4u", "4u")], AZ),
 "a-charge-is-not-asked-again": ([(P, "== 0) return pool_charge(npages, exempt);\n", "== 0) return false;\n")], AO),
 "a-charge-in-turns-is-not": ([(P, "        if (!capacity_reclaim_in_turn(npages)) return pool_charge(npages, false);\n", "        if (!capacity_reclaim_in_turn(npages)) return false;\n")], AO),
 "a-payment-is-not": ([(P, "                if (pool_has_room(n, exempt)) break;\n", "")], AO),
 "the-size-is-not": ([(P, "return capacity_pool_charged() <= g_user_pool_pages;", "return false;")], AO),
 "a-block-is-not": ([(P, "        if (more) sched_loop_offer(SCHED_LOOP_STRIDE - 1u);\n", "        if (!more) break;\n        sched_loop_offer(SCHED_LOOP_STRIDE - 1u);\n")], AB),
 "a-search-for-a-block-in-one-go": ([(P, "        if (more) sched_loop_offer(SCHED_LOOP_STRIDE - 1u);\n", "")], AS),
 "a-search-for-room-in-one-go": ([(P, "return pool_charge(npages, exempt);\n        sched_loop_offer(SCHED_LOOP_STRIDE - 1u);\n", "return pool_charge(npages, exempt);\n")], AS),
 "who-finds-nothing-is-told-at-once": ([(P, "    if (got == 0) steps_under_way_end();\n", "    (void)steps_under_way_end;\n")], A1),
 "a-step-is-over-before-its-end": ([(P, "    const u32 got = reclaim_step(want);\n    __atomic_store_n(nth, *nth + 1u, __ATOMIC_RELEASE);\n", "    __atomic_store_n(nth, *nth + 1u, __ATOMIC_RELEASE);\n    const u32 got = reclaim_step(want);\n")], A1),
 "the-nodes-are-not-counted": ([(M, "taken += nnodes + 1u;", "taken++;")], SN),
 "a-wrong-order-is-wiped-first": ([(P, "    if (!order_is_sound(order)) return;\n    wipe_seen((size_t)1 << order);\n    pages_wipe(p,", "    wipe_seen((size_t)1 << order);\n    if (!order_is_sound(order)) return;\n    pages_wipe(p,")], WO),
 "a-wrong-order-in-turns-too": ([(P, "    if (!order_is_sound(order)) return;\n    wipe_seen((size_t)1 << order);\n    const size_t whole", "    wipe_seen((size_t)1 << order);\n    if (!order_is_sound(order)) return;\n    const size_t whole")], WO),
 "a-refused-attach-pays-nothing-meanwhile": ([(C, "    if (b) burrow_unref(b);\n    proc_page_uncharge(p, npages);\n", "    proc_page_uncharge(p, npages);\n    if (b) burrow_unref(b);\n")], RA),
 "but-the-last-line": ([(P, "    for (; at < end; at += block)", "    for (; at + block < end; at += block)")], E),
 "every-other-word": ([(P, "        for (; at < end; at += 8)", "        for (; at < end; at += 16)")], E),
 "a-programs-block-as-unwritten": ([(B, "        free_pages_in_turns(v->pages, v->order);\n", "        free_pages_unwritten(v->pages, v->order);\n")], A),
 "a-devices-block-as-unwritten": ([(D, "            free_pages_in_turns(k->blk[i].pages, k->blk[i].order);\n", "            free_pages_unwritten(k->blk[i].pages, k->blk[i].order);\n")], A),
 "an-object-is-not-wiped": ([(S, "    object_wipe(c, obj);\n    irq_state_t s", "    irq_state_t s")], O),
 "an-object-but-its-last-word": ([(S, "    object_wipe(c, obj);\n    irq_state_t s", "    for (size_t i = 0; i + 1u < c->actual_size / sizeof(u64); i++) ((u64 *)obj)[i] = 0;\n    irq_state_t s")], O),
 "a-stack-is-poisoned-when-it-is-taken": ([(T, "    kstack_poison(base);\n    irq_state_t s", "    irq_state_t s"), (T, "    if (base) return base;\n    base = kstack_new();\n", "    if (!base) base = kstack_new();\n")], Q),
 "a-stack-is-not-poisoned-again": ([(T, "    kstack_poison(base);\n    irq_state_t s", "    irq_state_t s")], Q),
 "a-block-in-one-go": ([(P, "        sched_loop_offer(at + n - 1);\n", "")], Y),
 "a-cache-in-one-go": ([(L, "        sched_loop_offer(i);\n", "        (void)i;\n")], Z),
 "a-cache-is-freed-under-its-lock": ([(L, "    spin_unlock(&l->lock);\n    leaving_free(l->pooled, leaving);\n", "    leaving_free(l->pooled, leaving);\n    spin_unlock(&l->lock);\n")], Z),
 "a-caches-pages-are-lost": ([(L, "    spin_unlock(&l->lock);\n    leaving_free(l->pooled, leaving);\n", "    spin_unlock(&l->lock);\n    (void)leaving;\n")], U),
 "a-caches-last-table-is-lost": ([(L, "    for (u32 i = 0; i < n; i++) mem_free(l, tables[i]", "    for (u32 i = 0; i + 1u < n; i++) mem_free(l, tables[i]")], U),
 "what-a-reclaim-takes-is-lost": ([(L, "    leaving_free(/*pooled=*/true, leaving);", "    (void)leaving;")], V),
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
