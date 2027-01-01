#!/bin/bash
# storetest.sh BUILDDIR SOURCE OUTDIR [link]: SOURCE compiled as a file of the engine's WebKit library and linked as PagePaint is, or as Boosty where that is the program, to OUTDIR/storetest; then
# run, but for link. STORE END on every way out.
set -uo pipefail
b=$1 src=$2 o=$3; trap 'echo "STORE END (script)"' EXIT; mkdir -p "$o" || exit 1
ninja -C "$b" -t compdb -x > "$o/compdb.json" || exit 1  # -x: a response file is written out, ninja has deleted it by now
python3 - "$src" "$o" "$b" > "$o/run.sh" <<'PY' || exit 1
import json,os,re,shlex,sys
src,o,b=sys.argv[1:]
db=json.load(open(o+'/compdb.json'))
c=next(x['command'] for x in db if x['output'].startswith('Source/WebKit/CMakeFiles/WebKit.dir/') and x['output'].endswith('.cpp.o') and 'cmake_pch' not in x['output'])
a=shlex.split(c); obj=o+'/storetest.o'
if '&&' in a: a=a[:a.index('&&')]
for flag,new in (('-o',obj),('-c',src),('-MF',o+'/storetest.d'),('-MT',obj)): a[a.index(flag)+1]=new
cs=[x['command'] for x in db if re.search(r' -o \S*bin/(pagepaint|boosty)(\s|$)',x['command'])]
# A build with the window's patch lists both programs, and has made one of them.
if len(cs)>1: cs=[c for c in cs if os.path.exists(b+'/'+re.search(r' -o (\S*bin/(?:pagepaint|boosty))(?:\s|$)',c)[1])]
assert len(cs)==1,('links of the browser',len(cs))
w=cs[0].split(); i=[k for k,x in enumerate(w) if x=='-o' and w[k+1].endswith(('bin/pagepaint','bin/boosty'))]; own='/main.cpp.o' if w[i[0]+1].endswith('boosty') else '/pagepaint.cpp.o'; n=[k for k,x in enumerate(w) if x.endswith(own)]
assert n and len(i)==1 and not any(x.startswith("@") for x in w),('object',n,'output',i,'files of arguments',[x for x in w if x.startswith('@')],cs[0][-900:])
for k in n: w[k]=obj
w[i[0]+1]=o+'/storetest'; l=' '.join(w)
print('set -e'); print(shlex.join(a)); print(l)
PY
(cd "$b" && bash "$o/run.sh") > "$o/build.out" 2>&1 || { grep -E 'error|undefined' "$o/build.out" | head -n 30 | cut -c1-300; exit 1; }
[ "${4-}" = link ] || timeout 120 "$o/storetest"
