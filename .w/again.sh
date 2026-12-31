#!/bin/bash
# again.sh LANES KIND SECONDS: windowtest.sh's run saves-link again and again with round 188's own program, LANES at once.
# KIND: alone = that run only; near = with the runs that stood beside it in the round (four at once each); look = alone, and after the middle click a pause, a picture and the number of tabs.
set -uo pipefail
lanes=$1 kind=$2 secs=$3; here=$PWD/.w T=$RUNNER_TEMP; cd "$T" || exit 1; mkdir -p t r reds; cp "$here"/* t/; zstd -q -d prog/boosty.zst -o boosty; chmod +x boosty
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0 kernel.yama.ptrace_scope=0
python3 - "$kind" <<'PY'
import pathlib, sys
p = pathlib.Path('t/windowtest.sh'); s = p.read_text()
def put(old, new):
    global s
    assert s.count(old) == 1, (s.count(old), old); s = s.replace(old, new)
put('''timeout 150 "$boosty" "${arguments[@]}" < "$name.steps" > "$name.out" 2> "$name.err" || r=$?; echo''',
    '''timeout 150 "$boosty" "${arguments[@]}" < "$name.steps" > "$name.out" 2> "$name.err" & local t=$!; [ "$name" != saves-link ] || bash "$T/t/stuck.sh" "$t" "$name.stuck" & wait "$t" || r=$?; echo''')
put('middle 100 75\nasks evil.localhost gives you a file of 17 kB|||report.txt|1|Save/Do not save/No more of these\ntabs 1\nsleep 600\nkey 28 13 0\nsaves beside.txt|in ~/downloads/report.txt|in ~/downloads\ntitle files\n',
    'middle 100 75\nsleep 1500\ntabs 2\nshot after.png\nkey 3 50 2\nsleep 500\nshot second.png\nasks evil.localhost gives you a file of 17 kB|||report.txt|1|Save/Do not save\ntabs 2\nsleep 600\nkey 28 13 0\nsaves beside.txt|in ~/downloads/report.txt|in ~/downloads\n')
p.write_text(s)
p = pathlib.Path('t/windowserve.py'); s = p.read_text()
put('    def do_GET(self):\n', '    def log_message(self, form, *words): sys.stderr.write("%.3f port %d %s\\n" % (time.time(), self.client_address[1], form % words))\n    def do_GET(self):\n')
assert 'import' in s and 'time' in s.split('class ')[0]
if ' sys' not in s.split('class ')[0]: s = s.replace('import ', 'import sys, ', 1)
p.write_text(s)
PY
[ $? = 0 ] || exit 1
cat > t/stuck.sh <<'SH'
# PID OUT: a run that lives after 34 s is stuck: what its processes do
for ((i = 0; i < 68; ++i)); do sleep .5; kill -0 "$1" 2> /dev/null || exit 0; done
{ date +%s.%N; all=$(pgrep -P "$1"); for _ in 1 2 3 4; do all="$all $(for p in $all; do pgrep -P "$p"; done)"; all=$(tr ' ' '\n' <<< "$all" | sort -un | tr '\n' ' '); done
for p in $all; do echo "== $p $(tr '\0' ' ' < /proc/$p/cmdline | cut -c1-200)"; sudo timeout 20 gdb -batch -nx -iex 'set debuginfod enabled off' -p "$p" -ex 'thread apply all bt 14' 2>&1 | grep -E '^(Thread|#)' | cut -c1-220; done; date +%s.%N; } > "$2" 2>&1
SH
near="saves saves-names saves-link saves-cut saves-close saves-near saves-shut saves-most"
export T ONLY; [ "$kind" = near ] && ONLY=$near || ONLY=saves-link
one() { bash "$T/t/windowtest.sh" "$T/boosty" /bin/false "$T/r/$1" > "$T/r-$1.out" 2>&1; }; export -f one
one first; echo "FIRST: $(tail -n 1 r-first.out)"; cat r/first/server.err r/first/saves-link.out; ls r/first | tr '\n' ' '; echo
end=$(( $(date +%s) + secs )) n=0; s=$(date +%s); k=0
while [ "$(date +%s)" -lt $end ]; do for _ in $(seq $((lanes*4))); do n=$((n+1)); echo $n; done | xargs -P "$lanes" -I{} bash -c 'one "$1"' one {}
    for f in r-*.out; do i=${f#r-}; i=${i%.out}; [ "$i" != first ] || continue; k=$((k+1)); if grep -q '^WINDOW END 0 red$' "$f"; then rm -rf "r/$i"; else echo "RED $i: $(grep -E -A1 '^WINDOW RED' "$f" | tr '\n' ' ' | cut -c1-420)"; mv "r/$i" "reds/$i"; cp "$f" "reds/$i/said"; fi; rm -f "$f"; done
    n=$((n+lanes*4)); done
echo "AGAIN END lanes $lanes kind $kind: $k runs, $(ls reds | wc -l) red, $(( $(date +%s) - s ))s"
for i in reds/*/; do [ -d "$i" ] || continue; echo "== $i"; cat "$i/saves-link.out"; cat "$i/server.err" | cut -c1-200; done | head -n 120; true
