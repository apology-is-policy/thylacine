#!/usr/bin/env python3
"""card-look.py DIR: the picture of the card from behind a start that wrote to it. Nothing is written to any disk.

DIR is the record of card-write.py, with the picture from before in DIR/before. This has to run BEFORE the card goes into the reader: the Mac would mount its first partition at once, and write to it. So nomount.py is
started here first, and only then it says that the card may go in. Every byte is read once, into DIR/after. Where the first 513 MiB are not what they were, they are kept whole too, as DIR/after/front.img, for their files can still be compared.
The card is ejected behind it, before the mount is allowed again. It can stay out from then on: picture.py DIR/before DIR/after says what is on it."""
import importlib.util, os, pathlib, plistlib, select, shutil, subprocess, sys, time

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import picture  # noqa: E402

spec = importlib.util.spec_from_file_location('card_write', HERE / 'card-write.py')
w = importlib.util.module_from_spec(spec)
spec.loader.exec_module(w)
No, same, who = w.No, w.same, w.who
WAITS, SETTLES, STEPS = 1800, 3, 64       # seconds for a person with a card, and for the Mac to see its partitions; how often it is looked for while it is read


class Mac(w.Mac):
    def there(self):
        """Every whole disk of the card's size, whatever it is."""
        raw = subprocess.run(['ioreg', '-a', '-r', '-c', 'IOMedia', '-d', '1', '-w0'], capture_output=True, check=True).stdout
        return sorted(m['BSD Name'] for m in (plistlib.loads(raw) if raw else []) if m['Whole'] and m['Size'] == w.SIZE)

    def eject_by_name(self, disk):
        subprocess.run(['diskutil', 'eject', disk], check=True, stdout=subprocess.DEVNULL)

    now, pause = staticmethod(time.monotonic), staticmethod(time.sleep)

    def write(self, *_):
        raise AssertionError('this program writes to no disk')


class Guard:
    """nomount.py, for as long as this lives."""
    def __init__(self, limit=7200):
        self.p = subprocess.Popen([sys.executable, '-IB', str(HERE / 'nomount.py'), str(w.SIZE), str(limit)], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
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

    def end(self):
        self.p.stdin.close()
        try:
            self.p.wait(20)
        except subprocess.TimeoutExpired:
            self.p.kill()
            self.p.wait()


def look(mac, guard, rec, say):
    """Whether the first 513 MiB are other ones than before. No for anything that leaves no picture; then the card is to come out before the guard ends."""
    came = []
    try:
        return looked(mac, guard, rec, say, came)
    except BaseException:
        if came and guard.stands() and mac.there():
            say('NO PICTURE. TAKE THE CARD OUT NOW: the Mac mounts it as soon as this ends')
            end = mac.now() + 600
            while mac.there() and guard.stands() and mac.now() < end:
                mac.pause(0.5)
        raise


def looked(mac, guard, rec, say, came):
    before, to = picture.Picture(rec / 'before'), rec / 'after'
    if before.size != w.SIZE:
        raise No('the picture from before is of a card of another size')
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
    try:
        still()
        step = max(w.SIZE // STEPS // w.MIB * w.MIB, w.MIB)

        def each(at, b):
            if at % step == 0 or at + len(b) == w.SIZE:           # behind the last read too, and before the picture has its name
                still()
            if at % (8 * step) == 0:
                say(f'looking at every byte of it: {at // w.MIB} of {w.SIZE // w.MIB} MiB')
        try:
            picture.take(lambda n, at: mac.read(fd, n, at), w.SIZE, before.line, before.pool, to, each)
        except ValueError as e:
            raise No(str(e))
        after = picture.Picture(to)
        changed = after.digests[:w.FRONT // picture.PIECE * picture.LONG] != before.digests[:w.FRONT // picture.PIECE * picture.LONG]
        if changed:
            try:
                with open(to / 'front.img', 'xb') as f:
                    for at in range(0, w.FRONT, w.MIB):
                        f.write(mac.read(fd, w.MIB, at))
                still()
            except BaseException:
                shutil.rmtree(to)
                raise
        refused = [s for s in guard.hears() if s.startswith('REFUSED ' + disk)]
        say(f'a picture of it is in {to}. The Mac was refused {len(refused)} mount(s) of it')
        try:
            mac.eject(fd)
        except OSError:                  # so it is once somebody has asked for a mount and was refused: the Mac holds it, and lets go of it by its own command alone
            mac.close(fd)
            fd = None
            try:
                same(mac, disk, first)
                mac.eject_by_name(disk)
            except (No, subprocess.CalledProcessError) as e:
                say(f'it is not ejected ({e}): take it out by hand NOW, before this ends')
                waits(lambda: not mac.there(), 600)
        if not mac.there():
            say('ejected')
    finally:
        if fd is not None:
            mac.close(fd)
    return changed


def main(a):
    if len(a) != 1:
        sys.exit(__doc__)
    rec, guard = pathlib.Path(a[0]), None
    try:
        guard = Guard()
        changed = look(Mac(), guard, rec, lambda s: print(s, flush=True))
    except (No, OSError, ValueError, KeyError, subprocess.CalledProcessError) as e:
        sys.exit(f'NO PICTURE: {type(e).__name__}: {e}')
    finally:
        if guard:
            guard.end()
    if changed:
        print('THE FIRST PARTITION, OR THE TABLE, IS NOT WHAT IT WAS: see after/front.img')
    return picture.main([str(rec / 'before'), str(rec / 'after')])


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
