#!/usr/bin/env python3
"""test-builder-paths.py [--mutants]

An image for people names neither its builder nor where it was built, and has no secret of the test account. What
tools/build.sh does for that is taken out of it here and driven: the names it gives to compilers, no_builder_paths,
the two ways into the pool with what tools/people-image.list keeps out of it, and the look at the end that lets the
pool's record say `builder-paths=none`, `test-secrets=none` and `people-list=kept`. A stand-in for stratum-fs keeps each of the two disks
as a directory. Which disk a path goes to is asked for every path that the bake names.
So are two places that take what this build did not make: Go's checkout, and the DOSBox-X of an earlier build. What cannot
be driven here is read in the script, where a form that is not known is refused.
tools/build.sh runs this before every target but clean; --mutants plants a fault for each case and wants it red.
"""
import concurrent.futures
import os
import re
import shutil
import subprocess
import sys
import tempfile

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
# Where the two secrets come from and who else looks for one, in the order of tools/build.sh's --text: joey makes the
# account and its imperium key, pack-guest.py looks at the ramfs once more.
SECRETS = {"usr/joey/joey.c": (r'#define DEV_MICHAEL_PASS "([^"]*)"', r'the trusted path\.\n *\{\n *static const char key\[\] = "([^"]*)"'),
           "macrunner/pack-guest.py": (r'PUBLIC_PASSWORD = b"([^"]*)"',)}
RECORD = "builder-paths=none\ntest-secrets=none\npeople-list=kept\n"
# What the bench's own image for people has.
LIST = "in /lib/\nin /thylacine-version\nout /lib/games/\nout /quake/\nout bin/probe\nin bin/cat\n"
TOOLCHAINS = {name: f"cmake/Toolchain-aarch64-{name}.cmake" for name in ("pouch", "pouch-cxx", "userspace")}
FILES = {"sh": "tools/build.sh", "wrapper": "tools/pouch-clang", "check": "tools/check-builder-paths.py", "people": "tools/people-image.py", "list": "tools/people-image.list",
         "config": "tools/build-config.sh", "preset": "configs/people.config", **TOOLCHAINS, **{path: path for path in SECRETS}}
# The first word is -s, the second the socket: the name of a disk here.
FS = '''#!/bin/sh
on="$DISKS/$2"
case "$3" in
write) [ "$4" != /lib/refuse ] || exit 1; mkdir -p "$on$(dirname "$4")" && cat > "$on$4" ;;
put) mkdir -p "$on$5" && cp -R "$4/." "$on$5" ;;
mkdir) mkdir "$on$4" ;;
esac
'''
# What a toolchain gives to every compiler: by the command that a script cannot call, or in a list.
ASK_CMAKE = '''function(add_compile_options)
  list(APPEND given ${ARGN})
  set(given ${given} PARENT_SCOPE)
endfunction()
include("$ENV{F}")
foreach(flag ${given} ${THYLACINE_USERSPACE_C_FLAGS})
  message("${flag}")
endforeach()
'''


def cut(text, start, end):
    """The one stretch of text from start to the first end behind it."""
    if text.count(start) != 1:
        raise SystemExit(f"test-builder-paths.py: tools/build.sh has {text.count(start)} times: {start!r}")
    a = text.index(start)
    return text[a:text.index(end, a) + len(end)]


class Bench:
    """A home, and a tree inside it or beside it, both reached by links, with what the parts of build.sh need."""

    def __init__(self, files, inside):
        sh = files["sh"]
        self.top = tempfile.mkdtemp(prefix="builder-paths-")
        disk = os.path.join(os.path.realpath(self.top), "disk")
        self.home, self.real = os.path.join(self.top, "ann"), os.path.join(disk, "ann")
        at = "ann" if inside else "srv"
        self.repo, self.repo_real = os.path.join(self.top, at, "src", "tree"), os.path.join(disk, at, "src", "tree")
        os.makedirs(self.real)
        os.makedirs(self.repo_real)
        for d in {"ann", at}:
            os.symlink(os.path.join("disk", d), os.path.join(self.top, d))
        for name, path in FILES.items():
            self.put(path, files[name], 0o755)
        self.put("cc", '#!/bin/sh\nprintf "%s\\n" "$@"\n', 0o755)
        self.put("fs", FS, 0o755)
        self.put("ask.cmake", ASK_CMAKE)
        self.put("tools/people-image.list", LIST)
        # A python3 that looks for itself in the home it is started from would find nothing in this one.
        self.put("bin/python3", '#!/bin/sh\nexec "$PYTHON" "$@"\n', 0o755)
        self.names = cut(sh, '\nHOME_REAL="', "\nrust_source_names() {")[:-len("rust_source_names() {")] + cut(sh, "\nrust_source_names() {", "\n}\n")
        self.look = cut(sh, "\nno_builder_paths() {", "\n}\n") + cut(sh, "\npeople_image() {", "\n}\n")
        self.ramfs = cut(sh, '\n    people_image ramfs "$ramfs_src"', "|| exit 1\n")
        # What it is built from is test-build-inputs.py's question.
        self.sysroot = cut(sh, "\nsysroot_is_stale() {", "\n}\n") + "sysroot_made_of() { echo made; }\n"
        self.sysroot_says = cut(sh, "\n    printf '%s\\n' \"${SOURCE_NAMES[", '.source-names"\n')
        self.disk_of = cut(sh, "\ndisk_of() {", "\n}\n")
        ways = self.disk_of + "".join(cut(sh, f"\n    {way}() {{", "\n    }\n") for way in ("on_disk", "pool_put", "pool_write"))
        place = cut(sh, '\n    local pool_files="', 'mkdir -p "$pool_files"\n').replace("local ", "")
        end = cut(sh, "\n    no_builder_paths \"the pool's single files\"", "people-list=kept\\n' >> \"$BUILD_DIR/pool-contents\"\n")
        self.pool_first, self.pool_last = place + ways, end
        self.go = "go_stage() {\n" + cut(sh, "\n    # People get what the fork's repository has", "\n    fi\n") + cut(sh, '\n    local header\n', "\n    done\n") + "}\n"
        self.no_dosbox = "no_dosbox() {\n" + cut(sh, '\n    if [[ ! -x "$clangxx" ]]; then\n        echo "==> dosbox-x:', "\n    fi\n") + "}\n"

    def put(self, name, text, mode=0o644):
        p = os.path.join(self.repo, name)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "w") as f:
            f.write(text)
        os.chmod(p, mode)
        return p

    def bash(self, what, body, first_start="OFF", f=""):
        """(exit, all that was said, what is on the disks, the pool's record, are the copies there); each run has a build
        directory of its own. No path is written into the script, since a directory may have any name. A file of the
        system's disk has "system:" before its path."""
        b = tempfile.mkdtemp(prefix="b.", dir=self.top)
        disks, contents = os.path.join(b, "disks"), os.path.join(b, "pool-contents")
        for disk in ("pool", "system"):
            os.makedirs(os.path.join(disks, disk))
        script = ("set -euo pipefail\nledger() { echo \"LEDGER $*\"; }\nstratum_fs_bin=$REPO_ROOT/fs sock_path=pool system_sock=system\n"
                  "stratumd_pid=$(sh -c 'sleep 20 > /dev/null 2>&1 & echo $!')\ntrap 'kill $stratumd_pid 2> /dev/null || true' EXIT\n"
                  + self.names + self.look + what + "\n" + body + "\n")
        env = {"PATH": os.path.join(self.repo, "bin") + ":" + os.environ["PATH"], "PYTHON": sys.executable, "PYTHONDONTWRITEBYTECODE": "1",
               "HOME": self.home, "REPO_ROOT": self.repo, "BUILD_DIR": b, "B": b, "DISKS": disks, "F": f,
               "first_start": first_start, "LC_ALL": "C", "TMPDIR": self.top}
        p = subprocess.run(["bash", "-c", script], env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=60)
        has = sorted(before + "/" + os.path.relpath(os.path.join(d, name), os.path.join(disks, disk)) for disk, before in (("pool", ""), ("system", "system:"))
                     for d, _, names in os.walk(os.path.join(disks, disk)) for name in names)
        record = open(contents).read() if os.path.exists(contents) else ""
        return p.returncode, p.stdout, has, record, os.path.exists(os.path.join(b, "pool-files"))

    def pool(self, body, first_start, behind=""):
        return self.bash(self.pool_first, body + "\n" + self.pool_last + "\n" + behind + "\necho WHOLE", first_start)


def renamed(flags, path):
    """What a compiler makes of path: the last map that fits is taken."""
    for old, new in reversed([f.split("=", 1)[1].rsplit("=", 1) for f in flags]):
        if path.startswith(old):
            return new + path[len(old):]
    return path


def maps(b, out, option="-ffile-prefix-map="):
    flags = [x for x in out.splitlines() if x.startswith(option)]
    got = [renamed(flags, p) for p in (b.home + "/x.c", b.real + "/x.c", b.repo + "/usr/x.c", b.repo_real + "/usr/x.c", "/opt/x.c")]
    return len(flags) == 4 and got == ["/build/x.c", "/build/x.c", "/thylacine/usr/x.c", "/thylacine/usr/x.c", "/opt/x.c"], f"{got} of {out}"


def writers(sh):
    """[(how the path of a write into the pool begins, what the build asks before it)], by the script's indentation. A path
    that begins with a loop's variable is one for each of the loop's words: cut at the variable it would be all of the pool."""
    asked, found, words = [], [], {}
    for line in re.sub(r"(?m)\s*\\\n\s*|\s+#.*$", " ", cut(sh, "\npopulate_stratum_pool() {", "\n}\n")).splitlines():
        if m := re.match(r" *if (.*); then *$", line):
            asked.append(m.group(1))
        elif re.match(r" *else *$", line):
            asked[-1] = f"! {{ {asked[-1]}; }}"
        elif re.match(r" *elif ", line):
            raise SystemExit(f"test-builder-paths.py: not known: {line.strip()}")
        elif re.match(r" *fi *$", line):
            asked.pop()
        elif m := re.match(r" *for (\w+) in ([^;$]*); do *$", line):
            words[m.group(1)] = m.group(2).split()
        elif m := re.search(r'\bpool_(?:write|put "[^"]*") "?(/[^" $]*)(?:\$(\w+))?', line):
            if m.group(1) == "/" and not words.get(m.group(2)):
                raise SystemExit(f"test-builder-paths.py: not known: {line.strip()}")
            found += [(m.group(1) + w, list(asked)) for w in (words[m.group(2)] if m.group(1) == "/" else [""])]
    return found



def words_of(var, lines, at, wanted):
    """The words that `var` can have in lines[at]: those of the loop that the line is in, or of what set it last; x where
    the script makes them only when it runs. None: a loop that is over by then set it, or a line that not every run comes
    by, or a way that is not known here."""
    indent = lambda line: len(line) - len(line.lstrip())
    fixed = lambda words: ["x"] if re.search(r"[$`*]", words) else words.split()
    if m := re.search(rf"\bfor {var} in ([^;]*); do\b", lines[at]):
        return fixed(m[1])
    least = indent(lines[at])
    for before in reversed(lines[:at]):
        inside, aside = indent(before) < least, indent(before) > least
        if before.strip():
            least = min(least, indent(before))
        if m := re.match(rf"\s*for {var} in ([^;]*)(; do)?$", before):
            return fixed(m[1]) if inside else None
        if re.search(rf"\bread -r (\w+ )*{var}\b", before):
            return wanted if inside else None
        if re.search(rf"\bfor {var} in\b|\b{var}\+=|\b(read|readarray|mapfile|printf -v)\b[^;|&]*\s{var}\b", before):
            return None
        if m := re.search(rf"(?:^|[\s;&|(]){var}=(\"[^\"]*\"|[^\s;]*)", before):
            if aside or re.search(r"\|\||&&|\bthen\b|\bdo\b", before[:m.start(1)]):
                return None
            return fixed(m[1].strip('"')) or ["x"]
    return ["x"]


def named(sh):
    """({a path that the bake makes, writes or asks for: how it is written there}, what of it is not known). A name in a
    path is one of the words of its loop where those are in the script, and x elsewhere."""
    bake = cut(sh, "\npopulate_stratum_pool() {", "\n}\n")
    lines = re.sub(r"\s*\\\n\s*", " ", re.sub(r"(?m)^\s*#.*\n", "", bake)).splitlines()
    wanted = re.findall(r'(?m)^[A-Z][A-Z0-9]* (/[^\s"]+)"?$', bake)
    paths, odd = {}, []
    for at, line in enumerate(lines):
        calls = re.findall(r'\bon_disk (?:put|chmod) \S+ ("[^"]*"|[^\s"]+)|\bon_disk (?:mkdir|read|readlink|stat|write) ("[^"]*"|[^\s"]+)'
                           r'|\bpool_put "[^"]*" ("[^"]*"|[^\s"]+)|\bpool_write ("[^"]*"|[^\s"]+)', line)
        if len(calls) != len(re.findall(r"\b(?:on_disk|pool_put|pool_write)\b(?!\(\)| sync)", line)):
            odd.append(line.strip())
        for as_written in ("".join(c).strip('"') for c in calls):
            if as_written in ("$1", "$2"):    # inside the ways themselves
                continue
            ways = [as_written]
            for var in re.findall(r"\$\{?(\w+)[^/}\"]*\}?", as_written):
                words = words_of(var, lines, at, wanted)
                if words is None:
                    odd.append(f"{line.strip()}: who sets ${var}?")
                    words = ["x"]
                ways = [re.sub(rf"\$(?:{var}\b|\{{{var}[^}}]*\}})", word, way) for way in ways for word in words]
            for way in ways:
                paths[way] = as_written
    return paths, odd + [f"{p} ({w})" for p, w in paths.items() if not p.startswith("/")]


def read(sh):
    """[(name, a function that says (held, what was seen))] for what is read in the script, its long lines joined."""
    lines = re.sub(r"\s*\\\n\s*", " ", re.sub(r"(?m)^\s*#.*\n", "", sh)).splitlines()
    whole = "\n".join(lines)
    # One way alone gives the program a disk, and it is asked for by its name and with a word that is known.
    way = re.sub(r"\s*\\\n\s*", " ", cut(sh, "\n    on_disk() {", "\n    }\n"))
    into = sorted(v for v in re.findall(r"\bon_disk (\S+)", whole) if v not in ("sync", "read", "readlink", "stat", "mkdir", "chmod"))
    odd = [x for x in whole.replace(way, "\n").splitlines()
           if "stratum_fs_bin" in x and not re.match(r"\s*(local stratum_fs_bin=|(if )?\[\[ (! )?-[fx] |echo [^|]*$)", x)]
    calls = [x for x in lines if re.search(r"\bpool_(put|write)\b(?!\(\) \{)", x)]
    loose = [x for x in calls if not re.search(r"\bpool_(put|write) [^|]*\|\| \{ [^}]*exit 1; \}$", x)]
    # A linker gets objects and no source, so it has no use for the names.
    compilers = [x for x in lines if "--target=aarch64-thylacine" in x and (" -c " in x or ".o" not in x)]
    nameless = [x for x in compilers if "SOURCE_NAMES[" not in x and 'CFLAGS="$musl_cflags"' not in x]

    def trapped():
        at = [i for i, x in enumerate(lines) if x.strip() == "local system_pid=$!"]
        after = [x.strip() for x in lines[at[0] + 1:at[0] + 4]] if len(at) == 1 else []
        return (len(after) == 3 and after[0] == "local stratumd_pid=$system_pid"
                and after[1].startswith('[[ "$first_start" == ON ]] || { "$stratumd_bin" "$pool_img" ') and after[1].endswith(" & stratumd_pid=$!; }")
                and after[2].startswith('trap "kill -TERM $stratumd_pid $system_pid ')), f"behind the first stratumd: {after}"

    def next_to(*texts):
        there = re.search(r"(?m)^\s*" + r"\n\s*".join(map(re.escape, texts)), whole) is not None
        return lambda: (there, "not in the script line on line: " + " // ".join(texts))
    return [
        ("every compiler for the guest has the names", lambda: (
            len(compilers) > 10 and not nameless and 'musl_cflags="${SOURCE_NAMES[*]}"' in whole, f"{len(compilers)}, without: {nameless}")),
        ("nothing else writes into the pool", lambda: (into == ["put", "write"] and not odd, f"ways in: {into}, not known: {odd}")),
        ("a call that fails stops the bake", lambda: (len(calls) > 10 and not loose, f"{len(calls)} calls, not stopped by: {loose}")),
        ("the kernel is looked at, and next said whom it is for", next_to(
            'no_builder_paths "the kernel" "$KERNEL_BUILD/thylacine.bin" || exit 1', 'bc_say_whom "$KERNEL_BUILD/thylacine.bin"')),
        ("the ramfs is sorted, looked at, and next packed", next_to(
            'people_image ramfs "$ramfs_src" || exit 1', 'no_builder_paths "the ramfs" "$ramfs_src" || exit 1',
            '[[ "$first_start" == ON ]] || ramfs_packed="$ramfs_out"', 'python3 "$REPO_ROOT/tools/mkcpio.py" "$ramfs_src" "$ramfs_packed"')),
        ("nothing that can fail stands between the two stratumds and their trap", trapped),
        ("a bake has its mark from the first step", next_to(
            'rm -f "$pool_img" "$keyfile" "$system_img" "$system_key" "$fixtures/system-disk.version"', ': > "$fixtures/system-disk.version.new"')),
        ("a ramfs beside half a bake is refused", next_to('whole_bake || exit 1', 'if [[ -f "$BUILD_DIR/fixtures/system-disk.version" ]]; then')),
        ("the record names the disk that it is about", next_to(
            "bc_sources | tr ' ' '=' >> \"$BUILD_DIR/pool-contents\"",
            "printf 'system-disk=%s\\n' \"$(shasum -a 256 < \"$fixtures/system-disk.version.new\" | cut -d' ' -f1)\" >> \"$BUILD_DIR/pool-contents\"")),
        ("only an archive that is made here gets this build's key", next_to(
            'bc_say_whom "$ramfs_packed"', 'if [[ "$first_start" == ON ]]; then',
            'python3 "$REPO_ROOT/tools/mkcpio.py" --add "$ramfs_packed" "$ramfs_out" bin/system.key "$keyfile_src" || exit 1')),
        ("one file of a bake has its name before the end", lambda: (
            len(re.findall(r'> "\$fixtures/system-disk\.version"', whole)) == 0 and whole.count('"$fixtures/system-disk.version"') == 3, "it is written under its own name")),
        ("the text that says a bake is whole gets its name when both have ended", next_to(
            '[[ "$stratumd_pid" == "$system_pid" ]] || wait "$stratumd_pid" 2>/dev/null || ended=$?', 'wait "$system_pid" 2>/dev/null || ended=$?',
            '[[ "$ended" == 0 ]] || { echo "==> populate pool: a file server ended with $ended, and what it held may not be on its disk" >&2; exit 1; }',
            'mv "$fixtures/system-disk.version.new" "$fixtures/system-disk.version" || exit 1')),
    ]


def cases(files):
    """(the benches, [(name, a function that says (held, what was seen))])"""
    b, outside = Bench(files, True), Bench(files, False)

    def clang():
        return maps(b, b.bash("", 'printf "%s\\n" "${SOURCE_NAMES[@]}"')[1])

    def rust():
        out = b.bash("", "rust_source_names some-target")[1]
        start, end = "target.some-target.rustflags=['", "']"
        return maps(b, out[len(start):-len(end)].replace("','", "\n"), "--remap-path-prefix=") if out.startswith(start) and out.endswith(end) else (False, out)

    def pouch():
        return maps(b, b.bash("", 'POUCH_CC="$REPO_ROOT/cc" "$REPO_ROOT/tools/pouch-clang" -c x.c')[1])

    def toolchain(path):
        return lambda: maps(b, b.bash("", 'cmake -P "$REPO_ROOT/ask.cmake"', f=os.path.join(b.repo, path))[1])

    word, key = cut(files["sh"], "text=(--text ", ")")[len("text=(--text "):-1].split(" --text ")

    def secrets():
        there = {path: [re.findall(s, files[path]) for s in says] for path, says in SECRETS.items()}
        return all(got == [[word], [key]][:len(got)] for got in there.values()), f"{word!r} and {key!r} in tools/build.sh, and {there}"

    def look(bench, path, first_start, want_rc, want_text):
        def run():
            f = bench.put("staged/" + re.sub(r"\W", "_", path + first_start), f"\0{path}/x.c\0") if path else bench.repo + "/gone"
            rc, out, *_ = bench.bash("", 'no_builder_paths "the thing" "$F" || exit 7; echo WENT ON', first_start, f)
            return rc == want_rc and want_text in out and ("LEDGER" in out) == want_text.startswith("LEDGER"), f"exit {rc}: {out}"
        return run

    def tree(first_start, text, want_rc, want_pool, link=False):
        def run():
            d = f"t{first_start}{want_rc}{len(text)}{link}"
            staged = os.path.dirname(os.path.dirname(b.put(f"{d}/lib/a", text)))
            if link:
                os.symlink(d, staged + ".l")
                staged += ".l"
            rc, out, pool, *_ = b.bash(b.pool_first, 'pool_put "$F" /lib/x || { echo "tree refused"; exit 7; }', first_start, staged)
            return rc == want_rc and pool == want_pool, f"exit {rc}, the pool has {pool}: {out}"
        return run

    def single(first_start, body, want_rc, want_pool, want_record, says="", behind=""):
        def run():
            rc, out, pool, record, left = b.pool(body, first_start, behind)
            return (rc == want_rc and pool == want_pool and record == want_record and says in out and ("WHOLE" in out) == (want_rc == 0)
                    and (rc != 0 or not left)), f"exit {rc}, the pool has {pool}, its record {record!r}, copies left {left}: {out}"
        return run

    def places():
        """Each path that the bake names has a disk, and the directory that it is made in is on that disk too."""
        paths, odd = named(files["sh"])
        asked = sorted({p for path in paths for p in (path, os.path.dirname(path)) if p != "/"} | {"/lib/halcyon/profile", "/lib/aurora/config.tmp"})
        rc, out, *_ = b.bash(b.disk_of, "while read -r p; do echo \"$p: $(disk_of \"$p\" || true)\"; done <<'PATHS'\n" + "\n".join(asked) + "\nPATHS\ndisk_of /nobody/x || echo NONE")
        disks = dict(re.findall(r"(?m)^(/\S*): ([a-z ]*)$", out))
        none = [p for p in asked if not disks.get(p)]
        apart = [p for p in paths if os.path.dirname(p) != "/" and not set(disks.get(p, "").split()) <= set(disks.get(os.path.dirname(p), "").split())]
        want = {"/thylacine-version": "system pool", "/lib": "system pool", "/etc": "system pool", "/goroot": "system", "/manual": "system", "/lib/halcyon/profile": "system",
                "/etc/ssl/certs/ca-certificates.crt": "system", "/tmp": "pool", "/var/lib/corvus": "pool", "/lib/aurora/config.tmp": "pool", "/lib/pouch-links": "pool"}
        other = {p: disks.get(p) for p, d in want.items() if disks.get(p) != d}
        return (rc == 0 and len(paths) > 60 and not (odd or none or apart or other) and out.rstrip().endswith("NONE"),
                f"{len(paths)} paths; not known: {odd}; no disk: {none}; not where their directory is: {apart}; elsewhere than meant: {other}; {out[-200:]}")

    def ways(body, want_rc, want, first_start="OFF"):
        def run():
            rc, out, has, *_ = b.bash(b.pool_first, body, first_start)
            return rc == want_rc and has == want, f"exit {rc}, the disks have {has}: {out}"
        return run

    def sorted_out(first_start, names, want_rc, want):
        def run():
            d = f"r{first_start}{len(names)}"
            for name in names:
                b.put(f"{d}/{name}", name)
            rc, out, *_ = b.bash("", "ramfs_src=$F\n" + b.ramfs + "echo WHOLE", first_start, os.path.join(b.repo, d))
            left = sorted(n for n in names if os.path.exists(os.path.join(b.repo, d, n)))
            return rc == want_rc and left == want and ("WHOLE" in out) == (want_rc == 0), f"exit {rc}, there is {left}: {out}"
        return run

    def go(first_start, more, want_rc, want):
        def run():
            body = ('GOFORK=$B/go stage=$B/stage; mkdir -p "$GOFORK"/{src/runtime,lib,pkg/include}; cd "$GOFORK"\n'
                    "echo /pkg/ > .gitignore; echo 1 > VERSION; echo x > go.env; echo z > lib/z; echo right > src/runtime/textflag.h; echo c > src/runtime/c.go\n"
                    "git init -q . && git add . && git -c user.name=x -c user.email=x@x commit -q -m x\n"
                    "echo right > pkg/include/textflag.h\n" + more + '\ngo_stage || { echo "not staged"; exit 7; }; cd "$stage/pkg/include"; grep "" /dev/null *')
            rc, out, *_ = b.bash(b.go, body, first_start)
            return rc == want_rc and want in out and ("not staged" in out) == (want_rc != 0), f"exit {rc}: {out}"
        return run

    def no_dosbox():
        rc, out, *_ = b.bash(b.no_dosbox, 'clangxx=/none out=$B/dosbox-x; echo old > "$out"; no_dosbox; ls "$B"')
        return rc == 0 and "Skipping" in out and "dosbox-x\n" not in out.split("Skipping")[1], out

    def reached():
        """Each name of the pool that people are to have is written under the settings that are theirs. What a condition
        asks of the disk holds here: a source that is not there is what the bake itself refuses."""
        ways, names = writers(files["sh"]), re.findall(r"(?m)^in (/\S+)", files["list"])
        ask = [" && ".join(["true"] + [re.sub(r'-[dfxL] "[^"]*"|(?<=compgen -G )"[^"]*"', "-d /", c).replace("compgen -G", "test") for c in asked
                                       if not c.startswith("pool_data_stage")]) for _, asked in ways]
        rc, out, *_ = b.bash("", 'BC_DIR_CONFIGS=$REPO_ROOT/configs; . "$REPO_ROOT/tools/build-config.sh"; bc_reset; bc_apply_preset people; bc_resolve; bc_export\n'
                             + "\n".join(f"if {c}; then echo WAY yes; else echo WAY no; fi" for c in ask))
        said = re.findall(r"(?m)^WAY (yes|no)$", out)
        there = [path for (path, _), yes in zip(ways, said) if yes == "yes"]
        gone = [n for n in names if not any(n.startswith(p) or p.startswith(n) and n.endswith("/") for p in there)]
        return rc == 0 and len(said) == len(ways) > 15 and "no" in said and len(names) > 20 and not gone, f"exit {rc}, {len(said)} of {len(ways)} ways, not written: {gone}: {out[-600:]}"

    def sysroot():
        """Made here, then asked of: by the same tree, by the same without links, with another name, and without its note."""
        body = ('sysroot=$BUILD_DIR/sysroot; mkdir -p "$sysroot/lib"; touch "$sysroot"/lib/lib{c,clang_rt.builtins,clang_rt.builtins_pic}.a\n'
                'echo made > "$sysroot/.made-of"; echo sum > "$sysroot/.headers"; mkdir -p "$REPO_ROOT/usr/lib/libt/include/thyla" "$sysroot/include/thyla"\n'
                'export POUCH_CC=/none; ask() { if sysroot_is_stale; then echo "$1 stale"; else echo "$1 fresh"; fi; }\n'
                + b.sysroot_says + 'touch "$sysroot/.complete"; ask same\nHOME=$HOME_REAL REPO_ROOT=$REPO_REAL\n' + b.names + "ask moved\n"
                'SOURCE_NAMES[3]="${SOURCE_NAMES[3]}s"; ask renamed; ' + b.names + 'rm "${sysroot:?}/.source-names"; ask none')
        out = b.bash(b.sysroot, body)[1]
        return out.splitlines() == ["same fresh", "moved fresh", "renamed stale", "none stale"], out
    # As the bakes do it: a file made for this, written, and gone before anybody looks at the end.
    gone = 'echo fine > "$B/tmp"; pool_write /lib/a < "$B/tmp"; rm "${B:?}/tmp"; echo word | pool_write /thylacine-version'
    with_name = gone + '; printf "x %s y" "$HOME/a.c" | pool_write /lib/b'
    both = ["/thylacine-version", "system:/lib/a", "system:/thylacine-version"]
    theirs = both[1:]    # nobody but joey writes into the pool that people start with
    late = 'printf "x %s y" "$HOME/a.c" | pool_write /lib/late || { echo "not written"; exit 9; }'
    return (b, outside), [
        ("clang is told both names, in both spellings", clang), ("rustc too", rust), ("tools/pouch-clang too", pouch),
        *((f"{path} too", toolchain(path)) for path in TOOLCHAINS.values()),
        ("a sysroot with the same names is kept", sysroot),
        ("what people are to have in the pool is written there for them", reached),
        ("Go's headers, for people", go("ON", "", 0, "textflag.h:right")),
        ("a file beside Go's repository, for people", go("ON", "echo x > src/mine.go", 7, "REFUSED")),
        ("a file beside it, for a developer", go("OFF", "echo x > src/mine.go", 0, "textflag.h:right")),
        ("another version of Go, for people", go("ON", "echo 2 > VERSION", 7, "REFUSED")),
        ("a header that is not the repository's", go("ON", "echo wrong > pkg/include/textflag.h", 0, "textflag.h:right")),
        ("a header that the repository does not have", go("ON", "echo x > pkg/include/mine.h", 7, "mine.h is not one of")),
        ("a DOSBox-X that is not built leaves no old one", no_dosbox),
        ("nothing of the builder, for people", look(b, "/opt", "ON", 0, "none says")),
        ("nothing of the builder, for a developer", look(b, "/opt", "OFF", 0, "none says")),
        ("the home, for people", look(b, b.home, "ON", 7, "REFUSED")), ("the home, for a developer", look(b, b.home, "OFF", 0, "LEDGER the thing: NAMES")),
        ("the home without links", look(b, b.real, "ON", 7, "REFUSED")), ("a tree outside the home", look(outside, outside.repo, "ON", 7, "REFUSED")),
        ("the same without links", look(outside, outside.repo_real, "ON", 7, "REFUSED")),
        ("a test account's password, for people", look(b, word, "ON", 7, "REFUSED")), ("the password, for a developer", look(b, word, "OFF", 0, "none says")),
        ("its imperium key, for people", look(b, key, "ON", 7, "REFUSED")), ("they are the ones that joey gives it", secrets),
        ("what is not there, for people", look(b, "", "ON", 7, "NOT LOOKED AT")), ("what is not there, for a developer", look(b, "", "OFF", 7, "NOT LOOKED AT")),
        ("a tree goes into the pool", tree("ON", "fine", 0, ["system:/lib/x/lib/a"])), ("one with a path does not, for people", tree("ON", b.home + "/a", 7, [])),
        ("nor by a link", tree("ON", b.home + "/a", 7, [], True)), ("and does for a developer", tree("OFF", b.home + "/b", 0, ["system:/lib/x/lib/a"])),
        ("single files whose sources are gone", single("ON", gone, 0, theirs, RECORD)),
        ("a file that people do not get", single("ON", "on_disk mkdir /lib && on_disk mkdir /lib/games && echo a | pool_write /lib/games/x || { echo 'not written'; exit 9; }", 9, [], "", "not written")),
        ("a file that only a developer gets", single("OFF", "echo a | pool_write /quake/x", 0, ["/quake/x"], "")),
        ("a file nobody has decided on", single("OFF", "echo a | pool_write /new || { echo 'not written'; exit 9; }", 9, [], "", "no line in")),
        ("a tree with something that people do not get", single("ON", 'mkdir -p "$B/t/games"; echo a > "$B/t/games/x"; pool_put "$B/t" /lib || { echo "not put"; exit 9; }', 9, [], "", "not put")),
        ("a program that people do not get", sorted_out("ON", ["bin/cat", "bin/probe"], 0, ["bin/cat"])),
        ("a program that people are to have and that is not there", sorted_out("ON", ["bin/probe"], 1, [])),
        ("a file that people are to have and that is not there", single("ON", "echo a | pool_write /thylacine-version", 1, theirs[1:], "", "people are to have")),
        ("the same, for a developer's pool", single("OFF", "echo a | pool_write /thylacine-version", 0, [both[0], both[2]], "")),
        ("a developer's pool says that it is one, and the system's disk does not",
         single("OFF", 'echo word | pool_write /thylacine-version; for d in pool system; do sed "s/^/$d: /" "$DISKS/$d/thylacine-version"; done; echo ALL', 0, [both[0], both[2]], "",
                "pool: word\npool: This is the pool of that build.\nsystem: word\nALL\n")),
        ("a developer keeps it", sorted_out("OFF", ["bin/cat", "bin/probe"], 0, ["bin/cat", "bin/probe"])),
        ("a program nobody has decided on", sorted_out("OFF", ["bin/cat", "bin/new", "bin/probe"], 1, ["bin/cat", "bin/new", "bin/probe"])),
        ("a developer's pool says nothing of it", single("OFF", gone, 0, both, "")),
        ("a path in a single file, for people", single("ON", with_name, 1, sorted(theirs + ["system:/lib/b"]), "", "pool-files/lib/b")),
        ("a path in a single file, for a developer", single("OFF", with_name, 0, sorted(both + ["system:/lib/b"]), "", "LEDGER")),
        ("a path in its name in the pool", single("ON", 'echo a | pool_write "/lib$HOME/b"', 1, ["system:/lib" + b.home + "/b"], "", "REFUSED")),
        ("a write that fails is told", single("ON", 'echo a | pool_write /lib/refuse || { echo "not written"; exit 9; }', 9, [], "", "not written")),
        ("a write behind the look at the end", single("ON", gone, 9, theirs, RECORD, "not written", late)),
        ("each path of the bake has a disk", places),
        ("a directory of both disks is made on both", ways('on_disk mkdir /lib && on_disk mkdir /lib/aurora && on_disk mkdir /lib/beacon\n'
                                                          'for d in "$DISKS"/*/lib/*; do echo x > "$d/f"; done', 0, ["/lib/aurora/f", "system:/lib/beacon/f"])),
        ("a path that no disk is named for stops the bake", ways('on_disk mkdir /nobody || exit 9', 9, [])),
        ("a directory of both is made on the system's disk alone, for people", ways('on_disk mkdir /lib\nfor d in "$DISKS"/*/lib; do echo x > "$d/f"; done', 0, ["system:/lib/f"], "ON")),
        ("a path of the pool stops the bake, for people", ways('on_disk mkdir /tmp && echo x > "$DISKS/pool/tmp/f"; on_disk sync || exit 8; on_disk mkdir /tmp || exit 9', 9, [], "ON")),
        *read(files["sh"]),
    ]


LOOK_AT_THE_END = """    no_builder_paths "the pool's single files" "$pool_files" ||"""
LOOK_AT_THE_RAMFS = '    no_builder_paths "the ramfs" "$ramfs_src" || exit 1\n'
AT = "    local cabundle_src="    # a line of the bake, behind its loops
MUTANTS = [  # (name, which file, from, to, the case that is meant)
    ("a new place by a name that a loop used", "sh", AT, '    d=/new\n    on_disk mkdir "$d" || { echo no >&2; kill -TERM "$stratumd_pid"; exit 1; }\n' + AT, "each path of the bake has a disk"),
    ("a new file by a name that a loop used", "sh", AT, '    d=/new/file\n    echo a | pool_write "$d" || { echo no >&2; kill -TERM "$stratumd_pid"; exit 1; }\n' + AT, "each path of the bake has a disk"),
    ("a new place in one branch", "sh", AT, '    if [[ -d /x ]]; then\n        d=/new\n    else\n        d=/lib\n    fi\n    on_disk mkdir "$d" || { echo no >&2; kill -TERM "$stratumd_pid"; exit 1; }\n' + AT, "each path of the bake has a disk"),
    ("a new place unless", "sh", AT, '    d=/new\n    [[ ! -d /x ]] || d=/lib\n    on_disk mkdir "$d" || { echo no >&2; kill -TERM "$stratumd_pid"; exit 1; }\n' + AT, "each path of the bake has a disk"),
    ("a new place by a longer name", "sh", AT, '    d=/lib\n    d+=/../new\n    on_disk mkdir "$d" || { echo no >&2; kill -TERM "$stratumd_pid"; exit 1; }\n' + AT, "each path of the bake has a disk"),
    ("a new place that is read", "sh", AT, '    d=/lib\n    IFS= read -rd "" d <<< /new\n    on_disk mkdir "$d" || { echo no >&2; kill -TERM "$stratumd_pid"; exit 1; }\n' + AT, "each path of the bake has a disk"),
    ("people get a pool with something in it", "sh", '            disks=system\n        fi\n', '        fi\n', "a directory of both is made on the system's disk alone, for people"),
    ("a path of the pool is passed over, for people", "sh", """            [[ "$disks" != pool ]] || { echo "==> $path: nothing goes into""", """            [[ "$disks" != pool ]] || return 0; [[ 1 == 1 ]] || { echo "==> $path: nothing goes into""", "a path of the pool stops the bake, for people"),
    ("the pool's server is started for people", "sh", '    [[ "$first_start" == ON ]] || { "$stratumd_bin" "$pool_img" ', '    { "$stratumd_bin" "$pool_img" ', "nothing that can fail stands between the two stratumds and their trap"),
    ("the name before both have ended", "sh", '    local ended=0\n', '    mv "$fixtures/system-disk.version.new" "$fixtures/system-disk.version" || exit 1\n    local ended=0\n', "one file of a bake has its name before the end"),
    ("a server that ended badly", "sh", '    wait "$system_pid" 2>/dev/null || ended=$?\n', '    wait "$system_pid" 2>/dev/null || true\n', "the text that says a bake is whole gets its name when both have ended"),
    ("a bake begins without its mark", "sh", '    : > "$fixtures/system-disk.version.new"\n', "", "a bake has its mark from the first step"),
    ("nobody asks whether the bake is whole", "sh", "    whole_bake || exit 1\n", "", "a ramfs beside half a bake is refused"),
    ("the name before the end of the bake", "sh", '> "$fixtures/system-disk.version.new"\n', '> "$fixtures/system-disk.version"\n', "one file of a bake has its name before the end"),
    ("a new place in a loop of one line", "sh", AT, '    for d in /new; do on_disk mkdir "$d" || { echo no >&2; kill -TERM "$stratumd_pid"; exit 1; }; done\n' + AT, "each path of the bake has a disk"),
    ("a new place in a loop of another form", "sh", AT, '    for d in /new\n    do\n        on_disk mkdir "$d" || { echo no >&2; kill -TERM "$stratumd_pid"; exit 1; }\n    done\n' + AT, "each path of the bake has a disk"),
    ("clang is not told the real home", "sh", '"-ffile-prefix-map=$HOME_REAL=/build"\n', '\n', "clang is told both names, in both spellings"),
    ("the tree without its links", "sh", ' "-ffile-prefix-map=$REPO_REAL=/thylacine" )', " )", "clang is told both names, in both spellings"),
    ("rustc is told of the home last", "sh", '"$1" "$HOME" "$HOME_REAL" "$REPO_ROOT" "$REPO_REAL"', '"$1" "$REPO_ROOT" "$REPO_REAL" "$HOME" "$HOME_REAL"', "rustc too"),
    ("rustc is not told the real home", "sh", '"$1" "$HOME" "$HOME_REAL"', '"$1" "$HOME" "$HOME"', "rustc too"),
    ("pouch-clang is not told the real tree", "wrapper", '"-ffile-prefix-map=$REPO_REAL=/thylacine"', "", "tools/pouch-clang too"),
    ("C for Pouch is not told the home", "pouch", '"-ffile-prefix-map=$ENV{HOME}=/build"', "", TOOLCHAINS["pouch"] + " too"),
    ("C++ for Pouch takes the home for the tree", "pouch-cxx", "${_thylacine_home_real}=/build", "${_thylacine_home_real}=/thylacine", TOOLCHAINS["pouch-cxx"] + " too"),
    ("C for the system is not told the real tree", "userspace", '"-ffile-prefix-map=${_thylacine_repo_real}=/thylacine"', "", TOOLCHAINS["userspace"] + " too"),
    ("the sysroot forgets the names", "sh", '" == "${SOURCE_NAMES[*]##*=}" ]] || return 0', '" == * ]] || return 0', "a sysroot with the same names is kept"),
    ("the sysroot belongs to one directory", "sh", '"${SOURCE_NAMES[*]##*=}" > "$sysroot', '"${SOURCE_NAMES[*]}" > "$sysroot', "a sysroot with the same names is kept"),
    ("the list wants what no setting of theirs brings", "list", "out /lib/halcyon/theme.toml", "in /lib/halcyon/theme.toml", "what people are to have in the pool is written there for them"),
    ("their settings lose what the list wants", "preset", "HALCYON_SESSION=y", "HALCYON_SESSION=n", "what people are to have in the pool is written there for them"),
    ("Go's headers stay behind", "sh", '"$stage/pkg/include/" \\\n            ||', '/dev/null \\\n            ||', "Go's headers, for people"),
    ("nobody asks what lies beside Go's sources", "sh", "--ignored -- src lib ", "--ignored -- lib ", "a file beside Go's repository, for people"),
    ("a developer's checkout has to be clean", "sh", '    if [[ "$first_start" == ON ]]; then\n        local beside', '    if true; then\n        local beside', "a file beside it, for a developer"),
    ("nor of its version", "sh", "-- src lib VERSION go.env", "-- src lib", "another version of Go, for people"),
    ("the copies of Go's headers are taken", "sh", 'cp "$GOFORK/src/runtime/${header##*/}"', 'cp "$header"', "a header that is not the repository's"),
    ("a header of nobody's is passed over", "sh", "is not one of src/runtime's headers\" >&2; return 1;", "is not one of src/runtime's headers\" >&2;", "a header that the repository does not have"),
    ("the old DOSBox-X stays", "sh", '        rm -f "$out"   # an', '        # an', "a DOSBox-X that is not built leaves no old one"),
    ("nothing found is a find", "sh", "        0:*)  return 0 ;;", "        0:ON)  return 1 ;;", "nothing of the builder, for people"),
    ("nothing found stops a developer", "sh", "        0:*)  return 0 ;;", "        0:ON)  return 0 ;;", "nothing of the builder, for a developer"),
    ("no tree goes in", "sh", '        no_builder_paths "$2" "$1" || return 1\n', "        return 1\n", "a tree goes into the pool"),
    ("the home is not asked for", "sh", '--forbid "$HOME" ', "", "the home, for people"),
    ("the real home is not asked for", "sh", '--forbid "$HOME_REAL" ', "", "the home without links"),
    ("the tree is not asked for", "sh", '--forbid "$REPO_ROOT" ', "", "a tree outside the home"),
    ("the real tree is not asked for", "sh", '--forbid "$REPO_REAL" ', "", "the same without links"),
    ("found is let through for people", "sh", "              return 1 ;;\n        3:*)", "              return 0 ;;\n        3:*)", "the home, for people"),
    ("found stops a developer", "sh", "        3:*)", "        4:*)", "the home, for a developer"),
    ("found keeps a developer's tree out", "sh", "        3:*)", "        4:*)", "and does for a developer"),
    ("what was not looked at passes", "sh", 'so it goes into no image" >&2\n    return 1\n', 'so it goes into no image" >&2\n    return 0\n', "what is not there, for people"),
    ("a traceback is a find", "sh", "        3:*)  ledger", "        [123]:*)  ledger", "what is not there, for a developer"),
    ("a tree is not looked at", "sh", '        no_builder_paths "$2" "$1" || return 1\n', "", "one with a path does not, for people"),
    ("a link is looked at by its name alone", "check", "    if not os.path.isdir(path):\n", "    if os.path.islink(path):\n        yield path, '/'\n        return\n    if not os.path.isdir(path):\n", "nor by a link"),
    ("the copy is not kept", "sh", '            && on_disk write "$1"\n', '            && on_disk write "$1" && rm "$pool_files$1"\n', "a path in a single file, for people"),
    ("a failed write is not told", "sh", '            && on_disk write "$1"\n', '            && on_disk write "$1" || true\n', "a write that fails is told"),
    ("nor by the way to a disk", "sh", '-s "$d" "$@"; fi || return 1\n', '-s "$d" "$@"; fi || true\n', "a write that fails is told"),
    ("/tmp is on no disk", "sh", "        /tmp/|/var/*|", "        /var/*|", "each path of the bake has a disk"),
    ("the test links are the system's", "sh", "        /lib/pouch-links/*)  ", "        /lib/no-links/*)  ", "each path of the bake has a disk"),
    ("the certificates are the pool's", "sh", "/deck/*|/etc/ssl/*)", "/deck/*)", "each path of the bake has a disk"),
    ("the system's files go into the pool", "sh", "/etc/ssl/*)          echo system ;;", "/etc/ssl/*)          echo pool ;;", "a tree goes into the pool"),
    ("a directory of both is made on one", "sh", '-s "$d" "$@"; fi || return 1\n', '-s "$d" "$@"; fi; return $?\n', "a directory of both disks is made on both"),
    ("a path of nobody's is the pool's", "sh", '(disk_of)" >&2; return 1 ;;', '(disk_of)" >&2; echo pool ;;', "a path that no disk is named for stops the bake"),
    ("the end is not looked at", "sh", LOOK_AT_THE_END, LOOK_AT_THE_END.replace("$pool_files", "$REPO_ROOT/fs"), "a path in its name in the pool"),
    ("nor in a developer's image", "sh", LOOK_AT_THE_END, LOOK_AT_THE_END.replace("$pool_files", "$REPO_ROOT/fs"), "a path in a single file, for a developer"),
    ("a developer's pool says that it is clean", "sh", """    [[ "$first_start" != ON ]] || printf 'builder-paths=none""", """    printf 'builder-paths=none""", "a developer's pool says nothing of it"),
    ("the copies stay", "sh", '    rm -rf "$pool_files"\n    # Each tree', "    # Each tree", "single files whose sources are gone"),
    ("a write makes its own directory", "sh", '        [[ -d "$pool_files" ]] ||', "        true ||", "a write behind the look at the end"),
    ("ICU is not told", "sh", 'tflags="${SOURCE_NAMES[*]} ', 'tflags="', "every compiler for the guest has the names"),
    ("nor is the C library", "sh", 'musl_cflags="${SOURCE_NAMES[*]}"', 'musl_cflags=""', "every compiler for the guest has the names"),
    ("a third way in", "sh", "    pool_write() {\n", '    echo x | "$stratum_fs_bin" -s "$sock_path" write /y\n    pool_write() {\n', "nothing else writes into the pool"),
    ("one over two lines", "sh", "    pool_write() {\n", '    echo x | "$stratum_fs_bin" -s "$sock_path" \\\n        write /y\n    pool_write() {\n', "nothing else writes into the pool"),
    ("one by another name", "sh", "    pool_write() {\n", '    local fs="$stratum_fs_bin"\n    pool_write() {\n', "nothing else writes into the pool"),
    ("a refused tree is passed over", "sh", '        pool_put "$goroot_stage" /goroot \\\n', '        pool_put "$goroot_stage" /goroot || true \\\n', "a call that fails stops the bake"),
    ("no password is looked for", "sh", ' ${text[@]+"${text[@]}"}', "", "a test account's password, for people"),
    ("a developer's image is refused with it", "sh", '    [[ "$first_start" != ON ]] || text=(', "    text=(", "the password, for a developer"),
    ("the account gets another password", "usr/joey/joey.c", 'DEV_MICHAEL_PASS "', 'DEV_MICHAEL_PASS "x', "they are the ones that joey gives it"),
    ("and another key", "usr/joey/joey.c", 'key[] = "imperium', 'key[] = "x', "they are the ones that joey gives it"),
    ("another key is looked for", "sh", " --text imperium-key-michael-v1", " --text another", "they are the ones that joey gives it"),
    ("one of the two is not looked for", "sh", '${text[@]+"${text[@]}"}', '${text[@]+"${text[@]:0:2}"}', "its imperium key, for people"),
    ("the record says one thing alone", "sh", "'builder-paths=none\\ntest-secrets=none\\npeople-list=kept\\n'", "'test-secrets=none\\npeople-list=kept\\n'", "single files whose sources are gone"),
    ("the list is not asked of a tree", "sh", '        people_image pool "$2" "$1" || return 1\n', "", "a tree with something that people do not get"),
    ("nor of a single file", "sh", '        people_image pool "$1" || return 1\n', "", "a file that people do not get"),
    ("a developer's image is held to it", "sh", '    [[ "$first_start" != ON ]] || people=(--for-people)\n', "    people=(--for-people)\n", "a file that only a developer gets"),
    ("a developer's ramfs is held to it", "sh", '    [[ "$first_start" != ON ]] || people=(--for-people)\n', "    people=(--for-people)\n", "a developer keeps it"),
    ("nobody's is", "sh", "people=(--for-people)\n", "people=()\n", "a program that people do not get"),
    ("nobody asks what is missing in the pool", "sh", '    people_image met || { kill -TERM "$stratumd_pid"; exit 1; }\n', "", "a file that people are to have and that is not there"),
    ("nor in the ramfs", "people", "        return absent(rules, staged(top), False)\n", "", "a program that people are to have and that is not there"),
    ("a developer's pool is held to it", "sh", '    [[ "$first_start" != ON ]] || people=(--for-people)\n', "    people=(--for-people)\n", "the same, for a developer's pool"),
    ("the notes of the build before are still there", "sh", '    : > "$BUILD_DIR/people-met"', '    printf "/lib/\\n/version\\n" > "$BUILD_DIR/people-met"', "a file that people are to have and that is not there"),
    ("what is new passes in the pool", "people", "    if new:\n        return unknown(new)\n    if people and out:", "    if people and out:", "a file nobody has decided on"),
    ("and in the ramfs", "people", "    if new:\n        return unknown(new)\n    if people:", "    if people:", "a program nobody has decided on"),
    ("a developer's pool does not say that it is one", "sh", '== "write /thylacine-version pool" ]]', '== "write /thylacine-version none" ]]', "a developer's pool says that it is one, and the system's disk does not"),
    ("the system's disk says it too", "sh", '[[ "$1 $path $d" == "write /thylacine-version pool" ]]', '[[ "$1 $path" == "write /thylacine-version" ]]', "a developer's pool says that it is one, and the system's disk does not"),
    ("joey's line has another name", "usr/joey/joey.c", 'pool_says[] = "', 'pool_said[] = "', "a developer's pool says that it is one, and the system's disk does not"),
    ("the kernel is not looked at", "sh", '    no_builder_paths "the kernel" "$KERNEL_BUILD/thylacine.bin" || exit 1\n', "", "the kernel is looked at, and next said whom it is for"),
    ("the ramfs is not looked at", "sh", LOOK_AT_THE_RAMFS, "", "the ramfs is sorted, looked at, and next packed"),
    ("the record names the disk of the bake before", "sh", '< "$fixtures/system-disk.version.new" | cut', '< "$fixtures/system-disk.version" | cut', "the record names the disk that it is about"),
    ("what is packed is the archive with the key", "sh", '--add "$ramfs_packed" "$ramfs_out"', '--add "$ramfs_packed" "$ramfs_packed"', "only an archive that is made here gets this build's key"),
    ("a file comes behind the look at the ramfs", "sh", LOOK_AT_THE_RAMFS, LOOK_AT_THE_RAMFS + '    cp x "$ramfs_src/bin/"\n', "the ramfs is sorted, looked at, and next packed"),
    ("a step between stratumd and its trap", "sh", "    local system_pid=$!\n", '    local system_pid=$!\n    mkdir -p "$BUILD_DIR/more"\n', "nothing that can fail stands between the two stratumds and their trap"),
]


def run(files):
    benches, todo = cases(files)
    try:
        with concurrent.futures.ThreadPoolExecutor(6) as pool:
            return [(name, *held) for (name, _), held in zip(todo, pool.map(lambda c: c[1](), todo))]
    finally:
        for bench in benches:
            shutil.rmtree(bench.top)


def main(args):
    if args not in ([], ["--mutants"]):
        sys.exit(__doc__)
    files = {name: open(os.path.join(REPO, path)).read() for name, path in FILES.items()}
    bad, names = 0, []
    for name, held, seen in run(files):
        names.append(name)
        if not held:
            bad += 1
            print(f"FAIL {name}\n     {seen.strip()}")
    twice = {n for n in names if names.count(n) > 1}
    if twice:
        bad += 1
        print(f"FAIL more than one case has the name: {'; '.join(sorted(twice))}")
    turned = set()
    for name, which, old, new, meant in MUTANTS if args else []:
        if files[which].count(old) < 1:
            bad += 1
            print(f"FAIL the change '{name}' has nothing to change")
            continue
        got = [case for case, held, _ in run({**files, which: files[which].replace(old, new, 1)}) if not held]
        turned.update({meant}.intersection(got))
        bad += meant not in got
        print(f"{'red ' if meant in got else 'FAIL'} {name}: {'; '.join(got) or 'every case holds'}")
    if args and set(names) != turned:
        bad += 1
        print(f"FAIL no change turns these red: {'; '.join(n for n in names if n not in turned)}")
    print(f"test-builder-paths.py: {'FAIL' if bad else 'every case holds'}")
    return bool(bad)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
