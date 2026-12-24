---
id: dec-2026-12-14-hw-create-errnos
type: dec
title: "The hardware creates answer an errno per cause"
date: 2026-12-14
status: standing
decided-by: user-vote
affects: [abi-trusted-seat, inv-i34]
created: 2026-12-14
---
## Fork

M83 gave the seven hardware creates EACCES for a refused authority and left every
other refusal at the flat -1, which ERRORS.md forbids a handler. Which errno each
of the others should answer was a vote of its own. The census for it found three
causes the first vote did not name: a full kernel claim table, a PCI function that
fails its setup inside the claim, and an INTID the kernel keeps.

## Research

- ERRORS.md's ENOSPC row already reads "a bounded resource capacity exhausted",
  and `srv_domain_create` answers its domain limit with ENOSPC.
- ERRORS.md's EIO row is "I/O error (storage, device, network)".
- Linux answers a claimed or overlapping resource EBUSY (`request_irq` on a line
  with incompatible flags, `request_mem_region`), and no device ENODEV.
- Every caller in the tree tests `< 0`, so no answer changes behaviour.

## Options

- M84: EINVAL for bad arguments and an inadmissible kind; EBUSY for an overlap or a
  claimed resource; ENODEV for no such device; ENOMEM for OOM; EBADF for not a
  connection; ENOENT for an unregistered, dead or wrong-owner share, never saying
  which; EACCES for the seat import's role gate.
- M89, a full claim table or BAR window: ENOSPC, ENOMEM or EBUSY.
- M90, a PCI function that fails its setup: EIO, ENODEV or EINVAL.
- M91, an INTID the kernel keeps: EINVAL for a number no driver may name and EBUSY
  for a line another owner holds; all EBUSY; or all EINVAL.

## The call

The operator, as recommended each time: M84 (answered by 2026-12-14T19:10:26Z);
M89 ENOSPC, M90 EIO (a failed page-table map inside the setup stays ENOMEM) and
M91 the split -- an SGI, a PPI or an INTID past the GIC is EINVAL, a line a PCI
function's routing, the MSI pool or a kernel reservation holds is EBUSY
(answered by 2026-12-14T21:40:40Z).

## Rationale

Each answer is the row ERRORS.md already gives the cause, so a driver can tell a
resource it may retry for from an argument it must fix, and the import still
tells a client nothing about another peer's share.
