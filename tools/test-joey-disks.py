#!/usr/bin/env python3
"""Which disks joey takes from the command line, a virtio slot or a card's file, and what each stratumd is born with
(disks_find, card_open, sd_start), cut out of usr/joey/joey.c and run over a made-up card and spawn. That the two then
serve is a guest's to show."""
from pathlib import Path
from concurrent.futures import ThreadPoolExecutor
import argparse, importlib.util, os, shlex, subprocess, tempfile
ROOT = Path(__file__).resolve().parent.parent
def load(name, path):
    spec = importlib.util.spec_from_file_location(name, ROOT / path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module
sanitizer_cc = load("host_sanitizer_cc", "tools/host-sanitizer-cc.py")
BOTH = "joey and the kernel:"
MUTANTS = [
    ("the-system-can-be-written", '"2", 1, T_OREAD)', '"2", 1, T_ORDWR)', "a card:"),
    ("the-pool-cannot", '"3", 1, T_ORDWR)', '"3", 1, T_OREAD)', "a card:"),
    ("hardware-for-a-card", "(on_card ? 0 : T_CAP_HW_CREATE)", "T_CAP_HW_CREATE", "a card:"),
    ("no-hardware-for-a-slot", "(on_card ? 0 : T_CAP_HW_CREATE)", "0", "two slots:"),
    ("a-card-that-is-remembered", 't_attach_9p_srv(conn, "", 0, 0, 0)', 't_attach_9p_srv(conn, "", 0, 0, 1)', "a card:"),
    ("the-connection-is-kept", "    (void)t_close(conn);\n", "", "a card:"),
    ("the-root-is-kept", "    (void)t_close(root);\n", "", "a card:"),
    ("the-file-is-kept", "    if (on_card) { (void)t_close(d->file); d->file = -1; }\n", "", "a card:"),
    ("the-pipe-is-kept", "    (void)t_close(wr);\n", "", "two slots:"),
    ("the-other-end-is-kept", "    if (pid <= 0) { (void)t_close(*rd); return -1; }", "    if (pid <= 0) return -1;", "a stratumd that does not start:"),
    ("a-start-that-failed-counts", "    if (pid <= 0) {", "    if (pid == 0) {", "a stratumd that does not start:"),
    ("the-file-is-not-given", ".fd_count      = on_card ? 4 : 3", ".fd_count      = 3", "a card:"),
    ("a-word-too-few", "args + (on_card ? 4u : 2u)", "args + 2u", "a card:"),
    ("the-descriptor-is-not-named", "    if (on_card) n = text_put(out, n, given, sizeof(given) - 1);\n", "    (void)given;\n", "a card:"),
    ("any-place-for-the-system", "sys->at != DISK_CARD + CARD_SYSTEM || ", "", "thylacine.system-disk=card/3 thylacine.pool-disk=card/3:"),
    ("any-place-for-the-pool", " || pool->at != DISK_CARD + CARD_POOL)", ")", "thylacine.system-disk=card/2 thylacine.pool-disk=card/2:"),
    ("the-systems-word-alone-is-asked", "if (sys->at >= DISK_CARD || pool->at >= DISK_CARD) {", "if (sys->at >= DISK_CARD) {", "a pool alone on a card:"),
    ("a-pool-without-the-system", "        if (!wanted) return sysdisk_no(\"this image has none", "        if (0) return sysdisk_no(\"this image has none", "a card for an image without the system's disk:"),
    ("a-bad-place-is-no-word", "    return DISK_CARD + (n > 0 ? n : 0);", "    return n < 0 ? n : DISK_CARD + n;", "a pool on a card at no number:"),
    ("any-text-is-a-word", "        if (i > 0 && !bootarg_blank(g_bootargs[i - 1])) continue;\n", "", "words that only end like them:"),
    ("a-tab-is-no-blank", " || c == '\\t'", "", "tabs between the words:"),
    ("a-line-feed-is-no-blank", " || c == '\\n'", "", "a line feed between them:"),
    ("a-form-feed-is-no-blank", " || c == '\\f'", "", "a form feed between them:"),
    ("a-carriage-return-is-no-blank", " || c == '\\r'", "", "a carriage return between them:"),
    ("the-first-of-two", "found == -1 ? i + nlen : BOOTARG_TWICE", "found == -1 ? i + nlen : found", "the system's disk twice:"),
    ("the-third-counts-again", "found == -1 ?", "found < 0 ?", "the system's disk three times:"),
    ("the-pool-may-be-twice", "sys->at == BOOTARG_TWICE || pool->at == BOOTARG_TWICE)\n", "sys->at == BOOTARG_TWICE)\n", "a pool in a slot and on a card:"),
    ("the-pool-is-searched-for", "    if (pool->at < 0) return sysdisk_no(", "    if (pool->at < -1) return sysdisk_no(", "no slot for the pool:"),
    ("a-lever-is-any-start", "(name[nlen - 1] == '=' || bootarg_blank(g_bootargs[i + nlen]))", "1", "a lever: thylacine.leverX thylacine.leverY"),
    ("a-lever-once-alone", "    return bootarg_after(needle, nlen) != -1;", "    return bootarg_after(needle, nlen) >= 0;", "a lever: thylacine.lever thylacine.lever"),
    ("a-disk-is-a-whole-word", "(name[nlen - 1] == '=' || bootarg_blank(", "(bootarg_blank(", "two slots:"),
    ("the-pool-comes-first", "    if (two) {\n        long rd = -1;\n", "    if (sd_start(&pool, \"stratumd\", sd_tail, sizeof(sd_tail) - 1, 12, &up->pool_rd) <= 0) return -1;\n    if (two) {\n        long rd = -1;\n", "two slots:"),
    ("any-build-will-do", "        if ((up->text_len = sysdisk_is_ours(up->sys_root, up->text)) < 0) return -1;\n", "        up->text_len = sysdisk_is_ours(up->sys_root, up->text);\n", "a system disk of another build:"),
    ("one-disk-has-two-keys", "    if (two) {\n        long rd = -1;\n        if (disk_keys_check() != 0) return -1;\n", "    if (disk_keys_check() != 0) return -1;\n    if (two) {\n        long rd = -1;\n", "one disk, and no word for it:"),
    ("one-key-will-do", "        if (disk_keys_check() != 0) return -1;\n", "        (void)disk_keys_check();\n", "one key for both disks:"),
    ("a-refusal-goes-on", "    if (two < 0) return -1;\n", "", "no slot for the system's:"),
    ("a-system-disk-without-a-root", "|| (up->sys_root = sysdisk_attach(rd)) < 0) return -1;", ") return -1;\n        up->sys_root = sysdisk_attach(rd);", "a system disk that nobody serves:"),
    ("a-word-of-the-pools-too-few", "tail, n, 14, &up->pool_rd", "tail, n, 13, &up->pool_rd", "two slots:"),
    ("a-pool-that-takes-no-writes", '        "--fs-workers\\0"\n', '        "--read-only\\0--fs-workers\\0"\n', "two slots:"),
    ("a-word-for-nowhere-is-none", "if (g_bootargs[at] != card[i]) return DISK_NOWHERE;", "if (g_bootargs[at] != card[i]) return -1;", "a thylacine.pool-disk= b:"),
    ("nowhere-for-the-pool-alone", "    if (sys->at == DISK_NOWHERE || pool->at == DISK_NOWHERE)\n", "    if (pool->at == DISK_NOWHERE)\n", "thylacine.pool-disk=3 thylacine.system-disk=:"),
    ("a-bad-word-is-never", "return s < 0 ? SAVE_AFTER_S : s;", "return s < 0 ? 0 : s;", "a thylacine.commit-interval=86401:"),
    ("the-word-is-not-asked", "return s < 0 ? SAVE_AFTER_S : s;", "return SAVE_AFTER_S;", "a thylacine.commit-interval=30:"),
    ("a-day-is-too-long", "bootarg_number(at, 86400 + 1)", "bootarg_number(at, 86400)", "a thylacine.commit-interval=86400:"),
    ("never-in-silence", "if (at != -1 && s <= 0)", "if (at != -1 && s < 0)", "a thylacine.commit-interval=0:"),
    ("a-bad-word-in-silence", "if (at != -1 && s <= 0)", "if (s == 0)", "a thylacine.commit-interval=86401:"),
    ("the-kernel-joins-lines", " || c == '\\n'", "", BOTH),
    ("the-kernel-reads-to-a-nul", " || c == 0;", ";", BOTH),
    ("the-kernel-takes-the-last-of-two", "name, &at) != 1) return false;", "name, &at) == 0) return false;", BOTH),
    ("the-kernel-takes-what-is-cut", "digits == 0 || at == BOOTARGS_READ", "digits == 0", BOTH),
    ("the-kernel-reads-on", "    if (len > BOOTARGS_READ) len = BOOTARGS_READ;\n    u32 at = 0;\n", "    u32 at = 0;\n", BOTH),
    ("the-kernel-takes-any-end", "    if (at < len && !bootargs_blank(args[at])) return false;\n", "", BOTH),
    ("the-kernel-takes-no-digit", "if (digits == 0 || at", "if (at", BOTH),
    ("the-kernel-has-another-limit", "if (v >= limit) return false;", "if (v > limit) return false;", BOTH),
    ("the-kernel-finds-it-inside", "        if (i > 0 && !bootargs_blank(args[i - 1])) continue;\n", "", BOTH),
    ("any-length", "tail_len > 256 || ", "", "more arguments than there is room for"),
    ("news-without-an-image", "return sysdisk_wanted() && disk_at(sys_word", "return disk_at(sys_word", "no news of a card without the image:"),
    ("news-of-the-pool-alone", "== DISK_CARD + CARD_SYSTEM\n", ">= -9\n", "thylacine.pool-disk=card/3:"),
    ("news-of-the-system-alone", "sizeof(pool_word) - 1) == DISK_CARD + CARD_POOL;", "sizeof(pool_word) - 1) >= -9;", "thylacine.system-disk=card/2:"),
    ("the-news-is-not-named", ".argc          = wd_argc + on_card", ".argc          = wd_argc", "news of a card:"),
    ("the-news-is-cut-off", "on_card ? sizeof(wd_argv) : ", "", "news of a card:"),
    ("the-news-is-always-named", "wd_len    = on_card ? sizeof(wd_argv) : sizeof(wd_argv) - sizeof(\"card-notice=3,4\")", "wd_len    = sizeof(wd_argv)", "no news of a card without the image:"),
    ("the-news-is-not-given", ".fd_count      = on_card ? 5 : 3", ".fd_count      = 3", "news of a card:"),
    ("the-ends-are-swapped", "(unsigned int)g_card_notice, (unsigned int)card_wr };", "(unsigned int)card_wr, (unsigned int)g_card_notice };", "news of a card:"),
    ("joey-keeps-a-writer", "    if (card_wr >= 0) (void)t_close(card_wr);\n", "", "news of a card:"),
    ("the-helper-can-read-the-keyboard", "t_dup(console, T_RIGHT_WRITE)", "t_dup(console, 1)", "news of a card:"),
    ("the-helper-has-the-console-itself", "(unsigned int)g_card_notice, (unsigned int)out,", "(unsigned int)g_card_notice, (unsigned int)console,", "news of a card:"),
    ("the-helper-by-its-bare-name", ".name_va = (unsigned long)path,", ".name_va = (unsigned long)name,", "news of a card:"),
    ("a-helper-for-every-boot", "    if (g_card_notice < 0) return;\n", "", "no news of a card without the image:"),
    ("the-reader-is-kept", "    (void)t_close(g_card_notice);\n", "", "news of a card:"),
    ("the-reader-is-named-on", "    g_card_notice = -1;\n    if (pid", "    if (pid", "news of a card:"),
    ("no-word-of-a-full-table", "        if (g_joey_daemon_overflow) t_putstr", "        if (0) t_putstr", "a table with no place for the helper:"),
    ("a-word-of-a-table-with-room", "        if (g_joey_daemon_overflow) t_putstr", "        if (1) t_putstr", "news of a card:"),
    ("no-word-of-a-helper-that-fails", "    else t_putstr(\"joey: card-notice did not", "    else if (0) t_putstr(\"joey: card-notice did not", "a helper that does not start:"),
    ("a-warden-without-its-news", "    if (on_card && t_pipe(&g_card_notice, &card_wr) < 0) {", "    if (on_card && t_pipe(&g_card_notice, &card_wr) < 0 && 0) {", "no pipe for the news:"),
]
# The console's helper says its sentence once, so joey starts it when the console's renderer listens, and before the getty, which does not come back.
LAST = ["wait_for_the_renderer();", "card_notice_start(console_fd);", "session_getty_loop(console_fd, consctl_fd);"]
ORDERS = [
    ("the-helper-before-the-renderer", "    wait_for_the_renderer();\n", ""),
    ("no-helper-at-all", "    card_notice_start(console_fd);\n", ""),
    ("the-helper-behind-the-getty", "    session_getty_loop(console_fd, consctl_fd);\n", "    session_getty_loop(console_fd, consctl_fd);\n    wait_for_the_renderer();\n    card_notice_start(console_fd);\n"),
]
def behind_the_boot(joey):
    end = cut(joey, "joey: t_console_open FAILED -- persisting", "// unreachable -- session_getty_loop never returns")
    calls = [line.strip() for line in end.splitlines() if line.strip() in LAST]
    assert calls == LAST, "the end of the boot: " + " ".join(calls)
def cut(text, a, b):
    assert text.count(a) == 1 and text.count(b) >= 1, (a, text.count(a), text.count(b))
    return text[text.index(a):text.index(b, text.index(a))]
def main():
    p = argparse.ArgumentParser(); p.add_argument("--mutants", action="store_true"); p.add_argument("--sanitize", action="store_true")
    p.add_argument("--logs", type=Path, required=True); a = p.parse_args(); a.logs.mkdir(parents=True, exist_ok=True)
    joey = (ROOT / "usr/joey/joey.c").read_text()
    source = cut(joey, "static char g_bootargs[4096];", "static const char *itoa_dec(") \
        + cut(joey, "static int bootarg_has(const char *needle, long nlen) {", "// Gated on /storm/Makefile") \
        + cut(joey, "static int sysdisk_no(", "// What the pool has in the way") \
        + cut(joey, "static int sysdisk_wanted(void) {", "// Its root, once its server says that it serves.") \
        + cut(joey, "struct disks_up {", "static int sysdisk_dots(")
    behind_the_boot(joey)
    if a.mutants:
        for name, old, new in ORDERS:
            assert joey.count(old) == 1, (name, joey.count(old))
            try: behind_the_boot(joey.replace(old, new))
            except AssertionError as e: print("PASS " + name + ": " + str(e), flush=True)
            else: raise SystemExit("FAIL " + name + ": nobody saw it")
    kernel = cut((ROOT / "kernel/include/thylacine/dtb.h").read_text(), "enum dtb_word {", "enum dtb_word dtb_bootargs_word(") \
        + cut((ROOT / "lib/dtb.c").read_text(), "static bool bootargs_blank(u8 c) {", "static bool dtb_bootargs(")
    template = (ROOT / "tools/host-tests/joey-disks.c").read_text()
    assert template.count("/* ACTUAL_DISKS */") == 1 and template.count("/* ACTUAL_KERNEL */") == 1
    cc, extra = sanitizer_cc.select(a.logs, a.sanitize)
    with tempfile.TemporaryDirectory(prefix="joey-disks-") as tmp:
        def one(case):
            name, old, new, want = case
            s, k = source, kernel
            if old:
                its = k if name.startswith("the-kernel-") else s
                assert its.count(old) == 1, (name, its.count(old))
                if its is k: k = k.replace(old, new)
                else: s = s.replace(old, new)
            c = Path(tmp) / (name + ".c"); c.write_text(template.replace("/* ACTUAL_DISKS */", s).replace("/* ACTUAL_KERNEL */", k)); exe = c.with_suffix("")
            cmd = [cc, "-DTHYLA_BOOT_PROBES=" + str(int(name == "clean-with-probes")), "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror", str(c), "-o", str(exe)] + extra + shlex.split(os.environ.get("CFLAGS", ""))
            if a.sanitize: cmd += sanitizer_cc.SANITIZE
            sanitizer_cc.build(cmd, a.logs / (name + "-build.log"))
            r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=15); (a.logs / (name + ".log")).write_text(r.stdout + r.stderr)
            sanitizer_cc.check(name, r, want)
            return "PASS " + name + (": " + want if want else "")
        for name in ("clean", "clean-with-probes"): print(one((name, None, None, None)), flush=True)
        with ThreadPoolExecutor(4) as four:
            for line in four.map(one, MUTANTS if a.mutants else []): print(line, flush=True)
if __name__ == "__main__": main()
