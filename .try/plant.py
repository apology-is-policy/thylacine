"""plant.py apply|judge: takes out the questions asked of an AUX UART, all at once, and says whether exactly the boards that are there for them turn red."""
import pathlib, re, sys
EDITS = {'arch/arm64/uart.c': [('        if (!(mmio_read32((uintptr_t)power, 0) & AUX_POWER_UART)) return false;\n', '        (void)power;\n'),
                               ('        if (!(mmio_read32((uintptr_t)pa, AUX_CNTL) & AUX_CNTL_TX)) return false;\n', '')],
         'arch/arm64/console_tree.c': [('    if (aux && !aux_power(node, pa, &power)) return CONSOLE_NO_REGISTERS;\n', '    if (aux) (void)aux_power(node, pa, &power);\n')]}
WANT = {'aux_uart_without_a_switch', 'aux_uart_is_off'}
if sys.argv[1] == 'apply':
    for f, pairs in EDITS.items():
        p = pathlib.Path(f); s = p.read_text()
        for a, b in pairs:
            assert s.count(a) == 1, (f, a, s.count(a)); s = s.replace(a, b)
        p.write_text(s)
else:
    red = set(re.findall(r'^FAIL (\w+):', pathlib.Path('out').read_text(), re.M))
    print(f"SUMMARY {'OK  ' if red == WANT else 'MISS'} plant: red {sorted(red)}, not red though planted {sorted(WANT - red)}")
    sys.exit(red != WANT)
