#!/usr/bin/env python3
"""Drive check-pic-archives.py with archives compiled both ways. Needs clang, llvm-ar and ld.lld."""
import os
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LLVM = os.environ.get("LLVM_PREFIX", "/opt/homebrew/opt/llvm")
LLD = os.environ.get("LLD_PREFIX", "/opt/homebrew/opt/lld") + "/bin/ld.lld"

# Data another file defines, a table of pointers, and a call out: each needs a
# fixed address, or nothing, by how it is compiled.
SOURCES = {
    "data": "extern int elsewhere; int own; int f(void) { return elsewhere + own; }\n",
    "table": "extern int g(void); int h(void) { return g(); } int (*const table[])(void) = { h };\n",
    "leaf": "int leaf(int x) { return x + 1; }\n",
}


def main():
    failed = 0
    with tempfile.TemporaryDirectory() as d:
        def archive(name, parts):
            objs = []
            for i, (src, flag) in enumerate(parts):
                c, o = f"{d}/{name}{i}.c", f"{d}/{name}{i}.o"
                with open(c, "w", encoding="utf-8") as f:
                    f.write(SOURCES[src])
                subprocess.run([f"{LLVM}/bin/clang", "--target=aarch64-unknown-none-elf", "-O2", flag, "-c", c, "-o", o], check=True)
                objs.append(o)
            a = f"{d}/{name}.a"
            subprocess.run([f"{LLVM}/bin/llvm-ar", "rcs", a] + objs, check=True)
            return a

        with open(f"{d}/text.a", "w", encoding="utf-8") as f:
            f.write("not an archive\n")
        good = archive("good", [(s, "-fPIC") for s in SOURCES])
        cases = [
            ("every member with -fPIC", [good], 0, ""),
            ("data at a fixed address", [archive("fixed", [("data", "-fno-pic")])], 1, "cannot be used against"),
            ("one such member among good ones", [archive("mixed", [("leaf", "-fPIC"), ("table", "-fPIC"), ("data", "-fno-pic")])], 1, "mixed.a"),
            ("a program's flags, -fPIE", [archive("pie", [("data", "-fPIE")])], 1, "cannot be used against"),
            ("the second of two archives", [good, f"{d}/fixed.a"], 1, "fixed.a"),
            ("an absent file", [f"{d}/none.a"], 1, "none.a"),
            ("not an archive", [f"{d}/text.a"], 1, "text.a"),
            ("no archive named", [], 2, "required"),
        ]
        for what, args, rc, says in cases:
            r = subprocess.run([sys.executable, f"{ROOT}/tools/check-pic-archives.py", "--lld", LLD] + args,
                               capture_output=True, text=True, check=False)
            ok = r.returncode == rc and says in r.stderr and (rc != 0 or not r.stderr)
            failed += not ok
            print(f"{'ok' if ok else 'FAIL'}: {what}" + ("" if ok else f": rc {r.returncode}, wanted {rc}: {r.stderr[-300:]}"))
        print(f"{len(cases) - failed} of {len(cases)} cases")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
