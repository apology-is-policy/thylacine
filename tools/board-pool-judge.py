#!/usr/bin/env python3
"""What a start of usr/board-read's board-pool has left of its pool, looked at from the host (docs/BOARD-STORAGE-DESIGN.md section 14, docs/BOARD-POOL-LIST.md).

usage: tools/board-pool-judge.py CARD KEY LINE OUT before|closed|calls|step [WHAT]

CARD is an image with the pool as partition 3; one that is called part.img or pool.img is that partition alone. It is only read. KEY is the pool's key file, and
LINE the file board-pool.card of the start's image. OUT, a new directory, gets a copy for Stratum's scrub and another one for its server, which reads it only.
before: nothing was written, so it is what the start had to find. closed: the good last line, so it is all that the list leaves.
calls 'synced=F asked=G short=N|none halt=good|no': the program's own numbers, from the line before its last one. step K: that line is missing, and K is the last step
that was seen to be saved, or 0.

The steps are read out of the text itself, whose digest is known here. Nothing of this comes from the program. It wants the host's Stratum in build/host-stratum (HOSTTOOLS names another,
and HOSTSHA256 the digest that it has to have). The first line says which it was, and which judge.
The last line begins with THE POOL IS, for the first two, or with IN ORDER, OUT OF ORDER, NOT ALLOWED or NO VERDICT. The status is 0 for a pool that is as it has to
be, 1 for one that is not, and 2 where there is no verdict."""
import hashlib, importlib.util, os, pathlib, re, signal, socket, struct, subprocess, sys, tempfile, time
from typing import NamedTuple

HERE = pathlib.Path(__file__).resolve().parent
TEXT, DIGEST = HERE.parent / "docs/BOARD-POOL-LIST.md", "6f08f0daa717c3453b29c8469df9e41cba84725107581b93b7f2d1fa2d417b49"
ALL, WHO, CHUNK, SECTOR = (1 << 64) - 1, 4294967294, 65536, 512
LABEL, BLOCK = 262144, 4096                       # include/stratum/super.h: four of them, two at each end of the disk
LONG = "/one/long-" + "".join("abcdefghijklmnopqrstuvwxyz"[j % 26] for j in range(250))
# What a few get at their birth, for their own sake or for their folder's. All others have 0644 and 0755.
MODES = {"/one/len-1": 0o600, "/one/len-513": 0o755, "/one/a/b": 0o700, "/one/a/b/c": 0o700, "/one/a/b/c/d": 0o700, "/one/a/b/c/d/deep": 0o600}


class Bad(Exception):
    """The pool is not what it may be."""


class Untold(Exception):
    """Something here did not work, and that says nothing of the pool."""


# ---- the text, sections 1 to 5

def mix(n: int) -> int:
    n = (n + 0x9E3779B97F4A7C15) & ALL
    n = ((n ^ n >> 30) * 0xBF58476D1CE4E5B9) & ALL
    n = ((n ^ n >> 27) * 0x94D049BB133111EB) & ALL
    return n ^ n >> 31


def stream(salt: int, t: int, at: int, n: int) -> bytes:
    """Bytes at to at + n - 1 of that stream."""
    key, first = mix(salt ^ mix(t)), at // 8
    words = [mix((key + w) & ALL) for w in range(first, (at + n + 7) // 8)]
    return struct.pack(f"<{len(words)}Q", *words)[at - 8 * first:][:n]


class Node(NamedTuple):
    mode: int
    body: bytes | None                # None: a folder


class Call(NamedTuple):
    """One that has a number. `path` is the name that it changes, `to` the new one of a rename, `body` what a write has."""
    step: int
    what: str
    path: str = ""
    at: int = 0
    body: bytes = b""
    mode: int = 0
    to: str = ""


def parent(path: str) -> str:
    return path.rsplit("/", 1)[0] or "/"


def steps(start: int) -> list[tuple]:
    text = TEXT.read_bytes()
    if hashlib.sha256(text).hexdigest() != DIGEST:
        raise Untold(f"{TEXT.name} is another version than the one that this was written for")
    part = text.decode("ascii").split(f"\n## {3 + start}. The list of start {start}\n")[1].split("\n## ")[0].replace("`/one/`LONG", f"`{LONG}`")
    rows = re.findall(r"^\| (\d+) \| ([A-Z]+) \| (`[^|]*) \|$", part, re.M)
    said = re.search(r"^(\d+) steps, which write (\d+) bytes\. They are (\d+) calls", part, re.M)
    if [int(r[0]) for r in rows] != list(range(1, int(said[1]) + 1)):
        raise Untold("the steps of the text cannot be read")
    return [(word, *re.findall(r"`([^`]+)`", rest), *map(int, re.sub(r"`[^`]+`", "", rest).split())) for _, word, rest in rows]


def calls(start: int, salt: int, pool: dict[str, Node]) -> tuple[list[Call], dict[str, Node]]:
    """All calls of a start that have a number, and the pool behind them."""
    out: list[Call] = []
    pool = dict(pool)

    def add(*call, **more):
        out.append(Call(k, *call, **more))
        behind(pool, out[-1])

    def write(path, a, b, i=0):
        body = stream(salt, (start << 32) + (k << 16) + i, a, b - a)
        for at in range(0, b - a, CHUNK):
            add("write", path, a + at, body[at:at + CHUNK])

    for k, (word, p, *rest) in enumerate(steps(start), 1):
        last = k > len(steps(start)) - 3
        sync = (lambda path: None) if last else lambda path: add("sync", path)
        if word == "DIR":
            add("mkdir", p, mode=MODES.get(p, 0o755)); sync(parent(p))
        elif word == "FILE":
            add("create", p, mode=MODES.get(p, 0o644)); write(p, 0, rest[0]); sync(p); sync(parent(p))
        elif word == "MORE":
            write(p, len(pool[p].body), rest[0]); sync(p)
        elif word == "OVER":
            write(p, rest[0], rest[0] + rest[1]); sync(p)
        elif word == "SIZE":
            add("size", p, rest[0]); sync(p)
        elif word == "MOVE":
            add("rename", p, to=rest[0]); sync(parent(p))
            if parent(rest[0]) != parent(p):
                sync(parent(rest[0]))
        elif word in ("DROP", "RMDIR"):
            add("remove", p); sync(parent(p))
        elif word == "MANY":
            for i in range(rest[0], rest[1] + 1):
                add("create", f"{p}/f{i:03}", mode=0o644); write(f"{p}/f{i:03}", 0, 37 * i % 1500, i); sync(f"{p}/f{i:03}")
            sync(p)
        else:
            raise Untold(f"the text has a step {word}")
    return out, pool


def behind(pool: dict[str, Node], call: Call) -> None:
    """The pool behind that call."""
    p = call.path
    if call.what in ("mkdir", "create"):
        pool[p] = Node(call.mode, b"" if call.what == "create" else None)
    elif call.what == "write":
        mode, old = pool[p]
        pool[p] = Node(mode, old[:call.at] + call.body + old[call.at + len(call.body):])
    elif call.what == "size":
        mode, old = pool[p]
        pool[p] = Node(mode, old[:call.at].ljust(call.at, b"\0"))
    elif call.what == "rename":
        pool[call.to] = pool.pop(p)
    elif call.what == "remove":
        del pool[p]


def told(line: bytes) -> tuple[int, int, int]:
    """The start, the salt, and how many sectors the pool has."""
    m = re.fullmatch(rb"start=([12]) salt=([0-9a-f]{16}) 2=[1-9][0-9]{0,9} 3=([1-9][0-9]{0,9})\n", line)
    if not m:
        raise Untold("this is no line of a start with a pool")
    return int(m[1]), int(m[2], 16), int(m[3])


def found_by(start: int, salt: int) -> dict[str, Node]:
    """What a start has to find."""
    made = {"/": Node(0o755, None), "/this-pool": Node(0o644, b"pool-plan 1 %016x\n" % salt)}
    return made if start == 1 else calls(1, salt, made)[1]


# ---- the pool that is there

class Seen(NamedTuple):
    kind: int
    mode: int
    uid: int
    gid: int
    links: int
    number: int
    body: bytes | None


class Nine:
    """As much of 9P2000.L as a reader wants, over a Unix socket."""
    MOST = 1 << 16

    def __init__(self, path: pathlib.Path):
        self.s = socket.socket(socket.AF_UNIX); self.s.settimeout(120); self.s.connect(str(path)); self.fids = 0
        most, n = struct.unpack_from("<IH", body := self.ask(100, struct.pack("<IH", self.MOST + 24, 8) + b"9P2000.L", tag=0xFFFF))
        if body[6:6 + n] != b"9P2000.L" or not 4096 <= most <= self.MOST + 24:
            raise Untold(f"the server speaks something else: {body!r}")
        self.most = most - 24
        self.root = self.fid(); self.ask(104, struct.pack("<II", self.root, ALL & 0xFFFFFFFF) + b"\0\0\0\0" + struct.pack("<I", 0))

    def fid(self) -> int:
        self.fids += 1
        return self.fids

    def all_of(self, n: int) -> bytes:
        got = b""
        while len(got) < n:
            more = self.s.recv(n - len(got))
            if not more:
                raise Bad("the server has ended in the middle of an answer")
            got += more
        return got

    def ask(self, kind: int, body: bytes, tag: int = 1) -> bytes:
        self.s.sendall(struct.pack("<IBH", 7 + len(body), kind, tag) + body)
        size, what, whose = struct.unpack("<IBH", self.all_of(7))
        got = self.all_of(size - 7)
        if what == 7:
            raise Bad(f"request {kind} is answered with error {struct.unpack('<I', got)[0]}")
        if (what, whose) != (kind + 1, tag):
            raise Untold(f"request {kind} is answered with {what}")
        return got

    def walk(self, fid: int, *name: bytes) -> int:
        """To that name in a folder, or to the same place once more: from what is open nobody can walk on."""
        new = self.fid(); body = struct.pack("<IIH", fid, new, len(name)) + b"".join(struct.pack("<H", len(n)) + n for n in name)
        if struct.unpack_from("<H", self.ask(110, body)) != (len(name),):
            raise Bad(f"{name!r} is listed, and is not there")
        return new

    def seen(self, fid: int) -> Seen:
        """All but the bytes, for which there is the length."""
        b = self.ask(24, struct.pack("<IQ", fid, 0x3FFF))
        valid, mode, uid, gid, links, size = *struct.unpack_from("<Q", b), *struct.unpack_from("<III", b, 21), *struct.unpack_from("<Q", b, 33), *struct.unpack_from("<Q", b, 49)
        if valid & 0x20F != 0x20F:
            raise Bad(f"a name has not all that is compared: {valid:#x}")
        return Seen(mode & 0o170000, mode & 0o7777, uid, gid, links, struct.unpack_from("<Q", b, 13)[0], size)

    def open(self, fid: int) -> None:
        self.ask(12, struct.pack("<II", fid, 0))

    def close(self, fid: int) -> None:
        self.ask(120, struct.pack("<I", fid))

    def names(self, fid: int) -> list[bytes]:
        out, at = [], 0
        while True:
            b = self.ask(40, struct.pack("<IQI", fid, at, self.most))[4:]
            if not b:
                return out
            while b:
                at, _, n = struct.unpack_from("<QBH", b, 13)
                out.append(b[24:24 + n]); b = b[24 + n:]
            if len(out) > 100_000:
                raise Bad("a folder has no end")

    def bytes(self, fid: int, size: int) -> bytes:
        out = []
        have = 0
        while True:
            b = self.ask(116, struct.pack("<IQI", fid, have, self.most))[4:]
            if not b:
                break
            out.append(b); have += len(b)
            if have > size:
                raise Bad(f"bytes come from behind its end, which is at {size}")
        if have != size:
            raise Bad(f"it has {size} bytes, and {have} come")
        return b"".join(out)


def tree(nine: Nine) -> dict[str, Seen]:
    out: dict[str, Seen] = {}

    def below(path: str, fid: int) -> None:
        try:
            it = nine.seen(fid)
            if it.kind not in (0o040000, 0o100000):
                raise Bad("it is neither a file nor a folder")
            reads = nine.walk(fid); nine.open(reads)
            file = it.kind == 0o100000
            out[path] = it._replace(body=nine.bytes(reads, it.body) if file else None)
            names = [] if file else [n for n in nine.names(reads) if n not in (b".", b"..")]
            nine.close(reads)
            if len(set(names)) != len(names):
                raise Bad("it has a name twice")
        except Bad as e:
            raise Bad(e.args[0] if e.args[0].startswith("/") else f"{path!a}: {e}") from None
        for name in names:
            there = nine.walk(fid, name)
            below(path.rstrip("/") + "/" + name.decode("utf-8", "backslashreplace"), there)
            nine.close(there)

    below("/", nine.root)
    files = [s.number for s in out.values() if s.body is not None]
    if len(set(files)) != len(files):
        raise Bad("two names have the same file")
    return out


def served(part: pathlib.Path, key: pathlib.Path, out: pathlib.Path, host: pathlib.Path) -> dict[str, Seen]:
    """All that a server of its own gives out, which may write nothing and has to say nothing but that it is there and that it ends."""
    with tempfile.TemporaryDirectory(dir="/tmp") as d, (out / "server.log").open("w+") as log:       # the name of a socket has to be short
        sock = pathlib.Path(d) / "f"
        server = subprocess.Popen([str(host / "src/cmd/stratumd/stratumd"), str(part), "--listen", str(sock), "--keyfile", str(key), "--read-only", "--root-dataset", "1", "--backlog", "4"], stdin=subprocess.DEVNULL, stdout=log, stderr=log)
        said = lambda: (out / "server.log").read_text(errors="replace").splitlines()
        try:
            end = time.monotonic() + 120
            while not any("bound and ready" in s for s in said()):
                if server.poll() is not None:
                    raise (Untold if server.returncode < 0 else Bad)(f"no server takes the pool: {' | '.join(said())[-400:]}")
                if time.monotonic() > end:
                    raise Untold("the server is not ready in two minutes")
                time.sleep(0.05)
            try:
                all_of_it = tree(Nine(sock))
            except (TimeoutError, OSError) as e:
                raise Untold(f"the server gives no answer: {e!r}") from None
            server.send_signal(signal.SIGTERM)
            try:
                status = server.wait(60)
            except subprocess.TimeoutExpired:
                raise Untold("the server does not end") from None
            if status < 0:
                raise Untold(f"the server is killed: {status}")
            if status or said() != [f"stratumd: serving {part} on {sock} (backlog=4, msize=8388608, ds=1, ro=1)", f"stratumd: bound and ready (serving {sock})", "stratumd: clean shutdown"]:
                raise Bad(f"the server ends with {status} and says what a whole pool gives no cause for: {' | '.join(said())[-600:]}")
            return all_of_it
        finally:
            if server.poll() is None:
                server.kill(); server.wait()


LOST = "a write was answered that is not there, or the card has refused one, and then the line of the card's server says failed="
# In which order the four copies of a label are written: of a reservation and of an open's claim the first and the third, and behind them, for a reservation, the map and its head; of the last one of a commit
# all four in a row (Stratum's src/sync/sync.c, sync_put_copies).
ORDERS = (0, 2, 1, 3), (0, 1, 2, 3)


def ring(four: list[list[bytes]], under_way: bool) -> int:
    """The four labels, each as its 64 blocks. The last block is the disk's identity, from the day it was made. Generation g goes to block g % 63, so the others hold 63 of them that follow each other, or what a new pool has: as many as there were, and noughts.
    One good copy is enough for Stratum, which says nothing of the rest. What a commit under way may have left is the next generation in some of the four, in an order of ORDERS, one of them not whole. The answer is how many of the two maps have to be whole."""
    gen = lambda b: int.from_bytes(b[56:64], "little")
    apart = [i for i in range(64) if len({one[i] for one in four}) > 1]
    print(f"the four labels: {f'blocks {apart} are not the same' if apart else 'all the same'}", flush=True)
    if len(apart) > under_way or 63 in apart:
        raise Bad(f"the four labels are not the same in {len(apart)} block(s), and {int(under_way)} may be: {LOST}")
    newest = max(gen(four[0][i]) for i in range(63) if i not in apart)
    due = lambda i: max(newest - (newest - i) % 63, 0)
    old = lambda b, i: gen(b) == due(i) and (due(i) > 0 or not any(b))
    if wrong := [i for i in range(63) if i not in apart and not old(four[0][i], i)]:
        raise Bad(f"blocks {wrong} of the labels are not of the 63 generations up to {newest}: {LOST}")
    if not apart:
        return 2
    i, = apart
    them = [one[i] for one in four]
    new = lambda b: gen(b) == newest + 1

    def fits(order, n):
        """So many of them are written, and the next one is whatever it is: of those sectors that both others have."""
        done, now, rest = [them[k] for k in order[:n]], them[order[n]], [them[k] for k in order[n + 1:]]
        return all(map(new, done)) and all(old(b, i) for b in rest) and len({*done}) < 2 and len({*rest}) < 2 and (
            not done or not rest or all(now[at:at + SECTOR] in (done[0][at:at + SECTOR], rest[0][at:at + SECTOR]) for at in range(0, BLOCK, SECTOR)))
    if (newest + 1) % 63 != i or not any(fits(order, n) for order in ORDERS for n in range(4)):
        raise Bad(f"block {i} is not the same in the four labels, and no commit under way leaves it so behind generation {newest}: {LOST}")
    return 1 if new(them[0]) and them[0] == them[2] and them[1] == them[3] else 2


def labels(part: pathlib.Path, under_way: bool) -> int:
    size = part.stat().st_size
    with part.open("rb") as f:
        four = [os.pread(f.fileno(), LABEL, at) for at in (0, LABEL, size - 2 * LABEL, size - LABEL)]
    if size < 4 * LABEL or any(len(one) != LABEL for one in four):
        raise Untold("there is no room for four labels")
    return ring([[one[at:at + BLOCK] for at in range(0, LABEL, BLOCK)] for one in four], under_way)


def scrubbed(status: int, said: str, whole: int) -> int:
    """How many blocks the scrub went over, when it found nothing. So many of the two maps have to be whole."""
    told = re.fullmatch(r"state 3 verified (\d+) failed 0 repaired 0 unrepairable 0 ranges \d+ maps ([012]) restored (\d+)\n", said)
    # Killed, or without the memory or the disk of this machine that it wants: include/stratum/types.h.
    if status < 0 or " maps -1 " in said or re.fullmatch(r"poolscrub: .*: status -(5|12|28)\n", said):
        raise Untold(f"the scrub itself did not work: it ends with {status}: {said.strip()[-200:]}")
    if told and int(told[2]) < whole:
        raise Bad(f"{told[2]} of the two maps of Stratum's nodes are whole: {LOST}")
    if told and told[3] != "0":
        raise Bad(f"Stratum's map has {told[3]} node(s) free that its trees are in: a write of the map was answered that is not there")
    # Its tool calls a pool without one block of a file's a failure. A new one has none.
    if not told or status != (told[1] == "0"):
        raise Bad("the scrub finds something")
    return int(told[1])


def seal(root: pathlib.Path, files: list[pathlib.Path]) -> str:
    """One digest of these files and of their places below `root`."""
    if not files:
        raise Untold(f"{root} has nothing of what is wanted")
    return hashlib.sha256("".join(f"{hashlib.sha256(f.read_bytes()).hexdigest()} {f.relative_to(root)}\n" for f in sorted(files)).encode()).hexdigest()


def tools(host: pathlib.Path) -> str:
    """All that is used here of the host's Stratum: its server, and the libraries and the headers that the scrub is built with."""
    headers = pathlib.Path(re.search(r"^CMAKE_HOME_DIRECTORY:\w+=(.*)$", (host / "CMakeCache.txt").read_text(), re.M)[1]) / "include"
    return hashlib.sha256(f"{seal(host, [host / 'src/cmd/stratumd/stratumd', *host.rglob('*.a')])} {seal(headers, list(headers.rglob('*.h')))}".encode()).hexdigest()


def look(card: pathlib.Path, key: pathlib.Path, sectors: int, out: pathlib.Path, under_way: bool = False) -> dict[str, Seen]:
    """The four labels and the scrub over one copy, and everything that the server reads from another. `under_way`: one commit may have been."""
    spec = importlib.util.spec_from_file_location("board_pool_check", HERE / "board-pool-check.py"); check = importlib.util.module_from_spec(spec); spec.loader.exec_module(check)

    def bad(why):
        raise Untold(why)

    check.bad = bad
    has = tools(check.HOST)
    print(f"the judge is {seal(HERE, [HERE / n for n in ('board-pool-judge.py', 'board-pool-check.py', 'board-pool-scrub.c')])[:16]}, the host's Stratum {has}", flush=True)
    if has != os.environ.get("HOSTSHA256", has):
        raise Untold(f"the host's Stratum in {check.HOST} is not the one that is wanted")
    copies = [out / "for-scrub" / "part.img", out / "for-server" / "part.img"]
    alone = card.name in ("part.img", "pool.img")
    with tempfile.TemporaryDirectory(dir=out) as d:
        # The older tool knows a partition by its name.
        given = card if not alone else pathlib.Path(d) / "part.img"
        if alone:
            given.symlink_to(card)
        for copy in copies:
            copy.parent.mkdir(); moved, size, _ = check.copied(given, copy, False)
            if size != sectors * SECTOR:
                raise Untold(f"the pool has {size} bytes, and the line says {sectors} sectors")
    print(f"{moved} bytes of {size} are in the image, the rest are holes", flush=True)
    whole = labels(copies[0], under_way)
    try:
        scrub = subprocess.run([str(check.scrub(out)), str(copies[0]), str(key)], capture_output=True, text=True, timeout=600)
    except subprocess.TimeoutExpired:
        raise Untold("the scrub does not end") from None
    print("scrub:", (scrub.stdout + scrub.stderr).strip(), flush=True)
    blocks = scrubbed(scrub.returncode, scrub.stdout, whole)
    seen = served(copies[1], key, out, check.HOST)
    if not blocks and max(len(s.body or b"") for s in seen.values()) >= CHUNK:
        raise Untold("the scrub went over nothing, and there are files")
    return seen


# ---- section 6

def same(seen: Seen | None, node: Node | None) -> bool:
    if seen is None or node is None:
        return seen is None and node is None
    return (seen.kind, seen.mode, seen.uid, seen.gid) == (0o040000 if node.body is None else 0o100000, node.mode, WHO, WHO) and (node.body is None or seen.links == 1 and seen.body == node.body)


def differ(seen: dict[str, Seen], pool: dict[str, Node]) -> str:
    """The first thing that is not as it has to be, or nothing."""
    for path in sorted({*seen, *pool}):
        it, want = seen.get(path), pool.get(path)
        if same(it, want):
            continue
        if it is None or want is None:
            return f"{path!a} " + ("is missing" if it is None else "should not be there")
        wanted = (0o040000 if want.body is None else 0o100000, want.mode, WHO, WHO, it.links if want.body is None else 1, None if want.body is None else len(want.body))
        has = (*it[:5], None if it.body is None else len(it.body))
        if wanted != has:
            return f"{path!a}: kind {has[0]:o}, mode {has[1]:04o}, owner {has[2]}:{has[3]}, {has[4]} link(s), {has[5]} bytes, and it should be {wanted[0]:o}, {wanted[1]:04o}, {wanted[2]}:{wanted[3]}, {wanted[4]}, {wanted[5]}"
        return f"{path!a}: byte {next(i for i, (a, b) in enumerate(zip(it.body, want.body)) if a != b)} is not what has to be there"
    return ""


def but(pool: dict, names: set) -> dict:
    return {p: n for p, n in pool.items() if p not in names}


# ---- section 7

class Numbers(NamedTuple):
    synced: int
    asked: int
    short: int | None
    halted: bool


def numbers(text: str, row: list[Call]) -> Numbers:
    m = re.fullmatch(r"synced=(\d+) asked=(\d+) short=(\d+|none) halt=(good|no)", text)
    if not m:
        raise Untold("these are not the program's numbers")
    f, g, short, halted = int(m[1]), int(m[2]), None if m[3] == "none" else int(m[3]), m[4] == "good"
    syncs = [c for c in range(1, len(row) + 1) if row[c - 1].what == "sync"]
    if not f <= g <= len(row) or f and f not in syncs or any(f < c < g for c in syncs):
        raise Untold("these numbers do not fit the list")
    if short is not None and (not g or short >= len(row[g - 1].body)):
        raise Untold("the last call took fewer bytes, and is no write of more")
    if halted and (g != len(row) or short is not None):
        raise Untold("the server was asked to stop before the list was through")
    return Numbers(f, g, short, halted)


def of_step(k: int, row: list[Call]) -> Numbers:
    if not 0 <= k <= row[-1].step:
        raise Untold(f"there is no step {k}")
    last = max((c for c, call in enumerate(row, 1) if call.step <= k), default=0)
    if last and row[last - 1].what != "sync":
        raise Untold(f"step {k} has no save of its own, so nobody has seen that it was saved: the last one before it that has is step {max((call.step for call in row[:last] if call.what == 'sync'), default=0)}")
    return Numbers(last, len(row), None, False)


def parts(seen: Seen | None, old: bytes, call: Call) -> range:
    """How many bytes of that write may be there, where it is neither none nor all of them."""
    new, a = call.body, call.at
    if seen is None or seen.body is None or len(new) < 2:
        return range(0)
    got = seen.body
    if a == len(old):
        b = len(got) - a
        return range(b, b + 1) if 1 <= b < len(new) and got == old + new[:b] else range(0)
    end = a + len(new)
    if len(got) != len(old) or got[:a] != old[:a] or got[end:] != old[end:]:
        return range(0)
    first = next((i for i in range(len(new)) if got[a + i] != new[i]), len(new))               # so many are new
    last = next((i for i in range(len(new), 0, -1) if got[a + i - 1] != old[a + i - 1]), 0)    # and from there on they are old
    return range(max(1, last), min(len(new) - 1, first) + 1)


def where(c: int, row: list[Call]) -> str:
    if not c:
        return "before call 1"
    k = row[c - 1].step
    return f"behind call {c}, {row[c - 1].what}, with step {k} {'done' if c == len(row) or row[c].step != k else 'under way'}"


def in_order(seen: dict[str, Seen], pool: dict[str, Node], row: list[Call], n: Numbers) -> list[str]:
    """Every place from F to G that the pool can be at."""
    pool, out = dict(pool), []
    for call in row[:n.synced]:
        behind(pool, call)
    for c in range(n.synced, n.asked + 1):
        if c > n.synced:
            behind(pool, row[c - 1])
        if not differ(seen, pool):
            out.append(where(c, row))
        if c < n.asked and (call := row[c]).what == "write" and same(seen.get(call.path) and seen[call.path]._replace(body=b""), Node(pool[call.path].mode, b"")):
            there = parts(seen[call.path], pool[call.path].body, call)
            if there and not differ(but(seen, {call.path}), but(pool, {call.path})):
                out += [f"{where(c, row)}, and {b} of the {len(call.body)} bytes of call {c + 1}, in step {call.step}" for b in dict.fromkeys((there[0], there[-1]))]
    return out


def loose(seen: dict[str, Seen], pool: dict[str, Node], under_way: list[Call], words: list[str]) -> bool:
    """Whether each thing that these calls change is in a state that the table has, and all the rest as it was."""
    touched: set[str] = set()
    things: dict[tuple[int, str], list[Call]] = {}
    for call in under_way:
        things.setdefault((call.step, call.path), []).append(call)
    for (step, path), its in things.items():
        names = {path, *(c.to for c in its if c.to)}
        if touched & names:
            raise Untold(f"two things under way have a name in common: {names}")
        touched |= names
        word, it = words[step - 1], seen.get(path)
        written = [c for c in its if c.what == "write"]
        end = max((c.at + len(c.body) for c in written), default=0)
        new = dict(pool)
        for call in its:
            behind(new, call)
        if word in ("FILE", "MANY", "MORE", "OVER"):
            old = pool[path].body if word in ("MORE", "OVER") else b""
            if it is None and word in ("FILE", "MANY"):
                continue
            if it is None or not same(it._replace(body=b""), Node(new[path].mode, b"")) or it.body is None:
                return False
            if word == "OVER":
                if len(it.body) != len(old) or any(g not in (o, n) for g, o, n in zip(it.body, old, new[path].body)):
                    return False
            elif not len(old) <= len(it.body) <= max(end, len(old)) or it.body[:len(old)] != old or any(g not in (0, n) for g, n in zip(it.body[len(old):], new[path].body[len(old):])):
                return False
        elif not any(all(same(seen.get(name), state.get(name)) for name in names) for state in (pool, new)):
            return False
    return not differ(but(seen, touched), but(pool, touched))


def grade(seen: dict[str, Seen], start: int, salt: int, row: list[Call], pool: dict[str, Node], n: Numbers) -> tuple[str, list[str]]:
    words = [s[0] for s in steps(start)]
    if n.short is not None:
        last = row[n.asked - 1]
        row = [*row[:n.asked - 1], last._replace(body=last.body[:n.short]), *row[n.asked:]]
    if n.halted:
        n = n._replace(synced=n.asked)
    if fits := in_order(seen, pool, row, n):
        return "IN ORDER", fits
    for c in range(n.asked + 1):
        if c:
            behind(pool, row[c - 1])
        if c >= n.synced and (not c or row[c - 1].what == "sync"):
            ahead = next((i for i in range(c, n.asked) if row[i].what == "sync"), n.asked)
            if loose(seen, pool, row[c:ahead], words):
                fits.append(f"as the sync of call {c} leaves it, and what calls {c + 1} to {ahead} change in states of their own")
    return ("OUT OF ORDER", fits) if fits else ("NOT ALLOWED", ["no place from call %d to call %d has such a pool" % (n.synced, n.asked)])


# ---- all of it

def judge(seen: dict[str, Seen], line: bytes, how: str, what: str) -> tuple[int, list[str]]:
    start, salt, _ = told(line)
    pool = found_by(start, salt)
    row, whole = calls(start, salt, pool)
    if how in ("before", "closed"):
        why = differ(seen, whole if how == "closed" else pool)
        name = "ALL THAT THE LIST LEAVES" if how == "closed" else "WHAT THE START HAD TO FIND"
        return (1, [why, f"THE POOL IS NOT {name}"]) if why else (0, [f"THE POOL IS {name}"])
    n = numbers(what, row) if how == "calls" else of_step(int(what) if re.fullmatch(r"\d{1,3}", what) else -1, row)
    said = [] if how == "calls" else ["the line with the program's numbers is missing, so every place behind that step is asked for"]
    word, fits = grade(seen, start, salt, row, dict(pool), n)
    said += [f"call {n.synced} is saved, call {n.asked} was the last one that was asked for; of {len(row)}"]
    if word == "NOT ALLOWED":
        said += fits + [f"beside the last state that was asked for: {differ(seen, whole) or 'nothing'}"]
    else:
        said += [f"the lowest place that fits: {fits[0]}", f"the highest: {fits[-1]}"]
    return int(word != "IN ORDER"), [*said, word]


def main() -> int:
    a = sys.argv[1:]
    if len(a) not in (5, 6) or a[4] not in ("before", "closed", "calls", "step") or (len(a) == 6) != (a[4] in ("calls", "step")):
        print(__doc__); return 2
    try:
        card, key, line, out = (pathlib.Path(x).resolve() for x in a[:4])
        text = line.read_bytes(); told(text); out.mkdir()
        try:
            seen = look(card, key, told(text)[2], out, a[4] == "step" or a[4] == "calls" and not a[5].endswith(" halt=good"))
            (out / "seen").write_text("".join(f"{s.kind:o} {s.mode:04o} {s.uid}:{s.gid} {'-' if s.body is None else f'{len(s.body)} {hashlib.sha256(s.body).hexdigest()}'} {p!a}\n" for p, s in sorted(seen.items())))
        except Bad as e:
            status, said = 1, [str(e), {"before": "THE POOL IS NOT WHAT THE START HAD TO FIND", "closed": "THE POOL IS NOT ALL THAT THE LIST LEAVES"}.get(a[4], "NOT ALLOWED")]
        else:
            status, said = judge(seen, text, a[4], a[5] if len(a) == 6 else "")
    except Exception as e:  # Whatever it is, it says nothing of the pool, and 1 would.
        status, said = 2, [f"{type(e).__name__}: {e}", "NO VERDICT"]
    for s in said:
        print(s)
    return status


if __name__ == "__main__":
    sys.exit(main())
