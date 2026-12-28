// Kernel CSPRNG + ChaCha20 core tests (Lazarus W3).
//
// The ChaCha20 block test pins the cipher against the canonical
// zero-key / zero-nonce / zero-counter keystream vector (RFC 8439 /
// DJB), so the primitive is proven correct independent of any RNG
// state-machine behavior. The kern_random tests exercise the
// forward-secure CSPRNG layered on top (kernel/random.c): non-zero
// output, fresh bytes per read, and the rekey-on-buffer-drain path for
// reads larger than the internal keystream buffer.

#include "test.h"

#include "../../arch/arm64/rng200.h"

#include <thylacine/types.h>
#include <thylacine/chacha20.h>
#include <thylacine/random.h>
#include <thylacine/virtio.h>

static bool bytes_eq(const u8 *a, const u8 *b, u32 n) {
    for (u32 i = 0; i < n; i++) if (a[i] != b[i]) return false;
    return true;
}

// ChaCha20 keystream for an all-zero 256-bit key, all-zero 64-bit nonce,
// block counter 0 -- the canonical first-block test vector.
static const u8 chacha_zero_vector[64] = {
    0x76, 0xb8, 0xe0, 0xad, 0xa0, 0xf1, 0x3d, 0x90,
    0x40, 0x5d, 0x6a, 0xe5, 0x53, 0x86, 0xbd, 0x28,
    0xbd, 0xd2, 0x19, 0xb8, 0xa0, 0x8d, 0xed, 0x1a,
    0xa8, 0x36, 0xef, 0xcc, 0x8b, 0x77, 0x0d, 0xc7,
    0xda, 0x41, 0x59, 0x7c, 0x51, 0x57, 0x48, 0x8d,
    0x77, 0x24, 0xe0, 0x3f, 0xb8, 0xd8, 0x4a, 0x37,
    0x6a, 0x43, 0xb8, 0xf4, 0x15, 0x18, 0xa1, 0x1c,
    0xc3, 0x87, 0xb6, 0x69, 0xb2, 0xee, 0x65, 0x86,
};

void test_chacha20_block_vector(void) {
    u8 zero_key[CHACHA_KEYSZ] = {0};
    u8 zero_iv[CHACHA_IVSZ]   = {0};
    struct chacha_ctx x;
    chacha_keysetup(&x, zero_key);
    chacha_ivsetup(&x, zero_iv);

    u8 out[64];
    chacha_keystream(&x, out, sizeof(out));

    TEST_ASSERT(bytes_eq(out, chacha_zero_vector, sizeof(out)),
                "ChaCha20 zero-key/nonce/counter keystream matches the canonical vector");
}

void test_chacha20_keystream_continuity(void) {
    u8 zero_key[CHACHA_KEYSZ] = {0};
    u8 zero_iv[CHACHA_IVSZ]   = {0};
    struct chacha_ctx x;
    chacha_keysetup(&x, zero_key);
    chacha_ivsetup(&x, zero_iv);

    // 128 bytes = two blocks from one context; the counter advances.
    u8 out[128];
    chacha_keystream(&x, out, sizeof(out));

    TEST_ASSERT(bytes_eq(out, chacha_zero_vector, 64),
                "first 64 bytes of a 128-byte keystream match block 0");
    TEST_ASSERT(!bytes_eq(out, out + 64, 64),
                "block 1 differs from block 0 (counter advanced)");
}

void test_kern_random_two_reads_differ(void) {
    if (!test_strong_entropy()) return;
    u8 a[32] = {0};
    u8 b[32] = {0};
    TEST_EXPECT_EQ(kern_random_bytes(a, (long)sizeof(a)), (long)sizeof(a),
                   "first 32-byte read fills");
    TEST_EXPECT_EQ(kern_random_bytes(b, (long)sizeof(b)), (long)sizeof(b),
                   "second 32-byte read fills");
    TEST_ASSERT(!bytes_eq(a, b, sizeof(a)),
                "two consecutive CSPRNG reads differ (stream advances)");
}

// A read larger than the internal keystream buffer (RNG_BUFSZ = 1024)
// exercises the rekey-on-drain refill path across buffer boundaries.
static u8 g_big_read[2048];

void test_kern_random_large_read_nonzero(void) {
    if (!test_strong_entropy()) return;
    long n = (long)sizeof(g_big_read);
    TEST_EXPECT_EQ(kern_random_bytes(g_big_read, n), n,
                   "2048-byte read fills (crosses internal buffer boundary)");
    bool any_nonzero = false;
    for (long i = 0; i < n; i++) if (g_big_read[i] != 0) { any_nonzero = true; break; }
    TEST_ASSERT(any_nonzero, "large CSPRNG read is not all-zero");
}

// The kernel virtio-rng driver: a full bring-up -> pull -> teardown on
// QEMU's attached virtio-rng device. Boot already did one pull (main.c
// after virtio_init); this re-exercises the device cycle the threshold
// reseed depends on, and confirms the pool still serves afterward. With
// the all-zero guard in random_virtio_pull, `got > 0` also asserts the
// pulled bytes are non-degenerate (a stale/coherency-miss read returns 0).
void test_kern_random_virtio_reseed(void) {
    if (!test_virtio_device(VIRTIO_DEVICE_ID_RNG, "thylacine.virtio-rng")) return;
    size_t got = random_seed_from_devices().virtio;
    TEST_ASSERT(got > 0, "virtio-rng pull returns non-zero entropy");
    TEST_ASSERT(kern_random_virtio_contributed(),
                "a virtio-rng pull has contributed to the pool");

    u8 buf[32] = {0};
    TEST_EXPECT_EQ(kern_random_bytes(buf, (long)sizeof(buf)), (long)sizeof(buf),
                   "CSPRNG serves after a virtio reseed");
}

// The BCM2711's generator, as a reseed and by itself: every pull is another one, and what is
// asked for is there within the short wait of a running system.
void test_kern_random_rng200_reseed(void) {
    if (!test_requires(rng200_present(), "thylacine.rng200", 0, false, "the device tree names no generator that is on")) return;
    TEST_ASSERT(random_seed_from_devices().rng200 > 0, "the generator gave nothing for a reseed");
    u32 a[8] = {0}, b[8] = {0};
    TEST_ASSERT(kern_random_rng200_words(a, 8) && kern_random_rng200_words(b, 8), "the generator gave nothing within a reseed's wait");
    TEST_ASSERT(!bytes_eq((const u8 *)a, (const u8 *)b, sizeof(a)), "two pulls gave the same words");
}

// A reseed that gets nothing strong is said once, and again only after one that did.
static u32 lines_of_a_reseed(bool off) {
    u8 b[8];
    const u32 before = kern_random_reseed_lines();
    kern_random_strong_off(off);
    kern_random_reseed_due();
    const bool served = kern_random_bytes(b, (long)sizeof(b)) == (long)sizeof(b);
    kern_random_strong_off(false);
    return served ? kern_random_reseed_lines() - before : 99u;
}

void test_kern_random_failed_reseed_is_said(void) {
    if (!test_strong_entropy()) return;
    const u32 well = lines_of_a_reseed(false), first = lines_of_a_reseed(true), second = lines_of_a_reseed(true);
    const u32 again = lines_of_a_reseed(false), later = lines_of_a_reseed(true), after = lines_of_a_reseed(false);
    TEST_EXPECT_EQ(well, 0u, "a reseed that got what it asked for is said to have failed");
    TEST_EXPECT_EQ(first, 1u, "a reseed that got nothing is not said");
    TEST_EXPECT_EQ(second, 0u, "the second one in a row is said again");
    TEST_EXPECT_EQ(again + after, 0u, "a good one after it is said");
    TEST_EXPECT_EQ(later, 1u, "one that failed after a good one is not said");
}

// #188: the virtio-rng poll budget is WALL-CLOCK (CNTPCT ticks), not a
// fixed iteration count -- a CPU-speed-dependent count could expire before
// the device's async completion landed under HVF host contention. This pins
// the wall-clock conversion + the load-bearing freq==0 fallback.
void test_kern_random_virtio_deadline_ticks(void) {
    // CNTFRQ unprogrammed (0) -> 0: the poll then has no deadline and the
    // unconditional RNG_VIRTIO_POLL_MAX backstop bounds it. (The live kernel
    // never hits this -- timer_init extincts on CNTFRQ==0 -- but the helper
    // must still return 0 so a hypothetical pre-timer_init caller stays bounded.)
    TEST_EXPECT_EQ((long)kern_random_virtio_deadline_ticks(0), 0L,
                   "freq==0 -> 0 (no deadline; iteration backstop bounds it)");

    // A present counter -> a non-zero deadline that scales linearly with the
    // frequency (the wall-clock span is frequency-independent: 2x the ticks
    // at 2x the frequency is the same real time). Freqs are multiples of
    // 1000 so the `freq/1000` integer division is exact.
    u64 d1 = kern_random_virtio_deadline_ticks(1000000ull);   // 1 MHz
    u64 d2 = kern_random_virtio_deadline_ticks(2000000ull);   // 2 MHz
    TEST_ASSERT(d1 > 0, "present counter -> non-zero wall-clock deadline");
    TEST_EXPECT_EQ((long)d2, (long)(2 * d1), "deadline scales with CNTFRQ");
}
