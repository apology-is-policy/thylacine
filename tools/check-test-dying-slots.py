#!/usr/bin/env python3
"""Kernel test_dying slot gate.

test_dying_start enters its slot on the runner's list for the rest of the
boot, and the runner's sweep reads every listed slot after every test
(kernel/test/test.h). A slot on a test's stack would leave the list naming a
dead frame, which the next test's frames overwrite, and the sweep would act
on whatever lies there. The harness cannot tell such a slot at run time:
test_dying_start runs on the boot thread, whose stack has no Thread bounds.

  A. Every object of type `struct test_dying` declared under kernel/test/ is a
     file-scope `static` declaration: the line starts `static struct
     test_dying`. Pointers to one are not slots.
  B. Every test_dying_start call passes `&<slot>`, a slot A found in the same
     file.
  C. Every mention of `struct test_dying` and of `test_dying_start(` parses as
     one of the shapes above -- so a shape this parser misses fails here
     instead of escaping A or B -- and at least one call is found.

Comments and string literals are blanked first. --self-test plants each fault
and its control.
"""

import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
TESTS = ROOT / "kernel/test"
TYPE = re.compile(r"\bstruct\s+test_dying\b")
CALL = re.compile(r"\btest_dying_start\s*\(")
QUAL = re.compile(r"\s*(?:const|volatile)\b")
IDENT = re.compile(r"\s*([A-Za-z_]\w*)")
STATIC_LINE = re.compile(r"static\s+")
SLOT_ARG = re.compile(r"&\s*([A-Za-z_]\w*)")
# After a depth-0 comma in a declaration: a bare declarator of the same base
# type (an object unless it starts with '*').
NEXT_DECLARATOR = re.compile(r"\s*([A-Za-z_]\w*)\s*(?:\[[^\]]*\]\s*)*[,;=]")


def blank(text):
    """Comments and string/char literals replaced by spaces, newlines kept."""
    out, i, n = [], 0, len(text)
    while i < n:
        c = text[i]
        if text.startswith("//", i):
            j = text.find("\n", i)
            j = n if j < 0 else j
            out.append(" " * (j - i))
            i = j
        elif text.startswith("/*", i):
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append("".join(ch if ch == "\n" else " " for ch in text[i:j]))
            i = j
        elif c in "\"'":
            j = i + 1
            while j < n and text[j] != c:
                j += 2 if text[j] == "\\" else 1
            j = min(j + 1, n)
            out.append(" " * (j - i))
            i = j
        else:
            out.append(c)
            i += 1
    return "".join(out)


def line_of(text, pos):
    return text.count("\n", 0, pos) + 1


def declarators(text, start):
    """The rest of a declaration from `start` (just past the base type) to its
    depth-0 end: yields (is_object, name) per declarator. Stops at ';', '{',
    or a ')' closing the enclosing parameter list."""
    depth, i, n, first = 0, start, len(text), True
    while i < n:
        if first:
            m = QUAL.match(text, i)
            while m:
                i = m.end()
                m = QUAL.match(text, i)
            j = i
            while j < n and text[j].isspace():
                j += 1
            if j < n and text[j] == "*":
                yield (False, None)
            else:
                m = IDENT.match(text, i)
                if m:
                    k = m.end()
                    while k < n and text[k].isspace():
                        k += 1
                    is_fn = k < n and text[k] == "("
                    yield (not is_fn, m.group(1))
            first = False
        c = text[i]
        if c in "([":
            depth += 1
        elif c in ")]":
            if depth == 0:
                return
            depth -= 1
        elif depth == 0 and c in ";{":
            return
        elif depth == 0 and c == ",":
            m = NEXT_DECLARATOR.match(text, i + 1)
            if m:
                yield (True, m.group(1))
        i += 1


def scan(name, raw):
    """Problems in one file, the static slots it declares, and its call count."""
    text = blank(raw)
    out, slots, calls = [], set(), 0
    for m in TYPE.finditer(text):
        j = m.end()
        while j < len(text) and text[j].isspace():
            j += 1
        nxt = text[j] if j < len(text) else ""
        if nxt and nxt in "{;)":            # the definition, a forward declaration, sizeof
            continue
        bol = text.rfind("\n", 0, m.start()) + 1
        prefix = text[bol:m.start()]
        file_static = STATIC_LINE.fullmatch(prefix) is not None
        found = False
        for is_object, ident in declarators(text, m.end()):
            found = True
            if not is_object:
                continue
            if file_static:
                slots.add(ident)
            else:
                out.append(f"{name}:{line_of(text, m.start())}: struct test_dying {ident} "
                           f"is not a file-scope static declaration")
        if not found:
            out.append(f"{name}:{line_of(text, m.start())}: a struct test_dying mention "
                       f"this check cannot read")
    for m in CALL.finditer(text):
        i, depth = m.end(), 0
        while i < len(text) and not (depth == 0 and text[i] in ",)"):
            depth += text[i] in "([{"
            depth -= text[i] in ")]}"
            i += 1
        arg = text[m.end():i].strip()
        if TYPE.match(arg):                 # the definition or a prototype
            continue
        calls += 1
        a = SLOT_ARG.fullmatch(arg)
        if not a:
            out.append(f"{name}:{line_of(text, m.start())}: test_dying_start({arg}, ...) "
                       f"does not pass &<slot>")
        else:
            out.append((name, line_of(text, m.start()), a.group(1)))
    return out, slots, calls


def problems(files):
    out, total = [], 0
    for name, raw in files:
        found, slots, calls = scan(name, raw)
        total += calls
        for p in found:
            if isinstance(p, tuple):
                fname, line, ident = p
                if ident not in slots:
                    out.append(f"{fname}:{line}: test_dying_start(&{ident}, ...) passes no "
                               f"file-scope static slot of this file")
            else:
                out.append(p)
    if total == 0:
        out.append("no test_dying_start call found -- the call shape no longer matches, "
                   "so these checks would pass vacuously")
    return out, total


def self_test():
    use = "void t(void) {\n    test_dying_start(&g_a, fn, NULL, false);\n}\n"
    hdr = ("struct test_dying {\n    int tid;\n};\n"
           "bool test_dying_start(struct test_dying *d, void (*fn)(void *arg), void *arg,\n"
           "                      bool dead_now);\n"
           "bool test_dying_done(const struct test_dying *d);\n")
    ok = "static struct test_dying g_a;\n" + use
    cases = [
        ("control", [("h", hdr), ("a.c", ok)], 0),
        ("control: padded, a comment, an array, sizeof",
         [("h", hdr), ("a.c", "static struct test_dying     g_a;   // why\n"
                              "static struct test_dying g_v[2];\n"
                              "static u64 n = sizeof(struct test_dying);\n" + use)], 0),
        ("control: a call over lines", [("h", hdr), ("a.c", "static struct test_dying g_a;\n"
                                          "void t(void) {\n    test_dying_start(\n        &g_a, fn,\n"
                                          "        NULL, false);\n}\n")], 0),
        ("control: one in a comment or string",
         [("h", hdr), ("a.c", ok + "// struct test_dying x;\nconst char *s = \"struct test_dying y;\";\n")], 0),
        ("a slot on the stack", [("h", hdr), ("a.c", "void t(void) {\n    struct test_dying s;\n"
                                                    "    test_dying_start(&s, fn, NULL, false);\n}\n")], 2),
        ("a static slot in a function", [("h", hdr), ("a.c", "void t(void) {\n    static struct test_dying s;\n"
                                                           "    test_dying_start(&s, fn, NULL, false);\n}\n")], 2),
        ("a file-scope slot, not static", [("h", hdr), ("a.c", "struct test_dying g_a;\n" + use)], 2),
        ("a slot by value as a parameter", [("h", hdr), ("a.c", ok + "void f(struct test_dying d);\n")], 1),
        ("a pointer, then an object", [("h", hdr), ("a.c", ok + "void t2(void) {\n"
                                                        "    struct test_dying *p, q;\n}\n")], 1),
        ("a call through a pointer", [("h", hdr), ("a.c", ok + "void t3(struct test_dying *d) {\n"
                                                       "    test_dying_start(d, fn, NULL, false);\n}\n")], 1),
        ("a slot of another file", [("h", hdr), ("a.c", "static struct test_dying g_b;\n" + use)], 1),
        ("no call at all", [("h", hdr), ("a.c", "static struct test_dying g_a;\n")], 1),
        ("a shape it cannot read", [("h", hdr), ("a.c", ok + "struct test_dying\n")], 1),
    ]
    bad = 0
    for name, files, want in cases:
        got = len(problems(files)[0])
        if got != want:
            print(f"  self-test {name}: want {want} problem(s), got {got}")
            bad += 1
    print(f"self-test: {len(cases) - bad}/{len(cases)}")
    return 1 if bad else 0


def main(argv):
    if argv[:1] == ["--self-test"]:
        return self_test()
    paths = sorted(TESTS.glob("*.c")) + sorted(TESTS.glob("*.h"))
    files = [(str(p.relative_to(ROOT)), p.read_text(encoding="utf-8")) for p in paths]
    found, calls = problems(files)
    if found:
        print("FAIL: a test_dying slot without static storage, or a start not given one")
        for p in found:
            print(f"  - {p}")
        return 1
    nslots = sum(len(scan(n, r)[1]) for n, r in files)
    print(f"test_dying slots OK: {nslots} file-scope static slots, {calls} test_dying_start calls")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
