"""oldbeside2.py <tree> <old|oldslow|pinslow|new|newslow>: the helper thread of the tests with a thread beside, and what each look at it finds.
old: as before 30 December 2026 (it says that it ran only behind what it does; no hold off the tick; its caller may move). oldslow: old, no tick takes the CPU from the helper, and 20 ms go by before
its first word. pinslow: oldslow with the caller pinned, and that alone. new: the tree's own. newslow: the tree's own with the 20 ms."""
import pathlib, sys
r = pathlib.Path(sys.argv[1]); mode = sys.argv[2]
p = r / "kernel/test/test.c"; s = p.read_text()
def sub(a, b):
    global s
    assert s.count(a) == 1, (s.count(a), a); s = s.replace(a, b)
wait = '    { u64 x, y; __asm__ __volatile__("mrs %0, cntvct_el0" : "=r"(x)); do __asm__ __volatile__("isb; mrs %0, cntvct_el0" : "=r"(y)); while (y - x < 1250000u); }\n'
new = ("    current_thread()->in_syscall = 1u;\n    __atomic_store_n(&g_beside_ran, true, __ATOMIC_RELEASE);\n    if (g_beside_does) g_beside_does();\n    current_thread()->in_syscall = 0u;\n")
began = "    g_beside_began = true;\n"
ran = "    __atomic_store_n(&g_beside_ran, true, __ATOMIC_RELEASE);\n"
does = "    if (g_beside_does) g_beside_does();\n"
on, off = "    current_thread()->in_syscall = 1u;\n", "    current_thread()->in_syscall = 0u;\n"
body = {"old": began + does + ran, "oldslow": on + wait + began + does + ran + off, "pinslow": on + wait + began + does + ran + off,
        "new": on + began + ran + does + off, "newslow": on + wait + began + ran + does + off}[mode]
sub(new, body)
pin = "    g_beside_by->cpu_pinned = true;\n"
sub(pin, (pin if mode in ("pinslow", "new", "newslow") else "") + "    g_beside_began = false; g_beside_cpu = smp_cpu_idx_self();\n")
sub("static bool           g_beside_by_pinned;\n", "static bool           g_beside_by_pinned;\nstatic volatile bool  g_beside_began;\nstatic unsigned       g_beside_cpu;\nstatic char           g_beside_look[] = \"many let the thread beside run: began ? state ? caller from ? on ? asked ?\";\nconst char *test_beside_look(void);\nconst char *test_beside_look(void) { return g_beside_look; }\n")
sub("    return __atomic_load_n(&g_beside_ran, __ATOMIC_ACQUIRE);\n",
    "    const bool has = __atomic_load_n(&g_beside_ran, __ATOMIC_ACQUIRE);\n    const unsigned v[5] = { g_beside_began, g_beside ? (unsigned)g_beside->state : 9u, g_beside_cpu, smp_cpu_idx_self(), sched_need_resched_pending(g_beside_cpu) };\n"
    "    unsigned k = 0;\n    for (char *c = g_beside_look + 31; *c && k < 5; c++) if (*c == '?' || (*c >= '0' && *c <= '9')) *c = (char)('0' + v[k++] % 10u);\n    return has;\n")
p.write_text(s)
q = r / "kernel/test/test_long_loops.c"; t = q.read_text(); a = '    return g_ll[2] ? NULL : "many let the thread beside run";\n'; assert t.count(a) == 1
t = t.replace(a, "    return g_ll[2] ? NULL : test_beside_look();\n"); i = t.index("\nstatic "); q.write_text(t[:i] + "\nextern const char *test_beside_look(void);" + t[i:])
print("helper:", mode)
