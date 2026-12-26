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
#define HANDLE_BLOCK_SLOTS 128
#define HANDLE_MAGIC 77
#define T_E_BADF 9
#define T_E_INVAL 22
#define T_E_ACCES 13
#define T_E_BUSY 16
#define T_E_NOMEM 12
#define T_E_STALE 116
#define HANDLE_RESERVED 88
#define RIGHT_NONE 0u
#define HANDLE_DUP_TO_BUSY (-2)
enum kobj_kind {KOBJ_INVALID,KOBJ_PROCESS,KOBJ_SRV};
/* An object is a file here: what the comparison of a target reads of it stands in it. */
#define KOBJ_SPOOR KOBJ_PROCESS
#define Spoor Object
struct Object {atomic_int refs;u64 devno;struct {u64 path;} qid;};
struct file_ident {u64 devno,qid_path;};
/* The file that is the console: SYS_FSTAT marks its path. */
#define CONS_STAT_QID_FLAG (1ull<<41)
static const struct Object *console;
__attribute__((unused)) static bool spoor_is_console(struct Object *o){return o==console;}
struct Handle {int magic;enum kobj_kind kind;rights_t rights;void *obj;};
struct HandleTable {pthread_mutex_t lock;struct Handle slots[1024];bool flags[1024],nowait[1024];unsigned installs,joins;u32 held_pages,held_loose;bool missing[8];};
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
static void refuse_under_lock(void){assert(!locked);}
static u32 handle_limit(const struct Proc *p,const struct HandleTable *t){assert(p==&proc && t==&p->table);return 1024;}
static struct Handle *slot_at(struct HandleTable *t,int fd){assert(locked);return fd<0 || fd>=1024 || t->missing[fd/128]?0:&t->slots[fd];}
static struct Handle *live_at(struct HandleTable *t,int fd){struct Handle *s=slot_at(t,fd);return s && s->magic==HANDLE_MAGIC?s:0;}
/* The raw write of a number, and its making. `peer` names the same file: the slot that joins it is not the last to. */
static void slot_name_locked(struct HandleTable *t,int fd,enum kobj_kind k,rights_t r,void *o,bool cloexec,bool nowait,hidx_t peer){assert(locked && slot_at(t,fd) && (k==KOBJ_PROCESS || k==KOBJ_SRV) && o);if(peer>=0){assert(t->slots[peer].obj==o);t->joins++;g_joined=peer;}t->installs++;t->slots[fd]=(struct Handle){HANDLE_MAGIC,k,r,o};t->flags[fd]=cloexec;t->nowait[fd]=nowait;}
static void handle_fill_locked(struct HandleTable *t,int fd,enum kobj_kind k,rights_t r,void *o,bool cloexec,bool nowait,hidx_t peer){assert(k==KOBJ_PROCESS);slot_name_locked(t,fd,k,r,o,cloexec,nowait,peer);g_handle_allocated++;}
__attribute__((unused)) static void slot_clear_locked(struct HandleTable *t,int fd){assert(locked && slot_at(t,fd));t->slots[fd]=(struct Handle){0};t->flags[fd]=t->nowait[fd]=false;}
static void remove_slot(int fd);
static int grow_calls,grow_fails,grow_closes=-1;
static int table_grow(struct Proc *p,struct HandleTable *t,u32 b){assert(!locked && p==&proc && t==&p->table && t->missing[b]);grow_calls++;if(grow_fails)return -T_E_NOMEM;if(grow_closes>=0)remove_slot(grow_closes);spin_lock(&t->lock);t->missing[b]=false;spin_unlock(&t->lock);return 0;}
__attribute__((unused)) static bool nowait_get_locked(struct HandleTable *t,int fd){assert(locked);return t->nowait[fd];}
static atomic_int g_lock_hook_calls;
/* What a close does, in order: 1 the locks, 2 the last close, 3 the offers the slot had kept alive. */
static _Thread_local int step;
struct offer {int unused;};static struct offer ended;static atomic_int g_ended;
struct held_out {u32 pages;struct offer *ended;};
__attribute__((unused)) static void mycelium_release(struct offer *o){assert(!locked && o==&ended && step==2);step=3;atomic_fetch_add(&g_ended,1);}
static void lock_owners_on_close(struct HandleTable *t,enum kobj_kind k,void *o){assert(!locked && t==&proc.table && k==KOBJ_PROCESS);assert(atomic_load(&((struct Object*)o)->refs)>0);atomic_fetch_add(&g_lock_hook_calls,1);step=1;} /* outside the lock, before the release */
static int handle_fd_drop(struct HandleTable *t,enum kobj_kind k,void *o,bool heard){assert(!locked && t==&proc.table && k==KOBJ_PROCESS && o && !heard && step==1);step=2;return 0;} /* a replace hands the answer to no program */
/* Every file here costs one page, taken as its slot goes and given back only after the release. */
static _Thread_local int released,given;
/* The claim on what the object keeps in memory: named while the slot still holds the object, settled once, after its pages are back. */
struct retain_claim {void *unit;};static atomic_int g_named,g_owing;
__attribute__((unused)) static struct retain_claim handle_claim_name(const struct HandleTable *t,enum kobj_kind k,void *o){assert(!locked && t==&proc.table && k==KOBJ_PROCESS && step==1);assert(atomic_load(&((struct Object*)o)->refs)>0);atomic_fetch_add(&g_named,1);atomic_fetch_add(&g_owing,1);return (struct retain_claim){o};}
__attribute__((unused)) static void retain_settle(struct retain_claim *c){assert(!locked && c->unit && step==0 && given);c->unit=0;atomic_fetch_sub(&g_owing,1);}
static struct held_out held_leave_locked(struct HandleTable *t,hidx_t h){assert(locked && t->slots[h].magic==HANDLE_MAGIC);if(h==g_joined)return (struct held_out){0,0};t->held_pages++;t->held_loose++;released=given=0;return (struct held_out){1,&ended};}
__attribute__((unused)) static void held_uncharge_locked(struct HandleTable *t,u32 n){assert(locked && released && n==1 && t->held_pages>=n);t->held_pages-=n;given=1;}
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
 { /* a number whose block does not exist: made outside the lock, then everything is asked again */
   int r0=atomic_load(&objects[0].refs);unsigned i0=proc.table.installs;proc.table.missing[7]=true;
   grow_fails=1;assert(handle_dup_to_checked(&proc,1,900,false)==-T_E_NOMEM && handle_dup_to(&proc,1,900,false)==-T_E_NOMEM);
   assert(grow_calls==2 && atomic_load(&objects[0].refs)==r0 && proc.table.installs==i0);grow_fails=0;
   assert(handle_dup_to_checked(&proc,9,900,false)==-9 && grow_calls==2); // a closed source makes no block
   assert(handle_dup_to_checked(&proc,1,900,true)==900 && grow_calls==3 && proc.table.flags[900] && atomic_load(&objects[0].refs)==r0+1);
   remove_slot(900);proc.table.missing[7]=true;install(5,1);int r1=atomic_load(&objects[1].refs);grow_closes=5;
   assert(handle_dup_to_checked(&proc,5,900,false)==-9 && grow_calls==4 && !proc.table.slots[900].magic && atomic_load(&objects[1].refs)==r1-1);grow_closes=-1;
   g_handle_allocated--;}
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
 { /* only the file that is meant is replaced: a refusal takes no reference, makes no block and lets nothing go */
   objects[0].devno=objects[1].devno=5;objects[0].qid.path=70;objects[1].qid.path=71;install(6,1);
   int r0=atomic_load(&objects[0].refs),r1=atomic_load(&objects[1].refs),h0=atomic_load(&g_lock_hook_calls),g0=grow_calls;
   struct file_ident is={5,71},path={5,70},dev={6,71};
   for(int m=0;m<2;m++) for(int i=0;i<4;i++){
     int at=i==2?8:i==3?900:6;const struct file_ident *w=i==0?&path:i==1?&dev:&is;bool gone=proc.table.missing[7];if(i==3)proc.table.missing[7]=true;
     assert(handle_replace_expected(&proc,3,at,true,m,w)==-T_E_STALE);if(i==3)proc.table.missing[7]=gone;}
   proc.table.slots[6].kind=KOBJ_SRV;assert(handle_replace_expected(&proc,3,6,true,true,&is)==-T_E_STALE);proc.table.slots[6].kind=KOBJ_PROCESS;
   assert(handle_replace_expected(&proc,9,6,true,true,&is)==-9 && handle_replace_expected(&proc,3,3,true,true,&is)==-22);
   assert(grow_calls==g0 && atomic_load(&objects[0].refs)==r0 && atomic_load(&objects[1].refs)==r1 && atomic_load(&g_lock_hook_calls)==h0);
   assert(proc.table.slots[6].obj==&objects[1] && !proc.table.flags[6] && proc.table.slots[3].obj==&objects[0]);
   console=&objects[1];struct file_ident marked={5,71|CONS_STAT_QID_FLAG};
   assert(handle_replace_expected(&proc,3,6,true,true,&is)==-T_E_STALE && proc.table.slots[6].obj==&objects[1]);
   assert(handle_replace_expected(&proc,3,6,true,false,&marked)==6 && proc.table.slots[6].obj==&objects[0]);
   remove_slot(6);install(6,1);console=0;assert(handle_replace_expected(&proc,3,6,true,true,&marked)==-T_E_STALE);
   assert(handle_replace_expected(&proc,3,6,true,false,&is)==6 && proc.table.slots[6].obj==&objects[0] && proc.table.flags[6] && proc.table.slots[3].magic==HANDLE_MAGIC);
   assert(atomic_load(&objects[0].refs)==r0+1 && atomic_load(&objects[1].refs)==r1-1);
   assert(handle_replace_expected(&proc,3,6,false,true,&path)==6 && !proc.table.slots[3].magic && atomic_load(&objects[0].refs)==r0);
   assert(handle_move_to(&proc,6,3,false)==3);}
 pthread_t a,b;assert(!pthread_create(&a,0,reuse,0));assert(!pthread_create(&b,0,duplicate,0));assert(!pthread_join(a,0));assert(!pthread_join(b,0));
 for(int i=0;i<1024;i++) if(!proc.table.slots[i].magic) install(i,0);
 assert(handle_dup_to_checked(&proc,1,2,true)==2); // no free slots required
 for(int i=0;i<1024;i++)remove_slot(i);
 assert(atomic_load(&objects[0].refs)==0 && atomic_load(&objects[1].refs)==0);
 assert(proc.table.held_pages==0 && proc.table.held_loose==0 && proc.table.joins>0);
 assert(atomic_load(&g_ended)==atomic_load(&g_lock_hook_calls));
 assert(atomic_load(&g_named)==atomic_load(&g_lock_hook_calls) && atomic_load(&g_owing)==0);
 puts("PASS actual target replacement, move and expected target: rights, flags, errors, references, full table, 20000 concurrent close/reuse iterations");
}
