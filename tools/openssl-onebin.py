#!/usr/bin/env python3
"""tools/openssl-onebin.py -- the OpenSSL test programs a recording names, as one program.

Each of upstream's test programs links libcrypto and libssl whole, so staging
them one by one is over a gigabyte of the same code. Here they become one
program, BUILD/test/openssl-tests, and BUILD/test/<name> a link to it. It runs
the test its argv[0] names.

A program's own objects, and what they use of libtestutil, are joined into one
relocatable object whose symbols are all made local but its main, renamed. So
two programs may define one name, and each keeps its own copy of libtestutil's
state. The objects of each program are read out of the Makefile that Configure
wrote; a program it does not link is refused.
"""
import argparse
import json
import os
import re
import shlex
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

NAME = "openssl-tests"


def die(msg):
    sys.exit(f"openssl-onebin: {msg}")


def programs(recording):
    """The test programs the recording starts."""
    names = {r["argv"][0] for rec in recording["recipes"] for r in rec["runs"]}
    odd = sorted(n for n in names if not re.fullmatch(r"\{B\}/test/[A-Za-z0-9_-]+", n))
    if odd or not names:
        die(f"the recording starts {odd[0] if odd else 'nothing'}")
    return sorted(n.rsplit("/", 1)[1] for n in names)


def link_lines(makefile, names):
    """{program: (its objects, the libraries after them)}, from the Makefile's link rules."""
    text = makefile.replace("\\\n", " ")
    values = dict(re.findall(r"^([A-Z_]+)=[ \t]*(.*)$", text, re.M))

    def expand(s, depth=0):
        if depth > 8:
            die(f"the Makefile's variables do not end: {s[:80]}")
        out = re.sub(r"\$\(([A-Z_]+)\)", lambda m: values.get(m[1], ""), s)
        return out if out == s else expand(out, depth + 1)

    out = {}
    for n in names:
        m = re.findall(rf"^\t.*\s-o test/{re.escape(n)}\s(.*)$", text, re.M)
        if len(m) != 1:
            die(f"the Makefile has {len(m)} link rules for test/{n}")
        words = shlex.split(expand(m[0]))
        own = [w for w in words if w.endswith(".o") or w == "test/libtestutil.a"]
        if not any(w.endswith(".o") for w in own):
            die(f"test/{n} is linked from no object")
        out[n] = own, [w for w in words if w not in own]
    return out


def main_name(program):
    return "test_main_" + re.sub(r"\W", "_", program)


def table(names):
    """The C source of the program that picks a test."""
    return ('#include <stdio.h>\n#include <string.h>\n'
            + "".join(f"int {main_name(n)}(int, char **);\n" for n in names)
            + "static const struct { const char *name; int (*run)(int, char **); } tests[] = {\n"
            + "".join(f'    {{ "{n}", {main_name(n)} }},\n' for n in names)
            + "};\n"
            "int main(int argc, char **argv)\n{\n"
            "    const char *arg = argc > 0 ? argv[0] : \"\", *slash = strrchr(arg, '/');\n"
            "    const char *name = slash != NULL ? slash + 1 : arg;\n"
            "    for (size_t i = 0; i < sizeof tests / sizeof *tests; i++)\n"
            "        if (strcmp(name, tests[i].name) == 0)\n"
            "            return tests[i].run(argc, argv);\n"
            "    fprintf(stderr, \"" + NAME + ": no test is named %s\\n\", name);\n"
            "    return 127;\n}\n")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    for o in ("build", "recording", "cc", "lld", "objcopy", "log"):
        ap.add_argument("--" + o, required=True)
    ap.add_argument("--jobs", type=int, default=4)
    a = ap.parse_args()
    build = os.path.realpath(a.build)
    names = programs(json.load(open(os.path.join(a.recording, "recording.json"))))
    if NAME in names:
        die(f"upstream has a test named {NAME} now")
    links = link_lines(open(f"{build}/Makefile").read(), names)
    log = open(a.log, "w")

    def run(argv):
        r = subprocess.run(argv, cwd=build, capture_output=True, text=True, check=False)
        log.write(f"$ {' '.join(argv)[:2000]}\n{r.stdout[-20000:]}{r.stderr[-20000:]}")
        log.flush()
        return "" if r.returncode == 0 else f"{argv[0]} failed ({r.returncode}): {r.stderr[-1500:]}"

    # What the link rules name, by make: the objects and the archives among them.
    archives = [w for _own, rest in links.values() for w in rest if w.endswith(".a")]
    wanted = sorted({w for own, _rest in links.values() for w in own} | set(archives) | {"libcrypto.a", "libssl.a"})
    if why := run(["make", f"-j{a.jobs}"] + wanted):
        die(why)

    parts = f"{build}/test/{NAME}.parts"
    os.makedirs(parts, exist_ok=True)

    def join(n):
        part = f"{parts}/{n}.o"
        return (run([a.lld, "-r", "-u", "main", "-o", part] + links[n][0])
                # In two calls: which of the two names a kept symbol goes by differs between objcopies.
                or run([a.objcopy, f"--redefine-sym=main={main_name(n)}", part])
                or run([a.objcopy, f"--keep-global-symbol={main_name(n)}", part]))

    with ThreadPoolExecutor(a.jobs) as ex:
        for n, why in zip(names, ex.map(join, names)):
            if why:
                die(f"{n}: {why}")
    with open(f"{parts}/table.c", "w") as f:
        f.write(table(names))
    libs = list(dict.fromkeys(w for n in names for w in links[n][1]))
    if why := run(shlex.split(a.cc) + ["-O2", "-Wall", "-Werror", "-static", "-L.", "-o", f"test/{NAME}", f"{parts}/table.c"]
                  + [f"{parts}/{n}.o" for n in names] + ["-Wl,--start-group"] + libs + ["-Wl,--end-group"]):
        die(why)
    for n in names:
        link = f"{build}/test/{n}"
        if os.path.lexists(link):
            os.remove(link)
        os.symlink(NAME, link)
    print(f"openssl-onebin: {len(names)} test programs in one, {os.path.getsize(f'{build}/test/{NAME}') >> 20} MiB")


if __name__ == "__main__":
    main()
