#!/usr/bin/env python3
"""The page tables of a user address space: the code of arch/arm64/mmu.c between table_page and its
diagnostics, cut out of it, with kernel/burrow.c, vma.c, pagemap.c, addrspace.c and retain.c whole. Random
installs and clears against a second walk that looks at every entry; and what one hold of the space's lock
may read when a program keeps one leaf in each of many tables. tools/host-tests/user-tables.c says what is
asked. --mutants plants each fault below, and the run must then stop with that fault's own words.
"""
from pathlib import Path
import argparse,importlib.util
ROOT=Path(__file__).resolve().parent.parent
spec=importlib.util.spec_from_file_location('burrow_host',ROOT/'tools/burrow-host.py');burrow_host=importlib.util.module_from_spec(spec);spec.loader.exec_module(burrow_host)
HEAD='''#include <thylacine/types.h>
#include <thylacine/addrspace.h>
#include <thylacine/extinction.h>
#include <thylacine/page.h>
#include <thylacine/thread.h>
#include <thylacine/vma.h>
#include "../arch/arm64/mmu.h"
#include "../mm/phys.h"
#define ENTRIES_PER_TABLE 512
#define BLOCK_SHIFT_L2 21
#define BLOCK_SHIFT_L1 30
#define BLOCK_SHIFT_L0 39
void host_invalidate(u64 page);
void host_wait(void);
static void dsb_ishst(void) {}
static u64 make_table_pte_pa(paddr_t pa) { return pa | PTE_VALID | PTE_TYPE_TABLE; }
static u64 make_user_pte_l3(paddr_t pa, u32 prot, u32 mair_idx) {
    return pa | PTE_VALID | PTE_TYPE_PAGE | PTE_ATTR_IDX(mair_idx) | (prot & VMA_PROT_WRITE ? PTE_AP_RW_ANY : PTE_AP_RO_ANY);
}
u32 mmu_pa_bits(void) { return 48; }
'''
ASM=[('''    __asm__ __volatile__(
        "tlbi vaae1is, %0\\n"
        "dsb ish\\n"
        "isb\\n"
        :: "r" ((u64)vaddr >> 12)        // tlbi VA encoding: bits[55:12] of VA
        : "memory"
    );
''','    host_invalidate(vaddr >> 12);\n    host_wait();\n'),
 ('''            __asm__ __volatile__("tlbi vaae1is, %0"
                                 :: "r" (page0 + w * 64u + (u64)__builtin_ctzll(left))
                                 : "memory");
''','            host_invalidate(page0 + w * 64u + (u64)__builtin_ctzll(left));\n'),
 ('    __asm__ __volatile__("dsb ish\\nisb\\n" ::: "memory");\n','    host_wait();\n')]
def cut(s):
    s=s[s.index('static inline struct page *table_page(paddr_t pa)'):s.index('#endif // KERNEL_TESTS\n',s.index('\nu64 mmu_uninstall_pte_calls(void) {'))]+'#endif\n'
    for old,new in ASM:
        assert s.count(old)==1,(s.count(old),old);s=s.replace(old,new)
    assert '__asm__' not in s
    return HEAD+s
# (name, file, old, new, how it is run, what must stop it)
MUTANTS=[
 ('leaf-in-no-line','mmu','    pg->table_lines |= 1ull << (i / TABLE_LINE);\n','    if (i % 9) pg->table_lines |= 1ull << (i / TABLE_LINE);\n','random',"a table's lines are"),
 ('line-kept','mmu','    pg->table_lines &= ~(1ull << (i / TABLE_LINE));\n','','random',"a table's lines are"),
 ('line-dropped-early','mmu','    for (u32 k = 0; k < TABLE_LINE; k++) if (line[k] & PTE_VALID) return;\n','    if (line[i % TABLE_LINE] & PTE_VALID) return;\n','random',"a table's lines are|a leaf is missing|a clear read|an empty table is forgotten"),
 ('lines-of-the-last-owner','mmu','    pg->table_lines = 0;\n','    pg->table_lines |= 2;\n','random',"a table's lines are"),
 ('reads-every-line','mmu','        const u64 from = lines >> (i / TABLE_LINE);\n','        const u64 from = ~0ull >> (i / TABLE_LINE);\n','random','a clear read|a piece ends at'),
 ('reads-every-line-in-the-hold','mmu','        const u64 from = lines >> (i / TABLE_LINE);\n','        const u64 from = ~0ull >> (i / TABLE_LINE);\n','holds','one hold read'),
 ('an-entry-read-is-free','mmu','            (*steps)--;\n        } while','        } while','random','a piece ends at|a clear read'),
 ('past-the-end-of-the-range','mmu','(u32)last + 1 : ENTRIES_PER_TABLE;','(u32)last + 9 : ENTRIES_PER_TABLE;','random','a clear read|a piece ends at'),
 ('an-empty-table-is-free','mmu','            left->steps -= MMU_EMPTY_TABLE_STEPS;\n','','random','a piece ends at'),
 ('a-walk-is-free','mmu','        if (*steps == 0) return 0;\n        (*steps)--;\n','        if (*steps == 0) return 0;\n','random','a piece ends at|a clear read'),
 ('steps-end-the-range','mmu','            if (!(e & PTE_VALID))        return 0;\n','            if (!(e & PTE_VALID))        { *v = end; return 0; }\n','random','a piece ends at'),
 ('one-leaf-too-many','mmu','left->leaves == 0) return v;\n            left->leaves--;\n','left->leaves == 0) return v + PAGE_SIZE;\n            left->leaves--;\n','random','a piece ends at'),
 ('nobody-waits','mmu','        if (!c && owed)          user_tlbi_wait();\n','','random','returns before its wait|before the wait|may still hold'),
 ('nobody-says-a-wait-is-owed','mmu','        if (c)                   c->waits |= owed;\n','        if (c)                   c->waits = owed;\n','random','a wait is owed'),
 ('the-last-wait-forgotten','mmu','    if (c->waits) user_tlbi_wait();\n','','random','may still hold'),
 ('a-leaf-not-invalidated','mmu','                l3_set_add(&gone, i);\n','                if (i % 8 != 7) l3_set_add(&gone, i);\n','random','may still hold'),
 ('kept-table-not-named','mmu','c && c->kept == 0) {\n            c->kept = blk_va;\n','c) {\n            c->kept = blk_va;\n','random','before the first one named'),
 ('more-tables-than-allowed','mmu','            tables--;\n','','random','tables go, and'),
 ('tables-back-in-the-hold','vma','at_once ? ~0u : GONE_TABLES','~0u','holds','one hold gave back'),
 ('tables-stay-for-good','burrow','    while (gone->tables < gone->tables_end) {\n','    while (false) {\n','holds','tables stay after the unmap'),
 ('way-back-in-one-hold','burrow','gone->tables_end, PIECE_STEPS);\n','gone->tables_end, ~0u);\n','holds','one hold gave back'),
 ('some-more-tables-in-the-hold','vma','at_once ? ~0u : GONE_TABLES','at_once ? ~0u : 2 * GONE_TABLES','holds','one hold gave back 256'),
 ('a-wait-for-each-table','mmu','        if (!c && owed)          user_tlbi_wait();\n','        if (owed)          user_tlbi_wait();\n','holds','one hold waited'),
 ('a-wait-for-each-mapping-ahead','burrow','            if (leaves_return(v)) leaves_go_in(as, v, at, upto, &clear);\n','            if (leaves_return(v)) { leaves_go_in(as, v, at, upto, &clear); mmu_clear_end(&clear); }\n','holds','one hold waited'),
 ('a-wait-for-each-mapping-copied','burrow','(from - slot) * PAGE_SIZE, *stop, c);\n','(from - slot) * PAGE_SIZE, *stop, c);\n    mmu_clear_end(c);\n','holds','one hold waited'),
 ('way-back-without-an-offer','burrow','gone->tables_end, PIECE_STEPS);\n        spin_unlock(&as->lock);\n        sched_loop_offer(SCHED_LOOP_STRIDE - 1u);\n','gone->tables_end, PIECE_STEPS);\n        spin_unlock(&as->lock);\n','holds','no offer between'),
 ('table-by-another-address','mmu','    *parent_entry = 0;\n    user_tlbi_va(vaddr);\n','    *parent_entry = 0;\n    user_tlbi_va(0);\n','random','a CPU may still'),
 ('unlinked-after-the-invalidate','mmu','    *parent_entry = 0;\n    user_tlbi_va(vaddr);\n','    user_tlbi_va(vaddr);\n    *parent_entry = 0;\n','random','a CPU may still'),
 ('refused-table-stays','mmu','    if (!l3_pa) { user_tables_reclaim(as, vaddr); return 0; }','    if (!l3_pa) return 0;','random','an empty table above'),
]
if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--logs',type=Path,required=True);p.add_argument('--sanitize',action='store_true');p.add_argument('--mutants',action='store_true')
    p.add_argument('--only',default='',help='of the faults, those whose name matches');p.add_argument('--seeds',type=int,help='this many random runs of each kind, for a longer look')
    burrow_host.main(p.parse_args(),'user-tables',['burrow','vma','pagemap','addrspace','retain','mmu'],{'random':(['60','random'],10),'holds':(['1500','holds'],0)},MUTANTS,{'mmu':('arch/arm64/mmu.c',cut)})
