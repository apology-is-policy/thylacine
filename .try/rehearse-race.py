"""THROWAWAY, made of card/rehearse-start2.py by next/race: two more scenarios, `raced` (a server that loses the race at the close for certain, and ends in order) and `raced-old` (the same with the server of 46904bb62, which has to end as it did on the real unit).
rehearse-start2.py (next/pi-read9.py for the owner of 05cbed4cb, whose word rests on two good answers) TREE WRITTEN-IMAGE CARD OUT [SECONDS [SCENARIO]]: QEMU's Raspberry Pi 4 (11.2 or later, $THYLACINE_QEMU, for its random number generator, without which the kernel starts no program) with the public tree of the CM4, the image that only reads a card
(docs/BOARD-STORAGE-DESIGN.md section 11, step 2, the rehearsal's packing) and CARD behind the SD host that the unit has. The tree gets the empty mark of the
rehearsal and nothing else of a card. CARD must have the same bytes afterwards. OUT/serial has what the machine says, OUT/timed the same by the time.
SCENARIO: `read` (the empty mark of the rehearsal without an owner), `writes` (an image whose Warden lets the pool be written: the reader has to refuse it), or what
`at-1v8` (`good`, and an archive whose driver reads a bus mode of 1.8 V out of the card's answer, for QEMU's card never names one: the server has to refuse it, once), `unit` (the archive and the kernel of the real card, no mark in the tree: QEMU's firmware has no good answer for the slot, so nothing may be served or read), or
the made-up owner is to do (`pulled` is `read` with a card that is taken out when partition 2 is through: the server has to say NOT CLEAN): `good`, or `high-after=3` and the like, which has to make the comparison void.
The last line is "PI-READ PASS" or "PI-READ FAIL why"."""
import errno, hashlib, importlib.util, json, os, socket, pathlib, re, struct, subprocess, sys, tempfile, time


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path); m = importlib.util.module_from_spec(spec); sys.modules[name] = m; spec.loader.exec_module(m); return m


sys.argv += ["240", "read"][len(sys.argv) - 5:]
LIMIT, SCENARIO = int(sys.argv[5]), sys.argv[6]
LATE = SCENARIO.startswith("late-after=")                      # right, and 2.5 s for each later answer: the comparison counts
UNKEPT = SCENARIO == "unkept"
DIES, OLD = SCENARIO == "warden-dies" or UNKEPT, SCENARIO == "old-warden"
LOST = ("-after=" in SCENARIO and not LATE) or DIES
# What has to hit the reading itself comes one to three seconds behind the card's start, and a quick machine has read all in one: so the card is a slow one there, five seconds for the two partitions.
AMID = DIES or (LOST and int(SCENARIO.split("=")[1]) >= 3 and not SCENARIO.startswith("stuck"))
# What the reader says of the two others: by whom it saw while the card was served, without an owner the server alone, and where there was no card for it nobody.
NOBODY = {2: "board-read: neither the card's server nor the slot's owner runs. Both did while the card was served.",
          1: "board-read: the card's server does not run any more. No owner of the slot was seen, then or now.",
          0: "board-read: neither the card's server nor the slot's owner is seen. No card was served, so nothing shows that they would be."}
GUARD = "board-owner: no second answer is like the first one. SD signalling or card reset state unverified. Card boot disabled."
RAN_ON = "board-read: THE CARD'S SERVER OR THE SLOT'S OWNER RAN ON WITHOUT A WARDEN."
talk = load("talk", pathlib.Path(__file__).resolve().parent / "pi-talk.py")
tree, ramfs, card, out = (pathlib.Path(a).resolve() for a in sys.argv[1:5])
AT = 0x10000000
RACED, FELL = SCENARIO in ("raced", "raced-old"), SCENARIO == "raced-old"
MARK = "cardfs: RACE FIXTURE: LOST: poll 1, revents 0x18, write -1"
UNIT, HIGH = SCENARIO == "unit", SCENARIO == "at-1v8"
PULLED, OFF = SCENARIO == "pulled", SCENARIO == "mmc-off"          # the tree says that the controller is not to be used
SLOT = "emmc2-bus@fe000000/mmc@7e340000"
MARKS = {"unit": [], "read": [("thylacine,qemu-read", b"")], "pulled": [("thylacine,qemu-read", b"")], "mmc-off": [("thylacine,qemu-read", b"")], "old-warden": [("thylacine,qemu-read", b"")],
         "warden-dies": [("thylacine,qemu-owner", b""), ("thylacine,owner-scenario", b"good\0"), ("thylacine,warden-dies", b"")],
         "unkept": [("thylacine,qemu-owner", b""), ("thylacine,owner-scenario", b"good\0"), ("thylacine,warden-dies", b"")],
         **dict.fromkeys(("at-1v8", "raced", "raced-old"), [("thylacine,qemu-owner", b""), ("thylacine,owner-scenario", b"good\0")]),
         "writes": [("thylacine,qemu-card", b""), ("bootargs", b"thylacine.smp thylacine.system-disk=card/2 thylacine.pool-disk=card/3\0")]}.get(
    SCENARIO, [("thylacine,qemu-owner", b""), ("thylacine,owner-scenario", SCENARIO.encode() + b"\0")])
talk.BAD = re.compile(rb"EXTINCTION:[^\r\n]*[\r\n]|Thylacine login: |board-read: THE CARD READS RIGHT") if LOST or PULLED or OFF or OLD or UNIT or HIGH or FELL or SCENARIO == "writes" else re.compile(rb"EXTINCTION:[^\r\n]*[\r\n]|Thylacine login: |board-read: [^\r\n]*VOID[^\r\n]*[\r\n]|board-read: [^\r\n]*(?:not what was written|sector \d+ of partition)[^\r\n]*[\r\n]|warden: discard[^\r\n]*[\r\n]|cardfs: NOT CLEAN[^\r\n]*[\r\n]")


def cause(scenario, void, said):
    """What is wrong with the reader's reason and with what the two others said of theirs, or None. Any reason that is not the word's end voids the run and shows nothing."""
    kind, _, n = scenario.partition("-after=")
    n = int(n or 3)
    amid = r"partition [23], byte \d+: \d+ bytes asked for, answer -5|the Warden has ended while the card was read"
    if not re.fullmatch(r"the Warden (?:has no card for us|has ended before the card was read)" if n < 3 else "the Warden has ended with 1" if kind == "stuck" else amid, void):
        return f"the reader's reason is {void!r}"
    discards = re.findall(r"warden: discard owner rehearsal: ([^\r\n]*)", said)
    if kind in ("warden-dies", "unkept"):
        return f"a Warden that dies says {discards}" if discards else None
    want = "board deadline expired" if kind == "stuck" else "owner closed stdout before READY" if n < 2 else "owner closed stdout(?: before SAME)?"
    if len(discards) != 1 or not re.fullmatch(want, discards[0]):
        return f"the Warden's reason is {discards}"
    if kind == "stuck":
        return None
    for line in (GUARD if n == 1 else "board-owner: the slot is not what it was, so the card's server has to end" if n else "SD signalling or card reset state unverified. Card boot disabled.",
                 {"refused": "board-owner: the firmware refuses the question with 0x80000001", "silent": "board-owner: the firmware gives no answer that can be read: Silent"}.get(kind, "board-owner: its level: 00030041 answered 80000008: 00000000 00000001")):
        if said.count(line) != 1:
            return f"the owner says {said.count(line)} times {line!r}"
    return None


def unit(said):
    """What is wrong with a start of the card's own archive on a machine whose firmware does not know the slot, or None."""
    for never in ("QEMU ONLY", "warden: cardfs ", "cardfs: ", "board-read: partition", "THE CARD READS RIGHT", "board-owner: no second answer"):
        if never in said:
            return f"it says {never!r}"
    for line in ("warden: board-owner record=3 mmio=0xfe00b880+0x40 page=0xfe00b000", "board-owner: its level: 00030041 answered 80000000: 00000084 00000000", "board-owner: SD signalling or card reset state unverified. Card boot disabled.",
                 "warden: discard board comparison: owner closed stdout before READY"):
        if said.count(line) != 1:
            return f"it says {said.count(line)} times {line!r}"
    return None


def asked(said):
    """What is wrong with what the card's server says of the card's voltage, or None. QEMU's card has the first mode and High Speed, as one at 3.3 V."""
    lines = re.findall(r"cardfs: (a card of \d+ MiB at |the card names [^\r\n]*)", said)
    if len(lines) != 2 or not lines[0].startswith("a card of ") or lines[1] != "the card names no bus mode of 1.8 V (8003)":
        return f"the server says {lines} of the card"
    return None


def high(said):
    """What is wrong with a start whose card says that it is still at 1.8 V, or None: one server, one sentence of it, and nothing of a disk."""
    lines = re.findall(r"cardfs: ([^\r\n]*)", said)
    if lines != ["the controller at 0xfe340000: the card's signals are still at 1.8 V, from whoever had it before: the bus modes that it names are 0x8007. The card gets no clock any more. Switch the machine off, take the card out and put it back: a restart is not enough. If it says so again, use another card"]:
        return f"the server says {lines}"
    if (n := said.count("warden: cardfs mmio=")) != 1:
        return f"the Warden starts {n} servers"
    for never in ("board-read: partition", "THE CARD READS RIGHT", GUARD):
        if never in said:
            return f"it says {never!r}"
    return None


def digest(path):
    """The size, and each run of data with its place: a write into a hole makes one more run, zeros too."""
    h, at = hashlib.sha256(), 0
    with path.open("rb") as f:
        end = os.fstat(f.fileno()).st_size; h.update(b"%d" % end)
        while at < end:
            try: data = os.lseek(f.fileno(), at, os.SEEK_DATA)
            except OSError as e:
                if e.errno == errno.ENXIO: break
                raise
            if not at <= data < end: raise OSError("bad data extent")
            at = os.lseek(f.fileno(), data, os.SEEK_HOLE)
            if not data < at <= end: raise OSError("bad hole offset")
            h.update(b"@%d+%d:" % (data, at - data)); os.lseek(f.fileno(), data, os.SEEK_SET)
            left = at - data
            while left and (b := os.read(f.fileno(), min(left, 1 << 20))): h.update(b); left -= len(b)
            if left: raise OSError("short read of a card extent")
    return h.hexdigest()


def pull(path):
    """Takes the card out, as a hand would: the medium goes, the slot stays."""
    q = socket.socket(socket.AF_UNIX); q.settimeout(10); q.connect(str(path)); f = q.makefile("rw")
    f.readline()
    for ask in ({"execute": "qmp_capabilities"}, {"execute": "eject", "arguments": {"device": "card", "force": True}}):
        f.write(json.dumps(ask) + "\n"); f.flush()
        while "return" not in (a := json.loads(f.readline())):
            if "error" in a: raise talk.Fault(f"QEMU does not take the card out: {a}")
    q.close()


def main():
    sys.path.insert(0, str(tree / "tools"))
    b = load("bb", tree / "tools/board-boots.py")
    case = b.CASES["pi4_as_the_uconsole"]
    out.mkdir()
    size, before = ramfs.stat().st_size, digest(card)
    toks, reserve = b.fdt.decode(case.blob(b.scanned(), True)); t = list(toks)
    for name, value in (("linux,initrd-start", struct.pack(">I", AT)), ("linux,initrd-end", struct.pack(">I", AT + size)), *MARKS):
        b.prop(t, "chosen", name, value)
    if OFF: b.prop(t, SLOT, "status", b"disabled\0")
    blob = b.fdt.encode(t, reserve); (out / "tree").write_bytes(blob)
    if SCENARIO != "writes" and (b"qemu-card" in blob or b"-disk=" in blob):
        print("PI-READ FAIL the tree has a word of a card that is started from"); return 1
    failed = None
    with tempfile.TemporaryDirectory() as d, (out / "qemu").open("wb") as log, (out / "timed").open("w") as timed:
        s = pathlib.Path(d)
        vm = subprocess.Popen([os.environ.get("THYLACINE_QEMU", "qemu-system-aarch64"), "-M", "raspi4b", "-kernel", str(tree / "build/kernel/thylacine.bin"), "-display", "none", "-monitor", "none", "-S",
            "-serial", "null", "-chardev", f"socket,id=wire,path={s / 'w'},server=on,wait=off,logfile={out / 'serial'}", "-serial", "chardev:wire",
            "-gdb", f"unix:{s / 'g'},server=on,wait=off", "-qmp", f"unix:{s / 'q'},server=on,wait=off",
            "-drive", f"if=none,id=card,format=raw,file={card}" + ",throttling.bps-read=450000" * AMID,
            "-device", "sd-card,drive=card,bus=/generic-sdhci/sd-bus",
            "-device", f"loader,file={out / 'tree'},addr={case.tree:#x},force-raw=on", "-device", f"loader,file={ramfs},addr={AT:#x},force-raw=on"],
            stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
        try:
            began = time.time()
            wire = b.Lines(s / "w", began + 30)
            b.Debugger(s / "g", began + 30).start(case.x0, case.entry)
            c = talk.Console(wire.s, timed, time.time(), LIMIT)
            c.until("  random: BCM2711 generator reseed OK", "the generator's seed")
            c.until("board-read: this machine runs from memory. The Warden is started once, the card is read and never written.", "the first program")
            c.until({"unit": "warden: board-owner record=3 mmio=0xfe00b880+0x40 page=0xfe00b000 dma-max=", "read": "warden: QEMU ONLY read rehearsal", "pulled": "warden: QEMU ONLY read rehearsal", "mmc-off": "warden: QEMU ONLY read rehearsal", "old-warden": "warden: QEMU ONLY read rehearsal", "writes": "warden: QEMU ONLY card clock and signalling fixture"}.get(SCENARIO, "warden: QEMU ONLY owner rehearsal"), "the rehearsal's Warden")
            if SCENARIO not in ("unit", "read", "pulled", "mmc-off", "old-warden", "writes"): c.until("board-owner: QEMU ONLY: the firmware is made up", "the made-up owner")
            if SCENARIO == "writes":
                c.until("board-read: partition 3 opened for writing has to answer 30, and answers 0.", "a pool that opens for writing")
            elif LOST:
                n = 9 if DIES else int(SCENARIO.split("=")[1])
                what = c.until(rb"board-read: (the Warden has (?:no card for us|ended before the card was read|ended while the card was read|ended with 1)|[^\r\n]* answer -?\d+)\.[\r\n]", "why it is void")[1].decode()
                print("    void:", what)
                early = "no card" in what or "before" in what
                if DIES and (b"partition 2 is through" not in c.all or b"partition 3 is through" in c.all): raise talk.Fault("the Warden did not die while partition 3 was read")
                # The server goes with its Warden, so the read under way fails, or the next look finds no Warden. One that knows no pipe reads on, and only the look tells.
                if DIES and what != "the Warden has ended while the card was read" and (UNKEPT or not re.fullmatch(r"partition 3, byte \d+: \d+ bytes asked for, answer -5", what)):
                    raise talk.Fault("the reader stops for another reason than the Warden's end")
                if AMID and b"board-read: partition 3 is through" in c.all: raise talk.Fault("all was read before anything went wrong")
                if early != (n < 3): raise talk.Fault(f"void at another place than {SCENARIO} asks for")
                said = c.all.decode(errors="replace")
                failure_end = c.at
                if not DIES and (n == 1) != (GUARD in said): raise talk.Fault("the owner stops at its second answer, or does not say so")
                if (n < 2) != ("cardfs: a card of" not in said): raise talk.Fault("the card's server and the owner's first word do not fit")
            if OLD:
                c.until("cardfs: nobody keeps this program: its input is no open pipe, or there is no thread to wait for its end", "a server that does not start")
                print("    void:", c.until(rb"board-read: (the Warden (?:has no card for us|has ended before the card was read))\.[\r\n]", "no card for the reader")[1].decode())
            if UNIT:
                c.until("board-owner: SD signalling or card reset state unverified. Card boot disabled.", "the owner's refusal")
                print("    void:", c.until(rb"board-read: (the Warden (?:has no card for us|has ended before the card was read))\.[\r\n]", "no card for the reader")[1].decode())
            if HIGH:
                c.until("cardfs: the controller at 0xfe340000: the card's signals are still at 1.8 V", "the server's refusal")
                print("    void:", c.until(rb"board-read: (the Warden (?:has no card for us|has ended before the card was read))\.[\r\n]", "no card for the reader")[1].decode())
            if OFF:
                print("    refused:", c.until(re.compile(rb"warden: /hw/(" + re.escape(SLOT).encode() + rb"/status has 9 bytes, starts \[64, 69, 73, 61, 62, 6c, 65, 64, 00\])[\r\n]").pattern, "the property that is refused")[1].decode())
            if PULLED:
                c.until(rb"board-read: partition 2 is through: \d+ places, \d+ bytes so far, 0 wrong reads\.", "partition 2")
                pull(s / "q")
                print("    void:", c.until(rb"board-read: (partition [^\r\n]* answer -5|the Warden has ended while the card was read)\.[\r\n]", "a read that fails")[1].decode())
            if RACED:
                for part in (2, 3): c.until(rf"board-read: partition {part} is through: \d+ places, \d+ bytes so far, 0 wrong reads\.".encode(), f"partition {part}")
                print("    fixture:", c.until(rb"cardfs: (RACE FIXTURE: [^\r\n]*)[\r\n]", "the fixture's word")[1].decode())
            if FELL: print("    void:", c.until(rb"board-read: (the Warden has ended with 1)\.[\r\n]", "why it is void")[1].decode())
            if LOST or PULLED or OFF or OLD or UNIT or HIGH or FELL or SCENARIO == "writes":
                c.until("board-read: the comparison is VOID. It says nothing of the card.", "the verdict")
            else:
                for part in () if RACED else (2, 3): c.until(rf"board-read: partition {part} is through: \d+ places, \d+ bytes so far, 0 wrong reads\.".encode(), f"partition {part}")
                c.until(rb"cardfs: no request had to be repeated, at \d+ kHz at most over 4 line\(s\)[\r\n]", "the server's last line")
                c.until(rb"board-read: \d+ bytes were compared, ", "how much that was")
                c.until("board-read: THE CARD READS RIGHT.", "the verdict")
                slow = re.findall(rb"board-owner: the firmware took (\d+) ms for an answer, longer than for any before", c.all)
                if (len(slow) > 0) != LATE or any(not 2200 <= int(ms) < 3000 for ms in slow) or slow != sorted(slow): raise talk.Fault(f"slow answers that were told: {slow}")
            two = 0 if OFF or OLD or UNIT or HIGH or (LOST and not DIES and n < 3) else 1 if SCENARIO in ("read", "pulled", "writes") else 2
            # The Warden that lets the pool be written stays, for the key that switches off, and so watches.
            says = RAN_ON if UNKEPT else "board-read: the Warden still runs." if SCENARIO == "writes" else NOBODY[two]
            if DIES: says += " That was seen before the session was closed."
            c.until(says, "what became of who had a part in the card")
            if SCENARIO == "writes" and (len(re.findall(rb"cardfs: the pool's file is closed: no request had to be repeated, ", c.all)) != 1 or b"ended normally (code 0). Both disks closed" not in c.all):
                raise talk.Fault("the server does not say that the pool was let go, or did not end")
            c.until("board-read: RAM diagnostic only. Nothing was started from the card. No login or retry.", "the last line")
            end = time.time() + 5
            while time.time() < end: c.more(1)                # it stays, and nothing comes behind it
            if not (LOST or PULLED or OFF or OLD or UNIT or HIGH or SCENARIO == "writes") and (why := asked(c.all.decode(errors="replace"))): raise talk.Fault(why)
            if RACED:
                said = c.all.decode(errors="replace"); n = int(FELL)
                for line, times in ((MARK, 1), ("RACE FIXTURE", 1), ("cardfs: the client does not take its answer; both disks are gone until the machine starts again", n),
                                    ("warden: discard owner rehearsal: child failed", n), ("warden: discard", n), ("cardfs: no request had to be repeated", 1 - n), ("THE CARD READS RIGHT", 1 - n), ("VOID", n)):
                    if said.count(line) != times: raise talk.Fault(f"it says {said.count(line)} times {line!r}, and not {times}")
            if OFF and (b"cardfs" in c.all or b"partition" in c.all): raise talk.Fault("something was started, or read")
            if OLD and re.search(rb"cardfs: a card of|board-read: partition", c.all): raise talk.Fault("a server that nobody keeps has touched the card")
            if HIGH and (why := high(c.all.decode(errors="replace"))): raise talk.Fault(why)
            if UNIT and (why := unit(c.all.decode(errors="replace"))): raise talk.Fault(why)
            if DIES:
                gone = c.all.find(b'name="cardfs"', c.all.find(b"proc: orphan"))
                if gone < 0: raise talk.Fault("the kernel does not say that the server lost its Warden")
                if (b"cardfs: " in c.all[gone:]) != UNKEPT: raise talk.Fault("a server that ends with its Warden says something first, or one that does not says nothing")
                for line in re.findall(rb"proc: orphan [^\r\n]*[\r\n]", c.all): print("   ", line.decode().strip())
            if PULLED:
                last = re.findall(rb"cardfs: ((?:NOT CLEAN|no request)[^\r\n]*)[\r\n]", c.all)
                if len(last) != 1 or not re.fullmatch(rb"NOT CLEAN, at \d+ kHz at most over 4 line\(s\); 1 request\(s\) failed for good, the last one with this: .+", last[0]):
                    raise talk.Fault(f"the server's last line is {last}")
            if LOST and SCENARIO.startswith("slow"):
                # The owner's console waits half a second. The reader may already have said
                # VOID and its final line. Match against the whole transcript, independent of recv cuts.
                where = c.all.find(b"board-owner: the slot is not what it was")
                if where < 0: raise talk.Fault("no reason from the owner")
                if where < failure_end: raise talk.Fault("the owner said why before the reader lost the card")
            if LOST and (why := cause(SCENARIO, what, c.all.decode(errors="replace"))): raise talk.Fault(why)
            if bad := talk.BAD.search(c.all): raise talk.Fault(f"it said {bad[0]!r}")
            if c.over or vm.poll() is not None: raise talk.Fault("the machine ended")
        except (talk.Fault, OSError) as e:
            failed = str(e)
        finally:
            timed.flush()
            for line in (out / "timed").read_text().splitlines()[-60:]: print("   ", line[:220], flush=True)
            vm.kill(); vm.wait()
    after = digest(card); print(f"the card before {before[:16]}, after {after[:16]}")
    if after != before: failed = (failed + "; " if failed else "") + "the card has other bytes than before"
    print(f"PI-READ FAIL {failed}" if failed else "PI-READ PASS"); return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
