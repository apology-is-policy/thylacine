// What the tests of OpenGL in the helper share: a display on Metal by ANGLE, and work for the GPU.
#pragma once
#include <epoxy/egl.h>
#include <epoxy/gl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifndef EGL_PLATFORM_ANGLE_ANGLE
#define EGL_PLATFORM_ANGLE_ANGLE 0x3202
#define EGL_PLATFORM_ANGLE_TYPE_ANGLE 0x3203
#define EGL_PLATFORM_ANGLE_TYPE_METAL_ANGLE 0x3489
#endif
static EGLDisplay dpy;
static EGLConfig config;
static EGLContext ctx, other;
static int failed;

static void bad(const char *what)
{
    printf("FAIL: %s (EGL %#x, GL %#x)\n", what, eglGetError(),
           eglGetCurrentContext() ? glGetError() : 0);
    failed = 1;
}

static void need(bool ok, const char *what)
{
    if (!ok) {
        bad(what);
        exit(1);
    }
}

static double ms(void)
{
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6;
}

static void open_display(void)
{
    // As ui/egl-helpers.c asks for them.
    const EGLint metal[] = {EGL_PLATFORM_ANGLE_TYPE_ANGLE, EGL_PLATFORM_ANGLE_TYPE_METAL_ANGLE, EGL_NONE};
    const EGLint wanted[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                             EGL_RED_SIZE, 5, EGL_GREEN_SIZE, 5, EGL_BLUE_SIZE, 5, EGL_ALPHA_SIZE, 0, EGL_NONE};
    const EGLint es[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    static const char *const egl[] = {"EGL_ANGLE_iosurface_client_buffer", "EGL_EXT_device_query",
                                      "EGL_ANGLE_metal_shared_event_sync", "EGL_KHR_fence_sync",
                                      "EGL_KHR_surfaceless_context", "EGL_KHR_create_context"};
    EGLint n = 0;
    double t = ms();

    need(epoxy_has_egl_extension(NULL, "EGL_EXT_platform_base"), "EGL has no platforms: epoxy did not find ANGLE");
    dpy = eglGetPlatformDisplayEXT(EGL_PLATFORM_ANGLE_ANGLE, NULL, metal);
    need(dpy != EGL_NO_DISPLAY && eglInitialize(dpy, NULL, NULL), "no display on Metal");
    need(eglBindAPI(EGL_OPENGL_ES_API) && eglChooseConfig(dpy, wanted, &config, 1, &n) && n == 1, "no config");
    ctx = eglCreateContext(dpy, config, EGL_NO_CONTEXT, es);
    need(ctx && eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx), "no context without a surface");
    other = eglCreateContext(dpy, config, ctx, es);
    need(other != EGL_NO_CONTEXT, "no second context that shares with the first");
    printf("open: %.0f ms; %s; %s\n", ms() - t, glGetString(GL_VERSION), glGetString(GL_RENDERER));
    if (epoxy_is_desktop_gl() || epoxy_gl_version() < 30) {
        bad("this is not OpenGL ES 3");
    }
    for (size_t i = 0; i < sizeof(egl) / sizeof(egl[0]); i++) {
        if (!epoxy_has_egl_extension(dpy, egl[i])) {
            bad(egl[i]);
        }
    }
    if (!epoxy_has_gl_extension("GL_EXT_texture_format_BGRA8888")) {
        bad("GL_EXT_texture_format_BGRA8888");
    }
}

static GLuint framebuffer(GLuint texture)
{
    GLuint fb;

    glGenFramebuffers(1, &fb);
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    need(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "a texture cannot be drawn into");
    return fb;
}

static GLuint texture(int w, int h)
{
    GLuint t;

    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    return t;
}

// A program that gives every pixel of the viewport what the fragment shader makes of it.
static GLuint every_pixel(const char *fs)
{
    static const char *const vs = "#version 300 es\nvoid main() { vec2 p = vec2((gl_VertexID << 1) & 2, "
                                  "gl_VertexID & 2); gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); }";
    const GLenum kinds[] = {GL_VERTEX_SHADER, GL_FRAGMENT_SHADER};
    const char *const texts[] = {vs, fs};
    GLuint p = glCreateProgram();
    GLint ok = 0;

    for (int i = 0; i < 2; i++) {
        GLuint s = glCreateShader(kinds[i]);
        glShaderSource(s, 1, &texts[i], NULL);
        glCompileShader(s);
        glAttachShader(p, s);
    }
    glLinkProgram(p);
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    need(ok, "a program does not link");
    return p;
}

// Work for the GPU that takes a while: `turns` of a loop at every pixel.
static GLuint work_fb, program;
static GLint turns_at;

static void work_init(void)
{
    GLuint vao;

    program = every_pixel("#version 300 es\nprecision highp float; uniform int turns; out vec4 c; void main() "
                          "{ float x = gl_FragCoord.x; for (int i = 0; i < turns; i++) x = fract(sin(x) * 43.7); "
                          "c = vec4(x); }");
    turns_at = glGetUniformLocation(program, "turns");
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    work_fb = framebuffer(texture(1024, 1024));
}

static void work(int turns)
{
    glBindFramebuffer(GL_FRAMEBUFFER, work_fb);
    glViewport(0, 0, 1024, 1024);
    glUseProgram(program);
    glUniform1i(turns_at, turns);
    glDrawArrays(GL_TRIANGLES, 0, 3);
}
