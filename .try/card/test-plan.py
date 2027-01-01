#!/usr/bin/env python3
"""plan.py over a FAT32 that is made here, in memory, with an archive of any kind in it. The runs are held against what tools/board-read-card.py itself writes, call by call.
--mutants takes each check out once. No disk is opened or attached."""
import functools, hashlib, importlib.util, io, json, mmap, multiprocessing, os, pathlib, struct, sys, tempfile, types

HERE = pathlib.Path(__file__).resolve().parent
TREE = pathlib.Path(os.environ.get('THYLA_TREE') or pathlib.Path.home() / 'projects/thylacine-leda')
sys.path[:0] = [str(HERE), str(TREE / 'tools')]
sys.dont_write_bytecode = True
import layout, mkcpio  # noqa: E402

SOURCE = (HERE / 'plan.py').read_text()
SALT, MEMO = 0x0123456789abcdef, {}
LINE = b'salt=0123456789abcdef 2=196605 3=123488256\n'
WRITES = b'new=fedcba9876543210 ' + LINE  # of a start that writes
P, RESERVED, FAT = layout.FIRST * 512, 32, 1022
DATA = P + (RESERVED + 2 * FAT) * 512


def load(text, quick=False):
    """`quick`, for the planted faults: a digest of both ends where it is of half a GiB. Nothing here changes a byte that lies between."""
    m = types.ModuleType('plan')
    m.__file__ = str(HERE / 'plan.py')
    exec(compile(text, 'plan.py', 'exec'), m.__dict__)
    m.maker.sector = MEMO.setdefault('sector', functools.cache(m.maker.sector))         # 4,346 times the same for each look
    m.maker.sectors = MEMO.setdefault('sectors', functools.cache(m.maker.sectors))
    m.writer.states, m.writer.prepared = MEMO.setdefault('states', functools.cache(m.writer.states)), MEMO.setdefault('prepared', functools.cache(m.writer.prepared))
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


def member(name, data=b'', mode=0o100444):
    """One of any kind. `name` is what stands there, with its end."""
    head = b'070701' + b''.join(b'%08x' % v for v in (0, mode, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(name), 0))
    return (head + name).ljust((110 + len(name) + 3) & ~3, b'\0') + data.ljust((len(data) + 3) & ~3, b'\0')


def card(line=LINE, name='board-read.card', mode=0o100444): return name, line, mode
def writes(line=WRITES, name='board-write.card', mode=0o100444): return name, line, mode


def fat32(files, rows):
    """A front with these files at the top: (name, short name, bytes), or for a folder what is in it, in the same way. Pages that nobody writes on cost nothing."""
    m = mmap.mmap(-1, layout.FRONT)
    m[:512] = layout.table(rows)
    for at, v, n in ((11, 512, 2), (13, 8, 1), (14, RESERVED, 2), (16, 2, 1), (28, layout.FIRST, 4), (32, layout.COUNT, 4), (36, FAT, 4), (44, 2, 4), (48, 1, 2), (50, 6, 2), (510, 0xaa55, 2)):
        m[P + at:P + at + n] = v.to_bytes(n, 'little')
    m[P + 82:P + 90] = b'FAT32   '
    m[P], m[P + 1], m[P + 2], m[P + 21] = 0xeb, 0x58, 0x90, 0xf8
    m[P + 6 * 512:P + 7 * 512] = m[P:P + 512]
    later = []
    for at, v in ((0, b'RRaA'), (484, b'rrAa'), (508, b'\0\0\x55\xaa')):
        m[P + 512 + at:P + 512 + at + 4] = v
    chain, root, free = {0: 0x0ffffff8, 1: 0xffffffff, 2: 0x0fffffff}, [struct.pack('<11sB20x', b'THYLACINE  ', 8)], 3
    todo = [(root, 0, f) for f in files]
    while todo:
        to, up, (name, short, b) = todo.pop(0)
        if type(b) is list:              # its own entries come when all of them are known
            mine = [struct.pack('<11sB8xH4xHI', b'.          ', 16, 0, free, 0), struct.pack('<11sB8xH4xHI', b'..         ', 16, 0, up, 0)]
            todo += [(mine, free, f) for f in b]
            later.append((free, mine))
            b = FOLDER
        mark = 0
        for c in short:
            mark = (mark >> 1 | (mark & 1) << 7) + c & 0xff
        text = (name + '\0' * bool(len(name) % 13)).encode('utf-16-le')
        cut = [text[i:i + 26].ljust(26, b'\xff') for i in range(0, len(text), 26)]
        to += [struct.pack('<B10sBBB12sH4s', n | 0x40 * (n == len(cut)), c[:10], 15, 0, mark, c[10:22], 0, c[22:]) for n, c in reversed([*enumerate(cut, 1)])]
        many = -(-len(b) // 4096)
        to.append(struct.pack('<11sB8xH4xHI', short, 16 if b is FOLDER else 32, 0, free if many else 0, 0 if b is FOLDER else len(b)))
        m[DATA + (free - 2) * 4096:DATA + (free - 2) * 4096 + len(b)] = b
        for i in range(many):
            chain[free + i] = 0x0fffffff if i == many - 1 else free + i + 1
        free += many
    for c, entries in [(2, root), *later]:
        m[DATA + (c - 2) * 4096:DATA + (c - 1) * 4096] = b''.join(entries).ljust(4096, b'\0')
    for table in (P + RESERVED * 512, P + (RESERVED + FAT) * 512):
        for c, v in chain.items():
            struct.pack_into('<I', m, table + 4 * c, v)
    assert layout.why_not(m, rows) is None
    return m


FOLDER = struct.pack('<11sB8xH4xHI', b'.          ', 16, 0, 3, 0) + struct.pack('<11sB20x', b'..         ', 16)
def front(a, rows=layout.THREE, name='diagnostic.cpio'):
    return fat32([(name, b'DIAGNO~1CPI', a), ('thylacine.bin', b'THYLAC~1BIN', b'kernel' * 1000)], rows)


OVERLAY = ('disable-bt.dtbo', b'DISABL~1DTB', b'overlay')
REST = [('config.txt', b'CONFIG  TXT', b'config'), ('cmdline.txt', b'CMDLINE TXT', b'cmdline'), ('start4.elf', b'START4  ELF', b'elf'), ('fixup4.dat', b'FIXUP4  DAT', b'dat'), ('bcm2711-rpi-cm4.dtb', b'BCM271~1DTB', b'dtb')]
def boot(a, rows=layout.ONE, rest=REST, overlays=(OVERLAY,)):
    """The eight files of a card that starts, or what a case makes of them."""
    return fat32([('diagnostic.cpio', b'DIAGNO~1CPI', a), ('thylacine.bin', b'THYLAC~1BIN', b'kernel' * 1000), *rest, *([('overlays', b'OVERLAYS   ', list(overlays))] if overlays is not None else [])], rows)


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
    'a card that is read and one that is written': (archive(card(), writes()), layout.THREE, 'has two'),
    'a card that is written, and the table of a start from RAM': (archive(writes()), layout.ONE, 'of one start'),
    'a card that is written, by another way': (archive(writes(name='./board-write.card')), layout.THREE, 'board-write.card is none'),
    'a card that is written may be written': (archive(writes(mode=0o100644)), layout.THREE, 'board-write.card is none'),
    'a card that is written has the line of one that is read': (archive(writes(LINE)), layout.THREE, 'not this card'),
    'a card that is read has the line of one that is written': (archive(card(WRITES)), layout.THREE, 'not this card'),
    'a sector less in the partition that is written': (archive(writes(WRITES.replace(b'3=123488256', b'3=123488255'))), layout.THREE, 'not this card'),
    'old and new bytes of one salt': (archive(writes(b'new=0123456789abcdef ' + LINE)), layout.THREE, 'no card has this line'),
    'two writes that cannot be told apart': (archive(writes(b'new=00000000000000f0 salt=0000000000000001 2=196605 3=123488256\n')), layout.THREE, 'as it was before'),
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
    'an end with three bytes in it': (archive(card(), end=False) + member(b'TRAILER!!!\0', b'abc', 0), layout.THREE, 'the end of the archive'),
    'an end with a mode': (archive(card(), end=False) + member(b'TRAILER!!!\0'), layout.THREE, 'the end of the archive'),
    'a second archive behind it': (archive(card()) * 2, layout.THREE, 'the end of the archive'),
    'a word behind its end': (archive(card()) + bytes(4), layout.THREE, 'the end of the archive'),
    'a name with an end in it': (archive(card(), end=False) + member(b'x\0y\0') + archive()[-124:], layout.THREE, 'or a name does'),
    'a member without a name': (archive(card(), end=False) + member(b'') + archive()[-124:], layout.THREE, 'or a name does'),
    'a member with an empty name': (archive(card(), end=False) + member(b'\0') + archive()[-124:], layout.THREE, 'or a name does'),
    'a size with a zero in front': (archive(card(b'salt=0123456789abcdef 2=0196605 3=123488256\n')), layout.THREE, 'not this card'),
    'an archive of nothing': (b'', layout.THREE, 'no member at 0'),
    'an archive that is something else': (b'\x1f\x8b' * 100, layout.THREE, 'no member at 0'),
    'an archive that is a folder': (FOLDER, layout.THREE, 'there is no diagnostic.cpio'),
}


OTHERS = {                                # name: (the files beside the kernel and the archive, what is in overlays)
    'a ninth file': (REST + [('extra.txt', b'EXTRA   TXT', b'x')], (OVERLAY,)),
    'seven files': (REST[1:], (OVERLAY,)),
    'a second overlay': (REST, (OVERLAY, ('x', b'X          ', b'x'))),
    'no overlay in its folder': (REST, ()),
    'no folder': (REST, None),
    'the overlay at the top': (REST + [OVERLAY], ()),
    'an empty folder more': (REST + [('EXTRA', b'EXTRA      ', [])], (OVERLAY,)),
    'an empty folder more, in overlays': (REST, (OVERLAY, ('extra', b'EXTRA      ', []))),
    'a folder with the name of a file': (REST[1:] + [('config.txt', b'CONFIG  TXT', [])], (OVERLAY,)),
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
    s = importlib.util.spec_from_file_location('ci', HERE / 'card-image.py')
    ci = importlib.util.module_from_spec(s)
    s.loader.exec_module(ci)
    see('card-image.py makes the same eight', (m.FILES, {'overlays'}, m.STARTS) == (ci.FILES, ci.DIRS, {None: ci.PROFILE['query'][0], 'board-read.card': ci.PROFILE['read'][0], 'board-write.card': ci.PROFILE['write'][0]}))
    trees = {n: hashlib.sha256((TREE / 'tools' / n).read_bytes()).hexdigest() for n in ('board-read-card.py', 'board-write-card.py')}
    see('the makers are the tree\'s', trees == {n: hashlib.sha256((HERE / n).read_bytes()).hexdigest() for n in trees})
    see('what the plan says', plan == {'card': layout.SIZE, 'partitions': layout.THREE, 'program': 'board-read.card', 'line': LINE.decode(), 'makers': {'board-read-card.py': trees['board-read-card.py']},
                                       'files': {'diagnostic.cpio': hashlib.sha256(archive(card())).hexdigest(), 'thylacine.bin': hashlib.sha256(b'kernel' * 1000).hexdigest()},
                                       'runs': [[at, len(b), m.sha(b)] for at, b in runs]} | {'runs': plan['runs']} and [list(r) for r in plan['runs']] == [[at, len(b), m.sha(b)] for at, b in runs])
    alone, runs1 = m.derive(plain)
    # The start that writes: what the tree's own maker puts into partition 3, call by call, and nothing into the other.
    sink, m_fill = Sink(), m.writer.reads.fill
    with tempfile.TemporaryDirectory() as t:
        t = pathlib.Path(t)
        m.writer.reads.fill = lambda f, *a: m_fill(sink, *a)
        opened, m.writer.reads.make = m.writer.reads.make, lambda *a: opened(*a[:-1], lambda f, *b: a[-1](sink, *b))
        try:
            (t / 'boot').write_bytes(b'x')
            line = m.writer.make(t / 'c', t / 'w', SALT, 0xfedcba9876543210, layout.SIZE >> 20, t / 'boot', 512, 96)
        finally:
            m.writer.reads.fill, m.writer.reads.make = m_fill, opened
    pool = 1247232 * 512
    laid = {at: b for at, b in sink.there.items() if at >= pool and any(b)}
    plan2, runs2 = m.derive(front(archive(writes())))
    see('the line of the maker of a card that is written', line.encode() == WRITES == plan2['line'].encode() and plan2['program'] == 'board-write.card' and plan2['makers'] == trees)
    see(f'every sector that it has, {len(laid)}, and no other', len(laid) == 3559 and laid == {at + i: b[i:i + 512] for at, b in runs2[1:] for i in range(0, len(b), 512)})
    see('its runs are in order, and none meets the next', all(a + len(b) < c for (a, b), (c, _) in zip(runs2[1:], runs2[2:])) and runs2[-1][0] + len(runs2[-1][1]) == layout.SIZE and [list(r) for r in plan2['runs']] == [[at, len(b), m.sha(b)] for at, b in runs2])
    see('a start from RAM', alone['line'] is None and alone['program'] is None and alone['makers'] == {} and len(alone['partitions']) == 1 and [(at, len(b)) for at, b in runs1] == [(0, layout.FRONT)] and [r[:2] for r in map(list, alone['runs'])] == [[0, layout.FRONT]])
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
        save('image', boot(archive(card())))
        good = boot(archive(card()), layout.THREE)
        plan, runs = m.derive(good)
        eight = {'diagnostic.cpio': hashlib.sha256(archive(card())).hexdigest(), 'thylacine.bin': hashlib.sha256(b'kernel' * 1000).hexdigest(), **{n: hashlib.sha256(b).hexdigest() for n, _, b in REST}, 'overlays/disable-bt.dtbo': hashlib.sha256(b'overlay').hexdigest()}
        see('the eight files', plan['files'] == {**eight, 'overlays': 'a folder'} and len(eight) == 8)
        for name, r in (('report', {'cm4_read_sha256': eight, 'scope': 'x'}), ('query', {'query_sha256': eight}), ('other', {'cm4_read_sha256': {**eight, 'thylacine.bin': '0' * 64}}), ('less', {'cm4_read_sha256': {n: x for n, x in eight.items() if n != 'config.txt'}}),
                        ('more', {'cm4_read_sha256': {**eight, 'x': '0' * 64}}), ('none', {}), ('both', {'cm4_read_sha256': eight, 'query_sha256': eight}), ('both, one of them empty', {'cm4_read_sha256': eight, 'query_sha256': None}), ('of the start that writes', {'cm4_write_sha256': eight}), ('of both that use the card', {'cm4_read_sha256': eight, 'cm4_write_sha256': eight}), ('a list', ['cm4_read_sha256'])):
            (t / name).write_text(json.dumps(r))
            if name != 'report':
                refused(f'a report: {name}', 'of other files, or for another start', lambda: m.make(t / 'image', t / name, t / 'out'))
                (t / name).unlink()
        for name, (rest, overlays) in OTHERS.items():
            other = boot(archive(card()), rest=rest, overlays=overlays)
            save('image2', other)
            (t / 'report2').write_text(json.dumps({'cm4_read_sha256': {n: x for n, x in m.files(other)[0].items() if x != 'a folder'}}))
            refused(f'an image and its report: {name}', 'than the eight', lambda: m.make(t / 'image2', t / 'report2', t / 'out'))
            (t / 'image2').unlink()
            (t / 'report2').unlink()
        digest, _ = m.make(t / 'image', t / 'report', t / 'out')
        see('an image with a card gets the other table', (t / 'out/card.img').read_bytes() == bytes(good) and (t / 'out/plan.json').read_bytes() == m.text(plan))
        see('its own digest', digest == hashlib.sha256((t / 'out/plan.json').read_bytes()).hexdigest())
        see('only its owner has it, and nobody writes on it', [oct(p.stat().st_mode & 0o777) for p in (t / 'out', t / 'out/card.img', t / 'out/plan.json')] == ['0o700', '0o400', '0o400'])
        see('it is no start that writes', m.load(t / 'out')[2] is None)
        see('it is loaded', m.load(t / 'out', digest) == (digest, [(at, bytes(b)) for at, b in runs], None) and m.load(t / 'out')[0] == digest)
        if all_:
            save('image3', boot(archive(writes())))
            theirs = {**eight, 'diagnostic.cpio': hashlib.sha256(archive(writes())).hexdigest()}
            (t / 'report3').write_text(json.dumps({'cm4_write_sha256': theirs}))
            m.make(t / 'image3', t / 'report3', t / 'out4')
            see('the start that writes has its line, and the place of its partition', m.load(t / 'out4')[2] == (WRITES, pool))
            for n in ('out4/card.img', 'out4/plan.json', 'image3', 'report3'):
                (t / n).unlink()
            (t / 'out4').rmdir()
        refused('another plan than agreed', 'agreed', lambda: m.load(t / 'out', '0' * 64))
        said = (t / 'out/plan.json').read_bytes()
        (t / 'out/plan.json').chmod(0o600)
        derive = m.derive
        def meanwhile(front):
            (t / 'out/plan.json').write_bytes(m.text({**plan, 'program': 'board-write.card'}))
            return derive(front)
        m.derive = meanwhile
        see('the plan that was read counts, and not what stands there a moment later', m.load(t / 'out', digest)[::2] == (digest, None))
        m.derive = derive
        see('and what stands there is another one then', (t / 'out/plan.json').read_bytes() != said)
        (t / 'out/plan.json').write_bytes(said)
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
        refused('an image that is short', 'has not', lambda: m.make(t / 'short', t / 'report', t / 'out2'))
        os.truncate(t / 'short', layout.FRONT + 1)
        refused('an image that is long', 'has not', lambda: m.make(t / 'short', t / 'report', t / 'out2'))
        (t / 'short').unlink()
        refused('one byte of the image', 'something else than card.img', lambda: m.load(t / 'out', digest))
        refused('an image that has the table already', 'another one', lambda: m.make(t / 'out/card.img', t / 'report', t / 'out2'))
        refused('a folder that is there', 'is there', lambda: m.make(t / 'image', t / 'report', t / 'out'))
        see('nothing is left of it', sorted(p.name for p in t.iterdir()) == ['image', 'out', 'report'])
        (t / 'out3.part').mkdir()
        (t / 'out3.part/x').write_bytes(b'somebody\'s')
        try:
            m.make(t / 'image', t / 'report', t / 'out3')
            red.append('over a part that is there')
        except FileExistsError:
            see('a part that is there stays', (t / 'out3.part/x').exists())
    return red


FAULTS = {
    'any table': ("    if why := layout.why_not(front, rows):\n", "    if False:\n"),
    'the table and the archive of two starts': ("    if (line is None) != (rows == layout.ONE):", "    if False:"),
    'any sizes': ("re.fullmatch(LINES[which] % tuple(count for _, _, count in rows[1:]), line)", "re.fullmatch(LINES[which].replace(b'%d', rb'\\d+'), line)"),
    'any line': ("LINES[which] % tuple(count for _, _, count in rows[1:]), line)", "LINES[which] % tuple(count for _, _, count in rows[1:]), line[:line.find(b'\\n') + 1])"),
    'a salt in capitals': ("{'board-read.card': rb'salt=([0-9a-f]{16})", "{'board-read.card': rb'salt=([0-9a-fA-F]{16})"),
    'a list of writes that cannot be told apart': ("    writer.states(salt, new, count)      # Value", "    # Value"),
    'the new bytes are there before': ("maker.sector(salt, 3, n) for n in writer", "maker.sector(new, 3, n) for n in writer"),
    'the wrong partition is written': ("return {rows[2][1] + n:", "return {rows[1][1] + n:"),
    'one maker for both': ("'board-write.card': ('board-read-card.py', 'board-write-card.py')}", "'board-write.card': ('board-read-card.py',)}"),
    'the last of two cards': ("    if len(lines) > 1:", "    if False:"),
    'any name of it': ("            if name != which.encode() + b'\\0' or mode != 0o100444:", "            if mode != 0o100444:"),
    'any mode of it': (" or mode != 0o100444:", ":"),
    'other names of it are passed over': ("(which := name.strip(b'./\\0').decode('latin-1')) in LINES", "(which := name[:-1].decode('latin-1')) in LINES"),
    'an archive that is no archive': ("        if not re.fullmatch(rb'070701[0-9a-fA-F]{104}', head):\n            raise ValueError(f'the archive has no member at {at}')\n", "        if not re.fullmatch(rb'070701[0-9a-fA-F]{104}', head):\n            break\n"),
    'a member that goes on behind the end': ("        if at > len(archive) or len", "        if len"),
    'an archive that is not there': ("    if type(archive) is not bytes:", "    if archive is None:"),
    'runs over a gap': ("            if n - 1 != last:", "            if not here:"),
    'each sector a run': ("            if n - 1 != last:", "            if True:"),
    'sectors from the beginning of the card': ("return {first + n: maker", "return {n: maker"),
    'the parts in another order': ("enumerate(rows[1:], 2)", "enumerate(rows[1:], 1)"),
    'any plan': ("    if want is not None and sha(said) != want:", "    if False:"),
    'the plan is not made anew': ("    if text(plan) != said:", "    if False:"),
    'what it writes is read anew': ("runs, writes(plan)\n", "runs, writes(json.loads((at / 'plan.json').read_bytes()))\n"),
    'the front is not in it': ("for at, b in runs]}, runs", "for at, b in runs[1:]]}, runs"),
    'the table stays': ("        front[:SECTOR] = layout.table(layout.THREE)\n", "        pass\n"),
    'any image': ("    if why := layout.why_not(front):\n", "    if False:\n"),
    'an image of any length': (" or f.read(1):", ":"),
    'a name may have an end in it': (" or name.find(b'\\0') != len(name) - 1:", " or name[-1:] != b'\\0':"),
    'a member may have a name without an end': (" or name.find(b'\\0') != len(name) - 1:", ":"),
    'a member may have no name': (" or len(name) < 2 or", " or"),
    'the end may have bytes': ("            if mode or size or at != len(archive):", "            if mode or at != len(archive):"),
    'the end may have a mode': ("            if mode or size or at != len(archive):", "            if size or at != len(archive):"),
    'the end is not the end': ("            if mode or size or at != len(archive):", "            if mode or size:"),
    'any report': (" or {k: said[k] for k in STARTS.values() if k in said} != ", " or False and {k: said[k] for k in STARTS.values() if k in said} != "),
    'a report for any start': ("{STARTS[which]: {n: there[n] for n in FILES}}:", "{next((k for k in STARTS.values() if k in said), ''): {n: there[n] for n in FILES}}:"),
    'a report of any kind': ("    if type(said) is not dict or", "    if"),
    'a report for both starts': (" or {k: said[k] for k in STARTS.values() if k in said} != ", " or {k: said[k] for k in [STARTS[which]] if k in said} != "),
    'any files': ("    if {n for n, what in there.items() if what != fatread.FOLDER} != FILES or", "    if"),
    'any folder': (" != FILES or there.keys() - FILES != {'overlays'}:", " != FILES:"),
    'over what is there': ("        if os.path.lexists(out):", "        if False:"),
    'a part is left': ("        shutil.rmtree(part)\n", "        pass\n"),
    'everybody may read it': ("os.mkdir(part, 0o700)", "os.mkdir(part, 0o755)"),
    'it may be written': ("            (part / name).chmod(0o400)\n", ""),
}


def planted(name):
    try:
        return judge(load(SOURCE.replace(*FAULTS[name]) if name else SOURCE, True), False)
    except Exception as e:
        return [f'{type(e).__name__}: {e}']


if __name__ == '__main__':
    red = judge(load(SOURCE)) + [f'the fault "{k}" fits {SOURCE.count(a)} places' for k, (a, _) in FAULTS.items() if SOURCE.count(a) != 1]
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
