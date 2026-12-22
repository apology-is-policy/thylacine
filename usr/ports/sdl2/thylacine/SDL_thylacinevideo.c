/* SDL_thylacine — the Tapestry video backend (G-7a). Design notes in
 * SDL_thylacinevideo.h; the wire client in thyla_tap.c.
 *
 * Single-slot present discipline: the framebuffer SDL hands the app IS
 * slot 0 of the mapped weave (zero-copy draw), and UpdateWindowFramebuffer
 * is one blocking tpresent write — the compositor consumes the pixels
 * inside that dispatch (the stage-0 synchronous engine), so the app never
 * draws a slot the compositor is still reading. No SDL-side shadow
 * surface, no copy.
 *
 * Resize: a size-changing TEV_CONFIGURE acks + reweaves (the §18.3
 * generation swap) in PumpEvents, then reports SDL_WINDOWEVENT_RESIZED;
 * SDL core invalidates the window surface and the app's next
 * SDL_GetWindowSurface returns the NEW slot-0 pointer. An app that keeps
 * presenting a stale surface pointer after a resize event faults its own
 * mapping (snare:segv, self-contained) — the standard SDL re-query
 * contract, stated here honestly.
 *
 * The compositor's death (COMPOSITOR-SUPERVISION section 10 item 6, vote
 * M103): the pump's read finds the session dead and says so; at the next
 * PumpEvents, present or GL swap the SDL thread drops the surface and its
 * mapping, opens a new one at the same size on the compositor that comes back
 * within the keeper's horizon, and invalidates SDL's window surface with a
 * SIZE_CHANGED and an EXPOSED, so the app re-queries and repaints. The same
 * re-query contract applies: an app that draws through its old surface after
 * the grace (2 s, the kernel's reaper) faults its own mapping.
 */
#include "../../SDL_internal.h"

#ifdef SDL_VIDEO_DRIVER_THYLACINE

#include "SDL_video.h"
#include "SDL_keyboard.h"
#include "../SDL_sysvideo.h"
#include "../SDL_pixels_c.h"
#include "../../events/SDL_events_c.h"
#include "../../events/SDL_mouse_c.h"

#include <stdio.h>
#include <time.h>

#include "SDL_thylacinevideo.h"
#include "SDL_thylacineevents_c.h"
#include "SDL_thylacineopengl.h"
#include "SDL_thylacinevulkan.h"

#define THYLACINEVID_DRIVER_NAME "thylacine"

static int THYLACINE_VideoInit(_THIS);
static void THYLACINE_VideoQuit(_THIS);
static int THYLACINE_CreateWindow(_THIS, SDL_Window *window);
static void THYLACINE_DestroyWindow(_THIS, SDL_Window *window);
static void THYLACINE_SetWindowSize(_THIS, SDL_Window *window);
static void THYLACINE_SetWindowTitle(_THIS, SDL_Window *window);
static int THYLACINE_CreateWindowFramebuffer(_THIS, SDL_Window *window,
                                             Uint32 *format, void **pixels,
                                             int *pitch);
static int THYLACINE_UpdateWindowFramebuffer(_THIS, SDL_Window *window,
                                             const SDL_Rect *rects,
                                             int numrects);
static void THYLACINE_DestroyWindowFramebuffer(_THIS, SDL_Window *window);

static void THYLACINE_DeleteDevice(SDL_VideoDevice *device)
{
    SDL_free(device->driverdata);
    SDL_free(device);
}

static SDL_VideoDevice *THYLACINE_CreateDevice(void)
{
    SDL_VideoDevice *device;
    SDL_VideoData *data;

    device = (SDL_VideoDevice *)SDL_calloc(1, sizeof(SDL_VideoDevice));
    if (!device) {
        SDL_OutOfMemory();
        return NULL;
    }
    data = (SDL_VideoData *)SDL_calloc(1, sizeof(SDL_VideoData));
    if (!data) {
        SDL_free(device);
        SDL_OutOfMemory();
        return NULL;
    }
    device->driverdata = data;

    device->VideoInit = THYLACINE_VideoInit;
    device->VideoQuit = THYLACINE_VideoQuit;
    device->PumpEvents = THYLACINE_PumpEvents;
    device->CreateSDLWindow = THYLACINE_CreateWindow;
    device->DestroyWindow = THYLACINE_DestroyWindow;
    device->SetWindowSize = THYLACINE_SetWindowSize;
    device->SetWindowTitle = THYLACINE_SetWindowTitle;
    device->CreateWindowFramebuffer = THYLACINE_CreateWindowFramebuffer;
    device->UpdateWindowFramebuffer = THYLACINE_UpdateWindowFramebuffer;
    device->DestroyWindowFramebuffer = THYLACINE_DestroyWindowFramebuffer;

    /* The GL context path (#138), backed by OSMesa/llvmpipe. Wired
     * UNCONDITIONALLY, even in a program that did not link libOSMesa.a: SDL
     * checks GL_CreateContext for the "no OpenGL support in current SDL video
     * driver" error, and leaving it NULL would report a missing DRIVER when
     * the truth is a missing LIBRARY in this particular program. Wiring it
     * routes such a program to GL_LoadLibrary's specific message instead --
     * SDL_CreateWindow(SDL_WINDOW_OPENGL) calls SDL_GL_LoadLibrary itself, so
     * the failure still arrives at window creation, just accurately named. */
    device->GL_LoadLibrary = THYLACINE_GL_LoadLibrary;
    device->GL_GetProcAddress = THYLACINE_GL_GetProcAddress;
    device->GL_UnloadLibrary = THYLACINE_GL_UnloadLibrary;
    device->GL_CreateContext = THYLACINE_GL_CreateContext;
    device->GL_MakeCurrent = THYLACINE_GL_MakeCurrent;
    device->GL_SetSwapInterval = THYLACINE_GL_SetSwapInterval;
    device->GL_GetSwapInterval = THYLACINE_GL_GetSwapInterval;
    device->GL_SwapWindow = THYLACINE_GL_SwapWindow;
    device->GL_DeleteContext = THYLACINE_GL_DeleteContext;
    /* No GL_GetDrawableSize: the drawable IS the window (one surface, no
     * high-DPI scaling), which is exactly SDL's fallback. */
    data->gl_swap_interval = 1;

    /* The Vulkan window glue (W-3e), wired unconditionally for the same
     * reason as GL above: SDL keys "driver supports Vulkan" on
     * Vulkan_CreateSurface being non-NULL, and a program that linked no
     * venus archive should fail at Vulkan_LoadLibrary's specific message
     * (missing LIBRARY), not be told the DRIVER cannot do Vulkan. The
     * weak-symbol check lives inside the hooks (SDL_thylacinevulkan.c). */
    device->Vulkan_LoadLibrary = THYLACINE_Vulkan_LoadLibrary;
    device->Vulkan_UnloadLibrary = THYLACINE_Vulkan_UnloadLibrary;
    device->Vulkan_GetInstanceExtensions = THYLACINE_Vulkan_GetInstanceExtensions;
    device->Vulkan_CreateSurface = THYLACINE_Vulkan_CreateSurface;
    device->Vulkan_GetDrawableSize = THYLACINE_Vulkan_GetDrawableSize;

    device->free = THYLACINE_DeleteDevice;

    return device;
}

VideoBootStrap THYLACINE_bootstrap = {
    THYLACINEVID_DRIVER_NAME, "Thylacine tapestry video driver",
    THYLACINE_CreateDevice,
    NULL /* no ShowMessageBox implementation */
};

static int THYLACINE_SetRelativeMouseMode(SDL_bool enabled)
{
    /* Accepting relative mode keeps SDL core off its warp emulation (no
     * warpable cursor exists here); the event pump then delivers RELATIVE
     * motions computed from successive tablet positions. */
    (void)enabled;
    return 0;
}

static int THYLACINE_VideoInit(_THIS)
{
    SDL_DisplayMode mode;
    uint32_t w = 0, h = 0;

    SDL_GetMouse()->SetRelativeMouseMode = THYLACINE_SetRelativeMouseMode;

    /* The display dims come from the compositor's global ctl; failing to
     * reach /srv/tapestry fails the whole driver (SDL falls through to
     * the next bootstrap or errors out honestly). */
    if (thyla_tap_display_size(&w, &h) != 0 || w == 0 || h == 0) {
        return SDL_SetError("thylacine: /srv/tapestry unreachable");
    }

    SDL_zero(mode);
    /* The weave is little-endian 0xAARRGGBB words = SDL ARGB8888. */
    mode.format = SDL_PIXELFORMAT_ARGB8888;
    mode.w = (int)w;
    mode.h = (int)h;
    mode.refresh_rate = 60;
    mode.driverdata = NULL;
    if (SDL_AddBasicVideoDisplay(&mode) < 0) {
        return -1;
    }
    SDL_AddDisplayMode(&_this->displays[0], &mode);
    return 0;
}

static void THYLACINE_VideoQuit(_THIS)
{
}

static int THYLACINE_CreateWindow(_THIS, SDL_Window *window)
{
    SDL_VideoData *vd = (SDL_VideoData *)_this->driverdata;
    SDL_WindowData *wd;
    uint32_t w, h;

    if (vd->window) {
        return SDL_SetError("thylacine: only one window per process");
    }

    w = (uint32_t)(window->w > 0 ? window->w : 1);
    h = (uint32_t)(window->h > 0 ? window->h : 1);

    wd = (SDL_WindowData *)SDL_calloc(1, sizeof(SDL_WindowData));
    if (!wd) {
        return SDL_OutOfMemory();
    }
    if (thyla_tap_open(&wd->tap, w, h) != 0) {
        SDL_free(wd);
        return SDL_SetError("thylacine: surface create failed");
    }
    /* reference/139 "Frame intent": an SDL app is a game/video/continuous
     * renderer -- declare DYNAMIC so the compositor pins the frame clock while
     * this surface is visible. Best-effort: a failed declaration is non-fatal
     * (the surface still works, just throttle-eligible). */
    (void)thyla_tap_intent(&wd->tap, 1);
    /* TAPESTRY 18.4: FRAME is opt-in and the present pacing waits on it, so
     * arm the clock. Best-effort like the intent: a refused arm degrades the
     * pacing to its 50 ms timeout (~20 fps), never hangs it. */
    (void)thyla_tap_frame(&wd->tap, 1);
    window->driverdata = wd;
    vd->window = window;
    THYLACINE_SetWindowTitle(_this, window);

    if (THYLACINE_StartEventPump(window) != 0) {
        vd->window = NULL;
        window->driverdata = NULL;
        thyla_tap_close(&wd->tap);
        SDL_free(wd);
        return SDL_SetError("thylacine: event pump start failed");
    }

    /* The compositor decides real placement (placement-transparent);
     * report fullscreen-ish state honestly enough for games. */
    window->flags |= SDL_WINDOW_SHOWN;
    SDL_SetKeyboardFocus(window);
    SDL_SetMouseFocus(window);
    return 0;
}

static void THYLACINE_DestroyWindow(_THIS, SDL_Window *window)
{
    SDL_VideoData *vd = (SDL_VideoData *)_this->driverdata;
    SDL_WindowData *wd = (SDL_WindowData *)window->driverdata;

    if (!wd) {
        return;
    }
    /* Stop the pump FIRST: it RETIRES the surface (ctl "destroy") so the
     * parked event read EOFs and the thread joins (closing event_fd would
     * NOT cancel the parked read — #844; see THYLACINE_StopEventPump); then
     * the remaining fids drop the surface. */
    THYLACINE_StopEventPump(window);
    thyla_tap_close(&wd->tap);
    SDL_free(wd);
    window->driverdata = NULL;
    if (vd->window == window) {
        vd->window = NULL;
    }
}

/* SDL owns the title; each recreated compositor surface needs its own copy. */
static void THYLACINE_SetWindowTitle(_THIS, SDL_Window *window)
{
    SDL_WindowData *wd = (SDL_WindowData *)window->driverdata;
    if (wd) {
        (void)thyla_tap_title(&wd->tap, window->title ? window->title : "");
    }
}

static void THYLACINE_SetWindowSize(_THIS, SDL_Window *window)
{
    SDL_WindowData *wd = (SDL_WindowData *)window->driverdata;
    uint32_t neww, newh, oldw, oldh;
    int ok;

    if (!wd) {
        return;
    }
    neww = (uint32_t)(window->w > 0 ? window->w : 1);
    newh = (uint32_t)(window->h > 0 ? window->h : 1);
    oldw = wd->tap.w;
    oldh = wd->tap.h;
    if (neww == oldw && newh == oldh) {
        return;
    }
    if (THYLACINE_Gone(wd, 0)) {
        /* The surface is dead already: the re-attach opens it at the size
         * the app had, and the resize then proceeds on the new compositor. */
        if (THYLACINE_Reattach(_this, window) != 0) {
            return;
        }
        oldw = wd->tap.w;
        oldh = wd->tap.h;
    }
    /* The compositor owns placement + scale, and a LIVE weave cannot be
     * reweaved without a compositor CONFIGURE serial (thyla_tap_reweave). But a
     * client MAY choose its surface size at open time, so honour an app-driven
     * resize (SDL_SetWindowSize) by recreating the tap at the new size -- retire
     * the old surface, open a new one -- and let the compositor letterbox it.
     * Without this, window->w/h races ahead of the weave and the next
     * SDL_GetWindowSurface hands back a surface over a wrong-sized buffer (a
     * NULL surface, or an out-of-bounds draw). Mirrors DestroyWindow's teardown
     * + CreateWindow's surface setup. */
    THYLACINE_StopEventPump(window);
    thyla_tap_close(&wd->tap);
    ok = (thyla_tap_open(&wd->tap, neww, newh) == 0);
    if (!ok) {
        /* Reopen at the requested size failed: fall back to the prior size so
         * window->w/h never lead the weave. */
        ok = (thyla_tap_open(&wd->tap, oldw, oldh) == 0);
        if (ok) {
            window->w = (int)oldw;
            window->h = (int)oldh;
        }
    }
    if (!ok) {
        /* Both sizes refused: the compositor is gone. Wait for the one that
         * comes back, as a re-attach does (section 10 item 6). */
        ok = (thyla_tap_open_within(&wd->tap, neww, newh, THYLA_TAP_RETURN_MS) == 0);
    }
    if (ok) {
        wd->gen++;
        /* Reopening creates a new surface with default metadata. Restore the
         * app title, the dynamic intent and the FRAME arm before publishing
         * new frames. */
        (void)thyla_tap_intent(&wd->tap, 1);
        (void)thyla_tap_frame(&wd->tap, 1);
        THYLACINE_SetWindowTitle(_this, window);
        wd->frame_seq = 0;
        wd->presented_seq = 0;
        THYLACINE_StartEventPump(window);
    }
    /* !ok: no compositor came back within the keeper's horizon -- leave the
     * pump stopped and the tap closed; the next present returns an SDL error
     * and the app tears the window down. */
}

int THYLACINE_Reattach(_THIS, SDL_Window *window)
{
    SDL_WindowData *wd = (SDL_WindowData *)window->driverdata;
    uint32_t w = wd->tap.w, h = wd->tap.h;
    Uint32 buttons;
    int i;

    fprintf(stderr, "thylacine-sdl: compositor gone; re-attaching\n");
    /* Rendering still bound to the old pixels finishes while they are mapped
     * (the reaper takes them 2 s after the death). Then the pump, which left
     * when it saw the death, joins at once, and the old fids go: the weave
     * clunk drops the dead mapping. */
    THYLACINE_GL_BeforeReattach(_this, window);
    THYLACINE_StopEventPump(window);
    thyla_tap_close(&wd->tap);
    wd->q_head = 0;
    wd->q_len = 0;
    wd->ptr_valid = 0;
    wd->gone = 0;
    /* Keys and buttons held across the gap count as released (section 6). */
    SDL_ResetKeyboard();
    buttons = SDL_GetMouseState(NULL, NULL);
    for (i = 1; i <= 32; i++) {
        if (buttons & (1u << (i - 1))) {
            SDL_SendMouseButton(window, 0, SDL_RELEASED, (Uint8)i);
        }
    }

    if (thyla_tap_open_within(&wd->tap, w, h, THYLA_TAP_RETURN_MS) != 0) {
        fprintf(stderr, "thylacine-sdl: no compositor came back\n");
        SDL_SendWindowEvent(window, SDL_WINDOWEVENT_CLOSE, 0, 0);
        return -1;
    }
    wd->gen++;
    /* A new surface has default metadata, as CreateWindow's does. */
    (void)thyla_tap_intent(&wd->tap, 1);
    (void)thyla_tap_frame(&wd->tap, 1);
    THYLACINE_SetWindowTitle(_this, window);
    wd->frame_seq = 0;
    wd->presented_seq = 0;
    if (THYLACINE_StartEventPump(window) != 0) {
        thyla_tap_close(&wd->tap);
        fprintf(stderr, "thylacine-sdl: event pump restart failed\n");
        SDL_SendWindowEvent(window, SDL_WINDOWEVENT_CLOSE, 0, 0);
        return -1;
    }
    THYLACINE_GL_AfterReattach(_this, window);
    /* SDL's window surface names the dead pixels. Invalidate it and send
     * SIZE_CHANGED through SDL's own resize path (a same-size RESIZED is
     * dropped by SDL), then ask for a repaint. */
    SDL_OnWindowResized(window);
    SDL_SendWindowEvent(window, SDL_WINDOWEVENT_EXPOSED, 0, 0);
    fprintf(stderr, "thylacine-sdl: re-attached (%ux%u)\n", (unsigned)w, (unsigned)h);
    return 0;
}

static int THYLACINE_CreateWindowFramebuffer(_THIS, SDL_Window *window,
                                             Uint32 *format, void **pixels,
                                             int *pitch)
{
    SDL_WindowData *wd = (SDL_WindowData *)window->driverdata;

    if (!wd || wd->tap.map_va == 0) {
        return SDL_SetError("thylacine: no surface for window");
    }
    *format = SDL_PIXELFORMAT_ARGB8888;
    *pixels = thyla_tap_pixels(&wd->tap);
    *pitch = (int)wd->tap.stride;
    return 0;
}

static int THYLACINE_UpdateWindowFramebuffer(_THIS, SDL_Window *window,
                                             const SDL_Rect *rects,
                                             int numrects)
{
    SDL_WindowData *wd = (SDL_WindowData *)window->driverdata;
    ThylaRect tr[63];
    int n = 0;

    if (!wd) {
        return SDL_SetError("thylacine: no surface for window");
    }
    if (THYLACINE_Gone(wd, 0)) {
        /* This frame was drawn into the dead surface; the app repaints on
         * the EXPOSED the re-attach sends. */
        return THYLACINE_Reattach(_this, window) == 0
                   ? 0
                   : SDL_SetError("thylacine: no compositor came back");
    }
    if (numrects > 0 && numrects <= 63) {
        int i;
        for (i = 0; i < numrects; i++) {
            int x = rects[i].x, y = rects[i].y;
            int rw = rects[i].w, rh = rects[i].h;
            if (x < 0) { rw += x; x = 0; }
            if (y < 0) { rh += y; y = 0; }
            /* Clamp the extent to the surface BEFORE any additive compare —
             * an app-supplied w/h near INT_MAX would overflow `x + rw`
             * (signed UB) and skip the bounds guard (audit F4). The subtract
             * form cannot overflow (x is in [0, w)). */
            if (rw > (int)wd->tap.w - x) rw = (int)wd->tap.w - x;
            if (rh > (int)wd->tap.h - y) rh = (int)wd->tap.h - y;
            if (x >= (int)wd->tap.w || y >= (int)wd->tap.h || rw <= 0 || rh <= 0) {
                continue;
            }
            /* rw/rh already clamped to the surface above (overflow-safe). */
            tr[n].x = (uint32_t)x;
            tr[n].y = (uint32_t)y;
            tr[n].w = (uint32_t)rw;
            tr[n].h = (uint32_t)rh;
            n++;
        }
    }
    THYLACINE_PaceFrame(wd);

    /* n == 0 (no rects, too many, or all clipped away) = full-surface. */
    if (thyla_tap_present(&wd->tap, tr, n) != 0) {
        if (THYLACINE_Gone(wd, THYLACINE_GONE_VERDICT_MS)) {
            return THYLACINE_Reattach(_this, window) == 0
                       ? 0
                       : SDL_SetError("thylacine: no compositor came back");
        }
        return SDL_SetError("thylacine: present failed");
    }
    return 0;
}

/* #51 frame pacing (default ON; SDL_THYLACINE_NOPACE=1 opts out --
 * benchmarks): wait for the compositor's next FRAME tick before the
 * present. A 60 Hz compositor can only SHOW 60 fps -- presents beyond
 * that overwrite un-composed pixels and spin a vCPU (the uncapped
 * timedemo's 600 fps + its 122-600 HVF variance). The pump thread bumps
 * frame_seq per TEV_FRAME (never the main thread -- this wait would
 * starve PumpEvents and self-deadlock into timeout-only pacing). ONE
 * timed wait, 50 ms wall-clock bound (the G-5 F1 lesson: never a
 * wake-count bound): a degraded/frozen frame clock (clock-rate ctl,
 * test-mode), a HIDDEN pane (visible-only FRAME emission) or an unarmed
 * surface (FRAME is opt-in, TAPESTRY 18.4 -- a refused arm) degrades to
 * ~20 fps timeout pacing -- background throttling for free -- and
 * teardown (the pump exits after the retire, no further signals) is
 * bounded by the same 50 ms. A spurious wake presents one tick early:
 * pacing slack, never a correctness issue.
 *
 * Shared with the GL swap path since #138. The GL side gates its call on
 * SDL_GL_SetSwapInterval instead of SDL_THYLACINE_NOPACE -- an app that
 * asks for interval 0 has said the same thing the env var says, through
 * the API SDL gives it for exactly this. */
void THYLACINE_PaceFrame(SDL_WindowData *wd)
{
    struct timespec ts;

    if (wd->nopace || !wd->pump_started) {
        return;
    }
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += 50 * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&wd->lock);
    if (wd->frame_seq == wd->presented_seq) {
        pthread_cond_timedwait(&wd->frame_cv, &wd->lock, &ts);
    }
    wd->presented_seq = wd->frame_seq;
    pthread_mutex_unlock(&wd->lock);
}

static void THYLACINE_DestroyWindowFramebuffer(_THIS, SDL_Window *window)
{
    /* The framebuffer IS the weave slot — owned by the surface, freed at
     * DestroyWindow. Nothing to do here. */
    (void)_this;
    (void)window;
}

#endif /* SDL_VIDEO_DRIVER_THYLACINE */
