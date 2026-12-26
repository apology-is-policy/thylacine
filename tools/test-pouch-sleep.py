#!/usr/bin/env python3
"""Exercise Pouch's clock_nanosleep and __timedwait against a kernel whose clocks the test moves."""
if not __debug__:raise SystemExit(__file__+': run without -O or PYTHONOPTIMIZE: its verdicts are asserts')
import argparse,hashlib,json,platform,re,subprocess
from pathlib import Path
SLEEP,WAIT='src/time/clock_nanosleep.c','src/thread/__timedwait.c'
# Each fault, and the cases that have to turn red for it.
MUTANTS={
 'interval-on-the-named-clock':(SLEEP,'\t\tclk = CLOCK_MONOTONIC;\n','',['interval-wall-steps-back','interval-wall-steps-forward']),
 'no-carry':(SLEEP,'\t\t\tdl.tv_sec++;\n','',['interval-carries']),
 'interval-overflows':(SLEEP,'req->tv_sec < THYLA_SLEEP_MAX_S\n\t\t\t? req->tv_sec : THYLA_SLEEP_MAX_S','(long)((unsigned long)req->tv_sec + 0UL) == LONG_MAX ? LONG_MIN : req->tv_sec',['for-ever']),
 'left-overflows':(SLEEP,'\tif (s > THYLA_SLEEP_MAX_S) s = THYLA_SLEEP_MAX_S;\n','\tif (s > THYLA_SLEEP_MAX_S) return -1;\n',['time-of-day-for-ever']),
 'chunk-too-long':(SLEEP,'3000000000LL','4000000000LL',['three-hours']),
 'negative-second':(SLEEP,'\tif (req->tv_sec < 0) return EINVAL;\n','\tif (req->tv_sec < 0) return 0;\n',['refused']),
 'rem-of-a-time':(SLEEP,'if (rem && !(flags & TIMER_ABSTIME))','if (rem)',['time-of-day-interrupted']),
 'no-cancellation-point':(SLEEP,'__syscall_cp(SYS_torpor_wait','__syscall(SYS_torpor_wait',['a-cancellation-point']),
 'hour-is-a-timeout':(WAIT,'return r == -ETIMEDOUT ? 0 : r;','return r;',['wait-over-an-hour']),
 'more-than-the-hour':(WAIT,'to->tv_sec >= 3600L','to->tv_sec > 3600L',['wait-just-over-an-hour']),
 'hour-hides-the-interrupt':(WAIT,'return r == -ETIMEDOUT ? 0 : r;','(void)r; return 0;',['wait-interrupted']),
 'rounded-down':(WAIT,'(to->tv_nsec + 999) / 1000','to->tv_nsec / 1000',['wait-not-before-its-time']),
}
p=argparse.ArgumentParser(description=__doc__);p.add_argument('musl',type=Path);p.add_argument('output',type=Path);p.add_argument('--cc',default='/opt/homebrew/opt/llvm/bin/clang');p.add_argument('--mutant',choices=sorted(MUTANTS));a=p.parse_args();r=Path(__file__).resolve().parent.parent
a.output.mkdir(parents=True,exist_ok=False);inputs=[Path(__file__),r/'tools/host-tests/pouch-sleep.c']
def one(path,pattern):
 found=re.findall(pattern,path.read_text());assert len(found)==1,(path,pattern,found);return found[0]
kern=r/'kernel/include/thylacine/syscall.h';torpor=r/'kernel/include/thylacine/torpor.h';bits=a.musl/'arch/aarch64/bits/syscall.h.in';inputs+=[kern,torpor,bits]
limit=one(torpor,r'(?m)^#define TORPOR_MAX_TIMEOUT_US\s+\((60ull \* 60ull \* 1000000ull)\)$').replace('ull','L')
defs=['-DKERNEL_SYS_TORPOR_WAIT='+one(kern,r'\bSYS_TORPOR_WAIT\s*=\s*(\d+)'),'-DKERNEL_SYS_CLOCK_GETTIME='+one(kern,r'\bSYS_CLOCK_GETTIME\s*=\s*(\d+)'),'-DKERNEL_MAX_US=(%s)'%limit,
 '-DSYS_torpor_wait='+one(bits,r'(?m)^#define __NR_torpor_wait\s+(\d+)'),'-DSYS_clock_gettime='+one(bits,r'(?m)^#define __NR_clock_gettime\s+(\d+)')]
m=MUTANTS.get(a.mutant)
for source,dest in [(SLEEP,'sleep-under-test.c'),(WAIT,'timedwait-under-test.c')]:
 f=a.musl/source;inputs.append(f);s=f.read_text()
 for h in ['"syscall.h"','"futex.h"','"pthread_impl.h"','<time.h>','<errno.h>','<pthread.h>']:s=re.sub(r'(?m)^#include '+re.escape(h),'/* host boundary */',s)
 if m and source==m[0]:
  assert s.count(m[1])==1,m;s=s.replace(m[1],m[2])
 (a.output/dest).write_text(s)
(a.output/'inputs.json').write_text(json.dumps({str(p):hashlib.sha256(p.read_bytes()).hexdigest() for p in inputs},indent=2)+'\n')
sdk=['-isysroot',subprocess.check_output(['xcrun','--show-sdk-path'],text=True).strip()] if platform.system()=='Darwin' else []
for opt in ('0','2'):
 exe=a.output.resolve()/('test-O'+opt);cmd=[a.cc,*sdk,'-O'+opt,'-g','-fsanitize=address,undefined','-Wall','-Wextra','-Werror','-Wno-sign-compare',*defs,'-I'+str(a.output.resolve()),str(inputs[1]),'-o',str(exe)]
 (a.output/f'compile-O{opt}.json').write_text(json.dumps(cmd)+'\n')
 with (a.output/f'compile-O{opt}.log').open('w') as log:subprocess.run(cmd,stdout=log,stderr=subprocess.STDOUT,check=True)
 result=subprocess.run([str(exe)],capture_output=True,text=True,timeout=60);(a.output/f'run-O{opt}.log').write_text(result.stdout+result.stderr);print(result.stdout,end='')
 assert 'AddressSanitizer' not in result.stderr and 'runtime error:' not in result.stderr
 assert result.returncode==(1 if a.mutant else 0)
 red=re.findall(r'(?m)^FAIL (.*)$',result.stdout)
 assert not a.mutant or set(m[3])<=set(red),(a.mutant,red)
