#!/usr/bin/env python3
"""pack.py: macrunner/pack-guest.py over a made-up build directory. What it packs unpacks to what was there;
an image is refused without --developer unless its own bake says that it has no owner, and one that was
packed with it by --check; so are a ramfs with a file that people do not get, a key of another bake, and a text that lies over the edge of two of the packer's reads. No build, no guest; a few
seconds.
  blind to: whether a real build has other secrets in it than the ones the packer knows of."""
import hashlib, importlib, io, os, shutil, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "../../../tools"))
import mkcpio
people_image = importlib.import_module("people-image")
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


def archive(*files):
    """A ramfs with these files, as (name, bytes)."""
    f = io.BytesIO()
    for name, data in (("bin", b""), *files):
        mkcpio.emit_entry(f, name, data, 0o040755 if name == "bin" else 0o100755)
    mkcpio.emit_entry(f, "TRAILER!!!", b"", 0)
    return f.getvalue()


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
        length = data.tell()
        data.seek(0)
        assert w == ["end", str(length), hashlib.sha256(data.read()).hexdigest()], w
    return files


with tempfile.TemporaryDirectory(prefix="tb.pack.") as tmp:
    build, out = os.path.join(tmp, "build"), os.path.join(tmp, "out")
    key = os.urandom(3656)
    pool = [(0, b"first"), (5 * MIB + 7, os.urandom(300000)), (40 * MIB - 3, b"end")]
    put(os.path.join(build, "kernel/thylacine.bin"), [(0, os.urandom(100000))])
    # An image for people has every program that they are told of.
    with open(people_image.LIST) as f:
        told = [name for name, ok in people_image.read_list(f.read()).items() if ok and name[0] != "/" and name not in ("bin/system.key", "bin/system-disk.key", "bin/system-disk.version")]
    system_key, version = os.urandom(3656), b"a build, a commit and " + os.urandom(8).hex().encode() + b"\n"
    whole = ("bin/system.key", key), ("bin/system-disk.key", system_key), ("bin/system-disk.version", version), *((name, b"rest" * (5000 if name == "bin/cat" else 5)) for name in told)
    put(os.path.join(build, "ramfs.cpio"), [(0, archive(*whole))])
    put(os.path.join(build, "fixtures/pool.img.baked-snapshot"), pool, 64 * MIB)
    put(os.path.join(build, "fixtures/pool.img"), [(0, b"what a guest wrote")], 64 * MIB)
    put(os.path.join(build, "fixtures/system.key.baked-snapshot"), [(0, key)])
    system_img, system_keys, system_version = (os.path.join(build, "fixtures", n) for n in ("system.img", "system-disk.key", "system-disk.version"))
    put(system_img, [(0, b"the system's"), (30 * MIB - 5, os.urandom(70000))], 48 * MIB)
    put(system_keys, [(0, system_key)])
    put(system_version, [(0, version)])
    mk = os.path.join(HERE, "../../../tools/mkdisk.py")
    disk = os.path.join(build, "disk.img")
    subprocess.run([sys.executable, "-B", mk, disk, str(MIB)], check=True, stdout=subprocess.DEVNULL)
    with open(disk, "rb") as f:
        fresh = f.read()
    put(os.path.join(tmp, "x/disk"), [(0, fresh[:4096] + b"a guest was here" + fresh[4112:])])
    shutil.copyfile(os.path.join(tmp, "x/disk"), disk)

    refused("an image without a word about its owner", "in this repository", build, out)
    say(not os.path.exists(out), "and nothing of it is left")
    word, last = os.path.join(build, "pool-contents"), os.path.join(build, "fixtures/system.key")
    put(last, [(0, key)])
    looked = "builder-paths=none\ntest-secrets=none\npeople-list=kept\n"
    for text in ("clade=OFF\ngoroot=OFF\n", "clade=OFF\nowner=baked\nnot-for-people=\n" + looked,
                 "owner=none\nowner=baked\nnot-for-people=\n" + looked, "owner=nonesuch\nnot-for-people=\n" + looked,
                 "owner=none\n", "owner=none\nnot-for-people= HALCYON_CONSOLE\n" + looked, "owner=none\nnot-for-people=\n",
                 "owner=none\nnot-for-people=\nbuilder-paths=none\npeople-list=kept\n", "owner=none\nnot-for-people=\ntest-secrets=none\npeople-list=kept\n",
                 "owner=none\nnot-for-people=\nbuilder-paths=none\ntest-secrets=none\n", ""):
        put(word, [(0, text.encode())])
        refused(f"one of which the bake said {text!r}", "in this repository", build, out)
    put(word, [(0, b"clade=OFF\ngoroot=OFF\nowner=none\nnot-for-people=\npayloads=\n" + looked.encode())])
    put(last, [(0, os.urandom(3656))])
    refused("the pool of the bake before the one that had no owner", "in this repository", build, out)
    os.remove(last)
    refused("one whose last bake left no key", "in this repository", build, out)
    put(last, [(0, key)])
    kernel, ramfs = os.path.join(build, "kernel/thylacine.bin"), os.path.join(build, "ramfs.cpio")
    def whom(path, word, of=None, made="a" * 40):
        with open(of or path, "rb") as f:
            put(path + ".for", [(0, f"{word} {hashlib.sha256(f.read()).hexdigest()}\nthylacine {made}\nstratum {'c' * 40}\n".encode())])
    refused("a build that does not say what it was", "thylacine.bin does not say", build, out)
    whom(ramfs, "people")
    whom(kernel, "developer")
    refused("a developer's kernel under a pool and a ramfs for people", "thylacine.bin does not say", build, out)
    whom(kernel, "people", ramfs)
    refused("a kernel made anew since that was said", "thylacine.bin does not say", build, out)
    whom(kernel, "people")
    whom(ramfs, "developer")
    refused("a developer's ramfs", "ramfs.cpio does not say", build, out)
    levers = b"tapestryd: test levers compiled in (the test-mode feature)"
    for what, words in (levers, "test levers"), (SWORD, "public password"):
        put(ramfs, [(0, archive(*whole, ("bin/ls", what)))])
        whom(ramfs, "people")
        refused(f"a ramfs for people with {what[:24]!r} in it", words, build, out)
    for name in "bin/pouch-hello", "bin/nobody-said":
        put(ramfs, [(0, archive(*whole, (name, b"more")))])
        whom(ramfs, "people")
        refused(f"a ramfs for people with {name} in it", name, build, out)
    put(ramfs, [(0, archive(*whole[:-1]))])
    whom(ramfs, "people")
    refused("a ramfs for people that lacks a program", whole[-1][0], build, out)
    put(ramfs, [(0, archive(*whole))])
    whom(ramfs, "people")
    people = os.path.join(tmp, "people")
    rc, said = pack(build, people)
    say(rc == 0 and pack("--check", people, "/no/such/home")[0] == 0, f"one without an owner is for people{'' if rc == 0 else ': ' + said}")
    come = lambda where: open(os.path.join(where, "from")).read() if os.path.exists(os.path.join(where, "from")) else "nothing"
    say(come(people) == "thylacine several\nstratum several\n", "a pool that names no commit is not of the kernel's")
    with open(word, "ab") as f:
        f.write(f"thylacine={'a' * 40}\nstratum={'c' * 40}\n".encode())
    one, two = os.path.join(tmp, "one"), os.path.join(tmp, "two")
    say(pack(build, one)[0] == 0 and come(one) == f"thylacine {'a' * 40}\nstratum {'c' * 40}\n", "one that is made of two commits alone names them")
    whom(kernel, "people", made="b" * 40)
    say(pack(build, two)[0] == 0 and come(two) == f"thylacine several\nstratum {'c' * 40}\n", "a kernel of another commit is seen")
    whom(kernel, "people")
    rc, said = pack("--developer", build, out)  # which holds for one without an owner too
    say(rc == 0, f"a developer's is packed{'' if rc == 0 else ': ' + said}")
    if rc == 0:
        got = unpack(out)
        same = lambda name, path: got[name] == open(os.path.join(build, path), "rb").read()
        say(same("kernel/thylacine.bin", "kernel/thylacine.bin") and same("ramfs.cpio", "ramfs.cpio"), "its kernel and ramfs are the build's")
        say(same("fixtures/pool.img", "fixtures/pool.img.baked-snapshot"), "its pool is the baked one, holes and all")
        say(same("fixtures/system.img", "fixtures/system.img"), "the system's disk is the build's, holes and all")
        say(bytes(got["disk.img"]) == fresh, "its disk is a new one")
        say(sorted(os.listdir(out)) == ["data", "for", "from", "manifest"], "and nothing else is there")
        say(os.path.getsize(os.path.join(out, "data")) < 8 * MIB, "what is empty is not packed")
        refused("a developer's image, asked about", "developer's", "--check", out)
        mark = os.path.join(out, "for")
        os.remove(mark)
        refused("a guest that does not say whom it is for", "nothing says", "--check", out)
        put(mark, [])
        refused("one that says nothing in words", "developer's", "--check", out)
        put(mark, [(0, b"people\n")])
        rc, said = pack("--check", out, "/no/such/home")
        say(rc == 0, f"against one for people, without the texts, there is nothing{'' if rc == 0 else ': ' + said}")
        with open(ramfs, "rb") as f:
            kept = f.read()
        put(ramfs, [(0, archive(*whole, ("bin/pouch-hello", b"more")))])
        more = os.path.join(tmp, "more")
        rc, said = pack("--developer", build, more)
        put(os.path.join(more, "for"), [(0, b"people\n")])
        refused("a packed ramfs with a test program", "bin/pouch-hello", "--check", more)
        put(ramfs, [(0, kept)])
        with open(os.path.join(out, "data"), "r+b") as f:
            f.seek(MIB - 9)
            f.write(b"/Users/somebody")
        refused("a text over the edge of two reads", "/Users/somebody", "--check", out, "/Users/somebody")
        with open(os.path.join(out, "data"), "r+b") as f:
            f.seek(3 * MIB - 5)
            f.write(levers)
        refused("a test lever in what is packed", "test levers", "--check", out)
        with open(os.path.join(out, "data"), "r+b") as f:
            f.seek(2 * MIB - 5)
            f.write(SWORD)
        refused("the accounts' public password", "public passwords", "--check", out)
    put(os.path.join(build, "fixtures/system.key.baked-snapshot"), [(0, os.urandom(3656))])
    refused("a pool of another bake", "two bakes", "--developer", build, os.path.join(tmp, "out2"))
    put(os.path.join(build, "fixtures/system.key.baked-snapshot"), [(0, key)])
    rc, said = pack("--developer", build, os.path.join(tmp, "again"))
    say(rc == 0, f"with the pool's own key it is packed again{'' if rc == 0 else ': ' + said}")
    for n, (path, good, bad_one, words) in enumerate([(system_keys, system_key, os.urandom(3656), "not the key of the system's disk"), (system_version, version, version.replace(b"build", b"bake"), "not the version of the system's disk"),
                                                      (system_version, version, b"", "not the version of the system's disk")]):
        put(path, [(0, bad_one)])
        refused(f"a system's disk of another bake, by its {os.path.basename(path)}", words, "--developer", build, os.path.join(tmp, f"out4{n}"))
        os.remove(path)
        refused(f"and one without its {os.path.basename(path)}", f"no fixtures/{os.path.basename(path)}", "--developer", build, os.path.join(tmp, f"out5{n}"))
        put(path, [(0, good)])
    os.rename(system_img, system_img + ".away")
    refused("a build without the system's disk", "no fixtures/system.img", "--developer", build, os.path.join(tmp, "out6"))
    os.rename(system_img + ".away", system_img)
    os.remove(os.path.join(build, "ramfs.cpio"))
    refused("a build with a file missing", "no ramfs.cpio", "--developer", build, os.path.join(tmp, "out3"))
print("PASS" if not bad else f"{bad} failed")
sys.exit(bool(bad))
