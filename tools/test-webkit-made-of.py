#!/usr/bin/env python3
"""test-webkit-made-of.py: what tools/build.sh says /webkit's two programs are made of, and what a bake does with it.

boosty and jsc are hours of work and may come from another machine, so a bake compares what each was made of with this tree.
Here the functions run over a copy of what they read. Each input, changed alone, has to change its own line and no other, in the
record of each program that it goes into, and the bake has to refuse the program for it; a comment, a page and another function
change nothing; a recipe that is gone ends it; every bash on this machine has to say the same; and a jsc that fits is taken with
neither the compiler nor WebKit's source on the machine.
"""
import glob, hashlib, os, queue, re, shutil, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = open(os.path.join(ROOT, "tools/build.sh")).read()
LINES = ["webkit", "port", "pouch", "compiler", "libraries", "recipes", "switches", "arguments"]
# Of the C library's own source some files are enough: the sum is over what is there.
READ = ["usr/ports/*/patches/*", "usr/ports/webkit/nogl/*.py", "usr/ports/webkit/tests/*", "usr/ports/webkit/sunspider-run.js",
        "usr/lib/thylajit/*", "usr/lib/pouch/*", "usr/lib/pouch/patches/*", "usr/lib/pouch/compiler-rt/*", "usr/lib/libt/include/thyla/*",
        "third_party/musl/include/*.h", "third_party/compiler-rt/builtins/int_*", "third_party/mesa-gl-headers/KHR/*", "third_party/khronos-headers/*/*", "third_party/zlib/*",
        "usr/boosty/*", "usr/ports/sdl2/thylacine/thyla_tap.*",
        "cmake/Toolchain-*.cmake", "cmake/Platform/*", "tools/pouch-clang", "tools/pouch-ld", "tools/build-manifest.toml"]
FUNCTIONS = ["files_sum", "recipe_text", "sysroot_switches", "fork_llvm_base", "webkit_made_of", "webkit_staged", "webkit_stage_fits", "stage_jsc_runner", "build_jsc"]


def function(text, name):
    return re.search(rf"^{name}\(\) \{{\n.*?^\}}\n", text, re.S | re.M)[0]


def script(text):
    """The pins and the functions of the tree's own build.sh, so that a changed one is what runs."""
    pins = re.findall(r'^(?:WEBKIT_PIN|[A-Z]+_SHA256)=".*$', text, re.M)
    stubs = 'ledger() { echo "ledger: $*"; }\nwebkit_jobs() { echo 1; }\nwebkit_checkout_ok() { echo "no checkout at $1"; return 1; }\nLLVM_PREFIX=/none\n'
    return "set -euo pipefail\n" + stubs + "\n".join(pins) + "\n" + "".join(function(text, f) for f in FUNCTIONS)


def run(tree, what, shell="/bin/bash", **env):
    text = open(f"{tree}/tools/build.sh").read()
    return subprocess.run([shell, "-c", script(text) + what], cwd="/", capture_output=True, text=True,
                          env={**os.environ, "REPO_ROOT": tree, "BUILD_DIR": f"{tree}/build", "LLVMFORK": f"{tree}/none", "WEBKITFORK": f"{tree}/none", **env})


def main():
    red = 0

    def say(name, ok, saw=""):
        nonlocal red
        red += not ok
        print(("ok   " if ok else "RED  ") + name + ("" if ok else f": {saw}"))

    with tempfile.TemporaryDirectory() as d:
        tree = f"{d}/tree"
        for pattern in READ:
            files = [f for f in glob.glob(f"{ROOT}/{pattern}") if os.path.isfile(f)]
            assert files, pattern
            for f in files:
                to = f"{tree}/{os.path.relpath(f, ROOT)}"
                os.makedirs(os.path.dirname(to), exist_ok=True)
                shutil.copyfile(f, to)
        script_file, stage = f"{tree}/tools/build.sh", f"{tree}/build/webkit/stage"
        os.makedirs(f"{stage}/sunspider")
        open(script_file, "w").write(BUILD)
        first = {}

        def record(program, where=None):
            """What build_jsc and build_webkit leave beside the program: this tree's record, and the program's own sum."""
            sum_ = hashlib.sha256(open(f"{stage}/{program}", "rb").read()).hexdigest()
            open(f"{stage}/{program}.made-of", "w").write(f"{first[program]}program {sum_}\n")

        for program in ("boosty", "jsc"):
            open(f"{stage}/{program}", "w").write("a program\n")
            r = run(tree, f"webkit_made_of {program}")
            first[program] = r.stdout
            say(f"{program}: eight lines, each with its sum", r.returncode == 0 and not r.stderr and [l.split()[0] for l in r.stdout.splitlines()] == LINES
                and all(re.fullmatch(r"\w+ [0-9a-f]{40,64}|(switches|arguments) none", l) for l in r.stdout.splitlines()), (r.returncode, r.stdout, r.stderr))
            r = run(tree, f"webkit_made_of {program}", POUCH_MALLOCNG_DIAG="1")
            say(f"{program}: so is a switch of the C library", r.stdout == first[program].replace("switches none", "switches POUCH_MALLOCNG_DIAG"), r)
            r = run(tree, f"webkit_made_of {program}", WEBKIT_CMAKE_ARGS="-DENABLE_JIT=OFF")
            say(f"{program}: an option of the day is in it", r.stdout == first[program].replace("arguments none", "arguments -DENABLE_JIT=OFF"), r)
            for shell in sorted({os.path.realpath(p) for p in ("/bin/bash", "/opt/homebrew/bin/bash", "/usr/local/bin/bash") if os.path.exists(p)}):
                say(f"{program}: the same in {shell}", run(tree, f"webkit_made_of {program}", shell).stdout == first[program])
        empty = subprocess.run(["shasum", "-a", "256", "/dev/null"], capture_output=True, text=True).stdout.split()[0]
        say("no sum of nothing", empty not in "".join(first.values()), first)
        say("the two differ in what only one is made of", [a.split()[0] for a, b in zip(*(f.splitlines() for f in first.values())) if a != b] == ["port", "libraries", "recipes"], first)
        r = run(tree, "webkit_made_of jcs")
        say("no other program has a record", r.returncode == 1 and not r.stdout, r)

        r = run(tree, "webkit_stage_fits")
        say("an engine that says nothing is refused", r.returncode == 1 and "build it again" in r.stderr, r)
        r = run(tree, "build_jsc")
        say("a jsc that says nothing is not baked when it cannot be built", r.returncode == 1 and "take" in r.stderr and "ledger" not in r.stdout, r)
        for program in first:
            open(f"{stage}/{program}.made-of", "w").write(first[program])
        r = run(tree, "webkit_stage_fits")
        say("an engine whose record names no program is refused", r.returncode == 1 and "program" in r.stderr, r)
        for program in first:
            record(program)
        r = run(tree, "webkit_stage_fits")
        pages = sorted(os.listdir(f"{stage}/tests")) if os.path.isdir(f"{stage}/tests") else []
        say("its own engine fits, and the stage holds this tree's pages", r.returncode == 0 and "page.html" in pages and "loop.html" in pages, (r, pages))

        # jsc: the program, SunSpider and what they are made of, from another machine.
        r = run(tree, "build_jsc")
        say("a jsc without its benchmark is refused", r.returncode == 1 and "LIST" in r.stderr, r)
        open(f"{stage}/sunspider/LIST", "w").write("one\ntwo\n")
        for name in ("one", "two"):
            open(f"{stage}/sunspider/{name}.js", "w").write("1\n")
        r = run(tree, "build_jsc")
        driver = open(f"{stage}/sunspider/run.js").read() if os.path.exists(f"{stage}/sunspider/run.js") else ""
        say("its own jsc is taken without a compiler or a source, with this tree's driver", r.returncode == 0 and "REUSED" in r.stdout
            and driver == open(f"{ROOT}/usr/ports/webkit/sunspider-run.js").read(), r)
        r = run(tree, "build_jsc", WEBKIT_FORCE="1")
        say("WEBKIT_FORCE builds it again", r.returncode == 1 and "no fork clang++" in r.stderr, r)
        os.rename(f"{stage}/jsc", f"{stage}/away")
        r = run(tree, "build_jsc")
        say("a machine without the compiler goes without jsc", r.returncode == 0 and "skipping" in r.stdout and "REUSED" not in r.stdout, r)
        os.rename(f"{stage}/away", f"{stage}/jsc")

        # Another program over it, and one that was cut off on its way here.
        for name, new in (("another engine under its record", "another one\n"), ("half an engine", "a prog"), ("an engine of no length", "")):
            open(f"{stage}/boosty", "w").write(new)
            r = run(tree, "webkit_stage_fits")
            say(f"{name} is refused", r.returncode == 1 and "STAGED" not in r.stdout and "< program" in r.stderr, r)
        open(f"{stage}/boosty", "w").write("a program\n")
        r = run(tree, "webkit_stage_fits")
        say("its own fits again", r.returncode == 0, r)

        copies, pool, asked = queue.SimpleQueue(), ThreadPoolExecutor(4), []
        for n in range(4):
            copies.put(shutil.copytree(tree, f"{d}/copy{n}"))

        def try_it(path, new, program):
            """The record with the file changed, and what a bake says to the program that is staged."""
            copy = copies.get()
            try:
                text = open(f"{copy}/{path}").read()
                open(f"{copy}/{path}", "w").write(new)
                r = run(copy, f"webkit_made_of {program}; echo; {'webkit_stage_fits' if program == 'boosty' else 'build_jsc'}")
                open(f"{copy}/{path}", "w").write(text)
                return r
            finally:
                copies.put(copy)

        def changed(name, path, edit, line, only=None):
            """LINE of the records changes and no other: in both programs', or in ONLY's."""
            text = open(f"{tree}/{path}").read()
            new = edit(text)
            assert new != text, name
            for program in first:
                asked.append((name, program, line if only in (None, program) else None, pool.submit(try_it, path, new, program)))

        def answers():
            for name, program, want, r in asked:
                r = r.result()
                record = r.stdout.split("\n\n")[0].splitlines()
                other = [a.split()[0] for a, b in zip(first[program].splitlines(), record) if a != b]
                ok = len(record) == len(LINES) and other == (want.split() if want else []) and r.returncode == (1 if want else 0)
                say(f"{name}: {program} {'is another' if want else 'fits'}", ok and (not want or (want.split()[0] in r.stderr and "something else" in r.stderr)),
                    (r.returncode, other, r.stderr[-400:]))

        def one(where):
            return os.path.relpath(sorted(f for f in glob.glob(f"{tree}/{where}") if not f.endswith(".md"))[0], tree)

        def recipe(name, new):
            return lambda t: t.replace(function(t, name), function(t, name).replace("{\n", "{\n" + new, 1))

        more = lambda t: t + "\n"
        changed("another WebKit", "tools/build.sh", lambda t: re.sub(r'^WEBKIT_PIN="5', 'WEBKIT_PIN="6', t, flags=re.M), "webkit recipes")
        changed("a patch of the port", one("usr/ports/webkit/patches/*"), more, "port")
        changed("how a program asks for CAP_JIT", one("usr/lib/thylajit/*"), more, "port")
        changed("a patch of the C library", one("usr/lib/pouch/patches/*.patch"), more, "pouch")
        changed("a patch left out of the C library", "usr/lib/pouch/patches/series", lambda t: re.sub(r"^(0001-)", r"#\1", t, count=1, flags=re.M), "pouch")
        changed("another musl", one("third_party/musl/include/*"), more, "pouch")
        changed("another compiler runtime", one("third_party/compiler-rt/builtins/*"), more, "pouch")
        changed("our part of the compiler runtime", one("usr/lib/pouch/compiler-rt/*"), more, "pouch")
        changed("another system call header", "usr/lib/libt/include/thyla/syscall.h", more, "pouch")
        changed("a patch of the compiler", one("usr/ports/llvm/patches/*.patch"), more, "compiler")
        changed("the compiler's base", "tools/build-manifest.toml", lambda t: t.replace('"llvmorg-22.1.8"', '"llvmorg-22.1.9"'), "compiler")
        changed("the compiler's flags", "cmake/Toolchain-aarch64-pouch-cxx.cmake", more, "compiler")
        changed("the C libraries' compiler", "tools/pouch-clang", more, "compiler")
        changed("the kernel's flags", "cmake/Toolchain-aarch64-thylacine.cmake", more, None)
        changed("a readme", "usr/lib/pouch/README.md", more, None)
        changed("an EGL of another kind", "usr/ports/webkit/nogl/mknogl.py", more, "libraries", "boosty")
        changed("another zlib", "third_party/zlib/inflate.c", more, "libraries", "boosty")
        changed("another EGL header", "third_party/khronos-headers/EGL/egl.h", more, "libraries", "boosty")
        record_ = function(BUILD, "webkit_made_of")
        arms = dict(re.findall(r"^        (jsc|boosty)\)(.*?);;$", record_, re.S | re.M))
        linked = {program: re.findall(r"\$([A-Z]+_SHA256)", arm) for program, arm in arms.items()}
        for pin in linked["boosty"]:
            changed(f"another {pin[:-7]}", "tools/build.sh", lambda t: re.sub(rf'^{pin}="(.)', lambda m: f'{pin}="{(int(m[1], 16) + 1) % 16:x}', t, flags=re.M), "libraries recipes",
                    None if pin in linked["jsc"] else "boosty")
        for lib in re.search(r"libs=\( (.*?) \)", arms["boosty"])[1].split():
            if os.path.isdir(f"{tree}/usr/ports/{lib}/patches"):
                changed(f"a patch of {lib}", one(f"usr/ports/{lib}/patches/*"), more, "libraries", "boosty")
        for setting in ("OPENSSL_OPTIONS", "OPENSSL_DEFINES", "CURL_OPTIONS", "FT_OPTIONS"):
            changed(f"another word in {setting}", "tools/build.sh", lambda t: re.sub(rf"^{setting}=\( ", f"{setting}=( --other ", t, flags=re.M), "recipes", "boosty")
        changed("the last word of a setting of several lines", "tools/build.sh", lambda t: re.sub(r"(?ms)^(CURL_OPTIONS=\(.*?)( \))$", r"\1 --other\2", t, count=1), "recipes", "boosty")
        changed("a setting that none of them names", "tools/build.sh", lambda t: t.replace("\nTEST_LEVER_BINS=(", "\nTEST_LEVER_BINS=(other "), None)
        changed("curl configured another way", "tools/build.sh", recipe("build_curl", "    local other=1\n"), "recipes", "boosty")
        changed("ICU configured another way", "tools/build.sh", recipe("build_icu", "    local other=1\n"), "recipes")
        changed("the C library configured another way", "tools/build.sh", recipe("build_sysroot", "    local other=1\n"), "recipes")
        changed("the engine configured another way", "tools/build.sh", lambda t: t.replace("-DPORT=Thylacine -DDEVELOPER_MODE=OFF", "-DPORT=Thylacine -DDEVELOPER_MODE=ON"), "recipes", "boosty")
        changed("JavaScriptCore without its top tier", "tools/build.sh", lambda t: t.replace("-DENABLE_FTL_JIT=ON", "-DENABLE_FTL_JIT=OFF"), "recipes", "jsc")
        changed("a comment in a recipe", "tools/build.sh", recipe("build_curl", "    # other words\n"), None)
        changed("another function", "tools/build.sh", recipe("webkit_program_ok", "    local other=1\n"), None)
        changed("another page", "usr/ports/webkit/tests/page.html", more, None)
        changed("the browser's window", "usr/boosty/Window.cpp", more, "port", "boosty")
        changed("the display's client", "usr/ports/sdl2/thylacine/thyla_tap.c", more, "port", "boosty")

        answers()

        # A file that is gone changes the sum too, and a directory that is gone ends it.
        away = one("usr/lib/pouch/patches/*.patch")
        os.rename(f"{tree}/{away}", f"{d}/away")
        r = run(tree, "webkit_made_of jsc")
        say("a file that is gone", r.returncode == 0 and r.stdout != first["jsc"], r)
        os.rename(f"{d}/away", f"{tree}/{away}")
        os.rename(f"{tree}/third_party/musl", f"{d}/away")
        r = run(tree, "webkit_made_of jsc; echo went on")
        say("a directory that is gone ends it", r.returncode == 1 and "went on" not in r.stdout and "could not be read" in r.stderr, r)
        os.rename(f"{d}/away", f"{tree}/third_party/musl")

        # Every library that build_webkit links has its sum, its recipe and, if it has one, its series in what is compared.
        # nogl is made of files of this tree, which stand among the trees.
        libs = re.search(r"for lib in (.*?); do", function(BUILD, "build_webkit"))[1].split()
        names = {"icu": "ICU", "libpng": "PNG", "libjpeg-turbo": "JPEG", "libwebp": "WEBP", "libxml2": "XML", "freetype": "FT", "harfbuzz": "HB",
                 "fontconfig": "FC", "sqlite": "SQLITE", "openssl": "OPENSSL", "libpsl": "PSL", "curl": "CURL"}
        say("every library that is linked is compared", sorted([*names, "nogl"]) == sorted(libs) and sorted(linked["boosty"]) == sorted(f"{n}_SHA256" for n in names.values()), (libs, linked))
        # Every setting at the top of the file that a recipe names is in the text that is compared.
        names_ = re.findall(r"(?m)^([A-Z][A-Z0-9_]*)=", BUILD)
        for program, arm in arms.items():
            fns = re.search(r'fns="(build_machine .*?) \$fns"', record_)[1].split() + re.search(r'fns="(.*?)"', arm)[1].split()
            code = "\n".join(l for f in fns for l in function(BUILD, f).splitlines() if not l.lstrip().startswith("#"))
            read = {n for n in names_ if re.search(rf"\b{n}\b", code)}
            r = run(tree, f"recipe_text {' '.join(fns)}")
            there = set(re.findall(r"(?m)^([A-Z][A-Z0-9_]*)=", r.stdout))
            say(f"{program}: every setting that its recipes name is compared", r.returncode == 0 and len(read) > 5 and read == there, sorted(read ^ there))
        # What a recipe runs of this file is a recipe too.
        wanted = set(re.search(r'fns="(build_machine .*?) \$fns"', record_)[1].split())
        for program, arm in arms.items():
            mine = wanted | set(re.search(r'fns="(.*?)"', arm)[1].split())
            calls = {f for name in mine for line in function(BUILD, name).splitlines() if not line.lstrip().startswith("#")
                     for f in re.findall(r"\b((?:build|cmake|meson|webkit_build)_[a-z_]+)\b", line) if f"\n{f}() {{\n" in BUILD}
            say(f"{program}: every recipe that a recipe runs is compared", calls <= mine | NOT_LINKED, sorted(calls - mine - NOT_LINKED))
        text = BUILD.replace("\nbuild_icu() {\n", "\nbuild_icu_now() {\n")
        assert text != BUILD
        open(script_file, "w").write(text)
        r = run(tree, "webkit_made_of jsc; echo went on")
        say("a recipe that is gone ends it", r.returncode == 1 and "went on" not in r.stdout and "a recipe of these is not in" in r.stderr, r)
    print(f"{red} red")
    sys.exit(1 if red else 0)


# In the sysroot beside what the two programs link, and in neither: the dynamic C library, and libsodium for Stratum.
NOT_LINKED = {"build_libc_shared", "build_libsodium"}

if __name__ == "__main__":
    main()
