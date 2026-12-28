# hosts.py TREE LOGS I N: every I-th of N of the host programs, clean and with each of its faults, under its sanitizers (clang 22 on Linux)
import re,subprocess,sys,time,os
from pathlib import Path
T,LOGS,I,N=Path(sys.argv[1]).resolve(),Path(sys.argv[2]).resolve(),int(sys.argv[3]),int(sys.argv[4]); LOGS.mkdir(exist_ok=True); L='/usr/lib/llvm-22'
env=dict(os.environ,LLVM_PREFIX=L,CC=L+'/bin/clang',COLUMNS='10000',ASAN_SYMBOLIZER_PATH=L+'/bin/llvm-symbolizer',TSAN_SYMBOLIZER_PATH=L+'/bin/llvm-symbolizer',UBSAN_SYMBOLIZER_PATH=L+'/bin/llvm-symbolizer')
bad=0
def run(name,leg,args):
    global bad
    t=time.time(); r=subprocess.run([sys.executable,'-I',str(T/f'tools/test-{name}.py')]+args,cwd=T,env=env,capture_output=True,text=True); o=(r.stdout+r.stderr).splitlines()
    (LOGS/f'{name}-{leg}.log').write_text('\n'.join(o)); n=sum(l.startswith('PASS') for l in o)
    if r.returncode:
        for a in args:
            for b in (sorted(Path(a).glob('*build.log')) if os.path.isdir(a) else []): print('\n'.join(f'{b.name}: {x[:240]}' for x in b.read_text(errors='replace').splitlines() if 'error:' in x)[:1500],flush=True)
    print(f"{'PASS' if r.returncode==0 else 'FAIL'} {name} {leg}: rc {r.returncode}, {n} PASS lines, {time.time()-t:.0f} s"+('' if r.returncode==0 else ' | '+' | '.join(x[:200] for x in ([y for y in o if y.startswith(('NOT SEEN','FAIL'))][:40] or o[-3:]))),flush=True); bad|=r.returncode!=0
names=[n for n in (Path(__file__).parent/'hosts.txt').read_text().split()]
for name in names[I::N]:
    u=subprocess.run([sys.executable,'-I',str(T/f'tools/test-{name}.py'),'--help'],env=env,capture_output=True,text=True).stdout.splitlines()[0]
    if ' musl ' in u+' ': print(f'SKIP {name}: wants the musl tree',flush=True); continue
    if '--logs ' in u:
        s=['--sanitize'] if '--sanitize' in u else []
        run(name,'clean',['--logs',str(LOGS/f'{name}.c')]+s)
        if '--mutants' in u: run(name,'mutants',['--logs',str(LOGS/f'{name}.m')]+s+['--mutants'])
        continue
    m=re.search(r'--mutant \{([^}]*)\}',u); legs=['clean']+(m[1].split(',') if m else [])
    for leg in legs: run(name,leg,[str(LOGS/f'{name}-{leg}'),'--cc',L+'/bin/clang']+(['--mutant',leg] if leg!='clean' else []))
sys.exit(bad)
