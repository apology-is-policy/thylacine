#!/bin/bash
# again.sh NUMBER: all runs words-*, twice, with the planted program of round 195 and this number
set -uo pipefail; n=$1 here=$PWD/.w/win T=$RUNNER_TEMP; cd "$T" || exit 1; mkdir -p t r; cp "$here"/* t/; zstd -q -d prog/boosty.zst -o boosty; chmod +x boosty
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0 kernel.yama.ptrace_scope=0; export T
names=$(grep -oE '^run words-[a-z-]+' t/windowtest.sh | cut -d' ' -f2 | tr '\n' ' ')
for i in 1 2; do BOOSTY_PLANTED=$n ONLY="$names" bash "$T/t/windowtest.sh" "$T/boosty" /bin/false "$T/r/$i" > "$T/r-$i.out" 2>&1; grep -E '^WINDOW .*words' "$T/r-$i.out" | sed "s/^/$n: /"; for x in $names; do grep -hE '^paper: waited|^paper: wrong' "$T/r/$i/$x.out" | sed "s/^/$n $x: /"; done; done; true
