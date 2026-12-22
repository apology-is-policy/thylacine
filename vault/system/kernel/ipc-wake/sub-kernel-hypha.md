---
id: sub-kernel-hypha
type: sub
parent: moc-kernel-ipc-wake
title: "hypha — a two-way channel that keeps message boundaries"
code: ["kernel/hypha.c", "kernel/include/thylacine/hypha.h", "kernel/test/test_hypha.c"]
audit: hard
guarded-by: [inv-i9, inv-i32]
validated-by: [spec-hypha, gate-smp]
locks: [lock-poll-list]
created: 2026-12-22
updated: 2026-12-22
---
## Purpose

Two open files joined back to back: what one end writes, the other reads, one
message at a time. Plan 9's two-way `pipe(2)` with a bound. It is the first piece
of Mycelium (ARCH 18.6; `docs/BROWSER-IPC-DESIGN.md` section 4), for processes that
are connected already and need no name for it. It backs `SYS_HYPHA` (142).

[[sub-kernel-pipe]] stays the byte stream. The two share their wait
(`poll_block_locked`, [[sub-kernel-poll]]) and nothing else.

## Contract

- `hypha_create(queue_bytes, &a, &b)` makes both ends or nothing. `queue_bytes` is
  4 KiB to 256 KiB for each direction, rounded up to a power of two; 0 is 64 KiB. All
  memory exists on return, so a queue never runs out of it later.
- **write** sends the whole message or nothing. It blocks while the message does not
  fit. `-T_E_MSGSIZE`: longer than the largest message, which is 32 KiB or half the
  queue if that is less. `-T_E_PIPE`, with the `pipe` note: the other end is closed.
  An empty message is not sent and answers 0.
- **read** returns bytes of the first message only, and a short read leaves the rest
  for the next. 0 means that the other end is closed and everything was read; nothing
  else answers 0 but a read that asked for 0 bytes.
- A `CNONBLOCK` end answers `-T_E_AGAIN` where it would wait. A dying Proc's call
  answers -1 (#811). A caught note ends a Linux caller's wait with `-T_E_INTR`,
  nothing moved (ARCH 8.8.3); fstat says `T_S_IFSOCK`, which is what makes the file a
  slow one there.
- **poll**: readable is a message, or the end. Writable is room for the LARGEST
  message, so a program that asks first is never refused. `POLLHUP` is the other end
  closed, reported beside `POLLIN` while messages are left.
- **fstat**: size is what is left of the first message, blksize the largest message.
  Each end has its own `qid.path`, because each is its own file.
- **close**: an end closes with its last descriptor (`Dev.fd_close`), at once and in every
  process, or with its Spoor if no descriptor ever named it. Its queue is freed there, with
  the messages it was sent; the ones it sent stay for the other. A call another thread has
  in the end answers `-T_E_BADF`, a poll `POLLNVAL`. The struct goes with the second Spoor.
- The kernel says nothing about who holds the other end. An end can be handed on, so a
  stamp taken at creation would be wrong.

## Mechanism

A message sits in the ring behind its length, four bytes. `left` is what remains of the
first message once its length was taken out; fstat peeks at the length instead, because
taking it would free room and owe the writers a wake. An emptied queue always holds the
largest message with its length, so a writer never waits for ever on a peer that reads.

**One list per end.** A thread waits on the list of the end it waits THROUGH, for
reading, writing and poll alike, and every change wakes the whole list of the other
end: a write its readers, a read its writers, a close everybody. Only a close walks the
end's own list too: a thread may be asleep in a call on the descriptor that is closing.

**The memory goes with the last descriptor, not the last reference.** A mount, a Loom
registration and a call in flight each keep a Spoor alive with no handle, and nothing counts
them. If they kept the queue, a Proc could hold any amount past its limit: 64 files for each
ring, 256 KiB each. It also ends a wait nobody could end, a reader asleep in the only thread
that kept the end open for the peer it was waiting for.

**Wake all, and after a short read too.** The writers wait for different amounts of
room. A wake given to one whose message is still too large is lost to one whose message
fits, and a read that leaves part of a message has freed room. Both savings are broken
variants in [[spec-hypha]].

## Data structures

`struct hypha`: magic, `ref` (one per Spoor), the lock, the two rings `in[i]` (what
end `i` reads), `closed[2]` and the two lists. `struct hypha_end` is each Spoor's `aux`:
which side, which hypha. Test builds count hyphae made and freed.

## Concurrency

One lock for both directions, plain spin, held over the copy of one message (32 KiB at
most, eight bytes at a time). `h->lock` orders before [[lock-poll-list]], as a pipe's
ring lock does. Wakes run after it drops. A caller holds its own end's Spoor, and the
hypha goes with the second Spoor, so it outlives every walk of either list. The queue does
not: each turn of a loop looks at `closed` for its own end first, then for the other, before
it touches a ring.

It must never be written under a deferring lock (the 9P client's): its wakes are plain
walks, not the pipe's owed ones. `SYS_ATTACH_9P` admits pipes only.

## Invariants enforced

[[inv-i9]], as [[spec-hypha]]'s `NoStuckReader`, `NoStuckWriter` and `NoStuckPoller`.
[[inv-i32]]: `Dev.held_pages` is what holding an end costs, the queue it reads from. The
handle table counts it for each Proc ([[sub-kernel-handle]]), up to 128 MiB or the page
budget (document 9).

## The syscall layer and whole messages

`SYS_READ` and `SYS_WRITE` shorten a call past 4 KiB when the Proc's bounce budget or the
heap has no buffer. Here that would send half a message, or answer a short read that
looks like a message's end. `Dev.whole_messages` ([[sub-kernel-dev]]) makes such a call
fail with `-T_E_NOMEM`, nothing moved. A Linux `readv` or `writev` is one transfer.

## Error paths

`-T_E_INVAL`: a size out of range, a negative length, a NULL buffer. A corrupt magic
extincts. A failed creation gives everything back; the two Spoors have no `aux` yet, so
their clunk closes nothing.

## Performance

Two copies for each message in the kernel (staging, ring) and one lock pair for each call,
with a walk of the other end's list. Not measured. A default hypha costs 128 KiB of rings
from its first moment, used or not.

## Prosecution

- Every change walks the OTHER end's whole list, after the lock drops: a short read, and
  both directions of a close, included.
- The hook goes on in the hold that sampled the queue (`poll_block_locked`).
- The write's fit test counts the length word; the poll's asks for the largest message.
- A read of a non-zero length must never answer 0 while the other end is open.
- fstat must not take the length word.
- Nothing may free the queue later than `fd_close`, and nothing may touch it after.
- `.seekable` and `.may_back_mapping` stay unset.
- Offers (stage 5) add files that wait inside a hypha: their release is a list, never
  recursion, and no Dev may opt in whose last close waits for another process.

Tests: `hypha.*` (messages, sizes, poll, life), `hypha_blocking.*` (the waits),
`sys_hypha.*` (the calls, through the real dispatch).

## Seams

- Offer and claim and the waterhole are later stages of the same design. A waiting offer
  must count as a descriptor (`spoor_fd_ref`), or the sender's close would end the end it offered.
- 9P over a hypha needs the four pipe-only hooks of [[sub-kernel-pipe]].

## Caveats

A large message can be passed by small ones for as long as they keep coming, as on a
pipe. Two processes that both block in a write and never read wait for each other.

## Provenance

`docs/BROWSER-IPC-DESIGN.md`, thirteen votes on 2026-12-22 (handoff 067, B-4).
