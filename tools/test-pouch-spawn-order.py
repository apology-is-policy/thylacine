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
    'group-tail', 'group-bit', 'group-place', 'group-flag', 'group-errno', 'group-ask', 'group-ask-where', 'group-new', 'group-late', 'group-unasked', 'session', 'close-cancellable', 'close-forgotten', 'probe-cancellable'])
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
        'cwd-tail': ('memcpy(tail, &cwd, sizeof cwd);\n\t\ttail += POUCH_SPAWN_TAIL;', 'memcpy(tail, &cwd, sizeof cwd);'),
        'group-tail': ('memcpy(tail, &job, sizeof job);', '(void)job;'),
        'group-bit': ('sa->ext_flags |= POUCH_SPAWN_EXT_JOB;', ''),
        'group-place': ('memcpy(tail, &env, sizeof env);\n\ttail += POUCH_SPAWN_TAIL;', 'memcpy(tail, &env, sizeof env);'),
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
        'cwd-open': ('int pf = open(at, ', 'int pf = open(op->path, '),
        'cwd-probe': ('if (stat(to, &st)) return errno;', 'if (0 && stat(to, &st)) return errno;'),
        'cwd-join': ("size_t dl = path[0] == '/' ? 0 : strlen(dir->path)", 'size_t dl = 0 * strlen(dir->path)'),
        'search-cwd': ('access(at, X_OK)', 'access(buf, X_OK)'),
        'search-probe': ('if (ec) return ec;\n\t}\n', '(void)ec;\n\t}\n'),
    }[a.mutant]
    if a.mutant.startswith('search-'):
        assert search_text.count(old) == 1
        search_text = search_text.replace(old, new)
    else:
        assert text.count(old) >= 1
        text = text.replace(old, new)
# Use host standard C headers; replace only target ABI declarations and syscall
# shim. The function body is byte-for-byte the series-produced implementation.
for header in ['<spawn.h>', '"syscall.h"', '"fdop.h"', '"_pouch_process.h"', '"_pouch_fs.h"']:
    text = text.replace('#include ' + header, '/* supplied by host boundary harness */')
    search_text = search_text.replace('#include ' + header, '/* supplied by host boundary harness */')
(a.output / 'spawn-under-test.c').write_text(text)
(a.output / 'spawnp-under-test.c').write_text(search_text)
fdop = (a.musl / 'src/process/fdop.h').read_text().split('#define malloc')[0]
(a.output / 'fdop-test.h').write_text(fdop)
header = a.musl / 'src/internal/_pouch_process.h'
(a.output / '_pouch_process.h').write_bytes(header.read_bytes())
fs_header = a.musl / 'src/internal/_pouch_fs.h'
(a.output / '_pouch_fs.h').write_bytes(fs_header.read_bytes())
inputs = [source, search, header, fs_header, a.musl / 'src/process/fdop.h', r / 'tools/host-tests/pouch-spawn-order.c', Path(__file__)]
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
