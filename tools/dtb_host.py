"""What tools/test-dtb-seeds.py and tools/test-board-tree.py share: lib/dtb.c built into
a host program, dtc asked about our blobs, and faults planted in a copy of the file."""
from __future__ import annotations

import argparse
import concurrent.futures
import os
import pathlib
import platform
import shutil
import struct
import subprocess
import sys

import fdt

ROOT = pathlib.Path(__file__).resolve().parent.parent
SRC = ROOT / "lib/dtb.c"
SANE = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]


def arguments(doc: str) -> tuple[pathlib.Path, bool]:
    ap = argparse.ArgumentParser(description=doc.splitlines()[0])
    ap.add_argument("--logs", required=True, type=pathlib.Path, help="a new directory")
    ap.add_argument("--mutants", action="store_true", help="also plant faults; each must be seen")
    args = ap.parse_args()
    logs = args.logs.absolute()
    logs.mkdir(parents=True, exist_ok=False)
    if args.mutants and not shutil.which("dtc"):
        sys.exit("FAIL: --mutants needs dtc (the device tree compiler) on PATH")
    return logs, args.mutants


def compiler() -> str:
    ours = pathlib.Path(os.environ.get("LLVM_PREFIX", "/opt/homebrew/opt/llvm")) / "bin/clang"
    return os.environ.get("CC") or (str(ours) if ours.exists() else "clang")


def compiled(src: pathlib.Path, out: pathlib.Path, *more: str) -> pathlib.Path:
    """`src` as an object, or linked when `more` has the objects and no -c."""
    cmd = [compiler(), "-std=gnu11", "-g", "-O1", "-Wall", "-Wextra", "-Werror", "-DKERNEL_TESTS",
           "-I", str(ROOT / "kernel/include"), "-iquote", str(SRC.parent),
           "-ffunction-sections", "-fdata-sections", *more, str(src), "-o", str(out)]
    run = subprocess.run(cmd, text=True, capture_output=True)
    if run.returncode != 0:
        sys.exit(f"FAIL: {src} does not compile\n{run.stderr[:3000]}")
    return out


def build(program: pathlib.Path, src: pathlib.Path, out: pathlib.Path, *more: str) -> pathlib.Path:
    """The program, a source of tools/host-tests or its object, with `src` for lib/dtb.c."""
    gc = "-Wl,-dead_strip" if platform.system() == "Darwin" else "-Wl,--gc-sections"
    return compiled(src, out, gc, *more, str(program))


def answers(exe: pathlib.Path, args: list[str], commands: list[str], log: pathlib.Path) -> list[int]:
    """The status of each command, one line each on the program's input."""
    run = subprocess.run([str(exe), *args], input="".join(f"{c}\n" for c in commands),
                         text=True, capture_output=True, timeout=60)
    log.write_text(run.stderr)
    status = [int(x) for x in run.stdout.split()]
    if len(status) != len(commands):
        sys.exit(f"FAIL: {exe} answers {len(status)} of {len(commands)} commands, rc {run.returncode}")
    return status


def same_tree(one: bytes, other: bytes) -> bool:
    """tools/fdt.py reads both, `other` being sound, and finds one tree."""
    try:
        return fdt.decode(one) == fdt.decode(other)
    except (ValueError, IndexError, struct.error):
        return False


def dtc_agrees(blobs: list[pathlib.Path]) -> bool:
    """dtc reads each blob, and what it writes is for tools/fdt.py the same tree."""
    odd = []
    for blob in blobs:
        run = subprocess.run(["dtc", "-q", "-f", "-I", "dtb", "-O", "dtb", str(blob)], capture_output=True)
        if run.returncode != 0 or not same_tree(run.stdout, blob.read_bytes()):
            odd.append(blob.name)
    if odd:
        print(f"FAIL: dtc and tools/fdt.py read these differently: {odd}")
    return not odd


def unseen(program: pathlib.Path, faults: dict[str, tuple[str, ...]], logs: pathlib.Path, check) -> int:
    """Plants each fault: a text that lib/dtb.c has once and what takes its place, and so
    on. check(exe, work, say) must then find something red. How many it did not see."""
    text = SRC.read_text()
    if lost := [name for name, pairs in faults.items() if any(text.count(old) != 1 for old in pairs[::2])]:
        print(f"FAIL: these faults do not find their text once: {lost}")
        return len(lost)
    once = compiled(program, logs / "program.o", "-c")

    def plant(name: str) -> list[str]:
        src, planted = logs / f"{name}.c", text
        for old, new in zip(faults[name][::2], faults[name][1::2]):
            planted = planted.replace(old, new)
        src.write_text(planted)
        lines: list[str] = []
        check(build(once, src, logs / f"{name}.exe", "-Wno-unused", "-Wno-unused-parameter"), logs / name, lines.append)
        (logs / name / "lines").write_text("\n".join(lines) + "\n")
        return [line for line in lines if line.startswith("FAIL")]

    missed = 0
    with concurrent.futures.ThreadPoolExecutor(3) as pool:
        for name, reds in zip(faults, pool.map(plant, faults)):
            print(f"{'seen' if reds else 'NOT SEEN'} fault {name}: {len(reds)} red, {reds[0][:110] if reds else ''}")
            missed += not reds
    return missed
