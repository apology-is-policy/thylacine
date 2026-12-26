#!/usr/bin/env python3
"""Plant one fault after another in a copy of netd, its crates or Pouch's socket calls, and
run their host tests over each: a fault that no test sees is a test that is missing.

  tools/test-netd-faults.py netd|pouch|dgram WORKDIR [--lane I/N] [--musl DIR] [NAME...]

WORKDIR keeps its build for the next run; lanes that run side by side need one each. The
faults are tools/host-tests/netd/faults.py. Two to twenty seconds a fault."""
import argparse
import os
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
HOST = Path('tools/host-tests/netd')
sys.path.insert(0, str(ROOT/HOST))
sys.dont_write_bytecode = True
import faults  # noqa: E402

p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
p.add_argument('set', choices=('netd', 'pouch', 'dgram'))
p.add_argument('workdir', type=Path)
p.add_argument('names', nargs='*')
p.add_argument('--lane', default='0/1')
p.add_argument('--musl', type=Path, default=ROOT/'build/pouch/musl-src')
a = p.parse_args()
W = a.workdir.resolve()
lane, lanes = map(int, a.lane.split('/'))
todo = getattr(faults, a.set.upper())
unknown = set(a.names) - {f[1] for f in todo}
assert not unknown, unknown
todo = [f for f in todo if not a.names or f[1] in a.names][lane::lanes]


def copy(src, dst):
    """With new times: cargo would keep what it built of the last fault."""
    if src.is_dir():
        shutil.copytree(src, dst, dirs_exist_ok=True, copy_function=shutil.copyfile,
                        ignore=shutil.ignore_patterns('target'))
    else:
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(src, dst)


subprocess.run([sys.executable, ROOT/'tools/patch-crates.py'], check=True)
for d in (HOST, 'tools/host-tests/pouch-net.c', 'tools/host-tests/pouch-vector.h', 'build/crates/smoltcp', 'usr/netd', 'usr/lib/dgram', 'usr/lib/ninep',
          'usr/lib/libthyla-rs/src', 'kernel/include/thylacine/9p_wire.h'):
    copy(ROOT/d, W/d)
(W/'usr/Cargo.toml').write_text('[workspace]\nresolver = "2"\nmembers = ["lib/ninep", "lib/dgram"]\n'
                                '[workspace.package]\nedition = "2021"\npublish = false\nlicense = "0BSD"\n')
if not (W/'third_party/rust').exists():
    (W/'third_party').mkdir()
    (W/'third_party/rust').symlink_to(ROOT/'third_party/rust')
env = dict(os.environ)
if a.set == 'pouch':
    for d in ('src', 'include', 'arch', 'tools'):
        copy(a.musl/d, W/'musl'/d)
    env['POUCH_MUSL'] = str(W/'musl')


def path(root, name):
    if a.set == 'pouch':
        return (a.musl if root == ROOT else W/'musl')/'src'/name
    return root/(f'usr/lib/{name}/src/lib.rs' if a.set == 'dgram' else f'usr/netd/src/{name}')


def run(name, limit):
    cmd = ['cargo', 'test', '--offline', '-q']
    if a.set == 'pouch':
        cmd += ['--features', 'pouch', 'pouch::']
    if a.set == 'dgram':
        cmd += ['--target-dir', str(W/'build/crates'), '-p', name, '--lib']
    t = subprocess.Popen(cmd, cwd=W/('usr' if a.set == 'dgram' else HOST), env=env, text=True,
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT, start_new_session=True)
    hang = False
    try:
        out, _ = t.communicate(timeout=limit)
    except subprocess.TimeoutExpired:
        os.killpg(t.pid, signal.SIGKILL)
        out, _ = t.communicate()
        hang = True
    if 'could not compile' in out or 'failed to run custom build' in out:
        return 'COMPILE', [x for x in out.splitlines() if 'error' in x][:2]
    red = [x.split()[1].split('::')[-1] for x in out.splitlines() if x.startswith('---- ')]
    if hang:
        red.append('(never ended)')
    if t.returncode and not red:
        red = [x for x in out.splitlines() if 'signal' in x][:1] or ['?']
    return ('red' if t.returncode else 'GREEN'), red


bad = 0
limits = {}
for name in ('dgram', 'ninep') if a.set == 'dgram' else ('',):
    t0 = time.time()
    verdict, red = run(name, 600)
    took = time.time()-t0
    print(f'unchanged {name}: {verdict} {red} {took:.1f} s', flush=True)
    # Three times that is no slow run of this lane any more: it never ends.
    limits[name] = max(60, 3*took)
    if verdict != 'GREEN':
        sys.exit('the tests fail with no fault planted')
for name, what, old, new in todo:
    good = path(ROOT, name).read_text()
    if good.count(old) != 1:
        verdict, red = '??', [f'its text is there {good.count(old)} times']
    else:
        path(W, name).write_text(good.replace(old, new))
        verdict, red = run(name, limits.get(name, limits.get('')))
        path(W, name).write_text(good)
    bad += verdict != 'red'
    print(f'{verdict:7} {what}: {" ".join(red)[:170]}', flush=True)
print(f'{len(todo)} faults, {bad} not seen')
sys.exit(bad != 0)
