#!/usr/bin/env python3
"""test-builder-paths.py [--mutants]

An image for people names neither its builder nor where it was built, and has no secret of the test account. What
tools/build.sh does for that is taken out of it here and driven: the names it gives to compilers, no_builder_paths,
the two ways into the pool, and the look at the end that lets the pool's record say `builder-paths=none` and
`test-secrets=none`. A stand-in for stratum-fs keeps the pool as a directory. What cannot be driven here is read in
the script, where a form that is not known is refused.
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
RECORD = "builder-paths=none\ntest-secrets=none\n"
TOOLCHAINS = {name: f"cmake/Toolchain-aarch64-{name}.cmake" for name in ("pouch", "pouch-cxx", "userspace")}
FILES = {"sh": "tools/build.sh", "wrapper": "tools/pouch-clang", "check": "tools/check-builder-paths.py", **TOOLCHAINS, **{path: path for path in SECRETS}}
FS = '''#!/bin/sh
case "$3" in
write) [ "$4" != /refuse ] || exit 1; mkdir -p "$POOL$(dirname "$4")" && cat > "$POOL$4" ;;
put) mkdir -p "$POOL$5" && cp -R "$4/." "$POOL$5" ;;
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
        # A python3 that looks for itself in the home it is started from would find nothing in this one.
        self.put("bin/python3", '#!/bin/sh\nexec "$PYTHON" "$@"\n', 0o755)
        self.names = cut(sh, '\nHOME_REAL="', "\nrust_source_names() {")[:-len("rust_source_names() {")] + cut(sh, "\nrust_source_names() {", "\n}\n")
        self.look = cut(sh, "\nno_builder_paths() {", "\n}\n")
        self.sysroot = cut(sh, "\nsysroot_is_stale() {", "\n}\n")
        self.sysroot_says = cut(sh, "\n    printf '%s\\n' \"${SOURCE_NAMES[", '.source-names"\n')
        ways = cut(sh, "\n    pool_put() {", "\n    }\n") + cut(sh, "\n    pool_write() {", "\n    }\n")
        place = cut(sh, '\n    local pool_files="', 'mkdir -p "$pool_files"\n').replace("local ", "")
        end = cut(sh, "\n    no_builder_paths \"the pool's single files\"", "test-secrets=none\\n' >> \"$BUILD_DIR/pool-contents\"\n")
        self.pool_first, self.pool_last = place + ways, end

    def put(self, name, text, mode=0o644):
        p = os.path.join(self.repo, name)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "w") as f:
            f.write(text)
        os.chmod(p, mode)
        return p

    def bash(self, what, body, first_start="OFF", f=""):
        """(exit, all that was said, the pool, the pool's record, are the copies there); each run has a build
        directory of its own. No path is written into the script, since a directory may have any name."""
        b = tempfile.mkdtemp(prefix="b.", dir=self.top)
        pool, contents = os.path.join(b, "pool"), os.path.join(b, "pool-contents")
        os.mkdir(pool)
        script = ("set -euo pipefail\nledger() { echo \"LEDGER $*\"; }\nstratum_fs_bin=$REPO_ROOT/fs sock_path=s\n"
                  "stratumd_pid=$(sh -c 'sleep 20 > /dev/null 2>&1 & echo $!')\ntrap 'kill $stratumd_pid 2> /dev/null || true' EXIT\n"
                  + self.names + self.look + what + "\n" + body + "\n")
        env = {"PATH": os.path.join(self.repo, "bin") + ":" + os.environ["PATH"], "PYTHON": sys.executable, "PYTHONDONTWRITEBYTECODE": "1",
               "HOME": self.home, "REPO_ROOT": self.repo, "BUILD_DIR": b, "B": b, "POOL": pool, "F": f,
               "first_start": first_start, "LC_ALL": "C", "TMPDIR": self.top}
        p = subprocess.run(["bash", "-c", script], env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=60)
        has = sorted("/" + os.path.relpath(os.path.join(d, name), pool) for d, _, names in os.walk(pool) for name in names)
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


def read(sh):
    """[(name, a function that says (held, what was seen))] for what is read in the script, its long lines joined."""
    lines = re.sub(r"\s*\\\n\s*", " ", re.sub(r"(?m)^\s*#.*\n", "", sh)).splitlines()
    whole = "\n".join(lines)
    fs = re.compile(r'"\$stratum_fs_bin" -s "\$sock_path"\s+(\w+)')
    into = sorted(v for v in fs.findall(whole) if v not in ("sync", "read", "readlink", "stat", "mkdir", "chmod"))
    odd = [x for x in lines if "stratum_fs_bin" in fs.sub("", x) and not re.match(r"\s*(local stratum_fs_bin=|(if )?\[\[ (! )?-[fx] |echo [^|]*$)", x)]
    calls = [x for x in lines if re.search(r"\bpool_(put|write)\b(?!\(\) \{)", x)]
    loose = [x for x in calls if not re.search(r"\bpool_(put|write) [^|]*\|\| \{ [^}]*exit 1; \}$", x)]
    # A linker gets objects and no source, so it has no use for the names.
    compilers = [x for x in lines if "--target=aarch64-thylacine" in x and (" -c " in x or ".o" not in x)]
    nameless = [x for x in compilers if "SOURCE_NAMES[" not in x and 'CFLAGS="$musl_cflags"' not in x]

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
        ("the ramfs is looked at, and next packed", next_to(
            'no_builder_paths "the ramfs" "$ramfs_src" || exit 1', 'python3 "$REPO_ROOT/tools/mkcpio.py" "$ramfs_src" "$ramfs_out"')),
        ("who logs in with it stays out of an image for people", next_to(
            'local with_password=" jit-prover legate-prover "', 'for bin in "${usr_rs_bins[@]}"; do',
            '[[ "$first_start" != ON || "$with_password" != *" $bin "* ]] || continue')),
        ("nothing that can fail stands between stratumd and its trap", next_to("local stratumd_pid=$!", 'trap "kill -TERM $stratumd_pid')),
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

    def sysroot():
        """Made here, then asked of: by the same tree, by the same without links, with another name, and without its note."""
        body = ('sysroot=$BUILD_DIR/sysroot; mkdir -p "$sysroot/lib"; touch "$sysroot"/lib/lib{c,clang_rt.builtins,clang_rt.builtins_pic}.a\n'
                'export POUCH_CC=/none; ask() { if sysroot_is_stale; then echo "$1 stale"; else echo "$1 fresh"; fi; }\n'
                + b.sysroot_says + 'touch "$sysroot/.complete"; ask same\nHOME=$HOME_REAL REPO_ROOT=$REPO_REAL\n' + b.names + "ask moved\n"
                'SOURCE_NAMES[3]="${SOURCE_NAMES[3]}s"; ask renamed; ' + b.names + 'rm "${sysroot:?}/.source-names"; ask none')
        out = b.bash(b.sysroot, body)[1]
        return out.splitlines() == ["same fresh", "moved fresh", "renamed stale", "none stale"], out
    # As the bakes do it: a file made for this, written, and gone before anybody looks at the end.
    gone = 'echo fine > "$B/tmp"; pool_write /lib/a < "$B/tmp"; rm "${B:?}/tmp"; echo word | pool_write /version'
    named = gone + '; printf "x %s y" "$HOME/a.c" | pool_write /etc/b'
    late = 'printf "x %s y" "$HOME/a.c" | pool_write /etc/late || { echo "not written"; exit 9; }'
    return (b, outside), [
        ("clang is told both names, in both spellings", clang), ("rustc too", rust), ("tools/pouch-clang too", pouch),
        *((f"{path} too", toolchain(path)) for path in TOOLCHAINS.values()),
        ("a sysroot with the same names is kept", sysroot),
        ("nothing of the builder, for people", look(b, "/opt", "ON", 0, "none says")),
        ("nothing of the builder, for a developer", look(b, "/opt", "OFF", 0, "none says")),
        ("the home, for people", look(b, b.home, "ON", 7, "REFUSED")), ("the home, for a developer", look(b, b.home, "OFF", 0, "LEDGER the thing: NAMES")),
        ("the home without links", look(b, b.real, "ON", 7, "REFUSED")), ("a tree outside the home", look(outside, outside.repo, "ON", 7, "REFUSED")),
        ("the same without links", look(outside, outside.repo_real, "ON", 7, "REFUSED")),
        ("a test account's password, for people", look(b, word, "ON", 7, "REFUSED")), ("the same, for a developer", look(b, word, "OFF", 0, "none says")),
        ("its imperium key, for people", look(b, key, "ON", 7, "REFUSED")), ("they are the ones that joey gives it", secrets),
        ("what is not there, for people", look(b, "", "ON", 7, "NOT LOOKED AT")), ("what is not there, for a developer", look(b, "", "OFF", 7, "NOT LOOKED AT")),
        ("a tree goes into the pool", tree("ON", "fine", 0, ["/lib/x/lib/a"])), ("one with a path does not, for people", tree("ON", b.home + "/a", 7, [])),
        ("nor by a link", tree("ON", b.home + "/a", 7, [], True)), ("and does for a developer", tree("OFF", b.home + "/b", 0, ["/lib/x/lib/a"])),
        ("single files whose sources are gone", single("ON", gone, 0, ["/lib/a", "/version"], RECORD)),
        ("a developer's pool says nothing of it", single("OFF", gone, 0, ["/lib/a", "/version"], "")),
        ("a path in a single file, for people", single("ON", named, 1, ["/etc/b", "/lib/a", "/version"], "", "pool-files/etc/b")),
        ("a path in a single file, for a developer", single("OFF", named, 0, ["/etc/b", "/lib/a", "/version"], "", "LEDGER")),
        ("a path in its name in the pool", single("ON", 'echo a | pool_write "$HOME/b"', 1, [b.home + "/b"], "", "REFUSED")),
        ("a write that fails is told", single("ON", 'echo a | pool_write /refuse || { echo "not written"; exit 9; }', 9, [], "", "not written")),
        ("a write behind the look at the end", single("ON", gone, 9, ["/lib/a", "/version"], RECORD, "not written", late)),
        *read(files["sh"]),
    ]


LOOK_AT_THE_END = """    no_builder_paths "the pool's single files" "$pool_files" ||"""
LOOK_AT_THE_RAMFS = '    no_builder_paths "the ramfs" "$ramfs_src" || exit 1\n'
MUTANTS = [  # (name, which file, from, to, the case that is meant)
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
    ("the copy is not kept", "sh", 'cat > "$pool_files$1" \\\n            && "$stratum_fs_bin" -s "$sock_path" write "$1" < "$pool_files$1"',
     '"$stratum_fs_bin" -s "$sock_path" write "$1"', "a path in a single file, for people"),
    ("a failed write is not told", "sh", 'write "$1" < "$pool_files$1"\n', 'write "$1" < "$pool_files$1" || true\n', "a write that fails is told"),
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
    ("a developer's image is refused with it", "sh", '    [[ "$first_start" != ON ]] || text=(', "    text=(", "the same, for a developer"),
    ("the account gets another password", "usr/joey/joey.c", 'DEV_MICHAEL_PASS "', 'DEV_MICHAEL_PASS "x', "they are the ones that joey gives it"),
    ("and another key", "usr/joey/joey.c", 'key[] = "imperium', 'key[] = "x', "they are the ones that joey gives it"),
    ("another key is looked for", "sh", " --text imperium-key-michael-v1", " --text another", "they are the ones that joey gives it"),
    ("one of the two is not looked for", "sh", '${text[@]+"${text[@]}"}', '${text[@]+"${text[@]:0:2}"}', "its imperium key, for people"),
    ("the record says one thing alone", "sh", "'builder-paths=none\\ntest-secrets=none\\n'", "'test-secrets=none\\n'", "single files whose sources are gone"),
    ("a prover with it is staged for people", "sh", '" jit-prover legate-prover "', '" jit-prover "', "who logs in with it stays out of an image for people"),
    ("the kernel is not looked at", "sh", '    no_builder_paths "the kernel" "$KERNEL_BUILD/thylacine.bin" || exit 1\n', "", "the kernel is looked at, and next said whom it is for"),
    ("the ramfs is not looked at", "sh", LOOK_AT_THE_RAMFS, "", "the ramfs is looked at, and next packed"),
    ("a file comes behind the look at the ramfs", "sh", LOOK_AT_THE_RAMFS, LOOK_AT_THE_RAMFS + '    cp x "$ramfs_src/bin/"\n', "the ramfs is looked at, and next packed"),
    ("a step between stratumd and its trap", "sh", "    local stratumd_pid=$!\n", '    local stratumd_pid=$!\n    mkdir -p "$BUILD_DIR/more"\n', "nothing that can fail stands between stratumd and its trap"),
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
