---
id: sub-kernel-devsrv
type: sub
title: "devsrv — the /srv service registry, Dev, and accept/peer syscalls"
parent: moc-kernel-srv
code: [kernel/devsrv.c, kernel/include/thylacine/devsrv.h, kernel/test/test_devsrv.c, tools/test-srv-registry-abi.py, tools/test-srv-registry-factory.py, kernel/test/test_devsrv_conn.c, tools/test-service-admission.py, tools/host-tests/service-admission.c]
audit: hard
guarded-by: [inv-i1]
validated-by: [spec-corvus, gate-smp]
locks: [lock-srv-registry-lock, lock-srv-posting]
hazards: []
abis: []
design: ["docs/STALK-DESIGN.md", "docs/CORVUS-DESIGN.md"]
created: 2026-07-31
updated: 2026-12-31
---
## D7 implementation (October 1)

Login now creates and MREPL-mounts a mortal private registry before AUTH.
`SYS_SRV_REGISTRY_NEW` (134) requires the explicit one-hop factory role
(public spawn bit 10, internal Proc bit 29), a boot O_PATH root, and a
validated immutable manifest of at most 16 forty-byte routes. It returns
an owned root descriptor; it does not mount on behalf of userspace.
The source reference is private, with no boot fallback in the namespace.

Eleven resident names are routed; local posts cannot shadow them, even while
a resident is offline. Opens resolve current trusted boot postings, preserve
D8, recheck posting generation on enqueue, and charge the requesting view's
domain. Capability-posted boot names cannot satisfy a resident route.
Route qids occupy the high half; local monotonically allocated qids the low.

Each poster owns a deduplicated list of covering registry references.
`Proc.srv_post_lock` serializes reserve/handle-install/commit with the death
latch; the handle's number is reserved before it, since a table that grows
allocates. Death marks posting closed, detaches the list, then drains matching
posts and drops references outside that lock; `proc_free` covers rollback.
The registry lock never surrounds allocation or teardown. Handle, poll,
namespace and service-leaf references retain their earlier lifetime rules.
See [[sub-kernel-srvconn]] for the ratified 96/192/256 credit admission
(default1/bulk4) and retained-domain lifetime. Private names, resident routes
and the 16-entry accept backlog are unchanged. Behind the 16 is one place more
(`SRV_BACKLOG_ROOM`), which only `devsrv_open_again` takes, for a mount made for
the system (`SrvConnectAdmission.last_place`): every process waits for that one,
and connections of programs that are not accepted yet do not keep it out. Test:
`srv_again.a_full_queue_keeps_a_place`.

The older capacity diagnosis below is historical. The implementation and its
multi-session dependencies are under final verification in
`work/oct1-srv-sessions/`; no Main landing or sanitizer/SMP result is implied.

## Ratified D7 completion

[[dec-2026-10-01-session-registries]] approves the private registry factory,
fixed resident routes, posting-membership lifecycle and charged resource domains.
See `docs/SRV-SESSION-REGISTRY-DESIGN.md`; this is a contract, not an activation
claim. [[seam-srv-registry-lifecycle]] remains open until runtime verification.

## October 1 capacity recheck

`SRV_MAX_SERVICES` was 16 then, and is 24 since 2026-12-26 (Constants, below).
Trusted-service tombstones retain names and slots; the restricted recycling of
capability-posted tombstones does not reclaim boot/home services. The September
15/16 one-user observation remains historical, not a fresh occupancy measurement.
Since 2026-12-25 neither the registry's drain nor a poster's exit holds a stack array
scaled by the capacity: both end one service at a time.
The open repair must address headroom and stale-handle lifetime together, with
three-user/service-post coverage; increasing the constant alone is insufficient.
See `docs/ASTRA-2026-09-24-STATUS.md` for the reconciled operator queue.


## Listener lifetime prerequisite (October 1)

`devsrv.registry_lifecycle` now removes all namespace/create references while
keeping a listener, retains a handle snapshot and registers a poll waiter,
closes the original handle, then sweeps the hook before the final put. The
registry is destroyed exactly at that final put. `devsrv.post_rollback` also
checks that a full handle table leaks no provisional ref on a mortal registry.
The default 1830-test boot passes; three deliberate source mutants fail at the
intended assertions. All 50 default/UBSan SMP boots pass with zero failures
or timing exceptions. Four relevant existing model mutants still produce
their expected counterexamples. Single-agent self-review only. Evidence:
`work/oct1-srv-lifetime/`. This does not close the capacity/session-policy seam.

## Nonblocking endpoints

`CNONBLOCK` selects `srvconn_io_nonblock` on raw client/server transport
endpoints. A read or write makes bounded progress under the channel lock or
returns EAGAIN; it never waits for a peer or a blocking reader/writer role.
Kernel-attached clients retain their existing raw-I/O refusal. See
[[sub-kernel-srvconn]] and [[abi-native-nonblock]].

## Purpose

`/srv` is the kernel surface by which a userspace server publishes
itself for per-connection client access — Plan 9's `#s`. A server POSTS
a name with `SYS_WALK_CREATE` on a `/srv` directory; a client CONNECTS
with `SYS_OPEN("/srv/<name>")`; the poster ACCEPTS each kernel-minted
connection and reads its kernel-stamped peer identity with
`SYS_SRV_PEER`. The name-only syscalls (`SYS_POST_SERVICE` 26,
`SYS_SRV_CONNECT` 30, `SYS_POST_SERVICE_BYTE` 43) were RETIRED at
stalk-3c — numbers reserved, no reuse, no compat shim; the namespace IS
the API.

`devsrv` is deliberately a distinct Dev from dev9p: a Spoor walked out
of `/srv` carries `dc='s'`, making the listener a non-transferable
KObj_Srv and the conn endpoints non-dup-able — which is what keeps the
kernel-stamped peer identity behind a connection unforgeable. The
transport those connections ride is [[sub-kernel-srvconn]]; this dossier
owns the registry, the state machine, the Dev, and the syscall layer.

## Contract

**Connect admission (U, 2026-09-23).** `devsrv_open_connect` now carries the
FIRST authority check on the connect path. A **byte-mode** service posted under
the TCB mark (`SrvService.cap_posted == false`) is connectable only by a Proc
holding **`CAP_TCB_DIAL`**; refusal is `T_E_ACCES`. Two exemptions and one
exclusion: a service posted under `CAP_POST_SERVICE` (a user's own scoped post --
`haul --post`) is unaffected; a Proc may always dial a service **it posted
itself** (`proc_stripes` == `poster_stripes`); and 9P-mode services are never
gated at all.

The line is byte-vs-9P because a byte connect hands the client the **raw
transport** -- thereafter the kernel is a pipe and cannot bound what the client
asks the server for -- whereas a 9P connect has the kernel perform the Tversion
and Tattach itself, with every later message passing through its own 9P client.
Peer identity is stamped in *both* modes and readable through `SYS_SRV_PEER`; the
asymmetry is not whether identity exists but whether the kernel can bound the
**request**.

This **replaces** the claim that stood here and in this surface's audit-trigger
row -- that per-territory `/srv` visibility (I-1) is the isolation boundary.
It was not: an ordinary user could `mount /srv/stratum-fs`, the SYSTEM store,
and list the system root (confirmed on device), because login never built
[[sub-kernel-stalk]]'s D7 per-session registry and the session inherits boot's
immortal one. Visibility still bounds which services a Proc can NAME; the gate
bounds which TCB byte services it may REACH. `devsrv` remains system-owned
0555/0444 and NOT `perm_enforced` -- the gate is a **capability** check, never an
rwx one.

Identity could not be the axis. login spawns the per-user home proxy **as the
user** (deliberately -- so the coordinator attributes that user's home files to
them), and the user's own shell is the same principal. Only a capability
separates them ([[inv-i22]]). The bit is fork-grantable and flows
kproc -> joey -> login -> the proxy; the shell is spawned without it.


**Haul posting (2026-09-17).** `devsrv_post_listener` accepts either the
TCB role described below or elevation-only `CAP_POST_SERVICE` (bit 13).
Cap-only posters are bounded under `SrvRegistry.lock`: two LIVE/RESERVING
entries per propagating scope (unscoped clearance uses poster stripes), four
cap-owned slots per registry. Reservations count before handles are allocated.
Cap callers cannot claim a TCB name, including its tombstone. Cap tombstones
can be recycled under a different name once no accept call pins the slot, so repeated exited Haul processes do
not exhaust the registry. The permanent-name rule below now applies to TCB
entries only. A monotonically increasing, non-wrapping `generation` guards
openers: name and LIVE are rechecked while capturing identity, and generation
must still match at enqueue. A recycled slot can never splice an old opener
into a new poster's connection queue. Existing accepted connections retain
their own server identity and lifetime; they do not point back at the slot.


**create=post** — `devsrv_post_listener(p, root, name, len, mode, bulk, cape)`
(reached from `sys_walk_create_handler`'s devsrv branch; a dedicated
entry, not the `Dev.create` vtable slot, because a post yields a
KObj_Srv listener HANDLE, not a Spoor). Gated on the one-way
joey-stamped `PROC_FLAG_MAY_POST_SERVICE`; name 1..`SRV_NAME_MAX` of
printable non-`/` ASCII; the parent must be a devsrv root whose aux
re-validates as `SRV_REGISTRY_MAGIC`. `perm & DMSRVBYTE` (bit 25)
selects byte-mode; `perm & DMSRVBULK` (bit 24, CF-3 B) selects the
128 KiB ring class; `perm & DMSRVCAPE` (bit 23) marks the service with the
identity cape (IDENTITY-DESIGN 3.2: every attach over its connections owns
every file as the attacher). The perm word's rules live in the tested
predicate `sys_srv_post_perm_ok` (only DMSRV* bits; CAPE only beside BYTE),
and `devsrv_post_listener` refuses a caped 9P-mode post itself too (−1):
the cape's no-escalation argument rests on the attacher holding the raw
transport, which a 9P-mode opener never does. `perm & DMSRVREMOTE` (bit 22,
LR-1, HAUL-DESIGN 4.8) marks the service remote in EITHER mode: every attach
over its connections declares its session remote, which `/proc/<pid>/ns`
shows and nothing else reads. `SrvService.remote` is set in
`srv_reserve_in` on all three arms (a fresh slot, a tombstone rebind, the
recycle of a dead tombstone) and is part of the service IDENTITY on a
rebind, like the mode, the ring class and the cape: a rebind that changes it
answers −1, because a conn minted before the rebind must read the
declaration its poster made. `devsrv_open_connect` captures it atomically
with LIVE, beside the mode and the cape, and marks the minted conn with
`srvconn_set_remote` ([[sub-kernel-srvconn]]). Returns the listener hidx (obj = the registry entry;
`RIGHT_READ|WRITE`; `handle_dup` refuses it) or −1.

**open=connect** — `devsrv_open_connect(p, c, omode)` (the `Dev.open`
slot resolves `p` from the current Thread). `c` is a `/srv/<name>`
service-ref Spoor; the return is the connection ENDPOINT as a KOBJ_SPOOR
Spoor: a **dev9p root** for a 9P-mode service (the two-step
`srvconn_attach_dev9p_root` Tversion+Tattach — the 9P-unification shared
with `SYS_ATTACH_9P_SRV`) or a **CSRVCLIENT byte-conn Spoor** for a
byte-mode one. A failed 9P-mode attach tears the conn down, so the poster's
accept sees a dead conn -- except a refused take (`err` 0, vote M68), whose
conn carries another mount; unreachable for the conn the open just minted,
which it takes first, but the helper's contract binds the caller
([[sub-kernel-ninep-attach]]). Opening the registry ROOT is a plain directory open
(#957 — `cd /srv` / `ls /srv` work; `devsrv_stat_native` reports QTDIR
0555 SYSTEM / a service leaf as QTFILE 0444; devsrv is NOT
`perm_enforced` — per-territory mount visibility, not rwx, is the
boundary).

**`SYS_SRV_ACCEPT`** (`sys_srv_accept_for_proc`) — the poster's blocking
accept. Gates: a KObj_Srv handle with `RIGHT_READ` whose obj magic is
`SRV_SERVICE_MAGIC` (a #844 by-value handle snapshot, held until the wait is
over: it pins the registry the entry lies in, as the poster's membership does),
PLUS the stripes match `svc->poster_stripes == proc_stripes(p)`
(rejects a stale handle into a tombstoned-and-rebound service). Blocks
in `srv_accept_interruptible`, which a caught note ends with nothing taken (item 11c;
`srv_accept_blocking` is the same wait with no such end); wraps the dequeued SrvConn in a pre-opened
server-endpoint conn Spoor (`devsrv_make_conn_spoor`) installed as a
KOBJ_SPOOR handle; on any endpoint-build failure the connection is torn
down so the client wakes with EOF rather than waiting on a server it
will never reach.

**The listener as an open file (vote 222).** `SYS_FSTAT` on a listener answers
`S_IFSOCK | 0666` (`srv_listener_stat`): the registry's listeners have a device
number of their own (`reg->devno`), and the path is the post's `qid_path`, so it is
neither the file `/srv/<name>` nor another listener. `SYS_SET_NONBLOCK` sets
`svc->nowait` under the registry lock, `F_GETFL`'s native half reports it with
ORDWR, and `srv_accept_interruptible` then looks once in one hold of that lock and
answers `-T_E_AGAIN` when no client stands there. It takes no accept pin, so it answers
beside a thread that waits. All three compare the caller's stripes with the post's: a
handle whose post was tombstoned can name an entry that is another poster's by now, and
neither reads nor writes that one's flag; it is a socket with path 0 that waits. Every
post starts with the flag off. Tests `devsrv.listener_is_a_socket`,
`devsrv.listener_nowait`, `devsrv.accept_lifetime`.

**`SYS_SRV_PEER_CHILD`** (`sys_srv_peer_child_for_proc`; the caller holds `CAP_GRANT_CLEARANCE`) — the same record for a living direct child of the
peer, named by its pid; behind the same gate. corvus makes a grant out to the stripes in it, for a process that
was born without a root and cannot ask (CORVUS-DESIGN.md 5.7). Whoever is not the peer's own living child is
ESRCH, one answer; a caller without the capability is EACCES. The store of either call's record
(`srv_peer_info_store`) leaves nothing of one that a fault cut. Tests: `devsrv.srv_peer_child`,
`devsrv.srv_peer_child_gate`, `devsrv.srv_peer_record_whole`.

**`SYS_SRV_PEER`** (`sys_srv_peer_for_proc`) — the kernel's unforgeable
"who is on the other end". Resolves the conn Spoor (RIGHT_READ), rejects
a CSRVCLIENT endpoint (SO_PEERCRED is a SERVER-side query; a client-side
read would report the caller's own identity, and in a same-Proc
client+server the poster gate could not tell them apart — pouch
`getsockopt(SO_PEERCRED)` on the client fd is ENOTSOCK), **captures
every cn-derived value while the Spoor borrow still pins the SrvConn,
then clunks** (the #844-F2 hoist — reading `sp->aux` after the clunk is
a UAF window against a sibling close), then applies the poster gate
(`server_stripes == caller`). The result is the 40-byte append-only
`struct srv_peer_info`: immutable `stripes`/`console` off the SrvConn;
`caps`/`principal_id`/`primary_gid`/`flags`/`pid` resolved FRESH in one
alive-gated `g_proc_table_lock` walk (`proc_peer_snapshot_by_stripes`) —
a dead/reaped peer fail-closes them all to 0/NONE, never a stale
snapshot or a pid a reused table entry now owns. `flags` bit 0 is
`SRV_PEER_FLAG_CONSOLE_RENDERER` (cfg-3 — the tapestryd apply-authority
gate's live single-holder role stamp); `pid` @36 is the V-4a-0b
append-in-place. A dead peer is NOT an error (returns 0 with
`alive == 0`). The handler validates the user VA before the per-byte
store and scrubs on a partial-write fault (no torn identity readable).

**Registry API** — `srv_registry_create` (ref 1; stamps each entry's
permanent magic + `reg` back-pointer + poll list) ·
`srv_registry_ref`/`_unref` (last unref drains every pending connection
then frees; magic cleared first) · `devsrv_attach_registry` (mints a
root Spoor whose aux is the registry, +1 ref) · `srv_boot_registry` (the
one immortal boot registry; kproc's `/srv` mount holds it forever) ·
`srv_lookup_in`/`srv_commit`/`srv_abort`/`srv_proc_exit_notify` ·
counters. `srv_registry_reset` is test-only (undeclared in the header).

**No file mapping** (2026-11-13, audit round 30 F1). devsrv leaves
`may_back_mapping` unset (file mapping is opt-in, vote 113), so both mapping
cores answer `ENODEV`. A file mapping is kept
in the Image cache with a Spoor reference, past the mapper and past every
close, so a mapped endpoint would hold its connection open: the service would
keep a client that never leaves. An endpoint has no bytes at an offset to map.
`devsrv.registered` asserts the flag is unset.

## Mechanism

**The registry**: a heap `SrvRegistry` — magic @0, atomic ref, one
irqsave lock, `entries[SRV_MAX_SERVICES]`. Entry magics + `reg`
back-pointers are PERMANENT type tags stamped once at create, never
cleared (a KObj_Srv listener handle outlives its entry's LIVE state and
`handle_release_obj` must still discriminate it); `state` alone tracks
liveness. `srv_clear_locked` wipes a slot back to FREE but leaves magic,
`reg`, and the accept Rendez untouched (clobbering a Rendez would strand
a sleeper).

**Two-phase post**: `srv_reserve_in` (claim slot/name → RESERVING;
capture poster stripes/pid, mode, ring class) → the KObj_Srv installed in
the number reserved before the first phase → `srv_commit` (RESERVING→LIVE) or `srv_abort` (→ prior; a FREE-prior
abort wipes, a TOMBSTONED-prior abort restores the tombstone with the
dead-poster identity cleared). A RESERVING entry is never connectable;
the window is bounded by one syscall. The number's own refusal (EMFILE at the
poster's limit, ENOMEM where the table cannot grow) is answered after the
ones that say this post may not be made. **Rebind identity**: a TOMBSTONED
name is re-postable only through the same MAY_POST_SERVICE gate, and
`mode`, `ring_msize` AND `cape` are part of the service identity — a
rebind that flips any of them is refused (a client mid-connect captured
all three atomically with LIVE; a flip would land a wrong-mode,
wrong-geometry or wrongly-caped connection in the new poster's backlog --
a client must be caped exactly when the poster it lands with posted the
service caped). A LIVE or RESERVING name is never displaced.

**Tombstoning**: the poster's last live thread out (`proc_exit_last_out`, on
either exit path, before the handle close; [[sub-kernel-death]]) →
`srv_proc_exit_notify` → every LIVE entry
whose `poster_stripes` matches flips to TOMBSTONED (identity cleared),
its accept backlog is drained — each pending SrvConn collected under the
lock, then torn down + unref'd OUTSIDE it so the blocked client wakes
with EOF — and the accept rendez + listener poll list are woken (a
tombstone is the listener's POLLHUP edge). The name stays reserved
forever: the marker is the rebind authority (a malicious Proc cannot
race corvus's restart to claim `/srv/corvus`), and the entry pinning is
the stale-handle defense — with the accumulation cost
[[seam-srv-registry-lifecycle]] carries.

**The walk** (`devsrv_walk`): only a root walks, one component deep.
The aux-normalize discipline: `nc` arrives as a shallow clone carrying
an UNOWNED `aux = reg`, so the walk normalizes `nc->aux = NULL` on entry
and commits aux + takes the matching registry ref only on success —
every failure leaves `nc->aux == NULL` and `devsrv_close(nc)` a clean
no-op (no phantom unref). `nname == 0` (the mount-cross clone) mints a
fresh root instance over the SAME registry (+1 ref); `nname == 1` of a
LIVE service yields a QTFILE service Spoor whose aux is a kmalloc'd
`devsrv_svc_ref` — the name BY VALUE plus one registry ref (never a raw
`SrvService *`: a tombstone-rebind reuses the slot, so the connect
resolves the name fresh). Roots carry a per-instance `devno`
(stalk-3a F1 — [[fnd-stalk3a-r1-f1]]) so two registry roots have
distinct mount-key identity. A service node's `qid.path` is its post's own:
`srv_reserve_in` stamps each reservation with the next value of a
per-registry counter, never 0 (the root's), and the walk reads it in the same
lock hold as the name and the LIVE check, since a tombstoned slot can be
recycled under another name. Until B-1d-v every node carried the root's 0,
and a service node shares the root's `dc` and `devno`, so a mount at
`/srv/<name>` was keyed at the registry root and at every other service
(B-1d-v audit round 2, F1). A new post of a name gets a new path, so a mount at
the old post does not carry over, as with Plan 9's `srvcreate`. That also
strands such a mount: a file a Proc mounts at `/srv/<name>` is keyed on that
post's node, and after a re-post the name walks to the new node, so the old
entry is unreachable and cannot be unmounted by name -- it holds its slot and
its source ref until the namespace ends (B-1d-v audit round 3, F3; the general
fix is a generation in the mount key, tracked in OPEN-BUGS).

**A confined process starts no session here (vote 247, 2026-12-31).** An open of a 9P-mode service makes one, as `SYS_ATTACH_9P`
does, and that call is refused to a confined Proc ([[sub-kernel-proc]]; `docs/BROWSER-IPC-DESIGN.md` 10.2, rule 4). Until a
confined child could have a root there was no `/srv` for it to name. `srv_connect_prepare` asks it of the caller's identity
(`ProcServiceIdentity.confined`, sampled with the rest) before a connection is made: `EACCES`, nothing is allocated, and the poster
never hears of it. Both roads to a server go through there, the open of a name and a private ring's connect
([[sub-kernel-loom]]). `devsrv_open_again` gives the mounter's identity, which is not confined: a mount goes on with its server for
whoever walks into it. A byte-mode service stays open to a confined Proc: what it gets there is
a pipe, and no session can be made of it. Witness: `spawn_root.no_session_by_name`, beside a plain child that comes to the same
server; it counts the connections made, and opens a service of bytes from both.

**open=connect** (`devsrv_open_connect`): resolve the service and capture
`poster_stripes` + `poster_principal` + `mode` + `ring_msize` + `cape` under
the registry lock ATOMICALLY with the LIVE check → enforce connect authority →
`srvconn_create_in` (atomically reserve global capacity before allocation;
identity by value, the connector's principal and the poster's among it -- the
conn's two ends in `/ctl/9p-sessions`, [[dec-2026-10-06-9p-sessions-ends]];
create ref 1) → byte-mode flag and cape mark if selected
(`srvconn_set_byte_mode` / `srvconn_set_cape`, both before publication)
→ +1 ref
for the backlog slot → `srv_backlog_push_locked` (re-checks LIVE
atomically with the enqueue — the tombstone-between-check-and-push
window is closed here, the pre-check being only an optimization; a 9P-mode
connection only once its session is paid for, `srv_publish_paid`) → wake
the accept rendez + listener pollers after release. Then the endpoint
split: byte-mode wraps the create ref into a CSRVCLIENT conn Spoor;
9P-mode drives the blocking attach handshake LOCK-FREE (the poster,
woken, accepts + answers concurrently), and on success the create ref
drops — the dev9p root owns the session, the poster the backlog ref. On
ANY failure past the push, the conn is torn down first so the poster's
accept sees a dead conn, never a half-connected client.

**Conn-Spoor I/O** (`devsrv_read`/`devsrv_write`): dispatch by the
CSRVCLIENT direction flag. CLIENT endpoint: kernel-attached → −1 (the
stalk-3b F1 guard — [[fnd-stalk3b-r1-f1]]: after `SYS_ATTACH_9P_SRV`
wraps the rings, a userspace read would drain Rread bytes meant for the
kernel client); else blocking client recv / blocking client send. The
client arms call the EL0 names (`srvconn_client_recv_user`,
`srvconn_io_nonblock_user`, `srvconn_client_send_blocking`), which re-read the
flag under the ring lock: an op already past the entry check when
`SYS_ATTACH_9P_SRV` takes the conn ends there -- a parked write with the
bytes it wrote, a parked read with -1, unread ([[sub-kernel-srvconn]] **The
take**, vote M67, 2026-12-07).
SERVER endpoint: byte-mode (acquire-load paired with the mint-time
release) → blocking server recv; 9P-mode → NON-blocking recv (the
corvus poll-then-read shape); writes → the blocking server send
unconditionally. `off` ignored (streams).

**Close** (`devsrv_close`) — the first-u64 discriminator over the aux:
a ROOT drops its registry ref (the last drop drains + frees — the boot
registry never gets there); a SVC-REF frees the struct + drops its ref;
a CONNECTION is a connection close — teardown + unref — with teardown
SKIPPED only for the kernel-attached CLIENT endpoint
(`CSRVCLIENT && kernel_attached`: the rings are load-bearing for the
kernel client; teardown migrates to the transport adapter's close). The
SERVER endpoint always tears down even when kernel_attached — the
server closing means the 9P server is GONE and the no-timeout kernel
client observes death ONLY via EOF; honoring the flag there suppressed
the EOF and hung joey's Tclunk forever (the #841 boot-hang root cause;
regression `devsrv.kernel_attached_server_close_eofs`). Unknown magic
extincts.

**Poll**: the listener (a KObj_Srv, not a Spoor) routes via poll.c's
kind dispatch → `srv_handle_poll` → `svc_listener_poll` (POLLIN ↔
backlog non-empty; POLLHUP ↔ not LIVE; sample+register atomic under the
registry lock; producers wake after release). A SrvConn-flavored
KObj_Srv handle is POLLNVAL fail-closed — a guard on a path nothing has
held since stalk-3b (see [[sub-kernel-srvconn]] Caveats). The Dev `.poll`
slot (`devsrv_poll`) is where a connection is actually polled, and it
dispatches **by endpoint**: `srvconn_poll(cn, client, ...)` with
`client = (c->flag & CSRVCLIENT)`. Until 2026-09-21 it ignored the flag,
though `devsrv_read` and `devsrv_write` both branch on it — a client was
sampled as a server. A `CSRVCLIENT` Spoor on a **kernel-attached** conn
answers `POLLNVAL` without registering anything: the rings belong to the
kernel 9P client, the same reason read/write refuse it (the stalk-3b-E F1
guard's third site). A poller listed before the attach is woken by the take
and finds `POLLNVAL` on its next sample; one whose registration the take
overtook gets `POLLNVAL` from the same call, which re-reads the flag after the
sample and unregisters its hook (register, then observe; KERNEL_TESTS hook
`g_devsrv_poll_test_hook`, released by the test runner). Roots and svc-refs report no events.

**A mount opens its name again (vote 226, `docs/NET-SUPERVISION-DESIGN.md` 4 and 5).** A
successful 9P-mode open leaves a `struct SrvAgain` with the session it made
(`p9_attached_remember`, [[sub-kernel-ninep-attach]]): the registry, referenced, the name, for
whom the session was made (principal, gid, pid, stripes), who paid for it (`payer`, the opener's
memory account, referenced; NULL for the system's mount), and who served it (the poster's
principal and whether the post was a user's, `cap_posted`, which the admission now carries).
Without the memory for it the mount is an ordinary one, which ends with its server.
`devsrv_open_again(of, walker, &why)` opens that name for a mount whose server is gone:

- The post must be 9P-mode, by the same principal, and trusted if the first one was, else
  `T_E_ACCES`. A trusted name cannot be taken by a user's post (`srv_reserve_in`); a user's
  own name can be taken by another user, and a mount does not follow it there (I-23).
- The poster itself on a path through its own mount is refused with `T_E_IO` before anything
  is made: it would wait for its own answer. `walker` is used for this alone. Those who only wait
  for an opener are asked the same by `devsrv_again_is_mine`, without opening anything.
- The connection carries the FIRST opener's identity by value, never the walker's (I-22), and
  `console_attached = false`: that is something a Proc has now. The first opener may be dead;
  its pid is a number in `/ctl/9p-sessions`, not a claim that it lives.
- **The maker's account pays** for the new session, not the walker's (`SrvAgain.payer`, which the
  record keeps alive when the maker is gone): whoever's path happens to be the first would else pay
  for a session that all who share the mount use, or be told `T_E_NOMEM` for it. Nobody pays for
  the system's mount, and only its session keeps the fast tables, first and later
  (`srv_again.the_first_opener_pays`).
- From there it is the ordinary connect: `srv_connect_prepare` on the captured generation (a
  post that changed in between is refused), `srv_publish_paid`, and the handshake with no lock held
  in `srv_session_of`, both of which `devsrv_open_connect` runs too.
- `srv_publish_paid` asks for the session's price before the connection stands in the backlog. A
  payer without room is told `T_E_NOMEM` and the server hears nothing, however often it asks;
  before 2026-12-26 each try left a dead connection in the queue (audit round 9, F5). The dead
  session is the mount's until the new one is there, so the payer needs room for both.
  `srv_again.no_room_is_no_connection`.

It neither waits for a post nor tries twice: no service is `T_E_NOENT` at once.

**One service at a time.** `srv_registry_drain`, at the last reference, and
`srv_proc_exit_notify_in`, at a poster's death, take one entry after the other: change its state
and take its backlog under the lock (`srv_backlog_take_locked`), then end the connections and
wake its accepter and its pollers with no lock held (`srv_entry_end`). Nobody can post between two
entries: the registry has no reference left, or the Proc's posting is closed. So what lies on the
kernel stack is one backlog, whatever `SRV_MAX_SERVICES` is. It matters because the end of a 9P
session deep inside a path's resolution can be the registry's last reference
(`devsrv_again_clear`).

## Data structures

`struct SrvRegistry` — magic @0 (`SRV_REGISTRY_MAGIC`), atomic ref,
irqsave lock, 24 entries. `struct SrvService` — magic @0
(`SRV_SERVICE_MAGIC`, permanent), state, name (not NUL-terminated;
`name_len` authoritative), poster stripes/pid/principal by value (the
principal taken at the post, cleared with the rest at a tombstone), `mode`
(9P/byte) + `ring_msize` (the CF-3 B class) + `cape` (the identity cape;
all three rebind-identity, reset by `srv_clear_locked`), the
bounded accept FIFO (`backlog[16]` + head/tail/count), `accept_rendez`
(single-waiter), listener `poll_list`, the permanent `reg`
back-pointer. `struct devsrv_svc_ref` — magic @0 (`DEVSRV_SVC_MAGIC`),
name by value, `reg` (+1 ref). `struct srv_peer_info` — the 40-byte
append-only syscall ABI (stripes@0, caps@8, console@16, alive@20,
principal_id@24, primary_gid@28, flags@32, pid@36; size + every offset
`_Static_assert`-pinned; consumers scan flags by bit, unknown-clear =
absent — its `abi-` note lands with the ABI registry pass). All three
magic-at-offset-0 pins are `_Static_assert`s ([[fnd-p5srv-r1-f2]]); the
four magics (`SRVSVC`/`SRVCONN`/`SRVNODE`/`SRVREGI`) are pairwise
distinct — the whole aux/obj discrimination scheme rests on the first
u64.

Constants: `SRV_NAME_MAX` 32 · `SRV_MAX_SERVICES` 24 (raised 8→16 at
#30 when permanent tombstones filled the registry at the login prompt, and
16→24 when a start of the test image came to 17 trusted names; the ledger of
names is the header's comment, and 24 is what fits into the two pages that a
registry takes anyway, which an assert holds. A trusted post that finds no
place has a line in the log, `devsrv: no place for the service NAME`, which
tools/test.sh and every scenario take for a failure) · `SRV_ACCEPT_BACKLOG` 16 (a connect past a full backlog fails
fast; `SRV_BACKLOG_ROOM` is one more, for the system's mounts) · `SRV_MAX_CONNS` 64 (the allocator's atomic reservation bound limiting
ring memory at ≈32 MiB all-bulk).

## Concurrency

**Accept identity pin (2026-09-17).** `srv_accept_blocking(svc, stripes)`
validates LIVE state and caller ownership, then acquires `accept_active` under
the registry lock. A second concurrent accept fails instead of entering the
single-waiter Rendez. Rebind and recycling both refuse an active pin. The
tombstone comes only from the poster's last live thread out, after every
accepter (a thread of the poster) has unwound (thread-model C5); the pin keeps
that true without relying on the order.
Every wake/EOF/interruption path releases the pin before returning; slot reuse
cannot hide a tombstone from an old blocked accepter. The kernel regression
runs a real blocked accept, checks concurrent refusal, wakes it through
exit-notify, and verifies that a stale listener cannot accept after rebind.


[[lock-srv-registry-lock]] serializes every entry + backlog mutation;
heavy work (SrvConn teardown/unref, all wakes) runs outside it; the
accept cond reads locklessly under the rendez-lock happens-before. The
accept rendez is single-waiter — at most one thread accepts per service
(the poster is its service's single accepter; corvus/stratumd/netd are
single-threaded on the accept path — a documented precondition, not a
guard). Registry-ref discipline: every devsrv Spoor INSTANCE carrying
`aux = reg` holds exactly one ref (the mounted root, each cross-clone,
each svc-ref), dropped at `devsrv_close`; `spoor_ref` on the same
instance adds none. Every listener table slot and every `handle_get`
snapshot now holds an additional covering registry ref. Poll keeps its
snapshot until after unregistering its waiter. This discharges the raw-listener
allocation-lifetime obligation ([[fnd-stalk3a-r1-f2]]); per-registry poster
termination and session activation remain separate, unfinished work.

## Invariants enforced

![[inv-i1#Statement]]

On this surface: the registry is reached ONLY through the mounted root's
aux (both post and connect re-validate `SRV_REGISTRY_MAGIC`; stalk-3c
removed the last EL0-reachable global-registry binding — prosecuted and
HELD at [[fnd-stalk3c-r1-f3]]); KObj_Srv non-transferability + the
`dc='s'` dup guard pin the peer identity to the opening Proc
(`specs/handles.tla` SrvHandlesAtOrigin); the kernel-truth peer read is
[[spec-corvus]]'s `ConnOpIdentityIsKernelTruth`/`ConnOpPeerWasLive`,
enforced by the by-value capture + the alive-gated fresh walk.

## Error paths

Everything returns −1/NULL fail-closed with full unwind: post (unmarked
Proc, bad name byte/length, non-root parent, LIVE/RESERVING name
collision, mode/class/cape rebind flip, a caped 9P-mode post, registry full, handle-table full →
`srv_abort` rollback — no stale entry survives any failure); connect
(REFUSED by the connect gate -- recorded as `T_E_ACCES` on the service-ref
for `spoor_open_errno`, and refused BEFORE the SrvConn is minted so nothing
reaches the poster's backlog; dead/missing service, raced tombstone at the push, global cap, backlog
full [double-unref: backlog + create refs], OOM, handshake failure
[teardown-then-unref so the poster sees a dead conn], a 9P-mode session the
opener has no memory for [the same; `T_E_NOMEM` on the service-ref, like a
cancelled handshake's `T_E_INTR`; `devsrv.open_says_no_memory`]); accept (wrong
kind/rights/magic, stripes mismatch, service died while blocked,
endpoint-build failure [teardown so the client EOFs]); peer (bad handle,
non-conn Spoor, CSRVCLIENT, poster mismatch, bad user VA, store fault
[scrubbed]). A dead peer is success-with-zeros, not an error.

## Performance

Cold-path throughout: posts and connects are boot/session-rate events;
lookups scan ≤16 entries under a spinlock. The accept path adds one
rendez sleep per idle wait. The costs that matter are the memory bounds
(the constants above).

## Prosecution

What an auditor attacks here:

- **Who may take a dead server's place**: the same principal, the same kind of post and a 9P
  service, never the walker itself. The mode check stands alone for a user's byte post, which
  the connect gate lets anybody open (`srv_again.another_kind_of_post_is_refused`,
  `srv_again.only_the_same_server_takes_the_place`).
- **The connect gate (U)**: it is DEFAULT-DENY -- only the last line of
  `devsrv_srv_connect_authorized` consults a capability, so a byte-mode TCB
  service nobody considered is refused rather than admitted. `cap_posted` is
  captured INSIDE the registry-lock block that checks LIVE, beside mode and
  cape, because a tombstone-then-rebind could otherwise name a different
  service's posting authority than the one connected to. `p->caps` is read with
  an ACQUIRE load (`proc_become_legate_locked` is a cross-thread writer). The self-post
  exemption keys on `stripes`, a FRESH PER-PROC tag, so it means exactly the
  same Proc -- prosecute any reading that would admit a child or a Proc group,
  and that `proc_stripes` fail-closing to 0 cannot match a LIVE service's
  non-zero `poster_stripes`. The refusal precedes the mint, so a denied connect
  leaves nothing on the accept backlog. The errno channel is CLEARED per
  attempt, or a refusal's `T_E_ACCES` would be reported as the cause of a
  LATER, unrelated failure. Identity is deliberately NOT an axis.
- **The post gate**: `MAY_POST_SERVICE` checked on the create=post path
  (an unmarked Proc must never post or rebind — corvus.tla
  ServicePosterEverMarked); the name hygiene (a name is a future path
  component — a `/` or control byte that survives becomes a resolver
  ambiguity).
- **Rebind identity**: mode + ring class + cape immutable across a
  tombstone rebind — a flip lands a wrong-geometry (or wrongly caped)
  conn in the new poster's backlog (the F2 discipline;
  `srv_client.byte_mode_mode_change_rebind_refused`,
  `srv_client.cape_post`).
- **Capture-atomic-with-LIVE**: the connect's
  stripes/mode/class/cape capture and the push's LIVE re-check both under
  the registry lock; a capture outside it races the tombstone.
- **The cape is byte-mode only, at both ends**: the post predicate and
  `devsrv_post_listener` refuse a caped 9P-mode service, and the attach
  helper honours a conn's mark only on a byte conn. A caped 9P-mode service
  would hand ownership of the server's files to openers who never hold its
  transport.
- **The ref dances**: open_connect's create/backlog/adapter refs across
  every failure branch (leak-free, no double-unref, teardown-before-
  abandon so no party strands); the walk's aux-normalize (a failed walk
  must leave `nc->aux == NULL` — the phantom-unref class); accept's
  endpoint-fail teardown.
- **The close discriminator**: the kernel-attached skip stays
  CLIENT-only (suppressing the server-side EOF re-opens the #841 boot
  hang; tearing down the client side EOFs a load-bearing mount — the 16c
  smoking gun); unknown magic stays an extinction.
- **The take's window**: the entry checks read `kernel_attached` outside the
  ring locks, so only the srvconn EL0 calls' re-check under the lock makes
  them hold for an op in flight. A devsrv client arm must call the EL0 names,
  never the kernel client's `srvconn_client_recv` or `srvconn_io_nonblock`;
  and `devsrv_poll` must answer from a re-read after its sample, not from the
  entry check alone.
- **The poster gates**: accept's stripes match (a stale handle into a
  rebound service must not accept the new poster's clients); peer's
  poster gate + the CSRVCLIENT reject + the #844 capture-before-clunk
  hoist (re-reading `sp->aux` after the clunk is the UAF).
- **The peer read's fail-closure**: every mutable field rides ONE
  alive-gated walk — a dead peer must never yield stale caps, a stale
  renderer grant, or a reused pid.
- **Mortal-registry lifetime**: listener slots and handle snapshots keep
  `entries[]` alive with covering registry refs. Poll must unregister before
  its final put; raw internal pointers need a covering root/registry ref
  ([[seam-srv-registry-lifecycle]]).
- **I-1**: no EL0-reachable path may bind a registry other than through
  a mounted root's aux.

## Seams

- [[seam-srv-registry-lifecycle]] — tombstone accumulation + the shared
  boot registry + the mortal-registry ordering + per-registry fairness.
- [[seam-srv-9p-connect-unit]] — the 9p-mode connect's missing unit
  harness (boot E2E is the regression).

## Caveats

- **As-built registry sharing (recorded design drift)**: the per-session
  registry the A-5b note intended was never built — every login session
  shares the ONE boot registry via mount inheritance, which is exactly
  why per-user tombstones accumulate (#30) and cross-session NAMES are
  visible. Isolation is downstream (single-session proxy, dataset scope,
  per-user DEK) until the seam closes.
- **Global-cap fairness** ([[fnd-stalk3b-r1-f3]], accepted): one
  multi-thread Proc can hold all 64 conn slots, starving other Procs'
  connects — memory stays bounded; fairness caps arrive with per-session
  registries.
- **The 9P-mode server read is non-POSIX by design**: 0 = empty-but-live
  (poll again), −1 = EOF — the inverse convention; byte-mode is POSIX
  (blocking, 0 = EOF). A generic reader on a 9P-mode endpoint would
  misread it.
- `handle_release_obj`'s KOBJ_SRV `SRV_CONN_MAGIC` arm is defensive dead
  code post-stalk-3c (the only KObj_Srv obj is a listener; conn
  endpoints are Spoors) — retained as a corruption canary
  ([[fnd-stalk3c-r1-f1]]).
- The listener handle's obj points INTO `entries[]`; closing it releases
  its covering registry ref, without unposting or freeing its trusted name.
  A failed handle allocation aborts the reservation, then drops the provisional
  ref. Namespace roots can disappear before listeners without freeing them.
- `srv_lookup_in` returns a pointer whose `state` may change after the
  call — every consumer re-validates under the lock (the push and the
  accept both do).

## Provenance

(generated from incoming `touched` edges — shaped by
[[chg-2026-05-19-srv-birth]] (registry + two-phase post + conn layer +
peer identity), [[chg-2026-06-02-stalk3a-registry]] (namespace-resident
refcounted registries), [[chg-2026-06-03-stalk3b-open-connect]]
(open=connect + the 9P-unification), [[chg-2026-06-03-stalk3c-retire]]
(the syscall retirement), [[chg-2026-06-24-348-s2c-blocking]] +
[[chg-2026-07-08-cf3b-bulk-ring]] (the blocking-write arms + ring
classes on the I/O dispatch), and (L) the Haul identity cape
(`SrvService.cape` + the connect capture). The A-1a identity fields, the cfg-3
renderer flag, and the V-4a-0b pid append on `srv_peer_info` are
recorded at their own arcs' sweeps.)

## Tests

Roster verified against `kernel/test/test.c` — 28 `devsrv.*`:
`srv_connect_gate_decides` (the U gate's pure decision: all sixteen input
combinations, plus a holds-every-OTHER-capability leg so a `caps != 0` gate
cannot pass) · `srv_connect_gate` (the same gate on the real connect path:
refusal + `T_E_ACCES` + an untouched backlog; the SAME Proc admitted once it
holds the bit; the poster self-dialling uncapped; a user-posted `haul --post`
service still admitting a capless dialer -- the admitted legs are the POSITIVE
CONTROLS against a gate that refused unconditionally) ·
`registered` · `post_gate` · `post_basic` · `tombstone` ·
`registry_full` · `registry_full_tombstone_rebinds` (#30's at-capacity
asymmetry) · `post_rollback` · `post_listener` · `walk_service` ·
`service_keys_distinct` (B-1d-v r2 F1: an MREPL over `/srv/a` shows at `a`
alone, a union at the registry root leaves `/srv/b` its service node) ·
`registry_lifecycle` · `svc_ref_holds_registry` · `open_connect_byte` ·
`open_root_dir` (#957) · `stat_native_root` · `accept_immediate` ·
`accept_blocks_then_wakes` · `conn_io` · `conn_release` ·
`poster_exit_drains_backlog` · `kernel_attached_io_refused` (stalk-3b
F1) · `kernel_attached_server_close_eofs` (#841) ·
`kernel_attach_ends_a_parked_write` · `kernel_attach_ends_a_parked_read` ·
`kernel_attach_refuses_ops_past_the_entry_check` ·
`kernel_attach_never_queues_el0_behind_the_kernel_reader` ·
`kernel_attach_wakes_the_client_pollers` · `kernel_attach_ends_el0_role_waits` ·
`kernel_attach_answers_a_poll_registering_after_it` (the take, 2026-12-07; each records
what it saw, tears the conn down and joins its threads before it asserts) ·
`srv_peer_identity` ·
`srv_peer_dead_peer` · `srv_peer_gate` · `srv_peer_bad_args` ·
`srv_peer_renderer_flag` (cfg-3). Plus 5 `srv_client.*` driving the
production create=post/open=connect cores end-to-end
(`byte_mode_conn_dispatch` · `byte_mode_propagates_to_conn` ·
`byte_mode_mode_change_rebind_refused` ·
`byte_mode_server_recv_blocking_eof` · `no_per_proc_cap`), and 3 for the
cape: `srv_client.cape_post` (a caped 9P-mode post refused; the service
and its conns carry the mark, an uncaped control does not; the rebind
identity both ways), `srv_client.cape_admission` (the syscall predicates,
`sys_srv_post_perm_ok` and `sys_attach_9p_flags_ok`, bit by bit), and
`srv_client.cape_post_syscall` (a post through SYS_WALK_CREATE's own
inner on a /srv root fd: the cape bit marks the service, a caped 9P-mode
post answers -EINVAL and registers nothing), and 4 for the remote
declaration: `srv_client.remote_admission` (both values pinned, both
predicates bit by bit: either mode, REMOTE does not lift the cape's byte
rule, REMOTE is refused on the /srv attach and cannot carry LOOSE into the
pipe attach), `srv_client.remote_post` (9P-mode, byte and caped remote
posts are marked, the plain control is not; the byte services mint marked
conns; the rebind identity both ways across a tombstone),
`srv_client.remote_recycle` (a user's post of a new name recycles a dead
tombstone's slot, proven the same entry before the declaration is judged,
and takes the NEW post's declaration both ways), and
`srv_client.remote_post_syscall` (through SYS_WALK_CREATE's own inner). The
LR-1 sabotage boots turned these red when the post stopped recording the
declaration (the common tail of `srv_reserve_in`), when the recycle arm
stopped rewriting it (red only with the rebind check in place: the common
tail runs for every arm, so deleting the check masked it), when the rebind
identity check was deleted, and when connect stopped capturing it. The 9p-mode
connect has NO unit case ([[seam-srv-9p-connect-unit]]); the boot E2E
(joey/login/legate → corvus + stratumd) is its regression.

## AS-2b admission (October 4)

Private-service targets retain the actual CWALKONLY native registry view, fixed
service slot and its generation. A name alone, or a generation from another
slot, cannot identify a replacement. Strict targets reject byte/cape/remote.
Preparation captures route/mode/domain and reserves weighted connection storage;
publication separately rechecks LIVE/generation under the registry lock. The
caller serializes publish with cancellation and wakes outside its lock. Admission
holds the registry until local release; an accepted endpoint holds actual
connection storage/credits until its final release. Legacy opens use the same
core and still perform their normal blocking handshake afterward. Preparation
also captures the poster's principal with the post, and the connection is
stamped with both ends' principals by value; the host fixture
(`tools/test-service-admission.py`) checks both, and its mutants drop the
poster's from the capture or stamp the peer's in its place.
