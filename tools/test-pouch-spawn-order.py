#!/usr/bin/env python3
"""Build/run actual Pouch spawn source with a simulated native handle boundary.
Pass a series-applied musl tree and an empty output directory. No sysroot edits.
"""
if not __debug__:raise SystemExit(__file__+': run without -O or PYTHONOPTIMIZE: its verdicts are asserts')
import argparse
import hashlib
import json
import os
import platform
import shutil
from pathlib import Path
import subprocess

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('musl', type=Path)
p.add_argument('output', type=Path)
p.add_argument('--cc', default=os.environ.get('CC') or shutil.which('/opt/homebrew/opt/llvm/bin/clang') or 'clang')
p.add_argument('--mutant', choices=['close', 'query', 'legacy', 'flags', 'self-flags', 'open-flags', 'status-word',
    'listener', 'cwd-tail', 'cwd-open', 'cwd-probe', 'cwd-join', 'search-cwd', 'search-probe',
    'group-tail', 'group-bit', 'group-place', 'group-flag', 'group-errno', 'group-ask', 'group-ask-where', 'group-new', 'group-late', 'group-unasked', 'session', 'close-cancellable', 'close-forgotten', 'probe-cancellable',
    'root-tail', 'root-bit', 'root-place', 'root-step', 'root-none', 'root-zero', 'root-unasked', 'root-chdir', 'root-late',
    'caps-unasked', 'caps-ignored', 'setroot-below', 'setroot-forgets', 'setroot-alone', 'setcaps-alone', 'setroot-cuts', 'setaccount-cuts', 'caps-or-account', 'confined-lost', 'confined-always', 'setroot-stays-confined', 'setconfinedroot-none', 'setconfinedroot-forgets', 'setconfinedroot-alone', 'setconfinedroot-cuts', 'root-narrow', 'root-group', 'search-slash',
    'account-tail', 'account-bit', 'account-place', 'account-gap', 'account-late', 'account-born', 'account-unasked', 'account-childs',
    'setaccount-below', 'setaccount-unborn', 'setaccount-forgets', 'setaccount-alone'])
a = p.parse_args()
r = Path(__file__).resolve().parent.parent
sdk_flags = []
if platform.system() == 'Darwin':
    sdk_flags = ['-isysroot', subprocess.check_output(['xcrun', '--show-sdk-path'], text=True).strip()]
a.output.mkdir(parents=True, exist_ok=False)
source = a.musl / 'src/process/posix_spawn.c'
text = source.read_text()
search = a.musl / 'src/process/posix_spawnp.c'
search_text = search.read_text()
setters = {n: a.musl / f'src/process/posix_spawnattr_{n}_np.c' for n in ('setroot', 'setconfinedroot', 'setcaps', 'setaccount')}
setter_text = {n: f.read_text() for n, f in setters.items()}
SETROOT = 'attr->__more = (attr->__more & ~POUCH_SPAWNATTR_CONFINED) | POUCH_SPAWNATTR_ROOT;'
if a.mutant:
    old, new = {
        'flags': ('if (child_cloexec[i])', 'if (0 && child_cloexec[i])'),
        'listener': ('if (__syscall1(SYS_thyla_fd_devclass, i) == -EBADF)', 'if (0)'),
        'status-word': ('child_cloexec[i] = (flags & 1) != 0;', 'child_cloexec[i] = flags == 1;'),
        'self-flags': ('child_cloexec[dst] = 0;', 'child_cloexec[dst] = child_cloexec[dst];'),
        'open-flags': ('if (op->cmd == FDOP_OPEN && (op->oflag & O_CLOEXEC))', 'if (0 && op->cmd == FDOP_OPEN && (op->oflag & O_CLOEXEC))'),
        'close': ('if (prior && prior->cmd == FDOP_CLOSE)', 'if (0 && prior && prior->cmd == FDOP_CLOSE)'),
        'query': ('if (!prior) {', 'if (0 && !prior) {'),
        'legacy': ('return flags == -1 ? -ENOSYS : flags;', 'return flags;'),
        'cwd-tail': ('memcpy(tail, &cwd, sizeof cwd);\n\t\ttail += sizeof cwd;', 'memcpy(tail, &cwd, sizeof cwd);'),
        'group-tail': ('memcpy(tail, &job, sizeof job);', '(void)job;'),
        'group-bit': ('sa->ext_flags |= POUCH_SPAWN_EXT_JOB;', ''),
        'group-place': ('memcpy(tail, &env, sizeof env);\n\ttail += sizeof env;', 'memcpy(tail, &env, sizeof env);'),
        'group-flag': ('int in_group = (attrs & POSIX_SPAWN_SETPGROUP) != 0;', 'int in_group = attr != 0;'),
        'group-errno': ('ec = EPERM;', 'ec = EACCES;'),
        'group-ask': ('pspawn_may_run(&dir, path))', '(pspawn_may_run(&dir, path) || 1))'),
        'group-ask-where': ('if (__pouch_spawn_at(dir, path, at)) return 0;', '(void)dir; strcpy(at, path);'),
        'group-new': ('in_group && attr->__pgrp && ', 'in_group && '),
        'group-late': ('if (in_group && attr->__pgrp < 0) return EINVAL;', ''),
        'group-unasked': ('if (in_group && attr->__pgrp < 0) return EINVAL;', 'if (attr && attr->__pgrp < 0) return EINVAL;'),
        'session': ('if (attrs & POSIX_SPAWN_SETSID) return ENOSYS;', ''),
        'close-cancellable': ('__syscall1(SYS_thyla_close, opened[i]);', 'close(opened[i]);'),
        'close-forgotten': ('i < nopened; i++) __syscall1', 'i < nopened - 1; i++) __syscall1'),
        'probe-cancellable': ('__syscall1(SYS_thyla_close, fd);', 'close((int)fd);'),
        'root-tail': ('memcpy(tail, &root, sizeof root);', '(void)root;'),
        'root-bit': ('sa->ext_flags |= POUCH_SPAWN_EXT_ROOT;', ''),
        'root-place': ('tail += sizeof root;', ''),
        'root-step': ('tail += sizeof root;', 'tail += 16;'),
        'root-none': ('if (attr->__root != -1)', ''),
        'root-zero': ('if (attr->__root != -1)', 'if (attr->__root > 0)'),
        'root-unasked': ('int root_ec = ', 'int root_ec = 0; if (0) root_ec = '),
        'root-chdir': ('if (op->cmd == FDOP_CHDIR) return EINVAL;', 'if (0 && op->cmd == FDOP_CHDIR) return EINVAL;'),
        'root-late': ('return flags < 0 ? (int)-flags : 0;', '(void)flags; return 0;'),
        'caps-unasked': ('more & POUCH_SPAWNATTR_CAPS ? attr->__caps : ~0ULL', 'attr ? attr->__caps : ~0ULL'),
        'caps-ignored': ('more & POUCH_SPAWNATTR_CAPS ? attr->__caps : ~0ULL', '~0ULL'),
        'setroot-below': ('if (fd < -1) return EBADF;', ''),
        'setroot-forgets': (SETROOT, ''),
        'setroot-alone': (SETROOT, 'attr->__flags |= 1 << 8; ' + SETROOT),
        'setroot-stays-confined': (SETROOT, 'attr->__more |= POUCH_SPAWNATTR_ROOT;'),
        'confined-lost': ('more & POUCH_SPAWNATTR_CONFINED ? POUCH_SPAWN_ROOT_CONFINED : 0', '0'),
        'confined-always': ('more & POUCH_SPAWNATTR_CONFINED ? POUCH_SPAWN_ROOT_CONFINED : 0', 'POUCH_SPAWN_ROOT_CONFINED'),
        'setconfinedroot-none': ('if (fd < 0) return EINVAL;', ''),
        'setconfinedroot-forgets': ('attr->__root = fd;', ''),
        'setconfinedroot-alone': ('POUCH_SPAWNATTR_ROOT | POUCH_SPAWNATTR_CONFINED;', 'POUCH_SPAWNATTR_CONFINED;'),
        'setconfinedroot-cuts': ('attr->__more |= POUCH_SPAWNATTR_ROOT |', 'attr->__more = POUCH_SPAWNATTR_ROOT |'),
        'setcaps-alone': ('attr->__more |= POUCH_SPAWNATTR_CAPS;', 'attr->__more = POUCH_SPAWNATTR_CAPS;'),
        'setroot-cuts': (SETROOT, 'attr->__more = (attr->__more & ~POUCH_SPAWNATTR_CAPS) | POUCH_SPAWNATTR_ROOT;'),
        'setaccount-cuts': ('attr->__more |= POUCH_SPAWNATTR_ACCOUNT;', 'attr->__more = (attr->__more & ~POUCH_SPAWNATTR_CAPS) | POUCH_SPAWNATTR_ACCOUNT;'),
        'caps-or-account': ('more & POUCH_SPAWNATTR_CAPS ? attr->__caps : ~0ULL', '(more & POUCH_SPAWNATTR_CAPS) && !(more & POUCH_SPAWNATTR_ACCOUNT) ? attr->__caps : ~0ULL'),
        'root-narrow': ('.root_fd = (unsigned int)attr->__root,', '.root_fd = (unsigned int)attr->__root & 63,'),
        'root-group': ('if (ec == EACCES && in_group && attr->__pgrp &&', 'if (ec == EACCES && in_group && attr->__pgrp && !(more & POUCH_SPAWNATTR_ROOT) &&'),
        'search-slash': ('return posix_spawn(res, file, fa, attr, argv, envp);', 'return posix_spawn(res, file, fa, 0, argv, envp);'),
        'account-tail': ('memcpy(tail, &account, sizeof account);', '(void)account;'),
        'account-bit': ('sa->ext_flags |= POUCH_SPAWN_EXT_ACCOUNT;', ''),
        'account-place': ('tail += sizeof account;', ''),
        'account-gap': ('tail += sizeof env;', 'tail += sizeof env + (more & POUCH_SPAWNATTR_ROOT ? 8 : 0);'),
        'account-late': ('if (account_flags < 0) return (int)-account_flags;', '(void)account_flags;'),
        'account-born': ('.incarnation = attr->__incarnation,', '.incarnation = (unsigned int)attr->__incarnation,'),
        'account-unasked': ('if (more & POUCH_SPAWNATTR_ACCOUNT) {\n\t\tstruct', 'if (attr && attr->__account) {\n\t\tstruct'),
        'account-childs': ('.account_h   = (unsigned int)attr->__account,',
            '.account_h   = (unsigned int)(attr->__account < PSPAWN_MAXSLOT && child_fd[attr->__account] >= 0 ? child_fd[attr->__account] : attr->__account),'),
        'setaccount-below': ('if (handle < 0) return EBADF;', ''),
        'setaccount-unborn': ('if (!incarnation) return EINVAL;', ''),
        'setaccount-forgets': ('attr->__more |= POUCH_SPAWNATTR_ACCOUNT;', ''),
        'setaccount-alone': ('attr->__more |= POUCH_SPAWNATTR_ACCOUNT;', 'attr->__more = POUCH_SPAWNATTR_ACCOUNT;'),
        'cwd-open': ('int pf = open(at, ', 'int pf = open(op->path, '),
        'cwd-probe': ('if (stat(to, &st)) return errno;', 'if (0 && stat(to, &st)) return errno;'),
        'cwd-join': ("size_t dl = path[0] == '/' ? 0 : strlen(dir->path)", 'size_t dl = 0 * strlen(dir->path)'),
        'search-cwd': ('access(at, X_OK)', 'access(buf, X_OK)'),
        'search-probe': ('if (ec) return ec;\n\t}\n', '(void)ec;\n\t}\n'),
    }[a.mutant]
    if a.mutant.startswith('search-'):
        assert search_text.count(old) == 1
        search_text = search_text.replace(old, new)
    elif a.mutant.startswith('set'):
        n = a.mutant.split('-')[0]
        assert setter_text[n].count(old) == 1
        setter_text[n] = setter_text[n].replace(old, new)
    else:
        assert text.count(old) >= 1
        text = text.replace(old, new)
# Use host standard C headers; replace only target ABI declarations and syscall
# shim. The function body is byte-for-byte the series-produced implementation.
for header in ['<spawn.h>', '"syscall.h"', '"fdop.h"', '"_pouch_process.h"', '"_pouch_fs.h"']:
    text = text.replace('#include ' + header, '/* supplied by host boundary harness */')
    search_text = search_text.replace('#include ' + header, '/* supplied by host boundary harness */')
    setter_text = {n: t.replace('#include ' + header, '/* supplied by host boundary harness */') for n, t in setter_text.items()}
# The host's ESTALE has another value.
assert text.count('_Static_assert(ESTALE == 116,') == 1
text = text.replace('_Static_assert(ESTALE == 116,', '_Static_assert(ESTALE > 0,')
# The harness has an attribute of its own, with none of the other fields.
assert text.count('_Static_assert(sizeof(posix_spawnattr_t) == 336') == 1
text = text.replace('_Static_assert(sizeof(posix_spawnattr_t) == 336', '_Static_assert(sizeof(posix_spawnattr_t) > 0')
(a.output / 'spawn-under-test.c').write_text(text)
(a.output / 'spawnp-under-test.c').write_text(search_text)
for n, t in setter_text.items():
    (a.output / f'{n}-under-test.c').write_text(t)
fdop = (a.musl / 'src/process/fdop.h').read_text().split('#define malloc')[0]
(a.output / 'fdop-test.h').write_text(fdop)
header = a.musl / 'src/internal/_pouch_process.h'
(a.output / '_pouch_process.h').write_bytes(header.read_bytes())
fs_header = a.musl / 'src/internal/_pouch_fs.h'
(a.output / '_pouch_fs.h').write_bytes(fs_header.read_bytes())
inputs = [source, search, *setters.values(), header, fs_header, a.musl / 'src/process/fdop.h', r / 'tools/host-tests/pouch-spawn-order.c', Path(__file__)]
(a.output / 'inputs.json').write_text(json.dumps({str(x): hashlib.sha256(x.read_bytes()).hexdigest() for x in inputs}, indent=2)+'\n')
for opt in ['0', '2']:
    exe = a.output.resolve() / ('test-O' + opt)
    cmd = [a.cc, *sdk_flags, '-std=c11', '-D_DARWIN_C_SOURCE', '-D_DEFAULT_SOURCE', '-g', '-O'+opt, '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-Wall', '-Wextra', '-Werror', '-I'+str(a.output.resolve()), str(r/'tools/host-tests/pouch-spawn-order.c'), '-o', str(exe)]
    (a.output / ('compile-O'+opt+'.json')).write_text(json.dumps(cmd)+'\n')
    build = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    (a.output / ('compile-O'+opt+'.log')).write_text(build.stdout)
    build.check_returncode()
    result = subprocess.run([str(exe)], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    (a.output / ('run-O'+opt+'.log')).write_text(result.stdout)
    print(result.stdout, end='')
    (a.output / ('result-O'+opt+'.json')).write_text(json.dumps({'exit': result.returncode, 'mutant': a.mutant})+'\n')
    if a.mutant:
        assert result.returncode == 1 and 'FAIL ' in result.stdout and 'failures=0' not in result.stdout, 'mutant did not fail the intended assertions'
    elif result.returncode:
        raise SystemExit(result.returncode)
