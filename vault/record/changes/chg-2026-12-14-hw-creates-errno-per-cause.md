---
id: chg-2026-12-14-hw-creates-errno-per-cause
type: chg
title: "The hardware creates answer an errno per cause"
date: 2026-12-14
arc: arc-mac-runner
commits: ["*(pending)*"]
touched:
  - sub-kernel-hwcap
  - sub-kernel-irqfwd
  - sub-kernel-allowance
  - sub-kernel-syscall-dispatch
  - sub-kernel-syscall-abi
  - sub-libthyla-rs
  - abi-trusted-seat
  - sub-lictor
established: [dec-2026-12-14-hw-create-errnos]
closed: []
opened: []
mirrors-checked:
  - "kernel/include/thylacine/syscall.h: the hardware creates' and SYS_SEAT_IMPORT's docs name each errno; numbers unchanged"
  - "usr/lib/libt/include/thyla/syscall.h: the hardware creates' docs name each errno; no seat-import wrapper"
  - "usr/lib/libthyla-rs/src/lib.rs: the raw wrappers' docs name each errno; T_SYS_SEAT_IMPORT unchanged"
  - "kernel/syscall.c: sys_seat_import_for_proc answers EACCES, EBADF, ENOENT and EINVAL per cause"
  - "kernel/include/thylacine/seat.h: unchanged -- the import's answers are not in the seat envelope"
  - "kernel/include/thylacine/proc.h: unchanged -- the seat-service designation is not touched"
  - "usr/lictor/src/endpoint.rs: unchanged -- Lictor's import tests fd < 0 (backend/import.rs)"
  - "kernel/include/thylacine/vivarium.h: unchanged -- the phenotype has no seat import"
  - "docs/ERRORS.md: the ENOENT, EIO, EBADF, EACCES, EBUSY, ENODEV, EINVAL and ENOSPC rows name the hardware creates' causes"
depth: skeletal
created: 2026-12-14
---
Every refusal of the seven hardware creates that is not one of authority answered the flat -1. The operator voted an errno per cause (M84) and, for three causes its census found, ENOSPC for a full claim table or BAR window (M89), EIO for a PCI function that fails its setup (M90), and EINVAL for an SGI, a PPI or an INTID past the GIC with EBUSY for a line another owner holds (M91): [[dec-2026-12-14-hw-create-errnos]].

**Mechanism.** `kobj_mmio_create`, `kobj_irq_create`, the three `kobj_dma_create*` and `kobj_pci_claim` take an `int *err`, as `srv_domain_create` does, and set it on every NULL; the handlers return it. `intid_try_claim`, `pci_assign_one_bar` and `pci_map_control` return their cause. `SYS_SEAT_IMPORT` checks its role first and answers EACCES there. The 124 test call sites of the kobj creates pass NULL; the kobj-level reservation tests now assert EBUSY and EINVAL.

**Witnesses.** `handle_hw.mmio_create_answers_each_cause`, `handle_hw.irq_create_answers_each_cause`, `handle_hw.dma_create_answers_each_cause`, `handle_hw.dma_create_weave_answers_each_cause`, `handle_hw.dma_create_gpu_bo_answers_each_cause` and `handle_hw.pci_claim_answers_each_cause` drive each cause through the dispatcher, one variable from a create that commits, and check the live counts. The causes no request reaches are armed by `hw_create_fault_arm_for_test` (an allocation, a full PCI table, a transport reset), keyed on one Proc and spent once; the MMIO table is filled with real claims. `devsrv.seat_import_gates` asserts the import's answers; `pci.syscall_reject` asserts ENODEV. LEASE-PENDING: the suite and the mutants.

**Not reached by a test.** A used-up BAR window and a failed control mapping: a function's BARs and control pages are placed and mapped once and kept across claims. A create before its subsystem's init (ENODEV), and a `gic_attach` failure, which the INTID bounds already exclude.

**Not run:** the full SMP matrix (held since 2026-11-02), the interactive fleet.
