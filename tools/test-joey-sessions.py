#!/usr/bin/env python3
"""joey's look at the memory of four sessions side by side (sessions_beside_each_other), cut out of usr/joey/joey.c and run
over mocked logins. The logins, the shell and the kernel's figures are not here: a boot of an image with the probes has them."""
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
    ("static-is-fine", "was[i].account <= 2", "was[i].account < 0", "a session on a static account"),
    ("shared-is-fine", "was[j].account == was[i].account", "was[j].account < 0", "two sessions on account"),
    ("moved-is-fine", "now[i].account != was[i].account", "now[i].account < 0", "another account than before"),
    ("any-amount", "off < -SESSION_SLACK_KIB || off > SESSION_SLACK_KIB)\n            return", "0)\n            return", "what a session took is not on its account"),
    ("nothing-aside", "{2 * 32 * 1024L, 2 * 64 * 1024L, 0, 0}", "{32 * 1024L, 64 * 1024L, 0, 0}", "joey: four sessions, four accounts;"),
    ("machine-unasked", "gone < takes[0]", "0 && gone < takes[0]", "the machine has not less"),
    ("half-is-enough", "back >= takes[1] - MACHINE_SLACK_KIB", "back >= takes[1] / 2", "a logout gave back KiB, 70086"),
    ("nobody-reaps", "        reap_adopted_orphans();\n", "        if (0) reap_adopted_orphans();\n", "a logout returns it"),
    ("one-look", "looks == 100", "looks == 0", "each pays for its own memory"),
    ("no-slack", "MACHINE_SLACK_KIB 32768L", "MACHINE_SLACK_KIB 0L", "a logout returns it"),
    ("logout-unasked", "if (registry_probe_finish(&ps[1])) return", "if (registry_probe_finish(&ps[1]) > 0) return", "the logout of session, 1"),
    ("crossed-is-fine", "long off = m.taken - now[0].taken;", "long off = 0;", "another's logout changed an account"),
    ("first-number-only", "if (++at < 3) {", "if (++at < 1) {", "joey: four sessions, four accounts;"),
    ("reads-on", "if (c == '\\n') return -1; continue;", "continue;", "no word from session, 0"),
]
def main():
    p = argparse.ArgumentParser(); p.add_argument("--mutants", action="store_true"); p.add_argument("--sanitize", action="store_true")
    p.add_argument("--logs", type=Path, required=True); a = p.parse_args(); a.logs.mkdir(parents=True, exist_ok=True)
    joey = (ROOT / "usr/joey/joey.c").read_text()
    source = joey[joey.index("// Users' memory, side by side "):joey.index("static int registry_login_overlap(void) {")]
    template = (ROOT / "tools/host-tests/joey-sessions.c").read_text(); assert template.count("/* ACTUAL_SESSIONS */") == 1
    cc, extra = sanitizer_cc.select(a.logs, a.sanitize)
    with tempfile.TemporaryDirectory(prefix="joey-sessions-") as tmp:
        for name, old, new, want in [("clean", None, None, None)] + (MUTANTS if a.mutants else []):
            s = source
            if old: assert s.count(old) == 1, (name, s.count(old)); s = s.replace(old, new)
            c = Path(tmp) / (name + ".c"); c.write_text(template.replace("/* ACTUAL_SESSIONS */", s)); exe = c.with_suffix("")
            cmd = [cc, "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror", "-Wno-unused-but-set-variable", str(c), "-o", str(exe)] + extra + shlex.split(os.environ.get("CFLAGS", ""))
            if a.sanitize: cmd += sanitizer_cc.SANITIZE
            sanitizer_cc.build(cmd, a.logs / (name + "-build.log"))
            r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=15); (a.logs / (name + ".log")).write_text(r.stdout + r.stderr)
            sanitizer_cc.check(name, r, want)
            print("PASS " + name + (": " + want if want else ""), flush=True)
if __name__ == "__main__": main()
