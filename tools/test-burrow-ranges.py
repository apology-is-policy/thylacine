#!/usr/bin/env python3
"""The calls over a range of memory (kernel/burrow.c, vma.c, pagemap.c, addrspace.c, retain.c, compiled whole)
against a shadow of every address, with random calls of a sibling's at every pause; and alone, where no
hold of the space's lock may take more than a piece. tools/host-tests/burrow-ranges.c says what is asked
and what is not modelled. --mutants plants each fault below in one of the five files, and the run must
then stop with that fault's own words.
"""
from pathlib import Path
import argparse,importlib.util
ROOT=Path(__file__).resolve().parent.parent
spec=importlib.util.spec_from_file_location('burrow_host',ROOT/'tools/burrow-host.py');burrow_host=importlib.util.module_from_spec(spec);spec.loader.exec_module(burrow_host)
LEAVES,PAGES,STRUCTS=('one hold of the lock took .* '+x for x in ('leaves','pages','structs'))
STEPS='a fork of [0-9]+ steps paused'
# (name, file, old, new, how it is run, what must stop it)
MUTANTS=[
 ('leaves-in-one-hold','burrow','        if (upto >= end) return false;\n','        if (upto >= end || at != end) return false;\n','alone',LEAVES),
 ('block-counts-for-one','burrow','    case BURROW_TYPE_ANON:\n    case BURROW_TYPE_ANON_LAZY:\n    case BURROW_TYPE_ANON_SHARED:\n    case BURROW_TYPE_FILE:\n    case BURROW_TYPE_WATERHOLE:\n        return true;\n','    case BURROW_TYPE_ANON_LAZY:\n    case BURROW_TYPE_ANON_SHARED:\n    case BURROW_TYPE_FILE:\n    case BURROW_TYPE_WATERHOLE:\n        return true;\n','alone',LEAVES),
 ('release-in-one-hold','burrow','        const u64 upto = piece_end_in(as, at, end, leaves_return, &first);\n','        (void)piece_end_in(as, at, end, leaves_return, &first);\n        const u64 upto = end;\n','alone',LEAVES),
 ('fork-in-one-hold','addrspace','static void copy_took(struct copy *c, u32 n) { c->left -= n < c->left ? n : c->left; }','static void copy_took(struct copy *c, u32 n) { (void)c; (void)n; }','alone',LEAVES+'|'+STEPS),
 ('mapping-copied-for-nothing','addrspace','clone_one_vma(&c, v);\n        copy_took(&c, 1);\n','clone_one_vma(&c, v);\n','alone',STEPS),
 ('last-walk-in-one-hold','addrspace','        vma_clone_done(v);\n        copy_took(&c, 1);\n','        vma_clone_done(v);\n','alone',STEPS),
 ('unmap-in-one-hold','vma','vaddr, length, 0, false, out);\n','vaddr, length, 0, true, out);\n','alone',PAGES),
 ('map-over-in-one-hold','vma','nb, prot, nb_offset, false, out);\n','nb, prot, nb_offset, true, out);\n','alone',PAGES),
 ('mappings-count-for-nothing','vma','            if (cost == 0) cost = 1;\n        }\n        bool leaves','            if (cost == 0) cost = 1;\n        }\n        if (cost == 1) cost = 0;\n        bool leaves','alone',PAGES+'|'+STRUCTS),
 ('no-struct-for-a-part','vma','            else      leaves = false;\n','','siblings','an orphan'),
 ('shape-before-release','vma','        if (lazy && !leaves)\n            (void)burrow_release_lazy_range_in(as, v, lo, hi);\n','','siblings','an orphan|pays for'),
 ('leaving-not-linked','vma','    if (gone->leaving) {\n        gone->next','    if (false) {\n        gone->next','siblings','an orphan|pays for'),
 ('pages-before-the-wait','vma','    mmu_clear_end(&clear);\n','','siblings','before the wait'),
 ('pages-before-leaves','vma','        (void)mmu_clear_user_range(as, vaddr, end, &clear);\n','        ;\n','siblings','leaves name it|has no mapping|names another page'),
 ('pages-before-counted-leaves','vma','        (void)vma_clear_one_in(as, v, vaddr, end, &clear);\n','        ;\n','siblings','leaves name it|has no mapping|names another page|pays for'),
 ('counted-leaves-in-one-walk','vma','        if (leaves_cost(v)) plan->counted = true;\n','','siblings','pays for|nobody was charged'),
 ('run-counts-for-one','vma','    addrspace_uncharge_vmas(as, n);\n','    addrspace_uncharge_vmas(as, 1);\n','siblings','vma_count is'),
 ('run-past-its-last','vma','            nx = plan.last_whole->next;\n','            nx = plan.last_whole->next ? plan.last_whole->next->next : NULL;\n','siblings','is of kind|has no mapping|vma_count is'),
 ('run-with-a-window','vma','            if (!may_leave(v) || !vma_in_list_alone(v)) plan->alike = false;\n','            if (!vma_in_list_alone(v)) plan->alike = false;\n','siblings','a device window leaves'),
 ('run-with-shared-memory','vma','            if (!may_leave(v) || !vma_in_list_alone(v)) plan->alike = false;\n','            if (!may_leave(v)) plan->alike = false;\n','siblings','shared_maps is'),
 ('charge-back-twice','vma','    if (paid) addrspace_uncharge_pages(as, paid);\n','    if (paid) { addrspace_uncharge_pages(as, paid); addrspace_uncharge_pages(as, paid); }\n','siblings','pays for|given back twice'),
 ('dead-not-freed','burrow','        vma_dead_finish(&dead);\n        spin_lock(&as->lock);\n        vma_help_end_in(&help); ','        spin_lock(&as->lock);\n        vma_help_end_in(&help); ','siblings','are left|is not free'),
 ('unmap-waits-for-no-helper','burrow','    while (gone->helps) {\n','    while (false) {\n','siblings','has returned, and page|does not know'),
 ('nobody-knows-who-helps','burrow','        vma_help_begin_in(g, &help);\n','        help = (struct vma_help){ 0 };\n','siblings','has returned, and page'),
 ('dying-unmap-keeps-its-helpers','burrow','        if (woken != SLEEP_OK) vma_help_forget_in(gone);\n','        if (woken != SLEEP_OK) break;\n','siblings','a help its unmap does not know'),
 ('dead-left-with-the-unmap','vma','        vma_go_in(as, gone->settles, v, dead);\n','        (void)dead;\n        vma_go_in(as, gone->settles, v, &gone->dead);\n','siblings','are left|is not free'),
 ('fork-copies-what-leaves','addrspace','        if (burrow_leaving_finish(as)) {\n            spin_lock(&as->lock);\n            break;\n        }\n','','siblings','something leaves while the space is copied|two copies of a space'),
 ('change-beside-a-copy','addrspace','    return !as->copying || addrspace_await_copy(as);\n','    return true;\n','siblings','a space changes while|in a copy|outlived the fork|two copies'),
 ('copy-while-held-off','addrspace','        if (as->copy_holds && until < now','        if (false && until < now','siblings','copies are held off'),
 ('copy-in-the-rest','addrspace','        u64 until = as->copy_rest_until;\n','        u64 until = 0;\n','siblings','before its space has rested'),
 ('turn-kept-by-the-dying','addrspace','        if (burrow_leaving_finish(as)) {\n            spin_lock(&as->lock);\n            break;\n','        if (burrow_leaving_finish(as)) {\n            return false;\n','siblings','a turn outlived its fork'),
 ('copy-shuts-for-good','addrspace','    as->copying = NULL;\n    turn_leave(as, me);\n','    turn_leave(as, me);\n','siblings','a copy has no end'),
 ('turn-never-ends','addrspace','    as->copying = NULL;\n    turn_leave(as, me);\n','    as->copying = NULL;\n','siblings','a turn outlived its fork'),
 ('failed-fork-flags','addrspace','            if (ok) v->flags |= VMA_FLAG_COW;\n','            v->flags |= VMA_FLAG_COW;\n','siblings','a failed fork flagged'),
 ('fork-flags-nothing','addrspace','            if (ok) v->flags |= VMA_FLAG_COW;\n','','siblings','writes into a page that a fork shares'),
 ('cursor-stays','addrspace','            v->burrow->clone_cursor = NULL;\n','','siblings','a cursor outlived'),
 ('merge-over-what-leaves','burrow','    if (maps != maps_here)                       return -1;\n','    (void)maps; (void)maps_here;\n','siblings','NoOrphan broken|is freed|holds'),
 ('adoption-takes-the-leaves','vma','    vma_leaves_refund_in(as, v, s->leaves);\n','    (void)vma_uninstall_range_in(as, 0, USER_VA_TOP);\n','siblings','a hand-over took leaves out'),
 ('adoption-keeps-the-charge','vma','    vma_leaves_refund_in(as, v, s->leaves);\n','','siblings','pays for'),
 ('piece-with-its-own-stake','vma','v->burrow_offset + (lo - v->vaddr_start), stake_of(v))','v->burrow_offset + (lo - v->vaddr_start), NULL)','siblings','pays for|nobody was charged'),
 ('child-on-its-parent-s-stake','vma','s ? s->twin : NULL);\n','s);\n','siblings','pays for|nobody was charged|payer.s mapping'),
 ('stake-outlives-its-pieces','vma','    if (--s->pieces == 0) kmem_cache_free(g_stake_cache, s);\n','    s->pieces--;\n','siblings','are left'),
 ('record-back-with-the-free','burrow','    if (should_free && v->payer_record) burrow_payer_release(v);\n','','siblings','pays for what is dead'),
 ('unmap-waits-for-nobody','burrow','    return ready_in(as, vaddr, end) ?','    return leaves_ahead(as, vaddr, end) ?','siblings','long unmaps give back at once'),
 ('unmap-waits-only-once','burrow','        if (!leaving_left_in(as)) return false;\n','        return false;\n','siblings','long unmaps give back at once|something leaves while'),
 ('mapping-passed-for-nothing','burrow','        left.steps -= MMU_EMPTY_TABLE_STEPS;\n','','alone','a pause after [0-9]+ steps|took [0-9]+ mappings passed'),
 ('piece-ends-too-soon','burrow','(SCHED_LOOP_STRIDE * MMU_EMPTY_TABLE_STEPS)\n','(SCHED_LOOP_STRIDE * MMU_EMPTY_TABLE_STEPS / 4u)\n','alone','a pause after [0-9]+ leaves and'),
 ('dying-unmap-goes-on','burrow','    return ready_in(as, vaddr, end) ? -(int)T_E_IO : 0;\n','    (void)ready_in(as, vaddr, end);\n    return 0;\n','siblings','lock'),
 ('leaving-settles-nothing','vma','vma_go_in(as, gone->settles, v, dead);\n    }\n}','vma_go_in(as, false, v, dead);\n    }\n}','siblings','pays for'),
 ('protect-keeps-a-leaf','burrow','    (void)vma_uninstall_range_in(as, vaddr, vaddr + length);\n\n    return vma_reprotect_range_in(','    return vma_reprotect_range_in(','siblings','admits more than its mapping'),
 ('look-again-by-the-page','burrow','leaves_end_in(as, at, end, &first);\n','piece_end_in(as, at, end, leaves_return, &first);\n        (void)leaves_end_in;\n','siblings','a pause after'),
 ('every-piece-is-the-last','vma','{ return stake_of(v)->pieces == 1; }','{ return stake_of(v)->pieces > 0; }','siblings','pays for'),
 ('no-piece-is-the-last','vma','{ return stake_of(v)->pieces == 1; }','{ return stake_of(v)->pieces == 0; }','siblings','pays for'),
 ('clone-pays-for-each-piece','vma','{ return !stake_of(v)->twin; }','{ return !stake_of(v)->twin || true; }','siblings','pays for'),
 ('clone-pays-for-none','vma','{ return !stake_of(v)->twin; }','{ return !stake_of(v)->twin && false; }','siblings','pays for'),
 ('twin-not-kept','vma','    if (nv && s) s->twin = stake_of(nv);\n','','siblings','pays for'),
 ('piece-without-flags','vma','    piece->flags = v->flags;\n','','siblings','are not alike'),
 ('piece-without-its-claim','vma','        *at = retain_hold_get(h);\n','        (void)retain_hold_get;\n','siblings','program . pays for'),
 ('claim-settled-in-the-hold','vma','    retain_hold_drop(vma_hold(v), &dead->owed);\n','    retain_hold_put(vma_hold(v));\n','siblings',"accounts' lock is taken under another"),
 ('claim-never-settled','vma','    retain_settle_owed(now.owed);\n','','siblings','pays for|are left|is left'),
 ('claim-of-the-first-program-is-enough','retain','        if (!m) {\n            m = s->members;','        if (!m && u->members) return true;\n        if (!m) {\n            m = s->members;','siblings','pays for|nobody took'),
 ('commit-in-one-hold','burrow','    return end - at > most ? at + most : end;\n','    return end - at > most ? end : end;\n','alone','one hold of the lock took .* pages to put in'),
 ('commit-keeps-what-is-over','burrow','    addrspace_uncharge_pages(as, stock->charged);\n    stock->charged = 0;\n','    stock->charged = 0;\n','siblings','pays for|a refused commit .* has changed something'),
 ('copy-counted-as-the-space-s','burrow','            l->charged += own;\n','            l->charged += own + copy;\n','siblings','has charged the space for'),
 ('nodes-counted-by-the-page','burrow','b->count_run == l->run ? b->count_slot : SIZE_MAX','SIZE_MAX','alone','pages more than it put in|has charged the space for'),
 ('a-map-is-forgotten-behind-another','burrow','            l->last = va;\n','            for (struct Vma *o = v->prev; o; o = o->prev) if (o->burrow && o->burrow != b) o->burrow->count_run = 0;\n            l->last = va;\n','alone','pages more than it put in|has charged the space for'),
 ('second-count-left-out','burrow','        if (l.pages > stock.pages || l.charged > stock.charged) {\n','        if (l.pages > ~0u - 1u) {\n','siblings','the stock has run out'),
 ('commit-of-what-may-only-be-read','burrow','    return lazy_release_admits(v) && (v->prot & VMA_PROT_WRITE);\n','    return lazy_release_admits(v);\n','alone','and its range is not plain|admits more than its mapping'),
 ('commit-of-a-hole','burrow','        if (v->vaddr_start > cur || !commit_admits(v)) return false;\n','        if (!commit_admits(v)) return false;\n','alone','and its range is not plain'),
 ('nobody-hears-that-the-machine-has-none','burrow','            if (!dies) account_refused(payer);      // the machine has none, whatever the pool says\n','','alone','nobody is told of it'),
 ('space-charged-before-the-pool-is-asked','burrow','(charged == 0 || addrspace_has_room(as, charged, exempt));\n','(charged == 0 || addrspace_charge_pages(as, charged, exempt));\n    if (room) addrspace_uncharge_pages(as, charged);\n','alone','has charged the space for'),
 ('what-was-not-fetched-stays-paid-for','burrow','            user_pages_unpay(payer, pages - got);\n','','alone','has paid for'),
 ('copy-pauses-before-the-wait','addrspace','    if (c->left) return true;\n    mmu_clear_end(&c->clear);\n','    if (c->left) return true;\n','siblings','a hold ends before the wait'),
 ('copy-ends-before-the-wait','addrspace','    mmu_clear_end(&c.clear);\n','','siblings','a hold ends before the wait'),
 ('leaves-ahead-without-the-wait','burrow','        mmu_clear_end(&clear);\n','','siblings','a hold ends before the wait'),
 ('fork-keeps-a-leaf','burrow','    (void)mmu_clear_user_range(as, at + (u64)(from - slot) * PAGE_SIZE, *stop, c);\n','','siblings','outlived the fork|writes into a page that a fork shares'),
]
if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--logs',type=Path,required=True);p.add_argument('--sanitize',action='store_true');p.add_argument('--mutants',action='store_true')
    p.add_argument('--only',default='',help='of the faults, those whose name matches');p.add_argument('--seeds',type=int,help='this many random runs of each kind, for a longer look')
    burrow_host.main(p.parse_args(),'burrow-ranges',['burrow','vma','pagemap','addrspace','retain'],{'alone':(['40','alone'],15),'siblings':(['40'],20)},MUTANTS)
