#!/usr/bin/env python3
"""tools/test-libtests-manifest.py -- the manifest tool's interpreter rule.

libtests-manifest.py refuses a library test the device cannot run because its
program is a script for an interpreter the device lacks. A test it misses runs
on the device and fails there; one it wrongly flags is refused at the bake. The
cases below hold both directions: every interpreted spelling, and the programs
beside them that are not. build.sh runs this before it uses the tool.
"""
import importlib.util
import os
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("manifest", os.path.join(HERE, "libtests-manifest.py"))
manifest = importlib.util.module_from_spec(spec)
spec.loader.exec_module(manifest)

# (first bytes of the program, interpreted?)
FILES = [
    (b"#!/usr/bin/python3\n", True),
    (b"#!/usr/bin/python3.12 -u\n", True),
    (b"#! /usr/bin/env python3\n", True),
    (b"#!/usr/bin/env python\n", True),
    (b"#!/usr/bin/env -S python3 -u\n", True),
    (b"#!/usr/bin/env -Spython3\n", True),
    (b"#!/usr/bin/env -iS python3\n", True),
    (b"#!/usr/bin/env --split-string=python3 -u\n", True),
    (b"#!/usr/bin/env -u PYTHONPATH python3\n", True),
    (b"#!/usr/bin/env --unset PYTHONPATH python3\n", True),
    (b"#!/usr/bin/env -C /tmp python3\n", True),
    (b"#!/usr/bin/env -i LC_ALL=C python3\n", True),
    (b"#!/usr/bin/env - python3\n", True),
    (b"#!/usr/bin/env -- python3\n", True),
    (b"#!/usr/bin/env -S-i python3\n", True),
    (b"#!/usr/bin/env -SPYTHONPATH=. python3\n", True),
    (b"#!/usr/bin/env --split-string=-i python3\n", True),
    (b"#!/usr/bin/env -S 'python3' -u\n", True),
    (b'#!/usr/bin/env -S "python3" -u\n', True),
    (b"#!/usr/bin/env -a foo python3\n", True),
    (b"#!/usr/bin/env --argv0 foo python3\n", True),
    (b"#!/usr/bin/env -S -a foo python3\n", True),
    (b"#!/usr/bin/env --argv0=foo python3\n", True),
    (b"#!/bin/sh\n", False),
    (b"#!/usr/bin/env sh\n", False),
    (b"#!/usr/bin/env -S sh -e\n", False),
    (b"#!/usr/bin/env -u python3 sh\n", False),
    (b"#!/usr/bin/env PYTHON=python3 sh\n", False),
    (b"#!/usr/bin/env -a python3 sh\n", False),
    (b"#!/usr/bin/env -S -a python3 sh\n", False),
    (b"#!/usr/bin/env -S 'sh' -e\n", False),
    (b"#!/usr/bin/env\n", False),
    (b"\x7fELF\x02\x01\x01\x00", False),
    (b"python3\n", False),
]

# (program name, interpreted?) -- judged by the name alone.
NAMES = [
    ("run_tests.py", True),
    ("python3", True),
    ("/usr/bin/python3.12", True),
    ("test-python", False),
    ("pythonic", False),
]


def steps_cases():
    """--steps: what a good list becomes, and what is refused. Returns (cases, failures)."""
    import copy
    import json
    import subprocess
    n = bad = 0
    with tempfile.TemporaryDirectory() as d:
        d = os.path.realpath(d)
        for f in ("build/test/prog", "src/test/a.cnf", "src/data/in", "src/certs/ca.pem"):
            os.makedirs(os.path.dirname(f"{d}/{f}"), exist_ok=True)
            open(f"{d}/{f}", "w").write(f)
        run = f"{d}/build/runs/a"
        good = [{"name": "a.1", "cwd": run, "depends": [], "stage": [f"{d}/src/data"],
                 "env": {"CONF": f"{d}/src/test/a.cnf", "NONE": "/dev/null", "EMPTY": "", "INC": f"{d}/build/test"},
                 "steps": [{"argv": [f"{d}/src/data/in", f"{run}/in"], "builtin": "copy"},
                           {"argv": ["../../test/prog", f"{d}/src/data", "in"], "status": "ok", "stdout": f"{run}/out"},
                           {"argv": [f"{run}/out", f"{d}/src/data/in"], "builtin": "cmp"}]},
                {"name": "a.2", "cwd": run, "depends": ["a.1"], "stage": [], "env": {},
                 "steps": [{"argv": [f"{d}/build/test/prog"], "status": "fails", "stderr": f"{run}/err"},
                           {"argv": [f"{d}/build/test/prog"], "status": 7}]},
                {"name": "a.3", "cwd": run, "depends": ["a.2"], "stage": [], "env": {},
                 "steps": [{"argv": ["../../test/prog"], "status": "any"}]}]

        def tool(tests, *extra):
            json.dump({"tests": tests}, open(f"{d}/steps.json", "w"))
            p = subprocess.run([sys.executable, os.path.join(HERE, "libtests-manifest.py"), "--steps", f"{d}/steps.json",
                                "--lib", "x", "--map", f"{d}/build=/dev-b", "--map", f"{d}/src=/dev-s", "--logs", "/logs",
                                "--out", f"{d}/man", "--stage", f"{d}/stage", *extra], capture_output=True, text=True)
            return p.returncode, p.stderr.strip()

        def case(what, ok, got):
            nonlocal n, bad
            n += 1
            if not ok:
                bad += 1
                print(f"FAIL --steps, {what}: {str(got)[:300]}")

        def refused(what, words, change, *extra):
            tests = copy.deepcopy(good)
            change(tests)
            rc, err = tool(tests, *extra)
            case(what, rc == 1 and words in err, (rc, err))

        rc, err = tool(good)
        man = open(f"{d}/man").read() if rc == 0 else ""
        want = """test a.1
cwd /dev-b/runs/a
env CONF=/dev-s/test/a.cnf
env EMPTY=
env NONE=/dev/null
env INC=/dev-b/test
step
builtin copy
arg /dev-s/data/in
arg /dev-b/runs/a/in
step
arg ../../test/prog
arg /dev-s/data
arg in
stdout /dev-b/runs/a/out
step
builtin cmp
arg /dev-b/runs/a/out
arg /dev-s/data/in
end
test a.2
cwd /dev-b/runs/a
step
arg /dev-b/test/prog
stderr /dev-b/runs/a/err
status fails
step
arg /dev-b/test/prog
status 7
end
test a.3
cwd /dev-b/runs/a
step
arg ../../test/prog
status any
end
"""
        case("a good list", rc == 0 and man.endswith("logs /logs\n" + want), err or man)
        stage = open(f"{d}/stage").read().split("\n") if rc == 0 else []
        case("its files", stage == [f"exe {d}/build/test/prog /dev-b/test/prog", f"tree {d}/src/data /dev-s/data",
                                    f"file {d}/src/data/in /dev-s/data/in", f"file {d}/src/test/a.cnf /dev-s/test/a.cnf", ""], stage)
        rc, err = tool(good, "--not-run", "a.2=no reason but this one")
        man = open(f"{d}/man").read() if rc == 0 else ""
        case("one left out", rc == 0 and "count 2\n" in man and "# not run, compiled: a.2 -- no reason but this one\n" in man, err or man)
        os.symlink("prog", f"{d}/build/test/other")
        os.symlink(f"{d}/build/test/prog", f"{d}/outside")
        linked = [dict(good[1], depends=[]), dict(good[1], name="a.5", depends=[], steps=[{"argv": ["../../test/other"], "status": "ok"}]),
                  dict(good[1], name="a.6", depends=[], steps=[{"argv": [f"{d}/build/test/other"], "status": "ok"}])]
        rc, err = tool(linked)
        man, stage = open(f"{d}/man").read(), open(f"{d}/stage").read().split("\n")[:-1]
        case("a program under two names", rc == 0 and stage == ["link prog /dev-b/test/other", f"exe {d}/build/test/prog /dev-b/test/prog"]
             and "arg ../../test/other\n" in man and "arg /dev-b/test/other\n" in man, err or (stage, man))
        refused("a link outside every map to a program inside", "outside every --map",
                lambda t: t[1]["steps"][0].update(argv=[f"{d}/outside"]))
        refused("a name to leave out that is no test", "no such test", lambda t: None, "--not-run", "a.9=gone")
        refused("a key nobody knows", "its keys are", lambda t: t[0].update(timeout=3))
        refused("a key left out", "its keys are", lambda t: t[0].pop("stage"))
        refused("a step's key nobody knows", "a step is", lambda t: t[1]["steps"][0].update(limit="x"))
        refused("a status nobody knows", "a step is", lambda t: t[1]["steps"][0].update(status="maybe"))
        for status in (0, 1, 256, True, "7"):
            refused(f"the status {status!r}", "a step is", lambda t: t[1]["steps"][0].update(status=status))
        refused("a directory to stage that is absent", "is absent", lambda t: t[0]["stage"].append(f"{d}/src/gone"))
        refused("a directory to stage outside every map", "outside every --map", lambda t: t[0]["stage"].append("/usr"))
        refused("a directory argument nobody stages", "is a directory that", lambda t: t[1]["steps"][0]["argv"].append(f"{d}/src/certs"))
        refused("a relative one", "is a directory that", lambda t: t[1]["steps"][0]["argv"].append("../../../src/certs"))
        refused("a variable outside every map", "outside every --map", lambda t: t[1]["env"].update(X="/usr/bin/env"))
        refused("a directory a variable names outside every map", "outside every --map", lambda t: t[1]["env"].update(X="/usr"))
        refused("no tests", "lists no tests", lambda t: t.clear())
        refused("--skip", "for a meson list", lambda t: None, "--skip", "a.1")
        refused("two lists", "give one of", lambda t: None, "--json", "x")
    return n, bad


def main():
    cases, bad = steps_cases()
    with tempfile.TemporaryDirectory() as d:
        for i, (head, want) in enumerate(FILES):
            prog = os.path.join(d, f"t{i}")
            with open(prog, "wb") as f:
                f.write(head)
            got = manifest.interpreted([prog])
            if got != want:
                print(f"FAIL {head!r}: interpreted={got}, want {want}")
                bad += 1
        absent = os.path.join(d, "absent")
        if manifest.interpreted([absent]):
            print("FAIL an absent program reads as interpreted")
            bad += 1
    for name, want in NAMES:
        got = manifest.interpreted([os.path.join(HERE, "absent", name)])
        if got != want:
            print(f"FAIL name {name!r}: interpreted={got}, want {want}")
            bad += 1
    total = len(FILES) + len(NAMES) + 1 + cases
    print(f"test-libtests-manifest: {total - bad}/{total} cases")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
