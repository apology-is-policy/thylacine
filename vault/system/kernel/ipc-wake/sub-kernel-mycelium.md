---
id: sub-kernel-mycelium
type: sub
parent: moc-kernel-ipc-wake
title: "mycelium — offer and claim, how an open file crosses between processes"
code: ["kernel/mycelium.c", "kernel/include/thylacine/mycelium.h", "kernel/test/test_mycelium.c", "usr/mycelium-probe/src/main.rs", "usr/mycelium-probe/Cargo.toml"]
audit: hard
guarded-by: [inv-i5, inv-i32]
validated-by: [spec-mycelium, spec-handles, gate-smp]
locks: []
created: 2026-12-22
updated: 2026-12-30
---
## Purpose

I-4's second road. A process offers open files on a hypha it holds, and a holder of the
other end claims them (ARCH 18.6; `docs/BROWSER-IPC-DESIGN.md` section 6). It backs
`SYS_OFFER` (144) and `SYS_CLAIM` (145), the second of which also drops. The message that
carries the number is an ordinary one: [[sub-kernel-hypha]] knows nothing of what is in it.

## Contract

- `mycelium_offer(p, end, f, n)`: the number, positive and never given twice on that hypha,
  or an errno with nothing changed. `end` needs the write right. Each file needs
  `RIGHT_TRANSFER`, every right that is to be passed on, a Dev with `offer_kind`, and a size.
- `mycelium_claim(p, end, number, w, n, cloexec, got, told)`: all files or none, in one hold of
  the claimer's table and the box. Called with no spinlock held. `end` needs the read right. Each new handle has exactly
  the rights asked for. A file that is not what its entry accepts answers `-T_E_INVAL` with
  `told`, and the array says what every file is. `-T_E_NOMEM` also for the record of a claim. After any
  refusal the offer waits on.
- `mycelium_drop(p, end, number)`: for a holder of the end it waits at, or for the table
  that made it. Another holder of the maker's end gets `-T_E_NOENT`.
- An offer ends exactly once: by a claim, a drop, its maker's table letting go of the
  maker's end, or the last close of the end it waits at. The third covers a close, a dup
  over it, a swap, close-on-exec and an exit alike.
- 1024 files may wait at one end, and 65536 in all the offers of one table. The second bounds
  the records, which no limit counts: at most 64 bytes a file, 4 MiB for a process. A table
  finds a record through 128 buckets.

## Mechanism

**The box.** `struct offer_box` is what waits at the two ends of one connection. The Dev that
has the connection keeps it (`Dev.offers`), here `struct hypha`. It has its own lock, so an
offer never waits for a message being copied.

**One way out.** Whoever takes an offer off its box, under the box's lock, owns it and hands it
to `mycelium_release`. A claim is no exception: the new handles take references of their own
and the offer's go as they do when it is dropped.

**Release is a loop over a list.** The last descriptor of a file may close there. When the file
is an end, what waited at it joins the list BEFORE its `fd_close` runs, so the close finds an
empty box and nothing nests. A program chooses how long a chain of ends inside ends is, and it
chooses it for whoever closes the end the chain waits at, so the loop yields: every 64 files, or
every 4096 pages they held, whichever comes first (a file counts as 64 pages). One file is given
back whole, 32768 pages at most.

**The maker's last handle.** Every file that can carry or be an offer has `Dev.held`, so its
slots form a complete ring ([[sub-kernel-handle]]), and the slot that leaves a ring of one is
the table's last. `mycelium_left_locked` runs in that same hold: no peer thread can offer on
the end between the vacate and the sweep. The exit path has no rings to ask and sweeps for every
slot. `offer_box_shut` extincts if an offer has outlived its maker's end.

**Who pays.** `struct offered` is a table's record of one file that its offers name, however
often. While a slot names the file too, the slot pays. When the last slot goes the record turns
`loose` and the pages stay counted, in `held_loose`; a slot that comes to name the file takes
them back. The last offer's end gives a loose record's pages back, after they are free.

**A claim that needs more room.** The claimer's table may have to grow by a block
([[sub-kernel-handle]]), and no lock may be held to allocate one. The attempt that finds no
room has changed nothing: it answers `-T_E_AGAIN`, `mycelium_claim` drops both locks,
`handle_group_grow` makes the block, and everything is asked again. By then the claimer may
have closed its end, a peer may have claimed or dropped the offer or taken the numbers, and
the answer is that of the last attempt. So a claim is still one step, as [[spec-mycelium]]
has it.

**A claim looks twice** (MM-2, 2026-12-24). The claimer pays for the files on its own account before
the maker stops, and the record of a claim is allocated, which no lock may be held for
([[sub-kernel-retention]]). The first look, under the table's lock and the box's, judges the offer
and names the maker's claim on each file. With the locks dropped, `retain_from` makes the
claimer's own from those names: the files may be gone by then, and what the names keep is not.
The second look installs, and asks everything again. Between the two the claimer holds the end's
Spoor, and the second look wants the same box and side at the same handle: a number is unique in
one box only, so another end at that handle could have a different offer under it. A file that the
table names already, in a slot or an offer, needs no new claim (`handle_group.enters`), and what
was claimed for nothing is settled at the end.

**A release settles for the maker.** `file_release` names the maker's claim while the record of the
file stands, and settles it only if the table names the file no more. The maker's Proc may have
ended meanwhile: the claim keeps its account.

**The table outlives its Proc** while an offer it made is being released elsewhere: each offer
holds a reference on it. `handle_table_put` is the one place that frees a table.

## Data structures

`struct offer`: link, maker (`by`), number, and for each file the Spoor and the rights offered.
It holds one reference and one descriptor's count of each file, so an end that is only offered
is open. `struct offer_box`: for each end the queue, its tail, the files in it and `closed`; one
row of numbers for both. `struct handle_group` is a claim's room for one walk of the table.

## Concurrency

Lock order: a handle table's, then a box's, which is a leaf (`spin_leaf_enter`). Never two
tables' at once: a claim installs under its own table's lock, and the maker's books are
settled after it drops. Between the two the maker pays for a moment longer, never less.
An offer's own records are added after the box is unlocked, still under the table's lock, so
that a peer's claims do not wait for up to 256 lookups. The offer can be claimed by then but not
released: the release needs that lock for the first record.
`offered_drop` runs before the clunk, because another file may take the Spoor's address after it.

## Invariants enforced

I-4 (b), with [[spec-mycelium]] for what ends an offer and that no loop of them stays, and
[[spec-handles]] for kinds and rights. I-6, rights only shrink: `claim_accepts` and the offer's
check. [[inv-i5]]: only a Spoor whose Dev has `offer_kind` passes that check, so no hardware,
Loom or account handle does. [[inv-i32]]: a table pays for what its offers keep.

## Error paths

An end that is offered on itself closes when its last handle goes: `handle_fd_left` closes the
file first and releases the offers its table made there after, so the queue is freed while its
pages are still counted, and not the other way round.

The errnos are in `docs/BROWSER-IPC-DESIGN.md` 6.4. No `pipe` note goes with `-T_E_PIPE`. When the
answer cannot be copied out after a claim, the handler closes the new handles, by number and
object, and answers `-T_E_FAULT`: the group is gone.

## Performance

One close that ends the offers of 31,775 files took 9.2 ms (2026-12-22, once, a guest of four CPUs
on the Mac under HVF with a second guest beside it). It yields on the way. Offer and claim are not
measured. An offer allocates its record and one entry for each file, most of which go back
at once. A claim walks the claimer's table once for each attempt, whatever the size of the group,
with both locks held. Each growth brings 128 numbers, so 256 files need three attempts at
most, unless peers take numbers meanwhile. Finding a number walks the queue, oldest first.

## Prosecution

- An offer is taken off its box under the box's lock, by one caller, and released by that one.
- Nothing in `mycelium_release` may lead back into it with work to do.
- `Dev.offer_kind` is I-4's opt-in. A Dev may have it only when its last close waits for no other
  process and the file reaches nothing but itself (document 6.3). `mycelium.opt_in` counts them.
- Every place where a slot stops naming a file goes through `held_leave_locked`, or sweeps
  itself as `handle_table_free` does. A new one that does neither leaves offers behind.
- Every place where a slot starts naming one goes through `ring_join_locked`, or the pages of a
  loose record are counted in both places.
- The offer's descriptor count goes only after the claimer's slots have theirs.
- After `box_unlock` in an offer, the offer may be claimed, and once the table's lock drops, freed.
- Nothing may be held across `mycelium_release`: it yields.
- A claim that fails must leave the array alone unless `told`.
- Nothing an attempt has seen is used by the next but the claims made from the first look, which stand
  on no file, and `-T_E_AGAIN` never leaves
  `mycelium_claim`: for an offer it means a full queue.
- `handle_table_put` stays the only `kfree` of a table.
- `file_release` names the maker's claim before the file closes: a waterhole that is shut has none.

Tests: `mycelium.*`. On the device, `/mycelium-probe`, which joey runs at every boot: two native
programs over a hypha, with messages, a claim that is refused in three ways and then taken, an
offer that ended with its maker, and a child that is ended. It starts the child plain and
confined (no root, no capabilities, no environment, one thread, a page budget) and asks each for
eleven things: a path, a relative path, the environment, a program, a child, a second thread,
shared and private memory over its budget, the system console, a capability, and a session with a
file server that it plays itself over two pipes. The plain one must reach them all and the
confined one none. Neither may write or pass on the memory it was given for reading, nor open the
file it was given again, whose control is a directory in the parent. Under the names of the
browser's two processes the same program asks from their place instead (`page.rs`,
[[sub-webkit]]); joey never starts it so. A third leg kills a parent and waits for its confined child to
be gone.
The probe starts itself once with a variable in its environment, so that the confined
child has something to be without, and also sends files with the library's combined calls,
where a refusal on either side must leave no offer behind.

## Seams

- If offers may ever outlive their maker (their claims would), the refusal of loops has to come
  back with that: `mycelium_buggy_no_rules.cfg`.
- With MM-2 the records become `CLASS_META`.

## Caveats

A message can be read after the offer it speaks of has ended. A receiver handles a failed claim
in any case.

## Provenance

`docs/BROWSER-IPC-DESIGN.md`, votes of 2026-12-22 (handoff 067, B-4 stage 5):
[[dec-2026-12-22-b4-hypha-waterhole]], [[dec-2026-12-22-b4-no-loop-rule]].
