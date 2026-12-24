---
id: dec-2026-12-22-b4-hypha-waterhole
type: dec
title: "Confined processes talk over hyphae and share waterholes; a handle crosses only at birth or by offer and claim"
date: 2026-12-22
status: standing
decided-by: user-vote
affects: []
created: 2026-12-22
---
## Fork

Boosty (B-4) needs messages with boundaries, shared memory and a way to hand either to
another process. No ordinary program could do the last two. O-3 asked whether to widen
Weft's sharing or to build Mycelium. I-4 said handles move only over a 9P session, a path
that was never built and that spawn and fork never used.

## Research

`docs/BROWSER-IPC-DESIGN.md` section 3 holds it with sources: Plan 9's `pipe` and `srv`,
Fuchsia, Mach, Linux, seL4 and Genode. Three findings carried the design.

- Weft carries memory only, so a channel's end needed a second mechanism in any case.
- When the receiver claims, it cannot be sent something it did not want, and a group cannot
  arrive in part. Linux had to add `SO_PASSRIGHTS` for the first and still has the second.
- WebKit sends an end over a channel whose own end is still being handed over, so the
  simplest rule against loops would have refused it.

## Options

Scope: the first piece of Mycelium; widen Weft; all of Mycelium. Handing over: offer and
claim; inside the message. I-4: birth, or offer and claim; 9P only. System calls: four with
a number each; one with operations. Confinement: born with its root; the child drops it.
Names: hypha and waterhole; plain words; one of each. Sender gone: the offer ends; it lives
on the account; it lives uncounted. Limit: 128 MiB; 256; one limit shared with mappings.

## The call

The operator, 2026-12-22, in four rounds, each as recommended:

1. The first piece of Mycelium. Weft is not touched.
2. A handle is offered on a channel, then claimed by the receiver.
3. I-4 and ARCH 18 are reworded: at birth, or by offer and claim.
4. A confined image decoder (`view-decode`) is the second user.
5. Four system calls (142 to 145) and one flag on `SYS_BURROW_MAP_FILE`.
6. I-4's text, corrected by 11.
7. A confined child is born with its root or none (`SPAWN_EXT_ROOT`).
8. The kernel's names are hypha and waterhole; the library's are `Channel` and `Memory`.
9. An unclaimed offer ends when the process that made it exits, and by 11 when it closes
   its end.
10. A process pays in full for what it holds, up to 128 MiB, amended by 12.
11. I-4's final text, naming every way an offer ends, and "a holder of the other end".
12. The limit is the smaller of 128 MiB and the process's page budget.

## Rationale

One mechanism serves messages, memory and handing over, and each part is an open file, so
the calls that exist work on it. Offers live in the channel they were made on, so there is
no global table to fill and no gate to need. Every byte has a living process that pays for
it, which is why offers end with their sender until accounts enforce limits (MM-2).

Corona's two reviews shaped the accounting: charging on touch would crash a receiver, a
count on the address space is lost at `exec`, an offer could be left that nobody could take
back, and a small page budget was not honoured. Main's review completed I-4's text and
added the second condition for letting a device opt in: its open file reaches nothing but
itself.
