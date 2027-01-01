#!/usr/bin/env python3
"""The program that writes to a card that may be lost (usr/board-read/src/write.rs), over made up cards, and the Mac's half of it (tools/board-write-card.py).

The crate's own tests are the program here. One of them writes to images that the tool has made, whole and with a write that fails, and the tool's judge
says what is there: each has the list of writes from its own source. --mutants plants faults in copies of both, and each has to turn something red.
docs/BOARD-STORAGE-DESIGN.md section 13.

Needs rustc. With all faults some minutes.
"""
from __future__ import annotations

import concurrent.futures
import functools
import importlib.util
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import hostc  # noqa: E402

SOURCE, TOOLS = hostc.ROOT / "usr/board-read/src", hostc.ROOT / "tools"
MAKER, READS = TOOLS / "board-write-card.py", TOOLS / "board-read-card.py"
TESTS = 11
# Where a start on an image ends: the number of the call that fails, with a + when the card has its bytes all the same, and with a ~ when it has
# the sectors that end within the first 50000. Where 49152 are answered in place of the whole, it has those of 70000 with a =, and with a - no
# more than those of 30000: a card that has lost what was answered. 14 is behind the parts of sectors 0 and 1, and before these are written whole again. The last call of all is there too: it
# begins within a sector.
SAYS = re.compile(r"^write (\d+) of (\d+) from its byte (\d+): (\d+) bytes at byte (\d+)\.$", re.M)
ALL = re.compile(r"^all (\d+) writes were answered\. Now the flush, and everything is read again\.$", re.M)
FAR = r"%s(\d+) write\(s\) were answered, then (\d+) bytes of the next one, and (\d+) more were asked for\."
ENDS = [re.compile("^" + FAR % begins, re.M) for begins in ("so far: ", "THE TEST ENDED EARLY, AND SOMETHING WAS WRITTEN: ")]
STOPS = ("right", "1", "1+", "7", "7+", "7~", "7=", "7-", "14", "40", "60+")
CALL, TAKEN = 31 * 4096, 49_152
FAULTS = dict(
    not_the_first=("            (0, 4096),\n            (end - 4096", "            (end - 4096"),
    not_the_last=("            (end - 100, 100),\n", ""),
    another_order=("            (100, 1000),\n            (511, 2),\n", "            (511, 2),\n            (100, 1000),\n"),
    no_bits=("take_while(|&b| 1 << b < n)", "take_while(|&b| 1 << b < n.min(1 << 14))"),
    the_same_bytes_for_each_write=("self.plan.word(k as u64, sector, i)", "self.plan.word(0, sector, i)"),
    the_same_bytes_for_each_sector=(".wrapping_add(sector)", ".wrapping_add(0 * sector)"),
    the_old_bytes_again=("mix(self.new.wrapping_add(PARTS[POOL] as u64))", "mix(self.card.salt.wrapping_add(PARTS[POOL] as u64))"),
    the_rest_of_a_sector_is_not_kept=("b[part.clone()].copy_from_slice(&self.payload(sector, k)[part]);", "let _ = &part; b = self.payload(sector, k);"),
    not_behind_the_last=("self.all()[..done]", "self.all()[..done.min(self.n - 1)]"),
    nothing_beside=("pub const BESIDE: u64 = 8;", "pub const BESIDE: u64 = 0;"),
    any_number=("(write, at, bytes.len() as u64) == (self.write, next.at, next.len)", "(at, bytes.len() as u64) == (next.at, next.len)"),
    any_place=("(write, at, bytes.len() as u64) == (self.write, next.at, next.len)", "(write, bytes.len() as u64) == (self.write, next.len)"),
    any_length=("(write, at, bytes.len() as u64) == (self.write, next.at, next.len)", "(write, at) == (self.write, next.at)"),
    any_bytes=("same &= list.payload(sector, write)[from..from + part.len()] == *part", "{ let _ = (sector, from, part); }"),
    a_short_write_is_whole=("n if n == bytes.len() as i64 => {}", "n if n > 0 => {}"),
    a_failed_write_is_done=("                return Err(No::Failed(n));\n", "                if n == i64::MIN {\n                    return Err(No::Failed(n));\n                }\n"),
    what_was_taken_of_it_does_not_count=(".ok().filter(|&n| n < next.len).unwrap_or(0)", ".ok().filter(|&n| n < next.len).map_or(0, |_| 0)"),
    more_than_was_asked_for_counts=(".ok().filter(|&n| n < next.len).unwrap_or(0)", ".ok().unwrap_or(0).min(next.len)"),
    what_was_taken_of_it_is_asked_for_as_well=("out: (next.len - took) as usize", "out: if r.is_ok() { 0 } else { next.len as usize }"),
    a_call_that_the_kernel_cuts=("pub const CHUNK: usize = 31 * 4096;", "pub const CHUNK: usize = 32 * 4096;"),
    it_can_be_written_from_the_start=("        size(list, which, |w| w.open(which), until, w)?;\n", "        size(list, which, |w| if which == POOL { w.open_both() } else { w.open(which) }, until, w)?;\n"),
    it_is_not_opened_anew=("        size(list, POOL, Hand::open_both, &mut until, w)?;\n", ""),
    nobody_looks_how_long_it_is_by_then=("        size(list, POOL, Hand::open_both, &mut until, w)?;\n", "        w.open_both();\n"),
    the_clock_is_looked_at_twice=("        let n = w.settle();\n", "        let n = w.settle();\n        timely!(w, until.look(w));\n"),
    the_same_piece_for_ever=("        self.done += next.len;\n        if self.done ==", "        self.done += next.len;\n        if next.len ==", ),
    nobody_tries_a_wrong_one=(".then(|| refuses(list, out)).flatten()", ".then_some(0)"),
    no_room=("(out.len() >= CHUNK).then(", "true.then("),
    once_is_enough=("while times == 0 || until.before - there < STANDING {", "while times == 0 {"),
    not_once=("while times == 0 || until.before - there < STANDING {", "while until.before - there < 0 {"),
    a_short_while=("pub const STANDING: u64 = 30 * SECOND;", "pub const STANDING: u64 = 20 * SECOND;"),
    the_start_counts_as_standing=("    timely!(w, until.next(w, READING));\n    // Behind", "    let there = until.before;\n    timely!(w, until.next(w, READING));\n    // Behind", "what the start took is no time that the slot has stood.\n    let there = until.before;\n", "what the start took is no time that the slot has stood.\n"),
    health_is_not_asked=("        clean(&mut until, w)?;\n", ""),
    health_is_not_believed=("    if !good {\n", "    if false {\n"),
    health_with_a_beginning=("    matches!(said, b\"repeated", "    matches!(&said[..said.len().min(50)], b\"repeated"),
    two_writes_alike=("    if !list.tells() {\n", "    if false {\n"),
    only_the_old_bytes_are_unlike=("(0..=k).filter(", "(0..=0).filter("),
    a_word_before_the_question=("        _ => void!(w, \"{}\", MAY.other),\n", "        _ => {}\n"),
    an_end_before_the_question=("        Heard::End => void!(w, \"{}\", MAY.none),\n", "        Heard::End => {}\n"),
    no_leave=("        leave(&mut until, w)?;\n", ""),
    a_leave_that_was_there=("    hears(&MAY, true, until, w)?;\n", "    let _ = hears(&MAY, true, until, w);\n"),
    a_leave_without_an_end=("    hears(&MAY, true, until, w)?;\n", "    hears(&MAY, false, until, w)?;\n"),
    a_late_leave=("pub const LEAVE: u64 = 18 * SECOND;", "pub const LEAVE: u64 = 19 * SECOND;"),
    an_early_end_of_the_wait=("pub const LEAVE: u64 = 18 * SECOND;", "pub const LEAVE: u64 = 17 * SECOND;"),
    the_end_is_wanted_at_once=("hears(&THERE, false, &mut until, w)?;", "hears(&THERE, true, &mut until, w)?;"),
    the_system_is_not_tried=("    if e != READ_ONLY {\n", "    if false {\n"),
    any_size=("if has != Some(wanted) {", "if has.is_none() {"),
    not_read_before=("                stands(until, w)?;\n                compare(list, p, k, read, until, w)?;\n", ""),
    read_once_more_behind_the_leave=("            if k > 0 {\n                stands", "            if true {\n                stands"),
    read_before_as_if_it_were_old=("compare(list, p, k, read, until, w)?;", "compare(list, p, k.min(2), read, until, w)?;"),
    not_read_behind=("        everything(list, list.n, read, &mut until, w)?;\n", ""),
    no_flush=("        let n = w.settle();\n", "        let n = 0;\n"),
    a_flush_that_failed=("        if n != 0 {\n            void!(w, \"the flush", "        if n < -9 {\n            void!(w, \"the flush"),
    a_warden_that_has_ended=("    if !matches!(w.look(), Seen::Runs) {\n", "    if false {\n"),
    a_server_that_has_ended=("    if !w.quiet() {\n", "    if false {\n"),
    a_short_read_is_whole=("        far += n as u64;\n", "        far += want as u64;\n"),
    an_answer_of_nothing=("if n <= 0 || n as usize > want", "if n < -1 || n as usize > want"),
    it_goes_on_behind_an_error=("        if let Err(No::Failed(n)) = r {\n", "        if let Err(No::Failed(n @ ..=-6 | n @ -4..)) = r {\n"),
    nothing_was_written_it_says=("        *far = Some(Far { way, out:", "        let _ = Some(Far { way, out:"),
    the_one_under_way_was_answered=("*far = Some(Far { way, out: (next.len - took) as usize });", "*far = Some(if r.is_ok() { Far { way, out: 0 } } else { Far { way: Way { write: k + 1, done: 0 }, out: 0 } });"),
    one_line_for_a_write=("        w.say(format_args!(\"write {} of {} from", "        if way.done == 0 { w.say(format_args!(\"write {} of {} from", "next.len, next.at));\n        shown", "next.len, next.at)); }\n        shown"),
    the_line_has_the_whole_write=("way.done, next.len, next.at));", "way.done, list.all()[k].len, next.at));"),
    the_line_does_not_say_where_in_the_write=("k + 1, list.n, way.done, next.len", "k + 1, list.n, 0, next.len"),
    the_line_comes_behind_the_look_at_its_place=("        w.say(format_args!(\"write {} of {} from its byte {}: {} bytes at byte {}.\", k + 1, list.n, way.done, next.len, next.at));\n        shown(w);\n", "", "        let bytes = &mut out[..next.len as usize];\n", "        w.say(format_args!(\"write {} of {} from its byte {}: {} bytes at byte {}.\", k + 1, list.n, way.done, next.len, next.at));\n        shown(w);\n        let bytes = &mut out[..next.len as usize];\n"),
    nobody_says_that_all_were_answered=("        w.say(format_args!(\"all {} writes were answered. Now the flush, and everything is read again.\", list.n));\n", ""),
    the_flush_is_first=("        w.say(format_args!(\"all {} writes were answered. Now the flush, and everything is read again.\", list.n));\n        shown(w);\n        stands(&mut until, w)?;\n        let n = w.settle();\n", "        let n = w.settle();\n        w.say(format_args!(\"all {} writes were answered. Now the flush, and everything is read again.\", list.n));\n        shown(w);\n"),
    the_film_is_behind_the_card=("next.len, next.at));\n        shown(w);\n", "next.len, next.at));\n"),
    the_film_is_behind_the_flush=("everything is read again.\", list.n));\n        shown(w);\n", "everything is read again.\", list.n));\n"),
    the_film_is_behind_the_close=("so far: {far}\"));\n        shown(w);\n", "so far: {far}\"));\n"),
    nobody_looks_before_the_read_behind_the_wait=("                stands(until, w)?;\n                compare(", "                compare("),
    nobody_looks_before_the_flush_behind_the_wait=("        stands(&mut until, w)?;\n        let n = w.settle();\n", "        let n = w.settle();\n"),
    the_film_gets_one_turn=("const SHOWN: u32 = 3;", "const SHOWN: u32 = 1;"),
    the_numbers_come_with_the_verdict_alone=("if let (None, Some(far)) = (done, *far) {", "if let (Some(()), Some(far)) = (done, *far) {"),
    the_line_comes_behind_the_call=("        w.say(format_args!(\"write {} of {} from its byte {}: {} bytes at byte {}.\", k + 1, list.n, way.done, next.len, next.at));\n        shown(w);\n", "", "        // What was not answered of this call was asked for.\n", "        w.say(format_args!(\"write {} of {} from its byte {}: {} bytes at byte {}.\", k + 1, list.n, before.done, next.len, next.at));\n"),
    how_far_the_long_one_was_is_not_said=("*far = Some(Far { way,", "*far = Some(Far { way: Way { done: 0, ..way },"),
    what_was_answered_is_not_noted=("        *far = Some(Far { way, out: (next.len - took) as usize });\n", "        if r.is_err() {\n            *far = Some(Far { way, out: (next.len - took) as usize });\n        }\n"),
    the_same_salt_twice=("(plain && numbers && new != card.salt)", "(plain && numbers)"),
    a_number_with_a_nought_before_it=("matches!(w, b\" 2=0\" | b\" 3=0\")", "matches!(w, b\" 9=0\")"),
    more_than_a_table_has=(".sum::<u64>() >> 32 == 0", ".sum::<u64>() >> 40 == 0"),
    any_digits=("(plain && numbers && new != card.salt)", "(numbers && new != card.salt)"),
)
# Of the tool: what the judge has to find, and what the maker has to lay.
JUDGE = dict(
    the_rest_is_not_compared=("if not same(at, length, read(at, length)):", "if False:"),
    a_strange_sector_is_one=("if foreign or strange:", "if foreign:"),
    the_last_state_only=("next((k for k, b in reversed(row) if b == got), None)", "row[-1][0]"),
    later_ones_are_not_told=("    if late:\n", "    if False:\n"),
    two_writes_alike_for_the_mac=("            if any(now == b for _, b in row):\n", "            if False:\n"),
    more_than_a_table_has_for_the_mac=(" or system + pool >= 1 << 32", ""),
    the_line_is_opened_anew=("        return line\n    return reads.make(card, written, salt, mib, boot, first_mib, system_mib, ours)\n", "        return line\n    line = reads.make(card, written, salt, mib, boot, first_mib, system_mib, ours)\n    written.write_text(line)\n    return line\n"),
    another_list=("(511, 2), (7 * SECTOR", "(511, 3), (7 * SECTOR"),
    less_than_was_answered=("laid(base, new, sector, whole, at, done), laid(", "base, laid("),
    the_whole_next_one_may_be_there=("whole, at, done + out)", "whole, at, 1 << 40)"),
    a_sector_in_two_parts_is_good=("            if got not in (least, most):\n", "            if got not in (least, most) and not torn(got, least, most):\n"),
    a_sector_in_two_parts_is_not_told=("return cut if got[:cut] != least[:cut] and got[cut:] == least[cut:] else 0", "return 0"),
    any_sector_is_in_two_parts=("return cut if got[:cut] != least[:cut] and got[cut:] == least[cut:] else 0", "return cut"),
    what_ends_within_a_sector_is_none=("            elif have[s] is None:\n                have[s] = k\n", ""),
    all_that_was_asked_for_is_there=("there += s in under_way and got == most", "there += s in under_way"),
    the_sectors_of_the_whole_write_were_asked_for=("covered(next_at + far[1], far[2], 0, n) if", "covered(next_at, far[1] + far[2], 0, n) if"),
    what_lay_there_before_is_not_looked_at=("        if not same(pool_at + s * SECTOR, SECTOR, row[0][1]):\n", "        if False:\n"),
    one_sector_of_before_is_enough=("    for s, row in rows.items():\n        if not same(", "    for s, row in [*rows.items()][:1]:\n        if not same("),
    a_card_of_another_length=("    if pool_at + n * SECTOR != size:\n        raise ValueError(\"partition 3 does", "    if False:\n        raise ValueError(\"partition 3 does"),
    one_write_less=("for k, b in reversed(row) if k < whole)", "for k, b in reversed(row) if k < max(0, whole - 1))"),
    how_far_is_not_asked=("            wrong.append(s)\n", "            pass\n"),
    it_ends_anywhere=(" or far[1] + far[2] > length or 0 < length == far[1]", ""),
    no_judgement_is_a_bad_card=("            return 2\n", "            return 1\n"),
    no_judgement_is_a_good_card=("            return 2\n", "            return 0\n"),
    what_is_old_is_behind_a_write=(" if have[s] >= 0 else \"as before the first write\")", ")"),
    nothing_more_was_asked_for_and_it_is_told=("each of them whole\"] if out else [])", "each of them whole\"])"),
    nothing_beside_for_the_mac=("BESIDE, PIECE = 8,", "BESIDE, PIECE = 7,"),
)


def load(path: pathlib.Path):
    spec = importlib.util.spec_from_file_location(path.stem.replace("-", "_"), path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def run(exe: pathlib.Path, cards: pathlib.Path) -> tuple[int, str]:
    try:
        ran = subprocess.run(["/bin/sh", "-c", 'ulimit -t 120; exec "$0" write:: --test-threads=2', str(exe)], text=True, capture_output=True, timeout=hostc.PATIENCE, env={**os.environ, "CARDS": str(cards)})
    except subprocess.TimeoutExpired:
        return -1, "it does not end"
    exe.with_suffix(".txt").write_text(ran.stdout + ran.stderr)
    good = re.search(r"test result: ok\. (\d+) passed; 0 failed", ran.stdout)
    if ran.returncode == 0 and good:
        return int(good[1]), ""
    return -1, " ".join(re.findall(r"^test write::tests::(\w+) \.\.\. FAILED$", ran.stdout, re.M)) or f"rc {ran.returncode}"


def rustc(src: pathlib.Path, exe: pathlib.Path) -> str:
    made = subprocess.run(["rustc", "--edition", "2021", "-O", "-Awarnings", "-Cdebug-assertions=on", "--test", str(src / "lib.rs"), "-o", str(exe)], text=True, capture_output=True)
    return made.stderr[:3000] if made.returncode else ""


def calls(tool, line: bytes) -> list[tuple[int, int, int]]:
    """The program's own pieces: of which write, how many bytes of it went before, and how many it has."""
    new, _, _, n = tool.told(line)
    return [(k, done, min(CALL, length - done)) for k, (_, length) in enumerate(tool.writes(new, n)) for done in range(0, length, CALL)]


def made(tool, cards: pathlib.Path) -> None:
    """One card, and a copy of it for each start. They are all holes but for some MB."""
    cards.mkdir()
    tool.make(cards / "before", cards / "line", 0x0123456789ABCDEF, 0xFEDCBA9876543210, 64, None, 8, 8)
    last = len(calls(tool, (cards / "line").read_bytes()))
    stops = (*STOPS, *(f"{last}{how}" for how in ("", "+", "~", "=", "-")))
    for stop in stops:
        subprocess.run(["cp", *(["-c"] if sys.platform == "darwin" else ["--sparse=always"]), str(cards / "before"), str(cards / stop)], check=True)
    (cards / "stops").write_text(" ".join(stops))


def made_or_not(tool, there: pathlib.Path) -> list[str]:
    """What the maker gets wrong of a plan that is none, and of files that somebody else puts in the places of its own."""
    bad, names, sizes = [], (there / "card", there / "line"), (4 + 8 + 8, None, 4, 8)
    # Writes 4 and 5 of this one have the same byte for the end of sector 0: no judge could name the last write there.
    for asked in (lambda: tool.states(1, 0xF0, 8192), lambda: tool.make(*names, 1, 0xF0, *sizes)):
        try:
            asked()
            bad.append("a plan with two writes alike is taken")
        except ValueError as e:
            if "leaves sector 0 as it was before" not in str(e):
                bad.append(f"a plan with two writes alike: {e}")
    # New bytes that are given and can be to blame alone: no other salt is drawn for ever.
    asked = subprocess.run([sys.executable, "-B", tool.__file__, "make", *map(str, names), "--new", "00000000000000f0", "--mib", "20", "--first-mib", "4", "--system-mib", "8"], text=True, capture_output=True, timeout=60)
    if asked.returncode != 1 or "leaves sector 0 as it was before" not in asked.stderr:
        bad.append(f"new bytes that cannot be told apart, with a salt of the tool's: rc {asked.returncode} {asked.stderr[-200:]}")
    if any(there.iterdir()):
        return [*bad, "a card that is none is left"]
    right = tool.prepared
    for fails in (False, True):
        def meanwhile(*of):
            for path in names:
                path.unlink()
                path.write_text("another's")
            if fails:
                raise OSError("no room")
            return right(*of)

        tool.prepared = meanwhile
        try:
            tool.make(*names, 1, 2, *sizes)
            failed = False
        except OSError:
            failed = True
        tool.prepared = right
        if failed != fails or [path.read_text() for path in names] != ["another's"] * 2:
            bad.append("the maker writes to a file that is not its own, or removes one")
        for path in names:
            path.unlink(missing_ok=True)
    return bad


def judged(tool, cards: pathlib.Path) -> str:
    """What the judge gets wrong of what the starts have left, or nothing."""
    line, size = (cards / "line").read_bytes(), (cards / "before").stat().st_size
    new, salt, _, n = tool.told(line)
    begin, listed = size - n * tool.SECTOR, tool.writes(new, n)
    pieces, bad = calls(tool, line), []
    tool.states, tool.fresh = functools.cache(tool.states), functools.cache(tool.fresh)          # the same for each look

    def look(name: str, spoil=(), far=None, before="before", more=0):
        with (cards / before).open("rb") as a, (cards / name).open("rb") as b:
            def read(at, length):
                b.seek(at)
                got = bytearray(b.read(length))
                for where, value in spoil:
                    a_, e_ = max(at, where), min(at + length, where + len(value))
                    if a_ < e_:
                        got[a_ - at:e_ - at] = value[a_ - where:e_ - where]
                return bytes(got)

            def same(at, length, got):
                a.seek(at)
                return a.read(length) == got
            return tool.judge(read, size + more, begin, line, same, far)

    def film(stop: str) -> tuple[int, int, int]:
        """What the last line says that names a call, or all of them: all that is left where the machine stands and nobody says how far it was."""
        said = (cards / f"{stop}.said").read_text()
        *_, (k, of, done, length, at) = (tuple(map(int, m.groups())) for m in SAYS.finditer(said))
        if of != len(listed) or at != listed[k - 1][0] + done:
            bad.append(f"{stop}: the last line has write {k} of {of} at byte {at}")
        over = ALL.search(said)
        return (int(over[1]), 0, 0) if over else (k - 1, done, length)

    good, said = look("right")
    if film("right") != (len(listed), 0, 0) or not look("right", far=film("right"))[0]:
        bad.append(f"right, and the last line has {film('right')}")
    # A card that has lost its last call, or one sector of it, which was answered: it is none by the film of a machine that stands behind it.
    k, done, out = pieces[-1]
    lost = [(begin + s * tool.SECTOR, tool.may(tool.states(salt, new, n)[s], new, s, listed[k][0], (k, done, 0))[1]) for s in tool.covered(listed[k][0] + done, out, 0, n)]
    for what, spoil, why in (("its last call", lost, ""), ("a sector of its last call", lost[9:10], "as behind write 3, and that is less than was answered")):
        good_, said_ = look("right", spoil, film("right"))
        if good_ or not any(why in s for s in said_):
            bad.append(f"{what} is lost, and it is held to the film's end: {good_}, {said_}")
    if not good or len(said) != 1 or not said[0].startswith(f"each sector is as all {len(listed)} writes leave it in the end, and nothing else has changed. "):
        bad.append(f"right: {said}")
    for stop in (cards / "stops").read_text().split()[1:]:
        k, done, out = pieces[int(stop.rstrip("+~=-")) - 1]
        # Had the machine stood within this call, nobody would know its answer, and no card that it leaves is a bad one.
        good, said = look(stop, far=film(stop))
        if film(stop) != (k, done, out) or not good:
            bad.append(f"{stop}, held to its last line {film(stop)}: {good}, {said}")
        rest = listed[k][1] - done - out
        if stop[-1] in "=-":
            done, out = done + TAKEN, out - TAKEN
        # Once before the close, for a machine that stands in there, and once as the verdict. From then on the film has all.
        told = [[tuple(map(int, m)) for m in end.findall((cards / f"{stop}.said").read_text())] for end in ENDS]
        if told != [[(k, done, out)]] * 2:
            bad.append(f"{stop}: the program and the tool do not count alike: {told}")
        good, said = look(stop)
        # A sector that has a part of a write is neither old nor new for a judge who is not told how far it was.
        if stop[-1] not in "+~=-" and done and (listed[k][0] + done) % tool.SECTOR:
            if good or not all("neither old nor new" in s for s in said) or len(said) != 1:
                bad.append(f"{stop}: {said}")
        elif stop.endswith("+") and k + 1 == len(listed):
            if not good:
                bad.append(f"{stop}: {said}")
        else:
            # A write whose last call failed and got there is there whole.
            whole = k + 1 if stop.endswith("+") and not rest else k
            if good or not said[0].startswith("no write is there whole" if whole == 0 else f"writes 1 to {whole} are there") or any("LATER" in s for s in said) or len(said) != 2:
                bad.append(f"{stop}: {said}")
        # Held to what the program says of itself, to one call more, and to one less. The card that has lost something is none by any of them.
        behind = (k, done + out, 0) if rest else (k + 1, 0, 0)
        for far, right in ((k, done, out), stop[-1] != "-"), (behind, stop.endswith("+")), ((k, done, 0), stop[-1] not in "+~=-"):
            good, said = look(stop, far=far)
            if good != right or not said:
                bad.append(f"{stop}, held to {far}: {good}, {said}")
            if good:
                # Sectors that begin behind what was answered and are there, of those that the rest of the call has a part of.
                from_, to = listed[far[0]][0] + far[1] if far[2] else 0, listed[far[0]][0] + far[1] + far[2] if far[2] else 0
                has = {"+": to, "~": (from_ + 50_000) // 512 * 512, "=": (from_ - TAKEN + 70_000) // 512 * 512}.get(stop[-1], 0)
                have, asked = max(0, (min(has, to) + 511) // 512 - from_ // 512), (to + 511) // 512 - from_ // 512
                more = [f"of the {far[2]} bytes more that were asked for there are {have} of {asked} sectors, each of them whole"] if far[2] else []
                if said[1:] != more or not said[0].startswith(f"what was answered is there: {far[0]} writes, ") or f" and {far[1]} bytes " not in said[0]:
                    bad.append(f"{stop}, held to {far}: {have} of {asked} are there, and it says {said}")
    # The seventh call is within the long write, at the place of its sector 992. One sector of what was answered is missing, one is there that
    # nobody asked for, both, one of what was asked for, and such a one in two parts, which no server asks a card for.
    def of_the_long_one(s: int) -> tuple[bytes, bytes]:
        return tool.reads.sector(salt, 3, 2051 + s), tool.fresh(new, 2, 2051 + s)
    (gone, _), (_, more), (before, asked) = map(of_the_long_one, (3, 1500, 1100))
    for name, spoil, right in (
            ("less than was answered", {3: gone}, "partition 3, sector 2054: as before the first write, and that is less than was answered or more than was asked for"),
            ("more than was asked for", {1500: more}, "partition 3, sector 3551: as behind write 3, and that is less than was answered or more than was asked for"),
            ("both", {3: gone, 1500: more}, "less than was answered or more than was asked for"),
            ("a sector of the call", {1100: asked}, None),
            ("its first part", {1100: asked[:100] + before[100:]}, "in two parts, the first 100 bytes as they were asked for and the rest as before"),
            ("its first part, and something else behind it", {1100: asked[:100] + bytes(412)}, "neither old nor new"),
            ("its second part", {1100: before[:100] + asked[100:]}, "neither old nor new")):
        good, said = look("7", [(begin + (2051 + s) * tool.SECTOR, b) for s, b in spoil.items()], pieces[6])
        if good != (right is None) or right and not any(right in s for s in said):
            bad.append(f"{name}: {good}, {said}")
    good, said = look("7", [(begin + 2051 * tool.SECTOR - 9000, b"x")], pieces[6])
    if good:
        bad.append("something else changed, and it is not said of a start that ended early")
    for far in ((-1, 0, 0), (2, 1 << 20, 0), (0, 0, 4097), (2, CALL, 1 << 20), (len(listed), 0, 1), (len(listed) + 1, 0, 0)):
        try:
            look("7", far=far)
            bad.append(f"no start ends at {far}, and it is taken")
        except ValueError:
            pass
    # The picture from before is of the card as it was made: neither the one from behind nor one with another byte in the last sector of all.
    with (cards / "before").open("rb") as f, tempfile.NamedTemporaryFile(dir=cards) as other:
        shutil.copyfileobj(f, other)
        other.seek(size - 1)
        other.write(b"\0")
        other.flush()
        for name, more, before, want in (("right", 0, "right", "not what this card was made with"), ("right", 0, other.name, "not what this card was made with"), ("right", tool.SECTOR, "before", "does not end with this card")):
            try:
                look(name, before=before, more=more)
                bad.append(f"a card that is none, or a picture that is not from before the start, is taken: {want}")
            except ValueError as e:
                if want not in str(e):
                    bad.append(f"it says {e}, and not {want}")
    asked = subprocess.run([sys.executable, "-B", tool.__file__, "judge", *(str(cards / name) for name in ("before", "7", "line")), "--far", *map(str, pieces[6])], text=True, capture_output=True, timeout=60)
    if (asked.returncode, asked.stdout.splitlines()[-1:]) != (0, ["THE CARD HAS WHAT WAS ANSWERED, AND NOTHING THAT WAS NOT ASKED FOR"]):
        bad.append(f"the tool by its name: rc {asked.returncode} {asked.stdout[-300:]} {asked.stderr[-200:]}")
    for after, rc, out, err in (("7", 1, "THE CARD HAS NOT WHAT THE WHOLE LIST LEAVES", ""), ("right", 2, "", "NO JUDGEMENT: ValueError: what lay there before is not "), ("none", 2, "", "NO JUDGEMENT: FileNotFoundError: ")):
        before = "before" if rc == 1 else "right"
        asked = subprocess.run([sys.executable, "-B", tool.__file__, "judge", *(str(cards / name) for name in (before, after, "line"))], text=True, capture_output=True, timeout=60)
        if asked.returncode != rc or "".join(asked.stdout.splitlines()[-1:]) != out or not asked.stderr.startswith(err) or bool(err) != bool(asked.stderr):
            bad.append(f"the tool by its name, over {before} and {after}: rc {asked.returncode} {asked.stdout[-300:]} {asked.stderr[-200:]}")
    pool = lambda s: begin + s * tool.SECTOR                                   # noqa: E731
    old = lambda s: tool.reads.sector(salt, 3, s)                              # noqa: E731
    free = next(s for s in range(9000, n) if s not in set(tool.prepared(new, n)))
    for name, where, value, want in (
            ("the table", 0, b"x", "no write goes there"),
            ("the first partition", 5 * tool.MIB, b"x", "no write goes there"),
            ("the second", begin - tool.SECTOR * 4, b"x", "no write goes there"),
            ("a hole in the third", pool(free), b"x", "no write goes there"),
            ("behind the last place", size - tool.SECTOR * 9, b"\0", "no write goes there"),
            ("beside a place", pool(8 + 8), b"\0\0\0", "no write goes there" if 16 not in tool.states(salt, new, n) else "neither old nor new"),
            ("one byte of a place", pool(2060) + 7, b"\0\0", "neither old nor new"),
            ("the card's last byte", size - 2, b"\0\0", "neither old nor new"),
            ("a place that is old again", pool(2060), old(2060), "writes 1 to 2 are there"),
            ("two in one", pool(2060), old(2060) + old(2061), "of write 3 there are")):
        good, said = look("right", [(where, value)])
        if good or not any(want in s for s in said):
            bad.append(f"{name}: {said}")
    with tempfile.TemporaryDirectory(dir=cards) as d:
        bad += made_or_not(tool, pathlib.Path(d))
    for wrong in (b"2=0" + b"%d" % 16381, b"2=4294967295"):
        try:
            tool.told(re.sub(rb"2=\d+", wrong, line))
            bad.append(f"a line that no card has: {wrong}")
        except ValueError:
            pass
    good, said = look("right", [(pool(2060), old(2060))])
    if not any("AND OF LATER ONES" in s for s in said):
        bad.append(f"a hole among the writes: {said}")
    # The old bytes are where they have to be, and no more.
    laid = {s for at, length in listed for s in range(max(0, at // 512 - 8), min(n, (at + length + 511) // 512 + 8))}
    with (cards / "before").open("rb") as f:
        for s in sorted(laid | {free}):
            f.seek(pool(s))
            if f.read(512) != (old(s) if s in laid else bytes(512)):
                bad.append(f"sector {s} is not prepared")
                break
    return "; ".join(bad)


def main() -> int:
    logs, mutants = hostc.arguments(__doc__, "rustc")
    text, tool = (SOURCE / "write.rs").read_text(), MAKER.read_text()
    if twice := FAULTS.keys() & JUDGE.keys():
        print(f"FAIL: these names stand for two faults: {twice}")
        return 1
    for source, faults in ((text, FAULTS), (tool, JUDGE)):
        if lost := [n for n, f in faults.items() if any(source.count(old) != 1 for old in f[::2])]:
            print(f"FAIL: these faults do not find their text once: {lost}")
            return 1
    cards = logs / "cards"
    made(load(MAKER), cards)
    if why := rustc(SOURCE, logs / "board-write"):
        print(f"FAIL: it does not compile\n{why}")
        return 1
    passed, red = run(logs / "board-write", cards)
    if passed != TESTS:
        print(f"FAIL board-write: {red or f'{passed} tests ran, and {TESTS} are here'}\n{(logs / 'board-write.txt').read_text()[-3000:]}")
        return 1
    if why := judged(load(MAKER), cards):
        print(f"FAIL board-write-card: {why}")
        return 1

    broken: list[str] = []

    def planted(source: str, fault) -> str:
        for old, new in zip(fault[::2], fault[1::2]):
            source = source.replace(old, new)
        return source

    def plant(name: str) -> str:
        there = logs / name
        if name in JUDGE:
            there.mkdir()
            shutil.copy(READS, there)
            (there / MAKER.name).write_text(planted(tool, JUDGE[name]))
            try:
                # Of the cards that the good program left, or of cards that this maker makes.
                try:
                    wrong = judged(load(there / MAKER.name), cards)
                except TypeError as e:
                    return f"it breaks: {e}"
                if not wrong:
                    made(load(there / MAKER.name), there / "cards")
                    wrong = run(logs / "board-write", there / "cards")[1]
                return wrong
            finally:
                shutil.rmtree(there / "cards", ignore_errors=True)
        shutil.copytree(SOURCE, there)
        (there / "write.rs").write_text(planted(text, FAULTS[name]))
        if why := rustc(there, logs / f"{name}.exe"):
            broken.append(name)
            print(f"{name} does not compile\n{why}", flush=True)
            return ""
        made(load(MAKER), there / "cards")
        try:
            return run(logs / f"{name}.exe", there / "cards")[1] or judged(load(MAKER), there / "cards")
        finally:
            shutil.rmtree(there / "cards")

    unseen, every = [], [*FAULTS, *JUDGE]
    if mutants:
        with concurrent.futures.ThreadPoolExecutor(min(3, os.cpu_count() or 1)) as pool:
            for name, seen in zip(every, pool.map(plant, every)):
                print(f"{'seen' if seen else 'NOT SEEN'} {name}: {seen[:200]}", flush=True)
                if not seen:
                    unseen.append(name)
    if unseen:
        print(f"FAIL: {len(unseen)} of {len(every)} faults are not seen: {unseen}, {len(broken)} of these do not compile: {broken}")
        return 1
    print(f"PASS: {passed} tests" + (f", {len(every)} faults seen" if mutants else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
