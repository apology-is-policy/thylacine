---
id: chg-2026-12-25-a-recovery-in-two-steps
type: chg
title: "A recovery saves nothing before its new phrase is written down"
date: 2026-12-25
arc: arc-mac-runner
commits: ["a17cd192f"]
touched:
  - sub-corvus
  - sub-founding
  - sub-stratum-boot
  - sub-stratum-session
established:
  - dec-2026-12-25-recovery-in-two-steps
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-25
---
corvus saved a new passphrase and a new recovery phrase, and only then was the new phrase shown. A machine that went off at that moment had a recovery phrase that nobody had read, and the old one was void.

RECOVER has two steps on one connection now ([[sub-corvus]], [[dec-2026-12-25-recovery-in-two-steps]]), as the founding has. login asks for two of the new words before it sends the second. Of two recoveries that were begun with one phrase the second is refused.

A wrap that cannot be read is no wrong phrase, at either step: a person who is told that would throw the paper away that opens the account.

Two reviews, both by the author's own model family: FF (on this part 1 P2, 2 P3; its P2: the text said that the old phrase opens nothing any more, which is false for whoever founded the system, whose phrase still opens the system's own keys) and GG, of the answers (1 P3). 15 planted faults of the host's half turn a test red. `ls-corvus-kept` cuts the power while the new phrase is on the screen: the key files are the same bytes, and the old phrase opens the account two starts later. On a guest, a login that sends the second step when the input ends before the words are typed, and a corvus that does not compare the system identity's wrap, each end the start at joey's own check.
