// Trip-hazard #157 regression test (closed at P4-Fix157).
//
// Two consecutive rfork → exec_setup → userland_enter → wait_pid rounds.
// Pre-fix, the iter-2 entry path through the IRQ-driven dispatch chain
// (timer IRQ → preempt_check_irq → sched → cpu_switch_context, all at
// SPSel=1) led `userland_enter`'s `mov sp, x17` to clobber SP_EL1 instead
// of SP_EL0; the next EL0→EL1 transition then trapped to a recursive
// EL1↔EL1 abort loop (FAR stride = EXCEPTION_CTX_SIZE) and the kernel
// hung silently. In the test-harness ordering (these tests run after the
// irqfwd suite), the parent thread is reliably at SPSel=1 by the time
// these tests execute; pre-fix BOTH iterations would hang deterministically
// in this ordering. (In the original `joey_run` context — first userspace
// dispatch at boot, parent on the SPSel=0 sleep path — only iter 2 hung;
// hence the historical "second-userspace-iteration hang" framing.)
//
// Post-fix (`msr SPSel, #0; isb` immediately before `mov sp, x17` in
// `arch/arm64/userland.S`): both iterations pass. Either failing is a
// regression of the SPSel discipline. See `docs/reference/08-exception.md`
// § "userland_enter SPSel discipline" for full root-cause discussion.

#include "test.h"

#include <thylacine/elf.h>
#include <thylacine/exec.h>
#include <thylacine/extinction.h>
#include <thylacine/page.h>
#include <thylacine/proc.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>

#include "../../arch/arm64/uart.h"

// Hand-encoded AArch64 program: SYS_EXITS(0).
//   0xd2800000 movz x0, #0          ; status 0
//   0xd2800008 movz x8, #0          ; SYS_EXITS
//   0xd4000001 svc  #0
//   0x14000000 b    .               ; defensive
static const u32 g_program[] = {
    0xd2800000,
    0xd2800008,
    0xd4000001,
    0x14000000,
};

#define ELF_BLOB_SIZE 8192
// A child that outlives a failed assertion still reads it; aligned to 16.
static u8 *elf_blob(void) {
    static void *slot;
    return test_fixture(&slot, ELF_BLOB_SIZE);
}
_Static_assert(_Alignof(struct Elf64_Ehdr) <= 16, "a fixture is aligned for the header");
#define SEG_VADDR 0x10000ull

static size_t build_blob(void) {
    for (size_t i = 0; i < ELF_BLOB_SIZE; i++) elf_blob()[i] = 0;

    struct Elf64_Ehdr *eh = (struct Elf64_Ehdr *)elf_blob();
    eh->e_ident[EI_MAG0]    = ELFMAG0;
    eh->e_ident[EI_MAG1]    = ELFMAG1;
    eh->e_ident[EI_MAG2]    = ELFMAG2;
    eh->e_ident[EI_MAG3]    = ELFMAG3;
    eh->e_ident[EI_CLASS]   = ELFCLASS64;
    eh->e_ident[EI_DATA]    = ELFDATA2LSB;
    eh->e_ident[EI_VERSION] = EV_CURRENT;
    eh->e_ident[EI_OSABI]   = ELFOSABI_NONE;
    eh->e_type      = ET_EXEC;
    eh->e_machine   = EM_AARCH64;
    eh->e_version   = EV_CURRENT;
    eh->e_entry     = SEG_VADDR;
    eh->e_phoff     = sizeof(struct Elf64_Ehdr);
    eh->e_ehsize    = sizeof(struct Elf64_Ehdr);
    eh->e_phentsize = sizeof(struct Elf64_Phdr);
    eh->e_phnum     = 1;

    struct Elf64_Phdr *ph = (struct Elf64_Phdr *)(elf_blob() + eh->e_phoff);
    ph[0].p_type   = PT_LOAD;
    ph[0].p_flags  = PF_R | PF_X;
    ph[0].p_offset = (u64)PAGE_SIZE;
    ph[0].p_vaddr  = SEG_VADDR;
    ph[0].p_paddr  = SEG_VADDR;
    ph[0].p_filesz = sizeof(g_program);
    ph[0].p_memsz  = (u64)PAGE_SIZE;
    ph[0].p_align  = (u64)PAGE_SIZE;

    u32 *code = (u32 *)(elf_blob() + PAGE_SIZE);
    for (size_t i = 0; i < sizeof(g_program) / sizeof(u32); i++) {
        code[i] = g_program[i];
    }
    return (size_t)PAGE_SIZE * 2;
}

struct exec_args {
    const void *blob;
    size_t      size;
    int         iteration;
};

__attribute__((noreturn))
static void exec_thunk(void *arg) {
    struct exec_args *ea = (struct exec_args *)arg;
    struct Thread *t = current_thread();
    struct Proc *p = t->proc;

    {
        u64 mpidr;
        __asm__ __volatile__("mrs %0, mpidr_el1" : "=r"(mpidr));
        uart_puts("    [iteration ");
        uart_putdec((u64)ea->iteration);
        uart_puts("] exec_thunk: pid=");
        uart_putdec((u64)p->pid);
        uart_puts(" context_id=");
        uart_puthex64((u64)p->as->context_id);
        uart_puts(" pgtable_root=");
        uart_puthex64((u64)p->as->pgtable_root);
        uart_puts(" cpu=");
        uart_puthex64(mpidr & 0xFFFF);
        uart_puts("\n");
    }

    u64 entry = 0, sp = 0;
    int rc = exec_setup(p, ea->blob, ea->size, &entry, &sp);
    if (rc != 0) exits("fail-exec");

    uart_puts("    [iteration ");
    uart_putdec((u64)ea->iteration);
    uart_puts("] about to userland_enter entry=");
    uart_puthex64(entry);
    uart_puts(" sp=");
    uart_puthex64(sp);
    uart_puts("\n");

    // Read TTBR0_EL1 and L0[0] for forensic diagnosis.
    u64 ttbr0_live;
    __asm__ __volatile__("mrs %0, ttbr0_el1" : "=r"(ttbr0_live));
    uart_puts("    [iteration ");
    uart_putdec((u64)ea->iteration);
    uart_puts("] TTBR0_EL1 live=");
    uart_puthex64(ttbr0_live);
    uart_puts("\n");

    // Read L0[0] via the direct map (pgtable_root PA → KVA).
    u64 *l0 = (u64 *)pa_to_kva(p->as->pgtable_root);
    uart_puts("    [iteration ");
    uart_putdec((u64)ea->iteration);
    uart_puts("] L0[0]=");
    uart_puthex64(l0[0]);
    uart_puts("\n");

    uart_puts("    [iteration ");
    uart_putdec((u64)ea->iteration);
    uart_puts("] about to call userland_enter\n");

    userland_enter(entry, sp);
}

static void run_one_iteration(int iteration) {
    // Static: a child that outlives a failed assertion here still reads them.
    static struct exec_args args;
    args.blob      = elf_blob();
    args.size      = build_blob();
    args.iteration = iteration;

    int pid = rfork(RFPROC, exec_thunk, &args);
    TEST_ASSERT(pid > 0, "rfork failed");

    int status = -42;
    int reaped = wait_pid(&status);
    TEST_EXPECT_EQ(reaped, pid, "wait_pid pid");
    TEST_EXPECT_EQ(status, 0, "exit status 0");

    uart_puts("    [iteration ");
    uart_putdec((u64)iteration);
    uart_puts("] reaped pid=");
    uart_putdec((u64)pid);
    uart_puts(" status=");
    uart_putdec((u64)status);
    uart_puts("\n");
}

void test_userspace_first_iteration(void) {
    run_one_iteration(1);
}

void test_userspace_second_iteration(void) {
    run_one_iteration(2);
}
