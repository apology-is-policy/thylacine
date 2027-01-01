#!/usr/bin/env python3
"""The Mac's judge of the first pool (tools/board-pool-judge.py), over pools that are made up and a made-up 9P server.

Stratum is not needed. With --mutants the judge is spoilt in one place each time, and a case has to turn red. Some ten seconds, and a minute with these."""
from __future__ import annotations

import multiprocessing
import os
import pathlib
import random
import re
import signal
import socket
import struct
import sys
import tempfile
import threading
import types
import unittest.mock

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import hostc  # noqa: E402

PROGRAM = hostc.ROOT / "tools/board-pool-judge.py"
SALT, WHO = 0x0123456789ABCDEF, 4294967294
FOLDER, FILE = 0o040000, 0o100000
LINES = {start: b"start=%d salt=%016x 2=196605 3=8060928\n" % (start, SALT) for start in (1, 2)}
CASES = []
STREAMS: dict[tuple, bytes] = {}


def case(f):
    CASES.append(f)
    return f


def loaded(text: str):
    m = types.ModuleType("judge")
    m.__file__ = str(PROGRAM)
    sys.modules["judge"] = m
    exec(compile(text, "board-pool-judge.py", "exec"), m.__dict__)
    return m


class World:
    """The judge, and what its list leaves behind each call."""
    def __init__(self, m, own: bool):
        self.m = m
        if not own:                                     # the bytes take most of the time, and only a fault in them changes them
            real = m.stream
            m.stream = lambda *a: STREAMS.get(a) or STREAMS.setdefault(a, real(*a))
        # A start's list is the same each time, and nobody changes the one that is given out.
        lists, makes = {}, m.calls
        m.calls = lambda start, salt, pool: lists.get((start, salt)) or lists.setdefault((start, salt), makes(start, salt, pool))
        self.first = {s: m.found_by(s, SALT) for s in (1, 2)}
        self.row, self.whole, self.pools = {}, {}, {}
        for s in (1, 2):
            self.row[s], self.whole[s] = m.calls(s, SALT, self.first[s])

    def at(self, start: int, c: int) -> dict:
        """The pool behind that call. Each is put together once."""
        if (start, c) not in self.pools:
            pool = dict(self.at(start, c - 1)) if c and (start, c - 1) in self.pools else dict(self.first[start])
            for call in self.row[start][c - 1 if c and (start, c - 1) in self.pools else 0:c]:
                self.m.behind(pool, call)
            self.pools[start, c] = pool
        return dict(self.pools[start, c])

    def seen(self, pool: dict) -> dict:
        return {p: self.m.Seen(FOLDER if n.body is None else FILE, n.mode, WHO, WHO, 2 if n.body is None else 1, i, n.body) for i, (p, n) in enumerate(pool.items(), 1)}

    def says(self, start: int, pool: dict, how: str, what: str = "", change=None) -> tuple[int, list[str]]:
        seen = self.seen(pool)
        if change:
            change(seen)
        return self.m.judge(seen, LINES[start], how, what)

    def grade(self, start: int, pool: dict, f: int, g: int, short="none", halt="no", change=None) -> str:
        status, said = self.says(start, pool, "calls", f"synced={f} asked={g} short={short} halt={halt}", change)
        assert status == (said[-1] != "IN ORDER"), said
        return said[-1]

    def call(self, start: int, what: str, path: str, n: int = 0) -> int:
        """The number of that call."""
        return [c for c, x in enumerate(self.row[start], 1) if x.what == what and x.path == path][n]

    def syncs(self, start: int) -> list[int]:
        return [c for c, x in enumerate(self.row[start], 1) if x.what == "sync"]


def put(pool: dict, path: str, body: bytes) -> dict:
    return {**pool, path: pool[path]._replace(body=body)}


def without(pool: dict, *paths: str) -> dict:
    return {p: n for p, n in pool.items() if p not in paths}


def raises(what, f, *a) -> None:
    try:
        f(*a)
    except what:
        return
    raise AssertionError(f"{f.__name__}{a!r:.200} is taken")


@case
def the_list_is_the_text(w):
    m = w.m
    for t, at, hexed in ((4295163904, 0, "01e358972282fcf35712a5c88200dcca"), (4295163904, 13, "00dcca71cede0e5c"), (8591114289, 0, "168ebc7591a8ae3b83cc20910404405d"), (8590327808, 524287, "ec98d1496df2332a4c221a0cce2c0e9c")):
        assert m.stream(SALT, t, at, len(hexed) // 2).hex() == hexed
    for s, n, size, all_calls, writes, syncs, last, files, left in ((1, 56, 14314386, 968, 436, 282, 952, 226, 13644893), (2, 23, 7799032, 314, 174, 74, 305, 275, 12692839)):
        row, pool = w.row[s], w.whole[s]
        bodies = [x.body for x in pool.values() if x.body is not None]
        assert (len(m.steps(s)), sum(len(c.body) for c in row), len(row), sum(c.what == "write" for c in row), len(w.syncs(s)), w.syncs(s)[-1], len(bodies), sum(map(len, bodies)), len(pool) - len(bodies)) == \
            (n, size, all_calls, writes, syncs, last, files, left, 8)
    rights = {p: n.mode for p, n in w.whole[1].items() if n.mode != (0o755 if n.body is None else 0o644)}
    assert rights == {"/one/len-1": 0o600, "/one/len-513": 0o755, "/one/a/b": 0o700, "/one/a/b/c": 0o700, "/one/a/b/c/d": 0o700, "/one/a/b/c/d/deep": 0o600}, rights
    assert w.first[1]["/this-pool"].body == b"pool-plan 1 0123456789abcdef\n" and w.first[2] == w.whole[1]
    # A file that was made longer has zeros where it had other bytes before.
    assert w.whole[1]["/one/change/size"].body[5000:] == bytes(135001) and w.whole[1]["/one/change/over"].body == w.at(1, w.call(1, "rename", "/one/change/from") - 1)["/one/change/from"].body


@case
def the_ends_that_are_in_order(w):
    for s in (1, 2):
        assert w.says(s, w.first[s], "before") == (0, ["THE POOL IS WHAT THE START HAD TO FIND"])
        assert w.says(s, w.whole[s], "closed") == (0, ["THE POOL IS ALL THAT THE LIST LEAVES"])
        assert w.says(s, w.whole[s], "before")[0] == w.says(s, w.first[s], "closed")[0] == 1


@case
def one_thing_is_not_right(w):
    def change(path, **more):
        return lambda seen: seen.update({path: seen[path]._replace(**more)})

    big = w.whole[1]["/one/big"].body
    for what, word in (
            (lambda s: s.pop("/one/many/f042"), "'/one/many/f042' is missing"), (lambda s: s.update({"/lost+found": s["/one"]}), "'/lost+found' should not be there"),
            (change("/one/len-1", mode=0o644), "mode 0644"), (change("/one/len-512", mode=0o4644), "mode 4644"), (change("/", mode=0o777), "mode 0777"), (change("/one/big", uid=0), "owner 0:4294967294"),
            (change("/this-pool", gid=20), "owner 4294967294:20"), (change("/one", gid=20), "owner 4294967294:20"), (change("/one/big", links=2), "2 link(s)"), (change("/one/len-0", kind=FOLDER, body=None), "kind 40000"),
            (change("/one/change", kind=FILE, body=b""), "kind 100000"), (change("/one/big", body=big[:-1]), "8388607 bytes"), (change("/one/big", body=big + b"\0"), "8388609 bytes"),
            (change("/one/big", body=bytes([big[0] ^ 1]) + big[1:]), "byte 0 is not"), (change("/one/big", body=big[:-1] + bytes([big[-1] ^ 128])), "byte 8388607 is not")):
        status, said = w.says(1, w.whole[1], "closed", "", what)
        assert status == 1 and word in said[0] and said[-1] == "THE POOL IS NOT ALL THAT THE LIST LEAVES", (word, said)
    # None of it is taken from a start that ended early either.
    for what in (change("/one/big", links=2), change("/this-pool", gid=20), change("/one/len-1", mode=0o644), lambda s: s.pop("/one/many/f042"), change("/one/last-3", links=2)):
        assert w.grade(1, w.whole[1], 952, 968, change=what) == "NOT ALLOWED"
    # How many links a folder has is nobody's business.
    assert w.says(1, w.whole[1], "closed", "", change("/one", links=99))[0] == 0


@case
def each_place_between_two_saves_is_in_order(w):
    for s in (1, 2):
        row, syncs = w.row[s], [0, *w.syncs(s)]
        some = {row[c - 1].step: c for c in syncs[1:]}                                                     # the last save of each step
        for k in ((1, 18, 24, 27, 33, 35, 37, 40, 43, 45, 47, 49) if s == 1 else (1, 3, 5, 6, 7, 8, 9, 10, 11, 13, 19)):
            g = some[k]
            f = max(c for c in syncs if c < g and (not c or row[c - 1].step < k))
            for f, g in ((a, b) for a, b in zip(syncs, syncs[1:]) if f <= a and b <= g):
                for c in {f, f + 1, (f + g) // 2, g - 1, g}:
                    status, said = w.says(s, w.at(s, c), "calls", f"synced={f} asked={g} short=none halt=no")
                    assert status == 0 and said[-1] == "IN ORDER" and any(f"behind call {c}," in x or not c and "before call 1" in x for x in said[1:3]) | (c in (g, g - 1, f, f + 1)), (k, f, g, c, said)
                # What was saved is not there, and what nobody has asked for is.
                # A folder that is made and then removed leaves what was there before both.
                may = [w.at(s, c) for c in range(f, g + 1)]
                for c in ([f - 2] if f and row[f - 2].what != "sync" else []) + ([g + 1] if g < len(row) and row[g].what != "sync" else []):
                    assert w.grade(s, w.at(s, c), f, g) == ("IN ORDER" if w.at(s, c) in may else "NOT ALLOWED"), (k, f, g, c)


@case
def a_write_that_is_cut(w):
    for s, path, n in ((1, "/one/len-1048577", 3), (1, "/one/change/append", 2), (2, "/one/len-1048576", 1), (1, "/one/last-3", 9)):
        c = w.call(s, "write", path, n)
        f = max(x for x in [0, *w.syncs(s)] if x < c)
        before, after, call = w.at(s, c - 1)[path].body, w.at(s, c)[path].body, w.row[s][c - 1]
        for b in (1, len(call.body) // 2, len(call.body) - 1):
            there = after[:call.at + b] + before[call.at + b:]
            status, said = w.says(s, put(w.at(s, c - 1), path, there), "calls", f"synced={f} asked={c} short=none halt=no")
            assert status == 0 and f"and {b} of the {len(call.body)} bytes of call {c}, in step {call.step}" in said[1], said
            # Nobody has asked for that one.
            assert w.grade(s, put(w.at(s, c - 1), path, there), f, c - 1) == "NOT ALLOWED"
        # A wrong byte among the new ones, and where the file goes on behind this write one there.
        for at in (call.at + 500, *([len(before) - 1] if len(before) > call.at + len(call.body) else [])):
            torn = bytearray(after[:call.at + 1000] + before[call.at + 1000:])
            torn[at] ^= 1
            assert w.grade(s, put(w.at(s, c - 1), path, bytes(torn)), f, c) == "NOT ALLOWED"


@case
def a_count_that_is_too_low(w):
    for s, path, n in ((1, "/one/len-1048577", 3), (2, "/one/len-1048576", 1)):
        c = w.call(s, "write", path, n)
        f = max(x for x in w.syncs(s) if x < c)
        before, after, call = w.at(s, c - 1), w.at(s, c)[path].body, w.row[s][c - 1]
        part = lambda b: put(before, path, after[:call.at + b] + before[path].body[call.at + b:])
        assert [w.grade(s, part(b), f, c, 17) for b in (0, 1, 16, 17, 18)] == ["IN ORDER"] * 4 + ["NOT ALLOWED"]
        assert [w.grade(s, part(b), f, c, 0) for b in (0, 1)] == ["IN ORDER", "NOT ALLOWED"]


@case
def halt_was_answered(w):
    for s in (1, 2):
        n, f = len(w.row[s]), w.syncs(s)[-1]
        assert w.grade(s, w.whole[s], f, n, halt="good") == "IN ORDER"
        for c in (n - 1, f):
            assert w.grade(s, w.at(s, c), f, n, halt="good") == "NOT ALLOWED" and w.grade(s, w.at(s, c), f, n) == "IN ORDER"
    assert w.grade(1, without(w.whole[1], "/one/last-1"), 952, 968, halt="good") == "NOT ALLOWED"


@case
def out_of_order(w):
    whole, last, zero = w.whole[1], ["/one/last-1", "/one/last-2", "/one/last-3"], bytes(5000)
    two = whole[last[1]].body
    grade = lambda pool, g=968: w.grade(1, pool, 952, g)
    for pool in (without(whole, last[0]), without(whole, last[1]), without(whole, *last[:2]), put(whole, last[0], b""), put(whole, last[1], two[:30_000]), put(whole, last[1], two[:30_000] + zero + two[35_000:]),
                 put(without(whole, last[0]), last[1], zero)):
        assert grade(pool) == "OUT OF ORDER"
    for pool in (put(whole, last[1], two + b"\0"), put(whole, last[1], two[:30_000] + b"\1" * 5000 + two[35_000:]), without(whole, last[0], "/one/len-0"),
                 {**without(whole, last[0]), last[1]: whole[last[1]]._replace(mode=0o600)}, {**without(whole, last[0]), last[1]: whole["/one"]}):
        assert grade(pool) == "NOT ALLOWED"
    # Of what was asked for, and no further: the second write of last-2 is not among these.
    g = w.call(1, "write", last[1])
    assert grade(without(w.at(1, g), last[0]), g) == "OUT OF ORDER" and grade(without(w.at(1, g + 1), last[0]), g) == "NOT ALLOWED"
    # Bytes in the middle, the later ones first. And a longer file whose new part has a hole.
    c = w.call(2, "write", "/one/len-1048576")
    f, g = c - 1, c + 2
    while w.row[2][f - 1].what != "sync":
        f -= 1
    while w.row[2][g - 1].what != "sync":
        g += 1
    old, new = w.at(2, f)["/one/len-1048576"].body, w.at(2, g)["/one/len-1048576"].body
    a, b = 524287, 524287 + 131074
    for body, word in ((old[:a + 65536] + new[a + 65536:], "OUT OF ORDER"), (new[:a + 10] + old[a + 10:a + 20] + new[a + 20:], "OUT OF ORDER"), (new[:a] + bytes(10) + new[a + 10:], "NOT ALLOWED"),
                       (new[:b] + bytes([new[b] ^ 1]) + new[b + 1:], "NOT ALLOWED"), (new + b"\0", "NOT ALLOWED"), (new[:-1], "NOT ALLOWED")):
        assert w.grade(2, put(w.at(2, f), "/one/len-1048576", body), f, g) == word, word
    c, path = w.call(1, "write", "/one/change/append", 2), "/one/change/append"
    f, g = c - 1, next(x for x in w.syncs(1) if x > c)
    old, new = w.at(1, f)[path].body, w.at(1, g)[path].body
    for body, word in ((old + zero + new[75_000:], "OUT OF ORDER"), (old + bytes(len(new) - len(old)), "OUT OF ORDER"), (b"\0" + new[1:], "NOT ALLOWED"), (zero + new[5000:], "NOT ALLOWED"), (old[:-1], "NOT ALLOWED"), (new + b"\0", "NOT ALLOWED")):
        assert w.grade(1, put(w.at(1, f), path, body), f, g) == word, (word, len(body))


@case
def a_name_is_there_once(w):
    p, q = "/one/change/mover", "/one/a/b/mover"
    c = w.call(1, "rename", p)
    before, after = w.at(1, c - 1), w.at(1, c)
    assert [w.grade(1, pool, c - 1, c) for pool in (before, after, {**before, q: before[p]}, without(before, p))] == ["IN ORDER", "IN ORDER", "NOT ALLOWED", "NOT ALLOWED"]
    for what, path in (("mkdir", "/one/a/b"), ("remove", "/one/change/gone"), ("remove", "/one/change/empty"), ("size", "/one/change/size")):
        c = w.call(1, what, path)
        assert [w.grade(1, w.at(1, x), c - 1, c) for x in (c - 1, c)] == ["IN ORDER"] * 2


@case
def numbers_that_do_not_fit(w):
    row, m = w.row[1], w.m
    write = w.call(1, "write", "/one/len-65537", 0)
    f = max(x for x in w.syncs(1) if x < write)
    for text in ("", "synced=952 asked=968 short=none", "synced=952 asked=968 short=none halt=yes", "synced=-1 asked=968 short=none halt=no", "synced=952 asked=969 short=none halt=no", "synced=952 asked=951 short=none halt=no",
                 "synced=951 asked=968 short=none halt=no", "synced=0 asked=3 short=none halt=no", f"synced={w.syncs(1)[-2]} asked=968 short=none halt=no", "synced=952 asked=967 short=none halt=good", "synced=952 asked=952 short=3 halt=no",
                 f"synced={f} asked={write} short=65536 halt=no", "synced=0 asked=0 short=0 halt=no", "synced=952 asked=968 short=5 halt=good"):
        raises(m.Untold, m.numbers, text, row)
    assert m.numbers("synced=952 asked=968 short=none halt=good", row) == (952, 968, None, True) and m.numbers(f"synced={f} asked={write} short=65535 halt=no", row) == (f, write, 65535, False)
    create = w.call(1, "create", "/one/len-511")
    raises(m.Untold, m.numbers, f"synced={create} asked={create + 1} short=none halt=no", row)
    # A sync that was asked for and not answered.
    a, b = w.syncs(1)[4:6]
    assert m.numbers(f"synced={a} asked={b} short=none halt=no", row) == (a, b, None, False)
    real = m.TEXT
    with tempfile.TemporaryDirectory() as d:
        m.TEXT = pathlib.Path(d) / "other.md"
        m.TEXT.write_bytes(real.read_bytes() + b"\n")
        raises(m.Untold, m.steps, 1)
    m.TEXT = real
    for k in ("-1", "57", "x", ""):
        raises(m.Untold, w.says, 1, w.whole[1], "step", k)
    for line in (b"", LINES[1][:-1], LINES[1].replace(b"=1 ", b"=3 "), LINES[1] + b"\n", LINES[1].replace(b"abcdef", b"ABCDEF")):
        raises(m.Untold, m.told, line)
    assert m.told(LINES[2]) == (2, SALT, 8060928)


@case
def the_last_step_of_a_film(w):
    end = {c.step: n for n, c in enumerate(w.row[1], 1)}
    word = lambda c, k: w.says(1, w.at(1, c), "step", str(k))
    assert word(0, 0)[1][-1] == word(968, 0)[1][-1] == word(968, 53)[1][-1] == word(end[20], 20)[1][-1] == word(end[40], 20)[1][-1] == "IN ORDER"
    assert word(end[19], 20)[1][-1] == word(0, 1)[1][-1] == word(end[52], 53)[1][-1] == "NOT ALLOWED"
    # Only `halt` saves the last three of each start. Whoever asks with one of these has seen that it began, and a good card would be called bad.
    for start, all_steps in ((1, 56), (2, 23)):
        for k in range(1, all_steps + 1):
            try:
                number = w.m.of_step(k, w.row[start]).synced
                assert k <= all_steps - 3 and number == max(c for c in w.syncs(start) if w.row[start][c - 1].step == k), (start, k, number)
            except w.m.Untold as e:
                assert k > all_steps - 3 and str(e).endswith(f"that has is step {all_steps - 3}"), e
        raises(w.m.Untold, w.says, start, w.whole[start], "step", str(all_steps))
    status, said = word(end[30], 20)
    assert said[0].startswith("the line with the program's numbers is missing") and f"behind call {end[30] - 2}, write, with step 30 under way" in said[2] and f"behind call {end[30]}, sync, with step 30 done" in said[3], said
    assert "the lowest place that fits: behind call 1, mkdir, with step 1 under way" in w.says(1, w.at(1, 1), "calls", "synced=0 asked=1 short=none halt=no")[1]
    # Out of order among steps that each had a save: a later one is there and an earlier one is not.
    assert w.says(1, without(w.at(1, end[40]), "/one/len-512"), "step", "0")[1][-1] == "NOT ALLOWED"


class Server(threading.Thread):
    """A 9P server over a small tree, wrong in one thing."""
    TREE = {(): [b"a", b"d", b"long"], (b"a",): b"twelve bytes", (b"d",): [b"x"], (b"d", b"x"): b"", (b"long",): bytes(range(256)) * 700}

    def __init__(self, path, wrong=""):
        super().__init__(daemon=True)
        self.wrong, self.s = wrong, socket.socket(socket.AF_UNIX)
        self.s.bind(str(path)); self.s.listen(1); self.start()

    def run(self):
        c, _ = self.s.accept()
        fids, opened = {}, set()
        with c, c.makefile("rb") as f:
            while head := f.read(7):
                size, kind, tag = struct.unpack("<IBH", head)
                b = f.read(size - 7)
                try:
                    got = self.answer(kind, b, fids, opened)
                except KeyError:
                    got = None
                if got == "dies":
                    c.sendall(struct.pack("<IBH", 999, kind + 1, tag) + b"half"); return
                what, body = (7, struct.pack("<I", 5)) if got is None else (kind + 1 + 2 * (self.wrong == "another answer" and kind == 116), got)
                if self.wrong == "another tag" and kind == 24:
                    tag += 1
                c.sendall(struct.pack("<IBH", 7 + len(body), what, tag) + body)

    def answer(self, kind, b, fids, opened):
        w, tree = self.wrong, self.TREE
        fid, = struct.unpack_from("<I", b)
        qid = lambda at: struct.pack("<BIQ", 0, 0, 1 if w == "one file twice" and at == (b"long",) else [*tree].index(at))
        if kind == 100:
            return struct.pack("<IH", 4096 if w == "small" else 65560 if w != "too small" else 24, 8) + (b"9P2000.u" if w == "another dialect" else b"9P2000.L")
        if kind == 104:
            fids[fid] = (); return qid(())
        if kind == 110:
            new, n = struct.unpack_from("<IH", b, 4); at, i = fids[fid], 10
            if fid in opened or w == "no walk" and n:
                return None
            for _ in range(n):
                size, = struct.unpack_from("<H", b, i); at, i = (*at, b[i + 2:i + 2 + size]), i + 2 + size
            if at not in tree:
                return struct.pack("<H", 0)
            fids[new] = at
            return struct.pack("<H", n) + qid(at) * n
        at = fids[fid]; it = tree[at]; folder = isinstance(it, list)
        if kind == 24:
            mode = 0o120777 if w == "a link" and at == (b"a",) else 0o040755 if folder else 0o100644
            return struct.pack("<Q", 0x3FFF - (0x200 if w == "no size" else 0)) + qid(at) + struct.pack("<IIIQQQ", mode, WHO, WHO, 1, 0, len(it)) + bytes(96)
        if kind == 12:
            opened.add(fid); return qid(at) + bytes(4)
        if kind == 40:
            from_, room = struct.unpack_from("<QI", b, 4)
            if fid not in opened:
                return None
            names = [b".", b"..", *it, *([b"a"] if w == "a name twice" and not at else []), *([b"gone"] if w == "a name that is not there" and not at else [])]
            if w == "endless":                          # as good as: three times what the judge takes
                if from_ > 300_000:
                    return bytes(4)
                return (lambda e: struct.pack("<I", len(e)) + e)(b"".join(bytes(13) + struct.pack("<QBH", from_ + i, 8, 6) + b"%06x" % ((from_ + i) % (1 << 24)) for i in range(1, 2000)))
            out = b""
            for i, name in enumerate(names[from_:][:2], from_ + 1):
                out += bytes(13) + struct.pack("<QBH", i, 0, len(name)) + name
            return struct.pack("<I", len(out)) + out
        if kind == 116:
            at_, room = struct.unpack_from("<QI", b, 4)
            if fid not in opened or w == "a read fails" and at == (b"long",) and at_:
                return None
            if w == "dies" and at_:
                return "dies"
            got = (it + b"!" if w == "bytes behind the end" else it[:-1] if w == "a byte less" else it)[at_:][:min(room, 1000 if w == "small" else room)]
            return struct.pack("<I", len(got)) + got
        if kind == 120:
            del fids[fid]; opened.discard(fid); return b""
        return None


@case
def what_the_server_gives(w):
    m = w.m

    def tree(wrong=""):
        with tempfile.TemporaryDirectory(dir="/tmp") as d:
            path = pathlib.Path(d) / "s"
            Server(path, wrong)
            return m.tree(m.Nine(path))

    for wrong in ("", "small"):
        got = tree(wrong)
        assert {p: s.body for p, s in got.items()} == {"/": None, "/a": b"twelve bytes", "/d": None, "/d/x": b"", "/long": Server.TREE[(b"long",)]}, got.keys()
        assert got["/a"][:5] == (FILE, 0o644, WHO, WHO, 1) and got["/d"][:5] == (FOLDER, 0o755, WHO, WHO, 1)
    for wrong, why in (("one file twice", "the same file"), ("no walk", "error 5"), ("a link", "neither a file nor a folder"), ("no size", "not all that is compared"), ("a name twice", "a name twice"), ("a name that is not there", "is not there"),
                       ("endless", "no end"), ("a read fails", "'/long': request 116 is answered with error 5"), ("bytes behind the end", "behind its end"), ("a byte less", "'/a': it has 12 bytes, and 11 come"), ("dies", "in the middle of an answer")):
        try:
            tree(wrong)
        except m.Bad as e:
            assert why in str(e), (wrong, e)
        else:
            raise AssertionError(f"{wrong} is taken")
    for wrong in ("another dialect", "too small", "another answer", "another tag"):
        raises(m.Untold, tree, wrong)


FAKE = """#!/bin/sh
# {0}
for a; do case $was in --listen) s=$a;; esac; was=$a; done
echo "stratumd: serving $1 on $s (backlog=4, msize=8388608, ds=1, ro=$([ "$6" = --read-only ] && [ "$7" = --root-dataset ] || echo not-)1)"
{1}
echo "stratumd: bound and ready (serving $s)"
trap '{2}; exit {3}' TERM
while :; do sleep 0.02; done
"""


@case
def what_the_server_says(w):
    m = w.m
    clean = 'echo "stratumd: clean shutdown"'
    with tempfile.TemporaryDirectory(dir="/tmp") as d:
        d = pathlib.Path(d)
        where = d / "src/cmd/stratumd/stratumd"
        where.parent.mkdir(parents=True)

        class Quiet:
            def __init__(self, path): pass
        m.Nine, m.tree = Quiet, lambda nine: {"/": "all of it"}
        for name, before, last, status, good in (("good", ":", clean, 0, True), ("damage", 'echo "stratumd: 1 place(s) are damaged"', clean, 0, False), ("status", ":", clean, 3, False), ("no word", ":", ":", 0, False),
                                                 ("more", ":", clean + '; echo "stratumd: more"', 0, False), ("ends", 'echo "stratumd: no such keyfile: k"; exit 2', ":", 0, False), ("killed", "kill -9 $$", ":", 0, None), ("killed at its end", ":", "kill -9 $$", 0, None)):
            where.write_text(FAKE.format(name, before, last, status)); where.chmod(0o755)
            if good:
                assert m.served(d / "part", d / "key", d, d) == {"/": "all of it"}
            else:
                raises(m.Untold if good is None else m.Bad, m.served, d / "part", d / "key", d, d)


@case
def what_it_ends_with(w):
    """All of `main`, with everything behind it made up."""
    import contextlib
    import io
    m = w.m

    def run(look, *a, line=LINES[1]):
        with tempfile.TemporaryDirectory() as d, contextlib.redirect_stdout(io.StringIO()) as said:
            d = pathlib.Path(d)
            (d / "line").write_bytes(line)
            m.look = look
            argv, sys.argv = sys.argv, ["judge", str(d / "card"), str(d / "key"), str(d / "line"), str(d / "out"), *a]
            try:
                return m.main(), said.getvalue().splitlines()[-1]
            finally:
                sys.argv = argv

    def fails(e):
        def look(*_):
            raise e
        return look

    good = lambda *_: w.seen(w.whole[1])
    numbers = "synced=952 asked=968 short=none halt=no"
    assert run(good, "closed") == (0, "THE POOL IS ALL THAT THE LIST LEAVES") and run(good, "before") == (1, "THE POOL IS NOT WHAT THE START HAD TO FIND")
    assert run(good, "calls", numbers) == (0, "IN ORDER") and run(good, "step", "3") == (0, "IN ORDER")
    assert run(fails(m.Bad("x")), "closed") == (1, "THE POOL IS NOT ALL THAT THE LIST LEAVES") and run(fails(m.Bad("x")), "calls", numbers) == (1, "NOT ALLOWED")
    for e in (m.Untold("x"), OSError("no room"), KeyError(3)):
        assert run(fails(e), "closed") == run(fails(e), "calls", numbers) == (2, "NO VERDICT")
    assert run(good, "calls", "synced=1 asked=968 short=none halt=no") == (2, "NO VERDICT") and run(good, "closed", line=b"no line\n") == (2, "NO VERDICT")
    for a in ((), ("closed", "x"), ("calls",), ("well",)):
        assert run(good, *a)[0] == 2
    # A commit may have been under way where the start ended early, and nowhere else.
    asked = []
    for a in (("before",), ("closed",), ("calls", numbers), ("step", "3")):
        run(lambda *a: asked.append(a[4]) or good(), *a)
    run(lambda *a: asked.append(a[4]) or good(), "calls", "synced=952 asked=968 short=none halt=good")
    assert asked == [0, 0, 1, 1, 0]


def block(g: int) -> bytes:
    """Of a label: what generation g has written, and noughts where there was none."""
    return random.Random(g).randbytes(56) + g.to_bytes(8, "little") + random.Random(-g).randbytes(4032) if g > 0 else bytes(4096)


def ring_of(newest: int) -> list[bytes]:
    return [block(newest - (newest - i) % 63) for i in range(63)] + [random.Random("who").randbytes(4096)]


@case
def the_labels_hold_each_generation(w):
    import contextlib
    import io
    m, whole = w.m, lambda newest: [ring_of(newest) for _ in range(4)]

    def with_(newest, *changes):
        four = whole(newest)
        for label, i, b in changes:
            four[label][i] = b
        return four
    with contextlib.redirect_stdout(io.StringIO()):
        for newest in (3, 62, 63, 64, 508):
            i, now, was = (newest + 1) % 63, block(newest + 1), block(newest - 62)
            torn = [now[:512 * k] + was[512 * k:] for k in (1, 4, 7)] + [was[:1536] + now[1536:2048] + was[2048:]]
            assert m.ring(whole(newest), False) == m.ring(whole(newest), True) == 2
            # Every state that the next commit's label goes through, a sector at a time, and no map is under way but between the halves.
            for order in ((0, 2, 1, 3), (0, 1, 2, 3)):
                for n in range(4):
                    done = [(k, i, now) for k in order[:n]]
                    for next_ in ([was] if n else []) + torn:
                        assert m.ring(with_(newest, *done, (order[n], i, next_)), True) == (1 if done and sorted(k for k, *_ in done) == [0, 2] and next_ == was else 2)
                        raises(m.Bad, m.ring, with_(newest, *done, (order[n], i, next_)), False)
            # No order leaves these.
            for some in ((1,), (2,), (3,), (0, 3), (1, 2), (1, 3), (2, 3), (0, 1, 3), (0, 2, 3), (1, 2, 3)):
                raises(m.Bad, m.ring, with_(newest, *((k, i, now) for k in some)), True)
            other = now[:3000] + bytes([now[3000] ^ 1]) + now[3001:]
            for bad in ([(0, i, now), (2, i, other)], [(0, i, other), (1, i, now), (2, i, now)], [(0, i, now), (1, i, torn[0][:9] + b"!" + torn[0][10:])], [(0, i, now), (2, i, now), (1, i, was[:600] + b"!" + was[601:])],
                        [(0, i, now), (3, i, torn[0])], [(1, i, torn[0])], [(0, i, now), (3, i, was[:3000] + b"!" + was[3001:])], [(k, i, block(newest + 2)) for k in (0, 1)], [(k, i, block(newest + 64)) for k in (0, 1)]):
                raises(m.Bad, m.ring, with_(newest, *bad), True)
            # An older one that is not in each copy, or in none, or is another generation's.
            for back in (0, 1, 5, 40):
                if newest - back > 0:
                    k, older = (newest - back) % 63, block(newest - back - 63)
                    for label in range(4):
                        if back or label != 3:
                            raises(m.Bad, m.ring, with_(newest, (label, k, older)), True)
                        raises(m.Bad, m.ring, with_(newest, (label, k, older)), False)
                    for under_way in (False, True):
                        if back:
                            raises(m.Bad, m.ring, with_(newest, *((label, k, older) for label in range(4))), under_way)
                            raises(m.Bad, m.ring, with_(newest, *((label, k, block(newest + 9)) for label in range(4))), under_way)
            for label in range(4):
                raises(m.Bad, m.ring, with_(newest, (label, 63, bytes(4096))), True)
            raises(m.Bad, m.ring, with_(newest, (0, i, now), (0, (i + 9) % 63, now)), True)
        # Where nobody has written yet there are noughts.
        raises(m.Bad, m.ring, with_(5, *((label, 40, b"x" * 40 + bytes(4056)) for label in range(4))), True)
        raises(m.Bad, m.ring, with_(5, (0, 6, block(6)), (1, 6, b"x" * 40 + bytes(4056)), (2, 6, b"x" * 40 + bytes(4056)), (3, 6, b"x" * 40 + bytes(4056))), True)


@case
def the_four_labels(w):
    m, size, asked = w.m, 40 << 20, []
    m.ring = lambda four, under_way: asked.append((four, under_way)) or 7
    with tempfile.TemporaryDirectory() as d:
        part = pathlib.Path(d) / "part.img"
        one = [random.Random(n).randbytes(262144) for n in range(4)]
        with part.open("wb") as f:
            f.truncate(size)
            for at, label in zip((0, 262144, size - 524288, size - 262144), one):
                f.seek(at)
                f.write(label)
        assert m.labels(part, True) == 7 and asked == [([[label[i:i + 4096] for i in range(0, 262144, 4096)] for label in one], True)]
        part.write_bytes(bytes(262144 * 4 - 4096))
        raises(m.Untold, m.labels, part, False)


@case
def what_the_scrub_says(w):
    m, said = w.m, "state 3 verified 18 failed 0 repaired 0 unrepairable 0 ranges 2 maps 2 restored 0\n"
    assert m.scrubbed(0, said, 2) == m.scrubbed(0, said, 1) == m.scrubbed(0, said.replace("maps 2", "maps 1"), 1) == 18
    assert m.scrubbed(1, said.replace("18", "0"), 2) == 0
    raises(m.Bad, m.scrubbed, 0, said.replace("18", "0"), 2)
    raises(m.Bad, m.scrubbed, 1, said, 2)
    for least, whole in ((2, 1), (2, 0), (1, 0)):
        raises(m.Bad, m.scrubbed, 0, said.replace("maps 2", f"maps {whole}"), least)
    for old, new in (("state 3", "state 2"), ("failed 0", "failed 1"), ("repaired 0 ", "repaired 1 "), ("unrepairable 0", "unrepairable 1"), (" restored 0", ""), (" maps 2", ""), ("0\n", "0\nmore\n")):
        raises(m.Bad, m.scrubbed, 0, said.replace(old, new), 2)
    for n in ("1", "10"):
        try:
            m.scrubbed(1, said.replace("restored 0", f"restored {n}"), 1)
        except m.Bad as e:
            assert f"has {n} node(s) free" in str(e)
        else:
            raise AssertionError("a map that is not the last one")
    # The pool does not open: that is its own fault. The tool was killed, or this machine has no more of something: that is not.
    raises(m.Bad, m.scrubbed, 1, "poolscrub: stm_fs_mount(a[1], &o, &fs): status -103\n", 2)
    for status, text in ((-9, ""), (-6, said), (1, "poolscrub: stm_fs_mount(a[1], &o, &fs): status -5\n"), (1, "poolscrub: stm_scrub_step(sc): status -12\n"), (1, "poolscrub: stm_scrub_step(sc): status -28\n"), (1, said.replace("maps 2", "maps -1"))):
        raises(m.Untold, m.scrubbed, status, text, 2)


MADE = '''import pathlib, sys
HOST = "the host"
def copied(card, to, control): to.write_bytes(card.read_bytes()); return 1, SIZE, []
def scrub(out): p = out / "scrub"; p.write_text("#!/bin/sh\\necho \'" + SAID + "\'\\nexit " + str(STATUS) + "\\n"); p.chmod(0o700); return p
'''


@case
def what_a_look_hands_on(w):
    import contextlib
    import io
    m, said, asked = w.m, "state 3 verified 18 failed 0 repaired 0 unrepairable 0 ranges 2 maps 2 restored 0", []
    small, big = {"/": types.SimpleNamespace(body=None), "/a": types.SimpleNamespace(body=b"x")}, {"/a": types.SimpleNamespace(body=bytes(m.CHUNK))}
    gives = [small]
    m.labels = lambda part, under_way: asked.append(("labels", part.parent.name, under_way)) or 2 - bool(under_way)
    m.served = lambda part, key, out, host: asked.append((part.parent.name, key, host)) or gives[0]
    m.tools = lambda host: f"those of {host}"

    def look(said, *under_way, status=0, size=1024, name="card.img"):
        with tempfile.TemporaryDirectory() as d, contextlib.redirect_stdout(io.StringIO()):
            d = pathlib.Path(d)
            (d / "board-pool-check.py").write_text(f"SAID, STATUS, SIZE = {said!r}, {status}, {size}\n{MADE}")
            for other in ("board-pool-judge.py", "board-pool-scrub.c"):
                (d / other).write_text(other)
            (d / name).write_bytes(b"card")
            m.HERE = d
            (d / "out").mkdir()
            return m.look(d / name, "the key", 2, d / "out", *under_way)
    assert look(said) is small and asked == [("labels", "for-scrub", 0), ("for-server", "the key", "the host")]
    assert look(said.replace("maps 2", "maps 1"), 1, name="part.img") is small and asked[2] == ("labels", "for-scrub", 1)
    raises(m.Bad, look, said.replace("maps 2", "maps 1"))
    raises(m.Untold, lambda: look(said, size=512))
    gives[0] = big
    assert look(said) is big
    raises(m.Untold, lambda: look(said.replace("18", "0"), status=1))
    gives[0] = small
    assert look(said.replace("18", "0"), status=1) is small
    # The tools are named, and no other ones than those that are wanted say anything.
    for want in ("those of the host", "others"):
        with unittest.mock.patch.dict(os.environ, HOSTSHA256=want):
            n = len(asked)
            if want == "others":
                raises(m.Untold, look, said)
                assert len(asked) == n
            else:
                assert look(said) is small


@case
def which_tools(w):
    """Each byte that is used here has a part in the digest, and so has each name. Whatever else is there has none."""
    with tempfile.TemporaryDirectory() as d:
        host, home = pathlib.Path(d) / "host", pathlib.Path(d) / "home"
        server, one, two, header, deep = all_of_it = [host / "src/cmd/stratumd/stratumd", host / "src/a/one.a", host / "third/two.a", home / "include/one.h", home / "include/stratum/two.h"]
        beside = [host / "src/a/one.o", home / "src/one.h", host / "src/cmd/stratumd/log"]
        for f in (*all_of_it, *beside):
            f.parent.mkdir(parents=True, exist_ok=True)
            f.write_text(f.name)
        (host / "CMakeCache.txt").write_text(f"A:STRING=b\nCMAKE_HOME_DIRECTORY:INTERNAL={home}\nZ:BOOL=ON\n")
        good = w.m.tools(host)
        assert re.fullmatch("[0-9a-f]{64}", good)
        for f in all_of_it:
            f.write_text("other")
            assert w.m.tools(host) != good, f
            f.write_text(f.name)
        for f in beside:
            f.write_text("other")
        assert w.m.tools(host) == good
        one.rename(one.with_name("onf.a"))                 # the same bytes in the same order
        assert w.m.tools(host) != good
        one.with_name("onf.a").unlink()
        two.unlink()
        assert w.m.tools(host) != good
        header.unlink()
        deep.unlink()
        raises(w.m.Untold, w.m.tools, host)
        server.unlink()
        raises(OSError, w.m.tools, host)
        raises(w.m.Untold, w.m.seal, host, [])


# What takes the place of what. Each name is a fault that some case has to see.
FAULTS = dict(
    the_server_is_not_looked_at=("[host / 'src/cmd/stratumd/stratumd', *host.rglob('*.a')]", "[*host.rglob('*.a')]"),
    the_libraries_are_not_looked_at=("[host / 'src/cmd/stratumd/stratumd', *host.rglob('*.a')]", "[host / 'src/cmd/stratumd/stratumd', *host.glob('src/a/*.a')]"),
    some_headers_are_not_looked_at=("headers.rglob('*.h')", "headers.glob('*.h')"),
    the_places_do_not_count=(" {f.relative_to(root)}", ""),
    nothing_has_a_digest=('    if not files:\n        raise Untold(f"{root} has nothing of what is wanted")\n', ""),
    any_tools=('if has != os.environ.get("HOSTSHA256", has):', "if False:"),
    a_step_that_nobody_has_seen_saved=('if last and row[last - 1].what != "sync":', "if False:"),
    another_step_is_named=("for call in row[:last] if call.what == 'sync'", "for call in row[:last]"),
    the_second_label_is_left_out=("(0, LABEL, size - 2 * LABEL, size - LABEL)", "(0, 0, size - 2 * LABEL, size - LABEL)"),
    a_part_of_a_label=("for at in range(0, LABEL, BLOCK)] for one in four]", "for at in range(0, LABEL - BLOCK, BLOCK)] for one in four]"),
    labels_may_be_apart=("if len(apart) > under_way or", "if len(apart) > 1 or"),
    two_blocks_may_be_apart=("if len(apart) > under_way or", "if len(apart) > 2 * under_way or"),
    the_identity_may_change=(" or 63 in apart:", ":"),
    another_way_round_the_ring=("max(newest - (newest - i) % 63, 0)", "max(newest - (newest - i) % 64, 0)"),
    a_generation_may_be_lost=("if wrong := [i for i in range(63) if i not in apart and not old(four[0][i], i)]:", "if wrong := []:"),
    the_lost_one_is_looked_for_in_one_half=("if wrong := [i for i in range(63) if", "if wrong := [i for i in range(32) if"),
    what_nobody_wrote_may_be_anything=("gen(b) == due(i) and (due(i) > 0 or not any(b))", "gen(b) == due(i)"),
    any_block_may_be_apart=("if (newest + 1) % 63 != i or not", "if not"),
    any_order=("if (newest + 1) % 63 != i or not any(fits(order, n) for order in ORDERS for n in range(4)):", "if (newest + 1) % 63 != i:"),
    the_order_of_a_reservation_alone=("ORDERS = (0, 2, 1, 3), (0, 1, 2, 3)", "ORDERS = (0, 2, 1, 3),"),
    the_order_of_a_final_alone=("ORDERS = (0, 2, 1, 3), (0, 1, 2, 3)", "ORDERS = (0, 1, 2, 3),"),
    what_is_written_may_be_old=("all(map(new, done)) and ", ""),
    what_is_not_written_may_be_new=("all(old(b, i) for b in rest) and ", ""),
    the_written_ones_may_differ=("len({*done}) < 2 and ", ""),
    the_others_may_differ=("len({*rest}) < 2 and", "True and"),
    a_torn_one_may_be_anything=("not done or not rest or all(", "True or all("),
    a_map_may_be_torn_at_any_time=("return 1 if new(them[0]) and them[0] == them[2] and them[1] == them[3] else 2", "return 1"),
    no_map_may_be_torn=("return 1 if new(them[0]) and them[0] == them[2] and them[1] == them[3] else 2", "return 2"),
    a_map_may_be_torn_behind_the_halves=("them[0] == them[2] and them[1] == them[3] else 2", "them[0] == them[2] else 2"),
    a_map_may_be_torn_before_the_halves=("if new(them[0]) and them[0] == them[2] and", "if new(them[0]) and"),
    a_commit_under_way_at_an_end_in_order=('a[4] == "step" or a[4] == "calls" and', 'a[4] in ("step", "closed") or a[4] == "calls" and'),
    no_commit_under_way_at_an_early_end=('a[4] == "step" or a[4] == "calls" and not a[5].endswith(" halt=good")', "False"),
    a_commit_under_way_behind_halt=('and not a[5].endswith(" halt=good")', ""),
    a_map_that_is_not_whole=("if told and int(told[2]) < whole:", "if told and int(told[2]) < 1:"),
    no_map_is_whole=("if told and int(told[2]) < whole:", "if told and int(told[2]) < whole - 1:"),
    the_labels_are_not_asked_for_the_commit=("labels(copies[0], under_way)", "labels(copies[0], True)"),
    the_map_is_not_asked_for_the_commit=("scrub.stdout, whole)", "scrub.stdout, 1)"),
    a_scrub_that_is_killed=("if status < 0 or", "if"),
    a_pool_that_nobody_could_read=('" maps -1 " in said or ', ""),
    a_mac_without_room=("status -(5|12|28)", "status -(5|12)"),
    a_mount_that_fails_says_nothing=("status -(5|12|28)", "status -\\d+"),
    a_server_that_is_killed=("(Untold if server.returncode < 0 else Bad)", "Bad"),
    a_server_that_is_killed_at_its_end=("            if status < 0:\n", "            if False:\n"),
    the_labels_at_the_end_are_left_out=("(0, LABEL, size - 2 * LABEL, size - LABEL)", "(0, LABEL, 0, LABEL)"),
    a_disk_without_room_for_labels=("if size < 4 * LABEL or any(len(one) != LABEL for one in four):", "if False:"),
    nodes_that_the_map_has_free=('if told and told[3] != "0":', "if False:"),
    a_look_at_less_than_the_line_says=("if size != sectors * SECTOR:", "if False:"),
    a_scrub_over_nothing_with_files=("if not blocks and max(", "if False and max("),
    the_server_gets_what_was_scrubbed=("served(copies[1], key", "served(copies[0], key"),
    a_scrub_that_fails=('if not told or status != (told[1] == "0"):', "if not told:"),
    a_scrub_over_nothing_is_good=('status != (told[1] == "0")', "status"),
    a_scrub_that_finds_something=('if not told or status != (told[1] == "0"):', "if not told: return 1\n    if False:"),
    a_block_that_was_mended=("failed 0 repaired 0 unrepairable 0 ranges", r"failed 0 repaired \d+ unrepairable 0 ranges"),
    a_block_that_cannot_be_mended=("failed 0 repaired 0 unrepairable 0 ranges", r"failed 0 repaired 0 unrepairable \d+ ranges"),
    a_block_that_fails=("failed 0 repaired 0 unrepairable 0 ranges", r"failed \d+ repaired 0 unrepairable 0 ranges"),
    a_scrub_that_did_not_end=('r"state 3 verified', 'r"state \\d verified'),
    the_salt_is_not_mixed=("mix(salt ^ mix(t))", "mix(salt ^ t)"),
    a_stream_from_its_beginning=("[at - 8 * first:][:n]", "[:n]"),
    any_version_of_the_text=("!= DIGEST:", "== 0:"),
    the_last_steps_have_syncs=("k > len(steps(start)) - 3", "k > len(steps(start))"),
    one_folder_of_a_move=("if parent(rest[0]) != parent(p):", "if False:"),
    a_folder_of_everybody=('"/one/a/b/c": 0o700, ', ""),
    smaller_calls=("SECTOR = (1 << 64) - 1, 4294967294, 65536, 512", "SECTOR = (1 << 64) - 1, 4294967294, 32768, 512"),
    what_was_there_comes_back=('.ljust(call.at, b"\\0")', '.ljust(call.at, b"\\1")'),
    the_second_start_finds_an_empty_pool=('return made if start == 1 else calls(1, salt, made)[1]', "return made"),
    any_right=("(seen.kind, seen.mode, seen.uid, seen.gid) ==", "(seen.kind, node.mode, seen.uid, seen.gid) =="),
    any_user=("(seen.kind, seen.mode, seen.uid, seen.gid) ==", "(seen.kind, seen.mode, WHO, seen.gid) =="),
    any_group=("(seen.kind, seen.mode, seen.uid, seen.gid) ==", "(seen.kind, seen.mode, seen.uid, WHO) =="),
    any_kind=("(seen.kind, seen.mode, seen.uid, seen.gid) ==", "(0o040000 if node.body is None else 0o100000, seen.mode, seen.uid, seen.gid) =="),
    any_links=("seen.links == 1 and seen.body == node.body", "seen.body == node.body"),
    only_the_length=("seen.links == 1 and seen.body == node.body", "seen.links == 1 and len(seen.body) == len(node.body)"),
    a_name_too_many=("for path in sorted({*seen, *pool}):", "for path in sorted({*pool}):"),
    a_name_that_is_missing=("for path in sorted({*seen, *pool}):", "for path in sorted({*seen}):"),
    a_sync_that_is_none=("or f and f not in syncs or", "or"),
    a_sync_between=(" or any(f < c < g for c in syncs):", ":"),
    a_call_that_is_not_there=("not f <= g <= len(row)", "not f <= g"),
    a_short_count_of_all=("short >= len(row[g - 1].body)", "short > len(row[g - 1].body)"),
    halt_before_the_end=("if halted and (g != len(row) or short is not None):", "if False:"),
    halt_changes_nothing=("        n = n._replace(synced=n.asked)\n", "        pass\n"),
    a_short_count_is_not_used=("    if n.short is not None:\n", "    if False:\n"),
    the_step_before=("if call.step <= k), default=0)", "if call.step < k), default=0)"),
    one_call_less=("for c in range(n.synced, n.asked + 1):", "for c in range(n.synced, n.asked):"),
    one_call_more=("for c in range(n.synced, n.asked + 1):", "for c in range(n.synced, min(n.asked + 2, len(row) + 1)):"),
    one_call_before=("for c in range(n.synced, n.asked + 1):\n        if c > n.synced:", "for c in range(max(0, n.synced - 1), n.asked + 1):\n        if c > max(0, n.synced - 1):", "for call in row[:n.synced]:", "for call in row[:max(0, n.synced - 1)]:"),
    no_write_is_cut=("            if there and not differ(", "            if False and not differ("),
    a_cut_write_that_nobody_asked_for=("if c < n.asked and (call := row[c])", "if c < len(row) and (call := row[c])"),
    a_cut_write_beside_anything=("if there and not differ(but(seen, {call.path}), but(pool, {call.path})):", "if there:"),
    a_cut_write_with_any_byte=("and got == old + new[:b] else", "else"),
    a_cut_write_over_old_bytes=("or got[end:] != old[end:]:", ":"),
    a_cut_write_has_all=("if 1 <= b < len(new)", "if 1 <= b <= len(new) + 1"),
    a_cut_in_the_middle_is_not_seen=("return range(max(1, last), min(len(new) - 1, first) + 1)", "return range(0)"),
    nothing_is_out_of_order=('return ("OUT OF ORDER", fits) if fits else', 'return ("NOT ALLOWED", fits) if fits else'),
    a_later_sync_is_passed=('ahead = next((i for i in range(c, n.asked) if row[i].what == "sync"), n.asked)', "ahead = len(row)"),
    a_file_may_be_longer=("<= max(end, len(old)) or", "<= 1 << 40 or"),
    a_hole_is_not_allowed=("any(g not in (0, n) for g, n in zip(it.body[len(old):]", "any(g not in (n,) for g, n in zip(it.body[len(old):]"),
    any_byte_of_a_new_file=("any(g not in (0, n) for g, n in zip(it.body[len(old):]", "any(False for g, n in zip(it.body[len(old):]"),
    the_old_bytes_may_go=("or it.body[:len(old)] != old or", "or"),
    any_byte_of_a_middle=("any(g not in (o, n) for", "any(g not in (o, n, 0) for"),
    a_middle_of_any_length=("if len(it.body) != len(old) or any(g not in (o, n)", "if any(g not in (o, n)"),
    any_right_of_what_is_under_way=("not same(it._replace(body=b\"\"), Node(new[path].mode, b\"\"))", "False"),
    a_file_under_way_has_to_be_there=('if it is None and word in ("FILE", "MANY"):', "if False:"),
    all_the_rest_may_change=("return not differ(but(seen, touched), but(pool, touched))", "return True"),
    an_answer_to_another_question=("if (what, whose) != (kind + 1, tag):", "if what != kind + 1:"),
    any_answer=("if (what, whose) != (kind + 1, tag):", "if whose != tag:"),
    any_dialect=('if body[6:6 + n] != b"9P2000.L" or', "if"),
    a_room_for_nothing=("or not 4096 <= most <= self.MOST + 24:", ":"),
    a_name_twice=("if len(set(names)) != len(names):", "if False:"),
    a_file_twice=("if len(set(files)) != len(files):", "if False:"),
    a_link=("if it.kind not in (0o040000, 0o100000):", "if False:"),
    not_all_is_said=("if valid & 0x20F != 0x20F:", "if False:"),
    bytes_behind_the_end=("            if have > size:\n", "            if False:\n"),
    fewer_bytes=("        if have != size:\n", "        if have > size:\n"),
    only_one_run_of_names=("            if not b:\n                return out\n            while b:", "            if not b or out:\n                return out\n            while b:"),
    a_listing_without_an_end=("if len(out) > 100_000:", "if len(out) > 1 << 40:"),
    any_status=("if status or said() != [", "if said() != ["),
    any_words=("if status or said() != [", "if status or not said() or [] == ["),
    a_server_that_may_write=('"--read-only", "--root-dataset"', '"--root-dataset"'),
    an_error_here_is_the_pools=('status, said = 2, [f"{type(e)', 'status, said = 1, [f"{type(e)'),
    a_bad_pool_is_good=('status, said = 1, [str(e), {', 'status, said = 0, [str(e), {'),
    out_of_order_is_good=('return int(word != "IN ORDER")', 'return int(word == "NOT ALLOWED")'),
)
OWN = {"the_salt_is_not_mixed", "a_stream_from_its_beginning", "smaller_calls"}


def red(text: str, own: bool, which: list[int] | None = None) -> str:
    """The first case that fails, and how."""
    try:
        world = World(loaded(text), own)
    except Exception as e:
        return f"the list: {type(e).__name__}"
    for f in [CASES[i] for i in which] if which else CASES:
        real = dict(world.m.__dict__)
        try:
            f(world)
        except Exception as e:
            return f"{f.__name__}: {type(e).__name__} {str(e)[:300]}"
        finally:
            world.m.__dict__.update(real)
    return ""


def spoilt(name: str) -> tuple[str, str]:
    signal.alarm(100)
    text = PROGRAM.read_text()
    for old, new in zip(FAULTS[name][::2], FAULTS[name][1::2]):
        text = text.replace(old, new)
    return name, red(text, name in OWN)


def main() -> int:
    logs, mutants = hostc.arguments(__doc__)
    text = PROGRAM.read_text()
    if lost := [n for n, f in FAULTS.items() if any(text.count(old) != 1 for old in f[::2])]:
        print(f"FAIL: these faults do not find their text once: {lost}")
        return 1
    World(loaded(text), False)                          # and with it all bytes of the list, for the children
    fork, unseen = multiprocessing.get_context("fork"), []
    with fork.Pool(4) as pool:
        if why := [x for x in pool.starmap(red, [(text, False, [i]) for i in range(len(CASES))], 1) if x]:
            print("FAIL " + "\n     ".join(why))
            return 1
    if mutants:
        with fork.Pool(4, maxtasksperchild=1) as pool:
            for name, left in [(n, pool.apply_async(spoilt, (n,))) for n in FAULTS]:
                try:
                    seen = left.get(150)[1]
                except multiprocessing.TimeoutError:
                    seen = "it does not end"
                print(f"{'seen' if seen else 'NOT SEEN'} {name}: {seen[:160]}", flush=True)
                if not seen:
                    unseen.append(name)
    (logs / "said").write_text(f"{unseen}\n")
    print(f"FAIL: {len(unseen)} of {len(FAULTS)} faults are not seen: {unseen}" if unseen else f"PASS: {len(CASES)} cases" + (f", {len(FAULTS)} faults seen" if mutants else ""))
    return int(bool(unseen))


if __name__ == "__main__":
    sys.exit(main())
