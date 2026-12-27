"""imgmut.py: futmut.py's twin for the image of a file that lost its name (branch image-gone); the same words on the command line."""
import os, sys, pathlib
I, D = "kernel/image.c", "kernel/dev9p.c"
A, B, U = "image.a_lost_name_lets_the_file_go", "image.a_lost_name_is_not_the_slots", "dev9p.a_removed_files_image_goes"
K = {
 "none": ([], ""),
 "unlink-forgets": ([(D, "        image_cache_name_gone(dev9p.dc, p->client->spoor_devno, g2victim);\n", "")], U),
 "rename-forgets": ([(D, "        image_cache_name_gone(dev9p.dc, od->client->spoor_devno, g2victim);\n", "")], U),
 "a-refused-unlink-counts": ([(D, "    if (rc != 0) { p->fid_suspect = true; return dev9p_wire_errno(rc); }\n    if (g2have) {\n", "    if (g2have) image_cache_name_gone(dev9p.dc, p->client->spoor_devno, g2victim);\n    if (rc != 0) { p->fid_suspect = true; return dev9p_wire_errno(rc); }\n    if (g2have) {\n")], U),
 "a-refused-rename-counts": ([(D, "    if (rc != 0) {\n        od->fid_suspect = true;\n        nd->fid_suspect = true;\n", "    if (g2have) image_cache_name_gone(dev9p.dc, od->client->spoor_devno, g2victim);\n    if (rc != 0) {\n        od->fid_suspect = true;\n        nd->fid_suspect = true;\n")], U),
 "idle-images-wait": ([(I, "    spin_unlock(&g_image_lock);\n    unnamed_leave();\n}\n", "    spin_unlock(&g_image_lock);\n}\n")], A),
 "nobody-looks-later": ([(I, "    unnamed_leave();\n\n    // --- pass 1", "\n    // --- pass 1")], A),
 "one-in-use-is-taken": ([(I, "burrow_handle_count(e->burrow) != 1 ||\n                burrow_mapping_count(e->burrow) != 0)", "burrow_handle_count(e->burrow) < 1)")], A),
 "one-leaves-of-two": ([(I, "    for (u32 gone = 0;; gone++) {\n        struct Burrow *victim", "    for (u32 gone = 0; gone < 1; gone++) {\n        struct Burrow *victim")], A),
 "any-device": ([(I, "e->dc == dc && e->devno == devno && e->qid_path == qid_path", "e->dc == dc && (devno + 1u) && e->qid_path == qid_path")], A),
 "any-kind": ([(I, "e->dc == dc && e->devno == devno && e->qid_path == qid_path", "(dc + 1) && e->devno == devno && e->qid_path == qid_path")], A),
 "any-file": ([(I, "e->dc == dc && e->devno == devno && e->qid_path == qid_path", "e->dc == dc && e->devno == devno && (qid_path + 1u)")], A),
 "the-mark-stays-on-the-slot": ([(I, "    if (e->unnamed) { e->unnamed = false; g_image_unnamed--; }\n", "")], B),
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
