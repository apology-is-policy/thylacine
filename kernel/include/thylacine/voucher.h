// Allocation vouchers, docs/SHARED-MEMORY-ACCOUNTING.md sections 5 and 13: a client sets
// pages of its own account aside, and the server at the other end of one connection may
// allocate from them and from nothing else of the client's.
//
// A voucher belongs to its connection and has no handle: what names it is its number, sent
// in band. Its pages stay reserved on the payer's chain until they are spent or given back,
// so nobody else can take them in between.
#ifndef THYLACINE_VOUCHER_H
#define THYLACINE_VOUCHER_H

#include <thylacine/spinlock.h>
#include <thylacine/types.h>

struct MemoryAccount;
struct page;
struct voucher;

// A program that makes vouchers, from its first one to its exit or exec, and what it has set
// aside on every connection together: left in its vouchers or drawn from them and not yet
// spent. A call that draws may outlive the program, so it holds a reference.
struct voucher_maker;

// The second bounds what a connection costs the kernel, and the first leaves room for others
// beside a program that forgets to close. Neither holds against one that forks: its children
// count for themselves, and can fill a connection that a session's programs share.
#define VOUCHERS_PER_MAKER 8u
#define VOUCHERS_PER_LIST  64u

// A program that no budget binds (proc_resource_exempt), whom the pool does not refuse either.
#define VOUCHER_EXEMPT (~0ull)

// The vouchers of one connection. Zeroed is empty. The lock is a leaf, and is never held
// together with the account tree's.
struct voucher_list {
    spin_lock_t     lock;
    u32             n;
    bool            closed;     // the connection is gone; nothing enters again
    struct voucher *head;
};

// Pages drawn from a voucher and not yet spent. They are the call's: no close reaches them.
struct funding {
    struct MemoryAccount *account;      // holds a reference; NULL for none
    struct voucher_maker *maker;        // holds one too
    u64                   pages;
    u64                   id;
    u32                   cls;
};

void voucher_init(void);                // after account_init

struct voucher_maker *voucher_maker_new(void);      // one reference; NULL for want of memory
void voucher_maker_unref(struct voucher_maker *m);

// `pages` of `cls` set aside on a's chain, and out of the pool, for whoever serves the
// connection. The maker may have `most` pages set aside at once, or VOUCHER_EXEMPT: the account
// bounds what is paid for, and this what one program can keep from everybody else for nothing.
// 0 and the number, never 0; -T_E_NOMEM, also past `most` or when an account on the chain or
// the pool has no room; -T_E_AGAIN while there is no
// random source; -T_E_NOSPC past a bound; -T_E_PIPE once the connection is gone.
int voucher_make(struct voucher_list *l, struct MemoryAccount *a, struct voucher_maker *maker,
                 u64 most, u32 cls, u64 pages, u64 *id);
// All of `pages` or none of them. -T_E_STALE for a number that names nothing here, or not
// this class; -T_E_NOMEM when less is left, which *left then says.
int voucher_draw(struct voucher_list *l, u64 id, u32 cls, u64 pages, struct funding *f,
                 u64 *left);
// A block made with drawn pages: the payer's from here on, until it is freed. It cannot
// fail, so an allocation of several blocks spends when it has them all.
void funding_spend(struct funding *f, struct page *head);
// The end of every draw. What was not spent goes back to the voucher, or to the account
// when the voucher has ended meanwhile.
void funding_end(struct funding *f, struct voucher_list *l);

// -T_E_STALE unless `id` is here and a's.
int  voucher_close(struct voucher_list *l, u64 id, const struct MemoryAccount *a);
// The connection is gone: every voucher ends, and none is made here again.
void voucher_list_close(struct voucher_list *l);
// The maker is gone. For a walk over many lists under a lock of the caller's: what is taken
// off is added to *gone, for vouchers_end after that lock.
void voucher_take_maker(struct voucher_list *l, const struct voucher_maker *maker,
                        struct voucher **gone);
void vouchers_end(struct voucher *gone);

#ifdef KERNEL_TESTS
u64 voucher_live_for_test(void);
u64 voucher_makers_live_for_test(void);
u64 voucher_maker_pages_for_test(const struct voucher_maker *m);
#endif

#endif // THYLACINE_VOUCHER_H
