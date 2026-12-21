---
id: chg-2026-11-20-ubsan-headroom
type: chg
title: "Large test buffers move to runner-owned heap scratch, and the link fails 256 KiB under the 8 MiB window"
date: 2026-11-20
arc: arc-tickless-idle
commits: ["*(pending)*"]
touched:
  - sub-substrate-kernel-suite
  - sub-kernel-boot-entry
established: []
closed: []
opened: []
mirrors-checked:
  - "no ABI: test-harness code, test files and a linker assertion; no syscall, wire or on-disk change"
depth: skeletal
created: 2026-11-20
---
The UBSan test kernel sat 28 KiB under the 8 MiB region the MMU maps at page grain (0x779000 against 0x780000 with the firmware's 512 KiB in front, main a813bf118), and every test static grows it. Two of aux's branches had already crossed that line unseen (2026-11-06 and 2026-11-20), because the gates that build the UBSan image were held.

**Heap scratch.** `test_scratch(n)` gives a test a zeroed, 16-byte-aligned heap buffer the runner owns; `test_probe_stage` stages a probe binary into one. The runner frees a test's buffers after the stray-child sweep, only when `wait_pid_for` says there is no child at all, since an exec child reads its image from the buffer; with a child possibly alive they are held for good (`SCRATCH-HELD`). The fourteen probe tests and the stratumd-stub pair now stage through it: 12 buffers of 32 KiB and 4 of 16 KiB leave BSS.

**The floor.** A second assertion in `arch/arm64/kernel.ld` fails a link whose image comes within 256 KiB of the window, so the next creep is one red build with room to move more statics, not every sanitizer build failing at once. HEADROOM-PENDING

**Witnesses.** `harness.scratch_is_runner_owned` then `harness.scratch_freed_after_its_test`, two adjacent rows. LEASE-PENDING

**Not run:** the full SMP matrix (held since 2026-11-02), the interactive fleet.
