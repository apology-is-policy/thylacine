---
id: sub-kernel-dev
type: sub
title: "The Dev vtable and the bestiary — the interface every namespace resolves through"
parent: moc-kernel-namespace
code: ["kernel/dev.c", "kernel/include/thylacine/dev.h", "kernel/devnone.c", "kernel/null.c", "kernel/zero.c", "kernel/full.c", "kernel/test/test_dev.c"]
audit: light
guarded-by: []
validated-by: [gate-smp]
locks: []
hazards: []
abis: []
design: ["docs/ARCHITECTURE.md section 9.2"]
created: 2026-08-03
updated: 2026-12-26
---
## The handover slot (FT-3a3, 2026-12-15)

`handover(c)`, NULL-permitted: `c`'s last reference has gone and only the kernel keeps it open
(the image cache's keep; [[sub-kernel-spoor]]), so whatever `c` holds stops counting against
whoever opened it (ARCH 21.12 part 7, vote M110). It runs at most once for a Spoor, on the thread
that dropped the reference, and before `c`'s close. dev9p's hands over every fid of the open
([[sub-kernel-ninep-dev9p]]); every other Dev leaves it NULL. It may sleep, as a close may: with the
session left to the cache alone, the cache closes what it keeps of it. `unheld(c)`, its counterpart
since 2026-12-25, answers whether that is so, for the drop of a mapping to ask
([[sub-kernel-burrow]]). It is read under a Burrow's lock, so it takes none and never sleeps.

## The lock slots (B-3h2, 2026-10-29)

Five slots serve [[sub-kernel-filelock]] (ARCH 9.6.11):
- `lock(c, type, start, len, test)` acts as the open file `c` and never
  waits on a conflict: a conflict is `-T_E_AGAIN`. A request waits until its server's ring
  has room for it and is then sent once. An exit's close waits so too, until a kill forces it;
  what it owes then goes to a closer while something
  else holds the open, a reference or the image cache's keep, and otherwise with
  the fid's clunk (2026-11-09; `spoor_others_hold`, 2026-12-21).
- `lock_owner(c, &err)` mints an unpublished Spoor naming the same file
  through its own fid: the Proc owner.
- `lock_same_file(a, b)` is non-blocking. It is asked only of two Spoors of
  the same Dev.
- `lock_sync(c, DEV_LOCK_SYNC_RELEASE)` lands `c`'s staged writes, for any open
  of the file in the Proc, before a
  release. A flush a caught note cancelled answers `-T_E_INTR` with the thread's
  `note_call_unwound` still set and the run staged, and a lock call then answers
  EINTR ([[sub-kernel-filelock]]).
- `lock_ident(c)` learns once which file `c` names, and can answer ESTALE.
- `wstat_bind(c)` readies `c` before SYS_WSTAT reads the stat its policy judges,
  so that stat is the file's own rather than its state at open. A failure refuses
  the wstat. NULL-permitted; dev9p binds a loose cached open.

`fd_close(c, heard)` runs on the closing thread when the last handle slot naming `c` goes,
and may wait. It must be idempotent, because a take that lost the race with that
close runs it again. `lock_held(c)` is non-blocking and says whether a lock was
granted through `c`. `close(c)` runs at the last reference, which can fall on any
thread, and must not wait. `fd_close` and `lock_held` are NULL-permitted (B-3h
audit round 3, 2026-11-02; ARCH 7.9.1).

`held(c)` is what a Proc pays for while a slot or an offer of its own names `c` (I-32,
[[sub-kernel-handle]]): how many pages, and where the claims on them are recorded
([[sub-kernel-retention]]), so that the count and the claims are asked in one place. It is fixed
while `c` is open, but that a file with none may be given some once (`handle_held_give`). It is asked
under the table lock, so it takes no lock. NULL counts nothing. `dev_register` refuses it without `fd_close`, which must free
those pages: whatever refers to `c` after its last descriptor is counted nowhere. The
hypha and the waterhole have it.

`offer_kind(c, &size)` is I-4's opt-in: a Dev that has it may be offered to another process
([[sub-kernel-mycelium]]), and it says what kind of file a claimer gets and how large. 0 is a file
that is not ready to be. `offers(c, &side)` says that `c` is an end at which offers can wait, and
where. Both are asked under the table lock and take no lock. `dev_register` refuses either
without `held`: the first because the maker pays by it, the second because a table knows
its last handle to a file only when it counts it. The two Devs that have `offer_kind` are the
hypha and the waterhole, and `mycelium.opt_in` fails for a third.

The first four are NULL-permitted together: a Dev without `lock` answers
ENOLCK, as NFS without lockd does. `lock_ident` is NULL-permitted alone. A
Dev without it matches files by `lock_same_file` alone. Only dev9p implements
them.

## Purpose

`struct Dev` is the Plan 9 device vtable, kept verbatim in shape: the
25 function pointers through which every namespace operation reaches
its backing, whether that backing is a RAM table, a 9P session, a
process's own state, or nothing at all. `bestiary[]` is Plan 9's
`devtab` — the sentinel-terminated registry of every Dev the kernel
knows, built once at boot.

Together they are the seam that makes "the filesystem is the OS"
mechanical rather than aspirational: [[sub-kernel-stalk]] resolves a
path without knowing what backs any component, because every backing
answers the same questions. This dossier covers the interface, the
registry, the shared leaf helpers, and the trivial Devs that exist to
be the interface's simplest possible instances. Each substantial Dev
has its own dossier.

## Contract

**`Dev.create`'s `gid` is the new object's group (2026-10-19).** The caller
passes the parent directory's group (IDENTITY-DESIGN 3.5 F-5,
[[dec-2026-10-19-create-group-from-parent]]), read from the parent's stat;
before that it passed the creator's `primary_gid`. Only
[[sub-kernel-ninep-dev9p]] uses it, as the 9P gid field (`P9_NOGID` on a caped
session); the other seventeen create slots ignore it.

**`Dev.close` returns `int` (2026-10-07).** Plan 9's close is `void`; ours
returns 0, or a negative error for work the close could not hand on. Only
[[sub-kernel-ninep-dev9p]] has such work -- a staged run no closer could take, since
the flush itself moved to `Dev.fd_close` at the last descriptor -- and every other Dev
returns 0.
The hook still runs only on the last drop, and [[sub-kernel-spoor]]'s
`spoor_clunk_rc` hands its result up; `close(2)` reports a negative as `EIO`
once the fd is gone (ARCH section 21.11, `dec-2026-10-07-close-eio`). Every
other path that drops a Spoor -- exit, close-on-exec, `dup2` over an open fd, a
Loom reap -- ignores it, as POSIX's do.

**`spoor_open_errno` (U, 2026-09-23).** A `Dev.open` returns a `Spoor *` with no
room for an errno, so a Dev that wants to report a specific cause for a FAILED
open stashes it on the Spoor and the two open call sites -- stalk's resolver
tail and the single-hop `SYS_WALK_OPEN` -- read it back through this one
dispatcher. It switches on the Spoor's Dev char: `dev9p` carries the server's
bounded `Rlerror` ecode, `devsrv` carries a refused connect (`T_E_ACCES`, the
connect gate -- [[sub-kernel-devsrv]]), and `devctl` answers `T_E_ACCES` for `/ctl/power`,
the one leaf that it refuses ([[sub-kernel-devctl]]), and -1 for the others. Every other Dev has no channel and reads
-1, which the call sites render as the generic EIO -- the pre-existing
behaviour, unchanged.

Dispatch is on `dc`, not on probing each Dev's `aux`, and that is deliberate:
the first two channels hang off `aux`, so a Spoor of the wrong Dev must never be coerced
into the wrong private struct. Each accessor re-checks its own Dev char and
magic behind this. Read it ONLY after an open returned NULL, and BEFORE the
Spoor is clunked -- a clunk frees the Dev-private struct holding the cause.


```c
int          dev_register(struct Dev *d);       // appends; EXTINCTS on any rejection
void         dev_init(void);                    // spoor_init + register + walk ->init()
struct Dev  *dev_lookup_by_dc(int dc);          // NULL if absent (tests build only)
struct Dev  *dev_lookup_by_name(const char *);  // NULL if absent (tests build only)
int          dev_count(void);                   // registered, excluding the sentinel (tests build only)

struct Spoor *dev_simple_attach(struct Dev *d, u8 qtype);   // alloc + qid{0,0,qtype}
struct Spoor *dev_simple_open(struct Spoor *c, int omode);  // set COPEN + mode, offset 0
void          dev_simple_close(struct Spoor *c);            // clear COPEN

extern struct Dev *bestiary[];                     // BESTIARY_MAX + 1, NULL-terminated
extern struct Walkqid dev_walk_attrs_unsupported;  // address-compared sentinel
```

`dev_register` gives the Dev its device number (`Dev.devno`, which its Spoors carry unless an
attach gives them one of their own). It does not return errors — every rejection is an
extinction: a NULL Dev, a `dc` collision, a `name` collision, a full
bestiary, a `.wstat_native` slot on a Dev that does not set
`.perm_enforced`, or a partial remote-readiness triple. The last two
are structural gates rather than hygiene checks, and the first of them
is the most interesting line in the file (Mechanism).

**Sixteen of the 53 slots are mandatory; thirty-seven are NULL-permitted.**
The optional set is `stat_native`, `stat_landed` (`stat_native` for fstat, by a Dev that holds writes back), `wstat_native`, `walk_attrs`,
`open_cached`, `fsync`, `fsync_report`, `readdir`, `rename`, `unlink`,
`readlink`, `remote`, `poll`, the remote-readiness triple `poll_snapshot` /
`poll_snapshot_release` / `poll_arm`, and the slots their own sections give:
the five lock slots, `wstat_bind`, `fd_close`, `lock_held`, `held`,
`offer_kind`, `offers`, `read_now`, `write_now`, `content_versioned`, `stored`, `lends`, `again`, `family`, `newest`, `handover` and `unheld` (`dev.vtable_slot_coverage` asserts the sixteen). A NULL slot has a defined meaning per slot, and the
meanings are not uniform: a NULL `poll` (with no triple) means ALWAYS
READY (the POSIX-correct answer for a regular file), while a NULL
`fsync` or `readdir` makes its syscall answer -T_E_OPNOTSUPP, a NULL
`fsync_report` tells a ring FSYNC nothing (vote M32: what a Loom FSYNC whose
Tfsync succeeded is told; called under the 9P client's lock, so it takes only
a leaf lock and never blocks), and a NULL
`stat_native` makes `SYS_FSTAT` answer -T_E_IO. So one absent slot is a
graceful default and another is a hard refusal, and only the header says
which.

**`remote` (2026-10-06, DISTRO 4.6)** answers whether a Spoor belongs to a
session whose transport leaves the machine; a NULL slot means never. The
resolver asks it of every symlink it expands and contains a link whose Dev
answers yes beneath the mount it was reached through ([[sub-kernel-stalk]]).
It is read without a lock, so the answer must be fixed before the Spoor's
session publishes, and it may only narrow a resolution. dev9p is the only Dev
that fills it ([[sub-kernel-ninep-dev9p]]).

**Readiness has two shapes (2026-09-28, #98).** A Dev whose readiness it
can see fills `.poll`, which registers the poller's hook and samples in
one step under the object's lock. A Dev whose readiness lives in a server
fills the triple instead: `poll_snapshot` asks for the readiness now (an
answer the core waits for before it decides, or UNSENT on a shortage --
never an error or a guess), `poll_snapshot_release` ends the core's
interest (after it returns no answer touches the slot, and an unanswered
snapshot has been flushed), and `poll_arm` registers the hook and then
ensures a request the server answers once the file is ready (1, or 0
when a shortage left it uncovered and the core must bound its park). The
core prefers the triple over `.poll`; the contract is in `dev.h` and
[[sub-kernel-poll]], and dev9p is the only Dev that fills it
([[sub-kernel-ninep-dev9p-poll]]). `dev_register` refuses a Dev that
fills some but not all of the three, or fills them beside `.poll`: the
core calls the release and the arm of any Dev whose snapshot slot it
used, so a partial triple would be a NULL call at the first poll of such
a file. Same pattern as the `.wstat_native` gate below.

**Two slots changed their failure contract, and the header now separates
absence from refusal.** `rename` and `unlink` return 0 on success and a
**specific** negative errno on failure — no longer a flat `-1` — because
the handlers forward the value verbatim. An implementation that still
returns `-1` therefore surfaces as the generic sentinel and silently
re-opens the error-loss the change closed, and one that forwards a
*server's* errno must bound it first.

The interesting half is the NULL meaning: an absent slot now answers
`-T_E_OPNOTSUPP` — **distinct from any verdict an implementation can
return.** "This Dev has no such operation" and "the operation ran and
refused" were previously the same value, so a caller could not tell a
missing capability from a denied one. Worth generalizing across the
table: **an optional slot's absence should be inexpressible by its
present implementations**, or the two facts collapse.

## Mechanism

**Registration** appends to a fixed array and maintains the NULL
sentinel after every append. Both lookups are linear scans; at the
current 18 registered Devs that is well inside a cache line's worth of
pointer chasing, and the header records the intent to revisit past the
"cache-line frontier".

**The `.wstat_native` gate.** `dev_register` refuses to boot a Dev that
exposes `.wstat_native` without `.perm_enforced`. The reason is a
closed audit finding (#47): `SYS_WSTAT`'s fd gate is kind-only, so
`perm_wstat_check` — which runs ONLY when `perm_enforced` is set — is
the sole write-authority check on the metadata-mutation path. A Dev
that offered metadata mutation without enforcement would let any handle
holder rewrite mode/uid/gid or a file's times with no identity check at
all. (The slot takes the times as a kernel copy since G12, 2026-10-22, and
answers a `-errno`; a NULL slot makes `SYS_WSTAT` answer EOPNOTSUPP.)
Rather than
document that as a rule for Dev authors, the registration path makes it
un-shippable: the combination fails the boot. **This is the pattern
worth copying** — a vtable-shape constraint whose violation is caught
at registration rather than at the call site that would misuse it.

**Initialization order** is explicit and load-bearing: `spoor_init`
first (the SLUB cache every Dev's attach needs), then `devnone`, then
the trivial leaves, then the directory Devs, then `devsrv` / `devcap` /
`devdev` / `devhw` / `devpci` / `devenv`. Only then does `dev_init`
walk the table calling each `->init()`. The walk re-reads `g_dev_count`
each iteration so a Dev whose `init` registers further Devs (a probe
fanning out to instances) gets those initialized too, while a
watermark ensures each is initialized exactly once. Two more Devs
register outside `dev_init` — `devpipe` from `pipe.c` and `dev9p` from
`dev9p.c` — so the bestiary's final contents are not readable from
`dev_init` alone.

**The simple-leaf helpers** exist because most kernel Devs are one
file: `dev_simple_attach` allocates and stamps a qid of `{path 0,
vers 0, type qtype}`; `dev_simple_open` sets `COPEN`, records the
mode and starts the cursor at 0; `dev_simple_close` clears `COPEN`.
The cursor is Plan 9's `devopen`: every open's caller (stalk's quarry,
the single-hop walk-open, a union member's root) opens a walk clone,
and `spoor_clone` copied the source's offset. Before 2026-11-13 it was
left there: an `openat` from a `/proc` directory a readdir had read
started `status` at the readdir cookie's byte, and a mounted `/ctl/procs`
whose reader had read into it was crossed at that reader's offset (audit
round 29 F1). dev9p and devsrv already started at 0; devenv's open went
through `dev_simple_open` and carried the offset too (only its create
reset it), so this fixes it with the rest. devcap (write-only control
files) and devpipe (streams) do not read by offset, and devnone never
opens. `devproc.open_rewinds` walks from a root whose
offset is a readdir cookie, checks the clone carried it, and requires
the opened `status` to start at 0 and read from its first line.

**`devnone`** is the no-op Dev (`dc='-'`), registered first, and it is
better than it looks. Its documented role is an audit guard — "any
Spoor in production code with `dev == &devnone` is a bug" — and nothing
checks for that. It does not need to: every one of its mandatory ops
returns NULL or -1, so a Spoor that reached `devnone` by mistake fails
every subsequent operation rather than doing something plausible with
the wrong backing. The guard is enforced by being uniformly useless,
which is the correct shape for a sentinel.

**The trivial Devs** (`null.c`, `zero.c`, `full.c`, `random.c`) are the
minimal instances: a single file, no walk, `dev_simple_*` lifecycle,
and read/write semantics that are the entire point. None sets
`.stat_native`, `.seekable` or `.perm_enforced`. A write to
`/dev/full` answers ENOSPC, the cause a full disk gives (EIO until
2026-12-26), so a program can be driven through the words it has for that.

**`dev_walk_attrs_unsupported`** is a distinguished return address for
`walk_attrs`, meaning "this session's backing does not implement the
fused op" — separable from NULL, which means a real first-component
failure. It is address-compared only, never read or freed, and callers
must not `walkqid_free` it. dev9p latches the answer per session, so
the probe costs one RPC ever.

## Data structures

`struct Dev` holds data fields that say what a Dev is, and one function pointer per operation.

The data fields are two identifiers (`dc`, `name`) and two behavioral
flags, and the flags have an instructive history. `perm_enforced`
selects whether the rwx layer runs for Spoors backed by this Dev
(devramfs and dev9p true; the introspection and control Devs false —
visibility without an identity check, gated at the read site instead).
`seekable` gates `SYS_LSEEK`. `seekable` was originally INFERRED from
`.stat_native != NULL`, and the inference broke when two Devs added
`stat_native` purely so `fstat` would work (#957 for devsrv, A-4b for
devproc), silently regressing `lseek` on a stream to succeed against an
unused offset. The explicit flag decouples "can be fstat'd" from "has a
meaningful position" — a worked example of one predicate answering two
questions and needing to be split.

There are more, all statements a Dev makes about itself because
inferring them was unsafe. `may_back_exec` is the allowlist floor under
`MNOEXEC` (#217). `devno_per_walker` (2026-09-21) says this Dev's walk
stamps a `devno` that depends on WHO walks rather than on the instance
walked — `devenv` only. Every other Dev's walk preserves `(dc, devno)`
through `spoor_clone`, and the mount-table shed ([[sub-kernel-territory]])
reasons per device instance on exactly that premise; a Dev that breaks it
is matched on `dc` alone, the conservative direction. A NEW per-walk
stamper that leaves the flag false makes the shed drop live mounts, which
is why the flag is opt-in to the *unsafe* behaviour's accommodation and
the assigners of `devno` are an enumerated set.
`lends(c)` (2026-12-22) is for a Dev whose walk takes something bounded for the new
position, a 9P fid. It answers whether a zero-element walk of `c` would decide nothing
else, so that the resolver may stand on an unopened Spoor's own state where it only
walks on (`spoor_lend`, [[sub-kernel-spoor]]). Only dev9p has it, and says no once the
server has gone. `open_cached` is the one hook that may be given a lent `c` and hold on to
its base; what it holds is the lender. On a no, or without the hook, the resolver clones, which is always right and
costs what the walk costs; devenv must stay out, since its zero-element walk is what
stamps the caller's `devno`.
`again(c, why)`, `family(c)` and `newest(c)` (vote 226, 2026-12-25) are for a Dev whose mounted
tree is served by somebody who can die and come back. `again` gives the root of the session that
serves the same name now, or NULL; it may sleep, and only the crossing of a mount calls it
([[sub-kernel-stalk]]). `family` is one value for all sessions that took each other's place, and
`newest` the `devno` of the last of them; neither sleeps, since the mount table asks them under
`ns_lock` ([[sub-kernel-territory]]). Only dev9p has them. Without `again` a source is never
replaced; a Dev that has it without the other two would let `MNOEXEC` and the shed judge the
first session alone.
`may_back_mapping` says this Dev's files may back a file mapping; every
other Dev's files are refused by both mapping cores with `ENODEV`, after
the exec floor (an executable mapping answers `EPERM` first, Linux's
order) and before the Image cache. It is opt-in, as `may_back_exec` is
(operator vote 113, 2026-11-13; it replaced the opt-out `no_file_mapping`
of 2026-10-28), and only dev9p and devramfs set it. The Image cache keys
pages on (dc, devno, qid.path, qid.vers), holds a Spoor reference past the
mapper and past every close, and serves a later mapper of the same key the
bytes the first mapper's Spoor read. So a Dev whose files keep state per
open or render per reader stays out: devenv's variables have no version and
their Spoor holds an environment, a `/ctl/procs` open file holds a snapshot
page rendered for its reader, a pipe end holds its ring, a `/srv` endpoint
its connection (audit round 30 F1). The slot speaks for a Dev, and dev9p's files are not
all alike: one whose qid carries `QTPOLL` is refused beside it, with the same errno
([[sub-kernel-syscall-dispatch]], `spoor_backs_mapping`). Sharing is a second question, the
per-file slot `content_versioned` (vote 114, round 31 F1): dev9p, which
reaches every userspace server, answers per session from the Larder's L1e
latch; devramfs answers yes; a NULL slot means no, and the file maps
privately, its own Burrow, never cached, freed with its last mapping. `dev_register` refuses a Dev that sets `may_back_exec` without
`may_back_mapping`: an exec image is served from the same cache, and the
phenotype maps executables through the mapping cores. `dev.mapping_is_opt_in`
holds the registered set to exactly dev9p and devramfs, holds that no Dev
outside it answers `content_versioned`, and that devramfs files answer yes.

`stored` (B-3k audit R2K-1, 2026-12-23) answers per file whether its bytes are there to
be read, stored or made up by the kernel: a read of it never makes the caller wait and may end short at a page's or a message's
end. A user's read of such a file goes on until it has all it asked for or gets
nothing ([[sub-kernel-syscall-dispatch]]). NULL means no: the read is one question.
devramfs answers yes; dev9p yes for a plain file of a session that versions content, no
for a directory, a `QTPOLL` file and every file of a server that streams (netd, ptyfs).
It is not `seekable` by another name: every dev9p file is that, a terminal among them.
`/dev/zero`, `full`, `random` and `urandom` answer yes, in [[sub-kernel-devdev]] and as
Devs of their own (`dev_all_stored`); `dev.mapping_is_opt_in` holds that nobody else does.

`whole_messages` (2026-12-22) says that a write to this Dev's files is one message and a
read returns bytes of one, so a call's length is part of its meaning. The syscall layer
shortens a byte stream's call when it has no kernel buffer; on such a file it answers
`-T_E_NOMEM` instead and moves nothing. Its value is the largest message in bytes, and a longer
read is staged as one of that size. Opt-in, and only [[sub-kernel-hypha]] sets it
(`hypha.whole_messages_is_opt_in`). `dev_register` refuses it beside `seekable`, which is
what lets the positioned calls shorten without asking. The Dev's largest message must be
under `SYS_RW_MAX`, the most one step of a call moves: a longer write arrives as a first
step of that size and must be refused.

`read_now` and `write_now` (2026-12-22) are `read` and `write` for a handle that does not wait:
`-T_E_AGAIN` where the others sleep. A Dev that has them keeps "do not wait" for each handle
([[sub-kernel-handle]], `nowait[]`) and never reads `CNONBLOCK`, because processes that share one
of its files need not trust each other. The syscall layer chooses the pair (`rw_file_read_at`,
`rw_file_write`). `dev_register` refuses one without the other. Only the hypha has them.

`bestiary[]` is `BESTIARY_MAX + 1` (33) pointers with a NULL sentinel
at `dev_count`. `g_dev_count` and `g_dev_init_done` are plain statics.

`heard` says the caller hands `fd_close`'s answer to a program; a loss nobody will hear is the close's own to report. `Dev.fd_close` runs once: nothing publishes a Spoor whose count has reached zero, so it
runs again only when a lock call finds the close passed it (B-3h audit round 4).

## Concurrency

None, by construction. The bestiary is mutated only during `dev_init`
and the two out-of-band registrations, all before secondaries come up
and before any EL0 code runs; afterward it is read-only and the lookups
need no lock. `dev_init` extincts on re-entry.

This is worth stating explicitly rather than leaving as an absence: the
registry is the one piece of Dev infrastructure that is genuinely
single-threaded, and a future dynamic-Dev path (hot-plug, a driver
registering at runtime) would need a lock that does not exist today and
would invalidate every lockless reader of `bestiary[]` (`format_devices`'
walk; the `dev_lookup_*` helpers are compiled only with the tests).

## Invariants enforced

No section-28 invariant is enforced here directly. The Dev layer is the
interface across which other layers' invariants are stated:
[[inv-i28]]'s per-component X-search runs in the resolver against
`stat_native` results this vtable supplies, and [[inv-i5]]'s
non-transferability is a property of handle kinds rather than of Devs.

The one enforcement that lives here is the `.wstat_native` /
`.perm_enforced` coupling described in Mechanism — an
[[inv-i22]]-adjacent structural gate that keeps the identity axis from
being bypassable by a Dev that simply never opted in.

## Error paths

Two disciplines, split by who is at fault:

- **Registration is all-extinction.** Every rejection is a programming
  error discoverable at boot, and a silently-skipped Dev would produce
  a namespace missing a component with no diagnostic.
- **Operations return NULL / -1.** `dev_lookup_*` return NULL for an
  absent Dev; the trivial Devs' unsupported ops return -1 or NULL;
  `devnone` returns failure from everything.
- **A failed walk may say why.** `walk` and `walk_attrs` answer NULL with no errno,
  which reads as "no such name". A Dev with another reason records it with
  `dev_walk_failed(-errno)` just before the NULL, in `Thread.walk_errno`. A caller that
  reports errnos goes through `dev_walk` or `dev_walk_attrs`, which clear the slot,
  call the vtable and hand the reason through `*why` (0: a plain miss), ahead of any
  cleanup that could walk again. Per thread rather than an out-param on the vtable:
  dev9p has many reasons and every other Dev one, no memory, which is recorded where the
  memory is asked for (`walkqid_alloc`, and the private structs of /cap's
  leaves and /srv's services), so a new Dev need not think of it. `spoor_clone` records
  nothing: `open_cached` clones too, and a reason there would end an open that the walk
  can still do; the resolver's own clones say `ENOMEM` themselves. A value the Dev
  passes is bounded by `stalk_err_code`: `-1` and anything outside `[-4095,-2]` read
  `T_E_IO`. ERRORS.md ER-2. `open_cached` uses the same slot: a NULL after
  `dev_walk_failed` with EINTR fails the open, with another reason the resolver goes on name by
  name, and a NULL without one takes the normal path ([[sub-kernel-stalk]]). `lock_sync` has three
  ways: RELEASE for an unlock and a close, TAKE, which may be refused, and ACQUIRE.

`dev_simple_attach` propagates a `spoor_alloc` NULL. The helpers are
NULL-safe in their Spoor argument.

## Performance

Both lookups are O(registered). Registration is O(registered) for the
collision scan, done 18 times at boot. `dev_init`'s banner walks the
table once to print the names.

## Prosecution

- **The mandatory-slot set must stay complete on every registered
  Dev.** `dev.vtable_slot_coverage` walks the whole bestiary asserting
  all 16 non-optional pointers are non-NULL, plus a non-empty name as a
  zero-init guard. This is the structural check that makes the
  "NULL-permitted" comments trustworthy: exactly the nine documented
  slots may be absent.
- **A Dev's `walk` must honor the reuse-`nc` contract** if its Spoors
  are ever user-walkable. `sys_walk_open_handler` rejects a Dev whose
  walk returns a Spoor other than the `nc` it was handed, because the
  handler opens `nc` and installs `nc` in the handle table — a
  self-cloning walk would open the unwalked Spoor and leak the walked
  one. Every mounted Dev learned this the same way (#57a): a walk that
  ignores `nc` is unreachable through the resolver.
- **A Dev holding refcounted state in `aux` must not return a partial
  Walkqid without normalizing it.** `sys_walk_open_handler`'s
  partial-walk exit clunks the clone with `aux` still shallow-shared
  from the source, which runs the close hook against the SOURCE's
  state. Every Dev that can reach that exit today is safe — six use
  `aux` nowhere at all, devctl's close only clears `COPEN`, devsrv
  refuses a non-registry source AND normalizes `nc->aux = NULL` on
  entry with the rationale written down, and dev9p returns NULL rather
  than a partial. But the constraint is unwritten and untested, and
  devsrv is the existence proof that a Dev CAN hold a refcounted
  connection in `aux` (task #75).
- **`dc` and `name` uniqueness is the registry's whole identity
  story.** A Spoor caches `dc` for dispatch, and the mount table keys
  on `(dc, devno, qid.path)`, so a duplicate `dc` would alias two Devs'
  namespaces in the mount table. The boot-time extinction is the only
  thing preventing it.

Covered by `dev.boot_registration_smoke`, `dev.vtable_slot_coverage`,
`dev.lookup_unknown`, `dev.devnone_ops_smoke`.

## Seams

- **The bestiary has no dynamic-registration path.** `dev_init`'s loop
  supports a Dev registering others from its `init`, but nothing
  supports registration after boot, and the lockless lookups assume it
  never happens.
- **`.reset` and `.power` are unused.** Both are mandatory slots that
  every Dev implements as a no-op, carried from the Plan 9 ARM-laptop
  heritage for runtime power management that does not exist.

## Caveats

- **A Dev that a namespace fd can carry owes a `.stat_native`.** A
  NULL slot makes `SYS_FSTAT` answer -T_E_IO, and clang treats any
  fstat failure on fds 0/1/2 other than EBADF as fatal, which silently
  killed every concurrent `make -j4` job until #96/#97 gave devcons
  and devnotes the slot. A closed descriptor answers EBADF since
  2026-10-20, the one failure clang's standard-fd fixup repairs. The
  `dev.h` contract names the Devs that still leave the slot NULL:
  devcap (the `/cap` leaves) and the leaves reached only by a direct
  attach (devnull, devzero, devfull, devrandom). The next author of a
  leaf Dev is the audience positioned to repeat the bug.
- **The coverage test's Dev-count assertion is a very loose lower
  bound.** `dev.vtable_slot_coverage` ends with `devs_checked >= 8`,
  and its comment enumerates the eight Devs of P4-A through P4-E. Ten
  more have landed since. The per-Dev slot assertions above it are
  strong; the count assertion beneath them is nearly vacuous — it would
  pass with ten Devs missing from the table.
- **`BESTIARY_MAX` headroom is stated against a stale estimate.** The
  cap is 32, described as "generous for v1.0's expected 7-12 devs". The
  real count is 18. Still comfortable, but the margin is half what the
  comment implies, and a Dev whose `init` fans out to per-instance
  registrations would consume it in a way nobody has budgeted.
- **`dev_init`'s comment describes a console routing that does not
  exist.** It registers cons first "so the boot banner could route
  through it; not yet, but the slot is reserved". The banner still goes
  direct to the UART.
- **The header now declares two Dev-identity query helpers, owned by
  [[sub-kernel-devdev]].** `devdev_fd_devclass` gives the effective `dc` of a
  devdev-backed Spoor for `SYS_FD_DEVCLASS` (only the `/dev/cons` leaf answers
  `'c'`), and `spoor_is_console` decides console identity by the unforgeable
  `Dev` pointer rather than a forgeable qid bit. Their semantics live in the
  devdev dossier; they sit in this shared header — alongside the `extern struct
  Dev devcons` the console door now needs — because callers outside devdev use
  them. They are the runtime form of what the registry already asserts
  structurally: a Dev's identity is its `dc` and its pointer, and neither is a
  bit a 9P server can set.

## Provenance

(generated -- incoming `touched` backlinks, newest first; never hand-written)
