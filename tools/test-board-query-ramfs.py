#!/usr/bin/env python3
"""Fast, synthetic packaging checks. No cargo build, emulator or block device."""
import importlib.util
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest
from unittest.mock import patch

spec = importlib.util.spec_from_file_location("query", Path(__file__).with_name("board-query-ramfs.py"))
query = importlib.util.module_from_spec(spec)
spec.loader.exec_module(query)


def elf(markers):
    data = bytearray(64)
    data[:7] = b"\x7fELF\x02\x01\x01"
    struct.pack_into("<HHI", data, 16, 2, 183, 1)
    return bytes(data) + markers


class Diagnostic(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.release = self.root / "release"
        (self.release / "examples").mkdir(parents=True)
        self.pid1 = self.release / "board-first"
        self.pid1.write_bytes(elf(b"board-first: /bin/warden"))
        self.warden = self.release / "examples/cm4-query"
        self.warden.write_bytes(elf(b"board-owner ask-only"))
        self.owner = self.release / "board-owner"
        self.owner.write_bytes(elf(b"board-owner: ask-only record=3"))
        self.output = self.root / "test.cpio"

    def test_exact_members_and_bytes(self):
        for other in ("warden", "examples/qemu-card", "cardfs", "login", "joey", "system.key"):
            (self.release / other).write_bytes(b"stay out")
        image = query.archive(self.release)
        self.assertEqual(image, query.archive(self.release))
        self.assertNotIn(b"stay out", image)
        self.assertEqual(query.mkcpio.parse(image)[0],
                         {"bin": 0o40555, "bin/board-owner": 0o100555,
                          "bin/joey": 0o100555, "bin/warden": 0o100555})
        off = 0
        for expected, src in ((b"bin", None), (b"bin/board-owner", self.owner),
                              (b"bin/joey", self.pid1), (b"bin/warden", self.warden),
                              (b"TRAILER!!!", None)):
            size = int(image[off+54:off+62], 16)
            n = int(image[off+94:off+102], 16)
            self.assertEqual(image[off+110:off+110+n], expected + b"\0")
            start = (off + 110 + n + 3) & ~3
            self.assertEqual(image[start:start+size], src.read_bytes() if src else b"")
            off = (start + size + 3) & ~3
        self.assertEqual(off, len(image))

    def test_roles(self):
        for name, path in (("bin/joey", self.pid1), ("bin/warden", self.warden),
                           ("bin/board-owner", self.owner)):
            original = path.read_bytes()
            self.assertEqual(query.read_program(path, name), original)
            for wrong in (b"", original[:64], original[:18] + b"\x3e\0" + original[20:],
                          self.warden.read_bytes() if path != self.warden else self.owner.read_bytes()):
                path.write_bytes(wrong)
                with self.assertRaises(ValueError):
                    query.read_program(path, name)
            path.write_bytes(original)

    def test_no_card_or_emulator(self):
        good = self.warden.read_bytes()
        for text in (b"QEMU ONLY", b"record=3", b"read-only", b"/srv/card"):
            self.warden.write_bytes(good + text)
            with self.assertRaises(ValueError):
                query.archive(self.release)

    def test_no_fallback_or_links(self):
        moved = self.release / "warden"
        self.warden.rename(moved)
        with self.assertRaises(FileNotFoundError):
            query.archive(self.release)
        self.warden.symlink_to(moved)
        with self.assertRaises(ValueError):
            query.archive(self.release)

    def test_publish_once(self):
        expected = query.archive(self.release)
        query.publish(self.output, expected)
        query.verify(self.output, expected)
        self.pid1.write_bytes(self.pid1.read_bytes() + b"changed")
        with self.assertRaises(FileExistsError):
            query.publish(self.output, query.archive(self.release))
        self.assertEqual(self.output.read_bytes(), expected)
        link = self.root / "link"
        link.symlink_to(self.output)
        with self.assertRaises(FileExistsError):
            query.publish(link, expected)
        with self.assertRaises(ValueError):
            query.verify(link, expected)
        self.assertFalse(list(self.root.glob(".board-query-*")))

    def test_modified_bytes(self):
        image = query.archive(self.release)
        for bad in (image[:-1], image + b"x", image.replace(b"ask-only", b"record=3"),
                    image.replace(b"bin/warden", b"bin/joeyXX")):
            self.output.write_bytes(bad)
            with self.assertRaises(ValueError):
                query.verify(self.output, image)

    def test_path_check_is_required(self):
        image = query.archive(self.release)
        with patch.object(subprocess, "run", side_effect=subprocess.CalledProcessError(3, "check")):
            with self.assertRaises(subprocess.CalledProcessError):
                query.publish(self.output, image)
        self.assertFalse(os.path.lexists(self.output))

    def test_build_selection(self):
        with patch.object(subprocess, "run") as run:
            out = query.link(self.root)
        self.assertEqual(out, self.root / "aarch64-unknown-none/release")
        prepare, drivers, diagnostic = run.call_args_list
        self.assertEqual(prepare.args[0][-1].name, "patch-crates.py")
        for call in run.call_args_list:
            self.assertTrue(call.kwargs["check"])
        for call in (drivers, diagnostic):
            cmd = call.args[0]
            self.assertEqual(cmd[:2], ["cargo", "build"])
            for flag in ("--offline", "--release", "--locked"):
                self.assertIn(flag, cmd)
            self.assertEqual(cmd[cmd.index("--target-dir")+1], self.root)
            self.assertEqual(cmd[cmd.index("--target")+1], "aarch64-unknown-none")
            self.assertEqual(call.kwargs["cwd"], query.ROOT / "usr")
        self.assertEqual(drivers.args[0][-5:], ["-p", "board-first", "-p", "board-owner", "--bins"])
        self.assertEqual(diagnostic.args[0][-4:], ["-p", "warden", "--example", "cm4-query"])


if __name__ == "__main__":
    unittest.main()
