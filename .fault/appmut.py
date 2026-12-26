#!/usr/bin/env python3
# appmut.py <root> <part> <of>: planted faults in the Mac app, one after another, each with the tests that have to turn red. appmut.py <root> check: only the anchors.
import re, subprocess, sys, time
S, D, L, M, U = ("macrunner/app/src/%s.rs" % n for n in ("saved", "display", "seal", "main", "updates"))
F = [
 ("none", S, "", "", []),
 ("room-is-not-looked-at-first", S, "        self.room()?;\n        self.begin()", "        self.begin()", ["a_state_leaves_room_on_the_macs_disk"]),
 ("room-is-looked-at-once", S, "            self.until = LOOK;", "            self.until = 1 << 40;", ["a_state_leaves_room_on_the_macs_disk"]),
 ("any-disk-is-the-states", S, "            if let Some(why) = now.differs(&page) {\n                return Err(why.into());", "            if let Some(why) = now.differs(&page).filter(|w| w.is_empty()) {\n                return Err(why.into());", ["a_disk_that_changed_since_the_memory_was_out_has_no_state"]),
 ("a-refused-key-is-for-good", S, "            ErrorKind::InvalidData => No::Never(e.to_string()),\n            _ => refused(e),", "            _ => No::Never(e.to_string()),", ["what_refuses_now_takes_nothing_away"]),
 ("a-refused-file-is-for-good", S, '            ErrorKind::NotFound => No::Never("its memory is not there".into()),\n            _ => refused(e),', "            _ => No::Never(e.to_string()),", ["what_refuses_now_takes_nothing_away"]),
 ("a-lost-key-is-asked-about", S, '            ErrorKind::NotFound => No::Never("its key is not in the keychain".into()),\n', "", ["a_state_whose_key_is_lost_or_whose_bytes_are_not_its_own_says_so"]),
 ("every-key-is-old", S, "            names.retain(|n| !wanted.contains(n));", "            names.retain(|_| !wanted.is_empty() || true);", ["a_key_stays_for_as_long_as_a_machine_of_any_system_waits_for_it"]),
 ("a-page-that-cannot-be-read-wants-none", S, "                Err(e) => return Err(e),\n            }\n        }\n        Ok(all)", "                Err(_) => {}\n            }\n        }\n        Ok(all)", ["a_key_stays_for_as_long_as_a_machine_of_any_system_waits_for_it"]),
 ("the-list-forgets-a-key-that-stays", S, "                Err(e) if e.kind() == ErrorKind::PermissionDenied => {\n                    eprintln!", "                Err(e) if e.kind() != ErrorKind::NotFound => {\n                    eprintln!", ["a_key_that_cannot_be_deleted_now_is_in_nobodys_way_and_is_deleted_later"]),
 ("the-list-keeps-what-is-never-deleted", S, "                Err(e) if e.kind() == ErrorKind::PermissionDenied => {\n                    eprintln!", "                Err(e) if e.kind() == ErrorKind::NotFound => {\n                    eprintln!", ["a_key_that_is_never_deleted_is_not_asked_for_again"]),
 ("anothers-item-is-like-any-error", S, "                ANOTHERS => ErrorKind::PermissionDenied,\n", "", ["a_key_that_is_never_deleted_is_not_asked_for_again"]),
 ("the-list-forgets-nothing", S, "all.retain(|n| *n != name)", "all.retain(|_| !name.is_empty())", ["a_key_that_cannot_be_deleted_now_is_in_nobodys_way_and_is_deleted_later", "a_machine_is_put_away_and_taken_out_once"]),
 ("the-list-does-not-have-the-key", S, "        self.list(|names| names.push(name.clone()))?;\n", "", ["what_a_crash_left_is_no_machine_and_leaves_no_key"]),
 ("the-reason-is-not-kept", S, "        if let Some(why) = why {\n            self.keep_why", "        if let Some(why) = why.filter(|w| w.is_empty()) {\n            self.keep_why", ["why_a_state_was_thrown_away_is_kept_until_it_is_told"]),
 ("the-reason-of-one-that-goes-on", S, "if there { LOST } else { STATE }", 'if there { "none" } else { STATE }', ["why_a_state_was_thrown_away_is_kept_until_it_is_told"]),
 ("a-state-that-was-used-stays", S, "        gone(&self.dir.join(PAGE))?;\n        flush", "        flush", ["a_machine_is_put_away_and_taken_out_once"]),
 ("used-though-it-was-spoiled", S, "        let n = end(&mut self.copy).map_err(spoiled)?;", "        let n = end(&mut self.copy).unwrap_or(0);", ["a_state_whose_key_is_lost_or_whose_bytes_are_not_its_own_says_so"]),
 ("the-keychains-error-has-no-words", S, '        Some(words) => format!("{words} ({status})"),', '        Some(_) => format!("({status})"),', ["the_keychains_errors_have_words"]),
 ("two-pieces-under-one-stream", L, "        counter[..8].copy_from_slice(", "        counter[8..].copy_from_slice(", ["a_sealed_stream_is_what_others_make_of_it"]),
 ("the-sum-is-over-the-plain-bytes", L, "        pieces.cipher(piece)?;\n        to.write_all(&word.to_le_bytes())?;\n        to.write_all(piece)?;\n        to.write_all(&pieces.sum(word, piece))?;", "        let sum = pieces.sum(word, piece);\n        pieces.cipher(piece)?;\n        to.write_all(&word.to_le_bytes())?;\n        to.write_all(piece)?;\n        to.write_all(&sum)?;", ["a_sealed_stream_is_what_others_make_of_it"]),
 ("whatever-it-stopped-for", D, '            Ok(Some("paused")) => {}', "            Ok(Some(how)) if !how.is_empty() => {}", ["a_machine_that_cannot_be_put_away_runs_on_and_the_reason_is_told"]),
 ("a-silent-qemu-stands-still", D, "                return Err(self.stays(why));", "                return Err(why);", ["a_machine_that_cannot_be_put_away_runs_on_and_the_reason_is_told"]),
 ("it-goes-on-without-its-memory", D, "        self.away = out.is_ok();\n", "", ["a_machine_whose_memory_is_out_is_not_told_to_go_on"]),
 ("it-never-goes-on-again", D, "                self.away = false;\n", "", ["a_machine_whose_memory_is_out_is_not_told_to_go_on"]),
 ("a-failed-save-keeps-it", D, "        self.away = out.is_ok();\n", "        self.away = true;\n", ["a_machine_that_cannot_be_put_away_runs_on_and_the_reason_is_told"]),
 ("the-same-size-again", D, "            width_mm: self.width_mm ^ 1,", "            width_mm: self.width_mm,", ["another_size_differs_and_shows_the_same_pixels"]),
 ("a-leftover-is-asked-about-for-ever", S, "        self.sweep([PART, if there", "        gone(&self.dir.join(PART))?;\n        self.sweep([PART, if there", ["a_leftover_that_cannot_be_deleted_is_no_machine_and_in_nobodys_way"]),
 ("a-key-elsewhere-is-gone", S, "        if !self.keys.has(name) {", "        if !self.keys.has(name) && name.is_empty() {", ["a_key_that_is_kept_elsewhere_is_not_one_that_is_gone"]),
 ("a-key-elsewhere-is-old", S, "        names.retain(|n| self.keys.has(n));\n", "", ["a_key_that_is_kept_elsewhere_is_not_one_that_is_gone"]),
 ("it-runs-beside-one-that-waits", S, "        match system.join(PAGE).try_exists()? {", "        match system.join(PART).try_exists()? {", ["a_run_without_a_place_does_not_run_beside_a_machine_that_waits"]),
 ("a-qemu-that-ended-is-for-good", S, "            (_, None) => No::Now(", "            (_, None) => No::Never(", ["a_program_that_ends_while_it_reads_takes_nothing_away"]),
 ("what-qemu-refuses-is-asked-about", S, "            (_, Some(why)) => No::Never(why),", "            (_, Some(why)) => No::Now(why),", ["a_program_that_ends_while_it_reads_takes_nothing_away"]),
 ("a-disk-that-does-not-read-is-for-good", S, "        ErrorKind::InvalidData => No::Never(e.to_string()),\n        _ => No::Now(e.to_string()),", "        _ => No::Never(e.to_string()),", ["what_refuses_now_takes_nothing_away"]),
 ("why-it-was-not-kept-goes-nowhere", S, "            self.place.throw_away(Some(why)).ok();", "            self.place.throw_away(Some(why).filter(|w| w.is_empty()).map(|x| x.as_str())).ok();", ["a_disk_that_changed_since_the_memory_was_out_has_no_state"]),
 ("a-machine-that-stands-still-says-nothing", D, "(&done, self.paused.upgrade()) {", "(&done, self.paused.upgrade().filter(|_| false)) {", ["a_machine_that_is_not_run_again_is_told_as_a_pause"]),
 ("a-qemu-that-is-gone-has-refused", D, "            told(Err(QmpError::Io(same)));", "            told(Err(QmpError::Refused(same.to_string())));", ["a_machine_that_cannot_be_put_away_runs_on_and_the_reason_is_told"]),
 ("a-close-beside-a-quit", M, "        if self.leaving {\n", "        if self.leaving && self.asked {\n", ["what_becomes_of_the_machine_when_its_window_is_closed"]),
 ("a-machine-that-is-read-is-saved", M, "        } else if self.reads && !self.update {\n", "        } else if self.reads && !self.update && !self.runs {\n", ["what_becomes_of_the_machine_when_its_window_is_closed"]),
 ("a-machine-that-stands-still-is-saved", M, "        } else if !self.runs || self.asked {\n", "        } else if self.asked {\n", ["what_becomes_of_the_machine_when_its_window_is_closed"]),
 ("a-close-over-a-question", M, "        } else if !self.runs || self.asked {\n", "        } else if !self.runs {\n", ["what_becomes_of_the_machine_when_its_window_is_closed"]),
 ("opengl-goes-to-the-disk", M, "        } else if self.gl {\n", "        } else if self.gl && self.asked {\n", ["what_becomes_of_the_machine_when_its_window_is_closed"]),
 ("a-machine-stays-saved-for-the-next-version", M, "        } else if self.reads && !self.update {\n", "        } else if self.reads {\n", ["what_becomes_of_the_machine_when_its_window_is_closed"]),
 ("a-machine-is-saved-for-the-next-version", M, "        } else if self.update {\n", "        } else if self.update && self.asked {\n", ["what_becomes_of_the_machine_when_its_window_is_closed"]),
 ("a-close-under-an-update-asks-nothing", M, "            Closing::Ask\n", "            Closing::Quit\n", ["what_becomes_of_the_machine_when_its_window_is_closed"]),
 ("sparkle-does-not-find-the-method", U, "#[unsafe(method(updater:didAbortWithError:))]", "#[unsafe(method(updater:didAbortWithErrors:))]", ["a_version_that_does_not_come_is_not_waited_for"]),
 ('an-update-that-is-there-is-not-known', U, '            self.ivars().is(true);\n', '', ['a_version_that_does_not_come_is_not_waited_for']),
 ('an-update-that-was-refused-is-waited-for', U, '            if self.ivars().is(false) {\n', '            if self.ivars().is(true) {\n', ['a_version_that_does_not_come_is_not_waited_for']),
 ('nobody-hears-of-an-update', U, '        if news {\n            (self.changed)();\n        }\n', '', ['a_version_that_does_not_come_is_not_waited_for']),
 ('everybody-hears-of-no-news', U, '        if news {\n            (self.changed)();\n        }\n', '        (self.changed)();\n', ['a_version_that_does_not_come_is_not_waited_for']),
 ('nobody-knows-of-a-save-cut-short', S, '        self.keep_why(CUT_SHORT);\n', '', ['what_a_crash_left_is_no_machine_and_leaves_no_key']),
 ('a-machine-that-is-gone-is-not-told-of', S, '        self.ends(Some(why));\n', '        self.ends(Some(why).filter(|w| w.is_empty()));\n', ['a_machine_that_ends_while_it_is_put_away_is_told_of']),
 ('one-that-was-saved-was-cut-short', S, '            Ok(()) => self.place.told(),\n', '            Ok(()) => {}\n', ['a_machine_that_ends_while_it_is_put_away_is_told_of']),
 ('one-that-goes-on-was-cut-short', S, '        let why = self.ends(None);\n        self.place.told();\n', '        let why = self.ends(None);\n', ['a_machine_that_goes_on_after_all_leaves_nothing']),
 ('a-page-that-is-gone-is-asked-about', S, 'try_exists(), Ok(false)) => {\n                Err(No::Never(', 'try_exists(), Ok(false)) => {\n                Err(No::Now(', ['a_state_whose_page_is_gone_is_not_asked_about']),
 ('a-page-that-stays-is-for-good', S, 'self.place.dir.join(PAGE).try_exists(), Ok(false))', 'self.place.dir.join(PAGE).try_exists(), Ok(_))', ['a_state_whose_page_is_gone_is_not_asked_about']),
 ('a-quit-has-no-end', M, 'Leaving::Asked | Leaving::Saving { quit: true } | Leaving::Over => Then::Ends,', 'Leaving::Asked | Leaving::Over => Then::Ends,\n            Leaving::Saving { quit: true } => Then::Asks,', ['what_becomes_of_the_app_when_its_machine_is_gone']),
 ('the-app-ends-and-nobody-asked', M, 'Leaving::No | Leaving::Saving { quit: false } => Then::Asks,', 'Leaving::No => Then::Asks,\n            Leaving::Saving { quit: false } => Then::Ends,', ['what_becomes_of_the_app_when_its_machine_is_gone']),
 ('a-silent-qemu-is-gone', D, '!matches!(e.kind(), TimedOut | WouldBlock)', '!matches!(e.kind(), WouldBlock)', ['what_becomes_of_a_state_is_not_said_by_a_qemu_that_is_gone']),
 ('a-qemu-that-is-gone-has-a-word', D, '            QmpError::Io(_) => None,\n        }\n    }\n}\n', '            QmpError::Io(e) => Some(e.to_string()),\n        }\n    }\n}\n', ['what_becomes_of_a_state_is_not_said_by_a_qemu_that_is_gone']),
]
def text(p): return open(p, encoding="utf-8").read()
def main():
    root = sys.argv[1]
    names = [n for f in (S, D, L, M, U) for n in re.findall(r"#\[test\]\s+(?:#\[[^\n]*\]\s+)*fn (\w+)", text(f"{root}/{f}"))]
    bad = 0
    for n, f, old, new, red in F:
        c = text(f"{root}/{f}").count(old) if old else 1
        lost = [r for r in red if r not in names]
        if c != 1 or lost: bad += 1; print(f"ANCHOR {n}: {c} places, no test {lost}")
    print(f"{len(F) - 1} faults, {bad} bad anchors")
    if bad or sys.argv[2] == "check": return 1 if bad else 0
    part, of = int(sys.argv[2]), int(sys.argv[3])
    for i, (n, f, old, new, red) in enumerate(F):
        if i and i % of != part: continue
        p = f"{root}/{f}"; was = text(p); t0 = time.time()
        if old: open(p, "w", encoding="utf-8").write(was.replace(old, new))
        try:
            r = subprocess.run(["cargo", "test", "--locked", "--no-fail-fast", "--", "saved::", "seal::", "display::", "updates::", "what_becomes"], cwd=f"{root}/macrunner/app", stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace", timeout=900)
        except subprocess.TimeoutExpired: r = None
        open(p, "w", encoding="utf-8").write(was)
        out = r.stdout if r else ""
        failed = sorted(set(re.findall(r"^test (?:\w+::)*(\w+) \.\.\. FAILED", out, re.M))); ran = re.search(r"test result: .*", out)
        ok = ran and ((r.returncode == 0 and not failed) if not old else set(red) <= set(failed))
        bad += not ok
        print(f"{'ok ' if ok else 'BAD'} {n}: red {len(failed)}{' also ' + ' '.join(x for x in failed if x not in red) if set(failed) - set(red) else ''}; {time.time() - t0:.0f} s", flush=True)
        if not ok: print("\n".join(l for l in (out.splitlines() if r else ["no end in 900 s"]) if re.search(r"^error|panicked|FAILED|test result|-->", l))[:3000], flush=True)
    print(f"faults: {'all right' if not bad else str(bad) + ' NOT right'}"); return 1 if bad else 0
sys.exit(main())
