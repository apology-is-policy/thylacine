# Warden and the CM4 card server

28 December 2026. This is the broker part of
[the board storage design](BOARD-STORAGE-DESIGN.md), sections 4 and 6–8.
Astra's changes build on Leda's card server at `37143511f`. The two can be
built and tested together. A boot through both disk services is still pending.

## Running the checks

From the repository root, with the vendored dependencies and the Rust
`aarch64-unknown-none` target installed, run

```sh
python3 -B tools/test-warden-card.py --mutants
python3 -B tools/patch-crates.py
(
    cd usr
    cargo build --locked --offline --release -p warden -p cardfs
    cargo build --locked --offline --release -p warden --example qemu-card
)
```

The ordinary image takes `warden` and `cardfs` from
`build/usr-rs/aarch64-unknown-none/release/`. Only in a private emulator
ramfs, stage `examples/qemu-card` from that directory as `/bin/warden`
and keep `/bin/cardfs`. The example prints a QEMU-only warning. Never
install it on the board. The test marker guards against accidental selection.
A tree alone cannot prove which machine is running.

For the QEMU Raspberry Pi 4 experiment, start with the kernel's
`tools/host-tests/dtb/uconsole-cm4.dts` and preserve the following in the
final tree exposed under `/hw`, including any changes by the emulator.

* Give `/chosen` an empty boolean property named `thylacine,qemu-card`.
* Include both `thylacine.system-disk=card/2` and
  `thylacine.pool-disk=card/3` exactly once in `/chosen/bootargs`.
  Preserve the other arguments. Use plain spaces and a single trailing
  NUL. Keep the line below 4,095 bytes so joey can see both complete words.
  Mixed, incomplete and repeated card assignments fail before the first
  driver starts. Warden accepts boot arguments up to 64 KiB, so a long
  line on an ordinary boot no longer fails at 4 KiB. Other properties
  keep the 4 KiB bound.

The example supplies `emmc2-hz=100000000` and `emmc2-io-mv=3300` behind
the descriptor. These are fixture inputs. Check the emulated controller's
clock before drawing conclusions about its transfer rates. The regular
executable has no fixture entry point, even with those two disk words,
the marker and `--with-fixtures`. Ordinary numeric disk selections stay
with joey.

## What to look for

The root and the EMMC2 simple bus both use two address cells and one size
cell. The ordinary root discovery path assumes a different layout. Warden
therefore walks just the CM4 EMMC2 bus, checks a unique enabled host and
compares its derived path to the bytes of `/aliases/mmc0`. It never opens
an alias as a path. The child's single register window translates through
the bus's single range from `0x7e340000` to `0xfe340000` on this unit.

The descriptor says 256 bytes. Hardware authority is page-granular.
The whole aligned 4 KiB page must fit within the bus translation. As with
other grants the boot tree must be trusted, including ownership of the
rest of that page. Both descriptor and allowance come from the same
resolved manifest. The polling server gets hardware creation and permission
to post a service, with no interrupts, DMA, PCI, mailbox or power grant.
The SDIO Wi-Fi controller is separate.

The ordinary bind tally precedes a separate card bind line. Look for
`warden: cardfs pid=... up (READY) -> serving /srv/card`. Warden waits
for the server's first line and checks that the child is still live.
Only then does joey receive `STAYING` on a card-only machine, or `READY`
with a compositor. The card never appears among the names to reopen.
The check cannot eliminate a later exit. The PID stays under observation
even after the last restartable driver is gone. A failed start identifies
the failed readiness check, including the exit status where available.
The existing 10-second poll budget still applies to a stalled card.

Once the server ends, both disks remain unavailable until restart. A
normal close during shutdown gets a separate message. Warden clears the
PID before its next wait, drains the remaining exits and keeps supervising
the compositor, network and power button. It can restart those services
under their usual policies. It never restarts the card server. The final
exit status on a card boot remains 1 when no service needs supervision.

## Verification and remaining work

* At `4eb9e4142` the three release ELFs linked offline on the Linux test
  Pi. Only the example contained its QEMU warning. Seven host tests passed.
  The first translation check covered only the register extent. The test
  now rejects a range ending exactly after the 256 bytes.
* Leda's review (Yap 1090) caught premature termination of the keeper loop
  and four faults missed by those seven tests. The new cases check the
  actual refusal reason with a valid alias for the second host, wrong cell
  counts at each level, and the wrong board or chip in a present property.
  A simulated compositor crashes after the card exits and restarts with the
  retired PID. Its clean exit must reach the compositor's keeper. Both
  audit lists now follow the shared broker and the two entry points.
* After review on 28 December, all 12 Warden host tests passed on
  the ARM64 Linux Pi. All 11 injected faults compiled and failed the
  intended test. This includes the second host, both cell counts, board
  and chip identity, the old line cap, early abandonment and a stale PID.
  Both Warden executables and cardfs linked offline for
  `aarch64-unknown-none` with Rust 1.98.1. Only the example contained
  the fixture warning. The compiler reported the existing unstable
  `outline-atomics` target option.
* The host tests substitute process calls and a read-only tree for the
  kernel. They observe the input to the allowance conversion and check
  page rounding. The kernel's enforcement, real pipes, service posting,
  disk I/O, mount and login still need guest qualification. The existing
  joey readiness checker passed and rejected its 14 planted faults.
* Leda addressed the joey parser mismatch from Yap 1086 on the storage
  branch at `b204c1dc0`. Both sides now test whitespace, embedded keys
  and duplicate assignments. Warden also refuses interior NULs and
  noncanonical card numbers. For boolean boot flags two near-matches
  used to look like one valid flag. Leda corrected this in `a0b340572`.
  On the same Pi, the joey disk checker from that commit passed the
  clean run and detected all 32 planted faults. These were separate
  component runs.
* Leda reported TLC 1.8.0 results for the unchanged I-34 allowance
  model in Yap 1096 (runs 52301262834 and 52301346472). The clean run
  found no error in 7,585 states, 2,304 distinct, including the liveness
  property. All four faulty configurations violated safety. The extra
  run listing each invariant separately found node overgrant, retained
  handles after revocation, a create racing revocation and self-widening.
  The model checks the kernel allowance mechanism. It does not model
  the parser or supervision policy.
* Self-review covered publication, reaping by PID and authority.
  A child already reaped is never killed. For failed readiness of a
  live child Warden requests group termination and waits after success.
  If that request fails it tries a nonblocking reap and fails boot.
  If termination fails, the child may still be alive.
  No replacement is started.
* Physical boot still needs a trusted board owner to attest settled
  3.3 V signalling and clock bounds across card access. The supplied
  Linux sample reported selector high and 1.8 V. Clock 12 measured
  99,997,560 Hz while Linux reported 100,000,003 Hz. Treating the sample
  as a ceiling could pick a divisor of 250 and exceed 400 kHz. Neither
  value authorizes a hardware launch. The reference checks are in
  `docs/uconsole-cm4-review/` on `codex/astra-uconsole` at `a71566495`.
