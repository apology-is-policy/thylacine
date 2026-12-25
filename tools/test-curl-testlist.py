#!/usr/bin/env python3
"""tools/test-curl-testlist.py -- curl-testlist.py reads curl's test descriptions
as its Perl harness does, and refuses what it does not know. build.sh runs this
before it uses the tool.
"""
import hashlib
import json
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
SERVERS = "".join(f"    $$thing =~ s/${{prefix}}{n}/x/g;\n" for n in ("HOSTIP", "LOGDIR", "TESTNUMBER", "CERTDIR", "SRCDIR"))
CONFIG = """  --features)
    for feature in alt-svc AsynchDNS ''; do
  --protocols)
    for protocol in FILE HTTP HTTPS; do
"""
INFO = b"\0cookies: ON\0DoH: OFF\0wakeup: ON\0"


def desc(keyword="unittest", client="", verify="", features=""):
    return (f"<testcase>\n<info>\n<keywords>\n{keyword}\n</keywords>\n</info>\n<client>\n<features>\n{features}\n</features>\n"
            f"<name>\nx\n</name>\n{client}</client>\n<verify>\n{verify}</verify>\n</testcase>\n")


def part(tag, body, attr=""):
    return f"<{tag}{attr}>\n{body}\n</{tag}>\n"


GOOD = {
    1: desc(),
    2: desc("libtest", part("command", "http://%HOSTIP:%NOLISTENPORT/%TESTNUMBER a%SPb"), part("errorcode", "7") + part("limits", "Allocations: 3")),
    3: desc("tunittest", part("setenv", "A=b=c\nLC_ALL=C"), part("stdout", "one%TABtwo\n%repeat[3 x a%62]%", ' mode="text"')),
    4: desc("unittest", part("file", "in", ' name="%LOGDIR/f%TESTNUMBER"') + part("command", "%LOGDIR/f%TESTNUMBER"),
            part("file", "out", ' name="%LOGDIR/g%TESTNUMBER" nonewline="yes"')),
    5: desc("libtest", part("tool", "lib2")),
    6: desc("libtest", verify=part("file", "%if http\nyes\n%else\nno\n%endif\n%if ftp\nbad\n%endif", ' name="%LOGDIR/stdout%TESTNUMBER"')),
    7: desc("unittest", part("command", "%CERTDIR/certs/c.pem"), part("stderr", "e")),
    8: desc("libtest", part("server", "none")),
    9: desc("libtest", part("server", "http")),                         # needs a server
    10: desc("curl", part("command", "--version")),                     # the tool's own command line
    11: desc("unittest", part("command", "%SRCDIR/t.pl", ' type="perl"')),
    12: desc("unittest", features="Debug\nhttp"),                       # MISSING
    13: desc("unittest", features="!win32\n!torture\nwakeup\nAsynchDNS\nthreaded-resolver"),
    14: desc(),                                                         # DISABLED
    15: desc("libtest", features="!cookies"),                           # for a build without
    16: desc(),                                                         # DISABLED, but not here
}
# (what is wrong, the test's description, words of the refusal)
BAD = [
    ("a part nobody knows", desc(verify=part("protocol", "GET /")), "is not a part"),
    ("a second input file", desc(client=part("file1", "x", ' name="%LOGDIR/a"')), "is not a part"),
    ("a file outside the log directory", desc(client=part("file", "x", ' name="/etc/a"')), "not in its log directory"),
    ("a substitution of the harness", desc(client=part("command", "%SRCDIR/x")), "is not a substitution"),
    ("a port of a server", desc(client=part("command", "http://%HOSTIP:%HTTPPORT/")), "is not a substitution"),
    ("an encoder", desc(verify=part("stdout", "%b64[x]b64%")), "is not a substitution"),
    ("a feature nobody knows", desc(features="quic"), "neither in this build nor in MISSING"),
    ("a feature switched off", desc(features="DoH"), "switched off"),
    ("a quoted command", desc(client=part("command", '"a b"')), "not plain words"),
    ("two exit codes", desc(verify=part("errorcode", "1,2")), "is not one number"),
    ("an output with CRLF", desc(verify=part("stdout", "a", ' crlf="yes"')), "has an attribute"),
    ("a command option", desc(client=part("command", "a", ' option="no-q"')), "has an attribute"),
    ("a variable taken away", desc(client=part("setenv", "A")), "takes a variable away"),
    ("a fourth program", desc("libtest", part("tool", "cli_x")), "none of the three programs"),
]


def main():
    n = bad = 0

    def case(what, ok, got=""):
        nonlocal n, bad
        n += 1
        if not ok:
            bad += 1
            print(f"FAIL {what}: {str(got)[:400]}")

    with tempfile.TemporaryDirectory() as d:
        def run(tests, info=INFO, config=CONFIG, servers=SERVERS, hollow=""):
            r = tempfile.mkdtemp(dir=d)
            for p in ("src/tests/data", "build/src"):
                os.makedirs(f"{r}/{p}")
            for num, text in tests.items():
                open(f"{r}/src/tests/data/test{num}", "w").write(text)
            open(f"{r}/src/tests/data/DISABLED", "w").write("# why\n14\n%if ftp\n16\n%endif\n")
            open(f"{r}/src/tests/servers.pm", "w").write(servers)
            os.makedirs(f"{r}/src/tests/unit")
            open(f"{r}/src/tests/unit/unit17.c", "w").write("#if 0\n")
            open(f"{r}/hollow", "w").write("# why\n" + hollow)
            open(f"{r}/build/curl-config", "w").write(config)
            open(f"{r}/build/src/curlinfo", "wb").write(info)
            p = subprocess.run([sys.executable, f"{HERE}/curl-testlist.py", "--src", f"{r}/src", "--build", f"{r}/build",
                                "--device", "/dev", "--out", f"{r}/out", "--hollow", f"{r}/hollow"], capture_output=True, text=True)
            return p, r

        p, r = run(GOOD)
        case("a good suite", p.returncode == 0, p.stderr)
        got = {t["name"]: t for t in json.load(open(f"{r}/out"))["tests"]} if p.returncode == 0 else {}
        b = f"{r}/build"
        case("which tests", list(got) == ["1-unit1", "2-lib2", "3-tool3", "4-unit4", "5-lib2", "6-lib6", "7-unit7", "8-lib8",
                                          "13-unit13", "16-unit16"], list(got))
        for left in ("12-unit12: Debug", "14-unit14: DISABLED", "15-lib15: !cookies", "10 tests, 3 left out, 1 that need"):
            case(f"it says {left}", left in p.stdout, p.stdout)

        def steps(name):
            return got.get(name, {}).get("steps", [{}] * 4)[1:]

        def text(path):
            return open(path, "rb").read() if os.path.exists(path) else None
        run_, in_ = f"{b}/run", f"{b}/tests/in"
        case("no command is a dash", steps("1-unit1") == [{"argv": [f"{b}/tests/unit/units", "unit1", "-"]}], steps("1-unit1"))
        case("a command and its status", steps("2-lib2") ==
             [{"argv": [f"{b}/tests/libtest/libtests", "lib2", "http://127.0.0.1:47/2", "a", "b"], "status": 7}], steps("2-lib2"))
        case("the environment", {k: got.get("3-tool3", {}).get("env", {}).get(k) for k in ("A", "LC_ALL", "COLUMNS", "CURL_TESTNUM", "HOME")} ==
             {"A": "b=c", "LC_ALL": "C", "COLUMNS": "79", "CURL_TESTNUM": "3", "HOME": f"{run_}/3"}, got.get("3-tool3"))
        case("an output compared", steps("3-tool3") == [{"argv": [f"{b}/tests/tunit/tunits", "tool3", "-"], "stdout": f"{run_}/3/log/stdout3"},
             {"builtin": "cmp", "argv": [f"{run_}/3/log/stdout3", f"{in_}/3/stdout.want"]}], steps("3-tool3"))
        case("what it is compared with", text(f"{in_}/3/stdout.want") == b"one\ttwo\nababab\n", text(f"{in_}/3/stdout.want"))
        case("an input file", text(f"{in_}/4/file") == b"in\n" and
             steps("4-unit4")[0] == {"builtin": "copy", "argv": [f"{in_}/4/file", f"{run_}/4/log/f4"]}, steps("4-unit4"))
        case("a file it writes", steps("4-unit4")[-1] == {"builtin": "cmp", "argv": [f"{run_}/4/log/g4", f"{in_}/4/file.want"]}
             and text(f"{in_}/4/file.want") == b"out", steps("4-unit4"))
        case("nothing is made where the tests run", not os.path.exists(run_), run_)
        case("what is staged", got.get("4-unit4", {}).get("stage") == [f"{in_}/4/file", f"{in_}/4/file.want"], got.get("4-unit4"))
        case("a test that names its tool", steps("5-lib2")[0].get("argv", [""] * 2)[1] == "lib2", steps("5-lib2"))
        case("the harness's own copy of stdout", steps("6-lib6")[0].get("stdout") == f"{run_}/6/log/stdout6"
             and text(f"{in_}/6/file.want") == b"yes\n", steps("6-lib6"))
        case("a certificate", steps("7-unit7")[0].get("argv", [""])[-1] == f"{b}/tests/certs/c.pem"
             and steps("7-unit7")[0].get("stderr") == f"{run_}/7/log/stderr7", steps("7-unit7"))
        for what, text_, words in BAD:
            p, _ = run({1: desc(), 2: text_})
            case(what, p.returncode == 1 and words in p.stderr, p.stderr or p.stdout)
        for what, words, kw in (
                ("a build that has what MISSING names", "MISSING names what", {"config": CONFIG.replace("FILE", "FILE FTP")}),
                ("a config script that changed", "names no feature", {"config": CONFIG.replace("for feature", "for f")}),
                ("a curlinfo that changed", "do not read", {"info": INFO.replace(b": ON", b" = ON")}),
                ("a harness that changed", "does not name its substitutions", {"servers": ""})):
            p, _ = run({1: desc()}, **kw)
            case(what, p.returncode == 1 and words in p.stderr, p.stderr or p.stdout)
        empty = f"17 {hashlib.sha256(b'#if 0' + bytes([10])).hexdigest()} for others\n"
        p, r = run({1: desc(), 17: desc()}, hollow=empty)
        case("one that checks nothing is left out", p.returncode == 0 and "17-unit17: checks nothing in this build (for others)" in p.stdout
             and [t["name"] for t in json.load(open(f"{r}/out"))["tests"]] == ["1-unit1"], p.stderr or p.stdout)
        p, _ = run({1: desc(), 17: desc()}, hollow=empty.replace("17 ", "17 0", 1))
        case("its source has changed", p.returncode == 1 and "read it again" in p.stderr, p.stderr or p.stdout)
        p, _ = run({1: desc()}, hollow=empty)
        case("it is not there any more", p.returncode == 1 and "but not listed: [17]" in p.stderr, p.stderr or p.stdout)
        p, _ = run({10: GOOD[10]})
        case("no tests at all", p.returncode == 1 and "no tests" in p.stderr, p.stderr)
    print(f"test-curl-testlist: {n - bad}/{n} cases")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
