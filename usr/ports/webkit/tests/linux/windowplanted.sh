#!/bin/bash
# windowplanted.sh BOOSTY PAGEPAINT DIR: windowtest.sh over a browser whose sources windowplant.py has been over. With each cure taken back its run must turn red;
# with none taken back all of them are right. One line "WINDOWPLANTED ok|RED number run: what"; WINDOWPLANTED END.
set -uo pipefail
boosty=$1 pagepaint=$2; here=$(cd "$(dirname "$0")" && pwd); mkdir "$3" || exit 1; cd "$3" || exit 1; red=0; trap 'echo "WINDOWPLANTED END $red red"' EXIT
export here boosty pagepaint FORGED=${FORGED:-1}
python3 "$here/windowplant.py" --list | { [ "$FORGED" = all ] && cat || grep -vE "^[0-9,]+ forged-(picture|reads|writes) "; } > list; cut -d' ' -f2 list | sort -u > runs
ONLY=$(tr '\n' ' ' < runs) bash "$here/windowtest.sh" "$boosty" "$pagepaint" none > none.out 2>&1
# What some of them do hangs on which of two messages comes first: one that nobody has seen is tried twice more.
one() {
    read -r n run what <<< "$1"; local try=
    for try in "" .2 .3; do
        BOOSTY_PLANTED=$n ONLY=$run bash "$here/windowtest.sh" "$boosty" "$pagepaint" "$n-$run$try" > "$n-$run.out" 2>&1
        [ "${what#still:}" = "$what" ] && ! grep -qE "^WINDOW RED $run(:| |\$)" "$n-$run.out" || break
    done
    echo "${try#.}" > "$n-$run.tries"
}
export -f one
tr '\n' '\0' < list | xargs -0 -P 5 -I{} bash -c 'one "$1"' one {}
tail -n 1 none.out | grep -q '^WINDOW END 0 red$' && [ "$(grep -c '^WINDOW ok' none.out)" -ge "$(wc -l < runs)" ] || { red=1; echo "WINDOWPLANTED RED 0 with nothing taken back: $(grep -c '^WINDOW ok' none.out) ok"; grep -A 1 '^WINDOW RED' none.out | head -n 60 | cut -c1-200; }
[ $red = 1 ] || echo "WINDOWPLANTED ok 0 with nothing taken back: $(grep -c '^WINDOW ok' none.out) runs"
while read -r n run what; do
    # A run that is red by itself shows nothing of its faults.
    if grep -qE "^WINDOW RED $run(:| |\$)" none.out; then red=$((red + 1)); echo "WINDOWPLANTED RED $n $run: $what: the run is red with nothing taken back"; continue; fi
    if [ "${what#still:}" != "$what" ]; then
        if tail -n 1 "$n-$run.out" | grep -q '^WINDOW END 0 red$' && grep -qE "^WINDOW ok $run(:| |\$)" "$n-$run.out"; then echo "WINDOWPLANTED ok $n $run: $what"
        else red=$((red + 1)); echo "WINDOWPLANTED RED $n $run: $what: $(grep -E 'waited|wrong|RED' "$n-$run.out" | sed -n 1,2p | cut -c1-140 | tr '\n' ';')"; fi
    elif grep -qE "^WINDOW RED $run(:| |\$)" "$n-$run.out"; then t=$(cat "$n-$run.tries"); echo "WINDOWPLANTED ok $n $run: $what${t:+ (seen at the try number $t)}: $(grep -E 'waited|wrong|RED' "$n-$run.out" | sed -n 2p | cut -c1-140)"
    else red=$((red + 1)); echo "WINDOWPLANTED RED $n $run: $what: $(tail -n 3 "$n-$run.out" | cut -c1-120 | tr '\n' ';')"; fi
done < list
exit 0
