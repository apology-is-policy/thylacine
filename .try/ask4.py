"""ask4.py TREE RAMFS OUT KERNEL [none]: the first start of the unit with the files that go on its card, at the addresses of its config.txt (kernel 0x80000, tree 0x4000000, archive 0x8000000),
on a QEMU that has the board's random number generator ($THYLACINE_QEMU, 11.2.0). `none`: without the generator, and the ordinary kernel has to refuse to start any program. QEMU's Raspberry Pi 4 with the public tree of the CM4 and an image that only asks
(docs/BOARD-STORAGE-DESIGN.md section 11, step 1): no card, no card words, no mark of QEMU's card. The console is the AUX UART, as
on the unit. OUT/serial has what the machine says, OUT/timed the same by the time. The last line is "PI-ASK PASS" or "PI-ASK FAIL why"."""
import importlib.util, os, pathlib, re, struct, subprocess, sys, tempfile, time


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path); m = importlib.util.module_from_spec(spec); sys.modules[name] = m; spec.loader.exec_module(m); return m


TWO, NONE, KERNEL = False, sys.argv[5:] == ["none"], pathlib.Path(sys.argv[4]).resolve()
del sys.argv[5:]
talk = load("talk", pathlib.Path(__file__).resolve().parent / "pi-talk.py")
tree, ramfs, out = (pathlib.Path(a).resolve() for a in sys.argv[1:4])
LIMIT = 240
BOX = "soc/mailbox@7e00b880"
AT, TREE = 0x8000000, 0x4000000
BAD = re.compile(rb"EXTINCTION:[^\r\n]*[\r\n]|cardfs|Thylacine login: |QEMU ONLY")


def main():
    sys.path.insert(0, str(tree / "tools"))
    b = load("bb", tree / "tools/board-boots.py")
    case = b.CASES["pi4_as_the_uconsole"]
    out.mkdir()
    size = ramfs.stat().st_size
    toks, reserve = b.fdt.decode(case.blob(b.scanned(), not NONE)); t = list(toks)
    b.prop(t, "chosen", "linux,initrd-start", struct.pack(">I", AT)); b.prop(t, "chosen", "linux,initrd-end", struct.pack(">I", AT + size))
    if TWO: b.prop(t, BOX, "linux,phandle", struct.pack(">I", 0x7ffffff1))
    (out / "tree").write_bytes(b.fdt.encode(t, reserve))
    if b"card" in b"".join(x for x in (out / "tree").read_bytes().split(b"\0") if x.startswith(b"thylacine")):
        print("PI-ASK FAIL the tree has a word of a card"); return 1
    with tempfile.TemporaryDirectory() as d, (out / "qemu").open("wb") as log, (out / "timed").open("w") as timed:
        s = pathlib.Path(d)
        vm = subprocess.Popen([os.environ["THYLACINE_QEMU"], "-M", "raspi4b", "-kernel", str(KERNEL), "-display", "none", "-monitor", "none", "-S",
            "-serial", "null", "-chardev", f"socket,id=wire,path={s / 'w'},server=on,wait=off,logfile={out / 'serial'}", "-serial", "chardev:wire",
            "-gdb", f"unix:{s / 'g'},server=on,wait=off",
            "-device", f"loader,file={out / 'tree'},addr={TREE:#x},force-raw=on", "-device", f"loader,file={ramfs},addr={AT:#x},force-raw=on"],
            stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
        c = None
        try:
            began = time.time()
            wire = b.Lines(s / "w", began + 30)
            b.Debugger(s / "g", began + 30).start(TREE, case.entry)
            c = talk.Console(wire.s, timed, time.time(), LIMIT)
            if NONE:
                m = re.compile(rb"EXTINCTION: ([^\r\n]*)[\r\n]"); end = time.time() + 120
                while not m.search(c.all) and time.time() < end and not c.over: c.more(1)
                got = m.search(c.all); print("    without the generator:", got and got[1].decode())
                if not got or b"CSPRNG unseeded" not in got[1] or b"board-first" in c.all: raise talk.Fault("the ordinary kernel started a program without randomness, or says nothing")
                return 0 if print("PI-ASK PASS") is None else 1
            c.until("random: BCM2711 generator reseed OK", "the random number generator")
            c.until("board-first: this machine runs from memory. The Warden is started once, and nothing else.", "the first program")
            if TWO:
                print("    refused:", c.until(rb"warden: /hw/(" + re.escape(BOX).encode() + rb"/linux,phandle has 4 bytes, starts \[7f, ff, ff, f1\])[\r\n]", "the property that is refused")[1].decode())
                c.until(rb"board-first: the Warden has ended with [1-9]", "the end of the look")
                if b"board-owner" in c.all: raise talk.Fault("the owner was started")
            else:
                c.until("board-owner: ", "the owner")
                c.until("board-first: the Warden has ended with 0. The look is complete.", "the end of the look")
            c.until("board-first: RAM diagnostic only. No disk was opened. No login or retry.", "the last line")
            end = time.time() + 5
            while time.time() < end: c.more(1)                # it stays, and nothing comes behind it
            if bad := BAD.search(c.all): raise talk.Fault(f"it said {bad[0]!r}")
            if c.over or vm.poll() is not None: raise talk.Fault("the machine ended")
        except (talk.Fault, OSError) as e:
            print(f"PI-ASK FAIL {e}"); return 1
        finally:
            timed.flush()
            for line in (out / "timed").read_text().splitlines()[-40:]: print("   ", line[:200], flush=True)
            vm.kill(); vm.wait()
    print("PI-ASK PASS"); return 0


if __name__ == "__main__":
    sys.exit(main())
