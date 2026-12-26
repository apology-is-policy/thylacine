# faults.py TREE LOGS I N: plants each I-th of N of faults.json in the kernel of TREE, builds it, boots it, and says which tests went red that the
# control has green (TREE/build/kernel is the control's build). Each fault names the tests that are to catch it.
import json,os,re,subprocess,sys,time
from pathlib import Path
T,LOGS,I,N=Path(sys.argv[1]).resolve(),Path(sys.argv[2]).resolve(),int(sys.argv[3]),int(sys.argv[4]); LOGS.mkdir(exist_ok=True); K=T/'build/kernel'
F=json.loads((Path(__file__).parent/'faults.json').read_text()); names=list(F)[I::N]
def build(): 
    r=subprocess.run(f'cmake --build {K} -j4 > {LOGS}/make 2>&1 && LLVM_PREFIX=/usr/lib/llvm-22 tools/regen-halls-symtab.sh {K} > {LOGS}/sym 2>&1 && test -s {K}/thylacine.bin',shell=True,cwd=T)
    if r.returncode: print('\n'.join(l[:200] for l in (LOGS/'make').read_text(errors='replace').splitlines() if 'error' in l)[:600],flush=True)
    return r.returncode==0   # the last fault's thylacine.bin is still there when a build fails
def boot(name):
    log=LOGS/f'{name}.log'; t=time.time(); out=open(log,'wb')
    p=subprocess.Popen(['tools/run-vm.sh','--cpus','4'],cwd=T,stdin=subprocess.DEVNULL,stdout=out,stderr=subprocess.STDOUT,env=dict(os.environ,THYLACINE_ACCEL='tcg',THYLACINE_NO_SHARE='1',QEMU='qemu-system-aarch64'))
    size,quiet,why=-1,time.time(),'the guest ended'
    while p.poll() is None:
        time.sleep(3); s=log.read_bytes()
        if re.search(rb'EXTINCTION:|^  phase:|^  tests: \d',s,re.M): time.sleep(2); why='the suite ended'; break
        if len(s)!=size: size,quiet=len(s),time.time()
        if time.time()-quiet>240: why='QUIET for 240 s'; break
        if time.time()-t>1500: why='1500 s'; break
    subprocess.run(['pkill','qemu-system']); p.wait(); s=log.read_text(errors='replace')
    for l in s.splitlines():
        if '[measure]' in l: print(f'{name} {l.strip()[:200]}',flush=True)
    red={}
    last=None
    for l in s.splitlines():
        m=re.search(r'\[test\] (\S+) \.\.\.',l)
        if m: last=m[1]; red.setdefault(last,'no verdict')
        if last and re.search(r'\bPASS\b',l): red.pop(last,None); 
        m=re.search(r'FAIL: (.*)',l)
        if m and last: red[last]=m[1][:140]
    tot=re.search(r'tests: \d+/\d+',s); ext=re.search(r'EXTINCTION: .*',s)
    if not tot: print(f'--- {name}: no total, the end of its log'); print('\n'.join(l[:200] for l in s.splitlines()[-45:]),flush=True)
    return red,f"{why}, {time.time()-t:.0f} s, {tot[0] if tot else 'no total'}"+(f", {ext[0][:120]}" if ext else '')
base,how=boot('control'); print(f'control: {len(base)} red, {how}',flush=True); print('control red: '+' '.join(t+('' if w=='no verdict' else '!') for t,w in base.items()),flush=True); bad=0
if 'no total' in how: sys.exit('the control has no total')
for n in names:
    f,ed,want=F[n]; p=T/f; old=p.read_text(); s=old
    for a,b in ed:
        if s.count(a)!=1: print(f'{n}: NOT PLANTED ({s.count(a)})',flush=True); bad=1; break
        s=s.replace(a,b)
    else:
        p.write_text(s); ok=build()
        if ok: red,how=boot(n)
        p.write_text(old)
        if not ok: print(f'{n}: DOES NOT BUILD',flush=True); bad=1; continue
        new={t:w for t,w in red.items() if t not in base}; wanted=[w.split(' ')[0] for w in want.split(', ')]
        hit=[t for t in new if t in wanted]
        print(('OK   ' if hit else 'MISS ')+f"{n}: {how}; red here only: "+'; '.join(f'{t} ({w})' for t,w in list(new.items())[:5])+('' if hit else f'; wanted {want}'),flush=True); bad|=not hit
sys.exit(bad)
