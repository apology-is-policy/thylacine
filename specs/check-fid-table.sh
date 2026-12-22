#!/bin/sh
# Verify every fid_table cfg reports the verdict its header claims.
#
# The shape is specs/check-tag-pool.sh's: a CLEAN cfg explores the whole state
# space, so its distinct-state count is a deterministic fingerprint (a change
# means the MODEL changed); a BUGGY cfg is judged on its verdict -- the exit
# status plus the NAME of the property that fired. Every run is `-workers 1
# -lncheck final`, so each count is the one specs/SPEC-TO-CODE.md records.
#
# What this script CANNOT see, said so the green reads no larger: the model
# counts slots rather than naming fids (9p_client.tla owns fid identity, and
# the recycled fid numbers), leaves the per-Proc share outside (it refuses
# before the table is read), takes the closer to send what is queued to it, takes
# the server to answer every walk, clunk and sync op, and leaves the tags a
# request also needs to the tag pool's model; the kernel tests
# 9p_client.full_fid_* hold the code to it.
set -u
cd "$(dirname "$0")"
export PATH="/opt/homebrew/opt/openjdk/bin:$PATH"
JAR=${TLA_JAR:-/tmp/tla2tools.jar}
TMP=$(mktemp -d) || exit 1
trap 'rm -rf "$TMP"' EXIT
STAMP="$TMP/stamp"; : > "$STAMP"

# clean: cfg, expected distinct states ("-" = do not pin)
CLEAN="fid_table:6351
fid_table_reserve:4765"

# temporal: cfg, the property that must be the one reported, expected distinct
# states ("-" = do not pin)
TEMPORAL="fid_table_buggy_refuse_at_once:WalkProgress:6358
fid_table_buggy_wait_no_read:WalkProgress:4797
fid_table_buggy_pump_staged:WalkProgress:7015
fid_table_buggy_wait_on_tcb:WalkProgress:6917"

# safety: cfg, the invariant or action property that must be the one reported,
# expected distinct states ("-" = do not pin). A safety violation stops the run
# at its first bad state, so its count is the states explored until then.
SAFETY="fid_table_buggy_enomem_while_owed:Truthful:34
fid_table_buggy_no_reclaim:Truthful:227
fid_table_buggy_no_reserve:ReserveHolds:71"

run() {  # $1 = cfg basename -> sets RC, LOG and GOT (distinct states)
    LOG="$TMP/$1.log"
    java -cp "$JAR" tlc2.TLC -workers 1 -deadlock -lncheck final -metadir "$TMP/$1.meta" \
        -config "$1.cfg" fid_table.tla > "$LOG" 2>&1
    RC=$?
    GOT=$(grep -o '[0-9]* distinct states found' "$LOG" | tail -1 | awk '{print $1}')
    [ -n "${KEEP_LOGS:-}" ] && cp "$LOG" "$KEEP_LOGS/"
}

fail() { echo "$1"; echo fail > "$TMP/failed"; }

echo "== clean (must run to completion) =="
echo "$CLEAN" | while IFS=: read -r cfg want; do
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

echo "== temporal (the liveness property must fail) =="
echo "$TEMPORAL" | while IFS=: read -r cfg prop want; do
    run "$cfg"
    if grep -q "Invariant [A-Za-z]* is violated" "$LOG"; then
        fail "FAIL $cfg: a SAFETY invariant fired -- this cfg documents a hang, not an unsafe state"
    elif ! temporal_as_claimed "$cfg" "$prop"; then
        fail "FAIL $cfg: rc=$RC, $prop not reported violated -- got: $(grep -oE 'Temporal propert[a-z]* [A-Za-z ]*violated' "$LOG" | head -1)"
    elif [ "$want" != "-" ] && [ "$GOT" != "$want" ]; then
        fail "FAIL $cfg: $GOT distinct states, expected $want -- the model CHANGED"
    else
        echo "ok   $cfg: rc=$RC, $prop violated as claimed, $GOT distinct states"
    fi
done

echo "== safety (the named invariant or action property must fail) =="
echo "$SAFETY" | while IFS=: read -r cfg prop want; do
    run "$cfg"
    if ! grep -qE "(Invariant|Action property) $prop is violated" "$LOG"; then
        fail "FAIL $cfg: rc=$RC, $prop not reported violated -- got: $(grep -oE '(Invariant|Action property) [A-Za-z]* is violated' "$LOG" | head -1)"
    elif [ "$want" != "-" ] && [ "$GOT" != "$want" ]; then
        fail "FAIL $cfg: $GOT distinct states, expected $want -- the model CHANGED"
    else
        echo "ok   $cfg: rc=$RC, $prop violated as claimed, $GOT distinct states"
    fi
done

# A violation drops a <module>_TTrace_<epoch>.{tla,bin} pair beside the spec.
# They are gitignored, but quaestor's spec census counts files: sweep the ones
# THIS run made, and only those.
find . -maxdepth 1 -name 'fid_table_TTrace_*' -newer "$STAMP" -exec rm -f {} +

status=0
[ -f "$TMP/failed" ] && status=1
echo
if [ "$status" -eq 0 ]; then echo "fid_table: ALL CFGS AS CLAIMED"; else echo "fid_table: FAILURES ABOVE"; fi
exit $status
