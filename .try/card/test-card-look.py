#!/usr/bin/env python3
"""card-look.py against a Mac and a guard that are made up, over cards of 24 MiB: cards that are there too early, mounts, a guard that ends, another card. No byte of any card may change, and a picture may stay only where all was as it has to be.
--mutants takes each check out once. No disk is opened."""
import errno, importlib.util, multiprocessing, os, pathlib, subprocess, sys, tempfile, types

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.dont_write_bytecode = True
spec = importlib.util.spec_from_file_location('tp', HERE / 'test-picture.py')
tp = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tp)

SOURCE, MIB = (HERE / 'card-look.py').read_text(), 1 << 20
FRONT = 2 * MIB
KINDS = ['Windows_FAT_32', '0x39', '0x39']


def load(text):
    m = types.ModuleType('look')
    m.__file__ = str(HERE / 'card-look.py')
    exec(compile(text, 'card-look.py', 'exec'), m.__dict__)
    m.w.SIZE, m.w.FRONT, m.STEPS = tp.SIZE, FRONT, 8
    return m


class World:
    """The reader, the clock and the guard in one: `at` says what happens when the so-and-so-many-th thing of a kind is done."""
    def __init__(self, m, card, comes=5, **o):
        self.m, self.w, self.card, self.comes, self.o = m, m.w, card, comes, {'kinds': KINDS, 'at': {}, 'others': 0, 'first': False, 'size': tp.SIZE, 'eject': True, **o}
        self.t, self.n, self.mounted, self.stood, self.id, self.out, self.said, self.ejected, self.taken, self.fds = 0, {}, False, True, 7, None, [], False, None, {}

    def _(self, what):
        self.n[what] = self.n.get(what, 0) + 1
        if f := self.o['at'].pop((what, self.n[what]), None):
            f(self)

    # The Mac.
    def in_it(self): return self.out is None and (self.o['first'] or self.comes is not None and self.t >= self.comes)
    def there(self):
        self._('there')
        return ['disk4'][:self.in_it()] + [f'disk{9 + i}' for i in range(self.o['others']) if self.in_it()]
    def media(self, d):
        self._('media')
        return ([{'name': d, 'id': self.id, 'major': 1, 'minor': 4, 'size': self.o['size'], 'whole': True, 'removable': True, 'content': 'FDisk'}] + [
            {'name': f'{d}s{i + 1}', 'id': self.id * 10 + i, 'major': 1, 'minor': 5 + i, 'size': 1, 'whole': False, 'removable': True, 'content': k} for i, k in enumerate(self.o['kinds'])]) if self.in_it() else []
    def real(self, d): return self.o.get('real', True)
    def mounts(self, d):
        self._('mounts')
        return ['/V'] if self.mounted else []
    def open(self, d, write):
        assert not write, 'opened for writing'
        self._('open')
        self.fds[5] = True
        return 5
    def device(self, fd): return 1, self.o.get('minor', 4), 512, tp.SIZE // 512
    def read(self, fd, n, at):
        assert self.fds[fd]
        self._('read')
        if not self.in_it():
            raise OSError(errno.ENXIO, 'gone')
        return bytes(self.card[at:at + n])
    def eject(self, fd):
        assert self.stands(), 'ejected, and nothing keeps the Mac from it any more'
        if self.o['eject'] is not True:
            if self.o['eject'] == 'another':
                self.id = 8
            raise OSError(errno.EBUSY, 'busy')
        self.ejected, self.out = True, self.t
    def eject_by_name(self, d):
        assert self.stands() and not self.fds[5] and d == 'disk4', 'ejected by its name, and that may be another one'
        if self.o['eject'] is False:
            raise subprocess.CalledProcessError(1, 'diskutil')
        self.ejected, self.out = True, self.t
    def close(self, fd):
        assert self.fds[fd], 'closed twice'
        self.fds[fd] = False
    def now(self): return self.t
    def pause(self, s):
        self.t += s
        assert self.t < 9000, 'it waits for ever'
        if self.o.get('hand') and self.said and 'TAKE' in self.said[-1].upper() and self.out is None:
            self.out = self.t
    # The guard.
    def stands(self):
        self._('stands')
        return self.stood and self.t >= self.o.get('ready', 0)
    def hears(self, wait=0): return ['READY', 'REFUSED disk4s1 at 00:00:00Z']
    def say(self, s): self.said.append(s)


def gone(w): w.stood = False
def mount(w): w.mounted = True
def for_a_while(n):
    def f(w):
        w.mounted = True
        w.o['at'][('read', w.n.get('read', 0) + n)] = lambda w: setattr(w, 'mounted', False)
    return f
def other(w): w.id = 8
def away(w): w.out = w.t


# What is told of the World, the end, and what is said of it.
CASES = {
    'a card that comes': ({}, 'picture', 'ejected'),
    'one that was there before': (dict(first=True), 'no', 'there already'),
    'one that comes before the guard stands': (dict(comes=0), 'no', 'there already'),
    'a guard that takes a while': (dict(ready=3), 'picture', 'ejected'),
    'a guard that takes a while, and the card is there before it stands': (dict(ready=6), 'no', 'there already'),
    'no guard': (dict(at={('stands', 1): gone}), 'no', 'nothing keeps the Mac from mounting it'),
    'a guard that never stands': (dict(ready=40, comes=None), 'no', 'nothing keeps the Mac from mounting it'),
    'the guard ends before it comes': (dict(at={('stands', 4): gone}), 'no', 'keeps the Mac', dict(open=0)),
    'the guard ends while it is looked at': (dict(at={('read', 7): gone}), 'no', 'keeps the Mac'),
    'the guard ends at the last byte': (dict(at={('read', 24): gone}), 'no', 'keeps the Mac'),
    'nobody comes': (dict(comes=None), 'no', 'no card came'),
    'two come': (dict(others=1, hand=True), 'no', "there are ['disk4', 'disk9']"),
    'one with other partitions': (dict(kinds=KINDS[:1], hand=True), 'no', 'its partitions are'),
    'one of a file': (dict(real=False, hand=True), 'no', 'not a card'),
    'it is mounted all the same': (dict(at={('there', 3): mount}, hand=True), 'no', 'it is mounted', dict(open=0)),
    'it is mounted while the Mac asks': (dict(at={('open', 1): mount}, hand=True), 'no', 'it is mounted', dict(read=0)),
    'it is mounted for a while': (dict(at={('read', 6): for_a_while(3)}, hand=True), 'no', 'it is mounted'),
    'it is mounted at the last byte': (dict(at={('read', 24): mount}, hand=True), 'no', 'it is mounted'),
    'it is another one while the Mac asks': (dict(at={('open', 1): other}, hand=True), 'no', 'another card than before'),
    'it is another one for a while': (dict(at={('read', 7): other}, hand=True), 'no', 'another card than before'),
    'another disk is opened': (dict(minor=9, hand=True), 'no', 'another disk', dict(read=0)),
    'it is taken out': (dict(at={('read', 9): away}), 'no', 'gone'),
    'the Mac holds it, and ejects it by its name': (dict(eject='held'), 'picture', 'ejected'),
    'the Mac holds it, and it is another one by then': (dict(eject='another', hand=True), 'picture', 'take it out by hand NOW'),
    'it cannot be ejected': (dict(eject=False, hand=True), 'picture', 'take it out by hand NOW'),
}


def judge(m, d):
    red = []
    m.picture.take(lambda n, at: tp.fresh()[at:at + n], tp.SIZE, tp.LINE, tp.POOL, d / 'before')
    b0 = d / 'before'
    full = bytes(tp.ended(tp.fresh(), len(tp.LIST)))
    front = bytearray(full)
    front[MIB + 9] ^= 1

    def run(name, card, o, end, says, most={}):
        rec = d / f'r{len(list(d.iterdir()))}'
        rec.mkdir()
        (rec / 'before').symlink_to(b0)
        w = World(m, card, **{**o, 'at': dict(o.get('at', {}))})
        try:
            changed = m.look(w, w, rec, w.say)
            have = 'picture'
        except (m.No, OSError, ValueError) as e:
            have, changed = 'no', None
            w.said.append(str(e))
        if have != end:
            return f'{name}: {have}, {w.said[-2:]}'
        if any(w.n.get(what, 0) > n for what, n in most.items()):
            return f'{name}: {w.n}'
        if not any(says in s for s in w.said):
            return f'{name}: it says {w.said}'
        if w.o['at'] and end == 'picture' or any(k[0] != 'read' for k in w.o['at']):
            return f'{name}: what was to happen did not: {w.o["at"]}'
        if any(w.fds.values()):
            return f'{name}: it is not closed'
        left = sorted(p.name for p in rec.iterdir())
        if end == 'no':
            if left != ['before']:
                return f'{name}: {left} is left'
            if w.said[0].startswith('PUT') and w.comes is not None and w.stood and w.out is None:
                return f'{name}: it ends with the card in the reader, and the Mac may mount it'
            return None
        if left != ['after', 'before'] or changed != (card[:FRONT] != tp.fresh()[:FRONT]) or (rec / 'after/front.img').exists() != changed or changed and (rec / 'after/front.img').read_bytes() != card[:FRONT]:
            return f'{name}: {left}, and the front {changed}'
        if w.ejected != (w.o['eject'] in (True, 'held')) or w.out is None or not w.stood:
            return f'{name}: it is still in the reader'
        good, said = m.picture.judge(m.picture.Picture(rec / 'before'), m.picture.Picture(rec / 'after'))
        return None if good == (not changed) else f'{name}: judged {good}, {said[:2]}'
    for name, (o, end, says, *most) in CASES.items():
        if why := run(name, full, o, end, says, *most):
            red.append(why)
    for name, o, end, says in (('the front has changed', {}, 'picture', 'ejected'), ('the front has changed, and it is mounted as that is read', dict(at={('read', 26): mount}, hand=True), 'no', 'it is mounted'),
                               ('the front has changed, and it is taken out as that is read', dict(at={('read', 25): away}), 'no', 'gone')):
        if why := run(name, bytes(front), o, end, says):
            red.append(why)
    # Somebody's folder.
    for name in ('after', 'after.part'):
        rec = d / f's{name}'
        rec.mkdir()
        (rec / 'before').symlink_to(b0)
        (rec / name).mkdir()
        w = World(m, full)
        try:
            m.look(w, w, rec, w.say)
            red.append(f'over {name}')
        except m.No as e:
            if 'is there' not in str(e) or w.said:
                red.append(f'{name}: {e}, {w.said}')
    return red


FAULTS = {
    'one that was there before': ("    if mac.there():                      # looked", "    if False:                            # looked"),
    'nobody waits for the guard': ("            if until != guard.stands and not guard.stands():\n", "            if not guard.stands():\n"),
    'nobody asks for the guard': ("            if until != guard.stands and not guard.stands():\n", "            if False:\n"),
    'a guard that never stands is one': ("    if not waits(guard.stands, 20):\n", "    if waits(guard.stands, 20) == 1:\n"),
    'nobody asks for the guard while it is read': ("        same(mac, disk, first, fd)\n        if not guard.stands():\n", "        same(mac, disk, first, fd)\n        if False:\n"),
    'any number of cards': ("    if len(disks) != 1:\n", "    if not disks:\n"),
    'any partitions': ("    if (kinds := [p['content'] for p in first[1]]) != list(w.OURS[1][0]):\n", "    if False:\n"),
    'no look before it is opened': ("    same(mac, disk, first)\n    say(f'it is", "    say(f'it is"),
    'no look behind the Mac\'s question': ("    try:\n        still()\n        step", "    try:\n        step"),
    'no look while it is read': ("            if at % step == 0 or at + len(b) == w.SIZE:", "            if at + len(b) == w.SIZE:"),
    'no look behind the last byte': ("            if at % step == 0 or at + len(b) == w.SIZE:", "            if at % step == 0:"),
    'no look behind the front': ("                still()\n            except", "                pass\n            except"),
    'a picture stays whose front could not be kept': ("                shutil.rmtree(to)\n", "                pass\n"),
    'a front that has changed is not told': ("        if changed:\n            try", "        if False:\n            try"),
    'only the table is the front': ("changed = after.digests[:w.FRONT // picture.PIECE * picture.LONG] != before.digests[:w.FRONT // picture.PIECE * picture.LONG]", "changed = after.digests[:32] != before.digests[:32]"),
    'it stays in the reader': ("            mac.eject(fd)\n", "            pass\n"),
    'it is ejected by its name, whatever has it': ("                same(mac, disk, first)\n                mac.eject_by_name(disk)\n", "                mac.eject_by_name(disk)\n"),
    'it is ejected by its name while it is open': ("            mac.close(fd)\n            fd = None\n            try:\n                same", "            try:\n                same"),
    'it is closed twice': ("        if fd is not None:\n", "        if True:\n"),
    'one that is still there is ejected': ("        if not mac.there():\n            say('ejected')\n", "        say('ejected')\n"),
    'one that cannot be ejected stays': ("            waits(lambda: not mac.there(), 600)\n", "            pass\n"),
    'it ends with the card in the reader': ("        if came and guard.stands() and mac.there():\n", "        if False:\n"),
    'over what is there': ("        if os.path.lexists(p):\n", "        if False:\n"),
    'it is not closed': ("        if fd is not None:\n            mac.close(fd)\n    return changed", "        pass\n    return changed"),
}


def looked(text):
    with tempfile.TemporaryDirectory() as d:
        try:
            return judge(load(text), pathlib.Path(d))
        except Exception as e:
            return [f'{type(e).__name__}: {e}']


def planted(name): return looked(SOURCE.replace(*FAULTS[name]))


if __name__ == '__main__':
    red = looked(SOURCE) + [f'the fault "{k}" fits {SOURCE.count(a)} places' for k, (a, _) in FAULTS.items() if SOURCE.count(a) != 1]
    print('\n'.join(red) or f'PASS: {len(CASES) + 5} cases')
    if '--mutants' in sys.argv and not red:
        with multiprocessing.get_context('fork').Pool(int(os.environ.get('LANES', 2))) as lanes:
            for name, r in zip(FAULTS, lanes.imap(planted, FAULTS)):
                print(f'{"seen  " if r else "MISSED"} {name}: {len(r)} red' + (f', {r[0][:150]}' if r else ''))
                red += [] if r else [name]
        print(f'{len(FAULTS)} faults' if not red else 'NOT ALL SEEN')
    sys.exit(bool(red))
