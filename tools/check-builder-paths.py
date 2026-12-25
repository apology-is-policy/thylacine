#!/usr/bin/env python3
"""check-builder-paths.py --forbid DIRECTORY [--forbid DIRECTORY]... [--text TEXT]... PATH...
check-builder-paths.py --self-test

What goes into an image must not say on whose machine it was made. Looks for each DIRECTORY (the builder's
home, the source tree) in every file at or below the PATHs, in the names of files and directories as the image
has them, and in what links point at. /home/ann is found in "/home/ann/x", in "/home/ann=/build" and at the end
of a text; "/home/anna" and "/home/ann.old" are somebody else's. A TEXT is looked for in the same places, and
counts whatever stands around it.

Exits 3 where it found one, with each file and the number of times; 0 with one line where it found none; and
with anything else where it could not look, which is no answer. tools/build.sh asks it about all that it stages.
"""
import contextlib
import io
import os
import re
import stat
import sys
import tempfile

FOUND = 3


def entries(path):
    """(the file, its name in the image) for path itself, or for all that is below it. A path that is a link
    stands for what is behind it, as it does for who puts it into the image; a link below it goes in as a link."""
    if not os.path.isdir(path):
        yield os.path.realpath(path), "/" + os.path.basename(path)
        return
    path = os.path.join(path, "")

    def stop(error):
        raise error
    for d, dirs, files in os.walk(path, onerror=stop):
        dirs.sort()
        for name in sorted(dirs + files):
            f = os.path.join(d, name)
            yield f, "/" + os.path.relpath(f, path)


def look(directories, texts, paths):
    """(files looked at, [(file, times a directory, times a text)])"""
    whole = re.compile(b"(?:" + b"|".join(map(re.escape, directories)) + rb")(?![A-Za-z0-9_-]|\.[A-Za-z0-9_-])")

    def times(data):
        return len(whole.findall(data)) if any(d in data for d in directories) else 0, sum(map(data.count, texts))
    seen, found = 0, []
    for path in paths:
        for f, name in entries(path):
            all_of, mode = [os.fsencode(name)], os.lstat(f).st_mode
            if stat.S_ISLNK(mode):
                all_of.append(os.fsencode(os.readlink(f)))
            elif stat.S_ISREG(mode):
                with open(f, "rb") as data:
                    all_of.append(data.read())
            elif not stat.S_ISDIR(mode):
                raise OSError(f"{f} is neither a file, a directory nor a link")
            seen += not stat.S_ISDIR(mode)
            n, m = map(sum, zip(*map(times, all_of)))
            if n or m:
                found.append((f, n, m))
    return seen, found


def main(args):
    directories, texts, paths = [], [], []
    while args:
        a = args.pop(0)
        if a == "--forbid" and args:
            directories.append(os.fsencode(args.pop(0)).rstrip(b"/"))
        elif a == "--text" and args and args[0]:
            texts.append(os.fsencode(args.pop(0)))
        else:
            paths.append(a)
    if not paths or not directories or not all(d.startswith(b"/") for d in directories):
        print("check-builder-paths.py: wants a PATH, and a DIRECTORY from the root down that is not the root", file=sys.stderr)
        return 2
    try:
        seen, found = look(list(dict.fromkeys(directories)), texts, paths)
    except OSError as error:
        print(f"check-builder-paths.py: {error}", file=sys.stderr)
        return 2
    if not seen:
        print(f"check-builder-paths.py: no file in {' '.join(paths)}", file=sys.stderr)
        return 2
    for f, n, m in sorted(found, key=lambda x: (-x[2], -x[1]))[:20]:
        says = [f"{n} times a directory"] * bool(n) + [f"{m} times a text that must not be there"] * bool(m)
        print(f"    {f}: {' and '.join(says)}")
    if len(found) > 20:
        print(f"    and in {len(found) - 20} more")
    if not found:
        print(f"    {seen} files, none says where it was built" + (f" or has one of {len(texts)} texts" if texts else ""))
    return FOUND if found else 0


def self_test():
    """Asks main() as tools/build.sh does, of a tree with the path and of one that differs in the path alone."""
    asked = ["--forbid", "/home/ann", "--forbid", "/data/ann", "--forbid", "/home/ann/src/tree", "--forbid", "/srv/tree"]
    bad = []
    with tempfile.TemporaryDirectory() as top:
        def ask(case, make, want, says=""):
            t = os.path.join(top, str(len(os.listdir(top))))
            os.makedirs(t)
            out = io.StringIO()
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
                rc = main(asked + [make(t) or t])
            if rc != want or says not in out.getvalue():
                bad.append(f"{case}: exit {rc}, not {want}: {out.getvalue().strip()}")

        def put(name, data=b"\0"):
            def make(t):
                os.makedirs(os.path.dirname(os.path.join(t, name)), exist_ok=True)
                with open(os.path.join(t, name), "wb") as f:
                    f.write(data)
            return make

        def link(target):
            return lambda t: os.symlink(target, os.path.join(t, "l"))

        def empty(name):
            def make(t):
                put("f")(t)
                os.makedirs(os.path.join(t, name))
            return make

        def itself(data):
            def make(t):
                put("f", data)(t)
                return os.path.join(t, "f")
            return make

        def shut(name, data):
            def make(t):
                put(name, data)(t)
                put("ok")(t)
                os.chmod(os.path.join(t, name.split("/")[0]), 0)
            return make
        ask("two in one file", put("bin/a", b"\0/home/ann/x\0/home/ann/src/tree/y"), FOUND, ": 2 times a directory\n")
        ask("none in it", put("bin/a", b"\0/home/bob/x\0/build/src/tree/y"), 0, " 1 files, none ")
        for text, want in (("/home/ann", FOUND), ("/home/ann=/build", FOUND), ("/home/ann.", FOUND), ("/data/ann/x", FOUND),
                           ("/srv/tree/usr/a.c", FOUND), ("/mnt/home/ann/x", FOUND), ("/home/anna", 0), ("/home/ann-2/x", 0),
                           ("/home/ann.old/x", 0), ("/srv/trees", 0), ("home/ann/x", 0)):
            ask(f"the text {text}", put("f", b"\0" + text.encode()), want)
            ask(f"a link to {text}", link(text), want)
            ask(f"a file by itself with {text}", itself(text.encode() + b"\0"), want)

        def behind(name, data):
            def make(t):
                put("there/" + name, data)(t)
                os.symlink(os.path.join("there", *name.split("/")[:-1]) if "/" in name else "there/" + name, os.path.join(t, "l"))
                return os.path.join(t, "l")
            return make
        for data, want in ((b"/home/ann/x", FOUND), (b"/home/bob/x", 0)):
            ask(f"a tree that is a link, with {data}", behind("d/f", data), want)
            ask(f"a file that is a link, with {data}", behind("f", data), want)
        ask("a link to nothing", lambda t: os.symlink("gone", t + "/l") or t + "/l", 2, "gone")
        ask("a tree staged under its own path", put("home/ann/a"), FOUND)
        ask("one that is another's", put("home/anna/a"), 0)
        ask("an empty directory with the name", empty("home/ann"), FOUND)
        ask("one that is another's", empty("home/anna"), 0)
        ask("a tree without a file", lambda t: None, 2)
        ask("what is not there", lambda t: t + "/gone", 2, "gone")
        ask("a pipe", lambda t: os.mkfifo(t + "/p"), 2, "neither")
        if os.geteuid() != 0:
            ask("a file that cannot be read", shut("f", b"/home/ann/x"), 2, "Permission")
            ask("a directory that cannot be read", shut("d/f", b"/home/ann/x"), 2, "Permission")
            for d, dirs, _ in os.walk(top):
                for shut_one in dirs:
                    os.chmod(os.path.join(d, shut_one), 0o700)
        for directory, want in (("/", 2), ("", 2), ("home/ann", 2), ("/home/bob/", FOUND)):
            asked[:] = ["--forbid", directory]
            ask(f"--forbid '{directory}'", put("f", b"/home/bob"), want)
        asked[:] = ["--forbid", "/home/ann", "--text", "open sesame", "--text", "swordfish"]
        for text, want in ((b"xopen sesamex", FOUND), (b"\0swordfish\0", FOUND), (b"open  sesame", 0), (b"Swordfish", 0)):
            ask(f"the text {text}", put("f", text), want, "/f: 1 times a text" if want else " or has one of 2 texts")
        ask("a file with that name", put("a.swordfish"), FOUND, "1 times a text")
        ask("a link to it", link("swordfish"), FOUND, "1 times a text")
        ask("both kinds", put("f", b"/home/ann/swordfish swordfish"), FOUND, ": 1 times a directory and 2 times a text")
        ask("a text behind twenty files with a path", lambda t: [put(f"p{i}", b"/home/ann " * 9)(t) for i in range(25)] and put("z", b"swordfish")(t),
            FOUND, "1 times a text")
        asked[:] = []
        ask("no --forbid at all", put("f"), 2)
        asked[:] = ["--forbid", "/home/ann", "--text", ""]
        ask("an empty text", put("f"), 2)
        asked[:] = ["--forbid", "/home/ann", "--forbit"]
        ask("another word", put("f"), 2, "--forbit")
    if bad:
        sys.exit("check-builder-paths.py: self-test:\n  " + "\n  ".join(bad))


if __name__ == "__main__":
    if sys.argv[1:] == ["--self-test"]:
        sys.exit(self_test())
    sys.exit(main(sys.argv[1:]))
