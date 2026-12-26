#!/usr/bin/env python3
"""test-webkit-made-of.py: tools/build.sh's webkit_made_of and webkit_stage_fits.

The engine's program is hours of work and may come from another machine, so a bake compares what it was made of with this tree.
Here the two functions run over a copy of what they read. Each input, changed alone, has to change its own line and no other, and
the bake has to refuse the stage for it; a comment, a page and another function change nothing; a recipe that is gone ends it; and
every bash on this machine has to say the same.
"""
import glob, os, re, shutil, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = open(os.path.join(ROOT, "tools/build.sh")).read()
LINES = ["webkit", "port", "pouch", "compiler", "libraries", "recipes"]
READ = ["usr/ports/*/patches/*.patch", "usr/ports/webkit/nogl/*.py", "usr/ports/webkit/tests/*.html", "usr/lib/thylajit/*",
        "usr/lib/pouch/patches/*.patch", "cmake/Toolchain-aarch64-pouch*.cmake", "cmake/Platform/*", "third_party/zlib/*.[ch]"]


def function(text, name):
    return re.search(rf"^{name}\(\) \{{\n.*?^\}}\n", text, re.S | re.M)[0]


def script(text):
    """The pins and the two functions of the tree's own build.sh, so that a changed one is what runs."""
    pins = re.findall(r'^(?:WEBKIT_PIN|[A-Z]+_SHA256)=".*$', text, re.M)
    return "set -euo pipefail\nledger() { :; }\n" + "\n".join(pins) + "\n" + function(text, "webkit_made_of") + function(text, "webkit_stage_fits")


def run(tree, what, shell="/bin/bash"):
    text = open(f"{tree}/tools/build.sh").read()
    return subprocess.run([shell, "-c", script(text) + what], env={**os.environ, "REPO_ROOT": tree, "BUILD_DIR": f"{tree}/build"},
                          capture_output=True, text=True)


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
        os.makedirs(f"{tree}/tools")
        os.makedirs(f"{tree}/build/webkit/stage")
        script_file, stage = f"{tree}/tools/build.sh", f"{tree}/build/webkit/stage"
        open(script_file, "w").write(BUILD)
        open(f"{stage}/pagepaint", "w").write("a program\n")

        r = run(tree, "webkit_made_of")
        first = r.stdout
        say("six lines, each with its sum", r.returncode == 0 and not r.stderr and [l.split()[0] for l in first.splitlines()] == LINES
            and all(re.fullmatch(r"\w+ [0-9a-f]{40,64}", l) for l in first.splitlines()), (r.returncode, first, r.stderr))
        empty = subprocess.run(["shasum", "-a", "256", "/dev/null"], capture_output=True, text=True).stdout.split()[0]
        say("no sum of nothing", empty not in first, first)
        for shell in sorted({os.path.realpath(p) for p in ("/bin/bash", "/opt/homebrew/bin/bash", "/usr/local/bin/bash") if os.path.exists(p)}):
            say(f"the same in {shell}", run(tree, "webkit_made_of", shell).stdout == first)
        r = run(tree, "webkit_stage_fits")
        say("a stage that says nothing is refused", r.returncode == 1 and "build it again" in r.stderr, r)
        open(f"{stage}/pagepaint.made-of", "w").write(first)
        r = run(tree, "webkit_stage_fits")
        pages = sorted(os.listdir(f"{stage}/tests")) if os.path.isdir(f"{stage}/tests") else []
        say("its own stage fits, and holds this tree's pages", r.returncode == 0 and "page.html" in pages and "loop.html" in pages, (r, pages))

        def changed(name, path, edit, line):
            text = open(f"{tree}/{path}").read()
            new = edit(text)
            assert new != text, name
            open(f"{tree}/{path}", "w").write(new)
            try:
                r, fits = run(tree, "webkit_made_of"), run(tree, "webkit_stage_fits")
                other = [a.split()[0] for a, b in zip(first.splitlines(), r.stdout.splitlines()) if a != b]
                ok = r.returncode == 0 and other == ([line] if line else []) and fits.returncode == (1 if line else 0)
                say(name, ok and (not line or (line in fits.stderr and "build it again" in fits.stderr)), (r.returncode, other, fits.returncode, (r.stderr + fits.stderr)[-200:]))
            finally:
                open(f"{tree}/{path}", "w").write(text)

        def patch(where):
            return os.path.relpath(sorted(glob.glob(f"{tree}/{where}/*"))[0], tree)

        more = lambda t: t + "\n"
        changed("another WebKit", "tools/build.sh", lambda t: re.sub(r'^WEBKIT_PIN="5', 'WEBKIT_PIN="6', t, flags=re.M), "webkit")
        changed("a patch of the port", patch("usr/ports/webkit/patches"), more, "port")
        changed("how a program asks for CAP_JIT", patch("usr/lib/thylajit"), more, "port")
        changed("a patch of the C library", patch("usr/lib/pouch/patches"), more, "pouch")
        changed("a patch of the compiler", patch("usr/ports/llvm/patches"), more, "compiler")
        changed("the compiler's flags", "cmake/Toolchain-aarch64-pouch-cxx.cmake", more, "compiler")
        changed("an EGL of another kind", "usr/ports/webkit/nogl/mknogl.py", more, "libraries")
        changed("another zlib", "third_party/zlib/inflate.c", more, "libraries")
        linked = re.findall(r"\$([A-Z]+_SHA256)", function(BUILD, "webkit_made_of"))
        for pin in linked:
            changed(f"another {pin[:-7]}", "tools/build.sh", lambda t: re.sub(rf'^{pin}="(.)', lambda m: f'{pin}="{(int(m[1], 16) + 1) % 16:x}', t, flags=re.M), "libraries")
        for lib in sorted(os.path.basename(os.path.dirname(p)) for p in glob.glob(f"{tree}/usr/ports/*/patches")):
            if re.search(rf"\b{lib}\b", re.search(r"for lib in (.*); do", function(BUILD, "webkit_made_of"))[1]):
                changed(f"a patch of {lib}", patch(f"usr/ports/{lib}/patches"), more, "libraries")
        changed("curl configured another way", "tools/build.sh", lambda t: t.replace(function(t, "build_curl"), function(t, "build_curl").replace("{\n", "{\n    local other=1\n", 1)), "recipes")
        changed("the engine configured another way", "tools/build.sh", lambda t: t.replace("-DPORT=Thylacine -DDEVELOPER_MODE=OFF", "-DPORT=Thylacine -DDEVELOPER_MODE=ON"), "recipes")
        changed("a comment in a recipe", "tools/build.sh", lambda t: t.replace(function(t, "build_curl"), function(t, "build_curl").replace("{\n", "{\n    # other words\n", 1)), None)
        changed("another function", "tools/build.sh", lambda t: t.replace("\nbuild_jsc() {\n", "\nbuild_jsc() {\n    local other=1\n"), None)
        changed("another page", "usr/ports/webkit/tests/page.html", more, None)

        # Every library that build_webkit links has its sum, its recipe and, if it has one, its series in what is compared.
        libs = re.search(r"for lib in (.*?); do", function(BUILD, "build_webkit"))[1].split()
        names = {"icu": "ICU", "libpng": "PNG", "libjpeg-turbo": "JPEG", "libwebp": "WEBP", "libxml2": "XML", "freetype": "FT", "harfbuzz": "HB",
                 "fontconfig": "FC", "sqlite": "SQLITE", "openssl": "OPENSSL", "libpsl": "PSL", "curl": "CURL", "nogl": "GLVND"}
        say("every library that is linked is compared", sorted(names) == sorted(libs) and sorted(linked) == sorted(f"{n}_SHA256" for n in names.values()), (libs, linked))
        text = BUILD.replace("\nbuild_libpsl() {\n", "\nbuild_libpsl_now() {\n")
        assert text != BUILD
        open(script_file, "w").write(text)
        r = run(tree, "webkit_made_of; echo went on")
        say("a recipe that is gone ends it", r.returncode == 1 and "went on" not in r.stdout and "a recipe that the engine is made with" in r.stderr, r)
    print(f"{red} red")
    sys.exit(1 if red else 0)


if __name__ == "__main__":
    main()
