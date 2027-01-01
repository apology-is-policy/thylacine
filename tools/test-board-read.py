#!/usr/bin/env python3
"""The first program of a machine that only reads its card (usr/board-read), over made up cards and one of tools/board-read-card.py.
The one that writes as well has tools/test-board-write.py.

The crate's own tests are the program here. --mutants plants faults in copies of the source, and each has to turn a
test red. docs/BOARD-STORAGE-DESIGN.md section 11.

Needs rustc. With all faults under a minute.
"""
from __future__ import annotations

import concurrent.futures
import importlib.util
import os
import pathlib
import re
import shutil
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import hostc  # noqa: E402

SOURCE = hostc.ROOT / "usr/board-read/src"
MAKER = hostc.ROOT / "tools/board-read-card.py"
TESTS = 20
# Written as a call, for that refuses a name that stands twice.
FAULTS = dict(
    nobody_looks_who_outlives_it=("    alone(seen, w);\n", ""),
    looked_for_behind_the_close=("    if read.is_none() || !kept {\n", "    if false {\n"),
    looked_for_with_a_warden_there=("    if read.is_none() || !kept {\n", "    if true {\n"),
    a_read_that_failed_does_not_wait=("    if read.is_none() || !kept {\n", "    if !kept {\n"),
    a_warden_that_runs_is_an_answer=(".filter(|left| !matches!(left, Left::Watched))", ""),
    gone_before_the_close_and_it_counts=("    if !kept {\n        void!", "    if false {\n        void!"),
    found_and_asked_again=("        Some(left) => (left, \" That", "        Some(_) => (left(w), \" That"),
    behind_the_close_and_said_to_be_before=("        None => (left(w), \"\"),", "        None => (left(w), \" That was seen before the session was closed.\"),"),
    they_outlive_it_and_nobody_says_so=("    Left::Somebody\n}\n", "    Left::Nobody\n}\n"),
    the_owner_may_stay=("Some(Others { server: false, owner: false }) => return Left::Nobody,", "Some(Others { server: false, .. }) => return Left::Nobody,"),
    the_server_may_stay=("Some(Others { server: false, owner: false }) => return Left::Nobody,", "Some(Others { owner: false, .. }) => return Left::Nobody,"),
    a_look_that_never_saw_one=("(Left::Nobody, Some(Others { server: true, owner: true }))", "(Left::Nobody, Some(Others { server: false, .. } | Others { owner: true, .. }))"),
    an_owner_that_was_never_seen=("(Left::Nobody, Some(Others { server: true, owner: true }))", "(Left::Nobody, Some(Others { server: true, .. }))"),
    no_card_and_all_is_well=("(Left::Nobody, None) =>", "(Left::Nobody, None) if false =>", "(Left::Nobody, Some(Others { server: true, owner: true })) =>", "(Left::Nobody, None | Some(Others { server: true, owner: true })) =>"),
    nobody_looked_while_it_served=("        seen.served = Some(w.others().unwrap_or(Others { server: false, owner: false }));\n", ""),
    a_look_that_failed_while_it_served=("Some(w.others().unwrap_or(Others { server: false, owner: false }))", "w.others()"),
    asked_while_the_warden_runs=("    while matches!(w.look(), Seen::Runs) {\n", "    while false {\n"),
    nobody_knows_and_all_is_well=("            None => return Left::Unknown,", "            None => return Left::Nobody,"),
    waited_for_too_long=("pub const OUTLIVING: u32 = 50;", "pub const OUTLIVING: u32 = 70;"),
    waited_for_too_short=("pub const OUTLIVING: u32 = 50;", "pub const OUTLIVING: u32 = 45;"),
    a_warden_that_runs_is_taken_for_gone=("            return Left::Watched;\n", "            break;\n"),
    the_others_get_what_is_left=("    for _ in 0..OUTLIVING {\n", "    for _ in pauses..OUTLIVING {\n"),
    any_end_counts=("Seen::Ended(0) => {", "Seen::Ended(_) => {"),
    does_not_wait_for_the_end=("until.next(w, ENDING));\n", "until.next(w, ENDING));\n    if true { return Some(found); }\n"),
    does_not_close=("    w.close();\n", ""),
    closes_only_a_good_one=("    w.close();\n    let found = read?;", "    let found = read?;\n    w.close();"),
    any_line_will_do=("&& said[..n] == wanted[..n]", ""),
    a_long_line=("n <= wanted.len() && ", "n <= 16 && "),
    a_cut_line=("Heard::End if wanted.is_empty() && end => true", "Heard::End if wanted.len() < 8 && end => true"),
    no_end_of_the_line=("Heard::Nothing => false,", "Heard::Nothing if wanted.is_empty() => true,\n            Heard::Nothing => false,"),
    a_dead_warden=("            _ => void!(w, \"{}\", word.gone),", "            _ if over => return Some(()),\n            _ => void!(w, \"{}\", word.gone),"),
    writes_are_fine=("if e != READ_ONLY", "if e == 0"),
    writes_are_not_tried=("if e != READ_ONLY", "if false"),
    any_size=("if has != Some(wanted)", "if has.is_none()"),
    wrong_is_told_and_forgotten=("(wrong == 0).then_some(bytes)\n}", "Some(bytes)\n}"),
    looks_at_the_first_bytes=("(0..got.len()).find(", "(0..got.len().min(512)).find("),
    not_the_last_byte=("(0..got.len()).find(", "(0..got.len() - 1).find("),
    same_for_both_partitions=("self.salt.wrapping_add(PARTS[which] as u64)", "self.salt.wrapping_add(0 * which as u64)"),
    same_for_two_sectors=(".wrapping_add(sector)", ".wrapping_add(sector & !1)"),
    no_salt=("mix(self.salt.wrapping_add(PARTS[which] as u64))", "mix(PARTS[which] as u64)"),
    a_short_read_is_all=("                if n == 0 {\n                    break;", "                if (n as usize) < want {\n                    break;"),
    too_much_is_fine=(" || n as u64 > there - done", ""),
    the_end_is_not_kept=("            if done != there {", "            if done > there {"),
    an_error_is_the_end=("                if n < 0 || ", "                let n = n.max(0);\n                if "),
    no_powers=("take_while(|&b| 1 << b < n)", "take_while(|&b| 1 << b < n.min(1 << 14))"),
    not_past_the_end=("        (end, 4096),\n        // Across", "        // Across"),
    not_across_the_middle=("        (middle - 2048, 4096),\n", ""),
    not_the_two_bytes_there=("        (middle - 1, 2),\n", ""),
    not_the_last_byte_of_a_sector=("        (511, 1),\n", ""),
    not_over_a_border=("        (511, 2),\n", ""),
    not_inside_of_a_sector=("        (100, 1000),\n", ""),
    not_three_sectors_and_a_bit=("        (7 * s + 13, 3 * SECTOR + 77),\n", ""),
    no_scattered_ones=("for i in 0..64 {", "for i in 0..0 {"),
    nothing_of_what_it_left_out=("            w.say(format_args!(\"{bytes} bytes were compared, at both ends, the middle and places in between, and not the rest of the two partitions.\"));\n", ""),
    another_place=("(7 * s + 13, 3 * SECTOR + 77)", "(5000 * s + 13, 3 * SECTOR + 77)"),
    other_scattered_ones=("card.word(which, u64::MAX, i)", "card.word(which, u64::MAX - 1, i)"),
    never_proven=("        if unproven && wrong == 0 {", "        if false {"),
    no_clock=(".filter(|_| before != 0)", ""),
    waits_for_a_clock_that_stands=("if now == self.before {", "if false {"),
    goes_back_with_the_clock=("if now < self.before {", "if false {"),
    keeps_the_latest_time=("        let now = w.now();\n        if now < self", "        let now = w.now().max(self.before + 1);\n        if now < self"),
    waits_without_end=("if now < self.end { Ok(()) } else { Err(\"it takes too long\") }", "Ok(())"),
    a_new_part_forgives=("        self.look(w)?;\n        self.end", "        self.before = w.now();\n        self.end"),
    a_late_attach=("        timely!(w, until.look(w));\n        sizes(", "        sizes("),
    a_late_no=("        timely!(w, until.look(w));\n        if e", "        if e"),
    a_late_size=("        timely!(w, until.look(w));\n        if has", "        if has"),
    a_late_read=("&mut room[..want]);\n                timely!(w, until.look(w));\n", "&mut room[..want]);\n"),
    nobody_vouches_while_it_reads=("                let Seen::Runs = w.look() else { void!(w, \"the Warden has ended while the card was read.\") };\n", ""),
    a_warden_that_ended_well_is_there=("let Seen::Runs = w.look() else {", "let (Seen::Runs | Seen::Ended(0)) = w.look() else {"),
    a_late_end=("                timely!(w, until.look(w));\n                return Some(found);", "                return Some(found);"),
    no_time_to_end=("pub const ENDING: u64 = 60 * SECOND;", "pub const ENDING: u64 = 10 * SECOND;"),
    any_number=("digits.bytes().all(|b| b.is_ascii_digit()) && ", ""),
    any_salt=("salt.len() == 16 && ", ""),
    more_on_the_line=("(plain && words.next().is_none())", "plain"),
    a_small_card=("(LEAST..=1 << 40)", "(1..=1 << 40)"),
    tells_everything=("if wrong <= TOLD {", "if true {"),
    says_it_is_right=("        None => w.say(format_args!(\"the comparison is VOID. It says nothing of the card.\")),", "        None => w.say(format_args!(\"THE CARD READS RIGHT.\")),"),
)


def rustc(*args: str) -> None:
    made = subprocess.run(["rustc", "--edition", "2021", "-O", "-Awarnings", "-Cdebug-assertions=on", *args], text=True, capture_output=True)
    if made.returncode:
        sys.exit(f"FAIL: {args[-1]} does not compile\n{made.stderr[:3000]}")


def tests(src: pathlib.Path, exe: pathlib.Path, cards: pathlib.Path) -> tuple[int, str]:
    """Compiles the crate with its tests and runs them. How many passed, or -1, and what was red."""
    rustc("--test", str(src / "lib.rs"), "-o", str(exe))
    try:
        ran = subprocess.run(["/bin/sh", "-c", 'ulimit -t 20; exec "$0" --include-ignored --skip write:: --skip pool:: --test-threads=2', str(exe)], text=True, capture_output=True, timeout=hostc.PATIENCE,
                             env={**os.environ, "BOARD_READ": str(cards)})
    except subprocess.TimeoutExpired:
        return -1, "it does not end"
    exe.with_suffix(".txt").write_text(ran.stdout + ran.stderr)
    good = re.search(r"test result: ok\. (\d+) passed; 0 failed", ran.stdout)
    if ran.returncode == 0 and good:
        return int(good[1]), ""
    return -1, " ".join(re.findall(r"^test tests::(\w+) \.\.\. FAILED$", ran.stdout, re.M)) or f"rc {ran.returncode}"


def the_maker():
    spec = importlib.util.spec_from_file_location("maker", MAKER)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def made(cards: pathlib.Path) -> None:
    """A card of 4 GiB, nearly all of it holes; the places that its maker takes to be read; the line of another; and a copy of the first with one bit turned."""
    cards.mkdir()

    def maker(card: str, line: str, *more: str) -> int:
        return subprocess.run([sys.executable, "-B", str(MAKER), str(cards / card), str(cards / line), *more], capture_output=True, timeout=hostc.PATIENCE).returncode

    if maker("card", "card.line", "--system-mib", "8") or maker("other", "other.line", "--mib", "4096", "--system-mib", "8"):
        sys.exit("FAIL: the maker makes no card")
    # The default must reach the high-capacity path in QEMU. The control
    # with an explicit size must have the same geometry.
    if any((cards / name).stat().st_size != 4096 * (1 << 20) for name in ("card", "other")):
        sys.exit("FAIL: the default and explicit cards must each be 4096 MiB")
    salt, *sizes = (word.split("=")[1] for word in (cards / "card.line").read_text().split())
    (cards / "places").write_text("".join(f"{part} {at} {n}\n" for part, size in zip((2, 3), sizes) for at, n in the_maker().places(int(salt, 16), part, int(size))))
    os.mkfifo(cards / "pipe")
    (cards / "long").write_bytes(b"x" * ((1 << 20) + 1))
    before = {p.name: p.stat().st_size for p in cards.iterdir()}
    for card, line, *more in (("card", "new.line"), ("new", "card.line"), ("new", "new"), ("new", "../cards/new"), ("small", "small.line", "--mib", "67"),
                              ("new", "new.line", "--first-mib", "0"), ("new", "new.line", "--boot", str(cards)), ("new", "new.line", "--boot", str(cards / "pipe")),
                              ("new", "new.line", "--boot", "/dev/zero"), ("new", "new.line", "--boot", str(cards / "none")),
                              ("new", "new.line", "--first-mib", "1", "--boot", str(cards / "long"))):
        if not maker(card, line, *more) or {p.name: p.stat().st_size for p in cards.iterdir()} != before:
            sys.exit(f"FAIL: the maker takes {card} {line} {more}, or leaves something behind")
    if maker("firm", "firm.line", "--first-mib", "2", "--boot", str(cards / "long")):
        sys.exit("FAIL: the maker does not take the firmware")
    with (cards / "firm").open("rb") as f:
        f.seek(1 << 20)
        if f.read((1 << 20) + 2) != (cards / "long").read_bytes() + b"\0":
            sys.exit("FAIL: the firmware is not in its partition")
    maker("spoilt", "spoilt.line", "--mib", "4096", "--system-mib", "8", "--salt", (cards / "card.line").read_text()[5:21])
    if (cards / "spoilt.line").read_text() != (cards / "card.line").read_text():
        sys.exit("FAIL: the same salt makes another card")
    with (cards / "spoilt").open("r+b") as f:
        f.seek(-1, 2)
        last = f.read(1)[0]
        f.seek(-1, 2)
        f.write(bytes([last ^ 1]))


def replaced(there: pathlib.Path) -> None:
    """Somebody puts files of their own in the places of both while the card is made: they are left alone, whether it goes well or not."""
    there.mkdir()
    maker = the_maker()
    names, right = [there / "card", there / "line"], maker.sectors
    for fails in (False, True):
        def meanwhile(*of):
            if of[1] == 3:
                for path in names:
                    path.unlink()
                    path.write_text("another's")
                if fails:
                    raise OSError("no room")
            return right(*of)

        maker.sectors = meanwhile
        try:
            maker.make(*names, 1, 128, None, 1, 8)
            failed = False
        except OSError:
            failed = True
        if failed != fails or [path.read_text() for path in names] != ["another's"] * 2:
            sys.exit("FAIL: the maker writes to a file that is not its own, or removes one")
        for path in names:
            path.unlink()


def main() -> int:
    logs, mutants = hostc.arguments(__doc__, "rustc")
    text = (SOURCE / "lib.rs").read_text()
    if lost := [n for n, f in FAULTS.items() if any(text.count(old) != 1 for old in f[::2])]:
        print(f"FAIL: these faults do not find their text once: {lost}")
        return 1
    cards = logs / "cards"
    made(cards)
    replaced(logs / "replaced")
    passed, red = tests(SOURCE, logs / "board-read", cards)
    if passed != TESTS:
        print(f"FAIL board-read: {red or f'{passed} tests ran, and {TESTS} are here'}")
        return 1

    def plant(name: str) -> str:
        shutil.copytree(SOURCE, logs / name)
        planted = text
        for old, new in zip(FAULTS[name][::2], FAULTS[name][1::2]):
            planted = planted.replace(old, new)
        (logs / name / "lib.rs").write_text(planted)
        return tests(logs / name, logs / f"{name}.exe", cards)[1]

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
