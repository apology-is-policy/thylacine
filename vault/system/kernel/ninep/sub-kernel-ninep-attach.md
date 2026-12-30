---
id: sub-kernel-ninep-attach
type: sub
title: "9P attach layer (p9_attached + srvconn_attach_dev9p_root)"
parent: moc-kernel-ninep
code: [kernel/9p_attach.c, kernel/include/thylacine/9p_attach.h, kernel/test/test_9p_closer.c, kernel/test/test_srv_again.c]
audit: hard
guarded-by: []
validated-by: [prose, gate-smp]
locks: []
hazards: []
abis: []
design: []
created: 2026-07-31
updated: 2026-12-30
---
## The closer's queue and the reclaim (FT-3a3, 2026-12-15; ARCH 21.12 part 7)

`p9_attached_defer_close` hands a fid it queues to the kernel (`p9_client_fid_queue`, in the
queuing close's class): its binder is uncharged, and a walk at its limit parks for the closer's
push. `closer_serve` unqueues a fid whose Tclunk it never sent
(`p9_client_fid_unqueue`, which signals progress), so nothing waits for it. `p9_attached_root_spoor`
installs `attached_reclaim` with the orphan sink; it calls `dev9p_reclaim` with this session as the
owner, so a reclaimed Tclunk that cannot be sent goes to this closer.

## The entries are counted, so an op can wait for them (vote 214, 2026-12-22)

`closes_queued` is the number of entries ever queued on a session and `closes_done` how many
the closers are done with. A session's entries are served in order by one closer at a time, so
`closes_done >= n` says that the first n are done. Both are written under `g_closer_lock` and
read without it.

`jobs_left` counts the close jobs that are not finished: the last writes that a closer took
over from a program that is gone. `p9_closer_jobs_left()` reads it for the end of the machine
([[sub-kernel-power]]).

`p9_attached_closes_owed(a)` answers the number of the newest entry not yet done with, or 0.
An op that may need room asks before it is sent. When the server answers ENOSPC,
`p9_attached_closes_wait(a, n)` sleeps until entry n is done with, and the op is sent once more
(FID-LIFECYCLE-DESIGN section 9; the callers are dev9p's). The waiters sleep on
`closes_waiters`, each on a Rendez of its own. A waiter files its hook and then reads the count;
`closer_serve` moves the count and then walks the list, holding the entry's reference (I-9;
`p9_closer.dying_close_delivers_tclunk` listens there, since a waiter that is not told goes on at the
end of its nap).
A job lets go (`release`) before its entry is counted: its reference can be the open's last, and then
the file's Tclunk goes out there, ahead of the op that waits for the room it gives back
(`p9_closer.an_old_runs_job_clunks_before_it_is_done`).
A death ends the wait with `-T_E_IO`, a caught note with `-T_E_INTR`.

The entry may stand behind closers that all wait on servers which never answer, their last
spare refused for want of memory. Without a new close or a closer that finishes nobody would
try again, so the waiter looks itself, in naps from 1 ms doubling to 100 ms, and spawns a
closer where one is wanted (`closer_wanted_locked`, the hand-off's own test). After
`CLOSER_RETRIES` refusals in a row it gives up with `-T_E_NOSPC` (a held write run is held still then, so a
leg of another open stops there: round 62 F1, [[sub-kernel-ninep-dev9p]]; whoever waits in naps for a
run that a closer has looks for a spare too, `p9_closers_look`), and what the server refused
stays refused (B-3k audit K-F4). The test is the pool's and not the session's, so a refusal
counts only while this session itself waits for a closer (`closer_queued`): one that is being
served gets its room when its server answers, whatever other session finds no closer (R2K-4).

The closer serving a session is told that nothing is owed (`closer_thread`): what came before
its entry has been sent, and what is behind it only it can send, so a wait would be for itself.
`room_waits` in the stats counts the ops that waited. Tests: `p9_closer.refused_*` (eight).

## A closer entry may be a job alone (B-3h2, 2026-10-29)

`p9_attached_defer_close(a, P9_NOFID, job)` queues a job with no fid. The
closer runs it in queue order and sends no Tclunk, and the entry counts in
`jobs` but in none of `sent`, `refused` or `dropped`
(FID-LIFECYCLE-DESIGN.md 9). dev9p's lock release uses it: a thread with a
death pending cannot flush the open file's staged run itself, so it queues
the flush as a job alone ahead of the lock owner's deferred Tclunk
([[sub-kernel-ninep-dev9p]]). Because the queue is per-session FIFO, with
tail append, head pop and one closer per session, the run lands before the
lock is released. A job alone that fails leaves its failure with the open file
it wrote for: the run is dropped and the error latches for that open's next
write, fsync or close. A flush a death cancelled keeps its run for the close that
follows. Test: `p9_closer.dying_lock_release_flushes_shared_run`.
It asserts one write, the Tclunk after it, the shared fid left open,
`jobs` +1, `sent` +1, and `dropped` and `refused` unchanged. A dying last close of
an open that something else still holds queues the same job, whether the holder is
a reference or the image cache's keep: `p9_closer.dying_last_close_with_holder`
and `p9_closer.dying_last_close_with_cache_keep`.

## Whose memory a session is

**Its cache and its tables.** `srvconn_attach_dev9p_root` puts the session's Larder and its tag
and fid tables on the user pool (`p9_client_use_pool`), while the client is still private, unless the system is at both
ends: the attaching Proc (`who`) is exempt and the conn's poster is
`PRINCIPAL_SYSTEM`. The attacher alone is the wrong question. Login attaches a user's
home as the system, and a proxy that runs as the user serves it (audit round 9, F1).
Nor is a poster enough that marked its service with the cape or as remote: it relays a
foreign server. A pipe attach does not know its server, so in `sys_attach_9p_for_proc` the
attacher decides, and the system's own cape or remote flag puts the session on the pool. The rest of the rule is [[sub-kernel-larder]]'s ("Whose memory").

**The session itself.** The client with its inline buffer, the receive buffer and a bulk
session's send buffer are `kmalloc` blocks, about 70 KiB for the smallest. A server that
falls silent also keeps a closer, a kernel thread for each session it stalls
(`THREAD_POOL_PAGES`, audit round 13, F5). An unexempt attacher pays for all of it out of the pool and on his account's `CLASS_META`
(`p9_session_charge`, which asks the account's limits first), before anything is allocated, and is refused with `-T_E_NOMEM`.
The charge is a value the attach holds until the session exists
(`p9_attached_take_charge`), and `attached_destroy_inner` returns it. Witnesses:
`sys_attach_9p.session_is_paid_for` and, for a connection and a bulk session's second
buffer, `9p_srvconn_transport.session_is_paid_for`. An exempt attacher pays nothing: login's one
session per home is the reserve's.
A session that a mount opens again is charged to the account that paid for the first one
(`p9_session_charge_to`), whoever's path asked for it ([[sub-kernel-devsrv]]).
`srvconn_attach_dev9p_root_for` is given the charge and does not take it: `/srv` takes it before
its server hears of the connection. It hands the charge to the session or returns it.

## The create ends are the conn's (2026-10-19, B-3e M7)

`srvconn_attach_dev9p_root` stamps the session's create ends
([[dec-2026-10-18-create-speaks-for-a-session-end]]) as the conn's own:
`p9_client_set_ends(client, cn->peer_principal, cn->server_principal)`, the
conn's opener and its poster. Not the attaching Proc (`who`): it differs from
the opener when a conn handle was passed on, and the server stamps a create
with what SO_PEERCRED reports, the opener. The `/ctl/9p-sessions` owners beside
it keep the attaching Proc (`p9_attached_set_ctl_owners(att, who,
cn->server_principal)`): the two pairs answer different questions, who may read
the session's counters and whom the server will name as a creator. The stamp is
made on the still-private client before the root Spoor publishes, under the
cape's rule ([[sub-kernel-ninep-client]]), and only when the attach produced a
client. `SYS_ATTACH_9P` stamps (the attacher, PRINCIPAL_INVALID) in
[[sub-kernel-syscall-dispatch]]. `9p_srvconn_transport.attach_stamps_conn_ends`
attaches through a conn whose opener, poster and attaching Proc are three
different principals: the opener and the poster may create, the attacher may
not.

Beside the ends it stamps the serving Proc, `p9_client_set_server(client,
srvconn_server_stripes(cn))`: the poster by its `stripes`, not its principal, which
other Procs share. SYS_WEFT_MAP claims a share only for that Proc
([[sub-kernel-weft]]). `SYS_ATTACH_9P` stamps none, because the kernel does not know
who serves a caller-supplied transport.

## Purpose

The mount-creation composition: wrap a transport in a heap `p9_client`,
drive Tversion+Tattach, and hand back a refcounted session holder
(`struct p9_attached`) whose root Spoor is dev9p-backed. Two entries: the
generic `p9_attached_create` (any transport_ops; the SYS_ATTACH_9P pipe
path, which stamps its own cape the same way, and every test), and `srvconn_attach_dev9p_root` — the production
path shared by SYS_ATTACH_9P_SRV and devsrv's open=connect (stalk-3b),
which is how every real mount (Stratum system FS, per-user homes, netd
`/net`, corvus) comes to exist.

It also owns the **closer**, the pool of kernel threads that sends the
Tclunks a dying thread cannot (FID-LIFECYCLE section 9;
`dec-2026-09-28-tclunk-closer`). It lives here because the entry's session
reference, `p9_attached_ref`, is what keeps the client alive until the
Tclunk is sent.

## Contract

- `p9_attached_create(transport_ops, recv_cap, root_fid, msize, uname,
  aname, n_uname, out_err)` → heap `p9_attached` or NULL. **`out_err`
  carries a negative POSIX errno on every NULL path** (A-3c/M6) — most
  importantly the Tattach Rlerror ecode (`-T_E_ACCES` on a per-user-stratumd
  dataset-scope refusal) rather than a collapsed `-1`. Allocation failures
  clean up all intermediate state (no partial leaks; the OOM ladder frees in
  reverse order).
- `p9_attached_ref/unref` — the F236 refcount: construction ref = 1; every
  dev9p_priv derived from the session (root AND walks) holds one; the LAST
  unref runs `attached_destroy_inner`. `p9_attached_destroy` is a legacy
  alias for unref, compiled only with the tests. An unref past zero is swallowed (magic-guarded silent
  fail — the v1.0 disposition, noted in code).
- `held` beside `ref` (2026-12-25): the references that are not opens handed over to the image cache.
  `p9_attached_unhold` takes a handed-over open out of it, and that open's close drops its reference
  with `p9_attached_unref_unheld`. Whoever brings `held` to 0, a close or a hand-over, has the cache drop
  the session's idle images, so that a session no name leads to ends instead of waiting for the cache
  ([[sub-kernel-image]]). It may sleep, as the last unref may, and the caller's own reference keeps the
  session meanwhile. `held` does not come back for an opener: a walk needs a holder's Spoor. An entry of the
  closer holds the session until its Tclunk is sent, one for the fid of a flushed walk's late reply too
  (`attached_tryref`), and its end asks again. The two counts are raised together everywhere. A `held` that
  would go below 0, or that is not 0 when the session is destroyed, is an extinction: a count that is one
  too low has no other sign than an image cache that keeps nothing of the session.
- `p9_attached_install_transport(a, adapter, tx, rx)` — first-call-wins
  transfer of adapter + transport-Spoor ownership INTO the attached, so the
  last unref releases them in the right order.
- `p9_attached_root_spoor` → `dev9p_attach_client(client, root_fid)` (a
  root with `fid_owned = false`). Before the root publishes it installs the
  client's orphan sink (`attached_orphan_sink`), so no walk runs on the
  client without a place for a flushed walk's late fid. Every production
  publisher goes through it (SYS_ATTACH_9P, `srvconn_attach_dev9p_root`).
- Each closer entry records its Tclunk's class (`p9_closer_entry.exempt`, FT-3a1,
  2026-12-15): `p9_attached_defer_close` the caller's (`p9_client_caller_exempt`, the close
  that queued it), `attached_orphan_sink` the binding walk's; `closer_serve` sends it with
  `p9_client_clunk_async_for`, so the Tclunk's reservation carries the right class at the
  reserve boundary (ARCH 21.12 part 6).
- The closer: `p9_attached_defer_clunk(a, fid)` queues a bound fid whose
  Tclunk the caller could not send (`-P9_E_AGAIN` from the client), taking a
  session reference; it never sleeps (a non-blocking `kmalloc`, a leaf
  spinlock, a wakeup), so a dying thread may call it (I-24). `-1` when the
  node cannot be allocated: the caller reports the leak with
  `p9_clunk_refused(fid, rc)`, the one producer of
  `9p: close: clunk of fid N refused rc R`, which `tools/test.sh` fails on (a
  test that refuses one on purpose quiets it, `p9_clunk_refused_quiet_for_test`).
  `p9_closer_start()` makes the first closer (boot, after the poll pump;
  extinction on failure). `p9_closer_stats()` (tests build only) reports the pool.
- A close job (2026-10-07, ARCH 7.9.1 part C): `p9_attached_defer_close(a,
  fid, job)` queues the fid with a `struct p9_close_job {run, release}` the
  closer runs first -- `run(job, client, fid)`, which may wait, then the
  Tclunk, then `release(job)` -- so the rest of a last close that may not
  wait for its server (dev9p's staged write-behind run) is finished by a
  closer. On `-1` the caller still owns the job. `queued`, stored under the closer lock
  as the entry joins its session's queue, tells who may still find the job elsewhere (dev9p's
  holder registry) that what it queues now comes behind it. `p9_attached_defer_clunk` is
  the job-less form. A job whose run fails with `-P9_E_IO`, or `-P9_E_NOMEM` (a walk
  of its own that found no memory), while the fid is
  still bound is run again after a wait (`closer_run_job`: 10
  tries from 1 ms, doubling, about 1 s): a server's EIO may pass (its EBADF too, which
  `map_error` folds to EIO since vote 2026-10-21 #16), and a resend at the run's
  explicit offsets is idempotent (witness
  `p9_closer.close_job_retries_a_refused_write`). A job whose run still fails
  while the session holds the fid prints `9p: close: flush of fid N failed rc R`
  (`p9_close_flush_failed`, also called by dev9p when a hand-off cannot be
  made); `jobs` and `job_errors` count them. dev9p's hand-off job stands in
  the open's place in dev9p's holder registry until `release` (LARDER-DESIGN
  12.6), so the closer's ordering -- run, Tclunk, release -- is what another
  open of the file waits for (witness `p9_closer.peer_waits_out_a_handed_off_run`).
- `srvconn_attach_dev9p_root(cn, aname, aname_len, who, flags, out_err)`
  → the dev9p root Spoor over a SrvConn, or NULL. `who` is the attaching
  Proc (its principal names the Tattach; with the cape, its principal and
  primary gid own every file); `flags` is the `/srv` attach's word, whose one
  admissible bit is `SYS_ATTACH_9P_LOOSE`; no bit of it capes the session. A
  NULL `cn` or `who` answers `-T_E_INVAL`.

  **The helper VALIDATES that word itself (audit F5, 2026-09-24)** rather than
  trusting the syscall to have done it, so the admissible domain is the helper's
  own property: `sys_attach_9p_flags_ok(flags, srv=true)` fails closed with
  `-T_E_INVAL` before anything is built. What that catches is precisely a word
  the `/srv` handler would not have admitted -- the CAPE bit, whose meaning
  belongs to the OTHER attach handler, and any unknown bit. It does NOT catch an
  unvalidated `LOOSE`, which is legal here and so indistinguishable from a
  validated one; the header's older claim that it did was corrected with the
  guard. It never fires for the two production callers (devsrv's literal `0`,
  and a word `syscall.c` already validated). Guard:
  `9p_srvconn_transport.cape_attach` asserts the refusal BY ERRNO for both the
  cape bit and an unknown bit, with an `SC_ERR_UNSET` sentinel so a fixture that
  never reached the call cannot satisfy the negative, plus the admitted control
  one variable away. That leaves `{0, LOOSE}` as the whole admissible domain and
  both members are asserted not to cape, so "no flag word capes a /srv session"
  is now covered over the entire domain rather than sampled.

## Mechanism

**`srvconn_attach_dev9p_root`, step by step** (the production sequence —
each step's ordering is load-bearing):

0. **The cape decision** (IDENTITY-DESIGN 3.2), before anything is built:
   the attach is caped if and only if the conn carries the service's
   DMSRVCAPE mark AND is byte-mode; no bit of `flags` enters (B, 2026-09-24:
   the attacher's flag was withdrawn, so over /srv the cape is the poster's
   decision alone, whatever word a caller hands in). The mark is read off the
   CONNECTION, so every attach over a caped byte conn is caped whichever
   caller drives it -- SYS_ATTACH_9P_SRV passes its flags through, devsrv's
   9P-mode connect passes 0. The byte-mode half is the no-escalation
   argument: a byte-mode attacher holds the raw transport (it could speak
   9P to the server itself), so owning every file grants it nothing new; a
   9P-mode opener never holds the transport. The /srv post already refuses
   DMSRVCAPE without DMSRVBYTE, so the gate is the helper's own second half.
1. kmalloc + `p9_srvconn_transport_init` (takes ONE srvconn_ref). Pre-init
   failures leave `cn` untouched (caller decides teardown), and so does the
   refusal in step 2; every other post-init failure goes through the
   adapter's close, which tears `cn` down.
2. `srvconn_set_kernel_attached(cn)` **as early as the adapter commits**
   (16c R1-F4): from here a userspace close of the conn-endpoint handle
   skips `srvconn_teardown` — the rings are load-bearing for this kernel
   client. It is also the take (vote M67, 2026-12-07): it ends the EL0
   client's I/O in flight on the conn, so no EL0 byte follows into c2s and no
   EL0 read takes a reply ([[sub-kernel-srvconn]] **The take**). The take is
   a test-and-set: on a conn taken already it answers false, and the helper
   refuses with the bare -1 before any byte or deadline write, dropping the
   adapter's reference without the close's teardown, so the first mount lives
   on (vote M68; `9p_srvconn_transport.second_attach_refused`).
3. `srvconn_set_client_deadline(cn, now + SRVCONN_HANDSHAKE_DEADLINE_NS)`
   (16c R1-F1): the serial handshake is wall-clock-bounded — a hung server
   times out instead of wedging the caller; a handshake timeout tears down
   an UNSHARED client, so no desync is possible. Both of its waits read the
   deadline: the recv, and the Tattach's wait for room in c2s
   (vote M70) -- a server that answers Tversion before reading the bytes an
   EL0 client left in c2s, then goes quiet, fails the attach -EIO at the
   deadline (`9p_srvconn_transport.handshake_room_wait_ends_at_the_deadline`;
   [[sub-kernel-ninep-client]]). An Rattach that comes before the Tattach is built answers
   nobody, and the attach ends at that deadline too
   (`9p_srvconn_transport.handshake_early_rattach_is_no_attach`).
4. `p9_attached_create` with n_uname = `who->principal_id`, or
   `PRINCIPAL_NONE` when caped (nothing identity-bearing crosses to a
   server whose ids are foreign), and **msize = recv_cap = `srvconn_msize(cn)`** —
   the CONNECTION's ring class (CF-3 B): a DMSRVBULK service negotiates
   128 KiB, a default one 32 KiB; the proposal can never exceed what the
   rings carry (ring cap = 2× msize class).
5. On handshake success: `srvconn_set_client_deadline(cn, 0)` — **the
   steady-state has NO per-op deadline** (#841): the pipelined elected
   reader blocks until reply / EOF / death, because a per-op timeout that
   abandons one in-flight op desyncs the stream every Proc shares.
6. `loose` from `SYS_ATTACH_9P_LOOSE` — the **B1 per-attach loose mode**
   (the I-38 opt-in consumed by the Larder write-behind/cached-open legs in
   [[sub-kernel-ninep-dev9p]]) — and, when caped,
   `p9_client_set_cape(client, who->principal_id, who->primary_gid)`, and,
   when the conn carries the service's DMSRVREMOTE mark,
   `p9_client_set_remote(client)` (LR-1, HAUL-DESIGN 4.8). All three are
   stamped on the still-private client BEFORE the root Spoor exists: the
   caller's handle publication orders them against every subsequent dev9p
   op, so the plain fields need no atomics and never flip afterward. No stat
   runs in this layer, so no conversion can precede the cape. The remote
   mark is read off the conn like the cape's, but in EITHER mode: it is a
   label and grants nothing, so the cape's byte-mode argument has nothing to
   protect. No bit of `flags` can ask for it: step 0's
   `sys_attach_9p_flags_ok(flags, true)` refuses REMOTE with -EINVAL, as it
   does the cape, because over /srv the poster declares.
7. `p9_attached_install_transport(att, adapter-as-spoor-cast, NULL, NULL)`
   — tx/rx NULL because the SrvConn's lifetime is the adapter's own
   srvconn_ref, not a Spoor pair.
8. Mint the root, stamp `root_priv->attached_owner = att`, take the root's
   ref, drop the construction ref. From here the session's lifetime IS the
   set of dev9p_privs holding it.

**`attached_destroy_inner`** (the last-unref teardown, in order): clunk
`root_fid` (client still alive — the wire round trip needs it) →
`p9_client_close` (fires the transport's close vtable — for srvconn:
teardown + unref; for spoor: clunk-if-owned) → `p9_client_destroy` →
clobber the attached magic → free recv_buf + client → release the installed
transport: clunk tx/rx (rx≠tx guarded), then the **dual destroy**:
`p9_spoor_transport_destroy(adp)` AND
`p9_srvconn_transport_destroy((cast)adp)` — each magic-guarded so exactly
one matches and the other no-ops. The discipline is pinned by two
`_Static_assert`s (16c R2-F5R2): the two magics are DISTINCT, and `magic`
sits at offset 0 in BOTH adapter types, making the wrong-typed read
layout-safe. Only after both destroys does the adapter kfree (the client's
ops vtable held it as `ctx` by value — destroy must run while it is alive).

### The session registry, and why the walk needs no refcount

Every attached session links itself into one global list at construction and
unlinks at the top of its last-unref teardown. That list is what makes live 9P
sessions visible for diagnosis — an instrument built during a reply-loss
investigation, when the question "which sessions exist and what are their ring
counters" had no answer at all.

**The lifetime argument is the elegant part, and it is a pairing rather than a
mechanism.** The walker holds the registry lock across its *entire* walk, and the
unlink runs *first* in the teardown — before the root clunk, before the client
destroy, before anything is freed. Those two facts together mean membership in
the list is itself the liveness proof: a session the walker can reach has not
begun tearing down, and a session that has begun tearing down is already
unreachable. No reference is taken and none is needed.

`p9_attached_each_starved` walks the same list for the poll pump thread and
hands it each session whose server asked for a reader and has answers left
unread. The thread keeps what it finds beyond the walk: it takes a reference with
`attached_tryref`, so a session whose count has reached 0 and which waits for
this lock to unlink itself is passed over. Its teardown hangs the connection up,
and that ends the server's wait. That reference is a holder's, so the walk may drop
one only while it knows of another holder's: the last holder has the image cache
close files, which no holder of this lock may do. A server can ask between the
handshake and the entry into this list, where the walk finds nobody and no second
bell comes: `p9_attached_create` looks once after the entry and rings
(`srvconn_ring_bell`). Test: `9p_srvconn_transport.server_that_asked_early_is_read`,
through a hook right before the entry (`p9_attached_test_set_unlisted`, released by
the runner after every test).

Reverse either half and it breaks. A walker that dropped the lock mid-walk could
resume into a freed entry; an unlink placed after any teardown step would leave a
window where the walker reaches a half-destroyed session and snapshots it.

Lock order is registry then client — the walker takes the registry lock and then
snapshots each session under its own client lock. Linking and unlinking take
*only* the registry lock, so there is no path that could invert them.

**The registry sees production sessions only.** Test loopback clients never
register, because they do not go through this layer. That is correct for the
instrument's purpose and worth stating as a coverage property rather than
leaving implicit: a bug visible only in the registry's output is a bug no test
can currently observe.

### Each session carries its two ends

The registry's counters move once per message, and a pty carries a message
per key, so [[sub-kernel-devctl]] shows a session's counters only to the
principals at its two ends, the system principal and a hostowner
([[dec-2026-10-06-9p-sessions-ends]]). The ends live on the session as
`ctl_owner` (the attaching Proc) and `ctl_server`. Both start as
`PRINCIPAL_INVALID` at the link, which matches no reader, and
`p9_attached_set_ctl_owners` stamps them under the registry lock, so the
walker never reads a torn pair. `srvconn_attach_dev9p_root` stamps the
attaching Proc and the conn's `server_principal`. `SYS_ATTACH_9P` stamps the
attaching Proc and leaves the server unknown: the kernel cannot name whoever
holds the other end of a caller-supplied transport. Between the link and the
stamp the row reads `-` to everyone but the system principal and a hostowner,
which fails closed.

### The label is sanitized because an empty string is a sentinel elsewhere

Session labels default to the attach name, truncated to a small fixed field,
with every byte that is not an ASCII graphic replaced by `?` — and **an empty
result replaced by a placeholder**.

The alphabet is the Proc name's, and for the same reason. A label is one column
of its row in `/ctl/9p-sessions`, columns are split on spaces, and the attach
name is the attacher's own bytes: a label that kept a space could write the
row's other columns (`id=`, `rx=`) ahead of the real ones, and one that kept a
newline could write a row. The `/srv` relabel passes a kernel literal, so the
default label is the only one a program chooses.

That last clause is not tidiness. The consumer that renders this registry treats
*bytes written* as its overflow signal, so a zero-length field is
indistinguishable from a full buffer and aborts the entire listing. The
consumer-side guard exists too; this is the producer half of the same defence.

**The interesting part is the history.** That collision was found and fixed once,
as a literal empty string in a conditional. It came back here **as data** — a
label that happens to be empty at runtime rather than a constant written into the
source. Fixing the instance did not fix the class, and the second instance could
not have been found by looking for the first one's shape.

The connecting service path relabels with the peer's process id, because the
attach name is usually empty there — which is precisely the input that would have
produced the empty label.

**The client-struct economics**: `struct p9_client` is ~50 KiB (it inlines
the 32 KiB default-tier `out_buf`; a bulk session kmallocs an msize-sized
`out_buf` besides — CF-3 B), so kmalloc routes it through the alloc_pages
large-object bypass. recv_buf is msize-sized.

### A mount finds its service again (vote 226, 2026-12-25)

`docs/NET-SUPERVISION-DESIGN.md` is the design, [[spec-srv-again]] the model. All sessions made
from one opened `/srv` name share one `struct p9_again`: the name and its two identities
(`struct SrvAgain`, [[sub-kernel-devsrv]]), the count of sessions, `busy`, `limits`, `next` (the
newest session's root, referenced) and the list of those who wait.

- `p9_attached_remember(root, of)`: the first session gets the record, before its root is
  published. `a->again` never changes after that.
- `p9_attached_again(a, src, &why)`, behind `Dev.again`: answers at once with NULL unless the
  session has a record, `src` is its root (`dev9p_priv.at_root`, [[sub-kernel-ninep-dev9p]]: a
  clone of the root is one too, a directory below it is not, whatever number its server gave
  it) and its server is gone. Then: `next` if its server lives; a refusal (`T_E_IO`) if the
  walker is the one that has posted the name now (`devsrv_again_is_mine`), asked at every round,
  since as a waiter it would keep the opener waiting too, whom it has yet to accept; else
  the first caller sets `busy` and opens the name, and the others register on the list BEFORE
  they read `busy`, and sleep until the opener has cleared it and walked the list (I-9). A
  caught note or a death ends the sleep.
- The opener has one way out (`again_open`): it sets `next` or not, clears `busy`, wakes
  everybody. Those who wake look again, so an opener that was killed or whose server died
  passes the turn on.
- A stop, a debugger's or a job's, passes the turn on too: whoever may suspend one program could
  else hold up every path through the mount, in every namespace, for as long as he liked.
  `again_open` sets `Thread.stop_gives_up` around the opening; the 9P client then ends the
  handshake where a stop would park it ([[sub-kernel-ninep-client]]). The opener parks after
  that (`proc_stop_sleeper_park`), with nothing held and on no list, and looks again when it is
  continued. Each such round costs the server one connection that says nothing. Two who race for
  the turn have no order between them, so a program that is stopped and continued without end
  can win it many times; it ends with the first opening that is let run, whoever's it is.
- An opening that a LIVING server let run into `SRVCONN_HANDSHAKE_DEADLINE_NS` counts in `limits`,
  and whoever waited through it returns with nothing instead of sitting through the next one.
- `p9_attached_newest(a, src)`, behind `Dev.newest`: the `devno` of `next`, 0 for none or for
  itself. It takes the record's lock alone, so a holder of `ns_lock` may call it.

**Life.** Each session holds the record, and the record holds `next`. `again_leave`, the last
thing in `attached_destroy_inner`, lets `next` go when it is the only session left; its end
then frees the record. So n deaths of a service leave one record and the sessions still used,
and the destroy chain is two deep whatever n is. A caller of `p9_attached_again` keeps its own
session, and with it the record, for the length of the call. `next` is a root like any other and
counts in its session's `held`: the image cache keeps that session's files as long as an earlier
session of the record is alive, be it only by an image a program still maps. That program's last
unmap ends the earlier session, whose `again_leave` lets `next` go, and with it the files.

**The attacher by value.** `srvconn_attach_dev9p_root_for` is the attach helper with principal and
gid instead of a Proc, because the one a session is made for need not live any more.
`srvconn_attach_dev9p_root` reads both off its Proc and calls it.

### The closer pool (FID-LIFECYCLE section 9, 2026-09-29)

Plan 9's `closeproc`, serialized per session. A session with deferred
Tclunks waits on a run-queue (`closer_queued`) until a closer takes it
(`closer_busy`); that closer sends every entry, oldest first, through
`p9_client_clunk_async` like any live thread, parking on back-pressure if it
must. An entry with a close job runs the job first, on the closer (part C:
dev9p's write-behind run, written with `p9_client_write`, which waits like a
live thread's), then sends the Tclunk and releases the job outside the lock;
the job's run and the clunk share the entry's session reference. So a server
that never answers holds only its own session's closer.
The closer that takes work spawns a spare when no other closer is idle, and
a closer that finds no work retires when another is idle, so one idle closer
is kept. A hand-off that finds a session waiting, no closer idle and none
starting spawns the spare itself: that state means the last spawn failed,
and without the retry every session queued behind a closer that waits on a
silent server would wait with it. `g_closer_spawning` keeps it to one spawn
at a time and stays set until the new closer's first loop top (`started`),
where it can take work -- cleared at creation, a hand-off in between would
spawn a duplicate. A hand-off made while a spawn runs sees the flag and
leaves the spare to that spawn, so a failed attempt tries again while a
session waits and no closer is idle, up to `CLOSER_SPAWN_TRIES` (3)
attempts; then it clears the flag. A
kernel thread cannot free itself: a retired closer parks terminally (the
loom SQPOLL shape -- IRQs masked across the `THREAD_EXITING` commit (`thread_kthread_retire`) and the RELEASE of
`exited`, then a switch that never returns) after kicking the idle closer,
which reaps it with `thread_free` once `exited` reads true (ACQUIRE); while a
retired closer is unreaped the idle one sleeps with a 10 ms deadline, in case
the kick arrived before the retiree's switch.

- An entry's reference is dropped after its send and outside every lock: the
  last drop runs `attached_destroy_inner`, which may close Spoors and queue
  again. While entries remain they hold references, so the session outlives
  every unref but the last, and the closer lets go of the session
  (`closer_busy = false`) before that one.
- A closer is kproc's, which never dies and never stops, so its Tclunk waits for a tag and for
  room and is sent once: on a live session nothing refuses it.
- A session that died while its entry waited refuses the Tclunk with
  `-P9_E_IO`; its fids died with it, and the entry is dropped quietly
  (`dropped`, no refusal line).
- The orphan sink runs under `c->lock` holding no reference: it allocates
  first, then takes one with `attached_tryref` (a CAS that fails once the
  count reached 0), so a failed tryref never needs an unref. A failed
  allocation leaves the fid bound, and on a live session -- not dead, still
  open, and not being torn down (`ref > 0`) -- it prints the refusal line; a
  dead session's fids died with it, as the closer's `dropped` entries do. It never spawns (a stack
  allocation and the Proc table lock under `c->lock`): with every closer busy
  and the last spawn failed, its entry waits for the next hand-off or for a
  closer to finish.
- The share sink (`attached_share_sink`, installed beside it) has the same rules, and allocates
  nothing: `struct p9_late_shares` is made with the session, a list of as many identifiers as the
  registry has entries, each once (a server may have one share for many askers, as netd has for a
  flow: S29-697), and one closer entry (`own`) that is queued while the list has any and is
  never freed by a closer. That entry may be queued again as soon as its run is over, so `closer_serve`
  reads its `own` and `job`, which nobody writes after it is made, before the job lets go, and nothing
  of it behind that. The closer gives them back (`late_shares_run`,
  `weft_share_give_back`, [[sub-kernel-weft]]), for the claim takes the process table's lock and the
  last hold on a block frees it. With the list full the share stays the server's. The end of the
  machine does not wait for these: they are not in `jobs_left`. (An entry and a job for each
  answer let a server that repeats itself, its closer held up, take the kernel's memory: S29-688,
  audit round 23, before it landed.)
- If a spare cannot be spawned in three attempts (memory is short), the
  queued sessions wait for a closer to finish or for the next hand-off's
  spawn; nothing is lost. Test knobs: `p9_closer_fail_spawns_for_test(n)` and
  `p9_closer_fail_nodes_for_test(n)` fail the next `n` spawns or queue nodes
  (each returns the count still unconsumed), and
  `p9_closer_hold_spawn_for_test` holds the next spawn at its end -- before
  it readies its closer or takes its failure -- until released.
  `p9_closer_test_release_knobs` clears all three and the two quiet flags and
  says which were set; the kernel test runner calls it after every test and
  names a leak `CLOSER-KNOB(...)` (M15 round 8 F5). A quiet flag keeps a line a
  test causes on purpose out of the log, the count moving either way:
  `p9_close_flush_quiet_for_test` a lost run's or unlock's,
  `p9_clunk_refused_quiet_for_test` a refused clunk's (a flag of its own, so a
  leg that quiets a lost run still shows a refusal).
- `attached_destroy_inner` sends no Tclunk for the root fid: the session
  refuses to clunk the root, so the old call was dead, and the transport
  close releases the root with every other fid.

The spec step: `specs/net_poll_teardown.tla` `DyingClose` / `CloserSend`,
with weak fairness on `CloserSend` (a closer runs); `NO_CLOSER` is the red
cfg.

## Data structures

`struct p9_attached`: magic `0x50394154` "P9AT", atomic `ref`, `client`,
`recv_buf`/`recv_cap`, `root_fid`, `msize`, `handshake_ok`, and the
installed `adapter`/`transport_tx`/`transport_rx`, and the closer's queue:
`closer_head`/`closer_tail` (the session's deferred fids),
`closer_next`/`closer_queued` (its run-queue link), `closer_busy` (a closer
has it). The registry fields: `ctl_next`, `ctl_label`, `ctl_id`, and the
session's ends `ctl_owner`/`ctl_server` (principals; `PRINCIPAL_INVALID` =
unknown). The ref uses RELAXED add / ACQ_REL sub, and `attached_tryref` a CAS
loop that refuses at 0. The pool: `struct p9_closer` (thread, a Rendez only
it sleeps on, the `kicked` flag, `exited`, `started`), `g_closer_idle` (at
most one),
`g_closer_retired`, and `struct p9_closer_stats` (threads, idle,
idle_parked, retired, runq, pending, sent, dropped, refused, spawned,
spawn_failed, reaped, live_refusals, unlocks_lost).

`p9_close_unlock_lost(fid, rc)` prints `9p: close: unlock of fid N failed rc R` and counts
`unlocks_lost`: a close that may not wait owed its unlock to a closer, and the job for it
could not be allocated, so the open keeps its locks until its last reference
clunks the fid ([[sub-kernel-ninep-dev9p]]). A closer's own unlock is always sent. A refusal is
the server's answer and is not
reported: Stratum answers ESTALE for a file unlinked under the lock, whose records went
with it (round 2 F2, 2026-11-09). The flush-quiet test
knob silences the line, not the count.

`p9_close_job_lost` prints the flush-failed line and counts a job error for a run lost
behind a job alone, which `closer_serve` cannot tell: its entry names no fid. Such a job runs
once, because the flush it runs drops the run on a failure. Past an open's last close dev9p
calls it where the run is lost, in a job or in another open's operation, since nobody reads
the latch from there. A last close no program hears reports a loss it finds itself, with no
job, so `job_errors` counts losses and can pass `jobs`. Legs: `p9_closer.job_loses_a_run_loudly`,
`.job_reports_a_first_jobs_loss`, `.dying_close_reports_a_retired_flush`,
`.a_loss_past_the_last_close_is_told`, `.a_killed_close_tells_no_loss`.

## Concurrency

The attach sequence itself is serial (one caller constructs a private
client; nothing is shared until the root handle publishes). The refcount is
the only cross-thread state: dev9p_privs across threads/Procs ref/unref it,
and the poll-pump + Loom borrow-guards take EXTRA refs to keep the client
alive across blocking pumps ([[sub-kernel-ninep-dev9p-poll]]). The
`loose` and cape stamps' publication argument (step 6 above) is the one
deliberate non-atomic: publication-ordered, never flipped. The conn's cape
mark is read with ACQUIRE (`srvconn_cape`, paired with its RELEASE setter at
mint), and `byte_mode` likewise.

`g_closer_lock` guards the run-queue, every session's entry list and the
pool. It is a leaf below `c->lock` (the orphan sink takes it under
`c->lock`); nothing is sent, slept on, freed or unreffed under it, and the
wakeups under it take only rendez and scheduler locks. Every wakeup of a
closer's Rendez happens under it, because a retired closer's struct is freed
by its reaper once the closer has left the lists. A kick sets `kicked`
before the wakeup, so a closer between its unlock and its tsleep sees it at
the sleep's first cond check (I-9).

`p9_again.lock` guards the record's `sessions`, `busy`, `limits` and `next`. It is a leaf:
`spoor_ref` is the only thing done under it, and it may be taken under a Territory's `ns_lock`.
The list of waiters has its own lock and is walked after the record's is let go. No lock is
held while the name is opened.

## Invariants enforced

None of §28 directly — the layer is composition. It carries three
disciplines other surfaces' invariants rest on: the **F236 refcount** (walk
Spoors outliving the root must never dangle the client — the R15-F236 UAF
class), the **handshake-vs-steady-state deadline split** (the #841 no-desync
premise), and **`kernel_attached`-before-publication** (16c R1-F4: no
window where a peer thread's handle-close can tear the rings out from under
the handshake).

## Error paths

Every `p9_attached_create` NULL carries `out_err`: `-T_E_INVAL` (bad
recv_cap/msize), `-T_E_NOMEM` (any of the three allocations), the client
init rc, or the handshake rc (server Rlerror ecode / `-P9_E_IO` on
transport death). `srvconn_attach_dev9p_root` failure paths: pre-adapter →
`cn` untouched, a negative `out_err`; a refused take (a conn taken already,
vote M68) → `cn` untouched, `out_err` 0, and the caller must NOT tear it down
(it carries the first mount); every other post-adapter failure →
close-through-the-adapter (teardown + unref), a negative `out_err`;
post-install → plain `p9_attached_unref` (the destroy chain owns cleanup).
The install-fail defensive path additionally destroys+frees the adapter
explicitly (16c R2-F2R2 — `a->adapter` was never set, so the destroy
chain's adapter block would skip and leak it).

## Performance

2 RTT per attach (Tversion + Tattach), three heap allocations. Attaches
are rare (mount-time); nothing here is hot.

## Prosecution

- **The reopening record outlives no session and keeps none.** Look for a session of the
  record that a server's second death leaves behind, for a live session or a directory below
  the root that asks, and for a waiter who is told of a time limit he did not sit through:
  `srv_again.a_second_death_makes_a_third_session`, `srv_again.only_a_dead_root_asks`,
  `srv_again.a_lost_opening_passes_the_turn`.
- **Nobody waits for one who need not go on.** A new sleep in the opener's path must end at a
  stop (`stop_gives_up`), and the server must never be among those who wait:
  `srv_again.a_stopped_opener_passes_the_turn` (in Tversion's answer and in Tattach's, resumed,
  killed, and with nobody else there), `srv_again.a_server_does_not_wait_for_itself`.
- **The failure-path ledger**: every exit must leave (adapter ref ×
  srvconn ref × attached ref × spoor refs) balanced — the 16c rounds found
  three distinct imbalances (R1-F5 missing destroys, R2-F2R2 adapter leak,
  and the pre-F236 walk-dangling root). Trace each `return NULL` against
  the ladder.
- **Teardown ordering**: client-destroy before adapter-free;
  unregister/close before unref. Reordering any pair is a UAF or a leaked
  server-side fid. (No root Tclunk: the session refuses the root, and the
  transport close releases it.)
- **The closer**: the entry's reference must be taken before the caller's
  own is dropped (dev9p_close unrefs after `dev9p_clunk_fid`); nothing may
  sleep, free or unref under `g_closer_lock`; a Rendez wake of a closer must
  happen under that lock; the reap must read `exited` with ACQUIRE before
  `thread_free`. A new path that sends a Tclunk for a dying thread inline,
  or drops the fid on `-P9_E_AGAIN`, re-opens the leak.
- **The deadline split**: the handshake MUST stay bounded (a hung server at
  boot must not wedge joey) and the steady state MUST stay unbounded (a
  per-op deadline desyncs the shared stream) — pressure in either direction
  has historically been wrong once each (16c F1 vs #841).
- **`kernel_attached` timing** (set before any blocking op, only after the
  adapter commits) and the dual-destroy magic contract (asserts in this
  TU).
- **The `loose` and cape stamps' pre-publication window** — a stamp after
  the root handle publishes would race dev9p's relaxed reads, and a cape
  stamped after a stat would leave the Larder holding the server's ids.
- **The cape decision's two halves.** The flag capes any attach; the conn's
  mark capes only a BYTE conn. Dropping the byte-mode half would let a
  9P-mode opener -- who never holds the transport -- own a server's files;
  deciding the cape anywhere but here would let one caller of this helper
  forget it. n_uname must be PRINCIPAL_NONE whenever the cape is.
- **The registry unlink must stay first in teardown, and the walk must hold its
  lock throughout.** Neither half is safe alone: together they make list
  membership the liveness proof, which is why the walk takes no reference. Moving
  the unlink after any teardown step, or releasing the lock mid-walk, reopens a
  use-after-free that nothing else in this layer would catch.
- **A label may never be empty.** The consumer reads bytes-written as its
  overflow signal, so an empty label aborts the whole listing. Both ends guard
  it; the producer's guard is the one that covers labels that are empty *by
  data* rather than by literal.

## Seams

- [[seam-848-pivot-walk-race]] — SYS_PIVOT_ROOT (which landed in the 16c
  chunk alongside this layer) vs a concurrent multi-thread walk from
  `root_spoor`: the 16c R1-F6 deferral, inherited from `territory_chroot`'s
  pattern, tracked as #848 (dormant; re-homes to the territory dossier at
  its sweep).
- The 16c R1-F11 (test refcount asserts) and R1-F13 (`territory_pivot_root`
  body duplication) hygiene notes remain as-recorded in the Record plane —
  code-hygiene wishes, not system debt.

## Caveats

- `held` and the counts of a Burrow are read crosswise by two CPUs, the last holder's and the last unmap's
  (`attached_let_go`, `burrow_only_cached_locked`): each writes its own, then a full fence, then reads the
  other's. Without one of the fences both can miss, and the session stays until the cache needs the slot.
- `p9_attached_create` captures `transport_ops` by value but the `ctx`
  pointer must outlive the attached.
- A `p9_attached_unref` past zero is silently swallowed (magic still valid
  → subsequent ops fast-fail on the freed-state check); the in-code note
  accepts the silent-failure shape at v1.0.
- `n_uname` is forwarded but v1.0-inert on the trusted-local path — the
  live identity channel is SO_PEERCRED (A-3); the n_uname trust-stamp gate
  is the recorded v1.x foreign-server seam ([[seam-nuname-trust-stamp]]).
  A caped attach sends `PRINCIPAL_NONE` there instead of the principal.

## Provenance

(generated from incoming `touched` edges — shaped by P5-attach-create,
SYS_ATTACH_9P/55, 16c [[chg-2026-05-26-16c-attach-srv]] + its two audit
rounds, stalk-3b's shared open=connect path, A-3c out_err, CF-3 B msize
classes, B1 loose, #210's session registry --
[[chg-2026-08-16-ninep-attach-registry]] -- and (L) the Haul identity cape,
which gave the helper the attaching Proc and the flags word; B (2026-09-24)
then withdrew the attacher's cape flag, leaving the conn's mark the only
input.)

## Tests

The write-behind tests' session (`wbc_open`) has a receive that can be left asleep (`wbc_mute`): the loopback's
own answers an empty ring with an end of file, so without that no test had an elected reader that sleeps, as every
flusher on a quiet session is one (`p9_closer.a_stop_waits_for_the_flush`, its third round). `DEV9P_WINDOW_GIVEN`
stands behind each run that the ager's sweep has queued: `p9_closer.the_sweep_keeps_no_open` ends the job and the
program's open there, and finds the Tclunk sent before the sweep goes on.

`kernel/test/test_9p_closer.c` (`p9_closer.*`, 2026-09-29, each seen red by a
sabotage). The unlock legs (2026-11-06; for the wait for room, 2026-12-25):
`unlock_waits_for_room`, `close_unlock_waits_for_room` and `closer_unlock_waits_for_room`. In
each the ring is full and the reader held: the sender parks with nothing on the wire, and
once there is room exactly one UNLCK reaches the server. The senders are
dev9p's unlock on a kernel thread, a last close on a kernel thread, and a closer's job
for a close on a dying thread whose open another reference keeps alive.
`lock_ident_waits_for_room` is the same for `dev9p.lock_ident`'s Tgetattr.
`exit_close_unlock_killed_stays_owed`: the close of a Proc that is ending waits like any other
(`exit_close_active`), a kill that finds it ending forces it, and the unlock is owed: the last
reference's clunk reaches the server and no UNLCK does.
`exit_close_refused_unlock_is_answered` and `closer_refused_unlock_is_answered`: a
server that refuses the unlock (EAGAIN and EINTR at an exit's close, ESTALE at a closer's)
leaves nothing owed, nothing reported. `unlock_ends_when_its_session_dies`: the session's death
ends the wait with EIO. A leg whose sender never returned skips its teardown and latches
`g_uo_abandoned`, which refuses every later unlock leg rather than share its session. The older legs: `dying_close_delivers_tclunk` (a dying thread drops a walked
Spoor's last reference over an owned session, and a closer sends the
Tclunk), `stalled_session_holds_one_closer` (a server that stops answering
holds one closer while a spare sends another session's Tclunk; its death
drops the entry quietly; both spares are reaped; the test releases the
stalled server even when it fails, so no closer is left waiting), and
`flushed_walk_fid_clunked` (flush(5) end to end: the late Rwalk's fid goes
through the orphan sink to a closer), `failed_spawn_retried_by_hand_off`
(the stalled shape with the spare's spawn failed: the next hand-off spawns
it, and the other session's Tclunk goes out while the silent server holds
its closer), `hand_off_inside_failed_spawn_retried` (the hand-off lands while
that spawn is held before its failure: it spawns nothing, and the failing
spawn's retry serves it), `hand_off_inside_spawn_no_duplicate` (the hand-off
lands while a successful spawn is held before its `ready`: the flag is still
set, so no second spare), `orphan_oom_on_dead_session_quiet` (the sink's node
fails on a session a peer marked dead: -1, the fid stays bound, no refusal
line), and `clunk_killed_while_self_pumping` (a sender reading the
replies itself while it waits for room, killed in that read over the stall transport: the
session stays live, nothing was built, the fid is bound), and
`exit_close_hands_off_tclunk` (2026-10-07, exit-close part A: a thread under
`exit_close_active` drops a walked Spoor while the request ring is full and
the reader held; it returns without waiting and a closer sends the Tclunk --
where a clunk that may wait would park, and no kill could end the park), and
three part-C witnesses (2026-10-07) over a closer session whose client stages
writes, 256 patterned bytes staged at offset 0: `dying_close_hands_off_staged_run`
(a killed thread's own last close cannot send; the closer writes the kept run,
then clunks), `forced_exit_close_hands_off_flush` (every send meets a full
ring; a plain exit close sleeps -- the control -- until `proc_group_kill`
forces it, then returns without the server, and the closer writes the run once
the ring frees) and `kthread_close_hands_off_staged_run` (a kproc thread's last
reference returns at once, as any `Dev.close` does). Each checks the Twrite's offset, length
and byte sum, that it precedes the Tclunk, one job, and the write-behind budget
back at its baseline. Each leaves the pool as
it found it -- one closer, idle and asleep (`idle_parked`), nothing queued.
The stall transport wraps the mq loopback, says no to who asks for room while it stalls (a
wrapper that left the mq's own yes in place would end the session at the refused push), and
declares no `hangup` (ARCH
21.10): forwarding the inner op would hand it the wrapper's ctx, and the mq
backend has none to forward, so its server learns of a death at the close.

The tests keep a copy of the fake server's record and take it with `rec_take`, byte by byte.
The record is over 256 bytes, and the UBSan kernel made calls to `memcpy` of assignments; there
is no such symbol, so that kernel did not link (2026-12-25).

`kernel/test/test_9p_attach.c` (`p9_attached.*`): lifecycle,
handshake-failure cleanup (the OOM/rollback ladder), the handshake's Rlerror
ecode (EACCES crosses as itself; a server's EBADF reads `-EIO`,
`handshake_rlerror_ebadf_reads_eio`, vote 2026-10-21 #16), root-walk-read
composition, and `p9_attached.walked_outlives_root_no_uaf` — the F236
regression (close the root BEFORE the walks; pre-fix UAF'd on the walked
clunk). `test_9p_srvconn_transport.c::kernel_attached_skips_teardown_on_handle_close`
covers the 16c integration half; `9p_srvconn_transport.cape_attach` covers the
cape decision through the helper (a DMSRVCAPE service capes without a flag,
the cape flag handed straight to the helper capes nothing, the uncaped control
names the principal, LOOSE alone is not the cape, a cape mark on a raw 9P-mode
conn capes nothing), and `9p_srvconn_transport.cape_attach_srv` covers it
through SYS_ATTACH_9P_SRV's inner (a DMSRVCAPE service capes with flags 0, the
cape flag is refused and sends nothing, LOOSE reaches the helper uncaped, an
unknown bit sends nothing) -- two tests, so neither half's early return can
hide the other's -- both reading the Tattach's n_uname off the ring; the live path is exercised by every boot
(all mounts route through `srvconn_attach_dev9p_root`).
`9p_srvconn_transport.remote_attach` covers the remote mark through the helper
(a DMSRVREMOTE byte service marks without a flag and is not the cape, the
plain control stays unmarked, a caped remote service carries both, LOOSE
over a remote service is loose and remote, the REMOTE flag is refused as
-EINVAL and the call did run, and a remote mark on a 9P-mode conn marks the
session while a cape mark there still capes nothing), and
`9p_srvconn_transport.remote_attach_srv` covers it through
SYS_ATTACH_9P_SRV's inner (the poster's declaration marks with flags 0, the
REMOTE flag is refused and sends nothing, even over a service already
declared remote). The LR-1 sabotage boots turned both red when the helper's
stamp was deleted, when the post stopped recording the declaration, and when
connect stopped carrying it onto the conn.
