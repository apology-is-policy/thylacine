#!/usr/bin/env python3
"""tools/board-owner-boots.py against a made-up machine: each good way passes, and each planted fault is a FAIL that names itself.

Nothing here waits. The machine and the program under test share one clock that is made up too: it moves on when the
program waits for the machine, to the next thing that the machine does. So a case says the same on a busy host.

Each start goes through the whole program, from its arguments to its verdict; what is made up is QEMU, and the tree's
tools/board-boots.py. The starts of a chain hand each other the file of the chain and what was on the disk.
--mutants also spoils the program: each of its checks switched off, and its bounds and rules moved a little (FAULTS). Each has to
turn a case red."""
import argparse, concurrent.futures, contextlib, hashlib, heapq, io, json, os, pathlib, re, socket, subprocess, sys, tempfile, time, types

ROOT = pathlib.Path(__file__).resolve().parent.parent
SOURCE = (ROOT / "tools/board-owner-boots.py").read_text()


def program(text):
    m = types.ModuleType("boots"); m.__doc__ = "usage"; m.__file__ = str(ROOT / "tools/board-owner-boots.py"); exec(compile(text, "board-owner-boots.py", "exec"), m.__dict__); m.LIMIT = 100; return m


t = program(SOURCE)

# The prompt as an elevated ut draws it on the emulated Pi, byte for byte (2026-12-29).
PROMPT = "\x1b[s\x1b[9999;9999H\x1b[6n\x1b[u\r\x1b[K\x1b[38;2;154;143;138m/home/michael\x1b[0m \x1b[38;2;200;168;130m\u2016[axe]#\x1b[0m \r\x1b[22C".encode()
SHELL = b"\r\nThylacine textual shell\r\n" + PROMPT
WORDS = b"\r\n" + t.WORDS + b"\r\n"
GONE = b"warden: lost cardfs pid=12 code=Some(73) signal=None. Both disks unavailable until restart\r\n"
SLOT = b"board-owner: the slot is not what it was, so the card's server has to end\r\n"
TELLS = {k: b"board-owner: QEMU ONLY: %s from now on\r\n" % v for k, v in {"high": b"the slot is switched", "silent": b"no answer comes", "stuck": b"it stands still"}.items()}
STILL = TELLS["stuck"]
STDOUT = b"warden: slot watch ended (owner pid=13 exited): owner closed stdout before SAME\r\n"
WHY = {"stuck": b"warden: slot watch ended (owner pid=13 stop requested): board deadline expired\r\n", "high": STDOUT, "silent": STDOUT, "panel-stuck": b"warden: slot watch ended (owner pid=13 stop requested): board deadline expired\r\n", "panel": b"warden: slot watch ended (owner pid=13 stop requested): owner closed stdout\r\n"}
CLOSED = b"cardfs: the pool's file is closed: no request had to be repeated, at 50000 kHz at most over 4 line(s)\r\n"
KILLED = b"joey: DAEMON EXITED: warden pid=7 signal=9\r\n"
TOOK = b"board-owner: the firmware took %d ms for an answer, longer than for any before\r\n"
ASKED = b"".join(b"board-owner: %s: 00030001 answered 80000008: 0000000c 00000001\r\n" % w
                 for w in (b"the clock's state", b"its measured rate", b"the selector's pin", b"its level"))
ASKED += b"board-owner: its supported maximum: 00030004 answered 80000008: 0000000c 1dcd6500\r\n"
RECORD = b"warden: board-owner pool-record=3 no hardware, DMA or driver rights\r\n"
HIGHEST = ASKED.splitlines(True)[-1]
FOUND = b"cardfs: a card of 4096 MiB at 50000 kHz at most over 4 line(s)\r\n"
PS = (b"PID PPID NAME STATE\r\n1    0    joey    ALIVE    5    36\r\n12    7    cardfs    ALIVE    3    172\r\n13    7    board-owner    ALIVE    2    30\r\n"
      b"17    1    card-notice    ALIVE    1    12\r\n7    1    warden    ALIVE    2    90\r\n")
ENDED = b"warden: %s pid=%d exited code=Some(1) signal=None (not restarted)\r\n"
KEY = object()
KERNEL, ARCHIVE = b"a kernel", b"an archive"
STARTER = "import sys\nq = sys.modules['made_up']\nfor n in ('fdt', 'CASES', 'scanned', 'prop', 'Lines', 'Debugger'): globals()[n] = getattr(q, n)\n"
CRASHES = b"".join(b"warden: crash-probe pid=%d exited code=Some(72)\r\nwarden: crash-probe crashed -> restart 1/3 after 50ms\r\n" % n for n in range(1553, 1557)) + b"warden: crash-probe gave up after 3 restart(s) -- device unavailable (soft)\r\n"        # in joey's boot tests, on purpose


class Machine:
    """The guest, its serial line and the clock. What it does on its own are generators that yield the seconds they wait."""

    def __init__(self, kind, card, faults, disk, now):
        self.now, self.kind, self.card, self.f, self.disk = now, kind, card, faults, disk
        self.due, self.order, self.out, self.typed, self.keys, self.wait, self.shut, self.calls = [], 0, b"", b"", [], 1.0, False, 0
        self.front, self.saved, self.at_ctl = False, True, False; self.stop, self.right, self.reader, self.panel, self.kept, self.count, self.dir, self.second, self.stopped, self.done, self.touched, self.opened = False, b"", None, False, b"", 0, "?", "?", 0, 0, [], 0

    def power(self, scenario):
        self.began = self.now; m = re.fullmatch(r"(\w+)-(after|at)=(\d+)", scenario); self.plays = f"Some(({m[2].capitalize()}({m[3]}), {m[1].capitalize()}))" if m else "None"
        self.start(self.console()); self.start(self.saves())
        if m and m[2] == "at": self.start(self.lose(int(m[3]) + self.f.get("slow clock", 0) + self.f.get("late by", 0.3)))
        if self.kind == "late": self.start(self.answers())

    # the clock, as the module `time`
    def time(self): self.count_of_calls(); return self.now
    def monotonic(self): return self.now - (self.f.get("set by", 0) if self.now > self.began + 60 else 0)
    def count_of_calls(self):
        """A spoilt program may wait for what never comes: this ends it."""
        self.calls += 1
        if self.calls > 20000: raise SystemExit("the program waits for ever")
    def sleep(self, seconds): self.until(self.now + seconds, lambda: False)

    # the serial line, as a socket
    def settimeout(self, seconds): self.wait = seconds
    def recv(self, _):
        self.count_of_calls(); self.until(self.now + self.wait, lambda: self.out or self.shut)
        if self.out: b, self.out = self.out, b""; return b
        if self.shut: return b""
        raise socket.timeout
    def sendall(self, b):
        self.typed += b
        while m := re.match(rb"(?s).*?(?:\r|\x01b)", self.typed): self.keys.append(m[0]); self.typed = self.typed[m.end():]
        if self.reader and self.keys: g, self.reader = self.reader, None; self.step(g, self.keys.pop(0))

    # what the machine does on its own
    def until(self, end, enough):
        while not enough():
            if not self.due or self.due[0][0] > end: self.now = end; return
            at, _, g = heapq.heappop(self.due); self.now = max(self.now, at); self.step(g)
    def start(self, g): self.step(g)
    def step(self, g, value=None):
        while not self.shut:
            try: wait = g.send(value)
            except StopIteration: return
            if wait is not KEY: self.order += 1; heapq.heappush(self.due, (self.now + wait, self.order, g)); return
            if not self.keys: self.reader = g; return
            value = self.keys.pop(0)

    def say(self, b): self.out += self.f.get("say", lambda b: b)(b)
    def touch(self): os.utime(self.card, (self.now,) * 2); self.touched.append(self.now)
    def clock(self): return int(self.now - self.began - self.f.get("slow clock", 0))
    def saves(self):
        """What was written since the last time gets to the card, and with the end of the save it is there at the next start. `half`: under the panel no save ends; `half full`: none from the full log on."""
        while not self.stop:
            yield self.f.get("saves", 5)
            if not self.saved and not self.stop and not self.f.get("dry") and not (self.panel and self.f.get("no saves")):
                self.touch(); self.saved = True
                if not (self.panel and (self.f.get("half") or self.f.get("half full") and len(self.kept) > 8000)): self.done = self.count

    def often(self):
        """`board-owner save-often`: each of its saves is one of the whole disk."""
        while not self.stop and self.clock() < self.f.get("ticks", 1e9):
            if not self.f.get("dry") and not (self.panel and self.f.get("no saves")): self.touch(); self.done = self.count
            yield self.f.get("often", 0.6)

    def procs(self):
        """Who is there: behind the loss neither the server nor its owner, but where one takes a while to end or is started again."""
        since = self.now - self.stopped; there = not self.stop or since < self.f.get("lingers", 0) or since > self.f.get("again", 9e9); new = self.stop and since > self.f.get("again", 9e9)
        return b"".join(l.replace(b"12 ", b"99 ") if new else l for l in PS.splitlines(True) if there or not any(b" %s " % w in l for w in (b"cardfs", b"board-owner", *[b"warden"] * (self.kind == "killed"))))

    def free(self):
        """Until who is no part of the panel may write to the console: it is shut, and what was kept is out."""
        while self.panel: yield 0.1
    def log(self, b):
        """A line of the log: under the panel it is kept, and waits when there is no room for it."""
        b = self.f.get("log", lambda b: b)(b); n = b.replace(b"\r", b"")
        if self.panel and len(self.kept) + len(n) <= self.f.get("room", 8192): self.kept += n; return
        yield from self.free()
        self.say(b)

    def write(self, says):
        """The program that writes, a number and more a second. Behind the loss the server still takes its lines, and it goes on to the next big file."""
        lines, second, k = self.dir + "/lines", self.second, 0; self.disk.setdefault(second, b"nobody has written to it\r\n" if second.startswith(t.CUT) else b"")
        while True:
            for i in range(1, 9):
                if self.stop:
                    for j in range(i, 9):
                        if says and self.count < self.f.get("mute", 9999): self.say(b"w %d %d\r\n" % (k + 1, j))
                        if self.f.get("keeps"): self.disk[lines] += b"%d %d %d\r\n" % (k + 1, j, self.clock()); self.disk[second] += b"%d %d\r\n" % (k + 1, j)
                        yield 0.8
                    if self.f.get("no error"): self.front = False; return
                    yield from self.free()
                    self.say(self.f.get("error", b"ut: > %s/a: open failed: I/O error\r\n" % self.dir.encode()) + (PROMPT if self.front else b"")); self.front = False; return
                while self.panel and self.f.get("held"): yield 0.4
                self.count += 1; self.disk[lines] = self.disk.get(lines, b"") + b"%d %d %d\r\n" % (k + 1, i, self.clock()); self.disk[second] += b"%d %d\r\n" % (k + 1, i)
                self.saved = False
                if says and self.f.get("skips") != self.count and self.count < self.f.get("mute", 9999): self.say(b"w %d %d\r\n" % (k + 1, i))
                if self.f.get("stalls") == self.count: yield self.f.get("so long", 12)
                yield self.f.get("slower", 0.8) if self.panel else 0.8
                if self.f.get("stops") == self.count: self.front = False; return
            yield self.f.get("big", 0)
            k += 1; self.disk[self.dir] = k
            if says and self.count < self.f.get("mute", 9999): self.say(b"b %d\r\n" % k)

    def fill(self, name):
        yield self.f.get("fills", 8)
        a = self.clock()
        for n in range(self.f.get("fill", 400)): yield from self.log(b"fill %03d ..............\r\n" % n)
        self.disk[name] = b"%d\r\n%d\r\n" % (a, self.clock())

    def answers(self):
        """An owner whose firmware takes longer each time. The thread that says so is not the one that vouches, but with `aloud`."""
        ms = 2200
        while not self.stop:
            yield ms / 1000 + 1
            began = self.now; yield from self.log(TOOK % ms); ms += self.f.get("longer", 8)
            if self.f.get("aloud") and self.now - began > 8: self.start(self.lose(0)); return

    def lose(self, after):
        yield after
        kind = self.kind
        if kind in TELLS: yield from self.log(TELLS[kind])
        yield {"silent": 3, "stuck": 8, "panel-stuck": 8}.get(kind, 0.01)
        yield self.f.get("unnoticed", 0)
        if self.f.get("speaks first"):
            if self.f.get("gives up"): yield self.f["gives up"]
            else: yield from self.log(WHY[kind])
        yield self.f.get("goes on", 0.1)
        self.stop, self.stopped = True, self.now
        if self.f.get("last write"): self.start(self.more(self.f["last write"]))
        if early := self.f.get("speaks first") and not self.f.get("gives up"): pass
        if kind in ("high", "silent") or kind == "panel" and self.f.get("owner speaks"):
            for line in ASKED.splitlines(True) if kind != "silent" else (): yield from self.log(line)
            yield from self.log(SLOT)
        if kind == "killed": yield from self.log(KILLED)
        self.start(self.notice(self.f.get("notice", 0)))
        yield self.f.get("reports", 0.01)
        if kind != "killed": yield from self.log(b"" if early else WHY.get(kind, STDOUT)); yield from self.log(GONE)
        if self.f.get("later"): yield 12; yield from self.log(self.f["later"])
        if self.f.get("dies"): yield self.f["dies"]; self.shut = True
        if self.f.get("cut off"): raise SystemExit("cut off")
    def more(self, seconds):
        yield seconds
        self.touch()
    def notice(self, after):
        yield after
        yield from self.free()
        self.say(WORDS)

    def gives(self, n):
        """What QEMU logs when its card gives so many bytes."""
        with self.reads.open("a") as f: f.write("".join(f"9@1798737618.795948:sdcard_read_block addr {512 * k:#x} size 0x200\n" for k in range(n // 512)))
    def shell(self, line):
        """What one command says, and its status."""
        if line == b"cd /ctl": self.at_ctl = True; return b"", 0
        if line == b"cat procs" and not self.at_ctl: return b"cat: procs: no such file\r\n", 1
        if line == b"cat procs": return self.f.get("ps", lambda b: b)(self.procs()), 0
        if line == b"date +%s": return b"%d\r\n" % self.f.get("date", lambda x: x)(self.clock()), 0
        if m := re.fullmatch(rb"cat (\S+)", line):
            p = m[1].decode()
            return (self.disk[p], 0) if p in self.disk else (b"nobody has written to it\r\n", 0) if p.startswith(t.CUT) else (b"cat: no such file\r\n", 1)
        if m := re.match(rb"for \(k in \$\(seq 1 (\d+)\)\) \{ seq.* (\S+)/big-", line): return b"".join((b"whole %d\r\n" if k <= self.disk.get(m[2].decode(), 0) else b"broken %d\r\n") % k for k in range(1, int(m[1]) + 1)), 0
        if m := re.fullmatch(rb"cat (\S+) \| wc -c", line): return b"  %d\r\n" % self.f.get("size", lambda n: n)(len(self.shell(b"cat " + m[1])[0].replace(b"\r\n", b"\n"))), 0
        if line == b"cat /goroot/bin/* | head -c 40000000 | wc -c": self.gives(self.f.get("gives", 40_000_256)); return b"  40000000\r\n", 0
        if m := re.match(rb"mkdir (\S+); echo '(.*)' > \1/writer$", line): self.dir = m[1].decode(); self.disk[self.dir] = 0
        return b"", 0

    def console(self):
        yield 1
        play = self.plays.encode(); trial = self.kind == "trial"
        self.say((CRASHES if self.kind == "first" else b"") + b"warden: power-key pid=5 up (READY) without a button\r\n" + (b"" if trial else RECORD + b"board-owner: QEMU ONLY: the firmware is made up, Scenario(" + play + b")\r\n" + ASKED) + FOUND + b"cardfs: the card names no bus mode of 1.8 V (8003)\r\n"
                 + b"warden: cardfs pid=12 up (READY) -> serving /srv/card" + (b"" if trial else b" with board-owner pid=13") + b"\r\njoey: warden resident (keeps no compositor)\r\n")
        yield 36
        self.say(b"Thylacine login: ")
        yield KEY
        self.say(b"password: ")
        yield KEY
        self.say(SHELL)
        while True:
            c = yield KEY
            yield 0.05
            while self.front: yield 0.1
            if self.f.get("deaf") and self.f["deaf"] in c:
                while not (c := (yield KEY)).startswith(b"\x03"): pass
                c = c[1:]
            if c == b"\x01b":
                if self.f.get("opens"): self.f["held"], self.panel = 1, True; yield self.f["opens"]; self.f["held"], self.panel = 0, False; yield 3
                self.panel, self.opened = True, self.now; self.say(b"CONFERRING IMPERIUM\r\n CAP_" + self.right + b"\r\nimperium key: ")
                if self.f.get("ends"): yield 20; self.shut = True
            elif c.startswith(b"imperium-key") and self.now - self.opened > 60: self.panel = False; self.say(b"imperium: timed out (no SAK, or no key entered)\r\n" + SHELL)
            elif c.startswith(b"imperium-key"): self.say(b"Authority conferred to the requesting process.\r\n")
            elif c == b"\r": self.panel = False; self.say(self.kept.replace(b"\n", b"\r\n") + b"imperium: conferred -- "); self.kept = b""; yield self.f.get("shell", 0.02); self.say(b"CAP_" + self.right + b"\r\n" + SHELL)       # in pieces, and others speak between them
            elif c.startswith(b"imperium "): self.right = {b"dac": b"DAC_OVERRIDE", b"power": b"POWER", b"kill": b"KILL"}[c[9:-1]]; self.say(b"asked as pid 44\r\n")
            elif m := re.match(rb"ut \S+/(writer|filler) \S+?( \S+?)?(?: (&))?\r", c):
                self.say(c + b"\n" + (b"[1] 238\r\n" + PROMPT if m[3] else b""))
                if m[1] == b"filler": self.start(self.fill(c.split()[2].decode()))
                else: self.second, self.front = m[2].decode()[1:], not m[3]; self.start(self.write(self.kind not in ("late", *t.STOPS)))
            elif c.startswith(b"board-owner save-often " + self.dir.encode() + b"/often &"): self.say(c + b"\n[2] 239\r\n" + PROMPT); self.start(self.often())
            elif c.startswith(b"echo kill > /proc/7/ctl"): self.say(c + b"\n"); self.start(self.lose(self.f.get("dead", 0.1)))
            elif c == b"fshalt\r":
                self.stop = True
                for x in t.STEPS:
                    if x == t.STEPS[-1]: self.say(CLOSED)
                    self.say(x + b"\r\n")
                self.shut = not self.f.get("stays on"); return
            else:
                *work, mark = re.split(rb"; echo (?=done-)", c[:-1]) if b"echo done-" in c else (c[:-1], b"")
                if c.startswith(b"echo trial-end"): self.say(c + b"\n\x1b[0mtrial-end %d\r\n" % self.status + PROMPT); continue
                told, self.status = self.shell(b"; echo ".join(work))
                if b"/own-" in c and not c.startswith((b"mkdir", b"echo")): yield 3        # a look at what is there
                self.say(b"\x1b[2K" + c + b"\n" + told + (b"\x1b[0m" + mark.split()[0] + b" %d\r\n" % self.status if mark else b"") + PROMPT)


class Qemu:
    """What stands for subprocess.Popen, and the tree's tools/board-boots.py."""
    TimeoutExpired, DEVNULL, STDOUT = subprocess.TimeoutExpired, 0, 0

    def __init__(self, m):
        self.m, self.props, self.words, self.killed = m, {}, [], False
        self.fdt = types.SimpleNamespace(decode=lambda b: ([], 0), encode=lambda t, reserve: b"a tree")
        self.CASES = {"pi4": types.SimpleNamespace(blob=lambda base, generator: b"", tree=0x100, x0=0x100, entry=0x200)}
    def scanned(self): return b""
    def prop(self, t, path, name, value): self.props[f"{path}/{name}"] = value
    def Lines(self, path, until): return types.SimpleNamespace(s=self.m)
    def Debugger(self, path, until): return types.SimpleNamespace(start=lambda x0, entry: self.m.power(self.props.get("chosen/thylacine,owner-scenario", b"none\0").decode()[:-1]))
    def Popen(self, words, **_):
        self.words = words
        if "-D" in words: self.m.reads = pathlib.Path(words[words.index("-D") + 1]); self.m.gives(self.m.f.get("gave", 14_000_128))
        return self
    def kill(self): self.killed = True
    def wait(self, seconds=None):
        if self.killed: return -9
        if self.m.f.get("qemu stays"): raise self.TimeoutExpired("qemu", seconds)
        return self.m.f.get("qemu's end", 0)


def odd(q, kind, at, ramfs):
    """What is wrong with the machine that was asked for."""
    chosen = {k[7:]: v for k, v in q.props.items()}; scenario = {"late": b"late-after=2\0", "panel": b"unsaid-at=%d\0" % at, "panel-stuck": b"still-at=%d\0" % at}.get(kind, b"%s-at=%d\0" % (kind.encode(), at) if kind in TELLS else b"good\0")
    want = {"linux,initrd-start": 0x10000000.to_bytes(4, "big"), "linux,initrd-end": (0x10000000 + ramfs.stat().st_size).to_bytes(4, "big"), "thylacine,qemu-card": b"",
            "bootargs": b"thylacine.smp thylacine.serial-sak=1 thylacine.system-disk=card/2 thylacine.pool-disk=card/3\0", **({} if kind == "trial" else {"thylacine,qemu-owner": b"", "thylacine,owner-scenario": scenario})}
    drives = [w for w in q.words if w.startswith("if=none")]
    if chosen != want: return f"the machine's tree has {chosen}"
    logs = [q.words[i + 1] for i, w in enumerate(q.words) if w == "-trace"]
    if logs != ["sdcard_read_block"] * (kind in ("first", "last")): return f"QEMU logs {logs}"
    if len(drives) != 1 or drives[0].endswith(",snapshot=on") != (kind == "trial") or not q.killed: return f"QEMU: {drives}, ended {q.killed}"


def seen_late(text, kind, m):
    """The start says for how long a server would have to write on to be seen: a second in which it goes wrong, and little more; the bound; and the longest pause between two writes, which the program sees up to a fifth of a second longer."""
    n = float(re.search(r"who writes for (\S+) s behind the loss is seen", text)[1]); least = 1 + {"panel": 1, "panel-stuck": 11}[kind] + max((b - a for a, b in zip(m.touched, m.touched[1:]) if b > m.opened), default=0)
    if not least - 0.06 <= n <= least + 0.46: return f"who writes for {n} s is seen, and it is {least:.2f} s and little more"


def begun(program, kind, faults, disk, chain, given, folder, now):
    """One start through the whole program: its verdict ("ok", or why not), and what it printed."""
    tree = folder / "tree"; card, ramfs, out = folder / "card", folder / "ramfs", folder / f"out-{now:.0f}"
    if not tree.exists():
        (tree / "tools").mkdir(parents=True); (tree / "build/kernel").mkdir(parents=True); ramfs.write_bytes(ARCHIVE); card.touch(); os.utime(card, (now - 9e6,) * 2)
        (folder / "lines").write_text("true\nfalse\ncat /nowhere\n")
    (tree / "tools/board-boots.py").write_text(faults.get("starter", STARTER)); (tree / "build/kernel/thylacine.bin").write_bytes(faults.get("kernel", KERNEL)); ramfs.write_bytes(faults.get("archive", ARCHIVE))
    m = Machine(kind, card, faults, disk, now); q = Qemu(m); told = io.StringIO(); path, argv = sys.path[:], sys.argv
    program.time, program.subprocess, sys.modules["made_up"] = m, q, q; os.environ["TYPED"] = str(folder / "lines"); before = chain.read_text() if chain.exists() else None
    sys.argv = ["boots", *map(str, (tree, ramfs, out, faults.get("card", card), chain)), kind, *([str(given)] if given else [])]
    try:
        with contextlib.redirect_stdout(told): code = program.main()
    except SystemExit as e: code = f"exit: {e}"
    finally: sys.path[:], sys.argv = path, argv
    text = told.getvalue(); last = (text.splitlines() or [""])[-1]; after = chain.read_text() if chain.exists() else None; old, new = json.loads(before or "[]"), json.loads(after or "[]"); n = re.search(rf"^{kind}, (?:[a-z]+(?:-at=(\d+)|-after=2)?), \d+ starts before", text)
    if isinstance(code, str): got = code if new == old + [{"case": kind, "failed": "it was cut off", **SUMS}] * ("cut off" in faults) else f"a start without a verdict left this in the chain: {new[len(old):]}"
    elif last.startswith(f"BOARD-OWNER FAIL {kind} ") and code == 1: got = last[18 + len(kind):] if new == old + [{"case": kind, "failed": last[18 + len(kind):], **SUMS}] else "a FAIL that is not written down"
    elif code != ("deaf" in faults) or last != (f"BOARD-OWNER PASS {kind} kernel {SUMS['kernel']} archive {SUMS['archive']} judge {SUMS['judge']} starter {SUMS['starter']} behind {' '.join('FAILED:' + x['case'] if 'failed' in x else x['case'] for x in old) or 'nothing'}" if kind != "trial" else last) or not n: got = f"a verdict that is none: {code} {last}"
    elif why := odd(q, kind, int(n[1] or 0), ramfs): got = why
    elif kind in t.STOPS and (why := seen_late(text, kind, m)): got = why
    elif new[:-1] != old or "failed" in new[-1] if kind not in ("first", "last", "trial") else new != old: got = "the file of the chain is not the one before and this start"
    else: got = "ok" if kind != "trial" else last
    timed = out / "timed"
    return got, text + (timed.read_text() if timed.exists() else ""), m


SUMS = {"kernel": hashlib.sha256(KERNEL).hexdigest(), "archive": hashlib.sha256(ARCHIVE).hexdigest(), "judge": hashlib.sha256(SOURCE.encode()).hexdigest(), "starter": hashlib.sha256(STARTER.encode()).hexdigest()}
OLD = {"case": "high", "dir": "/home/michael/own-high-1", "second": t.CUT + "/early", "before": 3, "bytes": 40, "need": 20, "last": 30, "needbig": 2, "lastbig": 3, "shell": 40.0, "writes": 60.0, **SUMS}
QUIET = {**OLD, "case": "panel", "second": OLD["dir"] + "/second", "need": 0, "last": 0, "needbig": 0, "lastbig": 0, "until": 121}       # what a start under the panel leaves: nobody said a number


def nums(n, three=False):
    return b"".join(b"%d %d" % (x // 8 + 1, x % 8 + 1) + (b" %d" % (100 + x) if three else b"") + b"\r\n" for x in range(n))


def blocks(n):
    """As nums, and behind each block four seconds of a big file."""
    return b"".join(b"%d %d %d\r\n" % (x // 8 + 1, x % 8 + 1, 102 + x + x // 8 * 3) for x in range(n))


HEAD = b"nobody has written to early\r\n1 1\r\n1 2\r\n1 3\r\n"      # what was in the file before that start wrote


def kept(lines=31, second=31, big=3, **more):
    """What the start before left, whole; and another one that left nothing but empty files."""
    return {OLD["dir"]: big, OLD["dir"] + "/lines": nums(lines, True), OLD["second"]: HEAD + nums(second), QUIET["second"]: nums(second), "/home/michael/own-2/lines": b"", **more}


def swap(x, y): return {"say": lambda b: b.replace(x, y)}
def logged(x, y): return {"log": lambda b: b.replace(x, y)}
def other(b): return b.replace(b"12 ", b"99 ")


class later:
    """The first answers as they are, and each one behind them changed. Each start of a machine counts from the beginning."""
    def __init__(self, change, first=1): self.change, self.first, self.asked = change, first, 0
    def fresh(self): return later(self.change, self.first)
    def __call__(self, x): self.asked += 1; return x if self.asked <= self.first else self.change(x)


L = "/lines"
# name, case, faults, what it has to say. `after`: the start before; `N`: so many good answers.
CASES = [
    ("late", "late", {}, "ok"), ("high", "high", {}, "ok"), ("silent", "silent", {}, "ok"), ("stuck", "stuck", {}, "ok"), ("killed", "killed", {}, "ok"), ("panel", "panel", {}, "ok"), ("panel-stuck", "panel-stuck", {}, "ok"),
    ("first", "first", {}, "ok"), ("last", "last", {"files": kept()}, "ok"), ("last behind a panel", "last", {"files": kept(), "after": QUIET}, "ok"),
    ("trial", "trial", {}, "BOARD-OWNER DONE trial: 3 lines, 1 with another status than 0, 0 without an end"),
    ("a line that never ends", "trial", {"deaf": b"false"}, "BOARD-OWNER DONE trial: 3 lines, 1 with another status than 0, 1 without an end"),
    # the arguments and the chain
    ("no such case", "refused", {}, "exit: One start of QEMU's Raspberry Pi 4"),
    ("no AT", "high", {"AT": None}, "exit: no start before, so AT has to be given"),
    ("nothing before", "last", {"files": kept(), "after": []}, "exit: no start before in "), ("nothing before but a start that failed", "last", {"files": kept(), "after": {"case": "high", "failed": "why", **SUMS}}, "exit: no start before in "),
    ("a clock that is set", "stuck", {"set by": 1}, "this host's clock was set meanwhile"), ("a clock that is a little off", "stuck", {"set by": 0.1}, "ok"),
    ("a card that is no file", "high", {"card": "/dev/null"}, "exit: /dev/null is no file"),
    ("another kernel", "last", {"files": kept(), "kernel": b"another"}, "exit: another kernel, archive, judge or starter in ['high']"),
    ("another archive", "last", {"files": kept(), "archive": b"another"}, "exit: another kernel, archive, judge or starter in ['high']"),
    ("another starter", "last", {"files": kept(), "starter": STARTER + "\n"}, "exit: another kernel, archive, judge or starter in ['high']"),
    ("another judge", "last", {"files": kept(), "after": {**OLD, "judge": "0" * 64}}, "exit: another kernel, archive, judge or starter in ['high']"),
    ("a start that failed is not looked at", "last", {"files": kept(), "after": [OLD, {"case": "panel", "failed": "why", **SUMS}]}, "ok"),
    ("nothing but a start that failed", "high", {"AT": None, "after": [{"case": "high", "failed": "why", **SUMS}]}, "exit: no start before, so AT has to be given"),
    ("QEMU stays", "last", {"files": kept(), "qemu stays": 1}, "the console is closed, and QEMU has not ended"),
    ("QEMU ends in another way", "last", {"files": kept(), "qemu's end": 1}, "QEMU ended with 1"),
    # late
    ("nothing gets to the card under the panel", "late", {"no saves": 1}, "nothing was lost, and the card was not written for"),
    ("the writer held under the panel", "late", {"held": 1}, "the writer stood still under the panel"),
    ("held while the panel comes, and not under it", "late", {"opens": 20}, "the kernel's log was not full"),
    ("a writer that stopped by itself, late", "late", {"stops": 12}, "the writer stood still under the panel"),
    ("no answer was late", "late", swap(b"took 2", b"took 1"), "no answer was late: ["),
    ("an owner that never says it", "late", logged(b"the firmware took", b"QEMU ONLY: the firmware is made up"), "no answer was late: []"),
    ("answers that take as long as ever", "late", {"longer": 0}, "the owner had nothing to say while the panel was open"),
    ("who vouches says it", "late", {"aloud": 1}, "Both disks are unavailable"),
    ("who vouches says it, into a log with room", "late", {"aloud": 1, "fill": 50}, "the kernel's log was not full for 15 s under the panel"),
    ("a log that never gets full", "late", {"room": 1 << 20}, "the kernel's log was not full for 15 s under the panel"),
    ("a log that is full at the end alone", "late", {"fills": 20}, "the kernel's log was not full for 15 s under the panel"),
    ("a log that nobody filled", "late", {"fills": 80}, "ended with 1"),
    ("the owner speaks through the panel", "late", {"room": 0, "say": lambda b: b + TOOK % 2300 if b"imperium key: " in b else b}, "the owner's word came through the open panel"),
    ("stopped under the panel", "late", swap(b"CONFERRING", GONE + b"CONFERRING"), "warden: lost cardfs pid=12"),
    ("the sentence under the panel", "late", swap(b"Authority", WORDS + b"Authority"), "Both disks are unavailable"),
    ("another server behind the panel", "late", {"ps": later(other)}, "the Warden named [12, 13], and /ctl/procs has [99, 13"),
    ("another notice behind the panel", "late", {"ps": later(lambda b: b.replace(b"17 ", b"18 "))}, "behind it [12, 13, 18]"),
    ("its owner ended under the panel", "late", swap(b"CONFERRING", ENDED % (b"child", 13) + b"CONFERRING"), "warden: child pid=13 exited"),
    ("a driver ended under the panel", "late", swap(b"CONFERRING", ENDED % (b"power-key", 5) + b"CONFERRING"), "warden: power-key pid=5 exited"),
    ("a clock that jumps under the panel", "late", {"date": later(lambda x: x + 20, 6)}, "s are sure: the clocks"),
    ("a clock that jumps", "high", {"date": later(lambda x: x + 2, 3)}, "the guest's clock does not go as ours does"),
    ("a card that is written every 14 s under the panel", "late", {"saves": 14}, "nothing was lost, and the card was not written for"),
    ("a writer that hardly began", "late", {"stops": 5}, "the writer has written 5 lines"),
    ("a reason under the panel", "late", swap(b"CONFERRING", WHY["stuck"] + b"CONFERRING"), "warden: slot watch ended"),
    ("another server than the Warden named, late", "late", {"ps": other}, "the Warden named [12, 13], and /ctl/procs has [99, 13"),
    # the loss
    ("the owner refuses at its start", "high", swap(b"warden: cardfs pid=12 up", b"board-owner: SD signalling or card reset state unverified. Card boot disabled.\r\nwarden: cardfs pid=12 up"), "board-owner: SD signalling"),
    ("a user without the right", "high", swap(b"CONFERRING IMPERIUM", b"nothing pending -- press Enter"), "no imperium for this user"),
    ("another scenario", "high", swap(b"High", b"Refused"), "the owner plays"), ("behind so many answers", "high", swap(b"At(", b"After("), "the owner plays"),
    ("a guest's clock that is behind", "high", {"slow clock": 7}, "ok"), ("a guest's clock that is behind, panel", "panel", {"slow clock": 7}, "ok"),
    ("a guest that goes wrong too late", "high", {"late by": 1.9}, "and by the guest's clock from"), ("a guest that goes wrong too early", "high", {"late by": -0.9}, "and by the guest's clock from"),
    ("a guest's clock that is behind, and it goes wrong too early", "high", {"slow clock": 7, "late by": -5}, "and by the guest's clock from"),
    ("a server that is still there", "high", {"ps": later(lambda b: b + b"12    7    cardfs    ALIVE    3    172\r\n")}, "cardfs is alive 1 times in /ctl/procs"),
    ("another server", "killed", {"ps": later(lambda b: b + b"99    1    cardfs    ALIVE    3    172\r\n")}, "cardfs is alive 1 times in /ctl/procs"),
    ("an owner that is still there", "panel", {"ps": later(lambda b: b + b"13    7    board-owner    ALIVE    3    172\r\n")}, "board-owner is alive 1 times in /ctl/procs"),
    ("a Warden that is still there", "killed", {"ps": later(lambda b: b + b"7    1    warden    ALIVE    3    172\r\n")}, "warden is alive 1 times in /ctl/procs"),
    ("a Warden that is gone, too", "stuck", {"ps": later(lambda b: b.replace(b"warden    ALIVE", b"warden    ZOMBIE"))}, "warden is alive 0 times in /ctl/procs"),
    *((f"a server that is started again {n} s later, and says nothing, {k}", k, {"again": n}, "cardfs is alive 1 times in /ctl/procs") for k, n in (("stuck", 1), ("high", 5), ("panel", 9), ("killed", 15))),
    ("a server that takes two seconds to end", "killed", {"lingers": 2}, "ok"), ("a server that takes six seconds to end", "killed", {"lingers": 6}, "cardfs is alive 1 times in /ctl/procs"),
    ("a notice that has said it and ends", "high", swap(WORDS, WORDS + b"joey: DAEMON EXITED: card-notice pid=17 status=0\r\n"), "ok"), ("a notice that ends badly", "high", swap(WORDS, WORDS + b"joey: DAEMON EXITED: card-notice pid=17 status=1\r\n"), "card-notice pid=17 status=1"),
    ("a list that has nobody", "killed", {"ps": later(lambda b: b"")}, "joey is alive 0 times in /ctl/procs"),
    ("a server that is started again", "high", swap(GONE, GONE + b"warden: cardfs pid=99 up (READY) -> serving /srv/card with board-owner pid=98\r\n"), "warden: cardfs pid=99 up"),
    ("a server that is started again, panel", "panel", swap(GONE, GONE + b"warden: cardfs pid=99 up (READY) -> serving /srv/card with board-owner pid=98\r\n"), "warden: cardfs pid=99 up"),
    ("a server that is started again later", "stuck", {"later": b"warden: cardfs pid=99 up (READY) -> serving /srv/card with board-owner pid=98\r\n"}, "warden: cardfs pid=99 up"),
    ("a Warden that crashes behind the loss", "stuck", swap(GONE, GONE + b"joey: DAEMON EXITED: warden pid=7 signal=11\r\n"), "warden pid=7 signal=11"),
    ("a server that says that it was not clean", "silent", swap(GONE, GONE + b"cardfs: NOT CLEAN: 3 requests\r\n"), "cardfs: NOT CLEAN"),
    ("a writer that ends at the system's file", "high", {"error": b"ut: >> /var/lib/power-cut/early: open failed: I/O error\r\n"}, "ok"),
    ("a writer that ends in the middle of a big file", "high", {"error": b"cat: write error: I/O error\r\n"}, "ok"),
    *((f"a writer whose {w.decode()} cannot write", "high", {"error": w + b": write error\r\n"}, "ok") for w in (b"seq", b"echo")),
    ("an I/O error of something else", "high", {"error": b"ut: >> /home/michael/.history: open failed: I/O error\r\n"}, "the writer did not end by an I/O error"),
    ("a writer that was dead", "panel", {"no error": 1}, "the writer did not end by an I/O error"), ("a writer that was dead, high", "high", {"no error": 1, "say": lambda b: b}, "the writer did not end by an I/O error"),
    ("joey behind a prompt", "killed", swap(KILLED, PROMPT + KILLED), "ok"),
    ("silence", "high", swap(WORDS, b""), "no the sentence"),
    ("twice", "high", swap(WORDS, WORDS * 2), "stands there 2 times"),
    ("not on a line of its own", "stuck", swap(WORDS, b"$ " + WORDS[2:]), "no the sentence"),
    ("the Warden says nothing", "stuck", swap(GONE, b""), "the Warden's line of the loss is []"),
    ("twice lost", "stuck", swap(GONE, GONE * 2), "the Warden's line of the loss is ["),
    ("another server", "silent", swap(b"cardfs pid=12 code", b"cardfs pid=13 code"), "the Warden's line of the loss is"),
    ("ended in another way", "stuck", swap(b"code=Some(73) signal=None", b"code=None signal=Some(9)"), "the Warden's line of the loss is"),
    ("the Warden's lines before the sentence", "high", {"notice": 0.5}, "ok"),
    ("its owner ended first", "high", swap(GONE, ENDED % (b"child", 13) + GONE), "ok"),
    ("another child ended", "high", swap(GONE, ENDED % (b"child", 5) + GONE), "the Warden names children that ended"),
    ("a child with a name ended", "high", swap(GONE, ENDED % (b"power-key", 5) + GONE), "the Warden names children that ended"),
    ("no reason, high", "high", swap(WHY["high"], b""), "ok"),
    ("another reason, silent", "silent", swap(WHY["silent"], STDOUT.replace(b"exited): owner closed stdout before SAME", b"reaped): owner closed stdout")), "ok"),
    ("no reason, stuck", "stuck", swap(WHY["stuck"], b""), "why the Warden's look at the slot ended: []"),
    ("a reason behind the loss", "stuck", {"say": lambda b: b"" if b == WHY["stuck"] else b.replace(GONE, GONE + WHY["stuck"])}, "the Warden gave its reason behind the loss"),
    ("two reasons", "stuck", swap(WHY["stuck"], WHY["stuck"] * 2), "why the Warden's look at the slot ended"),
    ("a reason in the middle of a line", "stuck", swap(WHY["stuck"], WHY["stuck"] + b"w 9 9 " + WHY["stuck"]), "why the Warden's look at the slot ended"),
    ("another reason, stuck", "stuck", swap(b"board deadline expired", b"owner closed stdout"), "why the Warden's look at the slot ended"),
    ("a deadline, high", "high", swap(b"owner closed stdout before SAME", b"board deadline expired"), "why the Warden's look at the slot ended"),
    ("a deadline, panel", "panel", swap(b"owner closed stdout", b"board deadline expired"), "why the Warden's look at the slot ended"),
    ("an owner that is lost", "high", swap(b"13 exited)", b"13 failed or untracked)"), "why the Warden's look at the slot ended"),
    ("the reason of another owner", "stuck", swap(b"pid=13 stop", b"pid=5 stop"), "why the Warden's look at the slot ended"),
    ("a dead Warden's reason", "killed", swap(WORDS, WHY["stuck"] + WORDS), "why the Warden's look at the slot ended"),
    ("the owner says nothing", "high", swap(SLOT, b""), "the owner said 0 times"),
    ("the owner says nothing, silent", "silent", swap(SLOT, b""), "the owner said 0 times"),
    ("an owner that stands still, and has its say", "stuck", swap(GONE, SLOT + GONE), "the owner said 1 times"),
    ("a dead Warden's owner has its say", "killed", swap(WORDS, SLOT + WORDS), "the owner said 1 times"),
    ("nobody says that it goes wrong", "stuck", swap(STILL, b""), "the made-up firmware says that []"),
    ("it goes wrong in another way", "high", swap(TELLS["high"], STILL), "the made-up firmware says that ['it stands still']"),
    ("it goes wrong twice", "silent", swap(TELLS["silent"], TELLS["silent"] * 2), "the made-up firmware says that ['no answer comes', 'no answer comes']"),
    ("it says so under the panel", "panel", swap(GONE, TELLS["high"] + GONE), "the made-up firmware says that ['the slot is switched']"),
    ("it goes wrong and the Warden is dead", "killed", swap(WORDS, STILL + WORDS), "the made-up firmware says that ['it stands still']"),
    ("an owner that sees it late", "high", {"unnoticed": 30}, "s behind the cause, and 1 s are at once"),
    ("an owner that sees the silence late", "silent", {"unnoticed": 3}, "s behind the cause, and 5 s are at once"),
    ("a Warden that ends beside the loss", "high", swap(GONE, GONE + KILLED), "joey's line of the Warden's end is"),
    # at once
    ("a sentence that comes late", "high", {"notice": 3}, "the sentence came 3.1 s behind the cause, and 1 s are at once"),
    ("a sentence that comes late, silent", "silent", {"notice": 3}, "the sentence came 6.1 s behind the cause, and 5 s are at once"),
    ("a sentence that comes late, stuck", "stuck", {"notice": 5}, "s behind the cause, and 11 s are at once"),
    ("a sentence that comes late, killed", "killed", {"notice": 3}, "the sentence came 3.0 s behind the cause, and 2 s are at once"),
    ("a server that goes on, killed", "killed", {"last write": 2.6, "notice": 1.9}, "the card was written 0.7 s behind the sentence"),
    ("a write behind the cause, stuck", "stuck", {"last write": 3.5, "notice": 2.5}, "s behind the sentence"),
    ("a server that goes on for long, killed", "killed", {"dead": 2.4}, " s behind the order"),
    ("a stop that takes long, stuck", "stuck", {"goes on": 6}, "s behind the cause, and 11 s are at once"),
    ("a write behind it", "high", {"last write": 5}, "s behind the sentence"),
    ("a write a little behind it", "silent", {"last write": 0.5}, "s behind the sentence"),
    ("a card that nobody writes", "high", {"dry": 1}, "nobody has written to the card in the last"),
    ("nothing gets to the card under the panel, panel", "panel", {"no saves": 1}, "under the panel the card was not written for"),
    ("a card that is written too seldom", "high", {"saves": 35}, "nobody has written to the card in the last"),
    ("a card that nobody writes, panel", "panel", {"dry": 1}, "under the panel the card was not written for"),
    ("extinct behind it", "stuck", swap(WORDS, WORDS + b"EXTINCTION: z\r\n"), "EXTINCTION: z"),
    ("the machine ends", "stuck", {"dies": 1}, "the machine ended before"), ("the machine ends later", "stuck", {"dies": 12}, "the machine ended behind the sentence"),
    ("extinct behind it, and the machine ends", "stuck", {"later": b"EXTINCTION: z\r\n", "dies": 1}, "EXTINCTION: z (behind the sentence)"),
    ("too early", "high", {"AT": 56}, "too early"),
    ("a writer that stopped by itself", "stuck", {"stops": 20}, "the writer did not end by an I/O error"),
    ("a writer that nobody hears any more", "stuck", {"mute": 30}, "it had stopped by itself"),
    ("a number that is missing", "stuck", {"skips": 9}, "not one behind the other"),
    ("a dead Warden speaks", "killed", swap(WORDS, GONE + WORDS), "a Warden that is dead said"),
    ("joey says nothing", "killed", swap(KILLED, b""), "joey's line of the Warden's end is [], and it was 7"),
    ("joey names another", "killed", swap(b"warden pid=7 ", b"warden pid=8 "), "8)], and it was 7"),
    ("lost before the kill", "killed", swap(b"w 2 1\r\n", b"w 2 1\r\n" + GONE), "until restart (before the kill)"),
    ("another server than the Warden named, high", "high", {"ps": other}, "the Warden named [12, 13], and /ctl/procs has [99, 13"),
    ("another server than the Warden named, killed", "killed", {"ps": other}, "the Warden named [12, 13], and /ctl/procs has [99, 13"),
    ("nobody holds the news", "high", {"ps": lambda b: b.replace(b"card-notice    ALIVE", b"card-notice    ZOMBIE")}, "card-notice is alive 0 times in /ctl/procs"),
    # under the panel
    ("a Warden that speaks before it stops", "panel", {"speaks first": 1}, "s behind the loss, while the panel was open"),
    ("a Warden that speaks before it stops, and gives up", "panel", {"speaks first": 1, "gives up": 8}, "s behind the loss, while the panel was open"),
    *((f"a Warden that speaks, and stops the server {n} s later, {by}", "panel", {"speaks first": 1, "gives up": n, "late by": by}, "s behind the loss, while the panel was open") for n in (3, 5) for by in (0.05, 0.5, 0.95)),
    ("a card that is written too seldom under the panel", "panel", {"often": 7}, "under the panel the card was not written for"),
    ("a card that is quiet a little before the loss", "panel", {"saves": 999, "ticks": 140}, "under the panel the card was not written for"),
    ("a card that is written every 11 s under the panel", "panel-stuck", {"saves": 11}, "under the panel the card was not written for"),
    *((f"lost {by} s into the second, {k}", k, {"late by": by}, "ok") for k in ("panel", "panel-stuck") for by in (0.05, 0.5, 0.95)),
    ("a Warden that speaks before it stops at its deadline", "panel-stuck", {"speaks first": 1}, "s behind the loss, while the panel was open"),
    ("a Warden that speaks before it stops, and a dead writer", "panel", {"speaks first": 1, "stops": 118}, "the writer did not end by an I/O error"),
    ("a Warden that speaks into a log with room", "panel", {"speaks first": 1, "fill": 50}, "the kernel's log was not full under the panel"),
    ("a log that was nearly full", "panel", {"fill": 340}, "the kernel's log was not full under the panel: 8160 bytes"),
    ("filled before the panel", "panel", {"fills": 0}, "the kernel's log was not full under the panel: 0 bytes"),
    ("filled behind the loss", "panel", {"fills": 34}, "the kernel's log was not full under the panel: 0 bytes"),
    ("a card on one wire", "last", {"files": kept(), **swap(CLOSED, CLOSED.replace(b"over 4", b"over 1"))}, "the last word of the card's server"),
    # the contract of a pool that is written: with an archive from before it, whole or in one word, nothing else goes wrong
    ("a pool of the contract before", "high", {"say": lambda b: b.replace(b"pool-record=3", b"record=3").replace(HIGHEST, b"").replace(b"at 50000 kHz", b"at 35000 kHz")}, "what the Warden asks its owner for, before the server is ready: ['warden: board-owner record=3 no hardware, DMA or driver rights']"),
    ("the Warden asks for a reader's record", "last", {"files": kept(), **swap(b"pool-record=3", b"record=3")}, "what the Warden asks its owner for, before the server is ready: ['warden: board-owner record=3 no hardware, DMA or driver rights']"),
    ("the Warden asks with more", "stuck", swap(b"DMA or driver rights", b"DMA"), "what the Warden asks its owner for, before the server is ready: ['warden: board-owner pool-record=3 no hardware, DMA']"),
    ("the Warden asks for both", "silent", swap(RECORD, RECORD.replace(b"pool-record=3", b"record=3") + RECORD), "what the Warden asks its owner for, before the server is ready: ['warden: board-owner record=3 no hardware, DMA or driver rights', "),
    ("the firmware is asked four things", "late", swap(HIGHEST, b""), "the firmware's highest rate, before the server is ready: []"),
    ("the firmware is asked for its highest rate when the server is up", "killed", {"say": lambda b: b.replace(HIGHEST, b"").replace(b"joey: warden resident", HIGHEST + b"joey: warden resident")}, "the firmware's highest rate, before the server is ready: []"),
    ("the firmware names another highest rate", "last", {"files": kept(), **swap(b"1dcd6500", b"2faf0800")}, "its supported maximum: 00030004 answered 80000008: 0000000c 2faf0800"),
    ("the firmware names another highest rate later", "high", logged(b"1dcd6500", b"2faf0800"), "its supported maximum: 00030004 answered 80000008: 0000000c 2faf0800"),
    ("the firmware's highest rate is no answer", "panel", swap(HIGHEST, HIGHEST.replace(b"80000008", b"00000008")), "its supported maximum: 00030004 answered 00000008"),
    ("the card has the clock of the contract before", "first", swap(FOUND, FOUND.replace(b"50000", b"35000")), "the card and its clock, before the server is ready: ['cardfs: a card of 4096 MiB at 35000 kHz at most over 4 line(s)']"),
    ("the card has the clock of the contract before, and then the good one", "last", {"files": kept(), **swap(FOUND, FOUND.replace(b"50000", b"35000") + FOUND)}, "the card and its clock, before the server is ready: ['cardfs: a card of 4096 MiB at 35000 kHz at most over 4 line(s)', 'cardfs: a card of 4096 MiB at 50000 kHz"),
    ("the highest rate is told twice", "killed", swap(HIGHEST, HIGHEST * 2), "the firmware's highest rate, before the server is ready: ['board-owner"),
    ("the card is on one wire from the start", "silent", swap(FOUND, FOUND.replace(b"over 4", b"over 1")), "the card and its clock, before the server is ready: ['cardfs: a card of 4096 MiB at 50000 kHz at most over 1 line(s)']"),
    ("the card was started twice", "panel-stuck", swap(FOUND, FOUND * 2), "the card and its clock, before the server is ready: ['cardfs"),
    ("the card has its clock before the firmware was asked", "high", {"say": lambda b: b.replace(FOUND, b"").replace(RECORD, RECORD + FOUND)}, "they do not stand in this order"),
    ("the card had the clock of the contract before at the end", "last", {"files": kept(), **swap(CLOSED, CLOSED.replace(b"50000", b"35000"))}, "the last word of the card's server"),
    ("a slot whose last word comes too early", "last", {"files": kept(), "say": lambda b: b"" if b == CLOSED else b.replace(t.STEPS[0], b"\r\n" + CLOSED + t.STEPS[0])}, "the last word of the card's server"),
    ("a slot whose last word comes too late", "last", {"files": kept(), "say": lambda b: b"" if b == CLOSED else b.replace(t.STEPS[6], t.STEPS[6] + b"\r\n" + CLOSED)}, "the last word of the card's server"),
    ("a step that is missing", "last", {"files": kept(), **swap(t.STEPS[2], b"shutdown: x")}, "the machine ended before shutdown: every session has ended"),
    ("nobody keeps the shutdown", "last", {"files": kept(), **swap(b"warden: power-key pid=5 up (READY) without a button\r\n", b"")}, "no the keeper of a shutdown"),
    ("no server at the start", "last", {"files": kept(), **swap(b"warden: cardfs pid=12 up", b"x")}, "no the card's server"), ("a Warden that does not stay", "last", {"files": kept(), **swap(b"joey: warden resident", b"x")}, "no a Warden that stays"),
    ("another server than the Warden named, panel", "panel", {"ps": other}, "the Warden named [12, 13], and /ctl/procs has [99, 13"),
    ("nobody holds the news at the end", "last", {"files": kept(), "ps": lambda b: b.replace(b"card-notice    ALIVE", b"card-notice    ZOMBIE")}, "card-notice is alive 0 times in /ctl/procs"),
    ("a writer that stands still for a while under the panel", "late", {"stalls": 60}, "the writer stood still under the panel"),
    ("a writer that gets slow under the panel", "late", {"slower": 7}, "the writer stood still under the panel"),
    ("nobody says why, panel-stuck", "panel-stuck", swap(WHY["panel-stuck"], b""), "why the Warden's look at the slot ended: []"),
    ("a late sentence behind the panel, panel-stuck", "panel-stuck", {"notice": 26}, "s behind the cause, and 5 s are at once"),
    *((f"in the middle of imperium's line, {k}", k, {"shell": 0.3, **f}, "ok") for k, f in (("panel", {}), ("panel-stuck", {}), ("panel", {"owner speaks": 1}), ("panel", {"error": b"cat: write error: I/O error\r\n"}))),
    ("a reason behind a prompt", "panel-stuck", swap(WHY["panel-stuck"], PROMPT + WHY["panel-stuck"]), "ok"),
    ("behind the shell's prompt", "panel", {"shell": 0, "fill": 341, "notice": 12.5}, "ok"),
    ("an owner that has its say", "panel", {"owner speaks": 1}, "ok"),
    ("an owner that has its say behind the shell's prompt", "panel", {"shell": 0, "owner speaks": 1, "fill": 341}, "ok"),
    ("an owner that has its say twice", "panel", {"owner speaks": 1, "log": lambda b: b * 2 if b == SLOT else b}, "the owner said 2 times"),
    ("nobody says why, panel", "panel", swap(WHY["panel"], b""), "the owner said 0 times"),
    ("a stop that takes a while, panel", "panel", {"goes on": 7}, "s behind the loss, while the panel was open"),
    ("a stop that takes a while, panel-stuck", "panel-stuck", {"goes on": 9}, "s behind the loss, while the panel was open"),
    ("a write a little behind the loss, panel", "panel", {"last write": 1}, "ok"),
    ("a write behind the loss, panel", "panel", {"last write": 5}, "s behind the loss, while the panel was open"),
    ("a write behind the key", "panel", {"last write": 16}, "s behind the sentence"),
    ("lost before the panel", "panel", {"late by": -40}, "Both disks are unavailable"),
    ("no loss under the panel", "panel", {"late by": 60}, "no the sentence"),
    ("too early, panel", "panel", {"AT": 90}, "too early: the slot is lost"),
    ("no sentence behind the panel", "panel", swap(WORDS, b""), "no the sentence"),
    ("a late sentence behind the panel", "panel", {"notice": 20}, "s behind the cause, and 5 s are at once"),
    ("the machine ends under the panel", "panel", {"ends": 1}, "the machine ended under the panel"),
    # what was there
    ("lines are missing", "last", {"files": kept(lines=19)}, "19 lines, and number 20"),
    ("the system's lines are missing", "last", {"files": kept(second=3)}, "3 lines, and number 20"),
    ("one more is fine", "last", {"files": kept(second=30)}, "ok"),
    ("one behind the last that was said", "last", {"files": kept(lines=31)}, "ok"),
    ("more than were written", "last", {"files": kept(lines=32)}, "32 lines, and the last"),
    ("a hole", "last", {"files": {**kept(), OLD["second"]: HEAD + nums(9) + nums(30)[70:]}}, "not one behind the other"),
    ("a wrong number that counts the same", "last", {"files": {**kept(), OLD["dir"] + L: nums(31, True).replace(b"\n2 1 ", b"\n1 9 ")}}, "1 9 is no number of the writer's"),
    ("a wrong number, the system's file", "last", {"files": {**kept(), OLD["second"]: HEAD + nums(31).replace(b"2 1\r", b"1 9\r")}}, "1 9 is no number of the writer's"),
    ("a number of no block", "last", {"files": {**kept(), OLD["second"]: HEAD + b"0 8\r\n" + nums(31)}}, "0 8 is no number of the writer's"),
    ("a wrong number that is said", "stuck", swap(b"w 2 1\r\n", b"w 1 9\r\n"), "1 9 is no number of the writer's"),
    ("a line of something else", "last", {"files": {**kept(), OLD["second"]: HEAD + nums(31).replace(b"2 1\r", b"NUL\0\r\n2 1\r")}}, "early: 5 bytes more than its lines have"),
    ("what was there before is gone", "last", {"files": {**kept(), OLD["second"]: HEAD[29:] + nums(31)}}, "early: -28 bytes more than its lines have"),
    ("no size", "last", {"files": kept(), "size": lambda n: -1}, "no size of"),
    ("one byte more", "last", {"files": kept(), "size": lambda n: n + 1}, "/lines: 1 bytes more than its lines have"),
    ("a torn line", "last", {"files": {**kept(), OLD["dir"] + L: nums(30, True) + b"4 7 17\0\0\r\n"}}, "a line that is none"),
    ("a clock that goes back", "last", {"files": {**kept(), OLD["dir"] + L: nums(31, True).replace(b" 110\r", b" 90\r")}}, "the writer's clock went back"),
    ("a broken big file", "last", {"files": kept(big=1)}, "whole are [1] of 1 to 2"),
    ("a file that is gone", "last", {"files": {}}, "ended with 1"),
    ("the second of two starts lost something", "last", {"files": kept(lines=19), "after": [{**OLD, "dir": "/home/michael/own-2", "second": "/home/michael/own-2/lines", "need": 0, "last": 0, "needbig": 0}, OLD]}, "19 lines, and number 20"),
    ("the first of two starts lost something", "last", {"files": kept(lines=19), "after": [OLD, {**OLD, "dir": "/home/michael/own-2", "second": "/home/michael/own-2/lines", "need": 0, "last": 0, "needbig": 0}]}, "19 lines, and number 20"),
    ("lines are missing behind a panel", "last", {"files": kept(lines=20), "after": QUIET}, "the last of 20 lines is of [119], the next one came 1 s later at the most, and all before 121 have to be there"),
    ("the last line there is the last of its block", "last", {"files": {**kept(), OLD["dir"] + L: blocks(16), QUIET["second"]: nums(16)}, "after": QUIET}, "ok"),
    ("the last line there is in the middle of a block", "last", {"files": {**kept(), OLD["dir"] + L: blocks(15), QUIET["second"]: nums(15)}, "after": QUIET}, "the last of 15 lines is of [119]"),
    ("no more than has to be there", "last", {"files": kept(lines=21), "after": QUIET}, "ok"),
    ("nothing is there behind a panel", "last", {"files": kept(lines=0), "after": QUIET}, "the last of 0 lines is of []"),
    ("the other file is shorter behind a panel", "last", {"files": kept(second=19), "after": QUIET}, "19 lines, and number 21"),
    ("a big file is missing behind a panel", "last", {"files": kept(big=1), "after": QUIET}, "whole are [1] of 1 to 2"),
    # the shutdown
    ("no save", "last", {"files": kept(), **swap(t.STEPS[4], b"shutdown: x")}, "the machine ended before shutdown: everything is saved"),
    ("a slot that did badly", "last", {"files": kept(), **swap(b"no request had to be repeated", b"NOT CLEAN")}, "the last word of the card's server"),
    ("a slot whose last word comes twice", "last", {"files": kept(), "say": lambda b: b * 2 if b.startswith(b"cardfs: the pool's") else b}, "the last word of the card's server"),
    ("a short read", "last", {"files": kept(), **swap(b"  40000000", b"  39999999")}, "a long read"),
    ("a server that grows with what it serves", "last", {"files": kept(), "ps": later(lambda b: b.replace(b"    172", b"    182"))}, "had 172 pages before it and has 182 behind it"),
    ("another server behind the long read", "last", {"files": kept(), "ps": later(other)}, "the Warden named [12] as the card's server, and /ctl/procs has [99]"),
    ("another server before the long read", "last", {"files": kept(), "ps": other}, "the Warden named [12] as the card's server, and /ctl/procs has [99]"),
    ("no server behind the long read", "last", {"files": kept(), "ps": later(lambda b: b.replace(b"cardfs", b"gone__"))}, "and /ctl/procs has []"),
    ("two servers behind the long read", "last", {"files": kept(), "ps": later(lambda b: b + b"99   7    cardfs    ALIVE    3    172\r\n")}, "and /ctl/procs has [12, 99]"),
    ("another server at the end", "last", {"files": kept(), "ps": later(other, 2)}, "the Warden named [12, 13], and /ctl/procs has [99, 13"),
    ("another owner at the end", "last", {"files": kept(), "ps": later(lambda b: b.replace(b"13 ", b"98 "), 2)}, "the Warden named [12, 13], and /ctl/procs has [12, 98"),
    ("a long read out of memory", "last", {"files": kept(), "gives": 20_480}, "of 40000000 bytes the card gave 20480, so"),
    ("a long read of which the card gives nearly all", "last", {"files": kept(), "gives": 39_999_488}, "the card gave 39999488, so"),
    ("a long read out of memory behind a start that read much", "first", {"gives": 0, "gave": 60_000_256}, "the card gave 0, so"),
    ("a login at the end", "last", {"files": kept(), **swap(t.STEPS[6], t.STEPS[6] + b"\r\nThylacine login: ")}, "a login was offered"),
    ("lost while it switches off", "last", {"files": kept(), **swap(t.STEPS[6], t.STEPS[6] + b"\r\n" + GONE)}, "until restart (while it switched off)"),
    ("it stays on", "last", {"files": kept(), "stays on": 1}, "is on a minute later"),
]
# What the machine says when it is not well, word for word as its programs have it. Each is a FAIL, whenever it comes.
WRONG = [b"EXTINCTION: a word of the kernel's", b"power: the firmware refused", b"joey: card-notice did not start: the console will not say it when the card's disks go", b"joey: DAEMON EXITED: warden pid=7 signal=9",
         b"warden: card boot refused: no card", b"warden: card boot requires a live shutdown keeper", b"warden: required cardfs failed before readiness; cannot boot", b"warden: shutdown keeper disappeared during card startup",
         b"warden: cannot track cardfs pid=12. Both disks", b"warden: cardfs pid=12 ended normally (code 0). Both disks closed until restart", b"warden: owner rehearsal needs a shutdown keeper", b"warden: power-key gave up after 3 restart(s) -- device unavailable (soft)",
         b"board-owner: the slot is not what it was, so the card's server has to end", b"board-owner: QEMU ONLY: it stands still from now on", b"board-owner: the firmware refuses the question with 0x80000001", b"board-owner: QEMU ONLY, and it has a grant: this is a board, or a wrong Warden"]
CASES += [(f"said under the panel: {w.decode()}", "late", swap(b"CONFERRING", w + b"\r\nCONFERRING"), w.decode()) for w in WRONG]
CASES += [(f"said behind the sentence: {w.decode()}", "high", swap(WORDS, WORDS + w + b"\r\n"), w.decode()) for w in WRONG[:3]]
WHOLE = ["late", "high", "panel", "silent", "stuck", "panel-stuck", "killed"]
# name, the starts one behind the other, what the last of them has to say; the others are "ok". `forgets`: so many of the last lines were not on the card yet.
CHAINS = [
    ("a whole chain", [(k, {}) for k in WHOLE] + [("last", {})], "ok"),
    ("a chain with a guest's clock that is behind", [(k, {"slow clock": 3}) for k in ("late", "high", "panel", "stuck")] + [("last", {})], "ok"),
    *((f"what was said {n * 0.8:.0f} s before is {'not ' * (n > 12)}there, {k}", [(k, {"forgets": n}), ("last", {})], "lines, and number" if n > 12 else "ok") for k in ("high", "silent", "stuck", "killed") for n in (11, 14)),
    ("what was written 9 s before is not there, panel", [("panel", {"forgets": 11}), ("last", {})], "ok"),
    ("what was written 14 s before is not there, panel", [("panel", {"forgets": 18}), ("last", {})], "have to be there"),
    ("what was written 16 s before is not there, panel-stuck", [("panel-stuck", {"forgets": 20}), ("last", {})], "have to be there"),
    ("what was said 10 s before the end, and the sentence comes later", [("stuck", {"notice": 2.4, "forgets": 13}), ("last", {})], "ok"),
    ("a start behind one that failed", [("high", {"notice": 5, "wants": "1 s are at once"}), ("high", {"AT": 94}), ("last", {})], "ok"),
    ("what was written behind the sentence is there", [("high", {"keeps": 1, "forgets": 0}), ("last", {})], "lines, and the last that was said is"),
    ("no save ends under the panel", [("panel-stuck", {"half": 1}), ("last", {})], "have to be there"),
    *((f"no save ends under the panel once the log is full, {at} s {by}", [("panel-stuck", {"half full": 1, "AT": at, "late by": by, "saves": 5.7, "fills": 7.5, "big": 3}), ("last", {})], "have to be there") for at in (149, 151) for by in (0.05, 0.5)),
    ("no save ends under the panel, and somebody saves", [("panel", {"half": 1}), ("last", {})], "ok"),
    ("a writer that stood still for 9 s, panel", [("panel", {"stalls": 41, "so long": 9, "forgets": 10}), ("last", {})], "s behind the one before, and so nothing says what has to be there"),
    ("a writer that stood still once, panel", [("panel", {"stalls": 41, "forgets": 10}), ("last", {})], "s behind the one before, and so nothing says what has to be there"),
    ("lines are not there, late", [("late", {"forgets": 8}), ("last", {})], "lines, and number"),
    ("one more try behind a FAIL", [("high", {}), ("stuck", {"notice": 5, "wants": "11 s are at once"}), ("stuck", {}), ("last", {})], "ok"),
    ("a start that was cut off", [("high", {}), ("stuck", {"cut off": 1, "wants": "exit: cut off"}), ("last", {})], "ok"),
    ("another kernel in a chain", [("high", {}), ("last", {"kernel": b"another"})], "exit: another kernel, archive, judge or starter in ['high']"),
]
GIVEN = {"high": 94, "silent": 94, "stuck": 94, "panel": 146, "panel-stuck": 146}


def cut(disk, folder, second, n):
    """The power is cut: the last n lines of both files were not on the card."""
    for f in folder + L, second:
        if isinstance(disk.get(f), bytes): disk[f] = b"".join(disk[f].splitlines(True)[:-n or None])
    rows = disk.get(folder + L, b"").splitlines(); disk[folder] = min(disk.get(folder, 0), int(rows[-1].split()[0]) - 1) if rows else 0


def one(program, starts, want):
    """The starts, one behind the other: whether all was said as it has to be, that, and what the program printed."""
    text = ""; disk = {}; now = 1_800_000_000.0
    with tempfile.TemporaryDirectory() as d:
        folder = pathlib.Path(d); chain = folder / "chain"
        for at, (kind, faults) in enumerate(starts):
            alone = len(starts) == 1; faults = {k: v.fresh() if hasattr(v, "fresh") else v for k, v in faults.items()}; disk.update(faults.get("files", {}))
            if alone and (kind == "last" or "after" in faults): chain.write_text(json.dumps(after if isinstance(after := faults.get("after", OLD), list) else [after]))
            got, told, m = begun(program, kind, faults, disk, chain, faults["AT"] if "AT" in faults else GIVEN.get(kind) if at == 0 else None, folder, now)
            text += told; now = m.now + 100
            if at + 1 < len(starts) and faults.get("wants", "ok") not in got: return False, f"start {at + 1}, {kind}: {got}", text
            if m.dir != "?": cut(disk, m.dir, m.second, m.count - m.done if "half" in faults or "half full" in faults else faults.get("forgets", 0 if kind == "late" else 2))
    return got == want or (want != "ok" and want in got), got, text


ALL = [(name, [(kind, faults)], want) for name, kind, faults, want in CASES] + CHAINS

# What is spoilt with --mutants beside each `raise Fault` alone: the text, what stands there then.
FAULTS = [
    # the long read
    ("        if came < n: raise", "        if came < 0: raise"), ("given(c) - before, pages(c, rec)", "given(c), pages(c, rec)"), ("= pages(c, rec), given(c); got", "= pages(c, rec), 0; got"),
    ("; there(c, rec); ending(c)", "; ending(c)"), ('!= rec["pids"][:1]: raise', '!= [int(pid) for pid, _ in rows][:1]: raise'), ("if came < n:", "if came < n - 512:"), ("if has != had:", "if False:"), ("cat /goroot/bin/* |", "cat /bin/* |"),
    ('if kind in ("first", "last") else []', "if True else []"), ('size 0x([0-9a-f]+)"', 'size 0x()"'),
    # the bounds
    ('"no answer comes", 5)', '"no answer comes", 7)'), ('"the slot is switched", 1)', '"the slot is switched", 4)'), ('"it stands still", 11)', '"it stands still", 14)'), ('"killed": (None, 2)', '"killed": (None, 4)'), ('"panel": (None, 5)', '"panel": (None, 22)'), ('"panel-stuck": (None, 5)', '"panel-stuck": (None, 22)'),
    ('OFTEN = {"panel": 1,', 'OFTEN = {"panel": 3,'), ('"panel-stuck": 11}, {', '"panel-stuck": 16}, {'), ('{"panel": 25,', '{"panel": 5,'), ('"panel-stuck": 20}', '"panel-stuck": -9}'), ('"panel-stuck": 20}', '"panel-stuck": 15}'), ('"panel-stuck": 20}', '"panel-stuck": 40}'), ('{"panel": 3, "panel-stuck": 10}', '{"panel": 9, "panel-stuck": 10}'), ('{"panel": 3, "panel-stuck": 10}', '{"panel": 3, "panel-stuck": 14}'), ("LATE, SLACK = 60, 25, 2200, 8", "LATE, SLACK = 60, 25, 2200, 11"),
    ('OFTEN = {"panel": 1,', 'OFTEN = {"panel": 1.5,'), ('"panel-stuck": 11}, {', '"panel-stuck": 12}, {'), ("lost[1] - lost[0] + STOPS[case] + apart", "lost[1] - lost[0] + STOPS[case]"), ("lost[1] - lost[0] + STOPS[case] + apart", "STOPS[case] + apart"), ("[lost[0] - last, *(b - a", "[0, *(b - a"),
    ('    if rec["case"] == "panel": c.type', '    c.type'), ('    if rec["case"] == "panel": c.type', '    if 0: c.type'),
    ('LIMIT, HOLD, QUIET, OLD = int(os.environ.get("LIMIT", 900)), 30, 20, 10.0', "LIMIT, HOLD, QUIET, OLD = 100, 30, 3, 10.0"), ("30, 20, 10.0", "10, 20, 10.0"), ("30, 20, 10.0", "30, 20, 12.0"), ("30, 20, 10.0", "30, 20, 8.0"),
    ("LATE, SLACK = 60, 25,", "LATE, SLACK = 5, 0,"), ("60, 25, 2200", "60, 25, 100"), ("n < KEPT - FILL", "n < KEPT - 2 * FILL"), ("KEPT, FILL, SOON, FULL = 8192, 24, 8, 15", "KEPT, FILL, SOON, FULL = 8192, 24, 8, 5"), ("KEPT, FILL, SOON, FULL = 8192,", "KEPT, FILL, SOON, FULL = 4096,"),
    ('rec["typed"] > 2', 'rec["typed"] > 25'), ('lost[1] + STOPS[rec["case"]] + OLD + 1', 'lost[1]'), ("opens - c.now() < 25", "opens - c.now() < 0"), ("max(8, 4 * usual)", "max(25, 4 * usual)"), (" or len(over) < (after - before) / (4 * max(usual, 1))", ""), ("HOLD - 8", "HOLD - 28"),
    ("len(gaps) < 8", "len(gaps) < 2"), ("max(behind) <= max(early)", "max(behind) < max(early)"), ("len(old) < 8 or", "len(old) < 2 and"), ("quiet > OLD", "quiet > 4 * OLD"), ("set_by) > 0.2", "set_by) > 2"),
    ("last > lost[1] + STOPS[case]", "last > lost[1] + STOPS[case] + 9"),  ("w[-1][0] < first - 8", "w[-1][0] < first - 80"), ("first - last > OLD", "first - last > 60"),
    ("lost[0] - 0.5 <= wrong", "lost[0] - 1.5 <= wrong"), ("wrong[0][0] <= lost[1] + 0.5", "wrong[0][0] <= lost[1] + 1.5"), ("for _ in range(6)", "for _ in range(1)"), ("max(least), min(most)\n", "min(least), max(most)\n"), ("quiet = max(", "quiet = min("), ('rec["at"] - one[1], ', 'rec["at"], '), ('rec["at"] - one[0] + 1', 'rec["at"] + 1'),
    # what is counted and compared
    ("len(got) > last + 1", "len(got) > last + 2"), ("len(got) < need", "len(got) < need - 1"), ("if last and len(got)", "if 0 and len(got)"), ("rows[need - 1][0] - 1 if need", "rows[need - 1][0] - 2 if need"), ("times[-1] + gap < until", "times[-1] < until"), ("times[-1] + gap < until", "times[-1] + gap < until - 1"), (" if (a[1] == 8) == (rows[-1][1] == 8)", ""),
    ("need = sum(x < until for x in times)", "need = 0"), ("sum(x < until for x", "sum(x <= until + 1 for x"), (" + max(0, last + 1 - lost[1]) - OLD", " - OLD"), (" + max(0, last + 1 - lost[1]) - OLD", " - 2 * OLD"), (" + max(0, last + 1 - lost[1]) - OLD", ""),
    ("rec[\"need\"], rec[\"last\"], rec[\"needbig\"], rec[\"lastbig\"] = old[-1], len(w)", "rec[\"need\"], rec[\"last\"], rec[\"needbig\"], rec[\"lastbig\"] = 1, len(w)"), ("nth(*rows[-1][:2]), 0, rows[-1][0] - 1, 0", "1, 0, 0, 0"),
    ("whole != list(range(1, needbig + 1))", "len(whole) > needbig"), ("rows[old[\"before\"]:]", "rows"), ("- old[\"bytes\"]", "- 0"), ("(k - 1) * 8 + i", "(k - 1) * 9 + i"), ("not 1 <= i <= 8", "not 1 <= i <= 9"), ("if k < 1 or", "if"),
    ("for old in passed(chain): look(c, old)", "for old in passed(chain)[-1:]: look(c, old)"), ("for old in passed(chain): look(c, old)", "for old in passed(chain)[:1]: look(c, old)"), ("pids[:2] != rec", "pids[1:2] != rec"), ("len(rows) != (name not in gone)", "len(rows) > (name not in gone)"), ("len(rows) != (name not in gone)", "len(rows) < (name not in gone)"),
    ("if [w for _, w in wrong] != [what] * (what is not None)", "if len(wrong) != (what is not None)"), ("if [w for _, w in wrong] != [what] * (what is not None)", "if what and not wrong"), ('(case == "panel" and not words and why)', 'case == "panel"'), ('(case == "panel" and not words and why)', '(case == "panel" and not words)'),
    ("len(words) != (case in (\"high\", \"silent\", \"panel\")) and", "len(words) > 1 and"), ("len(words) != (case in (\"high\", \"silent\", \"panel\")) and", "case in (\"high\", \"silent\", \"panel\") and len(words) != 1 and"),
    ("[pid for _, pid in dead] != [rec.get(\"warden\")] * (case == \"killed\")", "len(dead) != (case == \"killed\")"), ("else wrong[0][0]; first", "else words[0] if words else wrong[0][0]; first"), ("*(t for t, *_ in news), *(w[0] for w in why), *words,", ""),
    ("len(why) > (case != \"killed\")", "len(why) > 2"), ('("stuck" in case and not why)', "0"), ('("stuck" in case and not why)', '(case == "stuck" and not why)'), ("p == str(rec[\"pids\"][1])", "p"), ("ends not in ([], [b\"%d\" % rec[\"pids\"][1]])", "len(ends) > 1"),
    ("!= [b\"warden: lost cardfs pid=%d code=Some(73) signal=None. Both disks unavailable until restart\" % rec[\"pids\"][0]]", "== []"),
    *(("!= sums[x] for x in sums)", f"!= sums[x] for x in sums if x != '{x}')") for x in SUMS), ("if \"failed\" not in old", ""), ("'FAILED:' * ('failed' in old)", "''"),
    ("write({\"case\": kind, \"failed\": \"it was cut off\", **sums})", "pass"), ("write({\"case\": kind, \"failed\": str(e), **sums}); ", ""), ("if kind != \"trial\" else None", ""),
    ("chain[-1].get(\"writes\", 0)", "0"), ("write(*[rec] * (kind not in (\"first\", \"last\")))", "write(rec)"), ("write(*[rec] * (kind not in (\"first\", \"last\")))", "write()"), ("[*chain, *more]", "[*more]"), ("(\",snapshot=on\" if kind == \"trial\" else \"\")", "\"\""), ("(\",snapshot=on\" if kind == \"trial\" else \"\")", "\",snapshot=on\""),
    ('if kind == "last" and not passed(chain)', 'if 0'), ('if kind == "last" and not passed(chain)', 'if kind == "last" and not chain'), ('reckon(passed(chain))', 'reckon(chain[-1:]) if "shell" in (chain or [{}])[-1] else 99'),
    # where it looks, and what for
    ('(rb"warden: power-key pid=\\d+ up \\(READY\\) without a button\\r?\\n", "the keeper of a shutdown"), ', ""), (', ("joey: warden resident (keeps no compositor)", "a Warden that stays")', ""),
    ("if (now := there(c, rec)) != pids: raise", "if there(c, rec) is pids: raise"), ("early, under, behind = took(c, 0, opened), took(c, opened, closed)", "early, under, behind = took(c, 0, opened), []"), ("filled[1] < int(after) or", ""), ("finditer(c.all, at, word.start() if word else at)", "finditer(c.all, 0, word.start() if word else at)"), ("finditer(c.all, at, word.start() if word else at)", "finditer(c.all, at)"),
    ("c.rest(3); left =", "left ="), ("c.rest(3); left =", "c.rest(9); left ="), ("    left()            #", "    #"), ("t > until", "0"), ("(?!crash-probe )", ""), ("card-notice pid=\\d+ status=0", "card-notice pid=\\d+ status="), ("|cat: write error: I/O error", ""), ("(?:seq|echo): write error", "seq: write error"), ("(?:seq|echo): write error", "echo: write error"),
    ("rb\"warden: slot watch", "rb\"\\nwarden: slot watch"), ("rb\"warden: \\S+ pid", "rb\"\\nwarden: child pid"), ("rb\"joey: DAEMON EXITED: warden pid=(", "rb\"\\njoey: DAEMON EXITED: warden pid=("), ("last > sentence", "last > sentence + 1"), ("c.all.index(b\"slot watch ended\") > ", "0 > "), ("(?: before SAME)?", ""), ("exited|reaped", "exited"),
    ("c.bad = LOST", "c.bad = re.compile(NEVER)"), ("(?:warden|cardfs|board-owner|joey: DAEMON EXITED): (?!\" + MAY", "(?:warden|cardfs|board-owner): (?!\" + MAY"), ("(?:warden|cardfs|board-owner|joey: DAEMON EXITED): (?!\" + MAY", "(?:warden|board-owner|joey: DAEMON EXITED): (?!\" + MAY"),
    ('gone=("cardfs", "board-owner", *', 'gone=("cardfs", *'), ('gone=("cardfs", "board-owner", *', 'gone=("board-owner", *'), ('"board-owner", *["warden"] * (case == "killed"))', '"board-owner")'), ('alive(c, "joey", *["warden"] * (case != "killed"), ', 'alive(c, "joey", '), ('alive(c, "joey", *["warden"] * (case != "killed"), ', 'alive(c, *["warden"] * (case != "killed"), '),
    ('b"|".join(re.escape(x.encode()) for x in (rec["dir"], rec["second"]))', 'rb""'), ('for x in (rec["dir"], rec["second"])', 'for x in (rec["dir"],)'), ('for x in (rec["dir"], rec["second"])', 'for x in (rec["second"],)'), ('there(c, rec); line = begin(c, rec, False, None); lost', 'line = begin(c, rec, False, None); lost'), ('there(c, rec); elevated(c, "dac"', 'elevated(c, "dac"'), ('alive(c, "cardfs", "board-owner", "card-notice"); ending', 'ending'),
    ("not start < told[0][0] <", "not 0 < told[0][0] <"), ("< c.all.rfind(STEPS[-1])", "< len(c.all)"), ("over 4 line", "over \\d line"), ("at 50000 kHz", "at \\d+ kHz"), ('repeated, " + PACE', 'repeated, at \\d+ kHz at most over 4 line\\(s\\)"'), ("MiB \" + PACE", "MiB [^\\r\\n]*\""),
    ("answered 80000008: 0000000c 1dcd6500[\\r\\n]", "answered "), ("answered 80000008: 0000000c 1dcd6500[\\r\\n]", "answered 80000008: 0000000c"), ("|its level: |its supported maximum: \" + HIGHEST +", "|its level: |its supported maximum: \" +"),
    ("pool-record=3 no", "(?:pool-)?record=3 no"), ("no hardware, DMA or driver rights", "no hardware"), ("c.all[:up]", "c.all"), ("len(lines) != 1 or", "len(lines) < 1 or"), ("len(lines) != 1 or", "len(lines) > 9 or not lines or"), ("not re.fullmatch(re.escape(head) + rest, lines[0][0])", "0"), ("!= sorted(order)", "== []"), ("for step in STEPS:", "for step in STEPS[-1:]:"),
    ('    c.ask("cd /ctl")\n', ""),
    ("other += m[1] != b\"0\"", "other += 1"), ("never += 1; ", ""), ("len(told) != 1 or", "0 or"),
]


WELL = "nothing is spoilt"


def seen(fault):
    """The first case that a spoilt program turns red."""
    name, text = fault
    try: spoilt = program(text)
    except Exception as e: return name, f"no program: {e}"
    for case, starts, want in ALL:
        try: ok, got, _ = one(spoilt, starts, want)
        except Exception as e: ok, got = False, f"{type(e).__name__}: {e}"
        if not ok: return name, f"{case} -> {got[:90]}"
    return name, None


def spoilt():
    """Each spoilt program, and among them the program as it is, which nothing may turn red."""
    yield WELL, SOURCE
    for m in re.finditer(r"raise Fault\(", SOURCE): yield f"line {SOURCE.count(chr(10), 0, m.start()) + 1}, no check", SOURCE[:m.start()] + "str(" + SOURCE[m.end():]
    for old, new in FAULTS:
        if SOURCE.count(old) != 1: raise SystemExit(f"FAIL: this stands {SOURCE.count(old)} times in the program: {old}")
        yield f"{old} -> {new}", SOURCE.replace(old, new)
        if old == FAULTS[len(FAULTS) // 2][0]: yield WELL, SOURCE
    yield WELL, SOURCE


def main():
    p = argparse.ArgumentParser(); p.add_argument("--logs", type=pathlib.Path, required=True); p.add_argument("--only", nargs="*")
    p.add_argument("--mutants", action="store_true", help="also spoil the program; each has to be seen"); p.add_argument("--sanitize", action="store_true", help="accepted: nothing here is compiled")
    a = p.parse_args(); a.logs.mkdir(parents=True, exist_ok=True); bad = n = 0; began = time.time()
    if f"#define CONS_HELD_SIZE  {t.KEPT}u" not in (ROOT / "kernel/cons.c").read_text() or b"fill 000 ..............\n" not in (ROOT / "usr/board-owner/examples/qemu-owner/main.rs").read_bytes().replace(b"\\n", b"\n") or len(b"fill 000 ..............\n") != t.FILL:
        print("FAIL: the kernel keeps another amount of the log, or the line that fills it is another one"); return 1
    for name, starts, want in ALL:
        if a.only and not any(w in name for w in a.only): continue
        ok, got, told = one(t, starts, want); n += 1; bad += not ok
        (a.logs / (re.sub(r"\W+", "-", name) + ".log")).write_text(told); print(("PASS " if ok else "FAIL ") + f"{name} -> {got[:190]}" + ("" if ok else f" (wanted: {want})"))
    unseen = 0
    if a.mutants and not bad and not a.only:
        with concurrent.futures.ProcessPoolExecutor(min(4, os.cpu_count() or 1)) as pool:
            for name, why in pool.map(seen, spoilt()):
                n += 1; wrong = (not why) != (name == WELL); unseen += wrong; print(f"{'WRONG' if wrong else 'seen' if why else 'well'} {name}: {why}", flush=True)
    print(f"{n} cases, {bad} bad, {unseen} wrong about a spoilt program, {time.time() - began:.1f} s"); return bool(bad or unseen or not n)


if __name__ == "__main__":
    sys.exit(main())
