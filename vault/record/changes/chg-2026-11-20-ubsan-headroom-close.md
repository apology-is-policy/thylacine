---
id: chg-2026-11-20-ubsan-headroom-close
type: chg
title: "Test scratch and the 256 KiB link floor, as closed: the measured headroom, the audit, the args structs"
date: 2026-11-20
arc: arc-tickless-idle
commits: ["2f05d9e53", "*(pending)*"]
touched:
  - sub-substrate-kernel-suite
  - sub-kernel-boot-entry
established: []
closed: []
opened: []
supersedes: chg-2026-11-20-ubsan-headroom
mirrors-checked:
  - "no ABI: test-harness code, test files and a linker assertion; no syscall, wire or on-disk change"
depth: skeletal
created: 2026-11-20
---
Supersedes [[chg-2026-11-20-ubsan-headroom]], written with the code before the lease and the audit (its two placeholders are filled here).

The UBSan test kernel sat 28 KiB under the 8 MiB region the MMU maps at page grain (0x779000 against 0x780000 with the firmware's 512 KiB in front, main a813bf118), and every test static grows it. Two of aux's branches had already crossed that line unseen (2026-11-06 and 2026-11-20), because the gates that build the UBSan image were held.

**Heap scratch.** `test_scratch(n)` gives a test a zeroed, 16-byte-aligned heap buffer the runner owns; `test_probe_stage` stages a probe binary into one. The runner frees a test's buffers after the stray-child sweep, only when `wait_pid_for` says there is no child at all, since an exec child reads its image from the buffer; with a child possibly alive they are held for good (`SCRATCH-HELD`). The fourteen probe tests and the three stratumd-stub tests (18 in all) stage through it: 12 buffers of 32 KiB and 4 of 16 KiB leave BSS. Their exec-args structs moved into scratch at the audit close: the child reads one after `rfork` returns, and an early return used to leave it reading a dead stack frame (F5, older than this change).

**The floor.** A second assertion in `arch/arm64/kernel.ld` fails a link whose image comes within 256 KiB of the window, so the next creep is one red build with room to move more statics, not every sanitizer build failing at once. It is a policy margin; the limit ARCH 6.2 names stays the window assertion. Every image that links this script is checked: default, UBSan, the 19 fault-injection kernels and private-async-qual (all default-sized). Measured at 2f05d9e53 (q-uh1): default 0x6a4000, 880 KiB headroom (was 0x714000); UBSan 0x709000, 476 KiB headroom and 220 KiB above the floor (was 0x779000, 28 KiB). Exactly 448 KiB less on each.

**Witnesses.** `harness.scratch_is_runner_owned` then `harness.scratch_freed_after_its_test`, two adjacent rows, and at the audit close `harness.scratch_held_while_a_child_may_read`, the hold branch driven directly (a green suite never reaches it). q-uh1 (07:19-07:35Z): the floor sabotaged to 2 MiB (d78a6747e) fails the default link with the floor's own message; the release sabotaged to never free (bdb1996f8) fails exactly `harness.scratch_freed_after_its_test`, `tests: 2523/2524 FAIL`, with `SCRATCH-HELD` on all 19 scratch users; 2f05d9e53 passes `tests: 2524/2524 PASS` on both images, the 18 staged tests PASS, no `SCRATCH-HELD`.

**Audit r1** (Opus 5.5 max, same family, 0/0/0/5; `memory/audit_ubsan_headroom_closed_list.md`): the lifetime claim sound. F1 the hold branch unwitnessed (new row; the predicate factored as `test_sweep_childless`), F2 a heap refusal reported as a missing binary (`test_probe_stage` returns -2), F3 requests under 16 bytes and zero, F4 prose (a standing child reds only the scratch witnesses; the flavor list; the floor message names the firmware reservation), F5 the args structs.

**Not run:** the full SMP matrix (held since 2026-11-02), the interactive fleet.
