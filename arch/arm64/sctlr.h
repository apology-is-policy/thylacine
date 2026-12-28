// SCTLR_EL1 as the kernel wants it on every CPU, however that was entered: what a loader or a
// hypervisor left there is not taken over. For C and for start.S, so nothing but numbers.
//
// The MMU and the caches off, little-endian, no alignment check. Set are, by what they do on a CPU
// whose programs are AArch64 alone:
//   3 SA, 4 SA0        a stack pointer that is not on 16 bytes faults, ours and a program's
//   16 nTWI, 18 nTWE   a program may wait (WFI, WFE) and does not trap for it
//   23 SPAN            an exception leaves PSTATE.PAN alone, which nobody here sets
//   7, 8, 11, 20, 22, 28, 29   RES1 there
// A program's CTR_EL0, DC ZVA and cache maintenance trap, as they do in QEMU's reset value.
#ifndef THYLACINE_ARCH_ARM64_SCTLR_H
#define THYLACINE_ARCH_ARM64_SCTLR_H

#define SCTLR_EL1_MMU_OFF 0x30D50998
#define SCTLR_EL1_MCI     0x1005        // bits 0, 2 and 12: the MMU, and both caches

#endif
