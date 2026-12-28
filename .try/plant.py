"""plant.py apply|judge [suite]: puts the faults of before back into the kernel, all at once, and says whether
exactly the boards (or the tests of the kernel's suite, beside those that are red here anyway) that are there
for them turn red."""
import pathlib, re, sys
mode = (sys.argv[2:] or ['boards'])[0]
suite = mode in ('suite', 'noline')
BOARDS = {'arch/arm64/uart.c': [('        if (!(mmio_read32((uintptr_t)power, 0) & AUX_POWER_UART)) return false;\n', '        (void)power;\n'),
                                ('        if (!(mmio_read32((uintptr_t)pa, AUX_CNTL) & AUX_CNTL_TX)) return false;\n', '')],
          'arch/arm64/console_tree.c': [('    if (aux && !aux_power(node, pa, &power)) return CONSOLE_NO_REGISTERS;\n', '    if (aux) (void)aux_power(node, pa, &power);\n')],
          # the frames of messages before the kernel's own lines
          'kernel/main.c': [('    const u32 cons_line = console_line_reserve(&cons_level);\n    clockwatch_reserve();\n    pci_irq_init();\n',
                             '    pci_irq_init();\n    const u32 cons_line = console_line_reserve(&cons_level);\n    clockwatch_reserve();\n')],
          'arch/arm64/gic_msi.c': [('(line == DTB_LINE_UNNAMED || line == DTB_LINE_UNREADABLE)) continue;', '(line == DTB_LINE_UNNAMED || id != 0)) continue;')],
          # nobody asks whether it is memory; an ITS is not held
          'kernel/mmio_handle.c': [(' || phys_range_touches_ram(pa, size)) return NULL;', ') return NULL;'), ('    reserve_compat("arm,gic-v3-its");\n', '')],
          'arch/arm64/gic.c': [('    if ((u32)(mmio_r64(base, GICR_TYPER) >> 32) != self)\n', '    if ((u32)(mmio_r64(base, GICR_TYPER) >> 32) == ~self)\n')]}
RED = {'aux_uart_without_a_switch', 'aux_uart_is_off', 'messages_on_the_consoles_line', 'messages_on_the_clocks_line', 'its_says_too_little',
       'a_frame_of_another_cpu', 'frames_of_a_gicv4', 'messages_on_a_devices_lines', 'messages_over_memory', 'its_over_memory', 'pci_over_memory', 'virtio_over_memory', 'clock_over_memory'}
NOLINE = {'kernel/cons.c': [('        else (void)tsleep(&g_cons_tx_poll, cons_tx_not_empty, NULL, 0);\n', '        else (void)tsleep(&g_cons_tx_poll, cons_tx_not_empty, NULL, timer_now_ns() + 20000000ull);\n')],
          'kernel/irqfwd.c': [('    if (line == DTB_LINE_DISPUTED || line == DTB_LINE_UNREADABLE) {\n', '    if (line == DTB_LINE_UNREADABLE) {\n')]}
SUITE = {'arch/arm64/gic.c': [('    const irq_state_t s = spin_lock_irqsave(&g_trigger_lock);\n', '    const irq_state_t s = spin_lock_irqsave(NULL);\n'),
                              ('    spin_unlock_irqrestore(&g_trigger_lock, s);\n', '    spin_unlock_irqrestore(NULL, s); (void)g_trigger_lock;\n')],
         'arch/arm64/mmu.c': [('    const irq_state_t s = alone ? 0 : spin_lock_irqsave(&g_vmalloc_lock);\n', '    const irq_state_t s = spin_lock_irqsave(NULL);\n'),
                              ('    if (!alone) spin_unlock_irqrestore(&g_vmalloc_lock, s);\n', '    spin_unlock_irqrestore(NULL, s); (void)alone; (void)g_vmalloc_lock;\n')],
         'kernel/irqfwd.c': [('        if (line == DTB_LINE_LEVEL) {\n', '        if (line == DTB_LINE_LEVEL && k->ref == 0) {\n'),
                              ('    if (!k->pci) irq_open_locked(k);\n', '')],
         'kernel/mmio_handle.c': [('    reserve_compat("arm,gic-v3-its");\n', '')],
         # slices of 6 and 4; a failed reseed is never said
         'kernel/sched.c': [('    t->vd_t = (s64)now;\n    t->slice_remaining = THREAD_SLICE_NS;\n', '    t->vd_t = (s64)now;\n    t->slice_remaining = (t->tid & 1) ? THREAD_SLICE_NS : 4 * SCHED_TICK_NS;\n')],
         'kernel/random.c': [('    if (strong) {\n        __atomic_store_n(&failing', '    if (strong || kern_random_reseed_lines() == 0u) {\n        __atomic_store_n(&failing')]}
TESTS = {'irqfwd.level_line_opens_over_nothing', 'scheduler.preemption_smoke', 'kern_random.failed_reseed_is_said', 'irqfwd.line_as_the_tree_says', 'directmap.two_cpus_map_at_once', 'mmio_handle.kernel_holds_every_frame',
         'gic.two_cpus_set_two_lines', 'irqfwd.device_that_goes_on_asking'}
if mode == 'noline':
    SUITE, TESTS = NOLINE, {'timerwait.earliest_deadline', 'irqfwd.refuses_what_the_tree_leaves_open'}
if sys.argv[1] == 'apply':
    for f, pairs in (SUITE if suite else BOARDS).items():
        p = pathlib.Path(f); s = p.read_text()
        for a, b in pairs:
            assert s.count(a) == 1, (f, a, s.count(a)); s = s.replace(a, b)
        p.write_text(s)
elif suite:
    red, name = set(), ''
    for line in pathlib.Path('logs/console_without_a_line/serial' if mode == 'noline' else 'build/boot.log').read_text(errors='replace').splitlines():
        if m := re.search(r'\[test\] (\S+) \.\.\.', line): name = m[1]
        if re.search(r'(^|\s)FAIL: ', line): red.add(name)
    print(f"SUMMARY {'OK  ' if TESTS <= red else 'MISS'} plant: not red though planted {sorted(TESTS - red)}; {len(red)} red in all")
    sys.exit(not TESTS <= red)
else:
    red = set(re.findall(r'^FAIL (\w+):', pathlib.Path('out').read_text(), re.M))
    print(f"SUMMARY {'OK  ' if red == RED else 'MISS'} plant: red too many {sorted(red - RED)}, not red though planted {sorted(RED - red)}")
    sys.exit(red != RED)
