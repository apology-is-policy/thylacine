#!/bin/bash
# plantedtest.sh PROGRAM DIR: takentest.sh over an engine built from a tree that plant.py has been over. With each wall taken back its deed must turn
# red, and the control beside it (`near`) stay right; with none taken back all is right. One line "PLANTED ok|RED number deed: what"; PLANTED END.
set -uo pipefail
b=$1; here=$(cd "$(dirname "$0")" && pwd); mkdir "$2" || exit 1; cd "$2" || exit 1; red=0; trap 'echo "PLANTED END $red red"' EXIT
say() { if [ "$1" = 0 ]; then echo "PLANTED ok $2"; else echo "PLANTED RED $2"; red=$((red+1)); fi; }
bash "$here/takentest.sh" "$b" none > none.out; grep -q '^TAKEN END 0 red$' none.out; say $? "0 with no wall taken back: $(tail -n 1 none.out)"
while read -r n deed what; do
    WEBKIT_PLANTED=$n bash "$here/takentest.sh" "$b" "$n-$deed" near "$deed" > "$n-$deed.out"
    grep -q '^TAKEN ok near: ' "$n-$deed.out" && grep -qE "^TAKEN RED ${deed}:( |\$)" "$n-$deed.out"; say $? "$n $deed: $what: $(grep "^TAKEN [a-zA-Z]* ${deed}:" "$n-$deed.out" | cut -c1-120 | tr '\n' ';')"
done < <(python3 "$here/plant.py" --list)
exit 0
