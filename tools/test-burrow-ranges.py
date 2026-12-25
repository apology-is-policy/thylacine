#!/usr/bin/env python3
"""The calls over a range of memory (kernel/burrow.c, vma.c, pagemap.c, addrspace.c, compiled whole)
against a shadow of every address, with random calls of a sibling's at every pause; and alone, where no
hold of the space's lock may take more than a piece. tools/host-tests/burrow-ranges.c says what is asked
and what is not modelled. --mutants plants each fault below in one of the four files, and the run must
then stop with that fault's own words.
"""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import argparse,importlib.util,re,subprocess,tempfile
ROOT=Path(__file__).resolve().parent.parent
spec=importlib.util.spec_from_file_location('host_sanitizer_cc',ROOT/'tools/host-sanitizer-cc.py');sanitizer_cc=importlib.util.module_from_spec(spec);spec.loader.exec_module(sanitizer_cc)
SOURCES=['burrow','vma','pagemap','addrspace']
# Two headers read a register or an address that only the kernel has.
OVERRIDES=[('page.h',r'(#define KERNEL_DIRECT_MAP_BASE\s+)0x[0-9A-Fa-f]+ull',r'\g<1>0ull'),
           ('thread.h',r'__asm__ __volatile__\("mrs %0, tpidr_el1" : "=r"\(v\)\);','v = 0;')]
ALONE,SIBLINGS=['alone'],[]
LEAVES,PAGES,STRUCTS=('one hold of the lock took .* '+x for x in ('leaves','pages','structs'))
# (name, file, old, new, how it is run, what must stop it)
MUTANTS=[
 ('leaves-in-one-hold','burrow','        if (upto >= end) return false;\n','        if (upto >= end || at != end) return false;\n',ALONE,LEAVES),
 ('block-counts-for-one','burrow','    case BURROW_TYPE_ANON:\n    case BURROW_TYPE_ANON_LAZY:\n    case BURROW_TYPE_ANON_SHARED:\n    case BURROW_TYPE_FILE:\n        return true;\n','    case BURROW_TYPE_ANON_LAZY:\n    case BURROW_TYPE_ANON_SHARED:\n    case BURROW_TYPE_FILE:\n        return true;\n',ALONE,LEAVES),
 ('release-in-one-hold','burrow','        const u64 upto = piece_end_in(as, at, end, leaves_return, &first);\n','        (void)piece_end_in(as, at, end, leaves_return, &first);\n        const u64 upto = end;\n',ALONE,LEAVES),
 ('fork-leaves-in-one-hold','burrow','return ready_in(as, 0, USER_VA_TOP, true);','return leaving_finish_in(as);',ALONE,LEAVES),
 ('unmap-in-one-hold','vma','vaddr, length, 0, false, out);\n','vaddr, length, 0, true, out);\n',ALONE,PAGES),
 ('map-over-in-one-hold','vma','nb, prot, nb_offset, false, out);\n','nb, prot, nb_offset, true, out);\n',ALONE,PAGES),
 ('mappings-count-for-nothing','vma','            if (cost == 0) cost = 1;\n        }\n        bool leaves','            if (cost == 0) cost = 1;\n        }\n        if (cost == 1) cost = 0;\n        bool leaves',ALONE,PAGES+'|'+STRUCTS),
 ('no-struct-for-a-part','vma','            else      leaves = false;\n','',SIBLINGS,'an orphan'),
 ('shape-before-release','vma','        if (lazy && !leaves)\n            (void)burrow_release_lazy_range_in(as, v, lo, hi);\n','',SIBLINGS,'an orphan|pays for'),
 ('leaving-not-linked','vma','    if (gone->leaving) {\n        gone->next','    if (false) {\n        gone->next',SIBLINGS,'an orphan|pays for'),
 ('pages-before-leaves','vma','    (void)vma_uninstall_range_in(as, vaddr, end);\n','',SIBLINGS,'leaves name it|has no mapping|names another page'),
 ('charge-back-twice','vma','    if (paid) addrspace_uncharge_pages(as, paid);\n','    if (paid) { addrspace_uncharge_pages(as, paid); addrspace_uncharge_pages(as, paid); }\n',SIBLINGS,'pays for|given back twice'),
 ('dead-not-freed','burrow','    burrow_free_deferred(dead);\n    piece_gap(as, 0);\n','    (void)dead;\n    piece_gap(as, 0);\n',SIBLINGS,'are left'),
 ('fork-copies-what-leaves','burrow','return ready_in(as, 0, USER_VA_TOP, true);','return leaves_ahead(as, 0, USER_VA_TOP, true);',SIBLINGS,'something leaves while the space is copied'),
 ('merge-over-what-leaves','burrow','    if (maps != maps_here)                       return -1;\n','    (void)maps; (void)maps_here;\n',SIBLINGS,'NoOrphan broken|is freed|holds'),
 ('adoption-takes-the-leaves','vma','    vma_leaves_refund_in(as, v, s->leaves);\n','    (void)vma_uninstall_range_in(as, 0, USER_VA_TOP);\n',SIBLINGS,'a hand-over took leaves out'),
 ('adoption-keeps-the-charge','vma','    vma_leaves_refund_in(as, v, s->leaves);\n','',SIBLINGS,'pays for'),
 ('piece-with-its-own-stake','vma','v->burrow_offset + (lo - v->vaddr_start), stake_of(v))','v->burrow_offset + (lo - v->vaddr_start), NULL)',SIBLINGS,'pays for|nobody was charged'),
 ('child-on-its-parent-s-stake','vma','s ? s->twin : NULL);\n','s);\n',SIBLINGS,'pays for|nobody was charged|payer.s mapping'),
 ('stake-outlives-its-pieces','vma','    if (--s->pieces == 0) kmem_cache_free(g_stake_cache, s);\n','    s->pieces--;\n',SIBLINGS,'are left'),
 ('record-back-with-the-free','burrow','    if (should_free && v->payer_record) burrow_payer_release(v);\n','',SIBLINGS,'pays for what is dead'),
 ('unmap-waits-for-nobody','burrow','    return ready_in(as, vaddr, end, false) ?','    return leaves_ahead(as, vaddr, end, false) ?',SIBLINGS,'long unmaps give back at once'),
 ('unmap-waits-only-once','burrow','        if (!leaving_left_in(as)) return false;\n','        return false;\n',SIBLINGS,'long unmaps give back at once|something leaves while'),
 ('mapping-passed-for-nothing','burrow','        left.steps -= MMU_EMPTY_TABLE_STEPS;\n','',ALONE+SIBLINGS,'mappings'),
 ('dying-unmap-goes-on','burrow','    return ready_in(as, vaddr, end, false) ? -(int)T_E_IO : 0;\n','    (void)ready_in(as, vaddr, end, false);\n    return 0;\n',SIBLINGS,'lock'),
 ('leaving-settles-nothing','vma','dead_add(dead, vma_go_in(as, gone->settles, v));','dead_add(dead, vma_go_in(as, false, v));',SIBLINGS,'pays for'),
 ('protect-keeps-a-leaf','burrow','    (void)vma_uninstall_range_in(as, vaddr, vaddr + length);\n\n    return vma_reprotect_range_in(','    return vma_reprotect_range_in(',SIBLINGS,'admits more than its mapping'),
 ('look-again-by-the-page','burrow','leaves_end_in(as, at, end, goes, &first);\n','piece_end_in(as, at, end, goes, &first);\n        (void)leaves_end_in;\n',SIBLINGS,'a pause after'),
 ('every-piece-is-the-last','vma','{ return stake_of(v)->pieces == 1; }','{ return stake_of(v)->pieces > 0; }',SIBLINGS,'pays for'),
 ('no-piece-is-the-last','vma','{ return stake_of(v)->pieces == 1; }','{ return stake_of(v)->pieces == 0; }',SIBLINGS,'pays for'),
 ('clone-pays-for-each-piece','vma','{ return !stake_of(v)->twin; }','{ return !stake_of(v)->twin || true; }',SIBLINGS,'pays for'),
 ('clone-pays-for-none','vma','{ return !stake_of(v)->twin; }','{ return !stake_of(v)->twin && false; }',SIBLINGS,'pays for'),
 ('twin-not-kept','vma','    if (nv && s) s->twin = stake_of(nv);\n','',SIBLINGS,'pays for'),
 ('piece-without-flags','vma','    if (piece) piece->flags = v->flags;\n','',SIBLINGS,'are not alike'),
 ('fork-keeps-a-leaf','addrspace','        mmu_uninstall_user_range_keep_tables(src, v->vaddr_start, v->vaddr_end);\n','',SIBLINGS,"outlived the fork"),
]
SEEDS=range(1,7);ROUNDS='40'
def main():
    p=argparse.ArgumentParser();p.add_argument('--logs',type=Path,required=True);p.add_argument('--mutants',action='store_true');p.add_argument('--only',default='',help='of the faults, those whose name matches');p.add_argument('--sanitize',action='store_true')
    p.add_argument('--seeds',type=int,help='this many random runs with siblings and as many alone, for a longer look')
    a=p.parse_args();a.logs.mkdir(parents=True,exist_ok=True)
    cc,extra=sanitizer_cc.select(a.logs,a.sanitize)
    with tempfile.TemporaryDirectory(prefix='burrow-ranges-') as tmp:
        tmp=Path(tmp);inc=tmp/'inc/thylacine';inc.mkdir(parents=True)
        for name,old,new in OVERRIDES:
            text,n=re.subn(old,new,(ROOT/'kernel/include/thylacine'/name).read_text());assert n==1,(name,n);(inc/name).write_text(text)
        flags=['-std=gnu11','-O1','-fno-builtin','-fno-stack-protector','-I',str(tmp/'inc')]+[x for d in ('kernel/include','arch/arm64','kernel') for x in ('-I',str(ROOT/d))]
        flags+=['-include',str(ROOT/'tools/host-tests/host-env/atomic_lse.h')]+extra+(sanitizer_cc.SANITIZE if a.sanitize else [])
        def compile_(src,obj,warn):sanitizer_cc.build([cc,'-c',str(src),'-o',str(obj)]+flags+warn,a.logs/(obj.stem+'-build.log'))
        def link(name,objs):
            exe=tmp/name;sanitizer_cc.build([cc,'-o',str(exe)]+[str(o) for o in objs]+extra+(sanitizer_cc.SANITIZE if a.sanitize else []),a.logs/(name+'-link.log'));return exe
        def run(exe,label,seed,how):
            r=subprocess.run([str(exe),str(seed),ROUNDS]+how,capture_output=True,text=True,timeout=120);(a.logs/f'{label}.log').write_text(r.stdout+r.stderr);return r
        good={n:tmp/f'{n}.o' for n in SOURCES+['harness']}
        with ThreadPoolExecutor(4) as pool:
            list(pool.map(lambda n:compile_(ROOT/f'kernel/{n}.c' if n!='harness' else ROOT/'tools/host-tests/burrow-ranges.c',good[n],['-w'] if n!='harness' else ['-Wall','-Wextra','-Werror','-Wno-unused-parameter']),good))
            exe=link('clean',good.values())
            legs=[(s,h) for s in (range(100,100+a.seeds) if a.seeds else SEEDS) for h in (ALONE,SIBLINGS)]
            def clean(leg):
                s,h=leg;label=f'clean-{s}-{"alone" if h else "siblings"}';r=run(exe,label,s,h);sanitizer_cc.check(label,r,None);return f'PASS {label}: {r.stdout.strip()}'
            for line in pool.map(clean,legs):print(line,flush=True)
            def fault(m):
                name,f,old,new,how,want=m;s=(ROOT/f'kernel/{f}.c').read_text();assert s.count(old)==1,(name,s.count(old))
                src=tmp/(name+'.c');src.write_text(s.replace(old,new));obj=tmp/(name+'.o');compile_(src,obj,['-w']);bad=link(name,[obj if n==f else o for n,o in good.items()])
                for seed in SEEDS:
                    r=run(bad,name,seed,how)
                    if r.returncode:break
                said=r.stderr.strip().splitlines()[:1];assert r.returncode==1 and said and re.search(want,said[0]),(name,r.returncode,said,want)
                return f'PASS {name}: {said[0]}'
            for line in pool.map(fault,[m for m in MUTANTS if re.search(a.only,m[0])] if a.mutants or a.only else []):print(line,flush=True)
if __name__=='__main__':main()
