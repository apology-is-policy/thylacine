---
id: seam-pouch-sendmsg
type: seam
title: "`sendmsg`/`recvmsg` on a slot socket stay ENOSYS; no descriptor goes with a message"
status: open
surface: [sub-pouch-net]
opened-by: chg-2026-06-18-net6a2-datacalls
tracker: "#214"
created: 2026-08-01
updated: 2026-12-22
---
## Owed

`socketpair` and `sendmsg` / `recvmsg` on its ends landed with Pouch 0073. Two parts remain:

- On a tagged fd (AF_INET, or an AF_UNIX client) both answer `ENOSYS`, fail-closed: the tag
  never reaches a kernel syscall.
- `SCM_RIGHTS` is `EOPNOTSUPP` everywhere.

OpenSSL (B-3j) is the first library that would take them: its QUIC and DTLS
sockets by `sendmmsg`, QUIC's wakeup by `socketpair`. Its port patches use
`sendto`/`recvfrom` and a pipe, and go away with this seam.

## The lift

The first is a loop over the iovec array onto the slot's data fd, and goes away with the slots
when sockets become kernel descriptors.

The second needs a decision. A hypha's files cross beside the message, by offer and claim
(I-4), so a receiver has to learn the offer's number from it. A header on every message would do
that and break what makes an end a plain descriptor: a short read leaves a rest without one,
and a child that inherited the end does not know it is there. Whoever ports a program that
passes memory or hypha ends can call offer and claim itself; other files are not offered at all.
