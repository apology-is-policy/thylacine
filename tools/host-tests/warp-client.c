/* Mesa's client of /srv/warp (usr/ports/mesa/patches: warp_client.c) against a server, a memory
 * account and the kernel's own rounding here: who pays for each buffer, out of how many vouchers,
 * and what comes back. */
#include <assert.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <thyla/account.h>
#include <thyla/syscall.h>
typedef uint64_t u64;
#include "plan.inc"             /* kobj_dma_plan_pages, cut out of kernel/dma_handle.c */
#include "warp_client.c"

enum { FDS = 32, VOUCHERS = 256 };
static char fds[FDS][64];                       /* the path each stands for */
static struct { u64 id, left; int open; } vs[VOUCHERS];
static int  nvs, standing, checks, minted, records, sent, unpaid, built;
static u64  used, aside, limit;                 /* pages of this program's account */
static u64  sizes[4096];                        /* pages of each buffer that stands */
static long no_voucher;                         /* what VOUCHER_CREATE says whoever asks; 0: nothing */
/* What the server does with the next creates: a letter each, then every one is made. */
static const char *script = "";
#define CHECK(c) do { assert(c); checks++; } while (0)

static long open_as(const char *path, unsigned long n)
{
    for (int i = 1; i < FDS; i++)
        if (!fds[i][0]) { assert(n < 64); memcpy(fds[i], path, n); fds[i][n] = 0; return i; }
    assert(!"files left open"); return -1;
}
static int ends(const char *s, const char *tail)
{
    size_t n = strlen(s), m = strlen(tail);
    return n >= m && !strcmp(s + n - m, tail);
}
long t_open(long from, const char *path, unsigned long n, unsigned long mode)
{
    (void)mode;
    if (from == T_WALK_OPEN_FROM_ROOT) return open_as("ROOT", 4);
    assert(from > 0 && !strcmp(fds[from], "ROOT"));
    if (n == 12 && !memcmp(path, "ctx/5/bo/new", 12)) { minted++; records++; }
    return open_as(path, n);
}
long t_close(long fd) { assert(fd > 0 && fds[fd][0]); fds[fd][0] = 0; return 0; }
long t_pread(long fd, void *buf, unsigned long cap, long off)
{
    const char *p = fds[fd]; unsigned bo;
    assert(!off);
    if (!strcmp(p, "ctl"))          return snprintf(buf, cap, "virgl 1\nbo-cap 4096\nfence-lane 8\n");
    if (!strcmp(p, "ctx/new"))      return snprintf(buf, cap, "5\n");
    if (!strcmp(p, "ctx/5/bo/new")) return snprintf(buf, cap, "%d\n", minted);
    if (!strcmp(p, "ctx/5/ctl"))    return snprintf(buf, cap, "fence-signaled 0\n");
    if (sscanf(p, "ctx/5/bo/%u/info", &bo) == 1) return snprintf(buf, cap, "res %u\n", bo + 100);
    return snprintf(buf, cap, "0\n");
}
long t_read(long fd, void *buf, unsigned long cap) { return t_pread(fd, buf, cap, 0); }
long t_weft_map(long fd, unsigned long f) { (void)fd; (void)f; return -1; }

static long create3d(unsigned bo, const char *line)
{
    unsigned long long size, id = 0; int at = 0;
    assert(sscanf(line, "create3d %*u %*u %*u %*u %*u %*u %*u %*u %*u %*u %llu%n", &size, &at) == 1);
    line += at;
    if (*line) {
        assert(!strncmp(line, " fund=", 6) && strlen(line) == 22 && strspn(line + 6, "0123456789abcdef") == 16);
        id = strtoull(line + 6, NULL, 16);
    }
    sent++; records--;                          /* built or refused, the record is used up */
    char does = *script ? *script++ : 'm';
    if (does == 'b') return -EIO;               /* refused before any memory was made */
    u64 pages = kobj_dma_plan_pages(size);
    if (!id) unpaid++;
    else {
        int i = 0;
        while (i < nvs && !(vs[i].open && vs[i].id == id)) i++;
        assert(i < nvs);                        /* a voucher that stands */
        assert(vs[i].left >= pages);            /* and is not short */
        vs[i].left -= pages; aside -= pages;
        if (does != 'm') return does == 's' ? -EAGAIN : -EIO;   /* made, paid for, and gone with the device's no */
        used += pages; sizes[bo] = pages;
    }
    if (does != 'm') return does == 's' ? -EAGAIN : -EIO;
    built++;
    return 0;
}
long t_write(long fd, const void *buf, unsigned long n)
{
    char line[256]; unsigned bo;
    assert(n < sizeof(line)); memcpy(line, buf, n); line[n] = 0;
    if (!strcmp(fds[fd], "ctx/5/ctl")) { assert(!strcmp(line, "destroy")); return (long)n; }
    assert(sscanf(fds[fd], "ctx/5/bo/%u/ctl", &bo) == 1 && ends(fds[fd], "/ctl"));
    if (!strcmp(line, "destroy")) {
        if (sizes[bo]) { used -= sizes[bo]; sizes[bo] = 0; } else records--;
        return (long)n;
    }
    long rc = create3d(bo, line);
    return rc ? rc : (long)n;
}
long t_account(long who, unsigned long op, void *rec, unsigned long size)
{
    struct t_account_voucher_rec *r = rec;
    assert(who == T_ACCOUNT_SELF && size == sizeof(*r) && !strcmp(fds[r->conn], "ROOT"));
    assert(r->h.version == T_ACCOUNT_VERSION && r->h.size == size && !r->h.flags && !r->h.pad && !r->h.incarnation);
    if (op == T_VOUCHER_CREATE) {
        assert(r->cls == T_CLASS_ALLOC && r->id == 0 && r->bytes);
        if (no_voucher) return no_voucher;
        u64 pages = kobj_dma_plan_pages(r->bytes);
        if (used + aside + pages > limit) return -ENOMEM;
        assert(nvs < VOUCHERS && !standing);    /* one at a time */
        vs[nvs].id = r->id = 0x00ab000000000000ull + (u64)nvs; vs[nvs].left = pages; vs[nvs].open = 1;
        nvs++; standing++; aside += pages;
        return 0;
    }
    assert(op == T_VOUCHER_CLOSE && !r->cls && !r->bytes);
    for (int i = 0; i < nvs; i++)
        if (vs[i].open && vs[i].id == r->id) { vs[i].open = 0; standing--; aside -= vs[i].left; return 0; }
    assert(!"close of a voucher that does not stand"); return -ESTALE;
}

static struct warp_conn w;
static void begin(const char *does)
{
    memset(fds, 0, sizeof(fds)); memset(vs, 0, sizeof(vs)); memset(sizes, 0, sizeof(sizes));
    nvs = standing = minted = records = sent = unpaid = built = 0; used = aside = 0; limit = 1u << 20; no_voucher = 0; script = does;
    assert(warp_open(&w) == 0);
}
static void end(void)
{
    warp_close(&w);
    CHECK(standing == 0 && aside == 0);         /* what was not spent has come back */
    CHECK(records == 0);                        /* no record is left behind for the server to keep */
    for (int i = 1; i < FDS; i++) assert(!fds[i][0]);
}
static uint32_t make(uint32_t size)
{
    uint32_t got = size, res = 0;
    uint32_t bo = warp_bo_create(&w, 2, 1, 2, 64, 64, 1, 1, 0, 0, 0, &got, &res);
    if (bo) assert(res == bo + 100 && got >= size && got % 4096 == 0);
    return bo;
}

static int other_ran;
static void other_thread(void *arg)             /* makes buffers while the first waits with the lock let go */
{
    (void)arg;
    if (other_ran++) return;
    for (int i = 0; i < 5; i++) assert(make(1 << 20));
}

int main(void)
{
    /* Every size of buffer is paid for, and by the word alone. */
    begin("");
    u64 want = 0;
    for (uint32_t s = 1; s <= 64u << 20; s = s * 3 + 5) { CHECK(make(s)); want += kobj_dma_plan_pages((s + 4095ull) & ~4095ull); }
    for (uint32_t s = 4096; s < (6u << 20); s += 68 * 4096) { CHECK(make(s)); want += kobj_dma_plan_pages(s); }
    CHECK(used == want && unpaid == 0);
    end();

    /* One voucher for many small ones. */
    begin("");
    for (int i = 0; i < 128; i++) CHECK(make(64 * 1024));
    CHECK(nvs == 4 && used == 128 * 16);
    uint32_t bo = make(4096); CHECK(bo && nvs == 5);
    warp_bo_destroy(&w, bo, -1); CHECK(used == 128 * 16);
    end();

    /* A create that was refused after its memory was made has spent the voucher; one before has not. */
    begin("aaaabbbbabababab");
    for (int i = 0; i < 16; i++) CHECK(!make(512 * 1024));
    for (int i = 0; i < 16; i++) CHECK(make(512 * 1024));
    CHECK(used == 16 * 128);
    end();

    /* A stall that keeps a create, and another thread's buffers during the wait. */
    begin("sss");
    other_ran = 0; w.wait_begin = other_thread;
    CHECK(make(1 << 20));
    CHECK(other_ran == 3 && built == 6 && used == 6 * 256);
    end();

    /* No room for a whole block: just what the buffer takes. No room for that: nothing is asked of the server. */
    begin("");
    limit = 40;
    CHECK(make(64 * 1024) && make(64 * 1024));
    CHECK(used == 32 && aside == 0);
    int before = sent;
    CHECK(!make(64 * 1024));
    CHECK(sent == before && unpaid == 0 && used == 32);
    CHECK(make(32 * 1024) && used == 40);
    end();

    /* Where nobody can have a voucher the server decides; any other refusal ends it here. */
    static const long none[] = { -EBADF, -ENOSPC, -EAGAIN };
    for (int i = 0; i < 3; i++) {
        begin(""); no_voucher = none[i];
        CHECK(make(8192) && unpaid == 1 && used == 0);
        no_voucher = 0; CHECK(make(8192) && unpaid == 1 && used == 2);
        end();
    }
    begin(""); no_voucher = -EINVAL; CHECK(!make(8192) && sent == 0); end();

    printf("warp-client: %d checks\n", checks);
    return 0;
}
