// What the kernel printed, on a picture. docs/BOARD-SCREEN-DESIGN.md 4. No register and no map in here.
//
// Three parts. The ring has the last bytes that were printed, each with the lap it belongs to, so that a reader knows of
// every place whether it is there. The text takes the bytes and makes lines of them. The picture gets the cells that changed.
#ifndef THYLACINE_LOGSCREEN_H
#define THYLACINE_LOGSCREEN_H

#include <thylacine/types.h>

// ---- the ring

#define LOGRING_PLACES  8192u
// The first byte with no number of its own: a lap has 24 bits, and 0 is "nobody has written here".
#define LOGRING_END     ((((u64)1 << 24) - 1u) * LOGRING_PLACES)

// The byte that was printed as number `at`. One store: a place is there whole or not at all. From any CPU, in any order.
static inline void logring_put(u32 ring[LOGRING_PLACES], u64 at, char c) {
    if (at < LOGRING_END)
        __atomic_store_n(&ring[at % LOGRING_PLACES], (u32)(at / LOGRING_PLACES + 1u) << 8 | (u8)c, __ATOMIC_RELAXED);
}

// Where a reader stands. All 0 is the beginning.
struct logring_reader {
    u64 next;                   // the byte it wants
    u64 since, upto;            // when it met a place that is not there, and what had been given out by then
};

enum logring_step { LOGRING_BYTE, LOGRING_LOST, LOGRING_WAIT, LOGRING_ALL };

// The next step towards `written`, which is looked at once for a pass: so a pass ends, however much is printed.
// BYTE: `*c`. LOST: `*lost` of them are gone. WAIT: one is not there yet, and may come. ALL: nothing is left.
// `hurry`: nobody is waited for.
enum logring_step logring_next(struct logring_reader *r, const u32 ring[LOGRING_PLACES], u64 written, u64 now_ns, bool hurry, char *c, u64 *lost);

// ---- the text

#define LOGSCREEN_CELL_W    8u
#define LOGSCREEN_CELL_H    16u
#define LOGSCREEN_COLS      160u
#define LOGSCREEN_LOG       32u         // lines, below the label
#define LOGSCREEN_LAST      12u         // lines at the bottom, for an extinction alone,
#define LOGSCREEN_LEFT      82u         // in two columns, the right one from here on; what is there each time fits into the left one and leaves a gap
#define LOGFONT_GLYPHS      96u
extern const u32 logfont[LOGFONT_GLYPHS][LOGSCREEN_CELL_H];

// Where a stream of bytes is in an escape sequence or in a character of more than one byte. All 0: in none.
struct logtext { u8 state, more, number; u16 length; };

// What a byte is to a line of text: a cell's content from ' ' to 0x7f, which is the box, or one of these.
// CLEAR is all of the screen or what scrolled off it (`ESC [ 2 J`, `ESC [ 3 J`), or the terminal's reset (`ESC c`): so a
// program takes away what nobody may read behind it. Another erasure goes by the cursor's place, which is not kept here.
enum { LOGTEXT_NOTHING = 0, LOGTEXT_LINE, LOGTEXT_RETURN, LOGTEXT_TAB, LOGTEXT_BACK, LOGTEXT_CLEAR };
u8 logtext_take(struct logtext *t, char c);

// ---- the picture

struct logpicture { volatile u32 *px; u32 pitch; };     // the first line; bytes from one to the next, a multiple of 4

struct logscreen {
    struct logpicture to;
    struct logring_reader at;
    struct logtext text;
    u32 top, row, col;                                  // which of `cell` is the first line; where the next one goes
    u64 missing;                                        // since the last byte that was there
    u8 cell[LOGSCREEN_LOG][LOGSCREEN_COLS], shown[LOGSCREEN_LOG][LOGSCREEN_COLS];
};

// Paints all of the picture: black, and the label. `s` begins at the ring's beginning.
void logscreen_begin(struct logscreen *s, struct logpicture to);

// Reads up to `written` and draws what changed. Whether a place is not there yet: then somebody has to look again,
// though nothing is printed. `hurry`: nobody is waited for, and what is not there is told as missing.
bool logscreen_turn(struct logscreen *s, const u32 ring[LOGRING_PLACES], u64 written, u64 now_ns, bool hurry);

// Bytes by their number, `to` not among them.
struct logspan { u64 from, to; };

// The last words of a kernel that ends, in the lines that are kept for them: `words`, but nothing of `without`, until the
// lines are full. It takes nothing from a logscreen, whose owner may be in the middle of a turn on another CPU, and waits
// for nobody.
void logscreen_last(struct logpicture to, const u32 ring[LOGRING_PLACES], struct logspan words, struct logspan without);

#endif
