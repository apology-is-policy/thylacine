#!/usr/bin/env python3
"""Run Pouch's select, pselect, poll and ppoll against a scripted kernel: what they count, how long they wait, and the sets of a call that fails."""
if not __debug__:raise SystemExit(__file__+': run without -O or PYTHONOPTIMIZE: its verdicts are asserts')
import argparse
import re
import subprocess
from pathlib import Path

SELECT, POLL, HEAD = 'src/select/select.c', 'src/select/poll.c', 'src/internal/_pouch_signal.h'
OUT = '\t\tif (count || !rc) {\n'
MUTANTS = {
    'sets-cleared-each-round': [(OUT, '\t\tif (rfds) FD_ZERO(rfds);\n\t\tif (wfds) FD_ZERO(wfds);\n\t\tif (efds) FD_ZERO(efds);\n'+OUT)],
    'answers-a-hang-up': [(OUT, '\t\tif (1) {\n')],
    'keeps-the-hung-up': [('\t\t\tif (!pfds[i].revents) pfds[silent++]', '\t\t\tif (1) pfds[silent++]')],
    'time-starts-again': [('\t\t\tif (left < 0) left = 0;\n', '\t\t\tleft = ns;\n')],
    'time-never-ends': [('\t\t\tif (left < 0) left = 0;\n', '\t\t\tleft = -1;\n')],
    'hang-up-is-writable': [('if (r & (POLLOUT | POLLERR)) in', 'if (r & (POLLOUT | POLLERR | POLLHUP)) in')],
    'hang-up-is-not-read': [('if (r & (POLLIN | POLLERR | POLLHUP)) in', 'if (r & (POLLIN | POLLERR)) in')],
    'error-is-not-writable': [('if (r & (POLLOUT | POLLERR)) in', 'if (r & POLLOUT) in')],
    'counts-descriptors': [('!!(in & POLLIN) + !!(in & POLLOUT) + !!(in & POLLPRI)', '!!in')],
    'every-set': [('return in & p->events;', 'return in;')],
    'closed-is-silent': [('if (pfds[i].revents & POLLNVAL) return', 'if (0) return')],
    'sixty-four-at-most': [('\t\tpfds[npfd].fd = fd;\n', '\t\tif (npfd == 64) return __syscall_ret(-EINVAL);\n\t\tpfds[npfd].fd = fd;\n')],
    'clears-past-the-bits': [('fd < n; fd += word', 'fd < FD_SETSIZE; fd += word')],
    'clears-too-few-words': [('fd < n; fd += word', 'fd < n; fd += 2 * word')],
    'timeout-keeps-the-sets': [(OUT, '\t\tif (!rc) return 0;\n'+OUT)],
    'cut-at-an-int': [(POLL, 'ns <= INT_MAX * 1000000LL', '1'), (POLL, '(int)((ns + 999999) / 1000000)', '(int)(ns / 1000000 < INT_MAX ? (ns + 999999) / 1000000 : INT_MAX)')],
    'one-more-in-the-int': [(POLL, 'ns <= INT_MAX * 1000000LL', 'ns <= INT_MAX * 1000000LL + 1')],
    'rounded-down': [(POLL, '(ns + 999999) / 1000000', 'ns / 1000000')],
    'waits-with-all-held': [(POLL, '\t\t__syscall(SYS_note_mask, (long)m, 0L);\n', '')],
    'waits-with-none-held': [(POLL, '\t\t__syscall(SYS_note_mask, (long)m, 0L);\n', '\t\t__syscall(SYS_note_mask, (long)m, 0L); m = 0;\n')],
    'the-longest-wraps': [(HEAD, 't->tv_sec >= LLONG_MAX / 1000000000 ? LLONG_MAX\n\t    : t->tv_sec * 1000000000LL + t->tv_nsec', '(long long)((unsigned long long)t->tv_sec * 1000000000ULL + t->tv_nsec)')],
    'before-the-epoch': [(HEAD, 't->tv_sec < 0 || ', '')],
    'any-nanoseconds': [(HEAD, ' || t->tv_nsec >= 1000000000L', '')],
}
p = argparse.ArgumentParser(description=__doc__)
p.add_argument('musl', type=Path, help='musl with the Pouch series applied')
p.add_argument('output', type=Path, help='a new directory')
p.add_argument('--cc', default='/opt/homebrew/opt/llvm/bin/clang')
p.add_argument('--mutant', choices=sorted(MUTANTS), help='take this one out, and want the harness to see it')
a = p.parse_args()
r = Path(__file__).resolve().parent
a.output.mkdir(parents=True, exist_ok=False)
kern, bits = (r.parent/'kernel/include/thylacine/syscall.h').read_text(), (a.musl/'arch/aarch64/bits/syscall.h.in').read_text()
def one(text, pattern):
    found = re.findall(pattern, text)
    assert len(found) == 1, (pattern, found)
    return found[0]
numbers = {n: one(bits, rf'(?m)^#define __NR_{n}\s+(\d+)$') for n in ('poll', 'note_wait', 'note_mask')}
for n, value in numbers.items():
    assert one(kern, rf'\bSYS_{n.upper()}\s*=\s*(\d+)') == value, n
sources = {f: (a.musl/f).read_text() for f in (SELECT, POLL, HEAD, 'src/select/pselect.c', 'src/select/ppoll.c')}
for f, old, new in [m if len(m) == 3 else (SELECT, *m) for m in MUTANTS.get(a.mutant, [])]:
    assert sources[f].count(old) == 1, (a.mutant, sources[f].count(old), old)
    sources[f] = sources[f].replace(old, new)
for f, s in sources.items():
    if f != HEAD:
        name = Path(f).stem
        assert len(re.findall(rf'(?m)^int {name}\(', s)) == 1, f
        s = re.sub(rf'(?m)^int {name}\(', f'int pouch_{name}(', s).replace('clock_gettime(', 'harness_clock(')
    (a.output/Path(f).name).write_text(s)
# glibc's own headers include <features.h> too, and find this one first.
(a.output/'features.h').write_text('#if __has_include_next(<features.h>)\n#include_next <features.h>\n#endif\n#define hidden\n')
(a.output/'_pouch_pair.h').write_text('#define POUCH_DEVCLASS_SRV 1\n#define SYS_thyla_fd_devclass 0\n')
# The names that macOS gives other values are the system's here.
(a.output/'syscall.h').write_text('''#ifndef HARNESS_SYSCALL_H
#define HARNESS_SYSCALL_H
#include <errno.h>
#include <time.h>
#undef POLLRDNORM
#undef POLLWRNORM
#define POLLRDNORM 0x040
#define POLLWRNORM 0x100
long harness_call(long, long, long, long, long, long);
int harness_clock(clockid_t, struct timespec *);
static inline long __syscall_ret(long r) { errno = (int)-r; return -1; }
#define CALL1(n, a) harness_call(n, (long)(a), 0, 0, 0, 0)
#define CALL2(n, a, b) harness_call(n, (long)(a), (long)(b), 0, 0, 0)
#define CALL3(n, a, b, c) harness_call(n, (long)(a), (long)(b), (long)(c), 0, 0)
#define CALL5(n, a, b, c, d, e) harness_call(n, (long)(a), (long)(b), (long)(c), (long)(d), (long)(e))
#define PICK(n, a, b, c, d, e, it, ...) it
#define syscall_cp(...) PICK(__VA_ARGS__, CALL5, CALL4, CALL3, CALL2, CALL1)(__VA_ARGS__)
#define __syscall(...) PICK(__VA_ARGS__, CALL5, CALL4, CALL3, CALL2, CALL1)(__VA_ARGS__)
#endif
''')
exe = a.output/'pouch-select'
flags = ['-std=gnu11', '-D_GNU_SOURCE', '-Wall', '-Wextra', '-Wno-unused-value', '-g', '-fsanitize=address,undefined', '-D_NSIG=65', '-I', str(a.output),
         *(f'-DSYS_{n}={value}' for n, value in numbers.items())]
subprocess.run([a.cc, *flags, *(str(a.output/f) for f in ('select.c', 'pselect.c', 'poll.c', 'ppoll.c')), str(r/'host-tests/pouch-select.c'), '-o', str(exe)], check=True)
run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
print(run.stdout + run.stderr[-600:], end='')
if a.mutant:
    seen = run.returncode == 1 and run.stdout.startswith('FAIL ')
    print(f'{a.mutant}: '+('seen' if seen else 'NOT SEEN'))
    raise SystemExit(not seen)
assert run.returncode == 0 and run.stdout == 'ALL OK\n', run.returncode
