#!/bin/bash
# opens.sh: every path that each process of the engine hands to the kernel, over local pages. The program is the one of the native run in ./run.
export GH_TOKEN
id=$(cat run); gh run download "$id" -R apology-is-policy/thylacine -n native-program -D prog || { echo "no program"; exit 1; }
f=$(find prog -name 'pagepaint.zst' | head -n 1); zstd -q -d "$f" -o pagepaint && chmod +x pagepaint
sudo apt-get update -q > /dev/null 2>&1; sudo apt-get install -y -q strace libgles2 libegl1 libharfbuzz-icu0 fonts-dejavu-core fonts-liberation > /dev/null 2>&1; ldd ./pagepaint | grep "not found" && exit 1
fc-cache > /dev/null 2>&1; mkdir www home cwd; cp ./*.html ./*.js www/; b=$PWD/pagepaint
cat > sum.py <<'PY'
import re,sys,collections
role={}; seen=collections.defaultdict(collections.Counter); start={}
for l in open(sys.argv[1],errors='replace'):
    m=re.match(r'(\d+) +(.*)',l)
    if not m: continue
    t,x=m[1],m[2]
    if x.startswith('execve('):
        a=re.search(r'\["([^"]*)"',x); role[t]={'WebKitWebProcess':'page','WebKitNetworkProcess':'network'}.get(a[1] if a else '','browser')
    c=re.match(r'(?:clone3?|vfork|fork)\(.*= (\d+)$',x) or re.match(r'<\.\.\. (?:clone3?|vfork|fork) resumed.*= (\d+)$',x)
    if c: role.setdefault(c[1],role.get(t,'?'))
    for call,path in re.findall(r'^(\w+)\([^"]*"([^"]*)"',x):
        if call=='execve': continue
        path=re.sub(r'/(self|\d+)(?=/)','/N',path); path=re.sub(r'[0-9a-f]{16,}|[0-9A-F]{8,}|\.[A-Za-z0-9]{6}$','*',path); path=re.sub(r'/fonts/.*','/fonts/...',path); path=re.sub(r'fontconfig/.*','fontconfig/...',path)
        ok='' if not re.search(r'= -1 (\w+)',x) else ' '+re.search(r'= -1 (\w+)',x)[1]
        seen[role.get(t,'?')][f'{call} {path}{ok}']+=1
for r in ('page','network','browser','?'):
    print(f'ROLE {r}: {len(seen[r])} different')
    for k,v in sorted(seen[r].items(),key=lambda a:(-a[1],a[0]))[:60 if r=='page' else 45]: print(f'  {v:5} {k[:150]}')
PY
for p in reach keep; do [ $p = keep ] && k=--keep || k=; HOME=$PWD/home timeout 200 strace -f -e trace=%file,clone,clone3,vfork,execve -e signal=none -s 200 -o $p.trace "$b" $k "file://$PWD/www/$p.html" $p.png 1024 768 90 > $p.out 2>&1; echo "== $p rc $? $(grep -o 'its title is.*' $p.out | head -n 1) $(wc -l < $p.trace) lines"; python3 sum.py $p.trace; done
echo OPENS END
