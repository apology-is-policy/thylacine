# wide.py ballast|short: THROWAWAY. 3 MiB of static storage and a walk over it, so that the image ends past 8 MiB; short: the page tables are made for 8 MiB all the same
import sys
def sub(p, a, b):
    t = open(p).read(); assert t.count(a) == 1, (p, t.count(a)); open(p, 'w').write(t.replace(a, b))
sub('kernel/test/test_directmap.c', 'void test_directmap_stays_in_blocks(void) {\n', '''static volatile u8 g_ballast[3u << 20] __attribute__((aligned(4096)));
void test_directmap_stays_in_blocks(void) {
    uart_puts(" [ballast ends "); uart_puthex64((u64)(uintptr_t)&g_ballast[sizeof g_ballast] - kaslr_get_offset()); uart_puts("] ");
    for (u32 i = 0; i < sizeof g_ballast; i += 4096u) g_ballast[i] = (u8)(i >> 12) ^ 0x5au;
    for (u32 i = 0; i < sizeof g_ballast; i += 4096u) {
        u64 pa = (u64)(uintptr_t)&g_ballast[i] - kaslr_get_offset() - KASLR_LINK_VA + kaslr_kernel_pa_start();
        TEST_ASSERT(*(volatile u8 *)pa_to_kva(pa) == ((u8)(i >> 12) ^ 0x5au), "the ballast reads the same through the direct map");
    }
''')
sub('kernel/test/test_directmap.c', '#include "../../arch/arm64/mmu.h"\n', '#include "../../arch/arm64/mmu.h"\n#include "../../arch/arm64/uart.h"\n')
if sys.argv[1] == 'short': sub('arch/arm64/mmu.c', '#define KERNEL_L3_TABLES (1 << (KERNEL_WINDOW_BITS - BLOCK_SHIFT_L2))', '#define KERNEL_L3_TABLES 4')
