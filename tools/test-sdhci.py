#!/usr/bin/env python3
"""The SD card behind an SDHCI controller (usr/lib/sdhci), against a controller and a card that are made up.

The crate's own tests are the program here: they run every fault of the wire and of the card at every
command. --mutants plants faults in copies of the driver, the disk and the partition table, and each has to
turn a test red. docs/BOARD-STORAGE-DESIGN.md section 8.

Needs rustc. With all faults about a minute on four processors.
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

SRC = hostc.ROOT / "usr/lib/sdhci/src"
CARD, DISK, TABLE = "card.rs", "disk.rs", "table.rs"
WAIT = "if self.wait(PRESENT, busy, 0, 100 * MS).is_err() {\n            let _ = self.reset_lines();\n"
STABLE = '        self.wait(CLOCK, CLOCK_STABLE, CLOCK_STABLE, 150 * MS).map_err(|_| Error::Controller("its clock does not settle"))?;\n'
FAULTS = {
    # Starting.
    "an_old_controller": (CARD, "self.r.get(VERSION) >> 16 & 0xff < 2", "false"),
    "no_reset": (CARD, "        self.put(CLOCK, RESET_ALL);\n", ""),
    "a_reset_without_end": (CARD, 'self.wait(CLOCK, RESET_ALL, 0, 100 * MS).map_err(|_| Error::Controller("it does not end its reset"))?;', ""),
    "no_power": (CARD, "POWER_3V3 | POWER_ON;", "POWER_3V3;"),
    "no_time_for_the_supply": (CARD, "        self.r.pause(5 * MS);\n", ""),
    "a_clock_too_slow": (CARD, "if !(SLOWEST..=FASTEST_INPUT).contains(&input_hz)", "if input_hz == 0 || input_hz > FASTEST_INPUT"),
    "a_clock_too_fast": (CARD, "if !(SLOWEST..=FASTEST_INPUT).contains(&input_hz)", "if input_hz < SLOWEST"),
    "the_divider_rounds_down": (CARD, "self.input_hz.div_ceil(2 * hz)", "self.input_hz / (2 * hz)"),
    "the_dividers_upper_bits": (CARD, " | (half >> 8) << 6", ""),
    "the_clock_does_not_settle": (CARD, STABLE, ""),
    "the_card_sees_the_clock_change": (CARD, "        self.put(CLOCK, before & !CLOCK_TO_CARD);\n", "        let _ = before;\n"),
    "a_short_time_for_data": (CARD, "const TIMEOUT_LONGEST: u32 = 0x0e << 16;", "const TIMEOUT_LONGEST: u32 = 0x07 << 16;"),
    "a_mute_slot_is_heard": (CARD, "if slot == Slot::Tells { !0 }", "if true { !0 }"),
    "a_slot_that_tells_is_not": (CARD, "if slot == Slot::Tells { !0 }", "if false { !0 }"),
    "writes_too_close": (CARD, "self.r.pause(4 * round);", "self.r.pause(round);"),
    "one_cmd8": (CARD, "                Err(_) => {}\n            }\n        }\n        if !seen", "                Err(_) => break,\n            }\n        }\n        if !seen"),
    "any_voltage": (CARD, "Ok(a) if a[0] & 0xfff == 0x1aa", "Ok(a) if a[0] & 0xff == 0xaa"),
    "an_old_card_is_no_card": (CARD, "                Ok(_) => Err(Error::Unfit(\"a card of the first", "                Ok(_) if false => Err(Error::Unfit(\"a card of the first",
                               "                Err(_) => Err(Error::NoCard),", "                _ => Err(Error::NoCard),"),
    "1v8_is_asked_for": (CARD, "0x40ff_8000", "0x41ff_8000"),
    "small_cards_only": (CARD, "0x40ff_8000", "0x00ff_8000"),
    "it_waits_for_ever": (CARD, '            if late {\n                return Err(Error::Unfit("the card does not get up"));\n            }\n', ""),
    "a_small_card": (CARD, "if ocr >> 30 & 1 == 0", "if false"),
    "an_address_with_an_error": (CARD, "if a & 0xe000 != 0", "if false"),
    "the_address_of_nobody": (CARD, "            if self.address != 0 {\n                break;\n            }\n", "            break;\n"),
    "another_form": (CARD, "if bits(&csd, 127, 126) != 1", "if false"),
    "one_kilobyte_less": (CARD, "(bits(&csd, 69, 48) as u64 + 1) * 1024", "bits(&csd, 69, 48) as u64 * 1024"),
    "its_size_wraps": (CARD, "(bits(&csd, 69, 48) as u64 + 1) * 1024", "((bits(&csd, 69, 48) + 1) << 10) as u64"),
    "protected_for_now": (CARD, "bits(&csd, 13, 12) != 0", "bits(&csd, 13, 13) != 0"),
    "protected_for_ever": (CARD, "bits(&csd, 13, 12) != 0", "bits(&csd, 12, 12) != 0"),
    "a_locked_card": (CARD, "if a & LOCKED != 0", "if false"),
    "selected_and_not_ready": (CARD, "        self.ready()\n    }\n\n    /// Four lines", "        Ok(())\n    }\n\n    /// Four lines"),
    "the_pull_up_stays": (CARD, "self.command(42, 0,", "self.command(42, 1,"),
    "four_lines_that_are_not_there": (CARD, "if scr[1] & 4 != 0", "if true"),
    "four_lines_for_one_side": (CARD, "            self.control |= FOUR_LINES;\n", ""),
    "four_lines_untried": (CARD, '            self.reads_as(&before, "four lines read other bytes than one")?;\n', ""),
    "high_speed_that_is_not_there": (CARD, "if now[16] & 0xf == 1", "if true"),
    "high_speed_for_one_side": (CARD, "                self.control |= HIGH_SPEED;\n", ""),
    "high_speed_untried": (CARD, '                self.reads_as(&before, "High Speed reads other bytes than 25 MHz")?;\n', ""),
    "the_first_sector_is_not_compared": (CARD, "if now != *before", "if false"),
    # One command.
    "the_lines_are_not_waited_for": (CARD, WAIT, "if false {\n            let _ = self.reset_lines();\n"),
    "stuck_lines_stay": (CARD, WAIT, "if self.wait(PRESENT, busy, 0, 100 * MS).is_err() {\n"),
    "what_the_last_one_left": (CARD, "        self.put(STATUS, !TAKEN_OUT);\n        self.status()?;\n", "        self.status()?;\n"),
    "nobody_ends_several": (CARD, "word |= SEVERAL | AUTO_CMD12;", "word |= SEVERAL;"),
    "an_end_that_is_not_marked": (CARD, "            word |= ABORT;\n", ""),
    "errors_of_the_controller": (CARD, "if errors != 0 || (late", "if (late"),
    "no_end_to_a_wait": (CARD, "errors != 0 || (late && status & bit == 0)", "errors != 0"),
    "an_event_counts_twice": (CARD, "                self.put(STATUS, bit);\n", ""),
    "lines_that_are_not_freed": (CARD, "        let _ = self.reset_lines();\n        let said", "        let said"),
    "late_and_over_is_an_error": (CARD, "if status & TRANSFER_DONE != 0 { !DATA_LATE } else { !0 }", "!0"),
    "over_forgives_all": (CARD, "if status & TRANSFER_DONE != 0 { !DATA_LATE } else { !0 }", "if status & TRANSFER_DONE != 0 { 0 } else { !0 }"),
    "late_is_no_error": (CARD, "if status & TRANSFER_DONE != 0 { !DATA_LATE } else { !0 }", "!DATA_LATE"),
    "an_answer_beside_an_error": (CARD, "            answer = self.r.get(ANSWER);\n", ""),
    "a_spoiled_answer_is_believed": (CARD, "status & (COMMAND_DONE | NO_ANSWER) == COMMAND_DONE", "status & COMMAND_DONE != 0"),
    "the_end_beside_an_error": (CARD, "                answer |= now;\n", "                let _ = now;\n"),
    "an_older_end_is_believed": (CARD, "if now != before && ", "if before != !now && "),
    "an_answer_is_not_read": (CARD, "if matches!(answer, Answer::Status | Answer::Busy) && a[0] & CARD_ERRORS != 0", "if false"),
    "busy_is_not_waited_for": (CARD, "Data::None if answer == Answer::Busy => self.done(&asked, TRANSFER_DONE, PROGRAM)?,\n", ""),
    # Reading and writing.
    "the_end_of_several_is_not_read": (CARD, "if answer & CARD_ERRORS & !forgive != 0", "if false"),
    "out_of_range_is_always_forgiven": (CARD, "if last { OUT_OF_RANGE } else { 0 }", "OUT_OF_RANGE"),
    "out_of_range_is_never_forgiven": (CARD, "if last { OUT_OF_RANGE } else { 0 }", "0"),
    "a_write_out_of_range": (CARD, "self.stopped(index, n, 0)?;", "self.stopped(index, n, OUT_OF_RANGE)?;"),
    "over_before_it_is_programmed": (CARD, "        self.stopped(index, n, 0)?;\n        self.ready()\n", "        self.stopped(index, n, 0)\n"),
    "programming_is_ready": (CARD, "if a & READY != 0 && state(a) == TRANSFER {", "if a & READY != 0 {"),
    "programmed_is_ready": (CARD, "if a & READY != 0 && state(a) == TRANSFER {", "if state(a) == TRANSFER {"),
    "a_long_read_begins_anew": (CARD, "let at = at + (i * MOST) as u64;\n            self.tried", "self.tried"),
    "a_long_write_begins_anew": (CARD, "let at = at + (i * MOST) as u64;\n            self.lasting", "self.lasting"),
    "past_the_end": (CARD, "n > self.sectors - at", "n > self.sectors"),
    "far_past_the_end": (CARD, "at > self.sectors || ", ""),
    "half_a_sector": (CARD, "bytes % SECTOR != 0 || ", ""),
    "a_protected_card_is_written": (CARD, "        if self.read_only {\n            return Err(Error::Argument);\n        }\n", ""),
    # What went wrong, and whose word it is.
    "the_wires_word_is_the_cards": (CARD, "if answer & CARD_ERRORS & !WIRE_ERRORS != 0)", "if answer & CARD_ERRORS != 0)"),
    "the_cards_word_is_the_wires": (CARD, "if answer & CARD_ERRORS & !WIRE_ERRORS != 0)", "if answer & !*answer != 0)"),
    "a_write_over_the_cards_word": (CARD, "if left == 0 || (!reading && e.of_the_card())", "if left == 0"),
    "a_read_is_not_tried_again": (CARD, "(!reading && e.of_the_card())", "e.of_the_card()"),
    "nothing_is_tried_again": (CARD, "const TRIES: u32 = 3;", "const TRIES: u32 = 1;"),
    "tried_for_ever": (CARD, "if left == 0 || (", "if ("),
    "the_way_back_is_deaf": (CARD, "return Ok(told)", "return Ok(0)"),
    "the_way_back_is_not_asked": (CARD, "if !e.of_the_card() && meanwhile.of_the_card()", "if false && meanwhile.of_the_card()"),
    "the_way_back_hears_the_last_word": (CARD, "            told |= a;\n", "            told = a;\n"),
    "the_word_at_the_abort": (CARD, "                        told |= answer;\n", "                        let _ = answer;\n"),
    "no_abort": (CARD, "SENDING | RECEIVING => {", "SENDING | RECEIVING if false => {"),
    "the_way_back_does_not_wait": (CARD, "TRANSFER if a & READY != 0 => return", "TRANSFER | PROGRAMMING => return"),
    "the_way_back_has_no_end": (CARD, "            if late {\n                break;\n            }\n        }\n        self.gone = true;", "            let _ = late;\n        }\n        self.gone = true;"),
    "started_anew_is_waited_for": (CARD, "                _ => break,\n", "                _ => self.r.pause(100 * US),\n"),
    "a_lost_write_is_forgotten": (CARD, "        self.lost.get_or_insert(e);\n", ""),
    "settle_does_not_look_back": (CARD, "        if let Some(e) = self.lost {\n            return Err(e);\n        }\n", ""),
    "a_write_is_not_noted": (CARD, "self.lasting(|c| c.write_once(at, part))?;", "self.tried(false, |c| c.write_once(at, part))?;"),
    "a_settle_is_not_noted": (CARD, "self.lasting(|c| c.ready())", "self.tried(false, |c| c.ready())"),
    "settle_asks_nobody": (CARD, "self.lasting(|c| c.ready())", "Ok(())"),
    # A card that is not there any more.
    "gone_and_asked_again": (CARD, "        self.gone = true;\n        Err(Error::Gone)\n", "        Err(Error::Gone)\n"),
    "out_is_not_seen": (CARD, "if status & TAKEN_OUT != 0 {", "if false {"),
    "out_is_wiped_at_a_command": (CARD, "        self.put(STATUS, !TAKEN_OUT);\n        self.status()?;\n", "        self.put(STATUS, !0);\n        self.status()?;\n"),
    "out_is_seen_after_a_command": (CARD, "        self.put(STATUS, !TAKEN_OUT);\n        self.status()?;\n", "        self.put(STATUS, !TAKEN_OUT);\n"),
    "out_is_wiped_at_a_reset": (CARD, "        self.put(STATUS, !TAKEN_OUT);\n        Ok(())\n", "        self.put(STATUS, !0);\n        Ok(())\n"),
    # One disk of the card.
    "a_disk_that_is_read_only": (DISK, "!self.writable || ", ""),
    "a_write_past_the_disk": (DISK, "self.within(off, data.len()) != data.len()", "self.within(off, data.len()) == 0"),
    "a_read_past_the_disk": (DISK, "self.bytes().saturating_sub(off).min(len as u64) as usize", "len"),
    "an_offset_that_wraps": (DISK, "self.bytes().saturating_sub(off)", "self.bytes().wrapping_sub(off)"),
    "the_rest_of_a_sector_is_zeroed": (DISK, "                card.read(at, &mut one).map_err(|e| card.lose(e))?;\n", ""),
    "a_sector_that_could_not_be_read": (DISK, ".map_err(|e| card.lose(e))", ""),
    "the_disk_begins_at_the_card": (DISK, "(self.extent.first + off / S,", "(off / S,"),
    "whole_sectors_from_the_middle": (DISK, "            if skip == 0 && left >= SECTOR {\n                let whole = left / SECTOR * SECTOR;\n                card.write", "            if left >= SECTOR {\n                let whole = left / SECTOR * SECTOR;\n                card.write"),
    # The partition table.
    "no_signature": (TABLE, "first[510] != 0x55 || ", ""),
    "half_a_signature": (TABLE, " || first[511] != 0xaa", ""),
    "any_type": (TABLE, "if first[at + 4] != *want", "if first[at + 4] == 0"),
    "from_sector_0": (TABLE, "e.first == 0 || ", "", "let mut end = 1;", "let mut end = 0;"),
    "an_empty_entry": (TABLE, "e.count == 0 || ", ""),
    "past_the_card": (TABLE, " || e.first + e.count > sectors", ""),
    "the_sum_wraps": (TABLE, "e.first + e.count > sectors", "(e.first as u32).wrapping_add(e.count as u32) as u64 > sectors"),
    "an_overlap": (TABLE, "        if e.first < end {\n            return Err(TableError::Overlap { entry });\n        }\n", ""),
    "a_fourth_entry": (TABLE, "if last.iter().any(|b| *b != 0)", "if last[4] != 0"),
    "the_two_disks_swapped": (TABLE, "Ok([out[1], out[2]])", "Ok([out[2], out[1]])"),
}


def tests(src: pathlib.Path, exe: pathlib.Path) -> tuple[int, str]:
    """Compiles the crate with its tests and runs them. How many passed, or -1, and what was red."""
    made = subprocess.run(["rustc", "--edition", "2021", "--test", "-Awarnings", "-Copt-level=1", "-Cdebug-assertions=on", str(src / "lib.rs"), "-o", str(exe)],
                          text=True, capture_output=True)
    if made.returncode:
        sys.exit(f"FAIL: {src} does not compile\n{made.stderr[:3000]}")
    try:
        ran = subprocess.run([str(exe), "--test-threads=2"], text=True, capture_output=True, timeout=40)
    except subprocess.TimeoutExpired:
        return -1, "it does not end"
    exe.with_suffix(".txt").write_text(ran.stdout + ran.stderr)
    good = re.search(r"test result: ok\. (\d+) passed; 0 failed", ran.stdout)
    if ran.returncode == 0 and good:
        return int(good[1]), ""
    return -1, " ".join(re.findall(r"^test tests::(\w+) \.\.\. FAILED$", ran.stdout, re.M)) or f"rc {ran.returncode}"


def main() -> int:
    logs, mutants = hostc.arguments(__doc__, "rustc")
    text = {name: (SRC / name).read_text() for name in (CARD, DISK, TABLE)}
    if lost := [n for n, (file, *pairs) in FAULTS.items() if len(pairs) % 2 or any(text[file].count(old) != 1 for old in pairs[::2])]:
        print(f"FAIL: these faults do not find their text once: {lost}")
        return 1
    passed, red = tests(SRC, logs / "true")
    if passed < 20:
        print(f"FAIL: {red or f'only {passed} tests ran'}")
        return 1

    def plant(name: str) -> str:
        file, *pairs = FAULTS[name]
        home, planted = logs / name, text[file]
        shutil.copytree(SRC, home)
        for old, new in zip(pairs[::2], pairs[1::2]):
            planted = planted.replace(old, new)
        (home / file).write_text(planted)
        return tests(home, logs / f"{name}.exe")[1]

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
