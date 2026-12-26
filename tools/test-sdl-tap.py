#!/usr/bin/env python3
"""Compile the SDL port's display client with a compositor and a kernel of the test's own."""
if not __debug__: raise SystemExit(__file__ + ': run without -O or PYTHONOPTIMIZE: its verdicts are asserts')
from pathlib import Path
import argparse, platform, re, subprocess
TAP = 'usr/ports/sdl2/thylacine/thyla_tap.c'
MUTANTS = {     # what the client would do wrong; 'other-end' moves the Rust end instead, which the pin must refuse
    'sends-anyway': ('    if (rc != 0)\n        return rc == -ENOSPC || rc == -EAGAIN ? -ENOMEM : rc;\n', '    (void)rc;\n'),
    'none-is-busy': ('return rc == -ENOSPC || rc == -EAGAIN ? -ENOMEM : rc;', 'return rc;'),
    'keeps-it': ('    (void)tap_voucher(T_VOUCHER_CLOSE, &done);\n', '    (void)done;\n'),
    'part-pages': ('((row * h + 4095) & ~(uint64_t)4095)', '(row * h)'),
    'wraps': ('    if (h != 0 && row > UINT64_MAX / 4 / h)\n        return UINT64_MAX;\n', ''),
    'short-word': ('for (int shift = 60;', 'for (int shift = 56;'),
    'no-room-is-fatal': ('rc == -ENOMEM ? -3 : -1', '-1'),
    'holds-both': ('    if (va == 0) {\n', '    if (0) {\n'),
    'gives-up-for-anything': ('    if (va == 0) {\n', '    if (va <= 0) {\n'),
    'keeps-the-refused': ('    if (va <= 0) {\n        t_close(*fd);\n        return 0;', '    if (va <= 0) {\n        return 0;'),
    'names-the-old': ('        t->weave_fd = -1;\n        t->map_va = 0;\n', '        t->weave_fd = -1;\n'),
    'resize-unpaid': ('long rc = tap_write_funded(t->ctl, w, h, cmd, p);', 'long rc = t_write(t->ctl, cmd, (size_t)(p - cmd));'),
}
p = argparse.ArgumentParser(description=__doc__)
p.add_argument('output', type=Path); p.add_argument('--cc', default='/opt/homebrew/opt/llvm/bin/clang')
p.add_argument('--mutant', choices=[*MUTANTS, 'other-end']); a = p.parse_args()
r = Path(__file__).resolve().parent.parent; a.output.mkdir(parents=True, exist_ok=False); o = a.output.resolve()
tap = (r / TAP).read_text()
if a.mutant in MUTANTS:
    old, new = MUTANTS[a.mutant]; assert tap.count(old) == 1, a.mutant; tap = tap.replace(old, new)
(o / 'thyla_tap.c').write_text(tap); (o / 'thyla_tap.h').write_text((r / TAP).with_suffix('.h').read_text())
# The other end of the word and of the size, which a change there alone must not leave behind.
fund = (r / 'usr/lib/libhalcyon/src/fund.rs').read_text()
if a.mutant == 'other-end': fund = fund.replace('WEAVE_SLOTS: u32 = 3;', 'WEAVE_SLOTS: u32 = 4;')
head = (r / TAP).with_suffix('.h').read_text()
slots = re.search(r'#define THYLA_WEAVE_SLOTS\s+(\d+)', head)[1]
pins = [f'WEAVE_SLOTS: u32 = {slots};', 'const PAGE: u64 = 4096;', 'write!(line, " fund={id:016x}")']
gone = [x for x in pins if fund.count(x) != 1]
if a.mutant == 'other-end': assert gone == pins[:1], gone; print('PASS other-end mutant refused by the pin'); raise SystemExit(0)
assert not gone, gone
# The calls the client makes, as functions of the test; the numbers and records are the real ones.
real = (r / 'usr/lib/libt/include/thyla/syscall.h').read_text(); (o / 'thyla').mkdir()
macros = [re.search(rf'^#define\s+{n}\b.*$', real, re.M)[0] for n in ('T_WALK_OPEN_FROM_ROOT', 'T_OREAD', 'T_OWRITE', 'T_ORDWR')]
(o / 'thyla/syscall.h').write_text('\n'.join(['#pragma once', *macros,
    'long t_open(long, const char *, unsigned long, unsigned long);', 'long t_close(long);', 'long t_weft_map(long, unsigned long);',
    'long t_read(long, void *, unsigned long);', 'long t_write(long, const void *, unsigned long);',
    'long t_account(long, unsigned long, void *, unsigned long);']) + '\n')
sdk = ['-isysroot', subprocess.check_output(['xcrun', '--show-sdk-path'], text=True).strip()] if platform.system() == 'Darwin' else []
for opt in '02':
    exe = o / f'test-O{opt}'
    cmd = [a.cc, *sdk, '-O' + opt, '-g', '-std=gnu11', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-Wall', '-Wextra', '-Werror',
           '-Wno-unused-function', f'-I{o}', f'-I{r}/usr/lib/libt/include', str(r / 'tools/host-tests/sdl-tap.c'), '-o', str(exe)]
    subprocess.run(cmd, check=True)
    res = subprocess.run([str(exe)], capture_output=True, text=True); out = res.stdout + res.stderr
    (o / f'run-O{opt}.log').write_text(out)
    if a.mutant: assert res.returncode != 0 and re.search(r'Assertion.*failed', out), out
    else: assert res.returncode == 0, out; print(res.stdout, end='')
if a.mutant: print(f'PASS {a.mutant} mutant refused by the test')
