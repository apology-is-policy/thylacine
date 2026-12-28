#!/usr/bin/env python3
"""test-webkit-nogl.py: usr/ports/webkit/nogl/mknogl.py over small headers in Khronos' form.

The two libraries have to define every function the headers declare, answer as an EGL without a display, and end the program
at a call to GLES by its name. A header the generator cannot read whole has to be refused: a name left out would otherwise be
found missing hours later, by the engine's link.
"""
import os, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
GEN = os.path.join(ROOT, "usr/ports/webkit/nogl/mknogl.py")
CC = os.environ.get("CC", "cc")
EGL = """#pragma once
#define EGLAPI extern
#define EGLAPIENTRY
typedef unsigned EGLBoolean; typedef void *EGLDisplay; typedef int EGLint; typedef void *EGLNativeDisplayType;
#define EGL_BAD_DISPLAY 0x3008
/* EGLAPI void EGLAPIENTRY eglInAComment (void); */
typedef void (EGLAPIENTRY* PFNEGLPROC) (EGLint a);
EGLAPI EGLDisplay EGLAPIENTRY eglGetDisplay (EGLNativeDisplayType display_id);
EGLAPI EGLint EGLAPIENTRY eglGetError (void);
EGLAPI const char *EGLAPIENTRY eglQueryString (EGLDisplay dpy, EGLint name);
EGLAPI EGLBoolean EGLAPIENTRY eglInitialize (EGLDisplay dpy, EGLint *major,
    EGLint *minor);
"""
GLES = """#pragma once
#define GL_APICALL extern
#define GL_APIENTRY
typedef unsigned GLbitfield; typedef unsigned char GLubyte;
GL_APICALL void GL_APIENTRY glClear (GLbitfield mask);
GL_APICALL const GLubyte *GL_APIENTRY glGetString (unsigned name);
"""
USE = """#include <EGL/egl.h>
#include <GLES3/gl32.h>
int main(int c, char** v) {
    int a, b; (void)v;
    if (eglGetDisplay(0) || eglInitialize(0, &a, &b) || eglQueryString(0, 1) || eglGetError() != EGL_BAD_DISPLAY) return 9;
    if (c > 1) glClear(0);
    return 0;
}
"""


def main():
    red = 0

    def look(name, ok, saw=""):
        nonlocal red
        red += not ok
        print(("ok   " if ok else "RED  ") + name + ("" if ok else f": {saw!r}"))

    with tempfile.TemporaryDirectory() as d:
        def generate(egl, gles):
            for path, text in (("EGL/egl.h", egl), ("GLES3/gl32.h", gles)):
                os.makedirs(os.path.dirname(f"{d}/{path}"), exist_ok=True)
                open(f"{d}/{path}", "w").write(text)
            return subprocess.run([sys.executable, "-B", GEN, d, d], capture_output=True, text=True)

        r = generate(EGL, GLES)
        look("both headers are read", r.returncode == 0 and r.stdout == "egl.c: 4 functions\ngles.c: 2 functions\n", r.stdout + r.stderr)
        open(f"{d}/use.c", "w").write(USE)
        r = subprocess.run([CC, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", f"-I{d}", f"{d}/use.c", f"{d}/egl.c", f"{d}/gles.c", "-o", f"{d}/use"],
                           capture_output=True, text=True)
        look("a program finds every name", r.returncode == 0, r.stderr[:300])
        if r.returncode:
            sys.exit(1)
        r = subprocess.run([f"{d}/use"], capture_output=True, text=True)
        look("there is no display", r.returncode == 0, r.returncode)
        r = subprocess.run([f"{d}/use", "draw"], capture_output=True, text=True)
        look("a call to GLES ends the program by its name", r.returncode < 0 and r.stderr.startswith("glClear: "), (r.returncode, r.stderr))
        for name, egl, gles in (
                ("a declaration in another form", EGL, GLES + "GL_APICALL void glOdd (int a);\n"),
                ("a function declared twice", EGL + "EGLAPI EGLint EGLAPIENTRY eglGetError (void);\n", GLES),
                ("a header without functions", EGL, "#pragma once\n")):
            r = generate(egl, gles)
            look(name + " is refused", r.returncode != 0 and "mknogl: " in r.stderr, (r.returncode, r.stdout))
    sys.exit(1 if red else 0)


if __name__ == "__main__":
    main()
