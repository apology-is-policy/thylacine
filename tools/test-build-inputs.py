#!/usr/bin/env python3
"""test-build-inputs.py: tools/build.sh builds again what was built from something else.

A record of what a program is made of is worth as much as the build that writes it: one that takes yesterday's C library, a library
of another recipe, another compiler's objects or an option of another day says "this tree's" of a program that is not. Here the
functions run over a small copy of what they read, with stand-ins for clang, cmake and ninja that write down what they are asked:

  the sysroot          is stale for another byte in its sources, its series or its recipes, whatever the files' dates say, for
                       another compiler and another switch, and takes a changed system call header by a copy;
  the C++ runtime      is stale for another recipe, another compiler and another byte in its sources;
  a library's stamp    changes with its recipe, the settings that it names, the compiler and the sysroot's headers, and not with
                       a header that another port put beside them later;
  the compiler         is refused when it was built from anything but the base and the series, where a patch of the C++ runtime
                       alone is no part of it, and when the runtime's sources beside it are not the series';
  jsc and the engine   are built over a fresh sysroot, configured afresh, in a directory where nothing was built with another
                       compiler or other libraries, and recorded only when the tree stood still;
  the environment      changes nothing that no record names, and what the caller's shell keeps for other builds, tools, flags and
                       search paths, is gone before the script does anything, with a line that says so.

usage: test-build-inputs.py [PART...]        (stale stamps compiler environment shed jsc boosty; default all)
"""
import hashlib, os, re, shutil, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = open(os.path.join(ROOT, "tools/build.sh")).read()
SOURCES = {"third_party/musl/a.c": "musl\n", "third_party/compiler-rt/builtins/a.c": "rt\n", "third_party/libsodium/a.c": "sodium\n",
           "third_party/mesa-gl-headers/GL/gl.h": "gl\n", "usr/lib/pouch/patches/0001-a.patch": "one\n", "usr/lib/pouch/patches/series": "0001-a.patch\n",
           "usr/lib/pouch/compiler-rt/t.c": "ours\n", "usr/lib/pouch/README.md": "words\n", "usr/lib/libt/include/thyla/syscall.h": "#define SYS_A 1\n",
           "usr/lib/thylajit/thyla/jit.h": "jit\n", "usr/ports/webkit/patches/0001-p.patch": "port\n", "usr/ports/webkit/nogl/mknogl.py": "x = 1\n",
           "third_party/khronos-headers/EGL/egl.h": "egl\n", "usr/boosty/main.cpp": "window\n",
           "usr/ports/sdl2/thylacine/thyla_tap.c": "tap\n", "usr/ports/sdl2/thylacine/thyla_tap.h": "tap\n",
           "usr/ports/webkit/tests/page.html": "<!doctype html>\n", "usr/ports/webkit/tests/linux/there.sh": "exit 0\n", "usr/ports/webkit/tests/linux/window.html": "<!doctype html>\n", "usr/ports/webkit/tests/linux/second.html": "<!doctype html>\n", "usr/ports/webkit/sunspider-run.js": "1\n", "third_party/zlib/z.c": "z\n",
           "cmake/Toolchain-aarch64-pouch.cmake": "a\n", "cmake/Toolchain-aarch64-pouch-cxx.cmake": "b\n", "cmake/Platform/Thylacine.cmake": "c\n",
           "tools/pouch-clang": "d\n", "tools/pouch-ld": "e\n"}
SYSROOT = ["files_sum", "recipe_text", "host_compiler_sum", "fork_compiler_sum", "sysroot_switches", "sysroot_headers_sum", "sysroot_made_of", "sysroot_is_stale"]
RUNTIME = SYSROOT + ["runtime_sources_sum", "libcxx_made_of", "libcxx_is_stale", "need_cxx_sysroot"]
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
             '[ "$P" = jsc ] || P=boosty\necho "built $P" > "$B/bin/$P"\n',
    "clang": "#!/bin/sh\necho 'host clang 1'\n",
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
        r = self.run('printf "%s\\n" "${SOURCE_NAMES[*]##*=}" > "$BUILD_DIR/sysroot/.source-names"; sysroot_made_of > "$BUILD_DIR/sysroot/.made-of"; '
                     'sysroot_headers_sum > "$BUILD_DIR/sysroot/.headers"; libcxx_made_of > "$BUILD_DIR/sysroot/.libcxx-made-of"')
        assert r.returncode == 0 and not r.stderr, r

    def run(self, what, functions=RUNTIME, stubs="", **env):
        text = self.read("tools/build.sh")
        pins = "\n".join(re.findall(r'^(?:WEBKIT_PIN="|[A-Z]+_SHA256="|RUNTIME_SOURCES=).*$', text, re.M))
        head = f"set -euo pipefail\nSOURCE_NAMES=(-fx=/build)\nLLVM_PREFIX={self.at}\n{pins}\nledger() {{ echo \"ledger: $*\"; }}\n"
        clean = {k: v for k, v in os.environ.items() if k not in ("POUCH_CC", "POUCH_CXX", "POUCH_MALLOCNG_DIAG")}
        env = {**clean, **IDENTITY, "PATH": f"{self.bin}:{os.environ['PATH']}", "REPO_ROOT": self.at, "BUILD_DIR": self.build, "LLVMFORK": self.fork,
               "WEBKITFORK": f"{self.at}/webkit", "LOG": self.log, "MEANWHILE": "", **env}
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
             ("the host's compiler", "bin/clang", lambda text: text + "# of another day\n", "sysroot"),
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
    out.append(("another compiler: the runtime is stale, and the sysroot for its libc.so", r.stdout.split() == ["sysroot", "runtime"], r))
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
    os.rename(f"{t.build}/sysroot/.made-of", f"{t.at}/record")
    r = t.run(ask)
    out.append(("and so it is when there is no record either", "sysroot" in r.stdout and "could not be read" in r.stderr, r))
    os.rename(f"{t.at}/away", f"{t.at}/third_party/libsodium")
    os.rename(f"{t.at}/record", f"{t.build}/sysroot/.made-of")
    r = t.run(ask)
    out.append(("with both back nothing is", r.returncode == 0 and not r.stdout and not r.stderr, r))
    r = t.run(ask, POUCH_MALLOCNG_DIAG="1")
    out.append(("the C library's switch makes it stale", r.stdout.split() == ["sysroot"], r))
    r = t.run(ask, POUCH_MALLOCNG_DIAG="0")
    out.append(("switched off by name is switched off", not r.stdout, r))
    for name, path, want in (("record of its headers", ".headers", "sysroot"), ("record", ".made-of", "sysroot"), ("runtime's record", ".libcxx-made-of", "runtime")):
        was = t.read(f"build/sysroot/{path}")
        t.write(f"build/sysroot/{path}", "")
        r = t.run(ask)
        out.append((f"an empty {name} makes it stale", r.stdout.split() == [want], r))
        t.write(f"build/sysroot/{path}", was)
    # The runtime's record is gone, and its sources cannot be read: two empty answers are not the same one.
    os.rename(f"{t.build}/sysroot/.libcxx-made-of", f"{t.at}/record")
    os.rename(f"{t.fork}/.git", f"{t.at}/git")
    r = t.run(ask)
    out.append(("a runtime without a record, from sources that cannot be read, is stale", r.stdout.split() == ["runtime"] and "could not be read" in r.stderr, r))
    os.rename(f"{t.at}/git", f"{t.fork}/.git")
    os.rename(f"{t.at}/record", f"{t.build}/sysroot/.libcxx-made-of")
    os.rename(f"{t.fork}/build", f"{t.at}/compiler")
    r = t.run(ask)
    out.append(("without the fork's compiler both are", r.stdout.split() == ["sysroot", "runtime"], r))
    return out


STAMPS = RUNTIME + ["recipe_sum", "recipe_sum_cxx"]
CXX = ["cmake", "meson", "build_icu"]


def stamps(d):
    """recipe_sum: what a library's stage is asked for."""
    t = Tree(d)
    names = {"build_openssl": "build_openssl", "build_curl": "build_curl", "cmake": "cmake_lib build_libpng", "meson": "meson_tool meson_lib build_freetype", "build_icu": "build_icu"}
    ask = "".join(f'echo "{n} $(recipe_sum{"_cxx" if n in CXX else ""} {args})"\n' for n, args in names.items())
    sums = lambda: t.run(ask, STAMPS)
    first, sh, out = sums(), "tools/build.sh", []
    same = lambda r: [a.split()[0] for a, b in zip(first.stdout.splitlines(), r.stdout.splitlines()) if a != b]
    out.append(("every stamp is a sum of its own", first.returncode == 0 and len(set(re.findall(r" ([0-9a-f]{64})\n", first.stdout))) == len(names), first))
    setting = lambda name: lambda text: re.sub(rf"^{name}=\( ", f"{name}=( --other ", text, flags=re.M)
    for name, path, edit, want in [
            ("OpenSSL's options", sh, setting("OPENSSL_OPTIONS"), ["build_openssl"]), ("curl's options", sh, setting("CURL_OPTIONS"), ["build_curl"]),
            ("FreeType's options", sh, setting("FT_OPTIONS"), ["meson"]), ("how a cmake library is built", sh, recipe("cmake_lib"), ["cmake"]),
            ("how a meson library is built", sh, recipe("meson_lib"), ["meson"]), ("libpng's recipe", sh, recipe("build_libpng"), ["cmake"]),
            ("ICU's recipe", sh, recipe("build_icu"), ["build_icu"]), ("a comment", sh, recipe("build_icu", "    # words\n"), []),
            ("the C library's headers", "build/sysroot/.headers", lambda _: "y\n", list(names)), ("the C++ runtime", "build/sysroot/.libcxx-made-of", lambda _: "y\n", CXX),
            ("the compiler", "llvm/build/bin/clang++", lambda text: text + ":\n", list(names))]:
        was = t.read(path)
        assert edit(was) != was, name
        t.write(path, edit(was))
        r = sums()
        out.append((f"{name}: {', '.join(want) or 'no'} stamp changes", r.returncode == 0 and same(r) == want, (same(r), r)))
        t.write(path, was)
    # The sum of the headers: every one that build_sysroot puts there, but for the system calls'. What a port installs later is asked for by nobody.
    headers = lambda: t.run("sysroot_headers_sum").stdout
    summed = headers()
    for name, path, want in (("a header of the C library", "stdio.h", True), ("one more", "sys/more.h", True), ("a system call header", "thyla/syscall.h", False), ("a header of the C++ runtime", "c++/v1/vector", False)):
        path = f"build/sysroot/include/{path}"
        was = t.read(path) if os.path.exists(f"{t.at}/{path}") else None
        t.write(path, "z\n")
        out.append((f"{name} is {'' if want else 'not '}in the sum of the headers", len(summed) == 65 and (headers() != summed) == want, summed))
        os.remove(f"{t.at}/{path}") if was is None else t.write(path, was)
    t.write("build/sysroot/include/zlib.h", "z\n")
    r = sums()
    out.append(("a header that a port installs later changes no stamp: the same build twice builds once", r.returncode == 0 and r.stdout == first.stdout, r))
    for name, path, call in (("headers", ".headers", "recipe_sum build_curl"), ("C++ runtime", ".libcxx-made-of", "recipe_sum_cxx build_icu")):
        os.rename(f"{t.build}/sysroot/{path}", f"{t.at}/record")
        r = t.run(f'x="$({call})" || exit 3; echo went on', STAMPS)
        out.append((f"without a record of the {name} there is no stamp", r.returncode == 3 and r.stderr.startswith("==> ") and not r.stdout, r))
        os.rename(f"{t.at}/record", f"{t.build}/sysroot/{path}")
    shutil.copytree(t.build, f"{d}/elsewhere")
    r = t.run(ask, STAMPS, BUILD_DIR=f"{d}/elsewhere")
    out.append(("a build directory in another place has the same stamps", r.stdout == first.stdout, r))
    r = t.run('x="$(recipe_sum build_icu build_nothing)" || exit 3; echo went on', STAMPS)
    out.append(("a recipe that is not there is no stamp", r.returncode == 3 and "build_nothing" in r.stderr, r))
    # Each function that writes a stamp asks for its own recipe, and stops when there is no answer.
    writers = [f for f in re.findall(r"^([a-z_0-9]+)\(\) \{$", BUILD, re.M) if re.search(r"(?m)^    local .*want_stamp=", function(BUILD, f)) and "/pouch/" in function(BUILD, f)]
    lacking = [f for f in writers if not re.search(rf'recipe="\$\(recipe_sum(?:_cxx)? [^)]*\b(?:{f}\b|{f} "\$\{{FUNCNAME\[1\]\}}")[^)]*\)" \|\| exit 1', function(BUILD, f)) or "$recipe" not in function(BUILD, f)]
    out.append((f"every library asks for its recipe ({len(writers)} do)", len(writers) >= 8 and not lacking, lacking))
    code = lambda f: re.sub(r"(?m)^\s*#.*$", "", function(BUILD, f))
    wrong = [f for f in writers if bool(re.search(r"c\+\+|-cxx|\bcpp\b", code(f))) != ("recipe_sum_cxx " in code(f))]
    out.append(("those with a C++ compiler, and no others, ask for the C++ runtime too", not wrong, wrong))
    return out


def compiler(d):
    """fork_compiler_ok: only the base with the series is this tree's compiler."""
    t, out = Tree(d), []

    def asked(name, want, **env):
        r = t.run('why="$(fork_compiler_ok "$LLVMFORK")" && echo fits || echo "no: $why"', COMPILER, **env)
        out.append((f"{name}: {want}", r.stdout.startswith(want), r))
    asked("the base with the series", "fits")
    t.write("other/clang", "#!/bin/sh\n", 0o755)
    for name in ("CC", "CXX"):
        asked(f"another one by POUCH_{name}", "no: POUCH_CC and POUCH_CXX name another one", **{f"POUCH_{name}": f"{t.at}/other/clang"})
        asked(f"the same one by POUCH_{name}", "fits", **{f"POUCH_{name}": f"{t.fork}/build/bin/clang{'++' if name == 'CXX' else ''}"})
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


def engine_places():
    """The root of the network's process under /webkit, and the directories in it that the engine names (its patches say them)."""
    folder = os.path.join(ROOT, "usr/ports/webkit/patches")
    text = "".join(open(os.path.join(folder, name)).read() for name in sorted(os.listdir(folder)))
    said = dict(re.findall(r'(?m)^\+static constexpr auto (root|network|certificates|temporary)Directory = "/([^"]+)"_s;$', text))
    stores = set(re.findall(r'"/(webkit/store)"_s;', text))
    assert len(said) == 4 and len(stores) == 1, (said, stores)
    return said.pop("root").removeprefix("webkit/"), sorted([*said.values(), *stores])


def engine(d, program, build, bdir):
    """build_jsc or build_webkit with stand-ins: what they build over, in which directory, and what they say of it."""
    out = []
    lists = " ".join(p.split(":")[0] for p in LIBRARIES.split())
    stubs = ('webkit_jobs() { echo 1; }\nwebkit_checkout_ok() { return 0; }\nwebkit_program_ok() { grep -q "^built" "$2"; }\nstage_jsc_bench() { mkdir -p "$2/sunspider"; echo one > "$2/sunspider/LIST"; echo 1 > "$2/sunspider/one.js"; }\n'
             'build_sysroot() { echo sysroot >> "$LOG"; sysroot_made_of > "$BUILD_DIR/sysroot/.made-of"; sysroot_headers_sum > "$BUILD_DIR/sysroot/.headers"; rm -f "$BUILD_DIR/sysroot/lib/libc++.a"; }\n'
             'build_libcxx() { if sysroot_is_stale; then build_sysroot; fi; echo runtime >> "$LOG"; echo x > "$BUILD_DIR/sysroot/lib/libc++.a"; libcxx_made_of > "$BUILD_DIR/sysroot/.libcxx-made-of"; }\n'
             + "".join(f'{p.split(":")[1]}() {{ echo {p.split(":")[1]} >> "$LOG"; }}\n' for p in LIBRARIES.split() if p.split(":")[1]))
    t = Tree(d)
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
    if program == "boosty":
        t.write("build/webkit/stage/pagepaint", "an older one\n")
        t.write("build/webkit/stage/network/tmp/left", "by an older bake\n")
        r = t.run("webkit_stage_fits", ENGINE, stubs)
        name = f"{t.build}/webkit/stage/pagepaint"
        say("the program that paints a page without a window is a name of it", r.returncode == 0 and os.path.islink(name) and os.readlink(name) == "boosty", r)
        name = f"{t.build}/webkit/stage/bin/boosty"
        say("the shell finds the browser by its name", os.path.islink(name) and os.path.realpath(name) == os.path.realpath(f"{t.build}/webkit/stage/boosty")
            and os.listdir(os.path.dirname(name)) == ["boosty"], os.path.dirname(name))
        t.write("usr/boosty/main.cpp", "another window\n")
        say("a changed window makes it another tree's", not fits(), t.read(record))
        t.write("usr/boosty/main.cpp", SOURCES["usr/boosty/main.cpp"])
        pages = f"{t.build}/webkit/stage/tests"
        say("a bake takes it, with this tree's pages, the window's two, and none of the tests for a Linux host", r.returncode == 0 and os.path.isdir(pages) and sorted(os.listdir(pages)) == ["page.html", "second.html", "window.html"], r)
        root, places = engine_places()
        found = [os.path.relpath(at, f"{t.build}/webkit/stage/{root}") for at, below, files in os.walk(f"{t.build}/webkit/stage/{root}") if files or not below]
        say("the network's root holds an empty place for all that the engine puts there, and nothing else",
            sorted(found) == sorted(places) and not any(os.listdir(f"{t.build}/webkit/stage/{root}/{p}") for p in places), (found, places))
        say("and the browser has the stores' place too", os.path.isdir(f"{t.build}/webkit/stage/store") and "webkit/store" in places, places)
    t.write(f"build/pouch/{bdir}/kept", "x\n")
    go(WEBKIT_FORCE="1")
    say("the same compiler goes on in its directory", os.path.exists(f"{t.build}/pouch/{bdir}/kept"), "")
    t.write("usr/ports/webkit/patches/0001-p.patch", "another\n")
    go(WEBKIT_CMAKE_ARGS="-DX=1")
    say("so do another patch of the engine and another option: ninja sees those", os.path.exists(f"{t.build}/pouch/{bdir}/kept"), "")
    # A header has the date that its tarball gave it, so ninja cannot tell.
    sh = t.read("tools/build.sh")
    for name, edit in (("another release of a library", lambda text: re.sub(r'(?m)^ICU_SHA256="', 'ICU_SHA256="0', text)), ("another recipe of one", recipe("build_icu"))):
        t.write(f"build/pouch/{bdir}/kept", "x\n")
        assert edit(sh) != sh, name
        t.write("tools/build.sh", edit(sh))
        r, log = go()
        say(f"{name} gets an empty directory", r.returncode == 0 and not os.path.exists(f"{t.build}/pouch/{bdir}/kept") and "ninja" in " ".join(log), (r, log))
    t.write("tools/build.sh", sh)
    go()
    say("a switch of the C library makes it another tree's", fits() and not fits(POUCH_MALLOCNG_DIAG="1"), t.read(record))
    t.write("bin/clang", "#!/bin/sh\necho host clang of another machine\n", 0o755)
    say("the host's own compiler does not: the program may come from another machine", fits(), t.read(record))
    t.write("bin/clang", STANDINS["clang"], 0o755)
    t.write(f"build/pouch/{bdir}/kept", "x\n")

    t.write("usr/lib/pouch/patches/0001-a.patch", "changed\n", date=1000000000)
    say("a changed C library makes it another tree's", not fits(), "")
    r, log = go()
    kinds = [l.split()[0] for l in log]
    say("then the sysroot and the runtime come first", r.returncode == 0 and kinds[:3] == ["sysroot", "runtime", "build_icu"] and fits(), (r, log))

    t.write("build/sysroot/.libcxx-made-of", "another\n")
    r, log = go(WEBKIT_FORCE="1")
    say("another C++ runtime is built again, and the C library is not", r.returncode == 0 and [l for l in log if l in ("sysroot", "runtime")] == ["runtime"] and log[0] == "runtime", (r, log))
    t.write(f"build/pouch/{bdir}/kept", "x\n")

    t.clang(more=": another build of it\n")
    r, log = go(WEBKIT_FORCE="1")
    say("another compiler gets an empty directory and a new runtime", r.returncode == 0 and not os.path.exists(f"{t.build}/pouch/{bdir}/kept") and log[:2] == ["sysroot", "runtime"], (r, log))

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


# What a recipe may ask of the environment, and where the answer stands.
ASKED = {"POUCH_MALLOCNG_DIAG": "the line `switches`", "WEBKIT_CMAKE_ARGS": "the line `arguments`", "LLVMFORK": "the sums of the compiler and of the runtime's sources",
         "POUCH_CC": "the sum of the compiler; refused for the engine", "POUCH_CXX": "the sum of the compiler; refused for the engine", "WEBKITFORK": "webkit_checkout_ok compares the source with the series",
         "WEBKIT_FORCE": "builds again, the same", "WEBKIT_KEEP_GOING": "a build that failed stages nothing", "TMPDIR": "where a copy of an index lies for a moment"}


def environment(d):
    """Every variable that a recipe in a record reads and this script does not set."""
    recipes = set(re.search(r"recipe_text (apply_patch_exact [a-z_ ]+)", function(BUILD, "sysroot_made_of"))[1].split())
    for more in re.findall(r'fns="([^"]*)"', function(BUILD, "webkit_made_of")):
        recipes |= {w for w in more.split() if w != "$fns"}
    # What a recipe calls for its inputs is asked as well.
    recipes |= {"files_sum", "recipe_text", "fork_compiler_sum", "runtime_sources_sum", "host_compiler_sum", "sysroot_switches", "webkit_made_of"}
    read = {}
    for f in recipes:
        code = re.sub(r"(?m)^\s*#.*$", "", function(BUILD, f))
        here = set(re.findall(r"\b([A-Z][A-Z0-9_]+)=", code))
        for name in set(re.findall(r"\$\{([A-Z][A-Z0-9_]+):?[-+=?]", code)) - here:
            read.setdefault(name, []).append(f)
    unknown = {n: f for n, f in read.items() if n not in ASKED and not re.search(rf"(?m)^{n}=", BUILD)}
    return [(f"the recipes read {len(read)} variables of the environment, each one known", len(recipes) >= 25 and len(read) >= 6 and not unknown, (sorted(recipes), unknown)),
            ("and no known one is gone", not set(ASKED) - set(read), sorted(set(ASKED) - set(read)))]


# Names by which the tools of a build are told something by themselves, as their own manuals have them.
THEIRS = """CC CXX CPP LD AR AS NM RANLIB STRIP OBJCOPY OBJDUMP READELF OBJC OBJCXX CROSS_COMPILE CC_FOR_BUILD CFLAGS_FOR_BUILD CC_aarch64_unknown_none
    CXX_aarch64_unknown_none AR_aarch64_unknown_none HOST_CC HOST_CXX TARGET_CC TARGET_CXX HOST_CFLAGS TARGET_CFLAGS CFLAGS CXXFLAGS CPPFLAGS LDFLAGS ASFLAGS
    ASMFLAGS ARFLAGS OBJCFLAGS CFLAGS_aarch64_unknown_none CXXFLAGS_aarch64_unknown_none LIBS LDLIBS LIBCC DESTDIR CONFIG_SITE MAKEFLAGS MFLAGS GNUMAKEFLAGS
    MAKEOVERRIDES CPATH C_INCLUDE_PATH CPLUS_INCLUDE_PATH OBJC_INCLUDE_PATH OBJCPLUS_INCLUDE_PATH LIBRARY_PATH COMPILER_PATH GCC_EXEC_PREFIX CCC_OVERRIDE_OPTIONS
    CCC_ADD_ARGS CMAKE_PREFIX_PATH CMAKE_INCLUDE_PATH CMAKE_LIBRARY_PATH CMAKE_PROGRAM_PATH CMAKE_TOOLCHAIN_FILE CMAKE_GENERATOR CMAKE_BUILD_TYPE CMAKE_INSTALL_PREFIX
    CMAKE_INSTALL_MODE CMAKE_C_FLAGS CMAKE_EXPORT_COMPILE_COMMANDS PKG_CONFIG PKG_CONFIG_PATH PKG_CONFIG_LIBDIR PKG_CONFIG_SYSROOT_DIR RUSTFLAGS RUSTDOCFLAGS RUSTC
    CARGO_ENCODED_RUSTFLAGS CARGO_BUILD_RUSTFLAGS CARGO_BUILD_TARGET CARGO_BUILD_TARGET_DIR CARGO_TARGET_DIR CARGO_TARGET_AARCH64_UNKNOWN_NONE_RUSTFLAGS
    CARGO_TARGET_AARCH64_UNKNOWN_NONE_LINKER CARGO_PROFILE_RELEASE_LTO CARGO_PROFILE_RELEASE_PANIC GOROOT GOFLAGS GOOS GOARCH GOARM64 GOEXPERIMENT GOWORK
    GO111MODULE CGO_ENABLED CGO_CFLAGS CGO_LDFLAGS POUCH_SYSROOT""".split()
# What changes no program: how many run at once, what keeps their answers, where caches and homes lie.
STAYS = """CMAKE_BUILD_PARALLEL_LEVEL CMAKE_C_COMPILER_LAUNCHER CMAKE_CXX_COMPILER_LAUNCHER CARGO_BUILD_JOBS CARGO_BUILD_RUSTC_WRAPPER RUSTC_WRAPPER CARGO_HOME CARGO_NET_OFFLINE
    RUSTUP_HOME RUSTUP_TOOLCHAIN GOCACHE GOPATH GOPROXY GOMAXPROCS CCACHE_DIR HOME PATH TMPDIR LC_ALL SSL_CERT_FILE GIT_SSL_CAINFO""".split()


def shed(d):
    """What the caller's shell keeps for other builds is gone before the script does anything."""
    code = re.sub(r"(?m)^\s*#.*\n", "", BUILD)
    if "\nshed_environment\n" not in code:
        return [("the environment is shed", False, "tools/build.sh does not call shed_environment")]
    first, rest = code.split("\nshed_environment\n", 1)
    out = [("nothing runs before the environment is shed", re.fullmatch(r"\s*set -euo pipefail\s*shed_environment\(\) \{\n.*?\n\}", first, re.S) is not None and "shed_environment" not in rest, first[:200])]
    # Its own knobs are read somewhere as ${NAME:-...}; what a recipe hands to a tool stands in front of the tool.
    knobs = set(re.findall(r"\$\{([A-Z][A-Z0-9_]+):?[-+=?]", code))
    handed = set()
    for line in re.sub(r"(?m)^\s*(?:echo|ledger) .*$", "", code).replace("\\\n", " ").split("\n"):
        for m in re.finditer(r"""((?:\b[A-Z][A-Z0-9_]*=(?:"[^"]*"|'[^']*'|\$\([^)]*\)|[^\s"'])*\s+)+)"?[^\s"]*(?:configure|Configure|make|cargo|\bgo|go_bin)"?(?=\s)""", line):
            handed |= set(re.findall(r"(?:^|\s)([A-Z][A-Z0-9_]*)=", m[1]))
    handed -= set(STAYS) | knobs | {"GOENV", "GOTELEMETRY"}

    def go(**env):
        r = subprocess.run(["/bin/bash", "-c", first + '\nshed_environment\necho "rc $?"\n/usr/bin/env\n'], cwd="/", capture_output=True, text=True, env={"PATH": os.environ["PATH"], **env})
        return r, dict(l.split("=", 1) for l in r.stdout.split("\n") if "=" in l)

    said = lambda r: set(r.stderr.partition("from there:")[2].split())
    r, left = go(**{n: "theirs" for n in THEIRS})
    out.append((f"{len(THEIRS)} names of tools, flags and search paths are not in it afterwards", r.returncode == 0 and "rc 0" in r.stdout and not set(left) & set(THEIRS), sorted(set(left) & set(THEIRS))))
    out.append(("and one line names each of them", said(r) == set(THEIRS) and r.stderr.count("\n") == 1, r))
    r, left = go(**{n: "theirs" for n in sorted(handed)})
    out.append((f"nor is what a recipe hands to its tools ({len(handed)} names)", len(handed) >= 8 and not set(left) & handed, (sorted(handed), sorted(set(left) & handed))))
    # Of a locale that there is not, a bash younger than the Mac's warns by itself.
    ours = {n: "C" if n == "LC_ALL" else "ours" for n in sorted(knobs | set(STAYS)) if n not in ("PATH", "POUCH_SYSROOT")}
    r, left = go(**ours)
    out.append((f"what this script asks for by name stays, and what changes no program ({len(ours)} names)", len(knobs) >= 50 and {**left, **ours} == left and not r.stderr, sorted(set(ours) - set(left))))
    r, left = go(CFLAGS="", LDFLAGS="-L/a -L/b\n*")
    out.append(("an empty one goes without a word", said(r) == {"LDFLAGS"} and not {"CFLAGS", "LDFLAGS"} & set(left), r))
    r, left = go()
    out.append(("and a clean environment is told nothing", r.returncode == 0 and not r.stderr and "rc 0" in r.stdout, r))
    return out


def told(saw):
    """What a case saw, without the script that was run."""
    if isinstance(saw, subprocess.CompletedProcess):
        return f"exit {saw.returncode}, {saw.stdout[-300:]!r}, {saw.stderr[-500:]!r}"
    return "; ".join(map(told, saw)) if isinstance(saw, tuple) else str(saw)[-500:]


def main():
    red = 0
    parts = {"jsc": (engine, "jsc", "build_jsc", "jsc"), "boosty": (engine, "boosty", "build_webkit", "webkit"), "stale": (stale,), "stamps": (stamps,),
             "compiler": (compiler,), "environment": (environment,), "shed": (shed,)}
    if set(sys.argv[1:]) - set(parts):
        sys.exit(__doc__.split("\n\n")[-1])
    with tempfile.TemporaryDirectory() as d, ThreadPoolExecutor(4) as pool:
        for part in [pool.submit(f, f"{d}/{name}", *more) for name, (f, *more) in parts.items() if name in (sys.argv[1:] or parts)]:
            for name, ok, saw in part.result():
                red += not ok
                print(("ok   " if ok else "RED  ") + name + ("" if ok else f": {told(saw)}"))
    print(f"{red} red")
    sys.exit(1 if red else 0)


if __name__ == "__main__":
    main()
