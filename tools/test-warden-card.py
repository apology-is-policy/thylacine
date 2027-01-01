#!/usr/bin/env python3
"""Exercise Warden's writable, owner-only and RAM comparison profiles without a guest.

The CM4 fixture is the kernel board tests' tree. The broker and cardfs parsers,
grant resolution, descriptor codec and power-key probe decision are real.
Stub out process and hardware operations. Pass --mutants to plant faults one
by one. Build into a temporary directory with the selected host rustc.
"""
from pathlib import Path
import argparse
import os
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import fdt

TOOLS = Path(__file__).resolve().parent
USR = TOOLS.parent / 'usr'
WARDEN = USR / 'warden/src'


def tree(out):
    source = (TOOLS / 'host-tests/dtb/uconsole-cm4.dts').read_text()
    tokens, _ = fdt.decode(fdt.encode(*fdt.parse(source)))
    path = out
    for kind, *data in tokens:
        if kind == 'node':
            path = path / data[0]
            path.mkdir()
        elif kind == 'prop':
            (path / data[0]).write_bytes(data[1])
        elif kind == 'end':
            path = path.parent


# Each mutant must build and fail the named test. A syntax error, timeout
# or unrelated test failure is not evidence that the regression was caught.
MUTANTS = [
    ('write-back-probe', 'if probe.last < start.last {', 'if false {',
     'owner::write_probe_cannot_predate_owner'),
    ('write-saturate-dwell', '.checked_add(MIN_READ_NS)\n        .ok_or("write clock overflow")?',
     '.saturating_add(MIN_READ_NS)', 'owner::write_dwell_deadline_must_fit'),
    ('write-reject-last-dwell', '.checked_add(MIN_READ_NS)', '.checked_add(MIN_READ_NS + 1)',
     'owner::write_dwell_deadline_must_fit'),
    ('write-stale-publication', 'last < checked || last - checked >= CHECK_NS', 'last < checked',
     'owner::write_publication_checks_answer_age'),
    ('write-back-publication', 'last < checked || last - checked >= CHECK_NS',
     'last.saturating_sub(checked) >= CHECK_NS', 'owner::write_publication_checks_answer_age'),
    ('write-stale-leave', 'at < checked || at - checked >= CHECK_NS', 'at < checked',
     'owner::write_leave_checks_answer_age'),
    ('write-back-leave', 'at < checked || at - checked >= CHECK_NS',
     'at.saturating_sub(checked) >= CHECK_NS', 'owner::write_leave_checks_answer_age'),
    ('write-back-idle', 'if now < last {\n            return Err("write watch clock reversed");',
     'if false {\n            return Err("write watch clock reversed");', 'owner::write_watch_checks_idle_clock'),
    ('write-stalled', 'if last <= now {\n                return Err("write watch clock stalled");',
     'if last < now {\n                return Err("write watch clock stalled");', 'owner::write_watch_checks_idle_clock'),
    ('write-back-poll', 'if last <= now {\n                return Err("write watch clock stalled");',
     'if last == now {\n                return Err("write watch clock stalled");', 'owner::write_watch_checks_idle_clock'),
    ('write-without-dwell', 'MIN_READ_NS: u64 = 30_000 * MS', 'MIN_READ_NS: u64 = 29_000 * MS',
     'owner::write_refusal_stops_before_grant'),
    ('write-reuse-renewal', 'if granting {', 'if matches!(request, Request::Pending) {',
     'owner::write_grant_needs_a_new_answer'),
    ('write-without-live-server', '            server.live()\n        }\n    }\n}',
     '            let _ = server.ended()?; Ok(())\n        }\n    }\n}', 'owner::write_refusal_stops_before_grant'),
    ('write-aliased-stdin', 'a != b && a != n && b != n && empty_pipes(0, 1)', 'empty_pipes(0, 1)',
     'owner::write_entry_requires_private_ram_and_pipes'),
    ('write-accept-twice', 'n != 1 || bytes[0]', 'n < 1 || bytes[0]',
     'owner::write_refusal_stops_before_grant'),
    ('write-ignore-surplus', 'if matches!(self, Self::Closed) {', 'if self.granted() {',
     'owner::write_watch_continues_through_final_answer'),
    ('write-late-withdrawal', 'pair.withdraw();\n    published.map_err', 'published.map_err',
     'owner::write_grant_needs_a_new_answer'),
    ('write-ignore-final', 'if server.0.is_none() {\n            // A clean server exit',
     'if server.0.is_none() { return Ok(()); }\n        if server.0.is_none() {\n            // A clean server exit',
     'owner::write_watch_continues_through_final_answer'),
    ('pool-old-clock', 'let words = [String::from(hz), String::from(mv)];',
     'let words = [String::from("emmc2-hz=71000000-140000000"), String::from(mv)];',
     'owner::pool_startup_unwinds_in_reverse'),
    ('pool-unordered-clock', 'use libthyla_rs::time::ordered_monotonic_ns;',
     'use libthyla_rs::time::monotonic_ns as ordered_monotonic_ns;',
     'owner::pool_checks_adjacent_counter_samples'),
    ('pool-backward-handoff', 'checked == 0 || now < checked ||', 'checked == 0 ||',
     'owner::pool_checks_adjacent_counter_samples'),
    ('pool-backward-idle', 'if now < last { return Err("owner watch clock reversed"); }',
     '', 'owner::pool_checks_adjacent_counter_samples'),
    ('pool-backward-challenge', 'if deadline.last < now {', 'if false {',
     'owner::pool_checks_adjacent_counter_samples'),
    ('pool-console-wait', 'drop(pipes.stop);', 'say!("waiting"); drop(pipes.stop);',
     'owner::pool_describes_loss_only_after_join'),
    ('pool-log-before-join', 'drop(worker);\n        let why',
     'say!("slot watch ended"); drop(worker);\n        let why',
     'owner::pool_describes_loss_only_after_join'),
    ('pool-panic-console', 'libthyla_rs::last_words::withhold();', '',
     'owner::pool_describes_loss_only_after_join'),
    ('pool-discard-reason', '*state.reason.lock() = Some(why);', '',
     'owner::pool_describes_loss_only_after_join'),
    ('pool-mislabel-refusal', 'if owner.completion()?.is_some() {', 'if owner.ended()? {',
     'owner::pool_describes_loss_only_after_join'),
    ('pool-mislabel-reap', '"reaped"', '"untracked"',
     'owner::pool_reports_owner_fate_after_worker_fault'),
    ('pool-mislabel-lost-wait', '"untracked"\n        };', '"reaped"\n        };',
     'owner::pool_reports_owner_fate_after_worker_fault'),
    ('pool-mislabel-lost-report', '"untracked"\n            };', '"exited"\n            };',
     'owner::pool_reports_owner_fate_after_worker_fault'),
    ('pool-log-cancellation', 'if cancelled { return Ok(()); }', '',
     'owner::pool_renews_through_thirty_seconds_of_silence_on_console'),
    ('pool-miss-withdrawal', 'watch_on(ps, &pipes.output, PollTimeout::Zero)?;\n                return Err("cannot ask live owner");',
     'return Err("cannot ask live owner");', 'owner::pool_describes_loss_only_after_join'),
    ('pool-ignore-setup-leak', 'if Arc::get_mut(&mut pending.reason).is_none() {',
     'if false {', 'owner::pool_join_failure_exits_without_console'),
    ('pool-ignore-join', 'if self.0.shutdown().is_err() {',
     'let _ = self.0.shutdown(); if false {', 'owner::pool_join_failure_exits_without_console'),
    ('pool-deny-start-report', 'let _ = finish_report(&mut pending.owner, output);',
     '', 'owner::pool_start_refusal_can_report_after_rollback'),
    ('pool-retire-on-key-exit', 'if retired.is_some_and(|p| p != server_pid && p != owner_pid) {',
     'if false {', 'owner::pool_survives_another_resident_restarting'),
    ('pool-omit-card-marker', '|| !t.required("/chosen/thylacine,qemu-card")?.is_empty()',
     '', 'owner::pool_is_an_explicit_example'),
    ('pool-omit-owner-marker', '|| !t.required(card::QEMU_OWNER)?.is_empty()',
     '', 'owner::pool_is_an_explicit_example'),
    ('pool-mixed-read', '|| t.prop(card::QEMU_READ)?.is_some()\n        || t.prop(card::WARDEN_DIES)?.is_some()',
     '|| t.prop(card::WARDEN_DIES)?.is_some()', 'owner::pool_is_an_explicit_example'),
    ('pool-no-scenario', 'let scenario = t.required(card::OWNER_SCENARIO)?;',
     'let scenario = b"good\\0".to_vec();', 'owner::pool_is_an_explicit_example'),
    ('pool-read-only', 'let words = [String::from(hz), String::from(mv)];',
     'let words = [String::from(hz), String::from(mv), String::from("read-only")];',
     'owner::pool_startup_unwinds_in_reverse'),
    ('pool-no-notice', 'false, &words, Some(pair)', 'false, &words, None',
     'owner::pool_startup_unwinds_in_reverse'),
    ('pool-unchecked-worker', 'worker.0.check().map_err(|_| "owner watch lost before publication")?;',
     '', 'owner::pool_startup_unwinds_in_reverse'),
    ('pool-no-handoff-bound', 'fresh(checked)?;', '', 'owner::pool_startup_unwinds_in_reverse'),
    ('pool-wait-lost', 'retired(None);', '', 'owner::pool_reaps_before_diagnosis_without_stale_signals'),
    ('pool-deny-report', 'let report = wait_for_report(&mut owner);', 'let report: Result<()> = Ok(());',
     'owner::pool_fails_closed_during_a_blocked_wait'),
    ('pool-leave-owner', 'if retired == Some(server_pid) {', 'if false {',
     'owner::pool_reaps_before_diagnosis_without_stale_signals'),
    ('pool-signal-reaped', 'if retired == Some(server_pid) {',
     'if retired == Some(owner_pid) { stop_required(owner); "reaped" } else if retired == Some(server_pid) {',
     'owner::pool_reaps_before_diagnosis_without_stale_signals'),
    ('pool-slow-renewal', 'const RENEW_NS: u64 = 2_000 * MS;', 'const RENEW_NS: u64 = 3_000 * MS;',
     'owner::pool_renews_through_thirty_seconds_of_silence_on_console'),
    ('pool-short-reply', 'let mut deadline = Deadline::new(SAME_WAIT_MS)?;',
     'let mut deadline = Deadline::new(2000)?;', 'owner::pool_renews_through_thirty_seconds_of_silence_on_console'),
    ('pool-tolerate-stall', 'if last <= now { return Err("owner watch clock stalled"); }',
     '', 'owner::pool_fails_closed_during_a_blocked_wait'),
    ('pool-never-drop', 'drop(pipes.stop);', 'core::mem::forget(pipes.stop);',
     'owner::pool_fails_closed_during_a_blocked_wait'),
    ('mislabel-closed-pipe', 'return Err(closed);', 'return Err("wrong board line");',
     'owner::identify_the_closed_reply_pipe'),
    ('accept-emulator-tree', 'if t.prop(card::QEMU_READ)?.is_some()', 'if false',
     'owner::rehearsal_requires_its_own_tree'),
    ('owner-keeps-hardware-cap', 'cmd.caps(0);', '/* default */',
     'owner::rehearsal_owner_gets_only_the_protocol'),
    ('owner-marker-payload', 'if t.required(card::QEMU_OWNER)? != b""', 'if false',
     'owner::owner_fixture_is_a_separate_ram_entry'),
    ('allow-fake-owner-physical', 'if t.prop(card::QEMU_READ)?.is_some() || card::owner_fixture(t)?',
     'if t.prop(card::QEMU_READ)?.is_some()', 'owner::owner_fixture_is_a_separate_ram_entry'),
    ('allow-marker-data', 'if t.required(card::QEMU_READ)? != b""', 'if false',
     'owner::rehearsal_requires_its_own_tree'),
    ('rehearsal-no-rate', '"emmc2-hz=100000000-100000000".into()', '"emmc2-hz=71000000-140000000".into()',
     'owner::read_rehearsal_has_no_mailbox'),
    ('rehearsal-write', '"read-only".into()', '"writable".into()',
     'owner::read_rehearsal_has_no_mailbox'),
    ('rehearsal-keeper-gone', 'None => keeper.live(),', 'None => Ok(()),',
     'owner::rehearsal_failure_is_final'),
    ('rehearsal-no-close', 'if unsafe { libthyla_rs::t_close(1) } < 0 {\n        return Err("cannot close publication pipe");',
     'if false {\n        return Err("cannot close publication pipe");',
     'owner::read_rehearsal_has_no_mailbox'),
    ('clock-stalled-probe', 'if idle && until.last == before', 'if false',
     'owner::a_stalled_clock_ends_startup'),
    ('clock-stalled-watch', 'if now <= last {', 'if false {',
     'owner::a_stalled_clock_ends_startup'),
    ('clock-stalled-query', 'if run.last == before', 'if false',
     'owner::a_stalled_clock_ends_startup'),
    ('mailbox-too-much-dma', 'dma = "pool: 4096"', 'dma = "pool: 8192"',
     'owner::diagnostic_cannot_launch_card'),
    ('duplicate-provider', 'links.windows(2).find(|p| p[0].id == p[1].id)',
     'links.windows(2).find(|_| false)',
     'owner::scope_of_the_board_grants'),
    ('wrong-soc-page', 'if base != 0xfe00b880', 'if false',
     'owner::scope_of_the_board_grants'),
    ('wrong-clock-source', '&[clock, 51]', '&[clock, 52]', 'owner::two_pipes_both_orders'),
    ('redirected-slot', 'base != window.0', 'false',
     'owner::only_the_verified_slot'),
    ('no-mailbox-evidence', 'mismatch("/soc/ranges", &raw)', '()',
     'owner::refusals_show_the_bytes_used'),
    ('truncated-soc-ranges', 'if path == "/soc/ranges" { 64 }', 'if false { 64 }',
     'owner::query_reports_late_soc_rows_with_a_bound'),
    ('no-alias-evidence', 'mismatch("/aliases/mmc0", &alias);', '',
     'owner::refusals_show_the_bytes_used'),
    ('no-slot-evidence', 'mismatch(&format!("{path}/reg"), &reg);', '',
     'owner::refusals_show_the_bytes_used'),
    ('silent-no-host', 'skipped.report();', '', 'owner::no_host_explains_the_search'),
    ('silent-bus-status', 'skipped.note(|| describe(&format!("{bus}/status"), &raw));', '',
     'owner::no_host_explains_the_search'),
    ('discard-skipped-compat', 'Some(raw) => describe(&key, &raw)', 'Some(_) => String::new()',
     'owner::skipped_siblings_stay_quiet_on_success'),
    ('print-on-success', 'drop(skipped);', 'skipped.report();',
     'owner::skipped_siblings_stay_quiet_on_success'),
    ('skip-limit', 'self.lines.len() < 256', 'true', 'owner::report_limit_does_not_limit_discovery'),
    ('hide-linux-phandle', 'mismatch(&format!("{node}/linux,phandle"), raw);', '',
     'owner::rejected_phandles_show_the_property_and_bytes'),
    ('wrong-duplicate-bytes', 'link.id.to_be_bytes()', 'link.id.to_le_bytes()',
     'owner::rejected_phandles_show_the_property_and_bytes'),
    ('no-record-writer', '.inherit_fd(writer.as_raw_fd())', '', 'owner::two_pipes_both_orders'),
    # launch_owner returns before the first read. A local binding would
    # now drop on return and leave no extra writer during the exchange.
    ('writer-kept', 'drop(writer);', 'core::mem::forget(writer);', 'owner::two_pipes_both_orders'),
    ('pool-writable', '&slot.grant, false, &words, None)', '&slot.grant, false, &words[..2], None)',
     'owner::two_pipes_both_orders'),
    ('card-without-watch', 'if m.name == "cardfs" { Stdio::Piped }', 'if false { Stdio::Piped }',
     'owner::rehearsal_owner_gets_only_the_protocol'),
    ('drop-card-writer', 'keep(residents, card_child)',
     'keep(residents, card_child.map(|mut c| { c.stdin.take(); c }))',
     'card_exit_preserves_compositor_supervision'),
    ('report-before-withdrawal', 'drop(child);\n                say!("warden: cannot track cardfs',
     'let _until_after_report = child;\n                say!("warden: cannot track cardfs',
     'lost_card_wait_closes_the_writer_but_keeps_supervising'),
    ('report-before-timeout-stop', 'stop_required(child);\n            say!("warden: {} pid={} timed out',
     'say!("warden: cardfs pid={} timed out", pid); stop_required(child);\n            say!("warden: {} pid={} timed out',
     'no_ready_on_failure'),
    ('kill-lost-probe', 'drop(child);\n            say!("warden: cannot track {}',
     'stop_required(child);\n            say!("warden: cannot track {}', 'no_ready_on_failure'),
    ('kill-lost-ready', 'drop(child);\n                say!("warden: cannot check {}',
     'stop_required(child);\n                say!("warden: cannot check {}', 'no_ready_on_failure'),
    ('wait-lost-probe', 'drop(child);\n            say!("warden: cannot track {}',
     'let _ = child.try_wait(); drop(child);\n            say!("warden: cannot track {}', 'no_ready_on_failure'),
    ('wait-lost-ready', 'drop(child);\n                say!("warden: cannot check {}',
     'let _ = child.try_wait(); drop(child);\n                say!("warden: cannot check {}',
     'keeper_failure_prevents_card_boot'),
    ('early-card-success', 'if !publish(&mut residents) {',
     'if let Some(child) = &card_child { say!("warden: cardfs pid={} up (READY) -> serving /srv/card", child.pid()); }\n'
     '    if !publish(&mut residents) {',
     'card_boot_needs_a_keyless_keeper_if_no_button_is_ready'),
    ('report-before-keeper-stop', 'stop_required(child);\n            say!("warden: shutdown keeper disappeared during card startup");',
     'say!("warden: shutdown keeper disappeared during card startup"); stop_required(child);',
     'keeper_death_during_probe_stops_card'),
    ('report-before-publication-stop', 'let failed_card = card_child.is_some();',
     'say!("warden: readiness line not written"); let failed_card = card_child.is_some();',
     'no_ready_on_failure'),
    ('report-before-keeper-rollback', 'if let Some(keeper) = new_keeper {',
     'say!("warden: readiness line not written"); if let Some(keeper) = new_keeper {',
     'rollback_only_the_keeper_created_here'),
    ('lost-wait-retains-writer', 'if got == 0 && !wait', 'if !wait',
     'lost_card_wait_closes_the_writer_but_keeps_supervising'),
    ('missed-death', 'if die {', 'if false {',
     'owner::only_the_owner_fixture_can_abandon_a_live_server'),
    ('unarmed-death', 'if die && last - published >= 3_000 * MS', 'if false',
     'owner::only_the_owner_fixture_can_abandon_a_live_server'),
    ('mixed-death', 'v.is_empty() && t.required(card::OWNER_SCENARIO)? == b"good\\0"', 'v.is_empty()',
     'owner::only_the_owner_fixture_can_abandon_a_live_server'),
    ('accept-death-physical', '|| t.prop(WARDEN_DIES)?.is_some()', '',
     'owner::owner_fixture_is_a_separate_ram_entry'),
    ('short-confirmation', 'SAME_WAIT_MS: u64 = 8_000', 'SAME_WAIT_MS: u64 = 5_000',
     'owner::one_deadline_for_a_split_confirmation'),
    ('long-confirmation', 'SAME_WAIT_MS: u64 = 8_000', 'SAME_WAIT_MS: u64 = 8_001',
     'owner::one_deadline_for_a_split_confirmation'),
    ('renew-partial-confirmation', 'expected = &expected[n..];',
     'expected = &expected[n..]; if expected == b"ME\\n" { *until = Deadline::new(SAME_WAIT_MS)?; }',
     'owner::one_deadline_for_a_split_confirmation'),
    ('expired-reply', 'now >= self.end', 'now > self.end', 'owner::require_exact_record_and_live_owner'),
    ('premature-same', 'quiet(output)?;\n        keeper.live()?;', 'keeper.live()?;',
     'owner::require_exact_record_and_live_owner'),
    ('no-post-probe-check', 'watch_on(ps, output, PollTimeout::Zero)?;\n    owner\n        .child()', '/* no check */\n    owner\n        .child()',
     'owner::revoke_before_publication'),
    ('no-report', 'if result.is_err() && owner.0.is_some()', 'if false',
     'owner::withdrawal_allows_a_bounded_report'),
    ('short-report', 'Deadline::new(1_000)?', 'Deadline::new(100)?',
     'owner::closing_stdout_revokes_a_live_owner'),
    ('no-cell-bytes', 'mismatch(path, &raw);', '/* lost diagnostic */',
     'owner::bad_providers_identify_the_property_before_launch'),
    ('miss-probe-hup', 'Some(&**output),', 'None,',
     'owner::closing_stdout_revokes_a_live_owner'),
    ('miss-watch-hup', 'watch_output(output, PollTimeout::Millis(READY_POLL_MS))?;',
     'sleep(Duration::from_millis(100)).unwrap();', 'owner::closing_stdout_revokes_a_live_owner'),
    ('no-live-challenge', 'if last - checked >= 2_000 * MS', 'if false',
     'owner::challenge_during_service_and_again_after_exit'),
    ('miss-keeper-in-watch', '&& !server.ended()? {\n        keeper.live()?;',
     '&& !server.ended()? {', 'owner::keeper_loss_during_watch_stops_the_server'),
    ('ignore-final-answer', 'confirm(owner, output, || keeper.live())', 'Ok(())',
     'owner::loss_voids_the_comparison'),
    ('accept-owner-death', 'if self.ended()? {', 'if false {',
     'owner::require_exact_record_and_live_owner'),
    ('wrong-keeper-identity', 'let allow = to_allowance(grant);',
     'let desc = desc.replace(libdriver::manifest::SHUTDOWN_KEEPER, "wrong,keeper"); let allow = to_allowance(grant);',
     'card_boot_needs_a_keyless_keeper_if_no_button_is_ready'),
    ('keeper-wait-error-is-live', 'T_WAIT_WNOHANG, &mut status) == 0',
     'T_WAIT_WNOHANG, &mut status) <= 0', 'keeper_wait_error_stops_card_before_publication'),
    ('inherited-allowance', '.caps(hardware | extra).allowance(allow)', '.caps(hardware | extra)',
     'card_boot_needs_a_keyless_keeper_if_no_button_is_ready'),
    ('keeper-hardware', 'if grant.compatible == card::SHUTDOWN { 0 }', 'if false { 0 }',
     'card_boot_needs_a_keyless_keeper_if_no_button_is_ready'),
    ('keeper-clean-stop', 'restart = always', 'restart = on-crash',
     'card_boot_needs_a_keyless_keeper_if_no_button_is_ready'),
    ('double-keeper', 'if let Some(key) = keys.next()', 'if let Some(key) = keys.find(|_| false)',
     'real_button_is_reused_or_fails_closed'),
    ('no-liveness-check', 'if !keeper_alive(pid) {', 'if false {',
     'keeper_death_during_probe_stops_card'),
    ('abandoned-keeper', 'if let Some(keeper) = started {', 'if let Some(keeper) = None::<Child> {',
     'rollback_only_the_keeper_created_here'),
    ('old-rate-word', 'emmc2-hz={hz}-{hz}', 'emmc2-hz={hz}', 'fixture_clock_reaches_both_endpoints'),
    ('wrong-lower-bound', 'emmc2-hz={hz}-{hz}', 'emmc2-hz=71000000-{hz}', 'fixture_clock_reaches_both_endpoints'),
    ('wrong-upper-bound', 'emmc2-hz={hz}-{hz}', 'emmc2-hz={hz}-140000000', 'fixture_clock_reaches_both_endpoints'),
    ('installed-clock', 'warden::run(None)', 'warden::run(Some(100_000_000))', 'installed_entry_never_arms_card'),
    ('ignore-plan', 'say!("warden: card boot refused: {}", why);\n            return 1;',
     'let _ = why; None', 'plan_refusal_precedes_discovery'),
    ('ignore-bind', 'if failed > 0 {', 'if false {', 'failed_bind_precedes_card'),
    ('missing-is-fatal', 'Error::NotFound) => return Ok(None)', 'Error::NotFound) => return Err("missing")',
     'missing_bootargs_still_boots'),
    ('errors-are-absence', 'return Err("cannot open device tree property")', 'return Ok(None)',
     'io_failure_is_not_absence'),
    ('last-host-wins', 'if host.is_some() {', 'if false {', 'reject_duplicate_hosts_before_alias_check'),
    ('address-cells', '!= 2u32.to_be_bytes()', '== [0xff; 4]', 'reject_wrong_cell_counts'),
    ('size-cells', '!= 1u32.to_be_bytes()', '== [0xff; 4]', 'reject_wrong_cell_counts'),
    ('wrong-board', 's == b"raspberrypi,4-compute-module"', '!s.is_empty()', 'require_both_board_and_chip'),
    ('wrong-chip', 's == b"brcm,bcm2711"', '!s.is_empty()', 'require_both_board_and_chip'),
    ('short-line-cap', '64 * 1024', '4096', 'command_line_bounds_and_whole_words'),
    ('notice-startup-retain', 'let withdraw = || {\n        if let Some(pair) = notice { pair.withdraw(); }',
     'let withdraw = || {', 'notice_startup_rollback_precedes_diagnostics'),
    ('notice-no-identity', 'if pipe_id(4) != Some(id)', 'if false', 'notice_must_match_the_selected_boot'),
    ('notice-any-reader', 'ends[0].revents == 0', 'true', 'notice_must_match_the_selected_boot'),
    ('notice-card-reader', 'cmd.arg("notice=3").inherit_fd(4)', 'cmd.arg("notice=3").inherit_fd(3)',
     'notice_closes_once_before_reporting'),
    ('notice-display-writer', 'cmd.arg("notice=3").inherit_fd(3)', 'cmd.arg("notice=3").inherit_fd(4)',
     'notice_readers_survive_the_writer'),
    ('notice-early-close', 'let published = libthyla_rs::io::stdout().write_all(line.as_bytes());',
     'if let Some(pair) = &mut residents.notice { pair.withdraw(); }\n'
     '    let published = libthyla_rs::io::stdout().write_all(line.as_bytes());', 'notice_closes_once_before_reporting'),
    ('notice-late-close', 'if let Some(pair) = &mut residents.notice { pair.withdraw(); }\n    published.is_ok()',
     'published.is_ok()', 'notice_closes_once_before_reporting'),
    ('stale-pid', '*card_child = None;', '/* still watching the retired process */',
     'card_exit_preserves_compositor_supervision'),
    ('abandon-keepers', '*card_child = None;', '*card_child = None; return false;',
     'card_exit_preserves_compositor_supervision'),
    ('stop-draining', '*card_child = None;', '*card_child = None; return true;',
     'card_exit_preserves_compositor_supervision'),
    ('forget-failure', 'i64::from(card_required)', '0', 'card_exit_preserves_compositor_supervision'),
    ('false-alarm', 'if code == Some(0) {', 'if false {', 'headless_card_stays_and_never_restarts'),
]


# Accept the wrong version as well as the right one. Change only the
# copied library in the test directory. Both the original length and
# controller checks still run, and the fault must reach the server spawn.
VERSION_FAULTS = [
    ('pool-accepts-read', 'finish_pool', 'record_bytes()', 'pool_bytes(500_000_000)',
     'owner::pool_refuses_a_read_record'),
    ('read-accepts-pool', 'finish', 'pool_bytes(500_000_000)', 'record_bytes()',
     'owner::reader_refuses_a_pool_record'),
]


def main(work, mutants):
    def compile_rust(*args):
        subprocess.run([os.environ.get('RUSTC', 'rustc'), '--edition=2021', '-Cdebug-assertions=on',
                        '-L', work, *args], check=True, cwd=work)

    for name in ('libdriver', 'sdhci', 'ninep', 'cardfs', 'emc1'):
        base = USR if name == 'cardfs' else USR / 'lib'
        deps = ['--extern', 'sdhci', '--extern', 'ninep'] if name == 'cardfs' else []
        compile_rust('--crate-type=rlib', '--crate-name', name, base / name / 'src/lib.rs', *deps)
    compile_rust('--crate-type=rlib', '--crate-name', 'power_key', USR / 'power-key/src/lib.rs',
                 '--extern', 'libdriver')

    # Keep one copy of each decision. Extract at function boundaries, so
    # a rename makes the test fail to build instead of testing stale code.
    broker = (WARDEN / 'lib.rs').read_text()
    def extract(name, indent=''):
        start = broker.index('\n' + indent + 'fn ' + name + '(')
        closing = '\n' + ('    ' if indent == '    ' else '') + '}'
        return broker[start:broker.index(closing, start) + len(closing)]

    # Compile the real entry functions as distinct modules, leaving off
    # crate attributes and the C ABI off so assertions inside the host
    # doubles unwind into the test runner instead of aborting the process.
    def entry(module, path):
        text = path.read_text()
        body = 'pub ' + text[text.index('fn rs_main('):]
        return 'mod ' + module + ' { use crate as warden; ' + body + '\n}'

    functions = [
        entry('diagnostic', WARDEN.parent / 'examples/cm4-query.rs'),
        entry('writer', WARDEN.parent / 'examples/cm4-write.rs'),
        entry('writer_fixture', WARDEN.parent / 'examples/qemu-owner-write.rs'),
        entry('reader', WARDEN.parent / 'examples/cm4-read.rs'),
        entry('rehearsal', WARDEN.parent / 'examples/qemu-read.rs'),
        entry('owner_pool', WARDEN.parent / 'examples/qemu-owner-card.rs'),
        entry('owner_fixture', WARDEN.parent / 'examples/qemu-owner-read.rs'),
        entry('installed', WARDEN / 'main.rs'),
        entry('emulator', WARDEN.parent / 'examples/qemu-card.rs').replace(
            'libthyla_rs::t_putstr', 'crate::libthyla_rs::t_putstr'),
        broker[broker.index('const BUILTIN_MANIFESTS:'):broker.index('/// A card is required storage.')],
        extract('run', 'pub '),
    ]
    functions += [extract(name) for name in (
        'bind', 'publish', 'supervise_residents', 'finish_bind', 'start_card', 'start_required', 'require_shutdown', 'keeper_alive',
        'stop_required', 'spawn_driver', 'driver_command', 'keep', 'reap')]
    # Use Warden's own classification of a compositor exit and its real
    # restart budget. Only the new process and passage of time are simulated.
    driver = (USR / 'lib/libdriver/src/driver.rs').read_text()
    # Check what actually crosses the spawn boundary. An omitted allowance
    # inherits the broker's broad one. An explicit empty allowance does not.
    abi = (USR / 'lib/libthyla-rs/src/lib.rs').read_text()
    functions.append(abi[abi.index('pub const T_ALLOWANCE_MMIO_MAX:'):
                         abi.index('\n}', abi.index('impl TAllowanceDesc {')) + 2])
    functions.append(driver[driver.index('pub fn to_allowance('):
                            driver.index('\n}', driver.index('pub fn to_allowance(')) + 2])
    flags = ('T_CAP_HW_CREATE', 'T_CAP_CSPRNG_READ', 'T_CAP_POWER', 'T_CAP_TCB_DIAL',
             'T_SPAWN_PERM_MAY_POST_SERVICE', 'T_SPAWN_PERM_SEAT_SERVICE', 'T_WAIT_WNOHANG', 'T_WAIT_PACKED')
    functions.extend(next(line for line in abi.splitlines() if line.startswith(f'pub const {key}:'))
                     for key in flags)
    functions.extend(line for line in abi.splitlines() if line.startswith('#[inline(always)] pub fn t_wait_'))
    functions.append(next(line for line in driver.splitlines() if line.startswith('pub const EXIT_REFUSED:')))
    functions.append(broker[broker.index('struct Kept {'):broker.index('fn now_ms()')])
    functions += ['impl Kept {', *(extract(name, '    ') for name in
                                     ('new', 'begin', 'name', 'exit', 'ended')), '}']
    sources = {'broker.rs': '\n'.join(functions), 'card.rs': (WARDEN / 'card.rs').read_text()}
    for file in ('board.rs', 'cm4.rs', 'pool.rs', 'notice.rs', 'write.rs'):
        sources[file] = (WARDEN / file).read_text()
    (work / 'warden-owner.rs').write_bytes((TOOLS / 'host-tests/warden-owner.rs').read_bytes())
    (work / 'test.rs').write_bytes((TOOLS / 'host-tests/warden-card.rs').read_bytes())
    tree(work / 'hw')

    def build(files):
        for path, code in files.items():
            (work / path).write_text(code)
        compile_rust('--test', 'test.rs', '--extern', 'libdriver', '--extern', 'cardfs',
                     '--extern', 'power_key', '--extern', 'emc1', '-o', 'check')

    build(sources)
    subprocess.run([work / 'check'], cwd=work, check=True, timeout=30)
    if mutants:
        def caught(name, test, marker=''):
            run = subprocess.run([work / 'check', '--exact', test], cwd=work, timeout=30,
                                 capture_output=True, text=True)
            if (run.returncode != 101 or f'test {test} ... FAILED' not in run.stdout
                    or marker not in run.stdout):
                raise RuntimeError(f'{name}: expected {test} to fail\n{run.stdout}{run.stderr}')
            print(f'caught {name} in {test}', flush=True)

        for name, old, new, test in MUTANTS:
            if sum(code.count(old) for code in sources.values()) != 1:
                raise RuntimeError(f'{name}: expected exactly one injection point')
            build({path: code.replace(old, new) for path, code in sources.items()})
            caught(name, test)

        wire = (USR / 'lib/emc1/src/lib.rs').read_text()
        for name, method, before, after, test in VERSION_FAULTS:
            head = f'pub fn {method}(self, expected_pa: u64)'
            if wire.count(head) != 1:
                raise RuntimeError(f'{name}: expected exactly one receiver')
            start = wire.index(head)
            body = wire.index('{', start) + 1
            fault = f' if self.bytes == {before} {{ self.bytes = {after}; }}'
            code = wire[:start] + wire[start:body].replace('(self,', '(mut self,') + fault + wire[body:]
            (work / 'wire.rs').write_text(code)
            compile_rust('--crate-type=rlib', '--crate-name', 'emc1', 'wire.rs')
            build(sources)
            # Both good versions must still reach a server with this fault.
            subprocess.run([work / 'check', '--exact', 'owner::two_pipes_both_orders',
                            'owner::pool_startup_unwinds_in_reverse'], cwd=work, check=True, timeout=30)
            caught(name, test, 'mixed owner record reached cardfs')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutants', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='warden-card-') as tmp:
        main(Path(tmp), args.mutants)
