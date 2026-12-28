"""imgmut4.py: imgmut3.py for version 4 (counts and mark in one hold everywhere, a killed removal, the review's own faults): futmut.py's twin for the image of a file that lost its name (branch image-gone, the mark on the Burrow) and for a held key at the seat (held-chord); the same words on the command line."""
import os, sys, pathlib
I, D, W, P = "kernel/image.c", "kernel/dev9p.c", "kernel/burrow.c", "kernel/proc.c"
A, B, U, L = "image.a_lost_name_lets_the_file_go", "image.a_lost_name_and_another", "dev9p.a_removed_files_image_goes", "dev9p.a_removed_programs_last_mapping"
LOOK = "g_image[i].dc != dc || g_image[i].devno != devno)\n                continue;\n            struct Burrow *b = g_image[i].burrow;\n            if ((which == LEAVE_FILE && g_image[i].qid_path != qid_path) ||\n                (which == LEAVE_UNNAMED && !b->unnamed))"
N = "image.a_lost_names_number_is_anothers"
X, Z, V = "image.a_lost_name_meets_the_last_drop", "image.a_lost_name_takes_every_window", "dev9p.a_killed_removal_lets_the_image_go"
HOLD = "    hold_gap(v, BURROW_BEFORE_MARK);\n    spin_lock(&v->lock);\n    v->unnamed = true;\n    bool idle = v->handle_count == 1 && v->mapping_count == 0;\n    spin_unlock(&v->lock);\n    hold_gap(v, BURROW_AFTER_MARK);\n"
ASK = "    if (rc == 0 || thread_death_reaches(current_thread()))\n        image_cache_name_gone("
K = {
 "none": ([], ""),
 "unlink-forgets": ([(D, "    if (g2have) name_gone(p->client, g2victim, rc);\n", "")], U),
 "rename-forgets": ([(D, "    if (g2have) name_gone(od->client, g2victim, rc);\n", "")], U),
 "a-refused-unlink-counts": ([(D, "    if (g2have) name_gone(p->client, g2victim, rc);\n", "    if (g2have) name_gone(p->client, g2victim, 0);\n")], U),
 "a-refused-rename-counts": ([(D, "    if (g2have) name_gone(od->client, g2victim, rc);\n", "    if (g2have) name_gone(od->client, g2victim, 0);\n")], U),
 "a-killed-removal-forgets": ([(D, ASK, "    if (rc == 0)\n        image_cache_name_gone(")], V),
 "the-mark-after-the-hold": ([(W, HOLD, "    hold_gap(v, BURROW_BEFORE_MARK);\n    spin_lock(&v->lock);\n    bool idle = v->handle_count == 1 && v->mapping_count == 0;\n    spin_unlock(&v->lock);\n    hold_gap(v, BURROW_AFTER_MARK);\n    v->unnamed = true;\n")], X),
 "the-counts-before-the-hold": ([(W, HOLD, "    bool idle = v->handle_count == 1 && v->mapping_count == 0;\n    hold_gap(v, BURROW_BEFORE_MARK);\n    spin_lock(&v->lock);\n    v->unnamed = true;\n    spin_unlock(&v->lock);\n    hold_gap(v, BURROW_AFTER_MARK);\n")], X),
 "one-batch-only": ([(I, "        if (nv < IMAGE_RECLAIM_BATCH) return total;\n", "        if (nv < IMAGE_RECLAIM_BATCH || which == LEAVE_FILE) return total;\n")], Z),
 "one-in-use-is-not-marked": ([(W, "    v->unnamed = true;\n    bool idle = v->handle_count == 1 && v->mapping_count == 0;\n", "    bool idle = v->handle_count == 1 && v->mapping_count == 0;\n    v->unnamed = idle;\n")], A),
 "one-in-use-is-taken": ([(W, "    bool idle = v->handle_count == 1 && v->mapping_count == 0;\n", "    bool idle = v->handle_count >= 1;\n")], A),
 "the-last-drop-looks-at-no-mark": ([(W, "    if (v->unnamed) return true;\n", "")], A),
 "the-last-mapping-hands-nothing-on": ([(W, "    if (let_go) v->handle_count++;\n", "    if (v->unnamed) let_go = false;\n    if (let_go) v->handle_count++;\n")], L),
 "the-device-goes-with-it": ([(W, "    else if (let_go && unnamed)\n", "    else if (let_go && unnamed && dc < 0)\n")], A),
 "the-last-drop-goes-by-the-number": ([(W, "        image_cache_reclaim_unnamed(dc, devno);\n", "        image_cache_name_gone(dc, devno, v->file_qid_path);\n")], N),
 "the-last-drop-leaves-it": ([(I, "(which == LEAVE_UNNAMED && !b->unnamed))", "(which == LEAVE_UNNAMED && b->unnamed))")], A),
 "a-hit-takes-the-mark-off": ([(I, "            burrow_ref(cached);              // the caller's handle ref\n", "            burrow_ref(cached);              // the caller's handle ref\n            cached->unnamed = false;\n")], B),
 "any-device": ([(I, LOOK, LOOK.replace("g_image[i].devno != devno", "(which != LEAVE_FILE && g_image[i].devno != devno)"))], A),
 "any-kind": ([(I, LOOK, LOOK.replace("g_image[i].dc != dc", "(which != LEAVE_FILE && g_image[i].dc != dc)"))], A),
 "any-file": ([(I, LOOK, LOOK.replace("(which == LEAVE_FILE && g_image[i].qid_path != qid_path)", "(which == LEAVE_FILE && g_image[i].qid_path != qid_path && !dc)"))], A),
 "a-held-key-types": ([(P, "g_seat.phase == SEAT_EXCLUSIVE && m->value == 1 &&", "g_seat.phase == SEAT_EXCLUSIVE && m->value != 0 &&")], "cons.graphical_seat_gate"),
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
