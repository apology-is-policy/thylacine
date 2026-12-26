#!/usr/bin/env python3
"""The key injector (tools/qmp-inject-key.py) sends its key while its log is stuck.

The guest's probe waits 3 s for the key. The injector used to write a log line
between the sentinel and the key, and on a disk that is writing out a boot's
pool image one such write took 4.3 s. Here its stdout is a pipe that is full
when the sentinel appears, so any write before the key holds it for good.

Three legs under a stand-in QEMU: the pipe is open (the control: the key comes,
and the log says both lines in order), the pipe is full (the key comes all the
same, and the log is whole once the pipe is read), and the old order, with the
line first, under a full pipe, where the key must NOT come.
"""
from pathlib import Path
import os
import select
import shutil
import socket
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parent.parent
TOOL = ROOT / "tools/qmp-inject-key.py"
CUE, SEEN = "the cue", "the key was seen"
LINE = 'injector: sentinel observed; sending key'
ANSWER = b'{"return": {}}\n'
SOON, NEVER = 10.0, 1.5     # the most a key may take that comes; how long one is waited for that must not

NEW = "    seen = time.time()\n    try:\n"
OLD = f'    seen = time.time()\n    lg("{LINE}", seen)\n    try:\n'


def fill(fd):
    """Not one more byte goes into the pipe."""
    os.set_blocking(fd, False)
    for size in (4096, 1):      # a write that does not fit whole is refused, so the last ones are single
        try:
            while True:
                os.write(fd, b"." * size)
        except BlockingIOError:
            pass
    os.set_blocking(fd, True)


def leg(source, full, comes):
    """None, or what is wrong."""
    d = Path(tempfile.mkdtemp(prefix="inj", dir="/tmp"))    # a socket's path has room for 104 bytes
    proc = None
    try:
        tool, log = d / "inject.py", d / "boot.log"
        tool.write_text(source)
        log.write_text("booting\n")
        server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        server.bind(str(d / "qmp"))
        server.listen(1)
        server.settimeout(SOON)
        out, into = os.pipe()
        proc = subprocess.Popen([sys.executable, str(tool), str(d / "qmp"), str(log), CUE, SEEN, "60"], stdout=into)
        conn, _ = server.accept()
        conn.settimeout(SOON)
        conn.sendall(b'{"QMP": {}}\n')
        if b"qmp_capabilities" not in conn.recv(4096):
            return "it does not begin with the capabilities"
        conn.sendall(ANSWER)
        said = b""
        while b"capabilities" not in said:
            if not select.select([out], [], [], SOON)[0]:
                return "it does not say that it is connected"
            said += os.read(out, 65536)
        if full:
            fill(into)
        with open(log, "a") as g:
            g.write(CUE + "\n")
        since = time.time()
        came = bool(select.select([conn], [], [], SOON if comes else NEVER)[0])
        if came != comes:
            return f"the key {'came' if came else 'did not come'}, {time.time() - since:.1f} s after the cue"
        if not comes:
            return None
        if b"send-key" not in conn.recv(4096):
            return "what came is not the key"
        conn.sendall(ANSWER)
        with open(log, "a") as g:
            g.write(SEEN + "\n")
        os.close(into)
        while more := os.read(out, 65536):
            said += more
        said = said.replace(b".", b"").decode(errors="replace")
        at = [said.find(x) for x in (LINE, "injector: send-key", "marker observed")]
        return None if 0 <= at[0] < at[1] < at[2] else f"the log is not whole: {said[-300:]!r}"
    finally:
        if proc:
            proc.kill()
            proc.wait()
        shutil.rmtree(d)


def main():
    source = TOOL.read_text()
    if source.count(NEW) != 1:
        sys.exit("FAIL the fault cannot be planted: the injector has changed, and this check with it")
    bad = 0
    for name, text, full, comes in (("the log can be written", source, False, True),
                                    ("the log is stuck", source, True, True),
                                    ("the line first, and the log is stuck", source.replace(NEW, OLD), True, False)):
        why = leg(text, full, comes)
        print(f"PASS {name}" if why is None else f"FAIL {name}: {why}", flush=True)
        bad |= why is not None
    sys.exit(bad)


if __name__ == "__main__":
    main()
