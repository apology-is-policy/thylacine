"""rehearse-write.py TREE ARCHIVES LINE OUT CASE [SECONDS]: QEMU's Raspberry Pi 4 ($THYLACINE_QEMU, 11.2 or later) with the public tree of the CM4 and the archive that writes to a card without a pool
(docs/BOARD-STORAGE-DESIGN.md section 13), over a card that is made here for LINE. What the machine says has to be what the case is for, and the Mac's judge (tools/board-write-card.py) looks at the card from
before and behind it. OUT/serial has what the machine says, OUT/timed the same by the time. A case that did not get to what it is for is a red. The last line is "PI-WRITE PASS" or "PI-WRITE FAIL why"."""
import importlib.util, os, pathlib, re, struct, subprocess, sys, tempfile, time


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path); m = importlib.util.module_from_spec(spec); sys.modules[name] = m; spec.loader.exec_module(m); return m


HERE = pathlib.Path(__file__).resolve().parent
sys.argv += ["240"][len(sys.argv) - 6:]
tree, archives, line, out = (pathlib.Path(a).resolve() for a in sys.argv[1:5])
CASE, LIMIT = sys.argv[5], int(sys.argv[6])
argv, sys.argv = sys.argv, sys.argv[:5]                       # it has arguments of its own
talk = load("talk", HERE / "pi-talk.py")
sys.argv = argv
SLOW = ",throttling.bps-write=100000"
RIGHT, NOTHING, EARLY = "THE CARD GIVES BACK WHAT WAS WRITTEN.", "NOTHING WAS WRITTEN.", "THE TEST ENDED EARLY"
NOT_THERE, NO_LEAVE = r"partition 3, byte %s: it is not what has to be there behind %s write\(s\)\.", r"the Warden gives no leave to write\.|the Warden has ended in place of a leave to write\."
ENDED = NO_LEAVE + r"|the Warden has ended\.|the card's server has ended\.|(?:partition 3|write \d+), byte \d+: \d+ bytes(?: asked for)?, answer -5\."
# The archive, what the owner does, the verdict, the line in front of it, and more on QEMU's drive.
CASES = {
    "right": ("right", "good", RIGHT, None, ""),
    "right-slow": ("right", "good", RIGHT, None, SLOW),
    "right-late": ("right", "late-after=12", RIGHT, None, ""),
    "other-plan": ("right", "good", NOTHING, NOT_THERE % (0, 0), ""),
    "old-byte": ("right", "good", NOTHING, NOT_THERE % (12 * 512 + 100, 0), ""),
    "silent": ("right", "silent-into=29", NOTHING, ENDED, ""),
    "stuck": ("right", "stuck-into=29", NOTHING, ENDED, ""),
    "faster": ("right", "faster-into=30", NOTHING, ENDED, ""),
    "repeats": ("repeats", "good", NOTHING, r"that is no card to write to\.", ""),
    "loses-a-bit": ("loses-a-bit", "good", EARLY, NOT_THERE % (r"\d+", r"\d+"), ""),
    "first-lost": ("first-lost", "good", EARLY, NOT_THERE % (100, 3), ""),
    "all-lost": ("all-lost", "good", EARLY, NOT_THERE % (100, 3), ""),
    "zeroes": ("zeroes", "good", EARLY, NOT_THERE % (r"\d+", r"\d+"), ""),
    "withdrawn": ("right", "high-into=36", EARLY, ENDED, SLOW),
    "pulled": ("right", "good", EARLY, ENDED, SLOW),
    "unit": ("cm4", None, NOTHING, r"the Warden has no card for us\.|the Warden has ended before the card was read\.", ""),
}
ARCHIVE, OWNER, VERDICT, WHY, DRIVE = CASES[CASE]
AT, NEW, OLD = 0x10000000, "fedcba9876543210", "0123456789abcdef"
NEVER = [RIGHT, NOTHING, EARLY]; NEVER.remove(VERDICT)
talk.BAD = re.compile("|".join([r"EXTINCTION:[^\r\n]*[\r\n]", "Thylacine login: ", r"RAN ON WITHOUT A WARDEN[^\r\n]*[\r\n]", *(f"board-write: {re.escape(n)}" for n in NEVER),
                                *([r"warden: discard[^\r\n]*[\r\n]", r"cardfs: [^\r\n]*NOT CLEAN[^\r\n]*[\r\n]"] if VERDICT == RIGHT else [])]).encode())
Fault = talk.Fault
CALLS, FILM = [], []                                          # every call of the list: its write, how much of it goes before, how much it has, and where. And the last one that the machine named, as the judge wants it


def behind(call):
    """How far it is when this call was answered whole."""
    k, done, length, _ = call
    return (k - 1, done + length, 0) if any(c[:2] == (k, done + length) for c in CALLS) else (k, 0, 0)


def copy(a, b):
    subprocess.run(["cp", "-c" if sys.platform == "darwin" else "--sparse=always", str(a), str(b)], check=True)


def eject(path):
    import json, socket
    q = socket.socket(socket.AF_UNIX); q.settimeout(20); q.connect(str(path)); f = q.makefile("rw"); f.readline()
    for ask in ({"execute": "qmp_capabilities"}, {"execute": "eject", "arguments": {"device": "card", "force": True}}):
        f.write(json.dumps(ask) + "\n"); f.flush()
        while "return" not in (a := json.loads(f.readline())):
            if "error" in a: raise Fault(f"QEMU does not take the card out: {a}")
    q.close()


def course(c, n, socket):
    """What the machine has to say, up to its last line."""
    c.until("  random: BCM2711 generator reseed OK", "the generator's seed")
    c.until("board-write: this machine runs from memory. The Warden is started once. Partition 3 of the card is written, at the places of one list, and read back.", "the first program")
    c.until("warden: board-owner pool-record=3 mmio=0xfe00b880+0x40 page=0xfe00b000 dma-max=" if CASE == "unit" else "warden: QEMU ONLY RAM write comparison", "the Warden")
    if OWNER: c.until("board-owner: QEMU ONLY: the firmware is made up", "the made-up owner")
    if CASE != "unit": print("    server:", c.until(rb"cardfs: card start (\d+) ms[\r\n]", "the time of the card's start")[1].decode(), "ms for the card's start")
    past = CASE in ("right", "right-slow", "right-late", "silent", "stuck", "repeats") or VERDICT == EARLY
    if past:
        m = c.until(rb"board-write: 5 writes that are not the next one of the list were asked for and refused\.\r?\n(?:[^\r\n]*\r?\n)*?board-write: the old bytes are all there, beside the places too, read (\d+) time\(s\) in (\d+) s\.", "the half minute")
        print(f"    read {m[1].decode()} times in {m[2].decode()} s")
        if int(m[2]) < 30: raise Fault("it did not wait for half a minute")
        # Without the server there is no health to read either.
        if CASE not in ("silent", "stuck"):
            c.until(rb"board-write: the card's server says: repeated=%d failed=0 held-back=0 khz=(?:25000|50000) lines=4\r?\n" % (CASE == "repeats"), "the server's health")
    if VERDICT != NOTHING:
        c.until("board-write: the Warden gives leave to write.", "the leave")
    if CASE == "pulled":
        c.until(rb"board-write: write 3 of \d+ from its byte 253952: ", "the third call of the long write"); time.sleep(0.6); eject(socket)          # the line comes three tenths of a second before the call
    if VERDICT == RIGHT:
        c.until(f"board-write: all {n} writes were answered. Now the flush, and everything is read again.", "the last answer")
        c.until(f"board-write: all {n} writes were answered and are read back right, with what lies beside them.", "the reading behind the writes")
        c.until(rb"cardfs: no request had to be repeated, at (?:25000|50000) kHz at most over 4 line\(s\)[\r\n]", "the server's last line")
    c.until("board-write: " + VERDICT, "the verdict")
    c.until("board-write: neither the card's server nor the slot's owner " + ("is seen. No card was served, so nothing shows that they would be." if CASE == "unit" else "runs. Both did while the card was served."), "what became of the two")
    c.until("board-write: RAM diagnostic only. Nothing was started from the card. No login or retry.", "the last line")
    end = time.time() + 4
    while time.time() < end: c.more(1)


def words(said, n):
    """What is wrong with all that it said, or None. And how far it says that the writes got: writes answered, bytes of the next one answered, and bytes more that were asked for."""
    ours = re.findall(r"board-write: ([^\r\n]*)", said)
    at = next(i for i, s in enumerate(ours) if s.startswith(VERDICT))
    # Behind an end among the writes its numbers come at once, in front of the verdict that has them too.
    early = VERDICT == EARLY and ours[at - 1].startswith("so far: ") and f"{EARLY}, AND SOMETHING WAS WRITTEN: {ours[at - 1][8:]} The Mac says what is there." == ours[at]
    if VERDICT == EARLY and not early: return f"the numbers are not said before the verdict, or are others: {ours[at - 1]!r}", None
    why = ours[at - 1 - early]
    if WHY and not re.fullmatch(WHY, why): return f"the reason is {why!r}", None
    print("    in front of the verdict:", why); print("   ", ours[at])
    # One line for each call: the write, how much of it went before, how much is asked for, and where.
    asked = [tuple(map(int, m)) for m in re.findall(rf"board-write: write (\d+) of {n} from its byte (\d+): (\d+) bytes at byte (\d+)\.", said)]
    if asked != CALLS[:len(asked)]: return f"the calls that it names are not those of the list: {asked}", None
    if (VERDICT == NOTHING) != (not asked): return f"{len(asked)} calls and this verdict", None
    if VERDICT == RIGHT and len(asked) != len(CALLS): return f"{len(asked)} of {len(CALLS)} calls", None
    far = (0, 0, 0)
    if VERDICT == EARLY:
        m = re.search(r"SOMETHING WAS WRITTEN: (\d+) write\(s\) were answered, then (\d+) bytes of the next one, and (\d+) more were asked for\.", ours[at])
        if not m: return "it does not say how far it was", None
        far = tuple(map(int, m.groups()))
        # The last call that was named was answered in part or not at all, or whole, or it did not go out any more.
        k, done, length, _ = asked[-1]
        if far not in map(behind, asked[-2:]) and not (far[0] == k - 1 and done <= far[1] < sum(far[1:]) == done + length): return f"the last call that was named is {asked[-1]}, and it was at {far}", far
        over = f"board-write: all {n} writes were answered. Now the flush" in said
        if over and far != (n, 0, 0): return f"all were answered, and it was at {far}", far
        FILM[:] = [(n, 0, 0) if over else (k - 1, done, length)]
        # What the failed call says of itself, and where the list has that write.
        if f := re.fullmatch(r"write (\d+), byte (\d+): (\d+) bytes, answer -?\d+\.", why):
            begins = next(at for k, done, _, at in CALLS if (k, done) == (int(f[1]), 0))
            if (int(f[1]) - 1, int(f[2]) - begins, int(f[3])) != far: return f"the call that failed is {f[0]!r}, and it was at {far}", far
        elif far[2]: return "a call was not answered, and no failure is said", far
    told = {"silent": "no answer comes", "stuck": "it stands still", "faster": "the highest rate is another one", "withdrawn": "the slot is switched"}.get(CASE)
    if told:
        when = said.find(f"QEMU ONLY: {told} from now on")
        if when < 0: return "the owner never went wrong", far
        half = said.find("board-write: the old bytes are all there")
        if CASE in ("silent", "stuck") and not when < half: return "it went wrong behind the half minute, so this shows nothing", far
        if CASE == "withdrawn" and not said.find("board-write: write 1 of") < when: return "it went wrong before the first write, so this shows nothing", far
    if CASE == "unit" and re.search(r"cardfs: |warden: cardfs |QEMU ONLY|partition [23], byte", said): return "something of a card is said", far
    if (CASE in ("repeats", "pulled")) != ("cardfs: NOT CLEAN" in said) and CASE not in ("withdrawn",): return "the server's last line is another one", far
    slow = [int(ms) for ms in re.findall(r"board-owner: the firmware took (\d+) ms for an answer, longer than for any before", said)]
    if (len(slow) > 0) != (CASE == "right-late") or any(not 2200 <= ms < 3000 for ms in slow): return f"slow answers that were told: {slow}", far
    return None, far


def judged(before, after, far):
    """What is wrong with what the Mac's judge says of the card, or None."""
    # Whoever has the film alone knows less: no fault with a card that is good, and no praise for one that lost what was answered.
    if VERDICT == EARLY:
        r = subprocess.run([sys.executable, "-B", str(tree / "tools/board-write-card.py"), "judge", str(before), str(after), str(line), "--far", *map(str, FILM[0])], text=True, capture_output=True, timeout=200)
        print(f"    held to the last line of the film, {FILM[0]}:", *r.stdout.splitlines(), r.stderr[-300:], sep="\n      ")
        if r.returncode != (CASE in ("loses-a-bit", "zeroes", "first-lost", "all-lost")): return f"held to the last line of the film, {FILM[0]}, the judge ends with {r.returncode}"
    held = [] if VERDICT == RIGHT else ["--far", *map(str, far or (0, 0, 0))]
    r = subprocess.run([sys.executable, "-B", str(tree / "tools/board-write-card.py"), "judge", str(before), str(after), str(line), *held], text=True, capture_output=True, timeout=200)
    said = r.stdout.splitlines(); print("    the judge:", *said, r.stderr[-300:], sep="\n      ")
    if CASE == "other-plan":                                  # other old bytes in the places from the start: that is no card of this line, and nothing is said of it
        return None if (r.returncode, said) == (2, []) and re.match(r"NO JUDGEMENT: ValueError: what lay there before is not what this card was made with: partition 3, sector \d+\n$", r.stderr) else "the judge takes another card"
    if r.returncode not in (0, 1) or not said: return "the judge does not judge"
    if VERDICT == RIGHT: return None if r.returncode == 0 and said[-1] == "THE CARD HAS THE FINAL BYTES OF THE WHOLE LIST" else "the judge finds something"
    here = {"loses-a-bit": any("no write goes there" in s for s in said), "zeroes": any("neither old nor new" in s for s in said),
            "first-lost": said[-4:-1] == ["no write is there whole", "of write 1 there are 0 of 8 sectors", "AND OF LATER ONES: [2, 3]"],
            "all-lost": "no write is there whole" in said}
    if CASE in here: return None if here[CASE] and r.returncode == 1 and said[-1].startswith("THE CARD HAS LESS THAN WAS ANSWERED") else "the judge does not see what was done"
    return None if r.returncode == 0 and said[-1] == "THE CARD HAS WHAT WAS ANSWERED, AND NOTHING THAT WAS NOT ASKED FOR" else f"the judge finds something else than {far}"


def main():
    sys.path.insert(0, str(tree / "tools"))
    b = load("bb", tree / "tools/board-boots.py"); tool = load("bw", tree / "tools/board-write-card.py")
    case = b.CASES["pi4_as_the_uconsole"]; out.mkdir()
    card, before, ramfs = out / "card.img", out / "before.img", archives / f"{ARCHIVE}.cpio"
    # Another plan is one with other old bytes: what is on the card is then not what the archive's line says.
    salts = ("1111111111111111" if CASE == "other-plan" else OLD, NEW)
    print("   ", tool.make(card, out / "line", int(salts[0], 16), int(salts[1], 16), 4096, None, 64, 96).strip())
    if (CASE != "other-plan") != ((out / "line").read_bytes() == line.read_bytes()): raise Fault("the card is not the archive's")
    size, n = card.stat().st_size, tool.told(line.read_bytes())[3]; listed = tool.writes(int(NEW, 16), n); count = len(listed)
    CALLS[:] = [(k, done, min(31 * 4096, length - done), at + done) for k, (at, length) in enumerate(listed, 1) for done in range(0, length, 31 * 4096)]
    if CASE == "old-byte":
        with card.open("r+b") as f:
            f.seek(size - n * 512 + 12 * 512 + 100); x = f.read(1)[0]; f.seek(-1, 1); f.write(bytes([x ^ 4]))
    copy(card, before)
    marks = [("thylacine,qemu-owner", b""), ("thylacine,owner-scenario", OWNER.encode() + b"\0")] if OWNER else []
    toks, reserve = b.fdt.decode(case.blob(b.scanned(), True)); t = list(toks)
    for name, value in (("linux,initrd-start", struct.pack(">I", AT)), ("linux,initrd-end", struct.pack(">I", AT + ramfs.stat().st_size)), *marks): b.prop(t, "chosen", name, value)
    (out / "tree").write_bytes(b.fdt.encode(t, reserve))
    failed = None
    with tempfile.TemporaryDirectory() as d, (out / "qemu").open("wb") as log, (out / "timed").open("w") as timed:
        s = pathlib.Path(d)
        vm = subprocess.Popen([os.environ.get("THYLACINE_QEMU", "qemu-system-aarch64"), "-M", "raspi4b", "-kernel", str(tree / "build/kernel/thylacine.bin"), "-display", "none", "-monitor", "none", "-S",
            "-serial", "null", "-chardev", f"socket,id=wire,path={s / 'w'},server=on,wait=off,logfile={out / 'serial'}", "-serial", "chardev:wire",
            "-gdb", f"unix:{s / 'g'},server=on,wait=off", "-qmp", f"unix:{s / 'q'},server=on,wait=off", "-drive", f"if=none,id=card,format=raw,file={card}{DRIVE}", "-device", "sd-card,drive=card,bus=/generic-sdhci/sd-bus",
            "-device", f"loader,file={out / 'tree'},addr={case.tree:#x},force-raw=on", "-device", f"loader,file={ramfs},addr={AT:#x},force-raw=on"], stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
        far = None
        try:
            began = time.time(); wire = b.Lines(s / "w", began + 30); b.Debugger(s / "g", began + 30).start(case.x0, case.entry)
            c = talk.Console(wire.s, timed, time.time(), LIMIT)
            course(c, count, s / "q")
            if bad := talk.BAD.search(c.all): raise Fault(f"it said {bad[0]!r}")
            if c.over or vm.poll() is not None: raise Fault("the machine ended")
            failed, far = words(c.all.decode(errors="replace"), count)
        except (Fault, OSError, StopIteration) as e:
            failed = str(e) or repr(e)
        finally:
            # As one takes the power away: nobody is told, and what the machine had answered is in the file.
            vm.kill(); vm.wait(); timed.flush()
            lines = (out / "timed").read_text().splitlines()
            for said in [x for x in lines if not re.search(r"board-write: write \d+ of", x)][-45:]: print("   ", said[:220], flush=True)
    why = judged(before, card, far)
    if why and not failed: failed = why
    same = subprocess.run(["cmp", "-s", str(before), str(card)]).returncode == 0
    if same != (VERDICT == NOTHING or CASE == "all-lost"): failed = (failed + "; " if failed else "") + ("the card is as it was" if same else "the card is not as it was")
    for path in (card, before): path.unlink()
    print(f"PI-WRITE FAIL {failed}" if failed else "PI-WRITE PASS"); return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
