// The BCM2711's random number generator. See rng200.h.
//
// It is in no public manual. The registers and the way to start it are what the vendor's
// Linux, OpenBSD, NetBSD and U-Boot agree on; docs/BOARD-MEMORY-DESIGN.md section 15 has them.

#include "rng200.h"

#include "mmio.h"
#include "timer.h"

#include <thylacine/dtb.h>
#include <thylacine/mmio_handle.h>

#define RNG_CTRL             0x00u
#define RNG_CTRL_ON          0x1fffu           // drivers differ in the bit; all 13 are the vendor's
#define RNG_CTRL_1MHZ        (3u << 13)        // the divider of its sample clock
#define RNG_SOFT_RESET       0x04u
#define RBG_SOFT_RESET       0x08u
#define RNG_BITS_THRESHOLD   0x10u             // it hands nothing out before that many bits
#define RNG_INT_STATUS       0x18u             // a 1 clears
#define RNG_STATUS_FAILED    ((1u << 31) | (1u << 5))   // locked out; failed its NIST tests
#define RNG_STATUS_STARTED   (1u << 17)
#define RNG_STATUS_BITS      (1u << 0)
#define RNG_FIFO_DATA        0x20u
#define RNG_FIFO_COUNT       0x24u             // words there; from bit 8 on, how many interrupt
#define RNG_FIFO_WORDS       0xffu
#define RNG_SPAN             (RNG_FIFO_COUNT + 4u)

#define RNG_WARM_UP_BITS     0x40000u          // the first ones are less random
#define RNG_WARM_UP_NS       1000000000ull     // they take 262 ms, at a clock that nobody promises

// The end of a wait whose clock stands still. Each round reads a register, so the clock's
// end comes long before it.
#define RNG_ROUNDS_MAX       (1u << 26)

static volatile u8 *g_rng;
static u64 g_started;                          // when we last did it, by timer_now_ns

// The first words of earlier pulls, a tenth of a seed each: one of the last pull, and one each
// that is taken anew at every 2nd, 4th, 8th ... of them. A generator that goes in a circle of
// up to 2^(RNG_MARKS - 1) pulls comes by one of them again before it has gone round three times.
#define RNG_MARKS            8u
static u32 g_marks[RNG_MARKS];
static u32 g_pulls;                            // good ones

static u32 rng_words(void) { return io_read32(g_rng + RNG_FIFO_COUNT) & RNG_FIFO_WORDS; }

static bool rng_failed(void) { return (io_read32(g_rng + RNG_INT_STATUS) & RNG_STATUS_FAILED) != 0; }

static void rng_start(void) {
    io_write32(g_rng + RNG_BITS_THRESHOLD, RNG_WARM_UP_BITS);
    io_write32(g_rng + RNG_FIFO_COUNT, 2u << 8);
    io_write32(g_rng + RNG_CTRL, RNG_CTRL_1MHZ | RNG_CTRL_ON);
    g_started = timer_now_ns();
}

static void rng_restart(void) {
    io_write32(g_rng + RNG_CTRL, io_read32(g_rng + RNG_CTRL) & ~RNG_CTRL_ON);
    io_write32(g_rng + RNG_INT_STATUS, RNG_STATUS_FAILED | RNG_STATUS_STARTED | RNG_STATUS_BITS);
    io_write32(g_rng + RBG_SOFT_RESET, 1u);
    io_write32(g_rng + RNG_SOFT_RESET, 1u);
    io_write32(g_rng + RNG_SOFT_RESET, 0u);
    io_write32(g_rng + RBG_SOFT_RESET, 0u);
    // What it made before the failure is not to be had afterwards.
    for (u32 i = 0; i < RNG_FIFO_WORDS && rng_words() != 0; i++) (void)io_read32(g_rng + RNG_FIFO_DATA);
    rng_start();
}

void rng200_init(void) {
    u32 node;
    u64 pa, size;
    if (!dtb_first_enabled(RNG200_COMPAT, &node)) return;
    if (dtb_node_reg(node, 0, &pa, &size) != DTB_REG_OK || size < RNG_SPAN || (pa & 3u) != 0) return;
    g_rng = kobj_mmio_map_kernel(pa, RNG_SPAN);
    if (g_rng && (io_read32(g_rng + RNG_CTRL) & RNG_CTRL_ON) == 0) rng_start();
}

bool rng200_present(void) { return g_rng != NULL; }

// Whether the last of these `n` words was there before, in this pull or as one kept of an
// earlier one. In words that are random that happens to one pull of ten in 34 million.
static bool rng_repeats(const u32 *out, u32 n) {
    const u32 word = out[n - 1];
    for (u32 k = 0; k < RNG_MARKS && g_pulls >> k != 0; k++) if (g_marks[k] == word) return true;
    for (u32 i = 0; i + 1 < n; i++) if (out[i] == word) return true;
    return false;
}

bool rng200_read(u32 *out, u32 words, u32 wait_ms) {
    if (!g_rng) return false;
    const u64 start = timer_now_ns(), wait = (u64)wait_ms * 1000000u;
    bool good = true, late = false;
    u32 n = 0;
    for (u32 round = 0; good && n < words; round++) {
        if (rng_failed()) {
            good = false;
        } else if (rng_words() != 0) {
            out[n++] = io_read32(g_rng + RNG_FIFO_DATA);
            good = !rng_repeats(out, n);
        } else {
            late = round >= RNG_ROUNDS_MAX || timer_now_ns() - start >= wait;
            good = !late;
        }
    }
    // The last words count only if it was still well after them.
    if (good && !rng_failed()) {
        g_pulls++;
        for (u32 k = 0; k < RNG_MARKS && g_pulls % (1u << k) == 0; k++) g_marks[k] = out[0];
        return true;
    }
    volatile u32 *const gone = out;         // volatile, or the compiler may leave it out
    for (u32 i = 0; i < n; i++) gone[i] = 0;
    // One that is only slow, and was started a moment ago, is warming up: whoever starts it
    // at every short wait never gets a word.
    if (!late || rng_failed() || timer_now_ns() - g_started >= RNG_WARM_UP_NS) rng_restart();
    return false;
}
