#!/usr/bin/env python3
"""Check the three private read profiles with synthetic ARM headers and a real newc writer."""
import importlib.util
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

spec = importlib.util.spec_from_file_location("reader", Path(__file__).with_name("board-read-ramfs.py"))
reader = importlib.util.module_from_spec(spec)
spec.loader.exec_module(reader)
LINE = b"salt=0123456789abcdef 2=196605 3=3862528\n"


# Minimal ELF64 with a null section, one executable section and role
# markers outside the code. ISB SY and MRS x9, CNTVCT_EL0.
PAIR = bytes.fromhex("df 3f 03 d5 49 e0 3b d5")


def elf(markers, code=PAIR):
    header = bytearray(192)
    header[:7] = b"\x7fELF\x02\x01\x01"
    struct.pack_into("<HHI", header, 16, 2, 183, 1)
    struct.pack_into("<Q", header, 40, 64)
    struct.pack_into("<HH", header, 58, 64, 2)
    struct.pack_into("<IQQQQ", header, 132, 1, 6, 0x400000, 192, len(code))
    return bytes(header) + code + markers


class Reader(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        (self.root / "examples").mkdir()
        self.line = self.root / "description"
        self.line.write_bytes(LINE)
        self.out = self.root / "image"
        for name, text in {
            "board-owner": b"board-owner: record=3 ask-only",
            "cardfs": (b"cardfs: /srv/card read-only no request had to be repeated "
                       b"NOT CLEAN, at 1 request(s) failed for good"),
            "power-key": b"power-key: /ctl/power",
            "board-read": b"board-read: /bin/warden /board-read.card",
            "examples/qemu-owner": b"QEMU ONLY record=3 owner-scenario",
            "examples/qemu-owner-read": b"QEMU ONLY STAYING\n read-only board-owner record=3",
            "examples/cm4-read": b"STAYING\n read-only board-owner record=3",
            "examples/qemu-read": b"QEMU ONLY STAYING\n read-only emmc2-hz=100000000-100000000",
            "warden": b"ordinary image",
            "joey": b"ordinary image",
        }.items():
            (self.root / name).write_bytes(elf(text))

    def image(self, profile):
        return reader.archive(self.root, profile, reader.written(self.line))

    def test_exact_profiles(self):
        for profile in ("cm4", "qemu", "qemu-owner"):
            data = self.image(profile)
            self.assertNotIn(b"ordinary image", data)
            self.assertEqual(data.count(LINE), 1)
            self.assertEqual(b"board-owner" in data, profile != "qemu")
            self.assertEqual(b"QEMU ONLY" in data, profile != "cm4")
            members = {"bin": 0o40555, "board-read.card": 0o100444}
            programs = ["joey", "warden", "power-key", "cardfs"]
            if profile != "qemu":
                programs.append("board-owner")
            members.update({"bin/" + name: 0o100555 for name in programs})
            self.assertEqual(reader.mkcpio.parse(data)[0], members)
            self.assertIn((self.root / "board-read").read_bytes(), data)
            self.assertIn((self.root / f"examples/{profile}-read").read_bytes(), data)

    def test_reject_swapped_wardens_and_emulator_strings(self):
        cm, sim = [self.root / "examples" / (p + "-read") for p in ("cm4", "qemu")]
        physical, simulated = cm.read_bytes(), sim.read_bytes()
        for path, profile, bad in [
            (cm, "cm4", simulated), (sim, "qemu", physical),
            (sim, "qemu", simulated + b"board-owner"), (cm, "cm4", physical + b"ask-only"),
            (cm, "cm4", physical + b"QEMU ONLY"), (cm, "cm4", physical.replace(b"record=3", b"")),
            (sim, "qemu", simulated.replace(b"QEMU ONLY", b"")),
        ]:
            path.write_bytes(bad)
            with self.assertRaises(ValueError):
                self.image(profile)
            path.write_bytes(physical if path == cm else simulated)
        for name in ("board-owner", "board-read", "cardfs", "power-key"):
            program = self.root / name
            original = program.read_bytes()
            program.write_bytes(original + b"QEMU ONLY")
            with self.assertRaises(ValueError):
                self.image("cm4")
            program.write_bytes(original)

    def test_reject_the_programs_of_the_start_that_writes(self):
        for profile, artifact in (("cm4", "board-owner"), ("cm4", "examples/cm4-read"), ("qemu-owner", "examples/qemu-owner-read")):
            path = self.root / artifact
            good = path.read_bytes()
            path.write_bytes(good.replace(b"record=3", b"pool-record=3"))
            with self.subTest(artifact=artifact), self.assertRaisesRegex(ValueError, "is of the start that writes"):
                self.image(profile)
            path.write_bytes(good)
        # The emulator's owner serves both.
        both = self.root / "examples/qemu-owner"
        both.write_bytes(both.read_bytes() + b"pool-record=3")
        self.image("qemu-owner")

    def test_missing_barrier_rejects_each_driver(self):
        for profile in ("cm4", "qemu", "qemu-owner"):
            for name, artifact, _ in reader.PROFILES[profile]:
                if name not in ("bin/board-owner", "bin/cardfs"):
                    continue
                path = self.root / artifact
                good = path.read_bytes()
                bad = good.replace(PAIR, bytes.fromhex("1f 20 03 d5") + PAIR[4:])
                self.assertNotEqual(bad, good)
                path.write_bytes(bad)
                with self.subTest(profile=profile, name=name), self.assertRaisesRegex(
                        ValueError, name + ": CNTVCT_EL0 without ISB"):
                    self.image(profile)
                path.write_bytes(good)

    def test_every_read_profile_requires_the_retry_report(self):
        # Keep all old role markers. A matching message in the reader
        # cannot make up for a server without the final count.
        client = self.root / "board-read"
        messages = (b"no request had to be repeated", b"NOT CLEAN, at ", b"request(s) failed for good")
        client.write_bytes(client.read_bytes() + b" ".join(messages))
        server = self.root / "cardfs"
        good = server.read_bytes()
        for missing in messages:
            self.assertIn(missing, good)
            server.write_bytes(good.replace(missing, b""))
            for profile in ("cm4", "qemu", "qemu-owner"):
                with self.subTest(profile=profile, missing=missing), self.assertRaisesRegex(
                        ValueError, "bin/cardfs"):
                    self.image(profile)

    def test_owner_fixture_rejects_mixed_roles_and_unmarked_programs(self):
        for target, profile, source in (
            ("board-owner", "cm4", "examples/qemu-owner"),
            ("examples/qemu-owner", "qemu-owner", "board-owner"),
            ("examples/cm4-read", "cm4", "examples/qemu-owner-read"),
            ("examples/qemu-read", "qemu", "examples/qemu-owner-read"),
            ("examples/qemu-owner-read", "qemu-owner", "examples/cm4-read"),
            ("examples/qemu-owner-read", "qemu-owner", "examples/qemu-read"),
            ("examples/qemu-owner-read", "qemu-owner", "examples/qemu-owner"),
        ):
            program = self.root / target
            good = program.read_bytes()
            program.write_bytes((self.root / source).read_bytes())
            with self.assertRaises(ValueError):
                self.image(profile)
            program.write_bytes(good)
        for target, marker in (
            ("examples/qemu-owner", b"owner-scenario"),
            ("examples/qemu-owner", b"record=3"),
            ("examples/qemu-owner", b"QEMU ONLY"),
            ("examples/qemu-owner-read", b"QEMU ONLY"),
        ):
            program = self.root / target
            good = program.read_bytes()
            program.write_bytes(good.replace(marker, b""))
            with self.assertRaises(ValueError):
                self.image("qemu-owner")
            program.write_bytes(good)
        (self.root / "examples/qemu-owner").unlink()
        with self.assertRaises(FileNotFoundError):
            self.image("qemu-owner")

    def test_missing_owner_only_valid_in_emulator(self):
        (self.root / "board-owner").unlink()
        self.image("qemu")
        with self.assertRaises(FileNotFoundError):
            self.image("cm4")

    def test_card_descriptor(self):
        for bad in (b"", LINE[:-1], LINE*2, LINE.upper(), LINE.replace(b"2=", b"3="),
                    LINE.replace(b"196605", b"8191"), LINE.replace(b"196605", b"4294967295"),
                    LINE + bytes(128), LINE.replace(b"3862528", b"-9999")):
            self.line.write_bytes(bad)
            with self.assertRaises(ValueError):
                self.image("cm4")
        self.line.write_bytes(LINE)
        self.out.symlink_to(self.line)
        with self.assertRaises(ValueError):
            reader.written(self.out)

    def test_no_mode_default_and_no_overwrite(self):
        for args in ([], ["--qemu", "--cm4"], ["--qemu-owner", "--qemu"],
                     ["--qemu-owner", "--cm4"], ["--cm4"], ["--qemu-owner"]):
            result = subprocess.run([sys.executable, "-B", reader.__file__, *args, self.line, self.line],
                                    capture_output=True)
            self.assertEqual(result.returncode, 2)
        self.assertEqual(self.line.read_bytes(), LINE)

    def test_rebuild_matches_every_byte(self):
        data = self.image("qemu")
        for bad in (data + b"x", data[:-1], data.replace(LINE, LINE.upper()), self.image("cm4")):
            self.out.write_bytes(bad)
            with self.assertRaises(ValueError):
                reader.verify(self.out, data, "qemu")
        self.out.write_bytes(data)
        reader.verify(self.out, data, "qemu")
        with self.assertRaises(ValueError):
            reader.verify(self.out, data, "cm4")

    def test_cargo_selection(self):
        for name in ("cm4", "qemu", "qemu-owner"):
            with patch.object(reader.ram, "build") as build:
                reader.link(self.root, name)
            bins, warden, *more = build.call_args.args[1]
            self.assertEqual(more, [["-p", "board-owner", "--example", "qemu-owner"]]
                             if name == "qemu-owner" else [])
            self.assertEqual(warden, ["-p", "warden", "--example", name + "-read"])
            self.assertEqual(bins, ["-p", "board-read", "-p", "cardfs", "-p", "power-key"]
                             + (["-p", "board-owner"] if name == "cm4" else []) + ["--bins"])


if __name__ == "__main__":
    unittest.main()
