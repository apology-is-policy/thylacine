#!/usr/bin/env python3
"""Build a private CM4 firmware diagnostic initrd, without any disk or login.

Run under a build lease. Give a new path for the uncompressed newc file.
--check rebuilds the same three programs and compares an existing file.
See docs/BOARD-CARD-WARDEN.md. This never builds the ordinary RAM image.
"""
import argparse
import hashlib
import io
import json
import os
from pathlib import Path
import stat
import struct
import subprocess
import sys
import tempfile

TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parent
sys.path.insert(0, str(TOOLS))
import mkcpio  # noqa: E402

TARGET = "aarch64-unknown-none"
# The names on the right are Cargo artifacts in this invocation's fresh
# target directory. In particular, never glob a directory, stage an
# existing bin/ tree, or fall back to the installed warden.
PROGRAMS = (
    ("bin/board-owner", "board-owner"),
    ("bin/joey", "board-first"),
    ("bin/warden", "examples/cm4-query"),
)


def link(target):
    """Use the workspace linker script and build.sh's path remapping."""
    subprocess.run([sys.executable, "-B", TOOLS / "patch-crates.py"], check=True, cwd=ROOT)
    maps = [f"--remap-path-prefix={src}={dest}"
            for base, dest in ((Path.home(), "/build"), (ROOT, "/thylacine"))
            for src in (base, base.resolve())]
    command = ["cargo", "build", "--locked", "--offline", "--release", "--jobs", "1",
               "--target", TARGET, "--target-dir", target,
               "--config", f"target.{TARGET}.rustflags={json.dumps(maps)}"]
    # A --bin selection on the workspace would also find the ordinary
    # warden. Give the example its own invocation.
    for selection in (["-p", "board-first", "-p", "board-owner", "--bins"],
                      ["-p", "warden", "--example", "cm4-query"]):
        subprocess.run(command + selection, cwd=ROOT / "usr", check=True)
    return target / TARGET / "release"


def read_program(path, name):
    """Catch packaging mistakes. Cargo and the selected sources are trusted."""
    if not stat.S_ISREG(path.lstat().st_mode):
        raise ValueError(f"{path} must be a regular file")
    data = path.read_bytes()
    if (len(data) < 64 or data[:7] != b"\x7fELF\x02\x01\x01"
            or struct.unpack_from("<HHI", data, 16) != (2, 183, 1)):
        raise ValueError(f"{path} is not an AArch64 executable")
    # Only the query Warden may run in this image. The owner itself
    # understands both modes. Its argv, supplied by Warden, selects one.
    markers = {"bin/joey": (b"board-first:", b"/bin/warden"),
               "bin/warden": (b"board-owner", b"ask-only"),
               "bin/board-owner": (b"board-owner:", b"record=3")}
    if any(m not in data for m in markers[name]) or b"QEMU ONLY" in data:
        raise ValueError(f"wrong program for {name}")
    if name == "bin/warden" and any(m in data for m in (b"record=3", b"read-only", b"/srv/card")):
        raise ValueError("card-capable Warden in the query image")
    return data


def archive(release):
    image = io.BytesIO()
    mkcpio.emit_entry(image, "bin", b"", 0o040555)
    for name, program in PROGRAMS:
        mkcpio.emit_entry(image, name, read_program(release / program, name), 0o100555)
    mkcpio.emit_trailer(image)
    return image.getvalue()


def verify(path, expected):
    # Comparing a map of name -> mode alone misses a duplicate, a different
    # executable under the same name, and material beyond the trailer.
    info = path.lstat()
    if not stat.S_ISREG(info.st_mode) or info.st_size != len(expected):
        raise ValueError(f"{path} is not a regular file of the expected length")
    data = path.read_bytes()
    if data != expected:
        raise ValueError(f"{path} differs from the diagnostic build")
    names, _ = mkcpio.parse(data)
    if names != {"bin": 0o040555, "bin/board-owner": 0o100555,
                 "bin/joey": 0o100555, "bin/warden": 0o100555}:
        raise ValueError("wrong diagnostic archive members or permissions")


def publish(path, expected):
    # A hard link publishes the checked file without replacing an earlier
    # image, following a destination link or opening any device for write.
    with tempfile.NamedTemporaryFile(dir=path.parent, prefix=".board-query-") as f:
        f.write(expected)
        f.flush()
        verify(Path(f.name), expected)
        subprocess.run([sys.executable, "-B", TOOLS / "check-builder-paths.py",
                        "--forbid", Path.home(), "--forbid", Path.home().resolve(),
                        "--forbid", ROOT, f.name], check=True)
        os.link(f.name, path)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("file", type=Path)
    parser.add_argument("--check", action="store_true", help="compare only, without writing the file")
    args = parser.parse_args()
    if not args.check and os.path.lexists(args.file):
        parser.error("give a new file name or use --check")
    build = ROOT / "build"
    build.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="board-query-", dir=build) as target:
        expected = archive(link(Path(target)))
        if not args.check:
            publish(args.file, expected)
        verify(args.file, expected)
    print(f"{args.file}  {len(expected)} bytes  sha256 {hashlib.sha256(expected).hexdigest()}")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(f"board-query-ramfs: {error}")
