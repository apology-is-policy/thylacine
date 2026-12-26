#!/usr/bin/env python3
"""test-webkit-program.py: tools/build.sh's webkit_program_ok, asked both ways.

It is what every program that holds JavaScriptCore has to pass once it is linked: a static ET_EXEC, nothing writable and
executable, an ISB in the functions through which a thread comes to code of another CPU, and the Wasm space sync. No run on the
device shows one of them missing. Here a program of six functions with the real names is linked by the real tools; it has to
pass, and with one thing wrong it has to be refused for that thing.

test-webkit-program.py [--llvm PREFIX] [--lld PREFIX]
"""
import argparse, os, re, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
UNPARK = "_ZN3JSC14MachineThreads19unparkCurrentThreadEv"
SYNC = "_ZN3JSC4Wasm33resetInstructionCacheOnAllThreadsEv"
NOPS = "    nop\n" * 8


def source(build):
    """The program, its names read out of build.sh's own table."""
    rows = re.search(r"done <<'ISBSYMS'\n(.*?)\nISBSYMS\n", build, re.S)[1].split("\n")
    text = {}
    for row in rows:
        symbol, _, after = (row.split() + [""])[:3]
        text[symbol] = "    isb\n" + (f"    bl {after}Ev\n" if after else "") + NOPS + "    ret\n"
        if after:
            text[after + "Ev"] = NOPS + "    ret\n"
    text[SYNC] = "    mov x8, #128\n    svc #0\n" + NOPS + "    ret\n"
    assert len(rows) == 4 and UNPARK in text and len(text) == 6, rows
    return text


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--llvm", default=os.environ.get("LLVM_PREFIX", "/opt/homebrew/opt/llvm"))
    p.add_argument("--lld", default=os.environ.get("LLD_PREFIX", "/opt/homebrew/opt/lld"))
    a = p.parse_args()
    build = open(os.path.join(ROOT, "tools/build.sh")).read()
    check = re.search(r"^webkit_program_ok\(\) \{\n.*?^\}\n", build, re.S | re.M)[0]
    good = source(build)
    after = next(n for n in good if "initializeExports" in n)
    final = next(n for n in good if "finalizeCreation" in n)

    def but(name, old, new):
        assert good[name].count(old) == 1, (name, old)
        return {**good, name: good[name].replace(old, new)}

    cases = [
        ("as it has to be", good, [], None),
        ("position independent", good, ["-pie"], "not an ET_EXEC"),
        ("dynamic", good, ["DYNAMIC"], "has PT_DYNAMIC"),
        ("writable code", good, ["-N"], "both writable and executable"),
        ("no isb at a wake", but(UNPARK, "    isb\n", "    nop\n"), [], "unparkCurrentThread(patch-0004) has no isb"),
        ("a name gone", {n: t for n, t in good.items() if n != UNPARK}, [], "no MachineThreads::unparkCurrentThread(patch-0004) to disassemble"),
        ("the isb behind the call", but(final, f"    isb\n    bl {after}\n", f"    bl {after}\n    isb\n"), [], "its isb is not before its call"),
        ("the call gone", but(final, f"    bl {after}\n", "    nop\n"), [], "its isb is not before its call"),
        ("no sync", but(SYNC, "    svc #0\n", "    nop\n"), [], "issues no SYS_ICACHE_SYNC_SPACE"),
        ("another call", but(SYNC, "#128", "#129"), [], "issues no SYS_ICACHE_SYNC_SPACE"),
        ("the number overwritten", but(SYNC, "    svc #0\n", "    ldr x8, [x0]\n    svc #0\n"), [], "issues no SYS_ICACHE_SYNC_SPACE"),
        ("no sync function", {n: t for n, t in good.items() if n != SYNC}, [], "no Wasm::resetInstructionCacheOnAllThreads to disassemble"),
    ]
    red = 0
    with tempfile.TemporaryDirectory() as d:
        for name, text, flags, want in cases:
            with open(f"{d}/t.S", "w") as f:
                f.write("    .data\n    .globl word\nword: .quad 1\n    .text\n    .globl _start\n_start: ret\n")
                f.writelines(f"    .globl {n}\n    .type {n}, %function\n{n}:\n{t}    .size {n}, . - {n}\n" for n, t in text.items())
            subprocess.run([f"{a.llvm}/bin/clang", "--target=aarch64-linux-musl", "-c", f"{d}/t.S", "-o", f"{d}/t.o"], check=True)
            link = [f"{a.lld}/bin/ld.lld", f"{d}/t.o", "-o", f"{d}/t"]
            if flags == ["DYNAMIC"]:   # an ET_EXEC that names a library: what a missing -static makes
                subprocess.run([f"{a.lld}/bin/ld.lld", "-shared", f"{d}/t.o", "-o", f"{d}/lib.so"], check=True)
                link += [f"{d}/lib.so"]
            else:
                link += ["-static", *flags]
            subprocess.run(link, check=True)
            r = subprocess.run(["/bin/bash", "-c", check + 'webkit_program_ok "$1" "$2"', "-", "it", f"{d}/t"],
                               env={**os.environ, "LLVM_PREFIX": a.llvm}, capture_output=True, text=True)
            said = r.stderr.strip()
            ok = (r.returncode == 0 and not said) if want is None else (r.returncode != 0 and any(l.startswith("==> it: ") and want in l for l in said.split("\n")))
            red += not ok
            print(("ok   " if ok else "RED  ") + name + ("" if ok else f": exit {r.returncode}, {said[:200]!r}"))
    print(f"{len(cases)} programs, {red} red")
    sys.exit(1 if red else 0)


if __name__ == "__main__":
    main()
