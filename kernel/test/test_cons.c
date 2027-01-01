// /dev/cons console RX tests (A-4c-1).
//
// The integration harness cannot inject UART RX bytes (-serial mon:stdio run
// with < /dev/null; one PL011; no QMP serial channel) without touching the
// boot-banner test ABI -- IDENTITY-DESIGN.md section 9.8 test note. So these
// tests drive the console layer SYNTHETICALLY: cons_rx_input simulates the RX
// IRQ handler's per-byte hand-off, and the devcons.read vtable slot + the
// proc_console_* path are exercised directly. The real PL011 RX IRQ wiring
// (gic_attach + IMSC.RXIM unmask) is validated by boot survival + the
// interactive Ctrl-A b BREAK path.
//
// IMPORTANT: devcons.read BLOCKS on an empty ring (a real blocking read). Every
// test seeds ring data via cons_rx_input BEFORE calling devcons.read, so the
// drain path returns immediately and never sleeps in the harness.
//
//   cons.blocking_read_wakeup — a parked reader is woken by cons_rx_input (I-9)
//   cons.ring_fill_drain    — pushed data bytes drain in order
//   cons.ring_full_refuses — a full ring REFUSES excess (#129 back-pressure)
//   cons.ctrlc_consumed     — Ctrl-C (0x03) sets intr-pending, is NOT ring data
//   cons.break_sets_sak     — a BREAK sets sak-pending (A-4c-2), is NOT ring data
//   cons.read_busy_guard    — a 2nd reader (busy flag) returns -1, not data
//   cons.read_bad_args      — NULL buf / n<0 -> -1; n==0 -> 0 (no block)
//   cons.console_owner_intr — proc_console_post_interrupt posts to the owner;
//                             NULL/zombie owner is a no-op
//   proc.revoke_console_attached — the atomic clear (A-4c-2); idempotent
//   cons.sak_revoke_regrant — SAK revokes the owner's attach (NO note) + grants the attach to trusted; owner -> NULL
//   cons.sak_failsafe_revoke_only — SAK with no trusted Proc clears the owner, grants no attach
//   cons.sak_idempotent_flood — SAK when trusted is the sole attach holder with no owner is a no-op
//   cons.sak_does_not_terminate_trusted — RW-7 R2-F1/F2: SAK then Ctrl-C terminates neither the old owner nor trusted
//   cons.sak_attaches_from_relinquished_state — first SAK (owner NULL, trusted unattached) attaches trusted

#include "test.h"

#include <thylacine/cons.h>
#include "../../arch/arm64/uart.h"   // #129-audit F2: the RX holdback test hooks
#include "../../arch/arm64/gic.h"    // tx_unit_smp_no_tear: IPI_RESCHED to the secondaries
#include "../../arch/arm64/timer.h"
#include <thylacine/smp.h>           // tx_unit_smp_no_tear: smp_cpu_count
#include <thylacine/dev.h>
#include <thylacine/errno.h>
#include <thylacine/handle.h>   // A-5a: struct Handle / handle_get / KOBJ_SPOOR / RIGHT_*
#include <thylacine/notes.h>
#include <thylacine/poll.h>     // LS-8a: cons_poll + poll_waiter
#include <thylacine/proc.h>
#include <thylacine/rendez.h>   // LS-8a: Rendez for the poll_waiter
#include <thylacine/sched.h>
#include <thylacine/spoor.h>
#include <thylacine/syscall.h>  // #55: struct t_stat + T_S_IFCHR (the qid contract)
#include <thylacine/thread.h>
#include <thylacine/types.h>

// Defined with the LS-8b cooking tests further down; forward-declared so the
// #129 tests above them can use the same two helpers rather than open-coding a
// second drain/settle pair that could drift from these.
static long cons_drain(u8 *buf, long n);
static void cons_settle_mgr(void);

// #943 regression: the PL011 RX path must be live after boot (CR.UARTEN|RXE).
// QEMU's PL011 resets with UARTEN clear, so this FAILS on the pre-fix kernel
// where uart_rx_init never set it -- the bug that made the console silently
// never receive a keystroke (interactive login impossible). uart_rx_init ran
// during boot; this reads the real PL011 CR directly.
//
// A board whose console we cannot drive has no such register: its output goes to memory.
void test_uart_rx_path_enabled(void) {
    // The harness has just printed this test's name, and nothing else prints here.
    static const char said[] = "path_enabled ... ";
    const struct uart_kept *const log = uart_kept();
    const uint64_t before = log->written;
    TEST_ASSERT(before >= sizeof(said) - 1u, "something was printed before");
    for (u32 i = 0; i < sizeof(said) - 1u; i++)
        TEST_ASSERT(log->text[(before - (sizeof(said) - 1u) + i) % UART_KEPT] == said[i], "what is printed is kept, wire or none");
    if (!uart_present()) {
        TEST_ASSERT(!uart_rx_path_enabled(), "no console, no RX path");
        TEST_ASSERT(uart_tx_try_putc(' '), "without a console a byte is taken");
        return;
    }
    TEST_ASSERT(uart_rx_path_enabled(), "PL011 RX path live (CR.UARTEN|RXE)");
}

// #67 regression: uart_putc must BOUND its TXFF spin. A stalled host serial
// consumer leaves the PL011 TX FIFO full, and the original `while(TXFF){}` was
// unbounded -> the CPU goes interrupt-dead (a soundness hazard on the print /
// crash-dump path -- the Halls dump runs IRQ-masked, and #66 proved a spin here
// inside an IRQ dispatch manufactures a seconds-long INTID stall). The helper
// (in uart.c) points the driver at a scratch region with FR stuck-full, calls
// uart_putc, and proves it RETURNED (an unbounded spin would hang the boot here)
// and DROPPED the byte. Revert uart_putc to `while(TXFF){}` and this hangs.
void test_uart_putc_tx_bounded(void) {
    const u64 waited = uart_waited();
    TEST_ASSERT(uart_selftest_tx_bounded(),
                "uart_putc bounds the TXFF spin and drops on a stuck TX FIFO");
    TEST_EXPECT_EQ(uart_waited(), waited, "the boot's own figure does not have this wait");
}

// The boot says how much of its time was waiting for the serial wire. QEMU's never lets anybody wait,
// so what is counted shows only here, on a wire that stands.
void test_uart_waits_counted(void) {
    TEST_ASSERT(smp_cpu_idx_self() == 0u, "only the boot CPU's waits are counted");
    const u64 waited = uart_waited();
    const struct uart_waits w = uart_selftest_waits();
    const u64 hz = timer_freq_hz();
    TEST_EXPECT_EQ(uart_waited(), waited, "the boot's own figure does not have the test's waits");
    TEST_ASSERT(w.standing >= w.at_least / 1000u * hz / 1000000u, "the whole wait is counted");
    TEST_ASSERT(w.standing <= w.went_by, "and no more than went by");
    TEST_EXPECT_EQ(w.given_up, 0ull, "one look at a wire that was given up is no wait");
    TEST_EXPECT_EQ(w.with_room, 0ull, "a wire with room lets nobody wait");
}

// 16-byte-bounded name equality against a literal.
static bool name_eq(const char *name, const char *lit) {
    for (u32 i = 0; i < NOTE_NAME_MAX; i++) {
        if (name[i] != lit[i]) return false;
        if (lit[i] == '\0')    return true;
    }
    return true;
}

// F3 (audit close): the BLOCKING-read path + the I-9 wakeup pairing. A consumer
// kthread parks in devcons_read on an empty ring; the main thread feeds a byte
// via cons_rx_input (which wakes the data Rendez) and asserts the consumer wakes
// and returns it. Mirrors the deterministic two-thread pattern in test_tsleep.c
// (explicit sched() yields; the consumer is the sole runnable thread). A LOST
// wakeup would hang the boot here (the consumer would never resume) -- so this is
// a real regression test for the cons I-9 pairing, not just the no-sleep drain.
//
// Registered FIRST among the cons.* tests so the console_mgr kthread is cleanly
// SLEEPING (a later cons test -- ctrlc_consumed -- wakes it via cons_rx_input(0x03),
// which would leave it RUNNABLE and perturb the single-runnable sched() dance).
// This test feeds only DATA (wakes g_cons_data_rendez, not the mgr Rendez).
static volatile int  g_cbr_ran;     // 0 -> 1 (pre-read) -> 2 (post-read)
static volatile long g_cbr_ret;     // devcons_read return value
static volatile int  g_cbr_byte;    // first byte read, or -1
static volatile bool g_cbr_exited;  // #109: terminal-park reap handshake

static void cbr_consumer_entry(void) {
    g_cbr_ran = 1;
    u8 buf[4];
    long got = devcons.read(NULL, buf, (long)sizeof(buf), 0);   // empty ring -> parks
    g_cbr_ret  = got;
    g_cbr_byte = (got > 0) ? (int)buf[0] : -1;
    g_cbr_ran  = 2;
    test_kthread_park_terminal(&g_cbr_exited);   // #109: EXITING park (was for(;;)sched())
}

// #89: the dance body returns an error string (NULL = ok) instead of asserting,
// so the caller can RELEASE AND REAP the consumer on EVERY exit -- the same #58
// structural rule the poll dance below already follows, applied to the kthread
// instead of the poll hook. A failing mid-dance TEST_ASSERT used to `return`
// straight past test_kthread_join_free, leaving the consumer PARKED inside
// devcons_read; the next test's cons_rx_input then woke that orphan, which
// drained the byte out from under it. Observed exactly so: this test failed on
// its SLEEPING assert, and cons.poll_deferred_wake (registered later) then
// failed "buffered data: POLLIN not ready on re-sample" in the SAME boot -- one
// leak, two red tests.
// With `by_mode` the key is a piece of a line, and a mode write hands it to the reader.
static const char *cons_blocking_read_dance(struct Thread *consumer, u8 key, bool by_mode, long want) {
    // SMP (#20/#28 spin-until): ready() may place the consumer on a PEER CPU, so
    // ONE sched() does not guarantee it has both run AND completed its park --
    // the observed failure had ran == 1 (it ran) with state != SLEEPING (not yet
    // parked). Bounded, so a real lost-park regression still FAILS.
    { int spins = 0;
      while ((g_cbr_ran < 1 || consumer->state != THREAD_SLEEPING) && spins++ < 100000)
          sched(); }
    if (g_cbr_ran != 1)                     return "consumer ran + parked in devcons_read";
    if (consumer->state != THREAD_SLEEPING) return "consumer SLEEPING inside devcons_read";

    // Producer: feed one key. cons_rx_input enqueues it + wakeup()s the data
    // Rendez. The invariant is NO LOST WAKEUP -- i.e. no longer SLEEPING. Do not
    // pin RUNNABLE exactly: a peer CPU may already have dispatched it to RUNNING,
    // which is a scheduling transient, not a correctness difference (#28's
    // relax-to-the-real-invariant rule).
    cons_rx_input(key, false);
    if (by_mode) {
        if (consumer->state != THREAD_SLEEPING)            return "a piece of a line wakes nobody";
        if (cons_set_mode_cmd("-icanon", 7, true) != 7L)   return "-icanon accepted";
    }
    if (consumer->state == THREAD_SLEEPING)
        return "consumer still SLEEPING after cons_rx_input (lost wakeup)";

    // Consumer resumes inside devcons_read, drains the key, returns, parks.
    { int spins = 0; while (g_cbr_ran < 2 && spins++ < 100000) sched(); }
    if (g_cbr_ran != 2)                 return "consumer resumed post-wake";
    if (g_cbr_ret != want)              return "devcons_read returned what the key gives";
    if (g_cbr_byte != (want > 0 ? (int)key : -1)) return "the woken read returned the key";
    return NULL;
}

static void cons_blocking_read(u32 mode, u8 key, bool by_mode, long want) {
    cons_test_reset();
    cons_test_set_termios(mode);
    g_cbr_ran = 0; g_cbr_ret = -1; g_cbr_byte = -1; g_cbr_exited = false;
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty at test entry");

    struct Thread *consumer = test_kthread_create(cbr_consumer_entry);
    TEST_ASSERT(consumer != NULL, "thread_create(consumer)");
    ready(consumer);

    const char *err = cons_blocking_read_dance(consumer, key, by_mode, want);

    // Release BEFORE joining: test_kthread_join_free spins UNBOUNDED on the
    // terminal-park flag, so joining a consumer still parked in devcons_read
    // would hang the boot. A byte unblocks it; the read's outcome no longer
    // matters (the verdict is already latched in `err`), and cons_test_reset
    // clears whatever is left in the ring.
    if (g_cbr_ran < 2) { cons_test_set_termios(CONS_TERMIOS_DEFAULT); cons_rx_input((u8)'z', false); }
    bool joined = test_kthread_join_free(consumer, &g_cbr_exited);
    cons_test_reset();
    if (!joined) return;

    TEST_ASSERT(err == NULL, err ? err : "cons_blocking_read_dance");
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "run tree empty after consumer freed");
}

void test_cons_blocking_read_wakeup(void) {
    cons_blocking_read(CONS_TERMIOS_DEFAULT, (u8)'q', false, 1L);
}

// A mode write that ends line mode hands the reader what was typed of the line, and wakes it.
void test_cons_a_mode_write_wakes_a_reader(void) {
    cons_blocking_read(CONS_ICANON, (u8)'q', true, 1L);
}

// ^D on an empty line ends the read of a sleeper, with nothing.
void test_cons_eof_wakes_a_reader(void) {
    cons_blocking_read(CONS_ICANON, CONS_EOF, false, 0L);
}

void test_cons_ring_fill_drain(void) {
    cons_test_reset();
    const char *s = "hello";
    for (int i = 0; i < 5; i++) cons_rx_input((u8)s[i], false);

    u8 buf[16];
    long got = devcons.read(NULL, buf, (long)sizeof(buf), 0);
    TEST_EXPECT_EQ(got, 5L, "drained all 5 buffered bytes");
    bool match = (buf[0]=='h' && buf[1]=='e' && buf[2]=='l' && buf[3]=='l' && buf[4]=='o');
    TEST_ASSERT(match, "bytes drained in FIFO order");
    cons_test_reset();
}

// #129: a full ring REFUSES rather than drops. Pre-#129 this test asserted the
// drop ("drains exactly the ring capacity, excess dropped"); the excess is now
// handed back to the producer instead, so the assertion inverts -- the overflow
// bytes must be REPORTED as not-accepted, and the retained prefix must be
// untouched. Renamed from cons.ring_overflow_drop for the same reason the
// counters were: the old name asserts the old behavior.
void test_cons_ring_full_refuses(void) {
    cons_test_reset();
    // Push past capacity (CONS_RING_SIZE = 512; push 512 + 10). The fill bytes
    // MUST be non-control (>= 0x80) -- a 0x03 would be cooked-consumed as Ctrl-C,
    // not enqueued, perturbing the fill. The byte value encodes the push index
    // mod 0x80, so FIFO order is checkable.
    // #187: held for the NEGATIVE read's sake. An unwrapped `!intr_pending` is
    // the false-PASS half of the same hazard: if a fill byte wrongly cooked to
    // an interrupt, the mgr this loop keeps waking could consume the flag before
    // the assert -- so the assertion would be satisfied by the bug it exists to
    // catch. The positive reads fail spuriously; the negative reads pass
    // spuriously. Both need the window.
    cons_test_mgr_hold(true);
    int accepted = 0, refused = 0;
    for (int i = 0; i < 522; i++) {
        if (cons_rx_input((u8)(0x80u | (i & 0x7fu)), false)) accepted++;
        else refused++;
    }
    bool no_intr = !cons_test_intr_pending();
    cons_test_mgr_hold(false);

    TEST_ASSERT(no_intr, "no Ctrl-C among the >= 0x80 fill bytes");
    TEST_EXPECT_EQ((long)accepted, 512L, "exactly the ring capacity was accepted");
    TEST_EXPECT_EQ((long)refused,   10L, "the 10 past capacity were REFUSED, not dropped");

    // The refusal must be inert: the accepted prefix is intact and in order, so a
    // producer that re-offers the refused bytes loses nothing and duplicates
    // nothing.
    static u8 buf[1024];
    long got = devcons.read(NULL, buf, (long)sizeof(buf), 0);
    TEST_EXPECT_EQ(got, 512L, "drains exactly the ring capacity");
    TEST_EXPECT_EQ((long)buf[0],   (long)(0x80u | 0u),     "first retained = first pushed");
    TEST_EXPECT_EQ((long)buf[511], (long)(0x80u | (511 & 0x7f)), "last retained = 512th pushed");

    // And a refused byte is accepted once the reader has drained -- back-pressure
    // must be transient, not a latch.
    TEST_ASSERT(cons_rx_input((u8)0xAAu, false), "the drained ring accepts again");
    cons_test_reset();
}

// #129: the sizing regression. A maximal cooked line (CONS_LINE_MAX chars +
// Enter = CONS_LINE_MAX + 1 ring bytes) must survive INTACT on an empty ring.
//
// This is the test the pre-#129 tree could not pass in EITHER direction. With
// the old 256-byte ring the flush overran by one and dropped the TAIL --
// including the newline -- so a 256-char command silently became a different,
// shorter, unterminated one. And the "obvious" fix (gate on count + line_len + 1)
// fails the other way: at count == 0 it refuses 257 into 256 forever, so RX
// pauses permanently and the console wedges. Only sizing the ring to hold one
// worst-case flush satisfies both, which is why the static_assert in cons.c
// ties CONS_RING_SIZE to CONS_LINE_MAX.
void test_cons_full_line_fits_ring(void) {
    cons_test_reset();
    cons_test_set_termios(CONS_ICANON);          // cooked, no echo

    for (u32 i = 0; i < CONS_LINE_MAX; i++)
        TEST_ASSERT(cons_rx_input((u8)'A', false), "line assembly accepts every char");
    TEST_ASSERT(cons_rx_input((u8)'\n', false), "the terminator is ACCEPTED, not refused");

    static u8 lbuf[1024];
    long n = cons_drain(lbuf, (long)sizeof(lbuf));
    TEST_EXPECT_EQ(n, (long)(CONS_LINE_MAX + 1u),
                   "the whole line AND its newline reached the ring");
    TEST_EXPECT_EQ((long)lbuf[CONS_LINE_MAX], (long)'\n',
                   "the terminator survived -- pre-#129 the tail was what got dropped");
    bool all_a = true;
    for (u32 i = 0; i < CONS_LINE_MAX; i++) if (lbuf[i] != 'A') all_a = false;
    TEST_ASSERT(all_a, "every line byte is intact");
    cons_settle_mgr();
}

static void cons_feed_text(const char *s) {
    while (*s) (void)cons_rx_input((u8)*s++, false);
}

// A canonical read ends at its line, and a read shorter than the line leaves the rest
// for the next. A raw read takes what is there, newlines and all.
void test_cons_read_ends_at_its_line(void) {
    static u8 first[16], second[16], head[16], tail[16], whole[16];
    cons_test_reset();
    sched();
    cons_test_set_termios(CONS_ICANON);
    cons_feed_text("one\ntwo\n");
    long first_n = cons_drain(first, (long)sizeof(first));
    long second_n = (cons_test_rx_count() > 0u) ? cons_drain(second, (long)sizeof(second)) : -1;
    cons_feed_text("abc\n");
    long head_n = cons_drain(head, 2);
    long tail_n = (cons_test_rx_count() > 0u) ? cons_drain(tail, (long)sizeof(tail)) : -1;
    cons_test_set_termios(0u);
    cons_feed_text("a\nb");
    long whole_n = cons_drain(whole, (long)sizeof(whole));
    cons_settle_mgr();

    TEST_EXPECT_EQ(first_n, 4L, "the first read takes the first line and no more");
    TEST_ASSERT(first[0] == 'o' && first[3] == '\n', "and it is one + NL");
    TEST_EXPECT_EQ(second_n, 4L, "the second line waited for the second read");
    TEST_ASSERT(second[0] == 't' && second[3] == '\n', "and it is two + NL");
    TEST_EXPECT_EQ(head_n, 2L, "a read shorter than the line takes what it asked for");
    TEST_EXPECT_EQ(tail_n, 2L, "the rest of that line stays for the next read");
    TEST_ASSERT(tail[0] == 'c' && tail[1] == '\n', "and it is c + NL");
    TEST_EXPECT_EQ(whole_n, 3L, "a raw read does not stop at a newline");
}

// cons_drain, or -1 where it would sleep.
static long cons_try_drain(u8 *buf, long n) {
    return cons_test_rx_count() > 0u ? cons_drain(buf, n) : -1;
}

// ^D in line mode (PTY-DESIGN 5): it hands over what is typed without itself, and on
// an empty line the read returns 0, once. The end goes with the bytes before it, also
// when they have filled the buffer. It is not echoed. Raw, it is a key.
void test_cons_eof_ends_a_read(void) {
    static u8 text[8], exact[8], part[8], next[8], echo[32], raw[8], old[8];
    cons_test_reset();
    sched();
    cons_test_set_termios(CONS_ICANON | CONS_ECHO);
    cons_test_echo_capture(true);

    (void)cons_rx_input(CONS_EOF, false);
    bool ready  = (cons_poll(POLLIN, NULL) & POLLIN) != 0;
    cons_feed_text("k\n");                             // so that a read which goes on does not sleep
    long alone  = cons_try_drain(text, (long)sizeof(text));
    long after  = cons_try_drain(text, (long)sizeof(text));
    cons_feed_text("ab\004c\n");
    long text_n = cons_try_drain(text, (long)sizeof(text));
    long next_n = cons_try_drain(next, (long)sizeof(next));
    cons_feed_text("ab\004");
    long exact_n = cons_try_drain(exact, 2);
    u32  exact_left = cons_test_rx_count();
    cons_feed_text("abc\004");
    long part_n = cons_try_drain(part, 2);
    long rest_n = cons_try_drain(&part[2], 1);
    u32  part_left = cons_test_rx_count();
    u32  echo_n = cons_test_echo_captured(echo, sizeof(echo));

    cons_test_set_termios(0u);
    (void)cons_rx_input(CONS_EOF, false);
    long raw_n = cons_try_drain(raw, (long)sizeof(raw));
    (void)cons_rx_input(CONS_EOF, false);
    cons_test_set_termios(CONS_ICANON);                // typed as a key, and it stays one
    (void)cons_rx_input((u8)'\n', false);
    long old_n = cons_try_drain(old, (long)sizeof(old));
    cons_settle_mgr();

    TEST_ASSERT(ready, "an end of input alone makes the console readable");
    TEST_EXPECT_EQ(alone, 0L, "the read at it returns 0");
    TEST_EXPECT_EQ(after, 2L, "once: the next read has the next line");
    TEST_EXPECT_EQ(text_n, 2L, "a read ends at ^D without it");
    TEST_ASSERT(text[0] == 'a' && text[1] == 'b', "and has what was typed before it");
    TEST_EXPECT_EQ(next_n, 2L, "the next line is the next read's");
    TEST_ASSERT(next[0] == 'c' && next[1] == '\n', "and it is c + NL");
    TEST_EXPECT_EQ(exact_n, 2L, "a buffer as long as the text is filled");
    TEST_EXPECT_EQ((long)exact_left, 0L, "and the end went with it: no end that nobody typed");
    TEST_EXPECT_EQ(part_n, 2L, "a shorter read leaves the rest");
    TEST_EXPECT_EQ(rest_n, 1L, "which the next one takes");
    TEST_EXPECT_EQ((long)part_left, 0L, "with the end");
    TEST_EXPECT_EQ((long)echo_n, 11L, "the echo has the text and the newlines, no ^D");
    TEST_EXPECT_EQ(raw_n, 1L, "raw, ^D is a key");
    TEST_ASSERT(raw[0] == CONS_EOF, "and arrives as one");
    TEST_EXPECT_EQ(old_n, 2L, "a ^D typed raw does not become an end by the mode");
    TEST_ASSERT(old[0] == CONS_EOF && old[1] == '\n', "but is the byte that was typed");
}

// An end of input that nobody has read goes with line mode: the shell's raw prompt
// comes next, and there ^D ends the session. The text stays. What waited in the side
// queue behind a ring of ends reaches the reader, though no reader made the room.
void test_cons_eof_goes_with_line_mode(void) {
    static u8 kept[16], moved[8];
    cons_test_reset();
    sched();
    cons_test_set_termios(CONS_ICANON);
    cons_feed_text("x\n\004ab\004\004cd");
    u32  held   = cons_test_rx_count();
    long rc     = cons_set_mode_cmd("-icanon", 7, true);
    u32  left   = cons_test_rx_count();
    long kept_n = cons_try_drain(kept, (long)sizeof(kept));

    cons_test_set_termios(CONS_ICANON);
    (void)cons_rx_input(CONS_EOF, false);
    cons_test_set_termios(0u);
    short none = cons_poll(POLLIN, NULL);

    cons_test_set_termios(CONS_ICANON);
    u32 ends = 0u;
    while (cons_test_side_count() == 0u && ends < 4096u) { cons_rx_receive(CONS_EOF, false); ends++; }
    cons_rx_receive((u8)'z', false);
    u32  waiting = cons_test_side_count();
    long rc2     = cons_set_mode_cmd("-icanon", 7, true);
    u32  woke    = cons_test_rx_count();
    long moved_n = cons_try_drain(moved, (long)sizeof(moved));
    u32  behind  = cons_test_side_count() + cons_test_rx_count();
    cons_settle_mgr();

    TEST_EXPECT_EQ((long)held, 7L, "two lines' text and three ends, before the write");
    TEST_EXPECT_EQ(rc, 7L, "consctl -icanon accepted");
    TEST_EXPECT_EQ((long)left, 6L, "the ends are gone and the pending text is there");
    TEST_EXPECT_EQ(kept_n, 6L, "a raw read takes all of it");
    TEST_ASSERT(kept[0] == 'x' && kept[1] == '\n' && kept[2] == 'a' && kept[3] == 'b'
                && kept[4] == 'c' && kept[5] == 'd', "in the order it was typed");
    TEST_ASSERT((none & POLLIN) == 0, "an end alone leaves nothing to read");
    TEST_EXPECT_EQ((long)waiting, 2L, "premise: a full ring of ends, and two keys behind it");
    TEST_EXPECT_EQ(rc2, 7L, "consctl -icanon accepted again");
    TEST_ASSERT(woke > 0u, "the emptied ring took a key from the queue: a reader can wake");
    TEST_EXPECT_EQ(moved_n, 1L, "and it reads one key");
    TEST_ASSERT(moved[0] == 'z', "the one that was typed after the ^D, which went as the others did");
    TEST_EXPECT_EQ((long)behind, 0L, "and nothing is left");
}

// A ^D that waits behind a full ring is what the mode it was typed in makes of it: line mode's is
// an end for a line-mode reader, and a raw one is a key.
void test_cons_eof_behind_a_full_ring(void) {
    static u8 buf[64];
    cons_test_reset();
    sched();
    cons_test_set_termios(CONS_ICANON);
    u32 typed = 0u;
    while (cons_test_side_count() == 0u && typed < 4096u) { cons_rx_receive(CONS_EOF, false); typed++; }
    cons_rx_receive((u8)'z', false);
    cons_rx_receive((u8)'\n', false);
    u32  waiting = cons_test_side_count(), ends = 0u;
    long line_n;
    while ((line_n = cons_try_drain(buf, (long)sizeof(buf))) == 0L && ends < 4096u) ends++;
    bool line_ok = line_n == 2L && buf[0] == 'z' && buf[1] == '\n';

    cons_test_set_termios(0u);
    u32 dots = 0u;
    while (cons_test_side_count() == 0u && dots < 4096u) { cons_rx_receive((u8)'.', false); dots++; }
    cons_rx_receive(CONS_EOF, false);
    long n, all = 0;
    u8   last = 0u;
    while ((n = cons_try_drain(buf, (long)sizeof(buf))) > 0L && all < 8192L) { all += n; last = buf[n - 1]; }
    cons_settle_mgr();

    TEST_EXPECT_EQ((long)waiting, 3L, "premise: a full ring of ends, and an end and a line behind it");
    TEST_EXPECT_EQ((long)ends, (long)typed, "line mode reads every end, the one that waited too");
    TEST_ASSERT(line_ok, "and then the line");
    TEST_ASSERT(dots > 0u && dots < 4096u, "premise: a full ring, raw");
    TEST_EXPECT_EQ(all, (long)dots + 1L, "a raw reader gets all that was typed");
    TEST_ASSERT(last == CONS_EOF, "with the ^D, which is a key");
}

static u32 g_flip_at;
static void flip_to_raw(void) {
    if (g_flip_at != 0u && --g_flip_at == 0u) (void)cons_set_mode_cmd("-icanon", 7, true);
}

// A ^D typed at one job ends no other job's input, also where a full ring kept it waiting over
// the raw prompt between them: in the side queue, and with the renderer.
void test_cons_eof_ends_its_own_job_only(void) {
    static const u8 held[] = { '\n', CONS_EOF }, more[] = { '\n', CONS_EOF, CONS_EOF, 'w', '\n' };
    static u8 buf[1024];
    cons_test_reset();
    sched();
    cons_test_set_termios(CONS_ICANON);
    u32 lines = 0u;
    while (cons_test_side_count() == 0u && lines < 4096u) { cons_rx_receive((u8)'\n', false); lines++; }
    cons_rx_receive(CONS_EOF, false);
    cons_rx_receive((u8)'z', false);
    cons_rx_receive((u8)'\n', false);
    u32 waiting = cons_test_side_count();
    long out1 = cons_set_mode_cmd("-icanon", 7, true);
    u32 text  = cons_test_side_count();
    long in1  = cons_set_mode_cmd("+icanon", 7, true);
    u32 ends = 0u, read = 0u;
    long n;
    while ((n = cons_try_drain(buf, (long)sizeof(buf))) >= 0L && read + ends < 8192u) { if (n == 0L) ends++; else read++; }
    bool last = buf[0] == 'z' && buf[1] == '\n';

    cons_test_reset();
    while (cons_rx_input((u8)'.', false)) { }
    cons_test_set_termios(CONS_ICANON);
    long took = cons_feed_write(held, 2);
    long out2 = cons_set_mode_cmd("-icanon", 7, true);
    long in2  = cons_set_mode_cmd("+icanon", 7, true);
    took += cons_feed_write(more, 3);
    (void)cons_try_drain(buf, (long)sizeof(buf));
    long all  = cons_feed_write(more, 5);
    long one  = cons_try_drain(buf, (long)sizeof(buf));
    long two  = cons_try_drain(buf, (long)sizeof(buf));
    long three = cons_try_drain(buf, (long)sizeof(buf));

    // The line mode is left between the refusal and the note of it.
    cons_test_reset();
    while (cons_rx_input((u8)'.', false)) { }
    cons_test_set_termios(CONS_ICANON);
    g_flip_at = 2u;
    cons_test_set_window_hook(flip_to_raw);
    took += cons_feed_write(held + 1, 1);
    cons_test_set_window_hook(NULL);
    bool flipped = g_flip_at == 0u && (cons_test_termios() & CONS_ICANON) == 0u;
    (void)cons_try_drain(buf, (long)sizeof(buf));
    long late = cons_feed_write(held + 1, 1);
    u32  key  = cons_test_rx_count();
    cons_settle_mgr();

    TEST_ASSERT(out1 == 7L && in1 == 7L && out2 == 7L && in2 == 7L, "consctl accepted");
    TEST_EXPECT_EQ((long)waiting, 4L, "premise: a full ring, and a newline, an end and a line behind it");
    TEST_EXPECT_EQ((long)text, 3L, "the end goes with its line mode, from behind the ring");
    TEST_EXPECT_EQ((long)ends, 0L, "and the next job's input does not end");
    TEST_ASSERT(read == lines + 1u && last, "though it reads every line");
    TEST_EXPECT_EQ(took, 0L, "premise: a full ring takes nothing of the feed, three times");
    TEST_EXPECT_EQ(all, 5L, "with room it is taken");
    TEST_EXPECT_EQ(one, 1L, "the newline is a line");
    TEST_EXPECT_EQ(two, 0L, "the ^D typed at the second job ends its input");
    TEST_EXPECT_EQ(three, 2L, "once: the first job's is gone");
    TEST_ASSERT(flipped && late == 1L, "premise: raw before the refusal is noted");
    TEST_EXPECT_EQ((long)key, 0L, "a ^D refused just before its line mode ends goes with it");
}

// A ^D whose line does not fit is refused as a newline is: whole, and it changes nothing.
void test_cons_eof_refused_whole(void) {
    static u8 fill[600], line[8];
    u32 bp_raw = 0, bp0 = 0, bp1 = 0, dl = 0, dr = 0;
    cons_test_reset();
    sched();
    cons_test_set_termios(0u);
    u32 filled = 0u;
    while (filled < 4096u && cons_rx_input((u8)'.', false)) filled++;
    cons_test_set_termios(CONS_ICANON);
    cons_feed_text("ab");
    cons_rx_counters(&bp_raw, &bp0, &dl, &dr);
    bool refused = !cons_rx_input(CONS_EOF, false);
    cons_rx_counters(&bp_raw, &bp1, &dl, &dr);
    u32  pending = cons_test_line_len();
    long fill_n  = cons_try_drain(fill, (long)sizeof(fill));
    bool taken   = cons_rx_input(CONS_EOF, false);
    long line_n  = cons_try_drain(line, (long)sizeof(line));
    cons_settle_mgr();

    TEST_ASSERT(filled > 0u && filled < 4096u, "premise: the ring is full");
    TEST_ASSERT(refused, "a full ring refuses the ^D");
    TEST_EXPECT_EQ((long)(bp1 - bp0), 1L, "counted as back-pressure, not as a drop");
    TEST_EXPECT_EQ((long)pending, 2L, "the line stays assembled");
    TEST_EXPECT_EQ(fill_n, (long)filled, "the reader makes room");
    TEST_ASSERT(taken, "offered again, it is taken");
    TEST_EXPECT_EQ(line_n, 2L, "with its line");
    TEST_ASSERT(line[0] == 'a' && line[1] == 'b', "which is ab");
}

// A control byte in a canonical line echoes as ^X and erases as two columns. A tab
// echoes as itself, and raw echo is unchanged. The line itself holds the byte.
void test_cons_control_byte_echoes_as_caret(void) {
    static u8 caret[16], erase[16], tab[16], raw[16], line[16];
    cons_test_reset();
    sched();
    cons_test_set_termios(CONS_ICANON | CONS_ECHO);
    cons_test_echo_capture(true);
    (void)cons_rx_input(0x1bu, false);
    u32 caret_n = cons_test_echo_captured(caret, sizeof(caret));
    cons_test_echo_capture(true);
    (void)cons_rx_input(0x7fu, false);
    u32 erase_n = cons_test_echo_captured(erase, sizeof(erase));
    cons_test_echo_capture(true);
    (void)cons_rx_input((u8)'\t', false);
    u32 tab_n = cons_test_echo_captured(tab, sizeof(tab));
    (void)cons_rx_input(0x01u, false);
    (void)cons_rx_input((u8)'\n', false);
    long line_n = cons_drain(line, (long)sizeof(line));
    cons_test_set_termios(CONS_ECHO);
    cons_test_echo_capture(true);
    (void)cons_rx_input(0x1bu, false);
    u32 raw_n = cons_test_echo_captured(raw, sizeof(raw));
    cons_settle_mgr();

    TEST_EXPECT_EQ((long)caret_n, 2L, "a control byte echoes in two columns");
    TEST_ASSERT(caret[0] == '^' && caret[1] == '[', "and they read ^[");
    TEST_EXPECT_EQ((long)erase_n, 6L, "erasing it takes back both columns");
    TEST_ASSERT(erase[0] == '\b' && erase[1] == ' ' && erase[3] == '\b' && erase[5] == '\b',
                "back, space, back, twice");
    TEST_EXPECT_EQ((long)tab_n, 1L, "a tab echoes as itself");
    TEST_EXPECT_EQ((long)tab[0], (long)'\t', "and it is the tab");
    TEST_EXPECT_EQ(line_n, 3L, "the line holds tab, the control byte and its newline");
    TEST_EXPECT_EQ((long)line[1], 1L, "the line holds the byte itself, not its caret");
    TEST_EXPECT_EQ((long)raw_n, 1L, "raw echo stays one byte");
    TEST_EXPECT_EQ((long)raw[0], 0x1bL, "and it is the byte");
}

// #129 (I-27): a full ring must NEVER block the SAK or a cooked Ctrl-C. Both are
// consumed without pushing ring bytes, so both are unconditionally accepted --
// deliberately, because a wedged reader that filled the ring would otherwise be
// able to suppress the trusted-path trigger AND the interrupt that would clear
// the wedge. The refusal path is confined to the arms that actually push.
void test_cons_full_ring_never_blocks_sak(void) {
    cons_test_reset();
    // #129-audit F6: cons_rx_input ends in wakeup(&g_cons_mgr_rendez), so on SMP
    // the mgr can be dispatched on a PEER CPU and CONSUME sak_pending /
    // intr_pending between the produce and the assert -- verbatim the #58 hazard
    // cons_test_mgr_hold exists for.
    //
    // #187: the F6 fix's own comment claimed "every sibling deferred-flag test
    // wraps against [this] and this one did not". That was false AND inverted --
    // the hold was armed at two sites in the whole file, and SEVEN sibling reads
    // ran unwrapped. One of them (drain_feed_runs_discipline) then extincted a
    // boot 1-in-8. A claim about sites you did not enumerate is not a finding,
    // it is a guess wearing one; the sweep is now done and the sites are marked.
    //
    // Sample-then-assert (#133 R2-F2): TEST_ASSERT returns from the test, so an
    // assert INSIDE the held window would leave the mgr hold armed. Take every
    // reading first, release, then assert.
    cons_test_mgr_hold(true);
    while (cons_rx_input((u8)0xAAu, false)) { }
    bool full     = !cons_rx_input((u8)0xAAu, false);
    bool brk_ok   = cons_rx_input(0x00u, /*is_break=*/true);
    bool sak      = cons_test_sak_pending();
    bool intr_ok  = cons_rx_input(0x03u, false);
    bool intr     = cons_test_intr_pending();
    cons_test_mgr_hold(false);

    TEST_ASSERT(full,    "the ring is genuinely full");
    TEST_ASSERT(brk_ok,  "BREAK accepted on a full ring");
    TEST_ASSERT(sak,     "SAK still latched");
    TEST_ASSERT(intr_ok, "cooked Ctrl-C accepted on a full ring");
    TEST_ASSERT(intr,    "interrupt still latched");
    cons_settle_mgr();
}

// #187: the hold's own load-bearing property, asserted directly. Every
// deferred-flag reading in this file now rests on "while the hold is armed, a
// woken console_mgr re-parks WITHOUT consuming" -- and nothing tested it. Their
// aggregate greenness is not evidence: the whole failure mode is a race that
// simply does not fire most boots, so twenty green boots and a broken hold look
// identical. Pin the mechanism instead of inferring it from the statistics.
void test_cons_mgr_hold_defers_consumption(void) {
    cons_test_reset();
    cons_test_mgr_hold(true);
    cons_rx_input(0x03u, false);          // sets intr-pending AND wakes the mgr

    // Hand the mgr every chance to run: yield repeatedly. This IS the window in
    // which it consumed, unheld. Note the loop also fails if the flag was never
    // set at all (first read is false -> break), so a dead producer cannot make
    // this pass vacuously.
    bool held_through = true;
    for (int i = 0; i < 200; i++) {
        sched();
        if (!cons_test_intr_pending()) { held_through = false; break; }
    }
    cons_test_mgr_hold(false);
    TEST_ASSERT(held_through, "the mgr consumed a deferred flag while the hold was armed");

    // The other half, and the reason the hold is safe to use at all: releasing
    // must not LOSE the wake (I-9). cons_test_mgr_hold(false) wakes the rendez
    // explicitly, so the mgr re-observes a now-true cond and drains. Bounded --
    // a lost wake FAILS here rather than hanging the boot.
    TEST_YIELD_UNTIL(!cons_test_intr_pending());
    cons_settle_mgr();
}

// #129-audit F3: "the echo moved INSIDE the accepted branch" is declared
// load-bearing in cons.c, cons.h AND 111-cons.md -- and was pinned by nothing.
// No #129 test set CONS_ECHO, so hoisting cons_echo_stage back out of the `else`
// left the whole suite green.
//
// Why it matters: +echo cooked mode is what login/ut set. With the echo hoisted,
// a refused keystroke is PAINTED but not taken -- the user believes input landed
// that did not (the #95 belief failure) -- and the producer's re-offer paints it
// AGAIN, so the screen diverges from the line the shell will actually run.
void test_cons_refused_byte_is_not_echoed(void) {
    u8  cap[16];
    cons_test_reset();
    cons_test_set_termios(CONS_ECHO);            // raw + echo (no ICANON)
    cons_test_mgr_hold(true);

    // Capture BEFORE the fill: with ECHO on, 512 filler bytes would otherwise be
    // emitted to the real console and pollute the boot log the gates grep.
    cons_test_echo_capture(true);
    while (cons_rx_input((u8)0xAAu, false)) { }

    cons_test_echo_capture(true);                // re-arm == reset the buffer
    bool refused = !cons_rx_input((u8)'z', false);
    u32  on_refuse = cons_test_echo_captured(cap, sizeof(cap));

    // Drain (no echo), then re-offer the SAME byte.
    static u8 ebuf[1024];
    (void)cons_drain(ebuf, (long)sizeof(ebuf));

    cons_test_echo_capture(true);                // reset again
    bool accepted = cons_rx_input((u8)'z', false);
    u32  on_accept = cons_test_echo_captured(cap, sizeof(cap));

    cons_test_echo_capture(false);
    cons_test_mgr_hold(false);

    TEST_ASSERT(refused, "the byte is refused");
    TEST_EXPECT_EQ((long)on_refuse, 0L, "a REFUSED byte is NOT echoed");
    TEST_ASSERT(accepted, "the re-offer is accepted");
    TEST_EXPECT_EQ((long)on_accept, 1L, "accepted once -> echoed once (not twice)");
    cons_settle_mgr();
}

// DISPLAY-MODES.md 1b: the serial-silence gate. When a graphical renderer owns
// the display it silences EL0 OUTPUT on the serial UART while the drain tap
// (aurora's mirror) still receives every byte. Proves: (1) the renderer-minted
// consctl (allow_flags=false) CAN set the verb -- it is a display-routing
// decision, not a termios flag; (2) with it set, cons_output_write's bytes are
// DROPPED from the serial sink but STILL reach the drain tap, and the write
// reports a FULL count; (3) clearing it restores serial output; (4) a malformed
// arg rejects. FAILS-WITHOUT-FIX: the pre-1b emit pushes to the sink regardless,
// so the silenced leg's capture would hold the bytes (silent_cap != 0).
void test_cons_serial_silent_gate(void) {
    u8 cap[16];
    cons_test_reset();
    // The drain tap only records bytes when the drain is armed + open (a bound
    // renderer, e.g. aurora). Arm it so the "aurora STILL sees the output" leg
    // is a DYNAMIC proof, not merely a code-structure claim -- cons_drain_open
    // resets + arms the ring (returns 0; -1 only if already open).
    TEST_EXPECT_EQ((long)cons_drain_open(), 0L, "drain armed for the tap-still-fires leg");

    // Baseline: LOUD. Capture stands in for the UART sink; the tap is the drain.
    TEST_ASSERT(!cons_test_serial_silent(), "reset leaves serial LOUD");
    cons_test_echo_capture(true);
    u32 drain0 = cons_test_drain_count();
    (void)cons_output_write("HELLO", 5);
    u32 loud_cap   = cons_test_echo_captured(cap, sizeof(cap));
    u32 loud_drain = cons_test_drain_count() - drain0;

    // Silence via the RENDERER grammar (allow_flags=false) -- like winsize, the
    // verb is renderer-writable (a full-flag consctl is NOT required).
    long r1 = cons_set_mode_cmd("serialsilent 1", 14, false);
    bool set_ok = cons_test_serial_silent();

    // SILENCED: the serial sink gets NOTHING; the tap still gets the 5 bytes;
    // the write reports a FULL count (never a short write for dropped output).
    cons_test_echo_capture(true);                // reset the capture buffer
    u32 drain1 = cons_test_drain_count();
    long acc = cons_output_write("WORLD", 5);
    u32 silent_cap   = cons_test_echo_captured(cap, sizeof(cap));
    u32 silent_drain = cons_test_drain_count() - drain1;

    // UN-SILENCE: serial output returns.
    long r0 = cons_set_mode_cmd("serialsilent 0", 14, false);
    bool clr_ok = !cons_test_serial_silent();
    cons_test_echo_capture(true);
    (void)cons_output_write("BACK", 4);
    u32 back_cap = cons_test_echo_captured(cap, sizeof(cap));

    // A malformed arg (not 0|1) rejects the whole write and leaves LOUD.
    long bad = cons_set_mode_cmd("serialsilent 2", 14, false);
    bool still_loud = !cons_test_serial_silent();

    // AUDIT F1: silence must never outlive the renderer that justifies it. Re-
    // silence, then CLOSE the drain (the renderer-death / last-close path): the
    // serial sink must RESUME (else a dead renderer strands the console with no
    // output sink at all). Fails-without-fix: the pre-fix gate honored
    // serial_silent unconditionally, so this capture would stay empty.
    (void)cons_set_mode_cmd("serialsilent 1", 14, false);
    cons_drain_close();                          // the renderer dies / last close
    cons_test_echo_capture(true);
    (void)cons_output_write("GONE", 4);
    u32 after_death_cap = cons_test_echo_captured(cap, sizeof(cap));
    bool cleared_on_death = !cons_test_serial_silent();

    cons_test_echo_capture(false);

    TEST_EXPECT_EQ(r1, 14L, "serialsilent 1 accepted on a renderer consctl");
    TEST_ASSERT(set_ok, "the verb SET the flag");
    TEST_EXPECT_EQ((long)loud_cap,   5L, "LOUD: serial sink got the 5 bytes");
    TEST_EXPECT_EQ((long)loud_drain, 5L, "LOUD: drain tap got the 5 bytes");
    TEST_EXPECT_EQ((long)silent_cap,   0L, "SILENT: serial sink got NOTHING (the 1b gate)");
    TEST_EXPECT_EQ((long)silent_drain, 5L, "SILENT: drain tap STILL got the 5 bytes");
    TEST_EXPECT_EQ(acc, 5L, "SILENT: cons_output_write reports a FULL write");
    TEST_EXPECT_EQ(r0, 14L, "serialsilent 0 accepted");
    TEST_ASSERT(clr_ok, "the verb CLEARED the flag");
    TEST_EXPECT_EQ((long)back_cap, 4L, "UN-SILENCED: serial output restored");
    TEST_EXPECT_EQ(bad, -1L, "a malformed serialsilent arg is rejected");
    TEST_ASSERT(still_loud, "a rejected write does not change the flag");
    TEST_EXPECT_EQ((long)after_death_cap, 4L,
                   "F1: a dead renderer (drain closed) RESTORES serial output");
    TEST_ASSERT(cleared_on_death, "F1: the flag is cleared on the renderer's last close");
    cons_settle_mgr();
}

// DISPLAY-MODES.md 1b audit F2: a SAK (the operator's demand for the trusted
// path on the emergency serial medium) must restore serial output even when the
// renderer is ALIVE -- the gate's drain_armed condition (F1) does NOT lift the
// silence here, so only the F2 clear in proc_console_sak does. On virtio-gpu
// media the trusted path STAYS on serial (TRUSTED-PATH.md section 7), so a muted
// serial there swallows the post-SAK trusted prompt. FAILS-WITHOUT-FIX: the
// pre-fix SAK path left serial_silent set.
void test_cons_serial_silent_sak_restores(void) {
    cons_test_reset();
    (void)cons_drain_open();                     // renderer up: the drain is ARMED

    // Clean console-authority state, so the SAK is a fail-safe no-op that touches
    // only the serial-silence flag (no stale owner/trusted from a prior test).
    proc_set_console_owner(NULL);
    proc_set_console_trusted(NULL);

    (void)cons_set_mode_cmd("serialsilent 1", 14, false);
    bool set_ok = cons_test_serial_silent();     // silenced, drain still armed

    proc_console_sak();                          // the operator's SAK

    bool cleared = !cons_test_serial_silent();
    cons_settle_mgr();

    TEST_ASSERT(set_ok, "renderer set serial_silent while alive (drain armed)");
    TEST_ASSERT(cleared, "F2: SAK cleared serial_silent -- trusted serial path restored");
}

// More than the console's TX ring holds.
#define TXW_FILL_MAX 9216u
static u8 *fx_txw_fill(void) {
    static void *slot;
    return test_fixture(&slot, TXW_FILL_MAX);
}

// What one write brought to each of the two media.
struct media { u32 serial, screen; };
static struct media media_of(long (*put)(const void *, long), const char *s, long n, long *wrote) {
    u8 cap[16];
    struct media m;
    u32 before = cons_test_drain_count();
    cons_test_echo_capture(true);
    *wrote = put(s, n);
    m.serial = cons_test_echo_captured(cap, sizeof cap);
    m.screen = cons_test_drain_count() - before;
    cons_test_echo_capture(false);
    return m;
}
static bool media_are(struct media m, u32 serial, u32 screen) {
    return m.serial == serial && m.screen == screen;
}

// Vote M134: the log and the screen. With `logserial 1` what comes through cons_log_write
// goes to the serial line alone, also when that is silenced for everybody else; what a
// program writes to the console stays where it was. The word ends with the renderer.
void test_cons_log_off_the_screen(void) {
    enum { PLAIN, APART, OTHERS, QUIET, OTHERS_QUIET, COOKED, OTHERS_RAW, GONE, BACK, NEXT, N };
    struct media m[N];
    long w[N];
    cons_test_reset();
    int opened = cons_drain_open();

    m[PLAIN] = media_of(cons_log_write, "HELLO", 5, &w[PLAIN]);
    long set = cons_set_mode_cmd("logserial 1", 11, false);
    bool is_set = cons_test_log_serial(), still_loud = !cons_test_serial_silent();
    m[APART]  = media_of(cons_log_write, "HELLO", 5, &w[APART]);
    m[OTHERS] = media_of(cons_output_write, "HELLO", 5, &w[OTHERS]);
    (void)cons_set_mode_cmd("serialsilent 1", 14, false);
    m[QUIET]        = media_of(cons_log_write, "HELLO", 5, &w[QUIET]);
    m[OTHERS_QUIET] = media_of(cons_output_write, "HELLO", 5, &w[OTHERS_QUIET]);
    // The log's line ends are its own: the modes are those of whoever has the screen.
    cons_test_set_termios(0u);
    m[COOKED]     = media_of(cons_log_write, "HI\n", 3, &w[COOKED]);
    m[OTHERS_RAW] = media_of(cons_output_write, "HI\n", 3, &w[OTHERS_RAW]);

    long two = cons_set_mode_cmd("logserial 2", 11, false);
    long run_on = cons_set_mode_cmd("logserial0", 10, false);
    long both = cons_set_mode_cmd("logserial 0 serialsilent 3", 26, false);
    bool kept = cons_test_log_serial();
    long off = cons_set_mode_cmd("logserial 0", 11, false);
    m[GONE] = media_of(cons_log_write, "HELLO", 5, &w[GONE]);

    // A renderer says it before it opens the drain, so no line comes between.
    cons_drain_close();
    (void)cons_set_mode_cmd("logserial 1", 11, false);
    int again = cons_drain_open();
    m[BACK] = media_of(cons_log_write, "HELLO", 5, &w[BACK]);
    cons_drain_close();
    bool ended = !cons_test_log_serial();
    int next = cons_drain_open();
    m[NEXT] = media_of(cons_log_write, "HELLO", 5, &w[NEXT]);
    cons_drain_close();
    cons_test_reset();
    cons_settle_mgr();

    TEST_ASSERT(opened == 0 && again == 0 && next == 0, "the drain opens each time");
    TEST_ASSERT(media_are(m[PLAIN], 5, 5), "unasked, the log goes to both");
    TEST_EXPECT_EQ(set, 11L, "a renderer's consctl takes the verb");
    TEST_ASSERT(is_set && still_loud, "it sets the one flag and not the other");
    TEST_ASSERT(media_are(m[APART], 5, 0), "asked, the log is on the serial line and not on the screen");
    TEST_ASSERT(media_are(m[OTHERS], 5, 5), "what a program writes to the console goes to both");
    TEST_ASSERT(media_are(m[QUIET], 5, 0), "the log reaches a silenced serial line");
    TEST_ASSERT(media_are(m[OTHERS_QUIET], 0, 5), "and nothing else does");
    TEST_ASSERT(media_are(m[COOKED], 4, 0), "the log ends its lines whatever the modes are");
    TEST_ASSERT(media_are(m[OTHERS_RAW], 0, 3), "the screen has the modes");
    TEST_ASSERT(two == -1 && run_on == -1 && both == -1 && kept, "a malformed word changes nothing");
    TEST_EXPECT_EQ(off, 11L, "the verb takes 0");
    TEST_ASSERT(media_are(m[GONE], 0, 5), "then the log is as any other output");
    TEST_ASSERT(media_are(m[BACK], 5, 0), "said before the drain opens, it holds from the first line");
    TEST_ASSERT(ended && media_are(m[NEXT], 5, 5), "it ends with the renderer that said it");
    TEST_ASSERT(w[APART] == 5 && w[QUIET] == 5 && w[COOKED] == 3, "each write is reported whole");
}

// A line of the kernel's that is for the serial log alone, and one for both.
void test_cons_line_for_the_serial_side(void) {
    static const char text[] = "cons: a line for the serial log\n";
    const u32 n = sizeof text;                  // its line end is two bytes, and there is no NUL
    u8 bytes[64];
    struct cons_diag_line l;
    cons_diag_line_init(&l, bytes, sizeof bytes);
    cons_test_reset();
    const int opened = cons_drain_open();
    const u32 before = cons_test_drain_count();
    cons_diag_line_puts(&l, text);
    cons_diag_line_say(&l);
    const u32 said = cons_test_drain_count() - before, left = l.len;
    cons_diag_line_puts(&l, text);
    const bool landed = cons_diag_line_emit_serial(&l);
    const u32 serial = cons_test_drain_count() - before;
    cons_diag_line_puts(&l, text);
    const bool both = cons_diag_line_emit(&l);
    const u32 tapped = cons_test_drain_count() - before;
    cons_drain_close();
    cons_test_reset();
    TEST_EXPECT_EQ(opened, 0, "the screen's side is there");
    TEST_ASSERT(landed && both && left == 0 && l.len == 0, "each line went out, and the next one starts empty");
    TEST_ASSERT(said == 0 && serial == 0, "neither is on the screen");
    TEST_EXPECT_EQ(tapped, n, "where the third one is");
}

static u32 g_lines_behind;
static void push_a_line_behind(void) {
    static const u8 text[] = "x\n";
    u8 bytes[8];
    struct cons_diag_line l;
    if (!g_lines_behind) return;
    g_lines_behind--;
    cons_diag_line_init(&l, bytes, sizeof bytes);
    cons_diag_line_puts(&l, (const char *)text);
    (void)cons_diag_line_emit_serial(&l);
}

// A line that waits for its room in a full ring goes in behind all that is there, and does not
// keep the room afterwards.
void test_cons_line_waits_for_its_room(void) {
    static const char text[] = "cons: a line for a full ring\n";
    const u32 cap = cons_test_tx_ring_capacity(), n = sizeof text;
    u8 bytes[64], tail[sizeof text + 1];
    struct cons_diag_line l;
    cons_diag_line_init(&l, bytes, sizeof bytes);
    cons_test_reset();
    (void)cons_kernel_flush();
    for (u32 i = 0; i < TXW_FILL_MAX; i++) fx_txw_fill()[i] = (u8)' ';
    uart_test_tx_stall(true);
    const long filled = cons_output_write(fx_txw_fill(), (long)cap);

    uart_test_tx_sink(40u, NULL);
    const u32 dropped = cons_test_tx_dropped();
    cons_diag_line_puts(&l, text);
    cons_diag_line_say(&l);
    const u32 lost_read = cons_test_tx_dropped() - dropped, read = cons_test_tx_ring_count();
    cons_test_tx_ring_free(read - (n < read ? n : read), false);
    const u32 got = cons_test_tx_ring_peek(tail, sizeof tail);
    const long again = cons_output_write(fx_txw_fill(), (long)(cap - got));
    const u32 refilled = cons_test_tx_ring_count();
    cons_test_tx_ring_free(cap, true);

    // The role is there for the whole of the ring, also for what is pushed while it is waited for.
    (void)cons_output_write(fx_txw_fill(), 200);
    g_lines_behind = 4u;
    uart_test_tx_sink(40u, push_a_line_behind);
    const bool held = cons_kernel_writer_begin();
    const u32 left = cons_test_tx_ring_count(), pushed = 4u - g_lines_behind;
    if (held) cons_kernel_writer_end();
    // One that was too long for its buffer ends as a line all the same.
    cons_test_tx_ring_free(cap, true);
    u8 cut[12];
    cons_diag_line_init(&l, bytes, sizeof cut);
    cons_diag_line_puts(&l, text);
    cons_diag_line_say(&l);
    const u32 cut_len = cons_test_tx_ring_peek(cut, sizeof cut), cut_all = cons_test_tx_ring_count();
    uart_test_tx_stall(false);
    cons_test_tx_ring_free(cap, true);
    cons_test_reset();
    u32 same = 0;
    while (same + 2u < n && same < got && tail[same] == (u8)text[same]) same++;

    TEST_EXPECT_EQ(filled, (long)cap, "the ring is full");
    TEST_ASSERT(lost_read == 0u && read == cap - 40u + n, "on a wire that is read it goes in, and none of it is counted as lost");
    TEST_ASSERT(got == n && same == n - 2u && tail[n - 2u] == (u8)'\r' && tail[n - 1u] == (u8)'\n', "behind all that was there, and whole");
    TEST_ASSERT(again == (long)(cap - n) && refilled == cap, "the room is the writers' again");
    TEST_ASSERT(held && pushed == 4u && left == 0u, "the role comes with an empty ring");
    TEST_ASSERT(cut_all == sizeof cut && cut_len == sizeof cut && cut[9] == (u8)text[9] && cut[10] == (u8)'\r' && cut[11] == (u8)'\n', "a line that was cut has its end");
}

static u32 g_wire_stands;
static void stand_a_while(void) { if (--g_wire_stands == 0u) uart_test_tx_sink(40u, NULL); }
static void stand_from_now_on(void) { uart_test_tx_sink(0u, NULL); }
static u32  g_beside_waits;
static bool g_beside_in_time;
static void start_beside(void) {
    if (g_beside_waits++ == 0u) (void)test_beside_start();
    else if (test_beside_ran()) g_beside_in_time = true;
}

// How much of the line was lost, and how often the wire was waited for.
static u32 say_a_line(const char *text, u32 *waits) {
    u8 bytes[64];
    struct cons_diag_line l;
    cons_diag_line_init(&l, bytes, sizeof bytes);
    const u32 lost = cons_test_tx_dropped(), before = uart_test_tx_waits_out();
    cons_diag_line_puts(&l, text);
    cons_diag_line_say(&l);
    *waits = uart_test_tx_waits_out() - before;
    return cons_test_tx_dropped() - lost;
}

static u32 say_in_a_full_ring(const char *text, u32 a_wait, void (*behind)(void), u32 *waits) {
    (void)cons_output_write(fx_txw_fill(), (long)(cons_test_tx_ring_capacity() - cons_test_tx_ring_count()));
    uart_test_tx_sink(a_wait, behind);
    return say_a_line(text, waits);
}

// The record has a line as it goes into the ring, once, and one that the full ring refuses.
void test_cons_ring_and_record(void) {
    static const char text[] = "cons: a line for the record\n";
    const u32 cap = cons_test_tx_ring_capacity(), n = sizeof text;
    const struct uart_kept *const log = uart_kept();
    u8 bytes[64];
    struct cons_diag_line l;
    cons_diag_line_init(&l, bytes, sizeof bytes);
    cons_test_reset();
    (void)cons_kernel_flush();
    const u64 before = log->written;
    cons_diag_line_puts(&l, text);
    const bool said = cons_diag_line_emit_serial(&l);
    (void)cons_kernel_flush();
    const u64 grown = log->written - before;
    u32 same = 0;
    while (same + 2u < n && log->text[(before + same) % UART_KEPT] == text[same]) same++;

    for (u32 i = 0; i < TXW_FILL_MAX; i++) fx_txw_fill()[i] = (u8)' ';
    uart_test_tx_stall(true);
    u32 aside = uart_test_kept_aside();
    const long filled = cons_output_write(fx_txw_fill(), (long)cap);
    const u32 full = uart_test_kept_aside() - aside;
    aside = uart_test_kept_aside();
    cons_diag_line_puts(&l, text);
    const bool refused = !cons_diag_line_emit_serial(&l);
    const u32 kept = uart_test_kept_aside() - aside;
    uart_test_tx_stall(false);
    cons_test_tx_ring_free(cap, true);
    cons_test_reset();

    TEST_ASSERT(said && grown == n && same == n - 2u, "what goes into the ring is in the record, once");
    TEST_ASSERT(filled == (long)cap && full == cap, "all that the ring took");
    TEST_ASSERT(refused && kept == n, "and a line for which it had no room");
}

static int ring_is_empty(void *arg) {
    (void)arg;
    return cons_test_tx_ring_count() == 0u;
}

// A console without an interrupt has a thread that empties the ring. The wait's own condition is
// asked again as it ends, so it needs nobody to wake it.
void test_cons_ring_empties_by_the_clock(void) {
    static struct Rendez r = RENDEZ_INIT;
    cons_test_reset();
    (void)cons_kernel_flush();
    uart_test_tx_stall(true);
    const long said = cons_output_write((const u8 *)"\r", 1);
    const u32 there = cons_test_tx_ring_count();
    uart_test_tx_stall(false);
    if (cons_test_tx_polled())
        for (u32 i = 0; i < 50u && !ring_is_empty(NULL); i++) (void)tsleep(&r, ring_is_empty, NULL, timer_now_ns() + 20000000ull);
    else
        cons_tx_drain_from_irq();
    const u32 left = cons_test_tx_ring_count();
    cons_test_tx_ring_free(1u, true);
    cons_test_reset();
    TEST_ASSERT(said == 1 && there == 1u, "a byte is in the ring, and no interrupt is on for it");
    TEST_EXPECT_EQ(left, 0u, "it goes out all the same");
}

// Over an empty ring that thread sleeps without a clock: whoever leaves a byte there wakes it. A
// console with an interrupt has no such thread and is lent one.
static struct test_dying g_tx_poller;

static void tx_polls(void *arg) {
    (void)arg;
    cons_tx_poll_main();
}

void test_cons_a_byte_left_wakes_the_clock(void) {
    const u32 cap = cons_test_tx_ring_capacity();
    const bool own = cons_test_tx_polled();
    cons_test_reset();
    (void)cons_kernel_flush();
    uart_test_tx_stall(true);
    bool rested = false;
    if (own || test_dying_start(&g_tx_poller, tx_polls, NULL, /*dead_now=*/false)) {
        TEST_YIELD_UNTIL_SOFT(cons_test_tx_poll_rests());
        rested = cons_test_tx_poll_rests();
    }
    const long said = cons_output_write(" ", 1);
    const u32 there = cons_test_tx_ring_count();
    uart_test_tx_takes(cap);
    if (rested) TEST_YIELD_UNTIL_SOFT(cons_test_tx_ring_count() == 0u);
    const u32 left = cons_test_tx_ring_count();
    uart_test_tx_stall(false);
    cons_test_tx_ring_free(cap, true);
    if (g_tx_poller.proc) {
        cons_test_tx_poll_ends(true);
        TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_tx_poller));
        cons_test_tx_poll_ends(false);
        test_dying_reap(&g_tx_poller);
    }
    cons_settle_mgr();
    TEST_ASSERT(rested, "the thread sleeps over an empty ring");
    TEST_ASSERT(said == 1L && there == 1u, "a byte stays in the ring, and no interrupt is on for it");
    TEST_EXPECT_EQ(left, 0u, "the thread takes it to the wire, which goes on");
}

// The same on a wire that stands for a while, one on which what is typed is echoed all the time,
// one that stops for good, and before there is a ring.
void test_cons_line_on_a_wire_that_stands(void) {
    static const char text[] = "cons: a line for a full ring\n";
    const u32 cap = cons_test_tx_ring_capacity(), n = sizeof text;
    u8 tail[sizeof text];
    cons_test_reset();
    (void)cons_kernel_flush();
    for (u32 i = 0; i < TXW_FILL_MAX; i++) fx_txw_fill()[i] = (u8)' ';
    uart_test_tx_stall(true);
    cons_test_tx_ring_free(cap, true);

    u32 stood_waits, echo_waits, waits;
    g_wire_stands = 30u;
    const u32 stood = say_in_a_full_ring(text, 0u, stand_a_while, &stood_waits);
    cons_test_tx_ring_free(cap, true);

    // Each wait makes room for three bytes, and an echo of three is there for it.
    g_lines_behind = cap * 2u;
    (void)say_in_a_full_ring(text, 3u, push_a_line_behind, &echo_waits);
    const u32 echoed = cap * 2u - g_lines_behind;
    g_lines_behind = 0u;
    cons_test_tx_ring_free(cons_test_tx_ring_count() - n, false);
    const u32 got = cons_test_tx_ring_peek(tail, sizeof tail);
    cons_test_tx_ring_free(cap, true);

    g_beside_waits = 0u;
    g_beside_in_time = false;
    const struct sched_body body = sched_body_begin();
    (void)say_in_a_full_ring(text, 3u, start_beside, &waits);
    sched_body_end(body);
    const bool beside = test_beside_end();
    cons_test_tx_ring_free(cap, true);

    u32 last_waits, unread_waits, known_waits;
    const u32 last = say_in_a_full_ring(text, 1u, stand_from_now_on, &last_waits);
    const u32 aside = uart_test_kept_aside();
    u32 lost = say_a_line(text, &unread_waits);
    lost += say_a_line(text, &known_waits);
    const u32 untouched = cons_test_tx_ring_count(), kept = uart_test_kept_aside() - aside;
    // It goes on: four bytes leave in the interrupt, which is not enough for the line.
    uart_test_tx_sink(4u, NULL);
    (void)uart_tx_drain_sync();
    const u32 goes_on = say_a_line(text, &waits);
    cons_test_tx_ring_free(cap, true);
    uart_test_tx_stall(false);

    cons_test_tx_disarm();
    (void)say_a_line(text, &waits);
    const u32 stays = cons_test_tx_ring_count();
    cons_tx_arm();
    cons_test_tx_ring_free(cap, true);
    cons_test_reset();
    u32 same = 0;
    while (same + 2u < n && same < got && tail[same] == (u8)text[same]) same++;

    TEST_ASSERT(stood == 0u && stood_waits > 30u, "a wire that stands for a while and goes on has the line");
    TEST_ASSERT(got == n && same == n - 2u && tail[n - 1u] == (u8)'\n', "what is echoed does not keep it out");
    TEST_ASSERT(echoed == echo_waits && echo_waits == n / 3u, "though there was an echo for each room that came free");
    TEST_ASSERT(beside && g_beside_in_time, "another thread has the CPU between two waits");
    TEST_ASSERT(last == n && last_waits != 0u, "a wire that stops loses it, and it is counted");
    TEST_ASSERT(unread_waits != 0u && known_waits == 0u, "one from which nothing went in a whole wait is not waited for again");
    TEST_ASSERT(lost == 2u * n && untouched == cap - 1u, "the lines are all that is lost");
    TEST_EXPECT_EQ(kept, 2u * n, "and they are in the record");
    TEST_EXPECT_EQ(goes_on, 0u, "until something goes");
    TEST_ASSERT(stays == 0u, "without a ring a line goes to the wire itself");
}

// Whoever carries a shutdown through speaks to the person in front of the screen
// (docs/POWER-DESIGN.md section 5): with line ends of its own, on both media, and whole on
// the screen though nobody takes from the serial line. The rest of the log stays off it.
void test_cons_log_of_the_keeper(void) {
    enum { SESSIONS, CLOSING, KEEPER, COOKED, UNSILENCED, STALLED, AFTER, N };
    struct media m[N];
    long w[N];
    struct Proc *p = current_thread()->proc;
    const u32 cap = cons_test_tx_ring_capacity();
    cons_test_reset();
    int opened = cons_drain_open();
    (void)cons_set_mode_cmd("logserial 1 serialsilent 1", 26, false);
    m[SESSIONS] = media_of(cons_log_write, "HELLO", 5, &w[SESSIONS]);
    proc_sessions_close(SESSIONS_END_OFF);
    m[CLOSING] = media_of(cons_log_write, "HELLO", 5, &w[CLOSING]);
    proc_sessions_reopen_for_test();

    __atomic_fetch_or(&p->proc_flags, PROC_FLAG_POWER_KEEPER, __ATOMIC_RELAXED);
    m[KEEPER] = media_of(cons_log_write, "HELLO", 5, &w[KEEPER]);
    cons_test_set_termios(0u);                  // as a program that was ended may leave it
    m[COOKED] = media_of(cons_log_write, "HI\n", 3, &w[COOKED]);
    // The ring is filled with no renderer there, so none of that is in the drain.
    cons_drain_close();
    uart_test_tx_stall(true);
    for (u32 i = 0; i < TXW_FILL_MAX; i++) fx_txw_fill()[i] = (u8)' ';
    (void)cons_output_write(fx_txw_fill(), (long)(cap + 64u));
    const u32 full = cons_test_tx_ring_count();
    opened |= cons_drain_open();
    // First as it is before the renderer silences the line, and after a BREAK on it.
    (void)cons_set_mode_cmd("logserial 1", 11, false);
    u32 before = cons_test_drain_count();
    w[UNSILENCED] = cons_log_write("HELLO", 5);
    m[UNSILENCED] = (struct media){ 0, cons_test_drain_count() - before };
    (void)cons_set_mode_cmd("serialsilent 1", 14, false);
    before = cons_test_drain_count();
    w[STALLED] = cons_log_write("HELLO", 5);
    uart_test_tx_stall(false);
    m[STALLED] = (struct media){ 0, cons_test_drain_count() - before };
    cons_test_tx_ring_free(cap, true);
    __atomic_fetch_and(&p->proc_flags, ~PROC_FLAG_POWER_KEEPER, __ATOMIC_RELAXED);

    m[AFTER] = media_of(cons_log_write, "HELLO", 5, &w[AFTER]);
    cons_drain_close();
    cons_test_reset();
    cons_settle_mgr();

    TEST_EXPECT_EQ(opened, 0, "the drain opens");
    TEST_ASSERT(media_are(m[SESSIONS], 5, 0), "the log is off the screen");
    TEST_ASSERT(media_are(m[CLOSING], 5, 0), "also while the sessions are being closed");
    TEST_ASSERT(m[KEEPER].screen == 5, "what the keeper of /ctl/power says is on the screen");
    TEST_ASSERT(m[KEEPER].serial == 5, "and on the serial line, silenced or not");
    TEST_ASSERT(media_are(m[COOKED], 4, 4), "with line ends of its own on both");
    TEST_EXPECT_EQ(full, cap, "the ring is full and nobody takes from it");
    TEST_ASSERT(m[UNSILENCED].screen == 5 && w[UNSILENCED] == 5, "a serial line that stands still cuts nothing on the screen");
    TEST_ASSERT(m[STALLED].screen == 5 && w[STALLED] == 5, "nor does one that is silenced for the rest");
    TEST_ASSERT(media_are(m[AFTER], 5, 0), "nobody else's is");
}

// Vote 73: the serial side queue. cons_rx_receive is the PL011 drain's entry and
// never refuses. Behind a full raw ring, a BREAK and an ISIG Ctrl-C act as read
// while data waits its turn; the reader's drain moves it, in order, and the
// queued Ctrl-C never becomes data. Sample under the mgr hold, reset (which
// clears both flags) before releasing it, then assert (#133).
void test_cons_rx_side_sak_and_intr_behind_full_ring(void) {
    static u8 sbuf[1024];
    cons_test_reset();                           // raw + ISIG, the boot default
    cons_test_mgr_hold(true);
    while (cons_rx_input((u8)0xAAu, false)) { }
    cons_rx_receive((u8)'a', false);
    cons_rx_receive((u8)'b', false);
    cons_rx_receive(0x03u, false);
    bool intr   = cons_test_intr_pending();
    cons_test_intr_consume();                    // posted, as console_mgr would
    cons_rx_receive(0x00u, true);
    bool sak    = cons_test_sak_pending();
    cons_rx_receive((u8)'c', false);
    u32  queued = cons_test_side_count();
    u32  ring0  = cons_test_rx_count();
    long first  = cons_drain(sbuf, (long)sizeof(sbuf));
    u32  ring1  = cons_test_rx_count();
    long second = (ring1 > 0u) ? cons_drain(sbuf, (long)sizeof(sbuf)) : 0;
    bool abc    = second == 3 && sbuf[0] == (u8)'a' && sbuf[1] == (u8)'b' && sbuf[2] == (u8)'c';
    u32  left   = cons_test_side_count();
    bool again  = cons_test_intr_pending();
    cons_test_reset();
    cons_test_mgr_hold(false);

    TEST_ASSERT(intr, "a Ctrl-C behind a full ring signals as read");
    TEST_ASSERT(!again, "and only then: its move raised no second interrupt");
    TEST_ASSERT(sak,  "a BREAK behind a full ring is the SAK as read");
    TEST_EXPECT_EQ((long)queued, 4L, "a, b, the signalled Ctrl-C and c wait; the BREAK does not");
    TEST_EXPECT_EQ((long)ring0, 512L, "nothing jumped the queue into the ring");
    TEST_EXPECT_EQ(first, 512L, "the reader drains the filler");
    TEST_EXPECT_EQ((long)ring1, 3L, "and its drain moved the queue: three data bytes");
    TEST_ASSERT(abc, "a, b, c in order; the queued Ctrl-C is not data");
    TEST_EXPECT_EQ((long)left, 0L, "the queue is empty after the move");
    cons_settle_mgr();
}

// Vote 73: a Ctrl-C that has to wait signals at once but discards in order. The
// partial line typed before it goes and the line after it survives, exactly as
// with room in the ring. Without the in-order marker "xyz" would survive into
// the next line. A canonical read ends at its line, so the two lines take two reads.
void test_cons_rx_side_cooked_intr_in_order(void) {
    static u8 cbuf[1024];
    cons_test_reset();
    cons_test_mgr_hold(true);
    for (u32 i = 0; i < 512u - 3u; i++) cons_rx_input((u8)(0x80u | (i & 0x7fu)), false);
    cons_test_set_termios(CONS_ICANON | CONS_ISIG);   // cooked, no echo; room 3
    const char *in = "abc\nxyz";
    for (int i = 0; in[i]; i++) cons_rx_receive((u8)in[i], false);
    u32  line   = cons_test_line_len();
    cons_rx_receive(0x03u, false);
    bool intr   = cons_test_intr_pending();
    cons_rx_receive((u8)'q', false);
    cons_rx_receive((u8)'\n', false);
    u32  queued = cons_test_side_count();
    long first  = cons_drain(cbuf, (long)sizeof(cbuf));
    long second = 0;
    for (int r = 0; r < 2 && cons_test_rx_count() > 0u; r++)
        second += cons_drain(cbuf + second, (long)sizeof(cbuf) - second);
    const char *want = "abc\nq\n";
    bool exact  = second == 6;
    for (int i = 0; exact && i < 6; i++) exact = cbuf[i] == (u8)want[i];
    u32  line1  = cons_test_line_len();
    cons_test_reset();
    cons_test_mgr_hold(false);

    TEST_EXPECT_EQ((long)line, 3L, "abc assembles: ordinary cooked bytes need no ring room");
    TEST_ASSERT(intr, "the waiting Ctrl-C signalled as read");
    TEST_EXPECT_EQ((long)queued, 7L, "the refused Enter, x y z, the Ctrl-C, q, Enter wait");
    TEST_EXPECT_EQ(first, 509L, "the reader drains the filler");
    TEST_ASSERT(exact, "abc NL q NL: the Ctrl-C discarded xyz in its place, nothing else");
    TEST_EXPECT_EQ((long)line1, 0L, "nothing left assembling");
    cons_settle_mgr();
}

// Vote 73, the audit's second half: with more than 255 bytes committed and
// unread, cooked typing still assembles and nothing waits. The old drain
// reserved a whole line's room before reading any byte, so RX paused here.
void test_cons_rx_side_cooked_typing_past_half(void) {
    cons_test_reset();
    for (u32 i = 0; i < 300u; i++) cons_rx_input((u8)'A', false);
    cons_test_set_termios(CONS_ICANON | CONS_ISIG);
    for (int i = 0; i < 10; i++) cons_rx_receive((u8)'t', false);
    u32 line   = cons_test_line_len();
    u32 queued = cons_test_side_count();
    u32 ring   = cons_test_rx_count();
    cons_test_reset();

    TEST_EXPECT_EQ((long)line, 10L, "ten typed bytes assemble behind 300 unread");
    TEST_EXPECT_EQ((long)queued, 0L, "none of them waits");
    TEST_EXPECT_EQ((long)ring, 300L, "the ring is untouched");
}

// Vote 73 decides a waiting byte when the drain reads it. A Ctrl-C read with ISIG
// clear is data, and stays data when ISIG is set before it moves into the ring.
void test_cons_rx_side_literal_intr_stays_data(void) {
    static u8 lbuf[1024];
    cons_test_reset();
    cons_test_mgr_hold(true);
    cons_test_set_termios(0u);                   // raw, ISIG clear
    while (cons_rx_input((u8)0xAAu, false)) { }
    cons_rx_receive(0x03u, false);
    bool intr0  = cons_test_intr_pending();
    u32  queued = cons_test_side_count();
    cons_test_set_termios(CONS_ISIG);
    long first  = cons_drain(lbuf, (long)sizeof(lbuf));
    u32  ring1  = cons_test_rx_count();
    long second = (ring1 > 0u) ? cons_drain(lbuf, (long)sizeof(lbuf)) : 0;
    bool data   = second == 1 && lbuf[0] == 0x03u;
    bool intr1  = cons_test_intr_pending();
    cons_test_reset();
    cons_test_mgr_hold(false);

    TEST_ASSERT(!intr0, "a Ctrl-C read with ISIG clear signals nothing");
    TEST_EXPECT_EQ((long)queued, 1L, "it waits behind the full ring");
    TEST_EXPECT_EQ(first, 512L, "the reader drains the filler");
    TEST_ASSERT(data, "the move hands it on as data");
    TEST_ASSERT(!intr1, "ISIG set meanwhile does not make it an interrupt");
    cons_settle_mgr();
}

// Vote 73: past the queue's capacity the newest byte is dropped and counted; a
// Ctrl-C there takes the newest entry's place (that byte counted), a second
// adds nothing, and the SAK still acts. What drains is the queue's data in
// order and nothing else.
void test_cons_rx_side_full_drops_and_counts(void) {
    static u8 fbuf[1024];
    cons_test_reset();
    cons_test_mgr_hold(true);
    while (cons_rx_input((u8)0xAAu, false)) { }
    for (u32 i = 0; i < 4095u; i++) cons_rx_receive((u8)'d', false);
    cons_rx_receive((u8)'e', false);
    for (int i = 0; i < 5; i++) cons_rx_receive((u8)'f', false);
    u32  full    = cons_test_side_count();
    u32  drops5  = cons_rx_drop_side();
    cons_rx_receive(0x03u, false);
    cons_rx_receive(0x03u, false);
    bool intr    = cons_test_intr_pending();
    u32  drops6  = cons_rx_drop_side();
    cons_rx_receive(0x00u, true);
    bool sak     = cons_test_sak_pending();
    long filler  = cons_drain(fbuf, (long)sizeof(fbuf));
    long total   = 0;
    bool only_d  = true;
    for (int round = 0; round < 64 && cons_test_rx_count() > 0u; round++) {
        long n = cons_drain(fbuf, (long)sizeof(fbuf));
        for (long i = 0; i < n; i++) if (fbuf[i] != (u8)'d') only_d = false;
        total += n;
    }
    u32  left    = cons_test_side_count();
    cons_test_reset();
    cons_test_mgr_hold(false);

    TEST_EXPECT_EQ((long)full, 4096L, "the queue holds its capacity");
    TEST_EXPECT_EQ((long)drops5, 5L, "the five past it are dropped and counted");
    TEST_ASSERT(intr, "a Ctrl-C at a full queue still signals");
    TEST_EXPECT_EQ((long)drops6, 6L, "it displaced the newest byte, counted; the second added nothing");
    TEST_ASSERT(sak, "the SAK acts at a full queue");
    TEST_EXPECT_EQ(filler, 512L, "the filler drains first");
    TEST_EXPECT_EQ(total, 4095L, "then the 4095 queued data bytes");
    TEST_ASSERT(only_d, "all of them d: the displaced e, the dropped f and both Ctrl-Cs are not data");
    TEST_EXPECT_EQ((long)left, 0L, "the queue empties");
    cons_settle_mgr();
}

// #129 defect (1): cons_feed_write -- the graphical console's keyboard -- must
// report a SHORT count when the ring fills, not claim it took everything.
//
// Pre-#129 the feed was the one UNGATED producer: it called cons_rx_input per
// byte unconditionally and returned n regardless, so a full ring ate keystrokes
// while telling the renderer they had landed. The serial console had #174
// back-pressure; the framebuffer console had a lie. Revert `return i` to
// `return n` and this test fails on the count.
void test_cons_feed_write_short_on_full(void) {
    static u8 feed[64];
    for (u32 i = 0; i < sizeof(feed); i++) feed[i] = (u8)(0x80u | (i & 0x7fu));

    cons_test_reset();
    // Leave exactly 10 slots, then offer 64.
    for (u32 i = 0; i < 512u - 10u; i++) cons_rx_input((u8)0xAAu, false);
    long got = cons_feed_write(feed, (long)sizeof(feed));
    TEST_EXPECT_EQ(got, 10L, "the feed reports exactly what the ring took");

    // What it took is a PREFIX -- the caller resumes at `got` losing nothing and
    // duplicating nothing.
    static u8 fbuf[1024];
    long n = cons_drain(fbuf, (long)sizeof(fbuf));
    TEST_EXPECT_EQ(n, 512L, "ring drained full");
    bool prefix_ok = true;
    for (long i = 0; i < 10; i++)
        if (fbuf[512 - 10 + i] != feed[i]) prefix_ok = false;
    TEST_ASSERT(prefix_ok, "the accepted bytes are the leading prefix, in order");

    // A wholly-full ring yields 0, which is a legal short write and not an error.
    for (u32 i = 0; i < 512u; i++) cons_rx_input((u8)0xAAu, false);
    TEST_EXPECT_EQ(cons_feed_write(feed, 1L), 0L, "full ring -> 0 accepted, not -1");
    cons_test_reset();
    cons_settle_mgr();
}

// A ^D that a line mode refused of the renderer's feed goes with that mode, for the renderer
// offers it again and the next reader is a shell's raw prompt. In line mode it is an end then, and
// one from a renderer that has dropped what was refused, or that was refused raw, is a key.
static long feed_refused_then(const u8 *held, long n, u32 refusing, u32 taking) {
    static u8 sink[1024];
    cons_test_reset();
    while (cons_rx_input((u8)'.', false)) { }
    cons_test_set_termios(refusing);
    long took = cons_feed_write(held, n);
    cons_test_set_termios(taking);
    (void)cons_try_drain(sink, (long)sizeof(sink));
    return took;
}
void test_cons_eof_refused_of_the_feed(void) {
    static const u8 held[] = { '\n', CONS_EOF }, more[] = { '\n', CONS_EOF, 'k', CONS_EOF };
    static const u8 other[] = { 'l', CONS_EOF }, key[] = { CONS_EOF };
    static u8 raw[8], alone[8], line[8], old[8], twice[8];
    sched();
    long refused = feed_refused_then(held, 2, CONS_ICANON, 0u);
    long more_n  = cons_feed_write(more, 4);
    long raw_n   = cons_try_drain(raw, (long)sizeof(raw));
    long next_n  = cons_feed_write(held, 2);
    long twice_n = cons_try_drain(twice, (long)sizeof(twice));

    refused += feed_refused_then(held, 2, CONS_ICANON, 0u);
    long key_n   = cons_feed_write(other, 2);
    long alone_n = cons_try_drain(alone, (long)sizeof(alone));

    refused += feed_refused_then(held, 2, CONS_ICANON, CONS_ICANON);
    long same_n  = cons_feed_write(held, 2);
    long line_n  = cons_try_drain(line, (long)sizeof(line));
    long end_n   = cons_try_drain(line + 4, 4);

    refused += feed_refused_then(key, 1, 0u, 0u);
    long old_n   = cons_feed_write(key, 1);
    long was_n   = cons_try_drain(old, (long)sizeof(old));
    cons_settle_mgr();

    TEST_EXPECT_EQ(refused, 0L, "premise: a full ring takes none of it, four times");
    TEST_EXPECT_EQ(more_n, 4L, "offered again to a raw mode, with more behind it, it is taken");
    TEST_EXPECT_EQ(raw_n, 3L, "but the ^D that the line mode refused is gone");
    TEST_ASSERT(raw[0] == '\n' && raw[1] == 'k' && raw[2] == CONS_EOF, "and the one behind it is a key");
    TEST_ASSERT(next_n == 2L && twice_n == 2L && twice[1] == CONS_EOF, "as the next is, in the same write once more");
    TEST_ASSERT(key_n == 2L && alone_n == 2L && alone[1] == CONS_EOF, "a renderer that dropped the rest sends a key");
    TEST_ASSERT(same_n == 2L && line_n == 1L && line[0] == '\n', "in line mode the line is a line");
    TEST_EXPECT_EQ(end_n, 0L, "and the ^D ends the input");
    TEST_ASSERT(old_n == 1L && was_n == 1L && old[0] == CONS_EOF, "one that raw mode refused is a key");
}

// #129's rule for a lone Ctrl-C holds for one behind a refused terminator in one
// write: it is not held up, and it takes the line with it. A raw one waits its turn.
void test_cons_feed_intr_behind_refused_line(void) {
    static const u8 cooked[] = { 'x', '\n', 'w', 0x03u, 'y' };
    static const u8 raw[] = { 'q', 0x03u };
    static const u8 lone[] = { 0x03u };
    static u8 sink[1024];

    cons_test_reset();
    cons_test_mgr_hold(true);
    while (cons_rx_input((u8)0xAAu, false)) { }
    cons_test_set_termios(CONS_ICANON | CONS_ISIG);
    long cooked_took = cons_feed_write(cooked, (long)sizeof(cooked));
    bool cooked_intr = cons_test_intr_pending();
    cons_test_mgr_hold(false);
    long full = cons_drain(sink, (long)sizeof(sink));
    (void)cons_rx_input((u8)'\n', false);
    long line = (cons_test_rx_count() > 0u) ? cons_drain(sink, (long)sizeof(sink)) : -1;
    u8 first = sink[0];

    cons_test_reset();
    cons_test_mgr_hold(true);
    while (cons_rx_input((u8)0xAAu, false)) { }
    long raw_took = cons_feed_write(raw, (long)sizeof(raw));
    bool raw_intr = cons_test_intr_pending();
    long lone_took = cons_feed_write(lone, (long)sizeof(lone));
    bool lone_intr = cons_test_intr_pending();
    cons_test_mgr_hold(false);
    cons_settle_mgr();

    TEST_EXPECT_EQ(cooked_took, 5L, "the Ctrl-C behind the refused line is not held up");
    TEST_ASSERT(cooked_intr, "the Ctrl-C behind the refused line raised its note");
    TEST_EXPECT_EQ(full, 512L, "the committed lines stand");
    TEST_EXPECT_EQ(line, 2L, "it took the line with it, and what followed it cooks");
    TEST_EXPECT_EQ((long)first, (long)'y', "what followed it is the line");
    TEST_EXPECT_EQ(raw_took, 0L, "a raw Ctrl-C waits its turn behind a refused byte");
    TEST_ASSERT(!raw_intr, "a raw Ctrl-C behind a refused byte raises nothing yet");
    TEST_EXPECT_EQ(lone_took, 1L, "alone, a raw Ctrl-C goes");
    TEST_ASSERT(lone_intr, "alone, a raw Ctrl-C raises its note");
}

// #95/#129: the input counters must actually COUNT, per site.
//
// A counter that can never fire is worse than no counter: a future zero reading
// would read as "nothing happened" when it only proves the instrument is dead.
// So this drives each site deliberately and asserts (a) the matching counter
// moves by the exact expected amount, and (b) the others do NOT -- attribution
// is the whole point, since a lumped counter would only move the question from
// "did we lose input?" to "where?".
//
// #129 changed what two of these MEASURE. The ring-full sites now count
// BACK-PRESSURE (the byte was refused and the producer still holds it), so the
// old "10 bytes past capacity were dropped" assertions become "10 were refused"
// -- same arithmetic, opposite meaning, which is exactly why the counters were
// renamed instead of quietly reinterpreted.
void test_cons_rx_drop_counters(void) {
    u32 bp_raw = 1, bp_flush = 1, d_line = 1, d_ring = 1;

    // (a) Raw arm, ring full. 522 offers into a 512-entry ring = 10 refusals.
    //     Fill bytes are >= 0x80 so ISIG (the boot default) cannot eat one as
    //     Ctrl-C.
    cons_test_reset();
    cons_rx_counters(&bp_raw, &bp_flush, &d_line, &d_ring);
    TEST_EXPECT_EQ((long)(bp_raw + bp_flush + d_line + d_ring), 0L,
                   "reset zeroes all four counters");
    for (int i = 0; i < 522; i++) cons_rx_input((u8)(0x80u | (i & 0x7fu)), false);
    cons_rx_counters(&bp_raw, &bp_flush, &d_line, &d_ring);
    TEST_EXPECT_EQ((long)bp_raw,  10L, "raw arm counts exactly the 10 refused past capacity");
    TEST_EXPECT_EQ((long)bp_flush, 0L, "a raw refusal is not attributed to the flush site");
    TEST_EXPECT_EQ((long)d_line,   0L, "a raw refusal is not attributed to the line site");
    TEST_EXPECT_EQ((long)d_ring,   0L, "no push failed after the room check authorized it");

    // (b) Cooked line-assembly overflow: CONS_LINE_MAX + 4 non-newline bytes
    //     under ICANON. The 4 past the bound are DROPPED un-echoed -- still a
    //     real drop after #129, deliberately (back-pressure here would wedge on
    //     a user who never presses Enter). No Enter yet, so nothing has reached
    //     the ring and the other sites must stay clean.
    cons_test_reset();
    TEST_EXPECT_EQ(cons_set_mode_cmd("+icanon", 7, true), 7L, "+icanon accepted");
    for (u32 i = 0; i < CONS_LINE_MAX + 4u; i++)
        cons_rx_input((u8)(0x80u | (i & 0x7fu)), false);
    cons_rx_counters(&bp_raw, &bp_flush, &d_line, &d_ring);
    TEST_EXPECT_EQ((long)d_line,   4L, "line assembly counts exactly the bytes past CONS_LINE_MAX");
    TEST_EXPECT_EQ((long)bp_raw,   0L, "a line drop is not attributed to the raw site");
    TEST_EXPECT_EQ((long)bp_flush, 0L, "a line drop is not attributed to the flush site");
    TEST_EXPECT_EQ((long)d_ring,   0L, "the line site does not touch the ring");

    // (c) Cooked FLUSH refusal -- the site the pre-#129 one-byte gate did not
    //     cover. Fill the ring to within 6 slots in raw mode, switch to ICANON,
    //     assemble 10 bytes, press Enter: the flush wants 11 and has 6.
    //
    //     Pre-#129 this LOST 5 bytes -- the tail, INCLUDING the newline. Now it
    //     refuses as a unit, so the assertions change shape entirely: ONE
    //     back-pressure event (not 5 drops), and -- the part that matters -- the
    //     line is still intact afterwards, so re-offering the terminator once the
    //     reader drains delivers the whole line.
    cons_test_reset();
    for (u32 i = 0; i < 512u - 6u; i++) cons_rx_input((u8)(0x80u | (i & 0x7fu)), false);
    TEST_EXPECT_EQ(cons_set_mode_cmd("+icanon", 7, true), 7L, "+icanon accepted");
    for (int i = 0; i < 10; i++) cons_rx_input((u8)'a', false);
    TEST_ASSERT(!cons_rx_input((u8)'\n', false), "the oversized flush is REFUSED");
    cons_rx_counters(&bp_raw, &bp_flush, &d_line, &d_ring);
    TEST_EXPECT_EQ((long)bp_flush, 1L, "one refusal event, not 5 lost bytes");
    TEST_EXPECT_EQ((long)bp_raw,   0L, "a flush refusal is not attributed to the raw site");
    TEST_EXPECT_EQ((long)d_line,   0L, "a flush refusal is not attributed to the line site");
    TEST_EXPECT_EQ((long)d_ring,   0L, "nothing was pushed, so nothing could fail to push");

    // The refusal preserved the line: drain, re-offer the terminator, get all 11.
    static u8 cbuf[1024];
    long n = cons_drain(cbuf, (long)sizeof(cbuf));
    TEST_EXPECT_EQ(n, (long)(512u - 6u), "only the raw filler was in the ring");
    TEST_ASSERT(cons_rx_input((u8)'\n', false), "the re-offered terminator is accepted");
    n = cons_drain(cbuf, (long)sizeof(cbuf));
    TEST_EXPECT_EQ(n, 11L, "the whole 10-char line and its newline survived the refusal");
    TEST_EXPECT_EQ((long)cbuf[10], (long)'\n', "terminator last -- nothing was truncated");

    // (d) The fifth site: a mode write clearing ICANON delivers the pending
    //     line into a FULL ring. A mode write cannot back-pressure (no producer
    //     holds the bytes), so every byte that does not fit is a real drop under
    //     rx_drop_modeflush -- and ONLY there: rx_drop_ring must stay zero (the
    //     #129 witness), the flush/line/raw sites must not move. This is the
    //     positive control the ccb597b8 round (F1) found missing: without it a
    //     misattribution to rx_drop_ring, or not counting at all, read green.
    //     Fill exactly 512 raw (no refusals), switch to ICANON (raw->canonical
    //     has nothing pending), assemble 10, then -icanon.
    cons_test_reset();
    for (u32 i = 0; i < 512u; i++) cons_rx_input((u8)(0x80u | (i & 0x7fu)), false);
    TEST_EXPECT_EQ(cons_set_mode_cmd("+icanon", 7, true), 7L, "(d) +icanon accepted");
    for (int i = 0; i < 10; i++) cons_rx_input((u8)('a' + i), false);
    TEST_EXPECT_EQ(cons_rx_drop_modeflush(), 0u, "(d) nothing counted before the mode write");
    TEST_EXPECT_EQ(cons_set_mode_cmd("-icanon", 7, true), 7L, "(d) -icanon accepted");
    TEST_EXPECT_EQ(cons_rx_drop_modeflush(), 10u,
                   "(d) modeflush counts exactly the 10 bytes the full ring could not take");
    cons_rx_counters(&bp_raw, &bp_flush, &d_line, &d_ring);
    TEST_EXPECT_EQ((long)d_ring,   0L, "(d) a mode-flush drop is NOT attributed to rx_drop_ring");
    TEST_EXPECT_EQ((long)bp_flush, 0L, "(d) nor to the flush site");
    TEST_EXPECT_EQ((long)d_line,   0L, "(d) nor to the line site");
    TEST_EXPECT_EQ((long)bp_raw,   0L, "(d) 512 offers into 512 slots refused nothing");
    n = cons_drain(cbuf, (long)sizeof(cbuf));
    TEST_EXPECT_EQ(n, 512L, "(d) the ring held exactly the filler -- no delivered byte overwrote it");
    bool filler_ok = true;
    for (u32 i = 0; i < 512u; i++)
        if (cbuf[i] != (u8)(0x80u | (i & 0x7fu))) filler_ok = false;
    TEST_ASSERT(filler_ok, "(d) the 512 filler bytes are intact and in order");

    // (e) Partial fit: 507 filler + a 10-byte fragment -> the PREFIX (5 bytes)
    //     is delivered in order, the tail (5) is counted, and the delivered
    //     bytes follow the filler in the ring.
    cons_test_reset();
    for (u32 i = 0; i < 507u; i++) cons_rx_input((u8)(0x80u | (i & 0x7fu)), false);
    TEST_EXPECT_EQ(cons_set_mode_cmd("+icanon", 7, true), 7L, "(e) +icanon accepted");
    for (int i = 0; i < 10; i++) cons_rx_input((u8)('a' + i), false);
    TEST_EXPECT_EQ(cons_set_mode_cmd("-icanon", 7, true), 7L, "(e) -icanon accepted");
    TEST_EXPECT_EQ(cons_rx_drop_modeflush(), 5u, "(e) the 5 that did not fit are counted");
    cons_rx_counters(&bp_raw, &bp_flush, &d_line, &d_ring);
    TEST_EXPECT_EQ((long)d_ring, 0L, "(e) rx_drop_ring untouched");
    n = cons_drain(cbuf, (long)sizeof(cbuf));
    TEST_EXPECT_EQ(n, 512L, "(e) 507 filler + 5 delivered = a full ring");
    bool prefix_delivered = true;
    for (u32 i = 0; i < 5u; i++)
        if (cbuf[507u + i] != (u8)('a' + i)) prefix_delivered = false;
    TEST_ASSERT(prefix_delivered, "(e) the delivered bytes are the fragment's PREFIX, in order, after the filler");

    cons_test_reset();
    cons_settle_mgr();
}

void test_cons_ctrlc_consumed(void) {
    cons_test_reset();
    cons_test_mgr_hold(true);             // #187: sample before the mgr can consume
    cons_rx_input(0x03u, false);          // Ctrl-C: cooked-consumed, NOT ring data
    cons_rx_input((u8)'x', false);        // a following data byte
    bool intr = cons_test_intr_pending();
    cons_test_mgr_hold(false);
    TEST_ASSERT(intr, "Ctrl-C set intr-pending");

    u8 buf[8];
    long got = devcons.read(NULL, buf, (long)sizeof(buf), 0);
    TEST_EXPECT_EQ(got, 1L, "only the data byte is in the ring (Ctrl-C consumed)");
    TEST_EXPECT_EQ((long)buf[0], (long)'x', "the data byte is 'x', not 0x03");
    cons_test_reset();
}

void test_cons_break_sets_sak(void) {
    cons_test_reset();
    cons_test_mgr_hold(true);             // #187
    cons_rx_input(0x00u, true);           // BREAK: A-4c-2 SAK -> sak-pending (NOT ring data)
    cons_rx_input((u8)'y', false);
    bool sak  = cons_test_sak_pending();
    bool intr = cons_test_intr_pending();
    cons_test_mgr_hold(false);
    TEST_ASSERT(sak, "a BREAK set sak-pending (A-4c-2 SAK)");
    TEST_ASSERT(!intr, "a BREAK is not a Ctrl-C (no intr-pending)");

    u8 buf[8];
    long got = devcons.read(NULL, buf, (long)sizeof(buf), 0);
    TEST_EXPECT_EQ(got, 1L, "only the data byte is in the ring (BREAK is not data)");
    TEST_EXPECT_EQ((long)buf[0], (long)'y', "the data byte is 'y', not the BREAK's 0x00");
    cons_test_reset();                    // clears sak-pending before console_mgr acts

    // The BREAK woke the boot console_mgr kthread (wake-only); with sak-pending
    // now cleared, drain it deterministically: sched() lets it re-observe the
    // false cond and return to SLEEPING (rather than leaving it runnable for a
    // later test to trip over -- A-4c-2 audit F2). g_console_owner is NULL here
    // (pre-joey), so even if it ran proc_console_sak it would be a fail-safe no-op.
    TEST_YIELD_UNTIL(sched_runnable_count() == 0u);
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "console_mgr drained back to SLEEPING");
}

void test_cons_read_busy_guard(void) {
    cons_test_reset();
    cons_test_set_reader_busy(true);
    cons_rx_input((u8)'z', false);        // data present, but a reader is parked

    u8 buf[8];
    long got = devcons.read(NULL, buf, (long)sizeof(buf), 0);
    TEST_EXPECT_EQ(got, -1L, "a 2nd concurrent reader returns -1 (single-reader guard)");

    cons_test_set_reader_busy(false);     // free the slot; the byte is still buffered
    got = devcons.read(NULL, buf, (long)sizeof(buf), 0);
    TEST_EXPECT_EQ(got, 1L, "once free, the buffered byte drains");
    TEST_EXPECT_EQ((long)buf[0], (long)'z', "the byte is 'z'");
    cons_test_reset();
}

void test_cons_read_bad_args(void) {
    cons_test_reset();
    u8 buf[8];
    TEST_EXPECT_EQ(devcons.read(NULL, NULL, 8, 0), -1L, "NULL buf -> -1");
    TEST_EXPECT_EQ(devcons.read(NULL, buf, -1, 0), -1L, "n < 0 -> -1");
    TEST_EXPECT_EQ(devcons.read(NULL, buf, 0, 0), 0L, "n == 0 -> 0 (no block)");
    cons_test_reset();
}

void test_cons_console_owner_intr(void) {
    struct Proc *owner = proc_alloc();
    TEST_ASSERT(owner != NULL, "proc_alloc owner");
    TEST_ASSERT(owner->notes != NULL, "owner has a note queue");
    owner->principal_id = 0x0C0FFEEu;
    owner->state        = PROC_STATE_ALIVE;

    // Live owner: proc_console_post_interrupt posts the `interrupt` note.
    proc_set_console_owner(owner);
    proc_console_post_interrupt();
    TEST_EXPECT_EQ(owner->notes->count, 1u, "interrupt note posted to the owner");

    struct Note got;
    spin_lock(&owner->notes->lock);
    int popped = notes_dequeue_locked(owner, NULL, &got);
    spin_unlock(&owner->notes->lock);
    TEST_EXPECT_EQ(popped, 1, "dequeued the posted note");
    TEST_ASSERT(name_eq(got.name, "interrupt"), "the posted note is `interrupt`");

    // No owner (the A-4c-2 fail-safe revoke-only state): a no-op.
    proc_set_console_owner(NULL);
    proc_console_post_interrupt();
    TEST_EXPECT_EQ(owner->notes->count, 0u, "no owner -> no post");

    // A zombie owner: also a no-op (the post guards on state == ALIVE).
    proc_set_console_owner(owner);
    owner->state = PROC_STATE_ZOMBIE;
    proc_console_post_interrupt();
    TEST_EXPECT_EQ(owner->notes->count, 0u, "zombie owner -> no post");

    // Clear the owner BEFORE freeing so g_console_owner never dangles (in
    // production proc_become_zombie_locked does this; proc_free here does not
    // route through that chokepoint).
    proc_set_console_owner(NULL);
    proc_free(owner);
}

// A-4c-2: the atomic console-attach clear (the unset side the SAK needs).
void test_proc_revoke_console_attached(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    p->state = PROC_STATE_ALIVE;

    proc_mark_console_attached(p);
    TEST_ASSERT(proc_is_console_attached(p), "marked console-attached");
    proc_revoke_console_attached(p);
    TEST_ASSERT(!proc_is_console_attached(p), "revoke cleared the bit");
    proc_revoke_console_attached(p);                     // idempotent
    TEST_ASSERT(!proc_is_console_attached(p), "revoke is idempotent");
    proc_revoke_console_attached(NULL);                  // fail-closed no-op (must not crash)

    p->state = PROC_STATE_ZOMBIE;                         // proc_free requires ZOMBIE
    proc_free(p);
}

// A-5a (I-27): proc_console_relinquish clears the caller's OWN console-attach
// AND, when the caller is the current owner, clears the owner pointer. joey calls
// this at the bringup->session boundary so corvus becomes the SOLE attached Proc
// during a session. Idempotent + fail-closed on NULL.
void test_proc_console_relinquish(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    p->state = PROC_STATE_ALIVE;

    proc_mark_console_attached(p);
    proc_set_console_owner(p);
    TEST_ASSERT(proc_is_console_attached(p), "p marked console-attached");
    TEST_ASSERT(proc_test_console_owner() == p, "p is the console owner");

    proc_console_relinquish(p);
    TEST_ASSERT(!proc_is_console_attached(p), "relinquish cleared p's attach bit");
    TEST_ASSERT(proc_test_console_owner() == NULL, "relinquish cleared the owner (was p)");

    proc_console_relinquish(p);                           // idempotent
    TEST_ASSERT(!proc_is_console_attached(p), "relinquish is idempotent");
    proc_console_relinquish(NULL);                        // fail-closed no-op (no crash)

    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}

// A-5a (self-only): relinquish clears ONLY the caller's attach; it must NOT clear
// the owner pointer when a DIFFERENT Proc owns the console (the session has moved
// ownership on). Guards the "joey relinquish must not disturb a live session".
void test_proc_console_relinquish_other_owner(void) {
    struct Proc *owner = proc_alloc();
    struct Proc *p     = proc_alloc();
    TEST_ASSERT(owner != NULL && p != NULL, "proc_alloc x2");
    owner->state = PROC_STATE_ALIVE;
    p->state     = PROC_STATE_ALIVE;

    proc_set_console_owner(owner);
    proc_mark_console_attached(p);
    proc_console_relinquish(p);                           // p is attached but NOT the owner
    TEST_ASSERT(!proc_is_console_attached(p), "p's attach cleared");
    TEST_ASSERT(proc_test_console_owner() == owner, "owner pointer untouched (p != owner)");

    proc_set_console_owner(NULL);                         // clear the static before free
    owner->state = PROC_STATE_ZOMBIE; proc_free(owner);
    p->state     = PROC_STATE_ZOMBIE; proc_free(p);
}

// A-5a (SYS_CONSOLE_OPEN): the open core installs a R|W KOBJ_SPOOR handle on
// /dev/cons, and a read through it drains the RX ring -- the getty hands this to
// /sbin/login as fd 0/1/2 (the Unix login-reads-the-tty model). Proves the
// open -> handle -> devcons_read path end-to-end.
void test_cons_console_open(void) {
    struct Proc *p = proc_alloc();
    TEST_ASSERT(p != NULL, "proc_alloc");
    p->state = PROC_STATE_ALIVE;

    hidx_t fd = sys_console_open_for_proc(p);
    TEST_ASSERT(fd >= 0, "sys_console_open_for_proc returned a valid fd");

    struct Handle h;
    TEST_ASSERT(handle_get(p, fd, &h) == 0, "console handle installed");
    TEST_EXPECT_EQ((int)h.kind, (int)KOBJ_SPOOR, "console handle is KOBJ_SPOOR");
    TEST_EXPECT_EQ(h.rights, (rights_t)(RIGHT_READ | RIGHT_WRITE),
        "console handle rights are R|W");
    handle_put(&h);
    // F_GETFL reads the open-file status, and the session's stdout must not
    // read as O_RDONLY: the console is opened ORDWR, like its rights.
    struct handle_status st;
    TEST_ASSERT(handle_get_status(p, fd, &st) == 0, "console status readable");
    TEST_EXPECT_EQ((u64)(st.omode & 3u), (u64)2, "console status reads ORDWR");

    // Seed the RX ring + read through the handle (the login-reads-the-tty path).
    cons_test_reset();
    cons_rx_input((u8)'k', false);
    u8 buf[4] = { 0 };
    s64 got = sys_read_for_proc(p, fd, buf, sizeof(buf));
    TEST_EXPECT_EQ(got, 1L, "read through the console handle drained 1 byte");
    TEST_EXPECT_EQ((long)buf[0], (long)'k', "the byte read back is 'k'");

    handle_close(p, fd);
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}

// A-4c-2 SAK core (RW-7 R2-F1/F2 update): a recognized BREAK revokes the console
// ATTACH from the current owner and re-grants the ATTACH to the trusted login
// authority -- WITHOUT making it the owner and WITHOUT posting a note. owner
// (the Ctrl-C target) and attach (the elevation authority) are distinct roles
// post-LS-5. proc_console_sak is invoked DIRECTLY (the console_mgr dispatch is
// straight-line; the cons_rx_input -> sak-pending half is cons.break_sets_sak)
// so the transition is deterministic under the UP-like test scheduler.
void test_cons_sak_revoke_regrant(void) {
    struct Proc *owner   = proc_alloc();
    struct Proc *trusted = proc_alloc();
    TEST_ASSERT(owner != NULL && trusted != NULL, "proc_alloc owner + trusted");
    TEST_ASSERT(owner->notes != NULL, "owner has a note queue");
    owner->state   = PROC_STATE_ALIVE;
    trusted->state = PROC_STATE_ALIVE;

    // Owner holds the console; trusted is the designated re-grant target but is
    // NOT yet console-attached (mirrors corvus pre-SAK -- the SAK is what grants
    // it the bit).
    proc_mark_console_attached(owner);
    TEST_ASSERT(!proc_is_console_attached(trusted), "trusted not console-attached pre-SAK");
    proc_set_console_owner(owner);
    proc_set_console_trusted(trusted);

    proc_console_sak();

    TEST_ASSERT(!proc_is_console_attached(owner), "SAK revoked the old owner's console bit");
    TEST_ASSERT(proc_is_console_attached(trusted), "SAK granted the trusted Proc the console attach");
    // RW-7 R2-F1: the trusted Proc is attach-only -- NOT the console owner.
    TEST_EXPECT_EQ(proc_test_console_owner(), (struct Proc *)NULL,
                   "SAK leaves the owner NULL (trusted is the elevation authority, not a Ctrl-C target)");
    // RW-7 R2-F2: SAK posts NO note -- `interrupt` is now a terminate note, so
    // the old benign courtesy post would kill a non-self-managing owner.
    TEST_EXPECT_EQ(owner->notes->count, 0u, "SAK posts no note to the revoked owner");

    // Clear the pointers BEFORE freeing so neither dangles.
    proc_set_console_owner(NULL);
    proc_set_console_trusted(NULL);
    owner->state   = PROC_STATE_ZOMBIE;                  // proc_free requires ZOMBIE
    trusted->state = PROC_STATE_ZOMBIE;
    proc_free(owner);
    proc_free(trusted);
}

// A-4c-2 SAK fail-safe: with no trusted Proc registered, the SAK is revoke-only
// (the owner is cleared to NULL) -- no Proc can then redeem elevation until a
// trusted login claims the console.
void test_cons_sak_failsafe_revoke_only(void) {
    struct Proc *owner = proc_alloc();
    TEST_ASSERT(owner != NULL, "proc_alloc owner");
    TEST_ASSERT(owner->notes != NULL, "owner has a note queue");
    owner->state = PROC_STATE_ALIVE;

    proc_mark_console_attached(owner);
    proc_set_console_owner(owner);
    proc_set_console_trusted(NULL);            // no trusted authority alive

    proc_console_sak();

    TEST_ASSERT(!proc_is_console_attached(owner), "SAK revoked the owner's console bit");
    TEST_EXPECT_EQ(proc_test_console_owner(), (struct Proc *)NULL,
                   "fail-safe: owner cleared to NULL (revoke-only)");
    TEST_EXPECT_EQ(owner->notes->count, 0u, "RW-7 R2-F2: SAK posts no note to the revoked owner");

    proc_set_console_owner(NULL);
    owner->state = PROC_STATE_ZOMBIE;                    // proc_free requires ZOMBIE
    proc_free(owner);
}

// A-4c-2 SAK idempotency (RW-7 R2-F1 update): once the trusted login authority
// is the sole console authority (attached) and no owner remains to revoke, a SAK
// (and a BREAK flood) is a no-op -- no spurious re-grant / revoke / note. (The
// pre-fix premise "trusted already OWNS the console" is gone: post-R2-F1 trusted
// is attach-only and is never the owner.)
void test_cons_sak_idempotent_flood(void) {
    struct Proc *trusted = proc_alloc();
    TEST_ASSERT(trusted != NULL, "proc_alloc trusted");
    TEST_ASSERT(trusted->notes != NULL, "trusted has a note queue");
    trusted->state = PROC_STATE_ALIVE;

    // The post-SAK steady state: trusted is attach-only, no console owner.
    proc_mark_console_attached(trusted);
    proc_set_console_owner(NULL);
    proc_set_console_trusted(trusted);

    proc_console_sak();                         // already in the idempotent state -> no-op
    proc_console_sak();                         // flood: still a no-op

    TEST_ASSERT(proc_is_console_attached(trusted), "trusted retains the console attach (idempotent)");
    TEST_EXPECT_EQ(proc_test_console_owner(), (struct Proc *)NULL,
                   "owner stays NULL (trusted is attach-only, never the Ctrl-C owner)");
    TEST_EXPECT_EQ(trusted->notes->count, 0u, "no spurious note on a no-op SAK");

    proc_set_console_owner(NULL);
    proc_set_console_trusted(NULL);
    trusted->state = PROC_STATE_ZOMBIE;                  // proc_free requires ZOMBIE
    proc_free(trusted);
}

// A-4c-2 end-to-end: the full BREAK -> sak-pending -> console_mgr -> proc_console_sak
// path, driven through the REAL boot `console_mgr` kthread (not a direct call). Closes
// the dispatch-arm coverage gap (console_mgr_main's `if (do_sak)` line; A-4c-2 audit F3).
void test_cons_sak_via_console_mgr(void) {
    // The boot console_mgr must be SLEEPING at entry: drain any stale wake left
    // by an earlier cons test (cons_test_reset clears the conds; sched() lets it
    // re-observe + re-sleep). A LOST wakeup would hang the boot here.
    cons_test_reset();
    TEST_YIELD_UNTIL(sched_runnable_count() == 0u);
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "console_mgr SLEEPING at entry");

    struct Proc *owner   = proc_alloc();
    struct Proc *trusted = proc_alloc();
    TEST_ASSERT(owner != NULL && trusted != NULL, "proc_alloc owner + trusted");
    TEST_ASSERT(owner->notes != NULL, "owner has a note queue");
    owner->state   = PROC_STATE_ALIVE;
    trusted->state = PROC_STATE_ALIVE;
    proc_mark_console_attached(owner);
    proc_set_console_owner(owner);
    proc_set_console_trusted(trusted);

    // Drive the IRQ-side half: a BREAK sets sak-pending + wakes console_mgr.
    // #187: held, because the wakeup below is what makes the flag racy -- a peer
    // CPU can dispatch the mgr and consume sak-pending before the next statement.
    // Releasing re-wakes the mgr (cons_test_mgr_hold(false) -> wakeup), so the
    // SAK still runs and no wake is lost (I-9).
    cons_test_mgr_hold(true);
    cons_rx_input(0x00u, true);
    bool sak = cons_test_sak_pending();
    cons_test_mgr_hold(false);
    TEST_ASSERT(sak, "BREAK set sak-pending + woke console_mgr");

    // The old `sched_runnable_count() == 1` assert is GONE, not relocated: it
    // sampled a transient (the mgr may already have run and re-parked) and it is
    // strictly weaker than what follows. "The BREAK woke the mgr" is proved by
    // the SAK transition landing at all -- the mgr is the only thing that
    // performs it -- and TEST_YIELD_UNTIL is deadline-bounded, so a lost wake
    // FAILS the test rather than hanging the boot.

    // Yield: console_mgr resumes, clears sak-pending, runs proc_console_sak (the
    // transition), then loops back to sleep on a now-false cond (re-SLEEPING).
    //
    // #92-audit F2: wait on the ACT, not on the FLAG. cons_service_deferred
    // drains the pending flags UNDER g_cons.lock, RELEASES the lock, and only
    // THEN acts -- it must, because proc_console_sak takes g_proc_table_lock,
    // which is illegal under g_cons.lock. So there is a real window in which
    // sak-pending reads CLEARED and the SAK transition has not happened yet.
    // Waiting on the flag can exit inside that window and then assert a
    // transition that is merely in flight: a spurious FAIL on a healthy
    // kernel. The transition itself is the observable that means what the
    // test claims.
    TEST_YIELD_UNTIL(!proc_is_console_attached(owner) &&
                     proc_is_console_attached(trusted));
    TEST_ASSERT(!cons_test_sak_pending(), "console_mgr consumed sak-pending");
    TEST_ASSERT(!proc_is_console_attached(owner), "console_mgr SAK revoked the owner");
    TEST_ASSERT(proc_is_console_attached(trusted), "console_mgr SAK re-granted the trusted Proc");
    TEST_EXPECT_EQ(proc_test_console_owner(), (struct Proc *)NULL,
                   "RW-7 R2-F1: SAK leaves the owner NULL (trusted is attach-only)");
    TEST_EXPECT_EQ(owner->notes->count, 0u, "RW-7 R2-F2: SAK posts no note");
    // #189: yield on the quantity being asserted. The YIELD_UNTIL above waits
    // on the SAK TRANSITION, which console_mgr sets BEFORE it loops back to
    // sleep() -- so an immediate run-tree sample can catch it after the act and
    // before the park. Narrow (a mgr still RUNNING on a peer CPU is not in a run
    // tree, so it needs the mgr preempted inside that window) but real, and the
    // four sibling sites in this file all yield on the same quantity they then
    // assert. Bounded, so a genuinely stranded mgr still FAILS rather than hangs.
    TEST_YIELD_UNTIL(sched_runnable_count() == 0u);
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "console_mgr re-SLEEPING after the SAK");

    proc_set_console_owner(NULL);
    proc_set_console_trusted(NULL);
    owner->state   = PROC_STATE_ZOMBIE;
    trusted->state = PROC_STATE_ZOMBIE;
    proc_free(owner);
    proc_free(trusted);
}

// RW-7 R2: read the LS-5 terminate latch (the `interrupt`-default-terminate
// disposition arms PROC_FLAG_INTR_TERMINATE_PENDING; proc.c's
// proc_intr_terminate_pending reads the same bit).
static bool intr_latch(struct Proc *p) {
    return (__atomic_load_n(&p->proc_flags, __ATOMIC_RELAXED)
            & PROC_FLAG_INTR_TERMINATE_PENDING) != 0;
}

// RW-7 R2-F1/F2 regression (the trusted-login-authority survival test): SAK
// separates the console OWNER (the Ctrl-C target) from the trusted login
// authority (the elevation/attach role). Pre-fix, SAK made the trusted Proc the
// OWNER and posted it `interrupt`, so (F2) the SAK armed the OLD owner's LS-5
// terminate latch, and (F1) a Ctrl-C AFTER the SAK posted `interrupt` to the
// trusted login authority (corvus), arming ITS latch -> the trusted path died
// until reboot. Post-fix the SAK grants only the ATTACH, leaves the owner NULL,
// and posts no note -- so neither the old owner nor the trusted authority is
// terminated.
void test_cons_sak_does_not_terminate_trusted(void) {
    struct Proc *owner   = proc_alloc();
    struct Proc *trusted = proc_alloc();
    struct Proc *control = proc_alloc();   // latch-mechanism positive control
    TEST_ASSERT(owner && trusted && control, "proc_alloc owner + trusted + control");
    TEST_ASSERT(owner->notes != NULL, "owner has a note queue");
    owner->state = trusted->state = control->state = PROC_STATE_ALIVE;

    // Positive control: a bare `interrupt` post to a non-self-managing Proc with
    // no handler arms the LS-5 terminate latch -- proving the latch mechanism is
    // LIVE in this harness, so the "no latch" assertions below are non-vacuous.
    notes_post(control, "interrupt", 0u, NULL, true);
    TEST_ASSERT(intr_latch(control),
                "control: interrupt to a bare Proc arms the terminate latch");

    proc_mark_console_attached(owner);
    proc_set_console_owner(owner);
    proc_set_console_trusted(trusted);

    proc_console_sak();

    // R2-F1: trusted gets the ATTACH but is NOT the console owner.
    TEST_ASSERT(proc_is_console_attached(trusted), "SAK granted trusted the console attach");
    TEST_EXPECT_EQ(proc_test_console_owner(), (struct Proc *)NULL,
                   "SAK leaves the owner NULL (trusted is attach-only)");
    // R2-F2: the SAK posted no `interrupt`, so the old owner is NOT terminated.
    TEST_ASSERT(!intr_latch(owner), "SAK did not arm the OLD owner's terminate latch");
    TEST_EXPECT_EQ(owner->notes->count, 0u, "SAK posted no note to the owner");

    // R2-F1 crux: a Ctrl-C after SAK targets g_console_owner (now NULL) -- NOT
    // corvus -- so the trusted login authority survives.
    proc_console_post_interrupt();
    TEST_ASSERT(!intr_latch(trusted),
                "Ctrl-C after SAK does NOT terminate the trusted login authority");

    proc_set_console_owner(NULL);
    proc_set_console_trusted(NULL);
    owner->state = trusted->state = control->state = PROC_STATE_ZOMBIE;
    proc_free(owner);
    proc_free(trusted);
    proc_free(control);
}

// RW-7 round-2 F4: the production-typical FIRST SAK fires from {owner == NULL
// (joey already relinquished its boot console), trusted == corvus alive but NOT
// yet attached}. The repurposed idempotency guard (proc_console_sak) must NOT
// no-op this state -- it must PROCEED to attach corvus -- and is saved only by
// its `proc_is_console_attached(trusted)` conjunct being false here. No other SAK
// test drives owner==NULL + unattached-trusted, so a future guard simplification
// that dropped the attach conjunct would no-op every real first SAK (the trusted
// path unreachable) and the suite would stay green. This pins it.
void test_cons_sak_attaches_from_relinquished_state(void) {
    struct Proc *trusted = proc_alloc();
    TEST_ASSERT(trusted != NULL, "proc_alloc trusted");
    trusted->state = PROC_STATE_ALIVE;

    // The relinquished state: no console owner; trusted designated but UNATTACHED.
    proc_set_console_owner(NULL);
    proc_set_console_trusted(trusted);
    TEST_ASSERT(!proc_is_console_attached(trusted), "trusted unattached pre-SAK");

    proc_console_sak();

    TEST_ASSERT(proc_is_console_attached(trusted),
                "first SAK from the relinquished state ATTACHES the trusted authority");
    TEST_EXPECT_EQ(proc_test_console_owner(), (struct Proc *)NULL,
                   "owner stays NULL (trusted is attach-only)");

    proc_set_console_owner(NULL);
    proc_set_console_trusted(NULL);
    trusted->state = PROC_STATE_ZOMBIE;
    proc_free(trusted);
}

// LS-8a: cons_poll readiness sampling. POLLIN iff the RX ring holds data;
// POLLOUT always (the UART never blocks -- so a poller MUST request POLLIN to
// wait for input, never POLLIN|POLLOUT). pw == NULL == sample-only (no hook).
void test_cons_poll_readiness(void) {
    cons_test_reset();
    // #92-audit F4: one sched() does not run a peer-placed mgr; the settle
    // silently fails and the count assert misfires on a healthy kernel.
    TEST_YIELD_UNTIL(sched_runnable_count() == 0u);      // drain any stale mgr wake
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "console_mgr SLEEPING at entry");

    // Empty ring: not POLLIN-ready; always POLLOUT-ready.
    TEST_EXPECT_EQ((int)(cons_poll(POLLIN, NULL) & POLLIN), 0,
                   "empty cons: not POLLIN-ready");
    TEST_ASSERT((cons_poll(POLLOUT, NULL) & POLLOUT) != 0,
                "cons is always POLLOUT-ready (UART never blocks)");
    short both = cons_poll(POLLIN | POLLOUT, NULL);
    TEST_ASSERT((both & POLLOUT) != 0 && (both & POLLIN) == 0,
                "empty cons: POLLOUT ready, POLLIN not");

    // Seed a byte (the 0->1 edge wakes console_mgr): POLLIN ready on re-sample.
    cons_rx_input((u8)'r', false);
    TEST_ASSERT((cons_poll(POLLIN, NULL) & POLLIN) != 0,
                "buffered data -> POLLIN ready");

    cons_test_reset();                                  // clears poll_wake_pending
    // #92-audit F4: same shape as the entry settle -- cons_rx_input above woke
    // the mgr inside THIS test, so a peer-placed, host-stalled mgr can still be
    // RUNNABLE at the read. Wait for the settle, do not assume it.
    TEST_YIELD_UNTIL(sched_runnable_count() == 0u);      // drain the woken mgr
    TEST_EXPECT_EQ(sched_runnable_count(), 0u, "console_mgr drained to SLEEPING");
}

// LS-8a: the I-9 DEFERRED poll-wake relay, driven through the REAL boot
// console_mgr kthread (cons_poll.tla). A poller registers a hook; a data byte
// arrives in IRQ context (cons_rx_input) and sets poll_wake_pending but does NOT
// walk the hook list (poll_waiter_list_wake is not IRQ-safe) -- so the hook stays
// not-ready until console_mgr runs in process context and walks it. A LOST relay
// (the cons_poll.tla NoMissedConsPoll violation) would leave pw.ready false and
// hang a real poller forever. Mirrors test_cons_sak_via_console_mgr's
// single-runnable sched() dance.
// The dance body returns an error string (NULL = ok) instead of asserting, so
// the caller can unregister the stack hook on EVERY exit -- the #58 structural
// rule: a failing mid-dance assert's early return LEAKED the registered hook,
// and the next walk extincted on the reused frame's clobbered magic
// (EXTINCTION: pw_wake). The mgr is HELD by the caller across the produce/
// assert legs, so a peer-CPU dispatch cannot consume the pending flag early
// (the race that fired the leaking assert, ~1-in-50 HVF boots); the helper
// releases the hold itself when the dance needs the walk.
static const char *cons_poll_dance(struct poll_waiter *pw) {
    // Poller side: register a hook via cons_poll on the empty ring (register-
    // then-observe). No POLLIN yet; the hook is not ready.
    short rev = cons_poll(POLLIN, pw);
    if ((rev & POLLIN) != 0) return "empty cons: POLLIN at register";
    if (pw->ready) return "poll_waiter ready before any data";

    // Producer (IRQ side): a data byte on the empty->non-empty edge arms
    // poll_wake_pending + wakes console_mgr -- but does NOT walk the hook list
    // (deferred). Deterministic under the hold: the mgr cannot consume yet.
    cons_rx_input((u8)'p', false);
    if (!cons_test_pollwake_pending()) return "data byte did not arm poll_wake_pending";
    if (pw->ready) return "the IRQ producer walked the poll hook (must defer)";

    // Release: console_mgr services -> drains poll_wake_pending ->
    // poll_waiter_list_wake walks the list -> pw->ready. The mgr may run on a
    // PEER CPU; the bounded sched() loop just yields until the walk lands.
    cons_test_mgr_hold(false);
    for (int i = 0; i < 100000 && !pw->ready; i++) sched();
    if (!pw->ready) return "console_mgr's deferred walk never set the poll hook ready";
    if (cons_test_pollwake_pending()) return "poll_wake_pending not consumed";

    // The ring now holds the byte -> POLLIN ready on re-sample.
    if ((cons_poll(POLLIN, NULL) & POLLIN) == 0)
        return "buffered data: POLLIN not ready on re-sample";
    return NULL;
}

void test_cons_poll_deferred_wake(void) {
    cons_test_mgr_hold(true);           // deterministic dance (#58)
    cons_test_reset();

    struct Rendez r; rendez_init(&r);
    struct poll_waiter pw; poll_waiter_init(&pw, &r);
    const char *err = cons_poll_dance(&pw);
    poll_waiter_list_unregister(&pw);   // NoStaleHook on EVERY path (#58)
    cons_test_mgr_hold(false);          // idempotent (the err path may still hold)
    TEST_ASSERT(err == NULL, err ? err : "unreachable");
    cons_test_reset();
}

// =============================================================================
// LS-8b: the line discipline (termios / consctl). The cooking runs in
// cons_rx_input (IRQ context); these tests drive it synthetically (the harness
// cannot inject UART RX) and observe echo via the test capture sink (cons_emit
// buffers instead of writing the UART when capture is on).
// =============================================================================

// Drain the byte ring into `buf` (the devcons.read path ignores the Spoor).
static long cons_drain(u8 *buf, long n) {
    return devcons.read(NULL, buf, n, 0);
}

// Settle the console_mgr back to SLEEPING: a canonical line delivery / Ctrl-C
// arms a deferred flag + wakes the mgr; reset clears the flags, sched() lets it
// re-observe the false cond and re-sleep (the cons.sak_via_console_mgr pattern).
static void cons_settle_mgr(void) {
    cons_test_echo_capture(false);
    cons_test_reset();
    sched();
}

// LS-8b: the boot default is CONS_ISIG only -- byte-at-a-time, Ctrl-C cooked, no
// echo, no translation == EXACTLY the pre-LS-8b behavior (the no-breakage
// guarantee). A data byte goes straight to the ring; 0x03 is the interrupt note.
void test_cons_termios_default(void) {
    cons_test_reset();
    sched();
    TEST_EXPECT_EQ((long)cons_test_termios(), (long)CONS_TERMIOS_DEFAULT,
                   "reset -> termios is the boot default");
    TEST_EXPECT_EQ((long)cons_test_termios(), (long)CONS_ISIG,
                   "boot default == ISIG only");

    // No echo at default (ECHO clear): capture stays empty across a data byte.
    cons_test_echo_capture(true);
    cons_rx_input((u8)'q', false);
    u8 cap[16];
    TEST_EXPECT_EQ((long)cons_test_echo_captured(cap, sizeof(cap)), 0L,
                   "default ECHO-clear: a data byte echoes nothing");
    cons_test_echo_capture(false);

    u8 buf[8];
    TEST_EXPECT_EQ(cons_drain(buf, sizeof(buf)), 1L, "raw byte-at-a-time to the ring");
    TEST_EXPECT_EQ((long)buf[0], (long)'q', "the data byte is 'q'");

    // ISIG default: Ctrl-C is the interrupt note, not ring data.
    cons_test_mgr_hold(true);             // #187
    cons_rx_input(0x03u, false);
    bool intr = cons_test_intr_pending();
    cons_test_mgr_hold(false);
    TEST_ASSERT(intr, "default ISIG: Ctrl-C -> interrupt note");
    cons_settle_mgr();
}

// LS-8b: canonical mode assembles a line, handles erase (backspace), and
// delivers the whole line + NL on Enter. With ECHO the typed chars + the erase
// "\b \b" + the NL are echoed; the ring sees ONLY the edited line.
void test_cons_cook_canonical_line(void) {
    cons_test_reset();
    sched();
    cons_test_set_termios(CONS_ICANON | CONS_ECHO);   // cooked + echo, no ONLCR
    cons_test_echo_capture(true);

    // Type "ab", backspace (erase 'b'), "c", Enter.
    cons_rx_input((u8)'a', false);
    cons_rx_input((u8)'b', false);
    cons_rx_input(0x08u, false);                      // BS erases 'b'
    cons_rx_input((u8)'c', false);
    cons_rx_input((u8)'\n', false);                   // deliver "ac\n"

    // Echo = 'a' 'b' ['\b' ' ' '\b'] 'c' '\n' = 7 bytes (no ONLCR -> bare NL).
    u8 cap[32];
    u32 got = cons_test_echo_captured(cap, sizeof(cap));
    TEST_EXPECT_EQ((long)got, 7L, "echo: a,b,erase(3),c,NL");
    const u8 want_echo[7] = { 'a','b','\b',' ','\b','c','\n' };
    bool echo_ok = true;
    for (int i = 0; i < 7; i++) if (cap[i] != want_echo[i]) echo_ok = false;
    TEST_ASSERT(echo_ok, "echo bytes match a,b,\\b,space,\\b,c,NL");
    cons_test_echo_capture(false);

    // The ring holds the EDITED line including the terminating newline.
    u8 buf[16];
    long n = cons_drain(buf, sizeof(buf));
    TEST_EXPECT_EQ(n, 3L, "canonical delivers the edited line + NL");
    TEST_ASSERT(buf[0]=='a' && buf[1]=='c' && buf[2]=='\n', "line is \"ac\\n\" (b erased)");
    cons_settle_mgr();
}

// An erase takes a whole letter of UTF-8 and one column, and never what is not that
// letter's: a line that is no UTF-8 goes a byte at a time.
void test_cons_erase_takes_a_letter(void) {
    static const struct { const char *typed; u8 len, left; const char *what; } rows[] = {
        { "a\xc4\x9b", 3, 1, "a letter of two bytes" },
        { "a\xe2\x82\xac", 4, 1, "of three" },
        { "a\xf0\x9f\x98\x80", 5, 1, "of four" },
        { "\xc4\x9b", 2, 0, "alone in its line" },
        { "\xc4\x9b" "a", 3, 2, "an ASCII letter behind one" },
        { "a\xc4", 2, 1, "one that is not whole" },
        { "a\xe2\x82", 3, 1, "nor this one" },
        { "a\x9b", 2, 1, "a byte that follows nothing" },
        { "\xc4\x9b\x9b", 3, 2, "one too many" },
        { "\x80\x80\x80\x80\x80", 5, 4, "five that follow nothing" },
        { "\xc1\x80", 2, 1, "a first byte that is none" },
        { "\xf5\x80", 2, 1, "nor is this" },
    };
    static u8 echo[16], line[16];
    for (u32 i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        cons_test_reset();
        sched();
        cons_test_set_termios(CONS_ICANON | CONS_ECHO);
        for (u32 at = 0; at < rows[i].len; at++) (void)cons_rx_input((u8)rows[i].typed[at], false);
        cons_test_echo_capture(true);
        (void)cons_rx_input(0x7fu, false);
        u32 echoed = cons_test_echo_captured(echo, sizeof(echo));
        cons_test_echo_capture(false);
        (void)cons_rx_input((u8)'\n', false);
        long got = cons_drain(line, (long)sizeof(line));
        cons_settle_mgr();

        TEST_EXPECT_EQ((long)echoed, 3L, rows[i].what);
        TEST_ASSERT(echo[0] == '\b' && echo[1] == ' ' && echo[2] == '\b', "one column goes: back, space, back");
        TEST_EXPECT_EQ(got, (long)rows[i].left + 1L, rows[i].what);
        for (u32 at = 0; at < rows[i].left; at++)
            TEST_EXPECT_EQ((long)line[at], (long)(u8)rows[i].typed[at], "what is left is what was typed");
    }
}

// LS-8b: the ECHO-off HARD guarantee -- with ECHO clear, NO input byte reaches
// console output (the password mask). The line still assembles + delivers; only
// the echo is suppressed.
void test_cons_cook_echo_off_no_output(void) {
    cons_test_reset();
    sched();
    cons_test_set_termios(CONS_ICANON);               // cooked, ECHO CLEAR
    cons_test_echo_capture(true);

    const char *secret = "hunter2";
    for (int i = 0; secret[i]; i++) cons_rx_input((u8)secret[i], false);
    cons_rx_input((u8)'\n', false);

    u8 cap[32];
    TEST_EXPECT_EQ((long)cons_test_echo_captured(cap, sizeof(cap)), 0L,
                   "ECHO-off: NOT ONE byte reaches the output (password mask)");
    cons_test_echo_capture(false);

    // The masked line is still delivered to the reader.
    u8 buf[16];
    long n = cons_drain(buf, sizeof(buf));
    TEST_EXPECT_EQ(n, 8L, "the masked line still delivers (hunter2 + NL)");
    bool ok = (buf[0]=='h' && buf[6]=='2' && buf[7]=='\n');
    TEST_ASSERT(ok, "delivered bytes are the secret + NL");
    cons_settle_mgr();
}

// LS-8b: ISIG gates the Ctrl-C cooking. Set -> 0x03 is the interrupt note (not
// ring data). Clear -> 0x03 is an ordinary data byte (no note).
void test_cons_cook_isig_toggle(void) {
    cons_test_reset();
    sched();

    // ISIG set (raw + ISIG): 0x03 cooked to the note, not enqueued.
    cons_test_set_termios(CONS_ISIG);
    cons_test_mgr_hold(true);             // #187
    cons_rx_input(0x03u, false);
    cons_rx_input((u8)'x', false);
    bool intr_set = cons_test_intr_pending();
    cons_test_mgr_hold(false);
    TEST_ASSERT(intr_set, "ISIG set: Ctrl-C -> interrupt note");
    u8 buf[8];
    long n = cons_drain(buf, sizeof(buf));
    TEST_EXPECT_EQ(n, 1L, "ISIG set: only the data byte 'x' in the ring");
    TEST_EXPECT_EQ((long)buf[0], (long)'x', "ring byte is 'x', not 0x03");
    cons_settle_mgr();

    // ISIG clear (fully raw): 0x03 is a data byte, no note. Held for the
    // false-PASS reason (#187): if ISIG-clear wrongly cooked, the mgr could
    // consume the flag before the read and the assertion would be satisfied by
    // the very bug it names.
    cons_test_set_termios(0u);
    cons_test_mgr_hold(true);
    cons_rx_input(0x03u, false);
    bool intr_clear = cons_test_intr_pending();
    cons_test_mgr_hold(false);
    TEST_ASSERT(!intr_clear, "ISIG clear: Ctrl-C is NOT a note");
    n = cons_drain(buf, sizeof(buf));
    TEST_EXPECT_EQ(n, 1L, "ISIG clear: 0x03 is enqueued as data");
    TEST_EXPECT_EQ((long)buf[0], 3L, "the ring byte is the literal 0x03");
    cons_settle_mgr();
}

// LS-8b: ICRNL translates an input CR (0x0d) to NL (0x0a). Tested in raw mode so
// the translated byte lands directly in the ring.
void test_cons_cook_icrnl(void) {
    cons_test_reset();
    sched();

    cons_test_set_termios(CONS_ICRNL);                // raw + ICRNL
    cons_rx_input((u8)'\r', false);
    u8 buf[8];
    long n = cons_drain(buf, sizeof(buf));
    TEST_EXPECT_EQ(n, 1L, "ICRNL set: CR enqueued");
    TEST_EXPECT_EQ((long)buf[0], (long)'\n', "ICRNL translated CR -> NL");
    cons_settle_mgr();

    cons_test_set_termios(0u);                         // raw, ICRNL clear
    cons_rx_input((u8)'\r', false);
    n = cons_drain(buf, sizeof(buf));
    TEST_EXPECT_EQ(n, 1L, "ICRNL clear: CR enqueued verbatim");
    TEST_EXPECT_EQ((long)buf[0], (long)'\r', "ICRNL clear: byte stays CR");
    cons_settle_mgr();
}

// LS-8b: ONLCR translates an OUTPUT NL to CR NL (cons_output_write). Default
// clear -> bare LF forwarded (the pre-LS-8b behavior).
void test_cons_cook_onlcr_output(void) {
    cons_test_reset();
    sched();

    // ONLCR set: "a\nb" -> "a\r\nb".
    cons_test_set_termios(CONS_ONLCR);
    cons_test_echo_capture(true);
    TEST_EXPECT_EQ(cons_output_write("a\nb", 3), 3L, "write returns the input count");
    u8 cap[16];
    u32 got = cons_test_echo_captured(cap, sizeof(cap));
    TEST_EXPECT_EQ((long)got, 4L, "ONLCR set: NL expands to CR NL (a,CR,NL,b)");
    bool ok = (cap[0]=='a' && cap[1]=='\r' && cap[2]=='\n' && cap[3]=='b');
    TEST_ASSERT(ok, "output is a,\\r,\\n,b");

    // ONLCR clear: bare LF forwarded.
    cons_test_set_termios(0u);
    cons_test_echo_capture(true);
    TEST_EXPECT_EQ(cons_output_write("a\nb", 3), 3L, "write returns the input count");
    got = cons_test_echo_captured(cap, sizeof(cap));
    TEST_EXPECT_EQ((long)got, 3L, "ONLCR clear: bare LF (a,NL,b)");
    ok = (cap[0]=='a' && cap[1]=='\n' && cap[2]=='b');
    TEST_ASSERT(ok, "output is a,\\n,b");
    cons_test_echo_capture(false);
    cons_settle_mgr();
}

// LS-8b: the /dev/consctl parse. "+name"/"-name" tokens set/clear a flag; a
// malformed token rejects the whole write (-1) with no change.
void test_cons_consctl_parse(void) {
    cons_test_reset();
    TEST_EXPECT_EQ((long)cons_test_termios(), (long)CONS_ISIG, "start at the default");

    TEST_EXPECT_EQ(cons_set_mode_cmd("+echo", 5, true), 5L, "+echo accepted");
    TEST_EXPECT_EQ((long)cons_test_termios(), (long)(CONS_ISIG | CONS_ECHO), "+echo set ECHO");

    TEST_EXPECT_EQ(cons_set_mode_cmd("-isig", 5, true), 5L, "-isig accepted");
    TEST_EXPECT_EQ((long)cons_test_termios(), (long)CONS_ECHO, "-isig cleared ISIG");

    TEST_EXPECT_EQ(cons_set_mode_cmd("+icanon +echo", 13, true), 13L, "two tokens accepted");
    TEST_EXPECT_EQ((long)cons_test_termios(), (long)(CONS_ICANON | CONS_ECHO),
                   "atomic multi-flag set");

    // Malformed commands reject (-1) and leave the mode unchanged.
    u32 before = cons_test_termios();
    TEST_EXPECT_EQ(cons_set_mode_cmd("+bogus", 6, true), -1L, "unknown name -> -1");
    TEST_EXPECT_EQ(cons_set_mode_cmd("echo", 4, true), -1L, "missing +/- sign -> -1");
    TEST_EXPECT_EQ(cons_set_mode_cmd("+", 1, true), -1L, "empty name -> -1");
    TEST_EXPECT_EQ(cons_set_mode_cmd("", 0, true), -1L, "empty command -> -1");
    TEST_EXPECT_EQ(cons_set_mode_cmd("+echo +bad", 10, true), -1L, "one bad token rejects the batch");
    TEST_EXPECT_EQ((long)cons_test_termios(), (long)before,
                   "a rejected command leaves the mode unchanged");
    cons_test_reset();
}

// LS-8b: the /dev/consctl read-back render. Symmetric grammar with the write:
// five "+name"/"-name" tokens, then (#55) the winsize, then (H-1) the beacon
// tier, one line -- the ptyfs ctl_render shape extended
// ("-icanon ... -onlcr winsize 0 0 beacon none\n").
void test_cons_consctl_render(void) {
    cons_test_reset();                                 // default = ISIG only, ws 0x0
    char buf[96];
    long n = cons_render_mode(buf, (long)sizeof(buf));
    const char *want_default = "-icanon -echo +isig -icrnl -onlcr winsize 0 0 beacon none\n";
    TEST_EXPECT_EQ(n, 58L, "default render length");
    bool ok = (n == 58);
    for (long i = 0; ok && i < n; i++) if (buf[i] != want_default[i]) ok = false;
    TEST_ASSERT(ok, "default renders flags + winsize 0 0 + beacon none");

    cons_test_set_termios(CONS_TERMIOS_ALL);
    n = cons_render_mode(buf, (long)sizeof(buf));
    const char *want_all = "+icanon +echo +isig +icrnl +onlcr winsize 0 0 beacon none\n";
    ok = (n == 58);
    for (long i = 0; ok && i < n; i++) if (buf[i] != want_all[i]) ok = false;
    TEST_ASSERT(ok, "all-set renders every flag with '+'");

    // A too-small buffer renders nothing (never a partial line). The reserve
    // floor is fixed-max (flags 34 + winsize 19 + beacon 14 = 67), never
    // content-dependent (the #55-F4 discipline extended by H-1).
    TEST_EXPECT_EQ(cons_render_mode(buf, 10), 0L, "too-small buffer -> 0");
    TEST_EXPECT_EQ(cons_render_mode(buf, 40), 0L, "no room for the winsize tail -> 0");
    TEST_EXPECT_EQ(cons_render_mode(buf, 66), 0L, "n=66 < the fixed floor -> 0");
    TEST_EXPECT_EQ(cons_render_mode(buf, 67) > 0 ? 1L : 0L, 1L, "n=67 renders");
    cons_test_reset();
}

// #55: the winsize round-trip -- the consctl verb sets it; the mode render,
// the standalone leaf render, and the snapshot all agree; malformed winsize
// tokens reject the WHOLE write (the tcsetattr-atomic seam extends to the
// new verb).
void test_cons_winsize_roundtrip(void) {
    cons_test_reset();

    u16 wc = 1, wr = 1;
    cons_winsize_get(&wc, &wr);
    TEST_ASSERT(wc == 0 && wr == 0, "reset -> winsize unset (0x0)");

    TEST_EXPECT_EQ(cons_set_mode_cmd("winsize 132 50", 14, true), 14L, "winsize verb accepted");
    cons_winsize_get(&wc, &wr);
    TEST_ASSERT(wc == 132 && wr == 50, "snapshot reads 132x50");

    char buf[96];
    long n = cons_render_mode(buf, (long)sizeof(buf));
    const char *want = "-icanon -echo +isig -icrnl -onlcr winsize 132 50 beacon none\n";
    bool ok = (n == 61);
    for (long i = 0; ok && i < n; i++) if (buf[i] != want[i]) ok = false;
    TEST_ASSERT(ok, "mode render carries winsize 132 50");

    n = cons_render_winsize(buf, (long)sizeof(buf));
    const char *leaf = "winsize 132 50\n";
    ok = (n == 15);
    for (long i = 0; ok && i < n; i++) if (buf[i] != leaf[i]) ok = false;
    TEST_ASSERT(ok, "leaf render is winsize 132 50");
    // #55 audit F4: the floor is the fixed 20-byte MAX ("winsize 65535 65535\n"),
    // not content-dependent -- n=20 renders, n=19 returns 0 (conservative-safe).
    TEST_EXPECT_EQ(cons_render_winsize(buf, 20) > 0 ? 1L : 0L, 1L, "leaf: n=20 renders");
    TEST_EXPECT_EQ(cons_render_winsize(buf, 19), 0L, "leaf: n<20 -> 0 (max-reserve floor)");

    // A mixed write applies flags + winsize atomically.
    TEST_EXPECT_EQ(cons_set_mode_cmd("+echo winsize 80 24", 19, true), 19L, "mixed write accepted");
    TEST_ASSERT((cons_test_termios() & CONS_ECHO) != 0u, "mixed write set ECHO");
    cons_winsize_get(&wc, &wr);
    TEST_ASSERT(wc == 80 && wr == 24, "mixed write set 80x24");

    // Malformed winsize rejects the WHOLE write (flags too -- atomic).
    u32 before = cons_test_termios();
    TEST_EXPECT_EQ(cons_set_mode_cmd("winsize 80", 10, true), -1L, "missing rows -> -1");
    TEST_EXPECT_EQ(cons_set_mode_cmd("winsize a b", 11, true), -1L, "non-digit -> -1");
    TEST_EXPECT_EQ(cons_set_mode_cmd("winsize 70000 1", 15, true), -1L, "cols > 65535 -> -1");
    TEST_EXPECT_EQ(cons_set_mode_cmd("-echo winsize 9", 15, true), -1L,
                   "a bad winsize rejects the batch");
    TEST_ASSERT(cons_test_termios() == before, "rejected batch left the flags alone");
    cons_winsize_get(&wc, &wr);
    TEST_ASSERT(wc == 80 && wr == 24, "rejected batch left the winsize alone");

    // "winsizeX" is NOT the verb (the token must end at whitespace/EOL).
    TEST_EXPECT_EQ(cons_set_mode_cmd("winsizeX 1 2", 12, true), -1L, "winsizeX -> -1");
    cons_test_reset();
}

// H-1 (BEACON.md 12.3 / ARCH 23.5.4): the beacon tier round-trip -- the verb
// sets it, the snapshot + the mode render agree, malformed tier words reject
// the WHOLE write (the tcsetattr-atomic seam), the renderer-minted consctl
// (allow_flags=false) may write it, and the renderer's drain closing resets
// it to NONE.
void test_cons_beacon_roundtrip(void) {
    cons_test_reset();
    TEST_EXPECT_EQ((long)cons_beacon_tier(), (long)CONS_BEACON_NONE,
                   "reset -> tier none");

    TEST_EXPECT_EQ(cons_set_mode_cmd("beacon cells", 12, true), 12L,
                   "beacon cells accepted");
    TEST_EXPECT_EQ((long)cons_beacon_tier(), (long)CONS_BEACON_CELLS,
                   "snapshot reads cells");

    char buf[96];
    long n = cons_render_mode(buf, (long)sizeof(buf));
    const char *want = "-icanon -echo +isig -icrnl -onlcr winsize 0 0 beacon cells\n";
    bool ok = (n == 59);
    for (long i = 0; ok && i < n; i++) if (buf[i] != want[i]) ok = false;
    TEST_ASSERT(ok, "mode render carries beacon cells");

    // The renderer-minted consctl (CCONSWINSZONLY -> allow_flags=false) may
    // write the renderer-authority verbs: beacon alone, and mixed with
    // winsize. A flag token still rejects the whole write atomically.
    TEST_EXPECT_EQ(cons_set_mode_cmd("beacon rich", 11, false), 11L,
                   "renderer-minted consctl may set the tier");
    TEST_EXPECT_EQ((long)cons_beacon_tier(), (long)CONS_BEACON_RICH,
                   "snapshot reads rich");
    TEST_EXPECT_EQ(cons_set_mode_cmd("winsize 80 24 beacon cells", 26, false), 26L,
                   "winsize + beacon mixed under allow_flags=false");
    TEST_EXPECT_EQ((long)cons_beacon_tier(), (long)CONS_BEACON_CELLS,
                   "mixed write applied the tier");
    TEST_EXPECT_EQ(cons_set_mode_cmd("+echo beacon rich", 17, false), -1L,
                   "a flag token under allow_flags=false rejects the batch");
    TEST_EXPECT_EQ((long)cons_beacon_tier(), (long)CONS_BEACON_CELLS,
                   "rejected batch left the tier alone");

    // Malformed tier words reject the WHOLE write (atomic with the flags).
    u32 before = cons_test_termios();
    TEST_EXPECT_EQ(cons_set_mode_cmd("beacon", 6, true), -1L, "missing tier -> -1");
    TEST_EXPECT_EQ(cons_set_mode_cmd("beacon loud", 11, true), -1L, "unknown tier -> -1");
    TEST_EXPECT_EQ(cons_set_mode_cmd("beaconx rich", 12, true), -1L, "beaconx -> -1");
    TEST_EXPECT_EQ(cons_set_mode_cmd("+echo beacon loud", 17, true), -1L,
                   "a bad tier rejects the batch");
    TEST_ASSERT(cons_test_termios() == before, "rejected batch left the flags alone");
    TEST_EXPECT_EQ((long)cons_beacon_tier(), (long)CONS_BEACON_CELLS,
                   "rejected writes left the tier alone");

    // The renderer's drain closing resets the tier (no renderer, no sink).
    // cons_drain_close on a never-armed drain is a structural no-op for the
    // drain itself; the tier reset is the observable.
    cons_drain_close();
    TEST_EXPECT_EQ((long)cons_beacon_tier(), (long)CONS_BEACON_NONE,
                   "drain close -> tier none");

    cons_test_reset();
}

// #55: iff-changed -- a CHANGED apply advances winch_events (one tty:winch
// post attempt each); an unchanged rewrite must NOT (a repeat-post storm
// would be a notes-queue DoS on the owner's pgrp). The pgrp fan itself is
// notes_post_pgrp (PTY-1e, separately covered); with no console owner at
// test time the post is a structural no-op, so the counter is the witness.
void test_cons_winsize_winch_iff_changed(void) {
    cons_test_reset();
    TEST_EXPECT_EQ((long)cons_winch_events(), 0L, "reset -> 0 winch events");

    TEST_EXPECT_EQ(cons_set_mode_cmd("winsize 100 40", 14, true), 14L, "set 100x40");
    TEST_EXPECT_EQ((long)cons_winch_events(), 1L, "first set -> 1 event");

    TEST_EXPECT_EQ(cons_set_mode_cmd("winsize 100 40", 14, true), 14L, "rewrite 100x40");
    TEST_EXPECT_EQ((long)cons_winch_events(), 1L, "unchanged rewrite -> NO new event");

    TEST_EXPECT_EQ(cons_set_mode_cmd("winsize 100 41", 14, true), 14L, "set 100x41");
    TEST_EXPECT_EQ((long)cons_winch_events(), 2L, "changed rows -> 2nd event");

    // A flags-only write never touches the winsize (no event).
    TEST_EXPECT_EQ(cons_set_mode_cmd("+echo", 5, true), 5L, "flags-only write");
    TEST_EXPECT_EQ((long)cons_winch_events(), 2L, "flags-only -> no event");
    cons_test_reset();
}

// #55: the is-a-cons qid contract (ARCH 23.5.3) on the devcons vtable -- the
// SYS_CONSOLE_OPEN / std-fd chain's Dev. S_IFCHR posture + the bit-41 marker
// (disjoint from ptyfs's PTS_FLAG bit 40) + SYSTEM-owned + zero-fill (I-13:
// the pad bytes must cross as defined zeroes).
void test_cons_stat_native_qid_contract(void) {
    struct Spoor *cs = devcons.attach(NULL);
    TEST_ASSERT(cs != NULL, "devcons attach");

    struct t_stat st;
    for (size_t i = 0; i < sizeof(st); i++) ((u8 *)&st)[i] = 0xAA;  // poison
    TEST_EXPECT_EQ((long)devcons.stat_native(cs, &st), 0L, "stat_native fills");

    TEST_ASSERT((st.mode & T_S_IFMT) == T_S_IFCHR, "mode is S_IFCHR");
    TEST_ASSERT((st.mode & 0777u) == 0620u, "perm bits 0620");
    TEST_ASSERT((st.qid_path & CONS_STAT_QID_FLAG) != 0u, "bit-41 CONS marker set");
    TEST_ASSERT((st.qid_path & (1ULL << 40)) == 0u, "bit 40 (PTS_FLAG) clear");
    TEST_ASSERT(st.uid == PRINCIPAL_SYSTEM && st.gid == GID_SYSTEM, "SYSTEM-owned");
    TEST_ASSERT(st.qid_type == QTFILE, "qid_type QTFILE");
    TEST_ASSERT(st.size == 0 && st.nlink == 1, "size 0, nlink 1");
    // I-13: the poisoned pad bytes were overwritten by the zero-fill.
    TEST_ASSERT(st._pad_qid[0] == 0 && st._pad_qid[1] == 0 && st._pad_qid[2] == 0,
                "qid pad zero-filled");
    TEST_ASSERT(st._pad_blksize == 0, "blksize pad zero-filled");
    TEST_ASSERT(st.devno == 0, "all 64 bits of devno zero (the slot leaves it to the stamp; no poison in the high half)");

    spoor_unref(cs);
}

// devno-u64: t_stat.devno is 64 bits (widened in place over the old _pad_dev),
// so the stamp spoor_stat_native applies after a clean fill carries a devno
// above 2^32 whole: a 32-bit field cannot hold `wide`.
void test_cons_stat_devno_full_width(void) {
    struct Spoor *cs = devcons.attach(NULL);
    TEST_ASSERT(cs != NULL, "devcons attach");
    const u64 wide = (1ull << 32) + 5u;
    cs->devno = wide;

    struct t_stat st;
    for (size_t i = 0; i < sizeof(st); i++) ((u8 *)&st)[i] = 0xAA;  // poison
    TEST_EXPECT_EQ((long)spoor_stat_native(cs, &st), 0L, "spoor_stat_native fills");
    TEST_ASSERT(st.devno == wide, "all 64 bits of the Spoor's devno reach t_stat");

    spoor_unref(cs);
}

// LS-8b: the canonical line buffer is BOUNDED -- a pathologically long line
// (CONS_LINE_MAX + extra) drops the overflow, never corrupting memory.
//
// #129 sharpened what "delivers what fits" means. Pre-#129 this asserted only
// `n <= 256` (the ring capacity), which was true for two DIFFERENT reasons at
// once -- the line buffer capped at CONS_LINE_MAX, and the ring then truncated
// the flush on top of that -- so the assertion could not tell a bounded line
// from a truncated one. Now exactly one bound applies: 300 chars cap at
// CONS_LINE_MAX, and all 257 flushed bytes reach the ring. Asserting the exact
// count is what distinguishes "the line buffer bounded it" from "the ring ate
// the tail".
void test_cons_cook_line_overflow(void) {
    cons_test_reset();
    sched();
    cons_test_set_termios(CONS_ICANON);               // cooked, no echo

    for (int i = 0; i < 300; i++) cons_rx_input((u8)'A', false);   // > CONS_LINE_MAX (256)
    TEST_ASSERT(cons_rx_input((u8)'\n', false), "the capped line's terminator is accepted");

    static u8 buf[1024];
    long n = cons_drain(buf, (long)sizeof(buf));
    TEST_EXPECT_EQ(n, (long)(CONS_LINE_MAX + 1u),
                   "delivery is bounded by CONS_LINE_MAX alone -- the ring truncates nothing");
    TEST_EXPECT_EQ((long)buf[CONS_LINE_MAX], (long)'\n', "the terminator is last");
    bool all_a = true;
    for (u32 i = 0; i < CONS_LINE_MAX; i++) if (buf[i] != 'A') all_a = false;
    TEST_ASSERT(all_a, "every delivered line byte is 'A' -- no overflow corruption");
    cons_settle_mgr();
}

// PTY-DESIGN "Mode writes deliver, never discard" (2026-08-17; supersedes the
// LS-8b audit-F1 remedy this test used to pin). A consctl mode write that
// CLEARS ICANON delivers the half-assembled line[] to the ring as raw bytes; a
// write that leaves ICANON as it was leaves the assembly alone; raw->canonical
// has nothing pending. The old posture zeroed line[] on ANY write ("TCSAFLUSH")
// and lost the head of a type-ahead line that landed between a foreground
// job's last output and the shell's raw re-arm (LS-CI pty-4: `sle` echoed and
// dropped, `ep 30` executed). Drives the PRODUCTION cons_set_mode_cmd for each
// transition; the F1 hazard (a fragment prepending the NEXT line across
// canonical->raw->canonical) is re-asserted in leg C -- closed by delivery.
// PTY-DESIGN "ISIG characters DISCARD the pending line" (the ccb597b8 round's F5,
// operator-voted 2026-08-17): an ISIG-consumed Ctrl-C in canonical mode
// discards the pending assembly (POSIX NOFLSH-clear; Linux n_tty flushes) --
// a disposition like an erase, not a counted drop; committed lines in the ring
// stay. Three legs, each with the byte value held constant so the discard is
// shown gated on ISIG-CONSUMPTION, not on 0x03:
//   A canonical +isig: "ab" ^C "cd\n" -> the ring gets exactly "cd\n"; the
//     interrupt is pending; no drop counter moved (rx_drop_* all unchanged).
//   B canonical -isig (the CONTROL, one variable away): 0x03 is a data byte and
//     is BUFFERED -- "ab" 0x03 "cd\n" -> "ab\x03cd\n" (6 bytes): the same
//     bytes without ISIG lose nothing.
//   C a committed line survives: "x\n" (in the ring) then "ab" ^C "y\n" ->
//     the ring holds "x\n" + "y\n" -- the ^C discarded ONLY the pending
//     assembly, never the ring.
// Observe -> tear down -> assert (TEST_ASSERT returns; the drains are guarded
// by the non-blocking depth so a regression reads red, not as a hang).
void test_cons_cook_isig_discards_pending_line(void) {
    cons_test_reset();
    sched();
    u8 a_buf[16] = {0}, b_buf[16] = {0}, c_buf[16] = {0};
    u32 bp_raw0 = 1, bp_flush0 = 1, d_line0 = 1, d_ring0 = 1;
    u32 bp_raw1 = 0, bp_flush1 = 0, d_line1 = 0, d_ring1 = 0;

    // ---- LEG A: canonical + ISIG: ^C discards "ab". ----------------------
    cons_test_set_termios(CONS_ICANON | CONS_ISIG);
    cons_rx_counters(&bp_raw0, &bp_flush0, &d_line0, &d_ring0);
    u32 mf0 = cons_rx_drop_modeflush();
    cons_rx_input((u8)'a', false);
    cons_rx_input((u8)'b', false);
    cons_rx_input(0x03u, false);                      // ISIG-consumed: discard the assembly
    bool a_intr = cons_test_intr_pending();
    u32 a_depth_after_ctrlc = cons_test_rx_count();  // nothing reached the ring yet
    cons_rx_input((u8)'c', false);
    cons_rx_input((u8)'d', false);
    cons_rx_input((u8)'\n', false);
    u32  a_cnt = cons_test_rx_count();
    long a_n   = (a_cnt > 0u) ? cons_drain(a_buf, (long)sizeof(a_buf)) : -1;
    cons_rx_counters(&bp_raw1, &bp_flush1, &d_line1, &d_ring1);
    u32 mf1 = cons_rx_drop_modeflush();

    // ---- LEG B: the CONTROL -- canonical, ISIG CLEAR: 0x03 is data. -----
    cons_test_reset();
    sched();
    cons_test_set_termios(CONS_ICANON);
    cons_rx_input((u8)'a', false);
    cons_rx_input((u8)'b', false);
    cons_rx_input(0x03u, false);                      // a data byte, buffered
    cons_rx_input((u8)'c', false);
    cons_rx_input((u8)'d', false);
    cons_rx_input((u8)'\n', false);
    u32  b_cnt = cons_test_rx_count();
    long b_n   = (b_cnt > 0u) ? cons_drain(b_buf, (long)sizeof(b_buf)) : -1;

    // ---- LEG C: a COMMITTED line in the ring survives the ^C. -----------
    cons_test_reset();
    sched();
    cons_test_set_termios(CONS_ICANON | CONS_ISIG);
    cons_rx_input((u8)'x', false);
    cons_rx_input((u8)'\n', false);                   // committed: in the ring
    cons_rx_input((u8)'a', false);
    cons_rx_input((u8)'b', false);
    cons_rx_input(0x03u, false);                      // discards only "ab"
    cons_rx_input((u8)'y', false);
    cons_rx_input((u8)'\n', false);
    u32  c_cnt = cons_test_rx_count();
    long c_n   = (c_cnt > 0u) ? cons_drain(c_buf, (long)sizeof(c_buf)) : -1;
    long c2_n  = (cons_test_rx_count() > 0u) ? cons_drain(&c_buf[2], (long)sizeof(c_buf) - 2) : -1;

    // ---- TEAR DOWN, then ASSERT. ------------------------------------------
    cons_settle_mgr();

    TEST_ASSERT(a_intr, "A: the Ctrl-C was ISIG-consumed (interrupt pending)");
    TEST_EXPECT_EQ((long)a_depth_after_ctrlc, 0L, "A: nothing reached the ring at the ^C");
    TEST_EXPECT_EQ((long)a_cnt, 3L, "A: the ring holds exactly cd + NL");
    TEST_EXPECT_EQ(a_n, 3L, "A: drained 3 bytes");
    TEST_ASSERT(a_buf[0] == 'c' && a_buf[1] == 'd' && a_buf[2] == '\n',
                "A: the delivered line is cd + NL -- ab was DISCARDED by the ^C");
    TEST_ASSERT(bp_raw1 == bp_raw0 && bp_flush1 == bp_flush0 && d_line1 == d_line0
                && d_ring1 == d_ring0 && mf1 == mf0,
                "A: a disposition, not a drop -- no counter moved");

    TEST_EXPECT_EQ((long)b_cnt, 6L, "B (control, ISIG clear): 0x03 is data -- ab,03,cd,NL all delivered");
    TEST_EXPECT_EQ(b_n, 6L, "B: drained 6 bytes");
    TEST_ASSERT(b_buf[0] == 'a' && b_buf[1] == 'b' && b_buf[2] == 0x03u
                && b_buf[3] == 'c' && b_buf[4] == 'd' && b_buf[5] == '\n',
                "B: ab 03 cd NL in order -- the discard is gated on ISIG-consumption, not on the byte");

    TEST_EXPECT_EQ((long)c_cnt, 4L, "C: the committed x+NL and the later y+NL are both in the ring");
    TEST_EXPECT_EQ(c_n, 2L, "C: the first read took its line");
    TEST_EXPECT_EQ(c2_n, 2L, "C: and the second read the next");
    TEST_ASSERT(c_buf[0] == 'x' && c_buf[1] == '\n' && c_buf[2] == 'y' && c_buf[3] == '\n',
                "C: x NL y NL -- the ^C discarded only the pending ab, never the ring");
}

void test_cons_cook_mode_flip_delivers(void) {
    cons_test_reset();
    sched();
    cons_test_set_termios(CONS_ICANON | CONS_ISIG);   // cooked
    cons_test_echo_capture(true);                     // swallow the +echo NL echo (no stray UART byte)
    u8 a_buf[16] = {0}, b_buf[16] = {0}, b2_buf[16] = {0}, c_buf[16] = {0}, c2_buf[16] = {0};

    // OBSERVE FIRST, TEAR DOWN, ASSERT LAST: TEST_ASSERT returns, and this test
    // arms echo capture + drives the production consctl path, so an assertion
    // that returned early would leave that state armed for the next test (the
    // #133 sweep names it "LEAKED-STATE(echo-capture)"). Every drain below is
    // ALSO gated on the non-blocking depth: devcons.read parks on an empty
    // ring, and a regression must read as a red line, not a hang.

    // ---- LEG A: canonical->canonical (+echo) KEEPS the fragment. -----------
    cons_rx_input((u8)'a', false);
    cons_rx_input((u8)'b', false);
    cons_rx_input((u8)'c', false);
    long a_rc    = cons_set_mode_cmd("+echo", 5, true);
    u32  a_mid   = cons_test_rx_count();              // still assembling: 0
    cons_rx_input((u8)'\n', false);
    u32  a_cnt   = cons_test_rx_count();              // abc + NL: 4
    long a_n     = (a_cnt > 0u) ? cons_drain(a_buf, sizeof(a_buf)) : -1;

    // ---- LEG B: canonical->raw (-icanon) DELIVERS the fragment at once. ----
    cons_rx_input((u8)'d', false);
    cons_rx_input((u8)'e', false);
    u32  b_pre   = cons_test_rx_count();              // assembling: 0
    u32  b_mf0   = cons_rx_drop_modeflush();
    long b_rc    = cons_set_mode_cmd("-icanon", 7, true);
    u32  b_cnt   = cons_test_rx_count();              // de delivered: 2 (pre-fix 0)
    long b_n     = (b_cnt > 0u) ? cons_drain(b_buf, sizeof(b_buf)) : -1;
    u32  b_mf1   = cons_rx_drop_modeflush();
    cons_rx_input((u8)'f', false);                    // the next raw byte follows
    u32  b2_cnt  = cons_test_rx_count();
    long b2_n    = (b2_cnt > 0u) ? cons_drain(b2_buf, sizeof(b2_buf)) : -1;

    // ---- LEG C: the F1 shape -- gh -> raw -> canonical -> ij + NL. --------
    long c_rc1   = cons_set_mode_cmd("+icanon", 7, true);
    cons_rx_input((u8)'g', false);
    cons_rx_input((u8)'h', false);
    long c_rc2   = cons_set_mode_cmd("-icanon", 7, true);
    u32  c_cnt   = cons_test_rx_count();              // gh delivered on the flip: 2
    long c_n     = (c_cnt > 0u) ? cons_drain(c_buf, sizeof(c_buf)) : -1;
    long c_rc3   = cons_set_mode_cmd("+icanon", 7, true);
    u32  c_pend  = cons_test_rx_count();              // nothing pending: 0
    cons_rx_input((u8)'i', false);
    cons_rx_input((u8)'j', false);
    cons_rx_input((u8)'\n', false);
    u32  c2_cnt  = cons_test_rx_count();              // exactly ij + NL: 3
    long c2_n    = (c2_cnt > 0u) ? cons_drain(c2_buf, sizeof(c2_buf)) : -1;

    // ---- TEARDOWN, unconditionally, before the first assertion. ---------
    cons_settle_mgr();

    // ---- LEG A -----------------------------------------------------------
    TEST_EXPECT_EQ(a_rc, 5L, "A: consctl +echo accepted");
    TEST_EXPECT_EQ(a_mid, 0u,
                   "A: still assembling -- nothing reached the ring on a canonical->canonical write");
    TEST_EXPECT_EQ(a_cnt, 4u, "A: Enter delivered abc + NL to the ring -- the write did not eat abc");
    TEST_EXPECT_EQ(a_n, 4L, "A: the WHOLE line drains");
    TEST_ASSERT(a_buf[0] == 'a' && a_buf[1] == 'b' && a_buf[2] == 'c' && a_buf[3] == '\n',
                "A: and it is abc + NL");

    // ---- LEG B -----------------------------------------------------------
    TEST_EXPECT_EQ(b_pre, 0u, "B precondition: de is assembling, ring empty");
    TEST_EXPECT_EQ(b_rc, 7L, "B: consctl -icanon accepted");
    TEST_EXPECT_EQ(b_cnt, 2u,
                   "B: the mode write put de in the ring (pre-fix: 0, the fragment was zeroed)");
    TEST_EXPECT_EQ(b_n, 2L, "B: the pending de DRAINS -- no newline appended");
    TEST_ASSERT(b_buf[0] == 'd' && b_buf[1] == 'e', "B: and it is de");
    TEST_EXPECT_EQ(b_mf1, b_mf0, "B: it fit -- no drop counted");
    TEST_EXPECT_EQ(b2_cnt, 1u, "B: the next raw byte is in the ring");
    TEST_EXPECT_EQ(b2_n, 1L, "B: and drains after de");
    TEST_ASSERT(b2_buf[0] == 'f', "B: and it is f");

    // ---- LEG C -----------------------------------------------------------
    TEST_EXPECT_EQ(c_rc1, 7L, "C: back to canonical");
    TEST_EXPECT_EQ(c_rc2, 7L, "C: canonical->raw accepted");
    TEST_EXPECT_EQ(c_cnt, 2u, "C: gh delivered on the flip");
    TEST_EXPECT_EQ(c_n, 2L, "C: gh drains");
    TEST_EXPECT_EQ(c_rc3, 7L, "C: raw->canonical accepted");
    TEST_EXPECT_EQ(c_pend, 0u, "C: nothing pending after raw->canonical");
    TEST_EXPECT_EQ(c2_cnt, 3u, "C: exactly ij + NL reached the ring -- no stranded prefix");
    TEST_EXPECT_EQ(c2_n, 3L, "C: the next line drains whole");
    TEST_ASSERT(c2_buf[0] == 'i' && c2_buf[1] == 'j' && c2_buf[2] == '\n',
                "C: and it is ij + NL");
}

// LS-8b audit F2a: the canonical WHOLE-LINE poll edge. Ordinary chars buffer in
// line[] with the ring EMPTY (no poll edge while the line assembles); Enter
// flushes the whole line to the ring in ONE cons_rx_input call, arming the
// empty->non-empty edge exactly once + waking console_mgr, whose deferred walk
// makes the hook ready (the cons_poll.tla I-9 relay, driven by a multi-byte
// flush rather than the single-byte 8a path).
// The canonical-mode twin of cons_poll_dance -- the same #58 shape (held mgr +
// error-string returns + unregister-on-every-exit in the caller): its
// post-Enter pending/!ready asserts carried the identical peer-CPU-dispatch
// race, and any mid-dance failure leaked the hook.
static const char *cons_cook_edge_dance(struct poll_waiter *pw) {
    short rev = cons_poll(POLLIN, pw);
    if ((rev & POLLIN) != 0) return "empty cons: POLLIN at register";
    if (pw->ready) return "poll_waiter ready before any line";

    // Buffer "hi": canonical mode holds it in line[]; the ring stays EMPTY, so
    // there is NO poll edge and console_mgr is NOT woken (the bytes have not
    // entered the ring -- POSIX canonical: a poller waits for a full line).
    cons_rx_input((u8)'h', false);
    cons_rx_input((u8)'i', false);
    if (cons_test_pollwake_pending()) return "buffered chars armed a ring edge";
    if (pw->ready) return "poll wake fired while the line was still assembling";

    // Enter: the whole line ("hi" + NL) flushes to the ring in ONE call, arming
    // the empty->non-empty edge once + waking console_mgr (deferred -- the IRQ
    // producer does NOT walk the hook). Deterministic under the hold.
    cons_rx_input((u8)'\n', false);
    if (!cons_test_pollwake_pending()) return "Enter did not arm the poll edge";
    if (pw->ready) return "the IRQ producer walked the hook (must defer)";

    cons_test_mgr_hold(false);
    for (int i = 0; i < 100000 && !pw->ready; i++) sched();
    if (!pw->ready) return "console_mgr's deferred walk never set the hook ready";
    if (cons_test_pollwake_pending()) return "poll_wake_pending not consumed";

    // The ring holds the whole delivered line.
    u8 buf[8];
    long n = cons_drain(buf, sizeof(buf));
    if (n != 3L) return "the ring does not hold the delivered line hi+NL";
    if (!(buf[0]=='h' && buf[1]=='i' && buf[2]=='\n')) return "line is not hi\\n";
    return NULL;
}

void test_cons_cook_canonical_poll_edge(void) {
    cons_test_mgr_hold(true);           // deterministic dance (#58)
    cons_test_reset();
    cons_test_set_termios(CONS_ICANON | CONS_ISIG);     // cooked, no echo

    struct Rendez r; rendez_init(&r);
    struct poll_waiter pw; poll_waiter_init(&pw, &r);
    const char *err = cons_cook_edge_dance(&pw);
    poll_waiter_list_unregister(&pw);   // NoStaleHook on EVERY path (#58)
    cons_test_mgr_hold(false);          // idempotent (the err path may still hold)
    TEST_ASSERT(err == NULL, err ? err : "unreachable");
    cons_settle_mgr();
}

// =============================================================================
// G-4: the console-renderer drain/feed backend (TAPESTRY.md section 18.7).
// The drain taps cons_emit (program output + echo); the feed injects bytes
// into the SAME line discipline as UART RX. Driven synthetically with echo
// capture on (UART suppressed) so the tests assert both sinks exactly.
// =============================================================================

// The tap mirrors program output into the drain while the UART sink (here:
// the capture buffer) stays byte-identical -- the tee property. Disarmed, the
// tap is inert; armed, every cons_emit byte lands in both.
void test_cons_drain_tap_mirrors_output(void) {
    cons_test_reset();
    cons_test_echo_capture(true);

    // Disarmed (boot state): output reaches the UART sink only.
    TEST_EXPECT_EQ(cons_output_write("pre", 3), 3L, "write accepted disarmed");
    TEST_EXPECT_EQ(cons_test_drain_count(), 0u, "disarmed drain captured nothing");

    TEST_EXPECT_EQ(cons_drain_open(), 0, "drain arms");
    TEST_EXPECT_EQ(cons_drain_open(), -1, "second concurrent open refused (single-open)");

    TEST_EXPECT_EQ(cons_output_write("hi\n", 3), 3L, "write accepted armed");
    TEST_EXPECT_EQ(cons_test_drain_count(), 3u, "drain captured the 3 bytes");

    u8 dbuf[8];
    long dn = cons_drain_read(dbuf, sizeof(dbuf));
    TEST_EXPECT_EQ(dn, 3L, "drain read returns the buffered bytes");
    TEST_ASSERT(dbuf[0]=='h' && dbuf[1]=='i' && dbuf[2]=='\n', "drain bytes == output");

    // The tee: the UART capture holds pre + hi\n -- the serial side unchanged.
    u8 cap[16];
    u32 got = cons_test_echo_captured(cap, sizeof(cap));
    TEST_EXPECT_EQ(got, 6u, "UART sink saw all 6 bytes (tee, not switch)");
    TEST_ASSERT(cap[3]=='h' && cap[4]=='i' && cap[5]=='\n', "UART bytes unchanged");

    cons_drain_close();
    cons_test_echo_capture(false);
    cons_test_reset();
}

// The feed runs the EXISTING line discipline: canonical assembly + echo (the
// echo landing in BOTH sinks -- the renderer paints its own echo) + ISIG (a
// graphical Ctrl-C posts `interrupt` exactly like a serial one). is_break is
// structurally unreachable from the feed (I-27: no SAK forgery).
void test_cons_drain_feed_runs_discipline(void) {
    cons_test_reset();
    cons_test_set_termios(CONS_ICANON | CONS_ECHO | CONS_ISIG);
    cons_test_echo_capture(true);
    TEST_EXPECT_EQ(cons_drain_open(), 0, "drain arms");

    // Feed a canonical line: assembled, delivered on NL, echoed to both sinks.
    TEST_EXPECT_EQ(cons_feed_write("ab\n", 3), 3L, "feed accepted");
    u8 in[8];
    long n = cons_input_read(in, sizeof(in));
    TEST_EXPECT_EQ(n, 3L, "the cooked line reached the input ring");
    TEST_ASSERT(in[0]=='a' && in[1]=='b' && in[2]=='\n', "line is ab\\n");

    u8 cap[8];
    u32 got = cons_test_echo_captured(cap, sizeof(cap));
    TEST_EXPECT_EQ(got, 3u, "echo emitted to the UART sink");
    TEST_EXPECT_EQ(cons_test_drain_count(), 3u, "echo ALSO mirrored into the drain");
    u8 dbuf[8];
    TEST_EXPECT_EQ(cons_drain_read(dbuf, sizeof(dbuf)), 3L, "drain read gets the echo");
    TEST_ASSERT(dbuf[0]=='a' && dbuf[1]=='b' && dbuf[2]=='\n', "drain echo == ab\\n");

    // The graphical Ctrl-C: ISIG cooks a fed 0x03 into the deferred interrupt.
    // #187: this is the site that actually fired -- EXTINCTION 1358/1359 on
    // 1-in-8 boots of a byte-identical kernel. cons_feed_write reaches the same
    // cooking path as cons_rx_input and ends in the same mgr wakeup, so the
    // read one statement later raced the mgr on a peer CPU. The flag reading
    // false meant the interrupt was DELIVERED, not lost.
    cons_test_mgr_hold(true);
    bool intr_before = cons_test_intr_pending();
    long fed         = cons_feed_write("\x03", 1);
    bool intr_after  = cons_test_intr_pending();
    cons_test_mgr_hold(false);
    TEST_ASSERT(!intr_before, "no interrupt pending before");
    TEST_EXPECT_EQ(fed, 1L, "Ctrl-C fed");
    TEST_ASSERT(intr_after, "fed Ctrl-C cooked to the interrupt (ISIG)");

    cons_drain_close();
    cons_test_echo_capture(false);
    cons_settle_mgr();
}

// Bounded drain: overflow drops OLDEST so the newest output (the prompt the
// user needs to see) survives; writers never block.
void test_cons_drain_overflow_drops_oldest(void) {
    cons_test_reset();
    cons_test_echo_capture(true);
    TEST_EXPECT_EQ(cons_drain_open(), 0, "drain arms");

    // Fill exactly + 8 more. The ring is 8192; feed 8200 'a's then a tail
    // marker so the drop-oldest is observable at the read side.
    u8 chunk[64];
    for (u32 i = 0; i < sizeof(chunk); i++) chunk[i] = (u8)'a';
    for (int k = 0; k < 128; k++)                        // 8192 'a's
        TEST_EXPECT_EQ(cons_output_write(chunk, sizeof(chunk)), (long)sizeof(chunk),
                       "fill chunk accepted");
    TEST_EXPECT_EQ(cons_test_drain_overflow(), 0u, "exactly-full: no drop yet");
    TEST_EXPECT_EQ(cons_output_write("XYZ", 3), 3L, "overflow write accepted (never blocks)");
    TEST_EXPECT_EQ(cons_test_drain_overflow(), 3u, "3 oldest bytes dropped");
    TEST_EXPECT_EQ(cons_test_drain_count(), 8192u, "count stays at capacity");

    // Drain fully: the LAST 3 bytes must be the newest ("XYZ").
    u8 *big = test_scratch(8192);
    TEST_ASSERT(big, "a buffer");
    long total = 0;
    while (total < 8192) {
        long r = cons_drain_read(big + total, 8192 - total);
        TEST_ASSERT(r > 0, "drain read progresses");
        total += r;
    }
    TEST_EXPECT_EQ(total, 8192L, "full capacity drained");
    TEST_ASSERT(big[8189]=='X' && big[8190]=='Y' && big[8191]=='Z',
                "newest bytes survived the drop-oldest");

    cons_drain_close();
    cons_test_echo_capture(false);
    cons_test_reset();
}

// Close semantics: disarm stops the tap; a fresh open starts a FRESH epoch
// (stale bytes discarded); a read attempt on a closed drain is refused.
void test_cons_drain_close_and_reopen_epoch(void) {
    cons_test_reset();
    cons_test_echo_capture(true);
    TEST_EXPECT_EQ(cons_drain_open(), 0, "drain arms");
    TEST_EXPECT_EQ(cons_output_write("old", 3), 3L, "bytes into epoch 1");
    cons_drain_close();

    u8 b[4];
    TEST_EXPECT_EQ(cons_drain_read(b, sizeof(b)), -1L, "read on a closed drain refused");
    TEST_EXPECT_EQ(cons_output_write("gone", 4), 4L, "closed: write still accepted");

    TEST_EXPECT_EQ(cons_drain_open(), 0, "re-open");
    TEST_EXPECT_EQ(cons_test_drain_count(), 0u, "fresh epoch: stale bytes discarded");
    cons_drain_close();
    cons_test_echo_capture(false);
    cons_test_reset();
}

// The drain's POLLIN readiness + the deferred-wake relay (the LS-8a second
// instance): a drain byte's empty->non-empty edge arms drain poll_wake_pending
// + wakes console_mgr; the hook is walked in process context only. A disarmed
// drain is POLLIN-ready (EOF is readable).
// The drain twin of cons_poll_dance -- same #58 shape: error-string returns so
// the caller unregisters on EVERY exit; the mgr held across the produce/assert
// legs (THIS test's "byte armed the drain poll edge" assert is the one a
// peer-CPU mgr dispatch raced on 2026-07-21 -- the failing assert's early
// return leaked the hook on the DRAIN list, and devdev.renderer_gate's later
// walk extincted on the reused frame: EXTINCTION: pw_wake).
static const char *cons_drain_dance(struct poll_waiter *pw) {
    short rev = cons_drain_poll(POLLIN, pw);
    if ((rev & POLLIN) != 0) return "empty drain: POLLIN at register";
    if (pw->ready) return "hook ready before any byte";

    cons_output_write("k", 1);
    if (!cons_test_drain_pollwake_pending()) return "byte did not arm the drain poll edge";
    if (pw->ready) return "the producer walked the drain hook (must defer)";

    cons_test_mgr_hold(false);
    for (int i = 0; i < 100000 && !pw->ready; i++) sched();
    if (!pw->ready) return "console_mgr's deferred walk never set the drain hook ready";
    if (cons_test_drain_pollwake_pending()) return "the drain poll edge was not consumed";
    if ((cons_drain_poll(POLLIN, NULL) & POLLIN) == 0)
        return "buffered drain byte: POLLIN not ready on re-sample";
    return NULL;
}

void test_cons_drain_poll_deferred_wake(void) {
    cons_test_reset();
    cons_test_echo_capture(true);
    // The open-assert precedes the hold + the hook: a failure here latches
    // nothing and leaks nothing.
    TEST_EXPECT_EQ(cons_drain_open(), 0, "drain arms");
    cons_test_mgr_hold(true);           // deterministic dance (#58)

    struct Rendez r; rendez_init(&r);
    struct poll_waiter pw; poll_waiter_init(&pw, &r);
    const char *err = cons_drain_dance(&pw);
    poll_waiter_list_unregister(&pw);   // NoStaleHook on EVERY path (#58)
    cons_test_mgr_hold(false);          // idempotent (the err path may still hold)
    TEST_ASSERT(err == NULL, err ? err : "unreachable");

    // Disarmed -> POLLIN (EOF readable), so a parked poller never strands.
    cons_drain_close();
    TEST_ASSERT((cons_drain_poll(POLLIN, NULL) & POLLIN) != 0,
                "closed drain reads EOF -> POLLIN-ready");

    cons_test_echo_capture(false);
    cons_settle_mgr();
}

// ---------------------------------------------------------------------------
// cons.tx_role_serializes_writers (#75)
// ---------------------------------------------------------------------------
//
// THE #75 REGRESSION. cons_output_write must be atomic against other console
// writers (ARCH section 23.5.2): while one writer holds the TX writer role, a
// second must PARK rather than emit. Pre-P1-F the loop held no lock at all --
// cons_output_write walked byte-by-byte into a lock-free uart_putc -- so two
// CPUs interleaved at BYTE granularity, shredding multi-byte glyphs (the 3-byte
// U+22A2) and SGR escapes in 10 of 40 gate boots.
//
// The RING deliberately has no test of its own: every byte of console output on
// every boot flows through it, so a ring bug means no boot at all. The ROLE is
// what needs pinning -- its absence is SILENT until two CPUs happen to race.
//
// NON-VACUOUS: with cons_tx_role_acquire() removed from cons_output_write the
// writer emits immediately, so g_txr_ran reaches 2 and the capture buffer holds
// "BBBB" after the first sched() -- both asserts below fail.
//
// Echo capture is on so the writer's bytes land in an observable buffer instead
// of the real UART, letting the test assert on EXACTLY what was emitted and
// when. Capture short-circuits cons_emit_wait AFTER the role is taken, so the
// role -- the thing under test -- is exercised unchanged.

static volatile u32  g_txr_ran;
static volatile long g_txr_ret;
static volatile bool g_txr_exited;

static void txr_writer(void) {
    g_txr_ran++;
    g_txr_ret = cons_output_write("BBBB", 4);
    g_txr_ran++;
    test_kthread_park_terminal(&g_txr_exited);
}

void test_cons_tx_role_serializes_writers(void) {
    u8  got[16];
    u32 n;

    g_txr_ran = 0;
    g_txr_ret = -999;
    g_txr_exited = false;

    // Build the contender FIRST, while nothing global is owned yet. thread_create
    // can fail (OOM), and TEST_ASSERT is `test_fail(); return;` -- so if this sat
    // below the hold, an allocation failure would return with the TX writer role
    // HELD and hang the boot exactly as described below. Creating does not run it;
    // ready() below is what starts it, so the ordering is free.
    //
    // #130-R2 F2: this is the same finding as the comment further down, one step
    // earlier in the function. That fix converted every assert BELOW the hold and
    // never looked ABOVE it -- the SETUP asserts kept the hazard the rest of the
    // test had just been rewritten to avoid. A window's discipline starts where
    // the window opens, not where the interesting code does.
    struct Thread *w = test_kthread_create(txr_writer);
    TEST_ASSERT(w != NULL, "thread_create");

    cons_test_echo_capture(true);

    // Hold the role from the test thread, standing in for a first writer that
    // is mid-call (a real one parks in the room-wait; the observable state is
    // identical -- the role is held).
    cons_test_tx_role_hold();
    bool role_held_before = cons_test_tx_role_held();

    ready(w);

    // Let the writer run until it parks on the role. SMP placement means one
    // sched() does not guarantee it ran (the #77 lesson) -- wait on the
    // OBSERVABLE, bounded.
    // #92-audit F3: RECORD across the role-held window, CLEAN UP, then assert.
    //
    // The SOFT macro alone bought nothing here: every assertion below used to
    // sit INSIDE the held-role window, and TEST_EXPECT_EQ is TEST_ASSERT, which
    // is `test_fail(); return;`. So the first failure returned with the TX
    // writer role still HELD (the drop below skipped) -- and
    // cons_tx_role_acquire parks contenders UNTIMED, so every later console
    // writer parks forever: the boot hangs and the rest of the suite never
    // runs. That is precisely the outcome test.h says is unacceptable, and it
    // is what SOFT exists to prevent -- but SOFT only defers ITS OWN failure;
    // the very next line re-introduced the early return.
    //
    // The room-wait sibling below already does it right (record into locals,
    // lift the stall, THEN assert). This is that shape.
    TEST_YIELD_UNTIL_SOFT(g_txr_ran >= 1u);
    u32 ran_entered = g_txr_ran;

    // THE PROPERTY: it must NOT have emitted anything while the role is held.
    for (int spins = 0; spins < 100; spins++) sched();
    u32 ran_parked = g_txr_ran;
    u32 n_while_held = cons_test_echo_captured(got, sizeof got);

    // Release: the contender must wake, complete, and emit its bytes CONTIGUOUSLY.
    cons_test_tx_role_drop();
    TEST_YIELD_UNTIL_SOFT(g_txr_ran >= 2u);
    u32 ran_resumed = g_txr_ran;
    long ret_bytes  = g_txr_ret;

    n = cons_test_echo_captured(got, sizeof got);
    u8  b0 = (n > 0) ? got[0] : 0, b1 = (n > 1) ? got[1] : 0;
    u8  b2 = (n > 2) ? got[2] : 0, b3 = (n > 3) ? got[3] : 0;

    // Cleanup FIRST -- unconditionally, before any assert can return.
    cons_test_echo_capture(false);
    bool joined = test_kthread_join_free(w, &g_txr_exited);
    cons_settle_mgr();
    if (!joined) return;

    // Now it is safe to fail: the role is dropped, capture is disarmed, and the
    // contender is joined, so a red assert costs one test rather than the boot.
    TEST_ASSERT(role_held_before, "role held before the contender runs");
    TEST_EXPECT_EQ(ran_entered, 1u, "contender entered cons_output_write");
    TEST_EXPECT_EQ(ran_parked,  1u, "contender is PARKED on the role, not emitting");
    TEST_EXPECT_EQ(n_while_held, 0u, "no byte of the contender's write reached the console");
    TEST_EXPECT_EQ(ran_resumed, 2u, "contender resumed after the role freed");
    TEST_EXPECT_EQ(ret_bytes,   4L, "contender wrote all 4 bytes");
    TEST_EXPECT_EQ(n, 4u, "exactly the contender's 4 bytes were emitted");
    TEST_ASSERT(b0 == 'B' && b1 == 'B' && b2 == 'B' && b3 == 'B',
                "the write landed contiguous and intact");
}

// ---------------------------------------------------------------------------
// cons.tx_room_wait_and_deadline (#75-audit F2)
// ---------------------------------------------------------------------------
//
// THE OWED TEST from the #75 close. tx_role_serializes_writers (above) covers
// the writer role, but it runs under echo capture -- which short-circuits
// cons_emit_wait BEFORE cons_tx_push_nowait -- so it never reaches the ring.
// That left the ring's two wait/wake legs with no deterministic coverage:
//
//   (A) the #67 DEADLINE. A stalled host consumer must yield a bounded SHORT
//       WRITE. This is the anti-wedge property of the trusted-path console: if
//       it regressed, a paused terminal would HANG every console writer instead
//       of dropping bytes -- and a hang here takes the console with it, so the
//       failure would be silent.
//   (B) the ROOM-WAIT I-9 wake. A writer parked on a full ring must resume when
//       the drain frees a slot. A lost wake strands it for the whole deadline,
//       and without (A) forever.
//
// uart_test_tx_stall emulates the stall (the FIFO never accepts AND TXIM arming
// is gated -- a software-only stall against an EMPTY hardware FIFO would leave
// the TX line asserted against a drain that can never progress: an IRQ storm).
// The harness prints via uart_puts (direct), which the stall leaves alone, so
// test output still reaches the console across the window.
//
// The filler is DISCARDED, never flushed. A test that dumped a ring's worth of
// padding into the boot log to prove a point would be manufacturing the next
// harness-blindness bug (#74/#85/#87) in order to test this one.
//
// NON-VACUOUS against PRODUCTION code (revert probes recorded in the commit):
//   (A) make cons_emit_wait give up on a full ring without tsleeping at all
//       (an instant drop) -> the elapsed assertion fails. Removing the
//       TSLEEP_TIMEDOUT arm outright instead hangs the boot here, which is the
//       same property observed the other way round.
//   (B) drop the `if (freed) wakeup(...)` from cons_tx_drain_from_irq -> the
//       parked writer is never woken, and the wait for it runs out. That needs
//       the writer's own deadline to be later: at it a sleep looks once more,
//       finds the room, and goes on as if it had been woken.
//       The same from cons_tx_drain_until, for tx_flush_wakes_the_writer.

static volatile u32  g_txw_ran;
static volatile long g_txw_ret;

// The contender runs in a test_dying slot: a thread of a fresh Proc, so a kill
// ends one parked in the role or room wait (each returns on its own Proc's
// death, #811), and the runner's sweep kills and reaps one a failed test left.
static struct test_dying g_txw_slot;

static void txw_writer(void *arg) {
    (void)arg;
    g_txw_ran++;
    g_txw_ret = cons_output_write(" ", 1);   // SPACE: see the filler note below
    g_txw_ran++;
}

static void txw_fill_with_spaces(void) {
    for (u32 i = 0; i < TXW_FILL_MAX; i++) fx_txw_fill()[i] = (u8)' ';
}

static bool txw_interrupt(void) {
    cons_tx_drain_from_irq();
    return true;
}

// Part (B), for each of the two drains that free room. Lifting the stall arms no interrupt, so
// `drain` is the only one that can wake the writer.
static void txw_woken_by(u32 cap, bool (*drain)(void)) {
    g_txw_ran = 0;
    g_txw_ret = -999;

    // Part (A) asserts only AFTER its unstall, and this does the same --
    // it records into locals across the stalled window and asserts once the
    // stall is lifted. This is deliberate: TEST_ASSERT returns from the test on
    // failure, so an assertion INSIDE the window would leave the console TX ring
    // permanently stalled, and every later test that writes real console bytes
    // would then block 20 ms per byte against a ring that can never drain --
    // turning a clean FAIL into a mystery timeout. A test's failure mode must
    // not destroy the diagnosis (#74/#85/#87 are all that bug in other clothes).
    uart_test_tx_stall(true);
    cons_test_tx_room_wait_far(TEST_FAR_NS);

    // Fill to exactly full from this thread: every push fits, so this never
    // parks and the role is released before the contender starts.
    long b_filled   = cons_output_write(fx_txw_fill(), (long)cap);
    u32  b_cnt_full = cons_test_tx_ring_count();
    u32  waits0     = cons_test_tx_room_waits();

    bool w = test_dying_start(&g_txw_slot, txw_writer, NULL, /*dead_now=*/false);
    u32 b_waits = waits0, b_ran_parked = 0, b_cnt_parked = 0;
    u32 b_freed = 0, b_cnt_left = 0, b_ran_silent = 0;
    bool b_asleep = false;
    if (w) {
        // Wait for the PARK ITSELF, not for a proxy: "it ran and has not
        // finished" is none, and neither is the count of the waits, which is
        // raised before the sleep. A writer that still stands between the two
        // finds the room below by itself.
        TEST_YIELD_UNTIL_SOFT((cons_test_tx_room_waits() != waits0 && test_dying_parked(&g_txw_slot)) ||
                              g_txw_ran >= 2u);
        b_asleep     = test_dying_parked(&g_txw_slot);
        b_waits      = cons_test_tx_room_waits();
        b_ran_parked = g_txw_ran;
        b_cnt_parked = cons_test_tx_ring_count();

        // Now make the wake come from PRODUCTION, not from this test. Silently
        // discard all but two bytes (wake=false, so the writer stays parked
        // even though the ring has room -- tsleep re-checks its cond only on a
        // wake); the real drain below then moves those two and
        // delivers the wake under test. Two bytes is also all the filler that
        // ever reaches the console from this test.
        b_freed      = cons_test_tx_ring_free(cap - 2u, false);
        b_cnt_left   = cons_test_tx_ring_count();
        b_ran_silent = g_txw_ran;
    }

    uart_test_tx_stall(false);

    // The drain runs before the assertions so the parked writer always gets its
    // wake and completes -- otherwise a failing assertion here would strand it
    // and the join below would have nothing to join.
    bool b_drained  = false;
    u32  b_ran_done = 0;
    long b_ret      = -999;
    if (w) {
        b_drained  = drain();
        TEST_YIELD_UNTIL_SOFT(g_txw_ran >= 2u);
        b_ran_done = g_txw_ran;
        b_ret      = g_txw_ret;
    }
    cons_test_tx_room_wait_far(0u);
    cons_test_tx_ring_free(cap, true);
    u32 b_cnt_end = cons_test_tx_ring_count();

    TEST_ASSERT(w, "start the contender");
    TEST_EXPECT_EQ((u32)b_filled, cap, "ring filled to capacity without parking");
    TEST_EXPECT_EQ(b_cnt_full, cap, "ring full");
    TEST_ASSERT(b_waits > waits0 && b_asleep, "the contender PARKED on the room-wait");
    TEST_EXPECT_EQ(b_ran_parked, 1u, "parked writer has not completed");
    TEST_EXPECT_EQ(b_cnt_parked, cap, "ring still full while parked");
    TEST_EXPECT_EQ(b_freed, cap - 2u, "silently freed all but two bytes");
    TEST_EXPECT_EQ(b_cnt_left, 2u, "two bytes left to drain");
    TEST_EXPECT_EQ(b_ran_silent, 1u, "a silent free does NOT wake the writer");
    TEST_ASSERT(b_drained, "the two bytes went out");
    TEST_EXPECT_EQ(b_ran_done, 2u, "writer woke and completed");
    TEST_EXPECT_EQ(b_ret, 1L,
                   "the parked byte was written");
    TEST_EXPECT_EQ(b_cnt_end, 0u, "filler discarded");

    TEST_YIELD_UNTIL(test_dying_done(&g_txw_slot));
    test_dying_reap(&g_txw_slot);
    cons_settle_mgr();
}

void test_cons_tx_room_wait_and_deadline(void) {
    const u32 cap      = cons_test_tx_ring_capacity();
    const u64 deadline = cons_test_tx_room_wait_ns();

    TEST_ASSERT(cap + 64u <= TXW_FILL_MAX,
                "filler must exceed the ring -- grow TXW_FILL_MAX");
    // Asserted, not assumed: cons_tx_arm() runs at boot_main before
    // test_run_all(). Disarmed, every push takes the direct path and succeeds,
    // so the ring could never fill and BOTH legs below would pass vacuously.
    TEST_ASSERT(cons_test_tx_armed(),
                "TX ring must be armed or this test is vacuous");

    // SPACE deliberately, for two reasons. No NL, so ONLCR does not expand and
    // one input byte is exactly one ring byte -- that is what makes the counts
    // below exact. And part (B) genuinely drains a couple of bytes to the wire
    // (that is the point: the wake must come from the real drain), so whatever
    // survives lands in the boot log next to this test's own PASS line. Spaces
    // are invisible there; '.' produced a "..PASS" that reads like corruption
    // in a log whose trustworthiness is the whole reason this test exists.
    txw_fill_with_spaces();

    cons_test_tx_ring_free(cap, true);
    TEST_EXPECT_EQ(cons_test_tx_ring_count(), 0u, "ring empty before the test");

    // --- (A) the #67 deadline: a stalled consumer yields a SHORT write -------
    u32 dropped0 = cons_test_tx_dropped();
    uart_test_tx_stall(true);
    u64 t0      = timer_now_ns();
    long ret    = cons_output_write(fx_txw_fill(), (long)(cap + 64u));
    u64 elapsed = timer_now_ns() - t0;
    uart_test_tx_stall(false);

    // Sample and DISCARD before asserting, for the same reason part (B) does:
    // TEST_ASSERT returns on failure, and a return with a ring's worth of filler
    // still queued would let the next console write flush thousands of stray
    // bytes into the boot log. Clean up first, judge second.
    u32 a_dropped = cons_test_tx_dropped();
    u32 a_cnt     = cons_test_tx_ring_count();
    cons_test_tx_ring_free(cap, true);
    u32 a_cnt_end = cons_test_tx_ring_count();

    // Exact, not a range. In the kernel test phase there is provably no other
    // console writer -- EL0 does not exist yet, and echo needs RX at a prompt
    // that has not been printed. If this ever misses, something DID write to
    // the console during the test phase and that is worth knowing.
    TEST_EXPECT_EQ((u32)ret, cap,
                   "short write: exactly a ring's worth accepted, the rest dropped");
    TEST_ASSERT(ret < (long)(cap + 64u), "the write did NOT complete in full");
    TEST_ASSERT(elapsed >= deadline,
                "the writer PARKED for the deadline (not an instant drop)");
    TEST_ASSERT(a_dropped > dropped0, "the deadline drop was counted");
    TEST_EXPECT_EQ(a_cnt, cap, "ring holds the accepted bytes");
    TEST_EXPECT_EQ(a_cnt_end, 0u,
                   "filler discarded -- no test padding reached the console");

    // --- (B) the room-wait I-9 wake -----------------------------------------
    txw_woken_by(cap, txw_interrupt);
}

// The kernel's own flush frees room as well, and owes the parked writer the same wake.
void test_cons_tx_flush_wakes_the_writer(void) {
    const u32 cap = cons_test_tx_ring_capacity();
    TEST_ASSERT(cap + 64u <= TXW_FILL_MAX, "filler must exceed the ring -- grow TXW_FILL_MAX");
    TEST_ASSERT(cons_test_tx_armed(), "TX ring must be armed or this test is vacuous");
    txw_fill_with_spaces();
    cons_test_tx_ring_free(cap, true);
    txw_woken_by(cap, cons_kernel_flush);
}

// ---------------------------------------------------------------------------
// cons.sys_puts_uses_shared_console_path (#76)
// ---------------------------------------------------------------------------
//
// THE #76 REGRESSION. SYS_PUTS must emit through cons_output_write -- the ONE
// console-output implementation (#57b) -- and not through a uart_putc loop of
// its own.
//
// Pre-fix, sys_puts_handler walked the user buffer byte-by-byte into the
// LOCK-FREE uart_putc: the pre-P1-F shape, left behind in this caller when
// P1-F converted cons_output_write. That cost two properties at once:
//
//   - the WRITER ROLE, so a t_putstr shredded a concurrent /dev/cons write at
//     byte granularity. Observed live in LS-CI: a login prompt emerged as
//     `patapestrssyd: mworodd:e`, which is "password: " (login, via fd 1)
//     interleaved byte-for-byte with "tapestryd: mode " (tapestryd, via
//     t_putstr). A role only some writers take excludes nobody.
//   - the DRAIN TAP, which fires from cons_emit / cons_emit_wait only, so
//     nothing written via SYS_PUTS ever reached the G-4 renderer: the native
//     diagnostic stream was invisible on the graphical console while looking
//     perfectly normal on serial.
//
// The DRAIN is what makes this deterministically testable. The role's absence
// shows up only under a race, but the tap's absence is visible from a single
// thread -- and both properties live behind the SAME call, so proving SYS_PUTS
// reaches the drain proves it took the shared path and the role comes with it.
//
// It has to run at EL0. sys_puts_handler takes a USER VA, and kproc has no
// user address space (pgtable_root == 0), so no in-kernel caller can reach it
// at all -- a unit test of the handler is not merely awkward, it is
// impossible. /hello is the vehicle: an established spawn-and-reap binary
// (sys_spawn_with_fds.zero_count_succeeds) whose entire output is one
// t_putstr, so every byte the drain sees came through SYS_PUTS.
//
// Echo capture stays OFF deliberately -- the bytes take the real ring and the
// real UART, so this exercises the production path end to end rather than the
// short-circuit, and the extra serial line is the same one the spawn test
// already prints.
//
// NON-VACUOUS: restore the uart_putc loop in sys_puts_handler and the drain
// captures nothing -- `have` is 0 and the assert below fails.
//
// The count is sampled with the NON-BLOCKING cons_test_drain_count() before
// any cons_drain_read(). cons_drain_read SLEEPS on an armed-but-empty drain,
// so reading first would turn a pre-fix run into a BOOT HANG instead of a
// failed test -- and a hang reports nothing.

void test_cons_sys_puts_uses_shared_console_path(void) {
    struct Thread *t = current_thread();
    TEST_ASSERT(t && t->proc, "current thread has Proc");

    cons_test_reset();
    TEST_EXPECT_EQ(cons_drain_open(), 0, "drain arms");

    int pid = sys_spawn_with_fds_for_proc(t->proc, "hello", 5, NULL, 0);
    int status = -1;
    int reaped = (pid > 0) ? wait_pid(&status) : -1;

    // Sample + DISARM before asserting. TEST_ASSERT returns on failure, and a
    // drain left open makes every later drain test fail with a single-open -1
    // instead of its own verdict -- one broken test reporting as three.
    u32  have = cons_test_drain_count();
    u8   dbuf[128];
    long dn = (have > 0u) ? cons_drain_read(dbuf, (long)sizeof dbuf) : 0;
    cons_drain_close();
    cons_test_reset();

    TEST_ASSERT(pid > 0, "spawned /hello");
    TEST_EXPECT_EQ(reaped, pid, "reaped /hello");
    TEST_EXPECT_EQ(status, 0, "/hello exited 0");

    // THE PROPERTY: the child's t_putstr reached the drain, so SYS_PUTS went
    // through cons_output_write (role-held, tapped) rather than uart_putc.
    TEST_ASSERT(have > 0u, "SYS_PUTS output reached the drain tap");
    TEST_ASSERT(dn > 0, "drain read returned the tapped bytes");

    // Search rather than assert at offset 0. The property is "the child's bytes
    // reached the tap", NOT "nothing else wrote to the console" -- pinning the
    // match to offset 0 would couple this test to the second, and a future cons
    // write anywhere in the spawn path would then fail it with a message
    // blaming SYS_PUTS. Finding the marker anywhere still proves the routing.
    static const u8 want[] = { 'h','e','l','l','o',' ','f','r','o','m' };
    bool found = false;
    for (long i = 0; !found && i + (long)sizeof(want) <= dn; i++) {
        u32 k = 0;
        while (k < sizeof(want) && dbuf[i + (long)k] == want[k]) k++;
        found = (k == sizeof(want));
    }
    TEST_ASSERT(found, "drain holds /hello's SYS_PUTS bytes verbatim");
}

// SYS_PUTS is the log: a program's line stays off the screen of a renderer that asks for
// that, and is on the serial line though it is silenced. The test above is the control:
// the same program's line reaches the drain when nobody asks.
void test_cons_sys_puts_is_the_log(void) {
    struct Thread *t = current_thread();
    TEST_ASSERT(t && t->proc, "current thread has Proc");
    cons_test_reset();
    int opened = cons_drain_open();
    (void)cons_set_mode_cmd("logserial 1 serialsilent 1", 26, false);
    cons_test_echo_capture(true);
    int pid = sys_spawn_with_fds_for_proc(t->proc, "hello", 5, NULL, 0);
    int status = -1;
    int reaped = (pid > 0) ? wait_pid(&status) : -1;
    u8  cap[128];
    u32 serial = cons_test_echo_captured(cap, sizeof cap);
    u32 screen = cons_test_drain_count();
    cons_test_echo_capture(false);
    cons_drain_close();
    cons_test_reset();

    TEST_EXPECT_EQ(opened, 0, "the drain opens");
    TEST_ASSERT(pid > 0 && reaped == pid && status == 0, "/hello ran");
    static const char want[] = "hello from";
    bool found = false;
    for (u32 i = 0; !found && i + sizeof want - 1u <= serial && i + sizeof want - 1u <= sizeof cap; i++) {
        u32 k = 0;
        while (k < sizeof want - 1u && cap[i + k] == (u8)want[k]) k++;
        found = k == sizeof want - 1u;
    }
    TEST_ASSERT(found, "its line is on the serial line");
    TEST_EXPECT_EQ(screen, 0u, "and not on the screen");
}

// #152: the kernel-diagnostic writer bracket. The banner path used bare
// uart_puts, which takes NO role, so a peer's cons_output_write on another CPU
// shredded "Thylacine boot OK" -- caught by the smp8 gate, which then reported a
// HEALTHY boot as a 300s timeout because it greps that exact string.
//
// WHAT THIS CAN AND CANNOT PIN. It pins that the bracket really claims and
// releases the SAME role cons_output_write takes -- the property that was
// missing. It CANNOT pin that boot_mark_complete calls it: that runs once, on
// the real boot, before any test could observe the role. The durable coverage
// for the call site is the SMP gate itself, which is what surfaced the bug and
// is the honest thing to say rather than implying this test covers it.
void test_cons_kernel_writer_bracket(void) {
    TEST_ASSERT(!cons_test_tx_role_held(), "role starts free");

    TEST_ASSERT(cons_kernel_writer_begin(), "begin claims the role");
    TEST_ASSERT(cons_test_tx_role_held(),
                "the kernel-diagnostic bracket HOLDS the role -- the whole point; "
                "bare uart_puts held nothing and could be interleaved");

    cons_kernel_writer_end();
    TEST_ASSERT(!cons_test_tx_role_held(), "end releases it");

    // Re-entrant claim after release must work: the banner is not the only
    // future caller, and a role left set would wedge every later console write.
    TEST_ASSERT(cons_kernel_writer_begin(), "the role is re-claimable");
    cons_kernel_writer_end();
    TEST_ASSERT(!cons_test_tx_role_held(), "and released again");
}

// ---------------------------------------------------------------------------
// cons.tx_unit_diag_line_atomic -- a kernel diagnostic LINE is one push unit
// ---------------------------------------------------------------------------
//
// The byte-atomic tear (thyla-pi, 2026-08-17): `proc: orphan` and a userspace
// posture line came out as `ttaappeessttrryydd` because every byte of a
// diagnostic took its own ring-lock hold. ARCH 23.5.2 "UNIT ATOMICITY" makes a
// line ONE hold and ALL-OR-NOTHING. This pins both halves deterministically on
// one CPU:
//   (a) a line lands contiguous, byte-exact (peek == the staged bytes);
//   (b) with room = len - 1 the line is dropped WHOLE: the count does not move,
//       nothing partial lands, and `dropped` grows by exactly len;
//   (c) with room = len it lands whole again (the boundary is exact).
// The ring is stalled so the bytes stay where the push put them, and the
// filler is DISCARDED, never flushed (the #85/#87 harness-blindness rule).
// Sabotage S1 (per-byte pushes in cons_diag_line_emit) -> (b) fails on the
// count, (a)/(c) still pass -- the discriminator is the boundary leg.

static u32 tud_build(struct cons_diag_line *l, u8 *buf, u32 cap) {
    cons_diag_line_init(l, buf, cap);
    cons_diag_line_puts(l, "diag-unit pid=");
    cons_diag_line_putdec(l, 4242u);
    cons_diag_line_puts(l, " addr=");
    cons_diag_line_puthex64(l, 0xdeadull);
    cons_diag_line_puts(l, " -- one unit\n");
    return l->len;
}

static bool tud_bytes_eq(const u8 *a, const u8 *b, u32 n) {
    for (u32 i = 0; i < n; i++) if (a[i] != b[i]) return false;
    return true;
}

#define TU_BUF 8192u
static u8 *fx_tu_filler(void) {
    static void *slot;
    return test_fixture(&slot, TU_BUF);
}
static u8 *fx_tu_peek(void) {
    static void *slot;
    return test_fixture(&slot, TU_BUF);
}

void test_cons_tx_unit_diag_line_atomic(void) {
    static const u8 want[] =
        "diag-unit pid=4242 addr=0x000000000000dead -- one unit\r\n";
    const u32 wl  = (u32)(sizeof(want) - 1u);
    const u32 cap = cons_test_tx_ring_capacity();
    TEST_ASSERT(cons_test_tx_armed(), "TX ring must be armed or this test is vacuous");
    TEST_ASSERT(cap <= TU_BUF, "filler must cover the ring -- grow TU_BUF");
    for (u32 i = 0; i < TU_BUF; i++) fx_tu_filler()[i] = (u8)' ';

    u8 bytes[CONS_DIAG_LINE_MAX];
    struct cons_diag_line l;
    u32 built = tud_build(&l, bytes, sizeof(bytes));
    TEST_EXPECT_EQ(built, wl, "the staged line has the expected length");
    TEST_ASSERT(tud_bytes_eq(l.buf, want, wl), "the staged line is byte-exact (ONLCR applied)");

    uart_test_tx_stall(true);
    cons_test_tx_ring_free(cap, true);

    // (a) empty ring: the line lands whole and contiguous.
    u32 d0 = cons_test_tx_dropped();
    cons_diag_line_emit(&l);
    u32  a_cnt = cons_test_tx_ring_count();
    u32  a_got = cons_test_tx_ring_peek(fx_tu_peek(), TU_BUF);
    bool a_eq  = (a_got == wl) && tud_bytes_eq(fx_tu_peek(), want, wl);
    u32  a_drop = cons_test_tx_dropped();
    cons_test_tx_ring_free(cap, true);

    // (b) room = wl - 1: dropped WHOLE. Fill with a role write that fits
    // exactly (no park), then emit.
    long b_fill   = cons_output_write(fx_tu_filler(), (long)(cap - (wl - 1u)));
    u32  b_before = cons_test_tx_ring_count();
    tud_build(&l, bytes, sizeof(bytes));
    cons_diag_line_emit(&l);
    u32  b_after = cons_test_tx_ring_count();
    u32  b_drop  = cons_test_tx_dropped();
    u32  b_got   = cons_test_tx_ring_peek(fx_tu_peek(), TU_BUF);
    bool b_only_filler = true;
    for (u32 i = 0; i < b_got; i++) if (fx_tu_peek()[i] != (u8)' ') { b_only_filler = false; break; }
    cons_test_tx_ring_free(cap, true);

    // (c) room = wl exactly: lands whole; the tail of the ring is the line.
    long c_fill = cons_output_write(fx_tu_filler(), (long)(cap - wl));
    tud_build(&l, bytes, sizeof(bytes));
    cons_diag_line_emit(&l);
    u32  c_after = cons_test_tx_ring_count();
    u32  c_got   = cons_test_tx_ring_peek(fx_tu_peek(), TU_BUF);
    bool c_tail  = (c_got == cap) && tud_bytes_eq(fx_tu_peek() + (cap - wl), want, wl);
    u32  c_drop  = cons_test_tx_dropped();
    cons_test_tx_ring_free(cap, true);
    u32 end_cnt = cons_test_tx_ring_count();
    uart_test_tx_stall(false);

    TEST_EXPECT_EQ(a_cnt, wl, "(a) the whole line is in the ring");
    TEST_ASSERT(a_eq, "(a) the line landed contiguous and byte-exact");
    TEST_EXPECT_EQ(a_drop, d0, "(a) nothing dropped");
    TEST_EXPECT_EQ((u32)b_fill, cap - (wl - 1u), "(b) filler write fit without parking");
    TEST_EXPECT_EQ(b_before, cap - (wl - 1u), "(b) room is exactly len - 1");
    TEST_EXPECT_EQ(b_after, b_before,
                   "(b) a line that does not fit moves the count by ZERO (dropped whole)");
    TEST_ASSERT(b_only_filler, "(b) nothing partial landed -- the ring holds filler only");
    TEST_EXPECT_EQ(b_drop, d0 + wl, "(b) the drop is counted in bytes, once, for the whole line");
    TEST_EXPECT_EQ((u32)c_fill, cap - wl, "(c) filler write fit");
    TEST_EXPECT_EQ(c_after, cap, "(c) room = len: the line fits exactly");
    TEST_ASSERT(c_tail, "(c) the line is the contiguous tail of the ring");
    TEST_EXPECT_EQ(c_drop, d0 + wl, "(c) no further drop");
    TEST_EXPECT_EQ(end_cnt, 0u, "filler discarded -- nothing reached the console");
}

// ---------------------------------------------------------------------------
// cons.diag_line_small_buffer -- a line stays in the buffer its caller gave
// ---------------------------------------------------------------------------
//
// Buffers of 0 to 20 bytes with a guard behind each. A text that does not fit is cut
// and still ends as a line; one with no room for a byte beside the line end is nothing.
void test_cons_diag_line_small_buffer(void) {
    const u32 cap = cons_test_tx_ring_capacity();
    TEST_ASSERT(cons_test_tx_armed(), "TX ring must be armed or this test is vacuous");
    u32 bad_guard = 0, bad_len = 0, bad_end = 0, bad_text = 0, bad_landed = 0;
    uart_test_tx_stall(true);
    for (u32 size = 0; size <= 20u; size++) {
        // 12 bytes and the line end: fits from 14 on. In the second round the text's own line end is what is cut.
        for (u32 round = 0; round < 2u; round++) {
            u8 bytes[24];
            for (u32 i = 0; i < sizeof(bytes); i++) bytes[i] = 0xa5u;
            const char *text = round == 0 ? "abcdefghijkl\n" : "abcdefghijkl\nm\n";
            const u32   full = round == 0 ? 14u : 17u;
            struct cons_diag_line l;
            cons_test_tx_ring_free(cap, true);
            cons_diag_line_init(&l, bytes, size);
            cons_diag_line_puts(&l, text);
            bool landed = cons_diag_line_emit(&l);
            u32  got    = cons_test_tx_ring_peek(fx_tu_peek(), TU_BUF);
            for (u32 i = size; i < sizeof(bytes); i++) if (bytes[i] != 0xa5u) bad_guard++;
            if (!landed) bad_landed++;
            if (got > size || got > full || (size > 2u && got < 3u)) bad_len++;
            if (size >= full + 2u && got != full) bad_len++;
            if (got != 0u && (fx_tu_peek()[got - 1u] != (u8)'\n' || fx_tu_peek()[got - 2u] != (u8)'\r')) bad_end++;
            for (u32 i = 0; i < got && i < 12u && i + 2u < got; i++)
                if (fx_tu_peek()[i] != (u8)('a' + (char)i)) bad_text++;
        }
    }
    cons_test_tx_ring_free(cap, true);
    uart_test_tx_stall(false);
    TEST_EXPECT_EQ(bad_guard, 0u, "no byte behind the buffer is written");
    TEST_EXPECT_EQ(bad_landed, 0u, "each line has room in the empty ring");
    TEST_EXPECT_EQ(bad_len, 0u, "a line is no longer than its buffer, and whole where there is room");
    TEST_EXPECT_EQ(bad_end, 0u, "a cut line still ends as a line");
    TEST_EXPECT_EQ(bad_text, 0u, "what is there is the text from its start");
}

// ---------------------------------------------------------------------------
// cons.tx_unit_echo_atomic -- the IRQ-context echo unit is all-or-nothing
// ---------------------------------------------------------------------------
//
// A cooked-mode erase echoes "\b \b" as one unit (cons_rx_input stages it,
// then emits once). Per-byte pushes let a full ring keep "\b " and drop the
// second "\b" -- the cursor visibly walks left over the prompt. The unit
// either lands whole or not at all. Capture is OFF (the real ring path);
// the TX ring is stalled; the RX ring is a different ring (unaffected).
// Sabotage S3 (per-byte pushes in cons_emit_bulk) -> the "room = 3" leg lands
// two of the three bytes.

void test_cons_tx_unit_echo_atomic(void) {
    const u32 cap = cons_test_tx_ring_capacity();
    TEST_ASSERT(cons_test_tx_armed(), "TX ring must be armed or this test is vacuous");
    for (u32 i = 0; i < TU_BUF; i++) fx_tu_filler()[i] = (u8)' ';

    cons_test_reset();
    cons_test_echo_capture(false);
    cons_test_set_termios(CONS_ICANON | CONS_ECHO);
    uart_test_tx_stall(true);
    cons_test_tx_ring_free(cap, true);

    // Positive control: room = 4 -> 'a' echoes (1), the erase unit (3) fits.
    (void)cons_output_write(fx_tu_filler(), (long)(cap - 4u));
    u32 d0 = cons_test_tx_dropped();
    (void)cons_rx_input((u8)'a', false);
    u32 p_after_a = cons_test_tx_ring_count();
    (void)cons_rx_input(0x7fu, false);
    u32 p_after_del = cons_test_tx_ring_count();
    u32 p_got = cons_test_tx_ring_peek(fx_tu_peek(), TU_BUF);
    bool p_tail = (p_got == cap) && fx_tu_peek()[cap - 4u] == (u8)'a'
                  && fx_tu_peek()[cap - 3u] == (u8)'\b' && fx_tu_peek()[cap - 2u] == (u8)' '
                  && fx_tu_peek()[cap - 1u] == (u8)'\b';
    u32 p_drop = cons_test_tx_dropped();
    cons_test_tx_ring_free(cap, true);
    cons_test_reset();                                   // line[] back to empty
    cons_test_set_termios(CONS_ICANON | CONS_ECHO);

    // The leg: room = 3 -> 'a' echoes (room 2), the 3-byte erase unit does NOT
    // fit -> dropped WHOLE.
    (void)cons_output_write(fx_tu_filler(), (long)(cap - 3u));
    (void)cons_rx_input((u8)'a', false);
    u32 n_after_a = cons_test_tx_ring_count();
    (void)cons_rx_input(0x7fu, false);
    u32 n_after_del = cons_test_tx_ring_count();
    u32 n_got = cons_test_tx_ring_peek(fx_tu_peek(), TU_BUF);
    bool n_tail = (n_got == cap - 2u) && fx_tu_peek()[cap - 3u] == (u8)'a';
    u32 n_drop = cons_test_tx_dropped();
    cons_test_tx_ring_free(cap, true);
    u32 end_cnt = cons_test_tx_ring_count();
    uart_test_tx_stall(false);
    cons_test_reset();

    TEST_EXPECT_EQ(p_after_a, cap - 3u, "control: 'a' echoed (room 4 -> 3)");
    TEST_EXPECT_EQ(p_after_del, cap, "control: the 3-byte erase unit landed whole");
    TEST_ASSERT(p_tail, "control: the ring tail is a \\b \\b");
    TEST_EXPECT_EQ(p_drop, d0, "control: nothing dropped");
    TEST_EXPECT_EQ(n_after_a, cap - 2u, "leg: 'a' echoed (room 3 -> 2)");
    TEST_EXPECT_EQ(n_after_del, cap - 2u,
                   "leg: the erase unit that does not fit moves the count by ZERO");
    TEST_ASSERT(n_tail, "leg: nothing partial landed after the 'a'");
    TEST_EXPECT_EQ(n_drop, d0 + 3u, "leg: the whole unit is counted dropped (3 bytes)");
    TEST_EXPECT_EQ(end_cnt, 0u, "filler discarded");
}

// ---------------------------------------------------------------------------
// cons.tx_unit_smp_no_tear -- two producers on two CPUs never tear a unit
// ---------------------------------------------------------------------------
//
// The system-level witness for the byte-atomic tear: a kernel-diagnostic
// emitter and a role writer (SYS_PUTS's path) hammer the ring from two
// kthreads with 64-byte units, the UART stalled so nothing drains; afterwards
// the ring is read back and parsed as 64-byte frames -- every frame must be
// entirely one producer's unit with a valid sequence number, and each
// producer's sequence must ascend. Under per-byte pushes the frames mix within
// a few units. The overlap witness (each side samples the other's in-emit flag
// before each unit) says whether the interleave was actually exercised this
// boot; it needs a second CPU (one CPU cannot interleave two pushers), so it
// FAILS on one when the launcher declared thylacine.smp and skips otherwise.
// Sabotage S1/S2 (per-byte pushes on either side) -> torn frames whenever the
// emits overlapped.

#define TUS_UNITS   60u
#define TUS_UNIT    64u

static volatile u32  g_tus_a_done, g_tus_b_done;
static volatile bool g_tus_a_busy, g_tus_b_busy;
static volatile u32  g_tus_overlap;
static volatile bool g_tus_a_exited, g_tus_b_exited;

static void tus_fill_unit(u8 *u, u8 tag, u32 seq, u8 pad) {
    u[0] = tag;
    u[1] = (u8)('0' + (seq / 1000u) % 10u);
    u[2] = (u8)('0' + (seq / 100u) % 10u);
    u[3] = (u8)('0' + (seq / 10u) % 10u);
    u[4] = (u8)('0' + seq % 10u);
    for (u32 i = 5; i < TUS_UNIT - 2u; i++) u[i] = pad;
    u[TUS_UNIT - 2u] = (u8)'\r';
    u[TUS_UNIT - 1u] = (u8)'\n';
}

static void tus_diag_thread(void) {
    for (u32 s = 0; s < TUS_UNITS; s++) {
        u8 bytes[CONS_DIAG_LINE_MAX];
        struct cons_diag_line l;
        cons_diag_line_init(&l, bytes, sizeof(bytes));
        char seq[5] = { (char)('0' + (s / 1000u) % 10u), (char)('0' + (s / 100u) % 10u),
                        (char)('0' + (s / 10u) % 10u),   (char)('0' + s % 10u), 0 };
        cons_diag_line_puts(&l, "D");
        cons_diag_line_puts(&l, seq);
        for (u32 i = 5; i < TUS_UNIT - 2u; i++) cons_diag_line_puts(&l, "d");
        cons_diag_line_puts(&l, "\n");             // -> "\r\n": 64 on the wire
        if (g_tus_b_busy) g_tus_overlap++;
        g_tus_a_busy = true;
        cons_diag_line_emit(&l);
        g_tus_a_busy = false;
        g_tus_a_done++;
    }
    test_kthread_park_terminal(&g_tus_a_exited);
}

static void tus_writer_thread(void) {
    for (u32 s = 0; s < TUS_UNITS; s++) {
        u8 u[TUS_UNIT];
        tus_fill_unit(u, (u8)'W', s, (u8)'w');
        // The input is 63 bytes ending in a bare NL; ONLCR (set for the test)
        // makes it 64 on the wire, the same frame as the diag line.
        u[TUS_UNIT - 2u] = (u8)'\n';
        if (g_tus_a_busy) g_tus_overlap++;
        g_tus_b_busy = true;
        (void)cons_output_write(u, (long)(TUS_UNIT - 1u));
        g_tus_b_busy = false;
        g_tus_b_done++;
    }
    test_kthread_park_terminal(&g_tus_b_exited);
}

void test_cons_tx_unit_smp_no_tear(void) {
    const u32 cap = cons_test_tx_ring_capacity();
    TEST_ASSERT(cons_test_tx_armed(), "TX ring must be armed or this test is vacuous");
    TEST_ASSERT(2u * TUS_UNITS * TUS_UNIT < cap, "the two producers must fit the ring together");
    unsigned cpus = smp_cpu_count();
    if (!test_requires(cpus >= 2, "thylacine.smp", 0, true, "one CPU is online"))
        return;

    g_tus_a_done = g_tus_b_done = 0;
    g_tus_a_busy = g_tus_b_busy = false;
    g_tus_overlap = 0;
    g_tus_a_exited = g_tus_b_exited = false;

    cons_test_reset();
    cons_test_echo_capture(false);
    cons_test_set_termios(CONS_ONLCR);
    uart_test_tx_stall(true);
    cons_test_tx_ring_free(cap, true);
    u32 d0 = cons_test_tx_dropped();

    struct Thread *ta = test_kthread_create(tus_diag_thread);
    struct Thread *tb = test_kthread_create(tus_writer_thread);
    if (ta) ready(ta);
    if (tb) ready(tb);
    // Wake the secondaries so they steal (the work-stealing smoke's method).
    for (unsigned i = 1; i < cpus; i++) (void)gic_send_ipi(i, IPI_RESCHED);
    TEST_YIELD_UNTIL_SOFT(g_tus_a_done >= TUS_UNITS && g_tus_b_done >= TUS_UNITS);
    u32 a_done = g_tus_a_done, b_done = g_tus_b_done, overlap = g_tus_overlap;

    u32 cnt  = cons_test_tx_ring_count();
    u32 got  = cons_test_tx_ring_peek(fx_tu_peek(), TU_BUF);
    u32 drop = cons_test_tx_dropped();
    cons_test_tx_ring_free(cap, true);
    u32 end_cnt = cons_test_tx_ring_count();
    uart_test_tx_stall(false);
    cons_test_reset();

    // Parse (touching nothing global), join, THEN assert.
    u32 frames = got / TUS_UNIT;
    u32 next_a = 0, next_b = 0, torn = 0;
    for (u32 f = 0; f < frames; f++) {
        const u8 *u = fx_tu_peek() + f * TUS_UNIT;
        u8 want[TUS_UNIT];
        bool ok = false;
        if (u[0] == (u8)'D') {
            tus_fill_unit(want, (u8)'D', next_a, (u8)'d');
            ok = tud_bytes_eq(u, want, TUS_UNIT);
            if (ok) next_a++;
        } else if (u[0] == (u8)'W') {
            tus_fill_unit(want, (u8)'W', next_b, (u8)'w');
            ok = tud_bytes_eq(u, want, TUS_UNIT);
            if (ok) next_b++;
        }
        if (!ok) torn++;
    }

    bool joined = true;
    if (ta && !test_kthread_join_free(ta, &g_tus_a_exited)) joined = false;
    if (tb && !test_kthread_join_free(tb, &g_tus_b_exited)) joined = false;
    cons_settle_mgr();
    if (!joined) return;

    TEST_ASSERT(ta != NULL && tb != NULL, "thread_create");
    TEST_EXPECT_EQ(a_done, TUS_UNITS, "the diag producer finished");
    TEST_EXPECT_EQ(b_done, TUS_UNITS, "the writer producer finished");
    TEST_EXPECT_EQ(drop, d0, "nothing dropped (the ring had room for both)");
    TEST_EXPECT_EQ(cnt, 2u * TUS_UNITS * TUS_UNIT, "every unit is in the ring");
    TEST_EXPECT_EQ(got % TUS_UNIT, 0u, "the ring holds whole frames");
    TEST_EXPECT_EQ(torn, 0u, "no frame is torn -- every 64-byte frame is one producer's unit");
    TEST_EXPECT_EQ(next_a, TUS_UNITS, "every diag unit present, in order");
    TEST_EXPECT_EQ(next_b, TUS_UNITS, "every writer unit present, in order");
    TEST_EXPECT_EQ(end_cnt, 0u, "filler discarded");
    if (overlap == 0u)
        uart_puts(" (note: no emit overlap observed -- the interleave was not exercised this boot) ");
}

// ---------------------------------------------------------------------------
// The extinction winner's ring claim (cons_tx_claim_for_dump; the second of the
// three EXTINCTION-line tearing sources). Same interface split, same test shape
// as the console word (test_extinction.c): the CORE runs on a caller-supplied
// lock, and nothing here touches the live ring lock's holder state -- a test
// that claimed the live ring would silence the console for every test after it.
//
//   cons.ring_claim_core_returns_holding
//     a free lock is claimed, and the claimant HOLDS it (a second taker fails):
//     the "return holding" half of the contract, which is what keeps a peer's
//     next push out of the banner. A core that reported success without
//     acquiring passes a bare "returned true" check and tears exactly as before.
//   cons.ring_claim_core_bounded_when_held
//     a HELD lock is not claimed, and the miss returns within its bound -- the
//     never-park half. An unbounded spin here hangs the suite (loud, not silent).
//   cons.ring_unclaimed_on_clean_boot
//     the live ring has NOT been claimed by the time the suite runs; a claim
//     would be a dead console for the rest of the boot (the fail-open the
//     mechanism exists to close, arriving from the other side).
//
// What these do NOT cover, stated so the gap is not mistaken for coverage: the
// property that matters is a RACE (a peer's push landing between the banner's
// bytes), and these are sequential. They pin the bookkeeping -- held means held,
// missed means returned. The concurrent regression needs the same multi-CPU
// fault-injection arm with a FORCED interleaving that the console-word claim
// still owes; without forcing, the pre-fix build tears only sometimes, and a
// discriminator that fails only sometimes is not a regression test.

void test_cons_ring_claim_core_returns_holding(void) {
    spin_lock_t l = SPIN_LOCK_INIT;

    bool got = cons_tx_claim_core(&l);
    TEST_ASSERT(got, "a free lock must be claimed");
    // Counted trylock on the raw-held lock: the word protocol is shared, so this
    // is a fair second taker -- and it must lose, or "held" was a lie.
    bool second = spin_trylock(&l);
    if (second) spin_unlock(&l);
    TEST_ASSERT(!second, "returns HOLDING: a second taker must fail while the claim is held");
    // Raw release to match the raw acquire (a counted unlock would underflow this
    // thread's preempt count -- the claim never touched it, by design).
    spin_unlock_raw(&l);

    // The state belongs to the LOCK, not to a latch in the core: released, it is
    // claimable again -- and by a counted taker too, so the two protocols agree.
    bool again = spin_trylock(&l);
    TEST_ASSERT(again, "a released lock must be takeable again by a counted taker");
    spin_unlock(&l);
}

void test_cons_ring_claim_core_bounded_when_held(void) {
    spin_lock_t l = SPIN_LOCK_INIT;
    spin_lock(&l);                       // this thread is the peer that "holds it past the bound"

    u64 t0 = timer_now_ns();
    bool got = cons_tx_claim_core(&l);
    u64 dt = timer_now_ns() - t0;
    spin_unlock(&l);

    TEST_ASSERT(!got, "a held lock must NOT be claimed -- the miss is the caller's cue to emit unserialized");
    // The bound is 20 ms wall clock with an iteration backstop; this is the
    // generous ceiling that says "it returned because of the bound", not "it
    // returned because the host was fast". Returning at all is the load-bearing
    // half: an unbounded spin here never reaches this line.
    TEST_ASSERT(dt < TEST_YIELD_BUDGET_NS, "the miss must return within its bound");
}

void test_cons_ring_unclaimed_on_clean_boot(void) {
    // If this fires, the console TX ring lock is held forever by an extinction
    // that did not happen: every later push and drain spins IRQ-masked, and the
    // suite output you are reading stops here.
    TEST_ASSERT(!cons_tx_claimed_for_dump(),
        "the live ring must be unclaimed on a healthy boot; a claim here is a dead console");
    // Liveness of the live lock itself: a peek takes g_cons_tx.lock and returns.
    // (A held-forever lock would hang this call -- loud, and correctly so.)
    u8 scratch[4];
    (void)cons_test_tx_ring_peek(scratch, 0u);
}

// =============================================================================
// IM-1: the trusted EPISODE (IMPERIUM-DESIGN.md 11.3; I-27 ENFORCED on serial).
// =============================================================================
//
// Every test here drives the PRODUCTION SAK arm (cons_test_sak_dispatch ==
// console_mgr's `proc_console_sak -> cons_episode_begin`) and the production
// op core (proc_console_episode == the SYS_CONSOLE_EPISODE handler minus the
// caller resolve), against synthetic Procs in the A-4c-2 shape. The test
// thread's own Proc is kproc: NOT console-attached, so it is the frozen
// world; where a test needs the ATTACHED authority to act, kproc is marked
// attached for exactly that window (the backstop reports a leak of it).
//
// Cleanup runs on EVERY path (the #89 err-string discipline): the fixture is
// torn down before the verdict is asserted, so a red assert never strands a
// parked kthread, an open episode, or a dangling console pointer for the
// tests after it.

struct ep_fixture {
    struct Proc *trusted;
    struct Proc *owner;
};

static void ep_teardown(struct ep_fixture *f);

// Set only by the fixture's own test: fail once everything below has run,
// the most a failed setup can leave behind.
static bool ep_setup_fail_late;

// The post-SAK steady state, minus the SAK: a live trusted authority
// (attached only through the SAK itself), optionally a live attached owner
// (the session shell), optionally ARMED through the production op core.
// A failure tears down what it built: every caller asserts on the result, and
// the assert returns, so nothing after it would.
static bool ep_setup(struct ep_fixture *f, bool with_owner, bool armed) {
    cons_test_reset();
    f->trusted = proc_alloc();
    f->owner   = with_owner ? proc_alloc() : NULL;
    if (!f->trusted || (with_owner && !f->owner) || !f->trusted->notes) goto fail;
    f->trusted->state = PROC_STATE_ALIVE;
    proc_set_console_trusted(f->trusted);
    if (f->owner) {
        f->owner->state = PROC_STATE_ALIVE;
        proc_mark_console_attached(f->owner);
        proc_set_console_owner(f->owner);
    }
    if (armed && proc_console_episode(f->trusted, SYS_CONSOLE_EPISODE_ARM) != 0) goto fail;
    if (ep_setup_fail_late) goto fail;
    return true;
fail:
    ep_teardown(f);
    return false;
}

// Order matters: clearing the trusted authority abandons an open episode AND
// may hand the Ctrl-C target back to the owner (a live synthetic Proc), so
// the owner's relinquish -- which drops the owner pointer, its attach AND the
// saved pre-SAK slot -- runs AFTER it. Nothing may dangle into proc_free.
static void ep_teardown(struct ep_fixture *f) {
    proc_set_console_trusted(NULL);
    if (f->owner) proc_console_relinquish(f->owner);
    proc_set_console_owner(NULL);
    cons_test_reset();
    if (f->owner) {
        f->owner->state = PROC_STATE_ZOMBIE;
        proc_free(f->owner);
        f->owner = NULL;
    }
    if (f->trusted) {
        f->trusted->state = PROC_STATE_ZOMBIE;
        proc_free(f->trusted);
        f->trusted = NULL;
    }
}

// The ARM gate: unarmed, a SAK is the A-4c-2 handoff exactly as before -- no
// episode, no note, no termios change. This is the property that lets IM-1
// land before its consumer (IM-3) without freezing a console nobody can end.
void test_cons_episode_requires_arm(void) {
    struct ep_fixture f;
    TEST_ASSERT(ep_setup(&f, true, false), "fixture (unarmed, owner)");
    u32 before = cons_test_termios();
    cons_test_sak_dispatch();
    const char *err = NULL;
    if (cons_episode_active())                        err = "unarmed: a SAK opens no episode";
    else if (!proc_is_console_attached(f.trusted))    err = "unarmed: the A-4c-2 handoff still ran (trusted attached)";
    else if (proc_is_console_attached(f.owner))       err = "unarmed: the owner's attach is revoked";
    else if (proc_test_console_owner() != NULL)       err = "unarmed: the owner is cleared";
    else if (f.trusted->notes->count != 0u)           err = "unarmed: no `sak` note";
    else if (cons_test_termios() != before)           err = "unarmed: termios untouched";
    else if (proc_test_console_owner_pre_sak() != f.owner)
                                                      err = "the unseated owner is remembered for a later episode's END";
    ep_teardown(&f);
    TEST_ASSERT(err == NULL, err ? err : "requires arm");
}

// Armed: the SAK opens the episode -- RAW forced (ICANON/ECHO/ISIG/ICRNL off,
// ONLCR kept), the `sak` note posted to the trusted Proc, the owner unseated
// and saved. And the POST gate: userspace cannot fake the note.
// The trusted Proc reads its notes from a descriptor, and a thread of it runs.
void test_cons_episode_begins_on_sak(void) {
    struct ep_fixture f;
    TEST_ASSERT(ep_setup(&f, true, true), "fixture (armed, owner)");
    static struct Thread runs;                 // BSS-zeroed
    runs.magic = THREAD_MAGIC;
    runs.proc  = f.trusted;
    runs.state = THREAD_RUNNING;
    f.trusted->threads = &runs;
    notes_mark_self_managing(f.trusted);
    cons_test_set_termios(CONS_TERMIOS_ALL);   // all five on: each forced-off flag observable, ONLCR's survival too
    (void)sched_kick_watch_for_test(&runs);
    cons_test_sak_dispatch();
    const u32 kicks = sched_kick_watch_for_test(NULL);
    f.trusted->threads = NULL;
    const char *err = NULL;
    u32 tio = cons_test_termios();
    if (!cons_episode_active())                                          err = "armed: the SAK opened an episode";
    else if ((tio & (CONS_ICANON | CONS_ECHO | CONS_ISIG | CONS_ICRNL)) != 0u)
                                                                         err = "BEGIN forced RAW (ICANON/ECHO/ISIG/ICRNL off)";
    else if ((tio & CONS_ONLCR) == 0u)                                   err = "BEGIN keeps ONLCR (output translation is not input trust)";
    else if (f.trusted->notes->count != 1u)                              err = "exactly one `sak` note posted to the trusted Proc";
    else if (kicks != 1u)                                                err = "a thread of the trusted Proc that runs is kicked";
    else if (proc_test_console_owner_pre_sak() != f.owner)               err = "the unseated owner saved for END";
    else if (proc_test_console_owner() != NULL)                          err = "the owner is NULL during the episode";
    if (!err) {
        struct Note got;
        spin_lock(&f.trusted->notes->lock);
        int popped = notes_dequeue_locked(f.trusted, NULL, &got);
        spin_unlock(&f.trusted->notes->lock);
        if (popped != 1)                          err = "dequeued the posted note";
        else if (!name_eq(got.name, NOTE_NAME_SAK)) err = "the note is `sak`";
    }
    if (!err) {
        if (notes_post(f.trusted, NOTE_NAME_SAK, 0u, NULL, false) != -(int)T_E_INVAL) err = "a userspace `sak` post is refused";
        else if (f.trusted->notes->count != 0u)                          err = "...and queues nothing";
        else if (notes_post(f.trusted, NOTE_NAME_SAK, 0u, NULL, true) != 0) err = "the kernel-synthetic post is accepted";
    }
    ep_teardown(&f);
    TEST_ASSERT(err == NULL, err ? err : "begins on SAK");
}

// BEGIN discards EVERY pending input byte: the cooked partial line AND the
// ring's committed line. Post-BEGIN input lands raw (no line assembly).
void test_cons_episode_discards_pending_input(void) {
    struct ep_fixture f;
    TEST_ASSERT(ep_setup(&f, false, true), "fixture (armed)");
    cons_test_set_termios(CONS_ICANON);        // cooked, ECHO off: nothing reaches the wire
    const char *line = "xy\n";
    for (int i = 0; line[i]; i++) cons_rx_input((u8)line[i], false);
    cons_rx_input((u8)'a', false);
    cons_rx_input((u8)'b', false);
    const char *err = NULL;
    if (cons_test_rx_count() != 3u)      err = "a committed line is in the ring pre-SAK";
    else if (cons_test_line_len() != 2u) err = "a partial line is assembling pre-SAK";
    if (!err) {
        cons_test_sak_dispatch();
        if (!cons_episode_active())          err = "episode open";
        else if (cons_test_rx_count() != 0u) err = "BEGIN discarded the ring (the committed line)";
        else if (cons_test_line_len() != 0u) err = "BEGIN discarded the partial line";
    }
    if (!err) {
        cons_rx_input((u8)'k', false);
        if (cons_test_rx_count() != 1u)      err = "a post-BEGIN byte lands raw (no Enter needed)";
        else if (cons_test_line_len() != 0u) err = "...and not in the line buffer";
    }
    ep_teardown(&f);
    TEST_ASSERT(err == NULL, err ? err : "discards pending input");
}

// Vote 73: serial bytes the ring had no room for before the SAK wait in the
// side queue; BEGIN discards them with the ring, so the trusted reader's first
// byte is still a post-SAK byte.
void test_cons_rx_side_discarded_at_begin(void) {
    struct ep_fixture f;
    TEST_ASSERT(ep_setup(&f, false, true), "fixture (armed)");
    cons_test_set_termios(CONS_ISIG);          // raw: a full ring refuses the next byte
    while (cons_rx_input((u8)0xAAu, false)) { }
    cons_rx_receive((u8)'k', false);
    const char *err = NULL;
    if (cons_test_side_count() != 1u)          err = "a pre-SAK byte waits in the side queue";
    if (!err) {
        cons_test_sak_dispatch();
        if (!cons_episode_active())            err = "episode open";
        else if (cons_test_side_count() != 0u) err = "BEGIN discarded the side queue";
        else if (cons_test_rx_count() != 0u)   err = "BEGIN discarded the ring";
    }
    if (!err) {
        cons_rx_receive((u8)'z', false);
        if (cons_test_rx_count() != 1u)        err = "a post-BEGIN byte goes straight to the ring";
        else if (cons_test_side_count() != 0u) err = "...not to the queue";
    }
    ep_teardown(&f);
    TEST_ASSERT(err == NULL, err ? err : "the side queue is pre-SAK input");
}

// The reader FREEZE, end to end on a real parked reader. A non-attached
// kthread parks on data holding the slot; BEGIN makes it VACATE (slot free,
// parked on the episode list); a key byte lands and it does NOT take it; the
// attached authority drains it; END unfreezes it, it re-takes the slot and
// drains the next byte. The lost-wakeup shape of cons.blocking_read_wakeup,
// twice over (the vacate wake and the END wake).
static volatile int  g_epr_ran;
static volatile long g_epr_ret;
static volatile int  g_epr_byte;
static volatile bool g_epr_exited;

static void epr_reader_entry(void) {
    g_epr_ran = 1;
    u8 buf[4];
    long got = devcons.read(NULL, buf, (long)sizeof(buf), 0);
    g_epr_ret  = got;
    g_epr_byte = (got > 0) ? (int)buf[0] : -1;
    g_epr_ran  = 2;
    test_kthread_park_terminal(&g_epr_exited);
}

void test_cons_episode_freezes_nonattached_reader(void) {
    struct ep_fixture f;
    TEST_ASSERT(ep_setup(&f, false, true), "fixture (armed)");
    TEST_YIELD_UNTIL(sched_runnable_count() == 0u);
    g_epr_ran = 0; g_epr_ret = -1; g_epr_byte = -1; g_epr_exited = false;

    const char *err = NULL;
    struct Thread *reader = test_kthread_create(epr_reader_entry);
    if (!reader) err = "thread_create(reader)";
    if (!err) {
        ready(reader);
        { int spins = 0;
          while ((g_epr_ran < 1 || reader->state != THREAD_SLEEPING) && spins++ < 100000)
              sched(); }
        if (g_epr_ran != 1 || reader->state != THREAD_SLEEPING) err = "reader parked in devcons_read";
        else if (!cons_test_reader_busy())                       err = "the parked reader holds the slot pre-SAK";
    }
    if (!err) {
        cons_test_sak_dispatch();
        if (!cons_episode_active()) err = "episode open";
    }
    if (!err) {
        TEST_YIELD_UNTIL_SOFT(cons_test_episode_parked() == 1u && !cons_test_reader_busy());
        if (cons_test_episode_parked() != 1u) err = "BEGIN made the non-attached reader VACATE onto the episode list";
        else if (cons_test_reader_busy())     err = "the vacated slot is FREE";
    }
    if (!err) {
        cons_rx_input((u8)'k', false);            // the first key byte
        { int spins = 0; while (spins++ < 2000) sched(); }   // every chance for a wrong reader to wake
        if (g_epr_ran != 1)                  err = "the frozen reader did not take the key byte";
        else if (cons_test_rx_count() != 1u) err = "the key byte waits for the authority";
    }
    if (!err) {
        proc_mark_console_attached(kproc());      // the authority's window
        u8 buf[4];
        long got = devcons.read(NULL, buf, (long)sizeof(buf), 0);
        proc_revoke_console_attached(kproc());
        if (got != 1L || buf[0] != (u8)'k') err = "the attached reader drained the key byte";
        else if (cons_test_reader_busy())    err = "the attached reader released the slot";
    }
    if (!err && proc_console_episode(f.trusted, SYS_CONSOLE_EPISODE_END) != 0) err = "END accepted";
    if (!err) {
        TEST_YIELD_UNTIL_SOFT(cons_test_episode_parked() == 0u && cons_test_reader_busy());
        if (cons_test_episode_parked() != 0u) err = "END unparked the reader";
        else if (!cons_test_reader_busy())    err = "the unfrozen reader re-took the slot";
    }
    if (!err) {
        cons_rx_input((u8)'q', false);
        { int spins = 0; while (g_epr_ran < 2 && spins++ < 100000) sched(); }
        if (g_epr_ran != 2)                     err = "the unfrozen reader returned";
        else if (g_epr_ret != 1L)               err = "it returned exactly 1 byte";
        else if ((long)g_epr_byte != (long)'q') err = "and that byte is the post-END 'q'";
    }

    // Release + reap on every path: close whatever is open (unparks the
    // episode list), a byte unblocks a reader still parked on data, then join.
    (void)cons_episode_end();
    if (reader && g_epr_ran < 2) cons_rx_input((u8)'z', false);
    if (reader && !test_kthread_join_free(reader, &g_epr_exited)) return;
    ep_teardown(&f);
    TEST_ASSERT(err == NULL, err ? err : "reader freeze dance");
    TEST_YIELD_UNTIL(sched_runnable_count() == 0u);
}

// The writer FREEZE. A non-attached kthread's write parks on the episode list
// BEFORE the TX role and emits NOTHING (echo capture is the sink); the
// attached authority writes through; END releases the writer and its byte
// lands. Owned state (the capture, a parked kthread): SOFT waits, release on
// every path.
static volatile int  g_epw_ran;
static volatile long g_epw_ret;
static volatile bool g_epw_exited;

static void epw_writer_entry(void) {
    g_epw_ran = 1;
    g_epw_ret = devcons.write(NULL, "\n", 1, 0);
    g_epw_ran = 2;
    test_kthread_park_terminal(&g_epw_exited);
}

void test_cons_episode_freezes_nonattached_writer(void) {
    struct ep_fixture f;
    TEST_ASSERT(ep_setup(&f, false, true), "fixture (armed)");
    TEST_YIELD_UNTIL(sched_runnable_count() == 0u);
    g_epw_ran = 0; g_epw_ret = -1; g_epw_exited = false;

    const char *err = NULL;
    cons_test_sak_dispatch();
    if (!cons_episode_active()) err = "episode open";
    cons_test_echo_capture(true);
    struct Thread *w = NULL;
    if (!err) {
        w = test_kthread_create(epw_writer_entry);
        if (!w) err = "thread_create(writer)";
    }
    if (!err) {
        ready(w);
        TEST_YIELD_UNTIL_SOFT(cons_test_episode_parked() == 1u);
        u8 cap[8];
        if (cons_test_episode_parked() != 1u)              err = "the non-attached writer parked on the episode list";
        else if (g_epw_ran != 1)                           err = "the writer is inside its write";
        else if (cons_test_echo_captured(cap, sizeof cap) != 0u) err = "the frozen writer emitted NOTHING";
        else if (cons_test_tx_role_held())                 err = "a frozen writer holds no TX role";
    }
    if (!err) {
        proc_mark_console_attached(kproc());
        long got = devcons.write(NULL, "\n", 1, 0);
        proc_revoke_console_attached(kproc());
        u8 cap[8];
        if (got != 1L)                                          err = "the attached writer's write completed";
        else if (cons_test_echo_captured(cap, sizeof cap) != 1u) err = "the attached writer's byte reached the sink";
    }
    if (!err && proc_console_episode(f.trusted, SYS_CONSOLE_EPISODE_END) != 0) err = "END accepted";
    if (!err) {
        TEST_YIELD_UNTIL_SOFT(g_epw_ran == 2);
        u8 cap[8];
        if (g_epw_ran != 2)                                     err = "the unfrozen writer completed";
        else if (g_epw_ret != 1L)                               err = "its write returned 1";
        else if (cons_test_echo_captured(cap, sizeof cap) != 2u) err = "its byte reached the sink after END";
    }
    (void)cons_episode_end();
    if (w && !test_kthread_join_free(w, &g_epw_exited)) return;
    cons_test_echo_capture(false);
    ep_teardown(&f);
    TEST_ASSERT(err == NULL, err ? err : "writer freeze dance");
    TEST_YIELD_UNTIL(sched_runnable_count() == 0u);
}

// =============================================================================
// Vote 235: a log line does not wait for the episode, it is KEPT and written after
// the END -- in order, before anything a frozen writer says, and never in parts.
// =============================================================================
//
// The lines are written by a kthread: a log line that wrongly waited would park the
// test itself. The capture is the serial line; the test's lines hold no CR, and the
// default modes add none.

#define EPL_TEXT_MAX 9216u
static u8 *epl_text(void) {
    static void *slot;
    return test_fixture(&slot, EPL_TEXT_MAX);
}
static u8            g_epl_seen[1024];
static long          g_epl_len[3];
static volatile long g_epl_ret[3];
static volatile int  g_epl_done;
static volatile bool g_epl_exited;

// Up to three lines, one behind the other in epl_text().
static void epl_writer_entry(void) {
    const u8 *from = epl_text();
    for (int i = 0; i < 3 && g_epl_len[i] > 0; i++) {
        g_epl_ret[i] = cons_log_write(from, g_epl_len[i]);
        from += g_epl_len[i];
        g_epl_done = i + 1;
    }
    test_kthread_park_terminal(&g_epl_exited);
}

static struct Thread *epl_start(long a, long b, long c) {
    g_epl_len[0] = a; g_epl_len[1] = b; g_epl_len[2] = c;
    g_epl_ret[0] = g_epl_ret[1] = g_epl_ret[2] = -1;
    g_epl_done = 0;
    g_epl_exited = false;
    struct Thread *w = test_kthread_create(epl_writer_entry);
    if (w) ready(w);
    return w;
}

// A text whose bytes tell where they stand, a line end every `line`.
static void epl_fill(u32 n, u32 line) {
    for (u32 i = 0; i < n && i < EPL_TEXT_MAX; i++)
        epl_text()[i] = (i % line == line - 1u) ? (u8)'\n' : (u8)('a' + (i / 7u + i) % 26u);
}

// The capture holds exactly the first `n` bytes of the text, behind `skip` others.
static bool epl_seen(u32 skip, u32 n) {
    if (cons_test_echo_captured(g_epl_seen, sizeof g_epl_seen) != skip + n) return false;
    for (u32 i = 0; i < n; i++)
        if (g_epl_seen[skip + i] != epl_text()[i]) return false;
    return true;
}

static void epl_open_once(void) {
    cons_test_set_window_hook(NULL);
    cons_test_sak_dispatch();
}

// One more line, from a thread of its own: a line that wrongly waits would otherwise park
// the thread that runs the tests.
static const char   *g_epl_more;
static volatile long g_epl_more_ret;
static volatile bool g_epl_more_exited;

static void epl_more_entry(void) {
    long n = 0;
    while (g_epl_more[n] != '\0') n++;
    g_epl_more_ret = cons_log_write(g_epl_more, n);
    test_kthread_park_terminal(&g_epl_more_exited);
}

static struct Thread *epl_more(const char *line) {
    g_epl_more = line;
    g_epl_more_ret = -1;
    g_epl_more_exited = false;
    struct Thread *t = test_kthread_create(epl_more_entry);
    if (t) ready(t);
    return t;
}

// The episode is over. Behind a failure nothing stays kept and every waiter asks once more,
// so a lost wake is this test's red and leaves no thread for the next one.
static void epl_let_go(const char *err) {
    cons_test_set_window_hook(NULL);
    cons_test_held_hold(false);
    (void)cons_episode_end();
    if (err) {
        cons_test_reset();
        cons_test_episode_wake_all();
    }
}

void test_cons_episode_keeps_log_lines(void) {
    struct ep_fixture f;
    TEST_ASSERT(ep_setup(&f, false, true), "fixture (armed)");
    TEST_YIELD_UNTIL(sched_runnable_count() == 0u);
    epl_fill(20u, 10u);
    g_epw_ran = 0; g_epw_ret = -1; g_epw_exited = false;

    const char *err = NULL;
    struct Thread *behind = NULL, *more = NULL;
    cons_test_sak_dispatch();
    if (!cons_episode_active()) err = "episode open";
    cons_test_echo_capture(true);
    cons_test_held_hold(true);
    struct Thread *w = epl_start(10, 10, 0);
    if (!w) err = "thread_create(writer)";
    if (!err) {
        TEST_YIELD_UNTIL_SOFT(g_epl_done == 2);
        if (g_epl_done != 2)                          err = "a log line does not wait for the END";
        else if (g_epl_ret[0] != 10 || g_epl_ret[1] != 10) err = "it is taken whole";
        else if (cons_test_held() != 20u)             err = "both lines are kept";
        else if (cons_test_episode_parked() != 0u)    err = "nobody is parked";
        else if (!epl_seen(0u, 0u))                   err = "nothing is written while the panel is open";
    }
    if (!err) {
        proc_mark_console_attached(kproc());
        long got = devcons.write(NULL, "\n", 1, 0);
        proc_revoke_console_attached(kproc());
        if (got != 1L || !epl_seen(1u, 0u)) err = "the attached Proc writes, and only what it says";
    }
    if (!err) {
        behind = test_kthread_create(epw_writer_entry);
        if (!behind) err = "thread_create(behind)";
    }
    if (!err) {
        ready(behind);
        TEST_YIELD_UNTIL_SOFT(cons_test_episode_parked() == 1u);
        if (cons_test_episode_parked() != 1u) err = "a write through a descriptor waits as before";
    }
    if (!err && proc_console_episode(f.trusted, SYS_CONSOLE_EPISODE_END) != 0) err = "END accepted";
    if (!err) {
        // Woken by the END, it finds the kept lines and waits on.
        TEST_YIELD_UNTIL_SOFT(sched_runnable_count() == 0u);
        if (g_epw_ran != 1 || cons_test_episode_parked() != 1u) err = "a frozen writer waits for the kept lines too";
        else if (!epl_seen(1u, 0u))                             err = "and says nothing before them";
    }
    if (!err) {
        // The panel is closed and the lines are not out yet: who comes now waits for them,
        // a log line too, or a stream of lines would keep the writers behind them for ever.
        more = epl_more("!\n");
        if (!more) err = "thread_create(more)";
    }
    if (!err) {
        TEST_YIELD_UNTIL_SOFT(cons_test_episode_parked() == 2u);
        if (cons_test_episode_parked() != 2u || cons_test_held() != 20u) err = "a line that comes then waits for them";
        else if (!epl_seen(1u, 0u))                                      err = "and does not overtake them";
    }
    cons_test_held_hold(false);
    if (!err) {
        TEST_YIELD_UNTIL_SOFT(g_epw_ran == 2 && g_epl_more_ret != -1L);
        u32 all = cons_test_echo_captured(g_epl_seen, sizeof g_epl_seen);
        const u8 *last = &g_epl_seen[21];             // the two that waited, in either order
        if (g_epw_ran != 2 || g_epw_ret != 1L)        err = "the writer behind them comes through";
        else if (g_epl_more_ret != 2L)                err = "and so does the line";
        else if (cons_test_held() != 0u)              err = "nothing is kept any more";
        else if (all != 24u)                          err = "every byte is written once";
        else if (last[2] != (u8)'\n' || !((last[0] == (u8)'!' && last[1] == (u8)'\n') ||
                                          (last[0] == (u8)'\n' && last[1] == (u8)'!')))
                                                      err = "who waited comes after them, uncut";
        else for (u32 i = 0; i < 20u && !err; i++)
            if (g_epl_seen[1u + i] != epl_text()[i])  err = "the lines come in their order, before the writer behind them";
    }
    epl_let_go(err);
    bool joined = !w || test_kthread_join_free(w, &g_epl_exited);
    joined = (!behind || test_kthread_join_free(behind, &g_epw_exited)) && joined;
    joined = (!more || test_kthread_join_free(more, &g_epl_more_exited)) && joined;
    if (!joined) return;
    cons_test_echo_capture(false);
    ep_teardown(&f);
    TEST_ASSERT(err == NULL, err ? err : "the kept lines");
    TEST_YIELD_UNTIL(sched_runnable_count() == 0u);
}

// 8 KiB are kept. A line that does not fit waits as a write does, and no part of it is
// taken; a shorter one of somebody else still finds its room.
void test_cons_episode_log_line_waits_for_room(void) {
    struct ep_fixture f;
    TEST_ASSERT(ep_setup(&f, false, true), "fixture (armed)");
    TEST_YIELD_UNTIL(sched_runnable_count() == 0u);
    epl_fill(4096u + 4094u + 5u, 64u);

    const char *err = NULL;
    cons_test_sak_dispatch();
    if (!cons_episode_active()) err = "episode open";
    cons_test_echo_capture(true);
    struct Thread *w = epl_start(4096, 4094, 5), *more = NULL;
    if (!w) err = "thread_create(writer)";
    if (!err) {
        TEST_YIELD_UNTIL_SOFT(cons_test_episode_parked() == 1u);
        if (g_epl_done != 2 || cons_test_episode_parked() != 1u) err = "the line without room waits";
        else if (cons_test_held() != 8190u)                      err = "no part of it is kept";
    }
    if (!err) {
        more = epl_more("\n\n");
        if (!more) err = "thread_create(more)";
    }
    if (!err) {
        TEST_YIELD_UNTIL_SOFT(g_epl_more_ret == 2L);
        if (g_epl_more_ret != 2L || cons_test_held() != 8192u)   err = "a line that fits is kept, to the last byte";
    }
    if (!err && proc_console_episode(f.trusted, SYS_CONSOLE_EPISODE_END) != 0) err = "END accepted";
    if (!err) {
        TEST_YIELD_UNTIL_SOFT(g_epl_done == 3);
        if (g_epl_done != 3 || g_epl_ret[2] != 5) err = "the line that waited is written after the END";
        else if (cons_test_held() != 0u)          err = "nothing is kept any more";
    }
    epl_let_go(err);
    bool joined = !w || test_kthread_join_free(w, &g_epl_exited);
    joined = (!more || test_kthread_join_free(more, &g_epl_more_exited)) && joined;
    if (!joined) return;
    cons_test_echo_capture(false);

    // A reset forgets what is kept, and the ring starts anew.
    if (!err) {
        cons_test_sak_dispatch();
        more = epl_more("\n");
        if (!more) err = "thread_create(more, again)";
        else TEST_YIELD_UNTIL_SOFT(g_epl_more_ret == 1L);
        if (!err && (g_epl_more_ret != 1L || cons_test_held() != 1u)) err = "the second episode keeps a line";
        cons_test_reset();
        if (!err && cons_test_held() != 0u) err = "a reset forgets it";
        epl_let_go(err);
        if (more && !test_kthread_join_free(more, &g_epl_more_exited)) return;
    }
    ep_teardown(&f);
    TEST_ASSERT(err == NULL, err ? err : "a full store");
    TEST_YIELD_UNTIL(sched_runnable_count() == 0u);
}

// An episode that opens between two chunks of a write ends a descriptor's write short, as
// before; a log line's caller looks at no count, so its rest is kept.
void test_cons_episode_cuts_no_log_line(void) {
    struct ep_fixture f;
    TEST_ASSERT(ep_setup(&f, false, true), "fixture (armed)");
    TEST_YIELD_UNTIL(sched_runnable_count() == 0u);
    epl_fill(600u, 600u);

    const char *err = NULL;
    cons_test_echo_capture(true);
    cons_test_set_window_hook(epl_open_once);
    long cut = cons_output_write(epl_text(), 600);
    if (!cons_episode_active())          err = "the episode opened inside the write";
    else if (cut != 512 || !epl_seen(0u, 512u)) err = "a descriptor's write ends short at the chunk";
    else if (cons_test_held() != 0u)     err = "and nothing of it is kept";
    (void)cons_episode_end();

    cons_test_echo_capture(true);
    cons_test_set_window_hook(epl_open_once);
    struct Thread *w = epl_start(600, 0, 0);
    if (!w) err = "thread_create(writer)";
    if (!err) {
        TEST_YIELD_UNTIL_SOFT(g_epl_done == 1);
        if (!cons_episode_active())                         err = "the episode opened inside the log write";
        else if (g_epl_done != 1 || g_epl_ret[0] != 600)    err = "the log write counts whole";
        else if (!epl_seen(0u, 512u))                       err = "its first chunk is written";
        else if (cons_test_held() != 88u)                   err = "its rest is kept";
    }
    if (!err && proc_console_episode(f.trusted, SYS_CONSOLE_EPISODE_END) != 0) err = "END accepted";
    if (!err) {
        TEST_YIELD_UNTIL_SOFT(cons_test_held() == 0u);
        if (!epl_seen(0u, 600u)) err = "the rest follows, and the line is whole";
    }
    epl_let_go(err);
    if (w && !test_kthread_join_free(w, &g_epl_exited)) return;
    cons_test_echo_capture(false);
    ep_teardown(&f);
    TEST_ASSERT(err == NULL, err ? err : "a cut log line");
    TEST_YIELD_UNTIL(sched_runnable_count() == 0u);
}

// The next episode opens while the kept lines are written: the rest stays kept, and
// follows after that one.
void test_cons_episode_keeps_a_cut_flush(void) {
    struct ep_fixture f;
    TEST_ASSERT(ep_setup(&f, false, true), "fixture (armed)");
    TEST_YIELD_UNTIL(sched_runnable_count() == 0u);
    epl_fill(700u, 100u);

    const char *err = NULL;
    cons_test_sak_dispatch();
    cons_test_echo_capture(true);
    struct Thread *w = epl_start(700, 0, 0);
    if (!w) err = "thread_create(writer)";
    if (!err) {
        TEST_YIELD_UNTIL_SOFT(g_epl_done == 1);
        if (cons_test_held() != 700u) err = "the lines are kept";
    }
    cons_test_set_window_hook(epl_open_once);
    if (!err && proc_console_episode(f.trusted, SYS_CONSOLE_EPISODE_END) != 0) err = "END accepted";
    if (!err) {
        TEST_YIELD_UNTIL_SOFT(cons_episode_active() && sched_runnable_count() == 0u);
        if (!cons_episode_active())          err = "the second episode opened inside the flush";
        else if (cons_test_held() != 200u)   err = "what was not written stays kept";
        else if (!epl_seen(0u, 500u))        err = "the chunk ended after a whole line";
        else if (cons_test_tx_role_held())   err = "and nobody holds the writer role";
    }
    cons_test_set_window_hook(NULL);
    if (!err && proc_console_episode(f.trusted, SYS_CONSOLE_EPISODE_END) != 0) err = "END 2 accepted";
    if (!err) {
        TEST_YIELD_UNTIL_SOFT(cons_test_held() == 0u);
        if (!epl_seen(0u, 700u)) err = "the rest follows, every byte once";
    }
    epl_let_go(err);
    if (w && !test_kthread_join_free(w, &g_epl_exited)) return;
    cons_test_echo_capture(false);
    ep_teardown(&f);
    TEST_ASSERT(err == NULL, err ? err : "a cut flush");
    TEST_YIELD_UNTIL(sched_runnable_count() == 0u);
}

// Nobody takes from the serial line when the kept lines are written: the first chunk that
// waits in vain ends it, and the rest is dropped, as a writer's is (#67). Else each chunk
// would hold up the console for the deadline again, and every writer behind them.
static volatile u32 g_epl_chunks;
static void epl_count_chunk(void) { g_epl_chunks++; }

void test_cons_episode_kept_lines_at_a_dead_line(void) {
    const u32 cap = cons_test_tx_ring_capacity(), tio = cons_test_termios();
    TEST_ASSERT(cons_test_tx_armed() && !cons_test_serial_silent(), "the serial line is the sink");
    struct ep_fixture f;
    TEST_ASSERT(ep_setup(&f, false, true), "fixture (armed)");
    TEST_YIELD_UNTIL(sched_runnable_count() == 0u);
    epl_fill(8190u, 2u);                             // cooked, more than the line's ring holds

    const char *err = NULL;
    cons_test_sak_dispatch();
    struct Thread *w = epl_start(8190, 0, 0), *more = NULL;
    if (!w) err = "thread_create(writer)";
    if (!err) {
        TEST_YIELD_UNTIL_SOFT(g_epl_done == 1);
        if (cons_test_held() != 8190u) err = "the lines are kept";
    }
    cons_test_held_hold(true);
    if (!err && proc_console_episode(f.trusted, SYS_CONSOLE_EPISODE_END) != 0) err = "END accepted";
    cons_test_set_termios(CONS_ONLCR);
    cons_test_tx_ring_free(cap, true);
    uart_test_tx_stall(true);
    g_epl_chunks = 0;
    cons_test_set_window_hook(epl_count_chunk);
    cons_test_held_hold(false);
    if (!err) {
        TEST_YIELD_UNTIL_SOFT(cons_test_held() == 0u && !cons_test_tx_role_held());
        if (cons_test_held() != 0u)               err = "what the line does not take is dropped";
        // 170 lines of three cooked bytes fill a chunk of 512.
        else if (g_epl_chunks != cap / 510u + 1u) err = "at the first chunk that waits in vain";
    }
    cons_test_set_window_hook(NULL);
    cons_test_tx_ring_free(cap, true);
    uart_test_tx_stall(false);
    cons_test_set_termios(tio);
    if (!err) {
        more = epl_more("\r");
        if (!more) err = "thread_create(more)";
    }
    if (!err) {
        TEST_YIELD_UNTIL_SOFT(g_epl_more_exited);
        if (g_epl_more_ret != 1L) err = "a later line is written";
    }
    epl_let_go(err);
    if (w && !test_kthread_join_free(w, &g_epl_exited)) return;
    if (more && !test_kthread_join_free(more, &g_epl_more_exited)) return;
    ep_teardown(&f);
    TEST_ASSERT(err == NULL, err ? err : "a dead line");
    TEST_YIELD_UNTIL(sched_runnable_count() == 0u);
}

// The Proc that carries a shutdown through speaks to the person at the console: its line
// waits for the END, so nobody takes it for said.
void test_cons_episode_keeper_line_waits(void) {
    struct ep_fixture f;
    TEST_ASSERT(ep_setup(&f, false, true), "fixture (armed)");
    TEST_YIELD_UNTIL(sched_runnable_count() == 0u);
    epl_fill(10u, 10u);

    const char *err = NULL;
    cons_test_sak_dispatch();
    cons_test_echo_capture(true);
    __atomic_fetch_or(&kproc()->proc_flags, PROC_FLAG_POWER_KEEPER, __ATOMIC_RELAXED);
    struct Thread *w = epl_start(10, 0, 0);
    if (!w) err = "thread_create(writer)";
    if (!err) {
        TEST_YIELD_UNTIL_SOFT(cons_test_episode_parked() == 1u);
        if (cons_test_episode_parked() != 1u || g_epl_done != 0) err = "the keeper's line waits";
        else if (cons_test_held() != 0u)                         err = "and is not kept";
    }
    if (!err && proc_console_episode(f.trusted, SYS_CONSOLE_EPISODE_END) != 0) err = "END accepted";
    if (!err) {
        TEST_YIELD_UNTIL_SOFT(g_epl_done == 1);
        if (g_epl_ret[0] != 10 || !epl_seen(0u, 10u)) err = "it is written after the END";
    }
    epl_let_go(err);
    bool joined = !w || test_kthread_join_free(w, &g_epl_exited);
    __atomic_fetch_and(&kproc()->proc_flags, ~PROC_FLAG_POWER_KEEPER, __ATOMIC_RELAXED);
    if (!joined) return;
    cons_test_echo_capture(false);
    ep_teardown(&f);
    TEST_ASSERT(err == NULL, err ? err : "the keeper's line");
    TEST_YIELD_UNTIL(sched_runnable_count() == 0u);
}

// The rest of the frozen world: the renderer FEED refused (G4), a non-attached
// CONSCTL write refused (the native twin of C2-k1b F2), a non-attached POLL
// showing no readiness even with a byte buffered (the side channel) while the
// attached poller sees it -- and all three accepted again after END.
void test_cons_episode_freezes_feed_consctl_poll(void) {
    struct ep_fixture f;
    TEST_ASSERT(ep_setup(&f, false, true), "fixture (armed)");
    cons_test_sak_dispatch();
    const char *err = NULL;
    if (!cons_episode_active()) err = "episode open";
    if (!err) {
        if (cons_feed_write("x", 1) != -1L)   err = "the renderer feed is refused during an episode";
        else if (cons_test_rx_count() != 0u)  err = "...and injected nothing";
    }
    if (!err) {
        u32 before = cons_test_termios();
        if (cons_set_mode_cmd("+echo", 5, true) != -1L) err = "a non-attached consctl write is refused during an episode";
        else if (cons_test_termios() != before)         err = "...and the mode is unchanged";
    }
    if (!err) {
        cons_rx_input((u8)'k', false);
        short rev = cons_poll(POLLIN | POLLOUT, NULL);
        proc_mark_console_attached(kproc());
        short arev = cons_poll(POLLIN | POLLOUT, NULL);
        proc_revoke_console_attached(kproc());
        if (rev != 0)                        err = "a non-attached poller sees NO readiness during an episode";
        else if (arev != (POLLIN | POLLOUT)) err = "the attached poller sees POLLIN|POLLOUT";
    }
    if (!err && proc_console_episode(f.trusted, SYS_CONSOLE_EPISODE_END) != 0) err = "END accepted";
    if (!err) {
        if (cons_poll(POLLIN | POLLOUT, NULL) != (POLLIN | POLLOUT)) err = "readiness is back after END";
        else if (cons_set_mode_cmd("-echo", 5, true) != 5L)         err = "consctl accepted after END";
        else if (cons_feed_write("y", 1) != 1L)                     err = "the feed accepted after END";
    }
    ep_teardown(&f);
    TEST_ASSERT(err == NULL, err ? err : "frozen world");
}

// A REAL sys_poll_for_proc poller across an episode (B-0 audit round 4 F1;
// cons_poll.tla NoMissedConsPoll / NoSecretCadence, BUGGY_NO_REREGISTER). The
// console chooses a poller's hook list by state -- a frozen caller goes on
// episode_poll_list, which the per-byte relay never walks -- so the choice must
// be re-made on every pass of the poll loop, or a hook stays where it was put:
//   frozen_poller_follows_end: registered DURING the episode (-> the episode
//     list) and woken at END with nothing buffered, it must re-register on
//     poll_list, or the keystroke after END never reaches it;
//   prior_poller_not_woken_by_keys: registered BEFORE the SAK (-> poll_list)
//     and woken by BEGIN, it must move to the episode list, or every secret
//     key byte's relay costs it a kernel pass it can count.
// cons.episode_freezes_feed_consctl_poll samples with pw == NULL, so neither
// reaches the loop. The poller here is a kproc kthread -- not console-attached,
// so frozen by an episode -- polling a devcons handle held by a synthetic Proc.
// The mgr is HELD (#58): the relay walks only where cons_test_service_deferred
// drives it. poll_total_resleeps counts the poller's empty passes (no other
// poller runs in the kernel test phase).
static struct Proc  *g_epp_proc;
static hidx_t        g_epp_fd;
static volatile s64  g_epp_result;
static volatile s16  g_epp_revents;
static volatile bool g_epp_exited;

static void epp_poll_entry(void) {
    struct pollfd pfds[1] = { { .fd = g_epp_fd, .events = POLLIN, .revents = 0 } };
    s64 r = sys_poll_for_proc(g_epp_proc, pfds, 1, -1);
    g_epp_revents = pfds[0].revents;
    __atomic_store_n(&g_epp_result, r, __ATOMIC_RELEASE);
    test_kthread_park_terminal(&g_epp_exited);
}

static struct Thread *epp_start(void) {
    g_epp_proc = proc_alloc();
    if (!g_epp_proc) return NULL;
    struct Spoor *cs = devcons.attach(NULL);
    if (!cs) return NULL;
    g_epp_fd = (hidx_t)handle_alloc(g_epp_proc, KOBJ_SPOOR, RIGHT_READ, cs);
    if (g_epp_fd < 0) { spoor_clunk(cs); return NULL; }
    g_epp_result = -999; g_epp_revents = 0; g_epp_exited = false;
    struct Thread *t = test_kthread_create(epp_poll_entry);
    if (!t) return NULL;
    ready(t);
    return t;
}

// The poller is asleep in poll with at least `min` empty passes behind it, and
// STAYS asleep; *count receives the settled pass count.
// ">= min", not "== min": a transition walks poll_list THEN the episode list,
// and on SMP an idle peer (its tickless backstop) may steal the poller woken
// by the first walk and run its pass -- re-registering on the second list --
// before the second walk flags that fresh hook: one more, harmless pass. The
// privacy check below compares against the SETTLED count, so it still sees
// any pass a key byte causes.
static bool epp_settle(struct Thread *t, u64 min, u64 *count) {
    TEST_YIELD_UNTIL_SOFT(t->state == THREAD_SLEEPING && poll_total_resleeps() >= min);
    if (t->state != THREAD_SLEEPING || poll_total_resleeps() < min) return false;
    u64 v = poll_total_resleeps();
    for (int i = 0; i < 200; i++) sched();
    if (t->state != THREAD_SLEEPING || poll_total_resleeps() != v) return false;
    *count = v;
    return true;
}

// Ends a poll the test could not end: BEGIN (discards input) + a byte + END,
// both transitions walking both lists, so a hook on either list re-samples an
// unfrozen console with a byte waiting. Then reap. Safe on every path: a poller
// that never exits keeps g_epp_proc and the fixture, and the answer is false.
static bool epp_finish(struct Thread *t, struct ep_fixture *f) {
    if (t && __atomic_load_n(&g_epp_result, __ATOMIC_ACQUIRE) == -999) {
        if (!cons_episode_active()) cons_test_sak_dispatch();
        cons_rx_input((u8)'z', false);
        (void)proc_console_episode(f->trusted, SYS_CONSOLE_EPISODE_END);
        TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_epp_result, __ATOMIC_ACQUIRE) != -999);
    }
    if (t && !test_kthread_join_free(t, &g_epp_exited)) return false;
    if (g_epp_proc) {
        g_epp_proc->state = PROC_STATE_ZOMBIE;
        proc_free(g_epp_proc);
        g_epp_proc = NULL;
    }
    return true;
}

void test_cons_episode_frozen_poller_follows_end(void) {
    struct ep_fixture f;
    TEST_ASSERT(ep_setup(&f, false, true), "fixture (armed)");
    cons_test_mgr_hold(true);
    const char *err = NULL;
    struct Thread *t = NULL;
    cons_test_sak_dispatch();
    if (!cons_episode_active()) err = "episode open";
    u64 rs = poll_total_resleeps();
    if (!err && !(t = epp_start())) err = "poller setup";
    u64 settled = 0;
    if (!err && !epp_settle(t, rs, &settled)) err = "the frozen poller registered and slept";
    if (!err && proc_console_episode(f.trusted, SYS_CONSOLE_EPISODE_END) != 0) err = "END accepted";
    if (!err && !epp_settle(t, settled + 1u, &settled)) err = "END woke it; with nothing buffered it slept again";
    if (!err) {
        cons_rx_input((u8)'q', false);
        cons_test_service_deferred();              // the relay's poll_list walk
        TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_epp_result, __ATOMIC_ACQUIRE) != -999);
        if (g_epp_result != 1)            err = "the key after END reached the poller (it re-registered on poll_list)";
        else if (g_epp_revents != POLLIN) err = "revents = POLLIN";
    }
    bool joined = epp_finish(t, &f);
    cons_test_mgr_hold(false);
    if (!joined) return;
    ep_teardown(&f);
    TEST_ASSERT(err == NULL, err ? err : "frozen poller across END");
    TEST_YIELD_UNTIL(sched_runnable_count() == 0u);
}

void test_cons_episode_prior_poller_not_woken_by_keys(void) {
    struct ep_fixture f;
    TEST_ASSERT(ep_setup(&f, false, true), "fixture (armed)");
    cons_test_mgr_hold(true);
    const char *err = NULL;
    u64 rs = poll_total_resleeps();
    u64 settled = 0;
    struct Thread *t = epp_start();
    if (!t) err = "poller setup";
    if (!err && !epp_settle(t, rs, &settled)) err = "the poller registered on poll_list and slept";
    if (!err) {
        cons_test_sak_dispatch();
        if (!cons_episode_active()) err = "episode open";
    }
    if (!err && !epp_settle(t, settled + 1u, &settled)) err = "BEGIN woke it; frozen, it slept again";
    if (!err) {
        cons_rx_input((u8)'k', false);             // a secret key byte
        cons_test_service_deferred();              // the relay's poll_list walk
        for (int i = 0; i < 2000; i++) sched();    // every chance for a wrong wake to run
        if (poll_total_resleeps() != settled || t->state != THREAD_SLEEPING)
            err = "the secret key's relay did NOT reach the frozen poller (no extra pass)";
    }
    if (!err && proc_console_episode(f.trusted, SYS_CONSOLE_EPISODE_END) != 0) err = "END accepted";
    if (!err) {
        TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_epp_result, __ATOMIC_ACQUIRE) != -999);
        if (g_epp_result != 1)            err = "END reached the poller on the episode list";
        else if (g_epp_revents != POLLIN) err = "revents = POLLIN (the byte the authority left)";
    }
    bool joined = epp_finish(t, &f);
    cons_test_mgr_hold(false);
    if (!joined) return;
    ep_teardown(&f);
    TEST_ASSERT(err == NULL, err ? err : "prior poller across the episode");
    TEST_YIELD_UNTIL(sched_runnable_count() == 0u);
}

// The attached authority may set a line mode of its own. What it left unread of it is not handed to
// whoever reads after END, in either mode: no end of input, which would end a shell, no unfinished
// line, and nothing that waited behind a full ring, where it would hold back every later key.
void test_cons_eof_goes_with_its_episode(void) {
    static u8 buf[8];
    static const char next[2] = { 'k', '\n' };
    bool  open[4], first[4];
    int   ended[4];
    short ready[4];
    u32   held[4], side[4], line[4], after[4];
    for (u32 i = 0; i < 4u; i++) {
        struct ep_fixture f;
        TEST_ASSERT(ep_setup(&f, true, true), "fixture (armed, owner)");
        cons_test_set_termios(i & 1u ? CONS_ICANON : 0u);
        cons_test_sak_dispatch();
        open[i] = cons_episode_active();
        cons_test_set_termios(CONS_ICANON);
        cons_rx_receive(CONS_EOF, false);
        for (u32 n = 1; (i & 2u) && cons_test_side_count() == 0u && n < 4096u; n++)
            cons_rx_receive(CONS_EOF, false);
        cons_rx_receive((u8)'s', false);
        held[i]  = cons_test_rx_count();
        side[i]  = cons_test_side_count();
        ended[i] = proc_console_episode(f.trusted, SYS_CONSOLE_EPISODE_END);
        ready[i] = cons_poll(POLLIN, NULL);
        line[i]  = cons_test_line_len();
        after[i] = cons_test_side_count();
        for (u32 n = 0; n < 2u; n++) cons_rx_receive((u8)next[n], false);
        long got = cons_try_drain(buf, (long)sizeof(buf));
        first[i] = got == 2L && buf[0] == 'k' && buf[1] == '\n';
        ep_teardown(&f);
    }
    cons_settle_mgr();

    for (u32 i = 0; i < 4u; i++) {
        TEST_ASSERT(open[i], "premise: an episode");
        TEST_ASSERT(held[i] > 0u, "premise: an end typed in it, in line mode");
        TEST_ASSERT((side[i] > 1u) == ((i & 2u) != 0u), "premise: with a full ring an end and a key wait behind it");
        TEST_EXPECT_EQ(ended[i], 0, "END accepted");
        TEST_ASSERT((ready[i] & POLLIN) == 0, "nothing of it is there to read");
        TEST_EXPECT_EQ((long)line[i], 0L, "nor an unfinished line");
        TEST_EXPECT_EQ((long)after[i], 0L, "nor a key behind the ring");
        TEST_ASSERT(first[i], "the next line is the first thing the next reader gets");
    }
}

// An authority that dies in the middle of a passphrase leaves the rest of it to nobody. What a live
// one has not read is type-ahead, and the next reader's (cons.episode_prior_poller_not_woken_by_keys).
void test_cons_episode_abandoned_keeps_its_keys(void) {
    static u8 buf[8];
    struct ep_fixture f;
    TEST_ASSERT(ep_setup(&f, true, true), "fixture (armed, owner)");
    cons_test_set_termios(CONS_ICANON);
    cons_test_sak_dispatch();
    bool  open  = cons_episode_active();
    cons_rx_receive((u8)'p', false);
    cons_rx_receive((u8)'w', false);
    u32   held  = cons_test_rx_count();
    proc_set_console_trusted(NULL);
    bool  over  = !cons_episode_active();
    short ready = cons_poll(POLLIN, NULL);
    cons_rx_receive((u8)'k', false);
    cons_rx_receive((u8)'\n', false);
    long  got   = cons_try_drain(buf, (long)sizeof(buf));
    ep_teardown(&f);

    TEST_ASSERT(open && held == 2u, "premise: two keys of a passphrase are unread");
    TEST_ASSERT(over, "premise: the authority is gone, and its episode");
    TEST_ASSERT((ready & POLLIN) == 0, "nothing of it is there to read");
    TEST_ASSERT(got == 2L && buf[0] == 'k' && buf[1] == '\n', "the next line is the first thing the next reader gets");
}

// END restores: the pre-SAK termios word, the Ctrl-C target (into the empty
// owner slot, one-shot), the attach posture (owner revoked, trusted attached),
// the ARM (persists). A second END is refused. And the restore never clobbers
// a claim made during the episode.
void test_cons_episode_end_restores(void) {
    struct ep_fixture f;
    TEST_ASSERT(ep_setup(&f, true, true), "fixture (armed, owner)");
    cons_test_set_termios(CONS_ICANON | CONS_ECHO | CONS_ONLCR);
    u32 before = cons_test_termios();
    cons_test_sak_dispatch();
    const char *err = NULL;
    if (!cons_episode_active())                  err = "episode open";
    else if (proc_test_console_owner() != NULL)  err = "owner NULL during the episode";
    if (!err && proc_console_episode(f.trusted, SYS_CONSOLE_EPISODE_END) != 0) err = "END accepted";
    if (!err) {
        if (cons_episode_active())                             err = "END closed the episode";
        else if (cons_test_termios() != before)                err = "END restored the pre-SAK termios";
        else if (proc_test_console_owner() != f.owner)         err = "END handed the Ctrl-C target back to the unseated owner";
        else if (proc_test_console_owner_pre_sak() != NULL)    err = "the saved owner is consumed (one-shot)";
        else if (proc_is_console_attached(f.owner))            err = "the owner's attach stays revoked (I-27: the trusted Proc is the sole attached one)";
        else if (!proc_is_console_attached(f.trusted))         err = "the trusted Proc stays attached after END";
        else if (!cons_episode_armed())                        err = "the ARM persists across episodes";
        else if (proc_console_episode(f.trusted, SYS_CONSOLE_EPISODE_END) != -1)
                                                               err = "a second END is refused";
    }
    // A claim made DURING the episode wins over the restore.
    struct Proc *claimant = NULL;
    if (!err) {
        claimant = proc_alloc();
        if (!claimant) err = "proc_alloc claimant";
    }
    if (!err) {
        claimant->state = PROC_STATE_ALIVE;
        cons_test_sak_dispatch();                       // episode 2: the restored owner is unseated again
        if (!cons_episode_active())                              err = "episode 2 open";
        else if (proc_test_console_owner_pre_sak() != f.owner)   err = "the owner unseated + saved again";
        if (!err) {
            proc_set_console_owner(claimant);           // the session moved ownership on (login spawned a shell)
            if (proc_console_episode(f.trusted, SYS_CONSOLE_EPISODE_END) != 0) err = "END 2 accepted";
            else if (proc_test_console_owner() != claimant)     err = "END never clobbers a claim made during the episode";
            else if (proc_test_console_owner_pre_sak() != NULL) err = "...but still consumes the saved owner";
        }
    }
    if (claimant) {
        proc_console_relinquish(claimant);              // drops the owner pointer (it is the owner)
        claimant->state = PROC_STATE_ZOMBIE;
        proc_free(claimant);
    }
    ep_teardown(&f);
    TEST_ASSERT(err == NULL, err ? err : "END restores");
}

// A repeat SAK during an open episode is idempotent: no restart, no second
// note, the saved termios NOT re-saved (END must restore the ORIGINAL word,
// not the RAW one a naive re-save would capture).
void test_cons_episode_repeat_sak_idempotent(void) {
    struct ep_fixture f;
    TEST_ASSERT(ep_setup(&f, false, true), "fixture (armed)");
    cons_test_set_termios(CONS_TERMIOS_ALL);
    u32 before = cons_test_termios();
    cons_test_sak_dispatch();
    const char *err = NULL;
    if (!cons_episode_active()) err = "episode open";
    u32 raw = cons_test_termios();
    cons_test_sak_dispatch();
    cons_test_sak_dispatch();
    if (!err) {
        if (!cons_episode_active())                 err = "still open after a repeat SAK";
        else if (cons_test_termios() != raw)        err = "termios unchanged by the repeat";
        else if (f.trusted->notes->count != 1u)     err = "exactly ONE `sak` note across the flood";
        else if (proc_console_episode(f.trusted, SYS_CONSOLE_EPISODE_END) != 0) err = "END accepted";
        else if (cons_test_termios() != before)     err = "END restores the ORIGINAL termios (the repeat did not re-save RAW)";
    }
    ep_teardown(&f);
    TEST_ASSERT(err == NULL, err ? err : "repeat SAK idempotent");
}

// The op gate is the trusted IDENTITY: a stranger -- even a console-attached
// one -- can neither ARM nor END; a bad op is refused; END with nothing open
// is refused; the trusted ARM is accepted and idempotent.
void test_cons_episode_gate(void) {
    struct ep_fixture f;
    TEST_ASSERT(ep_setup(&f, false, false), "fixture (unarmed)");
    const char *err = NULL;
    struct Proc *stranger = proc_alloc();
    if (!stranger) err = "proc_alloc stranger";
    if (!err) {
        stranger->state = PROC_STATE_ALIVE;
        proc_mark_console_attached(stranger);       // attach is not the gate; identity is
        if (proc_console_episode(stranger, SYS_CONSOLE_EPISODE_ARM) != -1)  err = "a non-trusted ARM is refused";
        else if (cons_episode_armed())                                      err = "...and arms nothing";
        else if (proc_console_episode(stranger, SYS_CONSOLE_EPISODE_END) != -1) err = "a non-trusted END is refused";
        else if (proc_console_episode(NULL, SYS_CONSOLE_EPISODE_ARM) != -1) err = "a NULL caller is refused";
        else if (proc_console_episode(f.trusted, 0u) != -1)                 err = "op 0 is refused";
        else if (proc_console_episode(f.trusted, 3u) != -1)                 err = "an unknown op is refused";
        else if (proc_console_episode(f.trusted, SYS_CONSOLE_EPISODE_END) != -1) err = "END with no open episode is refused";
        else if (proc_console_episode(f.trusted, SYS_CONSOLE_EPISODE_ARM) != 0) err = "the trusted ARM is accepted";
        else if (!cons_episode_armed())                                     err = "...and arms";
        else if (proc_console_episode(f.trusted, SYS_CONSOLE_EPISODE_ARM) != 0) err = "ARM is idempotent";
    }
    if (!err) {
        cons_test_sak_dispatch();
        if (!cons_episode_active())                                             err = "episode open";
        else if (proc_console_episode(stranger, SYS_CONSOLE_EPISODE_END) != -1) err = "a stranger's END is refused";
        else if (!cons_episode_active())                                        err = "...and the episode stays open";
    }
    if (stranger) {
        proc_revoke_console_attached(stranger);
        stranger->state = PROC_STATE_ZOMBIE;
        proc_free(stranger);
    }
    ep_teardown(&f);
    TEST_ASSERT(err == NULL, err ? err : "episode gate");
}

// The trusted authority's own relinquish ends an open episode (fail-safe:
// it could never END through the gate again) -- the ARM persists, the Ctrl-C
// target is handed back. A stranger's relinquish ends nothing.
void test_cons_episode_relinquish_ends(void) {
    struct ep_fixture f;
    TEST_ASSERT(ep_setup(&f, true, true), "fixture (armed, owner)");
    cons_test_sak_dispatch();
    const char *err = NULL;
    if (!cons_episode_active()) err = "episode open";
    proc_console_relinquish(f.trusted);
    if (!err) {
        if (cons_episode_active())                        err = "the trusted Proc's relinquish ENDS the episode";
        else if (!cons_episode_armed())                   err = "...the ARM persists (the consumer's declaration)";
        else if (proc_test_console_owner() != f.owner)    err = "...and the Ctrl-C target is handed back";
        else if (proc_is_console_attached(f.trusted))     err = "the relinquish dropped the attach";
    }
    if (!err) {
        cons_test_sak_dispatch();                         // the next SAK re-attaches the same consumer: episode 2
        if (!cons_episode_active())                       err = "episode 2 open (the SAK re-attached the armed consumer)";
        else if (!proc_is_console_attached(f.trusted))    err = "the SAK re-attached the trusted Proc";
        proc_console_relinquish(f.owner);                 // a stranger's relinquish: the owner drops ITS roles only
        if (!err && !cons_episode_active())               err = "a non-trusted relinquish ends nothing";
    }
    ep_teardown(&f);
    TEST_ASSERT(err == NULL, err ? err : "relinquish ends");
}

// The two death paths, through the REAL ZOMBIE chokepoint: a child Proc
// (rfork) takes a console role, the test opens an episode against it, the
// child exits and is reaped. Trusted child: the episode ends fail-safe, the
// ARM and the trusted pointer die with it. Owner child: the saved pre-SAK
// owner is cleared, so END has nothing (and nothing dangling) to restore.
enum { EPD_ROLE_TRUSTED = 1, EPD_ROLE_OWNER = 2 };
static volatile int g_epd_state;   // 0 -> 1 (role taken) / -1 (setup failed); 2 = die now

static void epd_child(void *arg) {
    int role = (int)(long)arg;
    struct Proc *me = current_thread()->proc;
    int ok = 1;
    proc_mark_console_attached(me);
    if (role == EPD_ROLE_TRUSTED) {
        proc_set_console_trusted(me);
        if (proc_console_episode(me, SYS_CONSOLE_EPISODE_ARM) != 0) ok = -1;
    } else {
        proc_set_console_owner(me);
    }
    __atomic_store_n(&g_epd_state, ok, __ATOMIC_RELEASE);
    TEST_YIELD_UNTIL_PROC(__atomic_load_n(&g_epd_state, __ATOMIC_ACQUIRE) == 2);
    exits("ok");
}

static int epd_reap(int pid) {
    int status = -1, reaped;
    do { reaped = wait_pid(&status); } while (reaped > 0 && reaped != pid);
    return reaped;
}

void test_cons_episode_trusted_death_ends(void) {
    cons_test_reset();
    proc_set_console_trusted(NULL);
    proc_set_console_owner(NULL);
    g_epd_state = 0;
    int pid = rfork(RFPROC, epd_child, (void *)(long)EPD_ROLE_TRUSTED);
    TEST_ASSERT(pid > 0, "rfork(trusted child)");
    TEST_YIELD_UNTIL(__atomic_load_n(&g_epd_state, __ATOMIC_ACQUIRE) != 0);
    const char *err = NULL;
    if (g_epd_state != 1) err = "the child armed itself as the trusted authority";
    if (!err) {
        cons_test_sak_dispatch();                     // owner NULL + trusted attached: the steady handoff, then BEGIN
        if (!cons_episode_active()) err = "episode open behind the live child";
    }
    __atomic_store_n(&g_epd_state, 2, __ATOMIC_RELEASE);
    int reaped = epd_reap(pid);
    if (!err && reaped != pid)                            err = "reaped the trusted child";
    if (!err && cons_episode_active())                    err = "the trusted Proc's death ENDED the episode (fail-safe)";
    if (!err && cons_episode_armed())                     err = "...and the ARM died with it";
    if (!err && proc_test_console_trusted() != NULL)      err = "...and the trusted pointer is cleared";
    cons_test_reset();
    TEST_ASSERT(err == NULL, err ? err : "trusted death ends");
}

void test_cons_episode_saved_owner_death(void) {
    struct ep_fixture f;
    TEST_ASSERT(ep_setup(&f, false, true), "fixture (armed)");
    g_epd_state = 0;
    int pid = rfork(RFPROC, epd_child, (void *)(long)EPD_ROLE_OWNER);
    const char *err = NULL;
    if (pid <= 0) err = "rfork(owner child)";
    if (!err) {
        TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_epd_state, __ATOMIC_ACQUIRE) != 0);
        if (g_epd_state != 1) err = "the child took the owner role";
    }
    if (!err) {
        cons_test_sak_dispatch();                     // the child (attached owner) is unseated + saved
        if (!cons_episode_active())                        err = "episode open";
        else if (proc_test_console_owner_pre_sak() == NULL) err = "the owner child saved as the pre-SAK owner";
    }
    __atomic_store_n(&g_epd_state, 2, __ATOMIC_RELEASE);
    int reaped = (pid > 0) ? epd_reap(pid) : -1;
    if (!err && reaped != pid)                              err = "reaped the owner child";
    if (!err && proc_test_console_owner_pre_sak() != NULL)  err = "the saved owner's death cleared the slot (nothing dangles)";
    if (!err && !cons_episode_active())                     err = "the OWNER's death does not end the episode";
    if (!err && proc_console_episode(f.trusted, SYS_CONSOLE_EPISODE_END) != 0) err = "END accepted";
    if (!err && proc_test_console_owner() != NULL)          err = "END restored nothing (the saved owner is dead)";
    ep_teardown(&f);
    TEST_ASSERT(err == NULL, err ? err : "saved owner death");
}

// A consctl mode write and a feed byte each check the episode locklessly and
// apply under g_cons.lock. The window hook opens an episode between the two, the
// interleaving a writer racing a SAK can produce; each test's control runs the
// same call with the hook inert and sees it land.
static bool g_window_sak;
static void window_open_episode(void) {
    if (!g_window_sak) return;
    g_window_sak = false;
    cons_test_sak_dispatch();
}

// A write that passed the check while BEGIN ran must not store its bits over the
// episode's RAW word: ECHO on under the trusted prompt sends every key to the
// wire and to the renderer's drain.
void test_cons_episode_mode_write_straddling_begin(void) {
    struct ep_fixture f;
    TEST_ASSERT(ep_setup(&f, false, true), "fixture (armed)");
    cons_test_set_termios(CONS_ICANON);                  // cooked, ECHO off
    cons_test_set_window_hook(window_open_episode);
    const char *err = NULL;
    g_window_sak = false;
    if (cons_set_mode_cmd("+echo", 5, true) != 5L)      err = "control: the write lands with no episode in its window";
    else if ((cons_test_termios() & CONS_ECHO) == 0u)  err = "control: ECHO is set";
    if (!err) {
        cons_test_set_termios(CONS_ICANON);
        g_window_sak = true;
        long rv = cons_set_mode_cmd("+echo", 5, true);
        if (g_window_sak)                               err = "the hook ran inside the write";
        else if (!cons_episode_active())                err = "the episode opened inside the window";
        else if (rv != -1L)                             err = "the write that straddled BEGIN is refused";
        else if ((cons_test_termios() & CONS_ECHO) != 0u)
                                                        err = "ECHO stays off under the trusted prompt";
    }
    if (!err) {
        // The attached authority is not frozen: its write lands during the episode.
        proc_mark_console_attached(kproc());
        long arv = cons_set_mode_cmd("+echo", 5, true);
        u32 atio = cons_test_termios();
        proc_revoke_console_attached(kproc());
        if (arv != 5L || (atio & CONS_ECHO) == 0u)      err = "the attached authority's write lands during the episode";
    }
    cons_test_set_window_hook(NULL);
    ep_teardown(&f);
    TEST_ASSERT(err == NULL, err ? err : "mode write straddling BEGIN");
}

// A feed byte that passed the check while BEGIN ran must not become the first
// byte the trusted reader sees.
void test_cons_episode_feed_straddling_begin(void) {
    struct ep_fixture f;
    TEST_ASSERT(ep_setup(&f, false, true), "fixture (armed)");
    cons_test_set_termios(0u);                           // raw: a fed byte lands in the ring as itself
    cons_test_set_window_hook(window_open_episode);
    const char *err = NULL;
    g_window_sak = false;
    if (cons_feed_write("ab", 2) != 2L)                 err = "control: the feed lands with no episode in its window";
    else if (cons_test_rx_count() != 2u)                err = "control: two bytes in the ring";
    if (!err) {
        g_window_sak = true;
        long rv = cons_feed_write("c", 1);
        if (g_window_sak)                               err = "the hook ran inside the feed";
        else if (!cons_episode_active())                err = "the episode opened inside the window";
        else if (rv != 0L)                              err = "the byte that straddled BEGIN is refused (a short write of 0)";
        else if (cons_test_rx_count() != 0u)            err = "the ring holds nothing for the trusted reader";
    }
    cons_test_set_window_hook(NULL);
    ep_teardown(&f);
    TEST_ASSERT(err == NULL, err ? err : "feed straddling BEGIN");
}

// A renderer offers a ^D again that a full ring refuses, and a SAK falls into the offer. The
// renderer is refused then and drops it. The next ^D is the user's, at a job in the same line
// mode, and ends that job's input: once, and with the first press. The control has no SAK: the
// offer is known again, and a mode write between takes it away.
void test_cons_episode_forgets_what_the_feed_kept(void) {
    static const u8 end[] = { CONS_EOF };
    static u8 buf[1024];
    struct ep_fixture f;
    TEST_ASSERT(ep_setup(&f, false, true), "fixture (armed)");
    const char *err = NULL;
    for (u32 sak = 0; sak < 2 && !err; sak++) {
        cons_test_reset();                              // which disarms it too
        if (proc_console_episode(f.trusted, SYS_CONSOLE_EPISODE_ARM) != 0)
                                                        { err = "premise: armed for each round"; break; }
        cons_test_set_termios(0u);
        while (cons_rx_input((u8)'.', false)) { }
        cons_test_set_termios(CONS_ICANON);
        g_window_sak = false;
        if (cons_feed_write(end, 1) != 0L)              { err = "premise: a full ring refuses the ^D"; break; }
        cons_test_set_window_hook(window_open_episode);
        g_window_sak = sak != 0;
        long again = cons_feed_write(end, 1);
        cons_test_set_window_hook(NULL);
        if (again != 0L || g_window_sak)                { err = "premise: and the offer again, whatever falls into it"; break; }
        if (sak) {
            if (!cons_episode_active() || cons_feed_write(end, 1) != -1L)
                                                        { err = "premise: an episode refuses the renderer"; break; }
            (void)cons_episode_end();
        } else {
            (void)cons_try_drain(buf, (long)sizeof(buf));
            (void)cons_set_mode_cmd("-icanon", 7, true);
            (void)cons_set_mode_cmd("+icanon", 7, true);
        }
        long took = cons_feed_write(end, 1);
        long got  = cons_try_drain(buf, (long)sizeof(buf));
        if (took != 1L)                                 err = "with room the ^D is taken";
        else if (sak && got != 0L)                      err = "after the episode a ^D ends the input, with the first press";
        else if (!sak && got != -1L)                    err = "control: one that its line mode refused goes with that";
    }
    ep_teardown(&f);
    TEST_ASSERT(err == NULL, err ? err : "a SAK inside an offer");
}

// A SAK repeated during an open episode must not replace the saved pre-SAK
// owner. S1 is unseated by the first SAK; S2 takes the empty owner slot
// mid-episode; the second SAK unseats S2 and must leave S1 saved, so END hands
// the Ctrl-C target back to S1.
void test_cons_episode_repeat_sak_keeps_saved_owner(void) {
    struct ep_fixture f;
    TEST_ASSERT(ep_setup(&f, true, true), "fixture (armed, owner)");
    struct Proc *s2 = proc_alloc();
    if (!s2) ep_teardown(&f);
    TEST_ASSERT(s2 != NULL, "a second owner");
    s2->state = PROC_STATE_ALIVE;
    const char *err = NULL;
    cons_test_sak_dispatch();
    if (!cons_episode_active())                                 err = "episode open";
    else if (proc_test_console_owner_pre_sak() != f.owner)      err = "the first SAK saved S1";
    if (!err) {
        proc_mark_console_attached(s2);
        proc_set_console_owner(s2);
        cons_test_sak_dispatch();
        if (proc_test_console_owner() != NULL)                  err = "the repeat SAK unseated S2";
        else if (proc_test_console_owner_pre_sak() != f.owner)  err = "the repeat SAK kept S1 saved";
    }
    if (!err && proc_console_episode(f.trusted, SYS_CONSOLE_EPISODE_END) != 0) err = "END accepted";
    if (!err && proc_test_console_owner() != f.owner)           err = "END handed the Ctrl-C target back to S1";
    proc_console_relinquish(s2);
    s2->state = PROC_STATE_ZOMBIE;
    proc_free(s2);
    ep_teardown(&f);
    TEST_ASSERT(err == NULL, err ? err : "repeat SAK keeps the saved owner");
}

// The fixture's own failure path: a setup that fails after the ARM leaves the
// tests after it no trusted authority, no owner and no arm.
void test_cons_episode_fixture_fails_clean(void) {
    struct ep_fixture f;
    ep_setup_fail_late = true;
    bool built = ep_setup(&f, true, true);
    ep_setup_fail_late = false;
    const char *err = NULL;
    if (built)                                       err = "the forced failure is reported";
    else if (proc_test_console_trusted() != NULL)    err = "a failed setup leaves no trusted authority";
    else if (proc_test_console_owner() != NULL)      err = "a failed setup leaves no console owner";
    else if (cons_episode_armed())                   err = "a failed setup leaves the console unarmed";
    if (built) ep_teardown(&f);
    TEST_ASSERT(err == NULL, err ? err : "fixture fails clean");
}

// Graphical endpoint tests exercise the same role, generation and visibility
// gates as the syscall, without claiming physical GPU/input qualification.
#include <thylacine/seat.h>
#include <thylacine/caps.h>
#include <thylacine/devcap.h>
static int seat_test_key(struct Proc *p, u32 code, u32 value, u8 byte) {
    struct seat_message m;
    seat_zero(&m, sizeof(m));
    m.code = code; m.value = value;
    if (byte) { m.length = 1; m.data[0] = byte; }
    return proc_seat_op(p, SEAT_INPUT, &m);
}
void test_cons_graphical_seat_gate(void) {
    struct ep_fixture f;
    struct Proc *service = NULL;
    const char *err = NULL;
    struct seat_message m;
    u64 generation = 0;
    proc_test_seat_reset();
    bool setup = ep_setup(&f, true, true);
    service = proc_alloc();
#define SEAT_CHECK(test, why) do { if (!(test)) { err = why; goto cleanup; } } while (0)
    SEAT_CHECK(setup && service, "seat fixture");
    service->state = PROC_STATE_ALIVE;
    SEAT_CHECK(proc_set_seat_service(service) == 0, "boot binds seat owner");
    SEAT_CHECK((service->proc_flags & (PROC_FLAG_NODUMP | PROC_FLAG_NOTRACE)) ==
               (PROC_FLAG_NODUMP | PROC_FLAG_NOTRACE), "seat owner is protected before userspace starts");
    SEAT_CHECK(proc_set_seat_service(f.owner) == -1, "second owner refused");
    SEAT_CHECK(proc_set_seat_client(f.owner) == 0, "boot binds normal compositor");
    SEAT_CHECK(proc_set_seat_client(service) == -1, "second compositor refused");
    seat_zero(&m, sizeof(m));
    SEAT_CHECK(proc_seat_op(service, SEAT_CLIENT, &m) == 0 &&
               m.sequence == proc_stripes(f.owner) && m.code == (u32)f.owner->pid,
               "service resolves designated process incarnation");
    SEAT_CHECK(proc_seat_op(f.owner, SEAT_CLIENT, &m) == -1,
               "normal compositor role grants no trusted endpoint authority");
    seat_zero(&m, sizeof(m));
    SEAT_CHECK(proc_seat_op(f.owner, SEAT_QUERY, &m) == -1, "ordinary process cannot query trusted state");
    SEAT_CHECK(seat_test_key(f.owner, 29, 1, 0) == -1, "ordinary injection is not physical input");
    (void)proc_test_serial_sak(0);
    SEAT_CHECK(!proc_console_sak() && !cons_episode_active(), "disabled serial posture cannot authorize");
    (void)proc_test_serial_sak(1);
    SEAT_CHECK(seat_test_key(service, 29, 1, 0) == 0, "ctrl");
    SEAT_CHECK(seat_test_key(service, 56, 1, 0) == 0, "alt");
    SEAT_CHECK(seat_test_key(service, 111, 1, 0) == 0, "reserved attention");
    SEAT_CHECK(proc_seat_op(service, SEAT_STATUS, &m) == 0, "status");
    generation = m.generation;
    SEAT_CHECK(generation && m.phase == SEAT_QUIESCING && !cons_episode_active(), "takeover precedes Corvus attachment");
    SEAT_CHECK(proc_seat_op(service, SEAT_ACK, &m) == -1, "held chord prevents acknowledgement");
    SEAT_CHECK(!proc_console_sak(), "serial cannot redirect graphical takeover");
    SEAT_CHECK(seat_test_key(service, 29, 0, 0) == 0, "ctrl release");
    SEAT_CHECK(seat_test_key(service, 56, 0, 0) == 0, "alt release");
    SEAT_CHECK(seat_test_key(service, 111, 0, 0) == 0, "delete release");
    m.generation = generation;
    SEAT_CHECK(proc_seat_op(f.owner, SEAT_ACK, &m) == -1, "only service can acknowledge");
    SEAT_CHECK(proc_seat_op(service, SEAT_ACK, &m) == 0 && cons_episode_active(), "exclusive ack opens Corvus episode");
    SEAT_CHECK(seat_test_key(service, 30, 1, 'a') == 0, "pre-frame key report");
    m.generation = generation;
    SEAT_CHECK(proc_seat_op(f.trusted, SEAT_KEY, &m) == 0 && m.length == 0, "no key before authorization frame is visible");
    SEAT_CHECK(seat_test_key(service, 30, 0, 0) == 0, "key release");
    m.generation = generation; m.length = 1; m.data[0] = 1;
    SEAT_CHECK(proc_seat_op(f.owner, SEAT_FRAME, &m) == -1, "ordinary content cannot enter trusted sink");
    SEAT_CHECK(proc_seat_op(f.trusted, SEAT_FRAME, &m) == 0, "Corvus content admitted");
    SEAT_CHECK(proc_seat_op(service, SEAT_STATUS, &m) == 0 && m.length == 1, "service sees bounded semantic frame");
    SEAT_CHECK(proc_seat_op(service, SEAT_VISIBLE, &m) == 0, "backend confirms frame visibility");
    SEAT_CHECK(seat_test_key(service, 30, 1, 'a') == 0, "secret key report");
    SEAT_CHECK(proc_seat_op(service, SEAT_STATUS, &m) == 0 && m.data[0] == 1, "service status has content, never secret queue");
    m.generation = generation;
    SEAT_CHECK(proc_seat_op(f.owner, SEAT_KEY, &m) == -1, "only Corvus reads secret");
    SEAT_CHECK(proc_seat_op(f.trusted, SEAT_KEY, &m) == 0 && m.length == 1 && m.data[0] == 'a', "Corvus consumes secret");
    SEAT_CHECK(proc_seat_op(f.trusted, SEAT_KEY, &m) == 0 && m.length == 0, "secret consumed once");
    SEAT_CHECK(seat_test_key(service, 30, 2, 'a') == 0, "the key is held: it repeats");
    m.generation = generation;
    SEAT_CHECK(proc_seat_op(f.trusted, SEAT_KEY, &m) == 0 && m.length == 0, "a held key is typed once");
    SEAT_CHECK(proc_console_episode(f.trusted, SYS_CONSOLE_EPISODE_END) == 0, "end");
    m.generation = generation;
    SEAT_CHECK(proc_seat_op(service, SEAT_RESTORED, &m) == -1, "held episode key blocks restoration");
    SEAT_CHECK(seat_test_key(service, 30, 0, 0) == 0, "episode release consumed");
    m.generation = generation;
    SEAT_CHECK(proc_seat_op(service, SEAT_RESTORED, &m) == 0 && m.phase == SEAT_NORMAL, "restore after full repaint acknowledgement");
    SEAT_CHECK(seat_test_key(service, 29, 1, 0) == 0, "second ctrl");
    SEAT_CHECK(seat_test_key(service, 56, 1, 0) == 0, "second alt");
    SEAT_CHECK(seat_test_key(service, 111, 1, 0) == 0, "second attention");
    m.generation = generation;
    SEAT_CHECK(proc_seat_op(service, SEAT_FAIL, &m) == -1, "stale failure cannot mutate new episode");
    SEAT_CHECK(proc_seat_op(service, SEAT_STATUS, &m) == 0 && m.generation > generation, "new epoch");
    SEAT_CHECK(proc_seat_op(service, SEAT_FAIL, &m) == 0 && m.phase == SEAT_FAILED, "failure closes admission");
    generation = m.generation;
    SEAT_CHECK(proc_seat_op(service, SEAT_ACK, &m) == -1, "a failed seat cannot open an episode");
    m.generation = generation;
    SEAT_CHECK(proc_seat_op(service, SEAT_RESTORED, &m) == -1, "a held chord blocks recovery");
    SEAT_CHECK(seat_test_key(service, 29, 0, 0) == 0, "ctrl up");
    SEAT_CHECK(seat_test_key(service, 56, 0, 0) == 0, "alt up");
    SEAT_CHECK(seat_test_key(service, 111, 0, 0) == 0, "delete up");
    m.generation = generation;
    SEAT_CHECK(proc_seat_op(f.owner, SEAT_RESTORED, &m) == -1, "only the service recovers a failed seat");
    m.generation = generation + 1;
    SEAT_CHECK(proc_seat_op(service, SEAT_RESTORED, &m) == -1, "a stale or forged generation cannot recover");
    m.generation = generation;
    SEAT_CHECK(proc_seat_op(service, SEAT_RESTORED, &m) == 0 && m.phase == SEAT_NORMAL,
               "a failed seat recovers once the backend restored normal output");
    SEAT_CHECK(m.generation == generation + 1, "the recovery retires the failed generation");
    generation = m.generation;
    // The second reserved chord: Delete is absent from compact keyboards.
    SEAT_CHECK(seat_test_key(service, 97, 1, 0) == 0, "right ctrl");
    SEAT_CHECK(seat_test_key(service, 100, 1, 0) == 0, "right alt");
    SEAT_CHECK(seat_test_key(service, 67, 1, 0) == 0 && proc_seat_op(service, SEAT_STATUS, &m) == 0 &&
               m.phase == SEAT_NORMAL, "F9 is not attention");
    SEAT_CHECK(seat_test_key(service, 67, 0, 0) == 0, "F9 up");
    SEAT_CHECK(seat_test_key(service, 68, 1, 0) == 0 && proc_seat_op(service, SEAT_STATUS, &m) == 0 &&
               m.phase == SEAT_QUIESCING && m.generation == generation + 1, "ctrl+alt+F10 is attention");
    SEAT_CHECK(seat_test_key(service, 97, 0, 0) == 0 && seat_test_key(service, 100, 0, 0) == 0 &&
               seat_test_key(service, 68, 0, 0) == 0, "chord up");
cleanup:
    (void)proc_test_serial_sak(1);
    proc_test_seat_reset();
    ep_teardown(&f);
    if (service) { service->state = PROC_STATE_ZOMBIE; proc_free(service); }
    TEST_ASSERT(err == NULL, err ? err : "graphical seat gates");
#undef SEAT_CHECK
}

// The authority commit and the two failure rules that are not visible from the
// happy path: a held grant redeems only after RESTORED; a failure cancels it and
// a later recovery releases nothing; and a seat failure never closes an
// episode the seat did not open (a serial episode opens while the seat is
// NORMAL -- closing it would unfreeze the console under a serial key entry).
static int seat_test_grant(struct Proc *corvus, u64 generation, u64 caps, u64 stripes, u64 session) {
    struct seat_message m;
    seat_zero(&m, sizeof(m));
    m.generation = generation; m.length = 40;
    u64 args[5] = { caps, stripes, 0, session, CAP_GRANT_FLAG_PROPAGATING };
    for (u32 i = 0; i < 5; i++)
        for (u32 j = 0; j < 8; j++) m.data[i * 8 + j] = (u8)(args[i] >> (j * 8));
    return proc_seat_op(corvus, SEAT_GRANT, &m);
}
static bool seat_test_open(struct Proc *service, struct Proc *corvus, u64 *generation) {
    struct seat_message m;
    if (seat_test_key(service, 29, 1, 0) || seat_test_key(service, 56, 1, 0) ||
            seat_test_key(service, 68, 1, 0)) return false;
    if (seat_test_key(service, 29, 0, 0) || seat_test_key(service, 56, 0, 0) ||
            seat_test_key(service, 68, 0, 0)) return false;
    seat_zero(&m, sizeof(m));
    if (proc_seat_op(service, SEAT_STATUS, &m) != 0 || m.phase != SEAT_QUIESCING) return false;
    *generation = m.generation;
    if (proc_seat_op(service, SEAT_ACK, &m) != 0) return false;
    seat_zero(&m, sizeof(m));
    m.generation = *generation; m.length = 1; m.data[0] = 1;
    if (proc_seat_op(corvus, SEAT_FRAME, &m) != 0) return false;
    if (proc_seat_op(service, SEAT_STATUS, &m) != 0) return false;
    return proc_seat_op(service, SEAT_VISIBLE, &m) == 0;
}
void test_cons_graphical_seat_grant_and_failure(void) {
    struct ep_fixture f;
    struct Proc *service = NULL, *requester = NULL, *second = NULL;
    const char *err = NULL;
    struct seat_message m;
    u64 generation = 0;
    proc_test_seat_reset();
    cap_pending_drop_all();
    bool setup = ep_setup(&f, true, true);
    service = proc_alloc();
    requester = proc_alloc();
    second = proc_alloc();
#define SEAT_CHECK(test, why) do { if (!(test)) { err = why; goto cleanup; } } while (0)
    SEAT_CHECK(setup && service && requester && second, "seat fixture");
    service->state = PROC_STATE_ALIVE;
    proc_test_link(requester);   // a grant is made out only to a Proc of the table
    proc_test_link(second);
    f.trusted->caps |= CAP_GRANT_CLEARANCE;
    SEAT_CHECK(proc_set_seat_service(service) == 0, "service");
    u64 stripes = proc_stripes(requester);

    // (1) The commit: held until RESTORED, then exactly once.
    SEAT_CHECK(seat_test_open(service, f.trusted, &generation), "episode one opens");
    SEAT_CHECK(seat_test_grant(f.owner, generation, CAP_DAC_OVERRIDE, stripes, 0x2A1) == -1,
               "only Corvus publishes a grant");
    SEAT_CHECK(seat_test_grant(f.trusted, generation, CAP_DAC_OVERRIDE, stripes, 0x2A1) == 0, "grant published held");
    SEAT_CHECK(seat_test_grant(f.trusted, generation, CAP_CHOWN, stripes, 0x2A2) == -1, "one grant per episode");
    SEAT_CHECK(cap_redeem_grant_for_writer(requester, CAP_DAC_OVERRIDE) == -1, "no authority while the scene is up");
    SEAT_CHECK(proc_console_episode(f.trusted, SYS_CONSOLE_EPISODE_END) == 0, "end");
    SEAT_CHECK(cap_redeem_grant_for_writer(requester, CAP_DAC_OVERRIDE) == -1, "no authority while restoring");
    m.generation = generation;
    SEAT_CHECK(proc_seat_op(service, SEAT_RESTORED, &m) == 0 && m.phase == SEAT_NORMAL, "restored");
    SEAT_CHECK(m.generation == generation, "a commit keeps its generation: Corvus reads that as committed");
    SEAT_CHECK(cap_redeem_grant_for_writer(requester, CAP_DAC_OVERRIDE) == (long)CAP_USE_WRITE_LEN,
               "restoration commits the grant");

    // (2) Failure cancels; the recovery that follows releases nothing. A
    //     FRESH requester: the first is a legate now, and a nested redeem is
    //     refused for that reason alone, which would satisfy the assertion
    //     below without the cancellation ever being exercised.
    stripes = proc_stripes(second);
    SEAT_CHECK(seat_test_open(service, f.trusted, &generation), "episode two opens");
    SEAT_CHECK(seat_test_grant(f.trusted, generation, CAP_DAC_OVERRIDE, stripes, 0x2A3) == 0, "second grant held");
    m.generation = generation;
    SEAT_CHECK(proc_seat_op(service, SEAT_FAIL, &m) == 0 && m.phase == SEAT_FAILED, "fail");
    SEAT_CHECK(!cons_episode_active(), "failing an exclusive seat closes ITS episode");
    SEAT_CHECK(cap_pending_count() == 0, "failure cancelled the held grant");
    m.generation = generation;
    SEAT_CHECK(proc_seat_op(service, SEAT_RESTORED, &m) == 0 && m.phase == SEAT_NORMAL, "recovered");
    SEAT_CHECK(cap_redeem_grant_for_writer(second, CAP_DAC_OVERRIDE) == -1, "recovery confers nothing");

    // (3) A NORMAL-phase seat failure leaves a SERIAL episode alone.
    SEAT_CHECK(proc_console_sak() && cons_episode_active(), "serial episode opens while the seat is NORMAL");
    SEAT_CHECK(proc_seat_op(service, SEAT_STATUS, &m) == 0, "the live generation");
    SEAT_CHECK(proc_seat_op(service, SEAT_FAIL, &m) == 0 && m.phase == SEAT_FAILED, "seat fails underneath it");
    SEAT_CHECK(cons_episode_active(), "a seat failure must not close a serial episode");
    SEAT_CHECK(proc_console_episode(f.trusted, SYS_CONSOLE_EPISODE_END) == 0 && !cons_episode_active(),
               "Corvus still ends its own serial episode");
    SEAT_CHECK(proc_seat_op(service, SEAT_STATUS, &m) == 0 && m.phase == SEAT_FAILED,
               "a serial END does not move the seat");
cleanup:
    cap_pending_drop_all();
    proc_test_seat_reset();
    ep_teardown(&f);
    if (service) { service->state = PROC_STATE_ZOMBIE; proc_free(service); }
    if (requester) { proc_test_unlink(requester); requester->state = PROC_STATE_ZOMBIE; proc_free(requester); }
    if (second) { proc_test_unlink(second); second->state = PROC_STATE_ZOMBIE; proc_free(second); }
    TEST_ASSERT(err == NULL, err ? err : "graphical seat grant and failure");
#undef SEAT_CHECK
}

// The edges no gate can reach in bounded time: every non-resting phase carries
// a deadline, an expired one FAILS the seat at the next op whoever issues it,
// and the two seat Procs dying mid-episode go through the REAL ZOMBIE
// chokepoint. Each failure closes the seat's own episode, and a dead client's
// slot is free again once the service has recovered.
enum { EPD_ROLE_SEAT_CLIENT = 3, EPD_ROLE_SEAT_SERVICE = 4 };
static struct Proc *volatile g_seat_child;

static void seat_child(void *arg) {
    int role = (int)(long)arg;
    struct Proc *me = current_thread()->proc;
    int rc = role == EPD_ROLE_SEAT_SERVICE ? proc_set_seat_service(me)
                                           : proc_set_seat_client(me);
    __atomic_store_n(&g_seat_child, me, __ATOMIC_RELEASE);
    // A parent that gave up waiting has already written 2: never overwrite it,
    // or this child waits for a second 2 that is not coming.
    int unset = 0;
    (void)__atomic_compare_exchange_n(&g_epd_state, &unset, rc == 0 ? 1 : -1, false,
                                      __ATOMIC_RELEASE, __ATOMIC_ACQUIRE);
    TEST_YIELD_UNTIL_PROC(__atomic_load_n(&g_epd_state, __ATOMIC_ACQUIRE) == 2);
    exits("ok");
}

static bool seat_test_chord(struct Proc *service, u64 *generation) {
    struct seat_message m;
    if (seat_test_key(service, 29, 1, 0) || seat_test_key(service, 56, 1, 0) ||
            seat_test_key(service, 68, 1, 0)) return false;
    if (seat_test_key(service, 29, 0, 0) || seat_test_key(service, 56, 0, 0) ||
            seat_test_key(service, 68, 0, 0)) return false;
    seat_zero(&m, sizeof(m));
    if (proc_seat_op(service, SEAT_STATUS, &m) != 0 || m.phase != SEAT_QUIESCING) return false;
    *generation = m.generation;
    return true;
}

static bool seat_test_recover(struct Proc *service, u64 generation) {
    struct seat_message m;
    seat_zero(&m, sizeof(m));
    m.generation = generation;
    return proc_seat_op(service, SEAT_RESTORED, &m) == 0 && m.phase == SEAT_NORMAL;
}

void test_cons_graphical_seat_deadline_and_death(void) {
    struct ep_fixture f;
    struct Proc *service = NULL;
    const char *err = NULL;
    struct seat_message m;
    u64 generation = 0;
    int pid = -1;
    proc_test_seat_reset();
    bool setup = ep_setup(&f, true, true);
    service = proc_alloc();
#define SEAT_CHECK(test, why) do { if (!(test)) { err = why; goto cleanup; } } while (0)
    SEAT_CHECK(setup && service, "seat fixture");
    SEAT_CHECK(proc_set_seat_service(service) == 0, "service");

    // (1) QUIESCING: a takeover the backend never acknowledges.
    SEAT_CHECK(seat_test_chord(service, &generation), "chord");
    proc_test_seat_expire();
    seat_zero(&m, sizeof(m));
    m.generation = generation;
    SEAT_CHECK(proc_seat_op(service, SEAT_ACK, &m) == -1 && !cons_episode_active(),
               "an expired quiesce cannot be acknowledged");
    SEAT_CHECK(proc_seat_op(service, SEAT_STATUS, &m) == 0 && m.phase == SEAT_FAILED,
               "an expired quiesce fails the seat");
    SEAT_CHECK(seat_test_recover(service, generation), "recovered from the quiesce timeout");

    // (2) EXCLUSIVE: a prompt left open. Corvus is the one that notices, and
    //     the queued secret is gone before anyone can read it.
    SEAT_CHECK(seat_test_open(service, f.trusted, &generation) && cons_episode_active(), "episode opens");
    SEAT_CHECK(seat_test_key(service, 30, 1, 's') == 0 && seat_test_key(service, 30, 0, 0) == 0,
               "a secret is queued");
    proc_test_seat_expire();
    seat_zero(&m, sizeof(m));
    m.generation = generation;
    SEAT_CHECK(proc_seat_op(f.trusted, SEAT_KEY, &m) == -1, "an expired episode yields no key");
    SEAT_CHECK(!cons_episode_active(), "the expiry closed the seat's episode");
    SEAT_CHECK(proc_seat_op(service, SEAT_STATUS, &m) == 0 && m.phase == SEAT_FAILED, "and failed the seat");
    SEAT_CHECK(seat_test_recover(service, generation), "recovered from the prompt timeout");
    SEAT_CHECK(seat_test_open(service, f.trusted, &generation), "the next episode opens");
    seat_zero(&m, sizeof(m));
    m.generation = generation;
    SEAT_CHECK(proc_seat_op(f.trusted, SEAT_KEY, &m) == 0 && m.length == 0,
               "the expired episode's secret did not survive into the next");

    // (3) RESTORING: a backend that never reports the repaint.
    SEAT_CHECK(proc_console_episode(f.trusted, SYS_CONSOLE_EPISODE_END) == 0, "end");
    SEAT_CHECK(proc_seat_op(service, SEAT_STATUS, &m) == 0 && m.phase == SEAT_RESTORING, "restoring");
    proc_test_seat_expire();
    SEAT_CHECK(proc_seat_op(service, SEAT_STATUS, &m) == 0 && m.phase == SEAT_FAILED,
               "an expired restore fails the seat");
    SEAT_CHECK(seat_test_recover(service, generation), "recovered from the restore timeout");

    // (4) The CLIENT dies mid-episode, through the real chokepoint.
    g_epd_state = 0;
    g_seat_child = NULL;
    pid = rfork(RFPROC, seat_child, (void *)(long)EPD_ROLE_SEAT_CLIENT);
    SEAT_CHECK(pid > 0, "rfork(client child)");
    TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_epd_state, __ATOMIC_ACQUIRE) != 0);
    SEAT_CHECK(g_epd_state == 1, "the child bound as the seat client");
    seat_zero(&m, sizeof(m));
    SEAT_CHECK(proc_seat_op(service, SEAT_CLIENT, &m) == 0 && m.code == (u32)pid, "the service sees it");
    SEAT_CHECK(seat_test_open(service, f.trusted, &generation) && cons_episode_active(), "episode over a live client");
    __atomic_store_n(&g_epd_state, 2, __ATOMIC_RELEASE);
    SEAT_CHECK(epd_reap(pid) == pid, "reaped the client child");
    pid = -1;
    SEAT_CHECK(proc_seat_op(service, SEAT_STATUS, &m) == 0 && m.phase == SEAT_FAILED,
               "the client's death failed the episode");
    SEAT_CHECK(!cons_episode_active(), "and closed it");
    seat_zero(&m, sizeof(m));
    SEAT_CHECK(proc_seat_op(service, SEAT_CLIENT, &m) == 0 && m.sequence == 0 && m.code == 0,
               "no dangling client");
    SEAT_CHECK(proc_set_seat_client(f.owner) == -1, "no client binds a failed seat");
    SEAT_CHECK(seat_test_recover(service, generation), "recovered from the client's death");
    SEAT_CHECK(proc_set_seat_client(f.owner) == 0, "a replacement client binds once the seat is NORMAL");
cleanup:
    if (pid > 0) { __atomic_store_n(&g_epd_state, 2, __ATOMIC_RELEASE); (void)epd_reap(pid); }
    proc_test_seat_reset();
    ep_teardown(&f);
    if (service) { service->state = PROC_STATE_ZOMBIE; proc_free(service); }
    TEST_ASSERT(err == NULL, err ? err : "graphical seat deadline and death");
#undef SEAT_CHECK
}

// A takeover behind a GPU backlog: the service renews the quiesce deadline while
// its engine still retires work. Only the service, only its own generation, only
// while QUIESCING, never past the chord's limit, and never an expired quiesce.
void test_cons_graphical_seat_renew(void) {
    struct ep_fixture f;
    struct Proc *service = NULL;
    const char *err = NULL;
    struct seat_message m;
    u64 generation = 0, limit = 0, d0 = 0, d1 = 0, near = 0, after = 0;
    proc_test_seat_reset();
    bool setup = ep_setup(&f, true, true);
    service = proc_alloc();
#define SEAT_CHECK(test, why) do { if (!(test)) { err = why; goto cleanup; } } while (0)
    SEAT_CHECK(setup && service, "seat fixture");
    SEAT_CHECK(proc_set_seat_service(service) == 0, "service");
    SEAT_CHECK(seat_test_chord(service, &generation), "chord");
    d0 = proc_test_seat_deadline(&limit);
    SEAT_CHECK(d0 != 0 && limit > d0 && limit - d0 == SEAT_QUIESCE_LIMIT_NS - SEAT_QUIESCE_NS,
               "the chord sets the deadline and the limit");

    seat_zero(&m, sizeof(m));
    m.generation = generation;
    SEAT_CHECK(proc_seat_op(service, SEAT_RENEW, &m) == 0 && m.phase == SEAT_QUIESCING, "the service renews");
    after = timer_now_ns();
    d1 = proc_test_seat_deadline(NULL);
    SEAT_CHECK(d1 >= d0 && d1 <= after + SEAT_QUIESCE_NS && d1 < limit,
               "a renewal moves the deadline on by one window, short of the limit");

    seat_zero(&m, sizeof(m));
    m.generation = generation;
    SEAT_CHECK(proc_seat_op(f.trusted, SEAT_RENEW, &m) == -1, "Corvus cannot renew");
    seat_zero(&m, sizeof(m));
    m.generation = generation + 1;
    SEAT_CHECK(proc_seat_op(service, SEAT_RENEW, &m) == -1, "another generation cannot be renewed");
    SEAT_CHECK(proc_test_seat_deadline(NULL) == d1, "refused renewals leave the deadline");

    // Capped: a limit one second out takes the deadline no further than it.
    near = timer_now_ns() + 1000000000ull;
    proc_test_seat_limit(near);
    seat_zero(&m, sizeof(m));
    m.generation = generation;
    SEAT_CHECK(proc_seat_op(service, SEAT_RENEW, &m) == 0 && proc_test_seat_deadline(NULL) == near,
               "a renewal stops at the limit");
    // Spent: a limit in the past refuses, and the deadline stays.
    proc_test_seat_limit(1);
    seat_zero(&m, sizeof(m));
    m.generation = generation;
    SEAT_CHECK(proc_seat_op(service, SEAT_RENEW, &m) == -1 && proc_test_seat_deadline(NULL) == near,
               "a spent limit refuses the renewal");
    // Expired: the op fails the seat first, so a renewal cannot revive it.
    proc_test_seat_limit(timer_now_ns() + SEAT_QUIESCE_LIMIT_NS);
    proc_test_seat_expire();
    seat_zero(&m, sizeof(m));
    m.generation = generation;
    SEAT_CHECK(proc_seat_op(service, SEAT_RENEW, &m) == -1, "an expired quiesce is not renewed");
    SEAT_CHECK(proc_seat_op(service, SEAT_STATUS, &m) == 0 && m.phase == SEAT_FAILED,
               "the expiry failed the seat");
    SEAT_CHECK(seat_test_recover(service, generation), "recovered");

    // Not QUIESCING: an open episode is not a takeover.
    SEAT_CHECK(seat_test_open(service, f.trusted, &generation) && cons_episode_active(), "episode opens");
    seat_zero(&m, sizeof(m));
    m.generation = generation;
    SEAT_CHECK(proc_seat_op(service, SEAT_RENEW, &m) == -1, "an exclusive seat is not renewed");
cleanup:
    proc_test_seat_reset();
    ep_teardown(&f);
    if (service) { service->state = PROC_STATE_ZOMBIE; proc_free(service); }
    TEST_ASSERT(err == NULL, err ? err : "graphical seat renew");
#undef SEAT_CHECK
}

// What Corvus reads from SEAT_QUERY: the medium, or ~0u when the query is refused.
static u32 seat_test_medium(struct Proc *corvus, u32 *phase) {
    struct seat_message m;
    seat_zero(&m, sizeof(m));
    if (proc_seat_op(corvus, SEAT_QUERY, &m) != 0) return ~0u;
    if (phase) *phase = m.phase;
    return m.code;
}

void test_cons_graphical_seat_episode_medium(void) {
    struct ep_fixture f;
    struct Proc *service = NULL;
    const char *err = NULL;
    struct seat_message m;
    u64 generation = 0;
    u32 phase = ~0u;
    proc_test_seat_reset();
    bool setup = ep_setup(&f, true, true);
    service = proc_alloc();
#define SEAT_CHECK(test, why) do { if (!(test)) { err = why; goto cleanup; } } while (0)
    SEAT_CHECK(setup && service, "seat fixture");
    service->state = PROC_STATE_ALIVE;
    SEAT_CHECK(proc_set_seat_service(service) == 0, "service");
    (void)proc_test_serial_sak(1);
    SEAT_CHECK(seat_test_medium(f.trusted, &phase) == SEAT_MEDIUM_NONE && phase == SEAT_NORMAL, "idle: no episode");
    SEAT_CHECK(seat_test_medium(f.owner, NULL) == ~0u, "only Corvus asks");

    // SEAT_FAIL needs a live generation, and only a chord moves one off zero.
    SEAT_CHECK(seat_test_chord(service, &generation), "a chord gives the seat a generation");
    seat_zero(&m, sizeof(m));
    m.generation = generation;
    SEAT_CHECK(proc_seat_op(service, SEAT_FAIL, &m) == 0 && seat_test_recover(service, generation), "back to NORMAL");

    // NORMAL with an episode is serial: the positive control for the window
    // below, one variable away. A failure leaves a serial episode open, so
    // FAILED reads serial too, and the medium cannot be read off the phase.
    SEAT_CHECK(proc_console_sak() && cons_episode_active(), "serial episode");
    SEAT_CHECK(seat_test_medium(f.trusted, &phase) == SEAT_MEDIUM_SERIAL && phase == SEAT_NORMAL, "NORMAL reads serial");
    SEAT_CHECK(proc_seat_op(service, SEAT_STATUS, &m) == 0, "the live generation");
    SEAT_CHECK(proc_seat_op(service, SEAT_FAIL, &m) == 0 && cons_episode_active(), "a failure spares a serial episode");
    SEAT_CHECK(seat_test_medium(f.trusted, &phase) == SEAT_MEDIUM_SERIAL && phase == SEAT_FAILED, "FAILED reads serial");
    SEAT_CHECK(proc_console_episode(f.trusted, SYS_CONSOLE_EPISODE_END) == 0, "the serial episode ends");
    SEAT_CHECK(proc_seat_op(service, SEAT_STATUS, &m) == 0 && seat_test_recover(service, m.generation), "the seat recovers");
    SEAT_CHECK(seat_test_medium(f.trusted, NULL) == SEAT_MEDIUM_NONE, "END leaves no episode");

    // A graphical episode, and QUERY's code no longer shares the mask length.
    SEAT_CHECK(seat_test_open(service, f.trusted, &generation), "graphical episode");
    SEAT_CHECK(seat_test_medium(f.trusted, &phase) == SEAT_MEDIUM_GRAPHICAL && phase == SEAT_EXCLUSIVE, "EXCLUSIVE reads graphical");
    seat_zero(&m, sizeof(m));
    m.generation = generation; m.value = 5;
    SEAT_CHECK(proc_seat_op(f.trusted, SEAT_MASK, &m) == 0, "mask");
    SEAT_CHECK(seat_test_medium(f.trusted, NULL) == SEAT_MEDIUM_GRAPHICAL, "the mask length does not reach QUERY");
    seat_zero(&m, sizeof(m));
    SEAT_CHECK(proc_seat_op(service, SEAT_STATUS, &m) == 0 && m.code == 5, "STATUS keeps the mask length");

    // The window: a seat back at NORMAL before Corvus asks. A phase-only reader
    // would prompt here on a console nothing has frozen.
    seat_zero(&m, sizeof(m));
    m.generation = generation;
    SEAT_CHECK(proc_seat_op(service, SEAT_FAIL, &m) == 0 && !cons_episode_active(), "the failure closes the seat's episode");
    SEAT_CHECK(seat_test_medium(f.trusted, NULL) == SEAT_MEDIUM_NONE, "FAILED with no episode reads none");
    SEAT_CHECK(seat_test_recover(service, generation), "the service restores at once");
    SEAT_CHECK(seat_test_medium(f.trusted, &phase) == SEAT_MEDIUM_NONE && phase == SEAT_NORMAL,
               "NORMAL with no episode reads none, not serial");

    // An episode that ended properly is no episode, while the seat restores.
    SEAT_CHECK(seat_test_open(service, f.trusted, &generation), "second graphical episode");
    SEAT_CHECK(proc_console_episode(f.trusted, SYS_CONSOLE_EPISODE_END) == 0, "END");
    SEAT_CHECK(seat_test_medium(f.trusted, &phase) == SEAT_MEDIUM_NONE && phase == SEAT_RESTORING, "RESTORING reads none");
cleanup:
    (void)proc_test_serial_sak(1);
    proc_test_seat_reset();
    ep_teardown(&f);
    if (service) { service->state = PROC_STATE_ZOMBIE; proc_free(service); }
    TEST_ASSERT(err == NULL, err ? err : "graphical seat episode medium");
#undef SEAT_CHECK
}

// The SERVICE dies mid-episode: the episode closes, the seat is NORMAL with no
// owner, and nothing a survivor holds can drive it (the ops are service-gated).
void test_cons_graphical_seat_service_death(void) {
    struct ep_fixture f;
    const char *err = NULL;
    struct seat_message m;
    u64 generation = 0;
    int pid = -1;
    proc_test_seat_reset();
    bool setup = ep_setup(&f, true, true);
#define SEAT_CHECK(test, why) do { if (!(test)) { err = why; goto cleanup; } } while (0)
    SEAT_CHECK(setup, "seat fixture");
    g_epd_state = 0;
    g_seat_child = NULL;
    pid = rfork(RFPROC, seat_child, (void *)(long)EPD_ROLE_SEAT_SERVICE);
    SEAT_CHECK(pid > 0, "rfork(service child)");
    TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_epd_state, __ATOMIC_ACQUIRE) != 0);
    struct Proc *service = __atomic_load_n(&g_seat_child, __ATOMIC_ACQUIRE);
    SEAT_CHECK(g_epd_state == 1 && service && proc_is_seat_service(service), "the child bound as the service");
    SEAT_CHECK(proc_set_seat_client(f.owner) == 0, "a live compositor holds the client slot");
    (void)proc_test_serial_sak(1);
    // Control, one variable away: a FAILED seat whose service LIVES still
    // refuses the serial BREAK -- it recovers through RESTORED -- so the
    // BREAK below opens because the service died, not because FAILED stopped
    // mattering.
    SEAT_CHECK(seat_test_open(service, f.trusted, &generation) && cons_episode_active(), "first episode");
    seat_zero(&m, sizeof(m));
    m.generation = generation;
    SEAT_CHECK(proc_seat_op(service, SEAT_FAIL, &m) == 0 && m.phase == SEAT_FAILED, "the live service fails it");
    SEAT_CHECK(!proc_console_sak() && !cons_episode_active(),
               "control: serial cannot take over a failed seat whose service lives");
    m.generation = generation;
    SEAT_CHECK(proc_seat_op(service, SEAT_RESTORED, &m) == 0 && m.phase == SEAT_NORMAL, "the live service restores it");
    SEAT_CHECK(seat_test_open(service, f.trusted, &generation) && cons_episode_active(), "episode over a live service");
    __atomic_store_n(&g_epd_state, 2, __ATOMIC_RELEASE);
    SEAT_CHECK(epd_reap(pid) == pid, "reaped the service child");
    pid = -1;
    SEAT_CHECK(!cons_episode_active(), "the service's death closed its episode");
    seat_zero(&m, sizeof(m));
    SEAT_CHECK(proc_seat_op(f.trusted, SEAT_QUERY, &m) == 0 && m.phase == SEAT_NORMAL,
               "the service's death ends the seat: Corvus reads NORMAL");
    SEAT_CHECK(m.code == SEAT_MEDIUM_NONE, "and no episode: a note still in flight prompts nowhere");
    SEAT_CHECK(proc_seat_op(f.trusted, SEAT_RESTORED, &m) == -1 && proc_seat_op(f.owner, SEAT_RESTORED, &m) == -1,
               "no survivor speaks for the dead service");
    SEAT_CHECK(proc_console_sak() && cons_episode_active(),
               "the serial BREAK reaches the console with the service dead and its client alive");
    SEAT_CHECK(seat_test_medium(f.trusted, NULL) == SEAT_MEDIUM_SERIAL, "and Corvus reads serial");
    SEAT_CHECK(proc_console_episode(f.trusted, SYS_CONSOLE_EPISODE_END) == 0, "the serial episode ends");
cleanup:
    if (pid > 0) { __atomic_store_n(&g_epd_state, 2, __ATOMIC_RELEASE); (void)epd_reap(pid); }
    (void)proc_test_serial_sak(1);
    proc_test_seat_reset();
    ep_teardown(&f);
    TEST_ASSERT(err == NULL, err ? err : "graphical seat service death");
#undef SEAT_CHECK
}

// A service Proc that exits through the real chokepoint when told to. Binding it
// again after a death is the proof that the role did not dangle.
static int seat_test_spawn_service(struct Proc **service) {
    *service = NULL;
    g_epd_state = 0;
    g_seat_child = NULL;
    int pid = rfork(RFPROC, seat_child, (void *)(long)EPD_ROLE_SEAT_SERVICE);
    if (pid <= 0) return pid;
    TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_epd_state, __ATOMIC_ACQUIRE) != 0);
    if (g_epd_state == 1) *service = __atomic_load_n(&g_seat_child, __ATOMIC_ACQUIRE);
    return pid;
}

// The service dies with authority in flight, per phase. A commit keeps Corvus's
// generation and a death moves it, which is all that tells Corvus's post-END poll
// they apart; the control below is the same fixture with the service alive.
void test_cons_graphical_seat_service_death_grant(void) {
    struct ep_fixture f;
    struct Proc *service = NULL, *committed = NULL, *requester = NULL;
    const char *err = NULL;
    struct seat_message m;
    u64 generation = 0;
    int pid = -1;
    proc_test_seat_reset();
    cap_pending_drop_all();
    bool setup = ep_setup(&f, true, true);
    committed = proc_alloc();
    requester = proc_alloc();
#define SEAT_CHECK(test, why) do { if (!(test)) { err = why; goto cleanup; } } while (0)
#define SEAT_KILL() do { \
        __atomic_store_n(&g_epd_state, 2, __ATOMIC_RELEASE); \
        SEAT_CHECK(epd_reap(pid) == pid, "reaped the service child"); \
        pid = -1; \
    } while (0)
    SEAT_CHECK(setup && committed && requester, "seat fixture");
    proc_test_link(committed);
    proc_test_link(requester);
    f.trusted->caps |= CAP_GRANT_CLEARANCE;
    (void)proc_test_serial_sak(1);
    u64 stripes = proc_stripes(requester);

    pid = seat_test_spawn_service(&service);
    SEAT_CHECK(pid > 0 && service, "the first service binds");
    SEAT_CHECK(seat_test_open(service, f.trusted, &generation), "control: the episode opens");
    SEAT_CHECK(seat_test_grant(f.trusted, generation, CAP_DAC_OVERRIDE, proc_stripes(committed), 0x2B1) == 0,
               "control: the grant is held");
    SEAT_CHECK(proc_console_episode(f.trusted, SYS_CONSOLE_EPISODE_END) == 0 && seat_test_recover(service, generation),
               "control: the live service restores");
    seat_zero(&m, sizeof(m));
    SEAT_CHECK(proc_seat_op(f.trusted, SEAT_QUERY, &m) == 0 && m.phase == SEAT_NORMAL && m.generation == generation,
               "control: Corvus reads NORMAL at its generation");
    SEAT_CHECK(cap_redeem_grant_for_writer(committed, CAP_DAC_OVERRIDE) == (long)CAP_USE_WRITE_LEN,
               "control: that restoration committed the grant");

    // The requester ends while its grant is held. The restoration finds nobody to release
    // it to and fails the seat, so what Corvus polls for never comes at its generation.
    SEAT_CHECK(seat_test_open(service, f.trusted, &generation), "an episode for a requester that ends");
    SEAT_CHECK(seat_test_grant(f.trusted, generation, CAP_DAC_OVERRIDE, stripes, 0x2B4) == 0 && cap_pending_count() == 1,
               "its grant is held");
    SEAT_CHECK(proc_console_episode(f.trusted, SYS_CONSOLE_EPISODE_END) == 0, "END of its episode");
    requester->state = PROC_STATE_ZOMBIE;
    bool committed_to_nobody = seat_test_recover(service, generation);
    seat_zero(&m, sizeof(m));
    bool said = proc_seat_op(f.trusted, SEAT_QUERY, &m) == 0 && m.phase == SEAT_FAILED && m.generation == generation;
    bool again = seat_test_recover(service, generation);
    requester->state = PROC_STATE_ALIVE;
    cap_pending_drop_all();
    SEAT_CHECK(!committed_to_nobody && said, "the restoration commits nothing and says FAILED");
    seat_zero(&m, sizeof(m));
    SEAT_CHECK(again && proc_seat_op(f.trusted, SEAT_QUERY, &m) == 0 && m.phase == SEAT_NORMAL &&
               m.generation != generation, "the next one ends the failure at a moved generation");

    // RESTORING: Corvus has sent END and is polling for the commit.
    SEAT_CHECK(seat_test_open(service, f.trusted, &generation), "the next episode opens");
    SEAT_CHECK(seat_test_grant(f.trusted, generation, CAP_DAC_OVERRIDE, stripes, 0x2B2) == 0 && cap_pending_count() == 1,
               "a grant is held");
    SEAT_CHECK(proc_console_episode(f.trusted, SYS_CONSOLE_EPISODE_END) == 0, "END");
    SEAT_KILL();
    SEAT_CHECK(cap_pending_count() == 0, "the service's death in RESTORING cancels the held grant");
    SEAT_CHECK(cap_redeem_grant_for_writer(requester, CAP_DAC_OVERRIDE) == -1, "and it never redeems");
    seat_zero(&m, sizeof(m));
    SEAT_CHECK(proc_seat_op(f.trusted, SEAT_QUERY, &m) == 0 && m.phase == SEAT_NORMAL, "Corvus reads NORMAL");
    SEAT_CHECK(m.generation != generation, "at a moved generation, so it does not report a commit");

    // EXCLUSIVE: the prompt is up.
    pid = seat_test_spawn_service(&service);
    SEAT_CHECK(pid > 0 && service, "the dead service's role did not dangle");
    SEAT_CHECK(seat_test_open(service, f.trusted, &generation) && cons_episode_active(), "episode under a new service");
    SEAT_CHECK(seat_test_grant(f.trusted, generation, CAP_DAC_OVERRIDE, stripes, 0x2B3) == 0 && cap_pending_count() == 1,
               "a grant is held again");
    SEAT_KILL();
    SEAT_CHECK(cap_pending_count() == 0, "the service's death in EXCLUSIVE cancels the held grant");
    SEAT_CHECK(cap_redeem_grant_for_writer(requester, CAP_DAC_OVERRIDE) == -1, "and that one never redeems");
    SEAT_CHECK(!cons_episode_active(), "it closes the seat's episode");
    SEAT_CHECK(seat_test_medium(f.trusted, NULL) == SEAT_MEDIUM_NONE, "and Corvus reads no episode");

    // NORMAL under a serial episode, which the service's death does not own.
    pid = seat_test_spawn_service(&service);
    SEAT_CHECK(pid > 0 && service, "a third service binds");
    SEAT_CHECK(proc_console_sak() && cons_episode_active(), "a serial episode opens");
    SEAT_KILL();
    SEAT_CHECK(cons_episode_active(), "the service's death spares a serial episode");
    SEAT_CHECK(seat_test_medium(f.trusted, NULL) == SEAT_MEDIUM_SERIAL, "and Corvus still reads serial");
    SEAT_CHECK(proc_console_episode(f.trusted, SYS_CONSOLE_EPISODE_END) == 0, "Corvus ends it");
cleanup:
    if (pid > 0) { __atomic_store_n(&g_epd_state, 2, __ATOMIC_RELEASE); (void)epd_reap(pid); }
    (void)proc_test_serial_sak(1);
    cap_pending_drop_all();
    proc_test_seat_reset();
    ep_teardown(&f);
    if (committed) { proc_test_unlink(committed); committed->state = PROC_STATE_ZOMBIE; proc_free(committed); }
    if (requester) { proc_test_unlink(requester); requester->state = PROC_STATE_ZOMBIE; proc_free(requester); }
    TEST_ASSERT(err == NULL, err ? err : "graphical seat service death with a grant");
#undef SEAT_KILL
#undef SEAT_CHECK
}

// =============================================================================
// signal(7)'s list (ARCH 8.8.3). The console's read and write are waits a
// listed Linux call reaches. A caught note ends a Linux caller's wait with
// -T_E_INTR: on the read side the data wait, the reader slot and the episode
// park at either way in; on the write side the episode park, the writer role
// and the ring-room wait, where a write the note ends after some bytes went
// out returns the count. A native reader rides the note out. Each leg releases
// what it holds before it is judged.
// =============================================================================

static u8 g_ccr_buf[4];

static long ccr_read(void *arg) {
    (void)arg;
    return cons_input_read(g_ccr_buf, (long)sizeof(g_ccr_buf));
}

static void ccr_feed(void *arg) {
    (void)arg;
    (void)cons_rx_input((u8)'z', false);
}

void test_cons_caught_note_ends_read(void) {
    cons_test_reset();
    struct Proc *lin = test_caught_proc(true);
    struct test_caught_leg leg = test_caught_run(lin, ccr_read, NULL, ccr_feed, NULL, false);
    bool slot_held = cons_test_reader_busy();
    test_caught_proc_free(lin, &leg);
    cons_test_reset();
    struct Proc *nat = test_caught_proc(false);
    struct test_caught_leg ctl = test_caught_run(nat, ccr_read, NULL, ccr_feed, NULL, false);
    test_caught_proc_free(nat, &ctl);
    cons_test_reset();

    TEST_ASSERT(lin != NULL && nat != NULL, "the Linux and the native Proc");
    TEST_ASSERT(leg.parked && leg.posted && leg.joined,
        "the Linux reader waited for input, the note posted, the read returned");
    TEST_ASSERT(leg.on_post, "a caught note ends a Linux console read (ARCH 8.8.3)");
    TEST_EXPECT_EQ(leg.rc, -(long)T_E_INTR, "EINTR, not 0 (EOF to a Linux reader)");
    TEST_ASSERT(!slot_held, "the interrupted read released the reader slot");
    TEST_ASSERT(ctl.parked && ctl.posted && ctl.joined,
        "control: the native reader waited, the note posted, the read returned");
    TEST_ASSERT(ctl.rode_out, "control: woken with the note pending, the native reader slept again");
    TEST_EXPECT_EQ(ctl.rc, 1L, "control: the native read ends on the fed byte");
}

static void cce_end_and_feed(void *arg) {
    (void)arg;
    (void)cons_episode_end();
    (void)cons_rx_input((u8)'z', false);
}

// The reader is waiting for data when the episode begins: it vacates the slot
// and parks on the episode list.
static bool cce_begin(void *arg) {
    (void)arg;
    cons_test_sak_dispatch();
    if (!cons_episode_active()) return false;
    TEST_YIELD_UNTIL_SOFT(cons_test_episode_parked() == 1u && !cons_test_reader_busy());
    return cons_test_episode_parked() == 1u && !cons_test_reader_busy();
}

void test_cons_caught_note_ends_frozen_read(void) {
    // At the door: a non-attached reader that starts while an episode is open.
    struct ep_fixture f;
    TEST_ASSERT(ep_setup(&f, false, true), "fixture (armed)");
    cons_test_sak_dispatch();
    bool began = cons_episode_active();
    struct Proc *p1 = test_caught_proc(true);
    struct test_caught_leg door = test_caught_run(began ? p1 : NULL, ccr_read, NULL,
                                                  cce_end_and_feed, NULL, false);
    u32  door_parked = cons_test_episode_parked();
    bool door_slot   = cons_test_reader_busy();
    (void)cons_episode_end();
    test_caught_proc_free(p1, &door);
    ep_teardown(&f);

    // In the loop: a reader already waiting for data when the episode begins.
    struct ep_fixture g;
    bool set = ep_setup(&g, false, true);
    struct Proc *p2 = test_caught_proc(true);
    struct test_caught_leg vac = test_caught_run(set ? p2 : NULL, ccr_read, cce_begin,
                                                 cce_end_and_feed, NULL, false);
    u32  vac_parked = cons_test_episode_parked();
    bool vac_slot   = cons_test_reader_busy();
    (void)cons_episode_end();
    test_caught_proc_free(p2, &vac);
    if (set) ep_teardown(&g);

    TEST_ASSERT(began && set && p1 != NULL && p2 != NULL, "fixtures");
    TEST_ASSERT(door.parked && door.posted && door.joined,
        "door: the reader parked on the episode, the note posted, the read returned");
    TEST_ASSERT(door.on_post, "a caught note ends a frozen Linux reader's park");
    TEST_EXPECT_EQ(door.rc, -(long)T_E_INTR, "door: EINTR");
    TEST_EXPECT_EQ(door_parked, 0u, "door: nothing left on the episode list");
    TEST_ASSERT(!door_slot, "door: the reader never took the slot");
    TEST_ASSERT(vac.parked && vac.prepped && vac.posted && vac.joined,
        "vacate: the reader vacated onto the episode list, the note posted, the read returned");
    TEST_ASSERT(vac.on_post, "a caught note ends a vacated Linux reader's park");
    TEST_EXPECT_EQ(vac.rc, -(long)T_E_INTR, "vacate: EINTR, nothing drained");
    TEST_EXPECT_EQ(vac_parked, 0u, "vacate: nothing left on the episode list");
    TEST_ASSERT(!vac_slot, "vacate: the slot stays free");
}

static void ccs_free_and_feed(void *arg) {
    (void)arg;
    cons_test_set_reader_busy(false);      // wakes the slot's waiters
    (void)cons_rx_input((u8)'z', false);
}

void test_cons_caught_note_ends_slot_wait(void) {
    // An ATTACHED reader during an episode waits for a busy slot, where any
    // other reader would fail BUSY.
    struct ep_fixture f;
    TEST_ASSERT(ep_setup(&f, false, true), "fixture (armed)");
    cons_test_sak_dispatch();
    bool began = cons_episode_active();
    struct Proc *p = test_caught_proc(true);
    if (p) proc_mark_console_attached(p);
    cons_test_set_reader_busy(true);
    struct test_caught_leg leg = test_caught_run(began ? p : NULL, ccr_read, NULL,
                                                 ccs_free_and_feed, NULL, false);
    bool still_held = cons_test_reader_busy();
    cons_test_set_reader_busy(false);
    (void)cons_episode_end();
    if (p && !leg.stranded) proc_revoke_console_attached(p);
    test_caught_proc_free(p, &leg);
    ep_teardown(&f);

    TEST_ASSERT(began && p != NULL, "fixture");
    TEST_ASSERT(leg.parked && leg.posted && leg.joined,
        "the attached reader waited for the slot, the note posted, the read returned");
    TEST_ASSERT(leg.on_post, "a caught note ends a Linux reader's wait for the slot");
    TEST_EXPECT_EQ(leg.rc, -(long)T_E_INTR, "EINTR");
    TEST_ASSERT(still_held, "the slot stayed its holder's: the interrupted waiter never took it");
}

// ---------------------------------------------------------------------------
// Who wakes whom on the console: each wake here is the only one that its waiter gets.
// ---------------------------------------------------------------------------

// Whoever puts bytes into the ring also starts them on their way. The step that offers them to
// the wire is the one that turns the interrupt on for the rest, so without it they lie there
// until somebody else speaks. The wire is the test's: it takes what it is offered, and nothing
// else empties the ring.
static long g_said;

static void said_echo(void) {
    cons_test_set_termios(CONS_ECHO);
    g_said = cons_rx_input((u8)' ', false) ? 1 : 0;
    cons_test_set_termios(CONS_TERMIOS_DEFAULT);
}
static void said_write(void) { g_said = cons_output_write(" ", 1); }
// The ring is full before the end of it.
static void said_long(void) {
    g_said = cons_output_write(fx_txw_fill(), (long)cons_test_tx_ring_capacity() + 1);
}
static void said_line(void) {
    u8 bytes[8];
    struct cons_diag_line l;
    cons_diag_line_init(&l, bytes, sizeof bytes);
    cons_diag_line_puts(&l, " ");
    g_said = cons_diag_line_emit(&l) ? 1 : 0;
}
static void said_surely(void) {
    u8 bytes[8];
    struct cons_diag_line l;
    cons_diag_line_init(&l, bytes, sizeof bytes);
    cons_diag_line_puts(&l, " ");
    cons_diag_line_say(&l);
    g_said = 1;
}
static struct Proc *g_said_trusted;
// Written only when the episode has said its own END, whose kick would take the byte along.
static void said_kept(void) {
    cons_test_held_hold(true);
    cons_test_sak_dispatch();
    g_said = cons_log_write(" ", 1);
    if (cons_test_held() != 1u) g_said = -1;
    (void)proc_console_episode(g_said_trusted, SYS_CONSOLE_EPISODE_END);
    uart_test_tx_sink(0u, NULL);               // counts from here
    cons_test_held_hold(false);
    TEST_YIELD_UNTIL_SOFT(cons_test_held() == 0u && cons_test_held_rests());
}

void test_cons_what_is_said_goes_out(void) {
    static const struct { void (*say)(void); const char *who; } by[] = {
        { said_echo,   "the echo of a key" },
        { said_write,  "a write" },
        { said_long,   "a write longer than the ring" },
        { said_line,   "a kernel line" },
        { said_surely, "a kernel line that waits for room" },
        { said_kept,   "a log line kept through an episode" },
    };
    enum { N = sizeof by / sizeof by[0] };
    const u32 cap = cons_test_tx_ring_capacity();
    long said[N];
    u32  left[N], sunk[N];
    u8   last[UART_TEST_TX_SUNK];
    struct ep_fixture f;
    TEST_ASSERT(ep_setup(&f, false, true), "fixture (armed)");
    g_said_trusted = f.trusted;
    txw_fill_with_spaces();
    (void)cons_kernel_flush();
    for (u32 i = 0; i < N; i++) {
        uart_test_tx_stall(true);
        uart_test_tx_sink(0u, NULL);
        uart_test_tx_takes(cap * 2u);
        g_said = -99;
        by[i].say();
        said[i] = g_said;
        left[i] = cons_test_tx_ring_count();
        sunk[i] = uart_test_tx_sunk(last, sizeof last);
        uart_test_tx_stall(false);
        cons_test_tx_ring_free(cap, true);
    }
    g_said_trusted = NULL;
    ep_teardown(&f);
    cons_settle_mgr();
    for (u32 i = 0; i < N; i++) {
        const long want = by[i].say == said_long ? (long)cap + 1 : 1;
        TEST_ASSERT(said[i] == want, by[i].who);
        TEST_ASSERT(left[i] == 0u, by[i].who);
        TEST_ASSERT(sunk[i] == (want == 1 ? 1u : (u32)sizeof last), by[i].who);
    }
}

// cons_diag_line_say keeps room for its line, and a writer that comes meanwhile waits for what
// is kept. When the line is in, its kick can empty the ring: no interrupt follows, and the
// wake that is left for the writer is that of `say` itself.
static u32  g_room_waits_before;
static bool g_room_writer_waits;

static void room_wire_goes_on(void) {
    cons_test_set_window_hook(NULL);
    uart_test_tx_takes(cons_test_tx_ring_capacity() * 2u);
}

static void room_writer_comes(void) {
    uart_test_tx_sink(1u, NULL);               // once: the line has its room now
    if (!test_dying_start(&g_txw_slot, txw_writer, NULL, /*dead_now=*/false)) return;
    TEST_YIELD_UNTIL_SOFT(cons_test_tx_room_waits() != g_room_waits_before &&
                          test_dying_parked(&g_txw_slot));
    g_room_writer_waits = cons_test_tx_room_waits() != g_room_waits_before && g_txw_ran == 1u;
}

void test_cons_line_gives_a_writer_its_room(void) {
    static const char text[] = "cons: a line";
    const u32 cap = cons_test_tx_ring_capacity(), n = sizeof text - 1u;
    u8 bytes[32];
    struct cons_diag_line l;
    cons_diag_line_init(&l, bytes, sizeof bytes);
    cons_test_reset();
    (void)cons_kernel_flush();
    txw_fill_with_spaces();
    g_txw_ran = 0;
    g_txw_ret = -999;
    g_room_writer_waits = false;
    uart_test_tx_stall(true);
    cons_test_tx_room_wait_far(TEST_FAR_NS);
    const long filled = cons_output_write(fx_txw_fill(), (long)(cap - n + 1u));
    g_room_waits_before = cons_test_tx_room_waits();
    uart_test_tx_sink(1u, room_writer_comes);
    cons_test_set_window_hook(room_wire_goes_on);
    cons_diag_line_puts(&l, text);
    cons_diag_line_say(&l);
    cons_test_set_window_hook(NULL);
    const bool came = g_txw_ran != 0u;
    if (came) TEST_YIELD_UNTIL_SOFT(g_txw_ran >= 2u);
    const u32  ran = g_txw_ran;
    const long ret = g_txw_ret;
    const u32 left = cons_test_tx_ring_count();
    uart_test_tx_stall(false);
    cons_test_tx_room_wait_far(0u);
    cons_test_tx_ring_free(cap, true);
    if (g_txw_slot.proc) {
        TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_txw_slot));
        test_dying_reap(&g_txw_slot);
    }
    cons_settle_mgr();

    TEST_EXPECT_EQ(filled, (long)(cap - n + 1u), "the ring is a byte short of the line's room");
    TEST_ASSERT(came && g_room_writer_waits, "a writer comes and waits for what is kept");
    TEST_EXPECT_EQ(ran, 2u, "the line is in and the ring empty: the writer goes on");
    TEST_EXPECT_EQ(ret, 1L, "with its byte");
    TEST_EXPECT_EQ(left, 0u, "and all is out");
}

// The manager sleeps, and who leaves it something to do wakes it: a Ctrl-C from the line, one
// that the renderer's feed holds behind a refused line, the drain's first byte, whose
// pollers the producer must not walk, a serial BREAK, and a Ctrl-C read while the input
// waits in the side queue. None of these calls its service by hand.
void test_cons_manager_is_woken(void) {
    static const u8 behind[] = { 'x', '\n', 0x03u };
    bool rested[5], raised[5], served[5];

    cons_test_reset();
    TEST_YIELD_UNTIL_SOFT(cons_test_mgr_rests());
    rested[0] = cons_test_mgr_rests();
    raised[0] = cons_rx_input(0x03u, false);
    TEST_YIELD_UNTIL_SOFT(!cons_test_intr_pending());
    served[0] = !cons_test_intr_pending();

    cons_test_reset();
    while (cons_rx_input((u8)0xAAu, false)) { }
    cons_test_set_termios(CONS_ICANON | CONS_ISIG);
    TEST_YIELD_UNTIL_SOFT(cons_test_mgr_rests());
    rested[1] = cons_test_mgr_rests();
    raised[1] = cons_feed_write(behind, (long)sizeof behind) == (long)sizeof behind;
    TEST_YIELD_UNTIL_SOFT(!cons_test_intr_pending());
    served[1] = !cons_test_intr_pending();

    cons_test_reset();
    cons_test_echo_capture(true);
    const int opened = cons_drain_open();
    struct Rendez r;
    struct poll_waiter pw;
    rendez_init(&r);
    poll_waiter_init(&pw, &r);
    const bool nothing = (cons_drain_poll(POLLIN, &pw) & POLLIN) == 0;
    TEST_YIELD_UNTIL_SOFT(cons_test_mgr_rests());
    rested[2] = cons_test_mgr_rests();
    raised[2] = opened == 0 && nothing && cons_output_write("k", 1) == 1L;
    TEST_YIELD_UNTIL_SOFT(pw.ready);
    served[2] = pw.ready;
    poll_waiter_list_unregister(&pw);
    if (opened == 0) cons_drain_close();

    cons_test_reset();
    TEST_YIELD_UNTIL_SOFT(cons_test_mgr_rests());
    rested[3] = cons_test_mgr_rests();
    raised[3] = cons_rx_input(0x00u, true);
    TEST_YIELD_UNTIL_SOFT(!cons_test_sak_pending());
    served[3] = !cons_test_sak_pending();

    cons_test_reset();
    cons_test_set_termios(CONS_ISIG);
    for (u32 n = 0; cons_test_side_count() == 0u && n < 4096u; n++) cons_rx_receive((u8)0xAAu, false);
    TEST_YIELD_UNTIL_SOFT(cons_test_mgr_rests());
    rested[4] = cons_test_mgr_rests();
    raised[4] = cons_test_side_count() != 0u;
    cons_rx_receive(0x03u, false);
    TEST_YIELD_UNTIL_SOFT(!cons_test_intr_pending());
    served[4] = !cons_test_intr_pending();
    cons_settle_mgr();

    for (u32 i = 0; i < 5u; i++) {
        static const char *const who[5] = { "a Ctrl-C from the line", "a Ctrl-C behind a refused line",
                                            "the drain's first byte", "a serial BREAK",
                                            "a Ctrl-C into the side queue" };
        TEST_ASSERT(rested[i] && raised[i], who[i]);
        TEST_ASSERT(served[i], who[i]);
    }
}

// The renderer's read of the drain sleeps: a byte ends it, and so does the drain's close, which
// tells its pollers besides.
static struct test_dying g_drain_reader;
static volatile long g_drain_got;
static volatile u8   g_drain_byte;

static void drain_reads(void *arg) {
    (void)arg;
    u8 b = 0;
    const long got = cons_drain_read(&b, 1);
    g_drain_byte = b;
    g_drain_got  = got;
}

static bool drain_reader_sleeps(void) {
    g_drain_got  = -99;
    g_drain_byte = 0;
    if (!test_dying_start(&g_drain_reader, drain_reads, NULL, false)) return false;
    TEST_YIELD_UNTIL_SOFT(test_dying_parked(&g_drain_reader));
    return test_dying_parked(&g_drain_reader) && g_drain_got == -99;
}

static void drain_reader_ends(void) {
    TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_drain_reader));
}

static void drain_reader_gone(void) {
    if (!g_drain_reader.proc) return;
    if (!test_dying_done(&g_drain_reader)) {
        test_dying_kill(&g_drain_reader);
        drain_reader_ends();
    }
    test_dying_reap(&g_drain_reader);
}

void test_cons_drain_reader_is_woken(void) {
    cons_test_reset();
    cons_test_echo_capture(true);
    const int opened = cons_drain_open();
    const bool slept = opened == 0 && drain_reader_sleeps();
    if (slept) {
        (void)cons_output_write("k", 1);
        drain_reader_ends();
    }
    const long got  = g_drain_got;
    const u8   byte = g_drain_byte;
    drain_reader_gone();

    struct Rendez r;
    struct poll_waiter pw;
    rendez_init(&r);
    poll_waiter_init(&pw, &r);
    const bool again = opened == 0 && drain_reader_sleeps();
    // The manager has served the first byte's edge, or its walk could be the one that is seen.
    TEST_YIELD_UNTIL_SOFT(cons_test_mgr_rests());
    const bool nothing = (cons_drain_poll(POLLIN, &pw) & POLLIN) == 0;
    const bool before = pw.ready;
    if (opened == 0) cons_drain_close();
    const bool told = pw.ready;
    poll_waiter_list_unregister(&pw);
    if (again) drain_reader_ends();
    const long end = g_drain_got;
    drain_reader_gone();
    cons_settle_mgr();

    TEST_ASSERT(slept && got == 1L && byte == (u8)'k', "a byte ends the read");
    TEST_ASSERT(again && nothing && !before, "a second read sleeps, and its poller has nothing");
    TEST_ASSERT(told, "the close tells the poller");
    TEST_EXPECT_EQ(end, 0L, "and ends the read with the end of the file");
}

// Who has the reader's slot gives it to the one that waits for it: when its own read ends, and
// when an episode takes the console from it.
static struct test_dying g_slot_reader[2];
static volatile long g_slot_got[2];
static volatile u8   g_slot_key[2];

static void slot_reads(void *arg) {
    const u32 i = (u32)(uintptr_t)arg;
    u8 b = 0;
    proc_mark_console_attached(current_thread()->proc);     // or an episode would hold it back
    const long got = devcons.read(NULL, &b, 1, 0);
    g_slot_key[i] = b;
    g_slot_got[i] = got;
}

static bool slot_reader_sleeps(u32 i) {
    g_slot_got[i] = -99;
    g_slot_key[i] = 0;
    if (!test_dying_start(&g_slot_reader[i], slot_reads, (void *)(uintptr_t)i, false)) return false;
    TEST_YIELD_UNTIL_SOFT(test_dying_parked(&g_slot_reader[i]));
    return test_dying_parked(&g_slot_reader[i]) && cons_test_reader_busy() && g_slot_got[i] == -99;
}

static bool slot_reads_key(u32 i, u8 key) {
    (void)cons_rx_input(key, false);
    TEST_YIELD_UNTIL_SOFT(g_slot_got[i] != -99);
    return g_slot_got[i] == 1L && g_slot_key[i] == key;
}

static const char *slot_passes_on(bool vacated) {
    cons_test_sak_dispatch();
    if (!cons_episode_active())                         return "episode open";
    if (!slot_reader_sleeps(0u))                        return "a reader has the slot";
    if (!slot_reader_sleeps(1u))                        return "and a second one waits for it";
    if (!vacated)
        return !slot_reads_key(0u, (u8)'a') ? "the first has its key"
             : !slot_reads_key(1u, (u8)'b') ? "the second has the slot when the first is done" : NULL;
    // The episode's start wakes them all, and a second one that looks after the first has gone
    // finds the slot free. So the first goes only when both sleep again: the key sends it away.
    TEST_YIELD_UNTIL_SOFT(test_dying_parked(&g_slot_reader[0]) && test_dying_parked(&g_slot_reader[1]));
    if (!test_dying_parked(&g_slot_reader[0]) || !test_dying_parked(&g_slot_reader[1]) ||
        !cons_test_reader_busy())                       return "both sleep";
    proc_revoke_console_attached(g_slot_reader[0].proc);
    if (!slot_reads_key(1u, (u8)'k'))                   return "the second has the slot, and the key";
    TEST_YIELD_UNTIL_SOFT(cons_test_episode_parked() == 1u);
    return cons_test_episode_parked() != 1u ? "and the first waits for the episode's end" : NULL;
}

void test_cons_slot_goes_to_the_next_reader(void) {
    const char *err = NULL;
    for (u32 leg = 0; leg < 2u && !err; leg++) {
        struct ep_fixture f;
        TEST_ASSERT(ep_setup(&f, false, true), "fixture (armed)");
        err = slot_passes_on(leg != 0u);
        (void)cons_episode_end();
        for (u32 i = 0; i < 2u; i++) {
            struct test_dying *d = &g_slot_reader[i];
            if (!d->proc) continue;
            if (!test_dying_done(d)) {
                test_dying_kill(d);
                TEST_YIELD_UNTIL_SOFT(test_dying_done(d));
            }
            proc_revoke_console_attached(d->proc);
            test_dying_reap(d);
        }
        ep_teardown(&f);
    }
    cons_settle_mgr();
    TEST_ASSERT(err == NULL, err ? err : "the slot");
}

static long ccw_write1(void *arg) {
    (void)arg;
    return cons_output_write(" ", 1);
}

static long ccw_write2(void *arg) {
    (void)arg;
    return cons_output_write("  ", 2);
}

static void ccw_drop_role(void *arg) {
    (void)arg;
    cons_test_tx_role_drop();
}

static void ccw_end_episode(void *arg) {
    (void)arg;
    (void)cons_episode_end();
}

void test_cons_caught_note_ends_write_waits(void) {
    u8 got[8];

    // The writer role, held by another writer mid-call. Capture is the sink.
    struct Proc *p1 = test_caught_proc(true);
    cons_test_echo_capture(true);
    cons_test_tx_role_hold();
    struct test_caught_leg role = test_caught_run(p1, ccw_write1, NULL, ccw_drop_role,
                                                  NULL, false);
    if (cons_test_tx_role_held()) cons_test_tx_role_drop();
    u32 role_emitted = cons_test_echo_captured(got, sizeof got);
    cons_test_echo_capture(false);
    cons_settle_mgr();
    test_caught_proc_free(p1, &role);

    // The episode park: a non-attached writer parks BEFORE the role.
    struct ep_fixture f;
    bool set = ep_setup(&f, false, true);
    if (set) cons_test_sak_dispatch();
    bool began = set && cons_episode_active();
    struct Proc *p2 = test_caught_proc(true);
    cons_test_echo_capture(true);
    struct test_caught_leg frozen = test_caught_run(began ? p2 : NULL, ccw_write1, NULL,
                                                    ccw_end_episode, NULL, false);
    u32 frozen_emitted = cons_test_echo_captured(got, sizeof got);
    cons_test_echo_capture(false);
    (void)cons_episode_end();
    cons_settle_mgr();
    test_caught_proc_free(p2, &frozen);
    if (set) ep_teardown(&f);

    TEST_ASSERT(p1 != NULL && began && p2 != NULL, "fixtures");
    TEST_ASSERT(role.parked && role.posted && role.joined,
        "role: the writer waited for the role, the note posted, the write returned");
    TEST_ASSERT(role.on_post, "a caught note ends a Linux writer's wait for the role");
    TEST_EXPECT_EQ(role.rc, -(long)T_E_INTR, "role: EINTR");
    TEST_EXPECT_EQ(role_emitted, 0u, "role: nothing was written");
    TEST_ASSERT(frozen.parked && frozen.posted && frozen.joined,
        "episode: the writer parked, the note posted, the write returned");
    TEST_ASSERT(frozen.on_post, "a caught note ends a frozen Linux writer's park");
    TEST_EXPECT_EQ(frozen.rc, -(long)T_E_INTR, "episode: EINTR");
    TEST_EXPECT_EQ(frozen_emitted, 0u, "episode: nothing was written");
}

// The room wait is bounded (CONS_TX_ROOM_WAIT_NS), so the note is posted
// before the write starts: the wait's own first look claims it, and neither
// the deadline nor the #67 drop that ends a stalled write is reached. The
// drop counter is what tells the two apart, not the time taken.
void test_cons_caught_note_ends_room_wait(void) {
    const u32 cap = cons_test_tx_ring_capacity();
    TEST_ASSERT(cap + 64u <= TXW_FILL_MAX, "filler must exceed the ring -- grow TXW_FILL_MAX");
    TEST_ASSERT(cons_test_tx_armed(), "TX ring must be armed or this test is vacuous");
    for (u32 i = 0; i < TXW_FILL_MAX; i++) fx_txw_fill()[i] = (u8)' ';
    cons_test_tx_ring_free(cap, true);

    // A full ring: the one byte waits for room and the note ends the wait.
    struct Proc *p1 = test_caught_proc(true);
    u32 drops0 = cons_test_tx_dropped();
    uart_test_tx_stall(true);
    long fill1  = cons_output_write(fx_txw_fill(), (long)cap);
    u32  waits1 = cons_test_tx_room_waits();
    struct test_caught_leg full = test_caught_run(fill1 == (long)cap ? p1 : NULL, ccw_write1,
                                                  NULL, NULL, NULL, true);
    u32 waited1 = cons_test_tx_room_waits() - waits1;
    u32 drops1  = cons_test_tx_dropped();
    cons_test_tx_ring_free(cap, true);
    uart_test_tx_stall(false);
    test_caught_proc_free(p1, &full);

    // One slot left: the first of two bytes goes out, the note ends the wait
    // for the second, and the write returns the count.
    struct Proc *p2 = test_caught_proc(true);
    uart_test_tx_stall(true);
    long fill2  = cons_output_write(fx_txw_fill(), (long)(cap - 1u));
    u32  waits2 = cons_test_tx_room_waits();
    struct test_caught_leg part = test_caught_run(fill2 == (long)(cap - 1u) ? p2 : NULL,
                                                  ccw_write2, NULL, NULL, NULL, true);
    u32 waited2 = cons_test_tx_room_waits() - waits2;
    u32 drops2  = cons_test_tx_dropped();
    cons_test_tx_ring_free(cap, true);
    uart_test_tx_stall(false);
    test_caught_proc_free(p2, &part);
    cons_settle_mgr();

    TEST_ASSERT(p1 != NULL && p2 != NULL, "the Linux Procs");
    TEST_EXPECT_EQ(fill1, (long)cap, "full: the ring filled");
    TEST_ASSERT(full.posted && full.on_post && full.joined,
        "full: the write returned with no release");
    TEST_EXPECT_EQ(waited1, 1u, "full: the write reached the room wait");
    TEST_EXPECT_EQ(full.rc, -(long)T_E_INTR, "full: EINTR, nothing written");
    TEST_EXPECT_EQ(drops1, drops0, "full: the note ended the wait, not the #67 deadline");
    TEST_EXPECT_EQ(fill2, (long)(cap - 1u), "partial: the ring filled to one slot");
    TEST_ASSERT(part.posted && part.on_post && part.joined,
        "partial: the write returned with no release");
    TEST_EXPECT_EQ(waited2, 1u, "partial: the write reached the room wait");
    TEST_EXPECT_EQ(part.rc, 1L, "partial: the byte that went out is the count");
    TEST_EXPECT_EQ(drops2, drops1, "partial: no #67 drop");
}

// A write cut short mirrors to the renderer's drain only what the serial ring
// took. The count tells the caller what to send again, so a drain that already
// holds the rest shows it twice once the caller retries. Three cuts, each with
// the drain armed and the serial side loud: a caught note with nothing out
// (EINTR), a caught note with one byte out, and the #67 deadline with one byte
// out. The filler goes in before the drain arms, so it is never mirrored.
void test_cons_short_write_mirrors_what_went_out(void) {
    const u32 cap = cons_test_tx_ring_capacity();
    TEST_ASSERT(cap + 64u <= TXW_FILL_MAX, "filler must exceed the ring -- grow TXW_FILL_MAX");
    TEST_ASSERT(cons_test_tx_armed(), "TX ring must be armed or this test is vacuous");
    TEST_ASSERT(!cons_test_serial_silent(), "serial must be loud, or the drain takes all");
    for (u32 i = 0; i < TXW_FILL_MAX; i++) fx_txw_fill()[i] = (u8)' ';
    cons_test_tx_ring_free(cap, true);

    // A caught note, nothing out.
    struct Proc *p1 = test_caught_proc(true);
    uart_test_tx_stall(true);
    long fill1 = cons_output_write(fx_txw_fill(), (long)cap);
    int  arm1  = cons_drain_open();
    u32  d1a   = cons_test_drain_count();
    struct test_caught_leg full = test_caught_run(fill1 == (long)cap && arm1 == 0 ? p1 : NULL,
                                                  ccw_write1, NULL, NULL, NULL, true);
    u32  d1    = cons_test_drain_count() - d1a;
    if (arm1 == 0) cons_drain_close();
    cons_test_tx_ring_free(cap, true);
    uart_test_tx_stall(false);
    test_caught_proc_free(p1, &full);

    // A caught note, one byte out.
    struct Proc *p2 = test_caught_proc(true);
    uart_test_tx_stall(true);
    long fill2 = cons_output_write(fx_txw_fill(), (long)(cap - 1u));
    int  arm2  = cons_drain_open();
    u32  d2a   = cons_test_drain_count();
    struct test_caught_leg part = test_caught_run(fill2 == (long)(cap - 1u) && arm2 == 0 ? p2 : NULL,
                                                  ccw_write2, NULL, NULL, NULL, true);
    u32  d2    = cons_test_drain_count() - d2a;
    if (arm2 == 0) cons_drain_close();
    cons_test_tx_ring_free(cap, true);
    uart_test_tx_stall(false);
    test_caught_proc_free(p2, &part);

    // The #67 deadline, one byte out: this thread writes, and no note is posted.
    uart_test_tx_stall(true);
    long fill3 = cons_output_write(fx_txw_fill(), (long)(cap - 1u));
    int  arm3  = cons_drain_open();
    u32  d3a   = cons_test_drain_count();
    long rc3   = cons_output_write("  ", 2);
    u32  d3    = cons_test_drain_count() - d3a;
    if (arm3 == 0) cons_drain_close();
    cons_test_tx_ring_free(cap, true);
    uart_test_tx_stall(false);
    cons_settle_mgr();

    TEST_ASSERT(p1 != NULL && p2 != NULL, "the Linux Procs");
    TEST_ASSERT(arm1 == 0 && arm2 == 0 && arm3 == 0, "the drain armed for each cut");
    TEST_ASSERT(fill1 == (long)cap && fill2 == (long)(cap - 1u) && fill3 == (long)(cap - 1u),
        "the filler went in");
    TEST_ASSERT(full.posted && full.on_post && full.joined, "note, nothing out: the write returned");
    TEST_EXPECT_EQ(full.rc, -(long)T_E_INTR, "note, nothing out: EINTR");
    TEST_EXPECT_EQ(d1, 0u, "note, nothing out: the drain mirrored nothing");
    TEST_ASSERT(part.posted && part.on_post && part.joined, "note, one out: the write returned");
    TEST_EXPECT_EQ(part.rc, 1L, "note, one out: a count of 1");
    TEST_EXPECT_EQ(d2, 1u, "note, one out: the drain mirrored the byte that went out, not the "
        "one the caller sends again");
    TEST_EXPECT_EQ(rc3, 1L, "#67: one byte went out and the rest was dropped");
    TEST_EXPECT_EQ(d3, 1u, "#67: the drain mirrored only the byte that went out");
}

// A write the serial ring takes in two pushes is still one unit in the drain.
// The ring has room for two of the writer's four bytes; the writer pushes them,
// parks for room, and a diagnostic line lands while it waits. Tapped per push,
// the line would sit inside the four bytes on the renderer -- the tear ARCH
// 23.5.2's unit atomicity closed, back on the one sink that interprets escape
// sequences. The filler goes in before the drain arms, and every byte the test
// pushes is discarded before the UART runs again.
static volatile u32  g_cdw_ran;
static volatile long g_cdw_ret;
static volatile bool g_cdw_exited;

static void cdw_writer(void) {
    g_cdw_ran++;
    g_cdw_ret = cons_output_write("WXYZ", 4);
    g_cdw_ran++;
    test_kthread_park_terminal(&g_cdw_exited);
}

void test_cons_congested_write_whole_in_drain(void) {
    const u32 cap = cons_test_tx_ring_capacity();
    TEST_ASSERT(cap + 64u <= TXW_FILL_MAX, "filler must exceed the ring -- grow TXW_FILL_MAX");
    TEST_ASSERT(cons_test_tx_armed(), "TX ring must be armed or this test is vacuous");
    TEST_ASSERT(!cons_test_serial_silent(), "serial must be loud, or the drain takes all");
    for (u32 i = 0; i < TXW_FILL_MAX; i++) fx_txw_fill()[i] = (u8)' ';
    cons_test_tx_ring_free(cap, true);
    g_cdw_ran = 0u;
    g_cdw_ret = -999;
    g_cdw_exited = false;

    u8 bytes[CONS_DIAG_LINE_MAX];
    struct cons_diag_line l;
    cons_diag_line_init(&l, bytes, sizeof(bytes));
    cons_diag_line_puts(&l, "q\n");

    uart_test_tx_stall(true);
    long fill   = cons_output_write(fx_txw_fill(), (long)(cap - 2u));
    int  arm    = cons_drain_open();
    u32  waits0 = cons_test_tx_room_waits();
    struct Thread *w = (fill == (long)(cap - 2u) && arm == 0)
                     ? test_kthread_create(cdw_writer) : NULL;
    bool parked = false;
    if (w != NULL) {
        ready(w);
        TEST_YIELD_UNTIL_SOFT(cons_test_tx_room_waits() != waits0 || g_cdw_ran >= 2u);
        parked = cons_test_tx_room_waits() != waits0 && g_cdw_ran == 1u;
        (void)cons_diag_line_emit(&l);        // tapped whole; the full ring drops it
        cons_test_tx_ring_free(cap, true);    // room, and the wake
        TEST_YIELD_UNTIL_SOFT(g_cdw_ran >= 2u);
    }
    cons_test_tx_ring_free(cap, true);        // the writer's bytes never reach the wire
    uart_test_tx_stall(false);
    u8   got[32];
    long gn = 0;
    if (arm == 0) {
        if (cons_test_drain_count() > 0u) gn = cons_drain_read(got, (long)sizeof got);
        cons_drain_close();
    }
    bool done = w != NULL && g_cdw_ran >= 2u;
    bool joined = !done || test_kthread_join_free(w, &g_cdw_exited);
    cons_settle_mgr();
    if (!joined) return;

    bool whole = false;
    for (long i = 0; i + 4 <= gn; i++) {
        if (got[i] == 'W' && got[i + 1] == 'X' && got[i + 2] == 'Y' && got[i + 3] == 'Z')
            whole = true;
    }
    TEST_ASSERT(fill == (long)(cap - 2u) && arm == 0 && w != NULL, "fixtures");
    TEST_ASSERT(parked, "the writer parked for room with two bytes out");
    TEST_ASSERT(done, "the writer finished once the ring had room");
    TEST_EXPECT_EQ(g_cdw_ret, 4L, "the write completed");
    TEST_EXPECT_EQ(gn, 7L, "the drain holds the line and the write, once each");
    TEST_ASSERT(whole, "the writer's four bytes are one unit in the drain, the line outside them");
}

// IM-1 across a caught note (signal7 audit round 1 F1). A frozen reader re-takes
// the slot by waiting, because the attached authority may still be mid-read at
// END and the guard's -1 reads to a shell as its console going away. A reader
// that a caught note sent back to EL0 from its frozen park re-takes it the same
// way: here the episode ends while the slot is held, and the retry must wait for
// the holder. The mask stands in for the handler having run, so the note that
// is still queued (a kernel thread has no EL0 tail to deliver it) leaves the
// retry's wait alone.
static volatile long g_cfr_rc1;

static long cfr_read_retry(void *arg) {
    (void)arg;
    g_cfr_rc1 = cons_input_read(g_ccr_buf, (long)sizeof(g_ccr_buf));
    current_thread()->note_mask |= 1ull << NOTE_BIT_INTERRUPT;
    cons_test_set_reader_busy(true);           // the authority, mid-read
    (void)cons_episode_end();
    return cons_input_read(g_ccr_buf, (long)sizeof(g_ccr_buf));
}

void test_cons_caught_note_frozen_retry_waits(void) {
    struct ep_fixture f;
    TEST_ASSERT(ep_setup(&f, false, true), "fixture (armed)");
    cons_test_sak_dispatch();
    bool began = cons_episode_active();
    struct Proc *p = test_caught_proc(true);
    g_cfr_rc1 = 0x7fffffff;
    struct test_caught_leg leg = test_caught_run(began ? p : NULL, cfr_read_retry, NULL,
                                                 ccs_free_and_feed, NULL, false);
    bool still_held = cons_test_reader_busy();
    cons_test_set_reader_busy(false);
    (void)cons_episode_end();
    test_caught_proc_free(p, &leg);
    ep_teardown(&f);

    TEST_ASSERT(began && p != NULL, "fixture");
    TEST_ASSERT(leg.parked && leg.posted && leg.joined,
        "the reader parked on the episode, the note posted, the call returned");
    TEST_EXPECT_EQ((long)g_cfr_rc1, -(long)T_E_INTR, "the note ended the frozen park: EINTR");
    TEST_ASSERT(leg.rode_out && !leg.on_post,
        "the retry after END waited for the held slot rather than taking the guard's -1");
    TEST_EXPECT_EQ(leg.rc, 1L, "once the holder let go, the retry took the slot and read the byte");
    TEST_ASSERT(!still_held, "the retry released the slot");
}

// The runner's claim on this suite's slot: a contender a failed test left is
// killed and reaped by its sweep. The TX ring it wrote is the console's, which
// every later writer shares and none re-initialises over a live one, so there
// is no release.
bool test_cons_owns_thread(const struct test_dying *d) {
    return d == &g_txw_slot || d == &g_tx_poller || d == &g_drain_reader || d == &g_slot_reader[0] || d == &g_slot_reader[1];
}

// /dev/seat's readiness: what the service was not told yet, whoever changed it, and
// the deadline nobody signals. `flagged` drives one change under a listed hook.
#include <thylacine/poll.h>
static bool seat_test_flagged(struct Proc *service, struct poll_waiter *pw, struct poll_park *k) {
    k->due_ns = 0;
    poll_waiter_init_park(pw, k);
    return proc_seat_poll(service, POLLIN, pw) == 0 && pw->list != NULL && !pw->ready;
}
static bool seat_test_news(struct Proc *service, struct poll_waiter *pw) {
    bool woken = pw->ready;
    poll_waiter_list_unregister(pw);
    return woken && proc_seat_poll(service, POLLIN, NULL) == POLLIN;
}
static bool seat_test_told(struct Proc *service, u32 phase) {
    struct seat_message m;
    seat_zero(&m, sizeof(m));
    return proc_seat_op(service, SEAT_STATUS, &m) == 0 && m.phase == phase &&
           proc_seat_poll(service, POLLIN, NULL) == 0;
}
void test_cons_graphical_seat_poll(void) {
    struct ep_fixture f;
    struct Proc *service = NULL;
    const char *err = NULL;
    struct seat_message m;
    struct poll_park k = { .due_ns = 0 };
    struct poll_waiter pw;
    u64 generation = 0;
    int pid = -1;
    rendez_init(&k.rendez);
    poll_waiter_init_park(&pw, &k);
    proc_test_seat_reset();
    bool setup = ep_setup(&f, true, true);
    service = proc_alloc();
#define SEAT_CHECK(test, why) do { if (!(test)) { err = why; goto cleanup; } } while (0)
    SEAT_CHECK(setup && service, "seat fixture");
    service->state = PROC_STATE_ALIVE;
    SEAT_CHECK(proc_seat_poll(service, POLLIN, NULL) == POLLNVAL, "no service, nobody polls");
    SEAT_CHECK(proc_set_seat_service(service) == 0, "bind the service");
    SEAT_CHECK(proc_seat_poll(f.owner, POLLIN, &pw) == POLLNVAL && pw.list == NULL &&
               proc_seat_poll(f.trusted, POLLIN, NULL) == POLLNVAL && proc_seat_poll(NULL, POLLIN, NULL) == POLLNVAL,
               "the service alone may poll the seat, and a refusal lists no hook");
    SEAT_CHECK(seat_test_told(service, SEAT_NORMAL), "told the status, it has no news");

    // The compositor: only SEAT_CLIENT tells it.
    SEAT_CHECK(seat_test_flagged(service, &pw, &k) && k.due_ns == 0, "at rest nothing falls due");
    g_epd_state = 0;
    g_seat_child = NULL;
    pid = rfork(RFPROC, seat_child, (void *)(long)EPD_ROLE_SEAT_CLIENT);
    SEAT_CHECK(pid > 0, "rfork(client child)");
    TEST_YIELD_UNTIL_SOFT(__atomic_load_n(&g_epd_state, __ATOMIC_ACQUIRE) != 0);
    SEAT_CHECK(g_epd_state == 1, "the child bound as the compositor");
    SEAT_CHECK(seat_test_news(service, &pw), "a compositor is news");
    seat_zero(&m, sizeof(m));
    SEAT_CHECK(proc_seat_op(service, SEAT_STATUS, &m) == 0 && proc_seat_poll(service, POLLIN, NULL) == POLLIN,
               "which the status does not tell");
    SEAT_CHECK(proc_seat_op(service, SEAT_CLIENT, &m) == 0 && m.sequence != 0 &&
               proc_seat_poll(service, POLLIN, NULL) == 0, "and the client call does");
    SEAT_CHECK(seat_test_flagged(service, &pw, &k), "quiet again");
    __atomic_store_n(&g_epd_state, 2, __ATOMIC_RELEASE);
    SEAT_CHECK(epd_reap(pid) == pid, "the compositor dies");
    pid = -1;
    SEAT_CHECK(seat_test_news(service, &pw), "its death is news");
    SEAT_CHECK(proc_seat_op(service, SEAT_CLIENT, &m) == 0 && m.sequence == 0 &&
               proc_seat_poll(service, POLLIN, NULL) == 0, "told, it is none");

    // What the service did itself and was answered is no news; the deadline it set is due, and
    // a poll that sleeps already, on another thread, is told to look for it.
    SEAT_CHECK(seat_test_flagged(service, &pw, &k) && k.due_ns == 0, "a poll with no deadline yet");
    SEAT_CHECK(seat_test_chord(service, &generation) && seat_test_told(service, SEAT_QUIESCING), "the chord");
    SEAT_CHECK(pw.ready, "is told that there is one now");
    poll_waiter_list_unregister(&pw);
    SEAT_CHECK(seat_test_flagged(service, &pw, &k) && k.due_ns == proc_test_seat_deadline(NULL),
               "the takeover's deadline falls due");
    poll_waiter_list_unregister(&pw);
    seat_zero(&m, sizeof(m));
    m.generation = generation;
    SEAT_CHECK(seat_test_flagged(service, &pw, &k), "quiet before the ACK");
    SEAT_CHECK(proc_seat_op(service, SEAT_ACK, &m) == 0, "ACK");
    SEAT_CHECK(seat_test_news(service, &pw), "the ACK answers with no status, so the episode is news");
    SEAT_CHECK(seat_test_told(service, SEAT_EXCLUSIVE), "told");

    // Corvus's three: a frame, a mask, the end.
    SEAT_CHECK(seat_test_flagged(service, &pw, &k), "quiet before the frame");
    seat_zero(&m, sizeof(m));
    m.generation = generation; m.length = 1; m.data[0] = 1;
    SEAT_CHECK(proc_seat_op(f.trusted, SEAT_FRAME, &m) == 0 && seat_test_news(service, &pw), "a frame is news");
    SEAT_CHECK(seat_test_told(service, SEAT_EXCLUSIVE) && seat_test_flagged(service, &pw, &k), "told");
    seat_zero(&m, sizeof(m));
    m.generation = generation; m.value = 3;
    SEAT_CHECK(proc_seat_op(f.trusted, SEAT_MASK, &m) == 0 && seat_test_news(service, &pw), "a mask is news");
    SEAT_CHECK(seat_test_told(service, SEAT_EXCLUSIVE) && seat_test_flagged(service, &pw, &k), "told");
    SEAT_CHECK(proc_console_episode(f.trusted, SYS_CONSOLE_EPISODE_END) == 0 && seat_test_news(service, &pw),
               "the episode's end is news");
    SEAT_CHECK(seat_test_told(service, SEAT_RESTORING), "told");

    // Past the deadline the file is ready though nothing has moved the seat yet.
    proc_test_seat_expire();
    SEAT_CHECK(proc_seat_poll(service, POLLIN, NULL) == POLLIN, "an expired phase is news before anybody asks");
    SEAT_CHECK(seat_test_told(service, SEAT_FAILED), "the status applies it");
    SEAT_CHECK(seat_test_flagged(service, &pw, &k) && k.due_ns == 0, "a failed seat has no deadline");
    SEAT_CHECK(seat_test_recover(service, generation) && proc_seat_poll(service, POLLIN, NULL) == 0,
               "recovered and answered");
    SEAT_CHECK(pw.ready, "and a poll that sleeps already looks again");
    poll_waiter_list_unregister(&pw);

    // Corvus asks behind the deadline: that fails the seat, and the service hears of it.
    SEAT_CHECK(seat_test_chord(service, &generation) && seat_test_told(service, SEAT_QUIESCING), "a second chord");
    SEAT_CHECK(seat_test_flagged(service, &pw, &k), "quiet before its deadline");
    proc_test_seat_expire();
    seat_zero(&m, sizeof(m));
    (void)proc_seat_op(f.trusted, SEAT_QUERY, &m);
    SEAT_CHECK(seat_test_news(service, &pw), "a phase that somebody else ends is news");
    SEAT_CHECK(seat_test_told(service, SEAT_FAILED) && seat_test_recover(service, generation), "told, and recovered");
cleanup:
    poll_waiter_list_unregister(&pw);
    if (pid > 0) { __atomic_store_n(&g_epd_state, 2, __ATOMIC_RELEASE); (void)epd_reap(pid); }
    (void)proc_test_serial_sak(1);
    proc_test_seat_reset();
    ep_teardown(&f);
    if (service) { service->state = PROC_STATE_ZOMBIE; proc_free(service); }
    TEST_ASSERT(err == NULL, err ? err : "seat readiness");
#undef SEAT_CHECK
}
