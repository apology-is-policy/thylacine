#!/usr/bin/env python3
"""mac-app-fake -- the Mac app's end of the line to the Mac, for guest witnesses (docs/MAC-RUNNER.md 4.4).

It connects to the QEMU chardev socket behind the port `org.thylacine.mac`, speaks the channel
framing `mac1`, and runs one 9P2000.L session per channel over the tree version 1: `snarf` and an
empty `folders/`, and beside them `keymap`, whose layout never changes. It is written from 4.4, not from usr/lib/macline, so the guest's driver and this
file are two readings of the framing and a witness fails where they differ.

Every event it sees goes to --log as one line (`attach n_uname=1001 aname=''`, `snarf set 3 bytes
'hi\\n'`, `line malformed: ...`), flushed at once: the scenario asserts on the host's own record.

usage: mac-app-fake.py --socket <path> --log <path> [--snarf <text>] [--once]
  --once  serve one connection and exit when it ends (otherwise connect again, as the app does)
"""
import argparse
import os
import socket
import struct
import sys
import time

HELLO, OPEN, DATA, CLOSE, RESET = range(5)
VERSION = b"mac1"
MAXFRAME = 65536
SNARF_MAX = 16 << 20
# Before the driver's HELLO, bytes followed by this long with none was a cut line: the HELLO may
# have completed the cut frame as its last bytes (4.4).
CUT_WAIT = 5.0

# Linux errno values, as 9P2000.L carries them.
EPERM, ENOENT, EBADF, EACCES, EEXIST, ENOTDIR, EISDIR, EINVAL, EFBIG, EROFS, EPROTO, EOPNOTSUPP = (
    1, 2, 9, 13, 17, 20, 21, 22, 27, 30, 71, 95)
O_ACCMODE, O_WRONLY, O_RDWR = 3, 1, 2

QTDIR, QTFILE = 0x80, 0x00
S_IFDIR, S_IFREG = 0o040000, 0o100000
# The numbers that the app gives them too: the guest prints them (`qid`).
ROOT, SNARF, FOLDERS, KEYMAP = (1 << 63 | n for n in (1, 2, 3, 4))
NODES = {
    ROOT: (QTDIR, S_IFDIR | 0o700, {b"snarf": SNARF, b"folders": FOLDERS, b"keymap": KEYMAP}),
    SNARF: (QTFILE, S_IFREG | 0o600, None),
    FOLDERS: (QTDIR, S_IFDIR | 0o700, {}),
    KEYMAP: (QTFILE, S_IFREG | 0o400, None),
}
# The layout of the Mac's keys, which is the system's own for a US keyboard.
LAYOUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "usr", "lib", "keymap", "us")


class Malformed(Exception):
    pass


class Cut(Exception):
    pass


class Log:
    def __init__(self, path):
        self.f = open(path, "a", buffering=1)

    def __call__(self, line):
        self.f.write("%.3f %s\n" % (time.time(), line))
        self.f.flush()


def frame(kind, chan, data=b""):
    return struct.pack("<IBI", 9 + len(data), kind, chan) + data


def hello():
    return frame(HELLO, 0, struct.pack("<H", len(VERSION)) + VERSION + struct.pack("<I", MAXFRAME))


def s9(b):
    return struct.pack("<H", len(b)) + b


class Reader:
    """A 9P message body, read field by field; any short read is a protocol error."""

    def __init__(self, b):
        self.b, self.at = b, 0

    def take(self, n):
        if self.at + n > len(self.b):
            raise ValueError("short")
        v = self.b[self.at:self.at + n]
        self.at += n
        return v

    def u8(self):
        return self.take(1)[0]

    def u16(self):
        return struct.unpack("<H", self.take(2))[0]

    def u32(self):
        return struct.unpack("<I", self.take(4))[0]

    def u64(self):
        return struct.unpack("<Q", self.take(8))[0]

    def s(self):
        return self.take(self.u16())


def qid(node, version=0):
    return struct.pack("<BIQ", NODES[node][0], version, node)


class Session:
    """One channel's 9P2000.L session over the tree version 1."""

    def __init__(self, chan, log, state):
        self.chan, self.log, self.state = chan, log, state
        self.buf = b""
        self.msize = 8192
        self.uid = None
        self.fids = {}  # fid -> {"node", "mode" (None until opened), "snap", "wbuf"}
        self.waiting = {}  # tag -> the fid whose read of `keymap` waits for another layout

    def qid(self, node):
        """The version of snarf is how often it was set, as the Mac's change count says."""
        return qid(node, self.state["count"] if node == SNARF else 0)

    def clunked(self, f, how):
        """A fid's clunk: a write to snarf sets it, unless a part of it was refused. `how` heads the
        record of the hangup's or a Tversion's."""
        if f.get("refused"):
            self.log("chan %d %ssnarf not set: a write to it was refused" % (self.chan, how))
        elif "wbuf" in f:
            text = f["wbuf"].decode("utf-8", "replace").encode("utf-8")
            self.state["snarf"] = text
            self.state["count"] += 1
            self.log("chan %d %ssnarf set %d bytes %r" % (self.chan, how, len(text), text.decode("utf-8")))

    def hangup(self):
        """The channel hung up: every fid it holds is clunked, lowest first, and each clunk's
        effects run (Plan 9's lib9p destroys a connection's fids), as the app does. The record
        ends with the count, even of none: past that line every effect is recorded."""
        self.log("chan %d hangup: %d fid(s)" % (self.chan, self.clunk_all("hangup: ")))

    def clunk_all(self, how):
        """Every fid clunked, lowest first, each clunk's effects run: the count."""
        held = sorted(self.fids)
        for fid in held:
            self.clunked(self.fids.pop(fid), how)
        return len(held)

    def feed(self, data):
        """Bytes of the channel's stream in; the replies out."""
        self.buf += data
        out = b""
        while len(self.buf) >= 4:
            size = struct.unpack("<I", self.buf[:4])[0]
            if size < 7 or size > max(self.msize, 8192):
                raise Malformed("chan %d: 9P size %d" % (self.chan, size))
            if len(self.buf) < size:
                break
            msg, self.buf = self.buf[:size], self.buf[size:]
            t, tag = msg[4], struct.unpack("<H", msg[5:7])[0]
            try:
                if self.waits(t, tag, Reader(msg[7:])):
                    continue
                for old in self.over(t, Reader(msg[7:])):
                    out += struct.pack("<IBHI", 11, 7, old, EBADF)
                rtype, body = self.handle(t, Reader(msg[7:]))
            except ValueError:
                rtype, body = 7, struct.pack("<I", EPROTO)
            except OSError as e:
                rtype, body = 7, struct.pack("<I", e.errno)
            out += struct.pack("<IBH", 7 + len(body), rtype, tag) + body
        return out

    def waits(self, t, tag, r):
        """Whether it is a read of `keymap` from its beginning by a fid that has read it: that one waits
        for another layout, and here there is none."""
        if t != 116:
            return False
        fid, off = r.u32(), r.u64()
        f = self.fids.get(fid, {})
        if f.get("node") != KEYMAP or off != 0 or "snap" not in f:
            return False
        self.waiting[tag] = fid
        self.log("chan %d keymap read waits" % self.chan)
        return True

    def over(self, t, r):
        """The tags of the waiting reads that a clunk ends, with an errno. A Tflush ends one without a
        word, and so does a Tversion."""
        if t == 108:
            self.waiting.pop(r.u16(), None)
        elif t == 100:
            self.waiting.clear()
        elif t == 120:
            fid = r.u32()
            ends = [tag for tag, of in self.waiting.items() if of == fid]
            for tag in ends:
                del self.waiting[tag]
            return ends
        return []

    def walk(self, fid, newfid, names):
        """The qids of a walk from `fid`; newfid made when every name walked."""
        f = self.fid(fid)
        if f["mode"] is not None:
            raise OSError(EBADF, "walk of an open fid")
        if newfid != fid and newfid in self.fids:
            raise OSError(EEXIST, "newfid")
        node, qids = f["node"], []
        for name in names:
            kids = NODES[node][2]
            if name == b"..":
                nxt = ROOT
            elif kids is None:
                nxt = None
            else:
                nxt = kids.get(name)
            if nxt is None:
                break
            node = nxt
            qids.append(self.qid(node))
        if names and not qids:
            raise OSError(ENOENT, "walk")
        if len(qids) == len(names):
            self.fids[newfid] = {"node": node, "mode": None}
        return qids

    def fid(self, n):
        f = self.fids.get(n)
        if f is None:
            raise OSError(EBADF, "fid")
        return f

    def handle(self, t, r):
        if t == 100:  # Tversion msize[4] version[s]
            msize, version = r.u32(), r.s()
            self.msize = min(msize, MAXFRAME)
            # A Tversion clunks every fid and runs each clunk's effects, as the hangup does.
            self.clunk_all("version: ")
            self.log("chan %d version msize=%d %r" % (self.chan, msize, version.decode("latin-1")))
            return 101, struct.pack("<I", self.msize) + s9(b"9P2000.L" if version == b"9P2000.L" else b"unknown")
        if t == 104:  # Tattach fid afid uname aname n_uname
            fid, _afid, uname, aname, n_uname = r.u32(), r.u32(), r.s(), r.s(), r.u32()
            self.log("chan %d attach n_uname=%d uname=%r aname=%r" % (
                self.chan, n_uname, uname.decode("latin-1"), aname.decode("latin-1")))
            if aname != b"":
                raise OSError(ENOENT, "aname")
            if fid in self.fids:
                raise OSError(EEXIST, "fid")
            self.uid = n_uname
            self.fids[fid] = {"node": ROOT, "mode": None}
            return 105, qid(ROOT)
        if t == 110:  # Twalk fid newfid nwname wname*
            fid, newfid, n = r.u32(), r.u32(), r.u16()
            names = [r.s() for _ in range(n)]
            start = self.fids.get(fid)
            words = (self.chan, "no fid" if start is None else repr(self.name(start["node"])),
                     repr([x.decode("latin-1") for x in names]))
            try:
                qids = self.walk(fid, newfid, names)
            except OSError as e:
                self.log("chan %d walk %s %s -> errno %d" % (words + (e.errno,)))
                raise
            self.log("chan %d walk %s %s -> %d of %d" % (words + (len(qids), len(names))))
            return 111, struct.pack("<H", len(qids)) + b"".join(qids)
        if t == 12:  # Tlopen fid flags
            fid, flags = r.u32(), r.u32()
            f = self.fid(fid)
            acc = flags & O_ACCMODE
            node = f["node"]
            if NODES[node][0] == QTDIR and acc != 0:
                raise OSError(EISDIR, "dir")
            if node == SNARF and acc == O_RDWR or node == KEYMAP and acc != 0:
                raise OSError(EACCES, "not both at once, and a layout is read only")
            f["mode"] = acc
            if node == SNARF and acc == O_WRONLY:
                f["wbuf"] = b""
            self.log("chan %d open %s flags=%#o" % (self.chan, self.name(node), flags))
            return 13, self.qid(node) + struct.pack("<I", 0)
        if t == 116:  # Tread fid offset count
            fid, off, count = r.u32(), r.u64(), r.u32()
            f = self.fid(fid)
            if f["mode"] is None or f["mode"] == O_WRONLY:
                raise OSError(EBADF, "not open for reading")
            if f["node"] not in (SNARF, KEYMAP):
                raise OSError(EISDIR, "dir")
            if f["node"] == KEYMAP and off == 0:
                with open(LAYOUT, "rb") as layout:
                    f["snap"] = layout.read()
                self.log("chan %d keymap read %d bytes" % (self.chan, len(f["snap"])))
            elif off == 0:
                f["snap"] = self.state["snarf"]
                self.log("chan %d snarf read %d bytes" % (self.chan, len(f["snap"])))
            snap = f.get("snap", b"")
            if len(snap) > SNARF_MAX:
                raise OSError(EFBIG, "snarf")
            data = snap[off:off + min(count, self.msize - 11)]
            return 117, struct.pack("<I", len(data)) + data
        if t == 118:  # Twrite fid offset count data
            fid, _off, count = r.u32(), r.u64(), r.u32()
            data = r.take(count)
            f = self.fid(fid)
            if f["node"] != SNARF or f["mode"] != O_WRONLY:
                raise OSError(EBADF, "not open for writing")
            if f.get("refused") or len(f["wbuf"]) + len(data) > SNARF_MAX:
                f["refused"], f["wbuf"] = True, b""
                raise OSError(EFBIG, "snarf")
            f["wbuf"] += data
            return 119, struct.pack("<I", len(data))
        if t == 120:  # Tclunk fid
            fid = r.u32()
            f = self.fid(fid)
            del self.fids[fid]
            self.clunked(f, "")
            return 121, b""
        if t == 24:  # Tgetattr fid request_mask
            fid, _mask = r.u32(), r.u64()
            node = self.fid(fid)["node"]
            uid = self.uid or 0
            body = struct.pack("<Q", 0x3FFF) + self.qid(node) + struct.pack(
                "<IIIQQQQQ", NODES[node][1], uid, uid, 1, 0, 0, 4096, 0) + b"\0" * (8 * 10)
            return 25, body
        if t == 40:  # Treaddir fid offset count
            fid, off, count = r.u32(), r.u64(), r.u32()
            f = self.fid(fid)
            kids = NODES[f["node"]][2]
            if kids is None or f["mode"] is None:
                raise OSError(ENOTDIR if kids is None else EBADF, "readdir")
            out, i = b"", 0
            for i, (name, node) in enumerate(sorted(kids.items()), start=1):
                if i <= off:
                    continue
                ent = qid(node) + struct.pack("<QB", i, 4 if NODES[node][0] == QTDIR else 8) + s9(name)
                if len(out) + len(ent) > count:
                    break
                out += ent
            return 41, struct.pack("<I", len(out)) + out
        if t == 26:  # Tsetattr fid valid mode uid gid size ...
            fid, valid = r.u32(), r.u32()
            r.u32(), r.u32(), r.u32()
            size = r.u64()
            node = self.fid(fid)["node"]
            if valid & (0x2 | 0x4):
                raise OSError(EPERM, "ownership")
            if valid & 0x8 and not (node == SNARF and size == 0):
                raise OSError(EINVAL, "size")
            return 27, b""
        if t == 108:  # Tflush oldtag
            r.u16()
            return 109, b""
        if t == 8:  # Tstatfs fid
            self.fid(r.u32())
            return 9, struct.pack("<IIQQQQQQI", 0x01021997, 4096, 0, 0, 0, 0, 0, 0, 255)
        self.log("chan %d unanswered T%d" % (self.chan, t))
        raise OSError(EOPNOTSUPP, "op")

    def name(self, node):
        return {ROOT: "/", SNARF: "snarf", FOLDERS: "folders", KEYMAP: "keymap"}[node]


class Line:
    """The app's end of the line: frames in, sessions per channel, frames out."""

    def __init__(self, sock, log, state):
        self.sock, self.log, self.state = sock, log, state
        self.buf = b""
        self.peer_max = None
        self.chans = {}  # chan -> Session, or "sent" once this end's CLOSE went

    def send(self, b):
        self.sock.sendall(b)

    def data(self, chan, b):
        room = self.peer_max - 9
        for i in range(0, len(b), room):
            self.send(frame(DATA, chan, b[i:i + room]))

    def frames(self):
        while len(self.buf) >= 4:
            size = struct.unpack("<I", self.buf[:4])[0]
            if size < 9 or size > MAXFRAME:
                raise Malformed("size %d" % size)
            if len(self.buf) >= 5 and self.buf[4] > RESET:
                raise Malformed("type %d" % self.buf[4])
            if len(self.buf) < size:
                return
            f, self.buf = self.buf[:size], self.buf[size:]
            yield f[4], struct.unpack("<I", f[5:9])[0], f[9:]

    def run(self):
        # Until the driver's HELLO a read waits at most CUT_WAIT; past it, as long as it takes.
        self.sock.settimeout(CUT_WAIT)
        seen = 0
        while True:
            try:
                b = self.sock.recv(65536)
            except socket.timeout:
                # Nothing yet is a VM not up; bytes and then nothing, with no HELLO, is a cut line.
                # (socket.timeout, not TimeoutError: they are one class only from Python 3.10.)
                if seen:
                    raise Cut(seen, len(self.buf))
                continue
            if not b:
                self.log("line closed by QEMU")
                return
            seen += len(b)
            self.buf += b
            for kind, chan, data in list(self.frames()):
                self.frame(kind, chan, data)

    def frame(self, kind, chan, data):
        if self.peer_max is None:
            if kind != HELLO:
                self.log("discarded %d on chan %d before the driver's HELLO" % (kind, chan))
                return
            if chan != 0 or len(data) < 2:
                raise Malformed("hello")
            n = struct.unpack("<H", data[:2])[0]
            if len(data) != 2 + n + 4 or data[2:2 + n] != VERSION:
                raise Malformed("hello version %r" % data[2:2 + n])
            m = struct.unpack("<I", data[2 + n:])[0]
            if m < 4096:
                raise Malformed("hello maxframe %d" % m)
            self.peer_max = m
            self.log("hello maxframe=%d" % m)
            self.send(hello())
            self.sock.settimeout(None)
            return
        if kind == HELLO:
            raise Malformed("second hello")
        if kind == RESET:
            if chan != 0 or data:
                raise Malformed("reset on chan %d" % chan)
            self.log("reset by the driver")
            raise Malformed("reset")
        if kind == OPEN:
            if chan == 0 or data or chan in self.chans:
                raise Malformed("open %d" % chan)
            self.chans[chan] = Session(chan, self.log, self.state)
            self.log("open chan %d" % chan)
            return
        s = self.chans.get(chan)
        if kind == DATA:
            if s is None:
                raise Malformed("data on chan %d not open" % chan)
            if s == "sent":
                return
            reply = s.feed(data)
            if reply:
                self.data(chan, reply)
            return
        if kind == CLOSE:
            if s is None or data:
                raise Malformed("close %d" % chan)
            del self.chans[chan]
            if s != "sent":
                s.hangup()
                self.send(frame(CLOSE, chan))
            self.log("close chan %d" % chan)

    def hangup(self):
        """The line went: every channel hangs up."""
        for chan in sorted(self.chans):
            s = self.chans.pop(chan)
            if s != "sent":
                s.hangup()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--socket", required=True)
    ap.add_argument("--log", required=True)
    ap.add_argument("--snarf", default="")
    ap.add_argument("--once", action="store_true")
    a = ap.parse_args()
    log = Log(a.log)
    state = {"snarf": a.snarf.encode("utf-8"), "count": 1}
    log("start pid=%d socket=%s" % (os.getpid(), a.socket))
    while True:
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        try:
            sock.connect(a.socket)
        except OSError:
            sock.close()
            time.sleep(0.2)
            continue
        log("connected")
        line = Line(sock, log, state)
        try:
            line.run()
        except Malformed as e:
            log("line malformed: %s" % e)
        except Cut as e:
            log("line cut: %d byte(s) before the driver's HELLO, %d of an unfinished frame" % e.args)
        except OSError as e:
            log("line error: %s" % e)
        finally:
            line.hangup()
            sock.close()
        if a.once:
            return 0


if __name__ == "__main__":
    sys.exit(main())
