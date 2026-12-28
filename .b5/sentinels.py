#!/usr/bin/env python3
# sentinels.py ELF [--all]: which functions of a Pouch program ask the kernel for a call that Thylacine does not have (Pouch gives those the
# number 0xFFFF, and the call becomes the constant -ENOSYS with no svc), and who calls them directly. Callers from the C library itself are left out unless --all.
import re, subprocess, sys, collections
elf=sys.argv[1]; every='--all' in sys.argv; OD='/opt/homebrew/opt/llvm/bin/llvm-objdump'
import shutil
if not shutil.which(OD): OD=shutil.which('llvm-objdump-22') or shutil.which('llvm-objdump')
p=subprocess.Popen([OD,'-d','--no-show-raw-insn','--no-leading-addr','-C',elf],stdout=subprocess.PIPE,text=True,errors='replace')
fn=None; bad=set(); calls=collections.defaultdict(set); nfn=0; svc=0
head=re.compile(r'^<(.*)>:$'); none=re.compile(r'\tmov[n]?\t[wx]\d+, #-(?:0x26|38)\b'); num=re.compile(r'\tmov\t[wx]0, #(?:0xffff|65535)\b'); call=re.compile(r'\t(?:b|bl)\t0x[0-9a-f]+ <(.*?)(?:\+0x[0-9a-f]+)?>$')
for l in p.stdout:
    l=l.rstrip('\n'); m=head.match(l)
    if m: fn=m[1]; nfn+=1; hit=False; continue
    if fn is None: continue
    if none.search(l) and fn not in ('__syscall_cp_c','sccp'): bad.add(fn)
    if num.search(l): hit=True
    if '\tsvc\t' in l: svc+=1
    m=call.search(l)
    if m and hit and m[1].startswith('__syscall_cp'): bad.add(fn); hit=False
    if m and m[1]!=fn: calls[m[1]].add(fn)
assert p.wait()==0 and nfn>100 and svc>50, (nfn,svc)
print(f'{nfn} functions, {svc} system calls, {len(bad)} functions with a number that is not there')
def cpp(n): return '::' in n or '(' in n
for f in sorted(bad):
    who=sorted(w for w in calls.get(f,()) if every or cpp(w) or not w.startswith('_'))
    print(f'{f}: '+(', '.join(w[:70] for w in who[:4]) if who else '-')+(f' and {len(who)-4} more' if len(who)>4 else ''))
