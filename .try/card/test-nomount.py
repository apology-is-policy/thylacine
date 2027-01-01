"""test-nomount.py DIR: nomount.py over made-up disks of this Mac. A FAT that was not closed well (the Mac would write to it) on a disk of about the card's size: without nomount.py the Mac mounts it and its bytes change;
with it nothing is mounted, no byte changes, and it can be read. A disk of another size is mounted all the same. And when whoever started it is gone, it stays for as long as the disk does, and BEHIND seconds more: one that comes back is refused too. DIR is new.
The size is not the card's own, for that one may be in the reader now."""
import hashlib, importlib.util, os, pathlib, plistlib, re, subprocess, sys, time
HERE, there = pathlib.Path(__file__).resolve().parent, pathlib.Path(sys.argv[1]).resolve()
SIZE, OTHER, MIB = 63_864_569_856 - (3 << 20), 63_864_569_856 - (64 << 20), 1 << 20
there.mkdir()


def run(*a, **k): return subprocess.run(list(map(str, a)), capture_output=True, timeout=60, **k)


def attach(path, *more):
    r = run("hdiutil", "attach", "-plist", "-imagekey", "diskimage-class=CRawDiskImage", *more, path)
    if r.returncode: return None, [], r.stderr.decode()
    e = plistlib.loads(r.stdout)["system-entities"]
    dev = min((x["dev-entry"] for x in e), key=len)
    # The real card may be in the reader now: nothing here is done to a disk that is not one of these files.
    d = plistlib.loads(run("diskutil", "info", "-plist", dev).stdout)
    if not re.fullmatch(r"/dev/disk\d+", dev) or d.get("VirtualOrPhysical") != "Virtual" or d.get("BusProtocol") != "Disk Image": sys.exit(f"FAIL: {dev} is no disk of ours")
    return dev, [x["mount-point"] for x in e if x.get("mount-point")], ""


def mounts(dev): return [x for x in run("mount").stdout.decode().splitlines() if re.match(re.escape(dev) + r"(s\d+)* on ", x)]


def digest(path):
    with open(path, "rb") as f: return hashlib.sha256(f.read(40 * MIB)).hexdigest()


def card(name, size):
    path = there / name
    with open(path, "xb") as f:
        f.truncate(size)
        row = lambda kind, first, n: bytes([0, 254, 255, 255, kind, 254, 255, 255]) + first.to_bytes(4, "little") + n.to_bytes(4, "little")          # noqa: E731
        f.write(bytes(446) + row(0x0C, 2048, 65536 * 2) + bytes(48) + b"\x55\xaa")
    dev, _, why = attach(path, "-nomount")
    if not dev: sys.exit(f"FAIL: {why}")
    if (r := run("newfs_msdos", "-F", "32", "-v", "MADEUP", dev.replace("/dev/disk", "/dev/rdisk") + "s1")).returncode: sys.exit(f"FAIL: {r.stderr.decode()}")
    run("hdiutil", "detach", dev)
    return path


bad = []
# What an answer of ioreg means: only one that names this Mac's own disk can say that the card is not there.
spec = importlib.util.spec_from_file_location("nomount", HERE / "nomount.py"); m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
fixed, its, part = ({"Whole": w, "Size": n, "Removable": r} for w, n, r in ((True, SIZE + 512, False), (True, SIZE, True), (False, SIZE, True)))
real = m.subprocess.run
for have, want in (([fixed], False), ([fixed, part], False), ([fixed, its], True), ([its], True), ([], True), ([part], True), ([{**its, "Size": 512}], True), (None, True)):
    m.subprocess.run = lambda *a, **k: subprocess.CompletedProcess(a, 0, b"" if have is None else plistlib.dumps(have))
    if m.there(SIZE) != want: bad.append(f"over {have} it is {'not ' if want else ''}there")
m.subprocess.run = real
ours, other = card("ours", SIZE), card("other", OTHER)
begin = digest(ours)
no = subprocess.Popen([sys.executable, "-u", HERE / "nomount.py", str(SIZE), "120", "3"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
try:
    if no.stdout.readline() != "READY\n": sys.exit("FAIL: it does not stand")
    # As when a card comes in: the Mac mounts what it finds. hdiutil takes the whole disk away again when nothing of it was mounted.
    dev, at, why = attach(ours); time.sleep(3); print("with it, by itself:", dev, at, why.strip()[-60:])
    if dev: bad.append("it was mounted" if at else "it came, and nobody knows why"); run("hdiutil", "detach", dev)
    elif "no mountable file systems" not in why: bad.append("it did not come at all")
    dev, at, why = attach(ours, "-nomount"); time.sleep(1)
    if not dev: sys.exit(f"FAIL: it is not there without a mount either: {why}")
    if mounts(dev): bad.append("it was mounted though nobody asked")
    r = run("diskutil", "mountDisk", dev); print("asked for by hand:", r.returncode, (r.stdout + r.stderr).decode().strip()[:200])
    if mounts(dev): bad.append("it was mounted by hand")
    with open(dev.replace("/dev/disk", "/dev/rdisk"), "rb") as f: front = f.read(MIB)
    if front[510:512] != b"\x55\xaa": bad.append("it cannot be read")
    run("hdiutil", "detach", dev)
    if digest(ours) != begin: bad.append("its bytes changed")
    dev, at, _ = attach(other); time.sleep(2); print("another size:", dev, at)
    if not at: bad.append("a disk of another size was not mounted")
    run("hdiutil", "detach", dev)
finally:
    no.stdin.close(); said = no.stdout.read(); no.wait(20); print("it said:", said.split("\n"))
if "REFUSED" not in said or not said.endswith("OVER\n"): bad.append("it refused nothing, or did not end")
BEHIND = 12
# Whoever started it is gone, and has left the disk where it is.
no = subprocess.Popen([sys.executable, "-u", HERE / "nomount.py", str(SIZE), "150", str(BEHIND)], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
try:
    if no.stdout.readline() != "READY\n": sys.exit("FAIL: the second does not stand")
    dev, _, why = attach(ours, "-nomount")
    if not dev: sys.exit(f"FAIL: it is not there for the second: {why}")
    no.stdin.close(); no.stdout.close(); time.sleep(5)
    if no.poll() is not None: bad.append("it ends before the disk goes")
    r = run("diskutil", "mountDisk", dev); print("asked for by hand, and nobody listens:", r.returncode, (r.stdout + r.stderr).decode().strip()[:200])
    if mounts(dev): bad.append("it was mounted when nobody listened")
    run("hdiutil", "detach", dev)
    # Out for a while, longer than between two looks, and in again: twice, so that the two whiles together are more than BEHIND.
    for out in (7, 8):
        time.sleep(out)
        if no.poll() is not None: bad.append("it ends as soon as the disk is out"); break
        dev, at, why = attach(ours); print("out for", out, "s, and in again:", dev, at, why.strip()[-60:])
        if at: bad.append("it was mounted when it came back")
        dev, _, why = attach(ours, "-nomount") if not dev else (dev, at, why)
        if not dev: sys.exit(f"FAIL: it does not come back: {why}")
        time.sleep(3); run("hdiutil", "detach", dev)
    began = time.time()
    if digest(ours) != begin: bad.append("its bytes changed when nobody listened")
    try: print("it ends behind the disk:", no.wait(BEHIND + 12), no.stderr.read(), f"{time.time() - began:.0f} s")
    except subprocess.TimeoutExpired: bad.append("it stays though the disk is gone")
    if time.time() - began < BEHIND - 3: bad.append("it ends before its time")
finally:
    if no.poll() is None: no.kill(); no.wait()
dev, at, _ = attach(ours); time.sleep(4); print("without it:", dev, at); run("hdiutil", "detach", dev)
if not at or digest(ours) == begin: bad.append("without it nothing happens to such a disk either, so this shows nothing")
print("FAIL " + "; ".join(bad) if bad else "PASS")
sys.exit(bool(bad))
