#!/usr/bin/env python3
"""test-libcxx-copy.py: libc++'s copy_file on Thylacine says "copied" of a whole copy, and of nothing else.

The function is taken as the series in usr/ports/llvm/patches writes it, compiled for this machine over a read and a write of the
test's own, and asked: calls that move a part of what they were asked to, calls that a signal broke off, an error of the first
buffer, of a middle one and of the last, a write that takes nothing, a close that says what the writes did not, and a real file
with a limit of size. Then again with a fault planted in it, which has to be seen.
"""
import glob, os, re, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HARNESS = r"""
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <new>
#include <string>
#include <sys/resource.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
using namespace std;
struct FileDescriptor { int fd; };
static error_code capture_errno() { return error_code(errno, generic_category()); }

// What the calls are to do: at most `most` bytes each (a write a quarter of that, so that one read is several writes), every `broken`th call broken off by a signal, and an error (or, with 0,
// nothing taken) once `after` bytes have gone.
static struct Calls { string from, to; size_t at = 0, most = SIZE_MAX; int broken = 0, calls = 0; long reads_end = -1, writes_end = -1; int error = 0, close_error = 0, closed = 0; } c;
static ssize_t test_read(int fd, void* to, size_t n) {
    if (fd >= 0) return read(fd, to, n);
    if (c.broken && ++c.calls % c.broken == 0) { errno = EINTR; return -1; }
    if (c.reads_end >= 0 && c.at >= (size_t)c.reads_end) { errno = c.error; return -1; }
    n = min(min(n, c.most), c.from.size() - c.at);
    memcpy(to, c.from.data() + c.at, n); c.at += n;
    return n;
}
static ssize_t test_write(int fd, const void* from, size_t n) {
    if (fd >= 0) return write(fd, from, n);
    if (c.broken && ++c.calls % c.broken == 0) { errno = EINTR; return -1; }
    if (c.writes_end >= 0) {
        if (c.to.size() >= (size_t)c.writes_end) { if (!c.error) return 0; errno = c.error; return -1; }
        n = min(n, (size_t)c.writes_end - c.to.size());
    }
    n = min(n, c.most / 4 + 1); c.to.append((const char*)from, n);
    return n;
}
[[maybe_unused]] static int test_close(int fd) {
    if (fd >= 0) return close(fd);
    ++c.closed; if (!c.close_error) return 0;
    errno = c.close_error; return -1;
}
#define read test_read
#define write test_write
#define close test_close
@FUNCTION@
#undef read
#undef write
#undef close

static int red;
static void say(const char* name, bool ok) { printf("%s %s\n", ok ? "ok  " : "RED ", name); red += !ok; }
static string bytes(size_t n) { string s(n, 0); for (size_t i = 0; i < n; ++i) s[i] = char(i * 31 + i / 251); return s; }
static bool copies(Calls calls, error_code want) {
    c = calls; error_code ec = make_error_code(errc::owner_dead); FileDescriptor in{-1}, out{-2};
    bool said = copy_file_impl(in, out, ec);
    // Closed once, by the function after the last write or by its caller's FileDescriptor.
    return said == !want && ec == want && (want || c.to == c.from) && c.from.compare(0, c.to.size(), c.to) == 0 && (c.closed ? c.closed == 1 && out.fd == -1 : want && out.fd == -2);
}
int main(int, char** argv) {
    alarm(4);
    for (size_t n : {size_t(0), size_t(1), size_t(65535), size_t(65536), size_t(65537), size_t(300000)}) {
        Calls whole; whole.from = bytes(n);
        say(("a file of " + to_string(n) + " bytes").c_str(), copies(whole, {}));
        Calls parts = whole; parts.most = 4099; say("  in parts", copies(parts, {}));
        Calls broken = parts; broken.broken = 3; say("  and broken off by signals", copies(broken, {}));
        Calls late = whole; late.close_error = ENOSPC; say("  a disk that says at the close that it is full", copies(late, error_code(ENOSPC, generic_category())) && c.to == c.from);
        if (!n) continue;
        for (long at : {0L, long(n / 2), long(n - 1)}) {
            Calls full = whole; full.writes_end = at; full.error = ENOSPC;
            say(("  a disk that is full at " + to_string(at)).c_str(), copies(full, error_code(ENOSPC, generic_category())));
            full.error = 0; say("  a write that takes nothing there", copies(full, make_error_code(errc::io_error)));
            Calls bad = whole; bad.most = 1000; bad.reads_end = at; bad.error = EIO;
            say("  a read that fails there", copies(bad, error_code(EIO, generic_category())) || (at && at > (long)n - 1000 && copies(bad, {})));
        }
    }
    // A real file.
    string dir = argv[1], big = bytes(1000000); FILE* f = fopen((dir + "/from").c_str(), "wb"); fwrite(big.data(), 1, big.size(), f); fclose(f);
    signal(SIGXFSZ, SIG_IGN);
    for (rlim_t limit : {rlim_t(RLIM_INFINITY), rlim_t(700001)}) {
        rlimit r{limit, RLIM_INFINITY}; setrlimit(RLIMIT_FSIZE, &r);
        FileDescriptor in{open((dir + "/from").c_str(), O_RDONLY)}, out{open((dir + "/to").c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600)}; error_code ec;
        bool said = copy_file_impl(in, out, ec); close(in.fd); if (out.fd != -1) close(out.fd);
        struct stat s; off_t there = stat((dir + "/to").c_str(), &s) ? -1 : s.st_size;
        if (limit == RLIM_INFINITY) say("a real file", said && !ec && there == 1000000);
        else say("a real file that may not grow so large", !said && ec == error_code(EFBIG, generic_category()) && there < 1000000);
    }
    printf("%d red\n", red);
    return red != 0;
}
"""
FAULTS = {
    "an error of write is not looked at": ("      if (now < 0) {\n        ec = capture_errno();\n        return false;\n      }\n", "      if (now < 0)\n        break;\n"),
    "an error of read is the end of the file": ("    if (there < 0) {\n      ec = capture_errno();\n      return false;\n    }\n    if (there == 0)", "    if (there <= 0)"),
    "a part that was written counts as all": ("      done += now;", "      done = there;"),
    "the rest is written from the start": ("buffer.get() + done", "buffer.get()"),
    "a signal ends the writing": ("      if (now < 0 && errno == EINTR)\n        continue;\n", ""),
    "a signal ends the reading": ("    if (there < 0 && errno == EINTR)\n      continue;\n", ""),
    "a write that takes nothing is asked for ever": ("      if (now == 0) {\n        ec = make_error_code(errc::io_error);\n        return false;\n      }\n", ""),
    "the error of before stays": ("  ec.clear();\n", ""),
    "an error of close is not looked at": ("  if (closed < 0) {\n    ec = capture_errno();\n    return false;\n  }\n", "  (void)closed;\n"),
    "the close is left to the destructor": ("  int closed  = ::close(write_fd.fd);\n  write_fd.fd = -1;\n", "  int closed  = 0;\n"),
    "a closed descriptor is closed again": ("  write_fd.fd = -1;\n", ""),
}


def function(patches=None):
    """copy_file_impl for Thylacine: as the last patch that has all of it writes it, with the hunks of the later ones."""
    found = None
    for path in patches or sorted(glob.glob(f"{ROOT}/usr/ports/llvm/patches/*.patch")):
        lines = open(path, errors="replace").read().split("\n")
        text = "\n".join(l[1:] for l in lines if l.startswith("+") and not l.startswith("+++")) + "\n"
        m = re.search(r"^#elif defined\(_LIBCPP_FILESYSTEM_USE_READ_WRITE\)\n(bool copy_file_impl\(.*?^\}\n)", text, re.S | re.M)
        if m:
            found = m[1]
            continue
        for hunk in re.findall(r"^@@ [^\n]* @@ bool copy_file_impl\([^\n]*\n((?:[ +-][^\n]*\n)+)", "\n".join(lines), re.M) if found else []:
            rows = hunk.split("\n-- \n")[0].rstrip("\n").split("\n")
            before, after = ("".join(l[1:] + "\n" for l in rows if l[0] in kinds) for kinds in (" -", " +"))
            if found.count(before) != 1:
                sys.exit(f"FAIL {os.path.basename(path)} changes a copy_file_impl, and its place in the one for Thylacine is there {found.count(before)} times")
            found = found.replace(before, after)
    return found


def drive(job):
    n, name, text, d = job
    where = f"{d}/{n}"
    os.mkdir(where)
    open(f"{where}/t.cpp", "w").write(HARNESS.replace("@FUNCTION@", text))
    r = subprocess.run(["c++", "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", "-o", f"{where}/t", f"{where}/t.cpp"], capture_output=True, text=True)
    if r.returncode:
        return name, None, r.stderr[-1500:]
    r = subprocess.run([f"{where}/t", where], capture_output=True, text=True)
    return name, r.returncode, r.stdout


def main():
    text = function()
    if not text:
        sys.exit("FAIL no patch in usr/ports/llvm/patches has copy_file_impl for Thylacine")
    jobs = [("", text)]
    for name, (a, b) in FAULTS.items():
        if text.count(a) != 1:
            sys.exit(f"FAIL {name}: its place is there {text.count(a)} times")
        jobs.append((name, text.replace(a, b)))
    bad = 0
    with tempfile.TemporaryDirectory() as d, ThreadPoolExecutor(3) as pool:
        for name, rc, out in pool.map(drive, [(n, *j, d) for n, j in enumerate(jobs)]):
            reds = out.count("RED ")
            if not name:
                ok, said = rc == 0 and out.endswith("\n0 red\n") and out.count("ok  ") > 50, f"the copy as it is: {out.count('ok  ')} cases, {reds} red"
            else:
                # Compiled, and red or never done.
                ok, said = rc is not None and rc != 0, f"planted: {name}: {reds} red" + (", and it never ended" if rc == -14 else "")
            bad += not ok
            print(("PASS " if ok else "FAIL ") + said + ("" if ok else "\n" + out))
    print("test-libcxx-copy.py: " + ("FAIL" if bad else "PASS"))
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
