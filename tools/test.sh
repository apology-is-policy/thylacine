#!/usr/bin/env bash
# tools/test.sh — Thylacine integration-test harness.
#
# Per TOOLING.md §5: pre-Utopia (Phases 1-4), the agentic loop verifies boot
# success by pattern-matching UART output for the canonical strings. Post-
# Utopia, this script grows into a structured-result protocol with the
# `thylacine_run` shell wrapper.
#
# Pass = `Thylacine boot OK` banner observed within timeout. Fail = no banner,
# or `EXTINCTION:` prefix observed (kernel ELE — Extinction Level Event;
# named for the thylacine's own fate when the kernel dies), or QEMU crashes.

set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="$REPO_ROOT/build"

# P1-I: optional --sanitize=ubsan flag selects the alternate build dir
# so the production build's CMake cache isn't clobbered.
sanitize=""
private_async_qual=0
extra_args=()
while [[ $# -gt 0 ]]; do
    case "$1" in
        --sanitize=*)
            sanitize="${1#--sanitize=}"
            shift
            ;;
        --private-async-qual)
            # The kernel `tools/build.sh kernel --config <preset> --set
            # PRIVATE_ASYNC_QUAL=y` builds, in its own dir (docs/ASYNC-SERVICE-ABI.md,
            # Qualification bridge); the preset is what puts the suite in it.
            private_async_qual=1
            shift
            ;;
        *)
            extra_args+=("$1")
            shift
            ;;
    esac
done

case "$sanitize" in
    "")              KERNEL_BUILD="$BUILD_DIR/kernel" ;;
    ubsan|undefined) KERNEL_BUILD="$BUILD_DIR/kernel-undefined" ;;
    *)
        echo "Unknown --sanitize value: $sanitize (valid: ubsan/undefined)" >&2
        exit 1
        ;;
esac

if [[ "$private_async_qual" == 1 ]]; then
    KERNEL_BUILD="${KERNEL_BUILD}-private-async-qual"
fi

KERNEL_ELF="$KERNEL_BUILD/thylacine.elf"
LOG_FILE="$BUILD_DIR/test-boot.log"

# Stage 6: with the Go GOROOT baked by default, joey's go4c on-device
# compile+link probe rides every boot, so a baked build's default timeout is
# the bake pipeline's 300 s. Keyed on the staged tree (build_go_goroot leaves
# it iff the pool was baked); an explicit BOOT_TIMEOUT always wins.
if [[ -d "$BUILD_DIR/go/goroot" ]]; then
    BOOT_TIMEOUT="${BOOT_TIMEOUT:-300}"
else
    BOOT_TIMEOUT="${BOOT_TIMEOUT:-90}"
fi
                                            # seconds -- wallclock max,
                                            # not a fixed wait. test.sh
                                            # exits early on banner or
                                            # extinction (polls log every
                                            # 0.1 s).
                                            #
                                            # Boot-time variance (deep-dived
                                            # 2026-05-30; see DEBUGGING-
                                            # PLAYBOOK 6.12): the idle-host
                                            # distribution is BIMODAL (~19-26 s
                                            # "fast" | ~33-37 s "slow", clean
                                            # ~7 s gap). PROVEN cause = macOS
                                            # placing QEMU's 4 TCG vCPU
                                            # threads across the Apple-Silicon
                                            # P-cores vs E-cores (an E-core in
                                            # the mix drags the whole
                                            # synchronized guest ~2.5x). NOT
                                            # stratumd, NOT pool RNG. Proven
                                            # by: -smp 1 -> 0.39 s spread;
                                            # taskpolicy -b (force E) -> 170-
                                            # 220 s; default -smp 4 ->
                                            # bimodal. The constant ~10 s long
                                            # pole is the irq-bench kernel-
                                            # side busy-spin (NOT the
                                            # variance). 90 s default clears
                                            # the slow mode + moderate
                                            # concurrent host load (the
                                            # original >45 s timeouts were
                                            # slow-mode + a concurrent build/
                                            # agent). HVF -- the default accel
                                            # since W3.5 -- boots far faster;
                                            # the 90 s bound is sized for the
                                            # slower TCG compat run.
                                            # THYLACINE_TEST_CPUS=1 is
                                            # fast + has no boot-time variance,
                                            # but DO NOT rely on it for CI yet:
                                            # at -smp 1 joey exits non-zero in
                                            # ~45% of boots (a separate smp1-
                                            # specific bug, task #791) AND it
                                            # loses in-kernel SMP coverage.
                                            # RE-MEASURED 2026-09-22: that ~45%
                                            # did NOT reproduce -- 5/5 boots
                                            # clean (banner + 1616/1616 + zero
                                            # non-zero joey exits) on a quiet
                                            # host. Evidence the rate CHANGED,
                                            # not proof #791 is gone: 0.55^5 is
                                            # ~5%, so five cleans would be
                                            # unlucky, not impossible. The note
                                            # stays until a real sample says
                                            # otherwise. Separately: -smp 1 was
                                            # a 100% HANG (not a non-zero exit)
                                            # from 2026-09-03 to 2026-09-22 --
                                            # loom_free spun joining the SQPOLL
                                            # kthread inside a non-preemptible
                                            # syscall body, so no peer CPU
                                            # meant no progress. Different bug,
                                            # fixed; -smp 1 is now a gate row
                                            # (ci-smp-gate.sh default-smp1).
                                            # macOS has no upward "pin to
                                            # P-cores" knob (taskpolicy only
                                            # clamps DOWN), so -smp 4 + this
                                            # 90 s timeout is the CI default.
                                            # UBSan needs ~120-300 s; set
                                            # BOOT_TIMEOUT=300 for that
                                            # pipeline explicitly.
BOOT_MARKER="Thylacine boot OK"
EXTINCTION_MARKER="EXTINCTION:"             # per TOOLING.md §10 ABI

# task #70: debug-probe's cross-Proc hardware-watchpoint leg. QEMU TCG programs
# DBGWVR/DBGWCR but never raises EC 0x34, and instead wedges the guest at the
# watched access; the probe bounds its wait and prints a SKIP line there rather
# than hanging the boot. On every substrate that CAN deliver (HVF, real hardware)
# the fire stays a hard requirement -- enforced below, so a real kernel regression
# cannot hide behind the emulator's gap.
HWWATCH_MARKER="debug-probe: hwwatch ok"

# P4-K-events: QMP key injection. Wakes the userspace virtio-input
# probe via QEMU's `send-key` after the probe prints its
# AWAITING_QMP_KEY sentinel to the boot log. THYLACINE_INPUT_INJECT=0
# disables (used when running against THYLACINE_NO_INPUT=1 or
# THYLACINE_NO_QMP=1 where the device or socket isn't present).
INPUT_INJECT="${THYLACINE_INPUT_INJECT:-1}"
INPUT_SENTINEL="virtio-input: AWAITING_QMP_KEY"
INPUT_SUCCESS_MARKER="virtio-input: saw target key"
QMP_SOCK="${THYLACINE_QMP_SOCK:-$BUILD_DIR/qmp.sock}"
# #230: the G-4 gate uses run-vm.sh's SECOND monitor. One QMP chardev serves one
# client, and the injector holds the first for the whole boot whenever its
# sentinel never arrives -- which is every lean-shape boot. Separate monitors
# make the two consumers independent instead of ordering-dependent.
QMP_GATE_SOCK="${THYLACINE_QMP_SOCK2:-$BUILD_DIR/qmp-gate.sock}"
INJECT_LOG="$BUILD_DIR/test-inject.log"

mkdir -p "$BUILD_DIR"

# Build first if the ELF is missing.
if [[ ! -f "$KERNEL_ELF" ]]; then
    if [[ "$private_async_qual" == 1 ]]; then
        # A fallback build here would make the DEFAULT shape and boot nothing.
        echo "==> FAIL: no qualification kernel at $KERNEL_ELF." >&2
        # Name a preset: a bare --set selects none, and TESTS then defaults to n,
        # so the suite this flag exists to run would not be in the kernel.
        echo "    Build it: tools/build.sh kernel --config ci --set PRIVATE_ASYNC_QUAL=y" >&2
        exit 1
    fi
    echo "==> Kernel ELF missing; building..."
    if [[ -n "$sanitize" ]]; then
        "$REPO_ROOT/tools/build.sh" kernel "--sanitize=$sanitize"
    else
        "$REPO_ROOT/tools/build.sh" kernel
    fi
fi

# #229: build the LEAN shape here, before booting the dev one. #228's root cause
# was not that --production was broken -- it was that NOTHING BUILT IT, so it
# stayed broken silently for weeks while every gate stayed green. A Makefile
# target nobody remembers to run does not fix that; putting it in the loop that
# actually runs does. It costs under 30 s (joey twice, then the KERNEL_TESTS=OFF
# kernel and its check-decls) and does not touch the tree (scratch dirs).
#
# Skipped, not failed, when its input is absent: the generated headers are a
# product of `build.sh userspace`, and a kernel-only iteration legitimately has
# no build/generated. A SKIP is REPORTED, and reported as not-coverage (#212).
if [[ -x "$REPO_ROOT/tools/check-production.sh" ]]; then
    if [[ -d "$REPO_ROOT/build/generated" ]]; then
        if prod_out="$("$REPO_ROOT/tools/check-production.sh" 2>&1)"; then
            echo "==> lean --production shape: builds (#228/#229 guard)"
        else
            echo "$prod_out" >&2
            echo "==> FAIL: the lean --production shape does not build." >&2
            echo "    Nothing else here can see this -- the dev boot below uses" >&2
            echo "    THYLA_BOOT_PROBES=ON and passes either way." >&2
            exit 1
        fi
    else
        echo "==> lean --production shape: SKIPPED (no build/generated -- NOT coverage)"
    fi
fi

echo "==> Booting kernel under QEMU (timeout ${BOOT_TIMEOUT}s)..."
echo "    Log: $LOG_FILE"

# Launch QEMU in background; capture UART output to log file. Pass the
# alternate build dir via env so run-vm.sh picks up the sanitizer ELF.
THYLACINE_BUILD_DIR="$KERNEL_BUILD" "$REPO_ROOT/tools/run-vm.sh" --no-share --cpus "${THYLACINE_TEST_CPUS:-4}" < /dev/null > "$LOG_FILE" 2>&1 &
QEMU_PID=$!

# P4-K-events: spawn the QMP key-injector (a single long-lived python
# process, tools/qmp-inject-key.py) at QEMU launch if enabled. It
# connects to QMP immediately -- paying interpreter startup + connect +
# capabilities during the guest's multi-second boot -- then tail-follows
# the boot log and issues `send-key` (qcode "a") within ~25 ms of the
# AWAITING_QMP_KEY sentinel. On QEMU virt's virtio-keyboard-device this
# fires KEY press (EV_KEY/30/1) + SYN + KEY release + SYN into the
# eventq. The pre-#362 shape (a bash grep-poll spawning python3 only on
# sentinel match) paid its whole startup inside the guest probe's poll
# window and lost the race under gate load (23/40 ci-smp-gate boots).
INJECT_PID=""
if [[ "$INPUT_INJECT" != "0" ]]; then
    : > "$INJECT_LOG"
    python3 "$REPO_ROOT/tools/qmp-inject-key.py" \
        "$QMP_SOCK" "$LOG_FILE" "$INPUT_SENTINEL" "$INPUT_SUCCESS_MARKER" \
        "$BOOT_TIMEOUT" >>"$INJECT_LOG" 2>&1 &
    INJECT_PID=$!
fi

# Wait up to BOOT_TIMEOUT seconds for the boot marker to appear.
#
# A-5a (login + session): the "Thylacine boot OK" banner no longer ends the boot.
# joey signals SYS_BOOT_COMPLETE (the banner) and then KEEPS RUNNING -- it
# getty-loops /sbin/login. So post-banner code (the getty, a login session) can
# now fault AFTER the banner. To avoid masking a post-banner extinction as a
# false PASS, (a) the EXTINCTION check takes PRECEDENCE over the banner on every
# poll, and (b) on banner-observed we watch a short grace window (still running)
# for a post-banner extinction before declaring PASS. BANNER_GRACE is
# env-overridable (bump it for very slow / oversubscribed SMP boots).
BANNER_GRACE="${BANNER_GRACE:-3}"
deadline=$(( $(date +%s) + BOOT_TIMEOUT ))
result="timeout"
while [[ $(date +%s) -lt $deadline ]]; do
    # Extinction first: a crash is a FAIL whether or not the banner also printed.
    if [[ -f "$LOG_FILE" ]] && grep -aq "^$EXTINCTION_MARKER" "$LOG_FILE"; then
        result="extinction"
        break
    fi
    if [[ -f "$LOG_FILE" ]] && grep -aq "$BOOT_MARKER" "$LOG_FILE"; then
        # Banner observed. Watch a grace window for a POST-banner extinction
        # (getty/login fault) before declaring PASS -- joey persists past the
        # banner, so a later crash must not be masked.
        result="pass"
        grace_deadline=$(( $(date +%s) + BANNER_GRACE ))
        while [[ $(date +%s) -lt $grace_deadline ]]; do
            if grep -aq "^$EXTINCTION_MARKER" "$LOG_FILE"; then
                result="extinction"
                break
            fi
            if ! kill -0 "$QEMU_PID" 2>/dev/null; then
                break
            fi
            sleep 0.1
        done
        # G-1/G-3/G-4 console gate (EVOLVED at G-4, never dropped): the boot
        # scanout owner is now AURORA -- the console renderer (the fbcon) --
        # so the verify is the -c CONSOLE signature (the exact Bonfire bg
        # dominant + exact default-fg text pixels: the login banner/prompt
        # rendered through drain -> VT -> Cornucopia atlas -> the FULL G-2/
        # G-3 surface protocol). The LIVENESS leg proves the loop live via a
        # bounded retry-compare: successive dumps must eventually differ from
        # the first (the 1 Hz cursor blink guarantees change within a second;
        # the login prompt's arrival is a second independent driver) --
        # identical-forever dumps = a dead present loop. The bounded retry
        # absorbs aurora's connect + first-present + login's prompt timing; a
        # persistent miss is a FAIL (tapestryd or aurora down/blank). Off under
        # THYLACINE_NO_GPU=1, THYLACINE_NO_QMP=1 or THYLACINE_GPU_GATE=0; when
        # it applies but cannot run (no python3, no gate socket, QEMU gone),
        # the boot FAILS rather than passing unread.
        # The build shape, from joey's own report (#212's line, which prints
        # before the banner and so is already in the log). Used below to skip
        # gates that are structurally inapplicable to the lean image -- keyed on
        # the SHAPE, never on the absence of the thing a gate looks for, since
        # that absence is also what the corresponding regression looks like.
        #
        # #230 NARROWED THIS. It briefly also skipped the G-4 console gate,
        # because the lean shape had no compositor -- but that was the DEFECT,
        # not the shape: the warden was probe-gated, so the lean image had no
        # drivers at all. With the warden unconditional, the lean image renders
        # a console like any other and G-4 applies to it. Only the debug-probe
        # check below stays skipped, because debug-probe really is a probe.
        lean_shape=0
        grep -aq "ARC-GATES not-built" "$LOG_FILE" 2>/dev/null && lean_shape=1
        # When the gate applies, a reason it cannot run is a failure: a missing
        # socket is what a deleted socket or a dead monitor looks like.
        gpu_gate_unrun=""
        if [[ "$result" == "pass" \
              && "${THYLACINE_NO_GPU:-0}" != "1" \
              && "${THYLACINE_NO_QMP:-0}" != "1" && "${THYLACINE_GPU_GATE:-1}" != "0" ]]; then
            if ! command -v python3 >/dev/null 2>&1; then
                gpu_gate_unrun="python3 is not on PATH"
            elif [[ ! -S "$QMP_GATE_SOCK" ]]; then
                gpu_gate_unrun="its QMP socket $QMP_GATE_SOCK is not a socket"
            elif ! kill -0 "$QEMU_PID" 2>/dev/null; then
                gpu_gate_unrun="QEMU exited before the console could be read"
            fi
            [[ -z "$gpu_gate_unrun" ]] || result="gpu-gate-unrun"
        fi
        if [[ "$result" == "pass" \
              && "${THYLACINE_NO_GPU:-0}" != "1" \
              && "${THYLACINE_NO_QMP:-0}" != "1" && "${THYLACINE_GPU_GATE:-1}" != "0" ]]; then
            # Keep the LAST attempt's output: screendump -c prints the actual
            # numbers ("bg 12.3%, exact-fg 41, edges ...") and names which
            # threshold missed. Discarding it left this gate's FAIL arm
            # guessing at causes in prose -- and a gate that cannot say why it
            # failed sends the reader to the wrong subsystem (#112's family).
            gpu_gate_ok=0
            for _try in $(seq 1 20); do
                # PPM: a QEMU built without libpng writes no PNG, and the gate
                # reads pixels, not a picture.
                if "$REPO_ROOT/tools/screendump.sh" -s "$QMP_GATE_SOCK" -c -P \
                       "$BUILD_DIR/pattern-gate.ppm" \
                       >"$BUILD_DIR/gpu-gate-verify.log" 2>&1; then
                    gpu_gate_ok=1
                    break
                fi
                sleep 0.5
            done
            if [[ "$gpu_gate_ok" == "1" ]]; then
                # The liveness leg: retry-compare against the first dump.
                gpu_gate_ok=0
                for _try in $(seq 1 6); do
                    sleep 0.7
                    if "$REPO_ROOT/tools/screendump.sh" -s "$QMP_GATE_SOCK" -P \
                           "$BUILD_DIR/pattern-gate2.ppm" >/dev/null 2>&1; then
                        if ! cmp -s "$BUILD_DIR/pattern-gate.ppm" \
                                    "$BUILD_DIR/pattern-gate2.ppm"; then
                            gpu_gate_ok=1
                            break
                        fi
                    fi
                done
            fi
            if [[ "$gpu_gate_ok" != "1" ]]; then
                result="gpu-gate"
            fi
        fi
        break
    fi
    if ! kill -0 "$QEMU_PID" 2>/dev/null; then
        # QEMU exited before the marker. Final check on the log (extinction first).
        if grep -aq "^$EXTINCTION_MARKER" "$LOG_FILE"; then
            result="extinction"
        elif grep -aq "$BOOT_MARKER" "$LOG_FILE"; then
            result="pass"
        else
            result="qemu-exit"
        fi
        break
    fi
    sleep 0.1
done

# Halt QEMU + reap injector.
#
# Report whether QEMU was still alive when we came to kill it, because it is
# the one fact only this script knows and the SMP gate cannot otherwise
# recover it (#222). The gate classifies an external kill (#200) from the
# shell's own job notification -- 'line N: PID Killed: 9' in the harness
# stream -- but that notification is NOT a "someone else did it" signal:
# bash emits it whenever a job died by signal and a command boundary elapsed
# before the shell reaped it, so the harness's OWN kill prints it too if any
# command runs between the kill and the wait below (measured; the two are
# adjacent here for exactly that reason, which is a fragile thing to rest a
# classification on). alive=0 means the harness's kill hit an already-dead
# process, so a reported signal death cannot have come from here.
qemu_alive_at_teardown=0
kill -0 "$QEMU_PID" 2>/dev/null && qemu_alive_at_teardown=1
echo "==> harness: qemu_alive_at_teardown=$qemu_alive_at_teardown"
kill -KILL "$QEMU_PID" 2>/dev/null || true
wait "$QEMU_PID" 2>/dev/null || true
if [[ -n "$INJECT_PID" ]]; then
    kill -KILL "$INJECT_PID" 2>/dev/null || true
    wait "$INJECT_PID" 2>/dev/null || true
fi

case "$result" in
    pass)
        echo "==> PASS: boot banner observed."
        # P4-K-events: enforce QMP injection success on the CI path.
        # When INPUT_INJECT is on AND the AWAITING_QMP_KEY sentinel
        # was printed (meaning the userspace probe reached its wait
        # state), the log MUST also contain INPUT_SUCCESS_MARKER —
        # otherwise the injector failed or events weren't delivered.
        if [[ "$INPUT_INJECT" != "0" ]] \
           && grep -aq "$INPUT_SENTINEL" "$LOG_FILE" \
           && ! grep -aq "$INPUT_SUCCESS_MARKER" "$LOG_FILE"; then
            echo "==> FAIL: virtio-input probe reached AWAITING_QMP_KEY but never observed the injected EV_KEY event." >&2
            echo "    Expected log line: '$INPUT_SUCCESS_MARKER'" >&2
            echo "    Likely causes: QMP socket connect failed, python3 missing, send-key not delivered, or driver poll cap too short." >&2
            echo "--- virtio-input log slice ---" >&2
            grep -a -A 0 "virtio-input:" "$LOG_FILE" >&2 || true
            echo "------------------------------" >&2
            exit 1
        fi
        # task #70: require the watchpoint fire on any accel that can deliver it.
        # run-vm.sh logs the chosen accel ("==> qemu: accel=<a> ..."), so read it
        # back rather than re-deriving the auto-detect here.
        # #228: `lean_shape` again -- debug-probe IS a boot probe, so the lean
        # production shape never runs it and the marker can never appear. Unlike
        # the virtio-input check below-above, this one has no sentinel of its own
        # to self-skip on, so it needs the build shape explicitly.
        boot_accel="$(LC_ALL=C sed -n 's/^==> qemu: accel=\([a-z0-9]*\).*$/\1/p' "$LOG_FILE" | head -1 || true)"
        if [[ -n "$boot_accel" && "$boot_accel" != "tcg" && "${lean_shape:-0}" != "1" ]] \
           && ! grep -aq "$HWWATCH_MARKER" "$LOG_FILE"; then
            echo "==> FAIL: accel=$boot_accel delivers EL0 watchpoints, but debug-probe never reported it." >&2
            echo "    Expected log line: '$HWWATCH_MARKER'" >&2
            echo "    A SKIP here means the kernel stopped delivering EC 0x34 on a substrate" >&2
            echo "    that supports it -- i.e. a real regression on the I-39 debug surface," >&2
            echo "    not the QEMU-TCG gap of task #70." >&2
            echo "--- debug-probe log slice ---" >&2
            grep -a "debug-probe:" "$LOG_FILE" >&2 || true
            echo "-----------------------------" >&2
            exit 1
        fi
        # A netd that warden never brought up says nothing of itself, and joey goes on
        # without it, in every build shape. This guest has a network device.
        if [[ "${THYLACINE_NO_NET:-0}" != "1" ]] && grep -aq 'joey: net-2c-1 /srv/net absent' "$LOG_FILE"; then
            echo "==> FAIL: the guest has a network device, and no netd serves it:" >&2
            grep -aE 'warden: .*(netd|virtio.*net)' "$LOG_FILE" >&2 || true
            exit 1
        fi
        # netd's boot selftests print PASS or FAIL, and until this block nothing
        # read the verdict: a netd whose selftest regressed still booted green.
        # Keyed on netd having STARTED (`grant compat=`, printed before it opens
        # its card), never on it serving: a card it cannot open and two selftests
        # (resident lo, TCP retirement) end netd before it posts /net, joey treats
        # a missing /net as non-fatal, and the banner still prints -- so a check
        # keyed on serving would skip exactly the deterministic failure. Once
        # started it must serve, print no FAIL line, and report the dial-verdict
        # selftest BY NAME (an absent line passes a no-FAIL check).
        if grep -aq 'netd: grant compat=' "$LOG_FILE"; then
            if grep -aqE 'netd: .*FAIL' "$LOG_FILE"; then
                echo "==> FAIL: netd reported a FAIL line at boot." >&2
                grep -aE 'netd: .*FAIL' "$LOG_FILE" >&2 || true
                exit 1
            fi
            if ! grep -aq 'netd: serving /net' "$LOG_FILE"; then
                echo "==> FAIL: netd started but never served /net." >&2
                grep -aE 'netd: .*(fail|refus)' "$LOG_FILE" >&2 || true
                exit 1
            fi
            if ! grep -aq 'netd: dial-verdict selftest PASS' "$LOG_FILE"; then
                echo "==> FAIL: netd is serving /net but never reported its dial-verdict selftest." >&2
                exit 1
            fi
            # netd serves without a lease, and joey goes on without its /net probes
            # where the address is not QEMU's. This guest is on QEMU's network, whose
            # lease is good and outlasts the boot.
            if grep -aqE 'netd: no DHCP lease|netd: DHCP lease (LOST|REFUSED)|joey: /net probes left out' "$LOG_FILE"; then
                echo "==> FAIL: netd had no lease from QEMU in its time, or lost it:" >&2
                grep -aE 'netd: .*(DHCP|lease)' "$LOG_FILE" >&2 || true
                exit 1
            fi
        fi
        # The full-pool rung probes netd only where /srv/net is posted, and says
        # NOT PROBED where it is not. A boot where netd served /net and the rung
        # ran must therefore carry netd's OK line: without this, a renamed
        # service would read as "not posted" on every boot and nobody would see.
        if grep -aq 'joey: srvfull PROBE OK' "$LOG_FILE"; then
            if ! grep -aq 'srvfull-probe: corvus OK' "$LOG_FILE"; then
                echo "==> FAIL: the full-pool rung passed without corvus's OK line." >&2
                exit 1
            fi
            if grep -aq 'netd: serving /net' "$LOG_FILE" \
               && ! grep -aq 'srvfull-probe: netd OK' "$LOG_FILE"; then
                echo "==> FAIL: netd served /net, but the full-pool rung did not probe it:" >&2
                grep -a 'srvfull-probe:' "$LOG_FILE" >&2 || true
                exit 1
            fi
        fi
        # A readiness snapshot that a server (netd, ptyfs) left unanswered for
        # the fixed 1 s is reported not ready and printed as `poll: FAILSAFE`
        # (ARCH 23.3). The count is zero on a healthy system, so one line means a
        # poll somewhere was handed a guess instead of its server's answer. The
        # in-kernel test that makes it fire runs it quietly. tools/ci-smp-gate.sh
        # judges each of its boots through this script.
        if grep -aq 'poll: FAILSAFE' "$LOG_FILE"; then
            echo "==> FAIL: a readiness snapshot fail-safe fired (poll: FAILSAFE)." >&2
            grep -a 'poll: FAILSAFE' "$LOG_FILE" >&2 || true
            exit 1
        fi
        # A clunk refused while the session still holds the fid leaves it on the
        # server until the session ends (docs/FID-LIFECYCLE-DESIGN.md section 9).
        # A dying thread's clunk goes to the closer threads and a dead session's
        # fids die with it, so neither prints: the line means a hand-off failed.
        if grep -aq '9p: close: clunk of fid' "$LOG_FILE"; then
            echo "==> FAIL: a clunk was refused on a live session (9p: close: clunk of fid)." >&2
            grep -a '9p: close: clunk of fid' "$LOG_FILE" >&2 || true
            exit 1
        fi
        # A last close's staged bytes that never reached a live server: bytes
        # write() reported written are lost (ARCH 7.9.1 part C).
        if grep -aq '9p: close: flush of fid' "$LOG_FILE"; then
            echo "==> FAIL: a last close lost its staged bytes (9p: close: flush of fid)." >&2
            grep -a '9p: close: flush of fid' "$LOG_FILE" >&2 || true
            exit 1
        fi
        # What the pool has in the way of the system's disk joey only says, for a person. A pool out of the bake
        # has nothing there (docs/SYSTEM-DISK-DESIGN.md 5).
        if grep -aq "joey: the system's disk: " "$LOG_FILE"; then
            echo "==> FAIL: the start left something of the system's disk out of the tree." >&2
            grep -a "joey: the system's disk: " "$LOG_FILE" >&2 || true
            exit 1
        fi
        # A service of the system's that is missing for the whole start: the kernel has a place for each name of one.
        if grep -aq 'devsrv: no place for the service ' "$LOG_FILE"; then
            echo "==> FAIL: the kernel's table of services is full (SRV_MAX_SERVICES, kernel/include/thylacine/devsrv.h)." >&2
            grep -a 'devsrv: no place for the service ' "$LOG_FILE" >&2 || true
            exit 1
        fi
        # QEMU's machine has no device that the kernel could not stop, so no program's buffers are lost there
        # (mm/devmem.c says so in this line). The suite's own come from the kernel.
        lost="$(grep -aE 'devices: .+ leaves? [0-9]+ KiB behind' "$LOG_FILE" | grep -av 'devices: the kernel leaves ' || true)"
        if [[ -n "$lost" ]]; then
            echo "==> FAIL: a program's buffers were taken for ones that a device may still go to." >&2
            echo "$lost" >&2
            exit 1
        fi
        # QEMU's machine has a clock chip. A program that finds none there does not see the date.
        if grep -aqE '^(pouch-hello|tls-smoke): .*(no clock chip|no date on this machine)' "$LOG_FILE"; then
            echo "==> FAIL: a program takes this machine for one without a clock chip." >&2
            grep -aE '^(pouch-hello|tls-smoke): .*(no clock chip|no date on this machine)' "$LOG_FILE" >&2 || true
            exit 1
        fi
        # A close's unlock that never reached a live server: the open keeps its
        # locks until its last reference clunks the fid.
        if grep -aq '9p: close: unlock of fid' "$LOG_FILE"; then
            echo "==> FAIL: a close's unlock was lost on a live session (9p: close: unlock of fid)." >&2
            grep -a '9p: close: unlock of fid' "$LOG_FILE" >&2 || true
            exit 1
        fi
        # The kernel suite's skips (vote 17). A test skips only through a helper
        # that proves the configuration permits it: something tools/run-vm.sh
        # did not declare (a thylacine.<kind> bootargs word), or a ramfs file
        # whose companion the image lacks too. A [skip] of any other shape is
        # an ungated skip. A skip of something this script's own configuration
        # attaches means the launcher dropped it without declaring the drop.
        # Any skip is reported, and reported as NOT coverage.
        skip_lines="$(grep -ao '\[skip\] .*' "$LOG_FILE" | tr -d '\r' || true)"
        skip_count=0
        [[ -z "$skip_lines" ]] || skip_count="$(grep -c . <<<"$skip_lines")"
        gated_skip='^\[skip\] (thylacine\.[a-z0-9-]+( x[0-9]+)?: the launcher did not declare it|/[^ ]+ not in ramfs, and neither is /[^ ]+)$'
        if [[ -n "$skip_lines" ]] && grep -vqE "$gated_skip" <<<"$skip_lines"; then
            echo "==> FAIL: a kernel test skipped without a gated helper (test_requires / test_image_lookup):" >&2
            grep -vE "$gated_skip" <<<"$skip_lines" >&2 || true
            exit 1
        fi
        # The suite's summary counts its skips whatever the console did to their
        # lines; a skip read here must be a skip counted there, and the reverse.
        tally_line="$(grep -a '  tests: [0-9]*/[0-9]* ' "$LOG_FILE" | tail -1 | tr -d '\r' || true)"
        tally_skipped="$(sed -nE 's/.* \(([0-9]+) skipped\)$/\1/p' <<<"$tally_line")"
        if [[ "${tally_skipped:-0}" != "$skip_count" ]]; then
            echo "==> FAIL: the kernel suite counted ${tally_skipped:-0} skip(s), but $skip_count [skip] line(s) are readable:" >&2
            echo "    ${tally_line:-(no tests: summary line)}" >&2
            exit 1
        fi
        if [[ -n "$skip_lines" ]]; then
            # run-vm.sh's own line names the machine it built; without it the
            # CPU and MSI skips cannot be explained, so they fail.
            qemu_line="$(grep -a -m1 '^==> qemu: accel=' "$LOG_FILE" | tr -d '\r' || true)"
            skip_explained() { # skip_explained <what>: this configuration does not attach it
                local q_accel="" q_gic="" q_smp="" q_its=""
                [[ "$qemu_line" =~ accel=([^ ]+) ]] && q_accel="${BASH_REMATCH[1]}"
                [[ "$qemu_line" =~ gic=v([^ ]+) ]] && q_gic="${BASH_REMATCH[1]}"
                [[ "$qemu_line" =~ smp=([0-9]+) ]] && q_smp="${BASH_REMATCH[1]}"
                [[ "$qemu_line" =~ its=([^ ]+) ]] && q_its="${BASH_REMATCH[1]}"
                case "$1" in
                    thylacine.virtio-net) [[ "${THYLACINE_NO_NET:-0}" == "1" ]] ;;
                    thylacine.virtio-input|thylacine.virtio-pci-input*) [[ "${THYLACINE_NO_INPUT:-0}" == "1" ]] ;;
                    thylacine.virtio-rng|thylacine.virtio-pci-rng) [[ "${THYLACINE_NO_RNG:-0}" == "1" ]] ;;
                    thylacine.virtio-gpu)
                        [[ "${THYLACINE_NO_GPU:-0}" == "1" ]] && return 0
                        case "${THYLACINE_DISPLAY:-none}" in
                            console|vnc:*|vnc-unix|egl-headless|dbus-gl|dbus|app|gpu) return 0 ;;
                        esac
                        return 1 ;;
                    thylacine.virtio-blk)
                        [[ ! -f "${THYLACINE_DISK_IMG:-$REPO_ROOT/build/disk.img}" \
                           && ! -f "${THYLACINE_POOL_IMG:-$REPO_ROOT/build/fixtures/pool.img}" \
                           && ! -f "${THYLACINE_SYSTEM_IMG:-$REPO_ROOT/build/fixtures/system.img}" ]] ;;
                    thylacine.smp) [[ -n "$q_smp" ]] && (( q_smp < 2 )) ;;
                    thylacine.msi)
                        [[ -n "$q_gic" && -n "$q_its" && -n "$q_accel" ]] || return 1
                        case "$q_gic:$q_its:$q_accel" in
                            2:*|3:on:tcg|3:auto:tcg|3:auto:hvf) return 1 ;;   # run-vm.sh declares it for these
                        esac
                        return 0 ;;
                    # What a board has and QEMU's virt never: a bus whose devices reach a part of
                    # the memory, the BCM2711's generator of random numbers, a firmware that gives a
                    # picture to a kernel whose card asks for one.
                    thylacine.devmem|thylacine.rng200|thylacine.log-screen) return 0 ;;
                    /lib/libc.so) [[ ! -f "$REPO_ROOT/build/sysroot/lib/libc.so" ]] ;;
                    *) return 1 ;;
                esac
            }
            unexplained=""
            while IFS= read -r skip_line; do
                case "$skip_line" in
                    "[skip] thylacine."*) what="${skip_line#\[skip\] }"; what="${what%%:*}"; what="${what%% *}" ;;
                    *) what="${skip_line##*, and neither is }" ;;
                esac
                skip_explained "$what" || unexplained+="$skip_line"$'\n'
            done <<<"$skip_lines"
            if [[ -n "$unexplained" ]]; then
                echo "==> FAIL: kernel tests skipped what this configuration attaches (the launcher dropped it undeclared):" >&2
                printf '%s' "$unexplained" >&2
                exit 1
            fi
            echo "==> kernel suite: $(grep -c . <<<"$skip_lines") skip line(s) -- NOT coverage:"
            while IFS= read -r skip_line; do
                echo "==>   $skip_line"
            done <<<"$skip_lines"
        fi
        # #212: propagate the DISTRO D-5 / LINEAGE L-6c arc gates into the
        # verdict. Both soft-skip when their external Alpine bundle is absent,
        # which is right, but nothing carried the skip into the exit status --
        # so a tree with a REGRESSED D-1..D-4 chain exited 0 identically to one
        # where the arc ran. The checker fails on an ABSENT report (a dropped
        # gate, the shape a green boot could otherwise hide) and otherwise
        # states what actually ran, in test-interactive.sh's discipline: a skip
        # is reported, and reported as NOT coverage.
        # THYLA_ARC_GATES=require makes a skip fatal (for shapes that ship the
        # fixture); the default stays lenient because a fresh clone has none.
        #
        # #232: the same checker now also answers for the three CLADE gates,
        # which need it more than the arc gates do -- the lean image no longer
        # compiles them at all, so their silence is correct in one build shape
        # and a dropped call in the other. It emits ONE LINE PER FAMILY, hence
        # the read loop: `echo "==> $var"` would prefix only the first and the
        # clade verdict would print looking like stray log output.
        # THYLA_CLADE_GATES=require is its separate opt-in (a clade bake is far
        # rarer than the Alpine bundle, so folding it into --require would
        # break that flag's existing callers).
        # The optional binaries: a skip of one this image was built to run is
        # a lost binary. The ramfs is rebaked every build, and each build step
        # leaves its binary in build/ only when it built it, so the Go probes
        # and the C++ prover key on build/. The pool can be kept across builds
        # (THYLACINE_MKFS_PRESERVE), so /goroot keys on what the populate
        # verified in it (build/pool-contents, kept with the pool), never on
        # the goroot stage.
        gate_requires=()
        [[ -f "$BUILD_DIR/go/go-hello" ]] && gate_requires+=( --require-go )
        [[ -f "$BUILD_DIR/pouch/progs/pouch-hello-cxx" ]] && gate_requires+=( --require-cxx )
        pool_payloads=""
        [[ -r "$BUILD_DIR/pool-contents" ]] \
            && pool_payloads="$(sed -n 's/^payloads=//p' "$BUILD_DIR/pool-contents" | tail -1)"
        [[ " $pool_payloads " == *" GOROOT "* ]] && gate_requires+=( --require-goroot )
        [[ " $pool_payloads " == *" GOPLS "* ]] && gate_requires+=( --require-gopls )
        if ! gate_report="$("$REPO_ROOT/tools/check-arc-gates.sh" ${gate_requires[@]+"${gate_requires[@]}"} "$LOG_FILE")"; then
            echo "==> FAIL: arc/clade gate verdict (see the reason above)." >&2
            exit 1
        fi
        # A checker that died before its verdicts exits 0 with nothing to say
        # (bash 3.2 did, on a bash-4 construct), so each family's line must be
        # in the report.
        for gate_family in "arc gates:" "clade gates:" "go gates:"; do
            if [[ "$gate_report" != *"$gate_family"* ]]; then
                echo "==> FAIL: the gate checker reported no '$gate_family' verdict -- it did not run to its end." >&2
                exit 1
            fi
        done
        while IFS= read -r gate_line; do
            [[ -n "$gate_line" ]] && echo "==> $gate_line"
        done <<<"$gate_report"
        if [[ "${lean_shape:-0}" == "1" ]]; then
            echo "==> lean shape (THYLA_BOOT_PROBES=OFF): debug-probe hwwatch NOT APPLICABLE (the probe is not built, so it is not coverage); the G-4 console gate DID run"
        fi
        echo "--- log tail ---"
        tail -20 "$LOG_FILE"
        echo "----------------"
        exit 0
        ;;
    gpu-gate-unrun)
        echo "==> FAIL: G-4 console gate could not run: $gpu_gate_unrun." >&2
        exit 1
        ;;
    gpu-gate)
        echo "==> FAIL: G-4 console gate -- the Aurora scanout did not verify." >&2
        echo "--- screendump -c, last attempt (the numbers, not a guess) ---" >&2
        cat "$BUILD_DIR/gpu-gate-verify.log" >&2 2>/dev/null || \
            echo "    (no verify log -- the signature leg never ran)" >&2
        echo "    An OK line above with a FAIL verdict here means the SIGNATURE" >&2
        echo "    leg passed and the LIVENESS retry never saw a differing dump" >&2
        echo "    (cursor blink / prompt arrival -- i.e. a dead present loop)." >&2
        echo "--- aurora/tapestryd/warden log slice ---" >&2
        grep -aE "aurora:|tapestryd:|warden:" "$LOG_FILE" | tail -20 >&2 || true
        echo "---------------------------------------" >&2
        exit 1
        ;;
    extinction)
        echo "==> FAIL: kernel extinction detected." >&2
        echo "--- ELE context ---" >&2
        grep -a -B 2 -A 10 "^$EXTINCTION_MARKER" "$LOG_FILE" >&2
        echo "-------------------" >&2
        exit 1
        ;;
    qemu-exit)
        echo "==> FAIL: QEMU exited without emitting boot marker." >&2
        echo "--- full log ---" >&2
        cat "$LOG_FILE" >&2
        echo "----------------" >&2
        exit 1
        ;;
    timeout)
        echo "==> FAIL: timeout (${BOOT_TIMEOUT}s) — no boot marker." >&2
        echo "--- log tail ---" >&2
        tail -30 "$LOG_FILE" >&2
        echo "----------------" >&2
        exit 1
        ;;
esac
