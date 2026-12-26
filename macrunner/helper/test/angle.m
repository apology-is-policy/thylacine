// What the patches in ../../qemu-patches and ../../virgl-patches take for granted of OpenGL in the
// helper, tried without a machine: epoxy finds ANGLE beside the program, ANGLE gives OpenGL ES 3 on
// Metal, a picture copied into an IOSurface lands there whole, the right way up and as blue, green, red,
// alpha, and a Metal event tells when; and a thread that waits for the GPU does not hold up another's
// calls; and work that Metal threw away ends no fence but its own, and holds up nobody's work. It also says
// what the parts of a frame cost. angle.sh builds and runs it, and virgl.m after it.
#include <IOSurface/IOSurface.h>
#include <pthread.h>
#include <stdatomic.h>
#include <objc/runtime.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "gl.h"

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

static id<MTLDevice> metal;
static id<MTLSharedEvent> event;
static MTLSharedEventListener *listener;

static void events(void)
{
    EGLAttrib egl_device = 0, device = 0;

    need(eglQueryDisplayAttribEXT(dpy, EGL_DEVICE_EXT, &egl_device) &&
         eglQueryDeviceAttribEXT((EGLDeviceEXT)egl_device, EGL_METAL_DEVICE_ANGLE, &device), "no Metal device");
    metal = (id<MTLDevice>)(void *)device;
    event = [metal newSharedEvent];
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

static int turns_to_see(void)
{
    for (int turns = 16;; turns *= 2) { // some 80 ms of work: enough to see, and no GPU is taken from anybody for long
        double t = ms();
        work(turns);
        glFinish();
        if (ms() - t > 40 || turns > 1 << 20) {
            return turns;
        }
    }
}

static void a_waiting_thread(void)
{
    int turns = turns_to_see();
    double took, most;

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

static bool told(EGLSyncKHR fence)
{
    bool yes = fence != EGL_NO_SYNC_KHR &&
               eglClientWaitSyncKHR(dpy, fence, 0, 2000000000ull) == EGL_CONDITION_SATISFIED_KHR;
    if (fence != EGL_NO_SYNC_KHR) {
        eglDestroySyncKHR(dpy, fence);
    }
    return yes;
}

// ANGLE takes a command buffer for over when a later one of the queue is, whatever context each is of. So
// Metal has to tell their ends in the order of their commits, also where a short one shares nothing with the
// long one before it.
static struct {
    pthread_mutex_t lock;
    int committed, over, last, turned_round, passed_by;
    double end; // the latest on the GPU
} order = {.lock = PTHREAD_MUTEX_INITIALIZER, .last = -1};
static void (*real_commit)(id, SEL);

static void commit_of(id<MTLCommandBuffer> buffer, SEL sel)
{
    int n = order.committed++;

    [buffer addCompletedHandler:^(id<MTLCommandBuffer> b) {
        pthread_mutex_lock(&order.lock);
        order.over++;
        order.turned_round += n < order.last;
        order.last = n > order.last ? n : order.last;
        order.passed_by += b.GPUEndTime < order.end;
        order.end = b.GPUEndTime > order.end ? b.GPUEndTime : order.end;
        pthread_mutex_unlock(&order.lock);
    }];
    real_commit(buffer, sel);
}

static void one_after_another(void)
{
    enum { ROUNDS = 10, SIDE = 64 };
    static const char *const kinds[] = {"a drawing", "a copy", "nothing"};
    Class kind = object_getClass([[metal newCommandQueue] commandBuffer]);
    Method commit = class_getInstanceMethod(kind, @selector(commit));
    int turns = turns_to_see(), early = 0;
    GLuint t = texture(SIDE, SIDE), b;

    glGenBuffers(1, &b);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, b);
    glBufferData(GL_PIXEL_PACK_BUFFER, SIDE * SIDE * 4, NULL, GL_STREAM_READ);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    glFinish();
    real_commit = (void *)method_setImplementation(commit, (IMP)commit_of);
    for (int i = 0; i < ROUNDS * 3; i++) {
        double from = ms(), alone;
        EGLSyncKHR fence;
        GLuint fb;

        work(turns);
        glFinish();
        alone = ms() - from;
        from = ms();
        work(turns);
        glFlush();
        eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, other);
        fb = framebuffer(t);
        if (i % 3 == 0) {
            glClear(GL_COLOR_BUFFER_BIT);
        } else if (i % 3 == 1) {
            glBindBuffer(GL_PIXEL_PACK_BUFFER, b);
            glReadPixels(0, 0, SIDE, SIDE, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
            glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        }
        fence = eglCreateSyncKHR(dpy, EGL_SYNC_FENCE_KHR, NULL);
        glFlush();
        if (!told(fence)) {
            bad("a fence is not told behind another context's work");
        } else if (ms() - from < alone / 2) {
            early++;
            printf("      %s is told after %.1f ms, behind work of %.1f\n", kinds[i % 3], ms() - from, alone);
        }
        glDeleteFramebuffers(1, &fb);
        eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx);
        glFinish();
    }
    method_setImplementation(commit, (IMP)real_commit);
    for (int i = 0; i < 1000; i++) {
        bool all;
        pthread_mutex_lock(&order.lock);
        all = order.over == order.committed;
        pthread_mutex_unlock(&order.lock);
        if (all) {
            break;
        }
        usleep(1000);
    }
    printf("order: %d command buffers, %d told out of turn; %d ended on the GPU before one ahead of them\n",
           order.over, order.turned_round, order.passed_by);
    if (order.committed < ROUNDS * 3 * 3 || order.over != order.committed) {
        bad("not every command buffer was seen: nothing is tried here");
    }
    if (!order.passed_by) {
        bad("no command buffer ended before one ahead of it: the order was never in question here");
    }
    if (order.turned_round || early) {
        bad("a fence is told before the work ahead of it is over");
    }
    glDeleteBuffers(1, &b);
    glDeleteTextures(1, &t);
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

// Metal ends a command buffer with an error when a program hangs the GPU, this one or another of the Mac's.
// The GPU is everybody's, so none is hung here: the buffers say of themselves that they have failed.
static atomic_int throw_away; // the error they give, or 0
static MTLCommandBufferStatus (*real_status)(id, SEL);
static NSError *(*real_error)(id, SEL);

static MTLCommandBufferStatus status_of(id buffer, SEL sel)
{
    MTLCommandBufferStatus s = real_status(buffer, sel);
    return s == MTLCommandBufferStatusCompleted && atomic_load(&throw_away) ? MTLCommandBufferStatusError : s;
}

static NSError *error_of(id buffer, SEL sel)
{
    if (atomic_load(&throw_away)) {
        return [NSError errorWithDomain:MTLCommandBufferErrorDomain code:atomic_load(&throw_away) userInfo:nil];
    }
    return real_error(buffer, sel);
}

static void work_thrown_away(uint64_t number)
{
    const EGLint es[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    id<MTLCommandQueue> queue = [metal newCommandQueue];
    Class kind = object_getClass([queue commandBuffer]);
    EGLSyncKHR fence;
    EGLContext c;

    real_status = (void *)method_setImplementation(class_getInstanceMethod(kind, @selector(status)), (IMP)status_of);
    real_error = (void *)method_setImplementation(class_getInstanceMethod(kind, @selector(error)), (IMP)error_of);
    for (int i = 0; i < 2; i++) {
        atomic_store(&throw_away, i ? MTLCommandBufferErrorOutOfMemory : MTLCommandBufferErrorTimeout);
        work(16);
        fence = eglCreateSyncKHR(dpy, EGL_SYNC_FENCE_KHR, NULL);
        glFlush();
        if (!told(fence)) {
            bad("a fence is not told when Metal threw its work away");
        }
        atomic_store(&throw_away, 0);
        // The next to flush is another program.
        eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, other);
        glFlush();
        if (glGetError()) {
            bad("a context is told of an error that is another's");
        }
        eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx);
    }
    work(16);
    fence = eglCreateSyncKHR(dpy, EGL_SYNC_FENCE_KHR, NULL);
    glFlush();
    if (!told(fence)) {
        bad("after work that Metal threw away there are no more fences");
    }
    c = eglCreateContext(dpy, config, ctx, es);
    if (c == EGL_NO_CONTEXT) {
        bad("after work that Metal threw away there are no more contexts");
    } else {
        eglDestroyContext(dpy, c);
    }
    finish(number);
    printf("thrown away: fences and contexts go on\n");
}

// Such a buffer does not signal its events either. Here it is only the signal that is lost.
static atomic_int signals_lost = -1; // how many, or -1 while none is
static void (*real_signal)(id, SEL, id, uint64_t);

static void signal_of(id buffer, SEL sel, id e, uint64_t value)
{
    if (atomic_load(&signals_lost) < 0) {
        real_signal(buffer, sel, e, value);
    } else {
        atomic_fetch_add(&signals_lost, 1);
    }
}

static void a_lost_signal(void)
{
    const SEL sel = @selector(encodeSignalEvent:value:);
    Class kind = object_getClass([[metal newCommandQueue] commandBuffer]);
    GLuint t = texture(64, 64);
    EGLSyncKHR fence;
    GLsync sync;
    double from;

    real_signal = (void *)method_setImplementation(class_getInstanceMethod(kind, sel), (IMP)signal_of);
    atomic_store(&signals_lost, 0);
    work(16);
    sync = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    glFlush();
    need(atomic_exchange(&signals_lost, -1) > 0, "a fence signals no event: nothing is tried here");
    // As virglrenderer goes from a program's context to its own for a copy.
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, other);
    glWaitSync(sync, 0, GL_TIMEOUT_IGNORED);
    framebuffer(t);
    glClear(GL_COLOR_BUFFER_BIT);
    fence = eglCreateSyncKHR(dpy, EGL_SYNC_FENCE_KHR, NULL);
    glFlush();
    from = ms();
    if (!told(fence)) {
        bad("work that Metal threw away holds up another program's");
    }
    printf("a lost signal: the next context's work is done after %.1f ms\n", ms() - from);
    glDeleteSync(sync);
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx);
}

// Whether a new texture has what another program left: ANGLE does not clear one that is made without pixels.
static void new_memory(void)
{
    enum { TEXTURES = 64, SIDE = 256 };
    static uint32_t pixels[SIDE * SIDE];
    GLuint t[TEXTURES];
    int left = 0;

    memset(pixels, 0xA5, sizeof(pixels));
    for (int i = 0; i < TEXTURES; i++) {
        GLuint fb;
        t[i] = texture(SIDE, SIDE);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, SIDE, SIDE, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
        fb = framebuffer(t[i]);
        glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
        glDeleteFramebuffers(1, &fb);
    }
    glDeleteTextures(TEXTURES, t);
    glFinish();
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, other);
    for (int i = 0; i < TEXTURES; i++) {
        GLuint fb = framebuffer(t[i] = texture(SIDE, SIDE));
        glReadPixels(0, 0, SIDE, SIDE, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
        for (int j = 0; j < SIDE * SIDE; j++) {
            left += pixels[j] == 0xA5A5A5A5;
        }
        glDeleteFramebuffers(1, &fb);
    }
    glDeleteTextures(TEXTURES, t);
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx);
    printf("new textures: %d of %d pixels are another's\n", left, TEXTURES * SIDE * SIDE);
    if (left) {
        bad("a new texture shows what another program left in it");
    }
}

// Metal has no indices of a byte, so ANGLE keeps a buffer of them once more as shorts, for the whole of it.
// Whether that is made anew shows in the time: a map for writing asks for it, one for reading must not.
enum { INDICES = 32 << 20, LOOKS = 20 };

static bool drawn(void)
{
    uint8_t pixel[4] = {0};

    glClear(GL_COLOR_BUFFER_BIT);
    glDrawElements(GL_TRIANGLE_STRIP, 3, GL_UNSIGNED_BYTE, NULL);
    glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    return pixel[0] == 255;
}

static double looked_at(GLbitfield access)
{
    double best = 1e9;

    for (int round = 0; round < 3; round++) {
        double t = ms();
        for (int i = 0; i < LOOKS; i++) {
            const uint8_t *p = glMapBufferRange(GL_ELEMENT_ARRAY_BUFFER, 0, 3, access);
            need(p && glUnmapBuffer(GL_ELEMENT_ARRAY_BUFFER), "indices cannot be mapped");
            glDrawElements(GL_TRIANGLE_STRIP, 3, GL_UNSIGNED_BYTE, NULL);
        }
        glFinish();
        best = MIN(best, ms() - t);
    }
    return best;
}

static void a_look_at_indices(void)
{
    uint8_t *indices = calloc(1, INDICES);
    GLuint buffer;
    double read, written;

    framebuffer(texture(1, 1));
    glViewport(0, 0, 1, 1);
    glUseProgram(every_pixel("#version 300 es\nprecision highp float; out vec4 c; void main() { c = vec4(1.0); }"));
    glClearColor(0, 0, 0, 0);
    glEnable(GL_PRIMITIVE_RESTART_FIXED_INDEX);
    memcpy(indices, (uint8_t[]){0, 1, 2}, 3);
    glGenBuffers(1, &buffer);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buffer);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, INDICES, indices, GL_STATIC_DRAW);
    need(drawn(), "indices of a byte draw nothing");
    const uint8_t *p = glMapBufferRange(GL_ELEMENT_ARRAY_BUFFER, 0, 3, GL_MAP_READ_BIT);
    need(p && !memcmp(p, indices, 3) && glUnmapBuffer(GL_ELEMENT_ARRAY_BUFFER), "indices cannot be read");
    if (!drawn()) {
        bad("after a look at the indices nothing is drawn");
    }
    for (int i = 0; i < 2; i++) {
        uint8_t *w = glMapBufferRange(GL_ELEMENT_ARRAY_BUFFER, 0, 3, GL_MAP_WRITE_BIT | (i ? GL_MAP_READ_BIT : 0));
        need(w, "indices cannot be written");
        memcpy(w, i ? (uint8_t[]){0, 1, 2} : (uint8_t[]){0, 0, 0}, 3);
        need(glUnmapBuffer(GL_ELEMENT_ARRAY_BUFFER), "indices are lost");
        if (drawn() != i) {
            bad("a draw goes by indices that have been written over");
        }
    }
    read = looked_at(GL_MAP_READ_BIT);
    written = looked_at(GL_MAP_READ_BIT | GL_MAP_WRITE_BIT);
    if (read * 4 > written) {
        bad("a look at three indices has the whole buffer converted anew");
    }
    printf("%d draws from a buffer of %d MB: %.1f ms with a look at the indices before each, %.1f ms if they are written\n",
           LOOKS, INDICES >> 20, read, written);
    glDisable(GL_PRIMITIVE_RESTART_FIXED_INDEX);
    glDeleteBuffers(1, &buffer);
    free(indices);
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
        one_after_another();
        two_threads();
        new_memory();
        a_look_at_indices();
        work_thrown_away(3);
        a_lost_signal();
        costs(4);
        if (glGetError()) {
            bad("an error nobody asked about");
        }
        if (!failed) {
            printf("PASS: OpenGL ES on Metal does what the helper needs\n");
        }
    }
    return failed;
}
