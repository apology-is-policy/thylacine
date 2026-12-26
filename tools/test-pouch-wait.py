#!/usr/bin/env python3
"""Exercise Pouch's waits for a child, system, pclose, tcdrain, and the calls that nothing here answers
(tmpnam, tempnam, times, sbrk, a signal at the end of an aio request) against a mocked kernel."""
if not __debug__:raise SystemExit(__file__+': run without -O or PYTHONOPTIMIZE: its verdicts are asserts')
import argparse,hashlib,json,platform,re,subprocess
from pathlib import Path
FILES={'process':'src/process/_pouch_process.c','waitpid':'src/process/waitpid.c','wait':'src/process/wait.c','wait4':'src/linux/wait4.c','wait3':'src/linux/wait3.c',
 'tcdrain':'src/termios/tcdrain.c','pclose':'src/stdio/pclose.c','tmpnam':'src/stdio/tmpnam.c','tempnam':'src/stdio/tempnam.c',
 'system':'src/process/system.c','times':'src/time/times.c','sbrk':'src/linux/sbrk.c','aio':'src/aio/aio.c','lio':'src/aio/lio_listio.c'}
# Of the aio files, what is asked before anything is queued.
CUT={'aio':r'(?ms)^static int submit\(.*?(?=^\tstruct aio_queue \*q = )','lio':r'(?ms)^struct lio_state \{.*?^\};\n|^int lio_listio\(.*?(?=^\tif \(mode == LIO_WAIT\) \{)'}
TAIL={'aio':'\treturn queued(cb, op);\n}\n','lio':'\tfree(st);\n\treturn 0;\n}\n'}
# Each fault, and the cases that have to turn red for it.
MUTANTS={
 'never-a-cancellation-point':('process','cp ? __syscall_cp(','(cp && 0) ? __syscall_cp(',['cancellation-points']),
 'always-a-cancellation-point':('process','cp ? __syscall_cp(','(cp || 1) ? __syscall_cp(',['none-as-musl-has-it','pclose-has-the-status']),
 'waitpid-is-none':('waitpid','options, 1)','options, 0)',['cancellation-points']),
 'wait4-is-one':('wait4','options, 0)','options, 1)',['none-as-musl-has-it']),
 'cancellation-is-no-child':('process',' || r == -ECANCELED','',['told-of-a-cancellation']),
 'interrupt-is-no-child':('process','r == -EINTR || ','',['interrupted','pclose-waits-on-behind-a-signal']),
 'status-of-nobody':('process','\tif (r == 0) return 0;','\tif (status) *status = word;\n\tif (r == 0) return 0;',['nobody-yet']),
 'continued-unmapped':('process','if (options & WCONTINUED) tf |= POUCH_WAIT_CONTINUED;','tf |= options & WCONTINUED;',['options']),
 'rusage-as-it-was':('wait4','if (r > 0 && ru) memset(ru, 0, sizeof *ru);','(void)ru;',['none-as-musl-has-it']),
 'pclose-gives-up-at-a-signal':('pclose',' && errno == EINTR','&& 0',['pclose-waits-on-behind-a-signal']),
 'pclose-is-a-cancellation-point':('pclose','&status, 0, 0)','&status, 0, 1)',['pclose-has-the-status']),
 'pclose-waits-before-it-closes':('pclose','\tfclose(f);\n','\t(void)waitpid(pid, 0, 0);\n\tfclose(f);\n',['pclose-has-the-status']),
 'pclose-says-garbage':('pclose','return r < 0 ? -1 : status;','return r < 0 ? 0 : status;',['pclose-without-a-child']),
 'tcdrain-never-looks':('tcdrain','\tpthread_testcancel();\n','\tif (0) pthread_testcancel();\n',['tcdrain-looks-once']),
 'tmpnam-takes-any-refusal':('tmpnam',' && errno == ENOENT','',['tmpnam','tmpnam-cannot-look']),
 'tempnam-takes-any-refusal':('tempnam',' && errno == ENOENT','',['tempnam']),
 'system-leaves-the-shell':('system','pthread_cleanup_push(end_shell, &sh);','pthread_cleanup_push(end_shell, &sh); handlers[0].f = nothing;',['system-cancelled']),
 'system-shell-goes-on':('system','\tkill(sh->pid, SIGKILL);\n','\tif (!sh) kill(sh->pid, SIGKILL);\n',['system-cancelled','system-told-of-a-cancellation']),
 'system-shell-unreaped':('system','while (__pouch_wait(sh->pid, 0, 0, 0) < 0 && errno == EINTR);','',['system-cancelled']),
 'system-reaps-once':('system','0, 0, 0) < 0 && errno == EINTR','0, 0, 0) < 0 && 0',['system-cancelled-and-interrupted']),
 'system-int-stays-ignored':('system','sigaction(SIGINT, &sh->oldint, NULL);','',['system-cancelled']),
 'system-quit-stays-ignored':('system','sigaction(SIGQUIT, &sh->oldquit, NULL);','',['system-cancelled']),
 'system-goes-on-when-told':('system','pthread_cleanup_pop(ret == ECANCELED);','pthread_cleanup_pop(0);',['system-told-of-a-cancellation']),
 'system-ends-a-stranger':('system','pthread_cleanup_pop(ret == ECANCELED);','pthread_cleanup_pop(ret);',['system-shell-reaped-by-another']),
 'system-unsaid':('system','if (r < 0) ret = errno;','(void)r;',['system-told-of-a-cancellation']),
 'times-raw':('times','__syscall_ret(__syscall(SYS_times, tms))','__syscall(SYS_times, tms)',['times-and-sbrk-refuse']),
 'sbrk-raw':('sbrk','__syscall_ret(__syscall(SYS_brk, 0))','__syscall(SYS_brk, 0)',['times-and-sbrk-refuse']),
 'aio-signal-lost':('aio','if (cb->aio_sigevent.sigev_notify == SIGEV_SIGNAL && cb->aio_sigevent.sigev_signo)','if (0)',['aio-signal-refused']),
 'aio-cleared-refused':('aio',' && cb->aio_sigevent.sigev_signo','',['aio-cleared-event']),
 'aio-refusal-unsaid':('aio','cb->__err = errno = ENOSYS;','errno = ENOSYS;',['aio-signal-refused']),
 'lio-signal-lost':('lio','if (mode != LIO_WAIT && sev && sev->sigev_notify == SIGEV_SIGNAL && sev->sigev_signo)','if (0)',['lio-signal-refused']),
 'lio-cleared-refused':('lio',' && sev->sigev_signo','',['lio-cleared-event']),
 'lio-wait-refused':('lio','if (mode != LIO_WAIT && sev','if (sev',['lio-cleared-event']),
 'lio-says-again':('lio','if (errno != ENOSYS) errno = EAGAIN;','errno = EAGAIN;',['lio-signal-refused']),
 'tmpnam-takes-a-link':('tmpnam','1) < 0 && errno == ENOENT','1) > 0 || errno == ENOENT',['tmpnam']),
}
p=argparse.ArgumentParser(description=__doc__);p.add_argument('musl',type=Path);p.add_argument('output',type=Path);p.add_argument('--cc',default='/opt/homebrew/opt/llvm/bin/clang');p.add_argument('--mutant',choices=sorted(MUTANTS));a=p.parse_args();r=Path(__file__).resolve().parents[1]
a.output.mkdir(parents=True,exist_ok=False);inputs=[Path(__file__),r/'tools/host-tests/pouch-wait.c']
def one(path,pattern):
 inputs.append(path);found=re.findall(pattern,path.read_text());assert len(found)==1,(path,pattern,found);return found[0]
# The library's numbers have to be the kernel's.
kern,proc,head=r/'kernel/include/thylacine/syscall.h',r/'kernel/include/thylacine/proc.h',a.musl/'src/internal/_pouch_process.h'
number=one(kern,r'\bSYS_WAIT_PID\s*=\s*(\d+)');assert one(head,r'(?m)^#define SYS_thyla_wait_pid\s+(\d+)')==number
defs=['-DKERNEL_SYS_WAIT_PID='+number,'-DSYS_thyla_wait_pid='+number]
for n in ('WNOHANG','UNTRACED','CONTINUED','PACKED'):
 v=one(proc,r'(?m)^#define WAIT_%s\s+(\d+)'%n);assert one(head,r'(?m)^#define POUCH_WAIT_%s\s+(\d+)u'%n)==v,n
 defs+=['-DKERNEL_WAIT_%s=%s'%(n,v),'-DPOUCH_WAIT_%s=%su'%(n,v)]
# What a cleared sigevent asks for is musl's to say; the host's numbers differ.
defs+=['-DMUSL_SIGEV_%s=%s'%(n,one(a.musl/'include/signal.h',r'(?m)^#define SIGEV_%s (\d)$'%n)) for n in ('SIGNAL','NONE','THREAD')]
defs+=['-DMUSL_LIO_%s=%s'%(n,one(a.musl/'include/aio.h',r'(?m)^#define LIO_%s (\d)$'%n)) for n in ('READ','WRITE','WAIT','NOWAIT')]
m=MUTANTS.get(a.mutant)
for name,source in FILES.items():
 f=a.musl/source;inputs.append(f);s=f.read_text()
 if name=='process':
  # The pipe beside it is made with two registers, which the host has not.
  s,n=re.subn(r'(?ms)^hidden int __pouch_pipe\(int fd\[2\]\)\n\{.*?^\}\n','',s);assert n==1
 if m and name==m[0]:
  assert s.count(m[1])==1,(a.mutant,s.count(m[1]));s=s.replace(m[1],m[2])
 if name in CUT:s=''.join(re.findall(CUT[name],s))+TAIL[name]
 code=re.sub(r'(?s)/\*.*?\*/','',s);assert name in ('times','sbrk') or not re.search(r'\bSYS_(?!thyla_)|__sys_wait4',code),(source,'asks for a Linux number')
 (a.output/(name+'-under-test.c')).write_text(re.sub(r'(?m)^#(include|define _GNU_SOURCE).*$','/* host boundary */',s))
(a.output/'inputs.json').write_text(json.dumps({str(q):hashlib.sha256(q.read_bytes()).hexdigest() for q in inputs},indent=2)+'\n')
sdk=['-isysroot',subprocess.check_output(['xcrun','--show-sdk-path'],text=True).strip()] if platform.system()=='Darwin' else []
exe=a.output.resolve()/'test';cmd=[a.cc,*sdk,'-O1','-g','-fsanitize=address,undefined','-Wall','-Wextra','-Werror','-Wno-sign-compare','-Wno-macro-redefined',*defs,'-I',str(a.output.resolve()),str(r/'tools/host-tests/pouch-wait.c'),'-o',str(exe)]
(a.output/'compile.json').write_text(json.dumps(cmd)+'\n')
with (a.output/'compile.log').open('w') as log:subprocess.run(cmd,stdout=log,stderr=subprocess.STDOUT,check=True)
result=subprocess.run([str(exe)],capture_output=True,text=True,timeout=60);(a.output/'run.log').write_text(result.stdout+result.stderr);print(result.stdout,end='')
assert 'AddressSanitizer' not in result.stderr and 'runtime error:' not in result.stderr
assert result.returncode==(1 if a.mutant else 0)
red=re.findall(r'(?m)^FAIL (.*)$',result.stdout)
assert not a.mutant or set(m[3])<=set(red),(a.mutant,red)
