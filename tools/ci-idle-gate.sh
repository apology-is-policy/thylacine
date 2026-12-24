#!/bin/bash
# ci-idle-gate.sh -- the idle-CPU gate: boot, settle to the login prompt, and
# FAIL if the guest is spinning a core at idle.
#
# Why this exists: a boot probe (ambush-probe) once leaked a busy-yielding Go
# debuggee (a `for { runtime.Gosched() }` target that a debugger `exec`-launched
# then left resumed + orphaned to init), which pegged ~2.5 host cores forever at
# idle -- HVF sat at ~256% CPU where a healthy boot idles at <~30%. Nothing
# caught it: every functional test passed (the leak is invisible unless you
# watch steady-state CPU), and the boot banner printed OK. This gate is the
# standing guard against that class -- "an OS under a hypervisor must not heat
# the cores when it has nothing to do."
#
# Signal: the qemu process's steady-state %CPU. This is the GUEST's own CPU
# consumption (qemu's threads ARE the guest vCPUs + IO). It is robust against
# host load by construction: host contention can only DEFLATE qemu's share of
# wall-clock CPU, never inflate it -- so a busy host can never make an IDLE guest
# read high (no false FAIL). A real spin (the regression was 256%, >3x the
# threshold) fails it decisively regardless of host state. A FAIL here is a real
# guest defect to hunt, never a "host load" artifact (docs/DEBUGGING-PLAYBOOK.md).
#
# HVF only (the substrate where the idle cost is real + the user's dev loop);
# SKIPs gracefully where HVF is unavailable, like tools/test-interactive.sh.
#
# Env knobs:
#   THYLACINE_IDLE_THRESHOLD  fail above this mean %cpu (default 80 -- above the
#                             ~28% resident-compositor cost, below any 1-pegged-
#                             core spin at ~100%+)
#   THYLACINE_IDLE_STRICT     optional SECOND threshold (e.g. 20): fail above it
#                             too. Discriminates idle-THROTTLE regressions
#                             (~27% unthrottled vs ~7-15% throttled), which the
#                             default spin threshold structurally cannot see.
#   THYLACINE_IDLE_SETTLE     seconds to settle before sampling (default 12)
#   THYLACINE_IDLE_SAMPLES    number of 2s %cpu samples to mean (default 5)
#   THYLACINE_IDLE_BOOT_TO    seconds to reach boot OK (default 150)
set -u
cd "$(dirname "$0")/.."

THRESHOLD="${THYLACINE_IDLE_THRESHOLD:-80}"
SETTLE="${THYLACINE_IDLE_SETTLE:-12}"
SAMPLES="${THYLACINE_IDLE_SAMPLES:-5}"
BOOT_TO="${THYLACINE_IDLE_BOOT_TO:-150}"
# #227: X's must be TRAILING -- BSD mktemp substitutes only a trailing run, so
# `...XXXXXX.log` was taken LITERALLY: run 1 created that exact fixed name and
# every later run died on "File exists" with $LOG empty, which made the
# run-vm.sh redirect fail and got reported as "qemu exited before boot OK" --
# a QEMU verdict on a failure that never reached QEMU. The name also carries the
# tree, because both worktrees used the same literal path and collided.
# CHECKING the allocation is the load-bearing half: unchecked, it misdiagnoses.
LOG="$(mktemp "/tmp/thyla-idle-gate.$(basename "$PWD").XXXXXX")" || {
    echo "ci-idle-gate: FAIL (could not allocate a log file under /tmp)" >&2; exit 2; }
# #89: THIS tree's absolute disk path -- the discriminator every process match
# below is scoped to. Mirrors run-vm.sh's resolution (we cd'd to the repo root
# above), so the pattern is exactly the string qemu carries on its cmdline.
DISK_IMG="${THYLACINE_DISK_IMG:-$PWD/build/disk.img}"
# #225: force any relative override absolute AND re-export it. A relative
# pattern (`build/disk.img`) is a SUBSTRING of every sibling worktree's path, so
# the pgrep below would tally the other track's qemu into this tree's "expected
# exactly 1" assertion -- a false FAIL naming the wrong tree. (It also used to
# make the boot-fail pkill cross trees and SHOOT that VM; that pkill is gone
# since #226, so only the counting half of the hazard remains.) run-vm.sh passes
# the env value through verbatim, so exporting the canonical form is what keeps
# this pattern byte-identical to qemu's actual cmdline.
case "$DISK_IMG" in /*) ;; *) DISK_IMG="$PWD/$DISK_IMG" ;; esac
export THYLACINE_DISK_IMG="$DISK_IMG"

# HVF gate: SKIP (exit 0) if the host cannot run HVF, so this is safe in a
# TCG-only CI without failing the pipeline.
if ! "${THYLACINE_QEMU:-qemu-system-aarch64}" -accel help 2>/dev/null | grep -qw hvf; then
    echo "ci-idle-gate: SKIP (no HVF on this host)"
    exit 0
fi

echo "ci-idle-gate: boot (hvf, headless) -> settle ${SETTLE}s -> sample ${SAMPLES}x2s; FAIL if mean > ${THRESHOLD}%"

# #226 (aux's sweep; the ci-idle twin of test-interactive's #217 refusal): a
# VM already live on THIS tree's disk means a concurrent gate -- unsafe for
# the same two reasons (the shared pool fixture, and this script's own
# exactly-1 sampling assertion), and the no-boot failure path used to
# pattern-pkill "$DISK_IMG", shooting the OTHER gate's VM. Refuse up front
# with a named operator error instead; the failure path below kills by PID
# only (run-vm.sh execs qemu, so $RUNPID IS the qemu).
if pgrep -f "$DISK_IMG" >/dev/null 2>&1; then
    echo "ci-idle-gate: a qemu on THIS tree's disk ($DISK_IMG) is already" >&2
    echo "  running; refusing to start -- the idle sample would be ambiguous" >&2
    echo "  and concurrent gates corrupt the shared pool fixture. Finish or" >&2
    echo "  kill that run first (by explicit PID)." >&2
    exit 2
fi

THYLACINE_ACCEL=hvf THYLACINE_DISPLAY=none tools/run-vm.sh < /dev/null > "$LOG" 2>&1 &
RUNPID=$!

booted=0
for _ in $(seq 1 "$BOOT_TO"); do
    if grep -aq "Thylacine boot OK" "$LOG" 2>/dev/null; then booted=1; break; fi
    grep -aq "EXTINCTION:" "$LOG" 2>/dev/null && { echo "ci-idle-gate: FAIL (kernel EXTINCTION during boot; see $LOG)"; kill "$RUNPID" 2>/dev/null; exit 1; }
    kill -0 "$RUNPID" 2>/dev/null || { echo "ci-idle-gate: FAIL (qemu exited before boot OK; see $LOG)"; exit 1; }
    sleep 1
done
# #226: the `pkill -f "$DISK_IMG"` that used to sit beside this kill was pure
# overkill from birth -- run-vm.sh EXECs qemu (run-vm.sh:452), so $RUNPID IS the
# qemu and the kill by PID is already sufficient (line 70 above says as much,
# reporting a dead $RUNPID as "qemu exited"). What the pattern kill added was
# reach: every VM in this tree boots this same disk, so a failing idle gate also
# shot a concurrent SMP-gate boot -- and the guard against exactly that (the
# "expected exactly 1 qemu" assertion below) runs only AFTER a SUCCESSFUL boot,
# so it could never see this path. Deleted rather than narrowed.
[ "$booted" = 1 ] || { echo "ci-idle-gate: FAIL (no boot OK within ${BOOT_TO}s; see $LOG)"; kill "$RUNPID" 2>/dev/null; exit 1; }

sleep "$SETTLE"

# #89: match on THIS tree's absolute disk path, never a bare `.*disk.img`.
# A sibling worktree (thylacine-aux) runs its own qemu off
# <...>/thylacine-aux/build/disk.img, which a loose pattern matches too -- so
# the old form could KILL another agent's VM, and worse, `head -1` could select
# it and we would then sample the WRONG process and report a bogus idle number.
# A silently-wrong measurement is the failure mode to design against here, so an
# ambiguous match is a loud FAIL rather than a pick.
QPID=$(pgrep -f "$DISK_IMG" || true)
QN=$(printf '%s\n' "$QPID" | grep -c . || true)
[ "$QN" = 1 ] || { echo "ci-idle-gate: FAIL (expected exactly 1 qemu on $DISK_IMG, found $QN: $QPID) -- do not run this gate alongside another VM on the same tree; the idle number would be ambiguous either way"; kill "$RUNPID" 2>/dev/null; exit 1; }

sum=0; k=0; samples=""
for _ in $(seq 1 "$SAMPLES"); do
    v=$(ps -o %cpu= -p "$QPID" 2>/dev/null | tr -d ' ')
    [ -n "$v" ] || v=0
    samples="$samples $v"
    sum=$(echo "$sum + $v" | bc)
    k=$((k + 1))
    sleep 2
done
mean=$(echo "scale=1; $sum / $k" | bc)

# clean kill (by pid -- never a broad pkill of unrelated qemus)
kill "$QPID" 2>/dev/null
kill "$RUNPID" 2>/dev/null
sleep 1
kill -9 "$QPID" 2>/dev/null

echo "ci-idle-gate: idle %cpu samples =${samples} ; mean = ${mean}%"
# bc returns 1 for true; guard the empty-string case.
over=$(echo "$mean > $THRESHOLD" | bc)
if [ "$over" = 1 ]; then
    echo "ci-idle-gate: FAIL -- idle mean ${mean}% > ${THRESHOLD}% (a core is spinning at idle; hunt the mechanism, see $LOG + docs/DEBUGGING-PLAYBOOK.md)"
    exit 1
fi
# #164 audit F4: the default threshold (80) catches SPINS, not idle-throttle
# regressions -- an unthrottled-but-healthy compositor reads ~27-28% and
# passes identically to the throttled ~7-15%. THYLACINE_IDLE_STRICT=<pct>
# adds the discriminating assertion (the throttled floor at a settled
# prompt); opt-in so the default CI contract is unchanged. The tapestryd
# AUDIT-TRIGGERS row requires this leg on any idle-throttle change.
if [ -n "${THYLACINE_IDLE_STRICT:-}" ]; then
    sover=$(echo "$mean > $THYLACINE_IDLE_STRICT" | bc)
    if [ "$sover" = 1 ]; then
        echo "ci-idle-gate: FAIL (strict) -- idle mean ${mean}% > ${THYLACINE_IDLE_STRICT}% (the idle THROTTLE is not engaging: ~27% = the unthrottled compositor signature; see docs/reference/139-tapestryd.md Idle throttle)"
        exit 1
    fi
    echo "ci-idle-gate: strict PASS -- idle mean ${mean}% <= ${THYLACINE_IDLE_STRICT}%"
fi
echo "ci-idle-gate: PASS -- idle mean ${mean}% <= ${THRESHOLD}%"
rm -f "$LOG"
exit 0
