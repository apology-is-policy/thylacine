#!/usr/bin/env python3
"""The board's owner (usr/board-owner), against a firmware and a Warden that are made up.

The crate's own tests are the program here, over the real channel (usr/lib/vcmail) and the real record (usr/lib/emc1). So are those of
the firmware that the emulated board's owner has (examples/qemu-owner), over the owner itself.
--mutants plants faults in copies of the source, and each has to turn a test red. docs/BOARD-STORAGE-DESIGN.md section 11.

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
SOURCE = USR / "board-owner/src"
MADE_UP = USR / "board-owner/examples/qemu-owner"
# Written as a call, for that refuses a name that stands twice.
FAULTS = dict(
    any_word=("        _ => None,\n    }\n}\n\n/// Where", "        _ => Some(Task::Record),\n    }\n}\n\n/// Where"),
    a_word_among_others=('[Some("ask-only")] =>', '[Some("ask-only"), ..] =>'),
    half_a_row=("dma_ranges.len() % 16 != 0 || ", ""),
    a_page_of_nothing=(" || len == 0", ""),
    its_end_is_outside=("into.checked_add(len)? > size", "into > size"),
    the_last_page_is_outside=("into.checked_add(len)? > size", "into.checked_add(len)? >= size"),
    an_address_that_wraps=("theirs as u64 + into + len > 1 << 32", "false"),
    the_first_row_alone=("dma_ranges.chunks_exact(16).find_map", "dma_ranges.chunks_exact(16).take(1).find_map"),
    the_lower_cell_alone=("(cell(row, 4) as u64) << 32 | cell(row, 8) as u64", "cell(row, 8) as u64"),
    an_answer_that_nobody_can_read=("    Observation::from_reply(text)?.record(", "    Observation::from_reply(text).or_else(|| Observation::from_reply(&[104, 1 << 31, 0x30001, 8, 1 << 31 | 8, 12, 1, 0x30047, 8, 1 << 31 | 8, 12, 100_000_000, 0x30043, 20, 1 << 31 | 20, 0, 1, 0, 0, 0, 0x30041, 8, 1 << 31 | 8, 0, 0, 0]))?.record("),
    silence_is_explained_first=("            if task == Task::Record {\n                w.take_back();\n            }\n", "", "{e}. {UNVERIFIED}\"));\n", "{e}. {UNVERIFIED}\"));\n            if task == Task::Record { w.take_back(); }\n"),
    who_only_asks_takes_a_word_back=("            if task == Task::Record {\n                w.take_back();\n            }\n", "            w.take_back();\n"),
    a_refused_page_is_thrown_away=("matches!(why, vcmail::Error::Refused(_) | vcmail::Error::Length(_)).then_some(text)", "None"),
    a_page_of_another_length_is_thrown_away=("vcmail::Error::Refused(_) | vcmail::Error::Length(_)", "vcmail::Error::Refused(_)"),
    a_page_that_never_came_is_told=("matches!(why, vcmail::Error::Refused(_) | vcmail::Error::Length(_)).then_some(text)", "Some(text)"),
    a_refusal_is_not_told=("            if let Some(text) = &e.text {\n                tell(w, text);\n            }\n            w.say(format_args!(\"{e}. ", "            w.say(format_args!(\"{e}. "),
    a_later_refusal_is_not_told=("            if let Some(text) = &e.text {\n                tell(w, text);\n            }\n            w.say(format_args!(\"{e}\"));\n", "            w.say(format_args!(\"{e}\"));\n"),
    a_refusal_after_some_answers_is_not_told=("                if let Some(text) = &e.text {\n                    tell(w, text);\n                }\n                w.say(format_args!(\"after", "                w.say(format_args!(\"after"),
    the_code_in_decimal=("{code:#010x}", "{code}"),
    the_reason_comes_first=("        w.take_back();\n        tell(w, &first);\n", "        tell(w, &first);\n        w.take_back();\n"),
    a_bad_slot_without_a_sentence=("        tell(w, &first);\n        w.say(format_args!(\"{UNVERIFIED}\"));\n", "        tell(w, &first);\n"),
    ready_before_the_record=("!w.record(&record) || !w.ready()", "!w.ready() || !w.record(&record)"),
    ready_without_a_record=("!w.record(&record) || !w.ready()", "{ w.record(&record); !w.ready() }"),
    nobody_hears_it=("!w.record(&record) || !w.ready()", "!w.record(&record) || { w.ready(); false }"),
    the_word_stays_when_nobody_takes_it=("        w.take_back();\n        w.say(format_args!(\"the record is not taken.", "        w.say(format_args!(\"the record is not taken."),
    never_again=("        let answer = ask(mail, query);\n", "        let answer: Result<_, NoAnswer<N>> = Ok(first);\n"),
    the_clock_alone=("if event == Event::Asked && !w.same() {", "if event == Event::Asked && false {"),
    same_before_it_asked=("        let answer = ask(mail, query);\n", "        if event == Event::Asked { w.same(); }\n        let answer = ask(mail, query);\n", "if event == Event::Asked && !w.same() {", "if false {"),
    nobody_takes_it_and_it_goes_on=("if event == Event::Asked && !w.same() {", "if event == Event::Asked && { w.same(); false } {"),
    each_answer_is_good=("answer.as_ref().is_ok_and(|text| vouch(text) == Some(record))", "answer.is_ok()"),
    silence_is_good=("!answer.as_ref().is_ok_and(|text| vouch(text) == Some(record))", "answer.as_ref().is_ok_and(|text| vouch(text) != Some(record))"),
    the_console_first=("            w.take_back();\n            explain(&answer, w);", "            w.say(format_args!(\"the slot has changed\"));\n            w.take_back();\n            explain(&answer, w);"),
    a_word_that_nobody_takes_back=("            w.take_back();\n            explain(&answer, w);", "            explain(&answer, w);"),
    nobody_is_there_any_more=("        if event == Event::Gone {\n            return true;\n        }\n", ""),
    an_early_wake_is_a_second=("if event != Event::Time || w.now() >= next {", "if true {"),
    twice_as_seldom=("        let next = w.now() + SECOND;\n        let event", "        let next = w.now() + 2 * SECOND;\n        let event"),
    a_slow_firmware_is_pressed=("        let next = w.now() + SECOND;\n        let event", "        let next = (w.now() + SECOND).saturating_sub(mail.took()).max(w.now() + 1);\n        let event"),
    a_slow_answer_is_not_told=("        if took > longest {\n", "        if false {\n"),
    each_slow_answer_is_told=("            longest = took;\n", ""),
    a_quick_answer_is_told=("const SLOW: u64 = SECOND / 10;", "const SLOW: u64 = 0;"),
    slow_is_a_second=("const SLOW: u64 = SECOND / 10;", "const SLOW: u64 = SECOND;"),
    the_first_answer_was_quick=("    let mut longest = SLOW;\n    loop {\n", "    let mut longest = SLOW.max(took);\n    loop {\n"),
    the_console_while_the_word_stands=("            w.slowest(took.div_ceil(1_000_000));\n", "            w.slowest(took.div_ceil(1_000_000));\n            w.say(format_args!(\"slow\"));\n"),
    slow_before_the_warden_has_its_word=("        if event == Event::Asked && !w.same() {", "        if mail.took() > longest { w.slowest(0); }\n        if event == Event::Asked && !w.same() {"),
    one_answer_is_enough=("    if !again.as_ref().is_ok_and(|text| unmoved(&first, text) && vouch(text) == Some(record)) {", "    if false {"),
    any_second_answer=("    if !again.as_ref().is_ok_and(|text| unmoved(&first, text) && vouch(text) == Some(record)) {", "    if again.is_err() {"),
    a_pin_that_moves=("unmoved(&first, text) && vouch(text)", "vouch(text)"),
    a_second_rate_that_is_none=("unmoved(&first, text) && vouch(text) == Some(record)", "unmoved(&first, text)"),
    a_rate_that_may_not_move=("at == RATE || a == b", "a == b"),
    no_pause=("w.now() + SETTLE", "w.now()"),
    half_the_pause=("const SETTLE: u64 = SECOND / 200;", "const SETTLE: u64 = SECOND / 400;"),
    an_early_wake_is_the_pause=("    while w.now() < next {\n        if w.wait(next)", "    if w.now() < next {\n        if w.wait(next)"),
    a_word_for_nobody=("        if w.wait(next) == Event::Gone {\n            return true;\n        }\n", "        w.wait(next);\n"),
    the_second_answer_first=("        w.take_back();\n        explain(&again, w);\n", "        explain(&again, w);\n        w.take_back();\n"),
    the_second_answer_is_not_told=("        explain(&again, w);\n", ""),
    a_question_ends_the_pause=("    while w.now() < next {\n        if w.wait(next) == Event::Gone {\n            return true;\n        }\n    }\n", "    while w.now() < next {\n        match w.wait(next) {\n            Event::Gone => return true,\n            Event::Asked => break,\n            Event::Time => {}\n        }\n    }\n"),
    a_question_in_the_pause_is_the_end=("        if w.wait(next) == Event::Gone {", "        if w.wait(next) != Event::Time {"),
    a_question_in_the_pause_is_answered=("        if w.wait(next) == Event::Gone {\n            return true;\n        }\n", "        match w.wait(next) {\n            Event::Gone => return true,\n            Event::Asked => {\n                w.same();\n            }\n            Event::Time => {}\n        }\n"),
    the_first_ones_time_is_lost=("        if took > SLOW {\n", "        if false {\n"),
    the_first_ones_time_is_always_told=("        if took > SLOW {\n", "        if true {\n"),
    the_time_before_the_end_of_the_word=("    if !again.as_ref().is_ok_and(|text| unmoved(&first, text) && vouch(text) == Some(record)) {\n        w.take_back();\n", "    if !again.as_ref().is_ok_and(|text| unmoved(&first, text) && vouch(text) == Some(record)) {\n        w.say(format_args!(\"the first answer took {} ms\", took.div_ceil(1_000_000)));\n        w.take_back();\n"),
    the_second_one_was_quick=("    took = took.max(mail.took());\n", ""),
    the_first_one_was_quick=("    took = took.max(mail.took());\n", "    took = mail.took();\n"),
    the_later_ones_were_quick=("        took = mail.took();\n        if event", "        if event"),
    looking_vouches=("        Task::AskOnly => look(text, mail, w),", "        Task::AskOnly => hold(text, mail, w, QUERY, vouch),"),
    half_a_minute=("const LOOKS: u32 = 60;", "const LOOKS: u32 = 30;"),
    a_look_ends_by_the_count=(" && w.now() - began < MINUTE", ""),
    a_minute_by_the_count=("let seconds = (w.now() - began) / SECOND;", "let seconds = looks - 1;"),
    a_look_presses_a_slow_firmware=("        let next = w.now() + SECOND;\n        // Nobody", "        let next = (w.now() + SECOND).saturating_sub(mail.took()).max(w.now() + 1);\n        // Nobody"),
    ready_after_a_minute=("    if !w.ready() {\n        return false;\n    }\n    let (mut before", "    let (mut before", "longest.div_ceil(1000)));\n    true", "longest.div_ceil(1000)));\n    w.ready()"),
    looking_wants_a_good_slot=("    if !w.ready() {\n        return false;", "    if vouch(&first).is_none() || !w.ready() {\n        return false;"),
    looking_without_a_pause=("        while w.now() < next {\n            w.wait(next);\n        }\n", ""),
    one_early_wake=("        while w.now() < next {\n            w.wait(next);\n        }\n", "        w.wait(next);\n"),
    each_rate_is_told=("core::mem::replace(&mut text[RATE], before[RATE])", "text[RATE]"),
    the_changed_rate_is_hidden=("            before = text;\n            text[RATE] = rate;\n", "            before = text;\n"),
    told_once_more_each_time=("            before = text;\n", ""),
    the_least_is_the_first=("least.min(text[RATE])", "least"),
    the_most_is_the_first=("most.max(text[RATE])", "most"),
    the_longest_without_the_first=("let mut longest = mail.took();", "let mut longest = 0;"),
    the_longest_is_the_last=("longest = longest.max(mail.took());", "longest = mail.took();"),
    the_longest_is_the_first=("        longest = longest.max(mail.took());\n", ""),
    a_shorter_answer=('("the selector\'s pin", 12, 5)', '("the selector\'s pin", 12, 4)'),
    the_question_for_the_answer=("text[at + 2], Words(", "text[at + 1], Words("),
)

# In the firmware that is made up.
FIRMWARE = dict(
    any_length_of_time=("plain && *n <= 3600", "plain"),
    a_sign_in_the_number=("filter(|n| plain && ", "filter(|n| "),
    a_text_without_its_end=(".strip_suffix('\\0')?", ".trim_end_matches('\\0')"),
    another_word_is_good=("            _ => return None,\n        };", "            _ => Then::High,\n        };"),
    good_for_ever=("now.then_some(then)", "None"),
    one_answer_too_many=("When::After(n) => self.good >= n,", "When::After(n) => self.good > n,"),
    a_second_late=("self.time.now() >= second as u64 * SECOND,", "self.time.now() > second as u64 * SECOND,"),
    seconds_that_are_none=("self.time.now() >= second as u64 * SECOND,", "self.time.now() >= second as u64 * SECOND / 1000,"),
    seconds_for_answers=("self.time.now() >= second as u64 * SECOND,", "self.good >= second,"),
    answers_for_seconds=('("-after=", When::After as fn(u32) -> When)', '("-after=", When::At as fn(u32) -> When)'),
    the_switch_stays=("Some(Then::High | Then::Unsaid | Then::Slow) => self.page[LEVEL] = 1,", "Some(Then::High | Then::Unsaid | Then::Slow) => {}"),
    a_slow_console_is_not_heard=('            "slow" => Then::Slow,\n', ""),
    a_slow_console_and_a_good_slot=("Some(Then::High | Then::Unsaid | Then::Slow) => self.page[LEVEL] = 1,", "Some(Then::High | Then::Unsaid) => self.page[LEVEL] = 1,\n            Some(Then::Slow) => {}"),
    it_waits_before_the_end_of_the_word=("self.wait.take_if(|_| self.back)", "self.wait.take()"),
    it_never_waits=("self.wait.take_if(|_| self.back)", "self.wait.take_if(|_| false)"),
    the_word_is_not_taken_back=("        self.back = true;\n        self.warden.take_back()\n", "        self.back = true;\n"),
    a_sentence_is_lost=("            wait();\n        }\n        self.warden.say(what)\n", "            wait();\n            return;\n        }\n        self.warden.say(what)\n"),
    a_refusal_that_is_good=("self.page[1] = REFUSED;", "self.page[1] = DONE;"),
    the_highest_rate_stays=("Some(Then::Faster) => self.page[HIGHEST] = 600_000_000,", "Some(Then::Faster) => {}"),
    another_answer_changes=("const HIGHEST: usize = 29;", "const HIGHEST: usize = 30;"),
    the_word_begins_with_the_first_answer=("if self.good == 2 {", "if self.good == 1 {"),
    the_word_begins_with_each_answer=("if self.good == 2 {", "if self.good >= 2 {"),
    a_second_late_into_the_word=("self.time.now() >= word + n as u64 * SECOND", "self.time.now() > word + n as u64 * SECOND"),
    nobody_can_ask_for_faster=('            "faster" => Then::Faster,\n', ""),
    silence_that_answers=("Some(Then::Silent) => return,", "Some(Then::Silent) => {}"),
    it_only_falls_silent=("Some(Then::Stuck | Then::Still) => self.time.stand_still(),", "Some(Then::Stuck | Then::Still) => return,"),
    any_question_is_answered=(" || (!pool && self.page[..QUERY.len()] != QUERY) {", " {"),
    nobody_says_that_it_goes_wrong=("            self.time.tell(what);\n", ""),
    it_says_so_each_time=("            self.told = true;\n", ""),
    it_says_so_too_early=("if let (false, Some(what)) = (self.told, what) {", "if let (false, Some(what)) = (self.told, what.or(self.scenario.0.filter(|(_, t)| *t != Then::Late && *t != Then::Unsaid).map(|_| \"no answer comes\"))) {"),
    it_says_so_under_the_panel=("Some(Then::Unsaid | Then::Still | Then::Late) | None => None,", "Some(Then::Unsaid) => Some(\"the slot is switched\"),\n            Some(Then::Still | Then::Late) | None => None,"),
    it_says_that_it_stands_still_under_the_panel=("Some(Then::Stuck) => Some(\"it stands still\"),\n            Some(Then::Unsaid | Then::Still | Then::Late) | None => None,", "Some(Then::Stuck | Then::Still) => Some(\"it stands still\"),\n            Some(Then::Unsaid | Then::Late) | None => None,"),
    it_says_so_and_nothing_is_wrong=("Some(Then::High | Then::Unsaid | Then::Slow) => self.page[LEVEL] = 1,", "Some(Then::Unsaid | Then::Slow) => self.page[LEVEL] = 1,\n            Some(Then::High) => {}"),
    nobody_can_ask_for_unsaid=('            "unsaid" => Then::Unsaid,\n', ''),
    nobody_can_ask_for_still=('            "still" => Then::Still,\n', ''),
    late_is_in_time=("self.due = now + self.late;\n", "\n"),
    late_is_wrong=("self.due = now + self.late;\n", "self.due = now + self.late;\n                self.page[LEVEL] = 1;\n"),
    late_is_never=("self.due = now + self.late;", "self.due = u64::MAX;"),
    late_is_no_longer=("self.late = LONGEST.min(self.time.now() - asked + LONGER);", ""),
    longer_than_was_planned_alone=("self.late = LONGEST.min(self.time.now() - asked + LONGER);", "self.late = LONGEST.min(self.late + LONGER);"),
    later_than_anybody_waits=("self.late = LONGEST.min(self.time.now() - asked + LONGER);", "self.late = self.time.now() - asked + LONGER;"),
    nobody_can_ask_for_late=('            "late" => Then::Late,\n', ""),
    a_slot_that_is_not_ours=("0x30041, 8, DONE | 8, 0, 0,", "0x30041, 8, DONE | 8, 0, 1,"),
)


def rustc(*args: str) -> None:
    made = subprocess.run(["rustc", "--edition", "2021", "-Awarnings", "-Cdebug-assertions=on", *args], text=True, capture_output=True)
    if made.returncode:
        sys.exit(f"FAIL: {args[-1]} does not compile\n{made.stderr[:3000]}")


def tests(src: pathlib.Path, exe: pathlib.Path, libs: pathlib.Path) -> tuple[int, str]:
    """Compiles a file with its tests and runs them. How many passed, or -1, and what was red."""
    rustc("--test", str(src), "-L", str(libs), "--extern", "vcmail", "--extern", "emc1", *(["--extern", "board_owner"] if src.name == "firmware.rs" else []), "-o", str(exe))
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
    files = {SOURCE / "lib.rs": FAULTS, MADE_UP / "firmware.rs": FIRMWARE}
    of = {name: file for file, faults in files.items() for name in faults}
    text = {file: file.read_text() for file in files}
    if len(of) != len(FAULTS) + len(FIRMWARE):
        sys.exit("FAIL: a fault's name stands twice")
    if lost := [n for file, faults in files.items() for n, f in faults.items() if any(text[file].count(old) != 1 for old in f[::2])]:
        print(f"FAIL: these faults do not find their text once: {lost}")
        return 1
    for lib in ("vcmail", "emc1"):
        rustc("--crate-type", "rlib", "--crate-name", lib, str(USR / "lib" / lib / "src/lib.rs"), "-o", str(logs / f"lib{lib}.rlib"))
    rustc("--crate-type", "rlib", "--crate-name", "board_owner", str(SOURCE / "lib.rs"), "-L", str(logs), "--extern", "vcmail", "--extern", "emc1", "-o", str(logs / "libboard_owner.rlib"))
    passed = 0
    for file, least in zip(files, (11, 4)):
        ran, red = tests(file, logs / file.stem, logs)
        if ran < least:
            print(f"FAIL {file.name}: {red or f'only {ran} tests ran'}")
            return 1
        passed += ran

    def plant(name: str) -> str:
        file = of[name]
        fault, planted = files[file][name], text[file]
        shutil.copytree(file.parent, logs / name)
        for old, new in zip(fault[::2], fault[1::2]):
            planted = planted.replace(old, new)
        (logs / name / file.name).write_text(planted)
        return tests(logs / name / file.name, logs / f"{name}.exe", logs)[1]

    unseen = []
    if mutants:
        with concurrent.futures.ThreadPoolExecutor(min(4, os.cpu_count() or 1)) as pool:
            for name, seen in zip(of, pool.map(plant, of)):
                print(f"{'seen' if seen else 'NOT SEEN'} {name}: {seen}", flush=True)
                if not seen:
                    unseen.append(name)
    if unseen:
        print(f"FAIL: {len(unseen)} of {len(of)} faults are not seen: {unseen}")
        return 1
    print(f"PASS: {passed} tests" + (f", {len(of)} faults seen" if mutants else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
