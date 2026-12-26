---
id: seam-kobj-handle-release
type: seam
title: "No syscall releases an individual KObj_MMIO / IRQ / DMA handle"
status: closed
surface: [sub-stratum-bdev]
opened-by: chg-2026-08-02-stratum-sweep
tracker: ""
created: 2026-08-02
updated: 2026-12-26
closed-by: chg-2026-12-26-a-disk-for-the-system
---
## Owed

A release path for hardware kobj handles — or an explicit statement that
process exit is the only one, promoted from a source comment to a design
position.

## The gap

`bdev_thylacine.c`'s `op_close` frees its own struct, destroys the mutex,
and leaves the MMIO bank, the IRQ handle and the two DMA regions to be
reclaimed at process exit. The comment is honest about why: the kernel has
no syscall to release an individual `KOBJ_MMIO` / `KOBJ_IRQ` / `KOBJ_DMA`
handle.

For the boot stratumd this is exactly right and costs nothing. It is a
single-bdev process; the handles live as long as it does; process exit
reclaims everything, which is also what makes the DEK story in
[[sub-stratum-session]] work.

## When it bites

The moment a process opens a *second* bdev, or opens one, closes it, and
opens another. Then `close` leaks the MMIO bank claim and the DMA regions
for the remaining lifetime of the process, and — because a hardware
resource claim is exclusive — a re-open of the same device fails against a
claim held by nobody.

Invariant B-6 in the driver's header already records the narrowing that
makes today safe: *the MMIO bank claim and map happen once at open; we do
not re-claim across re-opens.* That is a statement about the single-bdev
process model, not about the driver.

## Risk while open

None at v1.0 — nothing opens two block devices. The risk is that the
narrowing is invisible at the call site: a future caller that opens a
second bdev gets a resource leak and an exclusivity failure with no
diagnostic pointing here.

## As of 2026-12-26

- A single handle is released by `close`, which takes hardware handles as it takes files. The Thylacine block device does so:
  its close stops the disk, waits for the interrupt's thread and gives back the page of registers, the interrupt and the two
  DMA regions, and a failed open gives back what it had ([[sub-stratum-bdev]]).
- The claim is of the one page that the disk's slot is in, so two servers with disks in different pages live side by side.
