# hosts9.py TREE LOGS I N: every I-th of N of the host programs through the tree's own tools/test-host-checkers.sh, which knows each one's modes; one that is not judged is a red.
import os,subprocess,sys
from pathlib import Path
T,LOGS,I,N=Path(sys.argv[1]).resolve(),Path(sys.argv[2]).resolve(),int(sys.argv[3]),int(sys.argv[4]); LOGS.mkdir(exist_ok=True); L='/usr/lib/llvm-22'
env=dict(os.environ,LLVM_PREFIX=L,CC=L+'/bin/clang',ASAN_SYMBOLIZER_PATH=L+'/bin/llvm-symbolizer',TSAN_SYMBOLIZER_PATH=L+'/bin/llvm-symbolizer',UBSAN_SYMBOLIZER_PATH=L+'/bin/llvm-symbolizer')
def lines(all): return [x for x in all[:-12] if 'FAIL' in x or 'rror' in x or 'NOT SEEN' in x][:20]+all[-12:]      # the reds may be far above the end
bad=0; mine=(Path(__file__).parent/'hosts.txt').read_text().split()[I::N]; judged=0
for name in mine:
    f=T/f'tools/test-{name}.py'
    if not f.is_file(): print(f'SKIP {name}: not in this tree',flush=True); judged+=1; continue
    if "add_argument('musl'" in f.read_text() or 'add_argument("musl"' in f.read_text(): print(f'SKIP {name}: wants the musl tree',flush=True); judged+=1; continue
    r=subprocess.run(['bash','tools/test-host-checkers.sh','--logs',str(LOGS/name),'test-'+name],cwd=T,env=env,capture_output=True,text=True)
    line=next((x for x in r.stdout.splitlines() if ' rc=' in x),'no verdict line'); judged+=1
    print(('PASS ' if r.returncode==0 else 'FAIL ')+f'{name}: {line}',flush=True)
    if r.returncode:
        bad=1; o=LOGS/name/f'test-{name}.out'; print('\n'.join('    '+x[:220] for x in (lines(o.read_text(errors='replace').splitlines()) if o.is_file() else r.stderr.splitlines()[-6:])),flush=True)
print(f'SUMMARY {judged} of {len(mine)} judged, {"red" if bad else "green"}'); sys.exit(bad)
