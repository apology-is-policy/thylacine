# When the network service dies

Status: DECIDED (operator, 2026-12-25, vote 226: "It simply works again"). Sections 3 to 7 are binding. Finding (gu).

## 1. What happened before

- warden starts `netd` from its manifest with `restart = on-crash`. The policy held only until netd said `READY`: a driver
  that had served was settled as "up" and never started again.
- joey opens `/srv/net` once at boot and mounts that one 9P session at `/net`. Every process in the system has a copy of the
  mount, and all copies share the one session.
- So when netd ended, for any reason, the machine had no network until it was restarted. A panic is enough: netd is built to
  abort on one, integer overflow included.

ARCHITECTURE 9.3 promises more: "`init` (or a designated supervisor) detects the crash and restarts the driver. ... Clients
reconnect; resume."

## 2. What is lost in any case

Every open conversation. TCP's state is netd's memory. An open `data` file answers an error, and a listener has to announce
again. The address may change with the new lease. A restart of a network stack in user space costs this on every system, and
saving TCP's state across a crash is not proposed. The question is only whether the next `connect` works.

## 3. Who starts it again: warden

warden keeps every service whose manifest asks for it, each with its own restart limit and back-off; 60 s of service clear
the count (vote M92). A service that posts a name is kept only if its manifest says so in a word of its own
(`clients = reopen`), because somebody has to find it again: netd says it. nocturned and virtio-serial do not, until it is settled who reconnects to them.

netd's allowance (its NIC, its DMA pool) is cut from the grant again, as at every restart during bring-up. The old one's
descriptors do no harm: the kernel takes the device's bus mastering away when its driver dies, before the pages are freed,
and resets the device at the next claim before it gives it back.

warden waits for every service it keeps at the same time. A back-off or a slow start of one does not delay the reaping of
another. Nor does an open trusted-path panel: warden names an end before it acts on it, and the console keeps such log lines
until the panel closes instead of holding up who says them (vote 235, IMPERIUM-DESIGN 11.3). Only when 8 KiB of them are kept
does the next one wait.

**During the boot** there is no mount yet that could find a new netd: joey has to open `/srv/net` once. warden's readiness
line names the services that it starts again under their names (`READY netd`, `STAYING netd`), and where netd is one of them
joey asks for 15 s, which is a back-off and a start (10 s) with room. Without that a netd that died in the boot's first
seconds would have cost the machine its network until the next boot, with a new netd running.

## 4. Who finds the new one: the mount

**What others do.** Plan 9 leaves a dead mount dead, and whoever needs it mounts again by hand. In QNX and MINIX 3 a name is
looked up when it is opened, so the next open finds the new service and programs notice nothing but their lost connections.
For the compositor the operator chose Plan 9's way (votes M104 to M106). `/net` differs: every program uses it, and a
program that has survived, a browser for instance, has nothing else to rebuild.

**The rule.** A 9P session made by opening a name in `/srv` remembers the name. When its server is gone, the next path that
crosses a mount of the session's root opens the name again and goes on in the new session. It serves every such mount:
`/net`, `/dev/tapestry`, `/dev/nocturne`, `/mnt/mac` where it is one.

- **Only a crossing.** What was open before stays dead: files, directories, a working directory, a root (I-11). So does a
  mount whose source is a directory below the session's root, and a mount made upon a directory inside the old tree: both
  name a tree that is gone. What is the root is a mark of the kernel's own on it and its clones, not its number: a server may
  give a directory the number the root has.
- **What a namespace covers stays covered.** A namespace that has mounted something upon a directory inside the old tree
  keeps the dead mount: in the new tree nothing would cover that directory, and a path would open what somebody chose to
  hide. Its paths fail as they did before there was this rule, until the inner mount is taken away; every other namespace
  goes on. Nothing in the system mounts below `/net`, `/dev/tapestry`, `/dev/nocturne` or `/mnt/mac`.
- **No service there.** The crossing fails as it always did, at once. The kernel neither waits nor tries again; the next path
  asks again.
- **Once for all.** All namespaces that hold the mount share the session, so the first path opens the name and the others
  wait for it, interruptibly. If its server dies meanwhile, or the opener is killed, one of those who waited opens in its
  turn. The same if the opener is stopped, by a debugger or as a suspended job: nobody owes it a resume, so a stop ends its
  handshake, the turn passes on, and it looks again when it is continued. If a server that lives does not answer within the handshake's time limit (5 s), all who waited are told so: each of
  them would sit through it in turn.

## 5. In whose name

- **The client is the one for whom the first session was made**, by value: its principal, its process number, its stripes. Never
  the walker, whose path only happens to be the first: it would lend its identity to everybody who shares the mount, or gain
  the maker's (I-22).
- **Without the console.** Console attachment is something a process has now. A mount does not keep it.
- **On the maker's account.** A session costs about 70 KiB of kernel memory. What paid for the first one pays for the next,
  also when the maker has ended: never the walker, who may have nothing left and would lose the mount for everybody, and
  nobody where the system made the mount.
- **The server must be the one it was**: the same principal, and a trusted post stays a trusted post. The registry already
  keeps a dead trusted name from being taken by a user's post; a user's own name can be taken by another user, and a mount
  does not follow it there (I-23).
- **Not by itself.** A server whose own path crosses its own mount is refused at once, whether it would open the name or
  wait for somebody who does. It would wait for its own answer, and hold up everybody else until the time limit.

## 6. What the mount table says of a source

Three rules read a mount entry's source by its device number, and a new session has a new one. (It has to: with the old number,
mount points and the exec cache, both keyed on it, would take files of the new server for files of the old.)

- The path that finds the new session puts its root into this namespace's own entries in the old one's place, under the
  namespace's lock. Other namespaces do so on a path of their own (I-1).
- **I-3.** The replacement is checked like a mount. A source that would close a ring of mounts is refused with `ELOOP`.
- **`MNOEXEC`** covers the files of every session that served the mount, the dead ones and one that this namespace has not
  met yet: a file of it may have come by birth or by an offer (I-12).
- **The shed** after a change of root (ARCHITECTURE 9.6.10) reaches from a source into the newest session's tree as well.

## 7. How long things live

All sessions made from one opened name share one record. It holds the newest session's root, so that a session lives between
two paths, and it is held by its sessions. When the newest is the last one left, the record lets it go. So a service that dies
n times leaves one record and the sessions still in use, never a chain, whatever a user's own service does.

At most one opening is under way for a record. A connection counts against its registry's limits like any other.

**A place for the system's mount.** Any program may open `/srv/net` by itself. Before this rule the one session behind `/net`
was made at boot, ahead of every program; now it is made whenever netd is a new one, and would have to compete with them. Who
took every place would keep the whole machine from the network, not only himself. So a mount that was made for the system has a
place at each step:

- **with netd**: of its 8 connections other peers than the system may have 7. It goes on accepting while the last is free, and
  lets a program go that finds only that one;
- **in the kernel's queue** of connections that a service has not accepted yet: 16 for everybody, and one more that only the
  opening of such a mount takes. It is served in its turn, behind those who were there first;
- **in the registry's credits**: sessions together have 192 of 256 (SRV-SESSION-REGISTRY-DESIGN).

A mount that a user made has no such place: he can only keep himself out.

## 8. How it is shown

- Model: `specs/srv_again.tla`: at most one opening; nobody is handed a dead session; nobody waits for no one; nobody is
  refused without a reason that arose while it waited; one time limit is sat through once; every path that is not stopped comes to
  an end. Nine mutants.
- Kernel tests: `srv_again.*`.
- On a running system: netd is killed and a fetch fails; warden starts netd again; the next fetch in the same process works.
  Killed within its back-off, and until its budget is spent: the message, and no loop. With a user's ten openings of
  `/srv/net` ahead of the first path (`net-again`), and before joey has made the mount (`net-again-boot`).
