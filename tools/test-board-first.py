#!/usr/bin/env python3
"""The first program of a machine that only looks at a board (usr/board-first), with a Warden that is made up.

The crate's own tests are the program here. --mutants plants faults in copies of the source, and each has to turn a
test red. docs/BOARD-STORAGE-DESIGN.md section 11.

Needs rustc. With all faults some seconds.
"""
from __future__ import annotations

import concurrent.futures
import os
import pathlib
import re
import shutil
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import hostc  # noqa: E402

USR = hostc.ROOT / "usr"
SOURCE = USR / "board-first/src"
# Written as a call, for that refuses a name that stands twice.
FAULTS = dict(
    no_end=("Seen::Runs if late =>", "Seen::Runs if false =>"),
    the_look_first=("let late = before >= end;", "let late = true;"),
    late_whatever_it_did=("            match w.look() {", "            match if late { Seen::Runs } else { w.look() } {"),
    one_look_too_many=("let late = before >= end;", "let late = before > end;"),
    a_minute=("90 * SECOND", "60 * SECOND"),
    each_end_is_good=("Seen::Ended(0) =>", "Seen::Ended(_) =>"),
    lost_is_good=("Seen::Lost => w.say(format_args!(\"nobody can say how the Warden ended. The look is NOT complete.\"))", "Seen::Lost => w.say(format_args!(\"the Warden has ended with 0. The look is complete.\"))"),
    waits_for_nobody=("end.filter(|_| w.start())", "end.filter(|_| w.start() || true)"),
    never_says_it_did_not_start=("w.say(format_args!(\"the Warden cannot be started.\"));", ""),
    trusts_no_clock=("if before == 0 { None } else { before.checked_add(LONGEST) }", "before.checked_add(LONGEST)"),
    counts_past_the_end=("before.checked_add(LONGEST)", "Some(before.wrapping_add(LONGEST))"),
    waits_for_a_clock_that_stands=("Seen::Runs if !moves =>", "Seen::Runs if false =>"),
    standing_once_is_moving=("moves = now > before;", "moves = now >= before;"),
    stands_from_the_start=("let mut moves = true;", "let mut moves = false;"),
    forgets_the_time_before=("                    before = now;\n", ""),
    no_last_line=("    w.say(format_args!(\"RAM diagnostic only. No disk was opened. No login or retry.\"));\n", ""),
    twice=("                    w.pause();\n", "                    w.pause();\n                    w.start();\n"),
)


def rustc(*args: str) -> None:
    made = subprocess.run(["rustc", "--edition", "2021", "-Awarnings", "-Cdebug-assertions=on", *args], text=True, capture_output=True)
    if made.returncode:
        sys.exit(f"FAIL: {args[-1]} does not compile\n{made.stderr[:3000]}")


def tests(src: pathlib.Path, exe: pathlib.Path) -> tuple[int, str]:
    """Compiles the crate with its tests and runs them. How many passed, or -1, and what was red."""
    rustc("--test", str(src / "lib.rs"), "-o", str(exe))
    try:
        ran = subprocess.run(["/bin/sh", "-c", 'ulimit -t 10; exec "$0" --test-threads=2', str(exe)], text=True, capture_output=True, timeout=hostc.PATIENCE)
    except subprocess.TimeoutExpired:
        return -1, "it does not end"
    exe.with_suffix(".txt").write_text(ran.stdout + ran.stderr)
    good = re.search(r"test result: ok\. (\d+) passed; 0 failed", ran.stdout)
    if ran.returncode == 0 and good:
        return int(good[1]), ""
    return -1, " ".join(re.findall(r"^test tests::(\w+) \.\.\. FAILED$", ran.stdout, re.M)) or f"rc {ran.returncode}"


def main() -> int:
    logs, mutants = hostc.arguments(__doc__, "rustc")
    text = (SOURCE / "lib.rs").read_text()
    if lost := [n for n, f in FAULTS.items() if any(text.count(old) != 1 for old in f[::2])]:
        print(f"FAIL: these faults do not find their text once: {lost}")
        return 1
    passed, red = tests(SOURCE, logs / "board-first")
    if passed < 7:
        print(f"FAIL board-first: {red or f'only {passed} tests ran'}")
        return 1

    def plant(name: str) -> str:
        shutil.copytree(SOURCE, logs / name)
        planted = text
        for old, new in zip(FAULTS[name][::2], FAULTS[name][1::2]):
            planted = planted.replace(old, new)
        (logs / name / "lib.rs").write_text(planted)
        return tests(logs / name, logs / f"{name}.exe")[1]

    unseen = []
    if mutants:
        with concurrent.futures.ThreadPoolExecutor(min(4, os.cpu_count() or 1)) as pool:
            for name, seen in zip(FAULTS, pool.map(plant, FAULTS)):
                print(f"{'seen' if seen else 'NOT SEEN'} {name}: {seen}", flush=True)
                if not seen:
                    unseen.append(name)
    if unseen:
        print(f"FAIL: {len(unseen)} of {len(FAULTS)} faults are not seen: {unseen}")
        return 1
    print(f"PASS: {passed} tests" + (f", {len(FAULTS)} faults seen" if mutants else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
