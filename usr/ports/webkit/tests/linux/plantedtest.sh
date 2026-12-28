#!/bin/bash
# plantedtest.sh PROGRAM DIR [WALKTEST]: takentest.sh, littertest.sh, and walktest.sh with the third word, over an engine built from a tree that plant.py has been over. With each
# wall taken back its deed must turn red, and the control beside it (`near`) stay right; with none taken back all is right. One line "PLANTED ok|RED number deed: what"; PLANTED END.
set -uo pipefail
b=$1 walk=${3-}; here=$(cd "$(dirname "$0")" && pwd); mkdir "$2" || exit 1; cd "$2" || exit 1; red=0; trap 'echo "PLANTED END $red red"' EXIT
export here b walk
# What a red one has written stands below it.
say() { if [ "$1" = 0 ]; then echo "PLANTED ok $2"; else echo "PLANTED RED $2"; red=$((red+1)); [ ! -f "${3-}" ] || grep -vE '^(WALK|TAKEN|LITTER) ok ' "$3" | head -n 24 | cut -c1-200 | sed 's/^/    /'; fi; }
bash "$here/takentest.sh" "$b" none > none.out 2>&1; grep -q '^TAKEN END 0 red$' none.out; say $? "0 with no wall taken back: $(tail -n 1 none.out)"
[ -z "$walk" ] || { bash "$here/walktest.sh" "$walk" walk-none > walk-none.out 2>&1; grep -q '^WALK END 0 red$' walk-none.out; say $? "0 with no wall taken back: $(tail -n 1 walk-none.out)" walk-none.out; }
python3 "$here/plant.py" --list > list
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
        still:*) [ -n "$walk" ] || continue; is=$(grep '^        is ' "$o" | sed 's/^ *is *//' | sort -u)
            grep -qE '^WALK END [0-2] red$' "$o" && { [ -z "$is" ] || [ "$is" = 'makes: registered | /one/taken.html?makes# | /one/ | 1/2 (did not load, 101)' ] || [ "$is" = 'siblings: nothing | web/taken.html?came# | - | 1/2' ]; }; say $? "$n $deed: $what, and nobody shows it: $(tr '\n' ';' <<< "$is" | cut -c1-200)";;
        litter:*) grep -q "^LITTER RED ${deed#litter:}: " "$o" && grep -q 'the page: 0$' "$o"; say $? "$n $deed: $what: $(grep -m 1 '^LITTER ' "$o" | cut -c1-160)";;
        walk:*) [ -n "$walk" ] || continue; r=1; for kind in kept fresh stored; do grep -q "^WALK RED ${deed#walk:}, $kind\$" "$o" && grep -q "^WALK ok ${deed#walk:}, $kind\$" walk-none.out && r=0; done; say $r "$n $deed: $what: $(grep -m 1 '^        is ' "$o" | cut -c1-140)" "$o";;
        *) grep -q '^TAKEN ok near: ' "$o" && grep -qE "^TAKEN RED ${deed}:( |\$)" "$o"; say $? "$n $deed: $what: $(grep "^TAKEN [a-zA-Z]* ${deed}:" "$o" | cut -c1-120 | tr '\n' ';')";;
    esac
done < list
exit 0
