#!/usr/bin/env python3
"""What a guest can have QEMU do in turn is bounded: lines in the log (0011) and tries of a picture's size
(0010). The functions are cut out of the patched source and run against a clock of this test's own.

  macrunner/helper/test/bounds.py [<QEMU's source> <virglrenderer's>]     exit 0 pass, 1 fail
"""
import os, pathlib, re, subprocess, sys, tempfile

HERE = pathlib.Path(__file__).resolve()
BUILD = os.environ.get("THYLACINE_MACRUNNER_BUILD") or HERE.parents[3] / "build/macrunner"

STUBS = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define G_USEC_PER_SEC 1000000
#define ARRAY_SIZE(a) (int)(sizeof(a) / sizeof((a)[0]))
#define g_str_has_prefix(s, p) (!strncmp(s, p, strlen(p)))
#define g_mutex_lock(m) (++*(m) == 1 ? 0 : bad("a lock taken twice"))
#define g_mutex_unlock(m) (--*(m) == 0 ? 0 : bad("a lock let go twice"))
#define g_clear_pointer(p, f) do { if (*(p)) { f(*(p)); } *(p) = NULL; } while (0)
typedef int GMutex;
typedef struct Error Error;
static int64_t now_us = 1;
static int64_t g_get_monotonic_time(void) { return now_us; }
static int failed, lines, left_out_told, left_out_sum;
static int bad(const char *what) { printf("FAIL: %s\n", what); return failed = 1; }
static void warn_report(const char *format, unsigned n) { left_out_told++; left_out_sum += n; }
#define warn_reportf_err(e, ...) (lines++)

typedef struct IOSurfaceFrames { uint32_t width, height; } IOSurfaceFrames;
typedef struct { struct { uint32_t width, height; } texture; IOSurfaceFrames *frames; void *iosurface_proxy;
    uint32_t refused_width, refused_height; int64_t refused_until; } DBusDisplayListener;
static int tries, alive;
static IOSurfaceFrames made;
static void dbus_frame_ready(void *o, uint32_t id) {}
static bool iosurface_frames_fit(IOSurfaceFrames *f, uint32_t w, uint32_t h) { return f && f->width == w && f->height == h; }
static void iosurface_frames_free(IOSurfaceFrames *f) { alive--; }
static IOSurfaceFrames *iosurface_frames_new(uint32_t w, uint32_t h, void (*r)(void *, uint32_t), void *o, Error **e)
{
    tries++;
    if (w > 8192) {
        return NULL;
    }
    alive++;
    made = (IOSurfaceFrames){w, h};
    return &made;
}
"""

TEST = r"""
static bool size(DBusDisplayListener *d, uint32_t w, uint32_t h) { d->texture.width = w; d->texture.height = h; return dbus_frames_fit(d); }

static void frames(void)
{
    DBusDisplayListener d = {.iosurface_proxy = &d};

    if (!size(&d, 1280, 800) || !size(&d, 1280, 800) || tries != 1) bad("a size is not made once");
    if (!size(&d, 1920, 1200) || alive != 1) bad("another size does not take the place of the last");
    // Two sizes that cannot be had, in turn, for a minute: a try in ten seconds.
    tries = lines = 0;
    for (int i = 0; i < 60000; i++, now_us += 1000) {
        if (size(&d, 16384, 16384 - i % 2)) bad("frames that were not made are told as made");
    }
    if (tries > 7 || lines != tries) bad("sizes that are refused in turn are tried without end");
    if (alive) bad("the frames of the size before are kept");
    now_us += 20 * G_USEC_PER_SEC;
    tries = 0;
    for (int i = 0; i < 60; i++, now_us += G_USEC_PER_SEC) size(&d, 16384, 9000);
    if (tries != 1) bad("a size that was refused is tried again at every frame");
    // One that can be had comes right after: it is made when the time is over, without another change.
    size(&d, 16384, 16000);
    now_us += 20 * G_USEC_PER_SEC;
    size(&d, 16384, 16001);
    if (size(&d, 1280, 800)) bad("a size is tried at once after another was refused");
    now_us += 11 * G_USEC_PER_SEC;
    if (!size(&d, 1280, 800)) bad("a size that can be had is not tried when the time is over");
    d.iosurface_proxy = NULL;
    if (size(&d, 640, 480)) bad("frames for an app that takes none");
}

static void log_lines(void)
{
    int may = 0, other = 0;

    now_us += 60 * G_USEC_PER_SEC;
    for (int i = 0; i < 1000; i++, now_us += 1000) may += guest_may_log(LINES_GUEST);
    if (may != 10) bad("a program's lines are not ten in ten seconds");
    for (int i = 0; i < 3; i++) other += guest_may_log(LINES_HOST);
    if (other != 3) bad("a program that draws wrongly silences the host's own lines");
    if (left_out_told) bad("what is left out is told too early");
    // The guest ends, and again and again: told once, and no way to more lines.
    for (int i = 0; i < 100; i++, now_us += 1000) {
        guest_log_end();
        may += guest_may_log(LINES_GUEST);
    }
    if (left_out_told != 1 || left_out_sum != 990) bad("what is left out is not told once when the guest ends");
    if (may != 10) bad("a reset gives a program more lines");
    now_us += 11 * G_USEC_PER_SEC;
    if (!guest_may_log(LINES_GUEST)) bad("after ten seconds there are no lines again");
    if (left_out_told != 2 || left_out_sum != 990 + 100) bad("the next line does not tell what was left out since");
}

// Every line that virglrenderer can have, from its source.
static const char *const all[] = {
LINES
};

static void whose_lines(void)
{
    static const char *const hosts[] = {"fence sync object, waiting", "Wait sync failed", "waiting on condition", "renderer poll()",
        "Error switching context", "Error switching surfaceless context"};
    int met[ARRAY_SIZE(hosts)] = {0};

    for (int i = 0; i < ARRAY_SIZE(all); i++) {
        bool host = false;
        for (int j = 0; j < ARRAY_SIZE(hosts); j++) {
            if (strstr(all[i], hosts[j])) {
                host = met[j] = true;
            }
        }
        if ((kind_of_line(all[i]) == LINES_HOST) != host) {
            printf("      %s", all[i]);
            bad(host ? "a line of the host's is counted with a guest's" : "a line of a guest's is counted with the host's");
        }
    }
    for (int j = 0; j < ARRAY_SIZE(hosts); j++) {
        if (!met[j]) bad("virglrenderer has not one of the lines that are the host's");
    }
}

int main(void)
{
    frames();
    log_lines();
    whose_lines();
    if (!failed) printf("PASS: what a guest asks for in turn is bounded\n");
    return failed;
}
"""


def cut(text, start, end):
    found = re.findall(re.escape(start) + r".*?" + end, text, re.S)
    if len(found) != 1:
        sys.exit(f"FAIL: {start!r} is there {len(found)} times")
    return found[0]


def lines_of(file):
    """The lines that a source file of virglrenderer's can write, with the function's name where one begins with it.
    None may begin with anything else that is not in the source: a guest names its contexts."""
    text = file.read_text()
    for m in re.finditer(r'\bvirgl_(?:error|warn)\(\s*"((?:[^"\\]|\\.)*)"([^;]*);', text):
        line = m[1]
        if line.startswith("%"):
            first = re.match(r"[^,]*,\s*(\w+(?:->\w+)*)", m[2])
            if not line.startswith("%s") or not first or first[1] not in ("__func__", "fname"):
                sys.exit(f"FAIL: a line of {file.name} begins with {first and first[1]}: {line}")
            line = re.findall(r"^\w[^;\n]*?\b(\w+)\(", text[:m.start()], re.M)[-1] + line[2:]
        yield f'"{line}"'


def main():
    source, library = map(pathlib.Path, sys.argv[1:3] if len(sys.argv) > 2 else (BUILD / "src/qemu", BUILD / "src/virgl"))
    listener = (source / "ui/dbus-listener.c").read_text()
    virgl = (source / "hw/display/virtio-gpu-virgl.c").read_text()
    if "guest_may_log(kind_of_line(message))" not in virgl or "    guest_log_end();\n" not in virgl:
        sys.exit("FAIL: nobody asks for the bound of the log")
    lines = [line for f in sorted((library / "src").glob("**/*.c")) for line in lines_of(f)]
    if len(lines) < 100:
        sys.exit(f"FAIL: only {len(lines)} lines found in virglrenderer's source")
    text = (STUBS + cut(listener, "static bool dbus_frames_fit(", r"\n}\n") +
            cut(virgl, "enum { LINES_GUEST", r"\nstatic void guest_log_end\(void\)\n.*?\n}\n") +
            TEST.replace("LINES\n}", ",\n".join(lines) + "\n}"))
    with tempfile.TemporaryDirectory() as work:
        c = pathlib.Path(work) / "bounds.c"
        c.write_text(text)
        built = subprocess.run(["cc", "-std=gnu11", "-Wall", "-O1", "-fsanitize=undefined", "-fno-sanitize-recover", "-o", f"{work}/bounds", c])
        if built.returncode:
            sys.exit("FAIL: it does not build")
        return subprocess.run([f"{work}/bounds"]).returncode


if __name__ == "__main__":
    sys.exit(main())
