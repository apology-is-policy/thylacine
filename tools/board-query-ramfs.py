#!/usr/bin/env python3
"""Build a private CM4 firmware diagnostic initrd, without any disk or login.

Run under a build lease. Give a new path for the uncompressed newc file.
--check rebuilds the same three programs and compares an existing file.
See docs/BOARD-CARD-WARDEN.md. This never builds the ordinary RAM image.
"""
import argparse
import hashlib
import io
import os
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import mkcpio  # noqa: E402
from board_ramfs import ROOT, build as build_programs, check, check_counter, executable, publish_new  # noqa: E402

# The names on the right are Cargo artifacts in this invocation's fresh
# target directory. In particular, never glob a directory, stage an
# existing bin/ tree, or fall back to the installed warden.
PROGRAMS = (
    ("bin/board-owner", "board-owner"),
    ("bin/joey", "board-first"),
    ("bin/warden", "examples/cm4-query"),
)


def link(target):
    # A --bin selection on the workspace would also find the ordinary
    # warden. Give the example its own invocation.
    return build_programs(target, (
        ["-p", "board-first", "-p", "board-owner", "--bins"],
        ["-p", "warden", "--example", "cm4-query"],
    ))


def read_program(path, name):
    data = executable(path)
    # Only the query Warden may run in this image. The owner itself
    # understands both modes. Its argv, supplied by Warden, selects one.
    markers = {"bin/joey": (b"board-first:", b"/bin/warden"),
               "bin/warden": (b"board-owner", b"ask-only"),
               "bin/board-owner": (b"board-owner:", b"record=3")}
    if any(m not in data for m in markers[name]) or b"QEMU ONLY" in data:
        raise ValueError(f"wrong program for {name}")
    if name == "bin/warden" and any(m in data for m in (b"record=3", b"read-only", b"/srv/card")):
        raise ValueError("card-capable Warden in the query image")
    if name == "bin/board-owner":
        if b"pool-record=3" in data:     # `record=3` is within that word
            raise ValueError("the owner of the start that writes, in the query image")
        check_counter(data, name)
    return data


def archive(release):
    image = io.BytesIO()
    mkcpio.emit_entry(image, "bin", b"", 0o040555)
    for name, program in PROGRAMS:
        mkcpio.emit_entry(image, name, read_program(release / program, name), 0o100555)
    mkcpio.emit_trailer(image)
    return image.getvalue()


def verify(path, expected):
    check(path, expected, {"bin": 0o040555, "bin/board-owner": 0o100555,
                           "bin/joey": 0o100555, "bin/warden": 0o100555})


def publish(path, expected):
    publish_new(path, expected, verify, ".board-query-")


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
