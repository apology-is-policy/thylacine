// The numbers of rings, memory and images in Mesa's Venus renderer, over a made-up compositor:
// the client's file whole, the renderer's ring functions cut out of theirs (ring-index.py).
#include <stdlib.h>
#include "warp_client.c"

typedef int mtx_t;
struct vn_renderer { int x; };
struct vn_renderer_shmem { int refcount; uint32_t res_id; size_t mmap_size; void *mmap_ptr; };
struct thylacine_shmem { struct vn_renderer_shmem base; uint32_t ridx; long map_fd; };
struct cache { int x; };
struct array { struct thylacine_shmem e[4096]; };
struct thylacine { struct vn_renderer base; struct warp_conn warp; mtx_t mutex; uint64_t ring_bitmap; struct array shmem_array; struct cache shmem_cache; };
#define THY_PAGE 4096u
#define THY_RING_MAX (1u << 20)
#define THY_RING_SLOTS 64u
#define VN_REFCOUNT_INIT(n) (n)
#define mtx_lock(m) ((void)++*(m))
#define mtx_unlock(m) ((void)--*(m))
static struct vn_renderer_shmem *vn_renderer_shmem_cache_get(struct cache *c, size_t n) { (void)c; (void)n; return NULL; }
static struct thylacine_shmem *util_sparse_array_get(struct array *a, uint32_t id) { return &a->e[id % 4096]; }
#include "renderer.inc"

// ---- the compositor ----
enum { NEW = 1, CTL, INFO, MAP };
enum fault { NONE, FULL, STALL, SPENT, NO_OPEN, EIO_NOT_MADE, EIO_MADE, EINTR_MADE, NO_INFO, ODD_INFO, NO_MAP, NFAULTS };
static const char *const fault_name[] = { "none", "full", "stall", "spent", "no-open", "eio-not-made", "eio-made", "eintr-made", "no-info", "odd-info", "no-map" };
static enum fault fault;
// What the destroy verb meets. The last: the slot went between its open and its write.
static enum { SAYS, OPEN_EIO, WRITE_EIO, WRITE_SHORT, OPEN_ENOENT, WRITE_ENOENT } reclaim;
static const char *const reclaim_name[] = { "", "no answer to the open, ", "no answer to the write, ", "half a write, ", "", "gone at the write, " };
static struct { bool stands; uint32_t res; } slot[3][256];
static struct { int file, fam; uint32_t n; } fds[512];
static const char *const fam_name[] = { "ring", "mem", "img" };
static const unsigned fam_max[] = { 64, 256, 16 };
static uint32_t next_res;
static int open_fds, destroyed;
static long long now_ms;
static char page[4096];
static struct thylacine tly;

int fake_clock(int c, struct timespec *t) { (void)c; t->tv_sec = now_ms / 1000; t->tv_nsec = now_ms % 1000 * 1000000; return 0; }
static void unlocked(void) { if (tly.mutex != 0) { puts("FAIL a stall is waited out under the lock"); exit(1); } }
int fake_sleep(const struct timespec *t, void *r) { (void)r; unlocked(); now_ms += t->tv_nsec / 1000000; return 0; }
long t_yield(void) { unlocked(); now_ms++; return 0; }
long t_account(long who, unsigned long op, void *r, size_t n) { (void)who; (void)op; (void)r; (void)n; return -EAGAIN; }
static long fd_new(int file, int fam, uint32_t n)
{
	for (int i = 1; i < 512; i++)
		if (!fds[i].file) { fds[i].file = file; fds[i].fam = fam; fds[i].n = n; open_fds++; return i; }
	puts("FAIL a file is left open at every turn"); exit(1);
}
long t_close(long fd) { if (fd <= 0 || !fds[fd].file) { puts("FAIL a file is closed twice"); exit(1); } fds[fd].file = 0; open_fds--; return 0; }
long t_open(long root, const char *path, size_t len, unsigned long mode)
{
	(void)root; (void)mode;
	if (tly.warp.wedged) { printf("FAIL a dead connection is asked: %.*s\n", (int)len, path); exit(1); }
	for (int f = 0; f < 3; f++) {
		char want[64], file[16]; unsigned n;
		snprintf(want, sizeof want, "ctx/7/%s/new", fam_name[f]);
		if (len == strlen(want) && !memcmp(path, want, len)) return fault == NO_OPEN ? -ENOENT : fd_new(NEW, f, 0);
		snprintf(want, sizeof want, "ctx/7/%s/%%u/%%15s", fam_name[f]);
		if (sscanf(path, want, &n, file) != 2) continue;
		if (!strcmp(file, "ctl") && reclaim == OPEN_EIO) return -EIO;
		if (!strcmp(file, "ctl") && reclaim == OPEN_ENOENT) return -ENOENT;
		if (!strcmp(file, "info") && fault == NO_INFO) return -EIO;
		if (n >= fam_max[f] || !slot[f][n].stands) return -ENOENT;
		return fd_new(!strcmp(file, "ctl") ? CTL : !strcmp(file, "info") ? INFO : MAP, f, n);
	}
	printf("FAIL no such file here: %.*s\n", (int)len, path); exit(1);
}
long t_pread(long fd, void *buf, size_t cap, long off)
{
	(void)off;
	if (fds[fd].file != INFO) { puts("FAIL the wrong file is read"); exit(1); }
	return snprintf(buf, cap, fault == ODD_INFO ? "gone %u\n" : "res %u size 4096\n", slot[fds[fd].fam][fds[fd].n].res);
}
long t_read(long fd, void *buf, size_t cap) { (void)fd; (void)buf; (void)cap; return -EIO; }
long t_write(long fd, const void *buf, size_t len)
{
	char s[128]; unsigned a, b; int f = fds[fd].fam;
	snprintf(s, sizeof s, "%.*s", (int)len, (const char *)buf);
	if (fds[fd].file == CTL) {
		if (strcmp(s, "destroy")) return -EINVAL;
		if (reclaim == WRITE_EIO) return -EIO;
		if (reclaim == WRITE_SHORT) return (long)len - 1;
		slot[f][fds[fd].n].stands = false;
		if (reclaim == WRITE_ENOENT) return -ENOENT;
		destroyed++; return (long)len;
	}
	if (sscanf(s, "%u %u", &a, &b) != 2) return -EINVAL;
	unsigned n = f == 2 ? a : b;
	if (n >= fam_max[f] || (f == 0 && !strstr(s, " host3d"))) return -EINVAL;
	if (slot[f][n].stands) return -EINVAL;   // the duplicate before all else, as in wring_mint
	switch (fault) {
	case FULL: return -ENOMEM;
	case STALL: return -EAGAIN;
	case SPENT: return -ESTALE;
	case EIO_NOT_MADE: return -EIO;
	default: break;
	}
	slot[f][n].stands = true; slot[f][n].res = ++next_res;
	return fault == EIO_MADE ? -EIO : fault == EINTR_MADE ? -EINTR : (long)len;
}
long t_weft_map(long fd, long flags) { (void)flags; return fault == NO_MAP || fds[fd].file != MAP ? -ENOMEM : (long)(uintptr_t)page; }

// ---- what is asked ----
static char leg[64];
static void bad(const char *what, long got, long want) { printf("FAIL %s: %s is %ld, not %ld\n", leg, what, got, want); exit(1); }
#define IS(got, want) do { long g_ = (long)(got); if (g_ != (long)(want)) bad(#got, g_, (long)(want)); } while (0)
static int standing(int f) { int n = 0; for (unsigned i = 0; i < 256; i++) n += slot[f][i].stands; return n; }
static int taken(void) { return __builtin_popcountll(tly.ring_bitmap); }
// The renderer's own two, and what another thread does while the lock is let go: once.
static int waits;
static void (*meanwhile)(void);
static void wait_begin(void *arg)
{
	IS(tly.mutex, 1); thylacine_wait_begin(arg); IS(tly.mutex, 0); waits++;
	void (*other)(void) = meanwhile; meanwhile = NULL;
	if (other) other();
}
static void begin(const char *a, const char *b)
{
	snprintf(leg, sizeof leg, "%s%s", a, b);
	memset(&tly, 0, sizeof tly); memset(slot, 0, sizeof slot); memset(fds, 0, sizeof fds);
	tly.warp.ctx = 7; tly.warp.wait_begin = wait_begin; tly.warp.wait_end = thylacine_wait_end; tly.warp.wait_arg = &tly;
	waits = 0; meanwhile = NULL; fault = NONE; reclaim = SAYS; next_res = 0; open_fds = destroyed = 0;
}
static struct vn_renderer_shmem *make(void) { struct vn_renderer_shmem *s = thylacine_shmem_create(&tly.base, 131268); IS(tly.mutex, 0); return s; }
static void end(struct vn_renderer_shmem *s) { thylacine_shmem_destroy_now_locked(&tly.base, s); }
static struct vn_renderer_shmem *others;
static void another_ring(void) { fault = NONE; others = make(); }
static void the_end(void) { tly.warp.wedged = true; }

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "codes")) {   // what each family's mint returns for each failure
		for (int f = 0; f < 3; f++)
			for (int x = NONE; x < NO_MAP; x++)
				for (int r = SAYS; r <= WRITE_ENOENT; r++) {
					uint32_t res = 0; int rc;
					begin("codes", ""); fault = x; reclaim = r; mtx_lock(&tly.mutex);
					rc = f == 0 ? warp_ring_create_host3d(&tly.warp, 3, 4096, &res) : f == 1 ? warp_mem_new(&tly.warp, 3, 4096, 9, &res)
						: warp_img_new(&tly.warp, 3, 4, 4, 1, 16, 9, &res);
					printf("%s %s %d: %d res %u stands %d destroyed %d open %d\n", fam_name[f], fault_name[x], r, rc, res, standing(f), destroyed, open_fds);
				}
		return 0;
	}
	struct vn_renderer_shmem *s[64];
	begin("every ring", "");
	for (int i = 0; i < 64; i++) { s[i] = make(); IS(s[i] != NULL, 1); IS(s[i]->res_id, i + 1); IS(s[i]->mmap_size, 135168); }
	IS(make() == NULL, 1); IS(standing(0), 64);
	for (int i = 0; i < 64; i++) end(s[i]);
	IS(standing(0), 0); IS(taken(), 0); IS(open_fds, 0);

	// Whatever a mint meets, a hundred times over: while the compositor can say that nothing
	// stands, no number is lost, no ring is left standing, and the next one is made.
	for (int x = FULL; x < NFAULTS; x++) {
		begin("a hundred times ", fault_name[x]); fault = x; long long t = now_ms;
		for (int i = 0; i < 100; i++) IS(make() == NULL, 1);
		IS(waits >= (x == STALL ? 6400 : 0), 1);
		IS(now_ms - t >= (x == STALL ? 100 * 35000 : 0), 1); IS(now_ms - t < (x == STALL ? 100 * 36000 : 1), 1);
		IS(taken(), 0); IS(standing(0), 0); IS(open_fds, 0);
		fault = NONE; s[0] = make(); IS(s[0] != NULL, 1); IS(taken(), 1);
	}
	// It cannot say so: the number stays taken as long as a ring may stand at it, and the next number serves.
	for (int r = OPEN_EIO; r <= WRITE_SHORT; r++)
		for (int x = EIO_MADE; x <= NO_MAP; x++) {
			begin(reclaim_name[r], fault_name[x]); fault = x; reclaim = r;
			IS(make() == NULL, 1); IS(taken(), 1); IS(standing(0), 1); IS(open_fds, 0);
			fault = NONE; reclaim = SAYS; s[0] = make(); IS(s[0] != NULL, 1); IS(taken(), 2); IS(standing(0), 2);
		}
	// The server says that it knows no such ring: nothing stands there.
	for (int x = EIO_MADE; x < NO_MAP; x++) {
		begin(reclaim_name[WRITE_ENOENT], fault_name[x]); fault = x; reclaim = WRITE_ENOENT;
		IS(make() == NULL, 1); IS(taken(), 0); IS(standing(0), 0); IS(open_fds, 0);
	}
	// The kernel says ENOENT for a walk that failed for another reason: the number is handed out again,
	// meets the ring that stands, and is kept. One failure more, and that ring is let be.
	begin("a ring that nobody knew of", ""); fault = EIO_MADE; reclaim = OPEN_ENOENT;
	IS(make() == NULL, 1); IS(taken(), 0); IS(standing(0), 1);
	fault = NONE; reclaim = SAYS;
	IS(make() == NULL, 1); IS(taken(), 1); IS(standing(0), 1); IS(destroyed, 0);
	s[0] = make(); IS(s[0] != NULL, 1); IS(standing(0), 2);
	end(s[0]); IS(standing(0), 1); IS(taken(), 1);

	// The lock is let go while a stall is waited out: another thread makes a ring of its own then,
	// or finds the connection dead, and a dead one is asked nothing more.
	begin("another ring meanwhile", ""); fault = STALL; meanwhile = another_ring; others = NULL;
	s[0] = make(); IS(s[0] != NULL, 1); IS(others != NULL, 1); IS(waits, 1);
	IS(((struct thylacine_shmem *)s[0])->ridx, 0); IS(((struct thylacine_shmem *)others)->ridx, 1);
	IS(taken(), 2); IS(standing(0), 2);
	begin("the connection dies meanwhile", ""); fault = STALL; meanwhile = the_end;
	IS(make() == NULL, 1); IS(waits, 1); IS(taken(), 0); IS(open_fds, 0);
	begin("a ring of a dead connection", ""); s[0] = make(); IS(s[0] != NULL, 1); tly.warp.wedged = true;
	end(s[0]); IS(taken(), 1); IS(standing(0), 1); IS(open_fds, 0);

	begin("no connection", ""); tly.warp.wedged = true;
	for (int i = 0; i < 100; i++) IS(make() == NULL, 1);
	IS(taken(), 0); IS(open_fds, 0);
	puts("ALL OK");
	return 0;
}
