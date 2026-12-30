#!/bin/bash
set -uo pipefail
here=$PWD/.w T=$RUNNER_TEMP; cd "$T" || exit 1; mkdir -p t; cp "$here"/* t/; python3 t/edit.py t || exit 1; bash -n t/walktest.sh || exit 1; zstd -q -d prog/walktest.zst -o walktest; chmod +x walktest
sudo sysctl -q kernel.apparmor_restrict_unprivileged_userns=0; s=$(date +%s)
one() { set -- $1; o=$1-$2; WEBKIT_PLANTED=$1 bash t/walktest.sh "$PWD/walktest" "$o" measures-beside > "$o.out" 2>&1; python3 - "$1" "$o/measures-beside-stored.out" <<'PY'
import re,sys
t=open(sys.argv[2],errors='replace').read(); g=lambda r: (re.search(r,t) or [0,'?'])
a=re.search(r'neighbor asked (\d+) waited (\d+)',t); b=re.search(r'WALK \d+: began (\d+)',t); v=re.search(r'WALK \d+: saves ([\d ]+)',t)
print(sys.argv[1],'| asked at',int(a[1])-int(b[1]) if a and b else '?','waited',a[2] if a else '?','| saves done at',v[1].strip() if v else '?')
PY
}
export -f one; for n in $(seq 48); do echo "173 $n"; done > what; for n in $(seq 8); do echo "168 $n"; done >> what
tr '\n' '\0' < what | xargs -0 -P 4 -I{} bash -c 'one "$1"' one {} > times.txt; echo "TIMES $(wc -l < what) runs, $(( $(date +%s) - s ))s"; sort times.txt; for o in 173-1 168-1; do grep -h '^WALK' $o/measures-beside-stored.out | cut -c1-200; done
