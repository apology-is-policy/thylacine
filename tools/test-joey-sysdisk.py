#!/usr/bin/env python3
"""What joey puts of the system's disk into the tree (sysdisk_plan and the ones around it), cut out of usr/joey/joey.c and
run over two trees in memory. That the mounts do what they say is ls-system-disk's, in a guest."""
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
    ("the-system-first", "g_sysdisk.bind[i].whole ? T_MREPL : T_MAFTER", "T_MREPL", "a file of the owner's"),
    ("one-level-alone", "    if (p >= 0) rc = sysdisk_plan(s, p, path, to, depth + 1);\n", "    if (p >= 0) rc = depth ? 0 : sysdisk_plan(s, p, path, to, depth + 1);\n", "a file of the owner's"),
    ("an-empty-one-hides", "    if (any) return 0;\n", "    if (any || depth > 1) return 0;\n", "an empty directory"),
    ("asks-the-pool-alone", "    if (s == -1) return 0;\n", "    if (s == -1) return sysdisk_left(\"the pool has something else at \", path);\n", "one that the system does not have"),
    ("hidden-without-a-word", "    else if (depth != 0) rc = sysdisk_left(\"the pool has something else at \", path);\n", "    else if (depth != 0) rc = 0;\n", "a file in a directory's place"),
    ("nor-at-the-top", "        } else if (made == -17 /* -T_E_EXIST */) rc = sysdisk_left(\"the pool has something else at \", path);\n", "        } else if (made == -17) rc = 0;\n", "a link in a directory's place"),
    ("follows-a-link", "    long fd = t_open(at, name, len, T_OPATH | T_ONOFOLLOW);", "    long fd = t_open(at, name, len, T_OPATH);", "a link in a directory's place"),
    ("no-name-is-an-error", "    if (fd == -2) return -1;", "    if (fd == -99) return -1;", "a fresh pool"),
    ("a-path-ends-early", "len + 2 + el > SYSDISK_PATH", "len + 3 + el > SYSDISK_PATH", "the longest path that there is room for"),
    ("a-path-ends-late", "len + 2 + el > SYSDISK_PATH", "len + 1 + el > SYSDISK_PATH", "one byte more"),
    ("unlisted-ends-the-start", "    if (list < 0) return depth ? sysdisk_blind(", "    if (list < 0) return depth > 9 ? sysdisk_blind(", "one that cannot be listed"),
    ("unlisted-hides-all", "    if (list < 0) return depth ? sysdisk_blind(unlisted, path, len, depth)", "    if (list < 0) return depth ? sysdisk_left(unlisted, path)", "one that cannot be listed"),
    ("broken-off-is-the-end", "    if (dn < 0) return any ?", "    if (dn < -99) return any ?", "one that breaks off"),
    ("broken-off-twice", "    if (dn < 0) return any ? sysdisk_below(unlisted, path) :", "    if (dn < 0) return 0 ? sysdisk_below(unlisted, path) :", "one that breaks off"),
    ("broken-off-at-once", "sysdisk_below(unlisted, path) : sysdisk_blind(unlisted, path, len, depth);", "sysdisk_below(unlisted, path) : sysdisk_below(unlisted, path);", "one that breaks off at once"),
    ("the-systems-top-ends-early", "    if (dn < 0 && depth == 0) return sysdisk_no(", "    if (dn < -99) return sysdisk_no(", "the system's top breaks off"),
    ("a-list-is-kept", "{ (void)t_close(list); return sysdisk_left(sysdisk_many, path); }", "return sysdisk_left(sysdisk_many, path);", "more that both have files in"),
    ("no-reserve-for-one-behind", "sysdisk_note(path, len, 0, depth) != 0", "sysdisk_note(path, len, 0, 2) != 0", "a top that is full"),
    ("a-top-one-short", "(depth == 1 ? SYSDISK_BINDS :", "(depth == 1 ? SYSDISK_BINDS - 1u :", "a top that is full"),
    ("not-looked-at-is-none", "? -3 : -2;", "? -3 : -1;", "one that cannot be looked at"),
    ("not-let-in-is-unread", "fd == -13 /* -T_E_ACCES */ ? -3 : -2", "-2", "one that no name is looked for in"),
    ("not-let-in-at-the-top", "p == -3 && depth != 0", "p == -3", "a pool that no name is looked for in"),
    ("not-let-in-for-each-name", "        rc = 1;\n", "        rc = 0;\n", "one that no name is looked for in"),
    ("not-let-in-ends-the-start", "return rc < 0 ? rc : 0;", "return rc;", "one that no name is looked for in"),
    ("a-full-pool-ends-the-start", "        else rc = sysdisk_left(\"the pool takes no directory \", path);\n", "        else rc = sysdisk_no(\"the pool takes no directory \", path);\n", "a pool that takes no directory"),
    ("no-end-of-the-depth", "#define SYSDISK_DEPTH 8u", "#define SYSDISK_DEPTH 12u", "nine deep"),
    ("the-top-has-no-room-left", "(depth == 1 ? SYSDISK_BINDS : SYSDISK_BINDS - SYSDISK_TOP)", "(depth == 1 ? 48u : 48u)", "more than there is room for"),
    ("the-first-read-alone", "    while (rc == 0 && (dn = t_readdir(", "    while (rc == 0 && dn == 0 && (dn = t_readdir(", "more than there is room for"),
    ("the-system-unread-is-nothing", "    if (s < 0) return sysdisk_no(\"a directory of its own cannot be read, in \", path);\n", "    if (s < 0) return 0;\n", "a directory of the system's cannot be read"),
    ("the-start-of-the-text", "    int same = n == m;\n", "    int same = n <= m;\n", "a longer text"),
    ("any-build", "same = ours[i] == its[i];", "same = 1;", "another build's"),
    ("an-empty-text", "    if (n <= 0 || m <= 0) return sysdisk_no(\"it does", "    if (n < 0 || m < 0) return sysdisk_no(\"it does", "no text"),
    ("a-pool-does-not-say-so", "    for (unsigned int i = 0; i + 1 < sizeof(pool_says); i++) text[to++] = pool_says[i];\n", "", "a new pool"),
    ("a-pool-is-as-good", "    if (same) return m;\n    int pools = m == n + (long)sizeof(pool_says) - 1;\n", "    int pools = m == n + (long)sizeof(pool_says) - 1;\n    if (same || pools) return m;\n", "the two changed over"),
    ("a-pool-is-another-build", "sysdisk_no(pools ? ", "sysdisk_no(!pools && !n ? ", "the two changed over"),
    ("any-text-so-long-is-a-pool", "pools = its[i] == (i < n ? ours[i] : pool_says[i - n]);", "pools = i < m;", "another build's pool"),
    ("a-pool-of-any-build", "pools = its[i] == (i < n ? ours[i] : pool_says[i - n]);", "pools = i < n || its[i] == pool_says[i - n];", "another build's pool"),
    ("any-line-behind-it-is-a-pool", "pools = its[i] == (i < n ? ours[i] : pool_says[i - n]);", "pools = i >= n || its[i] == ours[i];", "a line that is not a pool's"),
    ("one-key-will-do", "    return one ? sysdisk_no(", "    return one && n < 0 ? sysdisk_no(", "one key for both"),
    ("a-key-by-its-start", "    int one = n == m;\n", "    int one = n <= m;\n", "a key that begins like the other"),
    ("a-key-by-its-length", "one = g_disk_key[0][i] == g_disk_key[1][i];", "one = 1;", "a key for each"),
    ("a-key-unread-is-another", "    if (n <= 0 || m <= 0) return sysdisk_no(\"its key", "    if (n < 0 && m < 0) return sysdisk_no(\"its key", "no key for the pool"),
    ("an-empty-key-is-one", "    if (n <= 0 || m <= 0) return sysdisk_no(\"its key", "    if (n < 0 || m < 0) return sysdisk_no(\"its key", "an empty one"),
    ("no-room-for-a-key", "#define DISK_KEY 8192u", "#define DISK_KEY 3656u", "a key of its real length"),
    ("the-keys-stay", "((volatile char *)g_disk_key[0])[i] = ((volatile char *)g_disk_key[1])[i] = 0;", "((volatile char *)g_disk_key[0])[i] = 0;", "bytes of a key are left"),
    ("a-handle-is-kept", "    (void)t_close(s);\n    return rc;\n", "    return rc;\n", "a fresh pool"),
    ("the-path-stays", "    path[len] = 0;\nout:", "out:", "a directory of the system's cannot be read"),
    ("no-mark", "    if (making < 0 && pool_file(pool, pool_making, \"\", 0) != 0) return -1;\n", "", "a new pool"),
    ("the-mark-comes-late", "    if (making < 0 && pool_file(pool, pool_making, \"\", 0) != 0) return -1;\n\n    static const char *const tmp[] = { \"tmp\" }, *const aurora[] = { \"lib\", \"aurora\" }, *const corvus[] = { \"var\", \"lib\", \"corvus\" };\n    long dir = pool_dir(pool, tmp, 1);\n",
     "    static const char *const tmp[] = { \"tmp\" }, *const aurora[] = { \"lib\", \"aurora\" }, *const corvus[] = { \"var\", \"lib\", \"corvus\" };\n    long dir = pool_dir(pool, tmp, 1);\n    if (making < 0 && pool_file(pool, pool_making, \"\", 0) != 0) return -1;\n", "a cut before step 2"),
    ("the-mark-is-not-looked-at", "    if (making < 0 && !empty) return 0;\n", "    if (!empty) return 0;\n", "a cut before step 2"),
    ("a-full-pool-is-filled", "    if (making < 0 && !empty) return 0;\n", "", "the second start"),
    ("given-away-again", "    else if (unowned) rc = ", "    else rc = ", "the mark in a pool with an owner"),
    ("an-owner-unseen-is-none", "    if (unowned < 0) rc = pool_no(\"nobody can say whether the system has an owner\", \"\");\n    else if (unowned)", "    if (unowned)", "the mark, and an owner that nobody can see"),
    ("half-a-word-stays", "pool_is_empty(dir, nobodys)", "pool_is_empty(dir, \"\")", "a cut before step"),
    ("a-name-that-begins-like-it", "    return i == el && want[i] == 0;", "    return want[i] == 0;", "a name that begins like it"),
    ("one-look-at-the-list", "    while (empty && (dn = t_readdir(list, db,", "    if ((dn = t_readdir(list, db,", "a pool whose top breaks off"),
    ("a-list-unread-is-empty", "    if (list < 0) return -1;\n    int empty = 1;", "    if (list < 0) return 1;\n    int empty = 1;", "a pool whose top cannot be listed"),
    ("a-list-broken-off-is-empty", "    return dn < 0 ? -1 : empty;", "    return empty;", "a pool whose top breaks off"),
    ("one-write", "    while (put < n && (did = t_write(fd, text + put, (size_t)(n - put))) > 0) put += did;\n", "    if ((did = t_write(fd, text + put, (size_t)(n - put))) > 0) put = n;\n", "a new pool"),
    ("a-late-refusal-is-not-read", "    return put == n && closed == 0 ? 0", "    (void)closed; return put == n ? 0", "is refused"),
    ("a-write-refused-is-not-read", "    return put == n && closed == 0 ? 0", "    return closed == 0 ? 0", "is refused"),
    ("an-older-text-stays", "T_OWRITE | T_OTRUNC", "T_OWRITE", "the mark in a pool with an owner"),
    ("a-file-that-is-there-ends-it", "    if (fd == -17 /* -T_E_EXIST */) fd = ", "    if (fd == -99) fd = ", "a cut before step"),
    ("a-directory-that-is-there-ends-it", "made >= 0 || made == -17 /* -T_E_EXIST */ ? sysdisk_dir(", "made >= 0 ? sysdisk_dir(", "a cut before step"),
    ("not-saved", "    if (t_fsync(pool, 0) != 0) return", "    if (0 && t_fsync(pool, 0) != 0) return", "it was not saved when it was whole"),
    ("saved-too-early", "    if (t_unlink(pool, pool_making,", "    if (t_fsync(pool, 0) != 0) return -1;\n    if (t_unlink(pool, pool_making,", "is refused"),
    ("a-save-refused-is-not-read", "    if (t_fsync(pool, 0) != 0) return pool_no(\"it is not saved\", \"\");\n", "    (void)t_fsync(pool, 0);\n", "is refused"),
    ("the-mark-stays-unsaid", "    if (t_unlink(pool, pool_making, sizeof(pool_making) - 1, 0) != 0) return pool_no(\"it keeps the file \", pool_making);\n", "    (void)t_unlink(pool, pool_making, sizeof(pool_making) - 1, 0);\n", "is refused"),
    ("a-handle-of-corvus-is-kept", "    (void)t_close(dir);\n    if (rc != 0) return -1;\n", "    if (rc != 0) return -1;\n", "a new pool"),
    ("a-handle-on-the-way-is-kept", "        if (at != pool) (void)t_close(at);\n", "", "a new pool"),
]
# These write past a buffer, which a sanitized build reports before the case can fail.
REPORTED = {"a-path-ends-late": "global-buffer-overflow"}
def cut(text, a, b):
    assert text.count(a) == 1 and text.count(b) == 1, (a, text.count(a), text.count(b))
    return text[text.index(a):text.index(b)]
def main():
    p = argparse.ArgumentParser(); p.add_argument("--mutants", action="store_true"); p.add_argument("--sanitize", action="store_true")
    p.add_argument("--logs", type=Path, required=True); a = p.parse_args(); a.logs.mkdir(parents=True, exist_ok=True)
    joey = (ROOT / "usr/joey/joey.c").read_text()
    source = cut(joey, "#define SYSDISK_BINDS ", 'static const char sysdisk_srv[]') + cut(joey, "static int sysdisk_no(", "static int sysdisk_wanted(void) {") \
        + cut(joey, "// Reads a small file whole: its length", "// What both servers have once they are started.") \
        + cut(joey, "static int sysdisk_dots(", "#if THYLA_BOOT_PROBES\n// The drainer's promise")
    template = (ROOT / "tools/host-tests/joey-sysdisk.c").read_text(); assert template.count("/* ACTUAL_SYSDISK */") == 1
    cc, extra = sanitizer_cc.select(a.logs, a.sanitize)
    with tempfile.TemporaryDirectory(prefix="joey-sysdisk-") as tmp:
        for name, old, new, want in [("clean", None, None, None)] + (MUTANTS if a.mutants else []):
            s = source
            if old: assert s.count(old) == 1, (name, s.count(old)); s = s.replace(old, new)
            c = Path(tmp) / (name + ".c"); c.write_text(template.replace("/* ACTUAL_SYSDISK */", s)); exe = c.with_suffix("")
            cmd = [cc, "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror", str(c), "-o", str(exe)] + extra + shlex.split(os.environ.get("CFLAGS", ""))
            if a.sanitize: cmd += sanitizer_cc.SANITIZE
            sanitizer_cc.build(cmd, a.logs / (name + "-build.log"))
            r = subprocess.run([str(exe)], capture_output=True, text=True, errors="replace", timeout=15); (a.logs / (name + ".log")).write_text(r.stdout + r.stderr)
            report = REPORTED.get(name) if a.sanitize else None
            sanitizer_cc.check(name, r, report or want, by_sanitizer=bool(report))
            print("PASS " + name + (": " + want if want else ""), flush=True)
if __name__ == "__main__": main()
