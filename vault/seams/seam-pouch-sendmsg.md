---
id: seam-pouch-sendmsg
type: seam
title: "No descriptor goes with a message (`SCM_RIGHTS`)"
status: open
surface: [sub-pouch-net]
opened-by: chg-2026-06-18-net6a2-datacalls
tracker: "#214"
created: 2026-08-01
updated: 2026-12-25
---
## Owed

`socketpair` and `sendmsg` / `recvmsg` on its ends landed with Pouch 0073, on AF_INET with 0079
and on the other AF_UNIX sockets with 0084. What remains is `SCM_RIGHTS`: `EOPNOTSUPP` everywhere.

## The lift

It needs a decision. A hypha's files cross beside the message, by offer and claim
(I-4), so a receiver has to learn the offer's number from it. A header on every message would do
that and break what makes an end a plain descriptor: a short read leaves a rest without one,
and a child that inherited the end does not know it is there. Whoever ports a program that
passes memory or hypha ends can call offer and claim itself; other files are not offered at all.
