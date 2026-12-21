#!/bin/sh
# Verify every 9p_client cfg reports the verdict its header claims.
#
# The shape is specs/check-fid-table.sh's: the CLEAN cfg explores the whole state
# space, so its distinct-state count is a deterministic fingerprint (a change
# means the MODEL changed); a BUGGY cfg is judged on the NAME of the invariant
# that fired. Every run is `-workers 1`, so each count is the one
# specs/SPEC-TO-CODE.md records.
#
# What this script CANNOT see, said so the green reads no larger: the model has no
# reader and no liveness (tag_pool.tla and fid_table.tla own the waits), counts no
# slots, collapses every op but a walk and a clunk to one kind, and takes a walk to
# name one component; the kernel tests 9p_session.*, 9p_client.* and
# 9p_fid_table.reuse_after_release and flushed_walk_holds_slot hold the code to it.
set -u
cd "$(dirname "$0")"
export PATH="/opt/homebrew/opt/openjdk/bin:$PATH"
JAR=${TLA_JAR:-/tmp/tla2tools.jar}
TMP=$(mktemp -d) || exit 1
trap 'rm -rf "$TMP"' EXIT
STAMP="$TMP/stamp"; : > "$STAMP"

# clean: cfg, expected distinct states ("-" = do not pin)
CLEAN="9p_client:29210"

# safety: cfg, the invariant that must be the one reported, expected distinct
# states ("-" = do not pin). A violation stops the run at its first bad state, so
# its count is the states explored until then.
SAFETY="9p_client_buggy_tag_collision:TagAndOpAccounting:14
9p_client_buggy_ooo_match:TagAndOpAccounting:112
9p_client_buggy_async_clunk_tag_leak:TagAndOpAccounting:593
9p_client_buggy_fid_after_clunk:FidStability:9
9p_client_buggy_unbounded:BoundedOutstanding:41
9p_client_buggy_free_at_tclunk:NumberExclusive:346
9p_client_buggy_free_at_abandon:NumberExclusive:87
9p_client_buggy_bind_any_answer:BoundAtServer:86"

run() {  # $1 = cfg basename -> sets RC, LOG and GOT (distinct states)
    LOG="$TMP/$1.log"
    java -cp "$JAR" tlc2.TLC -workers 1 -deadlock -metadir "$TMP/$1.meta" \
        -config "$1.cfg" 9p_client.tla > "$LOG" 2>&1
    RC=$?
    GOT=$(grep -o '[0-9]* distinct states found' "$LOG" | tail -1 | awk '{print $1}')
    [ -n "${KEEP_LOGS:-}" ] && cp "$LOG" "$KEEP_LOGS/"
}

fail() { echo "$1"; echo fail > "$TMP/failed"; }

# A cfg nobody listed is a cfg nobody checks.
for f in 9p_client*.cfg; do
    printf '%s\n%s\n' "$CLEAN" "$SAFETY" | grep -q "^${f%.cfg}:" || fail "FAIL $f: not listed here"
done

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

echo "== safety (the named invariant must fail) =="
echo "$SAFETY" | while IFS=: read -r cfg prop want; do
    run "$cfg"
    if ! grep -qE "Invariant $prop is violated" "$LOG"; then
        fail "FAIL $cfg: rc=$RC, $prop not reported violated -- got: $(grep -oE 'Invariant [A-Za-z]* is violated' "$LOG" | head -1)"
    elif [ "$want" != "-" ] && [ "$GOT" != "$want" ]; then
        fail "FAIL $cfg: $GOT distinct states, expected $want -- the model CHANGED"
    else
        echo "ok   $cfg: rc=$RC, $prop violated as claimed, $GOT distinct states"
    fi
done

# A violation drops a <module>_TTrace_<epoch>.{tla,bin} pair beside the spec.
# They are gitignored, but quaestor's spec census counts files: sweep the ones
# THIS run made, and only those.
find . -maxdepth 1 -name '9p_client_TTrace_*' -newer "$STAMP" -exec rm -f {} +

status=0
[ -f "$TMP/failed" ] && status=1
echo
if [ "$status" -eq 0 ]; then echo "9p_client: ALL CFGS AS CLAIMED"; else echo "9p_client: FAILURES ABOVE"; fi
exit $status
