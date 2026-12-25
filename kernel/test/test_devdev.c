// /dev Dev tests (#57b).
//
// Covers registration, walks, the trivial leaves (null/zero/full/random/
// urandom), and -- the load-bearing one -- the I-27 gate-at-namespace-open:
// devdev.open enforces proc_is_console_attached for cons/consctl, so binding
// /dev/cons as a walkable path adds NO ungated console front door.
//
// The mount + cross (reuse-nc through clone_walk_zero) is covered by
// test_namespace_layout (the /dev step).

#include "test.h"

#include <thylacine/cons.h>                  // #94-B: cons_test_termios + CONS_ICANON
#include <thylacine/dev.h>
#include <thylacine/devsrv.h>               // H-4d: spoor_devclass never confers 't' on devsrv
#include <thylacine/poll.h>
#include <thylacine/proc.h>
#include <thylacine/spoor.h>
#include <thylacine/stalk.h>
#include <thylacine/syscall.h>               // #55: struct t_stat + T_S_IFCHR
#include <thylacine/thread.h>
#include <thylacine/types.h>

// =============================================================================
// Helpers.
// =============================================================================

// Walk /dev/<name> (NULL nc = the legacy direct-call shape). Caller spoor_unref's
// the result. Does NOT open -- the gate test drives open() separately.
static struct Spoor *walk_to(const char *name) {
    struct Spoor *root = devdev.attach("");
    if (!root) return NULL;
    const char *names[1] = { name };
    struct Walkqid *wq = devdev.walk(root, NULL, names, 1);
    spoor_unref(root);
    if (!wq) return NULL;
    if (wq->nqid != 1) {
        spoor_unref(wq->spoor);
        walkqid_free(wq);
        return NULL;
    }
    struct Spoor *leaf = wq->spoor;
    walkqid_free(wq);
    return leaf;
}

// =============================================================================
// Tests.
// =============================================================================

void test_devdev_bestiary_smoke(void) {
    TEST_EXPECT_EQ(dev_lookup_by_dc('d'),     &devdev, "lookup 'd' = devdev");
    TEST_EXPECT_EQ(dev_lookup_by_name("dev"), &devdev, "lookup 'dev' = devdev");
    TEST_EXPECT_EQ(devdev.dc, 'd',                     "devdev.dc = 'd'");
}

void test_devdev_attach_returns_dir(void) {
    struct Spoor *c = devdev.attach("");
    TEST_ASSERT(c != NULL, "attach OK");
    TEST_EXPECT_EQ(c->qid.path, (u64)0, "root qid.path = 0");
    TEST_EXPECT_EQ(c->qid.type, QTDIR, "root QTDIR");
    spoor_unref(c);
}

void test_devdev_walk_to_each_leaf(void) {
    static const char *leaf_names[] = {
        "null", "zero", "full", "random", "urandom", "cons", "consctl",
    };
    for (size_t i = 0; i < sizeof(leaf_names) / sizeof(leaf_names[0]); i++) {
        struct Spoor *leaf = walk_to(leaf_names[i]);
        TEST_ASSERT(leaf != NULL, "walk to leaf succeeds");
        TEST_EXPECT_EQ(leaf->qid.type, QTFILE, "leaf is QTFILE");
        TEST_ASSERT(leaf->qid.path != 0, "leaf path != root");
        spoor_unref(leaf);
    }
}

// Dev.stored, which lets a read(2) go on to the end of a long buffer: the leaves whose
// bytes are made up, and none that may wait or that takes what it reads away.
void test_devdev_made_up_bytes_are_stored(void) {
    static const struct { const char *name; bool stored; } leaf[] = {
        { "zero", true }, { "full", true }, { "random", true }, { "urandom", true },
        { "null", false }, { "cons", false }, { "consctl", false }, { "consdrain", false },
        { "winsize", false },
    };
    for (size_t i = 0; i < sizeof(leaf) / sizeof(leaf[0]); i++) {
        struct Spoor *c = walk_to(leaf[i].name);
        TEST_ASSERT(c != NULL, "walk to leaf succeeds");
        bool is = devdev.stored(c);
        spoor_unref(c);
        TEST_ASSERT(is == leaf[i].stored, leaf[i].name);
    }
}

void test_devdev_walk_unknown_misses(void) {
    struct Spoor *root = devdev.attach("");
    const char *names[1] = { "does-not-exist" };
    struct Walkqid *wq = devdev.walk(root, NULL, names, 1);
    TEST_ASSERT(wq != NULL, "walk allocates");
    TEST_EXPECT_EQ(wq->nqid, 0, "walk to unknown leaf misses");
    spoor_unref(wq->spoor);
    walkqid_free(wq);
    spoor_unref(root);
}

// /dev/pts: the synthetic mount-stub DIRECTORY child (PTY-2a-2). Walkable +
// QTDIR (the mount-point identity joey's t_mount("/dev/pts") keys on); EMPTY
// (no devdev children -- ptyfs's mounted tree provides ptmx/<n>); ".." climbs
// back to the root; read/write fail (a stub, not a data node).
void test_devdev_walk_pts_dir(void) {
    struct Spoor *pts = walk_to("pts");
    TEST_ASSERT(pts != NULL, "walk to /dev/pts succeeds");
    TEST_EXPECT_EQ(pts->qid.type, QTDIR, "/dev/pts is QTDIR");
    TEST_ASSERT(pts->qid.path != 0, "/dev/pts path != root");

    // Empty pre-mount: no child resolves from the pts dir here (ptmx lives in
    // the MOUNTED ptyfs tree, never in devdev).
    const char *names[1] = { "ptmx" };
    struct Walkqid *wq = devdev.walk(pts, NULL, names, 1);
    TEST_ASSERT(wq != NULL, "walk from pts allocates");
    TEST_EXPECT_EQ(wq->nqid, 0, "pts dir has no devdev children");
    spoor_unref(wq->spoor);
    walkqid_free(wq);

    // ".." climbs back to the /dev root.
    const char *up[1] = { ".." };
    struct Walkqid *wu = devdev.walk(pts, NULL, up, 1);
    TEST_ASSERT(wu != NULL && wu->nqid == 1, "pts .. walks");
    TEST_EXPECT_EQ(wu->spoor->qid.path, (u64)0, "pts .. = the /dev root");
    spoor_unref(wu->spoor);
    walkqid_free(wu);

    // A stub, not a data node: read/write fail (-1).
    char buf[8];
    TEST_EXPECT_EQ(devdev.read(pts, buf, 8, 0), (long)-1, "pts read fails");
    TEST_EXPECT_EQ(devdev.write(pts, "x", 1, 0), (long)-1, "pts write fails");

    spoor_unref(pts);
}

// devdev_stat_native covers EVERY leaf shape, not just cons. Both halves matter
// and each came from a different branch, so the CL-4 merge had to synthesize
// them rather than pick a side -- this pins the result:
//
//   - cons          -> cons_stat_native_fill, i.e. the ONE #55 is-a-cons fill
//                      (S_IFCHR + the CONS_STAT_QID_FLAG marker that makes
//                      isatty() true), shared with devcons so the two doors
//                      cannot drift.
//   - consctl       -> S_IFCHR but deliberately NO cons flag: it is the control
//                      file, not a console, and must not read as a tty.
//   - null/zero/... -> a real shape. This is CL-4's F2: clang's
//                      FixupStandardFileDescriptors fstats its std fds and
//                      treats failure (errno != EBADF) as fatal, so a statless
//                      /dev/null makes `clang++ < /dev/null` die before it
//                      emits anything. A -1 here is not cosmetic.
//   - the dirs      -> S_IFDIR 0555 (world-searchable, so the resolver crosses).
//   - winsize/beacon-> S_IFCHR 0444 (H-1: the ungated report-leaf pair; the
//                      per-leaf tests own the assertions).
//   - anything else -> -1, rather than inventing a shape.
void test_devdev_stat_native_leaves(void) {
    struct t_stat st;

    struct Spoor *cons = walk_to("cons");
    TEST_ASSERT(cons != NULL, "walk cons");
    TEST_EXPECT_EQ((long)devdev.stat_native(cons, &st), 0L, "cons stats");
    TEST_ASSERT((st.mode & T_S_IFMT) == T_S_IFCHR, "cons is S_IFCHR");
    TEST_ASSERT((st.qid_path & CONS_STAT_QID_FLAG) != 0u,
                "cons carries the is-a-cons marker (shared #55 fill)");
    spoor_unref(cons);

    struct Spoor *cc = walk_to("consctl");
    TEST_ASSERT(cc != NULL, "walk consctl");
    TEST_EXPECT_EQ((long)devdev.stat_native(cc, &st), 0L, "consctl stats");
    TEST_ASSERT((st.mode & T_S_IFMT) == T_S_IFCHR, "consctl is S_IFCHR");
    TEST_ASSERT((st.qid_path & CONS_STAT_QID_FLAG) == 0u,
                "consctl is NOT marked a cons (it is the control file)");
    spoor_unref(cc);

    // The CL-4 F2 leaves. `clang++ < /dev/null` depends on this being 0.
    static const char *const trivial[] = { "null", "zero", "full", "random", "urandom" };
    for (unsigned i = 0; i < sizeof(trivial) / sizeof(trivial[0]); i++) {
        struct Spoor *s = walk_to(trivial[i]);
        TEST_ASSERT(s != NULL, "walk trivial leaf");
        TEST_EXPECT_EQ((long)devdev.stat_native(s, &st), 0L,
                       "trivial leaf stats (CL-4 F2: clang fstats its std fds)");
        TEST_ASSERT((st.mode & T_S_IFMT) == T_S_IFCHR, "trivial leaf is S_IFCHR");
        TEST_ASSERT(st.uid == PRINCIPAL_SYSTEM && st.gid == GID_SYSTEM,
                    "trivial leaf is system-owned");
        spoor_unref(s);
    }

    // /dev itself is a searchable directory, or the resolver cannot cross onto it.
    struct Spoor *root = devdev.attach("");
    TEST_ASSERT(root != NULL, "attach /dev");
    TEST_EXPECT_EQ((long)devdev.stat_native(root, &st), 0L, "/dev stats");
    TEST_ASSERT((st.mode & T_S_IFMT) == T_S_IFDIR && (st.mode & 0111u) != 0u,
                "/dev is a searchable directory");
    spoor_unref(root);
}

// The trivial leaves are world-rw + UNGATED: these opens succeed regardless of
// console-attach state (the test thread is not console-attached). That implicitly
// proves the gate is leaf-specific (cons/consctl only).
void test_devdev_trivial_leaves(void) {
    char buf[16];

    // /dev/null: read EOF; write consumed.
    struct Spoor *nul = walk_to("null");
    TEST_ASSERT(nul != NULL && devdev.open(nul, 0) != NULL, "open /dev/null (ungated)");
    TEST_EXPECT_EQ(devdev.read(nul, buf, 16, 0), (long)0, "/dev/null read EOF");
    TEST_EXPECT_EQ(devdev.write(nul, "abc", 3, 0), (long)3, "/dev/null consumes write");
    devdev.close(nul); spoor_unref(nul);

    // /dev/zero: read zero-fills; write consumed.
    struct Spoor *zer = walk_to("zero");
    TEST_ASSERT(zer != NULL && devdev.open(zer, 0) != NULL, "open /dev/zero");
    for (int i = 0; i < 16; i++) buf[i] = 0x5a;
    TEST_EXPECT_EQ(devdev.read(zer, buf, 16, 0), (long)16, "/dev/zero reads 16");
    {
        bool all_zero = true;
        for (int i = 0; i < 16; i++) if (buf[i] != 0) all_zero = false;
        TEST_ASSERT(all_zero, "/dev/zero zero-fills");
    }
    TEST_EXPECT_EQ(devdev.write(zer, "x", 1, 0), (long)1, "/dev/zero consumes write");
    devdev.close(zer); spoor_unref(zer);

    // /dev/full: read zero-fills; write FAILS (full disk).
    struct Spoor *ful = walk_to("full");
    TEST_ASSERT(ful != NULL && devdev.open(ful, 0) != NULL, "open /dev/full");
    TEST_EXPECT_EQ(devdev.read(ful, buf, 8, 0), (long)8, "/dev/full reads 8");
    TEST_EXPECT_EQ(devdev.write(ful, "x", 1, 0), (long)-1, "/dev/full write fails");
    devdev.close(ful); spoor_unref(ful);

    // /dev/random: CSPRNG (two reads differ); write consumed.
    struct Spoor *rnd = walk_to("random");
    TEST_ASSERT(rnd != NULL && devdev.open(rnd, 0) != NULL, "open /dev/random");
    char a[16], b[16];
    long ra = devdev.read(rnd, a, 16, 0);
    long rb = devdev.read(rnd, b, 16, 0);
    TEST_ASSERT(ra == 16 && rb == 16, "/dev/random reads 16");
    {
        bool differ = false;
        for (int i = 0; i < 16; i++) if (a[i] != b[i]) differ = true;
        TEST_ASSERT(differ, "/dev/random two reads differ (CSPRNG)");
    }
    TEST_EXPECT_EQ(devdev.write(rnd, "x", 1, 0), (long)1, "/dev/random consumes write");
    devdev.close(rnd); spoor_unref(rnd);

    // /dev/urandom: alias of random.
    struct Spoor *urn = walk_to("urandom");
    TEST_ASSERT(urn != NULL && devdev.open(urn, 0) != NULL, "open /dev/urandom");
    TEST_EXPECT_EQ(devdev.read(urn, buf, 8, 0), (long)8, "/dev/urandom reads 8");
    devdev.close(urn); spoor_unref(urn);
}

// The I-27 gate-at-namespace-open: devdev.open of cons/consctl requires
// proc_is_console_attached -- identical to SYS_CONSOLE_OPEN. Without attach, the
// name resolves (walk) but open FAILS, so binding /dev/cons adds no ungated
// console front door. Results are gathered under controlled attach state, then
// the state is RESTORED before the asserts (a failing assert must never leave the
// test thread wrongly console-attached) -- the devctl kernel-base temp-elevate
// pattern.
void test_devdev_cons_gate(void) {
    struct Thread *t = current_thread();
    TEST_ASSERT(t != NULL && t->proc != NULL, "test thread has a proc");
    struct Proc *p = t->proc;
    bool saved = proc_is_console_attached(p);

    // DENY: not console-attached -> open of cons/consctl fails.
    proc_revoke_console_attached(p);
    struct Spoor *cons_d = walk_to("cons");
    bool cons_deny = (cons_d != NULL) && (devdev.open(cons_d, 0) == NULL);
    struct Spoor *cc_d = walk_to("consctl");
    bool cc_deny = (cc_d != NULL) && (devdev.open(cc_d, 0) == NULL);

    // cons I/O gate (closes the O_PATH-skips-open bypass): read/write/poll
    // directly on an UNOPENED cons spoor without console-attach must fail --
    // T_OPATH skips dev->open, so cons re-checks at the I/O sites. cons_d is
    // walked but never opened (the O_PATH shape); without the I/O gate devdev_read
    // would reach cons_input_read and steal console input.
    char gbuf[8];
    bool cons_read_deny  = (cons_d != NULL) && (devdev.read(cons_d, gbuf, sizeof(gbuf), 0) < 0);
    bool cons_write_deny = (cons_d != NULL) && (devdev.write(cons_d, "x", 1, 0) < 0);
    bool cons_poll_deny  = (cons_d != NULL) && (devdev.poll(cons_d, POLLIN, NULL) == POLLNVAL);

    // #94-B: consctl (the CONTROL leaf) is NOT I/O-re-gated -- a delegated holder
    // of an INHERITED consctl fd (login/ut) must set the line discipline without
    // being console-attached. So a NON-attached caller's consctl I/O SUCCEEDS:
    // read renders the mode line (> 0); write applies (returns n) + takes effect;
    // poll is always-ready (never POLLNVAL). The open-mint gate (still enforced --
    // cc_deny above) + #81 CWALKONLY are the protections. The write mutates the
    // global termios, so snapshot + restore it around the probe.
    bool cc_read_allow = (cc_d != NULL) && (devdev.read(cc_d, gbuf, sizeof(gbuf), 0) > 0);
    u32  saved_tio = cons_test_termios();
    bool cc_write_took = false;
    if (cc_d != NULL) {
        // "+icanon" sets a flag the boot default (ISIG only) lacks -- reading it
        // back via the kernel termios proves the non-attached write reached
        // cons_set_mode_cmd (not merely returned a count).
        bool w = (devdev.write(cc_d, "+icanon", 7, 0) == 7);
        cc_write_took = w && ((cons_test_termios() & CONS_ICANON) != 0u);
    }
    cons_test_set_termios(saved_tio);   // restore: a non-attached write mutated it
    bool cc_poll_allow_un = (cc_d != NULL) && (devdev.poll(cc_d, POLLIN, NULL) != POLLNVAL);

    // ALLOW: console-attached -> open succeeds.
    proc_mark_console_attached(p);
    struct Spoor *cons_a = walk_to("cons");
    struct Spoor *cons_a_open = cons_a ? devdev.open(cons_a, 0) : NULL;
    bool cons_allow = (cons_a_open != NULL);

    // Attached: consctl read renders the mode line (> 0) and poll passes (consctl
    // is always-ready, never POLLNVAL). Read-only here -- a consctl WRITE would
    // mutate the global termios; the parse itself is cons.consctl_parse.
    struct Spoor *cc_a = walk_to("consctl");
    bool cc_allow_read = (cc_a != NULL) && (devdev.read(cc_a, gbuf, sizeof(gbuf), 0) > 0);
    bool cc_poll_allow = (cc_a != NULL) && (devdev.poll(cc_a, POLLIN, NULL) != POLLNVAL);

    // Restore BEFORE asserting (so a failing assert cannot strand the attach bit).
    if (cons_a_open) devdev.close(cons_a);
    if (saved) proc_mark_console_attached(p);
    else       proc_revoke_console_attached(p);

    TEST_ASSERT(cons_d != NULL, "walk /dev/cons resolves the name");
    TEST_ASSERT(cons_deny, "I-27: non-attached open of /dev/cons DENIED");
    TEST_ASSERT(cc_d != NULL, "walk /dev/consctl resolves the name");
    TEST_ASSERT(cc_deny, "I-27: non-attached open of /dev/consctl DENIED");
    TEST_ASSERT(cons_read_deny, "I-27: non-attached read of /dev/cons DENIED (O_PATH bypass)");
    TEST_ASSERT(cons_write_deny, "I-27: non-attached write of /dev/cons DENIED (O_PATH bypass)");
    TEST_ASSERT(cons_poll_deny, "I-27: non-attached poll of /dev/cons -> POLLNVAL");
    TEST_ASSERT(cc_read_allow, "#94-B: non-attached read of /dev/consctl ALLOWED (renders mode line)");
    TEST_ASSERT(cc_write_took, "#94-B: non-attached write of /dev/consctl ALLOWED + applied (inherited-fd capability)");
    TEST_ASSERT(cc_poll_allow_un, "#94-B: non-attached poll of /dev/consctl always-ready (not POLLNVAL)");
    TEST_ASSERT(cons_a != NULL, "walk /dev/cons (attached)");
    TEST_ASSERT(cons_allow, "console-attached open of /dev/cons ALLOWED");
    TEST_ASSERT(cc_allow_read, "console-attached read of /dev/consctl renders the mode line");
    TEST_ASSERT(cc_poll_allow, "console-attached poll of /dev/consctl passes (always ready)");

    if (cons_d) spoor_unref(cons_d);
    if (cc_d) spoor_unref(cc_d);
    if (cons_a) spoor_unref(cons_a);
    if (cc_a) spoor_unref(cc_a);
}

// =============================================================================
// #55: the consctl MINT-gate widening (ARCH 23.5.3) -- consctl becomes
// mintable by attached OR renderer (the winsize writer self-serves by name);
// cons (the DATA leaf) stays attach-only (the widening must STOP at consctl:
// reading console INPUT is exactly what the renderer role must not confer).
void test_devdev_consctl_renderer_mint(void) {
    struct Thread *t = current_thread();
    TEST_ASSERT(t && t->proc, "current thread has Proc");
    bool saved_attach = proc_is_console_attached(t->proc);
    proc_revoke_console_attached(t->proc);
    proc_test_clear_console_renderer();          // known state

    struct Spoor *cc   = walk_to("consctl");
    struct Spoor *cons = walk_to("cons");
    TEST_ASSERT(cc != NULL && cons != NULL, "walk consctl + cons");

    // Neither role: both DENIED (the pre-#55 posture for a plain Proc holds).
    TEST_ASSERT(devdev.open(cc, 0) == NULL,   "plain Proc: consctl mint DENIED");
    TEST_ASSERT(devdev.open(cons, 0) == NULL, "plain Proc: cons mint DENIED");

    // Renderer role: consctl mints; cons STILL denied (the widening's bound).
    TEST_EXPECT_EQ(proc_set_console_renderer(t->proc), 0, "renderer role claimed");
    struct Spoor *ccopen = devdev.open(cc, 1);
    TEST_ASSERT(ccopen != NULL, "renderer: consctl mint ALLOWED (#55)");
    TEST_ASSERT(devdev.open(cons, 0) == NULL, "renderer: cons mint STILL DENIED");

    // The minted fd drives the winsize verb end-to-end (the aurora path).
    cons_test_reset();
    TEST_EXPECT_EQ(devdev.write(ccopen, "winsize 128 36", 14, 0), 14L,
                   "renderer writes winsize via the minted consctl");
    u16 wc = 0, wr = 0;
    cons_winsize_get(&wc, &wr);
    TEST_ASSERT(wc == 128 && wr == 36, "winsize applied 128x36");

    // #55 audit F2: the renderer-minted consctl is WINSIZE-ONLY -- a termios
    // flag token rejects the whole write (no global-termios flip -> no
    // serial-input ECHO-off mask defeat). The minted Spoor carries
    // CCONSWINSZONLY; an attached-minted consctl (login/ut) does NOT and keeps
    // full flags (covered by test_devdev_cons_gate's cc_write_took leg).
    TEST_ASSERT((ccopen->flag & CCONSWINSZONLY) != 0u,
                "renderer-minted consctl tagged CCONSWINSZONLY");
    u32 tio_before = cons_test_termios();
    TEST_EXPECT_EQ(devdev.write(ccopen, "+echo", 5, 0), -1L,
                   "renderer consctl REJECTS a flag token (F2)");
    TEST_EXPECT_EQ((long)cons_test_termios(), (long)tio_before,
                   "the rejected flag write left the termios unchanged");
    TEST_EXPECT_EQ(devdev.write(ccopen, "+icanon winsize 80 24", 21, 0), -1L,
                   "a flag mixed with winsize rejects the whole write");
    cons_winsize_get(&wc, &wr);
    TEST_ASSERT(wc == 128 && wr == 36, "the rejected mixed write left winsize unchanged");

    devdev.close(ccopen);
    proc_test_clear_console_renderer();
    if (saved_attach) proc_mark_console_attached(t->proc);
    spoor_unref(cc);
    spoor_unref(cons);
    cons_test_reset();
}

// #55: the /dev/winsize leaf -- UNGATED (the trivial-leaf class: geometry is
// not sensitive), read-only, renders the standalone `winsize <cols> <rows>\n`
// line. Since H-1 (the /dev/beacon sibling) both report leaves fstat as
// world-readable 0444 char files -- the earlier statless posture was the
// switch's default, not a consumer contract.
void test_devdev_winsize_leaf(void) {
    struct Thread *t = current_thread();
    TEST_ASSERT(t && t->proc, "current thread has Proc");
    bool saved_attach = proc_is_console_attached(t->proc);
    proc_revoke_console_attached(t->proc);
    proc_test_clear_console_renderer();
    cons_test_reset();                            // winsize -> unset (0x0)

    struct Spoor *ws = walk_to("winsize");
    TEST_ASSERT(ws != NULL, "walk /dev/winsize resolves the name");

    // Unattached, non-renderer: mint + read both succeed (ungated).
    struct Spoor *wsopen = devdev.open(ws, 0);
    TEST_ASSERT(wsopen != NULL, "unattached open of /dev/winsize ALLOWED");
    char buf[24];
    long n = devdev.read(wsopen, buf, (long)sizeof(buf), 0);
    const char *unset = "winsize 0 0\n";
    bool ok = (n == 12);
    for (long i = 0; ok && i < n; i++) if (buf[i] != unset[i]) ok = false;
    TEST_ASSERT(ok, "unset serial posture reads winsize 0 0");

    // Offset semantics (the consctl idiom): a mid-line read + EOF past end.
    TEST_EXPECT_EQ(devdev.read(wsopen, buf, 4, 8), 4L, "offset read");
    TEST_ASSERT(buf[0] == '0' && buf[1] == ' ' && buf[2] == '0' && buf[3] == '\n',
                "offset 8 reads the tail");
    TEST_EXPECT_EQ(devdev.read(wsopen, buf, 4, 100), 0L, "past-end read -> EOF");

    // Read-only: writes fail.
    TEST_EXPECT_EQ(devdev.write(wsopen, "winsize 1 1", 11, 0), -1L,
                   "/dev/winsize write -> -1 (the writer is the consctl verb)");

    // A live value flows through (set via the production verb).
    TEST_EXPECT_EQ(cons_set_mode_cmd("winsize 132 50", 14, true), 14L, "set 132x50");
    n = devdev.read(wsopen, buf, (long)sizeof(buf), 0);
    const char *set = "winsize 132 50\n";
    ok = (n == 15);
    for (long i = 0; ok && i < n; i++) if (buf[i] != set[i]) ok = false;
    TEST_ASSERT(ok, "leaf reads winsize 132 50 after the verb");

    // H-1: the report-leaf pair (winsize + beacon) now fstats as 0444 char
    // files -- the old statless posture was the default arm, deliberately
    // replaced when the beacon sibling landed (a leaf that opens + reads
    // should stat; no consumer keyed on the failure).
    struct t_stat st;
    TEST_EXPECT_EQ((long)devdev.stat_native(wsopen, &st), 0L,
                   "winsize leaf fstats (the H-1 report-leaf shape)");
    TEST_ASSERT((st.mode & T_S_IFMT) == T_S_IFCHR && (st.mode & 0777u) == 0444u,
                "winsize is a 0444 char file");
    struct Spoor *cons = walk_to("cons");
    TEST_ASSERT(cons != NULL, "walk cons");
    TEST_EXPECT_EQ((long)devdev.stat_native(cons, &st), 0L, "cons leaf stat fills");
    TEST_ASSERT((st.mode & T_S_IFMT) == T_S_IFCHR &&
                (st.qid_path & CONS_STAT_QID_FLAG) != 0u,
                "cons leaf reports the S_IFCHR + bit-41 contract");

    devdev.close(wsopen);
    spoor_unref(ws);
    spoor_unref(cons);
    if (saved_attach) proc_mark_console_attached(t->proc);
    cons_test_reset();
}

// G-4: the renderer pair /dev/consdrain + /dev/consfeed (TAPESTRY.md section
// 18.12 R2-F6 / F8). Gated at open AND re-gated at I/O + poll on
// proc_is_console_renderer -- the third console role. This test claims the
// role on the live test Proc via the production claim (proc_set_console_-
// renderer), exercises both leaves end-to-end (feed -> line discipline ->
// input ring; output -> drain), then releases everything.
// =============================================================================
void test_devdev_renderer_gate(void) {
    struct Thread *t = current_thread();
    TEST_ASSERT(t && t->proc, "current thread has Proc");
    cons_test_reset();
    cons_test_echo_capture(true);
    proc_test_clear_console_renderer();          // known state

    struct Spoor *drain = walk_to("consdrain");
    struct Spoor *feed  = walk_to("consfeed");
    TEST_ASSERT(drain != NULL, "walk /dev/consdrain resolves the name");
    TEST_ASSERT(feed  != NULL, "walk /dev/consfeed resolves the name");

    // DENY: not the renderer -> open of either leaf fails (F8: no ungated
    // reader of all console output; no ungated input injector).
    TEST_ASSERT(devdev.open(drain, 0) == NULL, "non-renderer open of consdrain DENIED");
    TEST_ASSERT(devdev.open(feed, 1) == NULL,  "non-renderer open of consfeed DENIED");

    // DENY at I/O too (the O_PATH-shaped bypass: dev->open skipped): direct
    // read/write/poll on unopened spoors without the role must fail.
    u8 b[4];
    TEST_EXPECT_EQ(devdev.read(drain, b, 4, 0), -1L, "non-renderer drain read DENIED");
    TEST_EXPECT_EQ(devdev.write(feed, "x", 1, 0), -1L, "non-renderer feed write DENIED");
    TEST_ASSERT(devdev.poll(drain, POLLIN, NULL) == POLLNVAL,
                "non-renderer drain poll -> POLLNVAL");
    TEST_ASSERT(devdev.poll(feed, POLLOUT, NULL) == POLLNVAL,
                "non-renderer feed poll -> POLLNVAL");

    // Claim the role (the production single-holder claim).
    TEST_EXPECT_EQ(proc_set_console_renderer(t->proc), 0, "renderer role claimed");
    TEST_ASSERT(proc_is_console_renderer(t->proc), "role query true for the holder");

    // ALLOW: the renderer opens the drain (arms the tap) + the feed.
    struct Spoor *dopen = devdev.open(drain, 0);
    TEST_ASSERT(dopen != NULL, "renderer open of consdrain ALLOWED (arms)");
    struct Spoor *fopen = devdev.open(feed, 1);
    TEST_ASSERT(fopen != NULL, "renderer open of consfeed ALLOWED");

    // The pair end-to-end: raw mode so a fed byte goes straight to the input
    // ring; program output lands in the drain.
    cons_test_set_termios(0u);
    TEST_EXPECT_EQ(devdev.write(fopen, "q", 1, 0), 1L, "feed write accepted");
    u8 in[4];
    TEST_EXPECT_EQ(cons_input_read(in, sizeof(in)), 1L, "fed byte reached the input ring");
    TEST_ASSERT(in[0] == 'q', "fed byte is q");

    TEST_EXPECT_EQ(cons_output_write("Z", 1), 1L, "output while armed");
    TEST_EXPECT_EQ(devdev.read(dopen, b, sizeof(b), 0), 1L, "drain read via the leaf");
    TEST_ASSERT(b[0] == 'Z', "drained byte is Z");

    // Directionality: drain writes / feed reads fail.
    TEST_EXPECT_EQ(devdev.write(dopen, "x", 1, 0), -1L, "consdrain is read-only");
    TEST_EXPECT_EQ(devdev.read(fopen, b, 4, 0), -1L, "consfeed is write-only");

    // The role revoked mid-hold (the holder died / a stale fd in a child):
    // the I/O re-gate refuses even on the still-open spoors.
    proc_test_clear_console_renderer();
    TEST_EXPECT_EQ(devdev.read(dopen, b, 4, 0), -1L, "revoked: drain read DENIED");
    TEST_EXPECT_EQ(devdev.write(fopen, "x", 1, 0), -1L, "revoked: feed write DENIED");

    // Close the opened pair (the drain close disarms via the COPEN hook).
    devdev.close(dopen);
    devdev.close(fopen);
    TEST_EXPECT_EQ(cons_drain_open(), 0, "drain disarmed at close (re-arm succeeds)");
    cons_drain_close();

    spoor_unref(drain);
    spoor_unref(feed);
    cons_test_echo_capture(false);
    cons_test_reset();
}

// H9 (spoor_clone COPEN strip): an O_PATH re-open of the console-drain fd must
// NOT disarm the live drain. SYS_OPEN(drain_fd, ".", O_PATH) clone-walks the
// drain Spoor -- clone_walk_zero: spoor_clone + a zero-element dev->walk, then
// the syscall stamps CWALKONLY on the walk-only handle. Before the fix the clone
// inherited COPEN + qid CONSDRAIN, so closing that navigation handle reached
// devdev_close's COPEN-gated arm and ran the GLOBAL cons_drain_close(), disarming
// the drain out from under the renderer that still held the real fd -- and a
// re-open then reset reader_busy for a fresh epoch, the two-sleeper drain-Rendez
// extinction premise (cons.c cons_drain_open). The COPEN-close sweep (2026-09-16)
// found devdev's drain the ONLY COPEN-gated close whose effect is global rather
// than keyed on the Spoor's own identity/aux, so the fix strips COPEN in
// spoor_clone. This reproduces the clone-close at the Spoor level (the devdev-
// test tier) and asserts the drain stays live. Fix-agnostic: it passes whether
// COPEN is stripped in the clone OR the devdev close is gated locally on the
// minting Spoor; it fails on the unfixed clone-copies-COPEN.
void test_devdev_drain_opath_clone_no_disarm(void) {
    struct Thread *t = current_thread();
    TEST_ASSERT(t && t->proc, "current thread has Proc");
    cons_test_reset();
    cons_test_echo_capture(true);
    proc_test_clear_console_renderer();

    struct Spoor *drain = walk_to("consdrain");
    TEST_ASSERT(drain != NULL, "walk /dev/consdrain resolves");
    TEST_EXPECT_EQ(proc_set_console_renderer(t->proc), 0, "renderer role claimed");

    struct Spoor *dopen = devdev.open(drain, 0);   // arms the tap; COPEN on dopen
    TEST_ASSERT(dopen != NULL, "renderer open of consdrain ALLOWED (arms)");
    TEST_ASSERT((dopen->flag & COPEN) != 0, "the minting drain Spoor carries COPEN");
    cons_test_set_termios(0u);                       // raw: output taps directly

    // Faithful clone_walk_zero(dopen): spoor_clone + the reuse-nc zero-element
    // devdev walk, then the O_PATH stamp the syscall applies to a walk-only
    // handle. This IS the Spoor SYS_OPEN(drain_fd, ".", O_PATH) installs.
    struct Spoor *clone = spoor_clone(dopen);
    TEST_ASSERT(clone != NULL, "clone of the opened drain Spoor");
    struct Walkqid *w = devdev.walk(dopen, clone, NULL, 0);
    TEST_ASSERT(w != NULL && w->spoor == clone && w->nqid == 0,
                "zero-element reuse-nc walk (the clone_walk_zero shape)");
    walkqid_free(w);
    clone->flag |= CWALKONLY;                        // #81: the O_PATH stamp
    TEST_EXPECT_EQ(clone->qid.path, dopen->qid.path,
                   "the clone names the drain leaf (the close's qid arm matches)");
    // NOTE: this test asserts the OUTCOME (the drain stays live), never the
    // MECHANISM (whether the clone carries COPEN) -- so it discriminates the
    // buggy code from EITHER candidate fix (strip COPEN in spoor_clone, or gate
    // devdev_close on the minting Spoor while the clone keeps COPEN). The
    // COPEN-stripped-by-clone mechanism is the fix that landed, and its direct
    // witness lives in test_spoor_clone_copies_state, which is rightly fix-
    // specific; asserting it here would overfit this test to one of the two.

    // Close the navigation handle: SYS_CLOSE on the O_PATH fd -> last-ref clunk
    // -> devdev_close(clone). Pre-fix, this disarmed the drain.
    spoor_clunk(clone);

    // Primary discriminator: output still taps through the ORIGINAL handle. On
    // the unfixed code the clone close disarmed the drain, so the write drops
    // (cons_drain_tap_bulk's armed pre-check) and the read returns -1 (open ==
    // false) -- both assertions fail. Under the fix the byte is drained.
    u8 b[4];
    TEST_EXPECT_EQ(cons_output_write("Y", 1), 1L, "output while (still) armed");
    TEST_EXPECT_EQ(devdev.read(dopen, b, sizeof(b), 0), 1L, "drain still delivers");
    TEST_ASSERT(b[0] == 'Y', "the drained byte is Y (tap alive after the clone close)");

    // Explicit "still open" statement -- and the "reader not double-parked" one:
    // a still-open drain forecloses cons_drain_open's reader_busy reset, which is
    // exactly the epoch confusion the two-sleeper extinction needs. cons_drain_-
    // open returns -1 iff already open; if the bug re-armed it, re-disarm to keep
    // teardown clean.
    int reopen = cons_drain_open();
    TEST_EXPECT_EQ(reopen, -1, "H9: the clone close did NOT disarm the live drain");
    if (reopen == 0) cons_drain_close();             // buggy path only: undo the re-arm

    // Teardown: the real drain handle's close disarms (the correct disarm), then
    // drop the walked leaf.
    devdev.close(dopen);
    proc_test_clear_console_renderer();
    spoor_unref(drain);
    cons_test_echo_capture(false);
    cons_test_reset();
}

// The UNPRIVILEGED route to the same close (shed audit round 3, F1). The test
// above needs the drain fd; this one needs nothing. Any Proc may open the /dev
// directory itself -- kind 0 passes neither the console nor the renderer gate,
// so dev_simple_open marks it COPEN -- and every name the resolver walks off
// that OPENED Spoor starts life as a spoor_clone of it. devdev_walk resolves
// "consdrain" with no gate (only the open is gated), so before the strip an
// openat(dev_fd, "consdrain", O_PATH) followed by close() reached devdev_close
// holding {qid CONSDRAIN, COPEN} and disarmed a drain it never opened. Driven
// through the real resolver, so it pins what EL0 gets, not a hand-built clone.
void test_devdev_drain_walk_off_opened_dev_no_disarm(void) {
    struct Thread *t = current_thread();
    TEST_ASSERT(t && t->proc, "current thread has Proc");
    cons_test_reset();
    cons_test_echo_capture(true);
    proc_test_clear_console_renderer();

    struct Spoor *drain = walk_to("consdrain");
    TEST_ASSERT(drain != NULL, "walk /dev/consdrain resolves");
    TEST_EXPECT_EQ(proc_set_console_renderer(t->proc), 0, "renderer role claimed");
    struct Spoor *dopen = devdev.open(drain, 0);
    TEST_ASSERT(dopen != NULL, "renderer open of consdrain ALLOWED (arms)");
    cons_test_set_termios(0u);

    struct Spoor *root = devdev.attach("");
    TEST_ASSERT(root != NULL, "attach /dev");
    struct Spoor *droot = devdev.open(root, 0);
    TEST_ASSERT(droot != NULL && (droot->flag & COPEN) != 0,
                "the /dev directory opens for anyone (COPEN)");
    struct Spoor *leaf = stalk(t->proc, droot, "consdrain", 9, STALK_WALK, 0);
    TEST_ASSERT(leaf != NULL, "consdrain walks off the opened /dev");
    TEST_EXPECT_EQ(leaf->qid.path, dopen->qid.path, "it names the drain leaf");
    spoor_clunk(leaf);   // close() of the O_PATH fd: the last ref -> devdev_close

    u8 b[4];
    TEST_EXPECT_EQ(cons_output_write("Z", 1), 1L, "output while (still) armed");
    TEST_EXPECT_EQ(devdev.read(dopen, b, sizeof(b), 0), 1L, "drain still delivers");
    TEST_ASSERT(b[0] == 'Z', "the drained byte is Z (tap alive after the walked leaf's close)");
    int reopen = cons_drain_open();
    TEST_EXPECT_EQ(reopen, -1, "a name walked off an opened /dev did NOT disarm the drain");
    if (reopen == 0) cons_drain_close();             // buggy path only: undo the re-arm

    spoor_clunk(droot);
    if (droot != root) spoor_unref(root);
    devdev.close(dopen);
    proc_test_clear_console_renderer();
    spoor_unref(drain);
    cons_test_echo_capture(false);
    cons_test_reset();
}

// H-1 (SYS_FD_DEVCLASS): the /dev/cons normalization. Only the cons DATA
// leaf answers 'c' -- a walked /dev/cons fd must be indistinguishable from a
// SYS_CONSOLE_OPEN fd (devcons, dc 'c') to the is-a-terminal predicate.
// Every other leaf, and the directory itself, answers devdev's own 'd'.
void test_devdev_fd_devclass(void) {
    // H-4d: the whole-Spoor classifier (the syscall's body; kernel/syscall.c).
    TEST_EXPECT_EQ((long)spoor_devclass(NULL), (long)'-', "NULL classifies as devnone");

    struct Spoor *cons = walk_to("cons");
    TEST_ASSERT(cons != NULL, "walk to cons");
    TEST_EXPECT_EQ((long)devdev_fd_devclass(cons), (long)'c',
                   "the cons leaf normalizes to 'c'");
    TEST_EXPECT_EQ((long)spoor_devclass(cons), (long)'c',
                   "spoor_devclass: the cons leaf is 'c'");
    spoor_unref(cons);

    struct Spoor *ctl = walk_to("consctl");
    TEST_ASSERT(ctl != NULL, "walk to consctl");
    TEST_EXPECT_EQ((long)devdev_fd_devclass(ctl), (long)'d',
                   "consctl is control-plane, stays 'd'");
    spoor_unref(ctl);

    struct Spoor *nul = walk_to("null");
    TEST_ASSERT(nul != NULL, "walk to null");
    TEST_EXPECT_EQ((long)devdev_fd_devclass(nul), (long)'d',
                   "a non-cons leaf stays 'd'");
    TEST_EXPECT_EQ((long)spoor_devclass(nul), (long)'d',
                   "spoor_devclass: a non-cons leaf is 'd'");
    spoor_unref(nul);

    struct Spoor *root = devdev.attach("");
    TEST_ASSERT(root != NULL, "attach the /dev dir");
    TEST_EXPECT_EQ((long)devdev_fd_devclass(root), (long)'d',
                   "the directory itself is 'd'");
    spoor_unref(root);

    // The SYS_CONSOLE_OPEN half needs no normalization: a devcons Spoor's
    // cached dc IS 'c' (the syscall handler only consults devdev for dc 'd').
    struct Spoor *direct = devcons.attach(NULL);
    TEST_ASSERT(direct != NULL, "devcons attach");
    TEST_EXPECT_EQ((long)direct->dc, (long)'c', "a devcons Spoor caches dc 'c'");
    TEST_EXPECT_EQ((long)spoor_devclass(direct), (long)'c',
                   "spoor_devclass: a devcons Spoor is 'c'");
    spoor_unref(direct);

    // H-4d: 't' is the pts registry's to confer -- a Spoor that is not a
    // registered pts slave never reads as a terminal by any other route. The
    // positive arm needs a dev9p Spoor over a live SrvConn (no kernel-test
    // fixture builds one); its witness is in-guest: a session tile's shell
    // says "beacon rich (transcript zones armed)" over a real ptyfs slave
    // (ls-gfx-session), which only the 't' answer can produce.
    struct Spoor *srvroot = devsrv.attach("");
    TEST_ASSERT(srvroot != NULL, "devsrv attach");
    TEST_EXPECT_EQ((long)spoor_devclass(srvroot), (long)'s',
                   "spoor_devclass: a devsrv Spoor stays 's' (never 't')");
    spoor_unref(srvroot);
}

// H-1: byte-compare for the beacon-leaf renders (no libc memcmp in the
// kernel; the test_cons tud_bytes_eq idiom).
static bool bl_bytes_eq(const char *a, const char *b, long n) {
    for (long i = 0; i < n; i++)
        if (a[i] != b[i]) return false;
    return true;
}

// H-1 audit F1: the ungated /dev/beacon leaf -- the session shell's tier
// readback (a fresh open at offset 0; the winsize precedent). Round-trips
// the consctl verb through the LEAF: the verb sets, the leaf reports, the
// test reset restores. Also pins the leaf's fstat shape (the arm that
// closed the winsize gap) and its read-only posture.
void test_devdev_beacon_leaf(void) {
    cons_test_reset();

    struct Spoor *b = walk_to("beacon");
    TEST_ASSERT(b != NULL, "walk to beacon");
    struct Spoor *o = devdev.open(b, 0);
    TEST_ASSERT(o != NULL, "ungated open (no attach, no renderer)");

    char buf[32];
    long n = devdev.read(o, buf, (long)sizeof(buf), 0);
    TEST_ASSERT(n == 12, "default renders 'beacon none\\n' (12 bytes)");
    TEST_ASSERT(n == 12 && bl_bytes_eq(buf, "beacon none\n", 12),
                "default tier reads none");

    // The verb flips it; the leaf reports the flip (success returns n).
    TEST_ASSERT(cons_set_mode_cmd("beacon cells", 12, true) == 12,
                "the consctl verb sets cells");
    n = devdev.read(o, buf, (long)sizeof(buf), 0);
    TEST_ASSERT(n == 13 && bl_bytes_eq(buf, "beacon cells\n", 13),
                "the leaf reports cells");

    // Positioned tail read (the fresh-open consumer never needs it, but the
    // off semantics match winsize: serve [off..len), EOF past len).
    n = devdev.read(o, buf, (long)sizeof(buf), 7);
    TEST_ASSERT(n == 6 && bl_bytes_eq(buf, "cells\n", 6), "offset read serves the tail");
    n = devdev.read(o, buf, (long)sizeof(buf), 13);
    TEST_ASSERT(n == 0, "EOF past the line");

    // Read-only: a write is refused.
    TEST_ASSERT(devdev.write(o, "beacon rich", 11, 0) < 0, "the leaf is read-only");

    // fstat: the world-readable character-file shape (the arm that also
    // closed the pre-existing winsize default:-1 gap).
    struct t_stat st;
    TEST_ASSERT(devdev.stat_native(o, &st) == 0, "beacon leaf fstats");
    TEST_ASSERT((st.mode & T_S_IFMT) == T_S_IFCHR && (st.mode & 0777u) == 0444u,
                "beacon leaf is a 0444 char file");
    // devdev_open is dev_simple_open: it returns the SAME Spoor (o == b),
    // so exactly ONE unref -- the first fix attempt double-unref'd and the
    // UAF guard extincted the suite (a correct catch).
    devdev.close(o);
    spoor_unref(b);
    cons_test_reset();
}

// A spawn that fails after its child was given its files frees a child that never ran,
// and that can be the last close: a sibling thread may close the fd in between. The
// Dev's close hook must run then (shed audit r4 F1, aux's H6). For the console drain it
// is the disarm: without it every later cons_drain_open is refused until reboot.
void test_devdev_unborn_child_runs_close(void) {
    struct Thread *t = current_thread();
    TEST_ASSERT(t && t->proc, "current thread has Proc");
    cons_test_reset();
    cons_test_echo_capture(true);
    proc_test_clear_console_renderer();

    struct Spoor *drain = walk_to("consdrain");
    TEST_ASSERT(drain != NULL, "walk /dev/consdrain resolves");
    TEST_EXPECT_EQ(proc_set_console_renderer(t->proc), 0, "renderer role claimed");
    struct Spoor *dopen = devdev.open(drain, 0);
    TEST_ASSERT(dopen != NULL, "renderer open of consdrain ALLOWED (arms)");
    TEST_EXPECT_EQ(cons_drain_open(), -1, "the drain is armed");

    // dev_simple_open returns the Spoor it was given: one reference, which the
    // parent's slot takes. Nothing below may touch it after the child has gone.
    TEST_ASSERT(dopen == drain, "dev_simple_open opens in place");
    struct Proc *parent = proc_alloc(), *child = proc_alloc();
    hidx_t fd = parent ? handle_alloc(parent, KOBJ_SPOOR, RIGHT_READ, dopen) : -1;
    if (fd < 0) spoor_clunk(dopen);
    const u32 fds[1] = { (u32)fd };
    const struct handle_endowment give = { .from = parent, .fds = fds, .n = 1, .limit = ~0u };
    int gave   = fd >= 0 && child ? handle_table_endow(child, &give) : -1;
    int closed = fd >= 0 ? handle_close(parent, fd) : -1;      // a sibling's close(fd)
    int armed  = cons_drain_open();
    if (child)  { child->state  = PROC_STATE_ZOMBIE; proc_free(child); }
    if (parent) { parent->state = PROC_STATE_ZOMBIE; proc_free(parent); }
    TEST_ASSERT(gave == 0 && closed == 0, "a child was given the drain, and the parent closed it");
    TEST_EXPECT_EQ(armed, -1, "control: the child's descriptor keeps it armed");

    int reopen = cons_drain_open();
    TEST_EXPECT_EQ(reopen, 0, "the child's end ran the close hook: the drain is disarmed");
    cons_drain_close();                       // either the probe's own arm or (buggy) the stale one

    proc_test_clear_console_renderer();
    cons_test_echo_capture(false);
    cons_test_reset();
}

// /dev/seat opens for the seat service alone, and polls for it alone: a thread of a
// service Proc on one side, this thread, which is kproc's, on the other.
#include <thylacine/sched.h>
#include <thylacine/seat.h>
static struct Spoor *g_seat_leaf, *g_seat_opened;
static short g_seat_polled;
static volatile bool g_seat_opener_exited;
static void seat_opener(void *arg) {
    (void)arg;
    g_seat_opened = devdev.open(g_seat_leaf, 0);
    g_seat_polled = g_seat_opened ? devdev.poll(g_seat_opened, POLLIN, NULL) : POLLNVAL;
    test_kthread_park_terminal(&g_seat_opener_exited);
}
void test_devdev_seat_gate(void) {
    struct Spoor *leaf = walk_to("seat");
    TEST_ASSERT(leaf != NULL, "walk /dev/seat resolves the name");
    u8 b[4];
    TEST_ASSERT(devdev.open(leaf, 0) == NULL, "open refused to anyone else");
    TEST_ASSERT(devdev.poll(leaf, POLLIN, NULL) == POLLNVAL, "and so is a poll without an open");
    TEST_EXPECT_EQ(devdev.read(leaf, b, 4, 0), -1L, "nothing to read");
    TEST_EXPECT_EQ(devdev.write(leaf, "x", 1, 0), -1L, "nothing to write");
    struct t_stat st;
    TEST_ASSERT(devdev.stat_native(leaf, &st) == 0 && (st.mode & 0777u) == 0600u, "and its mode says so");

    proc_test_seat_reset();
    struct Proc *service = proc_alloc();
    TEST_ASSERT(service != NULL, "a service Proc");
    service->state = PROC_STATE_ALIVE;
    g_seat_leaf = leaf; g_seat_opened = NULL; g_seat_polled = -1; g_seat_opener_exited = false;
    bool bound = proc_set_seat_service(service) == 0;
    struct Thread *t = bound ? test_kthread_create_for(service, seat_opener, NULL) : NULL;
    if (t) {
        ready(t);
        TEST_KTHREAD_JOIN(t, &g_seat_opener_exited);
    }
    short outsider = devdev.poll(leaf, POLLIN, NULL);
    proc_test_seat_reset();
    service->state = PROC_STATE_ZOMBIE;
    proc_free(service);
    TEST_ASSERT(bound && t != NULL, "bound, with a thread of its own");
    TEST_ASSERT(g_seat_opened != NULL, "the service opens it");
    TEST_ASSERT((g_seat_polled & POLLNVAL) == 0, "and polls it");
    TEST_ASSERT(outsider == POLLNVAL, "an outsider cannot poll what the service opened");
    spoor_unref(leaf);
}
