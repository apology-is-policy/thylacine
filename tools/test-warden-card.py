#!/usr/bin/env python3
"""Exercise Warden's CM4 grant, command, readiness and exit handling without a guest.

The CM4 fixture is the kernel board tests' tree. The broker and cardfs parsers,
grant resolution and descriptor codec are real. Stub out process and hardware
operations. Pass --mutants to plant faults one by one. Build into a temporary
directory with the selected host rustc.
"""
from pathlib import Path
import argparse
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


# Each mutant must build and fail the named test. A syntax error, timeout
# or unrelated test failure is not evidence that the regression was caught.
MUTANTS = [
    ('last-host-wins', 'if host.is_some() {', 'if false {', 'reject_duplicate_hosts_before_alias_check'),
    ('address-cells', '!= 2u32.to_be_bytes()', '== [0xff; 4]', 'reject_wrong_cell_counts'),
    ('size-cells', '!= 1u32.to_be_bytes()', '== [0xff; 4]', 'reject_wrong_cell_counts'),
    ('wrong-board', 's == b"raspberrypi,4-compute-module"', '!s.is_empty()', 'require_both_board_and_chip'),
    ('wrong-chip', 's == b"brcm,bcm2711"', '!s.is_empty()', 'require_both_board_and_chip'),
    ('short-line-cap', '64 * 1024', '4096', 'command_line_bounds_and_whole_words'),
    ('stale-pid', '*card_pid = None;', '/* still watching the retired process */',
     'card_exit_preserves_compositor_supervision'),
    ('abandon-keepers', '*card_pid = None;', '*card_pid = None; return false;',
     'card_exit_preserves_compositor_supervision'),
    ('stop-draining', '*card_pid = None;', '*card_pid = None; return true;',
     'card_exit_preserves_compositor_supervision'),
    ('forget-failure', 'i64::from(card_required)', '0', 'card_exit_preserves_compositor_supervision'),
    ('false-alarm', 'if code == Some(0) {', 'if false {', 'card_alone_stays_and_never_restarts'),
]


def main(work, mutants):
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
    def extract(name, indent=''):
        start = broker.index('\n' + indent + 'fn ' + name + '(')
        closing = '\n' + indent + '}'
        return broker[start:broker.index(closing, start) + len(closing)]

    functions = [extract(name) for name in ('finish_bind', 'start_card', 'stop_card', 'spawn_driver', 'keep', 'reap')]
    # Use Warden's own classification of a compositor exit and its real
    # restart budget. Only the new process and passage of time are simulated.
    driver = (USR / 'lib/libdriver/src/driver.rs').read_text()
    functions.append(next(line for line in driver.splitlines() if line.startswith('pub const EXIT_REFUSED:')))
    functions += ['impl Kept {', *(extract(name, '    ') for name in ('name', 'exit', 'ended')), '}']
    sources = {'broker.rs': '\n'.join(functions), 'card.rs': (WARDEN / 'card.rs').read_text()}
    (work / 'test.rs').write_bytes((TOOLS / 'host-tests/warden-card.rs').read_bytes())
    tree(work / 'hw')

    def build(files):
        for path, code in files.items():
            (work / path).write_text(code)
        compile_rust('--test', 'test.rs', '--extern', 'libdriver', '--extern', 'cardfs', '-o', 'check')

    build(sources)
    subprocess.run([work / 'check'], cwd=work, check=True, timeout=30)
    if mutants:
        for name, old, new, test in MUTANTS:
            if sum(code.count(old) for code in sources.values()) != 1:
                raise RuntimeError(f'{name}: expected exactly one injection point')
            build({path: code.replace(old, new) for path, code in sources.items()})
            run = subprocess.run([work / 'check', '--exact', test], cwd=work, timeout=30,
                                 capture_output=True, text=True)
            if run.returncode != 101 or f'test {test} ... FAILED' not in run.stdout:
                raise RuntimeError(f'{name}: expected {test} to fail\n{run.stdout}{run.stderr}')
            print(f'caught {name} in {test}', flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutants', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='warden-card-') as tmp:
        main(Path(tmp), args.mutants)
