/* The SDL port's display client (usr/ports/sdl2/thylacine/thyla_tap.c) against a compositor and
 * a kernel of its own here: which lines it sends, with whose voucher, and what it gives back. */
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <thyla/account.h>
#include <thyla/syscall.h>
#include "thyla_tap.c"

enum { ROOT = 40, CTL, PRESENT, EVENT, WEAVE };     /* and every later weave fid its own number */
#define ID 0x00ab00000000cdefull
static char line[128];          /* the last ctl line */
static int  lines, open_vouchers, made, checks;
static long refuse, answer;     /* what VOUCHER_CREATE and the ctl write say; 0: yes */
static uint64_t aside;          /* bytes of the open voucher */
static uint32_t geom_w, geom_h;
static int  weaves, maps, room = 2;     /* weave fids open, mappings, and how many the kernel has room for */
static char held[256];                  /* by fid: open, and 2 when mapped too */

long t_open(long from, const char *path, unsigned long n, unsigned long mode)
{
    (void)mode;
    if (from == T_WALK_OPEN_FROM_ROOT) return ROOT;
    assert(from == ROOT);
    if (n == 11 && !memcmp(path, "surface/new", 11)) return CTL;
    assert(n > 10 && !memcmp(path, "surface/7/", 10));
    path += 10; n -= 10;
    if (n == 5 && !memcmp(path, "weave", 5)) {
        long fd = WEAVE;
        while (held[fd]) fd++;
        assert(fd < (long)sizeof(held) - 1);
        held[fd] = 1; weaves++;
        return fd;
    }
    return n == 7 && !memcmp(path, "present", 7) ? PRESENT : EVENT;
}
long t_close(long fd)
{
    assert(fd >= ROOT && fd < (long)sizeof(held));
    if (fd >= WEAVE) { assert(held[fd]); weaves--; maps -= held[fd] == 2; held[fd] = 0; }
    return 0;
}
long t_weft_map(long fd, unsigned long flags)
{
    assert(fd >= WEAVE && held[fd] == 1 && !flags);
    if (maps >= room) return -ENOMEM;
    held[fd] = 2; maps++;
    return 0x100000 * fd;
}
long t_read(long fd, void *buf, unsigned long cap)
{
    if (fd == CTL) return snprintf(buf, cap, "7");
    assert(fd >= WEAVE && held[fd]);
    return snprintf(buf, cap, "%u %u %u %u 3 b8g8r8a8", geom_w, geom_h, geom_w * 4, geom_w * 4 * geom_h);
}
long t_write(long fd, const void *buf, unsigned long n)
{
    if (fd == PRESENT) return (long)n;
    assert(fd == CTL && n < sizeof(line));
    memcpy(line, buf, n); line[n] = 0; lines++;
    assert(!strstr(line, "fund=") || open_vouchers == 1);       /* named while it stands */
    return answer ? answer : (long)n;
}
long t_account(long who, unsigned long op, void *rec, unsigned long size)
{
    struct t_account_voucher_rec *r = rec;
    assert(who == T_ACCOUNT_SELF && size == sizeof(*r) && r->conn == CTL);
    assert(r->h.version == T_ACCOUNT_VERSION && r->h.size == size && !r->h.flags && !r->h.pad && !r->h.incarnation);
    if (op == T_VOUCHER_CREATE) {
        assert(r->cls == T_CLASS_ALLOC && r->id == 0 && !open_vouchers);
        aside = r->bytes;
        if (refuse) return refuse;
        r->id = ID; r->h.incarnation = 99; open_vouchers++; made++;
        return 0;
    }
    assert(op == T_VOUCHER_CLOSE && r->id == ID && !r->cls && !r->bytes && open_vouchers == 1);
    open_vouchers--;
    return 0;
}
#define C(x) do { checks++; assert(x); } while (0)
static int start(ThylaTap *t, uint32_t w, uint32_t h)
{
    lines = made = 0; line[0] = 0; aside = 0; geom_w = w; geom_h = h;
    memset(held, 0, sizeof(held)); weaves = maps = 0;       /* whatever the last window left */
    return thyla_tap_open(t, w, h);
}
int main(void)
{
    ThylaTap t;
    /* The word of libhalcyon::fund: sixteen digits, the leading zeros too. */
    C(start(&t, 640, 400) == 0 && !strcmp(line, "create 640 400 fund=00ab00000000cdef"));
    C(aside == 3 * 1024000 && made == 1 && open_vouchers == 0 && lines == 1);
    geom_w = 1025; geom_h = 1;
    C(thyla_tap_reweave(&t, 1025, 1, 65535) == 0 && !strcmp(line, "resize 1025 1 65535 fund=00ab00000000cdef"));
    C(aside == 3 * 8192 && made == 2 && open_vouchers == 0);

    /* The compositor says no: what was set aside still comes back. */
    answer = -EAGAIN; C(thyla_tap_reweave(&t, 640, 400, 1) == -2 && open_vouchers == 0);
    answer = -EIO;    C(thyla_tap_reweave(&t, 640, 400, 1) == -1 && open_vouchers == 0);
    /* No room for the new size: not fatal, and the window is as it was. */
    answer = -ENOMEM; C(thyla_tap_reweave(&t, 640, 400, 1) == -3 && open_vouchers == 0);
    C(t.w == 1025 && t.h == 1 && held[t.weave_fd] == 2 && t.map_va);
    C(weaves == 1 && maps == 1);
    thyla_tap_close(&t); C(weaves == 0 && maps == 0);
    C(start(&t, 640, 400) == -1 && open_vouchers == 0);
    answer = 0;

    /* Room for one mapping: the old pixels make way for the new. */
    C(start(&t, 640, 400) == 0 && maps == 1);
    room = 1; geom_w = 800; geom_h = 600;
    C(thyla_tap_reweave(&t, 800, 600, 2) == 0 && t.w == 800 && t.h == 600 && t.stride == 3200);
    C(weaves == 1 && maps == 1 && held[t.weave_fd] == 2 && t.map_va == 0x100000ull * (uint64_t)t.weave_fd);
    /* Geometry of another size is no lack of room: the old stay. */
    C(thyla_tap_reweave(&t, 640, 400, 3) == -1 && t.map_va && t.w == 800 && weaves == 1 && maps == 1);
    /* Not even the new alone: no pixels, and nothing names the old. */
    room = 0; geom_w = 640; geom_h = 400;
    C(thyla_tap_reweave(&t, 640, 400, 4) == -1 && !t.map_va && t.weave_fd == -1 && weaves == 0 && maps == 0);
    thyla_tap_close(&t);
    room = 2;

    /* No voucher to be had here: the line goes without the word. */
    const long none[] = { -EBADF, -ENOSPC, -EAGAIN };
    for (int i = 0; i < 3; i++) {
        refuse = none[i];
        C(start(&t, 640, 400) == 0 && !strcmp(line, "create 640 400") && made == 0);
    }
    /* A reservation refused: nothing is sent, or the compositor would pay. */
    const long no[] = { -ENOMEM, -EINVAL, -EACCES };
    for (int i = 0; i < 3; i++) {
        refuse = no[i];
        C(start(&t, 640, 400) == -1 && lines == 0);
        refuse = 0; C(start(&t, 640, 400) == 0);
        refuse = no[i]; lines = 0;
        C(thyla_tap_reweave(&t, 320, 200, 3) == (no[i] == -ENOMEM ? -3 : -1) && lines == 0 && t.w == 640 && t.h == 400);
    }
    refuse = 0;

    /* The sizes of libhalcyon::fund's own tests, and none that wraps. */
    C(tap_weave_bytes(1024, 1) == 3 * 4096 && tap_weave_bytes(1, 1) == 3 * 4096);
    C(tap_weave_bytes(UINT32_MAX, UINT32_MAX) > 1ull << 62);
    C(tap_weave_bytes(1u << 31, 1u << 31) > 1ull << 62);
    C(tap_weave_bytes(1u << 30, 1u << 31) > 1ull << 62);
    (void)start(&t, UINT32_MAX, UINT32_MAX);
    C(!strcmp(line, "create 4294967295 4294967295 fund=00ab00000000cdef"));
    (void)thyla_tap_reweave(&t, UINT32_MAX, UINT32_MAX, 65535);
    C(!strcmp(line, "resize 4294967295 4294967295 65535 fund=00ab00000000cdef"));
    printf("PASS sdl display client tests=%d\n", checks);
    return 0;
}
