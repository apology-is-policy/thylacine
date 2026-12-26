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
  - usr/lib/pouch/patches/0079-pouch-internet-sockets.patch
  - usr/lib/pouch/patches/0081-pouch-poll-every-descriptor.patch
  - usr/lib/pouch/patches/0083-pouch-names-through-net-dns.patch
  - usr/lib/pouch/patches/0084-pouch-unix-descriptors.patch
  - usr/lib/pouch/patches/0085-pouch-vectors.patch
  - usr/lib/pouch/patches/0087-pouch-long-waits.patch
  - usr/pouch-hello/hello-sock.h
  - usr/pouch-hello/pouch-hello-dgram.c
  - usr/pouch-hello/pouch-hello-net.c
  - usr/pouch-hello/pouch-hello-sockets.c
  - usr/pouch-hello/pouch-hello-poll.c
  - usr/pouch-hello/pouch-hello-pair.c
audit: hard
guarded-by: [inv-i1, inv-i28]
validated-by: [prose, gate-smp]
locks: []
design: ["docs/POUCH-DESIGN.md", "docs/NET-DESIGN.md", "docs/BROWSER-IPC-DESIGN.md"]
created: 2026-08-01
updated: 2026-12-26
---
## Purpose

The BSD socket API on a kernel with **no socket syscalls at all** — the
committed ARCH §11.5 / NOVEL #1 position. **A socket is a descriptor of the
kernel's own**, and the library keeps nothing about it: no table, no lock, no
number of its own making. What a socket is, `fstat` says; where it is bound
and to whom it is connected, netd or `/srv`; whether it waits, the kernel. So
`poll`, `select`, `dup`, `fcntl`, close-on-exec, `fork` and `spawn` are any
descriptor's. `poll` / `select` / `ppoll` / `pselect` live here too.

The series holds two older schemes and their replacement: 0006, 0014 to 0018,
0020, 0028, 0038, 0039 and 0041 built and mended a table of eight userspace
slots behind numbers from `0x40000000` up. 0079 took AF_INET out of it and
0084 AF_UNIX, and deleted `_pouch_socket.[ch]`. What those patches still
contribute after 0084 is named below; the rest is history.

## Contract

`__pouch_sock_kind` (`_pouch_net.c`) is the one question every socket call
asks first: 0 for a conversation of netd's, 1 for an AF_UNIX socket, -1 with
`EBADF`, `ENOTSOCK`, or `EOPNOTSUPP` for a conversation that is no program's
socket. It reads `S_ISSOCK` and the inode number: netd's is
`1 << 40 | protocol << 32 | N << 8 | file`.

| Socket | The descriptor is |
|---|---|
| `AF_INET`, stream or datagram | the `data` file of `/net/tcp/N` or `/net/udp/N` ([[sub-netd-server]], [[sub-netd-stream]], [[sub-dgram]]) |
| `socketpair(AF_UNIX)`, stream or seqpacket | one end of a hypha ([[sub-kernel-hypha]]) |
| a connection to or from a name of `/srv`, either end | a byte-mode SrvConn endpoint ([[sub-kernel-srvconn]]) |
| a listener | the service's post, a `KObj_Srv` ([[sub-kernel-devsrv]]) |
| `socket(AF_UNIX)`, neither bound nor connected | a hypha end whose other end is closed, on a descriptor with the transfer right alone |

- No new kernel surface for sockets: `open`, `read`, `write`, `pread`,
  `pwrite`, `close`, `fstat`, the post, `SYS_SRV_ACCEPT`, `SYS_SRV_PEER` and
  the descriptor calls.
- Another family is `EAFNOSUPPORT` (AF_INET6 too: whoever tries both goes on
  to the IPv4 address on that answer); another type or protocol
  `EPROTONOSUPPORT`.

## Mechanism

### AF_INET: a conversation's data file (0079)

`socket()` opens `/net/<proto>/socket` and the answer **is** the `data`
descriptor. No `/net` in this namespace, or a dead one, is `ENETDOWN`.

**The question stands in the offset.** A conversation has no position, so the
high bits of a `pread`/`pwrite` offset say what is asked (`POUCH_ASK_*`; the
kernel's `P9_DATA_*`; NET-DESIGN 3.5): do not wait, peek, with an address
header, both ends, readiness, and "the rest", by which an error is not told.
A file that is no conversation refuses every one of them with `ENOTSOCK`
before its server hears of it, so a wrong descriptor costs nothing.

**Verbs go through `ctl`, opened by name for one write.** That is the only
place where the number N is used as a name, and it is guarded twice: the
`ctl` that was opened must be of the socket's own device (this process may
have another `/net`, where N is a stranger's: `ENETDOWN`), and the descriptor
must still be conversation N after the open (another thread may have closed
it: `EBADF`). An open `ctl` keeps N, and netd gives a number again only after
all the others.

- `connect` writes the verb, then waits by a readiness read for `POLLOUT`,
  then reads the error. A dial goes on in netd whoever waits for it: a caught
  note may end the wait (`EINTR`), and the next `connect` waits on the same
  dial. A socket that does not wait says `EINPROGRESS`, then `EALREADY`.
- `accept` opens `/net/tcp/N/accept`, which takes the call that waits longest
  and becomes it, and never waits. On `EAGAIN` it waits for `POLLIN` on the
  listener and tries again. The device is compared **before** the open: a
  stranger's call is not to be taken.
- `connect` and `accept` are cancellation points also where nothing is waited
  for. In a call of several steps, those after the first run with
  cancellation masked (`__pouch_cancel_later`): what was moved must be told.
- A datagram with an address, in or out, has Plan 9's 52-byte header before
  it, in one transfer: an entry of its own in front of the caller's vector
  (`SYS_VECTOR_IO`, 0085). The longest datagram is 32,512 bytes, `EMSGSIZE`
  beyond.
- **What the caller has no room for** goes into entries behind the caller's
  own, which all name one 4 KiB buffer on the stack: a byte more tells that a
  datagram was cut, `MSG_TRUNC` asks for the whole length, and a packet pair
  gives up the rest of its message. No call here copies, allocates or maps.
- A stream's vector is one call, and the kernel sends all of it.
  `MSG_WAITALL` alone goes on by itself.
  Behind the first bytes a cancellation is left for the next call, on a socketpair as on
  a connection, so what was moved is told (`__pouch_cancel_later`).
- `recvmsg` gives `IP_PKTINFO` whenever there is room for it: the option that
  asks for it would be state.
- `setsockopt` accepts what already holds (no Nagle, fixed buffers, no
  fragments, `SO_REUSEADDR`) and refuses the rest with `ENOPROTOOPT`,
  `SO_KEEPALIVE`, `SO_LINGER` and `SO_RCVTIMEO` among it.

### AF_UNIX by name (0084)

The names are those of `/srv`: `"/srv/NAME"` or `"NAME"`, printable, up to 64
bytes, ended by a NUL or by the length given; for `connect` one component
more, a file of a service that speaks 9P (corvus's `ctl`; what comes back is
then that file, and **no socket**: a `send` on it is `ENOTSOCK`, a `write`
works).

**A step makes its object on a number of its own and MOVEs it onto the
socket's** (`become`, `SYS_HANDLE_DUP_TO` with `MOVE` and `EXPECT`), in one step of the
kernel's. A call on another thread meets the socket as it was or as it is,
never a number that is nobody's. Close-on-exec and "do not wait" go along, read
only when the object is there: what another thread says of the descriptor while
`connect` waits is kept.
The MOVE names the socket that the step began with, and the kernel compares
as it puts the new object there: the
device and inode number that `fstat` gives of a fresh socket are its own for
good, and an object that is nothing yet stays that. (They are a pair's own too,
but no connection's: all connections have number 0 of one device.) Another
object there (`ESTALE`, which `gone` puts into the call's own words) is another
thread's doing, and so is the step's own object on the socket's number, which was free then. If it closed the socket, the call is `EBADF` and whatever has
the number now is not touched; if it bound or connected it first, the call
answers what it would have on such a socket. Two threads that bind one fresh
socket: both may post, and the later one is `EINVAL`; its name stays taken, as
after any close of a listener.

**A fresh socket is a real object.** `SYS_HYPHA` with a queue of 4 KiB, its
other end closed. Its descriptor has the transfer right alone, so `read` and
`write` are refused by the kernel (`EBADF`), and the library asks what it is
only then and says `ENOTCONN`: an end of file would have been a lie. `poll`
says `POLLHUP`, as Linux does. `setsockopt(SO_SNDBUF)` of 128 KiB or more
before `bind` turns it into one with a queue of 8 KiB, which is how the wish
for the larger rings is kept without a table ([[sub-kernel-srvconn]] BULK).

- `bind` posts the service: clients are queued from then on, before `listen`,
  which only checks that the socket is bound.
- `accept` is a cancellation point. With "do not wait" on the listener the
  kernel answers `EAGAIN` (operator vote 222), and `poll` says `POLLIN` when a
  client waits.
- `connect` is two-valued: `EACCES` when the kernel names an authority refusal,
  `ECONNREFUSED` for everything else, a missing service included. The
  distinction is behavioural: `ECONNREFUSED` is the transient error a client
  retries on, and a permanent denial told that way makes it spin. What the
  program ran short of (`EMFILE`, `ENOMEM`) is told as it is.
- `connect` is a cancellation point, and a caught signal may end it (`EINTR`, or
  the kernel begins the open again with `SA_RESTART`), under the rule of every
  open of a 9P file (ARCHITECTURE.md section 8.8.3): before the open is asked
  for, or when the service has answered the flush. **A service that never
  answers is not left by a signal nor by a cancellation.** The first open, of
  `/srv/NAME`, fails by itself when the kernel's time for a new session is over
  (`SRVCONN_HANDSHAKE_DEADLINE_NS`, `ECONNREFUSED`). The second, of a file of
  the service, waits until the service answers or ends, or the process is
  killed.
- While the service's file is asked for its root is open, and a cancellation is
  told by the call instead of ending the thread there (`__pouch_cancel_later`);
  the root is closed first. There is no `pthread_cleanup` record, which a
  handler that leaves by `siglongjmp` would leave on a dead stack. What such a
  jump does leave is the root's number and a masked cancellation.
  A thread that masks cancellation itself (`PTHREAD_CANCEL_MASKED`) is told of
  one by either open, `ECANCELED`, and its state is off from then on, as after
  every call of musl's. A cancellation that comes behind the open's number
  does not end the call: `connect` answers 0, and the thread ends at its next
  point.
- `SO_PEERCRED` at the accepted end carries the connecting Proc's
  **kernel-stamped principal** (`SYS_SRV_PEER`), which that Proc cannot forge.
  A trusted-local server (a per-user stratumd) stamps create-ownership from
  it; it is the load-bearing local identity channel ([[inv-i22]]). The
  client's end, and an end of a pair, answer `ENOPROTOOPT`: the kernel does
  not say who serves.
- `lstat` of `/srv/<name>` is `ENOENT`, `unlink` and `chmod` 0 (0014), so the
  idiomatic unlink-then-bind goes through; a name that is really taken fails
  in `bind`.

| Call | fresh | listener | connection |
|---|---|---|---|
| `bind` | posts | `EINVAL` | `EINVAL` |
| `connect` | dials | `EINVAL` | `EISCONN` |
| `listen` | `EINVAL` | 0 | `EINVAL` |
| `accept` | `EINVAL` | the next client | `EINVAL` |
| `read`, `write`, `send`, `recv` | `ENOTCONN` | `ENOTCONN` | bytes |
| `lseek`, `pread`, `pwrite` | `ESPIPE` | `ESPIPE` | `ESPIPE` |
| `fsync` | `EINVAL` | `EINVAL` | `EINVAL` |
| `getsockname` | the family | `EOPNOTSUPP` | the family |
| `getpeername` | `ENOTCONN` | `ENOTCONN` | the family |
| `shutdown` | `EOPNOTSUPP` | `EOPNOTSUPP` | `EOPNOTSUPP` |

### socketpair (0073)

`socketpair(AF_UNIX, SOCK_STREAM or SOCK_SEQPACKET)` is one hypha. What a
socket has beyond a file is in `_pouch_pair.c` and `_pouch_pair_msg.c`, and
works from the descriptor alone:

- **The type is the size of the queues**: 32 KiB for a stream and 64 KiB for
  packets, which `fstat` shows every holder as the largest message, 16 or 32
  KiB. A table in the process that made the pair would leave a child ignorant
  of it.
- **A stream's long write.** A hypha answers `EMSGSIZE` for more than one
  message. Only on that error does `write` ask what the descriptor is, and
  sends the rest in pieces, if it is an end of a stream pair: a conversation
  answers `EMSGSIZE` to a datagram that is too long, and that one is refused
  whole. Nothing else pays for it. (`_pouch_pair.c` is apart from the rest
  because every program links `write`.)
- **A packet's short read.** The kernel keeps the rest of a message for the
  next read, and a packet socket drops it. `recv` and `recvmsg` read the whole
  message and give a part, with `MSG_TRUNC`. A plain `read` still finds the
  rest: the kernel's rule.
- **`MSG_DONTWAIT` through a second descriptor.** "Do not wait" is each
  descriptor's own on a hypha (operator vote 17), so the call is made through
  a dup that has it, and no other thread's call changes. It needs a free
  number: `ENOBUFS` or `ENOMEM` without one.
- **`MSG_NOSIGNAL`.** The `pipe` note goes to the process and cannot be held
  back for one call. Pouch's default ignores it. If the program catches
  SIGPIPE, a look with `poll` finds an end that is closed already; one that
  closes between the look and the write is heard.
- **`ioctl`.** `FIONBIO`, `FIOCLEX` and `FIONCLEX` are `fcntl`'s on every
  descriptor ([[sub-pouch-tty]]); `FIONREAD` answers what is left of the first
  message.

**A connection by name has no messages**: none of the rules above apply to
it, and the block size says nothing about it. `__pouch_pair_of` asks
`SYS_FD_DEVCLASS` which of the two a descriptor is. (The first form of 0073
took an accepted connection for a packet end, so a `recv` of a header threw
the rest of the stream away: audit round 2, C2-2.) `MSG_DONTWAIT` is
`EOPNOTSUPP` on it unless the descriptor does not wait anyway, because the
kernel lets nobody double a connection and the flag is the file's.

Refused aloud on every AF_UNIX socket: `SOCK_DGRAM`, `SCM_RIGHTS`, `MSG_PEEK`
and `shutdown` (`EOPNOTSUPP`; a socket closes whole), a destination
(`EISCONN`).

### poll and select

- The kernel gets the caller's own array where no entry is negative and none
  asks by `POLLRDNORM` or `POLLWRNORM`; else a copy of the entries that count.
  A negative fd is passed over: the kernel would call it `POLLNVAL`, which
  counts as ready, defeats the timeout and spins the caller. The zero-fd form
  is the kernel's sleep, in `select` too.
- **The shape of a stream socket (0041, for both ends since 0084).** The
  kernel reports a `/srv` connection as it does a pipe: after a close
  `POLLHUP|POLLERR` and no `POLLIN` at a drained end. A program written to
  sockets expects `POLLIN|POLLHUP` and takes `POLLERR` for a pending error; the
  loop every port has (`POLLIN`? then `read`; 0 means closed) would spin. So an
  entry that comes back with `POLLHUP` is asked what it is, and a connection
  gains the `POLLIN` and `POLLOUT` that were asked for and sheds `POLLERR`.
  Only a hang-up pays for the question. A listener's `POLLHUP`, that its
  service is gone, stays. For AF_INET netd answers with the right shape.
- `ppoll` and `pselect` with a mask take `SYS_NOTE_WAIT`'s poll form: the swap
  and the wait are one step ([[sub-pouch-signal]]).
- `select` reads every fd below `n`, at most `FD_SETSIZE` (1024), and asks for
  them in one call (0081). It writes the sets on the way out alone, and no
  further than the words of the first `n` bits; a call that fails leaves them
  as they were. The answer is the number of bits set; `POLLHUP` goes to the
  read set alone (0075), as in the kernel's own translator
  ([[sub-kernel-vivarium]]). An fd that answers and sets no bit leaves the
  wait, which goes on for the others and for the rest of the time: 0 is the
  timeout's answer and nothing else's.
- **`FD_SET` / `FD_CLR` / `FD_ISSET` abort on a descriptor that does not fit the
  set** (0039), compared in its full width against the set's own size. A
  process may hold 4096 descriptors, so one past 1023 can be polled and not
  selected on. The guard is code in a PUBLIC header, compiled into the port's
  objects: a port is rebuilt, not relinked, to have it. It says why only where
  fd 2 is a terminal, since fd 2 is routinely another file here.
- **A wait is a count of nanoseconds (0087)**, made of a time in one place, and
  292 years for what is longer. `SYS_POLL` takes milliseconds in an `int`, so a
  wait of more than 24.8 days goes to `SYS_NOTE_WAIT`'s poll form, under the
  mask that the thread has. Until 0087 it ended there (0042), and the caller
  read the 0 as the end of its own time. The kernel's side is `poll_deadline_at`
  ([[sub-kernel-poll]]): over a kernel without it such a wait still ends there.
  `/pouch-hello-poll sleeper` tests none of this: it is the program that sleeps
  under joey's eyes ([[sub-pouch-thread]]).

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

None that outlives a call. `struct pouch_conv` (`_pouch_net.h`: protocol, N, the
device, the bytes that wait) and `struct pouch_pair` (`_pouch_pair.h`: the kind,
the type, the largest message, what is left of the first one) are what `fstat` and
one question to the kernel said just now, on the caller's stack.

| Queue of the hypha | What it is |
|---|---|
| 32 KiB | an end of a stream pair |
| 64 KiB | an end of a packet pair |
| 4 KiB, 8 KiB | a fresh socket, and one that asked for large rings; only while the other end is closed, nothing waits and it polls as hung up |

## Concurrency

There is no shared state here, so there is no lock. What is left is the race
every descriptor has, a close and reuse of its number by another thread, and
it is met at four places: a verb (asked again once `ctl` is open), `accept`
and `connect` after a wait (asked again), an AF_UNIX step at its MOVE
(the kernel compares), and a number this library made and gives back, which is not
closed again after `EBADF` (`shut`).

## Invariants enforced

- **[[inv-i1]] / [[inv-i28]] (composed).** A pouch socket reaches only the
  `/srv` and `/net` its Territory grants; the namespace IS the firewall, and
  pouch never touches hardware (netd owns the NIC).
- **P-1** — the whole BSD API is made of file calls and descriptor calls, so
  ARCH §11.5's zero-socket-syscalls commitment holds.
- **P-3** — an unsupported family, type, option or flag fails loud.

## Error paths

The descriptor is judged before the pointer and the flags, as on Linux: `EBADF`,
`ENOTSOCK`, `EOPNOTSUPP`, then `EFAULT`, `EINVAL`. The library asks what a descriptor
is only after the kernel has refused, so a good call pays for no question. The answers
by state are in the table above; `connect`'s two, `bind`'s one and the options that are
refused stand in Mechanism and Caveats. A failed step leaves the socket what it was, and
its own object closed.

## Performance

`read` and `write` are one system call on every kind, and so are `send` and `recv` on an
AF_INET socket. On an AF_UNIX one those two are four: the kernel refuses the offset that asks
a conversation (`ENOTSOCK`), an `fstat` and the device's letter say what the descriptor is,
and then the bytes move. A program that minds uses `read` and `write`. An AF_INET verb is an
open, an `fstat` of each of the two files, a write and a close. `connect` and `accept` add
one readiness read each time they wait. `poll` hands the kernel the caller's array and asks
nothing of an entry that did not hang up. A service whose poster asked for `SO_SNDBUF` of
128 KiB before `bind` has 128 KiB rings, and a kernel-attached mount on it an msize of the
same (CF-3 B).

## Prosecution

- **A number that is not looked at again after a wait, or after an open by
  name, is a stranger's.** Every use of N as a name needs the device compared
  and the descriptor asked again; faults for each are in
  `tools/host-tests/netd/faults.py` (`pouch`).
- **Whose a socket is comes before what it is.** `__pouch_pair_of` reads a
  conversation of netd's as a connection of `/srv`'s, so whoever asks it without
  `__pouch_sock_kind` before must mean that. `poll` did not: it took `POLLERR`
  from an internet socket whose dial had failed (0084 before its first boot;
  found by `tools/test-pouch-net.py`).
- **An offset that asks is not the program's.** `send` and `recv` give the
  kernel one (`POUCH_ASK`), and it looks at the descriptor's rights before the
  offset. So a refusal by rights is answered with what the descriptor is
  (`ENOTCONN`, `ENOTSOCK`), and never by `__pouch_at`, which says `ESPIPE`
  (0085 before its first boot). The waits of `accept`, `connect` and
  `MSG_WAITALL` make the raw call for that reason, and `test-pouch-unix.py`
  refuses a `pread` in `_pouch_*.c`.
- **Asking changes errno.** `__pouch_pair_of` and `__pouch_sock_unjoined` are
  asked only after the kernel has refused, and the caller's error must survive.
- **A fresh socket must never look like an end of file.** Its descriptor's
  rights are the whole of it: with a read right, `read` returns 0.
- **Every step that makes an object closes it on every way out**, and the
  socket stays what it was: a failed `bind` or `connect` leaves it fresh.
- **An error is told once.** Whoever reads it on the way (`connect`'s own
  look, a later step of a transfer) must hand it to the caller or leave it.
- The four `FILE` backends issue raw syscalls on `f->fd`: a sweep of socket
  behaviour lists every site that passes an fd to a syscall, not every public
  function that takes one. That sweep missed one set of sites each time while
  sockets had numbers of their own (0015, 0017, 0038, 0039).

## Tests

On the host: `tools/test-pouch-unix.py` (AF_UNIX by name over a model of
`/srv` and of the handle table, with a second thread that takes the socket's
number, or says something of it, at every step of a call but the last),
`test-pouch-pair.py` (a model of a hypha),
`test-pouch-select.py` (a scripted poll), `test-pouch-net.py` (the internet
sockets over netd's own server; all its planted faults by
`tools/test-netd-faults.py pouch` and `dgram`). Each carries planted faults.
`test-pouch-fstat-ebadf.py` runs the real `ioctl.c`.

On the device at every boot: `/bin/pouch-hello-sockets`, `-pair`, `-net`,
`-dgram`, `-poll`, each matched by its leg census. `recv-parts` shares one
listener with `note-intr`: the boot registry holds sixteen names, and a name
stays taken until its poster exits.

## Seams

[[seam-pouch-sendmsg]] (no descriptor goes with a message).

What another thread says of the descriptor's flags between `become`'s look at them
and its MOVE is lost: the MOVE brings the flags along that were read.

## Caveats

- **`bind()` on a name says `EACCES` for almost every failure** (`EMFILE` and
  `ENOMEM` apart, of `/srv`'s own open too): the kernel's post answers a flat -1, so a name already
  taken (`EADDRINUSE`) and a full registry read as "permission denied".
  Tracked at `memory/bug_pouch_socket_boundary_discards_the_cause.md`.
- **Closing a listener does not take its name back**; only its poster's exit
  does. A client then waits in the queue of a service nobody serves, where
  Linux says `ECONNREFUSED`.
- **A listener is a post and no file**: it cannot be dup'd, no child is born
  with it, and a second thread's waiting `accept` on one listener fails. One
  that stands at 0, 1 or 2, where a stream was closed, is left out of
  `posix_spawn`'s three streams ([[sub-pouch-process]]).
- A name longer than 64 bytes, or outside `/srv`, is `EINVAL`.
- An end's `O_NONBLOCK` is the descriptor's own on a pair, so a child is born
  with an end that waits, and `F_SETFL` on one duplicate does not reach
  another. A dup of a fresh socket does not follow a later `connect`.
- A short `read` or `readv` on a packet end leaves the rest, which the next
  `recv` takes for a message. A native hypha with a queue of 17 to 32 KiB,
  handed to a ported program, reads as a stream.
- `SO_KEEPALIVE`, `SO_LINGER`, `SO_RCVTIMEO` and `SO_SNDTIMEO` are
  `ENOPROTOOPT`.

## Provenance

[[chg-2026-05-23-p6-poll]] (0005) → [[chg-2026-05-23-p6-sockets]] (0006 +
the kernel byte-mode SrvConn; [[adt-sockets12-r1]] 2 P1) →
[[chg-2026-05-26-16c-pre]] (0014 + 0015) →
[[chg-2026-06-18-net5-af-inet]] (0016; [[adt-net5-r1]]) →
[[chg-2026-06-18-net6a2-datacalls]] (0017) →
[[chg-2026-06-18-net6b-poll-bridge]] (0018) →
[[chg-2026-07-08-cf3b-bulk-ring]] (0020, the bulk hint) →
[[chg-2026-07-22-52-nonblock]] (0028) →
[[chg-2026-09-06-9p-identity-absorb]] (`SO_PEERCRED` carries the principal) →
[[chg-2026-09-21-pouch-b0-libc]] (0038, 0039; [[adt-pouchb0-r2]] to
[[adt-pouchb0-r4]]) → [[chg-2026-09-21-srvconn-two-endpoint-poll]] (0041) →
[[chg-2026-12-22-handle-table-grows]] (0074) → B-3k's internet sockets (0079)
→ [[chg-2026-12-25-a-socket-is-a-descriptor]] (0084) →
[[chg-2026-12-25-one-call-for-several-buffers]] (0085) → the long waits of
`select` and `ppoll` (0087).
