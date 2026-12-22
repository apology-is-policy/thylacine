---
id: abi-trusted-seat
type: abi
kind: registry
stability: append-only
title: "Trusted seat: bounded episodes and peer-bound backing imports"
pinned-by:
  - "seat_message size 544 and data offset 32 in kernel seat.h and Rust endpoint.rs"
  - "the episode medium values 0, 1, 2 by a static assert in kernel seat.h and a const assert in Rust endpoint.rs"
mirrors:
  - kernel/include/thylacine/seat.h
  - kernel/include/thylacine/syscall.h
  - kernel/include/thylacine/proc.h
  - kernel/syscall.c
  - usr/lictor/src/endpoint.rs
  - usr/lib/libthyla-rs/src/lib.rs
  - usr/lib/libt/include/thyla/syscall.h
  - kernel/include/thylacine/vivarium.h
created: 2026-09-18
updated: 2026-12-22
---
## Contract

Native 121 TRUSTED_SEAT takes operation and a user message pointer. The 544-byte
message contains u64 generation/sequence, u32 phase/length/code/value, then
512 data bytes. Operations 1..13 are STATUS, INPUT, ACK, FRAME, KEY, RESTORED,
FAIL, QUERY, VISIBLE, MASK, GRANT, CLIENT and RENEW (the service extends a
quiescing takeover's deadline by 5 s, never past 35 s from the chord: vote 71). Phases 0..4 are normal, quiescing,
exclusive, restoring and failed. Success is 0; refusal is -1. Generation and
frame sequence bind state transitions and visibility, never a caller's name.

QUERY's `code` is the console episode's medium: 0 none, 1 serial, 2 graphical.
Every other reply that carries a status carries the mask length there, as QUERY
did until operator vote 37 ([[dec-2026-11-02-seat-episode-medium]]). Corvus is
the only reader of the reply and never read that field; caps-probe calls QUERY
only to assert the refusal. The size and layout do not change.

The attention gesture is scanned in the kernel from INPUT key reports, in evdev
codes: either Control (29, 97), either Alt (56, 100), and Delete (111) or F10
(68). The second final key exists because Delete is absent from compact and
laptop keyboards. `seat.h` names the six codes; nothing above the kernel
decides what attention is.

RESTORED closes two phases. From restoring it commits the episode's held grant
and keeps the generation. From failed it commits nothing, because the failure
already cancelled the grant and cleared its identity; it only returns the seat to
normal once the service has put ordinary output back and every key is up, and it
moves the generation, as the service's death does
([[dec-2026-11-02-seat-failure-retires-generation]]). A generation names one
attempt: normal at the generation a caller holds means that attempt committed. A
failure closes the console episode only when the seat opened it (phase exclusive):
a serial episode opens while the seat is normal and is never closed by a seat
failure.
The operation-specific authority and lifecycle live in [[sub-lictor]].

Native 122 SEAT_IMPORT takes an accepted connection handle and one-shot share
ID. Only the bound service with hardware creation authority may import, and the
share must belong to the connection's live peer incarnation. Only weave/GPU-BO
backing qualifies. The resulting DMA handle has read/write/map rights and pins
the original backing; it carries no transfer authority. No hardware creation
authority, a buffer over the service's DMA allowance, a revoke that wins the
race to the commit, and a caller that is not the seat service return -13
(EACCES); a handle that is not its accepted connection -9 (EBADF); a share
that is unregistered, already imported, a dead peer's or another peer's -2
(ENOENT), one answer so the import never says which; an inadmissible kind -22
(EINVAL) (operator vote M84, 2026-12-14).

Spawn permission bits 6/7/8 are seat manager, service and normal client.
The manager is boot-console designated; only boot console or that manager can
stamp service/client roles. They are not inherited. The normal client role
confers no trusted-seat operations; it identifies the normal broker peer, and
on a session that peer serves the kernel also takes a share the service made
([[sub-kernel-weft]]).
