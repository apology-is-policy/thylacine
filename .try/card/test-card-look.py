#!/usr/bin/env python3
"""card-look.py against a Mac and a guard that are made up, over cards of 24 MiB: cards that are there too early, mounts, a guard that ends, another card. No byte of any card may change, and a picture may stay only where all was as it has to be.
--mutants takes each check out once. No disk is opened."""
import errno, importlib.util, multiprocessing, os, pathlib, re, signal, subprocess, sys, tempfile, time, types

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
    m.w.SIZE, m.w.FRONT, m.STEPS, m.text = tp.SIZE, FRONT, 8, text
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
    def in_it(self): return (self.out is None or self.t < self.out) and (self.o['first'] or self.comes is not None and self.t >= self.comes)
    def there(self):
        self._('there')
        return ['disk4'][:self.in_it()] + [f'disk{9 + i}' for i in range(self.o['others']) if self.in_it()]
    def media(self, d):
        self._('media')
        kinds = self.o['kinds'] if self.t >= (self.comes or 0) + 2.5 else []          # the Mac looks for them only once the card is in
        return ([{'name': d, 'id': self.id, 'major': 1, 'minor': 4, 'size': self.o['size'], 'whole': True, 'removable': True, 'content': 'FDisk'}] + [
            {'name': f'{d}s{i + 1}', 'id': self.id * 10 + i, 'major': 1, 'minor': 5 + i, 'size': 1, 'whole': False, 'removable': True, 'content': k} for i, k in enumerate(kinds)]) if self.in_it() else []
    def real(self, d): return self.o.get('real', True)
    def mounts(self, d):
        self._('mounts')
        return ['/V'] if self.mounted and self.in_it() else []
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
        self._('eject')
        assert self.fds[fd]
        if self.o['eject'] is not True:
            raise OSError(errno.EBUSY, 'busy')
        self.ejected, self.out = True, self.t + self.o.get('takes', 0)
    def eject_by_name(self, d):
        assert not self.fds[5] and d == 'disk4', 'ejected by its name, and that may be another one'
        if self.o['eject'] is False:
            raise OSError('diskutil eject disk4 ended with 1')
        self.ejected, self.out = True, self.t
    def close(self, fd):
        assert self.fds[fd], 'closed twice'
        self.fds[fd] = False
        self._('close')
    def now(self): return self.t
    def pause(self, s):
        self.t += s
        assert self.t < 9000, 'it waits for ever'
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
def fails(w): raise OSError(5, 'Input/output error')
def pressed(w): w.w.stopped.extend(['SIGINT', 'SIGINT'])          # twice, as people do
def rots(w): w.card = bytes(tp.SIZE)
def fails_then(what): return lambda w: w.o['at'].__setitem__((what, w.n.get(what, 0) + 1), fails)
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
    'two come': (dict(others=1), 'no', "there are ['disk4', 'disk9']"),
    'one with other partitions': (dict(kinds=KINDS[:1]), 'picture', "ITS PARTITIONS ARE ['Windows_FAT_32'], AND NOT THOSE OF OUR CARD"),
    'one without a table': (dict(kinds=[]), 'picture', 'ITS PARTITIONS ARE [], AND NOT THOSE OF OUR CARD'),
    'one of a file': (dict(real=False), 'no', 'not a card'),
    'it is mounted all the same': (dict(at={('there', 3): mount}), 'no', 'it is mounted', dict(open=0)),
    'it is mounted while the Mac asks': (dict(at={('open', 1): mount}), 'no', 'it is mounted', dict(read=0)),
    'it is mounted for a while': (dict(at={('read', 6): for_a_while(3)}), 'no', 'it is mounted'),
    'it is mounted at the last byte': (dict(at={('read', 24): mount}), 'no', 'it is mounted'),
    'it is another one while the Mac asks': (dict(at={('open', 1): other}), 'no', 'another card than before'),
    'it is another one for a while': (dict(at={('read', 7): other}), 'no', 'another card than before'),
    'another disk is opened': (dict(minor=9), 'no', 'another disk', dict(read=0)),
    'it is taken out': (dict(at={('read', 9): away}), 'no', 'gone'),
    'the Mac holds it, and ejects it by its name': (dict(eject='held'), 'picture', 'ejected'),
    'it cannot be ejected': (dict(eject=False), 'picture', 'TAKE THE CARD OUT'),
    'it takes a while until it is ejected': (dict(takes=6), 'picture', 'ejected'),
    'the Mac says that it is ejected, and has it still': (dict(takes=99), 'picture', 'TAKE THE CARD OUT'),
    'nobody can tell whether it is ejected': (dict(at={('eject', 1): fails_then('there')}), 'picture', 'TAKE THE CARD OUT, it is not ejected (OSError'),
    'the guard ends behind the picture': (dict(at={('eject', 1): gone}), 'picture', 'TAKE THE CARD OUT, it is not ejected (nothing keeps the Mac from mounting it any more). NOTHING KEEPS THE MAC FROM MOUNTING IT. The picture is right'),
    'the Mac has no answer while nobody has put it in': (dict(at={('there', 3): fails}), 'picture', 'ejected'),
    'the Mac has no answer once it is in': (dict(at={('there', 13): fails}), 'no', 'Input/output error', dict(open=0)),
    'a key is pressed while nobody has put it in': (dict(at={('there', 3): pressed}), 'no', 'SIGINT', dict(there=4, open=0)),
    'a key is pressed while the guard is waited for': (dict(ready=15, at={('stands', 3): pressed}), 'no', 'SIGINT', dict(there=0)),
    'a key is pressed before the Mac asks': (dict(at={('media', 2): pressed}), 'no', 'SIGINT', dict(open=0)),
    'a key is pressed while it is read': (dict(at={('read', 9): pressed}), 'no', 'SIGINT', dict(read=9)),
    'a key is pressed behind the picture': (dict(at={('eject', 1): pressed}), 'picture', 'ejected'),
    'the picture cannot be read once it has its name': (dict(blind=True), 'picture', 'its first partition is not kept beside the picture: OSError'),
    'it cannot be closed': (dict(at={('close', 1): fails}), 'picture', 'it could not be closed'),
}


def judge(m, d):
    red = []
    m.picture.take(lambda n, at: tp.fresh()[at:at + n], tp.SIZE, tp.LINE, tp.POOL, d / 'before', 'before')
    b0 = d / 'before'
    full = bytes(tp.ended(tp.fresh(), len(tp.LIST)))
    front = bytearray(full)
    front[MIB + 9] ^= 1

    def run(name, card, o, end, says, most={}):
        rec = d / f'r{len(list(d.iterdir()))}'
        rec.mkdir()
        (rec / 'before').symlink_to(b0)
        w = World(m, card, **{**o, 'at': dict(o.get('at', {}))})
        real, m.picture.take = m.picture.take, lambda *a: (real(*a), setattr(m.picture, 'Picture', blind) if o.get('blind') else None)[0]
        seen = m.picture.Picture

        def blind(at):
            m.picture.Picture = seen
            raise OSError(5, 'Input/output error')
        m.w.stopped.clear()
        try:
            changed = m.look(w, w, rec, w.say)
            have = 'picture'
        except (m.No, OSError, ValueError, m.w.Stopped) as e:
            have, changed = 'no', None
            w.said.append(str(e))
        m.picture.take, m.picture.Picture = real, seen
        if have != end:
            return f'{name}: {have}, {w.said[-2:]}'
        if any(w.n.get(what, 0) > n for what, n in most.items()):
            return f'{name}: {w.n}'
        if not any(s.startswith(says) if says == 'ejected' else says in s for s in w.said):          # and not where it says that it is not ejected
            return f'{name}: it says {w.said}'
        if w.o['at'] and end == 'picture' or any(k[0] != 'read' for k in w.o['at']):
            return f'{name}: what was to happen did not: {w.o["at"]}'
        if any(w.fds.values()):
            return f'{name}: it is not closed'
        left = sorted(p.name for p in rec.iterdir())
        if end == 'no':
            if left != ['before']:
                return f'{name}: {left} is left'
            told = [s for s in w.said if s.startswith('NO PICTURE. TAKE THE CARD OUT')]
            if len(told) != w.said[0].startswith('PUT'):
                return f'{name}: whether it has to come out: {w.said}'
            want = 'THE MAC HAS MOUNTED IT' if w.mounted and w.in_it() else 'Until then the Mac is kept from mounting it' if w.stood else 'NOTHING KEEPS THE MAC'
            return None if not told or want in told[0] else f'{name}: whether the Mac is kept from it: {told}'
        kept = changed and 'its first partition is not kept' not in says
        if left != ['after', 'before'] or changed != (None if o.get('blind') else card[:FRONT] != tp.fresh()[:FRONT]) or (rec / 'after/front.img').exists() != bool(kept) or kept and (rec / 'after/front.img').read_bytes() != card[:FRONT]:
            return f'{name}: {left}, and the front {changed}'
        if any('could not be closed' in s for s in w.said) != ('could not be closed' in says):
            return f'{name}: whether it was closed: {w.said}'
        if (m.w.EJECTED in w.said, any(s.startswith('TAKE THE CARD OUT') for s in w.said)) != ((True, False) if not w.in_it() and 'TAKE' not in says else (False, True)):
            return f'{name}: it is out: {w.out}, and it says {w.said[-2:]}'
        if any('NO PICTURE' in s for s in w.said):
            return f'{name}: it says {w.said}'
        good, said = m.picture.judge(m.picture.Picture(rec / 'before'), m.picture.Picture(rec / 'after'))
        return None if good == (card == full) else f'{name}: judged {good}, {said[:2]}'
    for name, (o, end, says, *most) in CASES.items():
        if why := run(name, full, o, end, says, *most):
            red.append(why)
    for name, o, end, says in (('the front has changed', {}, 'picture', 'ejected'), ('the front has changed, and it reads as something else by then', dict(at={('read', 30): rots}), 'picture', 'its first partition is not kept beside the picture: ValueError: at'),
                               ('the front has changed, and the guard ends as that is read', dict(at={('read', 30): gone}), 'picture', 'TAKE THE CARD OUT'),
                               ('the front has changed, and it cannot be read again', dict(at={('read', 25): fails}), 'picture', 'its first partition is not kept beside the picture: OSError'),
                               ('the front has changed, and a key is pressed as that is read', dict(at={('read', 30): pressed}), 'picture', 'ejected')):
        if why := run(name, bytes(front), o, end, says):
            red.append(why)
    # A picture from before that is none, or of a card of another size.
    n = tp.N - 2048
    m.picture.take(lambda n, at: tp.fresh()[at:at + n], tp.SIZE, tp.LINE, tp.POOL, d / 'behind', 'after')
    m.picture.take(lambda n, at: tp.fresh()[at:at + n], tp.SIZE - MIB, b'new=%016x salt=%016x 2=8200 3=%d\n' % (tp.NEW, tp.SALT, n), tp.POOL, d / 'small', 'before')
    for name in ('behind', 'small'):
        rec = d / f't{name}'
        rec.mkdir()
        (rec / 'before').symlink_to(d / name)
        w = World(m, full)
        try:
            m.look(w, w, rec, w.say)
            red.append(f'{name}: it is a picture from before')
        except m.No as e:
            if 'from before is none' not in str(e) or w.said:
                red.append(f'{name}: {e}, {w.said}')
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
    return red + ends(m, d) + whole(m, d, full) + unheard(m, d, full)


# What is there in the place of nomount.py, which has a test of its own, as the class that holds it has in test-card-write.py.
STAYS = """import os, sys, time
os.write(1, b"READY\\n"); sys.stdin.read(); time.sleep(60)
"""


FAULTS = {
    'one that was there before': ("    if mac.there():                      # looked", "    if False:                            # looked"),
    'an answer that does not come ends the waiting': ("    if not waits(comes, WAITS):\n", "    if not waits(mac.there, WAITS):\n"),
    'an answer that does not come is a card': ("        except OSError:                  # somebody is waited for, and one answer that does not come ends nothing\n            return []\n", "        except OSError:\n            return ['disk4']\n"),
    'nobody waits for the guard': ("            if until != guard.stands and not guard.stands():\n", "            if not guard.stands():\n"),
    'nobody asks for the guard': ("            if until != guard.stands and not guard.stands():\n", "            if False:\n"),
    'a guard that never stands is one': ("    if not waits(guard.stands, 20):\n", "    if waits(guard.stands, 20) == 1:\n"),
    'nobody asks for the guard while it is read': ("        same(mac, disk, first, held.fd)\n        if not guard.stands():\n", "        same(mac, disk, first, held.fd)\n        if False:\n"),
    'any number of cards': ("    if len(disks) != 1:\n", "    if not disks:\n"),
    'other partitions, and that is not said': ("    if (kinds := [p['content'] for p in first[1]]) != list(w.OURS[1][0]):", "    if False:"),
    'without our partitions there is no picture': ("        say(f'ITS PARTITIONS ARE", "        raise No(f'ITS PARTITIONS ARE"),
    'a key before the Mac asks does not count': ("    w.heeds()\n    held = ", "    held = "),
    'the wrong words are a bad card': ("        picture.say(__doc__, 2)\n        return 2\n", "        picture.say(__doc__, 2)\n        return 1\n"),
    'nobody hears that it has to come out of the reader': (" if why else w.EJECTED)", " if why else 'ejected')"),
    'no look before it is opened': ("    same(mac, disk, first)\n    say(f'it is", "    say(f'it is"),
    'no look behind the Mac\'s question': ("    try:\n        still()\n        step", "    try:\n        step"),
    'no look while it is read': ("            if at % step == 0 or at + len(b) == w.SIZE:", "            if at + len(b) == w.SIZE:"),
    'no look behind the last byte': ("            if at % step == 0 or at + len(b) == w.SIZE:", "            if at % step == 0:"),
    'a key behind its name is no picture': ("        changed = None\n        try:\n", "        changed = None\n        picture.Picture(to)\n        try:\n"),
    'the front may be another one than that of the picture': ("                if hashlib.sha256(b).digest() != after.digest(at // picture.PIECE):\n", "                if False:\n"),
    'a part of the front stays': ("        to.unlink(missing_ok=True)\n        raise\n", "        raise\n"),
    'a front that cannot be kept is no picture': ("            say(f'its first partition is not kept beside the picture: {type(e).__name__}: {e}')\n", "            raise\n"),
    'a front that has changed is not kept': ("            if changed:\n                keep_front", "            if False:\n                keep_front"),
    'only the table is the front': ("changed = after.digests[:front] != before.digests[:front]", "changed = after.digests[:32] != before.digests[:32]"),
    'it stays in the reader': ("        why = w.out(mac, guard, disk, first, held, say)\n", "        why = None\n"),
    'one that is still there is ejected': (" if why else w.EJECTED)", " if False else w.EJECTED)"),
    'nobody hears that it has to come out': ("        if asked:\n", "        if False:\n"),
    'it has to come out, says one that never asked for it': ("        if asked:\n", "        if True:\n"),
    'it is not closed': ("    finally:\n        held.shut()\n    return changed", "    finally:\n        pass\n    return changed"),
    'nobody hears that the guard stays': ("            guard.end(say)\n", "            guard.end(str)\n"),
    'a key is an exception': ("    w.listen()\n", ""),
    'a key while it is waited for does not count': ("            w.heeds()\n            if until", "            if until"),
    'a key while it is read does not count': ("            w.heeds()\n            if at % step", "            if at % step"),
    'no picture is a bad card': ("', 2)\n        return 2\n    finally:\n", "', 2)\n        return 1\n    finally:\n"),
    'nobody hears how to ask once more': ("    if status == 1:\n", "    if False:\n"),
    'a good card is asked for once more': ("    if status == 1:\n", "    if True:\n"),
    'over what is there': ("        if os.path.lexists(p):\n", "        if False:\n"),
    'any picture is from before': ("    if (before.role, before.size) != ('before', w.SIZE):\n", "    if before.size != w.SIZE:\n"),
    'one of any size is from before': ("    if (before.role, before.size) != ('before', w.SIZE):\n", "    if before.role != 'before':\n"),
    'nobody waits for the partitions': ("    waits(lambda: False, SETTLES)\n", ""),
}


def ends(m, d):
    """The whole program, ended from outside as it waits for a card: by a key, by a closed window, by a command. Each goes to all that belongs to the window."""
    red, work = [], d / 'ends'
    work.mkdir()
    (work / 'source').write_text(m.text)
    (work / 'before').symlink_to(d / 'before')
    (work / 'guard.py').write_text(STAYS)
    ran = []
    for s in (signal.SIGINT, signal.SIGHUP, signal.SIGTERM):
        with open(work / s.name, 'wb') as err:
            ran.append((s, subprocess.Popen([sys.executable, '-B', __file__, '--program', work], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=err, start_new_session=True)))
    for s, p in ran:
        first = p.stdout.readline()
        if first == b'PUT THE CARD IN NOW\n':
            os.killpg(p.pid, s)
        else:
            p.kill()
        out, err = p.communicate()[0].decode(), (work / s.name).read_text()
        stays = re.search(r'^process (\d+) keeps the Mac from mounting a card', out, re.M)
        try:
            os.kill(int(stays[1]), 0)
            os.kill(int(stays[1]), signal.SIGKILL)
        except (TypeError, ProcessLookupError):
            red.append(f'{s.name}: the guard is gone with it: {first} {out!r}')
        if (p.returncode, err) != (2, f'NO PICTURE: Stopped: {s.name}\n'):
            red.append(f'{s.name}: it ends with {p.returncode}: {err[-300:]!r}')
    return red


def whole(m, d, full):
    """The whole program over a card that comes: its status, and what it asks for where the whole list is not there."""
    red, ran = [], []
    for name, card, status, says in (('full', full, 0, 'THE CARD HAS THE FINAL BYTES OF THE WHOLE LIST'), ('early', bytes(tp.ended(tp.fresh(), 2)), 1, 'THE CARD HAS NOT WHAT THE WHOLE LIST LEAVES')):
        work = d / name
        work.mkdir()
        (work / 'source').write_text(m.text)
        (work / 'before').symlink_to(d / 'before')
        (work / 'guard.py').write_text(STAYS)
        (work / 'card').write_bytes(card)
        ran.append((name, status, says, work, subprocess.Popen([sys.executable, '-B', __file__, '--program', work], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)))
    for name, status, says, work, p in ran:
        try:
            out = p.communicate(timeout=40)[0]
        except subprocess.TimeoutExpired:
            p.kill()
            out = p.communicate()[0]
        for n in re.findall(r'^process (\d+) keeps', out, re.M):
            os.kill(int(n), signal.SIGKILL)
        want = f'picture.py {work / "before"} {work / "after"} K DONE OUT'
        if p.returncode != status or says not in out.splitlines() or '\nejected. TAKE THE CARD OUT OF THE READER NOW' not in out or [s in out for s in (want, 'NOTHING WAS WRITTEN: 0 0 0', '": K - 1, D and L', ': N 0 0', 'more ...": these three', 'none of them: 0 0 0', 'the call itself stays open', 'whether a write is missing among those that are there')] != [status == 1] * 8:
            red.append(f'the whole program, {name}: {p.returncode}, {out[-600:]!r}')
    return red


def unheard(m, d, full):
    """Nobody reads what it says, and the status is the judgement all the same. And it is asked with the wrong words."""
    red, ran = [], []
    gone, closed = os.pipe()
    os.close(gone)
    for name, card, status in (('full, and nobody reads', full, 0), ('early, and nobody reads', bytes(tp.ended(tp.fresh(), 2)), 1), ('none, and nobody reads', None, 2)):
        work = d / name
        work.mkdir()
        (work / 'source').write_text(m.text)
        (work / 'before').symlink_to(d / 'before')
        (work / 'guard.py').write_text(STAYS.replace('sys.stdin.read(); time.sleep(60)', 'sys.stdin.read()'))
        if card is None:
            (work / 'after').mkdir()
        (work / 'card').write_bytes(card or full)
        ran.append((name, status, subprocess.Popen([sys.executable, '-B', __file__, '--program', work], stdin=subprocess.DEVNULL, stdout=closed, stderr=closed)))
    os.close(closed)
    for name, status, p in ran:
        try:
            p.wait(40)
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait()
        if p.returncode != status:
            red.append(f'{name}: {p.returncode}, and not {status}')
    said, m.picture.say = [], (say := m.picture.say) and (lambda what, to=1: said.append((what, to)))
    try:
        for a in ([], ['a', 'b']):
            if (got := m.main(a)) != 2 or said.pop() != (m.__doc__, 2) or said:
                red.append(f'asked with {a}: {got}, {said}')
    finally:
        m.picture.say = say
    return red


def program(work):
    m = load((work / 'source').read_text())

    class Empty(m.Mac):
        def there(self): return []

    class Guard(m.w.Guard):
        def __init__(self):
            super().__init__(60, work / 'guard.py')
            while not self.stands():
                time.sleep(0.02)
    m.WAITS = 20                         # a key that does not count is seen soon
    m.Mac, m.w.Guard = (lambda: World(m, (work / 'card').read_bytes())) if (work / 'card').exists() else Empty, Guard
    sys.exit(m.main([str(work)]))


def looked(text):
    with tempfile.TemporaryDirectory() as d:
        try:
            return judge(load(text), pathlib.Path(d))
        except Exception as e:
            return [f'{type(e).__name__}: {e}']


def planted(name): return looked(SOURCE.replace(*FAULTS[name]) if name else SOURCE)


if sys.argv[1:2] == ['--program']:
    program(pathlib.Path(sys.argv[2]))
if __name__ == '__main__':
    red = looked(SOURCE) + [f'the fault "{k}" fits {SOURCE.count(a)} places' for k, (a, _) in FAULTS.items() if SOURCE.count(a) != 1]
    print('\n'.join(red) or f'PASS: {len(CASES) + 19} cases')
    if '--mutants' in sys.argv and not red:
        with multiprocessing.get_context('fork').Pool(n := int(os.environ.get('LANES', 2))) as lanes:
            # The first of them is none: what is red there is red with any fault. And so many more at the end, for what the faults themselves may have used up (round 73).
            names = ['', *FAULTS, *[''] * n]
            for name, r in zip(names, lanes.imap(planted, names)):
                if not name:
                    print(f'nothing planted: {len(r)} red', *r, sep='\n  ')
                    red += r
                    continue
                print(f'{"seen  " if r else "MISSED"} {name}: {len(r)} red' + (f', {r[0][:150]}' if r else ''))
                red += [] if r else [name]
        print(f'{len(FAULTS)} faults' if not red else 'NOT ALL SEEN')
    sys.exit(bool(red))
