#!/usr/bin/env python3
"""Compile Mesa's client of /srv/warp, as the patch series makes it, with a server, an account and a kernel of the test's own."""
if not __debug__: raise SystemExit(__file__ + ': run without -O or PYTHONOPTIMIZE: its verdicts are asserts')
from pathlib import Path
import argparse, platform, re, subprocess
DIR = 'src/gallium/winsys/virgl/thylacine'
MUTANTS = {     # what the client would do wrong
    'sends-anyway': ('   if (rc != 0)\n      return rc;\n   w->voucher_left -= takes;', '   if (rc != 0)\n      return 0;\n   w->voucher_left -= takes;'),
    'part-blocks': ('   while (last < rest)\n      last <<= 1;\n   return size - rest + last;', '   (void)last;\n   return size;'),
    'counts-what-was-made': ('   w->voucher_left -= takes;\n', ''),
    'keeps-the-old': ('      voucher_close(w);\n      rc = voucher_create', '      rc = voucher_create'),
    'keeps-the-last': ('   voucher_close(w);\n   if (w->ctx != 0', '   if (w->ctx != 0'),
    'one-each': ('w->voucher == 0 || w->voucher_left < takes', '1'),
    'whole-or-nothing': ('rc == -ENOMEM && takes < WARP_BLOCK', '0'),
    'record-kept': ('         warp_bo_destroy(w, bo, -1); /* the mint', '         /* the mint'),
    'none-is-a-refusal': ('rc == -EBADF || rc == -ENOSPC || rc == -EAGAIN', '0'),
    'short-word': (' fund=%016llx', ' fund=%llx'),
}
p = argparse.ArgumentParser(description=__doc__)
p.add_argument('output', type=Path); p.add_argument('--cc', default='/opt/homebrew/opt/llvm/bin/clang')
p.add_argument('--mutant', choices=[*MUTANTS]); a = p.parse_args()
r = Path(__file__).resolve().parent.parent; a.output.mkdir(parents=True, exist_ok=False); o = a.output.resolve()
# The client is in no tree here: the series makes its files, which upstream Mesa does not have. A
# repository of its own, because git apply passes over every path outside the one it stands in.
m = o / 'mesa'; m.mkdir(); subprocess.run(['git', 'init', '-q', str(m)], check=True)
for f in sorted((r / 'usr/ports/mesa/patches').glob('*.patch')):
    subprocess.run(['git', '-C', str(m), 'apply', '--whitespace=nowarn', f'--include={DIR}/*', str(f)], check=True)
src = (m / DIR / 'warp_client.c').read_text()
if a.mutant:
    old, new = MUTANTS[a.mutant]; assert src.count(old) == 1, (a.mutant, src.count(old)); src = src.replace(old, new)
(o / 'warp_client.c').write_text(src); (o / 'warp_client.h').write_text((m / DIR / 'warp_client.h').read_text())
# What a buffer takes is the kernel's to say, so the test asks the kernel's own function.
dma = (r / 'kernel/dma_handle.c').read_text(); head = (r / 'kernel/include/thylacine/dma_handle.h').read_text()
cut = [re.findall(rf'(?ms)^{t} {n}\([^;{{]*\) \{{\n.*?^\}}\n', dma) for t, n in (('static unsigned', 'order_for_pages'), ('u64', 'kobj_dma_plan_pages'))]
assert [len(c) for c in cut] == [1, 1], cut
block = re.findall(r'(?m)^#define SKEIN_BLOCK(?:_PAGES)?\s.*$', head); assert len(block) == 2, block
(o / 'plan.inc').write_text('\n'.join(['#define PAGE_SIZE 4096ull', *block, cut[0][0], cut[1][0]]))
# The calls the client makes, as functions of the test; the numbers and records are the real ones.
real = (r / 'usr/lib/libt/include/thyla/syscall.h').read_text(); (o / 'thyla').mkdir()
macros = [re.search(rf'^#define\s+{n}\b.*$', real, re.M)[0] for n in ('T_WALK_OPEN_FROM_ROOT', 'T_OREAD', 'T_OWRITE')]
(o / 'thyla/syscall.h').write_text('\n'.join(['#pragma once', '#include <sched.h>', *macros,
    'long t_open(long, const char *, unsigned long, unsigned long);', 'long t_close(long);', 'long t_weft_map(long, unsigned long);',
    'long t_read(long, void *, unsigned long);', 'long t_pread(long, void *, unsigned long, long);', 'long t_write(long, const void *, unsigned long);',
    'long t_account(long, unsigned long, void *, unsigned long);', 'static inline void t_yield(void) { sched_yield(); }']) + '\n')
sdk = ['-isysroot', subprocess.check_output(['xcrun', '--show-sdk-path'], text=True).strip()] if platform.system() == 'Darwin' else []
for opt in '02':
    exe = o / f'test-O{opt}'
    cmd = [a.cc, *sdk, '-O' + opt, '-g', '-std=gnu11', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-Wall', '-Wextra', '-Werror',
           '-Wno-unused-function', f'-I{o}', f'-I{r}/usr/lib/libt/include', str(r / 'tools/host-tests/warp-client.c'), '-o', str(exe)]
    subprocess.run(cmd, check=True)
    res = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60); out = res.stdout + res.stderr
    (o / f'run-O{opt}.log').write_text(out)
    if a.mutant: assert res.returncode != 0 and re.search(r'Assertion.*failed', out), out
    else: assert res.returncode == 0, out; print(res.stdout, end='')
if a.mutant: print(f'PASS {a.mutant} mutant refused by the test')
