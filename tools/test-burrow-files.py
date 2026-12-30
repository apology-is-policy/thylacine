#!/usr/bin/env python3
"""Mapped files and the 9P sessions they are of (kernel/image.c, burrow.c, vma.c, pagemap.c, addrspace.c,
retain.c, compiled whole): random maps, cuts, forks, pins, exits and ends of sessions, and more of them at every gap
of an unmap. tools/host-tests/burrow-files.c says what is asked. --mutants plants each fault below in one of
the files, and the run must then stop with that fault's own words.
"""
from pathlib import Path
import argparse,importlib.util
ROOT=Path(__file__).resolve().parent.parent
spec=importlib.util.spec_from_file_location('burrow_host',ROOT/'tools/burrow-host.py');burrow_host=importlib.util.module_from_spec(spec);spec.loader.exec_module(burrow_host)
# (name, file, old, new, how it is run, what must stop it)
MUTANTS=[
 ('image-let-go-of-by-nobody','burrow','    if (let_go) v->handle_count++;\n','    let_go = false;\n','sessions','stays open'),
 ('handle-drop-asks-nobody','burrow','    bool let_go = !should_free && burrow_only_cached_locked(v);\n    int  dc','    bool let_go = false;\n    int  dc','sessions','stays open'),
 ('live-one-freed-as-dead','burrow','        if (burrow_handle_count(v) > 0) {\n','        if (false) {\n','sessions','extinction'),
 ('handle-for-the-cache-kept','burrow','            burrow_unref(v);\n            if (n) put','            if (n) put','sessions','stays open'),
 ('helper-forgets-what-died','burrow','        vma_dead_finish(&dead);\n        spin_lock(&as->lock);\n        vma_help_end_in(&help); ','        spin_lock(&as->lock);\n        vma_help_end_in(&help); ','sessions','stays open'),
 ('dead-freed-under-the-lock','burrow','        spin_unlock(&as->lock);\n        vma_dead_finish(&dead);\n        spin_lock(&as->lock);\n        vma_help_end_in(','        vma_dead_finish(&dead);\n        spin_unlock(&as->lock);\n        spin_lock(&as->lock);\n        vma_help_end_in(','sessions','under a lock'),
 ('cache-forgets-one','image','                victims[nv++] = entry_leave(&g_image[i]);\n                g_image_evictions++;','                struct Burrow *gone1 = entry_leave(&g_image[i]);\n                if (nv || i % 7) victims[nv++] = gone1;\n                g_image_evictions++;','sessions','stays open|are left'),
 ('hit-takes-no-reference','image','            burrow_ref(cached);              // the caller\'s handle ref\n','','sessions','the cache still names|zero-ref BURROW'),
 ('lost-name-marks-no-image-in-use','burrow','    v->unnamed = true;\n    bool idle = v->handle_count == 1 && v->mapping_count == 0;\n','    bool idle = v->handle_count == 1 && v->mapping_count == 0;\n    v->unnamed = idle;\n','sessions','lost its name stays open'),
 ('last-drop-looks-at-no-mark','burrow','    if (v->unnamed) return true;\n','','sessions','lost its name stays open'),
 ('lost-name-takes-one-in-use','burrow','    bool idle = v->handle_count == 1 && v->mapping_count == 0;\n','    bool idle = v->handle_count >= 1;\n','sessions','are nobody.s'),
 ('last-drop-goes-by-the-number','burrow','    bool unnamed = v->unnamed;\n    spin_unlock(&v->lock);\n    hold_gap(v, BURROW_AFTER_DROP);\n\n    if (should_free)\n        burrow_free_internal(v);\n    else if (let_go && unnamed)\n        image_cache_reclaim_unnamed(dc, devno);\n','    bool unnamed = v->unnamed;\n    const u64 number = v->file_qid_path;\n    spin_unlock(&v->lock);\n    hold_gap(v, BURROW_AFTER_DROP);\n\n    if (should_free)\n        burrow_free_internal(v);\n    else if (let_go && unnamed)\n        image_cache_name_gone(dc, devno, number);\n','sessions','for another file.s sake'),
 ('last-drop-takes-every-idle-one','burrow','    else if (let_go && unnamed)\n','    else if (let_go && unnamed && dc < 0)\n','sessions','for another file.s sake'),
 ('lost-name-takes-any-files','image','(which == LEAVE_FILE && g_image[i].qid_path != qid_path)','(which == LEAVE_FILE && g_image[i].qid_path != qid_path && !dc)','sessions','for another file.s sake'),
 ('drop-looks-after-its-hold','burrow','    bool let_go = !should_free && burrow_only_cached_locked(v);\n    int  dc     = let_go ? v->spoor->dc    : 0;\n    u64  devno  = let_go ? v->spoor->devno : 0;\n    bool unnamed = v->unnamed;\n    spin_unlock(&v->lock);\n    hold_gap(v, BURROW_AFTER_DROP);\n','    spin_unlock(&v->lock);\n    hold_gap(v, BURROW_AFTER_DROP);\n    bool let_go = !should_free && burrow_only_cached_locked(v);\n    int  dc     = let_go ? v->spoor->dc    : 0;\n    u64  devno  = let_go ? v->spoor->devno : 0;\n    bool unnamed = v->unnamed;\n','sessions','sanitizer: heap-use-after-free'),
 ('device-read-after-the-hold','burrow','        image_cache_reclaim_unnamed(dc, devno);\n','        image_cache_reclaim_unnamed(v->spoor->dc, devno);\n','sessions','sanitizer: heap-use-after-free'),
 ('entry-leaves-with-its-mark','image','    b->cached = false;\n','','sessions','the cache still names'),
 ('a-user-comes-and-the-pages-stay-spare','burrow','    v->handle_count++;\n    spare_settle_locked(v);\n','    v->handle_count++;\n','sessions','are counted as spare, and|less than nothing is spare'),
 ('a-handle-goes-and-they-stay-taken','burrow','    if (!should_free) spare_settle_locked(v);','    (void)0;','sessions','are counted as spare, and|less than nothing is spare'),
 ('a-mapping-goes-and-they-stay-taken','burrow','    if (let_go) v->handle_count++;\n    spare_settle_locked(v);\n','    if (let_go) v->handle_count++;\n','sessions','are counted as spare, and|less than nothing is spare'),
 ('what-the-pool-took-stays-spare','burrow','        if (spare) {\n            capacity_spare_taken();\n            v->spare -= nnodes + 1u;\n        }\n','','sessions','are counted as spare, and|less than nothing is spare'),
 ('the-nodes-are-not-spare','burrow','(u32)pagemap_resident(&v->pm) + pagemap_node_count(&v->pm) : 0u;\n}\nstatic void spare_settle_locked','(u32)pagemap_resident(&v->pm) : 0u;\n}\nstatic void spare_settle_locked','sessions','less than nothing is spare|with pages that count as spare|are counted as spare, and'),
 ('a-node-leaves-without-its-count','burrow','            nodes[k]->flags |= spare;\n','','sessions','are counted as spare, and'),
 ('a-node-keeps-its-count','burrow','            v->spare -= nnodes + 1u;\n','            v->spare--;\n','sessions','are counted as spare, and|with pages that count as spare|less than nothing is spare'),
 ('an-image-goes-with-its-pages','image','        more = burrow_image_resident_count(b) != 0;\n','        more = false;\n','sessions','with pages that count as spare'),
 ('what-leaves-is-not-found','image','    for (struct Burrow *b = g_image_leaving; b; b = b->deferred_free_next)\n        if (burrow_image_resident_count(b) != 0) return b;\n','','sessions','who asks has none'),
 ('spare-pages-go-behind-the-step','image','        leaving_free(leaving);\n        capacity_step_end();\n','        capacity_step_end();\n        leaving_free(leaving);\n','sessions','freed outside a step'),
 ('spare-pages-are-taken-before-the-step','image','        capacity_step_begin();\n        spin_lock(&g_image_lock);\n        (void)burrow_image_strip(b, IMAGE_STEP, &leaving);\n','        spin_lock(&g_image_lock);\n        (void)burrow_image_strip(b, IMAGE_STEP, &leaving);\n        spin_unlock(&g_image_lock);\n        capacity_step_begin();\n        spin_lock(&g_image_lock);\n','sessions','taken off outside a step'),
 ('the-cpu-is-offered-in-a-step','image','        capacity_step_end();\n        if (more) sched_loop_offer(SCHED_LOOP_STRIDE - 1u);\n','        if (more) sched_loop_offer(SCHED_LOOP_STRIDE - 1u);\n        capacity_step_end();\n','sessions','offered in a step'),
 ('another-leaver-is-taken-off','image','            while (*at != b) at = &(*at)->deferred_free_next;\n            *at = b->deferred_free_next;\n','            *at = b->deferred_free_next;\n','sessions','sanitizer: heap-use-after-free'),
 ('a-mapped-image-is-spare','burrow','v->cached && v->handle_count == 1 && v->mapping_count == 0;','v->cached && v->handle_count == 1;','sessions','are counted as spare, and|less than nothing is spare'),
]
if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--logs',type=Path,required=True);p.add_argument('--sanitize',action='store_true');p.add_argument('--mutants',action='store_true')
    p.add_argument('--only',default='',help='of the faults, those whose name matches');p.add_argument('--seeds',type=int,help='this many random runs of each kind, for a longer look')
    burrow_host.main(p.parse_args(),'burrow-files',['burrow','vma','pagemap','addrspace','retain','image'],{'sessions':(['2500'],20)},MUTANTS)
