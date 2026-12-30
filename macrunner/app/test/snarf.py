#!/usr/bin/env python3
"""snarf.py <the app's program>: /mnt/mac/snarf through the app, as QEMU and a guest speak to it.

The app serves a line to this script and its `snarf` is a pasteboard of the script's own name, never
the person's. Looked at from outside: the text comes back, the version of the file's qid is the
pasteboard's change count and grows by one with a set, the two processes that use the pasteboard are
the app's, are no apps of their own to macOS, are replaced when they die, and end with the app
however that ends. A program that is no bundle is moved after its start, and twice deleted: then a
text that is not set is an errno, and so is an open for writing. Prints what is wrong, and PASS or
FAIL at the end; exit 0 or 1.
"""
import os
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time

HELLO, OPEN, DATA = 0, 1, 2
bad = []


def check(what, is_so):
    if not is_so:
        bad.append(what)
        print("BAD:", what)


def until(is_so, seconds=10):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        if is_so():
            return True
        time.sleep(0.02)
    return False


class Guest:
    """The guest's end of one channel, and 9P2000.L on it."""

    def __init__(self, conn):
        self.conn, self.tag = conn, 0
        self.put(HELLO, 0, struct.pack("<H4sI", 4, b"mac1", 65536))
        assert self.frame()[0] == HELLO
        self.put(OPEN, 1, b"")
        self.call(100, struct.pack("<IH8s", 65536, 8, b"9P2000.L"))
        self.call(104, struct.pack("<IIHHI", 1, 0xFFFFFFFF, 0, 0, 1000))

    def put(self, kind, chan, data):
        self.conn.sendall(struct.pack("<IBI", 9 + len(data), kind, chan) + data)

    def bytes(self, n):
        out = b""
        while len(out) < n:
            piece = self.conn.recv(n - len(out))
            if not piece:
                raise EOFError("the app closed the line")
            out += piece
        return out

    def frame(self):
        size, kind, _ = struct.unpack("<IBI", self.bytes(9))
        return kind, self.bytes(size - 9)

    def call(self, kind, body):
        """The reply's body, or the errno of an Rlerror."""
        self.tag += 1
        self.put(DATA, 1, struct.pack("<IBH", 7 + len(body), kind, self.tag) + body)
        reply = b""
        while len(reply) < 4 or len(reply) < struct.unpack("<I", reply[:4])[0]:
            reply += self.frame()[1]
        _, said, tag = struct.unpack("<IBH", reply[:7])
        assert tag == self.tag, "a reply to another request"
        return struct.unpack("<I", reply[7:11])[0] if said == 7 else reply[7:]

    def opened(self, flags):
        """0, or the errno, and then the fid is gone again."""
        self.call(110, struct.pack("<IIHH5s", 1, 2, 1, 5, b"snarf"))
        said = self.call(12, struct.pack("<II", 2, flags))
        if not isinstance(said, int):
            return 0
        self.clunk()
        return said

    def version(self):
        """The version of the file's qid, as a walk to it says it."""
        said = self.call(110, struct.pack("<IIHH5s", 1, 2, 1, 5, b"snarf"))
        assert not isinstance(said, int) and len(said) == 15, f"a walk to the file gave {said!r}"
        self.clunk()
        return struct.unpack("<HBIQ", said)[2]

    def clunk(self):
        said = self.call(120, struct.pack("<I", 2))
        return said if isinstance(said, int) else 0

    def read(self):
        assert self.opened(0) == 0
        said = self.call(116, struct.pack("<IQI", 2, 0, 4096))
        self.clunk()
        return said if isinstance(said, int) else said[4:]

    def write(self, text, before_the_clunk=lambda: None):
        """0, or the errno of the open or of the clunk."""
        errno = self.opened(1)
        if errno:
            return errno
        self.call(118, struct.pack("<IQI", 2, 0, len(text)) + text)
        before_the_clunk()
        return self.clunk()


def helpers(app):
    """The processes that `app` has started, and what they were started as."""
    out = subprocess.run(["ps", "-A", "-o", "pid=,ppid=,args="], capture_output=True, text=True).stdout
    rows = [line.split(None, 2) for line in out.splitlines()]
    return {int(r[0]): r[2] for r in rows if len(r) == 3 and r[1] == str(app.pid)}


def alive(pid):
    """One that has ended and that its parent has not looked at yet is not."""
    said = subprocess.run(["ps", "-o", "stat=", "-p", str(pid)], capture_output=True, text=True).stdout
    return said.strip() != "" and not said.startswith("Z")


def without_its_program(app, guest, at, in_a_set):
    """What the app's processes are made of is gone from the disk. They end in a set, or before one."""

    def ends_them():
        os.remove(at)
        own = helpers(app)
        for pid in own:
            os.kill(pid, signal.SIGKILL)
        check("they are killed", len(own) == 2 and until(lambda: not any(map(alive, own))))

    if in_a_set:
        check("a set before that", guest.write(b"before") == 0)
        said = guest.write(b"after", ends_them)
        check(f"a text that is not set is an errno: {said}", said == 5)
    else:
        ends_them()
    said = guest.opened(1)
    check(f"and so is the next open for writing: {said}", said == 5)
    said = guest.read()
    check(f"and a read: {said!r}", said == 5)
    check("and nothing was started", not any(map(alive, helpers(app))))


def main():
    program = os.path.abspath(sys.argv[1])
    name = f"org.thylacine.mac.test.line.{os.getpid()}"
    for words in ([], ["0"], ["0", name], ["0.0.1", name]):
        ended = subprocess.run([program, "--pasteboard", *words], stdin=subprocess.DEVNULL, timeout=20)
        check(f"another version is refused: {words} gave {ended.returncode}", ended.returncode == 2)
    with tempfile.TemporaryDirectory(prefix="ts.") as d:
        for n, end in enumerate((signal.SIGTERM, signal.SIGKILL, signal.SIGKILL, signal.SIGKILL)):
            at = os.path.join(d, str(n))
            listener = socket.socket(socket.AF_UNIX)
            listener.bind(at)
            listener.listen(1)
            listener.settimeout(20)
            starts = program
            if ".app/" not in program:
                starts = shutil.copy(program, at + ".first")
            app = subprocess.Popen([starts, "--mac-line", at, "--snarf-board", name, "--line-log", at + ".log"])
            try:
                conn, _ = listener.accept()
                conn.settimeout(20)
                guest = Guest(conn)
                check("no process before the first use", helpers(app) == {})
                if starts != program:
                    os.rename(starts, at + ".moved")
                begun = time.monotonic()
                check("a set", guest.write("from the gu\u00e9st".encode()) == 0)
                print(f"the first use took {time.monotonic() - begun:.3f} s")
                check("one process that sets", len(helpers(app)) == 1)
                said = guest.read()
                check(f"the text comes back: {said!r}", said == "from the gu\u00e9st".encode())
                own = helpers(app)
                check(f"two processes: {own}", len(own) == 2 and all("--pasteboard" in a for a in own.values()))
                apps = subprocess.run(["lsappinfo", "list"], capture_output=True, text=True, timeout=20).stdout
                print(f"macOS knows {apps.count('pid = ')} apps")
                check("macOS names no apps at all, so the next check says nothing", "pid = " in apps)
                check("they are apps of their own to macOS", not any(f"pid = {p} " in apps for p in own))
                was = guest.version()
                check(f"the file has a version: {was}", was > 0)
                for pid in own:
                    os.kill(pid, signal.SIGKILL)
                check("the next set is taken", guest.write(b"again") == 0)
                said = guest.version()
                check(f"it raised the version by one, though they died: {was}, {said}", said == was + 1)
                said = guest.read()
                check(f"after they died: {said!r}", said == b"again")
                check("a read leaves the version alone", guest.version() == was + 1)
                own = helpers(app)
                check(f"two others: {own}", len(own) == 2)
                if n >= 2 and starts != program:
                    without_its_program(app, guest, at + ".moved", in_a_set=n == 2)
                    continue
                app.send_signal(end)
                app.wait(20)
                check(f"they end with the app ({end.name})", until(lambda: not any(map(alive, own))))
            finally:
                app.kill()
                app.wait()
                listener.close()
    print("FAIL" if bad else "PASS")
    return bool(bad)


if __name__ == "__main__":
    sys.exit(main())
