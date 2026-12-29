#!/usr/bin/env python3
# wheel.py wheel <none|old|never|cursor> <first seed> <how many>: the random test of the wheel in Normal mode (tools/follow.rs) in halcyond's tests; with a fault the seeds have to find it
import json,os,re,subprocess,sys,time
from concurrent.futures import ThreadPoolExecutor
_,_,plant,first,many=sys.argv; first,many=int(first),int(many)
P='usr/halcyond/src/tile.rs'; s=open(P).read()
def sub(a,b):
    global s
    assert s.count(a)==1,(s.count(a),a[:70]); s=s.replace(a,b)
sub('    /// A tile with what is higher than its view: a picture',open('tools/follow.rs').read()+'\n    /// A tile with what is higher than its view: a picture')
if plant=='never': sub('if over(to) && !over(su) {','if false {')
if plant=='cursor': sub('for stop in [cursor, out] {','for stop in [cursor] {')
if plant=='old': sub('if over(to) && !over(su) {','if edge != was && over(to) && !over(su) {'); sub('for stop in [cursor, out] {','for stop in [cursor] {'); sub('if was.min(su) < at && at < was.max(su) {','if true {')
open(P,'w').write(s)
host=re.search(r'host: (\S+)',subprocess.run(['rustc','-vV'],stdout=subprocess.PIPE,text=True).stdout).group(1)
E=dict(os.environ,CARGO_PROFILE_RELEASE_DEBUG_ASSERTIONS='true',CARGO_PROFILE_RELEASE_OVERFLOW_CHECKS='true')
r=subprocess.run(['cargo','test','--release','--no-run','--message-format=json','--offline','--locked','--target',host,'--no-default-features','--lib','-p','halcyond'],cwd='usr',env=E,stdout=subprocess.PIPE,text=True)
exe=[m['executable'] for m in map(json.loads,filter(lambda l:l.startswith('{'),r.stdout.splitlines())) if m.get('executable')]
if r.returncode or len(exe)!=1: print(r.stdout[-6000:]); sys.exit('BAD build')
print('built',flush=True)
def one(seed):
    t=time.time()
    try: o=subprocess.run([exe[0],'--exact','tile::tests::dbg_x','--nocapture'],env=dict(os.environ,FROM=str(seed),MANY='1'),stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=300)
    except subprocess.TimeoutExpired: return seed,'time','',(0,0),time.time()-t
    x=o.stdout.decode('utf8','replace'); m=re.search(r'panicked at[^\n]*\n(.*)',x,re.S); st=re.search(r'^STOPS (\d+) (\d+)',x,re.M)
    return seed,'ok' if o.returncode==0 and '1 passed' in x else 'red',(m.group(1)[:500] if m else x[-300:]),tuple(map(int,st.groups())) if st else (0,0),time.time()-t
n={'ok':0,'red':0,'time':0}; a=b=0; kinds={}
with ThreadPoolExecutor(os.cpu_count()) as p:
    for seed,v,x,st,t in p.map(one,range(first,first+many)):
        n[v]+=1; a+=st[0]; b+=st[1]
        if v!='ok': print('seed',seed,v,f'{t:.0f}s',x.replace('\n',' '),flush=True); k=x.split(' ')[0]; kinds[k]=kinds.get(k,0)+1
print('END',plant,n,'stops at the cursor',a,'at the row between',b,kinds)
sys.exit((n['red']>0 or n['time']>0) if plant=='none' else n['red']==0)
