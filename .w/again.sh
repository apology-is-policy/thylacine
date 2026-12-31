#!/bin/bash
# again.sh: words-dark and its older form with the planted program of round 195, with nothing taken back, with the save itself (247) and with its guard (248)
set -uo pipefail; here=$PWD/.w/win T=$RUNNER_TEMP; cd "$T" || exit 1; mkdir -p t r; cp "$here"/* t/; zstd -q -d prog/boosty.zst -o boosty; chmod +x boosty
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0 kernel.yama.ptrace_scope=0; export T
for n in 0 247 248; do for i in 1 2 3; do BOOSTY_PLANTED=$n ONLY="words-dark words-dark-old words-early-swap" bash "$T/t/windowtest.sh" "$T/boosty" /bin/false "$T/r/$n-$i" > "$T/r-$n-$i.out" 2>&1; grep -E '^WINDOW .*words' "$T/r-$n-$i.out" | sed "s/^/$n: /"; grep -hE '^paper: waited|^paper: wrong' "$T/r/$n-$i"/words-*.out | sed "s/^/$n: /"; done; done; true
