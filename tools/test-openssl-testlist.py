#!/usr/bin/env python3
"""tools/test-openssl-testlist.py -- tools/openssl-testlist.py on a small made-up suite."""
import copy
import hashlib
import json
import os
import subprocess
import sys
import tempfile

TOOL = os.path.join(os.path.dirname(os.path.abspath(__file__)), "openssl-testlist.py")
PIN = "3.5.10:" + "a" * 64
OPTS = "linux-aarch64 no-shared"
fails = []


def sha(b):
    return hashlib.sha256(b).hexdigest()


def put(path, data=b""):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    open(path, "wb").write(data)


class Suite:
    """A source tree, a build tree and the log exec would have written."""

    def __init__(self, top):
        self.top, self.src, self.build = top, f"{top}/src", f"{top}/build"
        self.rec, self.log = f"{top}/rec", f"{top}/test.log"
        put(f"{self.src}/test/default.cnf", b"default\n")
        put(f"{self.src}/test/ssl-tests/01-x.cnf", b"generated\n")
        put(f"{self.src}/test/recipes/04-test_conf_data/in.cnf", b"in\n")
        put(f"{self.src}/test/recipes/04-test_conf_data/out.txt", b"dumped\n")
        put(f"{self.src}/test/recipes/99-zz_data/out.txt", b"dumped\n")
        put(f"{self.src}/test/a-copy.txt", b"dumped\n")
        put(f"{self.src}/test/certs/ca.pem", b"ca\n")
        put(f"{self.src}/test/testrsa.pem", b"key\n")
        for p in ("plain", "confdump", "aborttest", "ssl_test", "ca_internals_test"):
            put(f"{self.build}/test/{p}")
        put(f"{self.build}/apps/openssl")
        self.runs, self.text, self.said = {}, {}, {}
        self.add("01-test_abort", [self.cmd("aborttest", rc=-6)], "is(run(test(['aborttest'])), 0);")
        self.add("02-test_plain", [self.cmd("plain", "../../../src/test/default.cnf", "-n", "3"),
                                   self.cmd("plain", env={"OPENSSL_CONF": "", "MAKELEVEL": "3"}, before={"side": b"side\n"})])
        self.add("04-test_conf", [self.cmd("confdump", "../../../src/test/recipes/04-test_conf_data/in.cnf",
                                           out=("out-1", b"dumped\n"))], "is(compare_text($a, $b), 0);")
        self.add("80-test_ssl_new", [
            self.cmd("ssl_test", "x.cnf.none", before={"x.cnf.none": b"generated\n"}),
            self.cmd("ssl_test", "x.cnf.default", before={"x.cnf.none": b"generated\n",
                                                          "x.cnf.default": b"another\n"})],
            "run(perltest(['g'])); is(cmp_text($a, $b), 0);")
        self.add("80-test_ca_internals", [
            dict(self.cmd("ca_internals_test", "do", "index.txt", before={"index.txt": b"v0\n"},
                          after={"index.txt": b"v1\n"}), out="1000=Expired\n"),
            dict(self.cmd("ca_internals_test", "do", "index.txt", before={"index.txt": b"v1\n"},
                          after={"index.txt": b"v2\n"}), out="1001=Expired\n")],
            "copy($a, $b); run(test(['c']), capture => 1);")
        self.add("66-test_ossl_store", [self.cmd("plain", "-dir", "../../../src/test", "-in", "certs/ca.pem")])
        self.add("70-test_certs", [self.cmd("plain", env={"TEST_CERTS_DIR": "../../../src/test/certs", "CTLOG_FILE": None}),
                                   self.cmd("plain", "../../../src/test/certs")])
        self.add("15-test_app", [self.cmd("plain"), dict(self.cmd("plain"), argv=["../../apps/openssl", "x"])])
        self.said["99-test_none"] = "skipped: needs nothing"

    def blob(self, b):
        put(f"{self.rec}/blobs/{sha(b)}", b)
        return sha(b)

    def cmd(self, prog, *args, rc=0, env=None, before=None, after=None, out=None):
        had = {k: self.blob(v) for k, v in (before or {}).items()}
        left = {k: self.blob(v) for k, v in after.items()} if after is not None else dict(had)
        fd1 = "pipe:[1]"
        if out:
            fd1, left[out[0]] = "{cwd}/" + out[0], self.blob(out[1])
            had[out[0]] = self.blob(b"")    # the shell made it before the program ran
        return {"argv": [f"../../test/{prog}", *args], "cwd": None, "rc": rc, "unset": [],
                "env": {k: v for k, v in {"LANG": "C", "SRCTOP": "../../../src", "CTLOG_FILE": "../../../src/test/default.cnf",
                                          **(env or {})}.items() if v is not None},
                "fd": ["/dev/null", fd1, "pipe:[1]"], "before": had, "after": left}

    def add(self, name, runs, perl="simple_test('x');"):
        cwd = f"{self.build}/test-runs/{name}"
        os.makedirs(cwd, exist_ok=True)
        for r in runs:
            r["cwd"], r["fd"][1] = cwd, r["fd"][1].replace("{cwd}", cwd)
        self.runs[name], self.text[name], self.said[name] = runs, perl, "ok"

    def write(self, result="PASS"):
        for n in self.runs:
            put(f"{self.src}/test/recipes/{n}.t", f"# open( in a comment\n{self.text[n]}\n".encode())
            put(f"{self.rec}/{n}.jsonl", "".join(json.dumps(r) + "\n" for r in self.runs[n]).encode())
        put(self.log, "".join(f"{n} .... {s}\n" for n, s in sorted(self.said.items())).encode()
            + f"Result: {result}\n".encode())

    def condense(self):
        return tool("condense", "--rec", self.rec, "--log", self.log, "--src", self.src, "--build",
                    self.build, "--pin", PIN, "--options", OPTS, "--out", f"{self.top}/out")

    def steps(self, pin=PIN, opts=OPTS):
        r = tool("steps", "--recording", f"{self.top}/out", "--src", self.src, "--build",
                 f"{self.top}/dbuild", "--pin", pin, "--options", opts, "--out", f"{self.top}/steps.json")
        return r


def tool(*args):
    p = subprocess.run([sys.executable, "-I", TOOL, *args], capture_output=True, text=True)
    return p.returncode, (p.stdout + p.stderr).strip()


def check(what, ok, got=""):
    if not ok:
        fails.append(what)
        print(f"FAIL {what}: {str(got)[:400]}")


def refused(what, change, words, result="PASS"):
    """A suite with one thing changed is refused, and for that thing."""
    with tempfile.TemporaryDirectory() as t:
        s = Suite(os.path.realpath(t))
        change(s)
        s.write(result)
        rc, out = s.condense()
        check(what, rc == 1 and words in out, (rc, out))


with tempfile.TemporaryDirectory() as t:
    s = Suite(os.path.realpath(t))
    s.write()
    rc, out = s.condense()
    check("the good suite condenses", rc == 0 and "7 recipes, 11 commands" in out, out)
    if rc == 0:
        doc = json.load(open(f"{s.top}/out/recording.json"))
        rec = {r["name"]: r["runs"] for r in doc["recipes"]}
        check("no host path is left", s.top not in open(f"{s.top}/out/recording.json").read())
        check("a recipe with the app is left out by name", doc["left_out"]["the openssl app"] == ["15-test_app"], doc["left_out"])
        check("a skipped recipe is left out with its reason",
              doc["left_out"]["no program"] == ["99-test_none: skipped: needs nothing"], doc["left_out"])
        check("an argument's path is named", rec["02-test_plain"][0]["argv"] == ["{B}/test/plain", "{S}/test/default.cnf", "-n", "3"], rec["02-test_plain"])
        check("what every command is given is said once", doc["env"] == {"CTLOG_FILE": "{S}/test/default.cnf"} and "env" not in rec["02-test_plain"][0], doc["env"])
        check("an empty value is kept, the harness's own is not", rec["02-test_plain"][1]["env"] == {"OPENSSL_CONF": ""}, rec["02-test_plain"][1])
        check("a made file the command does not name is kept too", list(rec["02-test_plain"][1]["makes"]) == ["side"], rec["02-test_plain"][1])
        rc, out = s.steps()
        check("its steps are written", rc == 0, out)
        st = {x["name"]: x for x in json.load(open(f"{s.top}/steps.json"))["tests"]}
        D, B, S = f"{s.top}/out/data", f"{s.top}/dbuild", s.src
        R = f"{B}/test-runs"
        check("a program that must fail", st["01-test_abort.1"]["steps"] == [{"argv": ["../../test/aborttest"], "status": "fails"}], st["01-test_abort.1"])
        check("a compared output", st["04-test_conf.1"]["steps"][1:] == [{"argv": [f"{R}/04-test_conf/muster-stdout-1", f"{S}/test/recipes/04-test_conf_data/out.txt"], "builtin": "cmp"}], st["04-test_conf.1"])
        check("its own output file is no input", "makes" not in rec["04-test_conf"][0], rec["04-test_conf"][0])
        check("the compared output is the program's stdout", st["04-test_conf.1"]["steps"][0]["stdout"] == f"{R}/04-test_conf/muster-stdout-1")
        check("a made file the source tree has", st["80-test_ssl_new.1"]["steps"][0] == {"argv": [f"{S}/test/ssl-tests/01-x.cnf", f"{R}/80-test_ssl_new/x.cnf.none"], "builtin": "copy"}, st["80-test_ssl_new.1"])
        two = st["80-test_ssl_new.2"]["steps"]
        check("a made file only the recording has", len(two) == 2 and two[0]["argv"][0].startswith(D) and open(two[0]["argv"][0], "rb").read() == b"another\n", two)
        ca = st["80-test_ca_internals.2"]
        check("a file the last command left is not made again", [x.get("builtin") for x in ca["steps"]] == [None, "cmp"], ca)
        check("a judged output is compared with the recorded one", open(ca["steps"][1]["argv"][1]).read() == "1001=Expired\n")
        check("a recipe's own data is staged whole", st["04-test_conf.1"]["stage"] == [f"{S}/test/recipes/04-test_conf_data"], st["04-test_conf.1"]["stage"])
        check("a recipe without data stages nothing", st["02-test_plain.1"]["stage"] == [])
        check("a variable a command has not", st["70-test_certs.1"]["env"] == {"TEST_CERTS_DIR": f"{S}/test/certs"}, st["70-test_certs.1"]["env"])
        check("a variable every command has", st["70-test_certs.2"]["env"] == {"CTLOG_FILE": f"{S}/test/default.cnf"}, st["70-test_certs.2"]["env"])
        check("a directory a variable names is staged", st["70-test_certs.1"]["stage"] == [f"{S}/test/certs"], st["70-test_certs.1"]["stage"])
        check("a directory an argument names is staged", st["70-test_certs.2"]["stage"] == [f"{S}/test/certs"])
        check("all of test/ is not, where the files are known", st["66-test_ossl_store.1"]["stage"] == [f"{S}/test/certs/sm2-root.crt", f"{S}/test/testrsa.pem"], st["66-test_ossl_store.1"]["stage"])
        put(f"{s.top}/wide/recording.json", open(f"{s.top}/out/recording.json").read().replace("66-test_ossl_store", "67-test_new").encode())
        put(f"{s.top}/wide/data/x")
        rc, out = tool("steps", "--recording", f"{s.top}/wide", "--src", s.src, "--build", B, "--pin", PIN, "--options", OPTS, "--out", f"{s.top}/w.json")
        check("a name joined to a directory is left alone", rec["66-test_ossl_store"][0]["argv"][3:] == ["-in", "certs/ca.pem"], rec["66-test_ossl_store"])
        check("another program given all of test/ is refused", rc == 1 and "WIDE" in out, out)
        check("commands of a recipe run in order", ca["depends"] == ["80-test_ca_internals.1"])
        check("another release is refused", s.steps(pin="3.5.11:" + "b" * 64)[0] == 1)
        check("the same release with other bytes is refused", s.steps(pin="3.5.10:" + "b" * 64)[0] == 1)
        rc, out = s.steps(opts=OPTS + " no-dso")
        check("other options are refused", rc == 1 and "no-dso" in out, out)
        rc, out = s.condense()
        check("a second condense into the same place is refused", rc == 1 and "empty directory" in out, out)


def edit(name, k, **kw):
    def f(s):
        s.runs[name][k] = {**copy.deepcopy(s.runs[name][k]), **kw}
    return f


refused("a suite that did not pass", lambda s: None, "did not pass", result="FAIL")
refused("a recipe that did not pass", lambda s: s.said.update({"02-test_plain": "Failed 1/1"}), "02-test_plain did not pass")
refused("a recipe the log does not name", lambda s: s.said.pop("02-test_plain"), "not in")
refused("a variable nobody knows", lambda s: s.runs["02-test_plain"][0]["env"].update(NEW_ONE="1"), "NEW_ONE")
refused("a variable taken away", edit("02-test_plain", 0, unset=["HOME"]), "unset")
refused("an argument outside both trees", edit("02-test_plain", 0, argv=["../../test/plain", "/etc/hosts"]), "/etc/hosts")
refused("a variable outside both trees", lambda s: s.runs["02-test_plain"][0]["env"].update(OPENSSL_CONF="/etc/x"), "/etc/x")
refused("Perl that checks something nobody read", lambda s: s.text.update({"02-test_plain": "is(run(test(['plain'])), 1);"}), "add it to KNOWN")
refused("a compared output that nothing equals", lambda s: s.runs["04-test_conf"][0]["after"].update({"out-1": s.blob(b"else\n")}), "no file of the source tree")
refused("a stdin that is a pipe", lambda s: s.runs["02-test_plain"][0]["fd"].__setitem__(0, "pipe:[7]"), "stdin")
refused("a judged output that was not kept", lambda s: s.runs["80-test_ca_internals"][0].pop("out"), "not recorded")
refused("a file the recipe removed", lambda s: s.runs["80-test_ca_internals"][1].update(before={}), "removed")

print(f"openssl-testlist: {'FAILED ' + str(len(fails)) if fails else 'all checks passed'}")
sys.exit(1 if fails else 0)
