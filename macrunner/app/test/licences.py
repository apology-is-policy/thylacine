#!/usr/bin/env python3
"""licences.py: macrunner/licences.py --system and --disk-maker over this tree. Everything that an image for people has gets a text,
and what comes in without one ends the run: a program that nobody said the parts of, a crate without its terms, a part
whose sources have no text, one that brings another without. No build, no guest; a few seconds, on the forks that
tools/build.sh takes.
  blind to: whether a text is the right one, and what a program in C takes in that PARTS does not say."""
import concurrent.futures, os, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL = os.path.join(HERE, "..", "..", "licences.py")
# Each change to the tool as it is loaded, and what the refusal has to say.
START = """import importlib.util, os, sys
sys.argv = sys.argv[1:]
spec = importlib.util.spec_from_file_location("licences", sys.argv[0])
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)
"""
CASES = [
    ("the tree as it is", "", None),
    ("a program that is let in and that nobody knows", "del m.PARTS['bin/dosbox-x']", "['bin/dosbox-x']"),
    ("parts of what is in no image", "m.PARTS['bin/tyr-quake'] = ('Quake',)", "['bin/tyr-quake']"),
    ("a crate without its terms", "del m.KEPT['zune-core']", "no text for zune-core"),
    ("a part without sources", "m.SOURCES['musl'] = ('/nonexistent', False)", "no text for musl"),
    ("a part that nobody has the sources of", "m.PARTS['bin/dosbox-x'] += ('GNU guile',)", "GNU guile"),
    ("a module without its terms", "was = m.texts_in; m.texts_in = lambda at: [] if at.endswith('mvdan.cc/gofumpt') else was(at)", "no text for mvdan.cc/gofumpt"),
    ("a font without its terms", "was = m.texts_in; m.texts_in = lambda at: [] if at.endswith('ibm-plex') else was(at)", "no text for third_party/ibm-plex"),
]
# In these the run without a change has a text that says so.
WANT = {"DOSBox-X/COPYING": "Version 2, June 1991", "DOSBox-X/What its sources say.txt": "Aaron Giles",
        "Go/LICENSE": "Go Authors", "Go/PATENTS": "patent", "gopls/mvdan.cc/gofumpt/LICENSE": "Copyright", "Mozilla's certificates/MPL-2.0.txt": "Mozilla Public License",
        "ibm-plex/OFL.txt": "IBM Corp", "smoltcp-0.12.0/LICENSE-0BSD.txt": "", "zune-png-0.4.10/LICENSE-MIT": "zune-image",
        "Rust's library.html": "Copyright", "Thylacine.txt": "Version 3, 29 June 2007", "What the system is made of.txt": "DOSBox-X"}
DISK_CASES = [
    ("the program that makes a disk", "", None),
    ("a part of that program without sources", "m.SOURCES['xxHash'] = ('/nonexistent', False)", "no text for xxHash"),
]
DISK_WANT = {"Stratum/LICENSE": "Version 3, 29 June 2007", "libsodium/LICENSE": "Frank Denis", "BLAKE3/LICENSE_CC0": "CC0", "xxHash/LICENSE": "Yann Collet",
             "What the disk maker is made of.txt": "libsodium"}


def one(case, top, mode="--system", want=WANT):
    name, change, word = case
    out = tempfile.mkdtemp(dir=top) + "/out"
    r = subprocess.run([sys.executable, "-B", "-c", START + change + "\nm.main()", TOOL, mode, out], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if word is not None:
        return r.returncode != 0 and word in r.stdout, name, r.stdout
    missing = []
    for path, says in want.items():
        try:
            with open(os.path.join(out, path), encoding="utf-8", errors="replace") as f:
                if says not in f.read():
                    missing.append(f"{path} without {says!r}")
        except OSError as e:
            missing.append(str(e))
    return r.returncode == 0 and not missing, name, f"{r.stdout}{missing}"


with tempfile.TemporaryDirectory(prefix="tb.licences.") as top, concurrent.futures.ThreadPoolExecutor(4) as pool:
    results = list(pool.map(lambda c: one(c, top), CASES)) + [one(c, top, "--disk-maker", DISK_WANT) for c in DISK_CASES]
for good, name, said in results:
    print(("ok:   " if good else "FAIL: ") + name + ("" if good else f": {said[-600:]}"))
bad = sum(not good for good, _, _ in results)
print("PASS" if not bad else f"{bad} failed")
sys.exit(bool(bad))
