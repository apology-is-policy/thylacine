#!/bin/sh
# Verify every hypha cfg reports the verdict its header claims.
#
# The shape is specs/check-mycelium.sh's: a CLEAN cfg explores its whole state
# space and is pinned by its counts; a RED cfg is judged on the exit status
# plus the NAME of the property that fired.
#
# hypha_mixed is red on purpose and is no bug: it proves that the clean cfgs
# reach the state this model is for, a writer asleep on a large message while
# a smaller one has room.
#
# What this script CANNOT see, said so the green reads no larger: one
# direction only, so not two processes that both block in a write; look-then-
# sleep is one step (scheduler.tla, poll.tla); a death that fails to reach a
# sleeper (death_wake.tla); no fairness between large and small messages.
#
# Usage: check-hypha.sh [cfg-substring | =cfg]   WORKERS=n (default auto)
set -u
cd "$(dirname "$0")"
export PATH="/opt/homebrew/opt/openjdk/bin:$PATH"
JAR=${TLA_JAR:-/tmp/tla2tools.jar}
ONLY=${1:-}
TMP=$(mktemp -d) || exit 1
trap 'rm -rf "$TMP"' EXIT
STAMP="$TMP/stamp"; : > "$STAMP"

# clean: cfg, expected distinct states, expected generated states ("-" = do not pin)
CLEAN="hypha:13158:141475
hypha_wide:925931:11175727"

# red: cfg, kind as TLC reports it, the property that must be the one reported
RED="hypha_mixed:Invariant:NeverMixed
hypha_buggy_wake_one_writer:Invariant:NoStuckWriter
hypha_buggy_short_read_no_wake:Invariant:NoStuckWriter
hypha_buggy_write_no_wake:Invariant:NoStuckReader
hypha_buggy_reader_close_no_wake:Invariant:NoStuckWriter
hypha_buggy_reader_close_no_wake_poll:Invariant:NoStuckPoller
hypha_buggy_writer_close_no_wake:Invariant:NoStuckReader
hypha_buggy_shut_no_wake:Invariant:NoStuckReader
hypha_buggy_shut_no_wake_writer:Invariant:NoStuckWriter
hypha_buggy_no_recheck:Invariant:WithinQueue
hypha_buggy_partial_write:Action property:WholeOrNothing
hypha_buggy_read_joins:Action property:OneMessagePerRead
hypha_buggy_read_cuts:Action property:OneMessagePerRead
hypha_buggy_eof_early:Action property:ZeroIsTheEnd"

run() {  # $1 = cfg basename -> sets RC, LOG and SECS
    LOG="$TMP/$1.log"; t0=$(date +%s)
    java ${JAVA_OPTS:-} -cp "$JAR" tlc2.TLC -workers "${WORKERS:-auto}" -deadlock \
        -metadir "$TMP/$1.meta" -config "$1.cfg" hypha.tla > "$LOG" 2>&1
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
find . -maxdepth 1 -name 'hypha_TTrace_*' -newer "$STAMP" -exec rm -f {} +

fail=0
[ -f "$TMP/failed" ] && fail=1
[ -f "$TMP/ran" ] || { echo "no cfg matches '$ONLY'"; exit 2; }
echo
if [ "$fail" -eq 0 ]; then echo "hypha: ALL CFGS AS CLAIMED ($(wc -l < "$TMP/ran" | tr -d ' ') run)"; else echo "hypha: FAILURES ABOVE"; fi
exit $fail
