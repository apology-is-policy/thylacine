#!/usr/bin/env python3
"""What an image for people holds (tools/people-image.list, vote M139), asked of what a build stages.

usage: people-image.py ramfs [--for-people] <staged directory>
       people-image.py pool [--for-people] --met <notes> <path in the pool> [<staged file or tree>]
       people-image.py met [--for-people] --met <notes>
       people-image.py archive <ramfs.cpio>
       people-image.py --self-test

Each line of the list is `in` or `out` and a name: bin/cat for a file of the ramfs, /manual/ for one of the pool.
A name that ends in a slash is everything below it, one that ends in a star is every name that begins so, and the
longest that fits is the one that counts. A star stands only in `out`: what goes to people is written out, or is
everything below a directory that is.

A developer's image has everything, but each name has to have a line, so that a new one is decided on by whoever
adds it. For people, ramfs removes from the staged directory what is `out`, and pool refuses it. archive wants every
name in a finished ramfs to be `in`: macrunner/pack-guest.py asks that once more of what it packs.

What is `in` has to be there for people, too: a tool that a build did not find must not leave out what they are told
that they have. ramfs and archive see all of theirs at once; pool notes what it lets through, and met asks at the end.
--self-test also wants a line for each program that tools/build.sh names, before a build stages any, and a disk for each
name of the pool (disk_of there): the system's, for all that people get, since their pool is made with nothing in it. And
it asks macrunner/licences.py on whose terms each is given that is no program of ours: without that the app is not made.

Exit 0: as the list has it. 3: something is `out`, or anybody may write to it. 4: something has no line. 5: something
that is `in` is not there. Another: it could not be looked at."""
import importlib.util
import os
import re
import subprocess
import sys
import tempfile

LIST = os.path.join(os.path.dirname(os.path.abspath(__file__)), "people-image.list")
OUT, UNKNOWN, MISSING = 3, 4, 5


def read_list(text):
    """{name: whether it is `in`}; a line that cannot be read, or that is there twice, is an error."""
    rules = {}
    for n, line in enumerate(text.splitlines(), 1):
        words = line.split("#", 1)[0].split()
        if not words:
            continue
        if len(words) != 2 or words[0] not in ("in", "out"):
            raise ValueError(f"line {n} is not `in <name>` or `out <name>`: {line.strip()}")
        which, name = words
        if "*" in name[:-1] or name in ("/", "*", "/*") or "//" in name or (name[0] != "/" and "/" not in name):
            raise ValueError(f"line {n} has no name of the ramfs (bin/...) or of the pool (/...): {name}")
        if name.endswith("*") and which == "in":
            raise ValueError(f"line {n} lets in names that nobody wrote out: {name}")
        if name.endswith("/") and which == "in" and name[0] != "/":
            raise ValueError(f"line {n} lets in a directory of the ramfs, whose files have a line each: {name}")
        if name in rules:
            raise ValueError(f"line {n} is there twice: {name}")
        rules[name] = which == "in"
    if True not in rules.values():
        raise ValueError("nothing is `in`")
    return rules


def fits(rule, name):
    if rule.endswith("*"):
        return name.startswith(rule[:-1])
    return name.startswith(rule) if rule.endswith("/") else name == rule


def rule_for(rules, name):
    return max((r for r in rules if fits(r, name)), key=lambda r: (len(r.rstrip("*")), r == name), default=None)


def is_in(rules, name):
    """True, False, or None for a name without a line."""
    return rules.get(rule_for(rules, name))


def absent(rules, met, of_the_pool):
    """Says which `in` lines of the ramfs or of the pool nothing has met."""
    names = [r for r, ok in rules.items() if ok and (r[0] == "/") == of_the_pool and r not in met]
    if names:
        print(f"people-image: people are to have these, and they are not there: {few(names)}\n"
              "    A tool or a source that this build did not find was passed over (its output says which).", file=sys.stderr)
    return MISSING if names else 0


def loose(tree):
    """What is below tree, and tree itself, that others than its owner may write to: the pool keeps the modes."""
    found = [tree]
    for d, dirs, files in os.walk(tree):
        found += [os.path.join(d, n) for n in dirs + files]
    return [f for f in found if not os.path.islink(f) and os.stat(f).st_mode & 0o022]


def programs(text):
    """The programs that tools/build.sh puts into the ramfs, by its lists of them."""
    names = {f"bin/{n}" for m in re.finditer(r"\w*bins\+?=\(([^)]*)\)", text) for n in re.findall(r'"([^"$]+)"', m.group(1))}
    if not {"bin/joey", "bin/login", "bin/stratumd"} <= names:
        raise ValueError(f"tools/build.sh names its programs in another way than this reads: {len(names)} found")
    return sorted(names)


# What is on both disks: each says of itself which build made it. A copy of anything else hides the newer one.
BOTH = {"/thylacine-version"}


def misplaced(rules, text):
    """What tools/build.sh's disk_of has no disk for, or puts on the person's disk though people are to have it."""
    body = re.search(r"^disk_of\(\) \{\n.*?^\}\n", text, re.M | re.S)
    if not body:
        raise ValueError("tools/build.sh has no disk_of that this can read")
    names = [n for n in rules if n[0] == "/"]
    asked = "".join(n.rstrip("/*") + "\n" for n in names)
    out = subprocess.run(["bash", "-c", body.group() + 'while read -r p; do echo "$p=$(disk_of "$p" 2> /dev/null)"; done'],
                         input=asked, capture_output=True, text=True, check=True).stdout.splitlines()
    disks = [line.rpartition("=")[2] for line in out]
    if len(disks) != len(names):
        raise ValueError(f"disk_of was asked for {len(names)} names and answered {len(disks)}")
    return [f"{n}: {d or 'no disk'}" for n, d in zip(names, disks)
            if d not in ("system", "pool", "system pool") or rules[n] and d == "pool" or (d == "system pool") != (n in BOTH)]


def unprobed(text):
    """The strings of joey.c without its boot probes, which an image for people is built without. Of any other
    condition both sides count: one that this does not know keeps a probe in sight, and so does a guard that is lost."""
    code = re.sub(r'("(?:\\.|[^"\\\n])*")|/\*.*?\*/|//[^\n]*',
                  lambda m: m.group(1) or re.sub(r"[^\n]", " ", m.group()), text, flags=re.S)
    depth, off, kept = 0, None, []
    for line in code.splitlines():
        word = re.match(r"\s*#\s*(if|else|elif|endif)", line)
        if word and word.group(1) == "if":
            depth += 1
            if off is None and re.fullmatch(r"\s*#\s*if\s+THYLA_BOOT_PROBES\s*", line):
                off, probes = depth, True
        elif word and off == depth:
            probes = False
            off = None if word.group(1) == "endif" else off
        depth -= bool(word) and word.group(1) == "endif"
        kept.append("" if off is not None and probes else line)
    if depth:
        raise ValueError("the conditions of usr/joey/joey.c do not end")
    return [s for m in re.finditer(r'"((?:\\.|[^"\\\n])*)"', "\n".join(kept)) for s in m.group(1).split("\\0")]


# joey asks whether the first is there, and goes on without it. The second is the key of a person's pool, which
# the app adds to their archive (macrunner/app/src/archive.rs).
LOOKED_FOR = {"bin/pouch-hello-dlopen", "bin/system.key"}


def started(rules, text):
    """The programs that joey names also without its boot probes, and that people do not get: its start ends there."""
    said = {s[1:] if s.startswith("/bin/") else f"bin/{s}" for s in unprobed(text)}
    if "bin/stratumd" not in said:
        raise ValueError("usr/joey/joey.c starts its programs in another way than this reads")
    return sorted(n for n in said - LOOKED_FOR if is_in(rules, n) is False)


def staged(top):
    """Every file below top by its name in it, a link as itself, and a directory that is empty."""
    if os.path.islink(top) and not os.path.isdir(top) or os.path.isfile(top):
        return [""]
    if not os.path.isdir(top):
        raise OSError(f"nothing at {top}")
    names = []

    def stop(e):
        raise e
    for d, dirs, files in os.walk(top, onerror=stop):
        links = [x for x in dirs if os.path.islink(os.path.join(d, x))]
        found = files + links
        names += [os.path.relpath(os.path.join(d, x), top) for x in found]
        if not found and not dirs and d != top:
            names.append(os.path.relpath(d, top) + "/")
    return sorted(names)


def archive(data):
    """The names in a cpio of the newc kind, but for the directories, which hold nothing by themselves."""
    names, at = [], 0
    while True:
        if data[at:at + 6] != b"070701":
            raise OSError(f"no cpio entry at {at}")
        field = [int(data[at + 6 + 8 * i:at + 14 + 8 * i], 16) for i in range(13)]
        mode, size, length = field[1], field[6], field[11]
        name = data[at + 110:at + 110 + length - 1].decode()
        if name == "TRAILER!!!":
            return names
        if mode & 0o170000 != 0o040000:
            names.append(name)
        body = (at + 110 + length + 3) // 4 * 4
        at = (body + size + 3) // 4 * 4


def sort_out(rules, names):
    """(those that are out, those that have no line)"""
    said = [(n, is_in(rules, n)) for n in names]
    return [n for n, ok in said if ok is False], [n for n, ok in said if ok is None]


def few(names):
    return ", ".join(names[:12]) + (f" and {len(names) - 12} more" if len(names) > 12 else "")


def unknown(names):
    print(f"people-image: no line in tools/people-image.list for: {few(names)}\n"
          "    Say there for each whether it goes into an image for people: `in` if a person uses it or the\n"
          "    system needs it, `out` if it is a test, a measurement, a demonstration or somebody else's work.", file=sys.stderr)
    return UNKNOWN


def ramfs(rules, top, people):
    out, new = sort_out(rules, staged(top))
    if new:
        return unknown(new)
    if people:
        for name in out:
            os.remove(os.path.join(top, name))
        print(f"people-image: {len(out)} files of the ramfs stay out of an image for people")
        return absent(rules, staged(top), False)
    return 0


def pool(rules, path, tree, people, notes=None):
    names = [path] if tree is None else [(path.rstrip("/") + "/" + n).rstrip("/") if n else path for n in staged(tree)]
    out, new = sort_out(rules, names or [path])
    if new:
        return unknown(new)
    if people and out:
        print(f"people-image: not in an image for people: {few(out)}", file=sys.stderr)
        return OUT
    if people and tree is not None and loose(tree):
        print(f"people-image: anybody may write to these: {few(loose(tree))}", file=sys.stderr)
        return OUT
    if notes is not None:
        with open(notes, "a") as f:
            f.writelines(sorted({rule_for(rules, n) + "\n" for n in names}))
    return 0


def met(rules, notes, people):
    with open(notes) as f:
        return absent(rules, f.read().splitlines(), True) if people else 0


def packed(rules, data):
    names = archive(data)
    out, new = sort_out(rules, names)
    if out or new:
        print(f"people-image: in the ramfs and not in the list of what people get: {few(sorted(out + new))}", file=sys.stderr)
    return OUT if out else UNKNOWN if new else absent(rules, names, False)


def termless(rules, parts):
    """What people get and macrunner/licences.py has no terms for, but for the programs, whose crates it asks; and what
    it has terms for though nobody gets it."""
    there = {n for n, ok in rules.items() if ok}
    return sorted(n for n in there - set(parts) if not n.startswith("bin/")), sorted(set(parts) - there)


def self_test():
    text = "# a list\nin bin/cat\nout bin/cat-probe*   # why\nout bin/go-*\nin bin/go-on\nin /manual/\nout /manual/draft\nout /games/\nin /etc/one\n"
    rules = read_list(text)
    want = {"bin/cat": True, "bin/cat-probe": False, "bin/cat-probe-2": False, "bin/cats": None, "bin/go-hello": False, "bin/go-on": True, "bin/go-only": False,
            "/manual/a/b": True, "/manual/draft": False, "/manual/draft2": True, "/manual": None, "/games/x": False, "/etc/one": True, "/etc/one/two": None,
            "lib/cat": None, "cat": None}
    bad = [f"{n}: {is_in(rules, n)}, and not {w}" for n, w in want.items() if is_in(rules, n) is not w]
    for wrong in ("in", "in bin/a b", "yes bin/a", "in bin/*", "in bin/a\nout bin/a", "out *", "out /", "in cat", "in bin/a*b", "in bin//a", "in lib/maps/", "out bin/a", ""):
        try:
            bad.append(f"the list {wrong!r} is taken: {read_list(wrong)}")
        except ValueError:
            pass
    with tempfile.TemporaryDirectory(prefix="people-image.") as top:
        def stage(*names):
            d = tempfile.mkdtemp(dir=top)
            for n in names:
                os.makedirs(os.path.join(d, os.path.dirname(n)), exist_ok=True)
                if n.endswith("->"):
                    os.symlink("nowhere", os.path.join(d, n[:-2]))
                elif not n.endswith("/"):
                    with open(os.path.join(d, n), "w") as f:
                        f.write(n)
            return d

        def run(want, what, f, *args, left=None):
            quiet, sys.stderr, sys.stdout = (sys.stderr, sys.stdout), open(os.devnull, "w"), open(os.devnull, "w")
            try:
                got = f(rules, *args)
            finally:
                sys.stderr.close(), sys.stdout.close()
                sys.stderr, sys.stdout = quiet
            if got != want or left is not None and staged(args[0]) != left:
                bad.append(f"{what}: {got}, and not {want}" + (f"; there is {staged(args[0])}" if left is not None else ""))
        three = ("bin/cat", "bin/go-on", "bin/go-hello")
        run(0, "a developer's ramfs keeps all", ramfs, stage(*three), False, left=["bin/cat", "bin/go-hello", "bin/go-on"])
        run(0, "one for people loses what is out", ramfs, stage(*three), True, left=["bin/cat", "bin/go-on"])
        run(MISSING, "one that lacks a program that is in", ramfs, stage("bin/cat", "bin/go-hello"), True, left=["bin/cat"])
        run(0, "which a developer's may", ramfs, stage("bin/cat"), False)
        run(UNKNOWN, "a new program, for a developer", ramfs, stage("bin/cat", "bin/new"), False, left=["bin/cat", "bin/new"])
        run(UNKNOWN, "and for people, where nothing is touched", ramfs, stage("bin/go-hello", "bin/new"), True, left=["bin/go-hello", "bin/new"])
        run(UNKNOWN, "a link is a name too", ramfs, stage("bin/new->"), False)
        run(UNKNOWN, "and so is an empty directory", ramfs, stage("bin/new/"), False)
        for people in (False, True):
            run(OUT if people else 0, "a game", pool, "/games/x", None, people)
            run(OUT if people else 0, "a tree of games", pool, "/games", stage("a/b"), people)
            run(OUT if people else 0, "a tree with one file that is out", pool, "/manual", stage("a", "draft"), people)
            run(0, "a tree that is in", pool, "/manual", stage("a", "b/c", "d->"), people)
            run(0, "a single file", pool, "/etc/one", None, people)
            run(UNKNOWN, "a path without a line", pool, "/etc/two", None, people)
            run(UNKNOWN, "a tree without one", pool, "/opt", stage("a"), people)
        open_to_all = stage("a", "b/c")
        os.chmod(os.path.join(open_to_all, "b"), 0o777)
        run(OUT, "a directory that anybody may write to", pool, "/manual", open_to_all, True)
        run(0, "which a developer's may have", pool, "/manual", open_to_all, False)
        for tree, want in (("a",), MISSING), (("a", "b"), 0):
            notes = os.path.join(top, f"notes{len(tree)}")
            run(0, "a tree, with a note", pool, "/manual", stage(*tree), True, notes)
            if want == 0:
                run(0, "a file, with a note", pool, "/etc/one", None, True, notes)
            run(want, f"a pool with {'all' if want == 0 else 'one'} of the two that are in", met, notes, True)
            run(0, "and for a developer", met, notes, False)
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import mkcpio
        for names, want in ((("bin/cat", "bin/go-on"), 0), (("bin/cat",), MISSING), (three, OUT), (("bin/cat", "bin/new"), UNKNOWN)):
            at = os.path.join(top, "a.cpio")
            with open(at, "wb") as f:
                for n in ("bin",) + names:
                    mkcpio.emit_entry(f, n, b"" if n == "bin" else n.encode() * 7, 0o040755 if n == "bin" else 0o100755)
                mkcpio.emit_entry(f, "TRAILER!!!", b"", 0)
            with open(at, "rb") as f:
                run(want, f"an archive with {names}", packed, f.read())
        got = termless(read_list("in bin/ours\nin lib/a\nin /b\nout /c\n"), {"lib/a": (), "/c": (), "bin/gone": ()})
        if got != (["/b"], ["/c", "bin/gone"]):
            bad.append(f"what has no terms, and whose are for nothing: {got}")
        told = 'local usr_bins=( "joey" "cat" )\nx_bins+=("login" "$bin")\nlocal pouch_bins=(\n "stratumd" )\n'
        if programs(told) != ["bin/cat", "bin/joey", "bin/login", "bin/stratumd"]:
            bad.append(f"the programs of a build: {programs(told)}")
        try:
            bad.append(f"a build that names none is read: {programs('local bins=()')}")
        except ValueError:
            pass
        try:
            archive(b"070702")
            bad.append("what is no cpio is read")
        except OSError:
            pass
    here = 'disk_of() {\n    case "$1" in /both|/thylacine-version) echo "system pool" ;; /sys*) echo system ;; /own*|/lib/aurora/config) echo pool ;; *) return 1 ;; esac\n}\n'
    for text, wrong in (("in /both", ["/both: system pool"]), ("in /thylacine-version", []), ("in /sys/a/", []), ("in /lib/aurora/config", ["/lib/aurora/config: pool"]), ("in /sys\nout /lib/aurora/config", []), ("in /sys\nout /own/x*", []),
                        ("in /own/a", ["/own/a: pool"]), ("in /sys\nout /new/", ["/new/: no disk"]), ("in /new", ["/new: no disk"])):
        if misplaced(read_list(text), here) != wrong:
            bad.append(f"the disks of {text!r}: {misplaced(read_list(text), here)}, and not {wrong}")
    joey = 'run("/bin/stratumd");\n%s\nrun("/bin/cat");\n'
    probe = 'say("a://b"); x = "cat-probe\\0fast"; // "go-a"\n/* "go-b" */ say("no /bin/go-c here: \\"go-d\\"");'
    for code, names in ((probe, ["bin/cat-probe"]), ("#if THYLA_BOOT_PROBES\n%s\n#endif", []), ('#if THYLA_BOOT_PROBES\n#if A\n%s\n#endif\nf("/bin/go-e");\n#else\nf("/bin/go-f");\n#endif', ["bin/go-f"]),
                        ("#if A\n#else\n%s\n#endif", ["bin/cat-probe"]), ("#if THYLA_BOOT_PROBES\n#endif\n%s", ["bin/cat-probe"]), ("#if !THYLA_BOOT_PROBES\n%s\n#endif", ["bin/cat-probe"])):
        text = joey % code.replace("%s", probe)
        if started(rules, text) != names:
            bad.append(f"what joey starts in {text!r}: {started(rules, text)}, and not {names}")
    for text in ('run("/bin/cat");', joey % "#if THYLA_BOOT_PROBES"):
        try:
            bad.append(f"a joey that cannot be read is: {started(rules, text)}")
        except ValueError:
            pass
    for b in bad:
        print(f"people-image: SELF-TEST: {b}", file=sys.stderr)
    return 1 if bad else 0


def main(args):
    if args == ["--self-test"]:
        with open(LIST) as f, open(os.path.join(os.path.dirname(LIST), "build.sh")) as sh:
            rules, text = read_list(f.read()), sh.read()
        with open(os.path.join(os.path.dirname(LIST), "../usr/joey/joey.c")) as f:
            tests = started(rules, f.read())
        if tests:
            print(f"people-image: joey starts these without its boot probes too, and people do not get them: {few(tests)}\n"
                  "    An image for people ends at its start. A test belongs inside `#if THYLA_BOOT_PROBES`.", file=sys.stderr)
            return OUT
        spec = importlib.util.spec_from_file_location("licences", os.path.join(os.path.dirname(LIST), "../macrunner/licences.py"))
        licences = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(licences)
        lack, gone = termless(rules, licences.PARTS)
        if lack or gone:
            print(f"people-image: PARTS in macrunner/licences.py does not say on whose terms these are given: {few(lack) or 'none'}; and it\n"
                  f"    says it of these, which people do not get: {few(gone) or 'none'}. The app is not made so.", file=sys.stderr)
            return UNKNOWN
        new, wrong = sort_out(rules, programs(text))[1], misplaced(rules, text)
        for w in wrong:
            print(f"people-image: on the wrong disk (disk_of in tools/build.sh): {w}", file=sys.stderr)
        os.umask(0o022)
        return unknown(new) if new else 1 if wrong else self_test()
    people = "--for-people" in args
    args = [a for a in args if a != "--for-people"]
    notes = None
    if "--met" in args[:-1]:
        notes = args.pop(args.index("--met") + 1)
        args.remove("--met")
    many = {"ramfs": (2,), "archive": (2,), "pool": (2, 3), "met": (1,)}.get(args[0] if args else "", ())
    if len(args) not in many or people and args[0] == "archive" or (notes is None) != (args[0] in ("ramfs", "archive")):
        sys.exit(__doc__)
    with open(LIST) as f:
        rules = read_list(f.read())
    if args[0] == "ramfs":
        return ramfs(rules, args[1], people)
    if args[0] == "pool":
        return pool(rules, args[1], args[2] if len(args) == 3 else None, people, notes)
    if args[0] == "met":
        return met(rules, notes, people)
    with open(args[1], "rb") as f:
        return packed(rules, f.read())


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv[1:]))
    except (OSError, ValueError) as e:
        print(f"people-image: {e}", file=sys.stderr)
        sys.exit(2)
