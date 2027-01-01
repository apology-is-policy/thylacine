#!/usr/bin/env python3
"""Build a read-only comparison initrd for the CM4 or its QEMU rehearsal.

WRITTEN is the small side file made by board-read-card.py, never the disk.
Give a new output name. --check compares the whole file to a fresh build.
The choice is mandatory. No image is a boot authorization. Keep the
physical one offline until BOARD-STORAGE-DESIGN section 11 is satisfied.
"""
import argparse
import hashlib
import io
import os
from pathlib import Path
import re
import stat
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import board_ramfs as ram  # noqa: E402
import mkcpio  # noqa: E402

# Archive name, Cargo artifact, required role markers. Build from a trusted
# tree. Markers catch accidental substitution, they do not authenticate code.
COMMON = (
    ("bin/joey", "board-read", (b"board-read:", b"/bin/warden", b"/board-read.card")),
    # Text::line adds the prefix at runtime. Older reports had both
    # verdicts but could call a request that failed every try clean.
    ("bin/cardfs", "cardfs", (b"cardfs:", b"/srv/card", b"read-only",
                              b"no request had to be repeated", b"NOT CLEAN, at ",
                              b"request(s) failed for good")),
    ("bin/power-key", "power-key", (b"power-key:", b"/ctl/power")),
)
PROFILES = {
    "cm4": COMMON + (
        ("bin/board-owner", "board-owner", (b"board-owner:", b"record=3")),
        ("bin/warden", "examples/cm4-read", (b"STAYING\n", b"board-owner", b"record=3", b"read-only")),
    ),
    "qemu-owner": COMMON + (
        ("bin/board-owner", "examples/qemu-owner", (b"QEMU ONLY", b"record=3", b"owner-scenario")),
        ("bin/warden", "examples/qemu-owner-read",
         (b"STAYING\n", b"QEMU ONLY", b"board-owner", b"record=3", b"read-only")),
    ),
    "qemu": COMMON + (
        ("bin/warden", "examples/qemu-read", (b"STAYING\n", b"QEMU ONLY", b"emmc2-hz=100000000-100000000", b"read-only")),
    ),
}


def written(path):
    info = path.lstat()
    if not stat.S_ISREG(info.st_mode) or info.st_size >= 128:
        raise ValueError("expected the short regular file from board-read-card.py")
    with path.open("rb") as f:
        line = f.read(128)
    match = re.fullmatch(rb"salt=[0-9a-f]{16} 2=([1-9][0-9]{0,9}) 3=([1-9][0-9]{0,9})\n", line)
    if not match or len(line) != info.st_size:
        raise ValueError("malformed board-read.card")
    counts = tuple(map(int, match.groups()))
    if min(counts) < 8192 or sum(counts) >= 1 << 32:
        raise ValueError("impossible card partition sizes")
    return line


def link(target, profile):
    packages = []
    for _, artifact, _ in PROFILES[profile]:
        if not artifact.startswith("examples/"):
            packages.extend(("-p", artifact))
    selections = [packages + ["--bins"], ["-p", "warden", "--example", profile + "-read"]]
    if profile == "qemu-owner":
        selections.append(["-p", "board-owner", "--example", "qemu-owner"])
    return ram.build(target, selections)


def archive(release, profile, line):
    out = io.BytesIO()
    mkcpio.emit_entry(out, "bin", b"", 0o040555)
    for name, artifact, required in PROFILES[profile]:
        data = ram.executable(release / artifact)
        simulated = profile != "cm4" and name in ("bin/warden", "bin/board-owner")
        if any(m not in data for m in required) or (b"QEMU ONLY" in data) != simulated:
            raise ValueError(f"wrong {profile} program for {name}")
        # `record=3` is within the word of those that write. The emulator's owner alone has both.
        if artifact != "examples/qemu-owner" and b"pool-record=3" in data:
            raise ValueError(f"{name} is of the start that writes")
        if name == "bin/warden" and (
                b"ask-only" in data or (profile == "qemu" and b"board-owner" in data)
                or (profile != "qemu" and b"emmc2-hz=100000000-100000000" in data)):
            raise ValueError("mixed Warden profiles")
        if name in ("bin/board-owner", "bin/cardfs"):
            ram.check_counter(data, name)
        mkcpio.emit_entry(out, name, data, 0o100555)
    mkcpio.emit_entry(out, "board-read.card", line, 0o100444)
    mkcpio.emit_trailer(out)
    return out.getvalue()


def verify(path, expected, profile):
    members = {"bin": 0o040555, "board-read.card": 0o100444}
    members.update({name: 0o100555 for name, _, _ in PROFILES[profile]})
    ram.check(path, expected, members)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    for name in PROFILES:
        mode.add_argument("--" + name, dest="profile", action="store_const", const=name)
    parser.add_argument("written", type=Path)
    parser.add_argument("file", type=Path)
    parser.add_argument("--check", action="store_true", help="compare only, without writing the file")
    args = parser.parse_args()
    if not args.check and os.path.lexists(args.file):
        parser.error("give a new file name or use --check")
    line = written(args.written)
    build = ram.ROOT / "build"
    build.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="board-read-", dir=build) as target:
        expected = archive(link(Path(target), args.profile), args.profile, line)

        def compare(path, data):
            verify(path, data, args.profile)

        if not args.check:
            ram.publish_new(args.file, expected, compare, ".board-read-")
        compare(args.file, expected)
    label = "QEMU ONLY" if args.profile != "cm4" else "CM4 offline comparison"
    print(f"{label}  {args.file}  {len(expected)} bytes  sha256 {hashlib.sha256(expected).hexdigest()}")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(f"board-read-ramfs: {error}")
