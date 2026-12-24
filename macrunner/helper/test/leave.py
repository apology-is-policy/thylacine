#!/usr/bin/env python3
"""Whether a vCPU leaves the guest when it is asked to, and gets on when it need not
(qemu-patches, target/arm/hvf: a request to leave the guest; a vCPU that macOS holds at a store).

    macrunner/helper/test/leave.py [<qemu-system-aarch64>]     exit 0 pass, 1 fail

A request that comes while the vCPU leaves the guest for another reason was lost, and QEMU's monitor
then waited for ever. So a guest that asks a device all the time is asked for its registers, and
stopped and let go again, without a pause. Then guests that do one thing without end, at one
instruction or two: the watch over held vCPUs must take none of them for one. Last, a guest that drops
a line from the cache without end, while QEMU logs the writes to memory and has made it read-only for
that: the operation has to be made again, once the page is writable, and not be skipped each time."""
import json, os, pathlib, socket, struct, subprocess, sys, tempfile, time

HERE = pathlib.Path(__file__).resolve().parent
BUILD = os.environ.get("THYLACINE_MACRUNNER_BUILD", HERE.parents[2] / "build/macrunner")
QEMU = sys.argv[1] if len(sys.argv) > 1 else str(pathlib.Path(BUILD) / "helper/qemu-system-aarch64")
ASKED, PAUSED, PATIENCE, SPIN = 3000, 300, 5, 1.5

UART = 0xD2A12000                                  # mov x0, #0x09000000
GUESTS = {
    "a device": [UART, 0xB9401801, 0x17FFFFFF],    # ldr w1, [x0, #0x18]; b back
    "b .": [0x14000000],
    "wfe": [0xD503205F, 0x17FFFFFF],
    "dc ivac": [0xD2A84000, 0xD5087620, 0x17FFFFFF],                 # mov x0, #0x42000000; dc ivac, x0; b back
    "a word": [0x10000080, 0xB9400001, 0x35FFFFE1, 0x14000000, 1],   # adr x0; ldr w1, [x0]; cbnz back
}


class Machine:
    def __init__(self, work, name, *more):
        image = pathlib.Path(work) / "guest.bin"
        image.write_bytes(struct.pack(f"<{len(GUESTS[name])}I", *GUESTS[name]))
        ours, theirs = socket.socketpair()
        self.log = pathlib.Path(work) / "log"
        with open(self.log, "w") as log:
            self.qemu = subprocess.Popen(
                [QEMU, "-nodefaults", "-no-user-config", "-machine", "virt,gic-version=3,accel=hvf", "-cpu", "host",
                 "-m", "64", "-display", "none", "-kernel", image, "-chardev", f"socket,id=m,fd={theirs.fileno()}",
                 "-object", "monitor-qmp,id=q,chardev=m", *more],
                stdin=subprocess.DEVNULL, stderr=log, pass_fds=[theirs.fileno()])
        theirs.close()
        ours.settimeout(PATIENCE)
        self.line = ours
        self.words = ours.makefile("rb")
        self.words.readline()
        self.ask("qmp_capabilities")

    def ask(self, what, **how):
        self.line.sendall(json.dumps({"execute": what, "arguments": how}).encode() + b"\n")
        while True:
            said = self.words.readline()
            if not said:
                raise EOFError("QEMU has ended")
            said = json.loads(said)
            if "error" in said:
                raise RuntimeError(said["error"]["desc"])
            if "return" in said:
                return said["return"]

    def end(self):
        self.qemu.kill()
        self.qemu.wait()
        return self.log.read_text()


def leaves(work):
    machine = Machine(work, "a device")
    slowest, done, what = 0.0, 0, "its registers"
    try:
        for what, count, asks in (("its registers", ASKED, [("human-monitor-command", {"command-line": "info registers"})]),
                                  ("a stop", PAUSED, [("stop", {}), ("cont", {})])):
            for done in range(count):
                start = time.monotonic()
                for ask, how in asks:
                    machine.ask(ask, **how)
                slowest = max(slowest, time.monotonic() - start)
    except (TimeoutError, EOFError) as err:
        print(f"FAIL: after {done} times, asked for {what}: no answer in {PATIENCE} s ({err})")
        return False
    finally:
        log = machine.end()
    if log:
        print("FAIL: QEMU said:", log[:300])
        return False
    print(f"PASS: {ASKED} times its registers and {PAUSED} stops, the slowest in {slowest * 1000:.0f} ms")
    return True


def left_alone(work, name):
    machine = Machine(work, name, "-trace", "enable=hvf_vcpu_held")
    try:
        time.sleep(SPIN)
        pc = {next(w for w in machine.ask("human-monitor-command", **{"command-line": "info registers"}).split() if w.startswith("PC="))}
    finally:
        log = machine.end()
    if log:
        print(f"FAIL: {name}: taken for held {log.count('hvf_vcpu_held ')} times; QEMU said: {log[:300]}")
        return False
    print(f"PASS: {name}: {SPIN} s at {min(pc)}, left alone")
    return True


def made_again(work):
    machine = Machine(work, "dc ivac", "-trace", "enable=hvf_data_abort")
    try:
        machine.ask("calc-dirty-rate", **{"calc-time": 1, "mode": "dirty-bitmap"})
        time.sleep(1.5)
        machine.ask("human-monitor-command", **{"command-line": "info registers"})
    finally:
        log = machine.end()
    faults = log.count("hvf_data_abort ")
    if not 1 <= faults <= 20:
        print(f"FAIL: a cache operation on a page that is read-only for a moment: {faults} faults; QEMU said: {log[:300]}")
        return False
    print(f"PASS: a cache operation on a page that is read-only for a moment: {faults} faults")
    return True


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as work:
        good = [leaves(work)] + [left_alone(work, name) for name in ("b .", "wfe", "a word")] + [made_again(work)]
    sys.exit(0 if all(good) else 1)
