#!/usr/bin/env python3
"""Exercise Pouch's AF_UNIX sockets by name against a small model of /srv and of the handle table."""
if not __debug__:raise SystemExit(__file__+': run without -O or PYTHONOPTIMIZE: its verdicts are asserts')
import argparse,hashlib,json,platform,re,subprocess
from pathlib import Path
U='src/network/_pouch_unix.c';P='src/network/_pouch_pair.c';G='src/network/getsockopt.c';I='src/unistd/_pouch_iov.c'
MUTANTS={
 'cloexec-forgotten':(U,' | (flags & POUCH_HANDLE_CLOSE_ON_EXEC)',''),
 'nowait-forgotten':(U,'\tif (r >= 0 && flags & POUCH_HANDLE_NONBLOCK)\n','\tif (0)\n'),
 'become-leaks':(U,'\tif (r < 0) {\n\t\t__syscall(SYS_close, from);\n','\tif (r < 0) {\n'),
 'a-number-of-nobodys':(U,'\tlong r = flags;\n','\tlong r = flags;\n\t__syscall(SYS_close, fd);\n'),
 'nobody-reads-an-end':(U,'#define RIGHT_TRANSFER 8L','#define RIGHT_TRANSFER 11L'),
 'other-end-open':(U,'\t__syscall(SYS_close, p[1]);\n',''),
 'no-second-number-leaks':(U,'\tif (r < 0) {\n\t\t__syscall(SYS_close, p[0]);\n','\tif (r < 0) {\n'),
 'no-second-number-unsaid':(U,'r == -1 ? -EMFILE : r','r'),
 'socket-cloexec-stays':(U,'if (r >= 0 && !(type & SOCK_CLOEXEC))','if (0)'),
 'socket-flag-fails-leaks':(U,'\tif (r >= 0) return (int)fd;\n\t__syscall(SYS_close, fd);\n','\tif (r >= 0) return (int)fd;\n'),
 'bulk-forgotten':(U,'(p.bulk ? SRV_BULK : 0)','0'),
 'speaks-9p':(U,'SRV_BYTE | (p.bulk','0 | (p.bulk'),
 'srv-leaks':(U,'\t__syscall(SYS_close, srv);\n',''),
 'root-leaks':(U,'\t\t__syscall(SYS_close, root);\n',''),
 'root-leaks-on-cancel':(U,'cs = __pouch_cancel_later();','cs = PTHREAD_CANCEL_ENABLE;'),
 'cancelled-is-refused':(U,'\t\tif (s == -ECANCELED) __pthread_testcancel();\n',''),
 'cancellation-stays-off':(U,'\t\tif (cs != PTHREAD_CANCEL_MASKED) __pthread_setcancelstate(cs, 0);\n',''),
 'a-cancellation-told-twice':(U,'if (cs != PTHREAD_CANCEL_MASKED) __pthread_setcancelstate(cs, 0);','__pthread_setcancelstate(cs, 0);'),
 'a-masked-one-is-refused':(U,' || r == -ECANCELED;',';'),
 'ends-with-the-number':(U,'if (s == -ECANCELED) __pthread_testcancel();','__pthread_testcancel();'),
 'a-record-on-the-stack':(U,'\t\ts = __syscall_cp(SYS_open, root, file, left, (long)(POUCH_OPEN_OINTR | POUCH_SRV_ORDWR));\n','\t\tpthread_cleanup_push(0, 0);\n'
  '\t\ts = __syscall_cp(SYS_open, root, file, left, (long)(POUCH_OPEN_OINTR | POUCH_SRV_ORDWR));\n''\t\tpthread_cleanup_pop(0);\n'),
 'flags-of-the-start':(U,'static int still_fresh(','static long early;\nstatic int still_fresh(',
  '\tif (p->kind == POUCH_UNIX_FRESH) return 0;\n','\tif (p->kind == POUCH_UNIX_FRESH) {\n\t\tearly = __syscall(SYS_thyla_handle_flags_get, fd);\n\t\treturn 0;\n\t}\n',
  'long flags = pouch_descriptor_result(__syscall(SYS_thyla_handle_flags_get, fd));','long flags = early;'),
 'a-wait-says-espipe':('src/network/_pouch_net.c','__syscall_ret(__syscall_cp(SYS_pread, fd, &now, sizeof now,\n\t                                       POUCH_ASK_READY | events))','pread(fd, &now, sizeof now, POUCH_ASK_READY | events)'),
 'connect-is-no-point':(U,'long s = __syscall_cp(SYS_open','long s = __syscall(SYS_open'),
 'a-file-is-no-point':(U,'\t\ts = __syscall_cp(SYS_open','\t\ts = __syscall(SYS_open'),
 'no-signal-ends-it':(U,'(POUCH_OPEN_OINTR | (more','(0 | (more'),
 'no-signal-ends-a-file':(U,'(POUCH_OPEN_OINTR | POUCH_SRV_ORDWR)','(0 | POUCH_SRV_ORDWR)'),
 'a-signal-is-nobody':(U,' || r == -EINTR',''),
 'moves-unasked':(U,'POUCH_HANDLE_MOVE | POUCH_HANDLE_EXPECT','POUCH_HANDLE_MOVE'),
 'names-another-file':(U,'(long)was->dev, (long)was->ino','(long)was->ino, (long)was->dev'),
 'names-what-is-there-now':(U,'\tif (r >= 0)\n\t\tr = pouch_descriptor_result(__syscall(SYS_thyla_handle_dup_to, from, fd,\n','\tstruct pouch_pair now = *was;\n\t__pouch_pair_of(fd, &now);\n\twas = &now;\n\tif (r >= 0)\n\t\tr = pouch_descriptor_result(__syscall(SYS_thyla_handle_dup_to, from, fd,\n'),
 'its-own-number-is-einval':(U,'\tif (from == fd) r = -EBADF;','\t'),
 'says-estale':(U,'\tif (r == -ESTALE) r = gone(fd, bound, joined);\n',''),
 'another-is-not-told':(U,'\tif (still_fresh(fd, &now, bound, joined) == 0 || errno == ENOTSOCK) return -EBADF;\n','\tif (still_fresh(fd, &now, bound, joined) == 0) return -EBADF;\n'),
 'joined-meanwhile-is-einval':(U,'become((int)s, fd, &p, EINVAL, EISCONN)','become((int)s, fd, &p, EINVAL, EINVAL)'),
 'no-number-for-srv-is-may-not':(U,'return unposted(srv);','return unposted(-1);'),
 'send-has-no-offset':(I,' && off < POUCH_ASK',''),
 'send-by-the-rights':(I,'(flags & POUCH_IOV_AT) && r == -EBADF','0'),
 'send-to-no-socket-is-ebadf':(I,'__pouch_pair_of(fd, &p) < 0 || __pouch_pair_joined(&p) < 0','__pouch_pair_of(fd, &p) == 0 && __pouch_pair_joined(&p) < 0'),
 'accept-leaks':(U,'\t\t__syscall(SYS_close, s);\n',''),
 'accept-waits':(U,'\tif (type & SOCK_NONBLOCK) r = __syscall(SYS_thyla_set_nonblock, s, 1);\n',''),
 'accept-inherited-by-a-child':(U,'type & SOCK_CLOEXEC) r = pouch_set_cloexec(s)','0) r = pouch_set_cloexec(s)'),
 'accept-address-unsaid':(U,'\tif (addr) __pouch_name_none(addr, len);\n',''),
 'accept-then-says-efault':(U,'\tif (addr && !len) {','\tif (0) {'),
 'accept-gone-unsaid':(U,'\t\tif (r == -1) r = -ECONNABORTED;\n',''),
 'accept-of-anything':(U,'\tif (p.kind != POUCH_UNIX_LISTENER) {','\tif (0) {'),
 'any-byte':(U,'if ((unsigned char)s[i] <= 0x20 || (unsigned char)s[i] >= 0x7f) return -1;','if (0) return -1;'),
 'any-length':(U,'i <= NAME_ROOM','i <= NAME_ROOM + 1'),
 'prefix-kept':(U,'!memcmp(name, srv, sizeof srv)','0'),
 'name-past-its-length':(U,'if (room > sizeof un->sun_path) room = sizeof un->sun_path;','room = sizeof un->sun_path;'),
 'any-family':(U,'addr->sa_family != AF_UNIX','0'),
 'bind-of-a-path':(U,'component(name, n) != (int)n','component(name, n) < 0'),
 'may-not-is-nobody':(U,'r == -EACCES || r == -EMFILE','r == -EMFILE'),
 'bound-or-joined-is-fresh':(U,'\tif (p->kind == POUCH_UNIX_FRESH) return 0;\n','\treturn 0;\n'),
 'listens-unbound':(U,'\tif (p.kind == POUCH_UNIX_LISTENER) return 0;\n','\treturn 0;\n'),
 'listener-is-no-kind':(P,'if (device == -EBADF) {','if (0) {'),
 'a-small-pair-is-nobodys':(P,'__syscall(SYS_poll, &k, 1L, 0L) == 1 && (k.revents & POLLHUP)','(k.fd = fd) >= 0'),
 'what-waits-is-lost':(P,'!p->waiting && ',''),
 'peer-of-a-client':(G,'__pouch_pair_joined(&p) == 0)\n\t\t\terrno = ENOPROTOOPT','__pouch_pair_joined(&p) == 0)\n\t\t\terrno = ENOTSOCK'),
 'peer-of-nobody':(P,'p->kind == POUCH_UNIX_PAIR || p->kind == POUCH_UNIX_CONN','1'),
 'listener-has-no-name':('src/network/getsockname.c','p.kind == POUCH_UNIX_LISTENER','0'),
 'late-buffer':('src/network/setsockopt.c','p.kind == POUCH_UNIX_FRESH && !p.bulk','!p.bulk'),
 'read-unjoined-is-ebadf':('src/unistd/read.c','__pouch_sock_unjoined(fd) ? ENOTCONN : EBADF','EBADF'),
 'write-unjoined-is-ebadf':('src/unistd/write.c','__pouch_sock_unjoined(fd) ? ENOTCONN : EBADF','EBADF'),
 'every-refused-read-is-unjoined':('src/unistd/read.c','__pouch_sock_unjoined(fd) ? ENOTCONN : EBADF','ENOTCONN'),
 'an-end-without-rights-is-unjoined':(P,'__pouch_pair_of(fd, &p) == 0 && __pouch_pair_joined(&p) < 0','__pouch_pair_of(fd, &p) == 0'),
 'no-offset-is-eperm':('src/unistd/lseek.c','r == -1 || (r == -EBADF','(r == -EBADF'),
 'a-listener-is-not-open':('src/unistd/lseek.c',' || (r == -EBADF && __pouch_is_sock(fd))',''),
 'a-closed-number-has-no-offset':('src/unistd/lseek.c','r == -EBADF && __pouch_is_sock(fd)','r == -EBADF'),
 'pread-asks-the-rights-first':('src/unistd/lseek.c','if (r != -1 && r != -EBADF) return r;','if (r != -1) return r;'),
 'pread-any-refusal-is-espipe':('src/unistd/lseek.c','__lseek(fd, 0, SEEK_CUR) < 0 && errno == ESPIPE ? -ESPIPE : r','-ESPIPE'),
 'pwrite-flat':('src/unistd/pwrite.c','__pouch_at(fd, __syscall_cp(SYS_pwrite, fd, buf, size, __SYSCALL_LL_PRW(ofs)))','__syscall_cp(SYS_pwrite, fd, buf, size, __SYSCALL_LL_PRW(ofs))'),
 'fsync-unjoined-is-ebadf':('src/unistd/fsync.c',' || (r == -EBADF && __pouch_is_sock(fd))',''),
 'fdatasync-any-ebadf':('src/unistd/fdatasync.c','(r == -EBADF && __pouch_is_sock(fd))','r == -EBADF'),
 'any-buffer-is-large':('src/network/setsockopt.c','on >= POUCH_BULK_MIN','on'),
}
p=argparse.ArgumentParser(description=__doc__);p.add_argument('musl',type=Path);p.add_argument('output',type=Path);p.add_argument('--cc',default='/opt/homebrew/opt/llvm/bin/clang');p.add_argument('--mutant',choices=sorted(MUTANTS));a=p.parse_args();r=Path(__file__).resolve().parent.parent
a.output.mkdir(parents=True,exist_ok=False);o=a.output.resolve();test=r/'tools/host-tests/pouch-unix.c';inputs=[Path(__file__),test]
io=['read','write','readv','writev','lseek','pread','pwrite','preadv','pwritev','fsync','fdatasync'];names=['socket','bind','listen','accept','accept4','connect','getsockname','getpeername','getsockopt','setsockopt','send','recv','sendto','recvfrom','sendmsg','recvmsg']
# The kernel boundary, by the model's name. The numbers are arbitrary; __syscall widens its arguments as the libc's own macro does.
(o/'syscall.h').write_text('''#ifndef HOST_SYSCALL_H
#define HOST_SYSCALL_H
#include <stddef.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#define hidden
#ifndef SOCK_CLOEXEC
#define SOCK_CLOEXEC 02000000
#define SOCK_NONBLOCK 04000
#endif
#ifndef MSG_CMSG_CLOEXEC
#define MSG_CMSG_CLOEXEC 0x40000000
#endif
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0x4000000
#endif
#define PTHREAD_CANCEL_MASKED 2
#define __pthread_setcancelstate(new, old) mock_state(new, old)
#define __pthread_testcancel() mock_testcancel()
int mock_state(int, int *);
void mock_testcancel(void);
extern int mock_records;
#undef pthread_cleanup_push
#undef pthread_cleanup_pop
#define pthread_cleanup_push(f, x) do { void (*rec_f)(void *) = (f); void *rec_x = (x); mock_records++;
#define pthread_cleanup_pop(run) mock_records--; if (run) rec_f(rec_x); } while (0)
#ifndef SO_PEERCRED
#define SO_PEERCRED 0x7001
#define SO_DOMAIN 0x7002
#define SO_PROTOCOL 0x7003
#define IP_MTU_DISCOVER 0x7004
#define IP_PMTUDISC_DO 2
#define IP_PMTUDISC_PROBE 3
#endif
enum { SYS_close = 1001, SYS_write, SYS_open, SYS_walk_create, SYS_srv_accept, SYS_poll, SYS_thyla_handle_flags_get, SYS_thyla_handle_flags_set, SYS_thyla_handle_dup_to, SYS_thyla_set_nonblock, SYS_srv_peer, SYS_read, SYS_lseek, SYS_pread, SYS_pwrite };
#define SYS_thyla_dup 12
long mock_syscall(long, ...);
long mock_ret(long);
int mock_fstat(int, struct stat *);
int mock_stat(const char *, struct stat *);
int mock_fcntl(int, int, ...);
int mock_poll(struct pollfd *, nfds_t, int);
extern int mock_cp;
#define SC(x) ((long)(x))
#define SEL(_1,_2,_3,_4,_5,_6,N,...) N
#define __syscall(...) SEL(__VA_ARGS__,S5,S4,S3,S2,S1,)(__VA_ARGS__)
#define S1(n,a) mock_syscall(n,SC(a),0L,0L,0L,0L)
#define S2(n,a,b) mock_syscall(n,SC(a),SC(b),0L,0L,0L)
#define S3(n,a,b,c) mock_syscall(n,SC(a),SC(b),SC(c),0L,0L)
#define S4(n,a,b,c,d) mock_syscall(n,SC(a),SC(b),SC(c),SC(d),0L)
#define S5(n,a,b,c,d,e) mock_syscall(n,SC(a),SC(b),SC(c),SC(d),SC(e))
#define __syscall2 __syscall
#define __syscall_cp(...) (mock_cp = 1, __syscall(__VA_ARGS__))
#define syscall_cp(...) mock_ret(__syscall_cp(__VA_ARGS__))
#define __syscall_ret mock_ret
#define fstat mock_fstat
#define stat(path, st) mock_stat(path, st)
#define fcntl mock_fcntl
#define poll(fds, n, ms) mock_poll(fds, n, ms)
#define __SYSCALL_LL_PRW(x) x
#define weak_alias(old, new)
#define __lseek t_lseek
'''+''.join('#define %s t_%s\n'%(n,n) for n in names+io if n!='lseek')+'''ssize_t t_read(int, void *, size_t);
ssize_t t_write(int, const void *, size_t);
off_t t_lseek(int, off_t, int);
ssize_t t_pread(int, void *, size_t, off_t);
ssize_t t_pwrite(int, const void *, size_t, off_t);
ssize_t t_readv(int, const struct iovec *, int);
ssize_t t_writev(int, const struct iovec *, int);
ssize_t t_preadv(int, const struct iovec *, int, off_t);
ssize_t t_pwritev(int, const struct iovec *, int, off_t);
int t_conv_wait(int, int);
int t_fsync(int);
int t_fdatasync(int);
int t_socket(int, int, int);
int t_bind(int, const struct sockaddr *, socklen_t);
int t_listen(int, int);
int t_accept(int, struct sockaddr *restrict, socklen_t *restrict);
int t_accept4(int, struct sockaddr *restrict, socklen_t *restrict, int);
int t_connect(int, const struct sockaddr *, socklen_t);
int t_getsockname(int, struct sockaddr *restrict, socklen_t *restrict);
int t_getpeername(int, struct sockaddr *restrict, socklen_t *restrict);
int t_getsockopt(int, int, int, void *restrict, socklen_t *restrict);
int t_setsockopt(int, int, int, const void *, socklen_t);
ssize_t t_send(int, const void *, size_t, int);
ssize_t t_recv(int, void *, size_t, int);
ssize_t t_sendto(int, const void *, size_t, int, const struct sockaddr *, socklen_t);
ssize_t t_recvfrom(int, void *restrict, size_t, int, struct sockaddr *restrict, socklen_t *restrict);
ssize_t t_sendmsg(int, const struct msghdr *, int);
ssize_t t_recvmsg(int, struct msghdr *, int);
#endif
''')
(o/'_pouch_process.h').write_text('#pragma once\n')
(o/'_pouch_signal.h').write_text('#pragma once\n#include <signal.h>\nextern struct sigaction __pouch_sigtab[];\n')
files=[U,P,I]+['src/network/_pouch_%s.c'%n for n in ('net','dgram','stream','pair_msg')]+['src/network/%s.c'%n for n in names]+['src/unistd/%s.c'%n for n in io]
mutant=MUTANTS.get(a.mutant);cs=[]
for f in files+['src/internal/_pouch_fd.h','src/internal/_pouch_net.h','src/internal/_pouch_pair.h','src/internal/_pouch_unix.h','src/internal/_pouch_fs.h','src/internal/_pouch_descriptor.h']:
 path=a.musl/f;inputs.append(path);s=path.read_text().replace('#define _GNU_SOURCE\n','')
 # An address of the host's has its length in front of its family.
 if f.endswith('_pouch_net.c'):
  assert s.count('hidden void __pouch_name_none(')==1;s=s.replace('hidden void __pouch_name_none(','void not_used_here(')
  s+='\nint t_conv_wait(int fd, int events) { return conv_wait(fd, events); }\n'
 # An offset that asks is the library's, and pread(2) would explain its refusal as the program's.
 assert not(f.startswith('src/network/_pouch_') and re.search(r'\bp(read|write)v?\(',s)),f
 if mutant and mutant[0]==f:
  for old,new in zip(mutant[1::2],mutant[2::2]):
   assert s.count(old)==1,(old,new);s=s.replace(old,new)
 dest=o/('under-test-'+Path(f).name if f.endswith('.c') else Path(f).name);dest.write_text(s)
 if f.endswith('.c'):cs.append(str(dest))
(o/'inputs.json').write_text(json.dumps({str(q):hashlib.sha256(q.read_bytes()).hexdigest() for q in inputs},indent=2)+'\n')
sdk=['-isysroot',subprocess.check_output(['xcrun','--show-sdk-path'],text=True).strip()] if platform.system()=='Darwin' else ['-Wno-incompatible-pointer-types-discards-qualifiers']
for opt in ('0','2'):
 exe=o/('test-O'+opt);cmd=[a.cc,*sdk,'-D_GNU_SOURCE','-O'+opt,'-g','-fsanitize=address,undefined','-Wall','-Wextra','-Wno-unused-parameter','-Wno-unused-function','-Wno-unused-variable','-Wno-sign-compare','-Wno-missing-field-initializers','-Wno-unterminated-string-initialization','-Werror','-I'+str(o),'-include',str(o/'syscall.h'),*cs,str(test),'-o',str(exe)]
 (o/f'compile-O{opt}.json').write_text(json.dumps(cmd)+'\n')
 with (o/f'compile-O{opt}.log').open('w') as log:subprocess.run(cmd,stdout=log,stderr=subprocess.STDOUT,check=True)
 result=subprocess.run([str(exe)],capture_output=True,text=True,timeout=60);(o/f'run-O{opt}.log').write_text(result.stdout+result.stderr);print(result.stdout,end='')
 assert 'AddressSanitizer' not in result.stderr and 'runtime error:' not in result.stderr,result.stderr[-2000:]
 assert result.returncode==(1 if a.mutant else 0)
