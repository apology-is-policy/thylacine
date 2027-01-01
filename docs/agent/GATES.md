# Build + test commands (the full gate catalogue)

> Moved verbatim from `CLAUDE.md` on 2026-09-23 (the CLAUDE.md trim). CLAUDE.md keeps the image trap and the core commands.
> Section headings keep their original levels.

## Build + test commands

Per `TOOLING.md`. Top-level wrappers.

**A BARE `tools/build.sh` IS NOT THE GATE IMAGE (since 2026-09-09).** With no
flags it applies `configs/default.config`, and that profile now sets
`HALCYON_SESSION=y` -- **Halcyon is the default UI**, so after login the image
runs the tiled environment instead of `ut` on `/dev/cons`. **47 interactive
scenarios log in and 35 of those then drive a shell** (measured, not
estimated); those 35 want `ut` and will not find it. So:

- **Product / demo image, or anything a person will use** -> bare
  `tools/build.sh` (or `--config <your profile>`). This is the Halcyon image.
- **The gate fleet -- `tools/test-interactive.sh`, and anything asserting on a
  post-login shell** -> `tools/build.sh --config ci`, which pins
  `HALCYON_SESSION=n` EXPLICITLY for exactly this reason. A caller-set
  `THYLACINE_HALCYON_SESSION=0` also wins, since `bc__export_env` does not
  clobber a pre-set env var.

The two Halcyon levers are separate and only the session one is defaulted:
`HALCYON_CONSOLE` (halcyond as the PRE-login console renderer) stays off,
because it is not a pure renderer swap -- it also bakes a `#wedge` test rule
into `/lib/beacon/verbs`, the #880 strip-for-production class. Full schema +
the theme picker: `docs/BUILD-CONFIG-DESIGN.md` section 4.2.

```bash
# Build the kernel ELF -- the DEFAULT (Halcyon) image
tools/build.sh kernel

# Build the GATE image (no Halcyon session; what test-interactive expects)
tools/build.sh kernel --config ci

# Build the musl + sysroot
tools/build.sh sysroot

# Build all Rust userspace components
tools/build.sh userspace

# Assemble the disk image
tools/build.sh disk

# Build everything
tools/build.sh all

# Run tests against a fresh QEMU VM
tools/test.sh
# On a Mac that is short of memory, macOS can hold a vCPU at a store for seconds: the suite then
# prints CPU0-STOOD(<n> ms), or a test runs out of time (docs/MAC-RUNNER.md, "A vCPU that macOS
# holds"). Homebrew's QEMU does nothing about it. Ours ends it in some tenths of a second, and
# tells of each with `-trace hvf_vcpu_held`. It has HVF only, and shares no folder. The one that
# macrunner/helper/build.sh makes will do; a copy to keep is on the shared Mac:
THYLACINE_QEMU=~/projects/aux-gate/qemu-thylacine/qemu-system-aarch64 THYLACINE_NO_SHARE=1 tools/test.sh

# SMP soundness gate (single boots lie -- multi-boot or it didn't happen).
# Builds default + UBSan kernels, multi-boots smp4/smp8 x default/UBSan N>=10,
# classifies CORRUPTION vs EXTERNAL-KILL vs benign host-TIMING vs OTHER. Fails
# iff any boot corrupts, is externally killed, or is unclassified.
# EXTERNAL-KILL has TWO detectors (#222): QEMU's own 'terminating on signal'
# report (#88) sees only CATCHABLE signals -- SIGKILL is uncatchable, so the
# arm that most needed the bucket could not reach it, and the #200 sightings
# landed in OTHER. The second reads the shell's job notification from the
# HARNESS log, gated on test.sh's qemu_alive_at_teardown=0 so the harness's own
# teardown kill cannot trip it. Captures are ARCHIVED, never deleted (#223) --
# re-running a label to investigate it must not destroy the evidence.
tools/ci-smp-gate.sh                    # full matrix, N=10 (or: make smp-gate)
SMP_GATE_CONFIGS="default-smp4 ubsan-smp4" tools/ci-smp-gate.sh   # amplifier subset

# The gate's classifier, tested without booting (fast; sources the real ladder).
tools/test-smp-classify.sh

# Hardening witnesses (#245). Both of these were invoked by NOTHING until
# 2026-08-18 -- and both were already named in this file, inside the boot-banner
# paragraph below, purely as CONSUMERS of the ABI strings (things that would
# break if you reworded one), never as gates to run. That is the entire
# difference between a mention and a command, and it is why they rotted while
# `test-a72` and `check-v80-floor` -- one screen down, in this block -- did not.
# test-fault builds one kernel per provoker and PASSes iff each EXTINCTIONs with
# its expected message: the ONLY proof that the canary / W^X / BTI / the two
# stack guards / the idle guard / the recursion arm / the no-entropy refusal
# (vote 18; a launch with no RNDR and no virtio-rng) actually FIRE, as opposed to
# merely being compiled in. Its absence from every gate is how #244 --
# recursive_kernel_fault emitting nothing at all -- hid for about a month.
tools/test-fault.sh                 # every variant     (or: make test-fault)
tools/test-fault.sh canary_smash    # one variant       (-v for log dumps)

# The entry, the console and the CPUs on boards that QEMU's `virt` is not: 41 short boots, each with
# a changed device tree and its own x0 and pc, set through the debugger's port. It is what
# shows that a kernel without a console it may use stays off every other UART, that the
# image and the tree can lie elsewhere, and that a refused board or CPU says why. What was printed
# is read from the guest's memory. Run it after a change to start.S, early.c, firstmap.c,
# console_tree.c, uart.c, ramtree.c or smp.c's start of the CPUs. A kernel without the
# suite and with no file system beside it takes a few seconds for each. Not a
# tools/test-*.py: the host checkers' gate would start its guests.
tools/board-boots.py --logs <new dir>                 # all, one guest at a time
tools/board-boots.py --logs <new dir> --only no_console --seconds 900   # with the suite in the kernel
THYLACINE_EL2=1 THYLACINE_CPU=cortex-a72 THYLACINE_GIC=2 tools/board-boots.py --logs <new dir>
tools/board-boots.py --logs <new dir> --only pi4 pi4_as_the_uconsole    # QEMU 11.2 or later, and dtc;
#                                                       with 9 to 11.1 add --no-generator

# The whole system on the emulated Pi 4, over a card that is written to, with an owner of the slot that is made up: slow answers under an
# open trusted panel, three ways to lose the slot, two of them again under the open panel, a Warden that is killed, and what the disk has
# afterwards. It measures how soon the card is quiet. One start a call, a chain of them over one card with one kernel, one archive, one
# judge and one tools/board-boots.py; a start that failed stays in it, and the verdicts behind it say FAILED. Its head says what goes
# into the archive. About four minutes a start on the Pi, twenty for `first`. Run it before an image that may write to a real card. Its
# own test needs no guest: tools/test-board-owner-boots.py.
tools/board-owner-boots.py TREE RAMFS <new dir> CARD CHAIN.json first       # then late high panel silent stuck panel-stuck killed last
# Behind each start, on the host that has build/host-stratum: is every folder and every file whole outside the encrypted homes? Of
# these it says nothing. With the word `control` it spoils eight blocks of its copy first, and has to say POOL BAD. Its own test needs no
# card: tools/test-board-pool-check.py.
tools/board-pool-check.py CARD RAMFS <new dir> [control]

# verify-kaslr multi-boots and PASSes iff the slide varies across N: ROADMAP
# section 4.2's exit criterion for I-16, and that invariant's ONLY runtime
# witness. `make test` accepts any SINGLE boot, so it is structurally blind to a
# slide that never moves -- the same shape as test.sh being blind to LSE above.
tools/verify-kaslr.sh               # 10 boots          (or: make verify-kaslr)
tools/verify-kaslr.sh -n 25 -v      # more boots, print each offset

# Every host checker at once (tools/test-*.py, each with --mutants and --sanitize
# where it takes them). They read the tree's own sources -- a kernel function
# found by name, a header by a text anchor -- so a change ANYWHERE that renames,
# moves or wraps that text breaks them; run this after any such change, not only
# after one to the checker's own surface. An unbuilt series broke two of them on
# 2026-10-27 with no failure anywhere. Host only; minutes. Logs default to
# build/host-checkers/<stamp>/. Name checkers to run a subset.
tools/test-host-checkers.sh
tools/test-host-checkers.sh test-magazines test-sqpoll-ticket

# The per-CPU magazines' host witness (vote 16, vault gate-magazines-tsan): the
# actual mm/magazines.c bodies under ThreadSanitizer, three CPUs churning while
# a fourth drains. --mutants adds three one-sided lock drops and the pre-lock
# source pinned at b057de8eb; each must draw a race report, and the clean leg
# none. Homebrew LLVM; guest twin: the suite's phys.drain_meets_live_owners.
python3 -I tools/test-magazines.py --mutants --logs <dir>

# Host boundary checkers. Each tools/test-<name>.py compiles the code it names
# from this tree beside tools/host-tests/<name>.c with mocked owners, under ASan
# and UBSan at -O0 and -O2; the native three also pin the syscall numbers in
# every mirror and the phenotype's collision asserts. All eight were run by
# nothing until 2026-10-19. build.sh now runs every clean leg on every build
# (host_boundary_check: the native three before any target, the five Pouch ones
# in build_sysroot on the freshly patched musl tree; host_boundary_sets derives
# both sets as this gate does), and this gate adds each
# checker's mutant legs, which prove it still refuses its defect. The checkers
# and their mutants are derived (tools/host-tests/*.c, each driver's --help),
# and a checker that declares no mutant fails. A driver taking --logs is told
# apart by its usage: --sanitize when it has it, its --mutants as one leg, or,
# with no such flag, the mutants it runs every time, read from its log. Needs build/pouch/musl-src
# (tools/build.sh sysroot). Red-checked 2026-10-19: a planted
# VIV_NATIVE_CEILING 132 fails the build at the check, and a sabotaged kill.c
# in a musl copy fails exactly the three kill-probe legs that read it.
tools/test-host-boundaries.sh       # every checker beside tools/host-tests/*.c, 8 jobs at once; a few minutes; wants dtc

# Loom's ring code under real threads (loom.c and poll.c, cut out), and one driver
# against the order rules. Clean on every build; run the long form after any change
# to the drain, the wait, the fan-in, the chain or the SQPOLL loop: a stall there
# is a lost wake, and seconds of it say more than a boot does.
python3 -I tools/test-loom-threads.py --logs <dir> --seconds 60 --mutants     # --only NAME for one fault
python3 -I tools/test-loom-ops.py --logs <dir> --rings 5000 --mutants

# Warp-6 V-0 (the Venus gate). `warp-host.sh venus` boots the remote GL host
# TWICE -- once with `venus=on,blob=on,hostmem=4G` and once WITHOUT -- and
# passes only if capset id=4 (VENUS) is present in the first and ABSENT in the
# second. The control leg is not a bonus: a one-directional check is satisfied
# by a host that advertises the capset unconditionally. venus needs blob AND
# hostmem together, and QEMU refuses the device otherwise rather than degrading.
# thyla-pi (KVM/V3D, ~220 s per boot) is the one GL host; the Parallels VM
# thyla-gl passed it too, with byte-identical feature words, until it was
# removed (2026-12-21). test-venus-verdict drives the SAME verdict verb against crafted logs,
# so the discrimination is testable without paying two boots at all (#245: a
# checker reachable only by hand rots). Run it for every change to Lictor's
# device commands (usr/lictor/src/backend/gpu.rs, src/fence.rs): no scenario on
# the Mac has a Venus device, and with it unrun from 2026-09-21 to 2026-12-22
# nobody saw that Lictor did not start on one. Run it for a change to the host
# objects too (src/proxy/hostmem.rs, tapestryd's ring and mem paths). Its client
# legs need thylacine-venus-prove and thylacine-vk-sdl-prove in the image:
# tools/build.sh takes them from build/clade/gl/ and says so when they are absent.
tools/warp-host.sh venus            # 2 boots, on thyla-pi under KVM
tools/test-venus-verdict.sh         # its verdict, no boot  (or: make test-venus-verdict)

# haul's npxf known-answer vectors (#245 again). Re-derives all 23 from npxf's
# OWN source and diffs the committed fixture, so kat/vectors.txt is a CHECKED
# recording rather than a file whose only claim to being npxf's output is that
# someone once said so. It also refuses to emit unless BOTH direction labels
# hold -- one leg per handshake, each pinning the other side's ephemeral. One
# leg is not enough and the reason is instructive: a symmetric check cannot see
# a swap applied to both halves, and pinning only the responder stops exercising
# server_handshake entirely. All four sabotage cases are measured in
# HAUL-DESIGN.md 4. SKIPs cleanly (exit 0 + a SKIP line) where npxf is absent --
# it lives outside version control, so on any other machine this is a skip, not
# a failure. A present npxf needs OpenSSL 3's libcrypto, found by pkg-config
# (or set OPENSSL_CFLAGS and OPENSSL_LIBS): npxf's primitives are OpenSSL's, and
# without it the check FAILS rather than skipping.
make test-haul-kat                  # or: usr/haul/kat/regen.sh [--write]

# ARMv8.0 floor guard (#91). The SOURCE + BINARY checks run automatically at the
# tail of every ramfs bake; these are the extras. `check-floor` adds the big pool
# payloads (/clade, /goroot, ~6 min); `test-a72` is PORTABILITY.md section 3's
# verification bar -- the ONLY gate that can see an LSE regression, since the
# default test.sh runs HVF -cpu host (M2, LSE present) and is structurally blind.
tools/check-v80-floor.py            # fast: source + the ramfs binaries (~7 s)
tools/check-v80-floor.py --all      # + /clade + /goroot   (or: make check-floor)
make test-a72                       # boot on -cpu cortex-a72 (ARMv8.0-only)

# Cross-file declarations (votes 19 + 20, 2026-10-27; .claude/rules/kernel-code.md).
# Runs in every `build.sh kernel`, after the link, on that configuration's TUs:
# FATAL, no skip switch, self-test first. One name, one type across every TU of
# the kernel ELF (kernel/, arch/, mm/, lib/, generated); no .c declares a name it
# does not define, at file or block scope; a struct/union tag is defined in one
# file; every name a TU sees is defined in the configuration (C or a C file's
# own file-scope asm, .S globals, or the linker script -- a test hook's
# prototype left outside #ifdef KERNEL_TESTS fails this on a production build,
# not the link). The compiler cannot see any
# of the four: it compares a declaration with its definition only inside one
# TU. Run it by hand on another build directory:
tools/check-decls.py --build-dir build/kernel    # 0 ok; non-zero on a violation or a tree it cannot read
tools/check-decls.py --self-test                 # each rule turns red on a seeded case

# Deferring-lock helpers (aux, the corona join, 2026-10-29). Three locks defer or
# owe hook walks (specs/poll_defer.tla, poll_owed.tla) and work only if every
# acquire and release goes through the helper: a raw release after the helper's
# acquire compiles, passes, and loses the walks the thread defers after it. The
# join merged eighteen such sites with no conflict. FATAL in build.sh, textual
# (comments and literals blanked, calls matched across lines, headers read;
# client names derived from their declarations), self-test first: a planted raw
# site per file, split over lines, through an alias, a _raw variant, a store to
# .value, a re-init, just past a helper's closing brace, a client lock through a
# header member, parenthesised, cast, or in a header inline, each red; comment,
# string, .value-read and own-lock controls green; each helper renamed, red; and
# load() must return the client header:
tools/check-lock-helpers.py                      # 0 ok; names each raw site
tools/check-lock-helpers.py --self-test

# The kernel stack (main, 2026-12-25; ARCH 8.12). Adds up the deepest call chain of
# every way onto a kernel stack from the linked ELF -- a system call, a kernel thread,
# an interrupt on top, a page fault inside a user copy -- and fails when less than 3 KiB
# of the 16 would stay free. Every indirect call is followed to every function its slot,
# variable or parameter is set to in the source; an origin it cannot follow fails, and
# so does a table row that keeps nothing out. FATAL in build.sh (a sanitizer build runs
# the self-test alone). --show prints the chains, and those below any function named:
tools/check-kernel-stack.py --elf build/kernel/thylacine.elf
tools/check-kernel-stack.py --elf build/kernel/thylacine.elf --show sys_write_handler
tools/check-kernel-stack.py --self-test          # 62 cases, the sums worked out by hand

# Device-access form (aux, the Mac runner arc, 2026-11-10). A hypervisor emulates
# a trapped device access from the abort's instruction syndrome, and ARM supplies
# one only for a load or store of a single general register with no writeback.
# A plain `*(volatile u32 *)p = v` leaves the form to the compiler: it chose a
# post-indexed store for GICD_ICFGR, and GICv3 did not boot under HVF until
# 2026-11-10 (QEMU asserts on ISV=0). arch/arm64/mmio.h pins the form. FATAL in
# build.sh, textual, the in-kernel tests included, self-test first (22 cases,
# each naming the rule that must fire): the old idiom in nine spellings (cast
# then index, split over lines, type first, size_t, __volatile__, const after
# the star), in a header inline, in a test, one more site in an allowed file,
# an allowance gone stale, a mapper without mmio.h, a writeback template in
# mmio.h, each red; the idiom in a line comment, a block comment and a string,
# a cast passed on and never dereferenced, and an include by relative path,
# green. It gates the IDIOM; the witness for the paths a boot reaches is a boot
# under HVF or KVM (QEMU's `-trace hvf_data_abort` prints each abort's isv):
tools/check-mmio-forms.py                        # 0 ok; names each site
tools/check-mmio-forms.py --self-test

# Kernel-to-userspace prot-bit mirror (corona, 2026-10-07). Userspace cannot
# include a kernel header, so VMA_PROT_* and BURROW_PROT_* are RETYPED in
# usr/lib/libt and usr/lib/libthyla-rs behind a comment asking the author to keep
# them equal -- and the kernel's own copies are pinned by _Static_assert while
# this edge had nothing on it. Drift is silent and W^X-adjacent (I-12): a prot
# meant as EXEC arrives as something else, presenting as a wrong-permission
# fault rather than a refusal. The check is DERIVED (both sides enumerated, so
# an APPENDED bit is seen) and refuses outright when a side yields zero
# constants. An absence is reported rather than failed -- a composite
# (VMA_PROT_RW) or a bit named only so its refusal can be spelled
# (BURROW_PROT_EXEC) has no business in userspace -- and --expect-unmirrored
# pins the absence COUNT, which is what makes an unmirrored new bit fail with no
# allowlist to maintain. NOT yet wired into build.sh: the wiring belongs with
# the next bake, not with a run that is mid-gate.
tools/check-prot-mirror.py                       # 0 agree / 1 drift / 2 cannot measure
tools/check-prot-mirror.py --expect-unmirrored 5 # today's absence count

# The native Loom client cores: C in libt (thyla/loom_client/, NA-2b) and the
# Rust twins in usr/lib/loom-client (NA-3). Host only, no boot, a few minutes. Every host test under ASan + UBSan with no recovery
# (a control proves a signed overflow fails that build), then at -O2 with
# NDEBUG cores; a test passes only by exiting 0 AND printing its own PASS line.
# Then the cores built with libt's exact flags for aarch64-none-elf: no mem*
# import, and every public function linked under --no-undefined; an -O0
# control must fail that link on memcpy. Then the Rust twins' tests with cargo,
# in the dev profile and in the guest's release profile; each run must pass every
# #[test] the crate declares, with no build warning. The mutant drivers
# work/oct12-na2b/na2b-mutants.py (C) and work/oct12-na3/na3-mutants.py (Rust)
# are the discrimination evidence behind it. Last, the Rust ring's ownership
# witnesses (tools/test-loom-rust-ownership.py): raw registration must be unsafe,
# and a range borrow can neither alias a mutable one nor outlive its buffer.
make test-loom-client               # or: tools/test-loom-client.sh [--out DIR]

# Interactive E2E regression net (LS-CI): expect/PTY drives a REAL console --
# login + assert rendered command output (the test that would have caught LS-1).
# A needle must read one console write: tools/check-console-lines.py, run by
# build.sh, fails if one spans two.
# Optional gate (SKIPs without `expect`). THYLACINE_ACCEL=tcg default; bounded
# retry (LS_CI_ATTEMPTS=3). A pass after a failed attempt keeps rc 0 but prints
# `LS-CI: UNEXPLAINED` under the verdict: read it, a race fails SOME attempts.
# REFUSES to start (exit 2) if a VM from this tree is already running (#224):
# its reaper is tree-wide `pkill -9`, so it would SIGKILL a boot it does not
# own -- presenting to the other gate as "qemu GONE, guest healthy" -- and both
# gates restore the same build/fixtures/pool.img. Do not run it alongside the
# SMP gate in one tree; use a separate worktree.
# NEEDS THE GATE IMAGE: bake with `--config ci` (or THYLACINE_HALCYON_SESSION=0).
# A bare build is the Halcyon-default image since 2026-09-09, where login
# spawns the session compositor and the 35 shell-driving scenarios find no
# `ut` prompt. See "Build + test commands" above.
# ONE IMAGE DOES NOT RUN THE FLEET. A scenario that reads a lever the image lacks SKIPs
# (77) and prints its bake line; the harness reports SKIPPED, which is not coverage. A
# whole-fleet run is one pass per image, and a scenario that skipped on every one of them
# has not run. The levers go before `tools/build.sh kernel --config ci`:
#   (none)                                             the shell-driving scenarios
#   THYLACINE_HALCYON=1 THYLACINE_HALCYON_SESSION=0    halcyond as the console renderer:
#       ls-halcyon, ls-gfx-gallery, ls-gfx-jpeg, ls-gfx-inline-view (and, with
#       THYLACINE_HALCYON_PROFILE=instrument added, ls-halcyon-instrument)
#   THYLACINE_HALCYON_SESSION=1                        the session compositor, legacy bar
#   THYLACINE_HALCYON_SESSION=1 THYLACINE_HALCYON_PROFILE=instrument
#       the session compositor with the Instrument bar: the ls-graphical-* scenarios and
#       the ones that read the bar's log line
#   THYLACINE_HALCYON=1 THYLACINE_HALCYON_SESSION=1 THYLACINE_HALCYON_PROFILE=instrument
#       both renderers. ls-halcyon-session-route runs WHOLE only here: it needs the
#       console renderer's place channel posted while a session pane asks for it. On the
#       session image above it runs reduced, and its pass line says so.
# Other scenarios name further levers in their own SKIP line (the clipboard and readiness
# qualifications; the bare default image for ls-halcyon-manual).
tools/test-interactive.sh               # full set (or: make test-interactive)
tools/test-interactive.sh ls-ci         # one scenario by name

# WebKit's message layer over hyphae (port patches 0007 and 0008), under WebKit's own
# tests of connections, events and streams and ours, with a stand-in for the kernel's
# calls. A browser that paints a page (ls-webkit) uses patch 0008 and tests little of it. Two steps: stage
# where the gathered fork is, build and run on a Linux host with clang 19, ninja, ICU
# and gtest. Run all four after any change to either patch. Each planted fault names
# the tests that are for it. One whose run only exceeds its time is caught when its
# tests need a quarter of that at most without it, and is ONLY LATE otherwise.
# A compile takes up to 1 GB, so give the whole a cap.
# ASan needs a kernel with 48-bit addresses, and thyla-pi's has 39: use a guest. TSan
# needs llvm-symbolizer on the path, because its exemptions go by function and file.
# Not a tools/test-*.py: the host checkers' gate would run it on the Mac.
tools/webkit-ipc.py stage DIR                       # then copy DIR to the Linux host
python3 DIR/webkit-ipc.py build DIR plain           # and asan, tsan
python3 DIR/webkit-ipc.py run DIR plain             # and asan, tsan
python3 DIR/webkit-ipc.py faults DIR

# The browser engine (B-5): WebCore and WebKit2 paint a page without a display, and a judge looks
# at the picture. The engine is hours of work on a small machine, so no kernel build makes it: the
# first line does, or its stage (build/webkit/stage, each program with its .made-of) comes from
# another machine that built the same tree. The bake refuses another tree's engine and builds
# another tree's jsc again.
tools/forage.sh engine && tools/build.sh webkit     # when anything that it is made of changed
THYLACINE_BAKE_WEBKIT=1 tools/build.sh kernel --config ci && tools/test-interactive.sh ls-webkit
# The browser in a tile, as its user has it: keys, the pointer, a link, a refused certificate, a page over
# TLS, and its picture against the one without a window, point for point.
THYLACINE_BAKE_WEBKIT=1 THYLACINE_HALCYON_SESSION=1 THYLACINE_HALCYON_PROFILE=instrument tools/build.sh kernel --config ci \
    && tools/test-interactive.sh ls-halcyon-boosty

# Signal witness (#200): NAME the sender of the SIGKILL that makes a QEMU vanish
# with a healthy guest. SIGKILL is uncatchable, so the victim can never report
# it -- smp-multiboot's arm-2 detector proves THAT it happened but prints
# "sender NOT RECOVERABLE". macOS Endpoint Security observes signals from
# OUTSIDE the victim, so it names both ends; needs root, but NOT a SIP change.
# Watch mode REFUSES until --selftest has proven the capture can see a kill --
# an unproven watcher logs nothing and reads exactly like a quiet host.
# Routine teardown kills appear on every boot: the finding is a sender that is
# NOT ours, never the mere presence of records.
sudo tools/sigwatch.sh --selftest       # prove it, then
sudo tools/sigwatch.sh                  # watch -> build/sigwatch.jsonl

# The Mac app (macrunner/, docs/MAC-RUNNER.md; macOS on Apple silicon). Run them for a change to
# the app, to our QEMU's patches or build, and to tools/run-vm.sh's machine: machine.py holds the
# app's machine against that script. What each proves and is blind to: the vault notes
# gate-mac-app-helper, gate-mac-app-boot and gate-macrunner-headless. service.sh and boot.sh want
# the build directory of a guest (a ci image) and clone its images; boot.sh boots three of them and
# takes about 9 minutes, or name its legs. No other machine of the same bundle may run meanwhile.
# hour.py (gate-mac-app-hour) wants a bundle with a guest for people in it.
macrunner/helper/build.sh               # our QEMU, as a service and as a plain program
macrunner/bundle.sh --guest build --developer   # the app with it, and a guest for boot.sh's first run
cargo test --locked --manifest-path macrunner/app/Cargo.toml
M=build/macrunner
macrunner/app/test/machine.py $M/Thylacine.app/Contents/MacOS/Thylacine  # its machine is run-vm.sh's
macrunner/helper/test/abort.sh          # accesses QEMU cannot carry out end in the guest
macrunner/helper/test/net.py            # no way from the guest's network to the Mac's loopback
macrunner/helper/test/leave.py          # a vCPU leaves the guest when asked, and a busy one is left alone
macrunner/helper/test/sound.py          # the sound device against a guest that keeps the rules and one that does not
macrunner/helper/test/angle.sh          # OpenGL in the helper, without a machine
macrunner/helper/test/bounds.py         # what a guest can have QEMU write and try in turn
macrunner/helper/test/renew.py build    # a guest goes on while its memory is taken and given back
THYLACINE_QEMU=$M/helper/qemu-system-aarch64 THYLACINE_MAC_APP=$M/app/release/thylacine-mac \
    macrunner/app/test/headless.sh      # the window and its input, against a QEMU with no guest
macrunner/app/test/service.sh build     # what the service refuses, and one that never answers
macrunner/app/test/boot.sh build        # a guest from start to end, restarts, a full disk, the first run
macrunner/app/test/hour.py $M/Thylacine.app <new directory> [--rounds 3]  # as a person uses it, for an hour
macrunner/app/test/pack.py              # what pack-guest.py refuses, and that it packs what is there
macrunner/app/test/licences.py          # what is in the system has its notice, and nothing without one gets in

# Launch a dev VM
tools/run-vm.sh

# Snapshot management
tools/snapshot.sh save <name>
tools/snapshot.sh restore <name>
```

The `Makefile` at the root provides `make kernel`, `make all`, `make test`, etc. as conventional aliases.

---
