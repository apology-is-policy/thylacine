#!/usr/bin/env python3
"""plan.py over a FAT32 that is made here, in memory, with an archive of any kind in it. The runs are held against what tools/board-read-card.py itself writes, call by call.
--mutants takes each check out once. No disk is opened or attached."""
import functools, hashlib, io, json, mmap, multiprocessing, os, pathlib, struct, sys, tempfile, types

HERE = pathlib.Path(__file__).resolve().parent
TREE = pathlib.Path(os.environ.get('THYLA_TREE') or pathlib.Path.home() / 'projects/thylacine-leda')
sys.path[:0] = [str(HERE), str(TREE / 'tools')]
sys.dont_write_bytecode = True
import layout, mkcpio  # noqa: E402

SOURCE = (HERE / 'plan.py').read_text()
SALT, MEMO = 0x0123456789abcdef, {}
LINE = b'salt=0123456789abcdef 2=196605 3=123488256\n'
P, RESERVED, FAT = layout.FIRST * 512, 32, 1022
DATA = P + (RESERVED + 2 * FAT) * 512


def load(text, quick=False):
    """`quick`, for the planted faults: a digest of both ends where it is of half a GiB. Nothing here changes a byte that lies between."""
    m = types.ModuleType('plan')
    m.__file__ = str(HERE / 'plan.py')
    exec(compile(text, 'plan.py', 'exec'), m.__dict__)
    m.maker.sector = MEMO.setdefault('sector', functools.cache(m.maker.sector))         # 4,346 times the same for each look
    m.maker.sectors = MEMO.setdefault('sectors', functools.cache(m.maker.sectors))
    if quick:
        m.sha = quickly
    return m


def quickly(b): return hashlib.sha256(b if len(b) < 9 << 20 else b[:4 << 20] + b[-4 << 20:]).hexdigest()


def archive(*members, end=True):
    a = io.BytesIO()
    mkcpio.emit_entry(a, 'bin', b'', 0o040555)
    mkcpio.emit_entry(a, 'bin/joey', b'board-read.card is not here', 0o100555)
    for name, data, mode in members:
        mkcpio.emit_entry(a, name, data, mode)
    if end:
        mkcpio.emit_trailer(a)
    return a.getvalue()


def says_long(a, name, n):
    """The archive, and the head of this member says that it has n bytes."""
    at = a.index(b'0' * 8 + name + b'\0') + 8 - 110
    assert a[at:at + 6] == b'070701'
    return a[:at + 54] + b'%08x' % n + a[at + 62:]


def card(line=LINE, name='board-read.card', mode=0o100444): return name, line, mode


def fat32(files, rows):
    """A front with these files at the top: (name, short name, bytes). Pages that nobody writes on cost nothing."""
    m = mmap.mmap(-1, layout.FRONT)
    m[:512] = layout.table(rows)
    for at, v, n in ((11, 512, 2), (13, 8, 1), (14, RESERVED, 2), (16, 2, 1), (28, layout.FIRST, 4), (32, layout.COUNT, 4), (36, FAT, 4), (44, 2, 4), (48, 1, 2), (50, 6, 2), (510, 0xaa55, 2)):
        m[P + at:P + at + n] = v.to_bytes(n, 'little')
    m[P + 82:P + 90] = b'FAT32   '
    m[P], m[P + 1], m[P + 2], m[P + 21] = 0xeb, 0x58, 0x90, 0xf8
    m[P + 6 * 512:P + 7 * 512] = m[P:P + 512]
    for at, v in ((0, b'RRaA'), (484, b'rrAa'), (508, b'\0\0\x55\xaa')):
        m[P + 512 + at:P + 512 + at + 4] = v
    chain, root, free = {0: 0x0ffffff8, 1: 0xffffffff, 2: 0x0fffffff}, [struct.pack('<11sB20x', b'THYLACINE  ', 8)], 3
    for name, short, b in files:
        mark = 0
        for c in short:
            mark = (mark >> 1 | (mark & 1) << 7) + c & 0xff
        text = (name + '\0' * bool(len(name) % 13)).encode('utf-16-le')
        cut = [text[i:i + 26].ljust(26, b'\xff') for i in range(0, len(text), 26)]
        root += [struct.pack('<B10sBBB12sH4s', n | 0x40 * (n == len(cut)), c[:10], 15, 0, mark, c[10:22], 0, c[22:]) for n, c in reversed([*enumerate(cut, 1)])]
        many = -(-len(b) // 4096)
        root.append(struct.pack('<11sB8xH4xHI', short, 16 if b is FOLDER else 32, 0, free if many else 0, 0 if b is FOLDER else len(b)))
        m[DATA + (free - 2) * 4096:DATA + (free - 2) * 4096 + len(b)] = b
        for i in range(many):
            chain[free + i] = 0x0fffffff if i == many - 1 else free + i + 1
        free += many
    m[DATA:DATA + 4096] = b''.join(root).ljust(4096, b'\0')
    for table in (P + RESERVED * 512, P + (RESERVED + FAT) * 512):
        for c, v in chain.items():
            struct.pack_into('<I', m, table + 4 * c, v)
    assert layout.why_not(m, rows) is None
    return m


FOLDER = struct.pack('<11sB8xH4xHI', b'.          ', 16, 0, 3, 0) + struct.pack('<11sB20x', b'..         ', 16)
def front(a, rows=layout.THREE, name='diagnostic.cpio'):
    return fat32([(name, b'DIAGNO~1CPI', a), ('thylacine.bin', b'THYLAC~1BIN', b'kernel' * 1000)], rows)


class Sink:
    """A card that keeps what is written on it, call by call."""
    def __init__(self): self.at, self.there, self.size = 0, {}, None
    def truncate(self, n): self.size = n
    def seek(self, n): self.at = n
    def write(self, b):
        self.there[self.at] = bytes(b)
        self.at += len(b)
    def flush(self): pass
    def fileno(self): return NOWHERE


NOWHERE = os.open(os.devnull, os.O_RDONLY)
WRONG = {                                 # name: (the archive, the table, what it says)
    'a card in the archive, and the table of a start from RAM': (archive(card()), layout.ONE, 'of one start'),
    'no card in the archive, and three partitions': (archive(), layout.THREE, 'of one start'),
    'two cards in the archive': (archive(card(), card()), layout.THREE, 'has two'),
    'two cards in the archive, one with another salt': (archive(card(), card(b'salt=0123456789abcdee 2=196605 3=123488256\n')), layout.THREE, 'has two'),
    'its card by another way': (archive(card(name='./board-read.card')), layout.THREE, 'is none'),
    'its card by another way, beside the right one': (archive(card(), card(name='/board-read.card')), layout.THREE, 'is none'),
    'its card is a folder': (archive(card(b'', mode=0o040555)), layout.THREE, 'is none'),
    'its card may be written': (archive(card(mode=0o100644)), layout.THREE, 'is none'),
    'a sector less in partition 2': (archive(card(b'salt=0123456789abcdef 2=196604 3=123488256\n')), layout.THREE, 'not this card'),
    'a sector more in partition 3': (archive(card(b'salt=0123456789abcdef 2=196605 3=123488257\n')), layout.THREE, 'not this card'),
    'the two sizes the other way round': (archive(card(b'salt=0123456789abcdef 2=123488256 3=196605\n')), layout.THREE, 'not this card'),
    'a salt in capitals': (archive(card(b'salt=0123456789ABCDEF 2=196605 3=123488256\n')), layout.THREE, 'not this card'),
    'a salt that is short': (archive(card(b'salt=123456789abcdef 2=196605 3=123488256\n')), layout.THREE, 'not this card'),
    'a second line': (archive(card(LINE + LINE)), layout.THREE, 'not this card'),
    'no end of the line': (archive(card(LINE[:-1])), layout.THREE, 'not this card'),
    'nothing in it': (archive(card(b'')), layout.THREE, 'not this card'),
    'an archive without an end': (archive(card(), end=False), layout.THREE, 'no member at'),
    'an archive that is cut': (archive(card())[:-200], layout.THREE, 'no member at'),
    'a member that is longer than the archive': (says_long(archive(('x', b'', 0o100444), card()), b'x', 0xffff), layout.THREE, 'within a member'),
    'an end that has a length': (says_long(archive(card()), b'TRAILER!!!', 0xffff), layout.THREE, 'within a member'),
    'a name without an end': (archive(('x', b'', 0o100444), card()).replace(b'00000000x\0', b'00000000xy'), layout.THREE, 'within a member'),
    'an archive of nothing': (b'', layout.THREE, 'no member at 0'),
    'an archive that is something else': (b'\x1f\x8b' * 100, layout.THREE, 'no member at 0'),
    'an archive that is a folder': (FOLDER, layout.THREE, 'there is no diagnostic.cpio'),
}


def judge(m, all_=True):
    """`all_`: the files too where something is red already. They are half a GiB each."""
    red = []

    def see(name, ok):
        if not ok:
            red.append(name)

    def refused(name, says, f):
        try:
            f()
        except ValueError as e:
            see(f'{name}: it says {e}', says in str(e))
        except Exception as e:
            red.append(f'{name}: {type(e).__name__}: {e}')
        else:
            red.append(f'{name}: taken')

    # What it is right for: the salt with which Astra counted (Yap 2103).
    good, plain = front(archive(card())), front(archive(), layout.ONE)
    plan, runs = m.derive(good)
    sectors = {at + i: b[i:i + 512] for at, b in runs[1:] for i in range(0, len(b), 512)}
    see(f'{len(sectors)} sectors in {len(runs) - 1} runs', (len(sectors), len(runs) - 1, sum(len(b) for _, b in runs[1:])) == (4346, 169, 4346 * 512))
    see('they are in order, and none meets the next', all(a + len(b) < c for (a, b), (c, _) in zip(runs[1:], runs[2:])) and runs[1][0] == layout.FRONT and runs[-1][0] + len(runs[-1][1]) == layout.SIZE)
    see('eight in the last MiB, and none between the two partitions', sum(at >= layout.SIZE - (1 << 20) for at in sectors) == 8 and not any((1050624 + 196605) * 512 <= at < 1247232 * 512 for at in sectors))
    sink = Sink()
    with tempfile.TemporaryDirectory() as t:
        t = pathlib.Path(t)
        def fill(f, *a): return m_fill(sink, *a)
        m_fill, m.maker.fill = m.maker.fill, fill
        try:
            (t / 'boot').write_bytes(b'x')
            line = m.maker.make(t / 'c', t / 'w', SALT, layout.SIZE >> 20, t / 'boot', 512, 96)
        finally:
            m.maker.fill = m_fill
    see('the line of the maker', line.encode() == LINE)
    see('the table of the maker', sink.there.pop(0) == layout.table(layout.THREE) == bytes(good[:512]))
    see('the first partition of the maker', sink.there.pop(P) == b'x' and sink.size == layout.SIZE)
    see('every sector that the maker writes, and no other', sink.there == sectors)
    see('the maker is the tree\'s', m.MAKER.read_bytes() == (TREE / 'tools/board-read-card.py').read_bytes())
    see('what the plan says', plan == {'card': layout.SIZE, 'partitions': layout.THREE, 'reader': LINE.decode(), 'maker': hashlib.sha256((TREE / 'tools/board-read-card.py').read_bytes()).hexdigest(),
                                       'files': {'diagnostic.cpio': hashlib.sha256(archive(card())).hexdigest(), 'thylacine.bin': hashlib.sha256(b'kernel' * 1000).hexdigest()},
                                       'runs': [[at, len(b), m.sha(b)] for at, b in runs]} | {'runs': plan['runs']} and [list(r) for r in plan['runs']] == [[at, len(b), m.sha(b)] for at, b in runs])
    alone, runs1 = m.derive(plain)
    see('a start from RAM', alone['reader'] is None and len(alone['partitions']) == 1 and [(at, len(b)) for at, b in runs1] == [(0, layout.FRONT)] and [r[:2] for r in map(list, alone['runs'])] == [[0, layout.FRONT]])
    for name, (a, rows, says) in WRONG.items():
        refused(name, says, lambda: m.derive(front(a, rows)))
    refused('no archive', 'there is no diagnostic.cpio', lambda: m.derive(front(archive(card()), name='diagnostic2.cpio')))
    good[600] ^= 1
    refused('something behind the table', 'between the table', lambda: m.derive(good))
    good[600] ^= 1
    good[446] ^= 0x80
    refused('a table that is neither', 'another one', lambda: m.derive(good))
    good[446] ^= 0x80

    if red and not all_:
        return red
    # The files.
    with tempfile.TemporaryDirectory() as t:
        t = pathlib.Path(t)

        def save(name, b):
            with open(t / name, 'xb') as f:
                f.write(b[:4 << 20])      # all that is not zero
                f.truncate(len(b))
        one = front(archive(card()), layout.ONE)
        save('image', one)
        digest, _ = m.make(t / 'image', t / 'out')
        see('an image with a card gets the other table', (t / 'out/card.img').read_bytes() == bytes(good) and (t / 'out/plan.json').read_bytes() == m.text(plan))
        see('its own digest', digest == hashlib.sha256((t / 'out/plan.json').read_bytes()).hexdigest())
        see('only its owner has it, and nobody writes on it', [oct(p.stat().st_mode & 0o777) for p in (t / 'out', t / 'out/card.img', t / 'out/plan.json')] == ['0o700', '0o400', '0o400'])
        see('it is loaded', m.load(t / 'out', digest) == (digest, [(at, bytes(b)) for at, b in runs]) and m.load(t / 'out')[0] == digest)
        refused('another plan than agreed', 'agreed', lambda: m.load(t / 'out', '0' * 64))
        said = (t / 'out/plan.json').read_bytes()
        (t / 'out/plan.json').chmod(0o600)
        for name, new in (('one place in the plan', said.replace(b'%d,' % runs[5][0], b'%d,' % (runs[5][0] + 512), 1)), ('one run less', m.text({**plan, 'runs': plan['runs'][:-1]})), ('a word more', m.text({**plan, 'x': 1})), ('another way to write it', json.dumps(plan).encode())):
            assert new != said
            (t / 'out/plan.json').write_bytes(new)
            refused(name, 'something else than card.img', lambda: m.load(t / 'out', hashlib.sha256(new).hexdigest()))
        (t / 'out/plan.json').write_bytes(said)
        (t / 'out/card.img').chmod(0o600)
        with open(t / 'out/card.img', 'r+b') as f:
            f.seek(layout.FRONT - 1)
            f.write(b'x')                 # in no file, and no place that the layout knows
        with open(t / 'short', 'xb') as f:
            f.truncate(layout.FRONT - 1)
        refused('an image that is short', 'has not', lambda: m.make(t / 'short', t / 'out2'))
        os.truncate(t / 'short', layout.FRONT + 1)
        refused('an image that is long', 'has not', lambda: m.make(t / 'short', t / 'out2'))
        (t / 'short').unlink()
        refused('one byte of the image', 'something else than card.img', lambda: m.load(t / 'out', digest))
        refused('an image that has the table already', 'another one', lambda: m.make(t / 'out/card.img', t / 'out2'))
        refused('a folder that is there', 'is there', lambda: m.make(t / 'image', t / 'out'))
        see('nothing is left of it', sorted(p.name for p in t.iterdir()) == ['image', 'out'])
        (t / 'out3.part').mkdir()
        (t / 'out3.part/x').write_bytes(b'somebody\'s')
        try:
            m.make(t / 'image', t / 'out3')
            red.append('over a part that is there')
        except FileExistsError:
            see('a part that is there stays', (t / 'out3.part/x').exists())
    return red


FAULTS = {
    'any table': ("    if why := layout.why_not(front, rows):\n", "    if False:\n"),
    'the table and the archive of two starts': ("    if (line is None) != (rows == layout.ONE):", "    if False:"),
    'any sizes': (" or [int(said[2]), int(said[3])] != [count for _, _, count in rows[1:]]:", ":"),
    'any line': (r"rb'salt=([0-9a-f]{16}) 2=(\d+) 3=(\d+)\n', line)", r"rb'salt=([0-9a-f]{16}) 2=(\d+) 3=(\d+)[\s\S]*', line)"),
    'a salt in capitals': ("([0-9a-f]{16})", "([0-9a-fA-F]{16})"),
    'the last of two cards': ("    if len(lines) > 1:", "    if False:"),
    'any name of it': ("            if name != b'board-read.card\\0' or mode != 0o100444:", "            if mode != 0o100444:"),
    'any mode of it': (" or mode != 0o100444:", ":"),
    'other names of it are passed over': ("name.strip(b'./\\0') == b'board-read.card'", "name == b'board-read.card\\0'"),
    'an archive that is no archive': ("        if not re.fullmatch(rb'070701[0-9a-fA-F]{104}', head):\n            raise ValueError(f'the archive has no member at {at}')\n", "        if not re.fullmatch(rb'070701[0-9a-fA-F]{104}', head):\n            break\n"),
    'a member that goes on behind the end': ("        if at > len(archive) or name", "        if name"),
    'an archive that is not there': ("    if type(archive) is not bytes:", "    if archive is None:"),
    'runs over a gap': ("                if n - 1 != last:", "                if not here:"),
    'each sector a run': ("                if n - 1 != last:", "                if True:"),
    'sectors from the beginning of the card': ("here.append((first + n, []))", "here.append((n, []))"),
    'the parts in another order': ("enumerate(rows[1:], 2)", "enumerate(rows[1:], 1)"),
    'any plan': ("    if want is not None and sha(said) != want:", "    if False:"),
    'the plan is not made anew': ("    if text(plan) != said:", "    if False:"),
    'the front is not in it': ("for at, b in runs]}, runs", "for at, b in runs[1:]]}, runs"),
    'the table stays': ("        front[:SECTOR] = layout.table(layout.THREE)\n", "        pass\n"),
    'any image': ("    if why := layout.why_not(front):\n", "    if False:\n"),
    'an image of any length': (" or f.read(1):", ":"),
    'a member may have a name without an end': (" or name[-1:] != b'\\0':", ":"),
    'over what is there': ("        if os.path.lexists(out):", "        if False:"),
    'a part is left': ("        shutil.rmtree(part)\n", "        pass\n"),
    'everybody may read it': ("os.mkdir(part, 0o700)", "os.mkdir(part, 0o755)"),
    'it may be written': ("            (part / name).chmod(0o400)\n", ""),
}


def planted(name):
    try:
        return judge(load(SOURCE.replace(*FAULTS[name]), True), False)
    except Exception as e:
        return [f'{type(e).__name__}: {e}']


if __name__ == '__main__':
    red = judge(load(SOURCE)) + [f'the fault "{k}" fits {SOURCE.count(a)} places' for k, (a, _) in FAULTS.items() if SOURCE.count(a) != 1]
    print('\n'.join(red) or 'PASS')
    if '--mutants' in sys.argv and not red:
        with multiprocessing.get_context('fork').Pool(2) as lanes:
            for name, r in zip(FAULTS, lanes.imap(planted, FAULTS)):
                print(f'{"seen  " if r else "MISSED"} {name}: {len(r)} red' + (f', {r[0][:150]}' if r else ''))
                red += [] if r else [name]
        print(f'{len(FAULTS)} faults' if not red else 'NOT ALL SEEN')
    sys.exit(bool(red))
