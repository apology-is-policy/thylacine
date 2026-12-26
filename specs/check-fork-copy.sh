#!/bin/sh
# Verify every fork_copy cfg reports the verdict its header claims.
#
# The shape is specs/check-cow.sh's: a CLEAN cfg explores the whole state space, so its
# distinct-state count is a deterministic fingerprint; a BUGGY cfg halts at the first
# violation and is judged by its exit status plus the NAME of the invariant that fired; a
# TEMPORAL one is a hang, so its safety must hold and the named property must fail.
#
# A cfg that this script does not name is an error: it would be a model that nobody runs.
set -u
cd "$(dirname "$0")"
export PATH="/opt/homebrew/opt/openjdk/bin:$PATH"
JAR=${TLA_JAR:-/tmp/tla2tools.jar}
TMP=$(mktemp -d) || exit 1
trap 'rm -rf "$TMP"' EXIT
STAMP="$TMP/stamp"; : > "$STAMP"

# clean: cfg, expected distinct states ("-" = do not pin)
CLEAN="fork_copy:661377
fork_copy_three:1328436"

# buggy: cfg, invariant that must be the one reported
BUGGY="fork_copy_buggy_fault_goes_on:ChildIsAlone
fork_copy_buggy_change_goes_on:CopyIsTheEnd
fork_copy_buggy_exit_uncounted:ChildIsAlone
fork_copy_buggy_leaf_stays:ChildIsAlone
fork_copy_buggy_flag_late:ChildIsAlone
fork_copy_buggy_fail_flags:FlagHasAFork
fork_copy_buggy_forks_first:WaitsOnce"

# temporal: cfg, the property that must be the one reported, expected distinct states
TEMPORAL="fork_copy_buggy_late_register:WaitersGoOn:315
fork_copy_buggy_fail_stays_shut:WaitersGoOn:186
fork_copy_buggy_stopped_holds:ForksGoOn:3702
fork_copy_buggy_last_is_silent:ForksGoOn:3800"

for f in fork_copy*.cfg; do
    printf '%s\n' "$CLEAN" "$BUGGY" "$TEMPORAL" | grep -q "^${f%.cfg}:" ||
        { echo "FAIL $f: this script does not name it"; echo fail > "$TMP/failed"; }
done

# Every temporal run is `-lncheck final`: liveness is judged once the whole
# space is explored. Without it TLC checks liveness at TIME-triggered points
# mid-run and stops at the first violation, so the count depended on how fast
# the host ran (measured 2026-10-06: 32796 vs 32868 on two quiet runs of
# loom_role_buggy_no_role_hook; 28333 under load). A pin needs a fixed count.
run() {  # $1 = cfg basename -> sets RC and LOG
    LOG="$TMP/$1.log"
    java -cp "$JAR" tlc2.TLC -workers auto -deadlock -lncheck final -metadir "$TMP/$1.meta" \
        -config "$1.cfg" fork_copy.tla > "$LOG" 2>&1
    RC=$?; [ -n "${KEEP:-}" ] && cp "$LOG" "$KEEP/"
}

echo "== clean (must run to completion) =="
echo "$CLEAN" | while IFS=: read -r cfg want; do
    run "$cfg"
    got=$(grep -o '[0-9]* distinct states found' "$LOG" | tail -1 | awk '{print $1}')
    if [ "$RC" -ne 0 ]; then
        echo "FAIL $cfg: rc=$RC (expected 0)"; sed -n '/Error/,+4p' "$LOG" | head -8
        echo fail > "$TMP/failed"
    elif [ "$want" != "-" ] && [ "$got" != "$want" ]; then
        echo "FAIL $cfg: $got distinct states, expected $want -- the model CHANGED"
        echo fail > "$TMP/failed"
    else
        echo "ok   $cfg: rc=0, $got distinct states"
    fi
done

echo "== buggy (must violate, and violate the NAMED invariant) =="
echo "$BUGGY" | while IFS=: read -r cfg want; do
    run "$cfg"
    if [ "$RC" -eq 0 ]; then
        echo "FAIL $cfg: rc=0 -- the counterexample did NOT fire; $want is unguarded"
        echo fail > "$TMP/failed"
    elif ! grep -q "Invariant $want is violated" "$LOG"; then
        echo "FAIL $cfg: rc=$RC but not via $want -- got: $(grep -o 'Invariant [A-Za-z]* is violated' "$LOG" | head -1)"
        echo fail > "$TMP/failed"
    else
        echo "ok   $cfg: rc=$RC, $want violated as claimed"
    fi
done

# A temporal violation names its property under the documented TLC (SPEC-POLICY's
# v1.8.0); 2.19 (Aug 2024) says only "Temporal properties were violated.", which
# names the property only when the cfg checks that one and no other, so it is
# accepted from such a cfg alone.
cfg_properties() {  # $1 = cfg: each name after PROPERTY/PROPERTIES, same line or below
    awk '/^\\\*/{next} /^[A-Z]/{p=0}
         /^PROPERT(Y|IES)([ \t]|$)/{p=1; for (i = 2; i <= NF; i++) print $i; next}
         p{for (i = 1; i <= NF; i++) print $i}' "$1.cfg"
}
temporal_as_claimed() {  # $1 = cfg, $2 = property
    grep -q "Temporal property $2 was violated" "$LOG" && return 0
    grep -q 'Temporal properties were violated' "$LOG" || return 1
    [ "$(cfg_properties "$1")" = "$2" ]
}

echo "== temporal (Safety intact; the liveness property must fail) =="
echo "$TEMPORAL" | while IFS=: read -r cfg prop want; do
    run "$cfg"
    got=$(grep -o '[0-9]* distinct states found' "$LOG" | tail -1 | awk '{print $1}')
    if grep -q "Invariant [A-Za-z]* is violated" "$LOG"; then
        echo "FAIL $cfg: a SAFETY invariant fired -- this cfg documents a hang, not an unsafe state"
        echo fail > "$TMP/failed"
    elif ! temporal_as_claimed "$cfg" "$prop"; then
        echo "FAIL $cfg: rc=$RC, $prop not reported violated -- got: $(grep -oE 'Temporal propert[a-z]* [A-Za-z ]*violated' "$LOG" | head -1)"
        echo fail > "$TMP/failed"
    elif [ "$want" != "-" ] && [ "$got" != "$want" ]; then
        echo "FAIL $cfg: $got distinct states, expected $want -- the model CHANGED"
        echo fail > "$TMP/failed"
    else
        echo "ok   $cfg: rc=$RC, $prop violated as claimed, $got distinct states"
    fi
done

# A violation drops a <module>_TTrace_<epoch>.{tla,bin} pair beside the spec.
# They are gitignored, but quaestor's spec census counts files: sweep the ones
# THIS run made, and only those.
find . -maxdepth 1 -name 'fork_copy_TTrace_*' -newer "$STAMP" -exec rm -f {} +

fail=0
[ -f "$TMP/failed" ] && fail=1
echo
if [ "$fail" -eq 0 ]; then echo "fork_copy: ALL CFGS AS CLAIMED"; else echo "fork_copy: FAILURES ABOVE"; fi
exit $fail
