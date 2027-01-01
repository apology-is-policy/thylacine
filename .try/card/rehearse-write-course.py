#!/usr/bin/env python3
"""rehearse-write-course.py DIR: the Mac's whole half of the start that writes, with the Mac's own commands on a file that is attached as a disk: the plan, the record, the write with its picture, the start (played here, whole and ended early), the look behind it
under nomount.py, and the judgement. DIR is new and goes at the end.

The card is one of 3 GiB here, so this takes a minute: layout.py is told so before anything else reads it. What the tools refuse, a disk that is a file, is let through, and it is opened without the dialog. Nothing else is another way."""
import hashlib, importlib.util, json, os, pathlib, plistlib, shutil, subprocess, sys, threading, time

HERE, T = pathlib.Path(__file__).resolve().parent, pathlib.Path(sys.argv[1]).resolve()
sys.dont_write_bytecode = True
sys.path.insert(0, str(HERE))
import layout  # noqa: E402

REAL = layout.SIZE
layout.SIZE = 3 << 30
layout.THREE = (*layout.ONE, layout.THREE[1], (0x39, layout.THREE[2][1], layout.SIZE // 512 - layout.THREE[2][1]))


def load(name):
    s = importlib.util.spec_from_file_location(name.replace('-', '_'), HERE / f'{name}.py')
    m = importlib.util.module_from_spec(s)
    s.loader.exec_module(m)
    return m


tp, plan, l = load('test-plan'), load('plan'), load('card-look')
w, picture, W = l.w, l.picture, l.picture.writer
if w.SIZE != layout.SIZE or l.w.SIZE == REAL or plan.layout.SIZE != layout.SIZE:
    sys.exit('BAD: something here is of the real card')
T.mkdir()
blank, bad, began = T / 'blank.img', [], time.time()
N, POOL = layout.THREE[2][2], layout.THREE[2][1] * 512
out = lambda *a: subprocess.run([str(x) for x in a], capture_output=True, check=True).stdout


def disk():
    return next((e['dev-entry'][5:] for i in plistlib.loads(out('hdiutil', 'info', '-plist'))['images'] if i['image-path'] == str(blank) for e in i['system-entities'] if e['dev-entry'].count('s') == 1), None)
def attach():
    out('hdiutil', 'attach', '-nomount', '-imagekey', 'diskimage-class=CRawDiskImage', blank)
    return disk()


class File:
    def real(self, d): return d == disk()
    def open(self, d, write):
        if d != disk():
            raise SystemExit('BAD: another disk than the file was to be opened')
        return os.open('/dev/r' + d, os.O_RDWR if write else os.O_RDONLY)
def show(*a, n=3000):
    r = subprocess.run(a, capture_output=True, text=True)
    return f'$ {" ".join(a)[:150]}\n{r.stdout[-n:]}{r.stderr[-300:]}'
class Writes(File, w.Mac):
    def eject(self, fd):
        t, d = time.time(), disk()
        print('PROBE before:', show('sudo', '-n', 'lsof', '/dev/' + d, '/dev/r' + d, *[f'/dev/{x}{d}s{i}' for x in ('', 'r') for i in (1, 2, 3)]), flush=True)
        for i in range(120):
            try:
                w.Mac.eject(self, fd)
                print(f'PROBE: ejected at try {i}, {time.time() - t:.1f} s', flush=True)
                return
            except OSError as e:
                if i in (0, 30, 119):
                    print(f'PROBE: try {i}, {time.time() - t:.1f} s: {e}', show('sudo', '-n', 'lsof', '/dev/' + d, '/dev/r' + d), show('ioreg', '-l', '-w0', '-r', '-c', 'IOMedia', '-t', n=9000) if i == 0 else '',
                          show('ps', 'axo', 'pid,ppid,etime,command', n=100000).replace('/System/Library', '/S/L')[:0] if i else '', show('sh', '-c', 'ps axo pid,etime,command | grep -iE "fsck|mount|diskarb|hdi|diskimages|livefiles|exfat|msdos|mds|xprotect|spotlight|fskit" | grep -v grep | cut -c1-170'), flush=True)
                time.sleep(0.5)
        print(show('sh', '-c', f'log show --last 3m --style compact --predicate "process == \\"diskarbitrationd\\" OR process CONTAINS \\"fskit\\"" | grep {d} | tail -40', n=9000), flush=True)
        raise OSError(16, 'busy for a minute')
class Looks(File, l.Mac): pass


def see(what, ok):
    print('ok  ' if ok else 'BAD ', what, f'({time.time() - began:.0f} s)', flush=True)
    if not ok:
        bad.append(what)
def digest():
    with open(blank, 'rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


# A plan as it is made for the card, with a FAT of test-plan.py's.
for _ in range(16):
    line = b'new=%016x salt=%016x 2=%d 3=%d\n' % (int.from_bytes(os.urandom(8)), int.from_bytes(os.urandom(8)), layout.THREE[1][2], N)
    try:
        W.states(W.told(line)[1], W.told(line)[0], N)
        break
    except W.Alike:
        pass
with open(T / 'image', 'xb') as f:
    f.write(tp.boot(tp.archive(tp.writes(line))))
there = plan.files((T / 'image').read_bytes())[0]
(T / 'report').write_text(json.dumps({'cm4_write_sha256': {n: x for n, x in there.items() if x != 'a folder'}}))
want, _ = plan.make(T / 'image', T / 'report', T / 'plan')
(T / 'image').unlink()
see(f'a plan: {line.decode().strip()}', plan.writes(T / 'plan') == (line, POOL))

# A blank card, with something on it where no plan goes.
with open(blank, 'xb') as f:
    f.truncate(layout.SIZE)
d = attach()
out('diskutil', 'eraseDisk', 'ExFAT', 'Untitled', 'MBRFormat', d)
with open(blank, 'r+b') as f:
    for at in range(600 << 20, layout.SIZE, 97 << 20):
        f.seek(at)
        f.write(hashlib.shake_128(b'%d' % at).digest(5000))
mac, said, rec = Writes(), [], T / 'rec'
w.record(mac, d, rec, T / 'plan', T / 'ledger')
w.put(mac, d, rec, T / 'plan', want, T / 'ledger', said.append)
print('PASS: probe', flush=True); sys.exit(0)
print('   ', *said, sep='\n     ')
see('written, with a picture, and ejected', disk() is None and said[-1] == 'ejected' and any('a picture of it is in' in s for s in said) and (rec / 'before/picture.json').exists())
with open(blank, 'rb') as f:
    f.seek(POOL + (N - 1) * 512)
    see("the card's last sector has the old bytes", f.read() == plan.maker.sector(W.told(line)[1], 3, N - 1))
begin = digest()


def start(k, n=0):
    """What the unit would do to it: k writes, and n bytes of the next one."""
    new, _, _, _ = W.told(line)
    with open(blank, 'r+b') as f:
        for i, (at, length) in enumerate(W.writes(new, N)[:k + 1]):
            length = length if i < k else n
            for s in W.covered(at, length, 0, N) if length else ():
                f.seek(POOL + s * 512)
                b = f.read(512)
                f.seek(POOL + s * 512)
                f.write(W.laid(b, new, s, i, at, length))


def look(name, far, right, too_early=False, front=False):
    said, before = [], digest()
    if too_early:
        attach()

    def say(s):
        said.append(s)
        if s == 'PUT THE CARD IN NOW':
            threading.Timer(1, attach).start()
        if s.startswith('looking') and ' 0 of' in s:
            r = subprocess.run(['diskutil', 'mountDisk', disk()], capture_output=True, text=True)
            said.append(f'the Mac was asked for a mount: {r.returncode}')
    guard = l.Guard(120)
    try:
        changed = l.look(Looks(), guard, rec, say)
    except w.No as e:
        see(f'{name}: {e}', too_early and 'there already' in str(e) and not (rec / 'after').exists())
        if disk():
            out('hdiutil', 'detach', '/dev/' + disk())
        return
    finally:
        refused = [s for s in guard.hears() if s.startswith('REFUSED')]
        guard.end()
    if guard.p.poll() is None:
        bad.append(f'{name}: the guard is still there, and the disk is not')
    good, words = picture.judge(picture.Picture(rec / 'before'), picture.Picture(rec / 'after'), far)
    print('    ', *said, *words, W.verdict(good, far), sep='\n      ')
    see(f'{name}: the Mac was refused {len(refused)}, and no byte changed', refused and digest() == before and disk() is None and said[-1] == 'ejected')
    see(f'{name}: judged as it has to be', good == right and changed == front and not too_early)
    see(f'{name}: the program says the same', subprocess.run([sys.executable, '-B', HERE / 'picture.py', rec / 'before', rec / 'after', *map(str, far or ())], capture_output=True).returncode == (0 if right else 1))
    shutil.rmtree(rec / 'after')


def stopped():
    """A key that is pressed while it is read: no picture, and the Mac is kept from it until it is out."""
    said, before, guard = [], digest(), l.Guard(120)

    def say(s):
        said.append(s)
        if s == 'PUT THE CARD IN NOW':
            threading.Timer(1, attach).start()
        if s.startswith('looking') and ' 0 of' not in s:
            raise l.Stopped('SIGINT')
    try:
        l.look(Looks(), guard, rec, say)
        see('a key ends it', False)
    except l.Stopped:
        see('a key ends it, and no picture stays', said[-1].startswith('NO PICTURE. TAKE THE CARD OUT') and not [p for p in rec.iterdir() if p.name.startswith('after')])
    stays = guard.end(5)
    r = subprocess.run(['diskutil', 'mountDisk', disk()], capture_output=True, text=True)
    see(f'the guard stays: {stays}, and the Mac was refused a mount: {r.returncode}', stays == guard.p.pid and guard.p.poll() is None and '/dev/' + disk() + 's' not in out('mount').decode())
    out('hdiutil', 'detach', '/dev/' + disk())
    try:
        guard.p.wait(12)
    except subprocess.TimeoutExpired:
        guard.p.kill()
    see('and it ends behind the disk, and no byte changed', guard.p.returncode == 0 and digest() == before)


count = len(W.writes(W.told(line)[0], N))
look('one that is there too early', None, None, too_early=True)
stopped()
start(2, 262144 + 49664)
look('ended among the writes', (2, 262144, 131072), True)
start(count)
look('the whole list', None, True)
with open(blank, 'r+b') as f:
    f.seek(600 << 20)
    x = f.read(1)[0]
    f.seek(-1, 1)
    f.write(bytes([x ^ 1]))
look('the whole list, and one bit where nothing goes', None, False)
with open(blank, 'r+b') as f:
    f.seek(600 << 20)
    f.write(bytes([x]))
    f.seek((512 << 20) + 5)
    f.write(b'x')
look('the whole list, and one byte in the first partition', None, False, front=True)
see('nothing of it is attached', disk() is None and digest() != begin)
shutil.rmtree(T)
print(f'{"FAIL " + "; ".join(bad) if bad else "PASS"}, {time.time() - began:.0f} s')
sys.exit(bool(bad))
