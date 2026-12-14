---
id: chg-2026-12-14-ubsan-headroom-fixtures
type: chg
title: "The large test statics move to the heap: test_fixture for what a kernel thread may still reach"
date: 2026-12-14
arc: arc-mac-runner
commits: ["*(pending)*"]
touched:
  - sub-substrate-kernel-suite
  - sub-kernel-boot-entry
established: []
closed: []
opened: []
mirrors-checked:
  - "no ABI: test-harness code and test files; no syscall, wire or on-disk change"
depth: skeletal
created: 2026-12-14
---
The UBSan test kernel linked 12 KiB under its floor at the M73-M75 batch's lease (image and firmware 0x7bd000, 736cf0f54; 68 KiB under on 2026-12-10), so the next batch that added test code would have failed the UBSan link. The largest data and bss symbols in that image were test statics: nine fake `struct p9_client`s of 42.8 KiB each (32 KiB of each is the inline send buffer), the 85.6 KiB pair of `pts` front clients, a 64 KiB `srvconn` payload, a 20 KiB `devproc` listing buffer, a 16 KiB walk chain and two 16 KiB ELF copies.

**Fixtures.** Most of them are reached by kernel threads that can outlive a failing test (readers, fake servers, a writer, the weft reaper), which `test_scratch` bars. `test_fixture(slot, n)` gives such a fixture a zeroed heap block for the life of the kernel, published once in the file's slot by compare-and-swap; it never returns NULL (a refusal is an extinction). Each file reaches its fixture through a one-line accessor, so no path can touch a fixture before it exists, whatever the thread or the registry order. The three single-test buffers moved into test scratch instead; `userspace_ramfs` now stages its ELF through `test_probe_stage`.

**Measured before the lease.** Each changed file compiled with the reap's UBSan flags on the base and with the change: bss -617568 B, text +12792 B, data +64 B, so the image is 590.5 KiB smaller summed over the objects. The relink is the lease's measurement. The default-flag objects compile without a diagnostic or an undefined symbol; check-decls passes over the exported tree, and fails a planted bad declaration there.

**Witnesses.** `harness.fixture_made_once` then `harness.fixture_outlives_its_test`, adjacent rows. LEASE-PENDING

**Not run:** the full SMP matrix (held since 2026-11-02), the interactive fleet.
