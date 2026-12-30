#!/usr/bin/env python3
"""What joey says of the children that end (say_reaped, reap_adopted_orphans, wait_session), cut out of usr/joey/joey.c and
run over a made-up wait: the words, whose end is said at once, and each line in one console write, since whoever watched the
same server says so in the same moment."""
from pathlib import Path
from concurrent.futures import ThreadPoolExecutor
import argparse, importlib.util, os, re, shlex, subprocess, tempfile
ROOT = Path(__file__).resolve().parent.parent
def load(name, path):
    spec = importlib.util.spec_from_file_location(name, ROOT / path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module
sanitizer_cc = load("host_sanitizer_cc", "tools/host-sanitizer-cc.py")
PIECES = "for (size_t i = 0; i < sizeof(line) / sizeof(line[0]); i++) t_putstr(line[i]);"
WHOLE = "joey_put_line(line, sizeof(line) / sizeof(line[0]));"
WHOLE_LINE = "a write that is no whole line"
MUTANTS = [
    ("in-pieces", '        "\\n",\n    };\n    ' + WHOLE, '        "\\n",\n    };\n    ' + PIECES, WHOLE_LINE),
    ("the-count-in-pieces", '"\\n" };\n        ' + WHOLE, '"\\n" };\n        ' + PIECES, WHOLE_LINE),
    ("a-long-line-without-its-end", "    if (len == 0 || line[len - 1] != '\\n') line[len++] = '\\n';\n", "", WHOLE_LINE),
    ("a-kill-is-an-exit", 'WAIT_IF_SIGNALED(st) ? " signal=" : " status="', '" status="', "a sweep:"),
    ("the-other-number", "WAIT_IF_SIGNALED(st) ? WAIT_TERMSIG(st) : WAIT_EXITSTATUS(st)", "WAIT_IF_SIGNALED(st) ? WAIT_EXITSTATUS(st) : WAIT_TERMSIG(st)", "a sweep:"),
    ("a-server-is-an-orphan", 'dn ? "joey: DAEMON EXITED: "', '0 ? "joey: DAEMON EXITED: "', "a sweep:"),
    ("no-name", 'dn ? dn : ""', '""', "a sweep:"),
    ("a-full-table-is-routine", "           : g_joey_daemon_overflow\n", "           : 0\n", "a full table:"),
    ("a-full-table-is-believed", "g_joey_daemon_overflow ? (const char *)0", "0 ? (const char *)0", "a full table:"),
    ("an-orphan-at-once", "if (g_joey_daemon_overflow || joey_daemon_name(r)) {", "if (1) {", "a session:"),
    ("a-server-later", "if (g_joey_daemon_overflow || joey_daemon_name(r)) {", "if (0) {", "a session:"),
    ("unknown-later", "if (g_joey_daemon_overflow || joey_daemon_name(r)) {", "if (joey_daemon_name(r)) {", "a session with a full table:"),
    ("all-of-them", "itoa_dec((long)(n - SESSION_ORPHANS)", "itoa_dec((long)n", "a session with many orphans:"),
    ("nobody-waits-for-the-login", "            (void)t_wait_pid_for((int)lpid, 0, &st);", "           ", "a wait without an answer:"),
    ("the-sweep-blocks", "WAIT_WNOHANG | WAIT_PACKED", "WAIT_PACKED", "a sweep that blocks"),
    ("the-sweep-asks-for-the-raw-word", "WAIT_WNOHANG | WAIT_PACKED", "WAIT_WNOHANG", "tells no death by note from an exit"),
]
def cut(text, a, b):
    assert text.count(a) == 1, (text.count(a), a)
    i = text.index(a)
    return text[i:text.index(b, i)]
def main():
    p = argparse.ArgumentParser(); p.add_argument("--mutants", action="store_true"); p.add_argument("--sanitize", action="store_true")
    p.add_argument("--logs", type=Path, required=True); a = p.parse_args(); a.logs.mkdir(parents=True, exist_ok=True)
    joey = (ROOT / "usr/joey/joey.c").read_text()
    source = cut(joey, "// One console write: another process's line", "static char g_bootargs[4096];") \
        + cut(joey, "static const char *itoa_dec(", "\n}\n") + "\n}\n" \
        + cut(joey, "#define JOEY_DAEMON_MAX ", "// The first line on a readiness pipe") \
        + cut(joey, "static void say_reaped(", "// session_getty_loop -- ")
    words = "\n".join(re.findall(r"^#define WAIT_(?:WNOHANG|PACKED|EXITSTATUS|IF_SIGNALED|TERMSIG)\b.*$", (ROOT / "usr/lib/libt/include/thyla/syscall.h").read_text(), re.M))
    assert words.count("#define") == 5, words
    template = (ROOT / "tools/host-tests/joey-reaped.c").read_text(); marks = ("/* ACTUAL_WAIT */", "/* ACTUAL_REAPED */"); assert all(template.count(m) == 1 for m in marks)
    cc, extra = sanitizer_cc.select(a.logs, a.sanitize)
    with tempfile.TemporaryDirectory(prefix="joey-reaped-") as tmp:
        def one(case):
            name, old, new, want = case; s = source
            if old: assert s.count(old) == 1, (name, s.count(old)); s = s.replace(old, new)
            c = Path(tmp) / (name + ".c"); c.write_text(template.replace(marks[0], words).replace(marks[1], s)); exe = c.with_suffix("")
            cmd = [cc, "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror", str(c), "-o", str(exe)] + extra + shlex.split(os.environ.get("CFLAGS", ""))
            if new and "t_putstr" in new: cmd.append("-DIN_PIECES")
            if a.sanitize: cmd += sanitizer_cc.SANITIZE
            sanitizer_cc.build(cmd, a.logs / (name + "-build.log"))
            r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=15); (a.logs / (name + ".log")).write_text(r.stdout + r.stderr)
            sanitizer_cc.check(name, r, want)
            return "PASS " + name + (": " + want if want else "")
        with ThreadPoolExecutor(4) as pool:
            for line in pool.map(one, [("clean", None, None, None)] + (MUTANTS if a.mutants else [])): print(line, flush=True)
if __name__ == "__main__": main()
