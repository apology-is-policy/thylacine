/* thyla_tap — the C tapestry client. See thyla_tap.h for the design.
 *
 * The call sequence mirrors usr/lib/libtapestry::Surface::open_on 1:1
 * (connect -> mint -> create -> weave geometry -> SYS_WEFT_MAP -> present
 * + event fids); the reweave mirrors Surface::reweave (ack -> fresh fid ->
 * map-new-before-clunk-old). Divergence from the native client is a bug.
 */
#include "thyla_tap.h"

#include <errno.h>
#include <string.h>
#include <time.h>

#include <thyla/account.h>
#include <thyla/syscall.h>

/* ---- tiny text helpers (the protocol's ctl/geometry lines) ---------- */

static int tap_parse_u32(const char **p, const char *end, uint32_t *out)
{
    const char *s = *p;
    uint64_t v = 0;
    int any = 0;
    while (s < end && (*s == ' ' || *s == '\n' || *s == '\t'))
        s++;
    while (s < end && *s >= '0' && *s <= '9') {
        v = v * 10 + (uint64_t)(*s - '0');
        if (v > 0xffffffffULL)
            return -1;
        s++;
        any = 1;
    }
    if (!any)
        return -1;
    *p = s;
    *out = (uint32_t)v;
    return 0;
}

static char *tap_fmt_u32(char *p, uint32_t v)
{
    char tmp[10];
    int n = 0;
    do {
        tmp[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    while (n)
        *p++ = tmp[--n];
    return p;
}

static long tap_read_all(long fd, char *buf, unsigned long cap)
{
    long n = t_read(fd, buf, cap);
    return n < 0 ? -1 : n;
}

/* ---- who pays for the pixels (TAPESTRY.md 18.3a) -------------------- */

/* The bytes of the one object that holds a w x h weave, which the voucher
 * sets aside: libhalcyon::fund::weave_bytes. No weave is as large as the
 * sizes that would wrap. */
static uint64_t tap_weave_bytes(uint32_t w, uint32_t h)
{
    uint64_t row = (uint64_t)w * 4;
    if (h != 0 && row > UINT64_MAX / 4 / h)
        return UINT64_MAX;
    return ((row * h + 4095) & ~(uint64_t)4095) * THYLA_WEAVE_SLOTS;
}

static long tap_voucher(unsigned long op, struct t_account_voucher_rec *r)
{
    r->h.version = T_ACCOUNT_VERSION;
    r->h.size = sizeof(*r);
    return t_account(T_ACCOUNT_SELF, op, r, sizeof(*r));
}

/* Sends the line cmd..p, which has the compositor allocate a w x h weave, and
 * pays for it: libtapestry's send_funded. The caller has left
 * THYLA_FUND_WORD bytes after p. Returns the write's result, or the errno of a
 * reservation that was refused: then nothing is sent, because the compositor
 * would pay for what this program may not have. */
static long tap_write_funded(long ctl, uint32_t w, uint32_t h, char *cmd, char *p)
{
    struct t_account_voucher_rec v = { .conn = (int)ctl, .cls = T_CLASS_ALLOC,
                                       .bytes = tap_weave_bytes(w, h) };
    long rc = tap_voucher(T_VOUCHER_CREATE, &v);
    if (rc == 0) {
        memcpy(p, " fund=", 6);
        p += 6;
        for (int shift = 60; shift >= 0; shift -= 4)
            *p++ = "0123456789abcdef"[(v.id >> shift) & 15];
    } else if (rc != -EBADF && rc != -ENOSPC && rc != -EAGAIN) {
        return rc; /* those three: no voucher can be had here, whoever asks */
    }
    long sent = t_write(ctl, cmd, (size_t)(p - cmd));
    if (rc == 0) {
        struct t_account_voucher_rec done = { .conn = (int)ctl, .id = v.id };
        (void)tap_voucher(T_VOUCHER_CLOSE, &done);
    }
    return sent;
}

/* ---- the surface path (surface/<id>/<leaf>) ------------------------- */

static long tap_open_leaf(const ThylaTap *t, const char *leaf,
                          unsigned long omode)
{
    char path[48];
    char *p = path;
    memcpy(p, "surface/", 8);
    p += 8;
    p = tap_fmt_u32(p, t->id);
    *p++ = '/';
    while (*leaf)
        *p++ = *leaf++;
    return t_open(t->root, path, (size_t)(p - path), omode);
}

/* Read + parse the weave geometry line "W H stride slot_stride nslots
 * b8g8r8a8" from an open weave fid. */
static int tap_read_geom(long weave_fd, uint32_t *w, uint32_t *h,
                         uint32_t *stride, uint64_t *slot_stride,
                         uint32_t *nslots)
{
    char buf[128];
    long n = tap_read_all(weave_fd, buf, sizeof(buf));
    if (n <= 0)
        return -1;
    const char *p = buf, *end = buf + n;
    uint32_t ss;
    if (tap_parse_u32(&p, end, w) || tap_parse_u32(&p, end, h) ||
        tap_parse_u32(&p, end, stride) || tap_parse_u32(&p, end, &ss) ||
        tap_parse_u32(&p, end, nslots))
        return -1;
    *slot_stride = ss;
    return 0;
}

int thyla_tap_display_size(uint32_t *w, uint32_t *h)
{
    long root = t_open(T_WALK_OPEN_FROM_ROOT, "/srv/tapestry", 13, T_OREAD);
    if (root < 0)
        return -1;
    long ctl = t_open(root, "ctl", 3, T_OREAD);
    if (ctl < 0) {
        t_close(root);
        return -1;
    }
    char buf[256];
    long n = tap_read_all(ctl, buf, sizeof(buf));
    t_close(ctl);
    t_close(root);
    if (n <= 8 || memcmp(buf, "display ", 8) != 0)
        return -1;
    const char *p = buf + 8, *end = buf + n;
    if (tap_parse_u32(&p, end, w) || tap_parse_u32(&p, end, h))
        return -1;
    return 0;
}

int thyla_tap_open(ThylaTap *t, uint32_t w, uint32_t h)
{
    memset(t, 0, sizeof(*t));
    t->root = t->ctl = t->weave_fd = t->present_fd = t->event_fd = -1;

    t->root = t_open(T_WALK_OPEN_FROM_ROOT, "/srv/tapestry", 13, T_OREAD);
    if (t->root < 0)
        goto fail;

    /* Mint: opening surface/new rebinds the fid onto the new surface's
     * ctl (the netd clone idiom); its read yields the id. */
    t->ctl = t_open(t->root, "surface/new", 11, T_ORDWR);
    if (t->ctl < 0)
        goto fail;
    {
        char idbuf[16];
        long n = tap_read_all(t->ctl, idbuf, sizeof(idbuf));
        if (n <= 0)
            goto fail;
        const char *p = idbuf, *end = idbuf + n;
        if (tap_parse_u32(&p, end, &t->id))
            goto fail;
    }

    /* create W H */
    {
        char cmd[40 + THYLA_FUND_WORD];
        char *p = cmd;
        memcpy(p, "create ", 7);
        p += 7;
        p = tap_fmt_u32(p, w);
        *p++ = ' ';
        p = tap_fmt_u32(p, h);
        if (tap_write_funded(t->ctl, w, h, cmd, p) < 0)
            goto fail;
    }

    /* The weave: geometry + the zero-copy map (the kernel issues the lazy
     * Tweft under SYS_WEFT_MAP). */
    t->weave_fd = tap_open_leaf(t, "weave", T_OREAD);
    if (t->weave_fd < 0)
        goto fail;
    if (tap_read_geom(t->weave_fd, &t->w, &t->h, &t->stride,
                      &t->slot_stride, &t->nslots))
        goto fail;
    if (t->w != w || t->h != h || t->stride != w * 4 || t->nslots == 0)
        goto fail;
    {
        long va = t_weft_map(t->weave_fd, 0);
        if (va <= 0)
            goto fail;
        t->map_va = (uint64_t)va;
    }

    t->present_fd = tap_open_leaf(t, "present", T_OWRITE);
    t->event_fd = tap_open_leaf(t, "event", T_OREAD);
    if (t->present_fd < 0 || t->event_fd < 0)
        goto fail;
    return 0;

fail:
    thyla_tap_close(t);
    return -1;
}

int thyla_tap_present(ThylaTap *t, const ThylaRect *rects, int nrects)
{
    /* 32-byte header + up to 63 inline rects (the client-side bound; the
     * server independently caps at 64 total). */
    unsigned char buf[THYLA_TPRESENT_LEN + 63 * THYLA_TRECT_LEN];
    if (nrects < 0 || nrects > 63)
        nrects = 0; /* degrade to full-surface damage */

    ThylaRect r0 = { 0, 0, 0, 0 };
    if (nrects > 0)
        r0 = rects[0];

    uint32_t hdr[8] = {
        THYLA_TPRESENT_V1,
        0,                   /* slot 0 — the single-slot discipline */
        0,                   /* flags */
        (uint32_t)nrects,    /* 0 = full surface */
        r0.x, r0.y, r0.w, r0.h,
    };
    memcpy(buf, hdr, THYLA_TPRESENT_LEN);
    unsigned long len = THYLA_TPRESENT_LEN;
    for (int i = 1; i < nrects; i++) {
        memcpy(buf + len, &rects[i], THYLA_TRECT_LEN);
        len += THYLA_TRECT_LEN;
    }
    return t_write(t->present_fd, buf, len) < 0 ? -1 : 0;
}

int thyla_tap_read_events(ThylaTap *t, ThylaEvent *evs, int max)
{
    unsigned char buf[8 * THYLA_TEVENT_LEN];
    unsigned long cap = (unsigned long)(max < 8 ? max : 8) * THYLA_TEVENT_LEN;
    if (max <= 0)
        return 0;
    long n = t_read(t->event_fd, buf, cap);
    if (n < 0)
        return (int)n; /* the errno: the caller tells a dead session apart */
    if (n == 0)
        return 0; /* stream EOF: the surface retired under us */
    int count = (int)(n / THYLA_TEVENT_LEN);
    for (int i = 0; i < count; i++) {
        const unsigned char *r = buf + (unsigned long)i * THYLA_TEVENT_LEN;
        ThylaEvent *e = &evs[i];
        memcpy(&e->kind, r + 0, 2);
        memcpy(&e->code, r + 2, 2);
        memcpy(&e->value, r + 4, 4);
        memcpy(&e->rune, r + 8, 4);
        memcpy(&e->mods, r + 12, 2);
        memcpy(&e->flags, r + 14, 2);
        memcpy(&e->tick, r + 16, 8);
    }
    return count;
}

static uint64_t tap_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void tap_sleep_ns(uint64_t ns)
{
    struct timespec ts;
    ts.tv_sec = (time_t)(ns / 1000000000ull);
    ts.tv_nsec = (long)(ns % 1000000000ull);
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

/* libtapestry connect_retry_ms: the pause after `attempt` failed tries. */
static uint32_t tap_retry_ms(uint32_t attempt)
{
    uint32_t ms = 50u << (attempt < 16u ? attempt : 16u);
    return ms < 500u ? ms : 500u;
}

int thyla_tap_open_within(ThylaTap *t, uint32_t w, uint32_t h,
                          uint32_t within_ms)
{
    uint64_t now = tap_now_ns();
    uint64_t end = now + (uint64_t)within_ms * 1000000ull;
    uint32_t attempt = 0;

    for (;;) {
        uint64_t next;
        if (thyla_tap_open(t, w, h) == 0)
            return 0;
        now = tap_now_ns();
        if (now >= end)
            return -1;
        next = now + (uint64_t)tap_retry_ms(attempt) * 1000000ull;
        if (next > end)
            next = end;
        if (attempt < 0xffffffffu)
            attempt++;
        tap_sleep_ns(next - now);
    }
}

int thyla_tap_glsrc(ThylaTap *t, uint32_t ctx_pub)
{
    if (t->ctl < 0)
        return -1;
    if (ctx_pub == 0)
        return t_write(t->ctl, "glsrc off", 9) < 0 ? -1 : 0;
    char cmd[24];
    char *p = cmd;
    memcpy(p, "glsrc ", 6);
    p += 6;
    p = tap_fmt_u32(p, ctx_pub);
    return t_write(t->ctl, cmd, (size_t)(p - cmd)) < 0 ? -1 : 0;
}

int thyla_tap_title(ThylaTap *t, const char *title)
{
    char cmd[256] = "title ";
    size_t n = strnlen(title, sizeof(cmd) - 6);
    if (t->ctl < 0)
        return -1;
    /* Do not split a UTF-8 codepoint at the bound. SDL supplies UTF-8. */
    if (n == sizeof(cmd) - 6) {
        while (n && ((unsigned char)title[n] & 0xc0) == 0x80)
            n--;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)title[i];
        cmd[6 + i] = (c < 0x20 || c == 0x7f) ? ' ' : (char)c;
    }
    return t_write(t->ctl, cmd, 6 + n) == (long)(6 + n) ? 0 : -1;
}

/* reference/139 "Frame intent": declare this surface DYNAMIC (pin the
 * compositor clock while visible) or STATIC (throttle-eligible). SDL games/
 * video declare DYNAMIC after open; the compositor visible-gates the pin.
 * ctl "intent dynamic" | "intent static". Returns 0 or -1. */
int thyla_tap_intent(ThylaTap *t, int dynamic)
{
    if (t->ctl < 0)
        return -1;
    if (dynamic)
        return t_write(t->ctl, "intent dynamic", 14) < 0 ? -1 : 0;
    return t_write(t->ctl, "intent static", 13) < 0 ? -1 : 0;
}

/* TAPESTRY 18.4: arm (on != 0) or disarm FRAME delivery to this surface.
 * A new surface starts disarmed, so a pacing client arms it after every
 * open. ctl "frame on" | "frame off". Returns 0 or -1. */
int thyla_tap_frame(ThylaTap *t, int on)
{
    if (t->ctl < 0)
        return -1;
    if (on)
        return t_write(t->ctl, "frame on", 8) < 0 ? -1 : 0;
    return t_write(t->ctl, "frame off", 9) < 0 ? -1 : 0;
}

/* The weave the server has now, mapped: *fd and its geometry. 0 when the kernel refused the
 * mapping, -1 for anything else that is wrong; nothing is open then. */
static long tap_map_weave(const ThylaTap *t, uint32_t w, uint32_t h, long *fd,
                          uint64_t *slot_stride)
{
    uint32_t gw, gh, stride, nslots;
    long va;
    *fd = tap_open_leaf(t, "weave", T_OREAD);
    if (*fd < 0)
        return -1;
    if (tap_read_geom(*fd, &gw, &gh, &stride, slot_stride, &nslots) ||
        gw != w || gh != h || stride != w * 4 || nslots != t->nslots) {
        t_close(*fd);
        return -1;
    }
    va = t_weft_map(*fd, 0);
    if (va <= 0) {
        t_close(*fd);
        return 0;
    }
    return va;
}

int thyla_tap_reweave(ThylaTap *t, uint32_t w, uint32_t h, uint16_t serial)
{
    /* resize W H <serial>: the Rwrite is the server's generation fence. */
    {
        char cmd[48 + THYLA_FUND_WORD];
        char *p = cmd;
        memcpy(p, "resize ", 7);
        p += 7;
        p = tap_fmt_u32(p, w);
        *p++ = ' ';
        p = tap_fmt_u32(p, h);
        *p++ = ' ';
        p = tap_fmt_u32(p, serial);
        long rc = tap_write_funded(t->ctl, w, h, cmd, p);
        if (rc < 0)
            return rc == -EAGAIN ? -2 : rc == -ENOMEM ? -3 : -1;
    }

    /* Fresh weave fid (the old fid's kernel-side map binding is pinned to
     * the old generation); map new BEFORE clunking old so the client stays
     * mapped throughout. */
    long new_fd;
    uint64_t slot_stride;
    long va = tap_map_weave(t, w, h, &new_fd, &slot_stride);
    if (va == 0) {
        /* The new pixels did not fit beside the old, which are no use to
         * the new generation: give those back and ask once more. */
        t_close(t->weave_fd);
        t->weave_fd = -1;
        t->map_va = 0;
        va = tap_map_weave(t, w, h, &new_fd, &slot_stride);
    }
    if (va <= 0)
        return -1;
    if (t->weave_fd >= 0)
        t_close(t->weave_fd); /* drops the old generation's client mapping */
    t->weave_fd = new_fd;
    t->map_va = (uint64_t)va;
    t->w = w;
    t->h = h;
    t->stride = w * 4;
    t->slot_stride = slot_stride;
    return 0;
}

void thyla_tap_request_close(ThylaTap *t)
{
    /* "destroy" on the surface ctl retires the surface; tapestryd then
     * reads its event fid EMPTY (server.rs: "a retired surface's event
     * fid reads empty (stream end)") -> a parked event reader wakes on
     * EOF, bounded + frame-clock-independent. Best-effort. */
    if (t->ctl >= 0) {
        t_write(t->ctl, "destroy", 7);
    }
}

void thyla_tap_close(ThylaTap *t)
{
    /* The weave clunk drops the client mapping; the session close (root)
     * retires every surface minted on it. */
    if (t->event_fd >= 0)
        t_close(t->event_fd);
    if (t->present_fd >= 0)
        t_close(t->present_fd);
    if (t->weave_fd >= 0)
        t_close(t->weave_fd);
    if (t->ctl >= 0)
        t_close(t->ctl);
    if (t->root >= 0)
        t_close(t->root);
    t->root = t->ctl = t->weave_fd = t->present_fd = t->event_fd = -1;
    t->map_va = 0;
}
