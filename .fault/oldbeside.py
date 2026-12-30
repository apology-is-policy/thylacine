"""oldbeside.py <tree>: the helper thread as it was before 30 December 2026 16:4x (it says that it ran only behind what it does, and its caller may move), and it says whether it had begun."""
import pathlib, sys
r = pathlib.Path(sys.argv[1])
def edit(f, pairs):
    p = r / f; s = p.read_text()
    for a, b in pairs: assert s.count(a) == 1, (f, s.count(a), a); s = s.replace(a, b)
    p.write_text(s)
edit("kernel/test/test.c", [
 ("    current_thread()->in_syscall = 1u;\n    __atomic_store_n(&g_beside_ran, true, __ATOMIC_RELEASE);\n    if (g_beside_does) g_beside_does();\n    current_thread()->in_syscall = 0u;\n",
  "    g_beside_began = true;\n    if (g_beside_does) g_beside_does();\n    __atomic_store_n(&g_beside_ran, true, __ATOMIC_RELEASE);\n"),
 ("    g_beside_by->cpu_pinned = true;\n", "    g_beside_began = false;\n"),
 ("static bool           g_beside_by_pinned;\n", "static bool           g_beside_by_pinned;\nvolatile bool g_beside_began;\n")])
edit("kernel/test/test_long_loops.c", [
 ("    (void)image_cache_reclaim_dev('L', 1600);\n", "    const u32 cpu = (u32)smp_cpu_idx_self();\n    (void)image_cache_reclaim_dev('L', 1600);\n"),
 ("    (void)image_cache_reclaim_dev('L', 1600);\n    phys_wipes_watch_for_test(false);\n    g_ll[2] = test_beside_ran();\n",
  "    (void)image_cache_reclaim_dev('L', 1600);\n    phys_wipes_watch_for_test(false);\n    g_ll[2] = test_beside_ran();\n    g_ll[4] = g_beside_began; g_ll[5] = cpu != (u32)smp_cpu_idx_self();\n"),
 ('    return g_ll[2] ? NULL : "many let the thread beside run";\n',
  '    return g_ll[2] ? NULL : g_ll[4] ? (g_ll[5] ? "it had begun and was not through; its caller was moved" : "it had begun; its caller stayed") : "it had not begun";\n'),
 ("static const char *ll_wiped(void (*child)(void *)) {\n", "static const char *ll_wiped(void (*child)(void *)) {\n")])
s = (r / "kernel/test/test_long_loops.c").read_text(); i = s.index("\nstatic "); (r / "kernel/test/test_long_loops.c").write_text(s[:i] + "\n#include <thylacine/smp.h>\nextern volatile bool g_beside_began;" + s[i:])
