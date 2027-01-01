"""rehearse-pool.py TREE FILES OUT CASE [SECONDS]: QEMU's Raspberry Pi 4 ($THYLACINE_QEMU, 11.2 or later) with the public tree of the CM4 and the archives that have Stratum's server write files to a card
(docs/BOARD-STORAGE-DESIGN.md section 14). FILES has card.img, the key, the line of each start and the archives NAME-1.cpio and NAME-2.cpio. What the machine says has to be what the case is for, and the Mac's judge
(tools/board-pool-judge.py) looks at the card behind each start. OUT/N.serial has what the machine says, OUT/N.timed the same by the time. SECONDS bounds one wait. The last line is "PI-POOL PASS" or "PI-POOL FAIL why"."""
import importlib.util, json, mmap, os, pathlib, re, socket, struct, subprocess, sys, tempfile, time
from typing import NamedTuple


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path); m = importlib.util.module_from_spec(spec); sys.modules[name] = m; spec.loader.exec_module(m); return m


HERE = pathlib.Path(__file__).resolve().parent
sys.argv += ["600"][len(sys.argv) - 5:]
tree, files, out = (pathlib.Path(a).resolve() for a in sys.argv[1:4])
CASE, LIMIT = sys.argv[4], int(sys.argv[5])
sys.path.insert(0, str(tree / "tools"))
argv, sys.argv = sys.argv, sys.argv[:5]                       # it has arguments of its own
talk, cuts = load("talk", HERE / "pi-talk.py"), load("cuts", HERE / "cuts.py")
sys.argv = argv
CLOSED, NOTHING = "THE POOL IS CLOSED AND READS BACK.", "NOTHING WAS WRITTEN."
EARLY, UNKNOWN = "THE TEST ENDED EARLY, AND SOMETHING MAY BE WRITTEN: step ", "IT IS NOT KNOWN WHETHER THE CARD IS STILL WRITTEN TO."
ALL = [CLOSED, NOTHING, EARLY, UNKNOWN]
AT, Fault, SLOW = 0x10000000, talk.Fault, ",throttling.bps-write=400000"
# Without a card the pool's server may speak up before anybody has ended.
ENDED = r"^(the Warden|the card's server) has ended\.$|^the pool's server says what a whole pool gives no cause for: stratumd: card/3: "


class Start(NamedTuple):
    """One start of a case: its number, its archive, what the owner does, the verdict, and what its lines have to say beside it. `drive`: more words for the card. `pulled`: the card goes out at this step.
    `judged`: `any` where the card lies, and nobody can say what is on it; else the line that the judge has to refuse it with, though the program saw nothing. `log`: QEMU writes down every write to the card, and cuts.py cuts the start behind each."""
    n: int = 1
    archive: str = "right"
    owner: str | None = "good"
    verdict: str = CLOSED
    why: str | None = None
    drive: str = ""
    pulled: int = 0
    judged: str | None = None
    log: bool = False


NO = NOTHING
CASES = {
    "right": [Start(), Start(2)],
    "cuts": [Start(log=True), Start(2, log=True)],
    "late": [Start(owner="late-after=12")],
    "lingers": [Start(archive="lingers", why=r"^partition 3 was still taken, and was asked for 3 time\(s\) more\.$")],
    "again": [Start(), Start(verdict=NO, why=r"has a name that it should not have")],
    "second-first": [Start(2, verdict=NO, why=r"^/ should have one, and has not\.$")],
    "salt": [Start(archive="salt", verdict=NO, why=r"^/this-pool, byte \d+: it is not what has to be there\.$")],
    "key": [Start(archive="key", verdict=NO, why=r"^the pool's server (has ended|says what a whole pool gives no cause for: )")],
    "unit": [Start(archive="cm4", owner=None, verdict=NO)],
    "silent": [Start(owner="silent-into=20", verdict=NO, why=ENDED)],
    "stuck": [Start(owner="stuck-into=20", verdict=NO, why=ENDED)],
    "faster": [Start(owner="faster-into=20", verdict=NO, why=ENDED)],
    "repeats": [Start(archive="repeats", verdict=NO, why=r"^that is no card to write to\.$")],
    "refuses": [Start(archive="refuses", verdict=EARLY, why=r"^the pool's server does not say that everything is saved: -5\.$")],
    "goes-on": [Start(archive="goes-on", verdict=EARLY, why=r"^the pool's server does not end\.$")],
    "talks": [Start(archive="talks", verdict=EARLY, why=r"gives no cause for: stratumd: made up: a word too many$")],
    "kept": [Start(archive="kept", verdict=EARLY, why=r"^partition 3 has to have \d+ bytes, and answers -16\.$")],
    # That bit is set in the two labels at the far end and nowhere else, and one good label is enough for a server.
    "loses-a-bit": [Start(archive="loses-a-bit", judged=r"^the four labels are not the same in \d+ block\(s\), and 0 may be")],
    # That block is written again later, as all the first ones are.
    "first-lost": [Start(archive="first-lost")],
    "some-lost": [Start(archive="some-lost", verdict=EARLY, judged="any")],
    "all-lost": [Start(archive="all-lost", verdict=EARLY, judged="any")],
    # Stratum writes whole blocks, so there is no rest of a sector.
    "zeroes": [Start(archive="zeroes")],
    "withdrawn": [Start(owner="high-into=60", verdict=UNKNOWN, why=ENDED, drive=SLOW)],
    "pulled": [Start(verdict=UNKNOWN, drive=SLOW, pulled=10)],
    "hangs": [Start(archive="hangs", verdict=UNKNOWN, why=r"^a request has no answer for a minute\.$")],
}


def said_by(text):
    return re.findall(r"board-pool: ([^\r\n]*)", text)


def copy(a, b):
    subprocess.run(["cp", "-c" if sys.platform == "darwin" else "--sparse=always", str(a), str(b)], check=True)


def eject(path):
    q = socket.socket(socket.AF_UNIX); q.settimeout(20); q.connect(str(path)); f = q.makefile("rw"); f.readline()
    for ask in ({"execute": "qmp_capabilities"}, {"execute": "eject", "arguments": {"device": "card", "force": True}}):
        f.write(json.dumps(ask) + "\n"); f.flush()
        while "return" not in (a := json.loads(f.readline())):
            if "error" in a: raise Fault(f"QEMU does not take the card out: {a}")
    q.close()


def course(c, it, qmp, count):
    """What the machine has to say, up to its last line. And how many entries the log of the card's writes had at some of its lines: behind each of them the program waits before it goes on."""
    marks = {}
    verdict = it.verdict
    c.until("  random: BCM2711 generator reseed OK", "the generator's seed")
    c.until("board-pool: this machine runs from memory. Partition 3 of the card is a pool:", "the first program")
    if it.owner:
        c.until("warden: QEMU ONLY RAM write comparison", "the Warden"); c.until("board-owner: QEMU ONLY: the firmware is made up", "the made-up owner")
        print("    server:", c.until(rb"cardfs: card start (\d+) ms[\r\n]", "the time of the card's start")[1].decode(), "ms for the card's start", flush=True)
    if verdict != NOTHING:
        m = c.until(rb"board-pool: the pool is what this image wants, whole, looked at (\d+) time\(s\) in (\d+) s\.", "the half minute"); print(f"    looked at {m[1].decode()} times in {m[2].decode()} s", flush=True)
        if int(m[2]) < 30: raise Fault("it did not wait for half a minute")
        c.until("board-pool: the Warden gives leave to write.", "the leave"); began = time.time()
        c.until("board-pool: partition 3 is opened for writing. From here on something may be written.", "the opening for writing"); marks["open"] = count()
    if it.pulled: c.until(rb"board-pool: step %d of \d+, from call \d+: " % it.pulled, "the step at which the card goes out"); time.sleep(0.6); eject(qmp)
    if verdict == CLOSED:
        while m := c.until(rb"board-pool: (?:step (\d+) of \d+, from call \d+: |all steps are through\.)", "the next step", 1900):
            marks[m[1].decode() if m[1] else "through"] = count()
            if not m[1]: break
        print(f"    all steps within {time.time() - began:.0f} s", flush=True)
        c.until("board-pool: the pool's server answers that everything is saved.", "the answer to halt", 400); marks["saved"] = count()
        c.until(rb"board-pool: \d+ files with \d+ bytes and \d+ folders are read back from the card, and are what the list leaves\.", "the look behind the writing", 700)
        c.until(rb"cardfs: no request had to be repeated, at (?:25000|50000) kHz at most over 4 line\(s\)[\r\n]", "the server's last line")
    c.until("board-pool: " + verdict, "the verdict", 2400)
    end = time.time() + 4
    while time.time() < end: c.more(1)
    return marks


def words(judge, text, start, salt, verdict, why, owner):
    """What is wrong with all that it said, or None, and the line with its numbers."""
    ours = said_by(text); last = [i for i, s in enumerate(ours) if any(s.startswith(v) for v in ALL)]
    if len(last) != 1 or last[0] != len(ours) - 1 or not ours[-1].startswith(verdict): return f"the last lines are {ours[-3:]}", None
    row, _ = judge.calls(start, salt, judge.found_by(start, salt)); begins = {}
    for n, call in enumerate(row, 1): begins.setdefault(call.step, n)
    named = re.findall(r"board-pool: step (\d+) of (\d+), from call (\d+): (saved with halt alone: )?", text)
    steps = [tuple(map(int, m[:3])) for m in named]
    has = {call.step for call in row if call.what == "sync"}
    if bad := [m[0] for m in named if bool(m[3]) == (int(m[0]) in has)]: return f"the steps {bad} have a save of their own, and their lines say that they have none, or the other way round", None
    leave, shut = text.find("board-pool: the Warden gives leave to write."), text.find("cardfs: the pool's file is closed")
    if 0 <= shut < leave or leave < 0 <= shut: return "a file of the card was open for writing before the leave", None
    wanted = [(k, len(begins), n) for k, n in begins.items()]
    if steps != wanted[:len(steps)] or verdict == CLOSED and steps != wanted: return f"the steps that it names are not those of the text: {[p for p in zip(steps, wanted) if p[0] != p[1]][:2]}, {len(steps)}", None
    numbers = [m for s in ours if (m := re.fullmatch(r"calls: (synced=\d+ asked=\d+ short=(?:\d+|none) halt=(?:good|no))", s))]
    if (verdict == NOTHING) == bool(numbers) or len(numbers) > 1: return f"{len(numbers)} lines with numbers", None
    if verdict == CLOSED and numbers[0][1] != f"synced={max(n for n, x in enumerate(row, 1) if x.what == 'sync')} asked={len(row)} short=none halt=good": return f"its numbers are {numbers[0][1]}", None
    if why and not any(re.search(why, s) for s in ours): return f"it does not say {why!r}", None
    told = {"silent": "no answer comes", "stuck": "it stands still", "faster": "the highest rate is another one", "high": "the slot is switched"}.get((owner or "").split("-")[0])
    if told:
        when, wrote = text.find(f"QEMU ONLY: {told} from now on"), text.find("board-pool: step 1 of ")
        if when < 0: return "the owner never went wrong", numbers[0][1] if numbers else None
        if "board-pool: the Warden has not ended in order. Its own lines say why." not in text: return "whatever was seen first, it has to send the reader to the Warden's lines", numbers[0][1] if numbers else None
        if (wrote >= 0 and wrote < when) != (verdict != NOTHING): return "the owner went wrong in another part of the start, so this shows nothing", numbers[0][1] if numbers else None
    return None, numbers[0][1] if numbers else None


def changed(before, after, first):
    """How many pieces in front of that byte are not as they were."""
    with before.open("rb") as f, after.open("rb") as g, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as a, mmap.mmap(g.fileno(), 0, access=mmap.ACCESS_READ) as b:
        return sum(a[i:i + 65536] != b[i:i + 65536] for i in range(0, first, 65536))


def main():
    b = load("bb", tree / "tools/board-boots.py"); judge = load("judge", tree / "tools/board-pool-judge.py"); case = b.CASES["pi4_as_the_uconsole"]
    out.mkdir(); card, before, failed = out / "card.img", out / "before.img", None
    copy(files / "card.img", card)
    first = struct.unpack_from("<I", card.open("rb").read(512), 446 + 32 + 8)[0] * 512
    for nth, it in enumerate(CASES[CASE], 1):
        start, archive, owner, verdict, why = it[:5]; before.unlink(missing_ok=True); copy(card, before)
        ramfs, line = files / f"{archive}-{start}.cpio", files / f"start-{start}.card"; _, salt, _ = judge.told(line.read_bytes())
        never = [v for v in ALL if v != verdict]
        talk.BAD = re.compile("|".join([r"EXTINCTION:[^\r\n]*[\r\n]", "Thylacine login: ", r"RAN ON WITHOUT A WARDEN[^\r\n]*[\r\n]", *(f"board-pool: {re.escape(n)}[^\r\n]*[\r\n]" for n in never)]).encode())
        toks, reserve = b.fdt.decode(case.blob(b.scanned(), True)); t = list(toks)
        for name, value in (("linux,initrd-start", struct.pack(">I", AT)), ("linux,initrd-end", struct.pack(">I", AT + ramfs.stat().st_size)), *([("thylacine,qemu-owner", b""), ("thylacine,owner-scenario", owner.encode() + b"\0")] if owner else [])):
            b.prop(t, "chosen", name, value)
        (out / f"{nth}.tree").write_bytes(b.fdt.encode(t, reserve)); numbers, kept = None, out / f"{nth}.log"
        disk, count = ["-drive", f"if=none,id=card,format=raw,file={card}{it.drive}"], lambda: 0
        if it.log:
            kept.touch(); count = lambda: cuts.counted(kept)
            disk = ["-blockdev", json.dumps({"driver": "blklogwrites", "node-name": "card", "file": {"driver": "file", "filename": str(card)}, "log": {"driver": "file", "filename": str(kept)}, "log-sector-size": 512, "log-super-update-interval": 1}),
                    "-trace", "enable=sdcard_normal_command", "-trace", "enable=sdcard_write_block", "-D", str(out / f"{nth}.trace")]
        with tempfile.TemporaryDirectory() as d, (out / f"{nth}.qemu").open("wb") as log, (out / f"{nth}.timed").open("w") as timed:
            s = pathlib.Path(d)
            vm = subprocess.Popen([os.environ.get("THYLACINE_QEMU", "qemu-system-aarch64"), "-M", "raspi4b", "-kernel", str(tree / "build/kernel/thylacine.bin"), "-display", "none", "-monitor", "none", "-S",
                "-serial", "null", "-chardev", f"socket,id=wire,path={s / 'w'},server=on,wait=off,logfile={out / f'{nth}.serial'}", "-serial", "chardev:wire",
                "-gdb", f"unix:{s / 'g'},server=on,wait=off", "-qmp", f"unix:{s / 'q'},server=on,wait=off", *disk, "-device", "sd-card,drive=card,bus=/generic-sdhci/sd-bus",
                "-device", f"loader,file={out / f'{nth}.tree'},addr={case.tree:#x},force-raw=on", "-device", f"loader,file={ramfs},addr={AT:#x},force-raw=on"], stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
            try:
                began = time.time(); wire = b.Lines(s / "w", began + 30); b.Debugger(s / "g", began + 30).start(case.x0, case.entry)
                c = talk.Console(wire.s, timed, time.time(), LIMIT); marks = course(c, it, s / "q", count)
                if bad := talk.BAD.search(c.all): raise Fault(f"it said {bad[0]!r}")
                if c.over or vm.poll() is not None: raise Fault("the machine ended")
                failed, _ = words(judge, c.all.decode(errors="replace"), start, salt, verdict, why, owner)
            except (Fault, OSError, StopIteration) as e:
                failed = str(e) or repr(e)
            finally:
                # Whatever is wrong with its words, the judge gets the numbers.
                if m := re.findall(rb"board-pool: calls: ([^\r\n]*)[\r\n]", pathlib.Path(out / f"{nth}.serial").read_bytes()): numbers = m[-1].decode()
                # As one takes the power away: nobody is told, and what the machine had answered is in the file.
                vm.kill(); vm.wait(); timed.flush(); print(f"  start {nth}: {time.time() - began:.0f} s", flush=True)
                for said in (out / f"{nth}.timed").read_text().splitlines()[-40:]: print("   ", said[:230], flush=True)
        # A start that wrote nothing has left the card as it was, whatever that is.
        whole = verdict == NOTHING; n = changed(before, card, card.stat().st_size if whole else first)
        if n: failed = (failed + "; " if failed else "") + f"{n} pieces {'of the card' if whole else 'outside of partition 3'} have changed"
        if not whole:
            r = subprocess.run([sys.executable, "-B", str(tree / "tools/board-pool-judge.py"), str(card), str(files / "system.key"), str(line), str(out / f"{nth}.judged"), *(["closed"] if verdict == CLOSED else ["calls", numbers or ""])], text=True, capture_output=True, timeout=1200)
            print("    the judge:", *r.stdout.splitlines(), r.stderr[-300:], sep="\n      ", flush=True)
            refused = it.judged not in (None, "any")
            if (r.returncode != 1 if refused else r.returncode > (it.judged == "any")) and not failed: failed = f"the judge ends with {r.returncode}"
            if refused and not failed and not re.search(it.judged, r.stdout, re.M): failed = f"the judge does not say {it.judged!r}"
        if it.log and not failed:
            # Counted only when the log is all of it: the card before the start and every entry are the card behind it.
            n = len(cuts.requests(out / f"{nth}.trace", cuts.entries(kept))); print(f"    the log: {cuts.counted(kept)} writes in {n} requests, {marks['open']} of them before the opening for writing", flush=True)
            if marks["open"]: failed = "something was written before the partition was opened for writing"
            elif not cuts.whole(before, kept, card, out / "again.img"): failed = "the card before and the log are not the card behind it"
            (out / f"{nth}.marks").write_text(json.dumps(marks)); (out / f"{nth}.start").write_text(str(start)); copy(before, out / f"{nth}.before.img")
        if failed: failed = f"start {nth}: {failed}"; break
    before.unlink()
    print(f"PI-POOL FAIL {failed}" if failed else "PI-POOL PASS"); return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
