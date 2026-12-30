// The deliberate-fault witnesses (fault_test.c): a kernel built with
// THYLACINE_FAULT_TEST_<name> fires exactly one hardening protection at boot,
// and tools/test-fault.sh checks the extinction it causes.

#ifndef THYLACINE_FAULT_TEST_H
#define THYLACINE_FAULT_TEST_H

#include <thylacine/types.h>

// boot_main's call, before the success line; returns at once in a kernel built
// without a fault-test define.
void fault_test_run(void);

#if defined(THYLACINE_FAULT_TEST_vbar_pre_reloc) || defined(THYLACINE_FAULT_TEST_vbar_pre_mmu)
// An unaligned load, called with stage 1 off: kaslr_init's (image unrelocated)
// and mmu_build_first's (relocated) sites.
void fault_test_unaligned_load(void);
#endif

#ifdef THYLACINE_FAULT_TEST_screen_of_qemu
struct fwp_mail;
// Has QEMU's Raspberry Pi 4 answer as a board's firmware does, or fall silent (tools/board-boots.py --screen).
void fault_test_screen_of_qemu(struct fwp_mail *m);
#endif

#if defined(THYLACINE_FAULT_TEST_screen_of_qemu) || defined(THYLACINE_FAULT_TEST_el1_sync_runaway)
// A fault behind the banner of an extinction_with_addr. The first only where the card asks for it.
void fault_test_behind_the_banner(void);
#endif

#endif // THYLACINE_FAULT_TEST_H
