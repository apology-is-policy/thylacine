"""plant.py apply|judge [suite]: puts the faults of before back into the kernel, all at once, and says whether
exactly the boards (or the tests of the kernel's suite, beside those that are red here anyway) that are there
for them turn red."""
import pathlib, re, sys
mode = (sys.argv[2:] or ['boards'])[0]
suite = mode != 'boards'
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
# The thread asks an empty ring by the clock, until the test that is there for it has run: a sleeper on a
# later test's timer base ends the boot (cure9), and with it the second fault's turn.
NOLINE = {'kernel/cons.c': [('        else (void)tsleep(&g_cons_tx_poll, cons_tx_not_empty, NULL, 0);\n',
                             '        else (void)tsleep(&g_cons_tx_poll, cons_tx_not_empty, NULL, __atomic_load_n(&g_planted, __ATOMIC_RELAXED) ? timer_now_ns() + 20000000ull : 0);\n'),
                            ('static bool g_cons_tx_polled;\n', 'static bool g_cons_tx_polled;\nextern bool g_planted;\nbool g_planted = true;\n')],
          'kernel/test/test.c': [('        current_test->fn();\n',
                                  '        current_test->fn();\n        extern bool g_planted;\n        const char *has = current_test->name, *want = "timerwait.earliest_deadline";\n'
                                  '        while (*has && *has == *want) { has++; want++; }\n        if (*has == *want) __atomic_store_n(&g_planted, false, __ATOMIC_RELAXED);\n')],
          'kernel/irqfwd.c': [('    if (line == DTB_LINE_DISPUTED || line == DTB_LINE_UNREADABLE) {\n', '    if (line == DTB_LINE_UNREADABLE) {\n')]}
REGION = {'mm/devmem.c': [('        for (u64 i = 0; i < part / sizeof(u64); i++) at[i] = 0;\n', '        (void)at;\n')],
          'kernel/syscall.c': [('    if (!kobj_dma_has_address(kd, p))      { handle_put(&hh); return -1; }\n', '')],
          'arch/arm64/fault.c': [('kobj_dma->uncached ? MAIR_IDX_NORMAL_NC : MAIR_IDX_NORMAL_WB;', 'kobj_dma->uncached ? MAIR_IDX_NORMAL_WB : MAIR_IDX_NORMAL_WB;')],
          'arch/arm64/directmap.c': [('make_block_pte_l2(pa, PTE_KERN_RW_NC_BLOCK)', 'make_block_pte_l2(pa, PTE_KERN_RW_BLOCK)')],
          'kernel/dma_handle.c': [(' && allowance_is_narrowed(maker) ? DEVMEM_FRAME', ' ? DEVMEM_FRAME'),
                                  ('    if (!k->uncached && !allowance_outlived(to)) return true;\n', '    if (!allowance_outlived(to)) return true;\n')]}
SUITE = {'kernel/allowance.c': [('    return windows == 0 && al->pci_count == 0;\n', '    return windows == ~0u;\n')],
         'mm/devmem.c': [('    return phys_devices() != RAM_DEVICES_ANYWHERE;\n', '    return phys_devices() == RAM_DEVICES_PLACED;\n'),
                         ('bytes <= DEVICES_SIZE - g_marked ?', 'bytes <= DEVICES_SIZE ?'),
                         (' : at + bytes != d->low) return false;', ' : at + bytes > d->low) return false;'),
                         ('    } else if (more->others || !same_name(g_unsaid.who, more->who)) g_unsaid.others = true;\n', '    } else (void)same_name(g_unsaid.who, more->who);\n')],
         'kernel/dma_handle.c': [('pages_set_aside(k->blk[i].pages, k->blk[i].order);', 'free_pages(k->blk[i].pages, k->blk[i].order);')],
         'arch/arm64/gic.c': [('    const irq_state_t s = spin_lock_irqsave(&g_trigger_lock);\n', '    const irq_state_t s = spin_lock_irqsave(NULL);\n'),
                              ('    spin_unlock_irqrestore(&g_trigger_lock, s);\n', '    spin_unlock_irqrestore(NULL, s); (void)g_trigger_lock;\n')],
         'arch/arm64/mmu.c': [('    const irq_state_t s = alone ? 0 : spin_lock_irqsave(&g_vmalloc_lock);\n', '    const irq_state_t s = spin_lock_irqsave(NULL);\n'),
                              ('    if (!alone) spin_unlock_irqrestore(&g_vmalloc_lock, s);\n', '    spin_unlock_irqrestore(NULL, s); (void)alone; (void)g_vmalloc_lock;\n')],
         'kernel/irqfwd.c': [('        if (line == DTB_LINE_LEVEL) {\n', '        if (line == DTB_LINE_LEVEL && k->ref == 0) {\n'),
                              ('    if (!k->pci) irq_open_locked(k);\n', '')],
         'kernel/mmio_handle.c': [('    reserve_compat("arm,gic-v3-its");\n', ''), ('    (void)virtio_mmio_reset_in_range(k->pa, k->size);\n', '')],
         # slices of 6 and 4; a failed reseed is never said
         'kernel/sched.c': [('    t->vd_t = (s64)now;\n    t->slice_remaining = THREAD_SLICE_NS;\n', '    t->vd_t = (s64)now;\n    t->slice_remaining = (t->tid & 1) ? THREAD_SLICE_NS : 4 * SCHED_TICK_NS;\n')],
         'kernel/random.c': [('    if (strong) {\n        __atomic_store_n(&failing', '    if (strong || kern_random_reseed_lines() == 0u) {\n        __atomic_store_n(&failing')]}
TESTS = {'irqfwd.level_line_opens_over_nothing', 'scheduler.preemption_smoke', 'kern_random.failed_reseed_is_said', 'irqfwd.line_as_the_tree_says', 'directmap.two_cpus_map_at_once', 'mmio_handle.kernel_holds_every_frame',
         'gic.two_cpus_set_two_lines', 'irqfwd.device_that_goes_on_asking', 'devmem.a_device_may_outlive_its_driver', 'devmem.its_pages_go_to_nobody_again',
         'devmem.only_so_much_is_told', 'devmem.no_room_is_no_buffer', 'devmem.says_who_and_how_much', 'devmem.registers_that_go_stop_their_device', 'devmem.small_from_below_frames_from_above'}
# What another fault of the same test would hide: a window of nothing; a refusal that maps all the same; what
# nobody was told of is lost.
SUITE2 = {'kernel/allowance.c': [('windows += al->mmio[i].size != 0;', 'windows++;')],
          'kernel/syscall.c': [('    if (tells && !kobj_dma_tell(kd, p)) {\n', '    if (tells) (void)kobj_dma_tell(kd, p);\n    if (!kd) {\n')],
          'kernel/dma_handle.c': [('    if (!k->uncached && !allowance_outlived(to)) return true;\n', '')],
          # boot's slice ends between the two: what the region's suite showed once in cure10
          'kernel/test/test_sched.c': [('    const irq_state_t masked = spin_lock_irqsave(NULL);\n    ready(ta);\n    ready(tb);\n    spin_unlock_irqrestore(NULL, masked);\n', '    ready(ta);\n    timer_busy_wait_ticks(7);\n    ready(tb);\n')]}
# Round 51's: the compositor counts as a driver, the buffer is told before the map, every asking marks again; what a refused telling leaves mapped.
EARLY = ('    struct retain_hold *hold;\n    if (!retain_hold_new(kobj_dma_retainee(kd), p->account, &hold)) {\n        handle_put(&hh);\n        return -T_E_NOMEM;\n    }\n\n    // Create the Burrow. handle_count=1', '    if (tells) (void)kobj_dma_tell(kd, p);\n    struct retain_hold *hold;\n    if (!retain_hold_new(kobj_dma_retainee(kd), p->account, &hold)) {\n        handle_put(&hh);\n        return -T_E_NOMEM;\n    }\n\n    // Create the Burrow. handle_count=1')
SUITE3 = {'kernel/dma_handle.c': [('&& !allowance_without_registers(to));', '&& (!allowance_without_registers(to) || to != NULL));')],
          'kernel/syscall.c': [EARLY], 'mm/devmem.c': [('    if (!*is) {\n', '    if (!*is || bytes) {\n')]}
SUITE4 = {'kernel/syscall.c': [('        if (burrow_unmap(p, vaddr, kd->size) != 0) extinction("SYS_DMA_MAP: the mapping just made is not there");\n', '')]}
REGION2 = {'mm/devmem.c': [('pa_to_kva(pa + done);', 'pa_to_kva(pa);')], 'kernel/syscall.c': [EARLY, ('    if (!kobj_dma_has_address(kd, p))      { handle_put(&hh); return -1; }\n', '    if (devmem_rules())                    { handle_put(&hh); return -1; }\n')]}
# Round 52's: the name of the second who was told, and a refused telling that goes on paying.
SUITE5 = {'kernel/dma_handle.c': [('m == DEVMEM_FIRST && to &&', 'm == DEVMEM_BEFORE && to &&')],
          'kernel/syscall.c': [('        retain_hold_put(hold);\n        return -T_E_NOMEM;\n    }\n    vma_retain_in', '        return -T_E_NOMEM;\n    }\n    vma_retain_in')]}
if mode == 'suite5':
    SUITE, TESTS = SUITE5, {'devmem.lost_under_the_name_of_who_was_told', 'devmem.only_so_much_is_told'}
if mode == 'suite3':
    SUITE, TESTS = SUITE3, {'devmem.who_learns_where_a_surface_lies', 'devmem.a_map_that_fails_tells_nobody', 'devmem.only_so_much_is_told'}
if mode == 'suite4':
    SUITE, TESTS = SUITE4, {'devmem.only_so_much_is_told'}
if mode == 'region2':
    SUITE, TESTS = REGION2, {'devmem.a_frame_wants_an_allowance_as_large', 'devmem.who_learns_where_a_surface_lies', 'devmem.a_map_that_fails_tells_nobody'}
if mode == 'suite2':
    SUITE, TESTS = SUITE2, {'scheduler.preemption_smoke', 'devmem.a_device_may_outlive_its_driver', 'devmem.only_so_much_is_told', 'devmem.its_pages_go_to_nobody_again'}
if mode == 'noline':
    SUITE, TESTS = NOLINE, {'timerwait.earliest_deadline', 'irqfwd.refuses_what_the_tree_leaves_open'}
if mode == 'region':
    SUITE, TESTS = REGION, {'devmem.a_buffer_is_given_once', 'devmem.who_learns_where_a_surface_lies', 'devmem.its_pages_go_to_nobody_again', 'devmem.is_not_cached_in_a_program', 'devmem.a_frame_wants_an_allowance_as_large', 'directmap.is_the_map'}
if sys.argv[1] == 'apply':
    for f, pairs in (SUITE if suite else BOARDS).items():
        p = pathlib.Path(f); s = p.read_text()
        for a, b in pairs:
            assert s.count(a) == 1, (f, a, s.count(a)); s = s.replace(a, b)
        p.write_text(s)
elif suite:
    red, name = set(), ''
    for line in pathlib.Path({'noline': 'logs/console_without_a_line/serial', 'region': 'logs/devices_reach_a_part/serial', 'region2': 'logs/devices_reach_a_part/serial'}.get(mode, 'build/boot.log')).read_text(errors='replace').splitlines():
        if m := re.search(r'\[test\] (\S+) \.\.\.', line): name = m[1]
        if re.search(r'(^|\s)FAIL: ', line): red.add(name)
    print(f"SUMMARY {'OK  ' if TESTS <= red else 'MISS'} plant: not red though planted {sorted(TESTS - red)}; {len(red)} red in all")
    sys.exit(not TESTS <= red)
else:
    red = set(re.findall(r'^FAIL (\w+):', pathlib.Path('out').read_text(), re.M))
    print(f"SUMMARY {'OK  ' if red == RED else 'MISS'} plant: red too many {sorted(red - RED)}, not red though planted {sorted(RED - red)}")
    sys.exit(red != RED)
