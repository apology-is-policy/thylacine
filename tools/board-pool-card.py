#!/usr/bin/env python3
"""The pool for the machine that has Stratum's server write files to a card that may be lost (docs/BOARD-STORAGE-DESIGN.md section 14, docs/BOARD-POOL-LIST.md section 2).

make OUT SYSTEM POOL   OUT, a new directory, gets pool.img, a pool as large as POOL sectors with one file in it, its key system.key, and the lines of both starts,
                       start-1.card and start-2.card, one of which the RAM archive takes as /board-pool.card. SYSTEM is how many sectors partition 2 has.
lay OUT CARD           All that Stratum's tools have written to that pool, zeros too, into partition 3 of CARD, an image that is there. The rest of it keeps what it has.

Each pool has a key of its own, which opens no other, and nothing here ever says what it is. What was made is looked at by tools/board-pool-judge.py before OUT comes to be.
It wants the host's Stratum in build/host-stratum (HOSTTOOLS names another). This never opens a device: who puts the image on a card names the card.
"""
import argparse, hashlib, importlib.util, os, pathlib, re, shutil, signal, stat, struct, subprocess, sys, tempfile, time

HERE = pathlib.Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("board_pool_judge", HERE / "board-pool-judge.py")
judge = importlib.util.module_from_spec(spec)
spec.loader.exec_module(judge)
HOST = pathlib.Path(os.environ.get("HOSTTOOLS", HERE.parent / "build/host-stratum")).resolve()
SECTOR, LEAST, WHO = 512, 8192, str(judge.WHO)


def line(start: int, salt: int, system: int, pool: int) -> bytes:
    return b"start=%d salt=%016x 2=%d 3=%d\n" % (start, salt, system, pool)


def run(*what, **more) -> None:
    done = subprocess.run([str(w) for w in what], capture_output=True, text="input" not in more, timeout=300, **more)
    if done.returncode:
        raise ValueError(f"{pathlib.Path(what[0]).name} ends with {done.returncode}: {str(done.stderr)[-400:]}")


def fill(there: pathlib.Path, salt: int, pool: int) -> None:
    part, key = there / "pool.img", there / "system.key"
    run(HOST / "src/cmd/stratum-mkfs/stratum-mkfs", part, "--size", pool * SECTOR, "--keyfile", key, "--cipher", "xchacha20-siv", "--seed", "0x" + os.urandom(8).hex(), "--root-uid", WHO, "--root-gid", WHO)
    key.chmod(0o400)
    with tempfile.TemporaryDirectory(dir="/tmp") as d, (there / "made.log").open("w") as log:       # the name of a socket has to be short
        sock = pathlib.Path(d) / "f"
        server = subprocess.Popen([str(HOST / "src/cmd/stratumd/stratumd"), str(part), "--listen", str(sock), "--keyfile", str(key), "--root-dataset", "1", "--backlog", "4", "--bake-owner-uid", WHO, "--bake-owner-gid", WHO],
                                  stdin=subprocess.DEVNULL, stdout=log, stderr=log)
        said = lambda: (there / "made.log").read_text().splitlines()
        try:
            end = time.monotonic() + 60
            while not any("bound and ready" in s for s in said()):
                if server.poll() is not None or time.monotonic() > end:
                    raise ValueError(f"no server takes the new pool: {' | '.join(said())[-400:]}")
                time.sleep(0.05)
            ask = HOST / "src/cmd/stratum-fs/stratum-fs", "-s", sock
            run(*ask, "write", "-m", "644", "/this-pool", input=judge.found_by(1, salt)["/this-pool"].body)
            run(*ask, "sync")
            server.send_signal(signal.SIGTERM)
            if server.wait(60) or said() != [f"stratumd: serving {part} on {sock} (backlog=4, msize=8388608, ds=1, ro=0)", f"stratumd: bound and ready (serving {sock})", "stratumd: clean shutdown"]:
                raise ValueError(f"the server of the new pool did not end in order: {' | '.join(said())[-400:]}")
        finally:
            if server.poll() is None:
                server.kill()
                server.wait()


def make(out: pathlib.Path, system: int, pool: int, salt: int) -> None:
    if min(system, pool) < LEAST or system + pool >= 1 << 32 or pool % 8:
        raise ValueError(f"each partition wants {LEAST} sectors, the two have to fit a partition table, and the pool wants whole blocks of 4096 bytes")
    if os.path.lexists(out):
        raise ValueError(f"{out} is there")
    there = pathlib.Path(tempfile.mkdtemp(prefix=".pool-", dir=out.parent))
    try:
        fill(there, salt, pool)
        for start in (1, 2):
            (there / f"start-{start}.card").write_bytes(line(start, salt, system, pool))
        (there / "look").mkdir()
        status, said = judge.judge(judge.look(there / "pool.img", there / "system.key", pool, there / "look"), line(1, salt, system, pool), "before", "")
        if status:
            raise ValueError(f"the new pool is not the one of the text: {said[0]}")
        shutil.rmtree(there / "look")
        os.rename(there, out)
    except BaseException:
        shutil.rmtree(there)
        raise


def pieces(part: pathlib.Path) -> list[tuple[int, int]]:
    """Place and length of each run that the file system keeps of it."""
    out, size = [], part.stat().st_size
    with part.open("rb") as f:
        at = 0
        while at < size:
            try:
                at = os.lseek(f.fileno(), at, os.SEEK_DATA)
            except OSError:
                break
            end = os.lseek(f.fileno(), at, os.SEEK_HOLE)
            out.append((at, end - at))
            at = end
    if not out or len(out) > 1000:
        raise ValueError(f"{part} has {len(out)} runs of bytes")
    return out


def lay(made: pathlib.Path, card: pathlib.Path) -> str:
    _, system, pool = map(int, re.fullmatch(rb"start=1 salt=([0-9a-f]{16}) 2=(\d+) 3=(\d+)\n", (made / "start-1.card").read_bytes()).expand(rb"0 \2 \3").split())
    with card.open("r+b") as f, (made / "pool.img").open("rb") as g:
        if not stat.S_ISREG(os.fstat(f.fileno()).st_mode):
            raise ValueError(f"{card} is no image in a file")
        table = f.read(SECTOR)
        rows = [struct.unpack_from("<I", table, 446 + 16 * i + 12)[0] for i in (1, 2)]
        kinds = [table[446 + 16 * i + 4] for i in (1, 2)]
        first, = struct.unpack_from("<I", table, 446 + 32 + 8)
        if table[510:] != b"\x55\xaa" or kinds != [0x39] * 2 or rows != [system, pool]:
            raise ValueError(f"{card} has other partitions than this pool was made for")
        runs, seal = pieces(made / "pool.img"), hashlib.sha256()
        for at, length in runs:
            g.seek(at)
            f.seek(first * SECTOR + at)
            while length:
                piece = g.read(min(length, 1 << 20))
                if not piece:
                    raise ValueError("the pool ends before its runs do")
                seal.update(struct.pack("<QQ", at, len(piece)) + piece)
                f.write(piece)
                at, length = at + len(piece), length - len(piece)
        f.flush()
        os.fsync(f.fileno())
    return f"{sum(n for _, n in runs)} bytes in {len(runs)} runs, {seal.hexdigest()[:16]}"


def main() -> int:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="what", required=True)
    m, l = sub.add_parser("make"), sub.add_parser("lay")
    for q in (m, l):
        q.add_argument("out", type=pathlib.Path)
    m.add_argument("system", type=int)
    m.add_argument("pool", type=int)
    m.add_argument("--salt", help="16 hex digits, else new ones")
    l.add_argument("card", type=pathlib.Path)
    a = p.parse_args()
    try:
        if a.what == "lay":
            print(f"{a.card}: {lay(a.out, a.card)}")
            return 0
        if a.salt is not None and not re.fullmatch("[0-9a-f]{16}", a.salt):
            p.error("--salt wants 16 hex digits")
        salt = int(a.salt, 16) if a.salt else int.from_bytes(os.urandom(8), "big")
        make(a.out.absolute(), a.system, a.pool, salt)
        print(f"{a.out}: {line(1, salt, a.system, a.pool).decode()}", end="")
        return 0
    except (OSError, ValueError, subprocess.SubprocessError, judge.Bad, judge.Untold) as e:
        sys.exit(f"FAIL: {e}")


if __name__ == "__main__":
    sys.exit(main())
