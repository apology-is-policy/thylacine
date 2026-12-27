// The provers' LEG CENSUS markers -- one definition, read by the prover that
// prints it and by joey, which matches it.
//
// A marker names every leg its prover runs, so a STALE binary (the bake traps
// that skip a populate) prints an older census and cannot pass for this one:
// every new leg would otherwise be green without having run. Adding a leg means
// adding its name HERE, once. Sharing the header does not weaken that: a stale
// binary was compiled against the old string, and joey against this one.
#ifndef POUCH_CENSUS_H
#define POUCH_CENSUS_H

#define POUCH_CENSUS_MALLOC \
    "pouch-hello-malloc: legs=heap,physpages,nprocs,sentinel-wrappers,ualarm,dtablesize: exit 0"
#define POUCH_CENSUS_POLL \
    "pouch-hello-poll: legs=poll,select,no-fds,huge,high-fd,high-closed,many-fds,both-ways,hup-not-writable,hup-waits: exit 0"
#define POUCH_CENSUS_THREADS \
    "pouch-hello-threads: legs=pthread,mutex,main-stack-maps-row,main-stack-8mib,deep-frame,guard-vma,held-counted,exited-freed,join-churn,mask,mask-c11,mask-queued,kill-worker,kill-usr,kill-masked,raise-masked,kill-blocked,kill-answers: exit 0"
#define POUCH_CENSUS_SPAWN \
    "pouch-hello-spawn: pipe+spawn+wait ok; WEXITSTATUS ok=0 fail=3; " \
    "env block/environ/empty ok, 4 refusals; cwd 5 places, 1 search, 7 refusals; " \
    "group new/joined/none, 4 refusals; root none/own, knows what it was sent, capabilities cut, 4 refusals; " \
    "account own, its limit kept, 5 refusals -- ALL SPAWN TESTS PASS"
#define POUCH_CENSUS_CANCEL \
    "pouch-hello-cancel: legs=waits,gap,late,disabled,goes-on,masked,async,child: exit 0"
#define POUCH_CENSUS_SOCKETS \
    "pouch-hello-sockets: legs=refusals,paths,round-trip,peercred,stdio,ppoll,ppoll-eof,given-back,xproc-gate,fdset-guard,many,fresh,nonblock,accept4,select,vectors,recv-parts,note-intr: exit 0"
#define POUCH_CENSUS_SIGNALS \
    "pouch-hello-signals: legs=handler,fp-simd,sig-ign,einval,usr-apart,term-apart,deaths,self-faults,term-death,usr-death,errnos,probe,blocked,note-wait,empty-poll: exit 0"
#define POUCH_CENSUS_FOPEN \
    "pouch-hello-fopen: legs=create,append-omode,truncate,excl,unlink,remove,tmpfile-unnamed,scan: exit 0"
#define POUCH_CENSUS_IDENTITY \
    "pouch-hello-identity: legs=getpid,proc-status,uid-agrees,gid-agrees,not-sentinel: exit 0"
#define POUCH_CENSUS_MEM \
    "pouch-hello-mem: legs=prot-ladder,x-refused,prot-errnos,madvise-dontneed,madvise-free,madvise-hint,madvise-errnos,partial-munmap,aligned-reserve,map-fixed,mallocng-trim,tls: exit 0"
#define POUCH_CENSUS_DLOPEN \
    "pouch-hello-dlopen: legs=interp,noexec,confined,load,segments,relro-data,relro: exit 0"
#define POUCH_CENSUS_FD \
    "pouch-hello-fd: legs=fsync,fsync-sock,writev,writev-atomic,writev-whole,readv,long,iov-errnos,v2,sock-seek,sock-fstat,dup,dupfd,pipe-full,getfl,setfl,cloexec,fdopendir,umask,fstat-ebadf,isatty-ebadf,ioctl-flags: exit 0"
#define POUCH_CENSUS_LINKS \
    "pouch-hello-links: legs=lstat,readlink,readlink-trunc,realpath,nofollow,opath,directory,creat-directory,lchmod,flags,hardlink,dtype: exit 0"
#define POUCH_CENSUS_TIMES \
    "pouch-hello-times: legs=explicit,omit,both-omit,now,futimens,utimes,empty-path,nofollow,errors: exit 0"
#define POUCH_CENSUS_TZ \
    "pouch-hello-tz: legs=tz-file,tz-map,tz-unmap,tz-reload,tz-posix: exit 0"
#define POUCH_CENSUS_LOCKS \
    "pouch-hello-locks: legs=own,split,posix-close,ofd,ofd-vs-proc,flock,wait,sqlite,cached-ro,cached-inherited,downgrade,whence,mapped,mapped-write,spawned,errors: exit 0"
#define POUCH_CENSUS_PAIR \
    "pouch-hello-pair: legs=create,inherited,packets,vectors,one-call,closed,refused,memfd,shared: exit 0"
// go-fs prints its own copy (main.go's census): Go cannot include this header,
// and a disagreement fails the boot rather than passing it.
#define GO_CENSUS_FS \
    "go-fs: legs=mkdir,create,read,stat,seek,readdir,race-create,excl,umask,getppid,links,root,chtimes,rename,remove: exit 0"
// The FAULT child's marker: joey requires it AND a non-zero exit status, so the
// census here is the one line it prints BEFORE the write that kills it.
#define POUCH_CENSUS_GUARD \
    "pouch-hello-guard: guard"

#endif
