// arch/arm64/rng200.c against a generator that is made up here, for tools/test-rng200.py.
//
// The device is what the drivers of others say of it: off it makes nothing, on it makes a bit
// a microsecond, holds back what comes before the threshold, keeps up to 16 words, and stops
// for good once it has failed, until both of its resets. Each access takes 100 ns of the clock.
#include <stdio.h>
#include <string.h>

#include <thylacine/dtb.h>
#include <thylacine/mmio_handle.h>

#include "rng200.h"

#define ACCESS_NS 100u
#define DEPTH 16u
#define ON 0x1fffu
#define NEVER (~0ull)
#define WORDS 10u

static struct {
    // What the case makes of it.
    bool absent, unplaced, unmapped, clock_stands, dead_bus, deaf, stuck, stays_failed;
    bool stays_stalled;
    u64 size, at;
    u64 stall_at;                   // the word before which it stops
    u64 fail_with;                  // it fails as this many have been read
    u64 circle;                     // it makes the same words again after as many
    u32 failure;
    // The device.
    u32 ctrl, status, threshold, level, resets;
    u64 bits, since, made, read;
    u32 fifo[DEPTH];
    u32 held;
    // What was seen.
    u64 now;
    u32 writes, starts, given[64], ngiven;
    bool wrong_start, other_register;
} d;
static u8 registers[0x28];
static int bad;

// No word twice in the whole run: the driver keeps one from case to case.
static u64 other_words;
static u32 word(u64 n) { return d.stuck ? 0x5a5a1234u : (u32)((other_words + (d.circle ? n % d.circle : n)) * 0x9e3779b1u); }

static bool running(void) { return (d.ctrl & ON) != 0 && d.resets == 0 && !(d.status & 0x80000020u); }

static void pass(void) {
    d.now += ACCESS_NS;
    if (!running()) { d.since = d.now; return; }
    for (; d.now - d.since >= 32000 && running(); d.since += 32000) {
        d.bits += 32;
        if (d.bits <= d.threshold || d.held == DEPTH || d.made >= d.stall_at) continue;
        d.fifo[d.held++] = word(d.made++);
    }
}

u64 timer_now_ns(void) { return d.clock_stands ? 7 : d.now; }

u32 io_read32(const volatile void *address) {
    const size_t at = (size_t)((const volatile u8 *)address - registers);
    pass();
    if (d.dead_bus) return 0xffffffffu;
    if (d.deaf) return 0;
    switch (at) {
    case 0x00: return d.ctrl;
    case 0x18: return d.status;
    case 0x24: return d.held | d.level << 8;
    case 0x20:
        if (d.held == 0) return 0;
        const u32 w = d.fifo[0];
        memmove(d.fifo, d.fifo + 1, --d.held * sizeof(u32));
        if (++d.read == d.fail_with) d.status |= d.failure;
        if ((d.ctrl & ON) && d.ngiven < 64) d.given[d.ngiven++] = w;     // not those thrown away
        return w;
    default: d.other_register = true; return 0;
    }
}

void io_write32(volatile void *address, u32 value) {
    const size_t at = (size_t)((volatile u8 *)address - registers);
    pass();
    d.writes++;
    switch (at) {
    case 0x00:
        if ((value & ON) && !(d.ctrl & ON)) {
            d.starts++;
            d.bits = 0;
            d.since = d.now;
            d.wrong_start |= value != 0x7fffu || d.threshold != 0x40000u || d.level != 2 || d.resets != 0;
        }
        d.ctrl = value;
        break;
    case 0x04: case 0x08: {
        const u32 bit = at == 0x04 ? 1 : 2;
        d.resets = value & 1 ? d.resets | bit : d.resets & ~bit;
        if (d.resets == 3) {        // its registers go; what waits to be read does not
            d.ctrl = d.threshold = d.level = 0;
            if (!d.stays_failed) { d.status = 0; if (!d.stays_stalled) d.stall_at = NEVER; }
        }
        break;
    }
    case 0x10: d.threshold = value; break;
    case 0x18: if (!d.stays_failed) d.status &= ~value; break;
    case 0x24: d.level = value >> 8; break;
    default: d.other_register = true;
    }
}

bool dtb_first_enabled(const char *compat, u32 *node) {
    *node = 77;
    return !d.absent && strcmp(compat, "brcm,bcm2711-rng200") == 0;
}

enum dtb_reg dtb_node_reg(u32 node, u32 idx, u64 *pa, u64 *size) {
    *pa = d.at;
    *size = d.size;
    return node != 77 || idx != 0 || d.unplaced ? DTB_REG_BAD : DTB_REG_OK;
}

volatile void *kobj_mmio_map_kernel(u64 pa, u64 size) { return d.unmapped || pa != d.at || size != 0x28 ? NULL : registers; }

static void device(void) {
    memset(&d, 0, sizeof(d));
    other_words += 1u << 20;
    d.size = 0x40;
    d.at = 0xfe104000u;
    d.stall_at = NEVER;
}

static void running_already(void) {
    device();
    d.ctrl = 0x6001;
    d.threshold = 1;
    d.bits = 1000;
    d.now = d.since = 10000000000;
}

static void verdict(const char *name, const char *why) {
    bad += why != NULL;
    printf("%s %s%s%s\n", why ? "FAIL" : "ok  ", name, why ? ": " : "", why ? why : "");
}

#define CHECK(cond, text) do { if (!why && !(cond)) why = text; } while (0)

// Reads, and says what of it was wrong.
static const char *pull(bool want, u32 ms, u64 within_ns) {
    u32 out[WORDS + 1];
    memset(out, 0xee, sizeof(out));
    const u64 began = d.now;
    d.ngiven = 0;
    const char *why = NULL;
    const bool got = rng200_read(out, WORDS, ms);
    CHECK(got == want, want ? "nothing came" : "it gave words");
    CHECK(out[WORDS] == 0xeeeeeeeeu, "it wrote past the end");
    CHECK(!got || d.ngiven == WORDS, "it read other than what it gives");
    CHECK(!got || memcmp(out, d.given, sizeof(u32) * WORDS) == 0, "the words are not the generator's");
    for (u32 i = 0; !got && i < WORDS; i++)
        CHECK(out[i] == 0 || out[i] == 0xeeeeeeeeu, "words are left from a pull that failed");
    CHECK(d.now - began <= within_ns, "it took too long");
    CHECK(!d.other_register, "it touched a register that is not known");
    CHECK(!d.wrong_start, "it was not started as the vendor does");
    return why;
}

int main(void) {
    const char *why;
    u32 one[1], ten[WORDS];

    // None that can be used: no access, no words. First, for the driver keeps what it found.
    static const char *const none[] = { "none_in_the_tree", "nowhere", "too_short", "at_an_odd_place", "not_mapped" };
    for (u32 i = 0; i < 5; i++) {
        device();
        d.absent = i == 0;
        d.unplaced = i == 1;
        if (i == 2) d.size = 0x24;
        if (i == 3) d.at += 2;
        d.unmapped = i == 4;
        rng200_init();
        why = rng200_present() ? "it is said to be there" : NULL;
        CHECK(!rng200_read(one, 1, 1000), "it gave a word");
        CHECK(d.writes == 0 && d.now == 0, "registers were touched");
        verdict(none[i], why);
    }

    device();
    rng200_init();
    why = rng200_present() ? NULL : "it is not found";
    CHECK(d.starts == 1 && d.writes == 3, "it is not started at once");
    if (!why) why = pull(true, 1000, 400000000);
    CHECK(d.now >= 262144000, "it did not wait for the warm-up");
    CHECK(d.starts == 1, "it was started twice");
    if (!why) why = pull(true, 10, 1000000);
    verdict("off_at_first", why);

    device();
    rng200_init();
    d.now += 300000000;
    why = pull(true, 10, 1000000);
    verdict("warmed_up_meanwhile", why);

    running_already();
    rng200_init();
    why = pull(true, 10, 1000000);
    CHECK(d.writes == 0, "firmware's generator was written to");
    verdict("running_already", why);

    running_already();
    d.stall_at = 4;
    rng200_init();
    why = pull(false, 1000, 1001000000);
    CHECK(d.now >= 11000000000, "it did not wait as long as it was told");
    CHECK(d.starts == 1, "it was not started anew");
    if (!why) why = pull(true, 1000, 400000000);
    verdict("running_and_stalled", why);

    // As a reseed meets it: it does not wait for the new start, and the next one has it.
    running_already();
    d.stall_at = 4;
    rng200_init();
    why = pull(false, 10, 11000000);
    d.now += 300000000;
    if (!why) why = pull(true, 10, 1000000);
    verdict("stalled_under_way", why);

    // Reseeds that come close together, each with its short wait, while it warms up.
    running_already();
    d.stall_at = 4;
    rng200_init();
    why = pull(false, 10, 11000000);
    bool got = false;
    for (u32 i = 0; !got && i < 10; i++) {
        d.now += 50000000;
        got = rng200_read(one, 1, 10);
    }
    CHECK(got, "it never comes to give a word");
    CHECK(d.starts == 1, "it was started again while it was warming up");
    verdict("asked_while_it_warms_up", why);

    // The new start comes to nothing as well: it is not left at that.
    running_already();
    d.stall_at = 4;
    d.stays_stalled = true;
    rng200_init();
    why = NULL;
    for (u32 i = 0; i < 60; i++) {
        d.now += 50000000;
        CHECK(!rng200_read(ten, WORDS, 10), "it gave words");
    }
    CHECK(d.starts >= 3 && d.starts <= 4, "it is not started about once a second");
    d.stays_stalled = false;
    d.now += 1000000000;
    if (!why) why = pull(false, 10, 11000000);
    if (!why) why = pull(true, 1000, 400000000);
    verdict("stalls_again_and_again", why);

    // A failure is no warming up, however soon it comes.
    running_already();
    d.status = 1u << 5;
    rng200_init();
    why = pull(false, 10, 11000000);
    d.status = 1u << 5;
    if (!why) why = pull(false, 10, 11000000);
    CHECK(d.starts == 2, "it was not started anew at once");
    verdict("fails_while_it_warms_up", why);

    for (u32 i = 0; i < 2; i++) {
        running_already();
        d.status = i ? 1u << 5 : 1u << 31;
        d.fifo[0] = 0xbad;
        d.held = 1;
        rng200_init();
        why = pull(false, 1000, 1000000);
        CHECK(d.held == 0, "what it made before the failure is still there");
        if (!why) why = pull(true, 1000, 400000000);
        verdict(i ? "failed_its_tests" : "locked_out", why);
    }

    // The failure comes with the pull's last word, and with its third.
    for (u32 i = 0; i < 2; i++) {
        running_already();
        d.fail_with = i ? 3 : WORDS;
        d.failure = 1u << 5;
        rng200_init();
        why = pull(false, 10, 11000000);
        CHECK(d.ngiven == d.fail_with, "the failure did not come where this case has it");
        verdict(i ? "fails_under_way" : "fails_behind_the_last_word", why);
    }

    running_already();
    d.status = 1u << 31;
    d.stays_failed = true;
    rng200_init();
    why = pull(false, 1000, 1000000);
    if (!why) why = pull(false, 1000, 1000000);
    if (!why) why = pull(false, 1000, 1000000);
    verdict("stays_failed", why);

    running_already();
    d.stuck = true;
    rng200_init();
    why = pull(false, 1000, 1000000);
    verdict("the_same_word_over_again", why);

    // Words that come again: next to each other, further off in one pull, and in later pulls.
    static const u64 circles[] = { 2, 9, WORDS, WORDS + 1, 57, 1000, 2 * WORDS, 128 * WORDS };
    for (u32 i = 0; i < 8; i++) {
        running_already();
        d.circle = circles[i];
        rng200_init();
        u32 pulls = 0;
        memset(ten, 0, sizeof(ten));
        while (pulls * WORDS <= 3 * circles[i] + WORDS && rng200_read(ten, WORDS, 1000)) pulls++;
        why = d.starts == 1 ? NULL : "it goes on in a circle";
        CHECK(circles[i] >= WORDS || pulls == 0, "a word came twice in one pull");
        CHECK(circles[i] < WORDS || pulls > 0, "good words were refused");
        for (u32 k = 0; k < WORDS; k++) CHECK(ten[k] == 0 || pulls > 0, "words are left from a pull that failed");
        char name[40];
        snprintf(name, sizeof(name), "a_circle_of_%llu", (unsigned long long)circles[i]);
        verdict(name, why);
    }

    // And none that does: nothing is refused.
    running_already();
    rng200_init();
    why = NULL;
    for (u32 i = 0; i < 5000; i++) CHECK(rng200_read(ten, WORDS, 1000), "good words were refused");
    CHECK(d.starts == 0 && d.writes == 0, "it was started anew");
    verdict("five_thousand_good_ones", why);

    running_already();
    d.dead_bus = true;
    rng200_init();
    why = pull(false, 1000, 1000000);
    verdict("all_ones", why);

    device();
    d.deaf = true;
    rng200_init();
    why = pull(false, 1000, 1001000000);
    verdict("all_zeros", why);

    // The clock stands, so nothing but the count of rounds ends it.
    running_already();
    d.stall_at = 0;
    d.clock_stands = true;
    rng200_init();
    why = pull(false, 1000, NEVER);
    verdict("the_clock_stands", why);

    printf("%d bad\n", bad);
    return bad != 0;
}
