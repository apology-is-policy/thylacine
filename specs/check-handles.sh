#!/bin/sh
# Verify every handles cfg reports the verdict its header claims.
#
# The shape is specs/check-mycelium.sh's: a CLEAN cfg explores its whole state
# space (under StateConstraint) and is pinned by its counts; a RED cfg is
# judged on the exit status plus the NAME of the invariant that fired. A red
# cfg lists its own invariant first, so a state that breaks two laws at once
# is always reported by the one the cfg is about.
#
# handles.cfg is the largest model in the tree and takes most of the time. Run
# the others first by name: check-handles.sh buggy, check-handles.sh offer.
#
# What this script CANNOT see, said so the green reads no larger: which
# connection an offer waits on, when it ends and who pays (specs/mycelium.tla);
# object lifetime (burrow.tla); the Loom partition; and SYS_SEAT_IMPORT, the
# one exception to I-5, which has no action here (SPEC-TO-CODE.md).
#
# Usage: check-handles.sh [cfg-substring | =cfg]   WORKERS=n (default auto)
set -u
cd "$(dirname "$0")"
export PATH="/opt/homebrew/opt/openjdk/bin:$PATH"
JAR=${TLA_JAR:-/tmp/tla2tools.jar}
ONLY=${1:-}
TMP=$(mktemp -d) || exit 1
trap 'rm -rf "$TMP"' EXIT
STAMP="$TMP/stamp"; : > "$STAMP"

# clean: cfg, expected distinct states, expected generated states ("-" = do not pin)
CLEAN="handles_srv:6696:37117
handles_account:5400:30349
handles_offer:679182:17392485
handles_descriptor_tx:241650:4092577
handles_descriptor_srv:540:2413
handles_descriptor_hw:351:1357
handles:1214055:20391547"

# red: cfg, kind as TLC reports it, the property that must be the one reported
RED="handles_buggy_elevate:Invariant:RightsCeiling
handles_buggy_hw:Invariant:HwHandlesAtOrigin
handles_buggy_direct:Invariant:CrossesOnlyByRule
handles_buggy_caps:Invariant:CapsCeiling
handles_buggy_hw_dup:Invariant:NoHwDup
handles_buggy_hw_overlap:Invariant:HwResourceExclusive
handles_buggy_hw_nocap:Invariant:HwHandleImpliesCap
handles_buggy_rfork_elevate:Invariant:CapsCeiling
handles_buggy_rfork_hostowner:Invariant:CapsCeiling
handles_buggy_spawn_fds_elevate:Invariant:SpawnFdsRightsMonotonic
handles_buggy_srv_walk_tx:Invariant:WalkChildIsSrv
handles_buggy_account:Invariant:AccountHandlesAtOrigin
handles_buggy_offer_any_device:Invariant:OffersOptIn
handles_buggy_spawn_srv:Invariant:SrvHandlesAtOrigin"

run() {  # $1 = cfg basename -> sets RC, LOG and SECS
    LOG="$TMP/$1.log"; t0=$(date +%s)
    java ${JAVA_OPTS:-} -cp "$JAR" tlc2.TLC -workers "${WORKERS:-auto}" -deadlock \
        -metadir "$TMP/$1.meta" -config "$1.cfg" handles.tla > "$LOG" 2>&1
    RC=$?; SECS=$(($(date +%s) - t0)); echo x >> "$TMP/ran"
}
wanted() { case "$ONLY" in =*) [ "=$1" = "$ONLY" ]; return;; esac; case "$1" in *"$ONLY"*) return 0;; esac; return 1; }

echo "== clean (must run to completion) =="
echo "$CLEAN" | while IFS=: read -r cfg want wantgen; do
    wanted "$cfg" || continue
    run "$cfg"
    got=$(grep -o '[0-9]* distinct states found' "$LOG" | tail -1 | awk '{print $1}')
    gen=$(grep -o '[0-9]* states generated' "$LOG" | tail -1 | awk '{print $1}')
    if [ "$RC" -ne 0 ] || ! grep -q 'Model checking completed. No error' "$LOG"; then
        echo "FAIL $cfg: rc=$RC (expected 0)"; grep -A4 'Error' "$LOG" | head -12
        echo fail > "$TMP/failed"
    elif [ "$want" != "-" ] && [ "$got" != "$want" ]; then
        echo "FAIL $cfg: $got distinct states, expected $want -- the model CHANGED"
        echo fail > "$TMP/failed"
    elif [ "$wantgen" != "-" ] && [ "$gen" != "$wantgen" ]; then
        echo "FAIL $cfg: $gen states generated, expected $wantgen -- an action CHANGED"
        echo fail > "$TMP/failed"
    else
        echo "ok   $cfg: $got distinct states, $gen generated, ${SECS}s"
    fi
done

echo "== red (must violate, and violate the NAMED property) =="
echo "$RED" | while IFS=: read -r cfg kind want; do
    wanted "$cfg" || continue
    run "$cfg"
    if [ "$RC" -eq 0 ]; then
        echo "FAIL $cfg: rc=0 -- no counterexample; $want is unguarded"
        echo fail > "$TMP/failed"
    elif ! grep -q "$kind $want is violated" "$LOG"; then
        echo "FAIL $cfg: rc=$RC but not via $want -- got: $(grep 'Error:' "$LOG" | head -2 | tr '\n' ' ')"
        echo fail > "$TMP/failed"
    else
        echo "ok   $cfg: rc=$RC, $want violated as claimed, ${SECS}s"
    fi
    [ -n "${KEEP:-}" ] && cp "$LOG" "$KEEP/"
done

# A violation drops a <module>_TTrace_<epoch>.{tla,bin} pair beside the spec.
# They are gitignored, but quaestor's spec census counts files: sweep the ones
# THIS run made, and only those.
find . -maxdepth 1 -name 'handles_TTrace_*' -newer "$STAMP" -exec rm -f {} +

fail=0
[ -f "$TMP/failed" ] && fail=1
[ -f "$TMP/ran" ] || { echo "no cfg matches '$ONLY'"; exit 2; }
echo
if [ "$fail" -eq 0 ]; then echo "handles: ALL CFGS AS CLAIMED ($(wc -l < "$TMP/ran" | tr -d ' ') run)"; else echo "handles: FAILURES ABOVE"; fi
exit $fail
