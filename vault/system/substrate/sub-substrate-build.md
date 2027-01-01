---
id: sub-substrate-build
type: sub
parent: moc-substrate
title: "The build — targets, the ledger, and the four guards on a stale artifact"
code:
  - .gitignore
  - third_party/rust/smoltcp/.vscode/settings.json
  - third_party/rust/thiserror/build/probe.rs
  - third_party/libsodium/builds/msvc/build/buildall.bat
  - third_party/libsodium/builds/msvc/build/buildbase.bat
  - tools/patch-crates.py
  - tools/build.sh
  - tools/patch-crates.py
  - tools/mkcpio.py
  - tools/board-query-ramfs.py
  - tools/test-board-query-ramfs.py
  - tools/board_ramfs.py
  - tools/board-read-ramfs.py
  - tools/test-board-read-ramfs.py
  - tools/mkdisk.py
  - tools/build-config.sh
  - tools/build-manifest.toml
  - tools/forage.sh
  - tools/test-forage.sh
  - tools/test-webkit-program.py
  - tools/test-webkit-nogl.py
  - tools/test-webkit-made-of.py
  - tools/test-build-inputs.py
  - tools/test-build-config.sh
  - tools/configure.sh
  - tools/test-configure.sh
  - tools/check-flag-words.py
  - tools/check-audit-rows.py
  - tools/check-builder-paths.py
  - tools/test-builder-paths.py
  - tools/people-image.py
  - tools/people-image.list
  - tools/check-doc-tables.sh
  - tools/check-test-registry.py
  - tools/check-test-dying-slots.py
  - tools/check-kernel-stack.py
  - tools/test-host-boundaries.sh
  - tools/stratum-src.sh
  - tools/test-stratum-src.sh
  - tools/check-pic-archives.py
  - tools/test-check-pic-archives.py
  - tools/openssl-onebin.py
  - usr/ports/openssl/patches/0001-armcap-read-the-cpu-features-from-getauxval.patch
  - usr/ports/openssl/patches/0002-rand-unix-seed-from-getrandom.patch
  - usr/ports/openssl/patches/0003-rio-notifier-wake-quic-through-a-pipe.patch
  - usr/ports/openssl/patches/0004-test-drbgtest-has-no-fork-on-thylacine.patch
  - usr/ports/openssl/patches/0005-bss-dgram-send-with-sendto-on-thylacine.patch
  - usr/ports/curl/tests/curl-embed.c
audit: none
guarded-by: []
validated-by: [prose, gate-smp]
locks: []
abis: []
design: ["docs/TOOLING.md", "docs/BOARD-CARD-WARDEN.md"]
created: 2026-08-01
updated: 2027-01-01
---
## The kernel by itself (2026-12-30)

`tools/build.sh kernel-image --build-dir=DIR` compiles the kernel and runs all the checks that `kernel` runs on it, and stops there: no program, no
ramfs, no disk. `build_kernel` begins with the same function, so there is one list of checks. It wants a new folder, for the settings that another build
left in one would be in this kernel, and refuses `build/kernel*`, where the other targets keep theirs: a kernel there would not be the one of the image and the record beside it. Its record is `DIR/.config`, and `build/.config` stays. It is for the
kernel of a board's card, which is `--release --production` and goes with an archive of its own. Without `--build-dir` nothing is built.

## CM4 firmware diagnostic from RAM (2026-12-29)

The firmware query and all three read profiles use `tools/board_ramfs.py`
for isolated Cargo builds, ELF checks and checked publication to a new
name. The front ends separately fix the programs and expected members.
On a host that has the sources of Rust's library installed, rustc names these by their place there, in every panic message. The builder gives
them back the name that they have without (`/rustc/COMMIT`), so the bytes do not say which kind of host it was. Save the reported Rust and Cargo versions for the fresh comparison on
the day of a trial. The private builds enable the ordered-counter feature
of [[sub-libthyla-rs]]. In each linked board-owner and cardfs, require
a CNTVCT_EL0 read and an adjacent preceding ISB for every such read.
Inspect aligned words in allocated executable ELF sections, resetting at
each section boundary. The executable segment includes data. A byte
search across the segment would mistake that data for instructions.
The check assumes trusted compiler output and checks no control flow.
`tools/board-read-ramfs.py` requires one profile. All use
[[sub-board-owner]]'s board-read as joey, a private [[sub-warden]]
example, cardfs, power-key and the matching salt and sizes in a
read-only board-read.card. Require the no-retries, NOT CLEAN and
permanent failure messages in cardfs itself for all three profiles.
The first two alone can miss a request that ended in error. Text in
the reader cannot qualify a server. Verify the source revision and
check the full report at runtime even when every byte matched.
Only `--cm4` includes the physical owner.
`--qemu` omits it. `--qemu-owner` builds the simulated owner's example
separately and requires QEMU warnings in both example binaries. Reject
QEMU warnings in every physical executable. Do not select
an image from existing artifacts. Neither tool probes or writes a disk.

`tools/board-query-ramfs.py` builds an isolated initrd for the first
run of [[sub-board-owner]]. Use the same RAM contents for the emulator
and the physical unit. A fresh, offline Cargo build selects three
artifacts. `board-first` becomes `bin/joey`, [[sub-warden]]'s
`cm4-query` becomes `bin/warden` and `board-owner` retains its name
under `bin`. Only PID 1 starts Warden. The diagnostic has no login,
card server, keys or writable disk. No ordinary image is modified.

`mkcpio` emits the directory first and the three files with read and
execute permissions. The builder checks role markers and rejects
links, a wrong ELF target, unexpected members and builder paths.
The exact bytes are read back before linking the temporary file at a
new destination. Existing paths are never replaced. Rebuilding with
`--check` must reproduce the whole file, including the trailer.
This assumes a trusted build and filesystem. See
`docs/BOARD-CARD-WARDEN.md` for the test command and proof limits.

## The fid cap check (2026-12-15)

`tools/check-fid-cap.py`, run in the kernel build's textual checks after the device-access
form check: `--self-test` first, then `--stratum "$(stratum_src_dir)"` compares
`P9_SESSION_FIDS_MAX` (`kernel/include/thylacine/9p_session.h`) with Stratum's
`STM_9P_MAX_FIDS` (`include/stratum/9p.h`); a difference, a missing or doubled define, or
an unreadable header stops the build (ARCH 21.12 part 3: the cap is Stratum's, compared
rather than copied).

## The scenario chord check (2026-12-26)

`tools/check-scenario-chords.py` runs right after the expect form check, fatal, its self-test
first: a scenario may press only a chord that is bound ([[sub-substrate-interactive]]).

## The kernel stack check (2026-12-25)

`tools/check-kernel-stack.py`, after the deferring-lock helper check: `--self-test`, then `--elf`
over the kernel just linked, in both flavours (`KERNEL_TESTS`); a sanitizer build runs the self-test
alone, since its frames are the sanitizer's. It stops the build when the deepest chain of a thread, an
interrupt on top included, leaves less than 3 KiB of the 16 KiB stack (ARCH 8.12 has the method and
the figures). `llvm-objdump` gives the frames and the direct calls; an indirect call is found by its
source line (`llvm-symbolizer`), and what it reaches by every value the C puts into that member,
variable or parameter, or into any element of a `static` array whose every mention is one element by
value. What cannot be followed fails, and is not left out: an origin of another form,
a function neither the C nor the assembly shows, unless it calls nobody (the atomic helpers, which a
macro writes) or is a piece that
`-moutline` took out of several functions of the suite (`OUTLINED_FUNCTION_n`: read like any
other, by its instructions), a frame set from a register, a function the vectors call that the lists do not name. Values that only `kernel/test/` sets add nothing.
A function counts once in a chain, but for the ones in `AGAIN`, each with how often: a relative
path is resolved again once it is joined, and the end of a session ends the one that took its
place, whose cached images then go in the same chain. `ONCE` takes that back below a function that
holds the session: there each of them is in a chain once at most. A row whose number no chain reaches fails: a function on the ring is then missing from it, and
the way round ends there. A ring of calls that is gone round and is not in that table at all is
counted too low, and nothing says so: whoever writes one adds its row.

Three tables hold what a graph cannot know, a reason in each row: `ONLY` (an indirect call's
receiver is one device), `NEVER` (what is not reached below a function: a walk closes no
connection), `HELD` (the reference dropped there is not the last). The pipe ends of a pipe mount are in
no row of `NEVER`: whoever holds the last file of its session closes them, an unmap too. A row that
keeps nothing out fails, so a table cannot outlive what it was written for. The self-test runs the whole of it over a
small kernel of its own, with sums worked out by hand, and the search over 400 small graphs beside a
walk of every chain in them: it leaves out what an answer it has already says is not the deepest.

It needs `llvm-objdump` and `llvm-symbolizer` (`LLVM_PREFIX`) and the `-g` that every kernel build has.

## The WebKit number check (2026-12-25)

`tools/check-webkit-numbers.py`, after the expect form check, on every build with or without
`CHUNK_WEBKIT`: the numbers of the kernel's in the added lines of `usr/ports/webkit/patches` (call
numbers, rights, records, and limits that must stay below the kernel's) against the kernel's headers. WebKit cannot include
those, and most builds do not compile it. `--self-test` first, which halves each of the kernel's
numbers and wants its comparison to fail; a pattern that is found in no place or in two stops
the build. A limit that the kernel has raised prints a note and stops nothing.

## Purpose

Produce the bootable image: kernel ELF + flat binary, the native and Rust
userspace, the pouch POSIX sysroot, the Go GOROOT, the Clade toolchain, the
`ramfs.cpio` initrd, and two Stratum pools with their keys: `pool.img` and `system.img`.

## Contract

`all` is an ALIAS for `kernel` — the same chain:

```
all -> kernel -> { userspace, pouch-progs, stratumd, pool-fixture, ramfs, disk }
```

Sub-targets build one stage each. `clean` is the only true from-scratch
reset.

The dispatcher is authoritative for the target list: it has 21 named arms,
including `dosbox-x` and the Clade staging targets. The unknown-target help
lists 17 and omits `quake-host`, `clade`, `stage-clade`, and `stage-storm`;
the introductory comments are also not an exhaustive inventory.

**Every run ends with a `SUMMARY for target ...` block listing exactly what
was BUILT / REUSED / PRESERVED.** That block is the contract: read it to
know the resulting state rather than inferring it from the target name.

## Mechanism

### Patched crates (`patch-crates.py`)

`third_party/rust` stays as published, and a change to a crate is a patch series in
`usr/ports/CRATE/patches`, as for every other port. `patch-crates.py` writes
`build/crates/CRATE` from both, and `[patch.crates-io]` in `usr/Cargo.toml` (and in
`tools/host-tests/netd/Cargo.toml`) names that directory. So **cargo needs it to exist
before any command in `usr/`**, a `cargo check -p` of another crate too: `build.sh`,
`test-rust.sh`, `test-loom-client.sh`, `test-tapestry-payload-borrow.py`,
`test-test-levers.py`, `test-pouch-net.py` and `test-netd-faults.py` run it
first, and a person who gets "failed to load source for dependency" runs it by hand. It is
stateless: it makes the whole crate again in a temporary directory (0.1 s), moves over what
differs and removes what does not belong, so a fault planted in the copy does not outlive
the next run, and an unchanged crate is not built again.

Cargo stops checking the vendored copy of a crate that is patched, and drops its checksum
from `Cargo.lock`. The script does both: the release's registry checksum stands in it, and
every published file is hashed against `.cargo-checksum.json`. Patches apply as
`apply_patch_exact` has it, without fuzz or offset. A crate by path shows its own warnings,
where cargo hides a registry crate's, so the copy's manifest is given `warnings = "allow"`.

### Fresh-checkout vendor integrity

Generic `build/` and `.vscode/` ignore rules also match inside vendored source.
Exact exceptions in `.gitignore` preserve smoltcp's editor settings,
thiserror's build probe and libsodium's two MSVC build scripts. These are
upstream source, not generated artifacts. Cargo validates the Rust files
against each crate's `.cargo-checksum.json`, so omitting them aborts a fresh
worktree's build before compilation. The MSVC files do not participate in the
ARM build, but must remain present to preserve the vendored tree.

The September 24 repair was verified by enumerating all Cargo manifest paths
and SHA-256 hashes, restoring the two absent Rust files only after hash
comparison, comparing both libsodium files between the established Main/Aux
checkouts, and completing a fresh `tools/build.sh kernel`. The broader local
check is `git ls-files --others --ignored --exclude-standard third_party/`:
review any result before vendoring or landing. A clean clone cannot detect
files that were never committed; run that check in the populated source tree
as well. An automatic build guard is a separate Aux follow-up.

See [[chg-2026-09-24-vendor-checkout-integrity]].

### Typed configuration and external inputs

`build-config.sh` loads the typed configuration axes, presets and fragments;
its tests check parsing and precedence. `build-manifest.toml` records external
inputs, while `forage.sh` resolves and checks those inputs before a build.
`MANIFEST` and `FORAGE_ROOT` isolate fixture tests; they are not permission to
silently substitute downloaded bytes for a pinned archive. DOSBox and game
baking follow the same configured input path as the existing toolchain.
A download may name a `mirror` beside its `url`. `forage.sh` asks it only when the
first address fails, and the pinned `sha256` decides about the bytes of either.
The WebKit sparse checkout applies the whole patch series even for JavaScriptCore alone.
Patch 0020 needs both `Source/WebCore/Modules/fetch` and `Source/WebCore/Modules/streams`.
Patch 0022 needs `Source/WebKit/WebProcess/Network` and `Source/WebCore/Modules/websockets`.
Patch 0024 needs `Source/WebKit/Scripts/webkit` for the IPC generator's list of shared buffers.
The manifest includes these directories so an existing sparse checkout can widen before applying patches.

The display-group `HALCYON_INTERACTION_QUALIFICATION` bool defaults off in all
presets. Its environment shim is `THYLACINE_INTERACTION_QUALIFICATION`; the
Rust build maps the enabled value to `halcyond/interaction-qualification` and
logs it. This development option exposes the HIN1 adapter and expanded pool
for HI1-R24 qualification. Normal builds keep media-only discovery. Tests pin
the production/default refusal and explicit enabled export.

The kernel-group `PRIVATE_ASYNC_QUAL` bool, default off and in no preset, sets
the CMake option `THYLACINE_PRIVATE_ASYNC_QUALIFICATION`. CMake announces the build as not a
release default, and `build.sh` builds that kernel into
`build/kernel-private-async-qual`, so a qualification build never replaces
`build/kernel`. It routes the reserved private Loom ABI
([[sub-kernel-loom-bridge]]). `test-build-config.sh` pins both the refusal and
the export.

The compile-group `TEST_LEVERS` bool (operator vote 136, #880), default on and
off only in `configs/production.config`, has the environment shim
`THYLACINE_TEST_LEVERS`. The display stack's test levers live behind the
`test-mode` cargo feature of tapestryd, halcyond and lictor
(`TEST_LEVER_BINS`), and that feature is a default one. With `TEST_LEVERS=n`
the workspace `cargo build` leaves the three out (`--workspace --exclude
tapestryd --exclude halcyond --exclude lictor`, derived from
`TEST_LEVER_BINS`), and one more invocation builds them, `-p tapestryd -p
halcyond -p lictor --no-default-features --features
tapestryd/guest,halcyond/guest,lictor/backend` (plus
`halcyond/interaction-qualification` when that is on; it moves out of the
workspace invocation, where halcyond is no longer selected). Leaving them out
of the workspace build is what keeps corvus and caps-probe clean: Cargo's
resolver 2 unifies a shared dependency's features across one invocation, so
building lictor, or tapestryd (whose `test-mode` turns lictor's on), with its
defaults would link a test-mode lictor library into both, and no by-content
check of their binaries could see it. So before building, `test_mode_packages`
asks Cargo's own resolver (`cargo tree -e normal,build -f '{p}|{f}'` over each
invocation's exact selection and features) which crates get `test-mode`: none
in either invocation under `n`, and each lever crate in the default build
under `y`, plus lictor again with lictor left out of the selection -- the
positive controls: the first shows the check can fire, the second that it
sees a `test-mode` reaching a crate only through another crate's features
(tapestryd's turns lictor's on), which is the path to corvus and caps-probe.
The parse strips the ` (*)` cargo appends to a repeated package's line before
reading its features.
`READINESS_QUAL=y` is refused with `TEST_LEVERS=n`, because the readiness
probe puts libthyla-rs's test hooks in every binary. Then, in every build, a
verdict by content (`test_levers_verdict`): each lever crate says `test levers
compiled in` at startup from code under the feature, so build.sh greps the
three binaries for that text and fails a stripped build that still carries
it, and a default build that lacks it, because a missing marker would make
the stripped build's absence prove nothing. It runs twice: on the binaries
just built (each must exist), and in `build_ramfs` on the binaries actually
staged (a missing one is skipped), so `build.sh ramfs` after a build of
another config, or a host that skipped the Rust step, cannot stage an earlier
build's levers into a `TEST_LEVERS=n` image. The ledger records which held,
and `check-production.sh --all` fails unless the production build's ledger
says `test levers: STRIPPED`, so a build that skipped the Rust step cannot
pass having checked nothing. `test-build-config.sh` pins that only production
sets n and that both values export. The Rust step is its own function,
`build_userspace_rust`, called plainly so `set -e` still applies, and every
cargo call in it also returns explicitly on failure. `tools/test-test-levers.py`
(a host checker) drives it against a stub cargo that records each invocation
and models resolver 2 for the lever crates: the exact build commands under y
and n, the interaction-qualification placement, the readiness refusal before
any cargo call, both controls, the content verdict both ways, the staged
verdict's place in `build_ramfs`, and the resolver check against the REAL
cargo on the real workspace. Its `--mutants` pass removes each check in turn
and requires the matching case to go red.

The compile-group `READINESS_QUAL` bool, default off and in no preset, has the
environment shim `THYLACINE_READINESS_QUALIFICATION`; the Rust build maps it to
`kaua-term-probe/readiness-qualification` and logs it. The feature turns on
libthyla-rs's `poll-worker-test` hooks, which Cargo unifies across the workspace
build, so every binary in that image carries them: a fixture image, never a
release. `readiness-qualification.exp` and `service-readiness-failure.exp` boot it
([[sub-substrate-interactive]]). `test-build-config.sh` pins that no preset sets
it, that each exports 0, and that an explicit set exports 1.

KASLR (I-16) and the kernel hardening flags are not configuration: every
image has both ([[dec-2026-10-27-build-knobs]]). The schema has no `KASLR` or
`HARDENING_FULL` symbol and `build.sh` no `--kaslr` or `--hardening-full`.
A profile that still names a symbol the schema lacks loads anyway:
`bc_set_one` names the symbol, `bc_load_file` names the file and the line it
skips, and the lines after it apply. On the command line an unknown `--set`
symbol, an unknown flag or a missing `--with` fragment stops the build.
`test-build-config.sh` pins the stale-profile load and that every shipped
preset and fragment loads without a warning.

A legacy `THYLACINE_*` variable the caller already set wins over the config
(the D-b transition shim), and `bc_export` writes the value it honoured back
into the config, so `build/.config` records what the later stages read: a
`THYLACINE_BAKE_CLADE=1` bake records `CHUNK_CLADE = y` over the preset's `n`.
A bool's `1`/`0` reads back as `y`/`n`, and any other value is recorded as
itself. Until 2026-10-29 the record kept the overridden value. The record says
what was asked for, not what landed: a clade bake with no staged toolchain is
skipped with a warning, and populate's "payloads verified PRESENT" line is the
content truth. `configure.sh` writes profiles through the same emitter but
never exports, so a profile records the user's choices, not the shell's. Only a
build that succeeds writes `build/.config`: it emits `.config.part` once the
config resolves and moves it into place after its target returns, so
`--show-config` (which prints and writes nothing) and a failed build leave the
last good build's record. Until 2026-10-29 the record was written before any
stage ran, so either could leave it naming a config no image had been built
from.

`FIRST_START=y` makes an image without an owner (`docs/FIRST-START.md`): its pool is as `stratum-mkfs` leaves it, with nothing in
it, for joey fills it at the first start ([[sub-stratum-boot]]). Nobody serves the pool in such a bake, `on_disk` refuses a path that
would go into it, and no `in` of the list below may lie on it. No recovery phrase is made or logged. The archive for people is
`ramfs-people.cpio`, which has no `bin/system.key`: each person's disk has a key of its own, which the Mac app puts in
([[sub-mac-app-machine]]). `mkcpio.py --add` makes `ramfs.cpio` of it with the key of this bake's pool, for the harness, in the same way. `bc_resolve` refuses it beside anything that `BC_NOT_FOR_PEOPLE`
names (accounts, tests, development levers, private interfaces, the console renderer that leaves the serial
line on, the bundle that can carry the builder's token, and what the list below leaves out) and beside a sanitizer's kernel, and changes nothing for the caller. `bc_export` refuses
it again, since a legacy variable that the caller had set wins over its symbol there. The pool's record says
`owner=none` then, and `owner=baked` otherwise, and `not-for-people=` with the switches of that list that were on.
Beside the kernel and the ramfs `bc_say_whom` writes `<file>.for`, `people` or `developer` with the file's digest, and the
commits of this repository and of Stratum's that it is made of (`bc_sources`; the pool's record has them, and in `system-disk=` the digest of the text
that only this bake's disk has): the kernel, the ramfs and the system's disk can be of three builds, and `pack-guest.py` asks each. `configs/people.config` is the image that is given away.

**What an image for people holds is written out** (vote M139). `tools/people-image.list` has a line for each program of the
ramfs and each path of the pool, `in` or `out`; the longest name that fits counts, and a pattern stands only in `out`.
`people_image` asks `tools/people-image.py` in three places: `build_ramfs` of everything that is staged, just before the look
for the builder's paths, and `pool_put` and `pool_write` of each thing on its way into the pool. For people the ramfs loses
what is `out`, and the pool refuses it, so a stage that people do not get has to ask `first_start` itself: the test containers, the
card pictures, Go's warmed cache and `ambush-child` do. In a developer's image everything stays, but a name without a line ends
the bake: whoever adds a program decides there whether people get it. `--self-test`, which every build runs, reads joey too: what
it names outside `#if THYLA_BOOT_PROBES` may not be a program that is `out`, or an image for people ends at its start. The pool's record says `people-list=kept` at the
end. `net-demo.ut` and `fun.ut` are demonstrations and stay out; the deck stays, for the manual opens it.
A path that is `in` has to be written under the settings of `configs/people.config`, or no image for people is made: `test-builder-paths.py`
reads the conditions around each write into the pool and asks them with those settings, so that is known before a bake.
Of what this build does not make, Go's checkout has to be clean (`src`, `lib`, `VERSION`, `go.env`; the headers of `pkg/include`,
which no repository has, are taken from `src/runtime`), and a DOSBox-X that is passed over leaves none of an earlier build.

`POOL_SIZE` (`THYLACINE_POOL_SIZE`) makes the pool larger than the bake needs, for one that is somebody's for good: a pool
cannot grow. A size that the bake would not fit into is refused.

**No program of the image says on whose machine it was built, or where.** Panic messages, `__FILE__`, debug
information and Go's line tables hold the paths of the sources, and an image had some 5,000 of them in its ramfs
and 8,000 in the Go tree of its pool, each with the name of the account that built it. The source tree reads as
`/thylacine` now and everything else in the builder's home as `/build`. `SOURCE_NAMES` has the maps for clang, each
directory as it was given and as it is without links, since cargo takes its directory from the system and a shell
remembers how it came there. `tools/pouch-clang` and the guest's three cmake toolchains have the same; the two for Pouch give them by
`add_compile_options`, for CMake keeps `CMAKE_C_FLAGS_INIT` of a build directory's first configuration. The libraries that
`meson` builds get them in the compiler's own words, and ICU and musl in their flags. The builds of
`usr/` get them by `cargo --config`, which joins its array to the flags in `usr/.cargo/config.toml`; `RUSTFLAGS` in the
environment would replace those, the linker script and the hardening among them. Go has `-trimpath`: the `go` command
of the image then finds its GOROOT by its own place, which is what it did before, since the path built into it did not
exist there. Only the cache at `/go-cache` is made without it, for a package's place in the cache follows from the
flags, and the device's builds have none; it is warmed by the packages' names, since a program compiled for the
purpose was the one entry with a path in it.

`no_builder_paths` looks through what is staged with `tools/check-builder-paths.py`: the bytes of the files, the names
of files and directories as the image has them, and what links point at. It looks at the kernel, at the ramfs before it
is packed, and at the pool. Everything enters the pool by one of two functions. `pool_put` looks at a tree where it is
staged. `pool_write` keeps a copy of each single file in `build/pool-files`, under the name that the file has in the
pool, and writes the pool from that copy; the copies are looked at together at the end and removed, for many of the
sources are temporary and gone by then. A directory is found when it stands whole: `/home/ann` is in `/home/ann=/build`
and in `/home/ann/x`, and `/home/anna` is another one.

An image for people (`FIRST_START=y`) is refused with one path in it, and so it is with the password or the imperium key
of the test account michael, which stand in this repository (`--text`): a program that has them would log in as that user. At the end
its pool's record says `builder-paths=none` and `test-secrets=none` beside `people-list=kept`, which `pack-guest.py` asks for, each by itself. A developer's image is made all the same and says which files have one: the clade
takes hours to build, is mostly fetched and has no maps, and an image for people that is asked to have it is refused when
it names the builder. What cannot be looked at goes into neither. The look sees nothing in what is compressed or
encrypted, and of directories it asks for the two only, so a fork or a cargo home outside both keeps its path. The other test
secrets are words that stand in other texts too; joey alone has them, and has these two beside them.

The maps are an input of what the build keeps. The sysroot says in `.source-names` which names it was compiled with and
is stale with others; making it anew empties `build/pouch`, and all that was linked with it follows. The file has the
names alone and not the directories they stand for, so a clone of `build/` in another worktree stays fresh. `/r1hello` is
now compared with `libc.a` and with `libunwind.a`, both of which it holds: a new C++ runtime replaces `libunwind.a` without
a new sysroot, and the program kept the old one.

`tools/test-builder-paths.py` runs before every target but `clean`, with the checker's own test. It takes the names, `no_builder_paths`,
the two ways into the pool with `people_image`, and the look at the end out of `build.sh` and drives them against a stand-in for `stratum-fs`,
for a tree inside the builder's home and for one outside it, each reached by a link. It reads the three toolchains with
`cmake`, and in `build.sh` it refuses a compiler for the guest without the names, a third way into the pool, a call of
the two that does not stop the bake when it fails, and anything between the look at the ramfs and its packing.
`pool_write` refuses a file that comes behind the last look. `--mutants` plants a fault for each case and fails when a
case has none that turns it red.

`build/pool-contents` is the content record of the pool. The mint writes it
fresh, and populate appends `payloads=` only after it has stat-verified each
payload in the pool. Under `THYLACINE_MKFS_PRESERVE=1` neither runs, so the
old record survives with its pool. Since 2026-10-29 the payloads include
`SESSION` when the Halcyon session lever baked `/lib/halcyon/session`. It is a
mode, not optional content, recorded so a host-side gate (`lc_require_image`)
can refuse a session pool before it boots one. `GLQUAKE` and `VIRGLPROVE`
arrived the same day: `stage_clade` stages `tyr-glquake` and `virgl-prove` only
when `build/clade/gl` holds them, so `CLADE` (verified by `clang++`) does not
imply either.

`vkquake` and `thylacine-vk-sdl-prove` come prebuilt from `build/clade/gl` too. `prebuilt_window_pays` stages one only
if its window client names who pays for its pixels (2026-12-25), since tapestryd refuses a window that nobody pays
for; the build says which it left out. It looks for the word ` fund=` as a string of its own: Mesa's, for
buffers, is part of a format string, and is in a program whose window client is old.

The lever selects a kernel, never a ramfs. `build/ramfs.cpio` is shared by every
kernel dir, so its contents cannot differ by image. The bridge's EL0 probe,
`loom-bridge-probe`, therefore sits in the curated `usr_bins` list of every
image. The kernel test holds it to the verdict its own lever implies.

`build_stratumd` tells CMake the compiler and the linker of this build (`LLVM_PREFIX`, `LLD_PREFIX`); the toolchain file's own are the Mac's.

Stratum's source is `$STRATUM_SRC` when it is set, else the checkout at
`~/projects/stratum` (`stratum-src.sh`). Its tree is at the repository's root;
a source is taken as Stratum's tree only when `src/btree_engine/engine.c` is
there. A checkout from before the tree moved to the root (2026-11-14) has it
under `v2/` and the old prototype's tree at the root, which configures but has
no `stratumd` target: building it fails with a CMake error that names no fix.
So it is refused first, with the `git -C <checkout> pull --ff-only` that brings
it up to date (local changes put away first) or an up-to-date `STRATUM_SRC` as
the way out; so is a source that is not Stratum's tree, cannot be read, is not a
directory, or is not there, each said as such. A Stratum that is too old for this tree's `joey` is refused too: `stratumd` ends at an option that it
does not know, so such an image would build and never come up. The options that are looked for are those that stand in `joey.c` between the first name of a
`stratumd` and the last sentence of the boot's, so a new one is asked for as soon as it is written there; the refusal names those that are missing, and a `joey.c`
that shows none is refused as well. `kernel`, `all` and `stratumd`
refuse before any step runs, so no kernel, userspace or sysroot work (a sysroot
rebuild empties `build/pouch`) is spent on a build that cannot finish;
`build_stratumd` and `build_stratum_host_tools` refuse again on their own paths,
and the host tools' stale check reads a refused source as stale, so the `pool`
step reaches the refusal rather than taking tools built from the old tree as
current. `THYLACINE_MKFS_PRESERVE=1` with a bake's five files present is decided before
the stale check: it runs no host tool and needs no source. The stale check
watches `third_party/` too, since BLAKE3 and xxHash are compiled into the
tools. The same file drops a Stratum build directory (`build/host-stratum`,
`build/pouch/stratumd-cmake`) whose `CMakeCache.txt` names another source tree,
since CMake refuses to configure it and the directory is only a cache; trees
are compared by their real paths (`CDPATH` ignored, a name starting with a dash
still a name), and nothing is dropped for a refused source, so a `STRATUM_SRC`
that is briefly wrong costs no warm build. (A checkout pulled to the new layout
drops its dirs once, since they were configured from its `v2/`.) A directory
whose cache names another place is dropped as well: it came with a `build/`
copied from another worktree, and CMake refuses it the first time a newer
Stratum makes the tools stale, which can be days after the copy. A tree or a
place that is gone counts as another: build.sh runs under `set -euo pipefail`, so a failed
`cd` into it is caught, never left to end the build without a word, and a cache
that cannot be read is kept for CMake to report. `test-stratum-src.sh` runs
these rules against made-up checkouts (each call of the build-dir rule as
build.sh makes it, under errexit, seen to return), and build.sh's own functions,
sliced from it with each one's single definition checked: the stale check, and
the builders with `cmake` stubbed, which must refuse before they configure,
drop or delete anything. The manifest's probe for the checkout is the same file,
so `forage.sh status` reports a checkout from before the move as absent, and
`forage.sh stratum` on a checkout behind its upstream names the pull rather than
reporting it gathered (a checkout already there is fetched, never merged).

An input the manifest does not declare is invisible twice over: `forage.sh
status` cannot report it missing, and whatever it feeds degrades without a
word. The static Linux git (`/viv/bin`, and the git-probe / git-net /
git-workflow bundles) was such an input until 2026-09-21 -- present only in one
worktree's `build/cache`, hinted at by `build.sh` as a forage target that did
not exist, and claimed as one by `docs/GIT-ON-THYLACINE.md`. `git-shell` had
failed 3/3 on main for eleven days as a result, with a timeout that read like a
broken git, because ut reports a missing command only in `$status`. It is now
`remote.static_git`: a `remote-pull` from the Pi that built it, sha-pinned, and
`do_remote_pull` verifies the pin of any pulled FILE (a pulled tree has none).
The gate SKIPs on an image without it.

**`build.sh kernel` is `build.sh all`, and this is the tree's most-repeated
footgun.** It pulls the whole chain including a pool re-bake driven by the
*ambient environment* — so running it without carrying `THYLACINE_BAKE_CLADE`
/ `THYLACINE_BAKE_GOROOT` / `THYLACINE_MKFS_PRESERVE` silently produces a
pool missing payloads a previous invocation had baked in. The gate learned
this the expensive way (#101); the countermeasure lives at the chokepoint,
in [[sub-substrate-gates]]. The populate also checks each staged, requested
payload is in the pool it just baked (`/goroot/bin/go`, `/goroot/bin/gopls`
when the stage has it, the game and library-test trees) and refuses the
bake when one is missing; the payloads it found go to `build/pool-contents`,
the list the host gates and `tools/test.sh`'s require flags read.

**Two staleness checks make the cache trustworthy, and both were added
after a stale artifact shipped.**

`sysroot_is_stale` — the pouch libc is cached and reused by `all`, so
editing a boundary-line patch used to link every pouch consumer against a
STALE libc. That is exactly what masked the A-2a `t_stat` 72→80 growth: the
kernel wrote 80 bytes into stratumd's stale 72-byte buffer, a silent stack
overflow that a "passing" boot hid. `build_sysroot` leaves a record of what it
read (`sysroot_made_of`, kept as `.made-of`): one sum over the vendored sources and
everything under `usr/lib/pouch`, one over the text of its recipes, the two compilers
(`host_compiler_sum`: what the host's clang says of itself with its directory, and its file,
which alone tells nothing where it is a small front of a shared library; `fork_compiler_sum`
for `libc.so`), and `sysroot_switches`, what the environment changes in it. The check
compares the record with the tree, and an input that cannot be read is stale: its empty
answer once equalled the empty answer of a record that was not there. It used to compare dates, for two directories
that somebody had thought of; a date is silent about a file that came with an
older commit or from another machine, and about a recipe. The system call headers
are copied into the sysroot and nothing in it is built from them, so a change
in them is a copy and no new libc. The boot probe stays underneath: a wrong
`libclang_rt` fails `/pouch-hello`'s outline-atomics agreement check.

The C++ runtime has the same (`libcxx_is_stale`, `.libcxx-made-of`): its recipe,
its sources in the LLVM fork as they lie there (`runtime_sources_sum` over
`RUNTIME_SOURCES`; a file nobody committed counts), and the bytes of the compiler
that built it. `need_cxx_sysroot` asks both and is
what everything linked with libc++ calls first. `recipe_text NAME...` is how a recipe
is read: the functions' lines without comments, and every setting at the top of
`build.sh` that they name. `recipe_sum NAME...` adds the compiler and the sysroot's
headers and stands in the stamp of every library's stage, so another recipe,
option or compiler builds the library again; `recipe_sum_cxx` adds the C++ runtime's record for a
recipe that has a C++ compiler. The headers are summed once, when `build_sysroot` has put
the last one there (`sysroot_headers_sum`, kept as `.headers`): `build_zlib` and SDL install
theirs beside them later, and a sum taken at every question made each library that was built
before them another one at the next build. `tools/test-build-inputs.py` changes each
of these alone, and lists every variable of the environment that a recipe reads with the
record that holds it: a new one is red until somebody says which. `tools/test-libcxx-copy.py`
takes `copy_file`'s loop out of the LLVM series and drives it with short, broken-off and failing calls and
a failing close.

What the tools read from the environment by themselves stands in no recipe, so it could stand in no record:
`CFLAGS`, `CPATH`, `CMAKE_PREFIX_PATH`, `PKG_CONFIG_PATH`, `MAKEFLAGS`, `RUSTFLAGS` (which would replace the linker
script and the hardening), `GOFLAGS`, `POUCH_SYSROOT` and their kin. `shed_environment` is the first thing that
`tools/build.sh` does: it unsets them and names in one line what was set. Its own knobs have names of their own and stay, and so do
a compiler launcher and a number of jobs, which change no program. The part `shed` of the same test sets every such name, and
derives two lists from the script itself: what it reads as `${NAME:-...}` has to stay, what its recipes hand to a tool has to go.

`stratum_host_tools_stale` mirrors it for the host-native Stratum tools. Its
predecessor rebuilt only when a *binary was missing*, so a Stratum source
edit shipped a stale host `stratumd` and the pool bake failed with "unknown
option".

**A fork that is absent takes its binaries with it.** `build_ramfs` bakes
whatever Go probe or Ambush binary `build/go` holds, and the builders skip when
their fork is absent, so an image built without the Go fork once carried an
earlier build's probes, which joey ran as current. `build_go_probes` and
`build_ambush` now delete their own binaries from `build/go` when they skip, as
`build_go_goroot` deletes its stage; `build/go/go-hello` is then present
exactly when this build made it, which `tools/test.sh` reads (the Go gates in
[[sub-substrate-gates]]).

**The pool and its key are coupled, and the coupling is the fix for a
year-long ghost.** `system.key` is random per regeneration, so a pool
re-bake without a ramfs re-bake leaves `/bin/system.key` (baked into the initrd)
pointing at the wrong pool → `STM_EBADTAG` at mount. That mismatch is "the
year-long 'AEGIS corruption' ghost." The `pool` target therefore couples the
two, and the `kernel`/`all` chain regenerates both together so they always
agree.

**A bake makes two pools** (`docs/SYSTEM-DISK-DESIGN.md`). `disk_of <path>` says which of them a path
belongs to: `system.img` has what no guest changes (`/goroot`, `/manual`, `/deck`, `/etc/ssl`, `/lib`
without `/lib/aurora` and `/lib/pouch-links`, whose times a boot probe sets), `pool.img` the rest, and a few
directories are on both. Every write of the bake goes through `on_disk`, which asks it, and a path that it does
not know ends the build. `test-builder-paths.py` asks it before a bake for every path that the script names, and
whether the directory of each is on the same disk. Each pool has its own
key and its own stratumd while the bake runs. `fixtures/system-disk.version` is the text of the system
disk's `/thylacine-version`, with a number drawn for the bake; it and `system-disk.key` go into the ramfs, and
joey refuses a disk with another text ([[sub-stratum-boot]]). `on_disk` gives the pool's own `/thylacine-version` one line
more, which it reads out of `usr/joey/joey.c` (`pool_says`), and the bake ends if it is not there. A run with `PRESERVE=1` keeps the pair. With one of
the five files missing it stops and touches none, since a bake would delete a pool that was to be kept. No guest writes to `system.img`, so it has no `.baked-snapshot` twin.

**`ramfs.cpio` is not re-baked by `disk` or `userspace`.** The devramfs
holds the PRE-PIVOT binaries — joey's boot chain and every probe that runs
before the pivot to the disk-backed FS. So after editing a userspace binary,
`userspace` + `disk` boots the STALE pre-pivot binary and the change reaches
only the post-pivot image. The tell is precise and worth memorizing: *a
probe's self-reported count or output does not move though you "rebuilt"*.

**`libc.so` is a second musl build, and a static program does not change**
(B-1d, ARCH 6.5 "Dynamic loading"). `build_libc_shared` configures the patched
musl tree again in its own object directory (`build/pouch/musl-obj-shared`),
compiled AND linked by the LLVM fork's clang: it is the one compiler here whose
driver links for aarch64-thylacine, so musl's link probes pass and
`LDFLAGS_AUTO` carries `--no-undefined`, `--exclude-libs=ALL` and
`--dynamic-list`, without which `libc.so` is unsound. (Homebrew clang fails
every link probe silently, which is why the static build's `LDFLAGS_AUTO` is
empty; `libc.a` and the CRT objects stay the static build's.) Its compiler
runtime is a second builtins archive, `libclang_rt.builtins_pic.a`, built with
compiler-rt's own `-fPIC -fvisibility=hidden -DVISIBILITY_HIDDEN`; the
non-PIC archive is unchanged, and `sysroot_is_stale` rebuilds a sysroot that
lacks either. The installed `libc.so` is verified by shape: `ET_DYN`, no
`PT_INTERP`, no `DT_NEEDED`, no `TEXTREL`, entered at `_dlstart`, no undefined
dynamic symbol, `dlopen` / `dlsym` / `dlerror` / `malloc` / `printf` exported
and the compiler runtime (`__addtf3`, `__aarch64_cas8_acq_rel`) not. Without
the fork's clang it is skipped, and so are the prover and `lib/`. Measured at
B-1d against a snapshot: `crt1.o` and `Scrt1.o` identical, `libc.a` differs in
`mmap.o` alone (0047), the builtins identical, program objects differ only in
`.comment` (the clang revision), and relinking the new objects against the old
`libc.a` reproduces 25 of 26 executables byte for byte. The Rust target
(`usr/ports/rust/aarch64-unknown-thylacine.json`) sets
`static-position-independent-executables` false, because the driver now
refuses `-static-pie` where it used to drop it silently.

**The initrd is a tree, and the bake names what it must hold.** `mkcpio.py`
walks `ramfs-src` in sorted pre-order, emitting each directory (with its own
permission bits) before its contents, so the archive is byte-deterministic and
every parent precedes its children, which devramfs requires
([[dec-2026-09-25-devramfs-directories]], [[sub-kernel-content]]). It packed the
top level only until B-1d, and so dropped the staged `lib/` without a word.
`build_ramfs` stages every program and data file into `ramfs-src/bin/` and the
loader's files into `ramfs-src/lib/` (the Go probes from `go_bins`, which
`build_go_probes` cross-compiles; `go-threads`, the thread-budget probe joey
runs, joined them with thread-model C6); nothing else goes at the top, so no staged
name can meet one of the kernel's synthetic mount points
([[dec-2026-09-25-initrd-bin-directory]]; the flat layout had carried the
native `env` under the `/env` mount point since G15). The bake always passes
`--require bin/joey --require bin/stratumd` (joey spawns stratumd from the
archive to mount the root; the copy of `build/pouch/progs/stratumd` is quiet
when it is absent, as after a sysroot rebuild empties `build/pouch`, so the
require is what makes such a bake fail; 2026-11-16), and when the sysroot has
`libc.so` also `--require
lib/libc.so --require lib/libdlprobe.so --require bin/pouch-hello-dlopen`:
`mkcpio.py` re-reads the archive it wrote, and a missing entry deletes the
archive and fails the build, so no stale `ramfs.cpio` survives for `test.sh` to
boot. `bin/` and `lib/` are chmod 0755 whatever the host's umask, because every
principal's path search crosses them.

**The pool is sized from what the bake will put on it (2026-10-22).** One
helper, `pool_data_stage`, answers for each data chunk (Quake, Duke3D, Tomb
Raider, JavaScriptCore, the viv bundles) whether `populate_stratum_pool` bakes
it, and both the populate blocks and the pool's size ask it, so the size counts
every data stage that is put. The base is 64M plus four times the staged data
(the measured ~3.3x bake amplification, rounded up); GOROOT raises it to at
least 2560M, clade to at least 3072M (5120M with GOROOT), and the library tests
add 1024M. Before this the base was a flat 64M and only GOROOT's 2560M covered
the data, so a bake without the GOROOT stage, through
`THYLACINE_BAKE_GOROOT=0` or an absent Go fork, failed `put /vivarium` with
ENOSPC.

**The snapshot twins are minted at bake time.** `populate_stratum_pool`
finishes by cloning `pool.img` and `system.key` to `.baked-snapshot`
siblings (`cp -c`, APFS clonefile, plain copy elsewhere). Those twins are
what every downstream harness restores from per boot or per attempt — and
why the key twin can be compared to prove a restore is coherent.

**No directory the bake makes on the pool is world-writable (2026-10-18).** A
create through the pool's session is admitted only to system (IDENTITY-DESIGN
9.7 M7), and M7 does not cover remove or rename, so a world-writable directory
there would still let any user delete system's files. `stratum-fs put` carries
a host directory's permission bits and bakes every file 0644 or 0755 by its
exec bit. Four stamps made pool directories world-writable and are gone: each
viv bundle's `rootfs/tmp` 1777 (viv binds the invoker's own `/tmp` there), ICU's
`testdata/out` and the muster build trees 1777 (ls-libs layers a user-owned
directory over them), and Quake's game directories 0777, which populate now
sets 0755, since a stage an earlier bake left 0777 would otherwise carry over.
The git-net push token, the one file whose host mode matters, is restamped 0600
after the put. Runtime creates are another matter: nothing masks a create's
mode yet (OPEN-BUGS, 2026-10-18).

**A third check now runs before any target does, and it is the file's best
structural argument.** A hand-written patch series is validated for
unified-diff hunk line counts at one unconditional chokepoint ahead of the
dispatcher — ~50 ms for 281 hunks. Its comment states the reason plainly:
there are several `patch` loops (the sysroot, the SDL port, the game port,
the compiler and graphics ports), and the lesson from the earlier bake
failure is *verify at one chokepoint instead of copying a check into every
caller.* It exists because the tool ate a function definition out of a port
patch and exited zero — a `patch` that reports success having dropped added
lines past a mis-counted hunk header.

Note what makes this different in kind from the two staleness checks: those
watch mtimes and can only warn. This one reads the artifact's own internal
arithmetic and refuses.

**What the count check cannot see is WHERE a hunk lands** — and a review once
read its clean output as "no fuzz/offset/reject line" (B-0 poll audit round 4
F6, when pouch 0029 had in fact applied two lines off for its whole life). So
the pouch musl series is applied with `patch -F 0`: a hunk whose context does
not match exactly fails the build. That matters on the Linux builders, whose
GNU `patch` fuzzes up to two context lines by default and says so only on
stdout; the control was measured — a perturbed context line applies under
`-F 2` with exit 0 and fails under `-F 0`. `-F 0` does not refuse an offset,
and three patches still landed away from their headers (0016's two
`connect.c` hunks, 0028's and 0029's `ioctl.c` hunks; measured 2026-10-21
with `patch --verbose`). Their headers now name where the context sits, and
the loop reads each patch's `--verbose` hunk lines and refuses an offset or
a fuzz: driven on the series with the old 0016, it stopped there. Two more
rules keep the series right on a GNU host. `-N` refuses a patch whose changes
are already in the tree (with `-t` alone, both BSD and GNU patch apply it in
reverse, exit 0, and the patch's bytes leave the tree with no line saying so).
And GNU patch reads a hunk with less context after its changes than before as
the end of a file, so at `-F 0` it places that hunk only there, where BSD
patch places it anywhere: 0012's second hunk and 0043's first failed under
GNU patch 2.7.6 and applied on macOS. Both now carry trailing context as long
as their leading context, and `tools/check-hunk-context.py` runs before each
patch against the tree it applies to, refusing any hunk with shorter
trailing than leading context away from its file's end. Measured against GNU
patch 2.7.6 built from source, walking the series patch by patch: the check
and GNU agreed on all 62 patches and on 91 mutants (one middle hunk with a
trailing or a leading context line dropped), refusing exactly 0012 and 0043
before the fix and nothing after; the loop, extracted from this file and
driven under both patches, applies the series, refuses the old series at
0012 on either host, and refuses 0062 listed twice. A hunk body line that
starts with a tab is context to GNU patch (a space taken by a mail or an
editor), and the check reads it the same way.

The rules live in one function, `apply_patch_exact`, which every `patch`
site in this file calls: the series, the SDL2, tyrquake, dosbox-x, vkquake
and gnumake copies, and the `cmake_lib` / `meson_lib` tarball ports. Before
it, the port sites ran `patch -t -F 0` alone, with no offset check, no `-N`
and no context check, and four port patches broke a rule: SDL2's 0002 had a
hunk that GNU patch 2.7.6 refused at `-F 0` (so the SDL2 port could not
build on a Linux host), and SDL2's 0003 and vkquake's 0003 and 0005 applied
4 to 7 lines from their headers. 0002 now carries a third trailing context
line and the other three name where their context sits; each port, applied
through the function on a fresh copy of its tree, gives the same tree under
both patches, and the same sources as the old patches gave.

**The spawn-args mirror check runs beside it (2026-09-29).**
`tools/check-spawn-args-mirrors.py` runs right after the hunk check, before the
dispatcher, for the same one-chokepoint reason: each target builds a different
copy of `struct sys_spawn_args` (libt, libthyla-rs, the pouch patch, and the Go
fork when `$GOFORK` has one), so a check inside any one target would miss the
others. It lays the record out from the kernel header, compares every copy
field by field, and proves it can fail before it passes. It is sub-second and
fatal, with no skip switch. Like the hunk check it refuses rather than warns,
because the failure it guards against is silent: a copy left behind when the
kernel record grows passes its own size assertion while the kernel reads past
it (#100). The record's rules are [[sub-kernel-syscall-abi]]'s.

**The flag-word check runs after it (2026-10-05; nine words since
2026-10-06).** `tools/check-flag-words.py` holds a table of flag words -- the
header, the pattern a member's name matches, the width: `proc_flags`, the
spawn permission word, the four one-bit spawn words and the spawn record's
`ext_flags` tail word (`SPAWN_EXT_*`, 2026-10-06), the walk-create mode
word (`SYS_WALK_CREATE_*`, with DMDIR and the DMSRV bits), the 9P attach flags
and the mount flags. It evaluates every member, resolving the header's other
macros, and fails when two members share a bit. A member owns the bits its own
literals contribute; a reference to another member contributes nothing, so a
mask built from members (`TERMINATE_PENDING_MASK`, `SPAWN_PERM_ALL`) overlaps
them freely, while the mode bits `SYS_WALK_CREATE_PERM_VALID` adds by literal
are its own. A member that uses another other than as an operand of `|` (a
shift, an `&`) cannot be classified and fails, and so do a member that does not
evaluate, one outside its word, and a word with no member: an unread flag is not
a checked one. Each flag's own `_Static_assert` names only the flags its author
knew, so two branches each took bit 22 of `proc_flags` and both compiled; the
header is the one source both must pass through. A passing check then proves it
can fail: each word's header is mutated in memory (a new member on an owned bit,
a member shifted from another, an undefined macro, a member outside the word,
every member renamed away), and a mutation the check does not report by the rule
it targets stops the build. It prints one line per word, then
`check-flag-words: 10 words ok; the self-test caught all 50 mutations`
(9 and 45 before the tail word). It is
sub-second and fatal, with no skip switch. It replaced `tools/check-proc-flags.py`,
main's single-word check, whose rule let a literal mask equal to a union of
flags overlap them; the literal rule is stricter.

**A free-space floor refuses before any target writes (2026-10-05).**
`disk_floor_check` refuses a target, and separately the pool generate, when
the build volume has less than `THYLACINE_MIN_FREE_GB` free (default 6; `0`
disables it, and `clean` is never refused, since it frees space). The refusal
names the stage, the free space, the floor and the override on one line, then
lists the largest entries under `build/`. The reason is the failure a full
disk causes elsewhere: a bake took the shared Mac's volume to 121 MB free
mid-populate, and every agent's shell then failed before it ran, because the
harness could not create its output file. A refusal while there is still room
keeps the failure inside this build. `du` counts APFS-cloned blocks in full,
so in a worktree with a cloned `build/` the list overstates what deleting an
entry frees; `df` is the measure.

**The host boundary checkers run on every build (2026-10-19).** Each
`tools/test-<name>.py` compiles the code it names from this tree beside
`tools/host-tests/<name>.c` with mocked owners, and runs it under ASan and UBSan
at -O0 and -O2; the native ones also pin the syscall numbers in every mirror and
the phenotype's collision asserts. A Pouch checker never mocks the seam's errno
decoder: `tools/pouch_seam.py` stages the tree's own `src/internal/syscall_ret.c`
(the two sentinel values its static assert pins come from the same tree, and a
decoder without the flat -1 row is refused). Upstream musl's decoder reads -1
as EPERM, and Pouch's reads it as EIO, so a wrapper that hands the seam -EPERM
passes a mock and answers EIO on the device. All eight were run by nothing until this
date, so a renumbered mirror could drift with every build green.
`host_boundary_check` runs named drivers in parallel, 8 at once because macOS scans
each new executable serially and a longer queue eats a fixture's run timeout, each into a fresh
`build/host-boundaries/<set>/<name>`, and stops the build with the failing
log's tail: the native set before any target except `clean`, and the Pouch
adapters in `build_sysroot`, step 2b, on the musl tree just patched. The drivers
follow two conventions, told apart by each one's own usage: a positional output
and `--cc`, or `--logs` (and `--sanitize` when it has it), required or not.
`host_boundary_sets` derives both sets as the gate below does, from
`tools/host-tests/*.c`, a driver whose usage names a musl tree being Pouch's:
a test with no driver stops the build, and an empty set is refused, where the
two hand lists it replaced (round 1 F4) would have let a new checker join no
build. `tools/test-host-boundaries.sh` runs every checker clean and under each
mutant it declares (50 legs in 35 s when it landed), deriving the set the same way
and the mutants from each driver's `--help`; a checker that declares no mutant
fails it. A long list of mutants is several jobs of the eight that run at once, so that
one checker does not decide by itself how long the gate takes. A `--logs` driver runs its own `--mutants` as one leg, and one with no
mutant flag must run them every time: it prints a PASS line per case, the control
included, so a clean log with fewer than two fails it. A planted `VIV_NATIVE_CEILING` 132 stops the build at the check,
naming the pin. Moving patch 0057's getppid number stops it there too, since
the native handle-query checker pins that line; the Pouch call site's red is a
kill.c body only `test-pouch-kill-probe.py` reads (2026-10-19: step 2b refused,
three probe legs red, nothing configured after it).

That gate names LLVM's `llvm-symbolizer` to the sanitizers. Their default on macOS is
`atos -p`, which needs the system's leave to read a running process. On 2026-12-25 that
question stood unanswered on the Mac's screen: every ThreadSanitizer run with a race to
report waited in `atos`, so the mutants of `magazines` and `loom-threads` ran into their
600 s limit while all clean legs passed. The LLVM tool reads the program's file and asks nobody.

**Both ambush builds spawn the launch target held (2026-09-30; untagged
2026-10-06).** The Go fork's `SysProcAttr.DebugHeld` sets the spawn record's
`debug_flags`, and ambush's `Launch` sets it, so a launched target stays parked
until the debugger's stop ([[sub-kernel-birth-hold]]). This covers both
builds: `build_ambush`'s ramfs copy for `/ambush-probe`, and the `/goroot/bin`
copy that nora's `:debug` runs. While some trees' kernels lacked the hold, the
fork made the held launch a build tag (`thylacine_held`) that this file passed.
Main carries the hold since its aux-3 merge, and so does every tree built from
main since, so ambush 073faaa compiles the held launch untagged. A tree whose
kernel predates the hold gets an ambush whose launches fail loudly, since its
kernel refuses the flag. `ambush_fork_check` guards the fork's age: it asks
`go list` which files the build compiles. It refuses `held_off_thylacine.go`,
the running spawn an older fork compiles untagged under a log line that says
nothing. `held_on_thylacine.go` must declare `launchHeld = true`. A fork with
neither file, as once the constant is deleted, must name `launchHeld` in no
compiled file, and its `Launch` must set `DebugHeld`; a fork from before the
held launch does not, and is refused. The check and the build run
the same toolchain (`$GOFORK/bin/go`) with the same environment, so the file
selection cannot change between them and the artifact needs no check of its
own. Whether `Launch` still acts on the constant is
behaviour, which `/ambush-probe` checks at the entry. The ramfs also carries
`/bin/ambush-nointerp`, an executable whose header names an interpreter that does not exist, for stage D's
abandoned-launch leg (DELVE-PORT-DESIGN section 7 (b)).

**A fourth guard warns about a stage the main chain never refreshes.** The
compiler-toolchain staging step is reachable only as its own explicit
target, never from `all`, so a rebuilt graphics binary does not reach the
staged tree on its own — and the pool then re-mints faithfully around the
*previous* binary with every ledger line green. That trap has been paid for
twice, and the second time the gate failed three times out of three on a
binary twenty-seven minutes older than the fix under test, *looking exactly
like a real defect in the change*. The warning compares mtimes deliberately:
a content check would mean stripping a ~145 MB binary on every pool bake.
See Caveats for what its own comment claims versus what it does.

**Host-side pool population reuses shipped Stratum tools, not new code.**
The "installer" is shell orchestration: `stratum-mkfs` creates the pool,
host `stratumd` is started on a temp socket, `stratum-fs write` writes each
corpus file through the audited 9P client, stratumd is stopped. No
Stratum-side code exists for it, so the bake exercises the same Twrite /
Tlcreate paths the guest does.

**The image names the pool's cipher.** A pool is sealed with one cipher for its
whole life, and `stratum-mkfs` left to itself picks the one that suits the
processor it runs on, which is the build machine's. `MKFS_CIPHER`
(`THYLACINE_MKFS_CIPHER`) is therefore always passed as `--cipher`: `aegis256`
in every preset, `xchacha20-siv` from the `pi` fragment, for a processor without
AES instructions. `auto` is no value of the symbol. `cipher=` in
`build/pool-contents` and the ledger's line say what a pool was made with; under
`THYLACINE_MKFS_PRESERVE=1` the pool keeps its cipher whatever the symbol says.
An image for people (`FIRST_START`) gives its pool `xchacha20-siv` whatever the
symbol says, because the Mac app makes a person's with that one
([[sub-mac-app-machine]]); the system's disk beside it has the symbol's.
The option needs a Stratum that has it: an older `stratum-mkfs` refuses the
argument and the bake stops there.

**The bake stamps `PRINCIPAL_SYSTEM` ownership (A-3, the no-brick pass).** So
the boot chain owns its own tree once dev9p enforces per-file rwx (A-3b), the
pool bake stamps `PRINCIPAL_SYSTEM` (`4294967294`) everywhere: `stratum-mkfs
--root-uid` / `--root-gid` stamps the pool ROOT inode, and host `stratumd
--bake-owner-uid` / `--bake-owner-gid` stamps every file `stratum-fs write`
creates ([[sub-stratum-server]]). Both are required — the mkfs root inode was
uid=0/0755, so without `--root-uid` the `PRINCIPAL_SYSTEM` boot chain hit the
pool root as *other* and joey's create in `/` was denied even with every baked
file SYSTEM-owned. With root + baked files + runtime creates all SYSTEM-owned,
the boot chain owns the whole tree. It is a stamped *value*, not a format change
(`si_uid` / `si_gid` already exist in the inode).

The aux integration adds default-on DOSBox-X build/staging and its system
configuration at `/lib/dosbox-x/dosbox-x.conf`, plus optional Duke3D and Tomb
Raider fixture stages. Emulator opt-out also skips its game data. Missing
external C++ tooling is announced as a skipped build, not emulator coverage.
View, Gallery, Manual, Nocturne and their probes are curated into the native
ramfs binary list. Under either Halcyon lever (`THYLACINE_HALCYON` or
`THYLACINE_HALCYON_SESSION`), and in a build that names a profile
(`THYLACINE_HALCYON_PROFILE`), the pool also carries the inline-media fixtures
from `usr/view/testdata`, each readback-verified: `/test.png` and `/test.jpg`
(the 640x400 witness card) and, since 2026-09-29, `/test-large.png` (the same
card at 2048x1536, which a pane shows only after `view` reduces it to the
pane's limit). `configs/ci.config` selects a serial shell for existing
interactive scenarios; the default profile starts the Halcyon session.
Use an explicit `HALCYON_SESSION=y` override for graphical session gates.

The pool of a developer's image, and not of one for people (`tools/people-image.list`), also carries `/var/lib/power-cut`, three files that
`ls-power-cut` writes to, and the symlink prover's fixture at `/lib/pouch-links` (B-3f', 2026-10-20): the files `target` and `sub/leaf` and
real links of each shape the prover reads -- `live -> target`,
`dead -> nosuch`, `dir -> sub`, `abs -> /lib/pouch-links/target`,
`loop -> loop` and `chain -> live` -- the dangling `long`, whose target is
64 `x`s, exactly the first buffer go-fs's `os.Readlink` reads (Stratum keeps
a target of at most 100 bytes, so no longer one exists to grow it twice), and
`up -> ..`, a directory outside the fixture, which go-fs's `os.Root` must
refuse in every spelling, a trailing slash included.
They are staged from nothing under `$BUILD_DIR/pouch-links` and put with
`stratum-fs put`, which copies a link as a link (lstat, readlink,
`stm_9p_symlink`) and refuses to omit one; the bake then syncs and reads `abs`,
`long` and `up` back with `stratum-fs readlink`, and a failed put, sync or readback
stops it. `pouch-hello-links` is on both curated Pouch lists,
`build_pouch_progs`' build list and the initrd's `bin/` list
([[sub-stratum-boot]] runs it), then `pouch-hello-times` (G12, 0063), whose
own directory it makes at run time, and `pouch-hello-tz` (0060) after it; the time
zone prover writes its own fixture at run time, so the bake stages none.

`HALCYON_PROFILE` (`choice:instrument,legacy`, default `instrument`, since
2026-09-21) is the option that selects WHICH Halcyon UI an image draws; it bakes
`/lib/halcyon/profile`. The theme only colours the profile in force, and a
theme of the other schema is projected rather than refused, so before the
option existed a config that named an Instrument theme still built the legacy
layout. `configs/default.config` pins `instrument`; `configs/ci.config` pins
`legacy` because the pre-Instrument gate scenarios assert its literals, and an
Instrument gate overrides that pin with a caller-set
`THYLACINE_HALCYON_PROFILE=instrument`. `tools/configure.sh` tags each theme
file with the schema its own `[meta]` declares, hides `TEMPLATE.toml`, and
prints a note when the chosen theme and profile differ.

**`CHUNK_WEBKIT` (default OFF, since Boosty B-0, 2026-09-21)** builds ICU and
JavaScriptCore and bakes `/webkit/jsc` ([[sub-webkit]] describes the port; this
paragraph describes the wiring). Three things about it are unlike every other
chunk, each on purpose.

*A new input class: a pinned upstream plus an in-repo series.* `[source.webkit]`
is kind `clone-sparse`: nothing of ours is hosted, so it is not a `fork.`.
`forage.sh` makes a partial (`blob:none`) sparse clone at a TAG, refuses unless
that tag resolves to the manifest's commit, creates a local branch, and `git am`s
`usr/ports/webkit/patches/*`. The series is stacked -- a later patch may edit
lines an earlier one added (0003 corrects a comment 0001 wrote) -- so no patch is
asked about alone: `series_tree` builds the pin plus the first k patches in a
scratch index, and the longest k whose tree is HEAD's is what is applied; the rest
are `am`'d. It is idempotent (the whole series' tree reports every patch as
already applied) and it never resets: a checkout that is the pin plus no prefix of
the series -- including one that carries an extra hunk in a file a patch names --
is reported as drifted and left alone, because it may hold work. An existing sparse checkout is only widened (`add`, so a
cone somebody added by hand stays); a full checkout at the path is reported and
left alone, never converted. `test-forage.sh` C1-C9 drive the outcomes against a
local upstream with no network: C6-C8 a stacked series (fresh, idempotent, from a
prefix), C9 an extra hunk in a named file; against the per-patch forage that
preceded gcpark, C7 and C9 fail.

The sparse list includes `Source/WebKit/UIProcess/Downloads` so patch 0015 can change
`DownloadProxy` on a fresh checkout. A sibling directory under `UIProcess` only brings
in the files at that level.

*The build re-checks the checkout from its own side.* `webkit_checkout_ok`
requires the pin to be an ancestor of HEAD, a clean tree, and HEAD's tree to be
EXACTLY the tree `webkit_series_tree` builds from the pin plus the series in
order (about 0.6 s on the WebKit tree; no network, the blob-less clone holds every
tree and the patched files' blobs). Until gcpark (2026-10-12) it asked each patch
to reverse-apply and the changed files to be the series' files, which passed a
commit adding an extra hunk to a file a patch names (measured on the B-2c tip:
one line in `ExecutableAllocator.cpp` passed) and could not express a stacked
series. `test-forage.sh` D1-D5 lift the two functions from `build.sh` and drive
them; D5 is the extra hunk over a one-patch series, which the old check accepted. So `WEBKIT_PIN` / `ICU_SHA256` in
`build.sh` and the manifest are two copies of one truth, and `test-forage.sh` A10
fails when they drift (sabotaged: one hex digit -> FAIL). A11 does the same for
every `cache.*` pin whose `feeds` names `CHUNK_LIBTESTS`, found from the
manifest rather than listed: its `file` and `sha256` must appear quoted in
`build.sh` (sabotaged: one hex digit of `FC_SHA256`, and the DejaVu tarball's
name -> one FAIL each).

*With the chunk ON, an absent input is an error, not an announced skip.* Every
default-on chunk skips gracefully so a bare checkout still builds. This one
defaults off, so reaching `build_jsc` means it was asked for by name, and
"skipped" would be the silent omission detect-and-instruct exists to end.

The objects live under `build/pouch/{icu,jsc}` deliberately: `build_sysroot` wipes
`build/pouch/`, and a static binary linked against the old `libc.a` is exactly
what must not survive a libc change. The ICU HOST tools (`build/icu-host`) do not
depend on the sysroot and survive it. The staged programs survive it too: what they are
made of is compared by content, below. `libc.a` is not a ninja input, so
`build_jsc` removes `bin/jsc` to force the relink. After the link it asserts the
shape the platform requires -- `ET_EXEC`, no `PT_DYNAMIC`, no `LOAD` segment both
writable and executable, and at least two `LOAD` segments seen, so a parse that
matched nothing cannot read as "no W+X" -- and that each function on a list
holds an `isb` in the symbol-bearing binary (`llvm-objdump
--disassemble-symbols`; at least eight instructions first, so a missing symbol
cannot pass). A fence that lets a thread run code another CPU wrote or patched
has no run-time witness, so the build asks the binary for each: since B-2d
`MachineThreads::unparkCurrentThread` (RED on the B-2c `jsc`, which has none),
since B-2e1 the two places a thread takes a finished Wasm plan
(`Wasm::Module::compileSync`, `JSWebAssemblyInstance::finalizeCreation`; the
B-2d `jsc` holds no `isb` in either) and the FTL's `JITFinalizer::finalize`,
whose fence is upstream's. The list is a quoted heredoc of mangled name,
label and, optionally, the mangled prefix of a call the `isb` must precede:
`finalizeCreation` runs the module's start function itself, so its fence must
come before its first call into `WebAssemblyModuleRecord::initializeExports`.
That test uses address order for program order and fails closed when the call
is laid out first or absent (both controls refuse on the device `jsc`). A
refusal names the label and the patch that owes it. Since B-2e3 it also asks
`Wasm::resetInstructionCacheOnAllThreads` for `SYS_ICACHE_SYNC_SPACE`: at
least three instructions, and the last write to `x8` before an `svc #0` must
be a `mov` of 128 (any other write to `x8`, a store from it included, clears
the match, so the check fails closed). The B-2e1 `jsc`, whose function is
upstream's 90-instruction thread walk, is refused, as are a wrong number, a
write to `x8` between the `mov` and the `svc`, and an `svc` before the `mov`.
Then it strips into `build/webkit/stage`.
Parallelism is sized from RAM as well as cores (`webkit_jobs`): JSC's unified
sources peak over 1 GiB per job, and eight jobs on an 8 GiB host is an OOM, not a
speedup. Verification: the pool's bake-verify expects `/webkit/jsc` under the same
predicate the populate arm uses; `check-v80-floor.py --all` scans the stage; the
device gate is `tools/interactive/ls-jsc.exp` (SKIPs with 77 when nothing is
staged).

**The engine: `tools/build.sh webkit`.** `build_webkit` makes WebCore, WebKit2 and
`boosty` (`PORT=Thylacine`, [[sub-webkit]], [[sub-boosty]]) out of the same checkout as `jsc`. `pagepaint` in the stage is a link to it, and so is
`bin/boosty`: `/webkit/bin` is on the shell's search list ([[sub-utopia-eval]]).
No kernel build calls it: it is hours of work on a small machine, so a kernel build with
`CHUNK_WEBKIT` makes `jsc` and bakes the engine only if it finds it staged.

- *The source.* `jsc` needs a narrow cone, the engine all of `Source`.
  `tools/forage.sh engine` gathers the engine's inputs and then widens the checkout by
  the directories that the key `whole` of `[source.webkit]` names (`widen_whole`).
  A checkout with the narrow cone is refused by name.
- *The libraries.* ICU and the browser's libraries by their own build functions, and
  `build_nogl`: Khronos' EGL and GLES headers (`third_party/khronos-headers`) with two archives
  that `usr/ports/webkit/nogl/mknogl.py` writes from those headers. The EGL answers
  that there is no display. A GLES function prints its own name and aborts. WebKit's
  sources need both to compile, and the port paints on the CPU.
  `tools/test-webkit-nogl.py` holds what the script reads and writes.
- *A configure that crosses.* Each one is told `--build` beside `--host` (`build_machine`).
  With `--host` alone autoconf starts the first program that it links to find out whether
  it crosses. macOS cannot start one of Thylacine's; an ARM Linux can, and it never ends.
- *The program.* `webkit_program_ok NAME OUT` asks a linked program for the shape and the
  fences described above, for `jsc` and `boosty` alike;
  `tools/test-webkit-program.py` runs it over programs made to break each rule.
- *A program from another machine.* The stage carries `boosty.made-of` and `jsc.made-of`,
  one line each (`webkit_made_of PROGRAM`): the pin; a sum over the port's series, the JIT
  thunk's headers and, for the browser, `usr/boosty` with the display's C client; one over the C library, which is musl, the compiler runtime, Pouch's series
  with its order, and the system call headers; one over the compiler's base, its series, the
  cross files and the C compiler's wrappers; one over the pinned sums, the series and the
  vendored sources of every library that is linked in; one over the recipes that make them
  (`recipe_text`, with the settings they name); and the `WEBKIT_CMAKE_ARGS` of the day. `files_sum`
  takes names and bytes in one order on every machine and leaves documents out. The record is
  taken when the build begins, and the build ends in an error if the tree says something else at
  its end (`webkit_stage_record`, which adds the program's own sum: the record of one program says
  nothing about another that was copied over it). `sysroot_switches` is a line of it. The host's own
  compiler, which compiles the C library, is not: it differs between the machines, and stands in the sysroot's record.
- *The build follows the record.* `build_jsc` and `build_webkit` call `need_cxx_sysroot` before the first
  library. `fork_compiler_ok` asks the fork's clang++ which commit it was built from and refuses it
  unless that commit's tree is the base with `usr/ports/llvm/patches`. The C++ runtime is no part of the
  compiler: a patch that touches `RUNTIME_SOURCES` alone leaves it this tree's, and what lies in the fork
  there has to be the series' too, and `POUCH_CC` and `POUCH_CXX` may name no other. `webkit_build_dir` empties a
  directory in which something was built with another compiler, C library or library, because ninja asks for dates and
  commands only, and an installed header has the date that its tarball gave it. What git writes, the engine's own files, it dates anew. Both
  programs are configured with `--fresh`: a CMake cache keeps every option it was told or chose by
  itself, so a new default of the port, or an option of yesterday, would stay.
- *What a bake does with it.* `webkit_staged` compares and names the lines that differ.
  `webkit_stage_fits` refuses any other engine: one with last month's OpenSSL is not this
  tree's, and no kernel build makes it. No engine staged is a ledger line, not an error.
  `build_jsc` takes a `jsc` that fits with neither the compiler, WebKit's source nor ICU on
  the machine, builds any other again, and ends in an error where it cannot, because the
  stage is baked whole. The test pages and SunSpider's driver are no part of the record; a
  bake copies the tree's own. `tools/test-webkit-made-of.py` changes each input alone and
  wants its own line to change in the record of each program that it goes into.

`WEBKIT_CMAKE_ARGS` hands both programs' cmake further arguments (a compiler cache), and
`WEBKIT_KEEP_GOING` lets ninja go on after an error, to count them all. bake-verify adds
`PAGEPAINT` and `PAGETEST`. The device gate is `tools/interactive/ls-webkit.exp`
([[sub-webkit]]).

**`CHUNK_LIBTESTS` (default OFF, since Boosty B-3, 2026-10-14;
`THYLACINE_BAKE_LIBS`)** builds the browser libraries' compiled upstream test
programs against the same static archives the browser links
(`dec-2026-10-14-b3-test-bar`) and bakes them with their data under `/var`.
`build_lib_tests` (also the `lib-tests` subcommand) stages
`build/pouch/lib-tests/stage/var/...`, under `build/pouch/` for the same reason
as ICU and `jsc`: a sysroot rebuild must take every binary linked to the old
`libc.a` with it. ICU's tests need no patch for a target whose tree is not the
build host's: `make QNX_TARGET=1` in `test/intltest` and `test/cintltst` is
upstream's switch, compiling the data root in as `/var/icu_tests` (the source
and build trees merged there: `bin/`, `data/{unidata,sprep,out/build}`,
`test/testdata` plus its built `out/`), and intltest's shared MessageFormat 2
data sits at that root's `../testdata`, so the stage carries `/var/testdata`
too. The populate arm keys on the flag AND the staged `intltest`, the pool grows
by 1 GiB when it bakes, and bake-verify expects three payloads (`ICUTEST`,
`ICUDATA` = the built package `out/testdata.dat`, `MF2DATA`) so
`tools/interactive/ls-libs.exp` can tell "no tests baked" (SKIP 77) from a
partial bake (FAIL); its first bake named a loose `.res` that the package build
never leaves, and bake-verify refused the pool. The masters are SYSTEM's and
read-only, `test/testdata/out` included: cintltst's `TestFileStream` writes
`testdata.tmp` beside `testdata.dat`, as it would in upstream's own writable
build tree, so ls-libs binds a directory the logged-in user owns over
`testdata/out` first (`bind -bc`). Until 2026-10-18 populate re-stamped it 1777,
which let any user make system-owned files there; a create through the pool's
session is now admitted only to system (IDENTITY-DESIGN 9.7 M7). Like `CHUNK_WEBKIT`, a missing input is an error
once the chunk is on.

`build_icu`'s reuse test also compares a stamp of its recipe, the configure line and flags
(`stage/.thylacine-config`). Before B-3c it compared only timestamps, so a stage
built under different flags (B-3c added `-DU_HAVE_MMAP=0` and `--enable-tests`)
counted as up to date because its files were newer than their inputs: the same
stale-artifact class as the four guards above, for a flag rather than a file.

**The codecs (B-3d, 2026-10-15).** `cmake_lib` builds one CMake library under
`build/pouch/<name>`: the tarball checked against its pin (`[cache.libpng]`,
`[cache.libjpeg-turbo]`, `[cache.libwebp]`; `tools/forage.sh codecs`),
unpacked fresh with the port's patches in order (`usr/ports/<name>/patches`),
configured with the pouch C++ toolchain, built whole -- the library and
upstream's test programs -- and installed at `<name>/stage`. It installs with
the stage as the prefix, not under `DESTDIR` with a prefix of `/`:
GNUInstallDirs maps that prefix to `/usr`, and the first build left the
stages' `lib/` empty for libwebp's link to miss. Its reuse stamp carries the
pin, each patch's sha256, the recipes and the configure line, and libc, libc++ and the
toolchain files are checked against it by time. `build_libwebp` builds
libpng and libjpeg-turbo first and links cwebp/dwebp to them, so libwebp's
checks also cross the other two codecs (`tools/build.sh codecs`).
`build_lib_tests` is now two halves, ICU's and the codecs', each staging only
its own part of the stage; before the split, ICU's up-to-date return would have
skipped the codecs and its rebuild deleted the whole stage. The codec half
dumps each library's CTest list, has `tools/libtests-manifest.py` translate it
into `/var/lib_tests/<lib>.manifest` plus the files it needs
([[sub-substrate-libtests]]), stages them (programs stripped) with the native
runner at `/var/lib_tests/bin/muster`, and writes each manifest's test count to
`build/pouch/lib-tests/<lib>.count`, which ls-libs reads as the number the
device must report. The populate arm puts `/var/lib_tests`, and ls-libs layers a
directory of the user's own over each directory the staging listed in
`build/pouch/lib-tests/writable` (every
library's build tree, where its tests write their outputs as in upstream's
own tree; libxml2's source top, where runsuite and runxmlconf write their
logs; and libxml2's own directory, the build tree's parent, because runtest
names each output `--out` plus the input's base name with nothing between
them and CTest passes the build tree with no trailing slash, so the outputs
land beside it as `build<name>.res`): a list the staging derives, so a library added there cannot be
missed by a hand-written list in ls-libs. bake-verify adds `MUSTER`, `PNGTESTS`,
`JPEGTESTS`, `WEBPTESTS`, `XMLTESTS` and `XMLCONF`.

**libxml2 (B-3e, 2026-10-15).** `build_libxml2` configures 2.15.4 as
upstream's static CMake CI job does (`.gitlab-ci.yml` cmake:linux:gcc:static,
`.gitlab-ci/test_cmake.sh`: schematron, zlib and the HTTP ABI stubs on; the
Python bindings off). `cmake_lib` takes a second pinned tarball as a leading
`+<tarball>=<sha256>`, checked like the first, unpacked into the source top
after the patches and carried in the reuse stamp: here the W3C XML
conformance suite (`[cache.xmlts]`), unpacked as `xmlconf/` the way
upstream's CI image installs it, which is what registers `runxmlconf`. The
port's patch 0001 restores the two CMake test scripts the release tarball
omits. The muster half also stages libxml2's `test/`, `result/` and
`xmlconf/` trees whole (merged by tar: the stage list already put some of
their files there), since runtest, runsuite and runxmlconf walk them rather
than naming their files; `tools/build.sh libxml2` builds it alone,
`tools/forage.sh libxml2` gathers both tarballs.

**FreeType and HarfBuzz (B-3f).** Both register their tests with meson
alone. Meson is pinned at 1.12.1 (`[cache.meson]`) and run as `meson.py` from
its tarball, which `meson_tool` unpacks under `build/meson`: the host has no
meson of its own. `meson_lib` is `cmake_lib`'s contract in meson's terms. The
pinned tarball is unpacked fresh with the port's patches
(`usr/ports/<project>/patches`, the project named by the tarball's top
directory, so FreeType's two passes share one series), built static with
upstream's tests and installed at `<name>/stage`. Its reuse stamp covers every
input by content: the tarball, each patch, meson's version, the cross file's
text, the options, and the archives and `.pc` files of each dependency
directory (the sysroot's among them, so a new libc relinks the tests). The
cross file is `cmake/Toolchain-aarch64-pouch-cxx.cmake` in meson's terms. The
toolchain flags sit in the compiler exelist, because meson's header and
function checks drop an `-isystem <dir>` pair from `c_args`, and with
`-nostdlibinc` that left FreeType's checks no `unistd.h` (measured, as
`tools/clade-mesa-cross.sh` had measured for Mesa). It sets
`cmake = 'false'`, since a dependency pkg-config cannot find would otherwise
be looked for among the host's own CMake packages (measured). Only the named
pkg-config directories are searched, under `--wrap-mode=nofallback`, so
nothing comes from the host or from a subproject download.

FreeType builds twice around HarfBuzz, as distributions build it:
`freetype-nohb`, without tests, for HarfBuzz to link, then `freetype` with
HarfBuzz and its tests, which is the one the browser links. Both have PNG
from B-3d's libpng and zlib from the sysroot, with brotli and bzip2 off.
HarfBuzz keeps upstream's `debugoptimized` with `b_ndebug=if-release`, so its
tests' and the fuzzer driver's asserts stay live; ICU and FreeType are on, and
GLib, gobject, cairo, chafa, the docs and introspection off. ICU's `.pc` files
name `-L/lib`, because it installs with prefix `/` under `DESTDIR`, so
HarfBuzz is handed copies naming the stage (`lib/pkgconfig-staged`).
`build_zlib` writes zlib's own `zlib.pc` into the sysroot, which libpng's `.pc`
requires. `cmake_lib`'s stamp includes the sha256 of each archive an option
names, so libwebp's tests relink when libpng's bytes change, and a
byte-identical rebuild does not cascade. issue-1063's font comes from
`[cache.ftfont]`, checked by the
zip's sha256 and by the font's own, whose first 8 bytes are the digest
upstream's script pins. It grants no licence (the sites that list it say
personal use only), so an image baked with `CHUNK_LIBTESTS` stays on the
builder's own machines and is never published.

The muster half lists the two libraries' tests with `meson introspect
--tests` after it builds each tree's `meson-test-prereq`, as `meson test`
does before it runs them (`mtest.py`'s `rebuild_deps`): a target only a test
depends on, such as issue-1441's two generated fonts, is outside `all`, and
the translator refuses a test whose depends are not built or not staged
([[sub-substrate-libtests]]). The muster half also stages HarfBuzz's
`perf/fonts`, `perf/texts` and `test/subset/data/fonts` for the thread tests.
bake-verify adds `FTTESTS`, `FTFONT`, `HBTESTS` and `HBFONTS`.
`tools/build.sh fonts` builds the three passes and fontconfig, and
`tools/forage.sh fonts` gathers meson, the four tarballs and the font.

**fontconfig (B-3g).** `build_fontconfig` builds fontconfig 2.18.3
(`[cache.fontconfig]`) after the final FreeType and libxml2, against the
`.pc` directories of FreeType, HarfBuzz, libpng and libxml2. fontconfig
compiles in its config, cache and template directories from its prefix, so
`meson_lib` takes `--prefix /usr`: meson is configured with the device's
prefix (its sysconfdir is then `/etc`, its localstatedir `/var`), and the
install runs under `DESTDIR=<stage>`, which meson also applies to those
absolute directories, so the stage holds `etc/`, `usr/` and `var/` and
nothing is written outside it. The reuse stamp names the prefix. The options
follow `dec-2026-10-21-fontconfig-layout-dejavu`: the libxml2 backend,
`default-fonts-dirs=/lib/font`, `additional-fonts-dirs=no` (`yes` would
probe this host's X11 directories), and NLS, iconv, the docs, bwrap, the
external test fonts, fontations and `cache-build` off (`cache-build` runs
the cross-built `fc-cache` at install). The port's first patch names two
tests' data (`SRCDIR`, `FONTFILE`) relative to the build root, where the
tests run on the host and on the device alike, instead of the build host's
absolute source path. Its second lets `fcstat.c` read `statfs` the Linux way
on `__thylacine__`: musl's `struct statfs` has `f_flags`, so fontconfig takes
its fstatfs arm, and with no BSD `MNT_LOCAL`, no `f_fstypename` and no
`__linux__` that arm is an `#error`. Pouch's `fstatfs` answers ENOSYS, so
`FcFStatFs` returns -1 and its callers keep their defaults (mmap safe, mtime
not broken). The muster half adds fontconfig to the meson
libraries, stages `test/4x6.pcf` for those two tests, skips the pytest suite
by name when the build host has pytest (meson registers it only then), and
lists `test_d1f48f11` as not run (`dec-2026-10-21-d1f48f11-not-run`; its
fixture needs `symlink()`). `stage_font_runtime` then stages what fontconfig
reads on the device into a stage of its own, `build/pouch/fonts/stage`: `/etc/fonts` with
`conf.d`'s relative links into `conf.avail` kept as links (each checked to
resolve), `/usr/share/fontconfig`, `/usr/share/xml/fontconfig`, the stripped
`fc-*` tools in `/usr/bin`, and `/lib/font`. `/lib/font` is the vendored
DejaVu Sans Condensed and IBM Plex Sans faces plus DejaVu Sans, Serif and
Sans Mono from `[cache.dejavu]`, the release the vendored faces came from:
the tarball is checked by its sha256 and the four vendored faces must be
byte-identical to its copies. Each family's licence text goes beside its
faces. `var/` is never staged: there is no system font cache
(`dec-2026-10-21-no-system-font-cache`). Beside the stage it writes `fonts.count` and
`confd.count` for `ls-libs.exp`, from sets derived apart from the stage: the
faces are the vendored ones (each vendored directory must hold one) plus the
twelve named, and `conf.d` is fontconfig's own `conf_links` list in
`conf.d/meson.build`, read line by line (either quote; a line it cannot parse
and an empty list each refuse the bake by name), plus the link that `default-hinting`,
`default-sub-pixel-rendering`, `bitmap-conf` and a darwin host each add (read
with `meson introspect --buildoptions --machines`). The stage must match each
set name for name, and every `conf.d` entry must be a link. Measured on a fake
tree made from the native oracle: 23 faces and 24 links staged; a stage that
lost the Plex faces, lost a link, gained a face or held a link as a file, and
an empty Plex directory, were each refused with their own message. The populate puts all of it after the
blocks that make `/etc` and `/lib`, makes `/usr`, `/usr/share` and
`/usr/share/xml`, and reads back every `conf.d` link; bake-verify adds
`FCTESTS`, `FCDATA`, `FCCONF`, `FCAVAIL`, `FCDTD`, `FCMATCH`, `FONTSANS`,
`FONTSERIF`, `FONTMONO` and `FONTPLEX`. `pool_data_stage fonts` is the one
place that says when: with the library tests (`CHUNK_LIBTESTS`), and with
`CHUNK_WEBKIT` when the engine's program is staged, which paints text. The pool's
size, the populate and bake-verify all ask it. An image with `jsc` alone has no fonts.

**SQLite (B-3i).** `build_sqlite` builds SQLite 3.55.0 from the source zip
(`[cache.sqlite]`, whose sha256 was taken from a download checked against the
SHA3-256 sqlite.org lists), not the amalgamation: only the zip holds the test
programs and their data. SQLite has neither CMake nor meson, so upstream's
own configure and Makefile build it, with `AR` naming LLVM's (autosetup would
fall back to the host's `ar`, which writes no index for ELF members). One
tree, unpatched, feeds two build directories, because the library and its tests
want opposite locking modes. `lib` is what the browser links, installed into
`build/pouch/sqlite/stage`: `SQLITE_DEFAULT_LOCKING_MODE=1` (EXCLUSIVE,
`dec-2026-10-14-b3-sqlite-9p-locks`) and no extension loading. `build` holds
upstream's test programs with upstream's default, NORMAL: `mptester` is
several processes on one database, which EXCLUSIVE answers with
`SQLITE_BUSY`, and `speedtest1` opens a second connection. Both set
`SQLITE_MAX_MMAP_SIZE=0`, since Pouch has no `MAP_SHARED` and 3.55.0 maps by
default. The two directories must generate the same `sqlite3.c` or the build
stops. The port's own test, `usr/ports/sqlite/tests/sqlite-modes.c`, is linked
against each library (`modes-exclusive`, `modes-normal`), so the mode the
browser gets is asked of the archive it links. The reuse stamp names the pin,
that test, the compiler wrapper, `libc.a`, `libz.a` and every
option. The muster half adds the list ([[sub-substrate-libtests]]) and stages
the source's `mptest/` directory, whose scripts `--source` each other;
bake-verify adds `SQLTESTS`, `SQLDATA` and `SQLSUBS`. `tools/build.sh sqlite`
builds it alone and `tools/forage.sh sqlite` gathers the zip.

**OpenSSL (B-3j).** `build_openssl` builds OpenSSL 3.5.10, the long-term
release line (`[cache.openssl]`, whose sha256 is the one published beside the
release), by upstream's own `Configure` and Makefile, for the target
`linux-aarch64` with `no-shared no-module no-dso no-async no-afalgeng`. Five
patches in `usr/ports/openssl` cover what upstream does only on the systems it
knows, and what this one lacks. `0001` reads the CPU's features from `getauxval`: elsewhere a
constructor runs one instruction of each extension and catches the SIGILL,
which Thylacine delivers to nobody, so on a CPU without one of them every
program that links libcrypto would die before `main`. `0002` calls
`getrandom` by an ordinary reference: upstream's weak reference to
`getentropy` takes nothing out of a static `libc.a`, so OpenSSL would go to
`/dev/urandom` unasked, and a process that holds `CAP_CSPRNG_READ` but has no
`/dev` could not be seeded. `/dev/urandom` stays the second source. `0003`
wakes QUIC's `poll` through a pipe where upstream takes a `socketpair`
([[seam-pouch-sendmsg]]): without it a QUIC connection that several blocking
threads use, or OpenSSL's own assisting thread, cannot be made. `0004` leaves
the fork test out of `drbgtest`, as no program forks here. `0005` has datagram
BIOs use `sendto` and `recvfrom`: upstream takes `sendmmsg` where the headers
have `MSG_WAITFORONE`, as musl's do, and Pouch answers it `ENOSYS`, so no DTLS
or QUIC packet would leave a UDP socket. Nothing on the build host would miss
these, so the recipe looks in the two archives for a reference to `getauxval`,
`getrandom` and `pipe2`, and for none to `sendmmsg` or `sendmsg`. The device's paths are compiled in
(`/etc/ssl`, `/usr/lib`), so the install goes to `build/pouch/openssl/stage/usr`
through `DESTDIR`. The recipe passes no `LDFLAGS=-static`: upstream's Configure
answers that flag by dropping threads and `-fPIC`, and a libcrypto without
threads takes no lock. It refuses an installed `configuration.h` that does not
define `OPENSSL_THREADS`; the fork's driver links statically by default, and
`openssl-onebin.py` asks for it on its own link line.

Each of upstream's test programs links libcrypto whole, which staged one by one
is over a gigabyte. `tools/openssl-onebin.py` makes them one program: a
program's objects are joined into one relocatable object (`ld.lld -r -u main`),
its `main` renamed and every other symbol made local, and a table picks the
test by the last component of `argv[0]`; `test/<name>` is then a link to
`test/openssl-tests`. It reads the objects out of the Makefile's own link
rules and refuses a program that has none. The programs are those the recorded
suite starts ([[sub-substrate-libtests]]); bake-verify adds `SSLTESTS`,
`SSLPROGS` and `SSLDATA`. `tools/build.sh openssl` builds it alone and
`tools/forage.sh openssl` gathers the tarball.

**libpsl and curl (B-3l).** `build_libpsl` compiles the public suffix list in
(`--enable-builtin`) and needs no IDN library (`--disable-runtime`). It
unpacks with tar and configures by a relative path: a copy's new file times
would call autoconf, and its tests hold their data's paths as configure was
given them. `build_curl` stands on it, OpenSSL and zlib. Its protocols are
file, http and https, WebKit's three, and it refuses a configure that found
others or left out a feature the browser asks for (`curl-config` is a script,
so the build reads it). Both stamps hold the whole configure line, and one sum of
the recipe's own text and of every header it compiles against (`recipe_sum`; the
older recipes name what they hold). Two functions
that musl has and Pouch answers ENOSYS
are hidden from configure (`eventfd`, `accept4`); the archive is read
afterwards for them, for `sendmsg`, `socketpair` and `pthread_cancel`, and for
the pipe that wakes curl's poll loop instead. The build makes upstream's three
compiled test programs and `curl-embed` (`usr/ports/curl/tests`), which drives
the library as WebKit does. Bake-verify adds `PSLTESTS`, `PSLDATA`,
`CURLTESTS`, `CURLTOOL` and `CURLEMBED`; `tools/build.sh curl` builds both.

**Position independence.** The browser's archives must go into a program or a
shared library alike (`dec-2026-10-14-b3-port-policy`), and the fork's compiler
generates fixed-address code for this target unless asked. So zlib, ICU and
SQLite are compiled with `-fPIC`, `cmake_lib` sets
`CMAKE_POSITION_INDEPENDENT_CODE`, and meson and OpenSSL ask for it
themselves. Every one of these recipes ends in `require_pic`, which has the
linker put each member of the archive into a shared object
(`tools/check-pic-archives.py`); its own test compiles archives both ways and
runs before the library tests are staged. `libc.a`, the C++ runtime's archives
and the other ports are outside it.

## Data structures

`build/` layout: `kernel/` and `kernel-undefined/` (parallel sanitizer
trees, so the production CMake cache is never clobbered), `sysroot/`,
`go/goroot/`, `clade/stage/`, `fixtures/{pool.img,system.key}` + their
`.baked-snapshot` twins, `fixtures/{system.img,system-disk.key,system-disk.version}`, `ramfs.cpio`, `disk.img`.

## Concurrency

None internally. Two worktrees build concurrently without interference
because every path is repo-root-relative — the shared resource is the host,
not the tree.

## Invariants enforced

None of §28. It *produces* the artifacts several are checked against, and
one build-time property is load-bearing for I-12 (W^X — no registry note
yet; its surface is unswept): the ELF loader rejects W|X, so a segment
layout that would violate W^X fails at exec, not at build.

## Error paths

CMake / cargo / clang failures propagate (`set -euo pipefail`). The
significant *non*-error is the silent skip: several stages return 0 having
built nothing when an optional toolchain is absent — which is why the remote
builders assert on artifacts rather than exit status
([[sub-substrate-builders]]).

## Performance

The sysroot is ~1–2 min; the Go GOROOT and Clade stages dominate a cold
build. The cache checks exist to keep an incremental `all` in the tens of
seconds.

## Prosecution

- A new source directory feeding a cached artifact must be added to the
  corresponding `*_is_stale` watch list, or the artifact silently ages
  (compiler-rt is the worked example).
- A new bake payload must be verified at the chokepoint, not assumed from a
  flag (#101).
- Any new mutable fixture needs a `.baked-snapshot` twin, or the harnesses
  cannot restore it and it will contaminate (#85).
- The pool/key coupling must not be split; a target that re-bakes one alone
  reintroduces `STM_EBADTAG`.

## Seams

[[seam-87-disk-write-proof]] — `disk.img` has no build-maintained twin;
LS-CI mints one with `mkdisk.py` at need.

## Caveats

- ~~The header comment block is the most accurate documentation of the target
  chain and is actively maintained — prefer it to any prose elsewhere.~~
  **THAT ADVICE IS NOW WRONG, AND THIS DOSSIER GAVE IT.** The header is
  still the best account of *what each target it names does* — the caching
  footguns, the pool/key coupling, the summary contract are all there and
  all correct. But as a *list*, it is the least complete of the three: a partial
  list against the dispatcher's complete target set, omitting working
  targets including Clade stages.

  The failure is worth more than the correction. The claim was true when
  written and decayed without anything failing, because a target added to
  the dispatcher works perfectly whether or not the header mentions it —
  there is no build error, no test, and no user complaint, since the people
  adding targets already know they exist. The only reader who pays is the
  one who does not, and they cannot tell an omission from an absence. That
  is why the recommendation was the dangerous part: it routed exactly that
  reader to the list most likely to be short. Task #180.
- `THYLACINE_MKFS_PRESERVE=1` skips populate entirely, so new pool content
  needs a one-time `PRESERVE=0`. A runtime "file absent" for something you
  believe you baked is that, and it has produced at least one gate that
  reported PASS having verified nothing.

- **The `corvus-mint` host tool builds from the repo ROOT, not `usr/` (H-4d).**
  Cargo's config discovery is cwd-based: launched from `usr/`, the workspace's
  vendor replacement applies and its `aegis 0.9.8` cannot satisfy the tool's own
  `0.9.12` lock -- a bake started there fails on the mint. The fix is the cwd,
  not a version bump: run it from the root, where the vendor replacement does not
  reach. (The `/lib/halcyon/layouts/default` populate step H-4d also adds is one
  more baked file in the `/lib/beacon/verbs` shape -- mkdir + write + sync +
  readback-cmp -- below this file's target/ledger granularity, so no target-set
  change.)

- **`/manual` is baked unconditionally, and its EXISTENCE is verified even when
  empty (2026-09-16, docs/MANUAL-DESIGN.md 6).** The pool step after the TH-5
  themes block writes every `docs/manual/NN-<name>.md` to `/manual` with the
  themes block's write + sync + readback-cmp shape, globbed so a new section ships
  by existing. It then `stat`s `/manual`, because `manual` reads an ABSENT
  directory as "no sections installed", so a silently failed mkdir could be
  indistinguishable from a deliberately empty catalogue. Six checked sections
  now ship: Manual, Remote files with Haul, View, Gallery, Nocturne and DOSBox-X. The `manual` binary rides
  `usr_rs_bins` like `view`, as does `heap-probe` (B-1c, the native heap's EL0
  witness). Same granularity note as above: no target-set change.

- **The stale-stage warning claims a property it achieves by maintenance,
  not by construction — and its own comment is the argument against
  itself.** The comment says it is *"checked for EVERY staged GL binary, not
  just the one that caught it: the trap is a property of the staging step,
  so a name-by-name check would go quiet again the moment a binary is added
  — which tyr-glquake then was."* The loop two lines below is a name-by-name
  check of four.

  It is **complete today** — the staged set and the watched set were diffed
  and match exactly, with nothing staged-but-unwatched — so the sharper
  finding ("a fifth will go quiet") would have been wrong, and checking is
  what stopped it being filed. What is true is weaker and still real: the
  set is maintained by hand in two places, and adding a binary takes two
  edits with nothing failing if only one is made. The failure mode is a
  warning that does not print, which is the quietest outcome in the file.

  One line from safe-by-default, because the staging step already computes
  the authoritative set. Task #181.

## Provenance

[[chg-2026-08-01-substrate-sweep]].

[[chg-2026-08-15-build-targets]] is the re-sweep: the target set nearly
doubled, the patch-hunk chokepoint and the stale-stage warning arrived, and
this dossier's own "prefer the header block" advice was falsified.

[[chg-2026-09-05-h4d2-family-fold]] folds H-4d-2/3: the `corvus-mint`-from-root
trip-hazard, and a note that the `/lib/halcyon/layouts/default` populate step is
below the target/ledger granularity (no target-set change).

[[chg-2026-09-06-9p-identity-absorb]] folds the A-3 bake-value pass absorbed from
docs/reference/100: the `PRINCIPAL_SYSTEM` no-brick stamping (`stratum-mkfs
--root-uid` + `stratumd --bake-owner-uid`).

## Cleared Aux integration (2026-09-24)
The native workspace and ramfs lists retain Lantern, the existing capacity and
bus probes, and the optional Track-R r1hello fixture together. Corvus authority
is a workspace library, not a staged executable. Merged CI build and production
shape compile; no absent optional fixture is counted as coverage.

## The argument width check (2026-10-13)

`build_ramfs` runs `tools/check-arg-width.py` on `kernel/syscall.c` right after
the invariant registry check: fatal, no skip switch, self-testing (it refuses to
run if its own planted cases do not read as expected). It fails a build that
casts a raw syscall argument to a narrower type with no full-width check first
(ERRORS.md principle 6; [[sub-kernel-syscall-dispatch]]).

## The drain reader check (2026-11-16)

`build_ramfs` runs `tools/check-drain-reader.py` on the built joey right after
the expect form check: fatal, no skip switch, its self-test first. joey's
stratumd drain reader must never write to the console, or an IM-1 episode parks
it and stratumd blocks on its full pipe; joey's boot selftest runs while joey
still owns the console and cannot see that ([[sub-stratum-boot]]). The check
disassembles joey with `$LLVM_PREFIX/bin/llvm-objdump`, follows every direct
call and branch from `sd_reader_main` by target address (functions keyed by
start address, never by name), and the fall-through out of any function whose
last instruction can fall through (a conditional branch, a call or system call
that returns, any other instruction), and fails unless each system call it reaches is
on an allowlist by name, the numbers read from the kernel's enum. It fails
closed on an indirect call, branch or return, a branch to an address that
starts no function, a branch form past the ARMv8.0 floor, a call number that is
not a constant (a move from the zero register is 0) in the straight run before
its `svc`, or a reader in which it
does not find both a poll and a read.

## The audit-trigger row check (2026-10-28)

`build_ramfs` runs `tools/check-audit-rows.py` after the argument width check:
fatal, no skip switch, its self-test first. A session finds its row in
`docs/AUDIT-TRIGGERS.md` by the first cell, so the check fails a build when a
first cell occurs twice, or when an unpushed merge (reachable from HEAD, not
from any origin ref) lost a row its parents carried or dropped one parent's
change to a row whole, and the tree being built still shows it. It compares
each row against every merge base; a row whose first cell differs from the
base's has no anchor, so only the loss and copy halves judge it. A resolution
that meant it names the row in an `Audit-row-dropped:` or
`Audit-row-one-side:` trailer, on the merge or any later unpushed commit. A
row the resolution retitled reads as lost; the report names the merge's new
row that opens the same way.
`--merge REV` reads one merge of history unfiltered: at the corona main merge
c59c2a6fb it reports the lost VMO / BURROW row and the four rows it copied.

## The document table check (2026-12-21)

The kernel build's textual checks run `tools/check-doc-tables.sh` after the invariant
registry check: fatal, no skip switch, a fifth of a second. It reads ARCHITECTURE,
AUDIT-TRIGGERS, ERRORS, SPEC-TO-CODE and CLAUDE.md for the two faults that hide text when
a table is rendered and look right in an editor: a pipe in a row's text (backticks do not
escape it, a backslash does), which shifts the cells and drops the last, and a blank line
inside a table, which leaves the rows below it without a header. It had no caller until
then, and AUDIT-TRIGGERS had 77 such places. `--all` reads every tracked page and also
reports what is no fault: a group heading in a wide table, a line of prose that starts
with a pipe.

They also have the system's own `/bin/bash` read every script in `tools/` and `macrunner/`
(`bash -n`). On macOS that is bash 3.2, which cannot read a here-document with quotes in it
inside a `$( )`: it stops there with a syntax error in some later line. The check says that a
script can be read by it, and not that 3.2 can run all of it.

## A switch that nothing reads (2026-12-25)

`CHUNK_QUAKE` and `CHUNK_ALPINE` were exported under names that no script read: Quake was
built and put on every pool, and the Alpine containers followed the tarball in `build/cache`,
whatever the configuration said. An image made for people had both, with both switched off.
They are `THYLACINE_BAKE_QUAKE` and `THYLACINE_BAKE_ALPINE` now, on by default as the images
were, and with `n` the engine, the data and the containers stay out, also in a tree that has
them from an earlier build. `tools/test-build-config.sh` (T-reads) asks of every symbol that
becomes a variable that a script of `tools/` reads it.

## The skip verdict check (2026-11-19)

`build_ramfs` runs `tools/test-skip-verdict.py` after the audit-trigger row
check: fatal, about 7 s, its output in `build/skip-verdict.log` and the last
20 lines of it on a failure. It checks the kernel suite's skip verdict (vote
17) on the host: a copy of `tools/run-vm.sh` runs to its exec under a
stand-in QEMU in a temp tree, once per launcher configuration, and the
bootargs each configuration declares must be exactly the skips `tools/test.sh`'s
skip block lets pass as not coverage; then the block's own refusals, each with
its acceptance one variable away. A boot from the tree is never touched. Until
then nothing ran it, and it went stale for nine days: f48fc214c made run-vm.sh
declare an MSI controller for GICv3 under hvf, and the check still wanted none
(fixed in 35af3e4ce). The operator put it in the build (vote M39, 2026-11-19).

Beside it runs `tools/test-regen-halls-symtab.py`, under a stand-in compiler driver and symbol lister: the second
link, which puts the symbol table into the kernel ([[sub-kernel-halls]]), has to end the build when it fails. Until
2026-12-25 it did not, and a UBSan build that was over the linker's floor ended green with no ELF.

## The kernel test registry check (2026-10-28)

`build_kernel` runs `tools/check-test-registry.py` after the cross-file
declaration check, in every configuration (it reads the sources, not the
build): fatal, self-test first. A kernel test runs only if
`kernel/test/test.c`'s `g_tests` names it, so the check fails a build when a
non-static `void test_*(void)` under `kernel/test/` or a `test_registry.h`
declaration is not an entry, when an entry's function or name appears twice,
or when an entry has no definition its pattern parses (so a definition it
cannot read fails instead of escaping). `test_devcap_clearance_audio_graph`
ran zero times for 51 days that way; the check fails the tree just before its
registration (a3144a8c5^) on exactly that test.

An entry counts only where it runs: within the braces of `g_tests`, outside comments,
before the `{ NULL` that ends the loop. A second one of those, anything behind it and any
line of the preprocessor among the entries fail the build. The look at what all tests have
left, `account.the_ledger_is_the_pool_at_the_end`, has to be the last entry. Until
2026-12-29 the check read the file's bare text, and passed with that entry in a comment,
under `#if 0` or behind the end (S29-790).

`pheno-offline` is a copy of the pheno bundle without the grant of `/net`, for a machine without a network.
The pheno bundle supplies `pheno-notelf` and `pheno-empty`, 0755, for viv-pheno-probe's L369 and L370.
`pheno-badinterp` is a one-`PT_INTERP` header naming `/pheno-notelf`, for L373. `pheno-wx` is one W+X `PT_LOAD`, for L374. The ramfs carries `/bin/exec-notelf` and `/bin/exec-empty` for `execve.interpreter_says_why` and `/bin/exec-wx` for `execve.policy_refusal_says_eacces`: the kernel tests run before the bundle is mounted, so a bundle file cannot serve them.

## The test_dying slot check (2026-12-09)

`build_kernel` runs `tools/check-test-dying-slots.py` right after the test registry check, in every
configuration: textual, fatal, self-test first. A `struct test_dying` slot stays on the kernel suite
runner's list for the whole boot and is read after every test ([[sub-substrate-kernel-suite]]), so it
must have static storage, and the harness cannot tell a stack slot at run time: `test_dying_start` runs
on the boot thread, whose stack has no Thread bounds. The check fails a build when an object of that
type under `kernel/test/` is not a file-scope `static` declaration, when a `test_dying_start` call does
not pass `&<slot>` or `&<slot>[<index>]` for a static slot of the same file (an element of a static
array is static), or when a mention of the type or the call has a shape it cannot parse; and it fails when it finds no call at all, so a renamed call cannot make it pass
vacuously.

Since 2026-12-10 the same script checks the kernel test threads, which the runner lists because none can
be killed ([[sub-substrate-kernel-suite]]). It fails a build when a call under `kernel/test/` makes a
`kproc` thread anywhere but in the bodies of `test.c`'s `test_kthread_create`,
`test_kthread_create_with_arg` and `test_kthread_create_for`: any `thread_create_kthread_for` call, and
any `thread_create` or `thread_create_with_arg` whose first argument mentions `kproc()` or names a variable
the same file assigns or initialises from an expression that mentions it (an array initialiser included).
It fails too when it finds no listing call, so it cannot pass vacuously. A Proc pointer that reaches a
create through a parameter or a return value is past it; the one such site (`test_switch_cost.c`'s
`sc_pair`) takes NULL for a kernel thread now and calls the wrapper itself.

## The Rust forks are held to the tree's patches (2026-12-24)

`build_rust_progs` builds `/r1hello` from two forks outside the tree: the installed
rust-src of the pinned nightly, and `LIBC_THYLACINE` (`~/projects/libc-thylacine` unless
set). `rust_fork_holds` asks with `patch -R --dry-run` whether each holds its whole patch
from `usr/ports/rust/patches/`, and std's own `Cargo.toml` must name that libc. A fork that
is absent skips the program, as before; one that holds a part stops the build and names the
files. Before, one word in one file was the whole question, and an image was baked whose
`std::process::Command` answered ENOSYS. `r1hello.forks`, beside the staged program, is a
hash of what the two forks held, so another pair (`RUSTUP_HOME`, `LIBC_THYLACINE`) builds
it anew whatever the files' dates say.

## The fid-table witness's driver (FT-2, 2026-11-30)

`pouch_bins` and the Pouch install loop carry `pouch-hello-fdfull`, the driver of
`tools/interactive/ls-fid-table.exp` (ARCH 21.12). `<file> census` opens one file until an
open is refused and reports the errno, then closes 8 and opens once more;
`<file> hold <n> <ranks>` opens n close-on-exec, runs `hold <n> <ranks - 1>` as its child, or
the census at rank 1, and waits for it; `<file> share <n>` opens n through the cache and asks
for one lock, which wants a second fid for each of them, so that one process meets its share,
then opens the file for writing until it is refused.
