#!/usr/bin/env python3
"""Exercise Pouch's fstat, ioctl and isatty against a mocked kernel SYS_fstat: EBADF for a dead descriptor,
and ioctl's descriptor requests against a mocked fcntl."""
if not __debug__:raise SystemExit(__file__+': run without -O or PYTHONOPTIMIZE: its verdicts are asserts')
import argparse
import hashlib
import json
import platform
import re
import subprocess
from pathlib import Path

MUTANTS = {
    'refuse-enotty': [('ioctl.c', '\terrno = dead ? EBADF : ENOTTY;\n', '\terrno = dead ? ENOTTY : ENOTTY;\n')],
    'refuse-ebadf': [('ioctl.c', '\terrno = dead ? EBADF : ENOTTY;\n', '\terrno = dead ? EBADF : EBADF;\n')],
    'high-number-unasked': [('ioctl.c', 'int dead = fd < 0 || ', 'int dead = fd < 0 || fd > 0xffff || ')],
    'negative-asks-kernel': [('ioctl.c', 'int dead = fd < 0 || ', 'int dead = ')],
    'winsz-site-enotty': [('ioctl.c', '\t\t\t\treturn 0;\n\t\t\t}\n\t\t\treturn refuse_fd(fd);\n',
                           '\t\t\t\treturn 0;\n\t\t\t}\n\t\t\terrno = ENOTTY; return -1;\n')],
    'null-before-fd': [('ioctl.c', '\t\tif (pts_resolve(fd, &n, &fk) != 0) return refuse_fd(fd);\n\t\tif (!tio) { errno = EFAULT; return -1; }\n\t\tif (pts_ctl_read',
                        '\t\tif (!tio) { errno = EINVAL; return -1; }\n\t\tif (pts_resolve(fd, &n, &fk) != 0) return refuse_fd(fd);\n\t\tif (pts_ctl_read')],
    'cons-null-eperm': [('ioctl.c', 'errno = ws ? EPERM : EFAULT;', 'errno = EPERM;')],
    'fionread-stream-lost': [('ioctl.c', 'ssize_t r = v.waiting;', 'ssize_t r = 0;')],
    'fionread-empty-fails': [('ioctl.c', 'if (r < 0) r = 0;', 'if (r < 0) return -1;')],
    'read-is-cancellable': [('ioctl.c', 'long r = __syscall(SYS_read, cfd, buf, n);', 'long r = read(cfd, buf, n);')],
    'read-leaves-it-open': [('ioctl.c', '\t__syscall(SYS_close, cfd);\n\treturn r;\n', '\treturn r;\n')],
    'close-is-cancellable': [('ioctl.c', '\t__syscall(SYS_close, cfd);\n\treturn r;\n', '\tclose(cfd);\n\treturn r;\n')],
    'write-is-cancellable': [('ioctl.c', 'long w = __syscall(SYS_write, cfd, cmd, len);', 'long w = write(cfd, cmd, len);')],
    'write-close-is-cancellable': [('ioctl.c', '\t__syscall(SYS_close, cfd);\n\treturn (w', '\tclose(cfd);\n\treturn (w')],
    'fionread-is-cancellable': [('ioctl.c', '\t\t\t__pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cs);\n', '\t\t\tcs = PTHREAD_CANCEL_ENABLE;\n')],
    'fionread-keeps-the-state': [('ioctl.c', '\t\t\t__pthread_setcancelstate(cs, 0);\n', '\t\t\t(void)cs;\n')],
    'fionread-not-a-socket': [('ioctl.c', 'if (kind < 0) return refuse_fd(fd);', 'if (kind < 0) return -1;')],
    'pair-any-file': [('_pouch_pair.c', '\tif (!S_ISSOCK(st.st_mode)) {\n', '\tif (0) {\n')],
    'pair-null': [('ioctl.c', 'return refuse_fd(fd);\n\t\t\tif (!arg) { errno = EFAULT; return -1; }\n\t\t\t*(int *)arg = (int)p.waiting;', 'return refuse_fd(fd);\n\t\t\tif (arg) *(int *)arg = (int)p.waiting;')],
    'pair-unread-truth': [('ioctl.c', '*(int *)arg = (int)p.waiting;', '*(int *)arg = p.waiting != 0;')],
    'pair-accepted-too': [('ioctl.c', '|| p.kind != POUCH_UNIX_PAIR) return', ') return')],
    'fresh-is-a-pair': [('_pouch_pair.c', ' && is_nobodys(fd, p))', ' && is_nobodys(fd, p) && 0)')],
    'listener-is-dead': [('_pouch_pair.c', 'if (device == -EBADF) {', 'if (0) {')],
    'cloexec-unknown': [('ioctl.c', '\tcase FIOCLEX:\n\tcase FIONCLEX:\n', '\tcase -1:\n')],
    'cloexec-one-way': [('ioctl.c', 'req == FIOCLEX ? FD_CLOEXEC : 0', 'FD_CLOEXEC')],
    'nonblock-files-refused': [('ioctl.c', '\t\tint fl = fcntl(fd, F_GETFL);\n', '\t\treturn refuse_fd(fd);\n\t\tint fl = fcntl(fd, F_GETFL);\n')],
    'nonblock-null-first': [('ioctl.c', '\t\tint fl = fcntl(fd, F_GETFL);\n\t\tif (fl < 0) return -1;\n\t\tif (!arg) { errno = EFAULT; return -1; }\n',
                             '\t\tif (!arg) { errno = EFAULT; return -1; }\n\t\tint fl = fcntl(fd, F_GETFL);\n\t\tif (fl < 0) return -1;\n')],
    'nonblock-one-way': [('ioctl.c', ': fl & ~O_NONBLOCK);', ': fl);')],
    'nonblock-drops-append': [('ioctl.c', '? fl | O_NONBLOCK :', '? O_NONBLOCK :')],
    'fstat-flat': [('fstat.c', '\tif (rc < 0)    return __syscall_ret(rc);\n', '\tif (rc < 0)    return __syscall_ret(-1);\n')],
    'tty-refused-raw': [('ioctl.c', '\tif (r != -EACCES) return __syscall_ret(r);\n\terrno = refused;\n', '\t(void)refused; return __syscall_ret(r);\n')],
    'tty-every-error': [('ioctl.c', '\tif (r != -EACCES) return __syscall_ret(r);\n', '\tif (r >= 0) return __syscall_ret(r);\n')],
    'gpgrp-eperm': [('ioctl.c', 'return tty_answer(r, ENOTTY);\n\t\t/* 0 = no foreground', 'return tty_answer(r, EPERM);\n\t\t/* 0 = no foreground')],
    'spgrp-asks-nothing': [('ioctl.c', 'if (r == -EACCES && __syscall(SYS_tty_get_fg, fd) == -EACCES)', 'if (0)')],
    'spgrp-always-enotty': [('ioctl.c', 'if (r == -EACCES && __syscall(SYS_tty_get_fg, fd) == -EACCES)', 'if (r == -EACCES)')],
    'sctty-enotty': [('ioctl.c', 'return tty_answer(__syscall(SYS_tty_acquire, fd), EPERM);', 'return tty_answer(__syscall(SYS_tty_acquire, fd), ENOTTY);')],
}
p = argparse.ArgumentParser(description=__doc__)
p.add_argument('musl', type=Path)
p.add_argument('output', type=Path)
p.add_argument('--cc', default='/opt/homebrew/opt/llvm/bin/clang')
p.add_argument('--mutant', choices=sorted(MUTANTS))
a = p.parse_args()
r = Path(__file__).resolve().parent.parent
a.output.mkdir(parents=True, exist_ok=False)
inputs = [Path(__file__), r/'tools/host-tests/pouch-fstat-ebadf.c']

def read(rel):
    f = a.musl/rel
    inputs.append(f)
    return f.read_text()

def under_test(rel, dest):
    s = read(rel)
    for file, old, new in MUTANTS.get(a.mutant, []):
        if rel.endswith('/'+file):
            assert s.count(old) == 1, (a.mutant, old)
            s = s.replace(old, new)
    s = re.sub(r'(?m)^#include "(?:syscall|pthread_impl)\.h"$', '/* host boundary: harness dispatch */', s)
    s = re.sub(r'(?m)^#include <sys/stat\.h>$', '#include "linux-stat.h"', s)
    s = re.sub(r'(?m)^#include <(?:sys/ioctl|termios)\.h>$', '#include "linux-tty.h"', s)
    (a.output/dest).write_text(s)

def bits(name):
    """The aarch64 header musl's include order picks: the arch's own, else generic."""
    own = a.musl/'arch/aarch64/bits'/name
    return read(str((own if own.exists() else a.musl/'arch/generic/bits'/name).relative_to(a.musl)))

# Syscall numbers as the preprocessor leaves them: syscall.h.in redefines some (fstat 0xFFFF, then 50).
sysin = a.musl/'arch/aarch64/bits/syscall.h.in'
inputs.append(sysin)
macros = subprocess.run([a.cc, '-E', '-dM', '-x', 'c', str(sysin)], capture_output=True, text=True, check=True).stdout
final = dict(re.findall(r'(?m)^#define __NR_(\w+) (\S+)$', macros))
unimpl = re.findall(r'(?m)^#define POUCH_SYSCALL_UNIMPL\s+(\S+)$', read('arch/aarch64/syscall_arch.h'))
assert len(unimpl) == 1, unimpl
nums = ['#define POUCH_SYSCALL_UNIMPL %s' % unimpl[0]]
for name in ('fstat', 'poll', 'read', 'write', 'close', 'io_setup', 'tty_acquire', 'tty_set_fg', 'tty_get_fg', 'thyla_set_nonblock'):
    assert name in final, name
    nums.append('#define SYS_%s %s' % (name, final[name]))
assert int(final['fstat'], 0) != int(unimpl[0], 0), 'SYS_fstat is still the unimplemented sentinel'
(a.output/'sysnums.h').write_text('\n'.join(nums)+'\n')

sh = read('src/internal/syscall.h')
disp = re.findall(r'(?m)^#define (?:__SYSCALL_(?:NARGS_X|NARGS|CONCAT_X|CONCAT|DISP)\b|(?:__)?syscall\(\.\.\.\)).*$', sh)
assert len(disp) == 7, disp
(a.output/'dispatch-under-test.h').write_text('\n'.join(disp)+'\n')

# musl's aarch64 struct stat over the host's member types; macOS spells __unused as a macro.
stat = re.sub(r'\b__unused\b', '__unused_pad', bits('stat.h'))
modes = re.findall(r'(?m)^#define S_IS?F?(?:MT|SOCK)\b.*$', read('include/sys/stat.h'))
assert len(modes) == 3, modes
# glibc's <fcntl.h> defines a struct stat and two of the modes of its own: musl's go by another name.
undef = ''.join('#undef %s\n' % re.match(r'#define (\w+)', m)[1] for m in modes)
(a.output/'linux-stat.h').write_text('#ifndef LINUX_STAT_H\n#define LINUX_STAT_H\n#define stat pouch_stat\n'+stat+undef+'\n'.join(modes)+'\n#endif\n')
termios = read('include/termios.h')
types = re.findall(r'(?m)^typedef unsigned (?:char|int) (?:cc_t|speed_t|tcflag_t);$|^#define NCCS \d+$', termios)
assert len(types) == 4, types
winsize = re.findall(r'(?m)^STRUCT winsize \{.*\};$', read('include/alltypes.h.in'))
assert len(winsize) == 1, winsize
ioctl = bits('ioctl.h')
assert ioctl.count('#include <bits/ioctl_fix.h>\n') == 1
ioctl = ioctl.replace('#include <bits/ioctl_fix.h>\n', bits('ioctl_fix.h'))
(a.output/'linux-tty.h').write_text('#ifndef LINUX_TTY_H\n#define LINUX_TTY_H\n'+'\n'.join(types)+'\n'+bits('termios.h')+
                                    ioctl+winsize[0].replace('STRUCT', 'struct', 1)+'\n#endif\n')

for rel, dest in [('src/stat/fstat.c', 'fstat-under-test.c'), ('src/misc/ioctl.c', 'ioctl-under-test.c'),
                  ('src/unistd/isatty.c', 'isatty-under-test.c'), ('src/network/_pouch_pair.c', 'pair-under-test.c'), ('src/internal/syscall_ret.c', 'syscall-ret-under-test.c')]:
    under_test(rel, dest)
for rel in ('src/internal/_pouch_fd.h', 'src/internal/_pouch_net.h', 'src/internal/_pouch_pair.h'):
    (a.output/Path(rel).name).write_text(read(rel))

(a.output/'inputs.json').write_text(json.dumps({str(x): hashlib.sha256(x.read_bytes()).hexdigest() for x in inputs}, indent=2)+'\n')
sdk = ['-isysroot', subprocess.check_output(['xcrun', '--show-sdk-path'], text=True).strip()] if platform.system() == 'Darwin' else ['-D_DEFAULT_SOURCE']
for opt in ('0', '2'):
    exe = a.output.resolve()/('test-O'+opt)
    cmd = [a.cc, *sdk, '-std=c11', '-O'+opt, '-g', '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-Wall', '-Wextra', '-Werror',
           '-I'+str(a.output.resolve()), str(inputs[1]), '-o', str(exe)]
    (a.output/f'compile-O{opt}.json').write_text(json.dumps(cmd)+'\n')
    with (a.output/f'compile-O{opt}.log').open('w') as log:
        subprocess.run(cmd, stdout=log, stderr=subprocess.STDOUT, check=True)
    result = subprocess.run([str(exe)], capture_output=True, text=True)
    (a.output/f'run-O{opt}.log').write_text(result.stdout+result.stderr)
    print(result.stdout, end='')
    assert 'AddressSanitizer' not in result.stderr and 'runtime error:' not in result.stderr
    assert result.returncode in (0, 1), result.returncode
    if a.mutant:
        assert result.returncode == 1 and 'FAIL ' in result.stdout, a.mutant
    else:
        assert result.returncode == 0 and 'FAIL ' not in result.stdout
