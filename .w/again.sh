#!/bin/bash
# again.sh: the runs of runs.txt, six times each, with a round's own program
set -uo pipefail; here=$PWD/.w T=$RUNNER_TEMP; cd "$T" || exit 1; mkdir -p t r; cp "$here"/* t/; zstd -q -d prog/boosty.zst -o boosty; chmod +x boosty
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0 kernel.yama.ptrace_scope=0
python3 - <<'PY'
import pathlib
p = pathlib.Path('t/windowtest.sh'); s = p.read_text(); mark = '[ -z "${ONLY:-}" ] || names='
assert s.count(mark) == 1; p.write_text(s.replace(mark, pathlib.Path('t/runs.txt').read_text() + mark))
PY
export T ONLY="words-near words-pruned words-far words-killed"
for i in 1 2 3 4 5 6; do bash "$T/t/windowtest.sh" "$T/boosty" /bin/false "$T/r/$i" > "$T/r-$i.out" 2>&1; echo "== $i: $(tail -n 1 "$T/r-$i.out")"; grep -E '^WINDOW' "$T/r-$i.out" | grep words; for n in $ONLY; do echo "-- $n rc $(cat "$T/r/$i/$n.rc")"; grep -E '^paper: (count|waited)|1 paper' "$T/r/$i/$n.out" "$T/r/$i/$n.err" | cut -c1-330; done; done
tail -n 40 r/1/words-pruned.out; true
