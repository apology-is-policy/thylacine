#!/usr/bin/env python3
"""The shutdown: how it is carried through (usr/fshalt, `carry`), and the pure half of the program that does it
(usr/power-key), against a machine that is made up.

The crates' own tests are the program here. --mutants plants faults in copies of the sources, and each has to turn a
test of its crate red. docs/POWER-DESIGN.md sections 5, 7 and 8.

Needs rustc. With all faults about a minute.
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
CARRY, KEY = USR / "fshalt/src/carry.rs", USR / "power-key/src/lib.rs"
RUSTC = [os.environ.get("RUSTC", "rustc"), "--edition=2021", "-Awarnings"]
# Written as a call, for that refuses a name that stands twice.
FAULTS = dict(
    no_time_for_the_cards_last_line=(CARRY, "    m.pause();\n    Ok(Kept::Everything)\n", "    Ok(Kept::Everything)\n"),
    no_look_when_up=(CARRY, "            up = true;\n            before.look(m);\n", "            up = true;\n"),
    no_look_after_the_start=(CARRY, "                m.until_up()?;\n                before.look(m);\n", "                m.until_up()?;\n"),
    no_look_at_a_try=(CARRY, "    before.look(m);\n    let mut closing", "    let mut closing"),
    no_look_at_first=(CARRY, "    before.look(m);\n    let (mut again", "    let (mut again"),
    never_unknown=(CARRY, "if up { Served::Unknown } else { Served::Never }", "Served::Never"),
    always_unknown=(CARRY, "if up { Served::Unknown } else { Served::Never }", "Served::Unknown"),
    unreadable_is_early=(CARRY, "!matches!(m.state(), Ok(State::Starting))", "matches!(m.state(), Ok(State::Open | State::Closing(..)))"),
    unknown_is_never=(CARRY, "Err(_) if none && before.served == Served::Never", "Err(_) if none && before.served != Served::Seen"),
    unknown_is_seen=(CARRY, "before.served == Served::Unknown {", "false {"),
    unseen_is_unsaved=(CARRY, "Unsaved::Ended | Unsaved::Unseen", "Unsaved::Ended"),
    waits_for_a_press=(CARRY, "if again { Event::Asked } else { m.wait(!begun, !up)? }", "m.wait(!begun, !up)?"),
    a_warning_that_was_none=(CARRY, "before.told = matches!(stays, Stays::Lost(_));", "before.told = stays.told();"),
    never_told=(CARRY, "before.told = matches!(stays, Stays::Lost(_));", "before.told = false;"),
    no_rest=(CARRY, "    while m.now().saturating_sub(start) < rest {\n", "    while false {\n"),
    same_rest=(CARRY, "                rest = (rest * 2).min(NEXT_TRY_LONGEST);\n            }\n", "            }\n"),
    no_longest=(CARRY, "                rest = (rest * 2).min(NEXT_TRY_LONGEST);\n            }\n", "                rest = rest * 2;\n            }\n"),
    as_asked=(CARRY, 'if m.button() { ", as asked" } else { "" }', '", as asked"'),
    a_press_is_asked_for_beside_the_answer=(CARRY, "        if m.button() {\n            invite(m, without(end))", "        if true {\n            invite(m, without(end))"),
    a_press_is_asked_for=(CARRY, "        if m.button() {\n            before.told", "        if true {\n            before.told"),
    no_press_is_asked_for=(CARRY, "        if m.button() {\n            before.told", "        if false {\n            before.told"),
    no_press_is_asked_for_beside_the_answer=(CARRY, "        if m.button() {\n            invite(m, without(end))", "        if false {\n            invite(m, without(end))"),
    never_is_no_loss=(CARRY, "Unsaved::Never => !m.button(),", "Unsaved::Never => false,"),
    never_is_a_loss_with_a_button=(CARRY, "Unsaved::Never => !m.button(),", "Unsaved::Never => true,"),
    the_last_wait_is_long=(CARRY, "wait_for_the_next(m, stays, NEXT_TRY);", "wait_for_the_next(m, stays, rest);"),
    a_deaf_wait=(CARRY, "            if m.no_server() {\n                return;\n            }\n", ""),
    every_wait_looks=(CARRY, "if matches!(stays, Stays::Unsaved(_)) && m.now()", "if m.now()"),
    told_by_open=(CARRY, "before.told = matches!(stays, Stays::Lost(_));", "before.told = matches!(stays, Stays::Lost(_) | Stays::Open);"),
    told_by_begun=(CARRY, "before.told = matches!(stays, Stays::Lost(_));", "before.told = matches!(stays, Stays::Lost(_) | Stays::Begun);"),
    told_by_unsaved=(CARRY, "before.told = matches!(stays, Stays::Lost(_));", "before.told = matches!(stays, Stays::Lost(_) | Stays::Unsaved(_));"),
    a_silent_wait=(CARRY, '        say!(m, "whoever cuts the power before it answers loses what is not saved");\n', ""),
    said_at_one_pace=(CARRY, "            return heard;\n        }\n        rest = (rest * 2).min(NEXT_TRY_LONGEST);\n", "            return heard;\n        }\n"),
    said_ever_less=(CARRY, "            return heard;\n        }\n        rest = (rest * 2).min(NEXT_TRY_LONGEST);\n", "            return heard;\n        }\n        rest = rest * 2;\n"),
    gives_up_on_the_answer=(CARRY, "            heard = wait_with_nobody(m);\n", "            return Err((Unsaved::Late, true));\n"),
    the_other_end=(CARRY, 'if end == End::Off { "switches off" }', 'if end != End::Off { "switches off" }'),
    # The driver's library.
    any_name_keeps_it=(KEY, "if res.compatible != SHUTDOWN_KEEPER {", "if false {"),
    nothing_keeps_it=(KEY, "if res.compatible != SHUTDOWN_KEEPER {", "if true {"),
    a_name_that_begins_alike=(KEY, "if res.compatible != SHUTDOWN_KEEPER {", "if !res.compatible.starts_with(SHUTDOWN_KEEPER) {"),
    keeps_with_registers=(KEY, "res.mmio.is_empty() && ", ""),
    keeps_with_an_interrupt=(KEY, "res.irq.is_empty() && ", ""),
    keeps_with_dma=(KEY, "res.dma_max == 0 && ", ""),
    keeps_with_a_pci_function=(KEY, "res.pci.is_none() && ", ""),
    keeps_with_a_second_one=(KEY, " && res.pci_extra.is_empty()", ""),
    keeps_with_a_name=(KEY, "if nothing && res.serves == SERVES_NONE {", "if nothing {"),
    any_key=(KEY, "cell(code)? != KEY_POWER || ", ""),
    an_edge_is_lost=(KEY, "        regs.write(IE, 0);\n", "        regs.write(IE, 0);\n        regs.write(IC, bit);\n"),
    every_edge_is_cleared=(KEY, "self.regs.write(IC, self.bit);", "self.regs.write(IC, 0xff);"),
)


def tests(src: pathlib.Path, exe: pathlib.Path, libs: pathlib.Path) -> tuple[int, str]:
    """Compiles a crate with its tests and runs them. How many passed, or -1, and what was red."""
    made = subprocess.run([*RUSTC, "--test", "-L", str(libs), "--extern", f"libdriver={libs}/liblibdriver.rlib", str(src / "lib.rs"), "-o", str(exe)],
                          text=True, capture_output=True)
    if made.returncode:
        sys.exit(f"FAIL: {src} does not compile\n{made.stderr[:3000]}")
    try:
        ran = subprocess.run(["/bin/sh", "-c", 'ulimit -t 20; exec "$0" --test-threads=2', str(exe)], text=True, capture_output=True, timeout=hostc.PATIENCE)
    except subprocess.TimeoutExpired:
        return -1, "it does not end"
    good = re.search(r"test result: ok\. (\d+) passed; 0 failed", ran.stdout)
    if ran.returncode == 0 and good:
        return int(good[1]), ""
    return -1, " ".join(re.findall(r"^test (?:\w+::)*(\w+) \.\.\. FAILED$", ran.stdout, re.M)) or f"rc {ran.returncode}"


def main() -> int:
    logs, mutants = hostc.arguments(__doc__, "rustc")
    text = {file: file.read_text() for file in (CARRY, KEY)}
    if lost := [n for n, (file, old, new) in FAULTS.items() if text[file].count(old) != 1 or old == new]:
        print(f"FAIL: these faults do not find their text once: {lost}")
        return 1
    run = subprocess.run([*RUSTC, "--crate-type", "rlib", "--crate-name", "libdriver", str(USR / "lib/libdriver/src/lib.rs"), "-o", str(logs / "liblibdriver.rlib")],
                         text=True, capture_output=True)
    if run.returncode:
        sys.exit(f"FAIL: libdriver does not compile\n{run.stderr[:3000]}")
    passed = 0
    for file, least in ((CARRY, 43), (KEY, 9)):
        ran, red = tests(file.parent, logs / file.parent.parent.name, logs)
        if ran < least:
            print(f"FAIL {file.parent.parent.name}: {red or f'only {ran} tests ran'}")
            return 1
        passed += ran

    def plant(name: str) -> str:
        file, old, new = FAULTS[name]
        # One of carry's tests reads the Mac app's list of its lines.
        home = logs / name / file.parent.relative_to(hostc.ROOT)
        shutil.copytree(file.parent, home)
        (logs / name / "macrunner").symlink_to(hostc.ROOT / "macrunner")
        (home / file.name).write_text(text[file].replace(old, new))
        return tests(home, logs / f"{name}.exe", logs)[1]

    unseen = []
    if mutants:
        with concurrent.futures.ThreadPoolExecutor(min(3, os.cpu_count() or 1)) as pool:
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
