// See the header. The mailbox's rules are usr/lib/vcmail's: one question at a time, and a page whose answer has not
// come belongs to the firmware for good.
#include <thylacine/fwpicture.h>

#define FROM            0x00u
#define FROM_STATUS     0x18u
#define TO              0x20u
#define TO_STATUS       0x38u
#define FULL            (1u << 31)
#define EMPTY           (1u << 30)
#define PROPERTY        8u              // the channel, in the four bits that an address leaves free
#define DONE            0x80000000u
#define NOT_ALL         0x80000001u     // "error parsing request buffer (partial response)"

#define US              1000ull
#define MS              1000000ull
#define ANSWER_NS       (3000ull * MS)
#define ROOM_NS         (100ull * MS)
#define LEFT_OVER       64u             // more than a mailbox of the chip holds

#define VC_MEMORY       0x00010006u
#define DISPLAYS        0x00040013u
#define DISPLAY_ID      0x00040016u
#define ALLOCATE        0x00040001u
#define GET_PITCH       0x00040008u
#define RELEASE         0x00048001u
#define SET_PHYSICAL    0x00048003u
#define SET_VIRTUAL     0x00048004u
#define SET_DEPTH       0x00048005u
#define SET_ORDER       0x00048006u
#define SET_OFFSET      0x00048009u

#define HDMI0           2u              // the display's id
#define RGB             1u
#define DEPTH           16u
#define PAGE            4096u
#define FIRST_GIB       (1ull << 30)

enum sent { ANSWERED, REFUSED, UNSENT, GONE };

// A question on its way into the page, and its answer.
struct text { u32 n; u32 w[FWP_WORDS]; };

static void tag(struct text *t, u32 id, u32 bytes, u32 a, u32 b) {
    t->w[t->n++] = id;
    t->w[t->n++] = bytes;
    t->w[t->n++] = 0;
    if (bytes >= 4u) t->w[t->n++] = a;
    if (bytes >= 8u) t->w[t->n++] = b;
}

// A mailbox is not full and empty. False then: there is none.
static bool status(const struct fwp_mail *m, u32 at, u32 bit, bool *is) {
    const u32 s = m->get(at);
    if ((s & FULL) && (s & EMPTY)) return false;
    *is = (s & bit) != 0;
    return true;
}

static enum sent ask(const struct fwp_mail *m, struct text *t) {
    bool is;
    t->w[t->n++] = 0;
    t->w[0] = t->n * 4u;
    t->w[1] = 0;
    // What lies there from before us is no answer to us.
    for (u32 left = 0; ; left++) {
        if (!status(m, FROM_STATUS, EMPTY, &is)) return UNSENT;
        if (is) break;
        if (left == LEFT_OVER) return UNSENT;
        (void)m->get(FROM);
    }
    const u64 room = m->now() + ROOM_NS;
    for (;;) {
        if (!status(m, TO_STATUS, FULL, &is)) return UNSENT;
        if (!is) break;
        if (m->now() >= room) return UNSENT;
        m->pause(10u * US);
    }
    for (u32 i = 0; i < t->n; i++) m->page[i] = t->w[i];
    m->handed_over();
    m->set(TO, m->page_bus | PROPERTY);
    const u64 end = m->now() + ANSWER_NS;
    for (;;) {
        const bool late = m->now() >= end;      // and one more look then: what is there is the answer
        if (!status(m, FROM_STATUS, EMPTY, &is)) return GONE;
        if (!is) {
            if (m->get(FROM) == (m->page_bus | PROPERTY)) break;
        } else if (!late) {
            m->pause(10u * US);
        }
        if (late) return GONE;
    }
    m->taken_back();
    const u32 length = t->w[0];
    for (u32 i = 0; i < t->n; i++) t->w[i] = m->page[i];    // looked at once: what is judged is what is used
    if (t->w[0] != length) return GONE;
    return t->w[1] == DONE ? ANSWERED : t->w[1] == NOT_ALL ? REFUSED : GONE;
}

// The values of a tag that is where it was put, answered, and as long as it has to be.
static const u32 *said(const struct text *t, u32 at, u32 id, u32 bytes) {
    return t->w[at] == id && t->w[at + 1u] == bytes && t->w[at + 2u] == (DONE | bytes) ? &t->w[at + 3u] : 0;
}

// One question that changes nothing. PICTURE stands for "go on".
static enum fwp_end look(const struct fwp_mail *m, u32 id, u32 bytes, u32 *a, u32 *b, const char **why) {
    struct text t = { .n = 2 };
    tag(&t, id, bytes, 0, 0);
    switch (ask(m, &t)) {
    case ANSWERED: break;
    case REFUSED:  *why = "the firmware does not know a question"; return FWP_NONE;
    case UNSENT:   *why = "the mailbox takes no question"; return FWP_NONE;
    default:       *why = "the firmware does not answer"; return FWP_LOST;
    }
    const u32 *v = said(&t, 2, id, bytes);
    if (!v || t.w[t.n - 1u] != 0) { *why = "the firmware does not know a question"; return FWP_NONE; }
    *a = v[0];
    if (b) *b = v[1];
    return FWP_PICTURE;
}

enum fwp_end fwp_give_back(const struct fwp_mail *m) {
    struct text t = { .n = 2 };
    tag(&t, RELEASE, 0, 0, 0);
    return ask(m, &t) == ANSWERED && said(&t, 2, RELEASE, 0) && t.w[t.n - 1u] == 0 ? FWP_NONE : FWP_UNKNOWN;
}

// What is wrong with the answer to the question for the picture, or 0.
static const char *judged(const struct fwp_mail *m, const struct text *t, const u32 at[7], u64 vc, u64 vc_size, struct fwp_picture *p) {
    const u32 *phys = said(t, at[0], SET_PHYSICAL, 8), *virt = said(t, at[1], SET_VIRTUAL, 8), *depth = said(t, at[2], SET_DEPTH, 4),
              *order = said(t, at[3], SET_ORDER, 4), *offset = said(t, at[4], SET_OFFSET, 8), *mem = said(t, at[5], ALLOCATE, 8),
              *pitch = said(t, at[6], GET_PITCH, 4);
    if (!phys || !virt || !depth || !order || !offset || !mem || !pitch || t->w[t->n - 1u] != 0) return "a part has no answer";
    if (phys[0] != FWP_WIDTH || phys[1] != FWP_HEIGHT || virt[0] != FWP_WIDTH || virt[1] != FWP_HEIGHT) return "another size";
    if (depth[0] != DEPTH || order[0] != RGB || offset[0] != 0 || offset[1] != 0) return "another form";
    const u32 bus = mem[0], size = mem[1];
    if (bus % PAGE != 0) return "the picture that was there before";
    if (pitch[0] < FWP_WIDTH * (DEPTH / 8u) || pitch[0] % 4u != 0 || (u64)pitch[0] * FWP_HEIGHT > size) return "its lines do not fit";
    // Translated, never cut: a register's address without its top bits is one of memory.
    if (bus < m->ram_bus || size > m->ram_size || bus - m->ram_bus > m->ram_size - size) return "it is not in memory";
    const u64 pa = m->ram_pa + (bus - m->ram_bus), end = (pa + size + PAGE - 1u) & ~(u64)(PAGE - 1u);
    // Which has none of ours in it: fwp_ask has looked.
    if (pa < vc || end > vc + vc_size) return "it is not in the firmware's memory";
    if (m->is_kept(pa, end - pa)) return "it is where the tree keeps something";
    *p = (struct fwp_picture){ .pa = pa, .pitch = pitch[0], .size = size };
    return 0;
}

enum fwp_end fwp_ask(const struct fwp_mail *m, struct fwp_picture *out, const char **why) {
    u32 displays, id, vc, vc_size, at[7];
    *why = 0;
    if (m->page_bus & 0xfu) { *why = "no page for the question"; return FWP_NONE; }

    // Each by itself: in one message with the picture's the firmware would set first and answer these behind it.
    enum fwp_end e = look(m, DISPLAYS, 4, &displays, 0, why);
    if (e != FWP_PICTURE) return e;
    if (displays != 1u) { *why = displays ? "more than one display" : "no display"; return FWP_NONE; }
    e = look(m, DISPLAY_ID, 4, &id, 0, why);
    if (e != FWP_PICTURE) return e;
    if (id != HDMI0) { *why = "the display is not HDMI0"; return FWP_NONE; }
    e = look(m, VC_MEMORY, 8, &vc, &vc_size, why);
    if (e != FWP_PICTURE) return e;
    if (vc_size == 0 || (u64)vc + vc_size > FIRST_GIB || m->is_ram(vc, vc_size)) { *why = "no good word on the firmware's memory"; return FWP_NONE; }

    struct text t = { .n = 2 };
    static const struct { u32 id, bytes, a, b; } parts[7] = {
        { SET_PHYSICAL, 8, FWP_WIDTH, FWP_HEIGHT }, { SET_VIRTUAL, 8, FWP_WIDTH, FWP_HEIGHT }, { SET_DEPTH, 4, DEPTH, 0 },
        { SET_ORDER, 4, RGB, 0 }, { SET_OFFSET, 8, 0, 0 }, { ALLOCATE, 8, PAGE, 0 }, { GET_PITCH, 4, 0, 0 },
    };
    for (u32 i = 0; i < 7u; i++) {
        at[i] = t.n;
        tag(&t, parts[i].id, parts[i].bytes, parts[i].a, parts[i].b);
    }
    switch (ask(m, &t)) {
    case ANSWERED: break;
    case UNSENT:   *why = "the mailbox takes no question"; return FWP_NONE;
    default:       *why = "no good answer to the question for a picture"; return FWP_UNKNOWN;
    }
    struct fwp_picture p;
    *why = judged(m, &t, at, vc, vc_size, &p);
    if (*why) return fwp_give_back(m);
    *out = p;
    return FWP_PICTURE;
}
