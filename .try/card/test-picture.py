#!/usr/bin/env python3
"""picture.py over cards of 24 MiB that are made here, in memory: whole starts, starts that ended among the writes, and what must not pass for one. Each judgement is held against tools/board-write-card.py's over the two images themselves.
--mutants takes each check out once. No disk is opened."""
import functools, hashlib, json, multiprocessing, os, pathlib, subprocess, sys, tempfile, types

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.dont_write_bytecode = True
import plan  # noqa: E402

SOURCE, W, MIB = (HERE / 'picture.py').read_text(), plan.writer, 1 << 20
SIZE, POOL = 24 * MIB, 4 * MIB + 3 * 512
N = (SIZE - POOL) // 512
NEW, SALT = 0xfedcba9876543210, 0x0123456789abcdef
LINE = b'new=%016x salt=%016x 2=8200 3=%d\n' % (NEW, SALT, N)
W.states = functools.cache(W.states)
LIST = W.writes(NEW, N)


def load(text):
    m = types.ModuleType('picture')
    m.__file__ = str(HERE / 'picture.py')
    exec(compile(text, 'picture.py', 'exec'), m.__dict__)
    m.text = text
    return m


@functools.cache
def fresh():
    b = bytearray(hashlib.shake_128(b'a card').digest(SIZE))
    for s in W.prepared(NEW, N):
        b[POOL + s * 512:POOL + (s + 1) * 512] = W.reads.sector(SALT, 3, s)
    return bytes(b)


def ended(b, k, n=0):
    """The card behind k writes and n bytes of the next one."""
    b = bytearray(b)
    for i, (at, length) in enumerate(LIST[:k + 1]):
        length = length if i < k else n
        for s in W.covered(at, length, 0, N) if length else ():
            p = POOL + s * 512
            b[p:p + 512] = W.laid(bytes(b[p:p + 512]), NEW, s, i, at, length)
    return b


def heard(d, f):
    """What it answers, and what it says to the two descriptors."""
    keep = [os.dup(n) for n in (1, 2)]
    with open(d / 'out', 'w+b') as o, open(d / 'err', 'w+b') as e:
        try:
            os.dup2(o.fileno(), 1)
            os.dup2(e.fileno(), 2)
            status = f()
        except SystemExit as e_:
            status = f'an exit with {e_.code!r}'
        finally:
            for n, was in zip((1, 2), keep):
                os.dup2(was, n)
                os.close(was)
    return status, (d / 'out').read_text(), (d / 'err').read_text()


def unheard(text, args):
    """The program's status where nobody reads what it says."""
    gone, closed = os.pipe()
    os.close(gone)
    try:
        return subprocess.run([sys.executable, '-B', '-c', 'import sys; text, at, *sys.argv[1:] = sys.argv[1:]; exec(compile(text, at, "exec"), {"__name__": "__main__", "__file__": at})', text, str(HERE / 'picture.py'), *map(str, args)],
                              stdin=subprocess.DEVNULL, stdout=closed, stderr=closed, timeout=40).returncode
    finally:
        os.close(closed)


def judge(m, d):
    red = []

    def see(name, ok):
        if not ok:
            red.append(name)

    def refused(name, says, f):
        try:
            f()
        except (ValueError, OSError) as e:
            see(f'{name}: it says {type(e).__name__} {e}', says in str(e))
        else:
            red.append(f'{name}: taken')

    def shot(name, b, **k):
        m.take(lambda n, at: bytes(b[at:at + n]), len(b), k.get('line', LINE), k.get('pool', POOL), d / name, k.get('role', 'after'), *k.get('look', ()))
        return m.Picture(d / name)
    before = shot('before', fresh(), role='before')
    touched = sorted({(POOL + s * 512) // 65536 for s in W.states(SALT, NEW, N)})
    see('its digests are those of the card', (d / 'before/digests').read_bytes() == b''.join(hashlib.sha256(fresh()[i:i + 65536]).digest() for i in range(0, SIZE, 65536)))
    see('what is kept is what the writes touch, whole', (d / 'before/kept').read_bytes() == b''.join(fresh()[p * 65536:(p + 1) * 65536] for p in touched) and before.pieces == touched and len(touched) < SIZE // 65536)
    see('nobody else reads it', (d / 'before').stat().st_mode & 0o77 == 0)
    full, last = ended(fresh(), len(LIST)), len(LIST) - 1

    def with_(b, at, x):
        b = bytearray(b)
        b[at:at + len(x)] = x
        return b
    untouched = next(p for p in range(80, SIZE // 65536) if p not in touched) * 65536
    beside = next(s for s in range(9, N) if s not in W.states(SALT, NEW, N) and (POOL + s * 512) // 65536 in touched) * 512 + POOL
    other = bytes(8)
    cases = {
        'all of it': (full, None, True),
        'nothing': (fresh(), None, False), 'nothing, and nothing was asked for': (fresh(), (0, 0, 0), True),
        'two, and a half of the third': (ended(fresh(), 2, 299_520), (2, 262144, 131072), True), 'the same, held to less': (ended(fresh(), 2, 299_520), (2, 0, 131072), False), 'the same, held to more': (ended(fresh(), 2, 299_520), (2, 393216, 131072), False),
        'an end that has cut a sector in two': (ended(fresh(), 2, 300_000), (2, 262144, 131072), False),
        'an end within a sector': (ended(fresh(), last, 131072), (last, 131072, 0), True), 'the same, and it was asked for more': (ended(fresh(), last, 131072), (last, 131072, 68928), True), 'the same, and the whole was answered': (ended(fresh(), last, 131072), (last + 1, 0, 0), False),
        'all of it, and the table': (with_(full, 3, other), None, False), 'all of it, and one in the firmware\'s partition': (with_(full, MIB + 5, other), None, False), 'all of it, and one where no write goes': (with_(full, untouched + 77, other), None, False),
        'all of it, and one beside a write': (with_(full, beside, other), None, False), 'an early end, and one beside a write': (with_(ended(fresh(), 2), beside, other), (2, 0, 0), False), 'an early end, and one where no write goes': (with_(ended(fresh(), 2), untouched, other), (2, 0, 0), False),
        'all of it but one sector': (with_(full, POOL + 2060 * 512, fresh()[POOL + 2060 * 512:][:512]), None, False),
    }
    for i, (name, (b, far, right)) in enumerate(cases.items()):
        good, said = m.judge(before, shot(f'c{i}', b), far)
        b = bytes(b)
        good2, said2 = W.judge(lambda at, n: b[at:at + n], SIZE, POOL, LINE, lambda at, n, got: fresh()[at:at + n] == got, far)
        see(f'{name}: {good}, {said[:3]}', (good, said) == (right, said2) and good2 == right and said)
        if i < 5 or red:
            args = [str(x) for x in (d / 'before', d / f'c{i}', *(far or ()))]
            status, out, err = heard(d, lambda: m.main(args))
            see(f'{name}: the program', (status, out.splitlines(), err) == (0 if right else 1, [*said, W.verdict(right, far)], ''))
    # Where there is no judgement the status is a third one, and nothing is said of the card.
    for name, args, says in (('two in the wrong order', ('c0', 'before'), 'NO JUDGEMENT: ValueError: one from before'), ('one that is not there', ('before', 'nowhere'), 'NO JUDGEMENT: FileNotFoundError'), ('numbers that no start ends at', ('before', 'c0', 0, 0, 1 << 30), 'NO JUDGEMENT: ValueError'),
                             ('two numbers', ('before', 'c0', 1, 2), 'picture.py BEFORE AFTER')):
        status, out, err = heard(d, lambda: m.main([str(d / x) if type(x) is str else str(x) for x in args]))
        see(f'{name}: {status}, {out!r}, {err!r}', status == 2 and not out and err.startswith(says))
    # The same where nobody reads it: a good card, a bad one, no judgement, and the wrong words.
    got = [unheard(m.text, a) for a in ((d / 'before', d / 'c0'), (d / 'before', d / 'c1'), (d / 'c0', d / 'before'), ())]
    see(f'nobody reads, and the statuses are {got}', got == [0, 1, 2, 2])
    # What is no picture of the card.
    refused('a card that cannot be read to its end', 'cannot be read at', lambda: m.take(lambda n, at: fresh()[at:at + n][:-1 if at else n], SIZE, LINE, POOL, d / 'x', 'after'))
    see('nothing is left of it', not [p.name for p in d.iterdir() if p.name.startswith('x')])

    def stop(at, b):
        see('it looks at what is there', bytes(b) == fresh()[at:at + MIB])
        if at == 5 * MIB:
            raise ValueError('mounted')
    refused('an end within it', 'mounted', lambda: shot('x', fresh(), look=(stop,)))
    see('nothing is left of that either', not [p.name for p in d.iterdir() if p.name.startswith('x')])
    refused('one that is there', 'is there', lambda: shot('before', full))
    see('and it stays', m.Picture(d / 'before').digests == before.digests)
    (d / 'y.part').mkdir()
    (d / 'y.part/x').touch()
    refused('a part of somebody\'s', 'exists', lambda: shot('y', full))
    see('and that stays too', (d / 'y.part/x').exists())

    def meanwhile(at, b):
        (d / 'z').mkdir(exist_ok=True)
    refused('one that comes to be meanwhile', 'meanwhile', lambda: shot('z', fresh(), look=(meanwhile,)))
    refused('the line of another card', 'another card', lambda: shot('x', fresh(), pool=POOL + 512))
    refused('the line of a card that is read', 'no line', lambda: shot('x', fresh(), line=LINE[21:]))
    refused('two starts', 'of two starts', lambda: m.judge(before, shot('n', full, line=LINE.replace(b'new=fe', b'new=ff'))))

    refused('one from before the start alone', 'in this order', lambda: m.judge(before, before))
    behind = shot('full', full)
    refused('one from behind the start alone', 'in this order', lambda: m.judge(behind, behind))
    refused('the two in the other order', 'in this order', lambda: m.judge(behind, before))
    refused('one that says neither', 'and not between', lambda: shot('x', fresh(), role='between'))
    behind.role = 'before'
    refused('one from behind that says it is from before', 'not what this card was made with', lambda: m.judge(behind, m.Picture(d / 'full')))
    keep = m.keep
    for name, why in (('v', OSError(5, 'no disk')), ('w', KeyboardInterrupt())):
        def not_the_folder(p):
            if p == d:
                raise why
            keep(p)
        m.keep = not_the_folder
        try:
            but = m.take(lambda n, at: bytes(full[at:at + n]), SIZE, LINE, POOL, d / name, 'after')
        except KeyboardInterrupt:
            but = 'a key ends it'
        m.keep = keep
        see(f'its folder cannot be kept: {but}', f'could still take it away: {type(why).__name__}' in str(but) and m.Picture(d / name).digests == behind.digests)
    see('nothing to say of one that is kept', m.take(lambda n, at: bytes(full[at:at + n]), SIZE, LINE, POOL, d / 'u', 'after') is None)

    def spoilt(name, says, f):
        for n in ('digests', 'kept', 'picture.json'):
            (d / 's').mkdir(exist_ok=True)
            (d / 's' / n).write_bytes((d / 'before' / n).read_bytes())
        f(d / 's')
        refused(name, says, lambda: m.Picture(d / 's'))

    def bit(name, at):
        def f(s):
            b = bytearray((s / name).read_bytes())
            b[at] ^= 1
            (s / name).write_bytes(b)
        return f

    def again(change):
        """Another content, and the digests of the files are right again."""
        def f(s):
            said = json.loads((s / 'picture.json').read_text())
            change(s, said)
            said['files'] = {n: hashlib.sha256((s / n).read_bytes()).hexdigest() for n in ('digests', 'kept')}
            (s / 'picture.json').write_text(json.dumps(said))
        return f
    spoilt('a digest that is another one', 'not whole', bit('digests', 40))
    spoilt('a kept byte that is another one', 'not whole', bit('kept', 70000))
    spoilt('a piece less in its list', 'not whole', again(lambda s, said: said['pieces'].pop()))
    spoilt('a kept byte that is another one, and nobody could tell by the file', 'two kinds of bytes', again(lambda s, said: bit('kept', 70000)(s)))
    spoilt('a digest too few', 'of another size', again(lambda s, said: (s / 'digests').write_bytes((s / 'digests').read_bytes()[:-32])))
    spoilt('a kept piece too many', 'of another size', again(lambda s, said: (s / 'kept').write_bytes((s / 'kept').read_bytes() + bytes(65536))))
    refused('a part of a piece that is not kept', 'not kept', lambda: before.at(untouched, 512))
    refused('a piece that is not kept, and not from its beginning', 'not kept', lambda: before.at(untouched + 512, 65536))
    refused('more than a piece', 'not within', lambda: before.at(touched[0] * 65536 + 512, 65536))
    return red


FAULTS = {
    'each half of a MiB is one piece': ("for i in range(0, len(b), PIECE):", "for i in range(0, len(b), PIECE * 8):"),
    'the pieces are not kept': ("if (at + i) // PIECE in whole:", "if False:"),
    'the pieces beside them are kept': ("if (at + i) // PIECE in whole:", "if (at + i) // PIECE + 1 in whole:"),
    'a short read is one': ("                if len(b) != min(MIB, size - at):\n", "                if False:\n"),
    'nobody looks': ("                look(at, b)\n", ""),
    'what is left of it stays': ("        shutil.rmtree(part, ignore_errors=True)\n        raise\n", "        raise\n"),
    'over what is there': ("    if os.path.lexists(to):\n        raise ValueError(f'{to} is there')\n", ""),
    'over what comes to be': ("        if os.path.lexists(to):\n            raise ValueError(f'{to} came", "        if False:\n            raise ValueError(f'{to} came"),
    'everybody may read it': ("os.mkdir(part, 0o700)", "os.mkdir(part, 0o755)"),
    'any card': ("    if pool_at + n * SECTOR != size or pool_at % SECTOR or size % PIECE:\n", "    if False:\n"),
    'any files': (" or said['files'] != {'digests': sha(self.digests), 'kept': sha(self.kept)}:", ":"),
    'any pieces': ("if self.pieces != pieces(self.line, self.pool, self.size) or said", "if said"),
    'any sizes': ("        if len(self.digests) != self.size // PIECE * LONG or len(self.kept) != len(self.pieces) * PIECE:\n", "        if False:\n"),
    'two kinds of bytes': ("            if hashlib.sha256(self.kept[i * PIECE:(i + 1) * PIECE]).digest() != self.digest(p):\n", "            if False:\n"),
    'a part of a piece has the digest of the whole': ("        if i or n != PIECE:\n", "        if False:\n"),
    'from another piece\'s beginning': ("        if i or n != PIECE:\n", "        if n != PIECE:\n"),
    'beyond a piece': ("            if not 0 < n <= PIECE - i:\n", "            if False:\n"),
    'two starts are one': ("    if (before.size, before.line, before.pool) != (after.size, after.line, after.pool):\n", "    if False:\n"),
    'any two pictures': ("    if (before.role, after.role) != ROLES:\n", "    if False:\n"),
    'one from behind says nothing of itself': ("    if (before.role, after.role) != ROLES:\n", "    if before.role != 'before':\n"),
    'it may say anything of itself': ("    if role not in ROLES:\n", "    if False:\n"),
    'a folder that cannot be kept is no picture': ("        return f'a power cut could still take it away: {type(e).__name__}: {e}'\n", "        raise\n"),
    'a key as its folder is kept loses it': ("    except BaseException as e:           # it has its name", "    except OSError as e:           # it has its name"),
    'nobody hears that it is not kept': ("        return f'a power cut could still take it away: {type(e).__name__}: {e}'\n", "        pass\n"),
    'nothing changes': ("lambda at, n, got: before.at(at, n) == got, far)", "lambda at, n, got: True, far)"),
    'how far it was is not told': ("before.at(at, n) == got, far)", "before.at(at, n) == got, None)"),
    'the program takes no numbers': ("    far = tuple(map(int, a[2:])) or None\n", "    far = None\n"),
    'no judgement is a bad card': ("{e}', 2)\n        return 2\n", "{e}', 2)\n        return 1\n"),
    'whoever does not listen changes the status': ("say = writer.say  ", "say = lambda what, to=1: print(what, file=[0, sys.stdout, sys.stderr][to])  "),
    'who asks wrongly has a bad card': ("        say(__doc__, 2)\n        return 2\n", "        sys.exit(__doc__)\n"),
    'the program is content': ("    return 0 if good else 1\n", "    return 0\n"),
}


def looked(text):
    with tempfile.TemporaryDirectory() as d:
        try:
            return judge(load(text), pathlib.Path(d))
        except Exception as e:
            return [f'{type(e).__name__}: {e}']


def planted(name): return looked(SOURCE.replace(*FAULTS[name]) if name else SOURCE)


if __name__ == '__main__':
    red = looked(SOURCE) + [f'the fault "{k}" fits {SOURCE.count(a)} places' for k, (a, _) in FAULTS.items() if SOURCE.count(a) != 1]
    print('\n'.join(red) or 'PASS')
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
