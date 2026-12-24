#!/usr/bin/env python3
"""What a guest's network reaches on the Mac itself (qemu-patches, net/slirp: host-loopback=off).

A service that listens on the loopback interface alone trusts whoever is local, and no program in a
guest may be that. There is no guest here: this script is at the other end of QEMU's user network and
writes the frames, so it asks for what no well-behaved guest would ask for as well. Whether something
was reached is read at a listener on the Mac, and not from what the network says about it.

With host-loopback=on the gateway's addresses reach the listeners. That is the control: the same
frames, one word changed. With host-loopback=off nothing does, the gateway says so, and names are
still looked up. The other addresses that mean "this machine" are libslirp's own to refuse.

  macrunner/helper/test/net.py [<qemu-system-aarch64>]     exit 0 pass, 1 fail
"""
import ipaddress
import os
import socket
import struct
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
BUILD = os.environ.get("THYLACINE_MACRUNNER_BUILD", os.path.join(HERE, "../../../build/macrunner"))
MAC = bytes.fromhex("525400123456")
GUEST = {4: "10.0.2.15", 6: "fec0::5054:ff:fe12:3456"}
GATEWAY = {4: "10.0.2.2", 6: "fec0::2"}
NAMES = "10.0.2.3"
# The guest's word for the Mac, and whether host-loopback=on makes the Mac's loopback of it.
PLACES = [
    ("10.0.2.2", True), ("255.255.255.255", True), ("127.0.0.1", False), ("127.1.2.3", False), ("0.0.0.0", False),
    ("fec0::2", True), ("fec0::77", True), ("::1", False), ("::", False), ("::ffff:127.0.0.1", False),
    ("::127.0.0.1", False),
]
TCP, UDP, ICMP, ICMP6 = 6, 17, 1, 58
PATIENCE = 10  # seconds for an answer that takes QEMU a few milliseconds


def summed(data):
    data += b"\0" * (len(data) % 2)
    total = sum(struct.unpack("!%dH" % (len(data) // 2), data))
    while total >> 16:
        total = (total & 0xFFFF) + (total >> 16)
    return ~total & 0xFFFF


def packet(proto, to, body, at):
    """An IP packet from the guest. The checksum that covers `body` goes to offset `at` in it."""
    to = ipaddress.ip_address(to)
    src, dst = ipaddress.ip_address(GUEST[to.version]).packed, to.packed
    pseudo = b"" if proto == ICMP else src + dst + struct.pack("!II", len(body), proto)
    body = body[:at] + struct.pack("!H", summed(pseudo + body) or 0xFFFF) + body[at + 2:]
    if to.version == 6:
        return struct.pack("!IHBB", 6 << 28, len(body), proto, 255) + src + dst + body
    head = struct.pack("!BBHHHBBH", 0x45, 0, 20 + len(body), 1, 0, 64, proto, 0) + src + dst
    return head[:10] + struct.pack("!H", summed(head)) + head[12:] + body


def syn(to, sport, dport):
    return packet(TCP, to, struct.pack("!HHIIBBHHH", sport, dport, 1, 0, 5 << 4, 2, 65535, 0, 0), 16)


def datagram(to, sport, dport, data):
    return packet(UDP, to, struct.pack("!HHHH", sport, dport, 8 + len(data), 0) + data, 6)


def ping(number):
    return packet(ICMP, GATEWAY[4], struct.pack("!BBHHH", 8, 0, 0, 1, number), 2)


def opened(frame):
    """(version, protocol, source, destination, body) of an IP packet, or None."""
    kind, p = frame[12:14], frame[14:]
    if kind == b"\x08\x00":
        return 4, p[9], ipaddress.ip_address(p[12:16]), ipaddress.ip_address(p[16:20]), p[(p[0] & 15) * 4:]
    if kind == b"\x86\xdd":
        return 6, p[6], ipaddress.ip_address(p[8:24]), ipaddress.ip_address(p[24:40]), p[40:]
    return None


class Network:
    """QEMU's user network with this script in the guest's place: a machine with nothing in it."""

    def __init__(self, qemu, loopback):
        self.end, theirs = socket.socketpair()
        self.qemu = subprocess.Popen(
            [qemu, "-M", "none", "-nodefaults", "-no-user-config", "-display", "none",
             "-netdev", "user,id=u,host-loopback=" + loopback, "-netdev", "hubport,id=a,hubid=0,netdev=u",
             "-netdev", "stream,id=s,server=off,addr.type=fd,addr.str=%d" % theirs.fileno(),
             "-netdev", "hubport,id=b,hubid=0,netdev=s"],
            stdin=subprocess.DEVNULL, pass_fds=[theirs.fileno()])
        theirs.close()
        self.got, self.frames = b"", []

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.qemu.kill()
        self.qemu.wait()
        self.end.close()

    def write(self, kind, data):
        frame = b"\xff" * 6 + MAC + kind + data
        self.end.sendall(struct.pack("!I", len(frame)) + frame)

    def send(self, ip):
        self.write(b"\x08\x00" if ip[0] >> 4 == 4 else b"\x86\xdd", ip)

    def wait(self, wanted, seconds=PATIENCE):
        """Take frames in until one is `wanted`: true if it came."""
        until = time.monotonic() + seconds
        while True:
            while len(self.got) >= 4 and len(self.got) >= 4 + struct.unpack("!I", self.got[:4])[0]:
                size = 4 + struct.unpack("!I", self.got[:4])[0]
                frame, self.got = self.got[4:size], self.got[size:]
                self.frames.append(frame)
                if wanted(frame):
                    return True
            left = until - time.monotonic()
            if left <= 0:
                return False
            self.end.settimeout(left)
            try:
                data = self.end.recv(65536)
            except socket.timeout:
                return False
            if not data:
                sys.exit("FAIL: QEMU ended with %s" % self.qemu.wait())
            self.got += data

    def introduce(self):
        """Tell the network who has the guest's addresses, as it answers nobody it does not know."""
        me, gate = (ipaddress.ip_address(x[4]).packed for x in (GUEST, GATEWAY))
        self.write(b"\x08\x06", struct.pack("!HHBBH", 1, 0x800, 6, 4, 1) + MAC + me + b"\0" * 6 + gate)
        if not self.wait(lambda f: f[12:14] == b"\x08\x06" and f[20:22] == b"\0\2"):
            sys.exit("FAIL: nobody has the gateway's address")
        gate = ipaddress.ip_address(GATEWAY[6]).packed
        ask = packet(ICMP6, GATEWAY[6], struct.pack("!BBHI", 135, 0, 0, 0) + gate + b"\1\1" + MAC, 2)
        self.send(ask)
        if not self.wait(lambda f: (opened(f) or (0, 0))[1] == ICMP6 and opened(f)[4][0] == 136):
            sys.exit("FAIL: nobody has the gateway's IPv6 address")

    def settled(self, number):
        """Frames are taken in order: with the answer to this one, all before it have been."""
        self.send(ping(number))
        reply = struct.pack("!HH", 1, number)
        if not self.wait(lambda f: (opened(f) or (0, 0))[1] == ICMP and opened(f)[4][0] == 0 and opened(f)[4][4:8] == reply):
            sys.exit("FAIL: the gateway does not answer")

    def refused(self, to, sport):
        """Whether an "unreachable" came for what was sent to `to` from the port `sport`."""
        for ip in filter(None, map(opened, self.frames)):
            if (ip[1], ip[4][0]) not in ((ICMP, 3), (ICMP6, 1)):
                continue
            inner = opened(b"\0" * 12 + (b"\x08\x00" if ip[0] == 4 else b"\x86\xdd") + ip[4][8:])
            if inner[3] == ipaddress.ip_address(to) and inner[4][:2] == struct.pack("!H", sport):
                return True
        return False


def listener(kind, version):
    s = socket.socket(socket.AF_INET if version == 4 else socket.AF_INET6, kind)
    s.bind(("127.0.0.1" if version == 4 else "::1", 0))
    if kind == socket.SOCK_STREAM:
        s.listen()
    s.setblocking(False)
    return s


def reached(s):
    try:
        if s.type == socket.SOCK_STREAM:
            s.accept()[0].close()
        else:
            s.recv(100)
        return True
    except BlockingIOError:
        return False


def tried(qemu, loopback):
    """{(address, protocol): (reached, refused)}, and whether a name server answers."""
    out, asked = {}, []
    with Network(qemu, loopback) as net:
        net.introduce()
        for place, _ in PLACES:
            for name, kind in (("tcp", socket.SOCK_STREAM), ("udp", socket.SOCK_DGRAM)):
                # An IPv6 word for an IPv4 address is one of the IPv4 loopback's.
                version = 4 if "127." in place else ipaddress.ip_address(place).version
                s, sport = listener(kind, version), 40000 + len(asked)
                dport = s.getsockname()[1]
                net.send(syn(place, sport, dport) if name == "tcp" else datagram(place, sport, dport, b"anyone?"))
                asked.append((place, name, s, sport))
        net.settled(1)
        # A connection on the loopback is there once it is asked for, and a datagram once it is sent.
        for place, name, s, sport in asked:
            out[place, name] = reached(s), net.refused(place, sport)
            s.close()
        # localhost is a name that a server answers for itself (RFC 6761).
        question = struct.pack("!6H", 7, 0x100, 1, 0, 0, 0) + b"\x09localhost\0" + struct.pack("!HH", 1, 1)
        net.send(datagram(NAMES, 39999, 53, question))
        named = net.wait(lambda f: (opened(f) or (0, 0))[1] == UDP and opened(f)[4][:4] == struct.pack("!HH", 53, 39999), 5)
    return out, named


def main():
    qemu = sys.argv[1] if len(sys.argv) > 1 else os.path.join(BUILD, "helper/qemu-system-aarch64")
    on, named_on = tried(qemu, "on")
    off, named_off = tried(qemu, "off")
    failed = 0
    for place, theirs in PLACES:
        for name in ("tcp", "udp"):
            here = place, name
            if on[here][0] != theirs:
                failed += 1
                print("FAIL: host-loopback=on, %s to %s: %s" % (name, place, "reached" if on[here][0] else "not reached"))
            if off[here][0]:
                failed += 1
                print("FAIL: host-loopback=off, %s to %s reaches the Mac's loopback" % (name, place))
            if theirs and not off[here][1] and not off[here][0]:
                failed += 1
                print("FAIL: host-loopback=off, %s to %s: no word that it is refused" % (name, place))
    if named_on != named_off:
        failed += 1
        print("FAIL: a name server answers with host-loopback=%s only" % ("on" if named_on else "off"))
    elif not named_on:
        print("SKIP: names: no server answers on this Mac, with the option or without")
    if failed:
        sys.exit(1)
    print("PASS: %d ways to the Mac's loopback, %d open with host-loopback=on, none with off%s"
          % (len(on), sum(r for r, _ in on.values()), "; names are looked up in both" if named_on else ""))


main()
