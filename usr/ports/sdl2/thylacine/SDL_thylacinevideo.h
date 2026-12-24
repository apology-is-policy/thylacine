/* SDL_thylacine — the Tapestry video backend (G-7a; TAPESTRY.md §9/§18.9).
 *
 * The §9 mapping, realized:
 *   CreateWindowFramebuffer  -> thyla_tap_open (surface create + weave map)
 *   UpdateWindowFramebuffer  -> a synchronous tpresent write (the Rwrite is
 *                               the completion — tear-free by construction)
 *   PumpEvents               -> a pthread pump blocking on the event fid,
 *                               drained + translated on the SDL thread
 *
 * This file sits OUTSIDE the vendored tree (usr/ports/sdl2/thylacine/);
 * build_sdl2() copies it into the build-dir tree at src/video/thylacine/,
 * so the relative includes mirror the dummy driver's.
 */
#ifndef SDL_thylacinevideo_h_
#define SDL_thylacinevideo_h_

#include "../../SDL_internal.h"
#include "../SDL_sysvideo.h"

#include <pthread.h>

#include "thyla_tap.h"

/* The pump ring: bounded, mutex-protected, filled by the pump thread,
 * drained by PumpEvents on the SDL thread. tapestryd bounds its own
 * per-surface queue independently; a full ring here drops the NEWEST
 * record (a bounded-input posture, never a block). */
#define THYLACINE_EVQ_CAP 256

typedef struct SDL_WindowData
{
    ThylaTap tap;
    pthread_t pump;
    int pump_started;
    pthread_mutex_t lock;
    ThylaEvent q[THYLACINE_EVQ_CAP];
    int q_head;
    int q_len;
    /* G-7c pointer state: the last surface-relative absolute position
     * (TEV_PTR_MOVE packs x<<16|y). Relative mode derives deltas from
     * successive positions DRIVER-side -- the tablet is absolute and SDL's
     * warp emulation needs a warpable host cursor this backend lacks. */
    int ptr_x;
    int ptr_y;
    int ptr_valid;
    /* #51 frame pacing: the pump thread bumps frame_seq + signals on
     * every TEV_FRAME it reads off the fid (driver-private fields -- the
     * pump must never touch SDL state, the G-7c F2 rule); the present
     * path timed-waits for the seq to advance past presented_seq. The
     * bump CANNOT live at translation (main thread): the present's wait
     * would then starve PumpEvents and self-deadlock into pure-timeout
     * pacing. */
    pthread_cond_t frame_cv;
    uint32_t frame_seq;
    uint32_t presented_seq;
    int nopace;
    /* COMPOSITOR-SUPERVISION section 10 item 6 (vote M103): the pump sets
     * `gone` under `lock` when its read finds the session dead, and leaves;
     * the main thread re-attaches at its next PumpEvents, present or swap.
     * `gen` counts the surfaces this window has had, so a GL context bound
     * to an earlier one re-binds even when the new mapping lands at the old
     * address with the old size. */
    int gone;
    uint32_t gen;
} SDL_WindowData;

typedef struct SDL_VideoData
{
    /* The single window this backend supports at a time (the compositor
     * gives an SDL app one pane; a second SDL_CreateWindow fails). */
    SDL_Window *window;
    /* GL swap interval (#138): 0 = present as fast as drawn, 1 = wait for
     * the compositor's frame tick. Defaults to 1 for the same reason the
     * framebuffer path paces by default (#51) -- a 60 Hz compositor can only
     * SHOW 60 fps, so an unthrottled presenter overwrites un-composed pixels
     * and spins a vCPU. SDL's own default is 0, and the difference is
     * deliberate: on a host GL driver an unthrottled swap costs the app
     * nothing, here it costs the whole guest. */
    int gl_swap_interval;
} SDL_VideoData;

/* Wait for the compositor's next frame tick, bounded (see the #51 block in
 * SDL_thylacinevideo.c for the full contract). Shared by the framebuffer
 * present and the GL swap -- one pacing policy, not two. */
extern void THYLACINE_PaceFrame(SDL_WindowData *wd);

/* How long a failed present, swap or reweave waits for the pump's verdict:
 * the compositor's death fails the pump's read in the same step, so the
 * verdict follows within a scheduling slice, and the bound is only what a
 * failure on a live session costs. */
#define THYLACINE_GONE_VERDICT_MS 500

/* Whether the pump found the compositor gone, waiting up to `wait_ms` for its
 * verdict (a failed write is only a suspicion; the pump's read is the judge).
 * False when no pump runs. */
extern SDL_bool THYLACINE_Gone(SDL_WindowData *wd, int wait_ms);

/* Re-create the window's surface on the compositor that comes back (section
 * 10 item 6), on the SDL thread: the old surface and its mapping go first,
 * then SDL's window surface is invalidated and the app gets SIZE_CHANGED and
 * EXPOSED. 0 re-attached; -1 none came back, and the app is sent CLOSE. */
extern int THYLACINE_Reattach(_THIS, SDL_Window *window);

#endif /* SDL_thylacinevideo_h_ */
