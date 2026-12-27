#!/usr/bin/env python3
"""Runs macrunner/updates/kept-disk-test.sh: the disks that versions of the Mac app
leave behind, and tools/interactive/ls-kept-disk.exp on a stand-in for the machine.

The scenario itself needs a disk of an older version and a guest, so it runs only
before a release. This finds what a change of it, of the scenarios' library or of
kept-disk.sh breaks, in seconds and without either.
"""
import argparse
import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
TEST = ROOT / "macrunner/updates/kept-disk-test.sh"


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--logs", required=True, type=pathlib.Path,
                    help="a new directory for what the test writes")
    logs = ap.parse_args().logs.absolute()
    if sys.platform != "darwin":
        print("NOT RUN: it needs a Mac (clones, and files of 64 GB with holes)")
        return 3
    logs.parent.mkdir(parents=True, exist_ok=True)
    run = subprocess.run([str(TEST), str(logs)], text=True,
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    print(run.stdout, end="")
    good = sum(line.startswith("ok ") for line in run.stdout.splitlines())
    bad = [line for line in run.stdout.splitlines() if line.startswith("FAIL")]
    if run.returncode != 0 or bad or good == 0:
        print(f"FAIL: rc {run.returncode}, {good} ok, {len(bad)} failed")
        return 1
    print(f"PASS: {good} checks")
    return 0


if __name__ == "__main__":
    sys.exit(main())
