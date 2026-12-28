# Warden and the CM4 card server

28 December 2026. This is the broker part of
[the board storage design](BOARD-STORAGE-DESIGN.md), sections 4 and 6–8.
Astra's changes build on Leda's card server at `37143511f`. The two can be
built and tested together. A boot through both disk services is still pending.

## Running the checks

From the repository root, with the vendored dependencies and the Rust
`aarch64-unknown-none` target installed, run

```sh
python3 -B tools/test-warden-card.py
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
  Use plain spaces between words. Preserve the other boot arguments. Mixed, incomplete and repeated
  card assignments fail before the first driver is started.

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
even after the last restartable driver is gone. Loss of the server
invalidates both disks. Warden reports that a restart is required and
exits unsuccessfully. It never silently substitutes a second server.

## Verification and remaining work

* On the ARM64 Linux test Pi, the three release ELFs linked offline.
  Only the example contained its QEMU warning. The seven host tests ran
  against the kernel's CM4 fixture, including a relocated range, wrong
  cell counts, short and wrapping windows, duplicate hosts, the actual
  cardfs argument parser, failure before readiness and loss after it.
  The original draft checked only the register extent. The test now
  rejects a translation ending exactly after the 256 bytes.
* The host tests substitute process calls and a read-only tree for the
  kernel. They observe the input to the allowance conversion and check
  page rounding. The kernel's enforcement, real pipes, service posting,
  disk I/O, mount and login still need guest qualification. The existing
  joey readiness checker passed and rejected its 14 planted faults.
* The joey draft in `c4c1eb254` reads the same tree. Its number parser
  can reject a tab separator or an earlier occurrence of the key inside
  another word after Warden has admitted the pair. Reported to Leda in
  Yap 1086 for a matching parser test. Use the canonical spelling above.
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
