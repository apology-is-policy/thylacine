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
AG, LF = "phys.a_search_looks_again", "larder.a_fill_leaves_a_search_alone"
WT, LT = "phys.who_waits_for_a_turn_keeps_no_cache_off", "larder.a_table_that_does_not_fit_is_not_begun"
LW, TC, IN = "larder.what_cannot_be_had_takes_nothing", "phys.a_page_on_its_way_out_is_had", "image.the_nodes_over_idle_pages_are_spare"
CP, PH, PT, PS = "phys.a_caches_page_is_never_taken", "pressure.what_a_cache_holds_is_not_taken", "pressure.a_caches_page_tells_nobody", "pressure.pages_that_become_spare_are_told"
PR, PJ = "kernel/pressure.c", "pressure.a_charge_beside_a_judgement_is_not_missed"
IW, IR = "long_loops.an_image_is_wiped", "image.what_makes_room_goes_in_a_step"
BU, BM = "mm/buddy.c", "phys.a_block_that_cannot_be_made_is_given_up"
SN, WO = "demand_page.a_strip_counts_the_nodes", "phys.a_wrong_order_wipes_nothing"
UNL = "        proc_page_uncharge(p, npages);\n        spin_unlock(&p->as->lock);\n"
def under(head, drop): return [(C, head + UNL + drop, head + drop + UNL)]
K = {
 "none": ([], ""),
 "a-block-is-not-wiped": ([(P, "    pages_leave(p, (size_t)1 << order, true);\n    free_pages_unwritten(p, order);\n", "    free_pages_unwritten(p, order);\n")], A),
 "only-its-first-page-is": ([(P, "    pages_leave(p, (size_t)1 << order, true);\n    free_pages_unwritten(p, order);\n", "    pages_leave(p, 1, true);\n    free_pages_unwritten(p, order);\n")], A),
 "only-the-first-piece-is": ([(P, "        pages_leave(p + at, n, clean);\n", "        if (at == 0) pages_leave(p + at, n, clean);\n")], A),
 "refused-at-the-spaces-end-under-its-lock": ([(C, "        if (lives) spin_unlock(&p->as->lock);\n        return attach_refused(p, b, npages, -T_E_NOMEM);", "        if (!lives) spin_lock(&p->as->lock);\n        const s64 no = attach_refused(p, b, npages, -T_E_NOMEM);\n        spin_unlock(&p->as->lock);\n        return no;")], RA),
 "refused-for-want-of-a-gap-under-the-lock": ([(C, "                     EXEC_USER_BURROW_TOP, &vaddr) != 0) {\n        spin_unlock(&p->as->lock);\n        return attach_refused(p, b, npages, -1);\n", "                     EXEC_USER_BURROW_TOP, &vaddr) != 0) {\n        const s64 no = attach_refused(p, b, npages, -1);\n        spin_unlock(&p->as->lock);\n        return no;\n")], RA),
 "refused-a-mapping-under-the-lock": ([(C, "    if (burrow_map(p, b, vaddr, length, VMA_PROT_RW) != 0) {\n        spin_unlock(&p->as->lock);\n        return attach_refused(p, b, npages, -1);\n", "    if (burrow_map(p, b, vaddr, length, VMA_PROT_RW) != 0) {\n        const s64 no = attach_refused(p, b, npages, -1);\n        spin_unlock(&p->as->lock);\n        return no;\n")], RA),
 "an-images-pages-under-its-caches-lock": ([(I, "    if (taken) { g_image_reclaims++; g_image_reclaimed_pages += taken; }\n    spin_unlock(&g_image_lock);\n", "    if (taken) { g_image_reclaims++; g_image_reclaimed_pages += taken; }\n"), (I, "    leaving_free(leaving);\n    return taken;\n", "    leaving_free(leaving);\n    spin_unlock(&g_image_lock);\n    return taken;\n")], RI),
 "an-images-nodes-are-lost": ([(M, "leaves(leaving, nodes[k]);", "(void)nodes[k];")], RI),
 "an-image-gives-twice-as-much-in-a-step": ([(I, "#define IMAGE_STEP SCHED_LOOP_STRIDE\n", "#define IMAGE_STEP (2u * SCHED_LOOP_STRIDE)\n")], RI),
 "a-session-gives-under-the-lists-lock": ([(L, "    spin_unlock(&g_pooled_lock);\n    leaving_free(/*pooled=*/true, leaving);     // only such sessions are on the list\n", "    leaving_free(/*pooled=*/true, leaving);\n    spin_unlock(&g_pooled_lock);\n")], RL),
 "a-larger-block-holds": ([(H, "    return block < so_far ? block : so_far;\n", "    return so_far == ZVA_NOT_ASKED || block > so_far ? block : so_far;\n")], AZ),
 "nobody-forbids-it": ([(H, "(dczid & (1u << 4)) ? 0u : 4u", "4u")], AZ),
 "a-charge-is-not-asked-again": ([(P, "    if (capacity_reclaim(pool_shortfall(n)) != 0u) s->vain = 0;\n    else                                           s->vain++;\n    return true;\n", "    return capacity_reclaim(pool_shortfall(n)) != 0u;\n")], AO),
 "nor-is-a-block": ([(P, "        p = alloc_pages(order, flags);\n    }\n    if (p) __atomic_store_n(", "        if (gave) p = alloc_pages(order, flags);\n    }\n    if (p) __atomic_store_n(")], AB),
 "a-search-for-a-block-in-one-go": ([(P, "        if (turn) sched_loop_offer(SCHED_LOOP_STRIDE - 1u);\n", "")], AS),
 "a-search-for-room-in-one-go": ([(P, "        if (!dies) sched_loop_offer(SCHED_LOOP_STRIDE - 1u);\n", "        if (!dies) {}\n")], AS + " " + WT),
 "a-search-in-turns-in-one-go": ([(P, "        else if (sched_loop_pause(SCHED_LOOP_STRIDE - 1u)) {", "        else if (s->dead) {")], WT),
 "a-search-is-on-while-its-thread-waits": ([(P, "    capacity_search_end(s);\n    if (s->looked) {", "    if (s->looked) {"), (P, "    s->looked = s->on = true;\n    __atomic_fetch_add(&g_searches, 1u, __ATOMIC_SEQ_CST);\n", "    if (!s->on) __atomic_fetch_add(&g_searches, 1u, __ATOMIC_SEQ_CST);\n    s->looked = s->on = true;\n")], WT),
 "a-cache-grows-in-a-search": ([(P, "    if (__atomic_load_n(&g_searches, __ATOMIC_SEQ_CST) != 0u) return NULL;\n", "")], AG + " " + LF + " " + WT),
 "a-search-is-known-behind-its-look": ([(P, "    __atomic_fetch_add(&g_searches, 1u, __ATOMIC_SEQ_CST);\n    if (capacity_reclaim(pool_shortfall(n)) != 0u) s->vain = 0;\n    else                                           s->vain++;\n", "    if (capacity_reclaim(pool_shortfall(n)) != 0u) s->vain = 0;\n    else                                           s->vain++;\n    __atomic_fetch_add(&g_searches, 1u, __ATOMIC_SEQ_CST);\n")], AG + " " + LF),
 "one-look-in-vain-is-the-last": ([(P, "if (s->vain == SEARCH_LOOKS || ", "if (s->vain != 0u || ")], AG),
 "it-looks-though-none-can-help": ([(P, "|| !give_back_helps(s, n)) return false;", "|| (!give_back_helps(s, n) && s->vain != 0u)) return false;")], AG),
 "what-is-asked-for-does-not-count": ([(P, "(u64)capacity_pool_taken() + n <= g_user_pool_pages", "((void)n, (u64)capacity_pool_taken() < g_user_pool_pages)")], LW),
 "a-search-counts-what-is-spare": ([(P, "    return (u64)capacity_pool_taken() + n <= g_user_pool_pages;\n", "    return (u64)capacity_pool_charged() + n <= g_user_pool_pages;\n")], TC),
 "a-page-is-counted-off-the-spare-ones-first": ([(P, "        pool_uncharge(1u << order, spare);\n", "        if (spare) capacity_spare_moved(1u << order, 0u);\n        pool_uncharge(1u << order, false);\n")], CP),
 "a-page-leaves-the-charged-ones-first": ([(P, "        pool_uncharge(1u << order, spare);\n", "        pool_uncharge(1u << order, false);\n        if (spare) capacity_spare_moved(1u << order, 0u);\n")], CP),
 "a-page-is-charged-first-and-spare-then": ([(P, "        if (!p) pool_uncharge(n, spare);\n    }\n", "        if (!p) pool_uncharge(n, false);\n        else if (spare) capacity_spare_moved(0u, n);\n    }\n"), (P, "pool_charge(n, spare, exempt)", "pool_charge(n, false, exempt)")], CP),
 "a-page-is-spare-first-and-charged-then": ([(P, "    return user_block(sponsor, 0, KP_NOWAIT, false, false, false, true);\n", "    capacity_spare_moved(0u, 1u);\n    struct page *p = user_block(sponsor, 0, KP_NOWAIT, false, false, false, false);\n    if (p) p->flags |= PG_SPARE;\n    else   capacity_spare_moved(1u, 0u);\n    return p;\n")], CP),
 "a-caches-page-is-a-programs": ([(P, "    return user_block(sponsor, 0, KP_NOWAIT, false, false, false, true);\n", "    return user_block(sponsor, 0, KP_NOWAIT, false, false, false, false);\n")], CP + " " + PH),
 "a-page-goes-and-stays-spare": ([(P, "less((u32)(word >> 32), spare ? npages : 0u)", "less((u32)(word >> 32), spare && !npages ? 1u : 0u)")], CP + " " + PH),
 "a-page-that-is-not-there-stays-spare": ([(P, "        if (!p) pool_uncharge(n, spare);\n", "        if (!p) pool_uncharge(n, false);\n")], CP),
 "a-look-reads-one-count-and-then-the-other": ([(P, "{ return (u32)pressure_less_spare(pool_now()); }", "{ const u32 all = (u32)pool_now(), off = (u32)(pool_now() >> 32); return all > off ? all - off : 0u; }")], "phys.a_look_is_of_one_moment"),
 "both-counts-are-read-one-by-one": ([(P, "    const u64 word = pool_now();\n    *charged = (u32)word;\n    *spare = (u32)(word >> 32);\n", "    *charged = (u32)pool_now();\n    *spare = (u32)(pool_now() >> 32);\n")], "phys.a_look_is_of_one_moment"),
 "a-charge-carries-into-the-spare-half": ([(P, "        if (npages > 0xFFFFFFFFu - charged)            return false;   // counter overflow (refuse)\n", "")], "phys.a_charge_past_32_bits_is_refused"),
 "a-page-that-is-not-there-stays-on-both": ([(P, "        if (!p) pool_uncharge(n, spare);\n", "        if (!p && !spare) pool_uncharge(n, spare);\n")], CP),
 "what-is-too-many-is-taken-from-the-other-half": ([(P, "    return pool_word(less((u32)word, npages), less((u32)(word >> 32), spare ? npages : 0u));\n", "    (void)less(0u, 0u);\n    return word - pool_word(npages, spare ? npages : 0u);\n")], "phys.a_return_too_many_takes_none_of_the_other"),
 "a-judge-reads-what-is-charged-and-then-what-is-spare": ([(PR, "    return with_spare ? pressure_less_spare(word) : word;\n", "    if (!with_spare) return word;\n    const u32 all = (u32)word, off = (u32)(__atomic_load_n(count, __ATOMIC_SEQ_CST) >> 32);\n    return all > off ? all - off : 0u;\n")], "pressure.a_judgement_is_of_one_moment"),
 "a-judge-reads-what-is-spare-and-then-what-is-charged": ([(PR, "    return with_spare ? pressure_less_spare(word) : word;\n", "    if (!with_spare) return word;\n    const u32 off = (u32)(word >> 32), all = (u32)(__atomic_load_n(count, __ATOMIC_SEQ_CST));\n    return all > off ? all - off : 0u;\n")], "pressure.a_judgement_is_of_one_moment"),
 "what-is-retained-is-not-asked": ([("kernel/account.c", "the_pools = cls == CLASS_ALLOC && reaches_pool(up, cls)", "the_pools = cls != CLASS_META && reaches_pool(up, cls)")], "account.query_reports_bytes_up_the_chain"),
 "the-ledger-is-asked-too": ([("kernel/account.c", "pages = the_pools ? 0u : account_used(up, cls)", "pages = the_pools ? account_used(up, cls) - account_unpooled() - capacity_pool_spare() : account_used(up, cls)")], "account.query_reports_bytes_up_the_chain"),
 "an-image-looks-at-what-was": ([(P, "__atomic_add_fetch(&g_user_pool, step,", "__atomic_fetch_add(&g_user_pool, step,")], PS),
 "a-charge-looks-at-what-was": ([(P, "            pressure_rose(&g_user_pool_pressure, pressure_less_spare(now));\n", "            pressure_rose(&g_user_pool_pressure, pressure_less_spare(cur));\n")], PT),
 "a-refund-looks-at-what-was": ([(P, "            pressure_fell(&g_user_pool_pressure, pressure_less_spare(now));\n", "            pressure_fell(&g_user_pool_pressure, pressure_less_spare(cur));\n")], PT),
 "a-look-counts-what-is-spare": ([(PR, "return with_spare ? pressure_less_spare(word) : word;", "return with_spare ? (u32)word : word;")], PH + " " + PS),
 "there-is-no-second-look": ([(PR, "    pressure_moved(p, counted(p, count, with_spare));\n", "")], PJ),
 "twice-as-many-looks-in-vain": ([(P, "#define SEARCH_LOOKS 8u\n", "#define SEARCH_LOOKS 16u\n")], AG),
 "a-charge-leaves-its-search-on": ([(P, "search_goes_on(&s, npages, false)) {}\n    capacity_search_end(&s);\n", "search_goes_on(&s, npages, false)) {}\n")], AG),
 "a-charge-in-turns-does": ([(P, "(in = pool_charge(npages, false, false)) && capacity_search_on(&s, npages)) {}\n    capacity_search_end(&s);\n", "(in = pool_charge(npages, false, false)) && capacity_search_on(&s, npages)) {}\n")], AG),
 "the-look-for-the-size-does": ([(P, "capacity_search_on(&s, 0)) {}\n    capacity_search_end(&s);\n", "capacity_search_on(&s, 0)) {}\n")], AG),
 "a-payment-does": ([(P, "pages_pay(sponsor, n, exempt, &s);\n    capacity_search_end(&s);\n", "pages_pay(sponsor, n, exempt, &s);\n")], AG),
 "a-search-for-a-block-keeps-caches-off": ([(P, "    bool gave = true;\n", "    bool gave = true;\n    __atomic_fetch_add(&g_searches, 1u, __ATOMIC_SEQ_CST);\n"), (P, "        p = alloc_pages(order, flags);\n    }\n    if (p) __atomic_store_n(", "        p = alloc_pages(order, flags);\n    }\n    __atomic_fetch_sub(&g_searches, 1u, __ATOMIC_SEQ_CST);\n    if (p) __atomic_store_n(")], AB),
 "a-buffers-entry-does": ([(D, "capacity_search_on(&s, pages)) {}\n    capacity_search_end(&s);\n", "capacity_search_on(&s, pages)) {}\n")], "weft.enters_the_pool_once"),
 "a-buffers-entry-is-not-asked-once-more": ([(D, "    return in || dma_pooled(k, pages);\n", "    return in;\n")], "weft.a_claim_beside_the_last_look_counts"),
 "a-caches-pages-are-taken-before-the-step": ([(L, "    capacity_step_begin();\n    const u32 got = larder_give_back(l, LARDER_GIVE_MAX, &leaving);\n", "    const u32 got = larder_give_back(l, LARDER_GIVE_MAX, &leaving);\n    capacity_step_begin();\n")], "!spare_pages_are_taken_off_outside_a_step"),
 "and-go-behind-it": ([(L, "    leaving_free(l->pooled, leaving);\n    capacity_step_end();\n", "    capacity_step_end();\n    leaving_free(l->pooled, leaving);\n")], Z),
 "an-images-pages-are-taken-before-the-step": ([(I, "        capacity_step_begin();\n        spin_lock(&g_image_lock);\n        (void)burrow_image_strip(b, IMAGE_STEP, &leaving);\n", "        spin_lock(&g_image_lock);\n        (void)burrow_image_strip(b, IMAGE_STEP, &leaving);\n        spin_unlock(&g_image_lock);\n        capacity_step_begin();\n        spin_lock(&g_image_lock);\n")], "!spare_pages_are_taken_off_outside_a_step"),
 "and-go-behind-that": ([(I, "        leaving_free(leaving);\n        capacity_step_end();\n", "        capacity_step_end();\n        leaving_free(leaving);\n")], IW),
 "who-finds-nothing-is-told-at-once": ([(P, "    if (got == 0) steps_under_way_end();\n", "    (void)steps_under_way_end;\n")], A1),
 "a-step-is-over-before-its-end": ([(P, "    const u32 got = reclaim_step(want);\n    capacity_step_end();\n", "    capacity_step_end();\n    const u32 got = reclaim_step(want);\n")], A1),
 "the-nodes-are-not-counted": ([(M, "taken += nnodes + 1u;", "taken++;")], SN),
 "the-nodes-are-not-spare": ([(M, "(u32)pagemap_resident(&v->pm) + pagemap_node_count(&v->pm) : 0u;\n}\nstatic void spare_settle_locked", "(u32)pagemap_resident(&v->pm) : 0u;\n}\nstatic void spare_settle_locked")], IN),
 "a-node-leaves-without-its-count": ([(M, "            nodes[k]->flags |= spare;\n", "")], IN),
 "a-table-is-begun-in-a-search": ([(P, "if (__atomic_load_n(&g_searches, __ATOMIC_SEQ_CST) != 0u || !pool_has_room(pages, false)) return false;", "if (!pool_has_room(pages, false)) return false;")], LT),
 "a-table-is-asked-for-by-the-count-alone": ([(P, "    return buddy_has(&g_zone0, of);\n", "    return of[0] <= pages;\n")], LT),
 "a-tables-blocks-are-one-sum": ([(BU, "        has     = there >= wanted;\n", "        has     = order != 0u || there >= wanted;\n")], LT),
 "a-tables-second-hash-is-not-asked-for": ([(L, "capacity_cache_fits(all, 1u + hashes)", "capacity_cache_fits(all, hashes ? 2u : 1u)")], LT),
 "room-is-asked-for-before-a-large-block": ([(P, "    const bool there = !reclaim || (order <= BLOCK_RECLAIM_ORDER && !block_search_rests(order)) || mag_finds_last(order);\n", "    const bool there = true;\n")], BM),
 "a-step-waits-for-its-own-end": ([(P, "    const u32 got = reclaim_step(want);\n    capacity_step_end();\n    if (got == 0) steps_under_way_end();\n", "    const u32 got = reclaim_step(want);\n    if (got == 0) steps_under_way_end();\n    capacity_step_end();\n")], "!a_step_waits_for_its_own_end"),
 "what-a-look-brought-is-a-caches-to-take": ([(P, "    else                                           s->vain++;\n    return true;\n", "    else                                           s->vain++;\n    capacity_search_end(s);\n    return true;\n")], AG),
 "looks-in-vain-are-not-of-a-row": ([(P, "    if (capacity_reclaim(pool_shortfall(n)) != 0u) s->vain = 0;\n    else                                           s->vain++;\n", "    if (capacity_reclaim(pool_shortfall(n)) == 0u) s->vain++;\n")], AG),
 "a-table-is-asked-for-piece-by-piece": ([(L, "    return !l->pooled || capacity_cache_fits(all, 1u + hashes);\n", "    return !l->pooled || hashes != 0u || capacity_cache_fits(all, 1u);\n")], LT),
 "only-its-array-is-asked-for": ([(L, "capacity_cache_fits(all, 1u + hashes)", "capacity_cache_fits(all, hashes ? 1u : 0u)")], LT),
 "a-wrong-order-is-wiped-first": ([(P, "    if (!order_is_sound(order)) return;\n    wipe_seen((size_t)1 << order);\n    pages_leave(p,", "    wipe_seen((size_t)1 << order);\n    if (!order_is_sound(order)) return;\n    pages_leave(p,")], WO),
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
 "a-cache-in-one-go": ([(L, "l->page_bufs, __ATOMIC_RELAXED) != 0u)\n        sched_loop_offer(SCHED_LOOP_STRIDE - 1u);\n", "l->page_bufs, __ATOMIC_RELAXED) != 0u) {}\n")], Z),
 "a-small-cache-offers-too": ([(L, "    pooled_leave(l);\n    struct {", "    sched_loop_offer(SCHED_LOOP_STRIDE - 1u);\n    pooled_leave(l);\n    struct {")], Z),
 "a-cache-is-freed-under-its-lock": ([(L, "    leaving_free(l->pooled, leaving);\n    capacity_step_end();\n", "    spin_lock(&l->lock);\n    leaving_free(l->pooled, leaving);\n    spin_unlock(&l->lock);\n    capacity_step_end();\n")], Z),
 "a-cache-gives-outside-a-step": ([(L, "    capacity_step_begin();\n", ""), (L, "    capacity_step_end();\n", "")], "!spare_pages_are_taken_off_outside_a_step"),
 "a-session-that-shows-none-is-passed-over": ([(L, "if (got == 0 || __atomic_load_n(&l->page_bufs, __ATOMIC_RELAXED)) got +=", "if (__atomic_load_n(&l->page_bufs, __ATOMIC_RELAXED)) got +=")], "larder.a_page_on_its_way_in_is_had"),
 "a-session-joins-behind-its-fill": ([(L, "full < 0 && pooled_found(l) && (", "full < 0 && ("), (L, "    (void)pooled_join(l);\n    spin_lock(&l->lock);\n    bool hit = ", "    spin_lock(&l->lock);\n    bool hit = "), (L, "    if (!hit) return true;\n", "    (void)pooled_join(l);\n    if (!hit) return true;\n")], "larder.a_session_is_known_before_its_first_page"),
 "a-cache-is-off-the-list-first": ([(L, "    while (larder_give_step(l) != 0u &&", "    pooled_leave(l);\n    while (larder_give_step(l) != 0u &&")], Z),
 "a-caches-pages-are-lost": ([(L, "    leaving_free(l->pooled, leaving);\n    capacity_step_end();\n", "    capacity_step_end();\n")], U),
 "an-image-in-one-go": ([(I, "        if (more) sched_loop_offer(SCHED_LOOP_STRIDE - 1u);\n", "")], IW),
 "an-image-gives-outside-a-step": ([(I, "        capacity_step_begin();\n", ""), (I, "        capacity_step_end();\n", "")], "!spare_pages_are_taken_off_outside_a_step"),
 "an-image-gives-under-its-caches-lock": ([(I, "        spin_unlock(&g_image_lock);\n        leaving_free(leaving);\n", "        leaving_free(leaving);\n        spin_unlock(&g_image_lock);\n")], IW),
 "what-leaves-is-not-found": ([(I, "    for (struct Burrow *b = g_image_leaving; b; b = b->deferred_free_next)\n        if (burrow_image_resident_count(b) != 0) return b;\n", "")], IW),
 "what-makes-room-goes-under-the-lock": ([(I, "        spin_unlock(&g_image_lock);\n        leaving_free(leaving);\n", "        leaving_free(leaving);\n        spin_unlock(&g_image_lock);\n")], IR),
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
