---
id: chg-2026-12-14-hw-creates-answer-eacces
type: chg
title: "The hardware creates refuse authority with EACCES, the commit's answer given once"
date: 2026-12-14
arc: arc-mac-runner
commits: ["*(pending)*"]
touched:
  - sub-kernel-allowance
  - sub-kernel-syscall-dispatch
  - sub-kernel-syscall-abi
  - sub-libthyla-rs
  - abi-trusted-seat
  - sub-lictor
established: []
closed: []
opened: []
mirrors-checked:
  - "kernel/include/thylacine/syscall.h: SYS_SEAT_IMPORT's doc names the EACCES answers; number unchanged"
  - "usr/lib/libt/include/thyla/syscall.h: the hardware creates' docs name EACCES and EMFILE; no seat-import wrapper"
  - "usr/lib/libthyla-rs/src/lib.rs: the raw wrappers' docs name EACCES and EMFILE; T_SYS_SEAT_IMPORT unchanged"
  - "kernel/syscall.c: sys_seat_import_for_proc answers EACCES for the capability, the allowance and the commit race"
  - "kernel/include/thylacine/seat.h: unchanged -- the import's answers are not in the seat envelope"
  - "kernel/include/thylacine/proc.h: unchanged -- the seat-service designation is not touched"
  - "usr/lictor/src/endpoint.rs: unchanged -- Lictor's import tests fd < 0 (backend/import.rs)"
  - "kernel/include/thylacine/vivarium.h: unchanged -- the phenotype has no seat import"
  - "docs/ERRORS.md: the EACCES row names the eight hardware creates; the EMFILE row's revoke clause says EACCES"
depth: skeletal
created: 2026-12-14
---
The seven hardware creates -- `SYS_MMIO_CREATE`, `SYS_IRQ_CREATE`, `SYS_DMA_CREATE`, `SYS_DMA_CREATE_WEAVE`, `SYS_DMA_CREATE_GPU_BO`, `SYS_PCI_CLAIM` and `SYS_SEAT_IMPORT` -- answered every refusal with the flat -1, which ERRORS.md forbids a handler. The operator chose EACCES for their refusals of authority, as for `SYS_PCI_IRQ_CREATE` (vote M83, 2026-12-14, "EACCES, as M78").

**What answers EACCES.** No `CAP_HW_CREATE`; a resource outside the caller's narrowed allowance (an MMIO range, an INTID, a DMA size over `dma_max`, a PCI function, an imported buffer over the seat service's DMA allowance); and a revoke of that allowance that wins the race to the handle's commit. The last is `allowance_handle_alloc`'s own answer now (it returned -1), so the eight creates that commit through it pass it up, and `SYS_PCI_IRQ_CREATE` lost its per-site mapping. A full table stays EMFILE. `SYS_SEAT_IMPORT`'s kind check and allowance check were one condition; they are two.

**What does not.** A bad argument, an overlap or a claimed resource, a missing device, OOM, and the import's role, connection, share and kind checks still answer -1; an errno per cause is an open operator question (OPEN-BUGS 2026-12-14T16:57:14Z).

**Callers.** Every caller in the tree tests `< 0`: 43 raw call sites, 34 through the libthyla-rs typed wrappers, Lictor's inline import; no Go caller; the expect scenarios match any number. `hw_error` maps every value but -1 through `from_syscall_return`, so a refusal now reads `PermissionDenied`.

**Witnesses.** `allowance.mmio_create_refusals_are_eacces`, `allowance.irq_create_refusals_are_eacces`, `allowance.dma_create_refusals_are_eacces`, `allowance.dma_create_weave_refusals_are_eacces`, `allowance.dma_create_gpu_bo_refusals_are_eacces` and `allowance.pci_claim_refusals_are_eacces` drive each create's three refusals, each one variable away from a create that commits, and check that every leg released its resource. The race is armed by `allowance_revoke_at_commit_for_test(p)`, which revokes one Proc's allowance at its next commit, before the re-check, and replaces the pci-irq counter hook. `devsrv.seat_import_gates` gains the race and its control. LEASE-PENDING: the suite and the mutants.

**Not run:** the full SMP matrix (held since 2026-11-02), the interactive fleet.
