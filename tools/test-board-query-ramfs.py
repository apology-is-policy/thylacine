#!/usr/bin/env python3
"""Fast, synthetic packaging checks. No cargo build, emulator or block device."""
import importlib.util
import json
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

    def test_query_checks_every_counter_read_in_code(self):
        role = b"board-owner: ask-only record=3"
        barrier, read = PAIR[:4], PAIR[4:]
        nop = bytes.fromhex("1f 20 03 d5")
        for code in (read, barrier, PAIR + read, barrier + nop + read,
                     PAIR + nop + read, nop, b"", PAIR[:-1]):
            # A good pair in the data cannot rescue the code.
            self.owner.write_bytes(elf(role + PAIR, code))
            with self.subTest(code=code), self.assertRaises(ValueError):
                query.archive(self.release)
        for reg in range(32):
            mrs = bytes([0x40 + reg]) + read[1:]
            self.owner.write_bytes(elf(role + read, barrier + mrs))
            query.archive(self.release)
            self.owner.write_bytes(elf(role, PAIR + nop + mrs))
            with self.subTest(reg=reg), self.assertRaisesRegex(ValueError, "without ISB"):
                query.archive(self.release)

    def test_isb_cannot_cross_sections(self):
        # Even two contiguous code sections have independent entry points.
        data = bytearray(elf(b"board-owner: ask-only record=3"))
        data[192:192] = bytes(64)
        struct.pack_into("<H", data, 60, 3)
        struct.pack_into("<QQ", data, 152, 256, 4)
        struct.pack_into("<IQQQQ", data, 196, 1, 6, 0x400004, 260, 4)
        self.owner.write_bytes(data)
        with self.assertRaisesRegex(ValueError, "without ISB"):
            query.archive(self.release)

    def test_bad_counter_sections(self):
        good = self.owner.read_bytes()
        for at, fmt, value in [(40, "Q", 0), (40, "Q", 2**64 - 1),
                               (58, "H", 0), (60, "H", 3), (132, "I", 8),
                               (136, "Q", 2), (144, "Q", 1), (152, "Q", 193),
                               (160, "Q", 2**64 - 4)]:
            data = bytearray(good)
            struct.pack_into("<" + fmt, data, at, value)
            self.owner.write_bytes(data)
            with self.subTest(at=at), self.assertRaises(ValueError):
                query.archive(self.release)

    def test_no_card_or_emulator(self):
        good = self.warden.read_bytes()
        for text in (b"QEMU ONLY", b"record=3", b"read-only", b"/srv/card"):
            self.warden.write_bytes(good + text)
            with self.assertRaises(ValueError):
                query.archive(self.release)

    def test_no_owner_of_the_start_that_writes(self):
        self.owner.write_bytes(elf(b"board-owner: ask-only pool-record=3"))
        with self.assertRaisesRegex(ValueError, "start that writes"):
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
        commit, home = "8b" * 20, Path.home()
        said = {"-Vv": f"rustc 1.0\ncommit-hash: {commit}\nhost: here\n", "-V": "cargo 1.0\n", "sysroot": f"{home}/rust\n"}

        def answer(command, **how):
            return subprocess.CompletedProcess(command, 0, said.get(command[-1]))

        with patch.object(subprocess, "run", side_effect=answer) as run:
            out = query.link(self.root)
        self.assertEqual(out, self.root / "aarch64-unknown-none/release")
        prepare, compiler, cargo, sysroot, drivers, diagnostic = run.call_args_list
        self.assertEqual(sysroot.args[0], [os.environ.get("RUSTC", "rustc"), "--print", "sysroot"])
        self.assertEqual(compiler.args[0], [os.environ.get("RUSTC", "rustc"), "-Vv"])
        self.assertEqual(cargo.args[0], ["cargo", "-V"])
        for call in (compiler, cargo, sysroot):
            self.assertEqual(call.kwargs["cwd"], query.ROOT / "usr")
        self.assertEqual(prepare.args[0][-1].name, "patch-crates.py")
        for call in run.call_args_list:
            self.assertTrue(call.kwargs["check"])
        for call in (drivers, diagnostic):
            cmd = call.args[0]
            self.assertEqual(cmd[:2], ["cargo", "build"])
            self.assertEqual(cmd[cmd.index("--features")+1], "libthyla-rs/ordered-counter")
            for flag in ("--offline", "--release", "--locked"):
                self.assertIn(flag, cmd)
            self.assertEqual(cmd[cmd.index("--target-dir")+1], self.root)
            self.assertEqual(cmd[cmd.index("--target")+1], "aarch64-unknown-none")
            self.assertEqual(call.kwargs["cwd"], query.ROOT / "usr")
            # The last one that fits is taken, and the library may lie in the home.
            flags = json.loads(cmd[cmd.index("--config")+1].split("rustflags=", 1)[1])
            self.assertEqual(flags[0], f"--remap-path-prefix={home}=/build")
            self.assertTrue(flags[-1].endswith(f"/rust/lib/rustlib/src/rust=/rustc/{commit}"), flags)
        said["-Vv"] = "rustc 1.0\ncommit-hash: unknown\n"
        with patch.object(subprocess, "run", side_effect=answer), self.assertRaisesRegex(ValueError, "which commit"):
            query.link(self.root)
        self.assertEqual(drivers.args[0][-5:], ["-p", "board-first", "-p", "board-owner", "--bins"])
        self.assertEqual(diagnostic.args[0][-4:], ["-p", "warden", "--example", "cm4-query"])


if __name__ == "__main__":
    unittest.main()
