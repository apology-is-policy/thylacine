#!/bin/sh
# Verify every mycelium cfg reports the verdict its header claims.
#
# The shape is specs/check-payer.sh's: a CLEAN cfg explores its whole state
# space, so its distinct- and generated-state counts are a fingerprint (a
# change means the MODEL or an ACTION changed); a RED cfg halts at the first
# violation and is judged on the exit status plus the NAME of the property
# that fired. A red cfg lists the laws that must hold ahead of that one, so a
# report naming another law fails here.
#
# mycelium_loops_form is red on purpose and is no bug: it proves that, under
# mycelium.cfg's constants, two processes do offer two hyphae into
# each other, so that cfg's NoLeak was not held by never making a loop.
#
# What this script CANNOT see, said so the green reads no larger: two
# processes, at most two hyphae and one waterhole; a claim and an exit are one
# step each, so no race inside them; no queue of messages (specs/hypha.tla);
# and nothing about kinds, sizes, the count of 1024 or how deep a release goes.
#
# Usage: check-mycelium.sh [cfg-substring | =cfg]   WORKERS=n (default auto)
set -u
cd "$(dirname "$0")"
export PATH="/opt/homebrew/opt/openjdk/bin:$PATH"
JAR=${TLA_JAR:-/tmp/tla2tools.jar}
ONLY=${1:-}
TMP=$(mktemp -d) || exit 1
trap 'rm -rf "$TMP"' EXIT
STAMP="$TMP/stamp"; : > "$STAMP"

# clean: cfg, expected distinct states, expected generated states ("-" = do not pin)
CLEAN="mycelium:406955:11749551
mycelium_limit:17530:359606
mycelium_rights:377169:13882061
mycelium_group:108206:2169920
mycelium_loop_rule_only:80629:1686797"

# red: cfg, kind as TLC reports it, the property that must be the one reported
RED="mycelium_loops_form:Invariant:NeverLooped
mycelium_buggy_no_rules:Invariant:NoLeak
mycelium_buggy_loop_rule_only_unpaid:Invariant:Paid
mycelium_buggy_offer_uncounted:Invariant:WithinLimit
mycelium_buggy_claim_unchecked:Invariant:WithinLimit
mycelium_buggy_close_keeps_offers:Invariant:OffersHaveReceiver
mycelium_buggy_claim_elevates:Action property:RightsOnlyShrink
mycelium_buggy_claim_from_anywhere:Action property:CrossesOnlyByRule
mycelium_buggy_no_transfer_right:Action property:OffersCarryTransfer
mycelium_buggy_claim_partial:Action property:GroupsStayWhole"

run() {  # $1 = cfg basename -> sets RC, LOG and SECS
    LOG="$TMP/$1.log"; t0=$(date +%s)
    java ${JAVA_OPTS:-} -cp "$JAR" tlc2.TLC -workers "${WORKERS:-auto}" -deadlock \
        -metadir "$TMP/$1.meta" -config "$1.cfg" mycelium.tla > "$LOG" 2>&1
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
find . -maxdepth 1 -name 'mycelium_TTrace_*' -newer "$STAMP" -exec rm -f {} +

fail=0
[ -f "$TMP/failed" ] && fail=1
[ -f "$TMP/ran" ] || { echo "no cfg matches '$ONLY'"; exit 2; }
echo
if [ "$fail" -eq 0 ]; then echo "mycelium: ALL CFGS AS CLAIMED ($(wc -l < "$TMP/ran" | tr -d ' ') run)"; else echo "mycelium: FAILURES ABOVE"; fi
exit $fail
