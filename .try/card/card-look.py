#!/usr/bin/env python3
"""card-look.py DIR: the picture of the card from behind a start that wrote to it. Nothing is written to any disk.

DIR is the record of card-write.py, with the picture from before in DIR/before. This has to run BEFORE the card goes into the reader: the Mac would mount its first partition at once, and write to it. So nomount.py is
started here first, and only then it says that the card may go in. Every byte is read once, into DIR/after. Where the first 513 MiB are not what they were, they are kept whole too, as DIR/after/front.img, for their files can still be compared.
The card is ejected behind it. It can stay out from then on: picture.py DIR/before DIR/after says what is on it. However this ends, with a pressed key or a closed window too, nomount.py stays for as long as the card is in the reader."""
import hashlib, importlib.util, os, pathlib, plistlib, select, signal, subprocess, sys, time

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import picture  # noqa: E402

spec = importlib.util.spec_from_file_location('card_write', HERE / 'card-write.py')
w = importlib.util.module_from_spec(spec)
spec.loader.exec_module(w)
No, same, who = w.No, w.same, w.who
WAITS, SETTLES, STEPS = 1800, 3, 64       # seconds for a person with a card, and for the Mac to see its partitions; how often it is looked for while it is read
ENDS = signal.SIGINT, signal.SIGHUP, signal.SIGTERM


class Stopped(BaseException):
    """Somebody has ended this."""


class Mac(w.Mac):
    def there(self):
        """Every whole disk of the card's size, whatever it is."""
        raw = subprocess.run(['ioreg', '-a', '-r', '-c', 'IOMedia', '-d', '1', '-w0'], capture_output=True, check=True).stdout
        return sorted(m['BSD Name'] for m in (plistlib.loads(raw) if raw else []) if m['Whole'] and m['Size'] == w.SIZE)

    def eject_by_name(self, disk):
        subprocess.run(['diskutil', 'eject', disk], check=True, stdout=subprocess.DEVNULL)

    now = staticmethod(time.monotonic)

    def write(self, *_):
        raise AssertionError('this program writes to no disk')


class Guard:
    """nomount.py, for as long as this lives, and behind it for as long as the card is in the reader. It has a session of its own: a key that ends this, or a window that is closed, is not to end it."""
    def __init__(self, limit=4 * 3600, program=HERE / 'nomount.py'):
        self.p = subprocess.Popen([sys.executable, '-IB', str(program), str(w.SIZE), str(limit)], stdin=subprocess.PIPE, stdout=subprocess.PIPE, start_new_session=True)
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

    def end(self, wait=8):
        """None, or the number of the process that stays because the card does."""
        self.p.stdin.close()
        try:
            self.p.wait(wait)
        except subprocess.TimeoutExpired:
            return self.p.pid


def look(mac, guard, rec, say):
    """Whether the first 513 MiB are other ones than before, None where that could not be seen. An exception for anything that leaves no picture, and for nothing else."""
    came = []
    try:
        return looked(mac, guard, rec, say, came)
    except BaseException:
        if came and guard.stands():
            say('NO PICTURE. TAKE THE CARD OUT, if it is still in: until then the Mac is kept from mounting it')
        raise


def looked(mac, guard, rec, say, came):
    before, to = picture.Picture(rec / 'before'), rec / 'after'
    if (before.role, before.size) != ('before', w.SIZE):
        raise No('the picture from before is none, or of a card of another size')
    for p in (to, rec / 'after.part'):
        if os.path.lexists(p):
            raise No(f'{p} is there')

    def waits(until, limit):
        end = mac.now() + limit
        while not until():
            if until != guard.stands and not guard.stands():
                raise No('nothing keeps the Mac from mounting it any more')
            if mac.now() > end:
                return False
            mac.pause(0.5)
        return True
    if not waits(guard.stands, 20):
        raise No('nothing keeps the Mac from mounting it')
    if mac.there():                      # looked at behind the guard's word: one that came before it was mounted
        raise No('a disk of its size is there already, so the Mac may have written to it. Without that no picture says anything of the start')
    say('PUT THE CARD IN NOW')
    if not waits(mac.there, WAITS):
        raise No('no card came')
    came.append(True)
    waits(lambda: False, SETTLES)
    disks = mac.there()
    if len(disks) != 1:
        raise No(f'there are {disks}')
    disk = disks[0]
    first = who(mac, disk)
    if (kinds := [p['content'] for p in first[1]]) != list(w.OURS[1][0]):
        raise No(f'its partitions are {kinds}')

    def still():
        same(mac, disk, first, fd)
        if not guard.stands():
            raise No('nothing keeps the Mac from mounting it any more')
    same(mac, disk, first)
    say(f'it is {disk}, and not mounted; the Mac asks for the right to read it')
    fd = mac.open(disk, False)

    def shut():
        nonlocal fd
        was, fd = fd, None
        if was is not None:
            try:
                mac.close(was)
            except OSError as e:
                say(f'it could not be closed: {e}')
    try:
        still()
        step = max(w.SIZE // STEPS // w.MIB * w.MIB, w.MIB)

        def each(at, b):
            if at % step == 0 or at + len(b) == w.SIZE:           # behind the last read too, and before the picture has its name
                still()
            if at % (8 * step) == 0:
                say(f'looking at every byte of it: {at // w.MIB} of {w.SIZE // w.MIB} MiB')
        try:
            but = picture.take(lambda n, at: mac.read(fd, n, at), w.SIZE, before.line, before.pool, to, 'after', each)
        except ValueError as e:
            raise No(str(e))
        # The picture has its name, and it stays true. Whatever goes wrong from here on is said, and the rest is done all the same.
        changed = None
        try:
            after, front = picture.Picture(to), w.FRONT // picture.PIECE * picture.LONG
            changed = after.digests[:front] != before.digests[:front]
            refused = [s for s in guard.hears() if s.startswith('REFUSED ' + disk)]
            say(f'a picture of it is in {to}. The Mac was refused {len(refused)} mount(s) of it' + (f'. But {but}' if but else ''))
            if changed:
                keep_front(mac, fd, after, to / 'front.img')
        except BaseException as e:
            say(f'its first partition is not kept beside the picture: {type(e).__name__}: {e}')
        try:
            try:
                mac.eject(fd)
            except OSError:              # so it is once somebody has asked for a mount and was refused: the Mac holds it, and lets go of it by its own command alone
                shut()
                same(mac, disk, first)
                mac.eject_by_name(disk)
        except BaseException as e:
            say(f'it is not ejected: {type(e).__name__}: {e}')
        shut()
        try:
            end = mac.now() + 10
            while (is_there := mac.there()) and mac.now() < end:
                mac.pause(0.5)
        except BaseException as e:
            is_there = f'{type(e).__name__}: {e}'
        say(f'TAKE THE CARD OUT, it is not ejected ({is_there}). Until then the Mac is kept from mounting it. The picture is right' if is_there else 'ejected')
    finally:
        shut()
    return changed


def keep_front(mac, fd, after, to):
    """The bytes that the picture has the digests of, or none."""
    try:
        with open(to, 'xb') as f:
            for at in range(0, w.FRONT, picture.PIECE):
                b = mac.read(fd, picture.PIECE, at)
                if hashlib.sha256(b).digest() != after.digest(at // picture.PIECE):
                    raise ValueError(f'at {at} it reads as something else than for the picture')
                f.write(b)
    except BaseException:
        to.unlink(missing_ok=True)
        raise


def main(a):
    if len(a) != 1:
        sys.exit(__doc__)
    rec, guard = pathlib.Path(a[0]), None

    def stop(number, _):
        raise Stopped(signal.Signals(number).name)

    def say(what):
        try:
            print(what, flush=True)
        except OSError:                  # a window that is closed: the picture goes on without it
            pass
    for s in ENDS:
        signal.signal(s, stop)
    try:
        guard = Guard()
        changed = look(Mac(), guard, rec, say)
    except (No, OSError, ValueError, KeyError, subprocess.CalledProcessError, Stopped) as e:
        sys.exit(f'NO PICTURE: {type(e).__name__}: {e}')
    finally:
        for s in ENDS:
            signal.signal(s, signal.SIG_IGN)
        if guard and (stays := guard.end()):
            say(f'process {stays} keeps the Mac from mounting the card for as long as it is in the reader, for some hours at most')
    if changed:
        say('THE FIRST PARTITION, OR THE TABLE, IS NOT WHAT IT WAS' + (': see after/front.img' if (rec / 'after/front.img').exists() else ''))
    return picture.main([str(rec / 'before'), str(rec / 'after')])


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
