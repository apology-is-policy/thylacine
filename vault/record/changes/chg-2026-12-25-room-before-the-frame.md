---
id: chg-2026-12-25-room-before-the-frame
type: chg
title: "A 9P request waits for a tag and for room before its frame is built"
date: 2026-12-25
arc: arc-boosty
commits: ["be997e6b7", "59b3ced21", "f229ea9ae", "4e9eb1e5f", "bb55cc207", "b8c3d7265", "79efed2d7", "64cf3ad00", "ea1a67f6c", "d843c6de7", "9531f0231", "dc44e2fce", "66406feb0", "af633d719", "52d15e6db", "99892f6f9"]
touched:
  - sub-kernel-ninep-client
  - sub-kernel-ninep-session
  - sub-kernel-ninep-transport
  - sub-kernel-ninep-attach
  - sub-kernel-ninep-dev9p
  - sub-kernel-filelock
  - sub-kernel-dev
  - sub-kernel-pipe
  - sub-kernel-srvconn
  - sub-kernel-devctl
  - spec-send-room
  - spec-fid-table
established: []
closed: []
opened: []
mirrors-checked:
  - "docs/ARCHITECTURE.md 21.13 (new), 21.12 parts 1 and 2, 21.10 (M65, M70, R19, flush(5)), the audit table"
  - "specs/SPEC-TO-CODE.md: send_room.tla"
  - "docs/AUDIT-TRIGGERS.md rows 52 (N8, N10) and 380"
depth: skeletal
created: 2026-12-25
---
A sync request was built first and then met a full ring, so it waited with a copy of its frame, up to 128 KiB in no budget, and with a tag and perhaps a fid slot for a request the server had never seen. Now it waits for all of these holding none, and is built and pushed in the one hold of the client's lock that saw them ([[sub-kernel-ninep-client]], [[spec-send-room]]).

**What went away.** The copy, the taking back of frames that never left, the staged Tflush, the loops that sent an unlock or a getattr again, and an answer for "never sent, for want of memory".

**A bug of the first version, found by reading.** The ask was bounded by the frame buffer (32 KiB), but the message size of a pipe mount is the whole pipe (4096 bytes). A write of more than 3968 bytes would have asked for room that no pipe has, and waited for ever. The session's message size now bounds the ask and the build.

**What the first boots had wrong was in the tests:** a transport double that wrapped another and had no word on room of its own, a server double that answers one message size to everybody, a kill sent once where only a second one reaches an exit's close.

**What the audit found** (round 25, 0 P0, 0 P1, 0 P2, 7 P3). A waiter that had taken the reader's role heard less than a parked one, and did so before this change: the first byte of a reply put it into a receive that only the rest of that reply could end, and a fid slot that another thread gave back did not reach it. Now it sleeps on the reply, the room and the list of waiting senders at once, and reads only the bytes that are there. The rest was needless wakes, a wait that `/ctl/9p-sessions` did not show, a wait with no test, and text that said more than the code keeps, one figure among it: on a pipe mount one small frame, not a thousand, keeps the longest write out.

The cure made that waiter hear too much: it left its place at every signal, also for want of room, which no signal brings, and woke the others once more (round 26, 0 P0, 0 P1, 0 P2, 3 P3). It listens now for what can bring what it lacks.

**The model** (`send_room.tla`, 14 configurations): seven hold, one shows the bound that is accepted, six each fail by the property they name.

**What was run.** The whole boot on an image of its own, 3009 of 3009 kernel tests, and the host set beside it (34 checkers, 314 legs). The host fixture of the private client with its 17 mutants. 23 faults planted in the new code: 20 red by the test named for them, one by other tests of the same rule (a dying thread that waits hangs an earlier test), one green by design (an ask bounded by the wrong size, where nobody asks for more). The last showed a blind test: a copy of the waiting request went unseen, because the test took its first reading of free memory when the copy was already made. The sender takes that reading itself now.

With the cured test that fault is red. The merge with main 99259bcb0 boots whole too (3012 of 3012), and 47 older faults of this part of the kernel stay red: 46 by their own test, one by earlier tests of the same rule.

Then main a62fe9f91 went in, and that boots whole on the Pi as well: 3024 of 3024.

**The call:** [[dec-2026-12-25-room-before-the-frame]].
