#!/usr/bin/env python3
"""Kernel test registry gate.

A kernel test runs only if kernel/test/test.c's g_tests names it. A test
function defined, declared and compiled but never added there passes every
build and every suite, because nothing counts what did not run:
test_devcap_clearance_audio_graph -- CAP_AUDIO_GRAPH's clearance proof --
ran zero times from N-3a-1 (79076bb4e, 2026-09-06) until a census found it
(OPEN-BUGS 2026-10-27T07:48Z).

  A. Every non-static `void test_*(void)` defined under kernel/test/ is a
     g_tests entry (RUNNERS excepted).
  B. Every test_registry.h declaration is a g_tests entry.
  C. No g_tests function or name appears twice.
  D. Every g_tests function has a definition this parser found -- so a
     definition written in a shape the pattern misses fails here instead of
     escaping A.
  E. The test that looks at what all the others have left is the last entry.
     Behind it a test could leave the pool and the accounts apart, and the
     suite would be green (S29-778 was not seen because the look came early).
  F. An entry counts only where it runs: in the braces of g_tests, outside
     comments, before the { NULL } that ends the loop. That one is there once
     and nothing is behind it, and no line of the preprocessor is among them.

--self-test plants each fault and its control.
"""

import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
TESTS = ROOT / "kernel/test"
RUNNERS = {"test_run_all"}
LAST = "test_account_the_ledger_is_the_pool_at_the_end"
DEF = re.compile(r"^(static\s+)?void\s+(test_\w+)\s*\(\s*void\s*\)\s*\{", re.M)
DECL = re.compile(r"^\s*void\s+(test_\w+)\s*\(\s*void\s*\)\s*;", re.M)
ENTRY = re.compile(r'\{\s*"([^"]+)"\s*,\s*(test_\w+)\s*,')
TABLE = re.compile(r"^struct test_case g_tests\[\] = \{\n(.*?)^\};", re.M | re.S)
SENTINEL = re.compile(r"\{\s*NULL\s*,")
# A string is matched first, so that what looks like a comment in one stays.
COMMENT = re.compile(r'"(?:[^"\\\n]|\\.)*"|//[^\n]*|/\*.*?\*/', re.S)


def table(runner):
    """What g_tests runs, as text, and what is wrong with its shape."""
    found = TABLE.findall(runner)
    if len(found) != 1:
        return "", [f"g_tests is defined {len(found)} times in the form read here"]
    text = COMMENT.sub(lambda m: m.group(0) if m.group(0)[0] == '"' else " ", found[0])
    out = []
    if re.search(r"^\s*#", text, re.M):
        out.append("g_tests has a line of the preprocessor in it, so what runs is not what is read here")
    parts = SENTINEL.split(text)
    if len(parts) != 2:
        out.append(f"g_tests has {len(parts) - 1} sentinels")
    elif ENTRY.search(parts[1]):
        out.append(f"g_tests ends before {ENTRY.search(parts[1]).group(2)}")
    return parts[0], out


def problems(sources, registry, runner):
    run, out = table(runner)
    defined = {}
    for text in sources:
        for m in DEF.finditer(text):
            defined[m.group(2)] = bool(m.group(1))
    entries = ENTRY.findall(run)
    fns = [f for _, f in entries]
    names = [n for n, _ in entries]
    listed = set(fns)
    for f in sorted(f for f, st in defined.items() if not st and f not in listed | RUNNERS):
        out.append(f"{f} is defined but g_tests never runs it")
    for f in sorted(set(DECL.findall(registry)) - listed):
        out.append(f"{f} is declared in test_registry.h but g_tests never runs it")
    for f in sorted({f for f in fns if fns.count(f) > 1}):
        out.append(f"g_tests runs {f} twice")
    for n in sorted({n for n in names if names.count(n) > 1}):
        out.append(f"g_tests names \"{n}\" twice")
    for f in sorted(listed - set(defined)):
        out.append(f"g_tests runs {f}, but no definition of it parses here")
    if LAST not in listed:
        out.append(f"g_tests does not run {LAST}, so nothing looks at what the tests leave")
    elif fns[-1] != LAST:
        out.append(f"g_tests runs {fns[-1]} behind {LAST}, which has to be the last")
    return out, len(entries)


def self_test():
    row = '    {{ "{}", {}, false, NULL }},\n'.format
    eol = '    { NULL, NULL, false, NULL },\n'

    def raw(body):
        return "struct test_case g_tests[] = {\n" + body + "};\n"

    def run(*fns):
        return raw("".join(row(n, f) for n, f in fns) + last + eol)
    last = row("x.e", LAST)
    a = row("x.a", "test_a")
    b = "void test_b(void) {\n}\n"
    src = "void test_a(void) {\n}\nstatic void test_h(void) {\n}\nvoid test_run_all(void) {\n}\n"
    src += f"void {LAST}(void) {{\n}}\n"
    reg = "void test_a(void);\n"
    one = ("x.a", "test_a")
    cases = [
        ("control", [src], reg, run(one), 0),
        ("defined, not run", [src + b], reg, run(one), 1),
        ("declared, not run", [src], reg + "void test_c(void);\n", run(one), 1),
        ("run twice", [src], reg, run(one, ("x.a2", "test_a")), 1),
        ("named twice", [src + b], reg, run(one, ("x.a", "test_b")), 1),
        ("run, never parsed", [src], reg, run(one, ("x.z", "test_z")), 1),
        ("brace on its own line", [src + "void test_b(void)\n{\n}\n"], reg, run(one, ("x.b", "test_b")), 0),
        ("one behind the last", [src], reg, raw(last + a + eol), 1),
        # Each of these was green while the last look did not run. It is defined, too, so two are told.
        ("the last one missing", [src], reg, raw(a + eol), 2),
        ("the last one in a comment", [src], reg, raw(a + "//" + last + eol), 2),
        ("in a long comment", [src], reg, raw(a + "/*\n" + last + "*/\n" + eol), 2),
        ("behind the sentinel", [src], reg, raw(a + eol + last), 3),
        ("under #if 0", [src], reg, raw(a + "#if 0\n" + last + "#endif\n" + eol), 1),
        ("two sentinels", [src], reg, raw(a + last + eol + eol), 1),
        ("no sentinel", [src], reg, raw(a + last), 1),
        ("a comment in a name", [src], reg, run(("x./*a", "test_a")), 0),
        ("a table of another shape", [src], reg, run(one).replace("] = {", "] ={"), 5),
    ]
    bad = 0
    for name, sources, registry, runner, want in cases:
        got = len(problems(sources, registry, runner)[0])
        if got != want:
            print(f"  self-test {name}: want {want} problem(s), got {got}")
            bad += 1
    print(f"self-test: {len(cases) - bad}/{len(cases)}")
    return 1 if bad else 0


def main(argv):
    if argv[:1] == ["--self-test"]:
        return self_test()
    sources = [p.read_text(encoding="utf-8") for p in sorted(TESTS.glob("*.c"))]
    registry = (TESTS / "test_registry.h").read_text(encoding="utf-8")
    runner = (TESTS / "test.c").read_text(encoding="utf-8")
    found, n = problems(sources, registry, runner)
    # Guard the guard: a g_tests that parses as near-empty would pass B and C
    # vacuously and turn A into noise.
    if n < 1000:
        print(f"FAIL: g_tests parsed as {n} entries -- the entry format no longer "
              f"matches, so these checks would pass vacuously")
        return 1
    if found:
        print("FAIL: the kernel test registry is incomplete")
        for p in found:
            print(f"  - {p}")
        return 1
    print(f"test registry OK: {n} g_tests entries, every defined test runs")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
