# track R -- Rust `std` for Thylacine (the in-repo wiring)

Scripture: `docs/RUST-STD-DESIGN.md` (RATIFIED 2026-09-21). Status:
`docs/browser-status.md` track R (owned by main). This directory holds the
**in-repo** half of the port; the forks live outside the repo as siblings (the
`llvm-thylacine` / `mesa-thylacine` / `webkit-thylacine` pattern), and
`patches/` carries the validated series that recreates them.

**R-0 EXIT REACHED (2026-09-21): `std` compiles for `aarch64-unknown-thylacine`.**
core+alloc+libc+std all build via `-Z build-std=std`; a std probe crate (HashMap
+ env::args) links against it. Reproducible + validated: see `patches/README.md`.
R-1 next (a cargo-built std hello RUN ON DEVICE: threads/file/TCP/HashMap/
panic-unwind), which needs the pouch runtime patches (`patches/README` + the
"Pouch dependencies" section).

## Layout

- `rust-toolchain.toml` -- the pinned nightly (`nightly-2026-09-20`, rustc
  1.100.0-nightly `feaadeeac` 2026-09-19, LLVM 23.1.1) + `rust-src`. **Scoped
  here on purpose** -- never move it
  to the repo root or `usr/`, or it switches the native no_std userspace build
  (stable) to nightly (rustup searches upward).
- `aarch64-unknown-thylacine.json` -- the custom target spec (the ratified
  name). Adapted from `aarch64-unknown-linux-musl` (pouch is musl-derived):
  `os=thylacine`, `env=musl`, static (`dynamic-linking:false`,
  `crt-static-default:true`), `target-family:["unix"]`, `panic-strategy:unwind`
  (libunwind is in the sysroot), `linker=pouch-clang` (gnu-cc, driver-handled
  CRT), tier 3.
- `patches/` -- the two VALIDATED patches (`libc-0.2.189-thylacine.patch` +
  `rust-src-thylacine.patch`) + `patches/README.md` (the apply/reproduce guide).
  These recreate both forks from pristine sources. AS-BUILT, not the design
  note's guesses: errno is STANDARD musl (not synthesized); the rust-src arms
  are `os/thylacine/{mod,raw,fs}` + `os/mod.rs`/`os/unix` + `sys/thread`
  set_name + `sys/random` getrandom + `sys/paths` current_exe + `sys/args` imp +
  the `std/build.rs` restricted_std allowlist (NOT a `library/unwind` arm --
  unwind rides `target_env=musl`; NOT a `stack_overflow` arm -- non-membership
  is zero-code).

## The out-of-tree forks (siblings, not in this repo)

- **rust-src** -- patched IN the sysroot at
  `~/.rustup/toolchains/nightly-2026-09-20-*/lib/rustlib/src/rust` (the pin is
  track-R-exclusive, so mutating it in place is safe; reversible via `rustup
  component remove/add rust-src`). `-Z build-std` reads it from there. There is
  NO separate `../rust-thylacine/` copy -- the durable artifact is
  `patches/rust-src-thylacine.patch`.
- `../libc-thylacine/` -- forked `libc` 0.2.189 with `src/unix/thylacine/mod.rs`
  (the module, transcribed from the musl aarch64 layers), the `src/unix/mod.rs`
  dispatch arm, `build.rs` check-cfg, and the `src/new/` pthread-gate additions.
  Pointed at via `[patch.crates-io] libc` in rust-src's `library/Cargo.toml`.
  Durable artifact: `patches/libc-0.2.189-thylacine.patch`.

## Build approach (R-0)

Out-of-tree: pinned nightly + this JSON + `-Z build-std` over the (possibly
stock) `rust-src` + the forked `libc`. No rustc build.

    cargo +nightly-2026-09-20 build -Z build-std=core,alloc,std \
      -Z json-target-spec \
      --target usr/ports/rust/aarch64-unknown-thylacine.json

`-Z json-target-spec` is REQUIRED on this nightly (1.100.0): a `.json` target
spec is refused without it. The full `std` build is heavier and multi-core --
**hold the Mac + announce to main on yip before running it** (main runs
all-core WebKit builds on the same 8-core machine). But `build-std=core,alloc`
and `build-std=core` + a libc-only probe are LIGHT (low-core, ~13s) and need no
hold; iterate the libc module against those first.

## Confirmed this session (R-0 grounding)

Findings, with confidence labels (measured = ran it; sourced = read the pouch
seam / pinned rust-src):

- **[measured]** The target JSON is valid: `core` + `alloc` compile cleanly for
  `aarch64-unknown-thylacine` (~13s, low-core). arch / data-layout / features /
  max-atomic-width all accepted by rustc+LLVM.
- **[measured]** std pins `libc v0.2.189` (rust-src `library/Cargo.lock`); the
  fork base is that exact version.
- **[sourced]** errno values are STANDARD musl, NOT synthesized. Pouch's
  `src/internal/syscall_ret.c` (patch 0001) passes `-errno` in `[-4095,-2]`
  through unchanged and maps flat -1 to EIO; no patch touches `bits/errno.h`;
  and the tracked `getuid` bug returns `0xFFFFFFDA` = `(u32)(-38)` = `-ENOSYS`
  with 38 the standard musl/Linux ENOSYS. => the libc thylacine module uses
  standard musl aarch64 errno constants. (Corrects RUST-STD-DESIGN's
  "synthesized errno" premise -- design-note fix owed.)
- **[sourced]** Syscall NUMBERS: pouch (patch 0001) maps only 8 `__NR_` 1:1
  (exit=0, exit_group=60, read=9, write=10, close=11, mlockall=16, getrandom=20,
  set_tid_address=36); every other becomes `0xFFFF` -> `-ENOSYS`. std as a
  NON-linux generic unix calls libc FUNCTIONS (provided by patches 0003-0032),
  not raw `syscall(SYS_*)`, so the ENOSYS'd numbers don't reach std.
- **[sourced]** rust-src std arms the design note flagged all ride free or are
  not needed for COMPILE:
  - `os/thylacine` NOT needed to compile -- `os/mod.rs` gates `os::<name>` on
    `cfg(target_os="<name>")`; `os::unix` covers thylacine (target_family=unix).
    `std::os::thylacine` (design 6) is nice-to-have, a later add.
  - stack-guard opt-out needs ZERO code: `sys/pal/unix/stack_overflow.rs`
    non-membership in the allowlist routes to the no-op stub `imp`.
  - `library/unwind` rides free: the `cfg(target_env="musl")` link arm +
    the `any(unix, ...)` module arm cover thylacine (static-bundle libunwind
    under crt-static).
  => R-0 will try building `std` against STOCK rust-src first; fork/patch
  rust-src (../rust-thylacine + patches/) ONLY for arms the build actually
  demands. May be zero.
- **[measured]** libc `new/` module gap: `new/musl/` activates on
  `target_env="musl"` but its `common::linux_like`/`common::posix::pthread`
  deps were gated to specific `target_os` lists assuming every musl target is
  Linux. Fixed by adding `target_os="thylacine"` to 4 gates (new/common/mod.rs,
  new/common/linux_like/mod.rs, new/common/posix/mod.rs, new/mod.rs). Correct:
  thylacine IS a posix+musl+linux_like-shaped platform.

## Still to confirm at R-1 (NOT exercised by R-0's rlib compile)

R-0 built rlibs (core/alloc/libc/std) -- it did NOT link a final binary, so
`pouch-clang` was never invoked and the LINK fields below are still unproven.
They get exercised at R-1 when a std hello is linked + run on device.

- The JSON link fields: `position-independent-executables` (static-PIE vs
  static-nopic -- the loader rejects DYNAMIC PIE, task #145; static-PIE ships in
  the tree, e.g. the musl static curl), CRT handling by the `pouch-clang`
  driver, and whether `linker=pouch-clang` is reachable/correct from the recipe.
- `env=musl`: honest (pouch is musl-derived) and helps musl-generic crate cfgs;
  confirm no crate mis-routes `target_env="musl"` as Linux.
- `panic=unwind` on device (fall back to `abort` + the abort-backtrace shim only
  if unwind wiring stalls -- the HelenOS precedent).
- pouch `pthread_create`'s default guard under ENOSYS (RUST-STD-DESIGN section 4
  residual): the MAIN thread has a real `prot==0` guard VMA, but a spawned
  pthread's guard is RW; if `pthread_create` fails on the ENOSYS `mprotect`, the
  fix is a pouch default-guardsize-0 change (a yip item for main).

## Pouch dependencies -- CONSUME FROM `browser-b0`, not `main` (2026-09-21)

These are RUNTIME pouch/musl patches. **R-0 (std COMPILES) needs NONE of them** --
this fork is a Rust `libc` CRATE (declarations), independent of the pouch musl
`.a`. They matter at **R-1** (std hello ON DEVICE).

Sourcing changed: main's ci went RED on a mount-table regression (PGRP_MAX_MOUNTS
full; operator ruled the real fix is scripture-first, main's) -- so **nothing of
main's reaches `main` soon, including these patches**. For R-1, cherry-pick from
`browser-b0` (do NOT re-derive; main's instruction):

- **0033** -- one-page main-thread stack (`pthread_getattr_np`/ENOSYS `mremap`);
  std's main-thread path. **`@e0fc2422`** (browser-b0).
- **0034** -- `sysconf(_SC_PHYS_PAGES/_SC_AVPHYS_PAGES)` uninitialised. `@e0fc2422`.
- **0035** -- `__stdio_read` refill (fscanf/fgets); R-2 crate-tail (C parsers). `@e0fc2422`.
- **0036** -- `tmpfile()` never unlinked; crate-tail concern. `@37aa3fd5`.
- **0037** -- unchecked sentinel wrappers (sysconf RLIM arm, getloadavg,
  getdtablesize, ulimit, getdomainname). `@def378cd` -- **NEVER COMPILED; do NOT
  take blind** (main's warning).
- `getuid`/`geteuid`/`getgid`/`getegid`/`getppid` = `0xFFFFFFDA` (-38) ENOSYS
  sentinel: a separate A-3-surface chunk (stratumd consumes the uid), main's,
  landing right after B-0. R-2 crate-tail, not R-1.

## R-0: DONE (2026-09-21)

1. DONE -- `../libc-thylacine/` with `src/unix/thylacine/mod.rs` (compiler-bounded
   to std's surface, ~117 base syms + 71 errno/signal/wait extras the grep
   snapshot missed). Captured: `patches/libc-0.2.189-thylacine.patch`.
2. DONE -- rust-src std arms patched IN the sysroot (no separate copy). Captured +
   validated: `patches/rust-src-thylacine.patch` (applied to pristine -> rebuilt
   green).
3. DONE -- `[patch.crates-io] libc` is in rust-src's `library/Cargo.toml` (build-std
   does not honour the user crate's patch). A `tools/` recipe is not yet written;
   the build command is in `patches/README.md`.
4. DONE -- `std` compiles for `aarch64-unknown-thylacine` (the R-0 exit). No Mac
   hold needed after all (build-std at -j2 is modest, ~13s clean).

## R-1 DONE (2026-09-21) -- std RUNS ON DEVICE

The cargo-built Rust `std` hello RUNS on Thylacine. `tools/test-interactive.sh
rust-std-hello` -> **`PASS: rust-std-hello`** (HVF, ~32 s): login on `ut`, then
`/bin/r1hello` prints `R1-HELLO: PASS` after exercising stdout, a HashMap
(alloc+hash), threads (spawn/join over the pthread/torpor path), and a caught
panic (the unwinder + libunwind). File-read + TCP were informational then.

- **The binary**: a static `ET_EXEC` aarch64, 499792 B, no PT_DYNAMIC, W^X-clean
  (the pouch-hello shape the kernel loader accepts). At R-1 the fork toolchain
  silently dropped the `-static-pie` rustc asked for; since B-1d the driver
  refuses `-static-pie` (ARCH 6.5, decided 2026-09-24: PIE only where the loader
  places code), so the target sets `static-position-independent-executables`
  false and rustc asks for the `-static` link it was getting anyway. Built by `build_rust_progs` (below).
- **std arms beyond R-0** (both in `patches/rust-src-thylacine.patch`, now 13
  files): `sys/io/error/unix.rs` errno `__errno_location` (surfaced at LINK);
  and `sys/fd/unix.rs` -- thylacine JOINS the no-`writev`/`readv` cohort
  (espidf/horizon/vita/nuttx): `write_vectored`/`read_vectored` fall back to
  single `write()`/`read()` and `is_*_vectored()` return false, because pouch's
  libc ENOSYSes `writev`/`readv` for every fd (main-recorded). std's `println!`
  via `LineWriterShim` would otherwise take the vectored path. The full 13-file
  patch re-validation (apply-to-pristine -> bit-exact rebuild) is DONE (below).

## Command (2026-12-22)

`std::process::Command` starts programs with `posix_spawn` alone; there is no
`fork` and no `exec`. What works: arguments, environment, `current_dir` (pouch
patch 0076), `process_group` (patch 0077), pipes and files for the three
standard streams, `kill`, `wait`, `try_wait`, and a `PATH` given to the child,
which is the one searched. A child in a group of its own is out of reach of the
terminal's ^C, and `killpg` on that group is refused, so end it by its pid.

What cannot be done is refused with `ErrorKind::Unsupported`, never left out:
`pre_exec`, `uid`, `gid`, `groups`, `chroot`, `setsid` and `exec`.
`/bin/r1hello` checks all of it with itself as the child.

## TCP and pipes (2026-12-22)

`std` flags a pipe or a socket close-on-exec by `ioctl(FIOCLEX)`, and Pouch's `ioctl`
answered `ENOTTY` until patch 0078, so no `TcpStream` ever connected and
`Command::output()` could not make its pipes. R-1's TCP leg said `skip` for any error,
which hid it. The file and TCP legs gate the verdict now.

What `r1hello` runs is what is known to work: stdout, `HashMap`, threads, a caught panic,
`Command`, `fs::read`, `fs::metadata`, `TcpListener` and `TcpStream`. The rest of `std` compiles
and has not been run here. Two calls fail by design until a socket is a kernel descriptor:
`TcpStream::try_clone` (`ENOSYS`) and the read and write timeouts (`ENOPROTOOPT`).

## Two traps on the way to R-1 (both cost boots, both worth knowing)

- **The witness path.** ramfs binaries are reached from the ut SESSION as
  `/bin/<name>`, NOT `/<name>` (the session root is the pool; `/bin` binds the
  ramfs root -- see `/bin/jit-prover` in ls-ci). The witness used `/r1hello`
  (session root, absent) and looked like a silent std fault for many boots;
  it was `ls: no such file`. The fix is one word: `/bin/r1hello`.
- **build-std does not see a rust-src edit outside the watched set.** The
  `build_rust_progs` staleness guard now DERIVES the patched-file set
  (`grep -rl thylacine` over `library/std/src`) rather than a hand-kept name
  list, so a newly-patched file (like `sys/fd/unix.rs`) can never be silently
  missed. On a change it forces `rm -rf target` (the build-std fingerprint trap).

HOW IT IS BUILT + WITNESSED:
1. `build_rust_progs()` in tools/build.sh -- cargo build-std over the forked
   libc + patched rust-src, links via `pouch-clang`
   (`CARGO_TARGET_AARCH64_UNKNOWN_THYLACINE_LINKER` pins the wrapper), strips
   with `llvm-strip`, and stages the ET_EXEC at `$BUILD_DIR/pouch/progs/r1hello`.
   Called after `build_pouch_progs` in the `build_all` chain; also a standalone
   target (`tools/build.sh rust-progs`). GATED to self-skip (announced) off the
   track-R box: no `cargo`, no pinned `nightly-2026-09-20`, a rust-src without
   the thylacine patch, or an absent `../libc-thylacine` each skip cleanly. A
   staleness guard reuses the staged binary unless a rust input changed, and on
   a change does the from-scratch `rm -rf target` the build-std fingerprint trap
   needs (it watches the forked libc tree + the two patched rust-src files whose
   edits gate the compile/link -- the exact edits `-Z build-std` does NOT
   detect).
2. `r1hello` added to the `pouch_bins` list in `build_ramfs` (-> `/r1hello`); the
   copy loop's `-f` guard stages nothing when build_rust_progs self-skipped.
3. `tools/interactive/rust-std-hello.exp` -- logs in, runs `/r1hello`, asserts
   `R1-HELLO: PASS` + each per-leg OK token (a fast-fail arm on a `FAIL` line).
   ut connects the child's stdout to
   the console, so tokens are visible -- joey's `pouch_smoke_one` drains to a
   buffer and does NOT echo, so it is the wrong witness for per-leg visibility.

AS-RUN (R-1 CLOSED @a6009acd): built with `tools/build.sh kernel --config ci`
(the gate image; `build_rust_progs` stages `/bin/r1hello`), witnessed by
`tools/test-interactive.sh rust-std-hello` -> PASS (HVF, ~32 s). The
`write_vectored` risk called out in the plan was real and is closed by the
`sys/fd/unix.rs` no-vectored cohort join (above); the other pouch gaps
(fcntl/dup/dup3) R-1 did not exercise.

RE-VALIDATED (2026-09-21, after close): the full 13-file
`patches/rust-src-thylacine.patch` applies to a truly-pristine rust-src and
rebuilds bit-exactly. Method: `rustup component remove/add rust-src` on the
pinned nightly, then DELETE the leftover new-files rustup's remove does not
(`os/thylacine/{fs,mod,raw}.rs` are not in rustup's manifest, so remove leaves
them -- they must go for an honest pristine), then `patch -p1 --dry-run` (clean,
0 fuzz), apply, and diff all 13 against the working tree (13/13 byte-identical).
A forced `tools/build.sh rust-progs` then recompiled core/libc/std/alloc/unwind
green and produced `r1hello` sha256 `1c300f19...` (499792 B, ET_EXEC, no
PT_DYNAMIC) -- byte-IDENTICAL to the R-1 witness binary, so the PASS transfers
without a redundant re-boot. libc's patch (against the sibling
`../libc-thylacine`, not rustup-managed) was untouched and survives remove/add.

REMAINING: thyla-pi (real V3D/KVM silicon) real-silicon confirmation of the same
witness -- CONFIRMATION, not a blocker (R-1 is done). The track-R toolchain is
not on the pi; simplest is to run the Mac-built image on the pi's qemu.
