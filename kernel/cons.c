// /dev/cons — kernel console Dev backed by the PL011 UART (P4-B).
//
// Per ARCHITECTURE.md §9.4 + ROADMAP §6.1. v1.0 P4-B lands the
// write-side: writes go through `uart_putc` to the kernel UART. Reads
// return 0 (EOF) at v1.0 — UART RX is wired in a later sub-chunk
// (Phase 4+ when the IRQ-driven input path with a Rendez block lands).
//
// Single-file leaf Dev with dc='c'. Plan 9 conventionally pairs cons
// with consctl (mode control); consctl is held until the Phase 5 PTY +
// termios surface lands.

#include <thylacine/cons.h>
#include <thylacine/dev.h>
#include <thylacine/errno.h>                 // T_E_INTR (ARCH 8.8.3)
#include <thylacine/extinction.h>            // extinction_mmu_off: the dump claim before the MMU
#include <thylacine/joey.h>                  // #95: boot_is_complete (the drop-report gate)
#include <thylacine/poll.h>                  // LS-8a: pollable cons (deferred poll-wake)
#include <thylacine/proc.h>
#include <thylacine/rendez.h>
#include <thylacine/sched.h>                 // RW-11 SA-1b: sched_mark_interactive
#include <thylacine/smp.h>                   // the extinction ring claim: per-CPU owner
#include <thylacine/spinlock.h>
#include <thylacine/spoor.h>
#include <thylacine/syscall.h>               // #55: struct t_stat (cons_stat_native_fill)
#include <thylacine/thread.h>                // RW-11 SA-1b: current_thread
#include <thylacine/types.h>
#include <thylacine/visibility.h>

#include "../arch/arm64/timer.h"              // #75: the TX room-wait deadline
#include "../arch/arm64/uart.h"

// =============================================================================
// A-4c-1: kernel UART console RX (the first kernel console INPUT path).
// =============================================================================
//
// uart_irq_handler (IRQ context) calls cons_rx_receive per received byte (vote
// 73: it never refuses; what the ring cannot take waits in the side queue).
// Data bytes fill g_cons.ring; devcons_read drains it, blocking on
// g_cons_data_rendez when empty. Ctrl-C (0x03) is cooked-consumed -> the
// console_mgr kthread posts the `interrupt` note to the console owner. A serial
// BREAK is the A-4c-2 SAK; A-4c-1 discards it.
//
// IRQ-safety (IDENTITY-DESIGN.md section 9.8 "As-built"): cons_rx_receive runs in
// IRQ context, so it does ONLY ring + flag mutation (under an irqsave lock) +
// wakeup() -- the one wake it makes: notes_post takes a plain spin_lock, and a
// poll_waiter_list_wake walk is O(pollers) nested wakeups, kept out of IRQ
// context so the per-byte cost stays O(1) (its lock is irqsave since B-0 audit
// round 4 F3; that makes the lock IRQ-safe, not the walk cheap). The
// privileged/blocking work runs in console_mgr's process context. The data wait
// is a single Rendez + a single-reader busy-guard: the IRQ does not walk a hook
// list, and a single-waiter Rendez extincts on
// a second sleeper, so a 2nd concurrent blocking read returns -1 rather than
// racing into that extinction (the console is a single-reader resource at v1.0;
// a multi-reader lift is v1.x).

#define CONS_RING_SIZE  512u   // power of two (mask-indexed)
_Static_assert((CONS_RING_SIZE & (CONS_RING_SIZE - 1u)) == 0u,
               "CONS_RING_SIZE must be a power of two (the ring is mask-indexed)");

// #129: the ring must be able to hold ONE worst-case cooked line. A canonical
// Enter flushes line_len + 1 bytes (the line plus its terminating newline) in a
// SINGLE cons_rx_input call, so the largest atomic push this ring ever sees is
// CONS_LINE_MAX + 1. Until #129 the ring was 256 and CONS_LINE_MAX was (still
// is) 256, i.e. a maximal line did not fit even into a COMPLETELY EMPTY ring --
// which is the deeper half of the bug, and the half that makes the obvious fix
// wrong. The obvious admission gate ("require count + line_len + 1 <= size")
// is correct in form, but with those sizes it refuses a full-length line at
// count == 0 and keeps refusing forever: RX pauses permanently and the console
// wedges. A bounded drop would have become a deadlock. The gate is only sound
// once the ring can actually hold what the gate is asked to reserve, so the
// sizing IS part of the fix, not an optimization alongside it.
_Static_assert(CONS_LINE_MAX + 1u <= CONS_RING_SIZE,
               "CONS_RING_SIZE must hold one worst-case cooked flush "
               "(CONS_LINE_MAX + 1); otherwise the #129 admission gate can "
               "never admit a full line and RX pauses forever");

// CONS_LINE_MAX (the LS-8b canonical line-assembly bound) lives in cons.h --
// #95's drop test asserts against it, and a test hardcoding the number would
// agree with the code only by coincidence.
#define CONS_ECHO_MAX     8u    // max echo bytes one cons_rx_input byte produces

// The ring's entry that is no byte: a ^D ended the line here (PTY-DESIGN 5). Only
// line mode has them (cons_leave_line_mode_locked).
#define CONS_RING_END     0x100u

// Vote 73: serial input the line discipline has not taken yet waits in a side
// queue (cons_side_offer_locked). 4096 entries: the graphical feed's bound and
// n_tty's read buffer. An entry is a byte, plus the mark of what the mode made of
// it when it was read. A move hands over at most a batch per lock hold, which
// bounds the echo it stages.
#define CONS_SIDE_SIZE      4096u  // power of two (mask-indexed)
#define CONS_SIDE_SIGNALLED 0x100u
#define CONS_SIDE_LITERAL   0x200u
#define CONS_SIDE_END       0x400u
#define CONS_SIDE_BATCH     16u
_Static_assert(((CONS_SIDE_SIGNALLED | CONS_SIDE_LITERAL | CONS_SIDE_END) & 0xffu) == 0u &&
               (CONS_SIDE_SIGNALLED | CONS_SIDE_LITERAL | CONS_SIDE_END) <= 0xffffu,
               "a side-queue entry's marks sit above its byte, inside its u16");
_Static_assert((CONS_SIDE_SIZE & (CONS_SIDE_SIZE - 1u)) == 0u,
               "CONS_SIDE_SIZE must be a power of two (the queue is mask-indexed)");

struct cons_input {
    spin_lock_t lock;                  // ring + head/tail + reader_busy; taken irqsave
    u16         ring[CONS_RING_SIZE];  // a byte, or CONS_RING_END
    u32         head;                  // next entry to read
    u32         tail;                  // next slot to write
    u32         count;                 // mutated under lock; read locklessly in cond -- cons_count_*
    bool        reader_busy;           // a devcons_read is parked (single-reader)
    bool        intr_pending;          // mutated under lock; read locklessly in cond -- cons_intr_*
    bool        sak_pending;           // A-4c-2: a serial BREAK (SAK) awaits console_mgr -- cons_sak_*
    bool        poll_wake_pending;     // LS-8a: a POLLIN edge awaits console_mgr's hook walk -- cons_pollwake_*

    // LS-8b: the line discipline. `termios` holds the five cooking flags
    // (CONS_ICANON|ECHO|ISIG|ICRNL|ONLCR), mutated + read under g_cons.lock
    // (cons_termios_* are RELAXED-atomic for consistency with the sibling
    // flags + so any future lockless read is well-defined). `line`/`line_len`
    // are the cooked-mode line-assembly buffer (canonical mode only), mutated
    // under g_cons.lock; a completed line is flushed to `ring` on Enter.
    u32         termios;
    u8          line[CONS_LINE_MAX];
    u32         line_len;

    // #55 (ARCH 23.5.3): the console winsize. Written by the renderer via the
    // consctl `winsize <cols> <rows>` verb (aurora reports its cell grid --
    // geometry is physical, not negotiated); 0x0 = never set (the serial
    // posture: no renderer exists, readers fall back to CPR, which the HOST
    // terminal answers). Mutated + read under g_cons.lock like the flags.
    // winch_events counts CHANGED applies (diagnostic + the iff-changed
    // regression's witness; each corresponds to one tty:winch post attempt).
    u16         ws_cols;
    u16         ws_rows;
    u32         winch_events;

    // H-1 (BEACON.md 12.3 / ARCH 23.5.4): the Beacon render-capability tier
    // the console renderer advertises -- CONS_BEACON_NONE (unset; the serial
    // posture), _CELLS (aurora), _RICH (Halcyon). Written by the renderer via
    // the consctl `beacon <tier>` verb (the winsize discipline: staged parse,
    // atomic apply, readback on the ctl render line); reset to NONE when the
    // renderer's drain closes (cons_drain_close -- no renderer, no rich sink)
    // and by cons_test_reset. Mutated + read under g_cons.lock like winsize.
    // Confers nothing: a lying tier changes only how consumers FORMAT bytes.
    u32         beacon_tier;
    // DISPLAY-MODES.md 1b: the serial-silence flag. When a graphical renderer
    // is the PRIMARY display (thylacine.display=gpu), it silences EL0 program
    // output on the serial UART so the framebuffer is the sole view. Set/cleared
    // by the renderer via the consctl `serialsilent <0|1>` verb (the same
    // renderer-minted consctl that reports winsize -- a display-routing decision
    // by the display owner, never a termios flag), stored under g_cons.lock and
    // read LOCKLESSLY (relaxed-atomic) in the two cons_emit paths. It gates ONLY
    // the serial sink; the drain tap (aurora), kernel diagnostics + the boot
    // banner + extinction (none goes through cons_emit) are untouched.
    bool        serial_silent;
    // Vote M134: with a renderer as the primary display the log -- what programs say
    // through SYS_PUTS -- goes to the serial line alone, and not between the words of
    // whoever uses the screen. The renderer says it with the consctl verb
    // `logserial <0|1>`; stored and read as serial_silent is.
    bool        log_serial;

    // #95: the INPUT-path silent-drop counters. Every RX drop site is counted
    // here, under g_cons.lock (all three sites already run under it). They exist
    // because a lost input byte previously left NO trace anywhere: #95 observed
    // `sleep 30` arrive as `sleep 3` -- one byte gone, the terminator delivered
    // -- and there was nothing in the tree that could say whether the kernel had
    // dropped it. The TX side has had exactly this since #75/#126
    // (g_cons_tx.dropped); the RX side had nothing.
    //
    // Split per SITE, deliberately. A lumped counter would only move the
    // question from "did we drop?" to "where?", and the sites have entirely
    // different causes and fixes.
    //
    // #129 CHANGED WHAT TWO OF THESE MEAN, so they are renamed rather than left
    // to accumulate a new meaning under an old name. Both ring-full sites now
    // REFUSE the byte (back-pressure -- the producer keeps it and retries)
    // instead of dropping it, so counting them as "drops" would be a counter
    // that is wrong in the most expensive way: read at 3am, believed, and
    // pointing at data loss that did not happen.
    //
    //   rx_bp_raw    -- raw/cbreak arm, ring full: the byte was REFUSED. A
    //                   serial byte waits in the side queue (vote 73) and
    //                   cons_feed_write returns a short count. Non-zero
    //                   means back-pressure engaged, NOT that input was lost.
    //   rx_bp_flush  -- cooked arm, an Enter whose line_len + 1 bytes did not
    //                   fit: REFUSED with the line intact, retried on the next
    //                   offer of the same terminator.
    //   rx_drop_line -- cooked arm, a byte past CONS_LINE_MAX. STILL A REAL
    //                   DROP, deliberately: the line buffer is a fixed bound, so
    //                   back-pressuring here would wedge on a user who simply
    //                   never presses Enter. Bounded, and the byte is un-echoed.
    //   rx_drop_ring -- MUST STAY ZERO. cons_ring_push failed after the room
    //                   check under this same lock said it would fit. That is
    //                   an arithmetic disagreement between cons_ring_room() and
    //                   the ring, i.e. the #129 fix itself is broken. It is not
    //                   a diagnostic counter but an invariant WITNESS: it has no
    //                   reachable driver by construction, and that is the claim
    //                   it exists to falsify.
    //   rx_drop_modeflush -- a consctl write that CLEARS ICANON delivers the
    //                   half-assembled line[] to the ring (PTY-DESIGN "Mode
    //                   writes deliver, never discard"); a mode write cannot
    //                   back-pressure, so what does not fit is a REAL DROP, and
    //                   the #95 rule gives a new drop site its own counter.
    //                   Reachable by ordinary type-ahead volume, not only a
    //                   wedged reader: the shell re-arms PROMPT_MODE BEFORE it
    //                   drains, so a paste of a ring's worth of complete lines
    //                   into a non-reading foreground job fills the ring by
    //                   Enter-flushes and the trailing partial line meets a
    //                   full ring at the re-arm (the ccb597b8 round, F4).
    //   rx_drop_side -- vote 73: a serial byte that met a FULL side queue. A
    //                   real drop, the price of reading every byte so a BREAK or
    //                   a Ctrl-C is never stuck behind it.
    //
    // Counting is NOT a fix for any of them; it is what makes the next
    // occurrence decidable instead of unexplained.
    u32         rx_bp_raw;
    u32         rx_bp_flush;
    u32         rx_drop_line;
    u32         rx_drop_ring;
    u32         rx_drop_modeflush;
    u32         rx_drop_side;

    // Vote 73: the serial side queue (cons_side_offer_locked), under this lock so
    // BEGIN discards it with the ring.
    u16         side[CONS_SIDE_SIZE];
    u32         side_head;
    u32         side_count;

    // What a line mode refused of the feed's last write, if a ^D is among it: so many
    // bytes, with this sum (cons_feed_keep). The first `feed_gone` of them were refused
    // by a line mode that has been left since. `line_modes_left` counts those.
    u32         feed_kept;
    u32         feed_gone;
    u64         feed_kept_sum;
    u32         line_modes_left;
    u32         inputs_forgotten;   // cons_forget_input_locked

    // #95: set by any drop site, drained by console_mgr, which emits ONE loud
    // line in process context (the intr/sak/pollwake deferred-relay pattern --
    // the drop sites run in IRQ context under this lock and must not do the
    // emitting themselves). `drop_reported` then latches it off FOREVER: a
    // pathological drop storm must not become a diagnostic storm that costs
    // more than the events it reports (the #126 lesson). The running totals stay
    // readable at /ctl/cons afterwards.
    bool        drop_report_pending;
    bool        drop_reported;

    // LS-8a: the poll-hook list for /dev/cons. The SYS_CONSOLE_OPEN fd (devcons)
    // AND the namespace /dev/cons leaf (devdev) share it -- #57b single-impl, so
    // a wake reaches every poller of the one console. cons_rx_input runs in IRQ
    // context and does not walk it (poll_waiter_list_wake nests a wakeup per
    // poller: O(pollers) work the per-byte IRQ must not do); it sets
    // poll_wake_pending instead, and console_mgr walks the list in process
    // context (the cons_poll.tla I-9 deferred-wake relay). The list lock is
    // taken irqsave by every list op: it nests under g_cons.lock, which this
    // IRQ takes, so an interruptible holder (console_mgr runs with IRQs on)
    // would deadlock against a CPU holding g_cons.lock in cons_poll (B-0 audit
    // round 4 F3). The list lives in this file-scope static -> IMMORTAL, so the
    // RW-2 2C-F1 registered-object-lifetime hazard (a sibling freeing the
    // embedded list mid-sleep) structurally cannot arise here; multi-poller
    // composition is the standard poll.tla case (each poller has its own private
    // Rendez + stack waiter).
    struct poll_waiter_list poll_list;

    // IM-1 (IMPERIUM-DESIGN.md 11.3; I-27 ENFORCED on serial): the trusted
    // EPISODE. `episode_armed`: the trusted login authority declared itself
    // an episode consumer (SYS_CONSOLE_EPISODE_ARM); without it a SAK is the
    // A-4c-2 handoff alone. `episode_active`: a SAK opened an episode that
    // has not ENDed -- every non-attached console read / write / poll /
    // consctl write / renderer feed is FROZEN while it is set. Both mutated
    // under g_cons.lock, read LOCKLESSLY (the cons_episode_* accessors).
    // `episode_saved_termios` is the word BEGIN forced RAW over, restored at
    // END. `episode_parked` counts the non-attached readers + writers parked
    // on `episode_waiters` right now (a test observable; under g_cons.lock).
    //
    // Two MULTI-waiter lists, because a Rendez is single-waiter and both
    // parks are reachable by any number of Procs: `episode_waiters` (the
    // FREEZE -- parked until END) and `reader_waiters` (the reader-slot park:
    // an attached reader behind a non-attached one that is vacating, or a
    // frozen reader re-taking the slot after END, wait here instead of
    // taking the single-reader guard's -1). Both live in this file-scope
    // static -> IMMORTAL, so the RW-2 2C-F1 registered-object-lifetime hazard
    // cannot arise (the poll_list argument above).
    //
    // `episode_poll_list`: where a FROZEN poller's hook goes instead of
    // `poll_list`. The RX-driven relay (console_mgr's poll_list walk on every
    // byte) never reaches it, so a frozen poller is not woken per keystroke:
    // each wake costs the poller a full kernel pass (its readiness word still
    // reads 0), and one pass per key byte would hand the caller -- through
    // its own CPU time -- the secret's length and cadence. It is walked at
    // END, and at BEGIN (together with poll_list): sys_poll's loop
    // re-registers on EVERY pass, so a poller woken at BEGIN moves itself
    // here, and one woken at END moves back (cons_poll.tla NoSecretCadence /
    // NoMissedConsPoll; BUGGY_NO_REREGISTER).
    bool        episode_armed;
    bool        episode_active;
    u32         episode_saved_termios;
    u32         episode_parked;
    struct poll_waiter_list episode_waiters;
    struct poll_waiter_list reader_waiters;
    struct poll_waiter_list episode_poll_list;

    // The walks of the four lists an episode transition owes when it runs
    // under g_proc_table_lock (cons_episode_wake_all; specs/poll_owed.tla).
    // The structure is immortal, so nothing ever cancels them.
    struct poll_owed        poll_list_owed;
    struct poll_owed        episode_waiters_owed;
    struct poll_owed        reader_waiters_owed;
    struct poll_owed        episode_poll_owed;
};

static struct cons_input g_cons = {
    .lock      = SPIN_LOCK_INIT,
    .termios   = CONS_TERMIOS_DEFAULT,   // LS-8b: boot default == pre-LS-8b behavior
    .poll_list = POLL_WAITER_LIST_INIT,
    .episode_waiters   = POLL_WAITER_LIST_INIT,
    .reader_waiters    = POLL_WAITER_LIST_INIT,
    .episode_poll_list = POLL_WAITER_LIST_INIT,
    .poll_list_owed       = { .list = &g_cons.poll_list },
    .episode_waiters_owed = { .list = &g_cons.episode_waiters },
    .reader_waiters_owed  = { .list = &g_cons.reader_waiters },
    .episode_poll_owed    = { .list = &g_cons.episode_poll_list },
};
static struct Rendez g_cons_data_rendez = RENDEZ_INIT;   // a reader parks here
static struct Rendez g_cons_mgr_rendez  = RENDEZ_INIT;   // console_mgr parks here
static struct Rendez g_cons_held_rendez = RENDEZ_INIT;   // cons_held_main parks here

// The log lines an open episode keeps back (operator vote 235; the EPISODE block below).
// A ring under g_cons.lock, the lock the episode's flag flips under: "is one open" and
// "keep this" are one hold. `count` is read locklessly by the sleep conds and the
// writers' gate. The largest SYS_PUTS is half of it.
#define CONS_HELD_SIZE  8192u   // power of two (mask-indexed)
static struct {
    u8  buf[CONS_HELD_SIZE];
    u32 head;                    // the oldest byte
    u32 count;
} g_cons_held;
_Static_assert((CONS_HELD_SIZE & (CONS_HELD_SIZE - 1u)) == 0u, "the held ring is mask-indexed");
static inline u32 cons_held_load(void) { return __atomic_load_n(&g_cons_held.count, __ATOMIC_RELAXED); }
#ifdef KERNEL_TESTS
static bool g_cons_held_hold;    // a test lets nobody write them
#endif

// =============================================================================
// G-4: the console-renderer DRAIN (the Aurora backend's output half).
// =============================================================================
//
// TAPESTRY.md section 18.7: on the Aurora backend, console output bytes ring
// into a drain fid the bound renderer reads. The tap sits in cons_emit -- the
// ONE chokepoint both program output (cons_output_write) and line-discipline
// echo already cross -- so the renderer sees EXACTLY the byte stream a
// terminal displays. On serial-bearing media (QEMU dev boots) the tap is a
// MIRROR: uart_putc continues byte-identical (the host terminal, the tooling
// ABI, and the serial trusted path all keep working); on a serial-less board
// the uart layer is inert and the ring is the only sink. The exclusive
// board-era switch (suppressing EL0 serial output, bound from the DTB medium
// fact per TRUSTED-PATH section 7) is the recorded seam -- the tap composes
// with it (the selector will gate uart_putc, not the tap).
//
// Bounded + non-blocking for writers: console writers NEVER block on the
// renderer (a stalled/dead renderer must not wedge every console write), so
// the ring drops OLDEST on overflow -- the newest output (the prompt the user
// needs) survives; `overflow` counts the loss. The drain producer runs in IRQ
// context (echo from cons_rx_input), so the lock is irqsave and the only wake
// primitive used inside is wakeup() (IRQ-safe); the POLLIN hook-list walk is
// deferred to console_mgr exactly like the cons ring's (the cons_poll.tla
// deferred-wake relay, second instance).

#define CONS_DRAIN_RING_SIZE  8192u   // power of two (mask-indexed)
_Static_assert((CONS_DRAIN_RING_SIZE & (CONS_DRAIN_RING_SIZE - 1u)) == 0u,
               "CONS_DRAIN_RING_SIZE must be a power of two");

struct cons_drain {
    spin_lock_t lock;                  // irqsave (echo-path pushes run in IRQ context)
    u8          ring[CONS_DRAIN_RING_SIZE];
    u32         head;                  // next byte to read
    u32         tail;                  // next slot to write
    u32         count;                 // mutated under lock; read locklessly in conds
    u32         overflow;              // drop-oldest count (diagnostic)
    bool        open;                  // the single drain fid is open (mutated under lock)
    bool        armed;                 // == open; RELAXED-atomic tap gate read per byte
    bool        reader_busy;           // a cons_drain_read is active (single-reader)
    bool        poll_wake_pending;     // a POLLIN edge awaits console_mgr's hook walk
    struct poll_waiter_list poll_list;
};

static struct cons_drain g_cons_drain = {
    .lock      = SPIN_LOCK_INIT,
    .poll_list = POLL_WAITER_LIST_INIT,
};
static struct Rendez g_cons_drain_rendez = RENDEZ_INIT;  // the drain reader parks here

// The same cross-lock-read discipline as the cons ring's count/flags (see the
// cons_count_* rationale above): mutated under g_cons_drain.lock, read
// locklessly inside sleep conds / the tap gate / console_mgr's cond -- RELAXED
// atomics make the lockless reads well-defined; the no-lost-wakeup guarantee
// comes from the Rendez lock pairing, never from these.
static inline u32  drain_count_load(void)      { return __atomic_load_n(&g_cons_drain.count, __ATOMIC_RELAXED); }
static inline void drain_count_store(u32 v)    { __atomic_store_n(&g_cons_drain.count, v, __ATOMIC_RELAXED); }
static inline bool drain_armed_load(void)      { return __atomic_load_n(&g_cons_drain.armed, __ATOMIC_RELAXED); }
static inline void drain_armed_store(bool v)   { __atomic_store_n(&g_cons_drain.armed, v, __ATOMIC_RELAXED); }
static inline bool drain_pollwake_load(void)   { return __atomic_load_n(&g_cons_drain.poll_wake_pending, __ATOMIC_RELAXED); }
static inline void drain_pollwake_store(bool v) { __atomic_store_n(&g_cons_drain.poll_wake_pending, v, __ATOMIC_RELAXED); }

// The tap: mirror one output UNIT into the drain ring under ONE lock hold, so
// the renderer's stream has the same unit atomicity the serial ring has (ARCH
// 23.5.2 "UNIT ATOMICITY": a peer's unit lands before or after this one, never
// inside it). Called from the emit paths (process OR IRQ context). The armed
// pre-check is a lockless fast path -- disarmed (the boot/serial-only state)
// costs one RELAXED load per unit; the open re-check under the lock closes the
// check-vs-disarm race (a unit racing a close is dropped, never pushed to a
// dead epoch). Full: drop OLDEST by the deficit so the newest output survives
// (`overflow` counts the bytes lost). Wakes the drain reader (wakeup is
// IRQ-safe) and, on the empty->non-empty edge, arms the deferred POLLIN walk +
// wakes console_mgr. Never nested with g_cons_tx.lock: the echo emit taps,
// releases, then pushes; the process write pushes, releases, and taps what
// went out once its pushes are done.
static void cons_drain_tap_bulk(const u8 *b, u32 n) {
    if (n == 0u || !drain_armed_load()) return;
    if (n > CONS_DRAIN_RING_SIZE) {         // only the newest ring's worth can survive
        b += n - CONS_DRAIN_RING_SIZE;
        n  = CONS_DRAIN_RING_SIZE;
    }

    bool wake_mgr = false;
    irq_state_t s = spin_lock_irqsave(&g_cons_drain.lock);
    if (!g_cons_drain.open) {
        spin_unlock_irqrestore(&g_cons_drain.lock, s);
        return;
    }
    u32 c = drain_count_load();
    if (c + n > CONS_DRAIN_RING_SIZE) {
        u32 evict = c + n - CONS_DRAIN_RING_SIZE;
        g_cons_drain.head = (g_cons_drain.head + evict) & (CONS_DRAIN_RING_SIZE - 1u);
        g_cons_drain.overflow += evict;
        c -= evict;
    }
    for (u32 i = 0; i < n; i++) {
        g_cons_drain.ring[g_cons_drain.tail] = b[i];
        g_cons_drain.tail = (g_cons_drain.tail + 1u) & (CONS_DRAIN_RING_SIZE - 1u);
    }
    drain_count_store(c + n);
    if (c == 0u) {
        drain_pollwake_store(true);
        wake_mgr = true;
    }
    spin_unlock_irqrestore(&g_cons_drain.lock, s);

    wakeup(&g_cons_drain_rendez);
    if (wake_mgr) wakeup(&g_cons_mgr_rendez);
}

// `count` and `intr_pending` are MUTATED only under g_cons.lock, but they are
// also READ locklessly inside the sleep conds (cons_data_ready /
// cons_mgr_pending run under the Rendez lock, NOT g_cons.lock). A plain
// cross-lock read of a field written under another lock is a C11 data race, so
// these two fields are accessed via RELAXED atomics -- which makes the lockless
// cond read well-defined (never torn) WITHOUT changing the lock structure.
// Crucially, the no-lost-wakeup guarantee (I-9) does NOT come from these atomics:
// it comes from the Rendez lock (the producer's wakeup() acquires the Rendez lock
// that the sleeper's cond-check + sleep-transition hold), so a stale RELAXED read
// at worst costs one extra sleep/recheck cycle, never a lost wake. (NOTE: this is
// NOT the devnotes_read pattern -- that reads a dedicated per-waiter `ready` flag;
// here the cond reads the shared count/flag directly, hence the atomic.)
static inline u32  cons_count_load(void)   { return __atomic_load_n(&g_cons.count, __ATOMIC_RELAXED); }
static inline void cons_count_store(u32 v) { __atomic_store_n(&g_cons.count, v, __ATOMIC_RELAXED); }
static inline bool cons_intr_load(void)    { return __atomic_load_n(&g_cons.intr_pending, __ATOMIC_RELAXED); }
static inline void cons_intr_store(bool v) { __atomic_store_n(&g_cons.intr_pending, v, __ATOMIC_RELAXED); }
static inline bool cons_sak_load(void)     { return __atomic_load_n(&g_cons.sak_pending, __ATOMIC_RELAXED); }
static inline void cons_sak_store(bool v)  { __atomic_store_n(&g_cons.sak_pending, v, __ATOMIC_RELAXED); }
static inline bool cons_pollwake_load(void)   { return __atomic_load_n(&g_cons.poll_wake_pending, __ATOMIC_RELAXED); }
static inline void cons_pollwake_store(bool v) { __atomic_store_n(&g_cons.poll_wake_pending, v, __ATOMIC_RELAXED); }
// #95: same discipline -- written under g_cons.lock, read locklessly in
// cons_mgr_pending (which runs under the Rendez lock, not this one).
static inline bool cons_dropreport_load(void)   { return __atomic_load_n(&g_cons.drop_report_pending, __ATOMIC_RELAXED); }
static inline void cons_dropreport_store(bool v) { __atomic_store_n(&g_cons.drop_report_pending, v, __ATOMIC_RELAXED); }
// DISPLAY-MODES.md 1b: the serial-silence flag. Written under g_cons.lock (the
// consctl verb apply), read locklessly in the two cons_emit paths (both run
// with g_cons.lock RELEASED). RELAXED is correct: there is no ordering
// dependency, and a stale read only lets a byte or two reach serial during the
// one-time startup race before the renderer sets it -- harmless (never a
// correctness or safety property, unlike the count/intr flags).
static inline bool cons_serial_silent_load(void)   { return __atomic_load_n(&g_cons.serial_silent, __ATOMIC_RELAXED); }
static inline void cons_serial_silent_store(bool v) { __atomic_store_n(&g_cons.serial_silent, v, __ATOMIC_RELAXED); }
static inline bool cons_log_serial_load(void)   { return __atomic_load_n(&g_cons.log_serial, __ATOMIC_RELAXED); }
static inline void cons_log_serial_store(bool v) { __atomic_store_n(&g_cons.log_serial, v, __ATOMIC_RELAXED); }

// LS-8b: the termios word. Read + written under g_cons.lock (cooking reads it,
// consctl writes it); RELAXED-atomic for consistency with the sibling flags.
static inline u32  cons_termios_load(void)   { return __atomic_load_n(&g_cons.termios, __ATOMIC_RELAXED); }
static inline void cons_termios_store(u32 v) { __atomic_store_n(&g_cons.termios, v, __ATOMIC_RELAXED); }

// IM-1: the reader slot. Written under g_cons.lock; read locklessly by the
// reader-slot park's cond (cons_reader_slot_free, under a Rendez lock) -- the
// same discipline as the count.
static inline bool cons_reader_busy_load(void)    { return __atomic_load_n(&g_cons.reader_busy, __ATOMIC_RELAXED); }
static inline void cons_reader_busy_store(bool v) { __atomic_store_n(&g_cons.reader_busy, v, __ATOMIC_RELAXED); }
// IM-1: the two episode flags. Written under g_cons.lock; read locklessly by
// proc_console_sak (under g_proc_table_lock), the park conds (under a Rendez
// lock) and the per-call freeze predicate. RELAXED is correct for the same
// reason as the count: the no-lost-wakeup pairing comes from the Rendez lock
// the register-then-observe parks hold, never from these loads.
static inline bool cons_episode_armed_load(void)     { return __atomic_load_n(&g_cons.episode_armed, __ATOMIC_RELAXED); }
static inline void cons_episode_armed_store(bool v)  { __atomic_store_n(&g_cons.episode_armed, v, __ATOMIC_RELAXED); }
static inline bool cons_episode_active_load(void)    { return __atomic_load_n(&g_cons.episode_active, __ATOMIC_RELAXED); }
static inline void cons_episode_active_store(bool v) { __atomic_store_n(&g_cons.episode_active, v, __ATOMIC_RELAXED); }
static void cons_episode_wake_all(void);   // defined with the episode block below

// ---------------------------------------------------------------------------
// #75 / P1-F -- the console TX ring + the writer role (ARCH §23.5.2).
//
// Before P1-F, cons_output_write looped byte-by-byte into a LOCK-FREE uart_putc,
// so two CPUs writing /dev/cons interleaved at BYTE granularity -- shredding a
// multi-byte glyph or an SGR escape (#75: 10 of 40 gate boots). Two separable
// mechanisms fix it:
//
//   The RING decouples the writer from uart_putc's bounded-but-slow TXFF spin
//   (#67: up to 20 ms per byte against a stalled host consumer). A push is a
//   memory write under a leaf spinlock; the PL011 TX interrupt drains ring ->
//   FIFO. In the HEALTHY case the post-push kick moves the bytes straight into a
//   non-full FIFO and TXIM is never even armed -- behaviour matches the old
//   direct path minus the spin, and per byte it trades an MMIO FR read + DR
//   write for a spinlock + a memory store (a win, especially under HVF where
//   each MMIO is a vmexit).
//
//   The WRITER ROLE makes a whole cons_output_write call atomic against other
//   console writers. It is REQUIRED because a write larger than the ring must
//   sleep for room, dropping the ring lock -- so the ring lock alone can never
//   span the call. This is the audited srvconn.c::chan_role_acquire shape
//   (#354 / CF-3 B) reused in structure: park on a poll_waiter_list with
//   register-then-observe, TSLEEP_INTR unwind, re-contend on wake.
//
// The two ring producers have OPPOSITE blocking contracts, and the asymmetry is
// load-bearing -- a change that blurs it is a bug:
//   - cons_output_write runs in PROCESS context (spoor_write_common holds no
//     lock across dev->write and documents it as blocking), so it MAY sleep for
//     room, and does.
//   - echo from cons_rx_input runs in IRQ context, so it must NEVER sleep: it
//     pushes non-blocking and DROPS on a full ring (a tty overrun -- the same
//     disposition the drain ring uses).
//
// Exactly ONE thread can ever wait on g_cons_tx_room, because only the role
// holder pushes-with-wait and the role is exclusive. THAT is what makes a
// single-waiter Rendez sound here, where the role itself needs a waiter list.
// If a second waiter is ever introduced this must become a poll_waiter_list.
// ---------------------------------------------------------------------------

#define CONS_TX_RING_SIZE  8192u   // power of two (mask-indexed)
_Static_assert((CONS_TX_RING_SIZE & (CONS_TX_RING_SIZE - 1u)) == 0u,
               "CONS_TX_RING_SIZE must be a power of two");
// The role writer's push UNIT (ARCH 23.5.2 "UNIT ATOMICITY"): cons_output_write
// stages up to this many COOKED bytes and pushes them under one lock hold. A
// console line is far below it, so the common write is one unit; a longer
// write spans chunks cut at NL boundaries. Bounded so the stack stage stays
// small and a unit can always fit an empty ring.
#define CONS_TX_STAGE      512u
_Static_assert(CONS_TX_STAGE <= CONS_TX_RING_SIZE, "a chunk must fit an empty ring");
_Static_assert(CONS_ECHO_MAX <= CONS_TX_RING_SIZE, "an echo unit must fit an empty ring");

// #67 inherited, NOT weakened: a stalled host consumer stops the TX IRQ, so the
// room-wait is DEADLINED and a timeout drops the remainder of the write (a short
// write). A bounded-but-lossy console is strictly sounder than a wedged writer.
// Matched to UART_TX_SPIN_MAX_NS so the worst-case per-write stall is the same
// order as the direct path it replaces.
#define CONS_TX_ROOM_WAIT_NS  (20ull * 1000ull * 1000ull)   // 20 ms

struct cons_tx {
    spin_lock_t lock;                  // irqsave: the TX IRQ drains under it
    u8          ring[CONS_TX_RING_SIZE];
    u32         head;                  // next byte to hand the FIFO
    u32         tail;                  // next slot to fill
    u32         count;
    u64         gone;                  // bytes that have left it, ever
    u32         kept;                  // room that nobody else takes: a line of the kernel's waits for it
    bool        unread;                // two seconds were waited for, and nothing has left it since
    bool        armed;                 // the IRQ-driven path is live (post-GIC)
    bool        writing;               // the writer role (one cons_output_write)
    u32         dropped;               // overrun + deadline drops (diagnostic)
    u32         room_waits;            // times a writer entered the room-wait (diagnostic)
    struct poll_waiter_list role_waiters;
};

static struct cons_tx g_cons_tx = {
    .lock         = SPIN_LOCK_INIT,
    .role_waiters = POLL_WAITER_LIST_INIT,
};

// Single-waiter by construction -- see the header comment.
static struct Rendez g_cons_tx_room = RENDEZ_INIT;

#ifdef KERNEL_TESTS
static u64 g_cons_tx_room_wait_ns = CONS_TX_ROOM_WAIT_NS;
static u64 cons_tx_room_wait_ns(void) { return __atomic_load_n(&g_cons_tx_room_wait_ns, __ATOMIC_RELAXED); }

// A sleep asks its condition once more at its deadline, so a writer whose wake was lost would go on
// 20 ms later all the same. A test that asks for the wake sets the deadline far; 0 is the ordinary one.
void cons_test_tx_room_wait_far(u64 ns) {
    __atomic_store_n(&g_cons_tx_room_wait_ns, ns ? ns : CONS_TX_ROOM_WAIT_NS, __ATOMIC_RELAXED);
}
#else
static u64 cons_tx_room_wait_ns(void) { return CONS_TX_ROOM_WAIT_NS; }
#endif

// #75-audit F6: count + writing (and kept) are written under g_cons_tx.lock but read
// LOCKLESSLY in the tsleep conds (cons_tx_has_room / cons_tx_role_free) and the
// test hook -- a mixed atomic/non-atomic access to one object is a C11 data race
// (the cons_count_store/load precedent, cons.c above). RELAXED is sufficient:
// the no-lost-wake ordering comes from the rendez lock (a stale read only costs
// an extra cond re-check), not from these accesses.
static inline u32  tx_count_load(void)      { return __atomic_load_n(&g_cons_tx.count, __ATOMIC_RELAXED); }
static inline void tx_count_store(u32 v)    { __atomic_store_n(&g_cons_tx.count, v, __ATOMIC_RELAXED); }
// How many bytes may go in now.
static inline u32 tx_room(void) {
    const u32 taken = tx_count_load() + __atomic_load_n(&g_cons_tx.kept, __ATOMIC_RELAXED);
    return taken < CONS_TX_RING_SIZE ? CONS_TX_RING_SIZE - taken : 0u;
}
static inline bool tx_writing_load(void)    { return __atomic_load_n(&g_cons_tx.writing, __ATOMIC_RELAXED); }
static inline void tx_writing_store(bool v) { __atomic_store_n(&g_cons_tx.writing, v, __ATOMIC_RELAXED); }

// Pop ring -> FIFO while the FIFO has room, then re-evaluate TXIM in the SAME
// critical section. Deciding the ring's state and the interrupt's state together
// is what makes "a non-empty ring left with TX interrupts off" -- the silent
// console wedge -- unrepresentable. Caller holds g_cons_tx.lock.
static void cons_tx_drain_locked(void) {
    while (tx_count_load() != 0u) {
        if (!uart_tx_try_putc((char)g_cons_tx.ring[g_cons_tx.head])) break;  // FIFO full
        g_cons_tx.head = (g_cons_tx.head + 1u) & (CONS_TX_RING_SIZE - 1u);
        g_cons_tx.gone++;
        g_cons_tx.unread = false;
        tx_count_store(tx_count_load() - 1u);
    }
    uart_tx_irq_set_enabled(tx_count_load() != 0u);
}

// The TX IRQ arm (IRQ context, IRQs masked at PSTATE). Called from
// uart_irq_handler on MIS.TXMIS.
void cons_tx_drain_from_irq(void) {
    irq_state_t s = spin_lock_irqsave(&g_cons_tx.lock);
    uart_tx_irq_clear();                 // clear-first, the #172 RX discipline
    u32 before = tx_count_load();
    cons_tx_drain_locked();
    bool freed = (tx_count_load() < before);
    spin_unlock_irqrestore(&g_cons_tx.lock, s);

    // Wake OUTSIDE the ring lock (the cons_drain_tap discipline): wakeup() takes
    // the rendez lock. g_cons_tx.lock nests only the g_uart_imsc_lock LEAF (via
    // uart_tx_irq_set_enabled, which takes nothing further), so it is a leaf
    // w.r.t. every wait-lock; waking outside it keeps the order acyclic. wakeup()
    // is the only IRQ-safe wake primitive (LS-8a).
    if (freed) wakeup(&g_cons_tx_room);
}

// For a console that no interrupt reaches: what one would do, by the clock. The direct path, which
// waits at the wire byte for byte and under its caller's locks, is the boot's alone. An AUX UART's
// 8 places make 4000 characters a second of it.
#define CONS_TX_POLL_NS (2ull * 1000ull * 1000ull)
static struct Rendez g_cons_tx_poll      = RENDEZ_INIT;     // the ring is empty
static struct Rendez g_cons_tx_poll_tick = RENDEZ_INIT;     // something stays in it, and nobody ends this one early
static bool g_cons_tx_polled;

static int cons_tx_never(void *arg) {
    (void)arg;
    return 0;
}

#ifdef KERNEL_TESTS
bool cons_test_tx_polled(void) { return __atomic_load_n(&g_cons_tx_polled, __ATOMIC_RELAXED); }

bool cons_test_tx_poll_rests(void) {
    const irq_state_t s = spin_lock_irqsave(&g_cons_tx_poll.lock);
    const bool rests = g_cons_tx_poll.waiter != NULL;
    spin_unlock_irqrestore(&g_cons_tx_poll.lock, s);
    return rests;
}

static bool g_cons_tx_poll_ends;
static bool cons_tx_poll_ends(void) { return __atomic_load_n(&g_cons_tx_poll_ends, __ATOMIC_ACQUIRE); }
void cons_test_tx_poll_ends(bool on) {
    __atomic_store_n(&g_cons_tx_poll_ends, on, __ATOMIC_RELEASE);
    if (on) wakeup(&g_cons_tx_poll);
}
#else
static bool cons_tx_poll_ends(void) { return false; }
#endif

static int cons_tx_not_empty(void *arg) {
    (void)arg;
    return tx_count_load() != 0u || cons_tx_poll_ends();
}

// An empty ring needs no clock. The ring's lock, which the first drain takes, is what makes a
// byte that somebody leaves before that seen here, and the flag seen by whoever leaves one later.
void cons_tx_poll_main(void) {
    __atomic_store_n(&g_cons_tx_polled, true, __ATOMIC_RELAXED);
    while (!cons_tx_poll_ends()) {
        cons_tx_drain_from_irq();
        if (tx_count_load() != 0u) (void)tsleep(&g_cons_tx_poll_tick, cons_tx_never, NULL, timer_now_ns() + CONS_TX_POLL_NS);
        else (void)tsleep(&g_cons_tx_poll, cons_tx_not_empty, NULL, 0);
    }
    __atomic_store_n(&g_cons_tx_polled, false, __ATOMIC_RELAXED);
}

// By everybody who has sent what the wire took and may have left bytes behind, with the ring's lock
// given back. Where there is an interrupt it was turned on for them.
static void cons_tx_poll_wake(void) {
    if (__atomic_load_n(&g_cons_tx_polled, __ATOMIC_RELAXED) && tx_count_load() != 0u) wakeup(&g_cons_tx_poll);
}

// Arm the ring. Until this runs (pre-GIC boot), every byte takes the
// direct bounded uart_putc. The ring is empty at arm time, so the transition cannot reorder.
void cons_tx_arm(void) {
    irq_state_t s = spin_lock_irqsave(&g_cons_tx.lock);
    __atomic_store_n(&g_cons_tx.armed, true, __ATOMIC_RELAXED);
    spin_unlock_irqrestore(&g_cons_tx.lock, s);
}

// The extinction winner's claim of the TX ring (the second of the three
// EXTINCTION-line tearing sources; the vault's seam-extinction-line-unserialized).
//
// Every steady-state console producer pushes its unit under g_cons_tx.lock
// (cons_tx_push_bulk) and every ring->FIFO drain pops under it (the TX IRQ arm,
// cons_tx_kick, cons_tx_drain_until) -- so a CPU that HOLDS this lock owns the wire:
// no peer can put a byte into the FIFO between the winner's "\n" and its
// "EXTINCTION: ...\n". The predecessor here (cons_tx_flush_for_dump) took the
// lock by ONE trylock, drained, and RELEASED it -- so a peer mid-push made it
// skip, and even when it did flush, the release let the next push land inside
// the banner. The one case it declined to handle was precisely the tear.
//
// The lock, not the writer role. The role (g_cons_tx.writing) serializes whole
// cons_output_write calls but the DRAIN never consults it (main#144): bytes a
// peer already pushed would still pop into the FIFO from cpu0's TX IRQ or a
// peer's kick. The ring lock covers both the push and the pop, and a healthy
// peer holds it only for one bounded push or one FIFO-depth drain -- microseconds
// -- where the role is held across a whole write, room-waits included.
//
// Three properties, each deliberate, each different from the console-word claim
// one file over (extinction_claim_console): that word's holder is a dying peer
// that never releases, so a spin there could only burn its bound -- TRY-ONCE is
// right for it. This lock's holder is a HEALTHY peer that WILL release, so:
//   - BOUNDED SPIN, not try-once: wall clock (the #67 shape) with an iteration
//     backstop for a frozen or not-yet-running timer. Past the bound we give up
//     and the caller emits unserialized -- torn beats silent, the same asymmetry
//     the console claim chose -- and REPORTS the miss after the dump.
//   - RAW, never counted (spin_trylock_raw): the counted variants read
//     current_thread() through TPIDR_EL1, state a crash may have destroyed; a
//     fault inside the claim would replace the banner with a recursion note.
//   - IRQs are masked FIRST, and never restored: with the ring lock held on this
//     CPU, its own TX IRQ arm (cons_tx_drain_from_irq -> spin_lock_irqsave)
//     would self-deadlock -- a silent hang in place of the dump. The caller
//     parks in _torpor, so nothing is owed back.
//
// HELD FOREVER on success. Peers that reach for the ring after this spin
// IRQ-masked on a dead machine -- the intended effect (a poor man's IPI_HALT
// for anyone touching the console; the real one is the third source, still a
// reservation in smp.h). Hence the same interface split as the console word: the
// core runs on a CALLER-SUPPLIED lock so a test can exercise the bound and the
// return-holding contract, and nothing exports a claim of the LIVE ring -- a
// test that took it would silence the console for every test after it.
//
// The flush on success is the FULL bounded ring (the healthy cons_tx_drain_until's
// loop shape, drained through the non-spinning try_putc, no TXIM re-eval, no
// nested lock): with the lock held forever, whatever the pre-crash ring still
// holds when we stop draining is lost, where the predecessor's one-FIFO flush
// let the rest trickle out after the dump. Bounded: each pass either empties
// the ring, or moves >= 1 byte after a bounded FIFO wait, or moves nothing
// (a stalled host consumer -- nobody is reading) and stops.
#define CONS_TX_CLAIM_MAX_NS    (20ull * 1000ull * 1000ull)   // 20 ms wall clock, the #67 shape
#define CONS_TX_CLAIM_MAX_ITERS (1u << 20)                     // backstop: frozen / pre-init timer

static bool g_cons_tx_claimed_for_dump;

// Which CPU holds the claim, so the owner re-entering (the classic seed:
// extinction -> halls_dump faults -> ... -> exception.c's el1_sync_runaway on
// the SAME CPU) is answered "held" at once instead of burning the bound on a
// lock it already holds and then reporting a miss it did not have.
static u8 g_cons_tx_claim_owner[DTB_MAX_CPUS];

VISIBLE_IF_KERNEL_TESTS
bool cons_tx_claim_core(spin_lock_t *l) {
    u32 iters = 0;
    u64 t0 = 0;   // anchored lazily on the FIRST miss (0 = unset / pre-init -> backstop governs)
    for (;;) {
        if (spin_trylock_raw(l)) return true;
        if (++iters >= CONS_TX_CLAIM_MAX_ITERS) return false;
        u64 now = timer_now_ns();                          // 0 before timer_init
        if (t0 == 0) t0 = now;
        else if (now - t0 >= CONS_TX_CLAIM_MAX_NS) return false;
        __asm__ __volatile__("yield" ::: "memory");
    }
}

bool cons_tx_claim_for_dump(void) {
    __asm__ __volatile__("msr daifset, #2" ::: "memory");   // never restored: the caller parks
    // Before the MMU the lock's exclusive need not complete, only this CPU runs,
    // and nothing has been staged: there is nothing to serialize against.
    if (extinction_mmu_off()) return true;
    unsigned cpu = smp_cpu_idx_self();
    if (cpu >= DTB_MAX_CPUS) cpu = 0;
    if (g_cons_tx_claim_owner[cpu]) return true;             // already ours (see above); nothing left to flush
    if (!cons_tx_claim_core(&g_cons_tx.lock)) return false;
    g_cons_tx_claim_owner[cpu] = 1u;
    __atomic_store_n(&g_cons_tx_claimed_for_dump, true, __ATOMIC_RELAXED);
    for (u32 pass = 0; pass <= CONS_TX_RING_SIZE; pass++) {
        while (tx_count_load() != 0u) {
            if (!uart_tx_try_putc((char)g_cons_tx.ring[g_cons_tx.head])) break;   // FIFO full
            g_cons_tx.head = (g_cons_tx.head + 1u) & (CONS_TX_RING_SIZE - 1u);
            tx_count_store(tx_count_load() - 1u);
        }
        uart_tx_drain_sync();                          // bounded: wait the FIFO out
        if (tx_count_load() == 0u) break;              // ring empty and on the wire
        if (!uart_tx_fifo_empty()) break;              // the bound fired with bytes still queued: nobody is reading; stop
    }
    return true;
}

#ifdef KERNEL_TESTS
// The clean-boot witness (see the test): FALSE unless an extinction claimed the
// live ring, and it must STAY false -- a spurious claim is a dead console.
bool cons_tx_claimed_for_dump(void) {
    return __atomic_load_n(&g_cons_tx_claimed_for_dump, __ATOMIC_RELAXED);
}
#endif // KERNEL_TESTS

// Drains the ring to the wire until `reached` says so, which is asked under the ring's lock
// after each drain. For a HEALTHY caller in process context, which holds no spin lock, unlike
// cons_tx_claim_for_dump's raw try-spin for the dying machine: the lock is held until the FIFO
// is full, and QEMU's never is.
//
// False after two seconds. A wait of uart_tx_drain_sync that runs out says little: on a wire of
// finite speed the TX interrupt keeps the FIFO full while the ring has bytes. A wire that let
// nothing go in all that time has no reader, and nobody waits for it again until something goes.
#define CONS_TX_FLUSH_MAX_NS (2ull * 1000ull * 1000ull * 1000ull)   // a full ring at 115200 baud takes 0.7 s
static bool cons_tx_drain_until(bool (*reached)(void *), void *arg) {
    const u64 begun = timer_now_ns();
    u64 at_first = 0;
    for (u32 i = 0;; i++) {
        const bool over = i > CONS_TX_RING_SIZE || timer_now_ns() - begun >= CONS_TX_FLUSH_MAX_NS;
        irq_state_t s = spin_lock_irqsave(&g_cons_tx.lock);
        const u64 before = g_cons_tx.gone;
        if (i == 0u) at_first = before;
        cons_tx_drain_locked();              // ring -> FIFO (as much as fits) + TXIM re-eval
        const u64 gone = g_cons_tx.gone;
        const bool done = reached(arg);
        if (over && !done && gone == at_first) g_cons_tx.unread = true;
        const bool unread = g_cons_tx.unread;
        spin_unlock_irqrestore(&g_cons_tx.lock, s);
        if (gone != before) wakeup(&g_cons_tx_room);   // as cons_tx_drain_from_irq does
        if (done || over || unread) {
            cons_tx_poll_wake();                 // whoever left what stays here has told it, or does so next
            return done;
        }
        (void)uart_tx_drain_sync();          // FIFO full -> wait it out, then drain more
        sched_loop_offer(SCHED_LOOP_STRIDE - 1u);
    }
}

// What goes in is printed, whether the wire ever takes it or not: it is in the record from here.
static void cons_tx_put_locked(const u8 *b, u32 n) {
    uart_keep(b, n);
    for (u32 i = 0; i < n; i++) {
        g_cons_tx.ring[g_cons_tx.tail] = b[i];
        g_cons_tx.tail = (g_cons_tx.tail + 1u) & (CONS_TX_RING_SIZE - 1u);
    }
    tx_count_store(tx_count_load() + n);
}

static bool tx_is_empty(void *arg) {
    (void)arg;
    return tx_count_load() == 0u;
}

// `arg`: what `gone` is when all is out that lay in the ring at first.
static bool tx_has_sent(void *arg) { return g_cons_tx.gone >= *(const u64 *)arg; }

// `arg`: a line, which goes in as soon as there is room for the whole of it.
static bool tx_has_taken(void *arg) {
    const struct cons_diag_line *l = arg;
    if (CONS_TX_RING_SIZE - tx_count_load() < l->len) return false;
    cons_tx_put_locked(l->buf, l->len);
    return true;
}

// Push a UNIT of `n` bytes under ONE lock hold (ARCH 23.5.2 "UNIT ATOMICITY").
// The atomicity of every producer's unit is exactly this: no peer's push can
// land inside it, because every peer pushes its own unit under the same lock.
// Returns the number pushed. `all_or_nothing`: a unit that does not fit is
// dropped WHOLE (0 pushed; `dropped += n` under the same hold) -- the
// IRQ-context disposition, where a partial unit (half an echo erase, a torn
// diagnostic) is worse than none. Otherwise pushes what fits (the process-
// context writer, which room-waits for the rest). Pre-arm every byte takes the
// direct bounded path and the whole unit always succeeds.
static u32 cons_tx_push_bulk(const u8 *b, u32 n, bool all_or_nothing) {
    if (n == 0u) return 0u;
    irq_state_t s = spin_lock_irqsave(&g_cons_tx.lock);
    if (!g_cons_tx.armed) {
        spin_unlock_irqrestore(&g_cons_tx.lock, s);
        for (u32 i = 0; i < n; i++) uart_putc((char)b[i]);   // pre-GIC boot path: direct, bounded (#67)
        return n;
    }
    u32 room = tx_room();
    u32 take = (n <= room) ? n : room;
    if (all_or_nothing && take != n) {
        g_cons_tx.dropped += n;
        uart_keep(b, n);
        spin_unlock_irqrestore(&g_cons_tx.lock, s);
        return 0u;
    }
    cons_tx_put_locked(b, take);
    spin_unlock_irqrestore(&g_cons_tx.lock, s);
    return take;
}

#ifdef KERNEL_TESTS
// Test hook: a NON-consuming copy from the ring head. The unit tests' witness --
// a torn unit is provable only by reading the ring's byte order back, with the
// UART stalled so the bytes stay where the pushes put them.
u32 cons_test_tx_ring_peek(u8 *out, u32 n) {
    irq_state_t s = spin_lock_irqsave(&g_cons_tx.lock);
    u32 have = tx_count_load();
    u32 take = (n < have) ? n : have;
    u32 h = g_cons_tx.head;
    for (u32 i = 0; i < take; i++) {
        out[i] = g_cons_tx.ring[h];
        h = (h + 1u) & (CONS_TX_RING_SIZE - 1u);
    }
    spin_unlock_irqrestore(&g_cons_tx.lock, s);
    return take;
}
#endif

// Hand the FIFO whatever it will take now + (re)arm TXIM for the remainder.
static void cons_tx_kick(void) {
    irq_state_t s = spin_lock_irqsave(&g_cons_tx.lock);
    if (g_cons_tx.armed) cons_tx_drain_locked();
    spin_unlock_irqrestore(&g_cons_tx.lock, s);
    cons_tx_poll_wake();
}

static void cons_tx_count_drop(void) {
    irq_state_t s = spin_lock_irqsave(&g_cons_tx.lock);
    g_cons_tx.dropped++;
    spin_unlock_irqrestore(&g_cons_tx.lock, s);
}

// Counts ENTRIES to the room-wait, not completed sleeps: the preceding kick may
// have freed a slot, in which case tsleep's cond is already true and returns at
// once. A rising count is the console telling you writers are back-pressuring on
// a slow consumer -- the diagnostic sibling of `dropped`, which counts the ones
// that gave up. Taking the ring lock here is free: the caller is about to sleep.
static void cons_tx_count_room_wait(void) {
    irq_state_t s = spin_lock_irqsave(&g_cons_tx.lock);
    g_cons_tx.room_waits++;
    spin_unlock_irqrestore(&g_cons_tx.lock, s);
}

static int cons_tx_has_room(void *arg) {
    (void)arg;
    return (int)(tx_room() != 0u);
}

static int cons_tx_role_free(void *arg) {
    (void)arg;
    return (int)!tx_writing_load();
}

// Claim the writer role, parking until it frees. The audited chan_role_acquire
// (#354) shape. Returns 0 with the role HELD (caller MUST release), or
// TSLEEP_INTR on a #811 death-interrupt with the role NOT held, or -- only when
// `caught_ok` -- TSLEEP_NOTEINTR for a caught note (ARCH 8.8.3), role NOT held.
static int cons_tx_role_acquire(bool caught_ok) {
    for (;;) {
        irq_state_t s = spin_lock_irqsave(&g_cons_tx.lock);
        if (!tx_writing_load()) {
            tx_writing_store(true);
            spin_unlock_irqrestore(&g_cons_tx.lock, s);
            return 0;
        }
        // Held -- park on the role list. register-then-observe: the hook is
        // registered under g_cons_tx.lock BEFORE the flag is re-sampled by
        // tsleep under the waiter's own rendez lock, so a concurrent release's
        // clear-then-wake is either captured by the cond re-check or delivered
        // to the registered hook (I-9; poll.tla). The stack Rendez/hook are
        // unregistered below before this frame pops (poll.tla NoStaleHook).
        struct Rendez      pr;
        struct poll_waiter pw;
        rendez_init(&pr);
        poll_waiter_init(&pw, &pr);
        poll_waiter_list_register(&g_cons_tx.role_waiters, &pw);
        spin_unlock_irqrestore(&g_cons_tx.lock, s);

        int ts = caught_ok ? tsleep_noteintr(&pr, cons_tx_role_free, NULL, 0)
                           : tsleep(&pr, cons_tx_role_free, NULL, 0);
        poll_waiter_list_unregister(&pw);
        if (ts == TSLEEP_INTR || ts == TSLEEP_NOTEINTR) return ts;
        // AWOKEN -- loop and re-contend (another writer may have won).
    }
}

#ifdef KERNEL_TESTS
// #75 test hooks. The RING is exercised by every byte of console output on
// every boot (a ring bug means no boot at all), so it needs no dedicated test;
// the ROLE does -- it is the mechanism that makes a write call-atomic, and its
// absence is silent until two CPUs happen to interleave. These let a test hold
// the role from one thread and prove a second writer PARKS rather than emitting.
void cons_test_tx_role_hold(void) {
    irq_state_t s = spin_lock_irqsave(&g_cons_tx.lock);
    tx_writing_store(true);
    spin_unlock_irqrestore(&g_cons_tx.lock, s);
}

bool cons_test_tx_role_held(void) {
    return tx_writing_load();
}
#endif


static void cons_tx_role_release(void) {
    irq_state_t s = spin_lock_irqsave(&g_cons_tx.lock);
    tx_writing_store(false);
    spin_unlock_irqrestore(&g_cons_tx.lock, s);
    // Clear-then-wake, outside the lock (the release side of register-then-observe).
    poll_waiter_list_wake(&g_cons_tx.role_waiters);
}

// #152: let a KERNEL diagnostic emitter take the same writer role EL0 output
// takes, so that a peer's cons_output_write on another CPU cannot come between
// its lines.
//
// WHY THIS EXISTS RATHER THAN ROUTING THE CALLER THROUGH cons_output_write:
// the kernel's diagnostics already carry their own CRLF (cons_diag_line_puts
// writes NL as CR NL unconditionally), while cons_output_write applies ONLCR only when
// the flag is SET -- and `g_cons.termios` is BSS-zero at boot and set later by
// the session chain, so at the "Thylacine boot OK" instant the flag state is
// INDETERMINATE. Routing through it would make the wire bytes of a tooling-ABI
// line depend on how far the boot had got. This pair adds the serialization
// without touching the bytes.
//
// The flush inside begin() is the other half of the same guarantee, and it must
// happen UNDER the role: a flush alone (the #75-audit F3 fix) drains what is
// ALREADY queued, but a peer that starts a cons_output_write immediately
// afterwards refills the ring before the caller's lines are in it. Holding the
// role first is what stops that -- the peer parks.
//
// Returns false only when a #811 death interrupted the park, in which case the
// caller emits unserialized rather than silently dropping the line. A caught
// note never ends this park: a diagnostic line is not the call's to abandon.
bool cons_kernel_writer_begin(void) {
    if (cons_tx_role_acquire(false) != 0) return false;
    (void)cons_tx_drain_until(tx_is_empty, NULL);
    return true;
}

void cons_kernel_writer_end(void) { cons_tx_role_release(); }

bool cons_kernel_flush(void) {
    irq_state_t s = spin_lock_irqsave(&g_cons_tx.lock);
    u64 upto = g_cons_tx.gone + tx_count_load();
    spin_unlock_irqrestore(&g_cons_tx.lock, s);
    return cons_tx_drain_until(tx_has_sent, &upto);
}

#ifdef KERNEL_TESTS
// #75 test hook -- the release half of cons_test_tx_role_hold.
void cons_test_tx_role_drop(void) { cons_tx_role_release(); }

// #75-audit F2 test hooks. The role has a test (above); the ROOM-WAIT and the
// #67 DEADLINE did not -- cons_emit_wait short-circuits on echo capture BEFORE
// cons_tx_push_nowait, so the role test never reaches the ring at all. These let
// a test stall the UART (uart_test_tx_stall), fill the ring for real, and drive
// both legs deterministically.
//
// cons_test_tx_ring_free discards `n` bytes from the ring HEAD *without* writing
// them to the UART. Discarding is what keeps the test HONEST about the console:
// its filler is a ring's worth, thousands of bytes, and a test that flooded the
// boot log to prove a point would be manufacturing the next harness-blindness
// bug (#74/#85/#87) in order to test this one.
//
// `wake` is the load-bearing parameter, not a convenience. Passing FALSE frees
// room WITHOUT waking, which is the only way to set up the state the I-9 leg
// actually needs: a writer still parked while the ring has room. From there the
// test unstalls and calls the REAL cons_tx_drain_from_irq over the couple of
// bytes left, so the wake under test is production's freed-gated wakeup() --
// not a re-implementation of it here. (tsleep re-checks its cond only on a wake,
// so a silent free leaves the sleeper parked exactly as required.)
u32 cons_test_tx_ring_free(u32 n, bool wake) {
    irq_state_t s = spin_lock_irqsave(&g_cons_tx.lock);
    u32 have  = tx_count_load();
    u32 freed = (n < have) ? n : have;
    g_cons_tx.head = (g_cons_tx.head + freed) & (CONS_TX_RING_SIZE - 1u);
    g_cons_tx.gone += freed;
    g_cons_tx.unread = false;
    tx_count_store(have - freed);
    uart_tx_irq_set_enabled(tx_count_load() != 0u);
    spin_unlock_irqrestore(&g_cons_tx.lock, s);
    if (wake && freed != 0u) wakeup(&g_cons_tx_room);
    return freed;
}

u32 cons_test_tx_ring_count(void) {
    irq_state_t s = spin_lock_irqsave(&g_cons_tx.lock);
    u32 c = tx_count_load();
    spin_unlock_irqrestore(&g_cons_tx.lock, s);
    return c;
}

// Read under the lock: `dropped` is written under it, and a lockless read would
// be the C11 mixed-access race the F6 fix removed elsewhere in this file.
u32 cons_test_tx_dropped(void) {
    irq_state_t s = spin_lock_irqsave(&g_cons_tx.lock);
    u32 d = g_cons_tx.dropped;
    spin_unlock_irqrestore(&g_cons_tx.lock, s);
    return d;
}

// The park OBSERVABLE. Without it a test can only INFER that a writer parked
// ("it ran and has not finished"), which is both timing-dependent and vacuous if
// the test frees a slot before the writer reaches the wait. A rising count is
// proof it got there.
u32 cons_test_tx_room_waits(void) {
    irq_state_t s = spin_lock_irqsave(&g_cons_tx.lock);
    u32 w = g_cons_tx.room_waits;
    spin_unlock_irqrestore(&g_cons_tx.lock, s);
    return w;
}

void cons_test_tx_disarm(void) { __atomic_store_n(&g_cons_tx.armed, false, __ATOMIC_RELAXED); }

bool cons_test_tx_armed(void) {
    irq_state_t s = spin_lock_irqsave(&g_cons_tx.lock);
    bool a = g_cons_tx.armed;
    spin_unlock_irqrestore(&g_cons_tx.lock, s);
    return a;
}

// DISPLAY-MODES.md 1b: the serial-silence flag, for the regression test to
// assert the consctl verb applied. Lockless relaxed read (same as production).
bool cons_test_serial_silent(void) {
    return cons_serial_silent_load();
}
bool cons_test_log_serial(void) {
    return cons_log_serial_load();
}
#endif

// DISPLAY-MODES.md 1b (audit F2): restore serial output unconditionally. The SAK
// path (proc_console_sak) calls this so the operator's trusted-path prompt is
// visible on the emergency serial medium even if a renderer had silenced it --
// TRUSTED-PATH.md section 7 keeps the trusted path ON serial for virtio-gpu
// media, so a muted serial there is a trusted-path gap. Lockless relaxed store
// (the flag carries no happens-before obligation); callable from any context.
void cons_serial_silent_clear(void) {
    cons_serial_silent_store(false);
}

#ifdef KERNEL_TESTS
// Exported so the test asserts against the REAL constants instead of mirroring
// them -- a silently-drifted mirror is its own bug class (the struct t_stat
// lesson: a per-mirror size assert proves only that mirror's self-consistency).
u32 cons_test_tx_ring_capacity(void)  { return CONS_TX_RING_SIZE; }
u64 cons_test_tx_room_wait_ns(void)   { return CONS_TX_ROOM_WAIT_NS; }
#endif

// LS-8b: the echo / output sink. Console echo (cons_rx_input) AND program output
// (cons_output_write) emit one cooked byte through cons_emit. In production it is
// uart_putc; a test enables capture (cons_test_echo_capture) to buffer the bytes
// instead -- so a test can assert EXACTLY what was echoed AND the ECHO-off
// no-output property. g_cons_echo_capture is ALWAYS false in production (only the
// test hook sets it), so the production emit is a single never-taken branch then
// uart_putc; the capture buffer is single-threaded test state (the UP test
// harness drives it), never touched concurrently. CAVEAT (audit F3): the capture
// buffer is NOT lock-protected -- a test must never enable capture while a live
// UART RX IRQ could fire cons_rx_input -> cons_emit on another CPU (the LS-CI
// interactive harness in particular). At v1.0 capture is strictly UP test-time,
// so this cannot arise; the guard is the discipline, not a lock.
static u8   g_cons_echo_cap[1024];
static u32  g_cons_echo_cap_len;
static bool g_cons_echo_capture;

static void cons_echo_capture_take(const u8 *b, u32 n) {
    for (u32 i = 0; i < n && g_cons_echo_cap_len < sizeof(g_cons_echo_cap); i++)
        g_cons_echo_cap[g_cons_echo_cap_len++] = b[i];
}

// The IRQ-context emit (echo from cons_rx_input): one UNIT, non-blocking,
// all-or-nothing. It must never sleep, so a unit the ring cannot take is
// DROPPED WHOLE (a tty overrun, the drain-ring disposition -- and whole because
// half a "\b \b" is a visible lie). Kick immediately: echo is <= CONS_ECHO_MAX
// bytes and typing latency is user-visible, so it does not batch.
static void cons_emit_bulk(const u8 *b, u32 n) {
    if (n == 0u) return;
    // G-4: the drain tap fires FIRST and unconditionally of the capture mode
    // -- the tap models the renderer's view (which sees the byte stream
    // regardless of where the serial side lands), and a test with capture ON
    // can then assert drain content with the UART suppressed. Tap, release,
    // THEN push: the two leaf locks are never nested.
    cons_drain_tap_bulk(b, n);
    // DISPLAY-MODES.md 1b: when a renderer owns the display, EL0 output is
    // silenced on the serial sink (the tap above already gave the renderer its
    // copy). Gate AFTER the tap and BEFORE the capture stand-in, so silence
    // suppresses the serial sink whole -- kernel diagnostics + the banner never
    // come through here, so they are unaffected. The silence is
    // conditioned on `drain_armed` (a renderer is actually receiving the tap):
    // if the renderer dies, the drain disarms and serial output RESUMES -- else
    // a dead renderer would strand the console with no sink at all (audit F1).
    if (cons_serial_silent_load() && drain_armed_load()) return;
    if (g_cons_echo_capture) { cons_echo_capture_take(b, n); return; }
    if (cons_tx_push_bulk(b, n, true) == n) cons_tx_kick();
}

// The serial half: what the ring took of the chunk before the line stopped taking, the
// writer's death or a caught note.
static u32 cons_serial_push_wait(const u8 *b, u32 n, bool *intr) {
    if (g_cons_echo_capture) {
        cons_echo_capture_take(b, n);
        return n;
    }
    u32 done = 0u;
    for (;;) {
        done += cons_tx_push_bulk(b + done, n - done, false);
        if (done == n) break;
        cons_tx_kick();
        cons_tx_count_room_wait();
        int ts = tsleep_noteintr(&g_cons_tx_room, cons_tx_has_room, NULL,
                                 timer_now_ns() + cons_tx_room_wait_ns());
        if (ts == TSLEEP_INTR) break;                       // #811 death -> short write
        if (ts == TSLEEP_NOTEINTR) {                        // caught note -> short write
            *intr = true;
            break;
        }
        if (ts == TSLEEP_TIMEDOUT) {                        // #67 stalled consumer
            cons_tx_count_drop();
            break;                                          // drop the rest -> short write
        }
    }
    return done;
}

// The PROCESS-context emit used by cons_output_write (role held): one staged
// chunk. Pushes what fits under one hold -- a chunk that fits is therefore
// contiguous against every other producer -- and on a full ring kicks the
// FIFO then parks until the TX IRQ frees room, then pushes the rest. Returns
// the bytes accepted: < n only when the write must be cut short -- a #811
// death-interrupt, a caught note (ARCH 8.8.3), or the #67 deadline against a
// stalled host consumer. The caller then returns a SHORT WRITE, which is
// POSIX-legal and is the inherited "bounded-but-lossy console beats a wedged
// writer" disposition; it must never become a hang.
//
// The drain is tapped once. For what both sinks take on the same terms that is
// after the pushes, with what went out: the short count tells the caller what to
// send again, and a drain that already held the rest would show it twice once the
// caller did. Not per push either: a peer's unit can land between two pushes on
// the serial side, and one tap keeps the chunk a single unit in the drain all the
// same (ARCH 23.5.2).
//
// `loud`: the chunk is the log's, and reaches a silenced serial line too. `aside`: it
// stays off the screen besides.
//
// Where the screen decides, it has the whole chunk first and the count is the
// screen's: while the serial side is silenced, for the drain is the only sink then,
// and for a loud chunk that is not aside, whose writer speaks to the person there.
//
// I-9 (no lost wake): cons_tx_kick re-evaluates ring + TXIM under the ring lock,
// and cons_tx_drain_from_irq wakes AFTER releasing that lock, so a slot freed in
// the window between our full-observation and our park is either seen by
// tsleep's cond re-check (under the rendez lock) or delivered to this rendez.
static u32 cons_emit_bulk_wait(const u8 *b, u32 n, bool loud, bool aside, bool *intr) {
    if (n == 0u) return 0u;
    // DISPLAY-MODES.md 1b: serial silenced -> the EL0 write SUCCEEDS fully (the
    // bytes reached the renderer via the tap; the serial sink is intentionally
    // dropped). Returning n, never a short write, so the program never blocks or
    // sees an error for output it "produced". Gated on `drain_armed` (a live
    // renderer): a dead renderer disarms the drain and serial output resumes,
    // so silence never outlives the mirror that justifies it (audit F1).
    // A `loud` chunk goes to the serial line besides, silenced or not. The screen has
    // it whole by then, so a line that nobody takes from cuts the copy and not the chunk.
    const bool screens = !aside && drain_armed_load() && (loud || cons_serial_silent_load());
    if (screens) {
        cons_drain_tap_bulk(b, n);
        if (!loud) return n;
    }
    u32 done = cons_serial_push_wait(b, n, intr);
    if (screens) return n;
    if (!aside) cons_drain_tap_bulk(b, done);
    return done;
}

// ---------------------------------------------------------------------------
// #126: the NON-BLOCKING kernel diagnostic emit -- for a context that can
// neither sleep nor spin (IRQ context, or under a spinlock with IRQs masked).
//
// The direct arch emitters (uart_puts / uart_putdec / uart_puthex64) spin on a
// full TX FIFO for up to UART_TX_SPIN_MAX_NS PER BYTE before dropping it. That
// bound is per-BYTE and does NOT compose into a per-MESSAGE one, which is the
// whole bug: the #80 orphan diagnostic emits ~90 bytes back-to-back while
// holding g_proc_table_lock (which proc.c takes irqsave 40 times and plain 0
// times), so a stalled host consumer turned one adoption into ~1.8 s
// IRQ-masked with the global process-table lock held -- precisely the
// interrupt-dead stall #67's bound was introduced to prevent.
//
// The line API below routes the same bytes through the #75 TX ring instead:
// never spinning, dropping a line that does not fit WHOLE (the echo
// disposition, per unit), kicking the FIFO once per line. A stalled consumer
// therefore costs a bounded handful of MMIO accesses, not seconds. It also
// feeds the G-4 drain tap, so a kernel diagnostic reaches the framebuffer
// console and not only serial -- the #76 class, which every direct-path emit
// silently exhibits.
//
// CONTRACT: never sleeps, never spins, and takes only LEAF locks
// (g_cons_drain.lock; g_cons_tx.lock, which nests only the g_uart_imsc_lock
// leaf), waking outside them. So it is legal from IRQ context and from under
// any lock ordered above those -- the same path cons_emit_bulk already takes
// for echo from the UART RX IRQ, the most constrained context in the kernel.
//
// Pre-arm (early boot) cons_tx_push_bulk falls through to the direct bounded
// path, so output before cons_tx_arm() stays byte-identical.
// ---------------------------------------------------------------------------

// The kernel diagnostic LINE. #126 gave kernel diagnostics the ring (never
// spinning, never sleeping); this gives them the UNIT: a line is assembled on
// the CALLER's stack and pushed by ONE cons_tx_push_bulk, so a peer producer --
// a SYS_PUTS on another CPU, an echo from the RX IRQ -- lands before or after
// it, never inside it. The per-token API this replaces (cons_diag_puts + putdec
// + puthex64, eleven calls per orphan line) pushed each byte under its own lock
// hold, and a userspace posture line and a `proc: orphan` burst on two CPUs
// came out as `ttaappeessttrryydd` (thyla-pi, 2026-08-17): every lock release
// was an interleave point. A caller-owned object (not a per-CPU accumulator) is
// what makes it nesting-safe: an IRQ handler's diagnostic on the same CPU
// cannot splice into a process-context line half-assembled below it.
//
// CONTRACT (unchanged from #126): never sleeps, never spins, takes only LEAF
// locks (g_cons_drain.lock; g_cons_tx.lock, which nests only g_uart_imsc_lock),
// waking outside them -- legal from IRQ context and under any lock ordered
// above those. A line the ring cannot take is dropped WHOLE (dropped += len).
// Deliberately does NOT consult g_cons_echo_capture (unlike the emits): that
// buffer exists so a test can assert EXACTLY what was ECHOED, and a
// kernel diagnostic landing in it would corrupt the assertions it exists for.
// Pre-arm (early boot) the push falls through to the direct bounded path, so
// output before cons_tx_arm() stays byte-identical.
_Static_assert(CONS_DIAG_LINE_MAX <= CONS_TX_RING_SIZE,
               "an all-or-nothing unit larger than the ring would be dropped forever");

static void cons_diag_line_putc(struct cons_diag_line *l, u8 b) {
    if (l->len + 2u < l->cap) l->buf[l->len++] = b;   // keep room for "\r\n"
    else l->truncated = true;
}

void cons_diag_line_init(struct cons_diag_line *l, u8 *buf, u32 cap) {
    l->buf = buf;
    l->cap = cap < CONS_DIAG_LINE_MAX ? cap : CONS_DIAG_LINE_MAX;
    l->len = 0u;
    l->truncated = false;
}

void cons_diag_line_puts(struct cons_diag_line *l, const char *s) {
    if (!l || !s) return;
    for (; *s; s++) {
        // ONLCR, matching uart_puts byte-for-byte: QEMU's `-serial mon:stdio`
        // host tty does no CR translation, and a bare LF staircases on aurora's
        // VT (#76).
        if (*s == '\n') cons_diag_line_putc(l, (u8)'\r');
        cons_diag_line_putc(l, (u8)*s);
    }
}

void cons_diag_line_putdec(struct cons_diag_line *l, u64 v) {
    if (!l) return;
    char buf[21];                       // max u64 is 20 decimal digits
    int  i = 0;
    if (v == 0) {
        cons_diag_line_putc(l, (u8)'0');
        return;
    }
    while (v) { buf[i++] = (char)('0' + (v % 10)); v /= 10; }
    while (i > 0) cons_diag_line_putc(l, (u8)buf[--i]);   // reversed: high digit first
}

void cons_diag_line_puthex64(struct cons_diag_line *l, u64 v) {
    if (!l) return;
    static const char hexdigits[] = "0123456789abcdef";
    cons_diag_line_putc(l, (u8)'0');
    cons_diag_line_putc(l, (u8)'x');
    for (int i = 60; i >= 0; i -= 4) cons_diag_line_putc(l, (u8)hexdigits[(v >> i) & 0xF]);
}

// A truncated line still ends as a line: the two reserved bytes take the
// terminator, so the next writer's output never joins it; the truncation
// is visible as the missing tail, not as a joined line. A dangling CR from
// a cut "\r\n" is dropped first.
static void cons_diag_line_end(struct cons_diag_line *l) {
    if (!l->truncated) return;
    if (l->buf[l->len - 1u] == (u8)'\r') l->len--;
    l->buf[l->len++] = (u8)'\r';
    l->buf[l->len++] = (u8)'\n';
    l->truncated = false;
}

static bool cons_diag_line_push(struct cons_diag_line *l, bool screen) {
    cons_diag_line_end(l);
    if (screen) cons_drain_tap_bulk(l->buf, l->len);
    // The push is ALL-OR-NOTHING, so a full ring drops the whole unit. Report
    // it: a caller that spent a one-shot latch or a bounded budget on this
    // line needs to know the line never landed, or its instrument silently
    // under-reports and still reads as a measurement.
    bool landed = cons_tx_push_bulk(l->buf, l->len, true) == l->len;
    if (landed) cons_tx_kick();
    return landed;
}

static void cons_diag_line_empty(struct cons_diag_line *l) {
    l->len = 0u;
    l->truncated = false;
}

bool cons_diag_line_emit(struct cons_diag_line *l) {
    if (!l || l->len == 0u) return true;
    const bool landed = cons_diag_line_push(l, true);
    cons_diag_line_empty(l);
    return landed;
}

bool cons_diag_line_emit_serial(struct cons_diag_line *l) {
    if (!l || l->len == 0u) return true;
    const bool landed = cons_diag_line_push(l, false);
    cons_diag_line_empty(l);
    return landed;
}

static void cons_tx_keep(u32 more, u32 less, u32 dropped) {
    irq_state_t s = spin_lock_irqsave(&g_cons_tx.lock);
    __atomic_store_n(&g_cons_tx.kept, g_cons_tx.kept + more - less, __ATOMIC_RELAXED);
    g_cons_tx.dropped += dropped;
    spin_unlock_irqrestore(&g_cons_tx.lock, s);
}

// The window between a lockless episode check and the locked apply it
// guards. A test runs a function there -- an episode opening inside the
// window -- to prove the apply asks again under g_cons.lock. Between two chunks
// of a write as well, where an episode may cut it, and between a line's last look at the
// wire and its kick, where the wire may empty the ring. Compiled out of production: no
// indirect-call slot on a path every renderer drives.
#ifdef KERNEL_TESTS
static void (*g_cons_test_window)(void);

void cons_test_set_window_hook(void (*fn)(void)) {
    __atomic_store_n(&g_cons_test_window, fn, __ATOMIC_RELEASE);
}

static inline void cons_test_window(void) {
    void (*fn)(void) = __atomic_load_n(&g_cons_test_window, __ATOMIC_ACQUIRE);
    if (fn) fn();
}
#else
static inline void cons_test_window(void) {}
#endif

// A program that writes on is parked for room, and takes each byte of it as soon as the ring
// has sent one, and so does the echo of what is typed: without what is kept the line would
// never fit. The writer is woken when that is given back, since the kick can have emptied the
// ring, and then no interrupt follows.
void cons_diag_line_say(struct cons_diag_line *l) {
    if (!l || l->len == 0u) return;
    if (!__atomic_load_n(&g_cons_tx.armed, __ATOMIC_RELAXED)) {   // nothing drains the ring yet
        (void)cons_diag_line_emit_serial(l);
        return;
    }
    cons_diag_line_end(l);
    cons_tx_keep(l->len, 0u, 0u);
    const bool in = cons_tx_drain_until(tx_has_taken, l);
    cons_test_window();
    cons_tx_keep(0u, l->len, in ? 0u : l->len);
    if (in) cons_tx_kick();
    else uart_keep(l->buf, l->len);
    wakeup(&g_cons_tx_room);
    cons_diag_line_empty(l);
}

// Stage one echoed/output byte into `echo[*necho]`, applying ONLCR (NL -> CR NL).
// Bounded by CONS_ECHO_MAX at every call site (a NL stages 2, a plain byte 1).
static void cons_echo_stage(u8 b, u32 tio, u8 *echo, int *necho) {
    if (b == (u8)'\n' && (tio & CONS_ONLCR)) {
        echo[(*necho)++] = (u8)'\r';
        echo[(*necho)++] = (u8)'\n';
    } else {
        echo[(*necho)++] = b;
    }
}

// A control byte in a canonical line echoes as ^X, two columns, as N_TTY's ECHOCTL
// does: echoed as itself it would drive the terminal, not show what is in the line.
static bool cons_echoes_as_caret(u8 b) {
    return b < 0x20u && b != (u8)'\t';
}

// How many bytes the last letter of a line takes: 1 to 4, and 0 of an empty line. The
// console is UTF-8. A letter that is not whole yet goes as one; what is no UTF-8 goes a
// byte at a time. As `last_letter` in usr/lib/libthyla-rs/src/utf8.rs.
static u32 cons_last_letter(const u8 *line, u32 len) {
    for (u32 n = 1u; n <= len && n <= 4u; n++) {
        u8 b = line[len - n];
        if ((b & 0xc0u) == 0x80u) continue;
        u32 whole = b > 0xf4u ? 1u : b >= 0xf0u ? 4u : b >= 0xe0u ? 3u : b >= 0xc2u ? 2u : 1u;
        return n <= whole ? n : 1u;
    }
    return len > 0u ? 1u : 0u;
}

// Enqueue one entry to the RX ring under g_cons.lock. Returns true iff it was
// actually enqueued (-> a data-Rendez wake is owed). On the empty->non-empty
// edge it arms the LS-8a deferred poll-wake (poll_wake_pending) and sets
// *wake_mgr (the console_mgr walks the hook list in process context). Bounded:
// drops silently when the ring is full (never overflows).
static bool cons_ring_push(u16 entry, bool *wake_mgr) {
    u32 c = cons_count_load();
    if (c >= CONS_RING_SIZE) return false;
    g_cons.ring[g_cons.tail] = entry;
    g_cons.tail = (g_cons.tail + 1u) & (CONS_RING_SIZE - 1u);
    cons_count_store(c + 1u);
    if (c == 0u) {                 // empty -> non-empty: arm the deferred poll-wake
        cons_pollwake_store(true);
        *wake_mgr = true;
    }
    return true;
}

// Free slots in the RX ring. Caller holds g_cons.lock, which is what makes this
// EXACT rather than advisory -- #129's whole correctness argument is that the
// room check and the push it authorizes happen in one lock hold, so no second
// producer can consume the room in between.
static u32 cons_ring_room(void) {
    return CONS_RING_SIZE - cons_count_load();
}


// #95: record ONE dropped input byte at `site` and arm console_mgr's deferred
// one-shot report. Caller holds g_cons.lock (every drop site does). The mgr wake
// must be armed HERE and not left to cons_ring_push's empty->non-empty edge: a
// drop means the ring was FULL, so there is no edge, and without this the report
// would sit pending until some unrelated byte happened to arrive.
// The REPORT (not the count) is gated on boot-complete, because the kernel test
// suite deliberately overflows this ring -- cons.ring_overflow_drop pushes 266
// bytes into 256, and cons.rx_drop_counters drives all three sites on purpose.
// Ungated, every boot would print an alarming INPUT DROP line during the test
// phase, and -- far worse -- the test would SPEND the one-shot latch, so a real
// drop later in the same boot would print nothing. The instrument would be
// disarmed by its own test. Kernel tests run before boot-complete and every
// real input workload runs after, so this gate makes the test phase silent and
// leaves the latch armed for exactly the window that matters. (Counting is
// unconditional -- that is what the test asserts on, and cons_test_reset zeroes
// it afterwards.)
static void cons_rx_note_drop(u32 *site, bool *wake_mgr) {
    (*site)++;
    if (!g_cons.drop_reported && boot_is_complete()) {
        cons_dropreport_store(true);
        *wake_mgr = true;
    }
}

// A mode write that CLEARS ICANON hands the reader what was typed: the
// half-assembled line[] goes to the ring as raw bytes, no newline appended
// (PTY-DESIGN "Mode writes deliver, never discard" -- Plan 9's rawon pushes
// kbd.line to the reader; Linux's n_tty makes the partial line readable as-is
// on the same transition). It used to be zeroed on ANY mode write (the LS-8b
// F1 remedy, "TCSAFLUSH"), and that dropped the head of a type-ahead line that
// landed between a foreground job's last output and the shell's raw-mode
// re-arm -- echoed by the cooked ldisc, then gone, its tail executed as a
// different command (LS-CI pty-4, 2026-08-17). A mode write cannot refuse the
// way cons_rx_input's #129 gate does (there is no producer to hold the bytes),
// so what does not fit is a real drop under its own counter. Caller holds
// g_cons.lock; the wake flags are the caller's to act on after the unlock.
static void cons_deliver_partial_line_locked(bool *wake_data, bool *wake_mgr) {
    for (u32 i = 0; i < g_cons.line_len; i++) {
        if (cons_ring_push(g_cons.line[i], wake_mgr)) *wake_data = true;
        else cons_rx_note_drop(&g_cons.rx_drop_modeflush, wake_mgr);
    }
    g_cons.line_len = 0u;
}

// What a lock hold of input processing leaves for after the unlock: the echo
// to emit and the two wakes. One take's echo: the side queue's mover stops after
// a take that echoes (cons_side_move_locked).
struct cons_rx_fx {
    u8   echo[CONS_ECHO_MAX];
    int  necho;
    bool wake_data;
    bool wake_mgr;
};

static void cons_rx_fx_init(struct cons_rx_fx *fx) {
    fx->necho = 0;
    fx->wake_data = false;
    fx->wake_mgr = false;
}

// Echo is emitted with the lock RELEASED: cons_emit -> uart_putc is lock-free
// (it polls TXFF; no lock/sleep), so the staged bytes go out without holding
// g_cons.lock across the UART busy-wait. wakeup() is IRQ-safe (irqsave); a
// wake with no waiter is a no-op. The producer set the condition under
// g_cons.lock and the wakeup takes the Rendez lock the sleeper's cond-check +
// sleep-transition hold -> no lost wakeup (I-9; cons_poll.tla for the
// poll-edge relay).
static void cons_rx_fx_release(const struct cons_rx_fx *fx) {
    cons_emit_bulk(fx->echo, (u32)fx->necho);   // ONE unit: a peer's push cannot land inside "\b \b"
    if (fx->wake_data) wakeup(&g_cons_data_rendez);
    if (fx->wake_mgr)  wakeup(&g_cons_mgr_rendez);
}

// One input byte through the line discipline. Caller holds g_cons.lock, and
// fx->echo is empty. Returns false iff the byte was REFUSED, changing nothing.
// `marks`: 0 for a byte taken as read; for one that waited in the side queue,
// what the serial drain decided when it read it (cons_side_offer_locked).
// SIGNALLED: an ISIG character it acted on, never data whatever the mode is now;
// only its discard of the pending line is left, and it happens here, in the
// character's place in the stream. LITERAL: a Ctrl-C read with ISIG clear, data
// whatever the mode is now. An END entry is here only in the line mode it was read in
// (cons_leave_line_mode_locked), where it is the ^D it is.
static bool cons_rx_take_locked(u8 byte, bool is_break, u32 marks,
                                struct cons_rx_fx *fx) {
    bool accepted = true;
    bool signalled = (marks & CONS_SIDE_SIGNALLED) != 0u;
    u32 tio = cons_termios_load();

    if (is_break) {
        // A-4c-2 SAK: a serial BREAK is a PL011 line condition (DR.BE), not a
        // data byte -- EL0-written bytes cannot forge it, and the accompanying
        // DR byte (0x00) is never enqueued. Recognized UNCONDITIONALLY of
        // termios (the I-27 trusted-path line condition must not be gated by a
        // mode flag). Set sak-pending + defer the privileged revoke/re-grant to
        // console_mgr's process context (proc_console_sak takes g_proc_table_lock
        // -- not IRQ-safe). The recognizer is stateless: one flag, no multi-byte
        // state machine to starve or partially-spoof.
        cons_sak_store(true);
        fx->wake_mgr = true;
    } else {
        // LS-8b: ICRNL -- translate an input CR to NL BEFORE ISIG / canon /
        // echo see the byte (so Enter-as-CR terminates a canonical line + echoes
        // as a newline).
        if (byte == (u8)'\r' && (tio & CONS_ICRNL)) byte = (u8)'\n';

        if (signalled) {
            // The interrupt went when the drain read it. The bytes typed before
            // it are discarded and the ones after survive, as if the ring had
            // had room.
            if (tio & CONS_ICANON) g_cons.line_len = 0u;
        } else if (byte == 0x03u && (tio & CONS_ISIG) && !(marks & CONS_SIDE_LITERAL)) {
            // ISIG: Ctrl-C is cooked-consumed -> the deferred `interrupt` note
            // (the LS-5 path). ISIG clear -> 0x03 falls through as a data byte.
            cons_intr_store(true);
            fx->wake_mgr = true;
            // POSIX NOFLSH-clear: the INTR character discards the pending
            // canonical assembly (PTY-DESIGN "ISIG characters DISCARD the
            // pending line", operator-voted 2026-08-17). An I-20 disposition
            // of those bytes like an erase -- not a drop, not counted; the ring
            // (lines already committed by Enter) and the TX side are NOT
            // flushed. The old unconditional mode-write reset masked this by
            // accident; delivery made type-ahead + ^C arrive at the next prompt
            // as pre-typed input. Under g_cons.lock with the arm, so a mode
            // write racing this cannot deliver what the ^C discarded.
            if (tio & CONS_ICANON) g_cons.line_len = 0u;
        } else if (tio & CONS_ICANON) {
            // Canonical (cooked) mode: assemble a line; deliver it on NL.
            if (byte == 0x7fu || byte == 0x08u) {     // DEL / BS: erase one letter
                if (g_cons.line_len > 0u) {
                    g_cons.line_len -= cons_last_letter(g_cons.line, g_cons.line_len);
                    if (tio & CONS_ECHO) {            // visually erase: back, space, back
                        int columns = cons_echoes_as_caret(g_cons.line[g_cons.line_len]) ? 2 : 1;
                        for (int i = 0; i < columns; i++) {
                            fx->echo[fx->necho++] = (u8)'\b';
                            fx->echo[fx->necho++] = (u8)' ';
                            fx->echo[fx->necho++] = (u8)'\b';
                        }
                    }
                }
                // empty line + erase: nothing to erase, nothing echoed (never
                // back over the prompt).
            } else if (byte == (u8)'\n' || byte == CONS_EOF) {   // deliver the line and its end
                // POSIX canonical: the read returns the line INCLUDING its
                // terminating newline, or up to a ^D, whose place in the ring is
                // no byte. So this pushes line_len + 1 entries in ONE call -- the
                // largest atomic push the ring ever takes.
                //
                // #129: check room for the WHOLE flush before pushing any of it,
                // under this lock. Pre-#129 this pushed until the ring filled and
                // counted the remainder as dropped, and it dropped the TAIL --
                // including the newline -- so the line silently became a
                // different, shorter line with no terminator.
                if (cons_ring_room() < g_cons.line_len + 1u) {
                    // REFUSE, changing nothing: the line stays assembled, the
                    // terminator is not consumed, nothing is echoed. The producer
                    // holds this byte and re-offers it once the reader drains.
                    // Leaving line_len intact is the load-bearing half -- zeroing
                    // it here would destroy the line the refusal exists to save.
                    g_cons.rx_bp_flush++;
                    accepted = false;
                } else {
                    for (u32 i = 0; i < g_cons.line_len; i++)
                        if (cons_ring_push(g_cons.line[i], &fx->wake_mgr)) fx->wake_data = true;
                        else cons_rx_note_drop(&g_cons.rx_drop_ring, &fx->wake_mgr);
                    bool newline = byte == (u8)'\n';
                    if (cons_ring_push(newline ? (u16)byte : (u16)CONS_RING_END, &fx->wake_mgr)) fx->wake_data = true;
                    else cons_rx_note_drop(&g_cons.rx_drop_ring, &fx->wake_mgr);
                    g_cons.line_len = 0u;
                    if (newline && (tio & CONS_ECHO)) cons_echo_stage(byte, tio, fx->echo, &fx->necho);
                }
            } else {                                  // ordinary char: buffer it
                if (g_cons.line_len < CONS_LINE_MAX) {
                    g_cons.line[g_cons.line_len++] = byte;
                    if ((tio & CONS_ECHO) && cons_echoes_as_caret(byte)) {
                        fx->echo[fx->necho++] = (u8)'^';
                        fx->echo[fx->necho++] = (u8)(byte + 0x40u);
                    } else if (tio & CONS_ECHO) {
                        cons_echo_stage(byte, tio, fx->echo, &fx->necho);
                    }
                } else {
                    // Line buffer full -> drop (bounded; Enter still delivers
                    // what fits). A dropped byte is NOT echoed. #95: counted,
                    // because "Enter still delivers what fits" is exactly the
                    // truncated-command shape and was previously silent.
                    cons_rx_note_drop(&g_cons.rx_drop_line, &fx->wake_mgr);
                }
            }
        } else {
            // Raw / cbreak mode: byte-at-a-time to the ring (the pre-LS-8b path).
            // #129: refuse rather than drop when the ring is full. The echo moves
            // INSIDE the accepted branch -- echoing a refused byte would show the
            // user a character the console did not take, and would then show it
            // twice when the producer re-offers it.
            if (cons_ring_room() == 0u) {
                g_cons.rx_bp_raw++;
                accepted = false;
            } else {
                if (cons_ring_push(byte, &fx->wake_mgr)) fx->wake_data = true;
                else cons_rx_note_drop(&g_cons.rx_drop_ring, &fx->wake_mgr);
                if (tio & CONS_ECHO) cons_echo_stage(byte, tio, fx->echo, &fx->necho);
            }
        }
    }
    return accepted;
}

// `feed`: the byte comes from the renderer's feed, which an open episode
// refuses. Asked under the lock BEGIN discards the ring under, so a byte that
// passed cons_feed_write's lockless check while BEGIN ran is not the first
// byte the trusted reader sees.
struct cons_feed_at {
    u32  at;        // the byte's place in its write
    u32  forgotten; // g_cons.inputs_forgotten when the write began
    u32  again;     // so many at the front were offered before (cons_feed_again)
    bool line;      // a refusal's answer: it was a line mode's,
    u32  modes;     //   and so many had been left by then
};
static bool cons_rx_accept(u8 byte, bool is_break, struct cons_feed_at *feed) {
    struct cons_rx_fx fx;
    cons_rx_fx_init(&fx);
    irq_state_t s = spin_lock_irqsave(&g_cons.lock);
    if (feed && cons_episode_active_load()) {
        spin_unlock_irqrestore(&g_cons.lock, s);
        return false;
    }
    bool gone = feed && byte == CONS_EOF && feed->at < feed->again && feed->at < g_cons.feed_gone;
    bool accepted = gone || cons_rx_take_locked(byte, is_break, 0u, &fx);
    if (feed && !accepted) {
        feed->line  = (cons_termios_load() & CONS_ICANON) != 0u;
        feed->modes = g_cons.line_modes_left;
    }
    spin_unlock_irqrestore(&g_cons.lock, s);
    cons_rx_fx_release(&fx);
    return accepted;
}

bool cons_rx_input(u8 byte, bool is_break) {
    return cons_rx_accept(byte, is_break, NULL);
}

// The ISIG arm for a Ctrl-C a feed holds behind a refused terminator (see
// cons_feed_write). The mode is read under the lock that discards the line, so a
// mode write racing this orders wholly before or after it. False: it is not a
// signal here, and nothing changed.
static bool cons_feed_intr_past_refusal(void) {
    bool raised = false;
    irq_state_t s = spin_lock_irqsave(&g_cons.lock);
    u32 tio = cons_termios_load();
    if (!cons_episode_active_load() && (tio & CONS_ICANON) && (tio & CONS_ISIG)) {
        cons_intr_store(true);
        g_cons.line_len = 0u;
        raised = true;
    }
    spin_unlock_irqrestore(&g_cons.lock, s);
    if (raised) wakeup(&g_cons_mgr_rendez);
    return raised;
}

// Vote 73 (operator, 2026-11-05): the serial side queue. The PL011 drain hands
// every byte it reads to cons_rx_receive, which never refuses, so the drain
// never leaves a byte in the FIFO and never masks RX. A BREAK or a Ctrl-C
// behind a full ring is therefore read when it arrives, whether or not anyone
// reads the console. What the line discipline refuses waits here, in order,
// and moves into it when the reader frees room (cons_side_move). A paste stays
// lossless up to the queue; past it the newest byte is dropped and counted.
//
// Invariant: once the reader's move has run, a non-empty queue means a
// non-empty ring. Only a refusal starts the queue, and both refusing arms need
// the ring more than half full; the reader moves after every drain until a
// refusal (the ring past half full again) or an empty queue. A mode write that
// empties the ring moves too (cons_leave_line_mode_locked). So poll's "count > 0"
// and the reader's sleep cannot strand a queued byte.
static void cons_side_push_locked(u16 e) {
    g_cons.side[(g_cons.side_head + g_cons.side_count) & (CONS_SIDE_SIZE - 1u)] = e;
    g_cons.side_count++;
}

// A byte the line discipline cannot take now. A BREAK never comes here (it is
// acted on as read). An ISIG character is acted on as read and keeps its place
// as a SIGNALLED entry, so its discard of the pending line lands in order. A
// full queue drops the newest byte; a signalled character takes the newest
// entry's place instead, and the byte it displaces is counted.
static void cons_side_offer_locked(u8 byte, struct cons_rx_fx *fx) {
    u16 e = byte;
    if (byte == 0x03u && (cons_termios_load() & CONS_ISIG)) {
        cons_intr_store(true);
        fx->wake_mgr = true;
        e |= CONS_SIDE_SIGNALLED;
    } else if (byte == 0x03u) {
        e |= CONS_SIDE_LITERAL;              // read as data: an ISIG set later finds it data
    } else if (byte == CONS_EOF && (cons_termios_load() & CONS_ICANON)) {
        e |= CONS_SIDE_END;                  // the end of an input, never a raw reader's key
    }
    if (g_cons.side_count < CONS_SIDE_SIZE) {
        cons_side_push_locked(e);
        return;
    }
    if (e & CONS_SIDE_SIGNALLED) {
        u32 last = (g_cons.side_head + CONS_SIDE_SIZE - 1u) & (CONS_SIDE_SIZE - 1u);
        if (g_cons.side[last] & CONS_SIDE_SIGNALLED) return;   // its discard is already queued
        g_cons.side[last] = e;
    }
    cons_rx_note_drop(&g_cons.rx_drop_side, &fx->wake_mgr);
}

// Hand queued entries to the line discipline, in order, until it refuses one,
// the queue empties, a batch is spent or a take echoes. Caller holds
// g_cons.lock. True iff entries are left that the discipline may still take.
// One echoing take per hold: the echo goes out after the unlock, where a BEGIN
// can land first, so what a pre-SAK echo may leave past BEGIN stays
// CONS_ECHO_MAX bytes (IMPERIUM-DESIGN, the bounded pre-SAK residue).
static bool cons_side_move_locked(struct cons_rx_fx *fx) {
    for (u32 i = 0; i < CONS_SIDE_BATCH && fx->necho == 0; i++) {
        if (g_cons.side_count == 0u) return false;
        u16 e = g_cons.side[g_cons.side_head];
        if (!cons_rx_take_locked((u8)(e & 0xffu), false, (u32)e & ~0xffu, fx))
            return false;
        g_cons.side_head = (g_cons.side_head + 1u) & (CONS_SIDE_SIZE - 1u);
        g_cons.side_count--;
    }
    return g_cons.side_count != 0u;
}

// The reader's half, after a drain freed room: a batch per lock hold. Called
// with g_cons.lock released. The single-reader guard makes this the only
// mover; the drain only ever appends behind it.
static void cons_side_move(void) {
    bool more = true;
    while (more) {
        struct cons_rx_fx fx;
        cons_rx_fx_init(&fx);
        irq_state_t s = spin_lock_irqsave(&g_cons.lock);
        more = cons_side_move_locked(&fx);
        spin_unlock_irqrestore(&g_cons.lock, s);
        cons_rx_fx_release(&fx);
    }
}

// What was typed and nobody has read is nobody's any more: the unfinished line, the
// ring, the serial bytes the ring had no room for, and what the feed was refused. Not
// delivered, and not counted as a drop. Caller holds g_cons.lock.
static void cons_forget_input_locked(void) {
    g_cons.line_len = 0u;
    g_cons.head = g_cons.tail = 0u;
    cons_count_store(0u);
    g_cons.side_head = 0u;
    g_cons.side_count = 0u;
    g_cons.feed_kept = 0u;
    g_cons.inputs_forgotten++;
}

// A mode write that clears ICANON. An end of input that nobody has read goes with the
// line mode it was typed in: the raw reader is a shell's prompt, where ^D is the key
// that ends the session, and the next line mode is another job's (PTY-DESIGN "The mark
// goes with line mode"). So does one that waits in the side queue, and one the renderer
// still holds. The text goes to the reader. Taking the ends out can empty the ring with
// no reader due, so the side queue's invariant is restored here; each loop is at most
// the queue long. Caller holds g_cons.lock, has stored the new mode, and releases `fx`
// after the unlock.
static void cons_leave_line_mode_locked(struct cons_rx_fx *fx) {
    u32 had = cons_count_load(), kept = 0u;
    for (u32 i = 0; i < had; i++) {
        u16 e = g_cons.ring[(g_cons.head + i) & (CONS_RING_SIZE - 1u)];
        if (e == CONS_RING_END) continue;
        g_cons.ring[(g_cons.head + kept) & (CONS_RING_SIZE - 1u)] = e;
        kept++;
    }
    g_cons.tail = (g_cons.head + kept) & (CONS_RING_SIZE - 1u);
    cons_count_store(kept);
    had = g_cons.side_count;
    kept = 0u;
    for (u32 i = 0; i < had; i++) {
        u16 e = g_cons.side[(g_cons.side_head + i) & (CONS_SIDE_SIZE - 1u)];
        if (e & CONS_SIDE_END) continue;
        g_cons.side[(g_cons.side_head + kept) & (CONS_SIDE_SIZE - 1u)] = e;
        kept++;
    }
    g_cons.side_count = kept;
    g_cons.feed_gone = g_cons.feed_kept;
    g_cons.line_modes_left++;
    cons_deliver_partial_line_locked(&fx->wake_data, &fx->wake_mgr);
    while (cons_count_load() == 0u && fx->necho == 0 && cons_side_move_locked(fx)) {}
}

void cons_rx_receive(u8 byte, bool is_break) {
    struct cons_rx_fx fx;
    cons_rx_fx_init(&fx);
    irq_state_t s = spin_lock_irqsave(&g_cons.lock);
    if (is_break)
        (void)cons_rx_take_locked(0x00u, true, 0u, &fx);   // the SAK, as read
    else if (g_cons.side_count != 0u || !cons_rx_take_locked(byte, false, 0u, &fx))
        cons_side_offer_locked(byte, &fx);
    spin_unlock_irqrestore(&g_cons.lock, s);
    cons_rx_fx_release(&fx);
}

// (The reader's data cond is cons_data_or_vacate, with the episode block: it
// runs under the Rendez lock, NOT g_cons.lock, so its count read is a RELAXED
// atomic -- the cons_count_* rationale; the Rendez lock provides the
// no-lost-wakeup pairing.)

// #58 test-only hold: while set, console_mgr's wake cond reads false, so a
// woken mgr RE-PARKS without consuming any pending flag (the flags persist;
// the release path wakes explicitly, so no wake is lost -- I-9 intact). Lets
// the deferred-wake tests run their register/produce/assert dance
// DETERMINISTICALLY on SMP: without it, a woken mgr dispatched on a PEER CPU
// consumed the pending flag between the producer byte and the assert
// (~1-in-50 HVF boots), the TEST_ASSERT early-return then LEAKED the test's
// stack poll_waiter on the list, and the next walk extincted on the reused
// frame's clobbered magic (EXTINCTION: pw_wake, 2026-07-21). Production never
// sets it -- the compiled-in cons_test_* family posture. Plain bool + the
// __atomic_* builtins (the tree idiom; the builtins reject _Atomic-qualified
// objects).
static bool g_cons_mgr_hold;

// cond: a deferred console action is pending (a Ctrl-C interrupt OR an A-4c-2
// SAK). Same lockless-under-Rendez-lock discipline as cons_data_ready.
static int cons_mgr_pending(void *arg) {
    (void)arg;
    if (__atomic_load_n(&g_cons_mgr_hold, __ATOMIC_ACQUIRE)) return 0; // #58
    return cons_intr_load() || cons_sak_load() || cons_pollwake_load()
        || drain_pollwake_load()    // G-4: a drain POLLIN edge awaits the walk
        || cons_dropreport_load();  // #95: an input byte was dropped, unreported
}

#ifdef KERNEL_TESTS
void cons_test_mgr_hold(bool on) {
    __atomic_store_n(&g_cons_mgr_hold, on, __ATOMIC_RELEASE);
    if (!on) wakeup(&g_cons_mgr_rendez);   // release re-arms the mgr
}

bool cons_test_mgr_rests(void) {
    const irq_state_t s = spin_lock_irqsave(&g_cons_mgr_rendez.lock);
    const bool rests = g_cons_mgr_rendez.waiter != NULL && !cons_mgr_pending(NULL);
    spin_unlock_irqrestore(&g_cons_mgr_rendez.lock, s);
    return rests;
}
#endif

// The SAK arm of the deferred service: the A-4c-2 handoff decides and, since
// IM-1, opens the episode + posts the `sak` note, all under ONE
// g_proc_table_lock hold (proc.c) -- so the trusted Proc's death, relinquish
// or replacement (the same lock) is ordered entirely before or after, never
// between the decision and the BEGIN. Shared with the test harness
// (cons_test_sak_dispatch) so a test drives the production arm EXACTLY.
static void cons_sak_dispatch(void) {
    (void)proc_console_sak();
}

#ifdef KERNEL_TESTS
void cons_test_sak_dispatch(void) {
    cons_sak_dispatch();
}
#endif

// Service all deferred console actions in process context: drain the flags
// under g_cons.lock, then act with the lock RELEASED. The act must run lock-free
// -- proc_console_sak takes g_proc_table_lock; poll_waiter_list_wake takes the
// poll_list lock + nests a wakeup; neither is legal under g_cons.lock. Shared by
// console_mgr_main + the test harness (cons_test_service_deferred) so a test
// drives the production path EXACTLY.
static void cons_service_deferred(void) {
    irq_state_t s = spin_lock_irqsave(&g_cons.lock);
    bool do_intr = cons_intr_load();
    bool do_sak  = cons_sak_load();
    bool do_poll = cons_pollwake_load();
    cons_intr_store(false);
    cons_sak_store(false);
    cons_pollwake_store(false);
    // #95: snapshot the drop counts under the lock and latch the report off, so
    // the emit below runs exactly once for the life of the boot no matter how
    // many further drops occur.
    bool do_drop_report = cons_dropreport_load();
    u32  d_line = g_cons.rx_drop_line, d_ring = g_cons.rx_drop_ring;
    u32  d_mode = g_cons.rx_drop_modeflush;
    u32  d_side = g_cons.rx_drop_side;
    u32  b_raw = g_cons.rx_bp_raw, b_flush = g_cons.rx_bp_flush;
    cons_dropreport_store(false);
    if (do_drop_report) g_cons.drop_reported = true;
    spin_unlock_irqrestore(&g_cons.lock, s);

    // #95: the loud one-shot. A dropped input byte is a silent correctness event
    // -- a command loses a character and runs anyway -- so it must announce
    // itself in the log the moment it happens, not wait for someone to think to
    // read /ctl/cons. cons_diag_* is the #126 non-blocking emitter (TX ring, no
    // spin, no sleep), and this runs with g_cons.lock RELEASED like every other
    // deferred action.
    // #129: only a REAL loss arms this latch. The two ring-full sites now
    // back-pressure, and back-pressure is normal operation on a busy console --
    // reporting it would be a false alarm AND would spend the one-shot latch, so
    // a genuine loss later in the same boot would print nothing. (That is the
    // #95 lesson applied to the fix itself: an instrument disarmed by routine
    // events is disarmed exactly when it matters.) The bp counts ride along in
    // the line as context -- they say how hard the console was pushed when the
    // loss happened -- but they never trigger it.
    // The site NAME is the decisive datum, so every REAL-loss site is on the
    // line: a mode-flush drop that printed only line=0 ring=0 would spend the
    // one-shot latch without naming what fired it (the ccb597b8 round, F3).
    if (do_drop_report) {
        u8 bytes[CONS_DIAG_LINE_MAX];
        struct cons_diag_line l;
        cons_diag_line_init(&l, bytes, sizeof(bytes));
        cons_diag_line_puts(&l, "cons: INPUT DROP (#95) line=");
        cons_diag_line_putdec(&l, d_line);
        cons_diag_line_puts(&l, " ring=");
        cons_diag_line_putdec(&l, d_ring);
        cons_diag_line_puts(&l, " modeflush=");
        cons_diag_line_putdec(&l, d_mode);
        cons_diag_line_puts(&l, " side=");
        cons_diag_line_putdec(&l, d_side);
        cons_diag_line_puts(&l, " (bp raw=");
        cons_diag_line_putdec(&l, b_raw);
        cons_diag_line_puts(&l, " flush=");
        cons_diag_line_putdec(&l, b_flush);
        cons_diag_line_puts(&l, ") -- further drops counted silently at /ctl/cons\n");
        cons_diag_line_emit(&l);
    }

    // RW-7 R2-F2 (round-2 F2): a SAK SUPERSEDES a Ctrl-C coalesced into the
    // same batch -- the two pending flags lose their arrival order, and
    // posting `interrupt` to the PRE-SAK owner (joey during bringup ->
    // non-self-managing -> the LS-5 terminate latch -> init dies) is exactly
    // the outcome R2-F2 removed from the SAK itself, re-synthesized via
    // coalescing. Post-SAK the owner is NULL, so the chronologically-correct
    // delivery of an after-BREAK Ctrl-C is a drop; a before-BREAK Ctrl-C
    // losing to a near-simultaneous SAK is the operator's intent (they hit
    // BREAK to reach the trusted prompt). Both run in process context, never
    // under g_cons.lock (proc_console_sak takes g_proc_table_lock; since
    // R2-F2 it posts NO `interrupt` -- it revokes + re-grants the attach bit,
    // and since IM-1 posts the `sak` note to the TRUSTED Proc and may open
    // the trusted episode).
    if (do_sak)       cons_sak_dispatch();
    else if (do_intr) proc_console_post_interrupt();

    // LS-8a: the deferred poll-wake. A POLLIN edge (cons_rx_input set
    // poll_wake_pending) -> walk the hook list now, in process context, off
    // the IRQ path (the walk nests a wakeup per poller). Independent
    // of intr/sak (a data byte arrives with no Ctrl-C). The walk runs with
    // g_cons.lock RELEASED (lock order object -> list); the producer's count
    // mutation already happened-before via the just-drained flag, so any poller
    // registered before it is found -- cons_poll.tla NoMissedConsPoll.
    if (do_poll)      poll_waiter_list_wake(&g_cons.poll_list);

    // G-4: the drain's deferred poll-wake -- the SAME relay, second instance
    // (the drain tap can fire in IRQ context via the echo path). The flag is
    // drained under the DRAIN lock (its own leaf), the walk lock-free after.
    bool do_drain_poll;
    irq_state_t ds = spin_lock_irqsave(&g_cons_drain.lock);
    do_drain_poll = drain_pollwake_load();
    drain_pollwake_store(false);
    spin_unlock_irqrestore(&g_cons_drain.lock, ds);
    if (do_drain_poll) poll_waiter_list_wake(&g_cons_drain.poll_list);
}

// The console_mgr kproc kthread (spawned once at boot). Services deferred
// console actions in process context.
void console_mgr_main(void) {
    for (;;) {
        // kproc's console_mgr never group-terminates at v1.0; a (defensive)
        // death-interrupt just re-loops -- there is no caller state to unwind.
        if (sleep(&g_cons_mgr_rendez, cons_mgr_pending, NULL) == SLEEP_INTR)
            continue;
        cons_service_deferred();
    }
}

#ifdef KERNEL_TESTS
void cons_test_reset(void) {
    irq_state_t s = spin_lock_irqsave(&g_cons.lock);
    g_cons.head = g_cons.tail = 0u;
    cons_count_store(0u);
    cons_reader_busy_store(false);
    // IM-1: the episode back to the boot state (unarmed, closed). A test's
    // leaked open episode has readers/writers parked -- woken below, after
    // the unlock (the wakes nest a wakeup per waiter; kept out of the hold).
    bool was_active = cons_episode_active_load() || cons_held_load() != 0u;
    g_cons_held.head = 0u;
    __atomic_store_n(&g_cons_held.count, 0u, __ATOMIC_RELAXED);
    cons_episode_armed_store(false);
    cons_episode_active_store(false);
    g_cons.episode_saved_termios = 0u;
    cons_intr_store(false);
    cons_sak_store(false);
    cons_pollwake_store(false);
    cons_termios_store(CONS_TERMIOS_DEFAULT);   // LS-8b: back to the boot default
    g_cons.line_len = 0u;
    g_cons.ws_cols = 0u;                        // #55: winsize back to unset
    g_cons.ws_rows = 0u;
    cons_serial_silent_store(false);            // 1b: back to loud (serial live)
    cons_log_serial_store(false);
    g_cons.winch_events = 0u;
    g_cons.beacon_tier = CONS_BEACON_NONE;      // H-1: tier back to unset
    g_cons.rx_bp_raw = 0u;                      // #95/#129: RX counters + report latch
    g_cons.rx_bp_flush = 0u;
    g_cons.rx_drop_line = 0u;
    g_cons.rx_drop_ring = 0u;
    g_cons.rx_drop_modeflush = 0u;
    g_cons.rx_drop_side = 0u;
    cons_forget_input_locked();
    cons_dropreport_store(false);
    g_cons.drop_reported = false;
    spin_unlock_irqrestore(&g_cons.lock, s);
    if (was_active) cons_episode_wake_all();
    poll_waiter_list_wake(&g_cons.reader_waiters);   // a freed slot: nobody left waiting on it

    // G-4: the drain back to the boot (disarmed, empty) state.
    s = spin_lock_irqsave(&g_cons_drain.lock);
    g_cons_drain.open = false;
    drain_armed_store(false);
    g_cons_drain.head = g_cons_drain.tail = 0u;
    drain_count_store(0u);
    g_cons_drain.overflow = 0u;
    g_cons_drain.reader_busy = false;
    drain_pollwake_store(false);
    spin_unlock_irqrestore(&g_cons_drain.lock, s);
}
#endif

// #95: the TX-side counts, for /ctl/cons. Same values the cons_test_tx_*
// accessors return; a separate production-named entry point so the surface does
// not call a `_test_` symbol. The TX counters have existed since #75/#126 with
// no surface at all -- you had to be writing a kernel unit test to see them,
// which is the same "had to know where to look" problem #95 is about.
void cons_tx_drops(u32 *dropped, u32 *room_waits) {
    irq_state_t s = spin_lock_irqsave(&g_cons_tx.lock);
    if (dropped)    *dropped    = g_cons_tx.dropped;
    if (room_waits) *room_waits = g_cons_tx.room_waits;
    spin_unlock_irqrestore(&g_cons_tx.lock, s);
}

// #95/#129: the RX-path counts. Read under the lock -- they are written under
// it, and a lockless read would be the C11 mixed-access race the F6 fix removed
// elsewhere in this file. NULL args are skipped so a caller can ask for one.
//
// RENAMED at #129 (was cons_rx_drops(raw, flush, line)) because two of the three
// stopped meaning "dropped": the ring-full sites now back-pressure. Keeping the
// old name would have left every caller, every doc, and every future reader
// believing input was lost where it was merely deferred.
void cons_rx_counters(u32 *bp_raw, u32 *bp_flush, u32 *drop_line, u32 *drop_ring) {
    irq_state_t s = spin_lock_irqsave(&g_cons.lock);
    if (bp_raw)    *bp_raw    = g_cons.rx_bp_raw;
    if (bp_flush)  *bp_flush  = g_cons.rx_bp_flush;
    if (drop_line) *drop_line = g_cons.rx_drop_line;
    if (drop_ring) *drop_ring = g_cons.rx_drop_ring;
    spin_unlock_irqrestore(&g_cons.lock, s);
}

// The fifth site, its own accessor so the four-counter callers above stay as
// they are: bytes of a half-assembled line that a mode write delivered but the
// ring could not take (see cons_deliver_partial_line_locked).
u32 cons_rx_drop_modeflush(void) {
    irq_state_t s = spin_lock_irqsave(&g_cons.lock);
    u32 v = g_cons.rx_drop_modeflush;
    spin_unlock_irqrestore(&g_cons.lock, s);
    return v;
}

// Vote 73: serial bytes that met a full side queue.
u32 cons_rx_drop_side(void) {
    irq_state_t s = spin_lock_irqsave(&g_cons.lock);
    u32 v = g_cons.rx_drop_side;
    spin_unlock_irqrestore(&g_cons.lock, s);
    return v;
}

#ifdef KERNEL_TESTS
u32 cons_test_side_count(void) {
    irq_state_t s = spin_lock_irqsave(&g_cons.lock);
    u32 v = g_cons.side_count;
    spin_unlock_irqrestore(&g_cons.lock, s);
    return v;
}
#endif

#ifdef KERNEL_TESTS
bool cons_test_intr_pending(void) {
    return cons_intr_load();
}

void cons_test_intr_consume(void) {
    cons_intr_store(false);
}

bool cons_test_sak_pending(void) {
    return cons_sak_load();
}

bool cons_test_pollwake_pending(void) {
    return cons_pollwake_load();
}

void cons_test_service_deferred(void) {
    cons_service_deferred();
}

void cons_test_set_reader_busy(bool busy) {
    irq_state_t s = spin_lock_irqsave(&g_cons.lock);
    cons_reader_busy_store(busy);
    spin_unlock_irqrestore(&g_cons.lock, s);
    if (!busy) poll_waiter_list_wake(&g_cons.reader_waiters);   // the production release's wake
}

bool cons_test_reader_busy(void) {
    return cons_reader_busy_load();
}

u32 cons_test_episode_parked(void) {
    irq_state_t s = spin_lock_irqsave(&g_cons.lock);
    u32 v = g_cons.episode_parked;
    spin_unlock_irqrestore(&g_cons.lock, s);
    return v;
}

u32 cons_test_line_len(void) {
    irq_state_t s = spin_lock_irqsave(&g_cons.lock);
    u32 v = g_cons.line_len;
    spin_unlock_irqrestore(&g_cons.lock, s);
    return v;
}

u32 cons_test_termios(void) {
    return cons_termios_load();
}

void cons_test_set_termios(u32 v) {
    // The SAME rule as cons_set_mode_cmd (a canonical->raw flip delivers the
    // pending line; nothing else touches it), so the hook and the production
    // path cannot diverge -- the divergence the old "fresh line" reset existed
    // to prevent, now in the other direction.
    struct cons_rx_fx fx;
    cons_rx_fx_init(&fx);
    irq_state_t s = spin_lock_irqsave(&g_cons.lock);
    u32 cur = cons_termios_load();
    u32 nxt = v & CONS_TERMIOS_ALL;
    cons_termios_store(nxt);
    if ((cur & CONS_ICANON) != 0u && (nxt & CONS_ICANON) == 0u)
        cons_leave_line_mode_locked(&fx);
    spin_unlock_irqrestore(&g_cons.lock, s);
    cons_rx_fx_release(&fx);
}

void cons_test_echo_capture(bool on) {
    g_cons_echo_cap_len = 0u;
    g_cons_echo_capture = on;
}

u32 cons_test_echo_captured(u8 *out, u32 max) {
    u32 k = (g_cons_echo_cap_len < max) ? g_cons_echo_cap_len : max;
    for (u32 i = 0; i < k; i++) out[i] = g_cons_echo_cap[i];
    return g_cons_echo_cap_len;                  // true count (caller detects overflow)
}

// #130-R2 F2: the harness backstop for console state a test OWNS for a window.
//
// Every one of these is armed by one call and released by another, with the
// test's body in between -- and TEST_ASSERT is `test_fail(); return;`, so ANY
// failing assert inside such a window skips the release. The consequences are
// not "one red test":
//
//   ECHO_CAPTURE  cons_emit / cons_emit_wait divert into a small buffer and
//                 RETURN, so every later /dev/cons write is swallowed -- the
//                 login prompt, the shell, the LS-CI transcript. SILENT: kernel
//                 diagnostics take cons_diag_byte, which ignores capture, so the
//                 suite keeps reporting PASS over a dead userspace console.
//   TX_ROLE       cons_tx_role_acquire parks contenders UNTIMED, so every later
//                 console writer parks forever: the boot hangs.
//   HELD_HOLD     nobody writes the kept log lines, and every writer waits behind them.
//   MGR_HOLD      console_mgr stops servicing deferred work; poll wakes strand.
//   READER_BUSY   the single-reader guard refuses every later devcons_read.
//
// So a test's failure destroys the diagnosis of everything after it -- the exact
// shape #74/#85/#87 are in other clothes. TEST_YIELD_UNTIL_SOFT was the
// per-site answer and it only covers the wait; an ordinary assert in the window
// is the far commoner case, and per-site discipline cannot cover a site that
// does not exist yet.
//
// Releasing here is safe unconditionally (each release is idempotent), but the
// bitmask is the point: a silent auto-repair would hide the leak it repaired.
// The caller reports what it had to clean up and FAILS the offending test --
// make the operation report its effect, never predict it.
u32 cons_test_release_owned_state(void) {
    u32 owned = 0;

    if (g_cons_echo_capture) {
        owned |= CONS_TEST_OWNED_ECHO_CAPTURE;
        cons_test_echo_capture(false);
    }
    if (cons_test_tx_role_held()) {
        owned |= CONS_TEST_OWNED_TX_ROLE;
        cons_test_tx_role_drop();
    }
    if (__atomic_load_n(&g_cons_held_hold, __ATOMIC_ACQUIRE)) {
        owned |= CONS_TEST_OWNED_HELD_HOLD;
        cons_test_held_hold(false);
    }
    if (__atomic_load_n(&g_cons_mgr_hold, __ATOMIC_ACQUIRE)) {
        owned |= CONS_TEST_OWNED_MGR_HOLD;
        cons_test_mgr_hold(false);
    }
    irq_state_t s = spin_lock_irqsave(&g_cons.lock);
    bool busy = cons_reader_busy_load();
    if (busy) cons_reader_busy_store(false);
    spin_unlock_irqrestore(&g_cons.lock, s);
    if (busy) {
        owned |= CONS_TEST_OWNED_READER_BUSY;
        poll_waiter_list_wake(&g_cons.reader_waiters);
    }
    // IM-1: an episode a test left OPEN freezes every later non-attached
    // console reader/writer -- the boot hangs at the login prompt; one left
    // merely ARMED lets a real BREAK open an episode behind a synthetic (by
    // then freed) authority. Close + disarm, and report.
    if (cons_episode_active_load() || cons_episode_armed_load()) {
        owned |= CONS_TEST_OWNED_EPISODE;
        cons_episode_disarm();
        (void)cons_episode_end();
    }
    if (__atomic_load_n(&g_cons_test_window, __ATOMIC_ACQUIRE)) {
        owned |= CONS_TEST_OWNED_WINDOW;
        cons_test_set_window_hook(NULL);
    }
    if (cons_tx_room_wait_ns() != CONS_TX_ROOM_WAIT_NS) {
        owned |= CONS_TEST_OWNED_ROOM_FAR;
        cons_test_tx_room_wait_far(0u);
    }

    return owned;
}
#endif

static void devcons_reset(void)    { /* no-op */ }
static void devcons_init(void)     { /* no-op — UART came up at boot */ }
static void devcons_shutdown(void) { /* no-op */ }

static struct Spoor *devcons_attach(const char *spec) {
    (void)spec;
    return dev_simple_attach(&devcons, QTFILE);
}

static struct Walkqid *devcons_walk(struct Spoor *c, struct Spoor *nc,
                                    const char **name, int nname) {
    (void)c; (void)nc; (void)name; (void)nname;
    return NULL;
}

static int devcons_stat(struct Spoor *c, u8 *dp, int n) {
    (void)c; (void)dp; (void)n;
    return -1;
}

static struct Spoor *devcons_open(struct Spoor *c, int omode) {
    return dev_simple_open(c, omode);
}

static struct Spoor *devcons_create(struct Spoor *c, const char *name, int omode, u32 perm, u32 gid) {
    (void)c; (void)name; (void)omode; (void)perm; (void)gid;
    return NULL;
}

static int devcons_close(struct Spoor *c) {
    dev_simple_close(c);
    return 0;
}

// =============================================================================
// IM-1: the trusted EPISODE (IMPERIUM-DESIGN.md 11.3; TRUSTED-PATH.md 12;
// I-27 ENFORCED on the serial medium).
// =============================================================================
//
// A serial BREAK (the SAK) with an ARMED trusted login authority opens an
// EPISODE: from BEGIN to END the console belongs to the console-ATTACHED Proc
// alone. Everything else that could read, write, or reshape the console is
// FROZEN -- parked, never dropped (ratified fork F2) -- so the keystrokes that
// follow the SAK reach exactly one reader, and the bytes the authority paints
// are the only EL0 bytes on the wire. While an episode is open:
//
//   READ    a non-attached reader never holds the reader slot: one parked on
//           data at BEGIN vacates the slot and re-parks on episode_waiters;
//           one arriving parks there before taking the slot. The attached
//           reader drains, waiting its turn on reader_waiters if the vacating
//           holder is still on its way out.
//   WRITE   a non-attached writer parks BEFORE the TX writer role; one holding
//           the role at BEGIN finishes the staged chunk in flight and returns
//           short at the next boundary. Kernel writers (cons_kernel_writer_-
//           begin, cons_diag_line_*) are untouched -- diagnostics and the
//           Halls still print.
//   LOG     a non-attached SYS_PUTS does not wait: its bytes are kept, whole or
//           not at all (operator vote 235), and written after END, in the order
//           they came, before anything a frozen writer still has to say. A service
//           that says a line is thus not stopped by a person who reads a panel.
//           What does not fit waits as a write does, and so does the line of the
//           Proc that carries a shutdown through: it is spoken to that person.
//           A log write the BEGIN cut goes on by the same rule, so no line is
//           ever left half said.
//   POLL    a non-attached poller sees no readiness: neither POLLIN (the
//           count of key bytes is a side channel on the secret) nor POLLOUT
//           (a write would freeze). Its hook stays registered; END's hook
//           walk re-samples it.
//   CONSCTL a non-attached mode write is refused (-1): the native twin of the
//           C2-k1b F2 phenotype gate -- an inherited consctl fd must not flip
//           ECHO back on under the trusted prompt, nor a renderer's
//           `serialsilent 1` blank the provincia on the medium the SAK just
//           restored.
//   FEED    the renderer's keystroke injection is refused (-1) (G4): the
//           graphical keyboard is not the trusted input on a serial episode.
//   DRAIN   unchanged -- the renderer's mirror carries public bytes only
//           (ECHO is off, so no key byte is ever echoed into it).
//
// BEGIN discards EVERY pending input byte -- the cooked partial line AND the
// ring's committed lines -- because a SAK is the operator's declaration that
// what came before is not for the trusted prompt: pre-SAK bytes must never be
// the first bytes of the secret, whether the shell had drained them or not.
// The serial side queue goes with them (vote 73), so no pre-SAK byte is left
// anywhere for the attached reader's first drain to bring in.
//
// No kernel timeout, by design: an episode ended behind the consumer's back
// would route the next keystrokes -- the secret -- to the shell. The consumer
// bounds its own prompt and ENDs; its death, relinquish or replacement ends
// the episode fail-safe (proc.c), and a hung consumer is a hung TCB, the class
// of corvus dying at boot.
//
// Locking: the flags flip under g_cons.lock; the parked waiters are woken with
// it RELEASED (poll_waiter_list_wake nests a wakeup per waiter; the hold stays
// short). proc.c calls end / abandon / arm / disarm
// UNDER g_proc_table_lock -- the table -> cons edge; there is no reverse edge
// (cons_input_read's owner query runs with g_cons.lock released, and no cond
// takes a lock).

bool cons_episode_armed(void)  { return cons_episode_armed_load(); }
bool cons_episode_active(void) { return cons_episode_active_load(); }

void cons_episode_arm(void)    { cons_episode_armed_store(true); }
void cons_episode_disarm(void) { cons_episode_armed_store(false); }

// The episode's trust predicate for the CALLING context: frozen iff an
// episode is open and the caller is a Proc that is not console-attached. A
// NULL thread/Proc is kernel context, which the episode never freezes. A
// kproc thread (the in-kernel tests' consumers and writers) is a Proc that
// is NOT attached, and IS frozen -- the conservative reading, and what the
// tests rely on. Takes no lock (an atomic flag + an atomic proc_flags load),
// so it is legal under g_cons.lock and under a Rendez lock.
static bool cons_caller_frozen(void) {
    if (!cons_episode_active_load()) return false;
    struct Thread *t = current_thread();
    if (!t || !t->proc) return false;
    return !proc_is_console_attached(t->proc);
}

// A writer waits for the kept log lines as well: nothing it writes overtakes them.
static bool cons_writer_frozen(void) {
    if (!cons_episode_active_load() && cons_held_load() == 0u) return false;
    struct Thread *t = current_thread();
    return t && t->proc && !proc_is_console_attached(t->proc);
}

// Keep a log line until the open episode ENDs. False when none is open or the ring has
// no room for all of it: the caller waits.
static bool cons_held_put(const u8 *b, long n) {
    irq_state_t s = spin_lock_irqsave(&g_cons.lock);
    const u32 count = g_cons_held.count;
    const bool fits = cons_episode_active_load() && n <= (long)(CONS_HELD_SIZE - count);
    if (fits) {
        for (u32 i = 0; i < (u32)n; i++)
            g_cons_held.buf[(g_cons_held.head + count + i) & (CONS_HELD_SIZE - 1u)] = b[i];
        __atomic_store_n(&g_cons_held.count, count + (u32)n, __ATOMIC_RELAXED);
    }
    spin_unlock_irqrestore(&g_cons.lock, s);
    return fits;
}

// Cook the next chunk of the kept lines into `stage`, cut after its last line as a
// writer's is. Returns the bytes it stands for: 0 while an episode is open, or when
// nothing is kept.
static u32 cons_held_stage(u32 tio, u8 *stage, u32 cap, u32 *out_len) {
    u32 used = 0u, len = 0u, line_used = 0u, line_len = 0u;
    irq_state_t s = spin_lock_irqsave(&g_cons.lock);
    const u32 count = cons_episode_active_load() ? 0u : g_cons_held.count;
    while (used < count) {
        const u8   c    = g_cons_held.buf[(g_cons_held.head + used) & (CONS_HELD_SIZE - 1u)];
        const bool crlf = c == (u8)'\n' && (tio & CONS_ONLCR);
        if (len + (crlf ? 2u : 1u) > cap) break;
        if (crlf) stage[len++] = (u8)'\r';
        stage[len++] = c;
        used++;
        if (c == (u8)'\n') {
            line_used = used;
            line_len  = len;
        }
    }
    spin_unlock_irqrestore(&g_cons.lock, s);
    if (used < count && line_used > 0u) {
        used = line_used;
        len  = line_len;
    }
    *out_len = len;
    return used;
}

static void cons_held_drop(u32 n) {
    irq_state_t s = spin_lock_irqsave(&g_cons.lock);
    if (n > g_cons_held.count) n = g_cons_held.count;
    g_cons_held.head = (g_cons_held.head + n) & (CONS_HELD_SIZE - 1u);
    __atomic_store_n(&g_cons_held.count, g_cons_held.count - n, __ATOMIC_RELAXED);
    spin_unlock_irqrestore(&g_cons.lock, s);
}

// Write what is kept, and let the writers behind it go. An episode that opens meanwhile
// ends this at the next chunk, as it ends any writer's turn; the rest stays kept. A line
// that nobody takes from costs what it costs a writer: the rest is dropped (#67), or each
// chunk would hold up the console for the deadline again.
static void cons_held_write(void) {
    u8   stage[CONS_TX_STAGE];
    u32  used, len;
    bool intr = false;
    if (cons_tx_role_acquire(false) != 0) return;
    for (;;) {
        const bool loud = cons_log_serial_load();
        used = cons_held_stage(loud ? CONS_ONLCR : cons_termios_load(), stage, CONS_TX_STAGE, &len);
        if (used == 0u) break;
        const u32 acc = cons_emit_bulk_wait(stage, len, loud, loud, &intr);
        cons_held_drop(acc == len ? used : CONS_HELD_SIZE);
        cons_test_window();
    }
    cons_tx_kick();
    cons_tx_role_release();
    if (cons_held_load() == 0u) proc_wake_or_owe(&g_cons.episode_waiters_owed);
}

#ifdef KERNEL_TESTS
u32 cons_test_held(void) { return cons_held_load(); }

void cons_test_held_hold(bool on) {
    __atomic_store_n(&g_cons_held_hold, on, __ATOMIC_RELEASE);
    if (!on) wakeup(&g_cons_held_rendez);
}
#endif

static int cons_held_due(void *arg) {
    (void)arg;
#ifdef KERNEL_TESTS
    if (__atomic_load_n(&g_cons_held_hold, __ATOMIC_ACQUIRE)) return 0;
#endif
    return cons_held_load() != 0u && !cons_episode_active_load();
}

#ifdef KERNEL_TESTS
bool cons_test_held_rests(void) {
    const irq_state_t s = spin_lock_irqsave(&g_cons_held_rendez.lock);
    const bool rests = g_cons_held_rendez.waiter != NULL && !cons_held_due(NULL);
    spin_unlock_irqrestore(&g_cons_held_rendez.lock, s);
    return rests;
}
#endif

// The kthread that writes the kept lines. Not the END: that runs under g_proc_table_lock,
// or in a trusted Proc that is dying and whose waits end at once. Not console_mgr either: it
// serves the SAK, which must not wait for a slow serial line.
void cons_held_main(void) {
    for (;;) {
        (void)tsleep(&g_cons_held_rendez, cons_held_due, NULL, 0);
        cons_held_write();
    }
}

static int cons_episode_over(void *arg) {
    (void)arg;
    return !cons_episode_active_load();
}

static int cons_writer_clear(void *arg) {
    (void)arg;
    return !cons_episode_active_load() && cons_held_load() == 0u;
}

// Park until `over` holds: a reader's cons_episode_over (the open episode ENDed), a
// writer's cons_writer_clear (and the kept lines are out). Both flags change under
// g_cons.lock and are woken for after it. Returns 0 (it holds, or held already),
// TSLEEP_INTR (#811 death-interrupt; the caller unwinds) or TSLEEP_NOTEINTR (a
// caught note, ARCH 8.8.3: the caller returns EINTR). Every caller is a read or
// write of the console on signal(7)'s list, so the park opts in. The #354
// register-then-observe shape: the hook is registered under g_cons.lock
// BEFORE tsleep re-samples the flag under the waiter's own Rendez lock, so an
// END's clear-then-wake is either seen by the cond re-check or delivered to
// the registered hook (I-9); the stack Rendez/hook are unregistered before
// this frame pops (poll.tla NoStaleHook). Untimed (deadline 0): no kernel
// timeout, see above.
static int cons_episode_park(int (*over)(void *)) {
    struct Rendez      pr;
    struct poll_waiter pw;
    rendez_init(&pr);
    poll_waiter_init(&pw, &pr);

    irq_state_t s = spin_lock_irqsave(&g_cons.lock);
    if (over(NULL)) {
        spin_unlock_irqrestore(&g_cons.lock, s);
        return 0;
    }
    poll_waiter_list_register(&g_cons.episode_waiters, &pw);
    g_cons.episode_parked++;
    spin_unlock_irqrestore(&g_cons.lock, s);

    int ts = tsleep_noteintr(&pr, over, NULL, 0);
    poll_waiter_list_unregister(&pw);

    s = spin_lock_irqsave(&g_cons.lock);
    g_cons.episode_parked--;
    spin_unlock_irqrestore(&g_cons.lock, s);
    return (ts == TSLEEP_INTR || ts == TSLEEP_NOTEINTR) ? ts : 0;
}

// Wake everything an episode transition may have parked: the frozen readers
// and writers, the reader parked on data (a non-attached one vacates at
// BEGIN, an attached one re-evaluates at END), the kthread that writes the
// kept log lines, the reader-slot waiters, and
// the pollers (readiness changes for the non-attached at both transitions).
// The caller released g_cons.lock; a wake with no waiter is a no-op. Every
// transition but the test reset runs under g_proc_table_lock (proc.c), and
// any number of Procs' hooks may be on these lists, so there the walks are
// owed to that lock's release (proc_wake_or_owe). The SAK's BEGIN runs on
// console_mgr, and its release comes before the mgr's next relay walk of
// poll_list: a secret keystroke's relay still never precedes BEGIN's walk
// (cons_poll.tla's Begin, which walks both lists in its own step).
static void cons_episode_wake_all(void) {
    proc_wake_or_owe(&g_cons.episode_waiters_owed);
    wakeup(&g_cons_data_rendez);
    if (cons_held_due(NULL)) wakeup(&g_cons_held_rendez);   // at rest while nothing is kept
    proc_wake_or_owe(&g_cons.reader_waiters_owed);
    proc_wake_or_owe(&g_cons.poll_list_owed);
    proc_wake_or_owe(&g_cons.episode_poll_owed);
}

#ifdef KERNEL_TESTS
void cons_test_episode_wake_all(void) {
    cons_episode_wake_all();
}

struct poll_waiter_list *cons_test_episode_waiters(void) {
    return &g_cons.episode_waiters;
}
#endif

static void cons_episode_diag(const char *what) {
    u8 bytes[CONS_DIAG_LINE_MAX];
    struct cons_diag_line l;
    cons_diag_line_init(&l, bytes, sizeof(bytes));
    cons_diag_line_puts(&l, "cons: trusted episode ");
    cons_diag_line_puts(&l, what);
    cons_diag_line_puts(&l, "\n");
    (void)cons_diag_line_emit(&l);
}

// BEGIN. Called by proc_console_sak (console_mgr's process context) UNDER
// g_proc_table_lock, so the trusted Proc it decided on cannot die, relinquish
// or be replaced between the decision and this; the arm is re-checked under
// g_cons.lock anyway (belt: a test reset clears it without the table lock).
// Returns true iff an episode opened. Already open -> no-op (a repeat SAK is
// idempotent; the saved termios is NOT re-saved, or END would restore RAW).
bool cons_episode_begin(void) {
    irq_state_t s = spin_lock_irqsave(&g_cons.lock);
    if (!cons_episode_armed_load() || cons_episode_active_load()) {
        spin_unlock_irqrestore(&g_cons.lock, s);
        return false;
    }
    g_cons.episode_saved_termios = cons_termios_load();
    cons_termios_store(g_cons.episode_saved_termios
                       & ~(CONS_ICANON | CONS_ECHO | CONS_ISIG | CONS_ICRNL));
    // The operator's SAK abandoned it (the I-20 "ISIG characters discard the
    // pending line" disposition, widened to the committed lines by the argument
    // in the header).
    cons_forget_input_locked();
    cons_episode_active_store(true);
    spin_unlock_irqrestore(&g_cons.lock, s);
    cons_episode_wake_all();
    cons_episode_diag("BEGIN (SAK)");
    return true;
}

// The one close transition: restore the termios word BEGIN saved (a mode write
// the attached authority made meanwhile is deliberately overwritten -- END
// means "as before"), clear the flag, wake the frozen world. True iff an
// episode was open.
//
// BEGIN emptied the input, so what waits was typed to the authority. If that is gone it
// is a passphrase cut short, and it is nobody's. A live one has read what it wanted: keys
// typed ahead in raw mode are the next reader's, and of a line mode of its own nothing is
// handed on, for an end would end whoever reads next.
static bool cons_episode_close(const char *what, bool reader_gone) {
    irq_state_t s = spin_lock_irqsave(&g_cons.lock);
    if (!cons_episode_active_load()) {
        spin_unlock_irqrestore(&g_cons.lock, s);
        return false;
    }
    if (reader_gone || (cons_termios_load() & CONS_ICANON)) cons_forget_input_locked();
    cons_termios_store(g_cons.episode_saved_termios);
    cons_episode_active_store(false);
    spin_unlock_irqrestore(&g_cons.lock, s);
    cons_episode_wake_all();
    cons_episode_diag(what);
    return true;
}

bool cons_episode_end(void) {
    return cons_episode_close("END", false);
}

// The fail-safe close: the trusted authority died, relinquished, or was
// replaced (proc.c, under g_proc_table_lock). The same transition; a distinct
// entry so the diagnostic names the cause.
bool cons_episode_abandon(void) {
    return cons_episode_close("ABANDONED (trusted proc gone)", true);
}

static int cons_reader_slot_free(void *arg) {
    (void)arg;
    return !cons_reader_busy_load();
}

// Take the reader slot. `wait`: park on reader_waiters while it is held (the
// register-then-observe shape; the release clears under g_cons.lock and wakes
// outside it); else the single-reader guard refuses. Returns 0 holding the
// slot, CONS_SLOT_BUSY when refused, TSLEEP_INTR on a death-interrupt,
// TSLEEP_NOTEINTR on a caught note (ARCH 8.8.3; the slot is not held). The
// busy code is POSITIVE on purpose: TSLEEP_INTR is -1, and a -1 "busy" was
// indistinguishable from it (cons.read_busy_guard caught the collision).
#define CONS_SLOT_BUSY  1
static int cons_reader_slot_take(bool wait) {
    for (;;) {
        irq_state_t s = spin_lock_irqsave(&g_cons.lock);
        if (!cons_reader_busy_load()) {
            cons_reader_busy_store(true);
            spin_unlock_irqrestore(&g_cons.lock, s);
            return 0;
        }
        if (!wait) {
            spin_unlock_irqrestore(&g_cons.lock, s);
            return CONS_SLOT_BUSY;
        }
        struct Rendez      pr;
        struct poll_waiter pw;
        rendez_init(&pr);
        poll_waiter_init(&pw, &pr);
        poll_waiter_list_register(&g_cons.reader_waiters, &pw);
        spin_unlock_irqrestore(&g_cons.lock, s);
        int ts = tsleep_noteintr(&pr, cons_reader_slot_free, NULL, 0);
        poll_waiter_list_unregister(&pw);
        if (ts == TSLEEP_INTR || ts == TSLEEP_NOTEINTR) return ts;
        // AWOKEN -- re-contend (another waiter may have won).
    }
}

static void cons_reader_slot_release(void) {
    irq_state_t s = spin_lock_irqsave(&g_cons.lock);
    cons_reader_busy_store(false);
    spin_unlock_irqrestore(&g_cons.lock, s);
    poll_waiter_list_wake(&g_cons.reader_waiters);
}

// cond for the slot holder's data wait: a byte is buffered, OR an episode
// opened and this reader is not attached (it must wake to VACATE the slot --
// sleep() re-checks the cond on every wake, so a wake with a false cond would
// re-sleep, and a non-attached reader would sit on the slot through the whole
// episode). `arg` is the reader's Proc (pinned: it is the running Proc).
// proc_is_console_attached is an atomic load of proc_flags -- no lock, legal
// under the Rendez lock.
static int cons_data_or_vacate(void *arg) {
    const struct Proc *rp = (const struct Proc *)arg;
    if (cons_count_load() > 0u) return 1;
    return cons_episode_active_load() && rp && !proc_is_console_attached(rp);
}

// A-4c-1: blocking console read. Drains the RX ring; blocks on
// g_cons_data_rendez when empty (death-interruptible per #811). Single-reader:
// a 2nd concurrent blocking read returns -1 (the data Rendez is single-waiter;
// a 2nd sleeper would extinct). Returns the byte count (>= 1) on data, 0 for a ^D
// on an empty line in line mode and on a death-interrupt with nothing buffered
// (immaterial -- a group-flagged Thread never re-enters EL0), -1 on bad args /
// reader-busy, or -T_E_INTR when a caught
// note ends one of its waits (ARCH 8.8.3). Every wait comes before the first
// byte is drained, so the note never costs input; and only a Linux reader in a
// listed call sees it -- 0 would read as EOF there, which is why it is not 0.
//
// #57b: this is the ONE console-input implementation, shared by both front doors
// -- `devcons` (the SYS_CONSOLE_OPEN syscall path) and `devdev`'s /dev/cons leaf
// (the namespace path). Both call cons_input_read, so the single-reader busy-guard
// (g_cons.reader_busy) bounds the console to one reader ACROSS both doors -- there
// is no second reader path that could race the first.
//
// IM-1: the FREEZE. A non-attached reader never holds the slot while an
// episode is open: one arriving parks through the episode before taking the
// slot; one holding it at BEGIN vacates (releases, parks, re-takes). The
// attached-ness is re-read at every decision (the SAK flips it), never
// cached. A reader that has been frozen re-takes the slot by WAITING, not by
// the guard's -1 -- the attached authority may still be mid-read at END, and
// a -1 there would read to the shell as its console going away; an attached
// reader during an episode waits the same way (the holder is the vacating
// non-attached reader). Every other contender keeps the documented -1.
//
// A caught note can end a frozen reader's wait and send it back to EL0 (ARCH
// 8.8.3) before END. Its retry is still the re-take of a frozen reader, so the
// thread carries `cons_frozen_unwound` across the call boundary and the next
// read waits for the slot as `frozen_once` does. The mark is consumed by that
// next read and set again whenever a frozen wait unwinds for a note.
long cons_input_read(void *buf, long n) {
    if (!buf || n < 0) return -1;
    if (n == 0)        return 0;

    struct Thread *reader = current_thread();
    struct Proc   *rp     = reader ? reader->proc : NULL;
    bool frozen_once = reader && reader->cons_frozen_unwound;
    if (reader) reader->cons_frozen_unwound = false;

    for (;;) {
        if (cons_caller_frozen()) {
            int pk = cons_episode_park(cons_episode_over);
            if (pk == TSLEEP_INTR) return 0;
            if (pk == TSLEEP_NOTEINTR) {
                reader->cons_frozen_unwound = true;
                return -(long)T_E_INTR;
            }
            frozen_once = true;
        }
        bool wait = frozen_once ||
                    (cons_episode_active_load() && rp && proc_is_console_attached(rp));
        int rc = cons_reader_slot_take(wait);
        if (rc == TSLEEP_INTR) return 0;
        if (rc == TSLEEP_NOTEINTR) {
            if (frozen_once) reader->cons_frozen_unwound = true;
            return -(long)T_E_INTR;
        }
        if (rc == CONS_SLOT_BUSY) return -1;
        break;   // holding the slot; a BEGIN that raced the take is caught under the lock below
    }

    // RW-11 SA-1b: a TRUSTED console reader -- the session shell (the console
    // OWNER) or a console-ATTACHED authority (login/corvus) -- is an interactive
    // "terminal app" (ARCH 8.3); its wake (input arrived) should preempt NORMAL
    // work, so it is promoted to the INTERACTIVE band. The gate is NARROW on
    // purpose (audit F1): /dev/cons has NO per-open capability gate and is
    // inherited as stdin by foreground children at v1.0 (PTY is LS-8/Phase-8), so
    // an ungated promotion would let any unprivileged program that reads its stdin
    // self-promote above NORMAL and starve it (a fixed-priority band, no aging).
    // The band==NORMAL pre-check keeps the (locking) owner query off the path once
    // the reader is already promoted (sticky) -- and bounds it to interactive
    // frequency for an untrusted reader that stays NORMAL. (`reader` is the
    // current thread resolved at entry, above.)
    if (reader && reader->band == SCHED_BAND_NORMAL && rp &&
        (proc_is_console_attached(rp) || proc_is_console_owner(rp))) {
        sched_mark_interactive(reader);
    }

    u8 *out = (u8 *)buf;
    long got = 0;
    bool intr = false;
    for (;;) {
        irq_state_t s = spin_lock_irqsave(&g_cons.lock);
        // IM-1: re-checked UNDER the lock BEGIN flips the flag under, before a
        // single byte is drained -- a non-attached reader woken by BEGIN must
        // not take the key byte that landed between BEGIN and its wake. It
        // VACATES: releases the slot, parks through the episode, re-takes the
        // slot by waiting, and resumes with nothing drained.
        if (cons_episode_active_load() && rp && !proc_is_console_attached(rp)) {
            cons_reader_busy_store(false);
            spin_unlock_irqrestore(&g_cons.lock, s);
            poll_waiter_list_wake(&g_cons.reader_waiters);
            int pk = cons_episode_park(cons_episode_over);
            if (pk == TSLEEP_INTR) return got;
            if (pk == TSLEEP_NOTEINTR) {                  // vacated before a byte
                reader->cons_frozen_unwound = true;
                return -(long)T_E_INTR;
            }
            int rc = cons_reader_slot_take(true);
            if (rc == TSLEEP_NOTEINTR) {
                reader->cons_frozen_unwound = true;
                return -(long)T_E_INTR;
            }
            if (rc != 0) return got;
            continue;
        }
        u32 c = cons_count_load();
        // A canonical read ends at its line: a reader taking one line leaves the
        // next for whoever reads after it. A ^D's end is taken with what stands
        // before it, also when that has filled the buffer: else the next read
        // would find an end that nobody typed.
        bool canonical = (cons_termios_load() & CONS_ICANON) != 0u;
        bool line_ended = false;
        while (c > 0u && !line_ended) {
            u16 e = g_cons.ring[g_cons.head];
            if (e != CONS_RING_END && got == n) break;
            line_ended = e == CONS_RING_END || (canonical && e == (u16)'\n');
            if (e != CONS_RING_END) out[got++] = (u8)e;
            g_cons.head = (g_cons.head + 1u) & (CONS_RING_SIZE - 1u);
            c--;
        }
        cons_count_store(c);
        spin_unlock_irqrestore(&g_cons.lock, s);
        // Vote 73: having freed ring space, move what the side queue holds.
        cons_side_move();
        if (got > 0 || line_ended) break;   // >= 1 byte is ready, or the end of the input
        int sl = sleep_noteintr(&g_cons_data_rendez, cons_data_or_vacate, rp);
        if (sl == SLEEP_INTR) break;
        if (sl == SLEEP_NOTEINTR) { intr = true; break; }
    }

    cons_reader_slot_release();
    return (intr && got == 0) ? -(long)T_E_INTR : got;
}

static long devcons_read(struct Spoor *c, void *buf, long n, s64 off) {
    (void)c; (void)off;
    return cons_input_read(buf, n);
}

static struct Block *devcons_bread(struct Spoor *c, long n, s64 off) {
    (void)c; (void)n; (void)off;
    return NULL;
}

// Writes forward each byte to the PL011 UART via cons_emit (-> uart_putc). Plan 9
// idiom: writes don't persist — the byte IS the message. Returns the
// number of bytes accepted (== n at v1.0; UART can't fail short).
//
// LS-8b: ONLCR -- an output NL is translated to CR NL when the flag is set
// (default clear, so the pre-LS-8b behavior is unchanged: bare LF forwarded).
// The termios read is lockless (RELAXED atomic; a mode flip racing a write just
// switches translation mid-buffer -- cosmetic, never torn).
//
// #57b: the ONE console-output implementation, shared by devcons (the syscall
// path) and devdev's /dev/cons leaf (the namespace path).
// Translate up to `avail` input bytes into `stage[]` (ONLCR: NL -> CR NL when
// set), stopping at `cap` staged bytes. Returns the number of INPUT bytes
// consumed; *out_len is the staged length. Prefix-closed and deterministic:
// staging the same input with a smaller cap consumes a prefix of what the
// larger cap consumed -- which is what lets a short accept be mapped back to
// input bytes by re-staging with cap = accepted (an NL whose CR went out but
// whose LF did not counts as unwritten, exactly as the per-byte loop did).
static long cons_stage_chunk(const u8 *in, long avail, u32 tio,
                             u8 *stage, u32 cap, u32 *out_len) {
    u32  len = 0u;
    long i   = 0;
    while (i < avail) {
        u8 c = in[i];
        if (c == (u8)'\n' && (tio & CONS_ONLCR)) {
            if (len + 2u > cap) break;
            stage[len++] = (u8)'\r';
            stage[len++] = (u8)'\n';
        } else {
            if (len + 1u > cap) break;
            stage[len++] = c;
        }
        i++;
    }
    *out_len = len;
    return i;
}

// One turn with the writer role. `*cut`: an episode ended it before the last byte.
static long cons_write_turn(const u8 *bytes, long n, bool log, bool *cut) {
    // #75 (ARCH §23.5.2): hold the writer role across the WHOLE call so this
    // write's bytes are contiguous with respect to every other console writer.
    // Without it two CPUs interleave at byte granularity and tear multi-byte
    // glyphs and escape sequences. The role is a sleeping park, NOT a spinlock:
    // a contending writer parks on the role list, so a long write makes peers
    // wait but never pins a CPU.
    //
    // IM-1: the FREEZE. A non-attached writer parks BEFORE the role while an
    // episode is open (never holding the role parked -- the attached authority
    // must be able to write), and re-checks after taking it (a BEGIN can land
    // between the park and the acquire). Death: -1, nothing written. A caught
    // note (ARCH 8.8.3): -T_E_INTR, nothing written. A log line is kept instead.
    //
    // The log is cooked by itself: the modes are those of the screen's program. Whoever
    // carries a shutdown through speaks to the person in front of the screen, without a
    // descriptor for it: on the screen, and never kept back.
    const struct Thread *t = current_thread();
    const bool keeper = t && t->proc &&
        (__atomic_load_n(&t->proc->proc_flags, __ATOMIC_RELAXED) & PROC_FLAG_POWER_KEEPER);
    for (;;) {
        if (cons_writer_frozen()) {
            if (log && !keeper && cons_held_put(bytes, n)) return n;
            int pk = cons_episode_park(cons_writer_clear);
            if (pk == TSLEEP_INTR)     return -1;
            if (pk == TSLEEP_NOTEINTR) return -(long)T_E_INTR;
            continue;
        }
        int ra = cons_tx_role_acquire(true);
        if (ra == TSLEEP_NOTEINTR) return -(long)T_E_INTR;
        if (ra != 0) return -1;   // #811 death before we wrote anything
        if (!cons_writer_frozen()) break;
        cons_tx_role_release();
    }

    // The UNIT this writer pushes is a staged chunk (<= CONS_TX_STAGE cooked
    // bytes), pushed under ONE ring-lock hold when it fits -- so a ring-fitting
    // write (the common case: a console line against an 8 KiB ring) is
    // contiguous against EVERY producer, including the ones the role cannot
    // park (echo from the RX IRQ; a kernel diagnostic line from a peer CPU).
    // Those land between two chunks, never inside one (ARCH 23.5.2 "UNIT
    // ATOMICITY"). When the input runs past one stage the cut is moved back to
    // the last NL so lines stay whole across chunks; a single line longer than
    // the stage still spans two, and a FULL ring takes what fits (progress
    // beats atomicity under congestion; the #67 short-write rule is unchanged).
    const bool loud = log && cons_log_serial_load();
    const bool aside = loud && !keeper;
    u32 tio = loud ? CONS_ONLCR : cons_termios_load();
    u8   stage[CONS_TX_STAGE];
    long i = 0;
    bool intr = false;
    while (i < n) {
        // IM-1: a writer holding the role when an episode opens finishes the
        // chunk in flight and stops at the next boundary -- a short count (the
        // #67 shape), and the caller's retry parks. Never before the first
        // chunk: a zero count would read as an error to a caller that saw no
        // freeze, and the post-acquire check above already covered it.
        if (i > 0) cons_test_window();
        if (i > 0 && cons_caller_frozen()) {
            *cut = true;
            break;
        }
        u32  len;
        long used = cons_stage_chunk(bytes + i, n - i, tio, stage, CONS_TX_STAGE, &len);
        if (i + used < n && len > 0u) {
            u32 k = len;
            while (k > 0u && stage[k - 1u] != (u8)'\n') k--;
            if (k > 0u && k < len)               // cut after the last NL; re-stage exactly it
                used = cons_stage_chunk(bytes + i, n - i, tio, stage, k, &len);
        }
        if (len == 0u) break;                    // unreachable (cap >= 2 and avail >= 1); defensive
        u32 acc = cons_emit_bulk_wait(stage, len, loud, aside, &intr);
        if (acc != len) {                        // short: map the accepted prefix back to input
            u32 dummy;
            i += cons_stage_chunk(bytes + i, n - i, tio, stage, acc, &dummy);
            break;
        }
        i += used;
    }

    // Hand the FIFO whatever it can take now (the healthy case moves every byte
    // here and never arms TXIM) and arm the interrupt for any remainder.
    cons_tx_kick();
    cons_tx_role_release();
    // A caught note in the room wait (ARCH 8.8.3) ends the write like the #67
    // drop: the count of what went out, or EINTR when nothing did -- as Linux's
    // tty write answers.
    if (intr && i == 0) return -(long)T_E_INTR;
    return i;   // a short count == the #67 deadline drop, a #811 death unwind or a caught note
}

// Nobody looks at the count of a log write, so an episode that cuts one is no end of it:
// the rest is kept, or waits.
static long cons_write(const void *buf, long n, bool log) {
    if (!buf) return -1;
    if (n < 0) return -1;
    if (n == 0) return 0;
    const u8 *bytes = (const u8 *)buf;
    long done = 0;
    bool cut;
    do {
        cut = false;
        const long w = cons_write_turn(bytes + done, n - done, log, &cut);
        if (w < 0) return done > 0 ? done : w;
        done += w;
    } while (log && cut);
    return done;
}

long cons_output_write(const void *buf, long n) { return cons_write(buf, n, false); }
long cons_log_write(const void *buf, long n)    { return cons_write(buf, n, true); }

static long devcons_write(struct Spoor *c, const void *buf, long n, s64 off) {
    (void)c; (void)off;
    return cons_output_write(buf, n);
}

// =============================================================================
// G-4: the renderer drain/feed API (the /dev/consdrain + /dev/consfeed leaves,
// devdev). Reached only by the bound console renderer (the devdev open + I/O
// gates enforce proc_is_console_renderer).
// =============================================================================

// Arm the drain: the renderer's open of /dev/consdrain. Single-open (a second
// concurrent open returns -1 -- one drain fid at a time; the fid may be
// dup/inherited like any fd, the open is the mint gate). A fresh open starts a
// FRESH epoch: stale bytes from a dead renderer's epoch are discarded so the
// new holder never renders another epoch's tail.
int cons_drain_open(void) {
    irq_state_t s = spin_lock_irqsave(&g_cons_drain.lock);
    if (g_cons_drain.open) {
        spin_unlock_irqrestore(&g_cons_drain.lock, s);
        return -1;
    }
    g_cons_drain.open = true;
    g_cons_drain.head = g_cons_drain.tail = 0u;
    drain_count_store(0u);
    g_cons_drain.overflow = 0u;
    // Resetting reader_busy here is sound because no reader from the PRIOR
    // epoch can still be in flight: an in-flight cons_drain_read runs under
    // the read syscall's #844 obj pin on the drain Spoor, so the close hook
    // (the only disarm) cannot have run while it was active; and on the
    // death path a parked reader is #811-unwound (and never re-parks under
    // a pending die) BEFORE the #926/#68 close-at-exit closes the fid. A
    // stale reader surviving into a fresh epoch would race this ring and
    // make the single-waiter drain Rendez two-sleeper (an extinction) --
    // the pin + death ordering exclude it structurally.
    g_cons_drain.reader_busy = false;
    drain_pollwake_store(false);
    drain_armed_store(true);
    spin_unlock_irqrestore(&g_cons_drain.lock, s);
    return 0;
}

// Disarm: the drain fid's last close (devdev close hook; also fires via the
// #926/#68 close-at-exit when the renderer dies). Runs in process context
// (handle close paths only), so waking the parked reader + walking the poll
// hook list directly is legal (the console_mgr precedent). A reader parked
// mid-close observes !armed via the sleep cond and returns EOF.
void cons_drain_close(void) {
    // H-1 (ARCH 23.5.4): the renderer's drain closing means the renderer is
    // gone -- no renderer, no rich/cells sink, so the Beacon tier resets to
    // NONE (a respawned renderer re-advertises, like it re-writes winsize).
    // Reset BEFORE disarming the drain (audit H-1 F2): the instant `open`
    // clears, a respawned renderer can win cons_drain_open and advertise;
    // a reset ordered after the disarm could then wipe the SUCCESSOR's
    // fresh advertisement for its whole life. Reset-first closes that
    // window (the dying renderer's own tier going NONE a moment early is
    // harmless -- it is closing). Locks stay strictly sequential:
    // g_cons.lock and g_cons_drain.lock never nest anywhere.
    irq_state_t s = spin_lock_irqsave(&g_cons.lock);
    g_cons.beacon_tier = CONS_BEACON_NONE;
    cons_log_serial_store(false);
    spin_unlock_irqrestore(&g_cons.lock, s);

    s = spin_lock_irqsave(&g_cons_drain.lock);
    g_cons_drain.open = false;
    drain_armed_store(false);
    // 1b (audit F1): the renderer that requested serial-silence is gone, so the
    // routing decision is void -- clear it. The emit gate already conditions on
    // drain_armed (so serial resumes on death regardless), but keeping the flag
    // honest means introspection + a re-armed drain do not inherit a stale
    // silence. A fresh renderer re-asserts silence per bootargs after its first
    // present. Relaxed store (the flag carries no happens-before obligation).
    cons_serial_silent_store(false);
    spin_unlock_irqrestore(&g_cons_drain.lock, s);
    wakeup(&g_cons_drain_rendez);
    poll_waiter_list_wake(&g_cons_drain.poll_list);
}

// cond: drain data ready OR the drain was disarmed (EOF). Lockless RELAXED
// reads under the Rendez lock (the cons_data_ready discipline).
static int cons_drain_ready(void *arg) {
    (void)arg;
    return drain_count_load() > 0u || !drain_armed_load();
}

// Blocking drain read (the renderer's output stream). Mirrors cons_input_read:
// single-reader busy-guard; drains what is buffered (>= 1 byte) or parks on
// the drain Rendez (death-interruptible per #811); returns 0 (EOF) when the
// drain is disarmed with nothing buffered, -1 on bad args / reader-busy /
// never-armed.
long cons_drain_read(void *buf, long n) {
    if (!buf || n < 0) return -1;
    if (n == 0)        return 0;

    irq_state_t s = spin_lock_irqsave(&g_cons_drain.lock);
    if (!g_cons_drain.open || g_cons_drain.reader_busy) {
        spin_unlock_irqrestore(&g_cons_drain.lock, s);
        return -1;
    }
    g_cons_drain.reader_busy = true;
    spin_unlock_irqrestore(&g_cons_drain.lock, s);

    // RW-11 SA-1b applied to the renderer: the drain reader IS the display --
    // its wake (output arrived) should preempt NORMAL work so a keystroke's
    // echo paints promptly. The gate is structural (only the bound renderer
    // can reach this read) + narrow (band==NORMAL pre-check keeps the promoted
    // case off the locking query).
    struct Thread *reader = current_thread();
    if (reader && reader->band == SCHED_BAND_NORMAL && reader->proc &&
        proc_is_console_renderer(reader->proc)) {
        sched_mark_interactive(reader);
    }

    u8 *out = (u8 *)buf;
    long got = 0;
    for (;;) {
        s = spin_lock_irqsave(&g_cons_drain.lock);
        u32 c = drain_count_load();
        while (c > 0u && got < n) {
            out[got++] = g_cons_drain.ring[g_cons_drain.head];
            g_cons_drain.head = (g_cons_drain.head + 1u) & (CONS_DRAIN_RING_SIZE - 1u);
            c--;
        }
        drain_count_store(c);
        spin_unlock_irqrestore(&g_cons_drain.lock, s);
        if (got > 0) break;                    // >= 1 byte satisfies the read
        if (!drain_armed_load()) break;        // disarmed + empty -> EOF (0)
        if (sleep(&g_cons_drain_rendez, cons_drain_ready, NULL) == SLEEP_INTR) break;
    }

    s = spin_lock_irqsave(&g_cons_drain.lock);
    g_cons_drain.reader_busy = false;
    spin_unlock_irqrestore(&g_cons_drain.lock, s);
    return got;
}

// Drain poll: POLLIN iff buffered bytes exist OR the drain is disarmed (a
// disarmed drain reads EOF immediately -- readable by poll semantics). The
// drain leaf is read-only, so no POLLOUT. Register-then-observe under the
// drain lock (the cons_poll discipline; the hook list is walked deferred by
// console_mgr for IRQ-context edges, directly by cons_drain_close).
short cons_drain_poll(short events, struct poll_waiter *pw) {
    short revents = 0;
    irq_state_t s = spin_lock_irqsave(&g_cons_drain.lock);
    if (events & POLLIN) {
        if (drain_count_load() > 0u || !g_cons_drain.open) revents |= POLLIN;
    }
    if (pw) poll_waiter_list_register(&g_cons_drain.poll_list, pw);
    spin_unlock_irqrestore(&g_cons_drain.lock, s);
    return revents;
}

// A ^D that a line mode refused goes with that mode, as one that waits in the side
// queue does (cons_leave_line_mode_locked). It waits with the renderer, which offers
// what was refused again, first, and never holds more than CONS_FEED_KEPT: so a write
// that begins with those bytes is that offer. A renderer that has dropped them sends
// others, and its next ^D is the key it is.
#define CONS_FEED_KEPT 4096u
static u64 cons_feed_sum(const u8 *b, u32 n) {
    u64 sum = 0xcbf29ce484222325ull;                 // FNV-1a
    for (u32 i = 0; i < n; i++) sum = (sum ^ b[i]) * 0x100000001b3ull;
    return sum;
}
static u32 cons_feed_again(const u8 *b, long n, u32 *forgotten) {
    irq_state_t s = spin_lock_irqsave(&g_cons.lock);
    u32 kept = g_cons.feed_kept;
    u64 sum  = g_cons.feed_kept_sum;
    *forgotten = g_cons.inputs_forgotten;
    spin_unlock_irqrestore(&g_cons.lock, s);
    return kept != 0u && (long)kept <= n && cons_feed_sum(b, kept) == sum ? kept : 0u;
}
// The `n` bytes at `b` of a write are left. All that a line mode refused are kept, and
// else what is left of what was kept. Nothing, if a SAK fell into the write: what was
// typed before that is forgotten here too, and a renderer that is refused in an episode
// drops what it holds.
static void cons_feed_keep(const u8 *b, u32 n, const struct cons_feed_at *f) {
    if (!f->line) n = f->again > f->at ? f->again - f->at : 0u;
    if (n > CONS_FEED_KEPT) n = CONS_FEED_KEPT;
    bool end = false;
    for (u32 i = 0; i < n && !end; i++) end = b[i] == CONS_EOF;
    if (!end) n = 0u;
    u64 sum = cons_feed_sum(b, n);
    irq_state_t s = spin_lock_irqsave(&g_cons.lock);
    u32 gone = f->again && g_cons.feed_gone > f->at ? g_cons.feed_gone - f->at : 0u;
    if (!f->line || f->modes != g_cons.line_modes_left || gone > n) gone = n;
    if (f->forgotten != g_cons.inputs_forgotten) n = gone = 0u;
    g_cons.feed_kept     = n;
    g_cons.feed_gone     = gone;
    g_cons.feed_kept_sum = sum;
    spin_unlock_irqrestore(&g_cons.lock, s);
}

// The feed: the renderer's decoded keyboard bytes enter the EXISTING LS-8 line
// discipline EXACTLY as UART RX bytes do -- cooking, ECHO (whose emit lands in
// BOTH the UART and the drain -- the renderer paints its own echo), ISIG (a
// graphical Ctrl-C posts `interrupt` to the console OWNER via the LS-5 path),
// ICRNL, canonical assembly: all unchanged and backend-independent.
//
// I-27 (load-bearing, by construction): `is_break` is HARDWIRED false. A serial
// BREAK is a PL011 LINE CONDITION -- the one unforgeable SAK trigger -- and no
// feed byte sequence can synthesize it, so the renderer (untrusted for
// elevation) can never fire the SAK. The graphical SAK is a KERNEL-scanned
// trusted-tier keyboard combo (MENAGERIE section 7), a board-era surface;
// on QEMU media the trusted path stays serial (TAPESTRY section 18.7).
// #129: the feed is the SECOND producer into the RX ring, and until now the only
// UNGATED one. #174 gave the PL011 drain proper back-pressure (check, then leave
// the byte in the FIFO), but this path -- the graphical console's entire keyboard
// -- just called cons_rx_input per byte unconditionally and returned n whatever
// happened, so a full ring silently ate keystrokes and told the renderer they
// had landed. The serial console had back-pressure; the framebuffer console had
// a lie.
//
// Now it stops at the first refusal and returns a SHORT count. That is the
// ordinary POSIX answer for a write to a device with a full buffer, so it needs
// no new ABI and no renderer change beyond honoring the count it is already
// contractually obliged to honor. Refusal leaves the console byte-for-byte
// unchanged (see cons_rx_input), so the caller's retry re-offers the identical
// byte and nothing is lost or duplicated.
//
// Returning 0 (the very first byte refused) is a legal short write, NOT an
// error: a blocking writer loops, and the reader's drain frees room. It is
// deliberately not -EAGAIN -- this Dev has no non-blocking contract to hang that
// on, and an errno here would make the renderer treat back-pressure as failure.
//
// IM-1 (G4): refused (-1) while a trusted episode is open -- the graphical
// keyboard is not the trusted input on a serial episode, and an injection
// path into the RX ring during the prompt is exactly the spoof the episode
// exists to exclude. A loop that finds one opening stops short (the renderer
// retries and is refused).
//
// #129's rule for a lone Ctrl-C holds for one behind a refused terminator in the
// same write, or a renderer that keeps re-offering the terminator never reaches
// it: a reader that never comes must not hold it up. The refused line is still the
// pending assembly and goes with it; what the write held between them was never
// committed. Raw mode has no assembly, and consuming past a refused byte would
// leave a hole in the stream, so there it waits its turn.
long cons_feed_write(const void *buf, long n) {
    if (!buf || n < 0) return -1;
    if (cons_episode_active_load()) return -1;
    const u8 *bytes = (const u8 *)buf;
    struct cons_feed_at f = { 0 };
    f.again = cons_feed_again(bytes, n, &f.forgotten);
    long i = 0;
    for (; i < n; i++) {
        if (cons_episode_active_load()) break;
        cons_test_window();
        f.at = (u32)i;
        if (cons_rx_accept(bytes[i], /*is_break=*/false, &f)) continue;
        long at = i + 1;
        while (at < n && bytes[at] != 0x03u) at++;
        if (at == n || !cons_feed_intr_past_refusal()) break;
        i = at;
        f.line = false;
    }
    f.at = (u32)i;
    cons_test_window();
    cons_feed_keep(bytes + i, (u32)(n - i), &f);
    return i;
}

#ifdef KERNEL_TESTS
// #129-audit F2: the RX ring depth, NON-BLOCKING. A test cannot use cons_drain
// (= devcons.read) to observe emptiness, because that PARKS on an empty ring --
// so an assertion that should fail cleanly instead hangs the boot (the #133
// class: a test's failure must not destroy the run). The TX ring has had
// cons_test_tx_ring_count since #75; the RX side had nothing.
u32 cons_test_rx_count(void) { return cons_count_load(); }

u32 cons_test_drain_count(void)    { return drain_count_load(); }
u32 cons_test_drain_overflow(void) {
    irq_state_t s = spin_lock_irqsave(&g_cons_drain.lock);
    u32 v = g_cons_drain.overflow;
    spin_unlock_irqrestore(&g_cons_drain.lock, s);
    return v;
}
bool cons_test_drain_pollwake_pending(void) { return drain_pollwake_load(); }
#endif

static long devcons_bwrite(struct Spoor *c, struct Block *bp, s64 off) {
    (void)c; (void)bp; (void)off;
    return -1;
}

static void devcons_remove(struct Spoor *c) {
    (void)c;
}

static int devcons_wstat(struct Spoor *c, u8 *dp, int n) {
    (void)c; (void)dp; (void)n;
    return -1;
}

static struct Spoor *devcons_power(struct Spoor *c, int on) {
    (void)c; (void)on;
    return NULL;
}

// =============================================================================
// LS-8b: the /dev/consctl control surface (parse + render).
// =============================================================================
//
// The wire grammar: whitespace-separated "+name"/"-name" tokens; the names below
// are the five flags, in render order. NOT ioctl -- the Plan 9 consctl-file
// idiom (capability-microkernel SOTA agrees: a control channel). Phase-8 Pouch
// maps tcsetattr/tcgetattr <-> these strings at the boundary-line.
struct cons_flag_name { const char *name; u32 bit; };
static const struct cons_flag_name g_cons_flag_names[] = {
    { "icanon", CONS_ICANON },
    { "echo",   CONS_ECHO   },
    { "isig",   CONS_ISIG   },
    { "icrnl",  CONS_ICRNL  },
    { "onlcr",  CONS_ONLCR  },
};
#define CONS_FLAG_COUNT (sizeof(g_cons_flag_names) / sizeof(g_cons_flag_names[0]))

static bool cons_is_space(u8 c) {
    return c == (u8)' ' || c == (u8)'\t' || c == (u8)'\n' || c == (u8)'\r';
}

// Match buf[start..end) (the chars AFTER the +/- sign) against a flag name.
// Returns the bit, or 0 on no match (unknown name OR an empty token).
static u32 cons_flag_lookup(const u8 *buf, long start, long end) {
    for (size_t f = 0; f < CONS_FLAG_COUNT; f++) {
        const char *nm = g_cons_flag_names[f].name;
        long i = start;
        size_t j = 0;
        while (i < end && nm[j] != '\0' && (u8)nm[j] == buf[i]) { i++; j++; }
        if (i == end && nm[j] == '\0') return g_cons_flag_names[f].bit;
    }
    return 0u;
}

// #55: parse one whitespace-delimited decimal token in [0, 65535] starting at
// *i (whitespace already skipped). Advances *i past the token. Returns the
// value, or -1 on malformed (empty / non-digit / overflow).
static long cons_parse_u16_token(const u8 *b, long n, long *i) {
    long j = *i;
    long v = 0;
    long digits = 0;
    while (j < n && !cons_is_space(b[j])) {
        u8 ch = b[j];
        if (ch < (u8)'0' || ch > (u8)'9') return -1;
        v = v * 10 + (long)(ch - (u8)'0');
        if (v > 65535) return -1;                            // the u16 band
        digits++;
        j++;
    }
    if (digits == 0) return -1;
    *i = j;
    return v;
}

// Whether the token at `i` is the verb `word`: the index behind it, or -1.
static long cons_verb_at(const u8 *b, long n, long i, const char *word) {
    while (*word && i < n && b[i] == (u8)*word) { i++; word++; }
    return *word == '\0' && (i == n || cons_is_space(b[i])) ? i : -1;
}

long cons_set_mode_cmd(const void *buf, long n, bool allow_flags) {
    if (!buf || n < 0) return -1;
    // IM-1: while an episode is open only the attached authority may reshape
    // the console -- the native twin of the C2-k1b F2 phenotype gate (which
    // keys on the OWNER's session and is empty post-SAK anyway). The
    // renderer's verbs are refused too: `serialsilent 1` under the trusted
    // prompt would blank the provincia on the emergency medium the SAK just
    // restored. Refused BEFORE the parse so a frozen writer learns nothing
    // about the grammar's acceptance of its tokens, and asked again under
    // g_cons.lock before anything is stored (below).
    if (cons_caller_frozen()) return -1;
    const u8 *b = (const u8 *)buf;

    // Parse ALL tokens first (atomic apply): a single malformed token rejects
    // the whole write with no change (the tcsetattr-is-atomic seam).
    u32 set_mask = 0u, clear_mask = 0u;
    int tokens = 0;
    bool have_ws = false;                                     // #55 winsize staged
    long ws_cols = 0, ws_rows = 0;
    bool have_beacon = false;                                 // H-1 tier staged
    u32 beacon = CONS_BEACON_NONE;
    bool have_silent = false;                                 // 1b serialsilent staged
    long silent_val = 0;
    bool have_log = false;                                    // logserial staged
    long log_val = 0;
    long i = 0;
    while (i < n) {
        while (i < n && cons_is_space(b[i])) i++;            // skip whitespace
        if (i >= n) break;
        u8 sign = b[i];
        // #55 (ARCH 23.5.3): the `winsize <cols> <rows>` verb -- the ptyfs
        // PTY-2c grammar, byte-identical. Staged with the flag masks so the
        // whole write stays atomic (a malformed winsize rejects everything).
        if (sign == (u8)'w' && i + 7 <= n &&
            b[i+1]==(u8)'i' && b[i+2]==(u8)'n' && b[i+3]==(u8)'s' &&
            b[i+4]==(u8)'i' && b[i+5]==(u8)'z' && b[i+6]==(u8)'e' &&
            (i + 7 == n || cons_is_space(b[i+7]))) {
            i += 7;
            while (i < n && cons_is_space(b[i])) i++;
            ws_cols = cons_parse_u16_token(b, n, &i);
            if (ws_cols < 0) return -1;
            while (i < n && cons_is_space(b[i])) i++;
            ws_rows = cons_parse_u16_token(b, n, &i);
            if (ws_rows < 0) return -1;
            have_ws = true;
            tokens++;
            continue;
        }
        // H-1 (BEACON.md 12.3): the `beacon <tier>` verb -- the renderer's
        // render-capability advertisement. Staged like winsize (atomic whole-
        // write reject on a malformed tier word). Allowed on a renderer-minted
        // consctl (see the F2 note below): the renderer IS the tier authority,
        // and a lying tier only changes how consumers format bytes -- it
        // confers nothing (ARCH 23.5.4).
        if (sign == (u8)'b' && i + 6 <= n &&
            b[i+1]==(u8)'e' && b[i+2]==(u8)'a' && b[i+3]==(u8)'c' &&
            b[i+4]==(u8)'o' && b[i+5]==(u8)'n' &&
            (i + 6 == n || cons_is_space(b[i+6]))) {
            i += 6;
            while (i < n && cons_is_space(b[i])) i++;
            long w = i;
            while (i < n && !cons_is_space(b[i])) i++;
            long wl = i - w;
            if (wl == 4 && b[w]==(u8)'n' && b[w+1]==(u8)'o' &&
                b[w+2]==(u8)'n' && b[w+3]==(u8)'e') {
                beacon = CONS_BEACON_NONE;
            } else if (wl == 5 && b[w]==(u8)'c' && b[w+1]==(u8)'e' &&
                       b[w+2]==(u8)'l' && b[w+3]==(u8)'l' && b[w+4]==(u8)'s') {
                beacon = CONS_BEACON_CELLS;
            } else if (wl == 4 && b[w]==(u8)'r' && b[w+1]==(u8)'i' &&
                       b[w+2]==(u8)'c' && b[w+3]==(u8)'h') {
                beacon = CONS_BEACON_RICH;
            } else {
                return -1;                                   // unknown tier word
            }
            have_beacon = true;
            tokens++;
            continue;
        }
        // DISPLAY-MODES.md 1b: the `serialsilent <0|1>` verb. Like winsize it is
        // renderer-writable (handled BEFORE the +/- allow_flags gate) -- silence
        // is a display-routing decision by the display owner, not a termios flag,
        // so it does NOT widen the CCONSWINSZONLY authority the #55 audit F2 gate
        // narrows (it cannot flip ECHO/ICANON or defeat the serial-input mask;
        // it only drops EL0 OUTPUT on the serial UART, never kernel diagnostics).
        if (sign == (u8)'s' && i + 12 <= n &&
            b[i+1]==(u8)'e' && b[i+2]==(u8)'r' && b[i+3]==(u8)'i' && b[i+4]==(u8)'a' &&
            b[i+5]==(u8)'l' && b[i+6]==(u8)'s' && b[i+7]==(u8)'i' && b[i+8]==(u8)'l' &&
            b[i+9]==(u8)'e' && b[i+10]==(u8)'n' && b[i+11]==(u8)'t' &&
            (i + 12 == n || cons_is_space(b[i+12]))) {
            i += 12;
            while (i < n && cons_is_space(b[i])) i++;
            long v = cons_parse_u16_token(b, n, &i);
            if (v != 0 && v != 1) return -1;                 // strictly 0|1
            have_silent = true;
            silent_val = v;
            tokens++;
            continue;
        }
        // `logserial <0|1>`: the display owner's too, and as free of authority: with 1
        // the log's bytes reach the serial line, silenced or not, and with 0 they go
        // where every other output goes.
        long behind = cons_verb_at(b, n, i, "logserial");
        if (behind >= 0) {
            i = behind;
            while (i < n && cons_is_space(b[i])) i++;
            log_val = cons_parse_u16_token(b, n, &i);
            if (log_val != 0 && log_val != 1) return -1;
            have_log = true;
            tokens++;
            continue;
        }
        if (sign != (u8)'+' && sign != (u8)'-') return -1;   // malformed token
        // #55 audit F2 (+ H-1 + 1b): a renderer-minted consctl (CCONSWINSZONLY)
        // may write ONLY the renderer-authority verbs -- winsize + beacon +
        // serialsilent + logserial -- a `+`/`-` flag token rejects the whole
        // write, so a compromised renderer cannot flip the global termios (the
        // ECHO-off serial-input mask defeat). All four admitted verbs are
        // authority-free: geometry is physical, the tier only shapes formatting,
        // and the last two route OUTPUT only (never a termios flag).
        if (!allow_flags) return -1;
        long name_start = i + 1;
        long j = name_start;
        while (j < n && !cons_is_space(b[j])) j++;            // token end
        u32 bit = cons_flag_lookup(b, name_start, j);
        if (bit == 0u) return -1;                            // unknown / empty name
        if (sign == (u8)'+') { set_mask |= bit;   clear_mask &= ~bit; }
        else                 { clear_mask |= bit; set_mask   &= ~bit; }
        tokens++;
        i = j;
    }
    if (tokens == 0) return -1;                               // empty command

    bool winch = false;                                       // #55 changed?
    struct cons_rx_fx fx;
    cons_rx_fx_init(&fx);
    cons_test_window();
    irq_state_t s = spin_lock_irqsave(&g_cons.lock);
    // BEGIN forces RAW under this lock. A write that passed the check above
    // while BEGIN ran would store its bits over the episode's word -- ECHO on
    // under the trusted prompt, every key to the wire and the drain -- so the
    // check is asked again here, where BEGIN cannot interleave.
    if (cons_caller_frozen()) {
        spin_unlock_irqrestore(&g_cons.lock, s);
        return -1;
    }
    u32 cur = cons_termios_load();
    u32 nxt = (cur | set_mask) & ~clear_mask;
    cons_termios_store(nxt);
    if (have_ws) {
        // #55: iff-changed (the Linux TIOCSWINSZ / ptyfs semantics). An
        // unchanged rewrite must NOT post -- a repeat-post storm would be a
        // notes-queue DoS on the owner's pgrp (the 25.4 row obligation).
        if (g_cons.ws_cols != (u16)ws_cols || g_cons.ws_rows != (u16)ws_rows) {
            g_cons.ws_cols = (u16)ws_cols;
            g_cons.ws_rows = (u16)ws_rows;
            g_cons.winch_events++;
            winch = true;
        }
    }
    if (have_beacon)
        g_cons.beacon_tier = beacon;   // H-1: no post -- read at spawn time
    // 1b: stored under g_cons.lock for atomicity of the whole apply; the emit
    // paths read it locklessly (relaxed-atomic) with the lock released.
    if (have_silent) {
        cons_serial_silent_store(silent_val != 0);
    }
    if (have_log) cons_log_serial_store(log_val != 0);
    // The one thing a mode write does to the canonical assembly: a write that
    // CLEARS ICANON delivers the pending line[] to the reader, without the ends of
    // input that were typed; any other write leaves it alone, and raw->canonical
    // has nothing pending by construction.
    // (This used to zero line_len unconditionally -- "a mode change starts a
    // FRESH canonical line, the TCSAFLUSH discipline" -- on the premise that no
    // consumer flips mid-line. The pts job-control shell does, around every
    // foreground job, and the type-ahead head was lost. PTY-DESIGN "Mode writes
    // deliver, never discard"; the test hook cons_test_set_termios carries the
    // same rule so the production path and the cooking tests cannot diverge.)
    //
    // The corollary that binds every consctl writer stands regardless (#233):
    // set the mode BEFORE emitting the prompt that invites the input, never
    // after. A byte that races a flip placed after the prompt is handled in
    // the PRE-flip mode -- under ECHO it is rendered, which for a passphrase
    // prompt is a disclosed prefix on the I-27 trusted path. login's passphrase
    // prompt did exactly that once; the ordering is what shut the window.
    if ((cur & CONS_ICANON) != 0u && (nxt & CONS_ICANON) == 0u)
        cons_leave_line_mode_locked(&fx);
    spin_unlock_irqrestore(&g_cons.lock, s);

    // The delivered fragment wakes the reader / the mgr exactly as an RX push
    // does: the condition was set under g_cons.lock (I-9, the register-then-
    // observe pairing on the Rendez).
    cons_rx_fx_release(&fx);

    // #55: the tty:winch post runs AFTER g_cons.lock drops -- no g_cons.lock
    // -> g_proc_table_lock edge (the 25.4 row's ordering obligation). This is
    // process context (a consctl write; NEVER reachable from cons_rx_input/
    // IRQ), so no console_mgr deferral is needed, unlike the ISIG cook.
    if (winch) proc_console_post_winch();
    return n;
}

// #55: append the decimal rendering of v (known <= 65535) at out[*off].
// The caller has bounds-checked (max 5 digits).
static void cons_render_dec_u16(u8 *out, long *off, u32 v) {
    char tmp[6];
    int t = 0;
    do { tmp[t++] = (char)('0' + (v % 10u)); v /= 10u; } while (v != 0u);
    while (t > 0) out[(*off)++] = (u8)tmp[--t];
}

// C2-k1b: the flag-word getter for the phenotype TCGETS shell. A single relaxed
// atomic load -- a one-word read needs no g_cons.lock (the store side holds the
// lock only to keep the whole multi-flag/winsize apply atomic; there is no torn
// read of a u32). Same value cons_render_mode snapshots, without the string.
u32 cons_termios_get(void) {
    return cons_termios_load();
}

VISIBLE_IF_KERNEL_TESTS
u32 cons_beacon_tier(void);

long cons_render_mode(void *buf, long n) {
    if (!buf || n < 0) return 0;
    u16 wc, wr;
    cons_winsize_get(&wc, &wr);                              // coherent pair
    u32 tio = cons_termios_load();                           // atomic snapshot
    u8 *out = (u8 *)buf;
    long off = 0;
    for (size_t f = 0; f < CONS_FLAG_COUNT; f++) {
        const char *nm = g_cons_flag_names[f].name;
        long namelen = 0;
        while (nm[namelen]) namelen++;
        long need = 1 + namelen + 1;                         // sign + name + sep
        if (off + need > n) return 0;                        // too small -> nothing
        out[off++] = (tio & g_cons_flag_names[f].bit) ? (u8)'+' : (u8)'-';
        for (long k = 0; k < namelen; k++) out[off++] = (u8)nm[k];
        out[off++] = (u8)' ';                                // #55: winsize follows
    }
    // #55: `winsize <cols> <rows>` follows the flags (the ptyfs ctl_render
    // shape: "+icanon ... +onlcr winsize 80 24" -- parser parity, pouch
    // 0021's strstr(buf, "winsize ") works on either ctl). H-1: `beacon
    // <tier>` closes the line -- ABSENT on a ptyfs ctl, so consctl-line
    // consumers treat a missing beacon token as NONE (strstr, never
    // positional). Token order is flags, winsize, beacon; whole-line-or-
    // nothing on a short buffer, like the flags.
    u32 bt = cons_beacon_tier();                             // one lock hold
    const char *btw = (bt == CONS_BEACON_RICH)  ? "rich"
                    : (bt == CONS_BEACON_CELLS) ? "cells" : "none";
    long btl = (bt == CONS_BEACON_CELLS) ? 5 : 4;
    // "winsize " CCCCC ' ' RRRRR " beacon " + tier + '\n'. The reserve uses
    // the FIXED max tier width (5, "cells") -- the #55-F4 discipline: the
    // floor is deterministic, never content-dependent. Real readers are >= 96
    // bytes (pouch 0021 buf[96]); nothing native reads this line today.
    if (off + 8 + 5 + 1 + 5 + 8 + 5 + 1 > n) return 0;
    const char ws[] = "winsize ";
    for (long k = 0; ws[k]; k++) out[off++] = (u8)ws[k];
    cons_render_dec_u16(out, &off, wc);
    out[off++] = (u8)' ';
    cons_render_dec_u16(out, &off, wr);
    const char bs[] = " beacon ";
    for (long k = 0; bs[k]; k++) out[off++] = (u8)bs[k];
    for (long k = 0; k < btl; k++) out[off++] = (u8)btw[k];
    out[off++] = (u8)'\n';
    return off;
}

// #55: the coherent winsize snapshot (one g_cons.lock hold -- a reader must
// never see a torn (cols, rows) pair across a concurrent verb apply).
void cons_winsize_get(u16 *cols, u16 *rows) {
    irq_state_t s = spin_lock_irqsave(&g_cons.lock);
    if (cols) *cols = g_cons.ws_cols;
    if (rows) *rows = g_cons.ws_rows;
    spin_unlock_irqrestore(&g_cons.lock, s);
}

// H-1: the Beacon tier snapshot (ARCH 23.5.4; the cons_winsize_get shape).
VISIBLE_IF_KERNEL_TESTS
u32 cons_beacon_tier(void) {
    irq_state_t s = spin_lock_irqsave(&g_cons.lock);
    u32 bt = g_cons.beacon_tier;
    spin_unlock_irqrestore(&g_cons.lock, s);
    return bt;
}

// #55: the standalone `winsize <cols> <rows>\n` line the UNGATED /dev/winsize
// leaf serves (readback for apps that cannot mint consctl). Unset renders
// `winsize 0 0` -- the serial posture: never an error; readers fall back to
// the CPR probe (which the host terminal answers on serial).
long cons_render_winsize(void *buf, long n) {
    if (!buf || n < 20) return 0;   // #55 audit F4: "winsize 65535 65535\n" = 20 bytes exactly
    u16 wc, wr;
    cons_winsize_get(&wc, &wr);
    u8 *out = (u8 *)buf;
    long off = 0;
    const char ws[] = "winsize ";
    for (long k = 0; ws[k]; k++) out[off++] = (u8)ws[k];
    cons_render_dec_u16(out, &off, wc);
    out[off++] = (u8)' ';
    cons_render_dec_u16(out, &off, wr);
    out[off++] = (u8)'\n';
    return off;
}

// H-1 (audit F1): the standalone `beacon <tier>\n` line the UNGATED
// /dev/beacon leaf serves -- the tier readback for the session shell, which
// can neither seek its inherited consctl fd (devdev is non-seekable; the
// shared Spoor offset sits past the mode line after login's writes) nor
// mint a fresh consctl (the I-27 attach gate; attach never propagates).
// The /dev/winsize precedent exactly: a renderer self-description is not a
// secret, so the leaf is world-readable.
long cons_render_beacon(void *buf, long n) {
    if (!buf || n < 13) return 0;   // "beacon cells\n" = 13 bytes, the max
    const char *word;
    switch (cons_beacon_tier()) {
    case CONS_BEACON_RICH:  word = "rich";  break;
    case CONS_BEACON_CELLS: word = "cells"; break;
    default:                word = "none";  break;
    }
    u8 *out = (u8 *)buf;
    long off = 0;
    const char pre[] = "beacon ";
    for (long k = 0; pre[k]; k++) out[off++] = (u8)pre[k];
    for (long k = 0; word[k]; k++) out[off++] = (u8)word[k];
    out[off++] = (u8)'\n';
    return off;
}

#ifdef KERNEL_TESTS
u32 cons_winch_events(void) {
    irq_state_t s = spin_lock_irqsave(&g_cons.lock);
    u32 v = g_cons.winch_events;
    spin_unlock_irqrestore(&g_cons.lock, s);
    return v;
}
#endif // KERNEL_TESTS

// #55: the shared is-a-cons t_stat fill (ARCH 23.5.3) -- devcons (the
// SYS_CONSOLE_OPEN fd, the std-fd inheritance chain) + devdev's /dev/cons
// leaf report ONE contract: zero-fill (I-13 -- no stack garbage crosses),
// T_S_IFCHR posture (the same posture ptyfs presents, so pouch 0021's
// S_ISCHR pre-gate passes), SYSTEM-owned, and qid_path carrying
// CONS_STAT_QID_FLAG (bit 41 -- DISJOINT from ptyfs's PTS_FLAG bit 40; the
// ptsname documented-client-ABI precedent). This retires the statless-cons
// latent (fstat -1 -> pouch folded to ENOTTY -> isatty()==false on the
// console -> musl stdio ran fully-buffered).
int cons_stat_native_fill(struct Spoor *c, struct t_stat *out) {
    if (!c || !out) return -1;
    for (size_t i = 0; i < sizeof(*out); i++) ((u8 *)out)[i] = 0;
    out->mode     = T_S_IFCHR | 0620u;
    out->nlink    = 1;
    out->qid_path = CONS_STAT_QID_FLAG | c->qid.path;
    out->qid_type = QTFILE;
    out->blksize  = 256;
    out->uid      = PRINCIPAL_SYSTEM;
    out->gid      = GID_SYSTEM;
    // devno: stamped by spoor_stat_native (#100 -- the Spoor's identity, not
    // the Dev's), the devramfs idiom; the zero-fill above leaves it 0 here.
    return 0;
}

// LS-8a: the ONE console poll implementation, shared by devcons (the
// SYS_CONSOLE_OPEN fd) + devdev's /dev/cons leaf (#57b single-impl). Register-
// then-observe: sample readiness AND (if pw) install the hook, BOTH under
// g_cons.lock -- so a cons_rx_input that sets the ring count under the same lock
// is serialized against this sample+register (the producer's mutation either
// happens-before the sample, seen directly, or after, found by the deferred
// hook-list walk). POLLIN iff the ring holds >= 1 byte; POLLOUT always
// (uart_putc never blocks -- a poller must therefore request POLLIN to wait for
// input). pw is registered UNCONDITIONALLY (even when POLLIN-ready);
// sys_poll_for_proc's fast path unregisters it -- the poll.tla / devpipe
// discipline. The poll_waiter_list_register nests the list lock under
// g_cons.lock (both irqsave) -- lock order object -> list.
//
// IM-1: a FROZEN caller (an episode is open, the caller is not attached) sees
// NO readiness -- POLLIN would leak the count of key bytes, POLLOUT would
// promise a write that freezes -- and its hook goes on episode_poll_list,
// which the per-byte RX relay never walks: every hook wake costs the poller a
// kernel pass, so a frozen poller left on poll_list would take one pass per
// keystroke, handing the caller -- through its own CPU time -- the secret's
// length and cadence with the readiness word still reading 0. The choice
// holds for ONE pass only: sys_poll re-registers on every pass, so the poller
// woken at END (the transition walks both lists) re-samples unfrozen and
// re-registers on poll_list, and one woken at BEGIN moves itself here.
// Decided under g_cons.lock, the lock BEGIN/END flip the flag under, so the
// sample, the flag and the list choice are one snapshot.
short cons_poll(short events, struct poll_waiter *pw) {
    short revents = 0;
    irq_state_t s = spin_lock_irqsave(&g_cons.lock);
    bool frozen = cons_caller_frozen();
    if (!frozen) {
        if ((events & POLLIN) && cons_count_load() > 0u) revents |= POLLIN;
        if (events & POLLOUT)                            revents |= POLLOUT;
    }
    if (pw) poll_waiter_list_register(frozen ? &g_cons.episode_poll_list
                                             : &g_cons.poll_list, pw);
    spin_unlock_irqrestore(&g_cons.lock, s);
    return revents;
}

static short devcons_poll(struct Spoor *c, short events, struct poll_waiter *pw) {
    (void)c;
    return cons_poll(events, pw);
}

// #55: SYS_FSTAT on a SYS_CONSOLE_OPEN fd (the std-fd inheritance chain) --
// the shared is-a-cons contract (see cons_stat_native_fill).
static int devcons_stat_native(struct Spoor *c, struct t_stat *out) {
    return cons_stat_native_fill(c, out);
}

struct Dev devcons = {
    .dc       = 'c',
    .name     = "cons",

    .reset    = devcons_reset,
    .init     = devcons_init,
    .shutdown = devcons_shutdown,

    .attach   = devcons_attach,
    .walk     = devcons_walk,
    .stat     = devcons_stat,
    .stat_native = devcons_stat_native,      // #55: the is-a-cons qid contract
                                             // (also CL-4's clang fstat fix)

    .open     = devcons_open,
    .create   = devcons_create,
    .close    = devcons_close,

    .read     = devcons_read,
    .bread    = devcons_bread,
    .write    = devcons_write,
    .bwrite   = devcons_bwrite,
    .poll     = devcons_poll,

    .remove   = devcons_remove,
    .wstat    = devcons_wstat,
    .power    = devcons_power,
};
