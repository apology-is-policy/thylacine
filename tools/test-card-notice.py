#!/usr/bin/env python3
"""The program that tells the text console that both disks on the card are gone (usr/card-notice), with a pipe that is made up,
and the strip that says it on a screen.

The crate's own tests are the program here, and the strip is held against the trusted screen's own type besides
(tools/host-tests/card-notice-type.rs). --mutants plants faults in copies of the source, and each has to turn one of the two
red. docs/BOARD-CARD-LOSS.md.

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
STRIP = dict(
    another_ground=("0xff4a_2119", "0xff4a_2119 + 1"),
    another_ink=("0xffdc_e0dc", "0xffdc_e0db"),
    a_row_too_high=("ROWS: u32 = 20", "ROWS: u32 = 19"),
    a_row_too_low=("ABOVE: u32 = 2", "ABOVE: u32 = 3"),
    a_half_is_cut=("pct as u32 + 50)", "pct as u32)"),
    the_next_larger_picture=(".rev().find(|p| p.pct <= pct)", ".find(|p| p.pct >= pct)"),
    always_the_small_picture=("PICTURES.iter().rev().find(|p| p.pct <= pct).unwrap_or(&PICTURES[0])", "&PICTURES[0]"),
    no_rounding_of_the_mix=(" + 127) / 255", ") / 255"),
    ink_and_ground_change_places=("(255 - a) + 127", "a + 127"),
    from_the_left=("(w.saturating_sub(p.w) / 2, px", "(w.saturating_sub(p.w) * 0, px"),
    between_two_pixels_of_the_layout=("middle - middle % (p.pct as u32 / 100)", "middle"),
    the_end_of_a_long_one=("(x, y, over(alpha))", "(w - 1 - x, y, over(alpha))"),
    one_row_missing=("for y in 0..h {", "for y in 1..h {"),
    the_box_runs_over=("(top..top + p.h).contains", "(top..=top + p.h).contains"),
    not_a_whole_row=("(y - top) * p.w + x", "(y - top) * (p.w - 1) + x"),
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


def like_the_trusted_screen(src: pathlib.Path, at: pathlib.Path) -> str:
    """The strip of `src` against Lictor's own type. What is wrong, or nothing."""
    at.mkdir()
    for name in ("typography.rs", "type_metrics.rs", "type.bin", "type2.bin"):
        shutil.copy(USR / "lictor/src" / name, at / name)
    shutil.copy(hostc.ROOT / "tools/host-tests/card-notice-type.rs", at / "main.rs")
    rustc("--crate-type=rlib", "--crate-name", "card_notice", "-o", str(at / "libcard_notice.rlib"), str(src / "lib.rs"))
    rustc("--extern", f"card_notice={at / 'libcard_notice.rlib'}", "-o", str(at / "type"), str(at / "main.rs"))
    ran = subprocess.run([str(at / "type"), str(at)], text=True, capture_output=True, timeout=hostc.PATIENCE)
    (at / "said.txt").write_text(ran.stdout + ran.stderr)
    return "" if ran.returncode == 0 else f"not the trusted screen's type: {(ran.stdout + ran.stderr).splitlines()[0]}"


def the_reader(at: pathlib.Path) -> str:
    """tools/interactive/gfx_notice.py, with which a scenario judges a guest's screen, on the screens painted at `at`: it has to
    find each strip whole, and to see what is wrong of one that is not."""
    sys.path.insert(0, str(hostc.ROOT / "tools/interactive"))
    import gfx_notice

    def look(name: str, pct: int, spoil=lambda w, px: None):
        w, h, px = gfx_notice.read_ppm(at / name)
        px = bytearray(px)
        spoil(w, px)
        (at / "spoilt.ppm").write_bytes(b"P6\n%d %d\n255\n" % (w, h) + px)
        return gfx_notice.look(at / "spoilt.ppm", pct)

    def put(row: int, x: int, colour: bytes, n: int = 1):
        return lambda w, px: px.__setitem__(slice((row * w + x) * 3, (row * w + x + n) * 3), colour * n)

    ground = bytes((0x4A, 0x21, 0x19))
    wrong = [f"ours-{p}: {got}" for p in (100, 125, 150, 175, 200) if (got := look(f"ours-{p}.ppm", p)) != ([(34, 0, 0)], 0)]
    for k in (1, 2):
        (found, stray) = look(f"theirs-{100 * k}.ppm", 100 * k)
        if len(found) != 1 or found[0][0] != 48 * k or found[0][1] > 4 or found[0][2] > 1 or stray:
            wrong.append(f"theirs-{100 * k}: {found} {stray}")
    for what, spoil, expected in (
        ("a pixel that is another", put(40, 3, b"\0\0\0"), ([(34, 1, 0x4A)], 0)),
        ("a pixel that is nearly it", put(53, 1279, bytes((0x4A, 0x21, 0x1A))), ([(34, 1, 1)], 0)),
        ("ground under it", put(54, 0, ground, 5), ([(34, 0, 0)], 5)),
        ("a strip with half of its rows", put(44, 0, b"\1\1\1", 12800), ([], None)),
    ):
        got = look("ours-100.ppm", 100, spoil)
        if got[0] != expected[0] or expected[1] not in (None, got[1]) or (expected[1] is None and got[1] < 10000):
            wrong.append(f"{what}: {got}")
    if (got := look("ours-100.ppm", 200))[0]:
        wrong.append(f"another scale's: {got}")
    return "; ".join(wrong)


def main() -> int:
    logs, mutants = hostc.arguments(__doc__, "rustc")
    text = {name: (SOURCE / name).read_text() for name in ("lib.rs", "strip.rs")}
    faults = {n: ("lib.rs", f) for n, f in FAULTS.items()} | {n: ("strip.rs", f) for n, f in STRIP.items()}
    if lost := [n for n, (name, f) in faults.items() if any(text[name].count(old) != 1 for old in f[::2])]:
        print(f"FAIL: these faults do not find their text once: {lost}")
        return 1
    passed, red = tests(SOURCE, logs / "card-notice")
    if passed < 9:
        print(f"FAIL card-notice: {red or f'only {passed} tests ran'}")
        return 1
    if other := like_the_trusted_screen(SOURCE, logs / "type"):
        print(f"FAIL card-notice: {other}")
        return 1
    if other := the_reader(logs / "type"):
        print(f"FAIL gfx_notice.py: {other}")
        return 1

    def plant(name: str) -> str:
        shutil.copytree(SOURCE, logs / name)
        where, fault = faults[name]
        planted = text[where]
        for old, new in zip(fault[::2], fault[1::2]):
            planted = planted.replace(old, new)
        (logs / name / where).write_text(planted)
        seen = tests(logs / name, logs / f"{name}.exe")[1]
        return seen or (like_the_trusted_screen(logs / name, logs / f"{name}.type") if where == "strip.rs" else "")

    unseen = []
    if mutants:
        with concurrent.futures.ThreadPoolExecutor(min(4, os.cpu_count() or 1)) as pool:
            for name, seen in zip(faults, pool.map(plant, faults)):
                print(f"{'seen' if seen else 'NOT SEEN'} {name}: {seen}", flush=True)
                if not seen:
                    unseen.append(name)
    if unseen:
        print(f"FAIL: {len(unseen)} of {len(faults)} faults are not seen: {unseen}")
        return 1
    print(f"PASS: {passed} tests" + (f", {len(faults)} faults seen" if mutants else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
