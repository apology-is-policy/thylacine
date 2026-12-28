#!/usr/bin/env python3
"""Exercise Warden's CM4 grant, command, readiness and exit handling without a guest.

The CM4 fixture is the kernel board tests' tree. The broker and cardfs parsers,
grant resolution and descriptor codec are real. Stub out process and hardware
operations. Build into a temporary directory with the selected host rustc.
"""
from pathlib import Path
import os
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import fdt

TOOLS = Path(__file__).resolve().parent
USR = TOOLS.parent / 'usr'
WARDEN = USR / 'warden/src'


def tree(out):
    source = (TOOLS / 'host-tests/dtb/uconsole-cm4.dts').read_text()
    tokens, _ = fdt.decode(fdt.encode(*fdt.parse(source)))
    path = out
    for kind, *data in tokens:
        if kind == 'node':
            path = path / data[0]
            path.mkdir()
        elif kind == 'prop':
            (path / data[0]).write_bytes(data[1])
        elif kind == 'end':
            path = path.parent


def main(work):
    def compile_rust(*args):
        subprocess.run([os.environ.get('RUSTC', 'rustc'), '--edition=2021', '-Cdebug-assertions=on',
                        '-L', work, *args], check=True, cwd=work)

    for name in ('libdriver', 'sdhci', 'ninep', 'cardfs'):
        base = USR if name == 'cardfs' else USR / 'lib'
        deps = ['--extern', 'sdhci', '--extern', 'ninep'] if name == 'cardfs' else []
        compile_rust('--crate-type=rlib', '--crate-name', name, base / name / 'src/lib.rs', *deps)

    # Keep one copy of each decision. Extract at function boundaries, so
    # a rename makes the test fail to build instead of testing stale code.
    broker = (WARDEN / 'lib.rs').read_text()
    functions = []
    for name in ('finish_bind', 'start_card', 'stop_card', 'spawn_driver', 'keep', 'reap'):
        start = broker.index('\nfn ' + name + '(')
        functions.append(broker[start:broker.index('\n}', start) + 2])
    (work / 'broker.rs').write_text('\n'.join(functions))
    (work / 'card.rs').write_bytes((WARDEN / 'card.rs').read_bytes())
    (work / 'test.rs').write_bytes((TOOLS / 'host-tests/warden-card.rs').read_bytes())
    tree(work / 'hw')
    compile_rust('--test', 'test.rs', '--extern', 'libdriver', '--extern', 'cardfs', '-o', 'check')
    subprocess.run([work / 'check'], cwd=work, check=True, timeout=30)


if __name__ == '__main__':
    with tempfile.TemporaryDirectory(prefix='warden-card-') as tmp:
        main(Path(tmp))
