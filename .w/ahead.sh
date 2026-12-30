#!/bin/bash
# ahead.sh LANES TRACE SECONDS: walktest.sh's run loads-ahead again and again, LANES at once, with the round's own programs; what the reds did, by the server's log and the tracer.
set -uo pipefail
lanes=$1 trace=$2 secs=$3; here=$PWD/.w T=$RUNNER_TEMP; cd "$T" || exit 1; mkdir -p t r; cp "$here"/* t/; zstd -q -d prog/walktest.zst -o walktest; chmod +x walktest
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
python3 - <<'PY'
import pathlib
p=pathlib.Path('t/takenserve.py'); s=p.read_text(); a="            asked_for[self.path] = asked_for.get(self.path, 0) + 1\n"; assert s.count(a)==1
p.write_text(s.replace(a,a+"            import time; open('ahead.log','a').write('%d %s port %d asked %d %r\\n' % (time.monotonic_ns(), self.path, self.client_address[1], asked_for[self.path], sorted(self.headers.items())))\n"))
import re
want=[l.strip() for l in open('t/symbols') if l.strip()]
out=['BEGIN { printf("READY\\n"); }']
for l in want:
    name,sym=l.split(' ',1); out.append('uprobe:%s:%s { printf("%%llu %%d %%d %s %%lx %%lx\\n", nsecs, pid, tid, arg0, arg1); }' % (pathlib.Path('walktest').absolute(),sym,name))
pathlib.Path('t/trace.bt').write_text('\n'.join(out)+'\n')
PY
if [ "$trace" = 1 ]; then sudo bpftrace t/trace.bt > trace.txt 2> trace.err & for _ in $(seq 120); do grep -q READY trace.txt && break; sleep 1; done; grep -q READY trace.txt || { head -c 2000 trace.err; exit 1; }; fi
export T WALKS="loads-ahead loads-ahead-busy"; one() { bash "$T/t/walktest.sh" "$T/walktest" "$T/r/$1" $WALKS > "$T/r-$1.out" 2>&1; }; export -f one
WEBKIT_PLANTED=186 one planted; echo "PLANTED 186: $(tail -n 1 r-planted.out)"; cat r/planted/ahead.log
end=$(( $(date +%s) + secs )) n=0; s=$(date +%s); k=0
while [ "$(date +%s)" -lt $end ]; do for _ in $(seq $((lanes*3))); do n=$((n+1)); echo $n; done | xargs -P "$lanes" -I{} bash -c 'one "$1"' one {}
    for f in r-*.out; do i=${f#r-}; i=${i%.out}; [ "$i" != planted ] || continue; k=$((k+1)); if grep -q '^WALK END 0 red$' "$f"; then rm -rf "r/$i"; else echo "RED $i: $(grep -E '^            is' "$f" | head -n 2 | cut -c1-200)"; mkdir -p reds; mv "r/$i" "reds/$i"; cp "$f" "reds/$i/said"; fi; rm -f "$f"; done
    n=$((n+lanes*3)); done
echo "AHEAD END lanes $lanes trace $trace: $k runs, $(ls reds 2> /dev/null | wc -l) red, $(( $(date +%s) - s ))s"; [ "$trace" = 0 ] || sudo pkill -INT bpftrace; sleep 2
for i in reds/*/; do [ -d "$i" ] || continue; echo "== $i"; cat "$i/ahead.log" | cut -c1-900; done | head -n 80; ls -la trace.txt trace.err 2> /dev/null; head -c 600 trace.err 2> /dev/null; true
