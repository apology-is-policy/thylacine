#!/usr/bin/env python3
"""plan-card.py CARD ARCHIVE [last|high]: a card for QEMU, as plan.py has it for the real one: a FAT with ARCHIVE in it, and the runs that follow from that. CARD is new, a file of 64 GiB with holes, for QEMU
wants a power of two; the table ends where the real card ends. `last` and `high` put other bytes in one sector: the card's last, or one behind 32 GiB. The reader has to say so. The byte in partition 3 is printed."""
import importlib.util, pathlib, sys

HERE = pathlib.Path(__file__).resolve().parent
s = importlib.util.spec_from_file_location('tp', HERE / 'test-plan.py')
tp = importlib.util.module_from_spec(s)
s.loader.exec_module(tp)
layout = tp.layout
card, archive, wrong = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]).read_bytes(), sys.argv[3] if sys.argv[3:] else None
plan, runs = tp.load(tp.SOURCE).derive(tp.front(archive))
_, first, count = layout.THREE[2]
bad = {'last': count - 1, 'high': 1 << 26, None: None}[wrong]
with open(card, 'xb') as f:
    f.truncate(64 << 30)
    for at, b in runs:
        for i in range(0, len(b), 1 << 20):
            if any(piece := b[i:i + (1 << 20)]):
                f.seek(at + i)
                f.write(piece)
    if wrong:
        at = (first + bad) * 512
        assert any(a <= at < a + len(b) for a, b in runs[1:]), 'nobody asks for that sector'
        f.seek(at)
        f.write(b'\x5a' * 512)
print(f'{len(runs)} runs, {sum(len(b) for _, b in runs)} bytes, the reader is told {plan["reader"]!r}')
if wrong:
    print('wrong at', bad * 512)
