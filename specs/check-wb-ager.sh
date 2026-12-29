#!/bin/sh
# Verify that every wb_ager cfg reports the verdict its name claims (the shape
# is check-srv-drain.sh's). A clean cfg explores everything, so its count of
# distinct states is pinned: a change means the MODEL changed. A buggy one is
# judged by the name of the property that fired. One worker each (a liveness
# check with more is slower), LANES of them side by side (default 3), the long
# ones first. `check-wb-ager.sh CFG...` runs those alone.
set -u
cd "$(dirname "$0")" || exit 1
export PATH="/opt/homebrew/opt/openjdk/bin:$PATH"
JAR=${TLA_JAR:-/tmp/tla2tools.jar}
TMP=$(mktemp -d) || exit 1
trap 'rm -rf "$TMP"' EXIT
ALL="wb_ager:clean:164759
wb_ager_buggy_clear_late:NoneForgotten
wb_ager_buggy_arm_early:NoneForgotten
wb_ager_buggy_refused_marked:NoneForgotten
wb_ager_buggy_young_ignored:NoneForgotten
wb_ager_buggy_air_forgotten:NoneForgotten
wb_ager_buggy_job_silent:NoneForgotten"
export JAVA_OPTS="${JAVA_OPTS:--Xmx900m}"
one() {   # cfg, wanted. A temporary directory each: every TLC unpacks the
          # standard modules into it, and two that share one parse half a file.
    mkdir "$TMP/$1.tmp"
    java $JAVA_OPTS -Djava.io.tmpdir="$TMP/$1.tmp" -cp "$JAR" tlc2.TLC -workers 1 -deadlock \
        -lncheck final -metadir "$TMP/$1" -config "$1.cfg" wb_ager.tla > "$TMP/$1.log" 2>&1
    rc=$?
    case $2 in
    clean:*) [ $rc -eq 0 ] && grep -q "No error has been found" "$TMP/$1.log" &&
             grep -q " ${2#clean:} distinct states found" "$TMP/$1.log"; ok=$? ;;
    Temporal) [ $rc -eq 13 ] && grep -q "Temporal properties were violated" "$TMP/$1.log"; ok=$? ;;
    *) [ $rc -eq 12 ] && grep -q "Invariant $2 is violated" "$TMP/$1.log"; ok=$? ;;
    esac
    if [ $ok -eq 0 ]; then echo "ok    $1 ($2)"; echo "$1" >> "$TMP/seen"; else
        echo "FAIL  $1: wanted $2, rc $rc"; tail -5 "$TMP/$1.log"; fi
}
lane() {  # each takes the next one that no other has
    for row in $ALL; do
        cfg=${row%%:*}
        [ $# -eq 0 ] || case " $* " in *" $cfg "*) ;; *) continue ;; esac
        mkdir "$TMP/taken.$cfg" 2>/dev/null || continue
        one "$cfg" "${row#*:}"
    done
}
want=0
for row in $ALL; do
    [ $# -eq 0 ] || case " $* " in *" ${row%%:*} "*) ;; *) continue ;; esac
    want=$((want + 1))
done
[ $want -gt 0 ] || { echo "no such cfg: $*"; exit 1; }
: > "$TMP/seen"
n=0
while [ $n -lt "${LANES:-3}" ]; do lane "$@" & n=$((n + 1)); done
wait
# Counted, not remembered: a lane that died has said nothing.
seen=$(sort -u "$TMP/seen" | wc -l)
[ "$seen" -eq $want ] && echo "wb_ager: all $want verdicts as claimed" ||
    { echo "wb_ager: $((want - seen)) of $want NOT as claimed"; exit 1; }
