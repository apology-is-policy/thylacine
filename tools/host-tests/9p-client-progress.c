#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define THYLACINE_SPINLOCK_H
#include <thylacine/types.h>
#include <thylacine/extinction.h>
#include <thylacine/page.h>
typedef struct { int held; } spin_lock_t;
#define SPIN_LOCK_INIT ((spin_lock_t){0})
static void spin_lock_init(spin_lock_t *l) { l->held=0; }
static void spin_lock(spin_lock_t *l) { if(l->held)abort();l->held=1; }
static void spin_unlock(spin_lock_t *l) { if(!l->held)abort();l->held=0; }
#include <thylacine/9p_client.h>
#define PRINCIPAL_INVALID 0u /* proc.h, which this fixture stands in for */
#define CLIENT_UNLOCK_RET(c, rc) do {client_unlock(c);return(rc);}while(0)
// Host doubles of the kernel allocator and panic, with external linkage: the
// real 9p_session.c grows its tag table through kmalloc (KP_ZERO honoured) and
// frees it at destroy, so its storage is owned and leak-checked here too.
static void *allocations[128];
void *kmalloc(size_t n,unsigned flags) {
    for(unsigned i=0;i<128;i++) if(!allocations[i]) return allocations[i]=(flags&KP_ZERO)?calloc(1,n):malloc(n);
    fputs("fixture allocation table full\n",stderr);exit(1);
}
void kfree(void *p) {
    if(!p)return;
    for(unsigned i=0;i<128;i++) if(allocations[i]==p) {allocations[i]=NULL;free(p);return;}
    fputs("free without allocator ownership\n",stderr);exit(1);
}
// The user pool, for a session that uses it: the same memory here.
struct MemoryAccount *account_current_or(struct MemoryAccount *behind) { return behind; }
bool account_limited(const struct MemoryAccount *a, unsigned cls) { (void)a; (void)cls; return false; }
void *alloc_user_bytes_asking(struct MemoryAccount *a, size_t bytes, unsigned flags, bool exempt) { (void)a; (void)bytes; (void)flags; (void)exempt; return NULL; }
void *alloc_user_bytes(struct MemoryAccount *a, size_t bytes, unsigned flags, bool spare, bool exempt) { (void)a; (void)spare; (void)exempt; return kmalloc(bytes, flags); }
void free_user_bytes(void *at, size_t bytes) { (void)bytes; if (at) kfree(at); }
void extinction(const char *msg) { fprintf(stderr,"extinction: %s\n",msg);exit(1); }
void larder_init(struct larder *l) { memset(l,0,sizeof(*l)); }
void larder_destroy(struct larder *l) { (void)l; }
void fid_payer_uncharge_slot(void *payer,bool share) { (void)payer;(void)share; }
void poll_waiter_list_init(struct poll_waiter_list *l) { memset(l,0,sizeof(*l)); }
void poll_waiter_list_wake(struct poll_waiter_list *l) { (void)l; }
void poll_deferred_init(struct poll_deferred *d, struct poll_waiter_list *l,
                        const struct poll_defer_ops *ops, void *owner) {
    (void)d;(void)l;(void)ops;(void)owner;
}
void poll_defer_enter(void) { }
void poll_defer_exit(void) { }
void poll_wake_deferred(struct poll_deferred *d) { (void)d; }
void poll_deferred_await(struct poll_deferred *d) { (void)d; }
int wakeup(struct Rendez *r) { (void)r; return 0; }
void larder_forget_all(struct larder *l) { (void)l; }
static int client_run(struct p9_client *c,size_t n,struct p9_dispatch_result *r) {
    (void)c;(void)n;(void)r;fputs("blocking engine reached\n",stderr);exit(1);
}
static int client_run_ex(struct p9_client *c,size_t n,struct p9_dispatch_result *r,const struct p9_reply_into *into) {
    (void)into;return client_run(c,n,r);
}
// A sync op's wait for a tag and for room is the same blocking engine (sleep, reader
// election); client_await_frame_locked reaches it only when one of them is missing.
static enum p9_grow client_grow_class(void) { return P9_GROW_RECLAIM; }
static struct Thread *current_thread(void) { return NULL; }
static u64 timer_now_ns(void) { return 0; }
static bool client_self_dying(void) { return false; }
static bool client_stop_pending(struct Thread *t) { (void)t; return false; }
static bool client_stop_came(struct Thread *t) { return client_stop_pending(t); }
static int client_debug_stop_park(struct p9_client *c,struct p9_rpc *rpc) { (void)c;(void)rpc; return 0; }
static void client_pump_or_park_locked(struct p9_client *c,struct p9_rpc *rpc,size_t room,u64 again) {
    (void)c;(void)rpc;(void)room;(void)again;fputs("blocking engine reached\n",stderr);exit(1);
}
// The ring's reader refuses a client that is driven by progress calls, as this one is.
int p9_client_reader_pump_ready(struct p9_client *c) {
    if (!c->progress) { fputs("blocking engine reached\n",stderr); exit(1); }
    return -P9_E_INVAL;
}
/* The console's half: the line about a frame that nobody waits for. */
static bool say_ownerless(u32 tag, u32 type, u64 orphans) { (void)tag; (void)type; (void)orphans; return true; }
static bool say_share_kept(u64 share_id) { (void)share_id; return true; }
/* ACTUAL_CLIENT */
#include "private_client_fixture.h"
int main(void) {
    static struct pc_fixture storage;
    const char *err=private_client_fixture_run(&storage);
    if(err){fprintf(stderr,"FAIL: %s\n",err);return 1;}
    for(unsigned i=0;i<128;i++) if(allocations[i]) { fputs("leaked client storage\n",stderr);return 1; }
    puts("PASS actual private client partial TX/RX, duplex, cancellation and malformed peer");return 0;
}
