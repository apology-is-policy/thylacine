// Host model of the per-CPU magazines under ThreadSanitizer. The bodies and
// structs are mm/magazines.{c,h}'s own, extracted by tools/test-magazines.py, as are the page flags
// and page_becomes of page.h.
// Shims supply what the kernel would: a page, a mutex-backed zone (the real
// buddy takes zone->lock), a thread-local CPU id (each thread IS a CPU) and
// spinlocks. spin_lock_irqsave(NULL) is an IRQ mask, which excludes nothing
// running on a peer CPU, so its model is no exclusion; only a real lock
// argument excludes. Not a model of ARM weak memory or of guest timing.
#include <pthread.h>
#include <sched.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define NCPUS 4
#define MAX_ORDER 18
/* PAGE_FLAGS */
/* MAGAZINE_DEFINES */
typedef uint32_t u32;
typedef uint64_t u64;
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
/* PAGE_BECOMES */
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
// In a zone that runs short: a pause of random length where a peer has to get in between.
static int g_short_zone;
static _Thread_local uint32_t t_rand;
static unsigned dice(unsigned n) {t_rand=t_rand*1664525u+1013904223u;return (t_rand>>16)%n;}
static void jitter(void) {
    if(!g_short_zone)return;
    unsigned d=dice(8);
    if(d==0)sched_yield();
    else for(volatile unsigned i=dice(200u<<(d&3));i>0;i--){}
}
// What a peer does between a last try's drain and its look at the zone; once.
static void (*g_gap)(void);
static struct page *buddy_alloc(struct zone *z,unsigned order) {
    (void)order;struct page *p=NULL;jitter();
    if(g_gap){void (*f)(void)=g_gap;g_gap=NULL;f();}
    pthread_mutex_lock(&z->lock);
    if(z->nfree>0)p=z->free[--z->nfree];
    pthread_mutex_unlock(&z->lock);return p;
}
__attribute__((unused)) static bool buddy_has(struct zone *z,const u32 *pages) {
    (void)pages;pthread_mutex_lock(&z->lock);bool has=z->nfree>0;pthread_mutex_unlock(&z->lock);return has;
}
static _Thread_local int t_cpu;
static unsigned smp_cpu_idx_self(void) {return (unsigned)t_cpu;}
/* MAGAZINE_BODIES */
static int g_iters=4000,g_pool=POOL,g_refused;
static uint32_t g_seed;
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
static int g_permits=POOL;
static bool permit(void) {
    int n=__atomic_load_n(&g_permits,__ATOMIC_RELAXED);
    while(n>0)if(__atomic_compare_exchange_n(&g_permits,&n,n-1,true,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED))return true;
    return false;
}
static void permit_back(void) {__atomic_fetch_add(&g_permits,1,__ATOMIC_ACQ_REL);}
static void page_put(struct page *p) {if(!mag_free(p,0))buddy_free(&g_zone0,p,0);}
// An owner works its own sets through the real fast path, holding up to 24
// pages at once so refill (count 0) and drain-on-full (count 16) both run.
// A page just handed out must not also be in the zone: that is two owners. In a short
// zone all four CPUs are owners who each go for a random number of pages, up to half the zone,
// and take a permit for each: there are as many permits as pages, and one is given back when
// its page's free has returned. So whoever asks has a page free somewhere, and nobody may be
// refused. An owner who gives many back leaves them parked where the others need them.
static void *owner(void *arg) {
    t_cpu=(int)(long)arg;struct page *held[POOL];int k=0;
    t_rand=(uint32_t)t_cpu*2654435761u+g_seed;
    for(int i=0;i<g_iters;i++) {
        int n=g_short_zone?(int)dice((unsigned)g_pool/2+1):1+(i*7+t_cpu)%24;
        while(k<n&&permit()) {
            struct page *p=page_get();
            if(!p){__atomic_fetch_add(&g_refused,1,__ATOMIC_RELAXED);permit_back();break;}
            pthread_mutex_lock(&g_zone0.lock);
            if(zone_holds(p))__atomic_fetch_add(&g_alias,1,__ATOMIC_RELAXED);
            pthread_mutex_unlock(&g_zone0.lock);
            held[k++]=p;
        }
        int left=g_short_zone?(int)dice((unsigned)g_pool/2+1):0;
        while(k>left){page_put(held[--k]);permit_back();}
    }
    while(k){page_put(held[--k]);permit_back();}
    return NULL;
}
#ifndef NO_HELD
#define held_pages() magazines_held_pages()
#else
#define held_pages() 0u
#endif
static void *drainer(void *arg) {
    t_cpu=(int)(long)arg;
    volatile u64 seen=0;(void)seen;   // or a count whose lock is gone is no read at all
    for(int i=0;i<g_iters;i++){seen=held_pages();magazines_drain_all();}
    return NULL;
}
// The last try's three rules, each in the one order of steps that needs it, played by one
// thread for all CPUs: the threads below meet these orders by chance, and on a busy machine
// not at all. CPU 1 owns the zone; CPU 0 finds nothing and makes its last try.
static int g_scenes;
#ifndef NO_LAST_TRY
static struct page *g_owned[POOL];
static int g_nowned;
static void own(void) {t_cpu=1;struct page *p=mag_alloc(0);if(!p)p=buddy_alloc(&g_zone0,0);if(p)g_owned[g_nowned++]=p;t_cpu=0;}
static void give(void) {t_cpu=1;page_put(g_owned[--g_nowned]);t_cpu=0;}
static bool scene(int parked,void (*gap)(void)) {
    while(g_nowned<g_pool){int n=g_nowned;own();if(g_nowned==n)return false;}
    for(t_cpu=2;parked>0;parked--)page_put(g_owned[--g_nowned]);
    t_cpu=0;
    if(mag_alloc(0)||buddy_alloc(&g_zone0,0))return false;   // it has to come to a last try
    g_gap=gap;struct page *p=mag_alloc_last(0);bool ran=!g_gap;g_gap=NULL;
    if(p)g_owned[g_nowned++]=p;else g_scenes++;
    while(g_nowned)give();
    magazines_drain_all();
    return ran;
}
#ifndef NO_FINDS
// Who only asks whether a last try would find one is told of the pages a peer has parked, and of none.
static bool finds(int parked) {
    while(g_nowned<g_pool){int n=g_nowned;own();if(g_nowned==n)return false;}
    t_cpu=2;for(int i=0;i<parked;i++)page_put(g_owned[--g_nowned]);
    static const u32 one[MAX_ORDER+1]={1};
    t_cpu=0;if(mag_finds_last(one)!=(parked>0))g_scenes++;
    while(g_nowned)give();
    magazines_drain_all();
    return true;
}
#else
static bool finds(int parked) {(void)parked;return true;}
#endif
static bool scenes(void) {
    return finds(8)&&finds(0)
        && scene(8,NULL)      // a peer has parked pages: the drain brings them
        && scene(0,give)      // the only page comes back in the gap: into the zone, not a magazine
        && scene(8,own);      // a peer allocates in the gap: it takes one page, not half a magazine
}
#else
static bool scenes(void) {return true;}
#endif
int main(int argc,char **argv) {
    if(argc>1)g_iters=atoi(argv[1]);
    if(argc>2)g_pool=atoi(argv[2]);
    if(argc>3)g_seed=(uint32_t)atoi(argv[3]);
    g_short_zone=g_pool<POOL;g_permits=g_pool;
    memset(g_percpu,0,sizeof g_percpu);magazines_init();
    pthread_mutex_init(&g_zone0.lock,NULL);
    // Every third page says that it is clean, and no CPU's set may change what a page says of itself.
    for(int i=0;i<g_pool;i++){g_pages[i].id=i;g_pages[i].flags=i%3?0:PG_CLEAN;g_zone0.free[g_zone0.nfree++]=&g_pages[i];}
    if(g_short_zone&&!scenes()){puts("a scene did not play");return 5;}
    pthread_t t[NCPUS];
    for(long c=0;c<NCPUS-1;c++)pthread_create(&t[c],NULL,owner,(void *)c);
    pthread_create(&t[NCPUS-1],NULL,g_short_zone?owner:drainer,(void *)(long)(NCPUS-1));
    for(int c=0;c<NCPUS;c++)pthread_join(t[c],NULL);
    // Conservation: after a final drain every page is in the zone exactly once.
    magazines_drain_all();
    int seen[POOL]={0},dup=0,held=(int)held_pages(),words=0;
    for(int i=0;i<g_pool;i++)words+=!(g_pages[i].flags&PG_CLEAN)!=!(i%3==0);
    for(int i=0;i<g_zone0.nfree;i++)if(seen[g_zone0.free[i]->id]++)dup++;
    printf("summary iters=%d alias=%d double_free=%d guard=%d zone=%d/%d dup=%d held=%d refused=%d scenes=%d words=%d\n",
           g_iters,g_alias,g_double_free,g_guard,g_zone0.nfree,g_pool,dup,held,g_refused,g_scenes,words);
    return g_alias||g_double_free||g_guard||dup||held||g_zone0.nfree!=g_pool ? 3 : g_refused||g_scenes ? 4 : words ? 6 : 0;
}
