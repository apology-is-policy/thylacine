#!/usr/bin/env python3
"""A plan of plan.py onto the second SD card, and nothing onto anything else.

    card-write.py record DISK DIR PLAN [IMAGE]    what the card is, and what lies where PLAN writes, before anything is written
    card-write.py write DISK DIR PLAN SHA256      the plan with this digest, onto the very card that DIR is a record of

The unit's own Linux card must never be written. A name like disk4 says nothing, for the Mac gives it to the next disk too. What says which card
it is: the number that the Mac gives each inserted medium once and to no other, and its bytes. `record` saves both. The bytes lie in DIR/before.img, one place behind the other,
and record.json says which places these are: the first 513 MiB, each run behind them with 4 KiB on both sides, and the last MiB. So they can be put back. Nothing is known of what lies
between, and nothing is said of it. `write` asks for the right to write in the Mac's own dialog. Then it holds the device
that was opened, the number, the mounts and the old bytes against the record, and writes only if all are as they were. Whatever is not clear ends it with
nothing written; then the card is recorded anew.

The table is emptied first and written last, when all the rest was read back. So a write that was interrupted, whatever interrupted it, leaves a card that does not start, unless that was at the last sector
or before the first. Nobody may start it in any case, for the reader could take what is left of the write before for this one's. Nothing is tried again by itself, and not with this plan:
one is refused where the card has a sector of it behind the 513 MiB already. It takes a new salt, which is a new archive.

For the start that writes to the card a picture of all of it is taken before it is ejected (picture.py), and has the name DIR/before once the card is out: with the card open for writing the Mac mounts none of it, so what is seen is what the unit gets. That is every byte of the card, some minutes.
Without it nobody could say afterwards what has changed, and such a card is not to be started.

While `write` runs, and for as long as the Mac sees the card behind it, and ten minutes more, nomount.py keeps the Mac from mounting it. An ejected card that stays in the reader is none that the Mac sees, and a reader can give it back hours later: so it has to come out. The card is ejected through the descriptor that wrote it, and by its name only where that is refused and the name has still this medium.
`ejected` is said when no disk of the card's size has been there for some seconds: a reader can give back at once what was ejected from it. Where that does not work a person has to take it out.

A key that is pressed, or a window that is closed, leaves a word and no more, and the program looks for it where it can end in order: right before each piece that it writes, while it reads back, and while the picture is taken. What is under way is answered first, and what is left behind the picture is done. No piece goes out either once nothing keeps the Mac from the card.

When the card was in use and comes back, the Mac may have left a folder .fseventsd there. The firmware does not mind it, but then the card is no longer the image, and `record` does not take it for ours. IMAGE is for that: the card.img that this tool wrote before. All its files have to be on the card, byte for byte,
and nothing else but the folders that the Mac leaves. Both are read out of the bytes themselves, those of the card out of what the record keeps."""
import errno, fcntl, hashlib, json, mmap, os, pathlib, plistlib, re, select, shutil, signal, socket, stat, struct, subprocess, sys, time

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import fatread, layout, picture, plan  # noqa: E402

MIB, SIZE, FRONT = 1 << 20, layout.SIZE, layout.FRONT
AROUND = 4096                            # what a reader of cards could touch beside a run
NO_FLUSH = {errno.ENOTSUP, errno.EOPNOTSUPP, errno.ENOTTY}              # a reader that has no such command
HOST = {'.Spotlight-V100', '.fseventsd', '.Trashes', '.TemporaryItems'}
BLANK = (('Windows_NTFS',), 'Untitled')
OURS = [(('Windows_FAT_32',), 'THYLACINE'), (('Windows_FAT_32', '0x39', '0x39'), 'THYLACINE')]         # what layout.py's two tables look like to the Mac
LEDGER = HERE / 'written.json'
LIMIT = 4 * 3600                         # seconds: so long nomount.py stays at the most
QUIET, EJECTS, PERSON = 3, 15, LIMIT     # so long no card is there before it counts as out, so long the Mac may take for that, and a person for as long as the Mac is kept from it
PATIENCE = 120                           # and so long one of the Mac's own programs, for no key ends that
COMES = 10                               # so many times the Mac is asked anew while a disk is only coming, 0.2 s apart
AUTHOPEN = '/usr/libexec/authopen'
ENDS = signal.SIGINT, signal.SIGHUP, signal.SIGTERM
stopped = []                             # the names of the signals that somebody has sent


class Stopped(Exception):
    """Somebody has ended this."""


def listen():
    """A signal leaves its name and no more. An exception out of a handler could come between any two steps, and in the place of the one that says what is on the card."""
    for s in ENDS:
        signal.signal(s, lambda number, _: stopped.append(signal.Signals(number).name))


def heeds():
    """Called wherever this can end in order."""
    if stopped:
        raise Stopped(stopped[0])


def tool(*a):
    """One of the Mac's programs, in a session of its own: a key is for this program and not for it."""
    try:
        r = subprocess.run(a, stdin=subprocess.DEVNULL, capture_output=True, start_new_session=True, timeout=PATIENCE)
    except subprocess.TimeoutExpired:
        raise OSError(f'{" ".join(a)} does not end') from None
    if r.returncode:
        raise OSError(f'{" ".join(a)} ended with {r.returncode}: {" ".join((r.stdout + r.stderr).decode(errors="replace").split())[:300]}')
    return r.stdout


class No(Exception):
    """Nothing was written."""


class Unsaid(Exception):
    """The card is right, and something about it could not be said."""


class Unseen(Exception):
    """It is written and right, and there is no picture that stays true."""


class Half(Exception):
    """Something was, or may have been."""


def aloud(what, to=1):
    """Past the interpreter's own buffer: what nobody took would be tried once more at the very end, and the status would go with it."""
    os.write(to, (what + '\n').encode())


def last(what, status=1):
    """The last word. The status is this one, whether somebody hears that or not."""
    try:
        aloud(what, 2)
    except OSError:
        pass
    sys.exit(status)


class Mac:
    def all(self):
        """Every medium that there is. This Mac has fixed ones of its own, so an answer without one is no answer, and not a reader without a card."""
        for left in range(COMES, -1, -1):
            raw = tool('ioreg', '-a', '-r', '-c', 'IOMedia', '-d', '1', '-w0')
            try:
                have = plistlib.loads(raw) if raw else []
                said = [(m['BSD Name'], m['Size'], m['Whole'] and not m['Removable']) for m in have]
                break
            except Exception as e:       # a disk that is only coming, whichever it is, has no name for a moment
                if not left:
                    raise OSError(f'what ioreg says cannot be read: {type(e).__name__}: {e}') from None
            self.pause(0.2)
        if not any(fixed for _, _, fixed in said):
            raise OSError('ioreg names no fixed disk, so it says nothing of the others')
        return have

    def there(self):
        """Every whole disk of the card's size, whatever it is."""
        return sorted(m['BSD Name'] for m in self.all() if m['Whole'] and m['Size'] == SIZE)

    def media(self, disk):
        """The whole disk and its partitions, as the kernel has them now."""
        mine = [m for m in self.all() if re.fullmatch(re.escape(disk) + r'(s\d+)*', m.get('BSD Name', ''))]
        return [{'name': m['BSD Name'], 'id': m['IORegistryEntryID'], 'major': m['BSD Major'], 'minor': m['BSD Minor'], 'size': m['Size'], 'whole': m['Whole'],
                 'removable': m['Removable'], 'content': m['Content']} for m in mine]

    def real(self, disk):
        d = plistlib.loads(tool('diskutil', 'info', '-plist', disk))
        return not d['Internal'] and d.get('VirtualOrPhysical') == 'Physical' and d.get('BusProtocol') == 'USB'

    def volume(self, part):
        return plistlib.loads(tool('diskutil', 'info', '-plist', part)).get('VolumeName')

    def mounts(self, disk):
        """Where it, or a part of it, is mounted."""
        lines = tool('mount').decode().splitlines()
        return [m[1] for m in (re.match(r'/dev/' + re.escape(disk) + r'(?:s\d+)* on (.*) \([^()]*\)$', x) for x in lines) if m]

    def files(self, at):
        """The names at the top, but for the folders that the Mac itself leaves."""
        with os.scandir(at) as there:
            return {e.name for e in there if e.name not in HOST or not e.is_dir(follow_symlinks=False)}

    def unmount(self, disk):
        tool('diskutil', 'unmountDisk', disk)

    def eject(self, fd):
        fcntl.ioctl(fd, 0x20006415)      # DKIOCEJECT: the medium that was opened, whatever has its name by now

    def eject_by_name(self, disk):
        tool('diskutil', 'eject', disk)

    def sync(self, fd):
        fcntl.ioctl(fd, 0x20006416)      # DKIOCSYNCHRONIZECACHE: fsync does nothing for a raw disk

    def open(self, disk, write):
        """Somebody is asked for the right in the Mac's own dialog, for as long as that takes. A key ends it, and what comes through the dialog then reaches nobody."""
        ours, theirs = socket.socketpair(socket.AF_UNIX, socket.SOCK_STREAM)
        with ours:
            with theirs:
                p = subprocess.Popen([AUTHOPEN, '-stdoutpipe', '-o', str(os.O_RDWR if write else os.O_RDONLY), '/dev/r' + disk], stdout=theirs)
            try:
                while not select.select([ours], [], [], 0.2)[0]:
                    heeds()
            except Stopped:
                try:
                    p.terminate()
                    p.wait(2)
                except (OSError, subprocess.TimeoutExpired):
                    pass
                raise
            _, fds, _, _ = socket.recv_fds(ours, 64, 1)
        try:
            if p.wait(PATIENCE) or len(fds) != 1:
                raise No('the Mac did not allow it')
        except Exception:
            for fd in fds:
                os.close(fd)
            raise
        return fds[0]

    def device(self, fd):
        """(major, minor, bytes in a sector, sectors) of what was opened."""
        s = os.fstat(fd)
        if not stat.S_ISCHR(s.st_mode):
            raise No('what was opened is no raw disk')
        block = struct.unpack('I', fcntl.ioctl(fd, 0x40046418, bytes(4)))[0]        # DKIOCGETBLOCKSIZE
        return os.major(s.st_rdev), os.minor(s.st_rdev), block, struct.unpack('Q', fcntl.ioctl(fd, 0x40086419, bytes(8)))[0]    # DKIOCGETBLOCKCOUNT

    read = staticmethod(os.pread)
    write = staticmethod(os.pwrite)
    close = staticmethod(os.close)
    pause = staticmethod(time.sleep)
    now = staticmethod(time.monotonic)


class Guard:
    """nomount.py, for as long as this lives, and behind it for as long as the card is in the reader and ten minutes more. It has a session of its own: a key that ends this, or a window that is closed, is not to end it."""
    def __init__(self, limit=LIMIT, program=HERE / 'nomount.py'):
        self.p = subprocess.Popen([sys.executable, '-IB', str(program), str(SIZE), str(limit)], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                  start_new_session=True)            # nothing of it is the program's own: who reads that to its end would wait for this too
        self.said = b''

    def hears(self, wait=0):
        while select.select([self.p.stdout], [], [], wait)[0]:
            b = os.read(self.p.stdout.fileno(), 4096)
            if not b:
                break
            self.said += b
        return self.said.decode(errors='replace').splitlines()

    def stands(self):
        said = self.hears()
        return self.p.poll() is None and said[:1] == ['READY'] and 'OVER' not in said

    def end(self, say):
        """Nobody holds it any more. It goes on by itself, and nobody waits for that."""
        stands = self.stands()
        self.p.stdin.close()
        if stands:
            say(f'process {self.p.pid} keeps the Mac from mounting a card of this size for as long as the Mac sees one, and for ten minutes behind that, for some hours at most')


EJECTED = 'ejected. TAKE THE CARD OUT OF THE READER NOW, if it is still in. Ten minutes from now nothing keeps the Mac from writing to it'


def kept(mac, guard):
    """What is to be said of a card that is still in the reader."""
    try:
        if any(mac.mounts(d) for d in mac.there()):
            return 'THE MAC HAS MOUNTED IT, and may have written to it'
    except Exception:
        return 'Nobody can tell whether the Mac has mounted it'
    return 'Until then the Mac is kept from mounting it' if guard.stands() else 'NOTHING KEEPS THE MAC FROM MOUNTING IT'


class Held:
    """A disk that was opened. It is closed once, and what goes wrong at that is told and no more: it must not stand in the place of what was said before."""
    def __init__(self, mac, disk, write, tell):
        self.mac, self.tell, self.fd = mac, tell, mac.open(disk, write)

    def shut(self):
        was, self.fd = self.fd, None
        if was is not None:
            try:
                self.mac.close(was)
            except Exception as e:
                self.tell(f'and it could not be closed: {e}')


def gone(mac, limit, each=None):
    """Whether no disk of the card's size was there for QUIET seconds on end. One that comes back, as itself or as another, is there, and the Mac could write to it. `each` is asked every time where a person is waited for: that takes hours, and then one answer that does not come ends nothing."""
    end, since = mac.now() + limit, None
    while True:
        if each:
            each()
        try:
            disks = mac.there()
            mounted = any(mac.mounts(d) for d in disks)
        except OSError:
            if not each:
                raise
            disks, mounted = ['whatever it is'], False
        now = mac.now()
        if mounted:
            raise No('it is mounted')
        if disks:
            since = None
            if now > end:
                return False
        elif since is None:
            since = now
        elif now - since >= QUIET:
            return True
        mac.pause(0.5)


def out(mac, guard, disk, first, held, tell, person=0):
    """Ejects the card. None when it is out and nothing of the Mac's can have written to it, or else why not. Where the Mac does not let go of it a person has so many seconds to take it out, and no longer than the Mac is kept from it."""
    def still():
        heeds()
        if not guard.stands():
            raise No('nothing keeps the Mac from mounting it any more')
    try:
        try:
            try:
                mac.eject(held.fd)
            except OSError:              # so it is once somebody has asked for a mount and was refused: the Mac holds it, and lets go of it by its own command alone
                held.shut()
                if who(mac, disk)[0] != first[0]:            # its partitions may have new numbers, for it was closed
                    raise No('it is another card than before, or it was taken out')
                if mac.mounts(disk):
                    raise No('it is mounted')
                mac.eject_by_name(disk)
            held.shut()                  # the Mac lets go of it when nobody has it open
            is_out, why = gone(mac, EJECTS), 'the Mac still has it, or one like it'
        except OSError as e:
            is_out, why = False, f'{type(e).__name__}: {e}'
        held.shut()
        if not is_out and person:
            tell(f'TAKE THE CARD OUT NOW, it is not ejected ({why}). This waits for it, for some hours if it has to, and the card is good once it is out. {kept(mac, guard)}')
            is_out = gone(mac, person, still)
        return why if not is_out else None if guard.stands() else 'nothing keeps the Mac from mounting it any more'
    except Exception as e:
        return f'{type(e).__name__}: {e}'
    finally:
        held.shut()


def who(mac, disk):
    """The card in the reader and its partitions, or No. The same card in the same insertion is equal, and nothing else is."""
    if not re.fullmatch(r'disk\d+', disk):
        raise No('the name has to be like disk4')
    all_ = mac.media(disk)
    whole = [m for m in all_ if m['name'] == disk and m['whole']]
    if len(whole) != 1:
        raise No(f'there is no {disk}')
    if not whole[0]['removable'] or not mac.real(disk):
        raise No('it is not a card in a reader')
    if whole[0]['size'] != SIZE:
        raise No(f'it has {whole[0]["size"]} bytes, the card has {SIZE}')
    return {k: whole[0][k] for k in ('id', 'major', 'minor', 'size')}, sorted((m for m in all_ if not m['whole']), key=lambda m: m['name'])


def same(mac, disk, first, fd=None, writing=False):
    """All that has to be so before a byte is read for the record, and before one is written. While a disk is open for writing the Mac has none
    of its partitions, and makes new ones when it is closed."""
    card, parts = who(mac, disk)
    if card != first[0] or parts != first[1] and not (writing and parts == []):
        raise No('it is another card than before, or it was taken out')
    if mac.mounts(disk):
        raise No('it is mounted')
    if fd is not None:
        if mac.device(fd) != (first[0]['major'], first[0]['minor'], 512, SIZE // 512):
            raise No('what was opened is another disk')


def keep(path):
    """On this Mac's own disk, whatever happens now. A folder too, for the names in it."""
    fd = os.open(path, os.O_RDONLY)
    try:
        fcntl.fcntl(fd, fcntl.F_FULLFSYNC)
    finally:
        os.close(fd)


def scrap(part, why):
    """What was read of a card that may be somebody's. Where it cannot be taken away, that is said behind the reason and not in its place."""
    shutil.rmtree(part, ignore_errors=True)
    if os.path.lexists(part):
        raise No(f'{type(why).__name__}: {why}. And {part} is still there, with bytes of the card') from why


def places(behind):
    """[[from, to]], ascending: what is read before and compared behind. `behind` are the runs that come after the front."""
    out = [[0, FRONT]]
    for a, e in sorted([*((max(FRONT, at - AROUND), min(SIZE, at + len(b) + AROUND)) for at, b in behind), (SIZE - MIB, SIZE)]):
        if len(out) > 1 and a <= out[-1][1]:
            out[-1][1] = max(e, out[-1][1])
        else:
            out.append([a, e])
    return out


def pieces(where):
    """(place, length, place in before.img), none longer than a MiB."""
    k = 0
    for a, e in where:
        for at in range(a, e, MIB):
            yield at, min(MIB, e - at), k
            k += min(MIB, e - at)


def over(at, old, runs):
    """`old`, which lies at `at`, with all that the runs have for it."""
    new = bytearray(old)
    for start, b in runs:
        a, e = max(at, start), min(at + len(old), start + len(b))
        if a < e:
            new[a - at:e - at] = b[a - start:e - start]
    return new


def unlike(mac, fd, where, old, runs=()):
    """The first place where the card has something else than `old` with the runs over it, or None."""
    for at, n, k in pieces(where):
        heeds()
        have, want = mac.read(fd, n, at), over(at, old[k:k + n], runs)
        if have != want:
            return at + next((i for i, (x, y) in enumerate(zip(have, want)) if x != y), len(have))


def there(old, where, behind):
    """How many sectors have already what these runs have for them."""
    have = {at + i: old[k + i:k + i + 512] for at, n, k in pieces(where) if at >= FRONT for i in range(0, n, 512)}
    return sum(have[at + i] == b[i:i + 512] for at, b in behind for i in range(0, len(b), 512))


def planned(at, want=None):
    try:
        return plan.load(at, want)
    except (OSError, ValueError) as e:
        raise No(f'{at} is no plan for this: {e}')


def written(ledger):
    """The digests of the images that this tool wrote and read back. No where the list is not one."""
    if not os.path.lexists(ledger):
        return []
    try:
        have = json.loads(ledger.read_text())
    except (OSError, ValueError) as e:
        raise No(f'the list of what was written cannot be read: {e}')
    if type(have) is not list or not all(type(x) is str and re.fullmatch('[0-9a-f]{64}', x) for x in have):
        raise No('the list of what was written is no list of digests')
    return have


def content(front):
    """All that is on it, but for what the Mac itself leaves at the top."""
    there = fatread.tree(front)
    macs = {n for n in HOST if there.get(n) == fatread.FOLDER}
    return {n: what for n, what in there.items() if n.split('/')[0] not in macs}


def record(mac, disk, to, frm, ledger=LEDGER, image=None):
    digest, runs, _ = planned(frm)
    behind = runs[1:]
    del runs                             # half a GiB
    where = places(behind)
    first = who(mac, disk)
    parts = first[1]
    if not parts:
        raise No('it has no partition')
    kind, want = (tuple(p['content'] for p in parts), mac.volume(parts[0]['name'])), None
    if kind == BLANK:
        if image is not None:
            raise No('an image is told, and this card has not the name of ours')
        at = mac.mounts(disk)
        if len(at) != 1:
            raise No('it is not mounted, so nobody can see that it is empty')
        names = sorted(mac.files(at[0]))
        if names:
            raise No(f'it is not empty: {names[:5]}')
    elif kind not in OURS:
        raise No(f'its partitions are {", ".join(kind[0])}, the first is "{kind[1]}"')
    elif image is not None:
        data = image.read_bytes()
        if hashlib.sha256(data).hexdigest() not in written(ledger):
            raise No('the image that was told was not written here')
        want, rows = content(data), layout.rows(data)
        del data
    mac.unmount(disk)
    same(mac, disk, first)
    if os.path.lexists(to):
        raise No(f'{to} is there')
    part = to.parent / (to.name + '.part')
    os.mkdir(part, 0o700)
    try:
        heeds()
        fd = mac.open(disk, False)
        try:
            same(mac, disk, first, fd)
            h = hashlib.sha256()
            with open(os.open(part / 'before.img', os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600), 'wb') as f:
                for at, n, _ in pieces(where):
                    heeds()
                    b = mac.read(fd, n, at)
                    if len(b) != n:
                        raise No(f'it cannot be read at {at}')
                    h.update(b)
                    f.write(b)
            keep(part / 'before.img')
            same(mac, disk, first, fd)
        finally:
            mac.close(fd)
        with open(part / 'before.img', 'rb') as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as saved:
            if hashlib.sha256(saved).hexdigest() != h.hexdigest():
                raise No('what was saved of it is not what was read')
            if layout.other_scheme(saved[512:1024], saved[-512:]):
                raise No('a GUID table lies on it too')
            front = saved[:FRONT]
            if n := there(saved, where, behind):
                raise No(f'{n} sectors behind the front have already what the plan has for them, so nobody could tell whether they were written: it takes a new salt')
        begin = hashlib.sha256(front).hexdigest()
        if image is not None:            # it has to be this one, and not any that was written here
            if why := layout.why_not(front, rows):
                raise No('it is not laid out as ours any more: ' + why)
            have = content(front)
            if other := sorted(n for n in have.keys() | want.keys() if have.get(n) != want.get(n)):
                raise No(f'it has other files than {image}: {other[:5]}')
        elif kind in OURS and begin not in written(ledger):
            raise No('it has the name of ours, and its beginning is no image that was written here')
        (part / 'record.json').write_text(json.dumps({'disk': disk, 'card': first, 'plan': digest, 'places': where, 'before': h.hexdigest()}, indent=1))
        keep(part / 'record.json')
        keep(part)
    except BaseException as e:
        scrap(part, e)
        raise
    try:
        os.rename(part, to)
    except OSError as e:
        scrap(part, e)
        raise
    try:                                 # it has its name now, and what is called .part from here on is not ours
        keep(to.parent)
    except OSError as e:
        raise No(f'{to} is whole, but a power cut could still take it away: {e}. `write` tries this again, and does not write where it fails')
    return begin


def shoot(mac, disk, first, fd, line, runs, to, tell):
    """The picture from before the start. What the plan has laid has to be in it, as it was read back just now."""
    step, laid = max(SIZE // 8 // MIB * MIB, MIB), {i for at, b in runs for i in range(at // MIB, (at + len(b) - 1) // MIB + 1)}

    def look(at, b):
        heeds()
        if at % step == 0 or at + len(b) == SIZE:         # behind the last read too, and before the picture has its name
            same(mac, disk, first, fd, True)
        if at % step == 0:
            tell(f'looking at every byte of it: {at // MIB} of {SIZE // MIB} MiB')
        if at // MIB in laid and over(at, b, runs) != b:
            raise ValueError(f'within a MiB of {at} it reads as something else than before')
    but = picture.take(lambda n, at: mac.read(fd, n, at), SIZE, *line, to, 'before', look)
    tell(f'a picture of it is in {to}' + (f', but {but}' if but else ''))


def put(mac, guard, disk, frm, what, want, ledger=LEDGER, say=aloud):
    unsaid, unflushed, asked = [], [], []      # `asked`: where the card was asked to write

    def tell(what):
        try:
            say(what)
        except Exception as e:           # a pipe that is gone, a disk that is full: the card is not to pay for it
            unsaid.append(f'{what} ({type(e).__name__})')

    def lay(runs):
        """These bytes, no write over the border of a MiB."""
        for at, b in runs:
            b = memoryview(b)
            while len(b):
                n = min(len(b), MIB - at % MIB)
                if mac.mounts(disk):
                    raise No(f'it was mounted before the bytes at {at}')
                if not guard.stands():   # the dialog may have stood for hours
                    raise No('nothing keeps the Mac from mounting it any more')
                heeds()                  # the last before each: the Mac was asked, and that takes its time
                asked.append(at)
                took = mac.write(held.fd, b[:n], at)
                if took != n:
                    raise Half(f'of the {n} bytes at {at} it took {took}')
                at, b = at + n, b[n:]
        flush()

    def flush():
        try:
            mac.sync(held.fd)
        except OSError as e:
            if e.errno not in NO_FLUSH:
                raise
            unflushed.append(str(e))

    def kept_from_it():
        """The Mac, from the card, and that before it can be closed."""
        end = mac.now() + 20
        while not guard.stands():
            heeds()
            if mac.now() > end:
                raise No(f'nothing keeps the Mac from mounting it: {guard.hears()}')
            mac.pause(0.5)

    def alone():
        """In the end no disk of its size may be there, and another one would stay: so it is asked for before anything is written."""
        if (disks := mac.there()) != [disk]:
            raise No(f'only the card itself may have its size, and there are {disks}')

    _, runs, line = planned(what, want)
    front, behind, empty = runs[0][1], runs[1:], (0, bytes(512))
    if not (frm / 'record.json').exists():
        raise No('there is no record')
    if more := sorted({p.name for p in frm.iterdir()} - {'before.img', 'record.json'}):          # a picture of an earlier write, and its name would be taken once this one is written
        raise No(f'{frm} has more than the record: {more[:5]}. It takes a new one')
    rec = json.loads((frm / 'record.json').read_text())
    if (rec['disk'], rec['plan']) != (disk, want):
        raise No('the record is of another disk, or was made for another plan')
    first, where = tuple(rec['card']), rec['places']
    with open(frm / 'before.img', 'rb') as f:
        old = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
    if where != places(behind) or hashlib.sha256(old).hexdigest() != rec['before']:
        raise No('the bytes that the record saved are not whole')
    for p in (frm / 'before.img', frm / 'record.json', frm, frm.parent):         # once more, whatever became of it when it was made
        try:
            keep(p)
        except OSError as e:
            raise No(f'a power cut could still take the record away: {p}: {e}')
    written(ledger)
    kept_from_it()
    same(mac, disk, first)
    alone()
    heeds()
    held = Held(mac, disk, True, tell)
    fd = held.fd
    try:
        same(mac, disk, first, fd, True)
        if (at := unlike(mac, fd, where, old)) is not None:
            raise No(f'its bytes at {at} are not those of the record')
        try:
            flush()                      # with nothing to write yet, so that a reader that cannot is known before
        except OSError as e:
            raise No(f'the reader fails at a flush, and nothing was written yet: {e}')
        same(mac, disk, first, fd, True)
        alone()
        try:
            lay([empty])
            if mac.read(fd, 512, 0) != empty[1]:         # before anything else is written: a card in two halves is not to have a table
                raise Half('its table is still there, or cannot be read')
            lay([(512, memoryview(front)[512:]), *behind])
            if (at := unlike(mac, fd, where, old, [*runs, empty])) is not None:
                raise Half(f'it has no table yet, and reads back as something else at {at}')
            same(mac, disk, first, fd, True)
            lay([(0, front[:512])])
            if (at := unlike(mac, fd, where, old, runs)) is not None:
                raise Half(f'it reads back as something else at {at}')
            same(mac, disk, first, fd, True)
        except Half:
            raise
        except Exception as e:           # a tool of the Mac's that fails, an answer that cannot be read, a key that was pressed
            if not asked:
                raise
            raise Half(f'{type(e).__name__}: {e}') from e
        # From here on the card is right, whatever else goes wrong, and a key that is pressed ends nothing but the picture.
        try:
            tell(f'written, and read back the same: {sum(len(b) for _, b in runs)} bytes in {len(runs)} places, plan {want}')
            if unflushed:
                tell(f'but the reader has no flush ({unflushed[0]}): that it is right rests on what was read back')
            try:
                new = ledger.with_suffix('.part')
                new.write_text(json.dumps(written(ledger) + [hashlib.sha256(front).hexdigest()]))
                os.replace(new, ledger)
            except Exception as e:
                tell(f'but it could not be put on the list of what was written, so `record` will not take it for ours: {type(e).__name__}: {e}')
            if line:
                shoot(mac, disk, first, fd, line, runs, frm / 'before.unsure', tell)
            why = out(mac, guard, disk, first, held, tell, PERSON if line else 0)
            if why and line:             # the Mac may mount it now, and write to it
                raise OSError(f'it is not ejected ({why}), so the Mac may write to it behind its picture. TAKE THE CARD OUT. {kept(mac, guard)}')
            if why:
                tell(f'but it is not ejected ({why}). TAKE THE CARD OUT. {kept(mac, guard)}')
            else:
                if line:                 # nobody can write to it here any more, and only now the picture gets the name that others look for
                    os.rename(frm / 'before.unsure', frm / 'before')
                    try:
                        keep(frm)
                    except OSError as e:
                        tell(f'but a power cut could still take the name of its picture away: {e}')
                    tell(f'its picture is {frm / "before"}')
                tell(EJECTED)
        except Exception as e:
            if line:
                raise Unseen(f'{type(e).__name__}: {e}') from e
            unsaid.append(f'{type(e).__name__}: {e}')
    finally:
        held.shut()
    if unsaid:
        raise Unsaid('; '.join(unsaid))


def write(mac, guard, a):
    """`put`, and the guard goes on by itself, however that ends."""
    try:
        put(mac, guard, a[0], pathlib.Path(a[1]), pathlib.Path(a[2]), a[3], say=aloud)
    finally:
        try:
            guard.end(aloud)
        except OSError:                  # nobody listens
            pass


def main(a, mac=Mac(), guard=Guard):
    listen()
    try:
        if len(a) in (4, 5) and a[0] == 'record':
            aloud('recorded, nothing written; the beginning is ' + record(mac, a[1], pathlib.Path(a[2]), pathlib.Path(a[3]), image=pathlib.Path(a[4]) if a[4:] else None))
        elif len(a) == 5 and a[0] == 'write':
            write(mac, guard(), a[1:])
        else:
            sys.exit(__doc__)
    except No as e:
        last(f'NOTHING WRITTEN: {e}')
    except Unsaid as e:                  # and not 0 or 1, for whoever sees only that
        last(f'THE CARD IS RIGHT, and this could not be said before: {e}', 3)
    except Unseen as e:
        last(f'DO NOT START THIS CARD. It is written, and there is no picture of it that stays true, so nobody could say afterwards what has changed. It takes a new plan. Why: {e}')
    except Half as e:
        last(f'WRITTEN IN PART. DO NOT START THIS CARD. The old bytes are in {a[2]}/before.img, and its record.json says where each lay. Why: {e}')
    except Exception as e:               # before the first byte: put() makes something else of all that comes behind it
        last(f'NOTHING WRITTEN: {type(e).__name__}: {e}')


if __name__ == '__main__':
    main(sys.argv[1:])
