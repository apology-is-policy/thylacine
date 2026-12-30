#!/bin/bash
# w174.sh: is a page only slow after its network process has ended, or does it stay as it is? The last step of the walk forgets-removed, and a look four seconds later.
set -uo pipefail
here=$PWD/.w T=$RUNNER_TEMP; cd "$T" || exit 1; mkdir -p t; cp "$here"/* t/; zstd -q -d prog/walktest.zst -o walktest; chmod +x walktest
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0
python3 - <<'PY'
s=open('t/walktest.sh').read(); m="+await read('kept')+await read('next'); })().catch(e=>{document.title=e.name;}) => kept next, KN | web/w.html | - | 1/1\nSTEPS\n"; assert s.count(m)==1
s=s.replace(m,m[:-6]+"later=4000 => kept next, KN | web/w.html | - | 1/1\nSTEPS\n"); open('t/walktest.sh','w').write(s)
PY
for late in 0 300 1500 6000; do gcc -O1 -Wall "-DLATE=$late" "-DREAL=\"$T/walktest\"" t/late.c -o "late$late" || exit 1; done
say() { grep -hE '^WALK [0-9]+: ' "$1"/forgets-removed-stored.out | sed -n "$2p" | sed -E 's/^WALK ([0-9]+): ([^|]*) \|.*(1\/1)(.*)$/step \1: \2\4/'; }
for late in 0 300 1500 6000; do for n in "" 174; do o=late$late-${n:-none}; ( [ -z "$n" ] || export WEBKIT_PLANTED=$n; bash t/walktest.sh "$T/late$late" "$o" forgets-removed > "$o.out" 2>&1 )
    echo "LATE $late ms, fault ${n:-none}: $(say "$o" 4) || $(say "$o" 5) || $(grep -oE '[0-9]+ separate bodies.*' "$o.out") || $(tail -n 1 "$o.out")"; done; done
one() { o=load-$1; [ $(( $1 % 2 )) = 0 ] && export WEBKIT_PLANTED=174; bash t/walktest.sh "$PWD/walktest" "$o" forgets-removed > "$o.out" 2>&1; echo "$(( $1 % 2 ? 0 : 174 )) | $(say "$o" 4) || $(say "$o" 5) || $(grep -oE '[0-9]+ separate bodies' "$o.out")"; }
export -f one say; s=$(date +%s); seq 1 "$RUNS" | xargs -P "$BESIDE" -I{} bash -c 'one {}' > load.txt; echo "LOAD $RUNS runs, $BESIDE at a time, $(( $(date +%s) - s ))s"; sort load.txt | uniq -c
