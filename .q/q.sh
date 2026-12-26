#!/bin/bash
# what a page costs: the program of the native run in ./run over a few public pages, told nothing of whose browser it is; the highest use of each process
export GH_TOKEN
id=$(cat run); gh run download "$id" -R apology-is-policy/thylacine -n native-program -D prog || { echo "no program"; exit 1; }
f=$(find prog -name 'pagepaint.zst' | head -n 1); zstd -q -d "$f" -o pagepaint && chmod +x pagepaint
sudo apt-get update -q > /dev/null 2>&1; sudo apt-get install -y -q libgles2 libegl1 libharfbuzz-icu0 fonts-dejavu-core fonts-liberation > /dev/null 2>&1; ldd ./pagepaint | grep "not found" && exit 1
A="Mozilla/5.0 (X11; Linux aarch64) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/60.5 Safari/605.1.15"; b=$PWD/pagepaint; nproc
cat > watch.py <<'PY'
import os,sys,time,subprocess
out=open(sys.argv[1]+'.out','w'); p=subprocess.Popen(sys.argv[2:],stdout=out,stderr=out); top={}
def look():
    for d in os.listdir('/proc'):
        if not d.isdigit(): continue
        try:
            a=open(f'/proc/{d}/cmdline').read().split('\0')[0]
            role={'WebKitWebProcess':'page','WebKitNetworkProcess':'network'}.get(a) or ('browser' if a.endswith('/pagepaint') else None)
            if not role: continue
            s=dict(l.split(':',1) for l in open(f'/proc/{d}/status').read().splitlines() if ':' in l); n=len(os.listdir(f'/proc/{d}/fd'))
            now={'anon':int(s['RssAnon'].split()[0])//1024,'shared':int(s['RssShmem'].split()[0])//1024,'file':int(s['RssFile'].split()[0])//1024,'threads':int(s['Threads']),'files':n,'virtual':int(s['VmPeak'].split()[0])//1048576}
        except (OSError,KeyError,ValueError): continue
        t=top.setdefault(role,dict(now)); [t.__setitem__(k,max(t[k],v)) for k,v in now.items()]
t0=time.time()
while p.poll() is None: look(); time.sleep(.1)
said=[l for l in open(sys.argv[1]+'.out',errors='replace').read().splitlines() if 'pagepaint:' in l]
print(f'PAGE {sys.argv[1]} rc {p.returncode} {time.time()-t0:.1f}s | '+' | '.join(f'{r}: '+' '.join(f'{k} {v}' for k,v in top[r].items()) for r in sorted(top))+' | '+(said[-1][:140] if said else ''),flush=True)
PY
one() { python3 watch.py "$1" "$b" --agent "$A" "$2" "$1.png" 1280 900 40; }
one local "file://$PWD/reach.html"; one empty about:blank; one example https://example.com/
one wikipedia https://en.wikipedia.org/wiki/Operating_system; one mdn https://developer.mozilla.org/en-US/docs/Web/HTML; one hn https://news.ycombinator.com/
one github https://github.com/WebKit/WebKit; one bbc https://www.bbc.com/news; one map 'https://www.openstreetmap.org/#map=3/0/0'; one guardian https://www.theguardian.com/international
echo MEM END
