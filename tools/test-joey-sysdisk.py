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
    ("the-system-first", "t_mount(path, len, src, all ? T_MREPL : T_MAFTER)", "t_mount(path, len, src, T_MREPL)", "a file of the owner's"),
    ("without-the-pools-own", "all ? 0 : sysdisk_mine(path, len)", "all || path[0] ? 0 : sysdisk_mine(path, len)", "a fresh pool"),
    ("no-creates", "T_MREPL | T_MCREATE", "T_MREPL", "a fresh pool"),
    ("the-shell-by-its-name-in-the-tree", "sys >= 0 ? t_open(sys, at + 1,", "0 ? t_open(sys, at + 1,", "a shell of the system's"),
    ("the-shell-only-from-the-disk", ": t_open(T_WALK_OPEN_FROM_ROOT, at, sizeof(at) - 1, T_OPATH);", ": -1;", "a shell in the pool"),
    ("the-shell-in-place-of-the-programs", 't_mount("/bin", 4, src, T_MAFTER)', 't_mount("/bin", 4, src, T_MREPL)', "not behind its programs"),
    ("a-shim-is-taken-for-a-shell", ": sh < 0  ?", ": 0  ?", "a shim without a shell"),
    ("the-shims-handle-is-kept", "        (void)t_close(src);\n        long sh", "        long sh", "a shell of the system's"),
    ("a-mount-refused-is-not-read", "        if (rc == 0) rc = t_mount(", "        rc = t_mount(", "mount 1 is refused"),
    ("the-handle-of-its-own-is-kept", "    (void)t_close(own);\n", "", "a fresh pool"),
    ("one-level-alone", "        rc = sysdisk_plan(s, p, path, to, depth + 1, below);\n", "        rc = depth ? 0 : sysdisk_plan(s, p, path, to, depth + 1, below);\n", "a fresh pool"),
    ("lib-by-the-pools-names", "{ \"lib\", SYSDISK_EACH }", "{ \"lib\", SYSDISK_MINE }", "a fresh pool"),
    ("etc-by-the-pools-names", "{ \"etc\", SYSDISK_EACH }", "{ \"etc\", SYSDISK_MINE }", "a fresh pool"),
    ("the-manual-is-the-systems-alone", "{ \"manual\", SYSDISK_MINE }", "{ \"manual\", SYSDISK_ALONE }", "a fresh pool"),
    ("the-deck-is-the-systems-alone", "{ \"deck\", SYSDISK_MINE }", "{ \"deck\", SYSDISK_ALONE }", "the deck"),
    ("all-is-shared", "    return SYSDISK_ALONE;\n", "    return SYSDISK_MINE;\n", "a fresh pool"),
    ("each-below-the-manual-too", "how == SYSDISK_EACH, noted", "how != SYSDISK_ALONE, noted", "below the manual"),
    ("below-the-toolchain-whole", "how == SYSDISK_ALONE ? SYSDISK_MINE : how;", "how;", "a toolchain of the owner's"),
    ("no-place-is-made", "        long made = t_walk_create(pool, name, el,", "        if (depth) goto back;\n        long made = t_walk_create(pool, name, el,", "a fresh pool"),
    ("the-new-place-is-kept-open", "        (void)t_close(made);\n        p = ", "        p = ", "a fresh pool"),
    ("a-place-without-room", "        if (!sysdisk_room(depth + 1)) {", "        if (depth == 0 && !sysdisk_room(1)) {", "more than there is room for, and the pool has none"),
    ("the-systems-files-are-its-directories", "    if (s == -1 || s == -4) return 0;\n", "    if (s == -1) return 0;\n", "a fresh pool"),
    ("asks-the-pool-alone", "    if (s == -1 || s == -4) return 0;\n", "    if (s == -4) return 0;\n", "one that the system does not have"),
    ("hidden-without-a-word", "    } else rc = sysdisk_left(p == -4", "    } else rc = p == -4 ? 0 : sysdisk_left(p == -4", "a file in a directory's place"),
    ("something-else-is-unread", "p == -4 ? \"the pool has something else at \"", "p == -99 ? \"the pool has something else at \"", "a file in a directory's place"),
    ("follows-a-link", "    long fd = t_open(at, name, len, T_OPATH | T_ONOFOLLOW);", "    long fd = t_open(at, name, len, T_OPATH);", "a link in a directory's place"),
    ("no-name-is-an-error", "    if (fd == -2) return -1;", "    if (fd == -99) return -1;", "a fresh pool"),
    ("a-path-ends-early", "len + 2 + el > SYSDISK_PATH", "len + 3 + el > SYSDISK_PATH", "the longest path that there is room for"),
    ("a-path-ends-late", "len + 2 + el > SYSDISK_PATH", "len + 1 + el > SYSDISK_PATH", "one byte more"),
    ("too-long-hides-what-is-seen", "p == -1 && depth != 0 ? sysdisk_alone(too_long, path)", "p == -99 && depth != 0 ? sysdisk_alone(too_long, path)", "a long path that the pool has not"),
    ("unlisted-ends-the-start", "    if (dn < 0 && its) return", "    if (dn < 0) return", "one that cannot be listed"),
    ("unlisted-hides-all", "    if (!noted && sysdisk_note(path, len, dn == 0,", "    if (!noted && dn == 0 && sysdisk_note(path, len, dn == 0,", "a toolchain that cannot be listed"),
    ("unlisted-is-empty", "sysdisk_note(path, len, dn == 0, depth)", "sysdisk_note(path, len, 1, depth)", "a toolchain that cannot be listed"),
    ("an-empty-one-is-shared", "sysdisk_note(path, len, dn == 0, depth)", "sysdisk_note(path, len, 0, depth)", "a fresh pool"),
    ("broken-off-is-the-end", "    return dn < 0 ? sysdisk_below(", "    return dn < -99 ? sysdisk_below(", "one that breaks off"),
    ("the-systems-list-is-the-pools", "    if (dn < 0 && its) return", "    if (dn < 0 && depth == 0) return", "a directory of the system's cannot be listed"),
    ("the-systems-top-ends-early", "    if (dn < 0 && its) return", "    if (dn < 0 && its && depth) return", "the system's top breaks off"),
    ("a-list-is-kept", "{ (void)t_close(list); return sysdisk_left(sysdisk_many, path); }", "return sysdisk_left(sysdisk_many, path);", "one more at the top, with a file in it"),
    ("no-reserve-for-one-with-files", "if (sysdisk_note(path, len, 0, depth) != 0) { (void)", "if (sysdisk_note(path, len, 0, 2) != 0) { (void)", "a top that is full"),
    ("no-reserve-for-a-shared-one", "        if (sysdisk_note(path, len, 0, depth) != 0) return", "        if (sysdisk_note(path, len, 0, 2) != 0) return", "more than there is room for"),
    ("a-top-one-short", "(depth == 1 ? SYSDISK_BINDS :", "(depth == 1 ? SYSDISK_BINDS - 1u :", "a top that is full"),
    ("not-looked-at-is-none", "? -3 : -2;", "? -3 : -1;", "one that cannot be looked at"),
    ("not-let-in-is-unread", "fd == -13 /* -T_E_ACCES */ ? -3 : -2", "-2", "one that no name is looked for in"),
    ("not-let-in-at-the-top", "p == -3 && depth != 0", "p == -3", "a pool that no name is looked for in"),
    ("not-let-in-for-each-name", "        rc = 1;\n", "        rc = 0;\n", "one that no name is looked for in"),
    ("not-let-in-ends-the-start", "return rc < 0 ? rc : 0;", "return rc;", "one that no name is looked for in"),
    ("a-full-pool-ends-the-start", "depth == 0 ? sysdisk_left(refused, path)", "depth == 0 ? sysdisk_no(refused, path)", "a pool that takes no directory"),
    ("a-full-pool-hides-what-is-seen", ": sysdisk_alone(refused, path)", ": sysdisk_left(refused, path)", "a pool that takes no directory"),
    ("no-end-of-the-depth", "#define SYSDISK_DEPTH 8u", "#define SYSDISK_DEPTH 12u", "nine deep"),
    ("the-top-has-no-room-left", "(depth == 1 ? SYSDISK_BINDS : SYSDISK_BINDS - SYSDISK_TOP)", "(depth == 1 ? 48u : 48u)", "more than there is room for"),
    ("the-first-read-alone", "    while (rc == 0 && list >= 0 && (dn = t_readdir(", "    while (rc == 0 && list >= 0 && dn == 0 && (dn = t_readdir(", "more than there is room for"),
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
    ("the-pools-handle-is-kept", "    if (p >= 0) (void)t_close(p);\n", "", "a fresh pool"),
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
def shared():
    """The directories of the system's below /lib and /etc, each of which is a union: they have to fit into joey's table
    with room for what a host owner adds, and into its paths and its depth. Of a line that lets in a whole directory only that
    one is known here; the start says a word when there are too many."""
    found = set()
    for line in (ROOT / "tools/people-image.list").read_text().splitlines():
        words = line.split("#")[0].split()
        if len(words) != 2 or not words[1].startswith(("/lib/", "/etc/")): continue
        parts = words[1].strip("/").split("/")
        for n in range(2, len(parts) + words[1].endswith("/")): found.add("/" + "/".join(parts[:n]))
    return found
def cut(text, a, b):
    assert text.count(a) == 1 and text.count(b) == 1, (a, text.count(a), text.count(b))
    return text[text.index(a):text.index(b)]
def main():
    p = argparse.ArgumentParser(); p.add_argument("--mutants", action="store_true"); p.add_argument("--sanitize", action="store_true")
    p.add_argument("--logs", type=Path, required=True); a = p.parse_args(); a.logs.mkdir(parents=True, exist_ok=True)
    joey = (ROOT / "usr/joey/joey.c").read_text()
    dirs = shared()
    assert "/lib/halcyon/themes" in dirs and len(dirs) <= 32 and max(len(d) for d in dirs) < 100 and max(d.count("/") for d in dirs) < 7, sorted(dirs)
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
