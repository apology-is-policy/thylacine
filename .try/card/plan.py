#!/usr/bin/env python3
"""plan.py IMAGE REPORT OUT: what is written on the second card, and where. No disk is opened.

IMAGE is the card.img of card-image.py, and REPORT its image.json, what Astra's checker said of the files on it: they have to be the same eight, for the start that the archive is for. OUT is a new folder with two files: card.img, the card's first 513 MiB with the table that belongs there, and plan.json, every place that is written with its length and digest.
What is written behind the 513 MiB follows from the image alone. Its diagnostic.cpio has /board-read.card, which is a salt and two sizes, and tools/board-read-card.py says which sectors the reader asks for and what
each one holds; or it has /board-write.card, for the start that writes, and tools/board-write-card.py says which sectors have old bytes before it. No file system is asked where a file has data or holes. An image with neither is for a start from RAM: one row in the table, and nothing behind.

The digest of plan.json is what people agree on. `load` makes the plan anew out of card.img and takes only one that is the same."""
import hashlib, importlib.util, json, os, pathlib, re, shutil, sys

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import fatread, layout  # noqa: E402

ARCHIVE, SECTOR = 'diagnostic.cpio', layout.SECTOR
FILES = {'config.txt', 'cmdline.txt', 'thylacine.bin', 'diagnostic.cpio', 'start4.elf', 'fixup4.dat', 'bcm2711-rpi-cm4.dtb', 'overlays/disable-bt.dtbo'}
# What the archive has for the program that uses the card, what a report calls its digests, how its line looks with the sizes in it, and whose sectors these are.
STARTS = {None: 'query_sha256', 'board-read.card': 'cm4_read_sha256', 'board-write.card': 'cm4_write_sha256'}
LINES = {'board-read.card': rb'salt=([0-9a-f]{16}) 2=%d 3=%d\n', 'board-write.card': rb'new=([0-9a-f]{16}) salt=([0-9a-f]{16}) 2=%d 3=%d\n'}
MAKERS = {'board-read.card': ('board-read-card.py',), 'board-write.card': ('board-read-card.py', 'board-write-card.py')}         # the tree's own files


def of_the_tree(name):
    spec = importlib.util.spec_from_file_location(name[:-3].replace('-', '_'), HERE / name)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


maker, writer = of_the_tree('board-read-card.py'), of_the_tree('board-write-card.py')


def sha(b): return hashlib.sha256(b).hexdigest()


def written(archive):
    """The name and the line of its /board-read.card or /board-write.card, or None twice. ValueError where the archive is not whole or has two."""
    at, lines = 0, []
    while True:
        head = archive[at:at + 110]
        if not re.fullmatch(rb'070701[0-9a-fA-F]{104}', head):
            raise ValueError(f'the archive has no member at {at}')
        mode, size, name = (int(head[6 + 8 * n:14 + 8 * n], 16) for n in (1, 6, 11))
        data = (at + 110 + name + 3) & ~3
        name, at = archive[at + 110:at + 110 + name], (data + size + 3) & ~3
        if at > len(archive) or len(name) < 2 or name.find(b'\0') != len(name) - 1:
            raise ValueError('the archive ends within a member, or a name does')
        if name == b'TRAILER!!!\0':
            if mode or size or at != len(archive):
                raise ValueError('the end of the archive is none')
            break
        if (which := name.strip(b'./\0').decode('latin-1')) in LINES:
            if name != which.encode() + b'\0' or mode != 0o100444:
                raise ValueError(f'its {which} is none')
            lines.append((which, archive[data:data + size]))
    if len(lines) > 1:
        raise ValueError(f'the archive has two cards: {[which for which, _ in lines]}')
    return lines[0] if lines else (None, None)


def files(front):
    """What is in the FAT, and what the archive has for a card."""
    there = fatread.tree(front, (ARCHIVE,))
    archive = there.get(ARCHIVE)
    if type(archive) is not bytes:
        raise ValueError(f'there is no {ARCHIVE}')
    return {**there, ARCHIVE: sha(archive)}, *written(archive)


def sectors(which, line, rows):
    """What lies on the card for this start: its sectors, and the bytes of each."""
    said = re.fullmatch(LINES[which] % tuple(count for _, _, count in rows[1:]), line)
    if not said:
        raise ValueError(f'the program is told {line!r}, and that is not this card')
    if which == 'board-read.card':
        salt = int(said[1], 16)
        return {first + n: maker.sector(salt, part, n) for part, (_, first, count) in enumerate(rows[1:], 2) for n in maker.sectors(salt, part, count)}
    new, salt, _, count = writer.told(line)
    writer.states(salt, new, count)      # ValueError where the list is one whose writes cannot be told apart
    return {rows[2][1] + n: maker.sector(salt, 3, n) for n in writer.prepared(new, count)}


def derive(front):
    """What plan.json has, and the runs: [(place, bytes)], ascending, the front as the first."""
    rows = layout.rows(front)
    if why := layout.why_not(front, rows):
        raise ValueError(why)
    there, which, line = files(front)
    if (line is None) != (rows == layout.ONE):
        raise ValueError('the table is of one start, and the archive of another')
    runs = [(0, front)]
    if line is not None:
        here, last = [], None
        for n, b in sorted(sectors(which, line, rows).items()):
            if n - 1 != last:
                here.append((n, []))
            here[-1][1].append(b)
            last = n
        runs += [(n * SECTOR, b''.join(b)) for n, b in here]
    return {'card': layout.SIZE, 'partitions': rows, 'program': which, 'line': line and line.decode(), 'files': there,
            'makers': {n: sha((HERE / n).read_bytes()) for n in MAKERS.get(which, ())}, 'runs': [(at, len(b), sha(b)) for at, b in runs]}, runs


def text(plan): return (json.dumps(plan, indent=1, sort_keys=True) + '\n').encode()


def load(at, want=None):
    """The digest of the plan in this folder, its runs, and what `writes` says of it. ValueError where it is not the one that is wanted, or not the one of its image. Each file is read once, so all three are of the same plan."""
    said = (at / 'plan.json').read_bytes()
    if want is not None and sha(said) != want:
        raise ValueError('the plan is not the one that was agreed on')
    plan, runs = derive((at / 'card.img').read_bytes())
    if text(plan) != said:
        raise ValueError('plan.json says something else than card.img')
    return sha(said), runs, writes(plan)


def writes(plan):
    """The line of a start that writes, and where its partition 3 begins; None for any other."""
    return (plan['line'].encode(), plan['partitions'][2][1] * SECTOR) if plan['program'] == 'board-write.card' else None


def make(image, report, out):
    front = bytearray(layout.FRONT)      # half a GiB, once
    with image.open('rb') as f:
        if f.readinto(front) != len(front) or f.read(1):
            raise ValueError(f'{image} has not {len(front)} bytes')
    if why := layout.why_not(front):
        raise ValueError(why)
    there, which, line = files(front)
    if {n for n, what in there.items() if what != fatread.FOLDER} != FILES or there.keys() - FILES != {'overlays'}:
        raise ValueError(f'{image} has more or less than the eight files: {sorted(there)}')
    said = json.loads(report.read_text())
    if type(said) is not dict or {k: said[k] for k in STARTS.values() if k in said} != {STARTS[which]: {n: there[n] for n in FILES}}:
        raise ValueError(f'{report} is of other files, or for another start')
    if line is not None:
        front[:SECTOR] = layout.table(layout.THREE)
    plan, _ = derive(front)
    part = out.parent / (out.name + '.part')
    os.mkdir(part, 0o700)                # one that is there already is somebody's to look at
    try:
        for name, b in (('card.img', front), ('plan.json', text(plan))):
            with open(part / name, 'xb') as f:
                f.write(b)
                f.flush()
                os.fsync(f.fileno())
            (part / name).chmod(0o400)
        del front, b
        digest = load(part)[0]
        if os.path.lexists(out):
            raise ValueError(f'{out} is there')
    except BaseException:
        shutil.rmtree(part)
        raise
    os.rename(part, out)                 # last, for what is called .part behind it is not ours
    return digest, plan


def main(a):
    if len(a) != 3:
        sys.exit(__doc__)
    try:
        digest, plan = make(*map(pathlib.Path, a))
    except (OSError, ValueError) as e:
        sys.exit(f'NO PLAN: {e}')
    print(f'{a[2]}/plan.json: {len(plan["runs"])} runs, {sum(n for _, n, _ in plan["runs"])} bytes, sha256 {digest}')


if __name__ == '__main__':
    main(sys.argv[1:])
