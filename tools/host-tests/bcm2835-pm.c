// arch/arm64/bcm2835_pm.c against a power block that is made up here, for tools/test-bcm2835-pm.py.
//
// A write without the password is ignored. Once it is told what to do at its end, the watchdog
// counts down at 65536 a second and the machine is gone, to start from the partition that is
// named then. Each access takes 100 ns of the clock.
#include <setjmp.h>
#include <stdio.h>
#include <string.h>

#include <thylacine/dtb.h>
#include <thylacine/mmio_handle.h>

#include "bcm2835_pm.h"

#define ACCESS_NS 100u
#define HALT 0x555u

static struct {
    // What the case makes of it.
    bool absent, unplaced, unmapped, clock_stands, dead, top;
    u64 size, at;
    // The device.
    u32 rstc, rsts, wdog;
    bool counts;
    u64 ends_at;
    // What was seen.
    u64 now;
    u32 accesses, other;
    bool gone, no_password;
} d;
static u8 registers[0x114];
static jmp_buf out;
static int bad;

static void pass(void) {
    d.now += ACCESS_NS;
    d.accesses++;
    if (!d.counts || d.dead || d.now < d.ends_at) return;
    d.gone = true;
    longjmp(out, 1);
}

u64 timer_now_ns(void) { return d.clock_stands ? 7 : d.now; }

u32 io_read32(const volatile void *address) {
    const size_t at = (size_t)((const volatile u8 *)address - registers);
    pass();
    const u32 top = d.top ? 0xff000000u : 0;
    switch (at) {
    case 0x1c: return top | d.rstc;
    case 0x20: return top | d.rsts;
    case 0x24: return top | d.wdog;
    }
    d.other++;
    return 0;
}

void io_write32(volatile void *address, u32 value) {
    const size_t at = (size_t)((volatile u8 *)address - registers);
    pass();
    if (value >> 24 != 0x5a) { d.no_password = true; return; }
    value &= 0xffffff;
    switch (at) {
    case 0x1c:
        d.rstc = value;
        d.counts = (value & 0x30) == 0x20;
        d.ends_at = d.now + d.wdog * 1000000000ull / 65536;
        return;
    case 0x20: d.rsts = value; return;
    case 0x24: d.wdog = value & 0xfffff; return;
    }
    d.other++;
}

bool dtb_first_enabled(const char *compat, u32 *node) {
    *node = 77;
    return !d.absent && strcmp(compat, "brcm,bcm2835-pm-wdt") == 0;
}

enum dtb_reg dtb_node_reg(u32 node, u32 idx, u64 *pa, u64 *size) {
    *pa = d.at;
    *size = d.size;
    return node != 77 || idx != 0 || d.unplaced ? DTB_REG_BAD : DTB_REG_OK;
}

volatile void *kobj_mmio_map_kernel(u64 pa, u64 size) { return d.unmapped || pa != d.at || size != d.size ? NULL : registers; }

static void device(void) {
    memset(&d, 0, sizeof(d));
    d.size = 0x114;
    d.at = 0xfe100000u;
    d.rstc = 0x102;
    d.wdog = 0xfffff;
}

static void end(bool reboot) { if (!setjmp(out)) bcm2835_pm_end(reboot); }

static void verdict(const char *name, const char *why) {
    if (!why && d.no_password) why = "a write has no password";
    if (!why && d.other) why = "it touched a register that is not known";
    bad += why != NULL;
    printf("%s %s%s%s\n", why ? "FAIL" : "ok  ", name, why ? ": " : "", why ? why : "");
}

#define CHECK(cond, text) do { if (!why && !(cond)) why = text; } while (0)

int main(void) {
    const char *why;

    // None that can be used. First, for the driver keeps what it found.
    static const char *const none[] = { "none_in_the_tree", "nowhere", "too_short", "at_an_odd_place", "not_mapped" };
    for (u32 i = 0; i < 5; i++) {
        device();
        d.absent = i == 0;
        d.unplaced = i == 1;
        if (i == 2) d.size = 0x24;
        if (i == 3) d.at += 2;
        d.unmapped = i == 4;
        bcm2835_pm_init();
        why = bcm2835_pm_present() ? "it is said to be there" : NULL;
        if (!why) end(false);
        CHECK(d.accesses == 0, "registers were touched");
        verdict(none[i], why);
    }

    device();
    bcm2835_pm_init();
    why = bcm2835_pm_present() ? NULL : "it is not found";
    CHECK(d.accesses == 0, "it was touched before it was needed");
    d.rsts = 0x21040;               // why it started last, and a bit of the partition
    end(false);
    CHECK(d.gone && d.now < 1000000, "the machine is still there");
    CHECK((d.rsts & HALT) == HALT, "it would start again");
    CHECK((d.rsts & ~HALT) == (0x21040 & ~HALT), "other bits are changed");
    CHECK(d.rstc == 0x122, "the watchdog's other bits are changed");
    verdict("off", why);

    // It was started from another partition, or told to halt before.
    static const u32 before[] = { 0, HALT, 0x21055 };
    for (u32 i = 0; i < 3; i++) {
        device();
        d.rsts = before[i];
        d.rstc = 0x132;
        end(true);
        why = d.gone && d.now < 1000000 ? NULL : "the machine is still there";
        CHECK((d.rsts & HALT) == 0, "it would not start as it did");
        CHECK(d.rsts == (before[i] & ~HALT), "other bits are changed");
        CHECK(d.rstc == 0x122, "the watchdog's other bits are changed");
        verdict(i == 0 ? "reboot" : i == 1 ? "reboot_after_a_halt" : "reboot_from_another_partition", why);
    }

    device();
    d.top = true;
    end(true);
    why = d.gone ? NULL : "the machine is still there";
    CHECK(d.rsts == 0 && d.rstc == 0x122, "it wrote what came with the value");
    verdict("a_top_byte_that_is_not_zero", why);

    device();
    d.dead = true;
    end(false);
    why = d.now >= 100000000 && d.now < 101000000 ? NULL : "it does not wait a tenth of a second";
    verdict("nothing_happens", why);

    device();
    d.dead = d.clock_stands = true;
    end(false);
    why = d.accesses < 1u << 25 ? NULL : "it looks too often";
    verdict("nothing_happens_and_no_clock", why);

    printf("%d bad\n", bad);
    return bad != 0;
}
