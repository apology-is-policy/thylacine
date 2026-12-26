#!/usr/bin/env python3
"""tools/qmp-pause.py -- stop the machine for a while and let it go on.

The CPUs and their counter stand still, and the clock chip runs on with the host's time, as when
the computer under a virtual machine sleeps. Prints `stood still SECONDS` when it runs again.

usage: qmp-pause.py -s SOCK SECONDS
"""

import argparse
import json
import socket
import sys
import time


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-s", dest="sock", required=True)
    ap.add_argument("seconds", type=float)
    args = ap.parse_args()

    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(10)
    s.connect(args.sock)
    lines = s.makefile("rb")

    def answer(name):
        while True:
            line = lines.readline()
            if not line:
                sys.exit(f"qmp-pause: the monitor closed before it answered {name}")
            got = json.loads(line)
            if "error" in got:
                sys.exit(f"qmp-pause: {name}: {got['error']['desc']}")
            if "return" in got:
                return got["return"]

    def command(name):
        s.sendall(json.dumps({"execute": name}).encode() + b"\n")
        return answer(name)

    lines.readline()  # the greeting
    command("qmp_capabilities")
    command("stop")
    begun = time.monotonic()
    try:
        state = command("query-status")["status"]
        time.sleep(args.seconds)
    finally:
        command("cont")
    if state != "paused":
        sys.exit(f"qmp-pause: the machine did not stop, it was {state}")
    print(f"stood still {time.monotonic() - begun:.0f}", flush=True)


if __name__ == "__main__":
    main()
