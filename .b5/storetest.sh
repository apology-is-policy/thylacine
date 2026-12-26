#!/bin/bash
# storetest.sh BUILDDIR SOURCE OUTDIR: storetest.cpp compiled as a file of the engine's WebKit library and linked as PagePaint is, then run. STORE END on every way out.
set -uo pipefail
b=$1 src=$2 o=$3; trap 'echo "STORE END (script)"' EXIT; mkdir -p "$o" || exit 1
ninja -C "$b" -t compdb > "$o/compdb.json" || exit 1
ninja -C "$b" -t commands PagePaint | tail -n 1 > "$o/link.txt"
python3 - "$src" "$o" > "$o/run.sh" <<'PY' || exit 1
import json,shlex,sys
src,o=sys.argv[1:]
db=json.load(open(o+'/compdb.json'))
c=next(x['command'] for x in db if x['output'].startswith('Source/WebKit/CMakeFiles/WebKit.dir/') and x['output'].endswith('.cpp.o') and 'cmake_pch' not in x['output'])
a=shlex.split(c); obj=o+'/storetest.o'
if '&&' in a: a=a[:a.index('&&')]
for flag,new in (('-o',obj),('-c',src),('-MF',o+'/storetest.d'),('-MT',obj)): a[a.index(flag)+1]=new
l=open(o+'/link.txt').read().strip(); old='Tools/PagePaint/CMakeFiles/PagePaint.dir/pagepaint.cpp.o'
assert l.count(old)==1,l[:300]
l=l.replace(old,obj); w=l.split(); i=[k for k,x in enumerate(w) if x=='-o']; assert len(i)==1,i
l=l.replace(' -o '+w[i[0]+1],' -o '+o+'/storetest',1)
print('set -e'); print(shlex.join(a)); print(l)
PY
(cd "$b" && bash "$o/run.sh") > "$o/build.out" 2>&1 || { grep -E 'error|undefined' "$o/build.out" | head -n 30 | cut -c1-300; exit 1; }
timeout 120 "$o/storetest"
