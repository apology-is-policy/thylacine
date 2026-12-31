#!/usr/bin/env python3
"""An hour with Thylacine.app, as a person has it: the first start, its questions, Halcyon, and what a person
does there, over and over, with the app's window and the app's own machine.

usage: hour.py <Thylacine.app> <new directory> [--minutes <n>] [--rounds <n>] [--rest <s>]

The bundle has a guest for people in it (bundle.sh --guest). The system is made in the new directory, and
nothing of the person's is touched: not their systems, their keychain nor their clipboard. The window opens
and does not take the focus. What is typed goes to the window's view alone (--script), and what the guest has to
say comes back as files in a shared folder. The questions of the first start are on the screen alone, the
recovery phrase above all, so the screen is read: the alphabet is typed at the first prompt, and its picture
says what each letter looks like.

Each round is about a minute: an answer of the shell (in the first one typed with Caps Lock too), a program changed, built by Go and run, a file written in
nora, a page of the manual, a tile opened and closed by its chords, the window resized and back, a file through the
shared folder each way, the clipboard each way, and every tenth round DOSBox-X. The compositor is asked what it
has on the screen after a chord and a resize. After each round the app, its helper, the guest and each of its
programs are measured. Then a rest, Quit, and a second start, where the files are.

While the Mac's display is off, or locked, macOS shows no window and the app draws none: it holds less then and
does less. So each round says whether the display was on, the app is compared within one kind of round, and a run
of 30 rounds or more needs 30 with the display on. A display that is on when this starts is kept on; one that is
off is left alone.

What macOS does with a key is not in this: headless.sh has the way from NSApplication on.

Exit 0 pass, 1 fail. In the directory: said (what happened, with times), rounds.jsonl (the numbers), pictures.
"""
import argparse, collections, ctypes, json, os, pathlib, re, shutil, signal, statistics, struct, subprocess, sys, tempfile, time

NAME, PASS = "ada", "a first passphrase"
BOOT, ANSWER, BUILD = 240, 60, 300  # seconds a start, an answer of the shell and a build may take
LATE = 1  # an answer that takes longer is a fault: a person wonders by then
SHARE = "/mnt/mac/folders/hour"
COPIED = "copied on the Mac"  # what the clipboard of the test's own has at first
SHIFT, COMMAND, LOCK = 0x20002, 0x100008, 0x10000  # NSEvent's flags, each held key's with the left one's own bit
KEYS = dict(zip("asdfhgzxcvbqweryt123465=97-80]ou[ip\nlj'k;\\,/nm.\t `",
    [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 0xb, 0xc, 0xd, 0xe, 0xf, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a,
     0x1b, 0x1c, 0x1d, 0x1e, 0x1f, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x2b, 0x2c, 0x2d,
     0x2e, 0x2f, 0x30, 0x31, 0x32]))
SHIFTED = dict(zip('!@#$%^&*()_+{}|:"<>?~', "1234567890-=[]\\;',./`"))
# The green of the console's ground is 12. What is no brighter than FAINT, such as the band's dark stripes, is no letter.
FAINT = 100
INK = [bytes(2 * (i - 12) > most - 12 for i in range(256)) for most in range(256)]
BACKSPACE, ESCAPE = 0x33, 0x35

libc = ctypes.CDLL(None)
graphics = ctypes.CDLL("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics")
core = ctypes.CDLL("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation")
core.CFStringCreateWithCString.restype = graphics.CGSessionCopyCurrentDictionary.restype = ctypes.c_void_p


class Failed(Exception):
    pass


def measure(pid):
    """Memory as macOS counts it against the program, CPU seconds, how many of them in macOS's kernel and on a
    fast core, how long its threads waited for one, 10^9 instructions, page faults, Mach traps, threads, open files."""
    usage = (ctypes.c_uint64 * 64)()  # rusage_info_v6: a UUID, then as <sys/resource.h> has it
    task = ctypes.create_string_buffer(96)
    if libc.proc_pid_rusage(pid, 6, usage) or libc.proc_pidinfo(pid, 4, ctypes.c_uint64(0), task, 96) != 96:
        return None
    files = ctypes.create_string_buffer(8 * 65536)
    got = libc.proc_pidinfo(pid, 1, ctypes.c_uint64(0), files, len(files))
    ticks = 125 / 3 / 1e9  # of an Apple silicon Mac's clock
    cpu, fast = (usage[2] + usage[3]) * ticks, (usage[38] + usage[39]) * ticks
    task = struct.unpack_from("6Q12i", task)
    return dict(mb=round(usage[9] / 1e6, 1), cpu=round(cpu, 2), system=round(usage[3] * ticks, 2), fast=round(fast, 2),
                waited=round(max(0, usage[36] * ticks - cpu), 2), instructions=round(usage[31] / 1e9, 1), faults=task[6 + 1],
                traps=task[6 + 6], threads=task[6 + 9], files=got // 8)


def cores(pid):
    """What each of the guest's processors has run for, by the name of QEMU's thread: its own seconds, and those in
    macOS's kernel."""
    ids, out = (ctypes.c_uint64 * 256)(), {}
    for i in ids[:max(0, libc.proc_pidinfo(pid, 6, ctypes.c_uint64(0), ids, ctypes.sizeof(ids))) // 8]:
        info = ctypes.create_string_buffer(112)
        if libc.proc_pidinfo(pid, 5, ctypes.c_uint64(i), info, 112) == 112:
            user, system, *_, name = struct.unpack("2Q8i64s", info.raw)
            if name.startswith(b"CPU "):
                out[name.split(b"/")[0].decode()] = [round(user / 1e9, 2), round(system / 1e9, 2)]
    return out


def lit():
    """Whether somebody at the Mac would see a window: its display is on and not locked."""
    session = graphics.CGSessionCopyCurrentDictionary()
    if not session or graphics.CGDisplayIsAsleep(graphics.CGMainDisplayID()):
        return False
    locked = ctypes.c_void_p(core.CFStringCreateWithCString(None, b"CGSSessionScreenIsLocked", 0x08000100))
    return not core.CFDictionaryContainsKey(ctypes.c_void_p(session), locked)


class Hour:
    def __init__(self, app, out):
        self.app, self.out = app / "Contents/MacOS/Thylacine", out
        self.helper = app / "Contents/XPCServices/thylacine-vmm.xpc/Contents/MacOS/thylacine-vmm"
        self.shared = out / "shared"
        # A socket's path has room for 104 bytes, so the app's are where macOS has its own temporary files
        # (_CS_DARWIN_USER_TEMP_DIR).
        self.tmp = tempfile.mkdtemp(prefix="hour.", dir=os.confstr(65537))
        for d in (self.shared, out / "home", out / "keys"):
            d.mkdir()
        self.log = open(out / "said", "a", buffering=1)
        self.began, self.runs, self.letters, self.count = time.monotonic(), 0, {}, 0
        self.pipe = self.proc = None
        self.lock = 0  # LOCK while the script's Caps Lock is on
        self.answers, self.late = [], []  # seconds; what was late
        self.ran = {}  # seconds of a processor that each of the person's programs had used by the last round

    def say(self, what):
        line = f"{time.monotonic() - self.began:8.1f} {what}"
        print(line, flush=True)
        self.log.write(line + "\n")

    # ---------- the app ----------
    def start(self):
        self.runs += 1
        self.logs = self.out / f"logs{self.runs}"
        fifo = self.out / f"script{self.runs}"
        os.mkfifo(fifo)
        self.err = self.out / f"err{self.runs}"
        self.proc = subprocess.Popen(
            [self.app, "--home", self.out / "home", "--state-keys", self.out / "keys", "--logs", self.logs, "--silent",
             "--no-activate", "--snarf-memory", COPIED, "--share", f"hour={self.shared}", "--script", fifo,
             "--keymap", "com.apple.keylayout.US"],  # KEYS are places on that layout, and the guest types by the Mac's
            stderr=open(self.err, "wb"), stdin=subprocess.DEVNULL, env=dict(os.environ, TMPDIR=self.tmp))
        # The app opens its end when its window is there.
        until = time.monotonic() + BOOT
        while self.pipe is None:
            try:
                self.pipe = os.open(fifo, os.O_WRONLY | os.O_NONBLOCK)
            except OSError:
                self.alive()
                if time.monotonic() > until:
                    raise Failed("the app does not open its script")
                time.sleep(0.05)
        os.set_blocking(self.pipe, True)

    def alive(self):
        if self.proc.poll() is not None:
            raise Failed(f"the app ended with {self.proc.returncode}: {self.err.read_text(errors='replace')[-400:].strip()}")
        if "\nEXTINCTION" in self.console():
            raise Failed("the guest went extinct")

    def console(self):
        try:
            return (self.logs / "console.log").read_text(errors="replace").replace("\r", "")
        except OSError:
            return ""

    def wait(self, what, true, seconds=ANSWER):
        until = time.monotonic() + seconds
        while not (got := true()):
            self.alive()
            if time.monotonic() > until:
                self.picture("failed")
                raise Failed(f"{what}: not within {seconds} s")
            time.sleep(0.02)
        return got

    def heard(self, words, seconds=BOOT):
        self.wait(f"the log says '{words}'", lambda: words in self.console(), seconds)

    # ---------- a hand ----------
    def step(self, line):
        try:
            os.write(self.pipe, (line + "\n").encode())
        except BrokenPipeError:
            time.sleep(1)
            self.alive()
            raise Failed("the app does not read its script any more")

    def press(self, code, flags=0, modifier=None):
        flags |= self.lock
        if modifier:
            self.step(f"flags {modifier:x} {flags:x}")
        self.step(f"down {code:x} {flags:x}")
        time.sleep(0.008)
        self.step(f"up {code:x} {flags:x}")
        if modifier:
            self.step(f"flags {modifier:x} {self.lock:x}")
        time.sleep(0.008)

    def caps_lock(self):
        self.lock ^= LOCK
        self.step(f"flags 39 {self.lock:x}")

    def type(self, text):
        for c in text:
            if c in KEYS:
                self.press(KEYS[c])
            else:
                base = c.lower() if c.isupper() else SHIFTED[c]
                self.press(KEYS[base], SHIFT, 0x38)

    def chord(self, key, shift=False):
        """Super, which is Command here, and a key."""
        self.step(f"flags 37 {COMMAND:x}")
        flags = COMMAND | (SHIFT if shift else 0)
        if shift:
            self.step(f"flags 38 {flags:x}")
        self.press(KEYS[key], flags)
        if shift:
            self.step(f"flags 38 {COMMAND:x}")
        self.step("flags 37 0")

    # ---------- the screen ----------
    def picture(self, name):
        """The window's picture as (width, height, bytes), kept under this name."""
        path = self.out / f"{name}.ppm"
        path.unlink(missing_ok=True)
        self.step(f"dump {path}")
        until, size = time.monotonic() + 20, -1
        while time.monotonic() < until and self.proc.poll() is None:
            if path.exists() and (now := path.stat().st_size) and now == size:
                break
            size = path.stat().st_size if path.exists() else -1
            time.sleep(0.05)
        else:
            return None
        whole = path.read_bytes()
        head = re.match(rb"P6\n(\d+) (\d+)\n255\n", whole)
        return int(head[1]), int(head[2]), whole[head.end():]

    def cells(self, name="screen"):
        """The text screen as a table of cells: for each place that is not blank, its shape."""
        grid = re.findall(r"aurora: console up (\d+)x(\d+) cells \((\d+)x(\d+) px, cell (\d+)x(\d+)\)", self.console())
        if not grid or not (shot := self.picture(name)):
            return {}
        (cols, rows, w, h, cw, ch), (pw, ph, pixels) = map(int, grid[-1]), shot
        if (pw, ph) != (w, h):
            raise Failed(f"the screen is {pw}x{ph} and the console {w}x{h}")
        # A letter has the same shape in each colour: what is more than half as bright as its brightest point.
        found = {}
        for r in range(rows):
            lines = [pixels[3 * (r * ch + y) * w:3 * (r * ch + y + 1) * w][1::3] for y in range(ch)]
            if max(map(max, lines)) <= FAINT:
                continue
            for c in range(cols):
                cell = b"".join(line[c * cw:(c + 1) * cw] for line in lines)
                if (most := max(cell)) > FAINT:
                    found[r, c] = cell.translate(INK[most])
        return found

    def screen(self):
        table = collections.defaultdict(dict)
        for (r, c), shape in self.cells().items():
            table[r][c] = self.letters.get(shape, "?")
        return ["".join(row.get(c, " ") for c in range(max(row) + 1)) for _, row in sorted(table.items())]

    def learn(self):
        """The letters, from the console's own echo of them at a prompt."""
        every = "abcdefghijklmnopqrstuvwxyz0123456789.,:;()'->!ABCDEFGHIJKLMNOPQRSTUVWXYZ"
        before = self.cells("before")
        self.type(every)
        time.sleep(1.5)
        after = self.cells("letters")
        new = [shape for place, shape in sorted(after.items()) if before.get(place) != shape]
        if len(new) < len(every):
            raise Failed(f"{len(every)} letters were typed and {len(new)} places changed")
        for letter, shape in zip(every, new):
            if (other := self.letters.setdefault(shape, letter)) != letter:
                raise Failed(f"{other} and {letter} look the same: the screen is not read as it is drawn")
        for _ in every:
            self.press(BACKSPACE)
        self.shown("Welcome to Thylacine")  # and so the keys are the letters they are meant to be

    def shown(self, words, seconds=ANSWER, last=False, ends=False):
        """Wait until the screen says this: in its last line, or with nothing behind it, if that is meant."""
        def there():
            lines = self.screen()
            # What the cursor stands on is no letter.
            says = [" ".join(l.split()) for l in (lines[-1:] if last else lines)]
            return lines if any(l.rstrip("? ").endswith(words) if ends else words in l for l in says) else None
        return self.wait(f"the screen says '{words}'", there, seconds)

    # ---------- the first start ----------
    def found(self):
        self.heard("founding: asks for an owner")
        time.sleep(1.5)
        self.learn()
        # Each stands on a page, and the answer goes into the last row of it.
        for page, answer in [("What name do you want to log in with", NAME), ("At least 8 characters.", PASS),
                             ("The same once more", PASS), ("Press Enter to go without one.", "")]:
            self.shown(page)
            self.shown(">", last=True)
            self.type(answer + "\n")
        table = "\n".join(self.shown("Press Enter when you have written them down."))
        words = {int(n): w for n, w in re.findall(r"(\d+)  ([a-z]+)", table)}
        if sorted(words) != list(range(1, 25)):
            raise Failed(f"the phrase was read as {len(words)} words of 24")
        self.type("\n")
        asked = None
        for _ in range(2):
            def another():
                found = re.search(r"word +(\d+):", (self.screen() or [""])[-1])
                return found and found[1] != asked and found[1]
            asked = self.wait("a word of the phrase is asked for", another)
            self.type(words[int(asked)] + "\n")
        for f in ("screen.ppm", "before.ppm", "letters.ppm"):
            (self.out / f).unlink(missing_ok=True)  # one has the phrase on it
        # As a table has it, a number and its word, or the words alone in their order.
        log = re.sub(r"\x1b\[[0-9;]*[A-Za-z]", "", self.console())
        numbered = {(int(n), w) for n, w in re.findall(r"(\d+)(?:\. +|  )([a-z]+)", log)}
        if numbered & set(words.items()) or any(f"{words[n]} {words[n + 1]}" in " ".join(log.split()) for n in range(1, 24)):
            raise Failed("the phrase is in the log")

    def login(self):
        self.shown("Thylacine login:", BOOT, ends=True) if self.letters else self.heard("login: asks for a name")
        time.sleep(0.5)
        self.type(NAME + "\n")
        time.sleep(1.5)
        self.type(PASS + "\n")
        self.heard("halcyond: session up", ANSWER)
        for _ in range(20):
            self.type(f"\necho here > {SHARE}/here\n")
            until = time.monotonic() + 5
            while time.monotonic() < until:
                if (self.shared / "here").exists():
                    (self.shared / "here").unlink()
                    return
                self.alive()
                time.sleep(0.02)
        self.picture("failed")
        raise Failed("no shell of the session answers")

    # ---------- the shell ----------
    def tell(self, command, seconds=ANSWER):
        """Run a command, and what it prints. The time is from the last Enter to the answer."""
        self.count += 1
        name = f"t{self.count}"
        self.type(f"{command} > /home/{NAME}/{name}; mv /home/{NAME}/{name} {SHARE}/.{name}; mv {SHARE}/.{name} {SHARE}/{name}")
        t0 = time.monotonic()
        self.type("\n")
        path = self.shared / name
        self.wait(f"the shell answers '{command}'", path.exists, seconds)
        self.took = round(time.monotonic() - t0, 3)
        if seconds == ANSWER:
            self.answers.append(self.took)
            if self.took > LATE:
                took = self.took
                self.late.append(f"'{command[:60]}' after {took} s")
                busy = subprocess.run(["ps", "-Aro", "pcpu=,comm="], capture_output=True, text=True).stdout.splitlines()[:6]
                self.say(f"late: {self.late[-1]}; {self.numbers()}; the Mac's load {os.getloadavg()[0]:.1f}, busiest "
                         + ", ".join(f"{p.split(None, 1)[1].split('/')[-1]} {p.split()[0]} %" for p in busy)
                         + f"; the person's programs have run for {self.processes(BUILD)[2]} s, a round ago {self.ran}")
                self.took = took
        text = path.read_text(errors="replace")
        path.unlink()
        return text

    def expect(self, what, got, want):
        if got != want:
            raise Failed(f"{what}: {str(got)[:200]!r}, not {str(want)[:200]!r}")

    def helpers(self):
        ps = subprocess.run(["pgrep", "-f", f"^{self.helper}"], capture_output=True, text=True).stdout.split()
        return [int(p) for p in ps]

    def numbers(self):
        helper = (self.helpers() or [0])[0]
        got = dict(app=measure(self.proc.pid), helper=measure(helper))
        if None in got.values():
            self.alive()
            raise Failed("the helper is gone")
        got.update(lit=lit(), cores=cores(helper))
        return got

    def screen_has(self):
        """What the compositor has on the screen: the panes with a program in them, and the width and height."""
        tree = self.tell("cat /dev/tapestry/layout")
        sizes = [(int(w), int(h)) for w, h in re.findall(r"\[\d+,\d+,(\d+),(\d+)\]", tree)]
        if not sizes:
            raise Failed(f"the compositor's layout says {tree[:200]!r}")
        return set(re.findall(r"^ *(\d+)\*? leaf surface=[1-9]", tree, re.M)), max(sizes)

    def quit(self):
        """The app's Quit: the guest shuts down in order and the app ends after it."""
        self.proc.send_signal(signal.SIGTERM)
        t0 = time.monotonic()
        try:
            code = self.proc.wait(120)
        except subprocess.TimeoutExpired:
            raise Failed("Quit: the app is still there after 120 s")
        if code != 0 or "the guest powered off" not in self.err.read_text(errors="replace"):
            raise Failed(f"Quit: the app ended with {code}: {self.err.read_text(errors='replace')[-400:].strip()}")
        if "\nEXTINCTION" in self.console():
            raise Failed("the guest went extinct while it shut down")
        self.say(f"Quit took {time.monotonic() - t0:.1f} s")
        if self.helpers():
            raise Failed("the helper is still there")

    def round(self, n):
        took = {}
        self.expect("echo", self.tell(f"echo round {n}"), f"round {n}\n")
        took["echo"] = self.took
        if n == 1:
            # The app goes by the guest's lamp 2 s after it has pressed the guest's key: had the lamp not
            # followed, it would press the key again, and the second letter would be a small one.
            self.type("echo ")
            self.caps_lock()
            self.type("a")
            time.sleep(2.5)
            self.type("b1")
            self.caps_lock()
            self.expect("Caps Lock", self.tell("c"), "AB1c\n")
        said = f'package main; import "os"; func init() {{ os.Stdout.WriteString("round {n};") }}'
        self.type(f"clear; cd /home/{NAME}/sums; rm -f ../total; echo '{said}' > round.go\n")
        out = self.tell("go build -o ../total .; cd; ./total", BUILD)
        took["go"] = self.took
        if not out.startswith(f"round {n};") or not re.search(r"grand: \d+$", out, re.M):
            raise Failed(f"Go's program says {out[:200]!r}")
        self.type(f"nora note{n}\n")
        time.sleep(2)
        self.type(f"iround {n}, by hand")
        self.press(ESCAPE)
        time.sleep(0.5)
        self.type(":wq\n")
        time.sleep(1)
        self.expect("nora's file", self.tell(f"cat note{n}"), f"round {n}, by hand")  # nora adds no line's end
        self.type("clear; manual halcyon\n")
        time.sleep(2)
        page = self.tell("manual halcyon")
        if len(page) < 10000 or "Halcyon" not in page:
            raise Failed(f"the manual's page is {len(page)} characters: {page[:200]!r}")
        (self.shared / "in").write_text(f"in {n}\n" * 1000)
        self.expect("a file from the Mac", self.tell(f"cat {SHARE}/in"), f"in {n}\n" * 1000)
        took["in"] = self.took
        if n == 1:
            self.expect("what the Mac has copied", self.tell("cat /mnt/mac/snarf"), COPIED)
        self.tell(f"echo to the Mac {n} > /mnt/mac/snarf; echo")
        self.expect("the clipboard", self.tell("cat /mnt/mac/snarf"), f"to the Mac {n}\n")
        tiles, (width, height) = self.screen_has()
        self.chord("h")
        time.sleep(2)
        self.expect("a new tile", self.tell("echo beside"), "beside\n")
        took["tile"] = self.took
        both, _ = self.screen_has()
        if not tiles < both or len(both) != len(tiles) + 1:
            raise Failed(f"Super+H: panes {sorted(tiles)}, then {sorted(both)}")
        self.step("size 1000x700")
        time.sleep(2)
        _, (w, h) = self.screen_has()
        if abs(w / width - 1000 / 1280) > 0.03 or abs(h / height - 700 / 800) > 0.03:
            raise Failed(f"a window of 1000x700 points and not 1280x800: {width}x{height}, then {w}x{h}")
        self.step("size 1280x800")
        time.sleep(2)
        self.expect("the window as it was", self.screen_has(), (both, (width, height)))
        self.type("ls -l /bin\n")
        time.sleep(1)
        self.chord("q", shift=True)
        time.sleep(2)
        self.expect("Super+Shift+Q", self.screen_has(), (tiles, (width, height)))
        self.expect("the first tile", self.tell("echo alone"), "alone\n")
        if n % 10 == 1:
            # One line: DOSBox-X has a window, and the keys while it is there.
            dos = f'mkdir -p dos; dosbox-x -c "mount c /home/{NAME}/dos" -c "c:" -c "echo round {n}> SAID.TXT" -c "exit"'
            self.expect("DOSBox-X's file", self.tell(f"{dos}; cat dos/SAID.TXT", BUILD).strip(), f"round {n}")
        guest, programs = self.memory()
        return dict(took=took, guest=guest, programs=programs, ran=self.ran)

    def fill(self):
        """The guest's caches keep what was read, up to limits of their own: the kernel's for the files of the home, and
        the file server's of 128 MB. They are full before the first round, so that what grows from then on is a leak.
        The file server lets go of whole pieces, a file's or 8 MB of a long one. So these files are as long as what a round
        adds: with one long file the cache stood up to 8 MB under its limit until the last piece of it was gone, 40
        rounds later, and close to it from then on."""
        said = self.tell("cat /goroot/bin/gopls /goroot/bin/go > some; mkdir full; for (n in $(seq 1 64)) { head -c 2400000 some > full/^$n }; cat full/* > /dev/null; ls -l full", BUILD)
        if len(re.findall(r"\b2400000\b", said)) != 64:
            raise Failed(f"not 64 files of 2.4 MB to fill the caches with: {said[:200]!r}")

    def memory(self):
        """Megabytes the guest's kernel has given out, files kept for the next reader among them, and what each
        program holds, those of one name together."""
        says = dict(re.findall(r"^(\w+): +(\d+) pages", self.tell("cat /ctl/memory"), re.M))
        if not {"charged", "free"} <= set(says):
            raise Failed("/ctl/memory does not say what is charged and what is free")
        count, programs, self.ran = self.processes()
        mb = lambda pages: round(int(pages) * 4096 / 1e6, 1)
        return dict(mb=mb(says["charged"]), free=mb(says["free"]), processes=count), {n: mb(p) for n, p in programs.items()}

    def processes(self, seconds=ANSWER):
        """How many there are; the pages of those of one name together; and the seconds of a processor they have used,
        which the kernel tells of the person's own alone. What the machine used beside those was the system's."""
        head, *rows = [r.split() for r in self.tell("cat /ctl/procs", seconds).splitlines()]
        pages, ran = collections.Counter(), collections.Counter()
        for r in (dict(zip(head, r)) for r in rows):
            pages[r["NAME"]] += int(r["PAGES"])
            if r["CPU_NS"] != "-":
                ran[r["NAME"]] += int(r["CPU_NS"]) / 1e9
        return len(rows), pages, {n: round(s, 2) for n, s in ran.items()}


def growth(rounds, say):
    """Who holds more in the last third than in the middle one. What grows on is a leak: the guest's caches, which
    fill up to limits of their own, are full before the first round. A program is looked at by itself: a small leak is
    lost in the sum. A cache at its limit goes up and down, and two thirds may catch it at different heights; a leak
    lifts the lowest figure too, so both have to be over the limit. The app is compared with itself where the display
    was on, or else where it was off. The helper has the guest's memory, as much of it as was ever used, so it and the
    guest's sum have a tenth of room."""
    on, off = ([r for r in rounds if r["lit"] == is_on] for is_on in (True, False))
    of_app = on if len(on) >= min(30, len(off)) else off
    if on and off:
        say(f"the Mac's display was on in {len(on)} rounds of {len(rounds)}; the app is compared where it was {'on' if of_app is on else 'off'}")
    whom = [("app", "MB", lambda r: r["app"]["mb"], lambda mid: mid + 5)]
    whom += [(w, "MB", lambda r, w=w: r[w]["mb"], lambda mid: 1.1 * mid + 20) for w in ("helper", "guest")]
    whom += [(w, what, lambda r, w=w, what=what: r[w][what], lambda mid: mid + 2) for w in ("app", "helper") for what in ("threads", "files")]
    whom += [("guest", "processes", lambda r: r["guest"]["processes"], lambda mid: mid + 2)]
    whom += [(n, "MB", lambda r, n=n: r["programs"].get(n, 0), lambda mid: mid + 2) for n in sorted({n for r in rounds for n in r["programs"]})]
    grown = []
    for who, what, of, most in whom:
        these = of_app if who == "app" else rounds
        third = max(1, len(these) // 3)
        parts = [list(map(of, part)) for part in (these[third:2 * third] or these, these[-third:])]
        (mid, late), (low, low_late) = ([round(figure(part), 1) for part in parts] for figure in (statistics.median, min))
        judged = len(these) >= 30
        say(f"{who}: {mid} {what} in the middle third, {late} in the last{'' if judged else ', not judged: that takes 30 rounds'}")
        if judged and late > most(mid):
            say(f"{who}: the lowest was {low} {what} in the middle third, {low_late} in the last")
            if low_late > most(low):
                grown.append(f"{who} grows: {what}")
    return grown


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("app", type=pathlib.Path)
    ap.add_argument("out", type=pathlib.Path)
    ap.add_argument("--minutes", type=float, default=60)
    ap.add_argument("--rounds", type=int, default=10**6)
    ap.add_argument("--rest", type=float, default=60)
    a = ap.parse_args()
    a.out.mkdir()
    h = Hour(a.app.absolute(), a.out.absolute())
    if h.helpers():
        sys.exit("hour.py: a helper of this bundle is running already")
    rounds = []
    if lit():
        subprocess.Popen(["/usr/bin/caffeinate", "-d", "-w", str(os.getpid())])
    else:
        h.say("the Mac's display is off or locked, so the window is not drawn; a run of 30 rounds or more fails without 30 where it is")
    try:
        h.say("the first start")
        h.start()
        h.found()
        h.say("the system has an owner; the phrase was read off the screen, and is not in the log")
        h.login()
        h.say("Halcyon is up, and its shell answers")
        h.picture("session")
        h.type("cp -r /goroot/demo sums\n")
        h.fill()
        h.say(f"the guest's caches are full, after {h.took} s")
        end = time.monotonic() + 60 * a.minutes
        while time.monotonic() < end and len(rounds) < a.rounds:
            t0 = time.monotonic()
            r = h.round(len(rounds) + 1)
            r.update(h.numbers(), at=round(time.monotonic() - h.began, 1), s=round(time.monotonic() - t0, 1))
            rounds.append(r)
            with open(h.out / "rounds.jsonl", "a") as f:
                f.write(json.dumps(r) + "\n")
            h.say(f"round {len(rounds)}: {r['s']} s, {r['took']}, app {r['app']}, helper {r['helper']}, guest {r['guest']['mb']} MB, its programs {sum(r['programs'].values()):.1f}")
        h.picture("end")
        was, t0 = h.numbers(), time.monotonic()
        time.sleep(a.rest)
        now, s = h.numbers(), time.monotonic() - t0
        rest = {w: round(100 * (now[w]["cpu"] - was[w]["cpu"]) / s, 1) for w in ("app", "helper")}
        h.say(f"at rest for {s:.0f} s: {rest} percent of a processor")
        h.quit()
        os.close(h.pipe)
        h.pipe = None
        h.start()
        h.say("the second start")
        h.login()
        for n in (1, len(rounds)):
            h.expect(f"the file of round {n}", h.tell(f"cat note{n}"), f"round {n}, by hand")
        h.quit()
        wrong = growth(rounds, h.say)   # all that is wrong is said: another look costs another hour
        h.say(f"{len(h.answers)} answers of the shell: {statistics.median(h.answers)} s, at most {max(h.answers)}")
        if h.late:
            wrong.append(f"an answer came late: {', '.join(h.late)}")
        if len(rounds) >= 30 > (seen := sum(r["lit"] for r in rounds)):
            wrong.append(f"the Mac's display was on in {seen} rounds of {len(rounds)}: the window was not drawn for long enough")
        if wrong:
            raise Failed("; ".join(wrong))
        h.say(f"PASS: {len(rounds)} rounds, the Mac's display on in {sum(r['lit'] for r in rounds)}")
    except Failed as e:
        h.say(f"FAIL: {e}")
        return 1
    finally:
        if h.proc and h.proc.poll() is None:
            h.proc.send_signal(signal.SIGTERM)
            try:
                h.proc.wait(60)
            except subprocess.TimeoutExpired:
                h.proc.kill()
        if left := os.listdir(h.tmp):
            h.say(f"left in the temporary directory: {left}")
        shutil.rmtree(h.tmp)
    return 0


if __name__ == "__main__":
    sys.exit(main())
