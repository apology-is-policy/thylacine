#!/usr/bin/env python3
"""plan-holds.py CARD PLAN.JSON: what the plan writes behind the first 513 MiB is on CARD, each run with the plan's digest. The front of a card for QEMU is another one."""
import hashlib, json, sys
FRONT = 513 << 20
runs = [r for r in json.load(open(sys.argv[2]))['runs'] if r[0] >= FRONT]
assert len(runs) > 100, f'{len(runs)} runs behind the front'
with open(sys.argv[1], 'rb') as f:
    for at, length, digest in runs:
        f.seek(at)
        if hashlib.sha256(f.read(length)).hexdigest() != digest:
            sys.exit(f'PLAN another content at {at}')
print(f'PLAN holds: {len(runs)} runs, {sum(r[1] for r in runs)} bytes, the last ends at {max(r[0] + r[1] for r in runs)}')
