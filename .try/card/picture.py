#!/usr/bin/env python3
"""picture.py BEFORE AFTER [K DONE OUT]: what a start that writes has left on the card, out of two pictures of it. No disk is opened, and it can be asked as often as one likes.

A picture is a folder. `digests` has the SHA-256 of each 64 KiB of the whole card, `kept` those of these pieces that the list of writes touches, byte for byte, and picture.json says which these are, for which line, whether it is from before the start or from behind it, and the digests of
the two files. card-write.py takes the one from before, with the card still open for writing, and card-look.py the one from behind. K, DONE and OUT are the three numbers of a start that ended among the writes: so many writes were answered,
then so many bytes of the next one, and so many more were asked for. Where nobody has said them, the whole list has to be there.

The judgement is tools/board-write-card.py's (docs/BOARD-STORAGE-DESIGN.md 13). The status is 0 if the card is as it has to be, 1 if not, and 2 if there is no judgement."""
import fcntl, hashlib, json, os, pathlib, shutil, sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import plan  # noqa: E402

writer, MIB = plan.writer, 1 << 20
PIECE, SECTOR, LONG = writer.PIECE, writer.SECTOR, 32
FILES, ROLES = ('digests', 'kept'), ('before', 'after')


def sha(b): return hashlib.sha256(b).hexdigest()


say = writer.say                         # past the interpreter's buffer, and whoever listens: the status is the judgement's


def pieces(line, pool_at, size):
    """The numbers of the pieces that some write touches."""
    new, salt, _, n = writer.told(line)
    if pool_at + n * SECTOR != size or pool_at % SECTOR or size % PIECE:
        raise ValueError('the line is of another card')
    return sorted({(pool_at + s * SECTOR) // PIECE for s in writer.states(salt, new, n)})


def keep(path):
    """On this machine's own disk, whatever happens now."""
    fd = os.open(path, os.O_RDONLY)
    try:
        fcntl.fcntl(fd, getattr(fcntl, 'F_FULLFSYNC')) if hasattr(fcntl, 'F_FULLFSYNC') else os.fsync(fd)
    finally:
        os.close(fd)


def take(read, size, line, pool_at, to, role, look=lambda at, b: None):
    """Every byte of the card is read once, in its order. `look` gets each MiB, and ends it with an exception where something is wrong. `to` is there in the end or not at all.
    What comes back is for whoever reads along: nothing, or why a power cut could still take it away."""
    want = pieces(line, pool_at, size)
    if role not in ROLES:
        raise ValueError(f'a picture is from before the start or from behind it, and not {role}')
    if os.path.lexists(to):
        raise ValueError(f'{to} is there')
    part, whole = to.parent / (to.name + '.part'), set(want)
    os.mkdir(part, 0o700)                # one that is there already is somebody's to look at
    try:
        with open(part / 'digests', 'xb') as d, open(part / 'kept', 'xb') as k:
            for at in range(0, size, MIB):
                b = read(min(MIB, size - at), at)
                if len(b) != min(MIB, size - at):
                    raise ValueError(f'it cannot be read at {at}')
                look(at, b)
                for i in range(0, len(b), PIECE):
                    d.write(hashlib.sha256(b[i:i + PIECE]).digest())
                    if (at + i) // PIECE in whole:
                        k.write(b[i:i + PIECE])
        said = {'role': role, 'size': size, 'line': line.decode(), 'pool': pool_at, 'pieces': want, 'files': {n: sha((part / n).read_bytes()) for n in FILES}}
        (part / 'picture.json').write_text(json.dumps(said, indent=1))
        for n in (*FILES, 'picture.json', '.'):
            keep(part / n)
        Picture(part)                    # what is on the disk is one
        if os.path.lexists(to):
            raise ValueError(f'{to} came to be meanwhile')
        os.rename(part, to)
    except BaseException:
        shutil.rmtree(part, ignore_errors=True)
        raise
    try:
        keep(to.parent)
    except BaseException as e:           # it has its name, so a key that is pressed is no reason to do without it either
        return f'a power cut could still take it away: {type(e).__name__}: {e}'


class Picture:
    def __init__(self, at):
        said = json.loads((at / 'picture.json').read_text())
        self.role, self.size, self.line, self.pool, self.pieces = said['role'], said['size'], said['line'].encode(), said['pool'], said['pieces']
        self.digests, self.kept = ((at / n).read_bytes() for n in FILES)
        if self.pieces != pieces(self.line, self.pool, self.size) or said['files'] != {'digests': sha(self.digests), 'kept': sha(self.kept)}:
            raise ValueError(f'{at} is no picture, or not whole')
        if len(self.digests) != self.size // PIECE * LONG or len(self.kept) != len(self.pieces) * PIECE:
            raise ValueError(f'{at} is of another size')
        self.where = {p: i for i, p in enumerate(self.pieces)}
        for p, i in self.where.items():
            if hashlib.sha256(self.kept[i * PIECE:(i + 1) * PIECE]).digest() != self.digest(p):
                raise ValueError(f'{at}: piece {p} has two kinds of bytes')

    def digest(self, p): return self.digests[p * LONG:(p + 1) * LONG]

    def at(self, at, n):
        """These bytes, where they were kept; of a piece that no write touches its digest."""
        p, i = divmod(at, PIECE)
        if p in self.where:
            if not 0 < n <= PIECE - i:
                raise ValueError('not within a piece')
            return self.kept[self.where[p] * PIECE + i:][:n]
        if i or n != PIECE:
            raise ValueError('a part of a piece that was not kept')
        return self.digest(p)


def judge(before, after, far=None):
    """Whether the card is as it has to be, and what there is to say of it."""
    if (before.role, after.role) != ROLES:
        raise ValueError(f'one from before the start and one from behind it are wanted, in this order, and these are from {before.role} and {after.role}')
    if (before.size, before.line, before.pool) != (after.size, after.line, after.pool):
        raise ValueError('the two pictures are of two starts')
    return writer.judge(after.at, before.size, before.pool, before.line, lambda at, n, got: before.at(at, n) == got, far)


def main(a):
    if len(a) not in (2, 5) or not all(x.isdigit() for x in a[2:]):
        say(__doc__, 2)
        return 2
    far = tuple(map(int, a[2:])) or None
    try:
        good, said = judge(*(Picture(pathlib.Path(p)) for p in a[:2]), far)
    except Exception as e:               # whatever it is, it says nothing of the card, and 1 would
        say(f'NO JUDGEMENT: {type(e).__name__}: {e}', 2)
        return 2
    say('\n'.join([*said, writer.verdict(good, far)]))
    return 0 if good else 1


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
