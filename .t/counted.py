#!/usr/bin/env python3
# counted.py NAME.steps NAME.out: what a run of windowtest.sh counted. Each step "count" is followed by lines "# holds EXPRESSION" about the numbers it printed:
# list.used, history.reserved, entries, and the same of an earlier one as at[1].history.used (the first is 1).
import re, sys
from types import SimpleNamespace as Numbers
wanted = []
for line in open(sys.argv[1], encoding='utf-8'):
    if line.strip() == 'count': wanted.append([])
    elif line.startswith('# holds '): wanted[-1].append(line[8:].strip())
lines = [line for line in open(sys.argv[2], encoding='utf-8', errors='replace') if line.startswith('paper: count')]
at = [None]; red = 0
def wrong(text):
    global red
    red += 1; print('COUNT wrong:', text)
if len(lines) != len(wanted) or not wanted: wrong(f'{len(lines)} counts, wanted {len(wanted)}')
for number, line in enumerate(lines, 1):
    values = {}
    for name, used, reserved in re.findall(r'(\w+)=(\d+)(?:/(\d+))?', line): values[name] = Numbers(used=int(used), reserved=int(reserved)) if reserved else int(used)
    if len(values) != 15: wrong(f'count {number}: {line.strip()}'); at.append(None); continue
    now = Numbers(**values); at.append(now); print(f'COUNT {number}:', line[13:].strip())
    pairs = [value for value in values.values() if isinstance(value, Numbers)]
    # What holds of every count: used lies within reserved, what is shared counts once, one entry is part of all of them.
    always = [(all(p.used <= p.reserved for p in pairs), 'used <= reserved'), (now.history.used <= now.separate.used, 'history <= separate'),
              (now.current.used <= now.largest.used <= now.separate.used, 'current <= largest <= separate'), (now.saved.used <= now.history.used, 'saved <= history'),
              (now.frames >= now.entries, 'a frame for each entry'), (now.mapped <= now.navigations, 'mapped <= navigations'), ((now.navigations > 0) <= (now.loads.used > 0), 'a load has a size')]
    for holds, words in always:
        if not holds: wrong(f'count {number}: not {words}')
    for text in wanted[number - 1] if number <= len(wanted) else []:
        try: holds = eval(text, {'__builtins__': {'abs': abs}}, {**values, 'at': at})
        except Exception as error: holds = False; text += f' ({error!r})'
        if not holds: wrong(f'count {number}: not {text}')
sys.exit(1 if red else 0)
