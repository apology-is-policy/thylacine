#!/usr/bin/env python3
"""test-build-inputs.py: tools/build.sh builds again what was built from something else.

A record of what a program is made of is worth as much as the build that writes it: one that takes yesterday's C library, a library
of another recipe, another compiler's objects or an option of another day says "this tree's" of a program that is not. Here the
functions run over a small copy of what they read, with stand-ins for clang, cmake and ninja that write down what they are asked:

  the sysroot          is stale for another byte in its sources, its series or its recipes, whatever the files' dates say, and
                       takes a changed system call header by a copy;
  the C++ runtime      is stale for another recipe, another compiler and another byte in its sources;
  a library's stamp    changes with its recipe, the settings that it names, the compiler and the sysroot's headers;
  the compiler         is refused when it was built from anything but the base and the series, where a patch of the C++ runtime
                       alone is no part of it, and when the runtime's sources beside it are not the series';
  jsc and the engine   are built over a fresh sysroot, configured afresh, in a directory that no other compiler wrote in, and
                       recorded only when the tree stood still.
"""
import hashlib, os, re, shutil, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = open(os.path.join(ROOT, "tools/build.sh")).read()
SOURCES = {"third_party/musl/a.c": "musl\n", "third_party/compiler-rt/builtins/a.c": "rt\n", "third_party/libsodium/a.c": "sodium\n",
           "third_party/mesa-gl-headers/GL/gl.h": "gl\n", "usr/lib/pouch/patches/0001-a.patch": "one\n", "usr/lib/pouch/patches/series": "0001-a.patch\n",
           "usr/lib/pouch/compiler-rt/t.c": "ours\n", "usr/lib/pouch/README.md": "words\n", "usr/lib/libt/include/thyla/syscall.h": "#define SYS_A 1\n",
           "usr/lib/thylajit/thyla/jit.h": "jit\n", "usr/ports/webkit/patches/0001-p.patch": "port\n", "usr/ports/webkit/nogl/mknogl.py": "x = 1\n",
           "usr/ports/webkit/tests/page.html": "<!doctype html>\n", "usr/ports/webkit/sunspider-run.js": "1\n", "third_party/zlib/z.c": "z\n",
           "cmake/Toolchain-aarch64-pouch.cmake": "a\n", "cmake/Toolchain-aarch64-pouch-cxx.cmake": "b\n", "cmake/Platform/Thylacine.cmake": "c\n",
           "tools/pouch-clang": "d\n", "tools/pouch-ld": "e\n"}
SYSROOT = ["files_sum", "recipe_text", "sysroot_made_of", "sysroot_is_stale"]
RUNTIME = SYSROOT + ["fork_compiler_sum", "runtime_sources_sum", "libcxx_made_of", "libcxx_is_stale", "need_cxx_sysroot"]
PARTS = re.search(r"^RUNTIME_SOURCES=\( (.*) \)$", BUILD, re.M)[1].split()
COMPILER = ["webkit_series_tree", "fork_llvm_base", "fork_compiler_ok"]
ENGINE = RUNTIME + COMPILER + ["webkit_made_of", "webkit_stage_record", "webkit_staged", "webkit_stage_fits", "webkit_build_dir", "stage_jsc_runner", "build_jsc", "build_webkit"]
IDENTITY = {"GIT_AUTHOR_NAME": "t", "GIT_AUTHOR_EMAIL": "t@example.invalid", "GIT_COMMITTER_NAME": "t", "GIT_COMMITTER_EMAIL": "t@example.invalid",
            "GIT_CONFIG_GLOBAL": "/dev/null", "GIT_CONFIG_SYSTEM": "/dev/null"}
# What build_webkit asks for before the engine, each noted in the order in which it was asked.
LIBRARIES = "icu:build_icu libpng: libjpeg-turbo: libwebp:build_libwebp libxml2:build_libxml2 freetype: harfbuzz: fontconfig:build_fontconfig sqlite:build_sqlite openssl: libpsl: curl:build_curl nogl:build_nogl"
STANDINS = {
    "cmake": '#!/bin/bash\necho "cmake $*" >> "$LOG"\nwhile [ $# -gt 0 ]; do [ "$1" = -B ] && B=$2; shift; done\nmkdir -p "$B/bin"\n',
    "ninja": '#!/bin/bash\necho "ninja $*" >> "$LOG"\n[ -z "$MEANWHILE" ] || echo more >> "$MEANWHILE"\nwhile [ $# -gt 0 ]; do [ "$1" = -C ] && B=$2; P=$1; shift; done\n'
             '[ "$P" = jsc ] || P=pagepaint\necho "built $P" > "$B/bin/$P"\n',
    "llvm-strip": '#!/bin/bash\n[ "$1" = -o ] && { echo stripped; cat "$3"; } > "$2"\n', "unifdef": "#!/bin/sh\n", "gperf": "#!/bin/sh\n"}


def function(text, name):
    return re.search(rf"^{name}\(\) \{{\n.*?^\}}\n", text, re.S | re.M)[0]


class Tree:
    """A small tree with a sysroot, a compiler and a library stage, all of them its own."""

    def __init__(self, where):
        self.at, self.build, self.fork, self.bin, self.log = where, f"{where}/build", f"{where}/llvm", f"{where}/bin", f"{where}/log"
        for path, text in SOURCES.items():
            self.write(path, text)
        self.write("tools/build.sh", BUILD)
        self.write("tools/build-manifest.toml", '[fork.llvm]\nbase       = "base"\n')
        for name, text in STANDINS.items():
            self.write(f"bin/{name}", text, 0o755)
        # The compiler's source is a base and a series, and the compiler names the commit that has both.
        git = lambda *a: subprocess.run(["git", "-C", self.fork, *a], check=True, capture_output=True, text=True, env={**os.environ, **IDENTITY}).stdout.strip()
        self.write("llvm/f.txt", "one\n")
        for part in PARTS:
            self.write(f"llvm/{part}/CMakeLists.txt", "x\n", date=1000000000)
        git("init", "-q", "-b", "main"); git("add", "."); git("commit", "-q", "-m", "base"); git("tag", "base")
        self.write("llvm/f.txt", "one\ntwo\n")
        self.write("usr/ports/llvm/patches/0001-two.patch", git("diff") + "\n")
        git("commit", "-q", "-a", "-m", "two")
        self.commit, self.git = git("rev-parse", "HEAD"), git
        self.clang()
        self.sysroot()

    def write(self, path, text, mode=None, date=None):
        path = f"{self.at}/{path}"
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w") as f:
            f.write(text)
        if mode:
            os.chmod(path, mode)
        if date:
            os.utime(path, (date, date))

    def read(self, path):
        return open(f"{self.at}/{path}").read()

    def clang(self, commit=None, more=""):
        for name in ("clang", "clang++"):
            self.write(f"llvm/build/bin/{name}", f"#!/bin/sh\n{more}echo 'clang version 22.1.8 (https://example.invalid/llvm.git {commit or self.commit})'\n", 0o755)

    def sysroot(self):
        for name in ("lib/libc.a", "lib/libc.so", "lib/libclang_rt.builtins.a", "lib/libclang_rt.builtins_pic.a", "lib/libc++.a", "include/c++/v1/__config_site", "include/stdio.h", ".complete"):
            self.write(f"build/sysroot/{name}", "x\n")
        shutil.copytree(f"{self.at}/usr/lib/libt/include/thyla", f"{self.build}/sysroot/include/thyla", dirs_exist_ok=True)
        r = self.run('printf "%s\\n" "${SOURCE_NAMES[*]##*=}" > "$BUILD_DIR/sysroot/.source-names"; sysroot_made_of > "$BUILD_DIR/sysroot/.made-of"; libcxx_made_of > "$BUILD_DIR/sysroot/.libcxx-made-of"')
        assert r.returncode == 0 and not r.stderr, r

    def run(self, what, functions=RUNTIME, stubs="", **env):
        text = self.read("tools/build.sh")
        pins = "\n".join(re.findall(r'^(?:WEBKIT_PIN="|[A-Z]+_SHA256="|RUNTIME_SOURCES=).*$', text, re.M))
        head = f"set -euo pipefail\nSOURCE_NAMES=(-fx=/build)\nLLVM_PREFIX={self.at}\n{pins}\nledger() {{ echo \"ledger: $*\"; }}\n"
        env = {**os.environ, **IDENTITY, "PATH": f"{self.bin}:{os.environ['PATH']}", "REPO_ROOT": self.at, "BUILD_DIR": self.build, "LLVMFORK": self.fork,
               "WEBKITFORK": f"{self.at}/webkit", "LOG": self.log, "MEANWHILE": "", **env}
        env.pop("POUCH_CC", None), env.pop("POUCH_CXX", None)
        return subprocess.run(["/bin/bash", "-c", head + "".join(function(text, f) for f in functions) + stubs + "\n" + what], cwd="/", capture_output=True, text=True, env=env)


def recipe(name, new="    local other=1\n"):
    return lambda t: t.replace(function(t, name), function(t, name).replace("{\n", "{\n" + new, 1))


def stale(d):
    """The sysroot and the C++ runtime: (what was changed, is the sysroot stale, is the runtime)."""
    t = Tree(d)
    ask = 'sysroot_is_stale && echo sysroot || true; libcxx_is_stale && echo runtime || true'
    more = lambda text: text + "more\n"
    sh = "tools/build.sh"
    cases = [("nothing", None, None, ""), ("musl", "third_party/musl/a.c", more, "sysroot"), ("the compiler runtime", "third_party/compiler-rt/builtins/a.c", more, "sysroot"),
             ("libsodium", "third_party/libsodium/a.c", more, "sysroot"), ("a GL header", "third_party/mesa-gl-headers/GL/gl.h", more, "sysroot"),
             ("a patch of the C library", "usr/lib/pouch/patches/0001-a.patch", more, "sysroot"), ("a patch left out", "usr/lib/pouch/patches/series", lambda _: "#0001-a.patch\n", "sysroot"),
             ("our compiler runtime", "usr/lib/pouch/compiler-rt/t.c", more, "sysroot"), ("a readme", "usr/lib/pouch/README.md", more, ""),
             ("the sysroot's recipe", sh, recipe("build_sysroot"), "sysroot"), ("the loader's recipe", sh, recipe("build_libc_shared"), "sysroot"),
             ("libsodium's recipe", sh, recipe("build_libsodium"), "sysroot"), ("a comment in the recipe", sh, recipe("build_sysroot", "    # words\n"), ""),
             ("the C++ runtime's recipe", sh, recipe("build_libcxx"), "runtime"), ("another function", sh, recipe("build_jsc"), "")]
    out = []
    for name, path, edit, want in cases:
        # Older than everything that was built: only the content can tell.
        if path:
            was = t.read(path)
            assert edit(was) != was, name
            t.write(path, edit(was), date=1000000000)
        r = t.run(ask)
        out.append((f"{name} changed: {want or 'nothing'} is stale", r.returncode == 0 and r.stdout.split() == want.split() and not r.stderr, r))
        if path:
            # The same bytes with a new date are the same.
            t.write(path, was)
            r = t.run(ask)
            out.append((f"{name} as it was, with a new date: nothing is stale", r.returncode == 0 and not r.stdout and not r.stderr, r))
    t.clang(more=": another build of it\n")
    r = t.run(ask)
    out.append(("another compiler: the runtime is stale", r.stdout.split() == ["runtime"], r))
    t.clang()
    # The runtimes that are configured, the project that configures them, the helpers of cmake that it takes, and the headers that libc++ has from libc.
    named = re.search(r'-DLLVM_ENABLE_RUNTIMES="([^"]*)"', function(BUILD, "build_libcxx"))[1].split(";")
    out.append(("every part that the runtime is built from is one of its sources", len(named) == 3 and sorted(PARTS) == sorted([*named, "runtimes", "cmake", "llvm/cmake", "libc"]), (named, PARTS)))
    for part in PARTS:
        t.write(f"llvm/{part}/CMakeLists.txt", "y\n", date=1000000000)
        r = t.run(ask)
        out.append((f"another byte in {part}, with an old date: the runtime is stale", r.stdout.split() == ["runtime"] and not r.stderr, r))
        t.write(f"llvm/{part}/CMakeLists.txt", "x\n", date=4000000000)
        r = t.run(ask)
        out.append((f"{part} as it was, with a new date: nothing is stale", r.returncode == 0 and not r.stdout and not r.stderr, r))
    t.write("llvm/libcxx/new.cpp", "x\n", date=1000000000)
    r, record = t.run(ask), t.run("libcxx_made_of")
    out.append(("a new file of the runtime that nobody committed: it is stale", r.stdout.split() == ["runtime"], r))
    t.git("add", "libcxx/new.cpp"); t.git("commit", "-q", "-m", "new")
    r = t.run("libcxx_made_of")
    out.append(("the same file, committed: the same runtime", r.returncode == 0 and r.stdout == record.stdout and "sources " in r.stdout, (record, r)))
    t.git("reset", "-q", "--hard", t.commit)
    t.write("llvm/clang/a.cpp", "x\n")
    r = t.run(ask)
    out.append(("a new file of the compiler: the runtime is what it was", r.returncode == 0 and not r.stdout and not r.stderr, r))
    os.remove(f"{t.fork}/clang/a.cpp")
    os.rename(f"{t.fork}/.git", f"{t.at}/git")
    r = t.run("libcxx_made_of > /dev/null || echo refused")
    out.append(("sources that cannot be read are no record", r.stdout.split() == ["refused"] and "could not be read" in r.stderr, r))
    os.rename(f"{t.at}/git", f"{t.fork}/.git")
    os.remove(f"{t.build}/sysroot/.made-of")
    r = t.run(ask)
    out.append(("a sysroot without a record is stale", r.stdout.split() == ["sysroot"], r))
    t.sysroot()
    # A changed header arrives, one that is gone goes, and the library stays as it is.
    before = os.stat(f"{t.build}/sysroot/lib/libc.a").st_mtime_ns
    t.write("usr/lib/libt/include/thyla/syscall.h", "#define SYS_A 2\n")
    t.write("build/sysroot/include/thyla/gone.h", "old\n")
    r = t.run(ask)
    out.append(("a system call header is copied, and nothing is built for it", not r.stdout and not r.stderr and os.listdir(f"{t.build}/sysroot/include/thyla") == ["syscall.h"]
                and t.read("build/sysroot/include/thyla/syscall.h") == "#define SYS_A 2\n" and os.stat(f"{t.build}/sysroot/lib/libc.a").st_mtime_ns == before, r))
    os.rename(f"{t.at}/third_party/libsodium", f"{t.at}/away")
    r = t.run(ask)
    out.append(("a source that is gone makes it stale, with a word", "sysroot" in r.stdout and "could not be read" in r.stderr, r))
    return out


def stamps(d):
    """recipe_sum: what a library's stage is asked for."""
    t = Tree(d)
    names = {"build_openssl": "build_openssl", "build_curl": "build_curl", "cmake": "cmake_lib build_libpng", "meson": "meson_tool meson_lib build_freetype", "build_icu": "build_icu"}
    ask = "".join(f'echo "{n} $(recipe_sum {args})"\n' for n, args in names.items())
    sums = lambda: t.run(ask, RUNTIME + ["recipe_sum"])
    first, sh, out = sums(), "tools/build.sh", []
    same = lambda r: [a.split()[0] for a, b in zip(first.stdout.splitlines(), r.stdout.splitlines()) if a != b]
    out.append(("every stamp is a sum of its own", first.returncode == 0 and len(set(re.findall(r" ([0-9a-f]{64})\n", first.stdout))) == len(names), first))
    setting = lambda name: lambda text: re.sub(rf"^{name}=\( ", f"{name}=( --other ", text, flags=re.M)
    for name, path, edit, want in [
            ("OpenSSL's options", sh, setting("OPENSSL_OPTIONS"), ["build_openssl"]), ("curl's options", sh, setting("CURL_OPTIONS"), ["build_curl"]),
            ("FreeType's options", sh, setting("FT_OPTIONS"), ["meson"]), ("how a cmake library is built", sh, recipe("cmake_lib"), ["cmake"]),
            ("how a meson library is built", sh, recipe("meson_lib"), ["meson"]), ("libpng's recipe", sh, recipe("build_libpng"), ["cmake"]),
            ("ICU's recipe", sh, recipe("build_icu"), ["build_icu"]), ("a comment", sh, recipe("build_icu", "    # words\n"), []),
            ("a header of the C library", "build/sysroot/include/stdio.h", lambda _: "y\n", list(names)),
            ("a system call header", "build/sysroot/include/thyla/syscall.h", lambda _: "y\n", []),
            ("the compiler", "llvm/build/bin/clang++", lambda text: text + ":\n", list(names))]:
        was = t.read(path)
        assert edit(was) != was, name
        t.write(path, edit(was))
        r = sums()
        out.append((f"{name}: {', '.join(want) or 'no'} stamp changes", r.returncode == 0 and same(r) == want, (same(r), r)))
        t.write(path, was)
    shutil.copytree(t.build, f"{d}/elsewhere")
    r = t.run(ask, RUNTIME + ["recipe_sum"], BUILD_DIR=f"{d}/elsewhere")
    out.append(("a build directory in another place has the same stamps", r.stdout == first.stdout, r))
    r = t.run('x="$(recipe_sum build_icu build_nothing)" || exit 3; echo went on', RUNTIME + ["recipe_sum"])
    out.append(("a recipe that is not there is no stamp", r.returncode == 3 and "build_nothing" in r.stderr, r))
    # Each function that writes a stamp asks for its own recipe, and stops when there is no answer.
    writers = [f for f in re.findall(r"^([a-z_0-9]+)\(\) \{$", BUILD, re.M) if re.search(r"(?m)^    local .*want_stamp=", function(BUILD, f)) and "/pouch/" in function(BUILD, f)]
    lacking = [f for f in writers if not re.search(rf'recipe="\$\(recipe_sum [^)]*\b(?:{f}\b|{f} "\$\{{FUNCNAME\[1\]\}}")[^)]*\)" \|\| exit 1', function(BUILD, f)) or "$recipe" not in function(BUILD, f)]
    out.append((f"every library asks for its recipe ({len(writers)} do)", len(writers) >= 8 and not lacking, lacking))
    return out


def compiler(d):
    """fork_compiler_ok: only the base with the series is this tree's compiler."""
    t, out = Tree(d), []

    def asked(name, want):
        r = t.run('why="$(fork_compiler_ok "$LLVMFORK")" && echo fits || echo "no: $why"', COMPILER)
        out.append((f"{name}: {want}", r.stdout.startswith(want), r))
    asked("the base with the series", "fits")
    t.clang(commit=t.git("rev-parse", "base"))
    asked("the base without it", "no: its clang++ was built from")
    t.clang(commit="0" * 40)
    asked("a commit that is not there", "no: it does not hold")
    t.write("llvm/build/bin/clang++", "#!/bin/sh\necho clang version 22.1.8\n", 0o755)
    asked("a compiler that names no commit", "no: its clang++ does not name")
    t.write("llvm/build/bin/clang++", "#!/bin/sh\nexit 1\n", 0o755)
    asked("a compiler that does not run", "no: its clang++ does not run")
    t.clang()
    patch = t.read("usr/ports/llvm/patches/0001-two.patch")
    t.write("usr/ports/llvm/patches/0001-two.patch", patch.replace("+two", "+three"))
    asked("another series", "no: its clang++ was built from")
    t.write("usr/ports/llvm/patches/0001-two.patch", patch.replace(" one", " none"))
    asked("a series that does not apply", "no: patch 0001-two.patch does not apply")
    # A patch of the runtime alone, over a compiler that was there before it.
    t.write("usr/ports/llvm/patches/0001-two.patch", patch)
    t.write("llvm/libcxx/CMakeLists.txt", "x\nours\n")
    t.write("usr/ports/llvm/patches/0002-runtime.patch", t.git("diff") + "\n")
    asked("a patch of the runtime that lies in the fork", "fits")
    t.git("commit", "-q", "-a", "-m", "runtime")
    asked("the same one, committed", "fits")
    t.write("llvm/libcxx/CMakeLists.txt", "x\nours\nmore\n")
    asked("a runtime with more than the series", "no: the C++ runtime's sources in it are not base with usr/ports/llvm/patches: libcxx/CMakeLists.txt")
    t.write("llvm/libcxx/CMakeLists.txt", "x\n")
    asked("a runtime without its patch", "no: the C++ runtime's sources in it are not")
    t.git("checkout", "-q", "libcxx/CMakeLists.txt")
    t.write("llvm/f.txt", "one\ntwo\nthree\n")
    t.write("usr/ports/llvm/patches/0003-three.patch", t.git("diff") + "\n")
    asked("a patch of the compiler that it was not built with", "no: its clang++ was built from")
    t.git("commit", "-q", "-a", "-m", "three")
    t.clang(commit=t.git("rev-parse", "HEAD"))
    asked("the compiler built again with it", "fits")
    return out


def engine(d):
    """build_jsc and build_webkit with stand-ins: what they build over, in which directory, and what they say of it."""
    out = []
    lists = " ".join(p.split(":")[0] for p in LIBRARIES.split())
    stubs = ('webkit_jobs() { echo 1; }\nwebkit_checkout_ok() { return 0; }\nwebkit_program_ok() { grep -q "^built" "$2"; }\nstage_jsc_bench() { mkdir -p "$2/sunspider"; echo one > "$2/sunspider/LIST"; echo 1 > "$2/sunspider/one.js"; }\n'
             'build_sysroot() { echo sysroot >> "$LOG"; sysroot_made_of > "$BUILD_DIR/sysroot/.made-of"; rm -f "$BUILD_DIR/sysroot/lib/libc++.a"; }\n'
             'build_libcxx() { if sysroot_is_stale; then build_sysroot; fi; echo runtime >> "$LOG"; echo x > "$BUILD_DIR/sysroot/lib/libc++.a"; libcxx_made_of > "$BUILD_DIR/sysroot/.libcxx-made-of"; }\n'
             + "".join(f'{p.split(":")[1]}() {{ echo {p.split(":")[1]} >> "$LOG"; }}\n' for p in LIBRARIES.split() if p.split(":")[1]))
    for program, build, bdir in (("jsc", "build_jsc", "jsc"), ("pagepaint", "build_webkit", "webkit")):
        t = Tree(f"{d}/{program}")
        for lib in lists.split():
            os.makedirs(f"{t.build}/pouch/{lib}/stage/lib")
        t.write("build/pouch/icu/stage/lib/libicuuc.a", "x\n")
        t.write("webkit/Source/WebKit/CMakeLists.txt", "x\n")
        t.write("webkit/Source/ThirdParty/skia/CMakeLists.txt", "x\n")
        record, stamp = f"build/webkit/stage/{program}.made-of", f"build/webkit/stage/{program}"

        def go(**env):
            open(t.log, "w").close()
            r = t.run(build, ENGINE, stubs, **env)
            return r, open(t.log).read().splitlines()

        def say(name, ok, saw):
            out.append((f"{program}: {name}", ok, saw))

        def fits(**env):
            return t.run(f"webkit_staged {program} && echo fits", ENGINE, stubs, **env).stdout.strip() == "fits"
        r, log = go()
        kinds = [l.split()[0] for l in log]
        say("a fresh sysroot is taken as it is", r.returncode == 0 and "sysroot" not in kinds and "runtime" not in kinds and kinds[0] == "build_icu", (r, log))
        say("it is configured afresh", [l for l in log if l.startswith("cmake")][0].startswith("cmake --fresh ") and kinds.count("cmake") == 1, log)
        own = hashlib.sha256(open(f"{t.at}/{stamp}", "rb").read()).hexdigest()
        say("its record ends with its own sum", t.read(record).splitlines()[-1] == f"program {own}" and fits(), t.read(record))
        t.write(f"build/pouch/{bdir}/kept", "x\n")
        go(WEBKIT_FORCE="1")
        say("the same compiler goes on in its directory", os.path.exists(f"{t.build}/pouch/{bdir}/kept"), "")

        t.write("usr/lib/pouch/patches/0001-a.patch", "changed\n", date=1000000000)
        say("a changed C library makes it another tree's", not fits(), "")
        r, log = go()
        kinds = [l.split()[0] for l in log]
        say("then the sysroot and the runtime come first", r.returncode == 0 and kinds[:3] == ["sysroot", "runtime", "build_icu"] and fits(), (r, log))

        t.clang(more=": another build of it\n")
        r, log = go(WEBKIT_FORCE="1")
        say("another compiler gets an empty directory and a new runtime", r.returncode == 0 and not os.path.exists(f"{t.build}/pouch/{bdir}/kept") and log[0] == "runtime", (r, log))

        r, log = go(WEBKIT_CMAKE_ARGS="-DENABLE_JIT=OFF")
        say("an option of the day is asked for, and stays in the record", r.returncode == 0 and any("-DENABLE_JIT=OFF" in l for l in log) and "arguments -DENABLE_JIT=OFF" in t.read(record)
            and not fits() and fits(WEBKIT_CMAKE_ARGS="-DENABLE_JIT=OFF"), (r, log))
        r, log = go()
        say("without it the program is built again, and without it", r.returncode == 0 and any(l.startswith("cmake --fresh") for l in log) and not any("ENABLE_JIT=OFF" in l for l in log) and fits(), (r, log))

        r, log = go(WEBKIT_FORCE="1", MEANWHILE=f"{t.at}/usr/ports/webkit/patches/0001-p.patch")
        say("a tree that changed meanwhile has no program", r.returncode == 1 and "changed while" in r.stderr and not os.path.exists(f"{t.at}/{record}"), r)
        r, log = go()
        say("and has one after the next build", r.returncode == 0 and fits(), r)

        t.clang(commit=t.git("rev-parse", "base"))
        r, log = go(WEBKIT_FORCE="1")
        say("a compiler of another source builds nothing", r.returncode == 1 and "is not this tree's" in r.stderr and not log, (r, log))
    return out


def told(saw):
    """What a case saw, without the script that was run."""
    if isinstance(saw, subprocess.CompletedProcess):
        return f"exit {saw.returncode}, {saw.stdout[-300:]!r}, {saw.stderr[-500:]!r}"
    return "; ".join(map(told, saw)) if isinstance(saw, tuple) else str(saw)[-500:]


def main():
    red = 0
    with tempfile.TemporaryDirectory() as d, ThreadPoolExecutor(4) as pool:
        for part in [pool.submit(f, f"{d}/{f.__name__}") for f in (stale, stamps, compiler, engine)]:
            for name, ok, saw in part.result():
                red += not ok
                print(("ok   " if ok else "RED  ") + name + ("" if ok else f": {told(saw)}"))
    print(f"{red} red")
    sys.exit(1 if red else 0)


if __name__ == "__main__":
    main()
