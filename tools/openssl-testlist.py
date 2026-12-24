#!/usr/bin/env python3
"""tools/openssl-testlist.py -- OpenSSL's test recipes as steps for muster.

OpenSSL's tests are Perl recipes (test/recipes/*.t), and this system has no
Perl (dec-2026-10-14-b3-test-bar: the compiled test programs run). But the
harness starts each compiled program through $EXE_SHELL, its hook for
cross-built tests. So the list is recorded once per release, on a Linux host
where the whole suite passes, and kept in the tree:

  exec PROGRAM ARG...   what EXE_SHELL names while recording: logs the command
                and runs it. $REC_DIR takes the log, $REC_BASE is the harness's
                own environment (env -0), so only what a recipe set is logged.
  condense --rec DIR --log F --src TREE --build DIR --pin VERSION:SHA256
           --options WORDS --out DIR
                the log as recording.json and data/, for the tree. F is the
                suite's output, which must say that everything passed.
  steps --recording DIR --src TREE --build DIR --pin VERSION:SHA256
        --options WORDS --out F
                the list in the device build's own paths, which
                tools/libtests-manifest.py --steps translates. Refused: a
                recording of another release or of other options.

A recipe is translated when every program it started is one of test/'s. The
others are named in the recording with the reason. What a recipe's Perl does
beside starting programs is carried as follows, and anything else refused:
  - a file it made for a program to read: a copy step before that program, from
    the source tree's file of the same bytes, or from data/;
  - an output it compared: the program's stdout goes to that file, then a
    compare step against the source tree's file of the same bytes, or, for a
    recipe in JUDGED, against the recorded output;
  - a program it expected to fail: the step's status must be a failure.
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys

# What a recipe sets that a program or a config file reads; the rest is the
# harness's own (DROP) and anything new is refused.
CARRY = {"OPENSSL_CONF", "OPENSSL_CONF_INCLUDE", "OPENSSL_MODULES", "OPENSSL_ENGINES",
         "CTLOG_FILE", "TEST_CERTS_DIR", "CT_DIR", "CERTS_DIR",
         "QLOGDIR", "OSSL_QFILTER", "LANG", "HARNESS_OSSL_LEVEL", "HARNESS_OSSL_PREFIX"}
DROP = {"SHLVL", "SRCTOP", "BLDTOP", "MAKEFLAGS", "MAKELEVEL", "MFLAGS", "MAKE_TERMOUT", "MAKE_TERMERR", "FIPSKEY", "PERL",
        "PERL5LIB", "EXE_EXT", "EXE_SHELL", "HARNESS_ACTIVE", "HARNESS_JOBS", "HARNESS_VERSION", "TAP_VERSION",
        "TEST_ACTIVE", "TEST2_ACTIVE", "MALLOC_PERTURB_"}

# Perl that judges or makes something: a recipe of compiled programs that has
# one of these words must be in KNOWN, so a release that adds such a check is
# refused instead of losing it.
JUDGES = re.compile(r"\b(compare_text|cmp_text|compare|capture|statusvar|exit_checker|is|isnt|like"
                    r"|unlike|is_deeply|open|copy|unlink|rename|mkdir|mkpath|perltest|cmd)\b\s*(?:\(|=>)")
KNOWN = {
    "01-test_abort": "the program must fail (is(run) == 0)",
    "04-test_conf": "stdout compared with a file of the source tree",
    "04-test_encoder_decoder": "reads its own key files only around the openssl app, not run here",
    "05-test_rand": "captures only the openssl app's output, in legs not run here",
    "30-test_evp": "a sub for the openssl app, not run in this configuration",
    "30-test_evp_fetch_prov": "the program's status only",
    "30-test_slh_dsa": "asks a FIPS provider's version, not built here",
    "61-test_bio_prefix": "stdin, and stdout compared with a file of the source tree",
    "70-test_quic_multistream": "makes the directory for the program's qlog files",
    "80-test_ca_internals": "reads the expired serials from stdout (JUDGED)",
    "80-test_ssl_new": "makes each config with Perl and compares it with the source tree's",
    "90-test_memleak": "the program must fail",
    "90-test_sslapi": "makes a file for the program to write and, for FIPS, another",
}
# A program given a directory of the source tree reads what it likes there, so the
# device gets all of it; but not all of test/, where these name what they read.
WIDE = {("66-test_ossl_store", "{S}/test"): ["{S}/test/testrsa.pem", "{S}/test/certs/sm2-root.crt"]}
# Recipes whose Perl reads a program's stdout: exec keeps it, and the device's must equal it.
JUDGED = {"80-test_ca_internals"}


def die(msg):
    print(f"openssl-testlist: {msg}", file=sys.stderr)
    sys.exit(1)


def sha(data):
    return hashlib.sha256(data).hexdigest()


# ---- exec ---------------------------------------------------------------

def recipe_of_parents():
    pid = os.getppid()
    while pid > 1:
        for w in open(f"/proc/{pid}/cmdline", "rb").read().split(b"\0"):
            if w.endswith(b".t"):
                return os.path.basename(w).decode()[:-2]
        pid = int(open(f"/proc/{pid}/stat").read().rsplit(")", 1)[1].split()[1])
    die("exec: no recipe above this process")


def files_here(blobs):
    """The run directory's regular files, by content; each content is kept once."""
    out = {}
    for root, dirs, files in os.walk("."):
        dirs.sort()
        for f in sorted(files):
            p = os.path.normpath(os.path.join(root, f))
            if os.path.islink(p) or os.path.getsize(p) > 1 << 20:
                continue
            data = open(p, "rb").read()
            h = sha(data)
            out[p] = h
            keep = os.path.join(blobs, h)
            if not os.path.exists(keep):
                tmp = f"{keep}.{os.getpid()}"
                open(tmp, "wb").write(data)
                os.rename(tmp, keep)
    return out


def fd_of(n):
    try:
        return os.readlink(f"/proc/self/fd/{n}")
    except OSError:
        return "closed"


def exec_main(argv):
    def block(path):
        return dict(e.split(b"=", 1) for e in open(path, "rb").read().split(b"\0") if b"=" in e)
    rec, name = os.environ["REC_DIR"], recipe_of_parents()
    blobs = os.path.join(rec, "blobs")
    os.makedirs(blobs, exist_ok=True)
    # The block this process was started with: Python adds LC_CTYPE to its own.
    mine, base = block("/proc/self/environ"), block(os.environ["REC_BASE"])
    own = (b"_", b"PWD", b"OLDPWD")
    r = {"argv": argv, "cwd": os.getcwd(),
         "env": {k.decode(): v.decode() for k, v in mine.items()
                 if base.get(k) != v and not k.startswith(b"REC_") and k not in own},
         "unset": [k.decode() for k in base if k not in mine and k not in own],
         "fd": [fd_of(0), fd_of(1), fd_of(2)], "before": files_here(blobs)}
    if name in JUDGED:
        p = subprocess.run(argv, close_fds=False, env=mine, stdout=subprocess.PIPE)
        sys.stdout.buffer.write(p.stdout)
        sys.stdout.buffer.flush()
        r["out"] = p.stdout.decode()
    else:
        p = subprocess.run(argv, close_fds=False, env=mine)
    r["after"], r["rc"] = files_here(blobs), p.returncode
    with open(os.path.join(rec, name + ".jsonl"), "a") as f:
        f.write(json.dumps(r) + "\n")
    return p.returncode if p.returncode >= 0 else 128 - p.returncode


# ---- condense -----------------------------------------------------------

def suite_results(log):
    """{recipe: what the harness said}, from a run where everything passed."""
    text = open(log).read()
    if "Result: PASS" not in text:
        die(f"{log}: the suite did not pass, so it is no list of what passes")
    said = dict(re.findall(r"^([0-9]{2}-test_\S+?)(?:\.t)? \.+ *(.*)$", text, re.M))
    if not said:
        die(f"{log} names no recipe")
    return said


class Names:
    """Host paths as {S} (source), {B} (build) and {R} (the recipe's run directory)."""

    def __init__(self, src, build):
        self.src, self.build = os.path.realpath(src), os.path.realpath(build)

    def token(self, text, cwd):
        """The value with its path named, or as it is when it names none of the three.
        A relative one that does not climb is left alone: a name in the run directory,
        or one the program joins to a directory of its own."""
        if not os.path.isabs(text) and not text.startswith("..") or "\n" in text:
            return text
        p = os.path.realpath(os.path.join(cwd, text))
        for root, tok in ((os.path.realpath(cwd), "{R}"), (self.src, "{S}"), (self.build, "{B}")):
            if p == root or p.startswith(root + os.sep):
                return tok + p[len(root):]
        return None if os.path.isabs(text) else text


def by_content(src):
    """The source tree's test files by content, for what a recipe copied or made equal."""
    out = {}
    for root, dirs, files in os.walk(os.path.join(src, "test")):
        dirs.sort()
        for f in sorted(files):
            p = os.path.join(root, f)
            if os.path.isfile(p) and os.path.getsize(p) <= 1 << 20:
                out.setdefault(sha(open(p, "rb").read()), []).append(os.path.relpath(p, src))
    return out


def run_of(name, k, r, names, source, before, blob, data):
    """One recorded command in the tree's form. `before`: the run directory as the last one left it."""
    where = f"{name}, command {k + 1}"
    if r["unset"]:
        die(f"{where}: the recipe unset {r['unset']}")
    out = {"argv": [], "env": {}}

    def same(h, what):
        """Where the bytes h come from: the source tree (the recipe's own data first), or data/."""
        got = source.get(h, [])
        own = [p for p in got if p.startswith(f"test/recipes/{name}_data/")]
        if got:
            return "{S}/" + (own or got)[0]
        if h not in data:
            data[h] = blob(h)
        return "{D}/" + h[:16]

    makes = {}
    for f, h in r["before"].items():
        if before.get(f) != h and os.path.realpath(os.path.join(r["cwd"], f)) != r["fd"][1]:
            makes[f] = same(h, f)
    for f in before:
        if f not in r["before"]:
            die(f"{where}: the recipe removed {f}")
    for i, a in enumerate(r["argv"]):
        t = names.token(a, r["cwd"])
        if t is None:
            if os.path.dirname(a) != "/tmp":
                die(f"{where}: {a} is outside the source tree and the build")
            t = "{R}/tmpfile"               # File::Temp's name: any file of its own does
        out["argv"].append(t)
    for key, v in sorted(r["env"].items()):
        if key in DROP or (key == "LANG" and v == "C"):
            continue
        if key not in CARRY:
            die(f"{where}: the recipe set {key}, which this script does not know")
        t = names.token(v, r["cwd"])
        if t is None:
            if v != "/dev/null":
                die(f"{where}: {key}={v} is outside the source tree and the build")
            t = v
        out["env"][key] = t
    out["makes"] = dict(sorted(makes.items()))
    fd0, fd1 = r["fd"][0], r["fd"][1]
    if fd0 != "/dev/null":
        t = names.token(fd0, r["cwd"]) if fd0.startswith("/") else None
        if t is None:
            die(f"{where}: its stdin is {fd0}")
        out["stdin"] = t
    if fd1.startswith("/") and fd1 != "/dev/null":
        t = names.token(fd1, r["cwd"])
        got = r["after"].get(t[4:]) if t and t.startswith("{R}/") else None
        if got is None:
            die(f"{where}: its stdout is {fd1}")
        if got not in source:
            die(f"{where}: no file of the source tree equals what it wrote to {t}")
        out["stdout"] = same(got, t)
    elif name in JUDGED:
        if "out" not in r:
            die(f"{where}: its output was not recorded")
        h = sha(r["out"].encode())
        data[h] = r["out"].encode()
        out["stdout"] = "{D}/" + h[:16]
    if r["rc"]:
        out["fails"] = True
    return out


def condense_main(args):
    version, digest = pin_of(args.pin)
    names, source = Names(args.src, args.build), by_content(os.path.realpath(args.src))
    said = suite_results(args.log)
    raw = {}
    for f in sorted(os.listdir(args.rec)):
        if f.endswith(".jsonl"):
            raw[f[:-6]] = [json.loads(l) for l in open(os.path.join(args.rec, f))]
    stray = sorted(set(raw) - set(said))
    if stray:
        die(f"recorded, but not in {args.log}: {stray}")
    for n in raw:
        if not said[n].startswith("ok"):
            die(f"{n} did not pass: {said[n]!r}")

    def blob(h):
        return open(os.path.join(args.rec, "blobs", h), "rb").read()

    data, recipes, left = {}, [], {"no program": [], "the openssl app": [], "another program": []}
    for n in sorted(said):
        if n not in raw:
            left["no program"].append(n if said[n].startswith("ok") else f"{n}: {said[n]}")
            continue
        progs = {names.token(r["argv"][0], r["cwd"]) for r in raw[n]}
        if any(not p or not re.fullmatch(r"\{B\}/test/[^/]+", p) for p in progs):
            app = "{B}/apps/openssl" in progs
            left["the openssl app" if app else "another program"].append(n)
            continue
        text = "\n".join(l for l in open(os.path.join(args.src, "test/recipes", n + ".t")).read().split("\n")
                         if not l.lstrip().startswith("#"))
        words = sorted({m.group(1) for m in JUDGES.finditer(text)})
        if words and n not in KNOWN:
            die(f"{n}: its Perl has {words}; read what it checks and add it to KNOWN")
        runs, before = [], {}
        for k, r in enumerate(raw[n]):
            runs.append(run_of(n, k, r, names, source, before, blob, data))
            before = r["after"]
        recipes.append({"name": n, "runs": runs})
    if not recipes:
        die("no recipe of compiled programs was recorded")
    # What most commands are given is said once; a command has only what differs, null for a variable it has not.
    every = [json.dumps(x["env"], sort_keys=True) for r in recipes for x in r["runs"]]
    common = json.loads(max(sorted(set(every)), key=every.count))
    for r in recipes:
        for x in r["runs"]:
            x["env"] = {**{k: v for k, v in x["env"].items() if common.get(k) != v},
                        **{k: None for k in common if k not in x["env"]}}
    os.makedirs(args.out, exist_ok=True)
    ddir = os.path.join(args.out, "data")
    if os.path.exists(ddir):
        die(f"{ddir} exists; condense into an empty directory")
    os.makedirs(ddir)
    for h, b in sorted(data.items()):
        open(os.path.join(ddir, h[:16]), "wb").write(b)
    doc = {"version": version, "sha256": digest, "options": args.options.split(),
           "env": common, "left_out": left, "recipes": recipes}
    with open(os.path.join(args.out, "recording.json"), "w") as f:
        f.write(dump(doc))
    n = sum(len(r["runs"]) for r in recipes)
    print(f"openssl-testlist: {len(recipes)} recipes, {n} commands, {len(data)} kept files; left out: "
          + ", ".join(f"{len(v)} {k}" for k, v in left.items()))


def dump(doc):
    """One line per command, so a new release's recording reads as a diff."""
    head = {k: v for k, v in doc.items() if k != "recipes"}
    out = json.dumps(head, indent=1)[:-2] + ',\n "recipes": [\n'
    out += ",\n".join('  {"name": %s, "runs": [\n%s]}' % (json.dumps(r["name"]), ",\n".join(
        "   " + json.dumps({k: v for k, v in x.items() if v or k == "argv"}) for x in r["runs"]))
        for r in doc["recipes"])
    return out + "\n]}\n"


# ---- steps --------------------------------------------------------------

def pin_of(text):
    version, sep, digest = text.partition(":")
    if not sep or not re.fullmatch(r"[0-9a-f]{64}", digest):
        die(f"--pin {text!r} is not VERSION:SHA256")
    return version, digest


def reads(name, r, src):
    """The source tree's files and directories a command's own steps do not show."""
    out = {f"{{S}}/test/recipes/{name}_data"} if os.path.isdir(f"{src}/test/recipes/{name}_data") else set()
    for t in r["argv"][1:] + [v for k, v in sorted(r["env"].items()) if k.endswith("CERTS_DIR") or k == "CT_DIR"]:
        if not t.startswith("{S}") or not os.path.isdir(src + t[3:]):
            continue
        if (name, t) in WIDE:
            out.update(WIDE[name, t])
        elif t.count("/") < 2:
            die(f"{name}: a program is given all of {t}; read what it opens and add it to WIDE")
        else:
            out.add(t)
    return sorted(out)


def steps_main(args):
    version, digest = pin_of(args.pin)
    doc = json.load(open(os.path.join(args.recording, "recording.json")))
    if (doc["version"], doc["sha256"]) != (version, digest):
        die(f"the recording is of OpenSSL {doc['version']} ({doc['sha256'][:12]}), the build of"
            f" {version} ({digest[:12]}): record the suite again")
    if doc["options"] != args.options.split():
        die(f"the recording is of the options {' '.join(doc['options'])}, the build has {args.options}")
    src, build = os.path.realpath(args.src), os.path.realpath(args.build)
    data = os.path.realpath(os.path.join(args.recording, "data"))
    tests = []
    for rec in doc["recipes"]:
        name = rec["name"]
        for r in rec["runs"]:
            r["env"] = {k: v for k, v in {**doc["env"], **r.get("env", {})}.items() if v is not None}
        run = f"{build}/test-runs/{name}"

        def host(t):
            for tok, root in (("{S}", src), ("{B}", build), ("{R}", run), ("{D}", data)):
                if t == tok or t.startswith(tok + "/"):
                    return root + t[len(tok):]
            if t.startswith("{"):
                die(f"{name}: {t!r} is no path this script knows")
            return t

        for k, r in enumerate(rec["runs"]):
            steps = [{"argv": [host(s), f"{run}/{f}"], "builtin": "copy"}
                     for f, s in sorted(r.get("makes", {}).items())]
            # The build tree as upstream spells it, from the run directory: some programs print their name.
            main = {"argv": [os.path.relpath(host(a), run) if a.startswith("{B}/") else host(a) for a in r["argv"]], "status": "fails" if r.get("fails") else "ok"}
            if "stdin" in r:
                main["stdin"] = host(r["stdin"])
            steps.append(main)
            if "stdout" in r:
                main["stdout"] = f"{run}/muster-stdout-{k + 1}"
                steps.append({"argv": [main["stdout"], host(r["stdout"])], "builtin": "cmp"})
            env = {key: host(v) for key, v in r["env"].items()}
            dirs = [run] + [v for key, v in env.items() if key == "QLOGDIR"]
            steps = [{"argv": [d], "builtin": "mkdir"} for d in dirs[1:]] + steps
            prev = [tests[-1]["name"]] if k else []
            tests.append({"name": f"{name}.{k + 1}", "cwd": run, "env": env, "steps": steps,
                          "depends": prev, "stage": [host(t) for t in reads(name, r, src)]})
    with open(args.out, "w") as f:
        json.dump({"tests": tests, "left_out": doc["left_out"]}, f, indent=1)
    print(f"openssl-testlist: {len(tests)} commands of {len(doc['recipes'])} recipes")


def main():
    if sys.argv[1:2] == ["exec"]:
        if len(sys.argv) < 3:
            die("exec needs a program")
        sys.exit(exec_main(sys.argv[2:]))
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="what", required=True)
    for what, opts in (("condense", ("rec", "log")), ("steps", ("recording",))):
        p = sub.add_parser(what)
        for o in opts + ("src", "build", "pin", "options", "out"):
            p.add_argument("--" + o, required=True)
    args = ap.parse_args()
    (condense_main if args.what == "condense" else steps_main)(args)


if __name__ == "__main__":
    main()
