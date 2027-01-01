#!/usr/bin/env python3
"""The packer of the start that writes (tools/board-write-ramfs.py), with ARM headers that are made up and the real newc writer.

--programs DIR also packs the programs that a cross-build left there, for what they have in them is only as good as the last time somebody looked.
"""
import importlib.util
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch


def load(name):
    spec = importlib.util.spec_from_file_location(name.replace("-", "_"), Path(__file__).with_name(name + ".py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


packer, reader = load("board-write-ramfs"), load("test-board-read-ramfs")
PAIR, elf = reader.PAIR, reader.elf
LINE = b"new=fedcba9876543210 salt=0123456789abcdef 2=196605 3=3862528\n"
PROGRAMS = {
    "board-write": b"board-write: /bin/warden /board-write.card card-notice=3,4 STAYING\n WRITE\n THE CARD GIVES BACK WHAT WAS WRITTEN NOTHING WAS WRITTEN",
    "cardfs": b"cardfs: /srv/card read-only held-back= card start no request had to be repeated NOT CLEAN, at 1 request(s) failed for good",
    "power-key": b"power-key: /ctl/power",
    "examples/cm4-write-owner": b"board-owner: pool-record=3",
    "examples/cm4-write": b"STAYING\n WRITE\n board-owner pool-record=3 discard write comparison cardfs ready after ",
    "examples/qemu-owner": b"QEMU ONLY pool-record=3 record=3 ask-only owner-scenario",
    "examples/qemu-owner-write": b"QEMU ONLY STAYING\n WRITE\n board-owner pool-record=3 discard write comparison cardfs ready after ",
    # Those of the starts that only read, and of every image.
    "board-read": b"board-read: /bin/warden /board-read.card STAYING\n THE CARD READS RIGHT",
    "board-owner": b"board-owner: record=3 ask-only",
    "examples/cm4-read": b"STAYING\n read-only board-owner record=3",
    "examples/qemu-owner-read": b"QEMU ONLY STAYING\n read-only board-owner record=3",
    "warden": b"ordinary image",
}


class Writer(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        (self.root / "examples").mkdir()
        self.line = self.root / "line"
        self.line.write_bytes(LINE)
        self.out = self.root / "image"
        for name, text in PROGRAMS.items():
            (self.root / name).write_bytes(elf(text))

    def image(self, profile):
        return packer.archive(self.root, profile, LINE)

    def refused(self, target, data, profile, why=None):
        path = self.root / target
        good = path.read_bytes()
        path.write_bytes(data)
        with self.subTest(target=target, profile=profile), self.assertRaisesRegex(ValueError, why or "wrong|only reads"):
            self.image(profile)
        path.write_bytes(good)

    def test_exact_profiles(self):
        for profile in packer.PROFILES:
            data = self.image(profile)
            members = {"bin": 0o40555, "board-write.card": 0o100444}
            members.update({"bin/" + name: 0o100555 for name in ("joey", "warden", "power-key", "cardfs", "board-owner")})
            self.assertEqual(packer.mkcpio.parse(data)[0], members)
            self.assertEqual((data.count(LINE), b"QEMU ONLY" in data), (1, profile != "cm4"))
            for name in ("board-write", "cardfs", "power-key", f"examples/{profile}-write", "examples/" + ("cm4-write-owner" if profile == "cm4" else "qemu-owner")):
                self.assertIn((self.root / name).read_bytes(), data)
            self.assertNotIn(b"ordinary", data)
            self.assertNotIn(b"board-read: ", data)

    def test_each_marker_is_wanted(self):
        for profile, roles in packer.PROFILES.items():
            for name, artifact, required in roles:
                good = (self.root / artifact).read_bytes()
                for marker in required:
                    self.assertIn(marker, good)
                    self.refused(artifact, good.replace(marker, b""), profile, "wrong .* program for " + name)
                simulated = profile != "cm4" and name in ("bin/warden", "bin/board-owner")
                self.refused(artifact, good.replace(b"QEMU ONLY", b"") if simulated else good + b"QEMU ONLY", profile)

    def test_programs_of_other_starts(self):
        for target, profile, source in (
                ("board-write", "cm4", "board-read"), ("board-write", "qemu-owner", "board-read"),
                ("examples/cm4-write-owner", "cm4", "board-owner"), ("examples/cm4-write-owner", "cm4", "examples/qemu-owner"),
                ("examples/cm4-write", "cm4", "examples/cm4-read"), ("examples/cm4-write", "cm4", "examples/qemu-owner-write"), ("examples/cm4-write", "cm4", "warden"),
                ("examples/qemu-owner", "qemu-owner", "examples/cm4-write-owner"), ("examples/qemu-owner", "qemu-owner", "board-owner"),
                ("examples/qemu-owner-write", "qemu-owner", "examples/cm4-write"), ("examples/qemu-owner-write", "qemu-owner", "examples/qemu-owner-read")):
            self.refused(target, (self.root / source).read_bytes(), profile)
        self.refused("examples/cm4-write", elf(PROGRAMS["examples/cm4-write"] + b"read-only"), "cm4", "only reads")
        self.refused("examples/cm4-write-owner", elf(PROGRAMS["examples/cm4-write-owner"] + b"ask-only"), "cm4", "only reads")
        for name in ("board-write", "examples/cm4-write-owner"):
            (self.root / name).unlink()
            with self.assertRaises(FileNotFoundError):
                self.image("cm4")
            (self.root / name).write_bytes(elf(PROGRAMS[name]))

    def test_each_driver_wants_its_barrier(self):
        for profile, roles in packer.PROFILES.items():
            for name, artifact, _ in roles:
                if name in ("bin/board-owner", "bin/cardfs"):
                    good = (self.root / artifact).read_bytes()
                    self.refused(artifact, good.replace(PAIR, bytes.fromhex("1f 20 03 d5") + PAIR[4:]), profile, name + ": CNTVCT_EL0 without ISB")

    def test_the_line_of_the_card(self):
        for bad in (b"", LINE[:-1], LINE * 2, LINE + bytes(128), LINE[21:], LINE.replace(b"196605", b"8191"), LINE.replace(b"3862528", b"4294967295"), LINE.replace(b"3862528", b"03862528"),
                    LINE.replace(b"fedcba9876543210", b"0123456789abcdef"),
                    # Two of its writes leave the same bytes.
                    b"new=00000000000000f0 salt=0000000000000001 2=8192 3=8192\n"):
            self.line.write_bytes(bad)
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                packer.written(self.line)
        self.line.write_bytes(LINE)
        self.assertEqual(packer.written(self.line), LINE)
        self.out.symlink_to(self.line)
        with self.assertRaises(ValueError):
            packer.written(self.out)

    def test_no_mode_default_and_no_overwrite(self):
        for args in ([], ["--qemu-owner", "--cm4"], ["--cm4"], ["--qemu-owner"]):
            result = subprocess.run([sys.executable, "-B", packer.__file__, *args, self.line, self.line], capture_output=True)
            self.assertEqual(result.returncode, 2)
        self.assertEqual(self.line.read_bytes(), LINE)

    def test_a_fresh_build_has_every_byte(self):
        data = self.image("qemu-owner")
        for bad in (data + b"x", data[:-1], data.replace(LINE, LINE.upper()), self.image("cm4")):
            self.out.write_bytes(bad)
            with self.assertRaises(ValueError):
                packer.verify(self.out, data, "qemu-owner")
        self.out.write_bytes(data)
        packer.verify(self.out, data, "qemu-owner")

    def test_cargo_selection(self):
        for profile, owner in (("cm4", "cm4-write-owner"), ("qemu-owner", "qemu-owner")):
            with patch.object(packer.ram, "build") as build:
                packer.link(self.root, profile)
            self.assertEqual(build.call_args.args[1], [["-p", "cardfs", "-p", "power-key", "--bins"], ["-p", "board-read", "--bin", "board-write"],
                                                       ["-p", "board-owner", "--example", owner], ["-p", "warden", "--example", profile + "-write"]])


def real(root):
    """The programs as the compiler made them, in both images."""
    for profile in packer.PROFILES:
        data = packer.archive(root, profile, LINE)
        print(f"{profile}: {len(data)} bytes")


if __name__ == "__main__":
    if sys.argv[1:2] == ["--programs"]:
        real(Path(sys.argv[2]))
    else:
        unittest.main()
