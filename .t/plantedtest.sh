#!/bin/bash
# plantedtest.sh PROGRAM DIR [WALKTEST]: takentest.sh, littertest.sh, and walktest.sh with the third word, over an engine built from a tree that plant.py has been over. With each
# wall taken back its deed must turn red, and the control beside it (`near`) stay right; with none taken back all is right. One line "PLANTED ok|RED number deed: what"; PLANTED END.
# A red run counts for a wall only when it reads what plant.py says of it, a run that has to stay as it was must have been there, and without WALKTEST the last line says how many were left out.
set -uo pipefail
b=$1 walk=${3-}; here=$(cd "$(dirname "$0")" && pwd); mkdir "$2" || exit 1; cd "$2" || exit 1; red=0 left=0; trap 'echo "PLANTED END $red red$([ $left = 0 ] || echo ", $left left out")"' EXIT
export here b walk
# What a red one has written stands below it.
say() { if [ "$1" = 0 ]; then echo "PLANTED ok $2"; else echo "PLANTED RED $2"; red=$((red+1)); [ ! -f "${3-}" ] || grep -vE '^(WALK|TAKEN|LITTER) ok ' "$3" | head -n 24 | cut -c1-200 | sed 's/^/    /'; fi; }
bash "$here/takentest.sh" "$b" none > none.out 2>&1; grep -q '^TAKEN END 0 red$' none.out; say $? "0 with no wall taken back: $(tail -n 1 none.out)"
[ -z "$walk" ] || { bash "$here/walktest.sh" "$walk" walk-none > walk-none.out 2>&1; grep -q '^WALK END 0 red$' walk-none.out; say $? "0 with no wall taken back: $(tail -n 1 walk-none.out)" walk-none.out; }
python3 "$here/plant.py" --list > list; python3 "$here/plant.py" --reads > reads; [ -s list ] && [ -s reads ] || { red=1; echo "PLANTED RED plant.py: no list"; exit 1; }
# readings NAME FILE: what the runs of that name read that turned red and were right with no wall taken back.
readings() { awk -v n="$1" 'FNR == NR { if ($1 == "WALK" && $2 == "ok") right[$3 $4] = 1; next } /^WALK / { on = $2 == "RED" && $3 == n "," && ($3 $4) in right; next } on && sub(/^        is     /, "") { print; next } on && sub(/^      a process was told /, "told ") { print; next } on && /^      (the browser dumped core$|[0-9]+ separate bodies remain |the size on the disk says )/ { sub(/^ */, ""); print }' walk-none.out "$2"; }
one() {
    read -r n deed what <<< "$1"; export WEBKIT_PLANTED=$n; [[ $deed != litter:* ]] || return 0
    case $deed in walk:*|still:*) [ -z "$walk" ] || bash "$here/walktest.sh" "$walk" "$n-${deed#*:}" "${deed#*:}";; *) bash "$here/takentest.sh" "$b" "$n-$deed" near "$deed";; esac > "$n-${deed#*:}.out" 2>&1
}
export -f one
tr '\n' '\0' < list | xargs -0 -P 4 -I{} bash -c 'one "$1"' one {}
# Alone, and none of the browsers above may be there any more.
bash "$here/littertest.sh" "$b" litter-none > litter-none.out 2>&1; grep -q '^LITTER END 0 red$' litter-none.out; say $? "0 with no wall taken back: $(tail -n 1 litter-none.out)"
while read -r n deed what; do
    [[ $deed != litter:* ]] || WEBKIT_PLANTED=$n bash "$here/littertest.sh" "$b" "$n-${deed#*:}" "${deed#*:}" > "$n-${deed#*:}.out" 2>&1
done < list
while read -r n deed what; do
    o=$n-${deed#*:}.out
    case $deed in
        # The entry names the Blob then, and only a process that has none of it is asked: it finds nothing, and the page that was there stays. Or a website
        # hears of its own entry less than it may.
        still:*) [ -n "$walk" ] || { left=$((left+1)); continue; }; is=$(grep '^        is ' "$o" | sed 's/^ *is *//' | sort -u)
            grep -qE "^WALK (ok|RED) ${deed#still:}, " "$o" && grep -qE '^WALK END [0-2] red$' "$o" && { [ -z "$is" ] || [ "$is" = 'makes: registered | /one/taken.html?makes# | /one/ | 1/2 (did not load, 101)' ] || [ "$is" = 'siblings: nothing | web/taken.html?came# | - | 1/2' ]; }; say $? "$n $deed: $what, and nobody shows it: $(tr '\n' ';' <<< "$is" | cut -c1-200)";;
        litter:*) grep -q "^LITTER RED ${deed#litter:}: " "$o" && grep -q 'the page: 0$' "$o"; say $? "$n $deed: $what: $(grep -m 1 '^LITTER ' "$o" | cut -c1-160)";;
        walk:*) [ -n "$walk" ] || { left=$((left+1)); continue; }; want=$(awk -F '\t' -v k="$n $deed" '$1 == k { print $2 }' reads); got=$(readings "${deed#walk:}" "$o"); [ -n "$want" ] && seen=$(grep -m 1 -E -- "$want" <<< "$got"); r=$?
            [ $r = 0 ] || seen="wanted $want; read $(tr '\n' ';' <<< "$got")"; way=$(grep -hoE 'REACHED .*' "$n-${deed#walk:}"/*.out 2> /dev/null | sort | uniq -c | awk '{ $1 = $1 "x"; print }' | tr '\n' ';')
            say $r "$n $deed: $what: $(cut -c1-200 <<< "$seen")${way:+ [$way]}" "$o";;
        *) grep -q '^TAKEN ok near: ' "$o" && grep -qE "^TAKEN RED ${deed}:( |\$)" "$o"; say $? "$n $deed: $what: $(grep "^TAKEN [a-zA-Z]* ${deed}:" "$o" | cut -c1-120 | tr '\n' ';')";;
    esac
done < list
exit 0
