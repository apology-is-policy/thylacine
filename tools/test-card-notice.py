#!/usr/bin/env python3
"""The program that tells the text console that both disks on the card are gone (usr/card-notice), with a pipe that is made up.

The crate's own tests are the program here. --mutants plants faults in copies of the source, and each has to turn a
test red. docs/BOARD-CARD-LOSS.md.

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
SOURCE = USR / "card-notice/src"
# Written as a call, for that refuses a name that stands twice.
FAULTS = dict(
    each_end_is_the_end=("if b == hup =>", "if b & hup != 0 =>"),
    something_to_read_is_the_end=("if b == hup =>", "if b != 0 =>"),
    a_poll_that_fails_is_nothing=("(0, _) => Seen::Nothing,", "(0, _) | (-1, _) => Seen::Nothing,"),
    counts_nothing=("(1, b) if", "(_, b) if"),
    nothing_is_the_end=("Seen::Nothing => {}", "Seen::Nothing => return 0,"),
    broken_is_a_loss=("w.log(\"the pipe that tells", "w.tell(LINE); w.log(\"the pipe that tells"),
    broken_is_silent=("w.log(\"the pipe that tells of the card's end is broken: nobody would be told here\");", ""),
    broken_is_good=("nobody would be told here\");\n                return 1;", "nobody would be told here\");\n                return 0;"),
    waits_on_when_broken=("nobody would be told here\");\n                return 1;", "nobody would be told here\");"),
    tells_it_again=("                if w.tell(LINE) {", "                if w.tell(LINE) && w.tell(LINE) {"),
    a_deaf_console_is_good=("if w.tell(LINE) {", "if w.tell(LINE) || true {"),
    not_on_a_line_of_its_own=("LINE: &str = \"\\r\\n", "LINE: &str = \""),
    other_words=("WORDS: &str = \"Both disks", "WORDS: &str = \"The disks"),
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
    passed, red = tests(SOURCE, logs / "card-notice")
    if passed < 6:
        print(f"FAIL card-notice: {red or f'only {passed} tests ran'}")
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
