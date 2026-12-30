// lib/fwpicture.c against a firmware that is made up, for tools/test-fwpicture.py. A line for each case.
//
// The firmware sees of the page what was handed over, and its answer is in the page only when it was taken back, as
// with two sides that do not see each other's caches. It keeps count of what it shows.
#include <stdio.h>
#include <string.h>
#include <thylacine/fwpicture.h>

enum { DISPLAYS, ID, VC, PICTURE, RELEASE, QUESTIONS };
enum bend { TRUE, NEVER, LATE, STALLED, OTHER_PAGE, OTHER_FIRST, CODE, LENGTH, END, UNSAID, TAGLEN, TAGID, TAGROOM, VALUE, BOTH_BEFORE, BOTH_AFTER, FULL, LEFTOVER };
struct bent { int q; enum bend how; u32 a, b, c; };

#define PAGE_BUS  0xc0123000u
#define VC_PA     0x3b400000u
#define VC_SIZE   0x04c00000u
#define KEPT      0x3ef62000u
#define BUS       0xfe876000u
#define SIZE      (2560u * 720u)
#define MSEC      1000000ull

static struct bent g_bent[4];
static volatile u32 g_page[FWP_WORDS] __attribute__((aligned(16)));
static u32 g_view[FWP_WORDS], g_from[80], g_nfrom;
static u64 g_now, g_due;
static int g_asked, g_shows, g_open;       // open: a question whose answer was not taken
static const char *g_wrong;
static bool g_handed;

static const struct bent *bent(int q, enum bend how) {
    for (int i = 0; i < 4; i++) if (g_bent[i].how == how && g_bent[i].q == q) return &g_bent[i];
    return 0;
}
static void wrong(const char *s) { if (!g_wrong) g_wrong = s; }

static u64 now(void) { return g_now += 1000; }
static void pause(u64 ns) { g_now += bent(g_asked - 1, STALLED) ? 10000 * MSEC : ns; }

static void handed_over(void) { for (u32 i = 0; i < FWP_WORDS; i++) g_view[i] = g_page[i]; g_handed = true; }
static void taken_back(void) { for (u32 i = 0; i < FWP_WORDS; i++) g_page[i] = g_view[i]; g_open = 0; }

static const u32 IDS[QUESTIONS][7] = { { 0x40013 }, { 0x40016 }, { 0x10006 },
    { 0x48003, 0x48004, 0x48005, 0x48006, 0x48009, 0x40001, 0x40008 }, { 0x48001 } };
static const u32 ROOMS[QUESTIONS][7] = { { 4 }, { 4 }, { 8 }, { 8, 8, 4, 4, 8, 8, 4 }, { 0 } };
static const int PARTS[QUESTIONS] = { 1, 1, 1, 7, 1 };

static void answer(int q) {
    u32 n = g_view[0] / 4u, at = 2;
    if (g_view[0] % 4u || n > FWP_WORDS || g_view[1] || g_view[n - 1u]) { wrong("the question is not whole"); return; }
    for (int i = 0; i < PARTS[q]; at += 3u + ROOMS[q][i] / 4u, i++)
        if (g_view[at] != IDS[q][i] || g_view[at + 1u] != ROOMS[q][i] || g_view[at + 2u]) { wrong("not the tags that were wanted"); return; }
    if (at != n - 1u) { wrong("more behind the tags"); return; }
    at = 2;
    for (int i = 0; i < PARTS[q]; at += 3u + ROOMS[q][i] / 4u, i++) {
        u32 *v = &g_view[at + 3u];
        g_view[at + 2u] = 0x80000000u | ROOMS[q][i];
        switch (g_view[at]) {
        case 0x40013: v[0] = 1; break;
        case 0x40016: v[0] = 2; break;
        case 0x10006: v[0] = VC_PA; v[1] = VC_SIZE; break;
        case 0x40001: if (v[0] != 4096u) wrong("another alignment"); v[0] = BUS; v[1] = SIZE; g_shows = 1; break;
        case 0x40008: v[0] = 2560; break;
        case 0x48001: g_shows = 0; break;
        default: break;
        }
        for (int k = 0; k < 4; k++) {
            const struct bent *b = &g_bent[k];
            if (b->q != q || (int)b->a != i) continue;
            if (b->how == VALUE) v[b->b] = b->c;
            if (b->how == UNSAID) g_view[at + 2u] = ROOMS[q][i];
            if (b->how == TAGLEN) g_view[at + 2u] = 0x80000000u | b->b;
        }
    }
    // The headers last, for the walk above goes by them.
    at = 2;
    for (int i = 0; i < PARTS[q]; at += 3u + ROOMS[q][i] / 4u, i++)
        for (int k = 0; k < 4; k++) {
            if (g_bent[k].q != q || (int)g_bent[k].a != i) continue;
            if (g_bent[k].how == TAGID) g_view[at]++;
            if (g_bent[k].how == TAGROOM) g_view[at + 1u] += 4u;
        }
    g_view[1] = bent(q, CODE) ? bent(q, CODE)->a : 0x80000000u;
    if (bent(q, LENGTH)) g_view[0] += 4u;
    if (bent(q, END)) g_view[n - 1u] = 7;
}

static void set(u32 reg, u32 value) {
    if (reg != 0x20u) { wrong("another register is written"); return; }
    if (value != (PAGE_BUS | 8u)) wrong("another page or channel");
    if (!g_handed) wrong("the page was not handed over");
    for (u32 i = 0; i < FWP_WORDS; i++) if (g_page[i] != g_view[i]) wrong("written to behind the handing over");
    if (g_open) wrong("a question behind one that is open");
    if (bent(g_asked, FULL)) wrong("written to a mailbox that is full");
    g_handed = false; g_open = 1;
    const int q = g_asked++;
    if (q >= QUESTIONS) { wrong("a question too many"); return; }
    g_due = g_now + (bent(q, LATE) ? bent(q, LATE)->a * MSEC : bent(q, STALLED) ? 5000 * MSEC : 2 * MSEC);
    if (bent(q, OTHER_FIRST)) g_from[g_nfrom++] = 0xc0555008u;
    answer(q);
    if (bent(q, NEVER)) { g_due = ~0ull; return; }
    g_from[g_nfrom++] = bent(q, OTHER_PAGE) ? 0xc0555008u : value;
}

static u32 get(u32 reg) {
    g_now += 100;
    const bool there = g_nfrom && (!g_open || g_now >= g_due);
    switch (reg) {
    case 0x18: return bent(g_asked - 1, BOTH_AFTER) && g_open ? 0xc0000000u : bent(g_asked, BOTH_BEFORE) && !g_open ? 0xc0000000u : there ? 0 : 1u << 30;
    case 0x38: return bent(g_asked, FULL) ? 1u << 31 : 0;
    case 0x00: {
        if (!there) { wrong("read from an empty mailbox"); return 0; }
        const u32 v = g_from[0];
        memmove(g_from, g_from + 1, --g_nfrom * sizeof(u32));
        return v;
    }
    default: wrong("another register is read"); return 0;
    }
}

static bool is_ram(u64 pa, u64 size) { return pa < VC_PA && size; }
static bool is_kept(u64 pa, u64 size) { return pa < KEPT + 4096u && pa + size > KEPT; }

static const struct fwp_mail MAIL = { get, set, handed_over, taken_back, now, pause, is_ram, is_kept, g_page, PAGE_BUS, 0xc0000000u, 0, 1ull << 30 };

#define BAD(q)      { q, NEVER, 0, 0, 0 }
#define V(i, w, x)  { PICTURE, VALUE, i, w, x }
static const struct kase { const char *name; struct bent b[4]; enum fwp_end want; int asked; const char *why; } CASES[] = {
    { "all is well", { { 0 } }, FWP_PICTURE, 4, 0 },
    { "another's mail comes first", { { PICTURE, OTHER_FIRST, 0, 0, 0 } }, FWP_PICTURE, 4, 0 },
    { "the answer comes just in time", { { PICTURE, LATE, 2990, 0, 0 } }, FWP_PICTURE, 4, 0 },
    { "nobody ran for ten seconds, and the answer is there", { { PICTURE, STALLED, 0, 0, 0 } }, FWP_PICTURE, 4, 0 },
    { "old mail lies there", { { DISPLAYS, LEFTOVER, 64, 0, 0 } }, FWP_PICTURE, 4, 0 },
    { "old mail without an end", { { DISPLAYS, LEFTOVER, 70, 0, 0 } }, FWP_NONE, 0, "takes no question" },
    { "no mailbox", { { DISPLAYS, BOTH_BEFORE, 0, 0, 0 } }, FWP_NONE, 0, "takes no question" },
    { "no room", { { DISPLAYS, FULL, 0, 0, 0 } }, FWP_NONE, 0, "takes no question" },
    { "no room for the picture's question", { { PICTURE, FULL, 0, 0, 0 } }, FWP_NONE, 3, "takes no question" },

    { "displays: silence", { BAD(DISPLAYS) }, FWP_LOST, 1, "does not answer" },
    { "displays: too late", { { DISPLAYS, LATE, 3100, 0, 0 } }, FWP_LOST, 1, "does not answer" },
    { "displays: another page", { { DISPLAYS, OTHER_PAGE, 0, 0, 0 } }, FWP_LOST, 1, "does not answer" },
    { "displays: another length", { { DISPLAYS, LENGTH, 0, 0, 0 } }, FWP_LOST, 1, "does not answer" },
    { "displays: a code nobody knows", { { DISPLAYS, CODE, 0x80000002u, 0, 0 } }, FWP_LOST, 1, "does not answer" },
    { "displays: the page as it was sent", { { DISPLAYS, CODE, 0, 0, 0 } }, FWP_LOST, 1, "does not answer" },
    { "displays: the mailbox goes away", { { DISPLAYS, BOTH_AFTER, 0, 0, 0 } }, FWP_LOST, 1, "does not answer" },
    { "displays: not known", { { DISPLAYS, CODE, 0x80000001u, 0, 0 } }, FWP_NONE, 1, "does not know" },
    { "displays: no word on the tag", { { DISPLAYS, UNSAID, 0, 0, 0 } }, FWP_NONE, 1, "does not know" },
    { "displays: a tag of no length", { { DISPLAYS, TAGLEN, 0, 0, 0 } }, FWP_NONE, 1, "does not know" },
    { "displays: more behind the tag", { { DISPLAYS, END, 0, 0, 0 } }, FWP_NONE, 1, "does not know" },
    { "none", { { DISPLAYS, VALUE, 0, 0, 0 } }, FWP_NONE, 1, "no display" },
    { "two", { { DISPLAYS, VALUE, 0, 0, 2 } }, FWP_NONE, 1, "more than one" },
    { "id: silence", { BAD(ID) }, FWP_LOST, 2, "does not answer" },
    { "id: not known", { { ID, UNSAID, 0, 0, 0 } }, FWP_NONE, 2, "does not know" },
    { "id: the panel", { { ID, VALUE, 0, 0, 0 } }, FWP_NONE, 2, "not HDMI0" },
    { "id: HDMI1", { { ID, VALUE, 0, 0, 7 } }, FWP_NONE, 2, "not HDMI0" },
    { "memory: silence", { BAD(VC) }, FWP_LOST, 3, "does not answer" },
    { "memory: half an answer", { { VC, TAGLEN, 0, 4, 0 } }, FWP_NONE, 3, "does not know" },
    { "memory: none", { { VC, VALUE, 0, 1, 0 } }, FWP_NONE, 3, "no good word" },
    { "memory: past the first GiB", { { VC, VALUE, 0, 1, VC_SIZE + 1u } }, FWP_NONE, 3, "no good word" },
    { "memory: around the end", { { VC, VALUE, 0, 1, 0u - VC_PA } }, FWP_NONE, 3, "no good word" },
    { "memory: a page of ours", { { VC, VALUE, 0, 0, VC_PA - 4096u } }, FWP_NONE, 3, "no good word" },

    { "picture: silence", { BAD(PICTURE) }, FWP_UNKNOWN, 4, "no good answer" },
    { "picture: too late", { { PICTURE, LATE, 3100, 0, 0 } }, FWP_UNKNOWN, 4, "no good answer" },
    { "picture: part of an answer", { { PICTURE, CODE, 0x80000001u, 0, 0 } }, FWP_UNKNOWN, 4, "no good answer" },
    { "picture: another length", { { PICTURE, LENGTH, 0, 0, 0 } }, FWP_UNKNOWN, 4, "no good answer" },
#define PART(n, i) { "picture: no word on " n, { { PICTURE, UNSAID, i, 0, 0 } }, FWP_NONE, 5, "a part" }, \
                   { "picture: a short word on " n, { { PICTURE, TAGLEN, i, 0, 0 } }, FWP_NONE, 5, "a part" }, \
                   { "picture: another tag than " n, { { PICTURE, TAGID, i, 0, 0 } }, FWP_NONE, 5, "a part" }, \
                   { "picture: other room for " n, { { PICTURE, TAGROOM, i, 0, 0 } }, FWP_NONE, 5, "a part" }
    PART("the size", 0), PART("the lines in memory", 1), PART("the depth", 2), PART("the colours", 3), PART("the place", 4), PART("the memory", 5), PART("the pitch", 6),
    { "picture: more behind the tags", { { PICTURE, END, 0, 0, 0 } }, FWP_NONE, 5, "a part" },
    { "another width", { V(0, 0, 1024) }, FWP_NONE, 5, "another size" }, { "another height", { V(0, 1, 768) }, FWP_NONE, 5, "another size" },
    { "another width in memory", { V(1, 0, 1024) }, FWP_NONE, 5, "another size" }, { "another height in memory", { V(1, 1, 1440) }, FWP_NONE, 5, "another size" },
    { "another depth", { V(2, 0, 32) }, FWP_NONE, 5, "another form" }, { "other colours", { V(3, 0, 0) }, FWP_NONE, 5, "another form" },
    { "moved to the side", { V(4, 0, 8) }, FWP_NONE, 5, "another form" }, { "moved down", { V(4, 1, 8) }, FWP_NONE, 5, "another form" },
    { "not on a page", { V(5, 0, BUS + 16u) }, FWP_NONE, 5, "that was there before" },
    { "no memory", { V(5, 0, 0) , V(5, 1, 0) }, FWP_NONE, 5, "do not fit" },
    { "a byte too small", { V(5, 1, SIZE - 1u) }, FWP_NONE, 5, "do not fit" },
    { "lines too short", { V(6, 0, 2556) }, FWP_NONE, 5, "do not fit" },
    { "lines of an odd length", { V(6, 0, 2562), V(5, 1, SIZE + 4096u) }, FWP_NONE, 5, "do not fit" },
    { "lines longer than there is", { V(6, 0, 2564) }, FWP_NONE, 5, "do not fit" },
    { "lines that wrap", { V(6, 0, 0x80000000u) }, FWP_NONE, 5, "do not fit" },
    { "the HVS's registers", { V(5, 0, 0x7e400000u) }, FWP_NONE, 5, "not in memory" },
    { "an address that is physical", { V(5, 0, BUS - 0xc0000000u) }, FWP_NONE, 5, "not in memory" },
    { "past the window's end", { V(5, 0, 0xfffff000u) }, FWP_NONE, 5, "not in memory" },
    { "longer than the window", { V(5, 1, 0x40000001u) }, FWP_NONE, 5, "not in memory" },
    { "a page before the firmware's memory", { V(5, 0, 0xc0000000u + VC_PA - 4096u) }, FWP_NONE, 5, "the firmware's memory" },
    { "a page past its end", { { VC, VALUE, 0, 1, BUS - 0xc0000000u + 0x1c2000u - 4096u - VC_PA } }, FWP_NONE, 5, "the firmware's memory" },
    { "its last page is not whole", { V(5, 1, SIZE + 100u), { VC, VALUE, 0, 1, BUS - 0xc0000000u + SIZE + 100u - VC_PA } }, FWP_NONE, 5, "the firmware's memory" },
    { "the last byte on a page that is kept", { V(5, 0, 0xc0000000u + KEPT - 0x1c2000u + 4096u) }, FWP_NONE, 5, "keeps something" },
    { "the first page is kept", { V(5, 0, 0xc0000000u + KEPT) }, FWP_NONE, 5, "keeps something" },

    { "given back: silence", { V(2, 0, 32), BAD(RELEASE) }, FWP_UNKNOWN, 5, "another form" },
    { "given back: part of an answer", { V(2, 0, 32), { RELEASE, CODE, 0x80000001u, 0, 0 } }, FWP_UNKNOWN, 5, "another form" },
    { "given back: no word", { V(2, 0, 32), { RELEASE, UNSAID, 0, 0, 0 } }, FWP_UNKNOWN, 5, "another form" },
    { "given back: another tag", { V(2, 0, 32), { RELEASE, TAGID, 0, 0, 0 } }, FWP_UNKNOWN, 5, "another form" },
    { "given back: more behind it", { V(2, 0, 32), { RELEASE, END, 0, 0, 0 } }, FWP_UNKNOWN, 5, "another form" },
    { "given back: no room", { V(2, 0, 32), { RELEASE, FULL, 0, 0, 0 } }, FWP_UNKNOWN, 4, "another form" },
};
// Pictures that are right in another way than the first.
static const struct { const char *name; struct bent b[4]; u64 pa; u32 pitch, size; } GOOD[] = {
    { "a longer line", { V(6, 0, 2564), V(5, 1, 2564u * 720u) }, BUS - 0xc0000000u, 2564, 2564u * 720u },
    { "up to the firmware's last byte", { V(5, 0, 0xffe3e000u) }, 0x3fe3e000u, 2560, SIZE },
    { "from its first byte", { V(5, 0, 0xc0000000u + VC_PA) }, VC_PA, 2560, SIZE },
    { "up to the page that is kept", { V(5, 0, 0xc0000000u + KEPT - 0x1c2000u) }, KEPT - 0x1c2000u, 2560, SIZE },
    { "from behind it", { V(5, 0, 0xc0000000u + KEPT + 4096u) }, KEPT + 4096u, 2560, SIZE },
};

static void begin(const struct bent *b) {
    memcpy(g_bent, b, sizeof(g_bent));
    for (u32 i = 0; i < FWP_WORDS; i++) { g_page[i] = 0x80000000u; g_view[i] = 0x55555555u; }
    g_nfrom = 0; g_now = 0; g_due = 0; g_asked = 0; g_shows = 0; g_open = 0; g_wrong = 0; g_handed = false;
    if (bent(DISPLAYS, LEFTOVER)) while (g_nfrom < bent(DISPLAYS, LEFTOVER)->a) g_from[g_nfrom++] = PAGE_BUS | 8u;
}

static int judge(const char *name, enum fwp_end got, enum fwp_end want, int asked, const char *why, const char *want_why) {
    char s[200] = "";
    if (g_wrong) snprintf(s, sizeof(s), "%s", g_wrong);
    else if (got != want) snprintf(s, sizeof(s), "ends with %d, not %d (%s)", got, want, why ? why : "-");
    else if (g_asked != asked) snprintf(s, sizeof(s), "%d questions, not %d", g_asked, asked);
    else if (want_why && (!why || !strstr(why, want_why))) snprintf(s, sizeof(s), "it says \"%s\"", why ? why : "-");
    else if (got == FWP_PICTURE && (why || !g_shows)) snprintf(s, sizeof(s), "a picture that is not shown, or with a word on it");
    else if (got == FWP_NONE && (g_shows || g_open)) snprintf(s, sizeof(s), "none, and something is shown or open");
    else if (got == FWP_LOST && g_shows) snprintf(s, sizeof(s), "lost, and something is shown");
    else if (g_now > (bent(PICTURE, STALLED) ? 12000 : 6500) * MSEC) snprintf(s, sizeof(s), "it took %llu ms", (unsigned long long)(g_now / MSEC));
    printf("%s %s%s%s\n", s[0] ? "FAIL" : "ok  ", name, s[0] ? ": " : "", s);
    return s[0] != 0;
}

int main(void) {
    int bad = 0;
    static const struct fwp_picture NOBODYS = { 1, 2, 3 };
    for (u32 i = 0; i < sizeof(CASES) / sizeof(CASES[0]); i++) {
        const struct kase *k = &CASES[i];
        struct fwp_picture p = NOBODYS;
        const char *why = "not written";
        begin(k->b);
        const enum fwp_end e = fwp_ask(&MAIL, &p, &why);
        if (e != FWP_PICTURE && memcmp(&p, &NOBODYS, sizeof(p))) wrong("a picture is written that did not pass");
        if (e == FWP_PICTURE && (p.pa != BUS - 0xc0000000u || p.pitch != 2560u || p.size != SIZE)) wrong("another picture");
        if (e == FWP_LOST && g_now < 3000 * MSEC && bent(g_asked - 1, NEVER)) wrong("it did not wait");
        bad += judge(k->name, e, k->want, k->asked, why, k->why);
    }
    for (u32 i = 0; i < sizeof(GOOD) / sizeof(GOOD[0]); i++) {
        struct fwp_picture p = NOBODYS;
        const char *why;
        begin(GOOD[i].b);
        const enum fwp_end e = fwp_ask(&MAIL, &p, &why);
        if (e == FWP_PICTURE && (p.pa != GOOD[i].pa || p.pitch != GOOD[i].pitch || p.size != GOOD[i].size)) wrong("another picture");
        bad += judge(GOOD[i].name, e, FWP_PICTURE, 4, why, 0);
    }
    static const struct { const char *name; struct bent b[4]; enum fwp_end want; } BACK[] = {
        { "a good picture is given back", { { 0 } }, FWP_NONE }, { "a good picture, and silence", { BAD(RELEASE) }, FWP_UNKNOWN } };
    for (u32 i = 0; i < 2; i++) {
        struct fwp_picture p;
        const char *why;
        begin(BACK[i].b);
        const enum fwp_end first = fwp_ask(&MAIL, &p, &why);
        if (first != FWP_PICTURE) wrong("there was none");
        bad += judge(BACK[i].name, fwp_give_back(&MAIL), BACK[i].want, 5, 0, 0);
    }
    struct fwp_mail crooked = MAIL;
    crooked.page_bus += 4u;
    struct fwp_picture p;
    const char *why;
    begin((const struct bent[4]){ { 0 } });
    bad += judge("a page that does not begin at sixteen", fwp_ask(&crooked, &p, &why), FWP_NONE, 0, why, "no page");
    printf("%u cases\n", (u32)(sizeof(CASES) / sizeof(CASES[0]) + sizeof(GOOD) / sizeof(GOOD[0]) + 3u));
    return bad != 0;
}
