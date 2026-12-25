#!/usr/bin/env python3
"""The sound device against a guest that keeps the rules, and against one that does not (qemu-patches, virtio-snd).

There is no guest here: QEMU does what this script writes to the machine's memory, over qtest, and its clock moves when
it is told to. The first cases are a driver as it should be: a sound comes out whole and once, also in a machine that
was saved and restored in the middle of it. The others are a guest that is out for the helper, which runs with the
authority of the person at the Mac: answers and interrupts that point at the device's own registers, commands in any
order, messages of any size, queues that are reset one by one. SEED changes what the last case does.

  macrunner/helper/test/sound.py [<qemu-system-aarch64> [case ...]]     exit 0 pass, 1 fail
"""
import json
import os
import random
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
BUILD = os.environ.get("THYLACINE_MACRUNNER_BUILD", os.path.join(HERE, "../../../build/macrunner"))
ECAM, BAR1, BAR4, RAM = 0x3f000000, 0x10000000, 0x10100000, 0x40000000
CTL, EVT, TX, RX = range(4)
INFO, SET, PREPARE, RELEASE, START, STOP = 0x100, 0x101, 0x102, 0x103, 0x104, 0x105
OK, BAD_MSG, NOT_SUPP = 0x8000, 0x8001, 0x8002
STATUS, SELECT, RESET = 0x14, 0x16, 0x3a
MEMORY = 256 << 20
P = 2048                                            # a period: 512 frames, 10.67 ms at 48 kHz
MIXER = 4096                                        # what QEMU's mixer holds for a wav file: 1024 frames


class Bad(Exception):
    pass


class Line:
    """A socket that QEMU connects to; lines both ways."""
    def __init__(self, path):
        self.s = socket.socket(socket.AF_UNIX); self.s.bind(path); self.s.listen(1); self.s.settimeout(8); self.f = None

    def accept(self):
        try:
            c, _ = self.s.accept()
        except socket.timeout:
            raise Bad("QEMU does not start")
        c.settimeout(8); self.c = c; self.f = c.makefile("rb")

    def say(self, text):
        try:
            self.c.sendall(text.encode() + b"\n")
        except OSError:
            raise Bad("QEMU is gone")

    def hear(self):
        try:
            line = self.f.readline()
        except socket.timeout:
            raise Bad("QEMU does not answer (it hangs)")
        except OSError:
            raise Bad("QEMU is gone")
        if not line:
            raise Bad("QEMU is gone")
        return line.decode().strip()


made = []                                           # every machine of a case, to be ended with it


class Machine:
    def __init__(self, qemu, d, streams=2, args=(), incoming=None, name="m", audio=None):
        self.d, self.name, self.streams = d, name, streams
        self.wav = os.path.join(d, name + ".wav")
        self.q, self.m = Line(os.path.join(d, name + ".q")), Line(os.path.join(d, name + ".m"))
        cmd = [qemu, "-M", "virt,highmem=off,gic-version=2", "-cpu", "cortex-a57", "-m", "%dM" % (MEMORY >> 20), "-accel", "qtest", "-nodefaults",
               "-display", "none", "-qtest-log", "none", "-qtest", "unix:" + os.path.join(d, name + ".q"), "-qmp", "unix:" + os.path.join(d, name + ".m"),
               "-audiodev", audio or "wav,id=a,path=%s,out.fixed-settings=on,out.frequency=48000,out.channels=2,out.format=s16" % self.wav,
               "-device", "virtio-sound-pci,audiodev=a,streams=%d,addr=2,disable-legacy=on%s" % (streams, "".join("," + a for a in args))]
        if incoming:
            cmd += ["-incoming", incoming]
        self.err = open(os.path.join(d, name + ".err"), "wb")
        self.p = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=self.err, stderr=self.err); made.append(self)
        self.m.accept(); self.m.hear(); self.qmp("qmp_capabilities"); self.q.accept()

    # --- the machine
    def qmp(self, what, **args):
        self.m.say(json.dumps({"execute": what, "arguments": args}))
        while True:
            r = json.loads(self.m.hear())
            if "return" in r:
                return r["return"]
            if "error" in r:
                raise Bad("%s: %s" % (what, r["error"]["desc"]))

    def do(self, text):
        self.q.say(text)
        while True:
            r = self.q.hear()
            if r.startswith("OK"):
                return r[3:]
            if not r.startswith("IRQ"):
                raise Bad("qtest: %s: %s" % (text[:60], r))

    def rd(self, a, n):
        return bytes.fromhex(self.do("read 0x%x 0x%x" % (a, n))[2:])

    def wr(self, a, b):
        self.do("write 0x%x 0x%x 0x%s" % (a, len(b), b.hex()))

    def r(self, w, a):
        return int(self.do("read%s 0x%x" % (w, a)), 16)

    def w(self, w, a, v):
        self.do("write%s 0x%x 0x%x" % (w, a, v))

    def ms(self, n):
        for _ in range(n):
            self.do("clock_step 1000000")

    def alive(self):
        self.do("clock_step 1000")
        if self.p.poll() is not None:
            raise Bad("QEMU is gone")

    def end(self):
        if self.p.poll() is None and self.m.f:
            try:
                self.qmp("quit")
            except (Bad, OSError):
                pass
        try:
            rc = self.p.wait(10)
        except subprocess.TimeoutExpired:
            self.p.kill(); self.p.wait(); rc = "killed: it did not quit"
        self.err.close()
        return rc

    def played(self):
        b = open(self.wav, "rb").read()
        return b[44:] if len(b) > 44 else b""

    # --- the device
    def find(self):
        c = ECAM + (2 << 15); self.cfg = c
        if self.r("l", c) != 0x10591af4:
            raise Bad("no sound device at 2.0: %x" % self.r("l", c))
        self.w("l", c + 0x14, BAR1); self.w("l", c + 0x20, BAR4); self.w("l", c + 0x24, 0); self.w("w", c + 4, 6)
        self.common = self.note = self.msix = None; at = self.r("b", c + 0x34)
        while at:
            kind = self.r("b", c + at)
            if kind == 9:
                t, bar, off = self.r("b", c + at + 3), self.r("b", c + at + 4), self.r("l", c + at + 8)
                base = {1: BAR1, 4: BAR4}.get(bar, 0) + off
                if t == 1: self.common = base
                if t == 2: self.note, self.mult = base, self.r("l", c + at + 16)
            if kind == 0x11:
                t = self.r("l", c + at + 4); self.msix, self.table = c + at, {1: BAR1, 4: BAR4}[t & 7] + (t & ~7)
            at = self.r("b", c + at + 1)
        return self

    def start(self, ok=True, ring_reset=False, msix=(), event_idx=False):
        """Resets the device and brings it up as a driver does."""
        k = self.common; self.w("b", k + STATUS, 0)
        if self.r("b", k + STATUS) != 0:
            raise Bad("the device is not reset")
        self.w("b", k + STATUS, 3)
        if event_idx:
            self.w("l", k + 8, 0); self.w("l", k + 12, 1 << 29)
        self.w("l", k, 1); f = self.r("l", k + 4); self.w("l", k + 8, 1); self.w("l", k + 12, f & (1 | (0x100 if ring_reset else 0)))
        self.w("b", k + STATUS, 11)
        if not self.r("b", k + STATUS) & 8:
            raise Bad("the device refuses the features")
        self.next = RAM + 0x100000; self.q_ = {}
        for v, (addr, data) in enumerate(msix):
            e = self.table + 16 * v; self.w("l", e, addr); self.w("l", e + 4, 0); self.w("l", e + 8, data); self.w("l", e + 12, 0)
        if msix:
            self.w("w", self.msix + 2, 0x8000)
        for i in (CTL, EVT, TX, RX):
            self.queue(i, 0 if msix and i in (CTL, TX) else 0xffff)
        self.w("b", k + STATUS, 15 if ok else 11)
        return self

    def queue(self, i, vector=0xffff):
        k = self.common; base = RAM + 0x10000 * (i + 1); self.wr(base, bytes(0x3000))
        self.w("w", k + SELECT, i); self.w("w", k + 0x18, 64); self.w("w", k + 0x1a, vector)
        for o, a in ((0x20, base), (0x28, base + 0x1000), (0x30, base + 0x2000)):
            self.w("l", k + o, a); self.w("l", k + o + 4, 0)
        self.w("w", k + 0x1c, 1)
        self.q_[i] = {"b": base, "bell": self.note + self.mult * self.r("w", k + 0x1e), "free": list(range(64)), "avail": 0, "used": 0, "len": {}}

    def alloc(self, b):
        a = self.next; self.next += (len(b) + 63) & ~63
        if b:
            self.wr(a, b)
        return a

    def put(self, i, out, into, ring=True):
        """A message in queue i: `out` and `into` are lists of (address, bytes). Returns its head."""
        q = self.q_[i]; parts = [(a, n, 0) for a, n in out] + [(a, n, 2) for a, n in into]
        ds = [q["free"].pop(0) for _ in parts]
        for k, (a, n, f) in enumerate(parts):
            last = k + 1 == len(parts)
            self.wr(q["b"] + 16 * ds[k], struct.pack("<QIHH", a, n, f | (0 if last else 1), 0 if last else ds[k + 1]))
        q["len"][ds[0]] = ds
        self.w("w", q["b"] + 0x1000 + 4 + 2 * (q["avail"] % 64), ds[0]); q["avail"] += 1
        self.w("w", q["b"] + 0x1002, q["avail"] & 0xffff)
        if ring:
            self.w("w", q["bell"], i)
        return ds[0]

    def got(self, i):
        """The messages that came back since the last call: (head, bytes written)."""
        q = self.q_[i]; r = []; n = self.r("w", q["b"] + 0x2002)
        while q["used"] & 0xffff != n:
            h, ln = struct.unpack("<II", self.rd(q["b"] + 0x2004 + 8 * (q["used"] % 64), 8)); q["used"] += 1
            if h not in q["len"]:
                raise Bad("queue %d gives back message %d, which is not out" % (i, h))
            q["free"] += q["len"].pop(h); r.append((h, ln))
        return r

    def back(self, i, head, tries=50):
        for _ in range(tries):
            for h, n in self.got(i):
                if h == head:
                    return n
            self.do("clock_step 1000")
        raise Bad("queue %d: message %d does not come back" % (i, head))

    def cmd(self, code, stream=None, body=b"", room=4):
        a = self.alloc(struct.pack("<I", code) + (b"" if stream is None else struct.pack("<I", stream)) + body); r = self.alloc(bytes(room))
        n = self.back(CTL, self.put(CTL, [(a, 4 + (0 if stream is None else 4) + len(body))], [(r, room)]))
        b = self.rd(r, room)
        return (struct.unpack("<I", b[:4])[0], b[4:n]) if room > 4 else struct.unpack("<I", b)[0]

    def want(self, code, stream=None, body=b"", answer=OK):
        r = self.cmd(code, stream, body)
        if r != answer:
            raise Bad("command 0x%x is answered 0x%x and not 0x%x" % (code, r, answer))

    def params(self, stream=0, channels=2, answer=OK):
        self.want(SET, stream, struct.pack("<IIIBBBB", 4 * P, P, 0, channels, 5, 7, 0), answer)

    def ready(self, stream=0):
        self.params(stream); self.want(PREPARE, stream); return self

    def period(self, data, stream=0, ring=True):
        a = self.alloc(struct.pack("<I", stream) + data); s = self.alloc(bytes(8)); h = self.put(TX, [(a, 4 + len(data))], [(s, 8)], ring)
        self.stat[h] = s
        return h

    stat = {}


def pcm(n, seed=1):
    r = random.Random(seed); return b"".join(struct.pack("<hh", r.randrange(1, 20000), r.randrange(-20000, -1)) for _ in range(n * P // 4))


def play(m, data, stream=0, out=None, most=4000):
    """Keeps up to four periods at the device until all have come back. `out` = the periods that are there already."""
    ps = [data[i:i + P] for i in range(0, len(data), P)]; out = set(out or ())
    for _ in range(most):
        while ps and len(out) < 4:
            out.add(m.period(ps.pop(0), stream))
        if not out:
            return
        m.ms(1); out -= {h for h, _ in m.got(TX)}
    raise Bad("%d periods do not come back" % len(out))


def same(got, want, what="what was played"):
    i = got.find(want[:64])
    if i < 0:
        raise Bad("%s: the beginning is not there (%d bytes)" % (what, len(got)))
    n = next((k for k in range(0, len(want), 4) if got[i + k:i + k + 4] != want[k:k + 4]), len(want))
    if n < len(want):
        raise Bad("%s: right for %d of %d bytes" % (what, n, len(want)))
    if any(got[i + len(want):]):
        raise Bad("%s: something comes behind it" % what)


def save(m, name):
    f = os.path.join(m.d, name + ".state"); m.qmp("stop"); m.qmp("migrate", uri="file:" + f)
    for _ in range(400):
        s = m.qmp("query-migrate").get("status")
        if s in ("completed", "failed"):
            break
        time.sleep(0.02)
    if s != "completed":
        raise Bad("the machine is not saved: %s" % s)
    return f


def refused(qemu, m, f, name, streams=None):
    """The state is not taken, and QEMU says so itself: it does not fall over it."""
    err = b""
    try:
        Machine(qemu, m.d, streams or m.streams, (), "file:" + f, name).qmp("query-migrate")
    except Bad:
        pass
    n = made.pop(); n.err.close()
    try:
        rc = n.p.wait(8)
    except subprocess.TimeoutExpired:
        n.p.kill(); n.p.wait(); raise Bad("it is taken")
    with open(os.path.join(m.d, name + ".err"), "rb") as g:
        err = g.read()
    os.unlink(os.path.join(m.d, name + ".err"))
    if rc != 1 or b"load of migration failed" not in err:
        raise Bad("QEMU does not refuse it, it ends with %s: %s" % (rc, err[-160:].decode(errors="replace").strip()))


def taken(qemu, m, f, name, streams=None, args=()):
    """Another QEMU with the state in the file."""
    n = Machine(qemu, m.d, streams or m.streams, args, "file:" + f, name)
    for _ in range(400):
        s = n.qmp("query-migrate").get("status")
        if s in ("completed", "failed"):
            break
        time.sleep(0.02)
    if s != "completed":
        raise Bad("the machine is not restored: %s" % s)
    return n


def saved(qemu, m, name="n", streams=None, args=()):
    """Saves the machine to a file and goes on in another QEMU. The driver's own notes go along."""
    f = save(m, name); n = taken(qemu, m, f, name, streams, args)
    for k in ("common", "note", "mult", "msix", "table", "cfg", "next", "q_", "stat"):
        setattr(n, k, getattr(m, k))
    n.qmp("cont"); os.unlink(f)
    return n


CASES = []


def case(f):
    CASES.append(f); return f


# ---------------------------------------------------------------- a driver that keeps the rules
@case
def plays(q, d):
    "a sound is played whole and once, stopped, released and played again"
    m = Machine(q, d); m.find().start().ready(); a, b = pcm(40, 1), pcm(20, 2)
    hs = [m.period(a[i * P:(i + 1) * P]) for i in range(4)]; m.want(START, 0); play(m, a[4 * P:], out=hs); m.ms(60)
    m.want(STOP, 0); m.want(RELEASE, 0); m.want(PREPARE, 0); m.want(START, 0); play(m, b); m.ms(60); m.want(STOP, 0); m.want(RELEASE, 0)
    m.end(); w = m.played(); i = w.find(b[:64]); same(w[:i] if i >= 0 else w, a, "the first sound"); same(w[max(i, 0):], b, "the second sound")


@case
def released_ones_come_back(q, d):
    "a release gives the messages back before it is answered"
    m = Machine(q, d); m.find().start().ready(); hs = [m.period(pcm(1, i)) for i in range(4)]; m.want(RELEASE, 0)
    if [h for h, _ in m.got(TX)] != hs:
        raise Bad("they are not back in their order")
    m.alive()


@case
def goes_on_after_a_save(q, d):
    "a sound goes on in the restored machine, less what the first one's mixer had not played yet"
    m = Machine(q, d); m.find().start().ready(); a = pcm(60); hs = [m.period(a[i * P:(i + 1) * P]) for i in range(4)]
    m.want(START, 0); play(m, a[4 * P:24 * P], out=hs)
    hs = [m.period(a[i * P:(i + 1) * P]) for i in range(24, 28)]; m.ms(15); hs = [h for h in hs if h not in {x for x, _ in m.got(TX)}]
    n = saved(q, m); play(n, a[28 * P:], out=hs); n.ms(60); n.want(STOP, 0); n.want(RELEASE, 0); m.end(); n.end()
    one, two = m.played(), n.played(); i, j = one.find(a[:64]), two.find(next((a[k:k + 64] for k in range(0, len(a) - 64, 64) if two.find(a[k:k + 64]) >= 0), b"?"))
    if i < 0 or j < 0:
        raise Bad("one of the two played nothing")
    k = a.find(two[j:j + 64])
    while j >= 4 and k >= 4 and two[j - 4:j] == a[k - 4:k]:
        j, k = j - 4, k - 4
    n1 = next((x for x in range(0, len(a), 4) if one[i + x:i + x + 4] != a[x:x + 4]), len(a))
    if two[j:j + len(a) - k] != a[k:]:
        raise Bad("the second machine does not play the rest whole")
    if not 0 <= k - n1 <= MIXER:
        raise Bad("the first ends at byte %d, the second begins at %d" % (n1, k))


@case
def two_streams_are_saved(q, d):
    "with two streams on one queue each has its own messages after a restore"
    m = Machine(q, d, 3); m.find().start().ready(0).ready(1); m.want(START, 0); a = pcm(8, 1); hs = {}
    for i in range(6):
        hs[m.period(a[i * P:(i + 1) * P], 0)] = 0; hs[m.period(pcm(1, 50 + i), 1)] = 1
    m.ms(25); back = {h for h, _ in m.got(TX)}
    if not back or any(hs[h] for h in back):
        raise Bad("the case is not there: %d came back" % len(back))
    n = saved(q, m); left = {h for h in hs if h not in back}
    n.want(RELEASE, 1); r = {h for h, _ in n.got(TX) if hs[h] == 1}
    if r != {h for h in left if hs[h] == 1}:
        raise Bad("the second stream gives back %d of its 6 messages" % len(r))
    left -= r
    for _ in range(200):
        n.ms(1); left -= {h for h, _ in n.got(TX)}
    if left:
        raise Bad("%d messages of the first stream do not come back" % len(left))


@case
def a_command_waits_in_the_ring(q, d):
    "a release that waits in the ring while the machine is saved finds the stream's messages"
    m = Machine(q, d); m.find().start().ready(); m.want(START, 0); hs = [m.period(pcm(1, i)) for i in range(4)]; m.want(STOP, 0)
    hs = [h for h in hs if h not in {x for x, _ in m.got(TX)}]
    a = m.alloc(struct.pack("<II", RELEASE, 0)); r = m.alloc(bytes(4)); h = m.put(CTL, [(a, 8)], [(r, 4)], ring=False)
    n = saved(q, m); n.w("w", n.q_[CTL]["bell"], CTL); n.back(CTL, h)
    if sorted(x for x, _ in n.got(TX)) != sorted(hs):
        raise Bad("the release is answered before the messages")
    m.alive()


@case
def number_of_streams(q, d):
    "a state of another number of streams is refused"
    m = Machine(q, d, 1); m.find().start(); f = save(m, "o"); taken(q, m, f, "same"); refused(q, m, f, "o", 2)


@case
def a_damaged_state(q, d):
    "a state that ends in a message, or whose message is damaged, is refused"
    m = Machine(q, d); m.find().start().ready(); hs = [m.period(pcm(1, i)) for i in range(4)]; f = save(m, "o"); taken(q, m, f, "whole")
    with open(f, "rb") as g:
        b = g.read()
    # The first message as it is saved: three counts, then the address of its first buffer for the device's answer.
    at = b.find(struct.pack("<QQ", m.stat[hs[0]], 0)) - 16
    if at < 0 or struct.unpack_from("<III", b, at) != (hs[0], 1, 1):
        raise Bad("the first message is not found in the state")
    count, size = at + 8, at + 16 + 2 * 8192 + 8
    for name, c in (("cut", b[:at + 5000]), ("count", b[:count] + struct.pack("<I", 0x7fffffff) + b[count + 4:]),
                    ("size", b[:size] + struct.pack("<Q", 1 << 40) + b[size + 8:]),
                    ("address", b[:at + 16] + struct.pack("<Q", RAM + MEMORY - 4) + b[at + 24:])):
        with open(f, "wb") as g:
            g.write(c)
        try:
            refused(q, m, f, name)
        except Bad as x:
            raise Bad("%s: %s" % (name, x))


@case
def one_channel(q, d):
    "one stream's channels do not change what the device says of itself"
    m = Machine(q, d); m.find().start(); m.params(0, 1); m.want(PREPARE, 0); m.start(); r, b = m.cmd(INFO, None, struct.pack("<III", 0, 1, 32), 36)
    if r != OK or b[26] != 2:
        raise Bad("the answer is 0x%x, channels_max %d" % (r, b[26] if len(b) > 26 else -1))


@case
def the_macs_own_sound(q, d):
    "the Mac's sound device is opened and closed twelve times, and plays silence"
    m = Machine(q, d, 1, audio="coreaudio,id=a"); m.find()
    for _ in range(12):
        m.start().ready(); m.want(START, 0); [m.period(bytes(P)) for _ in range(4)]; m.ms(5); time.sleep(0.05); m.ms(5); m.want(STOP, 0)
    m.start(); m.alive()


def mac_plays():
    """Does the Mac's output device run, for any program?"""
    import ctypes
    ca = ctypes.CDLL("/System/Library/Frameworks/CoreAudio.framework/CoreAudio")

    def ask(of, what):
        at = (ctypes.c_uint32 * 3)(int.from_bytes(what, "big"), int.from_bytes(b"glob", "big"), 0)
        n, v = ctypes.c_uint32(4), ctypes.c_uint32(0)
        if ca.AudioObjectGetPropertyData(ctypes.c_uint32(of), at, 0, None, ctypes.byref(n), ctypes.byref(v)):
            raise Bad("the Mac does not say %s" % what.decode())
        return v.value
    return ask(ask(1, b"dOut"), b"gone")


@case
def the_mac_plays_to_the_end(q, d):
    "a sound that is stopped at once is played to its end: silence of 43 ms"
    if mac_plays():
        raise Bad("the Mac is playing something else, so this cannot be seen")
    m = Machine(q, d, 1, audio="coreaudio,id=a"); m.find().start().ready(); hs = [m.period(bytes(P)) for _ in range(4)]; m.want(START, 0)
    for _ in range(40):
        m.ms(10); hs = [h for h in hs if h not in {x for x, _ in m.got(TX)}]
        if not hs:
            break
    t = time.time(); m.want(STOP, 0)
    while mac_plays() and time.time() - t < 3:
        m.ms(5); time.sleep(0.005)
    t = 1000 * (time.time() - t)
    if not 38 < t < 1000:
        raise Bad("the Mac's device runs for %d ms more" % t)


@case
def no_input_on_a_mac(q, d):
    "a capture stream that cannot be opened is reported once"
    m = Machine(q, d, 2, audio="coreaudio,id=a"); m.find().start(); m.params(1)
    for _ in range(50):
        m.want(PREPARE, 1)
    m.alive(); n = open(os.path.join(d, "m.err"), "rb").read().count(b"\n")
    if n != 1:
        raise Bad("QEMU writes %d lines" % n)


# ---------------------------------------------------------------- one that does not
def usable(m):
    m.alive(); m.start().ready(); m.want(START, 0); play(m, pcm(3, 9)); m.want(STOP, 0); m.alive()


@case
def answer_resets(q, d):
    "a command's answer is written over the device's status"
    m = Machine(q, d); m.find().start(); a = m.alloc(struct.pack("<IIII", INFO, 0, 0, 32))
    m.put(CTL, [(a, 16)], [(m.common + STATUS, 4)]); m.ms(2); usable(m)


@case
def interrupt_resets(q, d):
    "the queue's interrupt is written over the device's status, with two commands waiting"
    m = Machine(q, d); m.find().start(msix=[(m.common + STATUS, 0)]); a = m.alloc(struct.pack("<IIII", INFO, 0, 0, 32)); r = m.alloc(bytes(16))
    m.put(CTL, [(a, 16)], [(r, 4)], ring=False); m.put(CTL, [(a, 16)], [(r + 8, 4)]); m.ms(2); m.w("w", m.msix + 2, 0); usable(m)


@case
def sound_resets(q, d):
    "a played message's status is written over the device's status, from the audio callback"
    m = Machine(q, d); m.find().start().ready(); m.want(START, 0); a = m.alloc(bytes(4) + pcm(1))
    for _ in range(3):
        m.put(TX, [(a, 4 + P)], [(m.common + STATUS, 4)])
    m.ms(80); usable(m)


@case
def sound_interrupt_resets(q, d):
    "the interrupt of a played message is written over the device's status"
    m = Machine(q, d); m.find().start(msix=[(RAM + 0x90000, 7)]).ready(); m.want(START, 0)
    m.w("l", m.table, m.common + STATUS); m.w("l", m.table + 8, 0)
    for i in range(3):
        m.period(pcm(1, i))
    m.ms(80); m.w("w", m.msix + 2, 0); usable(m)


@case
def answer_rings(q, d):
    "a played message's status rings the control queue, where a stop and a release wait"
    m = Machine(q, d); m.find().start(ok=False).ready(); m.want(START, 0); a = m.alloc(bytes(4) + pcm(1)); r = m.alloc(bytes(64))
    for _ in range(3):
        m.put(TX, [(a, 4 + P)], [(m.q_[CTL]["bell"], 4)])
    for i, c in enumerate((STOP, RELEASE)):
        m.put(CTL, [(m.alloc(struct.pack("<II", c, 0)), 8)], [(r + 8 * i, 4)], ring=False)
    m.ms(80); usable(m)


@case
def wrong_order(q, d):
    "a command that the state forbids is refused, and the device goes on"
    m = Machine(q, d); m.find().start(); m.want(PREPARE, 0, answer=BAD_MSG); m.want(START, 0, answer=BAD_MSG); m.want(STOP, 0, answer=BAD_MSG)
    m.want(RELEASE, 0, answer=BAD_MSG); m.want(SET, 77, struct.pack("<IIIBBBB", 4 * P, P, 0, 2, 5, 7, 0), BAD_MSG); m.ready(); m.want(START, 0)
    m.want(START, 0, answer=BAD_MSG); m.want(PREPARE, 0, answer=BAD_MSG); m.params(answer=BAD_MSG); play(m, pcm(3)); m.want(STOP, 0)


@case
def short_command(q, d):
    "a control message without a whole header comes back"
    m = Machine(q, d); m.find().start(); a = m.alloc(bytes(2)); r = m.alloc(bytes(4)); m.back(CTL, m.put(CTL, [(a, 2)], [(r, 4)]))
    if struct.unpack("<I", m.rd(r, 4))[0] != BAD_MSG:
        raise Bad("it is answered 0x%x" % struct.unpack("<I", m.rd(r, 4))[0])


@case
def huge_message(q, d):
    "sixty descriptors that name the same 128 MiB are refused"
    m = Machine(q, d); m.find().start().ready(); m.want(START, 0); h = m.alloc(bytes(4)); s = m.alloc(bytes(8))
    n = m.back(TX, m.put(TX, [(h, 4)] + [(RAM, 128 << 20)] * 60, [(s, 8)])); m.ms(30)
    if struct.unpack("<I", m.rd(s, 4))[0] != BAD_MSG:
        raise Bad("it is answered 0x%x" % struct.unpack("<I", m.rd(s, 4))[0])
    usable(m)


@case
def queue_reset_lets_go(q, d):
    "the reset of one queue lets its messages go"
    m = Machine(q, d); m.find().start(ring_reset=True).ready(); rss = []
    for k in range(40):
        for i in range(32):
            m.put(TX, [(RAM + 0x4000000, 1 << 20)], [(RAM + 0x90000, 8)], ring=i == 31)
        m.ms(1); m.w("w", m.common + SELECT, TX); m.w("w", m.common + RESET, 1)
        if m.r("w", m.common + RESET) != 0:
            raise Bad("the queue is not reset")
        m.queue(TX); rss.append(int(subprocess.run(["ps", "-o", "rss=", "-p", str(m.p.pid)], capture_output=True, text=True).stdout))
    if rss[-1] - rss[4] > 100000:
        raise Bad("QEMU grows from %d to %d MB in 36 resets" % (rss[4] >> 10, rss[-1] >> 10))
    m.want(START, 0); play(m, pcm(3)); m.want(STOP, 0)
    if any(m.got(TX)):
        raise Bad("an old message comes back in the new ring")


@case
def reset_unmaps(q, d):
    "a reset gives back what the messages had mapped"
    m = Machine(q, d); m.find()
    for _ in range(4):
        # Registers cannot be mapped: QEMU has 4096 bytes of memory in all to stand in for them.
        m.start().ready(); a = m.alloc(bytes(4) + pcm(1)); h = m.put(TX, [(a, 4 + P)], [(m.common + 0x40, 2048)]); m.ms(1)
    m.want(RELEASE, 0); m.back(TX, h); usable(m)


@case
def empty_message(q, d):
    "a message without data does not hold the stream up"
    m = Machine(q, d); m.find().start().ready(); m.want(START, 0); e = m.period(b""); h = m.period(pcm(1)); m.ms(60)
    if {x for x, _ in m.got(TX)} != {e, h}:
        raise Bad("they do not come back")


@case
def odd_message(q, d):
    "what is left of a message below a whole frame does not hold the stream up"
    m = Machine(q, d, audio="none,id=a"); m.find().start().ready(0).ready(1); m.want(START, 0); m.want(START, 1); hs = {m.period(bytes(2049)), m.period(pcm(1))}
    rs = {m.put(RX, [(m.alloc(struct.pack("<I", 1)), 4)], [(m.alloc(bytes(n)), n), (m.alloc(bytes(8)), 8)]) for n in (2, 1027, P)}
    m.ms(120); back, back_r = {h for h, _ in m.got(TX)}, {h for h, _ in m.got(RX)}
    if back != hs or back_r != rs:
        raise Bad("%d of 2 and %d of 3 come back" % (len(back), len(back_r)))


@case
def doorbell_in_a_stop(q, d):
    "the driver goes while a message waits, and taking it writes to the device's configuration"
    m = Machine(q, d); m.find().start(ok=False, event_idx=True); k = m.common; b = m.q_[CTL]
    # The used ring lies so that its last field, which QEMU writes when it takes a message, is the command register.
    m.w("w", k + SELECT, CTL); m.w("l", k + 0x30, m.cfg + 4 - 4 - 8 * 64); m.w("w", k + 0x1c, 1); m.w("b", k + STATUS, 15)
    m.put(CTL, [(m.alloc(struct.pack("<IIII", INFO, 0, 0, 32)), 16)], [(m.alloc(bytes(4)), 4)], ring=False)
    m.q.say("writew 0x%x 0\nwriteb 0x%x 0xb" % (b["bell"], k + STATUS))
    for _ in range(2):
        if not m.q.hear().startswith("OK"):
            raise Bad("qtest does not take the two writes")
    if m.r("w", m.cfg + 4) & 4:
        raise Bad("the case is not there: the command register is as it was")
    m.w("w", m.cfg + 4, 6); usable(m)


@case
def random_guest(q, d):
    "two thousand messages of any kind in any order, and three saves among them"
    m = Machine(q, d, 3); m.find().start(ring_reset=True); r = random.Random(int(os.environ.get("SEED", "1"))); st = m.common + STATUS
    for n in range(2000):
        if n in (500, 1000, 1500):
            m = saved(q, m, "s%d" % n)
        k = r.randrange(12)
        try:
            if k < 4:
                c = r.choice((INFO, SET, PREPARE, PREPARE, START, START, STOP, RELEASE, 0x99)); s = r.randrange(4)
                b = struct.pack("<IIIBBBB", 4 * P, r.choice((P, P, 0)), 0, r.randrange(4), r.randrange(8), r.randrange(10), 0) if c == SET else b""
                m.put(CTL, [(m.alloc(struct.pack("<II", c, s) + b), 8 + len(b))], [(r.choice((m.alloc(bytes(8)), m.alloc(bytes(8)), st)), 4)], ring=r.random() < .8)
            elif k < 9:
                i = r.choice((TX, TX, RX)); ln = r.choice((0, 3, P, P, P, 9000))
                a = m.alloc(struct.pack("<I", r.randrange(4)) + bytes(ln if i == TX else 0)); t = r.choice((m.alloc(bytes(8)),) * 8 + (st,))
                m.put(i, [(a, 4 + (ln if i == TX else 0))], ([(m.alloc(bytes(ln)), ln)] if i == RX and ln else []) + [(t, 8 if t != st else 4)], ring=r.random() < .8)
            elif k == 9 and r.random() < .2:
                i = r.choice((TX, RX, CTL)); m.w("w", m.common + SELECT, i); m.w("w", m.common + RESET, 1); m.queue(i)
            elif k == 10 and r.random() < .1:
                m.start(ring_reset=True)
            else:
                m.ms(r.randrange(1, 12))
        except IndexError:
            m.start(ring_reset=True)
        if m.next > RAM + 0xc000000 or not m.r("b", st) & 4:
            m.start(ring_reset=True)
        for i in (CTL, TX, RX):
            m.got(i)
    usable(m)


def main():
    qemu = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else os.path.join(BUILD, "helper/qemu-system-aarch64")); names = sys.argv[2:]; bad = 0
    for f in CASES:
        name = f.__name__
        if names and name not in names:
            continue
        d = tempfile.mkdtemp(prefix="sg"); t = time.time(); Machine.stat = {}; why = None; made.clear()
        try:
            f(qemu, d)
        except Bad as e:
            why = str(e)
        for m in made:
            rc = m.end()
            if rc != 0 and not why:
                why = "QEMU ends with %s" % rc
        words = b" | ".join(open(os.path.join(d, x), "rb").read().strip().replace(b"\n", b" / ")[-200:] for x in sorted(os.listdir(d)) if x.endswith(".err")).decode(errors="replace").strip(" |")
        print("%-4s %-28s %4.1f s  %s%s" % ("FAIL" if why else "ok", name, time.time() - t, (f.__doc__ or "") if not why else why, " [%s; QEMU: %s]" % (", ".join(str(m.p.returncode) for m in made), words) if why else ""), flush=True)
        bad += why is not None; shutil.rmtree(d, ignore_errors=True)
    print("%s: %d of the cases fail" % ("FAIL" if bad else "PASS", bad)); return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
