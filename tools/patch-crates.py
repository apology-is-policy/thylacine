#!/usr/bin/env python3
"""tools/patch-crates.py [CRATE...] -- the vendored crates Thylacine changes.

third_party/rust stays as published, so a change to a crate is a series of patches in
usr/ports/CRATE/patches. This writes build/crates/CRATE: the published files with that
series applied. [patch.crates-io] in usr/Cargo.toml and tools/host-tests/netd/Cargo.toml
names it, so it has to run before cargo does in either; tools/build.sh and the test runners
do that. It writes only what changed, and cargo then builds nothing again.

Cargo does not look at the vendored copy of a patched crate any more, nor does Cargo.lock
name its release, so both are checked here."""
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
OUT = ROOT/'build/crates'
# The registry's checksum of the release each series was written for.
CRATES = {
    'smoltcp': 'dad095989c1533c1c266d9b1e8d70a1329dd3723c3edac6d03bbd67e7bf6f4bb',   # 0.12.0
}


def fail(why):
    sys.exit(f'patch-crates: {why}')


def published(crate, tree):
    """The release's files into `tree`, each as its checksum says."""
    src = ROOT/'third_party/rust'/crate
    if not (src/'.cargo-checksum.json').is_file():
        fail(f'{crate}: third_party/rust/{crate} is not there: the published release is what the '
             'patches go on, and `cargo vendor` without --no-delete removes it (usr/.cargo/config.toml)')
    sums = json.loads((src/'.cargo-checksum.json').read_text())
    if sums['package'] != CRATES[crate]:
        fail(f'{crate}: another release is vendored ({sums["package"][:12]}): go through its '
             'patches, then change its checksum here')
    for name, want in sums['files'].items():
        data = (src/name).read_bytes()
        if hashlib.sha256(data).hexdigest() != want:
            fail(f'{crate}: third_party/rust/{crate}/{name} is not the published file')
        (tree/name).parent.mkdir(parents=True, exist_ok=True)
        (tree/name).write_bytes(data)


def apply(crate, tree):
    """As apply_patch_exact in tools/build.sh: nothing fuzzy, nothing away from its place."""
    series = sorted((ROOT/'usr/ports'/crate/'patches').glob('*.patch'))
    if not series:
        fail(f'{crate}: no patches in usr/ports/{crate}/patches')
    for p in series:
        if subprocess.run([sys.executable, ROOT/'tools/check-hunk-context.py', tree, p]).returncode:
            fail(f'{crate}: {p.name} has a hunk GNU patch cannot place')
        r = subprocess.run(['patch', '--verbose', '-p1', '-t', '-N', '-F', '0', '-d', tree, '-i', p],
                           text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        if r.returncode or re.search(r'^Hunk #.*(offset|fuzz)', r.stdout, re.M):
            fail(f'{r.stdout}{crate}: {p.name} does not apply where it says')
    return len(series)


def quiet(crate, tree):
    """What cargo does for a registry crate and not for one by path: no warnings."""
    toml = (tree/'Cargo.toml').read_text()
    if re.search(r'^\[lints(\.rust)?\]', toml, re.M):
        fail(f'{crate}: its Cargo.toml sets lints itself')
    (tree/'Cargo.toml').write_text(
        toml + '\n[lints.rust]\nwarnings = { level = "allow", priority = -1 }\n')


def files(tree):
    return {p.relative_to(tree) for p in tree.rglob('*') if p.is_file()}


def make(crate):
    OUT.mkdir(parents=True, exist_ok=True)
    tree = Path(tempfile.mkdtemp(prefix=f'.{crate}-', dir=OUT))
    try:
        published(crate, tree)
        n = apply(crate, tree)
        quiet(crate, tree)
        dst, want = OUT/crate, files(tree)
        changed = 0
        for f in sorted(want):
            if (dst/f).is_file() and (dst/f).read_bytes() == (tree/f).read_bytes():
                continue
            (dst/f).parent.mkdir(parents=True, exist_ok=True)
            os.replace(tree/f, dst/f)
            changed += 1
        for f in files(dst) - want:
            (dst/f).unlink(missing_ok=True)
            changed += 1
        if changed:
            print(f'patch-crates: build/crates/{crate}: {n} patch(es), {changed} file(s) written')
    finally:
        shutil.rmtree(tree)


for c in sys.argv[1:] or CRATES:
    if c not in CRATES:
        fail(f'{c}: not a patched crate')
    make(c)
