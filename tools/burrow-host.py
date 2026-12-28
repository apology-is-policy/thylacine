"""Compiles kernel files for the host with tools/host-tests/NAME.c, runs that over a few seeds, and, for
--mutants, once more with each fault planted, which must stop it. Loaded by path (importlib) from
test-burrow-ranges.py, test-burrow-files.py and test-user-tables.py.
"""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import importlib.util,re,subprocess,tempfile
ROOT=Path(__file__).resolve().parent.parent
spec=importlib.util.spec_from_file_location('host_sanitizer_cc',ROOT/'tools/host-sanitizer-cc.py');sanitizer_cc=importlib.util.module_from_spec(spec);spec.loader.exec_module(sanitizer_cc)
# Two headers read a register or an address that only the kernel has.
OVERRIDES=[('page.h',r'(#define KERNEL_DIRECT_MAP_BASE\s+)0x[0-9A-Fa-f]+ull',r'\g<1>0ull'),
           ('thread.h',r'__asm__ __volatile__\("mrs %0, tpidr_el1" : "=r"\(v\)\);','extern void *host_thread(void); v = (u64)(uintptr_t)host_thread();')]
SEEDS=range(1,7)
FAULT_SEEDS=range(1,31)     # until one stops it: some need three calls to meet at one place; clean over them all first
# a: the driver's options, declared there because the gates look for them in its text;
# kinds: how a clean run is started, by name, and how many things it counts; cut: a source that
# cannot be compiled whole, its path and what makes it one that can
def main(a,name,sources,kinds,mutants,cut={}):
    def original(f):return (ROOT/(cut[f][0] if f in cut else f'kernel/{f}.c')).read_text()
    def source(f,s):return cut[f][1](s) if f in cut else s
    a.logs.mkdir(parents=True,exist_ok=True)
    cc,extra=sanitizer_cc.select(a.logs,a.sanitize)
    with tempfile.TemporaryDirectory(prefix=name+'-') as tmp:
        tmp=Path(tmp);inc=tmp/'inc/thylacine';inc.mkdir(parents=True)
        for h,old,new in OVERRIDES:
            text,n=re.subn(old,new,(ROOT/'kernel/include/thylacine'/h).read_text());assert n==1,(h,n);(inc/h).write_text(text)
        flags=['-std=gnu11','-O1','-fno-builtin','-fno-stack-protector','-I',str(tmp/'inc')]+[x for d in ('kernel/include','arch/arm64','kernel') for x in ('-I',str(ROOT/d))]
        flags+=['-include',str(ROOT/'tools/host-tests/host-env/atomic_lse.h')]+extra+(sanitizer_cc.SANITIZE if a.sanitize else [])
        def compile_(src,obj,warn):sanitizer_cc.build([cc,'-c',str(src),'-o',str(obj)]+flags+warn,a.logs/(obj.stem+'-build.log'))
        def link(exe,objs):
            exe=tmp/exe;sanitizer_cc.build([cc,'-o',str(exe)]+[str(o) for o in objs]+extra+(sanitizer_cc.SANITIZE if a.sanitize else []),a.logs/(exe.name+'-link.log'));return exe
        def run(exe,label,seed,kind):
            r=subprocess.run([str(exe),str(seed)]+kinds[kind][0],capture_output=True,text=True,timeout=120);(a.logs/f'{label}.log').write_text(r.stdout+r.stderr);return r
        good={n:tmp/f'{n}.o' for n in sources+['harness']}
        with ThreadPoolExecutor(4) as pool:
            for n in cut:(tmp/(n+'.c')).write_text(source(n,original(n)))
            list(pool.map(lambda n:compile_(tmp/(n+'.c') if n in cut else ROOT/f'kernel/{n}.c' if n!='harness' else ROOT/f'tools/host-tests/{name}.c',good[n],['-w'] if n!='harness' else ['-Wall','-Wextra','-Werror','-Wno-unused-parameter']),good))
            exe=link('clean',good.values())
            def clean(leg):
                s,kind=leg;label=f'clean-{s}-{kind}';r=run(exe,label,s,kind);sanitizer_cc.check(label,r,None)
                return kind,f'PASS {label}: {r.stdout.strip()}',re.findall(r"(\d+) ([a-z' ]+)",r.stdout.split(';')[0])
            seen={}
            for kind,line,counts in pool.map(clean,[(s,k) for s in (range(100,100+a.seeds) if a.seeds else FAULT_SEEDS if a.mutants else SEEDS) for k in kinds]):
                print(line,flush=True)
                for n,what in counts:seen[kind,what]=seen.get((kind,what),0)+int(n)
            # What never happened in any run of a kind was not tested.
            assert len(seen)==sum(k[1] for k in kinds.values()) and all(seen.values()),[x for x,n in seen.items() if not n] or len(seen)
            def fault(m):
                label,f,old,new,kind,want=m;s=original(f);assert s.count(old)==1,(label,s.count(old))
                src=tmp/(label+'.c');src.write_text(source(f,s.replace(old,new)));obj=tmp/(label+'.o');compile_(src,obj,['-w']);bad=link(label,[obj if n==f else o for n,o in good.items()])
                for seed in FAULT_SEEDS:
                    r=run(bad,label,seed,kind)
                    if r.returncode:break
                if want.startswith('sanitizer: '):
                    if not a.sanitize:return f'SKIP {label}: only a sanitizer sees it'
                    try:sanitizer_cc.check(label,r,want.split(': ',1)[1],by_sanitizer=True)
                    except AssertionError:return f'MISS {label}: exit {r.returncode}, not {want!r}: {r.stderr[:200]!r}'
                    return f'PASS {label}: {want}'
                said=(r.stderr.strip().splitlines() or [''])[0]
                return f'PASS {label}: {said}' if r.returncode==1 and re.search(want,said) else f'MISS {label}: exit {r.returncode}, {said!r}, not {want!r}'
            missed=0
            for line in pool.map(fault,[m for m in mutants if re.search(a.only,m[0])] if a.mutants or a.only else []):
                missed+=line.startswith('MISS');print(line,flush=True)
            assert not missed,f'{missed} planted faults were not stopped by their own words'
