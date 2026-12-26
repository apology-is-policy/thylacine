#!/usr/bin/env python3
"""Exercise Pouch's thread cancellation: the note and one signal at every step of a cancellable call."""
if not __debug__:raise SystemExit(__file__+': run without -O or PYTHONOPTIMIZE: its verdicts are asserts')
import argparse,hashlib,json,platform,re,subprocess
from pathlib import Path
CANCEL,BLOCK,CREATE='src/thread/pthread_cancel.c','src/signal/block.c','src/thread/pthread_create.c'
# Each fault, and the cases that have to turn red for it.
MUTANTS={
 'goes-on-waiting':(CANCEL,'return self->cancelpoint ? POUCH_SYS_NOTED_NINTR : POUCH_SYS_NOTED_NCONT;','return POUCH_SYS_NOTED_NCONT;',['a-wait-ends']),
 'cuts-any-call':(CANCEL,'return self->cancelpoint ? POUCH_SYS_NOTED_NINTR : POUCH_SYS_NOTED_NCONT;','return POUCH_SYS_NOTED_NINTR;',['no-other-call-is-cut']),
 'gap-not-marked':(CANCEL,'\tself->cancelpoint = 1;\n','',['a-wait-ends']),
 'promise-kept-for-later':(CANCEL,'\tif (self->cancel) __syscall(SYS_thyla_getpid);\n','',['no-other-call-is-cut']),
 'promise-taken-too-early':(CANCEL,'\tself->cancelpoint = was;\n\tif (self->cancel) __syscall(SYS_thyla_getpid);\n','\tif (self->cancel) __syscall(SYS_thyla_getpid);\n\tself->cancelpoint = was;\n',['no-other-call-is-cut']),
 'handler-ends-the-gap':(CANCEL,'\tcp_leave(self, was);\n','\t(void)was; cp_leave(self, 0);\n',['a-wait-ends-beside-a-handler-that-reads']),
 'gap-never-left':(CANCEL,'\tcp_leave(self, was);\n','\t(void)was; cp_leave(self, 1);\n',['a-signal-alone','no-other-call-is-cut']),
 'masked-is-cut-later':(CANCEL,'\tcp_leave(self, 0);\n','',['a-second-cancellation-cuts-no-other-call']),
 'disabled-is-cut':(CANCEL,'\tif (!self->cancel || self->canceldisable == PTHREAD_CANCEL_DISABLE)\n\t\treturn POUCH_SYS_NOTED_NCONT;\n','\tif (!self->cancel) return POUCH_SYS_NOTED_NCONT;\n',['not-while-disabled']),
 'running-thread-goes-on':(CANCEL,'\tif (self->cancelasync) __cancel();\n','',['a-running-thread-ends-at-once']),
 'interrupted-is-an-error':(CANCEL,'r==-EINTR && nr!=SYS_close','0 && nr!=SYS_close',['a-wait-ends','masked-is-told']),
 'note-before-the-flag':(CANCEL,'\ta_store(&t->cancel, 1);\n','\tif (t != pthread_self() && t->tid) __syscall(SYS_postnote_tid, t->tid, "threadint", 9L);\n\ta_store(&t->cancel, 1);\n',['the-flag-then-the-note']),
 'ends-unsaid':(CREATE,'\tself->cancelover = 1;\n','',['a-wait-ends']),
 'ends-without-the-lock':(CREATE,'\tLOCK(self->killlock);\n\tself->cancelover = 1;\n\tUNLOCK(self->killlock);\n','\tself->cancelover = 1;\n',['a-wait-ends']),
 'ends-behind-the-lock':(CREATE,'\tself->cancelover = 1;\n\tUNLOCK(self->killlock);\n','\tUNLOCK(self->killlock);\n\tself->cancelover = 1;\n',['a-wait-ends']),
 'ends-with-its-notes-open':(CREATE,'\tsigset_t set;\n\n\t__block_all_sigs(&set);\n\tLOCK(self->killlock);','\tsigset_t set;\n\n\t__block_all_sigs(&set); __restore_sigs(&set);\n\tLOCK(self->killlock);',['a-wait-ends']),
 'ends-with-its-notes-shut':(CREATE,'\tUNLOCK(self->killlock);\n\t__restore_sigs(&set);\n}\n\n_Noreturn','\tUNLOCK(self->killlock);\n}\n\n_Noreturn',['a-wait-ends']),
 'said-behind-the-cleanup':(CREATE,'\tcancel_is_over(self);\n\n\twhile (self->cancelbuf) {','\twhile (self->cancelbuf) {',['a-wait-ends']),
 'sent-to-one-that-ends':(CANCEL,'t->tid && !t->cancelover ?','t->tid ?',['a-thread-on-its-way-out']),
 'the-kernel-issues-it-again':('kernel','-DREISSUED=1','',['a-wait-ends']),
 'row-interrupts':(CANCEL,'(long)POUCH_NOTE_DISP_RESTART','0L',['the-row']),
 'no-row-goes-unsaid':(CANCEL,'if ((r = init_cancellation()) < 0) return -r;','init_cancellation();',['no-row-no-cancel']),
 'sent-unlocked':(CANCEL,'\tLOCK(t->killlock);\n','\tLOCK(t->killlock); UNLOCK(t->killlock);\n',['sent-under-the-lock-with-every-note-held']),
 'refusal-unsaid':(CANCEL,'\treturn -r;\n}\n','\treturn 0;\n}\n',['the-post-is-refused']),
 'threadint-not-held':(BLOCK,'(long)(POUCH_NOTE_MASK_SUPPORTED | POUCH_NOTE_BIT_THREADINT)','(long)POUCH_NOTE_MASK_SUPPORTED',['sent-under-the-lock-with-every-note-held','held-and-given-back']),
 'threadint-opened-by-an-inner':(BLOCK,'\tif (old & POUCH_NOTE_BIT_THREADINT) CANCEL_WORD(set) |= CANCEL_BIT;\n','',['held-and-given-back']),
 'threadint-not-given-back':(BLOCK,'\tif (CANCEL_WORD(set) & CANCEL_BIT) m |= POUCH_NOTE_BIT_THREADINT;\n','\tm |= POUCH_NOTE_BIT_THREADINT;\n',['held-and-given-back']),
}
p=argparse.ArgumentParser(description=__doc__);p.add_argument('musl',type=Path);p.add_argument('output',type=Path);p.add_argument('--cc',default='/opt/homebrew/opt/llvm/bin/clang');p.add_argument('--mutant',choices=MUTANTS);a=p.parse_args();r=Path(__file__).resolve().parents[1]
a.output.mkdir(parents=True,exist_ok=False);inputs=[Path(__file__),r/'tools/host-tests/pouch-cancel.c']
def one(path,pattern):
 inputs.append(path);found=re.findall(pattern,path.read_text());assert len(found)==1,(path,pattern,found);return found[0]
# The library's numbers have to be the kernel's.
kern=r/'kernel/include/thylacine/syscall.h';notes=r/'kernel/include/thylacine/notes.h'
sig,can=a.musl/'src/internal/_pouch_signal.h',a.musl/'src/internal/_pouch_cancel.h'
bit=int(one(can,r'(?m)^#define POUCH_NOTE_BIT_THREADINT \(1u << (\d+)\)$'));assert str(bit)==one(notes,r'(?m)^#define NOTE_BIT_THREADINT\s+(\d+)u')
nintr=one(can,r'(?m)^#define POUCH_SYS_NOTED_NINTR (\d+)u$');supported=int(one(sig,r'(?m)^#define POUCH_NOTE_MASK_SUPPORTED\s+(0x[0-9a-f]+)u$'),16);assert not supported>>bit&1
defs=['-DPOUCH_NOTE_BIT_THREADINT=%du'%(1<<bit),'-DPOUCH_SYS_NOTED_NINTR=%sul'%nintr,'-DPOUCH_NOTE_MASK_SUPPORTED=%#xu'%supported]
defs+=['-D%s=%sul'%(n,one(sig,r'(?m)^#define %s\s+(\d+)u'%n)) for n in ('POUCH_SYS_NOTED_NCONT','POUCH_NOTE_DISP_CAUGHT','POUCH_NOTE_DISP_RESTART')]
bits=a.musl/'arch/aarch64/bits/syscall.h.in'
for lib,sys in [('notify','SYS_NOTIFY'),('note_mask','SYS_NOTE_MASK'),('postnote_tid','SYS_POSTNOTE_TID'),('note_dispose','SYS_NOTE_DISPOSE')]:
 assert one(bits,r'(?m)^#define __NR_%s\s+(\d+)'%lib)==one(kern,r'\b%s\s*=\s*(\d+)'%sys),lib
m=MUTANTS.get(a.mutant)
if m and m[0]=='kernel':defs.append(m[1])
def stepped(s):return re.subn(r'self->(canceldisable|cancelasync|cancelpoint|cancelover|cancel)\b(?!, nr)',r'(*(step(), &self->\1))',s)
for source,dest in [(CANCEL,'cancel-under-test.c'),(BLOCK,'block-under-test.c'),(CREATE,'')]:
 f=a.musl/source;inputs.append(f);s=f.read_text()
 if m and source==m[0]:
  assert s.count(m[1])==1,(a.mutant,s.count(m[1]));s=s.replace(m[1],m[2])
 s=re.sub(r'(?m)^#include .*$','/* host boundary */',s)
 if source==CANCEL:
  proto='hidden long __cancel(), __syscall_cp_asm(), __syscall_cp_c();\n';assert s.count(proto)==1;s=s.replace(proto,'')
  s,n=re.subn(r'\nlong __syscall_cp_asm\(volatile void \*,[^;]*;\n','\n',s);assert n==1
  s=s.replace('long __cancel()\n','long __cancel(void)\n').replace('static long init_cancellation()','static long init_cancellation(void)').replace('void __testcancel()','static void __testcancel(void)')
  s,n=stepped(s);assert n>12,n
 if source==CREATE:
  # What says that the thread ends, and the way out up to its last cleanup handler.
  over=re.findall(r'(?s)\nstatic void cancel_is_over\(pthread_t self\)\n\{\n.*?\n\}\n',s);assert len(over)==1,len(over)
  way=re.findall(r'(?s)\n_Noreturn void __pthread_exit\(void \*result\)\n\{\n\tpthread_t self = __pthread_self\(\);\n\tsigset_t set;\n(.*?)\n\t__pthread_tsd_run_dtors\(\);\n',s);assert len(way)==1,len(way)
  assert 'while (self->cancelbuf)' in way[0]
  for text,name in [(over[0],'over-under-test.c'),(way[0]+'\n','exit-under-test.c')]:(a.output/name).write_text(stepped(text)[0])
  continue
 (a.output/dest).write_text(s)
(a.output/'inputs.json').write_text(json.dumps({str(q):hashlib.sha256(q.read_bytes()).hexdigest() for q in inputs},indent=2)+'\n')
sdk=['-isysroot',subprocess.check_output(['xcrun','--show-sdk-path'],text=True).strip()] if platform.system()=='Darwin' else []
exe=a.output.resolve()/'test';cmd=[a.cc,*sdk,'-O1','-g','-fsanitize=address,undefined','-Wall','-Wextra','-Werror','-Wno-sign-compare','-Wno-unused-function',*defs,'-I',str(a.output.resolve()),str(r/'tools/host-tests/pouch-cancel.c'),'-o',str(exe)]
(a.output/'compile.json').write_text(json.dumps(cmd)+'\n')
with (a.output/'compile.log').open('w') as log:subprocess.run(cmd,stdout=log,stderr=subprocess.STDOUT,check=True)
result=subprocess.run([str(exe)],capture_output=True,text=True,timeout=120);(a.output/'run.log').write_text(result.stdout+result.stderr);print(result.stdout,end='')
assert 'AddressSanitizer' not in result.stderr and 'runtime error:' not in result.stderr
assert result.returncode==(1 if a.mutant else 0)
red=re.findall(r'(?m)^FAIL (.*)$',result.stdout)
assert not a.mutant or set(m[3])<=set(red),(a.mutant,red)
