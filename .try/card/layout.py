"""What the first 513 MiB of the second card are, byte for byte where a byte decides something."""
import struct

SECTOR, MIB = 512, 1 << 20
SIZE = 63864569856                                                # of the operator's second card, 2026-12-29
FIRST, COUNT = 2048, 1048576                                     # sectors of the firmware's partition
FRONT = (FIRST + COUNT) * SECTOR
PER_CLUSTER = 8
# Kind, first sector, sectors. A start from RAM has the FAT32 alone. One that reads the card has two of ours behind it: 96 MiB less three sectors, and all the rest, with the card's last sector.
ONE = ((0x0c, FIRST, COUNT),)
THREE = (*ONE, (0x39, 1050624, 196605), (0x39, 1247232, 123488256))


def table(rows):
    """The first sector: cylinder and head as far as they go, and nothing else, not even a disk signature."""
    return bytes(446) + b''.join(struct.pack('<B3sB3sII', 0, b'\xfe\xff\xff', kind, b'\xfe\xff\xff', first, count) for kind, first, count in rows).ljust(64, b'\0') + b'\x55\xaa'


MBR = table(ONE)


def rows(front):
    """Which of the two it has. One that has neither is for `why_not` to refuse."""
    return THREE if front[:SECTOR] == table(THREE) else ONE


def why_not(front, rows=ONE):
    """The first thing that is not as it has to be in an image, or None."""
    if len(front) != FRONT:
        return f'it has {len(front)} bytes, and not {FRONT}'
    if front[:SECTOR] != table(rows):
        return 'its table is another one'
    if any(front[SECTOR:FIRST * SECTOR]):
        return 'something lies between the table and the partition'
    whole = memoryview(front)[FIRST * SECTOR:]                   # half a GiB, and little of it is looked at
    b = bytes(whole[:SECTOR])
    u16, u32 = (lambda at: struct.unpack_from('<H', b, at)[0]), (lambda at: struct.unpack_from('<I', b, at)[0])
    fat, reserved = u32(36), u16(14)
    want = [('the jump at its beginning', b[:1] + b[2:3], b'\xeb\x90'), ('the kind of medium', b[21], 0xf8), ('bytes in a sector', u16(11), SECTOR), ('sectors in a cluster', b[13], PER_CLUSTER), ('copies of the FAT', b[16], 2), ('entries of the root, as in a FAT16', u16(17), 0),
            ('sectors, as in a small FAT', u16(19), 0), ('sectors of a FAT, as in a FAT16', u16(22), 0), ('hidden sectors', u32(28), FIRST), ('sectors', u32(32), COUNT), ('version', u16(42), 0),
            ('the first cluster of the root', u32(44), 2), ('the name of the kind', b[82:90], b'FAT32   '), ('the end of the boot sector', b[510:512], b'\x55\xaa')]
    for what, have, wanted in want:
        if have != wanted:
            return f'{what}: {have}, and not {wanted}'
    info, copy = u16(48), u16(50)
    if not 2 <= reserved or not 1 <= info < reserved or not 1 <= copy < reserved or info == copy:
        return 'its reserved sectors do not fit'
    if whole[copy * SECTOR:(copy + 1) * SECTOR] != b:
        return 'the copy of the boot sector is another one'
    s = bytes(whole[info * SECTOR:(info + 1) * SECTOR])
    if (s[:4], s[484:488], s[508:512]) != (b'RRaA', b'rrAa', b'\0\0\x55\xaa'):
        return 'its sector of free clusters is none'
    clusters = (COUNT - reserved - 2 * fat) // PER_CLUSTER
    if not 65525 <= clusters <= fat * SECTOR // 4 - 2:
        return f'{clusters} clusters do not fit a FAT32 of {fat} sectors'
    if bytes(whole[reserved * SECTOR:(reserved + fat) * SECTOR]) != bytes(whole[(reserved + fat) * SECTOR:(reserved + 2 * fat) * SECTOR]):
        return 'its two FATs differ'
    if struct.unpack_from('<I', whole, reserved * SECTOR)[0] & 0x0fffffff != 0x0ffffff8:
        return 'its FAT is of another medium'
    return None


def other_scheme(second, last):
    """Another way to say what is on a disk, which some reader could prefer: a GUID table has its head in the second sector and in the last."""
    return 'EFI PART' if b'EFI PART' in (second[:8], last[:8]) else None
