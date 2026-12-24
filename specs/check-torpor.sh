#!/bin/sh
# Verify every torpor and torpor_key cfg reports the verdict its header claims.
#
# The shape is specs/check-hypha.sh's: a CLEAN cfg explores its whole state
# space and is pinned by its counts; a RED cfg is judged on the exit status
# plus the NAME of the property that fired.
#
# torpor.tla is the wake and the life of a waiter's record, in one bucket.
# torpor_key.tla is what brings a wait and a wake to one bucket: the key, over
# memory that spaces map at different addresses and that comes and goes.
# torpor_key_reused is red on purpose and is no bug: it proves that the clean
# cfg reaches a sleeper whose memory is gone and whose address holds another.
#
# What this script CANNOT see: the hash; a key computed from a mapping that a
# peer replaces before the word is read (torpor.word_replaced_under_the_wait);
# the death walk (death_wake.tla).
#
# Usage: check-torpor.sh [cfg-substring | =cfg]   WORKERS=n (default auto)
set -u
cd "$(dirname "$0")"
export PATH="/opt/homebrew/opt/openjdk/bin:$PATH"
JAR=${TLA_JAR:-/tmp/tla2tools.jar}
ONLY=${1:-}
TMP=$(mktemp -d) || exit 1
trap 'rm -rf "$TMP"' EXIT
STAMP="$TMP/stamp"; : > "$STAMP"

# clean: cfg, expected distinct states, expected generated states ("-" = do not pin)
CLEAN="torpor:533564:1613491
torpor_broadcast:880388:2654485
torpor_key:1817366:16561837"

# red: cfg, kind as TLC reports it, the property that must be the one reported
RED="torpor_buggy_no_wait:Invariant:NoUseAfterFree
torpor_buggy_lifo:Invariant:OldestFirst
torpor_buggy_count_any:Invariant:CountHonest
torpor_buggy_eintr_any:Invariant:CountHonest
torpor_buggy_unlocked_check:Invariant:NoLostWake
torpor_buggy_stop_at_mark:Invariant:NoStranded
torpor_buggy_unlocked_mark:Invariant:MarkedSleeperIsHeld
torpor_key_reused:Invariant:NeverReused
torpor_key_buggy_space:Invariant:KeyIsTheWord
torpor_key_buggy_no_offset:Invariant:KeyIsTheWord
torpor_key_buggy_addr:Invariant:KeyIsTheWord
torpor_key_buggy_hold:Invariant:Counted"

run() {  # $1 = cfg basename -> sets RC, LOG and SECS
    LOG="$TMP/$1.log"; t0=$(date +%s)
    case "$1" in torpor_key*) MOD=torpor_key;; *) MOD=torpor;; esac
    java ${JAVA_OPTS:-} -cp "$JAR" tlc2.TLC -workers "${WORKERS:-auto}" -deadlock \
        -metadir "$TMP/$1.meta" -config "$1.cfg" "$MOD.tla" > "$LOG" 2>&1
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
find . -maxdepth 1 -name 'torpor*_TTrace_*' -newer "$STAMP" -exec rm -f {} +

fail=0
[ -f "$TMP/failed" ] && fail=1
[ -f "$TMP/ran" ] || { echo "no cfg matches '$ONLY'"; exit 2; }
echo
if [ "$fail" -eq 0 ]; then echo "torpor: ALL CFGS AS CLAIMED ($(wc -l < "$TMP/ran" | tr -d ' ') run)"; else echo "torpor: FAILURES ABOVE"; fi
exit $fail
