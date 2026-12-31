---
id: sub-kernel-proc
type: sub
title: "The Proc: table, lineage, creation, and wait"
parent: moc-kernel-execution
code: ["kernel/proc.c", "kernel/include/thylacine/proc.h", "kernel/test/test_proc.c", "kernel/test/test_resource.c"]
audit: hard
guarded-by: [inv-i1, inv-i32, inv-i33, inv-i44, inv-i48]
validated-by: [gate-smp]
locks: [lock-proc-table]
design: ["docs/ARCHITECTURE.md", "docs/IDENTITY-DESIGN.md", "docs/LINEAGE.md"]
created: 2026-08-01
updated: 2026-12-31
---
## Session posting ownership

The factory role is explicitly granted, never inherited by rfork. New Procs
initialize a private posting lock, empty registry-membership list and open
posting latch. These fields are appended, preserving existing assembly-visible
offsets. Successful posts retain each participating registry once. Exit closes
the latch and detaches the memberships before draining; proc_free repeats the
idempotent notification for construction/rollback paths. Membership never
depends on the current namespace. See [[sub-kernel-devsrv]].

## The creation mask (2026-10-19, B-3e M8)

`struct Proc` gains `u32 umask`, the rwx bits every create drops before the
parent directory's bound applies
([[dec-2026-10-19-create-mode-bound-and-umask]]). It is appended at the tail,
after `debug_birth_hold` filled the last tail pad, so no offset moves: offset
408, and the struct grows 408 -> 416 with a new 4-byte tail pad; both are
`_Static_assert`ed. `proc_init_fields` sets `PROC_UMASK_DEFAULT` (0022, POSIX's
conventional mask), because KP_ZERO's 0 would be the widest mask; kproc gets it
there too. `rfork_internal` copies `proc_umask(parent)` into the unpublished
child, so every way a Proc is made (`rfork`, `rfork_forked`,
`rfork_forked_with_caps`, `rfork_with_caps`, `rfork_spawn_held`) inherits its
parent's mask, and nothing resets it at exec: POSIX fork and exec semantics.

Live reads and writes go through `proc_umask` (a relaxed load) and
`proc_umask_exchange` (a relaxed exchange). The mask is the whole payload, so
no ordering against another field is owed, and a thread exchanging it while a
peer creates or forks hands the creator or the child one value the Proc held.

`u32 call_pages` fills the pad after the mask: the pool pages the Proc's calls hold while they
sleep, bounded by `page_budget` (`proc_call_alloc` / `proc_call_free`; `proc_call_charge` / `proc_call_uncharge` count alone, for
memory taken by other means; [[inv-i32]] has the rule).
What a call gives back at its end, a transfer's stage or what a path costs, comes first out of
`bounce_bytes` (`proc_stage_alloc`, at most `PROC_BOUNCE_MAX`), the kernel's own heap, which asks no
account's limit; past it out of the call pages. `proc_stage_free` tells the two apart by the
block. `proc_stage_try` takes only what is free. `capacity.a_stage_is_the_budgets_then_the_pools`.
`proc_free` checks that none is left.

No lock covers the mask. The writers are `SYS_UMASK` and the phenotype's umask; the
readers are `rfork_internal`, `spoor_create_install`
([[sub-kernel-syscall-dispatch]]) and Loom's directory-mutation gate
([[sub-kernel-loom]]).
`proc_identity.umask_default_and_inherit` checks kproc, a fresh Proc, and a
child made under a non-default parent mask, so a child given the default
instead reads 0022, not the parent's 0077.

## Graphical seat incarnations

The kernel binds one boot-designated hardware service, one normal compositor
and Corvus to a generation-bearing seat. Manager/service/client spawn roles are
not inherited. Only service and Corvus may operate the trusted endpoint; the
normal designation admits broker connections but no trusted operations; when it takes
it also leaves `PROC_FLAG_SEAT_CLIENT`, which puts up to two of that Proc's live threads
in INTERACTIVE ([[sub-kernel-sched]]) and stops it conferring any spawn permission: it may
post its own service and no more, or a child made console owner would reach the console's
band leg, which has no ration. Binding
the service sets NODUMP and NOTRACE before userspace runs. (Since 2026-09-24 those two
bits are no longer near-synonyms: NOTRACE forbids CONTROL and NODUMP forbids
EXTRACTION, gating every `/proc/<pid>` file that hands out something the Proc holds
(`devproc_kind_is_image`: environ, maps, ns, cwd, exe, cmdline, reads of
mem/regs/fpregs) -- DEBUG-FS-DESIGN 3.2 and [[sub-kernel-devproc]]. Both bits are
written only by `proc_seal`, under `g_proc_table_lock`. `sched` and `imperium` are
deliberately NOT sealed: they are the kernel's attestation ABOUT a Proc, and because
`SYS_SET_DUMPABLE(0)` is an ungated one-way self-call, sealing them would have let an
elevated Proc permanently suppress the kernel's record of its own elevation.) The
SERVICE's death
fails the seat and then returns it to NORMAL, releasing nothing, so the serial
BREAK works again ([[dec-2026-10-29-seat-service-death]]); no process inherits
its hardware ownership. `seat_episode_medium_locked` answers Corvus's QUERY with
where the console episode runs ([[dec-2026-11-02-seat-episode-medium]]): the lock
that orders BEGIN, END and every abandon with the phase makes active and EXCLUSIVE
the seat's episode, and any other active episode serial. The compositor's
death fails the seat only while an episode is in progress; in the normal phase it
just clears the client slot. `proc_seat_fail_locked`
cancels the held grant, scrubs the key queue and closes the console episode ONLY
when the seat opened it (phase exclusive): a serial episode opens while the seat
is normal and may outlast it, and closing it would unfreeze the console under a
serial key entry.
A failed seat returns to normal through SEAT_RESTORED, which releases nothing
because the failure already zeroed the grant identity. That return and the
service's death both retire the generation, and a commit keeps it, since normal at
its own generation is how Corvus knows the grant committed
([[dec-2026-11-02-seat-failure-retires-generation]]). The attention chord is
scanned here (`seat_attention_held`: Control + Alt + Delete or F10). Episode
transitions, pending-grant commit/cancellation and death serialize under the
process-table lock. The three phase deadlines (5 s quiesce, 90 s exclusive, 5 s
restoring) are checked LAZILY; the service may renew a live quiesce by 5 s at a time
while its GPU engine still retires work ahead of the trusted paint, never past 35 s
from the chord (`SEAT_RENEW`, [[dec-2026-11-05-sak-waits-on-backlog]]). They are checked at the next seat operation by the service or
Corvus -- there is no kernel timer, so a seat whose two operators are both
wedged stays frozen on the trusted scene: fail-closed for I-27, and an
availability loss only if TCB processes hang. `proc_test_seat_expire`
(KERNEL_TESTS only) zeroes the deadline so the suite can reach the three expiry
arms without waiting out wall clock. See [[abi-trusted-seat]] and [[sub-lictor]].

## The seat says when it has news (2026-12-25, `dec-2026-12-25-pollable-waits`)

`proc_seat_poll` serves `/dev/seat` for the seat service. The news is a comparison and not a flag:
`g_seat.told` keeps what the service's last status and SEAT_CLIENT replies said, and the file is
ready while the seat differs from it, or its timed phase is past the deadline (which only the next
call applies). So a change that forgot to announce itself is still found by the next poll, and one
the service made and was answered is no news. Every change of the phase, the deadline, the
generation, the frame, the mask or the compositor calls `seat_moved_locked`, which owes a walk of the
watchers to the table lock's release (`proc_wake_or_owe`). In a timed phase the poll names the
deadline as its due time, since nothing in the kernel runs a timer for it. The list stands beside
`g_seat`, which a new service zeroes. Test: `cons.graphical_seat_poll`.

## Purpose

A `Proc` is the unit of isolation: one address space, one Territory, one
handle table, one identity, one note queue, one or more Threads. This
dossier owns everything about a Proc that is not its death — the table it
lives in, how it is created, what it inherits, what bounds it, and how its
parent collects it.

The table is not a table. Every Proc is reachable from `kproc` (pid 0)
through `children`/`sibling` pointers, and every lookup is a DFS over that
tree (`proc_find_by_pid_walk`, `proc_for_each_walk`). This is load-bearing
in a way an array would not be: reparenting an orphan is a splice, not a
re-index, and the orphan-adopter fallback (`init`, else `kproc`) is what
keeps the tree rooted and therefore keeps every Proc findable.

Every walk is a pre-order DFS stepped by `proc_walk_next`, which follows the
child, sibling and parent links instead of recursing, so a walk costs the
same stack however deep the tree is -- and nothing bounds the depth:
`PROC_CHILD_MAX` caps a parent's children, not its descendants, so an EL0
chain of single children grows as far as memory allows, and a walk that
spent a frame per level would carry any `/proc` lookup past the 16 KiB kernel
stack. The links hold still across a walk because it runs under
`g_proc_table_lock`, and they are written only by fork, the reap and a dying
Proc's own exit, never from a walk callback (`proc_for_each`'s contract
forbids a callback re-entering rfork, exits or wait_pid_for).

## Contract


**`proc_apply_identity` publishes `principal_id` LAST, with RELEASE ((U) F1 round 2,
2026-09-23).** Both halves matter. The gid fields are written first and the principal
last, so a reader that observes the new principal also observes everything the spawn
thunk wrote before it -- including the `SPAWN_PERM_*` marks. That was once what
stopped [[sub-kernel-devproc]]'s gates admitting a reader, by the child's new identity,
to a Proc whose seal it could not yet see; the seal's round-2 re-audit (2026-09-24) showed it
held only for a reader admitted BY the new identity, so the seal now rests on
`proc_seal`'s lock (`g_proc_table_lock`, which every `/proc` reader holds) and this
ordering is kept for the record's own integrity. Publishing it last
also fails SAFE while the record is half-written: a checker sees the INHERITED
principal (SYSTEM on the login chain) rather than the new one, which refuses rather
than admits. The ordering was previously correct only by accident, via an unrelated
CL-5 release/acquire pair that happened to sit between the two stores; it is now
explicit at both ends, and the paired ACQUIRE load lives in `devproc_debug_authorized`.

| Surface | Shape |
|---|---|
| `proc_alloc_in` / `proc_free` | allocate a KP_ZERO'd Proc with a pid drawn from the id space + stripes + pgtable + handle table + note queue (static in production: `rfork_internal` is its one caller; `proc_alloc` is the tests' wrapper); free one that is ZOMBIE with no threads and no children |
| `rfork` / `rfork_with_caps` / `rfork_forked` / `rfork_forked_with_caps` | the sole Proc-creation chokepoint; `RFPROC` **or** `RFPROC\|RFMEM`, every other flag **extincts**, except the kernel-internal `RFCENVG` on either: the child starts with no environment group instead of a copy of the parent's, set only by a spawn whose `SPAWN_EXT_ENV` tail names the child's environment ([[sub-kernel-content]]); `SYS_RFORK` refuses it. The `_forked_with_caps` variant is the Linux `clone`'s (syscall.c), which passes `caps_mask = CAP_ALL` -- a clone has no caps argument, so the child inherits the parent's full set minus the elevation strip |
| `rfork_init` | `rfork_with_caps` taking `PROC_ID_INIT` (1), init's pid, exactly once; a second call extincts. joey's start ([[sub-kernel-joey]]) |
| `proc_id_alloc` / `proc_id_space_spent` | the one id space pids and tids draw from (thread-model C6, ARCH 7.3.4): a 64-bit counter seeded at 2 (0 is kproc's and its boot thread's, 1 is init's); a draw past `PROC_ID_LAST` (2^31 - 1) answers -1, a user's past `PROC_ID_USER_LAST` (the last 2^20 ids are the TCB's, vote 10), and a refused draw leaves the counter unmoved; nothing is reused |
| `proc_spawn_thread_budget_resolve` | the spawn's thread budget (ARCH 7.3.5): 0 inherits the parent's; past `proc_thread_budget_hard_max()` refused; at or below the parent's own allowed; above it only with `PROC_FLAG_MAY_RAISE_THREAD_BUDGET`. 0 means refused |
| `rfork_spawn_under` | `rfork_with_caps` with what a spawn gives its child before anybody can reach it (`struct proc_birth`): its files ([[sub-kernel-handle]], `handle_table_endow`), an account instead of its parent's ([[sub-kernel-accounts]]; it extincts with `RFMEM` or a copied space, so all who map an image have one account, which the debug gate relies on), a root of its own or none, a process group and a terminal for it (`struct proc_birth_job`), and the UNBORN mark of the `SPAWN_DEBUG_HELD` spawn ([[sub-kernel-birth-hold]]). A refusal of the files is its answer; it takes the same flag word, `RFPROC` or `RFPROC\|RFCENVG`. `rfork_spawn_held` is its kernel-test wrapper |
| `proc_confine(p)` / `proc_confined(p)` | for a child spawned with no root (`SPAWN_ROOT_NONE`; [[dec-2026-12-22-b4-confinement]]): `territory_drop_root` and `PROC_FLAG_CONFINED` (bit 26), on a Proc nobody can reach yet. A child spawned confined WITH a root (`SPAWN_ROOT_CONFINED`; [[dec-2026-12-31-confined-root-and-union-mount]]) gets `territory_chroot` and the flag alone (`proc_mark_confined`), for its root may be a union, which is found through the mounts that `territory_drop_root` takes away. It is set there and not by the child's first thread, because the parent can be killed before that runs. Never cleared, a later chroot included, and like the other `proc_flags` not inherited, which cannot matter: a confined Proc has no child. It may not turn a file into code (`exec_map_vouched`), fork or spawn (`rfork_internal`, `-T_E_ACCES`), start a session with a file server (`SYS_ATTACH_9P` and `_SRV`; by a name in `/srv`, where [[sub-kernel-devsrv]] asks the sampled identity, `ProcServiceIdentity.confined`) or print with `SYS_PUTS`, and it is killed when its parent ends (`proc_launcher_rule_locked`, [[sub-kernel-death]]); that kill, or any other, forces its final close at once (`group_terminate`). Tests: `spawn_root.confined_from_birth`, `ends_with_its_parent`, `goes_when_ended`. The flag is in `PROC_FLAGS_ALL`, whose assert is what catches a merge that takes its bit |
| `spawn_await_birth` / `spawn_birth_released` | the held spawn's synchronous return: the vfork park's discipline (`await_child_release`, shared with `vfork_await_release`) waiting until the child is not UNBORN, not ALIVE, stopped by a job stop, or not in the list; the park sleeps death-only, so the caller's own latch does not return it (5g) |
| `proc_find_by_pid` / `proc_for_each` | DFS from `kproc`; the callback runs under [[lock-proc-table]] |
| `proc_set_name(p, path, len)` | stamp `Proc.name` with the path's basename, in the Proc's own exec path; only printable ASCII graphics are stored, any other byte as `?` |
| `proc_state_word(p)` | the state word `/ctl/procs` and `/proc/<pid>/status` print: `ALIVE` / `ZOMBIE` / `INVALID`, and `STOPPED` for an ALIVE Proc under a job stop that is not dying; the caller pins `p` |
| `wait_pid_for(want_pid, flags, status_out)` | reap a ZOMBIE child, or (PTY-1e) *report* a stopped/continued one; pid/pgrp selectors + `WNOHANG`; `WAIT_PID_NOTEINTR` (-2) when a caught note ends a Linux `wait4` |
| `proc_setsid` / `setpgid` / `getpgid` / `getsid` | the POSIX session + process-group cores ([[sub-kernel-pts]] and [[sub-kernel-jobctl]] are what read them); `setsid` refuses a caller that leads its group, and one whose number any other process, a corpse too, still has as its group |
| `proc_page_charge` / `vma_charge` / `shared_map_charge` (+ uncharges) | **policy only** since L-2 — "has an address space" and "is exempt"; the counters and their arithmetic live on the `AddrSpace` ([[lock-vma]] for what the lock does and does not buy) |
| `proc_page_refund(p, as_id, n)` | the refund of a caller that is no thread of `p`'s, an exec of which may be swapping the space beside it: `n` pages back to `p`'s space if that is the one that paid them, looked at under `g_proc_table_lock`; otherwise to nobody |
| `proc_page_refund_space(as_id, n)` | the same for a caller that knows no Proc of the space: the first Proc in the table that has it. Nothing when none has: the count ended with the space |
| `proc_held_limit(p)` / `_for(principal, budget)` | the most memory of files a Proc's handle table may name: 128 MiB, or its page budget if smaller; none for the system principal. The count is the table's ([[sub-kernel-handle]]) |
| `proc_thread_cap_ok` / `proc_child_cap_ok` | the I-32 creation gates (take the table lock themselves) |
| `proc_exec_claim(p)` / `proc_exec_dooms(p, t)` | exec's claim on a process with live peers (thread-model C5, ARCH 7.3.3): -1 while a group claim or another exec holds it, or the Proc's death is committed (ARCH 8.8.2; a commit landing after the read crosses the exec, and the new image dies of it at its first EL0 return); otherwise it dooms every other thread, wakes them, and sleeps death-only until the caller is the only live thread, returning -1 only if group death ends the wait. `proc_exec_dooms` is the pointer compare every death predicate reads |
| `proc_apply_identity` | the single audited identity-mutation site; static but for the tests, called by `proc_spawn_identity` alone |
| `proc_spawn_identity` | `proc_apply_identity` for a spawned child, under `g_proc_table_lock`: false, and nothing stamped, once the machine is closing, and the thunk ends the child with `fail-closing`. It also marks the server of a user's home, `PROC_FLAG_HOME_SERVER` (bit 27): a login's child that may post a service and leads no session ([[sub-kernel-power]]) |
| `proc_sessions_close` / `proc_sessions_left` / `proc_sessions_end` | the end of every login session at once; how many are left of the logins that have a child, the servers of homes whose login has died, and the programs that were ended and are still alive; and whether the machine is closing ([[sub-kernel-power]]). `proc_outlives_sessions(p)`: a program of the system that no login started goes on |
| `proc_seal` | the only writer of `PROC_FLAG_NODUMP`/`NOTRACE`: OR-only, under `g_proc_table_lock`, both SEAL bits in one critical section |
| `proc_mark_*` / `proc_is_*` | the one-way `proc_flags` stamps and their fail-closed readers |

`proc_stripes` is the unforgeable per-Proc identity a `/srv` peer query
resolves against — a fresh monotonic u64 per `proc_alloc_in`, never inherited,
`0` reserved as the fail-closed sentinel.

## Mechanism

**Imperium scope flow (2026-09-17).** The `rfork_internal` capability carve
and table-insertion race check now implement [[sub-kernel-caps#Contract]].
`proc_become_legate_locked` publishes the coherent scope block through the scope-id
release store, refuses nested propagating scopes, and shortens an existing
one-shot deadline rather than extending it. `proc_legate_teardown_if_root`
marks every scoped member under the same process-table lock used by child
publication. Membership, not reparenting, determines revocation. A fork reads its parent's
rights and scope one after the other, so it can have seen the rights of a peer thread's
redeem and not its scope. The child loses them again where it is linked, under the lock that
a redeem holds from its first store to its last.


**Three shapes, one discriminator.** Since the fork arc there are exactly three
answers to "what address space does the child get", and each *is* what its shape
means:

| Shape | Address space | What it is |
|---|---|---|
| kernel entry, no `RFMEM` | a fresh empty one | spawn — the child starts at a kernel entry point and execs, so copying would be waste thrown away at the exec |
| `RFMEM` | the parent's, **shared** | vfork |
| a fork context, no `RFMEM` | a copy-on-write clone | stock `fork()` |

The discriminator is the fork context — the saved caller frame the child will
return onto — and **the handle table two hundred lines below is discriminated by
the same thing, deliberately rather than by coincidence.** A fork context means
the child *is* the parent, continuing on its frame, so it must see the parent's
memory *and* the parent's descriptors or its very next instruction reads
something that is not there. One fact, two consequences.

What is **not** conditional on `RFMEM` is the point Plan 9's flag word exists to
make: the Territory, the note queue, the environment and the handle table remain
the child's own, because each is governed by its own flag and all of those are
still refused. "Shares memory" and "shares file descriptors" are independent
claims — and the Linux shape this eventually serves depends on the separation,
since `posix_spawn` passes the memory-sharing flag *without* the
descriptor-sharing one precisely so the child's descriptor manipulation cannot
disturb the parent.

The clone's reference accounting is worth stating because it makes the failure
paths need nothing bespoke: the clone is born with one reference (the creator's),
allocation takes the child's, the creator drops its own — so an allocation
rollback drops the child's and the creator's unref then takes the last one.

**Creation.** `rfork_internal` is the one path, and its body is best read as
a ledger of three columns:

- **Inherited** — identity (`principal_id`, `primary_gid`, `supp_gids`),
  session and group (`sid`, `pgid` — POSIX fork semantics, overwriting
  `proc_alloc_in`'s own-session default; see "Where a child's session and group
  are decided" below), the legate scope tag, the hardware
  allowance (deep-cloned), the environment group (deep-copied), the
  phenotype, `exe_path`, the CL-5 `page_budget` and the thread budget
  (`thread_budget`, thread-model C6). A **native fork** (not a native spawn) also
  copies `handler_va`, and the note table with its flag if one governs: one load of the
  flag decides both, and the handler is read after it (item 11c, [[sub-kernel-notes]]).
  A **PHENO_LINUX** fork
  additionally gives the child thread the calling thread's **note mask** (#127
  — POSIX fork's signal-mask inheritance; a native fork keeps the zero mask, the
  rfork rule) and preserves the handler-execution snapshot, so a `fork()` issued
  from inside a signal handler produces a child whose saved user context agrees
  with its stack rather than a `KP_ZERO` "not in a handler" that would make its
  handler-return silent UB.
- **Fresh** — pid, `stripes`, pgtable root, handle table, note queue,
  Territory (deep clone), and every I-32 counter.
- **Stripped** — `caps` are `(parent_caps & caps_mask) & ~CAP_ELEVATION_ONLY`
  (the unconditional strip is the load-bearing half: a caller may pass a mask
  containing an elevation-only bit and must still not get it), and
  `proc_flags` are *not copied at all* — so console-attach, may-post-service,
  legate-root, self-managing-notes and console-renderer each grow only
  through their explicit `proc_mark_*`.

Two gates run **before** the expensive allocations: the I-32 child cap, and
`allowance_is_narrowed(parent)` — a hardware-allowance-narrowed Proc may not
create a child at all (Menagerie §13.2: drivers are leaves, so no
hw-capable grandchild can outlive its parent's revoke). Every later failure
rolls back through `state = ZOMBIE; proc_free(child)`, which is why
`proc_free` tolerates NULL territory / NULL env / NULL allowance.

**Allocation ordering** is deliberately fallible-first: the pid and the
`stripes` tag are consumed **last**, after the handle table, pgtable and
note queue have all succeeded, so a rolled-back allocation never sparsifies
either space (R5-H F89's discipline, extended to the tag space). The pid is
drawn from the id space Procs and threads share (`proc_id_alloc`, thread-model
C6: a main thread's tid is its pid, [[sub-kernel-thread]]), a 64-bit
counter advanced by compare-and-swap only when the draw is granted: past
`PROC_ID_LAST` every draw answers -1, and a user's (`exempt` false: the
creator, `parent` at rfork, is not the TCB) stops `PROC_ID_TCB_TAIL` (2^20)
short of it, so a user's churn, refused or not, never spends the ids the TCB
spawns with (operator vote 10). Ids are never recycled (a session's identity leans on
it), so at the end of the space `proc_alloc` refuses through the same
rollback as any other failure, rather than extincting or wrapping onto the -1
sentinel ([[inv-i32]]). Draws start at 2: init takes 1 through `rfork_init`,
once, so joey is pid 1 however many kernel threads drew before it.

**Wait.** `wait_pid_for` is one loop with a single authoritative scan under
the table lock. Per iteration it walks `p->children` once, applying the
selector (`-1` any / `>0` that pid / `0` the caller's group / `< -1` group
`-want_pid`) and collecting three facts: is there any matching child, is
there a matching ZOMBIE, is there a matching child with a PTY-1e report
latch (ALIVE and not dying: a dying child is not stopped, so its latches wait
and its zombie reports the death, DEBUG-FS-DESIGN 5g). Precedence is
exit > continue > stop. Then:

- no match → `-1` (the POSIX `ECHILD` shape);
- zombie → unlink under the lock, then **outside** it wait until the zombie's
  `thread_count`, read under its thread lock, is zero, then `proc_free`. A
  wait frees no thread: each is freed by the resume path of its last
  switch-out (ARCH 7.3.2, [[inv-i48]]), and a zero read under the lock means
  the last of them has dropped the lock, its last touch of the Proc. The wait
  is bounded by one switch and one free per remaining thread, each on its own
  CPU; the list may already be empty when the wait finds the zombie. The status is the raw
  `exit_status` unless the caller passed `WAIT_UNTRACED`, `WAIT_CONTINUED` or
  `WAIT_PACKED` (8, gcpark-b): then it is the Linux `wait(2)` word,
  `WAIT_STATUS_SIGNALED(term_sig)` for a death by note and
  `WAIT_STATUS_EXITED(exit_status)` for an exit ([[sub-kernel-death]] records
  `term_sig`; docs/ERRORS.md "The wait status" is the binding table).
  A stop is `WAIT_STATUS_STOPPED_BY(sig)`: 20 for a suspend, 21 for a read of the terminal from the background.
  `WAIT_PACKED` asks for that word and nothing else: it neither reports nor
  consumes a stop or continue latch. Pouch's waitpid and the phenotype wait4
  always pass it, and so does every ut wait (2026-10-13,
  [[dec-2026-10-13-ut-status-packed]]); joey, libthyla-rs's `Child::wait` and
  Go's `os/exec` keep the raw word, where a death by note reads 1;
- reportee → return the pid and packed status, consume the latch, and run
  **none** of the teardown (report-is-not-reap, PTY-1e R2-F6);
- `WNOHANG` → `0`, an unambiguous sentinel because pid 0 is never a child;
- otherwise register a stack `poll_waiter` on `child_waiters` *inside the
  same critical section as the no-zombie scan*, release, and park on the
  caller's own private rendez (`sleep_noteintr`). `SLEEP_INTR` returns
  `-1`; `SLEEP_NOTEINTR` returns `WAIT_PID_NOTEINTR`, nothing reaped or
  reported (ARCH 8.8.3, [[chg-2026-10-05-signal7-list]]). The data wins: a
  child's exit wakes `child_waiters` (setting `pw->ready`) before it posts
  `child_exit`, and the caught arm tests the cond first, so a wait the note
  unwinds found no reportable child. A wake for a sibling's exit is a wake
  like any other: the re-scan finds the wanted child still alive and
  re-parks, and the sibling's `child_exit`, if caught, then ends the wait
  -- a Linux `wait4` for one pid is interrupted by another child's
  `SIGCHLD` the same way. Only a Linux `wait4` sets `note_interruptible`;
  a native wait stays death-only.

That last step is the whole of the #344 multi-waiter lift. The predicate
(`child_wait_ready_cond`) reads **only** `pw->ready` — it touches no lineage
state — which is what dissolved the old `r->lock → proc_table_lock`
inversion candidate and let the `wait_active` guard (which had to *refuse*
a second concurrent waiter, breaking parallel `go build`) be retired.

**The by-pid selector had to reach the kernel's own caller too (#94).**
U-7-pre built the filter and converted the userspace callers, but left the
site that *motivated* it — `kernel/joey.c`'s kproc-waits-for-joey — on the
reap-any form, so the hazard the filter exists to close stayed live in the
kernel. It was reachable, not hypothetical, and the ordering is the whole
bug: when joey exits early its daemon children re-parent to kproc,
`proc_reparent_children` splices each onto the **front** of
`kproc->children` (ahead of joey), and the scan breaks on the first ZOMBIE
it meets. So an already-dead daemon was reaped *instead of* joey, and the
`reaped != pid` check extincted with "wrong pid" — discarding joey's exit
status, i.e. the boot-failure diagnostic, on precisely the branches where a
daemon dying is *why* joey is exiting. kproc now waits by pid. Orphan fate
is unchanged: kproc has never reaped orphans as a service (init is the
reaper; kproc adopts only once init is gone), and the site performed a
single incidental reap before extincting on it. Pinned by
`proc.wait_pid_for_skips_adopted_orphan_zombie`, which builds the boot's
exact arrangement — an adopted orphan ZOMBIE ahead of the target, with
distinct statuses so the pid *and* the status each discriminate. A child that is
a ZOMBIE already when it is adopted woke its old parent, not the new one: the
adoption wakes that one itself (`proc.orphan_reparent_zombie_to_init`).

### The image outlives the Proc that made it, so restrictions follow the image

`proc_image_join_locked` and `proc_image_stamp_locked` exist because a Proc and
its image are separable: `rfork(RFPROC|RFMEM)` gives a second Proc the same
`AddrSpace`. Any rule keyed on the Proc -- the debug cover rule, both seal bits,
the debug taint -- therefore guards only one of the doors to what it is
protecting. The join reads the union over every live mapper; the stamp writes a
restriction to all of them. Both walk the table and so require
`g_proc_table_lock`, and both skip the walk when `addrspace_ref_count == 1`,
which is the ordinary case.

**The image weighs every holder that has left it (2026-10-08;
[[dec-2026-10-08-image-holder-record]]).** What a Proc held stays in the bytes
after the Proc is gone: an RFMEM child, carved below its creator, keeps the
creator's code aliases (`CAP_JIT`'s authority), its device windows
(`CAP_HW_CREATE`'s) and, if it sealed, its secrets, and from then on no mapper's
word names any of it. So the address space keeps a record, `caps_ever` and
`guards_ever` ([[sub-kernel-addrspace]]): `addrspace_record_holder` ORs the
departing Proc's caps and its `PROC_IMAGE_GUARDS` bits (`NODUMP`, `NOTRACE`,
`DEBUG_TAINTED`) in at each of the three ways a holder leaves -- the ZOMBIE
transition ([[sub-kernel-death]]), the exec swap, and `proc_free` (which in
production only repeats an OR: every `proc_free` not after a reap frees a
never-published rollback) -- and the join ORs the record in before the
sole-mapper fast path. The first two write under `g_proc_table_lock`, the join's
own lock, and the ZOMBIE transition writes before any reap can unlink the Proc
out of the walk, so a departing holder is never in neither. A live Proc's caps
only grow, so what it carries as it leaves is all it ever held. Nothing clears the
record; exec's fresh space starts without one, and a COW clone's new space starts
without one too (whether a copied secret is secret is decision A). It replaced
B-2b audit r2's count of code aliases. The caps union has one consumer, the debug
cover rule ([[sub-kernel-devproc]]); the flags union has three (the two seals'
reads and the elevation check), all reading only restricting bits.

**The image reaches into other spaces through shared anonymous memory (operator
votes 120 + 122, 2026-11-14; DEBUG-FS-DESIGN 3.4).** A fork maps the parent's
`ANON_SHARED` Burrow into the child's new space ([[sub-kernel-addrspace]]), so
those bytes are part of two images in two spaces, and the RFMEM walk above
cannot see across. The spaces a chain of forks joins this way form a share
family with one record, `struct ShareFamily` (`caps`, `guards`, a reference per
member space; [[sub-kernel-addrspace]]); each member space points at it
(`family`) and counts its shared anonymous mappings (`shared_maps`,
[[sub-kernel-vma]]). The clone gives the child's space the parent's family or a
new one. `proc_image_share_fork_locked`, in `rfork_internal`'s publication hold,
links the parent's space to it (a release store under `g_proc_table_lock` alone:
the clone and the unmap fold read it without that lock and are sound on either
value, since the child's family is empty until the ORs and what they add is the
parent's own) -- or, when a rival fork by a peer thread gave the parent a family
after this clone, moves the child onto the parent's family and returns the
spare, which `rfork_internal` puts after the hold -- and ORs in the parent's
whole join, the parent's own word and the child's. `proc_image_stamp_locked` ORs
a seal or the taint into the stamped space's family. `proc_image_join_locked`
reads the records first, through `proc_image_record_locked`: without any address
space's lock (others hold `as->lock` for long walks; audit round 37
P2-1) it reads `shared_maps` with acquire, then the family record and the
departed-holder record, ORs the family
in and reports the image shared while the space maps shared anonymous memory,
then takes the sole-owner fast path. O(1): the family replaced vote 120's walk
of the space's mappings, which audit round 36 F1 showed unbounded under the
global lock. One snapshot at the publication suffices because caps grow only by
elevation, which the join refuses for every member Proc whose space maps shared
anonymous memory, and the snapshot is taken under the lock every elevation path
holds. A fork still in flight when a peer thread unmaps and elevates is bounded
too: `proc_fork_carve` gives the child only what the parent held both before its
clone and at the carve (audit round 37 P1-1), so a child whose image still maps
the shared memory never carries caps the parent gained after that image was
taken. "Shared" means in a family, while mapping: unmapping all shared anonymous
memory lifts the elevation refusal. The family is coarser than the bytes, by
vote: a member's restriction binds every member image that maps shared
anonymous memory, and every such mapping in a member space counts.

The taint needs more, because a stamp through one side cannot find the Procs in
the other spaces to stamp their words. `proc_image_tainted_locked(p)` asks the
word and `proc_image_record_locked` (the space's `guards_ever` and, while it
maps shared anonymous memory, the family's record), and every taint reader
asks it: the fork's inheritance (the child inherits the parent's IMAGE taint),
the exec swap (the image's taint goes on the word before the space is left), and
the interaction bind ([[sub-kernel-pts]]). An unmap of shared anonymous memory
folds the family's taint into the space's `guards_ever` and then lowers
`shared_maps` with a release store (`vma_remove_in`, [[sub-kernel-vma]]); the
record read loads the count with acquire before `guards_ever`, so a concurrent
unmap is seen as the mapping or the fold, never neither. No VMA operation takes
the count through zero while the bytes stay mapped. The join, the stamp, the
taint query and the publication take no address space's lock.

`shared` is **another owner of the space**. A Proc leaves its space at its exit
([[sub-kernel-death]]) and at its exec through one function,
`proc_leave_space_locked`: in one `g_proc_table_lock` hold the taint goes onto its
word, the space records what it held, `Proc.as` changes, the CPU's translation
changes, the vfork parent's walk is owed and the owner count drops. So a dead Proc is
no sharer, and a parent released from its suspend finds its image its own. A dying Proc
is `ALIVE` with a NULL `as` for a moment; the join answers `left_caps` for it, the caps
its image had on record, because its last thread's registers came from there; and
`left_peak` keeps the space's high-water mark for the status file of the dead Proc.

The traversal is **nested**: the join runs inside a walk, on a path any EL0
program can drive, since `maps` is mode 0444 and its read asks the seal, which
asks the join. Both walks step with `proc_walk_next`, so the nesting costs no
stack per tree level.

Publication inherits the **debug taint**, in the same lock hold as the link, so no
gate or sweep can observe a child that is visible but not yet restricted. It must
cross, because a forked child's memory *is* the debugged memory, and because it is
the one arm the join can never supply: after the child execs there is no sharing
left to read. The **seals deliberately do not cross**, in either fork shape -- the
join already refuses an `RFMEM` child by reading the parent's bit at the access,
so inheriting would add nothing and would leave a one-way bit outliving the
sharing onto an image the seal was never about; and at a COW fork it would settle
decision A by accident.

The **birth hold** is stored in that same lock hold (2026-09-29,
[[sub-kernel-birth-hold]]). `rfork_internal` takes a `birth_hold` argument,
which only `rfork_spawn_held` sets, and stores UNBORN into the child's
`debug_birth_hold` before the child is linked, for the taint's reason: a
reparent, a `/proc` walk or the orphan rule must never find a held child linked
but unmarked. In the `rfork` ledger the mark is fresh: it starts NONE, is set
only when the spawn asks, and is never copied, so a later `rfork` of a released
child starts NONE too.

### Image replacement: what must be reset, and why those things

`proc_exec_replace` swaps a live process's address space in place, under the
process table lock alone. A cross-Proc reader of `->as` either finishes inside
its table walk (`/ctl/procs`) or PINS the space it found there and uses only
that pointer afterwards, never the Proc's: `/proc/<pid>/maps` renders under the
space's lock, the weft reaper unmaps under it ([[sub-kernel-weft]]), and
`/proc/<pid>/mem`, when it found that lock busy, only takes and releases it
before resolving the Proc again ([[sub-kernel-devproc]]). The pin keeps the
descriptor and its page table; so if the swap's unref of the old space is the
last owner's, its drain takes that lock first and waits for whichever holds it. Before that drain, exec stops the old image's devices as death does
([[sub-kernel-death]]): when its drop of the old space is the last, every device
a descriptor claims is reset, and the drain resets every device the space maps --
a device holding the physical address of a buffer in the old image is the same
kind of stale pointer as the three below, one layer down. The rule
governing everything it clears is one sentence: **the image is gone, so anything
holding an address into it, or a disposition installed by it, is now a pointer
into someone else's program.**

**One image at a time** (2026-12-24, [[inv-i32]]). Before it makes the detached space,
exec takes the Proc's turn (`proc_exec_turn_take`: a compare-and-swap of `exec_builder`
from NULL; Linux's `cred_guard_mutex`), and gives it back after a failed load, a refused
claim or the swap. Who finds it taken waits on `exec_waiters` with a hook and a rendez of
its own, registered before the condition is read (I-9), and comes round again
(`proc.exec_turn_is_handed_on`). The wait is a
plain `sleep`: a death ends it, among them the claim below of the thread that held the turn,
and a caught note does not. `proc_free` ends the kernel if a turn was left taken.

**With live peers, exec first claims the process** (thread-model C5, LINEAGE
L-2b; before it, execve refused with EAGAIN). `proc_exec_claim` runs after the
new image is loaded and before the swap: in one thread-lock hold it refuses if
the group claim or another exec's claim is set, else stores itself in
`exec_task` (RELEASE) and, with peers live, runs the death-wake walk
(`proc_death_wake_locked`, shared with group termination); then it kicks the
other CPUs and sleeps death-only on `exec_rendez` until `live_threads == 1`.
Every decrement of the live count wakes it (`proc_exec_live_dropped_locked`, at
the exit commit and at the unlink of a created thread that never ran,
[[sub-kernel-thread]]). Only group death ends the wait early, and the claim is
then cleared; a terminate latch does not, because the new image meets it, its
handler reset to default, as POSIX keeps a pending signal across exec. A
per-Proc pointer rather than a per-thread flag, for two reasons: the group claim
is set once (exempting the execer from it would void a later kill), and two
execers setting per-thread flags in two holds could doom each other and end the
process with no group death (`thread_reap_buggy_exec_perthread`,
DoomedNeverLast). No stop parks the claim's wait: `proc_stop_requested` reads
false while a claim is held ([[sub-kernel-jobctl]]). A refused claim drops the
new image -- space and program file -- in `exec_claim_or_drop`
([[sub-kernel-syscall-dispatch]]). The swap clears the claim, and the execer
takes the pid as its tid in the same hold (ARCH 7.3.4): the new image's main
thread is the execer, and its old tid is retired. The old main is freed by
then (`thread_count` is 1), so the pid names one thread on the list
(`thread_reap.tla` PidNamesOne; `thread_reap_buggy_pid_at_claim` moves it at
the claim instead and violates it). Regressions: the `proc.exec_claim_*`
family and `proc.exec_from_a_peer_takes_the_pid` in
`kernel/test/test_thread_spawn.c`.

**Before the swap, exec waits until it is the only thread on the list**
(`proc_wait_alone`: `thread_count == 1` under the thread lock), and the
swap re-checks `live_threads == 1 && thread_count == 1` under the table lock with
the thread lock nested. The claim returned with no live peer, and admission
refuses while the claim is held, so every peer is EXITING; but one can still be on another CPU between
its exit commit and its last switch-out, and its tail stores its clear-child-tid
word through this Proc's translation -- by a stale TLB entry into a page the drain
below frees, or by a fault that demand-pages through `p->as` into the new image. A
peer leaves the list only when the resume path of its last switch-out frees it
([[sub-kernel-thread]]), so once the caller is alone none is on a CPU. The wait
keeps no thread pointer across an unlock. It ends because an EXITING tail
neither sleeps ([[seam-exiting-tails-never-sleep]]) nor is switched out at an
interrupt return ([[sub-kernel-sched]]). The new image starts as this thread
alone, with its whole thread budget, as Linux's `de_thread` leaves it.
Regressions: `proc.exec_waits_for_exiting_peer` fabricates the peer and frees
it the way the resume path would, so it runs at any CPU count; `proc.exec_waits_for_exiting_peer_on_another_cpu` holds a real
peer's exit tail on a second CPU while exec runs on the first.

Three such things are reset, and they are worth reading together because the
second and third share a failure mode the first does not.

- **The registered handler entry points.** Their addresses were the old image's.
  The fd-shaped delivery path survives, because it names no address; only the
  registered entries go.
- **The pending-note mask.**
- **The hardware breakpoint and watchpoint slots.**

A fourth operation runs in the same region and is deliberately NOT in that list,
because it is a **latch, not a reset**: see "The private ring latch at image
replacement" below.

**The debug slots are the instructive one.** Nothing else disarms them — the
debug state lives until the process is freed — and the context-switch path
**re-arms unconditionally** from the stored counts at every switch. So a
surviving slot fires on whatever now occupies that virtual address and delivers a
stop **in a program the debugger never set a breakpoint in.**

The *attachment* deliberately survives, matching the reference system, which
clears the slots and keeps the tracer. So the reset is per-image, not
per-relationship.

**The pattern: the state that bites at exec is the state some other mechanism
re-arms without asking.** A field nobody touches again is merely stale; a field a
periodic path restores from a count is actively re-installed into the new image,
every switch, forever. When auditing an exec path, enumerate by *who re-arms
this*, not by *what looks like it belongs to the image*.

### The disposition table is reset in place and never freed

The full account of why lives on [[sub-kernel-vivarium]] — the lock-free
cross-process readers, the earlier comment that was true about threads and false
about processes, the store-width hazard.

What belongs here is the boundary it draws around this function's own guarantee.
Exec's aloneness (the claim's wait, then the swap's re-check) bounds **the
threads of this process**. It says nothing whatever about other processes, and
that is exactly the half the superseded comment got wrong. The same guarantee
correctly covers the same-process readers and
covers nothing else.

And the reset is explicitly **not a snapshot**: a lock-free reader on another
processor can see an arbitrary mix of pre- and post-reset entries. Sound, because
every entry it sees was either genuinely installed or the default — but it is a
per-field guarantee, and the first version of the comment claiming it overclaimed
by saying reader-set growth was simply "safe by default".

**The helper's precondition is unenforced, and the reason is a test.** The
production caller extincts on a non-self target; the split-out helper does not,
because the kernel test drives it directly on a process it built and never
scheduled. Stated in the header rather than hidden, which is the right
disposition — but it means the check that protects the production path does not
protect a future second caller.

### The phenotype is committed here — the one store among the clears (Design D)

Everything above is *reset* because the old image's addresses are gone; the
phenotype is the opposite — a value *written*, the new image's ABI shape, decided
by the resolver ([[sub-kernel-stalk]]) and threaded in to `proc_exec_replace` as
`new_pheno`. It is the ONE store of the phenotype, in the infallible commit
region and nowhere earlier: before the address-space swap the load could still
fail and return the caller to its OLD image, which must keep decoding under its
own ABI (the review F1 Leg-B correction). The store is RELEASE — it orders the
swap and the close-on-exec sweep ahead of it for an acquiring reader — but it
deliberately does NOT order the signal reset above, whose plain/relaxed stores a
lock-free cross-Proc reader (notes.c's SIG_IGN hook, the default-disposition
query, the job-stop fan) may observe before OR after this one. So all four
(phenotype, reset-state) combinations are observable, and each is a legitimate
state of ONE image: a native Proc never consults the sigtab; a Linux Proc reads
either the reset all-`SIG_DFL` table (the new image's initial state) or the old
dispositions (the POSIX latitude for a `sigaction` racing an in-flight signal).
This is the commit half of Design D — the decision half is
[[sub-kernel-syscall-dispatch]]'s execve, the resolver seed [[sub-kernel-stalk]]'s.


### `proc_kstack_peak_system` -- the whole-system stack watermark

Walks the proc table under `g_proc_table_lock`, and each Proc's threads under
its thread lock (the per-thread scan's lifetime pin) and returns the deepest kernel stack ANY live thread
has ever reached, with the owning pid and tid. Unbudgeted, unlike the
`/ctl/kstack` path: its one caller is the boot-complete report, which runs once
on a tree of a few dozen threads before any untrusted program could inflate the
walk, and a budget there could only turn the number into a silent floor. The
per-Proc `proc_kstack_peak` it calls DOES take a budget -- see
[[sub-kernel-thread]] for why the scan's cost is inverted and why that made it
a masked-window lever.

**The account (MM-1).** Every Proc holds a reference to one memory account from `proc_init_fields` to `proc_free`. `rfork_internal` replaces the default with the parent's, so a fork resets nothing, and nothing changes it after that: [[sub-kernel-accounts]].

**The fid payer (FT-3a2).** `Proc.fid_payer` follows `account`: the record its 9P walks are charged to (ARCH 21.12 part 5, [[sub-kernel-ninep-client]]), NULL until the first walk installs it by CAS. It holds one reference, which `proc_free` drops before the account's; slots still charged keep the record, and so the account, alive past the Proc.

**The voucher maker (MM-2c).** `Proc.voucher_maker` follows `fid_payer`: what the program has set aside in vouchers over all its connections, NULL until its first one ([[sub-kernel-voucher]]). `proc_vouchers_end` gives back what is left at the last thread's exit and at exec (in `proc_exec_replace`, after the swap), whose new image does not know the numbers. `sizeof(struct Proc)` is 560.

## Data structures

`struct Proc` is 536 bytes (the `_Static_assert` in `proc.h` tells how it grew and
is the authority, not this line) and no longer
holds a page table at all — it holds a
pointer to a refcounted address space, which is what makes the vfork and
copy-on-write shapes above expressible. That extraction is the **only change in
the struct's recorded history that ever made it smaller**: 408 → 376 in one
commit, against a run of appends before and after (it is back to 392 through a
socket table and a ring-poll field, 408 with IM-2's propagating legate scope,
and 424 with the reaper's folds: `reaped_run_ns`, `reaped_kstack_peak`,
`reaped_kstack_tid`, zeroed at allocation and never inherited by rfork, which
`proc_cpu_ns` and `proc_kstack_peak` start from; 432 with thread-model C3's
`threads_lock` and `live_threads`; 456 with C5's `exec_task` and `exec_rendez`,
and still 456 with C6's `thread_budget`, in the pad after `page_budget` at
offset 364; 552 with exec's turn, `exec_builder` and `exec_waiters`, 568 with the accounts' `voucher_maker` and `login_sid`, 576 with `left_caps`, 608 with `cap_grant`, at the end). Worth naming because the struct is
otherwise grown strictly by appending, with **every** load-bearing offset
individually `_Static_assert`ed and each assert carrying the reason its field
landed where it did. `magic` is at offset 0 so SLUB's
freelist write clobbers it — a double `proc_free` reads the clobbered value
and extincts with a clear diagnostic rather than corrupting.

Notable residents: `child_waiters` (a `poll_waiter_list` that is
byte-identical in layout to the `Rendez` it replaced, which is why the #344
swap kept every following offset stable); the slot the retired `wait_active`
guard held, kept so the offsets stayed fixed, now `term_sig` and
`group_term_sig` (gcpark-b) and the u16 `note_caught` (the caught-note latch
and claim, moved out of `proc_flags` by the signal chunk's S-2,
[[sub-kernel-notes]]); `page_peak` and
`phenotype` and `shared_map_pages`, each of which fills an existing tail pad
rather than growing the struct.

The three lifecycle states are `INVALID(0)` / `ALIVE` / `ZOMBIE`, with
`INVALID == 0` asserted so a zero-initialized Proc is detectably unusable.
There is no REAPED state — by the time `wait_pid_for` returns the pid, the
descriptor is freed and its magic clobbered.

The top two bits are the final close's (2026-10-07, ARCH 7.9.1 part B,
[[sub-kernel-death]]): `PROC_FLAG_EXIT_CLOSING` (bit 31), set by
`proc_close_handles_at_exit` before its first close (and by `exits()` under
`g_proc_table_lock`, just before it drops the lock for that close; the OR is
idempotent and nothing clears it), so a kill finds an
`exits()` close terminating although it set no group exit message; and
`PROC_FLAG_EXIT_CLOSE_FORCED` (bit 30), set by `proc_group_kill` when it finds
the Proc terminating, and by `group_terminate` for a confined Proc on every
`NOTE_SIG_KILL`, which lifts the final close's hold on death. Neither is
inherited or ever cleared: both mark a Proc that is going.

Bit 11 is `PROC_FLAG_TERM_TERMINATE_PENDING` (2026-10-13), `term`'s terminate
latch, in `PROC_FLAG_TERMINATE_PENDING_MASK` with the interrupt, tty:quit, tty:hup
and pipe latches. The tty pair latches per note (2026-11-09): bit 8 is
`PROC_FLAG_QUIT_TERMINATE_PENDING`, bit 15 `PROC_FLAG_HUP_TERMINATE_PENDING`, so a latch
names one note, as ARCH 8.8.2's committed death needs. Bit 16 is
`PROC_FLAG_TERMINATE_COMMITTED` (vote 35, 2026-11-09): set by the death predicate's
compare-and-swap together with the one latch it leaves armed, never cleared, and
refused by every latch write ([[sub-kernel-notes]], "A latch's unwind commits the
death"). While it is set `proc_stop_requested` reads false, `proc_exec_claim` refuses,
and rfork's parent re-check refuses as it does for `group_exit_msg`; the swap holds no
lock, so a commit landing just after that re-check leaves a child, as a fork just before
a kill does. Bits 11, 15 and 16 became free when the caught-note latch and claim sub-fields (bits
11..17 and 22..28) left for `Proc.note_caught`. Bits 22 and 23 are
`PROC_FLAG_USR1_TERMINATE_PENDING` and `PROC_FLAG_USR2_TERMINATE_PENDING`
(2026-11-02), in the same mask, a latch each. `PROC_FLAGS_ALL` names every
flag, and a `_Static_assert` that the popcount of their union equals the sum
of their popcounts proves them disjoint at compile time. Membership in that
list is by hand, so the build's guard is `tools/check-flag-words.py`, which
derives every `PROC_FLAG_*` define from the header and fails on a shared bit
(after S-2 it read bits 12..17 and 22..28 free). Thread-model C6 took bit 12
for `PROC_FLAG_MAIN_TID` (the first thread has taken the pid as its tid; set
once by `thread_id_for`, never cleared) and bit 13 for
`PROC_FLAG_MAY_RAISE_THREAD_BUDGET` (the thread budget's raise authority,
OR-only like its page twin); free now 14..17 and 22..28.

`proc_flags` carries one bit no real Proc sets: `PROC_FLAG_TEST_FIXTURE`
(bit 29), stamped by the test link helpers (`proc_test_link`,
`proc_test_link_child`) on every Proc they splice into the table. rfork links
a child through `proc_link_child` directly and copies only the debug taint
from its parent, so the mark means exactly "a test linked this", and the test
runner's `proc_test_release_leaked` unlinks every marked child of kproc that a
failing test left behind ([[sub-substrate-gates]]). Its assert names every
flag below it.

## Concurrency

**Every acquire and release of `g_proc_table_lock` is `proc_table_lock_acquire` /
`proc_table_lock_release`** (the poll chunk, 2026-10-28,
[[chg-2026-10-28-poll-hook-walks]]): the holder is recorded, a release by a
thread that did not take the lock through the wrapper extincts, and every
release drains the walks the holder OWED while it held the lock
([[spec-poll-owed]]). `proc_wake_or_owe` is the call at every walk of a Proc's
`child_waiters` (reparent, exit-notify, exec-replace, the birth hold, job
stop/resume) and of its notes queue: under the lock it chains the list's record
on the holder's chain; outside it walks at once. The release begins each owed
walk under the lock (a bookmark at the head) and finishes it after the drop, so
a release may RETAKE the lock: no caller holds a lock ordered after it across a
release. The reap (`proc_unlink_child`) cancels a Proc's two records under the
lock; `proc_free` extincts on a record still chained and waits (yielding the
CPU) until no walk's bookmark is on `child_waiters` or the notes poll list --
the pin that replaces the lock's coverage of the walk. The corona join converted corona's raw sites (the SQPOLL ticket's
charge and release walks, `proc_console_renderer_held`, `proc_pts_interaction`;
[[chg-2026-10-29-aux-corona-join]]), and `tools/check-lock-helpers.py` fails any
mention of `g_proc_table_lock` outside the two wrappers bar its definition and an
`__atomic_load_n` of its word. The lock is statically initialised, so a
`spin_lock_init` of it -- like a store to `.value` -- would release it, and fails.

Two locks. [[lock-proc-table]], `g_proc_table_lock`, file-static in `proc.c`
and exposed only as an acquire/release pair, guards the children lists, the
`parent` pointers, the ALIVE→ZOMBIE transitions, the exit status/msg, the
`sid`/`pgid` mutations, the report latches, the console-role pointers, and
`g_init_proc`. Each Proc's [[lock-proc-threads]] (thread-model C3) guards its
thread list, `thread_count`, `live_threads`, `loom_sqpoll_count`, every
`THREAD_EXITING` commit, the debugger's focus and the per-Proc walks. The group
claim is written under both, so a reader under either is exact; so is exec's
claim (`exec_task`), which the death predicates also read lock-free with
ACQUIRE. A spawn admits its new thread in one hold of the thread lock
(`proc_thread_admit`: the group claim, the exec claim, the budget, the link),
so the thread budget is exact and no thread joins a group whose claim is set
or that an exec holds. Every charge against the budget goes through one
predicate, `proc_thread_room_locked` (exempt, or `live_threads +
loom_sqpoll_count < thread_budget`).

Everything else on a Proc is either (a) written once before the Proc runs at
EL0 and read plainly thereafter (identity, `stripes`), (b) an atomic RMW
because it became multi-writer (`proc_flags`, once the SAK kthread started
mutating the console bit from a different thread than the owner), or (c)
guarded by a *different* lock — or, for the I-32 page/VMA/shared-map
counters, (d) **no longer on this structure at all**. Those three moved to the
address space with the mapping list they account for, and their arithmetic is a
compare-and-swap loop that assumes no lock, because the uncharge runs where the
pages actually free — reachable from a handle close, which holds no
address-space lock. What [[lock-vma]] still buys is the *cap decision*: held
across check-then-charge it makes the bound exact against another charge on the
same address space, and charges from outside it can overshoot by at most the
smaller. A floor, not an accountant -- though a refund past the floor is now
counted ([[sub-kernel-addrspace]]), and the `resource.*` tests that park a count
by hand put back the value they found rather than zero.

The child cap is the deliberate exception: it reads under the table lock and
the increment happens at a later, separate hold, so it carries a bounded
TOCTOU overshoot of at most `ncpus-1` concurrent spawners. (The thread
budget's own early check, before a spawn allocates, is only a fast refusal;
admission decides it exactly, above.)
That is stated in the code as acceptable *for a floor* — a bound, not an
accountant.

## Invariants enforced

- [[inv-i1]] — a child gets a *cloned* Territory (`territory_clone`), never
  a shared one; `RFNAMEG` is unimplemented, so per-Proc namespace isolation
  holds by construction at this layer. **This survived the address-space
  sharing intact, and that is the flag word earning its keep**: `RFMEM` shares
  memory and nothing else, so two Procs on one address space still hold two
  independent namespaces.
- [[inv-i44]] — an address space now outlives any single Proc and is
  reference-counted, so this file's contribution is the three-shape decision
  above plus the reference discipline around it. The teardown moved with it: the
  VMA drain happens at the address space's last drop, not at Proc free, which is
  what makes the vfork release comparison safe against recycling
  ([[sub-kernel-death]]).
- [[inv-i32]] — the four axes charged here (pages, VMAs, shared-in pages,
  children/threads) plus the unforgeable `PRINCIPAL_SYSTEM` exemption. B-1a'
  (2026-09-23): the page axis's DEFAULT is the user pool --
  `proc_default_page_budget()` = `proc_page_budget_hard_max()` =
  `capacity_pool_pages()` (RAM minus the TCB reserve, sized once at boot;
  [[sub-kernel-addrspace]]) -- seeded at `proc_init_fields` (the one
  chokepoint: kproc and every `proc_alloc_in`, which matters because `KP_ZERO`
  would otherwise leave a zero budget that refuses every charge), copied by
  `rfork_internal`, and bounded by the same figure in
  `proc_spawn_budget_resolve` (over it is refused for everyone, never clamped;
  a raise past the parent's own still needs `PROC_FLAG_MAY_RAISE_PAGE_BUDGET`;
  a reduction never does). `PROC_PAGE_MAX` (65536, the old 256 MiB default)
  and `PROC_PAGE_HARD_MAX` (the old 4 GiB cap) no longer exist: the cap is the
  CONFINEMENT mechanism a parent narrows a child with, and the memory-bomb
  floor is the pool, shared by every non-exempt Proc. Two names for one
  figure because they are two decisions -- what a Proc starts with, and what a
  spawn may raise it to -- that happen to coincide.
  The thread axis (thread-model C6, ARCH 7.3.5) has the same shape:
  `thread_budget`, defaulting to `proc_default_thread_budget()` = min(4096,
  `proc_thread_budget_hard_max()` = `capacity_pool_pages() /
  THREAD_POOL_PAGES`), seeded at `proc_init_fields` (after `capacity_init`,
  so the pool is sized), copied by `rfork_internal`, decided at spawn by
  `proc_spawn_thread_budget_resolve` and stamped by the spawn thunk before
  EL0 ([[sub-kernel-syscall-dispatch]]), enforced by
  `proc_thread_room_locked`. `PROC_THREAD_MAX` (256) no longer exists. The
  budget confines threads per Proc; the memory they cost is the pool's
  ([[sub-kernel-thread]]). `kernel/test/test_resource.c` holds the per-axis
  floor tests (`resource.*`: the exemption, the page, child and thread caps,
  the spawn budgets). Regressions: `resource.thread_cap_ok`,
  `resource.thread_admit_exact`, `spawn_cwd.thread_budget_resolves` (its
  rfork leg pins the inheritance).
- The I-2 capability strip — `& ~CAP_ELEVATION_ONLY` on every fork, the Linux
  `clone` included (`rfork_forked_with_caps` with `caps_mask = CAP_ALL`): a clone
  inherits the parent's full set, but the elevation bits are stripped
  unconditionally, so monotonic reduction holds on the phenotype path too.
- I-43 — `proc_exec_replace` commits the new image's phenotype (above): it sets
  the ABI *shape* the process presents and confers no authority. The decision is
  the resolver's and the dispatcher's; this file only *stores* it, in the
  infallible region, so shape and address space flip together.
- I-22 — `proc_apply_identity` extincts on an attempt to *stamp*
  `PRINCIPAL_SYSTEM` or the INVALID sentinel, so the TCB identity cannot be
  reached from the spawn path; identity confers no caps.
- [[inv-i33]] — `exe_path` is a ref-held `Path` that nothing resolves
  through; NULL is a valid state.

## Error paths

`proc_alloc_in` returns NULL on any allocation failure (each rolling back
through `proc_free`). `rfork_internal` returns `-1` uniformly: over the
child cap, narrowed-allowance parent, or any allocation failure.
`wait_pid_for` returns `-1` for no-match **and** for "this Proc is
group-terminating" (a `SLEEP_INTR` unwind) — the caller cannot distinguish,
which is correct because in both cases the right move is to stop waiting.
`WAIT_PID_NOTEINTR` (-2) is kept distinct because there the right move
differs: `viv_wait4` answers it with `EINTR`, checked before its `ECHILD`
line, so the guest retries rather than concluding it has no children.
The POSIX cores use `-T_E_ACCES` for every EPERM contour (`-T_E_PERM` would
alias the bare `-1` sentinel), `-T_E_SRCH` for no-such-process,
`-T_E_INVAL` for a negative pgid. A spawn that names a group nobody in the
session runs in answers `setpgid`'s `-T_E_ACCES`, which is also what a program
that may not be run answers: a caller that must tell them apart asks one of the
two again ([[sub-pouch-process]], [[sub-libthyla-rs]]).

Contract violations extinct rather than returning: `proc_free` of a
non-ZOMBIE Proc, with live threads, or with live children; `rfork` with a
non-`RFPROC` flag; a `proc_mark_*` on a non-ALIVE Proc; `proc_apply_identity`
with an out-of-range gid count.

**Where a child's session and group are decided.** In the `g_proc_table_lock` hold
of `rfork_internal` that links the child, for every fork and spawn. `setsid` writes
both words under that lock, so a copy taken outside it could pair the old session
with the new group: one group in two sessions, which `proc_setsid` exists to
prevent. Until 2026-12-22 the copy was taken outside. `spawn_job.where_its_parent_is`
moves the parent just before the link, with `proc_rfork_test_set_link_hook`.

A group the spawner names (`SPAWN_EXT_JOB`, [[dec-2026-11-13-spawn-job]]) is judged in
that same hold by `setpgid`'s question, a live member in the parent's session, so the
group cannot lose its last member between the answer and the link. A refusal rolls the
child back before anybody could see it: no number is answered (the ids drawn for it are
spent), and no handle, page or child count is left. The terminal's foreground group is written after the link, in the
same hold, under `g_pts_lock` ([[lock-proc-table]] before [[lock-pts]]); the terminal's
watchers are woken after both are released, and the child's first thread is made ready
after that. Tests: `spawn_job.*`.

## Performance

The DFS walkers are O(procs) and run under a global IRQ-off lock, which is
fine for the paths that use them (death, `/proc` reads, the pgrp fans) and
would not be for a hot path — none exists. The orphan rule's walks are
O(procs) *per candidate group*, explicitly justified in the code by death
not being hot. `proc_alloc_in`'s fallible-first ordering costs nothing;
`wait_pid_for`'s re-scan per wake is O(children), bounded by
`PROC_CHILD_MAX`.

## Prosecution

- The `rfork` ledger: every field is inherited, freshened or stripped
  *deliberately* — a new `struct Proc` field silently defaults to
  KP_ZERO-fresh, which is the safe direction for authority but the **wrong**
  direction for anything POSIX expects to inherit (the `sid`/`pgid` pair is
  the worked example of a field that had to be added to the inherit block).
- **The exec ledger is the same obligation on a different axis, and it is
  enumerated by WHO RE-ARMS.** A new per-process field holding an address into
  the image, or a disposition installed by it, must be reset at image
  replacement. The ones that bite are the ones another mechanism restores
  unconditionally — the hardware debug slots are re-armed from their counts at
  *every* context switch, so a slot left set is not stale, it is actively
  re-installed into the new image forever.
- **Exec's aloneness bounds threads, not processes.** Any argument that reaches
  for it as an exclusivity guarantee owes a check on whether the racer is a peer
  thread or another process. It has been misread in that direction once already,
  in a comment that stood for the life of the feature.
- The elevation strip is unconditional and must stay so; `caps_mask` alone
  cannot enforce it.
- The `proc_flags` never-inherited rule is what stops a remote-login chain
  from inheriting the local-console trust anchor. A new flag added to the
  word must be atomic-RMW (the word is multi-writer since the SAK) — the arm-6
  `PROC_FLAG_SESSION_HANGUP` (bit 19, set by `proc_arm_session_hangup`'s
  `__atomic_or`, under the table lock and only while the machine is not closing:
  [[sub-kernel-power]]) is the latest: stamped in the spawn thunk right after
  `proc_setsid` makes the child a session leader, never copied by `rfork`, and
  read on the death side by [[sub-kernel-death]]'s session hangup.
- `PROC_FLAG_POWER_KEEPER` (bit 28) is set by `power_keeper_open` alone, on the caller itself, and
  not inherited. It gives no authority: it puts the process's log lines on the screen
  ([[sub-kernel-cons]]).
- `login_sid` has two writers, both under the table lock: `proc_arm_session_hangup`,
  only where it is still 0, and `rfork_internal`, which copies the parent's in the
  hold that links the child. Another one would be a way out of a login session, and a
  program that outlives its session keeps the console and the home
  (`spawn_job.a_login_ends_all`).
- `wait_pid_for`'s register-then-observe: the waiter registration and the
  no-zombie scan must stay in **one** critical section. `await_child_release`
  (the vfork suspend and the held spawn's birth wait) carries the same rule,
  and every write of the birth-hold mark wakes `child_waiters` under the lock,
  or a held spawn strands. Its sleep must stay death-only: a latch a peer can
  revoke must not return a parent early (DEBUG-FS-DESIGN 5g).
- The I-32 charge helpers hold **no** counter state here; they route to the
  address space and decide only exemption. A caller that charges without
  [[lock-vma]] does not corrupt the count — the compare-and-swap prevents a lost
  update — it degrades the *cap decision* to a bounded overshoot.
- `proc_find_by_pid` returns an **unrefcounted** pointer
  ([[seam-proc-find-no-refcount]]) — safe today only because every consumer
  either holds the table lock across its use or lets only *values* escape
  (`proc_peer_snapshot_by_stripes` is the model to copy; `proc_child_snapshot_by_stripes` takes the same
  fields of a living direct child, found in the parent's own list inside that one walk).

## Seams

- [[seam-rfork-flags-unimplemented]] — **seven** of the nine Plan 9 rfork flags
  now extinct; `RFMEM` was implemented by the fork arc and each of the rest is
  reserved to make its own case rather than inheriting approval from that one.
- [[seam-proc-find-no-refcount]] — no Proc refcounting; lookup returns a
  bare pointer.
- [[seam-legate-member-sweep-race]] — a member spawned racing the legate
  teardown walk is missed (benign: unelevated).
- [[seam-sak-revoke-note]] — the SAK revoke has no note of its own.

## Caveats

- **`proc_free` is not the only teardown.** Since #926/#68 the handle table
  is normally closed at *exit* and `proc_free`'s `handle_table_free(NULL)`
  no-ops; `proc_free` remains the real close only for the direct
  `state=ZOMBIE; proc_free()` rollback and orphan paths. Reading `proc_free`
  alone gives the wrong picture of when a Proc's fds shut. See
  [[sub-kernel-death]].
- **`thread_count` is not "live threads".** It counts threads not yet freed:
  the live ones plus each peer that has exited and whose last switch-out has
  not yet been completed and freed ([[sub-kernel-thread]]), at most one per CPU
  ([[inv-i48]]), so a Proc can briefly show `thread_count > 1` with zero live
  peers. Mistaking one for the other was #68 round-2 F2 ([[fnd-68-r2-f2]]), and
  the other way round it let exited peers fill the thread cap (then
  `PROC_THREAD_MAX`, 256) while they waited for a reaper: OpenRCT2 froze at 256 (OPEN-BUGS 2026-10-19 15:03Z).
  The cap charges `live_threads`, not `thread_count` (vote 7, 2026-10-22): a
  joiner is woken right after the exit commit, before the free, so a Proc at
  the cap that joined a thread can start another at once ([[inv-i32]]). The live count is `proc_count_live_peers_locked`. Main, the oldest
  thread not exiting, is `proc_main_thread_locked` -- the last such thread on
  the head-inserted list, never the head -- shared by the debug surface's
  default thread ([[sub-kernel-devproc]]) and the caught-note pick
  ([[sub-kernel-notes]]).
- **`sizeof(struct Proc)` has been wrong in the reference doc since P2.**
  The absorbed `14-process-model.md` asserted 296.
- `proc_set_exe_path` takes the table lock — added by V-4c-3 F1 after the
  original justification enumerated only *writers* and was silent on the
  cross-Proc `/proc` reader the same commit introduced. A lock the writer
  never takes cannot serialize anything.
- **`proc_setsid`'s comment describes work it does not do, for a case that
  cannot occur.** It says that once the pts registry exists the call "also
  clears any binding owned by the OLD session iff the caller was its leader
  (wired at PTY-1d)". The registry exists, PTY-1d landed, and `setsid`
  touches no registry state — nor does it need to, since a session leader's
  group id is pinned equal to its pid and `setsid` refuses exactly that
  caller, making the stated condition unreachable. The property the design
  relies on holds by a different mechanism entirely; see [[sub-kernel-pts]]
  and task #69.

## Process owners and asynchronous pins (AS-2a)

AddrSpace total lifetime references now include kernel descriptor pins. Image
join/stamping and last-driver VMA quiescence use `addrspace_owner_count`, which
counts only constructor/Proc owners. A pending cleanup is not a competing image
mapper and cannot suppress final device reset. Actual shared Procs retain their
ordinary sharing/elevation behavior. Final owner release drains VMAs before its
total reference is dropped; kernel pins retain only the descriptor/account.
See [[sub-kernel-addrspace]] and ASYNC-SERVICE-SELF-REVIEW.md for lifetime proof
and native sharing/device tests. Private Loom is not activated here.

## The Proc name has one alphabet (2026-11-12)

`proc_set_name` stamps `Proc.name` with the basename of the exec path. The
name is printed raw into text that is read by line and by column
(`/proc/<pid>/status`, `/ctl/procs`, the console), and a file name may hold
any byte but `/` and NUL. A newline in it would forge a `state:` line in
`status`, a space a column in `/ctl/procs`, ESC a terminal command. So the
stored name holds only the printable ASCII graphics (0x21 to 0x7e), and every
other byte of the basename is stored as `?`. The substitution is at the one
writer, so no reader has to escape. Only the label changes; the file the Proc
runs is the one it was given. Witness: `devproc.read_status_format`'s
`proc_set_name` leg (a space, a newline followed by a forged `state:` line,
ESC, DEL, high bytes and a tab all store `?`; `!` and `~`, the first and last
graphics, are kept), and `tools/interactive/ps-many.exp`, which runs a copy
of `sleep` named `a b` and reads `a?b` in `status` and in `ps`. A bug fix
taken under the operator-away grant; ratification owed.

## The state word (2026-11-12)

`proc_state_word(p)` is the word `/ctl/procs` and `/proc/<pid>/status` show
for a Proc's state: `ALIVE`, `ZOMBIE`, `INVALID`, and `STOPPED` for an ALIVE
Proc with `job_stop_req` set and no `group_exit_msg`. It replaced a
`state_name` copy in each Dev and devctl's `procs_state_name`, which had the
two files disagree about a job-stopped Proc. The debugger's stop is not shown
(I-39: it is the debugger's own view), and a dying Proc is not stopped to any
reader (DEBUG-FS-DESIGN 5g; [[sub-kernel-jobctl]]). Both flags are read
atomically; the caller pins `p`, which both callers do by formatting inside a
`proc_for_each` walk. `proc.dying_takes_no_stop` asks it of a live and a
dying Proc with the same flag set.

## Provenance

[[chg-2026-08-15-proc-lineage]] is the re-sweep after the LINEAGE arc: the
address-space extraction, the second accepted rfork shape, and the three-shape
creation decision.
[[chg-2026-09-05-proc-pheno-fork-exec]] brings it current through the phenotype
fork+exec work: `rfork_forked_with_caps` (the Linux clone), the PHENO_LINUX
note-mask inheritance (#127), and Design D's phenotype commit in
`proc_exec_replace`.
[[chg-2026-10-05-signal7-list]] made `wait_pid_for`'s park end for a caught
note to a Linux `wait4` (`WAIT_PID_NOTEINTR`; witness
`rendez.caught_note_ends_wait4`).
Thread-model C6 (2026-10-27): one id space for pids and tids (`proc_id_alloc`,
`rfork_init`, exec moves the pid) and the per-Proc thread budget.

## Terminal ownership observations

`proc_pts_interaction` takes the lifecycle lock and calls the pts core under it.
`proc_pts_live_locked` uses an iterative lineage walk and returns a borrowed live
Proc only for the current lock interval. No observer stores a Proc pointer.
The setsid/setpgid, exec and ZOMBIE hooks invalidate nominations or retire roles
before publishing the corresponding process change; [[sub-kernel-pts]] owns the
contract. Allocation and user copies remain outside lifecycle.

## proc_free and the phenotype's socket cache (2026-09-29, NP-5)

`proc_free` releases the Linux socket table with `viv_socktab_free` instead of a
bare `kfree`: since NP-5 a row may hold a cached readiness Spoor (a netd fid),
so the table is no longer reference-free. The exit close already reset it
([[sub-kernel-death]]); what `viv_socktab_free` catches is the direct
`state = ZOMBIE; proc_free()` paths that never ran that close, whose cached
Spoors it clunks with the same Tclunk the `handle_table_free` beside it sends.

## AS-2b admission (October 4)

proc_service_snapshot_by_stripes matches ALIVE, permanent stripes and the exact
pinned AddrSpace under the process-table walk lock. Exec swaps its image under
that same lock; keeping a Proc identity cannot let an old ring sample the new
image. Only immutable identity/provenance values escape. The direct snapshot
requires a lifetime-safe caller and supports legacy synchronous opens. Scope
publication still needs its own exit/exec/abort latch; this helper is no substitute.

## Private ring sharing and fork exclusion

proc_alloc_in uses addrspace_try_ref under the AS lock. Any private-ring guard
refuses a new process owner; the unpublished Proc keeps as NULL and follows
normal rollback, balancing creation/destruction. Existing kernel descriptor pins
alone do not block sharing. Private setup is still inactive.

## A note aimed at one thread

`proc_note_thread` sits beside the caught-note walk because both hold `threads_lock`
and rouse under a thread's `wait_lock`. `proc_note_direct_rouse` is the same rouse for
a disposition that has just become terminate: it walks under `threads_lock` and takes
every thread but the caller with a nonzero word. Neither takes `q->lock`, which ARCH
7.3.1 keeps apart from `threads_lock`. The mechanism is in [[sub-kernel-notes]].

## Private worker accounting tickets

`proc_sqpoll_ticket_charge` resolves permanent creator stripes and the retained
original address space under `g_proc_table_lock`, refuses dead/terminating images,
and checks and counts the creator's thread budget under the creator's
`threads_lock`, taken inside the table lock ([[lock-proc-threads]]): the same
`proc_thread_room_locked` the public SQPOLL charge and every thread admit use,
so live threads plus workers stay under `thread_budget`
([[sub-kernel-loom-bridge]]). Its eight-byte
kernel-owned ticket starts empty and cannot be copied or overwritten while held.
`proc_sqpoll_ticket_release` consumes it under the same lock, matching stripes
without requiring the old image: exec does not reset the Proc's counter. Reaping
the creator makes release a no-op on process counters, never a lookup by recycled
address or PID. Repeated release of the same retained ticket is harmless; a fresh
charge requires that all prior ticket users have returned. The owner must keep
storage alive until actual worker retirement. No wait, allocation or callback.

The private runtime consumer remains gated. Legacy synchronous Loom continues
using its existing charge API. Tests: actual-source ASan/UBSan,100 pthread
admission/refund schedules, eight intended mutants and the expanded native
`proc.stripes_smoke` fixture including real Proc destruction. Fresh boot1830/1830;
broad SMP/UBSan matrix remains owed for this primitive.

## The private ring latch at image replacement (2026-10-07, AS-R9)

`handle_private_exec_latch(p)` is called from `proc_exec_replace`, two lines
before `old = p->as; p->as = nas;`, and the position is the whole content of this
entry. Measured on the function body rather than read off a design doc: the
proc-table lock is taken at the top of that block (`spin_lock_irqsave(&g_proc_table_lock)`)
and released after the swap, so the latch runs **under that lock with interrupts
off**. That is why it must be infallible and leaf-only -- the swap it precedes
cannot be unwound, and nothing under this lock may sleep.

The descriptor removal and the waiter wake are NOT here: `handle_close_on_exec`
does both, and the exec syscall calls it directly -- outside
`proc_exec_replace` entirely and so outside this lock, where a wake is allowed to
sleep. [[sub-kernel-handle]] owns the latch's contract and the reason
the two halves sit on opposite sides of the commit point; [[sub-kernel-loom]]
owns the ring side. What belongs on this dossier is only that the exec path calls
it, exactly where, and under which guarantee -- the enumeration above is by *who
re-arms this*, and a latched ring is the case where nothing re-arms but the
descriptor outlives the image it was admitted against.

The private runtime consumer remains gated: no syscall reaches
`loom_create_private`, so this path is reachable today only from the kernel
tests.
