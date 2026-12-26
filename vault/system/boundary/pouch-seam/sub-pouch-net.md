---
id: sub-pouch-net
type: sub
parent: moc-pouch-seam
title: "Sockets and readiness — poll/select, AF_UNIX over /srv, AF_INET over /net"
code:
  - usr/lib/pouch/patches/0005-pouch-poll.patch
  - usr/lib/pouch/patches/0006-pouch-sockets.patch
  - usr/lib/pouch/patches/0014-pouch-srv-stubs.patch
  - usr/lib/pouch/patches/0015-pouch-poll-tag.patch
  - usr/lib/pouch/patches/0016-pouch-net-sockets.patch
  - usr/lib/pouch/patches/0017-pouch-net-datacalls.patch
  - usr/lib/pouch/patches/0018-pouch-net-poll.patch
  - usr/lib/pouch/patches/0020-pouch-srv-bulk.patch
  - usr/lib/pouch/patches/0028-pouch-net-nonblock.patch
  - usr/lib/pouch/patches/0038-pouch-stdio-socket-fds.patch
  - usr/lib/pouch/patches/0039-pouch-fdset-guard-ppoll-tag.patch
  - usr/lib/pouch/patches/0041-pouch-poll-stream-socket-shape.patch
  - usr/lib/pouch/patches/0042-pouch-timeout-clamp.patch
  - usr/lib/pouch/patches/0073-pouch-pair-memfd.patch
  - usr/lib/pouch/patches/0074-pouch-handle-numbers.patch
  - usr/lib/pouch/patches/0075-pouch-select-answers.patch
  - usr/lib/pouch/patches/0081-pouch-poll-every-descriptor.patch
  - usr/lib/pouch/patches/0083-pouch-names-through-net-dns.patch
  - usr/pouch-hello/pouch-hello-sockets.c
  - usr/pouch-hello/pouch-hello-poll.c
  - usr/pouch-hello/pouch-hello-pair.c
audit: hard
guarded-by: [inv-i1, inv-i28]
validated-by: [prose, gate-smp]
locks: [lock-pouch-sock-table]
design: ["docs/POUCH-DESIGN.md", "docs/NET-DESIGN.md"]
created: 2026-08-01
updated: 2026-12-25
---
## Purpose

The BSD socket API on a kernel with **no socket syscalls at all** — the
committed ARCH §11.5 / NOVEL #1 position. A pouch socket is a userspace
slot; its I/O is file I/O on `/srv` (AF_UNIX) or on netd's `/net` tree
(AF_INET), the Genode `socket_fs`-in-libc model. `poll` / `select` /
`ppoll` / `pselect` live here because on a tagged socket fd they are the
same translation problem.

## Contract

- `socket()` returns a **tagged** fd (`0x40000000 | slot`), never a
  kernel fd. Every fd-consuming call must dispatch on the tag.
- AF_UNIX: `bind` = create=post (`SYS_open /srv O_PATH` +
  `SYS_WALK_CREATE <name>` with `DMSRVBYTE`); `connect` = open=connect
  (`SYS_open "/srv/<name>" ORDWR`); `accept` = `SYS_SRV_ACCEPT` → a raw
  kernel Spoor fd (deliberately UNtagged); `getsockopt(SO_PEERCRED)` =
  `SYS_SRV_PEER` marshalled into a `struct ucred` — and since A-3 that
  `ucred` carries the peer's **kernel-stamped principal**, not a `0/0` stub.
- AF_INET: `socket` opens `/net/<proto>/clone` (the fid IS the new
  connection's ctl; reading it yields N); `connect`/`listen`/`shutdown`
  write ctl verbs; `accept` opens `listen`; data rides
  `/net/<proto>/N/data`; names come from `local` / `remote`.
- `poll` on a tagged fd targets the slot's POLL fd — which for AF_INET is
  the `ready` sibling, not the data fd.
- No new kernel surface anywhere: `SYS_open` / `read` / `write` / `close`
  / `poll` only.

## Mechanism

**The tag bit sits above `HANDLE_NUMBER_MAX`** (65536) so a pouch socket fd can
never collide with a kernel fd — and a tagged fd reaching an unshimmed
call is the recurring failure mode of this surface, not a hypothetical:
0015 exists because `poll()` was the one fd-consuming call sub-chunk 12
left pristine, so stratumd's `poll(listener)` got `POLLNVAL`, its accept
loop bailed, and the wrong-pid reap chain took the boot down.

**`accept` deliberately returns an untagged fd.** The accepted endpoint
is a plain kernel Spoor, so server-side I/O stays on the syscall fast
path with no dispatch at all. (The AF_INET arm is the exception: it mints
a fresh tagged slot, because an AF_INET connection is a *pair* of files
plus a connection number, not one stream.)

**Three fds per AF_INET socket.** `ctl` (held for the socket's lifetime,
from `socket()`), `data` (the I/O target, opened at connect/accept), and
lazily `ready` (the poll target, opened at first `poll`). All three close
at `close()`.

**The readiness fd is the whole point of 0018.** A `/net/<proto>/N/data`
fd is a REGULAR dev9p file, and the kernel's `dev9p.poll` treats a
regular 9P file as POSIX always-ready (it probes only a `QTPOLL`-marked
Spoor). So polling the data fd reported ready unconditionally and
DEFEATED the wait — `poll(POLLIN)` returned immediately, and every
`select()` reported every `/net` fd ready always. `pouch_sock_poll_fd` is
therefore a distinct resolver from `pouch_sock_kernel_fd`: I/O target vs
poll target, and confusing them is silently wrong rather than loud.

**Nonblocking reads are netd's job, not a readiness poll.** On an AF_INET slot `FIONBIO`
writes a `nonblock` ctl verb so an empty-but-open `data` read answers
`E_AGAIN`; the read shims stay pristine. The rejected design — gating
each read on a 0-timeout poll — churned the shared session's tag pool to
EXHAUSTION, because every probe parks an op the kernel kthread
Tflush-abandons and the abandoned tag sits `awaiting_flush` until netd
Rflushes it; a tight read loop out-ran the Rflush and every subsequent
data read got a spurious `EIO`. That is why `FIONREAD` — which *does*
touch the bridge — is documented as a COLD path.

**The `/srv` stubs are Plan-9-shaped truths, not lies.** `lstat` on
`/srv/<name>` answers `ENOENT` ("no stale socket"), `unlink` answers 0
("nothing to remove"), `chmod` answers 0 ("no mode bits on a byte-mode
SrvConn") — which lets the idiomatic unlink-then-bind dance proceed. If
the name is genuinely taken, `bind` still fails `EACCES` from the kernel
post-gate, so the stub's optimism is never load-bearing.

**`connect` can walk one component.** `connect("/srv/<name>/<walk>")`
does the open=connect-then-walk two-step a native client performs
(open the service OREAD → the dev9p root, relative-open `<walk>` ORDWR →
the sub-fid, drop the root), which is how the coordinator stratumd
reaches corvus's verb protocol on its `ctl` file.

**`SO_PEERCRED` carries the connecting Proc's kernel-stamped principal
(A-3).** `getsockopt(SO_PEERCRED)` reads `SYS_srv_peer` into the 40-byte
`pouch_srv_peer_info` and marshals `principal_id -> ucred.uid` +
`primary_gid -> ucred.gid` — a v1.0 change from the `0/0` stub written when
"Thylacine has no uid model." The principal is *kernel-stamped* (the kernel
fills it from the peer Proc's durable `principal_id` at `SYS_srv_peer`), so
a connecting Proc cannot forge the identity it presents — the property that
lets a trusted-local server (a per-user stratumd) stamp create-ownership
from the peer cred and be reconciled against the kernel's dev9p rwx
enforcement without a `Tauth` handshake. This is the load-bearing local
identity channel; the 9P `n_uname` field is the vestigial one, demoted to
the v1.x foreign/authenticated path ([[inv-i22]] — the identity is asserted
by the kernel, never self-elevated by the client). See
[[sub-kernel-syscall-dispatch]] for the kernel `SYS_srv_peer` stamp and the
attach-time `n_uname = principal` substitution.

**`select` translates in userspace**, because the kernel speaks only
`pollfd`: it builds a compacted `pollfd[]`, then clears the output sets
and re-sets only the bits whose `revents` survive the events-mask gate
(POLLERR/POLLHUP forward to whichever sets the fd was requested in).
`poll`'s own slow path EXCLUDES a negative fd from the kernel array
entirely rather than passing -1 — because the kernel answers `POLLNVAL`
for `fd < 0`, which counts as ready, defeats the timeout, and busy-spins
the caller.

## socketpair (0073)

`socketpair(AF_UNIX, SOCK_STREAM or SOCK_SEQPACKET)` is one hypha
([[sub-kernel-hypha]]), and both its ends are **plain descriptors**: no tag, no slot, no
lock. read, write, readv, writev, poll, dup, fcntl, close-on-exec and a child's inheriting
an end are the kernel's. What a socket has beyond a file is in `_pouch_pair.c` and
`_pouch_pair_msg.c`, and works from the descriptor alone:

- **The type is the size of the queues**: 32 KiB for a stream and 64 KiB for packets, which
  `fstat` shows every holder as the largest message, 16 or 32 KiB. A table in the process
  that made the pair would leave a child ignorant of it.
- **A stream's long write.** A hypha answers `EMSGSIZE` for more than one message. Only on
  that error does `write` ask what the descriptor is, and sends the rest in pieces, if it is
  an end of a stream pair: a conversation answers `EMSGSIZE` to a datagram that is too long, and
  that one is refused whole. Nothing else pays for it. (`_pouch_pair.c` is apart from the rest because every program links
  `write`.)
- **A packet's short read.** The kernel keeps the rest of a message for the next read, and
  a packet socket drops it. `recv` and `recvmsg` read the whole message and give a part,
  with `MSG_TRUNC`. A plain `read` still finds the rest: the kernel's rule.
- **`MSG_DONTWAIT` through a second descriptor.** "Do not wait" is each descriptor's own on
  a hypha (operator vote 17), so the call is made through a dup that has it, and no other
  thread's call changes. It needs a free number: `ENOBUFS` or `ENOMEM` without one.
- **`MSG_NOSIGNAL`.** The `pipe` note goes to the process and cannot be held back for one
  call. Pouch's default ignores it. If the program catches SIGPIPE, a look with `poll` finds
  an end that is closed already; one that closes between the look and the write is heard.
- **`ioctl`.** `FIONBIO` sets the descriptor's own "do not wait"; `FIONREAD` answers what is
  left of the first message, a count here and not the yes or no of a `/net` socket. The
  descriptor is judged before the pointer: a null argument is `EFAULT` on an end.

Refused aloud: `SOCK_DGRAM` (a datagram socket never reads an end), `SCM_RIGHTS`,
`MSG_PEEK` and `shutdown` (an end closes whole) with `EOPNOTSUPP`, `SO_PEERCRED` (a hypha does
not say who holds the other side; `ENOPROTOOPT`), a destination with `EISCONN`. send and recv
on a plain descriptor that is no socket are `ENOTSOCK`; they were `ENOSYS`.

**An accepted AF_UNIX connection is the third kind.** `accept` returns the kernel's own
descriptor, which stats as a socket like a hypha's. `__pouch_pair_of` asks `SYS_FD_DEVCLASS`
which it is. A connection is a stream of bytes: none of the rules for messages apply, and the
block size says nothing about it. (The first form of 0073 took it for a packet end, so a
`recv` of a header threw the rest of the stream away: audit round 2, C2-2. The leg `recv-parts`
of `/bin/pouch-hello-sockets` asks for a header and then the body, on the device. It shares
one listener with `note-intr`: the boot registry holds sixteen names, and a name stays taken until
its poster exits, whatever it closes. A name of its own was the sixteenth: audit round 3, B3-2.) `MSG_DONTWAIT` is
`EOPNOTSUPP` on it unless the descriptor does not wait anyway, because the kernel lets nobody
double a connection and the flag is the file's. `FIONREAD` stays `ENOTTY`.

**Different from Linux, and silent.** An end's `O_NONBLOCK` is the descriptor's, so a child is
born with an end that waits, and `F_SETFL` on one duplicate does not reach another. A short
`read` or `readv` on a packet end leaves the rest, which the next `recv` takes for a message.
A native hypha with a queue of 17 to 32 KiB, handed to a ported program, reads as a stream.

Tests: `tools/test-pouch-pair.py`, the files against a model of a hypha on the host, with 33
planted faults (with an accepted connection beside the pair); `/bin/pouch-hello-pair` at every boot, between processes. The `ioctl` half is
in `tools/test-pouch-fstat-ebadf.py`, which runs the real `ioctl.c`.

## Names (0083)

`getaddrinfo` asks `/net/dns` in the caller's own name space (NET-DESIGN 5)
where musl would send datagrams to the servers of `/etc/resolv.conf`, which this
system has not, and wait for `127.0.0.1` until it gave up. The numeric forms and
`/etc/hosts` stay musl's and come first. What `getaddrinfo` answers:

| `/net/dns` | `getaddrinfo` |
|---|---|
| lines | the addresses, sorted as musl does |
| no line | `EAI_NONAME`: a caller may remember it |
| an error of the write or the read | `EAI_AGAIN`: it may not |
| not to be opened (a name space without a network) | `EAI_SYSTEM` and the errno |
| lines that hold no address | `EAI_FAIL` |

`AF_INET6` is `EAI_NODATA` without a question, netd having no such address, and
a name with a blank is `EAI_NONAME`, a blank being what ends the name in a
question. A signal's handler runs during the wait, `/net/dns` being a character
device, and does not end the lookup: the question stays asked and the read is
made again. `getaddrinfo` is a cancellation point; the
descriptor goes with a cancelled thread, and is closed by the system call itself:
`close` is a cancellation point too, and a thread that ends in it has closed
nothing. The canonical name is the name that was asked, `/net/dns` not telling an
alias's target. `getnameinfo` gives the number at once
(`NI_NAMEREQD`: `EAI_NONAME`), netd having no `ptr`. `res_query` and its
relatives are musl's and still look for a server that is not there.

## Data structures

`struct pouch_sock_slot[8]` — `in_use` / `state` / `kernel_fd`, plus the
AF_INET fields (`family`, `net_proto`, `ctl_fd`, `conn_n`, `ready_fd`,
the bound local addr, `bulk_hint`, `nonblock`). `family` is set once at
`socket()` and the two families never mix; `FAM_UNIX` is 0 so a zeroed
slot defaults to the older path.

## Concurrency

[[lock-pouch-sock-table]] guards every structural change. The read
discipline is the audit's F8: capture BOTH `in_use` and `kernel_fd`
inside the lock and set errno from the locals — reading `in_use` again
outside would let a concurrent `close` flip it and mis-categorize
`EBADF` vs `ENOTCONN`. The lazy `ready` open is the one place the lock is
DROPPED across a syscall, and it reconciles both outcomes on re-acquire
(slot closed → close the orphan, `EBADF`; a peer won the race → close
ours, return the winner).

Above that lock sits an inherited **single-user-per-socket** discipline:
post-resolve state inspection and the slot writes in `bind`/`connect`/
`accept` are not re-locked, so two threads racing `bind()` on one fresh
fd can both pass `state == FRESH` and orphan a listener handle. Every
later patch's direct slot writes ride the same assumption.

## Invariants enforced

- **[[inv-i1]] / [[inv-i28]] (composed).** A pouch socket reaches only
  the `/srv` and `/net` its Territory grants; the namespace IS the
  firewall, and pouch never touches hardware (netd owns the NIC).
- **P-1** — the socket family is the strongest evidence for it: the whole
  BSD API is implemented with four file syscalls, so ARCH §11.5's
  zero-socket-syscalls commitment holds without a single sentinel
  exception.
- **P-3** — `SOCK_NONBLOCK` at `socket()`, AF_INET6, `SOCK_RAW`, a
  protocol/type mismatch, and every unsupported `setsockopt` fail loud.

## Error paths

`connect` is **two-valued since (U)**: `EACCES` when the kernel names an
authority refusal (`-T_E_ACCES` from the /srv connect gate, carried out of
`devsrv_open_connect` through `spoor_open_errno`), `ECONNREFUSED` for every
other failure, a missing service included. `srv_open_errno` in 0006's
`connect.c` is the single place that decides it, and the distinction is
behavioural rather than cosmetic: `ECONNREFUSED` is the TRANSIENT AF_UNIX
error every client retries on, so reporting a permanent denial that way makes
a POSIX caller spin forever. `EACCES` (any bind failure) — **still** coarse by
the flat-`-1` collapse, and now the only half that is. `ENOTCONN` / `EBADF` from the slot
resolver. `ENOPROTOOPT` for unsupported options. `EOPNOTSUPP` for
unsupported flags. `POLLNVAL` for a FRESH or vacant tagged slot (the
POSIX EBADF surface for a poll).

## Performance

`poll` has a zero-copy fast path when no tagged and no negative fd is
present. An AF_INET `connect` is a ctl write plus a data open; a send is
one `SYS_write`. `SO_SNDBUF ≥ 128 KiB` before an AF_UNIX `bind` marks the
service BULK, so its connections get 128 KiB rings and a
kernel-attached mount negotiates a 128 KiB msize (CF-3 B).

## Prosecution

- **Every fd-consuming call must be tag-aware.** The completeness of that
  set is this surface's central obligation and has been breached three
  times (0015's `poll`, 0017's `shutdown`/`sendto`/`recvfrom`, 0038's
  stdio backends). The first two were fail-closed rather than dangerous,
  which is the tag design working. The third was not quite: the four
  `FILE` backends (`__stdio_read` / `_write` / `_close` / `_seek`) issue
  RAW syscalls on `f->fd`, so they are fd consumers that a sweep of the
  public wrappers never sees. `fdopen(sock)` gave a stream on which every
  operation failed (fail-closed), but `fclose()` on it "closed" a number
  the kernel never issued and STRANDED the slot with its kernel handles —
  a leak against a table of `POUCH_SOCK_MAX` = 8. Found by the audit of
  0035, not by a consumer: the ports that call `fdopen` (GNU make,
  dosbox-x) wrap FILE descriptors, and nobody wraps a socket.
  0038 maps the tag in read/write (`pouch_sock_kernel_fd`), routes close
  through `pouch_sock_close`, and answers `ESPIPE` to a seek.
  `/bin/pouch-hello-sockets` pins it: it wraps the connected client end in a
  `FILE`, writes and reads through it (including a `fscanf` pushback),
  requires `fseek` to fail with `ESPIPE`, `fclose`s it, and then requires
  the number of free slots — MEASURED by opening sockets until refusal,
  before and after — to be unchanged. The sweep rule that follows: a
  tag-awareness sweep lists every site that passes an fd to `__syscall` /
  `syscall` / `syscall_cp`, not every public function that takes an fd.
  Still raw and recorded: `freopen`'s `dup3` onto a socket stream (fails
  cleanly) and `__fdopen`'s `F_SETFD` / `F_SETFL` for the `e` / `a` modes
  (results ignored upstream too).
- `pouch_sock_poll_fd` vs `pouch_sock_kernel_fd` at every poll site.
- The slot-reuse reset list must cover EVERY field — `bulk_hint` was
  missing from it until #52, so a recycled slot could spuriously post
  `DMSRVBULK` on a later AF_UNIX bind.
- Every error path must close every already-opened fd exactly once (three
  fds per AF_INET socket, two of them opened at different times).
- `sun_path` must be explicitly NUL-terminated within the bound —
  without that check a fully-packed `sun_path` passes caller stack
  fragments as a service name.

## Seams

[[seam-pouch-sock-single-user]] (the multi-thread bind/connect race and
every direct slot write built on it) · [[seam-pouch-sendmsg]]
(on a slot socket still `ENOSYS`; no descriptor goes with a message) · [[seam-pouch-readyfd-aba]] (the
lazy ready-fd slot-reuse ABA, task #222 — pre-registered by the net-6b
round against this surface before it had a node).

## Caveats

- **`bind()` still collapses every failure into `EACCES`.** Right for the
  `PROC_FLAG_MAY_POST_SERVICE` denial it was written for, wrong for every other
  cause, and **reachable today**: the /srv registry runs at 15/16, so a third
  user's post fails and is reported as "permission denied" rather than
  exhaustion. A name already in use should be `EADDRINUSE`, a full registry
  `ENOSPC`. Not fixed with (U)'s `connect` half because the correct mapping
  needs the enumeration of what `SYS_walk_create` returns on the post path --
  adjacent scope, tracked at
  `memory/bug_pouch_socket_boundary_discards_the_cause.md`.

- `select()` and `pselect()` read every fd below `n`, and `n` is at most
  `FD_SETSIZE` (1024). All of them may be set: 0081 lifted the 64 that one
  `SYS_POLL` took, and `POLL_MAX_NFDS` is 1024 too. `poll()` of more entries than
  that is `EINVAL`. A set is written no further than the words of its first `n`
  bits, since a caller may have made it only that long. A closed
  fd is `EBADF` whatever its number. Until 0074 any fd of 64 or more was refused
  `EBADF` as a number no program could hold, which stopped being true when the
  handle table outgrew 64 slots. A program may hold 4096 descriptors now, so one
  whose number is past `FD_SETSIZE` can be polled and not selected on; the
  `FD_SET` guard below stops the store. The answer is the number of bits set,
  and `POLLHUP` goes to the read set alone (0075), as in the kernel's own
  translator ([[sub-kernel-vivarium]]); `exceptfds` asks for `POLLPRI`, which no
  object reports, so it never comes back set. An fd that answers and sets no bit,
  such as a pipe's read end in the write set once its writer has gone, leaves the
  wait, which goes on for the others and for the rest of the time: 0 is the
  timeout's answer and nothing else's. The sets are written on the way out alone, so a
  call that a signal or a closed fd ends, in whatever round, leaves them as they were.
  `tools/test-pouch-select.py` runs `select.c` on the host over a scripted poll, with
  fifteen faults. A socket pair whose other end has closed is
  writable, as on Linux, and the write says `EPIPE`.
- `POUCH_SOCK_MAX` is 8 concurrent sockets per Proc.
- **A socket fd cannot live in an `fd_set`, and that was a WILD WRITE until
  0039** (audit B-0 r2 F2; pre-existing). The tag makes a socket fd
  `0x40000000 | slot`; upstream's `FD_SET(d, s)` indexes `fds_bits[d / 64]`
  with no bound, so `FD_SET(sock, &set)` stored 128 MiB past a 16-long
  array — in APPLICATION code, before libc was entered; `select()` refuses
  the fd, but only afterwards. From the main stack that address is usually
  unmapped; from a heap-resident set it is someone's Burrow. 0039 makes
  `FD_SET` / `FD_CLR` / `FD_ISSET` `abort()` on a descriptor
  that does not fit the set — glibc's `__fdelt_chk`, and like it made in the
  descriptor's FULL width against the set's OWN size,
  `(unsigned long long)(d) < 8*sizeof(fd_set)`: the first version's
  `(unsigned)(d) < FD_SETSIZE` let a `long` 0x100000005 through as 5 and
  read `FD_SETSIZE` in the APPLICATION's macro context (audit r3 F3). It
  says why only when fd 2 is a terminal: fd 2 is routinely not stderr here
  (a prover is spawned with {0,1}; stratumd with none, so its fd 2 is its
  third real kernel handle), and the first version wrote ~110 bytes of
  English at that handle's cursor (r3 F4). The program dies of `snare:abort`,
  so a parent reads `WIFSIGNALED` `SIGABRT` (it read exit 127 until gcpark-b,
  2026-10-12, when `abort()` was `_Exit(127)`; [[sub-pouch-process]]).
  `pouch-hello-sockets`' `fdsetoob` child is the witness and requires exactly
  that signal. **0039 puts CODE into a PUBLIC
  header**: the guard is compiled into the PORT's objects, so a port is
  rebuilt, not relinked, to have it (in-tree that is automatic — a stale
  sysroot rebuild removes every port's output). This dossier and 0039 called
  it the series' FIRST public-header patch, adopting round 3 F8's premise;
  round 4 F6 found 0001, 0003-0010 and 0021 editing `bits/syscall.h.in`
  (installed `<bits/syscall.h>`) -- numbering constants, not code. It also
  routes `ppoll()` through the tag-aware `poll()` (it was a raw
  `SYS_poll`: POLLNVAL, counted ready, a busy-spin; the failure 0015 fixed
  in `poll()` and not there). **That is the honest minimum, not the fix.**
  The fix is socket fds that are small integers (a placeholder kernel
  handle per slot + an fd→slot side table), which lets `select()` work on
  sockets and retires the tag from every fd-consuming call — a redesign of
  0006 / 0016, its own chunk and audit, OWED. Until then a port that
  `select()`s on a socket stops.
- **`poll()` on an AF_UNIX socket: what was claimed, what was true, what is
  true now.** This dossier said on 2026-09-21 that a port which `poll()`s
  "works" and that `/pouch-hello-sockets` "pins both halves". Both false
  (audit r3 F1). 0039 only made `ppoll()` REACH the kernel's poll with the
  right handle; the kernel then sampled the SERVER's end of the connection
  for a client (`POLLIN` from the client's own unread request) and walked no
  hook list when a reply arrived. The prover leg that "pinned" it was decided
  by a scheduling race over that defect — green on the one boot the gate's
  first stage ran, then 57 of 58 failed ci-fleet boots and 17 of 17 failed
  SMP-gate boots, one signature. Now: the kernel polls both endpoints and
  walks the list on every ring mutation ([[sub-kernel-srvconn]]), and **0041**
  gives a CONNECTED AF_UNIX slot the stream-socket SHAPE in `poll()`: the
  kernel's row is pipe-like (`POLLHUP|POLLERR`, no `POLLIN` at a drained EOF —
  what the native 9P servers are written to), and a program written to sockets
  expects a peer's orderly close to read `POLLIN|POLLHUP` with no `POLLERR`
  -- and `POLLOUT` too when asked (round 4 F4): Linux's `unix_poll` reports a
  stream socket writable after the peer's close ("prevents stuck sockets"),
  and a writer waiting on `POLLOUT|POLLERR`, having lost the `POLLERR` here,
  would otherwise spin on a bare `POLLHUP` instead of writing and meeting the
  close in the write's error.
  The loop every port has — `POLLIN`? then `read`; 0 means closed — never sees
  its `POLLIN` otherwise and spins on a `poll()` that returns at once. Done
  once, at the boundary line. The prover's leg is sequenced by barriers so no
  schedule can turn it green over a broken kernel: the client polls only AFTER
  the server consumed its request, must see EXACTLY `POLLIN` with the
  connection still open, and after the server's close EXACTLY
  `POLLIN|POLLHUP`, then EOF.
- **An ACCEPTED AF_UNIX socket is not covered by 0041.** `accept()` returns
  the kernel handle untagged (0006's design), so `poll()` cannot tell it from a
  pipe without a kernel query per fd per call, and a pouch SERVER still sees
  the pipe-like row when its client closes. One in-tree pouch server does poll
  an accepted socket -- stratumd's fs_pool `pool_socket_pending`, a
  zero-timeout `poll(POLLIN)` that counts ANY revents as "a client has
  pipelined", `POLLHUP`/`POLLERR` included, so the pipe-like row changes
  nothing for it (this dossier said no server did until round 4 F5). Folds
  into the small-integer-socket-fd redesign above — an fd→slot side table
  covers accepted sockets too.
- **Timeout conversion (0042, round 4 F12, pre-existing since 0005).**
  `ppoll()` and `select()` fold a timespec/timeval into the kernel's
  millisecond `int`. They computed `tv_sec * 1000` in signed `long long`, UB
  past ~9.2e15 s: `tv_sec = 2^62` wrapped to a 0 ms timeout and returned 0 at
  once, where a TIME_MAX-style "forever" is common. `pselect()`'s microsecond
  round-up carried into `tv_sec` with a `+= 1` that overflowed at TIME_MAX
  (then `select()` answered `EINVAL`). 0042 clamps before the multiply
  (anything above `INT_MAX/1000` s is the `INT_MAX`-ms ceiling) and stops the
  carry at `INT_MAX` s. (`/pouch-hello-poll sleeper` is no leg of it but joey's sleeping
  program, [[sub-pouch-thread]].) `/pouch-hello-poll` leg 5 pins all three with a
  helper thread whose late byte the call must still be parked to receive.
- **The tag-aware set is still not the POSIX set** (census 2026-09-21: every
  site in the patched `src/` that passes an fd to a raw syscall, outside
  `src/network/`). That census method cannot see a call that takes a
  BITMAP or an ARRAY of fds — it missed `select` and `ppoll`, above, and
  its first version claimed here that every remaining call "fails
  visibly". Of the scalar-fd calls that remain, each does fail visibly, so
  none fabricates a value or leaks a slot — they are missing surface, and
  a port that needs one needs a patch. Since 0051 (B-3a) `fstat(sock)`
  answers `S_IFSOCK`, `lseek`/`pread`/`pwrite` on a socket `ESPIPE`, and
  `readv`/`writev` reach a socket through the tag-aware `read`/`write` as one
  gathered transfer, so a datagram is not split by the vector
  ([[sub-pouch-fs]]) -- for a pouch slot only: the conn fd an AF_UNIX
  `accept()` returns is a kernel handle, which the kernel reports `S_IFREG`.
  A datagram larger than the session's write payload is still cut by the 9P
  client (OPEN-BUGS 2026-10-14). `fcntl`,
  `dup` and `dup3` still never reach the kernel: their numbers are
  sentinel-parked for EVERY fd (`ENOSYS`; `dup2` onto a target is a
  documented kernel seam, [[sub-pouch-process]]), until B-3b's native dup and
  descriptor-status syscalls (`dec-2026-10-14-native-fd-calls`). So the
  commonest way to make a socket non-blocking, `fcntl(sock, F_SETFL,
  O_NONBLOCK)`, does not work yet — `ioctl(FIONBIO)` and 0028's
  `SOCK_NONBLOCK` do. OPEN, owned by B-3b; small-integer socket numbers by
  B-3k.
- **A stale doc-comment contradicts the live `SO_PEERCRED` marshal.**
  `getsockopt.c`'s top-of-file comment still says `ucred.uid` / `ucred.gid`
  are "0 at v1.0 (Thylacine has no uid model)"; the live A-3 marshal below
  sets them from the peer's `principal_id` / `primary_gid`. The comment is
  wrong, the assignment is right — read the code, not the header.
- `recvfrom`'s `src` is the connection's RECORDED remote, not the
  per-datagram sender — right for a connected socket or the UDP
  request/reply idiom, wrong for a promiscuous receiver.
- `ppoll`/`pselect` IGNORE their `sigset_t` — precisely the race those
  calls exist to eliminate.
- `select(0, NULL, NULL, NULL, +tv)` (the portable-sleep idiom) returns
  `ENOSYS`; the zero-timeout form returns 0. The comment says "Thylacine
  has no sleep syscall at v1.0", which 0022 has since retired for
  `nanosleep` — the select arm was never revisited.
- netd's `check_ready` reports `can_recv()`, false for a TCP listener, so
  `poll(listener, POLLIN)` does not wake on a pending accept (task #220);
  the blocking `open(listen)` is the working path.

## Provenance

[[chg-2026-05-23-p6-poll]] (0005) → [[chg-2026-05-23-p6-sockets]] (0006 +
the kernel byte-mode SrvConn; [[adt-sockets12-r1]] 2 P1) →
[[chg-2026-05-26-16c-pre]] (0014 + 0015) →
[[chg-2026-06-18-net5-af-inet]] (0016; [[adt-net5-r1]]) →
[[chg-2026-06-18-net6a2-datacalls]] (0017) →
[[chg-2026-06-18-net6b-poll-bridge]] (0018, the readiness fd) →
[[chg-2026-07-08-cf3b-bulk-ring]] (0020, the bulk hint) →
[[chg-2026-07-22-52-nonblock]] (0028) →
[[chg-2026-09-06-9p-identity-absorb]] (the A-3 `SO_PEERCRED`-carries-principal
marshal in 0006, folded at the docs/reference retirement). 0038 (stdio over
a tagged fd) landed with the Boosty B-0 libc fixes, 2026-09-21; its audit
record is `memory/audit_pouch_0033_0035_closed_list.md` finding F4. (U) the
/srv connect gate, 2026-09-23: `connect`'s errno stopped collapsing an
authority refusal into `ECONNREFUSED`, and `pouch-hello-sockets` grew the
`xproc-gate` leg -- the two-Proc boundary test the gate's round-1 F3 left
owed. Closed list: `memory/audit_u_srv_connect_gate_closed_list.md`.
