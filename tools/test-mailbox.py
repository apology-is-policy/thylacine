#!/usr/bin/env python3
"""The property channel of a Raspberry Pi's firmware (usr/lib/vcmail), against a firmware that is made up.

The crate's own tests are the program here. --mutants plants faults in copies of the source, and each has to turn
a test red. docs/BOARD-STORAGE-DESIGN.md section 7.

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

SOURCE = hostc.ROOT / "usr/lib/vcmail/src"
LATE = "            if late {\n                return Err(Error::Silent);\n            }\n"
FULL = "while self.nothing(TO_STATUS, FULL)? {"
# Written as a call, for that refuses a name that stands twice.
FAULTS = dict(
    a_page_between_two=("page & 0xf != 0", "page & 7 != 0"),
    any_page=("if page & 0xf != 0 { Err(Error::Argument) } else { Ok(", "{ Ok("),
    asked_after_silence=("        if self.lost {\n            return Err(Error::Lost);\n        }\n", ""),
    lost_only_when_silent=("        if text[1] != DONE {\n", "        self.lost = false;\n        if text[1] != DONE {\n"),
    never_lost=("        self.lost = true; // until it is answered\n", ""),
    lost_for_ever=("        self.lost = false;\n        Ok(())", "        Ok(())"),
    a_short_question=("text.len() < 3 || ", ""),
    longer_than_the_page=("text.len() > self.words || ", ""),
    another_length=("text[0] as usize != 4 * text.len() || ", ""),
    an_answer_is_asked=("text[1] != 0 || ", ""),
    a_question_without_an_end=(" || text[text.len() - 1] != 0", ""),
    old_mail_is_an_answer=("            self.m.get(FROM);\n            left_over += 1;", "            break;"),
    one_old_mail=("while !self.nothing(FROM_STATUS, EMPTY)? {", "if !self.nothing(FROM_STATUS, EMPTY)? {"),
    old_mail_without_end=("            if left_over == LEFT_OVER {\n                return Err(Error::Flood);\n            }\n", ""),
    into_a_full_mailbox=(FULL, "while false {"),
    full_for_ever=("            if self.m.now() >= end {\n                return Err(Error::NoRoom);\n            }\n", ""),
    room_at_once=("const ROOM: u64 = 100 * MS;", "const ROOM: u64 = 10 * MS;"),
    room_too_late=("const ROOM: u64 = 100 * MS;", "const ROOM: u64 = 200 * MS;"),
    a_word_is_missing=("text.iter().enumerate()", "text.iter().enumerate().skip(1)"),
    asked_before_it_is_there=("        self.m.handed_over();\n", ""),
    another_channel=("const PROPERTY: u32 = 8;", "const PROPERTY: u32 = 1;"),
    any_mail_is_the_answer=("if self.m.get(FROM) == self.page | PROPERTY {", "if self.m.get(FROM) != 0 {"),
    any_page_is_the_answer=("if self.m.get(FROM) == self.page | PROPERTY {", "if self.m.get(FROM) & 0xf == PROPERTY {"),
    any_channel_is_the_answer=("if self.m.get(FROM) == self.page | PROPERTY {", "if self.m.get(FROM) & !0xf == self.page {"),
    it_waits_for_ever=(LATE, ""),
    no_last_look=("            if !self.nothing(FROM_STATUS, EMPTY)? {\n                if self.m.get(FROM)", "            if !late && !self.nothing(FROM_STATUS, EMPTY)? {\n                if self.m.get(FROM)"),
    too_little_time=("const ANSWER: u64 = 3_000 * MS;", "const ANSWER: u64 = 2_500 * MS;"),
    too_much_time=("const ANSWER: u64 = 3_000 * MS;", "const ANSWER: u64 = 3_500 * MS;"),
    an_old_page=("        self.m.taken_back();\n", ""),
    any_code=("if text[1] != DONE {", "if text[1] & DONE == 0 {"),
    no_code=("        if text[1] != DONE {\n            return Err(Error::Refused(text[1]));\n        }\n", ""),
    any_length=("        if text[0] != length {\n            return Err(Error::Length(text[0]));\n        }\n", ""),
    a_bad_page_is_not_handed_on=("*word = self.m.load(at);", "*word = if self.m.load(1) == DONE { self.m.load(at) } else { *word };"),
    the_last_word_is_old=("text.iter_mut().enumerate() {", "text.iter_mut().enumerate().take(11) {"),
    nobody_knows_how_long=("                    self.took = now - asked;\n", ""),
    the_time_since_the_start=("self.took = now - asked;", "self.took = now;"),
    the_longest_so_far=("self.took = now - asked;", "self.took = self.took.max(now - asked);"),
    a_dead_bus=("if status & FULL != 0 && status & EMPTY != 0 { Err(Error::NoMailbox) } else { Ok(status & bit != 0) }", "Ok(status & bit != 0)"),
)


def tests(src: pathlib.Path, exe: pathlib.Path) -> tuple[int, str]:
    """Compiles the crate with its tests and runs them. How many passed, or -1, and what was red."""
    made = subprocess.run(["rustc", "--edition", "2021", "-Awarnings", "-Cdebug-assertions=on", "--test", str(src / "lib.rs"), "-o", str(exe)], text=True, capture_output=True)
    if made.returncode:
        sys.exit(f"FAIL: {src} does not compile\n{made.stderr[:3000]}")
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
    if lost := [n for n, (old, _) in FAULTS.items() if text.count(old) != 1]:
        print(f"FAIL: these faults do not find their text once: {lost}")
        return 1
    passed, red = tests(SOURCE, logs / "vcmail")
    if passed < 8:
        print(f"FAIL vcmail: {red or f'only {passed} tests ran'}")
        return 1

    def plant(name: str) -> str:
        shutil.copytree(SOURCE, logs / name)
        (logs / name / "lib.rs").write_text(text.replace(*FAULTS[name]))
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
