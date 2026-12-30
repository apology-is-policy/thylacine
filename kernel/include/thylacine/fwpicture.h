// A picture on a monitor, asked of a Raspberry Pi's firmware: the questions and what an answer has to pass.
// docs/BOARD-SCREEN-DESIGN.md 4. No register and no map in here; whoever asks brings them.
#ifndef THYLACINE_FWPICTURE_H
#define THYLACINE_FWPICTURE_H

#include <thylacine/types.h>

#define FWP_WIDTH   1280u
#define FWP_HEIGHT  720u
#define FWP_WORDS   64u         // of the page that the questions lie in; it begins at a multiple of 16

// How it ended. After LOST and UNKNOWN the page and the mailbox are the firmware's for good.
enum fwp_end {
    FWP_PICTURE,                // there is one, and it passed
    FWP_NONE,                   // none, and nothing is left open: the mailbox is free for the next one
    FWP_LOST,                   // a question that changes nothing has no good answer
    FWP_UNKNOWN,                // nobody can say what the monitor shows
};

struct fwp_mail {
    u32  (*get)(u32 at);                    // the mailbox's registers
    void (*set)(u32 at, u32 value);
    void (*handed_over)(void);              // what is in the page is there for the firmware before the next register is written
    void (*taken_back)(void);               // what is read from the page from here on is not older than the last register that was read
    u64  (*now)(void);                      // nanoseconds, never back
    void (*pause)(u64 ns);
    bool (*is_ram)(u64 pa, u64 size);       // whether any of it is memory that the tree gives us
    bool (*is_kept)(u64 pa, u64 size);      // whether any of it is reserved by the tree
    volatile u32 *page;
    u32 page_bus;                           // where the page lies for the firmware
    u32 ram_bus;                            // the one window in which its devices reach RAM: from here,
    u64 ram_pa, ram_size;                   // to there, so long
};

struct fwp_picture {
    u64 pa;                                 // of the first line
    u32 pitch;                              // bytes from one line to the next, at least FWP_WIDTH * 2
    u32 size;                               // bytes of all that the firmware gave, the lines among them
};

// `why` says what was wrong, or 0. The picture is written only with FWP_PICTURE.
enum fwp_end fwp_ask(const struct fwp_mail *m, struct fwp_picture *out, const char **why);

// The picture of an fwp_ask that gave one is not wanted after all. NONE, or UNKNOWN.
enum fwp_end fwp_give_back(const struct fwp_mail *m);

#endif
