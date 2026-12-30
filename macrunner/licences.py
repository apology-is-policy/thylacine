#!/usr/bin/env python3
"""On whose terms the app is given, and each crate and library that is in its program: the texts, for the
bundle. One without a text is an error, so that a new dependency cannot come in without its notice.

usage: licences.py <the app's Cargo.toml> <output directory>, which is made
       licences.py --system <output directory>, which is made
       licences.py --disk-maker <output directory>, which is made

--system is about the system that the app starts: everything that tools/people-image.list lets into an image for
people, whose programs are Rust's with their crates, or stand in PARTS below. What is let in there and is neither is
an error too. --disk-maker is about the program that makes a person's disk (disk-maker.sh). The sources of GOFORK, GOPLSFORK, AMBUSHFORK and STRATUM_SRC are those that tools/build.sh takes."""
import importlib.util, json, os, re, shutil, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.join(HERE, "..")
TEXTS = ("LICEN", "COPYING", "COPYRIGHT", "NOTICE", "UNLICENSE")
# Crates that are published without the text their terms ask for, by their repository, or by their name if they do not
# say one: it is kept here, as it stands in the repository.
ZUNE = "https://github.com/etemesi254/zune-image/tree/dev/"
KEPT = {"https://github.com/madsmtm/objc2": "objc2", "https://github.com/knurling-rs/defmt": "defmt",
        "https://github.com/jedisct1/rust-softaes": "softaes", ZUNE + "crates/zune-jpeg": "zune-image", ZUNE + "zune-png": "zune-image",
        "zune-core": "zune-image", "zune-inflate": "zune-image"}


# What is in the system and is no crate, by the name it has in tools/people-image.list. Ours is what names nothing.
# A program in C for Pouch has the C library and the compiler's own in it.
C = ("musl", "LLVM's libraries")
PARTS = {
    "bin/joey": (), "bin/system-disk.key": (), "bin/system-disk.version": (),
    "bin/stratumd": ("Stratum", "BLAKE3", "xxHash", "libsodium", *C),
    "bin/dosbox-x": ("DOSBox-X", "SDL2", "zlib", *C),
    "lib/libc.so": C,
    **{f"lib/keymap/{name}": ("xkeyboard-config",) for name in os.listdir(os.path.join(REPO, "usr/lib/keymap")) if name[0] != "."},
    "/goroot/bin/gopls": ("gopls",), "/goroot/bin/ambush": ("Ambush",), "/goroot/bin/nora-demo": ("Go",), "/goroot/demo/": (),
    **{f"/goroot/{name}": ("Go",) for name in ("VERSION", "go.env", "bin/go", "bin/gofmt", "lib/", "src/", "pkg/include/")},
    **{f"/goroot/pkg/tool/thylacine_arm64/{tool}": ("Go",) for tool in ("asm", "buildid", "compile", "cover", "link", "pack", "vet")},
    "/etc/ssl/certs/ca-certificates.crt": ("Mozilla's certificates",),
    "/thylacine-version": (), "/lib/beacon/verbs": (), "/lib/dosbox-x/dosbox-x.conf": (),
    "/lib/halcyon/layouts/default": (), "/lib/halcyon/profile": (), "/lib/halcyon/session": (),
    "/lib/halcyon/themes/": (), "/lib/ndb/local": (), "/manual/": (), "/deck/": (),
}
DISK_MAKER = ("Stratum", "BLAKE3", "xxHash", "libsodium")
PROJECTS = os.path.join(os.path.expanduser("~"), "projects")
THIRD = os.path.join(REPO, "third_party")
# Where each part's sources are; every file there that is a licence's by its name is taken, from what it brings along
# as well. FROM_THE_SOURCES has no such file for what it brings: there each source file says it at its beginning.
SOURCES = {
    "Stratum": (os.environ.get("STRATUM_SRC") or os.path.join(PROJECTS, "stratum"), False),
    "BLAKE3": (os.path.join(os.environ.get("STRATUM_SRC") or os.path.join(PROJECTS, "stratum"), "third_party/BLAKE3_src"), False),
    "xxHash": (os.path.join(os.environ.get("STRATUM_SRC") or os.path.join(PROJECTS, "stratum"), "third_party/xxHash_src"), False),
    "libsodium": (os.path.join(THIRD, "libsodium"), False), "musl": (os.path.join(THIRD, "musl"), False),
    "LLVM's libraries": (os.path.join(THIRD, "compiler-rt"), False), "SDL2": (os.path.join(THIRD, "SDL2"), False),
    "zlib": (os.path.join(THIRD, "zlib"), False),
    # Our keyboard layouts, made of its tables; its text lies beside them.
    "xkeyboard-config": (os.path.join(REPO, "usr/lib/keymap"), False),
    "DOSBox-X": (os.path.join(THIRD, "dosbox-x"), False),
    "Go": (os.environ.get("GOFORK") or os.path.join(PROJECTS, "go-thylacine"), False),
    "gopls": (os.environ.get("GOPLSFORK") or os.path.join(PROJECTS, "gopls"), True),
    "Ambush": (os.environ.get("AMBUSHFORK") or os.path.join(PROJECTS, "ambush"), True),
}
FROM_THE_SOURCES = ("DOSBox-X",)


def run(*args, cwd=None):
    return subprocess.run(args, check=True, stdout=subprocess.PIPE, text=True, cwd=cwd).stdout


def metadata(manifest, platform, *more):
    """From the manifest's directory, whose .cargo says where the crates are."""
    return json.loads(run("cargo", "metadata", "--locked", "--format-version", "1", "--manifest-path", os.path.abspath(manifest),
                          "--filter-platform", platform, *more, cwd=os.path.dirname(os.path.abspath(manifest))))


def in_the_program(m, roots):
    """Every package that is linked in: no build script's, no macro's, no test's."""
    packages = {p["id"]: p for p in m["packages"]}
    needs = {n["id"]: n["deps"] for n in m["resolve"]["nodes"]}
    seen, todo = set(), list(roots)
    while todo:
        i = todo.pop()
        if i in seen or any("proc-macro" in t["kind"] for t in packages[i]["targets"]):
            continue
        seen.add(i)
        todo += [d["pkg"] for d in needs[i] if any(k["kind"] is None for k in d["dep_kinds"])]
    return sorted((packages[i] for i in seen), key=lambda p: (p["name"], p["version"]))


def rusts_own(out, at):
    """Rust's own library, as the toolchain that builds in this directory has it."""
    rust = os.path.join(run("rustc", "--print", "sysroot", cwd=at).strip(), "share/doc/rust/COPYRIGHT-library.html")
    if not os.path.exists(rust):
        sys.exit(f"licences.py: Rust's own library has no notices at {rust}")
    shutil.copy(rust, os.path.join(out, "Rust's library.html"))


def texts_in(at):
    return sorted(f for f in os.listdir(at) if f.upper().startswith(TEXTS + ("PATENTS", "OFL")) and os.path.isfile(os.path.join(at, f)))


def crates(packages, out):
    """Copies the texts of each crate that is not ours; one line for each."""
    lines, without = [], []
    for p in packages:
        name = f"{p['name']}-{p['version']}"
        at = os.path.dirname(p["manifest_path"])
        texts = sorted(f for f in os.listdir(at) if f.upper().startswith(TEXTS) and os.path.isfile(os.path.join(at, f)))
        kept = KEPT.get(p["repository"] or p["name"])
        if not texts and kept:
            at = os.path.join(HERE, "licences", kept)
            texts = sorted(os.listdir(at)) if os.path.isdir(at) else []
        if not texts:
            without.append(f"{name} ({p['license']}, {p['repository']})")
            continue
        os.mkdir(os.path.join(out, name))
        for f in texts:
            shutil.copy(os.path.join(at, f), os.path.join(out, name, f))
        lines.append(f"{name}: {p['license']}\n")
    if without:
        sys.exit("licences.py: no text for " + ", ".join(without))
    return lines


def beginnings(top):
    """What each C or C++ source below top says before its first line of code, if it names a holder of rights."""
    said = {}
    for d, dirs, files in os.walk(top):
        dirs.sort()
        for f in sorted(files):
            if not f.endswith((".c", ".cc", ".cpp", ".h", ".hpp", ".inl", ".m", ".mm")):
                continue
            with open(os.path.join(d, f), encoding="utf-8", errors="replace") as source:
                text = source.read()
            head = re.match(r"\ufeff?(?:\s|/\*.*?\*/|//[^\n]*(?:\n|$)|#(?:ifndef|define|pragma once)[^\n]*\n)*", text, re.S)[0]
            if re.search(r"copyright|\(c\)|licen[cs]e|public domain", head, re.I):
                plain = "\n".join(line.rstrip() for line in head.strip().splitlines())
                said.setdefault(plain, []).append(os.path.relpath(os.path.join(d, f), top))
    return "".join(f"{', '.join(files)}:\n\n{text}\n\n{'-' * 78}\n\n" for text, files in said.items())


def part(name, out):
    """Copies the texts of one part that is no crate."""
    to = os.path.join(out, name)
    if name == "Mozilla's certificates":
        os.mkdir(to)
        shutil.copy(os.path.join(HERE, "licences/mozilla/MPL-2.0.txt"), to)
        with open(os.path.join(to, "Where they are from.txt"), "w") as f:
            f.write("The certificates in /etc/ssl/certs are the roots that Mozilla's programme trusts, in another format.\n"
                    "Mozilla publishes them under the terms in MPL-2.0.txt, as security/nss/lib/ckfw/builtins/certdata.txt\n"
                    "in https://hg.mozilla.org/mozilla-central.\n")
        return
    top, brings = SOURCES[name]
    here = texts_in(top) if os.path.isdir(top) else []
    if not here:
        sys.exit(f"licences.py: no text for {name}")
    os.mkdir(to)
    for f in here:
        shutil.copy(os.path.join(top, f), os.path.join(to, f))
    if brings:
        with open(os.path.join(top, "vendor/modules.txt")) as f:
            modules = re.findall(r"(?m)^# (\S+) v\S+", f.read())
        for m in modules:
            at = os.path.join(top, "vendor", m)
            if not os.path.isdir(at):  # named there, and nothing of it is used
                continue
            texts = texts_in(at)
            if not texts:
                sys.exit(f"licences.py: no text for {m}, which {name} brings")
            os.makedirs(os.path.join(to, m))
            for f in texts:
                shutil.copy(os.path.join(at, f), os.path.join(to, m, f))
    if name in FROM_THE_SOURCES:
        with open(os.path.join(to, "What its sources say.txt"), "w") as f:
            f.write(beginnings(top))


def system(out):
    spec = importlib.util.spec_from_file_location("people_image", os.path.join(REPO, "tools/people-image.py"))
    people = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(people)
    with open(people.LIST) as f:
        there = [name for name, is_in in people.read_list(f.read()).items() if is_in]
    m = metadata(os.path.join(REPO, "usr/Cargo.toml"), "aarch64-unknown-none", "--offline")
    makes = {"bin/" + t["name"]: p["id"] for p in m["packages"] if p["id"] in m["workspace_members"] for t in p["targets"] if "bin" in t["kind"]}
    unknown = [name for name in there if name not in PARTS and name not in makes]
    gone = [name for name in PARTS if name not in there]
    if unknown or gone:
        sys.exit(f"licences.py: PARTS does not say what these are made of: {unknown}, or says it of what is in no image: {gone}")
    os.makedirs(out)
    shutil.copy(os.path.join(REPO, "LICENSE"), os.path.join(out, "Thylacine.txt"))
    rusts_own(out, os.path.join(REPO, "usr"))
    used = in_the_program(m, {makes[name] for name in there if name in makes})
    ours = [p for p in used if p["source"] is None and p["id"] in m["workspace_members"]]
    lines = []
    # One that we change is built from a copy in build/crates; its text is where it was published.
    for p in used:
        if p["source"] is None and p not in ours:
            p["manifest_path"] = os.path.join(THIRD, "rust", p["name"], "Cargo.toml")
    lines += crates([p for p in used if p not in ours], out)
    # What a crate of ours has in it as it is, a font or a table, has its terms beside it.
    borrowed = set()
    for p in ours:
        at = os.path.dirname(p["manifest_path"])
        for f in texts_in(at):
            shutil.copy(os.path.join(at, f), os.path.join(out, f"{p['name']}, {f}.txt"))
            lines.append(f"{p['name']}: {f}.txt\n")
        for d, _, files in os.walk(os.path.join(at, "src")):
            for f in files:
                if f.endswith(".rs"):
                    with open(os.path.join(d, f), encoding="utf-8") as source:
                        borrowed.update(re.findall(r'include_(?:bytes|str)!\(\s*"(?:\.\./)+third_party/([^/"]+)/', source.read()))
    for name in sorted(borrowed):
        texts = texts_in(os.path.join(THIRD, name))
        if not texts:
            sys.exit(f"licences.py: no text for third_party/{name}")
        os.mkdir(os.path.join(out, name))
        for f in texts:
            shutil.copy(os.path.join(THIRD, name, f), os.path.join(out, name, f))
        lines.append(f"{name}\n")
    parts = sorted({x for name in there for x in PARTS.get(name, ())})
    for name in parts:
        part(name, out)
        lines.append(f"{name}\n")
    with open(os.path.join(out, "What the system is made of.txt"), "w") as f:
        f.write("The system that the app starts is under the terms in Thylacine.txt. In it are also Rust's own library and\n"
                "these, each with its terms in a directory or a file of its name:\n\n" + "".join(lines))
    print(f"licences.py: the system: {len(lines)} parts")


def disk_maker(out):
    os.makedirs(out)
    for name in DISK_MAKER:
        part(name, out)
    with open(os.path.join(out, "What the disk maker is made of.txt"), "w") as f:
        f.write("The program that makes the disk of your system is Stratum's stratum-mkfs. These are in it, each with its\n"
                "terms in a directory of its name:\n\n" + "".join(f"{name}\n" for name in DISK_MAKER))
    print(f"licences.py: the disk maker: {len(DISK_MAKER)} parts")


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    manifest, out = sys.argv[1:]
    if manifest == "--system":
        return system(out)
    if manifest == "--disk-maker":
        return disk_maker(out)
    os.makedirs(out)
    shutil.copy(os.path.join(HERE, "..", "LICENSE"), os.path.join(out, "Thylacine.txt"))
    rusts_own(out, os.path.dirname(os.path.abspath(manifest)))
    m = metadata(manifest, "aarch64-apple-darwin")
    # What has no source is ours, under Thylacine.txt.
    lines = crates([p for p in in_the_program(m, [m["resolve"]["root"]]) if p["source"] is not None], out)
    with open(os.path.join(out, "What the app is made of.txt"), "w") as f:
        f.write("The app is under the terms in Thylacine.txt. In its program are Rust's own library and these crates,\n"
                "each with its terms in a directory of its name:\n\n" + "".join(lines))
    print(f"licences.py: {len(lines)} crates")


if __name__ == "__main__":
    main()
