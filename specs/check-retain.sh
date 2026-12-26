#!/bin/sh
# Verify every retain cfg reports the verdict its header claims.
#
# A CLEAN cfg explores the whole state space, so its distinct-state count is pinned: a
# change means the MODEL changed. A BUGGY cfg halts at the first violation, so it is
# judged on the exit status plus the NAME of the invariant that fired. A REACH cfg names
# a state the model must be able to get to, and is judged the same way: green there would
# mean the clean runs never saw it.
#
# What this cannot see: the memory order of retain.c (every step here is one action under
# the tree lock), a caller that forgets a step (each call site's own test), and a limit
# that is lowered below what an account keeps (the host model's).
set -u
cd "$(dirname "$0")"
export PATH="/opt/homebrew/opt/openjdk/bin:$PATH"
JAR=${TLA_JAR:-/tmp/tla2tools.jar}
JOBS=${TLC_JOBS:-3}
[ -f "$JAR" ] || { echo "no $JAR: docs/agent/SPEC-POLICY.md says where it comes from"; exit 1; }
# LOGS=<absolute path of a new directory> keeps every cfg's output there.
if [ -n "${LOGS:-}" ]; then
    TMP=$LOGS; mkdir "$TMP" || exit 1
else
    TMP=$(mktemp -d) || exit 1
    trap 'rm -rf "$TMP"' EXIT
fi

# cfg:expected distinct states ("-" = do not pin)
CLEAN="retain:130144
retain_unclaimed_fork_is_counted:78928
retain_limit:90670"

# cfg:the invariant that must be the one reported
RED="retain_buggy_refund_before_drop:NoUnchargedHolder
retain_buggy_dead_holder_keeps_claim:NoLeftover
retain_buggy_alias_charged_twice:OncePerAccount
retain_buggy_fork_from_zero:NoUnchargedHolder
retain_buggy_fork_from_zero_unpaired:Paired
retain_buggy_claim_in_object:NoUseAfterFree
retain_buggy_foot_only:NoUnchargedHolder
retain_buggy_member_no_ref:AccountsLive
retain_buggy_name_leak:UnitsFreed
retain_buggy_name_no_ref_unclaimed_fork:NoUseAfterFree
retain_name_no_ref:NoUseAfterFree
retain_buggy_install_unpaid:NoUnchargedHolder
retain_buggy_miss_keeps_claim:NoLeftover
retain_buggy_limit_at_foot:WithinLimit
retain_reach_refused:NeverRefused
retain_reach_pays_for_the_gone:NeverPaysForTheGone
retain_reach_settles_for_the_dead:NeverSettlesForTheDead
retain_reach_shares_under_one_parent:NeverSharesUnderOneParent"

# A cfg nobody judges is a cfg nobody runs.
for f in retain*.cfg; do
    printf '%s\n%s\n' "$CLEAN" "$RED" | grep -q "^${f%.cfg}:" || { echo "FAIL $f is in no list"; echo f > "$TMP/failed"; }
done

export JAR TMP
printf '%s\n%s\n' "$CLEAN" "$RED" | cut -d: -f1 | xargs -P "$JOBS" -n 1 sh -c '
    java -Xmx1g -XX:+UseSerialGC -cp "$JAR" tlc2.TLC -workers 1 -noGenerateSpecTE -metadir "$TMP/$1.meta" \
        -config "$1.cfg" retain.tla > "$TMP/$1.log" 2>&1
    echo $? > "$TMP/$1.rc"' _

fail() { echo "$1"; echo f > "$TMP/failed"; }
load() { LOG="$TMP/$1.log"; RC=$(cat "$TMP/$1.rc" 2>/dev/null || echo none)
         GOT=$(grep -o '[0-9]* distinct states found' "$LOG" | tail -1 | awk '{print $1}'); }

echo "== clean (must run to completion) =="
echo "$CLEAN" | while IFS=: read -r cfg want; do
    load "$cfg"
    if [ "$RC" != 0 ] || ! grep -q 'Model checking completed. No error has been found' "$LOG"; then
        fail "FAIL $cfg: rc=$RC (expected 0)"; sed -n '/Error/,+4p' "$LOG" | head -8
    elif [ "$want" != "-" ] && [ "$GOT" != "$want" ]; then
        fail "FAIL $cfg: $GOT distinct states, expected $want -- the model CHANGED"
    else
        echo "ok   $cfg: $GOT distinct states"
    fi
done

echo "== red (must violate, and violate the NAMED invariant) =="
echo "$RED" | while IFS=: read -r cfg want; do
    load "$cfg"
    if [ "$RC" = 0 ]; then
        fail "FAIL $cfg: rc=0 -- nothing fired; $want is unguarded"
    elif ! grep -q "Invariant $want is violated" "$LOG"; then
        fail "FAIL $cfg: rc=$RC but not via $want -- $(grep -m1 -E 'Error|Deadlock' "$LOG")"
    else
        echo "ok   $cfg: $want violated ($GOT distinct states)"
    fi
done

if [ -f "$TMP/failed" ]; then echo "retain: FAILURES ABOVE"; exit 1; fi
echo "retain: ALL CFGS AS CLAIMED"
