#!/usr/bin/env python3
"""The pool on an emulated board's card, looked at from the host: does all of it read that can be read from here?

usage: tools/board-pool-check.py CARD ARCHIVE OUT [control]

CARD has the pool as partition 3; one that is called part.img is that partition alone. It is only read. OUT, a new directory, gets a
copy with its holes. Stratum's scrub goes over the copy first (tools/board-pool-scrub.c, built here): it reads the data of each file that it
has the key for, and checks it. The blocks of the pool's own tables it only counts: these are checked by who walks through them.
So Stratum's own server opens the copy then, with the key that ARCHIVE, the board's first RAM disk, has for it, and every folder is listed to its end and
every file read to its end.

Of the people's homes this says nothing. Each has a key of its own, looks empty from here, and the scrub counts its blocks without a look at
them. What was written there the guest of the next start has to read.

control: eight blocks of the copy are spoilt first, spread over those that have bytes in them, and the last line has to be "POOL BAD the
scrub". Not each of them has to be found: some may hold what is no longer in use.

It wants the host's Stratum in build/host-stratum (HOSTTOOLS names another), which a build of the image leaves there. Some ten seconds.
The last line is "POOL GOOD n blocks, m files" or "POOL BAD why"."""
import os, pathlib, re, struct, subprocess, sys, tempfile, time

HERE = pathlib.Path(__file__).resolve().parent
BLOCK = 4096
HOST = pathlib.Path(os.environ.get("HOSTTOOLS", HERE.parent / "build/host-stratum")).resolve()


def bad(why):
    print("POOL BAD " + why); sys.exit(1)


def member(archive, name):
    """One file of a newc archive."""
    b, at = archive.read_bytes(), 0
    while True:
        size, n = (int(b[at + i:at + i + 8], 16) for i in (54, 94)); here = b[at + 110:at + 109 + n].decode(); data = (at + 113 + n) & ~3
        if here == name: return b[data:data + size]
        if here == "TRAILER!!!": bad(f"{name} is not in the archive")
        at = (data + size + 3) & ~3


def copied(card, pool, control):
    """The partition into `pool`, its holes left out. How many bytes that were, of how many, and which blocks were spoilt."""
    with card.open("rb") as f, pool.open("xb") as to:
        base, size = 0, card.stat().st_size
        if card.name != "part.img":
            mbr = f.read(512); first, count = struct.unpack("<II", mbr[446 + 40:446 + 48]); base, size = first * 512, count * 512
            if mbr[510:] != b"\x55\xaa" or mbr[446 + 36] != 0x39 or not count: bad("no pool at partition 3")
        to.truncate(size); at, moved, full = base, 0, []
        while at < base + size:
            try: start = os.lseek(f.fileno(), at, os.SEEK_DATA)
            except OSError: break
            at = min(os.lseek(f.fileno(), start, os.SEEK_HOLE), base + size)
            while start < at:
                piece = os.pread(f.fileno(), min(1 << 20, at - start), start); to.seek(start - base); to.write(piece)
                if control: full += [(start - base + i) // BLOCK for i in range(0, len(piece), BLOCK) if piece[i:i + BLOCK].strip(b"\0")]
                start += len(piece); moved += len(piece)
        spoilt = [full[len(full) * i // 9] for i in range(1, 9)] if full else []
        for block in spoilt: to.seek(block * BLOCK + 100); to.write(b"spoilt by board-pool-check.py")
    return moved, size, spoilt


def scrub(out):
    """Stratum's scrub, built here."""
    cache = (HOST / "CMakeCache.txt").read_text(); told = lambda name: re.search(rf"^{name}:\w+=(.*)$", cache, re.M)[1]
    # They use each other, and GNU's linker looks at each once unless it is told otherwise.
    several = ("-Wl,--start-group", "-Wl,--end-group") if sys.platform == "linux" else ()
    built = subprocess.run([told("CMAKE_C_COMPILER"), "-O1", "-I", told("CMAKE_HOME_DIRECTORY") + "/include", str(HERE / "board-pool-scrub.c"), *several[:1], *map(str, sorted(HOST.rglob("*.a"))), *several[1:], told("pkgcfg_lib_LIBSODIUM_sodium"), "-o", str(out / "scrub")], capture_output=True, text=True)
    if built.returncode: bad("the scrub does not build: " + built.stderr[-400:])
    return out / "scrub"


def scrubbed(pool, key, out):
    """How many blocks the scrub went over, and none that it looked at was broken."""
    tool = scrub(out)
    try: r = subprocess.run(["nice", str(tool), str(pool), str(key)], capture_output=True, text=True, timeout=300)
    except subprocess.TimeoutExpired: bad("the scrub does not end")
    print("scrub:", (r.stdout + r.stderr).strip(), flush=True); found = re.search(r"state \d+ verified (\d+) failed 0 repaired 0 unrepairable 0 ranges \d+ maps [12] restored 0$", r.stdout, re.M)
    if r.returncode or not found: bad("the scrub")
    return found[1]


def read(pool, key, out):
    """How many files the server gives out, each read to its end."""
    with tempfile.TemporaryDirectory(dir="/tmp") as d, (out / "server.log").open("w") as log:       # the name of a socket has to be short
        sock = pathlib.Path(d) / "f"
        server = subprocess.Popen(["nice", str(HOST / "src/cmd/stratumd/stratumd"), str(pool), "--listen", str(sock), "--keyfile", str(key), "--root-dataset", "1", "--backlog", "4"], stdout=log, stderr=log)
        ask = lambda *words: subprocess.run([str(HOST / "src/cmd/stratum-fs/stratum-fs"), "-s", str(sock), *words], stdin=subprocess.DEVNULL, capture_output=True, timeout=600)
        try:
            end = time.time() + 60
            while not sock.exists():
                if server.poll() is not None or time.time() > end: bad("the pool does not mount: " + (out / "server.log").read_text()[-300:].strip())
                time.sleep(0.1)
            files, left, broken = 0, [b"/"], []
            while left:
                folder = left.pop(); listed = ask("ls", "-0", folder)        # -0: a listing that stops before its end is an error, and a name may have any byte
                if listed.returncode: broken.append((folder, listed)); continue
                for kind, name in ((x[:1], x[2:]) for x in listed.stdout.split(b"\0")[:-1]):
                    path = folder.rstrip(b"/") + b"/" + name
                    if name in (b".", b".."): continue
                    if kind == b"d": left.append(path)
                    elif kind == b"-":
                        got = ask("read", path); files += 1
                        if got.returncode: broken.append((path, got))
            print(f"{files} files read, none of a home", flush=True)
            if broken: bad(f"{len(broken)} files or folders do not read: " + "; ".join(f"{p.decode(errors='replace')}: {r.stderr.decode(errors='replace').strip()[:80]}" for p, r in broken[:4]))
            if not files: bad("no file was read")
            return files
        finally:
            server.terminate()
            try: server.wait(20)
            except subprocess.TimeoutExpired: server.kill(); server.wait()


def main():
    if len(sys.argv) not in (4, 5) or sys.argv[4:] not in ([], ["control"]): sys.exit(__doc__)
    card, archive, out = (pathlib.Path(x).resolve() for x in sys.argv[1:4]); out.mkdir(); pool, key = out / "pool.img", out / "key"
    moved, size, spoilt = copied(card, pool, len(sys.argv) == 5); print(f"{moved >> 20} MiB of {size >> 20} copied" + (f", blocks {spoilt} spoilt" if spoilt else ""), flush=True)
    key.touch(0o600); key.write_bytes(member(archive, "bin/system.key")); key.chmod(0o400)
    blocks = scrubbed(pool, key, out); print(f"POOL GOOD {blocks} blocks, {read(pool, key, out)} files")


if __name__ == "__main__":
    main()
