// What a guest can ask of virglrenderer that has ended the helper, or stopped it, or read from it: the
// commands are the guest's own, given to the library as hw/display/virtio-gpu-virgl.c gives them, without
// a machine. angle.sh builds and runs it.
#include <malloc/malloc.h>
#include <poll.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/uio.h>
#include <virgl/virglrenderer.h>
#include "gl.h"
#include "virgl_hw.h"
#include "virgl_protocol.h"

enum { BUFFER = 0, TEXTURE_2D = 2, TEXTURE_CUBE = 4, TEXTURE_2D_ARRAY = 7 }; // pipe_texture_target
enum { ANY_SAMPLES = 1, TIMESTAMP = 2, TIME_ELAPSED = 4, PRIMITIVES = 5 }; // PIPE_QUERY_OCCLUSION_PREDICATE and so on

static const char *doing = "";
static atomic_uint last_fence;     // the last fence of context 0 that was told
static atomic_uint last_ring[8];   // the same for each context's ring 0
static atomic_bool gone[8];        // the context has been destroyed
static atomic_int told_late;       // fences told through a context that was gone
static _Atomic double told_at;
static char said[4096];            // what the library logged

// The library's calloc: the most that it was asked for at once.
static _Atomic size_t most;

void *calloc(size_t n, size_t size)
{
    if (n * size > atomic_load(&most)) {
        atomic_store(&most, n * size);
    }
    return malloc_zone_calloc(malloc_default_zone(), n, size);
}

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

// Compressed textures: no host of OpenGL ES draws into one, so the library copies them by the guest's backing.
// A block is 16 bytes and 4 x 4 texels, and here its bytes are all the same.
enum { BLOCK = 16, UNTOUCHED = 0x11 };

struct blocks {
    uint32_t handle;
    struct iovec iov;
    uint8_t bytes[128 / 4 * (128 / 4) * BLOCK * 6];
};

static void blocks(struct blocks *b, uint32_t handle, uint32_t target, uint32_t side, uint32_t layers, uint32_t levels)
{
    struct virgl_renderer_resource_create_args args = {
        .handle = handle, .target = target, .format = VIRGL_FORMAT_ETC2_RGBA8, .bind = VIRGL_BIND_SAMPLER_VIEW,
        .width = side, .height = side, .depth = 1, .array_size = layers, .last_level = levels - 1,
    };
    size_t size = 0;

    for (uint32_t l = 0; l < levels; l++) {
        size += (side >> l) / 4 * ((side >> l) / 4) * BLOCK * layers;
    }
    need(size <= sizeof(b->bytes), "a texture that is too large for this test");
    b->handle = handle;
    b->iov = (struct iovec){b->bytes, size};
    memset(b->bytes, UNTOUCHED, sizeof(b->bytes));
    need(virgl_renderer_resource_create(&args, NULL, 0) == 0, "no resource");
    need(virgl_renderer_resource_attach_iov(handle, &b->iov, 1) == 0, "no backing");
    virgl_renderer_ctx_attach_resource(1, handle);
}

static void drop(struct blocks *b)
{
    struct iovec *iov;
    int n;

    virgl_renderer_resource_detach_iov(b->handle, &iov, &n);
    virgl_renderer_resource_unref(b->handle);
}

struct place { uint32_t level, x, y, z; };

static void copy(struct blocks *to, struct place t, struct blocks *from, struct place f, uint32_t w, uint32_t h, uint32_t depth)
{
    if (SUBMIT(1, VIRGL_CMD0(VIRGL_CCMD_RESOURCE_COPY_REGION, 0, 13), to->handle, t.level, t.x, t.y, t.z,
               from->handle, f.level, f.x, f.y, f.z, w, h, depth) ||
        SUBMIT(1, VIRGL_CMD0(VIRGL_CCMD_NOP, 0, 0)) || said[0]) {
        printf("      %s\n", said);
        bad("an honest copy is refused");
    }
}

// 4 x 4 texels as a shader reads them. Of a cube, `at` is a direction and the texel is one.
struct texels { uint32_t of[16]; };

static struct texels look(GLenum target, GLuint tex, struct place at)
{
    static const struct { GLenum target; const char *type, *read; } kinds[] = {
        {GL_TEXTURE_2D, "sampler2D", "texelFetch(t, ivec2(gl_FragCoord.xy) + at.xy, at.w)"},
        {GL_TEXTURE_2D_ARRAY, "sampler2DArray", "texelFetch(t, ivec3(ivec2(gl_FragCoord.xy) + at.xy, at.z), at.w)"},
        {GL_TEXTURE_CUBE_MAP, "samplerCube", "textureLod(t, vec3(at.xyz) + 0.01, 0.0)"},
    };
    static GLuint programs[3], fb, sampler;
    struct texels got;
    char text[400];
    int k = 0;

    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx);
    while (kinds[k].target != target) {
        k++;
    }
    if (!programs[k]) {
        snprintf(text, sizeof(text), "#version 300 es\nprecision highp float; uniform highp %s t; uniform ivec4 at; "
                 "out vec4 c; void main() { c = %s; }", kinds[k].type, kinds[k].read);
        programs[k] = every_pixel(text);
    }
    if (!fb) {
        fb = framebuffer(texture(4, 4));
        glGenSamplers(1, &sampler);
        glSamplerParameteri(sampler, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glSamplerParameteri(sampler, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    glViewport(0, 0, 4, 4);
    glUseProgram(programs[k]);
    glUniform4i(glGetUniformLocation(programs[k], "at"), at.x, at.y, at.z, at.level);
    glBindTexture(target, tex);
    glBindSampler(0, sampler);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindSampler(0, 0);
    glBindTexture(target, 0);
    glReadPixels(0, 0, 4, 4, GL_RGBA, GL_UNSIGNED_BYTE, got.of);
    need(!glGetError(), "a texture cannot be looked at");
    virgl_renderer_force_ctx_0();
    return got;
}

// A texture of this program's own whose layers, or faces, are of these bytes: what to compare with.
static GLuint made_of(GLenum target, const uint8_t *bytes, int layers)
{
    static uint8_t block[64 / 4 * (64 / 4) * BLOCK];
    GLuint t;

    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx);
    glGenTextures(1, &t);
    glBindTexture(target, t);
    glTexStorage2D(target, 1, GL_COMPRESSED_RGBA8_ETC2_EAC, 64, 64);
    for (int i = 0; i < layers; i++) {
        memset(block, bytes[i], sizeof(block));
        glCompressedTexSubImage2D(target == GL_TEXTURE_2D ? target : (GLenum)GL_TEXTURE_CUBE_MAP_POSITIVE_X + i, 0, 0, 0, 64, 64,
                                  GL_COMPRESSED_RGBA8_ETC2_EAC, sizeof(block), block);
    }
    glBindTexture(target, 0);
    need(!glGetError(), "a texture to compare with cannot be made");
    virgl_renderer_force_ctx_0();
    return t;
}

static bool same(struct texels a, struct texels b) { return !memcmp(&a, &b, sizeof(a)); }

static struct texels colour(uint8_t byte)
{
    return look(GL_TEXTURE_2D, made_of(GL_TEXTURE_2D, &byte, 1), (struct place){0});
}

static GLuint name_of(struct blocks *b)
{
    struct virgl_renderer_resource_info info;

    need(virgl_renderer_resource_get_info(b->handle, &info) == 0 && info.tex_id, "a texture has no name");
    return info.tex_id;
}

static void boxes(void)
{
    static struct blocks from, to, third;
    static uint8_t want[sizeof(to.bytes)], stage[8192];
    static const int face[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    enum { LAYER = 64 / 4 * (64 / 4) * BLOCK, ROW = 64 / 4 * BLOCK, LEVEL_1 = 4 * LAYER };
    const uint8_t shown[6] = {UNTOUCHED, UNTOUCHED, 0x43, 0x44, UNTOUCHED, UNTOUCHED};
    struct virgl_box last = {.z = 2, .w = 64, .h = 64, .d = 1};
    struct iovec *old;
    GLuint cube;
    int n;

    context(1);
    need(!same(colour(0x31), colour(0x32)) && !same(colour(0x44), colour(0x43)) && !same(colour(0x22), colour(0)),
         "different blocks look alike: nothing is tried here");

    leg("a copy of an array's last layers");
    blocks(&from, 1, TEXTURE_2D_ARRAY, 64, 3, 1);
    blocks(&to, 2, TEXTURE_2D_ARRAY, 64, 3, 1);
    for (int i = 0; i < 3; i++) {
        memset(from.bytes + i * LAYER, 0x30 + i, LAYER);
    }
    // The library learns from an upload where a level lies, also from one of the last layer alone.
    need(virgl_renderer_transfer_write_iov(from.handle, 1, 0, ROW, LAYER, &last, 2 * LAYER, NULL, 0) == 0, "no upload");
    memset(want, UNTOUCHED, sizeof(want));
    memcpy(want, from.bytes + LAYER, 2 * LAYER);
    copy(&to, (struct place){0}, &from, (struct place){.z = 1}, 64, 64, 2);
    if (memcmp(to.bytes, want, sizeof(want))) {
        bad("the last layers of an array: the backing is wrong");
    }
    for (uint32_t i = 0; i < 2; i++) {
        if (!same(look(GL_TEXTURE_2D_ARRAY, name_of(&to), (struct place){.x = 60, .y = 60, .z = i}), colour(0x31 + i))) {
            bad("the last layers of an array: the texture is wrong");
        }
    }
    drop(&from);
    drop(&to);

    leg("a copy of a box to a level, and on from there");
    blocks(&from, 1, TEXTURE_2D, 64, 1, 1);
    blocks(&to, 2, TEXTURE_2D, 128, 1, 2);
    blocks(&third, 3, TEXTURE_2D, 64, 1, 1);
    for (int i = 0; i < LAYER; i++) {
        from.bytes[i] = 0x20 + i / BLOCK % 97;
    }
    memset(want, UNTOUCHED, sizeof(want));
    for (int row = 0; row < 2; row++) {
        memcpy(want + LEVEL_1 + (3 + row) * ROW + BLOCK, from.bytes + (1 + row) * ROW + 2 * BLOCK, 4 * BLOCK);
    }
    atomic_store(&most, 0);
    copy(&to, (struct place){1, 4, 12, 0}, &from, (struct place){0, 8, 4, 0}, 16, 8, 1);
    if (atomic_load(&most) < 8 * BLOCK || atomic_load(&most) >= LAYER) {
        printf("      %zu bytes for %d\n", atomic_load(&most), 8 * BLOCK);
        bad("a copy's buffer does not have the size of its box");
    }
    if (memcmp(to.bytes, want, sizeof(want))) {
        bad("a box to a level: the backing is wrong");
    }
    copy(&third, (struct place){0}, &to, (struct place){.level = 1}, 64, 64, 1);
    if (memcmp(third.bytes, want + LEVEL_1, LAYER)) {
        bad("a level that was copied to is not where a copy looks for it");
    }
    for (int i = 0; i < 2; i++) {
        struct texels last = colour(from.bytes[2 * ROW + 5 * BLOCK]);
        if (!same(look(GL_TEXTURE_2D, name_of(i ? &third : &to), (struct place){i ? 0 : 1, 16, 16, 0}), last)) {
            bad(i ? "a copy of a level: the texture is wrong" : "a box to a level: the texture is wrong");
        }
    }
    drop(&from);
    drop(&to);
    drop(&third);

    // As Mesa uploads to a texture that is in use: the texels lie in a buffer, or in the commands.
    leg("a level that was uploaded from elsewhere, and a copy on from there");
    blocks(&from, 1, TEXTURE_2D, 128, 1, 2);
    blocks(&to, 2, TEXTURE_2D, 64, 1, 1);
    resource(3, BUFFER, VIRGL_FORMAT_R8_UNORM, VIRGL_BIND_STAGING, sizeof(stage), 1, &(struct iovec){stage, sizeof(stage)});
    virgl_renderer_ctx_attach_resource(1, 3);
    memset(stage, 0x77, sizeof(stage));
    memset(stage + 4096, 0x51, 8 * BLOCK);
    memset(want, UNTOUCHED, sizeof(want));
    for (int row = 0; row < 2; row++) {
        memset(want + LEVEL_1 + (3 + row) * ROW + BLOCK, 0x51, 4 * BLOCK);
    }
    memset(want + LEVEL_1, 0x52, BLOCK);
    need(!SUBMIT(1, VIRGL_CMD0(VIRGL_CCMD_COPY_TRANSFER3D, 0, VIRGL_COPY_TRANSFER3D_SIZE),
                 1, 1, 0, 4 * BLOCK, 0, 4, 12, 0, 16, 8, 1, 3, 4096, 1,
                 VIRGL_CMD0(VIRGL_CCMD_RESOURCE_INLINE_WRITE, 0, 11 + BLOCK / 4),
                 1, 1, 0, BLOCK, 0, 0, 0, 0, 4, 4, 1, 0x52525252, 0x52525252, 0x52525252, 0x52525252), "no upload");
    if (memcmp(from.bytes, want, sizeof(want))) {
        bad("a level that was uploaded from elsewhere: the backing does not have it");
    }
    copy(&to, (struct place){0}, &from, (struct place){.level = 1}, 64, 64, 1);
    if (memcmp(to.bytes, want + LEVEL_1, LAYER)) {
        bad("a copy of a level that was uploaded from elsewhere: the backing is wrong");
    }
    if (!same(look(GL_TEXTURE_2D, name_of(&to), (struct place){0, 16, 16, 0}), colour(0x51)) ||
        !same(look(GL_TEXTURE_2D, name_of(&to), (struct place){0}), colour(0x52))) {
        bad("a copy of a level that was uploaded from elsewhere: the texture is wrong");
    }
    // And a copy to it goes to that level, not to where the buffer had it.
    memset(want + LEVEL_1, 0x51, BLOCK);
    memset(to.bytes, 0x51, LAYER);
    copy(&from, (struct place){1, 0, 0, 0}, &to, (struct place){0}, 4, 4, 1);
    if (memcmp(from.bytes, want, sizeof(want))) {
        bad("a copy to a level that was uploaded from elsewhere: the backing is wrong");
    }
    drop(&from);
    drop(&to);
    virgl_renderer_resource_detach_iov(3, &old, &n);
    virgl_renderer_resource_unref(3);

    leg("a copy of a cube's faces");
    blocks(&from, 1, TEXTURE_CUBE, 64, 6, 1);
    blocks(&to, 2, TEXTURE_2D_ARRAY, 64, 6, 1);
    for (int i = 0; i < 6; i++) {
        memset(from.bytes + i * LAYER, 0x40 + i, LAYER);
    }
    copy(&to, (struct place){0}, &from, (struct place){0}, 64, 64, 6);
    for (uint32_t i = 0; i < 6; i++) {
        if (!same(look(GL_TEXTURE_2D_ARRAY, name_of(&to), (struct place){.z = i}), colour(0x40 + i))) {
            bad("a cube's faces to an array: the texture is wrong");
            break;
        }
    }
    copy(&from, (struct place){.z = 2}, &to, (struct place){.z = 3}, 64, 64, 2);
    cube = made_of(GL_TEXTURE_CUBE_MAP, shown, 6);
    for (int i = 2; i < 4; i++) {
        struct place at = {0, face[i][0], face[i][1], face[i][2]};
        if (!same(look(GL_TEXTURE_CUBE_MAP, name_of(&from), at), look(GL_TEXTURE_CUBE_MAP, cube, at))) {
            bad("an array's layers to a cube's faces: the texture is wrong");
        }
    }
    drop(&from);
    drop(&to);
    destroy(1);
    printf("boxes: layers, levels and faces arrive where they were sent\n");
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
        if (source == 1 ? !strstr(said, "does not hold the level") : said[0]) {
            bad(source == 1 ? "a short backing: nothing is said" : "an honest copy is refused");
        }
        said[0] = 0;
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
    double t, took;

    leg("a fence");
    context(1);
    context(2);
    for (;; turns *= 2) {
        t = ms();
        busy();
        virgl_renderer_create_fence(turns, 0);
        need(until(&last_fence, turns), "a fence is not told");
        took = told_at - t;
        if (took > 40 || turns > 1 << 20) {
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

    // P is waited for, A and B lie in the list; when P is told, A is waited for and B is the next one.
    leg("a context that goes while its fences wait in the list");
    context(4);
    atomic_store(&last_ring[4], 0);
    atomic_store(&told_late, 0);
    busy();
    virgl_renderer_create_fence(20, 0);
    busy();
    virgl_renderer_context_create_fence(4, 0, 0, 21);
    busy();
    virgl_renderer_context_create_fence(4, 0, 0, 22);
    need(until(&last_fence, 20), "a fence is not told");
    usleep(5000);
    if (atomic_load(&last_ring[4])) {
        bad("the fence was told before its context could go: nothing is tried here");
    }
    destroy(4);
    usleep(4000 * took); // until A is over: a new fence would get the memory that B had, and pass for it
    busy();
    virgl_renderer_create_fence(23, 0);
    if (!until(&last_fence, 23)) {
        bad("a fence after a context with fences in the list is not told");
    }
    if (atomic_load(&told_late)) {
        bad("a fence out of the list is told through a context that is gone");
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

static void queries(void)
{
    static const char *const ways[] = {"never begun", "begun and not ended", "begun and ended"};
    static uint8_t page[4096];
    struct virgl_host_query_state *state = (void *)page;
    struct iovec iov = {page, sizeof(page)}, *old;
    int n;

    for (int way = 0; way < 3; way++) {
        int ret, touched = 0;

        leg(ways[way]);
        context(5);
        resource(6, BUFFER, VIRGL_FORMAT_R8_UNORM, VIRGL_BIND_CUSTOM, sizeof(page), 1, &iov);
        virgl_renderer_ctx_attach_resource(5, 6);
        memset(page, UNTOUCHED, sizeof(page));
        ret = SUBMIT(5, VIRGL_CMD0(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_QUERY, VIRGL_OBJ_QUERY_SIZE), 11, TIME_ELAPSED, 0, 6);
        if (!ret && way > 0) {
            ret = SUBMIT(5, VIRGL_CMD0(VIRGL_CCMD_BEGIN_QUERY, 0, 1), 11);
        }
        if (!ret && way > 1) {
            ret = SUBMIT(5, VIRGL_CMD0(VIRGL_CCMD_END_QUERY, 0, 1), 11);
        }
        if (ret) {
            printf("      %s\n", said);
        }
        need(!ret, "a query is refused");
        said[0] = 0;
        ret = SUBMIT(5, VIRGL_CMD0(VIRGL_CCMD_GET_QUERY_RESULT, 0, 2), 11, 0);
        virgl_renderer_create_fence(30 + way, 0);
        need(until(&last_fence, 30 + way), "a fence is not told");
        for (size_t i = 0; i < sizeof(page); i++) {
            touched += page[i] != UNTOUCHED;
        }
        if (way < 2 && touched) {
            printf("      %#llx\n", (unsigned long long)state->result);
            bad("the result of a query without one: the guest got memory that is not its own");
        }
        // Refused by the library: OpenGL must not have been asked.
        if (way < 2 && (!ret || strstr(said, "vrend_check_no_error"))) {
            bad("the result of a query without one is not refused");
        }
        if (way == 2 && (ret || !touched || state->query_state != VIRGL_QUERY_STATE_DONE || state->result > 1000000000ull)) {
            bad("a query that was ended has no result");
        }
        destroy(5);
        virgl_renderer_resource_detach_iov(6, &old, &n);
        virgl_renderer_resource_unref(6);
    }

    // glQueryCounter(): Mesa ends such a query without beginning it, and asks until it has a result.
    leg("two timestamps");
    context(5);
    resource(6, BUFFER, VIRGL_FORMAT_R8_UNORM, VIRGL_BIND_CUSTOM, sizeof(page), 1, &iov);
    virgl_renderer_ctx_attach_resource(5, 6);
    need(!SUBMIT(5, VIRGL_CMD0(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_QUERY, VIRGL_OBJ_QUERY_SIZE), 12, TIMESTAMP, 0, 6),
         "a query is refused");
    for (int i = 0; i < 2; i++) {
        uint64_t before = state->result;

        memset(page, UNTOUCHED, sizeof(page));
        if (SUBMIT(5, VIRGL_CMD0(VIRGL_CCMD_END_QUERY, 0, 1), 12, VIRGL_CMD0(VIRGL_CCMD_GET_QUERY_RESULT, 0, 2), 12, 0)) {
            bad("a timestamp is refused");
        }
        virgl_renderer_create_fence(40 + i, 0);
        need(until(&last_fence, 40 + i), "a fence is not told");
        if (state->query_state != VIRGL_QUERY_STATE_DONE) {
            bad("a timestamp never comes");
            break;
        }
        if (!state->result || (i && state->result <= before)) {
            bad("a timestamp is not later than the one before it");
        }
    }
    destroy(5);
    virgl_renderer_resource_detach_iov(6, &old, &n);
    virgl_renderer_resource_unref(6);
    printf("queries: only one that was ended has a result, and a timestamp has one\n");
}

// GL_PRIMITIVES_GENERATED, which OpenGL ES has with geometry shaders only: the library counts the draws. The
// numbers wanted are those of OpenGL's definition.
struct draw { const char *what; uint32_t mode, count, instances, index, start, restart, want, captured; };

enum { POINTS, LINES, LINE_LOOP, LINE_STRIP, TRIANGLES, STRIP, FAN, PATCHES = 14 };
enum { COUNTED = 11, OTHER = 12 }; // two queries

static void shader(uint32_t id, uint32_t handle, uint32_t stage, const char *text)
{
    uint32_t words[64] = {0}, n = (strlen(text) + 4) / 4;

    words[0] = VIRGL_CMD0(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_SHADER, VIRGL_OBJ_SHADER_HDR_SIZE(0) + n);
    words[1] = handle;
    words[2] = stage;
    words[3] = strlen(text) + 1;
    words[4] = 100;
    need(6 + n <= 64, "a shader that is too long for this test");
    strcpy((char *)&words[6], text);
    need(!submit(id, words, 6 + n) && !SUBMIT(id, VIRGL_CMD0(VIRGL_CCMD_BIND_SHADER, 0, VIRGL_BIND_SHADER_SIZE), handle, stage),
         "a shader is refused");
}

// The sub context can draw: no attributes, so no index is too high.
static void paint(uint32_t id)
{
    shader(id, 20, 0, "VERT\nDCL OUT[0], POSITION\nIMM[0] FLT32 { 0.0, 0.0, 0.0, 1.0}\n0: MOV OUT[0], IMM[0]\n1: END\n");
    shader(id, 21, 1, "FRAG\nDCL OUT[0], COLOR\nIMM[0] FLT32 { 1.0, 1.0, 1.0, 1.0}\n0: MOV OUT[0], IMM[0]\n1: END\n");
    need(!SUBMIT(id, VIRGL_CMD0(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_SURFACE, VIRGL_OBJ_SURFACE_SIZE),
                 10, 8, VIRGL_FORMAT_R8G8B8A8_UNORM, 0, 0,
                 VIRGL_CMD0(VIRGL_CCMD_SET_FRAMEBUFFER_STATE, 0, VIRGL_SET_FRAMEBUFFER_STATE_SIZE(1)), 1, 0, 10,
                 VIRGL_CMD0(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_QUERY, VIRGL_OBJ_QUERY_SIZE), COUNTED, PRIMITIVES, 0, 6,
                 VIRGL_CMD0(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_QUERY, VIRGL_OBJ_QUERY_SIZE), OTHER, PRIMITIVES, 0, 6),
         "a context that draws is refused");
}

static void painter(uint32_t id)
{
    context(id);
    for (uint32_t r = 6; r <= 8; r++) {
        virgl_renderer_ctx_attach_resource(id, r);
    }
    paint(id);
}

static int sub_context(uint32_t id, uint32_t command, uint32_t sub) { return SUBMIT(id, VIRGL_CMD0(command, 0, 1), sub); }

static int draw(uint32_t id, const struct draw *d)
{
    if (d->index && SUBMIT(id, VIRGL_CMD0(VIRGL_CCMD_SET_INDEX_BUFFER, 0, 3), 7, d->index, d->start)) {
        return 1;
    }
    return SUBMIT(id, VIRGL_CMD0(VIRGL_CCMD_DRAW_VBO, 0, VIRGL_DRAW_VBO_SIZE), 0, d->count, d->mode, d->index != 0,
                  d->instances, 0, 0, d->restart, d->restart ? ~0u : 0, 0, ~0u, d->captured);
}

static int begin(uint32_t id, uint32_t query) { return SUBMIT(id, VIRGL_CMD0(VIRGL_CCMD_BEGIN_QUERY, 0, 1), query); }

static int end(uint32_t id, uint32_t query) { return SUBMIT(id, VIRGL_CMD0(VIRGL_CCMD_END_QUERY, 0, 1), query); }

static void counted(uint32_t id, uint32_t query, struct virgl_host_query_state *state, uint32_t want)
{
    static uint32_t fence = 100;

    memset(state, UNTOUCHED, sizeof(*state));
    need(!SUBMIT(id, VIRGL_CMD0(VIRGL_CCMD_GET_QUERY_RESULT, 0, 2), query, 0), "the result of a count is refused");
    virgl_renderer_create_fence(++fence, 0);
    need(until(&last_fence, fence), "a fence is not told");
    if (state->query_state != VIRGL_QUERY_STATE_DONE || (uint32_t)state->result != want) {
        printf("      %s: %u, not %u\n", doing, (uint32_t)state->result, want);
        bad("the primitives are counted wrong");
    }
}

static void no_draws(GLenum mode, GLint first, GLsizei n, GLsizei instances) {}
static void no_draw(GLenum mode, GLint first, GLsizei n) {}

static void counts(void)
{
    // Runs of 4, 3, 0 and 2 vertices between the indices that restart, and what only looks like one of those.
    static const uint32_t runs[] = {0, 1, 2, 3, ~0u, 4, 5, 6, ~0u, ~0u, 7, 8}, near[] = {0, 0, 0xff, 0, 0xffffff};
    static const struct draw draws[] = {
        {"points", POINTS, 7, 0, .want = 7},          {"lines", LINES, 7, 0, .want = 3},
        {"a line strip", LINE_STRIP, 7, 0, .want = 6}, {"a line loop", LINE_LOOP, 7, 0, .want = 7},
        {"triangles", TRIANGLES, 7, 0, .want = 2},    {"a strip", STRIP, 7, 0, .want = 5},
        {"a fan", FAN, 7, 0, .want = 5},              {"half a triangle", STRIP, 2, 0, .want = 0},
        {"no vertices", TRIANGLES, 0, 0, .want = 0},  {"five instances", TRIANGLES, 6, 5, .want = 10},
        {"a loop of one vertex", LINE_LOOP, 1, 0, .want = 0},
        {"a strip by indices", STRIP, 4, 0, 2, .want = 2},
        {"points that restart", POINTS, 12, 0, 2, .restart = 1, .want = 9},
        {"lines that restart", LINES, 12, 0, 2, .restart = 1, .want = 4},
        {"a line strip that restarts", LINE_STRIP, 12, 0, 2, .restart = 1, .want = 6},
        {"a line loop that restarts", LINE_LOOP, 12, 0, 2, .restart = 1, .want = 9},
        {"triangles that restart", TRIANGLES, 12, 0, 2, .restart = 1, .want = 2},
        {"a strip that restarts", STRIP, 12, 0, 2, .restart = 1, .want = 3},
        {"a fan that restarts", FAN, 12, 0, 2, .restart = 1, .want = 3},
        {"bytes that restart", STRIP, 12, 0, 1, .restart = 1, .want = 3},
        {"words that restart", STRIP, 12, 0, 4, .restart = 1, .want = 3},
        {"a strip that ends where it restarts", STRIP, 5, 0, 4, .restart = 1, .want = 2},
        {"three instances that restart", STRIP, 12, 3, 4, .restart = 1, .want = 9},
        {"a strip from the sixth index on", STRIP, 7, 0, 2, .start = 10, .restart = 1, .want = 1},
        {"no indices", STRIP, 0, 0, 2, .restart = 1, .want = 0},
        {"every index of the buffer", STRIP, 2048, 0, 2, .restart = 1, .want = 2 + 1 + 2036},
        {"more indices than there are", STRIP, 4000, 0, 2, .want = 0}, // the library drops it
        {"what a transform feedback captured", TRIANGLES, 0, 0, .captured = 9, .want = 3},
        {"one draw more", STRIP, 7, 0, .want = 5},
    };
    static uint8_t page[4096], indices[4096];
    struct virgl_host_query_state *state = (void *)page;
    struct iovec results = {page, sizeof(page)}, *old;
    void (*draws_of)(GLenum, GLint, GLsizei, GLsizei) = epoxy_glDrawArraysInstancedARB;
    void (*draw_of)(GLenum, GLint, GLsizei) = epoxy_glDrawArrays;
    const struct draw *strip = &draws[5];
    int n;

    leg("counting primitives");
    resource(6, BUFFER, VIRGL_FORMAT_R8_UNORM, VIRGL_BIND_CUSTOM, sizeof(page), 1, &results);
    resource(7, BUFFER, VIRGL_FORMAT_R8_UNORM, VIRGL_BIND_INDEX_BUFFER, sizeof(indices), 1, NULL);
    resource(8, TEXTURE_2D, VIRGL_FORMAT_R8G8B8A8_UNORM, VIRGL_BIND_RENDER_TARGET, 64, 1, NULL);
    painter(5);
    painter(6);
    for (size_t i = 0; i < sizeof(draws) / sizeof(draws[0]); i++) {
        const struct draw *d = &draws[i];

        leg(d->what);
        memset(indices, 0, sizeof(indices));
        for (size_t k = 0; d->index && k < sizeof(runs) / sizeof(runs[0]); k++) {
            uint32_t index = runs[k] == 1 ? near[d->index] : runs[k];

            memcpy(indices + k * d->index, &index, d->index);
        }
        if (d->index) {
            struct iovec from = {indices, sizeof(indices)};
            struct virgl_box all = {0, 0, 0, sizeof(indices), 1, 1};

            need(!virgl_renderer_transfer_write_iov(7, 0, 0, 0, 0, &all, 0, &from, 1), "no indices");
        }
        // Twice, and with draws of the same context before and after, and of another meanwhile.
        if (draw(5, strip) || begin(5, COUNTED) || draw(5, d) || draw(6, strip) || draw(5, d) || end(5, COUNTED) || draw(5, strip)) {
            printf("      %s: %s\n", d->what, said);
            need(false, "a count of primitives ends the context");
        }
        counted(5, COUNTED, state, 2 * d->want);
    }

    leg("a number of more than 32 bits");
    epoxy_glDrawArraysInstancedARB = no_draws;
    need(!begin(5, COUNTED) && !draw(5, &(struct draw){.mode = STRIP, .count = 7, .instances = 0x7fffffff}) && !end(5, COUNTED), "a large draw is refused");
    epoxy_glDrawArraysInstancedARB = draws_of;
    counted(5, COUNTED, state, ~0u);

    leg("a draw whose primitives only the GPU knows");
    epoxy_glDrawArrays = no_draw;
    need(!begin(5, COUNTED) && !draw(5, strip) && !draw(5, &(struct draw){.mode = PATCHES, .count = 9}) && !end(5, COUNTED),
         "a query is refused");
    epoxy_glDrawArrays = draw_of;
    if (!strstr(said, "has not counted every draw")) {
        bad("nobody is told that a count is too low");
    }
    counted(5, COUNTED, state, strip->want);
    said[0] = 0;
    if (begin(5, COUNTED) || end(5, COUNTED) || said[0]) {
        bad("the next count is called too low as well");
    }

    leg("two sub contexts, each with a count of its own");
    need(!begin(5, COUNTED) && !draw(5, strip) && !sub_context(5, VIRGL_CCMD_CREATE_SUB_CTX, 1) &&
         !sub_context(5, VIRGL_CCMD_SET_SUB_CTX, 1), "a sub context is refused");
    paint(5);
    need(!begin(5, COUNTED) && !draw(5, strip) && !draw(5, strip) && !sub_context(5, VIRGL_CCMD_SET_SUB_CTX, 0) && !draw(5, strip) &&
         !sub_context(5, VIRGL_CCMD_SET_SUB_CTX, 1) && !end(5, COUNTED), "a sub context has no count of its own");
    counted(5, COUNTED, state, 2 * strip->want);
    leg("a sub context that is destroyed while it counts");
    need(!begin(5, COUNTED) && !sub_context(5, VIRGL_CCMD_DESTROY_SUB_CTX, 1) && !draw(5, strip) && !end(5, COUNTED),
         "the first sub context counts no more");
    counted(5, COUNTED, state, 3 * strip->want);

    leg("a condition that the host does not know");
    need(!SUBMIT(5, VIRGL_CMD0(VIRGL_CCMD_SET_RENDER_CONDITION, 0, VIRGL_RENDER_CONDITION_SIZE), OTHER, 0, 0) && !begin(5, COUNTED) &&
         !draw(5, strip) && !end(5, COUNTED) &&
         !SUBMIT(5, VIRGL_CMD0(VIRGL_CCMD_SET_RENDER_CONDITION, 0, VIRGL_RENDER_CONDITION_SIZE), 0, 0, 0), "a condition is refused");
    counted(5, COUNTED, state, strip->want);
    if (strstr(said, "has not counted every draw")) {
        bad("a draw that was drawn is not counted");
    }

    leg("a query that is destroyed while it counts");
    if (begin(5, COUNTED) || SUBMIT(5, VIRGL_CMD0(VIRGL_CCMD_DESTROY_OBJECT, VIRGL_OBJECT_QUERY, 1), COUNTED) || draw(5, strip) ||
        begin(5, OTHER) || draw(5, strip) || end(5, OTHER)) {
        need(false, "it counts for good");
    }
    counted(5, OTHER, state, strip->want);

    leg("an end without a beginning");
    if (!end(5, OTHER) || strstr(said, "vrend_check_no_error")) {
        bad("an end without a beginning is not refused");
    }
    leg("two at once");
    need(!begin(6, COUNTED), "a query is refused");
    if (!begin(6, OTHER) || strstr(said, "vrend_check_no_error")) {
        bad("a second query of a kind is not refused");
    }
    destroy(5);
    destroy(6);
    virgl_renderer_resource_detach_iov(6, &old, &n);
    for (int r = 6; r <= 8; r++) {
        virgl_renderer_resource_unref(r);
    }
    printf("counts: the primitives of %zu kinds of draw, each as OpenGL defines it\n", sizeof(draws) / sizeof(draws[0]));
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
        {"surfaces", surfaces}, {"copies", copies}, {"boxes", boxes}, {"fences", fences}, {"queries", queries},
        {"counts", counts}, {"reset", reset},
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
    for (size_t i = 0; i < sizeof(legs) / sizeof(legs[0]); i++) {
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
