#!/usr/bin/env python3
"""One start of QEMU's Raspberry Pi 4 whose Warden trusts a made-up owner of the board, over a card that is WRITTEN to.

usage: tools/board-owner-boots.py TREE RAMFS OUT CARD CHAIN CASE [N]

docs/BOARD-STORAGE-DESIGN.md 12, "How it is seen". CHAIN is a JSON list that each start reads and adds to: what the starts
before had on the disk is looked at first, by this one's guest. So the starts of a chain follow each other over one CARD.

first    good answers from a fresh pool and with joey's boot tests, which give the user the right to imperium; then as `last`
late     each answer takes 2.5 s; a program writes in the background while the trusted panel of `imperium power` stands open
         for HOLD seconds; nothing may be stopped; `fshalt`
high, silent, stuck   the fault comes behind N good answers, while a program writes in front: the sentence, once, and no byte
         reaches the card behind it; then the power is cut. N is reckoned from the start before where none is given
killed   good answers; the Warden is killed while a program writes; the same, and the Warden says nothing of it
last     good answers, a long read, `fshalt`
trial    a login, and the lines of the file that TYPED names, one after the other; the card is not written

RAMFS is a ci image in which /bin/warden is usr/warden/examples/qemu-owner-card and /bin/board-owner is usr/board-owner/examples/
qemu-owner; a joey without the boot tests (THYLA_BOOT_PROBES) saves ten minutes in every case but `first`. TREE has
build/kernel/thylacine.bin and tools/board-boots.py. QEMU has the board's random number generator from 11.2 on. For an older one the
kernel has to be built to do without: such a kernel, and these two examples, must never get to a real board.

"No byte behind it" is the time of the image's last write against the time at which this program read the sentence: a write
in the moment between the guest's print and that reading would not be seen.

OUT/said, OUT/timed (seconds since the first instruction), OUT/qemu. The last line is "BOARD-OWNER PASS case" or "BOARD-OWNER FAIL case why".
Not a tools/test-*.py: the host checkers' gate would start its guests. Its own test is tools/test-board-owner-boots.py."""
import importlib.util, json, os, pathlib, re, socket, statistics, struct, subprocess, sys, tempfile, time

AT = 0x10000000
WORDS = b"Both disks are unavailable until restart. Unsaved changes may be lost."
STEPS = [b"shutdown: a program asked for it", b"shutdown: switching off: ending the sessions", b"shutdown: every session has ended",
         b"shutdown: the file server is saving", b"shutdown: everything is saved", b"shutdown: the file server has stopped", b"power: switching off"]
HOME, CUT = "/home/michael", "/var/lib/power-cut"
SYSTEM = {"high": "early", "silent": "late", "stuck": "synced"}       # the system's own file of each cut: the kernel holds its bytes back for a second, and a home's not
THEN = {"late": "Late", "high": "High", "silent": "Silent", "stuck": "Stuck"}
TOLD = {"high": rb"board-owner: the slot is not what it was, so the card's server has to end", "silent": rb"board-owner: the slot is not what it was, so the card's server has to end"}
FATE = {"stuck": "stop requested: board deadline expired", "killed": "", **dict.fromkeys(("high", "silent"), "(?:stop requested|exited|reaped): owner closed stdout(?: before SAME)?")}    # what the Warden may say of its owner behind a loss; behind a silent end of the pipe it says nothing when it has reaped it first
LIMIT, HOLD, QUIET, OLD, WRITE = int(os.environ.get("LIMIT", 900)), 30, 20, 10.0, 90    # OLD: what was said longer than this before the loss has to be there. WRITE: seconds of writing that N is reckoned for
BEGIN = rb"[\r\n](?:\x1b\[[0-9;?]*[A-Za-z])*"
EXTINCT = rb"EXTINCTION:[^\r\n]*[\r\n]"
NEVER = EXTINCT + rb"|power: the firmware refused|joey: card-notice did not start[^\r\n]*[\r\n]"
BAD = re.compile(NEVER + rb"|Both disks are unavailable[^\r\n]*[\r\n]|board-owner: (?!QEMU ONLY: the firmware is made up|the firmware took|(?:the clock's state|its measured rate|the selector's pin|its level): [0-9a-f]{8} answered)[^\r\n]*[\r\n]"
                 rb"|joey: DAEMON EXITED: warden[^\r\n]*[\r\n]|warden: (?:slot watch ended|cardfs pid=\d+ ended|lost cardfs|cannot track cardfs|card boot re|required cardfs|shutdown keeper disappeared|power-key gave up|child pid=\d+ exited)[^\r\n]*[\r\n]")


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

    def when(self, at):
        """The time of the line that byte `at` stands in."""
        return next((t for t, start, text in self.lines if start <= at <= start + len(text)), time.time() - self.began)

    def ask(self, line, seconds=None):
        """A line at the shell, and what came until it was done. Its last command's status has to be 0."""
        self.asked = getattr(self, "asked", 0) + 1; mark = f"done-{self.asked}"; start = self.at
        self.type(line + f"; echo {mark} $status\r")
        m = self.until(BEGIN + mark.encode() + rb" (\d+)\r?\n", f"the end of `{line[:60]}`", seconds)
        if m[1] != b"0": raise Fault(f"`{line[:90]}` ended with {m[1].decode()}: {self.all[start:m.start()][-200:]!r}")
        return self.all[start:m.start() + 1]


def plain(b):
    return re.sub(rb"\x1b\[[0-9;?]*[A-Za-z]", b"", b).replace(b"\r", b"\n")


def login(c, rec):
    start, ends = c.at, []
    card = rb"warden: cardfs pid=(\d+) up \(READY\) -> serving /srv/card" + (b"" if rec["case"] == "trial" else rb" with board-owner pid=(\d+)") + rb"\r?\n"
    for line, what in ((rb"warden: power-key pid=\d+ up \(READY\) without a button\r?\n", "the keeper of a shutdown"), (card, "the card's server"), ("joey: warden resident (keeps no compositor)", "a Warden that stays")):
        c.at = start; m = c.until(line, what); ends.append(m.end())
        if line is card: rec["ready"] = c.when(m.start()); rec["pids"] = [int(x) for x in m.groups()]
    if rec["case"] != "trial":
        c.at = start; got = c.until(rb"board-owner: QEMU ONLY: the firmware is made up, Scenario\(([^\r\n]*)\)\r?\n", "the owner's scenario")[1].decode()
        want = "None" if rec["case"] not in THEN else f"Some(({rec['n']}, {THEN[rec['case']]}))"
        if got != want: raise Fault(f"the owner plays {got}, wanted was {want}")
    c.at = max(ends)
    c.until("Thylacine login: ", "a login"); c.type("michael\r")
    c.until("password: ", "the password's question"); c.type("correct-horse-battery-staple-v1\r")
    c.until("Thylacine textual shell", "the shell"); time.sleep(2); rec["shell"] = time.time() - c.began


def alive(c, *names):
    """The PID of each of these programs, from ps. Each has to be there once."""
    text = plain(c.ask("ps --color=never --beacon=never", 120)); pids = []
    for name in names:
        rows = re.findall(rb"\n *(\d+) +\d+ +" + name.encode() + rb" +ALIVE ", text)
        if len(rows) != 1: raise Fault(f"{name} is alive {len(rows)} times in ps")
        pids.append(int(rows[0]))
    return pids


def elevated(c, right, name, hold=0):
    c.type(f"imperium {right}\r"); c.until("as pid", "the request"); c.type(b"\x01b"); m = c.until(rb"CONFERRING IMPERIUM|nothing pending|imperium: not eligible|imperium DENIED", "the panel")
    if m[0] != b"CONFERRING IMPERIUM": raise Fault(f"no imperium for this user: {m[0].decode()}")
    c.until(name, "the right on it"); c.until("imperium key: ", "the key's question")
    opened = c.when(c.at); end = time.time() + hold
    while time.time() < end and not c.over: c.more(1)
    keyed = time.time() - c.began; c.type("imperium-key-michael-v1\r"); c.until("Authority conferred to the requesting process.", "the verdict"); c.type("\r")
    c.until("Thylacine textual shell", "the elevated shell"); time.sleep(2); return opened, keyed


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
        text = re.sub(rb"\x1b\[[0-9;?]*[A-Za-z]|\r", b"\n", text).rstrip(b"\n").split(b"\n")[-1]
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


def late(c, rec):
    server, owner, _ = pids = alive(c, "cardfs", "board-owner", "card-notice")
    if [server, owner] != rec["pids"]: raise Fault(f"the Warden named {rec['pids']}, and ps has {pids}")
    if not re.search(rb"board-owner: the firmware took 2[5-9]\d\d ms for an answer", c.all): raise Fault("no answer was late")
    c.type(begin(c, rec, False, None) + " &\r"); end = time.time() + 40
    while time.time() < end and not c.over: c.more(1)
    def ahead():
        """How far the guest's clock is ahead of ours, at the least and at the most: `date` read it between the typing and the answer."""
        typed = time.time() - c.began; g = int(re.search(rb"\n(\d+)\n", plain(c.ask("date +%s")))[1]); return g - (time.time() - c.began), g + 1 - typed
    one = ahead(); opened, keyed = elevated(c, "power", "CAP_POWER", HOLD); two = ahead()
    before, after = opened + max(one[1], two[1]), keyed + min(one[0], two[0])        # from the key's question to the key alone, and only what surely lies between them
    if after - before < HOLD - 8: raise Fault(f"of the panel's {keyed - opened:.0f} s only {after - before:.0f} s are sure: the clocks {one}, {two}")
    if (now := alive(c, "cardfs", "board-owner", "card-notice")) != pids: raise Fault(f"before the panel {pids}, behind it {now}")
    rows = numbers(c.ask(f"cat {rec['dir']}/lines"), 3); times = [r[2] for r in rows]; gaps = [b - a for a, b in zip(times, times[1:])]
    over = [t for t in times if before <= t <= after]; inside = [b - a for a, b in zip(times, times[1:]) if b >= before and a <= after]
    if len(gaps) < 8: raise Fault(f"the writer has written {len(rows)} lines")
    usual = statistics.median(gaps); print(f"the panel: {keyed - opened:.1f} s from the question to the key, {after - before:.1f} s of them sure, {len(over)} lines in these, the longest gap {max(inside, default=None)} s; usual {usual} s, {len(rows)} lines", flush=True)
    if not inside or max(inside) > max(8, 4 * usual) or len(over) < (after - before) / (4 * max(usual, 1)): raise Fault(f"the writer stood still under the panel: {inside}")
    rec["need"], rec["last"], rec["needbig"], rec["lastbig"] = nth(*rows[-1][:2]), 0, rows[-1][0] - 1, 0
    ending(c); return True


def gone(c, rec, start, card):
    """Behind the writer's start: the loss, the sentence once, no byte for the card behind it. Then what has to be there is written down."""
    case = rec["case"]; c.bad = re.compile(NEVER); m = c.until(rb"\n" + re.escape(WORDS) + rb"\r*\n", "the sentence", int(rec["n"] * 1.3) + 120 if rec["n"] else 90)
    sentence = c.when(m.start() + 1); end = time.time() + QUIET
    while time.time() < end and not c.over: c.more(1)
    if bad := c.bad.search(c.all, c.at): raise Fault(f"{bad[0].decode(errors='replace').strip()} (behind the sentence)")
    if c.over: raise Fault("the machine ended behind the sentence")
    if (n := c.all.count(WORDS)) != 1: raise Fault(f"the sentence stands there {n} times")
    last = card.stat().st_mtime - c.began; news = [(c.when(m.start()), m) for m in re.finditer(rb"warden: lost cardfs pid=(\d+) [^\r\n]*", c.all)]
    why = [(c.when(m.start()), *(x.decode() for x in m.groups())) for m in re.finditer(rb"(?<=\n)warden: slot watch ended \(owner pid=(\d+) ([^)\r\n]*)\): ([^\r\n]*)", c.all)]
    first = min([sentence] + [t for t, _ in news] + [w[0] for w in why])
    if case in TOLD:
        found = [c.when(m.start()) for m in re.finditer(TOLD[case], c.all)]
        if len(found) != 1: raise Fault(f"the owner said {len(found)} times that the slot is not what it was")
        print(f"the owner's word at {found[0]:.1f} s, the sentence {sentence - found[0]:+.1f} s", flush=True); first = min(first, found[0])
        if sentence - found[0] > 5: raise Fault(f"the sentence came {sentence - found[0]:.1f} s behind the owner's word")
    ends = re.findall(rb"\nwarden: child pid=(\d+) exited", c.all)
    if ends not in ([], [b"%d" % rec["pids"][1]]): raise Fault(f"the Warden names children that ended: {ends}, and its owner was {rec['pids'][1]}")
    if case == "killed":
        if news: raise Fault(f"a Warden that is dead said {news[0][1][0]}")
        ends = re.findall(rb"\njoey: DAEMON EXITED: warden pid=(\d+) signal=9\r?\n", c.all)
        if ends != [b"%d" % rec["warden"]]: raise Fault(f"joey's line of the Warden's end is {ends}, and it was {rec['warden']}")
    elif [m[0].rstrip() for _, m in news] != [b"warden: lost cardfs pid=%d code=Some(73) signal=None. Both disks unavailable until restart" % rec["pids"][0]]: raise Fault(f"the Warden's line of the loss is {[m[0] for _, m in news]}, and the server was {rec['pids'][0]}")
    if len(why) != c.all.count(b"slot watch ended") or len(why) > (case != "killed") or (case == "stuck" and not why) or not all(p == str(rec["pids"][1]) and re.fullmatch(FATE[case], f"{f}: {r}") for _, p, f, r in why):
        raise Fault(f"why the Warden's look at the slot ended: {[w[1:] for w in why]}, and its owner was {rec['pids'][1]}")
    if why and c.all.index(b"slot watch ended") > c.all.index(b"warden: lost cardfs"): raise Fault("the Warden gave its reason behind the loss")
    w, b = said(c, start, sentence)
    print(f"{case}: the sentence at {sentence:.1f} s, the last write to the card at {last:.1f} s, {len(w)} lines and {len(b)} big files said", flush=True)
    if last > sentence: raise Fault(f"the card was written {last - sentence:.1f} s behind the sentence")
    old, oldbig = [nth(k, i) for t, k, i in w if t < first - OLD], [k for t, k in b if t < first - OLD]
    if [nth(k, i) for _, k, i in w] != list(range(1, len(w) + 1)): raise Fault("the writer's numbers on the console are not one behind the other")
    if len(old) < 8 or not oldbig: raise Fault(f"too early: {len(old)} lines and {len(oldbig)} big files are older than {OLD:.0f} s")
    if w[-1][0] < first - 8: raise Fault(f"the writer's last word was {first - w[-1][0]:.1f} s before the loss: it had stopped by itself")
    rec["need"], rec["last"], rec["needbig"], rec["lastbig"] = old[-1], len(w), oldbig[-1], b[-1][1]; rec["loss"], rec["sentence"], rec["lastwrite"] = first, sentence, last
    return False                    # QEMU goes on, and is ended from outside: the power is cut


def fault(c, rec, card):
    if (now := alive(c, "cardfs", "board-owner", "card-notice"))[:2] != rec["pids"]: raise Fault(f"the Warden named {rec['pids']}, and ps has {now}")
    elevated(c, "dac", "CAP_DAC_OVERRIDE"); line = begin(c, rec, True, f"{CUT}/{SYSTEM[rec['case']]}")
    start = len(c.all); rec["writes"] = time.time() - c.began; c.type(line + "\r"); return gone(c, rec, start, card)


def killed(c, rec, card):
    server, owner, _, rec["warden"] = alive(c, "cardfs", "board-owner", "card-notice", "warden")
    if [server, owner] != rec["pids"]: raise Fault(f"the Warden named {rec['pids']}, and ps has {[server, owner]}")
    elevated(c, "kill", "CAP_KILL"); line = begin(c, rec, True, None); start = len(c.all); c.type(line + " &\r"); end = time.time() + 60
    while time.time() < end and not c.over: c.more(1)
    if bad := c.bad.search(c.all, c.at): raise Fault(f"{bad[0].decode(errors='replace').strip()} (before the kill)")
    c.type(f"echo kill > /proc/{rec['warden']}/ctl\r"); return gone(c, rec, start, card)


def trial(c, rec):
    for line in pathlib.Path(os.environ["TYPED"]).read_text().splitlines():
        t = time.time(); c.type(line + "\r"); c.type("echo trial-end $status\r")
        try: m = c.until(BEGIN + rb"trial-end (\d+)\r?\n", f"the end of `{line[:50]}`", 120); print(f"== {line[:300]}\n   status {m[1].decode()}, {time.time() - t:.1f} s", flush=True)
        except Fault as e: print(f"== {line[:300]}\n   {e}", flush=True); c.type(b"\x03"); time.sleep(1)
    return False


def run(b, case, a, rec, chain):
    """One start."""
    size = a["ramfs"].stat().st_size; toks, reserve = b.fdt.decode(case.blob(b.scanned(), False)); t = list(toks); kind = rec["case"]
    props = [("linux,initrd-start", struct.pack(">I", AT)), ("linux,initrd-end", struct.pack(">I", AT + size)), ("thylacine,qemu-card", b""),
             ("bootargs", b"thylacine.smp thylacine.serial-sak=1 thylacine.system-disk=card/2 thylacine.pool-disk=card/3\0")]
    if kind != "trial": props += [("thylacine,qemu-owner", b""), ("thylacine,owner-scenario", (f"{kind}-after={rec['n']}" if kind in THEN else "good").encode() + b"\0")]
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
            print(f"{kind}: {time.time() - c.began:.0f} s in all, the shell at {rec.get('shell', 0):.0f} s, the server ready at {rec.get('ready', 0):.0f} s", flush=True)
        finally:
            vm.kill(); vm.wait()


def whole(c, rec, chain, card):
    login(c, rec)
    if rec["case"] == "trial": return trial(c, rec)
    for old in chain: look(c, old)
    if rec["case"] == "late": return late(c, rec)
    if rec["case"] == "killed": return killed(c, rec, card)
    if rec["case"] in ("last", "first"):
        n = 40_000_000; got = plain(c.ask(f"cat /bin/* | head -c {n} | wc -c"))
        if not re.search(rb"\n *%d *\n" % n, got): raise Fault(f"a long read: {got[-80:]!r}")
        elevated(c, "power", "CAP_POWER"); alive(c, "cardfs", "board-owner", "card-notice"); ending(c); return True
    return fault(c, rec, card)


def reckon(chain):
    """N: from the owner's first answer to where the start before began to write or had its shell, and WRITE more. An answer comes about every second."""
    if not chain: sys.exit("no start before, so N has to be given")
    old = chain[-1]; return int(max(old.get("writes", 0), old["shell"] + 60) - old["ready"]) + 30 + WRITE


def main():
    if len(sys.argv) not in (7, 8): sys.exit(__doc__)
    a = dict(zip(("tree", "ramfs", "out", "card", "chain"), (pathlib.Path(x).resolve() for x in sys.argv[1:6]))); kind = sys.argv[6]
    if kind not in (*THEN, "first", "killed", "last", "trial"): sys.exit(__doc__)
    chain = json.loads(a["chain"].read_text()) if a["chain"].exists() else []
    n = int(sys.argv[7]) if len(sys.argv) > 7 else 2 if kind == "late" else reckon(chain) if kind in THEN else 0
    rec = {"case": kind, "n": n, "id": int(time.time()) % 100000}
    sys.path.insert(0, str(a["tree"] / "tools")); spec = importlib.util.spec_from_file_location("bb", a["tree"] / "tools/board-boots.py"); b = importlib.util.module_from_spec(spec); sys.modules["bb"] = b; spec.loader.exec_module(b)
    a["out"].mkdir(); print(f"{kind}, N {n}, {len(chain)} starts before", flush=True)
    try: run(b, b.CASES["pi4"], a, rec, chain)
    except (Fault, OSError) as e:
        print(f"BOARD-OWNER FAIL {kind} {e}"); return 1
    if kind not in ("trial", "first", "last"): a["chain"].write_text(json.dumps(chain + [rec], indent=1))
    print(f"BOARD-OWNER PASS {kind}"); return 0


if __name__ == "__main__":
    sys.exit(main())
