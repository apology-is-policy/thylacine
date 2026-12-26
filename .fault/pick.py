"""pick.py <tree> <list of faults>: the kernel's suite runs only the tests that the list names, then the boot ends. (From m86/r80/fc.sh.)"""
import pathlib, sys
r = pathlib.Path(sys.argv[1])
want = sorted({t.lstrip("~") for l in open(sys.argv[2]) for t in l.split()[2:] if t[0] != "!"} | {"power."})
names = ", ".join('"%s"' % w for w in want)
pick = ("    static const char *const only[] = { " + names + " };\n"
        "    for (int i = 0; g_tests[i].fn != NULL; i++) {\n"
        "        bool wanted = false;\n"
        "        for (unsigned k = 0; k < sizeof only / sizeof only[0] && !wanted; k++) {\n"
        "            const char *a = only[k], *b = g_tests[i].name;\n"
        "            while (*a && *a == *b) { a++; b++; }\n"
        "            wanted = *a == 0;\n"
        "        }\n"
        "        if (!wanted) continue;\n"
        "        current_test = &g_tests[i];\n")
for f, a, b in (("kernel/test/test.c", "    for (int i = 0; g_tests[i].fn != NULL; i++) {\n        current_test = &g_tests[i];\n", pick),
                ("kernel/main.c", "    boot_stack_report();\n", "    boot_stack_report();\n    extinction(\"pace: the suite is over\");\n")):
    p = r / f; s = p.read_text(); assert s.count(a) == 1, f; p.write_text(s.replace(a, b))
print(len(want), "tests or groups of tests")
