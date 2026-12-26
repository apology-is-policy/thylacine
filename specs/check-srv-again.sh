#!/bin/sh
# Verify every srv_again cfg reports the verdict its header claims.
#
# The shape is specs/check-hypha.sh's: a CLEAN cfg explores its whole state space
# and is pinned by its counts; a RED cfg is judged on the exit status plus the NAME
# of the property that fired.
#
# srv_again also proves that every path ends (Ends); srv_again_four, with one walker
# more, is safety alone: its liveness graph takes minutes.
#
# What this script CANNOT see, said so the green reads no larger: the replacement in
# the mount table and its cycle check (kernel/territory.c; a replacement is an unmount
# and a mount under one lock, territory.tla's two actions); how long a record lives;
# look-then-sleep is one step (scheduler.tla, poll.tla).
#
# Usage: check-srv-again.sh [cfg-substring | =cfg]   WORKERS=n (default auto)
set -u
cd "$(dirname "$0")"
export PATH="/opt/homebrew/opt/openjdk/bin:$PATH"
JAR=${TLA_JAR:-/tmp/tla2tools.jar}
ONLY=${1:-}
TMP=$(mktemp -d) || exit 1
trap 'rm -rf "$TMP"' EXIT
STAMP="$TMP/stamp"; : > "$STAMP"

# clean: cfg, expected distinct states, expected generated states ("-" = do not pin)
CLEAN="srv_again:243583:982024
srv_again_four:1695211:6853139"

# red: cfg, kind as TLC reports it, the property that must be the one reported
RED="srv_again_buggy_two:Invariant:AtMostOne
srv_again_buggy_no_life:Invariant:GivenAlive
srv_again_buggy_busy_leak:Invariant:BusyIsSomebody
srv_again_buggy_kill_no_wake:Invariant:WaitHasSomebody
srv_again_buggy_no_wake:Invariant:WaitHasSomebody
srv_again_buggy_hand_all:Invariant:Honest
srv_again_buggy_hand_none:Invariant:OneLine
srv_again_buggy_stop_refuses:Invariant:Honest
srv_again_buggy_stop_holds:Temporal:Ends"

run() {  # $1 = cfg basename -> sets RC, LOG and SECS
    LOG="$TMP/$1.log"; t0=$(date +%s)
    java ${JAVA_OPTS:-} -cp "$JAR" tlc2.TLC -workers "${WORKERS:-auto}" -deadlock \
        -metadir "$TMP/$1.meta" -config "$1.cfg" srv_again.tla > "$LOG" 2>&1
    RC=$?; SECS=$(($(date +%s) - t0)); echo x >> "$TMP/ran"
}
# TLC 2.19 names a violated invariant, but of a property says only that one was; a cfg
# whose verdict is a property therefore lists that one alone.
fired() {
    [ "$1" = Temporal ] || { grep -q "$1 $2 is violated" "$LOG"; return; }
    grep -q "Temporal property $2 was violated" "$LOG" && return 0
    grep -q "Temporal properties were violated" "$LOG" && [ "$(grep -c '^PROPERTY' "$cfg.cfg")" -eq 1 ] &&
        grep -q "^PROPERTY $2\$" "$cfg.cfg"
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
    elif ! fired "$kind" "$want"; then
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
find . -maxdepth 1 -name 'srv_again_TTrace_*' -newer "$STAMP" -exec rm -f {} +

fail=0
[ -f "$TMP/failed" ] && fail=1
[ -f "$TMP/ran" ] || { echo "no cfg matches '$ONLY'"; exit 2; }
echo
if [ "$fail" -eq 0 ]; then echo "srv_again: ALL CFGS AS CLAIMED ($(wc -l < "$TMP/ran" | tr -d ' ') run)"; else echo "srv_again: FAILURES ABOVE"; fi
exit $fail
