#!/usr/bin/env python3
"""card-look.py DIR: the picture of the card from behind a start that wrote to it. Nothing is written to any disk.

DIR is the record of card-write.py, with the picture from before in DIR/before. This has to run BEFORE the card goes into the reader: the Mac would mount its first partition at once, and write to it. So nomount.py is
started here first, and only then it says that the card may go in. Every byte is read once, into DIR/after. Where the first 513 MiB are not what they were, they are kept whole too, as DIR/after/front.img, for their files can still be compared.
The card is ejected behind it. It can stay out from then on: picture.py DIR/before DIR/after says what is on it. However this ends, with a pressed key or a closed window too, nomount.py stays for as long as the card is in the reader, and ten minutes more.
The status is picture.py's: 0 for a card that is as the whole list leaves it, 1 for one that is not, and 2 where nobody can say."""
import hashlib, importlib.util, os, pathlib, sys

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import picture  # noqa: E402

spec = importlib.util.spec_from_file_location('card_write', HERE / 'card-write.py')
w = importlib.util.module_from_spec(spec)
spec.loader.exec_module(w)
No, same, who = w.No, w.same, w.who
WAITS, SETTLES, STEPS = 1800, 3, 64       # seconds for a person with a card, and for the Mac to see its partitions; how often it is looked for while it is read


class Mac(w.Mac):
    def write(self, *_):
        raise AssertionError('this program writes to no disk')


def look(mac, guard, rec, say):
    """Whether the first 513 MiB are other ones than before, None where that could not be seen. An exception for anything that leaves no picture, and for nothing else."""
    asked = []
    try:
        return looked(mac, guard, rec, say, asked)
    except Exception:
        if asked:
            say(f'NO PICTURE. TAKE THE CARD OUT, if it is in. {w.kept(guard)}')
        raise


def looked(mac, guard, rec, say, asked):
    before, to = picture.Picture(rec / 'before'), rec / 'after'
    if (before.role, before.size) != ('before', w.SIZE):
        raise No('the picture from before is none, or of a card of another size')
    for p in (to, rec / 'after.part'):
        if os.path.lexists(p):
            raise No(f'{p} is there')

    def waits(until, limit):
        end = mac.now() + limit
        while not until():
            w.heeds()
            if until != guard.stands and not guard.stands():
                raise No('nothing keeps the Mac from mounting it any more')
            if mac.now() > end:
                return False
            mac.pause(0.5)
        return True
    if not waits(guard.stands, 20):
        raise No(f'nothing keeps the Mac from mounting it: {guard.hears()}')
    if mac.there():                      # looked at behind the guard's word: one that came before it was mounted
        raise No('a disk of its size is there already, so the Mac may have written to it. Without that no picture says anything of the start')
    asked.append(True)
    say('PUT THE CARD IN NOW')
    if not waits(mac.there, WAITS):
        raise No('no card came')
    waits(lambda: False, SETTLES)
    disks = mac.there()
    if len(disks) != 1:
        raise No(f'there are {disks}')
    disk = disks[0]
    first = who(mac, disk)
    if (kinds := [p['content'] for p in first[1]]) != list(w.OURS[1][0]):
        raise No(f'its partitions are {kinds}')

    def still():
        same(mac, disk, first, held.fd)
        if not guard.stands():
            raise No('nothing keeps the Mac from mounting it any more')
    same(mac, disk, first)
    say(f'it is {disk}, and not mounted; the Mac asks for the right to read it')
    held = w.Held(mac, disk, False, say)
    try:
        still()
        step = max(w.SIZE // STEPS // w.MIB * w.MIB, w.MIB)

        def each(at, b):
            w.heeds()
            if at % step == 0 or at + len(b) == w.SIZE:           # behind the last read too, and before the picture has its name
                still()
            if at % (8 * step) == 0:
                say(f'looking at every byte of it: {at // w.MIB} of {w.SIZE // w.MIB} MiB')
        try:
            but = picture.take(lambda n, at: mac.read(held.fd, n, at), w.SIZE, before.line, before.pool, to, 'after', each)
        except ValueError as e:
            raise No(str(e))
        # The picture has its name, and it stays true. Whatever goes wrong from here on is said, and the rest is done all the same. A key does not end it any more either.
        changed = None
        try:
            after, front = picture.Picture(to), w.FRONT // picture.PIECE * picture.LONG
            changed = after.digests[:front] != before.digests[:front]
            refused = [s for s in guard.hears() if s.startswith('REFUSED ' + disk)]
            say(f'a picture of it is in {to}. The Mac was refused {len(refused)} mount(s) of it' + (f'. But {but}' if but else ''))
            if changed:
                keep_front(mac, held.fd, after, to / 'front.img')
        except Exception as e:
            say(f'its first partition is not kept beside the picture: {type(e).__name__}: {e}')
        why = w.out(mac, guard, disk, first, held, say)
        say(f'TAKE THE CARD OUT, it is not ejected ({why}). {w.kept(guard)}. The picture is right' if why else 'ejected')
    finally:
        held.shut()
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
    except Exception:
        to.unlink(missing_ok=True)
        raise


def main(a):
    if len(a) != 1:
        sys.exit(__doc__)
    w.listen()
    rec, guard = pathlib.Path(a[0]), None

    def say(what):
        try:
            print(what, flush=True)
        except OSError:                  # a window that is closed: the picture goes on without it
            pass
    try:
        guard = w.Guard()
        changed = look(Mac(), guard, rec, say)
    except Exception as e:
        print(f'NO PICTURE: {type(e).__name__}: {e}', file=sys.stderr)
        return 2
    finally:
        if guard:
            guard.end(say)
    if changed:
        say('THE FIRST PARTITION, OR THE TABLE, IS NOT WHAT IT WAS' + (': see after/front.img' if (rec / 'after/front.img').exists() else ''))
    both = str(rec / 'before'), str(rec / 'after')
    status = picture.main([*both])
    if status == 1:
        say(f'That is held to the whole list. If the program did not get to its end, ask once more: picture.py {both[0]} {both[1]} K DONE OUT. These are the three numbers of its last word. If it has none, and its last line is "write K of N from its byte D: L bytes ...", they are K - 1, D and L')
    return status


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
