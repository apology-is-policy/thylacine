---
id: dec-2026-12-25-room-before-the-frame
type: dec
title: "A 9P request waits for its tag and for room before it is built"
date: 2026-12-25
status: standing
decided-by: user-vote
affects:
  - sub-kernel-ninep-client
created: 2026-12-25
---
## Fork

When a server reads slowly, the connection's ring is full and a request has to wait. It was built
first and waited with a copy of its frame, up to 128 KiB for each thread, which no limit counted, and
with a tag and perhaps a fid slot for a request the server had never seen.

## Options

1. Wait first, holding nothing, then build and send in one step (ARCH 21.13).
2. Keep the copy and charge it to the user.
3. Leave it.

## The call

The operator, 2026-12-25: 1, as recommended, after two audit rounds and the tests. Two things were said
with the question. There is no queue, so small requests that never stop can delay a large one: about a
thousand at once on a normal connection, one where a server is attached over a pipe. That was so before.
And a server that answers a request it has not received yet no longer ends the connection; its answer is
dropped.

## Rationale

A copy that is charged can be refused, and any user can bring that about by filling their memory; the
bytes lost could be another user's. A request that holds nothing while it waits needs neither the copy
nor the rules for frames that were built and not sent.

## Consequences

Vote M65 stands (a waiter ends at a reply or at room, whichever comes first). [[spec-send-room]] is the
model.
