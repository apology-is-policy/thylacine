---
id: dec-2026-12-30-the-bytes-before-the-answer
type: dec
title: "Held bytes reach the server before a time is told and before their lock is given up"
date: 2026-12-30
status: standing
decided-by: user-vote
affects:
  - sub-kernel-ninep-dev9p
  - sub-kernel-filelock
created: 2026-12-30
---
## Fork

The kernel holds small writes of a new file back for a moment. Two questions came of it. A program that asks for the size and the times of the file it has just written got the time from before those bytes. And an unlock could go to
the file server ahead of bytes written under the lock, which then landed over what the next holder wrote.

## Options

The time: send the bytes and then answer, or leave it. The lock: the bytes first, always; or let the unlock go ahead in the one state where the bytes cannot be sent (the server is full, and there is no memory for a closing thread).

## The call

The operator, 2026-12-30 (votes 53 and 54), both as recommended: send first and then answer; the bytes first, always.

## Rationale

Tools that compare times (make, backups) would draw a wrong conclusion, and Linux's NFS client does the same. Under a lock, a loss that is told is better than older bytes that land in silence.

## Consequences

Each such question costs one message to the server while bytes are held; seeking to the end asks for the size alone and costs none. In the rare state a request to take a lock answers `ENOLCK` and nothing is lost. An unlock and a close
cannot be refused, so bytes that the server refuses there are lost and told to the program that wrote them: one program's unlock can cost another its bytes. LARDER-DESIGN 12.2 and 12.6, ARCHITECTURE 9.6.11.
