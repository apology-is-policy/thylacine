#!/usr/bin/env python3
"""The SD card: its driver (usr/lib/sdhci) and its server (usr/cardfs), against a controller and a card that are made up.

The crates' own tests are the program here: they run every fault of the wire and of the card at every command,
and every message that a client may send. --mutants plants faults in copies of the sources, and each has to
turn a test of its crate red. docs/BOARD-STORAGE-DESIGN.md section 8.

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

USR = hostc.ROOT / "usr"
DRIVER, SERVER = USR / "lib/sdhci/src", USR / "cardfs/src"
CARD, DISK, TABLE = DRIVER / "card.rs", DRIVER / "disk.rs", DRIVER / "table.rs"
WIRE, FILES, BOOT = SERVER / "lib.rs", SERVER / "card.rs", SERVER / "boot.rs"
WAIT = "if self.wait(PRESENT, busy, 0, 100 * MS).is_err() {\n            let _ = self.reset_lines();\n"
STABLE = '        self.wait(CLOCK, CLOCK_STABLE, CLOCK_STABLE, 150 * MS).map_err(|_| Error::Controller("its clock does not settle"))?;\n'
# Written as a call, for that refuses a name that stands twice.
FAULTS = dict(
    # Starting.
    an_old_controller=(CARD, "self.r.get(VERSION) >> 16 & 0xff < 2", "false"),
    no_reset=(CARD, "        self.put(CLOCK, RESET_ALL);\n", ""),
    a_reset_without_end=(CARD, 'self.wait(CLOCK, RESET_ALL, 0, 100 * MS).map_err(|_| Error::Controller("it does not end its reset"))?;', ""),
    no_power=(CARD, "POWER_3V3 | POWER_ON;", "POWER_3V3;"),
    the_voltage_with_the_power=(CARD, "        self.put(CONTROL, POWER_3V3);\n", ""),
    no_time_after_cmd0=(CARD, "            self.r.pause(MS);\n", ""),
    no_time_for_the_supply=(CARD, "        self.r.pause(5 * MS);\n", ""),
    a_clock_too_slow=(CARD, " && self.is_quick_enough(SLOW)", ""),
    a_clock_too_slow_as_it_comes=(CARD, "(2 * self.halves(hz) as u64).max(1)", "(2 * self.halves(hz) as u64)"),
    a_clock_too_slow_behind_the_identification=(CARD, " && self.is_quick_enough(USUAL)", ""),
    a_clock_too_fast=(CARD, " && self.halves(SLOW) <= MOST_HALVES", ""),
    bounds_that_are_none=(CARD, "self.least <= self.most && ", ""),
    the_divider_is_for_the_least=(CARD, "most.div_ceil(2 * hz)", "self.least.div_ceil(2 * hz)"),
    the_pair_bounds_all=(CARD, "if hz == SLOW { self.most } else { self.never_above }", "self.most"),
    an_unknown_card_is_divided_for_a_jump=(CARD, "if hz == SLOW { self.most } else { self.never_above }", "self.never_above"),
    a_jump_below_the_pair=(CARD, "self.most <= self.never_above && ", ""),
    the_divider_rounds_down=(CARD, "most.div_ceil(2 * hz)", "most / (2 * hz)"),
    a_clock_said_to_be_slower=(CARD, "self.input.most_for(hz).div_ceil(divider)", "self.input.most_for(hz) / divider"),
    the_pairs_clock_is_told=(CARD, "self.input.most_for(hz).div_ceil(divider)", "self.input.most.div_ceil(divider)"),
    the_least_clock_is_told=(CARD, "        (self.hz.1,", "        (self.hz.0,"),
    the_dividers_upper_bits=(CARD, " | (half >> 8) << 6", ""),
    the_clock_does_not_settle=(CARD, STABLE, ""),
    the_card_sees_the_clock_change=(CARD, "        self.put(CLOCK, before & !CLOCK_TO_CARD);\n", "        let _ = before;\n"),
    a_short_time_for_data=(CARD, "const TIMEOUT_LONGEST: u32 = 0x0e << 16;", "const TIMEOUT_LONGEST: u32 = 0x07 << 16;"),
    a_mute_slot_is_heard=(CARD, "if slot == Slot::Tells { !0 }", "if true { !0 }"),
    a_slot_that_tells_is_not=(CARD, "if slot == Slot::Tells { !0 }", "if false { !0 }"),
    writes_too_close=(CARD, "const APART: u64 = 4 *", "const APART: u64 = 1 *"),
    writes_too_close_at_the_least=(CARD, "if self.hz.0 <= SLOW {", "if self.hz.1 <= SLOW {"),
    writes_too_close_when_the_input_falls=(CARD, "if self.input.never_above > self.input.most { 0 } else { self.input.least / divider }", "self.input.least / divider"),
    one_cmd8=(CARD, "                Err(e) => lost = Some(e),\n", "                Err(e) => {\n                    lost = Some(e);\n                    break;\n                }\n"),
    any_voltage_of_the_card=(CARD, "Ok(a) if a[0] & 0xfff == 0x1aa", "Ok(a) if a[0] & 0xff == 0xaa"),
    an_old_card_is_no_card=(CARD, "                Ok(_) => Err(Error::Unfit(\"a card of the first", "                Ok(_) if false => Err(Error::Unfit(\"a card of the first",
                               "                Err(_) => Err(Error::NoCard),", "                _ => Err(Error::NoCard),"),
    low_voltage_is_asked_for=(CARD, "0x40ff_8000", "0x41ff_8000"),
    small_cards_only=(CARD, "0x40ff_8000", "0x00ff_8000"),
    it_waits_for_ever=(CARD, '            if late {\n                return Err(Error::Unfit("the card does not get up"));\n            }\n', ""),
    a_small_card=(CARD, "if ocr >> 30 & 1 == 0", "if false"),
    an_address_with_an_error=(CARD, "if a & 0xe000 != 0", "if false"),
    an_address_with_the_last_error=(CARD, "if a & 0xe000 != 0", "if a & 0xc000 != 0"),
    an_address_with_the_middle_error=(CARD, "if a & 0xe000 != 0", "if a & 0xa000 != 0"),
    an_address_with_the_first_error=(CARD, "if a & 0xe000 != 0", "if a & 0x6000 != 0"),
    the_address_of_nobody=(CARD, "            if self.address != 0 {\n                break;\n            }\n", "            break;\n"),
    another_form=(CARD, "if bits(&csd, 127, 126) != 1", "if false"),
    one_kilobyte_less=(CARD, "(bits(&csd, 69, 48) as u64 + 1) * 1024", "bits(&csd, 69, 48) as u64 * 1024"),
    its_size_wraps=(CARD, "(bits(&csd, 69, 48) as u64 + 1) * 1024", "((bits(&csd, 69, 48) + 1) << 10) as u64"),
    protected_for_now=(CARD, "bits(&csd, 13, 12) != 0", "bits(&csd, 13, 13) != 0"),
    protected_for_ever=(CARD, "bits(&csd, 13, 12) != 0", "bits(&csd, 12, 12) != 0"),
    a_locked_card=(CARD, "if a & LOCKED != 0", "if false"),
    selected_and_not_ready=(CARD, "        self.ready(PROGRAM)\n    }\n\n    /// Whether the card names", "        Ok(())\n    }\n\n    /// Whether the card names"),
    # At which voltage its signals are.
    nobody_asks_for_the_voltage=(CARD, "        self.level()?;\n        self.clock(USUAL)?;\n", "        self.modes = FIRST_MODE | FAST_MODE;\n        self.clock(USUAL)?;\n"),
    the_voltage_behind_the_clock=(CARD, "        self.level()?;\n        self.clock(USUAL)?;\n", "        self.clock(USUAL)?;\n        self.level()?;\n"),
    a_mode_of_1v8_is_no_matter=(CARD, "if modes & !FAST_MODE == FIRST_MODE {", "if modes & !FAST_MODE & !AT_1V8 == FIRST_MODE {"),
    a_mode_that_nobody_knows=(CARD, "if modes & !FAST_MODE == FIRST_MODE {", "if modes & (FIRST_MODE | AT_1V8) == FIRST_MODE {"),
    no_mode_at_all=(CARD, "if modes & !FAST_MODE == FIRST_MODE {", "if modes & !FAST_MODE == FIRST_MODE || modes == 0 {"),
    the_question_is_a_switch=(CARD, "self.command(6, 0x00ff_fff1,", "self.command(6, 0x80ff_fff1,"),
    half_of_the_first_mode=(CARD, "if modes & !FAST_MODE == FIRST_MODE {", "if modes as u8 & !FAST_MODE as u8 == FIRST_MODE as u8 {"),
    the_modes_either_way_round=(CARD, "if modes & !FAST_MODE == FIRST_MODE {", "if modes & !FAST_MODE == FIRST_MODE || modes.swap_bytes() & !FAST_MODE == FIRST_MODE {"),
    a_mode_of_1v8_is_called_no_answer=(CARD, "const AT_1V8: u16 = 7 << 2;", "const AT_1V8: u16 = 3 << 2;"),
    the_clock_runs_on=(CARD, "        if taken.is_err() {\n", "        if false {\n"),
    the_clock_runs_on_behind_the_first_sector=(CARD, "            c.no_clock();\n            return Err(e);\n", "            return Err(e);\n"),
    the_clock_runs_on_before_the_question=(CARD, "        if taken.is_err() {\n", "        if taken.is_err() && !matches!(taken, Err(Error::NoCard | Error::Unfit(_) | Error::Command { .. })) {\n"),
    a_second_start_without_a_word=(CARD, "            Error::Command { status: word, .. } => Error::Level {", "            Error::Command { status: word, .. } if false => Error::Level {"),
    a_second_start_behind_an_error_of_the_card=(CARD, "            Error::Card { answer: word, .. } => Error::Level {", "            Error::Card { answer: word, .. } if false => Error::Level {"),
    a_question_that_never_went_out_ends_the_start=(CARD, "            other => other,\n", "            other => { let _ = other; Error::Level { why: \"\", word: 0 } }\n"),
    whose_word_it_is=(CARD, "Error::Command { status: word, .. } => Error::Level { why: \"the card did not say at which voltage its signals are, and the controller's status is\", word }", "Error::Command { status: word, .. } => Error::Level { why: \"asked at which voltage its signals are the card says that something is wrong, and its answer is\", word }"),
    still_at_1v8_behind_a_good_word=(CARD, "        let modes = u16::from_be_bytes([answer[12], answer[13]]);\n", "        let modes = modes_in(u16::from_be_bytes([answer[12], answer[13]]))?;\n"),
    the_modes_are_not_kept=(CARD, "        self.modes = self.same_modes(&now)?;\n", "        self.same_modes(&now)?;\n        self.modes = FIRST_MODE | FAST_MODE;\n"),
    other_modes_later=(CARD, "            self.same_modes(&now)?;\n            if now", "            if now"),
    other_modes_in_the_second_try=(CARD, "        let taken = self.take(pace);\n", "        self.modes = 0;\n        let taken = self.take(pace);\n"),
    what_to_do_is_not_said=(CARD, " The card gets no clock any more. Switch the machine off, take the card out and put it back: a restart is not enough. If it says so again, use another card\"", "\""),
    a_1v8_that_cannot_be=(CARD, "modes & !FAST_MODE & !AT_1V8 == FIRST_MODE {\n        Err", "modes & AT_1V8 != 0 {\n        Err"),
    the_modes_are_not_told=(FILES, "        say(format_args!(\"the card names no bus mode of 1.8 V ({:04x})\", self.card.modes()));\n", ""),
    the_pull_up_stays=(CARD, "self.command(42, 0,", "self.command(42, 1,"),
    four_lines_that_are_not_there=(CARD, "if four_lines {", "if true {"),
    four_lines_for_one_side=(CARD, "            self.control |= FOUR_LINES;\n", ""),
    four_lines_untried=(CARD, '            self.reads_as(&before, "four lines read other bytes than one")?;\n', ""),
    high_speed_that_is_not_there=(CARD, "if now[16] & 0xf == 1", "if true"),
    high_speed_for_one_side=(CARD, "                self.control |= HIGH_SPEED;\n", ""),
    high_speed_untried=(CARD, '                self.reads_as(&before, "High Speed reads other bytes than 25 MHz")?;\n', ""),
    the_first_sector_is_not_compared=(CARD, "if now != *before", "if false"),
    no_second_start=(CARD, "                c.begin(slot, Pace::Careful).map_err(|second| if c.r.now() >= end { e } else { second })?;\n", "                return Err(e);\n"),
    a_second_start_as_fast_as_the_first=(CARD, "c.begin(slot, Pace::Careful).map_err", "c.begin(slot, Pace::Best).map_err"),
    an_answer_is_waited_for_too_long=(CARD, "const ANSWER_TIME: u64 = 250 * MS;", "const ANSWER_TIME: u64 = 1_000 * MS;"),
    a_second_start_without_a_reason=(CARD, "                c.held_back = Some(e);\n", "                let _ = e;\n"),
    a_second_start_after_every_error=(CARD, "Err(e @ (Error::Command { .. } | Error::Card { .. } | Error::Controller(_))) if", "Err(e) if"),
    a_second_start_after_a_careful_one=(CARD, " if pace == Pace::Best && c.may", " if c.may"),
    woken_anew_behind_a_jump=(CARD, "!self.known || self.input.never_above == self.input.most", "true"),
    never_woken_anew_where_it_may_jump=(CARD, "!self.known || self.input", "self.input"),
    never_woken_anew_by_the_pair=(CARD, " || self.input.never_above == self.input.most\n", "\n"),
    known_with_high_speed_only=(CARD, "self.known |= hz != SLOW;", "self.known |= hz > USUAL;"),
    known_when_the_clock_has_settled=(CARD, "        self.known |= hz != SLOW;\n", "", "        let divider = (2 * half).max(1);\n", "        self.known |= hz != SLOW;\n        let divider = (2 * half).max(1);\n"),
    known_when_it_is_woken=(CARD, "self.known |= hz != SLOW;", "self.known = true;"),
    writes_too_close_with_the_clock_off=(CARD, "        self.hz = (0, 0); // it is off now\n", ""),
    # One command.
    the_lines_are_not_waited_for=(CARD, WAIT, "if false {\n            let _ = self.reset_lines();\n"),
    stuck_lines_stay=(CARD, WAIT, "if self.wait(PRESENT, busy, 0, 100 * MS).is_err() {\n"),
    what_the_last_one_left=(CARD, "        self.put(STATUS, !TAKEN_OUT);\n        self.status()?;\n", "        self.status()?;\n"),
    nobody_ends_a_long_read=(CARD, "{ AUTO_CMD12 } else { 0 }", "{ 0 } else { 0 }"),
    the_controller_ends_a_long_write=(CARD, "{ AUTO_CMD12 } else { 0 }", "{ AUTO_CMD12 } else { AUTO_CMD12 }", "            self.command(12, 0, Answer::Busy, Data::None)?;\n", ""),
    nobody_ends_a_long_write=(CARD, "            self.command(12, 0, Answer::Busy, Data::None)?;\n", ""),
    an_end_that_is_not_marked=(CARD, "            word |= ABORT;\n", ""),
    errors_of_the_controller=(CARD, "if errors != 0 || (late", "if (late"),
    no_end_to_a_wait=(CARD, "errors != 0 || (late && status & bit == 0)", "errors != 0"),
    what_is_there_and_late=(CARD, "errors != 0 || (late && status & bit == 0)", "errors != 0 || late"),
    a_block_to_read_is_waited_for_too_long=(CARD, "self.done(asked, THERE_TO_READ, FETCH)?;", "self.done(asked, THERE_TO_READ, PROGRAM)?;"),
    a_block_to_write_is_waited_for_too_long=(CARD, "self.done(asked, ROOM_TO_WRITE, PROGRAM)?;", "self.done(asked, ROOM_TO_WRITE, 2 * PROGRAM)?;"),
    both_lines_at_once=(CARD, "for line in [RESET_COMMAND, RESET_DATA] {", "for line in [RESET_COMMAND | RESET_DATA] {"),
    the_command_line_alone=(CARD, "for line in [RESET_COMMAND, RESET_DATA] {", "for line in [RESET_COMMAND] {"),
    the_data_lines_alone=(CARD, "for line in [RESET_COMMAND, RESET_DATA] {", "for line in [RESET_DATA] {"),
    lines_that_are_never_free=(CARD, "        if self.reset_lines().is_err() {\n            misses = TRIES;\n        }\n", "        let _ = self.reset_lines();\n"),
    an_event_counts_twice=(CARD, "                self.put(STATUS, bit);\n", ""),
    lines_that_are_not_freed=(CARD, "        let _ = self.reset_lines();\n        let said", "        let said"),
    late_and_over_is_an_error=(CARD, "if status & TRANSFER_DONE != 0 { !DATA_LATE } else { !0 }", "!0"),
    over_forgives_all=(CARD, "if status & TRANSFER_DONE != 0 { !DATA_LATE } else { !0 }", "if status & TRANSFER_DONE != 0 { 0 } else { !0 }"),
    late_is_no_error=(CARD, "if status & TRANSFER_DONE != 0 { !DATA_LATE } else { !0 }", "!DATA_LATE"),
    an_answer_beside_an_error=(CARD, "            answer = self.r.get(ANSWER) & !self.excused_at(asked.index);\n", ""),
    a_spoiled_answer_is_believed=(CARD, "status & (COMMAND_DONE | NO_ANSWER) == COMMAND_DONE", "status & COMMAND_DONE != 0"),
    an_answer_is_not_read=(CARD, "if matches!(answer, Answer::Status | Answer::Busy) && a[0] & CARD_ERRORS & !self.excused_at(index) != 0", "if false"),
    busy_is_not_waited_for=(CARD, "Data::None if answer == Answer::Busy => self.done(asked, TRANSFER_DONE, PROGRAM)?,\n", ""),
    # Reading and writing.
    the_end_of_a_long_read_is_not_read=(CARD, "if state(answer) == SENDING && answer & CARD_ERRORS & !self.excused != 0", "if false"),
    whatever_stands_there_is_an_answer=(CARD, "if state(answer) == SENDING && ", "if "),
    out_of_range_is_always_forgiven=(CARD, "== self.sectors { OUT_OF_RANGE } else { 0 }", "== self.sectors { OUT_OF_RANGE } else { OUT_OF_RANGE }"),
    out_of_range_is_never_forgiven=(CARD, "== self.sectors { OUT_OF_RANGE } else { 0 }", "== self.sectors { 0 } else { 0 }"),
    out_of_range_is_forgiven_at_the_command=(CARD, "if matches!(index, 12 | 13) { self.excused } else { 0 }", "self.excused"),
    out_of_range_is_not_forgiven_at_the_status=(CARD, "if matches!(index, 12 | 13)", "if matches!(index, 12)"),
    out_of_range_is_not_forgiven_on_the_way_back=(CARD, "return Ok(told & !self.excused)", "return Ok(told)"),
    out_of_range_is_not_forgiven_beside_an_error=(CARD, "self.r.get(ANSWER) & !self.excused_at(asked.index);", "self.r.get(ANSWER);"),
    an_excuse_for_the_next_request=(CARD, "        self.excused = 0;\n", ""),
    fewer_errors=(CARD, "const CARD_ERRORS: u32 = 0xfdf9_a008;", "const CARD_ERRORS: u32 = 0x84e8_0008;"),
    more_errors=(CARD, "const CARD_ERRORS: u32 = 0xfdf9_a008;", "const CARD_ERRORS: u32 = 0xfffb_a008;"),
    over_before_it_is_programmed=(CARD, "        self.ready(PROGRAM)\n    }\n\n    /// Waits until", "        Ok(())\n    }\n\n    /// Waits until"),
    programming_is_ready=(CARD, "if a & READY != 0 && state(a) == TRANSFER {", "if a & READY != 0 {"),
    programmed_is_ready=(CARD, "if a & READY != 0 && state(a) == TRANSFER {", "if state(a) == TRANSFER {"),
    a_long_read_begins_anew=(CARD, "let at = at + (i * MOST) as u64;\n                c.excuse(at, part.len());\n                c.tried", "c.excuse(at, part.len());\n                c.tried"),
    a_long_write_begins_anew=(CARD, "let at = at + (i * MOST) as u64;\n                c.excuse(at, part.len());\n                c.lasting", "c.excuse(at, part.len());\n                c.lasting"),
    past_the_end=(CARD, "n > self.sectors - at", "n > self.sectors"),
    far_past_the_end=(CARD, "at > self.sectors || ", ""),
    half_a_sector=(CARD, "bytes % SECTOR != 0 || ", ""),
    a_protected_card_is_written=(CARD, "        if self.read_only {\n            return Err(self.lose(Error::ReadOnly));\n        }\n", ""),
    a_refused_write_is_forgotten=(CARD, "return Err(self.lose(Error::ReadOnly));", "return Err(Error::ReadOnly);"),
    # What went wrong, and whose word it is.
    the_wires_word_is_the_cards=(CARD, "if answer & CARD_ERRORS & !WIRE_ERRORS != 0)", "if answer & CARD_ERRORS != 0)"),
    the_cards_word_is_the_wires=(CARD, "if answer & CARD_ERRORS & !WIRE_ERRORS != 0)", "if answer & !*answer != 0)"),
    a_write_over_the_cards_word=(CARD, " || (!reading && e.of_the_card())", ""),
    a_read_is_not_tried_again=(CARD, "(!reading && e.of_the_card())", "e.of_the_card()"),
    nothing_is_tried_again=(CARD, "const TRIES: u32 = 3;", "const TRIES: u32 = 1;"),
    tried_for_ever=(CARD, "if left == 0 || self.r.now()", "if self.r.now()"),
    tried_again_when_the_time_is_over=(CARD, "if left == 0 || self.r.now() >= self.over ||", "if left == 0 ||"),
    a_request_without_an_end=(CARD, "        self.within(REQUEST, what)\n", "        what(self)\n"),
    a_request_that_ends_for_its_pieces_alone=(DISK, "card.request(|card| self.write_in_time(card, off, data))", "self.write_in_time(card, off, data)"),
    a_read_that_ends_for_its_pieces_alone=(DISK, "card.request(|card| self.read_in_time(card, off, buf))", "self.read_in_time(card, off, buf)"),
    the_time_of_the_last_request=(CARD, "        self.over = before;\n        done\n", "        done\n"),
    the_longer_of_two_ends=(CARD, "self.over = before.min(self.r.now().saturating_add(ns));", "self.over = self.r.now().saturating_add(ns);"),
    a_wait_that_outlives_its_request=(CARD, "let end = (self.r.now() + ns).min(self.until);", "let end = self.r.now() + ns;"),
    the_way_back_ends_with_the_request=(CARD, "            self.until = self.back;\n", ""),
    nobody_counts_what_was_done_again=(CARD, "self.repeated = Some((self.repeated.map_or(0, |r| r.0).saturating_add(1), e));", ""),
    a_read_ended_from_here_is_not_counted=(CARD, "                helped = Some(Error::Controller(\"the controller's CMD12 did not get to the card, which went on sending\"));\n", ""),
    a_spoiled_command_behind_a_read_is_not_counted=(CARD, "if a & COM_CRC_ERROR != 0 {", "if false {"),
    a_cmd12_too_many_is_counted=(CARD, "if a & COM_CRC_ERROR != 0 {", "if a & WIRE_ERRORS != 0 {"),
    a_first_question_that_is_lost_is_not_counted=(CARD, "Err(e) => lost = Some(e),", "Err(_) => {}"),
    nobody_counts_what_failed=(CARD, "self.never_good = Some((self.never_good.map_or(0, |f| f.0).saturating_add(1), e));", "let _ = e;"),
    only_a_card_that_is_gone_has_failed=(CARD, "        if let Err(e) = done {\n", "        if let Err(e @ Error::Gone) = done {\n"),
    a_card_that_is_gone_has_not_failed=(CARD, "        if let Err(e) = done {\n", "        if let (Err(e), false) = (done, self.gone) {\n"),
    a_good_one_takes_it_back=(CARD, "        if let Err(e) = done {\n", "        if done.is_ok() {\n            self.never_good = None;\n        }\n        if let Err(e) = done {\n"),
    every_try_is_counted=(CARD, "            before = Some(e);\n", "            before = Some(e);\n            self.repeated = Some((self.repeated.map_or(0, |r| r.0) + 1, e));\n"),
    the_first_cause_is_told=(CARD, "            before = Some(e);\n", "            before = before.or(Some(e));\n"),
    cmd55_is_taken_as_done=(CARD, "if answer & APPLICATION == 0 {", "if false {"),
    nobody_knows_how_long_it_took=(CARD, "        self.took += self.r.now() - start;\n", ""),
    how_long_it_took_is_told_twice=(CARD, "core::mem::take(&mut self.took)", "self.took"),
    the_start_counts_as_a_request=(CARD, "        c.took = 0;\n", ""),
    the_way_back_is_deaf=(CARD, "return Ok(told & !self.excused)", "return Ok(0)"),
    the_way_back_is_not_asked=(CARD, "if !e.of_the_card() && meanwhile.of_the_card()", "if false && meanwhile.of_the_card()"),
    the_way_back_hears_the_last_word=(CARD, "            told |= a;\n", "            told = a;\n"),
    the_word_at_the_abort=(CARD, "                        told |= answer;\n", "                        let _ = answer;\n"),
    no_abort=(CARD, "SENDING | RECEIVING => {", "SENDING | RECEIVING if false => {"),
    the_way_back_does_not_wait=(CARD, "TRANSFER if a & READY != 0 => return", "TRANSFER | PROGRAMMING => return"),
    the_way_back_has_no_end=(CARD, "            if late {\n                break;\n            }\n        }\n        self.gone = true;", "            let _ = late;\n        }\n        self.gone = true;"),
    started_anew_is_waited_for=(CARD, "                _ => break,\n", "                _ => self.r.pause(100 * US),\n"),
    a_lost_write_is_forgotten=(CARD, "        self.lost.get_or_insert(e);\n", ""),
    settle_does_not_look_back=(CARD, "        if let Some(e) = self.lost {\n            return Err(e);\n        }\n", ""),
    a_write_is_not_noted=(CARD, "c.lasting(|c| c.write_once(at, part))?;", "c.tried(false, |c| c.write_once(at, part))?;"),
    a_settle_is_not_noted=(CARD, "c.lasting(|c| c.ready(PROGRAM))", "c.tried(false, |c| c.ready(PROGRAM))"),
    settle_asks_nobody=(CARD, "self.request(|c| c.lasting(|c| c.ready(PROGRAM)))", "Ok(())"),
    # A card that is not there any more.
    gone_and_asked_again=(CARD, "        self.gone = true;\n        Err(Error::Gone)\n", "        Err(Error::Gone)\n"),
    out_is_not_seen=(CARD, "if status & TAKEN_OUT != 0 {", "if false {"),
    out_is_wiped_at_a_command=(CARD, "        self.put(STATUS, !TAKEN_OUT);\n        self.status()?;\n", "        self.put(STATUS, !0);\n        self.status()?;\n"),
    out_is_seen_after_a_command=(CARD, "        self.put(STATUS, !TAKEN_OUT);\n        self.status()?;\n", "        self.put(STATUS, !TAKEN_OUT);\n"),
    # Its cache.
    a_cache_is_not_looked_for=(CARD, "if scr[3] & 4 != 0 && self.is_cached()?", "if false"),
    a_cache_where_there_are_no_extensions=(CARD, "if scr[3] & 4 != 0 && ", "if "),
    a_cache_is_no_matter=(CARD, "        Ok(page[0] & 1 != 0)\n", "        Ok(false)\n"),
    any_bit_is_the_cache=(CARD, "        Ok(page[0] & 1 != 0)\n", "        Ok(page[0] != 0)\n"),
    another_switch=(CARD, "const CACHE_ENABLE: u32 = 260;", "const CACHE_ENABLE: u32 = 262;"),
    another_function=(CARD, "if half(at) == 2 && ", "if half(at) != 0 && "),
    a_function_without_registers=(CARD, " && info[at + 42] != 0 {", " {"),
    the_next_function_is_not_looked_at=(CARD, "        at = half(at + 40);\n    }\n", "        break;\n    }\n"),
    functions_past_the_page=(CARD, "at < 16 || at + 48 > SECTOR", "at < 16"),
    functions_before_the_first=(CARD, "at < 16 || at + 48 > SECTOR", "at + 48 > SECTOR"),
    registers_past_their_space=(CARD, "((found & 0x1_ffff) + CACHE_ENABLE <= 0x1_ffff).then_some(found)", "Some(found)"),
    the_number_of_the_function=(CARD, "(at >> 18 & 0xf) << 27", "(at >> 18 & 0xf) << 26"),
    it_is_looked_at_for_too_long=(CARD, "const LOOK: u64 = 1_200 * MS;", "const LOOK: u64 = 12_000 * MS;"),
    it_is_looked_at_too_shortly=(CARD, "const LOOK: u64 = 1_200 * MS;", "const LOOK: u64 = 950 * MS;"),
    a_look_that_fails_is_a_no=(CARD, '                Err(Error::Controller("the card does not say whether its own cache is on"))', "                Ok(false)"),
    a_second_look_that_fails_is_a_no=(CARD, "        self.look(perf + CACHE_ENABLE, 1, &mut page)?;\n", "        if self.look(perf + CACHE_ENABLE, 1, &mut page).is_err() {\n            return Ok(false);\n        }\n"),
    each_look_for_as_long=(CARD, "self.within(LOOK, |c| {", "self.within(REQUEST, |c| {"),
    it_is_looked_at_twice=(CARD, "                self.cached = Some(on);\n", ""),
    gone_after_a_look_that_failed=(CARD, "                self.gone = false;\n                Err(", "                Err("),
    # The start's end.
    a_start_without_an_end=(CARD, "const START: u64 = 8_500 * MS;", "const START: u64 = 85_000 * MS;"),
    a_start_too_long=(CARD, "const START: u64 = 8_500 * MS;", "const START: u64 = 9_900 * MS;"),
    a_way_back_past_the_start=(CARD, "let end = (self.r.now() + PROGRAM).min(self.until);", "let end = self.r.now() + PROGRAM;"),
    getting_up_has_its_own_end=(CARD, "(self.r.now() + 2_000 * MS).min(self.until)", "self.r.now() + 2_000 * MS"),
    the_second_error_is_told=(CARD, "if c.r.now() >= end { e } else { second }", "second"),
    the_first_error_is_told=(CARD, "if c.r.now() >= end { e } else { second }", "{ let _ = second; e }"),
    gone_for_want_of_time=(CARD, "                Err(_) if self.r.now() >= self.back => break Err(e),\n", ""),
    a_start_that_goes_on=(CARD, "        (c.over, c.back, c.until) = (u64::MAX, u64::MAX, u64::MAX);\n", ""),
    another_first_sector=(CARD, "        c.first = first;\n", ""),
    held_back_is_not_told=(CARD, "            let e = if c.r.now() >= end { c.held_back.unwrap_or(e) } else { e };\n", ""),
    held_back_is_always_told=(CARD, "if c.r.now() >= end { c.held_back.unwrap_or(e) } else { e }", "c.held_back.unwrap_or(e)"),
    any_answer_can_be_late=(CARD, "Error::Card { index: 13, answer } if answer & CARD_ERRORS == 0", "Error::Card { answer, .. } if answer & CARD_ERRORS == 0"),
    # What a read leaves.
    a_read_that_looked_past_the_end=(CARD, "= OUT_OF_RANGE | WIRE_ERRORS;", "= WIRE_ERRORS;"),
    a_read_with_one_stop_too_many=(CARD, "= OUT_OF_RANGE | WIRE_ERRORS;", "= OUT_OF_RANGE;"),
    a_read_that_is_forgiven_all=(CARD, "= OUT_OF_RANGE | WIRE_ERRORS;", "= !0;"),
    forgiven_before_the_blocks_came=(CARD, "        let several = buf.len() > SECTOR;\n        self.command(if several { 18 }", "        let several = buf.len() > SECTOR;\n        self.excused = BESIDE_THE_BLOCKS;\n        self.command(if several { 18 }"),
    one_that_sends_on_is_not_stopped=(CARD, "if state(a) == SENDING && now >= start + MS {", "if false {"),
    stopped_while_the_first_stop_is_on_its_way=(CARD, "if state(a) == SENDING && now >= start + MS {", "if state(a) == SENDING {"),
    what_the_stop_says_is_dropped=(CARD, "                    Err(e) if e.of_the_card() => return Err(e),\n", ""),
    a_stop_has_to_be_answered=(CARD, "                    Err(e) if e.of_the_card() => return Err(e),\n", "                    Err(e) => return Err(e),\n"),
    a_look_is_not_asked_about=(CARD, "                c.ready(AT_ONCE)\n", "                Ok(())\n"),
    a_read_is_not_asked_about=(CARD, "        self.ready(AT_ONCE)\n", "        Ok(())\n"),
    a_read_alone_is_not_asked_about=(CARD, "        self.ready(AT_ONCE)\n", "        if several { self.ready(AT_ONCE) } else { Ok(()) }\n"),
    a_long_read_is_not_asked_about=(CARD, "        self.ready(AT_ONCE)\n", "        if several { Ok(()) } else { self.ready(AT_ONCE) }\n"),
    a_read_has_a_writes_time=(CARD, "        self.ready(AT_ONCE)\n", "        self.ready(PROGRAM)\n"),
    a_strange_state_has_a_writes_time=(CARD, "{ ns } else { AT_ONCE };", "{ ns } else { ns };"),
    one_sector_looks_past_its_end=(CARD, "if bytes > SECTOR && at +", "if at +"),
    # How long each wait is.
    busy_for_ten_times_as_long=(CARD, "self.done(asked, TRANSFER_DONE, PROGRAM)?,\n            Data::None => {}", "self.done(asked, TRANSFER_DONE, 10 * PROGRAM)?,\n            Data::None => {}"),
    the_end_of_a_write_for_ten_times_as_long=(CARD, "                self.done(asked, TRANSFER_DONE, PROGRAM)?;\n", "                self.done(asked, TRANSFER_DONE, 10 * PROGRAM)?;\n"),
    the_end_of_a_read_for_ten_times_as_long=(CARD, "self.done(asked, TRANSFER_DONE, FETCH)?;", "self.done(asked, TRANSFER_DONE, 10 * FETCH)?;"),
    a_command_for_ten_times_as_long=(CARD, "const ANSWER_TIME: u64 = 250 * MS;", "const ANSWER_TIME: u64 = 2_500 * MS;"),
    ready_for_ten_times_as_long=(CARD, "        self.ready(PROGRAM)\n    }\n\n    /// Waits until", "        self.ready(10 * PROGRAM)\n    }\n\n    /// Waits until"),
    the_way_back_for_ten_times_as_long=(CARD, "let end = (self.r.now() + PROGRAM).min(", "let end = (self.r.now() + 10 * PROGRAM).min("),
    taken_lines_for_ten_times_as_long=(CARD, "self.wait(PRESENT, busy, 0, 100 * MS)", "self.wait(PRESENT, busy, 0, 1_000 * MS)"),
    the_whole_reset_for_ten_times_as_long=(CARD, "self.wait(CLOCK, RESET_ALL, 0, 100 * MS)", "self.wait(CLOCK, RESET_ALL, 0, 1_000 * MS)"),
    the_clock_for_ten_times_as_long=(CARD, "self.wait(CLOCK, CLOCK_STABLE, CLOCK_STABLE, 150 * MS)", "self.wait(CLOCK, CLOCK_STABLE, CLOCK_STABLE, 1_500 * MS)"),
    a_reset_for_ten_times_as_long=(CARD, "self.wait(CLOCK, line, 0, 100 * MS)", "self.wait(CLOCK, line, 0, 1_000 * MS)"),
    late_is_an_error_of_the_card=(CARD, "index: 13, answer } if answer & CARD_ERRORS == 0 => write!", "index: 13, answer } if false => write!"),
    a_card_that_does_not_take_cmd55_has_an_error=(CARD, "index: 55, answer } if answer & CARD_ERRORS == 0 => write!", "index: 55, answer } if false => write!"),
    # One disk of the card.
    a_disk_that_is_read_only=(DISK, "if !self.writable {", "if false {"),
    a_write_past_the_disk=(DISK, "self.within(off, data.len()) != data.len()", "self.within(off, data.len()) == 0"),
    a_read_past_the_disk=(DISK, "self.bytes().saturating_sub(off).min(len as u64) as usize", "len"),
    an_offset_that_wraps=(DISK, "self.bytes().saturating_sub(off)", "self.bytes().wrapping_sub(off)"),
    the_rest_of_a_sector_is_zeroed=(DISK, "                card.read(at, &mut one).map_err(|e| card.lose(e))?;\n", ""),
    a_sector_that_could_not_be_read=(DISK, ".map_err(|e| card.lose(e))", ""),
    the_disk_begins_at_the_card=(DISK, "(self.extent.first + off / S,", "(off / S,"),
    whole_sectors_from_the_middle=(DISK, "            if skip == 0 && left >= SECTOR {\n                let whole = left / SECTOR * SECTOR;\n                card.write", "            if left >= SECTOR {\n                let whole = left / SECTOR * SECTOR;\n                card.write"),
    # The partition table.
    no_signature=(TABLE, "first[510] != 0x55 || ", ""),
    half_a_signature=(TABLE, " || first[511] != 0xaa", ""),
    any_type=(TABLE, "if first[at + 4] != *want", "if first[at + 4] == 0"),
    from_sector_0=(TABLE, "e.first == 0 || ", "", "let mut end = 1;", "let mut end = 0;"),
    an_empty_entry=(TABLE, "e.count == 0 || ", ""),
    past_the_card=(TABLE, " || e.first + e.count > sectors", ""),
    the_sum_wraps=(TABLE, "e.first + e.count > sectors", "(e.first as u32).wrapping_add(e.count as u32) as u64 > sectors"),
    an_overlap=(TABLE, "        if e.first < end {\n            return Err(TableError::Overlap { entry });\n        }\n", ""),
    a_fourth_entry=(TABLE, "if last.iter().any(|b| *b != 0)", "if last[4] != 0"),
    the_two_disks_swapped=(TABLE, "Ok([out[1], out[2]])", "Ok([out[2], out[1]])"),
    # The server: messages.
    a_frame_without_a_head=(WIRE, "size < P9_HDR_LEN || ", ""),
    a_frame_too_long=(WIRE, " || size > most {", " {"),
    a_length_that_lies=(WIRE, "if self.frame(msg)? != Some(msg.len())", "if self.frame(msg)?.is_none()"),
    a_length_not_asked_again=(WIRE, "if self.frame(msg)? != Some(msg.len())", "if peek_header(msg).is_ok_and(|h| h.size as usize != msg.len())"),
    before_the_version=(WIRE, "if self.msize == 0 && h.mtype != P9_TVERSION", "if false"),
    fids_outlive_the_version=(WIRE, "                self.fids = [None; 16];\n                let msize", "                let msize"),
    any_version=(WIRE, 'a.version != b"9P2000.L" || ', ""),
    a_message_without_room=(WIRE, " || msize == 0 {", " {"),
    pieces_of_sectors=(WIRE, "if whole == 0 { 0 } else { HEAD + whole }", "if whole == 0 { 0 } else { HEAD + data }"),
    sectors_and_not_pages=(WIRE, "if data >= PAGE { data / PAGE * PAGE } else", "if false { 0 } else"),
    an_authentication=(WIRE, "if a.afid != P9_NOFID", "if false"),
    more_data_than_it_says=(WIRE, "if msg.len() != HEAD + a.data.len()", "if false"),
    cached_by_the_kernel=(WIRE, "TWALKGETATTR => Err(E_NOSYS)", "TWALKGETATTR => Err(E_PERM)"),
    a_remove_leaves_the_fid=(WIRE, "                self.drop(parse_tfid_only(msg).map_err(proto)?)?;\n                Err(E_PERM)", "                Err(E_PERM)"),
    # Names and who has them open.
    another_name=(WIRE, '(Node::Root, b"2") =>', '(Node::Root, b"2" | b"1") =>'),
    the_two_names_swapped=(WIRE, 'b"2") => Node::Disk(Which::System)', 'b"2") => Node::Disk(Which::Pool)', 'b"3") => Node::Disk(Which::Pool)', 'b"3") => Node::Disk(Which::System)'),
    a_later_name_that_fails=(WIRE, "                _ if n > 0 => return build_rwalk(out, tag, &qids[..n]).map_err(|()| E_IO),\n", ""),
    walked_from_an_open_one=(WIRE, "        if from.open.is_some() {\n            return Err(E_INVAL);\n        }\n", ""),
    a_fid_in_use=(WIRE, "if a.newfid != a.fid && self.fid(a.newfid).is_ok()", "if false"),
    a_fid_twice=(WIRE, "number == P9_NOFID || self.fid(number).is_ok()", "number == P9_NOFID"),
    the_fid_of_nobody=(WIRE, "number == P9_NOFID || ", ""),
    opened_twice=(WIRE, "if f.open.is_some() || access == 3", "if access == 3"),
    a_fourth_way_to_open=(WIRE, "if f.open.is_some() || access == 3", "if f.open.is_some()"),
    a_directory_for_writing=(WIRE, "Node::Root if access != 0 =>", "Node::Root if false =>"),
    cut_off_at_opening=(WIRE, "0o100 | 0o200 | 0o1000 | 0o2000", "0o100 | 0o200 | 0o2000"),
    appended_to=(WIRE, "0o100 | 0o200 | 0o1000 | 0o2000", "0o100 | 0o200 | 0o1000"),
    the_system_for_writing=(WIRE, "Node::Disk(w) if access != 0 && !self.disks.writable(w) =>", "Node::Disk(w) if false && !self.disks.writable(w) =>"),
    it_takes_up_other_room=(WIRE, "blocks: size / 512,", "blocks: size / 4096,"),
    two_who_use_it=(WIRE, "o.node == f.node && o.open.is_some()", "false"),
    read_without_the_right=(WIRE, "Some(access)) if access != but", "Some(_)) if true || but == 9"),
    synced_and_not_open=(WIRE, "!matches!(f.node, Node::Disk(_)) || f.open.is_none()", "!matches!(f.node, Node::Disk(_))"),
    # How the card has done.
    health_under_another_name=(WIRE, '(Node::Root, b"health") =>', '(Node::Root, b"health" | b"256") =>'),
    health_with_the_pools_number=(WIRE, "path: 0x100", "path: 3"),
    health_that_all_may_write=(WIRE, "(0o100400, 0)", "(0o100600, 0)"),
    health_for_writing=(WIRE, "                    Node::Health if access != 0 => return Err(E_ROFS),\n", ""),
    health_cut_off_at_opening=(WIRE, "Node::Disk(_) | Node::Health if a.flags & CHANGES", "Node::Disk(_) if a.flags & CHANGES"),
    health_for_two=(WIRE, "Node::Disk(_) | Node::Health if self.fids", "Node::Disk(_) if self.fids"),
    health_that_is_written=(WIRE, "self.opened(a.fid, 0)?.ok_or(E_BADF)?", "self.opened(a.fid, 0)?.unwrap_or(Which::Pool)"),
    health_that_is_not_open=(WIRE, "(Node::Health, Some(_)) => Ok(None)", "(Node::Health, _) => Ok(None)"),
    a_sync_of_health=(WIRE, "!matches!(f.node, Node::Disk(_)) || f.open.is_none()", "f.node == Node::Root || f.open.is_none()"),
    health_of_the_moment=(WIRE, "                    let left = self.health.from(a.offset);\n", "                    self.health = Numbers::of(self.disks.health());\n                    let left = self.health.from(a.offset);\n"),
    health_of_the_first_open=(WIRE, "Node::Health => self.health = Numbers::of(self.disks.health()),", "Node::Health if self.health.len == 0 => self.health = Numbers::of(self.disks.health()),"),
    health_from_the_beginning_each_time=(WIRE, "self.health.from(a.offset)", "self.health.from(0)"),
    health_longer_than_was_asked=(WIRE, "left.len().min(a.count as usize)", "left.len()"),
    health_with_what_stands_behind=(WIRE, "self.text[..self.len].get(at..)", "self.text.get(at..)"),
    health_without_room=(WIRE, "text: [u8; 96],\n}", "text: [u8; 80],\n}", "text: [0; 96] }", "text: [0; 80] }"),
    health_without_the_repeated=(FILES, "repeated: count(c.repeated())", "repeated: 0"),
    health_without_the_failed=(FILES, "failed: count(c.never_good())", "failed: 0"),
    health_with_the_two_mixed=(FILES, "repeated: count(c.repeated()), failed: count(c.never_good())", "repeated: count(c.never_good()), failed: count(c.repeated())"),
    health_that_is_not_held_back=(FILES, "held_back: c.held_back().is_some()", "held_back: false"),
    health_rounded_down=(FILES, "khz: hz.div_ceil(1000), lines }", "khz: hz / 1001, lines }"),
    the_mode_answers_for_the_disk=(WIRE, "(0o100600, self.disks.bytes(w))", "(if self.disks.writable(w) { 0o100600 } else { 0o100400 }, self.disks.bytes(w))"),
    # Bytes.
    past_the_end_of_the_file=(WIRE, "end > self.disks.bytes(which)", "false"),
    an_offset_that_wraps_around=(WIRE, "a.offset.checked_add(a.data.len() as u64).is_none_or(|end| end > self.disks.bytes(which))", "a.offset.wrapping_add(a.data.len() as u64) > self.disks.bytes(which)"),
    a_read_ends_in_a_sector=(WIRE, "        most - over\n", "        most - over * 0\n"),
    a_read_as_long_as_it_likes=(WIRE, "        if count < most {\n            return count;\n        }\n", "        if count != 0 {\n            return count;\n        }\n"),
    a_read_as_long_as_the_message=(WIRE, "        if count < most {", "        if count <= most {"),
    a_failed_read=(WIRE, "self.disks.read(which, a.offset, body).map_err(|()| E_IO)?", "self.disks.read(which, a.offset, body).unwrap_or(0)"),
    a_failed_write=(WIRE, "self.disks.write(which, a.offset, a.data).map_err(|()| E_IO)?;", "let _ = self.disks.write(which, a.offset, a.data);"),
    a_failed_sync=(WIRE, "self.disks.settle().map_err(|()| E_IO)?;", "let _ = self.disks.settle();"),
    a_sync_asks_nobody=(WIRE, "                self.disks.settle().map_err(|()| E_IO)?;\n", ""),
    the_system_is_written=(FILES, "Disk::new(system, false)", "Disk::new(system, true)"),
    a_pool_on_a_card_that_takes_no_writes=(FILES, " && !self.card.read_only()", ""),
    that_it_takes_no_writes_is_not_told=(FILES, "if self.card.read_only() {", "if false {"),
    that_it_is_held_back_is_not_told=(FILES, "if let Some(why) = self.card.held_back() {", "if let (Some(why), false) = (self.card.held_back(), true) {"),
    a_slow_card_is_not_told_of=(FILES, "(self.slowest, self.slow) = (took, Some(asked));", "self.slowest = took;"),
    a_slow_card_is_told_of_each_time=(FILES, "(self.slowest, self.slow) = (took, Some(asked));", "self.slow = Some(asked);"),
    any_request_is_slow=(FILES, "slowest: SECOND, slow", "slowest: 0, slow"),
    it_is_slow_for_ever=(FILES, "self.slow.take()", "self.slow"),
    a_slow_write_is_a_read=(FILES, "Asked::Write(which, off, data.len())", "Asked::Read(which, off, data.len())"),
    a_slow_end_is_a_read=(FILES, "self.note(Asked::Settle, r)", "self.note(Asked::Read(Which::Pool, 0, 0), r)"),
    a_slow_request_is_of_the_other_disk=(FILES, 'Which::System => "system\'s disk", Which::Pool => "pool"', 'Which::Pool => "system\'s disk", Which::System => "pool"'),
    a_slow_request_is_at_the_wrong_place=(FILES, "{verb} {len} bytes at {off}", "{verb} {off} bytes at {len}"),
    what_was_repeated_is_told_each_time=(FILES, ".filter(|r| r.0 / 2 >= self.repeated)", ""),
    what_was_repeated_is_not_told=(FILES, ".filter(|r| r.0 / 2 >= self.repeated)", ".filter(|_| false)"),
    each_one_more_is_told=(FILES, "r.0 / 2 >= self.repeated", "r.0 > self.repeated"),
    a_good_card_has_no_last_line=(FILES, 'return write!(f, "no request had to be repeated, at {khz} kHz at most over {lines} line(s)");', "return Ok(());"),
    held_back_and_clean=(FILES, "if self.held_back.is_none() && self.failed.is_none() && self.repeated.is_none() {", "if self.failed.is_none() && self.repeated.is_none() {"),
    repeated_and_clean=(FILES, "if self.held_back.is_none() && self.failed.is_none() && self.repeated.is_none() {", "if self.held_back.is_none() && self.failed.is_none() {"),
    failed_and_clean=(FILES, "if self.held_back.is_none() && self.failed.is_none() && self.repeated.is_none() {", "if self.held_back.is_none() && self.repeated.is_none() {"),
    the_pools_end_is_not_noticed=(WIRE, "open: Some(1..), .. })) {\n            self.disks.let_go();\n", "open: Some(1..), .. })) {\n"),
    a_new_session_lets_go_and_nobody_notices=(WIRE, "                    self.disks.let_go();\n", ""),
    each_new_session_lets_go=(WIRE, "if self.fids.iter().flatten().any(|f| matches!(f.open, Some(1..))) {", "if true {"),
    whoever_only_reads_lets_go=(WIRE, "Some(Fid { open: Some(1..), .. })", "Some(Fid { open: Some(_), .. })"),
    whoever_only_walked_lets_go=(WIRE, "Some(Fid { open: Some(1..), .. })", "Some(Fid { open: None | Some(1..), .. })"),
    a_fid_that_stays=(WIRE, "matches!(f.take(), Some(", "matches!(*f, Some("),
    the_pools_end_is_told_before_it=(FILES, "        if self.let_go {\n", "        if true {\n"),
    the_pools_end_is_not_told=(BOOT, "    disks.without_the_pool(|what| any |= pen.pool(what));\n", ""),
    the_pools_end_waits_for_another=(BOOT, "any |= pen.pool(what)", "{ pen.pool(what); }"),
    the_pools_end_is_told_each_time=(BOOT, "core::mem::take(&mut self.pool) &&", "self.pool &&"),
    the_pools_end_wants_a_free_place=(BOOT, "|what| any |= pen.pool(what)", "|what| any |= pen.leave(what)"),
    no_place_of_its_own_for_the_pools_end=(BOOT, "    texts: [UnsafeCell<Text>; SENTENCES + 3],", "    texts: [UnsafeCell<Text>; SENTENCES + 2],",
                                           "[const { UnsafeCell::new(Text::EMPTY) }; SENTENCES + 3]", "[const { UnsafeCell::new(Text::EMPTY) }; SENTENCES + 2]"),
    that_it_failed_has_no_reason=(FILES, "        if let Some((n, why)) = &self.failed {", "        if let (Some((n, why)), true) = (&self.failed, false) {"),
    the_last_line_is_cut=(BOOT, "    buf: [u8; 512],", "    buf: [u8; 360],", "Text { at: 0, buf: [0; 512] }", "Text { at: 0, buf: [0; 360] }"),
    the_last_line_has_no_reason=(FILES, "        if let Some(why) = &self.held_back {", "        if let (Some(why), true) = (&self.held_back, false) {"),
    the_last_line_has_one_of_the_two=(FILES, '            Some(r) => write!(f, "; {}", Repeated(r)),', '            Some(_) if self.held_back.is_some() => Ok(()),\n            Some(r) => write!(f, "; {}", Repeated(r)),'),
    an_orderly_end_says_nothing=(BOOT, "Ok(End::Closed | End::Gone) => disks", "Ok(End::Closed) => {}\n        Ok(End::Gone) => disks"),
    a_card_that_is_gone_is_served_on=(BOOT, "            if server.disks().gone() {\n                return End::Gone;\n            }\n", ""),
    a_card_that_is_gone_is_an_orderly_end=(BOOT, "                return End::Gone;\n", "                return End::Closed;\n"),
    a_card_that_is_gone_has_no_last_line=(BOOT, "Ok(End::Closed | End::Gone) => disks", "Ok(End::Gone) => {}\n        Ok(End::Closed) => disks"),
    a_card_that_failed_once_is_gone=(FILES, "        self.card.gone()\n", "        self.card.never_good().is_some()\n"),
    every_end_is_orderly=(BOOT, "    served == Ok(End::Closed)\n", "    true\n"),
    a_clunk_that_nobody_hears_is_a_fault=(BOOT, "                    _ if done && line.says() & !UNREAD == DOWN => closed = true,\n", ""),
    any_answer_that_nobody_hears_is_no_fault=(BOOT, "_ if done && line.says() & !UNREAD == DOWN => closed", "_ if line.says() & !UNREAD == DOWN => closed", "            if closed && !done {\n                return UNHEARD;\n            }\n", ""),
    a_line_that_is_there_and_takes_nothing_is_closed=(BOOT, "_ if done && line.says() & !UNREAD == DOWN => closed", "_ if done => closed"),
    a_line_with_something_to_read_is_there=(BOOT, "line.says() & !UNREAD == DOWN", "line.says() == DOWN"),
    a_hang_up_alone_is_enough=(BOOT, "line.says() & !UNREAD == DOWN", "line.says() & 0x10 != 0"),
    an_error_alone_is_enough=(BOOT, "line.says() & !UNREAD == DOWN", "line.says() & 0x08 != 0"),
    no_line_at_all_is_one_that_went_down=(BOOT, "line.says() & !UNREAD == DOWN", "line.says() & DOWN == DOWN"),
    a_file_may_stay_open=(BOOT, "            Ok(0) if have == 0 && server.in_use() => return End::Broken(\"the client went and left a file open\"),\n", ""),
    a_file_that_is_read_may_stay_open=(WIRE, "self.fids.iter().flatten().any(|f| f.open.is_some())", "self.fids.iter().flatten().any(|f| matches!(f.open, Some(1..)))"),
    a_refused_clunk_that_nobody_hears_is_no_fault=(BOOT, "let done = farewell && left[4] == P9_TCLUNK + 1;", "let done = farewell;"),
    a_refused_clunk_behind_the_close_is_no_fault=(BOOT, "            if closed && !done {\n                return UNHEARD;\n            }\n", ""),
    a_clunk_may_be_longer=(BOOT, "let farewell = size == CLUNK && asked", "let farewell = asked"),
    what_is_asked_behind_the_close_is_done=(BOOT, "            if closed && !farewell {\n                return UNHEARD;\n            }\n", ""),
    nothing_is_said_behind_the_close=(BOOT, "            after(server.disks());\n", "            if !closed {\n                after(server.disks());\n            }\n"),
    it_is_sent_again_behind_the_close=(BOOT, "while !left.is_empty() && !closed {", "while !left.is_empty() {", "=> closed = true,", "=> {\n                        closed = true;\n                        break;\n                    }"),
    a_broken_end_says_nothing_of_the_card=(BOOT, "again\"));\n            disks.at_the_end(|what| pen.end(what))\n", "again\"))\n"),
    a_broken_end_has_no_reason=(BOOT, "            pen.put(format_args!(\"{why}; both disks are gone until the machine starts again\"));\n", "            let _ = (why, &mut pen);\n"),
    it_is_said_twice=(FILES, "self.wrong.take()", "self.wrong"),
    # What the program is told, and the bytes both ways.
    any_voltage=(BOOT, 'if *volts != "emmc2-io-mv=3300"', 'if !volts.starts_with("emmc2-io-mv=")'),
    a_rate_with_a_sign=(BOOT, "digits.starts_with('0') || !digits.bytes().all(|c| c.is_ascii_digit())", "digits.starts_with('0')"),
    a_rate_with_a_nought_before_it=(BOOT, "digits.starts_with('0') || ", ""),
    the_bounds_change_places=(BOOT, "Input::between(hz(least)?, hz(most)?)", "Input::between(hz(most)?, hz(least)?)"),
    writes_between_two_rates=(BOOT, "if input.least != input.most && !read_only {", "if false {"),
    reads_between_two_rates_no_more=(BOOT, "input.least != input.most && !read_only", "input.least != input.most"),
    a_rate_alone_writes_no_more=(BOOT, "input.least != input.most && !read_only", "!read_only"),
    pool_uses_the_old_upper_rate=(BOOT, "never_above: 800_000_000", "never_above: 140_000_000"),
    pool_without_a_listener=(BOOT, 'Some("emmc2-io-mv=3300"), Some("notice=3")]', 'Some("emmc2-io-mv=3300"), _]'),
    a_word_that_is_no_rate=(BOOT, 'rate.strip_prefix("emmc2-hz=").and_then(', 'Some(rate.trim_start_matches("emmc2-hz=")).and_then('),
    any_third_word=(BOOT, 'Some(volts), Some("read-only")]', "Some(volts), Some(_)]"),
    read_only_is_not_heard=(BOOT, "(rate, volts, true, false)", "(rate, volts, false, false)"),
    notice_is_not_heard=(BOOT, "(rate, volts, false, true)", "(rate, volts, false, false)"),
    notice_is_read_only=(BOOT, "(rate, volts, false, true)", "(rate, volts, true, true)"),
    any_descriptor_is_the_notice=(BOOT, 'Some(volts), Some("notice=3")]', "Some(volts), Some(_)]"),
    read_only_is_not_said_on=(FILES, "        if read_only {\n", "        if false {\n"),
    read_only_is_for_nothing=(CARD, "        self.read_only = true;\n", ""),
    one_message_for_each_read=(BOOT, "            at += size;\n", "            at += size;\n            break;\n"),
    a_message_before_it_is_whole=(BOOT, "Ok(Some(size)) if size <= have - at => size,", "Ok(Some(size)) => size.min(have - at),"),
    what_is_left_is_lost=(BOOT, "        asked.copy_within(at..have, 0);\n", ""),
    what_is_done_comes_again=(BOOT, "        have -= at;\n", "        have -= at * 0;\n"),
    half_an_answer=(BOOT, "Ok(n) if n > 0 => left = &left[n.min(left.len())..],", "Ok(n) if n > 0 => left = &[],"),
    an_answer_nobody_takes=(BOOT, "Ok(n) if n > 0 => left", "Ok(n) if n > 0 || { left = &[]; true } => left"),
    cut_off_and_content=(BOOT, "Ok(0) if have == 0 =>", "Ok(0) =>"),
    nothing_is_said=(BOOT, "            after(server.disks());\n", ""),
    a_word_before_the_answer=(BOOT, "            after(server.disks());\n", "", "            while !left.is_empty() && !closed {", "            after(server.disks());\n            while !left.is_empty() && !closed {"),
    a_sentence_that_nobody_counts=(BOOT, "        self.said.left.store(n + 1, Ordering::Release);\n", ""),
    sentences_without_end=(BOOT, "        if self.sentences == SENTENCES {\n            return false;\n        }\n", ""),
    the_last_places_are_taken=(BOOT, "        if self.sentences == SENTENCES {\n", "        if self.sentences == SENTENCES + 1 {\n"),
    nobody_says_that_it_was_the_last=(BOOT, "if self.sentences == SENTENCES { \" (no", "if self.sentences > SENTENCES { \" (no"),
    a_place_that_is_not_written_yet=(BOOT, "(i < self.0.left.load(Ordering::Acquire)).then", "(i <= self.0.left.load(Ordering::Acquire)).then"),
    a_sentence_is_counted_first=(BOOT, "        unsafe { *self.said.texts[n].get() = Text::line(what) };\n        self.said.left.store(n + 1, Ordering::Release);\n",
                                 "        self.said.left.store(n + 1, Ordering::Release);\n        unsafe { *self.said.texts[n].get() = Text::line(what) };\n"),
    a_line_without_an_end=(BOOT, "        t.buf[t.at] = b'\\n';\n", ""),
    a_line_longer_than_its_place=(BOOT, "if self.at < self.buf.len() - 1 {", "if self.at < self.buf.len() {"),
)

RUSTC = ["rustc", "--edition", "2021", "-Awarnings", "-Cdebug-assertions=on"]


def library(name: str, src: pathlib.Path, logs: pathlib.Path) -> None:
    run = subprocess.run([*RUSTC, "-Copt-level=1", "--crate-type", "rlib", "--crate-name", name, "--cfg", 'feature="model"', str(src / "lib.rs"), "-o", str(logs / f"lib{name}.rlib")],
                         text=True, capture_output=True)
    if run.returncode:
        sys.exit(f"FAIL: {src} does not compile\n{run.stderr[:3000]}")


def tests(crate: str, src: pathlib.Path, exe: pathlib.Path, libs: pathlib.Path) -> tuple[int, str]:
    """Compiles a crate with its tests and runs them. How many passed, or -1, and what was red."""
    # The driver's tests run for longer than they take to compile, and the server's do not.
    fast = ["-Copt-level=1"] if crate == "sdhci" else []
    made = subprocess.run([*RUSTC, *fast, "--test", "-L", str(libs), "--extern", f"sdhci={libs}/libsdhci.rlib", "--extern", f"ninep={libs}/libninep.rlib",
                           str(src / "lib.rs"), "-o", str(exe)], text=True, capture_output=True)
    if made.returncode:
        sys.exit(f"FAIL: {src} does not compile\n{made.stderr[:3000]}")
    try:
        ran = subprocess.run(["/bin/sh", "-c", 'ulimit -t 60; exec "$0" --test-threads=2', str(exe)], text=True, capture_output=True, timeout=hostc.PATIENCE)
    except subprocess.TimeoutExpired:
        return -1, "it does not end"
    exe.with_suffix(".txt").write_text(ran.stdout + ran.stderr)
    good = re.search(r"test result: ok\. (\d+) passed; 0 failed", ran.stdout)
    if ran.returncode == 0 and good:
        return int(good[1]), ""
    return -1, " ".join(re.findall(r"^test tests::(\w+) \.\.\. FAILED$", ran.stdout, re.M)) or f"rc {ran.returncode}"


def main() -> int:
    logs, mutants = hostc.arguments(__doc__, "rustc")
    text = {file: file.read_text() for file in (CARD, DISK, TABLE, WIRE, FILES, BOOT)}
    if lost := [n for n, (file, *pairs) in FAULTS.items() if len(pairs) % 2 or any(text[file].count(old) != 1 for old in pairs[::2])]:
        print(f"FAIL: these faults do not find their text once: {lost}")
        return 1
    library("ninep", USR / "lib/ninep/src", logs)
    library("sdhci", DRIVER, logs)
    passed = 0
    for src, least in ((DRIVER, 41), (SERVER, 23)):
        ran, red = tests(src.parent.name, src, logs / src.parent.name, logs)
        if ran < least:
            print(f"FAIL {src.parent.name}: {red or f'only {ran} tests ran'}")
            return 1
        passed += ran

    def plant(name: str) -> str:
        file, *pairs = FAULTS[name]
        home, planted = logs / name, text[file]
        shutil.copytree(file.parent, home)
        for old, new in zip(pairs[::2], pairs[1::2]):
            planted = planted.replace(old, new)
        (home / file.name).write_text(planted)
        return tests(file.parent.parent.name, home, logs / f"{name}.exe", logs)[1]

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
