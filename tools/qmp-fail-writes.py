#!/usr/bin/env python3
"""tools/qmp-fail-writes.py -- from now on every write to a running machine's drive fails with EIO.

What the drive holds stays readable. QEMU puts a new, empty image over the drive, and a filter
(blkdebug) under that image refuses each write and each flush. The guest sees a disk that has
stopped taking writes; the drive's own image is not touched any more.

usage: qmp-fail-writes.py -s SOCK -d DRIVE -o OVERLAY
OVERLAY is a new file, which has to stay until the machine ends.
"""

import argparse
import json
import os
import socket
import subprocess
import sys


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-s", dest="sock", required=True)
    ap.add_argument("-d", dest="drive", required=True)
    ap.add_argument("-o", dest="overlay", required=True)
    args = ap.parse_args()
    if os.path.lexists(args.overlay):
        sys.exit(f"qmp-fail-writes: {args.overlay} is there already")

    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(10)
    s.connect(args.sock)
    lines = s.makefile("rb")
    lines.readline()  # the greeting

    def command(name, arguments=None):
        message = {"execute": name}
        if arguments:
            message["arguments"] = arguments
        s.sendall(json.dumps(message).encode() + b"\n")
        while True:
            line = lines.readline()
            if not line:
                sys.exit(f"qmp-fail-writes: the monitor closed before it answered {name}")
            got = json.loads(line)
            if "error" in got:
                sys.exit(f"qmp-fail-writes: {name}: {got['error']['desc']}")
            if "return" in got:
                return got["return"]

    command("qmp_capabilities")
    drives = {d["device"]: d for d in command("query-block")}
    image = drives.get(args.drive, {}).get("inserted", {}).get("image")
    if not image:
        sys.exit(f"qmp-fail-writes: the machine has no drive {args.drive}")
    subprocess.run(["qemu-img", "create", "-q", "-f", "qcow2", args.overlay, str(image["virtual-size"])],
                   check=True)
    command("blockdev-add", {
        "driver": "qcow2",
        "node-name": "failing",
        "backing": None,
        "file": {
            "driver": "blkdebug",
            "image": {"driver": "file", "filename": os.path.abspath(args.overlay)},
            "inject-error": [{"event": "none", "iotype": kind, "errno": 5} for kind in ("write", "flush")],
        },
    })
    command("blockdev-snapshot", {"node": args.drive, "overlay": "failing"})
    print(f"every write to {args.drive} fails now")


if __name__ == "__main__":
    main()
