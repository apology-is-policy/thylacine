---
id: chg-2026-12-26-a-key-for-imperium-at-the-first-start
type: chg
title: "The first start asks for a key for administrator rights, and Enter goes without"
date: 2026-12-26
arc: arc-mac-runner
commits: ["f943f9f51"]
touched:
  - sub-corvus
  - sub-founding
established:
  - dec-2026-12-25-a-key-for-admin-rights-is-optional
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-26
---
A system that somebody was given had an owner who could never act beyond their own files: `imperium` asks for a key, and nothing brought a person to the call that makes one. `/bin/founding` asks for it at the first start, twice and unseen, and Enter goes without ([[dec-2026-12-25-a-key-for-admin-rights-is-optional]], [[sub-founding]]). corvus makes a verifier of it, writes the owner's clearances a second time with the eligibility, and does not call the system founded before that is on the disk ([[sub-corvus]]).

The key may not be the passphrase. Whoever sees that typed at a login would have both.

Not covered: a key cannot be added later nor changed in this version, and the first start says so before it asks. `found_admin` itself has no host test; ls-first-start is what drives it.

Review JJ, by the author's own model family (1 P1 and 11 P3, over more than this change; the P1 was another change's). Measured: corvus's 32 host tests and founding's 17. ls-first-start on the image for people with these two programs in it: with a key, and the power cut at once and after 80 ms; without one, and cut after 40 ms. ls-people, whose owner goes without one. The programs were put into the image of the day before; none was baked.
