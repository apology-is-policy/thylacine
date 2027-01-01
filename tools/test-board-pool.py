#!/usr/bin/env python3
"""The program that has Stratum's server write files to a card that may be lost (usr/board-read/src/pool), over a made up machine.

The crate's own tests are the program here, and a second reader holds two things beside each other: the steps in list.rs beside the tables of docs/BOARD-POOL-LIST.md,
and what the program starts the pool's server with beside joey's own arguments. --mutants plants faults in copies, and each has to turn something red.
PART=2/8 in the environment takes the second eighth of the faults. docs/BOARD-STORAGE-DESIGN.md section 14.

Needs rustc. With all faults some twenty minutes on four cores.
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

SOURCE = hostc.ROOT / "usr/board-read/src"
TEXT, JOEY = hostc.ROOT / "docs/BOARD-POOL-LIST.md", hostc.ROOT / "usr/joey/joey.c"
TESTS = 33
# What each has is the text and what takes its place, and perhaps a second pair.
LIST = dict(
    another_length=('File("/one/len-511", 511)', 'File("/one/len-511", 512)'),
    another_order=('    File("/one/len-1", 1),\n    File("/one/len-511", 511),\n', '    File("/one/len-511", 511),\n    File("/one/len-1", 1),\n'),
    another_name=('Dir("/one/change/empty")', 'Dir("/one/change/void")', 'Rmdir("/one/change/empty")', 'Rmdir("/one/change/void")'),
    one_step_less=('    Drop("/one/many/f110"),\n', ""),
    another_place=('Over("/one/len-1048576", 524_287, 131_074)', 'Over("/one/len-1048576", 524_288, 131_074)'),
    a_mode_that_the_text_has_not=('("/one/len-513", _) => 0o755', '("/one/len-513", _) => 0o644'),
    a_folder_for_all=('("/one/a/b", _) => 0o700', '("/one/a/b", _) => 0o755'),
    a_stream_for_all_files_of_a_step=("((k as u64) << 16) + i", "((k as u64) << 16) + 0 * i"),
    a_stream_of_another_step=("((k as u64) << 16) + i", "((k as u64) << 8) + i"),
    a_start_for_both=("Start::Second => 2,", "Start::Second => 1,"),
    smaller_calls=("pub const CHUNK: u64 = 65536;", "pub const CHUNK: u64 = 32768;"),
    a_folder_is_not_synced=("out.extend([Call::Close, of(p)]);", "out.extend([Call::Close]);"),
    a_file_is_closed_before_its_sync=("out.extend([Call::Sync, Call::Close, of(p)]);", "out.extend([Call::Close, Call::Sync, of(p)]);"),
    more_begins_anew=("write(&mut out, pool.length(p), n, stream);", "write(&mut out, 0, n, stream);"),
    over_goes_too_far=("write(&mut out, a, a + n, stream);", "write(&mut out, a, a + n + 1, stream);"),
    the_other_folder_is_not_synced=("if parent(p) != parent(q) {", "if parent(p) != parent(q) && p.is_empty() {"),
    another_length_of_many=("37 * i % 1500", "37 * i % 1499"),
    the_last_of_many_is_not_there=("for i in a..=b {", "for i in a..b {"),
    the_last_two_steps_have_no_sync=("const UNSYNCED: usize = 3;", "const UNSYNCED: usize = 2;"),
    every_step_has_its_sync=("out.retain(|c| !c.syncs());", ""),
    the_key_is_another=("mix(salt ^ mix(t))", "mix(salt ^ t)"),
    the_highest_byte_first=(".to_le_bytes();\n    let from", ".to_be_bytes();\n    let from"),
    the_end_has_another_word=("&word(first + n)", "&word(first)"),
    the_beginning_has_another_word=("&word(at / 8)", "&word(at.div_ceil(8))"),
    what_is_cut_off_stays=("r.1 = r.1.min(n);", "r.1 = r.1.max(n);"),
    no_zeros_behind_a_longer_file=("self.0.push((old, n, From::Zeros));", "self.0.push((old, n, From::Stream(0)));"),
    what_lies_behind_a_write_is_lost=("self.0.append(&mut behind.0);", ""),
    any_right_for_a_new_name=("mode & (!bound | of & bound)", "{ let _ = (bound, of); *mode }"),
    what_is_removed_stays=("            Call::Remove { path, .. } => {\n                self.names.remove(path);\n", "            Call::Remove { .. } => {\n"),
)
COURSE = dict(
    the_second_start_is_the_first=("(Start::Second, rest)", "(Start::First, rest)"),
    noughts_in_a_plan=("Card::read(card).filter(|_| plain)", "Card::read(card).filter(|_| plain || card.len() > 1)"),
    a_room_that_the_kernel_refuses=("const NAMES: usize = 4096;", "const NAMES: usize = 8192;"),
    a_server_is_heard_before_there_is_one=("lines: Lines { over: true, ..Lines::default() }", "lines: Lines::default()"),
    a_look_that_may_write=("&ARGUMENTS[..ARGUMENTS.len() - write as usize]", "&ARGUMENTS[..ARGUMENTS.len() - 1]"),
    another_save_by_the_clock=('"--commit-interval",\n    "5",', '"--commit-interval",\n    "0",'),
    another_key=('"/bin/system.key"', '"/bin/system-disk.key"'),
    one_argument_less=('    "--fs-workers",\n    "4",\n', "", "[&str; 16]", "[&str; 14]"),
    its_lines_in_any_order=("if lines(self.lines.write)[..all].get(self.lines.past).is_none_or(|l| l.as_bytes() != line) {", "if !lines(self.lines.write)[..all].iter().any(|l| l.as_bytes() == line) {"),
    its_last_words_before_it_is_asked=("let all = if self.lines.asked { CLEAN } else { READY };", "let all = CLEAN;"),
    nobody_hears_it=("crate::Heard::Broken => void!(self, \"nobody can hear what the pool's server says.\"),", "crate::Heard::Broken => break,"),
    a_look_that_opens_for_writing=('ds=1, ro=1)" },', 'ds=1, ro=0)" },'),
    any_line=("                        if lines(self.lines.write)", "                        if line.starts_with(b\"stratumd: the scrub\") {\n                            continue;\n                        }\n                        if lines(self.lines.write)"),
    a_line_without_an_end=("if self.lines.line.len() <= 400 {", "if self.lines.line.len() <= 4000 {"),
    half_a_line_at_its_end=("if self.lines.over && !self.lines.line.is_empty() {", "if self.lines.over && self.lines.line.len() > 400 {"),
    nobody_has_the_clock=("        timely!(self, self.until.look(self.w));\n        self.listen()?;", "        self.listen()?;"),
    nobody_looks_at_the_warden=("if self.warden && !matches!(self.w.look(), Seen::Runs) {", "if self.warden && self.far.call > 99_999 {"),
    nobody_looks_at_the_cards_server=("if self.server && !self.w.quiet() {", "if self.server && self.far.call > 99_999 {"),
    nobody_looks_at_the_pools_server=("if self.pool && !matches!(self.w.server(), Seen::Runs) {", "if self.pool && self.far.call > 99_999 {"),
    a_late_answer_counts=("        let n = self.ask(job)?;\n        self.watch()?;\n        Some(n)", "        self.ask(job)"),
    an_opening_for_writing_is_not_noted=("        self.far.may = true;\n        let n = self.ask(Job::Part { which: SYSTEM", "        let n = self.ask(Job::Part { which: SYSTEM"),
    partition_2_may_be_written=("self.far.may = n != -READ_ONLY;", "self.far.may = false;"),
    partition_2_answers_anything=("        if n != -READ_ONLY {\n", "        if n >= 0 {\n"),
    a_partition_that_somebody_else_has=("if n != BUSY || !self.had || which != POOL", "if n != BUSY || which != POOL"),
    a_partition_is_waited_for_longer=("pub const FREED: u64 = 10 * SECOND;", "pub const FREED: u64 = 30 * SECOND;"),
    a_partition_is_not_waited_for=("pub const FREED: u64 = 10 * SECOND;", "pub const FREED: u64 = 0 * SECOND;"),
    a_partition_of_any_length=("        if n != wanted {\n            void!(self, \"partition", "        if n < 0 {\n            void!(self, \"partition"),
    nobody_waits_until_it_is_ready=("while self.lines.past < READY {", "while self.lines.past > READY {"),
    a_server_that_is_never_ready=('void!(self, "the pool\'s server does not say that it is ready.");', ""),
    halt_before_the_session_is_closed=('        self.zero(Job::PoolClose, "the session with the pool\'s server cannot be closed")?;\n', ""),
    a_good_end_is_a_surprise=("(self.pool, self.lines.asked) = (false, true);", "self.lines.asked = true;"),
    a_halt_that_was_refused_is_good=("if write && n == 0 {\n            self.far.halted", "if write {\n            self.far.halted"),
    the_last_steps_are_not_saved=("            self.far.saved = self.far.asked;\n", ""),
    any_answer_to_halt=('        if n != 0 {\n            void!(self, "the pool\'s server does not say', '        if n < 0 {\n            void!(self, "the pool\'s server does not say'),
    nobody_says_that_all_is_saved=('            self.w.say(format_args!("the pool\'s server answers that everything is saved."));\n', ""),
    its_last_words_are_not_waited_for=("Seen::Ended(0) if self.lines.over => break,", "Seen::Ended(0) => break,"),
    any_status=("Seen::Ended(0) if self.lines.over => break,", "Seen::Ended(_) if self.lines.over => break,"),
    no_word_at_its_end=("if self.lines.past != CLEAN {", "if self.lines.past < READY {"),
    only_the_lengths=("            if it != wanted {\n", "            if it.size != wanted.size {\n"),
    any_right=("mode: node.mode, uid: WHO", "mode: it.mode, uid: WHO"),
    any_group=("gid: WHO, id: it.id", "gid: it.gid, id: it.id"),
    any_number_of_links=("links: if node.body.is_none() { it.links } else { 1 }", "links: it.links"),
    one_file_with_two_names=("if met.contains(&it.id) {", "if met.contains(&it.id) && met.is_empty() {"),
    a_name_too_many=("                    None => void!(self, \"{folder} has a name", "                    None if name.len() < 30 => {}\n                    None => void!(self, \"{folder} has a name"),
    a_name_that_is_missing=("if let Some(name) = wanted.first() {", "if let Some(name) = wanted.get(99_999) {"),
    the_last_byte_is_not_compared=("if let Some(i) = differs(&want[..n], &self.room[..n]) {", "if let Some(i) = differs(&want[..n - 1], &self.room[..n - 1]) {"),
    nothing_is_compared=("if want == got { None } else {", "if want == got || got.len() > 1 { None } else {"),
    more_than_was_asked_for=("if n <= 0 || n as usize > asked {", "if n <= 0 {"),
    no_bytes_for_ever=("if n <= 0 || n as usize > asked {", "if n < 0 || n as usize > asked {"),
    a_file_that_goes_on=("        if n != 0 {\n            void!(self, \"{path} has to end", "        if n < 0 {\n            void!(self, \"{path} has to end"),
    a_writer_is_not_noted=("        self.far.may = true;\n        self.w.say(format_args!(\"partition 3 is opened for writing", "        self.w.say(format_args!(\"partition 3 is opened for writing"),
    the_film_is_behind_a_step=("self.far.call + 1));\n            shown(self.w);", "self.far.call + 1));"),
    the_film_is_behind_the_writer=("From here on something may be written.\"));\n        shown(self.w);", "From here on something may be written.\"));"),
    the_film_is_behind_the_close=("The session with the pool's server is closed.\"));\n            shown(self.w);", "The session with the pool's server is closed.\"));"),
    the_film_is_behind_halt=("is asked to save everything and to stop.\"));\n            shown(self.w);", "is asked to save everything and to stop.\"));"),
    the_film_is_behind_the_end=("the session with the card's server is closed.\"));\n        shown(self.w);", "the session with the card's server is closed.\"));"),
    the_pool_stays_as_it_was=("                pool.play(&call);\n", ""),
    a_step_is_saved_with_its_first_sync=("calls.iter().rposition(Call::syncs)", "calls.iter().position(Call::syncs)"),
    a_step_is_saved_when_it_begins=("if self.saves == Some(self.far.call) {", "if self.saves.is_some() {"),
    a_close_that_fails=('Call::Close => self.zero(Job::Close, "a close"),', "Call::Close => self.call(Job::Close).map(drop),"),
    a_call_counts_when_it_is_answered=("(self.far.asked, self.far.call) = (k, self.far.call + 1);\n        let n = self.ask(job)?;", "let n = self.ask(job)?;\n        (self.far.asked, self.far.call) = (k, self.far.call + 1);"),
    a_sync_that_failed_counts=("if syncs && n == wanted {", "if syncs {"),
    a_short_write_is_whole=("        if n != wanted {\n            void!(self, \"call {} has", "        if n < 0 {\n            void!(self, \"call {} has"),
    nobody_reads_back=("        self.look(plan, after, salt)?;\n", ""),
    no_health_behind_the_writer=("        self.health(true)?;\n        self.look(plan, after, salt)?;", "        self.look(plan, after, salt)?;"),
    no_health_before_the_writer=("        self.health(true)?;\n        // The Warden's", "        // The Warden's"),
    a_card_that_needed_help=("if whole { healthy(said) } else {", "if whole && !said.starts_with(b\"repeated=1 \") { healthy(said) } else {"),
    a_request_that_failed_for_good=("said.windows(10).any(|w| w == b\" failed=0 \")", "said.len() > 10"),
    no_answer_is_a_bad_card=('void!(self, "the card\'s server does not say how the card has done.")', 'void!(self, "that is no card to write to.")'),
    the_slot_has_not_stood=("while times == 0 || self.until.before - there < STANDING {", "while times == 0 {"),
    nobody_asks_for_the_leave=("        leave(&mut self.until, self.w)?;\n", ""),
    the_last_look_has_no_time_of_its_own=("        timely!(self, self.until.next(self.w, READING));\n        self.health(true)?;", "        self.health(true)?;"),
    nothing_has_to_start=("        if !self.w.start() {", "        if !self.w.start() && self.far.call > 99_999 {"),
    a_server_that_cannot_be_started=("        if !self.w.serve(write) {", "        if !self.w.serve(write) && self.far.call > 99_999 {"),
    a_step_without_a_save_looks_like_any_other=('let with = if last.is_some() { "" }', 'let with = if last.is_some() || k > 0 { "" }'),
    nobody_knows_how_the_warden_ended=("                Seen::Lost => void!(self, \"nobody can say how the Warden ended.\"),", "                Seen::Lost => break,"),
    nobody_knows_who_still_runs=("                None => break,\n            }\n        }\n        let who", "                None => return true,\n            }\n        }\n        let who"),
    the_warden_is_told_of_behind_a_write_only=("if over && !well {", "if over && may && !well {"),
    the_list_has_no_time_of_its_own=("        timely!(self, self.until.next(self.w, WRITING));\n", ""),
    the_end_of_the_cards_server_is_a_surprise=("(self.server, self.warden) = (false, false);\n        self.zero", "self.warden = false;\n        self.zero"),
    the_end_of_the_warden_is_a_surprise=("(self.server, self.warden) = (false, false);\n        self.zero", "self.server = false;\n        self.zero"),
    the_warden_ends_with_anything=("                Seen::Ended(0) => break,\n                Seen::Ended(n) => void!(self, \"the Warden", "                Seen::Ended(0..=9) => break,\n                Seen::Ended(n) => void!(self, \"the Warden"),
    somebody_is_left_at_the_end=("        if !self.nobody() {\n            return None;\n        }\n", ""),
    it_is_not_killed=("        self.w.kill();\n", ""),
    a_request_that_is_under_way=("if self.busy && self.patiently(Job::Close).is_none() {", "if self.busy && self.far.call > 99_999 {"),
    a_card_with_a_failed_request_is_known=("(!may || self.health(false).is_some())", "(!may || self.health(false).is_some() || closed)"),
    the_session_stays_open=("let left = !self.busy && self.patiently(Job::CardClose).is_some();", "let left = !self.busy;"),
    a_warden_that_was_not_in_order_is=("let well = matches!(with, Some(Seen::Ended(0)));", "let well = with.is_some();"),
    the_pools_server_may_have_ended_or_not=("ended && whole && gone && well && nobody", "whole && gone && well && nobody"),
    the_cards_server_may_have_ended_or_not=("ended && whole && gone && well && nobody", "ended && whole && well && nobody"),
    somebody_may_be_left=("ended && whole && gone && well && nobody", "ended && whole && gone && well"),
    early_is_known=("let known = good || r.stop();", "let known = r.stop() || !good;"),
    less_patience=("pub const PATIENT: u32 = 600;", "pub const PATIENT: u32 = 6;"),
    less_time_to_close=("pub const CLOSING: u64 = 120 * SECOND;", "pub const CLOSING: u64 = 60 * SECOND;"),
    more_time_to_close=("pub const CLOSING: u64 = 120 * SECOND;", "pub const CLOSING: u64 = 1200 * SECOND;"),
    less_time_to_halt=("pub const HALTING: u64 = 300 * SECOND;", "pub const HALTING: u64 = 120 * SECOND;"),
    more_time_to_halt=("pub const HALTING: u64 = 300 * SECOND;", "pub const HALTING: u64 = 3000 * SECOND;"),
    nobody_says_who_does_not_end=("self.until.next(self.w, SOON + FREED)", "self.until.next(self.w, SOON)"),
    more_time_to_end=("pub const SOON: u64 = 60 * SECOND;", "pub const SOON: u64 = 600 * SECOND;"),
    more_time_for_the_list=("pub const WRITING: u64 = 1800 * SECOND;", "pub const WRITING: u64 = 18_000 * SECOND;"),
)
# What the other thread does.
WORK = dict(
    a_look_has_the_card_to_write=("if *write { how::BOTH } else { how::READ }", "how::BOTH"),
    a_refusal_is_any_error=("None => (*self.kernel.card()[*which]).min(IO),", "None => IO,"),
    a_partition_that_nobody_knows_the_length_of=("None => (*self.kernel.card()[*which]).min(IO),", "None => (*self.kernel.card()[*which]).min(0),"),
    the_session_goes_with_a_partition=("Job::PartClose => self.of_card(2),", "Job::PartClose => self.of_card(4),"),
    the_connection_to_the_card_stays_open=("Job::CardClose => self.of_card(4),", "Job::CardClose => self.of_card(3),"),
    what_was_closed_is_closed_again=("let fd = core::mem::replace(self.kernel.card()[i], SHUT);", "let fd = *self.kernel.card()[i];"),
    the_kernel_keeps_pages=("self.kernel.attach(connection, how::LOOSE)", "self.kernel.attach(connection, 0)"),
    the_connection_to_the_pool_stays_open=("worst([keep(&mut self.pool, root), self.kernel.close(connection)])", "keep(&mut self.pool, root)"),
    a_name_that_was_there=("(how::WRITE | how::NEW, *mode)", "(how::WRITE, *mode)"),
    a_folder_is_made_as_a_file=("mode | how::DIR", "*mode"),
    a_look_opens_a_file_to_write=("if *write { how::WRITE } else { how::READ }", "how::WRITE"),
    every_write_at_the_beginning=("self.kernel.write(self.file, room, *at)", "self.kernel.write(self.file, room, *at * 0)"),
    every_read_at_the_beginning=("self.kernel.read(self.file, room, *at)", "self.kernel.read(self.file, room, *at * 0)"),
    a_record_with_the_highest_byte_first=("from.to_le_bytes()", "from.to_be_bytes()"),
    a_move_back=("self.kernel.rename((here, old), (there, new))", "self.kernel.rename((there, new), (here, old))"),
    a_move_to_nowhere=("match worst([here, there]) {", "match worst([here]) {"),
    a_close_that_nobody_hears_of=("worst([n, self.close(here), self.close(there)])", "{\n                    let _ = (self.close(here), self.close(there));\n                    n\n                }"),
    a_folder_stays_open=("worst([n, self.close(folder)])", "n"),
    a_folder_is_removed_as_a_file=("if *dir { how::REMOVE_DIR } else { 0 }", "0"),
    a_folder_is_opened_to_be_read=("below(folder), how::PATH)", "below(folder), how::READ)"),
    the_session_with_the_pool_stays_open=("worst([file, self.close(pool)])", "{\n                    let _ = pool;\n                    file\n                }"),
    a_file_stays_open_with_its_session=("let file = self.close_file();", "let file = 0;"),
    another_server_is_stopped=("if server.pid()? != Some(pid) {", "if server.pid()?.is_none_or(|n| n == 0 && pid > 0) {"),
    a_halt_that_failed_is_good=("        server.halt()\n", "        server.halt().or(Ok(()))\n"),
    no_errno_is_a_good_answer=("|errno| IO.min(errno)", "|errno| errno"),
    the_root_has_no_name=('"" => ".",', '"" => "",'),
    only_the_last_answer_counts=("all.into_iter().find(|n| *n < 0).unwrap_or(0)", "all.into_iter().last().unwrap_or(0)"),
    an_errno_is_a_descriptor=("    if fd >= 0 {\n        *place = fd;\n    }\n", "    *place = fd;\n"),
)


def rustc(src: pathlib.Path, exe: pathlib.Path) -> str:
    made = subprocess.run(["rustc", "--edition", "2021", "-Copt-level=1", "-Ccodegen-units=4", "-Awarnings", "-Cdebug-assertions=on", "--test", str(src / "lib.rs"), "-o", str(exe)], text=True, capture_output=True)
    return made.stderr[:3000] if made.returncode else ""


def run(exe: pathlib.Path, *which: str) -> tuple[int, str]:
    try:
        ran = subprocess.run(["/bin/sh", "-c", 'ulimit -t 400; ulimit -v 3000000 2>/dev/null; exec "$0" "$@"', str(exe), "pool::", *which], text=True, capture_output=True, timeout=hostc.PATIENCE)
    except subprocess.TimeoutExpired:
        return -1, "it does not end"
    with exe.with_suffix(".txt").open("a") as log:
        log.write(ran.stdout + ran.stderr)
    good = re.search(r"test result: ok\. (\d+) passed; 0 failed", ran.stdout)
    if ran.returncode == 0 and good:
        return int(good[1]), ""
    return -1, " ".join(re.findall(r"^test pool::(?:\w+::)*(\w+) \.\.\. FAILED$", ran.stdout, re.M)) or f"rc {ran.returncode}"


def steps(source: str) -> str:
    """The two tables of the text beside the two of the program."""
    long = "/one/long-" + "".join(chr(97 + j % 26) for j in range(250))
    text = TEXT.read_text()
    bad = []
    for name, title in (("ONE", "## 4. "), ("TWO", "## 5. ")):
        part = text.split(title, 1)[1].split("\n## ", 1)[0].replace("`/one/`LONG", f"`{long}`")
        wanted = [(int(k), word, *re.findall(r"`([^`]+)`", args), *map(int, re.sub(r"`[^`]*`", "", args).split())) for k, word, args in re.findall(r"^\| (\d+) \| ([A-Z]+) \| (.*) \|$", part, re.M)]
        table = re.search(rf"^const {name}: \[Step; (\d+)\] = \[\n(.*?)^\];", source, re.M | re.S)
        has = [(k, word.upper(), *(long if a == "LONG" else a.strip('"') if a.startswith('"') else int(a.replace("_", "")) for a in args.split(", "))) for k, (word, args) in enumerate(re.findall(r"^    (\w+)\((.*)\),$", table[2], re.M), 1)]
        if len(wanted) != int(table[1]) or has != wanted:
            bad.append(f"{name}: {next((pair for pair in zip(wanted, has) if pair[0] != pair[1]), (len(wanted), len(has)))}")
    if f'"{long}"' not in source and f'"/one/long-' not in source:
        bad.append("LONG is not there")
    return "; ".join(bad)


def arguments(source: str) -> str:
    """joey's arguments for a pool on a card, put together from its own source, without the one that the program leaves out."""
    joey = JOEY.read_text()

    def words(text: str) -> list[str]:
        return [w for w in "".join(re.findall(r'"((?:[^"\\]|\\.)*)"', text)).split("\\0") if w]

    def found(what: str) -> str:
        if len(got := re.findall(what, joey, re.S)) != 1:
            raise ValueError(f"joey.c has {what!r} {len(got)} time(s)")
        return got[0]

    try:
        given = words(found(r'given\[\] = ((?:"[^"]*"\s*)+);'))
        tail = words(found(r'static const char sd_tail\[\] =\s*((?:"[^"]*"\s*)+);'))
        after = words(found(r'static const char after\[\] = ("[^"]*");')) + [found(r"#define SAVE_AFTER_S (\d+)")]
        found(r'card\[\] = ("stratumd\\0card")')
    except ValueError as e:
        return str(e)
    at = tail.index("--corvus-socket")
    wanted = ["card/3", *given, *tail[:at], *tail[at + 2:], *after, "--read-only"]
    table = re.search(r"^pub const ARGUMENTS: \[&str; \d+\] = \[\n(.*?)^\];", source, re.M | re.S)
    has = re.findall(r'^    "([^"]*)",$', table[1], re.M)
    return "" if has == wanted else f"joey has {wanted}, and the program {has}"


def main() -> int:
    logs, mutants = hostc.arguments(__doc__, "rustc")
    sources = {"list.rs": LIST, "course.rs": COURSE, "work.rs": WORK}
    text = {name: (SOURCE / "pool" / name).read_text() for name in sources}
    for name, faults in sources.items():
        if lost := [n for n, f in faults.items() if any(text[name].count(old) != 1 for old in f[::2])]:
            print(f"FAIL: these faults do not find their text once in {name}: {lost}")
            return 1
    every = [name for faults in sources.values() for name in faults]
    if len(every) != len({*every}):
        print("FAIL: a name stands for two faults")
        return 1
    for why in (steps(text["list.rs"]), arguments(text["course.rs"])):
        if why:
            print(f"FAIL: {why}")
            return 1
    if why := rustc(SOURCE, logs / "board-pool"):
        print(f"FAIL: it does not compile\n{why}")
        return 1
    passed, red = run(logs / "board-pool")
    if passed != TESTS:
        print(f"FAIL board-pool: {red or f'{passed} tests ran, and {TESTS} are here'}\n{(logs / 'board-pool.txt').read_text()[-3000:]}")
        return 1
    broken: list[str] = []

    def plant(name: str) -> str:
        where = next(w for w, faults in sources.items() if name in faults)
        fault, source = sources[where][name], text[where]
        for old, new in zip(fault[::2], fault[1::2]):
            source = source.replace(old, new)
        if why := {"list.rs": steps, "course.rs": arguments}.get(where, lambda _: "")(source):
            return f"beside the text: {why}"
        there = logs / name
        shutil.copytree(SOURCE, there)
        (there / "pool" / where).write_text(source)
        exe = logs / f"{name}.exe"
        try:
            if why := rustc(there, exe):
                broken.append(name)
                print(f"{name} does not compile\n{why}", flush=True)
                return ""
            # The one test with its thousands of starts is asked when no other one sees it.
            return run(exe, "--skip", "whatever_goes_wrong")[1] or run(exe, "whatever_goes_wrong")[1]
        finally:
            shutil.rmtree(there)
            exe.unlink(missing_ok=True)

    i, n = map(int, os.environ.get("PART", "1/1").split("/"))
    unseen, every = [], every[i - 1::n]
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
