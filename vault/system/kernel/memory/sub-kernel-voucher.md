---
id: sub-kernel-voucher
type: sub
title: "Vouchers -- memory a client sets aside for the server of one connection"
parent: moc-kernel-memory
code: [kernel/voucher.c, kernel/include/thylacine/voucher.h, kernel/test/test_voucher.c]
audit: hard
guarded-by: [inv-i32]
validated-by: [prose]
locks: []
hazards: []
abis: [abi-memory-account]
design: ["docs/SHARED-MEMORY-ACCOUNTING.md"]
created: 2026-12-24
updated: 2026-12-25
---
## Purpose

A server allocates for its clients: tapestryd makes the buffers a window draws in. Whoever asked
for that memory should pay for it, and a server must not be able to charge anybody who did not. A
voucher is how a client says so: pages of its account, set aside at its end of one /srv connection,
which the server at the other end may allocate from. Sections 5, 13 and 17 of the design.

## Contract

- A voucher has no handle. Its name is a 64-bit random number, never 0, which the client sends on
  the service's own protocol. The number alone does nothing: it is looked up on the connection
  whose server's end the caller has, and the caller must be the Proc that posted the service.
- `voucher_make` reserves on the payer's whole chain or on none of it, and is refused past a limit
  that somebody set, or by the pool. The pages are the pool's from then until they are given back or
  the block that took them is freed, so no client spends the TCB's reserve through a server.
  Eight live vouchers to a program on one connection, 64 to a connection. What a program has set
  aside on all its connections, drawn and not yet spent included, stays within its page budget;
  the TCB is exempt, as from the budget itself.
- `voucher_draw` takes all the pages a call needs or none. They are the call's from there on: a
  close, an exit or the connection's end gives back what is left in the voucher and not those.
- `funding_spend` turns a block's pages from reserved to used in one hold of the tree lock.
  `funding_end` ends every draw. What was not spent goes back to the voucher if it is still there,
  and to the account if not.
- A voucher ends by its maker's close (which must name the account that pays), at its maker's exit
  or exec, or with the connection. What it paid for stands, and is charged until it is freed.
- The calls: `VOUCHER_CREATE`, `VOUCHER_CLOSE` and `ALLOCATE_FUNDED` ([[abi-memory-account]]).

## Mechanism

The list sits in `struct SrvConn` ([[sub-kernel-srvconn]]). The core knows neither connections nor
devices: `conn_end_get` in `syscall.c` finds the connection behind a descriptor. A client's end is
the byte connection it opened, or any file of a 9P session over one, because that is what a program
of a session has. A server's end is an accepted connection in the hands of the Proc whose stripes
the connection was made with.

`ALLOCATE_FUNDED` asks everything `SYS_DMA_CREATE_WEAVE` and `SYS_DMA_CREATE_GPU_BO` ask of the
caller, then the voucher's questions. The object is made without charging anybody
(`kobj_dma_create_funded`, [[sub-kernel-hwcap]]), the handle is installed, and only then are the
pages spent, so that a table with no room gives the voucher all of them back. The call keeps a
reference meanwhile: a sibling may close the handle first. The server keeps what it makes, so the
handle is a claim on the SERVER's account: past a limit there the answer is `REASON_RETENTION_LIMIT`
and the voucher is whole again; without a slot or memory for the handle it is `REASON_METADATA_LIMIT`.

What is set aside for an object is what the object takes: `kobj_dma_plan_pages` has the block sizes
of `dma_create_body`, the tail's own power of two included.

`struct voucher_maker` stands for the program: `Proc.voucher_maker` is set by its first voucher and
let go at its exit or exec, and an exit without one walks no connection. With one,
`srvconn_vouchers_end` walks every connection of the machine under the registry lock and takes that
maker's off; they end after the unlock. It counts the pages the program has set aside. Each voucher
and each draw holds a reference, because a server may still be allocating when the program is gone.

## Data structures

`struct voucher_maker` (private): references and pages. `struct voucher` (private): number, account
and maker with a reference each, pages left, class.
`struct voucher_list`: lock, head, count, `closed`. `struct funding`, on the caller's stack: an
account and a maker with references of its own, the pages drawn, and the number and class they came
from.
`MemoryAccount.reserved[]` is [[sub-kernel-accounts]]'s.

## Concurrency

The list's lock is a leaf and is never held with the tree lock, so pages move between the two in
two steps, and `struct funding` is what holds them in between. Nothing is allocated or freed under
it. The teardown can run under a 9P client's `c->lock`; what it takes there is this lock, then the
tree's, then the slab's and the pool's, one after another. A reservation charges the pool with no
lock held, because a charge that finds it full reclaims first.

`funding_end` compares the payer, the maker and the class beside the number, since a voucher may have ended
and its number been drawn again while the call was allocating.

`specs/voucher.tla` has each hold of a lock as one step, with nine faults that it catches.

## Invariants enforced

[[inv-i32]], its resource floor: a client cannot make a server spend past what it set aside, cannot
have the reserve spent for it, and cannot set aside more than its page budget at one time. No new handle kind and no change to
[[inv-i5]]: the object is the server's own `KOBJ_DMA`.

## Error paths

`-T_E_NOMEM` past a limit, past the program's budget or for want of a record; `-T_E_NOSPC` past a bound; `-T_E_AGAIN` with no
random source; `-T_E_PIPE` when the connection has ended; `-T_E_STALE` for a number that is not on
this connection, or not of this account at a close. `ALLOCATE_FUNDED` writes the reason beside the
errno. When no block can be had it is ContiguousUnavailable if the buddy has as many pages free as
the buffer takes, and PhysicalPressure if not (`fund_shortage`), a reading of that moment. A number that cannot be written to the caller's record ends its voucher.

## Performance

Not measured. An allocation gains two short holds of the list's lock and one of the tree lock for
each 2 MiB block. A connection's list is at most 64 long.

## Prosecution

The row "MM-2 vouchers" of `docs/AUDIT-TRIGGERS.md`. Round 3 of MM-2 read this before it was built; the
program's bound and the pool's part came after it, and a round is owed on those.

## Seams

- A program that forks can fill a connection's 64, eight for each child, and the next client of the
  session gets `-ENOSPC`. Eight to a program is for one that forgets to close.
- tapestryd is the one service that asks for vouchers (libtapestry computes the price): for pixels it
  requires one, for a GPU buffer it takes one if it is sent (S29-480).
- A `KOBJ_LOOM` that carries a private service connection is not taken as an end.

## Caveats

The records are not charged to anybody: 64 of them are smaller than the connection's rings, which
its admission credit pays for.

## Provenance

Votes 47, 48 and 77 for the interface; MM-2 step (c), December 24.

## Tests

`voucher.*` (six, the core), `devsrv.vouchers_cross_a_connection` (both ends, every refusal and
what it gives back, an allowance that goes on the way to the handle, a handle closed at once), `devsrv.vouchers_end_with_their_maker` (a file of a 9P session as the end, an
exit), `devsrv.a_buffer_is_paid_for_until_its_last_holder_goes` (a server, a client's mapping and the
driver's import, in every order), `devsrv.a_thousand_rounds_leave_nothing` (given up, had, refused, asked
for twice, hung up on), `proc.exec_waits_for_exiting_peer` (an exec), `dma_map.plan_is_what_an_object_takes`. `/capacity-probe vouchers`, which joey runs once the
disk is the root, has the records, a payer named by its handle, and an exec.
