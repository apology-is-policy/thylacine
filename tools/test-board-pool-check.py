#!/usr/bin/env python3
"""tools/board-pool-check.py over a made-up card, with a scrub and a server that are made up too: what is broken is POOL BAD.

No process is started. With --mutants the program is spoilt, and a case has to turn red each time."""
import contextlib, io, os, pathlib, re, struct, subprocess, sys, tempfile, types

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import hostc  # noqa: E402

SOURCE = (hostc.ROOT / "tools/board-pool-check.py").read_text()
KEY, BASE, SIZE = b"a key of 32 bytes, or thereabouts", 8, 64 * 4096
FULL = [3, 4, 5, 6, 7, 20, 21, 22, 23, 30, 41, 42, 43, 50, 51, 52, 60, 61]       # the blocks of the pool that have bytes in them
WORLD = {b"/": [b"d home", b"d bin", b"- a", b"l gone", b"? odd"], b"/home": [b"d ann"], b"/home/ann": [], b"/bin": [b"- cat", b"- two words", b"- a\nb"], b"/a": 0, b"/bin/cat": 0, b"/bin/two words": 0, b"/bin/a\nb": 0}
SCRUB = "state 3 verified 18 failed 0 repaired 0 unrepairable 0 ranges 2 maps 2 restored 0"


class Clock:
    now = 0.0
    def time(self): return self.now
    def sleep(self, seconds): self.now += seconds


class Processes:
    """What stands for the module subprocess."""
    TimeoutExpired, DEVNULL = subprocess.TimeoutExpired, 0

    def __init__(self, faults): self.f, self.ended, self.pool, self.key, self.polled = faults, False, b"", None, 0

    def run(self, words, **_):
        words = [os.fsencode(w) for w in words]; done = lambda code, out=b"", err=b"", text=False: types.SimpleNamespace(returncode=code, stdout=out.decode() if text else out, stderr=err.decode() if text else err)
        if words[0] == b"cc": return done(1 if "no build" in self.f else 0, err=b"no such header", text=True)
        if words[0] == b"nice":
            if "endless" in self.f: raise subprocess.TimeoutExpired("scrub", 300)
            self.pool, self.key = pathlib.Path(os.fsdecode(words[2])).read_bytes(), pathlib.Path(os.fsdecode(words[3])).read_bytes()
            return done(self.f.get("rc", 0), self.f.get("scrub", SCRUB).encode(), text=True)
        world = {**WORLD, **self.f.get("world", {})}; op, *rest = words[3:]; path = rest[-1]; what = world.get(path, "no such file")
        if isinstance(what, str): return done(5, err=b"stratum-fs: " + what.encode())
        if op == b"read": return done(0, b"bytes") if what == 0 else done(6)
        names = [b"d .", b"d ..", *what]; short = path in self.f.get("short", ())
        if rest[0] == b"-0": return done(5 if short else 0, b"".join(n + b"\0" for n in names), b"the listing stopped before its end" if short else b"")
        return done(0, b"".join(n + b"\n" for n in names), b"the listing stopped before its end" if short else b"")

    def Popen(self, words, stdout=None, **_):
        self.server = [str(w) for w in words]; stdout.write("the server says why\n"); stdout.flush()
        if "no server" not in self.f: pathlib.Path(self.server[self.server.index("--listen") + 1]).touch()
        return self
    def poll(self): self.polled += 1; return 1 if "no server" in self.f else None
    def terminate(self): self.ended = True
    def wait(self, _=None): return 0
    def kill(self): pass


def archive(names):
    out = b""
    for name, data in [*names, ("TRAILER!!!", b"")]:
        n = name.encode() + b"\0"; head = b"070701" + b"".join(b"%08X" % x for x in (0, 0, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(n), 0))
        out += (head + n).ljust((110 + len(n) + 3) & ~3, b"\0") + data.ljust((len(data) + 3) & ~3, b"\0")
    return out


def one(text, faults):
    """The verdict's last line and the exit status, and what is wrong beside them."""
    with tempfile.TemporaryDirectory() as d:
        d = pathlib.Path(d).resolve(); host = d / "host"; host.mkdir(); (host / "CMakeCache.txt").write_text("CMAKE_C_COMPILER:FILEPATH=cc\nCMAKE_HOME_DIRECTORY:INTERNAL=/src\npkgcfg_lib_LIBSODIUM_sodium:FILEPATH=/lib/s\n")
        alone = "alone" in faults; card = d / ("part.img" if alone else "card.img"); base = 0 if alone else BASE * 512
        with card.open("wb") as f:
            if not alone: mbr = bytearray(512); mbr[446 + 36] = faults.get("kind", 0x39); mbr[446 + 40:446 + 48] = struct.pack("<II", BASE, SIZE // 512); mbr[510:] = b"\x55\xaa"; f.write(mbr)
            for n in FULL: f.seek(base + n * 4096); f.write(bytes([n]) * 4096)
            f.truncate(base + SIZE + (0 if alone else 4096))
        was = card.read_bytes(); ram = d / "ram"; ram.write_bytes(archive([("bin/cat", b"cat!!"), (faults.get("name", "bin/system.key"), KEY)]))
        m = types.ModuleType("check"); m.__file__ = str(hostc.ROOT / "tools/board-pool-check.py"); exec(compile(text, "board-pool-check.py", "exec"), m.__dict__)
        p = Processes(faults); m.HOST, m.subprocess, m.time = host, p, Clock(); argv, sys.argv = sys.argv, ["check", str(card), str(ram), str(d / "out"), *["control"] * ("control" in faults)]; told = io.StringIO()
        try:
            with contextlib.redirect_stdout(told): code = m.main() or 0
        except SystemExit as e: code = e.code
        finally: sys.argv = argv
        last = (told.getvalue().splitlines() or [""])[-1]; pool = was[base:base + SIZE]; changed = [n for n in range(SIZE // 4096) if p.pool and p.pool[n * 4096:][:4096] != pool[n * 4096:][:4096]]
        if card.read_bytes() != was: return "the card was written to"
        if p.pool and (p.key != KEY or len(p.pool) != SIZE): return "another key, or another size of the pool"
        if p.pool and ("control" in faults) != (len(changed) == 8 and set(changed) <= set(FULL)) or changed and "control" not in faults: return f"blocks {changed} are not the card's"
        if hasattr(p, "server") and (not p.ended or p.server[p.server.index("--keyfile") + 1] != str(d / "out/key")): return "the server goes on, or has another key"
        return f"{code} {last}" if m.time.now < 1 else "it waited for a server that had ended"


CASES = [
    ("a good pool", {}, "0 POOL GOOD 18 blocks, 4 files"), ("the partition alone", {"alone": 1}, "0 POOL GOOD 18 blocks, 4 files"),
    ("the control", {"control": 1, "rc": 1, "scrub": SCRUB.replace("failed 0", "failed 6")}, "1 POOL BAD the scrub"),
    ("a broken block", {"scrub": SCRUB.replace("failed 0", "failed 1")}, "1 POOL BAD the scrub"), ("a block that was repaired", {"scrub": SCRUB.replace("repaired 0", "repaired 1")}, "1 POOL BAD the scrub"),
    ("a map that had nodes free that are in use", {"scrub": SCRUB.replace("restored 0", "restored 10")}, "1 POOL BAD the scrub"), ("a scrub that says nothing of the map", {"scrub": SCRUB.replace(" restored 0", "")}, "1 POOL BAD the scrub"), ("a commit was under way", {"scrub": SCRUB.replace("maps 2", "maps 1")}, "0 POOL GOOD"), ("no map is whole", {"scrub": SCRUB.replace("maps 2", "maps 0")}, "1 POOL BAD the scrub"),
    ("a scrub that says that it failed", {"rc": 1}, "1 POOL BAD the scrub"), ("a scrub that does not end", {"endless": 1}, "1 POOL BAD the scrub does not end"), ("a scrub that does not build", {"no build": 1}, "1 POOL BAD the scrub does not build"),
    ("a folder that does not list", {"world": {b"/home": "corrupt metadata"}}, "1 POOL BAD 1 files or folders do not read: /home: stratum-fs: corrupt metadata"),
    ("the root does not list", {"world": {b"/": "corrupt metadata"}}, "1 POOL BAD 1 files or folders do not read: /: "),
    ("a listing that stops before its end", {"short": [b"/bin"]}, "1 POOL BAD 1 files or folders do not read: /bin: the listing stopped"),
    ("a file that does not read", {"world": {b"/bin/two words": "I/O error"}}, "1 POOL BAD 1 files or folders do not read: /bin/two words: stratum-fs: I/O error"),
    ("a pool without a file", {"world": {b"/": [b"d home"]}}, "1 POOL BAD no file was read"), ("a pool that does not mount", {"no server": 1}, "1 POOL BAD the pool does not mount: the server says why"),
    ("no pool on the card", {"kind": 0x0c}, "1 POOL BAD no pool at partition 3"), ("an archive without the key", {"name": "bin/other.key"}, "1 POOL BAD bin/system.key is not in the archive"),
]
FAULTS = [
    ('ask("ls", "-0", folder)', 'ask("ls", folder)'), ("broken.append((folder, listed)); continue", "continue"), ("if got.returncode: broken", "if 0: broken"), ("if broken: bad(", "if 0: bad("), ("if not files: bad(", "if 0: bad("),
    ("left.append(path)", "pass"), ("x[2:]) for x", "x[2:].split()[-1]) for x"), ('elif kind == b"-":', "else:"), ("if r.returncode or not found", "if not found"), ("if r.returncode or not found", "if r.returncode"), ("failed 0 repaired 0", r"failed \d+ repaired 0"), ("repaired 0 unrepairable", r"repaired \d+ unrepairable"), (r"restored 0$", r"restored \d+$"), (r" restored 0$", ""), ("maps [12]", "maps 2"), ("maps [12]", "maps [012]"),
    ("if built.returncode: bad", "if 0: bad"), ("if control: full +=", "if 0: full +="), ("(block * BLOCK + 100)", "(100)"), ("for block in spoilt: to", "for block in full[:8]: f = to = card.open('r+b'); to"), ("base, size = first * 512, count * 512", "base, size = first * 512 + 4096, count * 512"),
    ('!= 0x39 or', '== 0 or'), ("to.seek(start - base)", "to.seek(start)"), ('"bin/system.key"', '"bin/cat"'), ("            server.terminate()\n", "            pass\n"), ("server.poll() is not None or ", ""),
]


def red(text):
    for name, faults, want in CASES:
        try: got = one(text, faults)
        except Exception as e: got = f"{type(e).__name__}: {e}"
        if not got.startswith(want): return name, got
    return None


def main():
    logs, mutants = hostc.arguments(__doc__); bad = 0
    for name, faults, want in CASES:
        got = one(SOURCE, faults); ok = got.startswith(want); bad += not ok; print(("PASS " if ok else "FAIL ") + f"{name} -> {got[:200]}" + ("" if ok else f" (wanted: {want})"))
    for old, new in FAULTS if mutants and not bad else ():
        if SOURCE.count(old) != 1: print(f"FAIL this stands {SOURCE.count(old)} times in the program: {old}"); bad += 1; continue
        seen = red(SOURCE.replace(old, new)); bad += not seen; print(f"{'seen' if seen else 'NOT SEEN'} {old} -> {new}: {seen}")
    print(f"{len(CASES)} cases, {len(FAULTS) if mutants else 0} faults, {bad} bad"); return bool(bad)


if __name__ == "__main__":
    sys.exit(main())
