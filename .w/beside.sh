#!/bin/bash
# beside.sh WAIT SECONDS: walktest.sh's run measures-beside, old and new form, four at once; WAIT = the milliseconds before the neighbour's first read
set -uo pipefail
w=$1 secs=$2; here=$PWD/.w T=$RUNNER_TEMP; cd "$T" || exit 1; mkdir -p old new r; cp "$here"/* old/; cp "$here"/* new/; cp "$here/walktest-new.sh" new/walktest.sh; zstd -q -d prog/walktest.zst -o walktest; chmod +x walktest
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0; for f in old new; do [ "$(grep -c 'setTimeout(done,1300)' $f/walktest.sh)" = 1 ] || exit 1; sed -i "s/setTimeout(done,1300)/setTimeout(done,$w)/" $f/walktest.sh; done
export T; one() { read -r f n i <<< "$1"; [ "$n" = 0 ] && unset WEBKIT_PLANTED || export WEBKIT_PLANTED=$n; o="$T/r/$f-$n-$i"; bash "$T/$f/walktest.sh" "$T/walktest" "$o" measures-beside > "$o.out" 2>&1; is=$(grep -E '^ +is  ' "$o.out" | sed -E 's/^ *is *//; s/:[0-9]+//g; s/ \| - .*//' | tr '\n' ';' | cut -c1-110); echo "$f $n: $(grep -oE '^WALK END [0-9]+ red' "$o.out") read: $is"; rm -rf "$o"; }; export -f one
end=$(( $(date +%s) + secs )); i=0; while [ "$(date +%s)" -lt $end ]; do i=$((i+1)); printf '%s\n' "old 173 $i" "new 173 $i" "old 173 b$i" "new 173 b$i" "old 183 $i" "new 183 $i" "old 0 $i" "new 0 $i" | xargs -P 4 -I{} bash -c 'one "$1"' one {} >> all.txt; done
echo "BESIDE END wait $w"; sort all.txt | uniq -c
