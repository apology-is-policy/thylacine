#!/usr/bin/env python3
"""On whose terms the app is given, and each crate and library that is in its program: the texts, for the
bundle. One without a text is an error, so that a new dependency cannot come in without its notice.

usage: licences.py <the app's Cargo.toml> <output directory>, which is made"""
import json, os, shutil, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
TEXTS = ("LICEN", "COPYING", "COPYRIGHT", "NOTICE", "UNLICENSE")
# Crates that are published without the text their terms ask for, by their repository: it is kept here.
KEPT = {"https://github.com/madsmtm/objc2": "objc2"}


def run(*args):
    return subprocess.run(args, check=True, stdout=subprocess.PIPE, text=True).stdout


def in_the_program(manifest):
    """Every package that is linked in: no build script's, no macro's, no test's."""
    m = json.loads(run("cargo", "metadata", "--locked", "--format-version", "1", "--manifest-path", manifest,
                       "--filter-platform", "aarch64-apple-darwin"))
    packages = {p["id"]: p for p in m["packages"]}
    needs = {n["id"]: n["deps"] for n in m["resolve"]["nodes"]}
    seen, todo = set(), [m["resolve"]["root"]]
    while todo:
        i = todo.pop()
        if i in seen or any("proc-macro" in t["kind"] for t in packages[i]["targets"]):
            continue
        seen.add(i)
        todo += [d["pkg"] for d in needs[i] if any(k["kind"] is None for k in d["dep_kinds"])]
    return sorted((packages[i] for i in seen), key=lambda p: (p["name"], p["version"]))


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    manifest, out = sys.argv[1:]
    os.makedirs(out)
    shutil.copy(os.path.join(HERE, "..", "LICENSE"), os.path.join(out, "Thylacine.txt"))
    rust = os.path.join(run("rustc", "--print", "sysroot").strip(), "share/doc/rust/COPYRIGHT-library.html")
    if not os.path.exists(rust):
        sys.exit(f"licences.py: Rust's own library has no notices at {rust}")
    shutil.copy(rust, os.path.join(out, "Rust's library.html"))
    lines, without = [], []
    for p in in_the_program(manifest):
        if p["source"] is None:  # ours, under Thylacine.txt
            continue
        name = f"{p['name']}-{p['version']}"
        at = os.path.dirname(p["manifest_path"])
        texts = sorted(f for f in os.listdir(at) if f.upper().startswith(TEXTS) and os.path.isfile(os.path.join(at, f)))
        if not texts and p["repository"] in KEPT:
            at = os.path.join(HERE, "licences", KEPT[p["repository"]])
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
    with open(os.path.join(out, "What the app is made of.txt"), "w") as f:
        f.write("The app is under the terms in Thylacine.txt. In its program are Rust's own library and these crates,\n"
                "each with its terms in a directory of its name:\n\n" + "".join(lines))
    print(f"licences.py: {len(lines)} crates")


main()
