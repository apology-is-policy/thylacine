#!/usr/bin/env python3
"""Run Pouch's internet sockets over netd's own server on the development machine: the C files of the patched
musl tree, the server, and between them a small model of the kernel (tools/host-tests/netd, feature `pouch`)."""
if not __debug__:raise SystemExit(__file__+': run without -O or PYTHONOPTIMIZE: its verdicts are asserts')
import argparse
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

r = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(r/'tools/host-tests/netd'))
sys.dont_write_bytecode = True
import faults

# One of each kind; tools/test-netd-faults.py plants them all.
FEW = ('the other net is not looked at', 'a verb to a stranger', 'accept is no cancellation point', 'accept gives up',
       'the rest takes the error', 'no byte more', 'the end is one entry', 'numbers past 64')
MUTANTS = {f[1].replace(' ', '-'): f for f in faults.POUCH if f[1] in FEW}
assert len(MUTANTS) == len(FEW)
p = argparse.ArgumentParser(description=__doc__)
p.add_argument('musl', type=Path)
p.add_argument('output', type=Path)
p.add_argument('--cc', default='cc')
p.add_argument('--mutant', choices=sorted(MUTANTS))
a = p.parse_args()
musl = a.output.resolve()/'musl'
for d in ('src', 'include', 'arch', 'tools'):
    shutil.copytree(a.musl/d, musl/d, copy_function=shutil.copyfile)
if a.mutant:
    file, _, old, new = MUTANTS[a.mutant]
    s = (musl/'src'/file).read_text()
    assert s.count(old) == 1, (a.mutant, old)
    (musl/'src'/file).write_text(s.replace(old, new))
subprocess.run([sys.executable, r/'tools/patch-crates.py'], check=True)
t = subprocess.run(['cargo', 'test', '--offline', '--features', 'pouch', 'pouch::'], cwd=r/'tools/host-tests/netd',
                   env=dict(os.environ, POUCH_MUSL=str(musl), CC=a.cc), text=True, stdout=subprocess.PIPE,
                   stderr=subprocess.STDOUT, timeout=300)
(a.output/'run.log').write_text(t.stdout)
shutil.rmtree(musl)
assert 'could not compile' not in t.stdout and 'custom build command' not in t.stdout, 'it does not compile'
red = re.findall(r'(?m)^test .*::(\w+) \.\.\. FAILED$', t.stdout)
ran = re.search(r'(?m)^running (\d+) tests$', t.stdout)
assert ran and int(ran[1]) == (r/'tools/host-tests/netd/src/pouch.rs').read_text().count('#[test]'), ran
print(*(('FAIL '+x) for x in red), f'{ran[1]} tests', sep='\n')
if a.mutant:
    assert t.returncode, a.mutant
else:
    assert t.returncode == 0 and not red
