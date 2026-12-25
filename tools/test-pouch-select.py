#!/usr/bin/env python3
"""Run Pouch's select against a scripted poll: what it counts, what it waits past, and the sets of a call that fails."""
if not __debug__:raise SystemExit(__file__+': run without -O or PYTHONOPTIMIZE: its verdicts are asserts')
import argparse
import subprocess
from pathlib import Path

OUT = '\t\tif (count || !rc) {\n'
MUTANTS = {
    'sets-cleared-each-round': [(OUT, '\t\tif (rfds) FD_ZERO(rfds);\n\t\tif (wfds) FD_ZERO(wfds);\n\t\tif (efds) FD_ZERO(efds);\n'+OUT)],
    'answers-a-hang-up': [(OUT, '\t\tif (1) {\n')],
    'keeps-the-hung-up': [('\t\t\tif (!pfds[i].revents) pfds[silent++]', '\t\t\tif (1) pfds[silent++]')],
    'time-starts-again': [('wait_ms = ns > 0 ? (int)((ns + 999999LL) / 1000000LL) : 0;', '(void)ns; wait_ms = timeout_ms;')],
    'time-never-ends': [('ns > 0 ? (int)((ns + 999999LL) / 1000000LL) : 0', '-1')],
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
}
p = argparse.ArgumentParser(description=__doc__)
p.add_argument('musl', type=Path, help='musl with the Pouch series applied')
p.add_argument('output', type=Path, help='a new directory')
p.add_argument('--cc', default='/opt/homebrew/opt/llvm/bin/clang')
p.add_argument('--mutant', choices=sorted(MUTANTS), help='take this one out, and want the harness to see it')
a = p.parse_args()
r = Path(__file__).resolve().parent
a.output.mkdir(parents=True, exist_ok=False)
s = (a.musl/'src/select/select.c').read_text()
for old, new in MUTANTS.get(a.mutant, []):
    assert s.count(old) == 1, (a.mutant, s.count(old), old)
    s = s.replace(old, new)
(a.output/'select.c').write_text(s)
(a.output/'syscall.h').write_text('#define hidden\nstatic long __syscall_ret(long r) { errno = (int)-r; return -1; }\n')
(a.output/'_pouch_signal.h').write_text(
    '#define POUCH_POLL_NFDS_MAX 1024\n'
    'int __pouch_poll_wait(struct pollfd *, nfds_t, int, const sigset_t *);\n'
    'int __pouch_select(int, fd_set *restrict, fd_set *restrict, fd_set *restrict, struct timeval *restrict, const sigset_t *restrict);\n'
    'int harness_clock(clockid_t, struct timespec *);\n')
exe = a.output/'pouch-select'
subprocess.run([a.cc, '-std=gnu11', '-Wall', '-Wextra', '-Wno-unused-value', '-g', '-fsanitize=address,undefined', '-I', str(a.output), '-c',
                '-Dselect=pouch_select', '-Dclock_gettime=harness_clock', str(a.output/'select.c'), '-o', str(a.output/'select.o')], check=True)
subprocess.run([a.cc, '-std=gnu11', '-Wall', '-Wextra', '-g', '-fsanitize=address,undefined', str(r/'host-tests/pouch-select.c'),
                str(a.output/'select.o'), '-o', str(exe)], check=True)
run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
print(run.stdout + run.stderr[-600:], end='')
if a.mutant:
    seen = run.returncode == 1 and run.stdout.startswith('FAIL ')
    print(f'{a.mutant}: '+('seen' if seen else 'NOT SEEN'))
    raise SystemExit(not seen)
assert run.returncode == 0 and run.stdout == 'ALL OK\n', run.returncode
