// Offer and claim: how an open file crosses between processes that are connected
// already (I-4; ARCH 18.6; docs/BROWSER-IPC-DESIGN.md section 6).
//
// A holder of one end of a connection offers a group of files on it; the group
// waits until a holder of the other end claims it. Backs SYS_OFFER and SYS_CLAIM.
//
//   - A waiting offer holds one reference and one descriptor's count of each of its
//     files. It ends exactly once, by whoever takes it off its box: a claim, a drop,
//     its maker's table letting go of the maker's end, or the close of the end it
//     waits at. mycelium_release then gives back what it held.
//   - Its maker pays for its files as for those in its own table (struct offered),
//     until that release is over; a claimer pays from before it begins.
//   - Release works from a list and never recurses: a program chooses how long a
//     chain of ends waiting inside each other is.
//
// Locks: a handle table's, then a box's. The box's is a leaf. Never two tables'.

#ifndef THYLACINE_MYCELIUM_H
#define THYLACINE_MYCELIUM_H

#include <thylacine/handle.h>
#include <thylacine/spinlock.h>
#include <thylacine/types.h>

struct Proc;
struct Spoor;
struct offer;
struct t_claim_file;

#define OFFER_WAITING_MAX  1024u    // files waiting at one end
#define OFFER_MADE_MAX     65536u   // files in all the offers of one table: a bound
                                    // on the records, which no limit counts

// What waits at the two ends of one connection, kept by the Dev that has it
// (Dev.offers). Zeroed is empty.
struct offer_box {
    spin_lock_t    lock;
    bool           closed[2];
    u32            files[2];    // in the offers waiting at end i
    u64            last;        // the number given out last; none is used twice
    struct offer  *waiting[2];  // what a holder of end i may claim, oldest first
    struct offer **tail[2];     // where the next one goes; NULL while none waits
};

// A file that offers made by one handle table name, however many: the table pays
// for it once, together with its own slots.
struct offered {
    struct offered *next;
    struct Spoor   *c;
    u32             refs;       // files of its waiting offers that are c
    bool            loose;      // no slot names c: its pages are in held_loose
};

// Bring up the subsystem. Called from kernel/main.c before hypha_init.
void mycelium_init(void);

// Offers f[i].h, i < n, on p's end `end`, with f[i].rights to pass on. The number,
// which is positive, or a negative errno with nothing changed.
s64 mycelium_offer(struct Proc *p, hidx_t end, const struct handle_file *f, u32 n);

// Claims offer `number`, waiting at p's end `end`, whose n files must be what w says
// is accepted. 0 with the new handles in w and in `got`, each with a reference the
// caller drops. -T_E_INVAL with *told when a file is something else: w says what
// they are. Any other negative errno leaves w alone. The offer waits on after every
// refusal.
s64 mycelium_claim(struct Proc *p, hidx_t end, u64 number, struct t_claim_file *w,
                   u32 n, bool cloexec, struct Spoor **got, bool *told);

// Ends offer `number`: one that waits at p's end, or that p made on it.
s64 mycelium_drop(struct Proc *p, hidx_t end, u64 number);

// Closes end `side` of a box. What waited there is the caller's to release; a second
// call finds nothing.
struct offer *offer_box_shut(struct offer_box *b, u32 side);

// t is about to have no slot that names c, under t's lock: what it had offered on c,
// off its box and the caller's to release. NULL unless c is an end with offers of t's.
struct offer *mycelium_left_locked(struct HandleTable *t, struct Spoor *c);

// Gives back everything a list of offers held. May sleep: under no lock.
void mycelium_release(struct offer *list);

// t's record of c in its own offers, or NULL. Under t's lock.
struct offered *offered_find_locked(const struct HandleTable *t, const struct Spoor *c);

#ifdef KERNEL_TESTS
// Offers and their files that exist now.
u64 mycelium_offers_live(void);
u64 mycelium_files_live(void);
// Refuse the `nth` allocation from now; 0 refuses none. What was left of the count.
u32 mycelium_fail_alloc_for_test(u32 nth);
// Runs fn(arg) once, on p's next claim, between its two looks at the offer: a peer's turn
// in that window. NULL for p disarms it.
void mycelium_looked_hook_for_test(struct Proc *p, void (*fn)(void *), void *arg);
#endif

#endif  // THYLACINE_MYCELIUM_H
