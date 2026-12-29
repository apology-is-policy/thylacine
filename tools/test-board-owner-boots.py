#!/usr/bin/env python3
"""tools/board-owner-boots.py against a made-up machine: each good way passes, and each planted fault is a FAIL that names itself.

Nothing here waits. The machine and the program under test share one clock that is made up too: it moves on when the
program waits for the machine, to the next thing that the machine does. So a case says the same on a busy host."""
import argparse, contextlib, heapq, importlib.util, io, os, pathlib, re, socket, sys, tempfile, time

ROOT = pathlib.Path(__file__).resolve().parent.parent
spec = importlib.util.spec_from_file_location("boots", ROOT / "tools/board-owner-boots.py")
t = importlib.util.module_from_spec(spec); spec.loader.exec_module(t)

# The prompt as an elevated ut draws it on the emulated Pi, byte for byte (2026-12-29).
PROMPT = "\x1b[s\x1b[9999;9999H\x1b[6n\x1b[u\r\x1b[K\x1b[38;2;154;143;138m/home/michael\x1b[0m \x1b[38;2;200;168;130m\u2016[axe]#\x1b[0m \x1b[22C".encode()
SHELL = b"\r\nThylacine textual shell\r\n" + PROMPT
WORDS = b"\r\n" + t.WORDS + b"\r\n"
GONE = b"warden: lost cardfs pid=12 code=Some(73) signal=None. Both disks unavailable until restart\r\n"
SLOT = b"board-owner: the slot is not what it was, so the card's server has to end\r\n"
WHY = {"stuck": b"warden: slot watch ended (owner pid=13 stop requested): board deadline expired\r\n", "high": b"warden: slot watch ended (owner pid=13 exited): owner closed stdout\r\n"}
KILLED = b"joey: DAEMON EXITED: warden pid=7 signal=9\r\n"
ASKED = b"".join(b"board-owner: %s: 00030001 answered 80000008: 0000000c 00000001\r\n" % w
                 for w in (b"the clock's state", b"its measured rate", b"the selector's pin", b"its level"))
PS = (b"PID PPID NAME STATE\r\n12    7    cardfs    ALIVE    3    172\r\n13    7    board-owner    ALIVE    2    30\r\n"
      b"17    1    card-notice    ALIVE    1    12\r\n7    1    warden    ALIVE    2    90\r\n")
KEY = object()


class Machine:
    """The guest, its serial line and the clock. What it does on its own are generators that yield the seconds they wait."""

    def __init__(self, rec, card, faults, files):
        self.now = self.began = 1_800_000_000.0
        self.rec, self.card, self.f, self.files = rec, card, faults, files
        self.due, self.order, self.out, self.typed, self.keys, self.wait, self.shut = [], 0, b"", b"", [], 1.0, False
        self.k, self.lines, self.second, self.panel, self.stop, self.right = 0, [], [], False, False, b""
        self.reader = None
        self.start(self.console())

    # the clock, as the module `time`
    def time(self): return self.now
    def sleep(self, seconds): self.until(self.now + seconds, lambda: False)

    # the serial line, as a socket
    def settimeout(self, seconds): self.wait = seconds
    def close(self): self.shut = True
    def recv(self, _):
        self.until(self.now + self.wait, lambda: self.out or self.shut)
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

    def say(self, b):
        self.out += self.f.get("say", lambda b: b)(b)
    def touch(self): os.utime(self.card, (self.now,) * 2)

    def write(self, says):
        """The program that writes, a number and more a second."""
        while True:
            for i in range(1, 9):
                if self.stop: return
                while self.panel and self.f.get("held"): yield 0.4
                n = len(self.lines) + 1; self.lines.append((self.k + 1, i, int(self.now - self.began))); self.second.append((self.k + 1, i)); self.touch()
                if says and self.f.get("skips") != n: self.say(b"w %d %d\r\n" % (self.k + 1, i))
                yield 0.8
                if self.f.get("stops") == n: return
            self.k += 1
            if says: self.say(b"b %d\r\n" % self.k)

    def lose(self, after):
        yield after
        if self.rec["case"] in t.TOLD: self.say(SLOT)
        yield self.f.get("slow", 0.2)
        self.stop = True
        yield 1.2
        self.say(KILLED if self.rec["case"] == "killed" else WHY.get(self.rec["case"], b"") + GONE); self.touch()
        yield 0.01
        self.say(WORDS)
        yield 1
        if self.f.get("writes on"): yield 4; self.touch()
        if self.f.get("dies"): self.shut = True

    def shell(self, line):
        """What one command says, and its status."""
        if line.startswith(b"ps "): return self.f.get("ps", lambda b: b)(PS), 0
        if line == b"date +%s": return b"%d\r\n" % self.f.get("date", lambda x: x)(self.now - self.began), 0
        if m := re.fullmatch(rb"cat (\S+)", line):
            p = m[1].decode()
            if p in self.files: return self.files[p], 0
            if p.startswith(t.CUT): return b"nobody has written to it\r\n", 0
            if p == self.rec.get("dir", "?") + "/lines": return b"".join(b"%d %d %d\r\n" % x for x in self.lines), 0
            return b"cat: no such file\r\n", 1
        if m := re.match(rb"for \(k in \$\(seq 1 (\d+)\)\) \{ seq", line): return self.f.get("big", lambda b: b)(b"".join(b"whole %d\r\n" % k for k in range(1, int(m[1]) + 1))), 0
        if m := re.fullmatch(rb"cat (\S+) \| wc -c", line): return b"  %d\r\n" % self.f.get("size", lambda n: n)(len(self.shell(b"cat " + m[1])[0].replace(b"\r\n", b"\n"))), 0
        if b"wc -c" in line: return b"  40000000\r\n", 0
        return b"", 0

    def console(self):
        kind = self.rec["case"]; play = b"None" if kind not in t.THEN else b"Some((%d, %s))" % (self.rec["n"], t.THEN[kind].encode())
        self.say(b"warden: power-key pid=5 up (READY) without a button\r\nboard-owner: QEMU ONLY: the firmware is made up, Scenario(" + play + b")\r\n" + ASKED
                 + b"board-owner: the firmware took 2503 ms for an answer, longer than for any before\r\n"
                 b"warden: cardfs pid=12 up (READY) -> serving /srv/card with board-owner pid=13\r\njoey: warden resident (keeps no compositor)\r\nThylacine login: ")
        yield KEY
        self.say(b"password: ")
        yield KEY
        self.say(SHELL)
        while True:
            c = yield KEY
            yield 0.05
            if c == b"\x01b":
                if self.f.get("opens"): self.f["held"], self.panel = 1, True; yield self.f["opens"]; self.f["held"], self.panel = 0, False; yield 3
                self.panel = True; self.say(b"CONFERRING IMPERIUM\r\n CAP_" + self.right + b"\r\nimperium key: ")
            elif c.startswith(b"imperium-key"): self.panel = False; self.say(b"Authority conferred to the requesting process.\r\n")
            elif c == b"\r": self.say(SHELL)
            elif c.startswith(b"imperium "): self.right = {b"dac": b"DAC_OVERRIDE", b"power": b"POWER", b"kill": b"KILL"}[c[9:-1]]; self.say(b"asked as pid 44\r\n")
            elif c.startswith(b"ut "):
                back = c.endswith(b"&\r"); self.say(c + b"\n" + (b"[1] 238\r\n" + PROMPT if back else b"")); self.start(self.write(self.rec["case"] != "late"))
                if not back: self.start(self.lose(self.f.get("after", 50)))
            elif c.startswith(b"echo kill > /proc/7/ctl"): self.say(c + b"\n"); self.start(self.lose(0))
            elif c == b"fshalt\r":
                self.stop = True
                for x in t.STEPS:
                    if x == t.STEPS[-1]: self.say(b"cardfs: the pool's file is closed: no request had to be repeated, at 50000 kHz at most over 4 line(s)\r\n")
                    self.say(x + b"\r\n")
                self.shut = not self.f.get("stays on"); return
            else:
                *work, mark = c[:-1].split(b"; echo done-"); told, status = self.shell(b"; echo done-".join(work))
                self.say(b"\x1b[2K" + c + b"\n" + told + b"\x1b[0mdone-" + mark.split()[0] + b" %d\r\n" % status + PROMPT)


OLD = {"case": "high", "dir": "/home/michael/own-high-1", "second": t.CUT + "/early", "before": 3, "bytes": 40, "need": 20, "last": 30, "needbig": 2, "lastbig": 3, "ready": 20.0, "shell": 60.0, "writes": 90.0}


def nums(n, three=False):
    return b"".join(b"%d %d" % (x // 8 + 1, x % 8 + 1) + (b" 17000000%02d" % (x % 100) if three else b"") + b"\r\n" for x in range(n))


HEAD = b"nobody has written to early\r\n1 1\r\n1 2\r\n1 3\r\n"      # what was in the file before that start wrote


def kept(lines=31, second=31, **more):
    """What the start before left, whole."""
    return {OLD["dir"] + "/lines": nums(lines, True), OLD["second"]: HEAD + nums(second), **more}


def swap(x, y): return {"say": lambda b: b.replace(x, y)}


def other(b): return b.replace(b"12 ", b"99 ")


def later(change):
    """The first answer as it is, and each one behind it changed."""
    seen = []
    def f(x): seen.append(x); return x if len(seen) == 1 else change(x)
    return f


CASES = [
    # name, case, faults, what it has to say
    ("late", "late", {}, "ok"), ("high", "high", {}, "ok"), ("silent", "silent", {}, "ok"), ("stuck", "stuck", {}, "ok"), ("killed", "killed", {}, "ok"),
    ("first", "first", {}, "ok"), ("last", "last", {"files": kept()}, "ok"),
    ("the writer held under the panel", "late", {"held": 1}, "the writer stood still under the panel"),
    ("held while the panel comes, and not under it", "late", {"opens": 20}, "ok"),
    ("a writer that stopped by itself, late", "late", {"stops": 12}, "the writer stood still under the panel"),
    ("no answer was late", "late", swap(b"took 2503 ms", b"took 103 ms"), "no answer was late"),
    ("stopped under the panel", "late", swap(b"CONFERRING", GONE + b"CONFERRING"), "warden: lost cardfs pid=12"),
    ("the sentence under the panel", "late", swap(b"Authority", WORDS + b"Authority"), "Both disks are unavailable"),
    ("another server behind the panel", "late", {"ps": later(other)}, "behind it"),
    ("its owner ended under the panel", "late", swap(b"CONFERRING", b"warden: child pid=13 exited code=Some(1) signal=None (not restarted)\r\nCONFERRING"), "warden: child pid=13 exited"),
    ("the owner refuses at its start", "high", swap(b"warden: cardfs pid=12 up", b"board-owner: SD signalling or card reset state unverified. Card boot disabled.\r\nwarden: cardfs pid=12 up"), "board-owner: SD signalling"),
    ("a user without the right", "high", swap(b"CONFERRING IMPERIUM", b"nothing pending -- press Enter"), "no imperium for this user"),
    ("another scenario", "high", swap(b"High", b"Refused"), "the owner plays"),
    ("silence", "high", swap(WORDS, b""), "no the sentence"),
    ("twice", "high", swap(WORDS, WORDS * 2), "stands there 2 times"),
    ("not on a line of its own", "stuck", swap(WORDS, b"$ " + WORDS[2:]), "no the sentence"),
    ("the Warden says nothing", "stuck", swap(GONE, b""), "the Warden's line of the loss is []"),
    ("twice lost", "stuck", swap(GONE, GONE * 2), "the Warden's line of the loss is ["),
    ("another server", "silent", swap(b"cardfs pid=12 code", b"cardfs pid=13 code"), "the Warden's line of the loss is"),
    ("ended in another way", "stuck", swap(b"code=Some(73) signal=None", b"code=None signal=Some(9)"), "the Warden's line of the loss is"),
    ("its owner ended first", "high", swap(GONE, b"warden: child pid=13 exited code=Some(1) signal=None (not restarted)\r\n" + GONE), "ok"),
    ("another child ended", "high", swap(GONE, b"warden: child pid=5 exited code=Some(1) signal=None (not restarted)\r\n" + GONE), "the Warden names children that ended"),
    ("no reason, high", "high", swap(WHY["high"], b""), "ok"),
    ("a reason, silent", "silent", swap(GONE, WHY["high"].replace(b"exited): owner closed stdout", b"reaped): owner closed stdout before SAME") + GONE), "ok"),
    ("no reason, stuck", "stuck", swap(WHY["stuck"], b""), "why the Warden's look at the slot ended: []"),
    ("a reason behind the loss", "stuck", swap(WHY["stuck"] + GONE, GONE + WHY["stuck"]), "the Warden gave its reason behind the loss"),
    ("two reasons", "stuck", swap(WHY["stuck"], WHY["stuck"] * 2), "why the Warden's look at the slot ended"),
    ("a reason in the middle of a line", "stuck", swap(WHY["stuck"], WHY["stuck"] + b"w 9 9 " + WHY["stuck"]), "why the Warden's look at the slot ended"),
    ("another reason, stuck", "stuck", swap(b"board deadline expired", b"owner closed stdout"), "why the Warden's look at the slot ended"),
    ("a deadline, high", "high", swap(b"owner closed stdout", b"board deadline expired"), "why the Warden's look at the slot ended"),
    ("an owner that is lost", "high", swap(b"13 exited)", b"13 failed or untracked)"), "why the Warden's look at the slot ended"),
    ("the reason of another owner", "stuck", swap(b"pid=13 stop", b"pid=5 stop"), "why the Warden's look at the slot ended"),
    ("a dead Warden's reason", "killed", swap(WORDS, WHY["stuck"] + WORDS), "why the Warden's look at the slot ended"),
    ("a reason under the panel", "late", swap(b"CONFERRING", WHY["stuck"] + b"CONFERRING"), "warden: slot watch ended"),
    ("the owner says nothing", "high", swap(SLOT, b""), "the owner said 0 times"),
    ("late with the end", "high", {"slow": 9}, "s behind the owner's word"),
    ("a write behind it", "high", {"writes on": 1}, "s behind the sentence"),
    ("extinct behind it", "stuck", swap(WORDS, WORDS + b"EXTINCTION: z\r\n"), "EXTINCTION: z"),
    ("the machine ends", "stuck", {"dies": 1}, "the machine ended behind the sentence"),
    ("too early", "high", {"after": 12}, "too early"),
    ("a writer that stopped by itself", "stuck", {"stops": 20}, "it had stopped by itself"),
    ("a number that is missing", "stuck", {"skips": 9}, "not one behind the other"),
    ("a dead Warden speaks", "killed", swap(WORDS, GONE + WORDS), "a Warden that is dead said"),
    ("joey says nothing", "killed", swap(KILLED, b""), "joey's line of the Warden's end is []"),
    ("lost before the kill", "killed", swap(b"w 2 1\r\n", b"w 2 1\r\n" + GONE), "until restart (before the kill)"),
    ("another server than the Warden named, late", "late", {"ps": other}, "the Warden named [12, 13], and ps has [99, 13"),
    ("another server than the Warden named, high", "high", {"ps": other}, "the Warden named [12, 13], and ps has [99, 13"),
    ("another server than the Warden named, killed", "killed", {"ps": other}, "the Warden named [12, 13], and ps has [99, 13"),
    ("nobody holds the news", "high", {"ps": lambda b: b.replace(b"card-notice    ALIVE", b"card-notice    ZOMBIE")}, "card-notice is alive 0 times in ps"),
    ("a clock that jumps under the panel", "late", {"date": later(lambda x: x + 20)}, "s are sure: the clocks"),
    ("a writer that hardly began", "late", {"stops": 5}, "the writer has written 5 lines"),
    ("lines are missing", "last", {"files": kept(lines=19)}, "19 lines, and number 20"),
    ("the system's lines are missing", "last", {"files": kept(second=3)}, "3 lines, and number 20"),
    ("one more is fine", "last", {"files": kept(second=30)}, "ok"),
    ("more than were written", "last", {"files": kept(lines=33)}, "33 lines, and the last"),
    ("a hole", "last", {"files": {**kept(), OLD["second"]: HEAD + nums(9) + nums(30)[70:]}}, "not one behind the other"),
    ("a wrong number that counts the same", "last", {"files": {**kept(), OLD["dir"] + "/lines": nums(31, True).replace(b"\n2 1 ", b"\n1 9 ")}}, "1 9 is no number of the writer's"),
    ("a wrong number, the system's file", "last", {"files": {**kept(), OLD["second"]: HEAD + nums(31).replace(b"2 1\r", b"1 9\r")}}, "1 9 is no number of the writer's"),
    ("a wrong number that is said", "stuck", swap(b"w 2 1\r\n", b"w 1 9\r\n"), "1 9 is no number of the writer's"),
    ("a line of something else", "last", {"files": {**kept(), OLD["second"]: HEAD + nums(31).replace(b"2 1\r", b"NUL\0\r\n2 1\r")}}, "early: 5 bytes more than its lines have"),
    ("what was there before is gone", "last", {"files": {**kept(), OLD["second"]: HEAD[29:] + nums(31)}}, "early: -28 bytes more than its lines have"),
    ("no size", "last", {"files": kept(), "size": lambda n: -1}, "no size of"),
    ("one byte more", "last", {"files": kept(), "size": lambda n: n + 1}, "/lines: 1 bytes more than its lines have"),
    ("a torn line", "last", {"files": {**kept(), OLD["dir"] + "/lines": nums(30, True) + b"4 7 17\0\0\r\n"}}, "a line that is none"),
    ("a broken big file", "last", {"files": kept(), "big": lambda b: b.replace(b"whole 2", b"broken 2")}, "whole are [1] of 1 to 2"),
    ("a file that is gone", "last", {"files": {}}, "ended with 1"),
    ("no save", "last", {"files": kept(), **swap(t.STEPS[4], b"shutdown: x")}, "the machine ended before shutdown: everything is saved"),
    ("a slot that did badly", "last", {"files": kept(), **swap(b"no request had to be repeated", b"NOT CLEAN")}, "the last word of the card's server"),
    ("a short read", "last", {"files": kept(), **swap(b"  40000000", b"  39999999")}, "a long read"),
    ("a login at the end", "last", {"files": kept(), **swap(t.STEPS[6], t.STEPS[6] + b"\r\nThylacine login: ")}, "a login was offered"),
    ("lost while it switches off", "last", {"files": kept(), **swap(t.STEPS[6], t.STEPS[6] + b"\r\n" + GONE)}, "until restart (while it switched off)"),
    ("it stays on", "last", {"files": kept(), "stays on": 1}, "is on a minute later"),
]


def one(name, kind, faults, want):
    """One case: whether it said what it has to, that, and what the program printed."""
    told = io.StringIO(); timed = io.StringIO(); rec = {"case": kind, "n": 2 if kind == "late" else 60 if kind in t.THEN else 0, "id": 1}
    with tempfile.TemporaryDirectory() as d, contextlib.redirect_stdout(told):
        card = pathlib.Path(d) / "card"; card.touch(); m = Machine(rec, card, faults, faults.get("files", {})); t.time, t.LIMIT = m, 60
        try: t.whole(t.Console(m, timed, m.time()), rec, [OLD] if kind == "last" else [], card); got = "ok"
        except t.Fault as e: got = str(e)
    return got == want or (want != "ok" and want in got), got, told.getvalue() + timed.getvalue()


def main():
    p = argparse.ArgumentParser(); p.add_argument("--logs", type=pathlib.Path, required=True); p.add_argument("--only", nargs="*")
    p.add_argument("--mutants", action="store_true", help="accepted: the planted faults always run"); p.add_argument("--sanitize", action="store_true", help="accepted: nothing here is compiled")
    a = p.parse_args(); a.logs.mkdir(parents=True, exist_ok=True); bad = n = 0; began = time.time()
    for name, kind, faults, want in CASES:
        if a.only and not any(w in name for w in a.only): continue
        ok, got, told = one(name, kind, faults, want); n += 1; bad += not ok
        (a.logs / (re.sub(r"\W+", "-", name) + ".log")).write_text(told); print(("PASS " if ok else "FAIL ") + f"{name} -> {got[:170]}" + ("" if ok else f" (wanted: {want})"))
    print(f"{n} cases, {bad} bad, {time.time() - began:.1f} s"); return bool(bad or not n)


if __name__ == "__main__":
    sys.exit(main())
