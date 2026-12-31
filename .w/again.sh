#!/bin/bash
# again.sh win|tabs: the runs words-*, four times each, with a round's own program
set -uo pipefail; k=$1 here=$PWD/.w/$1 T=$RUNNER_TEMP; cd "$T" || exit 1; mkdir -p t r; cp "$here"/* t/; zstd -q -d prog/boosty.zst -o boosty; chmod +x boosty
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0 kernel.yama.ptrace_scope=0
export T ONLY="words-swap words-swap-kept words-hide words-hide-kept words-off words-password words-early words-early-kept words-early-far"; [ "$k" = win ] || ONLY="$ONLY count-form"
for i in 1 2 3; do bash "$T/t/windowtest.sh" "$T/boosty" /bin/false "$T/r/$i" > "$T/r-$i.out" 2>&1; echo "== $k $i: $(tail -n 1 "$T/r-$i.out")"; grep -E '^(WINDOW|COUNT)' "$T/r-$i.out" | grep -E 'words|count|COUNT'
for n in $ONLY; do echo "-- $n rc $(cat "$T/r/$i/$n.rc")"; cat "$T/r/$i/$n.out" "$T/r/$i/$n.err" | grep -E '^paper: waited|1 paper' | cut -c1-300; done; done
mkdir up; for i in 1 2 3; do mkdir "up/$i"; cp r/$i/*.out r/$i/*.err r/$i/*.rc "up/$i/"; done; cp r-*.out up/; true
