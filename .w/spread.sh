#!/bin/bash
# spread.sh: how long the neighbour waits, in milliseconds, in the three walks that call it late or in time; with the fault, and with the slow disk alone (168).
set -uo pipefail
here=$PWD/.w T=$RUNNER_TEMP; cd "$T" || exit 1; for v in as said; do mkdir -p $v; cp "$here"/* $v/; done; zstd -q -d prog/walktest.zst -o walktest; chmod +x walktest
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
python3 - <<'PY'
for v in ('as','said'):
    s=open(v+'/walktest.sh').read(); m="value+(performance.now()-start<2000?' in time':' late')"; assert s.count(m)==3,s.count(m)
    open(v+'/walktest.sh','w').write(s.replace(m,"value+' '+Math.round(performance.now()-start)+' ms'"))
s=open('said/takenserve.py').read(); m="    const saved = more.put('/new', new Response('new'));\n    say('begun');\n"; assert s.count(m)==1
open('said/takenserve.py','w').write(s.replace(m,"    const saved = more.put('/new', new Response('new'));\n    for (let i = 0; i < 4; ++i) await caches.has('more');\n    say('begun');\n"))
PY
one() { set -- $1; o=$1-$2-$3-$4; WEBKIT_PLANTED=$2 bash $1/walktest.sh "$PWD/walktest" "$o" $3 > "$o.out" 2>&1; echo "$1 $2 $3 | $(grep -ohE '(neighbor [0-9]+ ms|^WALK 11: [^|]*)' "$o"/$3-stored.out | tail -n 1)"; }
export -f one; s=$(date +%s)
for n in $(seq "$RUNS"); do for w in "as 173 measures-beside" "said 173 measures-beside" "as 164 reads-beside-frames" "as 160 reads-beside"; do echo "$w $n"; done; done > what
for n in $(seq $((RUNS/4))); do for w in "as 168 measures-beside" "said 168 measures-beside" "as 168 reads-beside-frames" "as 168 reads-beside"; do echo "$w $n"; done; done >> what
tr '\n' '\0' < what | xargs -0 -P 4 -I{} bash -c 'one "$1"' one {} > spread.txt; echo "SPREAD $(wc -l < what) runs, $(( $(date +%s) - s ))s"
python3 - <<'PY'
import re,collections
d=collections.defaultdict(list)
for l in open('spread.txt'):
    k,_,v=l.partition(' | '); m=re.search(r'neighbor (\d+) ms',v); d[k].append(int(m[1]) if m else -1)
for k in sorted(d): v=sorted(d[k]); print(f"{k}: {len(v)} runs, under 2000: {sum(0<=x<2000 for x in v)}, no answer: {v.count(-1)}, {v}")
PY
