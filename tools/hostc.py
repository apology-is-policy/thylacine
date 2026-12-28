"""What some of the tools/test-*.py share: one file of the kernel built into a host
program, and faults planted in a copy of that file."""
from __future__ import annotations

import argparse
import concurrent.futures
import os
import pathlib
import platform
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
SANE = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]


def arguments(doc: str, *tools: str) -> tuple[pathlib.Path, bool]:
    ap = argparse.ArgumentParser(description=doc.splitlines()[0])
    ap.add_argument("--logs", required=True, type=pathlib.Path, help="a new directory")
    ap.add_argument("--mutants", action="store_true", help="also plant faults; each must be seen")
    args = ap.parse_args()
    logs = args.logs.absolute()
    logs.mkdir(parents=True, exist_ok=False)
    for tool in tools if args.mutants else ():
        if not shutil.which(tool):
            sys.exit(f"FAIL: --mutants needs {tool} on PATH")
    return logs, args.mutants


def compiler() -> str:
    ours = pathlib.Path(os.environ.get("LLVM_PREFIX", "/opt/homebrew/opt/llvm")) / "bin/clang"
    return os.environ.get("CC") or (str(ours) if ours.exists() else "clang")


def compiled(src: pathlib.Path, out: pathlib.Path, *more: str, home: pathlib.Path | None = None,
             env: pathlib.Path | None = None) -> pathlib.Path:
    """`src` as an object, or linked when `more` has the objects and no -c. Its own headers
    are looked for in `home`, for a copy that lies elsewhere; a header of the kernel that a
    host program cannot use has a stand-in in `env`, or in its first.h, read before all else."""
    first = env / "first.h" if env and (env / "first.h").is_file() else None
    cmd = [compiler(), "-std=gnu11", "-g", "-O1", "-Wall", "-Wextra", "-Werror", "-DKERNEL_TESTS",
           *(["-I", str(env)] if env else []), *(["-include", str(first)] if first else []), "-I", str(ROOT / "kernel/include"), "-iquote", str(home or src.parent),
           "-ffunction-sections", "-fdata-sections", *more, str(src), "-o", str(out)]
    run = subprocess.run(cmd, text=True, capture_output=True)
    if run.returncode != 0:
        sys.exit(f"FAIL: {src} does not compile\n{run.stderr[:3000]}")
    return out


def build(program: pathlib.Path, src: pathlib.Path, out: pathlib.Path, *more: str,
          home: pathlib.Path | None = None, env: pathlib.Path | None = None) -> pathlib.Path:
    """The program, a source of tools/host-tests or its object, with `src` of the kernel."""
    gc = "-Wl,-dead_strip" if platform.system() == "Darwin" else "-Wl,--gc-sections"
    return compiled(src, out, gc, *more, str(program), home=home, env=env)


# Seconds on the clock for one program. Beside a build a program may stand still for ten of them before its
# first instruction, so what loops is found by the CPU's seconds, and this is for one that sleeps.
PATIENCE = 600


def answers(exe: pathlib.Path, args: list[str], commands: list[str], log: pathlib.Path) -> list[int]:
    """The status of each command, one line each on the program's input."""
    run = subprocess.run([str(exe), *args], input="".join(f"{c}\n" for c in commands),
                         text=True, capture_output=True, timeout=PATIENCE)     # it ends a case that loops itself
    log.write_text(run.stderr)
    status = [int(x) for x in run.stdout.split()]
    if run.returncode == 3 and status:      # one did not end, and those behind it were not asked
        status += status[-1:] * (len(commands) - len(status))
    if len(status) != len(commands):
        sys.exit(f"FAIL: {exe} answers {len(status)} of {len(commands)} commands, rc {run.returncode}")
    return status


def verdicts(exe: pathlib.Path, work: pathlib.Path, say, seconds: int = 12) -> int:
    """Runs a program that says a line for each case, "FAIL ..." for a red one, and its status. It has so many
    seconds of a CPU."""
    work.mkdir()
    try:
        run = subprocess.run(["/bin/sh", "-c", f'ulimit -t {seconds}; exec "$0"', str(exe)], text=True, capture_output=True, timeout=PATIENCE)
        text, rc = run.stdout, run.returncode
        (work / "stderr").write_text(run.stderr)
    except subprocess.TimeoutExpired as late:
        text, rc = (late.stdout or b"").decode() + "FAIL it does not end\n", 1
    lines = text.splitlines()
    for line in lines:
        say(line)
    if rc and not any(line.startswith("FAIL") for line in lines):
        say(f"FAIL the program ends with {rc}")
    return rc


# A division by zero ends the program here as it does on x86. Arm's gives an answer, and a fault that
# leads to one would be seen on some machines and not on others.
BY_ZERO = ("-fsanitize=integer-divide-by-zero", "-fsanitize-trap=integer-divide-by-zero")


def unseen(program: pathlib.Path, src: pathlib.Path, faults: dict[str, tuple[str, ...]],
           logs: pathlib.Path, check, others: list[pathlib.Path] = [],
           env: pathlib.Path | None = None) -> int:
    """Plants each fault: a text that `src` has once and what takes its place, and so on.
    check(exe, work, say) must then find something red. How many it did not see. `others`
    are the kernel's files beside `src`, compiled once."""
    text = src.read_text()
    if lost := [name for name, pairs in faults.items() if any(text.count(old) != 1 for old in pairs[::2])]:
        print(f"FAIL: these faults do not find their text once: {lost}")
        return len(lost)
    once = compiled(program, logs / "program.o", "-c", home=src.parent, env=env)
    objects = [str(compiled(x, logs / f"{x.stem}.o", "-c", env=env)) for x in others]

    def plant(name: str) -> list[str]:
        copy, planted = logs / f"{name}.c", text
        for old, new in zip(faults[name][::2], faults[name][1::2]):
            planted = planted.replace(old, new)
        copy.write_text(planted)
        lines: list[str] = []
        check(build(once, copy, logs / f"{name}.exe", "-Wno-unused", "-Wno-unused-parameter", *BY_ZERO, *objects,
                    home=src.parent, env=env),
              logs / name, lines.append)
        (logs / name / "lines").write_text("\n".join(lines) + "\n")
        return [line for line in lines if line.startswith("FAIL")]

    missed = 0
    with concurrent.futures.ThreadPoolExecutor(3) as pool:
        for name, reds in zip(faults, pool.map(plant, faults)):
            print(f"{'seen' if reds else 'NOT SEEN'} fault {name}: {len(reds)} red, {reds[0][:110] if reds else ''}")
            missed += not reds
    return missed
