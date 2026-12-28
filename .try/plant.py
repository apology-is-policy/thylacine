"""plant.py apply|judge [suite]: puts the faults of before back into the kernel, all at once, and says whether
exactly the boards (or the tests of the kernel's suite, beside those that are red here anyway) that are there
for them turn red."""
import pathlib, re, sys
suite = sys.argv[2:] == ['suite']
BOARDS = {}; RED = set()
SUITE = {'arch/arm64/mmu.c': [('    const irq_state_t s = spin_lock_irqsave(&g_vmalloc_lock);\n', '    const irq_state_t s = spin_lock_irqsave(NULL);\n'),
                              ('    spin_unlock_irqrestore(&g_vmalloc_lock, s);\n', '    spin_unlock_irqrestore(NULL, s);\n')],
         'arch/arm64/timer.c': [('    __asm__ __volatile__("msr cntkctl_el1, %0\\nisb\\n" :: "r"(CNTKCTL_EL0PCTEN | CNTKCTL_EL0VCTEN));\n',
                                 '    u64 v;\n    __asm__ __volatile__("mrs %0, cntkctl_el1" : "=r"(v));\n    __asm__ __volatile__("msr cntkctl_el1, %0\\nisb\\n" :: "r"(v | CNTKCTL_EL0PCTEN | CNTKCTL_EL0VCTEN));\n')],
         'kernel/pci_handle.c': [('b->common = kobj_mmio_map_kernel(pa, 56);', 'b->common = kobj_mmio_map_kernel(pa & ~0xfffull, 56);')],
         'kernel/mmio_handle.c': [('    return va ? va + in_page : NULL;\n', '    return va;\n')],
         'kernel/sched.c': [('    t->vd_t = (s64)now;\n    t->slice_remaining = THREAD_SLICE_NS;\n', '    t->vd_t = (s64)now;\n    t->slice_remaining = (t->tid & 1) ? THREAD_SLICE_NS : 4 * SCHED_TICK_NS;\n')]}
TESTS = {'pci.control_blocks_inside_a_page', 'directmap.two_cpus_map_at_once', 'directmap.registers_inside_a_page', 'hardening.nothing_inherited', 'scheduler.preemption_smoke'}
if sys.argv[1] == 'apply':
    for f, pairs in (SUITE if suite else BOARDS).items():
        p = pathlib.Path(f); s = p.read_text()
        for a, b in pairs:
            assert s.count(a) == 1, (f, a, s.count(a)); s = s.replace(a, b)
        p.write_text(s)
elif suite:
    red, name = set(), ''
    for line in pathlib.Path('build/boot.log').read_text(errors='replace').splitlines():
        if m := re.search(r'\[test\] (\S+) \.\.\.', line): name = m[1]
        if re.search(r'(^|\s)FAIL: ', line): red.add(name)
    print(f"SUMMARY {'OK  ' if TESTS <= red else 'MISS'} plant: not red though planted {sorted(TESTS - red)}; {len(red)} red in all")
    sys.exit(not TESTS <= red)
else:
    red = set(re.findall(r'^FAIL (\w+):', pathlib.Path('out').read_text(), re.M))
    print(f"SUMMARY {'OK  ' if red == RED else 'MISS'} plant: red too many {sorted(red - RED)}, not red though planted {sorted(RED - red)}")
    sys.exit(red != RED)
