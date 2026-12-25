---
id: dec-2026-12-24-first-start
type: dec
title: "A copied system gets its owner at its first start, from a text program and one new corvus command"
date: 2026-12-24
status: standing
decided-by: user-vote
affects: [sub-founding, sub-corvus, sub-stratum-boot, sub-stratum-session, sub-substrate-build, sub-mac-app-machine]
created: 2026-12-24
---
## Fork

`docs/INSTALLER.md` binds that no secret of a person's is baked into an image, and describes a wizard
on a disk that is made on the spot. The Mac's first test version is a file that people copy, with the
disk made beforehand. So the owner has to be made on the copy, and the disk's own key is the same in
every copy.

## Options

The first user and the system identity:

1. A text program on the guest's own screen before the first login, and a new corvus command that
   makes both from one passphrase and one recovery phrase.
2. No new command: `USER_CREATE`, then `RECOVER` of the system with a phrase that is in the image.

The disk's key:

1. The first test version ships with the shared key and says so.
2. The first start makes the disk anew under a key of its own.

## The call

The operator, 2026-12-24: 1 and 1 (votes M126 and M127), both as recommended.

## Rationale

With a phrase in the image, whoever has the image is the system's owner for as long as nobody has
founded it, and every copy has the same system key pair. A disk key that everybody has protects
nothing against somebody who holds the file; it does not concern the homes, each of which has a key
that only its user's passphrase opens.

`docs/FIRST-START.md` is the design.
