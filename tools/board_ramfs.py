"""Common offline build and no-replace publication for the private CM4 images.

Callers fix the Cargo selections, roles and exact newc contents. There is
no command-line interface for arbitrary programs or existing bin trees.
"""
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


def build(target, selections):
    """Use the workspace linker script and build.sh's path remapping."""
    subprocess.run([sys.executable, "-B", TOOLS / "patch-crates.py"], check=True, cwd=ROOT)
    maps = [f"--remap-path-prefix={src}={dest}"
            for base, dest in ((Path.home(), "/build"), (ROOT, "/thylacine"))
            for src in (base, base.resolve())]
    command = ["cargo", "build", "--locked", "--offline", "--release", "--jobs", "1",
               "--target", TARGET, "--target-dir", target,
               "--config", f"target.{TARGET}.rustflags={json.dumps(maps)}"]
    for selection in selections:
        subprocess.run(command + selection, cwd=ROOT / "usr", check=True)
    return target / TARGET / "release"


def executable(path):
    """Catch packaging mistakes. Cargo and the selected sources are trusted."""
    if not stat.S_ISREG(path.lstat().st_mode):
        raise ValueError(f"{path} must be a regular file")
    data = path.read_bytes()
    if (len(data) < 64 or data[:7] != b"\x7fELF\x02\x01\x01"
            or struct.unpack_from("<HHI", data, 16) != (2, 183, 1)):
        raise ValueError(f"{path} is not an AArch64 executable")
    return data


def check(path, expected, members):
    # Comparing a map of name -> mode alone misses a duplicate, a different
    # executable under the same name, and material beyond the trailer.
    info = path.lstat()
    if not stat.S_ISREG(info.st_mode) or info.st_size != len(expected):
        raise ValueError(f"{path} is not a regular file of the expected length")
    data = path.read_bytes()
    if data != expected:
        raise ValueError(f"{path} differs from the fresh build")
    names, _ = mkcpio.parse(data)
    if names != members:
        raise ValueError("wrong archive members or permissions")


def publish_new(path, expected, verify, prefix):
    # A hard link publishes the checked file without replacing an earlier
    # image, following a destination link or opening any device for write.
    with tempfile.NamedTemporaryFile(dir=path.parent, prefix=prefix) as f:
        f.write(expected)
        f.flush()
        verify(Path(f.name), expected)
        subprocess.run([sys.executable, "-B", TOOLS / "check-builder-paths.py",
                        "--forbid", Path.home(), "--forbid", Path.home().resolve(),
                        "--forbid", ROOT, f.name], check=True)
        os.link(f.name, path)
