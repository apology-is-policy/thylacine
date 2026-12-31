"""The files of the card's one partition, out of its bytes alone. No system mounts it for that, so nothing is hidden, passed over or added on the way."""
import hashlib, struct

import layout

CLUSTER, LAST = layout.PER_CLUSTER * layout.SECTOR, 0x0ffffff8
FOLDER = 'a folder'
NEVER = set(range(0x21)) | set(b'"*+,./:;<=>?[\\]|\x7f') | set(b'abcdefghijklmnopqrstuvwxyz')       # in a short name; the first byte may be 5, for 0xe5


def short(e):
    """Its short name as people see it. A reader that knows no long names goes by this alone, so it has to be a good one beside a long name too."""
    base, kind = e[:8].rstrip(b' '), e[8:11].rstrip(b' ')
    if not base or NEVER & set((base[1:] if base[0] == 5 else base) + kind):
        raise ValueError(f'{e[:11]} is no short name')
    base, kind = base.lower() if e[12] & 8 else base, kind.lower() if e[12] & 16 else kind
    return (base + b'.' * bool(kind) + kind).decode('latin-1')


def long(pieces, e):
    mark = 0
    for c in e[:11]:
        mark = (mark >> 1 | (mark & 1) << 7) + c & 0xff
    if [q[0] for q in pieces] != [len(pieces) | 0x40, *range(len(pieces) - 1, 0, -1)] or any(q[13] != mark or q[12] or q[26] or q[27] for q in pieces):
        raise ValueError(f'a long name does not belong to {e[:11]}')
    name, _, rest = b''.join(q[1:11] + q[14:26] + q[28:] for q in reversed(pieces)).decode('utf-16-le').partition('\0')
    if rest.strip('\uffff'):
        raise ValueError(f'something lies behind the name {name!r}')
    return name


def tree(front, whole=()):
    """Each folder and each file, a file with the SHA-256 of its bytes, or with the bytes where `whole` has its name. `front` is laid out as layout.why_not has it. ValueError where the bytes do not say
    one thing alone: a chain that meets itself or another one, a size that does not fit its chain, clusters that are taken and have no name, a slot that is
two kinds of thing at once."""
    p = layout.FIRST * layout.SECTOR
    reserved, size = struct.unpack_from('<H', front, p + 14)[0], struct.unpack_from('<I', front, p + 36)[0]
    data = p + (reserved + 2 * size) * layout.SECTOR
    many = (layout.COUNT - reserved - 2 * size) // layout.PER_CLUSTER + 2
    fat = [n & 0x0fffffff for n in struct.unpack_from(f'<{many}I', front, p + reserved * layout.SECTOR)]
    used, found = set(), {}

    def chain(c):
        out = []
        while True:
            if not 2 <= c < many or c in used:
                raise ValueError(f'a chain goes to cluster {c}')
            used.add(c)
            out.append(front[data + (c - 2) * CLUSTER:data + (c - 1) * CLUSTER])
            c = fat[c]
            if c >= LAST:
                return b''.join(out)

    def what(e):
        """What it is, its first cluster and its length."""
        if e[11] & 0xc0 or e[11] & 0x18 == 0x18:
            raise ValueError(f'{e[:11]} is of no kind: {e[11]:#x}')
        return e[11] & 0x18, struct.unpack_from('<H', e, 20)[0] << 16 | struct.unpack_from('<H', e, 26)[0], struct.unpack_from('<I', e, 28)[0]

    def folder(own, above, at):
        """`above` as its second row has it: 0 for the root."""
        raw = chain(own)
        rows, pieces, labels, taken = [raw[n:n + 32] for n in range(0, len(raw), 32)], [], 0, set()
        if at:
            if [(r[:11], *what(r)) for r in rows[:2]] != [(b'.          ', 16, own, 0), (b'..         ', 16, above, 0)]:
                raise ValueError(f'{at} does not begin as a folder does')
            rows = rows[2:]
        for e in rows:
            if e[0] in (0, 0xe5):
                if pieces:
                    raise ValueError(f'a long name in {at!r} has no file')
                if e[0] == 0:
                    break
                continue
            if e[11] == 0x0f:
                pieces.append(e)
                continue
            kind, first, length = what(e)
            if kind == 8:                       # the name of the volume
                labels += 1
                if at or pieces or first or length or labels > 1:         # pieces in front of it would fit the file behind it
                    raise ValueError(f'{e[:11]} is a volume and something else')
                continue
            alias = short(e)
            name = long(pieces, e) if pieces else alias
            names, pieces = {name.upper(), alias.upper()}, []
            if names & taken or not name or '/' in name or (name == alias and not name.isascii()):
                raise ValueError(f'the name {name!r} in {at!r} is there twice, or is none')
            taken |= names
            name = at + name
            if kind == 16:
                if length:
                    raise ValueError(f'{name} is a folder and has {length} bytes')
                found[name] = FOLDER
                folder(first, own if at else 0, name + '/')
            else:
                bytes_ = chain(first) if first else b''
                if len(bytes_) != -(-length // CLUSTER) * CLUSTER:
                    raise ValueError(f'{name} has {length} bytes in {len(bytes_) // CLUSTER} clusters')
                found[name] = bytes_[:length] if name in whole else hashlib.sha256(bytes_[:length]).hexdigest()
        if pieces:
            raise ValueError(f'a long name in {at!r} has no file')

    folder(2, 0, '')
    if lost := [c for c in range(2, many) if fat[c] and c not in used]:
        raise ValueError(f'{len(lost)} clusters are taken and have no name, the first is {lost[0]}')
    return found
