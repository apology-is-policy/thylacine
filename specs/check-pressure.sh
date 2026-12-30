#!/bin/sh
# Verify every pressure and pool_counts cfg reports the verdict its header claims: who is told
# of a level, and what the pool's two counts say.
#
# The shape is specs/check-thread-reap.sh's: a CLEAN cfg explores the whole state
# space, so its distinct-state count is a deterministic fingerprint (a change means
# the MODEL changed); a RED cfg halts at the first violation, so it is judged on its
# verdict -- the exit status plus the NAME of what fired. The two *_reached are red on
# purpose: they show that the state the invariants speak of is reached.
#
# usage: check-pressure.sh [clean|buggy [<cfg>]] -- no cfg depends on another, so they can
# run side by side; without an argument all run.
set -u
cd "$(dirname "$0")"
export PATH="/opt/homebrew/opt/openjdk/bin:$PATH"
JAR=${TLA_JAR:-/tmp/tla2tools.jar}
TMP=$(mktemp -d) || exit 1
trap 'rm -rf "$TMP"' EXIT
STAMP="$TMP/stamp"; : > "$STAMP"

# clean: cfg, expected distinct states ("-" = do not pin)
CLEAN="pressure:3393219
pressure_beside:2154388
pressure_levels:3798612
pressure_spare:41357217
pool_counts:652"

# red: cfg, invariant that must be the one reported ("~Name" = a temporal
# property, which TLC reports in its own words)
BUGGY="pressure_reached:Reached
pressure_one_look_buggy:NothingMissed
pressure_clears_late_buggy:NothingMissed
pressure_looks_first_buggy:NothingMissed
pressure_quiet_judge_buggy:NothingMissed
pressure_blind_clear_buggy:NothingMissed
pressure_tells_first_buggy:NothingMissed
pressure_no_due_buggy:NothingMissed
pressure_spare_quiet_buggy:NothingMissed
pressure_reads_first_buggy:NothingMissed
pool_counts_reached:Reached
pool_counts_reached_no:ReachedNo
pool_counts_refused_buggy:NotRefused
pool_counts_look_buggy:NoMoreThanThereIs"

fail() { echo "$1"; echo fail > "$TMP/failed"; }

# A cfg without a line here would pass by never running.
for f in pressure*.cfg pool_counts*.cfg; do
    printf '%s\n%s\n' "$CLEAN" "$BUGGY" | grep -q "^${f%.cfg}:" || fail "FAIL ${f%.cfg}: a cfg this script does not judge"
done

case "${1:-all}" in
    all) ;;
    clean) BUGGY="" ;;
    buggy) CLEAN="" ;;
    *) echo "usage: $0 [clean|buggy [<cfg>]]" >&2; exit 2 ;;
esac
if [ -n "${2:-}" ]; then
    CLEAN=$(printf '%s\n' "$CLEAN" | grep "^$2:")
    BUGGY=$(printf '%s\n' "$BUGGY" | grep "^$2:")
    [ -n "$CLEAN$BUGGY" ] || { echo "no such $1 cfg: $2" >&2; exit 2; }
fi

run() {  # $1 = cfg basename -> sets RC, LOG and GOT (distinct states)
    LOG="$TMP/$1.log"
    case "$1" in pool_counts*) SPEC=pool_counts.tla ;; *) SPEC=pressure.tla ;; esac
    java -cp "$JAR" tlc2.TLC -workers 1 -deadlock -lncheck final -metadir "$TMP/$1.meta" \
        -config "$1.cfg" "$SPEC" > "$LOG" 2>&1
    RC=$?
    GOT=$(grep -o '[0-9]* distinct states found' "$LOG" | tail -1 | awk '{print $1}')
}

echo "== clean (must run to completion) =="
echo "$CLEAN" | while IFS=: read -r cfg want; do
    [ -n "$cfg" ] || continue
    run "$cfg"
    if [ "$RC" -ne 0 ]; then
        fail "FAIL $cfg: rc=$RC (expected 0)"; sed -n '/Error/,+4p' "$LOG" | head -8
    elif [ "$want" != "-" ] && [ "$GOT" != "$want" ]; then
        fail "FAIL $cfg: $GOT distinct states, expected $want -- the model CHANGED"
    else
        echo "ok   $cfg: rc=0, $GOT distinct states"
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

echo "== red (must violate, and violate the NAMED invariant) =="
echo "$BUGGY" | while IFS=: read -r cfg want; do
    [ -n "$cfg" ] || continue
    run "$cfg"
    if [ "$RC" -eq 0 ]; then
        fail "FAIL $cfg: rc=0 -- the counterexample did NOT fire; $want is unguarded"
    elif [ "${want#\~}" != "$want" ]; then
        if temporal_as_claimed "$cfg" "${want#\~}"; then
            echo "ok   $cfg: rc=$RC, ${want#\~} violated as claimed ($GOT distinct states)"
        else
            fail "FAIL $cfg: rc=$RC but no temporal violation -- got: $(grep -m1 -E 'Error|violated' "$LOG")"
        fi
    elif ! grep -q "Invariant $want is violated" "$LOG"; then
        fail "FAIL $cfg: rc=$RC but not via $want -- got: $(grep -o -E '(Invariant|property) [A-Za-z]* (is|was) violated' "$LOG" | head -1)"
    else
        echo "ok   $cfg: rc=$RC, $want violated as claimed ($GOT distinct states)"
    fi
done

# A violation drops a <module>_TTrace_<epoch>.{tla,bin} pair beside the spec.
# They are gitignored, but quaestor's spec census counts files: sweep the ones
# THIS run made, and only those.
find . -maxdepth 1 \( -name 'pressure_TTrace_*' -o -name 'pool_counts_TTrace_*' \) -newer "$STAMP" -exec rm -f {} +

status=0
[ -f "$TMP/failed" ] && status=1
echo
if [ "$status" -eq 0 ]; then echo "pressure: ALL CFGS AS CLAIMED"; else echo "pressure: FAILURES ABOVE"; fi
exit $status
