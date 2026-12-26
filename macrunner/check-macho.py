#!/usr/bin/env python3
"""check-macho.py --macos <version> [--forbid <text>]... [--without <library>]... <bundle or file>...

What a Mac app's native code has to be before it is given to anyone, read from the files themselves:
  - every Mach-O file is for arm64 alone, and for macOS <version> or older;
  - what it loads is the system's (/usr/lib, /System/Library) or @rpath, and an @rpath library is there,
    by the paths the program itself carries, also one that is opened by that name while it runs; a library
    that no program there loads or opens has no business in it. One given --without is named by a program
    that never opens it in this bundle: then it is not there;
  - none of the --forbid texts is in it (the build directory, the builder's home);
  - its signature is whole; the program that runs machines has the hypervisor's entitlement, and that is
    the only one, on nothing else.
Prints each thing that is wrong and exits 1, or one line and exits 0. A path with no Mach-O file in it is
wrong too: there was nothing to check.
"""
import argparse
import os
import plistlib
import re
import subprocess
import sys

MACHO = {b"\xcf\xfa\xed\xfe", b"\xca\xfe\xba\xbe", b"\xca\xfe\xba\xbf"}
HYPERVISOR = "com.apple.security.hypervisor"
# An @rpath name among a file's strings: what the code gives to dlopen.
OPENED = re.compile(rb"(?<=\0)@rpath/([\x21-\x7e]+)(?=\0)")
# The programs that run machines: the hidden helper, and the same QEMU as a plain program.
QEMUS = {"thylacine-vmm", "qemu-system-aarch64"}


def run(*args):
    return subprocess.run(args, capture_output=True, text=True, errors="replace")


def machos(path):
    if os.path.isfile(path):
        files = [path]
    else:
        files = [os.path.join(d, f) for d, _, fs in os.walk(path) for f in fs]
    for f in sorted(files):
        if os.path.islink(f):
            continue
        with open(f, "rb") as h:
            if h.read(4) in MACHO:
                yield f


def version(text):
    return tuple(int(n) for n in (text.split(".") + ["0", "0"])[:3])


def commands(f):
    """The load commands that matter: the file's kind, its macOS, what it loads, its rpaths."""
    kind = run("otool", "-hv", f).stdout.split("\n")[-2].split()
    macos, loads, rpaths, cmd = None, [], [], ""
    for line in run("otool", "-l", f).stdout.split("\n"):
        w = line.split()
        if not w:
            continue
        if w[0] == "cmd":
            cmd = w[1]
        elif cmd == "LC_BUILD_VERSION" and w[0] == "minos":
            macos = w[1]
        # Weak, upward, lazy and re-exported ones too; LC_ID_DYLIB is the library's own name.
        elif cmd.endswith("_DYLIB") and cmd != "LC_ID_DYLIB" and w[0] == "name":
            loads.append(w[1])
        elif cmd == "LC_RPATH" and w[0] == "path":
            rpaths.append(w[1])
    return kind, macos, loads, rpaths


def check(f, limit, forbid, needs, programs):
    wrong = []
    archs = run("lipo", "-archs", f).stdout.split()
    if archs != ["arm64"]:
        wrong.append(f"is for {' '.join(archs) or 'nothing lipo knows'}, not for arm64 alone")
    kind, macos, loads, rpaths = commands(f)
    program = "EXECUTE" in kind
    if program:
        programs.append((f, rpaths))
    if macos is None:
        wrong.append("does not say which macOS it is for")
    elif version(macos) > version(limit):
        wrong.append(f"needs macOS {macos}, and {limit} is the oldest we promise")
    for lib in loads:
        if lib.startswith("@rpath/"):
            continue
        if not lib.startswith(("/usr/lib/", "/System/Library/")):
            wrong.append(f"loads {lib}, which is not the system's nor beside it")
    for r in rpaths:
        if not r.startswith("@executable_path/"):
            wrong.append(f"looks for libraries in {r}")
    with open(f, "rb") as h:
        data = h.read()
    named = {x[len("@rpath/"):] for x in loads if x.startswith("@rpath/")}
    named |= {m.decode() for m in OPENED.findall(data)}
    needs[os.path.realpath(f)] = sorted(named - {os.path.basename(f)})  # its own name is no need
    for text in forbid:
        n = data.count(text.encode())
        if n:
            at = data.find(text.encode())
            seen = re.match(rb"[\x20-\x7e]*", data[at:at + 160]).group().decode()
            wrong.append(f"has {text} in it, {n} times, first as: {seen}")
    signed = run("codesign", "--verify", "--strict", f)
    if signed.returncode:
        wrong.append(f"its signature is not whole: {signed.stderr.strip()}")
    raw = subprocess.run(["codesign", "-d", "--entitlements", "-", "--xml", f], capture_output=True).stdout
    entitled = set(plistlib.loads(raw)) if raw.strip() else set()
    runs_machines = program and os.path.basename(f) in QEMUS
    for e in sorted(entitled - ({HYPERVISOR} if runs_machines else set())):
        wrong.append(f"carries the entitlement {e}")
    if runs_machines and HYPERVISOR not in entitled:
        wrong.append("runs machines and has not the hypervisor's entitlement")
    return wrong


def reached(program, rpaths, needs):
    """The libraries a program loads or opens, and those they do; and what of them it does not find."""
    dirs = [r.replace("@executable_path", os.path.dirname(program)) for r in rpaths]
    files, missing, todo = set(), [], [(os.path.realpath(program), lib) for lib in needs[os.path.realpath(program)]]
    while todo:
        by, lib = todo.pop()
        at = next((os.path.realpath(f"{d}/{lib}") for d in dirs if os.path.isfile(f"{d}/{lib}")), None)
        if at is None:
            missing.append((lib, by))
        elif at not in files:
            files.add(at)
            todo += [(at, x) for x in needs.get(at, [])]
    return files, missing


def main():
    p = argparse.ArgumentParser(usage=__doc__)
    p.add_argument("--macos", required=True)
    p.add_argument("--forbid", action="append", default=[])
    p.add_argument("--without", action="append", default=[])
    p.add_argument("paths", nargs="+")
    a = p.parse_args()
    bad = files = 0
    for path in a.paths:
        here, needs, programs = list(machos(path)), {}, []
        if not here:
            print(f"{path}: no Mach-O file is here")
            bad += 1
        for f in here:
            files += 1
            for w in check(f, a.macos, a.forbid, needs, programs):
                print(f"{f}: {w}")
                bad += 1
        used, left_out = {os.path.realpath(f) for f, _ in programs}, set()
        for f, rpaths in programs:
            files_of, missing = reached(f, rpaths, needs)
            used |= files_of
            left_out |= {lib for lib, _ in missing} & set(a.without)
            for lib, by in missing:
                if lib in left_out:
                    continue
                print(f"{f}: does not find {lib}, which {os.path.basename(by)} names")
                bad += 1
        for lib in sorted(set(a.without) - left_out):
            print(f"{path}: is said to be without {lib}, and has it, or no program names it")
            bad += 1
        # A library looked at by itself is nobody's here.
        for f in here if programs else []:
            if os.path.realpath(f) not in used:
                print(f"{f}: no program here loads or opens it")
                bad += 1
    if bad:
        print(f"check-macho: {bad} wrong in {files} files")
        return 1
    print(f"check-macho: {files} files, for arm64 and macOS {a.macos}, whole and self-contained")
    return 0


if __name__ == "__main__":
    sys.exit(main())
