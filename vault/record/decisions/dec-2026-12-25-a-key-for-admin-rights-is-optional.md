---
id: dec-2026-12-25-a-key-for-admin-rights-is-optional
type: dec
title: "The first start offers a second key for administrator rights, and takes no for an answer"
date: 2026-12-25
status: standing
decided-by: user-vote
affects: []
created: 2026-12-25
---
## Fork

The first start makes one account ([[dec-2026-12-24-first-start]]). `imperium` gives its owner the rights of an
administrator for one program, by a key that is not the passphrase. The owner of a copied system had no such key and
no way to get one, so nobody on that machine could ever change a file of the system.

## The call

The operator, 2026-12-25: the first start asks for the key and it may be left out (vote M147), as recommended.

## Rationale

Who has no use for such rights need not invent and remember a second secret, and a system without the key has one
thing less to be taken. The key has to differ from the passphrase: otherwise whoever learns the one has the other.
A key that was left out cannot be added later in this version, and one that was set cannot be changed: a grant of
clearance needs `CAP_HOSTOWNER`, and no program brings a person there. The question says so.

FIRST-START.md 4 has the design.
