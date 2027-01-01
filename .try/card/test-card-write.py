#!/usr/bin/env python3
"""card-write.py against a Mac that is made up: cards that are changed for others at every step, mounts that come back, bytes that are not the
recorded ones. A refusal is right only if no byte of any medium changed. --mutants takes each check out once; a case has to be red then."""
import errno, hashlib, importlib.util, itertools, json, multiprocessing, os, pathlib, plistlib, re, signal, subprocess, sys, tempfile, threading, time, types

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import fatread, layout  # noqa: E402

SOURCE = (HERE / 'card-write.py').read_text()
UNIT, LIST = 4096, 5                      # one of the image's units says what files it has
THREE = {'a': '1', 'c': fatread.FOLDER, 'c/d': '3'}
MACS = {'.fseventsd': fatread.FOLDER, '.fseventsd/x': '7', '.Spotlight-V100': fatread.FOLDER, '.Spotlight-V100/y': fatread.FOLDER, '.Spotlight-V100/y/z': '8'}
ids = itertools.count(1000)


def load(text, at=HERE):
    m = importlib.util.module_from_spec(importlib.util.spec_from_loader('w', loader=None))
    m.__file__ = str(at / 'card-write.py')      # the list of what was written lies beside it
    exec(compile(text, 'card-write.py', 'exec'), m.__dict__)
    m.text = text
    m.MIB, m.SIZE, m.FRONT, m.AROUND = UNIT, 40 * UNIT, 8 * UNIT, 512
    # The image's own bytes are layout.py's, which test-card-image.py changes one by one.
    m.layout = types.SimpleNamespace(rows=lambda b: b[:512], why_not=lambda b, rows: None if b[:512] == rows else 'another', other_scheme=layout.other_scheme)
    # What is written behind the front is plan.py's, with a test of its own. A plan is the image here, and the name of what comes behind.
    def planned(at, want=None):
        b = at.read_bytes()
        if want is not None and hashlib.sha256(b).hexdigest() != want:
            raise ValueError('the plan is not the one that was agreed on')
        name = at.with_suffix('.behind')
        return hashlib.sha256(b).hexdigest(), [(0, b), *behind(name.read_text() if name.exists() else 'four')], (b'the line', 8 * UNIT) if at.with_suffix('.writes').exists() else None
    m.plan = types.SimpleNamespace(load=planned)
    m.picture = types.SimpleNamespace(take=take)
    # And what is on it is fatread.py's, which test-fatread.py looks at.
    m.fatread = types.SimpleNamespace(FOLDER=fatread.FOLDER, tree=lambda b: json.loads(b[LIST * UNIT:(LIST + 1) * UNIT].rstrip(b'\0')))
    return m


def take(read, size, line, pool_at, to, role, look):
    """What picture.py does, for a card of this size: each byte once, and nothing where something is wrong."""
    assert (line, pool_at, role) == (b'the line', 8 * UNIT, 'before') and to.parent.name == 'r', 'of another card'
    seen = b''
    for at in range(0, size, UNIT):
        b = read(UNIT, at)
        look(at, b)
        seen += b
    to.mkdir()
    (to / 'seen').write_bytes(seen)
    return 'its folder is not kept' if (to.parent.parent / 'i.loose').exists() else None


def behind(which):
    """The runs behind the front. No sector is like another one, and none like a card's."""
    at = {'four': [(8 * UNIT, 3), (20 * UNIT + 512, 2), (39 * UNIT - 512, 2), (40 * UNIT - 512, 1)], 'the last sector': [(40 * UNIT - 512, 1)], 'in the last MiB': [(39 * UNIT + 1024, 1)], 'none': []}[which]
    return [(a, b''.join(bytes([0x80 + (a // 512 + i) % 101]) * 512 for i in range(n))) for a, n in at]


PLACES = {'four': [[0, 8 * UNIT], [8 * UNIT, 8 * UNIT + 2048], [20 * UNIT, 20 * UNIT + 2048], [39 * UNIT - 1024, 40 * UNIT]], 'the last sector': [[0, 8 * UNIT], [39 * UNIT, 40 * UNIT]], 'in the last MiB': [[0, 8 * UNIT], [39 * UNIT, 40 * UNIT]], 'none': [[0, 8 * UNIT], [39 * UNIT, 40 * UNIT]]}
WRITES = 15                               # of 'four': the empty table, 8 for the front, 5 behind it, the table


class Medium:
    def __init__(self, w, fill=0x11, size=None, parts=(('Windows_NTFS', 'Untitled'),), files=(), minor=20, removable=True, real=True, mounted=True, efi=None, block=512):
        self.hidden = False
        self.id, self.size, self.parts, self.files_, self.minor, self.removable, self.real = next(ids), size or w.SIZE, parts, set(files), minor, removable, real
        self.part_ids = [next(ids) for _ in parts]
        self.bytes, self.mounted, self.block = bytearray([fill]) * self.size, mounted, block
        if efi is not None:
            self.bytes[efi:efi + 8 or None] = b'EFI PART'

    def again(self):
        """Taken out and put in."""
        self.id, self.part_ids, self.mounted = next(ids), [next(ids) for _ in self.parts], True


class Mac:
    def __init__(self, w, card):
        self.w, self.slot, self.all, self.fds, self.when, self.n, self.sum = w, {'disk4': card}, [card], {}, {}, {}, {}
        self.once = self.wrong_fd = self.short = self.lie = self.less = None
        self.kept = []
        self.ejected, self.busy, self.said, self.dirty, self.early, self.drops = [], False, [], set(), None, None
        self.t, self.takes, self.gone = 0, 0, None
        self.stood, self.ready, self.stuck, self.person, self.returns, self.untold = True, 0, False, None, [], False
        self.late = None
        self.over = 4000                  # so long the guard goes on, which is less than somebody is waited for

    def _(self, what):
        for it in (what, 'any'):
            self.n[it] = self.n.get(it, 0) + 1
            self.sum[it] = self.sum.get(it, 0) + 1
            if (it, self.n[it]) in self.when:
                self.when.pop((it, self.n[it]))()

    def change(self, other):
        self.all.append(other)
        self.slot['disk4'] = other

    def in_it(self, d='disk4'):
        """What has this name now."""
        m = self.slot.get(d)
        if self.gone is not None and self.t >= self.gone and m is self.all[0] and not any(f is m and i is not None for f, _, i in self.fds.values()):          # it goes when nobody has it open
            entry = self.returns[0] if self.returns else None
            after, stays = entry if type(entry) is tuple else (entry, None)
            if after is not None and self.t >= self.gone + after:          # and the reader gives it back, as another one, for good or for a moment
                m.again()
                m.mounted, self.gone, _ = False, None if stays is None else self.t + stays, self.returns.pop(0)
                return m
            m = self.behind if hasattr(self, 'behind') else None
        return m

    def there(self):
        self._('there')
        if self.untold:
            raise OSError('ioreg ended with 1')
        return [d for d in self.slot if (m := self.in_it(d)) and m.size == self.w.SIZE]

    # The guard.
    def stands(self):
        self._('stands')
        if self.t > self.over:
            self.stood = False
        return self.stood and self.t >= self.ready

    def hears(self): return ['what it said']

    def media(self, d):
        self._('media')
        m = self.in_it(d)
        if not m:
            return []
        parts = [] if m.hidden or any(o and f is m for f, o, _ in self.fds.values()) else m.parts
        return [{'name': d, 'id': m.id, 'major': 1, 'minor': m.minor, 'size': m.size, 'whole': True, 'removable': m.removable, 'content': 'FDisk_partition_scheme'}] + [
            {'name': f'{d}s{i + 1}', 'id': m.part_ids[i], 'major': 1, 'minor': m.minor + 1 + i, 'size': 1, 'whole': False, 'removable': True, 'content': p[0]} for i, p in enumerate(parts)]

    def real(self, d): return self.slot[d].real
    def volume(self, part): return self.slot[part[:5]].parts[int(part[6:]) - 1][1]
    def mounts(self, d):
        self._('mounts')
        m = self.in_it(d)
        return ['/V'] if m and m.mounted else []
    def files(self, at): return self.slot['disk4'].files_
    def unmount(self, d): self.slot[d].mounted = False

    def open(self, d, write):
        self._('open')
        if write:
            self.kept.append('the dialog')
        m = self.wrong_fd or self.slot[d]
        fd = len(self.fds) + 3
        self.fds[fd] = (m, write, m.id)
        self._('opened')
        return fd

    def device(self, fd): return 1, self.fds[fd][0].minor, self.fds[fd][0].block, self.fds[fd][0].size // self.fds[fd][0].block

    def eject(self, fd):
        if self.dirty:
            self.early = 'ejected, and not flushed'
        self._('eject')
        if self.fds[fd][2] != self.fds[fd][0].id:
            raise OSError(errno.ENXIO, 'gone')
        if self.busy:
            raise OSError(errno.EBUSY, 'busy')
        self.ejected.append(self.fds[fd][0])
        self.gone = self.t + self.takes
    def eject_by_name(self, d):
        self._('by name')
        assert not any(i is not None for _, _, i in self.fds.values()), 'ejected by its name while it is open'
        if self.stuck:
            raise OSError(f'diskutil eject {d} ended with 1: dissented')
        self.ejected.append(self.slot[d])
        self.gone = self.t + self.takes
    def now(self): return self.t
    def pause(self, s):
        self.t += s
        assert self.t < 9000, 'it waits for ever'
    def read(self, fd, n, at):
        self._('read')
        if self.once == self.n['read']:
            self.slot['disk4'].mounted = False
        m = self.fds[fd][0]
        b = bytes(m.bytes[at:at + n])
        return bytes(n) if self.lie and self.n.get('write') else b[:-512] if self.less else b
    def write(self, fd, b, at):
        if self.w.stopped or not self.stood:          # a key during this very write is not behind it
            self.late = f'bytes go out at {at}, and {"somebody has pressed a key" if self.w.stopped else "nothing keeps the Mac from it"}'
        self._('write')
        m, w, i = self.fds[fd]
        assert w, 'a write through a descriptor for reading'
        if i != m.id:
            raise OSError('the medium is gone')
        if 0 in self.dirty or at == 0 and self.dirty:
            self.early = f'written at {at}, and {sorted(self.dirty)[:3]} was not flushed'
        self.dirty.add(at)
        if self.short:
            b = b[:512]
        if self.n['write'] != self.drops:             # it says that it wrote, and did not
            m.bytes[at:at + len(b)] = b
        return len(b)
    def sync(self, fd):
        self._('sync')
        self.dirty.clear()
    def close(self, fd):
        m, write, i = self.fds[fd]
        assert i is not None, 'closed twice'
        self.fds[fd] = (m, False, None)
        if write:                       # as macOS does it: other partitions, with new numbers
            m.part_ids = [next(ids) for _ in m.parts]
        self._('close')


def image(w, files=THREE, fill=0x77):
    b = bytearray([fill] * w.FRONT)
    b[LIST * UNIT:(LIST + 1) * UNIT] = (files if type(files) is bytes else json.dumps(files).encode()).ljust(UNIT, b'\0')
    b[450], b[466], b[510], b[511] = 0x0c, 0x39, 0x55, 0xaa
    return bytes(b)


def run(w, work, case):
    """One case from the record to the end. True if all is as it has to be."""
    img, card = image(w), Medium(w, **case.get('card', {}))
    if case.get('ours_before'):
        card.bytes[:UNIT] = img[:UNIT]
    if 'used' in case:                      # by a computer that wrote on it
        card.bytes[:w.FRONT] = image(w, case['used'], 0x66)
        card.bytes[:512] = case.get('table', img[:512])
    mac, want, ledger = Mac(w, card), hashlib.sha256(img).hexdigest(), work / 'ledger'
    (work / 'i').write_bytes(img)
    which = case.get('behind', 'four')
    (work / 'i.behind').write_text(which)
    if case.get('writes'):
        (work / 'i.writes').touch()
    if case.get('loose'):
        (work / 'i.loose').touch()
    for at, b in case.get('has', []):
        card.bytes[at:at + len(b)] = b
    kept = []

    def keep(p):
        kept.append((p.relative_to(work.parent).as_posix().partition('/')[2], p.is_dir() and sorted(x.name for x in p.iterdir() if x.name[0] in 'rb')))
        case.get('keeps', {}).get(len(kept), lambda work: None)(work)
    w.keep, mac.kept = keep, kept
    mac.ledger = ledger
    if case.get('no_plan'):
        (work / 'i').unlink()
    if case.get('ledger') == 'text':
        case = {**case, 'ledger': json.dumps(' '.join([hashlib.sha256(bytes(card.bytes[:w.FRONT])).hexdigest()] * 2))}
    if 'ledger' in case:
        ledger.write_text(case['ledger'] if type(case['ledger']) is str else json.dumps([hashlib.sha256(bytes(card.bytes[:w.FRONT])).hexdigest()] if case['ledger'] else ['0' * 64]))
    if case.get('told') == 'one of ours':
        ledger.write_text(json.dumps(['0' * 64, want] + [hashlib.sha256(bytes(card.bytes[:w.FRONT])).hexdigest()] * case.get('listed', False)))
    def arm(fn):
        mac.n, mac.when = {}, {}
        if fn:
            fn(mac, w)
    old = {id(card): bytes(card.bytes)}
    end = 'written'
    told = []

    def sink(what):
        told.append(what)
        if case.get('deaf') and len(told) in case['deaf']:
            raise BrokenPipeError(32, 'gone')
        mac.said.append(what)
        if what.startswith('TAKE THE CARD OUT NOW') and mac.person is not None:          # so long somebody takes for it
            mac.gone = mac.t + mac.person
    w.stopped.clear()
    try:
        arm(case.get('during_record'))
        try:
            w.record(mac, 'disk4', work / 'r', work / 'i', ledger, work / 'i' if case.get('told') else None)
        except w.No as e:
            if not case.get('anyhow'):
                raise
            mac.said.append(str(e))
        arm(None)
        old = {id(m): bytes(m.bytes) for m in mac.all}
        if case.get('between'):
            case['between'](mac, w, work)
            old = {id(m): bytes(m.bytes) for m in mac.all}
        arm(case.get('during_write'))
        w.put(mac, mac, 'disk4', work / 'r', work / 'i', case.get('want', want), ledger, sink)
    except w.No as e:
        end = 'no'
        mac.said.append(str(e))
    except (ValueError, OSError, w.Stopped) as e:
        end = 'no' if not mac.sum.get('write') else 'a write that ends without a word'
        mac.said.append(str(e))
    except w.Unsaid as e:
        end = 'unsaid'
        mac.said.append(str(e))
    except w.Half as e:
        end = 'half'
        mac.said.append(str(e))
    except w.Unseen as e:
        end = 'unseen'
        mac.said.append(str(e))
    case['ended'], case['did'] = end, mac.sum.get('write', 0)
    if mac.late:
        return mac.late
    if any(i is not None for _, _, i in mac.fds.values()):
        return 'it is not closed'
    if any('could not be closed' in s for s in told) != (case.get('says') == 'could not be closed' or case.get('unclosed', False)):
        return f'whether it was closed: {told}'
    if not case.get('writes') and any('OUT NOW' in s for s in told):
        return 'somebody is waited for, and for nothing'
    told_out = [s for s in mac.said if 'TAKE THE CARD OUT' in s and w.EJECTED not in s]
    its = any((m := mac.in_it(d)) and m.size == w.SIZE and m.mounted for d in mac.slot)
    if told_out and [s in told_out[-1] for s in ('Nobody can tell whether the Mac has', 'THE MAC HAS MOUNTED IT', 'NOTHING KEEPS THE MAC', 'Until then the Mac is kept')] != [mac.untold, not mac.untold and its, not mac.untold and not its and not mac.stood, not mac.untold and not its and mac.stood]:
        return f'whether the Mac is kept from it: {told_out}'
    shot = work / 'r/before/seen'
    if shot.exists() != (bool(case.get('writes')) and end in ('written', 'unsaid')) or shot.exists() and shot.read_bytes() != bytes(card.bytes):
        return 'a picture where none is wanted, none where one is, or one of something else'
    if end == 'unseen' and (w.EJECTED in told or not mac.sum.get('close') or case.get('lists', True) != (ledger.is_file() and want in json.loads(ledger.read_text()))):
        return 'a card without a picture is ejected, or not closed, or not on the list'
    if mac.t > mac.over + 60:
        return 'somebody is waited for, and the guard has ended long ago'
    if mac.early and not case.get('no_flush') and end != 'half':
        return mac.early
    if mac.when:
        return f'what was to happen did not: {list(mac.when)}'
    if end != (case['end'] or end):
        return f'{end}, and not {case["end"]}'
    for what, most in case.get('most', {}).items():
        if mac.sum.get(what, 0) > most:
            return f'{mac.sum[what]} times {what}, and not {most}'
    if case.get('no_record') and [p.name for p in work.iterdir() if p.name.startswith('r')]:
        return 'something of it was kept'
    if case.get('says') and not any(case['says'] in s for s in mac.said):
        return f'it says {mac.said}'
    if case.get('has_said') and not any(case['has_said'] in s for s in mac.said):
        return f'it says {mac.said}'
    if 'stays' in case and sorted(p.relative_to(work).as_posix() for p in work.rglob('*') if p.name[0] in 'rbx') != case['stays']:
        return f'there is {sorted(p.relative_to(work).as_posix() for p in work.rglob("*"))}'
    if (work / 'r/record.json').exists() and ((work / 'r').stat().st_mode & 0o77 or (work / 'r/before.img').stat().st_mode & 0o77):
        return 'others can read the record'
    if end == 'half' and mac.sum.get('write', 0) in range(2, WRITES) and any(card.bytes[:512]):
        return 'half a card, and it has a table'
    if [m for m in mac.ejected if m is not card]:
        return 'another card was ejected'
    if end == 'no':
        bad = [m for m in mac.all if bytes(m.bytes) != old.get(id(m), bytes([m.bytes[0]]) * m.size)]
        return 'a refusal, and bytes changed' if bad else None
    if end in ('written', 'unsaid', 'unseen'):
        right = bytearray(img + old[id(card)][w.FRONT:])
        for at, b in behind(which):
            right[at:at + len(b)] = b
        if card.bytes != right:
            return 'written wrong'
        if [m for m in mac.all if m is not card and bytes(m.bytes) != old.get(id(m), bytes([m.bytes[0]]) * m.size)]:
            return 'another card changed'
        if end == 'unseen':
            return None
        if (w.EJECTED in told) != (mac.stood and not mac.untold and not [d for d in mac.slot if (m := mac.in_it(d)) and m.size == w.SIZE]) or end == 'written' and (w.EJECTED in told) == any('but it is not ejected' in s for s in told):
            return f'whether it is ejected: {told}'
        if case.get('ejects', True) != bool(mac.ejected) or case.get('lists', True) != (ledger.is_file() and want in list(json.loads(ledger.read_text()))):
            return 'not ejected, or not in the list'
        both = ['before.img', 'record.json']
        if kept != [('r.part/before.img', False), ('r.part/record.json', False), ('r.part', both), ('', ['r']), ('r/before.img', False), ('r/record.json', False), ('r', both), ('', case.get('beside', ['r'])), 'the dialog'] + [('r', ['before', *both])] * bool(case.get('writes')):
            return f'the record is not kept: {kept}'
        if (work / 'r/before.img').read_bytes() != b''.join(old[id(card)][a:e] for a, e in PLACES[which]) or json.loads((work / 'r/record.json').read_text())['places'] != PLACES[which]:
            return 'the old bytes are not saved'
    return None


def when(what, n, do):
    def arm(mac, w):
        mac.when[(what, n)] = lambda: do(mac, w)
    return arm


def twin(mac, w):
    """Another card of the same size, blank too, with the same bytes, that the Mac gave the same name and number."""
    mac.change(Medium(w, mounted=False))


def twin_other_bytes(mac, w): mac.change(Medium(w, fill=0x22, mounted=False))
def back(mac, w): mac.slot['disk4'].again(); mac.slot['disk4'].mounted = False
def mounted(mac, w): mac.slot['disk4'].mounted = True
def out(mac, w): mac.slot.clear()
def fails(mac, w): raise OSError('mount ended with 1')
def garbage(mac, w): raise ValueError('no plist')
def pressed(mac, w): w.stopped.extend(['SIGINT', 'SIGINT'])          # twice, as people do
def ends(mac, w): mac.stood = False
def stuck(mac, w, **more):
    """Neither the descriptor nor the name gets it out."""
    mac.busy = mac.stuck = True
    for k, v in more.items():
        setattr(mac, k, v)
def has(**more): return lambda mac, w: [setattr(mac, k, list(v) if type(v) is list else v) for k, v in more.items()]          # `returns` is used up, and the cases are for more than one run
def second(mac, w, **more):
    """Another card like it, in another reader."""
    mac.slot['disk9'] = Medium(w, 0x22, mounted=False, **more)
    mac.all.append(mac.slot['disk9'])
def busy(mac, w): raise OSError('close')
def no_flush(mac, w): raise OSError(102, 'Operation not supported on socket')
def broken(mac, w): raise OSError(5, 'Input/output error')
def hidden(mac, w): mac.slot['disk4'].hidden = True
def shown(mac, w): mac.slot['disk4'].hidden = False
def touched(mac, w): mac.slot['disk4'].bytes[5000] ^= 1
def touched_at_the_end(mac, w): mac.slot['disk4'].bytes[-1] ^= 1
def damaged(path):
    b = bytearray(path.read_bytes())
    b[-700] ^= 1
    path.write_bytes(b)
def touched_at(at): return lambda mac, w: mac.slot['disk4'].bytes.__setitem__(at, mac.slot['disk4'].bytes[at] ^ 1)
def touched_and_back(at):
    """One read of it brings another byte, and the card is as it was once that is over."""
    def f(mac, w):
        m, read = mac.slot['disk4'], type(mac).read
        def once(fd, n, a):
            b = bytearray(read(mac, fd, n, a))
            if a <= at < a + n:
                b[at - a] ^= 1
                del mac.read
            return bytes(b)
        mac.read = once
    return f
def no_disk(work): raise OSError(5, 'Input/output error')
def is_there_too(work):
    """Somebody makes a record of that name meanwhile."""
    (work / 'r').mkdir()
    (work / 'r/x').touch()
def begun_anew(work):
    """The record has its name, and somebody begins another one before it is known to be kept."""
    (work / 'r.part').mkdir()
    (work / 'r.part/x').touch()
    no_disk(work)
def cannot_go(work):
    (work / 'r.part').chmod(0o500)
    no_disk(work)
def said_otherwise(key, value):
    """The record says something else."""
    def f(mac, w, d):
        rec = json.loads((d / 'r/record.json').read_text())
        assert rec[key] != value
        (d / 'r/record.json').write_text(json.dumps({**rec, key: value}))
    return f
def other_behind_the_fd(mac, w):
    mac.wrong_fd = Medium(w, minor=30)
    mac.all.append(mac.wrong_fd)


LOOKS = 37                                # reads of `put` before the picture: three times the twelve pieces, and the empty table
ASKS = 4                                  # so many times `put` has asked what is mounted when the first byte goes out: three looks at all of it, and the one right before
OURS = (('Windows_FAT_32', 'THYLACINE'),)
READ = OURS + (('0x39', None),) * 2                 # with the two partitions that are read
SEEN = dict(card=dict(parts=OURS), used=THREE | MACS, told='one of ours')        # ours, and the Mac was at it
LINUX = (('Windows_FAT_32', 'bootfs'), ('Linux', None))
CASES = {
    'blank': dict(end='written'),
    'ours again': dict(end='written', card=dict(parts=OURS), ledger=True),
    'the name of ours, and bytes that nobody wrote here': dict(end='no', no_record=True, card=dict(parts=OURS), ledger=False),
    'the name of ours, and nothing was ever written': dict(end='no', card=dict(parts=OURS)),
    'ours, and the Mac was at it': dict(SEEN, end='written'),
    'the same, and not mounted': dict(SEEN, end='written', card=dict(parts=OURS, mounted=False)),
    'the same, and only one folder of the Mac\'s': dict(SEEN, end='written', used=THREE | {'.fseventsd': fatread.FOLDER}),
    'the same, and nothing of the Mac\'s': dict(SEEN, end='written', used=THREE),
    'the same, and no image is told': dict(SEEN, end='no', no_record=True, told=None, ledger=False, says='no image that was written here'),
    'an image is told that nobody wrote here': dict(SEEN, end='no', most=dict(open=0), told='any', ledger=False, says='was not written here'),
    'an image is told, and nothing was ever written': dict(SEEN, end='no', most=dict(open=0), told='any', says='was not written here'),
    'another image that was written here is on it': dict(SEEN, end='no', no_record=True, used=THREE | {'d': '4'}, listed=True, says="['d']"),
    'the same image twice on the list': dict(SEEN, end='written', used=THREE, listed=True),
    'the name of ours, and a file more': dict(SEEN, end='no', no_record=True, used=THREE | MACS | {'d': '4'}, says="['d']"),
    'the name of ours, and an empty folder more': dict(SEEN, end='no', no_record=True, used=THREE | MACS | {'d': fatread.FOLDER}, says="['d']"),
    'the name of ours, and a file less': dict(SEEN, end='no', no_record=True, used={n: THREE[n] for n in ('c', 'c/d')} | MACS, says="['a']"),
    'the name of ours, and another file': dict(SEEN, end='no', no_record=True, used=THREE | MACS | {'a': '9'}, says="['a']"),
    'the name of ours, and nothing on it': dict(SEEN, end='no', no_record=True, used={}, says="['a', 'c', 'c/d']"),
    'a file that has the name of a folder of the Mac\'s': dict(SEEN, end='no', no_record=True, used=THREE | {'.fseventsd': '7'}, says="['.fseventsd']"),
    'a folder of the Mac\'s where it leaves none': dict(SEEN, end='no', no_record=True, used=THREE | {'c/.fseventsd': fatread.FOLDER}, says="['c/.fseventsd']"),
    'the name of ours, and laid out in another way': dict(SEEN, end='no', no_record=True, table=b'\x66' * 512, says='not laid out'),
    'the name of ours, and files that cannot be read': dict(SEEN, end='no', no_record=True, used=b'?'),
    'ours, and another card behind the look at it': dict(SEEN, end='no', no_record=True, during_record=when('open', 1, lambda m, w: m.change(Medium(w, parts=OURS, mounted=False)))),
    'a Linux card, and an image is told': dict(SEEN, end='no', most=dict(open=0), card=dict(parts=LINUX)),
    'another name, and the same files': dict(SEEN, end='no', most=dict(open=0), card=dict(parts=LINUX[:1])),
    'blank, and an image is told': dict(end='no', most=dict(open=0), told='one of ours', says='has not the name of ours'),
    'a Linux card': dict(end='no', most=dict(open=0), card=dict(parts=LINUX)),
    'one Linux partition': dict(end='no', card=dict(parts=(('Linux', None),))),
    'two partitions, the first like ours': dict(end='no', card=dict(parts=OURS + (('Linux', None),)), ledger=True),
    'blank, and not empty': dict(end='no', card=dict(files=['photo.jpg'])),
    'blank, and not mounted': dict(end='no', card=dict(mounted=False)),
    'another size': dict(end='no', card=dict(size=41 * UNIT), most=dict(open=0)),
    'not removable': dict(end='no', most=dict(open=0), card=dict(removable=False)),
    'an image or a disk inside': dict(end='no', most=dict(open=0), card=dict(real=False)),
    'another image than agreed': dict(end='no', want='00'),
    'changed before the record opens it': dict(end='no', during_record=when('open', 1, twin)),
    'another disk behind the record\'s descriptor': dict(end='no', during_record=when('open', 1, other_behind_the_fd), most=dict(read=0), no_record=True),
    'mounted again while it is recorded': dict(end='no', no_record=True, during_record=when('read', 3, mounted)),
    'changed while it is recorded': dict(end='no', no_record=True, during_record=when('read', 3, twin)),
    'a twin between record and write': dict(end='no', most=dict(open=1), between=lambda m, w, d: twin(m, w)),
    'taken out and put in again': dict(end='no', between=lambda m, w, d: back(m, w)),
    'its partitions are gone while it is recorded': dict(end='no', no_record=True, during_record=when('open', 1, hidden)),
    'its partitions are gone between': dict(end='no', most=dict(open=1), between=lambda m, w, d: hidden(m, w)),
    'its partitions are gone, and back once it is closed': dict(end='no', no_record=True, during_record=lambda m, w: (when('open', 1, hidden)(m, w), when('close', 1, shown)(m, w))),
    'taken out': dict(end='no', between=lambda m, w, d: out(m, w)),
    'mounted between': dict(end='no', most=dict(open=1), between=lambda m, w, d: mounted(m, w)),
    'a byte changed between': dict(end='no', between=lambda m, w, d: touched(m, w)),
    'a byte at the end changed between': dict(end='no', between=lambda m, w, d: touched_at_the_end(m, w)),
    'the saved bytes are damaged': dict(end='no', most=dict(open=1), between=lambda m, w, d: damaged(d / 'r/before.img'), says='not whole'),
    'the saved bytes are gone': dict(end='no', most=dict(open=1), between=lambda m, w, d: (d / 'r/before.img').write_bytes(b'')),
    'what is saved is damaged as it is saved': dict(end='no', no_record=True, during_record=when('close', 1, lambda m, w: damaged(m.ledger.parent / 'r.part/before.img')), says='not what was read'),
    'the record is of another name': dict(end='no', between=lambda m, w, d: (d / 'r/record.json').write_text((d / 'r/record.json').read_text().replace('"disk": "disk4"', '"disk": "disk5"'))),
    'no record': dict(end='no', most=dict(open=1), between=lambda m, w, d: (d / 'r/record.json').unlink(), says='there is no record'),
    'a twin while the dialog stands': dict(end='no', during_write=when('open', 1, twin)),
    'a twin with other bytes while the dialog stands': dict(end='no', during_write=when('open', 1, twin_other_bytes)),
    'a twin right behind the dialog': dict(end='no', during_write=when('opened', 1, twin)),
    'mounted behind the dialog': dict(end='no', during_write=when('opened', 1, mounted)),
    'another disk behind the descriptor': dict(end='no', during_write=when('open', 1, other_behind_the_fd)),
    'a twin while the old bytes are read': dict(end='no', during_write=when('read', 4, twin)),
    'mounted while the old bytes are read': dict(end='no', during_write=when('read', 4, mounted)),
    'taken out while the old bytes are read': dict(end='no', during_write=when('read', 4, out)),
    'taken out while it is written': dict(end='half', during_write=when('write', 3, back)),
    'mounted once it is written': dict(end='half', during_write=when('write', WRITES, mounted)),
    'mounted while it is written': dict(end='half', during_write=when('write', 3, mounted), most=dict(write=3), says='mounted before'),
    'ours before, mounted while it is written again': dict(end='half', card=dict(parts=OURS), ours_before=True, ledger=True, during_write=when('write', 3, mounted), most=dict(write=3)),
    'a tool fails once it is written': dict(end='half', during_write=when('media', 4, garbage), says='ValueError'),
    'mounted right before the first byte': dict(end='no', during_write=when('mounts', 4, mounted), most=dict(write=0), says='mounted before the bytes at 0'),
    'a tool fails right before the first byte': dict(end='no', during_write=when('mounts', 4, fails), most=dict(write=0), says='mount ended with 1'),
    'a tool fails before the first byte': dict(end='no', during_write=when('mounts', 2, fails), most=dict(write=0)),
    'mounted, and it cannot be closed': dict(end='half', unclosed=True, during_write=lambda m, w: (when('write', 3, mounted)(m, w), when('close', 1, busy)(m, w)), says='mounted before'),
    'another card like it is there': dict(end='no', most=dict(open=1), during_write=second, says="and there are ['disk4', 'disk9']"),
    'another card like it comes while the dialog stands': dict(end='no', most=dict(write=0), during_write=when('opened', 1, second), says="and there are ['disk4', 'disk9']"),
    'another disk, of another size, is there': dict(end='written', during_write=lambda m, w: second(m, w, size=41 * UNIT)),
    'another card like it comes while it is written': dict(end='written', during_write=when('write', 3, second), says='still has it, or one like it'),
    'a start that writes, and another card like it comes meanwhile': dict(end='unseen', writes=True, during_write=when('write', 3, second), says='NOTHING KEEPS THE MAC', has_said='TAKE THE CARD OUT NOW'),
    'nobody hears that it is written': dict(end='unsaid', deaf=(1,), says='written, and read back'),
    'nobody hears anything': dict(end='unsaid', deaf=(1, 2, 3, 4), says='ejected'),
    'nobody hears that it is not on the list': dict(end='unsaid', lists=False, deaf=(2,), during_write=when('write', 2, lambda m, w: m.ledger.mkdir()), says='on the list'),
    'it cannot be closed': dict(end='written', during_write=when('close', 1, busy), says='could not be closed'),
    'the list is none': dict(end='no', card=dict(parts=OURS), ledger='{}', no_record=True),
    'the list is a text that has the digest in it': dict(end='no', card=dict(parts=OURS), ledger='text', no_record=True),
    'the list is damaged before the write': dict(end='no', between=lambda m, w, d: (d / 'ledger').write_text('{}'), most=dict(open=1)),
    'the list is damaged while it is written': dict(end='written', lists=False, during_write=lambda m, w: when('write', 2, lambda m, w: m.ledger.write_text('{}'))(m, w), says='on the list'),
    'a short write': dict(end='half', most=dict(write=2), during_write=lambda m, w: setattr(m, 'short', True), says=f'of the {UNIT - 512} bytes at 512 it took 512'),
    'it reads back as something else': dict(end='half', during_write=lambda m, w: setattr(m, 'lie', True), most=dict(write=WRITES - 1), says='has no table yet'),
    'it reads back as something else once it has its table': dict(end='half', during_write=when('write', WRITES, touched_at(20 * UNIT)), says=f'as something else at {20 * UNIT}'),
    'the empty table is read back short': dict(end='half', during_write=when('read', 13, lambda m, w: setattr(m, 'less', True)), most=dict(write=1), says='still there'),
    'the empty table cannot be read back': dict(end='half', during_write=when('read', 13, busy), most=dict(write=1), says='OSError'),
    'taken out before it gets its table': dict(end='half', during_write=when('read', 25, back), most=dict(write=WRITES - 1), says='another card than before'),
    'the reader takes no flush': dict(end='written', no_flush=True, during_write=lambda m, w: [when('sync', n, no_flush)(m, w) for n in (1, 2, 3, 4)], says='the reader has no flush'),
    'the reader fails at a flush of nothing': dict(end='no', during_write=when('sync', 1, broken), most=dict(write=0), says='nothing was written yet'),
    'the flush of the empty table fails': dict(end='half', during_write=when('sync', 2, broken), most=dict(write=1), says='Input/output'),
    'the flush of the data fails': dict(end='half', during_write=when('sync', 3, broken), most=dict(write=WRITES - 1), says='Input/output'),
    'the flush of the table fails': dict(end='half', during_write=when('sync', 4, broken), says='Input/output'),
    'taken out as it is flushed': dict(end='half', during_write=when('sync', 2, lambda m, w: (back(m, w), no_flush(m, w))), most=dict(write=2)),
    'a start from RAM': dict(end='written', behind='none'),
    'a start from RAM, over one that was read': dict(SEEN, end='written', behind='none', card=dict(parts=READ)),
    'read before, and ours again': dict(end='written', card=dict(parts=READ), ledger=True),
    'read before, and the Mac was at it': dict(SEEN, end='written', card=dict(parts=READ)),
    'ours, and one partition more': dict(end='no', most=dict(open=0), card=dict(parts=READ[:2]), ledger=True),
    'ours, and a third one of somebody\'s': dict(end='no', most=dict(open=0), card=dict(parts=READ[:2] + (('Linux', None),)), ledger=True),
    'no partition at all': dict(end='no', most=dict(open=0), card=dict(parts=())),
    'the image that was told has the other table': dict(SEEN, end='no', no_record=True, table=bytes(450) + b'\x0c' + bytes(59) + b'\x55\xaa', says='not laid out'),
    'a sector behind the front is there already': dict(end='no', no_record=True, has=[(20 * UNIT + 1024, behind('four')[1][1][512:])], says='1 sectors behind the front'),
    'the last sector is there already': dict(end='no', no_record=True, has=behind('four')[3:], says='a new salt'),
    'a sector beside a run changed between': dict(end='no', between=lambda m, w, d: touched_at(20 * UNIT + 1536)(m, w), says=f'its bytes at {20 * UNIT + 1536} '),
    'a sector before a run changed between': dict(end='no', between=lambda m, w, d: touched_at(39 * UNIT - 513)(m, w), says=f'its bytes at {39 * UNIT - 513} '),
    'the last MiB changed between, before the only run in it': dict(end='no', behind='the last sector', between=lambda m, w, d: touched_at(39 * UNIT)(m, w), says=f'its bytes at {39 * UNIT} '),
    'one run in the last MiB, not at its end': dict(end='written', behind='in the last MiB'),
    'the last sector alone': dict(end='written', behind='the last sector'),
    'a reader that writes more than it was told': dict(end='half', during_write=when('write', 11, touched_at(20 * UNIT)), most=dict(write=WRITES - 1), says=f'something else at {20 * UNIT}'),
    'the record was made for another plan': dict(end='no', between=said_otherwise('plan', '0' * 64), most=dict(open=1), says='for another plan'),
    'the record has other places': dict(end='no', between=said_otherwise('places', PLACES['none']), most=dict(open=1), says='not whole'),
    'the plan is another one now': dict(end='no', between=lambda m, w, d: (d / 'i').write_bytes(image(w, fill=0x78)), most=dict(open=1), says='was agreed on'),
    'the record is for a folder that has no plan': dict(end='no', most=dict(open=0), no_record=True, no_plan=True, says='is no plan'),
    'it is not there to be recorded': dict(end='no', most=dict(open=0), no_record=True, during_record=when('media', 1, out)),
    'it cannot be read to its end': dict(end='no', no_record=True, during_record=when('read', 12, lambda m, w: setattr(m, 'less', True)), says='cannot be read at'),
    'a GUID table in the last sector': dict(end='no', card=dict(efi=-512), no_record=True),
    'the old bytes cannot be kept': dict(end='no', no_record=True, keeps={1: no_disk}, most=dict(open=1), says='Input/output'),
    'what is said of them cannot be kept': dict(end='no', no_record=True, keeps={2: no_disk}, most=dict(open=1), says='Input/output'),
    'the names in the record cannot be kept': dict(end='no', no_record=True, keeps={3: no_disk}, most=dict(open=1), says='Input/output'),
    'the name of the record cannot be kept': dict(end='no', stays=['r', 'r/before.img', 'r/record.json'], keeps={4: no_disk}, most=dict(open=1), says='could still take it away'),
    'the same, and at the write it can': dict(end='written', anyhow=True, keeps={4: no_disk}, says='could still take it away'),
    'the same, and another record is begun': dict(end='written', anyhow=True, beside=['r', 'r.part'], keeps={4: begun_anew}, stays=['r', 'r.part', 'r.part/x', 'r/before.img', 'r/record.json'], says='could still take it away'),
    'the same, and at the write it cannot': dict(end='no', anyhow=True, keeps={4: no_disk, 8: no_disk}, most=dict(open=1), says='take the record away', has_said='could still take it away'),
    'the old bytes cannot be kept at the write': dict(end='no', keeps={5: no_disk}, most=dict(open=1), says='take the record away'),
    'what is said of them cannot be kept at the write': dict(end='no', keeps={6: no_disk}, most=dict(open=1), says='take the record away'),
    'the names in the record cannot be kept at the write': dict(end='no', keeps={7: no_disk}, most=dict(open=1), says='take the record away'),
    'the name of the record is taken meanwhile': dict(end='no', keeps={3: is_there_too}, most=dict(open=1), stays=['r', 'r/x'], says='not empty'),
    'the record cannot be kept, nor taken away': dict(end='no', keeps={1: cannot_go}, most=dict(open=1), stays=['r.part', 'r.part/before.img'], says='Input/output', has_said='still there'),
    'a GUID table in the second sector': dict(end='no', card=dict(efi=512), no_record=True),
    'sectors of 4096 bytes': dict(end='no', card=dict(block=4096), most=dict(read=0), no_record=True),
    'a start that writes': dict(end='written', writes=True, has_said='a picture of it is in', most={'write': WRITES, 'eject': 1, 'by name': 0}),
    'a start that writes, and nobody hears anything': dict(end='unsaid', writes=True, deaf=tuple(range(1, 20)), says='a picture of it is in'),
    'it is mounted while its picture is taken': dict(end='unseen', writes=True, during_write=lambda m, w: when('read', LOOKS + 12, mounted)(m, w), says='it is mounted'),
    'it is mounted for a while as its picture is taken': dict(end='unseen', writes=True, during_write=lambda m, w: (when('read', LOOKS + 12, mounted)(m, w), setattr(m, 'once', LOOKS + 18)), says='it is mounted'),
    'it is mounted at the last look': dict(end='unseen', writes=True, during_write=lambda m, w: when('read', LOOKS + 40, mounted)(m, w), says='it is mounted'),
    'it is taken out while its picture is taken': dict(end='unseen', writes=True, during_write=lambda m, w: when('read', LOOKS + 12, back)(m, w), says='another card than before'),
    'what was laid is another thing when its picture is taken': dict(end='unseen', writes=True, during_write=lambda m, w: when('read', LOOKS + 3, touched_and_back(20 * UNIT + 600))(m, w), says='reads as something else than before'),
    'the front is another thing when its picture is taken': dict(end='unseen', writes=True, during_write=lambda m, w: when('read', LOOKS + 1, touched_and_back(5 * UNIT))(m, w), says='reads as something else than before'),
    'it cannot be read for its picture': dict(end='unseen', writes=True, during_write=lambda m, w: when('read', LOOKS + 20, broken)(m, w), says='Input/output'),
    'a start that writes, and its picture may go': dict(end='written', writes=True, loose=True, has_said='but its folder is not kept'),
    'a start that writes, and the name of its picture may go': dict(end='written', writes=True, keeps={10: no_disk}, says='take the name of its picture away'),
    'a start that writes, and its picture gets no name': dict(end='unseen', writes=True, during_write=when('eject', 1, lambda m, w: (m.ledger.parent / 'r/before').touch()), says='NotADirectoryError', has_said='a picture of it is in'),
    'it takes a while until it is ejected': dict(end='written', writes=True, during_write=has(takes=4), says='ejected. TAKE'),
    'a card that is only read is ejected in a while': dict(end='written', during_write=has(takes=12), says='ejected. TAKE'),
    'a start that writes, ejected, and it cannot be closed': dict(end='written', writes=True, during_write=when('close', 1, busy), says='could not be closed'),
    'a tool fails while it is written': dict(end='half', during_write=when('mounts', 6, fails), says='mount ended with 1', most=dict(write=2)),
    'a key is pressed while it is written': dict(end='half', during_write=when('write', 2, pressed), says='Stopped: SIGINT', most=dict(write=2)),
    'a key is pressed while it is flushed': dict(end='half', during_write=when('sync', 2, pressed), most=dict(write=2), says='Stopped: SIGINT'),
    'a key is pressed while it is read back': dict(end='half', during_write=when('read', 16, pressed), most=dict(write=WRITES - 1, read=LOOKS), says='Stopped: SIGINT'),
    'a key is pressed while the old bytes are read': dict(end='no', during_write=when('read', 4, pressed), most=dict(read=12 + 4, write=0), says='SIGINT'),
    'a key is pressed behind the old bytes': dict(end='no', during_write=when('sync', 1, pressed), most=dict(write=0), says='SIGINT'),
    'a key is pressed before the record\'s dialog': dict(end='no', no_record=True, during_record=when('media', 1, pressed), most=dict(open=0), says='SIGINT'),
    'a key is pressed before the dialog': dict(end='no', during_write=when('stands', 1, pressed), most=dict(open=1), says='SIGINT'),
    'a key is pressed while it is recorded': dict(end='no', no_record=True, during_record=when('read', 3, pressed), most=dict(open=1, read=3), says='SIGINT'),
    'a key is pressed while its picture is taken': dict(end='unseen', writes=True, during_write=when('read', LOOKS + 20, pressed), most=dict(read=12 + LOOKS + 20), says='Stopped: SIGINT'),
    'a key is pressed as it is ejected': dict(end='written', during_write=when('eject', 1, pressed)),
    'a start that writes, and a key is pressed as it is ejected': dict(end='written', writes=True, during_write=when('eject', 1, pressed)),
    # The guard.
    'nothing keeps the Mac from it': dict(end='no', most=dict(open=1), during_write=ends, says="nothing keeps the Mac from mounting it: ['what it said']"),
    'the guard takes a while': dict(end='written', during_write=has(ready=10)),
    'the guard takes too long': dict(end='no', most=dict(open=1), during_write=has(ready=60), says='nothing keeps the Mac from mounting it'),
    'the guard takes too long, and somebody presses a key': dict(end='no', most=dict(open=1, stands=4), during_write=lambda m, w: (has(ready=60)(m, w), when('stands', 3, pressed)(m, w)), says='SIGINT'),
    'the guard ends while the dialog stands': dict(end='no', during_write=when('opened', 1, ends), says='any more'),
    'the guard ends while it is written': dict(end='half', during_write=when('write', 3, ends), most=dict(write=3), says='No: nothing keeps the Mac from mounting it any more'),
    'the guard ends with the last write': dict(end='written', during_write=when('write', WRITES, ends), says='nothing keeps the Mac from mounting it any more'),
    **{f'{who} as the Mac is asked for the last time before {what}': dict(end=end, during_write=when('mounts', n, do), most=dict(write=did), says=says)
       for who, do, says in (('a key is pressed', pressed, 'SIGINT'), ('the guard ends', ends, 'nothing keeps the Mac from mounting it any more'))
       for what, n, end, did in (('the empty table', ASKS, 'no', 0), ('the second piece', ASKS + 1, 'half', 1), ('the table', ASKS + WRITES, 'half', WRITES - 1))},
    'a start that writes, and the guard ends while its picture is taken': dict(end='unseen', writes=True, during_write=when('read', LOOKS + 20, ends), says='nothing keeps the Mac from mounting it any more'),
    'it is not ejected, and nobody can ask for the guard': dict(end='unsaid', ejects=False, during_write=lambda m, w: (stuck(m, w), when('stands', 2 + WRITES, fails)(m, w)), says='mount ended with 1'),
    # How it gets out.
    'nobody hears that it is not ejected': dict(end='unsaid', ejects=False, deaf=(2,), during_write=stuck, says='TAKE THE CARD OUT. Until then'),
    'the Mac holds it, and ejects it by its name': dict(end='written', during_write=has(busy=True), most={'eject': 1, 'by name': 1}),
    'a start that writes, and the Mac holds it, and ejects it by its name': dict(end='written', writes=True, during_write=has(busy=True), most={'eject': 1, 'by name': 1}),
    'the Mac holds it, and it is mounted once it is closed': dict(end='written', ejects=False, during_write=lambda m, w: (has(busy=True)(m, w), when('close', 1, mounted)(m, w)), most={'by name': 0}, says='it is mounted'),
    'a start that writes, and it is mounted once it is closed': dict(end='unseen', writes=True, during_write=lambda m, w: (has(busy=True, person=5)(m, w), when('close', 1, mounted)(m, w)), most={'by name': 0}, says='it is mounted'),
    'it cannot be ejected': dict(end='written', ejects=False, during_write=stuck, says='dissented). TAKE THE CARD OUT'),
    'a start that writes, and it cannot be ejected': dict(end='unseen', writes=True, during_write=stuck, says='TAKE THE CARD OUT. NOTHING KEEPS THE MAC', has_said='TAKE THE CARD OUT NOW, it is not ejected (OSError: diskutil'),
    'a start that writes, it cannot be ejected, and somebody takes it out in an hour': dict(end='written', writes=True, ejects=False, during_write=has(busy=True, stuck=True, person=3600), has_said='TAKE THE CARD OUT NOW'),
    'a start that writes, it cannot be ejected, and somebody takes it out': dict(end='written', writes=True, ejects=False, during_write=has(busy=True, stuck=True, person=600), has_said='TAKE THE CARD OUT NOW'),
    'the same, and puts it in again': dict(end='unseen', writes=True, during_write=has(busy=True, stuck=True, person=600, returns=[2]), says='it is not ejected'),
    'the same, and the Mac has mounted it meanwhile': dict(end='unseen', writes=True, during_write=lambda m, w: (has(busy=True, stuck=True, person=600)(m, w), when('there', 9, mounted)(m, w)), says='it is mounted'),
    'the same, and somebody presses a key': dict(end='unseen', writes=True, during_write=lambda m, w: (has(busy=True, stuck=True, person=600)(m, w), when('there', 9, pressed)(m, w)), most=dict(there=10), says='Stopped: SIGINT'),
    'the same, and the guard ends': dict(end='unseen', writes=True, during_write=lambda m, w: (has(busy=True, stuck=True, person=600)(m, w), when('there', 9, ends)(m, w)), says='any more'),
    'ejected, and the reader gives it back at once': dict(end='written', during_write=has(returns=[0]), says='still has it, or one like it'),
    'ejected, and the reader gives it back for a moment, and once more': dict(end='written', during_write=has(returns=[(2, 0.5), 1.5]), says='still has it, or one like it'),
    'ejected, and the reader gives it back in a while': dict(end='written', during_write=has(returns=[2.5]), says='still has it, or one like it'),
    'a start that writes, ejected, and the reader gives it back in a while': dict(end='unseen', writes=True, during_write=has(returns=[2.5]), says='still has it, or one like it', has_said='a picture of it is in'),
    'the same, and somebody takes it out then': dict(end='written', writes=True, during_write=has(returns=[2.5], person=20), has_said='TAKE THE CARD OUT NOW'),
    'the same, and the reader sees it once more': dict(end='unseen', writes=True, during_write=has(returns=[2.5, 1], person=20), says='still has it, or one like it'),
    'a twin once it is closed': dict(end='written', during_write=when('close', 1, twin), says='still has it, or one like it'),
    'a twin as it is ejected': dict(end='written', ejects=False, most={'eject': 1, 'by name': 0}, during_write=when('eject', 1, lambda m, w: (back(m, w), twin(m, w))), says='another card than before'),
    'a start that writes, ejected, and another card has its name at once': dict(end='unseen', writes=True, during_write=lambda m, w: setattr(m, 'behind', Medium(w, mounted=False)), says='still has it, or one like it'),
    'a start that writes, ejected, and another disk has its name at once': dict(end='written', writes=True, during_write=lambda m, w: setattr(m, 'behind', Medium(w, size=41 * UNIT))),
    'the Mac says that it is ejected, and has it still': dict(end='written', during_write=has(takes=99), says='but it is not ejected (the Mac still has it'),
    'a start that writes, and the Mac has it still': dict(end='unseen', writes=True, during_write=has(takes=6000), says='the Mac still has it', has_said='a picture of it is in'),
    'nobody can tell whether it is ejected': dict(end='written', during_write=when('eject', 1, has(untold=True)), says='but it is not ejected (OSError: ioreg ended with 1)'),
    'nobody can tell whether another one is there': dict(end='no', during_write=has(untold=True), most=dict(open=1), says='ioreg ended with 1'),
    'a start that writes, and nobody can tell it once': dict(end='written', writes=True, during_write=when('there', 3, fails), has_said='TAKE THE CARD OUT NOW'),
    'a start that writes, and nobody can tell whether it is ejected': dict(end='unseen', writes=True, during_write=when('eject', 1, has(untold=True)), says='Nobody can tell whether the Mac has mounted it', has_said='TAKE THE CARD OUT NOW, it is not ejected (OSError: ioreg ended with 1)'),
    'a start that writes, it cannot be ejected, and one answer does not come': dict(end='written', writes=True, ejects=False, during_write=lambda m, w: (has(busy=True, stuck=True, person=600)(m, w), when('there', 9, fails)(m, w)), has_said='TAKE THE CARD OUT NOW'),
    'the same, just when it is out': dict(end='written', writes=True, ejects=False, during_write=lambda m, w: (has(busy=True, stuck=True, person=3)(m, w), when('there', 11, fails)(m, w)), has_said='TAKE THE CARD OUT NOW'),
    **{f'the record has {name} beside it': dict(end='no', writes=True, most=dict(open=1), between=lambda m, w, d, name=name: (d / 'r' / name).mkdir(), says=f"more than the record: ['{name}']")
       for name in ('before', 'before.unsure', 'before.unsure.part', 'after', 'after.part')},
    'a start that is only read, and the record has a file beside it': dict(end='no', most=dict(open=1), between=lambda m, w, d: (d / 'r/before').touch(), says="more than the record: ['before']"),
    'the list cannot be written': dict(end='written', lists=False, during_write=when('write', 2, lambda m, w: m.ledger.mkdir()), says='on the list'),
}
for k in range(1, WRITES + 1):
    CASES[f'taken out at write {k}'] = dict(end='half', during_write=when('write', k, back), most=dict(write=k))
    CASES[f'write {k} is lost, and nobody says so'] = dict(end='half', during_write=lambda m, w, k=k: setattr(m, 'drops', k), most=dict(write=1 if k == 1 else WRITES if k == WRITES else WRITES - 1))
    CASES[f'mounted at write {k}'] = dict(end='half', during_write=when('write', k, mounted), most=dict(write=k), says='mounted')
    CASES[f'a key at write {k}'] = dict(end='half', during_write=when('write', k, pressed), most=dict(write=k), says='Stopped: SIGINT')

FAULTS = {
    'what could not be said is kept back': ("    if unsaid:\n", "    if False:\n"),
    'any list will do': ("    if type(have) is not list or not all(type(x) is str and re.fullmatch('[0-9a-f]{64}', x) for x in have):", "    if False:"),
    'partitions may be gone at any time': ("not (writing and parts == []):", "parts != []:"),
    'no look at the mounts while it is written': ("                if mac.mounts(disk):\n                    raise No(f'it was", "                if False:\n                    raise No(f'it was"),
    'the table first': ("            lay([empty])\n            if mac.read(fd, 512, 0) != empty[1]:         # before anything else is written: a card in two halves is not to have a table\n                raise Half('its table is still there, or cannot be read')\n            lay([(512, memoryview(front)[512:]), *behind])\n", '            lay([(0, front), *behind])\n            lay([empty])\n'),
    'nobody looks whether the table is gone': ("            if mac.read(fd, 512, 0) != empty[1]:", "            if False:"),
    'no look before the table': ("            same(mac, disk, first, fd, True)\n            lay([(0, front[:512])])\n", "            lay([(0, front[:512])])\n"),
    'a flush that fails is one that is not there': ("            if e.errno not in NO_FLUSH:\n                raise\n", ""),
    'a reader without a flush spoils a good card': ("            if e.errno not in NO_FLUSH:\n", "            if True:\n"),
    'nobody tries a flush before': ("            flush()                      # with", "            pass                         # with"),
    'the record is not kept': ("        keep(part / 'record.json')\n", ""),
    'the old bytes are not kept': ("            keep(part / 'before.img')\n", ""),
    'the names in it are not kept': ("        keep(part)\n", ""),
    'its own name is not kept': ("        keep(to.parent)\n", "        pass\n"),
    'that its name is not kept goes unsaid': ("        raise No(f'{to} is whole, but", "        No(f'{to} is whole, but"),
    'a name that is not kept takes away what is called .part': ("        raise No(f'{to} is whole, but", "        scrap(part, e)\n        raise No(f'{to} is whole, but"),
    'a record that gets no name is left': ("    except OSError as e:\n        scrap(part, e)\n", "    except OSError as e:\n"),
    'what fails is hidden by what fails behind it': ("    shutil.rmtree(part, ignore_errors=True)\n", "    shutil.rmtree(part)\n"),
    'that it is still there goes unsaid': ("    if os.path.lexists(part):\n", "    if False:\n"),
    'the reason is not said with it': ("raise No(f'{type(why).__name__}: {why}. And {part}", "raise No(f'And {part}"),
    'it is not kept again before the write': ("            keep(p)\n", "            pass\n"),
    'at the write the old bytes are not kept': ("    for p in (frm / 'before.img', frm / 'record.json', frm, frm.parent):", "    for p in (frm / 'record.json', frm, frm.parent):"),
    'at the write what is said of them is not kept': ("    for p in (frm / 'before.img', frm / 'record.json', frm, frm.parent):", "    for p in (frm / 'before.img', frm, frm.parent):"),
    'at the write the names in it are not kept': ("    for p in (frm / 'before.img', frm / 'record.json', frm, frm.parent):", "    for p in (frm / 'before.img', frm / 'record.json', frm.parent):"),
    'at the write its own name is not kept': ("    for p in (frm / 'before.img', frm / 'record.json', frm, frm.parent):", "    for p in (frm / 'before.img', frm / 'record.json', frm):"),
    'a record that cannot be kept is written over': ("            raise No(f'a power cut could still take the record away", "            No(f'a power cut could still take the record away"),
    'nobody hears that nothing was flushed': ("            if unflushed:\n", "            if False:\n"),
    'the old table stays': ("            lay([empty])\n            if mac.read(fd, 512, 0) != empty[1]:         # before anything else is written: a card in two halves is not to have a table\n                raise Half('its table is still there, or cannot be read')\n", ''),
    'the table before the look': ("                raise Half(f'it has no table yet, and reads", "                Half(f'it has no table yet, and reads"),
    'a GUID table is no matter': ('            if layout.other_scheme(saved[512:1024], saved[-512:]):', '            if False:'),
    'a GUID table in the second sector is no matter': ('layout.other_scheme(saved[512:1024], saved[-512:])', "layout.other_scheme(b'', saved[-512:])"),
    'a GUID table in the last sector is no matter': ('layout.other_scheme(saved[512:1024], saved[-512:])', "layout.other_scheme(saved[512:1024], b'')"),
    'sectors of any size': ("first[0]['minor'], 512, SIZE // 512):", "first[0]['minor'], mac.device(fd)[2], SIZE // mac.device(fd)[2]):"),
    'what is not ours is kept': ("    except BaseException as e:\n        scrap(part, e)\n", "    except BaseException as e:\n"),
    'everybody may read it': ("    os.mkdir(part, 0o700)", "    os.mkdir(part, 0o755)"),
    'an eject that fails makes a good card a bad one': ("                tell(f'but it is not ejected", "                raise Half('not ejected')\n                tell(f'but it is not ejected"),
    'a picture has its name before the card is out': ("runs, frm / 'before.unsure', tell)\n", "runs, frm / 'before', tell)\n", "                    os.rename(frm / 'before.unsure', frm / 'before')\n", ""),
    'a picture never gets its name': ("                    os.rename(frm / 'before.unsure', frm / 'before')\n", ""),
    'a name that cannot be kept is no picture': ("                    except OSError as e:\n                        tell(f'but a power cut", "                    except ZeroDivisionError as e:\n                        tell(f'but a power cut"),
    'nobody hears that the picture may go': (" + (f', but {but}' if but else ''))", ")"),
    'the check as it was drafted': ("    if card != first[0] or parts != first[1] and not (writing and parts == []):\n", "    if card['size'] != first[0]['size']:\n"),
    'the name for the card': ("'id': m['IORegistryEntryID'], ", None),
    'no look at the mounts': ("    if mac.mounts(disk):\n        raise No('it is mounted')\n", ''),
    'no look at the descriptor': ("        if mac.device(fd) != (first[0]['major'], first[0]['minor'], 512, SIZE // 512):", "        if False:"),
    'no look behind the dialog, nor before the first byte': ("        same(mac, disk, first, fd, True)\n        if (at := unlike(mac, fd, where, old)) is not None:\n            raise No(f'its bytes at {at} are not those of the record')\n        try:\n            flush()                      # with nothing to write yet, so that a reader that cannot is known before\n        except OSError as e:\n            raise No(f'the reader fails at a flush, and nothing was written yet: {e}')\n        same(mac, disk, first, fd, True)\n", "        if (at := unlike(mac, fd, where, old)) is not None:\n            raise No(f'its bytes at {at} are not those of the record')\n        try:\n            flush()                      # with nothing to write yet, so that a reader that cannot is known before\n        except OSError as e:\n            raise No(f'the reader fails at a flush, and nothing was written yet: {e}')\n"),
    'no look between the old bytes and the first write': ("        same(mac, disk, first, fd, True)\n        if (at := unlike(mac, fd, where, old)) is not None:\n            raise No(f'its bytes at {at} are not those of the record')\n        try:\n            flush()                      # with nothing to write yet, so that a reader that cannot is known before\n        except OSError as e:\n            raise No(f'the reader fails at a flush, and nothing was written yet: {e}')\n        same(mac, disk, first, fd, True)\n", "        same(mac, disk, first, fd, True)\n        if (at := unlike(mac, fd, where, old)) is not None:\n            raise No(f'its bytes at {at} are not those of the record')\n        try:\n            flush()                      # with nothing to write yet, so that a reader that cannot is known before\n        except OSError as e:\n            raise No(f'the reader fails at a flush, and nothing was written yet: {e}')\n"),
    'no look at the old bytes': ('        if (at := unlike(mac, fd, where, old)) is not None:', '        if False:'),
    'the end is not looked at': ('(SIZE - MIB, SIZE)]):', ']):'),
    'nothing before a run is looked at': ('max(FRONT, at - AROUND)', 'at'),
    'nothing behind a run is looked at': ('min(SIZE, at + len(b) + AROUND)', 'at + len(b)'),
    'the places are not in order': ('in sorted([*(', 'in list([*('),
    'two places that meet are two': ('if len(out) > 1 and a <= out[-1][1]:', 'if False:'),
    'the front goes on': ('if len(out) > 1 and a', 'if a'),
    'a place in another one ends it': ('max(e, out[-1][1])', 'e'),
    'any sector may be there already': ('            if n := there(saved, where, behind):', '            if n := 0:'),
    'the same sector in another place is no matter': ('range(0, n, 512)}', 'range(0, n, 1024)}'),
    'the first sector of a run speaks for all': ('for at, b in behind for i in range(0, len(b), 512))', 'for at, b in behind for i in (0,))'),
    'a read that is short is a read': ("                    if len(b) != n:\n                        raise No(f'it cannot", "                    if False:\n                        raise No(f'it cannot"),
    'the runs are not laid over the front': ('unlike(mac, fd, where, old, runs)) is not None', 'unlike(mac, fd, where, old, behind)) is not None'),
    'nothing behind the front': ('[(512, memoryview(front)[512:]), *behind]', '[(512, memoryview(front)[512:])]'),
    'nobody looks at what was saved': ('            if hashlib.sha256(saved).hexdigest() != h.hexdigest():', '            if False:'),
    'no partition is one': ("    if not parts:\n        raise No('it has no partition')\n", ''),
    'two of ours at most': ("(('Windows_FAT_32', '0x39', '0x39'), 'THYLACINE')]", ']'),
    'writes over the border of a MiB': ('n = min(len(b), MIB - at % MIB)', 'n = min(len(b), MIB)'),
    'the record is not looked at behind its reading': ("            keep(part / 'before.img')\n            same(mac, disk, first, fd)\n", "            keep(part / 'before.img')\n"),
    'the record opens what is there': ("        fd = mac.open(disk, False)\n        try:\n            same(mac, disk, first, fd)\n", "        fd = mac.open(disk, False)\n        try:\n"),
    'a full card is blank': ('        if names:\n', '        if False:\n'),
    'not mounted is blank': ("        if len(at) != 1:\n            raise No('it is not mounted, so nobody can see that it is empty')\n        names = sorted(mac.files(at[0]))", "        names = sorted(mac.files('/V'))"),
    'the name is enough': ('        elif kind in OURS and begin not in written(ledger):', '        elif False:'),
    'any image that was written here': ("        if image is not None:            #", "        if image is not None and begin not in written(ledger):            #"),
    'any image may be told': ("        if hashlib.sha256(data).hexdigest() not in written(ledger):", "        if False:"),
    'an image is told for a blank card': ("        if image is not None:\n            raise", "        if False:\n            raise"),
    'laid out in any way': ('            if why := layout.why_not(front, rows):', '            if False:'),
    'laid out as it is laid out': ('            if why := layout.why_not(front, rows):', '            if why := layout.why_not(front, layout.rows(front)):'),
    'an image is told, and nobody looks at the files': ("                raise No(f'it has other files than {image}: {other[:5]}')", "                pass"),
    'a file more is no matter': ("have.keys() | want.keys()", "want.keys()"),
    'a file less is no matter': ("have.keys() | want.keys()", "have.keys()"),
    'the names are enough': ("if have.get(n) != want.get(n)", "if (n in have) != (n in want)"),
    'the folders of the Mac count': ("if n.split('/')[0] not in macs}", "if n not in macs}"),
    'its folders are passed over everywhere': ("if n.split('/')[0] not in macs}", "if not HOST & set(n.split('/'))}"),
    'a file may have the name of its folders': ("if there.get(n) == fatread.FOLDER}", "if n in there}"),
    'a file at the top of a blank card may have it': (" or not e.is_dir(follow_symlinks=False)}", "}"),
    'a link may have it': ("e.is_dir(follow_symlinks=False)}", "e.is_dir()}"),
    'the folders of the Mac count on a blank card': ("if e.name not in HOST or not e.is_dir(follow_symlinks=False)}", "}"),
    'any partition': ('    elif kind not in OURS:', '    elif False:'),
    'any name of the first partition': ('    elif kind not in OURS:', '    elif kind[0] not in [k for k, _ in OURS]:'),
    'any number of partitions': ('    elif kind not in OURS:', '    elif (kind[0][:1], kind[1]) != OURS[0]:'),
    'any size': ("    if whole[0]['size'] != SIZE:\n", "    if False:\n"),
    'any disk': ("    if not whole[0]['removable'] or not mac.real(disk):", "    if not whole[0]['removable']:"),
    'fixed disks too': ("    if not whole[0]['removable'] or not mac.real(disk):", "    if not mac.real(disk):"),
    'any plan': ('    _, runs, line = planned(what, want)\n', '    _, runs, line = planned(what)\n'),
    'whatever the record has beside it': ("    if more := sorted(", "    if [] and sorted("),
    'only a picture beside the record counts': ("- {'before.img', 'record.json'}):", "& {'before', 'after'}):"),
    'damaged old bytes will do': (" or hashlib.sha256(old).hexdigest() != rec['before']:", ':'),
    'any places will do': ('    if where != places(behind) or', '    if'),
    'the record of another name will do': ("    if (rec['disk'], rec['plan']) != (disk, want):", "    if rec['plan'] != want:"),
    'the record for another plan will do': ("    if (rec['disk'], rec['plan']) != (disk, want):", "    if rec['disk'] != disk:"),
    'a short write is fine': ('                if took != n:', '                if not took:'),
    'nobody reads it back': ('            if (at := unlike(mac, fd, where, old, runs)) is not None:', '            if False:'),
    'nobody reads it back before the table': ('            if (at := unlike(mac, fd, where, old, [*runs, empty])) is not None:', '            if False:'),
    'nobody looks behind the write': ("            same(mac, disk, first, fd, True)\n        except Half:\n", "        except Half:\n"),
}


FAULTS.update({
    'no picture': ("    _, runs, line = planned(what, want)\n", "    _, runs, line = *planned(what, want)[:2], None\n"),
    'a picture of any start': ("    _, runs, line = planned(what, want)\n", "    _, runs, line = *planned(what, want)[:2], (b'the line', 8 * 4096)\n"),
    'no picture is no matter': ("                raise Unseen(f'{type(e).__name__}: {e}') from e\n", "                pass\n"),
    'a picture behind the eject': ("                tell(EJECTED)\n", "                tell(EJECTED)\n                mac.ejected[-1].bytes[9 * 4096] ^= 1\n"),
    'nobody looks at the card while its picture is taken': ("        if at % step == 0 or at + len(b) == SIZE:", "        if at + len(b) == SIZE:"),
    'nobody looks at the card behind it': ("        if at % step == 0 or at + len(b) == SIZE:", "        if at % step == 0:"),
    'what was laid is not looked for in it': ("        if at // MIB in laid and over(at, b, runs) != b:\n", "        if False:\n"),
    'the front is not looked for in it': ("for at, b in runs for i in range(at // MIB,", "for at, b in runs[1:] for i in range(at // MIB,"),
})


SAYS = """import os, sys, time
def say(s): os.write(1, (s + "\\n").encode())
"""
# What is there in the place of nomount.py: what it does, whether it stands, the lines that are heard of it, whether it is still there when nobody holds its input.
GUARDS = {
    'one that stands and ends': ('say("READY"); sys.stdin.read(); say("OVER")', True, ['READY'], False),
    'one that has refused': ('say("READY"); say("REFUSED disk4s1 at 00:00:00Z"); sys.stdin.read()', True, ['READY', 'REFUSED disk4s1 at 00:00:00Z'], False),
    'one that is dead': ('sys.exit(1)', False, [], False),
    'one that stood and is dead': ('say("READY"); say("NO"); sys.exit(1)', False, ['READY', 'NO'], False),
    'one that says why it ends': ('print("why", file=sys.stderr); sys.exit(1)', False, ['why'], False),
    'one that is over': ('say("READY"); say("OVER"); sys.stdin.read()', False, ['READY', 'OVER'], False),
    'one that says something else first': ('say("a word"); say("READY"); sys.stdin.read()', False, ['a word', 'READY'], False),
    'one that says nothing': ('sys.stdin.read()', False, [], False),
    'one that stays while the card does': ('say("READY"); sys.stdin.read(); time.sleep(60)', True, ['READY'], True),
}


def guard(w, d, does, stands, says, stays):
    """The class itself, which the made-up Mac stands for in all the cases."""
    (d / 'guard.py').write_text(SAYS + does + '\n')
    g, told, began = w.Guard(60, d / 'guard.py'), [], 0
    try:
        end = time.monotonic() + 8
        while time.monotonic() < end and (len(g.hears()) < len(says) or 'stdin' not in does and g.p.poll() is None):
            time.sleep(0.02)
        if not says:
            g.hears(0.3)
        if (g.stands(), g.hears()) != (stands, says):
            return f'{g.stands()}, {g.hears()}'
        alive = g.p.poll() is None
        if alive and os.getsid(g.p.pid) == os.getsid(0):
            return 'a key that ends the program ends it too'
        began = time.monotonic()
        g.end(told.append)
        if time.monotonic() - began > 5:
            return 'somebody waits for its end'
        if [f'process {g.p.pid} keeps the Mac' in s for s in told] != [True] * stands:
            return f'behind the end {told}'
        try:
            g.p.wait(1 if stays else 8)
        except subprocess.TimeoutExpired:
            pass
        if (g.p.poll() is None) != stays:
            return f'behind the end {g.p.poll()}'
    finally:
        if g.p.poll() is None:
            g.p.kill()
            g.p.wait()
        g.p.stdout.close()


def tools(w):
    """What the Mac's own programs are asked, and how."""
    said = w.tool(sys.executable, '-c', 'import os, sys; print(os.getsid(0), sys.stdin.read())')
    if int(said) == os.getsid(0):
        return 'a key ends them too'
    try:
        w.tool(sys.executable, '-c', 'import sys; print("out"); print("err", file=sys.stderr); sys.exit(3)')
        return 'one that fails is good'
    except OSError as e:
        if not str(e).endswith('ended with 3: out err'):
            return f'it says {e}'
    w.PATIENCE = 0.2
    try:
        w.tool('sleep', '20')
        return 'one that does not end'
    except OSError as e:
        if str(e) != 'sleep 20 does not end':
            return f'it says {e}'
    disk = lambda name, size, whole=True, n=1, fixed=False: {'BSD Name': name, 'Size': size, 'Whole': whole, 'IORegistryEntryID': n, 'BSD Major': 1, 'BSD Minor': n, 'Removable': not fixed, 'Content': 'x'}      # noqa: E731
    w.tool = lambda *a: plistlib.dumps([disk('disk0', w.SIZE + 1024, fixed=True), disk('disk7', w.SIZE, n=7), disk('disk7s1', w.SIZE, False), disk('disk70', w.SIZE + 512), disk('disk5', w.SIZE)])
    if w.Mac().there() != ['disk5', 'disk7'] or [(m['name'], m['id']) for m in w.Mac().media('disk7')] != [('disk7', 7), ('disk7s1', 1)]:
        return f'{w.Mac().there()}, {w.Mac().media("disk7")}'
    w.tool = lambda *a: plistlib.dumps([disk('disk0', w.SIZE + 1024, fixed=True)])
    if w.Mac().there() or w.Mac().media('disk7'):
        return 'this Mac\'s own disk is a card'
    own, new = disk('disk0', w.SIZE + 1024, fixed=True), disk('disk7', w.SIZE, n=7)
    for said in (b'', plistlib.dumps([]), plistlib.dumps([new]), plistlib.dumps([disk('disk0s1', 512, False, fixed=True)])):
        w.tool = lambda *a: said
        try:
            return f'without a fixed disk it says {w.Mac().there()}'
        except OSError:
            pass
    # A disk that is only coming, and an answer that was cut: a question that failed, and not an end of the waiting.
    # It is asked anew for a while first, for the next answer has the name.
    paused, w.Mac.pause = [], staticmethod(lambda s: paused.append(s))
    for said in (plistlib.dumps([own, {k: v for k, v in new.items() if k != 'BSD Name'}]), plistlib.dumps([own, {k: v for k, v in new.items() if k != 'Size'}]), plistlib.dumps([own, new])[:-40], b'no list'):
        w.tool, asked = lambda *a: asked.append(a) or said, []
        paused.clear()
        try:
            return f'of an answer that cannot be read it says {w.Mac().there()}'
        except OSError as e:
            if 'cannot be read' not in str(e):
                return f'it says {e}'
        if len(asked) != 11 or paused != [0.2] * 10:
            return f'it is asked {len(asked)} times, with {paused} between'
        for n in (1, 10):
            w.tool, asked = lambda *a: asked.append(a) or (said if len(asked) <= n else plistlib.dumps([own, new])), []
            if w.Mac().there() != ['disk7'] or len(asked) != n + 1:
                return f'a name that comes at the {n + 1}th time is not seen'
    def fails(*a):
        asked.append(a)
        raise OSError('ioreg ended with 1')
    w.tool, asked = fails, []
    try:
        return f'an ioreg that fails says {w.Mac().there()}'
    except OSError:
        if len(asked) != 1:
            return f'an ioreg that fails is asked {len(asked)} times'


# What is there in the place of authopen, whether a key is pressed while it runs, and what comes of it.
DIALOGS = {
    'somebody allows it': ('send()', False, 'opened'),
    'somebody allows it in a while': ('time.sleep(1); send()', False, 'opened'),
    'somebody does not': ('sys.exit(1)', False, 'No'),
    'nothing comes, and it says that all is well': ('pass', False, 'No'),
    'something comes, and it says that it failed': ('send(); sys.exit(1)', False, 'No'),
    'something comes, and it does not end': ('send(); time.sleep(12)', False, 'TimeoutExpired'),
    'something comes with the key': ('time.sleep(0.5); send(); time.sleep(12)', True, 'Stopped'),
    'a key while the dialog stands': ('time.sleep(12)', True, 'Stopped'),
    'a key, and the dialog stays': ('signal.signal(signal.SIGTERM, signal.SIG_IGN); note("deaf"); time.sleep(12)', True, 'Stopped'),
}


def dialog(w, d, does, key, want):
    """The real Mac's way to a descriptor, with another program in the place of the one that asks for a password."""
    (d / 'ask').write_text(f'#!{sys.executable} -IB\nimport os, pathlib, signal, socket, sys, time\ndef note(s): (pathlib.Path(__file__).parent / s).write_text(str(os.getpid()))\n'
                           'def send(): socket.send_fds(socket.socket(fileno=os.dup(1)), [b"x"], [os.open(__file__, os.O_RDONLY)])\n'
                           f'assert sys.argv[1:] == ["-stdoutpipe", "-o", "{os.O_RDWR}", "/dev/rdisk4"]\n{does.partition("; time")[0] if "deaf" in does else "pass"}\nnote("runs")\n{does}\n')
    (d / 'ask').chmod(0o700)
    w.AUTHOPEN, w.PATIENCE, before = str(d / 'ask'), 2, len(os.listdir('/dev/fd'))
    w.stopped.clear()
    def press():
        while not (d / 'runs').exists():
            time.sleep(0.02)
        w.stopped.append('SIGINT')
    if key:
        threading.Thread(target=press, daemon=True).start()
    began, fd = time.monotonic(), None
    try:
        fd = w.Mac().open('disk4', True)
        got = 'opened' if os.fstat(fd).st_ino == (d / 'ask').stat().st_ino else 'something else'
        left = len(os.listdir('/dev/fd')) - before - 1
    except (w.No, w.Stopped, subprocess.TimeoutExpired) as e:
        # Here, and not behind it: what Python itself closes once nobody has this exception any more stayed open up to then.
        got, left = type(e).__name__, len(os.listdir('/dev/fd')) - before
    finally:
        w.stopped.clear()
        if fd is not None:
            os.close(fd)
    took, pid = time.monotonic() - began, int((d / 'runs').read_text())
    try:
        os.kill(pid, 0)
        lives = True
        os.kill(pid, signal.SIGKILL)
    except ProcessLookupError:
        lives = False
    if (got, lives) != (want, 'deaf' in does or want == 'TimeoutExpired') or took > 8 or left:
        return f'{got} in {took:.1f} s, it {"lives" if lives else "has ended"}, and {left} descriptor(s) more are open'


def steps(w, work, every=1):
    """A key, twice, at each thing that the program asks of the Mac, and the end of what keeps the Mac from the card at each. What it says of the card goes one way only: nothing is written, a part is, all is and without a picture, all is as without a key. `run` holds the card to each of these, and no write may go out behind either."""
    for what, do, writes, kinds in (('a key', pressed, False, ['no', 'half', 'written']), ('a key', pressed, True, ['no', 'half', 'unseen', 'written']), ('the guard ends', ends, False, ['no', 'half', 'written']), ('the guard ends', ends, True, ['no', 'half', 'unseen'])):
        ends_, n = [], 0
        while True:
            n += every
            at, case = work / f'{do.__name__}{writes}{n}', dict(end=None, writes=writes, during_write=when('any', n, do))
            at.mkdir()
            why = run(w, at, case)
            if why and 'what was to happen did not' in why:
                break                          # so many things there are not
            if why or case['ended'] == 'half' and not case['did']:
                return f'{what} at step {n}, writes {writes}: {case["ended"]}, {why or "and nothing was written"}'
            ends_.append(case['ended'])
        if [k for k, _ in itertools.groupby(ends_)] != kinds or len(ends_) * every < 80:
            return f'{what}, writes {writes}: the ends are {[(k, len(list(g))) for k, g in itertools.groupby(ends_)]}'


FAULTS.update({
    'a card is wrong when nobody hears of it': ("        except Exception as e:           # a pipe", "        except ZeroDivisionError as e:   # a pipe"),
    'only the errors that somebody thought of': ("        except Exception as e:           # a tool", "        except (No, OSError) as e:       # a tool"),
    'the list is looked at behind the write': ("    written(ledger)\n    kept_from_it()\n", "    kept_from_it()\n"),
    'a close that fails hides the rest': ("            except Exception as e:\n                self.tell(", "            except ZeroDivisionError as e:\n                self.tell("),
    'it is closed twice': ("        if was is not None:\n", "        if True:\n"),
    'nobody flushes': ("            mac.sync(held.fd)\n", "            pass\n"),
    'a list that fails makes a good card a bad one': ("            except Exception as e:\n                tell(f'but it could not be put", "            except ZeroDivisionError as e:\n                tell(f'but it could not be put"),
    'what fails behind the write goes without a word': ("            unsaid.append(f'{type(e).__name__}: {e}')\n", "            pass\n"),
    # How it gets out.
    'it is ejected by its name': ("                mac.eject(held.fd)\n", "                raise OSError\n"),
    'one that the Mac holds stays': ("            except OSError:              # so it is once", "            except ZeroDivisionError:    # so it is once"),
    'whatever has its name is ejected': ("                if who(mac, disk)[0] != first[0]: ", "                if False: "),
    'one that is mounted by then is ejected': ("                if mac.mounts(disk):\n                    raise No('it is mounted')\n                mac.eject_by_name", "                if False:\n                    raise No('it is mounted')\n                mac.eject_by_name"),
    'it is ejected by its name while it is open': ("                held.shut()\n                if who", "                if who"),
    'it is asked for while it is open': ("            held.shut()                  # the Mac lets go", "            None                         # the Mac lets go"),
    'only the errors that somebody thought of at the eject': ("    except Exception as e:\n        return f'{type(e).__name__}: {e}'\n", "    except OSError as e:\n        return f'{type(e).__name__}: {e}'\n"),
    'the Mac has no time for it': ("gone(mac, EJECTS), 'the Mac", "gone(mac, 0), 'the Mac"),
    'nobody asks whether it is gone': ("gone(mac, EJECTS), 'the Mac", "True, 'the Mac"),
    'one look without it is enough': ("        elif now - since >= QUIET:\n", "        else:\n"),
    'two whiles without it are one': ("            since = None\n            if now > end:\n", "            if now > end:\n"),
    'it was mounted, and that is no matter': ("        if mounted:\n", "        if False:\n"),
    'one answer that does not come ends the wait for a person': ("            if not each:\n                raise\n", "            raise\n"),
    'an answer that does not come is a card that is out': ("            disks, mounted = ['whatever it is'], False\n", "            disks, mounted = [], False\n"),
    'nobody asks a person': ("        if not is_out and person:\n", "        if False:\n"),
    'a person is asked for any card': ("        if not is_out and person:\n", "        if not is_out:\n"),
    'a key does not end the wait for a person': ("    def still():\n        heeds()\n", "    def still():\n"),
    'somebody is waited for, and nothing keeps the Mac from it': ("        heeds()\n        if not guard.stands():\n            raise No('nothing keeps the Mac from mounting it any more')\n    try:\n", "        heeds()\n    try:\n"),
    'somebody has a quarter of an hour': ("PERSON = 3, 15, LIMIT ", "PERSON = 3, 15, 900 "),
    'nobody hears that it has to come out': ("EJECTED = 'ejected. TAKE THE CARD OUT OF THE READER NOW,", "EJECTED = 'ejected. IT IS OUT OF THE READER NOW,"),
    'that it is mounted is not said': ("        if any(mac.mounts(d) for d in mac.there()):\n            return", "        if False:\n            return"),
    'nobody can tell, and that is not said': ("        return 'Nobody can tell whether the Mac has mounted it'\n", "        pass\n"),
    # Before the first byte.
    'another card like it is no matter': ("    alone()\n    heeds()\n", "    heeds()\n"),
    'another card like it is no matter behind the dialog': ("        alone()\n        try:\n", "        try:\n"),
    'a card that was never written to is one in part': ("            if not asked:\n                raise\n", ""),
    'one that is mounted before the first byte is one in part': ("raise No(f'it was mounted before", "raise Half(f'it was mounted before"),
    'a card that writes is not ejected, and that is no matter': ("            if why and line:             #", "            if False:                    #"),
    # The guard.
    'nobody asks for the guard': ("    kept_from_it()\n    same(", "    same("),
    'nobody waits for the guard': ("        end = mac.now() + 20\n", "        end = mac.now()\n"),
    'nobody asks for the guard before a write': ("                if not guard.stands():   # the dialog", "                if False:                # the dialog"),
    'the guard is asked for, and then the Mac': ("                if mac.mounts(disk):\n                    raise No(f'it was mounted before the bytes at {at}')\n                if not guard.stands():   # the dialog may have stood for hours\n                    raise No('nothing keeps the Mac from mounting it any more')\n",
                                                 "                if not guard.stands():\n                    raise No('nothing keeps the Mac from mounting it any more')\n                if mac.mounts(disk):\n                    raise No(f'it was mounted before the bytes at {at}')\n"),
    'nobody asks for the guard in the end': ("return why if not is_out else None if guard.stands() else ", "return why if not is_out else None if True else "),
    'the Mac is kept from it, whatever the guard does': ("is kept from mounting it' if guard.stands() else", "is kept from mounting it' if True else"),
    'a key ends the guard too': ("                                  start_new_session=True)            # nothing", "                                  )            # nothing"),
    'who reads what the program says waits for the guard': ("stdout=subprocess.PIPE, stderr=subprocess.STDOUT,\n", "stdout=subprocess.PIPE,\n"),
    'a guard that is dead stands': ("        return self.p.poll() is None and said[:1]", "        return said[:1]"),
    'a guard that is over stands': (" and 'OVER' not in said\n", "\n"),
    'a guard that has said anything stands': (" and said[:1] == ['READY']", " and said"),
    'the guard goes with the program': ("        self.p.stdin.close()\n", "        self.p.stdin.close()\n        self.p.kill()\n        self.p.wait()\n"),
    'one that is alive stands': ("        if stands:\n            say(f'process", "        if self.p.poll() is None:\n            say(f'process"),
    'nobody lets go of the guard': ("        self.p.stdin.close()\n", ""),
    'its end is waited for': ("        self.p.stdin.close()\n", "        self.p.stdin.close()\n        try:\n            self.p.wait(6)\n        except subprocess.TimeoutExpired:\n            pass\n"),
    'nobody hears which process stays': ("            say(f'process {self.p.pid} keeps", "            str(f'process {self.p.pid} keeps"),
    # Keys.
    'a key comes as an exception': ("stopped.append(signal.Signals(number).name))\n", "(_ for _ in ()).throw(KeyboardInterrupt))\n"),
    'a window that is closed ends it without a word': ("ENDS = signal.SIGINT, signal.SIGHUP, signal.SIGTERM\n", "ENDS = signal.SIGINT, signal.SIGTERM\n"),
    'a command ends it without a word': ("ENDS = signal.SIGINT, signal.SIGHUP, signal.SIGTERM\n", "ENDS = signal.SIGINT, signal.SIGHUP\n"),
    'no key counts': ("    if stopped:\n", "    if False:\n"),
    'a key before the record\'s dialog does not count': ("        heeds()\n        fd = mac.open(disk, False)\n", "        fd = mac.open(disk, False)\n"),
    'a key before the dialog does not count': ("    alone()\n    heeds()\n", "    alone()\n"),
    'what came and was not allowed stays open': ("            for fd in fds:\n                os.close(fd)\n            raise\n", "            raise\n"),
    'the way that it comes through stays open': ("        with ours:\n            with theirs:\n", "        if ours:\n            with theirs:\n"),
    'a disk without a name ends the waiting': ("            except Exception as e:       # a disk that is only coming", "            except ZeroDivisionError as e:       # a disk that is only coming"),
    'a disk without a name is asked for once': ("                if not left:\n", "                if True:\n"),
    'a disk without a name is asked for without a pause': ("            self.pause(0.2)\n        if not any(fixed", "        if not any(fixed"),
    'a key does not end the dialog': ("                    heeds()\n            except Stopped:\n", "                    pass\n            except Stopped:\n"),
    'the dialog stays behind a key': ("                    p.terminate()\n                    p.wait(2)\n", "                    p.wait(2)\n"),
    'a dialog that does not end keeps the program': ("                    p.wait(2)\n", "                    p.wait()\n"),
    'what was sent counts, and not how it ended': ("        if p.wait(PATIENCE) or len(fds) != 1:\n", "        if len(fds) != 1:\n"),
    'how it ended counts, and not what was sent': ("        if p.wait(PATIENCE) or len(fds) != 1:\n", "        if p.wait(PATIENCE):\n"),
    'a key while it is recorded does not count': ("                    heeds()\n                    b = mac.read(", "                    b = mac.read("),
    'a key while it is read does not count': ("        heeds()\n        have, want =", "        have, want ="),
    'a key while it is written does not count': ("                heeds()                  # the last before each", "                pass                     # the last before each"),
    'a key counts behind a write, and not right before the next': ("                heeds()                  # the last before each: the Mac was asked, and that takes its time\n                asked.append(at)\n                took = mac.write(held.fd, b[:n], at)\n",
                                                                   "                asked.append(at)\n                took = mac.write(held.fd, b[:n], at)\n                heeds()\n"),
    'a key counts before the Mac is asked, and not behind it': ("                if mac.mounts(disk):\n                    raise No(f'it was mounted before the bytes at {at}')\n                if not guard.stands():   # the dialog may have stood for hours\n                    raise No('nothing keeps the Mac from mounting it any more')\n                heeds()                  # the last before each: the Mac was asked, and that takes its time\n",
                                                                "                heeds()\n                if mac.mounts(disk):\n                    raise No(f'it was mounted before the bytes at {at}')\n                if not guard.stands():\n                    raise No('nothing keeps the Mac from mounting it any more')\n"),
    'a key while its picture is taken does not count': ("        heeds()\n        if at % step == 0 or", "        if at % step == 0 or"),
    # What the Mac is asked with.
    'a key ends the Mac\'s tools too': ("capture_output=True, start_new_session=True, timeout=PATIENCE)\n", "capture_output=True, timeout=PATIENCE)\n"),
    'a tool has all the time of the world': (", start_new_session=True, timeout=PATIENCE)\n", ", start_new_session=True)\n"),
    'a tool that fails is good': ("    if r.returncode:\n", "    if False:\n"),
    'a partition of its size is one': (" if m['Whole'] and m['Size'] == SIZE)", " if m['Size'] == SIZE)"),
    'a disk of any size is one': (" if m['Whole'] and m['Size'] == SIZE)", " if m['Whole'])"),
    'an answer without a fixed disk is one': ("        if not any(fixed for _, _, fixed in said):\n", "        if not have:\n"),
    'no disk at all is an answer': ("        if not any(fixed for _, _, fixed in said):\n", "        if have and not any(fixed for _, _, fixed in said):\n"),
})


class Seen(Mac):
    """Leaves in a file what became of the card, for a program that ends has no other way to say it. And somebody presses keys, for real."""
    keys = None
    def _(self, what):
        super()._(what)
        if self.keys and self.n.get(self.keys[0]) == self.keys[1] and any(w for _, w, _ in self.fds.values()):
            (s,), self.keys = self.keys[2:], None
            os.kill(os.getpid(), s)
            os.kill(os.getpid(), s)
    def close(self, fd):
        super().close(fd)
        self.to.write_text(json.dumps([bytes(self.all[0].bytes[:self.w.FRONT]) == image(self.w), len(self.ejected)]))


def program(work):
    """The whole program in a process of its own, for its status and its last flush are the interpreter's."""
    w = load((work / 'source').read_text(), work)
    mac = Seen(w, Medium(w))
    mac.to = work / 'seen'
    (work / 'guard.py').write_text(SAYS + GUARDS['one that stays while the card does'][0] + '\n')
    (work / 'i').write_bytes(image(w))
    w.record(mac, 'disk4', work / 'r', work / 'i')
    mac.n, mac.keys = {}, json.loads((work / 'keys').read_text())
    def guard():
        g = w.Guard(60, work / 'guard.py')
        while not g.stands():
            time.sleep(0.02)
        return g
    w.main(['write', 'disk4', str(work / 'r'), str(work / 'i'), hashlib.sha256(image(w)).hexdigest() if (work / 'agreed').exists() else '00'], mac, guard)


# What nobody reads; whether the image is the agreed one; the status; what stderr says; and which signal comes, twice, at the so-and-so-many-th thing of a kind.
PROGRAMS = {
    'the program, and keys before the first byte': ((), True, 1, 'NOTHING WRITTEN: Stopped: SIGINT', ('read', 3, signal.SIGINT)),
    'the program, and keys while it is written': ((), True, 1, 'WRITTEN IN PART. DO NOT START THIS CARD.', ('write', 3, signal.SIGINT)),
    'the program, and the window is closed while it is written': ((1, 2), True, 1, None, ('write', 3, signal.SIGHUP)),
    'the program, and it is ended by a command behind the write': ((), True, 0, '', ('eject', 1, signal.SIGTERM)),
    'the program, and somebody reads': ((), True, 0, ''),
    'the program, and nobody reads what it says': ((1,), True, 3, 'THE CARD IS RIGHT, and this could not be said before: written, and read back'),
    'the program, and nobody reads anything': ((1, 2), True, 3, None),
    'the program refuses, and nobody reads what it says': ((1,), False, 1, 'is no plan for this: the plan is not the one that was agreed on'),
}


def run_program(text, work, deaf, agreed, status, says, keys=None):
    (work / 'source').write_text(text)
    (work / 'keys').write_text(json.dumps(keys))
    if agreed:
        (work / 'agreed').touch()
    gone, closed = os.pipe()
    os.close(gone)
    try:
        r = subprocess.run([sys.executable, '-B', __file__, '--program', work], stdin=subprocess.DEVNULL, stdout=closed if 1 in deaf else subprocess.PIPE, stderr=closed if 2 in deaf else subprocess.PIPE, text=True, timeout=30)
    finally:
        os.close(closed)
    if r.returncode != status:
        return f'status {r.returncode}, and not {status}: {(r.stderr or "")[-200:]!r}'
    if says is not None and (says not in r.stderr or not says and r.stderr):
        return f'stderr has {r.stderr!r}'
    good = agreed and (not keys or keys[0] == 'eject')
    if 1 not in deaf:
        if good != ('written, and read back' in r.stdout and '\nejected. TAKE THE CARD OUT OF THE READER NOW' in r.stdout):
            return f'stdout has {r.stdout!r}'
        stays = re.search(r'^process (\d+) keeps the Mac from mounting', r.stdout, re.M)
        try:
            os.kill(int(stays[1]), signal.SIGKILL)
        except (TypeError, ProcessLookupError):
            return f'the guard is gone with it: {r.stdout!r}'
    listed = (work / 'written.json').exists() and len(json.loads((work / 'written.json').read_text()))
    if (json.loads((work / 'seen').read_text()), listed) != (([True, 1], 1) if good else ([False, 0], False)):
        return f'the card is {(work / "seen").read_text()}, {listed} on the list'


def real_files(w, at):
    """The one thing of the real Mac that needs no card."""
    for name in ('.fseventsd', '.Trashes', 'sub/.fseventsd'):
        (at / name).mkdir(parents=True)
    (at / '.Spotlight-V100').write_text('a file')
    (at / '.TemporaryItems').symlink_to(at / 'sub')
    have = w.Mac().files(at)
    return None if have == {'.Spotlight-V100', '.TemporaryItems', 'sub'} else f'{have}'


def judge(text, all_=True):
    """`all_`: the programs too where something is red already. They are a new interpreter each, and most of the time that this takes."""
    w, red = load(text), []

    def see(name, f):
        with tempfile.TemporaryDirectory() as d:
            try:
                why = f(pathlib.Path(d))
            except Exception as e:
                why = f'{type(e).__name__}: {e}'
        if why:
            red.append(f'{name}: {why}')

    see('a real folder', lambda d: real_files(w, d))
    for name, one in GUARDS.items():
        see(name, lambda d: guard(w, d, *one))
    for name, one in DIALOGS.items():
        see(name, lambda d: dialog(w, d, *one))
    for name, case in CASES.items():
        see(name, lambda d: run(w, d, case))
    if all_ or not red:
        for name, case in PROGRAMS.items():
            see(name, lambda d: run_program(text, d, *case))
        see('a key at every step', lambda d: steps(w, d, 1 if all_ else 3))
    see("the Mac's tools", lambda d: tools(w))         # the last, for it puts others in their place
    return red


FAULTS['the write is not looked at before the dialog'] = ("    kept_from_it()\n    same(mac, disk, first)\n", "    kept_from_it()\n")
FAULTS['what is said waits for the end'] = ("    os.write(to, (what + '\\n').encode())\n", "    print(what)\n")
FAULTS['what nobody took is tried once more'] = ("    os.write(to, (what + '\\n').encode())\n", "    print(what, flush=True, file=[0, sys.stdout, sys.stderr][to])\n")
FAULTS['a word that nobody hears is the status'] = ("    except OSError:\n        pass\n    sys.exit(status)\n", "    except ZeroDivisionError:\n        pass\n    sys.exit(status)\n")
FAULTS['what could not be said has the status of a card in part'] = ("before: {e}', 3)\n", "before: {e}')\n")
FAULTS['no record is no matter'] = ("        raise No('there is no record')\n", "        pass\n")


def planted(name):
    if not name:
        return judge(SOURCE, False)
    a, b, *more = FAULTS[name]
    if b is None:                       # the Mac's number is not looked at
        return judge(SOURCE.replace("    return {k: whole[0][k] for k in ('id', 'major', 'minor', 'size')}, ", "    return {k: whole[0][k] for k in ('major', 'minor', 'size')}, "), False)
    text = SOURCE.replace(a, b)
    return judge(text.replace(*more) if more else text, False)


if sys.argv[1:2] == ['--program']:
    program(pathlib.Path(sys.argv[2]))
    sys.exit()
red = judge(SOURCE)
for name, fault in FAULTS.items():
    for a in fault[::2] if fault[1] is not None else ():
        if SOURCE.count(a) != 1:
            red.append(f'the fault "{name}" fits {SOURCE.count(a)} places')
print('\n'.join(red) or f'PASS: {len(CASES) + len(PROGRAMS) + len(GUARDS) + len(DIALOGS) + 3} cases')
if '--mutants' in sys.argv and not red:
    with multiprocessing.get_context('fork').Pool(n := int(os.environ.get('LANES', 3))) as lanes:
        # The first of them is none: what is red there is red with any fault, and then not one of them was seen (round 72). And so many more at the end, for what the faults themselves may have used up (round 73).
        names = ['', *FAULTS, *[''] * n]
        for name, r in zip(names, lanes.imap(planted, names)):
            if not name:
                print(f'nothing planted: {len(r)} red', *r, sep='\n  ')
                red += r
                continue
            print(f'{"seen  " if r else "MISSED"} {name}: {len(r)} red' + (f', {r[0]}' if r else ''))
            red += [] if r else [name]
        print(f'{len(FAULTS)} faults' if not red else 'NOT ALL SEEN')
sys.exit(bool(red))
