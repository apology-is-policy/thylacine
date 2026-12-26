#!/usr/bin/env python3
"""joey's question for a system without an owner (owner_of_the_system, say_unreadable), cut out of usr/joey/joey.c and run
over a mocked open. What the getty loop does with the answers is not here: ls-first-start shows it for a disk that answers."""
from pathlib import Path
import argparse, importlib.util, os, shlex, subprocess, tempfile
ROOT = Path(__file__).resolve().parent.parent
def load(name, path):
    spec = importlib.util.spec_from_file_location(name, ROOT / path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module
sanitizer_cc = load("host_sanitizer_cc", "tools/host-sanitizer-cc.py")
MUTANTS = [
    ("every-error-is-an-owner", "? OWNER_THERE : OWNER_UNREADABLE", "? OWNER_THERE : OWNER_THERE", "another error says neither"),
    ("nothing-is-there", "fd == -2 /* -T_E_NOENT */ ?", "fd == -3 ?", "a mark that is not there says that there is an owner"),
    ("at-once", "(err != -5 /* -T_E_IO */ && looks < GETTY_LOOKS)", "(0 && looks < GETTY_LOOKS)", "want of memory tells nobody to cut the power"),
    ("never", "looks < GETTY_LOOKS)", "looks < 1000)", "until it does not pass"),
    ("shut-later", "err != -5 /* -T_E_IO */ && ", "", "a file server that is shut is said at once"),
    ("again-and-again", "if (told || (", "if ((", "until it does not pass"),
    ("to-the-log", "(void)t_write(console, what, n);", "(void)t_write(console, what, 0); t_putstr(what);", "on the console, which the log need not reach"),
    ("each-look", "if (looks == 1) {", "if (looks) {", "it is said once"),
]
def main():
    p = argparse.ArgumentParser(); p.add_argument("--mutants", action="store_true"); p.add_argument("--sanitize", action="store_true")
    p.add_argument("--logs", type=Path, required=True); a = p.parse_args(); a.logs.mkdir(parents=True, exist_ok=True)
    joey = (ROOT / "usr/joey/joey.c").read_text()
    looks = [l for l in joey.splitlines() if l.startswith("#define GETTY_LOOKS ")]
    assert len(looks) == 1
    source = looks[0] + "\n" + joey[joey.index("enum owner {"):joey.index("// session_getty_loop -- the getty.")]
    source = source.split("\n// Whether /ctl/power")[0]
    template = (ROOT / "tools/host-tests/joey-owner.c").read_text(); assert template.count("/* ACTUAL_OWNER */") == 1
    cc, extra = sanitizer_cc.select(a.logs, a.sanitize)
    with tempfile.TemporaryDirectory(prefix="joey-owner-") as tmp:
        for name, old, new, want in [("clean", None, None, None)] + (MUTANTS if a.mutants else []):
            s = source
            if old: assert s.count(old) == 1, (name, s.count(old)); s = s.replace(old, new)
            c = Path(tmp) / (name + ".c"); c.write_text(template.replace("/* ACTUAL_OWNER */", s)); exe = c.with_suffix("")
            cmd = [cc, "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror", str(c), "-o", str(exe)] + extra + shlex.split(os.environ.get("CFLAGS", ""))
            if a.sanitize: cmd += sanitizer_cc.SANITIZE
            sanitizer_cc.build(cmd, a.logs / (name + "-build.log"))
            r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=15); (a.logs / (name + ".log")).write_text(r.stdout + r.stderr)
            sanitizer_cc.check(name, r, want)
            print("PASS " + name + (": " + want if want else ""), flush=True)
if __name__ == "__main__": main()
