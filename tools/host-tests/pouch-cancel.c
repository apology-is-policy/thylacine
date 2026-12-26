/* Pouch's pthread_cancel.c and block.c over a kernel of the test's own. The thread under test makes
 * its calls; the cancellation (its flag, then its note) and one ordinary signal reach it at every
 * step there is: before each access to the thread's cancel fields, in the gap before the svc, in
 * the call, behind it. test-pouch-cancel.py puts step() in front of those accesses. */
#include <errno.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define hidden
#define weak_alias(old, new) struct weak_alias_unused
#define PTHREAD_CANCEL_ENABLE 0
#define PTHREAD_CANCEL_DISABLE 1
#define PTHREAD_CANCEL_MASKED 2
#define PTHREAD_CANCELED ((void *)-1)
#define SIGCANCEL 33
#define a_barrier() ((void)0)
#define a_store(p, v) (store_seen = calls, *(p) = (v))
#define sigset_t test_sigset
typedef struct { unsigned long __bits[16]; } sigset_t;
#define syscall_arg_t long
typedef struct thread {
 int tid, killlock[1];
 volatile int cancel;
 volatile unsigned char canceldisable, cancelasync, cancelpoint;
} *pthread_t;
static struct thread self_, other;
#define __pthread_self() (&self_)
#define pthread_self() (&self_)

/* ---- the kernel ---- */
enum { SYS_close = 11, SYS_notify = 45, SYS_note_mask = 48, SYS_thyla_getpid = 72, SYS_postnote_tid = 138, SYS_note_dispose = 139,
       WAIT = 1000, DATA, PLAIN };                 /* the program's calls: waits, has something at once, cannot wait */
enum { NEXT = 1, NOW = 2, SAVED = 4 };             /* Thread.note_break */
static int brk, in_handler, note, sig, sig_calls;  /* note, sig: pending */
static uint64_t mask;
static int steps, at_flag, at_note, at_sig;        /* when each comes, in steps */
static int leaks, ended, refuse;
static long calls, store_seen;
static struct { long n, a, b, c, d; uint64_t mask; int locked; } log_[64];
static jmp_buf out;
enum { RAN = 1, EXITED, HUNG };

unsigned long __pouch_threadint(void);
long __syscall_cp_c(syscall_arg_t, syscall_arg_t, syscall_arg_t, syscall_arg_t, syscall_arg_t, syscall_arg_t, syscall_arg_t);
static long prog(long n) { return __syscall_cp_c(n, 0, 0, 0, 0, 0, 0); }
static int told_handler;                           /* a masked cancellation was told to the handler's call */
static void program_handler(void) { if (sig_calls && prog(DATA) == -ECANCELED) told_handler = 1; }

/* The way back to user code: one note at a time, none inside a handler. */
static void deliver(void) {
 while (!in_handler && ((note && !(mask & POUCH_NOTE_BIT_THREADINT)) || sig)) {
  in_handler = 1;
  if (brk & NEXT) brk = (brk & ~NEXT) | SAVED;
  if (note && !(mask & POUCH_NOTE_BIT_THREADINT)) {
   note = 0;
   unsigned long how = __pouch_threadint();
   brk = brk & SAVED ? NEXT : 0;
   if (how == POUCH_SYS_NOTED_NINTR) brk = NEXT;
  } else {
   sig = 0;
   program_handler();
   brk = brk & SAVED ? NEXT : 0;
  }
  in_handler = 0;
 }
}
static void events(void) {
 if (steps == at_flag) self_.cancel = 1;
 if (steps == at_note) note = 1;
 if (steps == at_sig) sig = 1;
 steps++;
}
static void step(void) { events(); deliver(); }
static int more(void) { return steps <= at_flag || steps <= at_note || steps <= at_sig; }

static long kernel(long n, long a, long b, long c, long d) {
 if (calls < 64) { log_[calls].n = n; log_[calls].a = a; log_[calls].b = b; log_[calls].c = c; log_[calls].d = d; log_[calls].mask = mask; log_[calls].locked = other.killlock[0]; }
 calls++;
again:
 brk = brk & NEXT ? (brk & ~(NEXT | NOW)) | NOW : brk & ~NOW;
 switch (n) {
 case SYS_note_mask: { uint64_t was = mask; if (b) *(uint64_t *)b = was; mask = (uint64_t)a; deliver(); return 0; }
 case SYS_thyla_getpid: deliver(); return 7;
 case SYS_notify: case SYS_note_dispose: case SYS_postnote_tid: return n == refuse ? -ENOMEM : 0;
 case PLAIN: if (brk & NOW) leaks++; step(); return 0;     /* a call that is no cancellation point: a server's answer may wait */
 case DATA: step(); return 5;
 case WAIT:
  for (;;) {
   if (brk & NOW) return -EINTR;
   if (!more() && !(in_handler ? 0 : note || sig)) {
    if (self_.canceldisable == PTHREAD_CANCEL_DISABLE || at_note < 0) return 9;   /* nobody ends the thread: the data comes */
    longjmp(out, HUNG);
   }
   events();
   if (!in_handler && ((note && !(mask & POUCH_NOTE_BIT_THREADINT)) || sig)) { deliver(); goto again; }  /* both rows restart */
  }
 }
 return -ENOSYS;
}
#define PICK(a,b,c,d,e,f,g,n,...) n
#define __syscall(...) PICK(__VA_ARGS__,sc6,sc5,sc4,sc3,sc2,sc1,sc0,0)(__VA_ARGS__)
#define sc0(n) kernel(n,0,0,0,0)
#define sc1(n,a) kernel(n,(long)(a),0,0,0)
#define sc2(n,a,b) kernel(n,(long)(a),(long)(b),0,0)
#define sc3(n,a,b,c) kernel(n,(long)(a),(long)(b),(long)(c),0)
#define sc4(n,a,b,c,d) kernel(n,(long)(a),(long)(b),(long)(c),(long)(d))
#define sc6(n,a,b,c,d,e,f) ((void)(e),(void)(f),sc4(n,a,b,c,d))

/* ---- what the two files take from the rest of the library ---- */
static _Noreturn void pthread_exit(void *r) {
 ended++;
 if (r != PTHREAD_CANCELED) leaks += 100;
 self_.canceldisable = PTHREAD_CANCEL_DISABLE; self_.cancelasync = 0;
 /* The program's cleanup handlers: their calls do not end early. */
 for (int i = 0; i < 3; i++) (void)kernel(PLAIN, 0, 0, 0, 0);
 longjmp(out, EXITED);
}
static void LOCK(int *l) { l[0]++; }
static void UNLOCK(int *l) { l[0]--; }
hidden void __pouch_note_handler(const char *n, unsigned a, unsigned long f) { (void)n; (void)a; (void)f; }
/* The program's notes stand for themselves in a set. */
static void __pouch_note_to_sigset(uint64_t m, sigset_t *s) { memset(s, 0, sizeof *s); s->__bits[0] = m & POUCH_NOTE_MASK_SUPPORTED; }
static uint64_t __pouch_sigset_to_note(const sigset_t *s) { return s->__bits[0] & POUCH_NOTE_MASK_SUPPORTED; }
#include "block-under-test.c"
long __cancel(void);
static long __syscall_cp_asm(volatile void *flag, syscall_arg_t n, syscall_arg_t u, syscall_arg_t v, syscall_arg_t w, syscall_arg_t x, syscall_arg_t y, syscall_arg_t z) {
 (void)y; (void)z;
 step();
 if (*(volatile int *)flag) return __cancel();
 step();                                           /* the gap */
 return kernel(n, u, v, w, x);
}
#include "cancel-under-test.c"

/* ---- the cases ---- */
static int failures, runs;
#define CASE(name, expr) do { int ok = (expr); printf("%s %s\n", ok ? "PASS" : "FAIL", name); failures += !ok; } while (0)
static long got;
static void fresh(int state, int async) {
 memset(&self_, 0, sizeof self_); memset(&other, 0, sizeof other); self_.tid = 1; other.tid = 2;
 self_.canceldisable = (unsigned char)state; self_.cancelasync = (unsigned char)async;
 brk = in_handler = note = sig = leaks = ended = refuse = told_handler = 0; mask = 0; steps = 0; calls = 0; store_seen = -1; got = 0;
}
typedef void body(void);
/* waits; reads what is there, makes a call of another kind, waits; the same behind a testcancel */
static void waits(void) { got = prog(WAIT); }
static void reads(void) { for (int i = 0; i < 3; i++) { got = prog(DATA); step(); (void)kernel(PLAIN, 0, 0, 0, 0); step(); } got = prog(WAIT); }
static void runs_on(void) { for (int i = 0; i < 40; i++) step(); }
static void looks(void) { __testcancel(); step(); (void)kernel(PLAIN, 0, 0, 0, 0); got = prog(WAIT); }
static int go(int state, int async, body *b, int f, int n, int s) {
 fresh(state, async); at_flag = f; at_note = n; at_sig = s; runs++;
 int how = setjmp(out);
 if (!how) { b(); return RAN; }
 return how;
}
#define STEPS 34
/* Every order of the three: `want` is how it has to end, whatever the order. */
static int all(int state, int async, body *b, int want, int with_calls) {
 int bad = 0;
 sig_calls = with_calls;
 for (int f = 0; f < STEPS; f++) for (int n = f; n < STEPS; n++) for (int s = -1; s < STEPS; s++) {
  int how = go(state, async, b, f, n, s);
  if (how != want || leaks || (want == EXITED && ended != 1) || (want == RAN && ended)
      || (want == RAN && state == PTHREAD_CANCEL_DISABLE && b == waits && got != 9)
      || (want == RAN && state == PTHREAD_CANCEL_MASKED && (self_.canceldisable != PTHREAD_CANCEL_DISABLE
          || (told_handler ? got != 9 && got != -EINTR && got != -ECANCELED : got != -ECANCELED)))) {
   if (!bad) printf("  flag %d note %d signal %d: ended %d leaks %d got %ld\n", f, n, s, how, leaks, got);
   bad++;
  }
 }
 return !bad;
}
static int sent(long n) { int k = 0; for (long i = 0; i < calls && i < 64; i++) k += log_[i].n == n; return k; }
static long first(long n) { for (long i = 0; i < calls && i < 64; i++) if (log_[i].n == n) return i; return -1; }

int main(void) {
 CASE("a-wait-ends", all(PTHREAD_CANCEL_ENABLE, 0, waits, EXITED, 0));
 CASE("a-wait-ends-beside-a-handler-that-reads", all(PTHREAD_CANCEL_ENABLE, 0, waits, EXITED, 1));
 CASE("no-other-call-is-cut", all(PTHREAD_CANCEL_ENABLE, 0, reads, EXITED, 0) && all(PTHREAD_CANCEL_ENABLE, 0, reads, EXITED, 1));
 CASE("a-look-at-the-flag", all(PTHREAD_CANCEL_ENABLE, 0, looks, EXITED, 1));
 CASE("not-while-disabled", all(PTHREAD_CANCEL_DISABLE, 0, waits, RAN, 1) && all(PTHREAD_CANCEL_DISABLE, 0, reads, RAN, 1)
  && all(PTHREAD_CANCEL_DISABLE, 1, runs_on, RAN, 1) && all(PTHREAD_CANCEL_DISABLE, 1, waits, RAN, 0));
 /* Told once, as musl has it: a handler's call that comes first is the one that is told. */
 CASE("masked-is-told", all(PTHREAD_CANCEL_MASKED, 0, waits, RAN, 0) && all(PTHREAD_CANCEL_MASKED, 0, waits, RAN, 1));
 CASE("a-running-thread-ends-at-once", all(PTHREAD_CANCEL_ENABLE, 1, runs_on, EXITED, 0));
 CASE("an-asynchronous-wait-ends", all(PTHREAD_CANCEL_ENABLE, 1, waits, EXITED, 1));
 { int bad = 0; sig_calls = 1;                     /* nobody cancels: the signal alone changes no result */
   for (int s = 0; s < STEPS; s++) bad += go(PTHREAD_CANCEL_ENABLE, 0, waits, -1, -1, s) != RAN || got != 9 || leaks || self_.cancelpoint || sent(SYS_thyla_getpid);
   CASE("a-signal-alone", !bad); }

 /* The sender. The thread under test is the caller here, so no step brings anything. */
 at_flag = at_note = at_sig = -1; refuse = 0;
 fresh(PTHREAD_CANCEL_ENABLE, 0); refuse = SYS_note_dispose;
 int r = pthread_cancel(&other);
 CASE("no-row-no-cancel", r == ENOMEM && !other.cancel && !sent(SYS_postnote_tid));
 fresh(PTHREAD_CANCEL_ENABLE, 0); mask = 0x3;
 r = pthread_cancel(&other);
 long row = first(SYS_note_dispose), post = first(SYS_postnote_tid);
 CASE("the-row", first(SYS_notify) == 0 && row == 1 && log_[row].c == POUCH_NOTE_DISP_CAUGHT && log_[row].d == POUCH_NOTE_DISP_RESTART
  && !strcmp((const char *)log_[row].a, "threadint") && log_[row].b == 9);
 CASE("the-flag-then-the-note", !r && other.cancel == 1 && post > row && log_[post].a == 2 && !strcmp((const char *)log_[post].b, "threadint") && log_[post].c == 9
  && store_seen > row && store_seen <= post);
 CASE("sent-under-the-lock-with-every-note-held", log_[post].locked == 1 && !other.killlock[0] && log_[post].mask == (POUCH_NOTE_MASK_SUPPORTED | POUCH_NOTE_BIT_THREADINT) && mask == 0x3);
 fresh(PTHREAD_CANCEL_ENABLE, 0); other.tid = 0;
 CASE("a-thread-that-is-gone", !pthread_cancel(&other) && !sent(SYS_postnote_tid) && !sent(SYS_note_dispose) && !other.killlock[0]);
 fresh(PTHREAD_CANCEL_ENABLE, 0); refuse = SYS_postnote_tid;
 CASE("the-post-is-refused", pthread_cancel(&other) == ENOMEM && !other.killlock[0] && !mask);
 fresh(PTHREAD_CANCEL_ENABLE, 0);
 CASE("oneself-later", !pthread_cancel(&self_) && self_.cancel == 1 && !ended && !sent(SYS_postnote_tid));
 fresh(PTHREAD_CANCEL_ENABLE, 1);
 int how = setjmp(out); if (!how) pthread_cancel(&self_);
 CASE("oneself-at-once", how == EXITED && ended == 1);

 /* Blocking all: threadint is held, and what was held before comes back. */
 sigset_t outer, inner; fresh(0, 0); mask = 0x5;
 __block_all_sigs(&outer); uint64_t in1 = mask; __block_app_sigs(&inner); uint64_t in2 = mask; __restore_sigs(&inner); uint64_t in3 = mask; __restore_sigs(&outer);
 uint64_t every = POUCH_NOTE_MASK_SUPPORTED | POUCH_NOTE_BIT_THREADINT;
 CASE("held-and-given-back", in1 == every && in2 == every && in3 == every && mask == 0x5);
 printf("%d runs\n", runs);
 return failures ? 1 : 0;
}
