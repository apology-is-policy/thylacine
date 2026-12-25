#!/bin/sh
# Verify every send_room cfg reports the verdict its header claims.
#
# The shape is specs/check-tag-pool.sh's: a CLEAN cfg explores the whole state
# space, so its distinct-state count is a deterministic fingerprint (a change means
# the MODEL changed); a BUGGY cfg is judged on its verdict -- the exit status plus
# the NAME of the property that fired. Every run is `-workers 1 -lncheck final`, so
# each count is the one specs/SPEC-TO-CODE.md records. JOBS of them run side by side
# (2 unless set; each is one core and a heap of its own: JAVA_TOOL_OPTIONS=-Xmx900m).
#
# What this script CANNOT see: the model counts tags rather than naming them, has
# no fid slots and no memory (what a thread gives back with no reply is a tag here,
# a slot in the code), and takes a waiter that finds room again and again to send in
# the end. send_room_tight documents a bound that is accepted (ARCH 21.13
# part 7), not a bug.
set -u
cd "$(dirname "$0")"
export PATH="/opt/homebrew/opt/openjdk/bin:$PATH"
JAR=${TLA_JAR:-/tmp/tla2tools.jar}
TMP=$(mktemp -d) || exit 1
trap 'rm -rf "$TMP"' EXIT

# clean: cfg, expected distinct states ("-" = do not pin)
CLEAN="send_room:170671
send_room_relay:155719
send_room_torn:103526
send_room_flush:29736
send_room_torn_flush:35767
send_room_given_back:107522
send_room_tight_ends:110357"

# buggy: cfg, invariant that must be the one reported, distinct states at the
# halt (deterministic under -workers 1; "-" = do not pin)
BUGGY="send_room_buggy_ask_apart:PushFits:1321"

# temporal: cfg, the property that must be the one reported, expected distinct
# states ("-" = do not pin)
TEMPORAL="send_room_tight:SyncProgress:28299
send_room_buggy_reply_only:SyncProgress:6638
send_room_buggy_pump_blocks:SyncProgress:6622
send_room_buggy_to_the_end:SyncProgress:7443
send_room_buggy_reader_deaf:SyncProgress:7520
send_room_buggy_flush_deaf:FlushProgress:30384"

# All of them first; the verdicts below read what each left. No trace specs: their
# names have a resolution of one second, which runs side by side would share.
export JAR TMP
printf '%s\n' "$CLEAN" "$BUGGY" "$TEMPORAL" | cut -d: -f1 | xargs -n 1 -P "${JOBS:-2}" sh -c '
    java -cp "$JAR" tlc2.TLC -workers 1 -deadlock -noGenerateSpecTE -lncheck final \
        -metadir "$TMP/$1.meta" -config "$1.cfg" send_room.tla > "$TMP/$1.log" 2>&1
    echo $? > "$TMP/$1.rc"' sh

run() {  # $1 = cfg basename -> sets RC, LOG and GOT (distinct states)
    LOG="$TMP/$1.log"
    RC=$(cat "$TMP/$1.rc" 2>/dev/null || echo 127)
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

echo "== buggy (must violate, and violate the NAMED invariant) =="
echo "$BUGGY" | while IFS=: read -r cfg want count; do
    run "$cfg"
    if [ "$RC" -eq 0 ]; then
        fail "FAIL $cfg: rc=0 -- the counterexample did NOT fire; $want is unguarded"
    elif ! grep -q "Invariant $want is violated" "$LOG"; then
        fail "FAIL $cfg: rc=$RC but not via $want -- got: $(grep -o -E '(Invariant|property) [A-Za-z]* (is|was) violated' "$LOG" | head -1)"
    elif [ "$count" != "-" ] && [ "$GOT" != "$count" ]; then
        fail "FAIL $cfg: $GOT distinct states at the halt, expected $count -- the model CHANGED"
    else
        echo "ok   $cfg: rc=$RC, $want violated as claimed ($GOT distinct states)"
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

status=0
[ -f "$TMP/failed" ] && status=1
echo
if [ "$status" -eq 0 ]; then echo "send_room: ALL CFGS AS CLAIMED"; else echo "send_room: FAILURES ABOVE"; fi
exit $status
