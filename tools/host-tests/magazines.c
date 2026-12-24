// Host model of the per-CPU magazines under ThreadSanitizer. The bodies and
// structs are mm/magazines.{c,h}'s own, extracted by tools/test-magazines.py.
// Shims supply what the kernel would: a page, a mutex-backed zone (the real
// buddy takes zone->lock), a thread-local CPU id (each thread IS a CPU) and
// spinlocks. spin_lock_irqsave(NULL) is an IRQ mask, which excludes nothing
// running on a peer CPU, so its model is no exclusion; only a real lock
// argument excludes. Not a model of ARM weak memory or of guest timing.
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define NCPUS 4
#define PG_KERNEL 0x4u
/* MAGAZINE_DEFINES */
typedef uint32_t u32;
typedef int irq_state_t;
typedef struct { pthread_mutex_t m; } spin_lock_t;
// Inline (and a macro for init, which -Wunused-function still reports when
// inline) so a body that no longer takes one of them (a mutant, an older
// magazines.c) still builds under -Werror.
#define spin_lock_init(l) ((void)pthread_mutex_init(&(l)->m,NULL))
static inline void spin_lock(spin_lock_t *l) {pthread_mutex_lock(&l->m);}
static inline void spin_unlock(spin_lock_t *l) {pthread_mutex_unlock(&l->m);}
static inline irq_state_t spin_lock_irqsave(spin_lock_t *l) {if(l)spin_lock(l);return 0;}
static inline void spin_unlock_irqrestore(spin_lock_t *l,irq_state_t s) {(void)s;if(l)spin_unlock(l);}
struct page { struct page *next,*prev; unsigned order,flags,refcount; int id; };
/* MAGAZINE_STRUCTS */
struct percpu_data g_percpu[NCPUS];
// The #807 count guard extincts in the kernel; here it counts.
static int g_guard;
#define ASSERT_OR_DIE(c,m) do { if(!(c)) __atomic_fetch_add(&g_guard,1,__ATOMIC_RELAXED); } while (0)
#define POOL 512
struct zone { pthread_mutex_t lock; struct page *free[POOL]; int nfree; } g_zone0;
static struct page g_pages[POOL];
static int g_alias,g_double_free;
static bool zone_holds(struct page *p) {
    for(int i=0;i<g_zone0.nfree;i++) if(g_zone0.free[i]==p) return true;
    return false;
}
static void buddy_free(struct zone *z,struct page *p,unsigned order) {
    (void)order;pthread_mutex_lock(&z->lock);
    if(zone_holds(p))__atomic_fetch_add(&g_double_free,1,__ATOMIC_RELAXED);
    else if(z->nfree<POOL)z->free[z->nfree++]=p;
    pthread_mutex_unlock(&z->lock);
}
static struct page *buddy_alloc(struct zone *z,unsigned order) {
    (void)order;struct page *p=NULL;pthread_mutex_lock(&z->lock);
    if(z->nfree>0)p=z->free[--z->nfree];
    pthread_mutex_unlock(&z->lock);return p;
}
static _Thread_local int t_cpu;
static unsigned smp_cpu_idx_self(void) {return (unsigned)t_cpu;}
/* MAGAZINE_BODIES */
static int g_iters=4000,g_pool=POOL,g_refused;
// alloc_pages and free_pages (mm/phys.c), without the zeroing. An older magazines.c has no last try.
#ifndef NO_LAST_TRY
#define LAST_TRY(o) mag_alloc_last(o)
#else
#define LAST_TRY(o) NULL
#endif
static struct page *page_get(void) {
    struct page *p=mag_alloc(0);
    if(!p)p=buddy_alloc(&g_zone0,0);
    if(!p)p=LAST_TRY(0);
    return p;
}
static void page_put(struct page *p) {if(!mag_free(p,0))buddy_free(&g_zone0,p,0);}
// An owner works its own sets through the real fast path, holding up to 24
// pages at once so refill (count 0) and drain-on-full (count 16) both run.
// A page just handed out must not also be in the zone: that is two owners. With a zone of 72
// pages, the most that three owners can hold, whoever asks holds less than his 24, so a page is
// free somewhere and nobody may be refused.
static void *owner(void *arg) {
    t_cpu=(int)(long)arg;struct page *held[24];
    for(int i=0;i<g_iters;i++) {
        int n=1+(i*7+t_cpu)%24,k=0;
        while(k<n) {
            struct page *p=page_get();if(!p){__atomic_fetch_add(&g_refused,1,__ATOMIC_RELAXED);break;}
            pthread_mutex_lock(&g_zone0.lock);
            if(zone_holds(p))__atomic_fetch_add(&g_alias,1,__ATOMIC_RELAXED);
            pthread_mutex_unlock(&g_zone0.lock);
            held[k++]=p;
        }
        while(k)page_put(held[--k]);
    }
    return NULL;
}
static void *drainer(void *arg) {
    t_cpu=(int)(long)arg;
    for(int i=0;i<g_iters;i++)magazines_drain_all();
    return NULL;
}
int main(int argc,char **argv) {
    if(argc>1)g_iters=atoi(argv[1]);
    if(argc>2)g_pool=atoi(argv[2]);
    memset(g_percpu,0,sizeof g_percpu);magazines_init();
    pthread_mutex_init(&g_zone0.lock,NULL);
    for(int i=0;i<g_pool;i++){g_pages[i].id=i;g_zone0.free[g_zone0.nfree++]=&g_pages[i];}
    pthread_t t[NCPUS];
    for(long c=0;c<NCPUS-1;c++)pthread_create(&t[c],NULL,owner,(void *)c);
    pthread_create(&t[NCPUS-1],NULL,drainer,(void *)(long)(NCPUS-1));
    for(int c=0;c<NCPUS;c++)pthread_join(t[c],NULL);
    // Conservation: after a final drain every page is in the zone exactly once.
    magazines_drain_all();
    int seen[POOL]={0},dup=0;
    for(int i=0;i<g_zone0.nfree;i++)if(seen[g_zone0.free[i]->id]++)dup++;
    printf("summary iters=%d alias=%d double_free=%d guard=%d zone=%d/%d dup=%d refused=%d\n",
           g_iters,g_alias,g_double_free,g_guard,g_zone0.nfree,g_pool,dup,g_refused);
    return g_alias||g_double_free||g_guard||dup||g_zone0.nfree!=g_pool ? 3 : g_refused ? 4 : 0;
}
