#!/usr/bin/env python3
"""How joey reads warden's line and asks for /srv/net (joey_read_ready_line, joey_open_net), cut out of usr/joey/joey.c and
run over a mocked pipe, name and clock. That warden starts a netd that died just then is net-again-boot's, in a guest."""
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
    ("any-tail", "if (words[w][i] || (line[i] && line[i] != ' ')) continue;", "if (words[w][i]) continue;", "another line"),
    ("any-start-of-a-word", "if (words[w][i] || (line[i] && line[i] != ' ')) continue;", "if (line[i] && line[i] != ' ') continue;", "another line"),
    ("a-name-that-goes-on", "if (!name[n] && (!line[i + n] || line[i + n] == ' '))", "if (!name[n])", "another name is not netd"),
    ("the-start-of-the-name", "if (!name[n] && (", "if ((", "another name is not netd"),
    ("the-first-name-alone", "            while (line[i] && line[i] != ' ') i++;", "            while (line[i]) i++;", "netd among others"),
    ("the-last-word-is-kept", "    *netd = 0;\n", "", "the two words alone"),
    ("a-byte-of-nothing", "line[got] == '\\0' || ++got", "++got", "a byte of nothing in it"),
    ("no-end", "|| ++got == sizeof(line)) return -1;", ") return -1;\n        if (++got == sizeof(line) - 1) break;", "a line without an end"),
    ("asks-once", "root >= 0 || !kept", "root >= 0 || kept || !kept", "one that comes back is waited for"),
    ("waits-for-nobody", "root >= 0 || !kept", "root >= 0 || kept < 0", "nobody waits for a netd that warden does not keep"),
    ("says-each-time", "if (i == 0) t_putstr", "t_putstr", "and said once"),
    ("counts-tries-alone", "now.tv_sec - t0.tv_sec >= NET_OPEN_SEC ||", "", "opens that take long count"),
    ("trusts-the-clock", "i >= NET_OPEN_SEC * 1000000L / NET_OPEN_PACE_US", "i >= 100000", "nor with a clock that stands"),
    ("gives-up-early", "#define NET_OPEN_SEC     15", "#define NET_OPEN_SEC     5", "one that comes back is waited for"),
]
def cut(text, a, b):
    assert text.count(a) == 1 and text.count(b) == 1, (text.count(a), text.count(b))
    return text[text.index(a):text.index(b)]
def main():
    p = argparse.ArgumentParser(); p.add_argument("--mutants", action="store_true"); p.add_argument("--sanitize", action="store_true")
    p.add_argument("--logs", type=Path, required=True); a = p.parse_args(); a.logs.mkdir(parents=True, exist_ok=True)
    source = cut((ROOT / "usr/joey/joey.c").read_text(), "// The first line on a readiness pipe",
                 "// What the boot check of the compositor's tree found.")
    template = (ROOT / "tools/host-tests/joey-warden.c").read_text(); assert template.count("/* ACTUAL_WARDEN */") == 1
    cc, extra = sanitizer_cc.select(a.logs, a.sanitize)
    with tempfile.TemporaryDirectory(prefix="joey-warden-") as tmp:
        for name, old, new, want in [("clean", None, None, None)] + (MUTANTS if a.mutants else []):
            s = source
            if old: assert s.count(old) == 1, (name, s.count(old)); s = s.replace(old, new)
            c = Path(tmp) / (name + ".c"); c.write_text(template.replace("/* ACTUAL_WARDEN */", s)); exe = c.with_suffix("")
            cmd = [cc, "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror", str(c), "-o", str(exe)] + extra + shlex.split(os.environ.get("CFLAGS", ""))
            if a.sanitize: cmd += sanitizer_cc.SANITIZE
            sanitizer_cc.build(cmd, a.logs / (name + "-build.log"))
            r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=15); (a.logs / (name + ".log")).write_text(r.stdout + r.stderr)
            sanitizer_cc.check(name, r, want)
            print("PASS " + name + (": " + want if want else ""), flush=True)
if __name__ == "__main__": main()
