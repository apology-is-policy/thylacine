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

Each round is about a minute: an answer of the shell, a program changed, built by Go and run, a file written in
nora, a page of the manual, a tile opened and closed by its chords, the window resized and back, a file through the
shared folder each way, the clipboard each way, and every tenth round DOSBox-X. The compositor is asked what it
has on the screen after a chord and a resize. After each round the app, its helper, the guest and each of its
programs are measured. Then a rest, Quit, and a second start, where the files are.

What macOS does with a key is not in this: headless.sh has the way from NSApplication on.

Exit 0 pass, 1 fail. In the directory: said (what happened, with times), rounds.jsonl (the numbers), pictures.
"""
import argparse, collections, ctypes, json, os, pathlib, re, shutil, signal, statistics, struct, subprocess, sys, tempfile, time

NAME, PASS = "ada", "a first passphrase"
BOOT, ANSWER, BUILD = 240, 60, 300  # seconds a start, an answer of the shell and a build may take
SHARE = "/mnt/mac/folders/hour"
COPIED = "copied on the Mac"  # what the clipboard of the test's own has at first
SHIFT, COMMAND = 0x20002, 0x100008  # NSEvent's flags, each with the left key's own bit
KEYS = dict(zip("asdfhgzxcvbqweryt123465=97-80]ou[ip\nlj'k;\\,/nm.\t `",
    [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 0xb, 0xc, 0xd, 0xe, 0xf, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a,
     0x1b, 0x1c, 0x1d, 0x1e, 0x1f, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x2b, 0x2c, 0x2d,
     0x2e, 0x2f, 0x30, 0x31, 0x32]))
SHIFTED = dict(zip('!@#$%^&*()_+{}|:"<>?~', "1234567890-=[]\\;',./`"))
BACKSPACE, ESCAPE = 0x33, 0x35

libc = ctypes.CDLL(None)


class Failed(Exception):
    pass


def measure(pid):
    """Memory as macOS counts it against the program, CPU seconds, threads, open files."""
    usage = (ctypes.c_uint64 * 64)()  # rusage_info_v4: a UUID, then user, system, 4 more, resident, footprint
    task = ctypes.create_string_buffer(96)
    if libc.proc_pid_rusage(pid, 4, usage) or libc.proc_pidinfo(pid, 4, ctypes.c_uint64(0), task, 96) != 96:
        return None
    files = ctypes.create_string_buffer(8 * 65536)
    got = libc.proc_pidinfo(pid, 1, ctypes.c_uint64(0), files, len(files))
    ticks = 125 / 3 / 1e9  # of an Apple silicon Mac's clock
    return dict(mb=round(usage[9] / 1e6, 1), cpu=round((usage[2] + usage[3]) * ticks, 2),
                threads=struct.unpack_from("6Q12i", task)[6 + 9], files=got // 8)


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
             "--no-activate", "--snarf-memory", COPIED, "--share", f"hour={self.shared}", "--script", fifo],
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
        if modifier:
            self.step(f"flags {modifier:x} {flags:x}")
        self.step(f"down {code:x} {flags:x}")
        time.sleep(0.008)
        self.step(f"up {code:x} {flags:x}")
        if modifier:
            self.step(f"flags {modifier:x} 0")
        time.sleep(0.008)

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
        ink, found = bytes(i > 100 for i in range(256)), {}
        for r in range(rows):
            lines = [pixels[3 * (r * ch + y) * w:3 * (r * ch + y + 1) * w][1::3].translate(ink) for y in range(ch)]
            if not any(1 in line for line in lines):
                continue
            for c in range(cols):
                shape = b"".join(line[c * cw:(c + 1) * cw] for line in lines)
                if 1 in shape:
                    found[r, c] = shape
        return found

    def screen(self):
        table = collections.defaultdict(dict)
        for (r, c), shape in self.cells().items():
            table[r][c] = self.letters.get(shape, "?")
        return ["".join(row.get(c, " ") for c in range(max(row) + 1)) for _, row in sorted(table.items())]

    def learn(self):
        """The letters, from the console's own echo of them at a prompt."""
        every = "abcdefghijklmnopqrstuvwxyz0123456789.,:;()'-!ABCDEFGHIJKLMNOPQRSTUVWXYZ"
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
        self.shown("Welcome to Thylacine.")  # and so the keys are the letters they are meant to be

    def shown(self, words, seconds=ANSWER, last=False):
        """Wait until the screen says this, in its last line if that is meant."""
        def there():
            lines = self.screen()
            # What the cursor stands on is no letter.
            return lines if any(words in " ".join(l.split()) for l in (lines[-1:] if last else lines)) else None
        return self.wait(f"the screen says '{words}'", there, seconds)

    # ---------- the first start ----------
    def found(self):
        self.heard("founding: asks for an owner")
        time.sleep(1.5)
        self.learn()
        for prompt, answer in [("name:", NAME), ("passphrase (not shown):", PASS), ("the same once more:", PASS),
                               ("or Enter for none:", "")]:
            self.shown(prompt, last=True)
            self.type(answer + "\n")
        table = "\n".join(self.shown("Press Enter when you have written them down."))
        words = {int(n): w for n, w in re.findall(r"(\d+)\. ([a-z]+)", table)}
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
        # As the table has it, a number and its word, or the words alone in their order.
        log = self.console()
        numbered = {(int(n), w) for n, w in re.findall(r"(\d+)\. +([a-z]+)", log)}
        if numbered & set(words.items()) or any(f"{words[n]} {words[n + 1]}" in " ".join(log.split()) for n in range(1, 24)):
            raise Failed("the phrase is in the log")

    def login(self):
        self.shown("Thylacine login:", BOOT, last=True) if self.letters else self.heard("login: asks for a name")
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
        text = path.read_text(errors="replace")
        path.unlink()
        return text

    def expect(self, what, got, want):
        if got != want:
            raise Failed(f"{what}: {str(got)[:200]!r}, not {str(want)[:200]!r}")

    def helpers(self):
        ps = subprocess.run(["pgrep", "-f", f"^{self.helper}"], capture_output=True, text=True).stdout.split()
        return [int(p) for p in ps]

    def pasteboard(self):
        ps = subprocess.run(["pgrep", "-P", str(self.proc.pid)], capture_output=True, text=True).stdout.split()
        return [int(p) for p in ps]

    def numbers(self):
        got = dict(app=measure(self.proc.pid), helper=measure((self.helpers() or [0])[0]))
        if None in got.values():
            self.alive()
            raise Failed("the helper is gone")
        got["others"] = [m for p in self.pasteboard() if (m := measure(p))]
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
            self.type(f'mkdir -p dos; dosbox-x -c "mount c /home/{NAME}/dos" -c "c:" -c "echo round {n}> SAID.TXT"\n')
            time.sleep(15)
            self.type("exit\n")
            time.sleep(3)
            self.expect("DOSBox-X's file", self.tell("cat dos/SAID.TXT").strip(), f"round {n}")
        guest, programs = self.memory()
        return dict(took=took, guest=guest, programs=programs)

    def memory(self):
        """Megabytes the guest's kernel has given out, files kept for the next reader among them, and what each
        program holds, those of one name together."""
        says = dict(re.findall(r"^(\w+): +(\d+) pages", self.tell("cat /ctl/memory"), re.M))
        if not {"charged", "free"} <= set(says):
            raise Failed("/ctl/memory does not say what is charged and what is free")
        head, *rows = [r.split() for r in self.tell("cat /ctl/procs").splitlines()]
        programs = collections.Counter()
        for r in rows:
            programs[r[head.index("NAME")]] += int(r[head.index("PAGES")])
        mb = lambda pages: round(int(pages) * 4096 / 1e6, 1)
        return dict(mb=mb(says["charged"]), free=mb(says["free"]), processes=len(rows)), {n: mb(p) for n, p in programs.items()}


def growth(rounds, say):
    """Who holds more in the last third than in the middle one. What grows on is a leak; what fills up to a limit
    of its own, as the guest's cache of files does, has done so by then. A program is looked at by itself: a small
    leak is lost in the sum."""
    third = max(1, len(rounds) // 3)
    middle, last = rounds[third:2 * third] or rounds, rounds[-third:]
    whom = [(w, "MB", lambda r, w=w: r[w]["mb"], 20) for w in ("app", "helper", "guest")]
    whom += [(w, what, lambda r, w=w, what=what: r[w][what], 2) for w in ("app", "helper") for what in ("threads", "files")]
    whom += [("guest", "processes", lambda r: r["guest"]["processes"], 2)]
    whom += [(n, "MB", lambda r, n=n: r["programs"].get(n, 0), 2) for n in sorted({n for r in rounds for n in r["programs"]})]
    grown = []
    for who, what, of, spare in whom:
        mid, late = (round(statistics.median(map(of, part)), 1) for part in (middle, last))
        say(f"{who}: {mid} {what} in the middle third, {late} in the last")
        if late > 1.1 * mid + spare:
            grown.append(f"{who} grows: {what}")
    if len(rounds) < 30:
        say(f"growth is not judged: {len(rounds)} rounds, and it takes 30")
        return []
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
    try:
        h.say("the first start")
        h.start()
        h.found()
        h.say("the system has an owner; the phrase was read off the screen, and is not in the log")
        h.login()
        h.say("Halcyon is up, and its shell answers")
        h.picture("session")
        h.type("cp -r /goroot/demo sums\n")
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
        if grown := growth(rounds, h.say):
            raise Failed("; ".join(grown))
        echo = [r["took"]["echo"] for r in rounds]
        h.say(f"an answer took {statistics.median(echo)} s, at most {max(echo)}")
        if max(echo) > 10 * max(0.1, statistics.median(echo)):
            raise Failed("an answer came late")
        h.say(f"PASS: {len(rounds)} rounds")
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
