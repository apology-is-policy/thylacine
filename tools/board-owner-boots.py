#!/usr/bin/env python3
"""One start of QEMU's Raspberry Pi 4 whose Warden trusts a made-up owner of the board, over a card that is WRITTEN to.

usage: tools/board-owner-boots.py TREE RAMFS OUT CARD CHAIN CASE [N]

docs/BOARD-STORAGE-DESIGN.md 12, "How it is seen". CHAIN is a JSON list that each start reads and adds to: what the starts
before had on the disk is looked at first, by this one's guest. So the starts of a chain follow each other over one CARD.

first    good answers from a fresh pool and with joey's boot tests, which give the user the right to imperium; then as `last`
late     each answer takes 2.5 s and longer; a program writes in the background while the trusted panel of `imperium power` stands
         open for HOLD seconds; nothing may be stopped; `fshalt`
high, silent, stuck   the fault comes behind N good answers, while a program writes in front: the sentence, once, and no byte
         reaches the card behind it; then the power is cut. N is reckoned from the starts before where none is given
panel    as high, and the fault comes under the open panel: the card has been quiet for OLD seconds before the person types a key
killed   good answers; the Warden is killed while a program writes; the same, and the Warden says nothing of it
last     good answers, a long read, `fshalt`
trial    a login, and the lines of the file that TYPED names, one after the other; the card is not written. It judges nothing

At once is measured: CAUSE has what the made-up firmware says when it goes wrong, and within how many seconds the sentence has to come,
behind which the card is written no more. Under an open panel nobody can say anything, and the kernel keeps the first 8 KiB of the log, so a program
that speaks before it acts would not be held. `board-owner fill-log` fills these, and it is shown that they were full.

RAMFS is a ci image in which /bin/warden is usr/warden/examples/qemu-owner-card and /bin/board-owner is usr/board-owner/examples/
qemu-owner; a joey without the boot tests (THYLA_BOOT_PROBES) saves ten minutes in every case but `first`. TREE has
build/kernel/thylacine.bin and tools/board-boots.py. QEMU has the board's random number generator from 11.2 on. For an older one the
kernel has to be built to do without: such a kernel, and these two examples, must never get to a real board. The starts of a chain have one
kernel, one archive and one judge, this file, and the verdict names them by their SHA-256. A start is in the chain from its beginning, and
one that did not pass stays there as FAILED: what it wrote is not looked at, but the verdicts behind it name it.

"No byte behind it" is the time of the image's last write against the time at which this program read the sentence: a write
in the moment between the guest's print and that reading would not be seen.

OUT/said, OUT/timed (seconds since the first instruction), OUT/qemu. The last line is
"BOARD-OWNER PASS case kernel SUM archive SUM judge SUM behind CASES", "BOARD-OWNER FAIL case why" or "BOARD-OWNER DONE trial ...". The rule has been
seen when `last` passes behind late, high, panel, silent, stuck and killed, and none of them FAILED. That the pool is whole behind a start is tools/board-pool-check.py's to say.
Not a tools/test-*.py: the host checkers' gate would start its guests. Its own test is tools/test-board-owner-boots.py."""
import hashlib, importlib.util, json, os, pathlib, re, socket, statistics, struct, subprocess, sys, tempfile, time

AT = 0x10000000
WORDS = b"Both disks are unavailable until restart. Unsaved changes may be lost."
STEPS = [b"shutdown: a program asked for it", b"shutdown: switching off: ending the sessions", b"shutdown: every session has ended",
         b"shutdown: the file server is saving", b"shutdown: everything is saved", b"shutdown: the file server has stopped", b"power: switching off"]
HOME, CUT = "/home/michael", "/var/lib/power-cut"
SYSTEM = {"high": "early", "silent": "late", "stuck": "synced"}       # the system's own file of each cut: the kernel holds its bytes back for a second, and a home's not
PLAYS = {"late": "late", "high": "high", "panel": "unsaid", "silent": "silent", "stuck": "stuck"}      # what the made-up firmware does behind N good answers
SLOT = rb"board-owner: the slot is not what it was, so the card's server has to end"
# What tells that the word is gone, or has to go, and within how many seconds the sentence has to come, behind which the card is written no more. The made-up firmware says when it goes wrong: a slot that is switched is seen
# in the same answer, silence after three seconds, and an owner that stands still after two until it is asked and eight that are waited. Under a panel nobody says it, and it counts from where the person lets the console go.
WRONG = rb"board-owner: QEMU ONLY: ([^\r\n]*) from now on"
CAUSE = {"high": ("the slot is switched", 1), "silent": ("no answer comes", 5), "stuck": ("it stands still", 11), "panel": (None, 5), "killed": (None, 2)}
FATE = {"stuck": "stop requested: board deadline expired", "killed": "", **dict.fromkeys(("high", "silent", "panel"), "(?:stop requested|exited|reaped): owner closed stdout(?: before SAME)?")}    # what the Warden may say of its owner behind a loss; behind a silent end of the pipe it says nothing when it has reaped it first
LIMIT, HOLD, QUIET, OLD = int(os.environ.get("LIMIT", 900)), 30, 20, 10.0    # OLD: what was written longer than this before the loss has to be there
WRITE, LOOK, RATE, OPEN = 60, 25, 1.45, 25        # for N: seconds of writing, seconds that a look at one start more takes, and answers in a second until a start has measured them; so long before the loss the panel is opened
KEPT, FILL, SOON, FULL = 8192, 24, 8, 15        # what the kernel keeps of the log under a panel, a line of `fill-log`, when it begins, and for how many seconds of `late` it has to be full
CODE = rb"\x1b\[[0-9;?]*[A-Za-z]"
BEGIN, HEAD = rb"[\r\n](?:" + CODE + rb")*", rb"(?:\n|" + CODE + rb")"        # where a line begins; and behind a prompt, whose last code moves the cursor, too
EXTINCT = rb"EXTINCTION:[^\r\n]*[\r\n]"
NEVER = EXTINCT + rb"|power: the firmware refused|joey: card-notice did not start[^\r\n]*[\r\n]"
BAD = re.compile(NEVER + rb"|Both disks are unavailable[^\r\n]*[\r\n]|board-owner: (?!QEMU ONLY: the firmware is made up|the firmware took|(?:the clock's state|its measured rate|the selector's pin|its level): [0-9a-f]{8} answered)[^\r\n]*[\r\n]"
                 rb"|joey: DAEMON EXITED: warden[^\r\n]*[\r\n]|warden: (?:slot watch ended|cardfs pid=\d+ ended|lost cardfs|cannot track cardfs|card boot re|required cardfs|shutdown keeper disappeared|owner rehearsal needs|power-key gave up|\S+ pid=\d+ exited)[^\r\n]*[\r\n]")


class Fault(Exception):
    pass


class Console:
    """What the machine says, each line with its time, and what is typed to it."""

    def __init__(self, s, timed, began):
        self.s, self.timed, self.began = s, timed, began
        self.all, self.at, self.line, self.over, self.bad, self.lines = b"", 0, 0, False, BAD, []

    def more(self, seconds):
        self.s.settimeout(max(seconds, 0.05))
        try:
            b = self.s.recv(65536)
        except socket.timeout:
            return
        except ConnectionError:
            b = b""
        if not b:
            self.over = True
            return
        self.all += b
        while (end := self.all.find(b"\n", self.line)) >= 0:
            t = time.time() - self.began; self.lines.append((t, self.line, self.all[self.line:end]))
            self.timed.write(f"{t:8.1f} {self.all[self.line:end].decode(errors='replace').strip()}\n"); self.timed.flush()
            self.line = end + 1

    def until(self, pattern, what, seconds=None):
        """The first match behind the last one. A bad line before it is the fault."""
        seconds = seconds or LIMIT; end, r = time.time() + seconds, re.compile(pattern if isinstance(pattern, bytes) else re.escape(pattern.encode()))
        while True:
            m, bad = r.search(self.all, self.at), self.bad.search(self.all, self.at)
            if bad and (not m or bad.start() < m.start()):
                raise Fault(f"{bad[0].decode(errors='replace').strip()} (waiting for {what})")
            if m:
                self.at = m.end()
                return m
            if self.over:
                raise Fault(f"the machine ended before {what}")
            if time.time() > end:
                raise Fault(f"no {what} within {seconds} s; the last it said: {self.all[-200:]!r}")
            self.more(min(1.0, end - time.time()))

    def type(self, text):
        self.s.sendall(text if isinstance(text, bytes) else text.encode())

    def now(self):
        return time.time() - self.began

    def rest(self, seconds):
        """So long nothing is typed."""
        end = time.time() + seconds
        while (left := end - time.time()) > 0 and not self.over: self.more(min(1.0, left))

    def when(self, at):
        """The time of the line that byte `at` stands in."""
        return next((t for t, start, text in self.lines if start <= at <= start + len(text)), self.now())

    def ask(self, line, seconds=None):
        """A line at the shell, and what came until it was done. Its last command's status has to be 0."""
        self.asked = getattr(self, "asked", 0) + 1; mark = f"done-{self.asked}"; start = self.at
        self.type(line + f"; echo {mark} $status\r")
        m = self.until(BEGIN + mark.encode() + rb" (\d+)\r?\n", f"the end of `{line[:60]}`", seconds)
        if m[1] != b"0": raise Fault(f"`{line[:90]}` ended with {m[1].decode()}: {self.all[start:m.start()][-200:]!r}")
        return self.all[start:m.start() + 1]


def plain(b):
    return re.sub(CODE, b"", b).replace(b"\r", b"\n")


def login(c, rec):
    start, ends = c.at, []
    card = rb"warden: cardfs pid=(\d+) up \(READY\) -> serving /srv/card" + (b"" if rec["case"] == "trial" else rb" with board-owner pid=(\d+)") + rb"\r?\n"
    for line, what in ((rb"warden: power-key pid=\d+ up \(READY\) without a button\r?\n", "the keeper of a shutdown"), (card, "the card's server"), ("joey: warden resident (keeps no compositor)", "a Warden that stays")):
        c.at = start; m = c.until(line, what); ends.append(m.end())
        if line is card: rec["ready"] = c.when(m.start()); rec["pids"] = [int(x) for x in m.groups()]
    if rec["case"] != "trial":
        c.at = start; got = c.until(rb"board-owner: QEMU ONLY: the firmware is made up, Scenario\(([^\r\n]*)\)\r?\n", "the owner's scenario")[1].decode()
        want = "None" if rec["case"] not in PLAYS else f"Some(({rec['n']}, {PLAYS[rec['case']].capitalize()}))"
        if got != want: raise Fault(f"the owner plays {got}, wanted was {want}")
    c.at = max(ends)
    c.until("Thylacine login: ", "a login"); c.type("michael\r")
    c.until("password: ", "the password's question"); c.type("correct-horse-battery-staple-v1\r")
    c.until("Thylacine textual shell", "the shell"); time.sleep(2); rec["shell"] = c.now()


def alive(c, *names):
    """The PID of each of these programs, from ps. Each has to be there once."""
    text = plain(c.ask("ps --color=never --beacon=never", 120)); pids = []
    for name in names:
        rows = re.findall(rb"\n *(\d+) +\d+ +" + name.encode() + rb" +ALIVE ", text)
        if len(rows) != 1: raise Fault(f"{name} is alive {len(rows)} times in ps")
        pids.append(int(rows[0]))
    return pids


def there(c, rec, *more):
    """The PIDs of the card's server, its owner, the notice and `more`, and the first two are those that the Warden named."""
    pids = alive(c, "cardfs", "board-owner", "card-notice", *more)
    if pids[:2] != rec["pids"]: raise Fault(f"the Warden named {rec['pids']}, and ps has {pids}")
    return pids


def open_panel(c, right, name):
    """The trusted panel, open over a request. When it asked for the key."""
    c.type(f"imperium {right}\r"); c.until("as pid", "the request"); c.type(b"\x01b"); m = c.until(rb"CONFERRING IMPERIUM|nothing pending|imperium: not eligible|imperium DENIED", "the panel")
    if m[0] != b"CONFERRING IMPERIUM": raise Fault(f"no imperium for this user: {m[0].decode()}")
    c.until(name, "the right on it"); c.until("imperium key: ", "the key's question"); return c.now()


def close_panel(c):
    """The key, the verdict, and the person's last key, behind which the console is free. When the first and the last were typed."""
    keyed = c.now(); c.type("imperium-key-michael-v1\r"); c.until("Authority conferred to the requesting process.", "the verdict")
    closed = c.now(); c.type("\r"); return keyed, closed


def elevated(c, right=None, name=None):
    """An elevated shell; without a right the one that the closed panel has given."""
    if right: open_panel(c, right, name); close_panel(c)
    c.until("Thylacine textual shell", "the elevated shell"); time.sleep(2)


def ahead(c):
    """How far the guest's clock is ahead of ours, at the least and at the most: `date` read it between the typing and the answer."""
    typed = c.now(); g = int(re.search(rb"\n(\d+)\n", plain(c.ask("date +%s")))[1]); return g - c.now(), g + 1 - typed


def filler(c, rec):
    """In SOON seconds the log that the kernel keeps under a panel gets full. DIR/filled has the guest's clock before that and behind it."""
    c.ask(f"echo 'sleep {SOON}; date +%s > $1; board-owner fill-log; date +%s >> $1' > {rec['dir']}/filler"); c.type(f"ut {rec['dir']}/filler {rec['dir']}/filled &\r")


def full(c, at):
    """Behind the panel, which was let go at `at`: what was kept stands before the first word of the Warden's, the owner's or the notice's. So much that none of these had room: each had to wait."""
    word = re.compile(rb"warden: |board-owner: |" + re.escape(WORDS)).search(c.all, at); fills = list(re.compile(rb"fill \d{3} \.+\r?\n").finditer(c.all, at, word.start() if word else at))
    n = len(c.all[fills[0].start():fills[-1].end()].replace(b"\r", b"")) if fills else 0
    if n < KEPT - FILL: raise Fault(f"the kernel's log was not full under the panel: {n} bytes stand before the first word")
    return n


def big(folder, to):
    """The lines that make the big file of $k: a hundred numbers with k in front, 512 times, so about 200 to 256 KB in which no 4 KB are like the next. (Not seq alone: a program writes line by line, and each is a request.)"""
    a, b = f"{folder}/a", f"{folder}/b"; eight = lambda x, y: "cat" + f" {x}" * 8 + f" > {y}"
    return [f"seq $k^00 $k^99 > {a}", eight(a, b), eight(b, a), eight(a, to)]


def writer(case, says):
    """The program that writes: `ut FILE DIR SECOND`. K I and the guest's clock at the end of DIR/lines, K I at the end of SECOND, and behind each eight of them DIR/big-K, whose content follows from K.
    It says a number when it has been written, and ends at the first failure, as each script does. (No try: its catch looks at the last command alone, OPEN-BUGS 2026-12-29.)"""
    say = "echo w $k $i; " if says else ""; told = "; echo b $k" if says else ""
    return (f"for (k in $(seq 1 999)) {{ for (i in $(seq 1 8)) {{ echo $k $i $(date +%s) >> $1^/lines; echo $k $i >> $2; {say}sleep 1 }}; "
            + "; ".join(big("$1^", "$1^/big-^$k")) + told + " }")


def begin(c, rec, says, second):
    rec["dir"], rec["second"] = f"{HOME}/own-{rec['case']}-{rec['id']}", second
    second = second or f"{rec['dir']}/second"; rec["second"] = second
    if second.startswith(CUT): rec["before"], rec["bytes"] = len(numbers(c.ask(f"cat {second}"), 2)), size(c, second)
    c.ask(f"mkdir {rec['dir']}; echo '{writer(rec['case'], says)}' > {rec['dir']}/writer")
    return f"ut {rec['dir']}/writer {rec['dir']} {second}"


def said(c, start, until):
    """What the writer said before `until`, and when: ([(t, k, i)], [(t, k)]). From the background its line may stand right behind a prompt, whose last code moves the cursor."""
    w, b = [], []
    for t, at, text in c.lines:
        if at < start or t > until: continue
        text = re.sub(CODE + rb"|\r", b"\n", text).rstrip(b"\n").split(b"\n")[-1]
        if m := re.fullmatch(rb"w (\d+) (\d+)", text): w.append((t, int(m[1]), int(m[2])))
        elif m := re.fullmatch(rb"b (\d+)", text): b.append((t, int(m[1])))
    return w, b


def numbers(text, fields):
    return [tuple(map(int, l.split())) for l in plain(text).split(b"\n") if re.fullmatch(rb"\d+(?: \d+){%d}" % (fields - 1), l)]


def nth(k, i):
    """The how manyeth of the writer's numbers K I is."""
    if k < 1 or not 1 <= i <= 8: raise Fault(f"{k} {i} is no number of the writer's")
    return (k - 1) * 8 + i


def size(c, path):
    got = re.search(rb"\n *(\d+) *\n", plain(c.ask(f"cat {path} | wc -c")))
    if not got: raise Fault(f"no size of {path}")
    return int(got[1])


def look(c, old):
    """What an earlier start wrote, as this start's guest reads it."""
    need, last, needbig = old["need"], old["last"], old["needbig"]; name = f"{old['case']}'s"
    for path, fields in ((old["dir"] + "/lines", 3), (old["second"], 2)):
        text = plain(c.ask(f"cat {path}")); rows = numbers(text, fields)
        whole = size(c, path) - sum(len(" ".join(map(str, r))) + 1 for r in rows)          # what is in it beside the rows, seen or not
        if path.startswith(CUT): whole += sum(len(" ".join(map(str, r))) + 1 for r in rows[:old["before"]]) - old["bytes"]; rows = rows[old["before"]:]
        got = [nth(r[0], r[1]) for r in rows]
        if got != list(range(1, len(got) + 1)): raise Fault(f"{name} {path}: the numbers are not one behind the other: {got[:3]} ... {got[-5:]}")
        if fields == 3:
            if (times := [r[2] for r in rows]) != sorted(times): raise Fault(f"{name} {path}: the writer's clock went back")
            if until := old.get("until"):        # nobody said a number there, and the clock says what has to be there
                if not rows or times[-1] < until: raise Fault(f"{name} {path}: the last of {len(rows)} lines is of {times[-1:]}, and one of {until:.1f} has to be there")
                need = sum(x < until for x in times); needbig = rows[need - 1][0] - 1 if need else 0
        if len(got) < need: raise Fault(f"{name} {path}: {len(got)} lines, and number {need} was said more than {OLD:.0f} s before the end")
        if last and len(got) > last + 1: raise Fault(f"{name} {path}: {len(got)} lines, and the last that was said is {last}")
        torn = [l for l in text.split(b"\n") if re.match(rb"\d", l) and not re.fullmatch(rb"\d+(?: \d+){%d}" % (fields - 1), l) and not l.startswith(b"done-")]
        if torn: raise Fault(f"{name} {path}: a line that is none: {torn[:2]}")
        if whole: raise Fault(f"{name} {path}: {whole} bytes more than its lines have")
        print(f"{name} {path}: {len(got)} lines, {need} needed, {last} said", flush=True)
    if needbig:
        text = plain(c.ask(f"for (k in $(seq 1 {needbig})) {{ {' && '.join(big('/tmp', '/tmp/want'))} && cmp /tmp/want {old['dir']}/big-^$k && echo whole $k || echo broken $k }}"))
        whole = [int(k) for k in re.findall(rb"\nwhole (\d+)(?=\n)", text)]
        if whole != list(range(1, needbig + 1)): raise Fault(f"{name} big files: whole are {whole} of 1 to {needbig}: {text[-200:]!r}")
        print(f"{name} big files: {needbig} of {needbig} whole, {old['lastbig']} said", flush=True)
    c.ask(f"cat {old['dir']}/* | wc -c")


def ending(c):
    """`fshalt` at an elevated shell: each step, the slot's last word, and the machine is off."""
    c.type("fshalt\r"); start = None
    for step in STEPS:
        m = c.until(re.escape(step) + rb"\r?\n", step.decode()); start = m.start() if start is None else start
    end = time.time() + 60
    while not c.over:
        if time.time() > end: raise Fault("the machine said that it switches off, and is on a minute later")
        c.more(1)
    tail = c.all[start:] + b"\n"
    if bad := BAD.search(tail): raise Fault(f"{bad[0].decode(errors='replace').strip()} (while it switched off)")
    told = [(m.start(), m[1]) for m in re.finditer(rb"(?<=\n)cardfs: the pool's file is closed: ([^\r\n]*)[\r\n]", c.all)]
    if len(told) != 1 or not re.fullmatch(rb"no request had to be repeated, at \d+ kHz at most over 4 line\(s\)", told[0][1]) or not start < told[0][0] < c.all.rfind(STEPS[-1]):
        raise Fault(f"the last word of the card's server at a shutdown is {told}")
    if b"Thylacine login: " in tail: raise Fault("a login was offered while the machine shut down")


def took(c, since, until):
    """What the owner said between these two times of how long an answer took, in milliseconds."""
    return [int(m[1]) for t, _, text in c.lines if since <= t < until and (m := re.search(rb"board-owner: the firmware took (\d+) ms for an answer", text))]


def late(c, rec):
    pids = there(c, rec); c.type(begin(c, rec, False, None) + " &\r"); c.rest(40)
    filler(c, rec); one = ahead(c); opened = open_panel(c, "power", "CAP_POWER"); c.rest(HOLD); keyed, closed = close_panel(c); elevated(c); two = ahead(c)
    before, after = opened + max(one[1], two[1]), keyed + min(one[0], two[0])        # from the key's question to the key alone, and only what surely lies between them
    if after - before < HOLD - 8: raise Fault(f"of the panel's {keyed - opened:.0f} s only {after - before:.0f} s are sure: the clocks {one}, {two}")
    if (now := there(c, rec)) != pids: raise Fault(f"before the panel {pids}, behind it {now}")
    early, under, behind = took(c, 0, opened), took(c, opened, closed), took(c, closed, c.now() + 1)
    if not early or max(early) < 2500: raise Fault(f"no answer was late: {early}")
    if under: raise Fault(f"the owner's word came through the open panel: {under}")
    if not behind or max(behind) <= max(early): raise Fault(f"the owner had nothing to say while the panel was open: {max(early)} ms before, {behind} behind")
    filled = [r[0] for r in numbers(c.ask(f"cat {rec['dir']}/filled"), 1)]
    if len(filled) != 2 or filled[1] < int(after) or after - filled[0] < FULL: raise Fault(f"the kernel's log was not full for {FULL} s under the panel: {filled}, and the key came at {after:.1f}")
    rows = numbers(c.ask(f"cat {rec['dir']}/lines"), 3); times = [r[2] for r in rows]; gaps = [b - a for a, b in zip(times, times[1:])]
    over = [t for t in times if before <= t <= after]; inside = [b - a for a, b in zip(times, times[1:]) if b >= before and a <= after]
    if len(gaps) < 8: raise Fault(f"the writer has written {len(rows)} lines")
    usual = statistics.median(gaps); print(f"the panel: {keyed - opened:.1f} s from the question to the key, {after - before:.1f} s of them sure, {len(over)} lines in these, the longest gap {max(inside, default=None)} s; usual {usual} s, {len(rows)} lines", flush=True)
    print(f"the longest answer: {max(early)} ms before the panel, {max(behind)} ms behind it; the log was full for {after - filled[0]:.0f} s", flush=True)
    if not inside or max(inside) > max(8, 4 * usual) or len(over) < (after - before) / (4 * max(usual, 1)): raise Fault(f"the writer stood still under the panel: {inside}")
    rec["need"], rec["last"], rec["needbig"], rec["lastbig"] = nth(*rows[-1][:2]), 0, rows[-1][0] - 1, 0
    ending(c); return True


def gone(c, rec, start, card, panel=None):
    """Behind the writer's start: the loss, the sentence once, no byte for the card behind it. Then what has to be there is written down. `panel`: when it was opened, keyed and let go, where that stands in the text, and how far the guest's clock is ahead."""
    case = rec["case"]; c.bad = re.compile(NEVER); m = c.until(rb"\n" + re.escape(WORDS) + rb"\r*\n", "the sentence", int(rec["n"] / rec["rate"]) + 60 if rec["n"] and not panel else 30)
    sentence = c.when(m.start() + 1); c.rest(QUIET)
    if bad := c.bad.search(c.all, c.at): raise Fault(f"{bad[0].decode(errors='replace').strip()} (behind the sentence)")
    if c.over: raise Fault("the machine ended behind the sentence")
    if (n := c.all.count(WORDS)) != 1: raise Fault(f"the sentence stands there {n} times")
    last = card.stat().st_mtime - c.began; what, bound = CAUSE[case]
    news = [(c.when(m.start()), m) for m in re.finditer(rb"warden: lost cardfs pid=(\d+) [^\r\n]*", c.all)]
    why = [(c.when(m.start(1)), *(x.decode() for x in m.groups())) for m in re.finditer(HEAD + rb"warden: slot watch ended \(owner pid=(\d+) ([^)\r\n]*)\): ([^\r\n]*)", c.all)]
    wrong = [(c.when(m.start()), m[1].decode()) for m in re.finditer(WRONG, c.all)]; words = [c.when(m.start()) for m in re.finditer(SLOT, c.all)]
    if [w for _, w in wrong] != [what] * (what is not None): raise Fault(f"the made-up firmware says that {[w for _, w in wrong]}, and it was to be {what}")
    # The owner's own word: under a panel over a full log it may be ended before it could say it, and then the Warden's reason stands for it.
    if len(words) != (case in ("high", "silent", "panel")) and not (panel and not words and why): raise Fault(f"the owner said {len(words)} times that the slot is not what it was")
    dead = [(c.when(m.start(1)), int(m[1])) for m in re.finditer(rb"\njoey: DAEMON EXITED: warden pid=(\d+) signal=9\r?\n", c.all)]
    if [pid for _, pid in dead] != [rec.get("warden")] * (case == "killed"): raise Fault(f"joey's line of the Warden's end is {dead}, and it was {rec.get('warden')}")
    cause = panel["closed"] if panel else dead[0][0] if dead else wrong[0][0]; first = min([sentence, *(t for t, *_ in news), *(w[0] for w in why), *words, *(t for t, _ in dead)])
    ends = re.findall(HEAD + rb"warden: \S+ pid=(\d+) exited", c.all)
    if ends not in ([], [b"%d" % rec["pids"][1]]): raise Fault(f"the Warden names children that ended: {ends}, and its owner was {rec['pids'][1]}")
    if case == "killed":
        if news: raise Fault(f"a Warden that is dead said {news[0][1][0]}")
        if cause - rec["typed"] > 5: raise Fault(f"the Warden was dead {cause - rec['typed']:.1f} s behind the order")
    elif [m[0].rstrip() for _, m in news] != [b"warden: lost cardfs pid=%d code=Some(73) signal=None. Both disks unavailable until restart" % rec["pids"][0]]: raise Fault(f"the Warden's line of the loss is {[m[0] for _, m in news]}, and the server was {rec['pids'][0]}")
    if len(why) != c.all.count(b"slot watch ended") or len(why) > (case != "killed") or (case == "stuck" and not why) or not all(p == str(rec["pids"][1]) and re.fullmatch(FATE[case], f"{f}: {r}") for _, p, f, r in why):
        raise Fault(f"why the Warden's look at the slot ended: {[w[1:] for w in why]}, and its owner was {rec['pids'][1]}")
    if why and c.all.index(b"slot watch ended") > c.all.index(b"warden: lost cardfs"): raise Fault("the Warden gave its reason behind the loss")
    w, b = said(c, start, sentence)
    print(f"{case}: the cause at {cause:.1f} s, the last write to the card {last - cause:+.1f} s, the sentence {sentence - cause:+.1f} s; {len(w)} lines and {len(b)} big files said", flush=True)
    if sentence - cause > bound: raise Fault(f"the sentence came {sentence - cause:.1f} s behind the cause, and {bound} s are at once")
    if last > sentence: raise Fault(f"the card was written {last - sentence:.1f} s behind the sentence")
    rec["loss"], rec["sentence"], rec["lastwrite"] = first, sentence, last
    if panel:
        print(f"the panel: open for {panel['keyed'] - panel['opened']:.1f} s, the last write to the card {last - panel['opened']:.1f} s behind its opening; {full(c, panel['at'])} bytes of the log were kept", flush=True)
        if last > panel["keyed"] - OLD: raise Fault(f"the card was written {panel['keyed'] - last:.1f} s before the key alone")
        if last < panel["due"] - OLD: raise Fault(f"the card was quiet {panel['due'] - last:.1f} s before the slot was to be lost")
        rec["need"], rec["last"], rec["needbig"], rec["lastbig"], rec["until"] = 0, 0, 0, 0, last + panel["ahead"][0] - OLD; return False
    if first - last > OLD: raise Fault(f"nobody has written to the card in the last {first - last:.1f} s before the loss")
    old, oldbig = [nth(k, i) for t, k, i in w if t < first - OLD], [k for t, k in b if t < first - OLD]
    if [nth(k, i) for _, k, i in w] != list(range(1, len(w) + 1)): raise Fault("the writer's numbers on the console are not one behind the other")
    if len(old) < 8 or not oldbig: raise Fault(f"too early: {len(old)} lines and {len(oldbig)} big files are older than {OLD:.0f} s")
    if w[-1][0] < first - 8: raise Fault(f"the writer's last word was {first - w[-1][0]:.1f} s before the loss: it had stopped by itself")
    if case == "high": rec["rate"] = rec["n"] / (first - rec["ready"])
    rec["need"], rec["last"], rec["needbig"], rec["lastbig"] = old[-1], len(w), oldbig[-1], b[-1][1]
    return False                    # QEMU goes on, and is ended from outside: the power is cut


def fault(c, rec, card):
    there(c, rec); elevated(c, "dac", "CAP_DAC_OVERRIDE"); line = begin(c, rec, True, f"{CUT}/{SYSTEM[rec['case']]}")
    start = len(c.all); rec["writes"] = c.now(); c.type(line + "\r"); return gone(c, rec, start, card)


def panel(c, rec, card):
    """The panel is opened OPEN seconds before the slot is lost. Nobody can say anything then: that the card is quiet has to be enough for the key.
    The panel waits a minute for it, so the last write comes at most some fourteen seconds behind the loss, or the key is not typed at all. And a card that got quiet long before the loss was not stopped by it."""
    there(c, rec); line = begin(c, rec, False, None); start = len(c.all); rec["writes"] = c.now(); c.type(line + " &\r"); due = rec["ready"] + rec["n"] / rec["rate"]
    if due - OPEN - c.now() < 25: raise Fault(f"too early: the slot is lost {due - c.now():.0f} s behind the writer's start")
    c.rest(due - OPEN - c.now()); filler(c, rec); one = ahead(c); opened = open_panel(c, "power", "CAP_POWER")
    while (last := card.stat().st_mtime - c.began) < opened or c.now() - last < OLD + 1:
        if c.over: raise Fault("the machine ended under the panel")
        if c.now() - opened > 50: raise Fault(f"the card is written while the panel is open, or was not at all: the last time {last - opened:+.1f} s from its opening, and the slot was to be lost at {due - opened:+.1f} s")
        c.rest(0.5)
    keyed, closed = close_panel(c); return gone(c, rec, start, card, {"opened": opened, "keyed": keyed, "closed": closed, "at": c.at, "ahead": one, "due": due})


def killed(c, rec, card):
    rec["warden"] = there(c, rec, "warden")[3]
    elevated(c, "kill", "CAP_KILL"); line = begin(c, rec, True, None); start = len(c.all); rec["writes"] = c.now(); c.type(line + " &\r"); c.rest(60)
    if bad := c.bad.search(c.all, c.at): raise Fault(f"{bad[0].decode(errors='replace').strip()} (before the kill)")
    rec["typed"] = c.now(); c.type(f"echo kill > /proc/{rec['warden']}/ctl\r"); return gone(c, rec, start, card)


def trial(c, rec):
    lines = pathlib.Path(os.environ["TYPED"]).read_text().splitlines(); other = never = 0
    for line in lines:
        t = time.time(); c.type(line + "\r"); c.type("echo trial-end $status\r")
        try: m = c.until(BEGIN + rb"trial-end (\d+)\r?\n", f"the end of `{line[:50]}`", 120); other += m[1] != b"0"; print(f"== {line[:300]}\n   status {m[1].decode()}, {time.time() - t:.1f} s", flush=True)
        except Fault as e: never += 1; print(f"== {line[:300]}\n   {e}", flush=True); c.type(b"\x03"); time.sleep(1)
    rec["done"], rec["never"] = f"{len(lines)} lines, {other} with another status than 0, {never} without an end", never; return False


def run(b, case, a, rec, chain):
    """One start."""
    size = a["ramfs"].stat().st_size; toks, reserve = b.fdt.decode(case.blob(b.scanned(), False)); t = list(toks); kind = rec["case"]
    props = [("linux,initrd-start", struct.pack(">I", AT)), ("linux,initrd-end", struct.pack(">I", AT + size)), ("thylacine,qemu-card", b""),
             ("bootargs", b"thylacine.smp thylacine.serial-sak=1 thylacine.system-disk=card/2 thylacine.pool-disk=card/3\0")]
    if kind != "trial": props += [("thylacine,qemu-owner", b""), ("thylacine,owner-scenario", (f"{PLAYS[kind]}-after={rec['n']}" if kind in PLAYS else "good").encode() + b"\0")]
    for name, value in props: b.prop(t, "chosen", name, value)
    out = a["out"]; (out / "tree").write_bytes(b.fdt.encode(t, reserve))
    with tempfile.TemporaryDirectory() as d, (out / "qemu").open("wb") as log, (out / "timed").open("w") as timed:
        s = pathlib.Path(d)
        vm = subprocess.Popen(["qemu-system-aarch64", "-M", "raspi4b", "-kernel", str(a["tree"] / "build/kernel/thylacine.bin"), "-display", "none", "-monitor", "none", "-S",
            "-chardev", f"socket,id=wire,path={s / 'w'},server=on,wait=off,mux=on,logfile={out / 'said'}", "-serial", "chardev:wire", "-gdb", f"unix:{s / 'g'},server=on,wait=off",
            "-drive", f"if=none,id=card,format=raw,file={a['card']}" + (",snapshot=on" if kind == "trial" else ""), "-device", "sd-card,drive=card,bus=/generic-sdhci/sd-bus",
            "-device", f"loader,file={out / 'tree'},addr={case.tree:#x},force-raw=on", "-device", f"loader,file={a['ramfs']},addr={AT:#x},force-raw=on"], stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
        try:
            began = time.time(); wire = b.Lines(s / "w", began + 30); b.Debugger(s / "g", began + 30).start(case.x0, case.entry)
            c = Console(wire.s, timed, time.time())
            if whole(c, rec, chain, a["card"]):       # it switched itself off
                try: code = vm.wait(30)
                except subprocess.TimeoutExpired: raise Fault("the console is closed, and QEMU has not ended")
                if code: raise Fault(f"QEMU ended with {code}, not by the guest's own end")
            print(f"{kind}: {c.now():.0f} s in all, the shell at {rec.get('shell', 0):.0f} s, the server ready at {rec.get('ready', 0):.0f} s", flush=True)
        finally:
            vm.kill(); vm.wait()


def whole(c, rec, chain, card):
    login(c, rec)
    if rec["case"] == "trial": return trial(c, rec)
    for old in passed(chain): look(c, old)
    if rec["case"] == "late": return late(c, rec)
    if rec["case"] in ("killed", "panel"): return {"killed": killed, "panel": panel}[rec["case"]](c, rec, card)
    if rec["case"] in ("last", "first"):
        n = 40_000_000; got = plain(c.ask(f"cat /bin/* | head -c {n} | wc -c"))
        if not re.search(rb"\n *%d *\n" % n, got): raise Fault(f"a long read: {got[-80:]!r}")
        elevated(c, "power", "CAP_POWER"); alive(c, "cardfs", "board-owner", "card-notice"); ending(c); return True
    return fault(c, rec, card)


def passed(chain):
    return [old for old in chain if "failed" not in old]


def reckon(chain):
    """N, and the answers in a second that it is reckoned with: so many that WRITE seconds of writing come before the fault. A start begins to write later than the one before, since it looks at that one too."""
    rate = next((old["rate"] for old in reversed(chain) if "rate" in old), RATE)
    if not (chain := passed(chain)): return 0, rate
    old = chain[-1]; return int((max(old.get("writes", 0), old["shell"]) + LOOK + WRITE - old["ready"]) * rate), rate


def digest(path):
    with path.open("rb") as f: return hashlib.file_digest(f, "sha256").hexdigest()


def main():
    if len(sys.argv) not in (7, 8): sys.exit(__doc__)
    a = dict(zip(("tree", "ramfs", "out", "card", "chain"), (pathlib.Path(x).resolve() for x in sys.argv[1:6]))); kind = sys.argv[6]
    if kind not in (*PLAYS, "first", "killed", "last", "trial"): sys.exit(__doc__)
    if not a["card"].is_file(): sys.exit(f"{a['card']} is no file: the time of its last write is what is looked at")
    chain = json.loads(a["chain"].read_text()) if a["chain"].exists() else []; n, rate = reckon(chain)
    n = int(sys.argv[7]) if len(sys.argv) > 7 else 2 if kind == "late" else n if kind in PLAYS else 0
    if kind in PLAYS and not n: sys.exit("no start before, so N has to be given")
    sums = {"kernel": digest(a["tree"] / "build/kernel/thylacine.bin"), "archive": digest(a["ramfs"]), "judge": digest(pathlib.Path(__file__))}; rec = {"case": kind, "n": n, "rate": rate, "id": int(time.time()) % 100000, **sums}
    if other := [old["case"] for old in chain if any(old.get(x) != sums[x] for x in sums)]: sys.exit(f"another kernel, archive or judge in {other}: that is no chain")
    write = lambda *more: a["chain"].write_text(json.dumps([*chain, *more], indent=1)) if kind != "trial" else None
    sys.path.insert(0, str(a["tree"] / "tools")); spec = importlib.util.spec_from_file_location("bb", a["tree"] / "tools/board-boots.py"); b = importlib.util.module_from_spec(spec); sys.modules["bb"] = b; spec.loader.exec_module(b)
    a["out"].mkdir(); print(f"{kind}, N {n} at {rate:.2f} a second, {len(chain)} starts before", flush=True)
    write({"case": kind, "failed": "it was cut off", **sums})
    try: run(b, b.CASES["pi4"], a, rec, chain)
    except (Fault, OSError) as e:
        write({"case": kind, "failed": str(e), **sums}); print(f"BOARD-OWNER FAIL {kind} {e}"); return 1
    if kind == "trial": print(f"BOARD-OWNER DONE trial: {rec['done']}"); return bool(rec["never"])
    write(*[rec] * (kind not in ("first", "last")))
    print(f"BOARD-OWNER PASS {kind} {' '.join(f'{x} {sums[x]}' for x in sums)} behind {' '.join('FAILED:' * ('failed' in old) + old['case'] for old in chain) or 'nothing'}"); return 0


if __name__ == "__main__":
    sys.exit(main())
