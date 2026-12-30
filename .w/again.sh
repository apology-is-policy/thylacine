#!/bin/bash
# again.sh: the whole suite of the planted faults once more, with a round's own programs
set -uo pipefail
here=$PWD/.w T=$RUNNER_TEMP; cd "$T" || exit 1; mkdir -p t; cp "$here"/* t/; for x in walktest pagepaint; do zstd -q -d prog/$x.zst -o $x; chmod +x $x; done
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0; s=$(date +%s)
bash t/plantedtest.sh "$T/pagepaint" "$T/planted" "$T/walktest" > plantedtest.out 2>&1; echo "$(tail -n 1 plantedtest.out), $(grep -c '^PLANTED ok' plantedtest.out) ok, $(( $(date +%s) - s ))s"
grep -A9 'PLANTED RED' plantedtest.out | cut -c1-260 | head -n 60; grep -h 'does not answer' planted/*/*.out | head
for f in planted/*/*.out; do echo "== $f"; tail -n 12 "$f" | cut -c1-300; done > raw.out; true
