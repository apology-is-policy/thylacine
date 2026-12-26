#!/usr/bin/env python3
"""Ask Mesa's Venus renderer for rings that a made-up compositor refuses in every way, and count the numbers that are left."""
if not __debug__:raise SystemExit(__file__+': run without -O or PYTHONOPTIMIZE: its verdicts are asserts')
import argparse
import re
import subprocess
from pathlib import Path

CUT = ['thylacine_wait_begin', 'thylacine_wait_end', 'thylacine_ridx_alloc', 'thylacine_ridx_free', 'thylacine_shmem_destroy_now_locked', 'thylacine_shmem_create']
CLIENT, RENDERER = 'client', 'renderer'
# What each family's mint returns, in one word or for each answer to the destroy verb. The ring's rows are the memory's.
WANT = {'none': '0', 'full': '1', 'stall': '1', 'spent': '2', 'no-open': '1', 'eio-not-made': '1 -1 1 1 1 1',
        'eio-made': '1 -1 -1 -1 1 1', 'eintr-made': '1 -1 -1 -1 1 1', 'no-info': '1 -1 -1 -1 1 1', 'odd-info': '1 -1 -1 -1 1 1'}
WAIT = '   if (w->wait_begin)\n      w->wait_begin(w->wait_arg);\n   more = warp_again(a);\n   if (w->wait_end)\n      w->wait_end(w->wait_arg);\n'
RING_DEAD = 'int warp_ring_destroy(struct warp_conn *w, uint32_t ridx)\n{\n   char path[64];\n   if (w->wedged || w->ctx == 0)\n'
MUTANTS = {
    'number-lost': (RENDERER, 'if (rc > 0)\n         thylacine_ridx_free', 'if (0)\n         thylacine_ridx_free'),
    'number-always-freed': (RENDERER, 'if (rc > 0)\n         thylacine_ridx_free', 'if (1)\n         thylacine_ridx_free'),
    'unmapped-ring-stands': (RENDERER, 'if (warp_ring_destroy(&tly->warp, (uint32_t)ridx) == 0)', 'if (0)'),
    'unmapped-freed-unasked': (RENDERER, 'if (warp_ring_destroy(&tly->warp, (uint32_t)ridx) == 0)', 'warp_ring_destroy(&tly->warp, (uint32_t)ridx);'),
    'full-keeps': (CLIENT, 'if (n == -ENOMEM)\n         return 1;', 'if (n == -ENOMEM)\n         return -1;'),
    'stall-keeps': (CLIENT, 'if (n == -EAGAIN)\n         return 1;', 'if (n == -EAGAIN)\n         return -1;'),
    'stall-not-awaited': (CLIENT, 'while (n == -EAGAIN && mint_again(w, &again));\n   if (n != (long)vlen)', 'while (0 && mint_again(w, &again));\n   if (n != (long)vlen)'),
    'spent-untold': (CLIENT, 'return WARP_SPENT;', 'return 1;'),
    'duplicate-torn-down': (CLIENT, 'if (n == -EINVAL)\n         return -1;', 'if (n == -EINVAL)\n         return slot_reclaim(w, family, slot);'),
    'duplicate-freed': (CLIENT, 'if (n == -EINVAL)\n         return -1;', 'if (n == -EINVAL)\n         return 1;'),
    'made-and-freed': (CLIENT, 'return slot_reclaim(w, family, slot); /* EIO', 'return 1; /* EIO'),
    'made-and-kept': (CLIENT, 'return slot_reclaim(w, family, slot); /* EIO', 'return -1; /* EIO'),
    'unreadable-kept': (CLIENT, 'sizeof(info)) <= 0)\n      return slot_reclaim(w, family, slot);\n   rid', 'sizeof(info)) <= 0)\n      return -1;\n   rid'),
    'odd-info-kept': (CLIENT, 'if (rid <= 0)\n      return slot_reclaim(w, family, slot);', 'if (rid <= 0)\n      return -1;'),
    'silence-is-yes-open': (CLIENT, 'return (fd == -ENOENT) ? 1 : -1;', 'return 1;'),
    'silence-is-yes-write': (CLIENT, 'n == -ENOENT)\n      return 1;\n   return -1;', 'n == -ENOENT)\n      return 1;\n   return 1;'),
    'absence-is-no': (CLIENT, 'return (fd == -ENOENT) ? 1 : -1;', 'return -1;'),
    'unopened-keeps': (CLIENT, 'return 1; /* it never', 'return -1; /* it never'),
    'dead-keeps': (CLIENT, '   if (w->wedged || w->ctx == 0)\n      return 1;\n', '   if (w->wedged || w->ctx == 0)\n      return -1;\n'),
    'gone-is-no': (CLIENT, '(long)(sizeof(verb) - 1) || n == -ENOENT)', '(long)(sizeof(verb) - 1))'),
    'half-is-yes': (CLIENT, 'if (n == (long)(sizeof(verb) - 1) || n == -ENOENT)', 'if (n >= 0 || n == -ENOENT)'),
    'dead-asked-again': (CLIENT, 'return more && !w->wedged;', 'return more;'),
    'lock-kept': (CLIENT, WAIT, '   more = warp_again(a);\n'),
    'lock-let-go-late': (CLIENT, WAIT, '   more = warp_again(a);\n   w->wait_begin(w->wait_arg);\n   w->wait_end(w->wait_arg);\n'),
    'dead-ring-asked': (CLIENT, RING_DEAD + '      return -1;', RING_DEAD.replace('w->wedged || ', '') + '      return -1;'),
    'dead-ring-freed': (CLIENT, RING_DEAD + '      return -1;', RING_DEAD + '      return 0;'),
    'wrong-family': (CLIENT, 'return slot_mint(w, "ring", ridx,', 'return slot_mint(w, "mem", ridx,'),
}
p = argparse.ArgumentParser(description=__doc__)
p.add_argument('mesa', type=Path, help='Mesa with the patches beside this applied')
p.add_argument('output', type=Path, help='a new directory')
p.add_argument('--cc', default='/opt/homebrew/opt/llvm/bin/clang')
p.add_argument('--mutant', choices=sorted(MUTANTS), help='plant this fault, and want the harness to see it')
a = p.parse_args()
a.output.mkdir(parents=True, exist_ok=False)
winsys = a.mesa/'src/gallium/winsys/virgl/thylacine'
text = {CLIENT: (winsys/'warp_client.c').read_text(), RENDERER: ''}
src = (a.mesa/'src/virtio/vulkan/vn_renderer_thylacine.c').read_text()
for name in CUT:
    m = re.findall(r'(?ms)^static (?:int|void|struct vn_renderer_shmem \*)\n'+name+r'\([^;{]*\)\n\{\n.*?^\}\n', src)
    assert len(m) == 1, (name, len(m))
    text[RENDERER] += m[0]
if a.mutant:
    where, old, new = MUTANTS[a.mutant]
    assert text[where].count(old) == 1, (a.mutant, text[where].count(old), old)
    text[where] = text[where].replace(old, new)
(a.output/'warp_client.c').write_text(text[CLIENT])
(a.output/'warp_client.h').write_text((winsys/'warp_client.h').read_text())
(a.output/'renderer.inc').write_text(text[RENDERER])
(a.output/'thyla').mkdir()
(a.output/'thyla/account.h').write_text((Path(__file__).resolve().parents[4]/'usr/lib/libt/include/thyla/account.h').read_text())
(a.output/'thyla/syscall.h').write_text('''#include <stddef.h>
long t_open(long, const char *, size_t, unsigned long); long t_close(long); long t_read(long, void *, size_t); long t_pread(long, void *, size_t, long);
long t_write(long, const void *, size_t); long t_weft_map(long, long); long t_yield(void); long t_account(long, unsigned long, void *, size_t);
struct timespec; int fake_clock(int, struct timespec *); int fake_sleep(const struct timespec *, void *);
enum { T_OREAD, T_OWRITE, T_E_NOENT = 2 };
#define T_WALK_OPEN_FROM_ROOT (-1l)
#define clock_gettime(c, t) fake_clock((int)(c), t)
#define nanosleep fake_sleep
''')
exe = a.output/'ring-index'
subprocess.run([a.cc, '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-g', '-fsanitize=address,undefined', '-I', str(a.output),
                str(Path(__file__).resolve().with_suffix('.c')), '-o', str(exe)], check=True)
run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
codes = subprocess.run([str(exe), 'codes'], capture_output=True, text=True, timeout=30)
wrong = []
lines = codes.stdout.splitlines()
if codes.returncode == 1 and lines[-1].startswith('FAIL '):
    wrong.append(lines.pop())
else:
    assert codes.returncode == 0 and len(lines) == 3 * len(WANT) * 6, (codes.returncode, len(lines), codes.stderr[-600:])
for line in lines:
    family, fault, reclaim, rc, *_ = line.replace(':', '').split()
    want = WANT[fault].split()
    want = want[int(reclaim)] if len(want) > 1 else want[0]
    if rc != want:
        wrong.append(f'FAIL {family} {fault}, reclaim {reclaim}: {rc}, not {want}')
print(run.stdout + run.stderr[-600:] + ''.join(w+'\n' for w in wrong[:3]), end='')
if a.mutant:
    seen = (run.returncode == 1 and run.stdout.startswith('FAIL ')) or bool(wrong)
    print(f'{a.mutant}: '+('seen' if seen else 'NOT SEEN'))
    raise SystemExit(not seen)
assert run.returncode == 0 and run.stdout == 'ALL OK\n' and not wrong, run.returncode
