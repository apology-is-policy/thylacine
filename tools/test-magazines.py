#!/usr/bin/env python3
"""Actual per-CPU magazine bodies (mm/magazines.c, structs and sizes from
mm/magazines.h) under ThreadSanitizer: three CPUs churn their own sets while a
fourth runs magazines_drain_all and magazines_held_pages. Clean: no race report, no page handed to two
owners, every page back in the zone exactly once. Each mutant drops one side's
lock and must draw a TSan race report, and so must the pre-lock bodies (source and
header of the tree at PRE_LOCK, read with git); the others make the last try before a
refusal refuse with pages free, or forget what a page says of itself (PG_CLEAN). --mutants runs them all. --source models any other
copy of magazines.c, with the header it was written for (--header), and must fail. Host doubles: zone, CPU id, spinlocks; an IRQ
mask excludes nothing on a peer CPU. Not an ARM memory model.
"""
from pathlib import Path
import argparse,json,os,re,shutil,subprocess,tempfile,importlib.util
ROOT=Path(__file__).resolve().parent.parent
spec=importlib.util.spec_from_file_location('progress_fixture',ROOT/'tools/test-9p-client-progress.py');helper=importlib.util.module_from_spec(spec);spec.loader.exec_module(helper)
LLVM_CC=Path(os.environ.get('LLVM_PREFIX','/opt/homebrew/opt/llvm'))/'bin/clang'
NAMES=['magazines_init','my_cpu','mag_refill','mag_drain','mag_alloc','mag_free','magazines_drain_all']
BY_ORDER=['order_to_mag_idx','mag_idx_to_order']   # only in a source with a magazine for each of two orders
LAST_TRY=['mag_short','mag_alloc_last']   # not in the older source
HELD=['magazines_held_pages']
FINDS=['mag_finds_last']
DEFINED=re.compile(r'^[A-Za-z][\w \t*]*?(\w+)\([^;{}]*\)\s*\{',re.M)
DEFINES=['MAGAZINE_SIZE']
BY_ORDER_DEFINES=['MAG_IDX_ORDER_4K','MAG_IDX_ORDER_2M','NUM_MAG_ORDERS']
TSAN_EXIT=66
# The tree before vote 16 gave each CPU's set its lock: the race the lock closed.
PRE_LOCK='b057de8eb'
# (label, function, old, new): each removes one side of the exclusion.
MUTANTS=[
 ('drain-unlocked','magazines_drain_all','spin_lock_irqsave(&pc->lock)','spin_lock_irqsave(NULL)'),
 ('alloc-unlocked','mag_alloc','    spin_lock(&pc->lock);\n','\n'),
 ('free-unlocked','mag_free','    spin_lock(&pc->lock);\n','\n'),
 ('held-unlocked','magazines_held_pages','spin_lock_irqsave(&pc->lock)','spin_lock_irqsave(NULL)'),
]
# The same for the last try: with one side gone an allocator is refused while pages lie parked.
REFUSALS=[
 ('last-try-no-drain','mag_alloc_last','    magazines_drain_all();\n',''),
 ('last-try-own-alone','mag_alloc_last','    magazines_drain_all();\n',
  '    struct percpu_data *pc = &g_percpu[my_cpu()];\n    spin_lock(&pc->lock);\n'
  '    while (pc->mag.count > 0) buddy_free(&g_zone0, pc->mag.entries[--pc->mag.count], 0);\n    spin_unlock(&pc->lock);\n'),
 ('look-no-drain','mag_finds_last','    magazines_drain_all();\n',''),
 ('refill-parks','mag_refill','mag_short() ? 1 : MAGAZINE_SIZE / 2','MAGAZINE_SIZE / 2'),
 ('free-parks','mag_free','    if (mag_short()) {\n','    if (0) {\n'),
]
# A page that is parked, or taken from there, goes on saying whether it is clean.
WORDS=[
 ('free-forgets-the-word','mag_free','page_becomes(p, 0);','p->flags = 0;'),
 ('alloc-forgets-the-word','mag_alloc','page_becomes(p, PG_KERNEL);','p->flags = PG_KERNEL;'),
]
FULL_POOL='84'   # as many as permits: a short zone
def unlock_too(label,body):
    # The matching releases go with the dropped acquire.
    if label in('drain-unlocked','held-unlocked'):return body.replace('spin_unlock_irqrestore(&pc->lock, s)','spin_unlock_irqrestore(NULL, s)')
    if label in('alloc-unlocked','free-unlocked'):return body.replace('spin_unlock(&pc->lock);','')
    return body
def model(source,header,mutant=None):
    last='mag_alloc_last' in source;two='order_to_mag_idx' in source;held='magazines_held_pages' in source;finds='mag_finds_last' in source
    names=LAST_TRY[:1]*last+BY_ORDER*two+NAMES+LAST_TRY[1:]*last+HELD*held+FINDS*finds
    # A function the harness does not know would be missing from the model without a word.
    extra=set(DEFINED.findall(source))^set(names);assert not extra,('not in the model, or not in the source',sorted(extra))
    bodies={n:helper.function(source,n) for n in names}
    assert not last or source.count('static u32 g_mag_short;')==1
    if mutant:
        label,fn,old,new=mutant
        assert bodies[fn].count(old)==1,(label,old)
        bodies[fn]=unlock_too(label,bodies[fn].replace(old,new))
    defs=[]
    for d in DEFINES+BY_ORDER_DEFINES*two:
        m=re.search(r'^#define\s+'+d+r'\s+(\S+)',header,re.M);assert m,d;defs.append(f'#define {d} {m.group(1)}')
    structs=[]
    for s in ('struct magazine {','struct percpu_data {'):
        i=header.index(s);structs.append(header[i:header.index('};',i)+2])
    t=(ROOT/'tools/host-tests/magazines.c').read_text()
    page=(ROOT/'kernel/include/thylacine/page.h').read_text()
    flags=re.findall(r'^#define PG_(?:KERNEL|CLEAN) .*?\)',page,re.M);becomes=re.findall(r'^static inline void page_becomes\(.*\}$',page,re.M)
    assert len(flags)==2 and len(becomes)==1,(flags,becomes)
    for k,v in (('/* PAGE_FLAGS */','\n'.join(flags)),('/* PAGE_BECOMES */','__attribute__((unused)) '+becomes[0]),   # an older source does not know it
                ('/* MAGAZINE_DEFINES */','\n'.join(defs)),('/* MAGAZINE_STRUCTS */','\n'.join(structs)),
                ('/* MAGAZINE_BODIES */',('static u32 g_mag_short;\n' if last else '#define NO_LAST_TRY\n')+('' if held else '#define NO_HELD\n')+('' if finds else '#define NO_FINDS\n')+
                 '\n\n'.join(bodies[n] for n in names))):
        assert t.count(k)==1,k;t=t.replace(k,v)
    return t
def main():
    p=argparse.ArgumentParser();p.add_argument('--logs',type=Path,required=True);p.add_argument('--mutants',action='store_true')
    p.add_argument('--source',type=Path,help='a magazines.c to model instead of the tree\'s; the run must then FAIL')
    p.add_argument('--header',type=Path,help='the magazines.h that --source was written for (default: the tree\'s)');p.add_argument('--iters',default='4000')
    a=p.parse_args();a.logs.mkdir(parents=True,exist_ok=True)
    source=(a.source or ROOT/'mm/magazines.c').read_text();header=(a.header or ROOT/'mm/magazines.h').read_text()
    pre,pre_header=(subprocess.run(['git','-C',str(ROOT),'show',f'{PRE_LOCK}:mm/magazines.{x}'],capture_output=True,text=True,check=True).stdout for x in 'ch')
    assert 'spin_lock(&pc->lock)' not in pre and 'spin_lock(&pc->lock)' in (ROOT/'mm/magazines.c').read_text(),'PRE_LOCK is not the pre-lock tree'
    cc=os.environ.get('CC') or (str(LLVM_CC) if LLVM_CC.exists() else 'clang')
    sdk=subprocess.run(['xcrun','--show-sdk-path'],capture_output=True,text=True) if shutil.which('xcrun') else None
    env=dict(os.environ,TSAN_OPTIONS=f'abort_on_error=0 halt_on_error=0 exitcode={TSAN_EXIT}')
    # (name, mutant, the magazines.c it models, whether it must race, pages in the zone)
    legs=[('source' if a.source else 'clean',None,source,bool(a.source),'512')]
    if not a.source:legs+=[('clean-full',None,source,False,FULL_POOL)]
    if a.mutants and not a.source:
        legs+=[(m[0],m,source,True,'512') for m in MUTANTS]+[('pre-lock-'+PRE_LOCK,None,pre,True,'512')]
        legs+=[(m[0],m,source,None,FULL_POOL) for m in REFUSALS]+[(m[0],m,source,'words','512') for m in WORDS]
    with tempfile.TemporaryDirectory(prefix='magazines-') as tmp:
        for name,mut,body,must_race,pool in legs:
            f=Path(tmp)/(name+'.c');f.write_text(model(body,pre_header if body is pre else header,mut));exe=f.with_suffix('')
            cmd=[cc,'-std=c11','-O1','-g','-Wall','-Wextra','-Werror','-fsanitize=thread',str(f),'-o',str(exe)]
            if sdk and sdk.returncode==0:cmd+=['-isysroot',sdk.stdout.strip()]
            (a.logs/(name+'-command.json')).write_text(json.dumps(cmd)+'\n')
            with (a.logs/(name+'-build.log')).open('wb') as out:subprocess.run(cmd,stdout=out,stderr=subprocess.STDOUT,check=True)
            # A binary TSan never instrumented reports nothing; that silence is not a pass.
            nm=subprocess.run(['nm',str(exe)],capture_output=True,text=True).stdout
            assert '__tsan_' in nm,(name,'not instrumented')
            r=subprocess.run([str(exe),a.iters,pool],capture_output=True,text=True,timeout=600,env=env)
            out=r.stdout+r.stderr;(a.logs/(name+'.log')).write_text(out)
            races=out.count('WARNING: ThreadSanitizer: data race');summary=[l for l in out.splitlines() if l.startswith('summary ')]
            # A mutant's race can corrupt the list and crash the run before its summary; the
            # report is what the leg asks for. A control has no such excuse.
            assert summary or (must_race and races),(name,'no summary: the run did not finish',r.returncode)
            if must_race=='words':
                assert r.returncode==6 and not races and not re.search(r'words=0\b',summary[0]),(name,'expected a page that forgot what it said',r.returncode,summary)
                print(f'PASS {name}: a page forgot what it said; {summary[0]}',flush=True)
            elif must_race:
                assert races and r.returncode in (TSAN_EXIT,3),(name,'expected a race report',r.returncode,summary)
                print(f'PASS {name}: {races} race report(s); {summary[0] if summary else "the race crashed it first"}',flush=True)
            elif must_race is None:
                # The threads may meet the fault or not; the scene that is played for it has to.
                assert r.returncode==4 and not races and re.search(r'scenes=[1-3]\b',summary[0]),(name,'expected a refused scene and no race',r.returncode,summary)
                print(f'PASS {name}: refused with pages parked; {summary[0]}',flush=True)
            else:
                assert r.returncode==0 and not races and 'ThreadSanitizer' not in out,(name,r.returncode,races,summary)
                print(f'PASS {name}: no race; {summary[0]}',flush=True)
if __name__=='__main__':main()
