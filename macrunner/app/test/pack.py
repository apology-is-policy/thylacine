#!/usr/bin/env python3
"""pack.py: macrunner/pack-guest.py over a made-up build directory. What it packs unpacks to what was there;
every image is refused without --developer, and one that was packed with it by --check, with its mark or
without; so are a key of another bake, and a text that lies over the edge of two of the packer's reads. No build, no guest; a few
seconds.
  blind to: whether a real build has other secrets in it than the ones the packer knows of."""
import os, shutil, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
PACK = os.path.join(HERE, "..", "..", "pack-guest.py")
SWORD = b"correct-horse-battery-staple-v1"
MIB = 1 << 20
bad = 0


def say(ok, what):
    global bad
    bad += not ok
    print(("ok:   " if ok else "FAIL: ") + what)


def pack(*args):
    r = subprocess.run([sys.executable, "-B", PACK, *args], capture_output=True, text=True)
    return r.returncode, r.stdout + r.stderr


def refused(what, word, *args):
    rc, said = pack(*args)
    say(rc != 0 and word in said, f"{what}: refused" + ("" if rc and word in said else f" was wanted for {word!r}: rc {rc}, {said!r}"))


def put(path, parts, size=None):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        for at, data in parts:
            f.seek(at)
            f.write(data)
        if size:
            f.truncate(size)


def unpack(out):
    """The files as the manifest has them, by the rules app/src/install.rs reads it with."""
    files, name = {}, None
    with open(os.path.join(out, "data"), "rb") as data, open(os.path.join(out, "manifest")) as m:
        assert next(m) == "thylacine guest 1\n"
        for line in m:
            w = line.split()
            if w[0] == "file":
                name = w[1]
                files[name] = bytearray(int(w[2]))
            elif w[0] == "run":
                at, n = int(w[1]), int(w[2])
                files[name][at:at + n] = data.read(n)
        assert not data.read(1)
    return files


with tempfile.TemporaryDirectory(prefix="tb.pack.") as tmp:
    build, out = os.path.join(tmp, "build"), os.path.join(tmp, "out")
    key = os.urandom(3656)
    pool = [(0, b"first"), (5 * MIB + 7, os.urandom(300000)), (40 * MIB - 3, b"end")]
    put(os.path.join(build, "kernel/thylacine.bin"), [(0, os.urandom(100000))])
    put(os.path.join(build, "ramfs.cpio"), [(0, b"070701" + key + b"rest" * 5000)])
    put(os.path.join(build, "fixtures/pool.img.baked-snapshot"), pool, 64 * MIB)
    put(os.path.join(build, "fixtures/pool.img"), [(0, b"what a guest wrote")], 64 * MIB)
    put(os.path.join(build, "fixtures/system.key.baked-snapshot"), [(0, key)])
    mk = os.path.join(HERE, "../../../tools/mkdisk.py")
    disk = os.path.join(build, "disk.img")
    subprocess.run([sys.executable, "-B", mk, disk, str(MIB)], check=True, stdout=subprocess.DEVNULL)
    with open(disk, "rb") as f:
        fresh = f.read()
    put(os.path.join(tmp, "x/disk"), [(0, fresh[:4096] + b"a guest was here" + fresh[4112:])])
    shutil.copyfile(os.path.join(tmp, "x/disk"), disk)

    refused("an image without a word about whose it is", "in this repository", build, out)
    say(not os.path.exists(out), "and nothing of it is left")
    rc, said = pack("--developer", build, out)
    say(rc == 0, f"a developer's is packed{'' if rc == 0 else ': ' + said}")
    if rc == 0:
        got = unpack(out)
        same = lambda name, path: got[name] == open(os.path.join(build, path), "rb").read()
        say(same("kernel/thylacine.bin", "kernel/thylacine.bin") and same("ramfs.cpio", "ramfs.cpio"), "its kernel and ramfs are the build's")
        say(same("fixtures/pool.img", "fixtures/pool.img.baked-snapshot"), "its pool is the baked one, holes and all")
        say(bytes(got["disk.img"]) == fresh, "its disk is a new one")
        say(sorted(os.listdir(out)) == ["data", "for", "manifest"], "and nothing else is there")
        say(os.path.getsize(os.path.join(out, "data")) < 8 * MIB, "what is empty is not packed")
        refused("a developer's image, asked about", "developer's", "--check", out)
        mark = os.path.join(out, "for")
        os.remove(mark)
        refused("a guest that does not say whom it is for", "nothing says", "--check", out)
        put(mark, [])
        refused("one that says nothing in words", "developer's", "--check", out)
        put(mark, [(0, b"people\n")])
        rc, said = pack("--check", out, "/no/such/home")
        say(rc == 0, "against one for people, without the texts, there is nothing")
        with open(os.path.join(out, "data"), "r+b") as f:
            f.seek(MIB - 9)
            f.write(b"/Users/somebody")
        refused("a text over the edge of two reads", "/Users/somebody", "--check", out, "/Users/somebody")
        with open(os.path.join(out, "data"), "r+b") as f:
            f.seek(2 * MIB - 5)
            f.write(SWORD)
        refused("the accounts' public password", "public passwords", "--check", out)
    put(os.path.join(build, "fixtures/system.key.baked-snapshot"), [(0, os.urandom(3656))])
    refused("a pool of another bake", "two bakes", "--developer", build, os.path.join(tmp, "out2"))
    os.remove(os.path.join(build, "ramfs.cpio"))
    refused("a build with a file missing", "no ramfs.cpio", "--developer", build, os.path.join(tmp, "out3"))
print("PASS" if not bad else f"{bad} failed")
sys.exit(bool(bad))
