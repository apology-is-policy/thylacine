#!/usr/bin/env python3
"""tools/qmp-powerdown.py -- press the machine's power button, and say why the machine ended.

It presses once and stays on the monitor until QEMU says that it ends or the time is over. The
last line on stdout is QEMU's own word for the end: `ended guest-shutdown` for a guest that
switched the machine off, `ended host-qmp-quit` or `ended host-signal` for one that was ended from
outside, and `still running` with exit status 1 when the time is over. With -n it does not press.

usage: qmp-powerdown.py [-n] -s SOCK [-w SECONDS]
"""

import argparse
import json
import socket
import sys
import time


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-s", dest="sock", required=True)
    ap.add_argument("-w", dest="wait", type=float, default=60.0)
    ap.add_argument("-n", dest="press", action="store_false")
    args = ap.parse_args()

    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(10)
    s.connect(args.sock)
    lines = s.makefile("rb")
    why = None

    def message():
        nonlocal why
        line = lines.readline()
        if not line:
            return None
        got = json.loads(line)
        if got.get("event") == "SHUTDOWN":
            why = got["data"]["reason"]
        return got

    def command(name):
        s.sendall(json.dumps({"execute": name}).encode() + b"\n")
        while True:
            got = message()
            if got is None:
                sys.exit(f"qmp-powerdown: the monitor closed before it answered {name}")
            if "error" in got:
                sys.exit(f"qmp-powerdown: {name}: {got['error']['desc']}")
            if "return" in got:
                return

    message()  # the greeting
    command("qmp_capabilities")
    if args.press:
        command("system_powerdown")
        print("pressed", flush=True)
    end = time.monotonic() + args.wait
    try:
        while time.monotonic() < end:
            s.settimeout(max(0.1, end - time.monotonic()))
            if message() is None:
                print(f"ended {why or 'without a word'}", flush=True)
                return 0
    except TimeoutError:
        pass
    print("still running", flush=True)
    return 1


if __name__ == "__main__":
    sys.exit(main())
