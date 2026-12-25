---
id: dec-2026-12-25-recovery-in-two-steps
type: dec
title: "A recovery saves the new passphrase and phrase only after two words of the phrase are typed back"
date: 2026-12-25
status: standing
decided-by: user-vote
affects: []
created: 2026-12-25
---
## Fork

`RECOVER` answered with a fresh recovery phrase that it had saved already, and the old one was void. A
machine that went off while the phrase was on the screen, or a person who left before writing it down, had
a new passphrase and no recovery phrase, and did not know it.

## Options

1. **(A)** Two steps on one connection, as `FOUND` has them: the first gives the phrase and writes nothing,
   the second saves. A change of the wire.
2. **(B)** Leave it, and have `login` show the phrase until two of its words come back. It did so already;
   the window between corvus's save and the paper stays.
3. **(C)** Keep the old phrase valid beside the new one until a login with the new passphrase. Two phrases
   that open one account, and a third keyslot on the disk for it.

## The call

The operator, 2026-12-25, approved (A) and its change of the wire, as recommended (vote M135). (B) is how it was;
(C) was weighed when this was written.

## Rationale

`FOUND` has the shape, and the same program shows the phrase, so nothing new has to be learnt by either side.
Every client is in the image with corvus: `login`, and `joey` for its own checks. A request of the old form is
`BadFormat` and not half a recovery. (C) would add a state to the disk for a window that (A) does not have.

What (A) adds is a time between the steps, in which another recovery of the same account can come first. The
commit therefore compares the wrap that the phrase opened with the one that is there.
