#!/usr/bin/env python3
"""Exercise Pouch's socketpair ends against a small model of the kernel's hypha."""
if not __debug__:raise SystemExit(__file__+': run without -O or PYTHONOPTIMIZE: its verdicts are asserts')
import argparse,hashlib,json,platform,re,subprocess
from pathlib import Path
P='src/network/_pouch_pair.c';M='src/network/_pouch_pair_msg.c';G='src/network/getsockopt.c'
MUTANTS={
 'type-swapped':(P,'p->largest == POUCH_PAIR_STREAM_QUEUE / 2','p->largest != POUCH_PAIR_STREAM_QUEUE / 2'),
 'kind-unasked':(P,'device == POUCH_DEVCLASS_HYPHA ? POUCH_UNIX_PAIR : POUCH_UNIX_CONN','POUCH_UNIX_PAIR'),
 'accepted-doubled':(M,'\tif (p->kind != POUCH_UNIX_PAIR) return -EOPNOTSUPP;\n',''),
 'accepted-has-a-size':(G,'if (p.kind != POUCH_UNIX_PAIR) break;',''),
 'pair-peer-no-socket':(G,'__pouch_pair_joined(&p) == 0)\n\t\t\terrno = ENOPROTOOPT','__pouch_pair_joined(&p) == 0)\n\t\t\terrno = ENOTSOCK'),
 'any-file-is-a-pair':(P,'!S_ISSOCK(st.st_mode)','0'),
 'packet-split':(P,' || p.type != SOCK_STREAM',''),
 'long-write-once':(P,'at += (size_t)r;','at = iov[i].iov_len;'),
 'long-write-loses-count':(P,'return done ? (ssize_t)done : -1;','return -1;'),
 'write-emsgsize':('src/unistd/write.c','errno == EMSGSIZE','0'),
 'dontwait-on-the-callers':(M,'int own = fcntl(fd, F_DUPFD_CLOEXEC, 0);','int own = fd;'),
 'dontwait-recv-leaks':(M,'if (own >= 0 && own != fd) __syscall(SYS_close, own);',''),
 'dontwait-send-leaks':(M,'\t\tif (own != fd) __syscall(SYS_close, own);\n',''),
 'dontwait-flag-leaks':(M,'\t\t__syscall(SYS_close, own);\n\t\treturn (int)r;','\t\treturn (int)r;'),
 'dontwait-waits':(M,'__syscall(SYS_thyla_set_nonblock, own, 1)','0L'),
 'nosignal-heard':(M,'(flags & MSG_NOSIGNAL) && silent_epipe(fd)','0 && silent_epipe(fd)'),
 'nosignal-always-looks':(M,'if (h == SIG_DFL || h == SIG_IGN) return 0;','(void)h;'),
 'packet-keeps-the-rest':(M,'if (want >= largest) return readv(fd, iov, cnt);','return readv(fd, iov, cnt);'),
 'packet-end-short':(M,'largest - want);','largest - want - 1);'),
 'end-one-entry':('src/unistd/_pouch_iov.c','for (; n; k++) {','for (; n && !k; k++) {'),
 'vector-emsgsize':('src/unistd/_pouch_iov.c','errno == EMSGSIZE','0'),
 'vector-long-first':(P,'for (int i = 0; i < cnt; i++) {','for (int i = 0; i < cnt && i < 1; i++) {'),
 'cut-unsaid':(M,'*cut = 1;',''),
 'cut-length':(M,'return flags & MSG_TRUNC ? r : (ssize_t)want;','return r;'),
 'waitall-one-read':(M,'at < iov[i].iov_len; at','at < 1; at'),
 'waitall-loses-count':(M,'return got || r >= 0 ? (ssize_t)got : -1;','return r >= 0 ? (ssize_t)got : -1;'),
 'waitall-cancelled-with-bytes':(M,'if (cs < 0) cs = __pouch_cancel_later();',''),
 'waitall-never-cancelled':(M,'\tint cs = -1;\n\tfor (int i = 0; i < cnt && r > 0; i++) {','\tint cs = __pouch_cancel_later();\n\tfor (int i = 0; i < cnt && r > 0; i++) {'),
 'waitall-keeps-the-state':(M,'if (cs >= 0) pthread_setcancelstate(cs, 0);',''),
 'peek-taken':(M,'if (flags & ~known)','if (0 & known)'),
 'any-send-flag':(M,'if (flags & ~(MSG_NOSIGNAL | MSG_DONTWAIT | MSG_EOR))','if (0)'),
 'rights-dropped':('src/network/sendmsg.c','if (msg->msg_controllen || (msg','if ((msg'),
 'destination-dropped':('src/network/sendmsg.c','if (msg->msg_controllen || (msg->msg_name && msg->msg_namelen))','if (msg->msg_controllen)'),
 'name-left':('src/network/recvmsg.c','else msg->msg_namelen = 0;',''),
 'socketpair-one-flag':('src/network/socketpair.c','i < 2 && !wait','i < 1 && !wait'),
 'socketpair-cloexec':('src/network/socketpair.c','cloexec ? POUCH_HANDLE_CLOSE_ON_EXEC : 0','0 & cloexec'),
 'socketpair-leaks':('src/network/socketpair.c','\t\t\tif (r != -EBADF || i != 1) __syscall(SYS_close, p[1]);\n',''),
 'socketpair-one-queue':('src/network/socketpair.c','type == SOCK_STREAM ? POUCH_PAIR_STREAM_QUEUE : POUCH_PAIR_PACKET_QUEUE','POUCH_PAIR_PACKET_QUEUE'),
 'socketpair-dgram':('src/network/socketpair.c','type != SOCK_STREAM && type != SOCK_SEQPACKET','type > SOCK_SEQPACKET'),
}
p=argparse.ArgumentParser(description=__doc__);p.add_argument('musl',type=Path);p.add_argument('output',type=Path);p.add_argument('--cc',default='/opt/homebrew/opt/llvm/bin/clang');p.add_argument('--mutant',choices=sorted(MUTANTS));a=p.parse_args();r=Path(__file__).resolve().parent.parent
a.output.mkdir(parents=True,exist_ok=False);o=a.output.resolve();test=r/'tools/host-tests/pouch-pair.c';inputs=[Path(__file__),test]
# The kernel boundary: every call that leaves the files under test, by the model's name. The
# numbers are arbitrary; __syscall widens its arguments as the libc's own macro does.
names=['write','read','readv','writev','sendmsg','recvmsg','socketpair','getsockopt']
(o/'syscall.h').write_text('''#ifndef HOST_SYSCALL_H
#define HOST_SYSCALL_H
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#define hidden
#ifndef MSG_CMSG_CLOEXEC
#define MSG_CMSG_CLOEXEC 0x40000000
#endif
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0x4000000
#endif
#ifndef SOCK_CLOEXEC
#define SOCK_CLOEXEC 02000000
#define SOCK_NONBLOCK 04000
#endif
#ifndef SO_PEERCRED
#define SO_PEERCRED 0x7001
#define SO_DOMAIN 0x7002
#define SO_PROTOCOL 0x7003
#define IP_MTU_DISCOVER 0x7004
#define IP_PMTUDISC_DO 2
#endif
enum { SYS_read = 1, SYS_write, SYS_close, SYS_thyla_handle_flags_get, SYS_thyla_handle_flags_set, SYS_thyla_set_nonblock, SYS_srv_peer, SYS_poll };
long mock_syscall(long, ...);
long mock_ret(long);
void mock_hypha(long *, long *);
int mock_fstat(int, struct stat *);
int mock_fcntl(int, int, ...);
int mock_poll(struct pollfd *, nfds_t, int);
#define SC(x) ((long)(x))
#define SEL(_1,_2,_3,_4,_5,_6,N,...) N
#define __syscall(...) SEL(__VA_ARGS__,S5,S4,S3,S2,S1,S0,)(__VA_ARGS__)
#define S1(n,a) mock_syscall(n,SC(a),0L,0L,0L,0L)
#define S2(n,a,b) mock_syscall(n,SC(a),SC(b),0L,0L,0L)
#define S3(n,a,b,c) mock_syscall(n,SC(a),SC(b),SC(c),0L,0L)
#define S5(n,a,b,c,d,e) mock_syscall(n,SC(a),SC(b),SC(c),SC(d),SC(e))
#define __syscall2 __syscall
#define __syscall_cp __syscall
#define syscall_cp(...) mock_ret(__syscall(__VA_ARGS__))
#define __syscall_ret mock_ret
#define fstat mock_fstat
#define fcntl mock_fcntl
#define poll mock_poll
'''+''.join('#define %s t_%s\n'%(n,n) for n in names)+'''ssize_t t_write(int, const void *, size_t);
ssize_t t_read(int, void *, size_t);
ssize_t t_readv(int, const struct iovec *, int);
ssize_t t_writev(int, const struct iovec *, int);
ssize_t t_sendmsg(int, const struct msghdr *, int);
ssize_t t_recvmsg(int, struct msghdr *, int);
int t_socketpair(int, int, int, int[2]);
int t_getsockopt(int, int, int, void *restrict, socklen_t *restrict);
#endif
''')
(o/'_pouch_signal.h').write_text('#pragma once\n#include <signal.h>\nextern struct sigaction __pouch_sigtab[];\n')
files=[P,M,G,'src/network/sendmsg.c','src/network/recvmsg.c','src/network/socketpair.c','src/unistd/write.c','src/unistd/read.c','src/unistd/readv.c','src/unistd/writev.c','src/unistd/_pouch_iov.c']
mutant=MUTANTS.get(a.mutant);cs=[]
for f in files+['src/internal/_pouch_net.h','src/internal/_pouch_pair.h','src/internal/_pouch_fd.h','src/internal/_pouch_descriptor.h']:
 path=a.musl/f;inputs.append(path);s=path.read_text().replace('#define _GNU_SOURCE\n','')
 if mutant and mutant[0]==f:
  assert s.count(mutant[1])==1,mutant;s=s.replace(mutant[1],mutant[2])
 if f.endswith('socketpair.c'):
  svc='__asm__ __volatile__ ("svc 0" : "+r"(x0), "+r"(x1) : "r"(x8) : "memory");'
  assert s.count(svc)==1;s=s.replace(svc,'mock_hypha(&x0, &x1); (void)x8;')
  s,n=re.subn(r'register long (x[018]) __asm__\("\1"\)',r'long \1',s);assert n==3,n
 dest=o/('under-test-'+Path(f).name if f.endswith('.c') else Path(f).name);dest.write_text(s)
 if f.endswith('.c'):cs.append(str(dest))
(o/'inputs.json').write_text(json.dumps({str(q):hashlib.sha256(q.read_bytes()).hexdigest() for q in inputs},indent=2)+'\n')
sdk=['-isysroot',subprocess.check_output(['xcrun','--show-sdk-path'],text=True).strip()] if platform.system()=='Darwin' else ['-Wno-incompatible-pointer-types-discards-qualifiers']
for opt in ('0','2'):
 exe=o/('test-O'+opt);cmd=[a.cc,*sdk,'-D_GNU_SOURCE','-O'+opt,'-g','-fsanitize=address,undefined','-Wall','-Wextra','-Wno-unused-parameter','-Wno-sign-compare','-Wno-missing-field-initializers','-Werror','-I'+str(o),'-I'+str(test.parent),*cs,str(test),'-o',str(exe)]
 (o/f'compile-O{opt}.json').write_text(json.dumps(cmd)+'\n')
 with (o/f'compile-O{opt}.log').open('w') as log:subprocess.run(cmd,stdout=log,stderr=subprocess.STDOUT,check=True)
 result=subprocess.run([str(exe)],capture_output=True,text=True,timeout=60);(o/f'run-O{opt}.log').write_text(result.stdout+result.stderr);print(result.stdout,end='')
 assert 'AddressSanitizer' not in result.stderr and 'runtime error:' not in result.stderr,result.stderr[-2000:]
 assert result.returncode==(1 if a.mutant else 0)
