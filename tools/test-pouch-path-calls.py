#!/usr/bin/env python3
"""Exercise Pouch's unlinkat, mkdirat and renameat with a mocked kernel and the series' own __syscall_ret."""
if not __debug__:raise SystemExit(__file__+': run without -O or PYTHONOPTIMIZE: its verdicts are asserts')
import argparse,hashlib,json,platform,re,subprocess
from pathlib import Path
from pouch_seam import stage_syscall_ret
MUTANTS={
 'mkdir-mode':[('((unsigned)mode & 0777u) | POUCH_DMDIR','(unsigned)mode | POUCH_DMDIR')],
 'mkdir-no-dmdir':[('((unsigned)mode & 0777u) | POUCH_DMDIR','(unsigned)mode & 0777u')],
 'rmdir-flag':[('(flag & AT_REMOVEDIR) ? POUCH_REMOVEDIR : 0u','0u')],
 'rmdir-translated':[('POUCH_REMOVEDIR : 0u);\n','POUCH_REMOVEDIR : 0u);\n\tif (r == -EEXIST && (flag & AT_REMOVEDIR)) r = -ENOTEMPTY;\n')],
 'unlink-translated':[('POUCH_REMOVEDIR : 0u);\n','POUCH_REMOVEDIR : 0u);\n\tif (r == -EEXIST && !(flag & AT_REMOVEDIR)) r = -ENOTEMPTY;\n')],
 'unlink-flags':[('\tif (flag & ~AT_REMOVEDIR) return __syscall_ret(-EINVAL);\n','')],
 'rename-swapped':[('POUCH_NAME_IS_PATH, old, olen,','POUCH_NAME_IS_PATH, new, nlen,'),('POUCH_NAME_IS_PATH, new, nlen))','POUCH_NAME_IS_PATH, old, olen))')],
 'rename-from-root':[('POUCH_NAME_IS_PATH, new, nlen))','POUCH_FROM_ROOT, new, nlen))')],
 'rename-new-unchecked':[('\tif (nlen < 0) return __syscall_ret(nlen);\n','')],
 'dirfd-ignored':[("path[0] != '/' && atfd != AT_FDCWD",'0 && atfd')],
 'dirfd-absolute':[("path[0] != '/' && atfd != AT_FDCWD",'atfd != AT_FDCWD')],
 'dirfd-closed':[('if (__fstat(atfd, &st) < 0) return -errno;','if (__fstat(atfd, &st) < 0) return -ENOTSUP;')],
 'dirfd-file':[('S_ISDIR(st.st_mode) ? -ENOTSUP : -ENOTDIR','-ENOTSUP')],
 'bound-off-by-one':[('if (len > POUCH_PATH_MAX)','if (len >= POUCH_PATH_MAX)')],
}
FILES=[('src/internal/_pouch_fs.h','fs-under-test.h'),('src/fcntl/_pouch_fs.c','fs-under-test.c'),('src/unistd/unlinkat.c','unlinkat-under-test.c'),('src/stat/mkdirat.c','mkdirat-under-test.c'),('src/unistd/renameat.c','renameat-under-test.c')]
p=argparse.ArgumentParser(description=__doc__);p.add_argument('musl',type=Path);p.add_argument('output',type=Path);p.add_argument('--cc',default='/opt/homebrew/opt/llvm/bin/clang');p.add_argument('--mutant',choices=sorted(MUTANTS));a=p.parse_args();r=Path(__file__).resolve().parent.parent
a.output.mkdir(parents=True,exist_ok=False);inputs=[Path(__file__),r/'tools/host-tests/pouch-path-calls.c']
applied=0
for source,dest in FILES:
 f=a.musl/source;inputs.append(f);s=f.read_text()
 for h in ['syscall.h','_pouch_fs.h']:s=re.sub(r'(?m)^#include "'+re.escape(h)+'"','/* host boundary */',s)
 for old,new in MUTANTS.get(a.mutant,[]):
  if s.count(old)==1:s=s.replace(old,new);applied+=1
 (a.output/dest).write_text(s)
assert applied==len(MUTANTS.get(a.mutant,[])),a.mutant
stage_syscall_ret(a.musl,a.output,a.cc,inputs)
(a.output/'inputs.json').write_text(json.dumps({str(p):hashlib.sha256(p.read_bytes()).hexdigest() for p in inputs},indent=2)+'\n')
sdk=['-isysroot',subprocess.check_output(['xcrun','--show-sdk-path'],text=True).strip()] if platform.system()=='Darwin' else []
for opt in ('0','2'):
 exe=a.output.resolve()/('test-O'+opt);cmd=[a.cc,*sdk,'-O'+opt,'-g','-fsanitize=address,undefined','-Wall','-Wextra','-Werror','-I'+str(a.output.resolve()),str(inputs[1]),'-o',str(exe)]
 (a.output/f'compile-O{opt}.json').write_text(json.dumps(cmd)+'\n')
 with (a.output/f'compile-O{opt}.log').open('w') as log:subprocess.run(cmd,stdout=log,stderr=subprocess.STDOUT,check=True)
 result=subprocess.run([str(exe)],capture_output=True,text=True);(a.output/f'run-O{opt}.log').write_text(result.stdout+result.stderr);print(result.stdout,end='')
 assert 'AddressSanitizer' not in result.stderr and 'runtime error:' not in result.stderr
 assert result.returncode==(1 if a.mutant else 0)
