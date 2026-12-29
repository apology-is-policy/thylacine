#!/usr/bin/env python3
# wheel.py wheel <none|old|never|cursor> <first seed> <how many>: the random test of the wheel in Normal mode (tools/follow.rs) in halcyond's tests; with a fault the seeds have to find it
# wheel.py wheel land<none|nohold|end|nopull> ...: the same for the_wheel_and_what_lands_may_share_a_frame, with many seeds
# wheel.py wheel rows<none|first> ...: for a_row_that_has_left_is_shown_once_before_the_repaint_too; esc<none|nopull>: for a_notch_may_come_before_the_frame_that_shows_the_cursor
import json,os,re,subprocess,sys,time
from concurrent.futures import ThreadPoolExecutor
_,_,plant,first,many=sys.argv; first,many=int(first),int(many)
P='usr/halcyond/src/tile.rs'; s=open(P).read()
def sub(a,b):
    global s
    assert s.count(a)==1,(s.count(a),a[:70]); s=s.replace(a,b)
T='tile::tests::dbg_x'
G='std::env::var("FROM").unwrap().parse::<u32>().unwrap()'
def many_seeds(name,seeds,steps,premise,said):
    global s,T
    T='tile::tests::'+name; i=s.index('    fn '+name+'('); j=s.index('\n    }\n',i); b=s[i:j]
    for a,c in [('for seed in 1..=%du32 {'%seeds,'for seed in [%s] {'%G),('for k in 0..%d {'%steps[0],'for k in 0..%d {'%steps[1])]:
        assert b.count(a)==1,a; b=b.replace(a,c)
    b,k=re.subn(r'        assert!\(%s && [^\n]*'%re.escape(premise),lambda m:'        std::eprintln!("STOPS %s"); let _ = (%s);'%(said,', '.join(re.findall(r'\w+(?= > )',m.group(0)))),b); assert k==1
    s=s[:i]+b+s[j:]
if plant.startswith('rows'):
    plant=plant[4:]; many_seeds('a_row_that_has_left_is_shown_once_before_the_repaint_too',6,(20,40),'torn > 100','{torn} {bare} {picked}')
    if plant=='first':
        p='usr/halcyond/src/transcript.rs'; t=open(p).read(); a='self.rows_left.saturating_add(self.rows_here() as u64)'; assert t.count(a)==1; open(p,'w').write(t.replace(a,'self.rows_left'))
elif plant.startswith('esc'):
    plant=plant[3:]; many_seeds('a_notch_may_come_before_the_frame_that_shows_the_cursor',8,(30,90),'above > 40','{above} {below} {within}')
    if plant=='nopull': sub('        if drawn.is_some_and(|(key, item, _)| key != GRID_KEY || !empty(item)) {\n            was = nearest','        if false {\n            was = nearest')
elif plant.startswith('land'):
    plant=plant[4:]; T='tile::tests::the_wheel_and_what_lands_may_share_a_frame'; env='std::env::var("FROM").unwrap().parse::<u32>().unwrap()'
    sub('for seed in 1..=12u32 {','for seed in [%s] {' % env); s,k=re.subn(r'        assert!\(up > 60 && [^\n]*\n','        std::eprintln!("STOPS {up} {down} {to_the_end}"); let _ = (stood, dropped);\n',s); assert k==1
    sub('for k in 0..40 {','for k in 0..120 {')
    if plant=='nohold': sub('        let holds = su > 0;\n','        let holds = su > 0 && mark.is_none();\n')
    if plant=='end': sub('            was = now.saturating_add(was.saturating_sub(held.scroll_up));\n','')
    if plant=='nopull': sub('        if drawn.is_some_and(|(key, item, _)| key != GRID_KEY || !empty(item)) {\n            was = nearest','        if false {\n            was = nearest')
else: sub('    /// A tile with what is higher than its view: a picture',open('tools/follow.rs').read()+'\n    /// A tile with what is higher than its view: a picture')
if plant=='never': sub('if over(to) && !over(su) {','if false {')
if plant=='cursor': sub('rows, out, None','rows, cursor, None')
if plant=='old': sub('rows, out, None','rows, cursor, None'); sub('if was.min(su) < at && at < was.max(su) {','if edge != was {'); sub('(at, out)','(at, cursor)')
open(P,'w').write(s)
host=re.search(r'host: (\S+)',subprocess.run(['rustc','-vV'],stdout=subprocess.PIPE,text=True).stdout).group(1)
E=dict(os.environ,CARGO_PROFILE_RELEASE_DEBUG_ASSERTIONS='true',CARGO_PROFILE_RELEASE_OVERFLOW_CHECKS='true')
r=subprocess.run(['cargo','test','--release','--no-run','--message-format=json','--offline','--locked','--target',host,'--no-default-features','--lib','-p','halcyond'],cwd='usr',env=E,stdout=subprocess.PIPE,text=True)
exe=[m['executable'] for m in map(json.loads,filter(lambda l:l.startswith('{'),r.stdout.splitlines())) if m.get('executable')]
if r.returncode or len(exe)!=1: print(r.stdout[-6000:]); sys.exit('BAD build')
print('built',flush=True)
def one(seed):
    t=time.time()
    try: o=subprocess.run([exe[0],'--exact',T,'--nocapture'],env=dict(os.environ,FROM=str(seed),MANY='1'),stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=300)
    except subprocess.TimeoutExpired: return seed,'time','',(0,0,0),time.time()-t
    x=o.stdout.decode('utf8','replace'); m=re.search(r'panicked at[^\n]*\n(.*)',x,re.S); st=re.search(r'^STOPS (\d+) (\d+) (\d+)',x,re.M)
    return seed,'ok' if o.returncode==0 and '1 passed' in x else 'red',(m.group(1)[:500] if m else x[-300:]),tuple(map(int,st.groups())) if st else (0,0,0),time.time()-t
n={'ok':0,'red':0,'time':0}; a=b=e=0; kinds={}
with ThreadPoolExecutor(os.cpu_count()) as p:
    for seed,v,x,st,t in p.map(one,range(first,first+many)):
        n[v]+=1; a+=st[0]; b+=st[1]; e+=st[2]
        if v!='ok': print('seed',seed,v,f'{t:.0f}s',x.replace('\n',' '),flush=True); k=x.split(' ')[0]; kinds[k]=kinds.get(k,0)+1
print('END',plant,n,'stops at the cursor',a,'at the row between',b,'past a row of no height',e,kinds)
sys.exit((n['red']>0 or n['time']>0) if plant=='none' else n['red']==0)
