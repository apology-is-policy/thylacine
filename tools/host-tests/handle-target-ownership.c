/* Actual kernel replacement body, pthread lock and bounded reference owners.
 * This checks publication/release ordering, not the real KObj release hooks. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sched.h>
typedef uint64_t u64;typedef uint32_t u32;typedef int hidx_t;typedef unsigned rights_t;
#define PROC_HANDLE_MAX 1024
#define HANDLE_MAGIC 77
#define T_E_BADF 9
#define T_E_INVAL 22
#define T_E_ACCES 13
#define T_E_BUSY 16
#define HANDLE_RESERVED 88
#define RIGHT_NONE 0u
#define HANDLE_DUP_TO_BUSY (-2)
enum kobj_kind {KOBJ_INVALID,KOBJ_PROCESS,KOBJ_SRV};
struct Object {atomic_int refs;};
struct Handle {int magic;enum kobj_kind kind;rights_t rights;void *obj;};
struct HandleTable {pthread_mutex_t lock;struct Handle slots[1024];bool flags[1024],nowait[1024];unsigned installs,joins;u32 held_pages,held_loose;};
struct Proc {struct HandleTable table;};
static struct Proc proc;static struct Object objects[2];
static u64 g_handle_allocated,g_handle_freed;
static _Thread_local int locked;
static _Thread_local int g_joined=-1; /* in this hold, the slot another one joined: it is not the last to name its file */
static atomic_int stop;
static void spin_lock(pthread_mutex_t *m){assert(!locked);assert(!pthread_mutex_lock(m));locked=1;g_joined=-1;}
static void spin_unlock(pthread_mutex_t *m){assert(locked);locked=0;assert(!pthread_mutex_unlock(m));}
static struct HandleTable *proc_handles_or_extinct(struct Proc *p){assert(p);return &p->table;}
static bool handle_slot_may_alias(struct Handle *s){assert(locked);return s->kind==KOBJ_PROCESS;}
static void handle_acquire_obj(enum kobj_kind k,void *o){assert(locked && k==KOBJ_PROCESS);atomic_fetch_add(&((struct Object*)o)->refs,1);}
static int handle_release_obj(enum kobj_kind k,void *o){assert(!locked && k==KOBJ_PROCESS);assert(atomic_fetch_sub(&((struct Object*)o)->refs,1)>0);return 0;}
static void cloexec_set_locked(struct HandleTable *t,int fd,bool v){assert(locked);t->flags[fd]=v;}
static void nowait_set_locked(struct HandleTable *t,int fd,bool v){assert(locked);t->nowait[fd]=v;}
__attribute__((unused)) static bool nowait_get_locked(struct HandleTable *t,int fd){assert(locked);return t->nowait[fd];}
static atomic_int g_lock_hook_calls;
/* What a close does, in order: 1 the locks, 2 the last close, 3 the offers the slot had kept alive. */
static _Thread_local int step;
struct offer {int unused;};static struct offer ended;static atomic_int g_ended;
struct held_out {u32 pages;struct offer *ended;};
__attribute__((unused)) static void mycelium_release(struct offer *o){assert(!locked && o==&ended && step==2);step=3;atomic_fetch_add(&g_ended,1);}
static void lock_owners_on_close(struct HandleTable *t,enum kobj_kind k,void *o){assert(!locked && t==&proc.table && k==KOBJ_PROCESS);assert(atomic_load(&((struct Object*)o)->refs)>0);atomic_fetch_add(&g_lock_hook_calls,1);step=1;} /* outside the lock, before the release */
static void handle_fd_count(enum kobj_kind k,void *o){assert(locked && k==KOBJ_PROCESS && o);}
static int handle_fd_drop(struct HandleTable *t,enum kobj_kind k,void *o,bool heard){assert(!locked && t==&proc.table && k==KOBJ_PROCESS && o && !heard && step==1);step=2;return 0;} /* a replace hands the answer to no program */
/* Every file here costs one page, taken as its slot goes and given back only after the release. */
static _Thread_local int released;
__attribute__((unused)) static void ring_join_locked(struct HandleTable *t,hidx_t h,hidx_t peer){assert(locked && t->slots[h].obj==t->slots[peer].obj);t->joins++;g_joined=peer;}
static struct held_out held_leave_locked(struct HandleTable *t,hidx_t h){assert(locked && t->slots[h].magic==HANDLE_MAGIC);if(h==g_joined)return (struct held_out){0,0};t->held_pages++;t->held_loose++;released=0;return (struct held_out){1,&ended};}
__attribute__((unused)) static void held_uncharge_locked(struct HandleTable *t,u32 n){assert(locked && released && n==1 && t->held_pages>=n);t->held_pages-=n;}
static void table_lock(struct HandleTable *t){spin_lock(&t->lock);}
static int handle_release_owner(enum kobj_kind k,void *o){assert(step==3);step=0;released=1;return handle_release_obj(k,o);}
static _Thread_local int g_noted=-1,g_from=-1; /* the last number a walk was told of, in place already and still under the lock, and the one it comes from */
__attribute__((unused)) static void lock_walks_note_locked(struct HandleTable *t,int from,int slot,enum kobj_kind k,void *o){assert(locked && t->slots[slot].magic==HANDLE_MAGIC && t->slots[slot].kind==k && t->slots[slot].obj==o);g_from=from;g_noted=slot;}
#include "target-under-test.c"
static void install(int fd,int object){spin_lock(&proc.table.lock);assert(!proc.table.slots[fd].magic);proc.table.slots[fd]=(struct Handle){HANDLE_MAGIC,KOBJ_PROCESS,4,&objects[object]};handle_acquire_obj(KOBJ_PROCESS,&objects[object]);spin_unlock(&proc.table.lock);}
static void remove_slot(int fd){spin_lock(&proc.table.lock);struct Handle h=proc.table.slots[fd];proc.table.slots[fd].magic=0;spin_unlock(&proc.table.lock);if(h.magic)handle_release_obj(h.kind,h.obj);}
static void *reuse(void *unused){(void)unused;for(int i=0;i<20000;i++){remove_slot(1);install(1,i&1);}atomic_store(&stop,1);return 0;}
static void *duplicate(void *unused){(void)unused;do{int v=handle_dup_to_checked(&proc,1,2,true);assert(v==2 || v==-9);spin_lock(&proc.table.lock);assert(proc.table.slots[2].magic==HANDLE_MAGIC && proc.table.slots[2].rights==4);spin_unlock(&proc.table.lock);}while(!atomic_load(&stop));return 0;}
int main(void){
 assert(!pthread_mutex_init(&proc.table.lock,0));install(1,0);install(2,1);
 assert(handle_dup_to_checked(&proc,1,2,true)==2 && proc.table.flags[2] && g_noted==2 && g_from==1);
 assert(atomic_load(&objects[0].refs)==2 && atomic_load(&objects[1].refs)==0);
 assert(g_handle_allocated==1 && g_handle_freed==1 && atomic_load(&g_lock_hook_calls)==1);
 proc.table.nowait[1]=true;
 assert(handle_dup_to_checked(&proc,1,2,false)==2 && !proc.table.flags[2] && proc.table.nowait[2]);
 proc.table.nowait[1]=false;
 assert(handle_dup_to_checked(&proc,1,2,false)==2 && !proc.table.nowait[2]);
 { /* a number a call holds: refused by name, nothing taken, and the wrapper keeps the name */
   int r0=atomic_load(&objects[0].refs);proc.table.slots[3].magic=HANDLE_RESERVED;
   assert(handle_dup_to_checked(&proc,1,3,false)==-T_E_BUSY && proc.table.slots[3].magic==HANDLE_RESERVED);
   assert(handle_dup_to(&proc,1,3,false)==HANDLE_DUP_TO_BUSY && atomic_load(&objects[0].refs)==r0);
   proc.table.slots[3].magic=0;assert(handle_dup_to(&proc,9,8,false)==-1 && atomic_load(&objects[0].refs)==r0);}
 assert(atomic_load(&objects[0].refs)==2); // same object replacement balanced
 assert(handle_dup_to_checked(&proc,1,3,true)==3 && proc.table.flags[3]);
 assert(g_handle_allocated-g_handle_freed==1);
 assert(handle_dup_to_checked(&proc,9,2,true)==-9 && !proc.table.flags[2]);
 assert(handle_dup_to_checked(&proc,1,1,true)==-22);
 assert(handle_dup_to_checked(&proc,-1,2,0)==-9);
 assert(handle_dup_to_checked(&proc,1,1024,0)==-9);
 spin_lock(&proc.table.lock);proc.table.slots[1].kind=KOBJ_SRV;spin_unlock(&proc.table.lock);
 assert(handle_dup_to_checked(&proc,1,2,true)==-13 && !proc.table.flags[2]);
 spin_lock(&proc.table.lock);proc.table.slots[1].kind=KOBJ_PROCESS;spin_unlock(&proc.table.lock);
 assert(handle_dup_to(&proc,9,2,true)==-1);
 { /* a move: the same reference at another number, the source free and unflagged, the occupant released, no kind refused, no page given back */
   int r0=atomic_load(&objects[0].refs),h0=atomic_load(&g_lock_hook_calls);u64 live=g_handle_allocated-g_handle_freed;
   u32 p0=proc.table.held_pages;proc.table.flags[3]=proc.table.nowait[3]=true;assert(handle_move_to(&proc,3,5,false)==5 && !proc.table.flags[5] && g_noted==5 && g_from==3);
   assert(proc.table.nowait[5] && !proc.table.nowait[3] && proc.table.held_pages==p0);proc.table.nowait[5]=false;
   assert(!proc.table.slots[3].magic && !proc.table.slots[3].obj && !proc.table.flags[3] && proc.table.slots[5].obj==&objects[0] && proc.table.slots[5].rights==4);
   assert(atomic_load(&objects[0].refs)==r0 && g_handle_allocated-g_handle_freed==live && atomic_load(&g_lock_hook_calls)==h0);
   install(3,1);assert(handle_move_to(&proc,5,3,true)==3 && proc.table.flags[3] && !proc.table.slots[5].magic);
   assert(atomic_load(&objects[1].refs)==0 && atomic_load(&objects[0].refs)==r0 && g_handle_allocated-g_handle_freed==live-1 && atomic_load(&g_lock_hook_calls)==h0+1);
   proc.table.slots[3].kind=KOBJ_SRV;assert(handle_move_to(&proc,3,5,false)==5 && proc.table.slots[5].kind==KOBJ_SRV);
   proc.table.slots[3].magic=HANDLE_RESERVED;assert(handle_move_to(&proc,5,3,false)==-T_E_BUSY && proc.table.slots[5].magic==HANDLE_MAGIC);proc.table.slots[3].magic=0;
   assert(handle_move_to(&proc,5,5,false)==-22 && handle_move_to(&proc,9,5,false)==-9 && handle_move_to(&proc,5,1024,false)==-9 && handle_move_to(&proc,-1,5,false)==-9);
   assert(proc.table.slots[5].magic==HANDLE_MAGIC);assert(handle_move_to(&proc,5,3,false)==3);proc.table.slots[3].kind=KOBJ_PROCESS;}
 pthread_t a,b;assert(!pthread_create(&a,0,reuse,0));assert(!pthread_create(&b,0,duplicate,0));assert(!pthread_join(a,0));assert(!pthread_join(b,0));
 for(int i=0;i<1024;i++) if(!proc.table.slots[i].magic) install(i,0);
 assert(handle_dup_to_checked(&proc,1,2,true)==2); // no free slots required
 for(int i=0;i<1024;i++)remove_slot(i);
 assert(atomic_load(&objects[0].refs)==0 && atomic_load(&objects[1].refs)==0);
 assert(proc.table.held_pages==0 && proc.table.held_loose==0 && proc.table.joins>0);
 assert(atomic_load(&g_ended)==atomic_load(&g_lock_hook_calls));
 puts("PASS actual target replacement and move: rights, flags, errors, references, full table, 20000 concurrent close/reuse iterations");
}
