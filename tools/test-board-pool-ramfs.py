#!/usr/bin/env python3
"""The packer of the starts with a pool (tools/board-pool-ramfs.py), with ARM headers that are made up and the real newc writer.

--programs DIR SERVER also packs the programs that a cross-build left in DIR, and that stratumd, with a key that is none.
"""
import hashlib
import importlib.util
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch


def load(name):
    spec = importlib.util.spec_from_file_location(name.replace("-", "_"), Path(__file__).resolve().with_name(name + ".py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


packer, older = load("board-pool-ramfs"), load("test-board-write-ramfs")
elf = older.elf
LINE = b"start=1 salt=0123456789abcdef 2=196605 3=8060925\n"
SECRET = b"KFIL\x01\0\0\0" + bytes(range(1, 65)) * 57
POOL = b"board-pool: /bin/warden /bin/stratumd /board-pool.card /bin/system.key card-notice=3,4 STAYING\n WRITE\n --read-only THE POOL IS CLOSED AND READS BACK NOTHING WAS WRITTEN IT IS NOT KNOWN WHETHER THE CARD IS STILL WRITTEN TO"
SERVER = elf(b"\0".join(packer.SAYS))


class Pool(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        (self.root / "examples").mkdir()
        for name, text in {**older.PROGRAMS, "board-pool": POOL}.items():
            (self.root / name).write_bytes(elf(text))
        self.card, self.key, self.server, self.out = (self.root / n for n in ("line", "key", "stratumd", "image"))
        self.card.write_bytes(LINE)
        self.key.write_bytes(SECRET)
        self.key.chmod(0o400)
        self.server.write_bytes(SERVER)

    def image(self, profile):
        return packer.archive(self.root, profile, LINE, SECRET, SERVER)

    def test_exact_profiles(self):
        for profile in packer.PROFILES:
            data = self.image(profile)
            members, _ = packer.writer.mkcpio.parse(data)
            self.assertEqual(list(members.items()), [("bin", 0o40555), *((f"bin/{n}", 0o100555) for n in ("joey", "cardfs", "power-key", "board-owner", "warden", "stratumd")),
                                                    ("bin/system.key", 0o100400), ("board-pool.card", 0o100444)])
            self.assertEqual([data.count(x) for x in (LINE, SECRET, SERVER)], [1, 1, 1])
            self.assertEqual(b"QEMU ONLY" in data, profile != "cm4")
            for name in ("board-pool", "cardfs", "power-key", f"examples/{profile}-write", "examples/" + ("cm4-write-owner" if profile == "cm4" else "qemu-owner")):
                self.assertIn((self.root / name).read_bytes(), data)
            for other in (b"ordinary", b"board-write: ", b"board-read: "):
                self.assertNotIn(other, data)

    def test_each_marker_is_wanted(self):
        path = self.root / "board-pool"
        for data in (*(elf(POOL.replace(m, b"")) for m in packer.FIRST[2]), elf(POOL + b"QEMU ONLY"), elf(older.PROGRAMS["board-write"])):
            path.write_bytes(data)
            for profile in packer.PROFILES:
                with self.assertRaisesRegex(ValueError, "wrong .* program for bin/joey"):
                    self.image(profile)
        path.write_bytes(elf(POOL))
        # Everybody else is held to what the packer of the start that writes wants of them.
        self.assertEqual([p[1:] for p in packer.PROFILES.values()], [p[1:] for p in packer.writer.PROFILES.values()])
        for artifact in ("cardfs", "examples/cm4-write"):
            good = (self.root / artifact).read_bytes()
            (self.root / artifact).write_bytes(good.replace(b"cardfs", b""))
            with self.assertRaises(ValueError):
                self.image("cm4")
            (self.root / artifact).write_bytes(good)

    def test_the_server(self):
        digest = hashlib.sha256(SERVER).hexdigest()
        self.assertEqual(packer.server(self.server, digest), SERVER)
        with self.assertRaisesRegex(ValueError, "another digest"):
            packer.server(self.server, digest[::-1])
        for bad in (*(SERVER.replace(m, b"") for m in packer.SAYS), SERVER + b"QEMU ONLY"):
            self.server.write_bytes(bad)
            with self.assertRaisesRegex(ValueError, "not the server"):
                packer.server(self.server, hashlib.sha256(bad).hexdigest())
        self.server.write_bytes(b"#!/bin/sh\n" + SERVER)
        with self.assertRaisesRegex(ValueError, "AArch64"):
            packer.server(self.server, hashlib.sha256(self.server.read_bytes()).hexdigest())

    def test_the_line(self):
        self.assertEqual(packer.told(self.card), LINE)
        for bad in (b"", LINE[8:], LINE[:-1], LINE * 2, LINE.replace(b"=1 ", b"=3 "), LINE.replace(b"=1 ", b"=01 "), LINE.replace(b"196605", b"8191"), LINE.replace(b"8060925", b"4294967295"),
                    LINE.replace(b"8060925", b"08060925"), LINE.replace(b"abcdef", b"ABCDEF"), LINE + bytes(128)):
            self.card.write_bytes(bad)
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                packer.told(self.card)
        self.out.symlink_to(self.card)
        self.card.write_bytes(LINE)
        with self.assertRaises(ValueError):
            packer.told(self.out)

    def test_the_key(self):
        self.assertEqual(packer.key(self.key), SECRET)
        for bad in (b"", SECRET[:-1], SECRET + b"x", b"KFP1" + SECRET[4:], b"KFIL\x02" + SECRET[5:], SECRET[:8] + bytes(len(SECRET) - 8)):
            self.key.chmod(0o600)
            self.key.write_bytes(bad)
            with self.assertRaises(ValueError) as e:
                packer.key(self.key)
            self.assertNotIn(SECRET[20:30].hex(), str(e.exception))
        self.key.write_bytes(SECRET)
        for mode in (0o640, 0o604):
            self.key.chmod(mode)
            with self.assertRaisesRegex(ValueError, "by others"):
                packer.key(self.key)

    def test_no_mode_default_and_no_overwrite(self):
        rest = [self.card, self.key, self.server, hashlib.sha256(SERVER).hexdigest(), self.card]
        for args in ([], ["--qemu-owner", "--cm4"], ["--cm4"], ["--qemu-owner"]):
            self.assertEqual(subprocess.run([sys.executable, "-B", packer.__file__, *args, *rest], capture_output=True).returncode, 2)
        self.assertEqual(self.card.read_bytes(), LINE)

    def test_a_fresh_build_has_every_byte(self):
        data = self.image("qemu-owner")
        for bad in (data + b"x", data[:-1], data.replace(LINE, LINE.replace(b"=1 ", b"=2 ")), self.image("cm4")):
            self.out.write_bytes(bad)
            with self.assertRaises(ValueError):
                packer.verify(self.out, data, "qemu-owner")
        self.out.write_bytes(data)
        packer.verify(self.out, data, "qemu-owner")
        # It has a key in it.
        packer.ram.publish_new(self.root / "new", data, lambda path, want: packer.verify(path, want, "qemu-owner"), ".board-pool-")
        self.assertEqual((self.root / "new").stat().st_mode & 0o777, 0o600)

    def test_cargo_selection(self):
        with patch.object(packer.ram, "build") as build:
            packer.writer.link(self.root, "cm4", "board-pool")
        self.assertEqual(build.call_args.args[1], [["-p", "cardfs", "-p", "power-key", "--bins"], ["-p", "board-read", "--bin", "board-pool"],
                                                   ["-p", "board-owner", "--example", "cm4-write-owner"], ["-p", "warden", "--example", "cm4-write"]])


def real(root, server):
    """The programs as the compiler made them, in both images."""
    daemon = packer.server(server, hashlib.sha256(server.read_bytes()).hexdigest())
    for profile in packer.PROFILES:
        print(f"{profile}: {len(packer.archive(root, profile, LINE, SECRET, daemon))} bytes")


if __name__ == "__main__":
    if sys.argv[1:2] == ["--programs"]:
        real(Path(sys.argv[2]), Path(sys.argv[3]))
    else:
        unittest.main()
