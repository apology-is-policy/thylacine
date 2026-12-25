#!/usr/bin/env python3
"""tools/curl-testlist.py -- curl's compiled test programs as a step list.

curl's suite is tests/runtests.pl, a Perl program that reads one description a
test (tests/data/testN) and serves it from Perl, Python and C servers. Three of
its programs are compiled tests: tests/unit/units, tests/tunit/tunits and
tests/libtest/libtests. This lists every test that runs one of them and names
no server, by the harness's own rules (runner.pm singletest_run, runtests.pl
singletest_check), for tools/libtests-manifest.py's --steps. Not listed: a test
that needs a server (the Perl harness runs those), and the command lines of the
curl tool, which is not what the browser links.

  curl-testlist.py --src TREE --build DIR --device DIR --out F

--device is where DIR sits on the device: a file:// URL holds the path. What a
test reads or is compared with is written under DIR/tests/in, and staged. A test
runs in DIR/run/N, which is never staged: whoever runs the tests owns what they
make, and the staged tree is not theirs.

A test the harness would leave out for a feature this build has not is left out
here too, but MISSING must hold each such feature: an option that switches one
off is refused, not a shorter list. Whatever a description holds that this does
not know is refused as well. HOLLOW names the tests that upstream's own #if leaves
without a check in this build; the harness would count them as passed.
"""
import argparse
import hashlib
import json
import os
import re
import sys

PROGRAMS = {"unit": "tests/unit/units", "tool": "tests/tunit/tunits", "lib": "tests/libtest/libtests"}
KEYWORDS = {"unittest": "unit", "libtest": "lib", "tunittest": "tool"}
SOURCE = {"unit": "tests/unit/unit", "tool": "tests/tunit/tool", "lib": "tests/libtest/lib"}
# The features and protocols this build is without, and why.
MISSING = {
    "Debug": "a build that lets the environment change what the library does",
    "TrackMemory": "comes with Debug",
    "asyn-rr": "needs c-ares",
    "http/2": "needs nghttp2",
    "h2c": "needs nghttp2",
    "SSLS-EXPORT": "upstream calls it experimental",
    "rustls": "the TLS library is OpenSSL",
    "Schannel": "the TLS library is OpenSSL",
    "win32": "another system",
}
MISSING.update((p, "WebKit asks for file, http and https") for p in
               ("dict", "ftp", "imap", "mqtt", "pop3", "smtp", "ws", "sftp"))
# `limits` is judged only with TrackMemory, `valgrind` only under it; `reply` and
# its data are what a server would send, and none is asked.
PARTS = {"features", "name", "command", "file", "got", "setenv", "server", "tool",
         "stdout", "stderr", "errorcode", "limits", "valgrind", "reply", "data"}
HARNESS_ENV = {"COLUMNS": "79"}


def die(msg):
    print(f"curl-testlist: {msg}", file=sys.stderr)
    sys.exit(1)


def features(build):
    """Name -> on. runtests.pl asks the tool and src/curlinfo; what the first
    prints curl-config has as well, and what the second prints it holds whole."""
    on = {"unittest": True, "OpenSSL": True}
    for name, state in re.findall(rb"\0([A-Za-z0-9-]+): (ON|OFF)\0",
                                  open(f"{build}/src/curlinfo", "rb").read().replace(b"\0", b"\0\0")):
        on[name.decode()] = state == b"ON"
    config = open(f"{build}/curl-config").read()
    for word, lower in (("feature", False), ("protocol", True)):
        m = re.search(rf"for {word} in ([^;]*); do", config)
        if not m:
            die(f"curl-config names no {word}")
        for name in m[1].replace("''", "").split():
            on[name.lower() if lower else name] = True
    if "cookies" not in on or "https" not in on:
        die("curlinfo or curl-config do not read as they did")
    on["threaded-resolver"] = on.get("AsynchDNS", False)
    return on


def shown(text, on):
    """The lines the harness keeps of `text`: its %if, %else and %endif taken."""
    kept, show = [], [True]
    for line in text.split("\n"):
        m = re.match(r" *%(if|else|endif)\b *(!?)([A-Za-z0-9_-]*)", line)
        if not m:
            if show[-1]:
                kept.append(line)
        elif m[1] == "if":
            yes = on.get(m[3], False) != bool(m[2])
            show += [show[-1] and not yes, show[-1] and yes]
        elif m[1] == "else":
            show[-2:] = [show[-1], show[-2]]
        else:
            del show[-2:]
    return "\n".join(kept)


class Description:
    """One tests/data/testN, expanded as runner.pm prepro and servers.pm subvariables do."""

    def __init__(self, path, n, on, build, device, names):
        self.n = n
        self.names = names
        self.certs = f"{build}/tests"
        self.run = f"{device}/run/{n}"
        text = shown(open(path, encoding="latin-1").read(), on)
        # <file> before the run is an input, and after it an output.
        self.text, _, after = text.partition("<verify>")
        self.text += re.sub(r"^( *</?)file", r"\1got", after, flags=re.M)

    def attrs(self, tag):
        m = re.search(rf"^ *<{tag}( [^>]*)?>", self.text, re.M)
        return dict(re.findall(r'(\w+)="([^"]*)"', m[1] or "")) if m else None

    def part(self, tag):
        m = re.search(rf"^ *<{tag}(?: [^>]*)?>\n(.*?)^ *</{tag}>", self.text, re.M | re.S)
        return m[1] if m else ""

    def words(self, tag):
        return [l.strip() for l in self.part(tag).split("\n") if l.strip()]

    def tags(self):
        inner = re.sub(r"<info>.*?</info>", "", self.text, flags=re.S)
        return set(re.findall(r"^ *<([a-z]+[0-9]?)[ >]", inner, re.M)) - {"testcase", "client", "verify"}

    def expand(self, s):
        for name, v in (("TESTNUMBER", str(self.n)), ("LOGDIR", "log"), ("HOSTIP", "127.0.0.1"),
                        ("NOLISTENPORT", "47"), ("FILE_PWD", self.run), ("CERTDIR", self.certs),
                        ("SP", " "), ("TAB", "\t"), ("CR", "\r"), ("LT", "<"), ("GT", ">"), ("AMP", "&")):
            s = s.replace("%" + name, v)

        def chars(t):
            return re.sub(r"%([0-9A-Fa-f]{2})", lambda m: chr(int(m[1], 16)), t)
        s = re.sub(r"%hex\[(.*?)\]hex%", lambda m: chars(m[1]), s)
        s = re.sub(r"%repeat\[(\d+) x (.*?)\]%", lambda m: chars(m[2]) * int(m[1]), s)
        left = re.search(rf"%(?:{'|'.join(self.names)}|[A-Z0-9]+PORT|[a-z0-9]+\[|include)", s)
        if left:
            die(f"test{self.n}: {left[0]} is not a substitution this knows")
        return s

    def bytes(self, tag):
        body = self.expand(self.part(tag))
        if self.attrs(tag).get("nonewline"):
            body = body[:-1]
        return body.encode("latin-1")


def translate(d, tool, build):
    """The test as steps: the program, and a comparison for each output it is judged by."""
    unknown = d.tags() - PARTS
    if unknown:
        die(f"test{d.n}: <{sorted(unknown)[0]}> is not a part this knows")
    for tag, known in (("command", {"option"}), ("stdout", {"mode", "nonewline"}), ("stderr", {"mode", "nonewline"}),
                       ("file", {"name", "mode", "nonewline"}), ("got", {"name", "mode", "nonewline"})):
        a = d.attrs(tag) or {}
        if set(a) - known or a.get("mode", "text") != "text" or a.get("option", "no-memdebug") != "no-memdebug":
            die(f"test{d.n}: <{tag}> has an attribute this does not know: {a}")
    here, given = f"{build}/run/{d.n}", f"{build}/tests/in/{d.n}"
    stage, steps = [], [{"builtin": "mkdir", "argv": [f"{here}/log"]}]

    def put(name, data):
        os.makedirs(given, exist_ok=True)
        with open(f"{given}/{name}", "wb") as f:
            f.write(data)
        stage.append(f"{given}/{name}")
        return f"{given}/{name}"

    def in_log(tag):
        name = d.expand(d.attrs(tag)["name"])
        if not re.fullmatch(r"log/[\w.-]+", name):
            die(f"test{d.n}: its file {name} is not in its log directory")
        return name
    if d.attrs("file"):
        name = in_log("file")
        steps.append({"builtin": "copy", "argv": [put("file", d.bytes("file")), f"{here}/{name}"]})
    # The harness's word for no command is a dash.
    command = d.expand(d.part("command") or "-")
    if re.search(r"[\"'\\<>|;&$`*?]", command):
        die(f"test{d.n}: its command is not plain words: {command!r}")
    code = d.words("errorcode") or ["0"]
    if len(code) != 1 or not re.fullmatch(r"\d{1,3}", code[0]):
        die(f"test{d.n}: its errorcode {code} is not one number")
    step = {"argv": [f"{build}/{PROGRAMS[re.match('[a-z]+', tool)[0]]}", tool] + command.split()}
    if int(code[0]):
        step["status"] = int(code[0])
    steps.append(step)
    for out in ("stdout", "stderr"):
        want = d.bytes(out) if d.part(out) else b""
        if want:
            step[out] = f"{here}/log/{out}{d.n}"        # where the harness keeps it
            steps.append({"builtin": "cmp", "argv": [step[out], put(f"{out}.want", want)]})
    if d.attrs("got"):
        name = in_log("got")
        if name == f"log/stdout{d.n}":
            step["stdout"] = f"{here}/{name}"
        steps.append({"builtin": "cmp", "argv": [f"{here}/{name}", put("file.want", d.bytes("got"))]})
    env = dict(HARNESS_ENV, HOME=here, CURL_HOME=here, XDG_CONFIG_HOME=here, CURL_TESTNUM=str(d.n))
    for line in d.words("setenv"):
        name, eq, value = d.expand(line).partition("=")
        if not eq:
            die(f"test{d.n}: setenv {name} takes a variable away")
        env[name] = value
    return {"name": f"{d.n}-{tool}", "cwd": here, "env": env, "steps": steps, "depends": [], "stage": stage}


def main():
    ap = argparse.ArgumentParser()
    for a in ("--src", "--build", "--device", "--out", "--hollow"):
        ap.add_argument(a, required=True)
    args = ap.parse_args()
    hollow = {}
    for line in open(args.hollow):
        if not line.startswith("#"):
            number, digest, what = line.rstrip("\n").split(" ", 2)
            hollow[int(number)] = digest, what
    on = features(args.build)
    if any(on.get(f) for f in MISSING):
        die(f"MISSING names what this build has: {' '.join(sorted(f for f in MISSING if on.get(f)))}")
    data = f"{args.src}/tests/data"
    names = sorted(set(re.findall(r"\$\{prefix\}([A-Z0-9_]+)", open(f"{args.src}/tests/servers.pm").read())), key=len)[::-1]
    if not {"HOSTIP", "LOGDIR", "TESTNUMBER"} <= set(names):
        die("tests/servers.pm does not name its substitutions as it did")
    disabled, tests, left, served = set(), [], {}, 0
    for line in shown(open(f"{data}/DISABLED").read(), on).split("\n"):
        if re.fullmatch(r"\d+", line.strip()):
            disabled.add(int(line))
    for f in sorted((f for f in os.listdir(data) if re.fullmatch(r"test\d+", f)), key=lambda f: int(f[4:])):
        d = Description(f"{data}/{f}", int(f[4:]), on, args.build, args.device, names)
        tool = [d.expand(t) for t in d.words("tool")] or \
            [KEYWORDS[k] + f[4:] for k in d.words("keywords") if k in KEYWORDS][:1]
        if not tool or (d.attrs("command") or {}).get("type"):
            continue
        if any(w != "none" for w in d.words("server")):
            served += 1
            continue
        if not re.fullmatch(r"(unit|tool|lib)\d+", tool[0]):
            die(f"{f} runs {tool[0]}, which is in none of the three programs")
        lacks = []
        for feat in d.words("features"):
            name = feat.lstrip("!")
            # `!torture`: not in the harness's mode of failing allocations.
            if name not in on and name not in MISSING and name != "torture":
                die(f"{f} asks for {feat}, which is neither in this build nor in MISSING")
            if name in MISSING and not feat.startswith("!") or feat.startswith("!") and on.get(name):
                lacks.append(feat)
            elif not feat.startswith("!") and not on[name]:
                die(f"{f} asks for {feat}, which this build has switched off")
        if d.n in disabled:
            lacks = ["DISABLED"]
        elif d.n in hollow:
            digest, what = hollow.pop(d.n)
            kind, number = re.match(r"([a-z]+)(\d+)", tool[0]).groups()
            if hashlib.sha256(open(f"{args.src}/{SOURCE[kind]}{number}.c", "rb").read()).hexdigest() != digest:
                die(f"{tool[0]} is said to check nothing in this build, but its source has changed: read it again")
            lacks = [f"checks nothing in this build ({what})"]
        if lacks:
            left[f"{d.n}-{tool[0]}"] = lacks
        else:
            tests.append(translate(d, tool[0], args.build))
    if hollow:
        die(f"said to check nothing in this build, but not listed: {sorted(hollow)}")
    if not tests:
        die("no tests")
    with open(args.out, "w") as f:
        json.dump({"tests": tests}, f, indent=1)
    for tool, lacks in left.items():
        print(f"curl-testlist: left out {tool}: {', '.join(lacks)}")
    print(f"curl-testlist: {len(tests)} tests, {len(left)} left out, {served} that need a server")


if __name__ == "__main__":
    main()
