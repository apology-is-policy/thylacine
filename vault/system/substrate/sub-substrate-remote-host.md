---
id: sub-substrate-remote-host
type: sub
title: "warp-host.sh -- the remote GL/KVM host driver: sync, the paired artifacts, and the restore twins"
parent: moc-substrate
code:
  - tools/warp-host.sh
audit: none
guarded-by: []
validated-by: [prose]
locks: []
hazards: []
abis: []
design: ["docs/GPU-HOST-SETUP.md", "docs/GPU-DESIGN.md"]
created: 2026-09-21
updated: 2026-12-24
---
## Purpose

`tools/warp-host.sh` drives a REMOTE Linux host from the build host (the Mac):
it pushes the committed tree plus the boot artifacts built here, then runs one
verb's boot(s) there over ssh and greps its own positive evidence out of the
log. One host exists, the default: `thyla-pi` (a Pi 400: KVM + a real V3D).
`WARP_HOST` names another and `WARP_ACCEL=tcg` is for one without KVM; the
Parallels VM `thyla-gl` (TCG + lavapipe) was removed on purpose (2026-12-21), so
nothing runs the lavapipe leg. It never builds remotely. This dossier covers `sync` in depth -- the verb every other
verb, and every hand-run remote gate, stands on -- and only lists the rest.

## Contract

- `sync` makes the remote `~/projects/thylacine` equal to `git archive HEAD`
  plus `build/kernel/thylacine.{bin,elf}`, `build/ramfs.cpio`,
  `build/disk.img`, the pool, and the image's two records (below).
  UNCOMMITTED work travels only under `tools/`: every file git reports
  modified or added against HEAD, or untracked and not ignored. Since
  2026-10-29 the set is asked of git; the hand list it replaced had missed
  `lib.exp` once and never carried `vkq-venus.exp`, `gfx_fp.py` or
  `screendump.sh`. An edit outside `tools/` runs at HEAD's version.
- The records travel with the image: `build/pool-contents` (what populate
  verified in the pool, which `lc_require_image` reads) and `build/.config`
  (what the build was asked for). The sync removes the remote copies before it
  ships anything and returns them after the pool, so a sync that dies part-way
  leaves no record and every scenario refuses, rather than an old pool sitting
  beside a record of the new one. What it returns is a copy taken when the sync
  began, and only if nothing it ships changed meanwhile: it fingerprints every
  shipped artifact and both records (mtime + size) at the start and again after
  the pool. The pool is chosen at the start and takes minutes to move, so a bake
  finishing in between would otherwise pair the old pool with the new record --
  a session pool passing as a ci one.
- Every Warp scenario that logs in declares its image (`lc_require_image
  {shell ...}`, then the payloads it runs: `CLADE` for a `/clade` binary,
  `QUAKE` for the `/quake` data) and refuses before the boot an image that
  cannot run it. `lint`, which `sync` runs first, refuses a scenario that logs
  in without a declaration. Before 2026-10-29 the wrong image booted for the
  whole budget and failed as something else: a Halcyon-session pool timed out
  at "shell never came up after auth", and a clade-less one failed at "no
  composed-entry line within 900s". The scenarios that launch through
  `/bin/tyr-glquake` also fail at once on the launcher's "not reachable (is
  the clade pool mounted?)" line.
- The pool and the ramfs are a cryptographic PAIR: the ramfs bakes
  `bin/system.key`, the pool is sealed under it. A mismatch is `stratumd: run
  failed (rc=-201)` (STM_EBADTAG) and then `EXTINCTION: joey: bin/joey exited
  non-zero` (`/joey` before 2026-09-25) -- the designed refusal, reading exactly
  like a guest defect.
- Every verb is fail-closed: no positive evidence line, non-zero exit.

## Mechanism

**The pool travels in 64 MiB chunks.** One 2.5-5 GiB stream does not survive
the Cloudflare tunnel (three attempts died at 600-870 MB -- a deterministic
sustained-transfer limit, so a retry budget buys nothing). Each chunk is its
own short connection, gzipped, landed with `dd seek=` into a pre-sized sparse
`.part`; chunks whose md5 already matches are skipped; the `.part` is renamed
over the live pool only after EVERY chunk hash-matches, so a failed sync leaves
the previous pool intact.

**The pristine pool is what ships (2026-09-21).** `build/fixtures/pool.img` is
what the last local run booted and may have written to; `pool.img.baked-
snapshot` is what `build.sh` minted beside the key. When the snapshot exists
and the key twins cohere (`cmp system.key system.key.baked-snapshot`, the same
test LS-CI applies), the snapshot is the source.

**The restore twins travel with the pool (2026-09-21).** After the rename the
sync copies the remote `pool.img` to `pool.img.baked-snapshot`
(`cp --sparse=always`), ships `build/fixtures/system.key`, copies it to
`system.key.baked-snapshot`, and md5-checks both remote key files against the
local key. WHY: `tools/test-interactive.sh` boots every attempt from
`pool.img.baked-snapshot`, and validates that twin only against
`system.key.baked-snapshot` -- twin against twin, never against the ramfs that
will boot. A host that once baked locally keeps a COHERENT pair of stale
twins, so a sync that shipped pool + ramfs and not the twins booted the new
ramfs on the old pool, on every attempt. Astra lost a Pi run to it on 09-18
(recorded as "her fixture error"); main lost one on 09-21 with a sync that had
md5-verified kernel, ramfs and pool. The key is already on the wire -- the
ramfs bakes it -- so shipping it adds no exposure.

## Data structures

None of its own. The artifact set: `build/kernel/thylacine.{bin,elf}`,
`build/ramfs.cpio`, `build/disk.img`, `build/fixtures/pool.img` (+
`.baked-snapshot`), `build/fixtures/system.key` (+ `.baked-snapshot`).

## Concurrency

Single-flight by convention: one 2 GiB guest at a time on the Pi (4 GiB RAM).
Hold the yip `pi` lease around a sync + run. A sync while a remote guest is
running replaces the pool under it.

## Invariants enforced

None of section 28's. It is the carrier for the I-45 / I-40 silicon witnesses
(`prove`, `tri`, `quake`, `composed`, `readback`) and, since 2026-09-21, for
the graphical trusted path on a real GPU scanout.

## Error paths

- `SYNC-FAILED: chunk N unsendable after 3 attempts` -- the `.part` is kept for
  resume, the previous pool is intact.
- `SYNC-FAILED: assembled pool does not hash-match` -- same.
- `SYNC-FAILED: the remote key twins do not match the local system.key`.
- A verb whose evidence line is missing exits non-zero and says which; the
  detached `quake` and `quake-vk` verdicts also print the log's first
  `LS-CI FAIL` line, so a refusal's reason reaches the terminal.
- `SYNC-FAILED: build/ changed while it synced` -- a build rewrote something the
  sync ships; the records are withheld, so every scenario refuses until a re-sync.
- `LS-CI FAIL: image refused: ...` -- the synced image cannot run the scenario;
  the line names the lever (`--config ci`, `THYLACINE_BAKE_CLADE=1`, the quake
  stage) or the missing record.

## Performance

A full pool is ~9 minutes over the tunnel; an unchanged pool is a hash pass.
The Pi boots the gauntlet in ~210 s under KVM; `ls-graphical-sak` ran 161 s
there (2026-09-21, virgl=1 ctxinit=1, first attempt).

## Prosecution

Not an audit surface. The 09-21 failure is the one to keep in mind: the sync
VERIFIED everything it shipped, and what broke was a file it did not know the
consumer read.

`poison-retire`: `warp-prove poison-hold` keeps one fenced slot poisoned while the
scenario times a surface destroy from another client, with an unpoisoned control leg
one variable away. It was written red, before the broker's retirement rule was scoped
([[sub-lictor]]); a red now is a finding. `set-aside-late`: a chain that outlives its
compositor must not be counted by the next one's first client. `fund`: a GPU buffer is paid
for by the client whose voucher its line names (`warp-prove fund`). `ring-late`: a program
that maps its Venus command ring over the compositor's death must not keep the next one
out, and the ring must be freed once it is unmapped. `gap-late`: a device that answers
every command between two compositors late must not keep the next one out, contexts and
links included. `pair-restart`: the compositor ends before it serves for as long as the
device offers Vulkan, so warden starts Lictor and it again; the second Lictor must serve
the display and GL, and no Vulkan. `img` also begins a stall of 3 s three times and shows
an image that the device then refuses, so its boot declares `thylacine.test-stall-for`.
`ring-late` and `pair-restart` need Venus and the others
virgl, so all six run on a GL host only.

`readback` and `chain-hold` need a queue the GPU works at for a known time, so
`warp-prove` sizes it to the GPU it runs on: it times one submit by the submit's own
fence and raises the instances of each draw until one runs for 240 ms (`C6-RB LOAD` says
the size). The draws are blended, with alpha 1, so that a covered pixel is still shaded.
Until 2026-12-23 the load was a constant made for V3D, and opaque: on Apple's GPU, which
shades no opaque pixel that a later draw covers, the four submits were over in 8 ms where
V3D takes a second, and `readback` could not build its scene. Blended and sized there, 56
instances run for 284 ms, and every arm passes.

Of `readback`'s arms, NEWCOMER is the one a user would meet: a client that connects while
another's queue has the engine stalled. It must be told to ask again (`EAGAIN`), and must
have its context and its first buffer once the queue is done. CREATE and MINT hold the
same answer against a stall that is made on purpose. With a tapestryd from before
2026-12-23 all three are red on the Pi (-12, -5, and no context at all).

## Seams

- An ssh session through the tunnel can be closed by the remote end mid-run
  ("Connection ... closed by remote host"), which kills a foreground gate. Run
  long remote gates detached (`nohup setsid ... > log 2>&1 < /dev/null &`) and
  poll the log.
- The remote `BOOT spawn accel=hvf` step line is the scenario's REQUEST;
  `run-vm.sh` falls back to the host's native accelerator (kvm on the Pi). The
  qemu command line, not the step line, says what booted.

## Caveats

- Running a graphical gate accelerated on the Pi is not a verb yet; the
  invocation is `THYLACINE_GPU_DEV=virtio-gpu-gl-pci THYLACINE_DISPLAY=egl-
  headless THYLACINE_EGL_VNC_SOCKET=/tmp/sak-vnc.sock LS_CI_JOBS=1
  tools/test-interactive.sh ls-graphical-sak` from the remote repo (QEMU 10's
  QMP screendump refuses a GL texture scanout; the private VNC socket is how
  the scenario captures pixels).
- The verb list in the file header is the register of verbs; this dossier does
  not restate it.

## Provenance
(generated -- incoming `touched` backlinks, newest first; never hand-written)
