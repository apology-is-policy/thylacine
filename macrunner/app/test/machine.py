#!/usr/bin/env python3
"""The machine the app starts is the machine tools/run-vm.sh starts for it.

src/vm.rs writes QEMU's command line for the product; every guest test runs on run-vm.sh's. This runs
run-vm.sh in the app's posture with a QEMU that only says what it was given, asks the app for its own
(--print-machine), and holds the two against each other: the same devices in the same order (their PCI
and MMIO slots follow from it), the same backends, the same boot words, the same options. What differs
on purpose is in the two lists below, with why; a difference that is in neither fails, and so does one
that is in a list and is not there any more. The machine that draws by OpenGL (--gl) is held to
run-vm.sh's with THYLACINE_GPU_DEV=virtio-gpu-gl-pci the same way.

  macrunner/app/test/machine.py [<app>]   exit 0 pass, 1 fail, 77 skipped (no app built)
"""
import os
import pathlib
import subprocess
import sys
import tempfile

CRATE = pathlib.Path(__file__).resolve().parent.parent
REPO = CRATE.parent.parent

# Options of one side only. A developer's run has a terminal; the app has two sockets instead, and
# takes nothing from the machine it runs on.
ONLY_RUN_VM = [
    ("-serial", "mon:stdio"),
    ("-parallel", "none"),
    ("-display", "dbus,p2p=on"),
]
ONLY_APP = [
    ("-name", "Thylacine"),
    ("-no-user-config", None),
    ("-nodefaults", None),
    ("-S", None),
    ("-display", "dbus,p2p=on,fd=@fd:display@"),
    ("-chardev", "socket,id=con,fd=@fd:console@"),
    ("-serial", "chardev:con"),
    ("-chardev", "socket,id=mon,fd=@fd:monitor@"),
    ("-object", "monitor-qmp,id=qmp,chardev=mon"),
]
# The same option said another way: run-vm.sh's, and the app's.
OTHER_WORDS = [
    # A developer's guest reaches the servers of the Mac it is tried on; a person's does not.
    ("-netdev", "user,id=net0", "user,id=net0,host-loopback=off"),
    ("-netdev", "user,id=net1", "user,id=net1,host-loopback=off"),
]
# Options with no value.
ALONE = {"-S", "-no-user-config", "-nodefaults", "-nographic", "-s"}

FAKE_QEMU = """#!/bin/sh
case "$1" in
    --version) echo "QEMU emulator version 11.1.4"; exit 0 ;;
    -accel) [ "$2" != help ] || { echo hvf; exit 0; } ;;
esac
printf '%s\\n' "$@" > "$FAKE_QEMU_SAID"
"""


def options(args, whose):
    """The command line as (option, value) pairs, in order."""
    out, i = [], 0
    while i < len(args):
        if not args[i].startswith("-"):
            sys.exit(f"FAIL: {whose}: {args[i]!r} where an option is expected")
        if args[i] in ALONE:
            out.append((args[i], None))
            i += 1
        else:
            out.append((args[i], args[i + 1]))
            i += 2
    return out


def said(option, value):
    return option if value is None else f"{option} {value}"


def without(mine, declared, whose, wrong):
    """`mine` less the options declared to be this side's only."""
    left = list(mine)
    for o in declared:
        if o in left:
            left.remove(o)
        else:
            wrong.append(f"{whose} no longer has {said(*o)!r}, which this test says it has")
    return left


def by_gl(options):
    """The options of one side only, for the machine whose display draws by OpenGL ES."""
    return [(o, f"{v},gl=es" if o == "-display" else v) for o, v in options]


def main():
    app = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else CRATE / "target/release/thylacine-mac")
    if not os.access(app, os.X_OK):
        print(f"SKIP: no app at {app}")
        return 77
    return max(compare(app, gl) for gl in (False, True))


def compare(app, gl):
    """One machine of the app's against run-vm.sh's: 0 if they are the same, 1 if not."""
    which = "the machine that draws by OpenGL" if gl else "the machine"
    only_run_vm, only_app = (by_gl(ONLY_RUN_VM), by_gl(ONLY_APP)) if gl else (ONLY_RUN_VM, ONLY_APP)
    wrong = []
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp).resolve()
        build = tmp / "build"
        for name in ["kernel/thylacine.bin", "ramfs.cpio", "fixtures/system.img", "fixtures/pool.img", "disk.img"]:
            (build / name).parent.mkdir(parents=True, exist_ok=True)
            (build / name).write_bytes(b"x")
        fake = tmp / "qemu-system-aarch64"
        fake.write_text(FAKE_QEMU)
        fake.chmod(0o755)
        # Nothing of the caller's: a lever left set in a shell would be a difference.
        env = {k: v for k, v in os.environ.items() if not k.startswith("THYLACINE_")}
        env |= {
            "FAKE_QEMU_SAID": str(tmp / "said"),
            "THYLACINE_QEMU": str(fake),
            "THYLACINE_BUILD_DIR": str(build / "kernel"),
            "THYLACINE_RAMFS_CPIO": str(build / "ramfs.cpio"),
            "THYLACINE_POOL_IMG": str(build / "fixtures/pool.img"),
            "THYLACINE_SYSTEM_IMG": str(build / "fixtures/system.img"),
            "THYLACINE_DISK_IMG": str(build / "disk.img"),
            "THYLACINE_DISPLAY": "app",
            "THYLACINE_ACCEL": "hvf",
            "THYLACINE_GIC": "3",
            "THYLACINE_AUDIODEV": "coreaudio",
            "THYLACINE_NO_SHARE": "1",
            "THYLACINE_NO_QMP": "1",
            "THYLACINE_SERIAL_SAK": "0",
            "THYLACINE_MAC_LINE": str(tmp / "line"),
        }
        if gl:
            env["THYLACINE_GPU_DEV"] = "virtio-gpu-gl-pci"
        run = subprocess.run(
            [REPO / "tools/run-vm.sh"], env=env, stdin=subprocess.DEVNULL, capture_output=True, text=True
        )
        if run.returncode or not (tmp / "said").exists():
            print(f"FAIL: {which}: run-vm.sh started no QEMU (rc {run.returncode}): {run.stderr.strip()[-600:]}")
            return 1
        theirs = options((tmp / "said").read_text().splitlines(), "run-vm.sh")
        ask = [app, "--boot", build, "--mac-line", tmp / "line", "--print-machine"]
        if gl:
            ask.append("--gl")
        run = subprocess.run(ask, stdin=subprocess.DEVNULL, capture_output=True, text=True)
        if run.returncode:
            print(f"FAIL: {which}: the app says none (rc {run.returncode}): {run.stderr.strip()[-600:]}")
            return 1
        ours = options(run.stdout.splitlines(), "the app")

    devices = [v for o, v in theirs if o == "-device"]
    if len(devices) < 10:
        wrong.append(f"run-vm.sh's machine has {len(devices)} devices: this is not the app's posture")
    if gl and not any(d.startswith("virtio-gpu-gl-pci,") for d in devices):
        wrong.append("run-vm.sh's machine has no graphics device that draws by OpenGL")
    theirs = without(theirs, only_run_vm, "run-vm.sh", wrong)
    ours = without(ours, only_app, "the app", wrong)
    for option, word, other in OTHER_WORDS:
        if (option, other) in ours:
            ours[ours.index((option, other))] = (option, word)
        else:
            wrong.append(f"the app no longer has {other!r}, which this test says it has")

    # The boot words are a set to the guest, which looks each up by its name; one said twice counts
    # two devices. Everything else is held as it stands, and the devices in their order too.
    def split(opts):
        words = [w for o, v in opts if o == "-append" for w in v.split()]
        return sorted(words), sorted(said(o, v) for o, v in opts if o != "-append"), [
            v for o, v in opts if o == "-device"
        ]

    their_words, their_rest, their_devices = split(theirs)
    our_words, our_rest, our_devices = split(ours)
    for what, a, b in [("boot word", their_words, our_words), ("option", their_rest, our_rest)]:
        for x in sorted(set(a) | set(b)):
            if a.count(x) != b.count(x):
                wrong.append(f"{what} {x!r}: run-vm.sh {a.count(x)}, the app {b.count(x)}")
    if their_devices != our_devices and sorted(their_devices) == sorted(our_devices):
        wrong.append(f"the devices are in another order:\n  run-vm.sh {their_devices}\n  the app   {our_devices}")
    for w in wrong:
        print(f"FAIL: {which}: {w}")
    if not wrong:
        print(f"PASS: {which} is one: {len(their_devices)} devices, {len(their_words)} boot words, {len(their_rest)} options")
    return 1 if wrong else 0


if __name__ == "__main__":
    sys.exit(main())
