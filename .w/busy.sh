#!/bin/bash
# busy.sh RUNS: walktest.sh's runs loads-ahead and loads-ahead-busy with the round's own programs, four at once
set -uo pipefail
here=$PWD/.w T=$RUNNER_TEMP; cd "$T" || exit 1; mkdir -p t r; cp "$here"/* t/; zstd -q -d prog/walktest.zst -o walktest; chmod +x walktest; sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
export T; one() { read -r w i <<< "$1"; bash "$T/t/walktest.sh" "$T/walktest" "$T/r/$w-$i" "$w" > "$T/r/$w-$i.out" 2>&1; echo "$w: $(grep -oE '^WALK END [0-9]+ red' "$T/r/$w-$i.out") $(grep -m 1 -E '^            is' "$T/r/$w-$i.out" | cut -c1-90)"; }; export -f one
for i in $(seq "$1"); do echo "loads-ahead $i"; echo "loads-ahead-busy $i"; done | xargs -P 4 -I{} bash -c 'one "$1"' one {} > all.txt; sort all.txt | uniq -c; cat r/loads-ahead-busy-1.out | cut -c1-300; echo BUSY END
