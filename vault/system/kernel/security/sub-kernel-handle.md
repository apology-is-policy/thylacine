---
id: sub-kernel-handle
type: sub
parent: moc-kernel-security
title: "The handle table — per-Proc references and their rights"
code:
  - kernel/handle.c
  - kernel/include/thylacine/handle.h
audit: hard
guarded-by: []
validated-by: [prose, gate-smp]
locks: []
abis: []
design: ["docs/ARCHITECTURE.md section 18", "specs/handles.tla", "specs/handle_slots.tla"]
created: 2026-08-02
updated: 2026-12-26
---
## A take's sync across the table (B-3h3, 2026-11-02)

`handle_lock_sync_file` now answers an int, with a new `DEV_LOCK_SYNC_ACQUIRE`:
before a take, every open of the file in the table leaves its snapshot
([[sub-kernel-ninep-dev9p]]). The walk stops at the first refusal, with one
exception: a peer answering ESTALE keeps its snapshot, because it can no longer
reach the file (a loose cached open of a file renamed since), and the take through
the descriptor that can reach it stands. A release still lands what it can.

## Descriptor counts and the last close (B-3h audit round 3, 2026-11-02)

`handle_fd_count` bumps `Spoor.fd_refs` where a slot comes to name a Spoor:
`handle_fill_locked`, which every install, dup and copy goes through, a spawn's files and a
claim included, and
`handle_replace_hooked`, which swaps a live slot. `handle_get`'s snapshot is no slot
and does not count. `handle_fd_left` is the path out of a slot: `lock_owners_on_close`, then
`handle_fd_drop`, then the release, reporting `fd_close`'s error before the
release's. `handle_fd_drop`, on the slot that takes the count to zero, lands every
staged write the table can reach if `Dev.lock_held` says a lock is held, and runs
`Dev.fd_close` on the closing thread. The sync sits after the decrement, so of two
racing closes the one that sees the count reach zero does it. The teardown runs
`handle_fd_drop` and the release per slot, and `fd_close` on each owner entry
before its clunk. Leg: `filelock.last_descriptor_closes`.

A caller tells `fd_close` whether it hands the answer to a program (`heard`). Only
`handle_close_report`, which is close(2)'s, does. A teardown, a replace, a dup2's victim,
and `handle_close` do not, so a last close reports its own
loss on those paths ([[sub-kernel-ninep-dev9p]]).

## The Proc lock owners (B-3h2, 2026-10-29)

The handle table now also holds the Proc owner of `SYS_FILE_LOCK_PROC` locks
([[sub-kernel-filelock]], ARCH 9.6.11, votes 34-35). POSIX gives a process's
locks to its descriptor table. Linux drops them at any close of the file by
that table, threads share them, a fork does not inherit them, and exec keeps
them. Here the per-Proc HandleTable plays that table. `lockowners[]`
(`struct lock_owner_ent`, 16 bytes, at most `PROC_LOCK_OWNER_MAX` 128) keeps
one entry per locked file: a minted Spoor naming that file through its own
fid, a `users` count, `granted` and `dead`. `t->lock` covers the entries, as
it covers the slots and `cloexec`. The table lives here, not in proc.c,
because the handle table already has the right lifetime and sharing.

- `handle_lock_owner_get(p, c, mint, &owner)` first has `c` learn its file's
  identity (`Dev.lock_ident`, which can answer ESTALE). It then adopts the
  entry naming `c`'s file, or mints one outside the lock and inserts it. A
  peer's mint of the same file wins, and a full table answers ENOLCK. The
  caller holds a reference and a `users` count across its RPC.
- `handle_lock_owner_put(p, owner, granted)` drops them. An entry whose users
  reach 0 is removed if it never held a lock (a refused take spends no slot)
  or if it was retired.
- `handle_lock_owner_retire` marks an entry `dead`. Its fid answered ESTALE:
  Stratum kills an unlinked file's fids and hands the lowest freed inode
  number to the next create, so the entry's number may now name another
  file. A dead entry is never found again.
- `lock_sync_table` walks slot by slot: a cached open minted after the walk passed
  its slot and before a take's grant keeps its snapshot under the lock (ARCH 9.6.11).
  An open that was there before is met whatever number it has meanwhile. A walk
  stands in the table's `walks` list while it is at work, and a dup or a move that
  gives an open of the walk's file a number behind it (`lock_walks_note_locked`)
  sends it back to that number: the old one may be gone before the walk gets there,
  and the open's staged writes would then miss the unlock (B-3k audit K-F5). Only
  where the walk has still to come to the old number, counted from where it is to go
  back to if it is: an open whose number it has passed was flushed there, and a
  program that goes on duplicating it cannot keep the walk at work (R2K-5). Each
  return yields the CPU, for a program that keeps moving its open keeps its own walk
  going. `filelock.walk_meets_an_open_that_moves`,
  `filelock.walk_goes_back_for_what_it_missed`.
  A take's (`handle_lock_sync_file` with `DEV_LOCK_SYNC_TAKE`) stops at a flush
  a caught note cancelled and answers `-T_E_INTR` with the call's mark still set,
  since one more answered RPC would clear it, and at a run that the server has no room for
  (`-T_E_NOLCK`); an unlock and the close paths walk to
  the end ([[sub-kernel-filelock]]).
- `lock_owners_on_close` runs after a descriptor leaves the table and before
  its object is released, from `handle_close`'s report path,
  `handle_replace` and `handle_dup_to`. A navigation-only descriptor is no open
  of the file, and its close skips all of this. If an entry names the closed file
  (by number, then confirmed by the closed Spoor's identity; a descriptor that
  cannot learn its identity, a dead file's included, shows no entry), it lands every staged write of that file the
  table can reach (`lock_sync_table`). It then sends the whole-file unlock
  through the entry, waits for it, and removes the entry unless a lock call
  is using it.
- The teardown syncs every entry's file, releases the slots, then clunks the
  entries. A last close that cannot wait hands its run to a closer, and the
  owner's clunk must not overtake it.
- An rfork child's table starts with no entries.

The entries are part of the table's header, which an assert keeps within one page.

## The table's life

A table has a reference count since 2026-12-22: one for its Proc, one for each offer it made.
`handle_table_free` closes every slot, which ends every offer, frees the blocks and their
directory, and drops the Proc's reference. A process that is just then claiming or dropping one
of those offers settles the count under the table lock and drops the last. What it finds is the
header alone. `handle_table_put` is the only place that frees that, and it extincts when the
first block is still there: the Proc's own teardown has not run.

## The held count (B-4, 2026-12-22)

A Proc pays for the memory of the files that its slots or its own waiting offers name:
`Dev.held`, today a waterhole's size ([[sub-kernel-waterhole]]) and the queue
each hypha end reads from ([[sub-kernel-hypha]]), and for any Dev's Spoor what the open of a union
keeps for its listings (`union_snap.pages`, [[sub-kernel-spoor]]). `obj_held_pages` adds the two,
and is asked again at the last close, so neither may change while a slot names the file.
`HandleTable.held_pages` is the sum, under
the table lock, each file once however many slots and offers name it. It sits here and not on the
[[sub-kernel-addrspace]] because exec replaces that and keeps the table. The bound is
`proc_held_limit`: 128 MiB or the Proc's `page_budget` if that is smaller, none for the
system principal.

- **In.** `handle_alloc` and `handle_replace_hooked` charge before the slot names the file and
  answer `-T_E_NOMEM` or -1 with nothing changed. `handle_install_reserved_files` installs a
  group in one hold, or none of it; `handle_install_reserved_file` is an open's own, whose
  number was reserved before the file was asked for and whose file may be a union.
  `handle_install_reserved` cannot fail, so a counted file extincts there. A dup charges nothing: its source names the file already. The fork copy
  takes the parent's count without asking, since the child has the parent's limit and files:
  less what the parent is still releasing, and less the holes, whose files (a `/srv` handle,
  counted when it is a union's) the child does not get.
- **Out.** The slot that was the last to name a file takes its pages along to
  `handle_fd_left`, which gives them back after the release. The count can run high for a
  moment and never low. `held_loose` is what no slot names, being released or being made, so
  that a fork taken meanwhile leaves it out.
- **Before the memory.** `handle_held_reserve` takes the room before a waterhole's pages are
  allocated; `handle_install_reserved_files` takes it over (`paid`), or `handle_held_unreserve`
  gives it back. `handle_held_give` is for a file that is open and has none yet: only while
  every descriptor of it is a slot of this table, for nobody else would have been counted
  ([[sub-kernel-waterhole]]). It walks the table once, joins the slots into a ring and is the
  one change of what a file holds. `handle_table_free` gives its pages back slot by slot, as closes do.
- **A child at birth.** `handle_table_endow` judges a spawn's files against the child's own
  identity and budget and installs them, in one hold of both tables, inside `rfork_internal`:
  the refusal is the spawn's answer and not an exit status, and from the first look at a file
  to its slot in the child nothing waits.
- **Offers.** `HandleTable.offered` has one record for each file that the table's own waiting
  offers name ([[sub-kernel-mycelium]]). While a slot names the file as well, the slot pays;
  when the last one goes (`held_leave_locked`) the pages move to `held_loose` and the record
  says so, and a slot that comes to name the file (`ring_join_locked`) takes them back. The
  same step ends the offers that the table made ON the file, if it is an end: in the hold that
  vacates the slot, so no peer thread can offer in between.
- **A claim's group.** `handle_install_group_locked` takes the lowest free numbers, charges and
  installs up to 256 files in one walk of the table, all or none, under the caller's hold.
  With no room short of a new block it installs nothing and answers `-T_E_AGAIN`; the caller
  drops its locks, calls `handle_group_grow`, and starts over ([[sub-kernel-mycelium]]).
- **What is not counted.** Nothing. No reference that is neither a slot nor an offer keeps the
  memory, because `fd_close` frees it.

**The claim beside the count (MM-2, 2026-12-24).** A counted file is also a claim on the Proc's
account, and so is a DMA buffer ([[sub-kernel-retention]]); `slot_retainee` says for both what a
slot keeps. A buffer has one for each slot, a file one for the table, as it has one place in the
count.

- **In.** A call takes a claim before the table lock, for that allocates, and learns under the lock
  whether the table names the file already. If it does, the call's claim is spare. It is named in
  that same hold (`claim_spare_locked`), because a sibling may close the file once the lock drops,
  and settled after. A refusal gives back every claim the call took. A claim past a limit of the
  account, or of one above it, fails the call as want of memory does.
  An install that must not fail refuses an object with memory (`handle_install_reserved` stops the
  machine), unless its caller has paid: `handle_claim` before its locks, `handle_install_claimed`
  under them, `handle_unclaim` if it does not come to that ([[sub-kernel-allowance]]).
  `handle_unclaim` reads the object to name its claim, so it is for a caller that still holds it.
- **Out.** `slot_left` is the one way, for a close, a replacement and the table's own end: the claim
  is named, the file closed, the table's offers there ended, the reference dropped, the pages given
  back, the claim settled. Named after the close it would find nothing, since a waterhole's memory
  goes with its last descriptor.
- **`HandleTable.account`** is the account that the table's claims are on, written once with the
  first of them. NULL means that there is none, so a child whose birth was refused settles nothing
  when its table is freed. Whoever releases an offer of the table's reads it without the lock,
  perhaps after the Proc has gone.
- **A child's table** gets its claims in `table_claim`, once both table locks are dropped and before
  anybody can reach the child: one for each ring, whose slots it marks in `HandleBlock.seen` as it
  goes. For want of memory it takes back what it took, and the birth fails.

**The rings.** The slots that name one counted file form a ring (`Handle.next`, `prev`, two
16-bit links beside a 32-bit magic, so a slot stays 24 bytes). A slot alone in its ring is the
last that pays. Dup, dup-over, close and the fork copy take constant time each; the copy
carries the links over as they are, because the same numbers name the same objects. Only an
install of a file that somebody names already walks the table to find its ring
(`held_in_locked`). A newly made file has no descriptor anywhere (`fd_refs` is 0) and needs
no walk: a slot's count is dropped after the slot is vacated, never before.

## Native descriptor mutation (October11)

`handle_dup_to_checked` returns EBADF/EINVAL/EACCES while preserving the old
helper's one-lock acquire/install/unlock/release order. `handle_dup_to` retains
its flat-error wrapper for existing callers. Source rights and alias predicate
are unchanged; prohibited aliases leave occupied targets and flags intact.
Native 130 (HANDLE_FLAGS_SET; codex/astra 129) uses the existing locked
live-slot flag setter; 131 (HANDLE_DUP_TO; codex/astra 130) uses the checked
replacement core. Both are caller-local. See `docs/NATIVE-DESCRIPTOR-OPERATIONS-REVIEW.md`
for concurrency/refcount witnesses and qualification limits.

## A descriptor that changes its number (B-3k, operator vote 219)

`handle_move_to` (HANDLE_DUP_TO with `SYS_HANDLE_MOVE`; refused together with
`SYS_HANDLE_DUP_LOWEST`) is the same core with the source slot vacated in the
same hold of the table lock (`handle_to_checked`, `move`). At no moment do two
slots name the object, and at none does neither.

- **The alias gate is not asked**, because it forbids a SECOND handle and a move
  makes none. So the kinds a dup refuses (a `/srv` listener or connection) can be
  moved, which is what the call is for: `connect` and `bind` of a Unix socket
  replace what stands at the number `socket` gave.
- **Nothing is acquired.** The object's reference count, its count of
  descriptors (`fd_refs`), its rights and the table's live count stand; only an
  occupant of the target number is closed, outside the lock.
- Close-on-exec comes from the argument, and the vacated number is clean, as
  after a close (`handle_vacate_locked`, which both use).
- A peer thread already at work on the object goes on: it holds the reference
  its `handle_get` took.
- Refusals as the dup's (EBADF, EINVAL for the same number, EBUSY for a
  reserved one), less EACCES; a refusal leaves both numbers as they were.

Witness: `handles.move`.

## Replacing only what is meant (operator vote 234)

`SYS_HANDLE_EXPECT` on HANDLE_DUP_TO's exact form, with or without `SYS_HANDLE_MOVE`, names the file
that the caller expects at the target: the `devno` and `qid_path` that SYS_FSTAT told
(`handle_replace_expected`, `struct file_ident`). `slot_is_file_locked` compares them with the Spoor in
the target slot in the same hold of the table lock that replaces it. Before, a caller could only look
(`fstat`) and then move, and a peer thread that closed the number in between had its next file closed instead.

- A target that is free, reserved, in a block that was never made, no Spoor, or another file is -T_E_STALE. The
  source is looked at first (EBADF), and a refusal changes nothing, makes no block and takes no reference.
- What is compared is what SYS_FSTAT tells, and that marks the console's path (`CONS_STAT_QID_FLAG`): the look adds
  the mark for a Spoor that `spoor_is_console` knows by its Dev, never by a server's bit. Two targets are always
  -T_E_STALE: a /srv listener, whose stat SYS_FSTAT makes up without a Spoor, and the root of a 9P session, whose
  Spoor holds path 0 while SYS_FSTAT asks the server.
- It is the FILE that is compared, not the open of it: two opens of one file, or two dups, are one to this question. The
  accepted end of a `/srv` connection has no path of its own (`qid.path` 0), so it cannot be told from its like; a
  hypha's end can, which is what Pouch's Unix sockets need.
- A `/srv` listener is no Spoor and is never the file that was meant.

Witnesses: `handles.expect`; the host tests `test-handle-target-ownership.py` (the core, over the real body) and
`test-native-descriptor-ops.py` (the handler), whose planted faults drop each half of the comparison.

## A full table answers EMFILE (December 10, operator vote M75)

Every installer answers -T_E_MFILE when the Proc is at its limit and has no free
number: `handle_alloc`, `handle_alloc_cloexec`, `handle_reserve` and `handle_dup`
(whose other refusals stay -1), as `handle_dup_common` already did. Since the table
grows, each also answers -T_E_NOMEM when the block it needs cannot be had. -1 is left
for what only a kernel caller's bug reaches, an invalid kind or rights;
`handle_reserve` answers -T_E_INVAL for a `from` outside the limit. Every syscall that
installs passes the installer's value up, so a full table is EMFILE wherever it is met. Before, the cores
answered it site by site: the flat -1 (EIO at the boundary), ENOMEM (the
walk-open, the walk-create and the pty watch: the #80 seam), or EMFILE.
`allowance_handle_alloc` keeps a revoke's -1 apart from the table's EMFILE
([[sub-kernel-allowance]]). The witnesses are
`handles.full_table_answers_emfile` (every installer, the pipe and console
cores, and a control with one slot freed), `stalk.open_full_table_is_emfile`,
`allowance.handle_alloc_full_is_not_revoked`, and the full-table legs of four
older tests (`handles.full_table_oom`, the burrow dup rollback, the pipe's one
free number, the pty watch), which pinned the old answers.

## Lowest-free dup and the status word (B-3b, October 15)

`handle_dup_common` now answers each refusal's reason, decided under the
table lock that decided it: -T_E_BADF (no live source), -T_E_INVAL (`min_idx`
out of range), -T_E_ACCES (a kind or rights the alias rules refuse),
-T_E_MFILE (nothing free at or above `min_idx`). The source is tested before
the minimum, so a closed source is EBADF whatever the minimum (Linux's fcntl
looks the descriptor up first). `handle_dup_posix_checked` is that core with
rights inherited; `handle_dup` and `handle_dup_posix` keep their -1 wrappers
(`handle_dup` answers -T_E_MFILE for a full table: the next section).
The object's reference is taken only once there is a number for it, so no refusal has
one to give back (`handles.dup_lowest` watches a pipe Spoor's refcount across an EMFILE). HANDLE_DUP_TO's
DUP_LOWEST flag is this call with the target as the floor.

`handle_get_status(p, h, &st)` reads the cloexec bit, the Spoor's open-time
omode (unmasked: access mode, OTRUNC, OAPPEND) and whether its calls wait
(`nonblock_locked`) in ONE lock hold,
so F_GETFD and F_GETFL describe the same occupant of the slot; a non-Spoor
reports omode 0 and blocking, but for a `/srv` listener (below). HANDLE_FLAGS_GET packs it (access mode at bits
8-9, NONBLOCK bit 10, APPEND bit 11); the Linux phenotype's F_GETFL reads it
too and now reports O_APPEND. `handles.status_word` drives the word through
the handler with each field at its own bit.

## Purpose

Every kernel object a Proc can name — a Burrow, a Spoor, an MMIO window, a
Loom ring, a claimed PCI function — is reached through a **handle**: a slot
in the Proc's own table, carrying the object pointer, its kind,
and a rights bitmask. The handle index is what userspace calls a file
descriptor.

The table is the answer to "what may this Proc name at all", and the rights
word is the answer to "and what may it do with this particular reference".

## Contract

`handle_alloc(p, kind, rights, obj)` installs a reference and returns its
index, the lowest free one, or a negative errno. The caller must **already** have
accounted for one reference on `obj` (the `burrow_create_anon`-consumed-reference
convention); `handle_close` releases it.

**A call that can take a new number holds no spinlock.** It may have to allocate a
block, and that may wait for a reclaim. `refuse_under_lock` extincts at the entry of
every such call, whether or not the table has room, so a caller that breaks the rule
fails on its first run and not on the day the table is full. A caller that has to
publish under a lock of its own takes the number first (`handle_reserve`), looks at its
own refusal again under the lock, and fills the number there (`handle_install_reserved`)
or returns it: `allowance_handle_alloc` and `devsrv_post_listener`.

`handle_close_report(p, h, &close_rc)` is `handle_close` that also returns
what the object's last close reported: for a Spoor, its Dev close hook's
result (0 or negative, [[sub-kernel-dev]]); 0 for every other kind. Only
`SYS_CLOSE` asks, to map a negative to `EIO` with the fd already gone
(2026-10-07, ARCH section 21.11); `handle_close` and its other callers keep
the 0 / -1 contract.
`handle_close_obj(p, h, kind, obj)` is `handle_close` that acts only while slot
`h` still names `(kind, obj)`, decided in the same lock hold as the vacate, and
answers `-1` with the slot untouched otherwise. It is for an unwind that runs
after its descriptor was published: a sibling thread may have closed the number
and been handed it back for another file in between. Pointer equality is
identity only while the caller holds its **own** reference on `obj`; without
one, `obj` can be freed and a new object installed at `h` from the same address.

`handle_get(p, h, out)` returns a **by-value snapshot** with the object's
refcount already bumped; `handle_put` drops that borrowed reference. The
pairing is mandatory — see Concurrency.

`handle_set_nonblock(p, h, on)` and `handle_get_status_flags(p, h, &omode,
&nonblock)` (#91-follow, `34ff46df`, 2026-08-27): O_NONBLOCK is a per-OPEN-FILE
status flag — CNONBLOCK on the Spoor, so a dup alias and a fork copy share it —
where FD_CLOEXEC is per fd (the cloexec bitmap). The set is atomic
(`spoor_flag_set`/`clear`), because the flag word is written from several lock
domains (fork shares the Spoor across tables; CDEBUGOWNER is written under
`g_proc_table_lock`); the table lock pins the slot's Spoor for the mutation's
lifetime and serializes nothing. A non-Spoor handle is a no-op success, as
Linux permits F_SETFL on any fd. `get_status_flags` reports the access mode
(`s->mode & 3`) and the CNONBLOCK bit.

**A `/srv` listener is no Spoor and keeps the flag with its post** (vote 222,
2026-12-25; [[sub-kernel-devsrv]]). `listener_hold_locked` takes a hold on the listener's
registry under the table lock; the flag is read or written after that lock is given back,
under the registry's own, so the two never nest. It reports ORDWR, as a socket does.

**A file whose Dev has `read_now` keeps it for each handle instead** (a hypha's end; operator
vote 17, 2026-12-22, [[dec-2026-12-22-b4-confinement]]). Its holders can be processes that need
not trust each other, and with one flag for the open file the process that handed an end over
could make the claimer's read wait for ever. The bit is `HandleBlock.nowait[]`, beside the
close-on-exec bitmap and under the same lock; it is clear for every other file. `dup`,
`handle_dup_to` and the fork copy take the source's bit, because the copies are the same
holder's or start as its were. A spawn's files, a claimed group, an accepted or opened file and
a swap (`handle_replace_hooked`) start clear. `handle_get_nowait` answers the bit in the hold
that takes the snapshot, so it is the flag of the handle that was read. Tests:
`sys_hypha.each_holder_waits_or_not`, `no_call_waits_when_told`,
`mycelium.a_claimed_end_is_its_holders`.

Which reads honour CNONBLOCK is each
Dev's business: devpipe and devsrv do; dev9p does not, so a `/net` socket's
mode lives at netd, which the vivarium sets with netd's `nonblock` verb
([[sub-kernel-vivarium]], NP-5c).

`handle_table_copy_into_hooked(dst, src, under_src_lock, arg)` (`4e694e5f`,
2026-09-02): the fork copy with a hook run inside the SOURCE lock hold, after
every slot is copied and before either lock drops. State that lives beside the
table but is keyed by its indices (the vivarium's socket table) can only be
snapshotted consistently with it there: the source lock is what stops a peer
thread closing fd N and opening a different object at N between the two
copies. The hook may take leaf locks (handle -> socktab nests) and must neither
sleep nor allocate. It answers the number of handles copied, or -T_E_NOMEM when a block
for the child cannot be had, before anything is copied. `handle_table_copy_into` is the
hooked copy with no hook, for the tests; fork calls `handle_table_copy_into_hooked`.

`handle_snapshot_spoor(out, sp)` (NP-5, 2026-09-29) builds the same snapshot
for a Spoor held **outside** any table — KOBJ_SPOOR, RIGHT_READ, its own
reference taken — so a consumer of snapshots takes it unchanged and
`handle_put` releases it. The only caller is the poll core's pre-resolved path
([[sub-kernel-poll]]), which polls the vivarium's cached socket readiness
Spoors this way; it grants nothing a table lookup would not, because the
caller already holds the Spoor and the snapshot carries only the read right a
poll needs.

`handle_dup(p, h, new_rights)` installs a second reference to the same
object with `new_rights ⊆ parent->rights`.

**Four duplication primitives, and they are not conveniences over each
other.** Two axes decide which one a caller needs — where the source comes
from, and whether the destination may already be occupied:

| | source | destination |
|---|---|---|
| `handle_dup_posix` (tests build only; production reserves then `handle_dup_into_reserved`) | a slot | first free ≥ `min_idx`; the index is an **output** |
| `handle_replace` (tests build only; connect calls `handle_replace_hooked`) | a caller-held object | a fixed index that must be **live** and still name the caller's `expect`; outgoing released |
| `handle_table_copy_into` (tests build only; fork calls `_hooked`) | a slot in **another** table | the same fixed index, which must be free |
| `handle_dup_to` | a slot | a fixed index, free **or** live; outgoing released if live |

`min_idx` is why `handle_dup_posix` (the tests' one-call form) and its
production path -- `handle_reserve(p, min_fd)` then `handle_dup_into_reserved`,
which `VIV_FCNTL_DUPFD` runs -- exist rather than being folded into
`handle_dup`: a shell's `savefd()` asks for the lowest free descriptor **at
or above 10**, precisely to move its bookkeeping out of the low range where
a user redirection could collide with it. Returning the first free slot
regardless would hand back fd 3 and break the guarantee the call was made
to obtain — silently, and only under a redirection.

The two are also kept separate rather than folded behind a sentinel because
zero rights already means `RIGHT_NONE` and would have to mean its opposite
here — `handle_dup` **reduces** rights (the capability surface),
`handle_dup_posix` carries them **verbatim** (POSIX: the new descriptor has
the same access, and I-6 is satisfied by non-increasing).

`handle_close_on_exec(p)` closes every flagged handle. It runs **after
exec's commit point**, for two reasons pulling the same way: the closes may
**sleep** (a Spoor's Dev close hook sends a 9P `Tclunk`), so it cannot run
under any lock; and a failed exec must leave the process unchanged, so it
must not run before the last thing that can fail. Linux places its
equivalent after its own point of no return for the second reason.

Four kinds of rejection are structural rather than incidental: a
non-transferable kind cannot be duplicated; rights can only narrow; empty
or out-of-range rights are refused; and an out-of-enum kind extincts (the
compile-time assert defends the build, the `default:` arm defends against
memory corruption at runtime).

### Releasing an owner, not merely a reference

A handle that names a PRIVATE Loom carries an obligation ordinary kinds do not:
its object must learn that its last *handle* is gone, separately from its
refcount reaching zero, because the retirement it then schedules has to be
latched before the reference drops. `handle_release_owner(kind, obj)` wraps
`handle_release_obj` for that: for `KOBJ_LOOM` it calls `loom_handle_closed`
first, then releases.

IT IS AT FOUR OF THE FIVE RELEASE SITES, and the one it leaves alone
is the interesting part. `handle_table_free`, `handle_close`, `handle_replace_hooked`
and `handle_dup_to` each destroy a handle, so each may be destroying the last
one. `handle_put` does not: it returns a BORROWED reference while the handle
still exists, so latching there would mark a live ring closing on a mere borrow.
The discriminator is "did a handle cease to exist", never "was a
reference dropped" -- those differ, and only the first may latch.

`handle_private_exec_latch(p)` is the exec-time half, and it runs **before**
exec's commit point rather than after, which is the opposite of
`handle_close_on_exec` above and for a reason that does not contradict it. The
latch is infallible and leaf-only -- it takes no lock that can sleep and cannot
fail -- because the image swap it precedes cannot be unwound; whereas the actual
descriptor removal and waiter wake stay in `handle_close_on_exec`, after the
commit point, where sleeping is allowed. So the two halves sit on opposite sides
of the same commit point by design: *latch what cannot fail before*, *close what
may sleep after*. `handle_close_on_exec` additionally ORs private Loom slots
into its pending set, so a flagged private ring is latched and then closed by
the same pass.

## Mechanism

**The five-way kind partition is the whole of I-5, expressed as a compile-time
property rather than a runtime check.** Every `kobj_kind` except
`KOBJ_INVALID` belongs to exactly one of five masks:

| Partition | Kinds | Meaning |
|---|---|---|
| `TRANSFERABLE` | Process, Thread, Burrow, Spoor | may be duplicated; the future 9P transfer path |
| `HW` | MMIO, IRQ, DMA, Interrupt, PCI | pinned to the claiming Proc — a driver cannot leak its device |
| `SRV` | Srv | pinned to the opening Proc, so the kernel-stamped peer identity behind it is unforgeable |
| `LOOM` | Loom | pinned to the Proc whose address space holds the ring |
| `ACCOUNT` | Account, Account watch | pinned to the Proc that made it: no handle route carries control of a memory account to a Proc charged to it, and an exec closes it whatever its flag says (a holder a charged Proc may debug can still be driven: section 13 of SHARED-MEMORY-ACCOUNTING, MM-2's to seal). A watch reads its holder's own account and controls nothing; it closes on exec unless told otherwise ([[sub-kernel-accounts]]) |

Eleven `_Static_assert`s pin this: ten pairwise-disjointness checks plus one
**completeness** check that the union covers every kind but `KOBJ_INVALID`.
That last one is the load-bearing one — it is what makes "add a new kind and
forget to classify it" a build failure instead of a handle that silently
falls through every partition test. `handle_dup`'s guard is then a single
expression, `!kobj_kind_is_transferable(parent->kind)`, which is the exact
negation of the spec's `h.kobj \in TxKObjs` precondition.

**One kind is split by a magic word rather than by its enum.** A `KOBJ_SRV`
object is discriminated at release time by the `u64` at offset 0:
`SRV_SERVICE_MAGIC` (a listener registry entry) versus `SRV_CONN_MAGIC`
(a refcounted connection). Anything else extincts as corruption. Post-stalk-3c
connection handles are unreachable: endpoints are `KOBJ_SPOOR`. The defensive
connection release arm remains; any future reintroduction of that handle kind
would also require a matching connection acquire.

**Listener acquire/release holds the containing registry.** Posting transfers
one registry ref into the table slot. `handle_get` takes another under the
table lock; `handle_close` and `handle_put` release outside it. Thus a listener
snapshot pins both the service and its embedded poll list after all namespace
roots and the table slot disappear. Poll releases its snapshot after its sweep.
The final registry drop can drain and free, but a normal close does not unpost
or release a trusted name reservation. A failed listener allocation aborts its
reservation before dropping the provisional registry ref. The lifecycle and
rollback fixtures in `kernel/test/test_devsrv.c` exercise these cases.

**Two kinds carry a runtime convention check.** `handle_alloc` extincts if a
`KOBJ_BURROW` arrives with `handle_count <= 0`, or a `KOBJ_LOOM` with
`refcount <= 0` — turning the consumed-reference convention from
documentation into an enforced precondition, so a future caller that
installs an unaccounted object is caught at the install rather than at the
underflowing close.

## Data structures

`struct Handle` is 24 bytes — magic, the ring's two links, kind, rights, obj — with
`_Static_assert`s on both the size and the `magic` offset at 0. A slot is free iff
`magic == 0`, which is why the `KP_ZERO` allocation of a block is meaningful and
not merely tidy.

**The table grows** (operator vote M116, 2026-12-22). Three things make it up:

- `struct HandleTable`, the header: the lock, the counts, the offers' records, the lock
  owners, and `nblocks`, the highest block that exists plus one. It stays within one page.
- `struct HandleBlock`: `HANDLE_BLOCK_SLOTS` (128) slots, their two bitmaps
  (**close-on-exec** and `nowait`) and `taken`, the number of live and reserved ones. It is one page. The first is made with
  the table (`first`).
- the directory (`dir`), one page of 512 pointers to blocks 1 and up, made with the second
  block and set once. Its reach is `HANDLE_NUMBER_MAX`, 65536, above every number a table
  can issue. A system call compares a raw value with that before it narrows it to `hidx_t`.

A block never moves, and goes only with the table, so a slot's address is good for as long
as the lock is held and no reader can meet a table that is being copied. That is the reason
for blocks, where Linux copies the whole array to a larger one and needs RCU to let readers
finish with the old. **A block that does not exist reads as free numbers**: `slot_at` answers
NULL for it, and `live_at` for anything that is not live.

| Who | May hold | Why |
|---|---|---|
| a program | `PROC_HANDLE_LIMIT`, 4096 | most objects behind a handle are charged to nobody, so the number bounds kernel memory ([[inv-i32]]) |
| the system principal | `PROC_HANDLE_LIMIT_EXEMPT`, 16384 | the compositor holds a handle for each buffer of each GPU client |
| a Linux program | `PROC_HANDLE_LIMIT_LINUX`, 1024 | Linux's default. `FD_SET` of a number past 1023 writes past the set |

The limit refuses **new** numbers. One that is held already stays good, whatever the Proc
becomes, because a lookup is bounded by the blocks and never by the limit.

**Who pays for the pages.** The header, the directory and blocks 0 to 5 are eight pages of
kernel memory, what every table took while its size was fixed. From block 6 on
(`HANDLE_BLOCK_CHARGED`) a block is charged to the Proc's memory account and refunded when it
is freed ([[sub-kernel-accounts]]).

**The close-on-exec bitmap sits beside the slot array rather than inside
`struct Handle`, and both halves of that are load-bearing.**

*Parallel*, because close-on-exec is a property of the **descriptor**, not
of the open file description behind it: `dup(fd)` yields a second
descriptor onto the same description with the flag **clear**, and setting
it on either must not touch the other. A bit inside `struct Handle` would
be shared by exactly the things POSIX says must differ. Linux keeps it as a
bitmap beside `fd[]` for this reason and the shape is not a coincidence.

*Not inside*, also because that struct has **no slack** — 4 + 4 + 4 + 4 + 8 is
exactly the 24 its own assert pins. A `u32` there grows it to 32, and 128 such slots no
longer fit the page. A bitmap costs a block 16 bytes. Each block carries the bits of its
own slots, so no bitmap can be too short for the table.

`hidx_t` is the handle index type: signed, with -1 for
invalid / not-found, and a negative errno where an installer refuses.

**A spawn's files are the child's before the child can be reached** (ARCH 9.6.11; B-4 audit
round 1, A-2). `handle_table_endow(child, e)` runs in `rfork_internal` on the empty table of an
unpublished Proc and installs file `fds[i]` of the spawner as number `i`, with the rights the
spawner has and without its close-on-exec. All of them are asked about and installed in one hold of
both tables, all or none, so no peer's close can come in between. It replaced references the
spawner carried to the child's first thread, which nobody was counted for while the program was
still being looked up on a server that need not answer. A child that is never started closes
them with its table. Legs: `filelock.endowment_is_a_descriptor`, `sys_hypha.no_file_is_on_its_way`,
`sys_hypha.held_by_a_child`. It asks `handle_slot_may_alias`, as dup and fork do,
so a `/srv` file is not passed on: `T_E_OPNOTSUPP` (`handles.tla` `SrvHandlesAtOrigin`; leg
`spawn_root.a_service_file_stays`).

## Concurrency

One spinlock per table serializes alloc / close / get / dup. The discipline
that makes it correct across blocking work is:

> take the snapshot **and** bump the object's refcount under the lock;
> release the borrowed reference outside it.

That is `#844`. A sibling thread's `handle_close` either runs before the
`handle_get` (which then sees a zeroed slot and fails) or after it (by which
point `handle_get` holds its own reference), so a live pointer can never be
freed underneath a caller that is blocked in device I/O, an accept, or a 9P
handshake. Release must run outside the lock because it may sleep —
`spoor_clunk` runs the Dev close hook.

**Growing happens outside the lock, and nothing read before it is used after it.**
`free_number_locked` answers `-T_E_AGAIN` with the block it lacks. The caller drops the lock,
`table_grow` allocates, publishes the block under the lock unless a peer has made it by then,
and the caller starts again at its own top. In between a peer may have closed the source of a
dup, made the same block, or taken every number the new block gave. So a dup looks its source
up again and an install looks for its number again. The two shortcuts are `handle_slots.tla`'s
BUGGY_STALE_NUMBER and BUGGY_STALE_SOURCE. `handles.grow_peer_in_the_window` runs a peer's
move in that window on the real table, through a hook that `table_grow` calls just before it
takes the lock.

`handle_dup` is the subtle one: validate the parent, acquire the child's
reference, and install the child slot under **one** lock hold. The earlier
shape — `handle_get` then `handle_alloc` — took the lock twice and left a
window in which the parent could be closed between the two.

**`handle_dup_to` exists for the same reason, and its argument is the
sharpest statement of the rule in the file.** The obvious implementation —
close the destination, then dup with `min_idx` set to it — is wrong because
**the freed index is not reserved**: a peer thread's fd-creating syscall
can take it between the two calls, and the dup then lands somewhere else
entirely, silently, and only under concurrency. Doing it in one hold is
also what makes the outgoing release happen **after** the new object is
installed, so the slot is never momentarily empty for anyone to allocate
into.

Its source passes the same alias gate `handle_dup` uses, because it creates
a second handle naming one object and faces the identical hazard. Its
**destination is deliberately ungated by kind**, and the asymmetry is
argued rather than assumed: the destination is being *closed*, and
`handle_close` places no kind restriction on closing, so refusing here
would invent a rule that dup2-onto-fd-N is less permitted than
close(N)-then-dup. `handle_replace_hooked` refuses a non-Spoor outgoing for a
reason the header says does **not** transfer — its swap is internal to
`connect()` and invisible to the guest, whereas a dup3 caller has
explicitly named the fd it wants gone.

**The close-on-exec flag is set after the alloc rather than passed through
it, and the window is argued closed rather than assumed small.** A flag
parameter on `handle_alloc` would mean touching ~100 call sites for one
bit. The gap between alloc and set is provably empty: only exec consumes
the flag, exec's swap waits until it is the Proc's only live thread
(`proc_exec_claim`, thread-model C5), and the caller **is** a live thread
mid-syscall that cannot commit its exit before its own die-check at the
call's end (no path between the alloc and the set reaches one) — so no exec
can swap between them.

**Fork copies the table, and what it declines to copy is the interesting
half.** `handle_table_copy_into_hooked` carries rights verbatim (POSIX fork gives
the child the parent's access; I-6 holds by non-increasing) and each copied
slot takes its own reference, so the child's `handle_table_free` releases
them and a failed fork's rollback is already correct. The child first gets every block in
which the parent has a number. The look that finds none missing and the copy share one hold
of the parent's lock, so a file that a peer thread opens in between is copied too. No page
for a block is `-T_E_NOMEM`, with nothing copied, and `rfork_internal` unwinds the child.

Hardware handles are **not** inherited: a Proc that needs hardware
authority gets it the way every other Proc does, through the warden's
confer path, never through fd inheritance. The resulting hole is
*observable* — the child sees `EBADF` at that index, and its next open
lands there where Linux's would not — which the header calls the honest
report of an authority the child was never eligible to hold.

`handle_alloc` is the other `#844` lesson, found by audit rather than by
reasoning: it was left unlocked while get / close / dup were locked, even
though it is the *primary* fd-creating path. Two peer threads could pick the
same free slot, the second write clobbering the first — two fds naming one
slot, one object's table reference leaked, then a double release at close.

`handle_table_free` frees the blocks after every slot's release, because a close still walks
them (`handle_fd_drop`, the lock owners). Each lock owner's sync walks every live slot, so the teardown yields the
CPU between owners.

`handle_table_free` deliberately takes **no** lock, and the justification is
narrow enough that the code marks it a FOOTGUN: it runs only where exactly
one live thread remains (the last-out decision reads `live_threads == 1` under
the Proc's thread lock, [[lock-proc-threads]]), and no production path ever touches a slot of a
*foreign* ALIVE Proc's table, because every handle op derives its Proc from
`current_thread()->proc`. (A claim or a drop settles the held count and the offer records of the
maker's table, under its lock and a reference; the teardown takes the lock where it meets
those.) A cross-Proc accessor — a `/proc/<pid>/fd` surface
inspecting a live peer — breaks that premise. That is precisely why `#66c`
is deferred.

## Invariants enforced

- **I-5** (hardware handles non-transferable) — by partition membership, so
  no per-kind code exists in `handle_dup` or the transfer path.
- **I-6** (rights monotonic reduction) — `(new_rights & parent->rights) !=
  new_rights` rejects, the runtime form of `RightsCeiling`.
- **I-4** (a handle crosses only at birth, or by offer and claim) — the birth
  half is spawn's `handle_table_endow` and fork's table copy, both into the table of a Proc
  that nobody can reach yet. The other half is
  [[sub-kernel-mycelium]]'s, which installs a claimed group here
  (`handle_install_group_locked`) in the claimer's own table.

None of the three has a registry note yet; the sweep this dossier belongs to
is what unblocks minting them.

## Error paths

Every rejection is a `-1` return, never an extinction — handle lookups sit
on the syscall entry path and must fail closed on a bad fd. The exceptions
are deliberate: a NULL/corrupted Proc or NULL table extincts
(`proc_handles_or_extinct`), as does an out-of-enum kind or a convention
violation, because all three mean memory corruption rather than a bad
argument.

`handle_get` zeroes the caller's snapshot *first*, so every failure path
leaves a struct that `handle_put` safely ignores. `handle_put` re-zeroes
after releasing, making a double put a no-op.

No installer has a rollback of its own: the number and the charge are settled before
the object's reference is taken or the slot is written. A block that was made for a call
which then fails stays, empty.

## Reserved numbers (2026-10-14, vote 10)

A slot has a third state beside free (magic 0) and live (`HANDLE_MAGIC`):
**reserved** (`HANDLE_RESERVED`), a number a call holds and has not filled.
It is Linux's `get_unused_fd_flags` -> `fd_install` / `put_unused_fd` split
([[dec-2026-10-14-descriptor-slot-reservation]]), for a call that can still
fail after it knows its number: a copy-out of the number (pipe2), a peer
address copy-out (accept), a socket-table row keyed on the number (socket,
accept, the dup alias).

Every open and create takes its number the same way, before a server is asked
(`sys_open_number`, B-3k): POSIX has a refused open make and truncate nothing, and
a full table is a refusal. Until then the file was created or emptied first and
EMFILE answered after. Witness: `stalk.open_full_table_is_emfile`.

- `handle_reserve(p, from)` takes the lowest free index at or above `from`.
- `handle_install_reserved` fills it and cannot fail. A bad argument, or a
  slot that is not reserved, is a kernel bug and extincts: no other path
  writes a reserved slot, so the reserving call has lost its own number.
- `handle_dup_into_reserved` fills it with a dup under `handle_dup_posix`'s
  rules. A refused source answers -1 and leaves the reservation in place for
  its caller to return.
- `handle_unreserve` returns it.

The state is not free: `free_number_locked` and the fork copy's destination
check want magic 0. It is not live: get,
close, replace, the flag setters, close-on-exec, the fork copy's source walk
and `handle_table_count` all want `HANDLE_MAGIC`. `handle_dup_to` onto a
reserved number returns `HANDLE_DUP_TO_BUSY`, which the phenotype's dup3
answers EBUSY (Linux's own answer), and `handle_dup_to_checked`, the native
call's, answers `-T_E_BUSY` itself. So a failed call publishes nothing, and
its unwind touches only a number no other thread could see.
`handle_table_free` has no reserved arm: a reservation lives inside one
syscall of a live thread. The table is freed only when no live thread remains
(the premise every handle operation already rests on, and the one any
cross-Proc accessor would break).

`handle_alloc_cloexec` is the fused form for a call with nothing left to fail
(O_CLOEXEC set in the install's own hold). `struct HandleTable.installs`
counts objects ever installed (`handle_table_installs`). A reservation is not
an install, which is how the tests show that a failed call published nothing.

`handle_replace(p, h, expect, ...)` swaps only while the slot still names
`expect`, an object the caller holds its own reference on. It is the tests'
NULL-hook form; the one kernel caller, connect, calls the hooked form below
directly, and sleeps between taking the
socket's ctl Spoor and the swap. A number a
peer closed and reused in that time names another object, so the swap is
refused rather than releasing the peer's file. Pointer identity is enough
here, although it cannot tell two dups of one object apart: the object is the
socket itself, so a dup of the same ctl at the number is the same socket.

`specs/handle_slots.tla` models the numbers, which `handles.tla` does not.
Its five buggy configurations each find a counterexample:
- an unwind by number closes a peer's object;
- a failed call's object was visible;
- dup3 overwrites a reservation;
- a number found before the table grew is used after it, over a peer's object;
- a dup's source found before the table grew is used after a peer closed it.

`handle_locked_unless_reserved(p, h, fn, arg)` runs `fn` inside the table
hold unless `h` is a reservation, so no call can reserve the number between
the answer and what `fn` does with it. The close hook's drop
(`viv_socktab_drop_closing`) is its caller, and nests the vivarium's
socket-table lock inside this table's lock: the order the fork snapshot
(`handle_table_copy_into_hooked`) already took. The first version asked
`handle_is_reserved` under the socket-table lock, the reverse order, which
deadlocks a close on one CPU against a fork of the same Proc on another.

The socket-table lock is a LEAF and the order is enforced, not argued: every
acquire of this table's lock goes through `table_lock`, which calls
`spin_leaf_refuse` first, and every socket-table hold is marked with
`spin_leaf_enter`/`spin_leaf_exit`. An inverted nesting extincts with "handle
table lock taken under a leaf lock" the first time it runs, contended or not.
`handle_replace_hooked` counts its swap in `installs`: it publishes a new object at
the number.

## The hooked replace (2026-10-19, 17:09Z)

`handle_replace_hooked(p, h, expect, kind, rights, obj, under_lock, arg)` is
`handle_replace` with a hook run inside the swap's hold: after the slot names
`obj` and `installs` counts it, before the lock drops, and only when the swap
happened (every refusal returns before it). `handle_replace` is the NULL-hook
form. It exists for the hooked copy's reason: state beside the table that is
keyed by its indices can change in one step with the table only inside the
table's hold. Its one hooked caller is connect, whose commit
(`viv_socktab_connected_locked`, [[sub-kernel-vivarium]]) marks the socket's
row CONNECTED and detaches its ctl identity in the hold that swaps the fd from
ctl onto data, so no reader of both sees the fd on data while the row still
reads CONNECTING. The rule is the hooked copy's: the hook may take leaf locks
(handle -> socktab) and must neither sleep nor allocate. connect's commit
clunks nothing inside; it hands the detached reference back for the caller to
release after the unlock.

## Performance

Not measured. By construction:

- A lookup is one or two loads more than an array's: the directory, then the block.
- A new number costs a look at each full block's `taken` and a scan of at most 128 slots,
  under the table lock: at the limit of 4096 that is 32 counts and one block.
- What walks the table (a claim, an install of a file that is named already, close-on-exec, the
  fork copy, a lock owner's sync, the teardown) passes an empty block without reading its
  slots, so it costs what the table holds and not what it may hold. A system service at its
  limit has 16384 slots to walk. A claim, such an install and the fork copy do it in one hold.
- Close and dup walk nothing.

`g_handle_allocated` / `g_handle_freed` are relaxed atomics for diagnostics only.

## Prosecution

- A new `kobj_kind` must be classified into exactly one partition; the
  completeness assert fails the build otherwise. Do not "fix" that assert by
  widening a mask.
- A new kind whose object is refcounted **must** bump in
  `handle_acquire_obj`. `KOBJ_SRV` pins its containing registry, because
  its service pointer is interior to that allocation.
- An unwind that closes a descriptor it published earlier must close it by
  **identity** (`handle_close_obj`, holding its own reference on the object),
  never by number: between the publish and the unwind the number is the whole
  Proc's to close and reuse. The Loom setup rollback does (2026-10-13); twelve
  other syscall sites still close by number, queued as one sweep.
- A slot is filled in one place (`handle_fill_locked`) and emptied in one
  (`slot_vacate_locked`), under the table lock (the teardown, which is alone, excepted). They
  keep the block's `taken`: a count that runs high loses a number, and one that runs low hides
  a live handle from every walk, the teardown's included. `handle_replace_hooked` swaps a live
  slot and changes no count. A free number is found in one place too, `free_number_locked`.
- Nothing read under the table lock is used after a growth: not a number, not a slot's
  address, not a source.
- No call that can take a new number is made with a spinlock held, and no refusal that a caller
  gave before it asked for the number may now come after the table's.
- A new duplication primitive must be justified on the two axes (source,
  destination-may-be-occupied) or it is a convenience over an existing one.
  Composing two of them is the specific thing to refuse: the index freed by
  the first is **not reserved**, so a peer thread can take it before the
  second runs.
- The limit is no array bound. What is sized by the table takes `handle_table_span`
  (pselect6's sets), and what is sized by a count has its own constant
  (`POLL_MAX_NFDS`, `VIV_SOCK_MAX`).
- Anything that lifts a limit must re-run every proof that named it. The lift from 64 to 1024
  voided one: a kthread bounded "by the 64-slot table".
- A block made in a growth that a peer won is freed there, charge and all.
- Every path that fills or refills a slot decides both bits. A slot that keeps the last
  occupant's `nowait` makes a new file's reads answer `-T_E_AGAIN` for nobody's reason.
- Release may sleep; acquire may not. Anything called under the table lock
  must be non-blocking.
- The lockless `handle_table_free` rests on "no cross-Proc access to a slot
  exists". A cross-Proc accessor must take the table lock *and* coordinate
  with the `#926`/`#68` at-exit close.

## Seams

`#66c` (`/proc/<pid>/fd`) is deferred precisely on this surface — see the
FOOTGUN above. Refcount integration for `KOBJ_PROCESS` / `KOBJ_THREAD` /
`KOBJ_INTERRUPT` (currently no-ops on both sides) is a stated Phase-5+ item. A Linux
program's limit has no `setrlimit` yet.

## Caveats

- Older texts name `PROC_HANDLE_MAX`, the size of the fixed table: 64, then 256
  (2026-06-24), then 1024 (2026-08-13). It is gone. Where such a text says what is
  refused, read the Proc's limit; where it says what a raw value is compared with,
  `HANDLE_NUMBER_MAX`.
- A table does not shrink. A program that once held many handles keeps the blocks, empty,
  until it exits.
- The header's own preamble is stale in one respect: it describes
  `CapsCeiling` as "forward-looking; rfork mask is AND-only at Phase 5+".
  The unconditional `& ~CAP_ELEVATION_ONLY` strip landed at A-4-pre — see
  [[sub-kernel-caps]].
- `kobj_kind_is_srv` is defined but has no caller in the kernel tree.

## Provenance

[[chg-2026-08-02-authority-sweep]] → #91-follow (`34ff46df`, 2026-08-27): the
per-open-file nonblocking flag → the socktab-across-images audit close
(`4e694e5f`, 2026-09-02): the hooked fork copy → NP-5 (2026-09-29):
`handle_snapshot_spoor`, the snapshot for a Spoor held outside the table →
the close-by-number sweep (2026-10-14, vote 10): reserved numbers → 17:09Z
(2026-10-19): the hooked replace → vote M116 (2026-12-22): the table grows.
