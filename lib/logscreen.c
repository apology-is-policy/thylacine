// See the header.
#include <thylacine/logscreen.h>

#define PATIENCE_NS     1000000000ull   // for a byte that was given out and is not there
#define LINES           (1u + LOGSCREEN_LOG + LOGSCREEN_LAST)
#define TAB             8u
#define BOX             0x7fu
#define SEQUENCE        256u            // longer is none: what follows is text again
#define NO_NUMBER       255u            // more than one, or another sign

enum logring_step logring_next(struct logring_reader *r, const u32 ring[LOGRING_PLACES], u64 written, u64 now_ns, bool hurry, char *c, u64 *lost) {
    if (written > LOGRING_END) written = LOGRING_END;
    if (r->next >= written) return LOGRING_ALL;
    if (written - r->next > LOGRING_PLACES) {
        *lost = written - LOGRING_PLACES - r->next;
        r->next += *lost;
        return LOGRING_LOST;
    }
    const u32 place = __atomic_load_n(&ring[r->next % LOGRING_PLACES], __ATOMIC_RELAXED), lap = (u32)(r->next / LOGRING_PLACES + 1u);
    if (place >> 8 == lap) {
        *c = (char)place;
        r->next++;
        return LOGRING_BYTE;
    }
    if (place >> 8 < lap) {
        // All that had been given out when the first one was missing is as late as that one.
        if (r->next >= r->upto) {
            r->since = now_ns;
            r->upto = written;
        }
        if (!hurry && now_ns - r->since < PATIENCE_NS) return LOGRING_WAIT;
    }
    *lost = 1;
    r->next++;
    return LOGRING_LOST;
}

enum { PLAIN, ESCAPE, CONTROL, STRING, STRING_ESCAPE };

u8 logtext_take(struct logtext *t, char ch) {
    const u8 c = (u8)ch;
    // No sequence hides the lines behind it.
    if (t->state != PLAIN && (c == '\n' || ++t->length > SEQUENCE)) t->state = PLAIN;
    switch (t->state) {
    case ESCAPE:
        if (c == 0x1bu) t->number = 0;
        else if (c == '[') t->state = CONTROL;
        else if (c == ']' || c == 'P' || c == 'X' || c == '^' || c == '_') t->state = STRING;
        else if (c >= 0x20u && c <= 0x2fu) t->number = NO_NUMBER;
        else {
            t->state = PLAIN;
            if (c == 'c' && t->number == 0) return LOGTEXT_CLEAR;
        }
        return LOGTEXT_NOTHING;
    case CONTROL:
        if (c == 0x1bu) {
            t->state = ESCAPE;
            t->number = 0;
        } else if (c >= 0x20u && c <= 0x3fu) {
            t->number = c >= '0' && c <= '9' && t->number < 25u ? (u8)(t->number * 10u + (c - '0')) : NO_NUMBER;
        } else {
            t->state = PLAIN;
            if (c == 'J' && (t->number == 2u || t->number == 3u)) return LOGTEXT_CLEAR;
        }
        return LOGTEXT_NOTHING;
    case STRING:
        if (c == 0x07u) t->state = PLAIN;
        else if (c == 0x1bu) t->state = STRING_ESCAPE;
        return LOGTEXT_NOTHING;
    case STRING_ESCAPE:
        t->state = c == '\\' ? PLAIN : c == 0x1bu ? STRING_ESCAPE : STRING;
        return LOGTEXT_NOTHING;
    default: break;
    }
    if (c >= 0x80u && c < 0xc0u && t->more) {           // the rest of a character that has its box
        t->more--;
        return LOGTEXT_NOTHING;
    }
    t->more = c >= 0xf0u ? 3u : c >= 0xe0u ? 2u : c >= 0xc0u ? 1u : 0u;
    switch (c) {
    case '\n':  return LOGTEXT_LINE;
    case '\r':  return LOGTEXT_RETURN;
    case '\t':  return LOGTEXT_TAB;
    case '\b':  return LOGTEXT_BACK;
    case 0x1bu:
        t->state = ESCAPE;
        t->number = 0;
        t->length = 0;
        return LOGTEXT_NOTHING;
    default:    return c >= 0x20u && c < 0x7fu ? c : BOX;
    }
}

// Sixteen steps from the ground to the ink, in 5, 6 and 5 bits.
#define MIX(g, i, k, max)   (((g) * (15u - (k)) + (i) * (k)) * (max) / (15u * 255u))
#define STEP(gr, gg, gb, ir, ig, ib, k)  (u16)(MIX(gr, ir, k, 31u) << 11 | MIX(gg, ig, k, 63u) << 5 | MIX(gb, ib, k, 31u))
#define INK(gr, gg, gb, ir, ig, ib) { \
    STEP(gr, gg, gb, ir, ig, ib, 0u), STEP(gr, gg, gb, ir, ig, ib, 1u), STEP(gr, gg, gb, ir, ig, ib, 2u), STEP(gr, gg, gb, ir, ig, ib, 3u), \
    STEP(gr, gg, gb, ir, ig, ib, 4u), STEP(gr, gg, gb, ir, ig, ib, 5u), STEP(gr, gg, gb, ir, ig, ib, 6u), STEP(gr, gg, gb, ir, ig, ib, 7u), \
    STEP(gr, gg, gb, ir, ig, ib, 8u), STEP(gr, gg, gb, ir, ig, ib, 9u), STEP(gr, gg, gb, ir, ig, ib, 10u), STEP(gr, gg, gb, ir, ig, ib, 11u), \
    STEP(gr, gg, gb, ir, ig, ib, 12u), STEP(gr, gg, gb, ir, ig, ib, 13u), STEP(gr, gg, gb, ir, ig, ib, 14u), STEP(gr, gg, gb, ir, ig, ib, 15u) }
enum ink { OF_LOG, OF_LABEL, OF_LAST };
static const u16 inks[3][16] = {
    [OF_LOG]   = INK(0u, 0u, 0u, 216u, 216u, 216u),
    [OF_LABEL] = INK(40u, 64u, 96u, 255u, 255u, 255u),
    [OF_LAST]  = INK(120u, 0u, 0u, 255u, 255u, 255u),
};

static void draw(struct logpicture to, u32 line, u32 col, u8 c, enum ink ink) {
    const u32 *glyph = logfont[c - 0x20u];
    const u16 *in = inks[ink];
    for (u32 y = 0; y < LOGSCREEN_CELL_H; y++) {
        volatile u32 *px = to.px + (line * LOGSCREEN_CELL_H + y) * (to.pitch / 4u) + col * (LOGSCREEN_CELL_W / 2u);
        for (u32 x = 0, bits = glyph[y]; x < LOGSCREEN_CELL_W / 2u; x++, bits <<= 8)
            px[x] = (u32)in[bits >> 24 & 15u] << 16 | in[bits >> 28];
    }
}

static void clear(struct logscreen *s) {
    s->top = s->row = s->col = 0;
    for (u32 y = 0; y < LOGSCREEN_LOG; y++)
        for (u32 x = 0; x < LOGSCREEN_COLS; x++) s->cell[y][x] = ' ';
}

void logscreen_begin(struct logscreen *s, struct logpicture to) {
    // What no output reaches. So whoever stands before it knows what it is.
    static const char label[] = " Thylacine: a copy of the console. Nothing here may ask you for a password.";
    // Part by part: the whole as one value would lie on the stack.
    s->to = to;
    s->at = (struct logring_reader){ 0 };
    s->text = (struct logtext){ 0 };
    s->missing = 0;
    clear(s);
    for (u32 y = 0; y < LOGSCREEN_LOG; y++)
        for (u32 x = 0; x < LOGSCREEN_COLS; x++) s->shown[y][x] = ' ';
    for (u32 x = 0; x < LOGSCREEN_COLS; x++) draw(to, 0, x, x < sizeof(label) - 1u ? (u8)label[x] : ' ', OF_LABEL);
    for (u32 y = 1; y < LINES; y++)
        for (u32 x = 0; x < LOGSCREEN_COLS; x++) draw(to, y, x, ' ', OF_LOG);
}

static void line(struct logscreen *s) {
    s->col = 0;
    if (s->row + 1u < LOGSCREEN_LOG) {
        s->row++;
        return;
    }
    u8 *is = s->cell[s->top];
    for (u32 x = 0; x < LOGSCREEN_COLS; x++) is[x] = ' ';
    s->top = (s->top + 1u) % LOGSCREEN_LOG;
}

static void cell(struct logscreen *s, u8 what) {
    switch (what) {
    case LOGTEXT_NOTHING: break;
    case LOGTEXT_LINE:    line(s); break;
    case LOGTEXT_RETURN:  s->col = 0; break;
    case LOGTEXT_TAB:     s->col = (s->col / TAB + 1u) * TAB; break;
    case LOGTEXT_BACK:    s->col -= s->col != 0; break;
    case LOGTEXT_CLEAR:   clear(s); break;
    default:
        if (s->col >= LOGSCREEN_COLS) line(s);
        s->cell[(s->top + s->row) % LOGSCREEN_LOG][s->col++] = what;
    }
}

// "<N bytes are missing>", at most 41 characters. Where it ends.
static u32 missing(char out[48], u64 n) {
    static const char rest[] = " bytes are missing>";
    char digits[20];
    u32 d = 0, at = 0;
    do digits[d++] = (char)('0' + n % 10u); while (n /= 10u);
    out[at++] = '<';
    while (d) out[at++] = digits[--d];
    for (u32 i = 0; i < sizeof(rest) - 1u; i++) out[at++] = rest[i];
    return at;
}

static void tell_missing(struct logscreen *s) {
    if (s->missing == 0) return;
    char m[48];
    for (u32 i = 0, n = missing(m, s->missing); i < n; i++) cell(s, (u8)m[i]);
    s->missing = 0;
}

bool logscreen_turn(struct logscreen *s, const u32 ring[LOGRING_PLACES], u64 written, u64 now_ns, bool hurry) {
    enum logring_step is;
    for (;;) {
        char c;
        u64 lost;
        is = logring_next(&s->at, ring, written, now_ns, hurry, &c, &lost);
        if (is == LOGRING_BYTE) {
            tell_missing(s);
            cell(s, logtext_take(&s->text, c));
        } else if (is == LOGRING_LOST) {
            s->missing += lost;
            s->text = (struct logtext){ 0 };
        } else {
            break;
        }
    }
    tell_missing(s);
    for (u32 y = 0; y < LOGSCREEN_LOG; y++) {
        const u8 *want = s->cell[(s->top + y) % LOGSCREEN_LOG];
        for (u32 x = 0; x < LOGSCREEN_COLS; x++) {
            if (s->shown[y][x] == want[x]) continue;
            s->shown[y][x] = want[x];
            draw(s->to, 1u + y, x, want[x], OF_LOG);
        }
    }
    return is == LOGRING_WAIT;
}

struct last { struct logpicture to; u32 row, col; bool begun; };

static void last_cell(struct last *l, u8 what) {
    const bool right = l->row >= LOGSCREEN_LAST;
    if (what == LOGTEXT_LINE && !l->begun) return;             // an empty line to begin with says nothing
    if (what == LOGTEXT_LINE || (what >= 0x20u && l->col >= (right ? LOGSCREEN_COLS - LOGSCREEN_LEFT : LOGSCREEN_LEFT - 1u))) {
        l->row++;
        l->col = 0;
    }
    if (what == LOGTEXT_RETURN) l->col = 0;
    if (what == LOGTEXT_TAB) l->col = (l->col / TAB + 1u) * TAB;
    if (what == LOGTEXT_BACK) l->col -= l->col != 0;
    if (what < 0x20u || l->row >= 2u * LOGSCREEN_LAST) return;
    l->begun = true;
    draw(l->to, 1u + LOGSCREEN_LOG + l->row % LOGSCREEN_LAST, (l->row < LOGSCREEN_LAST ? 0 : LOGSCREEN_LEFT) + l->col++, what, OF_LAST);
}

void logscreen_last(struct logpicture to, const u32 ring[LOGRING_PLACES], struct logspan words, struct logspan without) {
    struct last l = { .to = to };
    struct logring_reader at = { .next = words.from };
    struct logtext text = { 0 };
    for (u32 y = 0; y < LOGSCREEN_LAST; y++)
        for (u32 x = 0; x < LOGSCREEN_COLS; x++) draw(to, 1u + LOGSCREEN_LOG + y, x, ' ', OF_LAST);
    for (u64 gone = 0; l.row < 2u * LOGSCREEN_LAST; ) {
        char c = 0;
        u64 lost;
        if (at.next >= without.from && at.next < without.to) at.next = without.to;
        const enum logring_step is = logring_next(&at, ring, words.to, 0, true, &c, &lost);
        if (is == LOGRING_LOST) {
            gone += lost;
            text = (struct logtext){ 0 };
            continue;
        }
        if (gone) {
            char m[48];
            for (u32 i = 0, n = missing(m, gone); i < n; i++) last_cell(&l, (u8)m[i]);
            gone = 0;
        }
        if (is != LOGRING_BYTE) return;
        last_cell(&l, logtext_take(&text, c));
    }
}
