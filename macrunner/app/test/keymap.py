#!/usr/bin/env python3
"""keymap.py <the app's program> [--change <a QEMU's monitor>]: /mnt/mac/keymap through the app, as a guest reads it.

Without --change the app serves the line and has no window, and it is told which of macOS's layouts to say: the
person's is neither asked for nor changed. The guest's own parser (keymap.rs, built here with rustc) takes each text,
and types with it. A second read of the file waits, and ends when the file is closed.

With --change the app shows that QEMU's window and says the layout in force, and this script goes to another one and
back. That changes the Mac's keyboard for everybody at it, so it is only for GitHub's Macs. Prints what is wrong, and
PASS or FAIL at the end; exit 0 or 1.
"""
import ctypes
import importlib.util
import os
import select
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time

here = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("snarf", os.path.join(here, "snarf.py"))
snarf = importlib.util.module_from_spec(spec)
spec.loader.exec_module(snarf)
check = snarf.check

# What the keys of a layout type, which macOS has had for years: the letters, Shift, the accents and Option.
TYPES = {
    "US": ("EN", "3 s3 21 o18 18 s30", "2@yéA"),
    "Czech": ("CS", "3 s3 21 13 18 s13 19 o3", "ě2zéř@"),
    "German": ("DE", "26 s26 21 13 18 o38", "üÜzé@"),
    "French": ("FR", "16 s2 26 18", "a1ê"),
    "Dvorak": ("EN", "16 17 18 31", "',.o"),
    "Russian": ("RU", "16 s16 30", "йЙф"),
    "USExtended": ("EN", "o18 18 o18 s18", "éÉ"),
    "ABC": ("EN", "16 s16 53", "qQ/"),
}


class Guest(snarf.Guest):
    def walk(self, fid, *names):
        path = b"".join(struct.pack("<H", len(n)) + n.encode() for n in names)
        return self.call(110, struct.pack("<IIH", 1, fid, len(names)) + path)

    def open(self, fid, flags):
        return self.call(12, struct.pack("<II", fid, flags))

    def ask(self, fid, offset, count=65536 - 24):
        """A read is sent, and its reply is `heard` some time."""
        self.tag += 1
        body = struct.pack("<IQI", fid, offset, count)
        self.put(snarf.DATA, 1, struct.pack("<IBH", 7 + len(body), 116, self.tag) + body)

    def heard(self, seconds):
        """What a read brings, an errno, or None when nothing came."""
        if not select.select([self.conn], [], [], seconds)[0]:
            return None
        reply = b""
        while len(reply) < 4 or len(reply) < struct.unpack("<I", reply[:4])[0]:
            reply += self.frame()[1]
        self.reply_tag = struct.unpack("<H", reply[5:7])[0]
        return struct.unpack("<I", reply[7:11])[0] if reply[4] == 7 else reply[11:]

    def whole(self, fid):
        text = b""
        while True:
            self.ask(fid, len(text))
            said = self.heard(20)
            if not isinstance(said, bytes) or not said:
                return text if said == b"" else said
            text += said

    def names(self):
        self.walk(9)
        self.open(9, 0)
        said, at, out = self.call(40, struct.pack("<IQI", 9, 0, 8192))[4:], 0, []
        while at < len(said):
            n = struct.unpack("<H", said[at + 22 : at + 24])[0]
            out.append(said[at + 24 : at + 24 + n].decode())
            at += 24 + n
        self.call(120, struct.pack("<I", 9))
        return out


def served(program, at, *words):
    """The app on a line of its own, and the guest's end of it."""
    listener = socket.socket(socket.AF_UNIX)
    listener.bind(at)
    listener.listen(1)
    listener.settimeout(20)
    app = subprocess.Popen([program, "--mac-line", at, "--snarf-memory", "", "--line-log", at + ".log", *words])
    try:
        conn, _ = listener.accept()
    except OSError:
        app.kill()
        raise
    finally:
        listener.close()
    conn.settimeout(20)
    return app, Guest(conn)


def named(program, parser, d):
    unknown = subprocess.run([program, "--mac-line", d + "/x", "--keymap", "com.apple.keylayout.None"], capture_output=True, text=True, timeout=20)
    check(f"a layout that macOS has not: {unknown}", unknown.returncode == 2 and "--keymap takes the name" in unknown.stderr)
    for n, (which, (name, keys, typed)) in enumerate(TYPES.items()):
        app, guest = served(program, f"{d}/{n}", "--keymap", "com.apple.keylayout." + which)
        try:
            check(f"the names in the tree: {guest.names()}", guest.names() == ["folders", "keymap", "snarf"])
            guest.walk(2, "keymap")
            check("an open for writing is refused", [guest.open(2, how) for how in (1, 2)] == [13, 13])
            guest.open(2, 0)
            text = guest.whole(2)
            with open(f"{d}/{which}", "wb") as f:
                f.write(text)
            said = subprocess.run([parser, f"{d}/{which}", *keys.split()], capture_output=True, text=True, timeout=20)
            lines = said.stdout.splitlines()
            print(f"{which}: {len(text)} bytes, {text.count(b'pair ')} pairs, {lines}")
            check(f"{which} is {name} and types {typed}", said.returncode == 0 and lines[0].split()[0] == name and lines[1] == typed)
            guest.ask(2, 0)
            waits = guest.tag
            check("a second read waits", guest.heard(0.3) is None)
            guest.tag += 1
            guest.put(snarf.DATA, 1, struct.pack("<IBHI", 11, 120, guest.tag, 2))
            ends = {}
            for _ in range(2):
                said = guest.heard(10)
                ends[guest.reply_tag] = said
            check(f"and ends with its file: {ends}", ends.get(waits) == 9 and guest.tag in ends)
            app.send_signal(signal.SIGTERM)
            app.wait(20)
        finally:
            app.kill()
            app.wait()


class Sources:
    """macOS's input sources, for this script to go to another."""

    def __init__(self):
        P = ctypes.c_void_p
        at = "/System/Library/Frameworks/%s.framework/%s"
        self.ca, self.cf = ca, cf = [ctypes.CDLL(at % (n, n)) for n in ("Carbon", "CoreFoundation")]
        for f, gives, takes in (
            (ca.TISCreateInputSourceList, P, (P, ctypes.c_uint8)),
            (ca.TISGetInputSourceProperty, P, (P, P)),
            (ca.TISCopyCurrentKeyboardLayoutInputSource, P, ()),
            (ca.TISEnableInputSource, ctypes.c_int32, (P,)),
            (ca.TISSelectInputSource, ctypes.c_int32, (P,)),
            (cf.CFArrayGetCount, ctypes.c_long, (P,)),
            (cf.CFArrayGetValueAtIndex, P, (P, ctypes.c_long)),
            (cf.CFStringGetCString, ctypes.c_uint8, (P, ctypes.c_char_p, ctypes.c_long, ctypes.c_uint32)),
        ):
            f.restype, f.argtypes = gives, takes
        self.id_key = P.in_dll(ca, "kTISPropertyInputSourceID")

    def id(self, source):
        room = ctypes.create_string_buffer(512)
        self.cf.CFStringGetCString(self.ca.TISGetInputSourceProperty(source, self.id_key), room, 512, 0x08000100)
        return room.value.decode()

    def now(self):
        return self.id(self.ca.TISCopyCurrentKeyboardLayoutInputSource())

    def go(self, to):
        every = self.ca.TISCreateInputSourceList(None, 1)
        for i in range(self.cf.CFArrayGetCount(every)):
            source = self.cf.CFArrayGetValueAtIndex(every, i)
            if self.id(source) == to:
                return self.ca.TISEnableInputSource(source), self.ca.TISSelectInputSource(source)
        return None


def changed(program, monitor, d):
    sources = Sources()
    first = sources.now()
    app, guest = served(program, d + "/w", "--attach", monitor, "--exit-after", "90")
    try:
        guest.walk(2, "keymap")
        guest.open(2, 0)
        before = guest.whole(2)
        print(f"in force: {first}, {before[:40]!r}")
        check("a layout is there", before.startswith(b"keymap 1\nname "))
        for to, name in (("com.apple.keylayout.Czech", b"CS"), ("com.apple.keylayout.German", b"DE"), (first, before.split()[3])):
            guest.ask(2, 0)
            check("nothing is said before there is a change", guest.heard(1.5) is None)
            begun = time.monotonic()
            print(f"to {to}: {sources.go(to)}")
            text = guest.heard(15)
            print(f"  after {time.monotonic() - begun:.3f} s: {text if text is None else text[:30]!r}")
            check(f"the read has {to}", isinstance(text, bytes) and text.split()[3:4] == [name])
            if not isinstance(text, bytes):
                break
        else:
            check("and at the end what was there first", text == before)
    finally:
        sources.go(first)
        app.kill()
        app.wait()


def main():
    program = os.path.abspath(sys.argv[1])
    with tempfile.TemporaryDirectory(prefix="tk.") as d:
        if sys.argv[2:3] == ["--change"]:
            if os.environ.get("GITHUB_ACTIONS") != "true":
                print("SKIP: it changes the Mac's keyboard layout: only on GitHub's Macs")
                return 77
            changed(program, os.path.abspath(sys.argv[3]), d)
        else:
            parser = d + "/parser"
            subprocess.run(["rustc", "--edition", "2021", "-O", "-o", parser, os.path.join(here, "keymap.rs")], check=True)
            named(program, parser, d)
    print("FAIL" if snarf.bad else "PASS")
    return bool(snarf.bad)


if __name__ == "__main__":
    sys.exit(main())
