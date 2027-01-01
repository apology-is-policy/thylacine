"""Common offline build and no-replace publication for the private CM4 images.

Callers fix the Cargo selections, roles and exact newc contents. There is
no command-line interface for arbitrary programs or existing bin trees.
"""
import json
import os
from pathlib import Path
import re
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
    """Use the workspace linker script and build.sh's path remapping, and give the same bytes on every host."""
    subprocess.run([sys.executable, "-B", TOOLS / "patch-crates.py"], check=True, cwd=ROOT)
    # Preserve the final digest line for scripts. Log compiler versions
    # from Cargo's working directory, including any rustup override.
    def told(*command):
        return subprocess.run([*command], check=True, cwd=ROOT / "usr", stdout=subprocess.PIPE, text=True).stdout

    rustc = os.environ.get("RUSTC", "rustc")
    version = told(rustc, "-Vv")
    print(version + told("cargo", "-V"), end="", flush=True)
    commit = re.search(r"^commit-hash: ([0-9a-f]{40})$", version, re.M)
    if not commit:
        raise ValueError("rustc does not say which commit it is")
    # rustc calls its own library /rustc/COMMIT, but by its place on this disk where the library's sources are installed too.
    library = Path(told(rustc, "--print", "sysroot").strip()) / "lib/rustlib/src/rust"
    maps = [f"--remap-path-prefix={src}={dest}"
            for base, dest in ((Path.home(), "/build"), (ROOT, "/thylacine"), (library, f"/rustc/{commit[1]}"))
            for src in (base, base.resolve())]
    command = ["cargo", "build", "--locked", "--offline", "--release", "--jobs", "1",
               "--target", TARGET, "--target-dir", target,
               "--features", "libthyla-rs/ordered-counter",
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


def check_counter(data, name):
    """Check linked A64 instructions in a trusted, freshly built driver.

    Our RX segment also holds rodata. Inspect only allocated executable
    sections, starting a fresh instruction history at each section. This
    checks encoding and adjacency, not control flow or clock behavior.
    """
    table, = struct.unpack_from("<Q", data, 40)
    stride, count = struct.unpack_from("<HH", data, 58)
    if table < 64 or stride != 64 or not count or table + count * stride > len(data):
        raise ValueError(f"{name}: missing or invalid section table")
    reads = 0
    for pos in range(table, table + count * stride, stride):
        kind, flags, address, offset, size = struct.unpack_from("<IQQQQ", data, pos + 4)
        if not flags & 4:  # SHF_EXECINSTR
            continue
        if (kind != 1 or not flags & 2 or (address | offset | size) & 3
                or offset < 64 or offset + size > len(data)):
            raise ValueError(f"{name}: invalid executable section")
        previous = None
        for i in range(offset, offset + size, 4):
            word, = struct.unpack_from("<I", data, i)
            # MRS Xt, CNTVCT_EL0. The destination occupies bits [4:0].
            if word & 0xffffffe0 == 0xd53be040:
                if previous != 0xd5033fdf:  # ISB SY
                    raise ValueError(f"{name}: CNTVCT_EL0 without ISB at file offset {i:#x}")
                reads += 1
            previous = word
    if not reads:
        raise ValueError(f"{name}: no CNTVCT_EL0 instruction")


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
