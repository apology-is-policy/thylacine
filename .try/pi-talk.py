"""pi-talk.py TREE RAMFS OUT CARD [SECONDS]: QEMU's Raspberry Pi 4 with an SD card and somebody at its console (docs/BOARD-STORAGE-DESIGN.md).
Start 1: a login, what the card's server holds in memory before and after a long read, a line written and never synced, `fshalt` under an imperium, and the machine is off.
Start 2, from the same card: the line is there. CARD is written to. SECONDS bounds one wait. OUT/N.serial has everything the machine says, OUT/N.timed the same by the time.
TREE's kernel is the rehearsal's (pi-kernel.sh). The last line is "PI-TALK PASS" or "PI-TALK FAIL why"."""
import importlib.util, os, pathlib, re, socket, struct, subprocess, sys, tempfile, time
tree, ramfs, out, card = (pathlib.Path(a).resolve() for a in sys.argv[1:5])
LIMIT = int(sys.argv[5]) if len(sys.argv) > 5 else 600
AT, LINE = 0x10000000, b"written and never synced"
STEPS = [b"shutdown: a program asked for it", b"shutdown: switching off: ending the sessions", b"shutdown: every session has ended",
         b"shutdown: the file server is saving", b"shutdown: everything is saved", b"shutdown: the file server has stopped", b"power: switching off"]     # whole lines: "everything is saved, at the second try" is another one
READ, MARK = 40_000_000, f"/home/michael/unsynced-{os.getpid()}-{int(time.time())}"      # a name of this run: an earlier one's line is none
BAD = re.compile(rb"EXTINCTION:[^\r\n]*[\r\n]|power: the firmware refused|warden: (?:cardfs pid=\d+ ended|lost cardfs|cannot track cardfs|card boot re|required cardfs|shutdown keeper disappeared|power-key gave up)[^\r\n]*[\r\n]")


class Fault(Exception):
    pass


BEGIN = rb"[\r\n](?:\x1b\[[0-9;?]*[A-Za-z])*"        # of a line that a program wrote, behind what the shell sets for its colours
late = []                                          # faults that need not stop the rest


class Console:
    """What the machine says, and what is typed to it."""

    def __init__(self, s, timed, began, limit=None):
        self.s, self.timed, self.began, self.limit = s, timed, began, limit or LIMIT
        self.all, self.at, self.line, self.over = b"", 0, 0, False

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
            self.timed.write(f"{time.time() - self.began:8.1f} {self.all[self.line:end].decode(errors='replace').strip()}\n"); self.timed.flush()
            self.line = end + 1

    def until(self, pattern, what, seconds=None):
        """The first match behind the last one. A bad line before it is the fault."""
        end, r = time.time() + (seconds or self.limit), re.compile(pattern if isinstance(pattern, bytes) else re.escape(pattern.encode()))
        while True:
            m, bad = r.search(self.all, self.at), BAD.search(self.all, self.at)
            if bad and (not m or bad.start() < m.start()):
                raise Fault(f"{bad[0].decode(errors='replace').strip()} (waiting for {what})")
            if m:
                self.at = m.end()
                return m
            if self.over:
                raise Fault(f"the machine ended before {what}")
            if time.time() > end:
                raise Fault(f"no {what} within {seconds or self.limit} s; the last it said: {self.all[-200:]!r}")
            self.more(min(1.0, end - time.time()))

    def type(self, text):
        self.s.sendall(text if isinstance(text, bytes) else text.encode())


def login(c):
    c.until(rb"warden: power-key pid=\d+ up \(READY\) without a button\r?\n", "the keeper of a shutdown"); c.until(rb"warden: cardfs pid=\d+ up \(READY\) -> serving /srv/card\r?\n", "the card's server")
    c.until("joey: warden resident (keeps no compositor)", "a Warden that stays")
    c.until("Thylacine login: ", "a login"); c.type("michael\r")
    c.until("password: ", "the password's question"); c.type("correct-horse-battery-staple-v1\r")
    c.until("Thylacine textual shell", "the shell"); time.sleep(2)


def server(c, when):
    """PID, pages and page tables of the card's server, from ps's plain table."""
    c.type("ps --color=never --beacon=never\r")
    m = c.until(rb"(?<=\n)(\d+) +\d+ +cardfs +ALIVE +(\d+) +(\d+) +(\d+) +\d+ +(\d+|-)\r?\n", f"cardfs alive in ps ({when})")
    pid, threads, pages, tables = (int(x) for x in m.groups()[:4]); print(f"cardfs {when}: pid {pid}, {threads} threads, {pages} pages, {tables} of them tables", flush=True)
    c.type("echo ps-end $status\r"); c.until(BEGIN + rb"ps-end 0\r?\n", "the end of ps"); return pid, pages, tables


def first(c):
    login(c)
    before = server(c, "after the login"); began = time.time()
    c.type(f"cat /bin/* | head -c {READ} | wc -c\r"); c.until(BEGIN + rb" *" + str(READ).encode() + rb" *\r?\n", "the count of a long read"); print(f"{READ} bytes read in {time.time() - began:.0f} s", flush=True)
    after = server(c, "after a long read")
    if after != before:
        late.append(f"the card's server is not what it was: pid, pages, tables {before}, then {after}"); print(late[-1], flush=True)
    c.type(f"debug-child stray {MARK}\r"); c.until("STRAY", "the line of a program in a session of its own")
    c.type("imperium power\r"); c.until("as pid", "the request"); c.type(b"\x01b"); c.until("CONFERRING IMPERIUM", "the panel"); c.until("CAP_POWER", "the right on it")
    c.until("imperium key: ", "the key's question"); c.type("imperium-key-michael-v1\r"); c.until("Authority conferred to the requesting process.", "the verdict"); c.type("\r")
    c.until("Thylacine textual shell", "the elevated shell"); time.sleep(2)
    c.type("fshalt\r"); start = None
    for step in STEPS:
        m = c.until(re.escape(step) + rb"\r?\n", step.decode()); start = m.start() if start is None else start
    end = time.time() + 60
    while not c.over:
        if time.time() > end: raise Fault("the machine said that it switches off, and is on a minute later")
        c.more(1)
    tail = c.all[start:]            # with a last line that has no end
    if bad := BAD.search(tail + b"\n"):
        raise Fault(f"{bad[0].decode(errors='replace').strip()} (while it switched off)")
    if b"Thylacine login: " in tail:
        raise Fault("a login was offered while the machine shut down")
    return True                     # and QEMU has to end by itself


def second(c):
    login(c)
    c.type(f"cat {MARK}\r"); c.until(BEGIN + LINE + rb"\r?\n", "the line that was never synced")
    # A container that is granted a network, on a machine that has none. A pool that was never started with a network has
    # no /net at all; one that was has an empty directory there, and viv says the other sentence.
    c.type("viv run /vivarium/pheno\r")
    try: c.until(rb"manifest grants /net but (?:no network is mounted there|/net is unreachable)", "the container's refusal", 120)
    except Fault as e: late.append(str(e)); print(late[-1], flush=True)


def run(b, case, work, n, what):
    """One start. The time since the first instruction stands before each line of OUT/N.timed."""
    size = ramfs.stat().st_size
    toks, reserve = b.fdt.decode(case.blob(b.scanned(), False)); t = list(toks)
    for name, value in (("linux,initrd-start", struct.pack(">I", AT)), ("linux,initrd-end", struct.pack(">I", AT + size)), ("thylacine,qemu-card", b""),
                        ("bootargs", b"thylacine.smp thylacine.serial-sak=1 thylacine.system-disk=card/2 thylacine.pool-disk=card/3\0")):
        b.prop(t, "chosen", name, value)
    (work / f"{n}.tree").write_bytes(b.fdt.encode(t, reserve))
    with tempfile.TemporaryDirectory() as d, (work / f"{n}.qemu").open("wb") as log, (work / f"{n}.timed").open("w") as timed:
        s = pathlib.Path(d)
        vm = subprocess.Popen(["qemu-system-aarch64", "-M", "raspi4b", "-kernel", str(tree / "build/kernel/thylacine.bin"), "-display", "none", "-monitor", "none", "-S",
            "-chardev", f"socket,id=wire,path={s / 'w'},server=on,wait=off,mux=on,logfile={work / f'{n}.serial'}", "-serial", "chardev:wire",
            "-qmp", f"unix:{s / 'q'},server=on,wait=off", "-gdb", f"unix:{s / 'g'},server=on,wait=off", "-drive", f"if=none,id=card,format=raw,file={card}", "-device", "sd-card,drive=card,bus=/generic-sdhci/sd-bus",
            "-device", f"loader,file={work / f'{n}.tree'},addr={case.tree:#x},force-raw=on", "-device", f"loader,file={ramfs},addr={AT:#x},force-raw=on"],
            stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
        try:
            began = time.time()
            wire = b.Lines(s / "w", began + 30)
            b.Debugger(s / "g", began + 30).start(case.x0, case.entry)
            c = Console(wire.s, timed, time.time())
            if what(c):
                try: code = vm.wait(30)
                except subprocess.TimeoutExpired: raise Fault("the console is closed, and QEMU has not ended")
                if code: raise Fault(f"QEMU ended with {code}, not by the guest's own end")
            print(f"start {n}: {time.time() - c.began:.0f} s", flush=True)
        finally:
            timed.flush(); lines = (work / f"{n}.timed").read_text().splitlines()
            for line in [l for l in lines if re.search(r"cardfs|power-key|shutdown:|Thylacine boot OK|STAYING", l)][:40]: print("   ", line[:200], flush=True)
            vm.kill(); vm.wait()


def main():
    sys.path.insert(0, str(tree / "tools"))
    spec = importlib.util.spec_from_file_location("bb", tree / "tools/board-boots.py"); b = importlib.util.module_from_spec(spec); sys.modules["bb"] = b; spec.loader.exec_module(b)
    out.mkdir()
    try:
        run(b, b.CASES["pi4"], out, 1, first)
        run(b, b.CASES["pi4"], out, 2, second)
    except (Fault, OSError) as e:
        print(f"PI-TALK FAIL {e}"); return 1
    if late: print(f"PI-TALK FAIL {late}"); return 1
    print("PI-TALK PASS"); return 0


if __name__ == "__main__":
    sys.exit(main())
