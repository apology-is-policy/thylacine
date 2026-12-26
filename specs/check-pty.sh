#!/bin/sh
# Verify that every pty, pty_stop, pty_stop_post, pty_stop_left and pty_stop_pair cfg
# reports the verdict its header claims.
#
# The shape is specs/check-hypha.sh's: a CLEAN cfg explores its whole state
# space and is pinned by its counts; a RED cfg is judged on the exit status
# plus the NAME of the property that fired.
#
# pty.tla is the data path of a terminal pair, pty_stop.tla who holds a stopped
# group, pty_stop_post.tla the decision to stop against a wait that changes its
# thread's mask and a disposition set back to the default, pty_stop_left.tla a stop
# left where it lies because a fatal note is let in beside it, pty_stop_pair.tla the
# two stop notes with a continue between them. The seven _reach_ cfgs are red on
# purpose and are no bugs: they prove that the clean ones reach a note taken back by
# its poster, one that a thread has taken first, one taken by the change of the
# disposition, a sleep with both notes let in, a look for others that finds one thread
# with both and one with the stop alone, and two stop notes taken at once, with a
# continue after one of them and with none.
#
# What this script CANNOT see: the park (debug_stop.tla); the orphan rule; a thread
# that has exited and is still on its Proc's list.
#
# Usage: check-pty.sh [cfg-substring | =cfg]   WORKERS=n (default auto)
set -u
cd "$(dirname "$0")"
export PATH="/opt/homebrew/opt/openjdk/bin:$PATH"
JAR=${TLA_JAR:-/tmp/tla2tools.jar}
ONLY=${1:-}
TMP=$(mktemp -d) || exit 1
trap 'rm -rf "$TMP"' EXIT
STAMP="$TMP/stamp"; : > "$STAMP"

# clean: cfg, expected distinct states, expected generated states ("-" = do not pin)
CLEAN="pty:1456:7409
pty_liveness:1456:7409
pty_stop:19:41
pty_stop_liveness:19:41
pty_stop_post:331084:1388001
pty_stop_left:609344:2395830
pty_stop_pair:134310:656080"

# red: cfg, kind as TLC reports it, the property that must be the one reported
RED="pty_buggy_double_stop:Invariant:StopCompatI39
pty_buggy_lost_teardown_byte:Invariant:RingConserved
pty_buggy_signal_also_byte:Invariant:SignalXorByte
pty_buggy_signal_wrong_pgrp:Invariant:SignalToFgOnly
pty_stop_buggy_double_stop:Invariant:StopCompatI39
pty_stop_buggy_death_blocked:Temporal:DeathWinsOverJobStop
pty_stop_post_buggy_ask_once:Invariant:NoStopSleptOver
pty_stop_post_buggy_ask_early:Invariant:NoStopSleptOver
pty_stop_post_buggy_stop_anyway:Invariant:OneStopForOneKey
pty_stop_post_buggy_look_blind:Invariant:NoStopSleptOver
pty_stop_post_buggy_one_look:Invariant:NoStopSleptOver
pty_stop_post_buggy_reread_blind:Invariant:NoStopSleptOver
pty_stop_post_reach_taken:Invariant:NeverTaken
pty_stop_post_reach_beaten:Invariant:NeverBeaten
pty_stop_post_reach_retaken:Invariant:NeverRetaken
pty_stop_left_buggy_commit:Invariant:ReadyAnswers
pty_stop_left_buggy_take_silent:Invariant:NoStopSleptOver
pty_stop_left_buggy_put_silent:Invariant:NoStopSleptOver
pty_stop_left_buggy_any_thread:Invariant:NoStopSleptOver
pty_stop_left_buggy_enter_blind:Invariant:NoStopSleptOver
pty_stop_left_buggy_mask_late:Invariant:NoStopSleptOver
pty_stop_left_reach_left:Invariant:NeverLeft
pty_stop_left_reach_split:Invariant:NeverSplit
pty_stop_pair_buggy_one_mark:Invariant:NoStaleStop
pty_stop_pair_buggy_first:Invariant:NoStopLost
pty_stop_pair_buggy_last:Invariant:SuspendFirst
pty_stop_pair_reach_both:Invariant:NeverBoth
pty_stop_pair_reach_half:Invariant:NeverHalf"

run() {  # $1 = cfg basename -> sets RC, LOG and SECS
    LOG="$TMP/$1.log"; t0=$(date +%s)
    case "$1" in pty_stop_post*) MOD=pty_stop_post;; pty_stop_left*) MOD=pty_stop_left;; pty_stop_pair*) MOD=pty_stop_pair;; pty_stop*) MOD=pty_stop;; *) MOD=pty;; esac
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

# A temporal violation names its property under SPEC-POLICY's v1.8.0; v1.7.4 says only
# "Temporal properties were violated.", which names the property only when the cfg
# checks that one and no other, so it is accepted from such a cfg alone.
cfg_properties() {  # $1 = cfg: each name after PROPERTY/PROPERTIES, same line or below
    awk '/^\\\*/{next} /^[A-Z]/{p=0}
         /^PROPERT(Y|IES)([ \t]|$)/{p=1; for (i = 2; i <= NF; i++) print $i; next}
         p{for (i = 1; i <= NF; i++) print $i}' "$1.cfg"
}
as_claimed() {  # $1 = cfg, $2 = kind, $3 = property
    grep -qE "$2 (property )?$3 (is|was) violated" "$LOG" && return 0
    [ "$2" = Temporal ] && grep -q 'Temporal properties were violated' "$LOG" || return 1
    [ "$(cfg_properties "$1")" = "$3" ]
}

echo "== red (must violate, and violate the NAMED property) =="
echo "$RED" | while IFS=: read -r cfg kind want; do
    wanted "$cfg" || continue
    run "$cfg"
    if [ "$RC" -eq 0 ]; then
        echo "FAIL $cfg: rc=0 -- no counterexample; $want is unguarded"
        echo fail > "$TMP/failed"
    elif ! as_claimed "$cfg" "$kind" "$want"; then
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
find . -maxdepth 1 -name 'pty*_TTrace_*' -newer "$STAMP" -exec rm -f {} +

fail=0
[ -f "$TMP/failed" ] && fail=1
[ -f "$TMP/ran" ] || { echo "no cfg matches '$ONLY'"; exit 2; }
echo
if [ "$fail" -eq 0 ]; then echo "pty: ALL CFGS AS CLAIMED ($(wc -l < "$TMP/ran" | tr -d ' ') run)"; else echo "pty: FAILURES ABOVE"; fi
exit $fail
