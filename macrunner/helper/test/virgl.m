// What a guest can ask of virglrenderer that has ended the helper, or stopped it, or read from it: the
// commands are the guest's own, given to the library as hw/display/virtio-gpu-virgl.c gives them, without
// a machine. angle.sh builds and runs it.
#include <poll.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/uio.h>
#include <virgl/virglrenderer.h>
#include "gl.h"
#include "virgl_hw.h"
#include "virgl_protocol.h"

enum { BUFFER = 0, TEXTURE_2D = 2, TEXTURE_2D_ARRAY = 7 }; // pipe_texture_target
enum { ANY_SAMPLES = 1 };                      // PIPE_QUERY_OCCLUSION_PREDICATE

static const char *doing = "";
static atomic_uint last_fence;     // the last fence of context 0 that was told
static atomic_uint last_ring[8];   // the same for each context's ring 0
static atomic_bool gone[8];        // the context has been destroyed
static atomic_int told_late;       // fences told through a context that was gone
static _Atomic double told_at;
static char said[4096];            // what the library logged

static void write_fence(void *cookie, uint32_t fence)
{
    told_at = ms();
    atomic_store(&last_fence, fence);
}

static void write_context_fence(void *cookie, uint32_t id, uint32_t ring, uint64_t fence)
{
    if (id >= 8 || atomic_load(&gone[id])) {
        atomic_fetch_add(&told_late, 1);
        return;
    }
    atomic_store(&last_ring[id], (unsigned)fence);
}

static virgl_renderer_gl_context create_context(void *cookie, int scanout, struct virgl_renderer_gl_ctx_param *p)
{
    const EGLint es[] = {EGL_CONTEXT_MAJOR_VERSION, p->major_ver, EGL_CONTEXT_MINOR_VERSION, p->minor_ver, EGL_NONE};
    return eglCreateContext(dpy, config, ctx, es);
}

static void destroy_context(void *cookie, virgl_renderer_gl_context c) { eglDestroyContext(dpy, c); }

static int make_current(void *cookie, int scanout, virgl_renderer_gl_context c)
{
    return eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, c) ? 0 : -1;
}

static void *get_display(void *cookie) { return dpy; }

static void logged(enum virgl_log_level_flags level, const char *message, void *data)
{
    if (level >= VIRGL_LOG_LEVEL_WARNING) {
        strlcat(said, message, sizeof(said));
    }
}

static void too_long(int sig)
{
    printf("FAIL: it stopped for good: %s\n", doing);
    fflush(stdout);
    _exit(1);
}

static void leg(const char *what)
{
    doing = what;
    said[0] = 0;
    alarm(12);
}

// QEMU polls every 10 ms while a fence is out, and when the library's thread asks for it.
static bool until(atomic_uint *where, unsigned fence)
{
    for (int i = 0; i < 3000; i++) {
        if (atomic_load(where) == fence) {
            return true;
        }
        virgl_renderer_poll();
        usleep(1000);
    }
    return false;
}

static void resource(uint32_t handle, uint32_t target, uint32_t format, uint32_t bind, uint32_t side, uint32_t layers,
                     struct iovec *backing)
{
    struct virgl_renderer_resource_create_args args = {
        .handle = handle, .target = target, .format = format, .bind = bind,
        .width = side, .height = target ? side : 1, .depth = 1, .array_size = layers,
    };
    need(virgl_renderer_resource_create(&args, NULL, 0) == 0, "no resource");
    if (backing) {
        need(virgl_renderer_resource_attach_iov(handle, backing, 1) == 0, "no backing");
    }
}

static void context(uint32_t id)
{
    need(virgl_renderer_context_create(id, 4, "test") == 0, "no context");
    atomic_store(&gone[id], false);
}

static void destroy(uint32_t id)
{
    virgl_renderer_context_destroy(id);
    atomic_store(&gone[id], true);
}

#define SUBMIT(id, ...) submit(id, (uint32_t[]){__VA_ARGS__}, sizeof((uint32_t[]){__VA_ARGS__}) / 4)
static int submit(uint32_t id, uint32_t *words, int n)
{
    int ret = virgl_renderer_submit_cmd(words, id, n);
    virgl_renderer_force_ctx_0();
    return ret;
}

// Some 80 ms of work in a context of this program's own: all contexts share one queue of Metal's, so what is
// asked for after it is done after it.
static int turns = 16;

static void busy(void)
{
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx);
    work(turns);
    glFlush();
    virgl_renderer_force_ctx_0();
}

static void surfaces(void)
{
    leg("a surface of two layers");
    context(1);
    context(2);
    resource(1, TEXTURE_2D_ARRAY, VIRGL_FORMAT_R8G8B8A8_UNORM, VIRGL_BIND_RENDER_TARGET, 64, 2, NULL);
    for (int id = 1; id <= 2; id++) {
        uint32_t last = id == 1 ? 1 : 0;
        int ret;

        virgl_renderer_ctx_attach_resource(id, 1);
        ret = SUBMIT(id, VIRGL_CMD0(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_SURFACE, VIRGL_OBJ_SURFACE_SIZE),
                     10, 1, VIRGL_FORMAT_R8G8B8A8_UNORM, 0, last << 16,
                     VIRGL_CMD0(VIRGL_CCMD_SET_FRAMEBUFFER_STATE, 0, VIRGL_SET_FRAMEBUFFER_STATE_SIZE(1)), 1, 0, 10);
        if (id == 1 && (!ret || !strstr(said, "Illegal surface"))) {
            bad("a surface of two layers is not refused");
        }
        if (id == 2 && ret) {
            bad("a surface of one layer is refused");
        }
    }
    leg("a function that OpenGL ES 3.0 does not have");
    virgl_renderer_submit_cmd((uint32_t[]){VIRGL_CMD0(VIRGL_CCMD_NOP, 0, 0)}, 2, 1);
    glFramebufferTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, 0, 0);
    if (!strstr(said, "Unsupported host function")) {
        bad("a missing function is no error of the context");
    }
    virgl_renderer_force_ctx_0();
    destroy(1);
    destroy(2);
    virgl_renderer_resource_unref(1);
    printf("layers: refused, and the program goes on\n");
}

static void copies(void)
{
    enum { SIDE = 256, SIZE = SIDE / 4 * (SIDE / 4) * 16 };
    static uint8_t from[SIZE], to[SIZE];
    struct iovec less = {from, 4096}, all = {from, SIZE}, dest = {to, SIZE};
    int wrong = 0;

    leg("a copy from a texture with a short backing");
    context(1);
    resource(1, TEXTURE_2D, VIRGL_FORMAT_ETC2_RGBA8, VIRGL_BIND_SAMPLER_VIEW, SIDE, 1, &less);
    resource(2, TEXTURE_2D, VIRGL_FORMAT_ETC2_RGBA8, VIRGL_BIND_SAMPLER_VIEW, SIDE, 1, &dest);
    resource(3, TEXTURE_2D, VIRGL_FORMAT_ETC2_RGBA8, VIRGL_BIND_SAMPLER_VIEW, SIDE, 1, &all);
    memset(from, 0x22, SIZE);
    memset(to, 0x11, SIZE);
    for (uint32_t source = 1; source <= 3; source += 2) {
        virgl_renderer_ctx_attach_resource(1, source);
        virgl_renderer_ctx_attach_resource(1, 2);
        SUBMIT(1, VIRGL_CMD0(VIRGL_CCMD_RESOURCE_COPY_REGION, 0, 13), 2, 0, 0, 0, 0, source, 0, 0, 0, 0, SIDE, SIDE, 1);
        for (int i = 0; i < SIZE; i++) {
            wrong += to[i] != (source == 1 ? 0x11 : 0x22);
        }
        if (wrong) {
            bad(source == 1 ? "a short backing: the guest got memory that is not its own" : "an honest copy is wrong");
        }
        wrong = 0;
    }
    destroy(1);
    for (uint32_t r = 1; r <= 3; r++) {
        struct iovec *iov;
        int n;
        virgl_renderer_resource_detach_iov(r, &iov, &n);
        virgl_renderer_resource_unref(r);
    }
    printf("copies: a short backing gives nothing\n");
}

static EGLSyncKHR no_sync(EGLDisplay d, EGLenum type, const EGLint *attribs) { return EGL_NO_SYNC_KHR; }

static void fences(void)
{
    EGLSyncKHR (*real)(EGLDisplay, EGLenum, const EGLint *);
    double t;

    leg("a fence");
    context(1);
    context(2);
    for (;; turns *= 2) {
        t = ms();
        busy();
        virgl_renderer_create_fence(turns, 0);
        need(until(&last_fence, turns), "a fence is not told");
        if (told_at - t > 40 || turns > 1 << 20) {
            break;
        }
    }

    leg("a context that goes while another's fence is waited for");
    busy();
    virgl_renderer_context_create_fence(1, 0, 0, 7);
    usleep(5000);
    destroy(2);
    if (!until(&last_ring[1], 7)) {
        bad("a fence is lost when another context goes");
    }

    leg("a context that goes while its fence is waited for");
    busy();
    virgl_renderer_context_create_fence(1, 0, 0, 8);
    usleep(5000);
    if (atomic_load(&last_ring[1]) == 8) {
        bad("the fence was told before its context could go: nothing is tried here");
    }
    destroy(1);
    busy();
    virgl_renderer_create_fence(3, 0);
    if (!until(&last_fence, 3)) {
        bad("a fence after a context that went is not told");
    }
    if (atomic_load(&told_late)) {
        bad("a fence is told through a context that is gone");
    }

    leg("a fence for which there is no sync object");
    real = epoxy_eglCreateSyncKHR;
    epoxy_eglCreateSyncKHR = no_sync;
    t = ms();
    busy();
    if (virgl_renderer_create_fence(4, 0) || !until(&last_fence, 4)) {
        bad("a fence for which there is no sync object is never told");
    } else if (told_at - t < 20) {
        bad("a fence for which there is no sync object is told before its work is done");
    }
    epoxy_eglCreateSyncKHR = real;
    printf("fences: %.0f ms of work each; told once, in time, and through no context that is gone\n", told_at - t);
}

static void reset(void)
{
    struct pollfd p = {.events = POLLIN};

    leg("a reset while the thread waits for a poll");
    context(3);
    resource(4, TEXTURE_2D, VIRGL_FORMAT_R8G8B8A8_UNORM, VIRGL_BIND_RENDER_TARGET, 64, 1, NULL);
    resource(5, BUFFER, VIRGL_FORMAT_R8_UNORM, VIRGL_BIND_CUSTOM, 4096, 1, NULL);
    virgl_renderer_ctx_attach_resource(3, 4);
    virgl_renderer_ctx_attach_resource(3, 5);
    busy();
    need(!SUBMIT(3, VIRGL_CMD0(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_SURFACE, VIRGL_OBJ_SURFACE_SIZE),
                 10, 4, VIRGL_FORMAT_R8G8B8A8_UNORM, 0, 0,
                 VIRGL_CMD0(VIRGL_CCMD_SET_FRAMEBUFFER_STATE, 0, VIRGL_SET_FRAMEBUFFER_STATE_SIZE(1)), 1, 0, 10,
                 VIRGL_CMD0(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_QUERY, VIRGL_OBJ_QUERY_SIZE), 11, ANY_SAMPLES, 0, 5,
                 VIRGL_CMD0(VIRGL_CCMD_BEGIN_QUERY, 0, 1), 11,
                 VIRGL_CMD0(VIRGL_CCMD_CLEAR, 0, VIRGL_OBJ_CLEAR_SIZE), 4, 0, 0, 0, 0, 0, 0, 0,
                 VIRGL_CMD0(VIRGL_CCMD_END_QUERY, 0, 1), 11,
                 VIRGL_CMD0(VIRGL_CCMD_GET_QUERY_RESULT, 0, 2), 11, 0), "a query is refused");
    virgl_renderer_create_fence(5, 0);
    p.fd = virgl_renderer_get_poll_fd();
    need(p.fd >= 0 && poll(&p, 1, 5000) == 1, "the thread asks for no poll: nothing is tried here");
    virgl_renderer_reset();
    leg("a fence after the reset");
    virgl_renderer_create_fence(6, 0);
    if (!until(&last_fence, 6)) {
        bad("no fence is told after a reset");
    }
    printf("reset: the thread ends, and another takes its place\n");
}

// With a name, that leg alone.
int main(int argc, char **argv)
{
    static const struct { const char *name; void (*run)(void); } legs[] = {
        {"surfaces", surfaces}, {"copies", copies}, {"fences", fences}, {"reset", reset},
    };
    static struct virgl_renderer_callbacks calls = {
        .version = 4, .write_fence = write_fence, .create_gl_context = create_context,
        .destroy_gl_context = destroy_context, .make_current = make_current,
        .write_context_fence = write_context_fence, .get_egl_display = get_display,
    };

    signal(SIGALRM, too_long);
    open_display();
    work_init();
    virgl_set_log_callback(logged, NULL, NULL);
    need(virgl_renderer_init(&calls, VIRGL_RENDERER_ASYNC_FENCE_CB | VIRGL_RENDERER_THREAD_SYNC, &calls) == 0,
         "virglrenderer does not start");
    for (int i = 0; i < 4; i++) {
        if (argc < 2 || !strcmp(argv[1], legs[i].name)) {
            legs[i].run();
        }
    }
    alarm(0);
    if (!failed) {
        printf("PASS: a guest's commands end nothing but their own context\n");
    }
    return failed;
}
