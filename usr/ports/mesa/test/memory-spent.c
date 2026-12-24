// Mesa's answer to an export that a stall used up, over a recorded virtqueue and ring
// (memory-spent.py cuts the driver's own functions into spent.inc).
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int VkResult;
typedef uint64_t VkDeviceSize;
typedef struct { int x; } VkMemoryAllocateInfo;
typedef struct { int propertyFlags; } VkMemoryType;
typedef struct vn_device *VkDevice;
typedef struct vn_device_memory *VkDeviceMemory;
typedef void VkAllocationCallbacks;
enum { VK_SUCCESS = 0, VK_ERROR_OUT_OF_DEVICE_MEMORY = -2, VK_ERROR_DEVICE_LOST = -4, VK_ERROR_FORMAT_NOT_SUPPORTED = -11, VK_OBJECT_TYPE_DEVICE_MEMORY = 8 };
#define VKAPI_ATTR
#define VKAPI_CALL
#define VN_THYLACINE_MEMORY_SPENT ((VkResult)-0x54484c57)
#define VN_THYLACINE_MEMORY_SPENT_BOUND_NS 35ll
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#include <stddef.h>

struct vn_renderer_bo { int x; };
struct vk_device_memory { VkDeviceSize size; int memory_type_index, export_handle_types; int base; };
struct vn_physical_device { struct { VkMemoryType memoryTypes[1]; } memory_properties; };
struct vn_device { int primary_ring; void *renderer; struct vn_physical_device *physical_device; struct { int vk; } base; };
struct vn_device_memory { struct { struct vk_device_memory vk; uint64_t id; } base; struct vn_renderer_bo *base_bo;
	bool bo_roundtrip_seqno_valid; uint64_t bo_roundtrip_seqno; bool bo_roundtrip_lost; };
struct wsi_swapchain { VkDevice device; };
struct wsi_image_info { struct { int format; struct { uint32_t width, height; } extent; } create; uint32_t linear_stride; };
struct wsi_image { VkDeviceMemory memory; uint32_t row_pitches[1]; struct { VkDeviceMemory memory; } blit; };
struct vn_thylacine_wsi_image { struct wsi_image base; uint32_t img_handle; bool registered; };

// What the host gets, in the order of each of its two queues.
enum op { ALLOC, FREE, WAIT, CREATE, SIGNAL };
static struct { enum op op; uint64_t arg; } ring[64], vq[64];
static int nring, nvq, spent, clock_ns, step_ns;
static bool vq_dead;
static uint64_t next_id, next_seqno;
static struct vn_renderer_bo a_bo;

static void put(int *n, void *q, enum op op, uint64_t arg)
{
	if (*n == 64) { puts("FAIL it goes on without an end"); exit(1); }
	typeof(ring[0]) *e = (typeof(ring[0]) *)q + (*n)++; e->op = op; e->arg = arg;
}
static long long os_time_get_nano(void) { return clock_ns; }
static uint64_t vn_get_next_obj_id(void) { return ++next_id; }
static void vn_object_set_id(struct vn_device_memory *m, uint64_t id, int type) { (void)type; m->base.id = id; }
static VkDevice vn_device_to_handle(struct vn_device *d) { return d; }
static struct vn_device *vn_device_from_handle(VkDevice d) { return d; }
static VkDeviceMemory vn_device_memory_to_handle(struct vn_device_memory *m) { return m; }
static struct vn_device_memory *vn_device_memory_from_handle(VkDeviceMemory m) { return m; }
static VkResult vn_device_memory_alloc_simple(struct vn_device *d, struct vn_device_memory *m, const VkMemoryAllocateInfo *i) { (void)d; (void)i; put(&nring, ring, ALLOC, m->base.id); return VK_SUCCESS; }
static VkResult vn_device_memory_wait_alloc(struct vn_device *d, struct vn_device_memory *m) { (void)d; (void)m; return VK_SUCCESS; }
static void vn_async_vkFreeMemory(int r, VkDevice d, VkDeviceMemory m, void *a) { (void)r; (void)d; (void)a; put(&nring, ring, FREE, m->base.id); }
static VkResult vn_ring_submit_roundtrip(int r, uint64_t *s) { (void)r; *s = ++next_seqno; if (vq_dead) return VK_ERROR_DEVICE_LOST; put(&nvq, vq, SIGNAL, *s); return VK_SUCCESS; }
static void vn_ring_wait_roundtrip(int r, uint64_t s) { (void)r; put(&nring, ring, WAIT, s); }
static VkResult create(uint64_t id) { put(&nvq, vq, CREATE, id); clock_ns += step_ns; return spent-- > 0 ? VN_THYLACINE_MEMORY_SPENT : VK_SUCCESS; }
static VkResult vn_renderer_bo_create_from_device_memory(void *r, VkDeviceSize s, uint64_t id, int f, int h, struct vn_renderer_bo **bo) { (void)r; (void)s; (void)f; (void)h; VkResult v = create(id); if (!v) *bo = &a_bo; return v; }
static VkResult vn_renderer_thylacine_img_new(void *r, uint64_t id, uint32_t w, uint32_t h, uint32_t f, uint32_t s, uint32_t *out) { (void)r; (void)w; (void)h; (void)f; (void)s; *out = 1; return create(id); }
static void vn_renderer_bo_unref(void *r, struct vn_renderer_bo *b) { (void)r; (void)b; }
static uint32_t vn_thylacine_virtio_format(int f) { return (uint32_t)f; }
static VkResult wsi_finish_create_blit_context(const struct wsi_swapchain *c, const struct wsi_image_info *i, struct wsi_image *m) { (void)c; (void)i; (void)m; return VK_SUCCESS; }
static void vn_device_memory_emit_report(struct vn_device *d, struct vn_device_memory *m, bool a, VkResult r) { (void)d; (void)m; (void)a; (void)r; }
static void vn_device_memory_bo_fini(struct vn_device *d, struct vn_device_memory *m) { (void)d; (void)m; }
static void vk_device_memory_destroy(int *d, const void *a, struct vk_device_memory *m) { (void)d; (void)a; (void)m; }
#define __thylacine__ 1
#include "spent.inc"

static const char *leg;
static void bad(const char *what, long got, long want) { printf("FAIL %s: %s is %ld, not %ld\n", leg, what, got, want); exit(1); }
#define IS(got, want) do { long g_ = (long)(got); if (g_ != (long)(want)) bad(#got, g_, (long)(want)); } while (0)

// The host runs both queues at once. Every order it may take has each create before the free
// of its object: the free stands behind a wait for a signal that is behind the create.
static int frees(void)
{
	int n = 0;
	for (int i = 0; i < nring; i++) {
		if (ring[i].op != FREE) continue;
		n++;
		int made = -1;
		for (int v = 0; v < nvq; v++) if (vq[v].op == CREATE && vq[v].arg == ring[i].arg) made = v;
		if (made < 0) continue;
		bool behind = false;
		for (int w = 0; w < i; w++)
			for (int v = made + 1; ring[w].op == WAIT && v < nvq; v++)
				behind |= vq[v].op == SIGNAL && vq[v].arg == ring[w].arg;
		if (!behind) bad("a free ahead of the create that names it, object", (long)ring[i].arg, 0);
	}
	return n;
}
static int creates_of(uint64_t id) { int n = 0; for (int v = 0; v < nvq; v++) n += vq[v].op == CREATE && vq[v].arg == id; return n; }

static struct vn_physical_device phys;
static struct vn_device dev = { .physical_device = &phys };
static struct vn_device_memory begin(const char *name)
{
	leg = name;
	nring = nvq = spent = clock_ns = step_ns = 0; vq_dead = false; next_id = 1; next_seqno = 0;
	return (struct vn_device_memory){ .base = { .id = 1 } };
}

int main(void)
{
	const VkMemoryAllocateInfo info = { 0 };
	struct vn_device_memory m = begin("no stall");
	IS(vn_device_memory_alloc_export(&dev, &m, &info), VK_SUCCESS); IS(frees(), 0); IS(m.base.id, 1);
	vn_FreeMemory(&dev, &m, 0); IS(frees(), 1);

	m = begin("two stalls"); spent = 2;
	IS(vn_device_memory_alloc_export(&dev, &m, &info), VK_SUCCESS);
	IS(m.base.id, 3); IS(frees(), 2); IS(creates_of(1) + creates_of(2) + creates_of(3), 3); IS(creates_of(3), 1);
	vn_FreeMemory(&dev, &m, 0); IS(frees(), 3);

	m = begin("stalls without an end"); spent = 1000; step_ns = 10;
	IS(vn_device_memory_alloc_export(&dev, &m, &info), VK_ERROR_OUT_OF_DEVICE_MEMORY);
	IS(clock_ns, 40); IS(frees(), 4);

	m = begin("the device is lost"); spent = 1; vq_dead = true;
	(void)vn_device_memory_alloc_export(&dev, &m, &info);
	for (int i = 0; i < nring; i++) if (ring[i].op == FREE && ring[i].arg == 1) bad("a free with no order", 1, 0);

	struct wsi_swapchain chain = { &dev };
	struct wsi_image_info ii = { .create = { .format = 2, .extent = { 4, 4 } }, .linear_stride = 16 };
	for (int blit = 0; blit < 2; blit++) {
		for (int stalls = 0; stalls < 2; stalls++) {
			m = begin(blit ? "a blit image" : "an image"); spent = stalls;
			struct vn_thylacine_wsi_image t = { .base = { .memory = blit ? 0 : &m, .row_pitches = { 16 }, .blit = { &m } } };
			VkResult v = blit ? vn_thylacine_wsi_finish_create_blit(&chain, &ii, &t.base) : vn_thylacine_wsi_finish_create(&chain, &ii, &t.base);
			IS(v, stalls ? VN_THYLACINE_MEMORY_SPENT : VK_SUCCESS); IS(t.registered, !stalls);
			if (stalls) { vn_FreeMemory(&dev, &m, 0); IS(frees(), 1); }
		}
	}
	puts("ALL OK");
	return 0;
}
