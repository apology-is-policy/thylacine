#!/usr/bin/env python3
"""Build the initrd that writes to a card that may be lost, or its QEMU rehearsal.

WRITTEN is the small side file made by board-write-card.py, never the disk.
Give a new output name. --check compares the whole file to a fresh build.
The choice is mandatory. No image is a boot authorization. Keep the
physical one offline until BOARD-STORAGE-DESIGN section 13 is satisfied.
"""
import argparse
import hashlib
import importlib.util
import io
import os
from pathlib import Path
import stat
import subprocess
import sys
import tempfile

TOOLS = Path(__file__).resolve().parent
sys.path.insert(0, str(TOOLS))
import board_ramfs as ram  # noqa: E402
import mkcpio  # noqa: E402

spec = importlib.util.spec_from_file_location("board_write_card", TOOLS / "board-write-card.py")
card = importlib.util.module_from_spec(spec)
spec.loader.exec_module(card)

LINE = "board-write.card"
# Archive name, Cargo artifact, what it has to have in it. This catches a
# mistake in packing. It does not vouch for the code.
COMMON = (
    ("bin/joey", "board-write", (b"board-write: ", b"/bin/warden", b"/" + LINE.encode(), b"card-notice=3,4", b"STAYING\n", b"WRITE\n",
                                 b"THE CARD GIVES BACK WHAT WAS WRITTEN", b"NOTHING WAS WRITTEN")),
    # `health` is what the writer decides by, the last line is what people read.
    ("bin/cardfs", "cardfs", (b"cardfs:", b"/srv/card", b"read-only", b"held-back=", b"card start ", b"no request had to be repeated",
                              b"NOT CLEAN, at ", b"request(s) failed for good")),
    ("bin/power-key", "power-key", (b"power-key:", b"/ctl/power")),
)
WARDEN = (b"STAYING\n", b"WRITE\n", b"board-owner", b"pool-record=3", b"discard write comparison", b"cardfs ready after ")
PROFILES = {
    "cm4": COMMON + (
        ("bin/board-owner", "examples/cm4-write-owner", (b"board-owner:", b"pool-record=3")),
        ("bin/warden", "examples/cm4-write", WARDEN),
    ),
    "qemu-owner": COMMON + (
        ("bin/board-owner", "examples/qemu-owner", (b"QEMU ONLY", b"pool-record=3", b"owner-scenario")),
        ("bin/warden", "examples/qemu-owner-write", (b"QEMU ONLY",) + WARDEN),
    ),
}


def written(path):
    info = path.lstat()
    if not stat.S_ISREG(info.st_mode) or info.st_size >= 128:
        raise ValueError("expected the short regular file from board-write-card.py")
    with path.open("rb") as f:
        line = f.read(128)
    new, salt, _, pool = card.told(line)
    card.states(salt, new, pool)
    return line


def link(target, profile, first="board-write"):
    ours = [["-p", artifact] for _, artifact, _ in COMMON[1:]]
    return ram.build(target, [
        [*sum(ours, []), "--bins"],
        ["-p", "board-read", "--bin", first],
        ["-p", "board-owner", "--example", "cm4-write-owner" if profile == "cm4" else "qemu-owner"],
        ["-p", "warden", "--example", profile + "-write"],
    ])


def programs(out, release, profile, roles):
    mkcpio.emit_entry(out, "bin", b"", 0o040555)
    for name, artifact, required in roles:
        data = ram.executable(release / artifact)
        simulated = profile != "cm4" and name in ("bin/warden", "bin/board-owner")
        if any(m not in data for m in required) or (b"QEMU ONLY" in data) != simulated:
            raise ValueError(f"wrong {profile} program for {name}")
        # The Wardens and the owner of the starts that only read.
        if (name == "bin/warden" and b"read-only" in data) or (name == "bin/board-owner" and not simulated and b"ask-only" in data):
            raise ValueError(f"{name} is one of a start that only reads")
        if name in ("bin/board-owner", "bin/cardfs"):
            ram.check_counter(data, name)
        mkcpio.emit_entry(out, name, data, 0o100555)


def archive(release, profile, line):
    out = io.BytesIO()
    programs(out, release, profile, PROFILES[profile])
    mkcpio.emit_entry(out, LINE, line, 0o100444)
    mkcpio.emit_trailer(out)
    return out.getvalue()


def verify(path, expected, profile):
    members = {"bin": 0o040555, LINE: 0o100444}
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
    with tempfile.TemporaryDirectory(prefix="board-write-", dir=build) as target:
        expected = archive(link(Path(target), args.profile), args.profile, line)

        def compare(path, data):
            verify(path, data, args.profile)

        if not args.check:
            ram.publish_new(args.file, expected, compare, ".board-write-")
        compare(args.file, expected)
    label = "QEMU ONLY" if args.profile != "cm4" else "CM4, WRITES TO THE CARD"
    print(f"{label}  {args.file}  {len(expected)} bytes  sha256 {hashlib.sha256(expected).hexdigest()}")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(f"board-write-ramfs: {error}")
