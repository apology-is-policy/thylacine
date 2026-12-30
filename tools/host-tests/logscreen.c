// lib/logscreen.c and lib/logfont.c, for tools/test-logscreen.py. A line for each part, "ok" or "FAIL".
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <thylacine/logscreen.h>

#define SEC 1000000000ull
static int g_bad;
static char g_why[300];
#define WANT(c, ...) do { if (!(c) && !g_why[0]) snprintf(g_why, sizeof(g_why), __VA_ARGS__); } while (0)
static void part(const char *name) {
    printf("%s %s%s%s\n", g_why[0] ? "FAIL" : "ok  ", name, g_why[0] ? ": " : "", g_why);
    g_bad |= g_why[0] != 0;
    g_why[0] = 0;
}
static u64 g_seed = 1;
static u32 rnd(u32 n) { g_seed = g_seed * 6364136223846793005ull + 1442695040888963407ull; return (u32)(g_seed >> 33) % n; }

// ---- the ring, under writers that take their places and fill them when they like

static char truth(u64 at) { return (char)(at * 0x9e3779b97f4a7c15ull >> 53); }
static u32 g_ring[LOGRING_PLACES];

static void ring(u64 begin, u32 rounds, u32 most, bool stopping) {
    static u64 given_at[1u << 16];          // when a byte's number was given out, by its low bits
    struct { u64 at, end; u32 stands; } w[6] = { { 0 } };
    struct logring_reader r = { .next = begin };
    u64 written = begin, now = 5 * SEC, seen = begin;
    u32 bytes = 0, lost_ones = 0;
    memset(g_ring, 0, sizeof(g_ring));
    for (u32 k = 0; k < rounds; k++) {
        now += rnd(20) * 1000000ull;
        const u32 i = rnd(6);
        if (w[i].at == w[i].end) {
            const u32 n = 1 + rnd(most);
            for (u32 j = 0; j < n; j++) given_at[(written + j) & 0xffffu] = now;
            w[i].at = written; w[i].end = written += n;
            w[i].stands = stopping && rnd(12) == 0 ? 1 + rnd(400) : 0;
        } else if (w[i].stands) {
            w[i].stands--;
        } else {
            for (u32 n = 1 + rnd(most); n && w[i].at < w[i].end; n--, w[i].at++) logring_put(g_ring, w[i].at, truth(w[i].at));
        }
        if (rnd(8)) continue;
        // One pass. `written` is looked at once, and what comes meanwhile is not in it.
        const u64 look = written;
        for (u32 steps = 0; ; steps++) {
            WANT(steps <= LOGRING_PLACES + 1u, "a pass of %u steps", steps);
            if (g_why[0]) return;
            if (rnd(50) == 0) { const u64 at = written++; given_at[at & 0xffffu] = now; if (rnd(2)) logring_put(g_ring, at, truth(at)); }
            char c = 0; u64 lost = 0; const u64 at = r.next;
            const u32 lap = g_ring[at % LOGRING_PLACES] >> 8, mine = (u32)(at / LOGRING_PLACES + 1u);
            const enum logring_step is = logring_next(&r, g_ring, look, now, false, &c, &lost);
            if (is == LOGRING_ALL) { WANT(at == (look < LOGRING_END ? look : LOGRING_END) || at > look, "all, at %" PRIu64 " of %" PRIu64, at, look); break; }
            if (is == LOGRING_WAIT) {
                WANT(lap < mine && r.next == at, "it waits for a byte that is there");
                WANT(now - given_at[at & 0xffffu] < 3 * SEC, "it waits %" PRIu64 " ms", (now - given_at[at & 0xffffu]) / 1000000);
                break;
            }
            WANT(at == seen && r.next > at && r.next <= look && r.next <= LOGRING_END, "from %" PRIu64 " to %" PRIu64, at, r.next);
            if (is == LOGRING_BYTE) {
                WANT(r.next == at + 1 && c == truth(at), "byte %" PRIu64 " is another one", at);
                bytes++;
            } else {
                WANT(lost == r.next - at, "%" PRIu64 " lost, not %" PRIu64, lost, r.next - at);
                if (look - at > LOGRING_PLACES) WANT(r.next == look - LOGRING_PLACES, "further back than the ring, or too far on");
                else WANT(lost == 1 && (lap > mine || (lap < mine && now - given_at[at & 0xffffu] >= SEC)), "byte %" PRIu64 " is given up: lap %u for %u, %" PRIu64 " ms", at, lap, mine, (now - given_at[at & 0xffffu]) / 1000000);
                lost_ones++;
            }
            seen = r.next;
        }
    }
    WANT(bytes > rounds / 8u && (!stopping || lost_ones), "nothing was tried: %u bytes, %u lost", bytes, lost_ones);
}

static void ring_by_hand(void) {
    struct logring_reader r = { 0 };
    char c = 0; u64 lost = 0;
    memset(g_ring, 0, sizeof(g_ring));
    WANT(logring_next(&r, g_ring, 0, 0, false, &c, &lost) == LOGRING_ALL, "nothing is something");
    logring_put(g_ring, 1, 'b'); logring_put(g_ring, 3, 'd');
    WANT(logring_next(&r, g_ring, 5, 100, false, &c, &lost) == LOGRING_WAIT, "0 is there");
    WANT(logring_next(&r, g_ring, 5, 100 + SEC - 1, false, &c, &lost) == LOGRING_WAIT, "less than a second");
    WANT(logring_next(&r, g_ring, 9, 100 + SEC, false, &c, &lost) == LOGRING_LOST && lost == 1, "after a second");
    WANT(logring_next(&r, g_ring, 9, 100 + SEC, false, &c, &lost) == LOGRING_BYTE && c == 'b', "b");
    WANT(logring_next(&r, g_ring, 9, 100 + SEC, false, &c, &lost) == LOGRING_LOST, "2 is as late as 0");
    WANT(logring_next(&r, g_ring, 9, 100 + SEC, false, &c, &lost) == LOGRING_BYTE && c == 'd', "d");
    WANT(logring_next(&r, g_ring, 9, 100 + SEC, false, &c, &lost) == LOGRING_LOST, "4 is as late as 0");
    WANT(logring_next(&r, g_ring, 9, 100 + SEC, false, &c, &lost) == LOGRING_WAIT, "5 was given out later and has its own second");
    WANT(logring_next(&r, g_ring, 9, 0, true, &c, &lost) == LOGRING_LOST, "in a hurry nobody is waited for");
    WANT(logring_next(&r, g_ring, 3, 0, true, &c, &lost) == LOGRING_ALL && r.next == 6, "an older look goes back");
    // The last byte with a number, and the first without.
    struct logring_reader e = { .next = LOGRING_END - 2 };
    logring_put(g_ring, LOGRING_END - 2, 'y'); logring_put(g_ring, LOGRING_END - 1, 'z');
    const u32 first = g_ring[0];
    logring_put(g_ring, LOGRING_END, '!'); logring_put(g_ring, LOGRING_END + LOGRING_PLACES, '!');
    WANT(g_ring[0] == first, "written past the last number");
    WANT(logring_next(&e, g_ring, LOGRING_END + 5, 0, false, &c, &lost) == LOGRING_BYTE && c == 'y', "y");
    WANT(logring_next(&e, g_ring, LOGRING_END + 5, 0, false, &c, &lost) == LOGRING_BYTE && c == 'z', "z");
    WANT(logring_next(&e, g_ring, LOGRING_END + 5, 0, true, &c, &lost) == LOGRING_ALL, "past the last number");
    WANT(logring_next(&e, g_ring, LOGRING_END + 5 * LOGRING_PLACES, 0, true, &c, &lost) == LOGRING_ALL, "laps past the last number");
}

// ---- the text

static void texts(void) {
    static const struct { const char *in, *out; } t[] = {
        { "abc ~", "abc ~" }, { "a\nb\r\tc\bd", "aNbRTcBd" }, { "\x01\x7f\x05", "###" },
        { "\x1b[31mred\x1b[0m.", "red." }, { "\x1b[1;2;3Hx", "x" }, { "\x1b(Bx", "x" }, { "\x1b" "cx", "Cx" }, { "\x1b[?25lx", "x" },
        { "\x1b]0;title\x07x", "x" }, { "\x1b]0;title\x1b\\x", "x" }, { "\x1bPq\x1b\x1b\\x", "x" }, { "\x1b]a\x1b" "bc\x07x", "c#x" },
        { "\x1b[31\nx", "Nx" }, { "\x1b]never\nx", "Nx" }, { "\x1b\nx", "Nx" }, { "\x1b[3\x1b[1mx", "x" },
        { "\xc3\xa9x", "#x" }, { "\xe2\x82\xacx", "#x" }, { "\xf0\x9f\x98\x80x", "#x" }, { "\xe2x\x82", "#x#" }, { "\x82x", "#x" }, { "\xc3\xc3\xa9", "##" }, { "\xc3\xa9\xa9", "##" }, { "\xe2\x82\xac\xac", "##" },
        { "\xe2\x1b[m\x82", "##" }, { "\x9b" "31mx", "#31mx" },
        // What takes all of the screen away, and what only looks like it.
        { "a\x1b[H\x1b[2J\x1b[3Jb", "aCCb" }, { "\x1b[02Jx", "Cx" }, { "\x1b[Jx", "x" }, { "\x1b[0Jx", "x" }, { "\x1b[1Jx", "x" }, { "\x1b[4Jx", "x" },
        { "\x1b[2Kx", "x" }, { "\x1b[?2Jx", "x" }, { "\x1b[2;3Jx", "x" }, { "\x1b[22Jx", "x" }, { "\x1b[258Jx", "x" }, { "\x1b[2582Jx", "x" }, { "\x1b[2 Jx", "x" },
        { "\x1b[9\x1b[2Jx", "Cx" }, { "\x1b\x1b[2Jx", "Cx" }, { "\x1b(cx", "x" }, { "\x1b(\x1b" "cx", "Cx" }, { "\x1b[9\x1b" "cx", "Cx" }, { "\x1b[2\nJ", "NJ" }, { "\x1b]\x1b[2J\x07x", "C#x" },
        { "\x1b]7;a\x1b[H\x1b[2Jb", "Cb" }, { "\x1bPa\x1b" "cb", "Cb" }, { "\x1b]a\x1b\\\x1b[2Jb", "Cb" }, { "\xe2\x1b[2J\x82", "#C#" },
    };
    for (u32 i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        struct logtext s = { 0 };
        char out[64]; u32 n = 0;
        for (const char *p = t[i].in; *p; p++) {
            const u8 is = logtext_take(&s, *p);
            if (is) out[n++] = is == 0x7f ? '#' : is < 0x20 ? "?NRTBC"[is] : (char)is;
        }
        out[n] = 0;
        WANT(!strcmp(out, t[i].out), "text %u gives \"%s\", not \"%s\"", i, out, t[i].out);
    }
    // A sequence with no end hides 256 bytes and no more.
    struct logtext s = { 0 };
    u32 hidden = 0;
    logtext_take(&s, 0x1b); logtext_take(&s, ']');
    while (hidden < 1000 && !logtext_take(&s, 'x')) hidden++;
    WANT(hidden == 255, "%u bytes are hidden", hidden);
    // One that comes behind a long one has all of its own.
    s = (struct logtext){ 0 };
    logtext_take(&s, 0x1b); logtext_take(&s, ']');
    for (u32 i = 0; i < 254; i++) logtext_take(&s, 'x');
    u8 is = 0;
    for (const char *p = "\x1b[2J"; *p; p++) is = logtext_take(&s, *p);
    WANT(is == LOGTEXT_CLEAR, "an erasure behind a long string is %u", is);
}

// ---- the picture

#define W 1280u
#define H 720u
#define PITCH (W * 2u + 64u)
#define EDGE 4096u
static u32 g_all[(EDGE * 2u + PITCH * H) / 4u];
static const struct logpicture PIC = { g_all + EDGE / 4u, PITCH };

static u16 pixel(u32 x, u32 y) { const u32 v = PIC.px[y * (PITCH / 4u) + x / 2u]; return (u16)(x % 2u ? v >> 16 : v); }
// The colours by another way: what each part is, rounded down.
static u16 colour(u32 k, const u32 g[3], const u32 i[3]) {
    u32 v[3]; static const u32 max[3] = { 31, 63, 31 };
    for (int c = 0; c < 3; c++) v[c] = (u32)((double)max[c] * ((double)g[c] * (15 - k) + (double)i[c] * k) / (15.0 * 255.0) + 1e-9);
    return (u16)(v[0] << 11 | v[1] << 5 | v[2]);
}
static const u32 PAINT[3][2][3] = { { { 0, 0, 0 }, { 216, 216, 216 } }, { { 40, 64, 96 }, { 255, 255, 255 } }, { { 120, 0, 0 }, { 255, 255, 255 } } };

static void picture_is(char want[45][161], const char *when) {
    for (u32 y = 0; y < H; y++) {
        const u32 line = y / 16u, paint = line == 0 ? 1u : line >= 33u && want[line][160] ? 2u : 0u;
        for (u32 x = 0; x < W; x++) {
            const u8 c = (u8)want[line][x / 8u];
            const u32 k = logfont[c - 0x20u][y % 16u] >> (28u - 4u * (x % 8u)) & 15u;
            const u16 p = colour(k, PAINT[paint][0], PAINT[paint][1]);
            if (pixel(x, y) != p) { WANT(0, "%s: line %u, column %u is not '%c' (pixel %u,%u is %04x, not %04x)", when, line, x / 8u, c, x, y, pixel(x, y), p); return; }
        }
        for (u32 x = W * 2u / 4u; x < PITCH / 4u; x++) if (PIC.px[y * (PITCH / 4u) + x] != 0x5a5a5a5au) { WANT(0, "%s: painted beside line %u", when, y); return; }
    }
    for (u32 i = 0; i < EDGE / 4u; i++) if (g_all[i] != 0x5a5a5a5au || g_all[EDGE / 4u + PITCH * H / 4u + i] != 0x5a5a5a5au) { WANT(0, "%s: painted outside", when); return; }
}

static char g_want[45][161];
static u32 g_row, g_col;
static const char LABEL[] = " Thylacine: a copy of the console. Nothing here may ask you for a password.";
static void blank(void) {
    memset(g_want, ' ', sizeof(g_want));
    for (u32 y = 0; y < 45; y++) g_want[y][160] = 0;
    memcpy(g_want[0], LABEL, sizeof(LABEL) - 1);
    g_row = g_col = 0;
}
// A terminal as simple as it can be, whose last line is moved up by copying.
static void type(char c) {
    if (c == '\r') { g_col = 0; return; }
    if (c == '\b') { if (g_col) g_col--; return; }
    if (c == '\t') { do g_col++; while (g_col % 8u); return; }
    if (c == '\n' || g_col >= 160u) {
        g_col = 0;
        if (++g_row == 32u) { g_row = 31u; memmove(g_want[1], g_want[2], 31u * sizeof(g_want[0])); memset(g_want[32], ' ', 160); }
        if (c == '\n') return;
    }
    g_want[1 + g_row][g_col++] = c;
}
static struct logscreen g_s;
static u64 g_written;
static void print(char c) { logring_put(g_ring, g_written++, c); type(c); }
static void say(const char *s) { while (*s) print(*s++); }
static void fresh(void) {
    for (u32 i = 0; i < sizeof(g_all) / 4u; i++) g_all[i] = 0x5a5a5a5au;
    memset(g_ring, 0, sizeof(g_ring)); memset(&g_s, 0xa5, sizeof(g_s));
    g_s.text = (struct logtext){ .state = 3 };      // in a string: what was there before must not count
    g_written = 0; blank();
    logscreen_begin(&g_s, PIC);
}

static void pictures(void) {
    fresh();
    picture_is(g_want, "empty"); part("an empty picture, black but for its label");

    say("Hello\n  world\ttab\rW\bX\n");
    for (char c = ' '; c < 0x7f; c++) print(c);
    logscreen_turn(&g_s, g_ring, g_written, 0, false);
    picture_is(g_want, "text"); part("letters, lines, tabs");

    // Nothing new: nothing is painted. One letter: its cell alone.
    static u32 before[sizeof(g_all) / 4u];
    memcpy(before, g_all, sizeof(g_all));
    for (u32 i = 0; i < PITCH * H / 4u; i++) PIC.px[i] ^= 0xffffffffu;
    logscreen_turn(&g_s, g_ring, g_written, 0, false);
    for (u32 i = 0; i < PITCH * H / 4u; i++) WANT(PIC.px[i] == (before[EDGE / 4u + i] ^ 0xffffffffu), "painted with nothing new");
    print('q');
    logscreen_turn(&g_s, g_ring, g_written, 0, false);
    u32 changed = 0;
    for (u32 i = 0; i < PITCH * H / 4u; i++) changed += PIC.px[i] != (before[EDGE / 4u + i] ^ 0xffffffffu);
    WANT(changed <= 64u && changed > 40u, "%u words are painted for a letter", changed);
    part("only what changed is painted");

    for (u32 round = 0; round < 40; round++) {
        if (round % 10 == 0) fresh();
        for (u32 n = rnd(3000); n; n--) {
            const u32 k = rnd(400);
            if (k < 8) print('\n'); else if (k < 10) print('\t'); else if (k < 11) print('\r'); else if (k < 14) print('\b');
            else print((char)(' ' + rnd(95)));
        }
        logscreen_turn(&g_s, g_ring, g_written, 0, false);
        picture_is(g_want, "any text");
        if (g_why[0]) break;
    }
    part("any text, against a simpler terminal");

    // More than the ring has between two turns.
    fresh();
    say("before");
    logscreen_turn(&g_s, g_ring, g_written, 0, false);
    for (u32 i = 0; i < 9000; i++) logring_put(g_ring, g_written++, i % 100u == 99u ? '\n' : (char)('a' + i % 26u));
    for (const char *p = "<808 bytes are missing>"; *p; p++) type(*p);
    for (u32 i = 808; i < 9000; i++) type(i % 100u == 99u ? '\n' : (char)('a' + i % 26u));
    WANT(!logscreen_turn(&g_s, g_ring, g_written, 0, false), "it waits for what is gone");
    picture_is(g_want, "overrun"); part("more than the ring has, line by line");

    // The same, and the word on it is on the picture still.
    fresh();
    say("before");
    logscreen_turn(&g_s, g_ring, g_written, 0, false);
    for (u32 i = 0; i < 9000; i++) logring_put(g_ring, g_written++, i == 808 ? '\n' : i == 8999 ? 'z' : '\r');
    for (const char *p = "<808 bytes are missing>\nz"; *p; p++) type(*p);
    logscreen_turn(&g_s, g_ring, g_written, 0, false);
    picture_is(g_want, "the count"); part("how much is missing");

    // The last byte never comes, and nothing behind it either: told all the same. What comes later stands behind that.
    fresh();
    say("end");
    g_written++;
    logscreen_turn(&g_s, g_ring, g_written, SEC, false);
    WANT(!logscreen_turn(&g_s, g_ring, g_written, 2 * SEC, false), "it is still waited for");
    for (const char *p = "<1 bytes are missing>"; *p; p++) type(*p);
    picture_is(g_want, "the last one never comes");
    print('x');
    logscreen_turn(&g_s, g_ring, g_written, 2 * SEC, false);
    picture_is(g_want, "and one behind it"); part("a last byte that never comes");

    // A place that nobody fills: seen without a new byte, a second later, and the text goes on.
    fresh();
    say("one ");
    g_written += 3;
    logring_put(g_ring, g_written++, 't'); logring_put(g_ring, g_written++, '\n');
    WANT(logscreen_turn(&g_s, g_ring, g_written, SEC, false), "a hole and nobody is told");
    picture_is(g_want, "a hole");
    WANT(logscreen_turn(&g_s, g_ring, g_written, SEC + SEC / 2, false), "half a second is enough");
    picture_is(g_want, "a hole for half a second");
    for (const char *p = "<3 bytes are missing>t\n"; *p; p++) type(*p);
    WANT(!logscreen_turn(&g_s, g_ring, g_written, 2 * SEC, false), "it is still waited for");
    picture_is(g_want, "a hole for a second"); part("a place that nobody fills");

    // The last byte is not there yet, and comes with nothing behind it.
    fresh();
    say("the last wor");
    g_written++;
    WANT(logscreen_turn(&g_s, g_ring, g_written, SEC, false), "the last one is missing and nobody is told");
    picture_is(g_want, "without the last");
    logring_put(g_ring, g_written - 1, 'd'); type('d');
    WANT(!logscreen_turn(&g_s, g_ring, g_written, SEC + SEC / 10, false), "it was there");
    picture_is(g_want, "with the last"); part("a last word that comes late, and nothing after it");

    // A sequence that was cut by a gap does not eat the text behind the gap.
    fresh();
    for (const char *p = "a\x1b]title"; *p; p++) logring_put(g_ring, g_written++, *p);
    type('a');
    g_written++;
    for (const char *p = "<1 bytes are missing>b"; *p; p++) type(*p);
    logring_put(g_ring, g_written++, 'b');
    logscreen_turn(&g_s, g_ring, g_written, 0, false); logscreen_turn(&g_s, g_ring, g_written, SEC, false);
    picture_is(g_want, "a cut sequence"); part("a gap ends a sequence");
}

// usr/founding shows 24 words, and takes them from the screen when they are written down. What is asked behind that must not
// stand below them.
static void phrase(void) {
    static const char wipe[] = "\x1b[H\x1b[2J\x1b[3J";
    fresh();
    say("  the kernel's own lines\n");
    logscreen_turn(&g_s, g_ring, g_written, 0, false);
    for (u32 round = 0; round < 2; round++) {           // with the painter between, and all in one of its turns
        for (const char *p = wipe; *p; p++) logring_put(g_ring, g_written++, *p);
        for (u32 i = 0; i < 24; i++) { char w[32]; snprintf(w, sizeof(w), "%4u. secret%c", i + 1, i % 4 == 3 ? '\n' : ' '); for (char *p = w; *p; p++) logring_put(g_ring, g_written++, *p); }
        if (round == 0) {
            logscreen_turn(&g_s, g_ring, g_written, 0, false);
            u32 there = 0;
            for (u32 y = 0; y < LOGSCREEN_LOG; y++) for (u32 x = 0; x + 6 < LOGSCREEN_COLS; x++) there += !memcmp(&g_s.shown[y][x], "secret", 6);
            WANT(there == 24, "premise: %u of the words are shown", there);
        }
        for (const char *p = wipe; *p; p++) logring_put(g_ring, g_written++, *p);
        blank();
        say("\n  Two of the words, to see that they are written down.\nThylacine login: ");
        logscreen_turn(&g_s, g_ring, g_written, 0, false);
        picture_is(g_want, round ? "a phrase between two turns" : "a phrase that was shown");
    }
    // In the middle of a text that had begun to move up.
    for (u32 i = 0; i < 50; i++) say("up\n");
    logscreen_turn(&g_s, g_ring, g_written, 0, false);
    for (const char *p = "left over\x1b" "c"; *p; p++) logring_put(g_ring, g_written++, *p);
    blank();
    for (u32 i = 0; i < 40; i++) { say("after "); print((char)('0' + i % 10u)); print('\n'); }
    logscreen_turn(&g_s, g_ring, g_written, 0, false);
    picture_is(g_want, "a reset"); part("what a program takes from the screen is gone");
}

// The CPU that dies looks once, and nobody comes behind it.
static void hurry(void) {
    fresh();
    say("before ");
    g_written += 2;
    for (const char *p = "<2 bytes are missing>"; *p; p++) type(*p);
    say("right before the end\n");
    WANT(!logscreen_turn(&g_s, g_ring, g_written, SEC, true), "somebody has to look again");
    picture_is(g_want, "in a hurry"); part("in a hurry a hole hides nothing");
}

static const struct logspan ALL_OF_IT = { 0, 0 };
static void last(u64 from, struct logspan without) { logscreen_last(PIC, g_ring, (struct logspan){ from, g_written }, without); }

static void last_words(void) {
    fresh();
    say("the log\n");
    logscreen_turn(&g_s, g_ring, g_written, 0, false);
    const struct logscreen kept = g_s;
    const u64 from = g_written;
    for (u32 y = 33; y < 45; y++) g_want[y][160] = 1;
    static const char words[] = "\r\n\nLAST WORDS: why\r\n\tx0 1\b2 \x1b[1mx1\nab\rX";
    for (const char *p = words; *p; p++) logring_put(g_ring, g_written++, *p);
    memcpy(g_want[33], "LAST WORDS: why", 15); memcpy(g_want[34] + 8, "x0 2 x1", 7); memcpy(g_want[35], "Xb", 2);
    last(from, ALL_OF_IT);
    picture_is(g_want, "last words");
    WANT(!memcmp(&kept, &g_s, sizeof(kept)), "the painter's own state is changed");
    part("the last words, below the log");

    // The painter is in the middle of a turn, and goes on: it does not come into the last lines.
    for (u32 i = 0; i < 60; i++) say("late\n");
    logscreen_turn(&g_s, g_ring, g_written, 0, false);
    // What was printed as last words is in the log, too.
    blank(); for (u32 y = 33; y < 45; y++) g_want[y][160] = 1;
    memcpy(g_want[33], "LAST WORDS: why", 15); memcpy(g_want[34] + 8, "x0 2 x1", 7); memcpy(g_want[35], "Xb", 2);
    for (u32 y = 1; y < 32; y++) memcpy(g_want[y], "late", 4);
    picture_is(g_want, "a late painter"); part("a painter that is late stays in its lines");

    fresh();
    for (u32 y = 33; y < 45; y++) g_want[y][160] = 1;
    for (u32 i = 0; i < 30; i++) { char l[8]; snprintf(l, sizeof(l), "%u\n", i); for (char *p = l; *p; p++) logring_put(g_ring, g_written++, *p); if (i < 24) memcpy(g_want[33 + i % 12] + i / 12 * 82, l, strlen(l) - 1); }
    last(0, ALL_OF_IT);
    picture_is(g_want, "too many last words"); part("more last words than two columns have: the first ones");

    // The same, and lines 3 to 7 are left out, as the registers' values are. What is left out before the words is nothing.
    fresh();
    for (u32 y = 33; y < 45; y++) g_want[y][160] = 1;
    struct logspan without = { 0, 0 };
    say("before\n"); blank(); for (u32 y = 33; y < 45; y++) g_want[y][160] = 1;
    const u64 whole_from = g_written;
    for (u32 i = 0; i < 40; i++) {
        char l[8]; snprintf(l, sizeof(l), "%u\n", i);
        if (i == 3) without.from = g_written;
        if (i == 8) without.to = g_written;
        for (char *p = l; *p; p++) logring_put(g_ring, g_written++, *p);
        const u32 at = i < 3 ? i : i - 5u;
        if ((i < 3 || i >= 8) && at < 24) memcpy(g_want[33 + at % 12] + at / 12 * 82, l, strlen(l) - 1);
    }
    last(whole_from, without);
    picture_is(g_want, "a part left out");
    fresh(); for (u32 y = 33; y < 45; y++) g_want[y][160] = 1;
    say("0123456789"); blank(); for (u32 y = 33; y < 45; y++) g_want[y][160] = 1;
    memcpy(g_want[33], "56789", 5);
    last(5, (struct logspan){ 1, 4 });
    picture_is(g_want, "left out before the words");
    memcpy(g_want[33], "789  ", 5);
    last(5, (struct logspan){ 2, 7 });
    picture_is(g_want, "the words begin in what is left out"); part("a part that is left out");

    fresh();
    for (u32 y = 33; y < 45; y++) g_want[y][160] = 1;
    logring_put(g_ring, 0, 'a'); logring_put(g_ring, 3, 'b'); g_written = 5;
    memcpy(g_want[33], "a<2 bytes are missing>b<1 bytes are missing>", 44);
    last(0, ALL_OF_IT);
    picture_is(g_want, "holes in the last words"); part("nobody is waited for");

    fresh();
    for (u32 y = 33; y < 45; y++) g_want[y][160] = 1;
    for (u32 i = 0; i < 90; i++) { logring_put(g_ring, g_written++, 'w'); g_want[33 + i / 81][i % 81] = 'w'; }
    for (u32 i = 0; i < 11; i++) logring_put(g_ring, g_written++, '\n');
    for (u32 i = 0; i < 80; i++) { logring_put(g_ring, g_written++, 'v'); g_want[33 + i / 78][82 + i % 78] = 'v'; }
    last(0, ALL_OF_IT);
    picture_is(g_want, "long last lines"); part("long last lines, in either column");
}

int main(void) {
    ring_by_hand(); part("the ring, by hand");
    for (g_seed = 1; g_seed < 9 && !g_why[0]; ) { const u64 s = g_seed; ring(0, 60000, 40, false); g_seed = s + 1; }
    part("writers in any order");
    for (g_seed = 11; g_seed < 19 && !g_why[0]; ) { const u64 s = g_seed; ring(s % 2 ? 0 : 7 * LOGRING_PLACES + 5, 60000, 40, true); g_seed = s + 1; }
    part("writers that stop, some for longer than a second");
    for (g_seed = 21; g_seed < 25 && !g_why[0]; ) { const u64 s = g_seed; ring(3 * LOGRING_PLACES, 60000, 900, true); g_seed = s + 1; }
    part("writers that are faster than the reader, some late by laps");
    for (g_seed = 31; g_seed < 35 && !g_why[0]; ) { const u64 s = g_seed; ring(LOGRING_END - 200000, 60000, 40, true); g_seed = s + 1; }
    part("up to the last number, and past it");
    texts(); part("escape sequences and characters of more than one byte");
    pictures();
    phrase();
    hurry();
    last_words();
    return g_bad;
}
