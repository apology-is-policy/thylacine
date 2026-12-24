// What the patches in ../../qemu-patches and ../../virgl-patches take for granted of OpenGL in the
// helper, tried without a machine: epoxy finds ANGLE beside the program, ANGLE gives OpenGL ES 3 on
// Metal, a picture copied into an IOSurface lands there whole, the right way up and as blue, green, red,
// alpha, and a Metal event tells when; and a thread that waits for the GPU does not hold up another's
// calls. It also says what the parts of a frame cost. angle.sh builds and runs it.
#include <IOSurface/IOSurface.h>
#include <epoxy/egl.h>
#include <epoxy/gl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#ifndef EGL_PLATFORM_ANGLE_ANGLE
#define EGL_PLATFORM_ANGLE_ANGLE 0x3202
#define EGL_PLATFORM_ANGLE_TYPE_ANGLE 0x3203
#define EGL_PLATFORM_ANGLE_TYPE_METAL_ANGLE 0x3489
#endif
#ifndef EGL_IOSURFACE_ANGLE
#define EGL_IOSURFACE_ANGLE 0x3454
#define EGL_IOSURFACE_PLANE_ANGLE 0x345A
#define EGL_TEXTURE_TYPE_ANGLE 0x345C
#define EGL_TEXTURE_INTERNAL_FORMAT_ANGLE 0x345D
#endif
#ifndef EGL_METAL_DEVICE_ANGLE
#define EGL_METAL_DEVICE_ANGLE 0x34A6
#endif
#ifndef EGL_SYNC_METAL_SHARED_EVENT_ANGLE
#define EGL_SYNC_METAL_SHARED_EVENT_ANGLE 0x34D8
#define EGL_SYNC_METAL_SHARED_EVENT_OBJECT_ANGLE 0x34D9
#define EGL_SYNC_METAL_SHARED_EVENT_SIGNAL_VALUE_LO_ANGLE 0x34DA
#define EGL_SYNC_METAL_SHARED_EVENT_SIGNAL_VALUE_HI_ANGLE 0x34DB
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

// An IOSurface as a texture, as ui/iosurface-frames.m makes one.
static IOSurfaceRef surface(int w, int h, GLuint *fb)
{
    const EGLint attribs[] = {EGL_WIDTH, w, EGL_HEIGHT, h, EGL_IOSURFACE_PLANE_ANGLE, 0,
                              EGL_TEXTURE_TARGET, EGL_TEXTURE_2D, EGL_TEXTURE_FORMAT, EGL_TEXTURE_RGBA,
                              EGL_TEXTURE_INTERNAL_FORMAT_ANGLE, GL_BGRA_EXT,
                              EGL_TEXTURE_TYPE_ANGLE, GL_UNSIGNED_BYTE, EGL_NONE};
    IOSurfaceRef s = IOSurfaceCreate((CFDictionaryRef) @{
        (id)kIOSurfaceWidth : @(w),
        (id)kIOSurfaceHeight : @(h),
        (id)kIOSurfaceBytesPerElement : @4,
        (id)kIOSurfaceBytesPerRow : @(IOSurfaceAlignProperty(kIOSurfaceBytesPerRow, (size_t)w * 4)),
        (id)kIOSurfacePixelFormat : @((uint32_t)'BGRA'),
    });
    EGLSurface buffer;
    GLuint t;

    need(s != NULL, "no IOSurface");
    buffer = eglCreatePbufferFromClientBuffer(dpy, EGL_IOSURFACE_ANGLE, (EGLClientBuffer)s, config, attribs);
    need(buffer != EGL_NO_SURFACE, "ANGLE does not take an IOSurface");
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    need(eglBindTexImage(dpy, buffer, EGL_BACK_BUFFER), "an IOSurface does not become a texture");
    *fb = framebuffer(t);
    return s;
}

static id<MTLSharedEvent> event;
static MTLSharedEventListener *listener;

static void events(void)
{
    EGLAttrib egl_device = 0, device = 0;

    need(eglQueryDisplayAttribEXT(dpy, EGL_DEVICE_EXT, &egl_device) &&
         eglQueryDeviceAttribEXT((EGLDeviceEXT)egl_device, EGL_METAL_DEVICE_ANGLE, &device), "no Metal device");
    event = [(id<MTLDevice>)(void *)device newSharedEvent];
    listener = [[MTLSharedEventListener alloc] init];
    need(event && listener, "no shared event");
}

// Have the event say `number` when the GPU has done all that was asked of it so far, and wait for the
// listener to be told. Returns the time from here to that.
static double finish(uint64_t number)
{
    const EGLAttrib attribs[] = {EGL_SYNC_METAL_SHARED_EVENT_OBJECT_ANGLE, (EGLAttrib)event,
                                 EGL_SYNC_METAL_SHARED_EVENT_SIGNAL_VALUE_HI_ANGLE, (EGLAttrib)(number >> 32),
                                 EGL_SYNC_METAL_SHARED_EVENT_SIGNAL_VALUE_LO_ANGLE, (uint32_t)number, EGL_NONE};
    dispatch_semaphore_t told = dispatch_semaphore_create(0);
    double t = ms();
    EGLSync sync = eglCreateSync(dpy, EGL_SYNC_METAL_SHARED_EVENT_ANGLE, attribs);

    glFlush();
    need(sync != EGL_NO_SYNC, "no sync on a shared event");
    eglDestroySync(dpy, sync);
    [event notifyListener:listener
                  atValue:number
                    block:^(id<MTLSharedEvent> e, uint64_t value) {
                        dispatch_semaphore_signal(told);
                    }];
    need(!dispatch_semaphore_wait(told, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)),
         "the event was not told in 5 s");
    dispatch_release(told);
    return ms() - t;
}

// The picture is 64x32: blue over red, with a green pixel in its first place. `last_first` is a texture
// that has it as OpenGL does, its last row first.
static void a_frame(bool last_first, uint64_t number)
{
    const int w = 64, h = 32;
    GLuint from = framebuffer(texture(w, h)), to;
    IOSurfaceRef s = surface(w, h, &to);
    int top = last_first ? h / 2 : 0;
    const uint8_t green[] = {0, 255, 0, 255}, blue[] = {255, 0, 0, 255}, red[] = {0, 0, 255, 255};
    const uint8_t *row, *last;

    glBindFramebuffer(GL_FRAMEBUFFER, from);
    glEnable(GL_SCISSOR_TEST);
    glScissor(0, 0, w, h);
    glClearColor(1, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glScissor(0, top, w, h / 2);
    glClearColor(0, 0, 1, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glScissor(0, last_first ? h - 1 : 0, 1, 1);
    glClearColor(0, 1, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_SCISSOR_TEST);

    glBindFramebuffer(GL_READ_FRAMEBUFFER, from);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, to);
    glBlitFramebuffer(0, last_first ? h : 0, w, last_first ? 0 : h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    finish(number);

    IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
    row = IOSurfaceGetBaseAddress(s);
    last = row + (h - 1) * IOSurfaceGetBytesPerRow(s);
    if (memcmp(row, green, 4) || memcmp(row + 4, blue, 4) || memcmp(last, red, 4)) {
        printf("      first %02x%02x%02x%02x, second %02x%02x%02x%02x, last row %02x%02x%02x%02x\n", row[0], row[1],
               row[2], row[3], row[4], row[5], row[6], row[7], last[0], last[1], last[2], last[3]);
        bad(last_first ? "a picture with its last row first arrives wrong" : "a picture arrives wrong");
    }
    IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
}

// Work for the GPU that takes a while: `turns` of a loop at every pixel.
static GLuint work_fb, program;
static GLint turns_at;

static void work_init(void)
{
    static const char *const vs = "#version 300 es\nvoid main() { vec2 p = vec2((gl_VertexID << 1) & 2, "
                                  "gl_VertexID & 2); gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); }";
    static const char *const fs = "#version 300 es\nprecision highp float; uniform int turns; out vec4 c; void main() "
                                  "{ float x = gl_FragCoord.x; for (int i = 0; i < turns; i++) x = fract(sin(x) * 43.7); "
                                  "c = vec4(x); }";
    const GLenum kinds[] = {GL_VERTEX_SHADER, GL_FRAGMENT_SHADER};
    const char *const texts[] = {vs, fs};
    GLint ok = 0;
    GLuint vao;

    program = glCreateProgram();
    for (int i = 0; i < 2; i++) {
        GLuint s = glCreateShader(kinds[i]);
        glShaderSource(s, 1, &texts[i], NULL);
        glCompileShader(s);
        glAttachShader(program, s);
    }
    glLinkProgram(program);
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    need(ok, "a program does not link");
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

typedef struct Wait {
    EGLSyncKHR egl; // one of the two
    GLsync gl;
    atomic_bool waits;
    atomic_bool over;
    double took;
} Wait;

static void *wait_thread(void *arg)
{
    Wait *w = arg;
    double t;

    if (!eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, other)) {
        w->took = -1;
        atomic_store(&w->waits, true);
        atomic_store(&w->over, true);
        return NULL;
    }
    t = ms();
    atomic_store(&w->waits, true);
    if (w->gl) {
        glClientWaitSync(w->gl, 0, 5000000000ull);
    } else if (eglClientWaitSyncKHR(dpy, w->egl, 0, 5000000000ull) != EGL_CONDITION_SATISFIED_KHR) {
        t = ms() + 1;
    }
    w->took = ms() - t;
    atomic_store(&w->over, true);
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    return NULL;
}

// The longest a small call of this thread takes while another waits for a frame's work.
static double held_up(bool by_egl, int turns, double *took)
{
    Wait w = {0};
    GLuint t = texture(4, 4);
    uint32_t pixels[16] = {0};
    double most = 0;
    pthread_t thread;

    work(turns);
    if (by_egl) {
        w.egl = eglCreateSyncKHR(dpy, EGL_SYNC_FENCE_KHR, NULL);
    } else {
        w.gl = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    }
    glFlush();
    pthread_create(&thread, NULL, wait_thread, &w);
    while (!atomic_load(&w.waits)) {
    }
    while (!atomic_load(&w.over)) {
        double from = ms(), one;
        glBindTexture(GL_TEXTURE_2D, t);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 4, 4, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
        one = ms() - from;
        most = one > most ? one : most;
        usleep(200);
    }
    pthread_join(thread, NULL);
    if (w.egl) {
        eglDestroySyncKHR(dpy, w.egl);
    } else {
        glDeleteSync(w.gl);
    }
    glDeleteTextures(1, &t);
    *took = w.took;
    return most;
}

static void a_waiting_thread(void)
{
    int turns = 16;
    double t, took, most;

    for (;; turns *= 2) { // some 80 ms of work: enough to see, and no GPU is taken from anybody for long
        t = ms();
        work(turns);
        glFinish();
        if (ms() - t > 40 || turns > 1 << 20) {
            break;
        }
    }
    most = held_up(true, turns, &took);
    printf("wait: %.1f ms on an EGL fence, another thread's calls held up %.2f ms at most\n", took, most);
    if (took < 10) {
        bad("the wait was over before it could be measured, or it failed");
    } else if (most > took / 2) {
        bad("a thread that waits for the GPU holds up the others");
    }
    most = held_up(false, turns, &took);
    printf("      for comparison: %.1f ms in glClientWaitSync, held up %.2f ms\n", took, most);
}

// Two threads with contexts that share, each making, filling, drawing into and deleting its own.
static atomic_int errors;

static void *busy_thread(void *arg)
{
    uint32_t *pixels = calloc(64 * 64, 4);

    if (arg) {
        eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, arg);
    }
    for (int i = 0; i < 3000; i++) {
        GLuint t = texture(64, 64), fb = framebuffer(t);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 64, 64, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
        glClear(GL_COLOR_BUFFER_BIT);
        if (i % 16 == 0) {
            glFlush();
        }
        glDeleteFramebuffers(1, &fb);
        glDeleteTextures(1, &t);
        if (glGetError()) {
            atomic_fetch_add(&errors, 1);
        }
    }
    free(pixels);
    if (arg) {
        eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }
    return NULL;
}

static void two_threads(void)
{
    pthread_t thread;
    double t = ms();

    pthread_create(&thread, NULL, busy_thread, other);
    busy_thread(NULL);
    pthread_join(thread, NULL);
    printf("threads: 2 x 3000 textures in %.0f ms, %d errors\n", ms() - t, atomic_load(&errors));
    if (atomic_load(&errors)) {
        bad("two threads that share are in each other's way");
    }
}

static int by_size(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

// What a frame of a window that fills a 2560x1600 screen costs: the calls, and until the event is told.
static void costs(uint64_t number)
{
    enum { FRAMES = 200 };
    const int w = 2560, h = 1600;
    GLuint from = framebuffer(texture(w, h)), to;
    double calls[FRAMES], done[FRAMES], turns[FRAMES], t;

    surface(w, h, &to);
    for (int i = 0; i < FRAMES; i++) {
        glBindFramebuffer(GL_FRAMEBUFFER, from);
        glClearColor(i / (float)FRAMES, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        // To the display's context and back, with work that is not flushed yet.
        t = ms();
        eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, other);
        eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx);
        turns[i] = ms() - t;
        t = ms();
        glBindFramebuffer(GL_READ_FRAMEBUFFER, from);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, to);
        glBlitFramebuffer(0, h, w, 0, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        calls[i] = ms() - t;
        done[i] = finish(number + i);
    }
    qsort(calls, FRAMES, sizeof(double), by_size);
    qsort(done, FRAMES, sizeof(double), by_size);
    qsort(turns, FRAMES, sizeof(double), by_size);
    printf("a frame of %dx%d: copy asked in %.2f ms, told done after %.2f ms (one in ten over %.2f); "
           "to another context and back %.2f ms (%.2f)\n", w, h, calls[FRAMES / 2], done[FRAMES / 2],
           done[FRAMES * 9 / 10], turns[FRAMES / 2], turns[FRAMES * 9 / 10]);
}

int main(void)
{
    @autoreleasepool {
        open_display();
        events();
        a_frame(false, 1);
        a_frame(true, 2);
        work_init();
        a_waiting_thread();
        two_threads();
        costs(3);
        if (glGetError()) {
            bad("an error nobody asked about");
        }
        if (!failed) {
            printf("PASS: OpenGL ES on Metal does what the helper needs\n");
        }
    }
    return failed;
}
