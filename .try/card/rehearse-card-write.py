#!/usr/bin/env python3
"""rehearse-card-write.py DIR [IMAGE]: card-write.py with the Mac's own commands on a file that is attached as a disk. DIR is new and goes at the end.
What the tool refuses, a disk that is a file, is let through here, and it is opened without the dialog. Nothing else is another way. First a start from RAM is written, over a blank card; then one that reads, over the first; then one that writes, with its picture, over that.
So every plan but the first goes onto a card that is ours already and that the Mac had mounted, which is how the real one lies in the reader. IMAGE is a card.img of card-image.py for the start from RAM, with the FAT that the Mac makes; without it all three have a FAT of test-plan.py's.
The file has noise in it before, and what no plan names has to be the same noise at the end. The card is one of 4 GiB here: no size that a real one in the reader has, and another than in rehearse-write-course.py."""
import hashlib, importlib.util, json, os, pathlib, plistlib, shutil, subprocess, sys, time

HERE, T = pathlib.Path(__file__).resolve().parent, pathlib.Path(sys.argv[1]).resolve()
sys.dont_write_bytecode = True
sys.path.insert(0, str(HERE))
import layout  # noqa: E402

REAL = layout.SIZE
layout.SIZE = 4 << 30
layout.THREE = (*layout.ONE, layout.THREE[1], (0x39, layout.THREE[2][1], layout.SIZE // 512 - layout.THREE[2][1]))
s = importlib.util.spec_from_file_location('w', HERE / 'card-write.py')
w = importlib.util.module_from_spec(s)
s.loader.exec_module(w)
if w.SIZE != layout.SIZE or w.SIZE == REAL:
    sys.exit('BAD: something here is of the real card')
if w.Mac().there():
    sys.exit(f'a disk of the size of the card is there: {w.Mac().there()}')
T.mkdir()
blank, img = T / 'blank.img', T / 'card.img'
out = lambda *a: subprocess.run([str(x) for x in a], capture_output=True, check=True).stdout


def disk():
    return next((e['dev-entry'][5:] for i in plistlib.loads(out('hdiutil', 'info', '-plist'))['images'] if i['image-path'] == str(blank) for e in i['system-entities'] if e['dev-entry'].count('s') == 1), None)


def attach():
    out('hdiutil', 'attach', '-nomount', '-imagekey', 'diskimage-class=CRawDiskImage', blank)
    return disk()


class File(w.Mac):
    def real(self, d): return d == disk()
    def open(self, d, write):
        if d != disk():
            raise SystemExit('BAD: another disk than the file was to be opened')
        return os.open('/dev/r' + d, os.O_RDWR if write else os.O_RDONLY)


bad = []


def see(what, ok, *more):
    print('ok  ' if ok else 'BAD ', what, *more, flush=True)
    if not ok:
        bad.append(what)


def no(what, f):
    try:
        f()
        see(what, False, ': taken')
    except w.No as e:
        see(what, True, ':', e)


def load(name):
    s = importlib.util.spec_from_file_location(name, HERE / f'{name}.py')
    m = importlib.util.module_from_spec(s)
    s.loader.exec_module(m)
    return m


def noise(at): return hashlib.sha256(b'%d' % at).digest() * 128
def behind(f, runs):
    """Whether each place behind the front has what these runs have for it, and the noise beside them."""
    have = {at + i: b[i:i + 512] for at, b in runs for i in range(0, len(b), 512)}
    for at in SPOTS:
        f.seek(at)
        b = f.read(4096)
        if any(b[i:i + 512] != have.get(at + i, noise(at)[i:i + 512]) for i in range(0, 4096, 512)):
            return f'other bytes at {at}'
    return True


def make(image, to):
    """The plan, with what the checker would say of the image: it is not asked here."""
    there, which, _ = plan.files(image.read_bytes())
    (T / 'report').write_text(json.dumps({plan.STARTS[which]: {n: what for n, what in there.items() if what != 'a folder'}}))
    plan.make(image, T / 'report', to)


def sha(p): return hashlib.sha256(p.read_bytes()).hexdigest()
def attached():
    d = disk() or attach()
    time.sleep(1)
    return d
def record(to, *a, **k):
    t = time.time()
    r = w.record(mac, disk(), T / to, *a, ledger, **k)
    print('recorded', to, round(time.time() - t, 1), 's')
    return r
def put(rec, what):
    t = time.time()
    guard, said = w.Guard(600), []
    try:
        w.put(mac, guard, disk(), T / rec, what, sha(what / 'plan.json'), ledger, said.append)
        see(f'put {what.name}', said[-1] == w.EJECTED and not disk(), round(time.time() - t, 1), 's:', said)
    finally:                                                   # the Mac is to mount it here once more
        guard.p.kill()
        guard.p.wait()
def files():
    if not mac.mounts(disk()):
        out('diskutil', 'mountDisk', disk())
        time.sleep(1)
    return pathlib.Path(mac.mounts(disk())[0])


tp, plan, mac, ledger = load('test-plan'), load('plan'), File(), T / 'ledger'
sizes = b'2=%d 3=%d\n' % (layout.THREE[1][2], layout.THREE[2][2])
if sys.argv[2:]:
    shutil.copyfile(sys.argv[2], img)
else:
    img.write_bytes(tp.boot(tp.archive()))
make(img, T / 'ram')
for n, said in (('read', tp.card(b'salt=1111111111111111 ' + sizes)), ('write', tp.writes(b'new=0123456789abcdef salt=2222222222222222 ' + sizes))):
    (T / 'image').write_bytes(tp.boot(tp.archive(said)))
    make(T / 'image', T / n)
    (T / 'image').unlink()
see('only the last plan is one that writes', [plan.load(T / n)[2] is not None for n in ('ram', 'read', 'write')] == [False, False, True])
R = {n: plan.load(T / n)[1][1:] for n in ('read', 'write')}
SPOTS = sorted({at + i & ~4095 for r in R.values() for at, b in r for i in range(-4096, len(b) + 4096, 512) if w.FRONT <= at + i < w.SIZE} | {n << 30 for n in range(1, w.SIZE >> 30)})
with open(blank, 'xb') as f:
    f.truncate(w.SIZE)
    for at in SPOTS:
        f.seek(at)
        f.write(noise(at))
d = attach()
no('the tool itself', lambda: w.who(w.Mac(), d))
out('diskutil', 'eraseDisk', 'ExFAT', 'Untitled', 'MBRFormat', d)
with open(blank, 'r+b') as f:                                   # what the Mac's own format has changed
    for at in SPOTS:
        f.seek(at)
        f.write(noise(at))
record('r', T / 'ram')
put('r', T / 'ram')
with open(blank, 'rb') as f:
    see('the front is the image', f.read(w.FRONT) == img.read_bytes())
    see('behind it all is as it was', (got := behind(f, [])) is True, got)
attached()
no('the record of before, once it was taken out', lambda: put('r', T / 'ram'))
files()
no('ours, mounted once', lambda: record('r3', T / 'read'))
see('ours, mounted once, and its image is told; the bytes are not the image', record('r4', T / 'read', image=img) != sha(img))
(files() / 'photo.jpg').write_bytes(b'somebody else')
no('a file more, and its image is told', lambda: record('r5', T / 'read', image=img))
(files() / 'photo.jpg').unlink()
for p in files().glob('._*'):
    p.unlink()
no('an image that nobody wrote here', lambda: record('r6', T / 'read', image=T / 'read/card.img'))
record('r7', T / 'read', image=img)
no('a record for another plan', lambda: put('r7', T / 'write'))
put('r7', T / 'read')
with open(blank, 'rb') as f:
    see('the front is the plan\'s', f.read(w.FRONT) == (T / 'read/card.img').read_bytes())
    see('behind it is what the plan has', (got := behind(f, R['read'])) is True, got)
attached()
print('the Mac has', [(m['content'], m['size']) for m in w.who(mac, disk())[1]])
print('and on it:', sorted(p.name for p in files().iterdir()))
no('the same plan again', lambda: record('r8', T / 'read', image=T / 'read/card.img'))
record('r9', T / 'write', image=T / 'read/card.img')
put('r9', T / 'write')
with open(blank, 'rb') as f:
    see('the front is the next plan\'s', f.read(w.FRONT) == (T / 'write/card.img').read_bytes())
    see('behind it is what both plans have', (got := behind(f, [*R['read'], *R['write']])) is True, got)
p = w.picture.Picture(T / 'r9/before')
with open(blank, 'rb') as f:
    see('and its picture is of these bytes', (p.role, p.size) == ('before', w.SIZE) and all(hashlib.sha256(f.read(w.picture.PIECE)).digest() == p.digest(i) for i in range(w.SIZE // w.picture.PIECE)))
if disk():
    out('hdiutil', 'detach', '/dev/' + disk())
shutil.rmtree(T)
print(f'NOT ALL AS IT HAS TO BE: {bad}' if bad else 'PASS')
sys.exit(bool(bad))
