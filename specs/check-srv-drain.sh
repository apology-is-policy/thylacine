#!/bin/sh
# Verify that every srv_drain cfg reports the verdict its name claims (the shape
# is check-loom-role.sh's). A clean cfg explores everything, so its count of
# distinct states is pinned: a change means the MODEL changed. A buggy one is
# judged by the name of the property that fired. One worker each, some
# minutes in all. `check-srv-drain.sh CFG...` runs those alone.
set -u
cd "$(dirname "$0")" || exit 1
export PATH="/opt/homebrew/opt/openjdk/bin:$PATH"
JAR=${TLA_JAR:-/tmp/tla2tools.jar}
TMP=$(mktemp -d) || exit 1
trap 'rm -rf "$TMP"' EXIT
ALL="srv_drain:clean:4112980
srv_drain_liveness:clean:360382
srv_drain_buggy_nobody_drains:NoStrand
srv_drain_buggy_walk_first:NoStrand
srv_drain_buggy_look_first:NoStrand
srv_drain_buggy_thread_clears:NoStrand
srv_drain_buggy_no_role_hook:NoStrand
srv_drain_buggy_ref_at_zero:NoStale
srv_drain_buggy_parks_over_empty:Temporal
srv_drain_buggy_checks_first:Temporal
srv_drain_buggy_falls_at_end:Temporal
srv_drain_buggy_silent_teardown:Temporal
srv_drain_buggy_silent_link:NoStrand"
bad=0
for row in $ALL; do
    cfg=${row%%:*}; want=${row#*:}
    [ $# -eq 0 ] || case " $* " in *" $cfg "*) ;; *) continue ;; esac
    java -Djava.io.tmpdir="$TMP" -cp "$JAR" tlc2.TLC -workers 1 -deadlock -lncheck final \
        -metadir "$TMP/$cfg" -config "$cfg.cfg" srv_drain.tla > "$TMP/$cfg.log" 2>&1
    rc=$?
    case $want in
    clean:*) [ $rc -eq 0 ] && grep -q "No error has been found" "$TMP/$cfg.log" &&
             grep -q " ${want#clean:} distinct states found" "$TMP/$cfg.log"; ok=$? ;;
    Temporal) [ $rc -eq 13 ] && grep -q "Temporal properties were violated" "$TMP/$cfg.log"; ok=$? ;;
    *) [ $rc -eq 12 ] && grep -q "Invariant $want is violated" "$TMP/$cfg.log"; ok=$? ;;
    esac
    if [ $ok -eq 0 ]; then echo "ok    $cfg ($want)"; else
        bad=1; echo "FAIL  $cfg: wanted $want, rc $rc"; tail -3 "$TMP/$cfg.log"; fi
done
[ $bad -eq 0 ] && echo "srv_drain: all verdicts as claimed" || exit 1
